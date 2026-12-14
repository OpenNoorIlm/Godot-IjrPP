/**************************************************************************/
/*  ijr_awaitable.h                                                       */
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
#include "core/variant/callable.h"
#include "core/variant/variant.h"

#include <functional>

/**
 * Godot-side completion object for `await`.
 *
 * Wraps a Godot signal as a one-shot Callable: when the signal is emitted, the
 * resume callback receives the signal arguments. This is the piece the module
 * owns in the split with the Ijr++ runtime (see README, "await design"): once
 * the interpreter exposes an Awaitable interface, the resume callback will
 * continue the suspended Ijr frame instead of calling an Ijr function.
 *
 * It is used today by the callback-style `await_signal(target, signal, cb)`.
 */
class IjrSignalAwaitable : public CallableCustom {
public:
	using ResumeCallback = std::function<void(const Vector<Variant> &)>;

	IjrSignalAwaitable(Object *p_target, const StringName &p_signal, ResumeCallback p_resume);

	// Connects the callable wrapping this object to the signal (one shot).
	// Returns false when the target or the signal is not available.
	bool begin(const Callable &p_callable);

	// CallableCustom interface.
	virtual uint32_t hash() const override;
	virtual String get_as_text() const override;
	virtual CompareEqualFunc get_compare_equal_func() const override;
	virtual CompareLessFunc get_compare_less_func() const override;
	virtual ObjectID get_object() const override;
	virtual void call(const Variant **p_arguments, int p_argcount, Variant &r_return_value, Callable::CallError &r_call_error) const override;

private:
	static bool _compare_equal(const CallableCustom *p_a, const CallableCustom *p_b);
	static bool _compare_less(const CallableCustom *p_a, const CallableCustom *p_b);

	ObjectID target_id;
	StringName signal;
	ResumeCallback resume;
};
