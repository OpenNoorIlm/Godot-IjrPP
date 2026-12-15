# Getting started: Ijr++ in a Godot project

This walkthrough builds a small `player.ijr` script against a real Godot
project and touches every part of the module: attaching a script, `_ready`,
engine calls, properties, signals, `await`, async results, `@tool` and the
debugger. Every snippet is valid Ijr++ accepted by the module.

If you have not built the module yet, see [BUILD.md](BUILD.md). The short
version (the Godot checkout and the parent Ijr++ checkout must be siblings):

```sh
cd godot
scons platform=linuxbsd target=editor -j$(nproc)
```

The test project `godot/modules/ijr/test_project` is a working Godot project
that uses all of this; run any scene from it with
`bin/godot.linuxbsd.editor.x86_64 --headless --path modules/ijr/test_project`.

## 1. Attach your first script

Create `player.ijr` next to a `Player` node in your scene and set it as the
node's script (`Node` -> Script -> Load). The first line is a directive
comment:

```ijr
` @extends Node
` player.ijr - executed by Godot through IjrScriptInstance.

func _ready() -> nothing:
    printl("hello from Ijr _ready on " + engine_name())

func _process(float(delta)) -> nothing:
    printl("tick, delta=" + str(delta))
```

- `@extends Node` tells the module which Godot class the script expects.
- Backtick lines are comments and carry directives (`@extends`, `@export_*`,
  `@rpc`, `@tool`).
- `_ready`/`_process`/`_notification` are called by Godot exactly like on a
  GDScript node.
- `engine_name()` is one of the injected engine helpers; `printl` prints
  through Godot's output.

Free functions work without a class, but there is no `self` and no persistent
member storage. For a player you want state, so use a class.

## 2. State with a script class

```ijr
` @extends Node

class Player:
    Public int ticks = 0
    Public int speed = 10

    Public func _ready(child: self) -> nothing:
        printl("player ready, speed=" + str(self.speed))

    Public func _process(child: self, float(delta)) -> nothing:
        self.ticks = self.ticks + 1
        printl("tick " + str(self.ticks))
```

- Every class in the file is a script class and keeps **one persistent
  object** per attached node, so `self.ticks` survives between calls and hot
  reloads.
- `child: self` is the implicit receiver parameter on class methods; `self`
  is the script object.
- `Public` fields are script properties (visible in the inspector and
  readable/writable from Godot). `int`, `float`, `bool`, `str`, `array[T]`,
  vector-like values and Godot class handles are supported.

## 3. Properties and export hints

Put an export directive in the header and it applies to the matching field:

```ijr
` @extends Node
` @export_range(0, 200, 5) speed
` @export_multiline note
` @export_color_no_alpha tint

class Player:
    Public int speed = 10
    Public str note = "hello"
    Public Color tint
```

The field shows up in the inspector with the range/color/multiline widget,
can be set from the `.tscn`, and is animatable (`Tween.tween_property(node,
"speed", ...)`). `_get(name)` / `_set(name, value)` handle properties the
script does not declare, and `_get_property_list()` adds dynamic properties:

```ijr
    Public func _get(child: self, name: str) -> Dyn:
        if (name == "extra"):
            return self.ticks
        return null

    Public func _set(child: self, name: str, int(value)) -> nothing:
        if (name == "extra"):
            self.ticks = value

    Public func _get_property_list(child: self) -> array[str]:
        return ["dynamic_hp:int:1:0,100", "dynamic_label:str"]
```

## 4. Signals

`signal` fields are real Godot signals:

```ijr
class Player:
    signal ticked: int
    Public int ticks = 0

    Public func _ready(child: self) -> nothing:
        self.connect("ticked", "on_ticked")

    Public func _process(child: self, float(delta)) -> nothing:
        self.ticks = self.ticks + 1
        emit ticked(self.ticks)

    Public func on_ticked(child: self, int(value)) -> nothing:
        printl("ticked " + str(value))
```

They can also be connected from Godot (the signal appears in the node's
signal list) or with `engine_connect("ticked", "on_ticked")`.

## 5. Calling the engine

```ijr
    Public func _ready(child: self) -> nothing:
        printl("node name: " + engine_get("name"))
        engine_set("name", "Player" + owner_id())
        tree := engine_call("get_tree")
        engine_call_on(tree, "quit")          ` call a method on another object
        printl("meta: " + engine_call_on1(owner_id(), "get_meta", "key"))
```

- `owner_id()` is the instance-id handle of the node the script is attached
  to; `engine_call_on(target, method, args...)` calls a method on any object
  handle.
- Values cross as text. int/float/bool/str/null map directly, vector-like
  values convert with `vec2()`/`vec3()`/`vec4()`/`color()`, and Godot objects
  cross as instance-id handles.
- Engine methods with a `Variant` parameter accept typed wrappers:
  `vint`, `vfloat`, `vbool`, `vstr`, `vstrname`, `vnull`.
- `Dictionary`, `Callable` and `RID` values cross as handles:
  `dict_new`, `dict_get`, `dict_set`, `dict_has`, `dict_keys`, ...;
  `make_callable(target, "method")` and `call_callable(cb, args...)`.

## 6. await

A function containing `await` suspends without blocking the main loop when the
node is inside a `SceneTree`:

```ijr
    Public func _ready(child: self) -> nothing:
        printl("waiting for 2 ticks")
        await ijr::after(2, null)
        printl("timer done")

        value := await await_signal(owner_id(), "ticked")
        printl("ticked with " + str(value))
```

- `await ijr::after(ticks, null)` waits on the standard library timer.
- `await await_signal(target, "signal")` performs a one-shot connection and
  resumes with the signal's first argument.
- `await_signal_cb(target, "signal", "callback")` returns immediately and calls
  the Ijr function when the signal fires.
- The bridge starts a cooperative run and a per-frame pump resumes it, so the
  awaiting node may even be re-entered by its own `_process`.

## 7. Async results without blocking

If you only need the return value later, use a callback or a future handle:

```ijr
    Public func slow_value(child: self, int(base)) -> int:
        await ijr::after(2, null)
        return base * 2 + 1

    Public func _ready(child: self) -> nothing:
        ` callback style
        call_async("slow_value", "on_value", str(10))
        ` future style: poll or await the handle
        f := call_future("slow_value", str(20))
        printl("done yet? " + str(future_done(f)))
        v := await await_future(f)
        printl("future result " + str(v))

    Public func on_value(child: self, int(value)) -> nothing:
        printl("callback got " + str(value))
```

Engine code can call `node.call_async(method, callback, args...)` too, where
`callback` is a `Callable` or an Ijr function name.

## 8. Multiplayer RPC

Mark each method that may be called remotely with an `@rpc` header directive;
the configuration string is the same as GDScript's:

```ijr
` @rpc("any_peer", "call_local", "reliable") take_hit
` @rpc("any_peer", "call_local", "reliable") state_reply

class Player:
    Public func take_hit(child: self, int(amount)) -> nothing:
        printl("hit for " + str(amount))

    Public func state_reply(child: self, Vector2(pos), int(who)) -> nothing:
        printl("reply " + str(pos) + " from " + str(who))

    Public func _ready(child: self) -> nothing:
        peer := engine_new("ENetMultiplayerPeer")
        engine_call_on2(peer, "create_client", "127.0.0.1", "7799")
        engine_set_on(engine_call("get_multiplayer"), "multiplayer_peer", peer)

    Public func _on_connected(child: self) -> nothing:
        rpc_id(1, "take_hit", 7)            ` to one peer
        rpc("take_hit", 3)                 ` to every peer
```

- `rpc(name, args...)` and `rpc_id(peer, name, args...)` are injected helpers;
  arguments are converted to the target method's declared parameter types.
- Godot RPCs have no return value. For request/response, send a second RPC
  back to the caller's peer id (the `state_reply` pattern used by
  `net_server.ijr` / `net_client.ijr`).
- A MultiplayerAPI peer must be installed on the tree's multiplayer object.
- An RPC to a method that is missing or not marked `@rpc` is reported as
  `Unable to get the RPC configuration for the function "..."` and dropped;
  the script keeps running.

## 9. Editor scripts with @tool

```ijr
` @tool
` @extends Node

class ToolNode:
    Public func _ready(child: self) -> nothing:
        printl("running in the editor")

    Public func _process(child: self, float(delta)) -> nothing:
        printl("editor tick")
```

`@tool` follows GDScript's rule: the script runs in the editor only when it is
a tool script. Without `@tool` the editor creates a placeholder and the code
does not run.

## 10. Debugging

Run the project with the debugger (`-d`) and set a breakpoint from the editor
or on the command line:

```sh
bin/godot.linuxbsd.editor.x86_64 --headless -d --breakpoints res://player.ijr:12 \
    --path path/to/project
```

At the breakpoint the local debugger accepts:

| command | effect |
| --- | --- |
| `bt` | backtrace (one line per stack level) |
| `frame N` / `fr N` | select a stack level |
| `lv` | locals of the selected frame |
| `mv` | members: locals + script class fields of the selected frame |
| `p <expr>` | evaluate an expression in the selected frame |
| `n` / `s` / `o` | next / step in / step out |
| `c` | continue |

Conditional breakpoints are not available in this Godot version (its
`ScriptDebugger` stores line/source pairs only).

## 11. Hot reload

Save the script while the project runs (or call `reload_script()` from Ijr, or
`reload_script_on(target)`). Field values are kept, changed method bodies apply
on the next call, and a parse error keeps the last good program while the error
is reported to the editor. `set_script_source(target, text)` replaces the
source first (used by the reload test).

## Where to go next

- `modules/ijr/README.md` - the full feature reference (engine bindings,
  vector-like values, RPC, debugger and editor integration).
- `modules/ijr/STATUS.md` - what is complete and what is still open.
- `test_project/player_class.ijr` - a larger, working player script.
- `test_project/variant_test.ijr` - Dictionary/Callable/RID/packed-array
  conversions.
- `test_project/future_test.ijr` and `async_test.ijr` - async results.
- `test_project/debug_test.ijr` - the debugger.
