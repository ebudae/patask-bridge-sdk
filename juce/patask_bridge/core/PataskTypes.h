#pragma once

#include <juce_core/juce_core.h>
#include <cmath>
#include <vector>
#if JUCE_MAC || JUCE_LINUX
 #include <sys/stat.h>
#endif

namespace patask
{

/**
 * Core SDK types shared across all JUCE desktop applications and plugins.
 */

enum class ConnectionState
{
    Disconnected,
    Pairing,
    Connected,
    Error
};

struct CommandResult
{
    bool ok = true;
    juce::var result;
    juce::String error;

    static CommandResult success(const juce::var& payload = juce::var(new juce::DynamicObject()))
    {
        CommandResult r;
        r.ok = true;
        r.result = payload;
        return r;
    }

    static CommandResult failure(const juce::String& message)
    {
        CommandResult r;
        r.ok = false;
        r.error = message;
        return r;
    }
};

struct CapabilityParamSpec
{
    juce::String name;
    juce::String type { "string" }; // string | number | boolean | array | object
    juce::String description;
    bool required = false;
    juce::var defaultValue;
};

struct CapabilitySpec
{
    juce::String action;
    juce::String title;
    juce::String description;
    bool mutating = false; // If true, staged in "suggest" mode until user clicks Apply AI
    std::vector<CapabilityParamSpec> params;
    bool runOnMessageThread = true; // Set false for thread-safe heavy commands (search, summary, offline render)

    juce::var toVar() const
    {
        auto* obj = new juce::DynamicObject();
        obj->setProperty("action", action);
        obj->setProperty("title", title.isNotEmpty() ? title : action);
        obj->setProperty("description", description);
        obj->setProperty("mutating", mutating);

        juce::Array<juce::var> paramsArr;
        for (const auto& p : params)
        {
            auto* po = new juce::DynamicObject();
            po->setProperty("name", p.name);
            po->setProperty("type", p.type);
            if (p.description.isNotEmpty())
                po->setProperty("description", p.description);
            po->setProperty("required", p.required);
            if (!p.defaultValue.isVoid())
                po->setProperty("default", p.defaultValue);
            paramsArr.add(juce::var(po));
        }
        obj->setProperty("params", juce::var(paramsArr));
        return juce::var(obj);
    }
};

struct StagedProposal
{
    juce::String action;
    juce::var params;
    juce::String summary;
    juce::int64 timestampMs = 0;
};

struct ActivityEntry
{
    juce::int64 timestampMs = 0;
    juce::String action;
    bool ok = true;
    juce::String summary;
};

struct BridgeConfig
{
    juce::String pluginName { "PaTaskTool" };
    juce::String pluginVersion { "0.3.1" };
    juce::String pluginKind { "tool" }; // cad | 3d | eda | ide | sample_explorer | synthesizer | audio_effect | ...
    juce::String appDataFolderName;     // Defaults to pluginName
    juce::String defaultApiBaseUrl { "https://api.patask.app" };
    juce::String apiPrefix { "/api/bridge" }; // Canonical prefix ("/api/vst" remains supported as a legacy alias)
};

inline bool isSafeBearerToken(const juce::String& tok)
{
    if (tok.isEmpty() || tok.length() > 4096)
        return false;
    for (int i = 0; i < tok.length(); ++i)
    {
        const auto ch = static_cast<unsigned int>(tok[i]);
        if (ch < 0x21u || ch > 0x7eu)
            return false;
    }
    return true;
}

inline bool isSafeApiPrefix(const juce::String& prefix)
{
    if (prefix.isEmpty() || prefix.length() > 128 || !prefix.startsWithChar('/'))
        return false;
    if (prefix.contains(".."))
        return false;
    for (int i = 0; i < prefix.length(); ++i)
    {
        const auto ch = prefix[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                        || (ch >= '0' && ch <= '9') || ch == '/' || ch == '_' || ch == '-';
        if (!ok)
            return false;
    }
    return true;
}

inline bool isSafeCommandId(const juce::String& cmdId)
{
    if (cmdId.isEmpty() || cmdId.length() > 128)
        return false;
    for (int i = 0; i < cmdId.length(); ++i)
    {
        const auto ch = cmdId[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                        || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok)
            return false;
    }
    return true;
}

inline bool isSafeInstanceId(const juce::String& instId)
{
    if (!instId.startsWith("inst_") || instId.length() < 13 || instId.length() > 64)
        return false;
    for (int i = 5; i < instId.length(); ++i)
    {
        const auto ch = instId[i];
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')
                        || (ch >= 'A' && ch <= 'F') || ch == '-';
        if (!ok)
            return false;
    }
    return true;
}

inline juce::String extractUrlHost(const juce::String& rawUrl)
{
    auto u = rawUrl.trim();
    if (u.isEmpty() || u.length() > 2048)
        return {};

    for (int i = 0; i < u.length(); ++i)
    {
        const auto ch = static_cast<unsigned int>(u[i]);
        if (ch <= 0x20u || ch >= 0x7fu || ch == '\\')
            return {};
    }

    auto lower = u.toLowerCase();
    juce::String rest;
    if (lower.startsWith("https://"))
        rest = lower.substring(8);
    else if (lower.startsWith("http://"))
        rest = lower.substring(7);
    else
        return {};

    int endAuth = rest.length();
    for (int i = 0; i < rest.length(); ++i)
    {
        const auto c = rest[i];
        if (c == '/' || c == '?' || c == '#')
        {
            endAuth = i;
            break;
        }
    }
    auto authority = rest.substring(0, endAuth);
    if (authority.isEmpty() || authority.containsChar('@'))
        return {};

    auto host = authority;
    auto colonIdx = authority.indexOfChar(':');
    if (colonIdx >= 0)
    {
        host = authority.substring(0, colonIdx);
        auto portStr = authority.substring(colonIdx + 1);
        if (portStr.isEmpty() || portStr.length() > 5 || !portStr.containsOnly("0123456789"))
            return {};
        const juce::int64 portVal = portStr.getLargeIntValue();
        if (portVal < 1 || portVal > 65535)
            return {};
    }

    if (host.isEmpty())
        return {};
    for (int i = 0; i < host.length(); ++i)
    {
        const auto ch = host[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
        if (!ok)
            return {};
    }
    return host;
}

inline bool isLocalhostBridgeUrl(const juce::String& rawUrl)
{
    const auto host = extractUrlHost(rawUrl);
    return host == "localhost" || host == "127.0.0.1";
}

inline bool isSafeBridgeUrl(const juce::String& rawUrl, bool allowQueryOrFragment = true)
{
    auto u = rawUrl.trim();
    if (u.isEmpty() || u.length() > 2048)
        return false;

    if (!allowQueryOrFragment && (u.containsChar('?') || u.containsChar('#')))
        return false;

    const auto host = extractUrlHost(u);
    if (host.isEmpty())
        return false;

    auto lower = u.toLowerCase();
    if (lower.startsWith("https://"))
        return true;
    if (lower.startsWith("http://"))
        return host == "localhost" || host == "127.0.0.1";
    return false;
}

inline bool isSafeDerivedBrowserUrl(const juce::String& apiBaseUrl,
                                    const juce::String& candidateUrl,
                                    bool allowQueryOrFragment = true)
{
    if (!isSafeBridgeUrl(candidateUrl, allowQueryOrFragment))
        return false;
    // Prevent remote HTTPS servers from directing the local browser to localhost/127.0.0.1 (CSRF)
    if (!isLocalhostBridgeUrl(apiBaseUrl) && isLocalhostBridgeUrl(candidateUrl))
        return false;
    return true;
}

inline void setOwnerOnlyFilePermissions(const juce::File& file)
{
#if JUCE_MAC || JUCE_LINUX
    if (file.existsAsFile())
        ::chmod(file.getFullPathName().toRawUTF8(), 0600);
#else
    juce::ignoreUnused(file);
#endif
}

inline juce::String sanitizeAppDataFolderName(const juce::String& folderName)
{
    juce::String out;
    for (int i = 0; i < folderName.length(); ++i)
    {
        const auto ch = folderName[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                        || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == ' ';
        out += ok ? ch : juce::juce_wchar('_');
    }
    out = out.trimCharactersAtStart("._ ").trimCharactersAtEnd("._ ");
    return out.isNotEmpty() ? out : juce::String("PaTaskTool");
}

inline juce::File getPluginDataDirectory(const juce::String& folderName)
{
    const auto clean = sanitizeAppDataFolderName(folderName);
    auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                   .getChildFile(clean);
    if (!dir.exists())
        dir.createDirectory();
#if JUCE_MAC || JUCE_LINUX
    if (dir.isDirectory())
        ::chmod(dir.getFullPathName().toRawUTF8(), 0700);
#endif
    return dir;
}

} // namespace patask
