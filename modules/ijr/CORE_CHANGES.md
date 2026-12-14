# Changes outside `modules/ijr/`

The module is meant to be self-contained: everything lives under
`godot/modules/ijr/`. One engine change is required for indexed property
access on `array[T]` members, documented here so the upstream Godot tree
change is explicit and reproducible.

## Changed files

`git status --short` in the Godot checkout:

```
 M core/variant/variant_setget.cpp
?? modules/ijr/
```

(`modules/ijr/` is the module itself; the only change outside it is the one
file below.)

| file | reason |
| --- | --- |
| `core/variant/variant_setget.cpp` | `Variant::get_named`/`set_named` fall back to the Variant's indexed accessors for numeric member names on `Array`, so `Object::get_indexed`/`set_indexed` (used by `Tween`, `AnimationMixer`, `MultiplayerSynchronizer`) can address `array[T]` elements as `"items:0"`. |

No other file outside `modules/ijr/` is modified, added or deleted.

Why a core change: the animation system splits a property path
(`"items:0"`) into subnames and calls `Object::get_indexed(["items", "0"])`.
That first reads the whole array through the script instance and then asks
the `Array` Variant for member `"0"`. Stock Godot has indexed accessors for
`Array` (`Variant::get_indexed`/`set_indexed`) but no *named* accessors, and
a script language cannot intercept the intermediate step. The patch makes the
two accessors meet.

## Diff

Apply from the Godot checkout root with `git apply`:

```diff
diff --git a/core/variant/variant_setget.cpp b/core/variant/variant_setget.cpp
index 1aacbe575b..7c4d1fdcc7 100644
--- a/core/variant/variant_setget.cpp
+++ b/core/variant/variant_setget.cpp
@@ -259,6 +259,12 @@ void Variant::set_named(const StringName &p_member, const Variant &p_value, bool
 	} else if (type == Variant::DICTIONARY) {
 		Dictionary &dict = VariantInternalAccessor<Dictionary>::get(this);
 		r_valid = dict.set(p_member, p_value);
+	} else if (type == Variant::ARRAY && String(p_member).is_valid_int()) {
+		// Indexed mode: array elements are addressable as "0", "1", ... so
+		// property paths (Tween/AnimationMixer's Object::set_indexed) can
+		// animate them.
+		bool oob = false;
+		set_indexed(String(p_member).to_int(), p_value, r_valid, oob);
 	} else {
 		r_valid = false;
 	}
@@ -294,6 +300,16 @@ Variant Variant::get_named(const StringName &p_member, bool &r_valid) const {
 				return *v;
 			}
 		} break;
+		case Variant::ARRAY: {
+			// Indexed mode: "0", "1", ... address the elements (see set_named).
+			if (String(p_member).is_valid_int()) {
+				bool oob = false;
+				const Variant ret = get_indexed(String(p_member).to_int(), r_valid, oob);
+				if (r_valid && !oob) {
+					return ret;
+				}
+			}
+		} break;
 		default: {
 			if (Variant::has_builtin_method(type, p_member)) {
 				r_valid = true;
```

Tested by `test_project/property_test.tscn` (`array[int]` and
`array[Vector2]` indexed get/set, plus a `Tween` animating one element).
