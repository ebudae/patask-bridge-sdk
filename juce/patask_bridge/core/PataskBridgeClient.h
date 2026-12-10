#pragma once

#include "PataskTypes.h"
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

namespace patask
{

/**
 * Shared native HTTPS bridge client for JUCE desktop applications and plugins.
 *
 * Handles:
 *  - 1-click device pairing against PaTask Cloud (https://api.patask.app) or Local (http://localhost:8000)
 *  - Persistent token & mode storage in <AppData>/<folder>/patask.xml (atomic 0600 / DPAPI / optional Keychain)
 *  - Long-polling command queue on a background thread (zero OpenSSL, uses NSURLSession / WinHTTP)
 *  - Self-declaring capability manifest so PaTask AI and UI auto-discover tool commands
 *  - Built-in Suggest / Assisted / Autonomous staging + Apply AI + Undo AI hook
 */
class BridgeClient : private juce::Thread
{
public:
    using CommandHandler = std::function<CommandResult(const juce::var& params)>;

    explicit BridgeClient(BridgeConfig config = {});
    ~BridgeClient() override;

    // Lifecycle
    void start();
    void stop();
    void wakeUp();

    // 1-click pairing
    void startPairing(const juce::String& hostName = {}, const juce::String& trackName = {});
    void cancelPairing();
    void disconnect();

    // Configuration
    void setApiBaseUrl(const juce::String& url);
    juce::String getApiBaseUrl() const;
    juce::String getFrontendBaseUrl() const;

    void setControlMode(const juce::String& mode); // "suggest" | "assisted" | "autonomous"
    juce::String getControlMode() const;

    void setHostContext(const juce::String& hostName, const juce::String& trackName = {});
    const BridgeConfig& getConfig() const { return config; }

    // Per-instance DAW state persistence (prevents multi-instance session collisions in the same DAW project)
    void saveInstanceState(juce::XmlElement& parentXml) const;
    void loadInstanceState(const juce::XmlElement& parentXml);

    // Command & Capability registration (thread-safe)
    void registerCommand(CapabilitySpec spec, CommandHandler handler);
    void clearCommands();
    juce::var buildCapabilitiesVar() const;

    // Optional fallback command handler for plugins with custom dynamic routing
    void setFallbackCommandHandler(std::function<CommandResult(const juce::String& action, const juce::var& params)> fn);

    // State snapshot builder (called on background thread -> must be thread-safe!)
    void setStateSnapshotBuilder(std::function<juce::var()> builder);

    // UI status notifications (invoked asynchronously on JUCE Message Thread)
    void setStatusChangedCallback(std::function<void()> cb);

    // Suggest mode proposal queue & Undo AI integration
    bool hasPendingSuggestion() const;
    int getPendingSuggestionCount() const;
    juce::String getPendingSuggestionSummary() const;
    juce::StringArray getPendingSuggestionSummaries() const;
    CommandResult applyPendingSuggestion();
    void dismissPendingSuggestions();

    void setUndoCallbacks(std::function<bool()> canUndoFn, std::function<void()> performUndoFn);
    bool canUndoAi() const;
    void undoLastAiAction();

    // Upload exported files (WAV bounce, presets, renders) directly to the linked PaTask project
    CommandResult uploadArtifact(const juce::File& file,
                                 const juce::String& kind = "audio_wav",
                                 const juce::String& contentType = "audio/wav",
                                 const juce::var& metadata = {});

    // Recent AI activity ring buffer (last 20 commands, newest first)
    std::vector<ActivityEntry> getRecentActivity() const;

    // Direct execution — respects Suggest mode unless forceApply=true
    CommandResult dispatchCommandOnMessageThread(const juce::String& action,
                                                 const juce::var& params,
                                                 bool forceApply = false);

    // Status inspection (thread-safe)
    ConnectionState getConnectionState() const;
    juce::String getStatusText() const;
    juce::String getPendingUserCode() const;
    juce::String getSessionId() const;
    bool isConnected() const { return getConnectionState() == ConnectionState::Connected; }

private:
    void run() override;
    void loadConfig();
    void saveConfig();

    struct HttpResponse
    {
        int statusCode = 0;
        juce::String body;
        bool networkOk = false;
    };

    HttpResponse postJson(const juce::String& endpointPath,
                          const juce::var& jsonPayload,
                          const juce::String& bearerToken = {},
                          int timeoutMs = 15000,
                          const juce::String& overrideBaseUrl = {});

    void setState(ConnectionState newState, const juce::String& statusMsg);
    void notifyStatusChangedAsync();
    void recordActivity(const juce::String& action, bool ok, const juce::String& summary);
    bool shouldRunOnMessageThread(const juce::String& action) const;
    CommandResult executeBatchCommand(const juce::var& params, bool forceApply);

    void handleDisconnectStep();
    void handlePairingStep();
    void handleConnectedPollStep();

    struct RegisteredCommand
    {
        CapabilitySpec spec;
        CommandHandler handler;
    };

    BridgeConfig config;

    mutable std::mutex stateMutex;
    ConnectionState state { ConnectionState::Disconnected };
    juce::String statusText { "Disconnected" };
    juce::String apiBaseUrl { "https://api.patask.app" };
    juce::String persistedApiBaseUrl { "https://api.patask.app" };
    juce::String frontendBaseUrl;
    bool apiUrlFromEnv { false };
    juce::String instanceId; // Non-secret UUID stored in DAW project XML; secret token stays ONLY in local 0600 patask.xml
    juce::String sessionToken;
    juce::String sessionId;
    juce::String projectId;
    juce::String controlMode { "assisted" };
    juce::String hostName { "DAW" };
    juce::String trackName;
    juce::String pendingDisconnectToken;
    juce::String pendingDisconnectApiBaseUrl;

    bool pairingRequested { false };
    juce::String pendingDeviceCode;
    juce::String pendingUserCode;
    juce::int64 pairingExpiresAtMs { 0 };

    // Command registry + delta capability revision tracking
    mutable std::mutex commandsMutex;
    std::vector<RegisteredCommand> commands;
    std::function<CommandResult(const juce::String&, const juce::var&)> fallbackHandler;
    std::atomic<uint64_t> capabilitiesRevision { 1 };
    std::atomic<uint64_t> lastSentCapabilitiesRevision { 0 };

    // Snapshot & UI callbacks
    mutable std::mutex callbacksMutex;
    std::function<juce::var()> stateSnapshotBuilder;
    std::function<void()> statusChangedCallback;
    std::function<bool()> canUndoCallback;
    std::function<void()> performUndoCallback;

    // Suggest mode staged proposals queue
    mutable std::mutex suggestionMutex;
    std::vector<StagedProposal> pendingSuggestions;

    // Recent AI activity ring buffer
    mutable std::mutex activityMutex;
    std::vector<ActivityEntry> recentActivity;

    juce::WaitableEvent wakeEvent;
    std::atomic<int> consecutivePollErrors { 0 };
    std::atomic<int> inFlightMessageCallbacks { 0 };
    std::shared_ptr<std::atomic<bool>> aliveToken { std::make_shared<std::atomic<bool>>(true) };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BridgeClient)
};

} // namespace patask
