#!/usr/bin/env python3
"""MCP bridge for bada-hle.

Exposes the emulator's localhost control port (BADA_CONTROL_PORT) as MCP tools so
an agent can launch the HLE, drive touch/gestures, capture frames inline, trace
function arguments, and peek/poke/call guest memory.

Setup:
    pip install "mcp[cli]"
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

mcp = FastMCP(
    "bada-hle",
    # Server-level orientation sent on `initialize` -- helps an agent understand
    # the toolset and typical workflow before inspecting individual tools.
    instructions=(
        "Drives bada-hle, a high-level emulator running a Samsung bada (ARM) app "
        "(e.g. FruitNinja) in a live OpenGL window. Use it to run the app, "
        "interact with it, observe what's on screen, and inspect/poke the guest.\n\n"
        "Typical workflow:\n"
        "1. launch(package_dir) -- or attach(port) if it's already running.\n"
        "2. screenshot() -- see the current frame (returned inline); take one after "
        "every interaction to confirm the result.\n"
        "3. tap/gesture/touch -- drive input, in WINDOW PIXELS (origin top-left). "
        "The window is the app's device resolution (e.g. 800x480 landscape).\n"
        "4. resolve/peek/poke/call -- inspect guest memory and call functions; "
        "addresses accept an exported symbol name/substring or 0xHEX, with an "
        "optional +/-offset.\n"
        "5. trace_args (one function) / trace_calls (all calls) -- log guest "
        "activity; retrieve the logged lines with trace_log.\n\n"
        "Tool annotations mark read-only vs. destructive (memory writes, guest "
        "calls, teardown). Prefer the typed tools; `command` is a raw escape hatch."
    ),
)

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


# Per-command deadline. The emulator services the control port from its main
# loop, so a wedged guest (modal dialog, blocked render thread, crashed app that
# still holds the listening socket) accepts the connection and then never
# replies. Keep this well under a caller's own idle timeout so a stuck guest
# surfaces as a clear error rather than as an unexplained stall.
_CMD_TIMEOUT = float(os.environ.get("BADA_CMD_TIMEOUT", "20"))


class HleTimeout(RuntimeError):
    """The guest accepted the connection but did not answer in time."""


def _send(line: str, timeout: float = None) -> str:
    """Send one command line to the control port and return the reply line.

    Bounded by an OVERALL deadline, not just a per-recv one: a guest that
    dribbles bytes without ever sending a newline would otherwise loop forever,
    because each individual recv() keeps succeeding.
    """
    budget = _CMD_TIMEOUT if timeout is None else timeout
    deadline = time.monotonic() + budget
    try:
        with socket.create_connection((_state["host"], _state["port"]), timeout=budget) as s:
            s.sendall((line + "\n").encode())
            buf = b""
            while b"\n" not in buf:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise HleTimeout(
                        "no reply to {!r} within {:g}s ({} bytes read). The guest is "
                        "likely wedged -- check the emulator window, or quit() and "
                        "relaunch. Raise BADA_CMD_TIMEOUT for genuinely slow "
                        "commands.".format(line, budget, len(buf))
                    )
                s.settimeout(remaining)
                chunk = s.recv(8192)
                if not chunk:
                    break
                buf += chunk
            return buf.split(b"\n", 1)[0].decode("utf-8", "replace")
    except socket.timeout:
        raise HleTimeout(
            "no reply to {!r} within {:g}s. The guest is likely wedged -- check the "
            "emulator window, or quit() and relaunch.".format(line, budget)
        )
    except ConnectionRefusedError:
        raise HleTimeout(
            "nothing is listening on {}:{}. launch() the emulator first, or "
            "attach(port) if it is running on another port.".format(
                _state["host"], _state["port"]
            )
        )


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
    # The emulator encodes PNG natively (SDL2_image), so ask for it directly --
    # no BMP->PNG conversion / Pillow dependency needed.
    png = os.path.join(tempfile.gettempdir(), "bada_shot.png")
    # The path is FIXED, so a failed capture would silently return the PREVIOUS
    # run's frame -- a stale image that looks like a real answer. Remove it
    # first and require the emulator to have written a new one.
    try:
        os.remove(png)
    except OSError:
        pass
    reply = _send(f"screenshot {png}")
    if not os.path.exists(png) or os.path.getsize(png) == 0:
        raise RuntimeError(
            "screenshot produced no file at {} (control port replied {!r}). "
            "Not returning a stale frame.".format(png, reply)
        )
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
def trace_calls(enable: bool, filter: str = "") -> str:
    """Toggle a live trace of every dispatched guest call (the global form of
    trace_args). When enabled, each call whose name contains `filter` (empty =
    all) is logged as '[trace] <name>'. Call again with enable=False to
    unregister; the reply reports how many calls were logged. Retrieve the logged
    lines with trace_log() (this reply itself carries none)."""
    if not enable:
        return _send("trace off")
    return _send("trace on" + (f" {filter}" if filter else ""))


@mcp.tool(annotations=RW)
def trace_log() -> str:
    """Return the trace output ('[trace]'/'[args]' lines from trace_calls /
    trace_args) buffered in the emulator, and clear it -- so repeated calls poll
    incrementally, each returning only what's new since the last call. Returns the
    lines as text (empty if nothing was buffered)."""
    path = os.path.join(tempfile.gettempdir(), "bada_tracelog.txt")
    reply = _send(f"tracelog {path}")
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            body = f.read()
    except OSError:
        return reply  # couldn't read the dump file -> surface the raw reply
    return body if body.strip() else f"(no new trace output; {reply})"


@mcp.tool(annotations=RO)
def resolve(symbol: str) -> str:
    """Resolve a symbol to its guest address (hex). The inverse of `peek`: peek
    reads the value at an address, this returns the address of `symbol` so you
    can feed it to peek/poke/call/trace_args. `symbol` is an exported name or
    substring (e.g. 'GlesForm12OnTouchMoved'), or 0xHEX/decimal, with an optional
    +off/-off suffix (e.g. 'OnTouchMoved+0x4', '0x80001000+24')."""
    return _send(f"addr {symbol}")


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
