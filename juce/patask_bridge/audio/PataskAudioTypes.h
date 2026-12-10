#pragma once

#include "../core/PataskTypes.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <cmath>

namespace patask
{

/**
 * Optional Audio / DAW Domain Pack types (separated from domain-agnostic Core SDK).
 * Non-audio apps (CAD, 3D, EDA, IDE) compile with PATASK_BRIDGE_ENABLE_AUDIO=0 and
 * never include juce_audio_processors or any audio/MIDI/BPM structs.
 */

struct LiveTelemetrySnapshot
{
    float peakDb = -96.0f;
    float rmsDb = -96.0f;
    float stereoWidth = 0.0f;
    float bandLowDb = -96.0f;      // < 200 Hz
    float bandMidDb = -96.0f;      // 200 - 500 Hz
    float bandGt500Db = -96.0f;    // > 500 Hz
    float bandHighDb = -96.0f;     // > 3000 Hz
    float lufsShortDb = -70.0f;    // Short-term K-weighted LUFS (BS.1770)
    float crestFactorDb = 0.0f;    // Peak - RMS (dB)
    float phaseCorrelation = 1.0f; // -1.0 (out of phase) .. +1.0 (mono coherent)

    juce::var toVar() const
    {
        auto* obj = new juce::DynamicObject();
        obj->setProperty("peak_db", std::round(peakDb * 10.0) / 10.0);
        obj->setProperty("rms_db", std::round(rmsDb * 10.0) / 10.0);
        obj->setProperty("stereo_width", std::round(stereoWidth * 1000.0) / 1000.0);
        obj->setProperty("band_low_db", std::round(bandLowDb * 10.0) / 10.0);
        obj->setProperty("band_mid_db", std::round(bandMidDb * 10.0) / 10.0);
        obj->setProperty("band_gt_500_db", std::round(bandGt500Db * 10.0) / 10.0);
        obj->setProperty("band_high_db", std::round(bandHighDb * 10.0) / 10.0);
        obj->setProperty("lufs_short", std::round(lufsShortDb * 10.0) / 10.0);
        obj->setProperty("crest_db", std::round(crestFactorDb * 10.0) / 10.0);
        obj->setProperty("phase_correlation", std::round(phaseCorrelation * 100.0) / 100.0);
        return juce::var(obj);
    }
};

struct HostStateSnapshot
{
    double bpm = 120.0;
    bool isPlaying = false;
    double sampleRate = 44100.0;
    int timeSigNum = 4;
    int timeSigDen = 4;

    juce::var toVar() const
    {
        auto* obj = new juce::DynamicObject();
        obj->setProperty("bpm", std::round(bpm * 100.0) / 100.0);
        obj->setProperty("is_playing", isPlaying);
        obj->setProperty("sample_rate", sampleRate);
        obj->setProperty("time_sig_num", timeSigNum);
        obj->setProperty("time_sig_den", timeSigDen);
        return juce::var(obj);
    }
};

struct ScheduledNoteSpec
{
    int midiNote = 60;
    float velocity = 0.85f;
    double startMs = 0.0;
    double durationMs = 500.0;
    int channel = 1;
};

inline juce::String detectDawHostName(const juce::String& fallbackStandaloneName)
{
    juce::PluginHostType host;
    if (host.isAbletonLive()) return "Ableton Live";
    if (host.isFruityLoops()) return "FL Studio";
    if (host.isLogic()) return "Logic Pro";
    if (host.isReaper()) return "Reaper";
    if (host.isCubase()) return "Cubase";
    if (host.isStudioOne()) return "Studio One";
    if (host.isBitwigStudio()) return "Bitwig Studio";
    if (host.isProTools()) return "Pro Tools";
    const char* desc = host.getHostDescription();
    if (desc != nullptr)
    {
        auto d = juce::String(desc).trim();
        if (d.isNotEmpty() && !d.equalsIgnoreCase("Unknown"))
            return d;
    }
    return fallbackStandaloneName.isNotEmpty() ? fallbackStandaloneName : juce::String("Standalone");
}

} // namespace patask
