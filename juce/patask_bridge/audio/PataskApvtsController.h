#pragma once

#include "PataskAudioTypes.h"
#include "../core/PataskBridgeClient.h"
#include <atomic>
#include <cmath>

namespace patask
{

/**
 * Drop-in controller that exposes any JUCE AudioProcessorValueTreeState (APVTS)
 * + UndoManager to PaTask AI in 1 line of code:
 *   - synth.get_parameters (full parameter introspection with min/max/choices)
 *   - synth.set_parameters (numeric + choice label support inside 1 Undo transaction)
 *   - synth.init_patch     (reset all params to default inside 1 Undo transaction)
 */
class ApvtsController
{
public:
    ApvtsController(juce::AudioProcessor& proc,
                    juce::AudioProcessorValueTreeState& apvts,
                    juce::UndoManager* undoManagerPtr = nullptr)
        : processor(proc),
          treeState(apvts),
          undoMgr(undoManagerPtr)
    {
    }

    bool setParameterValue(const juce::String& pid, const juce::var& val, juce::String& appliedText)
    {
        auto* ranged = treeState.getParameter(pid);
        if (ranged == nullptr)
            return false;

        if (auto* choice = dynamic_cast<juce::AudioParameterChoice*>(ranged))
        {
            if (val.isString())
            {
                const auto target = val.toString().trim();
                for (int idx = 0; idx < choice->choices.size(); ++idx)
                {
                    if (choice->choices[idx].equalsIgnoreCase(target))
                    {
                        choice->setValueNotifyingHost(choice->convertTo0to1((float)idx));
                        appliedText = choice->choices[idx];
                        return true;
                    }
                }
            }
            const int idx = juce::jlimit(0, juce::jmax(0, choice->choices.size() - 1), (int)val);
            choice->setValueNotifyingHost(choice->convertTo0to1((float)idx));
            appliedText = choice->choices[idx];
            return true;
        }
        if (auto* boolP = dynamic_cast<juce::AudioParameterBool*>(ranged))
        {
            const bool b = val.isString()
                               ? (val.toString().equalsIgnoreCase("true") || val.toString() == "1" || val.toString().equalsIgnoreCase("on"))
                               : (bool)val;
            boolP->setValueNotifyingHost(b ? 1.0f : 0.0f);
            appliedText = b ? "true" : "false";
            return true;
        }

        const float rawVal = (float)val;
        if (!std::isfinite(rawVal))
            return false;
        const float norm = ranged->convertTo0to1(rawVal);
        if (!std::isfinite(norm))
            return false;
        ranged->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        appliedText = ranged->getCurrentValueAsText();
        return true;
    }

    void resetAllToDefault()
    {
        if (undoMgr != nullptr)
            undoMgr->beginNewTransaction("Init Patch");
        for (auto* p : processor.getParameters())
        {
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
                ranged->setValueNotifyingHost(ranged->getDefaultValue());
        }
    }

    bool canUndoAi() const
    {
        return undoMgr != nullptr && aiUndoCount.load() > 0 && undoMgr->canUndo();
    }

    void undoLastAiAction()
    {
        if (undoMgr != nullptr && undoMgr->canUndo())
        {
            undoMgr->undo();
            int cur = aiUndoCount.load();
            if (cur > 0)
                aiUndoCount.store(cur - 1);
        }
    }

    void recordAiUndoTransaction() { aiUndoCount.fetch_add(1); }

    void registerStandardCommands(BridgeClient& bridge,
                                  const juce::String& prefix = "synth",
                                  std::function<juce::String()> getActivePresetName = nullptr)
    {
        bridge.setUndoCallbacks(
            [this]() { return canUndoAi(); },
            [this]() { undoLastAiAction(); }
        );

        // 1. <prefix>.get_parameters
        {
            CapabilitySpec spec;
            spec.action = prefix + ".get_parameters";
            spec.title = "Inspect Parameters";
            spec.description = "Inspect available plugin parameters, current values, ranges, and choice options.";
            spec.mutating = false;
            spec.params = {
                { "filter", "string", "Substring filter on parameter ID or name (e.g. LP, Osc1, LFO)", false, {} },
                { "prefix", "string", "Exact prefix filter on parameter ID", false, {} },
                { "non_default_only", "boolean", "Only return parameters differing from default", false, false },
                { "limit", "number", "Max parameters to return (1..200)", false, 80 },
            };

            bridge.registerCommand(std::move(spec), [this, getActivePresetName](const juce::var& params) -> CommandResult {
                const auto filterStr = params.getProperty("filter", "").toString().toLowerCase();
                const auto prefixStr = params.getProperty("prefix", "").toString().toLowerCase();
                const bool nonDefaultOnly = (bool)params.getProperty("non_default_only", false);
                const int limit = juce::jlimit(1, 200, (int)params.getProperty("limit", 80));

                juce::Array<juce::var> list;
                for (auto* p : processor.getParameters())
                {
                    auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p);
                    if (ranged == nullptr) continue;

                    const auto pid = ranged->getParameterID();
                    const auto pname = ranged->getName(64);
                    if (prefixStr.isNotEmpty() && !pid.toLowerCase().startsWith(prefixStr)) continue;
                    if (filterStr.isNotEmpty() && !pid.toLowerCase().contains(filterStr) && !pname.toLowerCase().contains(filterStr)) continue;

                    const float normVal = ranged->getValue();
                    const float defNorm = ranged->getDefaultValue();
                    if (nonDefaultOnly && std::abs(normVal - defNorm) < 1.0e-4f) continue;

                    auto range = ranged->getNormalisableRange();
                    auto* item = new juce::DynamicObject();
                    item->setProperty("id", pid);
                    item->setProperty("name", pname);
                    item->setProperty("value", std::round((double)ranged->convertFrom0to1(normVal) * 10000.0) / 10000.0);
                    item->setProperty("default_value", std::round((double)ranged->convertFrom0to1(defNorm) * 10000.0) / 10000.0);
                    item->setProperty("min", range.start);
                    item->setProperty("max", range.end);
                    item->setProperty("text", ranged->getCurrentValueAsText());

                    if (auto* choice = dynamic_cast<juce::AudioParameterChoice*>(ranged))
                    {
                        juce::Array<juce::var> choicesArr;
                        for (const auto& c : choice->choices)
                            choicesArr.add(c);
                        item->setProperty("choices", juce::var(choicesArr));
                    }

                    list.add(juce::var(item));
                    if (list.size() >= limit)
                        break;
                }

                auto* out = new juce::DynamicObject();
                out->setProperty("total_parameters", processor.getParameters().size());
                out->setProperty("returned", list.size());
                if (getActivePresetName)
                    out->setProperty("active_preset", getActivePresetName());
                out->setProperty("parameters", juce::var(list));
                return CommandResult::success(juce::var(out));
            });
        }

        // 2. <prefix>.set_parameters
        {
            CapabilitySpec spec;
            spec.action = prefix + ".set_parameters";
            spec.title = "Set Parameters";
            spec.description = "Update one or more plugin parameters live (supports numbers or choice labels) with 1-click Undo AI.";
            spec.mutating = true;
            spec.params = {
                { "params", "object", "Map of { parameter_id: value_or_choice_label }", true, {} },
            };

            bridge.registerCommand(std::move(spec), [this](const juce::var& params) -> CommandResult {
                juce::var paramMapVar = params.hasProperty("params") ? params.getProperty("params", juce::var()) : params;
                auto* mapObj = paramMapVar.getDynamicObject();
                if (mapObj == nullptr)
                    return CommandResult::failure("Expected params object { param_id: value }.");

                if (undoMgr != nullptr)
                    undoMgr->beginNewTransaction("PaTask AI Patch");

                auto* appliedObj = new juce::DynamicObject();
                juce::Array<juce::var> unknownIds;
                int appliedCount = 0;

                for (const auto& kv : mapObj->getProperties())
                {
                    const auto pid = kv.name.toString();
                    if (pid.startsWith("_")) continue;

                    juce::String appliedText;
                    if (setParameterValue(pid, kv.value, appliedText))
                    {
                        appliedObj->setProperty(pid, appliedText);
                        appliedCount++;
                    }
                    else
                    {
                        unknownIds.add(pid);
                    }
                }

                if (appliedCount > 0)
                    recordAiUndoTransaction();

                auto* out = new juce::DynamicObject();
                out->setProperty("staged", false);
                out->setProperty("applied_count", appliedCount);
                out->setProperty("applied", juce::var(appliedObj));
                if (!unknownIds.isEmpty())
                    out->setProperty("unknown_ids", juce::var(unknownIds));
                return CommandResult::success(juce::var(out));
            });
        }

        // 3. <prefix>.init_patch
        {
            CapabilitySpec spec;
            spec.action = prefix + ".init_patch";
            spec.title = "Reset / Init Patch";
            spec.description = "Reset all plugin parameters back to clean defaults.";
            spec.mutating = true;

            bridge.registerCommand(std::move(spec), [this](const juce::var&) -> CommandResult {
                resetAllToDefault();
                recordAiUndoTransaction();
                auto* out = new juce::DynamicObject();
                out->setProperty("ok", true);
                return CommandResult::success(juce::var(out));
            });
        }
    }

private:
    juce::AudioProcessor& processor;
    juce::AudioProcessorValueTreeState& treeState;
    juce::UndoManager* undoMgr { nullptr };
    std::atomic<int> aiUndoCount { 0 };
};

} // namespace patask
