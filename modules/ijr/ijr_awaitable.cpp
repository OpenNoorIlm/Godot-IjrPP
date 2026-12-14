/**************************************************************************/
/*  ijr_awaitable.cpp                                                     */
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

#include "ijr_awaitable.h"

#include "core/object/object.h"

IjrSignalAwaitable::IjrSignalAwaitable(Object *p_target, const StringName &p_signal, ResumeCallback p_resume) :
		target_id(p_target ? p_target->get_instance_id() : ObjectID()),
		signal(p_signal),
		resume(std::move(p_resume)) {
}

bool IjrSignalAwaitable::begin(const Callable &p_callable) {
	Object *target = ObjectDB::get_instance(target_id);
	if (!target || signal.is_empty() || !resume) {
		return false;
	}
	return target->connect(signal, p_callable, Object::CONNECT_ONE_SHOT) == OK;
}

uint32_t IjrSignalAwaitable::hash() const {
	return signal.hash() ^ (uint32_t)(uint64_t)target_id;
}

String IjrSignalAwaitable::get_as_text() const {
	return "await(" + String(signal) + ")";
}

CallableCustom::CompareEqualFunc IjrSignalAwaitable::get_compare_equal_func() const {
	return &IjrSignalAwaitable::_compare_equal;
}

CallableCustom::CompareLessFunc IjrSignalAwaitable::get_compare_less_func() const {
	return &IjrSignalAwaitable::_compare_less;
}

ObjectID IjrSignalAwaitable::get_object() const {
	return target_id;
}

void IjrSignalAwaitable::call(const Variant **p_arguments, int p_argcount, Variant &r_return_value, Callable::CallError &r_call_error) const {
	r_call_error.error = Callable::CallError::CALL_OK;
	if (!resume) {
		return;
	}
	Vector<Variant> arguments;
	arguments.reserve(p_argcount);
	for (int i = 0; i < p_argcount; i++) {
		arguments.push_back(*p_arguments[i]);
	}
	// The connection is one-shot: the engine removes it after this call.
	resume(arguments);
}

bool IjrSignalAwaitable::_compare_equal(const CallableCustom *p_a, const CallableCustom *p_b) {
	const IjrSignalAwaitable *a = static_cast<const IjrSignalAwaitable *>(p_a);
	const IjrSignalAwaitable *b = static_cast<const IjrSignalAwaitable *>(p_b);
	return a->target_id == b->target_id && a->signal == b->signal;
}

bool IjrSignalAwaitable::_compare_less(const CallableCustom *p_a, const CallableCustom *p_b) {
	const IjrSignalAwaitable *a = static_cast<const IjrSignalAwaitable *>(p_a);
	const IjrSignalAwaitable *b = static_cast<const IjrSignalAwaitable *>(p_b);
	if (a->target_id == b->target_id) {
		return a->signal < b->signal;
	}
	return (uint64_t)a->target_id < (uint64_t)b->target_id;
}
