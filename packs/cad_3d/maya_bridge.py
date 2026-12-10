"""PaTask Live Bridge Reference Pack — 3D Scene Scripting Template (Maya API).

Community reference integration template for embedded 3D Python (`maya.cmds`) with
standalone dry-run fallback when running outside the host application.

Disclaimer: Independent open-source integration template. Not affiliated with,
sponsored by, or endorsed by Autodesk, Inc. All product names and trademarks are
the property of their respective owners.

Threading note: Inside a live 3D host, `maya.cmds` calls must run on the main GUI
thread (e.g. via `maya.utils.executeInMainThreadWithResult`). Pass
`main_thread_executor` when embedding inside a live session.
"""

from __future__ import annotations

import sys
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

SDK_PY_ROOT = Path(__file__).resolve().parents[2] / "python"
if str(SDK_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(SDK_PY_ROOT))

from patask_bridge.client import CapabilityParam, PataskBridgeClient

try:
    import maya.cmds as cmds  # type: ignore

    HAS_MAYA = True
except Exception:
    HAS_MAYA = False


def build_maya_bridge(
    api_base_url: str = "https://api.patask.app",
    api_prefix: str = "/api/bridge",
    main_thread_executor: Optional[Callable[[Callable[[], Any]], Any]] = None,
) -> PataskBridgeClient:
    client = PataskBridgeClient(
        plugin_name="Scene3DBridge",
        plugin_kind="3d",
        plugin_version="0.3.1",
        host_name="3D Python Host",
        api_base_url=api_base_url,
        api_prefix=api_prefix,
    )

    def _run_on_host(fn: Callable[[], Any]) -> Any:
        if main_thread_executor is not None:
            return main_thread_executor(fn)
        return fn()

    def _collect_state() -> Dict[str, Any]:
        if HAS_MAYA:
            def _read_scene() -> Dict[str, Any]:
                scene_name = cmds.file(q=True, sn=True, shn=True) or "untitled.ma"
                meshes = cmds.ls(type="mesh") or []
                sel = cmds.ls(sl=True) or []
                return {
                    "context": {"scene": scene_name, "selected": sel[:5]},
                    "metrics": {
                        "scene:mesh_count": {"value": len(meshes), "unit": "meshes"},
                        "scene:selected_count": {"value": len(sel), "unit": "objects"},
                    },
                }

            return _run_on_host(_read_scene)
        return {
            "context": {"scene": "hero_character_rig.ma", "mode": "dry_run"},
            "metrics": {"scene:mesh_count": {"value": 24, "unit": "meshes"}},
        }

    client.set_state_provider(_collect_state)

    @client.command(
        "scene.list_objects",
        title="List 3D Scene Objects",
        description="List top-level transforms and meshes in the active 3D scene.",
        mutating=False,
        params=[CapabilityParam("type", "string", "Node type filter (e.g. mesh, camera, light)", default="transform")],
    )
    def list_objects(params: Dict[str, Any]) -> Dict[str, Any]:
        node_type = str(params.get("type") or "transform").strip()[:64]
        if HAS_MAYA:
            def _list() -> Dict[str, Any]:
                objs = cmds.ls(type=node_type) or []
                return {"type": node_type, "count": len(objs), "objects": objs[:100]}

            return _run_on_host(_list)
        return {"type": node_type, "count": 3, "objects": ["HeroMesh", "MainCam", "KeyLight"]}

    @client.command(
        "scene.select",
        title="Select Scene Objects",
        description="Select one or more named objects in the active 3D viewport.",
        mutating=True,
        params=[CapabilityParam("names", "array", "List of object names to select", required=True)],
    )
    def select_objects(params: Dict[str, Any]) -> Dict[str, Any]:
        raw_names = params.get("names")
        names: List[str] = [str(n) for n in raw_names[:100]] if isinstance(raw_names, list) else []
        if HAS_MAYA:
            _run_on_host(lambda: cmds.select(names, replace=True))
        return {"selected": names}

    return client
