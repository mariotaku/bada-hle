#!/usr/bin/env python3
"""MCP bridge for bada-hle.

Exposes the emulator's localhost control port (BADA_CONTROL_PORT) as MCP tools so
an agent can launch the HLE, drive touch/gestures, capture frames inline, trace
function arguments, and peek/poke/call guest memory.

Setup:
    pip install "mcp[cli]" pillow
    # then add to .mcp.json (see tools/mcp/README.md)

The emulator is launched with BADA_CONTROL_PORT set; each tool opens a short-lived
TCP connection to 127.0.0.1:<port>, sends one command line, and reads one reply
line (the same protocol as stdin). Screenshots are returned as inline images.
"""
import os
import socket
import subprocess
import tempfile
import time

from mcp.server.fastmcp import FastMCP, Image
from mcp.types import ToolAnnotations

mcp = FastMCP("bada-hle")

# Advisory hints (a client may use them to auto-approve safe tools / warn on
# risky ones). RO = observes only; RW = changes app state; DESTRUCTIVE = writes
# memory, runs guest code, or tears down the process.
RO = ToolAnnotations(readOnlyHint=True, idempotentHint=True)
RW = ToolAnnotations(readOnlyHint=False)
DESTRUCTIVE = ToolAnnotations(readOnlyHint=False, destructiveHint=True)

_HERE = os.path.dirname(os.path.abspath(__file__))
_DEFAULT_EXE = os.environ.get(
    "BADA_HLE_EXE", os.path.normpath(os.path.join(_HERE, "..", "..", "build", "bada-hle.exe"))
)
_state = {"proc": None, "host": "127.0.0.1", "port": int(os.environ.get("BADA_CONTROL_PORT", "4500"))}


def _send(line: str) -> str:
    """Send one command line to the control port and return the reply line."""
    with socket.create_connection((_state["host"], _state["port"]), timeout=30) as s:
        s.sendall((line + "\n").encode())
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(8192)
            if not chunk:
                break
            buf += chunk
        return buf.split(b"\n", 1)[0].decode("utf-8", "replace")


def _wait_port(port: int, timeout: float = 30.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection((_state["host"], port), timeout=1):
                return True
        except OSError:
            time.sleep(0.4)
    return False


@mcp.tool(annotations=ToolAnnotations(readOnlyHint=False, openWorldHint=True))
def launch(package_dir: str, app_id: str = "", control_port: int = 0) -> str:
    """Launch bada-hle on a bada package directory (the one with Signature.xml)
    with the control server enabled. Returns once the control port is reachable."""
    port = control_port or _state["port"]
    env = dict(os.environ, BADA_CONTROL_PORT=str(port))
    _state["port"] = port
    _state["proc"] = subprocess.Popen([_DEFAULT_EXE, package_dir, app_id, "0"], env=env)
    ok = _wait_port(port)
    return f"launched pid={_state['proc'].pid} port={port} reachable={ok}"


@mcp.tool(annotations=RO)
def attach(port: int) -> str:
    """Attach to an already-running bada-hle whose control port is `port`."""
    _state["port"] = port
    return f"attached port={port} reachable={_wait_port(port, 3)}"


@mcp.tool(annotations=RO)
def screenshot() -> Image:
    """Capture the current frame and return it as an inline PNG."""
    from PIL import Image as PILImage

    bmp = os.path.join(tempfile.gettempdir(), "bada_shot.bmp")
    _send(f"screenshot {bmp}")
    png = os.path.splitext(bmp)[0] + ".png"
    PILImage.open(bmp).save(png)
    return Image(path=png)


@mcp.tool(annotations=RW)
def tap(x: int, y: int) -> str:
    """Tap (press+release) at window pixel (x, y)."""
    return _send(f"gesture {x} {y}")


@mcp.tool(annotations=RW)
def gesture(points: list[int]) -> str:
    """Play a slash gesture. `points` is a flat [x0,y0,x1,y1,...] list of window
    pixels; it presses at the first, drags through the rest (one per frame), and
    releases at the last."""
    return _send("gesture " + " ".join(str(p) for p in points))


@mcp.tool(annotations=RW)
def touch(kind: str, x: int, y: int) -> str:
    """Single touch event. kind is 'down', 'move', or 'up'."""
    return _send(f"touch {kind} {x} {y}")


@mcp.tool(annotations=RO)
def trace_args(func: str, types: str, count: int = 1) -> str:
    """Print the next `count` calls' arguments to func (symbol substring or
    0xADDR). `types` has one char per arg: i u x/p f s b (int/uint/hex/float/
    string/bool); integer and float args are counted independently."""
    return _send(f"args {func} {types} {count}")


@mcp.tool(annotations=RO)
def peek(addr: str, length: int) -> str:
    """Read `length` bytes of guest memory; hex. `addr` is 0xHEX, a decimal, or
    an exported symbol name/substring (e.g. 'GlesForm12OnTouchMoved'), with an
    optional +off/-off suffix (e.g. 'OnTouchMoved+0x4', '0x80001000+24')."""
    return _send(f"peek {addr} {length}")


@mcp.tool(annotations=DESTRUCTIVE)
def poke(addr: str, hexbytes: str) -> str:
    """Write hex bytes (e.g. 'deadbeef') to guest memory. `addr` is 0xHEX, a
    decimal, or an exported symbol name/substring."""
    return _send(f"poke {addr} {hexbytes}")


@mcp.tool(annotations=DESTRUCTIVE)
def call(func: str, args: list[str] | None = None) -> str:
    """Call a guest function (symbol substring or 0xADDR) with integer/pointer
    args; returns r0. (Float args are not supported via this path.)"""
    return _send("call " + func + ("".join(" " + a for a in (args or []))))


@mcp.tool(annotations=DESTRUCTIVE)
def command(line: str) -> str:
    """Send a raw control-protocol line (escape hatch for any command)."""
    return _send(line)


@mcp.tool(annotations=DESTRUCTIVE)
def quit() -> str:
    """Ask the emulator to exit and clean up the launched process."""
    try:
        r = _send("quit")
    except OSError:
        r = "(not connected)"
    if _state["proc"] is not None:
        try:
            _state["proc"].wait(timeout=5)
        except Exception:
            _state["proc"].kill()
        _state["proc"] = None
    return r


if __name__ == "__main__":
    mcp.run()
