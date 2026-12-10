#include "PataskBridgeClient.h"
#include <cstring>
#if PATASK_BRIDGE_ENABLE_AUDIO
 #include "../audio/PataskAudioTypes.h"
#endif

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <dpapi.h>
 #ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
  #define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
 #endif
#elif JUCE_MAC || JUCE_LINUX
 #include <cstdio>
 #include <fcntl.h>
 #include <unistd.h>
 #if JUCE_MAC && PATASK_BRIDGE_USE_MAC_KEYCHAIN
  #include <CoreFoundation/CoreFoundation.h>
  #include <Security/Security.h>
 #endif
#endif

namespace patask
{

namespace
{
constexpr size_t kMaxHttpResponseBytes = 4U * 1024U * 1024U;

juce::String normalizeUrl(juce::String url, const juce::String& fallback)
{
    url = url.trim();
    while (url.endsWithChar('/'))
        url = url.dropLastCharacters(1);
    if (!isSafeBridgeUrl(url, false))
    {
        auto fb = fallback.trim();
        while (fb.endsWithChar('/'))
            fb = fb.dropLastCharacters(1);
        return isSafeBridgeUrl(fb, false) ? fb : juce::String("https://api.patask.app");
    }
    return url;
}

juce::String normalizePrefix(juce::String p)
{
    p = p.trim();
    if (p.isEmpty())
        return "/api/bridge";
    if (!p.startsWithChar('/'))
        p = "/" + p;
    while (p.length() > 1 && p.endsWithChar('/'))
        p = p.dropLastCharacters(1);
    return isSafeApiPrefix(p) ? p : juce::String("/api/bridge");
}

bool writeXmlAtomicallyOwnerOnly(const juce::XmlElement& xml, const juce::File& targetFile)
{
    const auto text = xml.toString();
    const auto utf8 = text.toRawUTF8();
    const size_t totalBytes = std::strlen(utf8);
    auto tmpFile = targetFile.getSiblingFile("." + targetFile.getFileName() + "." + juce::Uuid().toString() + ".tmp");

#if JUCE_MAC || JUCE_LINUX
    int flags = O_WRONLY | O_CREAT | O_EXCL;
 #ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
 #endif
    const int fd = ::open(tmpFile.getFullPathName().toRawUTF8(), flags, 0600);
    if (fd < 0)
        return false;

    size_t written = 0;
    bool ok = true;
    while (written < totalBytes)
    {
        const ssize_t n = ::write(fd, utf8 + written, totalBytes - written);
        if (n <= 0)
        {
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0)
        ok = false;
    ::close(fd);

    if (!ok)
    {
        ::unlink(tmpFile.getFullPathName().toRawUTF8());
        return false;
    }
    if (::rename(tmpFile.getFullPathName().toRawUTF8(), targetFile.getFullPathName().toRawUTF8()) != 0)
    {
        ::unlink(tmpFile.getFullPathName().toRawUTF8());
        return false;
    }
    setOwnerOnlyFilePermissions(targetFile);
    return true;
#else
    if (!tmpFile.replaceWithText(text))
    {
        tmpFile.deleteFile();
        return false;
    }
    if (!tmpFile.moveFileTo(targetFile))
    {
        tmpFile.deleteFile();
        return false;
    }
    return true;
#endif
}

juce::String protectSecretForLocalStore(const juce::String& accountKey, const juce::String& plainToken)
{
    if (plainToken.isEmpty())
    {
#if JUCE_MAC && PATASK_BRIDGE_USE_MAC_KEYCHAIN
        CFStringRef service = CFSTR("app.patask.bridge");
        CFStringRef account = CFStringCreateWithCString(kCFAllocatorDefault, accountKey.toRawUTF8(), kCFStringEncodingUTF8);
        if (account != nullptr)
        {
            const void* queryKeys[] = { kSecClass, kSecAttrService, kSecAttrAccount };
            const void* queryVals[] = { kSecClassGenericPassword, service, account };
            CFDictionaryRef query = CFDictionaryCreate(kCFAllocatorDefault, queryKeys, queryVals, 3,
                                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (query != nullptr)
            {
                SecItemDelete(query);
                CFRelease(query);
            }
            CFRelease(account);
        }
#else
        juce::ignoreUnused(accountKey);
#endif
        return {};
    }
#if JUCE_WINDOWS
    // Windows user-scoped DPAPI encryption loaded strictly from System32 (prevents DLL search-order hijacking).
    // Fail-closed: if DPAPI fails, never fall back to persisting plaintext token on disk.
    using CryptProtectFn = BOOL (WINAPI*)(DATA_BLOB*, LPCWSTR, DATA_BLOB*, PVOID, CRYPTPROTECT_PROMPTSTRUCT*, DWORD, DATA_BLOB*);
    if (HMODULE hCrypt = LoadLibraryExW(L"Crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
    {
        auto fn = reinterpret_cast<CryptProtectFn>(GetProcAddress(hCrypt, "CryptProtectData"));
        if (fn != nullptr)
        {
            auto utf8 = plainToken.toRawUTF8();
            DATA_BLOB inBlob{};
            inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(utf8));
            inBlob.cbData = static_cast<DWORD>(std::strlen(utf8));
            DATA_BLOB outBlob{};
            if (fn(&inBlob, L"PaTaskBridgeToken", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) && outBlob.pbData != nullptr)
            {
                juce::MemoryBlock mb(outBlob.pbData, outBlob.cbData);
                LocalFree(outBlob.pbData);
                FreeLibrary(hCrypt);
                return "dpapi:" + mb.toBase64Encoding();
            }
        }
        FreeLibrary(hCrypt);
    }
    juce::ignoreUnused(accountKey);
    return {};
#elif JUCE_MAC && PATASK_BRIDGE_USE_MAC_KEYCHAIN
    CFStringRef service = CFSTR("app.patask.bridge");
    CFStringRef account = CFStringCreateWithCString(kCFAllocatorDefault, accountKey.toRawUTF8(), kCFStringEncodingUTF8);
    auto utf8 = plainToken.toRawUTF8();
    CFDataRef secretData = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8), static_cast<CFIndex>(std::strlen(utf8)));
    bool stored = false;
    if (account != nullptr && secretData != nullptr)
    {
        const void* queryKeys[] = { kSecClass, kSecAttrService, kSecAttrAccount };
        const void* queryVals[] = { kSecClassGenericPassword, service, account };
        CFDictionaryRef query = CFDictionaryCreate(kCFAllocatorDefault, queryKeys, queryVals, 3,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void* updateKeys[] = { kSecValueData };
        const void* updateVals[] = { secretData };
        CFDictionaryRef updateAttrs = CFDictionaryCreate(kCFAllocatorDefault, updateKeys, updateVals, 1,
                                                         &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        OSStatus st = SecItemUpdate(query, updateAttrs);
        if (st == errSecItemNotFound)
        {
            const void* addKeys[] = { kSecClass, kSecAttrService, kSecAttrAccount, kSecValueData, kSecAttrAccessible };
            const void* addVals[] = { kSecClassGenericPassword, service, account, secretData, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly };
            CFDictionaryRef addDict = CFDictionaryCreate(kCFAllocatorDefault, addKeys, addVals, 5,
                                                         &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            st = SecItemAdd(addDict, nullptr);
            if (addDict != nullptr) CFRelease(addDict);
        }
        stored = (st == errSecSuccess);
        if (query != nullptr) CFRelease(query);
        if (updateAttrs != nullptr) CFRelease(updateAttrs);
    }
    if (account != nullptr) CFRelease(account);
    if (secretData != nullptr) CFRelease(secretData);
    // Fail-closed: when Keychain storage is explicitly enabled, never fall back to plaintext on disk.
    return stored ? juce::String("__keychain__") : juce::String();
#else
    juce::ignoreUnused(accountKey);
    return plainToken;
#endif
}

juce::String unprotectSecretFromLocalStore(const juce::String& accountKey, const juce::String& storedValue)
{
    if (storedValue.isEmpty())
        return {};
#if JUCE_WINDOWS
    if (storedValue.startsWith("dpapi:"))
    {
        juce::MemoryBlock mb;
        if (!mb.fromBase64Encoding(storedValue.fromFirstOccurrenceOf("dpapi:", false, false)))
            return {};
        using CryptUnprotectFn = BOOL (WINAPI*)(DATA_BLOB*, LPWSTR*, DATA_BLOB*, PVOID, CRYPTPROTECT_PROMPTSTRUCT*, DWORD, DATA_BLOB*);
        if (HMODULE hCrypt = LoadLibraryExW(L"Crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        {
            auto fn = reinterpret_cast<CryptUnprotectFn>(GetProcAddress(hCrypt, "CryptUnprotectData"));
            if (fn != nullptr)
            {
                DATA_BLOB inBlob{};
                inBlob.pbData = static_cast<BYTE*>(mb.getData());
                inBlob.cbData = static_cast<DWORD>(mb.getSize());
                DATA_BLOB outBlob{};
                if (fn(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) && outBlob.pbData != nullptr)
                {
                    juce::String plain = juce::String::fromUTF8(reinterpret_cast<const char*>(outBlob.pbData), static_cast<int>(outBlob.cbData));
                    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
                    LocalFree(outBlob.pbData);
                    FreeLibrary(hCrypt);
                    return isSafeBearerToken(plain) ? plain : juce::String();
                }
            }
            FreeLibrary(hCrypt);
        }
        return {};
    }
    juce::ignoreUnused(accountKey);
    return isSafeBearerToken(storedValue) ? storedValue : juce::String();
#elif JUCE_MAC && PATASK_BRIDGE_USE_MAC_KEYCHAIN
    if (storedValue == "__keychain__")
    {
        CFStringRef service = CFSTR("app.patask.bridge");
        CFStringRef account = CFStringCreateWithCString(kCFAllocatorDefault, accountKey.toRawUTF8(), kCFStringEncodingUTF8);
        juce::String plain;
        if (account != nullptr)
        {
            const void* keys[] = { kSecClass, kSecAttrService, kSecAttrAccount, kSecReturnData, kSecMatchLimit };
            const void* vals[] = { kSecClassGenericPassword, service, account, kCFBooleanTrue, kSecMatchLimitOne };
            CFDictionaryRef query = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 5,
                                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFTypeRef resultRef = nullptr;
            if (SecItemCopyMatching(query, &resultRef) == errSecSuccess && resultRef != nullptr)
            {
                auto dataRef = static_cast<CFDataRef>(resultRef);
                plain = juce::String::fromUTF8(reinterpret_cast<const char*>(CFDataGetBytePtr(dataRef)),
                                               static_cast<int>(CFDataGetLength(dataRef)));
                CFRelease(resultRef);
            }
            if (query != nullptr) CFRelease(query);
            CFRelease(account);
        }
        return isSafeBearerToken(plain) ? plain : juce::String();
    }
    juce::ignoreUnused(accountKey);
    return {};
#else
    juce::ignoreUnused(accountKey);
    if (storedValue == "__keychain__" || storedValue.startsWith("dpapi:"))
        return {};
    return isSafeBearerToken(storedValue) ? storedValue : juce::String();
#endif
}
} // namespace

BridgeClient::BridgeClient(BridgeConfig cfg)
    : juce::Thread("PaTaskBridge_" + cfg.pluginName),
      config(std::move(cfg))
{
    if (config.appDataFolderName.isEmpty())
        config.appDataFolderName = config.pluginName;
    config.appDataFolderName = sanitizeAppDataFolderName(config.appDataFolderName);
    config.apiPrefix = normalizePrefix(config.apiPrefix);
    apiBaseUrl = normalizeUrl(config.defaultApiBaseUrl, "https://api.patask.app");
#if PATASK_BRIDGE_ENABLE_AUDIO
    hostName = detectDawHostName(config.pluginName + " Standalone");
#else
    hostName = config.pluginName + " Host";
#endif
    loadConfig();
}

BridgeClient::~BridgeClient()
{
    stop();
}

void BridgeClient::start()
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        // Allocate a fresh liveness token on every start() so any previously cancelled async lambdas stay dead.
        aliveToken = std::make_shared<std::atomic<bool>>(true);
    }
    if (!isThreadRunning())
        startThread(juce::Thread::Priority::background);
}

void BridgeClient::stop()
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (aliveToken != nullptr)
            aliveToken->store(false, std::memory_order_release);
    }
    signalThreadShouldExit();
    wakeEvent.signal();
    stopThread(6000);

    // Wait briefly for any in-flight Message Thread callback to finish if stopping from another thread.
    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating())
    {
        if (!mm->isThisTheMessageThread())
        {
            const juce::int64 deadline = juce::Time::currentTimeMillis() + 500;
            while (inFlightMessageCallbacks.load(std::memory_order_acquire) > 0
                   && juce::Time::currentTimeMillis() < deadline)
            {
                juce::Thread::sleep(5);
            }
        }
    }
}

void BridgeClient::wakeUp()
{
    consecutivePollErrors.store(0, std::memory_order_release);
    wakeEvent.signal();
}

void BridgeClient::loadConfig()
{
    auto dir = getPluginDataDirectory(config.appDataFolderName);
    auto file = dir.getChildFile("patask.xml");
    juce::InterProcessLock fileLock("PaTaskBridgeConfig_" + config.appDataFolderName);
    const bool locked = fileLock.enter(2000);

    if (file.existsAsFile())
    {
        if (auto xml = juce::parseXML(file))
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (xml->hasAttribute("apiBaseUrl"))
                apiBaseUrl = normalizeUrl(xml->getStringAttribute("apiBaseUrl"), config.defaultApiBaseUrl);
            if (xml->hasAttribute("frontendBaseUrl"))
            {
                auto candFe = xml->getStringAttribute("frontendBaseUrl").trim();
                while (candFe.endsWithChar('/'))
                    candFe = candFe.dropLastCharacters(1);
                if (isSafeDerivedBrowserUrl(apiBaseUrl, candFe, false))
                    frontendBaseUrl = candFe;
            }
            if (xml->hasAttribute("sessionToken"))
            {
                auto tok = unprotectSecretFromLocalStore(config.appDataFolderName + ":default",
                                                         xml->getStringAttribute("sessionToken"));
                if (isSafeBearerToken(tok))
                    sessionToken = tok;
            }
            if (xml->hasAttribute("sessionId"))
                sessionId = xml->getStringAttribute("sessionId");
            if (xml->hasAttribute("projectId"))
                projectId = xml->getStringAttribute("projectId");
            if (xml->hasAttribute("controlMode"))
            {
                auto mode = xml->getStringAttribute("controlMode");
                if (mode == "suggest" || mode == "assisted" || mode == "autonomous")
                    controlMode = mode;
            }
            if (sessionToken.isNotEmpty())
            {
                state = ConnectionState::Connected;
                statusText = "Reconnecting...";
            }
        }
    }

    if (locked)
        fileLock.exit();

    // Optional developer environment variable override (never persisted back to patask.xml; never reuses another origin's token)
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        persistedApiBaseUrl = apiBaseUrl;
        auto envUrl = juce::SystemStats::getEnvironmentVariable("PATASK_API_URL", "").trim();
        if (envUrl.isNotEmpty())
        {
            auto nextEnvApi = normalizeUrl(envUrl, config.defaultApiBaseUrl);
            if (nextEnvApi != persistedApiBaseUrl)
            {
                sessionToken.clear();
                sessionId.clear();
                projectId.clear();
                frontendBaseUrl.clear();
                state = ConnectionState::Disconnected;
                statusText = "Disconnected";
            }
            apiBaseUrl = nextEnvApi;
            apiUrlFromEnv = true;
        }
    }
}

void BridgeClient::saveConfig()
{
    juce::String savedApi, savedFe, savedTok, savedSid, savedPid, savedMode, savedInstId;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (apiUrlFromEnv && apiBaseUrl != persistedApiBaseUrl)
        {
            // Keep ephemeral PATASK_API_URL sessions in memory only; never overwrite persisted config with cross-origin credentials.
            return;
        }
        savedApi = apiBaseUrl;
        savedFe = frontendBaseUrl;
        savedTok = sessionToken;
        savedSid = sessionId;
        savedPid = projectId;
        savedMode = controlMode;
        savedInstId = instanceId;
    }

    auto dir = getPluginDataDirectory(config.appDataFolderName);
    auto file = dir.getChildFile("patask.xml");
    juce::InterProcessLock fileLock("PaTaskBridgeConfig_" + config.appDataFolderName);
    const bool locked = fileLock.enter(2000);

    std::unique_ptr<juce::XmlElement> xml;
    if (file.existsAsFile())
        xml = juce::parseXML(file);
    if (xml == nullptr || !xml->hasTagName("PATASK_BRIDGE"))
        xml = std::make_unique<juce::XmlElement>("PATASK_BRIDGE");

    if (savedInstId.isEmpty())
    {
        xml->setAttribute("apiBaseUrl", savedApi);
        xml->setAttribute("frontendBaseUrl", savedFe);
        xml->setAttribute("sessionToken", protectSecretForLocalStore(config.appDataFolderName + ":default", savedTok));
        xml->setAttribute("sessionId", savedSid);
        xml->setAttribute("projectId", savedPid);
        xml->setAttribute("controlMode", savedMode);
    }
    else
    {
        // Keep per-instance secrets strictly inside local 0600 patask.xml (NEVER in shareable DAW .als/.flp files!)
        juce::XmlElement* instNode = nullptr;
        for (auto* ch : xml->getChildWithTagNameIterator("INSTANCE"))
        {
            if (ch->getStringAttribute("id") == savedInstId)
            {
                instNode = ch;
                break;
            }
        }
        if (instNode == nullptr)
            instNode = xml->createNewChildElement("INSTANCE");

        instNode->setAttribute("id", savedInstId);
        instNode->setAttribute("apiBaseUrl", savedApi);
        instNode->setAttribute("frontendBaseUrl", savedFe);
        instNode->setAttribute("sessionToken", protectSecretForLocalStore(config.appDataFolderName + ":" + savedInstId, savedTok));
        instNode->setAttribute("sessionId", savedSid);
        instNode->setAttribute("projectId", savedPid);
        instNode->setAttribute("controlMode", savedMode);
        instNode->setAttribute("updatedAt", juce::String(juce::Time::currentTimeMillis()));

        // Cap stored instance records to 32 entries
        juce::Array<juce::XmlElement*> instNodes;
        for (auto* ch : xml->getChildWithTagNameIterator("INSTANCE"))
            instNodes.add(ch);
        while (instNodes.size() > 32)
        {
            xml->removeChildElement(instNodes.getFirst(), true);
            instNodes.remove(0);
        }
    }

    writeXmlAtomicallyOwnerOnly(*xml, file);
    if (locked)
        fileLock.exit();
}

void BridgeClient::saveInstanceState(juce::XmlElement& parentXml) const
{
    auto* child = parentXml.getChildByName("PATASK_BRIDGE_INSTANCE");
    if (child == nullptr)
        child = parentXml.createNewChildElement("PATASK_BRIDGE_INSTANCE");

    // Security: NEVER write sessionToken, server URLs, or controlMode into shareable project files (.als/.flp)!
    // Persist only a non-secret instance UUID + track label; all security settings and tokens stay in local 0600 patask.xml.
    juce::String instIdCopy;
    bool needsLocalPersist = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!isSafeInstanceId(instanceId))
        {
            const_cast<BridgeClient*>(this)->instanceId = "inst_" + juce::Uuid().toString();
            needsLocalPersist = true;
        }
        instIdCopy = instanceId;
        child->setAttribute("instanceId", instIdCopy);
        child->setAttribute("trackName", trackName);
        child->removeAttribute("sessionToken");
        child->removeAttribute("apiBaseUrl");
        child->removeAttribute("frontendBaseUrl");
        child->removeAttribute("controlMode");
    }
    if (needsLocalPersist)
        const_cast<BridgeClient*>(this)->saveConfig();
}

void BridgeClient::loadInstanceState(const juce::XmlElement& parentXml)
{
    const auto* child = parentXml.getChildByName("PATASK_BRIDGE_INSTANCE");
    if (child == nullptr)
        return;

    auto loadedInstId = child->getStringAttribute("instanceId").trim();
    if (!isSafeInstanceId(loadedInstId))
        loadedInstId = "inst_" + juce::Uuid().toString();

    juce::String activeApiBase;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        activeApiBase = apiBaseUrl;
    }

    // Security: NEVER trust apiBaseUrl, frontendBaseUrl, or controlMode from untrusted/shared project XML!
    // Look up the local per-instance token ONLY if the local 0600 patask.xml record matches the active apiBaseUrl.
    juce::String localTok, localSid, localPid, localFe, localMode;
    auto file = getPluginDataDirectory(config.appDataFolderName).getChildFile("patask.xml");
    juce::InterProcessLock fileLock("PaTaskBridgeConfig_" + config.appDataFolderName);
    const bool locked = fileLock.enter(2000);
    if (file.existsAsFile())
    {
        if (auto xml = juce::parseXML(file))
        {
            for (auto* ch : xml->getChildWithTagNameIterator("INSTANCE"))
            {
                if (ch->getStringAttribute("id") == loadedInstId)
                {
                    const auto recApi = normalizeUrl(ch->getStringAttribute("apiBaseUrl"), config.defaultApiBaseUrl);
                    if (recApi == activeApiBase)
                    {
                        auto candidateTok = unprotectSecretFromLocalStore(config.appDataFolderName + ":" + loadedInstId,
                                                                          ch->getStringAttribute("sessionToken"));
                        if (isSafeBearerToken(candidateTok))
                        {
                            localTok = candidateTok;
                            localSid = ch->getStringAttribute("sessionId");
                            localPid = ch->getStringAttribute("projectId");
                        }
                        auto candFe = ch->getStringAttribute("frontendBaseUrl").trim();
                        while (candFe.endsWithChar('/'))
                            candFe = candFe.dropLastCharacters(1);
                        if (isSafeDerivedBrowserUrl(activeApiBase, candFe, false))
                            localFe = candFe;
                        auto candMode = ch->getStringAttribute("controlMode").trim();
                        if (candMode == "suggest" || candMode == "assisted" || candMode == "autonomous")
                            localMode = candMode;
                    }
                    break;
                }
            }
        }
    }
    if (locked)
        fileLock.exit();

    {
        std::lock_guard<std::mutex> lock(stateMutex);
        instanceId = loadedInstId;
        if (localFe.isNotEmpty())
            frontendBaseUrl = localFe;
        if (localMode.isNotEmpty())
            controlMode = localMode;
        if (child->hasAttribute("trackName"))
            trackName = child->getStringAttribute("trackName").substring(0, 128);

        sessionToken = localTok;
        sessionId = localSid;
        projectId = localPid;
        pairingRequested = false;
        pendingDeviceCode.clear();
        pendingUserCode.clear();
        if (sessionToken.isNotEmpty())
        {
            state = ConnectionState::Connected;
            statusText = "Reconnecting...";
        }
        else
        {
            state = ConnectionState::Disconnected;
            statusText = "Disconnected";
        }
    }
    lastSentCapabilitiesRevision.store(0, std::memory_order_release);
    notifyStatusChangedAsync();
    wakeUp();
}

void BridgeClient::setApiBaseUrl(const juce::String& url)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto nextUrl = normalizeUrl(url, config.defaultApiBaseUrl);
        if (nextUrl != apiBaseUrl)
        {
            if (sessionToken.isNotEmpty())
            {
                // Security: pin disconnect to the PREVIOUS server so the old Bearer token is NEVER sent to the new server!
                pendingDisconnectToken = sessionToken;
                pendingDisconnectApiBaseUrl = apiBaseUrl;
            }
            apiBaseUrl = nextUrl;
            persistedApiBaseUrl = nextUrl;
            frontendBaseUrl.clear();
            apiUrlFromEnv = false;
            sessionToken.clear();
            sessionId.clear();
            projectId.clear();
            pairingRequested = false;
            pendingDeviceCode.clear();
            pendingUserCode.clear();
            state = ConnectionState::Disconnected;
            statusText = "Server updated";
        }
    }
    lastSentCapabilitiesRevision.store(0, std::memory_order_release);
    saveConfig();
    notifyStatusChangedAsync();
    wakeUp();
}

juce::String BridgeClient::getApiBaseUrl() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return apiBaseUrl;
}

juce::String BridgeClient::getFrontendBaseUrl() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    if (frontendBaseUrl.isNotEmpty() && isSafeDerivedBrowserUrl(apiBaseUrl, frontendBaseUrl, false))
        return frontendBaseUrl;
    if (isLocalhostBridgeUrl(apiBaseUrl))
        return "http://localhost:5173";
    return "https://patask.app";
}

void BridgeClient::setControlMode(const juce::String& mode)
{
    if (mode != "suggest" && mode != "assisted" && mode != "autonomous")
        return;

    {
        std::lock_guard<std::mutex> lock(stateMutex);
        controlMode = mode;
    }
    saveConfig();
    wakeUp();
}

juce::String BridgeClient::getControlMode() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return controlMode;
}

void BridgeClient::setHostContext(const juce::String& newHostName, const juce::String& newTrackName)
{
    std::lock_guard<std::mutex> lock(stateMutex);
    if (newHostName.isNotEmpty())
        hostName = newHostName;
    if (newTrackName.isNotEmpty())
        trackName = newTrackName;
}

void BridgeClient::startPairing(const juce::String& newHostName, const juce::String& newTrackName)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (newHostName.isNotEmpty())
            hostName = newHostName;
        if (newTrackName.isNotEmpty())
            trackName = newTrackName;
        pendingDeviceCode.clear();
        pendingUserCode.clear();
        pairingExpiresAtMs = 0;
        pairingRequested = true;
        state = ConnectionState::Pairing;
        statusText = "Starting pairing...";
    }
    notifyStatusChangedAsync();
    start();
    wakeUp();
}

void BridgeClient::cancelPairing()
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        pairingRequested = false;
        pendingDeviceCode.clear();
        pendingUserCode.clear();
        if (sessionToken.isEmpty())
        {
            state = ConnectionState::Disconnected;
            statusText = "Disconnected";
        }
    }
    notifyStatusChangedAsync();
    wakeUp();
}

void BridgeClient::disconnect()
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (sessionToken.isNotEmpty())
        {
            pendingDisconnectToken = sessionToken;
            pendingDisconnectApiBaseUrl = apiBaseUrl;
        }
        pairingRequested = false;
        pendingDeviceCode.clear();
        pendingUserCode.clear();
        sessionToken.clear();
        sessionId.clear();
        projectId.clear();
        state = ConnectionState::Disconnected;
        statusText = "Disconnected";
    }
    lastSentCapabilitiesRevision.store(0, std::memory_order_release);
    saveConfig();
    notifyStatusChangedAsync();
    wakeUp();
}

void BridgeClient::registerCommand(CapabilitySpec spec, CommandHandler handler)
{
    {
        std::lock_guard<std::mutex> lock(commandsMutex);
        bool replaced = false;
        for (auto& existing : commands)
        {
            if (existing.spec.action == spec.action)
            {
                existing.spec = std::move(spec);
                existing.handler = std::move(handler);
                replaced = true;
                break;
            }
        }
        if (!replaced)
            commands.push_back({ std::move(spec), std::move(handler) });
    }
    capabilitiesRevision.fetch_add(1, std::memory_order_acq_rel);
}

void BridgeClient::clearCommands()
{
    {
        std::lock_guard<std::mutex> lock(commandsMutex);
        commands.clear();
    }
    capabilitiesRevision.fetch_add(1, std::memory_order_acq_rel);
}

juce::var BridgeClient::buildCapabilitiesVar() const
{
    std::lock_guard<std::mutex> lock(commandsMutex);
    juce::Array<juce::var> arr;
    bool hasBatch = false;
    for (const auto& cmd : commands)
    {
        if (cmd.spec.action == "batch.run")
            hasBatch = true;
        arr.add(cmd.spec.toVar());
    }
    if (!hasBatch)
    {
        CapabilitySpec batchSpec;
        batchSpec.action = "batch.run";
        batchSpec.title = "Run Command Batch";
        batchSpec.description = "Execute multiple tool commands sequentially in a single round-trip.";
        batchSpec.mutating = false;
        batchSpec.params = {
            { "commands", "array", "Array of { action, params } command objects", true, {} },
            { "stop_on_error", "boolean", "Stop executing remaining commands if one fails", false, true },
        };
        arr.add(batchSpec.toVar());
    }
    return juce::var(arr);
}

void BridgeClient::setFallbackCommandHandler(std::function<CommandResult(const juce::String&, const juce::var&)> fn)
{
    std::lock_guard<std::mutex> lock(commandsMutex);
    fallbackHandler = std::move(fn);
}

void BridgeClient::setStateSnapshotBuilder(std::function<juce::var()> builder)
{
    std::lock_guard<std::mutex> lock(callbacksMutex);
    stateSnapshotBuilder = std::move(builder);
}

void BridgeClient::setStatusChangedCallback(std::function<void()> cb)
{
    std::lock_guard<std::mutex> lock(callbacksMutex);
    statusChangedCallback = std::move(cb);
}

void BridgeClient::setUndoCallbacks(std::function<bool()> canUndoFn, std::function<void()> performUndoFn)
{
    std::lock_guard<std::mutex> lock(callbacksMutex);
    canUndoCallback = std::move(canUndoFn);
    performUndoCallback = std::move(performUndoFn);
}

bool BridgeClient::canUndoAi() const
{
    std::function<bool()> fn;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex);
        fn = canUndoCallback;
    }
    return fn ? fn() : false;
}

void BridgeClient::undoLastAiAction()
{
    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex);
        fn = performUndoCallback;
    }
    if (fn)
        fn();
    notifyStatusChangedAsync();
}

bool BridgeClient::hasPendingSuggestion() const
{
    std::lock_guard<std::mutex> lock(suggestionMutex);
    return !pendingSuggestions.empty();
}

int BridgeClient::getPendingSuggestionCount() const
{
    std::lock_guard<std::mutex> lock(suggestionMutex);
    return (int)pendingSuggestions.size();
}

juce::String BridgeClient::getPendingSuggestionSummary() const
{
    std::lock_guard<std::mutex> lock(suggestionMutex);
    if (pendingSuggestions.empty())
        return {};
    if (pendingSuggestions.size() == 1)
        return pendingSuggestions.front().summary;
    return pendingSuggestions.back().summary + " (+" + juce::String((int)pendingSuggestions.size() - 1) + " more)";
}

juce::StringArray BridgeClient::getPendingSuggestionSummaries() const
{
    std::lock_guard<std::mutex> lock(suggestionMutex);
    juce::StringArray out;
    for (const auto& s : pendingSuggestions)
        out.add(s.summary);
    return out;
}

void BridgeClient::dismissPendingSuggestions()
{
    {
        std::lock_guard<std::mutex> lock(suggestionMutex);
        pendingSuggestions.clear();
    }
    notifyStatusChangedAsync();
}

CommandResult BridgeClient::applyPendingSuggestion()
{
    std::vector<StagedProposal> batch;
    {
        std::lock_guard<std::mutex> lock(suggestionMutex);
        if (pendingSuggestions.empty())
            return CommandResult::failure("No pending suggestion.");
        batch = std::move(pendingSuggestions);
        pendingSuggestions.clear();
    }

    juce::Array<juce::var> results;
    int appliedCount = 0;
    juce::String lastError;
    for (const auto& item : batch)
    {
        auto res = dispatchCommandOnMessageThread(item.action, item.params, true);
        auto* entry = new juce::DynamicObject();
        entry->setProperty("action", item.action);
        entry->setProperty("ok", res.ok);
        entry->setProperty("result", res.result);
        if (res.error.isNotEmpty())
        {
            entry->setProperty("error", res.error);
            lastError = res.error;
        }
        if (res.ok)
            appliedCount++;
        results.add(juce::var(entry));
    }

    notifyStatusChangedAsync();

    auto* out = new juce::DynamicObject();
    out->setProperty("applied_count", appliedCount);
    out->setProperty("total", (int)batch.size());
    out->setProperty("results", juce::var(results));
    if (appliedCount == 0 && lastError.isNotEmpty())
        return CommandResult::failure(lastError);
    return CommandResult::success(juce::var(out));
}

void BridgeClient::recordActivity(const juce::String& action, bool ok, const juce::String& summary)
{
    std::lock_guard<std::mutex> lock(activityMutex);
    ActivityEntry entry;
    entry.timestampMs = juce::Time::currentTimeMillis();
    entry.action = action;
    entry.ok = ok;
    entry.summary = summary;
    recentActivity.insert(recentActivity.begin(), std::move(entry));
    if (recentActivity.size() > 20)
        recentActivity.resize(20);
}

std::vector<ActivityEntry> BridgeClient::getRecentActivity() const
{
    std::lock_guard<std::mutex> lock(activityMutex);
    return recentActivity;
}

bool BridgeClient::shouldRunOnMessageThread(const juce::String& action) const
{
    if (action == "batch.run")
        return true;
    std::lock_guard<std::mutex> lock(commandsMutex);
    for (const auto& c : commands)
    {
        if (c.spec.action == action)
            return c.spec.runOnMessageThread;
    }
    return true;
}

CommandResult BridgeClient::executeBatchCommand(const juce::var& params, bool forceApply)
{
    auto cmdsVar = params.getProperty("commands", juce::var());
    auto* arr = cmdsVar.getArray();
    if (arr == nullptr || arr->isEmpty())
        return CommandResult::failure("batch.run requires a non-empty 'commands' array.");

    const bool stopOnError = (bool)params.getProperty("stop_on_error", true);
    constexpr int maxBatchSteps = 32;
    juce::Array<juce::var> stepResults;
    int succeeded = 0;
    int failed = 0;
    int executedSteps = 0;

    for (const auto& stepVar : *arr)
    {
        if (executedSteps >= maxBatchSteps)
            break;
        const auto subAction = stepVar.getProperty("action", "").toString().trim();
        const auto subParams = stepVar.getProperty("params", juce::var());
        if (subAction.isEmpty() || subAction == "batch.run")
            continue;
        executedSteps++;

        auto res = dispatchCommandOnMessageThread(subAction, subParams, forceApply);
        auto* stepObj = new juce::DynamicObject();
        stepObj->setProperty("action", subAction);
        stepObj->setProperty("ok", res.ok);
        stepObj->setProperty("result", res.result);
        if (res.error.isNotEmpty())
            stepObj->setProperty("error", res.error);
        stepResults.add(juce::var(stepObj));

        if (res.ok)
            succeeded++;
        else
        {
            failed++;
            if (stopOnError)
                break;
        }
    }

    auto* out = new juce::DynamicObject();
    out->setProperty("succeeded", succeeded);
    out->setProperty("failed", failed);
    out->setProperty("steps", juce::var(stepResults));
    return failed == 0
               ? CommandResult::success(juce::var(out))
               : CommandResult::failure("Batch completed with " + juce::String(failed) + " failed step(s).");
}

CommandResult BridgeClient::uploadArtifact(const juce::File& file,
                                           const juce::String& kind,
                                           const juce::String& contentType,
                                           const juce::var& metadata)
{
    if (!file.existsAsFile())
        return CommandResult::failure("Artifact file not found: " + file.getFileName());

    constexpr juce::int64 maxBytes = 15 * 1024 * 1024;
    if (file.getSize() <= 0 || file.getSize() > maxBytes)
        return CommandResult::failure("Artifact file must be between 1 byte and 15 MB.");

    juce::String token;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        token = sessionToken;
    }
    if (!isSafeBearerToken(token))
        return CommandResult::failure("Tool is not connected to PaTask.");

    juce::MemoryBlock bytes;
    if (!file.loadFileAsData(bytes) || bytes.getSize() == 0 || (juce::int64)bytes.getSize() > maxBytes)
        return CommandResult::failure("Failed to read artifact file.");

    auto* obj = new juce::DynamicObject();
    obj->setProperty("filename", file.getFileName());
    obj->setProperty("content_base64", juce::Base64::toBase64(bytes.getData(), bytes.getSize()));
    obj->setProperty("content_type", contentType.isNotEmpty() ? contentType : juce::String("application/octet-stream"));
    obj->setProperty("kind", kind.isNotEmpty() ? kind : juce::String("audio_wav"));
    if (!metadata.isVoid())
        obj->setProperty("metadata", metadata);

    auto resp = postJson(config.apiPrefix + "/artifacts/upload", juce::var(obj), token, 25000);
    if (!resp.networkOk || resp.statusCode < 200 || resp.statusCode >= 300)
    {
        auto errMsg = resp.statusCode > 0
                          ? ("Artifact upload failed (HTTP " + juce::String(resp.statusCode) + ")")
                          : juce::String("Artifact upload failed (network error)");
        recordActivity("artifact.upload", false, errMsg);
        return CommandResult::failure(errMsg);
    }

    auto parsed = juce::JSON::parse(resp.body);
    recordActivity("artifact.upload", true, file.getFileName());
    return CommandResult::success(parsed);
}

CommandResult BridgeClient::dispatchCommandOnMessageThread(const juce::String& action,
                                                           const juce::var& params,
                                                           bool forceApply)
{
    if (action == "batch.run")
    {
        auto res = executeBatchCommand(params, forceApply);
        recordActivity(action, res.ok, res.ok ? "Batch completed" : res.error);
        notifyStatusChangedAsync();
        return res;
    }

    bool found = false;
    CapabilitySpec spec;
    CommandHandler handler;
    std::function<CommandResult(const juce::String&, const juce::var&)> fallback;

    {
        std::lock_guard<std::mutex> lock(commandsMutex);
        for (const auto& c : commands)
        {
            if (c.spec.action == action)
            {
                found = true;
                spec = c.spec;
                handler = c.handler;
                break;
            }
        }
        fallback = fallbackHandler;
    }

    // Suggest mode is a strict client-side human-in-the-loop guarantee; NEVER allow remote params to bypass it.
    const bool isSuggestMode = (getControlMode() == "suggest") && !forceApply;

    auto stageProposal = [&](const juce::String& summaryTitle) -> CommandResult {
        int queueSize = 0;
        {
            std::lock_guard<std::mutex> lock(suggestionMutex);
            StagedProposal prop;
            prop.action = action;
            prop.params = params.clone();
            prop.summary = summaryTitle.isNotEmpty() ? summaryTitle : action;
            prop.timestampMs = juce::Time::currentTimeMillis();
            pendingSuggestions.push_back(std::move(prop));
            if (pendingSuggestions.size() > 16)
                pendingSuggestions.erase(pendingSuggestions.begin());
            queueSize = (int)pendingSuggestions.size();
        }
        recordActivity(action, true, "Staged (" + juce::String(queueSize) + " queued)");
        notifyStatusChangedAsync();

        auto* out = new juce::DynamicObject();
        out->setProperty("staged", true);
        out->setProperty("queued_count", queueSize);
        out->setProperty("action", action);
        out->setProperty("message", "Proposal staged in Suggest mode (" + juce::String(queueSize) + " pending); click Apply AI inside " + config.pluginName + ".");
        return CommandResult::success(juce::var(out));
    };

    if (found)
    {
        if (spec.mutating && isSuggestMode)
            return stageProposal(spec.title);

        auto res = handler(params);
        recordActivity(action, res.ok, res.ok ? (spec.title.isNotEmpty() ? spec.title : action) : res.error);
        notifyStatusChangedAsync();
        return res;
    }

    if (fallback)
    {
        // Fail-closed: treat unregistered fallback commands as potentially mutating in Suggest mode.
        if (isSuggestMode)
            return stageProposal(action);

        auto res = fallback(action, params);
        recordActivity(action, res.ok, res.ok ? action : res.error);
        notifyStatusChangedAsync();
        return res;
    }

    auto failMsg = "Unknown command for " + config.pluginName + ": " + action;
    recordActivity(action, false, failMsg);
    return CommandResult::failure(failMsg);
}

ConnectionState BridgeClient::getConnectionState() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return state;
}

juce::String BridgeClient::getStatusText() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return statusText;
}

juce::String BridgeClient::getPendingUserCode() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return pendingUserCode;
}

juce::String BridgeClient::getSessionId() const
{
    std::lock_guard<std::mutex> lock(stateMutex);
    return sessionId;
}

void BridgeClient::setState(ConnectionState newState, const juce::String& statusMsg)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        state = newState;
        statusText = statusMsg;
    }
    notifyStatusChangedAsync();
}

void BridgeClient::notifyStatusChangedAsync()
{
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex);
        cb = statusChangedCallback;
    }
    if (cb)
    {
        std::shared_ptr<std::atomic<bool>> alive;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            alive = aliveToken;
        }
        if (alive != nullptr)
        {
            juce::MessageManager::callAsync([cb, alive]() {
                if (alive->load(std::memory_order_acquire))
                    cb();
            });
        }
    }
}

BridgeClient::HttpResponse BridgeClient::postJson(const juce::String& endpointPath,
                                                  const juce::var& jsonPayload,
                                                  const juce::String& bearerToken,
                                                  int timeoutMs,
                                                  const juce::String& overrideBaseUrl)
{
    HttpResponse out;

    juce::String base = overrideBaseUrl.trim();
    if (base.isEmpty())
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        base = apiBaseUrl;
    }
    if (!isSafeBridgeUrl(base, false))
        return out;

    juce::String fullUrl = base + endpointPath;
    if (!isSafeBridgeUrl(fullUrl, true))
        return out;

    if (bearerToken.isNotEmpty() && !isSafeBearerToken(bearerToken))
        return out;

    juce::String jsonText = juce::JSON::toString(jsonPayload, true);

    juce::String headers = "Content-Type: application/json\r\nAccept: application/json\r\n";
    if (bearerToken.isNotEmpty())
        headers += "Authorization: Bearer " + bearerToken + "\r\n";

    int statusCode = 0;
    auto options = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inPostData)
                       .withHttpRequestCmd("POST")
                       .withExtraHeaders(headers)
                       .withConnectionTimeoutMs(timeoutMs)
                       .withNumRedirectsToFollow(0)
                       .withStatusCode(&statusCode)
                       .withProgressCallback([this](int, int) { return !threadShouldExit(); });

    auto url = juce::URL(fullUrl).withPOSTData(jsonText);
    auto stream = url.createInputStream(options);

    out.statusCode = statusCode;
    if (stream != nullptr)
    {
        juce::MemoryBlock mb;
        char chunk[4096];
        bool exceededCap = false;
        while (!threadShouldExit() && !stream->isExhausted())
        {
            const int n = stream->read(chunk, (int)sizeof(chunk));
            if (n <= 0)
                break;
            if (mb.getSize() + (size_t)n > kMaxHttpResponseBytes)
            {
                exceededCap = true;
                break;
            }
            mb.append(chunk, (size_t)n);
        }
        if (!threadShouldExit() && !exceededCap)
        {
            out.body = mb.toString();
            out.networkOk = true;
        }
    }
    return out;
}

void BridgeClient::run()
{
    while (!threadShouldExit())
    {
        bool hasDisconnect = false;
        bool doPair = false;
        bool hasToken = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            hasDisconnect = pendingDisconnectToken.isNotEmpty();
            doPair = pairingRequested;
            hasToken = sessionToken.isNotEmpty();
        }

        if (hasDisconnect)
            handleDisconnectStep();
        else if (doPair)
            handlePairingStep();
        else if (hasToken)
            handleConnectedPollStep();
        else
            wakeEvent.wait(1000);
    }
}

void BridgeClient::handleDisconnectStep()
{
    juce::String oldTok;
    juce::String oldBase;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        oldTok = pendingDisconnectToken;
        oldBase = pendingDisconnectApiBaseUrl;
        pendingDisconnectToken.clear();
        pendingDisconnectApiBaseUrl.clear();
    }
    if (isSafeBearerToken(oldTok) && isSafeBridgeUrl(oldBase, false))
        postJson(config.apiPrefix + "/disconnect", juce::var(new juce::DynamicObject()), oldTok, 2000, oldBase);
}

void BridgeClient::handlePairingStep()
{
    juce::String deviceCode;
    juce::String currentHost;
    juce::String currentTrack;
    juce::String currentApiBase;
    juce::int64 expiresAt = 0;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        deviceCode = pendingDeviceCode;
        currentHost = hostName;
        currentTrack = trackName;
        currentApiBase = apiBaseUrl;
        expiresAt = pairingExpiresAtMs;
    }

    if (deviceCode.isEmpty())
    {
        auto* obj = new juce::DynamicObject();
        obj->setProperty("plugin_name", config.pluginName);
        obj->setProperty("plugin_version", config.pluginVersion);
        obj->setProperty("host_name", currentHost);
        obj->setProperty("device_name", juce::SystemStats::getComputerName());
        if (currentTrack.isNotEmpty())
            obj->setProperty("track_name", currentTrack);

        auto resp = postJson(config.apiPrefix + "/pair/init", juce::var(obj), {}, 10000);
        if (!resp.networkOk || resp.statusCode < 200 || resp.statusCode >= 300)
        {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                pairingRequested = false;
            }
            setState(ConnectionState::Error,
                     resp.statusCode > 0
                         ? ("Pair HTTP " + juce::String(resp.statusCode))
                         : "Cannot reach PaTask server");
            wakeEvent.wait(1500);
            return;
        }

        auto parsed = juce::JSON::parse(resp.body);
        auto dc = parsed.getProperty("device_code", "").toString();
        auto uc = parsed.getProperty("user_code", "").toString();
        auto verifyUrl = parsed.getProperty("verify_url", "").toString();
        int expiresSec = (int)parsed.getProperty("expires_in", parsed.getProperty("expires_in_seconds", 600));

        if (dc.isEmpty() || uc.isEmpty())
        {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                pairingRequested = false;
            }
            setState(ConnectionState::Error, "Invalid pairing response");
            return;
        }

        bool stillPairing = false;
        std::shared_ptr<std::atomic<bool>> alive;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (pairingRequested)
            {
                stillPairing = true;
                pendingDeviceCode = dc;
                pendingUserCode = uc;
                pairingExpiresAtMs = juce::Time::currentTimeMillis() + (juce::int64)expiresSec * 1000;
                state = ConnectionState::Pairing;
                statusText = "Waiting: " + uc;
                alive = aliveToken;
            }
        }
        if (!stillPairing)
            return;

        notifyStatusChangedAsync();

        if (verifyUrl.isNotEmpty() && isSafeDerivedBrowserUrl(currentApiBase, verifyUrl, true) && alive != nullptr)
        {
            juce::MessageManager::callAsync([verifyUrl, alive]() {
                if (alive->load(std::memory_order_acquire))
                    juce::URL(verifyUrl).launchInDefaultBrowser();
            });
        }

        wakeEvent.wait(1500);
        return;
    }

    if (expiresAt > 0 && juce::Time::currentTimeMillis() > expiresAt)
    {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            pairingRequested = false;
            pendingDeviceCode.clear();
            pendingUserCode.clear();
        }
        setState(ConnectionState::Error, "Pairing code expired");
        return;
    }

    auto* pollObj = new juce::DynamicObject();
    pollObj->setProperty("device_code", deviceCode);
    auto resp = postJson(config.apiPrefix + "/pair/poll", juce::var(pollObj), {}, 8000);

    if (resp.networkOk && resp.statusCode == 200)
    {
        auto parsed = juce::JSON::parse(resp.body);
        auto st = parsed.getProperty("status", "pending").toString();

        if (st == "authorized")
        {
            auto tok = parsed.getProperty("token", "").toString();
            auto sid = parsed.getProperty("session_id", "").toString();
            auto pid = parsed.getProperty("project_id", "").toString();
            auto feUrl = parsed.getProperty("frontend_url", "").toString().trim();
            while (feUrl.endsWithChar('/'))
                feUrl = feUrl.dropLastCharacters(1);
            if (isSafeBearerToken(tok))
            {
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    sessionToken = tok;
                    sessionId = sid;
                    projectId = pid;
                    if (feUrl.isNotEmpty() && isSafeDerivedBrowserUrl(apiBaseUrl, feUrl, false))
                        frontendBaseUrl = feUrl;
                    pairingRequested = false;
                    pendingDeviceCode.clear();
                    pendingUserCode.clear();
                    state = ConnectionState::Connected;
                    statusText = "Connected";
                }
                lastSentCapabilitiesRevision.store(0, std::memory_order_release);
                saveConfig();
                notifyStatusChangedAsync();
                return;
            }
        }
        else if (st == "expired" || st == "not_found" || st == "consumed")
        {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                pairingRequested = false;
                pendingDeviceCode.clear();
                pendingUserCode.clear();
            }
            setState(ConnectionState::Disconnected, "Pairing " + st);
            return;
        }
    }

    wakeEvent.wait(1500);
}

void BridgeClient::handleConnectedPollStep()
{
    juce::String token;
    juce::String mode;
    juce::String currentHost;
    juce::String currentTrack;
    juce::String currentApiBase;
    std::shared_ptr<std::atomic<bool>> alive;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        token = sessionToken;
        mode = controlMode;
        currentHost = hostName;
        currentTrack = trackName;
        currentApiBase = apiBaseUrl;
        alive = aliveToken;
    }

    if (!isSafeBearerToken(token))
    {
        wakeEvent.wait(500);
        return;
    }

    std::function<juce::var()> snapshotFn;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex);
        snapshotFn = stateSnapshotBuilder;
    }

    juce::var payload;
    if (snapshotFn)
        payload = snapshotFn();

    auto* obj = payload.getDynamicObject();
    if (obj == nullptr)
    {
        obj = new juce::DynamicObject();
        payload = juce::var(obj);
    }

    obj->setProperty("plugin_name", config.pluginName);
    obj->setProperty("plugin_version", config.pluginVersion);
    obj->setProperty("plugin_kind", config.pluginKind);
    obj->setProperty("host_name", currentHost);
    if (currentTrack.isNotEmpty())
        obj->setProperty("track_name", currentTrack);
    obj->setProperty("control_mode", mode);
    const uint64_t currentCapsRev = capabilitiesRevision.load(std::memory_order_acquire);
    const bool sendingCaps = (currentCapsRev != lastSentCapabilitiesRevision.load(std::memory_order_acquire));
    if (sendingCaps)
        obj->setProperty("capabilities", buildCapabilitiesVar());
    obj->setProperty("wait_seconds", 5.0);

    auto resp = postJson(config.apiPrefix + "/poll", payload, token, 9000);

    if (threadShouldExit())
        return;

    if (resp.statusCode == 401)
    {
        consecutivePollErrors.store(0, std::memory_order_release);
        lastSentCapabilitiesRevision.store(0, std::memory_order_release);
        bool cleared = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (sessionToken == token)
            {
                sessionToken.clear();
                sessionId.clear();
                projectId.clear();
                cleared = true;
            }
        }
        if (cleared)
        {
            saveConfig();
            setState(ConnectionState::Disconnected, "Session revoked");
        }
        return;
    }

    if (!resp.networkOk || resp.statusCode < 200 || resp.statusCode >= 300)
    {
        const int errCount = juce::jmin(consecutivePollErrors.fetch_add(1, std::memory_order_acq_rel) + 1, 5);
        lastSentCapabilitiesRevision.store(0, std::memory_order_release);
        const int backoffMs = juce::jmin(30000, 2000 * (1 << (errCount - 1)));
        if (getConnectionState() != ConnectionState::Error || getStatusText() != "Reconnecting...")
            setState(ConnectionState::Error, "Reconnecting...");
        wakeEvent.wait(backoffMs);
        return;
    }

    if (sendingCaps)
        lastSentCapabilitiesRevision.store(currentCapsRev, std::memory_order_release);
    consecutivePollErrors.store(0, std::memory_order_release);
    if (getConnectionState() != ConnectionState::Connected || getStatusText() != "Connected")
        setState(ConnectionState::Connected, "Connected");

    auto parsed = juce::JSON::parse(resp.body);
    auto feUrl = parsed.getProperty("frontend_url", "").toString().trim();
    while (feUrl.endsWithChar('/'))
        feUrl = feUrl.dropLastCharacters(1);
    if (feUrl.isNotEmpty() && isSafeDerivedBrowserUrl(currentApiBase, feUrl, false))
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        frontendBaseUrl = feUrl;
    }

    auto commandsVar = parsed.getProperty("commands", juce::var());
    if (auto* arr = commandsVar.getArray())
    {
        for (const auto& cmdVar : *arr)
        {
            if (threadShouldExit())
                break;

            auto cmdId = cmdVar.getProperty("id", "").toString().trim();
            auto action = cmdVar.getProperty("action", "").toString().trim();
            auto params = cmdVar.getProperty("params", juce::var());

            if (!isSafeCommandId(cmdId) || action.isEmpty())
                continue;

            CommandResult execResult;
            if (!shouldRunOnMessageThread(action))
            {
                // Execute thread-safe background command directly on worker thread (0 ms UI freeze)
                execResult = dispatchCommandOnMessageThread(action, params, false);
            }
            else if (alive != nullptr)
            {
                auto doneEvent = std::make_shared<juce::WaitableEvent>();
                auto sharedRes = std::make_shared<CommandResult>();

                juce::MessageManager::callAsync([this, alive, action, params, doneEvent, sharedRes]() {
                    if (!alive->load(std::memory_order_acquire))
                    {
                        doneEvent->signal();
                        return;
                    }
                    inFlightMessageCallbacks.fetch_add(1, std::memory_order_acq_rel);
                    if (alive->load(std::memory_order_acquire))
                        *sharedRes = dispatchCommandOnMessageThread(action, params, false);
                    inFlightMessageCallbacks.fetch_sub(1, std::memory_order_acq_rel);
                    doneEvent->signal();
                });

                // Poll in short slices so stop() on Message Thread never deadlocks waiting for callAsync
                bool completed = false;
                const juce::int64 deadlineMs = juce::Time::currentTimeMillis() + 10000;
                while (!threadShouldExit() && juce::Time::currentTimeMillis() < deadlineMs)
                {
                    if (doneEvent->wait(50))
                    {
                        completed = true;
                        break;
                    }
                }

                if (threadShouldExit())
                    break;

                if (completed)
                    execResult = *sharedRes;
                else
                    execResult = CommandResult::failure(config.pluginName + " UI thread timed out executing " + action);
            }

            auto* resObj = new juce::DynamicObject();
            resObj->setProperty("ok", execResult.ok);
            resObj->setProperty("result", !execResult.result.isVoid() ? execResult.result : juce::var(new juce::DynamicObject()));
            if (execResult.error.isNotEmpty())
                resObj->setProperty("error", execResult.error);

            const juce::var resPayload(resObj);
            auto postResp = postJson(config.apiPrefix + "/commands/" + cmdId + "/result", resPayload, token, 10000);
            if ((!postResp.networkOk || postResp.statusCode >= 500) && !threadShouldExit())
            {
                wakeEvent.wait(300);
                if (!threadShouldExit())
                    postJson(config.apiPrefix + "/commands/" + cmdId + "/result", resPayload, token, 10000);
            }
        }
    }

    wakeEvent.wait(120);
}

} // namespace patask
