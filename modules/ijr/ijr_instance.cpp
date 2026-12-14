/**************************************************************************/
/*  ijr_instance.cpp                                                      */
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

#include "ijr_instance.h"

#include "ijr_bridge.h"
#include "ijr_script.h"

#include <cstdlib>
#include <string>

IjrScriptInstance::IjrScriptInstance(const Ref<IjrScript> &p_script, Object *p_owner) :
		script(p_script), owner(p_owner) {
	bridge = std::make_unique<IjrInterpreterBridge>(owner, script, script->get_program());
	script->_register_instance(this);

	// Godot constructs script instances before the object is used: run the
	// script's _init there, like GDScript does.
	if (script->has_method(StringName("_init"))) {
		Callable::CallError error;
		bridge->call(StringName("_init"), nullptr, 0, error);
	}
}

IjrScriptInstance::~IjrScriptInstance() {
	script->_unregister_instance(this);
}

// Godot Array -> the field encoding the Ijr side decodes.
static String _encode_array_fields(const Array &p_array) {
	String encoded;
	for (int i = 0; i < p_array.size(); i++) {
		const String text = IjrInterpreterBridge::variant_to_text(p_array[i]);
		encoded += itos((int64_t)text.utf8().length()) + ":" + text;
	}
	return encoded;
}

static Vector<String> _decode_array_fields(const String &p_encoded) {
	Vector<String> fields;
	const std::string data(p_encoded.utf8().get_data());
	size_t pos = 0;
	while (pos < data.size()) {
		const size_t colon = data.find(':', pos);
		if (colon == std::string::npos) {
			break;
		}
		size_t len = (size_t)std::strtoull(data.substr(pos, colon - pos).c_str(), nullptr, 10);
		pos = colon + 1;
		if (len > data.size() - pos) {
			len = data.size() - pos;
		}
		fields.push_back(String::utf8(data.substr(pos, len).c_str()));
		pos += len;
	}
	return fields;
}

static Object *_object_from_text(const String &p_text) {
	if (p_text.is_empty() || p_text == "null" || !p_text.is_valid_int()) {
		return nullptr;
	}
	return ObjectDB::get_instance(ObjectID((int64_t)p_text.to_int()));
}

bool IjrScriptInstance::set(const StringName &p_name, const Variant &p_value) {
	for (const IjrScript::MemberInfo &member : script->get_member_list()) {
		if (member.name != p_name) {
			continue;
		}

		Variant argument = p_value;
		if (member.info.type == Variant::ARRAY) {
			argument = _encode_array_fields(p_value);
		} else if (member.info.type == Variant::OBJECT) {
			argument = IjrInterpreterBridge::variant_to_text(p_value);
		}

		const Variant *args[1] = { &argument };
		Callable::CallError error;
		bridge->call(member.setter, args, 1, error);
		return error.error == Callable::CallError::CALL_OK;
	}
	return false;
}

bool IjrScriptInstance::get(const StringName &p_name, Variant &r_ret) const {
	for (const IjrScript::MemberInfo &member : script->get_member_list()) {
		if (member.name != p_name) {
			continue;
		}
		Callable::CallError error;
		const Variant value = bridge->call(member.getter, nullptr, 0, error);
		if (error.error != Callable::CallError::CALL_OK) {
			return false;
		}

		if (member.info.type == Variant::ARRAY) {
			Array array;
			for (const String &field : _decode_array_fields(value)) {
				array.push_back(bridge->text_to_variant(field, member.element_type));
			}
			r_ret = array;
		} else if (member.info.type == Variant::OBJECT) {
			Object *object = _object_from_text(value);
			r_ret = object ? Variant(object) : Variant();
		} else {
			r_ret = value;
		}
		return true;
	}
	return false;
}

void IjrScriptInstance::get_property_list(List<PropertyInfo> *r_properties) const {
	for (const IjrScript::MemberInfo &member : script->get_member_list()) {
		r_properties->push_back(member.info);
	}

	// Dynamic properties from `_get_property_list()`, one "name:type[:hint
	// [:hint_string]]" string per property.
	if (!script->has_method(StringName("_get_property_list"))) {
		return;
	}
	Callable::CallError error;
	const Variant result = bridge->call(StringName("_get_property_list"), nullptr, 0, error);
	if (error.error != Callable::CallError::CALL_OK || result.get_type() != Variant::ARRAY) {
		return;
	}
	for (const Variant &entry : Array(result)) {
		const Vector<String> parts = String(entry).split(":", true, 3);
		if (parts.is_empty() || parts[0].is_empty()) {
			continue;
		}
		PropertyInfo info;
		info.name = parts[0];
		info.type = parts.size() > 1 ? Variant::get_type_by_name(parts[1]) : Variant::STRING;
		if (info.type == Variant::VARIANT_MAX) {
			info.type = Variant::STRING;
		}
		if (parts.size() > 2) {
			info.hint = (PropertyHint)parts[2].to_int();
		}
		if (parts.size() > 3) {
			info.hint_string = parts[3];
		}
		info.usage = PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_SCRIPT_VARIABLE;
		r_properties->push_back(info);
	}
}

Variant::Type IjrScriptInstance::get_property_type(const StringName &p_name, bool *r_is_valid) const {
	for (const IjrScript::MemberInfo &member : script->get_member_list()) {
		if (member.name == p_name) {
			if (r_is_valid) {
				*r_is_valid = true;
			}
			return member.info.type;
		}
	}
	if (r_is_valid) {
		*r_is_valid = false;
	}
	return Variant::NIL;
}

bool IjrScriptInstance::property_can_revert(const StringName &p_name) const {
	Variant value;
	return script->get_property_default_value(p_name, value);
}

bool IjrScriptInstance::property_get_revert(const StringName &p_name, Variant &r_ret) const {
	return script->get_property_default_value(p_name, r_ret);
}

void IjrScriptInstance::get_method_list(List<MethodInfo> *r_list) const {
	script->get_script_method_list(r_list);
}

bool IjrScriptInstance::has_method(const StringName &p_method) const {
	return script->has_method(p_method);
}

int IjrScriptInstance::get_method_argument_count(const StringName &p_method, bool *r_is_valid) const {
	if (!script->has_method(p_method)) {
		if (r_is_valid) {
			*r_is_valid = false;
		}
		return 0;
	}
	if (r_is_valid) {
		*r_is_valid = true;
	}
	return script->get_method_info(p_method).arguments.size();
}

Variant IjrScriptInstance::callp(const StringName &p_method, const Variant **p_args, int p_argcount, Callable::CallError &r_error) {
	return bridge->call(p_method, p_args, p_argcount, r_error);
}

void IjrScriptInstance::notification(int p_notification, bool p_reversed) {
	// Node forwards _ready/_process/... itself; _notification is the only
	// engine hook that goes through ScriptInstance::notification().
	if (!has_method(StringName("_notification"))) {
		return;
	}
	Variant value = p_notification;
	const Variant *args[1] = { &value };
	Callable::CallError error;
	callp(StringName("_notification"), args, 1, error);
}

Script *IjrScriptInstance::get_script() const {
	return *script;
}

void IjrScriptInstance::reload_program() {
	bridge->reload(script->get_program(), script->get_functions());
}

// `_set(name, value)` / `_get(name)` are consulted for properties the script
// does not declare, like in GDScript.
void IjrScriptInstance::property_set_fallback(const StringName &p_name, const Variant &p_value, bool *r_valid) {
	if (r_valid) {
		*r_valid = false;
	}
	if (!script->has_method(StringName("_set"))) {
		return;
	}
	Variant name = p_name;
	const Variant *args[2] = { &name, &p_value };
	Callable::CallError error;
	bridge->call(StringName("_set"), args, 2, error);
	if (r_valid) {
		*r_valid = error.error == Callable::CallError::CALL_OK;
	}
}

Variant IjrScriptInstance::property_get_fallback(const StringName &p_name, bool *r_valid) {
	if (r_valid) {
		*r_valid = false;
	}
	if (!script->has_method(StringName("_get"))) {
		return Variant();
	}
	Variant name = p_name;
	const Variant *args[1] = { &name };
	Callable::CallError error;
	const Variant ret = bridge->call(StringName("_get"), args, 1, error);
	if (error.error == Callable::CallError::CALL_OK && ret.get_type() != Variant::NIL) {
		if (r_valid) {
			*r_valid = true;
		}
		return ret;
	}
	return Variant();
}

ScriptLanguage *IjrScriptInstance::get_language() {
	return script->get_language();
}

const Variant IjrScriptInstance::get_rpc_config() const {
	return script->get_rpc_config();
}
