/**************************************************************************/
/*  ijr_bridge.h                                                          */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "ijr_script.h"
#include "core/string/string_name.h"
#include "core/templates/hash_map.h"
#include "core/variant/variant.h"

#include <map>
#include <memory>
#include <vector>

namespace Ijr {
struct FuncDecl;
struct FrameInfo;
struct Program;
struct TypeNode;
class Interpreter;
} // namespace Ijr

/**
 * Executes Ijr++ functions for one attached script instance.
 *
 * The upstream interpreter only exposes `Interpreter::run(Program&)`, which
 * executes the program's `main()` and talks to the outside world through
 * std::cout / std::cin. The bridge drives it without patching the upstream
 * sources:
 *
 * - Before every script call it appends a generated `main()` to the script's
 *   program which calls the requested Ijr function and reports the result on
 *   stdout as a length-prefixed marker.
 * - While the interpreter runs, std::cout / std::cin / std::cerr are
 *   redirected. Marker lines are consumed here, every other line is forwarded
 *   to Godot's print().
 * - Prelude functions injected into every script (`engine_get`, `engine_call`,
 *   ...) emit host request lines. The bridge executes the request against the
 *   owner object and feeds the answer back through std::cin.
 *
 * Values cross the boundary as plain Ijr values: int, float, bool, str and
 * null map to Godot Variants directly, Godot objects are passed as string
 * instance-id handles.
 */
// Debug information for IjrLanguage's ScriptLanguage debugger hooks: the
// bridge's own dispatch stack (level 0 is the innermost call).
int ijr_debug_stack_depth();
bool ijr_debug_stack_frame(int p_level, String *r_function, String *r_source, int *r_line, StringName *r_class = nullptr, Object **r_owner = nullptr);

// Debugger levels for IjrLanguage, innermost first: the frames of the active
// interpreter run (from Interpreter::callStack(), minus the generated dispatch
// entry) followed by the outer bridge dispatch frames. Locals and expression
// evaluation are available for the interpreter frames.
int ijr_debug_level_count();
bool ijr_debug_level_info(int p_level, String *r_function, String *r_source, int *r_line, StringName *r_class = nullptr, Object **r_owner = nullptr);
bool ijr_debug_level_locals(int p_level, List<String> *r_names, List<Variant> *r_values);
String ijr_debug_level_eval(int p_level, const String &p_expression);

struct HostAwaitRuntime;

// One cooperative (host-driven) run; defined in ijr_bridge.cpp.
struct IjrCoopCall;

// A pollable/awaitable result of an async call; defined in ijr_bridge.cpp.
struct IjrFuture;

class IjrInterpreterBridge {
public:
	IjrInterpreterBridge(Object *p_owner, const Ref<IjrScript> &p_script, Ijr::Program *p_program);
	~IjrInterpreterBridge();

	// Ijr source injected into every script: helpers implementing the
	// Godot <-> Ijr host protocol (owner access, engine calls, print routing).
	static String get_prelude_source();

	// Value conversion used by the script instance for properties.
	static String variant_to_text(const Variant &p_value);
	Variant text_to_variant(const String &p_text, Variant::Type p_type) const;

	// Class declaring `p_function`, for debugger frames (empty if unknown).
	StringName debug_class_for_function(const StringName &p_function) const;


	Variant call(const StringName &p_method, const Variant **p_args, int p_argcount, Callable::CallError &r_error);

	// Hot reload: switch to the script's new program without losing the
	// interpreter (its static storage holds the persistent script object).
	void reload(Ijr::Program *p_program, const HashMap<StringName, IjrScript::FunctionInfo> &p_functions);

private:
	struct Function {
		Ijr::FuncDecl *decl = nullptr;
		bool class_method = false;
		bool is_static = false;
		StringName class_name;
		int line = -1;
		String source_path;
	};

	Object *owner = nullptr;
	Ijr::Program *program = nullptr;
	HashMap<StringName, Function> functions;
	Vector<Ref<RefCounted>> created_refs; // keeps engine_new() objects alive
	std::unique_ptr<Ijr::Interpreter> interpreter;
	std::unique_ptr<HostAwaitRuntime> await_runtime;
	// Handles for call_future(): scripts hold the id and poll/await it.
	std::map<int, std::shared_ptr<IjrFuture>> futures;
	int next_future_id = 1;
	// Opaque Values that cannot be expressed as Ijr scalars (Dictionary,
	// Callable, RID) are kept here and cross as a typed handle.
	std::map<int, Variant> value_handles;
	int next_value_handle = 1;

	// Dispatch entry points are parsed once per (function, argument count)
	// and then moved in and out of the script's program around each run.
	std::vector<std::unique_ptr<Ijr::FuncDecl>> dispatch_cache;
	HashMap<StringName, Ijr::FuncDecl *> dispatch_index;
	// How many active runs use each installed entry (a cooperative run keeps
	// its entry installed while it is suspended, and nested calls may reuse it).
	HashMap<Ijr::FuncDecl *, int> dispatch_refs;

	// Cooperative (host-driven) runs. The interpreter keeps each run's fiber,
	// globals and awaitable bindings alive across calls, so several runs can be
	// live at once (an outer await plus nested script calls).
	std::vector<std::shared_ptr<IjrCoopCall>> coop_calls;
	Callable coop_pump;
	ObjectID coop_pump_tree;

	Ijr::FuncDecl *_get_dispatch(const StringName &p_key, const Function &p_function, int p_argcount);
	void _install_dispatch(Ijr::FuncDecl *p_entry);
	void _uninstall_dispatch(Ijr::FuncDecl *p_entry);
	Variant::Type _signal_argument_type(const StringName &p_signal);
	void _poll_host_source();
	bool _can_cooperate(const Function &p_function) const;
	bool _step_coop(const std::shared_ptr<IjrCoopCall> &p_call);
	void _finish_coop(const std::shared_ptr<IjrCoopCall> &p_call);
	void _reap_coop_calls();
	void _pump_coop();
	void _connect_pump();
	void _disconnect_pump();
	Variant _call_impl(const StringName &p_method, const Variant **p_args, int p_argcount, const Variant &p_callback, Callable::CallError &r_error);
	std::shared_ptr<IjrCoopCall> _create_coop_call(const StringName &p_method, const Function &p_function, Ijr::FuncDecl *p_dispatch, const Variant **p_args, int p_argcount, const Variant &p_callback);
	void _invoke_async_callback(const Variant &p_callback, const Variant &p_value);
	void _complete_future(int p_id, const Variant &p_value);
	// Value conversion that also handles opaque types (Dictionary, Callable,
	// RID) by storing them and crossing them as `Type(handle=N)`.
	String _variant_to_text(const Variant &p_value);
	String _variant_to_text_typed(const Variant &p_value);
	String _arg_text(const Variant &p_value, const Ijr::TypeNode &p_type);
	Variant _decode_return(const std::string &p_payload, const Ijr::TypeNode &p_type);
	int _store_handle(const Variant &p_value);
	const Variant *_value_handle(const String &p_text) const;
	void _on_pause(const Ijr::FrameInfo &p_info);
	void _report_errors(const String &p_errors);
	Object *_resolve_handle(const std::string &p_handle) const;
	Variant _text_to_variant(const String &p_text, Variant::Type p_type) const;
	void _set_property(Object *p_target, const StringName &p_name, const String &p_text);
	std::string _handle_host_op(const std::string &p_op, const std::string &p_payload);
	std::string _call_method(Object *p_target, const StringName &p_method, const std::vector<std::string> &p_fields, size_t p_first);
};
