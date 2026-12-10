#pragma once

#include "../core/PataskBridgeClient.h"
#if PATASK_BRIDGE_ENABLE_AUDIO
 #include "../audio/PataskSpectralMeter.h"
#endif
#include <functional>

namespace patask
{

/**
 * Domain-agnostic drop-in JUCE toolbar component for any PaTask-enabled app/plugin:
 *  - Live status indicator LED (Connected / Pairing / Error / Disconnected)
 *  - 1-click "Connect PaTask" button (opens browser pairing + status + AI activity menu)
 *  - Cloud / Local / Custom server switcher
 *  - Suggest / Assisted / Autonomous mode selector
 *  - Apply AI (queued count) & Undo AI buttons
 *  - Generic live status / domain metrics readout (CAD, 3D, Audio, EDA, etc.)
 */
class BridgeBarComponent : public juce::Component,
                           private juce::Timer
{
public:
    explicit BridgeBarComponent(BridgeClient& clientRef)
        : bridge(clientRef)
    {
        initControls();
    }

#if PATASK_BRIDGE_ENABLE_AUDIO
    BridgeBarComponent(BridgeClient& clientRef,
                       SpectralMeter* meterPtr)
        : bridge(clientRef)
    {
        initControls();
        if (meterPtr != nullptr)
            attachSpectralMeter(meterPtr);
    }

    void attachSpectralMeter(SpectralMeter* meterPtr)
    {
        if (meterPtr == nullptr)
        {
            telemetrySummaryProvider = nullptr;
            telemetryTooltipProvider = nullptr;
            return;
        }
        telemetrySummaryProvider = [this, meterPtr]() {
            const juce::String extra = extraTelemetryProvider ? extraTelemetryProvider() : juce::String();
            return meterPtr->formatCompactSummary(extra);
        };
        telemetryTooltipProvider = [meterPtr]() {
            return meterPtr->formatDetailedTooltip();
        };
    }
#endif

    void setTelemetryProvider(std::function<juce::String()> summaryProvider,
                              std::function<juce::String()> tooltipProvider = nullptr)
    {
        telemetrySummaryProvider = std::move(summaryProvider);
        telemetryTooltipProvider = std::move(tooltipProvider);
    }

    ~BridgeBarComponent() override
    {
        stopTimer();
    }

private:
    void initControls()
    {
        addAndMakeVisible(connectBtn);
        addAndMakeVisible(serverBtn);
        addAndMakeVisible(modeCombo);
        addAndMakeVisible(applyBtn);
        addAndMakeVisible(undoBtn);
        addAndMakeVisible(telemetryLabel);

        modeCombo.addItem("Suggest", 1);
        modeCombo.addItem("Assisted", 2);
        modeCombo.addItem("Auto", 3);
        syncModeComboFromBridge();

        modeCombo.onChange = [this]() {
            int id = modeCombo.getSelectedId();
            juce::String mode = (id == 1) ? "suggest" : (id == 3 ? "autonomous" : "assisted");
            bridge.setControlMode(mode);
            if (onStatusMessage)
                onStatusMessage("PaTask mode: " + mode);
        };

        connectBtn.onClick = [this]() { handleConnectClick(); };
        serverBtn.onClick = [this]() { showServerMenu(); };
        applyBtn.onClick = [this]() {
            bridge.applyPendingSuggestion();
            refreshUi();
        };
        undoBtn.onClick = [this]() {
            bridge.undoLastAiAction();
            refreshUi();
        };

        telemetryLabel.setJustificationType(juce::Justification::centredRight);
        telemetryLabel.setFont(juce::FontOptions(11.5f));

        applyAccentColour(accentColour);
        refreshUi();
        startTimer(250);
    }

public:

    void applyAccentColour(juce::Colour c)
    {
        accentColour = c;
        connectBtn.setColour(juce::TextButton::textColourOffId, c);
        serverBtn.setColour(juce::TextButton::textColourOffId, c);
        applyBtn.setColour(juce::TextButton::textColourOffId, c);
        undoBtn.setColour(juce::TextButton::textColourOffId, c);
        modeCombo.setColour(juce::ComboBox::textColourId, c);
        modeCombo.setColour(juce::ComboBox::arrowColourId, c);
        telemetryLabel.setColour(juce::Label::textColourId, c.withAlpha(0.85f));
        repaint();
    }

    void setExtraTelemetryProvider(std::function<juce::String()> provider)
    {
        extraTelemetryProvider = std::move(provider);
    }

    std::function<void(const juce::String&)> onStatusMessage;

    void refreshUi()
    {
        const auto st = bridge.getConnectionState();
        const auto txt = bridge.getStatusText();

        if (st == ConnectionState::Connected)
            connectBtn.setButtonText("PaTask: Online");
        else if (st == ConnectionState::Pairing)
            connectBtn.setButtonText(txt.isNotEmpty() ? txt : "Pairing...");
        else if (st == ConnectionState::Error)
            connectBtn.setButtonText("Retry PaTask");
        else
            connectBtn.setButtonText("Connect PaTask");

        const auto srv = bridge.getApiBaseUrl();
        serverBtn.setButtonText(isLocalhostBridgeUrl(srv) ? "Local" : "Cloud");

        const int pendingCount = bridge.getPendingSuggestionCount();
        applyBtn.setEnabled(pendingCount > 0);
        applyBtn.setButtonText(pendingCount > 1 ? ("Apply AI (" + juce::String(pendingCount) + ")") : "Apply AI");
        if (pendingCount > 0)
            applyBtn.setTooltip("Apply queued AI proposals: " + bridge.getPendingSuggestionSummary());
        else
            applyBtn.setTooltip("Apply AI proposals staged in Suggest mode");

        undoBtn.setEnabled(bridge.canUndoAi());
        syncModeComboFromBridge();
        repaint();
    }

    void paint(juce::Graphics& g) override
    {
        const auto st = bridge.getConnectionState();
        juce::Colour dotCol = juce::Colours::grey;
        if (st == ConnectionState::Connected) dotCol = juce::Colour(0xff22c55e);
        else if (st == ConnectionState::Pairing) dotCol = juce::Colour(0xfff59e0b);
        else if (st == ConnectionState::Error) dotCol = juce::Colour(0xffef4444);

        const auto cb = connectBtn.getBounds();
        g.setColour(dotCol);
        g.fillEllipse((float)cb.getX() - 11.0f, (float)cb.getCentreY() - 4.0f, 8.0f, 8.0f);
    }

    void resized() override
    {
        auto area = getLocalBounds();
        area.removeFromLeft(14); // Status indicator dot

        const bool compact = getWidth() < 640;
        connectBtn.setBounds(area.removeFromLeft(compact ? 118 : 145).reduced(1, 1));
        serverBtn.setBounds(area.removeFromLeft(compact ? 46 : 56).reduced(1, 1));
        modeCombo.setBounds(area.removeFromLeft(compact ? 76 : 112).reduced(1, 1));
        applyBtn.setBounds(area.removeFromLeft(compact ? 60 : 72).reduced(1, 1));
        undoBtn.setBounds(area.removeFromLeft(compact ? 58 : 70).reduced(1, 1));
        telemetryLabel.setBounds(area.reduced(4, 1));
    }

private:
    void syncModeComboFromBridge()
    {
        const auto mode = bridge.getControlMode();
        const int targetId = (mode == "suggest") ? 1 : (mode == "autonomous" ? 3 : 2);
        if (modeCombo.getSelectedId() != targetId)
            modeCombo.setSelectedId(targetId, juce::dontSendNotification);
    }

    void handleConnectClick()
    {
        const auto st = bridge.getConnectionState();
        if (st == ConnectionState::Disconnected || st == ConnectionState::Error)
        {
            bridge.startPairing();
            refreshUi();
        }
        else if (st == ConnectionState::Pairing)
        {
            juce::PopupMenu m;
            auto code = bridge.getPendingUserCode();
            if (code.isNotEmpty())
                m.addItem(1, "Copy Code (" + code + ")");
            m.addItem(2, "Cancel Pairing");
            m.addSeparator();
            m.addItem(3, "Configure Server...");
            juce::Component::SafePointer<BridgeBarComponent> safeThis(this);
            m.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&connectBtn), [safeThis, code](int r) {
                if (safeThis == nullptr) return;
                if (r == 1 && code.isNotEmpty()) juce::SystemClipboard::copyTextToClipboard(code);
                else if (r == 2) safeThis->bridge.cancelPairing();
                else if (r == 3) safeThis->showServerMenu();
                safeThis->refreshUi();
            });
        }
        else
        {
            juce::PopupMenu m;
            const auto feUrl = bridge.getFrontendBaseUrl();
            const bool isLocalFe = isLocalhostBridgeUrl(feUrl);
            m.addItem(1, isLocalFe ? "Open PaTask (Local)" : "Open PaTask (patask.app)");
            m.addItem(2, "Sync State Now");
            const int pendingCount = bridge.getPendingSuggestionCount();
            if (pendingCount > 0)
                m.addItem(5, "Dismiss Pending AI (" + juce::String(pendingCount) + ")");

            const auto activity = bridge.getRecentActivity();
            if (!activity.empty())
            {
                juce::PopupMenu actMenu;
                const size_t maxItems = juce::jmin<size_t>(10, activity.size());
                for (size_t i = 0; i < maxItems; ++i)
                {
                    const auto& entry = activity[i];
                    juce::String line = (entry.ok ? "[OK] " : "[ERR] ") + entry.action;
                    if (entry.summary.isNotEmpty())
                        line += " - " + entry.summary.substring(0, 48);
                    actMenu.addItem(100 + (int)i, line, false, false);
                }
                m.addSubMenu("Recent AI Activity (" + juce::String((int)activity.size()) + ")", actMenu);
            }

            m.addSeparator();
            m.addItem(3, "Configure Server...");
            m.addItem(4, "Disconnect");
            juce::Component::SafePointer<BridgeBarComponent> safeThis(this);
            m.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&connectBtn), [safeThis, feUrl](int r) {
                if (safeThis == nullptr) return;
                if (r == 1 && isSafeBridgeUrl(feUrl)) juce::URL(feUrl).launchInDefaultBrowser();
                else if (r == 2) safeThis->bridge.wakeUp();
                else if (r == 3) safeThis->showServerMenu();
                else if (r == 4) safeThis->bridge.disconnect();
                else if (r == 5) safeThis->bridge.dismissPendingSuggestions();
                safeThis->refreshUi();
            });
        }
    }

    void showServerMenu()
    {
        const auto current = bridge.getApiBaseUrl();
        const auto currentHost = extractUrlHost(current);
        const bool isCloudHost = (currentHost == "api.patask.app");
        const bool isLocalHost = (current == "http://localhost:8000" || current == "http://127.0.0.1:8000");
        juce::PopupMenu m;
        m.addItem(1, "PaTask Cloud (https://api.patask.app)", true, isCloudHost);
        m.addItem(2, "PaTask Local Dev (http://localhost:8000)", true, isLocalHost);
        m.addSeparator();
        m.addItem(3, "Custom Server URL...");

        juce::Component::SafePointer<BridgeBarComponent> safeThis(this);
        m.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&serverBtn), [safeThis](int r) {
            if (safeThis == nullptr) return;
            if (r == 1)
            {
                safeThis->bridge.setApiBaseUrl("https://api.patask.app");
                if (safeThis->onStatusMessage) safeThis->onStatusMessage("Server: api.patask.app");
                safeThis->refreshUi();
            }
            else if (r == 2)
            {
                safeThis->bridge.setApiBaseUrl("http://localhost:8000");
                if (safeThis->onStatusMessage) safeThis->onStatusMessage("Server: localhost:8000");
                safeThis->refreshUi();
            }
            else if (r == 3)
            {
                auto* aw = new juce::AlertWindow("PaTask Server URL",
                                                 "Enter the base URL of your PaTask API server:",
                                                 juce::AlertWindow::NoIcon);
                aw->addTextEditor("url", safeThis->bridge.getApiBaseUrl(), "API URL:");
                aw->addButton("Save", 1, juce::KeyPress(juce::KeyPress::returnKey));
                aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
                juce::Component::SafePointer<juce::AlertWindow> safeAw(aw);
                aw->enterModalState(true, juce::ModalCallbackFunction::create([safeThis, safeAw](int res) {
                    if (safeThis != nullptr && safeAw != nullptr && res == 1)
                    {
                        auto entered = safeAw->getTextEditorContents("url").trim();
                        if (isSafeBridgeUrl(entered, false))
                        {
                            safeThis->bridge.setApiBaseUrl(entered);
                            if (safeThis->onStatusMessage) safeThis->onStatusMessage("Server updated.");
                            safeThis->refreshUi();
                        }
                        else if (safeThis->onStatusMessage)
                        {
                            safeThis->onStatusMessage("Blocked insecure URL (use https:// or http://localhost).");
                        }
                    }
                }), true);
            }
        });
    }

    void timerCallback() override
    {
        if (telemetrySummaryProvider)
        {
            telemetryLabel.setText(telemetrySummaryProvider(), juce::dontSendNotification);
            if (telemetryTooltipProvider)
                telemetryLabel.setTooltip(telemetryTooltipProvider());
        }
        else if (extraTelemetryProvider)
        {
            telemetryLabel.setText(extraTelemetryProvider(), juce::dontSendNotification);
        }
    }

    BridgeClient& bridge;
    juce::Colour accentColour { 0xff00d4ff };
    std::function<juce::String()> telemetrySummaryProvider;
    std::function<juce::String()> telemetryTooltipProvider;
    std::function<juce::String()> extraTelemetryProvider;

    juce::TextButton connectBtn { "Connect PaTask" };
    juce::TextButton serverBtn { "Cloud" };
    juce::ComboBox modeCombo;
    juce::TextButton applyBtn { "Apply AI" };
    juce::TextButton undoBtn { "Undo AI" };
    juce::Label telemetryLabel { {}, "" };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BridgeBarComponent)
};

} // namespace patask
