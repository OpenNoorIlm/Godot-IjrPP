/**************************************************************************/
/*  ijr_script.h                                                          */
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

#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/object/script_language.h"

#include <memory>
#include <vector>

class IjrLanguage;
class IjrScriptInstance;
class PlaceHolderScriptInstance;

struct Token;

// Rewrites `emit sig(args)` tokens to `__ijr_emit_signal("sig", args)` before
// parsing. Shared by the script loader and the editor language tools.
void ijr_rewrite_emit_tokens(std::vector<Token> &r_tokens);

// A callable visible to scripts: the interpreter builtins and the module
// prelude's public helpers (parameters and return type as source text).
struct IjrPublicFunction {
	String name;
	String params;
	String ret;
};
const Vector<IjrPublicFunction> &ijr_public_functions();

namespace Ijr {
struct ClassDecl;
struct FuncDecl;
struct Program;
} // namespace Ijr

/**
 * A script written in Ijr++.
 *
 * The source is parsed with the Ijr++ lexer/parser and checked by the Ijr++
 * semantic analyzer. The AST is kept for the lifetime of the script: attached
 * objects execute it through the interpreter (see IjrInterpreterBridge).
 *
 * A script is either class based or a set of free functions:
 *
 *     ` @extends Node
 *     class Player:
 *         Public int speed = 10
 *         signal died: int
 *
 *         Public func _ready(child: self) -> nothing:
 *             self.speed = 20
 *
 * The first top-level class is the script class: its methods are engine
 * entry points, its fields are script properties (visible in the inspector)
 * and its `signal` fields are Godot signals. One instance of it is kept
 * alive for the lifetime of each attached object, so fields persist between
 * calls. `self` inside its methods is the script object; it also exposes the
 * engine helpers through the injected `__IjrEngine` base class.
 *
 * ` @extends <GodotClass>` sets get_instance_base_type().
 */
class IjrScript : public Script {
	GDCLASS(IjrScript, Script);

public:
	struct MemberInfo {
		StringName name;
		StringName owner_class;
		PropertyInfo info;
		String getter;
		String setter;
		bool is_array = false;
		Variant::Type element_type = Variant::NIL;
	};

	struct FunctionInfo {
		Ijr::FuncDecl *decl = nullptr;
		bool class_method = false;
		bool is_static = false;
		StringName class_name;
		int line = -1;
		String source_path;
	};

private:
	String source;
	String path;
	HashMap<StringName, MethodInfo> methods;
	HashMap<StringName, int> method_lines;
	HashMap<StringName, int> member_lines;
	HashMap<StringName, FunctionInfo> functions;
	HashSet<PlaceHolderScriptInstance *> placeholders;

	// The parsed program and the classes/functions it declares. Programs of
	// previous reloads stay alive while instances still execute them.
	std::unique_ptr<Ijr::Program> program;
	std::vector<std::unique_ptr<Ijr::Program>> retired_programs;
	StringName base_type = StringName("Object");
	String base_type_error;
	StringName script_class_name;
	Vector<MemberInfo> members;
	Vector<MethodInfo> signal_infos;
	HashMap<StringName, Variant> member_defaults;
	HashMap<StringName, Pair<PropertyHint, String>> member_hints;
	Dictionary rpc_config;
	HashSet<IjrScriptInstance *> instances;
	bool tool_mode = false;

	bool valid = false;
	bool reloading = false;
	String last_error;

	void _scan_directives();
	void _parse_source();
	int _find_function_line(const String &p_name) const;
	int _find_member_line(const String &p_name) const;

	friend class IjrScriptInstance;
	void _register_instance(IjrScriptInstance *p_instance) { instances.insert(p_instance); }
	void _unregister_instance(IjrScriptInstance *p_instance) { instances.erase(p_instance); }
	Ijr::ClassDecl *_find_script_class(const Ijr::Program &p_program, const String &p_class_name) const;

protected:
	static void _bind_methods();
	virtual void _placeholder_erased(PlaceHolderScriptInstance *p_placeholder) override;

public:
	IjrScript();
	virtual ~IjrScript() override;

	Ijr::Program *get_program() const { return program.get(); }
	const FunctionInfo *get_function_info(const StringName &p_name) const;
	const HashMap<StringName, FunctionInfo> &get_functions() const { return functions; }
	const HashMap<StringName, MethodInfo> &get_methods() const { return methods; }
	const Vector<MemberInfo> &get_member_list() const { return members; }
	const Vector<MethodInfo> &get_signals() const { return signal_infos; }
	StringName get_base_type() const { return base_type; }
	StringName get_script_class_name() const { return script_class_name; }

	// Script interface.
	virtual bool can_instantiate() const override;
	virtual Ref<Script> get_base_script() const override;
	virtual StringName get_global_name() const override;
	virtual bool inherits_script(const Ref<Script> &p_script) const override;

	virtual StringName get_instance_base_type() const override;
	virtual ScriptInstance *instance_create(Object *p_this) override;
	virtual PlaceHolderScriptInstance *placeholder_instance_create(Object *p_this) override;

	virtual bool has_source_code() const override;
	virtual String get_source_code() const override;
	virtual void set_source_code(const String &p_code) override;
	virtual Error reload(bool p_keep_state = false) override;

#ifdef TOOLS_ENABLED
	virtual StringName get_doc_class_name() const override;
	virtual Vector<DocData::ClassDoc> get_documentation() const override;
	virtual String get_class_icon_path() const override;
#endif // TOOLS_ENABLED

	virtual bool has_method(const StringName &p_method) const override;
	virtual MethodInfo get_method_info(const StringName &p_method) const override;

	virtual bool is_tool() const override;
	virtual bool is_script_valid() const override;
	virtual bool is_abstract() const override;
	virtual ScriptLanguage *get_language() const override;

	virtual bool has_script_signal(const StringName &p_signal) const override;
	virtual void get_script_signal_list(List<MethodInfo> *r_signals) const override;

	virtual bool get_property_default_value(const StringName &p_property, Variant &r_value) const override;
	virtual void get_script_method_list(List<MethodInfo> *r_list) const override;
	virtual void get_script_property_list(List<PropertyInfo> *r_list) const override;

	virtual int get_member_line(const StringName &p_member) const override;

	virtual const Variant get_rpc_config() const override;

	Error load_source_code(const String &p_path);
};

/**
 * The Ijr++ `ScriptLanguage`.
 *
 * This is the object registered with `ScriptServer`; it owns the language-wide
 * state (global constants, editor-language adapter) and the debugger hooks
 * required by `ScriptLanguage`.
 */
class IjrLanguage : public ScriptLanguage {
	static IjrLanguage *singleton;

	HashMap<StringName, Variant> global_constants;
	String last_error;

#ifdef TOOLS_ENABLED
	// The engine's default EditorLanguage has working (no-op) implementations
	// for every editor feature, so no Ijr-specific editor code is required yet.
	EditorLanguage *editor_language = nullptr;
#endif // TOOLS_ENABLED

public:
	static IjrLanguage *get_singleton() { return singleton; }

	void set_last_error(const String &p_error) { last_error = p_error; }

	IjrLanguage();
	virtual ~IjrLanguage();

	virtual String get_name() const override;

	/* LANGUAGE FUNCTIONS */
	virtual void init() override;
	virtual String get_type() const override;
	virtual String get_extension() const override;
	virtual void finish() override;

	/* EDITOR FUNCTIONS */
#ifdef TOOLS_ENABLED
	virtual EditorLanguage *get_editor_language() override;
#endif // TOOLS_ENABLED

	virtual Vector<String> get_reserved_words() const override;
	virtual bool is_control_flow_keyword(const String &p_string) const override;
	virtual Vector<String> get_comment_delimiters() const override;
	virtual Vector<String> get_doc_comment_delimiters() const override;
	virtual Vector<String> get_string_delimiters() const override;
	virtual Ref<Script> make_template(const String &p_template, const String &p_class_name, const String &p_base_class_name) const override;
	virtual bool supports_builtin_mode() const override;
	virtual String make_function(const String &p_class, const String &p_name, const PackedStringArray &p_args) const override;

	virtual void add_global_constant(const StringName &p_variable, const Variant &p_value) override;

	virtual bool handles_global_class_type(const String &p_type) const override;
	virtual String get_global_class_name(const String &p_path, String *r_base_type = nullptr, String *r_icon_path = nullptr, bool *r_is_abstract = nullptr, bool *r_is_tool = nullptr) const override;

	/* DEBUGGER FUNCTIONS */
	virtual String debug_get_error() const override;
	virtual int debug_get_stack_level_count() const override;
	virtual int debug_get_stack_level_line(int p_level) const override;
	virtual String debug_get_stack_level_function(int p_level) const override;
	virtual String debug_get_stack_level_source(int p_level) const override;
	virtual void debug_get_stack_level_locals(int p_level, List<String> *r_locals, List<Variant> *r_values, int p_max_subitems = -1, int p_max_depth = -1) override;
	virtual void debug_get_stack_level_members(int p_level, List<String> *r_members, List<Variant> *r_values, int p_max_subitems = -1, int p_max_depth = -1) override;
	virtual void debug_get_globals(List<String> *r_globals, List<Variant> *r_values, int p_max_subitems = -1, int p_max_depth = -1) override;
	virtual ScriptInstance *debug_get_stack_level_instance(int p_level) override;
	virtual Vector<StackInfo> debug_get_current_stack_info() override;
	virtual String debug_parse_stack_level_expression(int p_level, const String &p_expression, int p_max_subitems = -1, int p_max_depth = -1) override;

	virtual void reload_all_scripts() override;
	virtual void reload_scripts(const Array &p_scripts) override;
	virtual void reload_tool_script(const Ref<Script> &p_script) override;

	/* LOADER FUNCTIONS */
	virtual void get_public_functions(List<MethodInfo> *r_functions) const override;
	virtual void get_public_constants(List<Pair<String, Variant>> *r_constants) const override;
	virtual void get_public_annotations(List<MethodInfo> *r_annotations) const override;

	virtual void profiling_start() override;
	virtual void profiling_stop() override;
	virtual void profiling_set_save_native_calls(bool p_enable) override;
	virtual int profiling_get_accumulated_data(ProfilingInfo *r_info_arr, int p_info_max) override;
	virtual int profiling_get_frame_data(ProfilingInfo *r_info_arr, int p_info_max) override;
};

/**
 * Loads `.ijr` files as `IjrScript` resources.
 */
class ResourceFormatLoaderIjr : public ResourceFormatLoader {
	GDSOFTCLASS(ResourceFormatLoaderIjr, ResourceFormatLoader);

public:
	virtual Ref<Resource> load(const String &p_path, const String &p_original_path = "", Error *r_error = nullptr, bool p_use_sub_threads = false, float *r_progress = nullptr, CacheMode p_cache_mode = CACHE_MODE_REUSE) override;
	virtual void get_recognized_extensions(List<String> *p_extensions) const override;
	virtual bool handles_type(const String &p_type) const override;
	virtual String get_resource_type(const String &p_path) const override;
};

/**
 * Saves `IjrScript` resources back to `.ijr` files (the editor's
 * create-script dialog and "save as" use ResourceSaver).
 */
class ResourceFormatSaverIjr : public ResourceFormatSaver {
	GDSOFTCLASS(ResourceFormatSaverIjr, ResourceFormatSaver);

public:
	virtual Error save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags = 0) override;
	virtual void get_recognized_extensions(const Ref<Resource> &p_resource, List<String> *p_extensions) const override;
	virtual bool recognize(const Ref<Resource> &p_resource) const override;
};
