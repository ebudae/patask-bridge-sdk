#pragma once

/**
 * PaTask Bridge Core SDK — Header-Only C++17 Client
 *
 * Lightweight native C++ client for CAD, 3D/VFX, game engines, EDA, robotics, and desktop workstations.
 *
 * Features:
 *   - 1-click Device Pairing (/api/bridge/pair/init + /pair/poll)
 *   - Delta Capabilities auto-discovery (only uploaded on connect or revision change)
 *   - Domain-agnostic context & metrics map (e.g. cad:mass_kg, cad:bbox_mm, mesh:triangles)
 *   - Built-in Suggest mode proposal queue + Activity ring buffer
 *   - Native Artifact Upload (STEP, STL, FBX, PNG, WAV -> /artifacts/upload)
 *   - Clean server-side disconnect (/disconnect) & PATASK_API_URL developer env override
 *   - Pluggable HttpTransport (built-in WinHTTP on Windows, optional libcurl on macOS/Linux)
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <locale>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <winhttp.h>
 #pragma comment(lib, "winhttp.lib")
#elif defined(PATASK_CORE_USE_CURL)
 #include <curl/curl.h>
#endif

namespace patask::core
{

struct Config
{
    std::string toolName = "PaTaskTool";
    std::string toolVersion = "0.3.0";
    std::string toolKind = "cad"; // cad | 3d | eda | ide | robotics | tool
    std::string hostName = "NativeHost";
    std::string deviceName = "Workstation";
    std::string apiBaseUrl = "https://api.patask.app";
    std::string apiPrefix = "/api/bridge"; // Use "/api/vst" for pre-v0.3 servers
    std::string controlMode = "assisted";  // "suggest" | "assisted" | "autonomous"
};

struct ParamSpec
{
    std::string name;
    std::string type = "string"; // string | number | boolean | array | object
    std::string description;
    bool required = false;
};

struct CapabilitySpec
{
    std::string action;
    std::string title;
    std::string description;
    bool mutating = false;
    std::vector<ParamSpec> params;
};

struct MetricValue
{
    std::string valueJson; // JSON literal: e.g. "1.425" or "\"Aluminum 6061\""
    std::string unit;
};

struct CommandResult
{
    bool ok = true;
    std::string resultJson = "{}";
    std::string error;

    static CommandResult success(std::string json = "{}")
    {
        return { true, std::move(json), {} };
    }

    static CommandResult failure(std::string err)
    {
        return { false, "{}", std::move(err) };
    }
};

struct HttpResponse
{
    int statusCode = 0;
    std::string body;
    bool networkOk = false;
};

struct StagedProposal
{
    std::string action;
    std::string paramsJson;
    std::string summary;
};

struct ActivityEntry
{
    int64_t timestampMs = 0;
    std::string action;
    bool ok = true;
    std::string summary;
};

using HttpTransportFn = std::function<HttpResponse(
    const std::string& fullUrl,
    const std::string& jsonBody,
    const std::string& bearerToken,
    int timeoutMs)>;

using CommandHandlerFn = std::function<CommandResult(const std::string& paramsJson)>;

namespace detail
{

inline std::string jsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
                else
                {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

inline std::string base64Encode(const std::string& bytes)
{
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    int val = 0;
    int valb = -6;
    for (unsigned char c : bytes)
    {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0)
        {
            out.push_back(kTable[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6)
        out.push_back(kTable[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4)
        out.push_back('=');
    return out;
}

inline std::string parseJsonStringLiteral(const std::string& json, size_t& pos)
{
    if (pos >= json.size() || json[pos] != '"')
        return {};
    ++pos;
    std::string out;
    while (pos < json.size())
    {
        char c = json[pos++];
        if (c == '\\' && pos < json.size())
        {
            char esc = json[pos++];
            switch (esc)
            {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= json.size())
                        pos += 4;
                    break;
                default:
                    out.push_back(esc);
                    break;
            }
        }
        else if (c == '"')
        {
            return out;
        }
        else
        {
            out.push_back(c);
        }
    }
    return {};
}

inline void skipJsonWhitespace(const std::string& json, size_t& pos)
{
    while (pos < json.size())
    {
        unsigned char c = static_cast<unsigned char>(json[pos]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            ++pos;
        else
            break;
    }
}

inline void skipJsonValue(const std::string& json, size_t& pos, int depth = 0)
{
    skipJsonWhitespace(json, pos);
    if (pos >= json.size() || depth > 32)
        return;
    char c = json[pos];
    if (c == '"')
    {
        (void)parseJsonStringLiteral(json, pos);
    }
    else if (c == '{' || c == '[')
    {
        const char closeCh = (c == '{') ? '}' : ']';
        ++pos;
        while (pos < json.size())
        {
            skipJsonWhitespace(json, pos);
            if (pos >= json.size())
                return;
            if (json[pos] == closeCh)
            {
                ++pos;
                return;
            }
            if (c == '{')
            {
                if (json[pos] != '"') return;
                (void)parseJsonStringLiteral(json, pos);
                skipJsonWhitespace(json, pos);
                if (pos >= json.size() || json[pos] != ':') return;
                ++pos;
            }
            skipJsonValue(json, pos, depth + 1);
            skipJsonWhitespace(json, pos);
            if (pos < json.size() && json[pos] == ',')
                ++pos;
        }
    }
    else
    {
        while (pos < json.size())
        {
            char ch = json[pos];
            if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
                break;
            ++pos;
        }
    }
}

/** Top-level JSON object string extractor: immune to nested key spoofing and non-string value confusion. */
inline std::string extractJsonStringField(const std::string& json, const std::string& targetKey)
{
    size_t pos = 0;
    skipJsonWhitespace(json, pos);
    if (pos >= json.size() || json[pos] != '{')
        return {};
    ++pos;

    while (pos < json.size())
    {
        skipJsonWhitespace(json, pos);
        if (pos >= json.size() || json[pos] == '}')
            return {};
        if (json[pos] != '"')
            return {};
        const std::string k = parseJsonStringLiteral(json, pos);
        skipJsonWhitespace(json, pos);
        if (pos >= json.size() || json[pos] != ':')
            return {};
        ++pos;
        skipJsonWhitespace(json, pos);
        if (pos >= json.size())
            return {};
        if (k == targetKey)
        {
            if (json[pos] == '"')
                return parseJsonStringLiteral(json, pos);
            return {};
        }
        skipJsonValue(json, pos, 1);
        skipJsonWhitespace(json, pos);
        if (pos < json.size() && json[pos] == ',')
            ++pos;
    }
    return {};
}

inline std::string trimTrailingSlashes(std::string s)
{
    while (!s.empty() && s.back() == '/')
        s.pop_back();
    return s;
}

inline bool isSafeBearerToken(const std::string& tok)
{
    if (tok.empty() || tok.size() > 512)
        return false;
    for (unsigned char c : tok)
    {
        if (c <= 0x20 || c >= 0x7f)
            return false;
    }
    return true;
}

inline bool isSafeApiPrefix(const std::string& prefix)
{
    if (prefix.size() < 2 || prefix.size() > 128 || prefix[0] != '/')
        return false;
    if (prefix.find("..") != std::string::npos)
        return false;
    for (unsigned char c : prefix)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

inline bool isSafeBridgeUrl(const std::string& rawUrl, bool allowQueryOrFragment = true)
{
    if (rawUrl.empty() || rawUrl.size() > 2048)
        return false;
    for (unsigned char c : rawUrl)
    {
        if (c <= 0x20 || c >= 0x7f || c == '\\')
            return false;
    }
    if (!allowQueryOrFragment && (rawUrl.find('?') != std::string::npos || rawUrl.find('#') != std::string::npos))
        return false;

    std::string lower = rawUrl;
    for (char& ch : lower)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }

    bool isHttps = false;
    std::string rest;
    if (lower.rfind("https://", 0) == 0)
    {
        isHttps = true;
        rest = lower.substr(8);
    }
    else if (lower.rfind("http://", 0) == 0)
    {
        rest = lower.substr(7);
    }
    else
    {
        return false;
    }

    const size_t endAuth = rest.find_first_of("/?#");
    const std::string authority = (endAuth == std::string::npos) ? rest : rest.substr(0, endAuth);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;

    std::string host = authority;
    const size_t colonPos = authority.find(':');
    if (colonPos != std::string::npos)
    {
        host = authority.substr(0, colonPos);
        const std::string portStr = authority.substr(colonPos + 1);
        if (portStr.empty() || portStr.size() > 5)
            return false;
        int portVal = 0;
        for (char c : portStr)
        {
            if (c < '0' || c > '9')
                return false;
            portVal = portVal * 10 + (c - '0');
        }
        if (portVal < 1 || portVal > 65535)
            return false;
    }

    if (host.empty() || host.front() == '.' || host.back() == '.')
        return false;
    for (unsigned char c : host)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok)
            return false;
    }
    if (isHttps)
        return true;
    return host == "localhost" || host == "127.0.0.1";
}

inline bool isLocalhostBridgeUrl(const std::string& rawUrl)
{
    std::string lower = rawUrl;
    for (char& ch : lower)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    size_t pos = 0;
    if (lower.rfind("https://", 0) == 0)
        pos = 8;
    else if (lower.rfind("http://", 0) == 0)
        pos = 7;
    else
        return false;

    const size_t endAuth = lower.find_first_of("/?#", pos);
    const std::string authority = (endAuth == std::string::npos) ? lower.substr(pos) : lower.substr(pos, endAuth - pos);
    if (authority.find('@') != std::string::npos)
        return false;
    const size_t colon = authority.find(':');
    const std::string host = (colon == std::string::npos) ? authority : authority.substr(0, colon);
    return host == "localhost" || host == "127.0.0.1";
}

inline bool isSafeDerivedBrowserUrl(const std::string& apiBaseUrl,
                                    const std::string& candidateUrl,
                                    bool allowQueryOrFragment = true)
{
    if (!isSafeBridgeUrl(candidateUrl, allowQueryOrFragment))
        return false;
    // Prevent remote HTTPS servers from directing the local browser to localhost/127.0.0.1 (CSRF)
    if (!isLocalhostBridgeUrl(apiBaseUrl) && isLocalhostBridgeUrl(candidateUrl))
        return false;
    return true;
}

inline void scrubString(std::string& s)
{
    volatile char* p = s.empty() ? nullptr : &s[0];
    for (size_t i = 0; i < s.size(); ++i)
        p[i] = 0;
    s.clear();
}

static constexpr size_t kMaxHttpResponseBytes = 4U * 1024U * 1024U;

inline int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

#ifdef _WIN32
inline std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], needed);
    return out;
}

inline HttpResponse defaultWinHttpPost(const std::string& fullUrl,
                                       const std::string& jsonBody,
                                       const std::string& bearerToken,
                                       int timeoutMs)
{
    HttpResponse res;
    if (!isSafeBridgeUrl(fullUrl, true))
        return res;
    if (!bearerToken.empty() && !isSafeBearerToken(bearerToken))
        return res;

    std::wstring wurl = utf8ToWide(fullUrl);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc))
        return res;

    HINTERNET hSession = WinHttpOpen(L"PaTaskBridgeCore/0.3", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSession) return res;
    WinHttpSetTimeouts(hSession, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

    HINTERNET hConnect = WinHttpConnect(hSession, uc.lpszHostName, uc.nPort, 0);
    if (hConnect)
    {
        DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConnect, L"POST", uc.lpszUrlPath, nullptr, nullptr, nullptr, flags);
        if (hReq)
        {
            DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

            std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
            if (!bearerToken.empty())
                headers += L"Authorization: Bearer " + utf8ToWide(bearerToken) + L"\r\n";

            if (WinHttpSendRequest(hReq, headers.c_str(), static_cast<DWORD>(headers.size()),
                                   const_cast<char*>(jsonBody.data()), static_cast<DWORD>(jsonBody.size()),
                                   static_cast<DWORD>(jsonBody.size()), 0) &&
                WinHttpReceiveResponse(hReq, nullptr))
            {
                DWORD statusCode = 0;
                DWORD size = sizeof(statusCode);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    nullptr, &statusCode, &size, nullptr);
                res.statusCode = static_cast<int>(statusCode);
                res.networkOk = true;
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0)
                {
                    if (res.body.size() >= kMaxHttpResponseBytes)
                        break;
                    const DWORD toRead = (avail > 65536) ? 65536 : avail;
                    std::string chunk(toRead, '\0');
                    DWORD readBytes = 0;
                    if (!WinHttpReadData(hReq, &chunk[0], toRead, &readBytes) || readBytes == 0)
                        break;
                    const size_t remaining = kMaxHttpResponseBytes - res.body.size();
                    res.body.append(chunk.data(), (readBytes < remaining) ? readBytes : remaining);
                }
            }
            if (!headers.empty())
                SecureZeroMemory(&headers[0], headers.size() * sizeof(wchar_t));
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return res;
}
#elif defined(PATASK_CORE_USE_CURL)
inline size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* out = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    if (out->size() + total > kMaxHttpResponseBytes)
        return 0; // Abort oversized responses cleanly
    out->append(ptr, total);
    return total;
}

inline HttpResponse defaultCurlHttpPost(const std::string& fullUrl,
                                        const std::string& jsonBody,
                                        const std::string& bearerToken,
                                        int timeoutMs)
{
    HttpResponse res;
    if (!isSafeBridgeUrl(fullUrl, true))
        return res;
    if (!bearerToken.empty() && !isSafeBearerToken(bearerToken))
        return res;

    static std::once_flag curlInitOnce;
    std::call_once(curlInitOnce, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });

    CURL* curl = curl_easy_init();
    if (!curl)
        return res;

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");
    std::string auth;
    if (!bearerToken.empty())
    {
        auth = "Authorization: Bearer " + bearerToken;
        headers = curl_slist_append(headers, auth.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, fullUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonBody.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(jsonBody.size()));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res.body);

    const CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK)
    {
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        res.statusCode = static_cast<int>(code);
        res.networkOk = true;
    }

    scrubString(auth);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return res;
}
#endif

} // namespace detail

class Client
{
public:
    explicit Client(Config cfg = {}, HttpTransportFn customTransport = nullptr)
        : config(std::move(cfg)),
          transport(std::move(customTransport))
    {
        if (const char* envUrl = std::getenv("PATASK_API_URL"))
        {
            if (envUrl[0] != '\0' && detail::isSafeBridgeUrl(envUrl, false))
                config.apiBaseUrl = envUrl;
        }
        config.apiBaseUrl = detail::trimTrailingSlashes(config.apiBaseUrl);
        if (!detail::isSafeBridgeUrl(config.apiBaseUrl, false))
            config.apiBaseUrl = "https://api.patask.app";
        config.apiPrefix = detail::trimTrailingSlashes(config.apiPrefix);
        if (!detail::isSafeApiPrefix(config.apiPrefix))
            config.apiPrefix = "/api/bridge";
        frontendUrl = detail::isLocalhostBridgeUrl(config.apiBaseUrl)
                          ? "http://localhost:5173"
                          : "https://patask.app";
    }

    ~Client()
    {
        std::lock_guard<std::mutex> lock(mu);
        detail::scrubString(sessionToken);
    }

    void setTransport(HttpTransportFn fn)
    {
        std::lock_guard<std::mutex> lock(mu);
        transport = std::move(fn);
    }

    void setSessionToken(std::string tok)
    {
        if (!tok.empty() && !detail::isSafeBearerToken(tok))
            return;
        std::lock_guard<std::mutex> lock(mu);
        detail::scrubString(sessionToken);
        sessionToken = std::move(tok);
        capsSentRevision = 0;
    }

    std::string getSessionToken() const
    {
        std::lock_guard<std::mutex> lock(mu);
        return sessionToken;
    }

    std::string getFrontendUrl() const
    {
        std::lock_guard<std::mutex> lock(mu);
        return frontendUrl;
    }

    void setControlMode(const std::string& mode)
    {
        if (mode != "suggest" && mode != "assisted" && mode != "autonomous")
            return;
        std::lock_guard<std::mutex> lock(mu);
        config.controlMode = mode;
    }

    void registerCommand(CapabilitySpec spec, CommandHandlerFn handler)
    {
        std::lock_guard<std::mutex> lock(mu);
        bool updated = false;
        for (auto& c : commands)
        {
            if (c.spec.action == spec.action)
            {
                c.spec = std::move(spec);
                c.handler = std::move(handler);
                updated = true;
                break;
            }
        }
        if (!updated)
            commands.push_back({ std::move(spec), std::move(handler) });
        ++capsRevision;
    }

    void setContext(std::map<std::string, std::string> ctx)
    {
        std::lock_guard<std::mutex> lock(mu);
        contextMap = std::move(ctx);
    }

    void setMetric(const std::string& namespacedKey, double numericValue, const std::string& unit = {})
    {
        if (!std::isfinite(numericValue))
            return;
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        oss << numericValue;
        std::lock_guard<std::mutex> lock(mu);
        metricsMap[namespacedKey] = { oss.str(), unit };
    }

    void setMetricString(const std::string& namespacedKey, const std::string& strValue, const std::string& unit = {})
    {
        std::lock_guard<std::mutex> lock(mu);
        metricsMap[namespacedKey] = { "\"" + detail::jsonEscape(strValue) + "\"", unit };
    }

    struct PairingInitResult
    {
        bool ok = false;
        std::string deviceCode;
        std::string userCode;
        std::string verifyUrl;
    };

    PairingInitResult initPairing()
    {
        std::ostringstream body;
        body << "{"
             << "\"plugin_name\":\"" << detail::jsonEscape(config.toolName) << "\","
             << "\"plugin_version\":\"" << detail::jsonEscape(config.toolVersion) << "\","
             << "\"host_name\":\"" << detail::jsonEscape(config.hostName) << "\","
             << "\"device_name\":\"" << detail::jsonEscape(config.deviceName) << "\""
             << "}";
        auto resp = postJson(config.apiPrefix + "/pair/init", body.str(), {}, 10000);
        PairingInitResult out;
        if (resp.networkOk && resp.statusCode >= 200 && resp.statusCode < 300)
        {
            out.deviceCode = detail::extractJsonStringField(resp.body, "device_code");
            out.userCode = detail::extractJsonStringField(resp.body, "user_code");
            auto vurl = detail::extractJsonStringField(resp.body, "verify_url");
            out.verifyUrl = detail::isSafeDerivedBrowserUrl(config.apiBaseUrl, vurl, true) ? vurl : std::string();
            out.ok = !out.deviceCode.empty() && !out.userCode.empty();
        }
        return out;
    }

    std::string pollPairingOnce(const std::string& deviceCode)
    {
        auto resp = postJson(config.apiPrefix + "/pair/poll",
                             "{\"device_code\":\"" + detail::jsonEscape(deviceCode) + "\"}", {}, 8000);
        if (!resp.networkOk || resp.statusCode != 200)
            return "error";
        auto st = detail::extractJsonStringField(resp.body, "status");
        if (st == "authorized")
        {
            auto tok = detail::extractJsonStringField(resp.body, "token");
            auto fe = detail::extractJsonStringField(resp.body, "frontend_url");
            if (!tok.empty() && detail::isSafeBearerToken(tok))
            {
                std::lock_guard<std::mutex> lock(mu);
                detail::scrubString(sessionToken);
                sessionToken = tok;
                if (!fe.empty() && detail::isSafeDerivedBrowserUrl(config.apiBaseUrl, fe, false))
                    frontendUrl = detail::trimTrailingSlashes(fe);
                capsSentRevision = 0;
            }
            detail::scrubString(tok);
        }
        return st;
    }

    bool pollOnce(double waitSeconds = 5.0)
    {
        if (!std::isfinite(waitSeconds) || waitSeconds < 0.0)
            waitSeconds = 0.0;
        if (waitSeconds > 60.0)
            waitSeconds = 60.0;

        std::string tok;
        uint64_t curRev = 0;
        bool sendCaps = false;
        std::string payload;
        {
            std::lock_guard<std::mutex> lock(mu);
            tok = sessionToken;
            if (tok.empty()) return false;
            curRev = capsRevision;
            sendCaps = (curRev != capsSentRevision);
            payload = buildPollPayloadLocked(sendCaps, waitSeconds);
        }

        auto resp = postJson(config.apiPrefix + "/poll", payload, tok, static_cast<int>((waitSeconds + 4.0) * 1000));
        if (resp.statusCode == 401)
        {
            std::lock_guard<std::mutex> lock(mu);
            if (sessionToken == tok)
            {
                detail::scrubString(sessionToken);
                capsSentRevision = 0;
            }
            detail::scrubString(tok);
            return false;
        }
        detail::scrubString(tok);
        if (!resp.networkOk || resp.statusCode < 200 || resp.statusCode >= 300)
        {
            std::lock_guard<std::mutex> lock(mu);
            capsSentRevision = 0;
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mu);
            if (sendCaps)
                capsSentRevision = curRev;
            auto fe = detail::extractJsonStringField(resp.body, "frontend_url");
            if (!fe.empty() && detail::isSafeDerivedBrowserUrl(config.apiBaseUrl, fe, false))
                frontendUrl = detail::trimTrailingSlashes(fe);
        }
        return true;
    }

    CommandResult dispatchLocal(const std::string& action, const std::string& paramsJson, bool forceApply = false)
    {
        CapabilitySpec spec;
        CommandHandlerFn fn;
        std::string mode;
        {
            std::lock_guard<std::mutex> lock(mu);
            mode = config.controlMode;
            for (const auto& c : commands)
            {
                if (c.spec.action == action)
                {
                    spec = c.spec;
                    fn = c.handler;
                    break;
                }
            }
        }
        if (!fn)
        {
            recordActivity(action, false, "Unknown command");
            return CommandResult::failure("Unknown command: " + action);
        }
        if (spec.mutating && mode == "suggest" && !forceApply)
        {
            size_t count = 0;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (stagedQueue.size() >= 32)
                    stagedQueue.erase(stagedQueue.begin());
                stagedQueue.push_back({ action, paramsJson, spec.title.empty() ? action : spec.title });
                count = stagedQueue.size();
            }
            recordActivity(action, true, "Staged in Suggest queue");
            return CommandResult::success("{\"staged\":true,\"queued_count\":" + std::to_string(count) + "}");
        }
        auto res = fn(paramsJson);
        recordActivity(action, res.ok, res.ok ? (spec.title.empty() ? action : spec.title) : res.error);
        return res;
    }

    size_t pendingSuggestionCount() const
    {
        std::lock_guard<std::mutex> lock(mu);
        return stagedQueue.size();
    }

    int applyPendingSuggestions()
    {
        std::vector<StagedProposal> batch;
        {
            std::lock_guard<std::mutex> lock(mu);
            batch.swap(stagedQueue);
        }
        int okCount = 0;
        for (const auto& p : batch)
        {
            if (dispatchLocal(p.action, p.paramsJson, true).ok)
                ++okCount;
        }
        return okCount;
    }

    CommandResult uploadArtifactBytes(const std::string& filename,
                                      const std::string& rawBytes,
                                      const std::string& kind = "cad_step",
                                      const std::string& contentType = "application/octet-stream")
    {
        auto tok = getSessionToken();
        if (tok.empty()) return CommandResult::failure("Not connected.");
        if (rawBytes.empty() || rawBytes.size() > 15U * 1024U * 1024U)
        {
            detail::scrubString(tok);
            return CommandResult::failure("Artifact size must be 1 byte .. 15 MB.");
        }

        std::ostringstream body;
        body << "{"
             << "\"filename\":\"" << detail::jsonEscape(filename) << "\","
             << "\"content_base64\":\"" << detail::base64Encode(rawBytes) << "\","
             << "\"content_type\":\"" << detail::jsonEscape(contentType) << "\","
             << "\"kind\":\"" << detail::jsonEscape(kind) << "\""
             << "}";
        auto resp = postJson(config.apiPrefix + "/artifacts/upload", body.str(), tok, 25000);
        detail::scrubString(tok);
        if (!resp.networkOk || resp.statusCode < 200 || resp.statusCode >= 300)
            return CommandResult::failure("Upload failed HTTP " + std::to_string(resp.statusCode));
        recordActivity("artifact.upload", true, filename);
        return CommandResult::success(resp.body);
    }

    void disconnect()
    {
        std::string oldTok;
        {
            std::lock_guard<std::mutex> lock(mu);
            oldTok = sessionToken;
            detail::scrubString(sessionToken);
            capsSentRevision = 0;
        }
        if (!oldTok.empty())
        {
            postJson(config.apiPrefix + "/disconnect", "{}", oldTok, 2000);
            detail::scrubString(oldTok);
        }
    }

    std::vector<ActivityEntry> getRecentActivity() const
    {
        std::lock_guard<std::mutex> lock(mu);
        return activity;
    }

private:
    struct Entry
    {
        CapabilitySpec spec;
        CommandHandlerFn handler;
    };

    HttpResponse postJson(const std::string& path,
                          const std::string& body,
                          const std::string& bearer,
                          int timeoutMs)
    {
        const std::string fullUrl = config.apiBaseUrl + path;
        if (!detail::isSafeBridgeUrl(fullUrl, true))
            return { 0, {}, false };
        if (!bearer.empty() && !detail::isSafeBearerToken(bearer))
            return { 0, {}, false };

        HttpTransportFn localTransport;
        {
            std::lock_guard<std::mutex> lock(mu);
            localTransport = transport;
        }
        if (localTransport)
            return localTransport(fullUrl, body, bearer, timeoutMs);
#ifdef _WIN32
        return detail::defaultWinHttpPost(fullUrl, body, bearer, timeoutMs);
#elif defined(PATASK_CORE_USE_CURL)
        return detail::defaultCurlHttpPost(fullUrl, body, bearer, timeoutMs);
#else
        return { 0, {}, false };
#endif
    }

    void recordActivity(const std::string& action, bool ok, const std::string& summary)
    {
        std::lock_guard<std::mutex> lock(mu);
        activity.insert(activity.begin(), { detail::nowMs(), action, ok, summary });
        if (activity.size() > 20)
            activity.resize(20);
    }

    std::string buildPollPayloadLocked(bool includeCapabilities, double waitSeconds) const
    {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << "{"
           << "\"plugin_name\":\"" << detail::jsonEscape(config.toolName) << "\","
           << "\"plugin_version\":\"" << detail::jsonEscape(config.toolVersion) << "\","
           << "\"plugin_kind\":\"" << detail::jsonEscape(config.toolKind) << "\","
           << "\"host_name\":\"" << detail::jsonEscape(config.hostName) << "\","
           << "\"control_mode\":\"" << detail::jsonEscape(config.controlMode) << "\","
           << "\"wait_seconds\":" << waitSeconds;

        if (!contextMap.empty())
        {
            ss << ",\"context\":{";
            bool first = true;
            for (const auto& kv : contextMap)
            {
                if (!first) ss << ",";
                first = false;
                ss << "\"" << detail::jsonEscape(kv.first) << "\":\"" << detail::jsonEscape(kv.second) << "\"";
            }
            ss << "}";
        }

        if (!metricsMap.empty())
        {
            ss << ",\"metrics\":{";
            bool first = true;
            for (const auto& kv : metricsMap)
            {
                if (!first) ss << ",";
                first = false;
                ss << "\"" << detail::jsonEscape(kv.first) << "\":{"
                   << "\"value\":" << kv.second.valueJson << ","
                   << "\"unit\":\"" << detail::jsonEscape(kv.second.unit) << "\"}";
            }
            ss << "}";
        }

        if (includeCapabilities)
        {
            ss << ",\"capabilities\":[";
            for (size_t i = 0; i < commands.size(); ++i)
            {
                if (i > 0) ss << ",";
                const auto& c = commands[i].spec;
                ss << "{\"action\":\"" << detail::jsonEscape(c.action) << "\","
                   << "\"title\":\"" << detail::jsonEscape(c.title.empty() ? c.action : c.title) << "\","
                   << "\"description\":\"" << detail::jsonEscape(c.description) << "\","
                   << "\"mutating\":" << (c.mutating ? "true" : "false") << ",\"params\":[";
                for (size_t j = 0; j < c.params.size(); ++j)
                {
                    if (j > 0) ss << ",";
                    const auto& p = c.params[j];
                    ss << "{\"name\":\"" << detail::jsonEscape(p.name) << "\","
                       << "\"type\":\"" << detail::jsonEscape(p.type) << "\","
                       << "\"required\":" << (p.required ? "true" : "false") << "}";
                }
                ss << "]}";
            }
            ss << "]";
        }

        ss << "}";
        return ss.str();
    }

    Config config;
    HttpTransportFn transport;
    mutable std::mutex mu;
    std::string sessionToken;
    std::string frontendUrl;
    std::vector<Entry> commands;
    uint64_t capsRevision = 1;
    uint64_t capsSentRevision = 0;
    std::map<std::string, std::string> contextMap;
    std::map<std::string, MetricValue> metricsMap;
    std::vector<StagedProposal> stagedQueue;
    std::vector<ActivityEntry> activity;
};

} // namespace patask::core
