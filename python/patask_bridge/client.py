"""Zero-dependency PaTask Live Bridge Client for Python tools.

Works inside embedded Python runtimes (CAD, 3D, EDA, creative applications) or
standalone CLI tools using only Python's standard library.
"""

from __future__ import annotations

import base64
import json
import math
import os
import platform
import re
import secrets
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import webbrowser
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple


_MAX_HTTP_RESPONSE_BYTES = 4 * 1024 * 1024
_MAX_ARTIFACT_BYTES = 15 * 1024 * 1024
_SAFE_CMD_ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,128}$")
_SAFE_API_PREFIX_RE = re.compile(r"^/[A-Za-z0-9/_-]{1,128}$")
_SAFE_HOST_RE = re.compile(r"^[a-z0-9.-]+$")


@dataclass
class CapabilityParam:
    name: str
    type: str = "string"  # string | number | boolean | array | object
    description: str = ""
    required: bool = False
    default: Any = None

    def to_dict(self) -> Dict[str, Any]:
        out: Dict[str, Any] = {
            "name": self.name,
            "type": self.type,
            "required": self.required,
        }
        if self.description:
            out["description"] = self.description
        if self.default is not None:
            out["default"] = self.default
        return out


@dataclass
class CapabilitySpec:
    action: str
    title: str = ""
    description: str = ""
    mutating: bool = False
    params: List[CapabilityParam] = field(default_factory=list)

    def to_dict(self) -> Dict[str, Any]:
        return {
            "action": self.action,
            "title": self.title or self.action,
            "description": self.description,
            "mutating": self.mutating,
            "params": [p.to_dict() for p in self.params],
        }


TransportFn = Callable[[str, Dict[str, Any], Dict[str, str], float], Tuple[int, Dict[str, Any]]]


class _NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    """Disable automatic HTTP 3xx redirects so Bearer tokens are never forwarded off-origin."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):  # type: ignore[override]
        raise urllib.error.HTTPError(
            req.full_url,
            code,
            "HTTP redirects are disabled for PaTask bridge requests.",
            headers,
            fp,
        )


_NO_REDIRECT_OPENER = urllib.request.build_opener(_NoRedirectHandler())


def _is_safe_bearer_token(tok: Any) -> bool:
    if not isinstance(tok, str) or not tok or len(tok) > 4096:
        return False
    return all(0x21 <= ord(ch) <= 0x7E for ch in tok)


def _is_safe_command_id(cid: Any) -> bool:
    return isinstance(cid, str) and bool(_SAFE_CMD_ID_RE.match(cid))


def _validate_api_prefix(prefix: str) -> str:
    clean = (prefix or "/api/bridge").strip().rstrip("/")
    if not clean.startswith("/"):
        clean = f"/{clean}"
    if ".." in clean or not _SAFE_API_PREFIX_RE.match(clean):
        raise ValueError(f"Invalid PaTask API prefix: {prefix!r}")
    return clean


def is_safe_bridge_url(url: str, *, allow_query_or_fragment: bool = True) -> bool:
    """Enforce HTTPS for all remote servers; allow HTTP strictly for localhost / 127.0.0.1.

    Rejects control characters, non-ASCII characters, whitespace, backslashes,
    userinfo credentials (`@`), invalid ports, and (for base URLs) query/fragment parts.
    """
    raw = (url or "").strip()
    if not raw or len(raw) > 2048:
        return False
    if any((ord(ch) <= 0x20 or ord(ch) >= 0x7F or ch == "\\") for ch in raw):
        return False
    try:
        parsed = urllib.parse.urlparse(raw)
        port = parsed.port  # Validates numeric port range 0..65535
    except Exception:
        return False
    if port is not None and (port < 1 or port > 65535):
        return False
    if parsed.username is not None or parsed.password is not None or "@" in (parsed.netloc or ""):
        return False
    if not allow_query_or_fragment and (parsed.query or parsed.fragment or "?" in raw or "#" in raw):
        return False
    scheme = (parsed.scheme or "").lower()
    host = (parsed.hostname or "").lower()
    if not host or not _SAFE_HOST_RE.match(host):
        return False
    if scheme == "https":
        return True
    if scheme == "http" and host in ("localhost", "127.0.0.1"):
        return True
    return False


def _is_localhost_url(url: str) -> bool:
    try:
        parsed = urllib.parse.urlparse((url or "").strip())
        return (parsed.hostname or "").lower() in ("localhost", "127.0.0.1")
    except Exception:
        return False


def is_safe_derived_browser_url(
    api_base_url: str,
    candidate_url: str,
    *,
    allow_query_or_fragment: bool = True,
) -> bool:
    """Validate server-supplied browser URLs and block remote-to-localhost CSRF pivots."""
    if not is_safe_bridge_url(candidate_url, allow_query_or_fragment=allow_query_or_fragment):
        return False
    if not _is_localhost_url(api_base_url) and _is_localhost_url(candidate_url):
        return False
    return True


def _validate_bridge_url(url: str) -> str:
    clean = (url or "").strip().rstrip("/")
    if not is_safe_bridge_url(clean, allow_query_or_fragment=False):
        raise ValueError(
            f"Insecure or invalid PaTask bridge URL '{url}': HTTPS required (HTTP only allowed for localhost/127.0.0.1)."
        )
    return clean


def _default_config_dir(app_name: str) -> Path:
    safe = "".join(ch if (ch.isalnum() or ch in "-_") else "_" for ch in app_name).strip("._") or "patask_tool"
    if platform.system() == "Darwin":
        base = Path.home() / "Library" / "Application Support"
    elif platform.system() == "Windows":
        base = Path(os.environ.get("APPDATA") or Path.home())
    else:
        base = Path(os.environ.get("XDG_CONFIG_HOME") or (Path.home() / ".config"))
    out = base / safe
    out.mkdir(parents=True, exist_ok=True)
    if platform.system() != "Windows":
        try:
            os.chmod(out, 0o700)
        except OSError:
            pass
    return out


class PataskBridgeClient:
    """Native HTTPS long-polling bridge client for connecting any Python tool to PaTask."""

    def __init__(
        self,
        plugin_name: str,
        plugin_kind: str = "tool",
        plugin_version: str = "0.3.1",
        host_name: Optional[str] = None,
        api_base_url: str = "https://api.patask.app",
        api_prefix: str = "/api/bridge",
        config_path: Optional[Path] = None,
        transport: Optional[TransportFn] = None,
    ) -> None:
        self.plugin_name = plugin_name
        self.plugin_kind = plugin_kind
        self.plugin_version = plugin_version
        self.host_name = host_name or f"Python {platform.python_version()}"
        self.api_base_url = _validate_bridge_url(api_base_url)
        self.api_prefix = _validate_api_prefix(api_prefix)
        self._persisted_api_base_url = self.api_base_url
        self._api_url_from_env = False
        self.control_mode = "assisted"
        self.session_token: Optional[str] = None
        self.session_id: Optional[str] = None
        self.project_id: Optional[str] = None
        self.frontend_url: str = "http://localhost:5173" if _is_localhost_url(self.api_base_url) else "https://patask.app"

        self._owns_config_dir = config_path is None
        self._config_path = config_path or (_default_config_dir(plugin_name) / "patask.json")
        self._transport = transport or self._urllib_post
        self._lock = threading.RLock()
        self._commands: Dict[str, Tuple[CapabilitySpec, Callable[[Dict[str, Any]], Any]]] = {}
        self._caps_revision = 1
        self._caps_sent_revision = 0
        self._staged_proposals: List[Dict[str, Any]] = []
        self._state_provider: Optional[Callable[[], Dict[str, Any]]] = None
        self._stop_event = threading.Event()
        self._thread: Optional[threading.Thread] = None

        self._load_config()

    def _load_config(self) -> None:
        with self._lock:
            if self._config_path.exists():
                try:
                    data = json.loads(self._config_path.read_text(encoding="utf-8"))
                    if isinstance(data, dict):
                        if data.get("api_base_url"):
                            cand_api = str(data["api_base_url"]).strip().rstrip("/")
                            if is_safe_bridge_url(cand_api, allow_query_or_fragment=False):
                                self.api_base_url = cand_api
                        if data.get("frontend_url"):
                            cand_fe = str(data["frontend_url"]).strip().rstrip("/")
                            if is_safe_derived_browser_url(
                                self.api_base_url, cand_fe, allow_query_or_fragment=False
                            ):
                                self.frontend_url = cand_fe
                        tok = data.get("session_token")
                        if _is_safe_bearer_token(tok):
                            self.session_token = tok
                        self.session_id = str(data["session_id"]) if data.get("session_id") else None
                        self.project_id = str(data["project_id"]) if data.get("project_id") else None
                        if data.get("control_mode") in ("suggest", "assisted", "autonomous"):
                            self.control_mode = data["control_mode"]
                except Exception:
                    pass

            self._persisted_api_base_url = self.api_base_url
            env_url = (os.environ.get("PATASK_API_URL") or "").strip().rstrip("/")
            if env_url:
                validated_env = _validate_bridge_url(env_url)
                if validated_env != self._persisted_api_base_url:
                    # Never reuse a persisted session token against a different PATASK_API_URL origin
                    self.session_token = None
                    self.session_id = None
                    self.project_id = None
                    self.frontend_url = (
                        "http://localhost:5173" if _is_localhost_url(validated_env) else "https://patask.app"
                    )
                self.api_base_url = validated_env
                self._api_url_from_env = True

    def _save_config(self) -> None:
        with self._lock:
            if self._api_url_from_env and self.api_base_url != self._persisted_api_base_url:
                # Ephemeral PATASK_API_URL override sessions are kept in memory only
                return

            payload = {
                "api_base_url": self.api_base_url,
                "frontend_url": self.frontend_url,
                "session_token": self.session_token,
                "session_id": self.session_id,
                "project_id": self.project_id,
                "control_mode": self.control_mode,
            }

        self._config_path.parent.mkdir(parents=True, exist_ok=True)
        if self._owns_config_dir and platform.system() != "Windows":
            try:
                os.chmod(self._config_path.parent, 0o700)
            except OSError:
                pass

        raw_bytes = json.dumps(payload, indent=2).encode("utf-8")
        tmp_path = self._config_path.with_name(f".{self._config_path.name}.{secrets.token_hex(8)}.tmp")
        if platform.system() != "Windows":
            flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
            fd = os.open(str(tmp_path), flags, 0o600)
            try:
                os.write(fd, raw_bytes)
                os.fsync(fd)
            except Exception:
                try:
                    os.unlink(tmp_path)
                except OSError:
                    pass
                raise
            finally:
                os.close(fd)
            os.replace(tmp_path, self._config_path)
        else:
            tmp_path.write_bytes(raw_bytes)
            os.replace(tmp_path, self._config_path)

    def _urllib_post(
        self,
        path: str,
        payload: Dict[str, Any],
        headers: Dict[str, str],
        timeout: float,
    ) -> Tuple[int, Dict[str, Any]]:
        url = f"{self.api_base_url}{path}"
        if not is_safe_bridge_url(url, allow_query_or_fragment=True):
            raise ValueError("Refused to send bridge request to unsafe URL.")
        for hk, hv in headers.items():
            if any(ch in str(hk) or ch in str(hv) for ch in ("\r", "\n")):
                raise ValueError("Invalid HTTP header value.")

        body = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(
            url,
            data=body,
            headers={"Content-Type": "application/json", "Accept": "application/json", **headers},
            method="POST",
        )
        try:
            with _NO_REDIRECT_OPENER.open(req, timeout=timeout) as resp:
                raw_bytes = resp.read(_MAX_HTTP_RESPONSE_BYTES + 1)
                if len(raw_bytes) > _MAX_HTTP_RESPONSE_BYTES:
                    raise ValueError("Bridge HTTP response exceeded 4 MB safety limit.")
                raw = raw_bytes.decode("utf-8")
                parsed = json.loads(raw) if raw else {}
                return resp.status, (parsed if isinstance(parsed, dict) else {"value": parsed})
        except urllib.error.HTTPError as exc:
            raw_bytes = exc.read(_MAX_HTTP_RESPONSE_BYTES) if exc.fp is not None else b""
            raw = raw_bytes.decode("utf-8", errors="ignore")
            try:
                parsed = json.loads(raw) if raw else {}
                if not isinstance(parsed, dict):
                    parsed = {"detail": parsed}
            except Exception:
                parsed = {"detail": raw}
            return exc.code, parsed

    def register_command(
        self,
        spec: CapabilitySpec,
        handler: Callable[[Dict[str, Any]], Any],
    ) -> None:
        with self._lock:
            self._commands[spec.action] = (spec, handler)
            self._caps_revision += 1

    def command(
        self,
        action: str,
        *,
        title: str = "",
        description: str = "",
        mutating: bool = False,
        params: Optional[List[CapabilityParam]] = None,
    ) -> Callable[[Callable[[Dict[str, Any]], Any]], Callable[[Dict[str, Any]], Any]]:
        """Decorator to register a PaTask-callable tool command with auto-discovered metadata."""

        def _decorator(fn: Callable[[Dict[str, Any]], Any]) -> Callable[[Dict[str, Any]], Any]:
            spec = CapabilitySpec(
                action=action,
                title=title or action,
                description=description or (fn.__doc__ or "").strip(),
                mutating=mutating,
                params=params or [],
            )
            self.register_command(spec, fn)
            return fn

        return _decorator

    def set_state_provider(self, fn: Callable[[], Dict[str, Any]]) -> None:
        with self._lock:
            self._state_provider = fn

    def build_capabilities(self) -> List[Dict[str, Any]]:
        with self._lock:
            caps = [spec.to_dict() for spec, _ in self._commands.values()]
            has_batch = "batch.run" in self._commands
        if not has_batch:
            caps.append(
                CapabilitySpec(
                    action="batch.run",
                    title="Run Command Batch",
                    description="Execute multiple tool commands sequentially in a single round-trip.",
                    mutating=False,
                    params=[
                        CapabilityParam("commands", "array", "Array of { action, params } command objects", required=True),
                        CapabilityParam("stop_on_error", "boolean", "Stop remaining steps if one fails", default=True),
                    ],
                ).to_dict()
            )
        return caps

    def disconnect(self) -> None:
        with self._lock:
            tok = self.session_token
            self.session_token = None
            self.session_id = None
            self.project_id = None
            self._caps_sent_revision = 0
        self._save_config()
        if tok and _is_safe_bearer_token(tok):
            try:
                self._transport(f"{self.api_prefix}/disconnect", {}, {"Authorization": f"Bearer {tok}"}, 3.0)
            except Exception:
                pass

    def upload_artifact(
        self,
        file_path: Path,
        *,
        kind: str = "artifact",
        content_type: str = "application/octet-stream",
        metadata: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        with self._lock:
            tok = self.session_token
        if not tok or not _is_safe_bearer_token(tok):
            raise RuntimeError("Not paired. Call pair_interactive() first.")
        p = Path(file_path)
        if not p.is_file():
            raise FileNotFoundError("Artifact file does not exist.")
        size_bytes = p.stat().st_size
        if size_bytes <= 0 or size_bytes > _MAX_ARTIFACT_BYTES:
            raise ValueError("Artifact size must be between 1 byte and 15 MB.")
        raw = p.read_bytes()
        if len(raw) > _MAX_ARTIFACT_BYTES:
            raise ValueError("Artifact exceeds 15 MB upload limit.")
        payload: Dict[str, Any] = {
            "filename": p.name,
            "content_base64": base64.b64encode(raw).decode("ascii"),
            "content_type": content_type,
            "kind": kind,
            "metadata": metadata or {},
        }
        status, body = self._transport(
            f"{self.api_prefix}/artifacts/upload",
            payload,
            {"Authorization": f"Bearer {tok}"},
            25.0,
        )
        if status < 200 or status >= 300:
            raise RuntimeError(f"Artifact upload failed (HTTP {status}): {body}")
        return body

    def init_pairing(self, open_browser: bool = True, track_name: Optional[str] = None) -> Dict[str, Any]:
        payload: Dict[str, Any] = {
            "plugin_name": self.plugin_name,
            "plugin_version": self.plugin_version,
            "host_name": self.host_name,
            "device_name": platform.node() or "Desktop",
        }
        if track_name:
            payload["track_name"] = track_name
        status, body = self._transport(f"{self.api_prefix}/pair/init", payload, {}, 10.0)
        if status < 200 or status >= 300:
            raise RuntimeError(f"Pairing init failed (HTTP {status}): {body}")
        verify_url = body.get("verify_url")
        if open_browser and isinstance(verify_url, str) and is_safe_derived_browser_url(
            self.api_base_url, verify_url, allow_query_or_fragment=True
        ):
            webbrowser.open(verify_url)
        return body

    def wait_for_pairing(self, device_code: str, timeout_seconds: float = 300.0, interval: float = 1.5) -> str:
        deadline = time.monotonic() + timeout_seconds
        while time.monotonic() < deadline and not self._stop_event.is_set():
            status, body = self._transport(f"{self.api_prefix}/pair/poll", {"device_code": device_code}, {}, 8.0)
            if status == 200 and isinstance(body, dict):
                st = body.get("status")
                tok = body.get("token")
                if st == "authorized" and _is_safe_bearer_token(tok):
                    with self._lock:
                        self.session_token = tok
                        self.session_id = str(body["session_id"]) if body.get("session_id") else None
                        self.project_id = str(body["project_id"]) if body.get("project_id") else None
                        if body.get("frontend_url"):
                            cand_fe = str(body["frontend_url"]).strip().rstrip("/")
                            if is_safe_derived_browser_url(
                                self.api_base_url, cand_fe, allow_query_or_fragment=False
                            ):
                                self.frontend_url = cand_fe
                        self._caps_sent_revision = 0
                    self._save_config()
                    return tok
                if st in ("expired", "not_found", "consumed"):
                    raise RuntimeError(f"Pairing ended with status: {st}")
            time.sleep(interval)
        raise TimeoutError("Timed out waiting for PaTask pairing approval.")

    def pair_interactive(self, open_browser: bool = True) -> str:
        info = self.init_pairing(open_browser=open_browser)
        return self.wait_for_pairing(info["device_code"], timeout_seconds=float(info.get("expires_in", 600)))

    def _execute_single(
        self,
        action: str,
        params: Dict[str, Any],
        *,
        _force_apply: bool = False,
    ) -> Tuple[bool, Dict[str, Any], Optional[str]]:
        safe_params = params if isinstance(params, dict) else {}

        if action == "batch.run":
            steps_raw = safe_params.get("commands")
            if not isinstance(steps_raw, list):
                return False, {}, "batch.run requires a list of commands."
            steps = steps_raw[:32]
            stop_on_error = bool(safe_params.get("stop_on_error", True))
            out_steps = []
            ok_cnt = 0
            err_cnt = 0
            for step in steps:
                if not isinstance(step, dict):
                    continue
                sub_action = str(step.get("action") or "").strip()
                sub_params = step.get("params") if isinstance(step.get("params"), dict) else {}
                if not sub_action or sub_action == "batch.run":
                    continue
                s_ok, s_res, s_err = self._execute_single(sub_action, sub_params, _force_apply=_force_apply)
                out_steps.append({"action": sub_action, "ok": s_ok, "result": s_res, "error": s_err})
                if s_ok:
                    ok_cnt += 1
                else:
                    err_cnt += 1
                    if stop_on_error:
                        break
            return (
                err_cnt == 0,
                {"succeeded": ok_cnt, "failed": err_cnt, "steps": out_steps},
                None if err_cnt == 0 else f"Batch completed with {err_cnt} failed step(s).",
            )

        with self._lock:
            entry = self._commands.get(action)
            mode = self.control_mode
        if entry is None:
            return False, {}, f"Unknown command '{action}' for {self.plugin_name}"
        spec, handler = entry
        if spec.mutating and mode == "suggest" and not _force_apply:
            with self._lock:
                self._staged_proposals.append(
                    {"action": action, "params": dict(safe_params), "title": spec.title or action}
                )
                if len(self._staged_proposals) > 32:
                    self._staged_proposals = self._staged_proposals[-32:]
                queued_count = len(self._staged_proposals)
            return (
                True,
                {"staged": True, "queued_count": queued_count, "action": action},
                None,
            )
        try:
            raw_res = handler(safe_params)
            return True, (raw_res if isinstance(raw_res, dict) else {"value": raw_res}), None
        except Exception as exc:
            return False, {}, str(exc)

    def get_pending_suggestions(self) -> List[Dict[str, Any]]:
        with self._lock:
            return list(self._staged_proposals)

    def apply_pending_suggestions(self) -> int:
        with self._lock:
            batch = list(self._staged_proposals)
            self._staged_proposals.clear()
        applied = 0
        for item in batch:
            ok, _, _ = self._execute_single(item["action"], item.get("params") or {}, _force_apply=True)
            if ok:
                applied += 1
        return applied

    def poll_once(self, wait_seconds: float = 5.0) -> int:
        if not math.isfinite(wait_seconds) or wait_seconds < 0.0:
            wait_seconds = 0.0
        if wait_seconds > 60.0:
            wait_seconds = 60.0

        with self._lock:
            tok = self.session_token
            state_fn = self._state_provider
            cur_rev = self._caps_revision
            sending_caps = cur_rev != self._caps_sent_revision
            mode = self.control_mode

        if not tok or not _is_safe_bearer_token(tok):
            raise RuntimeError("Not paired. Call pair_interactive() first.")

        extra_state = state_fn() if state_fn else {}
        if not isinstance(extra_state, dict):
            extra_state = {}

        payload: Dict[str, Any] = {
            **extra_state,
            "plugin_name": self.plugin_name,
            "plugin_version": self.plugin_version,
            "plugin_kind": self.plugin_kind,
            "host_name": self.host_name,
            "control_mode": mode,
            "wait_seconds": wait_seconds,
        }
        if sending_caps:
            payload["capabilities"] = self.build_capabilities()
        headers = {"Authorization": f"Bearer {tok}"}
        status, body = self._transport(f"{self.api_prefix}/poll", payload, headers, wait_seconds + 7.0)
        if status == 401:
            should_save = False
            with self._lock:
                if self.session_token == tok:
                    self.session_token = None
                    self._caps_sent_revision = 0
                    should_save = True
            if should_save:
                self._save_config()
            raise PermissionError("PaTask session revoked.")
        if status < 200 or status >= 300 or not isinstance(body, dict):
            with self._lock:
                self._caps_sent_revision = 0
            return 0
        with self._lock:
            if sending_caps:
                self._caps_sent_revision = cur_rev
            if body.get("frontend_url"):
                cand_fe = str(body["frontend_url"]).strip().rstrip("/")
                if is_safe_derived_browser_url(
                    self.api_base_url, cand_fe, allow_query_or_fragment=False
                ):
                    self.frontend_url = cand_fe

        commands = body.get("commands")
        if not isinstance(commands, list):
            return 0
        executed = 0
        for cmd in commands:
            if not isinstance(cmd, dict):
                continue
            cid = cmd.get("id")
            action = cmd.get("action")
            params = cmd.get("params") if isinstance(cmd.get("params"), dict) else {}
            if not _is_safe_command_id(cid) or not isinstance(action, str) or not action.strip():
                continue
            ok, result, error = self._execute_single(action.strip(), params)

            res_payload = {"ok": ok, "result": result, "error": error}
            try:
                res_status, _ = self._transport(
                    f"{self.api_prefix}/commands/{cid}/result",
                    res_payload,
                    headers,
                    10.0,
                )
                should_retry = res_status >= 500
            except Exception:
                should_retry = True

            if should_retry and not self._stop_event.is_set():
                time.sleep(0.3)
                if not self._stop_event.is_set():
                    try:
                        self._transport(
                            f"{self.api_prefix}/commands/{cid}/result",
                            res_payload,
                            headers,
                            10.0,
                        )
                    except Exception:
                        pass
            executed += 1
        return executed

    def start(self, wait_seconds: float = 5.0) -> None:
        if self._thread and self._thread.is_alive():
            return
        self._stop_event.clear()

        def _loop() -> None:
            consecutive_errors = 0
            while not self._stop_event.is_set():
                with self._lock:
                    has_token = bool(self.session_token)
                if not has_token:
                    self._stop_event.wait(1.0)
                    continue
                try:
                    self.poll_once(wait_seconds=wait_seconds)
                    consecutive_errors = 0
                except PermissionError:
                    consecutive_errors = 0
                    break
                except Exception:
                    consecutive_errors = min(consecutive_errors + 1, 5)
                    backoff = min(30.0, 2.0 * (2 ** (consecutive_errors - 1)))
                    self._stop_event.wait(backoff)

        self._thread = threading.Thread(target=_loop, name=f"PaTaskBridge-{self.plugin_name}", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop_event.set()
        if self._thread and self._thread.is_alive():
            self._thread.join(timeout=3.0)
