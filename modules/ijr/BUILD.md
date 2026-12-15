# Building the Ijr++ module for Godot

## Prerequisites

- **Godot source checkout** (the `godot/` directory), 4.9-dev. This module is
  built as part of the engine, not as a GDExtension.
- **Parent Ijr++ checkout** with its `src/` tree (lexer, parser, sema,
  interpreter). The module compiles those sources directly.
- **SCons**, **Python 3** and a C++17 compiler (the usual Godot build
  requirements), plus the platform dependencies of a Godot editor build.

Tested with Godot `f2547cfeea` (4.9.dev) and Ijr++ `0.9.0` (the first cooperative driver landed in `b8962bc`, the
multi-run `CoopRun` API in `cc3fea0`, the debugger surface in `830cf0b`): an interpreter with host awaitable hooks and
several interleaved cooperative runs.

## Checkout layout

The SCsub locates the Ijr++ sources relative to the Godot checkout root with
`ijr_src = "#../src"`, so the two repositories must be siblings:

```
<IjrPP>/                       parent Ijr++ checkout
├── src/                       front end + interpreter compiled by the module
│   ├── lexer/lexer.cpp
│   ├── parser/ast.cpp
│   ├── parser/parser.cpp
│   ├── sema/sema.cpp
│   └── interp/interp.cpp
└── godot/                     Godot source checkout
    └── modules/ijr/           this module
```

If the Godot checkout is not at `<IjrPP>/godot`, either move it there or change
`ijr_src` in `modules/ijr/SCsub` to the Ijr++ source root.

## Enabling the module

Nothing to enable: SCons scans `modules/` and builds every directory that has
a `config.py` (`can_build()` returns `True` here). Putting the directory at
`godot/modules/ijr` is enough; there is no build option or `custom.py` entry.

## Build

```sh
cd godot
scons platform=linuxbsd target=editor -j12
```

The editor binary is `bin/godot.linuxbsd.editor.x86_64`. A clean build takes
~45 minutes on 12 cores; an incremental build after a module change ~1 minute.

Apply the core patch in [CORE_CHANGES.md](CORE_CHANGES.md) first if you want
indexed `array[T]` property access (Tween/animation). It is the only change
outside `modules/ijr/`.

## Test project

All tests run headless from the Godot checkout:

```sh
cd godot
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project
```

The main scene (`main.tscn`) attaches free-function and class-based scripts,
prints from `_ready`/`_process`, calls engine methods and properties, uses
signals, `_get`/`_set`, export hints, hot reload, `await` and quits after two
frames.

### Individual scenes

| scene | command (after `--headless --path modules/ijr/test_project`) | checks |
| --- | --- | --- |
| `await_test.tscn` | `res://await_test.tscn` | `await await_signal(...)` resumes with the signal value and keeps member state; `await_signal_cb` callback runs in a later frame |
| `property_test.tscn` | `res://property_test.tscn` | indexed `Object.get_indexed/set_indexed` on `array[int]`/`array[Vector2]`, and a `Tween` animating `items:2` |
| `reload_test.tscn` | `res://reload_test.tscn` | hot reload: method body change, field added/removed, state kept, a parse error that keeps the last good program, then a fix |
| `async_test.tscn` | `res://async_test.tscn` | async calling convention: `call_async(method, callback, args...)` (and engine-side `node.call_async`) delivers an awaiting method's int/Vector2 return value to a callback in a later frame (`async: PASS both results received`) |
| `future_test.tscn` | `res://future_test.tscn` | future handle: `call_future` returns a pollable/awaitable result; `future_done`/`future_result` poll it, `await await_future` suspends on it, and an already-done future returns immediately (`future: PASS polled=21 awaited=60`) |
| `variant_test.tscn` | `res://variant_test.tscn` | broader Variant coverage: Dictionary/Callable/RID handles, packed string/int/float/vector/color/vector4 arrays, recursive arrays carrying opaque values (with comma-safe string elements), int/StringName/Vec2 Dictionary keys, comma-safe key/value lists, structured `dict_set` values, multiline strings, and untyped (`Dyn`) arguments keeping their runtime type (`variant: PASS all 59 checks`) |
| `bench_test.tscn` | `res://bench_test.tscn` | call-overhead benchmark: 20000 property reads through the per-call stream vs `engine_get_many` batches (`bench individual` / `bench batched` milliseconds) |
| `bench_calls_test.tscn` | `res://bench_calls_test.tscn` | script-heavy benchmark: 5000 signal emissions into an Ijr callback and 5000 re-entrant Ijr method calls with string arguments (`bench signal` / `bench reentrant call` milliseconds) |
| `cross_frame.tscn` | `res://cross_frame.tscn` | cross-frame `await <signal>`: `_ready` suspends, the main loop continues, the node's own `_process` emits the awaited signal in a later frame (a nested cooperative run), and the per-frame pump resumes it (`cross: PASS resumed with 2`). |
| `debug_test.tscn` | `-d --breakpoints res://debug_test.ijr:9` with debugger commands on stdin | breakpoint pause, stack (`bt`), locals (`lv`), members (`mv`), in-frame expression (`p base + self.ticks` -> `14`) and stepping (`n`): `9 -> 10 -> 15` |
| `net_server.tscn` + `net_client.tscn` | see below | ENet RPC in both directions, vector/quaternion/object arguments |
| `tool_scene.tscn` | `--editor ... res://tool_scene.tscn --quit-after 120` | `@tool` script runs in the editor (`TOOL: _ready ...`) |
| `error_scene.tscn` | `--editor ... res://error_scene.tscn --quit-after 120` | a broken `@tool` script is reported as `SCRIPT ERROR: Parse Error: ...` |

Networking test (two processes, the client exits itself after 2 s):

```sh
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_server.tscn &
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_client.tscn
# server: take_hit(7), sync_state pos=3,4 rot.w=1 who handle=...
# server: request_state from peer ... who=...
# client: state_reply pos=1.5,2.5 rot.w=0.707107 who=...
# client: done
```

Editor tests (headless editor; the first run after deleting `.godot/` imports
the project, a second run opens the scene):

```sh
bin/godot.linuxbsd.editor.x86_64 --headless --editor --path modules/ijr/test_project res://tool_scene.tscn --quit-after 120
```

Editor language self-test (completion, lookup, outline, diagnostics; the
headless editor has no completion UI):

```sh
IJR_EDITOR_SELFTEST=1 bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project --quit-after 2
# prints "IJR EDITOR SELFTEST: PASS"
```

## What the parent Ijr++ repo must provide at build time

- The source files listed above under `src/`, plus their headers; `CPPPATH` is
  the parent `src/` root, so the module includes them as
  `"lexer/lexer.hpp"`, `"parser/parser.hpp"`, `"interp/interp.hpp"`, ...
- An interpreter with the host awaitable hooks (`create_host_awaitable`,
  `release_host_awaitable`, `add_host_source`, `HostAwaitable`, `HostValue`,
  `HostSourceFn`) and the multi-run cooperative driver (`CoopRun`,
  `runCooperative`, `bindAwaitable`, `step`, `resume`, `AwaitStep`,
  `exitCode`, `errorMessage`, `close`) for `await`, plus the debugger surface
  (`setSourceName`, `callStack`, `frameLocals`, `evalInFrame`, `setPauseHook`,
  `clearPauseHook`) for the debugger hooks.
- **Exceptions enabled** for these sources: the SCsub removes
  `-fno-exceptions` (Godot builds with it by default) because Ijr++ reports
  errors with C++ exceptions. They are caught inside `IjrScript::reload()` and
  never cross the module boundary.
- No prebuilt Ijr++ library: the module compiles the sources itself, so a
  parent-repo update just needs a re-run of `scons`.

## Current status

Checked against Ijr++ `830cf0b` and Godot `f2547cfeea` (see [STATUS.md](STATUS.md)):

- Passing: the main test project, `await_test`, `property_test`,
  `reload_test`, `async_test`, `cross_frame` (cross-frame await resumes from a
  later frame, emitted by the awaiting node's own `_process`), `debug_test`
  (headless local debugger: breakpoint, stack, locals, members, eval and
  stepping), the ENet pair, the editor `@tool` / error-reporting scenes, and
  the editor language self-test (`IJR_EDITOR_SELFTEST=1`).
- Cooperative await uses one `CoopRun` per script call (several can be live and
  interleaved), with a per-run `__ijr_await` binding via
  `CoopRun::bindAwaitable`. Nested script calls work; a blocking `run()` is only
  used when no cooperative run is live.
- Async calling convention: `call_async(method, callback, args...)` (Ijr) and
  `node.call_async(method, callback, args...)` (engine code, `callback` a
  Callable or Ijr function name) start a possibly-awaiting method and deliver
  its return value to the callback when the run completes. `call_future(...)`
  starts the same run but returns a handle that scripts poll
  (`future_done`/`future_result`) or suspend on (`await await_future`). A plain
  synchronous call that suspends still returns null to its caller.
- Debugger: the parent's `Interpreter` debugger surface (`setSourceName`,
  `callStack`, `frameLocals`, `evalInFrame`, `setPauseHook`/`clearPauseHook`) is
  wired into the `ScriptLanguage` hooks. Locals, members, in-frame expression
  evaluation, breakpoints and step/next/out work; `debug_test.tscn` exercises
  them through the headless local debugger.
- Hot reload: a successful reload swaps the program and keeps field state; a
  field added later gets its type's zero value (the initializer is not
  re-run); a failed reload reports the error and preserves the last good
  program, methods and properties.
- Editor language: completion (keywords, builtins, prelude helpers, script
  symbols), call hints, symbol lookup (go-to-definition for classes, members,
  functions, locals and parameters), function outline and diagnostics.

## Packaging notes

- The module tree is `modules/ijr/`; see [CORE_CHANGES.md](CORE_CHANGES.md) for
  the single engine-side patch and [STATUS.md](STATUS.md) for the per-feature
  completion matrix.
- Module-local build outputs (`__pycache__/`, `test_project/.godot/`) are
  ignored by `modules/ijr/.gitignore`.
