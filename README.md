# Godot-IjrPP

Ijr++ as a **native scripting language** for Godot - a built-in module like
GDScript (not a GDExtension). You write `player.ijr`; the engine loads,
validates and runs it on nodes.

## What is here

- `modules/ijr/` - the Godot module (drop it into a Godot checkout's `modules/`).
  Read `modules/ijr/README.md` for the feature list, `BUILD.md` to build it and
  run the test project, and `CORE_CHANGES.md` for the one core file the module
  patches (indexed array property access for Tween).
- The Ijr++ language itself: https://github.com/OpenNoorIlm/IjrPP

## Status

Natively integrated and running scripts on nodes (`_ready`, `_process`,
signals, properties with hints, RPC with typed arguments, multi-class files,
hot reload, `@tool`, awaitable signals). Still blocked on parent-repo work
(listed in the module README): cross-frame blocking `await`, debugger
locals/eval, non-blocking compiled `await`.
