# PaTask Bridge SDK

Open-source client SDK for connecting native desktop applications—CAD, 3D, audio, robotics, EDA, IDEs, and custom tools—directly to **PaTask** (`https://patask.app` or local `http://localhost:8000`).

---

## Overview

The SDK implements the **PaTask Live Bridge Protocol** (`/api/bridge/*`, see [`PROTOCOL.md`](PROTOCOL.md)):
- **1-click browser pairing** with 8-character codes and granular permission scopes
- **Self-declared capabilities** so PaTask discovers tool commands automatically
- **Human-in-the-loop safety** (`Suggest`, `Assisted`, and `Autonomous` modes)
- **Live context & metric sync** into PaTask Project Brain (`telemetry.sync_brain`)
- **Artifact uploads** (`.step`, `.stl`, `.obj`, `.glb`, `.png`, `.wav`, `.pdf`, etc.)
- **Real-time WebSocket push** (`WS /api/bridge/ws`) with automatic HTTP long-poll fallback

---

## Bindings

| Directory | Language / Target | Dependencies |
|---|---|---|
| [`cpp/`](cpp/) | Header-only **C++17** (`patask::bridge_core` via CMake) | Standard library (WinHTTP on Windows, optional `libcurl` on macOS/Linux) |
| [`python/`](python/) | **Python 3.9+** (`pip install -e ./python`) | Python standard library only |
| [`ts/`](ts/) | **TypeScript / ESM** (`@patask/bridge-sdk`) | Native `fetch` & `WebSocket` |
| [`juce/patask_bridge/`](juce/patask_bridge/) | **JUCE C++** desktop & plugin module | `juce_core`, `juce_events` (+ optional audio helpers via `PATASK_BRIDGE_ENABLE_AUDIO`) |

### Optional Domain Packs
- [`packs/cad_3d/`](packs/cad_3d/): Reference Python integration templates for CAD and 3D scripting environments.
- [`juce/patask_bridge/audio/`](juce/patask_bridge/audio/): Optional DAW helpers (`PataskSpectralMeter` for LUFS/Crest/Phase telemetry, `PataskMidiInjector`, `PataskApvtsController`).

---

## Quick Start

### C++17 (CMake / Header-Only)
```cpp
#include "patask_bridge_core.hpp"

patask::core::Config cfg;
cfg.toolName = "MyDesktopTool";
cfg.toolKind = "cad";
cfg.hostName = "Workstation";
cfg.apiPrefix = "/api/bridge";

patask::core::Client bridge(cfg);
bridge.setContext({ { "document", "Assembly_v4.step" }, { "units", "mm" } });
bridge.setMetric("cad:mass_kg", 1.425, "kg");
bridge.registerCommand(
    { "cad.set_thickness", "Set Wall Thickness", "Update wall thickness (mm)", true, {} },
    [](const std::string& paramsJson) {
        return patask::core::CommandResult::success("{\"ok\":true}");
    });
```
Include `cpp/` via `add_subdirectory` or `FetchContent` and link `patask::bridge_core` (enable `-DPATASK_BRIDGE_CORE_USE_CURL=ON` for built-in libcurl HTTPS on macOS/Linux).

### Python
```bash
pip install -e ./python
```
```python
from patask_bridge.client import PataskBridgeClient

client = PataskBridgeClient("My3DTool", plugin_kind="3d", api_prefix="/api/bridge")
client.set_state_provider(lambda: {
    "context": {"document": "Scene_v2.glb", "units": "mm"},
    "metrics": {"mesh:triangles": {"value": 48200, "unit": "tris"}},
})
client.pair_interactive()
client.start()
```

### TypeScript
```bash
cd ts && npm run build
```
```ts
import { PataskBridgeClient } from '@patask/bridge-sdk';

const bridge = new PataskBridgeClient({
  pluginName: 'MyTool',
  apiPrefix: '/api/bridge',
  controlMode: 'suggest',
});

await bridge.pair();
await bridge.startWebSocketLoop(); // Automatic fallback to HTTP long-polling
```

### JUCE Module
```cmake
juce_add_module("Modules/patask_bridge")
target_link_libraries(MyApp PRIVATE patask_bridge)
```
Use `pataskBridge.saveInstanceState(xml)` / `loadInstanceState(*xml)` for per-instance state isolation (only a non-secret UUID is written to project files), and `pataskBridge.uploadArtifact(...)` to upload exported files to PaTask.

---

## Security
See [`SECURITY.md`](SECURITY.md) for the full threat model and responsible disclosure policy:
- **HTTPS enforced** for all remote servers (`http://` allowed strictly for exact `localhost` / `127.0.0.1`; embedded credentials/userinfo and control chars rejected).
- **Zero secrets in shared project files:** tokens live strictly in local `0600` storage, automatic Windows DPAPI encryption, or opt-in macOS Keychain (`PATASK_BRIDGE_USE_MAC_KEYCHAIN=1`).
- **Least-privilege scopes & audit log:** `read_telemetry`, `run_commands`, `upload_artifacts`, `write_brain`, persistent execution audit (`GET /api/bridge/audit`), and instant revocation (`DELETE /api/bridge/sessions`).

## Local Development Override
All bindings honor `PATASK_API_URL` (for example `PATASK_API_URL=http://localhost:8000`) without overwriting saved user configuration.

## License
[MIT](LICENSE) — Keets & Sun
