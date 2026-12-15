/**************************************************************************/
/*  register_types.cpp                                                    */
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

#include "register_types.h"

#include "ijr_script.h"

#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/object/class_db.h"

static IjrLanguage *script_language_ijr = nullptr;
static Ref<ResourceFormatLoaderIjr> resource_loader_ijr;
static Ref<ResourceFormatSaverIjr> resource_saver_ijr;

// Godot 4 modules hook into the generated `register_module_types.gen.cpp` through
// these two functions (the Godot 3 `REGISTER_MODULE_INITIALIZER` macro no longer exists).
void initialize_ijr_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SERVERS) {
		return;
	}

	GDREGISTER_CLASS(IjrScript);

	// Register the loader/saver before the language: IjrLanguage::init() runs
	// the editor self-test, which saves a template through ResourceSaver.
	resource_loader_ijr.instantiate();
	ResourceLoader::add_resource_format_loader(resource_loader_ijr);

	resource_saver_ijr.instantiate();
	ResourceSaver::add_resource_format_saver(resource_saver_ijr);

	script_language_ijr = memnew(IjrLanguage);
	ScriptServer::register_language(script_language_ijr);
}

void uninitialize_ijr_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SERVERS) {
		return;
	}

	ResourceSaver::remove_resource_format_saver(resource_saver_ijr);
	resource_saver_ijr.unref();

	ResourceLoader::remove_resource_format_loader(resource_loader_ijr);
	resource_loader_ijr.unref();

	ScriptServer::unregister_language(script_language_ijr);
	memdelete(script_language_ijr);
	script_language_ijr = nullptr;
}
