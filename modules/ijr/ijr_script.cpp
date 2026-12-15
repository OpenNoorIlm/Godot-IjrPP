/**************************************************************************/
/*  ijr_script.cpp                                                        */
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

#include "ijr_script.h"

#include "ijr_bridge.h"
#include "ijr_instance.h"

#include "core/core_constants.h"
#include "core/io/file_access.h"
#include "core/io/resource_saver.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "scene/main/multiplayer_api.h"
#include "scene/main/multiplayer_peer.h"

#ifdef TOOLS_ENABLED
#include "core/object/editor_language.h"
#include "ijr_editor_language.h"
#endif // TOOLS_ENABLED

#include <exception>
#include <utility>

// Ijr++ front end, compiled into this module by SCsub from the parent
// checkout (`<IjrPP>/src`).
#include "lexer/lexer.hpp"
#include "parser/parser.hpp"
#include "sema/sema.hpp"

// ============================================================================
//  IjrScript
// ============================================================================

IjrScript::IjrScript() {
}

IjrScript::~IjrScript() {
}

bool IjrScript::can_instantiate() const {
	// A valid script is executed by the Ijr interpreter; see IjrScriptInstance.
	// In the editor (scripting disabled) only @tool scripts run, like GDScript.
#ifdef TOOLS_ENABLED
	return valid && (tool_mode || ScriptServer::is_scripting_enabled());
#else
	return valid;
#endif
}

Ref<Script> IjrScript::get_base_script() const {
	return Ref<Script>();
}

StringName IjrScript::get_global_name() const {
	return script_class_name;
}

bool IjrScript::inherits_script(const Ref<Script> &p_script) const {
	return p_script.ptr() == this;
}

StringName IjrScript::get_instance_base_type() const {
	// Declared with the ` @extends <GodotClass> comment directive, else Object.
	return base_type;
}

ScriptInstance *IjrScript::instance_create(Object *p_this) {
	ERR_FAIL_COND_V_MSG(!can_instantiate(), nullptr, "Cannot instantiate invalid Ijr script.");
	return memnew(IjrScriptInstance(Ref<IjrScript>(this), p_this));
}

PlaceHolderScriptInstance *IjrScript::placeholder_instance_create(Object *p_this) {
	PlaceHolderScriptInstance *si = memnew(PlaceHolderScriptInstance(IjrLanguage::get_singleton(), Ref<Script>(this), p_this));
	placeholders.insert(si);
	return si;
}

const IjrScript::FunctionInfo *IjrScript::get_function_info(const StringName &p_name) const {
	HashMap<StringName, FunctionInfo>::ConstIterator E = functions.find(p_name);
	return E ? &E->value : nullptr;
}

void IjrScript::_placeholder_erased(PlaceHolderScriptInstance *p_placeholder) {
	placeholders.erase(p_placeholder);
}

bool IjrScript::has_source_code() const {
	return !source.is_empty();
}

String IjrScript::get_source_code() const {
	return source;
}

void IjrScript::set_source_code(const String &p_code) {
	source = p_code;
}

// Reads the comment directives (comments are stripped by the lexer, so the
// source text is scanned):
//   ` @extends <Class>          base type of the script
//   ` @tool                     run in the editor too
//   ` @export_range(a, b[, s]) <field>   inspector range hint
//   ` @export_enum("A", "B") <field>     inspector enum hint
//   ` @export_multiline <field>          inspector multiline hint
void IjrScript::_scan_directives() {
	base_type = StringName("Object");
	base_type_error = String();
	tool_mode = false;
	member_hints.clear();
	rpc_config.clear();

	for (const String &line : source.split("\n")) {
		const String stripped = line.strip_edges();
		if (!stripped.begins_with("`")) {
			continue;
		}
		const String comment = stripped.substr(1).strip_edges();
		if (comment == "@tool") {
			tool_mode = true;
			continue;
		}
		if (comment.begins_with("@extends") || comment.begins_with("@base")) {
			String declared = comment.begins_with("@extends") ? comment.substr(8).strip_edges() : comment.substr(5).strip_edges();
			declared = declared.get_slicec(' ', 0);
			if (!ClassDB::class_exists(declared)) {
				base_type_error = vformat("Unknown Godot class '%s' in @extends directive.", declared);
				continue;
			}
			base_type = declared;
			continue;
		}
		if (comment.begins_with("@rpc")) {
			// @rpc("any_peer", "call_local", "reliable") method
			const int open = comment.find("(");
			const int close = comment.rfind(")");
			if (open < 0 || close <= open) {
				continue;
			}
			const String method_name = comment.substr(close + 1).strip_edges().get_slicec(' ', 0);
			if (method_name.is_empty()) {
				continue;
			}
			Dictionary config;
			config["rpc_mode"] = (int)MultiplayerAPI::RPC_MODE_AUTHORITY;
			config["call_local"] = false;
			config["transfer_mode"] = (int)MultiplayerPeer::TRANSFER_MODE_RELIABLE;
			config["channel"] = 0;
			for (const String &argument : comment.substr(open + 1, close - open - 1).split(",")) {
				const String arg = argument.strip_edges().trim_prefix("\"").trim_suffix("\"");
				if (arg == "any_peer") {
					config["rpc_mode"] = (int)MultiplayerAPI::RPC_MODE_ANY_PEER;
				} else if (arg == "authority") {
					config["rpc_mode"] = (int)MultiplayerAPI::RPC_MODE_AUTHORITY;
				} else if (arg == "call_local") {
					config["call_local"] = true;
				} else if (arg == "call_remote") {
					config["call_local"] = false;
				} else if (arg == "reliable") {
					config["transfer_mode"] = (int)MultiplayerPeer::TRANSFER_MODE_RELIABLE;
				} else if (arg == "unreliable") {
					config["transfer_mode"] = (int)MultiplayerPeer::TRANSFER_MODE_UNRELIABLE;
				} else if (arg == "unreliable_ordered") {
					config["transfer_mode"] = (int)MultiplayerPeer::TRANSFER_MODE_UNRELIABLE_ORDERED;
				} else if (arg.is_valid_int()) {
					config["channel"] = arg.to_int();
				}
			}
			rpc_config[method_name] = config;
			continue;
		}
		if (!comment.begins_with("@export_")) {
			continue;
		}

		// @export_<kind>[(args)] <field>
		const String kind = comment.substr(8).get_slicec('(', 0).get_slicec(' ', 0);
		String hint_args;
		String rest;
		if (comment.contains("(")) {
			const int open = comment.find("(");
			const int close = comment.rfind(")");
			if (close > open) {
				hint_args = comment.substr(open + 1, close - open - 1);
				rest = comment.substr(close + 1).strip_edges();
			}
		} else {
			rest = comment.substr(8 + kind.length()).strip_edges();
		}
		if (rest.is_empty()) {
			continue;
		}
		const StringName field_name = rest.get_slicec(' ', 0);

		if (kind == "range") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_RANGE, hint_args.replace(" ", ""));
		} else if (kind == "enum") {
			String values = hint_args.replace("\"", "").replace(" ", "");
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_ENUM, values);
		} else if (kind == "multiline") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_MULTILINE_TEXT, String());
		} else if (kind == "flags") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_FLAGS, hint_args.replace("\"", "").replace(" ", ""));
		} else if (kind == "file") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_FILE, hint_args.replace("\"", ""));
		} else if (kind == "dir") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_DIR, String());
		} else if (kind == "global_file") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_GLOBAL_FILE, hint_args.replace("\"", ""));
		} else if (kind == "global_dir") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_GLOBAL_DIR, String());
		} else if (kind == "color_no_alpha") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_COLOR_NO_ALPHA, String());
		} else if (kind == "node_path") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_NODE_PATH_VALID_TYPES, hint_args.replace("\"", "").replace(" ", ""));
		} else if (kind == "placeholder") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_PLACEHOLDER_TEXT, hint_args.replace("\"", ""));
		} else if (kind == "exp_easing") {
			member_hints[field_name] = Pair<PropertyHint, String>(PROPERTY_HINT_EXP_EASING, String());
		}
	}
}

static Variant::Type _ijr_type_to_variant(const Ijr::TypeNode &p_type) {
	const String name = p_type.names.empty() ? String() : String::utf8(p_type.names[0].c_str());
	if (name == "int") {
		return Variant::INT;
	}
	if (name == "float") {
		return Variant::FLOAT;
	}
	if (name == "bool") {
		return Variant::BOOL;
	}
	if (name == "str" || name == "string" || name == "String") {
		return Variant::STRING;
	}
	const Variant::Type builtin = Variant::get_type_by_name(name);
	return builtin == Variant::VARIANT_MAX ? Variant::NIL : builtin;
}

// Parses a snippet and merges its declarations into `p_program`. Names of
// the added functions are recorded in `r_injected`.
static Error _merge_source(Ijr::Program &p_program, const String &p_source, HashSet<StringName> *r_injected = nullptr) {
	try {
		Lexer lexer(p_source.utf8().get_data());
		std::vector<Token> tokens = lexer.tokenize();
		Parser parser(std::move(tokens));
		std::unique_ptr<Ijr::Program> sub = parser.parse_program();
		for (std::unique_ptr<Ijr::ClassDecl> &cls : sub->classes) {
			for (std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
				if (r_injected) {
					r_injected->insert(String::utf8(func->name.c_str()));
				}
			}
			p_program.classes.push_back(std::move(cls));
		}
		for (std::unique_ptr<Ijr::FuncDecl> &func : sub->free_funcs) {
			if (r_injected) {
				r_injected->insert(String::utf8(func->name.c_str()));
			}
			p_program.free_funcs.push_back(std::move(func));
		}
	} catch (const std::exception &e) {
		ERR_PRINT(vformat("Ijr: cannot compile injected code: %s", e.what()));
		return FAILED;
	} catch (...) {
		ERR_PRINT("Ijr: cannot compile injected code.");
		return FAILED;
	}
	return OK;
}

// The parser turns `emit sig(x)` into `sig.emit(x)`, which the interpreter
// cannot resolve (signal fields have no runtime object). Rewrite the tokens to
// `__ijr_emit_signal("sig", x)` before parsing so the natural form works.
void ijr_rewrite_emit_tokens(std::vector<Token> &r_tokens) {
	std::vector<Token> out;
	out.reserve(r_tokens.size());
	for (size_t i = 0; i < r_tokens.size(); i++) {
		const Token &token = r_tokens[i];
		if (token.kind != TokenKind::EMIT_KW) {
			out.push_back(token);
			continue;
		}
		size_t j = i + 1;
		if (j + 1 < r_tokens.size() && r_tokens[j].kind == TokenKind::SELF_KW && r_tokens[j + 1].kind == TokenKind::DOT) {
			j += 2; // emit self.sig(x)
		}
		if (j + 1 >= r_tokens.size() || r_tokens[j].kind != TokenKind::IDENT || r_tokens[j + 1].kind != TokenKind::LPAREN) {
			out.push_back(token); // Not the expected shape: let the parser complain.
			continue;
		}
		const std::string signal_name = r_tokens[j].text;
		int depth = 0;
		size_t close = 0;
		bool closed = false;
		for (size_t k = j + 1; k < r_tokens.size(); k++) {
			if (r_tokens[k].kind == TokenKind::LPAREN) {
				depth++;
			} else if (r_tokens[k].kind == TokenKind::RPAREN) {
				depth--;
				if (depth == 0) {
					close = k;
					closed = true;
					break;
				}
			}
		}
		if (!closed) {
			out.push_back(token);
			continue;
		}

		Token fn;
		fn.kind = TokenKind::IDENT;
		fn.text = "__ijr_emit_signal";
		fn.line = token.line;
		fn.col = token.col;
		Token open = fn;
		open.kind = TokenKind::LPAREN;
		open.text = "(";
		Token name = fn;
		name.kind = TokenKind::STRING_LIT;
		name.text = signal_name;
		out.push_back(fn);
		out.push_back(open);
		out.push_back(name);
		if (close > j + 2) {
			Token comma = fn;
			comma.kind = TokenKind::COMMA;
			comma.text = ",";
			out.push_back(comma);
			for (size_t k = j + 2; k < close; k++) {
				out.push_back(r_tokens[k]);
			}
		}
		Token close_tok = fn;
		close_tok.kind = TokenKind::RPAREN;
		close_tok.text = ")";
		out.push_back(close_tok);
		i = close;
	}
	r_tokens = std::move(out);
}

Ijr::ClassDecl *IjrScript::_find_script_class(const Ijr::Program &p_program, const String &p_class_name) const {
	if (p_program.classes.empty()) {
		return nullptr;
	}
	// 1. The class named like the file.
	if (!p_class_name.is_empty()) {
		for (const std::unique_ptr<Ijr::ClassDecl> &cls : p_program.classes) {
			if (String::utf8(cls->name.c_str()).nocasecmp_to(p_class_name) == 0) {
				return cls.get();
			}
		}
	}
	// 2. The class that implements engine entry points.
	static const char *const entry_points[] = { "_ready", "_process", "_physics_process", "_init", "_enter_tree", "_exit_tree", "_notification", "_input" };
	for (const std::unique_ptr<Ijr::ClassDecl> &cls : p_program.classes) {
		for (const std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
			for (const char *entry : entry_points) {
				if (func->name == entry) {
					return cls.get();
				}
			}
		}
	}
	// 3. Fallback: the first class.
	return p_program.classes.front().get();
}

// The parser does not record source lines, so function lines are recovered
// from the text (1-based; -1 when the function is not in the file).
int IjrScript::_find_function_line(const String &p_name) const {
	const Vector<String> lines = source.split("\n");
	const String needle = "func " + p_name + "(";
	for (int i = 0; i < lines.size(); i++) {
		if (lines[i].strip_edges().begins_with("`")) {
			continue; // A comment mentioning the function is not its line.
		}
		if (lines[i].find(needle) >= 0) {
			return i + 1;
		}
	}
	return -1;
}

// Field lines are recovered from the text as well (the parser keeps none):
// the first non-comment line that declares the name.
int IjrScript::_find_member_line(const String &p_name) const {
	const Vector<String> lines = source.split("\n");
	for (int i = 0; i < lines.size(); i++) {
		const String stripped = lines[i].strip_edges();
		if (stripped.begins_with("`") || stripped.begins_with("func ") || stripped.contains("func ")) {
			continue;
		}
		if (!stripped.contains(p_name)) {
			continue;
		}
		if (stripped.contains("=") || stripped.ends_with(p_name) || stripped.ends_with(p_name + ":")) {
			return i + 1;
		}
	}
	return -1;
}

// Parses an expression by wrapping it in a function and stealing the returned
// expression from the AST.
static Ijr::ExprPtr _parse_expression(const String &p_code) {
	try {
		Lexer lexer(("func __ijr_expr__() -> int:\n    return " + p_code + "\n").utf8().get_data());
		Parser parser(lexer.tokenize());
		std::unique_ptr<Ijr::Program> sub = parser.parse_program();
		if (!sub || sub->free_funcs.empty() || sub->free_funcs[0]->body.empty()) {
			return nullptr;
		}
		Ijr::ReturnStmt *ret = dynamic_cast<Ijr::ReturnStmt *>(sub->free_funcs[0]->body[0].get());
		if (!ret || !ret->value) {
			return nullptr;
		}
		return std::move(ret->value);
	} catch (...) {
		return nullptr;
	}
}

// Extended member type mapping: basic types, array[T] and Godot classes.
struct MemberType {
	Variant::Type type = Variant::NIL;
	bool is_array = false;
	Variant::Type element_type = Variant::NIL;
	String element_class;
	String class_name;
};

static MemberType _member_type(const Ijr::TypeNode &p_type) {
	MemberType out;
	if (p_type.names.empty()) {
		return out;
	}
	const String name = String::utf8(p_type.names[0].c_str());
	if (name == "array") {
		out.type = Variant::ARRAY;
		out.is_array = true;
		if (!p_type.generics.empty()) {
			const Ijr::TypeNode &element = *p_type.generics[0];
			out.element_type = _ijr_type_to_variant(element);
			if (out.element_type == Variant::NIL && !element.names.empty()) {
				const String element_name = String::utf8(element.names[0].c_str());
				if (ClassDB::class_exists(element_name)) {
					out.element_type = Variant::OBJECT;
					out.element_class = element_name;
				}
			}
		}
		return out;
	}
	const Variant::Type basic = _ijr_type_to_variant(p_type);
	if (basic != Variant::NIL) {
		out.type = basic;
		return out;
	}
	if (ClassDB::class_exists(name)) {
		out.type = Variant::OBJECT;
		out.class_name = name;
		return out;
	}
	const Variant::Type builtin = Variant::get_type_by_name(name);
	switch (builtin) {
		case Variant::VECTOR2:
		case Variant::VECTOR2I:
			out.type = Variant::VECTOR2;
			break;
		case Variant::VECTOR3:
		case Variant::VECTOR3I:
			out.type = Variant::VECTOR3;
			break;
		case Variant::COLOR:
		case Variant::RECT2:
		case Variant::RECT2I:
		case Variant::AABB:
		case Variant::TRANSFORM2D:
		case Variant::TRANSFORM3D:
		case Variant::QUATERNION:
		case Variant::BASIS:
		case Variant::PLANE:
		case Variant::PROJECTION:
		case Variant::NODE_PATH:
		case Variant::STRING_NAME:
			out.type = builtin;
			break;
		default:
			break;
	}
	return out;
}

// Generates the getter/setter pair the engine uses for one member.
static void _append_member_accessors(String &r_glue, const IjrScript::MemberInfo &p_member, const String &p_self_fn) {
	const String field = String(p_member.name);
	const String self = p_self_fn + "()";

	if (p_member.info.type == Variant::ARRAY) {
		// Arrays cross as length-prefixed fields of the element texts.
		const String conv = p_member.element_type == Variant::INT ? "int(parts[i])"
				: p_member.element_type == Variant::FLOAT           ? "float(parts[i])"
				: p_member.element_type == Variant::BOOL            ? "parts[i] == \"true\""
																   : "parts[i]";
		r_glue += "func " + p_member.getter + "() -> str:\n";
		r_glue += "    target := " + self + "." + field + "\n";
		r_glue += "    parts := []\n";
		r_glue += "    for (int i = 0; i < target.size(); i++):\n";
		r_glue += "        parts.push_back(str(target[i]))\n";
		r_glue += "    return __ijr_fields(parts)\n\n";
		r_glue += "func " + p_member.setter + "(value: str) -> nothing:\n";
		r_glue += "    parts := __ijr_unfields(value)\n";
		r_glue += "    target := " + self + "." + field + "\n";
		r_glue += "    target.clear()\n";
		r_glue += "    for (int i = 0; i < parts.size(); i++):\n";
		r_glue += "        target.push_back(" + conv + ")\n";
		r_glue += "    " + self + "." + field + " = target\n\n";
		return;
	}

	String ijr_type = "str";
	if (p_member.info.type == Variant::INT) {
		ijr_type = "int";
	} else if (p_member.info.type == Variant::FLOAT) {
		ijr_type = "float";
	} else if (p_member.info.type == Variant::BOOL) {
		ijr_type = "bool";
	} else if (p_member.info.type == Variant::VECTOR2) {
		ijr_type = "Vector2";
	} else if (p_member.info.type == Variant::VECTOR3) {
		ijr_type = "Vector3";
	} else {
		for (const char *name : { "Color", "Rect2", "Rect2i", "AABB", "Transform2D", "Transform3D", "Quaternion", "Basis", "Plane", "Projection" }) {
			if (p_member.info.type == Variant::get_type_by_name(name)) {
				ijr_type = name;
			}
		}
	}
	r_glue += "func " + p_member.getter + "() -> " + ijr_type + ":\n    return " + self + "." + field + "\n\n";
	r_glue += "func " + p_member.setter + "(" + ijr_type + "(value)) -> nothing:\n    " + self + "." + field + " = value\n\n";
}

void IjrScript::_parse_source() {
	methods.clear();
	method_lines.clear();
	functions.clear();
	members.clear();
	signal_infos.clear();
	member_defaults.clear();
	member_lines.clear();
	script_class_name = StringName();

	HashSet<StringName> injected;
	std::unique_ptr<Ijr::Program> parsed;
	try {
		Lexer lexer(source.utf8().get_data());
		std::vector<Token> tokens = lexer.tokenize();
		ijr_rewrite_emit_tokens(tokens);
		Parser parser(std::move(tokens));
		parsed = parser.parse_program();

		Ijr::SemanticChecker checker;
		checker.check(*parsed);

		// Every class of the file is a script class: each gets a persistent
		// object, its methods are dispatchable and its fields are properties.
		std::vector<Ijr::ClassDecl *> script_classes;
		for (std::unique_ptr<Ijr::ClassDecl> &cls : parsed->classes) {
			script_classes.push_back(cls.get());
		}
		const Ijr::ClassDecl *primary = _find_script_class(*parsed, path.get_file().get_basename());
		if (primary) {
			script_class_name = String::utf8(primary->name.c_str());
		}

		HashSet<StringName> member_names;
		HashSet<StringName> signal_names;
		for (Ijr::ClassDecl *script_class : script_classes) {
			// `self` gets the engine helpers (get_name(), call_method(), ...).
			bool inherits_engine = false;
			for (const std::string &base : script_class->inherits) {
				if (base == "__IjrEngine") {
					inherits_engine = true;
					break;
				}
			}
			if (!inherits_engine) {
				script_class->inherits.push_back("__IjrEngine");
			}

			const String owner_class = String::utf8(script_class->name.c_str());

			// Static int fields of the class (`static int MODE_IDLE = 0`) can
			// name the values of an int member (`int mode`).
			Vector<String> static_ints;
			for (const std::unique_ptr<Ijr::FieldDecl> &field : script_class->fields) {
				if (field->is_static && _member_type(field->type).type == Variant::INT) {
					static_ints.push_back(String::utf8(field->name.c_str()));
				}
			}

			for (const std::unique_ptr<Ijr::FieldDecl> &field : script_class->fields) {
				const StringName field_name = String::utf8(field->name.c_str());
				member_lines[field_name] = _find_member_line(String(field_name));
				if (field->is_signal) {
					if (signal_names.has(field_name)) {
						continue;
					}
					signal_names.insert(field_name);
					MethodInfo mi;
					mi.name = field_name;
					const Variant::Type type = _ijr_type_to_variant(field->type);
					if (type != Variant::NIL) {
						mi.arguments.push_back(PropertyInfo(type, "value"));
					}
					signal_infos.push_back(mi);
					continue;
				}
				if (field->is_static) {
					continue;
				}
				if (member_names.has(field_name)) {
					WARN_PRINT(vformat("Ijr: duplicate member '%s' (class '%s'), keeping the first.", field_name, owner_class));
					continue;
				}
				const MemberType mtype = _member_type(field->type);
				if (mtype.type == Variant::NIL) {
					continue; // Not representable as a Godot property.
				}
				if (!field->init) {
					// Vector fields default to a usable object, not null.
					if (mtype.type == Variant::VECTOR2) {
						field->init = _parse_expression("__ijr_vec2(0.0, 0.0)");
					} else if (mtype.type == Variant::VECTOR3) {
						field->init = _parse_expression("__ijr_vec3(0.0, 0.0, 0.0)");
					} else if (mtype.type == Variant::COLOR) {
						field->init = _parse_expression("__ijr_color(0.0, 0.0, 0.0, 1.0)");
					} else if (mtype.type == Variant::RECT2 || mtype.type == Variant::RECT2I) {
						field->init = _parse_expression("rect2(\"\")");
					} else if (mtype.type == Variant::TRANSFORM2D) {
						field->init = _parse_expression("transform2d(\"\")");
					} else if (mtype.type == Variant::TRANSFORM3D) {
						field->init = _parse_expression("transform3d(\"\")");
					} else if (mtype.type == Variant::AABB) {
						field->init = _parse_expression("aabb(\"\")");
					} else if (mtype.type == Variant::QUATERNION) {
						field->init = _parse_expression("quaternion(\"\")");
					} else if (mtype.type == Variant::BASIS) {
						field->init = _parse_expression("basis(\"\")");
					} else if (mtype.type == Variant::PLANE) {
						field->init = _parse_expression("plane(\"\")");
					} else if (mtype.type == Variant::PROJECTION) {
						field->init = _parse_expression("projection(\"\")");
					}
				}

				MemberInfo member;
				member.name = field_name;
				member.owner_class = owner_class;
				member.is_array = mtype.is_array;
				member.element_type = mtype.element_type;

				PropertyHint hint = PROPERTY_HINT_NONE;
				String hint_string;
				HashMap<StringName, Pair<PropertyHint, String>>::ConstIterator hint_entry = member_hints.find(field_name);
				if (hint_entry) {
					hint = hint_entry->value.first;
					hint_string = hint_entry->value.second;
				}
				// Enum from the class constants: `MODE_IDLE`, `MODE_RUN` for `mode`.
				if (hint == PROPERTY_HINT_NONE && mtype.type == Variant::INT) {
					const String prefix = String(field_name).to_upper() + "_";
					Vector<String> values;
					for (const String &static_name : static_ints) {
						if (static_name.begins_with(prefix)) {
							values.push_back(static_name.substr(prefix.length()));
						}
					}
					if (!values.is_empty()) {
						hint = PROPERTY_HINT_ENUM;
						for (int i = 0; i < values.size(); i++) {
							if (i > 0) {
								hint_string += ",";
							}
							hint_string += values[i];
						}
					}
				}
				// Arrays carry their element type (and any element hint) in the
				// typed-array hint string: "<type>[/<hint>:<hint_string>]:".
				if (mtype.is_array) {
					const Variant::Type element = mtype.element_type == Variant::NIL ? Variant::STRING : mtype.element_type;
					String encoded = itos((int)element);
					if (element == Variant::OBJECT && !mtype.element_class.is_empty()) {
						encoded += "/" + itos((int)PROPERTY_HINT_RESOURCE_TYPE) + ":" + mtype.element_class;
					} else if (hint != PROPERTY_HINT_NONE) {
						encoded += "/" + itos((int)hint) + ":" + hint_string;
					} else {
						encoded += ":";
					}
					hint = PROPERTY_HINT_TYPE_STRING;
					hint_string = encoded;
				}
				member.info = PropertyInfo(mtype.type, field_name, hint, hint_string, PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_SCRIPT_VARIABLE, mtype.class_name);
				member.getter = "__ijr_member_get_" + owner_class + "_" + String(field_name);
				member.setter = "__ijr_member_set_" + owner_class + "_" + String(field_name);
				members.push_back(member);
				member_names.insert(field_name);

				if (field->init) {
					Variant value;
					bool ok = true;
					if (const Ijr::IntLit *int_lit = dynamic_cast<const Ijr::IntLit *>(field->init.get())) {
						value = (int64_t)int_lit->value;
					} else if (const Ijr::FloatLit *float_lit = dynamic_cast<const Ijr::FloatLit *>(field->init.get())) {
						value = float_lit->value;
					} else if (const Ijr::BoolLit *bool_lit = dynamic_cast<const Ijr::BoolLit *>(field->init.get())) {
						value = bool_lit->value;
					} else if (const Ijr::StrLit *str_lit = dynamic_cast<const Ijr::StrLit *>(field->init.get())) {
						value = String::utf8(str_lit->value.c_str());
					} else {
						ok = false;
					}
					if (ok) {
						member_defaults[field_name] = value;
					}
				}
			}
		}

		// Inject the host binding helpers (owner access, engine calls, the
		// __IjrEngine proxy). They are merged after the check so user code is
		// validated on its own.
		if (_merge_source(*parsed, IjrInterpreterBridge::get_prelude_source(), &injected) != OK) {
			throw std::runtime_error("cannot compile the host prelude");
		}

		// Per-script glue: one persistent object per class and attached
		// object, the self accessors and the member accessors.
		if (!script_classes.empty()) {
			String glue = "class __IjrHolder:\n";
			for (const Ijr::ClassDecl *cls : script_classes) {
				const String class_name = String::utf8(cls->name.c_str());
				glue += "    static " + class_name + " obj_" + class_name + " = " + class_name + "()\n";
			}
			glue += "\n";
			for (const Ijr::ClassDecl *cls : script_classes) {
				const String class_name = String::utf8(cls->name.c_str());
				glue += "func __ijr_self_" + class_name + "() -> " + class_name + "*:\n    return __IjrHolder::obj_" + class_name + "\n\n";
			}
			if (primary) {
				glue += "func __ijr_self() -> " + String(script_class_name) + "*:\n    return __ijr_self_" + String(script_class_name) + "()\n\n";
			}
			for (const MemberInfo &member : members) {
				_append_member_accessors(glue, member, "__ijr_self_" + String(member.owner_class));
			}
			if (_merge_source(*parsed, glue, &injected) != OK) {
				throw std::runtime_error("cannot compile the script glue");
			}
		}
	} catch (const std::exception &e) {
		valid = false;
		last_error = String::utf8(e.what());
		return;
	} catch (...) {
		valid = false;
		last_error = "unknown Ijr++ parse error";
		return;
	}

	// Swap in the new program. Instances that are still alive keep executing
	// the program they were created with.
	if (program) {
		retired_programs.push_back(std::move(program));
	}
	program = std::move(parsed);

	// Free functions first, then the script classes' methods (a class is the
	// script's body, so it wins on a name clash; the later class wins too).
	for (std::unique_ptr<Ijr::FuncDecl> &func : program->free_funcs) {
		FunctionInfo info;
		info.decl = func.get();
		info.line = _find_function_line(String::utf8(func->name.c_str()));
		info.source_path = path;
		functions[String::utf8(func->name.c_str())] = info;
	}
	for (const std::unique_ptr<Ijr::ClassDecl> &cls : program->classes) {
		if (cls->name == "__IjrEngine") {
			continue; // Proxy helpers are not script entry points.
		}
		for (const std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
			FunctionInfo info;
			info.decl = func.get();
			info.class_method = true;
			info.class_name = String::utf8(cls->name.c_str());
			info.is_static = func->is_static;
			info.line = _find_function_line(String::utf8(func->name.c_str()));
			info.source_path = path;
			functions[String::utf8(func->name.c_str())] = info;
		}
	}

	for (const KeyValue<StringName, FunctionInfo> &entry : functions) {
		const Ijr::FuncDecl &func = *entry.value.decl;
		const StringName func_name = entry.key;
		if (injected.has(func_name)) {
			continue; // Host plumbing, not part of the script's public API.
		}

		MethodInfo mi;
		mi.name = func_name;
		for (const Ijr::ParamNode &param : func.params) {
			if (param.kind == Ijr::ParamKind::Self) {
				continue;
			}
			if (!param.name.empty()) {
				mi.arguments.push_back(PropertyInfo(Variant::NIL, String::utf8(param.name.c_str())));
			}
			for (const std::string &group_name : param.group) {
				mi.arguments.push_back(PropertyInfo(Variant::NIL, String::utf8(group_name.c_str())));
			}
		}
		methods[func_name] = mi;
		method_lines[func_name] = entry.value.line;
	}

	for (const KeyValue<Variant, Variant> &entry : rpc_config) {
		if (!functions.has(entry.key)) {
			WARN_PRINT(vformat("Ijr: @rpc names unknown method '%s'.", entry.key));
		}
	}

	valid = true;
	last_error = base_type_error;
}

Error IjrScript::reload(bool p_keep_state) {
	if (reloading) {
		return OK;
	}
	reloading = true;

	// Keep the last good script state: a reload that fails to parse must not
	// wipe the methods and properties of instances still running the old
	// program (the editor reports the error separately). Godot's HashMap is
	// move-only, so the state is moved aside and moved back on failure.
	const bool was_valid = valid;
	HashMap<StringName, MethodInfo> old_methods = std::move(methods);
	HashMap<StringName, int> old_method_lines = std::move(method_lines);
	HashMap<StringName, FunctionInfo> old_functions = std::move(functions);
	Vector<MemberInfo> old_members = std::move(members);
	Vector<MethodInfo> old_signal_infos = std::move(signal_infos);
	HashMap<StringName, Variant> old_member_defaults = std::move(member_defaults);
	HashMap<StringName, int> old_member_lines = std::move(member_lines);
	const Dictionary old_rpc_config = rpc_config;
	const StringName old_script_class_name = script_class_name;
	const StringName old_base_type = base_type;
	const bool old_tool_mode = tool_mode;

	valid = false;
	last_error = String();
	_scan_directives();
	_parse_source();
	const bool parsed_ok = valid;

	IjrLanguage *language = IjrLanguage::get_singleton();
	if (language) {
		language->set_last_error(last_error);
	}

	if (!parsed_ok) {
		valid = was_valid;
		methods = std::move(old_methods);
		method_lines = std::move(old_method_lines);
		functions = std::move(old_functions);
		members = std::move(old_members);
		signal_infos = std::move(old_signal_infos);
		member_defaults = std::move(old_member_defaults);
		member_lines = std::move(old_member_lines);
		rpc_config = old_rpc_config;
		script_class_name = old_script_class_name;
		base_type = old_base_type;
		tool_mode = old_tool_mode;

		int line = 1;
		const int line_pos = last_error.rfind(" at line ");
		if (line_pos >= 0) {
			line = last_error.substr(line_pos + 9).to_int();
		}
		const String source_path = path.is_empty() ? String("built-in") : path;
		_err_print_error("IjrScript::reload", source_path.utf8().get_data(), line, ("Parse Error: " + last_error).utf8().get_data(), false, ERR_HANDLER_SCRIPT);
	} else if (!last_error.is_empty()) {
		_err_print_error("IjrScript::reload", path.utf8().get_data(), 1, last_error.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
	}

	if (parsed_ok) {
		// Hot reload: live instances switch to the new program. Their script
		// object (and its fields) lives in the interpreter's static storage,
		// keyed by name, so the state survives if the class is unchanged.
		for (IjrScriptInstance *instance : instances) {
			instance->reload_program();
		}
	}

	reloading = false;
	return parsed_ok ? OK : ERR_PARSE_ERROR;
}

#ifdef TOOLS_ENABLED
StringName IjrScript::get_doc_class_name() const {
	return get_global_name();
}

Vector<DocData::ClassDoc> IjrScript::get_documentation() const {
	return Vector<DocData::ClassDoc>();
}

String IjrScript::get_class_icon_path() const {
	return String();
}
#endif // TOOLS_ENABLED

bool IjrScript::has_method(const StringName &p_method) const {
	return methods.has(p_method);
}

MethodInfo IjrScript::get_method_info(const StringName &p_method) const {
	HashMap<StringName, MethodInfo>::ConstIterator E = methods.find(p_method);
	if (!E) {
		return MethodInfo();
	}
	return E->value;
}

bool IjrScript::is_tool() const {
	return tool_mode;
}

bool IjrScript::is_script_valid() const {
	return valid;
}

bool IjrScript::is_abstract() const {
	return false;
}

ScriptLanguage *IjrScript::get_language() const {
	return IjrLanguage::get_singleton();
}

bool IjrScript::has_script_signal(const StringName &p_signal) const {
	for (const MethodInfo &signal : signal_infos) {
		if (signal.name == p_signal) {
			return true;
		}
	}
	return false;
}

void IjrScript::get_script_signal_list(List<MethodInfo> *r_signals) const {
	for (const MethodInfo &signal : signal_infos) {
		r_signals->push_back(signal);
	}
}

bool IjrScript::get_property_default_value(const StringName &p_property, Variant &r_value) const {
	HashMap<StringName, Variant>::ConstIterator E = member_defaults.find(p_property);
	if (!E) {
		return false;
	}
	r_value = E->value;
	return true;
}

void IjrScript::get_script_method_list(List<MethodInfo> *r_list) const {
	for (const KeyValue<StringName, MethodInfo> &E : methods) {
		r_list->push_back(E.value);
	}
}

void IjrScript::get_script_property_list(List<PropertyInfo> *r_list) const {
	for (const MemberInfo &member : members) {
		r_list->push_back(member.info);
	}
}

int IjrScript::get_member_line(const StringName &p_member) const {
	HashMap<StringName, int>::ConstIterator E = method_lines.find(p_member);
	if (E) {
		return E->value;
	}
	HashMap<StringName, int>::ConstIterator M = member_lines.find(p_member);
	return M ? M->value : -1;
}

const Variant IjrScript::get_rpc_config() const {
	return rpc_config;
}

void IjrScript::_bind_methods() {
	// Everything user-visible comes from the Script base class bindings.
}

Error IjrScript::load_source_code(const String &p_path) {
	Error err;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ, &err);
	if (err) {
		ERR_FAIL_V_MSG(err, vformat("Cannot open Ijr script '%s'.", p_path));
	}
	source = file->get_as_utf8_string();
	path = p_path;
	return OK;
}

// ============================================================================
//  IjrLanguage
// ============================================================================

IjrLanguage *IjrLanguage::singleton = nullptr;

IjrLanguage::IjrLanguage() {
	ERR_FAIL_COND(singleton);
	singleton = this;

#ifdef TOOLS_ENABLED
	editor_language = memnew(IjrEditorLanguage);
#endif // TOOLS_ENABLED
}

IjrLanguage::~IjrLanguage() {
#ifdef TOOLS_ENABLED
	if (editor_language) {
		memdelete(editor_language);
		editor_language = nullptr;
	}
#endif // TOOLS_ENABLED
	singleton = nullptr;
}

String IjrLanguage::get_name() const {
	return "Ijr";
}

/* LANGUAGE FUNCTIONS */

void IjrLanguage::init() {
	// Populate the same core constants every script language gets access to.
	// Nothing executes them yet, but they are visible to the debugger.
	const int core_constant_count = CoreConstants::get_global_constant_count();
	for (int i = 0; i < core_constant_count; i++) {
		add_global_constant(StringName(CoreConstants::get_global_constant_name(i)), CoreConstants::get_global_constant_value(i));
	}

#ifdef TOOLS_ENABLED
	// Headless CI aid: exercise the editor language without the editor UI.
	if (OS::get_singleton() && OS::get_singleton()->has_environment("IJR_EDITOR_SELFTEST")) {
		ijr_editor_language_selftest();
	}
#endif // TOOLS_ENABLED
}

String IjrLanguage::get_type() const {
	return "Ijr";
}

String IjrLanguage::get_extension() const {
	return "ijr";
}

void IjrLanguage::finish() {
	global_constants.clear();
}

/* EDITOR FUNCTIONS */

#ifdef TOOLS_ENABLED
EditorLanguage *IjrLanguage::get_editor_language() {
	return editor_language;
}
#endif // TOOLS_ENABLED

Vector<String> IjrLanguage::get_reserved_words() const {
	static const Vector<String> keywords = {
		"and",
		"array",
		"alloc",
		"break",
		"call",
		"class",
		"continue",
		"data",
		"delete",
		"else",
		"emit",
		"ERROR",
		"Except",
		"false",
		"for",
		"free",
		"from",
		"func",
		"if",
		"import",
		"include",
		"inherits",
		"new",
		"not",
		"null",
		"or",
		"out",
		"property",
		"ref",
		"return",
		"Risk",
		"scoped",
		"self",
		"signal",
		"simd",
		"static",
		"true",
		"Try",
		"using",
		"while",
	};
	return keywords;
}

bool IjrLanguage::is_control_flow_keyword(const String &p_string) const {
	return p_string == "break" || p_string == "continue" || p_string == "else" ||
			p_string == "for" || p_string == "if" || p_string == "return" ||
			p_string == "while";
}

Vector<String> IjrLanguage::get_comment_delimiters() const {
	static const Vector<String> delimiters = { "`" };
	return delimiters;
}

Vector<String> IjrLanguage::get_doc_comment_delimiters() const {
	// Ijr++ has no doc-comment syntax.
	return Vector<String>();
}

Vector<String> IjrLanguage::get_string_delimiters() const {
	static const Vector<String> delimiters = {
		"\" \"",
		"f\" \"",
	};
	return delimiters;
}

Ref<Script> IjrLanguage::make_template(const String &p_template, const String &p_class_name, const String &p_base_class_name) const {
	Ref<IjrScript> script;
	script.instantiate();

	if (p_template.is_empty()) {
		// Ijr++ has no `extends`: the Godot base class comes from the
		// ` @extends <Class> comment directive (or defaults to Object).
		String code = "` " + p_class_name + " (" + p_base_class_name + ")\n";
		code += "` @extends " + (p_base_class_name.is_empty() ? String("Node") : p_base_class_name) + "\n\n";
		code += "func _ready() -> nothing:\n    ` TODO: implement.\n    return\n";
		script->set_source_code(code);
	} else {
		script->set_source_code(p_template);
	}

	return script;
}

bool IjrLanguage::supports_builtin_mode() const {
	return true;
}

static String _map_godot_type_to_ijr(const String &p_type) {
	const String type = p_type.strip_edges();
	if (type == "String" || type == "StringName" || type == "NodePath") {
		return "str";
	}
	if (type == "bool") {
		return "bool";
	}
	if (type == "int") {
		return "int";
	}
	if (type == "float") {
		return "float";
	}
	if (type.is_empty()) {
		return String();
	}
	// Unknown Godot types are kept verbatim; the user can fix them up.
	return type;
}

String IjrLanguage::make_function(const String &p_class, const String &p_name, const PackedStringArray &p_args) const {
	String result = "func " + p_name + "(";
	for (int i = 0; i < p_args.size(); i++) {
		if (i > 0) {
			result += ", ";
		}

		const String arg = p_args[i];
		const String arg_name = arg.get_slicec(':', 0).strip_edges();
		const String arg_type = _map_godot_type_to_ijr(arg.contains(":") ? arg.substr(arg.find(":") + 1) : String());
		if (arg_type.is_empty()) {
			result += arg_name;
		} else {
			result += arg_type + "(" + arg_name + ")";
		}
	}
	result += ") -> nothing:\n    ` TODO: implement.\n    return\n";
	return result;
}

void IjrLanguage::add_global_constant(const StringName &p_variable, const Variant &p_value) {
	global_constants[p_variable] = p_value;
}

// Global classes (`class_name`): the editor asks every language which script
// classes to register project-wide.
bool IjrLanguage::handles_global_class_type(const String &p_type) const {
	return p_type == "IjrScript";
}

String IjrLanguage::get_global_class_name(const String &p_path, String *r_base_type, String *r_icon_path, bool *r_is_abstract, bool *r_is_tool) const {
	if (r_base_type) {
		*r_base_type = "Object";
	}
	if (r_is_abstract) {
		*r_is_abstract = false;
	}
	if (r_is_tool) {
		*r_is_tool = false;
	}

	Error err;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ, &err);
	if (err) {
		return String();
	}
	const String source = file->get_as_utf8_string();

	String class_name;
	try {
		Lexer lexer(source.utf8().get_data());
		std::vector<Token> tokens = lexer.tokenize();
		Parser parser(std::move(tokens));
		std::unique_ptr<Ijr::Program> program = parser.parse_program();
		// The same choice as IjrScript: file-named class, entry-point class,
		// else the first one.
		Ijr::ClassDecl *script_class = nullptr;
		const String file_base = p_path.get_file().get_basename();
		for (const std::unique_ptr<Ijr::ClassDecl> &cls : program->classes) {
			if (String::utf8(cls->name.c_str()).nocasecmp_to(file_base) == 0) {
				script_class = cls.get();
				break;
			}
		}
		if (!script_class && !program->classes.empty()) {
			script_class = program->classes.front().get();
		}
		if (script_class) {
			class_name = String::utf8(script_class->name.c_str());
		}
	} catch (...) {
		return String();
	}

	// Base type and tool mode from the comment directives.
	for (const String &line : source.split("\n")) {
		const String stripped = line.strip_edges();
		if (!stripped.begins_with("`")) {
			continue;
		}
		const String comment = stripped.substr(1).strip_edges();
		if (r_is_tool && comment == "@tool") {
			*r_is_tool = true;
		} else if (r_base_type && comment.begins_with("@extends")) {
			const String declared = comment.substr(8).strip_edges().get_slicec(' ', 0);
			if (ClassDB::class_exists(declared)) {
				*r_base_type = declared;
			}
		}
	}
	return class_name;
}

/* DEBUGGER FUNCTIONS */

String IjrLanguage::debug_get_error() const {
	return last_error;
}

int IjrLanguage::debug_get_stack_level_count() const {
	// Interpreter frames of the active run, then outer dispatch frames.
	return ijr_debug_level_count();
}

int IjrLanguage::debug_get_stack_level_line(int p_level) const {
	int line = -1;
	ijr_debug_level_info(p_level, nullptr, nullptr, &line);
	return line;
}

String IjrLanguage::debug_get_stack_level_function(int p_level) const {
	String function;
	ijr_debug_level_info(p_level, &function, nullptr, nullptr);
	return function;
}

String IjrLanguage::debug_get_stack_level_source(int p_level) const {
	String source;
	ijr_debug_level_info(p_level, nullptr, &source, nullptr);
	return source;
}

void IjrLanguage::debug_get_stack_level_locals(int p_level, List<String> *r_locals, List<Variant> *r_values, int p_max_subitems, int p_max_depth) {
	// Locals of the frame's environment, from Interpreter::frameLocals().
	ijr_debug_level_locals(p_level, r_locals, r_values);
}

void IjrLanguage::debug_get_stack_level_members(int p_level, List<String> *r_members, List<Variant> *r_values, int p_max_subitems, int p_max_depth) {
	StringName class_name;
	Object *owner = nullptr;
	ijr_debug_level_info(p_level, nullptr, nullptr, nullptr, &class_name, &owner);

	// The frame's locals (which include `self`), then the script object's
	// fields, without repeating a name.
	HashSet<String> seen;
	List<String> local_names;
	List<Variant> local_values;
	if (ijr_debug_level_locals(p_level, &local_names, &local_values)) {
		List<String>::Element *name = local_names.front();
		List<Variant>::Element *value = local_values.front();
		while (name) {
			seen.insert(name->get());
			r_members->push_back(name->get());
			r_values->push_back(value ? value->get() : Variant());
			name = name->next();
			if (value) {
				value = value->next();
			}
		}
	}

	if (!owner || class_name.is_empty()) {
		return;
	}
	Ref<IjrScript> script = owner->get_script();
	if (script.is_null()) {
		return;
	}
	IjrScriptInstance *instance = dynamic_cast<IjrScriptInstance *>(owner->get_script_instance());
	for (const IjrScript::MemberInfo &member : script->get_member_list()) {
		if (member.owner_class != class_name || seen.has(String(member.name))) {
			continue;
		}
		seen.insert(String(member.name));
		r_members->push_back(member.name);
		Variant value;
		if (instance && instance->get(member.name, value)) {
			r_values->push_back(value);
		} else {
			r_values->push_back(Variant());
		}
	}
}

ScriptInstance *IjrLanguage::debug_get_stack_level_instance(int p_level) {
	Object *owner = nullptr;
	if (!ijr_debug_level_info(p_level, nullptr, nullptr, nullptr, nullptr, &owner) || !owner) {
		return nullptr;
	}
	return owner->get_script_instance();
}

Vector<ScriptLanguage::StackInfo> IjrLanguage::debug_get_current_stack_info() {
	Vector<StackInfo> info;
	const int depth = ijr_debug_level_count();
	for (int i = 0; i < depth; i++) {
		StackInfo level;
		if (ijr_debug_level_info(i, &level.func, &level.file, &level.line) && !level.file.is_empty()) {
			info.push_back(level);
		}
	}
	return info;
}

void IjrLanguage::debug_get_globals(List<String> *r_globals, List<Variant> *r_values, int p_max_subitems, int p_max_depth) {
	for (const KeyValue<StringName, Variant> &E : global_constants) {
		r_globals->push_back(E.key);
		r_values->push_back(E.value);
	}
}

String IjrLanguage::debug_parse_stack_level_expression(int p_level, const String &p_expression, int p_max_subitems, int p_max_depth) {
	// Debugger input: evaluated in the selected frame by the interpreter.
	return ijr_debug_level_eval(p_level, p_expression);
}

void IjrLanguage::reload_all_scripts() {
	// TODO(execution): track loaded IjrScripts and re-parse them here.
}

void IjrLanguage::reload_scripts(const Array &p_scripts) {
	for (int i = 0; i < p_scripts.size(); i++) {
		Ref<IjrScript> script = p_scripts[i];
		if (script.is_valid()) {
			script->reload(true);
		}
	}
}

void IjrLanguage::reload_tool_script(const Ref<Script> &p_script) {
	ERR_FAIL_COND(p_script.is_null());
	if (p_script->get_language() != this) {
		return;
	}
	p_script->reload(true);
}

/* LOADER FUNCTIONS */

static Variant::Type _public_type(const String &p_text) {
	const String text = p_text.trim_suffix("...").strip_edges();
	if (text == "str" || text == "String") {
		return Variant::STRING;
	}
	if (text == "int") {
		return Variant::INT;
	}
	if (text == "float") {
		return Variant::FLOAT;
	}
	if (text == "bool") {
		return Variant::BOOL;
	}
	if (text.begins_with("array")) {
		return Variant::ARRAY;
	}
	if (text == "nothing" || text == "void" || text.is_empty()) {
		return Variant::NIL;
	}
	const Variant::Type type = Variant::get_type_by_name(text);
	return type == Variant::VARIANT_MAX ? Variant::NIL : type;
}

// The interpreter builtins plus the prelude's public helpers, scanned from the
// prelude source so docs and completion cannot drift from what scripts can call.
const Vector<IjrPublicFunction> &ijr_public_functions() {
	static Vector<IjrPublicFunction> functions;
	static bool scanned = false;
	if (!scanned) {
		scanned = true;
		const char *const builtins[][2] = {
			{ "print", "value" }, { "printl", "value" }, { "input", "" },
			{ "inputl", "" }, { "input_int", "" }, { "input_float", "" },
			{ "str", "value" }, { "int", "value" }, { "float", "value" },
			{ "bool", "value" }, { "barrier", "" }, { "exp", "value" },
		};
		for (const auto &builtin : builtins) {
			IjrPublicFunction function;
			function.name = builtin[0];
			function.params = builtin[1];
			functions.push_back(function);
		}
		for (const String &line : IjrInterpreterBridge::get_prelude_source().split("\n")) {
			if (!line.begins_with("func ")) {
				continue;
			}
			const int open = line.find("(");
			const int close = line.rfind(")");
			if (open < 0 || close < open) {
				continue;
			}
			IjrPublicFunction function;
			function.name = line.substr(5, open - 5).strip_edges();
			if (function.name.begins_with("__")) {
				continue; // Internal plumbing.
			}
			function.params = line.substr(open + 1, close - open - 1);
			const int arrow = line.find("->", close);
			if (arrow >= 0) {
				function.ret = line.substr(arrow + 2).strip_edges().trim_suffix(":").strip_edges();
			}
			functions.push_back(function);
		}
	}
	return functions;
}

void IjrLanguage::get_public_functions(List<MethodInfo> *r_functions) const {
	for (const IjrPublicFunction &function : ijr_public_functions()) {
		MethodInfo mi;
		mi.name = function.name;
		for (const String &part : function.params.split(",")) {
			const String piece = part.strip_edges();
			if (piece.is_empty() || piece.begins_with("...")) {
				continue;
			}
			PropertyInfo argument;
			const int colon = piece.find(":");
			const int open = piece.find("(");
			const int close = piece.rfind(")");
			String type_text;
			if (open >= 0 && close > open) {
				argument.name = piece.substr(open + 1, close - open - 1).strip_edges();
				type_text = piece.substr(0, open).strip_edges();
			} else if (colon >= 0) {
				argument.name = piece.substr(0, colon).strip_edges();
				type_text = piece.substr(colon + 1).strip_edges();
			} else {
				argument.name = piece;
			}
			argument.type = _public_type(type_text);
			mi.arguments.push_back(argument);
		}
		mi.return_val = PropertyInfo(_public_type(function.ret), "");
		r_functions->push_back(mi);
	}
}

void IjrLanguage::get_public_constants(List<Pair<String, Variant>> *r_constants) const {
	for (const KeyValue<StringName, Variant> &E : global_constants) {
		r_constants->push_back(Pair<String, Variant>(E.key, E.value));
	}
}

void IjrLanguage::get_public_annotations(List<MethodInfo> *r_annotations) const {
	// The parser accepts arbitrary @decorators on declarations; these are the
	// documented ones (plus @Risk, which has Try/Except arguments).
	static const char *const annotations[] = {
		"@Risk", "@inline", "@nodiscard", "@deprecated", "@noexcept", "@pure", "@constexpr"
	};
	for (const char *annotation : annotations) {
		MethodInfo mi;
		mi.name = annotation;
		r_annotations->push_back(mi);
	}
}

void IjrLanguage::profiling_start() {
}

void IjrLanguage::profiling_stop() {
}

void IjrLanguage::profiling_set_save_native_calls(bool p_enable) {
}

int IjrLanguage::profiling_get_accumulated_data(ProfilingInfo *r_info_arr, int p_info_max) {
	return 0;
}

int IjrLanguage::profiling_get_frame_data(ProfilingInfo *r_info_arr, int p_info_max) {
	return 0;
}

// ============================================================================
//  ResourceFormatLoaderIjr
// ============================================================================

Ref<Resource> ResourceFormatLoaderIjr::load(const String &p_path, const String &p_original_path, Error *r_error, bool p_use_sub_threads, float *r_progress, CacheMode p_cache_mode) {
	Ref<IjrScript> script;
	script.instantiate();

	Error err = script->load_source_code(p_path);
	if (err == OK) {
		// The path is assigned by ResourceLoader once the load succeeds, so a
		// failed parse never leaves a broken script in the resource cache.
		err = script->reload();
	}

	if (r_error) {
		*r_error = err;
	}

	if (err != OK) {
		ERR_PRINT(vformat("Failed to load Ijr script '%s'.", p_path));
		return Ref<Resource>();
	}

	return script;
}

void ResourceFormatLoaderIjr::get_recognized_extensions(List<String> *p_extensions) const {
	p_extensions->push_back("ijr");
}

bool ResourceFormatLoaderIjr::handles_type(const String &p_type) const {
	return p_type == "Script" || p_type == "IjrScript";
}

String ResourceFormatLoaderIjr::get_resource_type(const String &p_path) const {
	if (p_path.get_extension().to_lower() == "ijr") {
		return "IjrScript";
	}
	return String();
}

// ============================================================================
//  ResourceFormatSaverIjr
// ============================================================================

Error ResourceFormatSaverIjr::save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags) {
	Ref<IjrScript> script = p_resource;
	if (script.is_null()) {
		return ERR_INVALID_PARAMETER;
	}
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		ERR_PRINT(vformat("Cannot open '%s' for writing.", p_path));
		return FileAccess::get_open_error();
	}
	file->store_string(script->get_source_code());
	file->close();
	if (p_flags & ResourceSaver::FLAG_CHANGE_PATH) {
		script->set_path(p_path);
	}
	return OK;
}

void ResourceFormatSaverIjr::get_recognized_extensions(const Ref<Resource> &p_resource, List<String> *p_extensions) const {
	if (recognize(p_resource)) {
		p_extensions->push_back("ijr");
	}
}

bool ResourceFormatSaverIjr::recognize(const Ref<Resource> &p_resource) const {
	return p_resource.is_valid() && Object::cast_to<IjrScript>(p_resource.ptr()) != nullptr;
}
