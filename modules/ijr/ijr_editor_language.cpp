/**************************************************************************/
/*  ijr_editor_language.cpp                                               */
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

#include "ijr_editor_language.h"

#ifdef TOOLS_ENABLED

#include "ijr_bridge.h"
#include "ijr_script.h"

#include "core/object/class_db.h"
#include "core/string/print_string.h"

#include "lexer/lexer.hpp"
#include "parser/ast.hpp"
#include "parser/parser.hpp"
#include "sema/sema.hpp"

namespace {

// The editor marks the cursor position with this sentinel in the buffer.
const char32_t EDITOR_CURSOR = 0xFFFF;

struct ParsedSource {
	bool ok = false;
	std::unique_ptr<Ijr::Program> program;
	String error;
	int error_line = -1;
};

ParsedSource _parse_source(const String &p_code) {
	ParsedSource out;
	try {
		Lexer lexer(p_code.utf8().get_data());
		std::vector<Token> tokens = lexer.tokenize();
		ijr_rewrite_emit_tokens(tokens);
		Parser parser(std::move(tokens));
		out.program = parser.parse_program();
		Ijr::SemanticChecker checker;
		checker.check(*out.program);
		out.ok = true;
	} catch (const std::exception &e) {
		out.error = String::utf8(e.what());
		const int line_pos = out.error.rfind(" at line ");
		if (line_pos >= 0) {
			out.error_line = out.error.substr(line_pos + 9).to_int();
		}
		const int paren_pos = out.error.rfind("(line ");
		if (out.error_line < 0 && paren_pos >= 0) {
			out.error_line = out.error.substr(paren_pos + 6).to_int();
		}
	} catch (...) {
		out.error = "unknown Ijr++ parse error";
	}
	return out;
}

bool _is_identifier_char(char32_t p_char) {
	return (p_char >= 'a' && p_char <= 'z') || (p_char >= 'A' && p_char <= 'Z') ||
			(p_char >= '0' && p_char <= '9') || p_char == '_';
}

String _identifier_before(const String &p_text) {
	int start = p_text.length();
	while (start > 0 && _is_identifier_char(p_text[start - 1])) {
		start--;
	}
	return p_text.substr(start, p_text.length() - start);
}

// Declaration lines are not stored in the AST (only expressions/statements
// carry line numbers), so the outline and lookup scan the source text.
int _find_function_line(const String &p_source, const String &p_name) {
	const Vector<String> lines = p_source.split("\n");
	const String needle = "func " + p_name + "(";
	for (int i = 0; i < lines.size(); i++) {
		const String stripped = lines[i].strip_edges();
		if (stripped.begins_with("`")) {
			continue;
		}
		if (stripped.find(needle) >= 0) {
			return i + 1;
		}
	}
	return -1;
}

int _find_member_line(const String &p_source, const String &p_name) {
	const Vector<String> lines = p_source.split("\n");
	for (int i = 0; i < lines.size(); i++) {
		const String stripped = lines[i].strip_edges();
		if (stripped.begins_with("`") || stripped.contains("func ")) {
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

int _find_decl_line(const String &p_source, const String &p_needle) {
	const Vector<String> lines = p_source.split("\n");
	for (int i = 0; i < lines.size(); i++) {
		const String stripped = lines[i].strip_edges();
		if (stripped.begins_with("`")) {
			continue;
		}
		if (stripped.find(p_needle) >= 0) {
			return i + 1;
		}
	}
	return -1;
}

String _signature(const IjrPublicFunction &p_function) {
	String signature = p_function.name + "(";
	// Just the parameter declarations, in order: "str(target), int(value)".
	Vector<String> parts = p_function.params.split(",");
	for (int i = 0; i < parts.size(); i++) {
		const String part = parts[i].strip_edges();
		if (part.is_empty() || part.begins_with("...")) {
			continue;
		}
		if (!signature.ends_with("(")) {
			signature += ", ";
		}
		signature += part;
	}
	signature += ")";
	if (!p_function.ret.is_empty()) {
		signature += " -> " + p_function.ret;
	}
	return signature;
}

String _type_text(const Ijr::TypeNode &p_type) {
	return String::utf8(p_type.to_str().c_str());
}

} // namespace

Error IjrEditorLanguage::complete_code(const String &p_code, const String &p_path, Object *p_owner, List<CompletionOption> *r_options, bool &r_force, String &r_call_hint) {
	if (!r_options) {
		return ERR_INVALID_PARAMETER;
	}
	r_force = false;
	r_call_hint = String();

	const int cursor = p_code.find(String::chr(EDITOR_CURSOR));
	const String before = cursor >= 0 ? p_code.substr(0, cursor) : p_code;
	const String prefix = _identifier_before(before);
	const String trimmed = before.strip_edges();
	const bool member_context = trimmed.ends_with(".") || (prefix.length() > 0 && trimmed.length() > prefix.length() && trimmed[trimmed.length() - prefix.length() - 1] == '.');

	HashMap<String, bool> seen;
	const auto add = [&](const String &p_name, CompletionKind p_kind, int p_location) {
		if (p_name.is_empty() || seen.has(p_name)) {
			return;
		}
		if (!prefix.is_empty() && !p_name.to_lower().begins_with(prefix.to_lower())) {
			return;
		}
		seen[p_name] = true;
		r_options->push_back(CompletionOption(p_name, p_kind, p_location));
	};

	const ParsedSource parsed = _parse_source(p_code.replace(String::chr(EDITOR_CURSOR), ""));

	if (parsed.ok) {
		for (const std::unique_ptr<Ijr::FuncDecl> &func : parsed.program->free_funcs) {
			add(String::utf8(func->name.c_str()), CompletionKind::FUNCTION, CompletionLocation::LOCAL);
		}
		for (const std::unique_ptr<Ijr::ClassDecl> &cls : parsed.program->classes) {
			const String class_name = String::utf8(cls->name.c_str());
			if (!member_context) {
				add(class_name, CompletionKind::CLASS, CompletionLocation::LOCAL);
			}
			for (const std::unique_ptr<Ijr::FieldDecl> &field : cls->fields) {
				add(String::utf8(field->name.c_str()), field->is_signal ? CompletionKind::SIGNAL : CompletionKind::MEMBER_VARIABLE, CompletionLocation::LOCAL);
			}
			for (const std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
				add(String::utf8(func->name.c_str()), CompletionKind::FUNCTION, CompletionLocation::LOCAL);
			}
		}
	}

	if (!member_context) {
		for (const String &keyword : IjrLanguage::get_singleton()->get_reserved_words()) {
			add(keyword, CompletionKind::KEYWORD, CompletionLocation::LOCAL);
		}
		for (const IjrPublicFunction &function : ijr_public_functions()) {
			add(function.name, CompletionKind::FUNCTION, CompletionLocation::OTHER);
		}
	}

	// Call hint: the innermost open call before the cursor.
	int depth = 0;
	int open = -1;
	for (int i = before.length() - 1; i >= 0; i--) {
		const char32_t c = before[i];
		if (c == ')') {
			depth++;
		} else if (c == '(') {
			if (depth == 0) {
				open = i;
				break;
			}
			depth--;
		}
	}
	if (open > 0) {
		const String callee = _identifier_before(before.substr(0, open).strip_edges());
		for (const IjrPublicFunction &function : ijr_public_functions()) {
			if (function.name == callee) {
				r_call_hint = _signature(function);
				break;
			}
		}
		if (r_call_hint.is_empty() && parsed.ok) {
			for (const std::unique_ptr<Ijr::FuncDecl> &func : parsed.program->free_funcs) {
				if (String::utf8(func->name.c_str()) == callee) {
					String signature = callee + "(";
					bool first = true;
					for (const Ijr::ParamNode &param : func->params) {
						if (param.kind == Ijr::ParamKind::Self) {
							continue;
						}
						if (!first) {
							signature += ", ";
						}
						first = false;
						if (param.kind == Ijr::ParamKind::Grouped) {
							for (size_t g = 0; g < param.group.size(); g++) {
								if (g > 0) {
									signature += ", ";
								}
								signature += String::utf8(param.group[g].c_str());
							}
						} else {
							signature += _type_text(param.type) + " " + String::utf8(param.name.c_str());
						}
					}
					signature += ")";
					r_call_hint = signature;
					break;
				}
			}
		}
	}

	return OK;
}

Error IjrEditorLanguage::lookup_code(const String &p_code, const String &p_symbol, const String &p_path, Object *p_owner, LookupResult &r_result) {
	const int cursor = p_code.find(String::chr(EDITOR_CURSOR));
	String symbol = p_symbol;
	if (symbol.is_empty() && cursor >= 0) {
		symbol = _identifier_before(p_code.substr(0, cursor));
	}
	if (symbol.is_empty()) {
		return ERR_UNAVAILABLE;
	}

	if (ClassDB::class_exists(symbol)) {
		r_result.type = LookupResult::Type::CLASS;
		r_result.class_name = symbol;
		return OK;
	}

	const ParsedSource parsed = _parse_source(p_code.replace(String::chr(EDITOR_CURSOR), ""));
	if (!parsed.ok) {
		return ERR_UNAVAILABLE;
	}
	const String code = p_code.replace(String::chr(EDITOR_CURSOR), "");

	for (const std::unique_ptr<Ijr::ClassDecl> &cls : parsed.program->classes) {
		const String class_name = String::utf8(cls->name.c_str());
		if (class_name == symbol) {
			r_result.type = LookupResult::Type::CLASS;
			r_result.class_name = class_name;
			r_result.script_path = p_path;
			r_result.location = _find_decl_line(code, "class " + symbol);
			return OK;
		}
		for (const std::unique_ptr<Ijr::FieldDecl> &field : cls->fields) {
			if (String::utf8(field->name.c_str()) != symbol) {
				continue;
			}
			r_result.type = field->is_signal ? LookupResult::Type::CLASS_SIGNAL : LookupResult::Type::CLASS_PROPERTY;
			r_result.class_name = class_name;
			r_result.class_member = symbol;
			r_result.script_path = p_path;
			r_result.doc_type = _type_text(field->type);
			r_result.location = _find_member_line(code, symbol);
			return OK;
		}
		for (const std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
			if (String::utf8(func->name.c_str()) != symbol) {
				continue;
			}
			r_result.type = LookupResult::Type::CLASS_METHOD;
			r_result.class_name = class_name;
			r_result.class_member = symbol;
			r_result.script_path = p_path;
			r_result.doc_type = _type_text(func->ret);
			r_result.location = _find_function_line(code, symbol);
			return OK;
		}
	}
	for (const std::unique_ptr<Ijr::FuncDecl> &func : parsed.program->free_funcs) {
		if (String::utf8(func->name.c_str()) != symbol) {
			continue;
		}
		r_result.type = LookupResult::Type::CLASS_METHOD;
		r_result.class_name = String();
		r_result.class_member = symbol;
		r_result.script_path = p_path;
		r_result.doc_type = _type_text(func->ret);
		r_result.location = _find_function_line(code, symbol);
		return OK;
	}

	for (const IjrPublicFunction &function : ijr_public_functions()) {
		if (function.name == symbol) {
			r_result.type = LookupResult::Type::CLASS_METHOD;
			r_result.class_name = "@Ijr";
			r_result.class_member = symbol;
			return OK;
		}
	}
	return ERR_UNAVAILABLE;
}

int32_t IjrEditorLanguage::find_function(const String &p_function, const String &p_code) const {
	const Vector<String> lines = p_code.split("\n");
	const String needle = "func " + p_function + "(";
	for (int i = 0; i < lines.size(); i++) {
		const String stripped = lines[i].strip_edges();
		if (stripped.begins_with("`")) {
			continue;
		}
		if (stripped.find(needle) >= 0) {
			return i; // zero-based, as EditorLanguage documents
		}
	}
	return -1;
}

bool IjrEditorLanguage::validate(const String &p_code, const String &p_path, List<ScriptError> *r_errors, List<Warning> *r_warnings, List<String> *r_functions, HashSet<int> *r_safe_lines) const {	const ParsedSource parsed = _parse_source(p_code);
	if (!parsed.ok) {
		if (r_errors) {
			ScriptError error;
			error.path = p_path;
			error.start_line = parsed.error_line > 0 ? parsed.error_line : 1;
			error.start_column = 1;
			error.end_line = error.start_line;
			error.end_column = -1;
			error.message = parsed.error;
			r_errors->push_back(error);
		}
		return false;
	}
	if (r_functions) {
		for (const std::unique_ptr<Ijr::FuncDecl> &func : parsed.program->free_funcs) {
			const String name = String::utf8(func->name.c_str());
			const int line = _find_function_line(p_code, name);
			r_functions->push_back(name + ":" + itos(line));
		}
		for (const std::unique_ptr<Ijr::ClassDecl> &cls : parsed.program->classes) {
			for (const std::unique_ptr<Ijr::FuncDecl> &func : cls->funcs) {
				const String name = String::utf8(func->name.c_str());
				const int line = _find_function_line(p_code, name);
				r_functions->push_back(name + ":" + itos(line));
			}
		}
	}
	return true;
}

void ijr_editor_language_selftest() {
	using CompletionOption = EditorLanguage::CompletionOption;
	using LookupResult = EditorLanguage::LookupResult;
	using ScriptError = EditorLanguage::ScriptError;
	using Warning = EditorLanguage::Warning;

	IjrEditorLanguage editor;
	int failures = 0;
	const auto check = [&failures](bool p_ok, const char *p_what) {
		print_line(vformat("%s editor: %s", p_ok ? "ok  " : "FAIL", String::utf8(p_what)));
		if (!p_ok) {
			failures++;
		}
	};

	const String sentinel = String::chr(EDITOR_CURSOR);
	const String base = "` @extends Node\nclass Player:\n    Public int speed = 1\n    signal died: int\n\n    Public func move(child: self, int(step)) -> nothing:\n        return\n\n    Public func _ready(child: self) -> nothing:\n        ";

	{
		List<CompletionOption> options;
		bool force = false;
		String hint;
		const Error err = editor.complete_code(base + "self.sp" + sentinel + "\n", "res://player.ijr", nullptr, &options, force, hint);
		bool found = false;
		for (const CompletionOption &option : options) {
			found = found || option.insert_text == "speed";
		}
		check(err == OK && found, "member completion offers 'speed' after self.");
	}
	{
		List<CompletionOption> options;
		bool force = false;
		String hint;
		const Error err = editor.complete_code(base + "eng" + sentinel + "\n", "res://player.ijr", nullptr, &options, force, hint);
		bool found = false;
		for (const CompletionOption &option : options) {
			found = found || option.insert_text == "engine_call";
		}
		check(err == OK && found, "global completion offers 'engine_call'");
	}
	{
		List<CompletionOption> options;
		bool force = false;
		String hint;
		editor.complete_code(base + "engine_call_on(" + sentinel + ")\n", "res://player.ijr", nullptr, &options, force, hint);
		check(hint.begins_with("engine_call_on("), "call hint for engine_call_on");
	}
	{
		LookupResult result;
		const Error err = editor.lookup_code(base + "self.speed\n", "speed", "res://player.ijr", nullptr, result);
		check(err == OK && result.type == LookupResult::Type::CLASS_PROPERTY && result.class_name == "Player" && result.location > 0, "lookup 'speed' -> Player property with a line");
	}
	{
		LookupResult result;
		const Error err = editor.lookup_code(base + "self.move(1)\n", "move", "res://player.ijr", nullptr, result);
		check(err == OK && result.type == LookupResult::Type::CLASS_METHOD, "lookup 'move' -> class method");
	}
	{
		LookupResult result;
		const Error err = editor.lookup_code(base + "engine_call\n", "engine_call", "res://player.ijr", nullptr, result);
		check(err == OK && result.class_name == "@Ijr", "lookup prelude helper 'engine_call'");
	}
	{
		check(editor.find_function("move", base + "return\n") == 5, "find_function('move') returns its zero-based line");
	}
	{
		List<ScriptError> errors;
		List<Warning> warnings;
		List<String> functions;
		HashSet<int> safe_lines;
		const bool ok = editor.validate(base + "return\n", "res://player.ijr", &errors, &warnings, &functions, &safe_lines);
		bool has_move = false;
		for (const String &function : functions) {
			has_move = has_move || function.begins_with("move:");
		}
		check(ok && errors.is_empty() && has_move, "validate: valid code, outline has move");
	}
	{
		List<ScriptError> errors;
		List<Warning> warnings;
		const bool ok = editor.validate("class Broken:\n    Public func f() -> nothing\n        return\n", "res://broken.ijr", &errors, &warnings, nullptr, nullptr);
		check(!ok && !errors.is_empty() && errors.front()->get().start_line > 0, "validate: parse error with a line");
	}

	if (failures == 0) {
		print_line("IJR EDITOR SELFTEST: PASS");
	} else {
		print_line(vformat("IJR EDITOR SELFTEST: %d FAILED", failures));
	}
}

#endif // TOOLS_ENABLED
