#pragma once

#include "PataskAudioTypes.h"
#include <atomic>
#include <cmath>
#include <cstring>

namespace patask
{

/**
 * Drop-in lock-free real-time DAW PlayHead + 4-band spectral energy meter.
 *
 * Usage:
 *   - Call prepare(sampleRate, samplesPerBlock) in prepareToPlay()
 *   - Call processBlock(buffer, getPlayHead()) at the end of processBlock()
 *   - Read getLiveTelemetry() / getHostState() safely from any thread
 */
class SpectralMeter
{
public:
    void prepare(double sampleRate, int maxBlockSize)
    {
        const double sr = sampleRate > 8000.0 ? sampleRate : 44100.0;
        hostSampleRate.store(sr);
        scratchBuffer.setSize(2, juce::jmax(4096, maxBlockSize));

        auto lowC = juce::IIRCoefficients::makeLowPass(sr, 200.0);
        auto midC = juce::IIRCoefficients::makeBandPass(sr, 316.0, 1.0);
        auto gt500C = juce::IIRCoefficients::makeHighPass(sr, 500.0);
        auto highC = juce::IIRCoefficients::makeHighPass(sr, juce::jmin(3000.0, sr * 0.4));
        // ITU-R BS.1770 K-weighting: Stage 1 (+4 dB high-shelf @ 1681 Hz) + Stage 2 (RLB high-pass @ 38 Hz)
        auto kShelfC = juce::IIRCoefficients::makeHighShelf(sr, juce::jmin(1681.97, sr * 0.35), 0.7071, 1.584893f);
        auto kHpC = juce::IIRCoefficients::makeHighPass(sr, 38.135, 0.5003);

        for (int ch = 0; ch < 2; ++ch)
        {
            low200[ch].setCoefficients(lowC);
            low200[ch].reset();
            mid200_500[ch].setCoefficients(midC);
            mid200_500[ch].reset();
            gt500[ch].setCoefficients(gt500C);
            gt500[ch].reset();
            high3000[ch].setCoefficients(highC);
            high3000[ch].reset();
            kShelf[ch].setCoefficients(kShelfC);
            kShelf[ch].reset();
            kHighPass[ch].setCoefficients(kHpC);
            kHighPass[ch].reset();
        }
        kMeanSqSmoothed = 1.0e-10;
    }

    void processBlock(const juce::AudioBuffer<float>& buffer, juce::AudioPlayHead* playHead)
    {
        if (playHead != nullptr)
        {
            if (auto pos = playHead->getPosition())
            {
                if (auto bpmOpt = pos->getBpm())
                {
                    if (std::isfinite(*bpmOpt) && *bpmOpt > 10.0 && *bpmOpt < 999.0)
                        hostBpm.store(*bpmOpt);
                }
                hostIsPlaying.store(pos->getIsPlaying());
                if (auto tsOpt = pos->getTimeSignature())
                {
                    hostTimeSigNum.store(tsOpt->numerator);
                    hostTimeSigDen.store(tsOpt->denominator);
                }
            }
        }

        const int numSamples = buffer.getNumSamples();
        if (numSamples <= 0 || buffer.getNumChannels() <= 0)
            return;

        const int chans = juce::jmin(2, buffer.getNumChannels());
        float peak = 0.0f;
        double sumSq = 0.0;
        double midSq = 0.0;
        double sideSq = 0.0;
        double lSq = 0.0;
        double rSq = 0.0;
        double lrDot = 0.0;

        const float* ch0 = buffer.getReadPointer(0);
        const float* ch1 = chans > 1 ? buffer.getReadPointer(1) : ch0;

        for (int i = 0; i < numSamples; ++i)
        {
            const float l = std::isfinite(ch0[i]) ? ch0[i] : 0.0f;
            const float r = std::isfinite(ch1[i]) ? ch1[i] : 0.0f;
            peak = juce::jmax(peak, std::abs(l), std::abs(r));
            const double dl = (double)l;
            const double dr = (double)r;
            lSq += dl * dl;
            rSq += dr * dr;
            lrDot += dl * dr;
            sumSq += dl * dl + dr * dr;
            const double m = 0.5 * (dl + dr);
            const double s = 0.5 * (dl - dr);
            midSq += m * m;
            sideSq += s * s;
        }

        // Silence fast-path: skip 6x IIR filter passes when block is effectively silent (< -90 dBFS)
        if (peak < 3.162e-5f)
        {
            telPeakDb.store(smooth(telPeakDb.load(), -96.0f, 0.25f));
            telRmsDb.store(smooth(telRmsDb.load(), -96.0f, 0.2f));
            telStereoWidth.store(smooth(telStereoWidth.load(), 0.0f, 0.15f));
            telBandLowDb.store(smooth(telBandLowDb.load(), -96.0f, 0.2f));
            telBandMidDb.store(smooth(telBandMidDb.load(), -96.0f, 0.2f));
            telBandGt500Db.store(smooth(telBandGt500Db.load(), -96.0f, 0.2f));
            telBandHighDb.store(smooth(telBandHighDb.load(), -96.0f, 0.2f));
            kMeanSqSmoothed *= 0.85;
            if (kMeanSqSmoothed < 1.0e-10) kMeanSqSmoothed = 1.0e-10;
            telLufsShortDb.store(smooth(telLufsShortDb.load(), -70.0f, 0.15f));
            telCrestFactorDb.store(smooth(telCrestFactorDb.load(), 0.0f, 0.2f));
            telPhaseCorr.store(smooth(telPhaseCorr.load(), 1.0f, 0.1f));
            return;
        }

        const float rms = std::sqrt((float)(sumSq / (2.0 * (double)numSamples)));
        const float width = (midSq + sideSq) > 1.0e-9
                                ? (float)(std::sqrt(sideSq) / (std::sqrt(midSq) + std::sqrt(sideSq)))
                                : 0.0f;
        const double denomCorr = std::sqrt(lSq * rSq);
        const float phaseCorr = denomCorr > 1.0e-12
                                    ? juce::jlimit(-1.0f, 1.0f, (float)(lrDot / denomCorr))
                                    : 1.0f;

        const int meterSamples = juce::jmin(numSamples, scratchBuffer.getNumSamples());
        if (meterSamples <= 0)
            return;

        auto copySanitized = [&](const float* src, float* dst, int count) {
            for (int i = 0; i < count; ++i)
                dst[i] = std::isfinite(src[i]) ? src[i] : 0.0f;
        };

        auto measureBandRms = [&](juce::IIRFilter filters[2]) -> float {
            double bandSumSq = 0.0;
            for (int c = 0; c < 2; ++c)
            {
                const float* src = c < buffer.getNumChannels() ? buffer.getReadPointer(c) : ch0;
                float* dst = scratchBuffer.getWritePointer(c);
                copySanitized(src, dst, meterSamples);
                filters[c].processSamples(dst, meterSamples);
                for (int i = 0; i < meterSamples; ++i)
                {
                    if (std::isfinite(dst[i]))
                        bandSumSq += (double)dst[i] * dst[i];
                    else
                    {
                        filters[c].reset();
                        break;
                    }
                }
            }
            return std::sqrt((float)(bandSumSq / (2.0 * (double)meterSamples)));
        };

        const float lowRms = measureBandRms(low200);
        const float midRms = measureBandRms(mid200_500);
        const float gt500Rms = measureBandRms(gt500);
        const float highRms = measureBandRms(high3000);

        // ITU-R BS.1770 K-weighted loudness energy (sum of L + R weighted mean-square)
        double kSumSq = 0.0;
        for (int c = 0; c < 2; ++c)
        {
            const float* src = c < buffer.getNumChannels() ? buffer.getReadPointer(c) : ch0;
            float* dst = scratchBuffer.getWritePointer(c);
            copySanitized(src, dst, meterSamples);
            kShelf[c].processSamples(dst, meterSamples);
            kHighPass[c].processSamples(dst, meterSamples);
            for (int i = 0; i < meterSamples; ++i)
            {
                if (std::isfinite(dst[i]))
                    kSumSq += (double)dst[i] * dst[i];
                else
                {
                    kShelf[c].reset();
                    kHighPass[c].reset();
                    break;
                }
            }
        }
        const double blockKMeanSq = kSumSq / (double)meterSamples; // BS.1770 sums channel energies (L+R)
        const double sr = hostSampleRate.load();
        const double blockSecs = (double)meterSamples / juce::jmax(8000.0, sr);
        const double lufsAlpha = 1.0 - std::exp(-blockSecs / 1.5); // ~short-term loudness smoothing
        if (!std::isfinite(kMeanSqSmoothed))
            kMeanSqSmoothed = 1.0e-10;
        kMeanSqSmoothed += lufsAlpha * (blockKMeanSq - kMeanSqSmoothed);
        const float lufsShort = kMeanSqSmoothed > 1.0e-10
                                    ? juce::jlimit(-70.0f, 6.0f, (float)(-0.691 + 10.0 * std::log10(kMeanSqSmoothed)))
                                    : -70.0f;

        const float peakDb = toDb(peak);
        const float rmsDb = toDb(rms);
        const float crestDb = juce::jlimit(0.0f, 36.0f, peakDb - rmsDb);

        telPeakDb.store(smooth(telPeakDb.load(), peakDb, 0.35f));
        telRmsDb.store(smooth(telRmsDb.load(), rmsDb, 0.25f));
        telStereoWidth.store(smooth(telStereoWidth.load(), width, 0.2f));
        telBandLowDb.store(smooth(telBandLowDb.load(), toDb(lowRms), 0.25f));
        telBandMidDb.store(smooth(telBandMidDb.load(), toDb(midRms), 0.25f));
        telBandGt500Db.store(smooth(telBandGt500Db.load(), toDb(gt500Rms), 0.25f));
        telBandHighDb.store(smooth(telBandHighDb.load(), toDb(highRms), 0.25f));
        telLufsShortDb.store(lufsShort);
        telCrestFactorDb.store(smooth(telCrestFactorDb.load(), crestDb, 0.2f));
        telPhaseCorr.store(smooth(telPhaseCorr.load(), phaseCorr, 0.2f));
    }

    LiveTelemetrySnapshot getLiveTelemetry() const
    {
        LiveTelemetrySnapshot t;
        t.peakDb = telPeakDb.load();
        t.rmsDb = telRmsDb.load();
        t.stereoWidth = telStereoWidth.load();
        t.bandLowDb = telBandLowDb.load();
        t.bandMidDb = telBandMidDb.load();
        t.bandGt500Db = telBandGt500Db.load();
        t.bandHighDb = telBandHighDb.load();
        t.lufsShortDb = telLufsShortDb.load();
        t.crestFactorDb = telCrestFactorDb.load();
        t.phaseCorrelation = telPhaseCorr.load();
        return t;
    }

    HostStateSnapshot getHostState() const
    {
        HostStateSnapshot h;
        h.bpm = hostBpm.load();
        h.isPlaying = hostIsPlaying.load();
        h.sampleRate = hostSampleRate.load();
        h.timeSigNum = hostTimeSigNum.load();
        h.timeSigDen = hostTimeSigDen.load();
        return h;
    }

    juce::String formatCompactSummary(const juce::String& extraSuffix = {}) const
    {
        const auto h = getHostState();
        const auto t = getLiveTelemetry();
        auto fmtDb = [](float v) -> juce::String {
            return v <= -90.0f ? "-inf" : juce::String(v, 1);
        };
        auto fmtLufs = [](float v) -> juce::String {
            return v <= -69.0f ? "-inf" : juce::String(v, 1);
        };
        juce::String s = juce::String(h.bpm, 1) + " BPM | " + fmtLufs(t.lufsShortDb)
                         + " LUFS | >500Hz " + fmtDb(t.bandGt500Db)
                         + " dB | Peak " + fmtDb(t.peakDb) + " dB";
        if (extraSuffix.isNotEmpty())
            s += " | " + extraSuffix;
        return s;
    }

    juce::String formatDetailedTooltip() const
    {
        const auto h = getHostState();
        const auto t = getLiveTelemetry();
        return "BPM: " + juce::String(h.bpm, 1)
               + " | LUFS: " + juce::String(t.lufsShortDb, 1)
               + " | Peak: " + juce::String(t.peakDb, 1) + " dB"
               + " | RMS: " + juce::String(t.rmsDb, 1) + " dB"
               + " | Crest: " + juce::String(t.crestFactorDb, 1) + " dB"
               + " | Phase: " + juce::String(t.phaseCorrelation, 2)
               + " | Width: " + juce::String(t.stereoWidth, 2)
               + " | >500Hz: " + juce::String(t.bandGt500Db, 1) + " dB";
    }

private:
    static float toDb(float linear)
    {
        if (!std::isfinite(linear) || linear <= 1.0e-5f)
            return -96.0f;
        return juce::jlimit(-96.0f, 6.0f, juce::Decibels::gainToDecibels(linear));
    }

    static float smooth(float prev, float cur, float alpha)
    {
        return prev + alpha * (cur - prev);
    }

    juce::AudioBuffer<float> scratchBuffer;
    juce::IIRFilter low200[2];
    juce::IIRFilter mid200_500[2];
    juce::IIRFilter gt500[2];
    juce::IIRFilter high3000[2];
    juce::IIRFilter kShelf[2];
    juce::IIRFilter kHighPass[2];
    double kMeanSqSmoothed { 1.0e-10 };

    std::atomic<float> telPeakDb { -96.0f };
    std::atomic<float> telRmsDb { -96.0f };
    std::atomic<float> telStereoWidth { 0.0f };
    std::atomic<float> telBandLowDb { -96.0f };
    std::atomic<float> telBandMidDb { -96.0f };
    std::atomic<float> telBandGt500Db { -96.0f };
    std::atomic<float> telBandHighDb { -96.0f };
    std::atomic<float> telLufsShortDb { -70.0f };
    std::atomic<float> telCrestFactorDb { 0.0f };
    std::atomic<float> telPhaseCorr { 1.0f };

    std::atomic<double> hostBpm { 120.0 };
    std::atomic<bool> hostIsPlaying { false };
    std::atomic<double> hostSampleRate { 44100.0 };
    std::atomic<int> hostTimeSigNum { 4 };
    std::atomic<int> hostTimeSigDen { 4 };
};

} // namespace patask
