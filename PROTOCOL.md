# PaTask Live Tool Bridge Protocol (v0.3)

Any desktop, CAD, 3D, EDA, robotics, IDE, or audio application can connect directly to PaTask (Cloud `https://api.patask.app` or local `http://localhost:8000`) over **6 HTTPS JSON endpoints** — with zero inbound ports, zero firewall rules, and zero third-party networking libraries.

- **Canonical base path:** `/api/bridge/*`
- **Legacy compatibility alias:** `/api/vst/*` (identical route table)

### Standard Heartbeat Fields
Every connected tool can publish structured state and metrics:
- `context`: arbitrary key-value context (`{"document": "Gearbox.step", "units": "mm"}`)
- `metrics`: namespaced key-value measurements (`{"cad:mass_kg": {"value": 1.42, "unit": "kg"}}`) — synced into PaTask's Project Brain Knowledge Atoms via `telemetry.sync_brain` (or `/sessions/{id}/sync-brain`).
- Optional audio/host payloads (`host`, `telemetry`, `dsp`) are also supported for audio applications.

---

## 1. 1-Click Device Pairing

### `POST /api/bridge/pair/init`
Starts a pairing request and returns a short human-readable code and browser approval URL.
```json
{
  "plugin_name": "MyDesktopTool",
  "plugin_version": "0.3.1",
  "host_name": "Workstation",
  "device_name": "Studio Mac",
  "track_name": "Main"
}
```
Response:
```json
{
  "device_code": "...",
  "user_code": "TOOL-7K3M-9P2Q",
  "verify_url": "https://patask.app/connect-vst?code=TOOL-7K3M-9P2Q",
  "expires_in": 600
}
```
The client opens `verify_url` in the user's default browser (only after validating scheme/host safety) and polls `/api/bridge/pair/poll` every `1.5s`.

### `POST /api/bridge/pair/poll`
```json
{ "device_code": "..." }
```
When the user approves the pairing request in PaTask, returns once:
```json
{
  "status": "authorized",
  "token": "ptk_bridge_...",
  "session_id": "<uuid>",
  "project_id": "<uuid or null>",
  "frontend_url": "https://patask.app"
}
```
The client stores `token` strictly in local owner-only storage (`patask.xml` / `patask.json` with `0600` permissions, Windows DPAPI, or optional macOS Keychain) and sends `Authorization: Bearer <token>` on all subsequent requests.

---

## 2. Heartbeat, Telemetry, Self-Declared Capabilities & Command Long-Poll

### `POST /api/bridge/poll`
Headers: `Authorization: Bearer <token>`
```json
{
  "plugin_name": "MyParametricTool",
  "plugin_version": "0.3.1",
  "plugin_kind": "cad",
  "host_name": "Workstation",
  "control_mode": "suggest",
  "context": { "document": "Housing_v4.step", "units": "mm" },
  "metrics": {
    "cad:mass_kg": { "value": 1.42, "unit": "kg" },
    "cad:wall_thickness_mm": { "value": 3.5, "unit": "mm" }
  },
  "capabilities": [
    {
      "action": "cad.set_wall_thickness",
      "title": "Set Wall Thickness",
      "description": "Update parametric wall thickness in millimeters.",
      "mutating": true,
      "params": [
        { "name": "thickness_mm", "type": "number", "required": true, "default": 3.5 }
      ]
    }
  ],
  "wait_seconds": 5.0
}
```
Because every tool declares its `capabilities` array dynamically, **PaTask discovers and executes commands for any new application without server-side changes**.

Response:
```json
{
  "ok": true,
  "session_id": "<uuid>",
  "project_id": "<uuid or null>",
  "frontend_url": "https://patask.app",
  "commands": [
    { "id": "<command_uuid>", "action": "cad.set_wall_thickness", "params": { "thickness_mm": 4.2 } }
  ]
}
```

---

## 3. Report Command Result

### `POST /api/bridge/commands/{command_id}/result`
Headers: `Authorization: Bearer <token>`
```json
{
  "ok": true,
  "result": { "thickness_mm": 4.2 },
  "error": null
}
```

---

## 4. Upload Exported Artifacts

### `POST /api/bridge/artifacts/upload`
Headers: `Authorization: Bearer <token>`
Uploads exported files (`.step`, `.stl`, `.glb`, `.png`, `.wav`, up to 15 MB) straight into the linked PaTask project storage.
```json
{
  "filename": "housing_rev4.step",
  "content_base64": "<base64>",
  "content_type": "application/step",
  "kind": "cad_step",
  "metadata": { "units": "mm" }
}
```

---

## 5. Clean Disconnect & Delta Capabilities

### `POST /api/bridge/disconnect`
Headers: `Authorization: Bearer <token>`
Immediately revokes and marks the session offline on the server when the user clicks Disconnect inside the application.

### Delta Capabilities & Built-in `batch.run`
- Clients send `capabilities` only on the first heartbeat after connecting (or when their registered capabilities change); PaTask caches them across heartbeats.
- Every SDK binding automatically supports `batch.run` (`{ "commands": [{ "action": "...", "params": {} }], "stop_on_error": true }`) for multi-step macros (capped at 32 steps).
- Optional audio telemetry fields in `telemetry`: `lufs_short` (ITU-R BS.1770 K-weighted LUFS), `crest_db`, `phase_correlation` (`-1..+1`).

---

## 6. Security, Audit Log & Real-Time WebSocket

### Session Scopes
When authorizing a pairing code, users grant explicit least-privilege scopes:
- `read_telemetry` (read live context, metrics, and telemetry)
- `run_commands` (dispatch remote actions to the tool)
- `upload_artifacts` (upload exported files via `/artifacts/upload`)
- `write_brain` (sync telemetry/metrics into Project Brain Knowledge Atoms)

### `GET /api/bridge/audit` & `DELETE /api/bridge/sessions`
- `GET /api/bridge/audit?project_id=<uuid>&limit=50`: returns the persistent audit trail of remote commands, Brain syncs, and artifact uploads (action, status, duration, error).
- `DELETE /api/bridge/sessions`: emergency kill-switch revoking all active bridge sessions for the authenticated user.

### `WS /api/bridge/ws` (Optional Real-Time Transport)
Low-latency bidirectional WebSocket channel with automatic fallback to HTTP `POST /api/bridge/poll`.
- Authenticate via `Authorization: Bearer <token>` header or first JSON frame `{"type": "auth", "token": "<token>"}` (query-string tokens are rejected).
- Server pushes `{"type": "ready", ...}` and instant `{"type": "command", "id": "...", "action": "...", "params": {...}}` frames.
- Client sends `{"type": "heartbeat", "state": {...}}`, `{"type": "command_result", "id": "...", "ok": true, "result": {...}}`, and `{"type": "ping"}`.
- Frames exceeding 128 KB are rejected with WebSocket close code `1009`.
