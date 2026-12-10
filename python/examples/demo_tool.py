"""Minimal example: connect any Python tool (CAD, 3D, EDA, or CLI) to PaTask in 25 lines."""

import time
from patask_bridge import CapabilityParam, PataskBridgeClient

bridge = PataskBridgeClient(
    plugin_name="StudioPyTool",
    plugin_kind="script",
    api_base_url="http://localhost:8000",  # Or https://api.patask.app
)


@bridge.command(
    "tool.ping",
    title="Ping Tool",
    description="Return health and echoed message from this Python tool.",
    params=[CapabilityParam("message", "string", "Message to echo back", default="hello")],
)
def handle_ping(params):
    return {"pong": params.get("message", "hello"), "ts": time.time()}


if __name__ == "__main__":
    if not bridge.session_token:
        print("Opening browser to pair with PaTask...")
        bridge.pair_interactive(open_browser=True)
    print(f"Connected! Session ID: {bridge.session_id}")
    bridge.start()
    try:
        while True:
            time.sleep(1.0)
    except KeyboardInterrupt:
        bridge.stop()
