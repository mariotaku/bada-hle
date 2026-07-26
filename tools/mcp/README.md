# bada-hle MCP bridge

Exposes the emulator's localhost control port as MCP tools so an agent can drive
the HLE: launch it, slash/tap, capture frames **inline**, trace function
arguments, and peek/poke/call guest memory.

## How it fits together

```
agent ──MCP(stdio)──▶ bada_hle_mcp.py ──TCP 127.0.0.1:PORT──▶ bada-hle
                       (launches/attaches)   (line protocol)    (--BADA_CONTROL_PORT)
```

`bada-hle` itself only speaks a tiny newline line-protocol on the control port
(the same commands it reads on stdin). The Python bridge wraps that as typed MCP
tools and returns the PNG screenshots (encoded natively by the emulator) inline.

## Setup

```
pip install "mcp[cli]"
```

Add to `.mcp.json` (already done in this repo):

```json
"bada-hle": {
  "type": "stdio",
  "command": "python",
  "args": ["<repo>/tools/mcp/bada_hle_mcp.py"]
}
```

The bridge finds the emulator at `../../build/bada-hle.exe` relative to the
script; override with the `BADA_HLE_EXE` env var.

## Tools

| Tool | Purpose |
|---|---|
| `launch(package_dir, app_id="", control_port=0)` | start bada-hle with the control server |
| `attach(port)` | attach to an already-running instance |
| `screenshot()` | capture the current frame → inline PNG |
| `tap(x, y)` / `gesture([x0,y0,...])` / `touch(kind,x,y)` | input (window pixels) |
| `trace_args(func, types, count=1)` | print a function's args on its next calls |
| `trace_calls(enable, filter="")` | live-log every dispatched guest call (off to unregister) |
| `trace_log()` | drain the buffered `[trace]`/`[args]` lines (poll incrementally) |
| `resolve(symbol)` | resolve a symbol to its guest address (hex) — inverse of `peek` |
| `peek(addr, len)` / `poke(addr, hex)` | read/write guest memory (`addr` = 0xHEX, decimal, or symbol) |
| `call(func, args=[])` | invoke a guest function (int/pointer args), returns r0 |
| `command(line)` | send any raw control-protocol line |
| `quit()` | exit + clean up |

`func` (and `peek`/`poke`'s `addr`) is an exported-symbol substring (e.g.
`OnTouchMoved`), `0xADDR`, or a decimal, each with an optional `+off`/`-off`
suffix (hex or decimal) — e.g. `OnTouchMoved+0x4`, `0x80001000+24`.
`types` for `trace_args`: one char per argument — `i` int, `u` uint, `x`/`p` hex
pointer, `f` float, `s` C-string, `b` bool (integer and float args counted
independently, per the hard-float ABI).

### Safety hints

Each tool carries MCP `ToolAnnotations` (advisory hints a client may use to
auto-approve safe calls or warn on risky ones):

- **read-only**: `screenshot`, `peek`, `trace_args`, `attach`
- **read-write**: `launch`, `tap`, `gesture`, `touch`, `trace_log` (drains the buffer)
- **destructive** (writes memory / runs guest code / tears down): `poke`,
  `call`, `command`, `quit`

## Without MCP

The control port is just TCP lines, so anything can drive it:

```
BADA_CONTROL_PORT=4500 bada-hle <package> &
printf 'screenshot out.bmp\npeek 0x80001000 16\nquit\n' | nc 127.0.0.1 4500
```

Bound to `127.0.0.1` only — it can read/write guest memory and call guest code,
so never expose it off-host.
