"""PaTask Live Bridge Reference Pack — Parametric CAD Scripting Template (Fusion 360 API).

Community reference integration template for Fusion 360's embedded Python runtime
(`adsk.core` / `adsk.fusion`) with standalone dry-run fallback when running outside
the host application.

Disclaimer: Independent open-source integration template. Not affiliated with,
sponsored by, or endorsed by Autodesk, Inc. All product names and trademarks are
the property of their respective owners.

Threading note: Inside a live CAD host, UI/document mutations must run on the host
application's main thread. Pass `main_thread_executor` (e.g. a custom-event marshaler)
when embedding inside a production add-in.
"""

from __future__ import annotations

import os
import re
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Callable, Dict, Optional

SDK_PY_ROOT = Path(__file__).resolve().parents[2] / "python"
if str(SDK_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(SDK_PY_ROOT))

from patask_bridge.client import CapabilityParam, PataskBridgeClient

try:
    import adsk.core  # type: ignore
    import adsk.fusion  # type: ignore

    HAS_FUSION = True
except Exception:
    HAS_FUSION = False


_SAFE_FILENAME_RE = re.compile(r"[^A-Za-z0-9._-]")


def _sanitize_step_filename(raw_name: Any) -> str:
    """Strictly sanitize an untrusted filename into a safe single-component `.step` basename."""
    base = Path(str(raw_name or "design_export.step")).name
    cleaned = _SAFE_FILENAME_RE.sub("_", base).lstrip("._")
    if not cleaned:
        cleaned = "design_export.step"
    if not cleaned.lower().endswith(".step"):
        cleaned = f"{cleaned}.step"
    if len(cleaned) > 120:
        cleaned = f"{cleaned[:115]}.step"
    return cleaned


def build_fusion360_bridge(
    api_base_url: str = "https://api.patask.app",
    api_prefix: str = "/api/bridge",
    main_thread_executor: Optional[Callable[[Callable[[], Any]], Any]] = None,
) -> PataskBridgeClient:
    client = PataskBridgeClient(
        plugin_name="Fusion360Bridge",
        plugin_kind="cad",
        plugin_version="0.3.1",
        host_name="CAD Python Host",
        api_base_url=api_base_url,
        api_prefix=api_prefix,
    )

    def _run_on_host(fn: Callable[[], Any]) -> Any:
        if main_thread_executor is not None:
            return main_thread_executor(fn)
        return fn()

    demo_params: Dict[str, Any] = {
        "wall_thickness_mm": 3.5,
        "shaft_diameter_mm": 18.0,
        "housing_length_mm": 120.0,
    }

    def _collect_state() -> Dict[str, Any]:
        if HAS_FUSION:
            def _read_host_state() -> Dict[str, Any]:
                app = adsk.core.Application.get()
                doc = app.activeDocument if app else None
                design = adsk.fusion.Design.cast(app.activeProduct) if app else None
                root = design.rootComponent if design else None
                mass_kg = round(root.physicalProperties.mass, 4) if root else 0.0
                vol_cm3 = round(root.physicalProperties.volume, 3) if root else 0.0
                return {
                    "context": {
                        "document": doc.name if doc else "Untitled",
                        "units": design.unitsManager.defaultLengthUnits if design else "mm",
                        "bodies_count": root.bRepBodies.count if root else 0,
                    },
                    "metrics": {
                        "cad:mass_kg": {"value": mass_kg, "unit": "kg"},
                        "cad:volume_cm3": {"value": vol_cm3, "unit": "cm3"},
                    },
                }

            return _run_on_host(_read_host_state)

        return {
            "context": {"document": "Gearbox_Housing_v4.f3d", "units": "mm", "mode": "dry_run"},
            "metrics": {
                "cad:mass_kg": {"value": 1.42, "unit": "kg"},
                "cad:wall_thickness_mm": {"value": demo_params["wall_thickness_mm"], "unit": "mm"},
                "cad:housing_length_mm": {"value": demo_params["housing_length_mm"], "unit": "mm"},
            },
        }

    client.set_state_provider(_collect_state)

    @client.command(
        "cad.get_parameters",
        title="Inspect CAD User Parameters",
        description="Read parametric dimensions and units from the active CAD design.",
        mutating=False,
    )
    def get_parameters(_params: Dict[str, Any]) -> Dict[str, Any]:
        if HAS_FUSION:
            def _read_params() -> Dict[str, Any]:
                app = adsk.core.Application.get()
                design = adsk.fusion.Design.cast(app.activeProduct)
                out = {p.name: {"expression": p.expression, "unit": p.unit} for p in design.userParameters}
                return {"parameters": out}

            return _run_on_host(_read_params)
        return {"parameters": dict(demo_params)}

    @client.command(
        "cad.set_parameters",
        title="Update CAD User Parameters",
        description="Update one or more parametric dimensions in the active CAD document.",
        mutating=True,
        params=[CapabilityParam("params", "object", "Map of { parameter_name: value_or_expression }", required=True)],
    )
    def set_parameters(params: Dict[str, Any]) -> Dict[str, Any]:
        updates = params.get("params") if isinstance(params.get("params"), dict) else params
        applied: Dict[str, Any] = {}
        if HAS_FUSION:
            def _apply_params() -> Dict[str, Any]:
                app = adsk.core.Application.get()
                design = adsk.fusion.Design.cast(app.activeProduct)
                for k, v in updates.items():
                    up = design.userParameters.itemByName(str(k))
                    if up is not None:
                        up.expression = str(v)
                        applied[str(k)] = up.expression
                return {"applied": applied, "applied_count": len(applied)}

            return _run_on_host(_apply_params)
        for k, v in updates.items():
            demo_params[str(k)] = v
            applied[str(k)] = v
        return {"applied": applied, "applied_count": len(applied)}

    @client.command(
        "cad.export_step",
        title="Export STEP & Upload to PaTask",
        description="Export active CAD design to an isolated temporary STEP (.step) file and upload to PaTask.",
        mutating=True,
        params=[
            CapabilityParam("filename", "string", "Output STEP filename (basename only)", default="design_export.step"),
            CapabilityParam("upload_to_patask", "boolean", "Upload exported STEP directly to PaTask", default=True),
        ],
    )
    def export_step(params: Dict[str, Any]) -> Dict[str, Any]:
        safe_name = _sanitize_step_filename(params.get("filename"))

        with tempfile.TemporaryDirectory(prefix="patask_step_") as tmp_dir:
            tmp_root = Path(tmp_dir).resolve()
            out_path = (tmp_root / safe_name).resolve()
            if not out_path.is_relative_to(tmp_root):
                raise ValueError("Resolved export path escaped temporary directory.")

            if HAS_FUSION:
                def _do_export() -> bool:
                    app = adsk.core.Application.get()
                    design = adsk.fusion.Design.cast(app.activeProduct)
                    export_mgr = design.exportManager
                    step_opts = export_mgr.createSTEPExportOptions(str(out_path))
                    return bool(export_mgr.execute(step_opts))

                if not _run_on_host(_do_export) or not out_path.is_file():
                    raise RuntimeError("STEP export failed in host CAD runtime.")
            else:
                out_path.write_text(
                    f"ISO-10303-21;\nHEADER;\nFILE_NAME('{safe_name}');\nENDSEC;\nEND-ISO-10303-21;\n",
                    encoding="utf-8",
                )

            result: Dict[str, Any] = {
                "filename": safe_name,
                "size_bytes": out_path.stat().st_size,
                "uploaded": False,
            }
            if bool(params.get("upload_to_patask", True)) and client.session_token:
                up = client.upload_artifact(out_path, kind="cad_step", content_type="application/step")
                result["uploaded"] = True
                result["artifact"] = up.get("artifact", up)
            return result

    return client


if __name__ == "__main__":
    api_url = os.environ.get("PATASK_API_URL", "http://localhost:8000")
    bridge = build_fusion360_bridge(api_base_url=api_url)
    if not bridge.session_token:
        print("Opening PaTask browser pairing for CAD bridge...")
        bridge.pair_interactive(open_browser=True)
    print(f"Connected CAD bridge to {bridge.api_base_url} ({len(bridge.build_capabilities())} capabilities)")
    bridge.start()
    try:
        while True:
            time.sleep(1.0)
    except KeyboardInterrupt:
        bridge.disconnect()
