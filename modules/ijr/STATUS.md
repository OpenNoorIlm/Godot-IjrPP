# Ijr++ module for Godot - status

A per-feature verdict for the module in `godot/modules/ijr/`.

Legend:

- **Complete** - implemented and covered by a headless test.
- **Partial** - works for a documented subset.
- **Blocked on parent** - needs an API the Ijr++ interpreter does not expose.

Environment: Godot `f2547cfeea` (4.9.dev), Ijr++ `0.9.0` (parent `830cf0b` at the
time of writing; the await APIs are from `b8962bc`/`cc3fea0`). The only change
outside `modules/ijr/` is the documented `core/variant/variant_setget.cpp`
patch in [CORE_CHANGES.md](CORE_CHANGES.md).

## Matrix

| Area | Status | Evidence | Notes |
| --- | --- | --- | --- |
| Script loading and validation | **Complete** | `error_scene.tscn`: `SCRIPT ERROR: Parse Error: expected : at line 7 / at: IjrScript::reload (res://broken_tool.ijr:7)` | `.ijr` loads through `ResourceFormatLoaderIjr`; the real Ijr lexer, parser and semantic checker validate it. |
| Script creation and saving | **Complete** | selftest: `create: ResourceSaver saves the template (0)`, `create: saved script loads back`, `create: completion works on the new script`, `create: @tool script registers in editor mode`, `create: non-tool script is a placeholder in editor mode` | `ResourceFormatSaverIjr` writes the source back to `.ijr`; this is the create-script dialog path (`make_template` -> `ResourceSaver::save`). |
| Script execution | **Complete** | main project runs with 0 errors/warnings | Generated dispatch entry per (function, argument count), stream protocol, parent interpreter. |
| Classes, `self`, statics | **Complete** | `player_class.ijr`: `Extra.boost() = 6`, `MODE_IDLE/RUN` enum hint, `self` members | Class fields persist; static fields/constants; `__ijr_self_<Class>()` accessors. |
| Multi-class files | **Complete** | `player_class.ijr` defines `Player` and `Extra`; `Extra.boost() = 6 bonus=5` | Every class gets its own persistent object. |
| Property hints and typed members | **Complete** | `property speed hint: 0,200,5`, `items range hint: 2/1:0,50`, `mode enum hint: IDLE,RUN`, `pos member: x=3 y=4` | `@export_*` directives, `array[T]`, enum-from-constants, object/vector members. Property lists now cross as `::array::` of Dictionary handles and are inspected with `dict_get`. |
| Property getters/setters | **Complete** | `_get extra before set: '0'` / `after set: '7'`, `dynamic_hp value: 8` | `_get`/`_set` fallbacks and `_get_property_list()` extra properties. |
| Indexed array properties (Tween/animation) | **Complete** | `property_test.tscn`: `get items:1 -> 20`, `tween done items=[10, 55, 99] frames=29` | Needs the core `Variant::get_named/set_named` Array fallback; `array[int]` and `array[Vector2]` tested. |
| Signals | **Complete** | `signal ticked(3) received`, `awaited ticked(3) resumed` | Signal fields are real Godot signals; `emit`, `connect`, `await_signal`. |
| RPC - outbound, typed args | **Complete** | ENet pair: `server sync_state pos=3,4 rot.w=1 who handle=...`; missing target: `Unable to get the RPC configuration for the function "definitely_missing"` then the client continues | `@rpc` config dictionary matches GDScript; Vector2/Quaternion/object arguments converted to declared types; a bad RPC target is a clean error, not a crash. |
| RPC - return direction (reply) | **Complete** | ENet pair: `client state_reply pos=1.5,2.5 rot.w=0.707107 who=...` | Godot RPCs have no native return value, so the reply is a second RPC to the caller's peer id. |
| Await - signal within a turn | **Complete** | `await_test.tscn`: `await A: resumed value=7` | `await await_signal(...)`; the host source completes the run-bound awaitable. |
| Await - cross-frame cooperative | **Complete** | `cross_frame.tscn`: `cross: PASS resumed with 2` | `CoopRun` + `process_frame` pump; the awaiting node can be re-entered (its own `_process` emits the signal). |
| Await - async calling convention | **Complete** | `async_test.tscn`: `async: on_value(21) at frame 0`, `on_pos(4.5, 6.5)`, `PASS both results received, total=21` | `call_async(method, callback, args...)` from Ijr; `node.call_async(...)` from engine code (Callable or Ijr callback name). |
| Await - future handle (poll/await) | **Complete** | `future_test.tscn`: `future: quick done=true result=6`, `awaited done -> 6`, `PASS polled=21 awaited=60` | `call_future(method, args...)` returns a handle; `future_done`/`future_result` poll it, `await await_future(f)` suspends until it completes (or returns immediately when done). |
| Await - synchronous return of a suspended call | **Partial** | `call_async` covers the value delivery | A direct call that suspends still returns null to its synchronous caller; a real fix needs a parent-side async calling convention. |
| Hot reload | **Complete** | `reload_test.tscn`: body `v1->v2->v3`, parse error then fix | State persists; changed bodies apply; new fields get zero values; a failed reload keeps the last good program, methods and properties. |
| Editor - `@tool` execution | **Complete** | headless editor: `TOOL: _ready in the editor`, `TOOL: _process tick 1/2` | `can_instantiate()` honours `@tool` like GDScript; non-tool scripts stay placeholders. |
| Editor - error reporting | **Complete** | `error_scene.tscn` parse error above | Parse errors use `ERR_HANDLER_SCRIPT`, runtime errors `ERR_PRINT`; both reach the editor error handler/debugger. |
| Editor - completion and call hints | **Complete** | `IJR_EDITOR_SELFTEST=1`: `member completion offers 'speed'`, `global completion offers 'engine_call'`, `call hint for engine_call_on` | `IjrEditorLanguage::complete_code`; the headless editor has no completion UI, so a self-test drives it. |
| Editor - documentation (global scope) | **Complete** | `get_public_functions` returns the builtins + prelude helpers; annotations `@Risk`, `@inline`, ... | Fed by the shared `ijr_public_functions()` scan so docs cannot drift. |
| Editor - validation and outline | **Complete** | self-test: `validate: valid code, outline has move`, `validate: parse error with a line`, `find_function('move')` | `EditorLanguage::validate`/`find_function` use the same front end. |
| Editor - go-to-definition | **Complete** | self-test: `lookup 'speed' -> Player property with a line`, `lookup local 'local' -> line 4 with type int`, `lookup parameter 'step' -> function line` | `EditorLanguage::lookup_code` resolves classes, members, functions, local variables and parameters with a location. Hover documentation has no hook in this Godot version's API. |
| Debugger - stack and members | **Complete** | `debug_test.tscn`: `*Frame 0 - res://debug_test.ijr:9 in function 'compute' / Frame 1 - res://debug_test.ijr:14 in function '_ready'`; `debug members ... speed: 12 ticks: 2` | Interpreter `callStack()` levels (generated dispatch `main` skipped) plus outer dispatch frames; members are frame locals (incl. `self`) plus the script class fields; `get_member_line`, stack-level instance/current stack info, global constants. |
| Debugger - locals, eval-in-frame, breakpoints/pause | **Complete** | `debug_test.tscn` under `-d --breakpoints res://debug_test.ijr:9`: `lv` -> `base: 12 / self: DebugPlayer(...)`, `p base + self.ticks` -> `14`, `n` steps `9 -> 10 -> 15`; `frame 1` then `mv` -> `self: DebugPlayer(speed=12, ticks=2)` | `Interpreter::frameLocals`/`evalInFrame`; the per-line pause hook checks `ScriptDebugger` breakpoints and `lines_left`/`depth` (step/next/out), then calls `debug()` and `line_poll()`. Members work for any selected stack level. Conditional breakpoints are not supported by this Godot version's `ScriptDebugger` API (it stores line/source only). |
| Variant - scalar primitives | **Complete** | `int result: 42`, `float result: 3.14159`, `bool result: true`, `str result: ...` | int, float, bool, str, null cross directly. |
| Variant - vector-like values | **Complete** | `pos member: x=3 y=4`, `quat: x=0 w=0.707107`, `plane: normal.y=1 d=5`, `vec4 named fields = 1.000000,4.000000` | Vec2, Vec3, Vec4, Color, Rect2, Transform2D/3D, AABB, Quaternion, Basis, Plane, Projection have Ijr object representations. |
| Variant - objects | **Complete** | `target member text: 27179091442`, `_resolve_handle` | Objects cross as instance-id handles (script instances, engine objects). |
| Variant - arrays | **Complete** | `array items from Godot: [7, 8]`, indexed test | `array[T]` members, element conversion through `T`, indexed access. |
| Variant - other builtin types | **Complete** | `variant_test.tscn` (59 checks): `dict engine roundtrip = 42`, `callable call = 42`, `rid roundtrip = true`, `packed vec2 first = 1.000000,2.000000`, `packed vec4 = 2:8.000000`, `array engine roundtrip = true`, `deep nested array = true`, `int key str = three`, `strname key addressable = sv`, `vector key addressable = vv`, `untyped vec2 object = 3.000000`, `dict value with comma = 1:a, b`, `marked array string comma = 2`, `multiline arg = 17`, `packed multiline = true` | Dictionary/Callable/RID cross as `Type(handle=N)`; packed string/int/float/vector/color/vector4 arrays convert to Ijr arrays; arrays carrying opaque values use the recursive `::array::` marker (string elements are quoted); Dictionary keys are converted from typed text (int, StringName and Vec2 keys addressable); key/value lists use a length-prefixed encoding; multiline strings survive the stream protocol and C escapes are decoded. |
| Variant-typed engine arguments | **Complete** | `variant_test.tscn`: `untyped int = 10`, `untyped float = 3.000000`, `untyped str = hey!`, `untyped bool = true`, `untyped inferred vec2 = (1.0, 2.0)` | Engine -> Ijr: an untyped (`Dyn`/`Any`/`Variant`) parameter gets the runtime scalar type (the bridge marks it and `__ijr_variant` decodes). Ijr -> engine: structured Ijr object text (`Vec2(...)`, `Dict(handle=...)`, ...) is inferred; bare numbers/strings/bools stay ambiguous and still need `vint/...` markers. |
| Build integration | **Complete** | `scons platform=linuxbsd target=editor -j12` | Auto-discovered via `config.py`; SCsub compiles the parent front end; external objects redirected to `bin/obj/external`. |
| Call overhead | **Complete** | `bench_test.tscn`: 20000 property reads `~1360 ms` before, `~200 ms` after (same-session A/B). `bench_calls_test.tscn`: 5000 signals `~565 ms` -> `~390 ms`, 5000 re-entrant calls `~1390 ms` -> `~1160 ms` in a controlled A/B | Single-argument host calls skip the array + `__ijr_fields` loop (`__ijr_host1`); single-line answers and arguments carry a literal tag so the prelude skips the per-byte decode. Absolute times vary with CPU frequency scaling. `engine_get_many` batches reads but does not beat the lean path for cheap properties; re-entrant calls are dominated by the parent interpreter re-indexing each run. |

## Reproducing the evidence

```sh
cd godot
scons platform=linuxbsd target=editor -j12
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project              # main
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://await_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://property_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://cross_frame.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://reload_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://async_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://future_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://variant_test.tscn
printf 'bt\nlv\np base + self.ticks\nmv\nc\n' | bin/godot.linuxbsd.editor.x86_64 --headless -d --breakpoints res://debug_test.ijr:9 --path modules/ijr/test_project res://debug_test.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_server.tscn &
bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project res://net_client.tscn
bin/godot.linuxbsd.editor.x86_64 --headless --editor --path modules/ijr/test_project res://tool_scene.tscn --quit-after 120
bin/godot.linuxbsd.editor.x86_64 --headless --editor --path modules/ijr/test_project res://error_scene.tscn --quit-after 120
IJR_EDITOR_SELFTEST=1 bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project --quit-after 2
```

All of these pass as of this writing. See [BUILD.md](BUILD.md) for the setup
and [README.md](README.md) for the feature documentation.

## Blocked on the parent Ijr++ repo

1. **Synchronous return of a suspended call** - an async calling convention
   (the module's `call_async` covers the practical case).
2. **Non-blocking compiled-backend `await`** - stage 1 in the parent's
   `docs/await_design.md`; the interpreter is already non-blocking.
3. **Call into an already-indexed program** - `run()`/`runCooperative()` call
   the private `index(prog)` on every invocation, so nested Ijr -> engine -> Ijr
   callbacks re-index each hop. A `callInRun(CoopRun&, function, args)` (or a
   public `index(Program&)`) would let the module reuse the outer index; see
   README for the measured cost.

## Module-side caveats

- Ijr values have value semantics; `x := self` and explicit pointers alias the
  script object.
- A `Callable` cannot be expressed as an Ijr value, so `call_async` callbacks
  from Ijr are function names; engine callers can pass a real `Callable`.
- Completion/lookup are verified through the self-test because the headless
  editor has no completion UI.
