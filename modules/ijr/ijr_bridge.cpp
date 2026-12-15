/**************************************************************************/
/*  ijr_bridge.cpp                                                        */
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

#include "ijr_bridge.h"

#include "ijr_awaitable.h"
#include "ijr_script.h"

#include "core/io/marshalls.h"
#include "core/debugger/engine_debugger.h"
#include "core/debugger/script_debugger.h"
#include "core/object/class_db.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/string/ustring.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/hash_set.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"

// Ijr++ interpreter and front end, compiled into this module from the parent
// checkout (`<IjrPP>/src`).
#include "interp/interp.hpp"
#include "lexer/lexer.hpp"
#include "parser/ast.hpp"
#include "parser/parser.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>

// ============================================================================
//  Helpers
// ============================================================================

static String _gs(const std::string &p_text) {
	return String::utf8(p_text.c_str());
}

static std::string _ss(const String &p_text) {
	return std::string(p_text.utf8().get_data());
}

// Host -> interpreter text travels as comma separated byte codes, because
// inputl() only reads a line: this survives newlines and any other byte.
static String _encode_bytes(const String &p_text) {
	const CharString utf8 = p_text.utf8();
	String encoded;
	for (int i = 0; i < utf8.length(); i++) {
		if (i > 0) {
			encoded += ",";
		}
		encoded += itos((int)(uint8_t)utf8[i]);
	}
	return encoded;
}

// Answers use a one-char tag: '=' means the text is literal (no newline, so it
// fits on one line) and 'c' means byte-code encoded. Most answers are single
// line, so this skips the per-byte decode loop in the prelude.
static String _encode_answer(const String &p_text) {
	if (p_text.find("\n") < 0 && p_text.find("\r") < 0) {
		return "=" + p_text;
	}
	return "c" + _encode_bytes(p_text);
}

// Number of Godot arguments a dispatch entry point for `p_argcount` binds:
// parameters with defaults past the passed arguments are not read, and a
// variadic parameter absorbs everything left.
static int _consumed_arg_count(const Ijr::FuncDecl &p_func, int p_argcount) {
	int slots = 0;
	for (const Ijr::ParamNode &param : p_func.params) {
		if (param.kind == Ijr::ParamKind::Self) {
			continue;
		}
		if (param.is_variadic) {
			return p_argcount;
		}
		slots += param.kind == Ijr::ParamKind::Grouped ? (int)param.group.size() : 1;
		if (slots >= p_argcount) {
			return p_argcount;
		}
	}
	return slots;
}

// Declared Ijr type of one argument slot the dispatch reads (nullptr if the
// function declares fewer slots than the call passes).
static const Ijr::TypeNode *_slot_type(const Ijr::FuncDecl &p_func, int p_slot) {
	int slot = 0;
	for (const Ijr::ParamNode &param : p_func.params) {
		if (param.kind == Ijr::ParamKind::Self) {
			continue;
		}
		const int count = param.kind == Ijr::ParamKind::Grouped ? (int)param.group.size() : 1;
		for (int i = 0; i < count; i++, slot++) {
			if (slot == p_slot) {
				return &param.type;
			}
		}
		if (param.is_variadic) {
			return p_slot >= slot ? &param.type : nullptr;
		}
	}
	return nullptr;
}

// Ijr type name -> Variant type (for arguments coming from the engine).
static Variant::Type _ijr_param_type(const Ijr::TypeNode &p_type) {
	if (p_type.names.empty()) {
		return Variant::NIL;
	}
	const String name = String::utf8(p_type.names[0].c_str());
	if (name == "str" || name == "string") {
		return Variant::STRING;
	}
	if (ClassDB::class_exists(name)) {
		return Variant::OBJECT;
	}
	const Variant::Type type = Variant::get_type_by_name(name);
	return type == Variant::VARIANT_MAX ? Variant::NIL : type;
}

// Ijr expression converting the next argument line to the declared type.
static String _arg_expression(const Ijr::TypeNode &p_type) {
	const String name = p_type.names.empty() ? String() : String::utf8(p_type.names[0].c_str());
	if (name == "int") {
		return "int(__ijr_next_arg())";
	}
	if (name == "float") {
		return "float(__ijr_next_arg())";
	}
	if (name == "bool") {
		return "__ijr_next_arg() == \"true\"";
	}
	// Vector-like arguments arrive as text; the prelude classes rebuild them.
	if (name == "Vector2" || name == "Vector2i") {
		return "vec2(__ijr_next_arg())";
	}
	if (name == "Vector3" || name == "Vector3i") {
		return "vec3(__ijr_next_arg())";
	}
	if (name == "Vector4" || name == "Vector4i") {
		return "vec4(__ijr_next_arg())";
	}
	if (name == "Color") {
		return "color(__ijr_next_arg())";
	}
	if (name == "Rect2" || name == "Rect2i") {
		return "rect2(__ijr_next_arg())";
	}
	if (name == "Transform2D") {
		return "transform2d(__ijr_next_arg())";
	}
	if (name == "Transform3D") {
		return "transform3d(__ijr_next_arg())";
	}
	if (name == "AABB") {
		return "aabb(__ijr_next_arg())";
	}
	if (name == "Quaternion") {
		return "quaternion(__ijr_next_arg())";
	}
	if (name == "Basis") {
		return "basis(__ijr_next_arg())";
	}
	if (name == "Plane") {
		return "plane(__ijr_next_arg())";
	}
	if (name == "Projection") {
		return "projection(__ijr_next_arg())";
	}
	if (name == "Dictionary") {
		return "__ijr_dict(__ijr_next_arg())";
	}
	if (name == "Callable") {
		return "__ijr_callable(__ijr_next_arg())";
	}
	if (name == "RID") {
		return "__ijr_rid(__ijr_next_arg())";
	}
	if (name == "PackedStringArray") {
		return "__ijr_parse_str_array(__ijr_next_arg())";
	}
	if (name == "PackedInt32Array" || name == "PackedInt64Array" || name == "PackedByteArray") {
		return "__ijr_parse_int_array(__ijr_next_arg())";
	}
	if (name == "PackedFloat32Array" || name == "PackedFloat64Array") {
		return "__ijr_parse_float_array(__ijr_next_arg())";
	}
	if (name == "PackedVector2Array") {
		return "__ijr_parse_vec2_array(__ijr_next_arg())";
	}
	if (name == "PackedVector3Array") {
		return "__ijr_parse_vec3_array(__ijr_next_arg())";
	}
	if (name == "PackedColorArray") {
		return "__ijr_parse_color_array(__ijr_next_arg())";
	}
	if (name == "PackedVector4Array") {
		return "__ijr_parse_vec4_array(__ijr_next_arg())";
	}
	if (name == "Dyn" || name == "Any" || name == "Variant") {
		return "__ijr_variant(__ijr_next_arg())";
	}
	return "__ijr_next_arg()";
}

// Fields travel as `<byte length>:<bytes>` repeated; this parses them back.
static std::vector<std::string> _decode_fields(const std::string &p_payload) {
	std::vector<std::string> fields;
	size_t pos = 0;
	while (pos < p_payload.size()) {
		const size_t colon = p_payload.find(':', pos);
		if (colon == std::string::npos) {
			break;
		}
		size_t len = (size_t)std::strtoull(p_payload.substr(pos, colon - pos).c_str(), nullptr, 10);
		pos = colon + 1;
		if (len > p_payload.size() - pos) {
			len = p_payload.size() - pos;
		}
		fields.push_back(p_payload.substr(pos, len));
		pos += len;
	}
	return fields;
}

// ============================================================================
//  Stream redirection
//
//  The interpreter prints with std::cout and reads with std::cin. While it
//  runs, those streams are swapped for the buffers below:
//    - marker lines (`__IJR_HOST__<op>__<len>__...`, `__IJR_RET__<len>__...`)
//      are consumed here,
//    - ordinary output is forwarded to Godot's print(),
//    - host requests are answered by pushing a line into the input buffer.
// ============================================================================

namespace {

class IjrHostInputBuffer : public std::streambuf {
public:
	void push_line(const std::string &p_line) { lines.push_back(p_line); }

protected:
	int_type underflow() override {
		if (gptr() < egptr()) {
			return traits_type::to_int_type(*gptr());
		}
		if (lines.empty()) {
			return traits_type::eof();
		}
		current = lines.front();
		lines.pop_front();
		current += '\n';
		char *begin = &current[0];
		setg(begin, begin, begin + current.size());
		return traits_type::to_int_type(*gptr());
	}

private:
	std::deque<std::string> lines;
	std::string current;
};

class IjrHostOutputBuffer : public std::streambuf {
public:
	using HostHandler = std::function<void(const std::string &p_op, const std::string &p_payload)>;
	using ReturnHandler = std::function<void(const std::string &p_payload)>;
	using PrintHandler = std::function<void(const std::string &p_text)>;

	HostHandler host_handler;
	ReturnHandler return_handler;
	PrintHandler print_handler;

protected:
	int_type overflow(int_type p_ch) override {
		if (p_ch == traits_type::eof()) {
			return traits_type::not_eof(p_ch);
		}
		_feed((char)p_ch);
		return p_ch;
	}

	std::streamsize xsputn(const char *p_data, std::streamsize p_count) override {
		for (std::streamsize i = 0; i < p_count; i++) {
			_feed(p_data[i]);
		}
		return p_count;
	}

	int sync() override { return 0; } // Keep partial lines buffered.

private:
	enum State { STATE_LINE, STATE_HOST_PAYLOAD, STATE_RET_PAYLOAD };

	State state = STATE_LINE;
	State finish_state = STATE_LINE;
	std::string line;
	std::string payload;
	std::string op;
	size_t want = 0;
	bool just_finished = false;

	void _feed(char p_ch) {
		switch (state) {
			case STATE_LINE:
				if (p_ch == '\n') {
					if (just_finished && line.empty()) {
						just_finished = false; // The newline printl() adds after a marker.
					} else {
						_handle_line(line);
						// The newline that ends the header line is the first payload
						// byte when the payload itself contains a newline.
						if (state != STATE_LINE) {
							payload += p_ch;
							if (payload.size() >= want) {
								_finish();
							}
						}
					}
					line.clear();
				} else {
					line += p_ch;
				}
				break;
			case STATE_HOST_PAYLOAD:
			case STATE_RET_PAYLOAD:
				payload += p_ch;
				if (payload.size() >= want) {
					_finish();
				}
				break;
		}
	}

	void _handle_line(const std::string &p_line) {
		static const std::string host_marker = "__IJR_HOST__";
		static const std::string ret_marker = "__IJR_RET__";

		size_t host_pos = p_line.find(host_marker);
		size_t ret_pos = p_line.find(ret_marker);
		if (host_pos != std::string::npos && (ret_pos == std::string::npos || host_pos < ret_pos)) {
			if (host_pos > 0 && print_handler) {
				print_handler(p_line.substr(0, host_pos));
			}
			_start(host_marker, p_line.substr(host_pos), STATE_HOST_PAYLOAD);
		} else if (ret_pos != std::string::npos) {
			if (ret_pos > 0 && print_handler) {
				print_handler(p_line.substr(0, ret_pos));
			}
			_start(ret_marker, p_line.substr(ret_pos), STATE_RET_PAYLOAD);
		} else if (print_handler) {
			print_handler(p_line);
		}
	}

	void _start(const std::string &p_marker, const std::string &p_line, State p_state) {
		size_t pos = p_marker.size();
		op.clear();
		if (p_state == STATE_HOST_PAYLOAD) {
			const size_t sep = p_line.find("__", pos);
			if (sep == std::string::npos) {
				return;
			}
			op = p_line.substr(pos, sep - pos);
			pos = sep + 2;
		}

		const size_t sep = p_line.find("__", pos);
		if (sep == std::string::npos) {
			return;
		}
		want = (size_t)std::strtoull(p_line.substr(pos, sep - pos).c_str(), nullptr, 10);
		pos = sep + 2;

		payload = p_line.substr(pos);
		finish_state = p_state;
		state = p_state;
		if (payload.size() >= want) {
			_finish();
		}
	}

	void _finish() {
		const State finished = finish_state;
		std::string body = payload.substr(0, want);
		state = STATE_LINE;
		payload.clear();
		just_finished = true;

		if (finished == STATE_RET_PAYLOAD) {
			if (return_handler) {
				return_handler(body);
			}
		} else if (host_handler) {
			host_handler(op, body);
		}
	}
};

class IjrStreamGuard {
public:
	IjrStreamGuard(std::streambuf *p_out, std::streambuf *p_in, std::streambuf *p_err) :
			old_out(std::cout.rdbuf(p_out)),
			old_in(std::cin.rdbuf(p_in)),
			old_err(std::cerr.rdbuf(p_err)) {}

	~IjrStreamGuard() {
		std::cerr.rdbuf(old_err);
		std::cin.rdbuf(old_in);
		std::cout.rdbuf(old_out);
	}

private:
	std::streambuf *old_out = nullptr;
	std::streambuf *old_in = nullptr;
	std::streambuf *old_err = nullptr;
};

// The per-frame callback that advances a suspended cooperative run. A custom
// callable (instead of callable_mp) because the bridge is not a Godot Object;
// get_object() returns the script owner so the engine drops the connection if
// the owner is freed first.
class IjrPumpCallable : public CallableCustom {
public:
	IjrPumpCallable(std::function<void()> p_function, ObjectID p_owner) :
			function(std::move(p_function)), owner_id(p_owner) {}

	virtual uint32_t hash() const override { return hash_djb2_one_64((uint64_t)owner_id); }
	virtual String get_as_text() const override { return "IjrPumpCallable"; }
	virtual CompareEqualFunc get_compare_equal_func() const override { return &_compare_equal; }
	virtual CompareLessFunc get_compare_less_func() const override { return &_compare_less; }
	virtual ObjectID get_object() const override { return owner_id; }
	virtual void call(const Variant **, int, Variant &r_return_value, Callable::CallError &r_call_error) const override {
		r_call_error.error = Callable::CallError::CALL_OK;
		if (function) {
			function();
		}
	}

private:
	static bool _compare_equal(const CallableCustom *p_a, const CallableCustom *p_b) {
		return static_cast<const IjrPumpCallable *>(p_a)->owner_id == static_cast<const IjrPumpCallable *>(p_b)->owner_id;
	}
	static bool _compare_less(const CallableCustom *p_a, const CallableCustom *p_b) {
		return (uint64_t)static_cast<const IjrPumpCallable *>(p_a)->owner_id < (uint64_t)static_cast<const IjrPumpCallable *>(p_b)->owner_id;
	}

	std::function<void()> function;
	ObjectID owner_id;
};

// The interpreter uses the process-wide std::cout/std::cin, so only one run
// may execute at a time. Nested runs (a script call triggered from inside a
// host call) already own the lock and stack their own stream redirection.
Mutex &_interpreter_mutex() {
	static Mutex mutex;
	return mutex;
}

thread_local int _interpreter_depth = 0;

struct IjrDebugFrame {
	String function;
	String source;
	int line = -1;
	StringName class_name;
	Object *owner = nullptr;
	uint64_t token = 0; // identifies a frame that outlives a call (cooperative run)
};

Vector<IjrDebugFrame> &_debug_stack() {
	static thread_local Vector<IjrDebugFrame> stack;
	return stack;
}

uint64_t _next_debug_token() {
	static uint64_t token = 0;
	return ++token;
}

// The interpreter run currently executing on this thread, for the debugger
// callbacks (which reach the bridge through IjrLanguage). Nested runs stack.
struct IjrDebugContext {
	Ijr::Interpreter *interpreter = nullptr;
	IjrInterpreterBridge *bridge = nullptr;
};

std::vector<IjrDebugContext> &_debug_contexts() {
	static thread_local std::vector<IjrDebugContext> contexts;
	return contexts;
}

struct IjrDebugContextGuard {
	IjrDebugContextGuard(Ijr::Interpreter *p_interpreter, IjrInterpreterBridge *p_bridge) {
		_debug_contexts().push_back({ p_interpreter, p_bridge });
	}
	~IjrDebugContextGuard() {
		if (!_debug_contexts().empty()) {
			_debug_contexts().pop_back();
		}
	}
};

Ijr::Interpreter *_current_interpreter() {
	const std::vector<IjrDebugContext> &contexts = _debug_contexts();
	return contexts.empty() ? nullptr : contexts.back().interpreter;
}

IjrInterpreterBridge *_current_bridge() {
	const std::vector<IjrDebugContext> &contexts = _debug_contexts();
	return contexts.empty() ? nullptr : contexts.back().bridge;
}

// Step state of the local/remote debugger: the call depth at the last break,
// so `next`/`out` do not stop in callees.
thread_local int _debugger_break_depth = 0;

// One entry of the flat debugger stack exposed to IjrLanguage.
struct IjrDebugLevel {
	String function;
	String source;
	int line = -1;
	StringName class_name;
	Object *owner = nullptr;
	bool interpreter_frame = false;
	int interpreter_index = -1;
};

// Functions injected by the module prelude: their line numbers are unrelated
// to the script's, so a script breakpoint must not match them.
bool _is_prelude_function(const String &p_name) {
	static HashSet<String> names;
	static bool built = false;
	if (!built) {
		built = true;
		for (const String &line : IjrInterpreterBridge::get_prelude_source().split("\n")) {
			const int pos = line.find("func ");
			if (pos < 0) {
				continue;
			}
			int end = pos + 5;
			while (end < line.length()) {
				const char32_t c = line[end];
				if (!(c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
					break;
				}
				end++;
			}
			names.insert(line.substr(pos + 5, end - pos - 5));
		}
	}
	return names.has(p_name);
}

void _collect_debug_levels(Vector<IjrDebugLevel> &r_levels) {
	const Vector<IjrDebugFrame> &bridge_stack = _debug_stack();
	Ijr::Interpreter *interpreter = _current_interpreter();
	IjrInterpreterBridge *bridge = _current_bridge();
	bool has_interpreter_frames = false;

	if (interpreter) {
		const std::vector<Ijr::FrameInfo> frames = interpreter->callStack();
		// The bridge runs a generated main() around every call; it is the
		// outermost frame, not a script frame.
		int last = (int)frames.size();
		if (last > 0 && frames[last - 1].function == "main") {
			last--;
		}
		for (int i = 0; i < last; i++) {
			IjrDebugLevel level;
			level.function = _gs(frames[i].function);
			level.source = _gs(frames[i].file);
			level.line = frames[i].line;
			level.interpreter_frame = true;
			level.interpreter_index = i;
			if (!bridge_stack.is_empty()) {
				const IjrDebugFrame &inner = bridge_stack[bridge_stack.size() - 1];
				level.owner = inner.owner;
				level.class_name = inner.class_name;
				if (i > 0 && bridge) {
					const StringName declared = bridge->debug_class_for_function(StringName(_gs(frames[i].function)));
					if (!declared.is_empty()) {
						level.class_name = declared;
					}
				}
			}
			r_levels.push_back(level);
			has_interpreter_frames = true;
		}
	}

	// Outer dispatch frames (nested script calls) below the active run. The
	// innermost dispatch frame is already represented by the interpreter
	// frames (or by itself when there is no active run).
	for (int b = has_interpreter_frames ? 1 : 0; b < bridge_stack.size(); b++) {
		const IjrDebugFrame &frame = bridge_stack[bridge_stack.size() - 1 - b];
		IjrDebugLevel level;
		level.function = frame.function;
		level.source = frame.source;
		level.line = frame.line;
		level.class_name = frame.class_name;
		level.owner = frame.owner;
		r_levels.push_back(level);
	}
}

Variant _frame_value_to_variant(const Ijr::FrameValue &p_value) {
	const String text = _gs(p_value.text);
	if (p_value.type == "int") {
		return text.to_int();
	}
	if (p_value.type == "float") {
		return text.to_float();
	}
	if (p_value.type == "bool") {
		return text == "true";
	}
	if (p_value.type == "null") {
		return Variant();
	}
	return text;
}

} // namespace

int ijr_debug_stack_depth() {
	return _debug_stack().size();
}

bool ijr_debug_stack_frame(int p_level, String *r_function, String *r_source, int *r_line, StringName *r_class, Object **r_owner) {
	const Vector<IjrDebugFrame> &stack = _debug_stack();
	if (p_level < 0 || p_level >= stack.size()) {
		return false;
	}
	const IjrDebugFrame &frame = stack[stack.size() - 1 - p_level]; // level 0 = innermost
	if (r_function) {
		*r_function = frame.function;
	}
	if (r_source) {
		*r_source = frame.source;
	}
	if (r_line) {
		*r_line = frame.line;
	}
	if (r_class) {
		*r_class = frame.class_name;
	}
	if (r_owner) {
		*r_owner = frame.owner;
	}
	return true;
}

int ijr_debug_level_count() {
	Vector<IjrDebugLevel> levels;
	_collect_debug_levels(levels);
	return levels.size();
}

bool ijr_debug_level_info(int p_level, String *r_function, String *r_source, int *r_line, StringName *r_class, Object **r_owner) {
	Vector<IjrDebugLevel> levels;
	_collect_debug_levels(levels);
	if (p_level < 0 || p_level >= levels.size()) {
		return false;
	}
	const IjrDebugLevel &level = levels[p_level];
	if (r_function) {
		*r_function = level.function;
	}
	if (r_source) {
		*r_source = level.source;
	}
	if (r_line) {
		*r_line = level.line;
	}
	if (r_class) {
		*r_class = level.class_name;
	}
	if (r_owner) {
		*r_owner = level.owner;
	}
	return true;
}

bool ijr_debug_level_locals(int p_level, List<String> *r_names, List<Variant> *r_values) {
	Vector<IjrDebugLevel> levels;
	_collect_debug_levels(levels);
	if (p_level < 0 || p_level >= levels.size() || !levels[p_level].interpreter_frame) {
		return false;
	}
	Ijr::Interpreter *interpreter = _current_interpreter();
	if (!interpreter) {
		return false;
	}
	for (const Ijr::FrameValue &value : interpreter->frameLocals(levels[p_level].interpreter_index)) {
		if (r_names) {
			r_names->push_back(_gs(value.name));
		}
		if (r_values) {
			r_values->push_back(_frame_value_to_variant(value));
		}
	}
	return true;
}

String ijr_debug_level_eval(int p_level, const String &p_expression) {
	Vector<IjrDebugLevel> levels;
	_collect_debug_levels(levels);
	if (p_level < 0 || p_level >= levels.size() || !levels[p_level].interpreter_frame) {
		return "error: no such frame";
	}
	Ijr::Interpreter *interpreter = _current_interpreter();
	if (!interpreter) {
		return "error: no running interpreter";
	}
	const Ijr::EvalResult result = interpreter->evalInFrame(levels[p_level].interpreter_index, _ss(p_expression));
	if (!result.ok) {
		return "error: " + _gs(result.error);
	}
	return _gs(result.text);
}

// ============================================================================
//  IjrInterpreterBridge
// ============================================================================

// State for `await` host integration: the host-side timer queue and the run
// currently being stepped (host ops run inside it).
struct IjrCoopCall;

struct HostAwaitRuntime {
	struct TimedEmit {
		ObjectID target;
		StringName signal;
		uint64_t due_ms = 0;
		int value = 0;
	};
	std::vector<TimedEmit> timed_emits;
	IjrCoopCall *current = nullptr; // run being stepped, for host ops
};

// One cooperative (host-driven) run. The interpreter keeps the fiber, globals
// and awaitable bindings alive between steps, so this context survives while
// the script is suspended: the stream buffers cannot live on call()'s stack.
struct IjrCoopCall {
	// Arguments of a signal fired for this run. Shared with the signal's
	// resume callback, which may outlive the run (a late emission is queued
	// into a handle nobody reads instead of touching freed memory).
	struct PendingSignal {
		Mutex mutex;
		std::deque<Vector<Variant>> args;
		Ijr::HostAwaitable awaitable;
		bool completed = false;
	};

	Ijr::CoopRun run;
	Ijr::FuncDecl *dispatch = nullptr;
	Ijr::FuncDecl *function_decl = nullptr; // return type, for the async callback
	Variant async_callback;                // Callable or Ijr function name, if any
	uint64_t debug_token = 0;
	std::shared_ptr<PendingSignal> pending = std::make_shared<PendingSignal>();
	IjrHostInputBuffer input;
	IjrHostOutputBuffer output;
	std::ostringstream errors;
	bool returned = false;
	std::string result;
	bool finished = false;
};

// Result handle of an async call started by call_future(). The script holds
// the integer id; waiters are awaitables bound to other runs that resume when
// this future completes.
struct IjrFuture {
	bool done = false;
	Variant result;
	std::vector<Ijr::HostAwaitable> waiters;
};

const char *const _ijr_host_prelude = R"IJR(` ==== Ijr++ <-> Godot host bindings, injected by modules/ijr ====
` args[0] is the owner object instance id.
func __ijr_host(op: str, payload: str) -> str:
    printl("__IJR_HOST__" + op + "__" + str(payload.size()) + "__" + payload)
    return __ijr_decode(inputl())

` Single-argument fast path: skips the array + __ijr_fields loop.
func __ijr_host1(op: str, a: str) -> str:
    payload := str(a.size()) + ":" + a
    printl("__IJR_HOST__" + op + "__" + str(payload.size()) + "__" + payload)
    return __ijr_decode(inputl())

` Host answers are comma separated byte codes: inputl() only reads one line,
` this keeps newlines and arbitrary bytes intact.
func __ijr_decode(codes: str) -> str:
    text := ""
    start := 0
    if (codes.size() > 0):
        first := int(codes[0])
        if (first == 61):
            return codes.substr(1, codes.size() - 1)
        if (first == 99):
            start = 1
    for (int i = start; i < codes.size(); i++):
        if (int(codes[i]) == 44):
            if (i > start):
                text.push_back(int(codes.substr(start, i - start)))
            start = i + 1
    if (start < codes.size()):
        text.push_back(int(codes.substr(start, codes.size() - start)))
    return text

func __ijr_next_arg() -> str:
    return __ijr_decode(inputl())

func __ijr_chars(codes: array[int]) -> str:
    text := ""
    for (int i = 0; i < codes.size(); i++):
        text.push_back(codes[i])
    return text

func __ijr_unfields(packed: str) -> array[str]:
    items := []
    pos := 0
    while (pos < packed.size()):
        colon := packed.find(":", pos)
        if (colon < 0):
            break
        count := int(packed.substr(pos, colon - pos))
        items.push_back(packed.substr(colon + 1, count))
        pos = colon + 1 + count
    return items

func __ijr_fields(items: array[str]) -> str:
    packed := ""
    for (int i = 0; i < items.size(); i++):
        packed = packed + str(items[i].size()) + ":" + items[i]
    return packed

` Typed values for engine methods with a Variant parameter (the text boundary
` is untyped otherwise). The bridge strips the marker and builds the Variant.
func vint(value: int) -> str:
    return "::int::" + str(value)

func vfloat(value: float) -> str:
    return "::float::" + str(value)

func vbool(value: bool) -> str:
    return "::bool::" + str(value)

func vstr(value: str) -> str:
    return "::str::" + value

func vstrname(value: str) -> str:
    return "::strname::" + value

func vnull() -> str:
    return "::null::"

func owner_id() -> str:
    return args[0]

func engine_get(name: str) -> str:
    return __ijr_host1("get", name)

` One round trip for several property reads.
func engine_get_many(names: array[str]) -> array[str]:
    all := [str(names.size())]
    for (int i = 0; i < names.size(); i++):
        all.push_back(names[i])
    return __ijr_parse_fields(__ijr_host("get_many", __ijr_fields(all)))

func engine_set(name: str, value: str) -> nothing:
    __ijr_host("set", __ijr_fields([name, value]))

func engine_call(name: str) -> str:
    return __ijr_host1("call", name)

func engine_call1(name: str, a: str) -> str:
    return __ijr_host("call", __ijr_fields([name, a]))

func engine_call2(name: str, a: str, b: str) -> str:
    return __ijr_host("call", __ijr_fields([name, a, b]))

func engine_call_on(target: str, name: str) -> str:
    return __ijr_host("call_on", __ijr_fields([target, name]))

func engine_call_on1(target: str, name: str, a: str) -> str:
    return __ijr_host("call_on", __ijr_fields([target, name, a]))

func engine_name() -> str:
    return engine_call("get_name")

func now_ms() -> int:
    return int(__ijr_host("now_ms", ""))

func debug_stack() -> str:
    return __ijr_host("debug_stack", "")

func debug_members() -> str:
    return __ijr_host("debug_members", "")

func rpc(name: str, values: str...) -> nothing:
    all := [name]
    for (int i = 0; i < values.size(); i++):
        all.push_back(str(values[i]))
    __ijr_host("rpc", __ijr_fields(all))

func rpc_id(peer: int, name: str, values: str...) -> nothing:
    all := [str(peer), name]
    for (int i = 0; i < values.size(); i++):
        all.push_back(str(values[i]))
    __ijr_host("rpc_id", __ijr_fields(all))

func engine_new(class_name: str) -> str:
    return __ijr_host("new", __ijr_fields([class_name]))

func engine_set_on(target: str, name: str, value: str) -> nothing:
    __ijr_host("set_on", __ijr_fields([target, name, value]))

func engine_get_on(target: str, name: str) -> str:
    return __ijr_host("get_on", __ijr_fields([target, name]))

func engine_connect_on(target: str, signal_name: str, callback: str) -> nothing:
    __ijr_host("connect_on", __ijr_fields([target, signal_name, callback]))

func engine_call_on2(target: str, name: str, a: str, b: str) -> str:
    return __ijr_host("call_on", __ijr_fields([target, name, a, b]))

func engine_call_on3(target: str, name: str, a: str, b: str, c: str) -> str:
    return __ijr_host("call_on", __ijr_fields([target, name, a, b, c]))

func engine_call_on4(target: str, name: str, a: str, b: str, c: str, d: str) -> str:
    return __ijr_host("call_on", __ijr_fields([target, name, a, b, c, d]))

func await_signal(target: str, signal_name: str) -> Dyn:
    __ijr_host("await_signal", __ijr_fields([target, signal_name]))
    return __ijr_await

func emit_later(target: str, signal_name: str, int(delay_ms), value: int) -> nothing:
    __ijr_host("emit_later", __ijr_fields([target, signal_name, str(delay_ms), str(value)]))

func await_signal_cb(target: str, signal_name: str, callback: str) -> nothing:
    __ijr_host("await_signal_cb", __ijr_fields([target, signal_name, callback]))

` Async calling convention: run `method` (which may await) and call the Ijr
` function `callback` with its return value when it completes - in a later
` frame if the method suspends. Extra values are the method's arguments.
func call_async(method: str, callback: str, values: str...) -> nothing:
    all := [method, callback]
    for (int i = 0; i < values.size(); i++):
        all.push_back(str(values[i]))
    __ijr_host("call_async", __ijr_fields(all))

` Async result as a handle: start `method` and return a future id. Poll it
` with future_done()/future_result(), or suspend on it with await_future().
func call_future(method: str, values: str...) -> str:
    all := [method]
    for (int i = 0; i < values.size(); i++):
        all.push_back(str(values[i]))
    return __ijr_host("call_future", __ijr_fields(all))

func future_done(f: str) -> bool:
    return __ijr_host("future_done", __ijr_fields([f])) == "true"

func future_result(f: str) -> str:
    return __ijr_host("future_result", __ijr_fields([f]))

func await_future(f: str) -> Dyn:
    if (future_done(f)):
        return future_result(f)
    __ijr_host("await_future", __ijr_fields([f]))
    return __ijr_await

func reload_script() -> nothing:
    __ijr_host("reload", "")

func reload_script_on(target: str) -> nothing:
    __ijr_host("reload_on", __ijr_fields([target]))

func set_script_source(target: str, text: str) -> nothing:
    __ijr_host("set_source", __ijr_fields([target, text]))

func engine_print(text: str) -> nothing:
    __ijr_host("print", __ijr_fields([text]))

func engine_emit(name: str) -> nothing:
    __ijr_host("emit", __ijr_fields([name]))

func engine_emit1(name: str, value: str) -> nothing:
    __ijr_host("emit1", __ijr_fields([name, value]))

func __ijr_emit_signal(name: str, values: str...) -> nothing:
    if (values.size() == 0):
        engine_emit(name)
    else:
        engine_emit1(name, str(values[0]))

func engine_connect(signal_name: str, callback: str) -> nothing:
    __ijr_host("connect", __ijr_fields([signal_name, callback]))

` ==== vector-like values ====
` Godot Vector2/Vector3/Color cross as these classes, so fields like `v.x`
` work in Ijr. Engine call results can be converted with vec2()/vec3()/color().
class Vec2:
    Public float x = 0.0
    Public float y = 0.0

class Vec3:
    Public float x = 0.0
    Public float y = 0.0
    Public float z = 0.0

class Vec4:
    Public float x = 0.0
    Public float y = 0.0
    Public float z = 0.0
    Public float w = 0.0

class Color:
    Public float r = 0.0
    Public float g = 0.0
    Public float b = 0.0
    Public float a = 1.0

func __ijr_vec2(float(x), float(y)) -> Vec2:
    v := Vec2()
    v.x = x
    v.y = y
    return v

func __ijr_vec3(float(x), float(y), float(z)) -> Vec3:
    v := Vec3()
    v.x = x
    v.y = y
    v.z = z
    return v

func __ijr_color(float(r), float(g), float(b), float(a)) -> Color:
    c := Color()
    c.r = r
    c.g = g
    c.b = b
    c.a = a
    return c

class Rect2:
    Public float x = 0.0
    Public float y = 0.0
    Public float w = 0.0
    Public float h = 0.0

class Transform2D:
    Public Vec2 x_axis
    Public Vec2 y_axis
    Public Vec2 origin

class Transform3D:
    Public Vec3 x_axis
    Public Vec3 y_axis
    Public Vec3 z_axis
    Public Vec3 origin

class AABB:
    Public Vec3 position
    Public Vec3 size

class Quaternion:
    Public float x = 0.0
    Public float y = 0.0
    Public float z = 0.0
    Public float w = 1.0

class Basis:
    Public Vec3 x_axis
    Public Vec3 y_axis
    Public Vec3 z_axis

class Plane:
    Public Vec3 normal
    Public float d = 0.0

class Projection:
    Public float xx = 0.0
    Public float xy = 0.0
    Public float xz = 0.0
    Public float xw = 0.0
    Public float yx = 0.0
    Public float yy = 0.0
    Public float yz = 0.0
    Public float yw = 0.0
    Public float zx = 0.0
    Public float zy = 0.0
    Public float zz = 0.0
    Public float zw = 0.0
    Public float wx = 0.0
    Public float wy = 0.0
    Public float wz = 0.0
    Public float ww = 0.0

` ==== opaque values ====
` Dictionary, Callable and RID cannot be expressed as Ijr scalars, so the
` bridge keeps the real Godot value and hands the script a handle.
class Dict:
    Public str handle = ""

class Callable:
    Public str handle = ""

class Rid:
    Public str handle = ""

` Tagged StringName text (Ijr has no StringName value kind).
class StrName:
    Public str name = ""

func __ijr_at(numbers: array[float], int(index)) -> float:
    if (index < numbers.size()):
        return numbers[index]
    return 0.0

` Numbers of any engine text form, ignoring digits glued to names (Vec2, ...
func __ijr_numbers(text: str) -> array[float]:
    numbers := []
    start := -1
    for (int i = 0; i <= text.size(); i++):
        code := 0
        if (i < text.size()):
            code = int(text[i])
        if ((code >= 48 and code <= 57) or code == 45 or code == 46):
            if (start < 0):
                start = i
        else:
            if (start >= 0):
                keep := true
                if (start > 0):
                    before := int(text[start - 1])
                    if ((before >= 65 and before <= 90) or (before >= 97 and before <= 122)):
                        keep = false
                if (keep):
                    numbers.push_back(float(text.substr(start, i - start)))
                start = -1
    return numbers

func quaternion(text: str) -> Quaternion:
    n := __ijr_numbers(text)
    q := Quaternion()
    q.x = __ijr_at(n, 0)
    q.y = __ijr_at(n, 1)
    q.z = __ijr_at(n, 2)
    if (n.size() > 3):
        q.w = n[3]
    return q

func basis(text: str) -> Basis:
    n := __ijr_numbers(text)
    b := Basis()
    b.x_axis = __ijr_vec3(__ijr_at(n, 0), __ijr_at(n, 1), __ijr_at(n, 2))
    b.y_axis = __ijr_vec3(__ijr_at(n, 3), __ijr_at(n, 4), __ijr_at(n, 5))
    b.z_axis = __ijr_vec3(__ijr_at(n, 6), __ijr_at(n, 7), __ijr_at(n, 8))
    return b

func plane(text: str) -> Plane:
    n := __ijr_numbers(text)
    p := Plane()
    p.normal = __ijr_vec3(__ijr_at(n, 0), __ijr_at(n, 1), __ijr_at(n, 2))
    p.d = __ijr_at(n, 3)
    return p

func projection(text: str) -> Projection:
    n := __ijr_numbers(text)
    p := Projection()
    p.xx = __ijr_at(n, 0)
    p.xy = __ijr_at(n, 1)
    p.xz = __ijr_at(n, 2)
    p.xw = __ijr_at(n, 3)
    p.yx = __ijr_at(n, 4)
    p.yy = __ijr_at(n, 5)
    p.yz = __ijr_at(n, 6)
    p.yw = __ijr_at(n, 7)
    p.zx = __ijr_at(n, 8)
    p.zy = __ijr_at(n, 9)
    p.zz = __ijr_at(n, 10)
    p.zw = __ijr_at(n, 11)
    p.wx = __ijr_at(n, 12)
    p.wy = __ijr_at(n, 13)
    p.wz = __ijr_at(n, 14)
    p.ww = __ijr_at(n, 15)
    return p

func rect2(text: str) -> Rect2:
    n := __ijr_numbers(text)
    r := Rect2()
    r.x = __ijr_at(n, 0)
    r.y = __ijr_at(n, 1)
    r.w = __ijr_at(n, 2)
    r.h = __ijr_at(n, 3)
    return r

func transform2d(text: str) -> Transform2D:
    n := __ijr_numbers(text)
    t := Transform2D()
    t.x_axis = __ijr_vec2(__ijr_at(n, 0), __ijr_at(n, 1))
    t.y_axis = __ijr_vec2(__ijr_at(n, 2), __ijr_at(n, 3))
    t.origin = __ijr_vec2(__ijr_at(n, 4), __ijr_at(n, 5))
    return t

func transform3d(text: str) -> Transform3D:
    n := __ijr_numbers(text)
    t := Transform3D()
    t.x_axis = __ijr_vec3(__ijr_at(n, 0), __ijr_at(n, 1), __ijr_at(n, 2))
    t.y_axis = __ijr_vec3(__ijr_at(n, 3), __ijr_at(n, 4), __ijr_at(n, 5))
    t.z_axis = __ijr_vec3(__ijr_at(n, 6), __ijr_at(n, 7), __ijr_at(n, 8))
    t.origin = __ijr_vec3(__ijr_at(n, 9), __ijr_at(n, 10), __ijr_at(n, 11))
    return t

func aabb(text: str) -> AABB:
    n := __ijr_numbers(text)
    box := AABB()
    box.position = __ijr_vec3(__ijr_at(n, 0), __ijr_at(n, 1), __ijr_at(n, 2))
    box.size = __ijr_vec3(__ijr_at(n, 3), __ijr_at(n, 4), __ijr_at(n, 5))
    return box

func __ijr_trim(text: str) -> str:
    start := 0
    while (start < text.size() and int(text[start]) == 32):
        start = start + 1
    stop := text.size()
    while (stop > start and int(text[stop - 1]) == 32):
        stop = stop - 1
    return text.substr(start, stop - start)

func __ijr_split(text: str, int(sep)) -> array[str]:
    parts := []
    start := 0
    for (int i = 0; i < text.size(); i++):
        if (int(text[i]) == sep):
            parts.push_back(text.substr(start, i - start))
            start = i + 1
    parts.push_back(text.substr(start, text.size() - start))
    return parts

func __ijr_number(part: str) -> float:
    text := __ijr_trim(part)
    eq := text.find("=")
    if (eq >= 0):
        text = text.substr(eq + 1, text.size() - eq - 1)
    return float(__ijr_trim(text))

func __ijr_body(text: str, prefix: str) -> str:
    body := __ijr_trim(text)
    if (body.find(prefix) == 0):
        body = body.substr(prefix.size(), body.size() - prefix.size() - 1)
    if (body.find("(") == 0):
        body = body.substr(1, body.size() - 2)
    return body

` ==== array and handle parsing ====
` Decode the C escapes Godot uses when it stringifies a String.
func __ijr_unescape(text: str) -> str:
    result := ""
    for (int i = 0; i < text.size(); i++):
        code := int(text[i])
        if (code == 92 and i + 1 < text.size()):
            i = i + 1
            next := int(text[i])
            if (next == 110):
                result.push_back(10)
            if (next == 116):
                result.push_back(9)
            if (next == 114):
                result.push_back(13)
            if (next == 98):
                result.push_back(8)
            if (next == 102):
                result.push_back(12)
            if (next == 118):
                result.push_back(11)
            if (next == 97):
                result.push_back(7)
            if (next == 34):
                result.push_back(34)
            if (next == 92):
                result.push_back(92)
            if (next != 110 and next != 116 and next != 114 and next != 98 and next != 102 and next != 118 and next != 97 and next != 34 and next != 92):
                result.push_back(92)
                result.push_back(next)
        else:
            result.push_back(code)
    return result

func __ijr_unquote(text: str) -> str:
    t := __ijr_trim(text)
    if (t.size() >= 2):
        if (int(t[0]) == 34 and int(t[t.size() - 1]) == 34):
            t = t.substr(1, t.size() - 2)
    return __ijr_unescape(t)

` Top-level elements of `[a, b, [c, d]]` (quotes and nesting respected).
` A leading `::array::` marker (opaque element types) is accepted.
func __ijr_parse_array(text: str) -> array[str]:
    body := __ijr_trim(text)
    if (body.find("::array::") == 0):
        body = body.substr(9, body.size() - 9)
        body = __ijr_trim(body)
    if (body.size() >= 2):
        if (int(body[0]) == 91 and int(body[body.size() - 1]) == 93):
            body = body.substr(1, body.size() - 2)
    parts := []
    if (__ijr_trim(body) == ""):
        return parts
    depth := 0
    quoted := false
    escaped := false
    start := 0
    for (int i = 0; i <= body.size(); i++):
        code := 0
        if (i < body.size()):
            code = int(body[i])
        if (quoted):
            if (escaped):
                escaped = false
            else:
                if (code == 92):
                    escaped = true
                if (code == 34):
                    quoted = false
        else:
            if (code == 34):
                quoted = true
            if (code == 91 or code == 40 or code == 123):
                depth = depth + 1
            if (code == 93 or code == 41 or code == 125):
                depth = depth - 1
        if (i == body.size() or (quoted == false and depth == 0 and code == 44)):
            parts.push_back(__ijr_trim(body.substr(start, i - start)))
            start = i + 1
    return parts

func __ijr_parse_str_array(text: str) -> array[str]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(__ijr_unquote(parts[i]))
    return items

func __ijr_parse_int_array(text: str) -> array[int]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(int(__ijr_unquote(parts[i])))
    return items

func __ijr_parse_float_array(text: str) -> array[float]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(float(__ijr_unquote(parts[i])))
    return items

func __ijr_parse_vec2_array(text: str) -> array[Vec2]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(vec2(parts[i]))
    return items

func __ijr_parse_vec3_array(text: str) -> array[Vec3]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(vec3(parts[i]))
    return items

func __ijr_parse_color_array(text: str) -> array[Color]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(color(parts[i]))
    return items

func __ijr_parse_vec4_array(text: str) -> array[Vec4]:
    parts := __ijr_parse_array(text)
    items := []
    for (int i = 0; i < parts.size(); i++):
        items.push_back(vec4(parts[i]))
    return items

` Decode `<len>:<bytes>` fields (the inverse of __ijr_fields).
func __ijr_parse_fields(text: str) -> array[str]:
    items := []
    pos := 0
    while (pos < text.size()):
        colon := text.find(":", pos)
        if (colon < 0):
            break
        count := int(text.substr(pos, colon - pos))
        items.push_back(text.substr(colon + 1, count))
        pos = colon + 1 + count
    return items

` Extract the number from `Type(handle=N)` (a bare number is accepted too).
func __ijr_handle(text: str) -> str:
    t := __ijr_trim(text)
    at := t.find("handle=")
    if (at >= 0):
        t = t.substr(at + 7, t.size() - at - 7)
    digits := ""
    for (int i = 0; i < t.size(); i++):
        c := int(t[i])
        if (c >= 48 and c <= 57):
            digits = digits + t[i]
        else:
            if (digits != ""):
                return digits
    return digits

func __ijr_dict(text: str) -> Dict:
    d := Dict()
    d.handle = __ijr_handle(text)
    return d

func __ijr_callable(text: str) -> Callable:
    c := Callable()
    c.handle = __ijr_handle(text)
    return c

func __ijr_rid(text: str) -> Rid:
    r := Rid()
    r.handle = __ijr_handle(text)
    return r

func strname(text: str) -> StrName:
    s := StrName()
    s.name = text
    if (text.find("::strname::") == 0):
        s.name = text.substr(11, text.size() - 11)
    return s

` Untyped (Dyn) argument: restore the runtime type the bridge encoded.
func __ijr_variant(text: str) -> Dyn:
    if (text.find("::int::") == 0):
        return int(text.substr(7, text.size() - 7))
    if (text.find("::float::") == 0):
        return float(text.substr(9, text.size() - 9))
    if (text.find("::bool::") == 0):
        return text.substr(8, text.size() - 8) == "true"
    if (text.find("::str::") == 0):
        return text.substr(7, text.size() - 7)
    if (text.find("::strname::") == 0):
        return text.substr(11, text.size() - 11)
    if (text == "::null::"):
        return null
    if (text.find("::array::") == 0):
        return __ijr_parse_array(text)
    if (text.find("Vec2(") == 0):
        return vec2(text)
    if (text.find("Vec3(") == 0):
        return vec3(text)
    if (text.find("Vec4(") == 0):
        return vec4(text)
    if (text.find("Color(") == 0):
        return color(text)
    if (text.find("Dict(handle=") == 0):
        return __ijr_dict(text)
    if (text.find("Callable(handle=") == 0):
        return __ijr_callable(text)
    if (text.find("RID(handle=") == 0):
        return __ijr_rid(text)
    return text

` ==== Dictionary handles ====
func dict_new() -> Dict:
    d := Dict()
    d.handle = __ijr_host("dict_new", "")
    return d

func dict_get(d: Dict, key: str) -> str:
    return __ijr_host("dict_get", __ijr_fields([d.handle, key]))

func dict_get_int(d: Dict, key: str) -> int:
    return int(dict_get(d, key))

func dict_get_float(d: Dict, key: str) -> float:
    return float(dict_get(d, key))

func dict_get_or(d: Dict, key: str, fallback: str) -> str:
    if (dict_has(d, key)):
        return dict_get(d, key)
    return fallback

func dict_set(d: Dict, key: str, value: str) -> nothing:
    __ijr_host("dict_set", __ijr_fields([d.handle, key, value]))

func dict_has(d: Dict, key: str) -> bool:
    return __ijr_host("dict_has", __ijr_fields([d.handle, key])) == "true"

func dict_keys(d: Dict) -> array[str]:
    return __ijr_parse_fields(__ijr_host("dict_keys", __ijr_fields([d.handle])))

func dict_values(d: Dict) -> array[str]:
    return __ijr_parse_fields(__ijr_host("dict_values", __ijr_fields([d.handle])))

func dict_size(d: Dict) -> int:
    return int(__ijr_host("dict_size", __ijr_fields([d.handle])))

func dict_erase(d: Dict, key: str) -> nothing:
    __ijr_host("dict_erase", __ijr_fields([d.handle, key]))

func dict_clear(d: Dict) -> nothing:
    __ijr_host("dict_clear", __ijr_fields([d.handle]))

` Int-key conveniences: keys are converted from their typed text form, so
` dict_get(d, vint(3)) addresses the int key 3 as well.
func dict_get_int_key(d: Dict, int(key)) -> str:
    return dict_get(d, vint(key))

func dict_get_int_key_value(d: Dict, int(key)) -> int:
    return int(dict_get(d, vint(key)))

func dict_set_int_key(d: Dict, int(key), value: str) -> nothing:
    dict_set(d, vint(key), value)

func dict_has_int_key(d: Dict, int(key)) -> bool:
    return dict_has(d, vint(key))

func dict_erase_int_key(d: Dict, int(key)) -> nothing:
    dict_erase(d, vint(key))

` ==== Callable handles ====
func make_callable(target: str, method: str) -> Callable:
    c := Callable()
    c.handle = __ijr_host("make_callable", __ijr_fields([target, method]))
    return c

func callable_valid(c: Callable) -> bool:
    return __ijr_host("callable_valid", __ijr_fields([c.handle])) == "true"

func call_callable(c: Callable, values: str...) -> str:
    all := [c.handle]
    for (int i = 0; i < values.size(); i++):
        all.push_back(str(values[i]))
    return __ijr_host("call_callable", __ijr_fields(all))

func vec2(text: str) -> Vec2:
    parts := __ijr_split(__ijr_body(text, "Vec2("), 44)
    v := Vec2()
    if (parts.size() > 0):
        v.x = __ijr_number(parts[0])
    if (parts.size() > 1):
        v.y = __ijr_number(parts[1])
    return v

func vec3(text: str) -> Vec3:
    parts := __ijr_split(__ijr_body(text, "Vec3("), 44)
    v := Vec3()
    if (parts.size() > 0):
        v.x = __ijr_number(parts[0])
    if (parts.size() > 1):
        v.y = __ijr_number(parts[1])
    if (parts.size() > 2):
        v.z = __ijr_number(parts[2])
    return v

func vec4(text: str) -> Vec4:
    parts := __ijr_split(__ijr_body(text, "Vec4("), 44)
    v := Vec4()
    for (int i = 0; i < parts.size(); i++):
        part := __ijr_trim(parts[i])
        eq := part.find("=")
        key := ""
        number := 0.0
        if (eq >= 0):
            key = part.substr(0, eq)
            number = float(part.substr(eq + 1, part.size() - eq - 1))
        else:
            number = float(part)
        if (key == "x" or (key == "" and i == 0)):
            v.x = number
        if (key == "y" or (key == "" and i == 1)):
            v.y = number
        if (key == "z" or (key == "" and i == 2)):
            v.z = number
        if (key == "w" or (key == "" and i == 3)):
            v.w = number
    return v

func color(text: str) -> Color:
    parts := __ijr_split(__ijr_body(text, "Color("), 44)
    c := Color()
    for (int i = 0; i < parts.size(); i++):
        part := __ijr_trim(parts[i])
        eq := part.find("=")
        key := ""
        number := 0.0
        if (eq >= 0):
            key := part.substr(0, eq)
            number = float(part.substr(eq + 1, part.size() - eq - 1))
        else:
            number = float(part)
        if (key == "r" or (key == "" and i == 0)):
            c.r = number
        if (key == "g" or (key == "" and i == 1)):
            c.g = number
        if (key == "b" or (key == "" and i == 2)):
            c.b = number
        if (key == "a" or (key == "" and i == 3)):
            c.a = number
    return c

` Typed engine reads: convert an engine_call result to a vector object.
func engine_vec2(name: str) -> Vec2:
    return vec2(engine_call(name))

func engine_vec3(name: str) -> Vec3:
    return vec3(engine_call(name))

func engine_vec4(name: str) -> Vec4:
    return vec4(engine_call(name))

func engine_color(name: str) -> Color:
    return color(engine_call(name))

` Base class of script classes: makes engine helpers available on self.
Public class __IjrEngine():
    Public func get_name(child: self) -> str:
        return engine_call("get_name")
    Public func get_prop(child: self, name: str) -> str:
        return engine_get(name)
    Public func set_prop(child: self, name: str, value: str) -> nothing:
        engine_set(name, value)
    Public func call_method(child: self, name: str) -> str:
        return engine_call(name)
    Public func call_method1(child: self, name: str, a: str) -> str:
        return engine_call1(name, a)
    Public func call_method2(child: self, name: str, a: str, b: str) -> str:
        return engine_call2(name, a, b)
    Public func emit_signal(child: self, name: str) -> nothing:
        engine_emit(name)
    Public func emit_signal1(child: self, name: str, value: str) -> nothing:
        engine_emit1(name, value)
    Public func connect(child: self, signal_name: str, callback: str) -> nothing:
        engine_connect(signal_name, callback)
)IJR";

String IjrInterpreterBridge::get_prelude_source() {
	return String::utf8(_ijr_host_prelude);
}


IjrInterpreterBridge::IjrInterpreterBridge(Object *p_owner, const Ref<IjrScript> &p_script, Ijr::Program *p_program) :
		owner(p_owner), program(p_program) {
	interpreter = std::make_unique<Ijr::Interpreter>();
	await_runtime = std::make_unique<HostAwaitRuntime>();
	// The host event-loop turn: completes the pending host awaitable when a
	// signal has fired.
	interpreter->add_host_source([this]() { _poll_host_source(); });
	// Per-line hook for breakpoints and stepping. It reads the debugger state
	// lazily, so it is cheap when no debugger is attached.
	interpreter->setPauseHook([this](const Ijr::FrameInfo &p_info) { _on_pause(p_info); });
	for (const KeyValue<StringName, IjrScript::FunctionInfo> &entry : p_script->get_functions()) {
		Function function;
		function.decl = entry.value.decl;
		function.class_method = entry.value.class_method;
		function.is_static = entry.value.is_static;
		function.class_name = entry.value.class_name;
		function.line = entry.value.line;
		function.source_path = entry.value.source_path;
		functions[entry.key] = function;
	}
}

IjrInterpreterBridge::~IjrInterpreterBridge() {
	_disconnect_pump();
	for (const std::shared_ptr<IjrCoopCall> &call : coop_calls) {
		_uninstall_dispatch(call->dispatch);
		if (call->run.valid()) {
			call->run.close(); // unwinds a suspended fiber while its buffers live
		}
	}
	coop_calls.clear();
}

void IjrInterpreterBridge::reload(Ijr::Program *p_program, const HashMap<StringName, IjrScript::FunctionInfo> &p_functions) {
	program = p_program;
	functions.clear();
	for (const KeyValue<StringName, IjrScript::FunctionInfo> &entry : p_functions) {
		Function function;
		function.decl = entry.value.decl;
		function.class_method = entry.value.class_method;
		function.is_static = entry.value.is_static;
		function.class_name = entry.value.class_name;
		function.line = entry.value.line;
		function.source_path = entry.value.source_path;
		functions[entry.key] = function;
	}
	// Parsed entry points refer to the old program's declarations.
	dispatch_cache.clear();
	dispatch_index.clear();
}

StringName IjrInterpreterBridge::debug_class_for_function(const StringName &p_function) const {
	HashMap<StringName, Function>::ConstIterator entry = functions.find(p_function);
	return entry ? entry->value.class_name : StringName();
}

// Builds (once) the dispatch entry point for a function called with
// `p_argcount` arguments. Arguments are not embedded in the code: the
// generated call reads them from the input stream, so the parsed AST can be
// reused for every call with the same shape.
Ijr::FuncDecl *IjrInterpreterBridge::_get_dispatch(const StringName &p_key, const Function &p_function, int p_argcount) {
	HashMap<StringName, Ijr::FuncDecl *>::Iterator cached = dispatch_index.find(p_key);
	if (cached) {
		return cached->value;
	}

	String callee;
	if (p_function.class_method) {
		callee = p_function.is_static ? String(p_function.class_name) + "::" + String(p_key).get_slicec(':', 0) : "__ijr_self_" + String(p_function.class_name) + "()." + String(p_key).get_slicec(':', 0);
	} else {
		callee = String(p_key).get_slicec(':', 0);
	}

	// One source line per argument the generated call consumes.
	String source = "func main() -> int:\n";
	source += "    __ijr_ret := " + callee + "(";
	int slot = 0;
	for (const Ijr::ParamNode &param : p_function.decl->params) {
		if (param.kind == Ijr::ParamKind::Self) {
			continue;
		}
		int count = param.kind == Ijr::ParamKind::Grouped ? (int)param.group.size() : param.is_variadic ? p_argcount - slot : 1;
		for (int i = 0; i < count && slot < p_argcount; i++, slot++) {
			if (slot > 0) {
				source += ", ";
			}
			source += _arg_expression(param.type);
		}
		if (param.is_variadic) {
			break;
		}
	}
	source += ")\n";
	source += "    __ijr_txt := str(__ijr_ret)\n";
	source += "    printl(\"__IJR_RET__\" + str(__ijr_txt.size()) + \"__\" + __ijr_txt)\n";
	source += "    return 0\n";

	std::unique_ptr<Ijr::Program> scratch;
	try {
		Lexer lexer(_ss(source));
		std::vector<Token> tokens = lexer.tokenize();
		Parser parser(std::move(tokens));
		scratch = parser.parse_program();
	} catch (const std::exception &e) {
		ERR_PRINT(vformat("Ijr: cannot compile dispatch code: %s", e.what()));
		return nullptr;
	} catch (...) {
		ERR_PRINT("Ijr: cannot compile dispatch code.");
		return nullptr;
	}

	for (std::unique_ptr<Ijr::FuncDecl> &func : scratch->free_funcs) {
		if (func->name == "main") {
			Ijr::FuncDecl *entry = func.get();
			dispatch_cache.push_back(std::move(func));
			dispatch_index[p_key] = entry;
			return entry;
		}
	}
	return nullptr;
}

void IjrInterpreterBridge::_install_dispatch(Ijr::FuncDecl *p_entry) {
	// A cooperative run keeps its entry installed while suspended, and a
	// nested call may ask for the same entry: count users instead of moving it.
	HashMap<Ijr::FuncDecl *, int>::Iterator ref = dispatch_refs.find(p_entry);
	if (ref) {
		ref->value++;
		return;
	}
	for (size_t i = 0; i < dispatch_cache.size(); i++) {
		if (dispatch_cache[i].get() == p_entry) {
			program->free_funcs.push_back(std::move(dispatch_cache[i]));
			dispatch_cache.erase(dispatch_cache.begin() + i);
			dispatch_refs[p_entry] = 1;
			return;
		}
	}
}

void IjrInterpreterBridge::_uninstall_dispatch(Ijr::FuncDecl *p_entry) {
	HashMap<Ijr::FuncDecl *, int>::Iterator ref = dispatch_refs.find(p_entry);
	if (!ref) {
		return;
	}
	if (--ref->value > 0) {
		return;
	}
	dispatch_refs.remove(ref);
	for (size_t i = program->free_funcs.size(); i > 0; i--) {
		if (program->free_funcs[i - 1].get() == p_entry) {
			dispatch_cache.push_back(std::move(program->free_funcs[i - 1]));
			program->free_funcs.erase(program->free_funcs.begin() + (i - 1));
			return;
		}
	}
}

// --- value marshalling -----------------------------------------------------

// "Color(r=1, g=0, b=0, a=1)" or "(1, 0, 0, 1)".
static Color _parse_color(const String &p_text) {
	Color color;
	String body = p_text.strip_edges();
	const int open = body.find("(");
	const int close = body.rfind(")");
	if (open >= 0 && close > open) {
		body = body.substr(open + 1, close - open - 1);
	}
	int index = 0;
	for (const String &part : body.split(",")) {
		String piece = part.strip_edges();
		String key;
		const int eq = piece.find("=");
		if (eq >= 0) {
			key = piece.substr(0, eq).strip_edges();
			piece = piece.substr(eq + 1).strip_edges();
		}
		const double number = piece.to_float();
		if (key == "r") {
			color.r = number;
		} else if (key == "g") {
			color.g = number;
		} else if (key == "b") {
			color.b = number;
		} else if (key == "a") {
			color.a = number;
		} else if (index == 0) {
			color.r = number;
		} else if (index == 1) {
			color.g = number;
		} else if (index == 2) {
			color.b = number;
		} else if (index == 3) {
			color.a = number;
		}
		index++;
	}
	return color;
}

// Numbers of any engine text form, in order: "(1, 2)", "Vec2(x=1, y=2)",
// "[P: (0, 0), S: (100, 100)]". Digits glued to letters (Transform2D, Vec2)
// are part of a name, not numbers.
static Vector<double> _parse_numbers(const String &p_text) {
	Vector<double> numbers;
	const int length = p_text.length();
	int i = 0;
	while (i < length) {
		const char32_t c = p_text[i];
		const bool starts_number = (c >= '0' && c <= '9') || c == '-' || c == '+' || (c == '.' && i + 1 < length && p_text[i + 1] >= '0' && p_text[i + 1] <= '9');
		const bool after_letter = i > 0 && ((p_text[i - 1] >= 'a' && p_text[i - 1] <= 'z') || (p_text[i - 1] >= 'A' && p_text[i - 1] <= 'Z'));
		if (!starts_number || after_letter) {
			i++;
			continue;
		}
		const int start = i;
		i++;
		while (i < length) {
			const char32_t d = p_text[i];
			const bool part = (d >= '0' && d <= '9') || d == '.' || ((d == '-' || d == '+') && (p_text[i - 1] == 'e' || p_text[i - 1] == 'E')) || ((d == 'e' || d == 'E') && i + 1 < length);
			if (!part) {
				break;
			}
			i++;
		}
		// A run followed by a letter is a name fragment ("2D").
		const bool before_letter = i < length && ((p_text[i] >= 'a' && p_text[i] <= 'z') || (p_text[i] >= 'A' && p_text[i] <= 'Z'));
		if (!before_letter) {
			numbers.push_back(p_text.substr(start, i - start).to_float());
		}
	}
	return numbers;
}

// First number after "<name>=" in an object text ("Rect2(h=1, w=2, ...)").
static double _named_number(const String &p_text, const String &p_name) {
	const int pos = p_text.find(p_name + "=");
	if (pos < 0) {
		return 0.0;
	}
	const int start = pos + p_name.length() + 1;
	int end = p_text.find(",", start);
	if (end < 0) {
		end = p_text.find(")", start);
	}
	if (end < 0) {
		end = p_text.length();
	}
	const Vector<double> numbers = _parse_numbers(p_text.substr(start, end - start));
	return numbers.is_empty() ? 0.0 : (double)numbers[0];
}

static Vector2 _named_vec2(const String &p_text, const String &p_name) {
	const Vector<double> numbers = _parse_numbers(p_text.substr(p_text.find(p_name + "=") >= 0 ? p_text.find(p_name + "=") : 0, 96));
	return Vector2(numbers.size() > 0 ? numbers[0] : 0.0, numbers.size() > 1 ? numbers[1] : 0.0);
}

static Vector3 _named_vec3(const String &p_text, const String &p_name) {
	const Vector<double> numbers = _parse_numbers(p_text.substr(p_text.find(p_name + "=") >= 0 ? p_text.find(p_name + "=") : 0, 128));
	return Vector3(numbers.size() > 0 ? numbers[0] : 0.0, numbers.size() > 1 ? numbers[1] : 0.0, numbers.size() > 2 ? numbers[2] : 0.0);
}

// Text -> built-in Variant. Handles both the C++ String() forms
// ("[P: (0, 0), S: (100, 100)]") and the Ijr object forms
// ("Rect2(h=1, w=2, x=3, y=4)", fields in alphabetical order).
static Variant _parse_builtin_text(const String &p_text, Variant::Type p_type) {
	const Vector<double> n = _parse_numbers(p_text);
	auto at = [&n](int p_index) { return p_index < n.size() ? (double)n[p_index] : 0.0; };

	switch (p_type) {
		case Variant::VECTOR2:
			return Vector2(at(0), at(1));
		case Variant::VECTOR3:
			return Vector3(at(0), at(1), at(2));
		case Variant::VECTOR4:
			if (p_text.contains("x=")) {
				return Vector4(_named_number(p_text, "x"), _named_number(p_text, "y"), _named_number(p_text, "z"), _named_number(p_text, "w"));
			}
			return Vector4(at(0), at(1), at(2), at(3));
		case Variant::VECTOR4I:
			if (p_text.contains("x=")) {
				return Vector4i((int)_named_number(p_text, "x"), (int)_named_number(p_text, "y"), (int)_named_number(p_text, "z"), (int)_named_number(p_text, "w"));
			}
			return Vector4i((int)at(0), (int)at(1), (int)at(2), (int)at(3));
		case Variant::COLOR:
			return _parse_color(p_text);
		case Variant::RECT2: {
			if (p_text.contains("x=")) {
				return Rect2(_named_number(p_text, "x"), _named_number(p_text, "y"), _named_number(p_text, "w"), _named_number(p_text, "h"));
			}
			return Rect2(at(0), at(1), at(2), at(3));
		}
		case Variant::RECT2I: {
			if (p_text.contains("x=")) {
				return Rect2i(_named_number(p_text, "x"), _named_number(p_text, "y"), _named_number(p_text, "w"), _named_number(p_text, "h"));
			}
			return Rect2i(at(0), at(1), at(2), at(3));
		}
		case Variant::AABB: {
			if (p_text.contains("position=")) {
				return AABB(_named_vec3(p_text, "position"), _named_vec3(p_text, "size"));
			}
			return AABB(Vector3(at(0), at(1), at(2)), Vector3(at(3), at(4), at(5)));
		}
		case Variant::QUATERNION:
			if (p_text.contains("x=")) {
				return Quaternion(_named_number(p_text, "x"), _named_number(p_text, "y"), _named_number(p_text, "z"), _named_number(p_text, "w"));
			}
			return Quaternion(at(0), at(1), at(2), at(3));
		case Variant::BASIS:
			return Basis(Vector3(at(0), at(1), at(2)), Vector3(at(3), at(4), at(5)), Vector3(at(6), at(7), at(8)));
		case Variant::PLANE: {
			if (p_text.contains("normal=")) {
				return Plane(_named_vec3(p_text, "normal"), _named_number(p_text, "d"));
			}
			return Plane(Vector3(at(0), at(1), at(2)), at(3));
		}
		case Variant::PROJECTION: {
			if (p_text.contains("xx=")) {
				return Projection(_named_number(p_text, "xx"), _named_number(p_text, "xy"), _named_number(p_text, "xz"), _named_number(p_text, "xw"),
						_named_number(p_text, "yx"), _named_number(p_text, "yy"), _named_number(p_text, "yz"), _named_number(p_text, "yw"),
						_named_number(p_text, "zx"), _named_number(p_text, "zy"), _named_number(p_text, "zz"), _named_number(p_text, "zw"),
						_named_number(p_text, "wx"), _named_number(p_text, "wy"), _named_number(p_text, "wz"), _named_number(p_text, "ww"));
			}
			return Projection(at(0), at(1), at(2), at(3), at(4), at(5), at(6), at(7), at(8), at(9), at(10), at(11), at(12), at(13), at(14), at(15));
		}
		case Variant::TRANSFORM2D: {
			if (p_text.contains("x_axis=")) {
				return Transform2D(_named_vec2(p_text, "x_axis"), _named_vec2(p_text, "y_axis"), _named_vec2(p_text, "origin"));
			}
			return Transform2D(Vector2(at(0), at(1)), Vector2(at(2), at(3)), Vector2(at(4), at(5)));
		}
		case Variant::TRANSFORM3D: {
			if (p_text.contains("x_axis=")) {
				return Transform3D(Basis(_named_vec3(p_text, "x_axis"), _named_vec3(p_text, "y_axis"), _named_vec3(p_text, "z_axis")), _named_vec3(p_text, "origin"));
			}
			return Transform3D(Basis(Vector3(at(0), at(1), at(2)), Vector3(at(3), at(4), at(5)), Vector3(at(6), at(7), at(8))), Vector3(at(9), at(10), at(11)));
		}
		default:
			return Variant();
	}
}

// Godot Variant -> text handed to the Ijr side (plain scalar/vector form).
static String _variant_to_text_basic(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::NIL:
			return "null";
		case Variant::BOOL:
			return p_value.operator bool() ? "true" : "false";
		case Variant::INT:
			return itos((int64_t)p_value);
		case Variant::FLOAT:
			return String::num((double)p_value, 6);
		case Variant::STRING:
			return p_value;
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::OBJECT: {
			Object *object = p_value;
			if (!object) {
				return String();
			}
			// Objects received over RPC arrive as an id placeholder (or a
			// decoded copy); hand the script a stable instance-id handle.
			if (EncodedObjectAsID *encoded = Object::cast_to<EncodedObjectAsID>(object)) {
				return String::num_uint64((uint64_t)encoded->get_object_id());
			}
			return String::num_uint64((uint64_t)object->get_instance_id());
		}
		default:
			return String(p_value);
	}
}

// Extract the id from `Type(handle=N)` (also accepts a bare number).
static int _parse_handle_id(const String &p_text) {
	const int at = p_text.find("handle=");
	String number = at >= 0 ? p_text.substr(at + 7) : p_text;
	String digits;
	for (int i = 0; i < number.length(); i++) {
		const char32_t c = number[i];
		if (c < '0' || c > '9') {
			break;
		}
		digits += c;
	}
	return digits.is_empty() ? -1 : digits.to_int();
}

int IjrInterpreterBridge::_store_handle(const Variant &p_value) {
	const int id = next_value_handle++;
	value_handles[id] = p_value;
	return id;
}

const Variant *IjrInterpreterBridge::_value_handle(const String &p_text) const {
	const int id = _parse_handle_id(p_text);
	std::map<int, Variant>::const_iterator it = value_handles.find(id);
	return it == value_handles.end() ? nullptr : &it->second;
}

// Does this value (or an element of a nested Array) need a handle?
static bool _has_opaque_value(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::DICTIONARY:
		case Variant::CALLABLE:
		case Variant::RID:
			return true;
		case Variant::ARRAY: {
			const Array array = p_value;
			for (int i = 0; i < array.size(); i++) {
				if (_has_opaque_value(array[i])) {
					return true;
				}
			}
			return false;
		}
		default:
			return false;
	}
}

// Member form: opaque types become handles.
String IjrInterpreterBridge::_variant_to_text(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::DICTIONARY:
			return vformat("Dict(handle=%d)", _store_handle(p_value));
		case Variant::CALLABLE:
			return vformat("Callable(handle=%d)", _store_handle(p_value));
		case Variant::RID:
			return vformat("RID(handle=%d)", _store_handle(p_value));
		case Variant::ARRAY: {
			// Keep the plain `[a, b]` shape for basic elements (existing
			// scripts parse it as text); only mark arrays that carry opaque
			// values so their elements can be rebuilt as handles.
			if (!_has_opaque_value(p_value)) {
				return _variant_to_text_basic(p_value);
			}
			const Array array = p_value;
			String out = "::array::[";
			for (int i = 0; i < array.size(); i++) {
				if (i > 0) {
					out += ", ";
				}
				const Variant &element = array[i];
				if (element.get_type() == Variant::STRING || element.get_type() == Variant::STRING_NAME) {
					// Quote strings so commas/brackets inside them do not
					// change the element split.
					const String text = String(element).replace("\\", "\\\\").replace("\"", "\\\"");
					out += "\"" + text + "\"";
				} else {
					out += _variant_to_text(element);
				}
			}
			return out + "]";
		}
		default:
			return _variant_to_text_basic(p_value);
	}
}

// Untyped parameter: keep the runtime type with a marker the prelude decodes.
String IjrInterpreterBridge::_variant_to_text_typed(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::NIL:
			return "::null::";
		case Variant::BOOL:
			return String("::bool::") + (p_value.operator bool() ? "true" : "false");
		case Variant::INT:
			return "::int::" + itos((int64_t)p_value);
		case Variant::FLOAT:
			return "::float::" + String::num((double)p_value, 6);
		case Variant::STRING:
			return "::str::" + String(p_value);
		case Variant::STRING_NAME:
			return "::strname::" + String(p_value);
		case Variant::VECTOR2: {
			const Vector2 v = p_value;
			return "Vec2(x=" + String::num(v.x, 6) + ", y=" + String::num(v.y, 6) + ")";
		}
		case Variant::VECTOR3: {
			const Vector3 v = p_value;
			return "Vec3(x=" + String::num(v.x, 6) + ", y=" + String::num(v.y, 6) + ", z=" + String::num(v.z, 6) + ")";
		}
		case Variant::VECTOR4: {
			const Vector4 v = p_value;
			return "Vec4(w=" + String::num(v.w, 6) + ", x=" + String::num(v.x, 6) + ", y=" + String::num(v.y, 6) + ", z=" + String::num(v.z, 6) + ")";
		}
		case Variant::COLOR: {
			const Color c = p_value;
			return "Color(a=" + String::num(c.a, 6) + ", b=" + String::num(c.b, 6) + ", g=" + String::num(c.g, 6) + ", r=" + String::num(c.r, 6) + ")";
		}
		default:
			return _variant_to_text(p_value);
	}
}

String IjrInterpreterBridge::_arg_text(const Variant &p_value, const Ijr::TypeNode &p_type) {
	const String name = p_type.names.empty() ? String() : String::utf8(p_type.names[0].c_str());
	if (name.is_empty() || name == "Dyn" || name == "Any" || name == "Variant") {
		return _variant_to_text_typed(p_value);
	}
	return _variant_to_text(p_value);
}

Object *IjrInterpreterBridge::_resolve_handle(const std::string &p_handle) const {
	if (p_handle.empty() || p_handle == "self" || p_handle == "owner") {
		return owner;
	}
	if (p_handle == "0") {
		return nullptr;
	}
	const ObjectID id((uint64_t)std::strtoull(p_handle.c_str(), nullptr, 10));
	return ObjectDB::get_instance(id);
}

// Split `[a, b, [c, d]]` into its top-level elements (quotes and nested
// brackets are respected). The brackets themselves are dropped.
static Array _parse_array_text(const String &p_text);
static Vector<String> _split_text_elements(const String &p_text) {
	Vector<String> out;
	String text = p_text.strip_edges();
	if (text.begins_with("[") && text.ends_with("]")) {
		text = text.substr(1, text.length() - 2);
	}
	if (text.strip_edges().is_empty()) {
		return out;
	}
	int depth = 0;
	bool quoted = false;
	bool escaped = false;
	int start = 0;
	for (int i = 0; i <= text.length(); i++) {
		const char32_t c = i < text.length() ? text[i] : 0;
		if (quoted) {
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				quoted = false;
			}
		} else if (c == '"') {
			quoted = true;
		} else if (c == '[' || c == '(' || c == '{') {
			depth++;
		} else if (c == ']' || c == ')' || c == '}') {
			depth--;
		}
		if (i == text.length() || (!quoted && depth == 0 && c == ',')) {
			out.push_back(text.substr(start, i - start).strip_edges());
			start = i + 1;
		}
	}
	return out;
}

static String _unquote_text(const String &p_text) {
	String text = p_text.strip_edges();
	if (text.length() >= 2 && text.begins_with("\"") && text.ends_with("\"")) {
		text = text.substr(1, text.length() - 2);
	}
	// Godot stringifies strings with C escapes (c_escape), so decode them.
	String out;
	for (int i = 0; i < text.length(); i++) {
		const char32_t c = text[i];
		if (c != '\\' || i + 1 >= text.length()) {
			out += c;
			continue;
		}
		const char32_t next = text[++i];
		switch (next) {
			case 'n':
				out += '\n';
				break;
			case 't':
				out += '\t';
				break;
			case 'r':
				out += '\r';
				break;
			case 'b':
				out += '\b';
				break;
			case 'f':
				out += '\f';
				break;
			case 'v':
				out += '\v';
				break;
			case 'a':
				out += '\a';
				break;
			case '"':
				out += '"';
				break;
			case '\\':
				out += '\\';
				break;
			default:
				out += '\\';
				out += next;
				break;
		}
	}
	return out;
}

// Text from Ijr -> Variant, converted to the declared type when known.
Variant IjrInterpreterBridge::_text_to_variant(const String &p_text, Variant::Type p_type) const {
	switch (p_type) {
		case Variant::NIL:
			// Untyped (Variant) parameter: keep the text, only an explicit
			// "null" becomes nil (set_meta() would erase on nil). The vint/
			// vfloat/vbool/vstr/vnull prelude helpers add an explicit type,
			// and opaque values cross as resolvable handles.
			if (p_text == "null") {
				return Variant();
			}
			if (p_text.begins_with("::int::")) {
				return p_text.substr(7).to_int();
			}
			if (p_text.begins_with("::float::")) {
				return p_text.substr(9).to_float();
			}
			if (p_text.begins_with("::bool::")) {
				return p_text.substr(8) == "true";
			}
			if (p_text.begins_with("::str::")) {
				return p_text.substr(7);
			}
			if (p_text.begins_with("::strname::")) {
				return StringName(p_text.substr(11));
			}
			if (p_text == "::null::") {
				return Variant();
			}
			if (p_text.begins_with("Dict(handle=") || p_text.begins_with("Callable(handle=") || p_text.begins_with("RID(handle=")) {
				const Variant *value = _value_handle(p_text);
				if (value) {
					return *value;
				}
			}
			// Ijr object text is structured enough to infer the Godot type;
			// bare numbers/strings/bools stay text (indistinguishable).
			if (p_text.begins_with("::array::")) {
				return _text_to_variant(p_text, Variant::ARRAY);
			}
			if (p_text.begins_with("Vec2(")) {
				return _parse_builtin_text(p_text, Variant::VECTOR2);
			}
			if (p_text.begins_with("Vec3(")) {
				return _parse_builtin_text(p_text, Variant::VECTOR3);
			}
			if (p_text.begins_with("Color(")) {
				return _parse_builtin_text(p_text, Variant::COLOR);
			}
			if (p_text.begins_with("Rect2(")) {
				return _parse_builtin_text(p_text, Variant::RECT2);
			}
			if (p_text.begins_with("AABB(")) {
				return _parse_builtin_text(p_text, Variant::AABB);
			}
			if (p_text.begins_with("Quaternion(")) {
				return _parse_builtin_text(p_text, Variant::QUATERNION);
			}
			if (p_text.begins_with("Basis(")) {
				return _parse_builtin_text(p_text, Variant::BASIS);
			}
			if (p_text.begins_with("Plane(")) {
				return _parse_builtin_text(p_text, Variant::PLANE);
			}
			if (p_text.begins_with("Projection(")) {
				return _parse_builtin_text(p_text, Variant::PROJECTION);
			}
			return Variant(p_text);
		case Variant::BOOL:
			return p_text == "true" || p_text == "1";
		case Variant::INT:
			return p_text.to_int();
		case Variant::FLOAT:
			return p_text.to_float();
		case Variant::STRING:
			return p_text;
		case Variant::STRING_NAME:
			return StringName(p_text);
		case Variant::NODE_PATH:
			return NodePath(p_text);
		case Variant::OBJECT: {
			Object *object = _resolve_handle(_ss(p_text));
			if (!object) {
				return Variant();
			}
			return Variant(object);
		}
		case Variant::DICTIONARY:
		case Variant::CALLABLE:
		case Variant::RID: {
			const Variant *value = _value_handle(p_text);
			return value ? *value : Variant();
		}
		case Variant::ARRAY: {
			// `::array::[...]` marks elements that may be handles/typed text;
			// the plain form keeps the historical raw-text elements.
			if (p_text.begins_with("::array::")) {
				Array out;
				for (const String &element : _split_text_elements(p_text.substr(9))) {
					if (element.length() >= 2 && element.begins_with("\"") && element.ends_with("\"")) {
						out.push_back(_unquote_text(element));
					} else {
						out.push_back(_text_to_variant(element, Variant::NIL));
					}
				}
				return out;
			}
			return _parse_array_text(p_text);
		}
		case Variant::PACKED_VECTOR2_ARRAY: {
			PackedVector2Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back(_parse_builtin_text(part, Variant::VECTOR2));
			}
			return out;
		}
		case Variant::PACKED_VECTOR3_ARRAY: {
			PackedVector3Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back(_parse_builtin_text(part, Variant::VECTOR3));
			}
			return out;
		}
		case Variant::PACKED_COLOR_ARRAY: {
			PackedColorArray out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back(_parse_builtin_text(part, Variant::COLOR));
			}
			return out;
		}
		case Variant::PACKED_VECTOR4_ARRAY: {
			PackedVector4Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back(_parse_builtin_text(part, Variant::VECTOR4));
			}
			return out;
		}
		case Variant::PACKED_BYTE_ARRAY: {
			PackedByteArray out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back((uint8_t)_unquote_text(part).to_int());
			}
			return out;
		}
		case Variant::PACKED_INT32_ARRAY: {
			PackedInt32Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back((int32_t)_unquote_text(part).to_int());
			}
			return out;
		}
		case Variant::PACKED_INT64_ARRAY: {
			PackedInt64Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back((int64_t)_unquote_text(part).to_int());
			}
			return out;
		}
		case Variant::PACKED_FLOAT32_ARRAY: {
			PackedFloat32Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back((float)_unquote_text(part).to_float());
			}
			return out;
		}
		case Variant::PACKED_FLOAT64_ARRAY: {
			PackedFloat64Array out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back((double)_unquote_text(part).to_float());
			}
			return out;
		}
		case Variant::PACKED_STRING_ARRAY: {
			PackedStringArray out;
			for (const String &part : _split_text_elements(p_text)) {
				out.push_back(_unquote_text(part));
			}
			return out;
		}
		case Variant::VECTOR2:
		case Variant::VECTOR3:
		case Variant::VECTOR4:
		case Variant::VECTOR4I:
		case Variant::COLOR:
		case Variant::RECT2:
		case Variant::RECT2I:
		case Variant::AABB:
		case Variant::TRANSFORM2D:
		case Variant::TRANSFORM3D:
		case Variant::QUATERNION:
		case Variant::BASIS:
		case Variant::PLANE:
		case Variant::PROJECTION: {
			const Variant converted = _parse_builtin_text(p_text, p_type);
			if (converted.get_type() != Variant::NIL) {
				return converted;
			}
			break;
		}
		default:
			break;
	}

	// Built-in types (Vector2, Color, ...) cross as their text form, e.g.
	// "(1, 2)": rebuild them through their constructor.
	if (p_type != Variant::NIL && p_type != Variant::OBJECT) {
		String body = p_text.strip_edges();
		if (body.begins_with("(") && body.ends_with(")")) {
			body = body.substr(1, body.length() - 2);
		}
		Vector<Variant> values;
		for (const String &part : body.split(",")) {
			values.push_back(part.strip_edges().to_float());
		}
		std::vector<const Variant *> argptrs;
		for (const Variant &value : values) {
			argptrs.push_back(&value);
		}
		Variant base;
		Callable::CallError error;
		Variant::construct(p_type, base, argptrs.empty() ? nullptr : argptrs.data(), (int)argptrs.size(), error);
		if (error.error == Callable::CallError::CALL_OK) {
			return base;
		}
	}
	return p_text;
}

Variant::Type IjrInterpreterBridge::_signal_argument_type(const StringName &p_signal) {
	List<MethodInfo> signals;
	owner->get_signal_list(&signals);
	for (const MethodInfo &signal : signals) {
		if (signal.name == p_signal) {
			for (const PropertyInfo &argument : signal.arguments) {
				return argument.type;
			}
			break;
		}
	}
	return Variant::NIL;
}

void IjrInterpreterBridge::_poll_host_source() {
	if (!await_runtime) {
		return;
	}

	// Deliver due timed emissions (the test helper's host-side timer).
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	for (size_t i = 0; i < await_runtime->timed_emits.size();) {
		if (now < await_runtime->timed_emits[i].due_ms) {
			i++;
			continue;
		}
		const HostAwaitRuntime::TimedEmit timed = await_runtime->timed_emits[i];
		await_runtime->timed_emits.erase(await_runtime->timed_emits.begin() + i);
		// Emit without holding a lock: the awaitable callback locks its own.
		Object *target = ObjectDB::get_instance(timed.target);
		if (target) {
			target->emit_signal(timed.signal, timed.value);
		}
	}

	IjrCoopCall *call = await_runtime->current;
	if (!call) {
		return;
	}
	const std::shared_ptr<IjrCoopCall::PendingSignal> pending = call->pending;
	Ijr::HostAwaitable awaitable;
	Ijr::HostValue value;
	{
		MutexLock<Mutex> lock(pending->mutex);
		if (pending->completed || pending->args.empty()) {
			return;
		}
		const Vector<Variant> args = pending->args.front();
		pending->args.pop_front();
		pending->completed = true;
		// Copy the handle: completing runs on_complete handlers, which may
		// start nested runs.
		awaitable = pending->awaitable;

		if (!args.is_empty()) {
			const Variant &arg = args[0];
			switch (arg.get_type()) {
				case Variant::INT:
					value = Ijr::HostValue((long long)(int64_t)arg);
					break;
				case Variant::FLOAT:
					value = Ijr::HostValue((double)arg);
					break;
				case Variant::BOOL:
					value = Ijr::HostValue((bool)arg);
					break;
				default:
					value = Ijr::HostValue(std::string(_variant_to_text(arg).utf8().get_data()));
					break;
			}
		}
	}
	awaitable.complete(value);
}

bool IjrInterpreterBridge::_can_cooperate(const Function &p_function) const {
	if (!p_function.decl || !p_function.decl->has_await) {
		return false;
	}
	// The per-frame pump needs a Node inside a SceneTree.
	Node *node = Object::cast_to<Node>(owner);
	return node && node->is_inside_tree() && node->get_tree();
}

// One step of a run. Returns true once the run completed.
bool IjrInterpreterBridge::_step_coop(const std::shared_ptr<IjrCoopCall> &p_call) {
	if (!p_call || p_call->finished || !p_call->run.valid()) {
		return true;
	}
	Ijr::AwaitStep step = Ijr::AwaitStep::NotReady;
	{
		MutexLock<Mutex> lock(_interpreter_mutex());
		_interpreter_depth++;
		IjrCoopCall *saved = await_runtime ? await_runtime->current : nullptr;
		if (await_runtime) {
			await_runtime->current = p_call.get();
		}
		{
			IjrStreamGuard guard(&p_call->output, &p_call->input, p_call->errors.rdbuf());
			IjrDebugContextGuard debug_guard(interpreter.get(), this);
			step = p_call->run.step();
		}
		if (await_runtime) {
			await_runtime->current = saved;
		}
		_interpreter_depth--;
	}
	if (step == Ijr::AwaitStep::Completed) {
		_finish_coop(p_call);
		return true;
	}
	return false;
}

// Defined with the value marshalling below; used by a finished async run.

void IjrInterpreterBridge::_finish_coop(const std::shared_ptr<IjrCoopCall> &p_call) {
	if (!p_call || p_call->finished) {
		return;
	}
	p_call->finished = true;
	_uninstall_dispatch(p_call->dispatch);
	const std::string run_error = p_call->run.valid() ? p_call->run.errorMessage() : std::string();
	if (p_call->run.valid()) {
		p_call->run.close();
	}
	Vector<IjrDebugFrame> &stack = _debug_stack();
	for (int i = stack.size() - 1; i >= 0; i--) {
		if (stack[i].token == p_call->debug_token) {
			stack.remove_at(i);
			break;
		}
	}
	if (!run_error.empty()) {
		_report_errors(_gs(run_error));
	}
	// Async calling convention: deliver the return value (or null on failure)
	// to the Callable / Ijr function the caller gave.
	if (p_call->async_callback.get_type() != Variant::NIL) {
		Variant value;
		if (run_error.empty() && p_call->returned && p_call->function_decl) {
			value = _decode_return(p_call->result, p_call->function_decl->ret);
		}
		_invoke_async_callback(p_call->async_callback, value);
	}
}

void IjrInterpreterBridge::_reap_coop_calls() {
	coop_calls.erase(
			std::remove_if(coop_calls.begin(), coop_calls.end(),
					[](const std::shared_ptr<IjrCoopCall> &call) { return call->finished; }),
			coop_calls.end());
	if (coop_calls.empty()) {
		_disconnect_pump();
	}
}

// One frame: advance every suspended run once.
void IjrInterpreterBridge::_pump_coop() {
	if (_interpreter_depth != 0) {
		return; // an Ijr call is running; try again next frame
	}
	const size_t count = coop_calls.size();
	for (size_t i = 0; i < count && i < coop_calls.size(); i++) {
		const std::shared_ptr<IjrCoopCall> call = coop_calls[i];
		if (call->finished) {
			continue;
		}
		_step_coop(call);
	}
	_reap_coop_calls();
}

void IjrInterpreterBridge::_connect_pump() {
	if (coop_pump.is_valid()) {
		return;
	}
	Node *node = Object::cast_to<Node>(owner);
	if (!node || !node->is_inside_tree()) {
		return;
	}
	SceneTree *tree = node->get_tree();
	if (!tree) {
		return;
	}
	coop_pump_tree = tree->get_instance_id();
	coop_pump = Callable(memnew(IjrPumpCallable([this]() { _pump_coop(); }, owner->get_instance_id())));
	tree->connect(StringName("process_frame"), coop_pump);
}

void IjrInterpreterBridge::_disconnect_pump() {
	if (!coop_pump.is_valid()) {
		coop_pump_tree = ObjectID();
		return;
	}
	Object *object = ObjectDB::get_instance(coop_pump_tree);
	SceneTree *tree = Object::cast_to<SceneTree>(object);
	if (tree) {
		tree->disconnect(StringName("process_frame"), coop_pump);
	}
	coop_pump = Callable();
	coop_pump_tree = ObjectID();
}

void IjrInterpreterBridge::_on_pause(const Ijr::FrameInfo &p_info) {
	if (!EngineDebugger::is_active()) {
		return;
	}
	ScriptDebugger *script_debugger = EngineDebugger::get_script_debugger();
	IjrLanguage *language = IjrLanguage::get_singleton();
	if (!script_debugger || !language) {
		return;
	}

	const String source = _gs(p_info.file);
	const String function = _gs(p_info.function);
	int depth = -1;
	const auto current_depth = [&]() {
		if (depth < 0) {
			Ijr::Interpreter *active = _current_interpreter();
			depth = active ? (int)active->callStack().size() : 0;
		}
		return depth;
	};

	// Breakpoints match script lines only: the injected prelude and the
	// generated dispatch entry reuse line numbers from their own sources.
	bool breakable = !_is_prelude_function(function);
	if (breakable && function == "main" && current_depth() <= 1) {
		breakable = false;
	}

	bool do_break = false;
	if (script_debugger->get_lines_left() > 0) {
		const int call_depth = current_depth();
		const int mode = script_debugger->get_depth(); // -1 step, 0 next, 1 out
		const bool eligible = mode < 0 || (mode == 0 ? call_depth <= _debugger_break_depth : call_depth < _debugger_break_depth);
		if (eligible) {
			script_debugger->set_lines_left(script_debugger->get_lines_left() - 1);
		}
		if (script_debugger->get_lines_left() <= 0) {
			do_break = true;
		}
	}
	if (breakable && script_debugger->is_breakpoint(p_info.line, StringName(source))) {
		do_break = true;
	}
	if (do_break) {
		_debugger_break_depth = current_depth();
		script_debugger->debug(language);
	}
	EngineDebugger::get_singleton()->line_poll();
}

void IjrInterpreterBridge::_report_errors(const String &p_errors) {
	if (p_errors.is_empty()) {
		return;
	}
	IjrLanguage *language = IjrLanguage::get_singleton();
	if (language) {
		language->set_last_error(p_errors.strip_edges());
	}
	ERR_PRINT(p_errors.strip_edges());
}

void IjrInterpreterBridge::_set_property(Object *p_target, const StringName &p_name, const String &p_text) {
	Variant current;
	bool valid = false;
	current = p_target->get(p_name, &valid);
	Variant::Type type = valid ? current.get_type() : Variant::NIL;
	if (!valid) {
		List<PropertyInfo> properties;
		p_target->get_property_list(&properties);
		for (const PropertyInfo &pi : properties) {
			if (pi.name == p_name) {
				type = pi.type;
				break;
			}
		}
	}
	p_target->set(p_name, _text_to_variant(p_text, type), &valid);
	if (!valid) {
		WARN_PRINT(vformat("Ijr: cannot set property '%s' on '%s'.", p_name, p_target->get_class()));
	}
}

std::string IjrInterpreterBridge::_call_method(Object *p_target, const StringName &p_method, const std::vector<std::string> &p_fields, size_t p_first) {
	// Declared signature, if the method is known (may come from a base class).
	Vector<PropertyInfo> arguments;
	List<MethodInfo> methods;
	p_target->get_method_list(&methods);
	for (const MethodInfo &mi : methods) {
		if (mi.name == p_method) {
			for (const PropertyInfo &pi : mi.arguments) {
				arguments.push_back(pi);
			}
			break;
		}
	}

	const int argcount = (int)p_fields.size() - (int)p_first;
	std::vector<Variant> values;
	values.reserve(argcount);
	for (int i = 0; i < argcount; i++) {
		const Variant::Type type = i < arguments.size() ? arguments[i].type : Variant::NIL;
		values.push_back(_text_to_variant(_gs(p_fields[p_first + i]), type));
	}
	std::vector<const Variant *> argptrs;
	argptrs.reserve(values.size());
	for (const Variant &value : values) {
		argptrs.push_back(&value);
	}

	// Prefer the native implementation: the script instance may shadow the
	// engine method (e.g. the `__IjrEngine` proxy also has get_name()), and an
	// engine call must not bounce back into the script.
	Callable::CallError error;
	Variant ret;
	const MethodBind *native = ClassDB::get_method(p_target->get_class(), p_method);
	if (native) {
		ret = native->call(p_target, argptrs.empty() ? nullptr : argptrs.data(), argcount, error);
	} else {
		ret = p_target->callp(p_method, argptrs.empty() ? nullptr : argptrs.data(), argcount, error);
	}
	if (error.error != Callable::CallError::CALL_OK) {
		ERR_PRINT(vformat("Ijr: calling '%s' on '%s' failed.", p_method, p_target->get_class()));
		return "";
	}
	return _ss(_variant_to_text(ret));
}

std::string IjrInterpreterBridge::_handle_host_op(const std::string &p_op, const std::string &p_payload) {
	const std::vector<std::string> fields = _decode_fields(p_payload);

	if (p_op == "get") {
		if (fields.empty()) {
			return "";
		}
		bool valid = false;
		Variant value = owner->get(StringName(_gs(fields[0])), &valid);
		if (valid) {
			return _ss(_variant_to_text(value));
		}
		return "";
	}
	if (p_op == "get_many") {
		// fields[0] is the count, then one property name per field. Values are
		// length-prefixed so one stream line carries all of them.
		if (fields.empty()) {
			return "";
		}
		const int count = _gs(fields[0]).to_int();
		String out;
		for (int i = 0; i < count && (size_t)(i + 1) < fields.size(); i++) {
			bool valid = false;
			const Variant value = owner->get(StringName(_gs(fields[i + 1])), &valid);
			const String text = valid ? _variant_to_text(value) : String("null");
			out += itos((int64_t)text.utf8().length()) + ":" + text;
		}
		return _ss(out);
	}
	if (p_op == "now_ms") {
		return _ss(itos((int64_t)OS::get_singleton()->get_ticks_msec()));
	}
	if (p_op == "set") {
		if (fields.size() >= 2) {
			_set_property(owner, StringName(_gs(fields[0])), _gs(fields[1]));
		}
		return "";
	}
	if (p_op == "call" || p_op == "call_on") {
		Object *target = owner;
		size_t base = 0;
		if (p_op == "call_on") {
			if (fields.empty()) {
				return "";
			}
			target = _resolve_handle(fields[0]);
			base = 1;
		}
		if (!target || fields.size() <= base) {
			return "";
		}
		return _call_method(target, StringName(_gs(fields[base])), fields, base + 1);
	}
	if (p_op == "debug_members") {
		List<String> members;
		List<Variant> values;
		IjrLanguage::get_singleton()->debug_get_stack_level_members(0, &members, &values, -1, -1);
		String text;
		List<String>::Element *name = members.front();
		List<Variant>::Element *value = values.front();
		while (name) {
			if (name != members.front()) {
				text += "\n";
			}
			text += name->get() + " = " + (value ? String(value->get()) : String("null"));
			name = name->next();
			if (value) {
				value = value->next();
			}
		}
		return _ss(text);
	}
	if (p_op == "debug_stack") {
		String text;
		const Vector<IjrDebugFrame> &stack = _debug_stack();
		for (int i = stack.size() - 1; i >= 0; i--) {
			text += vformat("%s (%s:%d)\n", stack[i].function, stack[i].source, stack[i].line);
		}
		return _ss(text.strip_edges());
	}
	if (p_op == "rpc" || p_op == "rpc_id") {
		const bool has_peer = p_op == "rpc_id";
		if (fields.size() <= (size_t)has_peer) {
			return "";
		}
		const int first = has_peer ? 2 : 1;
		const StringName rpc_method = _gs(fields[first - 1]);

		// Arguments are converted to the target method's declared types.
		Vector<Variant::Type> param_types;
		HashMap<StringName, Function>::Iterator function = functions.find(rpc_method);
		if (function) {
			for (const Ijr::ParamNode &param : function->value.decl->params) {
				if (param.kind == Ijr::ParamKind::Self) {
					continue;
				}
				param_types.push_back(_ijr_param_type(param.type));
			}
		}
		std::vector<Variant> values;
		values.reserve(fields.size() - first + 1);
		values.push_back(Variant(rpc_method));
		for (size_t i = first; i < fields.size(); i++) {
			const String text = _gs(fields[i]);
			Variant::Type type = Variant::NIL;
			if ((int)(i - first) < param_types.size()) {
				type = param_types[i - first];
			}
			values.push_back(_text_to_variant(text, type));
		}
		std::vector<const Variant *> argptrs;
		argptrs.reserve(values.size());
		for (const Variant &value : values) {
			argptrs.push_back(&value);
		}
		if (has_peer) {
			Variant peer = (int)std::strtol(fields[0].c_str(), nullptr, 10);
			values.insert(values.begin(), peer);
			argptrs.clear();
			for (const Variant &value : values) {
				argptrs.push_back(&value);
			}
		}

		// The native method, not owner->call(): the script itself defines
		// `rpc` in the prelude, and callp() would bounce back into it.
		const MethodBind *rpc_bind = ClassDB::get_method(owner->get_class(), p_op == "rpc" ? StringName("rpc") : StringName("rpc_id"));
		if (rpc_bind) {
			Callable::CallError rpc_error;
			rpc_bind->call(owner, argptrs.data(), (int)argptrs.size(), rpc_error);
		}
		return "";
	}
	if (p_op == "reload") {
		Ref<Script> attached = owner->get_script();
		if (attached.is_valid()) {
			attached->reload(true);
		}
		return "";
	}
	if (p_op == "reload_on") {
		if (fields.empty()) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		Ref<Script> attached = target->get_script();
		if (attached.is_valid()) {
			attached->reload(true);
		}
		return "";
	}
	if (p_op == "set_source") {
		// Test/dev helper: replace a script's source before reloading it.
		if (fields.size() < 2) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		Ref<Script> attached = target->get_script();
		if (attached.is_valid()) {
			attached->set_source_code(_gs(fields[1]));
		}
		return "";
	}
	if (p_op == "await_signal" || p_op == "await_signal_cb") {
		// One-shot connection through IjrSignalAwaitable. `await_signal`
		// completes the host awaitable the Ijr code is suspended on;
		// `await_signal_cb` resumes by calling an Ijr function.
		if (fields.size() < 2 || !await_runtime) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		const StringName signal_name = _gs(fields[1]);
		IjrSignalAwaitable::ResumeCallback resume;
		if (p_op == "await_signal_cb") {
			if (fields.size() < 3) {
				return "";
			}
			const StringName callback = _gs(fields[2]);
			const ObjectID owner_id = owner->get_instance_id();
			resume = [owner_id, callback](const Vector<Variant> &p_args) {
				Object *obj = ObjectDB::get_instance(owner_id);
				if (!obj) {
					return;
				}
				std::vector<const Variant *> argptrs;
				for (const Variant &arg : p_args) {
					argptrs.push_back(&arg);
				}
				Callable::CallError call_error;
				obj->callp(callback, argptrs.empty() ? nullptr : argptrs.data(), (int)argptrs.size(), call_error);
			};
		} else {
			// Await style: bind a fresh awaitable to this run's `__ijr_await`
			// (per-run bindings, so nested runs stay isolated) and complete it
			// from the host source when the signal fires.
			IjrCoopCall *call = await_runtime->current;
			if (!call || !call->run.valid()) {
				WARN_PRINT("Ijr: await_signal needs a cooperative run.");
				return "";
			}
			const std::shared_ptr<IjrCoopCall::PendingSignal> pending = std::make_shared<IjrCoopCall::PendingSignal>();
			pending->awaitable = call->run.bindAwaitable("__ijr_await");
			call->pending = pending;
			resume = [pending](const Vector<Variant> &p_args) {
				MutexLock<Mutex> lock(pending->mutex);
				pending->args.push_back(p_args);
			};
		}
		IjrSignalAwaitable *awaitable = memnew(IjrSignalAwaitable(target, signal_name, resume));
		const Callable callable(awaitable);
		if (!awaitable->begin(callable)) {
			WARN_PRINT(vformat("Ijr: cannot await signal '%s'.", signal_name));
		}
		return "";
	}
	if (p_op == "call_async") {
		// Start an awaiting method and deliver its return value to an Ijr
		// function when it completes (the async calling convention).
		if (fields.size() < 2) {
			return "";
		}
		const StringName method = _gs(fields[0]);
		const StringName callback = _gs(fields[1]);

		// Arguments are converted to the method's declared types.
		Vector<Variant::Type> param_types;
		HashMap<StringName, Function>::Iterator function = functions.find(method);
		if (function) {
			for (const Ijr::ParamNode &param : function->value.decl->params) {
				if (param.kind == Ijr::ParamKind::Self) {
					continue;
				}
				param_types.push_back(_ijr_param_type(param.type));
			}
		}
		std::vector<Variant> values;
		values.reserve(fields.size() - 2);
		for (size_t i = 2; i < fields.size(); i++) {
			const Variant::Type type = (int)(i - 2) < param_types.size() ? param_types[i - 2] : Variant::NIL;
			values.push_back(_text_to_variant(_gs(fields[i]), type));
		}
		std::vector<const Variant *> argptrs;
		argptrs.reserve(values.size());
		for (const Variant &value : values) {
			argptrs.push_back(&value);
		}
		Callable::CallError error;
		_call_impl(method, argptrs.empty() ? nullptr : argptrs.data(), (int)argptrs.size(), Variant(callback), error);
		if (error.error != Callable::CallError::CALL_OK) {
			ERR_PRINT(vformat("Ijr: call_async('%s') failed.", method));
		}
		return "";
	}
	if (p_op == "call_future") {
		// Like call_async, but the result is a handle the script can poll or
		// await instead of a callback.
		if (fields.empty()) {
			return "";
		}
		const StringName method = _gs(fields[0]);
		Vector<Variant::Type> param_types;
		HashMap<StringName, Function>::Iterator function = functions.find(method);
		if (function) {
			for (const Ijr::ParamNode &param : function->value.decl->params) {
				if (param.kind == Ijr::ParamKind::Self) {
					continue;
				}
				param_types.push_back(_ijr_param_type(param.type));
			}
		}
		std::vector<Variant> values;
		values.reserve(fields.size() - 1);
		for (size_t i = 1; i < fields.size(); i++) {
			const Variant::Type type = (int)(i - 1) < param_types.size() ? param_types[i - 1] : Variant::NIL;
			values.push_back(_text_to_variant(_gs(fields[i]), type));
		}
		std::vector<const Variant *> argptrs;
		argptrs.reserve(values.size());
		for (const Variant &value : values) {
			argptrs.push_back(&value);
		}
		const int id = next_future_id++;
		futures[id] = std::make_shared<IjrFuture>();
		Callable::CallError error;
		_call_impl(method, argptrs.empty() ? nullptr : argptrs.data(), (int)argptrs.size(), Variant(id), error);
		if (error.error != Callable::CallError::CALL_OK) {
			ERR_PRINT(vformat("Ijr: call_future('%s') failed.", method));
		}
		return _ss(itos(id));
	}
	if (p_op == "future_done") {
		if (fields.empty()) {
			return "false";
		}
		const int id = _gs(fields[0]).to_int();
		std::map<int, std::shared_ptr<IjrFuture>>::iterator it = futures.find(id);
		return (it != futures.end() && it->second->done) ? "true" : "false";
	}
	if (p_op == "future_result") {
		if (fields.empty()) {
			return "";
		}
		const int id = _gs(fields[0]).to_int();
		std::map<int, std::shared_ptr<IjrFuture>>::iterator it = futures.find(id);
		if (it == futures.end() || !it->second->done) {
			return "";
		}
		return _ss(_variant_to_text(it->second->result));
	}
	if (p_op == "await_future") {
		if (fields.empty() || !await_runtime) {
			return "";
		}
		const int id = _gs(fields[0]).to_int();
		std::map<int, std::shared_ptr<IjrFuture>>::iterator it = futures.find(id);
		if (it == futures.end()) {
			return "";
		}
		IjrCoopCall *call = await_runtime->current;
		if (!call || !call->run.valid()) {
			WARN_PRINT("Ijr: await_future needs a cooperative run.");
			return "";
		}
		if (it->second->done) {
			return _ss(_variant_to_text(it->second->result));
		}
		// Bind this run's await global and wake it when the future completes.
		it->second->waiters.push_back(call->run.bindAwaitable("__ijr_await"));
		return "";
	}
	if (p_op == "dict_new") {
		return _ss(itos(_store_handle(Dictionary())));
	}
	if (p_op == "dict_get" || p_op == "dict_has" || p_op == "dict_erase") {
		if (fields.size() < 2) {
			return "";
		}
		const Variant *handle = _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::DICTIONARY) {
			return p_op == "dict_has" ? "false" : "";
		}
		Dictionary dict = *handle;
		const Variant key = _text_to_variant(_gs(fields[1]), Variant::NIL);
		if (p_op == "dict_has") {
			return dict.has(key) ? "true" : "false";
		}
		if (p_op == "dict_erase") {
			dict.erase(key);
			return "";
		}
		return dict.has(key) ? _ss(_variant_to_text(dict[key])) : "";
	}
	if (p_op == "dict_set") {
		if (fields.size() < 3) {
			return "";
		}
		const Variant *handle = _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::DICTIONARY) {
			return "";
		}
		Dictionary dict = *handle;
		dict[_text_to_variant(_gs(fields[1]), Variant::NIL)] = _text_to_variant(_gs(fields[2]), Variant::NIL);
		return "";
	}
	if (p_op == "dict_size") {
		const Variant *handle = fields.empty() ? nullptr : _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::DICTIONARY) {
			return "0";
		}
		return _ss(itos(Dictionary(*handle).size()));
	}
	if (p_op == "dict_clear") {
		const Variant *handle = fields.empty() ? nullptr : _value_handle(_gs(fields[0]));
		if (handle && handle->get_type() == Variant::DICTIONARY) {
			Dictionary(*handle).clear();
		}
		return "";
	}
	if (p_op == "dict_keys" || p_op == "dict_values") {
		const Variant *handle = fields.empty() ? nullptr : _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::DICTIONARY) {
			return "";
		}
		const Dictionary dict = *handle;
		// Length-prefixed fields (`<len>:<bytes>`), so keys/values containing
		// commas, brackets or quotes survive intact.
		String out;
		for (const KeyValue<Variant, Variant> &entry : dict) {
			String text;
			if (p_op == "dict_keys") {
				// String keys stay plain; other key types get their typed text
				// marker so they can be passed back to dict_get/set/has.
				text = entry.key.get_type() == Variant::STRING ? String(entry.key) : _variant_to_text_typed(entry.key);
			} else {
				text = _variant_to_text(entry.value);
			}
			out += itos((int64_t)text.utf8().length()) + ":" + text;
		}
		return _ss(out);
	}
	if (p_op == "make_callable") {
		if (fields.size() < 2) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		const Callable callable(target, _gs(fields[1]));
		return _ss(itos(_store_handle(callable)));
	}
	if (p_op == "callable_valid") {
		const Variant *handle = fields.empty() ? nullptr : _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::CALLABLE) {
			return "false";
		}
		return Callable(*handle).is_valid() ? "true" : "false";
	}
	if (p_op == "call_callable") {
		if (fields.empty()) {
			return "";
		}
		const Variant *handle = _value_handle(_gs(fields[0]));
		if (!handle || handle->get_type() != Variant::CALLABLE) {
			return "";
		}
		const Callable callable = *handle;
		if (!callable.is_valid()) {
			return "";
		}
		// Arguments have no declared types here: strings unless the script
		// wraps them with vint()/vfloat()/... or passes another handle.
		std::vector<Variant> values;
		values.reserve(fields.size() - 1);
		for (size_t i = 1; i < fields.size(); i++) {
			values.push_back(_text_to_variant(_gs(fields[i]), Variant::NIL));
		}
		std::vector<const Variant *> argptrs;
		argptrs.reserve(values.size());
		for (const Variant &value : values) {
			argptrs.push_back(&value);
		}
		Variant ret;
		Callable::CallError error;
		callable.callp(argptrs.empty() ? nullptr : argptrs.data(), (int)argptrs.size(), ret, error);
		if (error.error != Callable::CallError::CALL_OK) {
			ERR_PRINT("Ijr: call_callable failed.");
			return "";
		}
		return _ss(_variant_to_text(ret));
	}
	if (p_op == "emit_later") {
		// Test helper: the host source emits the signal after a delay. (The
		// Godot main loop cannot advance while the interpreter blocks.)
		if (fields.size() < 4 || !await_runtime) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		HostAwaitRuntime::TimedEmit timed;
		timed.target = target->get_instance_id();
		timed.signal = _gs(fields[1]);
		timed.due_ms = OS::get_singleton()->get_ticks_msec() + (uint64_t)std::strtoul(fields[2].c_str(), nullptr, 10);
		timed.value = (int)std::strtol(fields[3].c_str(), nullptr, 10);
		await_runtime->timed_emits.push_back(timed);
		return "";
	}
	if (p_op == "new") {
		if (fields.empty()) {
			return "";
		}
		const StringName class_name = _gs(fields[0]);
		if (!ClassDB::class_exists(class_name) || !ClassDB::can_instantiate(class_name)) {
			WARN_PRINT(vformat("Ijr: cannot instantiate '%s'.", class_name));
			return "";
		}
		Object *object = ClassDB::instantiate(class_name);
		if (!object) {
			return "";
		}
		if (RefCounted *ref = Object::cast_to<RefCounted>(object)) {
			// The handle is just an id: keep the object alive for this instance.
			created_refs.push_back(Ref<RefCounted>(ref));
		}
		return _ss(String::num_uint64((uint64_t)object->get_instance_id()));
	}
	if (p_op == "set_on" || p_op == "get_on") {
		if (fields.size() < 2) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		const StringName name = _gs(fields[1]);
		if (p_op == "set_on") {
			if (fields.size() >= 3) {
				_set_property(target, name, _gs(fields[2]));
			}
			return "";
		}
		bool valid = false;
		const Variant value = target->get(name, &valid);
		return valid ? _ss(_variant_to_text(value)) : "";
	}
	if (p_op == "connect_on") {
		if (fields.size() < 3) {
			return "";
		}
		Object *target = _resolve_handle(fields[0]);
		if (!target) {
			return "";
		}
		Callable callback(owner, _gs(fields[2]));
		if (target->connect(_gs(fields[1]), callback) != OK) {
			WARN_PRINT(vformat("Ijr: cannot connect '%s'.", _gs(fields[1])));
		}
		return "";
	}
	if (p_op == "print") {
		if (!fields.empty()) {
			print_line(_gs(fields[0]));
		}
		return "";
	}
	if (p_op == "emit" || p_op == "emit1") {
		if (fields.empty()) {
			return "";
		}
		const StringName signal_name = _gs(fields[0]);
		if (p_op == "emit") {
			owner->emit_signal(signal_name);
		} else {
			Variant value;
			if (fields.size() >= 2) {
				value = _text_to_variant(_gs(fields[1]), _signal_argument_type(signal_name));
			}
			owner->emit_signal(signal_name, value);
		}
		return "";
	}
	if (p_op == "connect") {
		if (fields.size() >= 2) {
			Callable callback(owner, _gs(fields[1]));
			owner->connect(_gs(fields[0]), callback);
		}
		return "";
	}
	return "";
}

// Parses the interpreter's text form of an array (`[a, b, c]`) back into a
// Godot Array. Elements are split on ", " at bracket depth 0.
static Array _parse_array_text(const String &p_text) {
	Array out;
	String text = p_text.strip_edges();
	if (text.begins_with("[") && text.ends_with("]")) {
		text = text.substr(1, text.length() - 2);
	}
	if (text.strip_edges().is_empty()) {
		return out;
	}
	int depth = 0;
	int start = 0;
	for (int i = 0; i <= text.length(); i++) {
		const char32_t c = i < text.length() ? text[i] : 0;
		if (c == '[' || c == '(' || c == '{') {
			depth++;
		} else if (c == ']' || c == ')' || c == '}') {
			depth--;
		}
		const bool separator = depth == 0 && c == ',' && i + 1 < text.length() && text[i + 1] == ' ';
		if (separator || i == text.length()) {
			const String element = text.substr(start, i - start).strip_edges();
			out.push_back(element);
			start = i + 2;
		}
	}
	return out;
}

// Result payload -> Variant, following the function's declared return type.
Variant IjrInterpreterBridge::_decode_return(const std::string &p_payload, const Ijr::TypeNode &p_type) {
	const String type_name = p_type.names.empty() ? String() : _gs(p_type.names[0]);
	const String text = _gs(p_payload);

	if (type_name == "int") {
		return text.to_int();
	}
	if (type_name == "float") {
		return text.to_float();
	}
	if (type_name == "bool") {
		return text == "true";
	}
	if (type_name == "str" || type_name == "String") {
		return text;
	}
	if (type_name == "array") {
		return _text_to_variant(text, Variant::ARRAY);
	}
	const Variant::Type builtin = Variant::get_type_by_name(type_name);
	if (builtin != Variant::VARIANT_MAX && builtin != Variant::NIL && builtin != Variant::OBJECT) {
		const Variant converted = _text_to_variant(text, builtin);
		if (converted.get_type() != Variant::NIL || builtin == Variant::NIL) {
			return converted;
		}
	}
	if (type_name.is_empty() || type_name == "nothing" || type_name == "void" || type_name == "null") {
		return Variant();
	}
	if (ClassDB::class_exists(type_name) && text.is_valid_int()) {
		Object *object = ObjectDB::get_instance(ObjectID((int64_t)text.to_int()));
		return object ? Variant(object) : Variant();
	}

	// Unknown type: best effort.
	if (text == "null") {
		return Variant();
	}
	if (text == "true" || text == "false") {
		return text == "true";
	}
	if (text.is_valid_int()) {
		return text.to_int();
	}
	if (text.is_valid_float()) {
		return text.to_float();
	}
	return text;
}

Variant IjrInterpreterBridge::call(const StringName &p_method, const Variant **p_args, int p_argcount, Callable::CallError &r_error) {
	// Engine-facing async convention: call_async(method, callback, args...).
	// `callback` is a Callable or an Ijr function name; it receives the
	// method's return value when the (possibly suspended) run completes.
	if (p_method == StringName("call_async")) {
		r_error.error = Callable::CallError::CALL_OK;
		if (p_argcount < 2) {
			r_error.error = Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS;
			r_error.expected = 2;
			return Variant();
		}
		const StringName method = *p_args[0];
		const Variant callback = *p_args[1];
		return _call_impl(method, p_args + 2, p_argcount - 2, callback, r_error);
	}
	return _call_impl(p_method, p_args, p_argcount, Variant(), r_error);
}

std::shared_ptr<IjrCoopCall> IjrInterpreterBridge::_create_coop_call(const StringName &p_method, const Function &p_function, Ijr::FuncDecl *p_dispatch, const Variant **p_args, int p_argcount, const Variant &p_callback) {
	const std::shared_ptr<IjrCoopCall> call = std::make_shared<IjrCoopCall>();
	call->dispatch = p_dispatch;
	call->function_decl = p_function.decl;
	call->async_callback = p_callback;
	call->debug_token = _next_debug_token();

	call->output.print_handler = [](const std::string &p_text) {
		print_line(_gs(p_text));
	};
	call->output.host_handler = [this, call](const std::string &p_op, const std::string &p_payload) {
		call->input.push_line(_ss(_encode_answer(_gs(_handle_host_op(p_op, p_payload)))));
	};
	call->output.return_handler = [call](const std::string &p_payload) {
		call->returned = true;
		call->result = p_payload;
	};
	if (p_args) {
		// Only the arguments the dispatch reads: leftover lines would be
		// consumed by a later inputl() (e.g. an engine call answer).
		const int consumed = _consumed_arg_count(*p_function.decl, p_argcount);
		for (int i = 0; i < consumed; i++) {
			const Ijr::TypeNode *type = _slot_type(*p_function.decl, i);
			const String text = type ? _arg_text(*p_args[i], *type) : _variant_to_text(*p_args[i]);
			call->input.push_line(_ss(_encode_answer(text)));
		}
	}

	// The dispatch must be in the program before the run indexes it.
	_install_dispatch(p_dispatch);

	IjrDebugFrame debug_frame;
	debug_frame.function = String(p_method);
	debug_frame.source = p_function.source_path;
	debug_frame.line = p_function.line;
	debug_frame.class_name = p_function.class_name;
	debug_frame.owner = owner;
	debug_frame.token = call->debug_token;
	_debug_stack().push_back(debug_frame);

	const std::vector<std::string> argv = {
		_ss(String::num_uint64((uint64_t)owner->get_instance_id())),
	};
	interpreter->setSourceName(_ss(p_function.source_path));
	call->run = interpreter->runCooperative(*program, argv);
	coop_calls.push_back(call);
	return call;
}

void IjrInterpreterBridge::_complete_future(int p_id, const Variant &p_value) {
	std::map<int, std::shared_ptr<IjrFuture>>::iterator it = futures.find(p_id);
	if (it == futures.end() || it->second->done) {
		return;
	}
	const std::shared_ptr<IjrFuture> future = it->second;
	future->done = true;
	future->result = p_value;
	// Wake every run awaiting this future. complete() only marks the run's
	// await state ready; the pump resumes it on its next step, so this is safe
	// from inside another run's step.
	Ijr::HostValue host_value;
	switch (p_value.get_type()) {
		case Variant::INT:
			host_value = Ijr::HostValue((long long)(int64_t)p_value);
			break;
		case Variant::FLOAT:
			host_value = Ijr::HostValue((double)p_value);
			break;
		case Variant::BOOL:
			host_value = Ijr::HostValue((bool)p_value);
			break;
		case Variant::NIL:
			break;
		default:
			host_value = Ijr::HostValue(std::string(_variant_to_text(p_value).utf8().get_data()));
			break;
	}
	for (Ijr::HostAwaitable &waiter : future->waiters) {
		waiter.complete(host_value);
	}
	future->waiters.clear();
}

void IjrInterpreterBridge::_invoke_async_callback(const Variant &p_callback, const Variant &p_value) {
	Variant value = p_value;
	const Variant *args[1] = { &value };
	Callable::CallError error;
	if (p_callback.get_type() == Variant::CALLABLE) {
		const Callable callback = p_callback;
		if (callback.is_valid()) {
			Variant return_value;
			callback.callp(args, 1, return_value, error);
		}
	} else if (p_callback.get_type() == Variant::STRING || p_callback.get_type() == Variant::STRING_NAME) {
		if (owner) {
			owner->callp(StringName(p_callback), args, 1, error);
		}
	} else if (p_callback.get_type() == Variant::INT) {
		// call_future(): the callback is the future handle.
		_complete_future((int)p_callback, p_value);
	}
}

Variant IjrInterpreterBridge::_call_impl(const StringName &p_method, const Variant **p_args, int p_argcount, const Variant &p_callback, Callable::CallError &r_error) {
	r_error.error = Callable::CallError::CALL_OK;
	if (!owner || !program) {
		r_error.error = Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL;
		return Variant();
	}
	HashMap<StringName, Function>::ConstIterator entry = functions.find(p_method);
	if (!entry) {
		r_error.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
		return Variant();
	}
	// By value: a hot reload during the run rebuilds the function table.
	const Function function = entry->value;

	std::unique_ptr<MutexLock<Mutex>> lock;
	if (_interpreter_depth == 0) {
		lock = std::make_unique<MutexLock<Mutex>>(_interpreter_mutex());
	}
	_interpreter_depth++;

	// The dispatch entry point is parsed once per (function, argument count);
	// argument values travel through the input stream, not through source
	// code, so the cached AST stays valid for every call.
	const StringName key = String(p_method) + ":" + itos(p_argcount);
	Ijr::FuncDecl *dispatch = _get_dispatch(key, function, p_argcount);
	if (!dispatch) {
		_interpreter_depth--;
		r_error.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
		return Variant();
	}

	const bool has_tree = _can_cooperate(function);
	const bool coops_live = !coop_calls.empty();

	// Cooperative runs: the await may span frames. Any call made while a run is
	// live must also be a run - a blocking run() closes every live run.
	if (coops_live || has_tree) {
		const std::shared_ptr<IjrCoopCall> call = _create_coop_call(p_method, function, dispatch, p_args, p_argcount, p_callback);
		const bool completed = _step_coop(call);
		if (!completed) {
			_connect_pump();
			_interpreter_depth--;
			return Variant(); // Suspended: the pump resumes it on a later frame.
		}
		// Completed in the first step: return its value like a blocking call.
		const bool coop_returned = call->returned;
		const std::string coop_result = call->result;
		_reap_coop_calls();
		_interpreter_depth--;
		if (!coop_returned) {
			r_error.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
			return Variant();
		}
		return _decode_return(coop_result, function.decl->ret);
	}

	// Blocking run (no cooperative run is live): the interpreter's static-field
	// storage keeps the script object, so nested calls share state.
	const std::vector<std::string> argv = {
		_ss(String::num_uint64((uint64_t)owner->get_instance_id())),
	};
	bool returned = false;
	std::string result;

	IjrHostInputBuffer input;
	if (p_args) {
		// Only the arguments the dispatch reads: leftover lines would be
		// consumed by a later inputl() (e.g. an engine call answer).
		const int consumed = _consumed_arg_count(*function.decl, p_argcount);
		for (int i = 0; i < consumed; i++) {
			const Ijr::TypeNode *type = _slot_type(*function.decl, i);
			const String text = type ? _arg_text(*p_args[i], *type) : _variant_to_text(*p_args[i]);
			input.push_line(_ss(_encode_answer(text)));
		}
	}
	IjrHostOutputBuffer output;
	output.print_handler = [](const std::string &p_text) {
		print_line(_gs(p_text));
	};
	output.host_handler = [this, &input](const std::string &p_op, const std::string &p_payload) {
		input.push_line(_ss(_encode_answer(_gs(_handle_host_op(p_op, p_payload)))));
	};
	output.return_handler = [&returned, &result](const std::string &p_payload) {
		returned = true;
		result = p_payload;
	};

	_install_dispatch(dispatch);

	IjrDebugFrame debug_frame;
	debug_frame.function = String(p_method);
	debug_frame.source = function.source_path;
	debug_frame.line = function.line;
	debug_frame.class_name = function.class_name;
	debug_frame.owner = owner;
	_debug_stack().push_back(debug_frame);

	std::ostringstream interpreter_errors;
	{
		IjrStreamGuard guard(&output, &input, interpreter_errors.rdbuf());
		IjrDebugContextGuard debug_guard(interpreter.get(), this);
		interpreter->setSourceName(_ss(function.source_path));
		interpreter->run(*program, argv);
	}
	_uninstall_dispatch(dispatch);
	_debug_stack().remove_at(_debug_stack().size() - 1);

	_interpreter_depth--;

	_report_errors(_gs(interpreter_errors.str()));

	const Variant ret = returned ? _decode_return(result, function.decl->ret) : Variant();
	if (p_callback.get_type() != Variant::NIL) {
		_invoke_async_callback(p_callback, ret);
	}
	if (!returned) {
		r_error.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
		return Variant();
	}
	return ret;
}

String IjrInterpreterBridge::variant_to_text(const Variant &p_value) {
	return _variant_to_text_basic(p_value);
}

Variant IjrInterpreterBridge::text_to_variant(const String &p_text, Variant::Type p_type) const {
	return _text_to_variant(p_text, p_type);
}
