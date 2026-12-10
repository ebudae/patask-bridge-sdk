#include "../include/patask_bridge_core.hpp"
#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

int main()
{
    std::vector<std::pair<std::string, std::string>> calls;

    patask::core::Config cfg;
    cfg.toolName = "MyCADTool";
    cfg.toolKind = "cad";
    cfg.hostName = "Parametric CAD 2026";
    cfg.apiBaseUrl = "http://localhost:8000";
    cfg.apiPrefix = "/api/bridge";
    cfg.controlMode = "suggest";

    patask::core::Client client(cfg, [&](const std::string& url,
                                         const std::string& body,
                                         const std::string& /*bearer*/,
                                         int /*timeoutMs*/) -> patask::core::HttpResponse {
        calls.push_back({ url, body });
        if (url.find("/pair/init") != std::string::npos)
            return { 200, "{\"device_code\":\"dc_1\",\"user_code\":\"CAD-99AA\",\"verify_url\":\"http://localhost:5173/connect-vst?code=CAD-99AA\"}", true };
        if (url.find("/pair/poll") != std::string::npos)
            return { 200, "{\"meta\":{\"token\":\"nested_spoof\"},\"status\":\"authorized\",\"token\":\"ptk_test_tok\",\"frontend_url\":\"http://localhost:5173\"}", true };
        if (url.find("/poll") != std::string::npos)
            return { 200, "{\"ok\":true,\"frontend_url\":\"http://localhost:5173\",\"commands\":[]}", true };
        if (url.find("/artifacts/upload") != std::string::npos)
            return { 200, "{\"ok\":true,\"artifact\":{\"filename\":\"bracket.step\"}}", true };
        if (url.find("/disconnect") != std::string::npos)
            return { 200, "{\"ok\":true}", true };
        return { 404, "{}", true };
    });

    int appliedCalls = 0;
    client.registerCommand(
        { "cad.set_wall_thickness", "Set Wall Thickness", "Update CAD parametric wall thickness (mm).", true,
          { { "thickness_mm", "number", "Target thickness in mm", true } } },
        [&](const std::string& /*params*/) {
            ++appliedCalls;
            return patask::core::CommandResult::success("{\"applied\":true}");
        });

    client.setContext({ { "document", "Bracket_Rev3.step" }, { "units", "mm" } });
    client.setMetric("cad:mass_kg", 0.84, "kg");
    client.setMetric("cad:bad_nan", std::numeric_limits<double>::quiet_NaN(), "kg");
    client.setMetricString("cad:material", "Steel 304");

    // 1. Pair (verifies top-level JSON extraction ignores nested spoof key)
    auto init = client.initPairing();
    assert(init.ok && init.userCode == "CAD-99AA");
    assert(init.verifyUrl == "http://localhost:5173/connect-vst?code=CAD-99AA");
    assert(client.pollPairingOnce(init.deviceCode) == "authorized");
    assert(client.getSessionToken() == "ptk_test_tok");

    // 2. Security checks: URL validation, CRLF token rejection, remote-to-localhost blocking
    assert(!patask::core::detail::isSafeBridgeUrl("http://localhost:80@evil.com"));
    assert(!patask::core::detail::isSafeBridgeUrl("https://api.patask.app?foo=bar", false));
    assert(patask::core::detail::isSafeBridgeUrl("https://api.patask.app/path?foo=bar", true));
    assert(!patask::core::detail::isSafeDerivedBrowserUrl("https://api.patask.app", "http://localhost:5173/connect", true));
    assert(patask::core::detail::isSafeDerivedBrowserUrl("https://api.patask.app", "https://patask.app/connect?code=1", true));
    client.setSessionToken("bad\r\nX-Injected: 1");
    assert(client.getSessionToken() == "ptk_test_tok");

    // 3. First poll includes capabilities + CAD metrics (excluding NaN); second poll omits capabilities (delta sync)
    assert(client.pollOnce(0.0));
    assert(calls.back().second.find("\"capabilities\"") != std::string::npos);
    assert(calls.back().second.find("cad:mass_kg") != std::string::npos);
    assert(calls.back().second.find("cad:bad_nan") == std::string::npos);

    assert(client.pollOnce(0.0));
    assert(calls.back().second.find("\"capabilities\"") == std::string::npos);

    // 4. Suggest mode queues mutating CAD changes (capped at 32) until user clicks Apply
    auto staged = client.dispatchLocal("cad.set_wall_thickness", "{\"thickness_mm\":4.5}");
    assert(staged.ok && client.pendingSuggestionCount() == 1 && appliedCalls == 0);
    assert(client.applyPendingSuggestions() == 1 && appliedCalls == 1);

    for (int i = 0; i < 40; ++i)
        client.dispatchLocal("cad.set_wall_thickness", "{\"thickness_mm\":2.0}");
    assert(client.pendingSuggestionCount() == 32);

    // 5. Upload STEP artifact
    auto up = client.uploadArtifactBytes("bracket.step", "ISO-10303-21;END-ISO-10303-21;", "cad_step", "application/step");
    assert(up.ok);

    // 6. Clean server disconnect
    client.disconnect();
    assert(client.getSessionToken().empty());
    assert(calls.back().first.find("/api/bridge/disconnect") != std::string::npos);

    std::cout << "CPP17_BRIDGE_CORE_SMOKE_OK (" << calls.size() << " HTTP calls)\n";
    return 0;
}
