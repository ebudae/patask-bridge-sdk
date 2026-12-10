# patask-bridge

Zero-dependency Python SDK for connecting desktop applications, CAD/3D scripting environments, EDA tools, and CLI utilities directly to **PaTask** (`https://patask.app` or local `http://localhost:8000`).

## Installation

```bash
pip install -e .
```

## Quick Start

```python
from patask_bridge import CapabilityParam, PataskBridgeClient

client = PataskBridgeClient("MyTool", plugin_kind="tool", api_prefix="/api/bridge")

@client.command(
    "tool.ping",
    title="Ping",
    description="Return a status response from this tool.",
    params=[CapabilityParam("message", "string", default="hello")],
)
def handle_ping(params):
    return {"pong": params.get("message", "hello")}

client.pair_interactive()
client.start()
```

See the root [`README.md`](../README.md), [`PROTOCOL.md`](../PROTOCOL.md), and [`SECURITY.md`](../SECURITY.md) for full protocol and security documentation.
