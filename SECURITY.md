# Security Policy

## Supported Versions

| Version | Supported |
| --- | --- |
| 0.3.x | Yes |
| < 0.3 | No |

## Security Architecture

PaTask Bridge SDK is designed for zero-trust desktop, DAW, CAD, and 3D workstation environments:

- **Transport Security:** HTTPS is mandatory for all remote hosts across C++17, JUCE, Python, and TypeScript bindings. Plain HTTP is allowed strictly for exact `localhost` and `127.0.0.1` development servers. URLs containing embedded userinfo (`@`), backslashes, whitespace, non-ASCII/control characters, or query/fragment overrides on base URLs are rejected. Automatic HTTP 3xx redirects are disabled across all transports, HTTP responses are capped at 4 MB, and remote HTTPS servers cannot pivot local browser URLs (`verify_url`/`frontend_url`) to `localhost`/`127.0.0.1`.
- **Credential Isolation:** In JUCE applications and plugins, session tokens, server URLs, and control modes are never read from or written into shareable project files (`.als`, `.flp`, etc.). Only a non-secret instance UUID is stored in project state; tokens stay strictly in local owner-only atomic `0600` storage (with cross-process locking), System32-pinned Windows DPAPI encryption (fail-closed), or opt-in macOS Keychain (`PATASK_BRIDGE_USE_MAC_KEYCHAIN=1`, fail-closed). `PATASK_API_URL` overrides never reuse or overwrite persisted credentials from another origin.
- **Human-in-the-Loop Control:** `suggest` mode is enforced strictly client-side across all bindings and cannot be bypassed by remote payloads.
- **Least-Privilege Scopes & Auditability:** Sessions support granular scopes (`read_telemetry`, `run_commands`, `upload_artifacts`, `write_brain`), server-side rate limits, persistent command audit logs (`GET /api/bridge/audit`), and instant session revocation (`POST /api/bridge/disconnect`, `DELETE /api/bridge/sessions`).
- **WebSocket Auth Hygiene:** `WS /api/bridge/ws` accepts authentication only via the `Authorization: Bearer` header or the first JSON frame—never in URL query parameters.

## Reporting a Vulnerability

Please do not open public GitHub issues for security vulnerabilities.
Email security reports directly to **keetsandsun@keetsandsun.com** with reproduction steps and affected binding(s). We aim to acknowledge reports within 48 hours.
