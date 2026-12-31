#pragma once

#include "PataskAudioTypes.h"
#include "../core/PataskBridgeClient.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

namespace patask
{

/**
 * Lock-free audio-thread MIDI scheduler allowing PaTask AI to audition notes,
 * chords, or timed MIDI sequences inside any synth/instrument plugin.
 */
class MidiNoteInjector
{
public:
    static constexpr size_t kMaxScheduledNotes = 256;

    void prepare(double sr)
    {
        sampleRate.store((std::isfinite(sr) && sr > 8000.0 && sr <= 768000.0) ? sr : 44100.0);
        scratchMidi.ensureSize(4096);
        cancelPendingWithoutAllNotesOff();
    }

    void scheduleNotes(const std::vector<ScheduledNoteSpec>& notes)
    {
        if (notes.empty())
            return;

        const double sr = sampleRate.load();
        const uint64_t myGen = cancelGeneration.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(mutex);
        const bool needAllNotesOff = hasPending.load(std::memory_order_acquire)
            && scheduledGeneration == myGen
            && nextEventIdx > 0;
        events.clear();
        nextEventIdx = 0;
        cursor = 0;

        const size_t count = std::min(notes.size(), kMaxScheduledNotes);
        events.reserve(count * 2);
        for (size_t i = 0; i < count; ++i)
        {
            const auto& n = notes[i];
            const int midiNote = juce::jlimit(0, 127, n.midiNote);
            const int channel = juce::jlimit(1, 16, n.channel);
            const float velocity = std::isfinite(n.velocity) ? juce::jlimit(0.05f, 1.0f, n.velocity) : 0.85f;
            const double startMs = std::isfinite(n.startMs) ? juce::jlimit(0.0, 60000.0, n.startMs) : 0.0;
            const double durationMs = std::isfinite(n.durationMs) ? juce::jlimit(30.0, 15000.0, n.durationMs) : 500.0;

            const juce::int64 onSample = (juce::int64)std::llround((startMs / 1000.0) * sr);
            const juce::int64 offSample = (juce::int64)std::llround(((startMs + durationMs) / 1000.0) * sr);
            events.push_back({ onSample, juce::MidiMessage::noteOn(channel, midiNote, velocity) });
            events.push_back({ juce::jmax(onSample + 64, offSample), juce::MidiMessage::noteOff(channel, midiNote) });
        }

        std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
            return a.sampleOffset < b.sampleOffset;
        });

        if (cancelGeneration.load(std::memory_order_acquire) == myGen)
        {
            scheduledGeneration = myGen;
            if (needAllNotesOff)
                armAllNotesOffForGeneration(myGen);
            hasPending.store(true, std::memory_order_release);
        }
        else
        {
            events.clear();
            hasPending.store(false, std::memory_order_release);
        }
    }

    /**
     * Strictly lock-free & RT-safe cancellation of any pending AI MIDI notes without
     * arming CC123 All-Notes-Off (for audio-thread reset/bypass/panic paths that
     * already flush active synth voices directly).
     */
    void cancelPendingWithoutAllNotesOff() noexcept
    {
        cancelGeneration.fetch_add(1, std::memory_order_acq_rel);
        allNotesOffGeneration.store(0, std::memory_order_release);
        hasPending.store(false, std::memory_order_release);
    }

    /**
     * Drains any bridge-requested All-Notes-Off flag so a synth can flush active
     * voices strictly BEFORE sample-0 host/keyboard/AI NoteOn events are processed.
     */
    bool consumePendingAllNotesOff() noexcept
    {
        const uint64_t gen = allNotesOffGeneration.exchange(0, std::memory_order_acq_rel);
        return gen != 0 && gen == cancelGeneration.load(std::memory_order_acquire);
    }

    void stopAllNotes()
    {
        const uint64_t stopGen = cancelGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        hasPending.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex);
            events.clear();
            nextEventIdx = 0;
            cursor = 0;
        }
        armAllNotesOffForGeneration(stopGen);
    }

    void injectIntoBlock(juce::MidiBuffer& midiMessages, int numSamples)
    {
        if (consumePendingAllNotesOff())
        {
            if (midiMessages.isEmpty())
            {
                for (int ch = 1; ch <= 16; ++ch)
                    midiMessages.addEvent(juce::MidiMessage::allNotesOff(ch), 0);
            }
            else
            {
                // Prepend CC123 strictly BEFORE any sample-0 host/keyboard NoteOn events!
                scratchMidi.clear();
                for (int ch = 1; ch <= 16; ++ch)
                    scratchMidi.addEvent(juce::MidiMessage::allNotesOff(ch), 0);
                for (const auto meta : midiMessages)
                    scratchMidi.addEvent(meta.data, meta.numBytes, meta.samplePosition);
                midiMessages.swapWith(scratchMidi);
            }
        }

        if (!hasPending.load(std::memory_order_acquire))
            return;

        std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (!lock.owns_lock())
            return;

        if (scheduledGeneration != cancelGeneration.load(std::memory_order_acquire))
        {
            nextEventIdx = events.size();
            cursor = 0;
            hasPending.store(false, std::memory_order_release);
            return;
        }

        const juce::int64 blockStart = cursor;
        const juce::int64 blockEnd = blockStart + numSamples;

        while (nextEventIdx < events.size() && events[nextEventIdx].sampleOffset < blockEnd)
        {
            const auto& ev = events[nextEventIdx];
            const int relPos = (int)juce::jlimit<juce::int64>(0, juce::jmax(0, numSamples - 1), ev.sampleOffset - blockStart);
            midiMessages.addEvent(ev.message, relPos);
            ++nextEventIdx;
        }

        cursor = blockEnd;
        if (nextEventIdx >= events.size())
        {
            cursor = 0;
            nextEventIdx = 0;
            hasPending.store(false, std::memory_order_release);
        }
    }

    static std::vector<ScheduledNoteSpec> parseNotesFromVar(const juce::var& params)
    {
        auto safeFloat = [](const juce::var& v, float fallback, float lo, float hi) -> float {
            const float f = (float)v;
            return std::isfinite(f) ? juce::jlimit(lo, hi, f) : fallback;
        };
        auto safeDouble = [](const juce::var& v, double fallback, double lo, double hi) -> double {
            const double d = (double)v;
            return std::isfinite(d) ? juce::jlimit(lo, hi, d) : fallback;
        };

        std::vector<ScheduledNoteSpec> out;

        if (auto* arr = params.getProperty("notes", juce::var()).getArray())
        {
            const float defaultVel = safeFloat(params.getProperty("velocity", 0.85), 0.85f, 0.05f, 1.0f);
            const double defaultDur = safeDouble(params.getProperty("duration_ms", 600.0), 600.0, 30.0, 15000.0);
            for (const auto& item : *arr)
            {
                if (out.size() >= kMaxScheduledNotes)
                    break;
                if (item.isInt() || item.isInt64() || item.isDouble())
                {
                    ScheduledNoteSpec s;
                    s.midiNote = juce::jlimit(0, 127, (int)item);
                    s.velocity = defaultVel;
                    s.durationMs = defaultDur;
                    out.push_back(s);
                }
                else if (item.isObject())
                {
                    ScheduledNoteSpec s;
                    s.midiNote = juce::jlimit(0, 127, (int)item.getProperty("midi", item.getProperty("note", 60)));
                    s.velocity = safeFloat(item.getProperty("velocity", 0.85), 0.85f, 0.05f, 1.0f);
                    s.startMs = safeDouble(item.getProperty("start_ms", 0.0), 0.0, 0.0, 60000.0);
                    s.durationMs = safeDouble(item.getProperty("duration_ms", 500.0), 500.0, 30.0, 15000.0);
                    s.channel = juce::jlimit(1, 16, (int)item.getProperty("channel", 1));
                    out.push_back(s);
                }
            }
        }
        else if (auto* chord = params.getProperty("chord", juce::var()).getArray())
        {
            const float vel = safeFloat(params.getProperty("velocity", 0.85), 0.85f, 0.05f, 1.0f);
            const double dur = safeDouble(params.getProperty("duration_ms", 900.0), 900.0, 30.0, 15000.0);
            for (const auto& n : *chord)
            {
                if (out.size() >= kMaxScheduledNotes)
                    break;
                ScheduledNoteSpec s;
                s.midiNote = juce::jlimit(0, 127, (int)n);
                s.velocity = vel;
                s.durationMs = dur;
                out.push_back(s);
            }
        }
        else if (params.hasProperty("midi") || params.hasProperty("note"))
        {
            ScheduledNoteSpec s;
            s.midiNote = juce::jlimit(0, 127, (int)params.getProperty("midi", params.getProperty("note", 60)));
            s.velocity = safeFloat(params.getProperty("velocity", 0.85), 0.85f, 0.05f, 1.0f);
            s.durationMs = safeDouble(params.getProperty("duration_ms", 650.0), 650.0, 30.0, 15000.0);
            out.push_back(s);
        }

        return out;
    }

    void registerCommand(BridgeClient& bridge, const juce::String& actionName = "synth.play_notes")
    {
        CapabilitySpec spec;
        spec.action = actionName;
        spec.title = "Play MIDI Notes";
        spec.description = "Audition a single MIDI note, chord array, or timed sequence inside the plugin.";
        spec.mutating = false;
        spec.params = {
            { "chord", "array", "Array of MIDI note numbers, e.g. [53, 56, 60, 63]", false, {} },
            { "midi", "number", "Single MIDI note number (0..127)", false, {} },
            { "duration_ms", "number", "Note duration in milliseconds", false, 650.0 },
            { "velocity", "number", "Velocity (0.0..1.0)", false, 0.85 },
            { "stop", "boolean", "Stop all active notes immediately", false, false },
        };

        bridge.registerCommand(std::move(spec), [this](const juce::var& params) -> CommandResult {
            if ((bool)params.getProperty("stop", false))
            {
                stopAllNotes();
                auto* out = new juce::DynamicObject();
                out->setProperty("stopped", true);
                return CommandResult::success(juce::var(out));
            }
            auto notes = parseNotesFromVar(params);
            if (notes.empty())
                notes.push_back({ 60, 0.85f, 0.0, 650.0, 1 });
            scheduleNotes(notes);
            auto* out = new juce::DynamicObject();
            out->setProperty("scheduled_notes", (int)notes.size());
            return CommandResult::success(juce::var(out));
        });
    }

private:
    struct Event
    {
        juce::int64 sampleOffset = 0;
        juce::MidiMessage message;
    };

    void armAllNotesOffForGeneration(uint64_t gen) noexcept
    {
        if (gen == 0)
            return;
        uint64_t cur = allNotesOffGeneration.load(std::memory_order_acquire);
        while (cancelGeneration.load(std::memory_order_acquire) == gen && cur < gen)
        {
            if (allNotesOffGeneration.compare_exchange_weak(
                    cur, gen, std::memory_order_acq_rel, std::memory_order_acquire))
                break;
        }
    }

    std::atomic<double> sampleRate { 44100.0 };
    std::mutex mutex;
    std::vector<Event> events;
    size_t nextEventIdx { 0 };
    juce::int64 cursor { 0 };
    uint64_t scheduledGeneration { 0 };
    juce::MidiBuffer scratchMidi;
    std::atomic<uint64_t> cancelGeneration { 1 };
    std::atomic<bool> hasPending { false };
    std::atomic<uint64_t> allNotesOffGeneration { 0 };
};

} // namespace patask
