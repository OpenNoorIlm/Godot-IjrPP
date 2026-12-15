# Ijr++ script module for Godot

Runs [Ijr++](../../../README.md) code as a Godot script language.
See [STATUS.md](STATUS.md) for the per-feature completion matrix and what is
blocked on the parent repo.

- `.ijr` files load as `IjrScript` resources (lexer + parser + semantic check
  from the Ijr++ checkout at `../../src`); the parsed AST is kept.
- Attached scripts execute through the upstream tree-walking interpreter
  (`src/interp/interp.cpp`), one `IjrScriptInstance` per object.
- `_ready()`, `_process(delta)`, `_physics_process(delta)`, `_enter_tree()`,
  `_exit_tree()`, `_notification(what)`, `_init()` and every other engine
  virtual that calls into the script are dispatched to Ijr functions of the
  same name.

## Directives

Comment lines at the top of the file configure the script (the Ijr lexer
drops comments, the module scans them):

```ijr
` @extends Node                 base class (default Object)
` @tool                         also run in the editor (like GDScript @tool)
` @export_range(0, 200, 5) speed inspector range hint for a field
` @export_enum("Idle", "Run") state
` @export_multiline note
` @export_flags("A", "B") mask
` @export_file("*.cfg") save_file
` @export_dir data_dir
` @export_color_no_alpha tint
` @export_node_path("Node", "Node2D") target_path
` @export_placeholder("type here") title
` @export_exp_easing curve
` @rpc("any_peer", "call_local", "reliable") take_damage
```

Hints can also be derived automatically:

- `array[T]` members get the typed-array hint for `T` (`2/1:0,50` for an
  `array[int]` with a range directive),
- an `int` member `mode` picks up an enum from the class constants
  `MODE_IDLE`, `MODE_RUN`, ... (declaration order).

## Script classes

Every class of the file is a script class. Each class's methods are engine
entry points, its fields are script properties and its `signal` fields are
Godot signals. One instance of every class is kept alive per attached object,
so **fields persist between calls** and between hot reloads. The class named
like the file (or the first class with engine entry points, or the first
class) is the primary one reported by `get_global_name()`:

```ijr
` @extends Node
` @export_range(0, 100, 1) speed

class Player:
    Public int ticks = 0
    Public int speed = 10
    signal ticked: int

    Public func _init(child: self) -> nothing:
        printl("_init")

    Public func _ready(child: self) -> nothing:
        self.connect("ticked", "on_ticked")

    Public func _process(child: self, float(delta)) -> nothing:
        self.ticks = self.ticks + 1
        emit ticked(self.ticks)

    Public func on_ticked(child: self, int(value)) -> nothing:
        printl("ticked " + str(value))
```

- `self` is the script object. It also inherits the `__IjrEngine` proxy, so
  `self.get_name()`, `self.get_prop("name")`, `self.set_prop(...)`,
  `self.call_method("get_tree")`, `self.emit_signal(name)`,
  `self.connect(signal, callback)` work.
- Members are script properties: `int`, `float`, `bool`, `str`, `array[T]`
  (as `ARRAY`, elements converted through `T`) and Godot classes (`OBJECT`
  with the class name; values are instance-id handles). They show up in the
  inspector (with the hints above), can be set from `.tscn` files and are
  readable/writable from Godot (`set`/`get`). Other field types stay Ijr-only.
- `_get(name)` / `_set(name, value)` are called for properties the script does
  not declare (Godot's property fallbacks).
- `_get_property_list()` returns extra properties as an `array[str]` of
  `"name:type[:hint[:hint_string]]"` specs, merged with the static member list.
- Every class gets its own persistent object, reachable with
  `__ijr_self_<Class>()`; `__ijr_self()` is the primary class.
- `x := self` keeps referring to the same script object (the holder accessor
  returns a pointer, and pointer values are not copied). Other Ijr objects
  still have value semantics: use `Player* p = object` to alias one.
- `signal` fields are real Godot signals; `emit sig(args)` is supported
  (rewritten to the host helper), as are `self.connect(...)` and
  `engine_connect(...)`.
- `InMySelf` constructors run when the script object is created; `_init` runs
  when the instance is created.
- `get_global_name()` returns the class name, so the editor registers it as a
  global class (`class_name` equivalent).

Free-function scripts keep working without a class (`func _ready() -> nothing:`
at the top level), but then there is no `self` and no persistent member storage.

`.ijr` files are `IjrScript` resources: `ResourceFormatLoaderIjr` loads them and
`ResourceFormatSaverIjr` saves them, so the editor's create-script dialog and
"save as" work and a new script can be created, opened and validated through the
normal editor path.

` @tool` follows the same rule as GDScript: in the editor only tool scripts get
a live instance (`IjrScript::can_instantiate()` is
`valid && (tool || scripting_enabled)`); other scripts get a placeholder, so
their code does not run while editing.

## Properties and animation

Members are real script properties, and indexed property paths work on them
(`Object::get_indexed`/`set_indexed`, what `Tween` and `AnimationMixer` use):

- `array[T]` elements are addressable as `"member:index"` - `get_indexed`
  returns the element converted through `T`, `set_indexed` writes it back
  through the script's setter. `Tween.tween_property(node, "items:1", ...)`
  animates one element.
- Godot class members (`OBJECT`) and vector-like members resolve the same way.
- This needs a small engine change: `Variant::get_named`/`set_named` fall back
  to the Variant's indexed accessors for numeric names on `Array`
  (`core/variant/variant_setget.cpp`), since stock Godot has no named access on
  arrays.

```ijr
tween := engine_call("create_tween")
engine_call_on4(tween, "tween_property", owner_id(), "items:2", vint(99), "0.2")
```

## Engine bindings

Injected into every script:

| function | effect |
| --- | --- |
| `owner_id() -> str` | instance id of the object the script is attached to |
| `engine_name() -> str` | `get_name()` of the owner |
| `engine_get(name) -> str` | read a property of the owner |
| `engine_set(name, value)` | write a property (converted to its declared type) |
| `engine_call(name) -> str` | call an owner method |
| `engine_call1/2(name, a[, b])` | same with arguments |
| `engine_call_on(target, name)` / `engine_call_on1..4(...)` | call a method on another object (instance-id handle) |
| `engine_emit(name)` / `engine_emit1(name, value)` | emit a signal of the owner |
| `engine_connect(signal, callback)` | connect an owner signal to a script method |
| `engine_print(text)` | print through Godot |
| `reload_script()` | hot reload this script (dev helper) |
| `reload_script_on(target)` | hot reload another object's script (dev helper) |
| `set_script_source(target, text)` | replace a script's source before reloading it (dev helper) |
| `debug_stack() -> str` | current Ijr call stack (function, file:line) |
| `debug_members() -> str` | frame locals and script class members of the current frame |
| `rpc(name, args...)` / `rpc_id(peer, name, args...)` | multiplayer RPC (see `@rpc`) |
| `await_signal(target, signal)` | one-shot signal wait; returns the awaitable to `await` (see `await`) |
| `await_signal_cb(target, signal, callback)` | one-shot wait that calls an Ijr function when the signal fires |
| `emit_later(target, signal, delay_ms, value)` | test helper: emit a signal after a delay |
| `vint/vfloat/vbool/vstr/vstrname/vnull(value)` | typed value for an engine method's `Variant` parameter |
| `dict_new()` / `dict_get(d, key)` / `dict_set(d, key, value)` | Dictionary handle operations (`dict_has`, `dict_get_or`, `dict_keys`, `dict_values`, `dict_size`, `dict_erase`, `dict_clear`) |
| `make_callable(target, method)` / `call_callable(c, args...)` | Callable handle: build one from an object + method and invoke it |
| `__ijr_parse_str_array/int/float(text)` | convert packed-array text to an Ijr array |
| `call_async(method, callback, args...)` | run a method asynchronously; the callback gets its return value when it completes |
| `call_future(method, args...)` | run a method asynchronously; returns a handle to poll (`future_done`/`future_result`) or `await` (`await_future`) |
| `vec2(text)` / `vec3(text)` / `vec4(text)` / `color(text)` | parse engine text into a vector object |
| `engine_vec2(name)` / `engine_vec3(name)` / `engine_vec4(name)` / `engine_color(name)` | typed engine reads |

`print`/`printl` go to Godot's output. `int`, `float`, `bool`, `str` and `null`
cross the boundary directly; Godot objects cross as string instance-id
handles. Text travels length-tagged over the stream protocol (literal for
single-line, byte-coded for multiline), so multiline strings survive in both
directions.

## Vector-like values

The interpreter has no Vector2/Vector3/Color/... value kind, so the module's
prelude defines the classes `Vec2(x, y)`, `Vec3(x, y, z)`, `Vec4(x, y, z, w)`,
`Color(r, g, b, a)`,
`Rect2(x, y, w, h)`, `Transform2D(x_axis, y_axis, origin)`,
`Transform3D(x_axis, y_axis, z_axis, origin)`, `AABB(position, size)`,
`Quaternion(x, y, z, w)`, `Basis(x_axis, y_axis, z_axis)`, `Plane(normal, d)`
and `Projection(xx, xy, ... ww)`.
They are used everywhere a Godot built-in value crosses the boundary:

- script arguments (`_process`-style calls, RPC arguments, method calls) are
  rebuilt as objects, so `v.x` works,
- vector-typed members are real Godot properties (`Vector2`, `Vector3`,
  `Color`) whose Ijr value is the object, defaulting to a zero object,
- engine results arrive as text and convert with `vec2()`/`vec3()`/`color()`/
  `rect2()`/`transform2d()`/`transform3d()`/`aabb()` (or the typed
  `engine_vec2()`/... readers).

The names `Vec2`, `Vec3`, `Vec4`, `Color`, `Rect2`, `Transform2D`, `Transform3D`,
`AABB`, `Quaternion`, `Basis`, `Plane` and `Projection` are reserved by the
module.

## Dictionary, Callable, RID and packed arrays

`Dictionary`, `Callable` and `RID` are opaque Godot values. The bridge keeps
the real value and hands the script a handle, so mutations are visible on the
Godot side:

- `Dict(handle)` with `dict_new()`, `dict_get`/`dict_get_int`/`dict_get_float`,
  `dict_set`, `dict_has`, `dict_keys`, `dict_values`, `dict_size`,
  `dict_erase` and `dict_clear`. Keys are converted from their typed text form,
  so `dict_get(d, vint(3))` addresses an int key; the `dict_*_int_key` helpers
  wrap that. `dict_keys()` leaves string keys plain and tags other key types
  (`::int::3`), so a key from `dict_keys()` can be passed straight back.
- `Callable(handle)` with `make_callable(target, method)`, `callable_valid` and
  `call_callable(callable, args...)`.
- `Rid(handle)` for RID arguments and results (e.g. `get_rid()`).
- `StrName(name)` is the tagged form of a `StringName` (`strname(text)` /
  `vstrname(name)`); Ijr has no StringName value kind, so an untyped parameter
  still receives the plain name.

`__ijr_dict(text)`, `__ijr_callable(text)` and `__ijr_rid(text)` rebuild a
handle from its text form (also done automatically for declared
`Dictionary`/`Callable`/`RID` arguments).

Packed arrays cross as Ijr arrays: `PackedStringArray` as `array[str]`,
`PackedInt32Array`/`PackedInt64Array`/`PackedByteArray` as `array[int]`,
`PackedFloat32Array`/`PackedFloat64Array` as `array[float]`,
`PackedVector2Array` as `array[Vec2]`, `PackedVector3Array` as `array[Vec3]`,
`PackedVector4Array` as `array[Vec4]` and `PackedColorArray` as
`array[Color]`. The `__ijr_parse_*_array` helpers convert the text form.

An Array that contains `Dictionary`/`Callable`/`RID` values is prefixed with
`::array::` and its elements are converted individually:
`::array::[Dict(handle=3), ...]`. The marker is recursive (nested arrays keep
their own marker as needed), and string elements are quoted so commas or
brackets inside them stay in one element. Plain arrays keep their historical
`[a, b]` text. `__ijr_parse_array` accepts the marker, and a marked array passed
to an untyped engine parameter becomes a real Godot Array.

An untyped (`Dyn`/`Any`/`Variant`) parameter keeps the runtime type of a
scalar argument: int, float, bool and null arrive as themselves and strings
stay strings (the bridge marks them, and `__ijr_variant` decodes the marker).
Going the other way, structured Ijr object text (`Vec2(...)`, `Dict(handle=...)`,
`::array::[...]`) is inferred back to the Godot type; bare numbers, booleans and
strings are ambiguous and still need `vint`/`vfloat`/`vbool`/`vstr`/`vnull`.

## Execution model

The interpreter is driven through generated dispatch entry points:

- One entry point is parsed per (function, argument count) and cached, so
  repeated calls (e.g. `_process` every frame) do not re-parse anything.
- Argument values are fed through the input stream rather than embedded in
  the generated code, which is what makes the cache possible.
- The interpreter's static-field storage keeps the script object alive
  between runs; that is how members persist without the upstream API
  providing persistent globals.
- On reload, live instances switch to the new program while keeping their
  script object.

### Call overhead

Every engine call is a text round trip through the stream protocol. Two
cheap wins matter in practice: single-argument helpers use `__ijr_host1()`
(no temporary array and `__ijr_fields` loop), and host answers *and arguments*
are tagged `=` when they are a single line, so the prelude returns them without
the per-byte decode loop. Measured on `bench_test.tscn` (20000 property reads)
this takes the individual-read path from roughly 1360 ms to roughly 200 ms. On
`bench_calls_test.tscn`, a same-session A/B shows 5000 signal emissions dropping
from roughly 565 ms to 390 ms and 5000 re-entrant calls with string arguments
from roughly 1390 ms to 1160 ms (~1.45x and ~1.2x; absolute times vary with CPU
frequency scaling). `engine_get_many()` batches several reads into one host
call; it helps when each read is expensive but does not beat the lean
single-call path for cheap properties. Re-entrant calls are dominated by the
parent interpreter re-indexing the program for every nested run, which the
module cannot avoid without a parent API change (see below).

## Building and testing

```sh
# from the Godot checkout
scons platform=linuxbsd target=editor -j$(nproc)

# main test project (scripts, properties, signals, hot reload, await, RPC local)
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project

# individual scenes
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://await_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://property_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://reload_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://cross_frame.tscn   # cross-frame await
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://bench_test.tscn   # call overhead
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_server.tscn &
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_client.tscn

# editor integration (@tool execution, script error reporting)
bin/godot.linuxbsd.editor.x86_64 --headless --editor --path modules/ijr/test_project res://tool_scene.tscn --quit-after 120
bin/godot.linuxbsd.editor.x86_64 --headless --editor --path modules/ijr/test_project res://error_scene.tscn --quit-after 120

# editor language self-test (completion, lookup, outline, diagnostics)
IJR_EDITOR_SELFTEST=1 bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project --quit-after 2
```

The test project attaches free-function and class-based scripts to nodes,
prints from `_ready`/`_process`, calls engine methods and properties, uses
signals, `_get`/`_set`, export hints, hot reload, `await`, indexed array
properties/Tween, RPC over ENet and `@tool` editor execution.

## Hot reload

`IjrScript::reload()` swaps in a freshly parsed program while live instances
keep their script object, so fields persist. The editor re-parses on file
changes, and scripts can trigger it with `reload_script()` (this file) or
`reload_script_on(target)` (another object, a dev helper).

`reload_test.tscn` covers, across frames:

- a changed method body - takes effect on the next call,
- an added field - appears with its type's zero value (the declared initializer
  is not re-run on the existing object),
- existing state - kept (`counter` stays 5, `note` keeps its old value),
- a parse error - reported through the script error handler, the last good
  program keeps running and the property/method list is preserved (a failed
  reload no longer wipes it),
- a fix - reloads again, and a removed field disappears from the property list.

## Editor language features

`IjrEditorLanguage` (`ijr_editor_language.cpp`) implements the
`EditorLanguage` API for Ijr scripts:

- **Completion** (`complete_code`): keywords, interpreter builtins, the
  module prelude helpers (`engine_call`, `vec2`, `await_signal`, ...), and the
  classes, functions, fields and signals declared in the current buffer;
  after `.` it offers the script's members and methods. A call hint shows the
  signature of the enclosing call.
- **Lookup** (`lookup_code`): resolves the symbol under the cursor to a script
  class, method, property or signal (with the declaration line), or to a
  prelude/builtin helper (`@Ijr`), for Ctrl+click and docs.
- **Outline** (`validate`): the function list, plus parse/semantic errors with
  their line; `find_function` locates a function for the connections dialog.
- `IjrLanguage::get_public_functions/constants/annotations` feed the global
  scope docs: the builtins and prelude helpers, core constants, and the
  documented annotations (`@Risk`, `@inline`, ...).

The headless editor cannot drive the completion UI, so
`ijr_editor_language_selftest()` (enabled with `IJR_EDITOR_SELFTEST=1`) checks
completion, the call hint, lookup, the outline and diagnostics and prints
`IJR EDITOR SELFTEST: PASS`.

## RPC

` @rpc("any_peer", "call_local", "reliable") method` fills
`Script::get_rpc_config()` with the same dictionary GDScript produces
(`rpc_mode`, `call_local`, `transfer_mode`, `channel`; a trailing number sets
the channel, unknown method names get a warning), consumed by the multiplayer
layer. `rpc("method", args...)` and `rpc_id(peer, "method", args...)` are
available from Ijr; arguments are converted to the method's declared types.
In a single-player run (`call_local`) the RPC executes locally.

The generic `engine_new(class)`, `engine_set_on/get_on(target, ...)`,
`engine_call_on1..4(...)` and `engine_connect_on(target, signal, callback)`
bindings make the multiplayer API reachable, and `test_project/net_server.tscn`
+ `net_client.tscn` are an end-to-end ENet test covering both directions:

- caller -> callee: `take_hit(int)`, `sync_state(Vector2, Node, Quaternion)`
  (vector and object arguments converted to the declared types),
- callee -> caller (the return direction): `request_state(peer, who)` makes the
  server compute the values a method would return and send them back as a
  reply RPC, `state_reply(Vector2, Quaternion, Node)`; the client decodes the
  vector, quaternion and object handle.

Expected output:

```
# server: server take_hit(7), total=7
# server: server sync_state pos=3.000000,4.000000 rot.w=1.000000 who handle=...
# server: server request_state from peer ... who=...
# client: client connected, id=...
# client: client state_reply pos=1.500000,2.500000 rot.w=0.707107 who=...
# client: client done
```

Godot RPCs have no native return value, so a reply is a second RPC to the
caller's peer id - the pattern the test uses.

An RPC to a method that is missing or not marked `@rpc` is reported as
`Unable to get the RPC configuration for the function "..."` and dropped; the
script keeps running (the ENet client exercises this with
`rpc_id(1, "definitely_missing")`).

## Debugging

`IjrLanguage` reports a flat debugger stack, innermost first: the frames of the
active interpreter run (`Interpreter::callStack()`, without the bridge's
generated `main()`) followed by the outer bridge dispatch frames. Function
names, source paths and line numbers come from that stack, so they are the
lines actually executing (not the function declaration line).

- `debug_get_stack_level_locals` maps the level to its interpreter frame and
  returns `Interpreter::frameLocals()` (name, type, rendered value).
- `debug_get_stack_level_members` lists those locals (including `self`) plus
  the script class fields of the frame's object, without repeating a name.
- `debug_parse_stack_level_expression` evaluates debugger input with
  `Interpreter::evalInFrame(level, expression)`; the result text is returned,
  or `error: ...` when it does not parse or fails.
- `get_member_line()` resolves method and field lines from the source text, and
  `debug_get_stack_level_instance()` / `debug_get_current_stack_info()` return
  the frame's script instance and stack for the editor's stack trace panel.

Breakpoints and stepping use the interpreter's per-line pause hook (installed
on every bridge interpreter). It mirrors GDScript's line opcode: it checks
`ScriptDebugger::is_breakpoint(line, source)`, honours the debugger's
`lines_left` and `depth` for step/next/out, calls `ScriptDebugger::debug()` to
hand control to the local or remote debugger, then `EngineDebugger::line_poll()`.
The module's injected prelude functions and the generated dispatch entry are
excluded from breakpoint matching because their line numbers come from their
own sources. Breakpoints are set by the debugger (editor UI, remote protocol or
`-b/--breakpoints file:line`), so the language needs no breakpoint virtuals.
This Godot version's `ScriptDebugger` stores only line/source pairs, so
conditional breakpoints are not available. Members (`mv`) work for any frame
selected with `frame N`, not only the innermost one.

The debug path is exercised headless with the local debugger:

```sh
printf 'bt\nlv\np base + self.ticks\nmv\nc\n' | \
  bin/godot.linuxbsd.editor.x86_64 --headless -d \
  --breakpoints res://debug_test.ijr:9 --path modules/ijr/test_project res://debug_test.tscn
# Debugger Break ...
# *Frame 0 - res://debug_test.ijr:9 in function 'compute'
#  Frame 1 - res://debug_test.ijr:14 in function '_ready'
# base: 12
# self: DebugPlayer(speed=12, ticks=2)
# 14
# base: 12
# self: DebugPlayer(speed=12, ticks=2)
# speed: 12
# ticks: 2
# DEBUG TEST: doubled=14
```

Limitations: `frameLocals` reports the declarations of the frame's own
environment (eval-in-frame still resolves names through the parent scopes);
the prelude is not breakpointable; the breakpoint source string must match the
script's resource path.

Editor error reporting: the `ScriptLanguage` API has no function to push
messages into the editor's error list. Errors reach it through
`_err_print_error` (the editor's `EditorLog` error handler and the remote
debugger's `error` message). The module reports parse errors from
`IjrScript::reload` with `ERR_HANDLER_SCRIPT` and runtime errors with
`ERR_PRINT`, so both show up in the editor's error log (the `error_scene.tscn`
test opens an intentionally broken `@tool` script and produces
`SCRIPT ERROR: Parse Error: ... at: IjrScript::reload (res://broken_tool.ijr:7)`).

## `await`

The Ijr++ interpreter implements `await` with stackful fibers and a
cooperative (host-driven) driver. The current API (the multi-run version) is
`Interpreter::runCooperative(prog)` -> `CoopRun`: several runs may be live at
once, each with its own fiber, Ijr globals and awaitable bindings.
`CoopRun::bindAwaitable(name)` binds an awaitable to that run's global,
`step()` polls one host-source turn and resumes if the awaitable is ready,
`resume()` resumes without polling, and `status()`/`exitCode()`/`errorMessage()`
report the result; `close()` releases the run. The host awaitable hooks
(`create_host_awaitable`/`release_host_awaitable`, `add_host_source`) remain for
non-cooperative use. The module uses the CoopRun API.

What works in a Godot script:

- `await ijr::after(ticks, value)` - the interpreter's tick-based timer source.
- `value := await await_signal(target, "sig")` - `await_signal` connects the
  Godot signal once through `IjrSignalAwaitable`, binds a fresh awaitable to
  the current run's `__ijr_await` and returns it; the signal's resume callback
  queues its arguments and the host source completes the awaitable.
  int/float/bool/str arguments come back as the await value.
- `await_signal_cb(target, "sig", "on_sig")` - callback style: returns
  immediately, the Ijr function runs when the signal fires.
- `emit_later(target, "sig", delay_ms, value)` - test helper that makes the
  host source emit a signal after a delay.
- `call_async(method, callback, args...)` - the async calling convention: runs
  `method` (which may await) and calls the Ijr function `callback` with its
  return value when it completes, in a later frame if it suspended. Engine
  code can use `node.call_async(method, callback, args...)`, where `callback`
  is a Callable or an Ijr function name. `async_test.tscn` starts an awaiting
  `int` method and a `Vector2` method, receives both values in later frames and
  prints `async: PASS both results received`.
- `call_future(method, args...)` - the same start, but returns a future handle
  instead of taking a callback. `future_done(f)` / `future_result(f)` poll it,
  and `await await_future(f)` suspends the caller until it completes (returning
  the value immediately if it already has). `future_test.tscn` polls one
  future, awaits another, and checks a synchronously-completed one, printing
  `future: PASS polled=21 awaited=60`.
- **Cross-frame `await`**: the bridge starts a `CoopRun`, returns to the Godot
  main loop when the await is `NotReady`, and a `process_frame` pump polls the
  host source and steps every suspended run until it completes. Nested script
  calls get their own runs, so the awaiting script may itself be re-entered
  (`_process`, property getters, a signal emitted from its own `_process`).
  `cross_frame.tscn` prints `cross: PASS resumed with 2` after its own
  `_process` emits the awaited signal in a later frame.

A function containing `await` runs as a CoopRun when the owner is a `Node`
inside a `SceneTree` (the pump needs `process_frame`). Calls made while a run is
live also become runs (a blocking `run()` would close them); plain
synchronous calls keep the fast blocking path when nothing is live. A value
returned by a call that suspends is lost to its synchronous caller (it gets
null) - use `call_async` when the value matters; void engine callbacks
(`_ready`, `_process`, ...) are the natural direct case.

Binding scope: each script instance has itscope: each script instance has its own `Ijr::Interpreter` and host
source, and each run has its own globals and `__ijr_await` binding (released
with the run), so nested runs no longer share one name.

The Godot half of the wiring: `IjrSignalAwaitable` is a one-shot
`CallableCustom` around a signal whose resume callback completes the
`HostAwaitable`; `IjrPumpCallable` connects the per-frame pump to
`SceneTree::process_frame`.

## Locals and expression evaluation

Locals and in-frame expressions now use the parent debugger surface:
`Interpreter::frameLocals(frame)` fills the locals panel and
`Interpreter::evalInFrame(frame, expr)` answers debugger expressions (see
"Debugging"). The expression may have side effects and resolves names through
the frame's parent scopes; only the frame environment's own declarations are
listed as locals.

## Known limitations

- `await` works (fibers, host awaitables, cross-frame cooperative resume for
  scripts that cannot be re-entered); scripts with engine callbacks keep the
  blocking driver. The debugger has breakpoints, stepping, locals, members and
  in-frame evaluation; it has no watch expressions beyond the debugger's own
  eval, and breakpoints do not apply to the injected prelude.
- Ijr values have value semantics (`x := self` is the exception because the
  script object is reached through a pointer).
- The interpreter has no host-callback hook: engine access goes through the
  stream protocol, which costs a few conversions per call.
- Godot class and pointer members stay Ijr-only (not script properties).
- `Dictionary`, `Callable` and `RID` cross as handles; an Array that contains
  them uses the `::array::` marker and per-element conversion.
- Dictionary keys are converted from typed text (int and StringName keys
  work); values passed to `dict_set` are text unless wrapped with
  `vint`/`vfloat`/`vbool`/`vstr`/`vnull` or a handle. `dict_keys()` and
  `dict_values()` use a length-prefixed encoding, so values containing commas
  or brackets stay intact.
- An untyped engine argument coming from Ijr is inferred for structured object
  text, but bare numbers/booleans/strings stay ambiguous and need
  `vint`/`vfloat`/`vbool`/`vstr`/`vstrname`/`vnull`; the reverse direction
  (engine -> Ijr) keeps the runtime type. Automatic wrapping at the call site
  is not possible: the prelude's `engine_call_*` parameters are `str`, so the
  Ijr value's type is already gone before the target MethodBind is known, and a
  `Variant` parameter has no type to wrap to anyway.
- This Godot version's `EditorLanguage` has no hover-documentation hook;
  go-to-definition (`lookup_code`) covers classes, members, functions, locals
  and parameters.

## Parent-repo asks that remain

Done: the resumable await driver (`runCooperative`/`stepAwait`/`resume`), the
multi-run/scoped-binding API (`CoopRun` handles, `CoopRun::bindAwaitable`,
`release_host_awaitable`), which the bridge now uses, and the debugger surface
(`setSourceName`, `callStack`, `frameLocals`, `evalInFrame`, `setPauseHook`).

1. **Non-blocking compiled await** (stage 1 in `docs/await_design.md`): the
   state-machine/coroutine lowering, if the compiled backend should await
   without blocking too.
2. **Suspended-call return values**: a call that suspends cannot give its
   return value to the synchronous Godot caller. The module provides the
   `call_async(method, callback, args...)` convention (engine code:
   `node.call_async(...)`) and the pollable/awaitable `call_future(...)` handle,
   so callers can opt into either style; a truly synchronous return would still
   need a parent-side async calling convention.
3. **Call into an already-indexed program** (re-entrant call cost): every
   `Interpreter::run()` and `Interpreter::runCooperative()` calls the private
   `InterpImpl::index(prog)`, which rebuilds the function map. Nested
   Ijr -> engine -> Ijr callbacks (signals, `engine_call_on` into the same
   script) therefore re-index on every hop. A parent API such as

   ```cpp
   // Index once, then call functions without re-indexing. The run keeps the
   // index of the run around it; `function` must exist in that program.
   CoopRun Interpreter::callInRun(CoopRun& p_run, const std::string& p_function,
                                  const std::vector<std::string>& p_args = {});
   ```

   (or a public `index(Program&)` plus a call entry point) would let the module
   reuse the outer run's index. Measured cost today: 5000 re-entrant calls with
   string arguments take ~720 ms, dominated by that re-index.
