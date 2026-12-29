/**************************************************************************/
/*  gdscript_analyzer.cpp                                                 */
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

#include "gdscript_analyzer.h"
#include "program_index_gd.h"

#include "gdscript.h"
#include "gdscript_cache.h"
#include "gdscript_trait_analyzer.h"
#include "gdscript_utility_callable.h"
#include "gdscript_utility_functions.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/core_constants.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/templates/hash_map.h"
#include "core/variant/container_type_validate.h"
#include "scene/main/node.h"

#include "modules/gdscript/gdscript_parser.h"

#if defined(TOOLS_ENABLED) && !defined(DISABLE_DEPRECATED)
#define SUGGEST_GODOT4_RENAMES
#include "editor/project_upgrade/renames_map_3_to_4.h"
#endif

#define UNNAMED_ENUM "<anonymous enum>"
#define ENUM_SEPARATOR "."

static MethodInfo info_from_utility_func(const StringName &p_function) {
	ERR_FAIL_COND_V(!Variant::has_utility_function(p_function), MethodInfo());

	MethodInfo info(p_function);

	if (Variant::has_utility_function_return_value(p_function)) {
		info.return_val.type = Variant::get_utility_function_return_type(p_function);
		if (info.return_val.type == Variant::NIL) {
			info.return_val.usage |= PROPERTY_USAGE_NIL_IS_VARIANT;
		}
	}

	if (Variant::is_utility_function_vararg(p_function)) {
		info.flags |= METHOD_FLAG_VARARG;
	} else {
		for (int i = 0; i < Variant::get_utility_function_argument_count(p_function); i++) {
			PropertyInfo pi;
#ifdef DEBUG_ENABLED
			pi.name = Variant::get_utility_function_argument_name(p_function, i);
#else
			pi.name = "arg" + itos(i + 1);
#endif // DEBUG_ENABLED
			pi.type = Variant::get_utility_function_argument_type(p_function, i);
			info.arguments.push_back(pi);
		}
	}

	return info;
}

static GDScriptParser::DataType make_callable_type(const MethodInfo &p_info) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = Variant::CALLABLE;
	type.is_constant = true;
	type.method_info = p_info;
	return type;
}

static MethodInfo method_info_from_trait_signature(const StringName& p_name, const Ref<GDScriptTraitSignatureSnapshot>& p_signature) {
	MethodInfo method_info;
	method_info.name = p_name;
	if (p_signature.is_null()) {
		return method_info;
	}
	method_info.flags = p_signature->is_vararg ? METHOD_FLAG_VARARG : METHOD_FLAGS_DEFAULT;
	for (int i = 0; i < p_signature->param_names.size(); i++) {
		PropertyInfo arg_info;
		arg_info.name = i < p_signature->param_names.size() ? p_signature->param_names[i] : StringName();
		method_info.arguments.push_back(arg_info);
	}
	return method_info;
}

static const GDScriptParser::DataType* get_trait_bound_type_for_lookup(const GDScriptParser::DataType& p_base) {
	if (p_base.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
		return &p_base;
	}
	if ((p_base.kind == GDScriptParser::DataType::NATIVE || p_base.kind == GDScriptParser::DataType::CLASS) && !p_base.trait_bound_names.is_empty()) {
		return &p_base;
	}
	if (p_base.kind != GDScriptParser::DataType::GENERIC_TYPE) {
		return nullptr;
	}
	if (p_base.generic_owner_function != nullptr) {
		for (const GDScriptParser::IdentifierNode* generic_param : p_base.generic_owner_function->generic_parameters) {
			if (generic_param != nullptr && generic_param->name == p_base.generic_param && generic_param->generic_upper_bound != nullptr && generic_param->generic_upper_bound->resolved_type.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
				return &generic_param->generic_upper_bound->resolved_type;
			}
		}
	}
	if (p_base.generic_owner_class != nullptr) {
		for (const GDScriptParser::IdentifierNode* generic_param : p_base.generic_owner_class->generic_parameters) {
			if (generic_param != nullptr && generic_param->name == p_base.generic_param && generic_param->generic_upper_bound != nullptr && generic_param->generic_upper_bound->resolved_type.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
				return &generic_param->generic_upper_bound->resolved_type;
			}
		}
	}
	return nullptr;
}

static Ref<GDScriptTraitSignatureSnapshot> find_trait_bound_method_signature(const GDScriptParser::DataType& p_base, const StringName& p_method_name, GDScriptTraitAnalyzer* p_trait_analyzer, const String& p_owner_path) {
	const GDScriptParser::DataType* trait_bound_type = get_trait_bound_type_for_lookup(p_base);
	if (trait_bound_type == nullptr || trait_bound_type->trait_bound_names.is_empty()) {
		return Ref<GDScriptTraitSignatureSnapshot>();
	}
	for (const StringName& trait_name : trait_bound_type->trait_bound_names) {
		Ref<GDScriptTrait> trait_ref;
		if (p_trait_analyzer != nullptr) {
			trait_ref = p_trait_analyzer->get_local_trait(trait_name);
		}
		if (trait_ref.is_null()) {
			Error err = OK;
			String trait_path = GDScriptCache::get_global_trait_path(trait_name);
			if (!trait_path.is_empty()) {
				trait_ref = GDScriptCache::get_cached_trait(trait_path, trait_name, err, p_owner_path);
			}
		}
		if (trait_ref.is_valid()) {
			const Ref<GDScriptTraitSignatureSnapshot>* signature = trait_ref->required_signatures.getptr(p_method_name);
			if (signature != nullptr) {
				return *signature;
			}
		}
	}
	return Ref<GDScriptTraitSignatureSnapshot>();
}

static GDScriptParser::DataType make_function_callable_type(const GDScriptParser::FunctionNode* p_function) {
	GDScriptParser::DataType type = make_callable_type(p_function->info);

	if (p_function->is_vararg() || p_function->has_generic_parameters()) {
		return type;
	}

	type.has_callable_signature = true;
	type.callable_default_count = p_function->default_arg_values.size();
	for (const GDScriptParser::ParameterNode* param : p_function->parameters) {
		GDScriptParser::DataType param_type = param->type_constraint;
		if (!param_type.is_set() || param_type.has_no_type()) {
			param_type = GDScriptParser::DataType::get_variant_type();
		}
		param_type.is_constant = false;
		type.callable_params.push_back(param_type);
	}

	GDScriptParser::DataType return_type = p_function->return_type_constraint;
	if (!return_type.is_set() || return_type.has_no_type() || return_type.is_variant()) {
		return_type = GDScriptParser::DataType::get_variant_type();
	} else if (!return_type.is_hard_type()) {
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	}
	return_type.is_constant = false;
	type.callable_return.push_back(return_type);
	return type;
}

static GDScriptParser::DataType make_signal_type(const MethodInfo &p_info) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = Variant::SIGNAL;
	type.is_constant = true;
	type.method_info = p_info;
	return type;
}

static GDScriptParser::DataType make_native_meta_type(const StringName &p_class_name) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::NATIVE;
	type.builtin_type = Variant::OBJECT;
	type.native_type = p_class_name;
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}

// WARNING: Use this function **only** to create non-GDScript script metatypes. Otherwise, `check_type_compatibility()`
// may return an incorrect result due to the assumption "A script type cannot be a subtype of a GDScript class".
static GDScriptParser::DataType make_script_meta_type(const Ref<Script> &p_script) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::SCRIPT;
	type.builtin_type = Variant::OBJECT;
	type.native_type = p_script->get_instance_base_type();
	type.script_type = p_script;
	type.script_path = p_script->get_path();
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}

// In enum types, native_type is used to store the class (native or otherwise) that the enum belongs to.
// This disambiguates between similarly named enums in base classes or outer classes
static GDScriptParser::DataType make_enum_type(const StringName &p_enum_name, const String &p_base_name, const bool p_meta = false) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::ENUM;
	type.builtin_type = p_meta ? Variant::DICTIONARY : Variant::INT;
	type.enum_type = p_enum_name;
	type.is_constant = true;
	type.is_meta_type = p_meta;

	// For enums, native_type is only used to check compatibility in is_type_compatible()
	// We can set anything readable here for error messages, as long as it uniquely identifies the type of the enum
	if (p_base_name.is_empty()) {
		type.native_type = p_enum_name;
	} else {
		type.native_type = p_base_name + ENUM_SEPARATOR + p_enum_name;
	}

	return type;
}

static GDScriptParser::DataType make_class_enum_type(const StringName &p_enum_name, GDScriptParser::ClassNode *p_class, const String &p_script_path, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, p_class->fqcn, p_meta);

	type.class_type = p_class;
	type.script_path = p_script_path;

	return type;
}

static GDScriptParser::DataType make_native_enum_type(const StringName &p_enum_name, const StringName &p_native_class, bool p_meta = true) {
	// Find out which base class declared the enum, so the name is always the same even when coming from other contexts.
	StringName native_base = p_native_class;
	while (true && native_base != StringName()) {
		if (ClassDB::has_enum(native_base, p_enum_name, true)) {
			break;
		}
		native_base = ClassDB::get_parent_class_nocheck(native_base);
	}

	GDScriptParser::DataType type = make_enum_type(p_enum_name, native_base, p_meta);
	if (p_meta) {
		// Native enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	List<StringName> enum_values;
	ClassDB::get_enum_constants(native_base, p_enum_name, &enum_values, true);

	for (const StringName &E : enum_values) {
		type.enum_values[E] = ClassDB::get_integer_constant(native_base, E);
	}

	return type;
}

static GDScriptParser::DataType make_builtin_enum_type(const StringName &p_enum_name, Variant::Type p_type, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, Variant::get_type_name(p_type), p_meta);
	if (p_meta) {
		// Built-in enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	List<StringName> enum_values;
	Variant::get_enumerations_for_enum(p_type, p_enum_name, &enum_values);

	for (const StringName &E : enum_values) {
		type.enum_values[E] = Variant::get_enum_value(p_type, p_enum_name, E);
	}

	return type;
}

static GDScriptParser::DataType make_global_enum_type(const StringName &p_enum_name, const StringName &p_base, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, p_base, p_meta);
	if (p_meta) {
		// Global enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	HashMap<StringName, int64_t> enum_values;
	CoreConstants::get_enum_values(type.native_type, &enum_values);
	for (const KeyValue<StringName, int64_t> &element : enum_values) {
		type.enum_values[element.key] = element.value;
	}

	return type;
}

static GDScriptParser::DataType make_builtin_meta_type(Variant::Type p_type) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = p_type;
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}


static bool global_impl_claims_satisfy_trait_for_type(const GDScriptParser::DataType& p_type, const StringName& p_trait_name) {
	RGIndex::ProgramIndexService* svc = RGIndex::ProgramIndexService::get_singleton();
	const RGIndex::TypeKey key = RGIndex::type_key_from_datatype(p_type);
	if (svc != nullptr && svc->is_populated() && key.is_valid()) {
		RGIndex::IndexView view(svc->get_snapshot(), nullptr);
		return view.implements(key, p_trait_name);
	}
	return false; ///no index or no key
}

static bool get_global_impl_method_claim_for_type(const GDScriptParser::DataType& p_type, const StringName& p_method_name, GDScriptCache::GlobalImplClaim* r_claim = nullptr) {
	RGIndex::ProgramIndexService* svc = RGIndex::ProgramIndexService::get_singleton();
	const RGIndex::TypeKey key = RGIndex::type_key_from_datatype(p_type);
	if (svc != nullptr && svc->is_populated() && key.is_valid()) {
		RGIndex::IndexView view(svc->get_snapshot(), nullptr);
		const RGIndex::ImplHit hit = view.find_impl_method(key, p_method_name);
		if (!hit.found) {
			return false;
		}
		if (r_claim != nullptr) {
			r_claim->trait_name = hit.trait_name;
			r_claim->method_name = p_method_name;
			r_claim->owning_path = hit.owning_path;
			r_claim->signature = Ref<GDScriptTraitSignatureSnapshot>();
		}
		return true;
	}
	return false;
}

static bool has_global_impl_method_claim_for_type(const GDScriptParser::DataType& p_type, const StringName& p_method_name) {
	return get_global_impl_method_claim_for_type(p_type, p_method_name);
}

static String get_enum_impl_hint_for_method(const StringName& p_method_name) {
	RGIndex::ProgramIndexService* svc = RGIndex::ProgramIndexService::get_singleton();
	if (svc == nullptr || !svc->is_populated()) {
		return String();
	}
	Ref<RGIndex::ProgramIndex> snapshot = svc->get_snapshot();
	if (snapshot.is_null()) {
		return String();
	}

	String best;
	for (const KeyValue<RGIndex::TypeKey, Vector<RGIndex::ProgramIndex::ImplEntry>>& kv : snapshot->get_impls()) {
		if (kv.key.kind != RGIndex::TypeKey::ENUM) {
			continue;
		}
		for (const RGIndex::ProgramIndex::ImplEntry& entry : kv.value) {
			if (!entry.provided.has(p_method_name)) {
				continue;
			}
			String enum_name = kv.key.name;
			const int dot = enum_name.rfind(".");
			if (dot >= 0) {
				enum_name = enum_name.substr(dot + 1);
			}
			if (best.is_empty() || enum_name < best) {
			}
			break;
		}
	}
	if (best.is_empty()) {
		return String();
	}
	return vformat(R"( Note: %s() is an impl method on enum %s, but the enum type of this value is not known here. Consider typing the variable as %s, or cast it with 'as %s'.)", p_method_name, best, best, best);
}

/// [Monarch] Reginleif addition. Substitutes GENERIC_TYPE placeholders with concrete types wherever possible 
/// with their proper bounds. Also handles recursive types.
static GDScriptParser::DataType resolve_generic_type(
	const GDScriptParser::DataType& p_type_to_resolve, 
	const HashMap<StringName, 
	GDScriptParser::DataType>& p_bindings,
	HashSet<StringName>& p_chain_resolved_so_far,
	int p_depth = 0
) {
	
	constexpr int MAX_GENERIC_RECURSION_DEPTH = 64;
	if (p_depth > MAX_GENERIC_RECURSION_DEPTH) {
		return p_type_to_resolve;
	}


	///case 1,the type to resolve IS, by itself, a generic type
	if (p_type_to_resolve.kind == GDScriptParser::DataType::GENERIC_TYPE) {

		if (p_chain_resolved_so_far.has(p_type_to_resolve.generic_param)) {
			return p_type_to_resolve;
		}


		const GDScriptParser::DataType *bound = p_bindings.getptr(p_type_to_resolve.generic_param);
		if (bound != nullptr) {
			/// if the same bound is obtained, break infinite recursion on self bindings (T -> T)
			if (*bound == p_type_to_resolve) {
				return p_type_to_resolve;
			}
			/// resolve again! in case the binding itself still contains generics
			p_chain_resolved_so_far.insert(p_type_to_resolve.generic_param);
			GDScriptParser::DataType resolved = resolve_generic_type(*bound, p_bindings, p_chain_resolved_so_far, p_depth+1);
			p_chain_resolved_so_far.erase(p_type_to_resolve.generic_param);

			///stamp as explicit so that is_hard_type doesn't lie to my ass
			if (resolved.kind != GDScriptParser::DataType::GENERIC_TYPE) {
				resolved.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			}

			return resolved;
		}

		return p_type_to_resolve;
	}

	GDScriptParser::DataType result = p_type_to_resolve;
	/// maintain changed flag in case we actually manage to resolve something
	bool changed = false;

	///case 2, the type to resolve is not a generic type, BUT, holds generic types inside it
	if (result.has_container_element_types()) {
		for (int i = 0; i < result.container_element_types.size(); i++) {
			GDScriptParser::DataType resolved_elem = resolve_generic_type(result.container_element_types[i], p_bindings, p_chain_resolved_so_far, p_depth+1);
			if (resolved_elem != result.container_element_types[i]) {
				result.container_element_types.write[i] = resolved_elem;
				changed = true;
			}
		}
	}

	if (result.has_callable_signature) {
		for (int i = 0; i < result.callable_params.size(); i++) {
			GDScriptParser::DataType resolved_param = resolve_generic_type(result.callable_params[i], p_bindings, p_chain_resolved_so_far, p_depth + 1);
			if (resolved_param != result.callable_params[i]) {
				result.callable_params.write[i] = resolved_param;
				changed = true;
			}
		}
		GDScriptParser::DataType resolved_return = resolve_generic_type(result.callable_return[0], p_bindings, p_chain_resolved_so_far, p_depth + 1);
		if (resolved_return != result.callable_return[0]) {
			result.callable_return.write[0] = resolved_return;
			changed = true;
		}
	}

	///case 3, try and recurse into generic class bindings like Option[T], Result[T, E]
	if (!result.generic_type_bindings.is_empty()) {
		for (KeyValue<StringName, GDScriptParser::DataType> &E : result.generic_type_bindings) {
			GDScriptParser::DataType resolved_binding = resolve_generic_type(E.value, p_bindings, p_chain_resolved_so_far, p_depth+1);
			if (resolved_binding != E.value) {
				E.value = resolved_binding;
				changed = true;
			}
		}
	}

	return changed ? result : p_type_to_resolve;
}

static GDScriptParser::DataType resolve_generic_type(const GDScriptParser::DataType& p_type_to_resolve, const HashMap<StringName, GDScriptParser::DataType>& p_bindings) {
	HashSet<StringName> chain_resolved_so_far;
	return resolve_generic_type(p_type_to_resolve, p_bindings, chain_resolved_so_far);
}

///public door momento
GDScriptParser::DataType GDScriptAnalyzer::substitute_generic_bindings(const GDScriptParser::DataType& p_type, const HashMap<StringName, GDScriptParser::DataType>& p_bindings) {
	return resolve_generic_type(p_type, p_bindings);
}

static bool has_unbound_generic_parameter(const GDScriptParser::DataType& p_type) {
	if (p_type.has_callable_signature) {
		for (int i = 0; i < p_type.callable_params.size(); i++) {
			if (has_unbound_generic_parameter(p_type.callable_params[i])) {
				return true;
			}
		}
		if (has_unbound_generic_parameter(p_type.callable_return[0])) {
			return true;
		}
	}
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		return true;
	}

	for (int i = 0; i < p_type.container_element_types.size(); i++) {
		if (has_unbound_generic_parameter(p_type.container_element_types[i])) {
			return true;
		}
	}

	if ((p_type.kind == GDScriptParser::DataType::CLASS || p_type.kind == GDScriptParser::DataType::SCRIPT) &&
			p_type.class_type != nullptr && p_type.class_type->has_generic_parameters()) {
		for (GDScriptParser::IdentifierNode* parameter : p_type.class_type->generic_parameters) {
			const GDScriptParser::DataType* bound = p_type.generic_type_bindings.getptr(parameter->name);
			if (bound == nullptr || has_unbound_generic_parameter(*bound)) {
				return true;
			}
		}
	}

	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
		if (has_unbound_generic_parameter(E.value)) {
			return true;
		}
	}

	return false;
}

/// [Monarch] Returns true if p_type contains a GENERIC_TYPE node that specifically
/// refers to p_param (matched by name AND owner, to avoid confusing same-named
/// generics from different classes/functions)
static bool type_contains_this_generic_param(const GDScriptParser::DataType& p_type, const StringName& p_name, const GDScriptParser::FunctionNode* p_owner_fn, const GDScriptParser::ClassNode* p_owner_class) {

	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		if (p_type.generic_param != p_name) {
			return false;
		}
		if (p_owner_fn != nullptr && p_type.generic_owner_function == p_owner_fn) {
			return true;
		}
		if (p_owner_class != nullptr && p_type.generic_owner_class == p_owner_class) {
			return true;
		}
		return false;
	}

	for (int i = 0; i < p_type.container_element_types.size(); i++) {
		if (type_contains_this_generic_param(p_type.container_element_types[i], p_name, p_owner_fn, p_owner_class)) {
			return true;
		}
	}
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
		if (type_contains_this_generic_param(E.value, p_name, p_owner_fn, p_owner_class)) {
			return true;
		}
	}
	return false;
}

///checks if a type contains any generic param owned by a specific class,
///including ones buried in type bindings like Entity[T]
static bool type_contains_class_generic(const GDScriptParser::DataType& p_type, const GDScriptParser::ClassNode* p_class) {
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		return p_type.generic_owner_class == p_class;
	}
	for (int i = 0; i < p_type.container_element_types.size(); i++) {
		if (type_contains_class_generic(p_type.container_element_types[i], p_class)) {
			return true;
		}
	}
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
		if (type_contains_class_generic(E.value, p_class)) {
			return true;
		}
	}
	return false;
}

static bool is_closure_node(const GDScriptParser::ExpressionNode* p_expression) {
	if (p_expression == nullptr || p_expression->type != GDScriptParser::Node::LAMBDA) {
		return false;
	}
	const GDScriptParser::LambdaNode* lambda = static_cast<const GDScriptParser::LambdaNode*>(p_expression);
	return lambda->function != nullptr && lambda->function->is_closure;
}

static GDScriptParser::DataType local_assignee_type(const GDScriptParser::ExpressionNode* p_assignee) {
	if (p_assignee != nullptr && p_assignee->type == GDScriptParser::Node::IDENTIFIER) {
		const GDScriptParser::IdentifierNode* id = static_cast<const GDScriptParser::IdentifierNode*>(p_assignee);
		if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source != nullptr) {
			return id->variable_source->type_constraint;
		}
		if (id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER && id->parameter_source != nullptr) {
			return id->parameter_source->type_constraint;
		}
	}
	return GDScriptParser::DataType();
}

static bool is_unresolved_member_assignee(const GDScriptParser::ExpressionNode* p_assignee) {
	if (p_assignee == nullptr) {
		return false;
	}
	if (p_assignee->type == GDScriptParser::Node::SUBSCRIPT) {
		return true;
	}
	if (p_assignee->type == GDScriptParser::Node::IDENTIFIER) {
		return static_cast<const GDScriptParser::IdentifierNode*>(p_assignee)->source == GDScriptParser::IdentifierNode::UNDEFINED_SOURCE;
	}
	return false;
}

bool is_script_or_class(const GDScriptParser::DataType p_datatype) {
	return p_datatype.kind == GDScriptParser::DataType::CLASS || p_datatype.kind == GDScriptParser::DataType::SCRIPT;
}

_FORCE_INLINE_ static GDScriptParser::DataType generic_binding_type_from_expression(const GDScriptParser::DataType& p_type) {
	GDScriptParser::DataType result = p_type;
	///force this binding to lose everything but its structure to prevent it from being treated like a pseudo-literal 
	result.is_constant = false;
	result.is_read_only = false;
	return result;
}

/// [Monarch] Given a binding parameter to infer, `Stuff[T]`, 
/// match it against a given provided argument `Stuff[int]` to infer its proper binding.
static GDScriptParser::DataType substitute_once(const GDScriptParser::DataType& p_type,
		const GDScriptParser::ClassNode* p_owner, const HashMap<StringName, GDScriptParser::DataType>& p_bindings) {
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		const GDScriptParser::DataType* bound = p_bindings.getptr(p_type.generic_param);
		return (p_type.generic_owner_class == p_owner && bound != nullptr) ? *bound : p_type;
	}
	GDScriptParser::DataType result = p_type;
	for (int i = 0; i < result.container_element_types.size(); i++) {
		result.container_element_types.write[i] = substitute_once(result.container_element_types[i], p_owner, p_bindings);
	}
	for (KeyValue<StringName, GDScriptParser::DataType>& E : result.generic_type_bindings) {
		E.value = substitute_once(E.value, p_owner, p_bindings);
	}
	for (int i = 0; i < result.callable_params.size(); i++) {
		result.callable_params.write[i] = substitute_once(result.callable_params[i], p_owner, p_bindings);
	}
	for (int i = 0; i < result.callable_return.size(); i++) {
		result.callable_return.write[i] = substitute_once(result.callable_return[i], p_owner, p_bindings);
	}
	return result;
}

static bool view_as_ancestor(const GDScriptParser::DataType& p_type, const GDScriptParser::ClassNode* p_ancestor,
		HashMap<StringName, GDScriptParser::DataType>& r_bindings) {
	HashMap<StringName, GDScriptParser::DataType> bindings(p_type.generic_type_bindings);
	for (const GDScriptParser::ClassNode* walk = p_type.class_type; walk != nullptr; walk = walk->base_type.class_type) {
		if (walk == p_ancestor || walk->fqcn == p_ancestor->fqcn) {
			r_bindings = bindings;
			return true;
		}
		HashMap<StringName, GDScriptParser::DataType> next;
		for (const KeyValue<StringName, GDScriptParser::DataType>& E : walk->base_type.generic_type_bindings) {
			next[E.key] = substitute_once(E.value, walk, bindings);
		}
		bindings = next;
	}
	return false;
}

static bool infer_generic_bindings_from_types(
	const GDScriptParser::DataType& p_param_to_infer, 
	const GDScriptParser::DataType& p_provided_arg, 
	HashMap<StringName, GDScriptParser::DataType>& p_bindings
) {

	/// case 1, a direct generic parameter T is given
	if (p_param_to_infer.kind == GDScriptParser::DataType::GENERIC_TYPE) {

		if (p_provided_arg.kind == GDScriptParser::DataType::BUILTIN && p_provided_arg.builtin_type == Variant::NIL) {
			return false;
		}

		if (!p_provided_arg.is_set() || p_provided_arg.has_no_type()) {
			return true; /// don't bind from a weak type, throw this downstream for further inferrence
		}

		const GDScriptParser::DataType normalised_provided_arg = generic_binding_type_from_expression(p_provided_arg);

		if (const GDScriptParser::DataType* existing_binding = p_bindings.getptr(p_param_to_infer.generic_param)) {
			if (*existing_binding == normalised_provided_arg) {
				return true; /// to make sure multiple occurences of the same generic are consistent
			}

			if (existing_binding->kind == GDScriptParser::DataType::GENERIC_TYPE) {
				p_bindings[existing_binding->generic_param] = normalised_provided_arg;
				p_bindings[p_param_to_infer.generic_param] = normalised_provided_arg;
				return true;
			}

			return false;		
		}

		p_bindings[p_param_to_infer.generic_param] = normalised_provided_arg;
		return true;

	}

	/// case 2, a container is given 
	if (p_param_to_infer.has_container_element_types()) {

		if (!p_provided_arg.has_container_element_types() || (p_param_to_infer.container_element_types.size() != p_provided_arg.container_element_types.size())) {
			return true; ///uninferrable from this pair, but don't hard fail
		}

		/// recurse to infer
		for (int i = 0; i < p_param_to_infer.container_element_types.size(); i++) {
			if(!infer_generic_bindings_from_types(
				p_param_to_infer.container_element_types[i], 
				p_provided_arg.container_element_types[i], 
				p_bindings)
			) { return false; }
		}
	}

	if (p_param_to_infer.has_callable_signature) {
		if (!p_provided_arg.has_callable_signature || p_param_to_infer.callable_params.size() != p_provided_arg.callable_params.size()) {
			return true;
		}
		for (int i = 0; i < p_param_to_infer.callable_params.size(); i++) {
			if (!infer_generic_bindings_from_types(p_param_to_infer.callable_params[i], p_provided_arg.callable_params[i], p_bindings)) {
				return false;
			}
		}
		return infer_generic_bindings_from_types(p_param_to_infer.callable_return[0], p_provided_arg.callable_return[0], p_bindings);
	}

	/// case 3, generic class matching, like a Stuff[T] tried against Stuff[int]
	HashMap<StringName, GDScriptParser::DataType> view;
	if (is_script_or_class(p_param_to_infer) && is_script_or_class(p_provided_arg) &&
		p_param_to_infer.class_type != nullptr && p_provided_arg.class_type != nullptr &&
		view_as_ancestor(p_provided_arg, p_param_to_infer.class_type, view)
	) {
		for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_param_to_infer.generic_type_bindings) {
			const GDScriptParser::DataType* arg_bound = view.getptr(E.key);

			if(arg_bound == nullptr) { continue; }

			if(!infer_generic_bindings_from_types(E.value, *arg_bound, p_bindings)) {
				return false;
			}
		}
	}

	return true;

}

/// [Monarch] in type theory, "open" means that the generic is, as of yet, unbound. useful for determining if
/// the generic is in a definition context or not, i.e its class is currently being defined. this means that
/// resolve_generic_type has not run on it yet, and so it remains unsubstituted. you need to know this because
/// this function relies on the invariant that resolve_generic_type ALWAYS runs before is_type_compatible runs
/// on any real call site, consuming the GENERIC_TYPE and thereby substituting it away. JESSE DON'T VIOLATE THIS INVARIANT JESSE
static bool is_generic_in_open_context(const GDScriptParser::DataType& p_generic, const GDScriptParser::ClassNode* p_current_class) {
	return p_generic.kind == GDScriptParser::DataType::GENERIC_TYPE && p_generic.generic_owner_class != nullptr && p_generic.generic_owner_class == p_current_class;
}


/// Same as is_generic_in_open_context(), but works on parameters belonging to function level generics.
static bool is_generic_fn_in_open_context(const GDScriptParser::DataType& p_generic, const GDScriptParser::FunctionNode* p_current_fn) {
	return p_generic.kind == GDScriptParser::DataType::GENERIC_TYPE && p_generic.generic_owner_function != nullptr && p_generic.generic_owner_function == p_current_fn;
}

static const GDScriptParser::IdentifierNode* find_generic_decl(const GDScriptParser::DataType& p_generic) {
	if (p_generic.generic_owner_function != nullptr) {
		for (const GDScriptParser::IdentifierNode* param : p_generic.generic_owner_function->generic_parameters) {
			if (param != nullptr && param->name == p_generic.generic_param) {
				return param;
			}
		}
	}
	if (p_generic.generic_owner_class != nullptr) {
		for (const GDScriptParser::IdentifierNode* param : p_generic.generic_owner_class->generic_parameters) {
			if (param != nullptr && param->name == p_generic.generic_param) {
				return param;
			}
		}
	}
	return nullptr;
}

static bool infer_bindings_from_expected_supertype(GDScriptParser::ClassNode* p_class, const GDScriptParser::DataType& p_expected, HashMap<StringName, GDScriptParser::DataType>& r_bindings) {
	if (p_expected.kind != GDScriptParser::DataType::CLASS || p_expected.class_type == nullptr || p_expected.generic_type_bindings.is_empty()) {
		return false;
	}

	HashMap<StringName, GDScriptParser::DataType> view;
	for (GDScriptParser::IdentifierNode* param : p_class->generic_parameters) {
		GDScriptParser::DataType generic;
		generic.kind = GDScriptParser::DataType::GENERIC_TYPE;
		generic.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		generic.generic_param = param->name;
		generic.generic_owner_class = p_class;
		view[param->name] = generic;
	}

	for (GDScriptParser::ClassNode* walk = p_class; walk != nullptr; walk = walk->base_type.class_type) {
		if (walk == p_expected.class_type || walk->fqcn == p_expected.class_type->fqcn) {
			HashMap<StringName, GDScriptParser::DataType> inferred;
			for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_expected.generic_type_bindings) {
				const GDScriptParser::DataType* pattern = view.getptr(E.key);
				if (pattern == nullptr || !infer_generic_bindings_from_types(*pattern, E.value, inferred)) {
					return false;
				}
			}
			for (const KeyValue<StringName, GDScriptParser::DataType>& E : inferred) {
				r_bindings[E.key] = E.value;
			}
			return true;
		}

		HashMap<StringName, GDScriptParser::DataType> next;
		for (const KeyValue<StringName, GDScriptParser::DataType>& E : walk->base_type.generic_type_bindings) {
			next[E.key] = resolve_generic_type(E.value, view);
		}
		view = next;
	}
	return false;
}

static bool param_type_still_has_open_generics(const GDScriptParser::DataType &p_type) {
    if (p_type.has_callable_signature) {
        for (int i = 0; i < p_type.callable_params.size(); i++) {
            if (param_type_still_has_open_generics(p_type.callable_params[i])) {
                return true;
            }
        }
        if (param_type_still_has_open_generics(p_type.callable_return[0])) {
            return true;
        }
    }
    if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
        ///there's no substitutable T for trait bounds!!!
        if (!p_type.trait_bound_names.is_empty()) {
            return false;
        }
        return true;
    }
    for (int i = 0; i < p_type.container_element_types.size(); i++) {
        if (param_type_still_has_open_generics(p_type.container_element_types[i])) {
            return true;
        }
    }
    for (const KeyValue<StringName, GDScriptParser::DataType> &E : p_type.generic_type_bindings) {
        if (param_type_still_has_open_generics(E.value)) {
            return true;
        }
    }
    return false;
}

static bool is_class_type_fully_resolved(const GDScriptParser::DataType& p_type) {
	if (p_type.kind != GDScriptParser::DataType::CLASS) {
		return true;
	}

	const GDScriptParser::ClassNode* base = p_type.class_type;
	if (base == nullptr) {
		return false;
	}

	while (base->base_type.kind == GDScriptParser::DataType::CLASS) {
		if (base->base_type.class_type == nullptr) {
			return false;
		}
		base = base->base_type.class_type;
	}
	return base->base_type.kind != GDScriptParser::DataType::UNRESOLVED &&
		   base->base_type.kind != GDScriptParser::DataType::RESOLVING;
}

static bool is_object_type_fully_resolved(const GDScriptParser::DataType &p_type) {
	switch (p_type.kind) {
		case GDScriptParser::DataType::NATIVE:
			return !p_type.native_type.is_empty();
		case GDScriptParser::DataType::SCRIPT:
			/// Monarch: instance-side script types must point to an actual script resource, and
			/// during partial project loads these can be temporarily null
			return p_type.is_meta_type || p_type.script_type.is_valid();
		case GDScriptParser::DataType::CLASS:
			return is_class_type_fully_resolved(p_type);
		default:
			/// non-object kinds don't participate in object hierarchy checks...
			return true;
	}
}


bool GDScriptAnalyzer::has_member_name_conflict_in_script_class(const StringName &p_member_name, const GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_member) {
	if (p_class->members_indices.has(p_member_name)) {
		const GDScriptParser::ClassNode::Member &member = p_class->get_member(p_member_name);

		if (member.type == GDScriptParser::ClassNode::Member::VARIABLE ||
				member.type == GDScriptParser::ClassNode::Member::CONSTANT ||
				member.type == GDScriptParser::ClassNode::Member::ENUM ||
				member.type == GDScriptParser::ClassNode::Member::ENUM_VALUE ||
				member.type == GDScriptParser::ClassNode::Member::CLASS ||
				member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
			return true;
		}
		if (p_member->type != GDScriptParser::Node::FUNCTION && member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
			return true;
		}
	}

	return false;
}

bool GDScriptAnalyzer::has_member_name_conflict_in_native_type(const StringName &p_member_name, const StringName &p_native_type_string) {
	if (ClassDB::has_signal(p_native_type_string, p_member_name)) {
		return true;
	}
	if (ClassDB::has_property(p_native_type_string, p_member_name)) {
		return true;
	}
	if (ClassDB::has_integer_constant(p_native_type_string, p_member_name)) {
		return true;
	}
	if (p_member_name == CoreStringName(script)) {
		return true;
	}

	return false;
}

Error GDScriptAnalyzer::check_native_member_name_conflict(const StringName &p_member_name, const GDScriptParser::Node *p_member_node, const StringName &p_native_type_string) {
	if (has_member_name_conflict_in_native_type(p_member_name, p_native_type_string)) {
		push_error(vformat(R"(Member "%s" redefined (original in native class '%s'))", p_member_name, p_native_type_string), p_member_node);
		return ERR_PARSE_ERROR;
	}

	if (class_exists(p_member_name)) {
		push_error(vformat(R"(The member "%s" shadows a native class.)", p_member_name), p_member_node);
		return ERR_PARSE_ERROR;
	}

	if (GDScriptParser::get_builtin_type(p_member_name) < Variant::VARIANT_MAX) {
		push_error(vformat(R"(The member "%s" cannot have the same name as a builtin type.)", p_member_name), p_member_node);
		return ERR_PARSE_ERROR;
	}

	return OK;
}

Error GDScriptAnalyzer::check_class_member_name_conflict(const GDScriptParser::ClassNode *p_class_node, const StringName &p_member_name, const GDScriptParser::Node *p_member_node) {
	// TODO check outer classes for static members only
	const GDScriptParser::DataType *current_data_type = &p_class_node->base_type;
	while (current_data_type && current_data_type->kind == GDScriptParser::DataType::Kind::CLASS) {
		GDScriptParser::ClassNode *current_class_node = current_data_type->class_type;
		if (has_member_name_conflict_in_script_class(p_member_name, current_class_node, p_member_node)) {
			String parent_class_name = current_class_node->fqcn;
			if (current_class_node->identifier != nullptr) {
				parent_class_name = current_class_node->identifier->name;
			}
			push_error(vformat(R"(The member "%s" already exists in parent class %s.)", p_member_name, parent_class_name), p_member_node);
			return ERR_PARSE_ERROR;
		}
		current_data_type = &current_class_node->base_type;
	}

	// No need for native class recursion because Node exposes all Object's properties.
	if (current_data_type && current_data_type->kind == GDScriptParser::DataType::Kind::NATIVE) {
		if (current_data_type->native_type != StringName()) {
			return check_native_member_name_conflict(
					p_member_name,
					p_member_node,
					current_data_type->native_type);
		}
	}

	return OK;
}

Error GDScriptAnalyzer::check_symbol_name_conflicts(const StringName& p_name, const GDScriptParser::Node* p_source, const String& p_script_path) {
	if (GDScriptParser::get_builtin_type(p_name) < Variant::VARIANT_MAX) {
		push_error(vformat(R"(Name "%s" hides a built-in type.)", p_name), p_source);
		return ERR_PARSE_ERROR;
	} else if (class_exists(p_name)) {
		push_error(vformat(R"(Name "%s" hides a native class.)", p_name), p_source);
		return ERR_PARSE_ERROR;
	} else if (ProjectSettings::get_singleton()->has_autoload(p_name) && ProjectSettings::get_singleton()->get_autoload(p_name).is_singleton) {
		push_error(vformat(R"(Name "%s" hides an autoload singleton.)", p_name), p_source);
		return ERR_PARSE_ERROR;
	}
	
	String existing_trait_path = GDScriptCache::get_global_trait_path(p_name);
	String localized_script_path = ProjectSettings::get_singleton()->localize_path(p_script_path);
	if (!existing_trait_path.is_empty() &&
			!GDScript::is_canonically_equal_paths(existing_trait_path, p_script_path) &&
			!GDScript::is_canonically_equal_paths(existing_trait_path, localized_script_path)) {
		push_error(vformat(R"(Name "%s" conflicts with a trait declared in "%s".)", p_name, existing_trait_path), p_source);
		return ERR_PARSE_ERROR;
	}
	
	return OK;
}

void GDScriptAnalyzer::get_class_node_current_scope_classes(GDScriptParser::ClassNode *p_node, List<GDScriptParser::ClassNode *> *p_list, GDScriptParser::Node *p_source) {
	ERR_FAIL_NULL(p_node);
	ERR_FAIL_NULL(p_list);

	if (p_list->find(p_node) != nullptr) {
		return;
	}

	p_list->push_back(p_node);

	// TODO: Try to solve class inheritance if not yet resolving.

	// Prioritize node base type over its outer class
	if (p_node->base_type.class_type != nullptr) {
		// TODO: 'ensure_cached_external_parser_for_class()' is only necessary because 'resolve_class_inheritance()' is not getting called here.
		ensure_cached_external_parser_for_class(p_node->base_type.class_type, p_node, "Trying to fetch classes in the current scope", p_source);
		get_class_node_current_scope_classes(p_node->base_type.class_type, p_list, p_source);
	}

	if (p_node->outer != nullptr) {
		// TODO: 'ensure_cached_external_parser_for_class()' is only necessary because 'resolve_class_inheritance()' is not getting called here.
		ensure_cached_external_parser_for_class(p_node->outer, p_node, "Trying to fetch classes in the current scope", p_source);
		get_class_node_current_scope_classes(p_node->outer, p_list, p_source);
	}
}

Error GDScriptAnalyzer::resolve_class_inheritance(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class inheritance", p_source);
	Finally finally([&]() {
		for (GDScriptParser::ClassNode *look_class = p_class; look_class != nullptr; look_class = look_class->base_type.class_type) {
			ensure_cached_external_parser_for_class(look_class->base_type.class_type, look_class, "Trying to resolve class inheritance", p_source);
		}
	});

	if (p_class->base_type.is_resolving()) {
		push_error(vformat(R"(Could not resolve class "%s": Cyclic reference.)", type_from_metatype(p_class->self_type).to_string()), p_source);
		return ERR_PARSE_ERROR;
	}

	if (!p_class->base_type.has_no_type()) {
		// Already resolved.
		return OK;
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return ERR_PARSE_ERROR;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
			return ERR_PARSE_ERROR;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_inheritance(p_class);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve inheritance for class "%s".)", p_class->fqcn), p_source);
			return ERR_PARSE_ERROR;
		}

		return OK;
	}

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	if (p_class->identifier) {
		StringName class_name = p_class->identifier->name;
		check_symbol_name_conflicts(class_name, p_class->identifier, parser->script_path);
	}

	/// [Monarch] Generic param names are validated here. 
	/// Disallow any dupes like Stuff[T, T, T] and don't shadow globals or bbuilt-ins.
	HashSet<StringName> seen_generic_params;
	for(GDScriptParser::IdentifierNode* param : p_class->generic_parameters) {
		if (param == nullptr) { continue; }

		const StringName this_name = param -> name;

		if (seen_generic_params.has(this_name)) {
			push_error(vformat(R"([Reginleif] Caught duplicate generic parameter '%s'. Note: Consider naming it something else.)", this_name), param);
			continue;
		}

		seen_generic_params.insert(this_name);

		/// [Monarch] warn if this param shadows a generic param declared in an outer class.
		/// inner class generics are fully independent, shadows are allowed but warned against
#ifdef DEBUG_ENABLED
		{
			bool found_shadow = false;
			const GDScriptParser::ClassNode* outer = p_class->outer;
			while (outer != nullptr && !found_shadow) {
				for (const GDScriptParser::IdentifierNode* outer_param : outer->generic_parameters) {
					if (outer_param->name == this_name) {
						const String outer_name = outer->identifier ? String(outer->identifier->name) : String("<anonymous>");
						parser->push_warning(
							param,
							GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS,
							"generic parameter",
							this_name,
							"generic parameter",
							itos(outer_param->start_line),
							outer_name
						);
						found_shadow = true;
						break;
					}
				}
				outer = outer->outer;
			}
		}
#endif // DEBUG_ENABLED

		if (GDScriptParser::get_builtin_type(this_name) < Variant::VARIANT_MAX) {
			push_error(vformat(R"([Reginleif] Generic parameter "%s" hides a built-in type.)", this_name), param);
		} else if (class_exists(this_name)) {
			push_error(vformat(R"([Reginleif] Generic parameter "%s" hides a native class.)", this_name), param);
		} else if (ScriptServer::is_global_class(this_name) &&
				(!GDScript::is_canonically_equal_paths(ScriptServer::get_global_class_path(this_name), parser->script_path) || p_class != parser->head)) {
			push_error(vformat(R"([Reginleif] Generic parameter "%s" hides a global script class.)", this_name), param);
		} else if (ProjectSettings::get_singleton()->has_autoload(this_name) &&
				ProjectSettings::get_singleton()->get_autoload(this_name).is_singleton) {
			push_error(vformat(R"([Reginleif] Generic parameter "%s" hides an autoload singleton.)", this_name), param);
		}

		if (param->generic_upper_bound != nullptr) {
			GDScriptParser::DataType bound_type = type_from_metatype(resolve_datatype(param->generic_upper_bound));
			if (bound_type.kind == GDScriptParser::DataType::GENERIC_TYPE && bound_type.generic_param == this_name) {
				push_error(vformat(R"([Reginleif] Please don't bind the generic %s against itself.)", this_name), param->generic_upper_bound);
			}
		}
	}

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_class->base_type = resolving_datatype;

	// Set datatype for class.
	GDScriptParser::DataType class_type;
	class_type.is_constant = true;
	class_type.is_meta_type = true;
	class_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	class_type.kind = GDScriptParser::DataType::CLASS;
	class_type.class_type = p_class;
	class_type.script_path = parser->script_path;
	class_type.builtin_type = Variant::OBJECT;
	p_class->self_type = class_type;

	GDScriptParser::DataType result;
	if (!p_class->extends_used) {
		result.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
		result.kind = GDScriptParser::DataType::NATIVE;
		result.builtin_type = Variant::OBJECT;
		result.native_type = SNAME("RefCounted");
	} else {
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

		GDScriptParser::DataType base;

		int extends_index = 0;

		if (!p_class->extends_path.is_empty()) {
			if (p_class->extends_path.is_relative_path()) {
				p_class->extends_path = class_type.script_path.get_base_dir().path_join(p_class->extends_path).simplify_path();
			}
			if (!p_class->extends_path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
				push_error(vformat(R"("%s" is not a GDScript.)", p_class->extends_path), p_class, p_class->extends_end_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column);
				return ERR_PARSE_ERROR;
			}
			Ref<GDScriptParserRef> ext_parser = parser->get_depended_parser_for(p_class->extends_path);
			if (ext_parser.is_null()) {
				push_error(vformat(R"(Could not resolve super class path "%s".)", p_class->extends_path), p_class);
				return ERR_PARSE_ERROR;
			}

			Error err = ext_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
			if (err != OK) {
				push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", p_class->extends_path), p_class);
				return err;
			}

#ifdef DEBUG_ENABLED
			if (!parser->_is_tool && ext_parser->get_parser()->_is_tool) {
				parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
			}
#endif // DEBUG_ENABLED

			base = ext_parser->get_parser()->head->self_type;
		} else {
			if (p_class->extends.is_empty()) {
				push_error("Could not resolve an empty super class path.", p_class);
				return ERR_PARSE_ERROR;
			}
			GDScriptParser::IdentifierNode *id = p_class->extends[extends_index++];
			const StringName &name = id->name;
			base.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

			if (ScriptServer::is_global_class(name)) {
				const String base_path = ScriptServer::get_global_class_path(name);

				if (GDScript::is_canonically_equal_paths(base_path, parser->script_path)) {
					base = parser->head->self_type;
				} else if (base_path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					Ref<GDScriptParserRef> base_parser = parser->get_depended_parser_for(base_path);
					if (base_parser.is_null()) {
						push_error(vformat(R"(Could not resolve super class "%s".)", name), id);
						return ERR_PARSE_ERROR;
					}

					Error err = base_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
					if (err != OK) {
						push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", name), id);
						return err;
					}

#ifdef DEBUG_ENABLED
					if (!parser->_is_tool && base_parser->get_parser()->_is_tool) {
						parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
					}
#endif // DEBUG_ENABLED

					base = base_parser->get_parser()->head->self_type;
				} else {
					push_error(vformat(R"(Global class %s is not a GDScript.)", name), id);
					return ERR_PARSE_ERROR;
				}
			} else if (ProjectSettings::get_singleton()->has_autoload(name) && ProjectSettings::get_singleton()->get_autoload(name).is_singleton) {
				const ProjectSettings::AutoloadInfo &info = ProjectSettings::get_singleton()->get_autoload(name);
				if (!info.path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					push_error(vformat(R"(Singleton %s is not a GDScript.)", info.name), id);
					return ERR_PARSE_ERROR;
				}

				Ref<GDScriptParserRef> info_parser = parser->get_depended_parser_for(info.path);
				if (info_parser.is_null()) {
					push_error(vformat(R"(Could not parse singleton from "%s".)", info.path), id);
					return ERR_PARSE_ERROR;
				}

				Error err = info_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
				if (err != OK) {
					push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", name), id);
					return err;
				}

#ifdef DEBUG_ENABLED
				if (!parser->_is_tool && info_parser->get_parser()->_is_tool) {
					parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
				}
#endif // DEBUG_ENABLED

				base = info_parser->get_parser()->head->self_type;
			} else if (class_exists(name)) {
				if (Engine::get_singleton()->has_singleton(name)) {
					push_error(vformat(R"(Cannot inherit native class "%s" because it is an engine singleton.)", name), id);
					return ERR_PARSE_ERROR;
				}
				base.kind = GDScriptParser::DataType::NATIVE;
				base.builtin_type = Variant::OBJECT;
				base.native_type = name;
			} else {
				// Look for other classes in script.
				bool found = false;
				List<GDScriptParser::ClassNode *> script_classes;
				get_class_node_current_scope_classes(p_class, &script_classes, id);
				// Classes can't inherit from their own members or themselves.
				script_classes.erase(p_class);
				for (GDScriptParser::ClassNode *look_class : script_classes) {
					if (look_class->identifier && look_class->identifier->name == name) {
						if (!look_class->self_type.is_set()) {
							RETURN_IF_ERROR(resolve_class_inheritance(look_class, id));
						}
						base = look_class->self_type;
						found = true;
						break;
					}
					if (look_class->has_member(name)) {
						resolve_class_member(look_class, name, id);
						GDScriptParser::ClassNode::Member member = look_class->get_member(name);
						GDScriptParser::DataType member_datatype = member.get_datatype();

						switch (member.type) {
							case GDScriptParser::ClassNode::Member::CLASS:
								break; // OK.
							case GDScriptParser::ClassNode::Member::CONSTANT:
								if (member_datatype.kind == GDScriptParser::DataType::SCRIPT) {
									push_error(vformat(R"(%s is not a GDScript.)", name), id);
									return ERR_PARSE_ERROR;
								}
								if (member_datatype.kind != GDScriptParser::DataType::CLASS) {
									push_error(vformat(R"(Constant "%s" is not a preloaded script or class.)", name), id);
									return ERR_PARSE_ERROR;
								}
								break;
							default:
								push_error(vformat(R"(Cannot use %s "%s" in extends chain.)", member.get_type_name(), name), id);
								return ERR_PARSE_ERROR;
						}

						if (member_datatype.class_type == p_class) {
							if (p_class->extends.size() == 1) {
								push_error("Cyclic inheritance.", id);
							} else {
								push_error("Classes can not inherit from their own members.", id);
							}
							return ERR_PARSE_ERROR;
						}

						base = member_datatype;
						found = true;
						break;
					}
				}

				if (!found) {
					push_error(vformat(R"(Could not find base class "%s".)", name), id);
					return ERR_PARSE_ERROR;
				}
			}
		}

		for (int index = extends_index; index < p_class->extends.size(); index++) {
			GDScriptParser::IdentifierNode *id = p_class->extends[index];

			if (base.kind != GDScriptParser::DataType::CLASS) {
				push_error(vformat(R"(Cannot get nested types for extension from non-GDScript type "%s".)", base.to_string()), id);
				return ERR_PARSE_ERROR;
			}

			reduce_identifier_from_base(id, &base);
			GDScriptParser::DataType id_type = id->type_constraint;

			if (!id_type.is_set()) {
				push_error(vformat(R"(Could not find nested type "%s".)", id->name), id);
				return ERR_PARSE_ERROR;
			} else if (id_type.kind != GDScriptParser::DataType::CLASS) {
				if (id_type.kind == GDScriptParser::DataType::SCRIPT) {
					push_error(vformat(R"(%s is not a GDScript.)", id->name), id);
				} else {
					push_error(vformat(R"(Identifier "%s" is not a preloaded script or class.)", id->name), id);
				}
				return ERR_PARSE_ERROR;
			} else if (id_type.class_type == p_class) {
				if (index == p_class->extends.size() - 1) {
					push_error("Cyclic inheritance.", id);
				} else {
					push_error("Classes can not inherit from their own members.", id);
				}
				return ERR_PARSE_ERROR;
			}

			base = id_type;
		}

		result = base;
	}

	/// bind explicit generics from `extends Ass[T, ...]` against Ass's declared generics
	if (!p_class->extends_generic_args.is_empty()) {

		if (result.class_type == nullptr || !result.class_type->has_generic_parameters()) {
			push_error(vformat(R"([Reginleif] "%s" is not generic, so it cannot be extended with type arguments.)", result.to_string()), p_class);
			return ERR_PARSE_ERROR;
		}

		int expected_arg_count = result.class_type->generic_parameters.size();
		int got = p_class->extends_generic_args.size();

		if (got != expected_arg_count) {
			push_error(vformat(R"([Reginleif] "%s" is generic over %d argument(s), but %d were provided in "extends".)", result.to_string(), expected_arg_count, got), p_class);
			return ERR_PARSE_ERROR;
		}

		for (int i = 0; i < got; i++) {
			GDScriptParser::TypeNode* contained_type = p_class->extends_generic_args[i];
			GDScriptParser::DataType arg_type = type_from_metatype(resolve_datatype(contained_type));
			GDScriptParser::IdentifierNode* generic_param = result.class_type->generic_parameters[i];
			StringName param_name = generic_param->name;

			if (generic_param->generic_upper_bound == nullptr) {
				result.generic_type_bindings[param_name] = arg_type;
				continue;
			}

			GDScriptParser::DataType upper_bound_type = type_from_metatype(resolve_datatype(generic_param->generic_upper_bound));
			bool upper_bound_type_unconstrained = upper_bound_type.is_variant() && upper_bound_type.trait_bound_names.is_empty();
			if (upper_bound_type_unconstrained || is_type_compatible(upper_bound_type, arg_type, true, contained_type)) {
				result.generic_type_bindings[param_name] = arg_type;
				continue;
			}

			if (arg_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
				GDScriptParser::IdentifierNode* decl = find_generic_param_decl(arg_type.generic_param);
				if (decl != nullptr && decl->generic_upper_bound != nullptr) {
					GDScriptParser::DataType arg_upper = type_from_metatype(resolve_datatype(decl->generic_upper_bound));
					if (is_type_compatible(upper_bound_type, arg_upper, true, contained_type)) {
						result.generic_type_bindings[param_name] = arg_type;
						continue;
					}
				}
			}
			push_error(vformat(R"([Reginleif] Type argument "%s" for generic parameter "%s" in "extends %s" does not satisfy upper bound "%s".)", arg_type.to_string(), param_name, result.to_string(), upper_bound_type.to_string()), contained_type);
			return ERR_PARSE_ERROR;
		}


	} else if (result.kind == GDScriptParser::DataType::CLASS && result.class_type != nullptr && result.class_type->has_generic_parameters()) {
		push_error(vformat(R"([Reginleif] "%s" is generic and requires type arguments in "extends %s".)", result.to_string(), result.to_string()), p_class);
		return ERR_PARSE_ERROR;
	}

	if (!result.is_set() || result.has_no_type()) {
		// TODO: More specific error messages.
		push_error(vformat(R"(Could not resolve inheritance for class "%s".)", p_class->identifier == nullptr ? "<main>" : p_class->identifier->name), p_class);
		return ERR_PARSE_ERROR;
	}

	// Check for cyclic inheritance.
	const GDScriptParser::ClassNode *base_class = result.class_type;
	while (base_class) {
		if (base_class->fqcn == p_class->fqcn) {
			push_error("Cyclic inheritance.", p_class);
			return ERR_PARSE_ERROR;
		}
		base_class = base_class->base_type.class_type;
	}

	p_class->base_type = result;
	class_type.native_type = result.native_type;
	p_class->self_type = class_type;

	// Apply annotations.
	for (GDScriptParser::AnnotationNode *&E : p_class->annotations) {
		resolve_annotation(E);
		E->apply(parser, p_class, p_class->outer);
	}

	parser->current_class = previous_class;

	return OK;
}

Error GDScriptAnalyzer::resolve_class_inheritance(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	RETURN_IF_ERROR(resolve_class_inheritance(p_class));

	Error err = OK;
	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				const Error inner_err = resolve_class_inheritance(member.m_class, true);
				if (inner_err != OK && err == OK) {
					err = inner_err;
				}
			}
		}
	}

	return err;
}

GDScriptParser::DataType GDScriptAnalyzer::resolve_datatype(GDScriptParser::TypeNode *p_type) {
	GDScriptParser::DataType bad_type;
	bad_type.kind = GDScriptParser::DataType::VARIANT;
	bad_type.type_source = GDScriptParser::DataType::INFERRED;

	if (p_type == nullptr) {
		return bad_type;
	}

	if (p_type->resolved_type.is_resolving()) {
		push_error(R"(Could not resolve datatype: Cyclic reference.)", p_type);
		return bad_type;
	}

	if (!p_type->resolved_type.has_no_type()) {
		return p_type->resolved_type;
	}

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_type->resolved_type = resolving_datatype;

	/// This is the result we'll be ferrying out the function.
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	if (!p_type->trait_bounds.is_empty()) {

		///synthesise an anonymous generic parameter constrained for the traits
		for (GDScriptParser::IdentifierNode* trait_id : p_type->trait_bounds) {
			if (trait_id != nullptr && trait_analyzer != nullptr) {
				///touch the trait registry now so a bad trait name errors here HERE instead
				///of fucking shooting me in the shlonk as a random unconstrained generic later
				if (GDScriptCache::get_global_trait_path(trait_id->name).is_empty() && trait_analyzer->get_local_trait(trait_id->name).is_null()) {
					push_error(vformat(R"([Reginleif] Could not find trait "%s".)", trait_id->name), trait_id);
				}
			}
		}

		result.kind = GDScriptParser::DataType::TRAIT_OBJECT;
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		for (GDScriptParser::IdentifierNode* trait_id : p_type->trait_bounds) {
			result.trait_bound_names.push_back(trait_id->name);
		}

		p_type->resolved_type = result;
		return result;
	}

	if (p_type->type_chain.is_empty()) {
		// void.
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::NIL;
		p_type->resolved_type = result;
		return result;
	}

	const GDScriptParser::IdentifierNode *first_id = p_type->type_chain[0];
	StringName first = first_id->name;
	bool type_found = false;

	/// [Monarch] if the first identifier in the chain is a generic, then
	/// make the generic_param StringName point at that generic, so that the DataType
	/// fully registers itself as being "a proper Generic"
	
	///HACK: could remove some of the code duplication here.
	for (GDScriptParser::FunctionNode* function = parser->current_function; function != nullptr; function = function->source_lambda != nullptr ? function->source_lambda->parent_function : nullptr) {
		if (function->is_generic_parameter(first_id)) {
			result.kind = GDScriptParser::DataType::GENERIC_TYPE;
			result.generic_param = first;
			result.generic_owner_function = function;
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			p_type->resolved_type = result;
			return result;
		}
	}
	
	if (parser->current_class && parser->current_class->is_generic_parameter(first_id)) {
		result.kind = GDScriptParser::DataType::GENERIC_TYPE;
		result.generic_param = first;
		result.generic_owner_class = parser->current_class;
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		p_type->resolved_type = result;
		return result;
	}

	if (first_id->suite && first_id->suite->has_local(first)) {
		const GDScriptParser::SuiteNode::Local &local = first_id->suite->get_local(first);
		if (local.type == GDScriptParser::SuiteNode::Local::CONSTANT) {
			local.constant->usages++;
			result = local.get_datatype();
			if (!result.is_set()) {
				// Don't try to resolve it as the constant can be declared below.
				push_error(vformat(R"(Local constant "%s" is not resolved at this point.)", first), first_id);
				return bad_type;
			}
			if (result.is_meta_type) {
				type_found = true;
			} else if (Ref<Script>(local.constant->initializer->reduced_value).is_valid()) {
				Ref<GDScript> gdscript = local.constant->initializer->reduced_value;
				if (gdscript.is_valid()) {
					Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(gdscript->get_script_path());
					if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
						push_error(vformat(R"(Could not parse script from "%s".)", gdscript->get_script_path()), first_id);
						return bad_type;
					}
					result = ref->get_parser()->head->self_type;
				} else {
					result = make_script_meta_type(local.constant->initializer->reduced_value);
				}
				type_found = true;
			} else {
				push_error(vformat(R"(Local constant "%s" is not a valid type.)", first), first_id);
				return bad_type;
			}
		} else {
			push_error(vformat(R"(Local %s "%s" cannot be used as a type.)", local.get_name(), first), first_id);
			return bad_type;
		}
	}

	if (!type_found) {
		if (first == SNAME("Variant")) {
			if (p_type->type_chain.size() == 2) {
				// May be nested enum.
				const StringName enum_name = p_type->type_chain[1]->name;
				const StringName qualified_name = String(first) + ENUM_SEPARATOR + String(p_type->type_chain[1]->name);
				if (CoreConstants::is_global_enum(qualified_name)) {
					result = make_global_enum_type(enum_name, first, true);
					return result;
				} else {
					push_error(vformat(R"(Name "%s" is not a nested type of "Variant".)", enum_name), p_type->type_chain[1]);
					return bad_type;
				}
			} else if (p_type->type_chain.size() > 2) {
				push_error(R"(Variant only contains enum types, which do not have nested types.)", p_type->type_chain[2]);
				return bad_type;
			}
			result.kind = GDScriptParser::DataType::VARIANT;
		} else if (GDScriptParser::get_builtin_type(first) < Variant::VARIANT_MAX) {
			// Built-in types.
			const Variant::Type builtin_type = GDScriptParser::get_builtin_type(first);

			if (p_type->type_chain.size() == 2) {
				// May be nested enum.
				const StringName enum_name = p_type->type_chain[1]->name;
				if (Variant::has_enum(builtin_type, enum_name)) {
					result = make_builtin_enum_type(enum_name, builtin_type, true);
					return result;
				} else {
					push_error(vformat(R"(Name "%s" is not a nested type of "%s".)", enum_name, first), p_type->type_chain[1]);
					return bad_type;
				}
			} else if (p_type->type_chain.size() > 2) {
				push_error(R"(Built-in types only contain enum types, which do not have nested types.)", p_type->type_chain[2]);
				return bad_type;
			}

			result.kind = GDScriptParser::DataType::BUILTIN;
			result.builtin_type = builtin_type;

			if (builtin_type == Variant::ARRAY) {
				GDScriptParser::DataType container_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(0)));
				if (container_type.kind != GDScriptParser::DataType::VARIANT) {
					container_type.is_constant = false;
					result.set_container_element_type(0, container_type);
				}
			}
			if (builtin_type == Variant::DICTIONARY) {
				GDScriptParser::DataType key_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(0)));
				if (key_type.kind != GDScriptParser::DataType::VARIANT) {
					key_type.is_constant = false;
					result.set_container_element_type(0, key_type);
				}
				GDScriptParser::DataType value_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(1)));
				if (value_type.kind != GDScriptParser::DataType::VARIANT) {
					value_type.is_constant = false;
					result.set_container_element_type(1, value_type);
				}
			}
			if (builtin_type == Variant::SIGNAL && p_type->is_callable_signature) {
				result.has_signal_signature = true;
				for (uint32_t i = 0; i < p_type->container_types.size(); i++) {
					GDScriptParser::DataType param_type = type_from_metatype(resolve_datatype(p_type->container_types[i]));
					param_type.is_constant = false;
					result.callable_params.push_back(param_type);
				}
			}
			if (builtin_type == Variant::CALLABLE && p_type->is_callable_signature) {
				result.has_callable_signature = true;
				for (uint32_t i = 0; i < p_type->container_types.size(); i++) {
					GDScriptParser::DataType param_type = type_from_metatype(resolve_datatype(p_type->container_types[i]));
					param_type.is_constant = false;
					result.callable_params.push_back(param_type);
				}
				GDScriptParser::DataType return_type;
				if (p_type->callable_return != nullptr) {
					return_type = type_from_metatype(resolve_datatype(p_type->callable_return));
				} else {
					return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
					return_type.kind = GDScriptParser::DataType::BUILTIN;
					return_type.builtin_type = Variant::NIL;
				}
				return_type.is_constant = false;
				result.callable_return.push_back(return_type);
			}
		} else if (class_exists(first)) {
			// Native engine classes.
			result.kind = GDScriptParser::DataType::NATIVE;
			result.builtin_type = Variant::OBJECT;
			result.native_type = first;
		} else if (ScriptServer::is_global_class(first)) {
			if (GDScript::is_canonically_equal_paths(parser->script_path, ScriptServer::get_global_class_path(first))) {
				result = parser->head->self_type;
			} else {
				const String path = ScriptServer::get_global_class_path(first);
				if (path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(path);
					if (ref.is_null() || ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
						push_error(vformat(R"(Could not parse global class "%s" from "%s".)", first, ScriptServer::get_global_class_path(first)), p_type);
						return bad_type;
					}
					result = ref->get_parser()->head->self_type;
				} else {
					result = make_script_meta_type(ResourceLoader::load(path, "Script"));
				}
			}
		} else if (ProjectSettings::get_singleton()->has_autoload(first) && ProjectSettings::get_singleton()->get_autoload(first).is_singleton) {
			const ProjectSettings::AutoloadInfo &autoload = ProjectSettings::get_singleton()->get_autoload(first);
			String script_path;
			if (ResourceLoader::get_resource_type(autoload.path) == "PackedScene") {
				// Try to get script from scene if possible.
				if (GDScriptLanguage::get_singleton()->has_any_global_constant(autoload.name)) {
					Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(autoload.name);
					Node *node = Object::cast_to<Node>(constant);
					if (node != nullptr) {
						Ref<GDScript> scr = node->get_script();
						if (scr.is_valid()) {
							script_path = scr->get_script_path();
						}
					}
				}
			} else if (ResourceLoader::get_resource_type(autoload.path) == "GDScript") {
				script_path = autoload.path;
			}
			if (script_path.is_empty()) {
				return bad_type;
			}
			Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(script_path);
			if (ref.is_null()) {
				push_error(vformat(R"(The referenced autoload "%s" (from "%s") could not be loaded.)", first, script_path), p_type);
				return bad_type;
			}
			if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
				push_error(vformat(R"(Could not parse singleton "%s" from "%s".)", first, script_path), p_type);
				return bad_type;
			}
			result = ref->get_parser()->head->self_type;
		} else if (ClassDB::has_enum(parser->current_class->base_type.native_type, first)) {
			// Native enum in current class.
			result = make_native_enum_type(first, parser->current_class->base_type.native_type);
		} else if (CoreConstants::is_global_enum(first)) {
			if (p_type->type_chain.size() > 1) {
				push_error(R"(Enums cannot contain nested types.)", p_type->type_chain[1]);
				return bad_type;
			}
			result = make_global_enum_type(first, StringName());
		} else {
			// Classes in current scope.
			List<GDScriptParser::ClassNode *> script_classes;
			bool found = false;
			get_class_node_current_scope_classes(parser->current_class, &script_classes, p_type);
			for (GDScriptParser::ClassNode *script_class : script_classes) {
				if (found) {
					break;
				}

				if (script_class->identifier && script_class->identifier->name == first) {
					result = script_class->self_type;
					break;
				}
				if (script_class->members_indices.has(first)) {
					resolve_class_member(script_class, first, p_type);

					GDScriptParser::ClassNode::Member member = script_class->get_member(first);
					switch (member.type) {
						case GDScriptParser::ClassNode::Member::CLASS:
							result = member.get_datatype();
							found = true;
							break;
						case GDScriptParser::ClassNode::Member::ENUM:
							result = member.get_datatype();
							found = true;
							break;
						case GDScriptParser::ClassNode::Member::CONSTANT:
							if (member.get_datatype().is_meta_type) {
								result = member.get_datatype();
								found = true;
								break;
							} else if (Ref<Script>(member.constant->initializer->reduced_value).is_valid()) {
								Ref<GDScript> gdscript = member.constant->initializer->reduced_value;
								if (gdscript.is_valid()) {
									Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(gdscript->get_script_path());
									if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
										push_error(vformat(R"(Could not parse script from "%s".)", gdscript->get_script_path()), p_type);
										return bad_type;
									}
									result = ref->get_parser()->head->self_type;
								} else {
									result = make_script_meta_type(member.constant->initializer->reduced_value);
								}
								found = true;
								break;
							}
							[[fallthrough]];
						default:
							push_error(vformat(R"("%s" is a %s, so it can't be used as a type.)", first, member.get_type_name()), p_type);
							return bad_type;
					}
				}
			}
		}
	}

	if (!result.is_set()) {
		push_error(vformat(R"(Could not find type "%s" in the current scope.)", first), p_type);
		return bad_type;
	}

	if (p_type->type_chain.size() > 1) {
		if (result.kind == GDScriptParser::DataType::CLASS) {
			for (uint32_t i = 1; i < p_type->type_chain.size(); i++) {
				GDScriptParser::DataType base = result;
				reduce_identifier_from_base(p_type->type_chain[i], &base);
				result = p_type->type_chain[i]->type_constraint;
				if (!result.is_set()) {
					push_error(vformat(R"(Could not find type "%s" under base "%s".)", p_type->type_chain[i]->name, base.to_string()), p_type->type_chain[1]);
					return bad_type;
				} else if (!result.is_meta_type || !result.is_constant) {
					push_error(vformat(R"(Member "%s" under base "%s" is not a valid type.)", p_type->type_chain[i]->name, base.to_string()), p_type->type_chain[1]);
					return bad_type;
				}
			}
		} else if (result.kind == GDScriptParser::DataType::NATIVE) {
			// Only enums allowed for native.
			if (ClassDB::has_enum(result.native_type, p_type->type_chain[1]->name)) {
				if (p_type->type_chain.size() > 2) {
					push_error(R"(Enums cannot contain nested types.)", p_type->type_chain[2]);
					return bad_type;
				} else {
					result = make_native_enum_type(p_type->type_chain[1]->name, result.native_type);
				}
			} else {
				push_error(vformat(R"(Could not find type "%s" in "%s".)", p_type->type_chain[1]->name, first), p_type->type_chain[1]);
				return bad_type;
			}
		} else {
			push_error(vformat(R"(Could not find nested type "%s" under base "%s".)", p_type->type_chain[1]->name, result.to_string()), p_type->type_chain[1]);
			return bad_type;
		}
	}

	if (!p_type->container_types.is_empty() && !p_type->is_callable_signature) {
		if (result.builtin_type == Variant::ARRAY) {
			if (p_type->container_types.size() != 1) {
				push_error(R"(Typed arrays require exactly one collection element type.)", p_type);
				return bad_type;
			}
		} else if (result.builtin_type == Variant::DICTIONARY) {
			if (p_type->container_types.size() != 2) {
				push_error(R"(Typed dictionaries require exactly two collection element types.)", p_type);
				return bad_type;
			}

		/// [Monarch] Bind those type arguments to the generic parameters.
		} else if(
			(result.kind == GDScriptParser::DataType::CLASS ||
			 result.kind == GDScriptParser::DataType::SCRIPT) &&
			 result.class_type != nullptr &&
			 result.class_type->has_generic_parameters() ) {

			int expected_arg_count = result.class_type->generic_parameters.size();
			int got = p_type -> container_types.size();

			if(got != expected_arg_count) {
				push_error(vformat(R"([Reginleif] The type %s is generic over %d argument(s), but during instantiation, %d argument(s) were provided.)", first, expected_arg_count, got));
				return bad_type;
			}

			///
			for(int i = 0; i < got; i++) {
				GDScriptParser::TypeNode* contained_type = p_type->container_types[i];
				GDScriptParser::DataType arg_type = type_from_metatype(resolve_datatype(contained_type));

				GDScriptParser::IdentifierNode* generic_param = result.class_type->generic_parameters[i];
				StringName param_name = generic_param->name;
				if (generic_param->generic_upper_bound != nullptr) {
					GDScriptParser::DataType upper_bound_type = type_from_metatype(resolve_datatype(generic_param->generic_upper_bound));
					upper_bound_type = resolve_generic_type(upper_bound_type, result.generic_type_bindings);

					bool upper_bound_type_unconstrained = upper_bound_type.is_variant() && upper_bound_type.trait_bound_names.is_empty();
					if (!upper_bound_type_unconstrained && !is_type_compatible(upper_bound_type, arg_type, true, contained_type)) {
						
						/// if arg_type is an open generic, you can't just reject it outright!! you need to check if its own
						/// upper bound satisfies the constraint!! so U: Node -> T: Node is fine! BUT U: int -> T: Node is provably wrong
						/// this is where we do the hard labour of checking that. yay. go me. 
						if (arg_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
							GDScriptParser::IdentifierNode* decl = find_generic_param_decl(arg_type.generic_param);

							if (decl != nullptr && decl->generic_upper_bound != nullptr) {
								GDScriptParser::DataType arg_upper = type_from_metatype(resolve_datatype(decl->generic_upper_bound));
								if (is_type_compatible(upper_bound_type, arg_upper, true, contained_type)) {
									result.generic_type_bindings[param_name] = arg_type;
									continue; /// U's upper bound satisfies T's upper bound, we're good!
								}
							}

							/// no upper bound on U, or its upper bound doesn't satisfy the constraint
							/// most likely provably wrong, fall through to error
						}

						push_error(vformat(
								R"([Reginleif] Type argument '%s' for generic parameter '%s' does not satisfy upper bound '%s'.)",
								arg_type.to_string(),
								param_name,
								upper_bound_type.to_string()),

							contained_type
						);

						return bad_type;

					}
				}

				result.generic_type_bindings[param_name] = arg_type;
			}

		} else {
			push_error(R"([Reginleif] Only arrays, dictionaries and generic classes can specify type arguments.)", p_type);
			return bad_type;
		}
	}

	/// [Monarch] Reginleif: if the resolved type is a generic class but no type arguments
	/// were provided (container_types was empty so the binding block above was skipped),
	/// that means the user wrote e.g. `var x: Box` instead of `var x: Box[int]`.
	if ((result.kind == GDScriptParser::DataType::CLASS ||
	     result.kind == GDScriptParser::DataType::SCRIPT ) &&
			result.generic_type_bindings.is_empty() &&
			result.class_type != nullptr &&
			result.class_type->has_generic_parameters()) {
		push_error(vformat(R"([Reginleif] Generic class "%s" requires type arguments. Use "%s[T]" syntax.)", first, first), p_type);
		return bad_type;
	}

	p_type->resolved_type = result;
	return result;
}

void GDScriptAnalyzer::resolve_class_member(GDScriptParser::ClassNode *p_class, const StringName &p_name, const GDScriptParser::Node *p_source) {
	ERR_FAIL_COND(!p_class->has_member(p_name));
	resolve_class_member(p_class, p_class->members_indices[p_name], p_source);
}

void GDScriptAnalyzer::resolve_class_member(GDScriptParser::ClassNode *p_class, uint32_t p_index, const GDScriptParser::Node *p_source) {
	ERR_FAIL_UNSIGNED_INDEX(p_index, p_class->members.size());

	GDScriptParser::ClassNode::Member &member = p_class->members[p_index];
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = member.get_source_node();
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class member", p_source);
	Finally finally([&]() {
		ensure_cached_external_parser_for_class(member.get_datatype().class_type, p_class, "Trying to resolve datatype of class member", p_source);
		GDScriptParser::DataType member_type = member.get_datatype();
		for (int i = 0; i < member_type.get_container_element_type_count(); ++i) {
			ensure_cached_external_parsers_for_datatype(member_type.get_container_element_type(i), p_class, "Trying to resolve datatype of class member", p_source);
		}
		for (const KeyValue<StringName, GDScriptParser::DataType>& E : member_type.generic_type_bindings) {
			ensure_cached_external_parsers_for_datatype(E.value, p_class, "Trying to resolve generic binding of class member", p_source);
		}
	});

	if (member.get_datatype().is_resolving()) {
		push_error(vformat(R"(Could not resolve member "%s": Cyclic reference.)", member.get_name()), p_source);
		return;
	}

	if (member.get_datatype().is_set()) {
		return;
	}

	// If it's already resolving, that's ok.
	if (!p_class->base_type.is_resolving()) {
		Error err = resolve_class_inheritance(p_class);
		if (err) {
			return;
		}
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s (While resolving external class member "%s").)", p_class->self_type.script_path, error_names[err], member.get_name()), p_source);
			return;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_member(p_class, p_index);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve external class member "%s".)", member.get_name()), p_source);
			return;
		}

		return;
	}

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;

	{
#ifdef DEBUG_ENABLED
		GDScriptParser::Node *member_node = member.get_source_node();
		if (member_node && member_node->type != GDScriptParser::Node::ANNOTATION) {
			// Apply @warning_ignore annotations before resolving member.
			for (GDScriptParser::AnnotationNode *&E : member_node->annotations) {
				if (E->name == SNAME("@warning_ignore")) {
					resolve_annotation(E);
					E->apply(parser, member.variable, p_class);
				}
			}
		}
#endif // DEBUG_ENABLED
		switch (member.type) {
			case GDScriptParser::ClassNode::Member::VARIABLE: {
				bool previous_static_context = static_context;
				static_context = member.variable->is_static;

				check_class_member_name_conflict(p_class, member.variable->identifier->name, member.variable);

				member.variable->type_constraint = resolving_datatype;


				/// [Monarch] This is where the variable actually gets resolved. So you can surgically plug
				/// The implementation of generics in here.
				resolve_variable(member.variable, false);

				resolve_pending_lambda_bodies();

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.variable->annotations) {
					if (E->name != SNAME("@warning_ignore")) {
						resolve_annotation(E);
						E->apply(parser, member.variable, p_class);
					}
				}

				static_context = previous_static_context;

#ifdef DEBUG_ENABLED
				if (member.variable->exported && member.variable->onready) {
					parser->push_warning(member.variable, GDScriptWarning::ONREADY_WITH_EXPORT);
				}
				if (member.variable->initializer) {
					// Check if it is call to get_node() on self (using shorthand $ or not), so we can check if @onready is needed.
					// This could be improved by traversing the expression fully and checking the presence of get_node at any level.
					if (!member.variable->is_static && !member.variable->onready && member.variable->initializer && (member.variable->initializer->type == GDScriptParser::Node::GET_NODE || member.variable->initializer->type == GDScriptParser::Node::CALL || member.variable->initializer->type == GDScriptParser::Node::CAST)) {
						GDScriptParser::Node *expr = member.variable->initializer;
						if (expr->type == GDScriptParser::Node::CAST) {
							expr = static_cast<GDScriptParser::CastNode *>(expr)->operand;
						}
						bool is_get_node = expr->type == GDScriptParser::Node::GET_NODE;
						bool is_using_shorthand = is_get_node;
						if (!is_get_node && expr->type == GDScriptParser::Node::CALL) {
							is_using_shorthand = false;
							GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(expr);
							if (call->function_name == SNAME("get_node")) {
								switch (call->get_callee_type()) {
									case GDScriptParser::Node::IDENTIFIER: {
										is_get_node = true;
									} break;
									case GDScriptParser::Node::SUBSCRIPT: {
										GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(call->callee);
										is_get_node = subscript->is_attribute && subscript->base->type == GDScriptParser::Node::SELF;
									} break;
									default:
										break;
								}
							}
						}
						if (is_get_node) {
							String offending_syntax = "get_node()";
							if (is_using_shorthand) {
								GDScriptParser::GetNodeNode *get_node_node = static_cast<GDScriptParser::GetNodeNode *>(expr);
								offending_syntax = get_node_node->use_dollar ? "$" : "%";
							}
							parser->push_warning(member.variable, GDScriptWarning::GET_NODE_DEFAULT_WITHOUT_ONREADY, offending_syntax);
						}
					}
				}
#endif // DEBUG_ENABLED
			} break;
			case GDScriptParser::ClassNode::Member::CONSTANT: {
				check_class_member_name_conflict(p_class, member.constant->identifier->name, member.constant);
				member.constant->type_constraint = resolving_datatype;
				resolve_constant(member.constant, false);

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.constant->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.constant, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::SIGNAL: {
				check_class_member_name_conflict(p_class, member.signal->identifier->name, member.signal);

				member.signal->signal_type = resolving_datatype;

				// This is the _only_ way to declare a signal. Therefore, we can generate its
				// MethodInfo inline so it's a tiny bit more efficient.
				MethodInfo mi = MethodInfo(member.signal->identifier->name);

				for (GDScriptParser::ParameterNode *param : member.signal->parameters) {
					GDScriptParser::DataType param_type = type_from_metatype(resolve_datatype(param->datatype_specifier));
					param->type_constraint = param_type;
#ifdef DEBUG_ENABLED
					if (param->datatype_specifier == nullptr) {
						parser->push_warning(param, GDScriptWarning::UNTYPED_DECLARATION, "Parameter", param->identifier->name);
					}
#endif // DEBUG_ENABLED
					mi.arguments.push_back(param_type.to_property_info(param->identifier->name));
					// Signals do not support parameter default values.
				}
				member.signal->signal_type = make_signal_type(mi);
				member.signal->signal_type.has_signal_signature = true;
				for (const GDScriptParser::ParameterNode* signal_param : member.signal->parameters) {
					GDScriptParser::DataType signal_param_type = signal_param->type_constraint;
					signal_param_type.is_constant = false;
					member.signal->signal_type.callable_params.push_back(signal_param_type);
				}

				member.signal->method_info = mi;

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.signal->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.signal, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::ENUM: {
				check_class_member_name_conflict(p_class, member.m_enum->identifier->name, member.m_enum);

				member.m_enum->enum_type = resolving_datatype;
				GDScriptParser::DataType enum_type = make_class_enum_type(member.m_enum->identifier->name, p_class, parser->script_path, true);

				const GDScriptParser::EnumNode *prev_enum = current_enum;
				current_enum = member.m_enum;

				Dictionary dictionary;
				for (GDScriptParser::EnumNode::Value &element : member.m_enum->values) {
					if (element.custom_value) {
						reduce_expression(element.custom_value);
						if (!element.custom_value->is_constant) {
							push_error(R"(Enum values must be constant.)", element.custom_value);
						} else if (element.custom_value->reduced_value.get_type() != Variant::INT) {
							push_error(R"(Enum values must be integers.)", element.custom_value);
						} else {
							element.value = element.custom_value->reduced_value;
							element.resolved = true;
						}
					} else {
						if (element.index > 0) {
							element.value = element.parent_enum->values[element.index - 1].value + 1;
						} else {
							element.value = 0;
						}
						element.resolved = true;
					}

					enum_type.enum_values[element.identifier->name] = element.value;
					dictionary[String(element.identifier->name)] = element.value;

#ifdef DEBUG_ENABLED
					// Named enum identifiers do not shadow anything since you can only access them with `NamedEnum.ENUM_VALUE`.
					if (member.m_enum->identifier->name == StringName()) {
						is_shadowing(element.identifier, "enum member", false);
					}
#endif // DEBUG_ENABLED
				}

				current_enum = prev_enum;

				dictionary.make_read_only();
				member.m_enum->enum_type = enum_type;
				member.m_enum->dictionary = dictionary;

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.m_enum->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.m_enum, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::FUNCTION:
				for (GDScriptParser::AnnotationNode *&E : member.function->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.function, p_class);
				}
				resolve_function_signature(member.function, p_source);
				break;
			case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
				member.enum_value.identifier->type_constraint = resolving_datatype;

				if (member.enum_value.custom_value) {
					check_class_member_name_conflict(p_class, member.enum_value.identifier->name, member.enum_value.custom_value);

					const GDScriptParser::EnumNode *prev_enum = current_enum;
					current_enum = member.enum_value.parent_enum;
					reduce_expression(member.enum_value.custom_value);
					current_enum = prev_enum;

					if (!member.enum_value.custom_value->is_constant) {
						push_error(R"(Enum values must be constant.)", member.enum_value.custom_value);
					} else if (member.enum_value.custom_value->reduced_value.get_type() != Variant::INT) {
						push_error(R"(Enum values must be integers.)", member.enum_value.custom_value);
					} else {
						member.enum_value.value = member.enum_value.custom_value->reduced_value;
						member.enum_value.resolved = true;
					}
				} else {
					check_class_member_name_conflict(p_class, member.enum_value.identifier->name, member.enum_value.parent_enum);

					if (member.enum_value.index > 0) {
						const GDScriptParser::EnumNode::Value &prev_value = member.enum_value.parent_enum->values[member.enum_value.index - 1];
						resolve_class_member(p_class, prev_value.identifier->name, member.enum_value.identifier);
						member.enum_value.value = prev_value.value + 1;
					} else {
						member.enum_value.value = 0;
					}
					member.enum_value.resolved = true;
				}

				// Also update the original references.
				member.enum_value.parent_enum->values[member.enum_value.index] = member.enum_value;

				member.enum_value.identifier->type_constraint = make_class_enum_type(UNNAMED_ENUM, p_class, parser->script_path, false);
			} break;
			case GDScriptParser::ClassNode::Member::CLASS:
				check_class_member_name_conflict(p_class, member.m_class->identifier->name, member.m_class);
				// If it's already resolving, that's ok.
				if (!member.m_class->base_type.is_resolving()) {
					resolve_class_inheritance(member.m_class, p_source);
				}
				break;
			case GDScriptParser::ClassNode::Member::GROUP:
				// No-op, but needed to silence warnings.
				break;
			case GDScriptParser::ClassNode::Member::UNDEFINED:
				ERR_PRINT("Trying to resolve undefined member.");
				break;
		}
	}

	parser->current_class = previous_class;
}

void GDScriptAnalyzer::resolve_class_interface(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class interface", p_source);

	if (!p_class->resolved_interface) {
#ifdef DEBUG_ENABLED
		bool has_static_data = p_class->has_static_data;
#endif // DEBUG_ENABLED

		if (!parser->has_class(p_class)) {
			if (parser_ref.is_null()) {
				// Error already pushed.
				return;
			}

			Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
			if (err) {
				push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
				return;
			}

			GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
			GDScriptParser *other_parser = parser_ref->get_parser();

			int error_count = other_parser->errors.size();
			other_analyzer->resolve_class_interface(p_class);
			if (other_parser->errors.size() > error_count) {
				push_error(vformat(R"(Could not resolve class "%s".)", p_class->fqcn), p_source);
				return;
			}

			return;
		}

		p_class->resolved_interface = true;

		if (resolve_class_inheritance(p_class) != OK) {
			return;
		}

		GDScriptParser::DataType base_type = p_class->base_type;
		if (base_type.kind == GDScriptParser::DataType::CLASS) {
			GDScriptParser::ClassNode *base_class = base_type.class_type;
			resolve_class_interface(base_class, p_class);
		}

		for (uint32_t i = 0; i < p_class->members.size(); i++) {
			resolve_class_member(p_class, i);

#ifdef DEBUG_ENABLED
			if (!has_static_data) {
				GDScriptParser::ClassNode::Member member = p_class->members[i];
				if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
					has_static_data = member.m_class->has_static_data;
				}
			}
#endif // DEBUG_ENABLED
		}

#ifdef DEBUG_ENABLED
		if (!has_static_data && p_class->annotated_static_unload) {
			GDScriptParser::Node *static_unload = nullptr;
			for (GDScriptParser::AnnotationNode *node : p_class->annotations) {
				if (node->name == "@static_unload") {
					static_unload = node;
					break;
				}
			}
			parser->push_warning(static_unload ? static_unload : p_class, GDScriptWarning::REDUNDANT_STATIC_UNLOAD);
		}
#endif // DEBUG_ENABLED
	}
}

void GDScriptAnalyzer::resolve_class_interface(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	resolve_class_interface(p_class);

	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				resolve_class_interface(member.m_class, true);
			}
		}
	}
}

void GDScriptAnalyzer::resolve_class_body(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class body", p_source);

	if (p_class->resolved_body) {
		return;
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
			return;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_body(p_class);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve class "%s".)", p_class->fqcn), p_source);
			return;
		}

		return;
	}

	p_class->resolved_body = true;

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	resolve_class_interface(p_class, p_source);

	GDScriptParser::DataType base_type = p_class->base_type;
	if (base_type.kind == GDScriptParser::DataType::CLASS) {
		GDScriptParser::ClassNode *base_class = base_type.class_type;
		resolve_class_body(base_class, p_class);
	}
	
	///check impls and trait resolution here
	for (GDScriptParser::ImplNode* impl : p_class->impls) {
		trait_analyzer->resolve_impl(impl);
	}
	trait_analyzer->check_trait_satisfaction(p_class);

	// Do functions, properties, and groups now.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
			// Apply annotations.
			for (GDScriptParser::AnnotationNode *&E : member.function->annotations) {
				resolve_annotation(E);
				E->apply(parser, member.function, p_class);
			}
			resolve_function_body(member.function);
		} else if (member.type == GDScriptParser::ClassNode::Member::VARIABLE && member.variable->property != GDScriptParser::VariableNode::PROP_NONE) {
			if (member.variable->property == GDScriptParser::VariableNode::PROP_INLINE) {
				if (member.variable->getter != nullptr) {
					member.variable->getter->return_type = member.variable->datatype_specifier;
					member.variable->getter->return_type_constraint = member.get_datatype();

					resolve_function_body(member.variable->getter);
				}
				if (member.variable->setter != nullptr) {
					ERR_CONTINUE(member.variable->setter->parameters.is_empty());
					member.variable->setter->parameters[0]->datatype_specifier = member.variable->datatype_specifier;
					member.variable->setter->parameters[0]->type_constraint = member.get_datatype();

					resolve_function_body(member.variable->setter);
				}
			}
		} else if (member.type == GDScriptParser::ClassNode::Member::GROUP) {
			// Apply annotation (`@export_{category,group,subgroup}`).
			resolve_annotation(member.annotation);
			member.annotation->apply(parser, nullptr, p_class);
		}
	}

	// Check unused variables and datatypes of property getters and setters.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::VARIABLE) {
#ifdef DEBUG_ENABLED
			if (member.variable->usages == 0 && String(member.variable->identifier->name).begins_with("_")) {
				parser->push_warning(member.variable->identifier, GDScriptWarning::UNUSED_PRIVATE_CLASS_VARIABLE, member.variable->identifier->name);
			}
#endif // DEBUG_ENABLED

			if (member.variable->property == GDScriptParser::VariableNode::PROP_SETGET) {
				GDScriptParser::FunctionNode *getter_function = nullptr;
				GDScriptParser::FunctionNode *setter_function = nullptr;

				bool has_valid_getter = false;
				bool has_valid_setter = false;

				if (member.variable->getter_pointer != nullptr) {
					if (p_class->has_function(member.variable->getter_pointer->name)) {
						getter_function = p_class->get_member(member.variable->getter_pointer->name).function;
					}

					if (getter_function == nullptr) {
						push_error(vformat(R"(Getter "%s" not found.)", member.variable->getter_pointer->name), member.variable);
					} else {
						GDScriptParser::DataType return_datatype = getter_function->return_type_constraint;
						if (getter_function->return_type != nullptr) {
							return_datatype = getter_function->return_type->resolved_type;
							return_datatype.is_meta_type = false;
						}
						return_datatype = return_datatype.as_hard_type();

						if (getter_function->parameters.size() != 0 || return_datatype.has_no_type()) {
							push_error(vformat(R"(Function "%s" cannot be used as getter because of its signature.)", getter_function->identifier->name), member.variable);
						} else if (!is_type_compatible(member.variable->type_constraint, return_datatype, true)) {
							push_error(vformat(R"(Function with return type "%s" cannot be used as getter for a property of type "%s".)", return_datatype.to_string(), member.variable->type_constraint.to_string()), member.variable);

						} else {
							has_valid_getter = true;
#ifdef DEBUG_ENABLED
							check_conversion_warnings(member.variable, return_datatype, member.variable->type_constraint);
#endif // DEBUG_ENABLED
						}
					}
				}

				if (member.variable->setter_pointer != nullptr) {
					if (p_class->has_function(member.variable->setter_pointer->name)) {
						setter_function = p_class->get_member(member.variable->setter_pointer->name).function;
					}

					if (setter_function == nullptr) {
						push_error(vformat(R"(Setter "%s" not found.)", member.variable->setter_pointer->name), member.variable);

					} else if (setter_function->parameters.size() != 1) {
						push_error(vformat(R"(Function "%s" cannot be used as setter because of its signature.)", setter_function->identifier->name), member.variable);

					} else if (!is_type_compatible(member.variable->type_constraint, setter_function->parameters[0]->type_constraint, true)) {
						push_error(vformat(R"(Function with argument type "%s" cannot be used as setter for a property of type "%s".)", setter_function->parameters[0]->type_constraint.to_string(), member.variable->type_constraint.to_string()), member.variable);

					} else {
						has_valid_setter = true;

#ifdef DEBUG_ENABLED
						check_conversion_warnings(member.variable, member.variable->type_constraint, setter_function->parameters[0]->type_constraint);
#endif // DEBUG_ENABLED
					}
				}

				if (member.variable->type_constraint.is_variant() && has_valid_getter && has_valid_setter) {
					if (!is_type_compatible(getter_function->return_type_constraint.as_hard_type(), setter_function->parameters[0]->type_constraint, true)) {
						push_error(vformat(R"(Getter with type "%s" cannot be used along with setter of type "%s".)", getter_function->return_type_constraint.to_string_strict(), setter_function->parameters[0]->type_constraint.to_string()), member.variable);
					}
				}
			}
		} else if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
#ifdef DEBUG_ENABLED
			if (member.signal->usages == 0) {
				parser->push_warning(member.signal->identifier, GDScriptWarning::UNUSED_SIGNAL, member.signal->identifier->name);
			}
#endif // DEBUG_ENABLED
		}
	}

	if (!pending_body_resolution_lambdas.is_empty()) {
		ERR_PRINT("GDScript bug (please report): Not all pending lambda bodies were resolved in time.");
		resolve_pending_lambda_bodies();
	}

	// Resolve base abstract class/method implementation requirements.
	if (!p_class->is_abstract) {
		HashSet<StringName> implemented_funcs;
		const GDScriptParser::ClassNode *base_class = p_class;
		while (base_class != nullptr) {
			if (!base_class->is_abstract && base_class != p_class) {
				break;
			}
			for (GDScriptParser::ClassNode::Member member : base_class->members) {
				if (member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
					if (member.function->is_abstract) {
						if (base_class == p_class) {
							const String class_name = p_class->identifier == nullptr ? p_class->fqcn.get_file() : String(p_class->identifier->name);
							push_error(vformat(R"*(Class "%s" is not abstract but contains abstract methods. Mark the class as "@abstract" or remove "@abstract" from all methods in this class.)*", class_name), p_class);
							break;
						} else if (!implemented_funcs.has(member.function->identifier->name)) {
							const String class_name = p_class->identifier == nullptr ? p_class->fqcn.get_file() : String(p_class->identifier->name);
							const String base_class_name = base_class->identifier == nullptr ? base_class->fqcn.get_file() : String(base_class->identifier->name);
							push_error(vformat(R"*(Class "%s" must implement "%s.%s()" and other inherited abstract methods or be marked as "@abstract".)*", class_name, base_class_name, member.function->identifier->name), p_class, p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column);
							break;
						}
					} else {
						implemented_funcs.insert(member.function->identifier->name);
					}
				}
			}
			if (base_class->base_type.kind == GDScriptParser::DataType::CLASS) {
				base_class = base_class->base_type.class_type;
			} else if (base_class->base_type.kind == GDScriptParser::DataType::SCRIPT) {
				Ref<GDScriptParserRef> base_parser_ref = parser->get_depended_parser_for(base_class->base_type.script_path);
				ERR_BREAK(base_parser_ref.is_null());
				base_class = base_parser_ref->get_parser()->head;
			} else {
				break;
			}
		}
	}

	parser->current_class = previous_class;
}

void GDScriptAnalyzer::resolve_class_body(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	resolve_class_body(p_class);

	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				resolve_class_body(member.m_class, true);
			}
		}
	}
}

void GDScriptAnalyzer::resolve_node(GDScriptParser::Node *p_node, bool p_is_root) {
	ERR_FAIL_NULL_MSG(p_node, "Trying to resolve type of a null node.");

	switch (p_node->type) {
		case GDScriptParser::Node::NONE:
			break; // Unreachable.
		case GDScriptParser::Node::CLASS:
			// NOTE: Currently this route is never executed, `resolve_class_*()` is called directly.
			if (OK == resolve_class_inheritance(static_cast<GDScriptParser::ClassNode *>(p_node), true)) {
				resolve_class_interface(static_cast<GDScriptParser::ClassNode *>(p_node), true);
				resolve_class_body(static_cast<GDScriptParser::ClassNode *>(p_node), true);
			}
			break;
		case GDScriptParser::Node::CONSTANT:
			resolve_constant(static_cast<GDScriptParser::ConstantNode *>(p_node), true);
			break;
		case GDScriptParser::Node::FOR:
			resolve_for(static_cast<GDScriptParser::ForNode *>(p_node));
			break;
		case GDScriptParser::Node::IF:
			resolve_if(static_cast<GDScriptParser::IfNode *>(p_node));
			break;
		case GDScriptParser::Node::SUITE:
			resolve_suite(static_cast<GDScriptParser::SuiteNode *>(p_node));
			break;
		case GDScriptParser::Node::VARIABLE:
			resolve_variable(static_cast<GDScriptParser::VariableNode *>(p_node), true);
			break;
		case GDScriptParser::Node::WHILE:
			resolve_while(static_cast<GDScriptParser::WhileNode *>(p_node));
			break;
		case GDScriptParser::Node::ANNOTATION:
			resolve_annotation(static_cast<GDScriptParser::AnnotationNode *>(p_node));
			break;
		case GDScriptParser::Node::ASSERT:
			resolve_assert(static_cast<GDScriptParser::AssertNode *>(p_node));
			break;
		case GDScriptParser::Node::MATCH:
			resolve_match(static_cast<GDScriptParser::MatchNode *>(p_node));
			break;
		case GDScriptParser::Node::MATCH_BRANCH:
			resolve_match_branch(static_cast<GDScriptParser::MatchBranchNode *>(p_node), nullptr);
			break;
		case GDScriptParser::Node::PARAMETER:
			resolve_parameter(static_cast<GDScriptParser::ParameterNode *>(p_node));
			break;
		case GDScriptParser::Node::PATTERN:
			resolve_match_pattern(static_cast<GDScriptParser::PatternNode *>(p_node), nullptr);
			break;
		case GDScriptParser::Node::RETURN:
			resolve_return(static_cast<GDScriptParser::ReturnNode *>(p_node));
			break;
		case GDScriptParser::Node::TYPE:
			resolve_datatype(static_cast<GDScriptParser::TypeNode *>(p_node));
			break;
		// Resolving expression is the same as reducing them.
		case GDScriptParser::Node::ARRAY:
		case GDScriptParser::Node::ASSIGNMENT:
		case GDScriptParser::Node::AWAIT:
		case GDScriptParser::Node::BINARY_OPERATOR:
		case GDScriptParser::Node::CALL:
		case GDScriptParser::Node::CAST:
		case GDScriptParser::Node::DICTIONARY:
		case GDScriptParser::Node::GET_NODE:
		case GDScriptParser::Node::IDENTIFIER:
		case GDScriptParser::Node::LAMBDA:
		case GDScriptParser::Node::LITERAL:
		case GDScriptParser::Node::PRELOAD:
		case GDScriptParser::Node::SELF:
		case GDScriptParser::Node::SUBSCRIPT:
		case GDScriptParser::Node::TERNARY_OPERATOR:
		case GDScriptParser::Node::TYPE_TEST:
		case GDScriptParser::Node::UNARY_OPERATOR:
			reduce_expression(static_cast<GDScriptParser::ExpressionNode *>(p_node), p_is_root);
			break;
		case GDScriptParser::Node::BREAK:
		case GDScriptParser::Node::BREAKPOINT:
		case GDScriptParser::Node::CONTINUE:
		case GDScriptParser::Node::ENUM:
		case GDScriptParser::Node::FUNCTION:
		case GDScriptParser::Node::PASS:
		case GDScriptParser::Node::SIGNAL:
			// Nothing to do.
		case GDScriptParser::Node::TRAIT:
		case GDScriptParser::Node::IMPL:
			break;
	}
}

void GDScriptAnalyzer::resolve_annotation(GDScriptParser::AnnotationNode *p_annotation) {
	ERR_FAIL_COND_MSG(!parser->valid_annotations.has(p_annotation->name), vformat(R"(Annotation "%s" not found to validate.)", p_annotation->name));

	if (p_annotation->is_resolved) {
		return;
	}
	p_annotation->is_resolved = true;

	if (p_annotation->name == SNAME("@attach_to")) {
		GDScriptParser::DataType base;
		HashSet<StringName> seen_traits;
		for (GDScriptParser::TypeNode* type_node : p_annotation->type_arguments) {
			GDScriptParser::DataType t = resolve_datatype(type_node);

			if (!t.is_set() || (t.is_variant() && t.kind != GDScriptParser::DataType::TRAIT_OBJECT)) {
				push_error(R"([Reginleif]"@attach_to" argument could not be resolved.)", type_node);
				continue;
			}

			if (t.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
				for (const StringName& trait_name : t.trait_bound_names) {
					if (!seen_traits.has(trait_name)) {
						seen_traits.insert(trait_name);
					}
				}
				continue;
			}

			if (t.kind != GDScriptParser::DataType::NATIVE && t.kind != GDScriptParser::DataType::CLASS) {
				push_error(R"([Reginleif] "@attach_to" accepts classes and trait bounds only.)", type_node);
				continue;
			}
			if (!base.is_set()) {
				base = t;
			} else if (is_type_compatible(base, t, false)) {
				base = t;
			} else if (!is_type_compatible(t, base, false)) {
				push_error(vformat(R"([Reginleif] "%s" and "%s" are unrelated classes. No host can be both.)", base.to_string(), t.to_string()), type_node);
			}
		}
		for (const StringName& trait_name : seen_traits) {
			p_annotation->attach_to_traits.push_back(trait_name);
		}
		p_annotation->attach_to_base = base;
		return;
	}

	const MethodInfo &annotation_info = parser->valid_annotations[p_annotation->name].info;

	for (uint32_t i = 0, j = 0; i < p_annotation->arguments.size(); i++) {
		GDScriptParser::ExpressionNode *argument = p_annotation->arguments[i];
		const PropertyInfo &argument_info = annotation_info.arguments[j];

		if (j + 1 < annotation_info.arguments.size()) {
			++j;
		}

		reduce_expression(argument);

		bool is_argument_value_reduced = false;
		Variant value = make_expression_reduced_value(argument, is_argument_value_reduced);
		if (!is_argument_value_reduced) {
			push_error(vformat(R"(Argument %d of annotation "%s" isn't a constant expression.)", i + 1, p_annotation->name), argument);
			return;
		}

		if (value.get_type() != argument_info.type) {
#ifdef DEBUG_ENABLED
			check_conversion_warnings(argument, argument->type_constraint, type_from_property(argument_info, true, argument));
#endif // DEBUG_ENABLED

			if (!Variant::can_convert_strict(value.get_type(), argument_info.type)) {
				push_error(vformat(R"(Invalid argument for annotation "%s": argument %d should be "%s" but is "%s".)", p_annotation->name, i + 1, Variant::get_type_name(argument_info.type), argument->type_constraint.to_string()), argument);
				return;
			}

			Variant converted_to;
			const Variant *converted_from = &value;
			Callable::CallError call_error;
			Variant::construct(argument_info.type, converted_to, &converted_from, 1, call_error);

			if (call_error.error != Callable::CallError::CALL_OK) {
				push_error(vformat(R"(Cannot convert argument %d of annotation "%s" from "%s" to "%s".)", i + 1, p_annotation->name, Variant::get_type_name(value.get_type()), Variant::get_type_name(argument_info.type)), argument);
				return;
			}

			value = converted_to;
		}

		p_annotation->resolved_arguments.push_back(value);
	}
}

void GDScriptAnalyzer::resolve_function_signature(GDScriptParser::FunctionNode *p_function, const GDScriptParser::Node *p_source, bool p_is_lambda) {
	if (p_source == nullptr) {
		p_source = p_function;
	}

	StringName function_name = p_function->identifier != nullptr ? p_function->identifier->name : StringName();

	if (p_function->return_type_constraint.is_resolving()) {
		push_error(vformat(R"(Could not resolve function "%s": Cyclic reference.)", function_name), p_source);
		return;
	}

	if (p_function->resolved_signature) {
		return;
	}
	p_function->resolved_signature = true;

	GDScriptParser::FunctionNode *previous_function = parser->current_function;
	parser->current_function = p_function;
	bool previous_static_context = static_context;
	if (p_is_lambda) {
		// For lambdas this is determined from the context, the `static` keyword is not allowed.
		p_function->is_static = static_context;
	} else {
		// For normal functions, this is determined in the parser by the `static` keyword.
		static_context = p_function->is_static;
	}

	MethodInfo method_info;
	method_info.name = function_name;
	if (p_function->is_static) {
		method_info.flags |= MethodFlags::METHOD_FLAG_STATIC;
	}

	GDScriptParser::DataType prev_datatype = p_function->return_type_constraint;

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_function->return_type_constraint = resolving_datatype;

	int default_value_count = 0;

	HashSet<StringName> seen_generic_params;
	for (GDScriptParser::IdentifierNode* param : p_function->generic_parameters) {
		if (param == nullptr) {
			continue;
		}

		const StringName this_name = param->name;
		if (seen_generic_params.has(this_name)) {
			push_error(vformat(R"([Reginleif] Caught duplicate generic parameter '%s'. Consider naming it something else.)", this_name), param);
			continue;
		}
		seen_generic_params.insert(this_name);

		/// shadowing is cringe, said sonic the hedgehog
		if (parser->current_class != nullptr) {
			for (const GDScriptParser::IdentifierNode* class_param : parser->current_class->generic_parameters) {

				if (class_param != nullptr && class_param->name == this_name) {
					push_error(vformat(R"([Reginleif] Function generic parameter '%s' shadows a class-level generic parameter of the same name. Rename one of them.)", this_name), param);
					break;
				}
				
			}
		}



		if (GDScriptParser::get_builtin_type(this_name) < Variant::VARIANT_MAX) {
			push_error(vformat(R"([Reginleif] Function generic parameter "%s" hides a built-in type.)", this_name), param);
		} else if (class_exists(this_name)) {
			push_error(vformat(R"([Reginleif] Function generic parameter "%s" hides a native class.)", this_name), param);
		} else if (ScriptServer::is_global_class(this_name) &&
				(!GDScript::is_canonically_equal_paths(ScriptServer::get_global_class_path(this_name), parser->script_path) || parser->current_class != parser->head)) {
			push_error(vformat(R"([Reginleif] Function generic parameter "%s" hides a global script class.)", this_name), param);
		} else if (ProjectSettings::get_singleton()->has_autoload(this_name) &&
				ProjectSettings::get_singleton()->get_autoload(this_name).is_singleton) {
			push_error(vformat(R"([Reginleif] Function generic parameter "%s" hides an autoload.)", this_name), param);
		}

		if (param->generic_upper_bound != nullptr) {
			GDScriptParser::DataType bound_type = type_from_metatype(resolve_datatype(param->generic_upper_bound));
			if (bound_type.kind == GDScriptParser::DataType::GENERIC_TYPE && bound_type.generic_param == this_name) {
				///same treatment here.
				push_error(vformat(R"([Reginleif] Please don't bind the generic %s against itself.)", this_name), param->generic_upper_bound);
			}
		}
	}


	for (GDScriptParser::ParameterNode *param : p_function->parameters) {
		resolve_parameter(param);
		method_info.arguments.push_back(param->type_constraint.to_property_info(param->identifier->name));
#ifdef DEBUG_ENABLED
		is_shadowing(param->identifier, "function parameter", true);
#endif // DEBUG_ENABLED

		if (param->initializer) {
			default_value_count++;

			if (param->initializer->is_constant) {
				p_function->default_arg_values.push_back(param->initializer->reduced_value);
			} else {
				p_function->default_arg_values.push_back(Variant()); // Prevent shift.
			}
		}
	}

	if (p_function->is_vararg()) {
		resolve_parameter(p_function->rest_parameter);
		if (p_function->rest_parameter->datatype_specifier != nullptr) {
			GDScriptParser::DataType specified_type = p_function->rest_parameter->type_constraint;
			if (specified_type.kind != GDScriptParser::DataType::BUILTIN || specified_type.builtin_type != Variant::ARRAY) {
				push_error(vformat(R"(The rest parameter type must be "Array", but "%s" is specified.)", specified_type.to_string()), p_function->rest_parameter->datatype_specifier);
			} else if ((specified_type.has_container_element_type(0) && !specified_type.get_container_element_type(0).is_variant())) {
				push_error(R"(Typed arrays are currently not supported for the rest parameter.)", p_function->rest_parameter->datatype_specifier);
			}
		} else {
			GDScriptParser::DataType inferred_type;
			inferred_type.type_source = GDScriptParser::DataType::INFERRED;
			inferred_type.kind = GDScriptParser::DataType::BUILTIN;
			inferred_type.builtin_type = Variant::ARRAY;
			p_function->rest_parameter->type_constraint = inferred_type;
		}
#ifdef DEBUG_ENABLED
		is_shadowing(p_function->rest_parameter->identifier, "function parameter", true);
#endif // DEBUG_ENABLED
	}

	if (!p_is_lambda && function_name == GDScriptLanguage::get_singleton()->strings._init) {
		// Constructor.
		GDScriptParser::DataType return_type = parser->current_class->self_type;
		return_type.is_meta_type = false;
		p_function->return_type_constraint = return_type;
		if (p_function->return_type) {
			GDScriptParser::DataType declared_return = resolve_datatype(p_function->return_type);
			if (declared_return.kind != GDScriptParser::DataType::BUILTIN || declared_return.builtin_type != Variant::NIL) {
				push_error("Constructor cannot have an explicit return type.", p_function->return_type);
			}
		}
	} else if (!p_is_lambda && function_name == GDScriptLanguage::get_singleton()->strings._static_init) {
		// Static constructor.

		GDScriptParser::DataType return_type;
		return_type.kind = GDScriptParser::DataType::BUILTIN;
		return_type.builtin_type = Variant::NIL;
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;

		p_function->return_type_constraint = return_type;

		if (p_function->return_type) {
			GDScriptParser::DataType declared_return = resolve_datatype(p_function->return_type);
			if (declared_return.kind != GDScriptParser::DataType::BUILTIN || declared_return.builtin_type != Variant::NIL) {
				push_error("Static constructor cannot have an explicit return type.", p_function->return_type);
			}
		}
	} else {
		GDScriptParser::DataType parent_return_type;
		List<GDScriptParser::DataType> parent_args;
		int parent_default_argc = 0;
		BitField<MethodFlags> parent_flags = {};
		StringName parent_native_type;
		bool is_override = !p_is_lambda && get_function_signature(p_function, false, type_from_metatype(parser->current_class->base_type), function_name, parent_return_type, parent_args, parent_default_argc, parent_flags, &parent_native_type);

		// Determine the return type.
		if (p_function->return_type != nullptr) {
			p_function->return_type_constraint = type_from_metatype(resolve_datatype(p_function->return_type));
		} else if (is_override) {
			// GH-118877. We decided to make an exception to maintain compatibility until 5.x, since the problem can only be detected at runtime.
#ifdef DISABLE_DEPRECATED
			p_function->return_type_constraint = parent_return_type;
#else
			if (function_name == GDScriptLanguage::get_singleton()->strings._get_property_list && parent_flags.has_flag(METHOD_FLAG_VIRTUAL)) {
				GDScriptParser::DataType array_type;
				array_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
				array_type.kind = GDScriptParser::DataType::BUILTIN;
				array_type.builtin_type = Variant::ARRAY;

				p_function->return_type_constraint = array_type;
			} else {
				p_function->return_type_constraint = parent_return_type;
			}
#endif // DISABLE_DEPRECATED
		} else {
			GDScriptParser::DataType return_type;
			// TODO: Use `ANNOTATED_INFERRED`.
			return_type.type_source = GDScriptParser::DataType::INFERRED;
			return_type.kind = GDScriptParser::DataType::VARIANT;
			p_function->return_type_constraint = return_type;
		}

		// Check if the function signature matches the parent. If not it's an error since it breaks polymorphism. This does not apply to constructors, which were handled before.
		if (is_override) {
			GDScriptParser::DataType override_base_type = parser->current_class->base_type;
			override_base_type.is_meta_type = false;

			HashMap<StringName, GDScriptParser::DataType> parent_bindings(override_base_type.generic_type_bindings);

			//walk up until we hit the ancestor that actually owns this method, bindings in tow
			for (GDScriptParser::ClassNode* walk = override_base_type.class_type; walk != nullptr && !walk->has_member(function_name); walk = walk->base_type.class_type) {
				HashMap<StringName, GDScriptParser::DataType> next_bindings;

				for (const KeyValue<StringName, GDScriptParser::DataType>& E : walk->base_type.generic_type_bindings) {
					next_bindings[E.key] = parent_bindings.is_empty() ? E.value : resolve_generic_type(E.value, parent_bindings);
				}

				parent_bindings = next_bindings;
			}

			//de-genericize the parent signature so the covariance checks below compare real types, not T-shaped vibes
			if (!parent_bindings.is_empty()) {
				parent_return_type = resolve_generic_type(parent_return_type, parent_bindings);
				for (GDScriptParser::DataType& parent_par : parent_args) {
					parent_par = resolve_generic_type(parent_par, parent_bindings);
				}
			}

			bool valid = p_function->is_static == parent_flags.has_flag(METHOD_FLAG_STATIC);

			// Check return type covariance.
			if (p_function->return_type != nullptr) {
				const GDScriptParser::DataType &return_type = p_function->return_type_constraint;
				if (return_type.is_variant()) {
					// `is_type_compatible()` returns `true` if one of the types is `Variant`.
					// Don't allow an explicitly specified `Variant` if the parent return type is narrower.
					valid = valid && parent_return_type.is_variant();
				} else if (return_type.kind == GDScriptParser::DataType::BUILTIN && return_type.builtin_type == Variant::NIL) {
					// `is_type_compatible()` returns `true` if target is an `Object` and source is `null`.
					// Don't allow `void` if the parent return type is a hard non-`void` type.
					if (parent_return_type.is_hard_type() && !(parent_return_type.kind == GDScriptParser::DataType::BUILTIN && parent_return_type.builtin_type == Variant::NIL)) {
						valid = false;
					}
				} else {
					valid = valid && is_type_compatible(parent_return_type, return_type);
				}
			}

			const int parent_min_argc = parent_args.size() - parent_default_argc;
			const int parent_max_argc = (parent_flags & METHOD_FLAG_VARARG) ? INT_MAX : parent_args.size();
			const int current_min_argc = p_function->parameters.size() - default_value_count;
			const int current_max_argc = p_function->is_vararg() ? INT_MAX : p_function->parameters.size();

			// `[current_min_argc..current_max_argc]` must include `[parent_min_argc..parent_max_argc]`.
			valid = valid && current_min_argc <= parent_min_argc && parent_max_argc <= current_max_argc;

			if (valid) {
				uint32_t i = 0;
				for (const GDScriptParser::DataType &parent_par_type : parent_args) {
					if (i >= p_function->parameters.size()) {
						break;
					}
					const GDScriptParser::DataType &current_par_type = p_function->parameters[i]->type_constraint;
					i++;
					// Check parameter type contravariance.
					if (parent_par_type.is_variant() && parent_par_type.is_hard_type()) {
						// `is_type_compatible()` returns `true` if one of the types is `Variant`.
						// Don't allow narrowing a hard `Variant`.
						valid = valid && current_par_type.is_variant();
					} else {
						valid = valid && is_type_compatible(current_par_type, parent_par_type);
					}
				}
			}

			if (!valid) {
				// Compute parent signature as a string to show in the error message.
				String parent_signature = String(function_name) + "(";
				int j = 0;
				for (const GDScriptParser::DataType &par_type : parent_args) {
					if (j > 0) {
						parent_signature += ", ";
					}
					String parameter = par_type.to_string();
					if (parameter == "null") {
						parameter = "Variant";
					}
					parent_signature += parameter;
					if (j >= parent_args.size() - parent_default_argc) {
						parent_signature += " = <default>";
					}

					j++;
				}
				if (parent_flags & METHOD_FLAG_VARARG) {
					if (!parent_args.is_empty()) {
						parent_signature += ", ";
					}
					parent_signature += "...";
				}
				parent_signature += ") -> ";

				const String return_type = parent_return_type.to_string_strict();
				if (return_type == "null") {
					parent_signature += "void";
				} else {
					parent_signature += return_type;
				}

				push_error(vformat(R"(The function signature doesn't match the parent. Parent signature is "%s".)", parent_signature), p_function);
			}
#ifdef DEBUG_ENABLED
			// TODO: Make this a hard error in Godot 5.x.
			if (parent_native_type != StringName()) {
				parser->push_warning(p_function, GDScriptWarning::NATIVE_METHOD_OVERRIDE, function_name, parent_native_type);
			}
#endif // DEBUG_ENABLED
		}
	}

#ifdef DEBUG_ENABLED
	String function_visible_name = function_name;
	if (function_name == StringName()) {
		function_visible_name = p_is_lambda ? "<anonymous lambda>" : "<unknown function>";
	}
	if (p_function->return_type == nullptr && !p_function->is_closure) {
		parser->push_warning(p_function->start_line, p_function->start_column, p_function->header_end_line, p_function->header_end_column, GDScriptWarning::UNTYPED_DECLARATION, "Function", function_visible_name);
	}
#endif // DEBUG_ENABLED

	///static funcs should not be able to access class level generic params
	if (p_function->is_static && parser->current_class != nullptr && parser->current_class->has_generic_parameters()) {
		GDScriptParser::DataType return_type = p_function->return_type_constraint;
		if (type_contains_class_generic(return_type, parser->current_class)) {
			push_error(vformat(R"([Reginleif] Static function "%s" cannot use class-level generic parameter in its return type. Use a function-level generic instead.)", function_name), p_function);
		}

		for (int i = 0; i < p_function->parameters.size(); i++) {
			GDScriptParser::DataType param_type = p_function->parameters[i]->type_constraint;
			if (type_contains_class_generic(param_type, parser->current_class)) {
				push_error(vformat(R"([Reginleif] Static function "%s" cannot use class-level generic parameter in parameter "%s". Use a function-level generic instead.)", function_name, p_function->parameters[i]->identifier->name), p_function->parameters[i]);
			}
		}
	}

	method_info.default_arguments.append_array(p_function->default_arg_values);
	method_info.return_val = p_function->return_type_constraint.to_property_info("");
	p_function->info = method_info;

	if (p_function->return_type_constraint.is_resolving()) {
		p_function->return_type_constraint = prev_datatype;
	}

	parser->current_function = previous_function;
	static_context = previous_static_context;
}

void GDScriptAnalyzer::resolve_function_body(GDScriptParser::FunctionNode *p_function, bool p_is_lambda) {
	if (p_function->resolved_body) {
		return;
	}
	p_function->resolved_body = true;

	if (p_function->body->statements.is_empty()) {
		///
		// Non-abstract functions must have a body.
		if (p_function->source_lambda != nullptr && !p_function->has_explicit_body) {
			push_error(R"([Reginleif] A lambda function must have a ":" or "{" followed by a body.)", p_function);
		} else if (p_function->source_lambda == nullptr && !p_function->is_abstract && !p_function->has_explicit_body) {
			push_error(R"([Reginleif] A function must either have a ":" or "{" followed by a body, or be marked as "@abstract".)", p_function);
		} else {
			/// still need to check the return type even if the brace body is empty lol
			const bool is_constructor_like = !p_is_lambda && p_function->identifier && p_function->identifier->name == GDScriptLanguage::get_singleton()->strings._init;
			
			GDScriptParser::DataType return_type = p_function->return_type_constraint;
			
			if (!p_function->is_abstract && !is_constructor_like && return_type.is_hard_type() && !(return_type.kind == GDScriptParser::DataType::BUILTIN && return_type.builtin_type == Variant::NIL)) {
				push_error(R"(Not all code paths return a value.)", p_function);
			}
		}
		return;
	} else {
		// Abstract functions must not have a body.
		if (p_function->is_abstract) {
			push_error(R"(An abstract function cannot have a body.)", p_function->body);
			return;
		}
	}

	GDScriptParser::FunctionNode *previous_function = parser->current_function;
	parser->current_function = p_function;

	bool previous_static_context = static_context;
	static_context = p_function->is_static;

	resolve_suite(p_function->body);
#ifdef DEBUG_ENABLED
	const StringName function_name = p_function->identifier != nullptr ? p_function->identifier->name : StringName();
	String function_visible_name = function_name;
	if (function_name == StringName()) {
		function_visible_name = p_is_lambda ? "<anonymous lambda>" : "<unknown function>";
	}

	for (const GDScriptParser::ParameterNode *const param : p_function->parameters) {
		if (param->usages == 0 && !String(param->identifier->name).begins_with("_")) {
			parser->push_warning(param->identifier, GDScriptWarning::UNUSED_PARAMETER, function_visible_name, param->identifier->name);
		}
	}

	if (p_function->is_vararg() && p_function->rest_parameter->usages == 0 && !String(p_function->rest_parameter->identifier->name).begins_with("_")) {
		parser->push_warning(p_function->rest_parameter->identifier, GDScriptWarning::UNUSED_PARAMETER, function_visible_name, p_function->rest_parameter->identifier->name);
	}

#endif //DEBUG_ENABLED

	if (p_function->return_type_constraint.is_hard_type() && (p_function->return_type_constraint.kind != GDScriptParser::DataType::BUILTIN || p_function->return_type_constraint.builtin_type != Variant::NIL)) {
		if (!p_function->body->has_return && (p_is_lambda || p_function->identifier->name != GDScriptLanguage::get_singleton()->strings._init)) {
			push_error(R"(Not all code paths return a value.)", p_function->return_type ? static_cast<GDScriptParser::Node *>(p_function->return_type) : static_cast<GDScriptParser::Node *>(p_function));
		}
	}

	parser->current_function = previous_function;
	static_context = previous_static_context;
}

void GDScriptAnalyzer::resolve_suite(GDScriptParser::SuiteNode *p_suite, bool p_is_root) {
	for (GDScriptParser::Node *stmt : p_suite->statements) {
		// Apply annotations.
		for (GDScriptParser::AnnotationNode *&E : stmt->annotations) {
			resolve_annotation(E);
			E->apply(parser, stmt, nullptr); // TODO: Provide `p_class`.
		}

		resolve_node(stmt, p_is_root);
		resolve_pending_lambda_bodies();
	}
#ifdef DEBUG_ENABLED
	for (const GDScriptParser::SuiteNode::Local &local : p_suite->locals) {
		int usages = -1;
		GDScriptWarning::Code warning;
		const GDScriptParser::Node *node;

		switch (local.type) {
			case GDScriptParser::SuiteNode::Local::VARIABLE:
				usages = local.variable->usages;
				warning = GDScriptWarning::UNUSED_VARIABLE;
				node = local.variable;
				break;
			case GDScriptParser::SuiteNode::Local::CONSTANT:
				usages = local.constant->usages;
				warning = GDScriptWarning::UNUSED_LOCAL_CONSTANT;
				node = local.constant;
				break;
			default:
				continue;
		}
		if (usages == 0 && !String(local.name).begins_with("_")) {
			parser->push_warning(node, warning, local.name);
		}
	}

#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_assignable(GDScriptParser::AssignableNode *p_assignable, const char *p_kind) {
	GDScriptParser::DataType type;
	type.kind = GDScriptParser::DataType::VARIANT;

	bool is_constant = p_assignable->type == GDScriptParser::Node::CONSTANT;

#ifdef DEBUG_ENABLED
	if (p_assignable->identifier != nullptr && p_assignable->identifier->suite != nullptr && p_assignable->identifier->suite->parent_block != nullptr) {
		if (p_assignable->identifier->suite->parent_block->has_local(p_assignable->identifier->name)) {
			const GDScriptParser::SuiteNode::Local &local = p_assignable->identifier->suite->parent_block->get_local(p_assignable->identifier->name);
			parser->push_warning(p_assignable->identifier, GDScriptWarning::CONFUSABLE_LOCAL_DECLARATION, local.get_name(), p_assignable->identifier->name);
		}
	}
#endif // DEBUG_ENABLED

	GDScriptParser::DataType specified_type;
	bool has_specified_type = p_assignable->datatype_specifier != nullptr;
	if (has_specified_type) {
		specified_type = type_from_metatype(resolve_datatype(p_assignable->datatype_specifier));
		type = specified_type;

		///dont allow static functions trying to smuggle class level generics into local vars
		if (static_context && parser->current_class != nullptr && parser->current_class->has_generic_parameters()) {
			if (type_contains_class_generic(specified_type, parser->current_class)) {
				push_error(vformat(R"([Reginleif] Static context cannot use class-level generic parameter in declaration of "%s". Use a function-level generic instead.)", p_assignable->identifier->name), p_assignable->datatype_specifier);
			}
		}
	}

	if (p_assignable->initializer != nullptr) {
		reduce_with_expected(p_assignable->initializer, has_specified_type ? specified_type : GDScriptParser::DataType());

		if (has_specified_type && specified_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
			GDScriptParser::IdentifierNode* decl = find_generic_param_decl(specified_type.generic_param);
			if (decl != nullptr) {
				check_generic_assignable(decl, specified_type.generic_param, p_assignable->initializer, p_kind);
			}
		}

		update_collection_literal_element_type(p_assignable->initializer, specified_type);

		if (is_constant && !p_assignable->initializer->is_constant) {
			bool is_initializer_value_reduced = false;
			Variant initializer_value = make_expression_reduced_value(p_assignable->initializer, is_initializer_value_reduced);
			if (is_initializer_value_reduced) {
				p_assignable->initializer->is_constant = true;
				p_assignable->initializer->reduced_value = initializer_value;
			} else {
				push_error(vformat(R"(Assigned value for %s "%s" isn't a constant expression.)", p_kind, p_assignable->identifier->name), p_assignable->initializer);
			}
		}

		if (has_specified_type && p_assignable->initializer->is_constant) {
			update_const_expression_builtin_type(p_assignable->initializer, specified_type, "assign");
		}
		GDScriptParser::DataType initializer_type = p_assignable->initializer->type_constraint;

		if (p_assignable->infer_datatype) {
			if (has_unbound_generic_parameter(initializer_type) && initializer_type.kind != GDScriptParser::DataType::GENERIC_TYPE) {
				push_error(vformat(R"([Reginleif] Cannot infer the type of "%s" %s because the value contains unresolved generic parameter(s).)", p_assignable->identifier->name, p_kind), p_assignable->initializer);
			} else if (!initializer_type.is_set() || initializer_type.has_no_type() || !initializer_type.is_hard_type()) {
				push_error(vformat(R"(Cannot infer the type of "%s" %s because the value doesn't have a set type.)", p_assignable->identifier->name, p_kind), p_assignable->initializer);
			} else if (initializer_type.kind == GDScriptParser::DataType::BUILTIN && initializer_type.builtin_type == Variant::NIL && !is_constant) {
				push_error(vformat(R"(Cannot infer the type of "%s" %s because the value is "null".)", p_assignable->identifier->name, p_kind), p_assignable->initializer);
			}
#ifdef DEBUG_ENABLED
			if (initializer_type.is_hard_type() && initializer_type.is_variant()) {
				parser->push_warning(p_assignable, GDScriptWarning::INFERENCE_ON_VARIANT, p_kind);
			}
#endif // DEBUG_ENABLED
		} else {
			if (!initializer_type.is_set()) {
				push_error(vformat(R"(Could not resolve type for %s "%s".)", p_kind, p_assignable->identifier->name), p_assignable->initializer);
			}
		}

		if (has_specified_type && specified_type.kind == GDScriptParser::DataType::CLASS && !specified_type.generic_type_bindings.is_empty() && p_assignable->initializer != nullptr && p_assignable->initializer->type == GDScriptParser::Node::CALL) {
			GDScriptParser::CallNode* init_call = static_cast<GDScriptParser::CallNode*>(p_assignable->initializer);
			if (init_call->generic_new_class != nullptr && init_call->generic_new_class == specified_type.class_type) {
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : specified_type.generic_type_bindings) {
					if (!init_call->resolved_generic_bindings.has(E.key)) {
						init_call->resolved_generic_bindings[E.key] = E.value;
					}
				}
			}
		}

		if (!has_specified_type) {
			type = initializer_type;

			if (!type.is_set() || (type.is_hard_type() && type.kind == GDScriptParser::DataType::BUILTIN && type.builtin_type == Variant::NIL && !is_constant)) {
				type.kind = GDScriptParser::DataType::VARIANT;
			}

			if (p_assignable->infer_datatype || is_constant) {
				type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
			} else {
				type.type_source = GDScriptParser::DataType::INFERRED;
			}
		} else if (!specified_type.is_variant()) {
			if (initializer_type.is_variant() || !initializer_type.is_hard_type()) {
				mark_node_unsafe(p_assignable->initializer);
				p_assignable->use_conversion_assign = true;
				if (!initializer_type.is_variant() && !is_type_compatible(specified_type, initializer_type, true, p_assignable->initializer)) {
					downgrade_node_type_source(p_assignable->initializer);
				}
			} else if (!is_type_compatible(specified_type, initializer_type, true, p_assignable->initializer)) {
				if (!is_constant && specified_type.kind != GDScriptParser::DataType::GENERIC_TYPE && initializer_type.kind != GDScriptParser::DataType::GENERIC_TYPE && is_type_compatible(initializer_type, specified_type)) {

					///if the specified type is a generic class (or subclass of one) with fixed bindings,
					///and the initializer is the same base class but with different bindings, error out the ass!!
					///no silent unsafe coercion allowed, generics are invariant!

					bool generic_mismatch = false;
					if (specified_type.kind == GDScriptParser::DataType::CLASS && initializer_type.kind == GDScriptParser::DataType::CLASS) {

						HashMap<StringName, GDScriptParser::DataType> spec_bindings;
						if (view_as_ancestor(specified_type, initializer_type.class_type, spec_bindings)) {
							for (const KeyValue<StringName, GDScriptParser::DataType>& E : initializer_type.generic_type_bindings) {
								const GDScriptParser::DataType* spec_bound = spec_bindings.getptr(E.key);
								if (spec_bound != nullptr && !spec_bound->is_variant() &&
										!check_type_compatibility(*spec_bound, E.value, false, p_assignable->initializer, parser->current_class, parser->current_function)) {
									generic_mismatch = true;
									break;
								}
							}
						}
					}

					if (generic_mismatch) {
						push_error(vformat(R"(Cannot assign a value of type %s to %s "%s" with specified type %s.)", initializer_type.to_string(), p_kind, p_assignable->identifier->name, specified_type.to_string()), p_assignable->initializer);
					} else {

						///check if the intiialiser is an ancestor, and if so, that breaks variance! reject!!
						bool is_strict_ancestor = false;
						if (specified_type.kind == GDScriptParser::DataType::CLASS && initializer_type.kind == GDScriptParser::DataType::CLASS) {
							const GDScriptParser::ClassNode* walk = specified_type.class_type;
							if (walk != nullptr) {
								walk = walk->base_type.class_type; ///start at parent, not self
							}
							while (walk != nullptr) {
								if (walk == initializer_type.class_type) {
									is_strict_ancestor = true;
									break;
								}
								walk = walk->base_type.class_type;
							}
						}

						if (is_strict_ancestor) {
							const String spec_name = specified_type.to_string();
							const String class_part = spec_name.get_slice("[", 0);
							const String args_part = spec_name.substr(class_part.length());
							const String constructor_hint = class_part + ".new" + (args_part.is_empty() ? String() : "::" + args_part) + "()";
							push_error(vformat(R"([Reginleif] Cannot assign a value of type '%s' to '%s'. Note: '%s' is a base class of '%s', not a subtype. Did you mean to use '%s' instead?)", initializer_type.to_string(), p_assignable->identifier->name, initializer_type.to_string(), spec_name, constructor_hint), p_assignable->initializer);
						} else {
							mark_node_unsafe(p_assignable->initializer);
							p_assignable->use_conversion_assign = true;
						}
						
					}
				} else {
					push_error(vformat(R"(Cannot assign a value of type %s to %s "%s" with specified type %s.)", initializer_type.to_string(), p_kind, p_assignable->identifier->name, specified_type.to_string()), p_assignable->initializer);
				}
			} else if ((specified_type.has_container_element_type(0) && !initializer_type.has_container_element_type(0)) || (specified_type.has_container_element_type(1) && !initializer_type.has_container_element_type(1))) {
				mark_node_unsafe(p_assignable->initializer);
#ifdef DEBUG_ENABLED
			} else {
				check_conversion_warnings(p_assignable->initializer, initializer_type, specified_type);
#endif // DEBUG_ENABLED
			}
		}
	}

#ifdef DEBUG_ENABLED
	const bool is_parameter = p_assignable->type == GDScriptParser::Node::PARAMETER;
	if (!has_specified_type && is_parameter && static_cast<GDScriptParser::ParameterNode*>(p_assignable)->is_closure_param) {
	} else if (!has_specified_type) {
		const String declaration_type = is_constant ? "Constant" : (is_parameter ? "Parameter" : "Variable");
		if (p_assignable->infer_datatype || is_constant) {
			// Do not produce the `INFERRED_DECLARATION` warning on type import because there is no way to specify the true type.
			// And removing the metatype makes it impossible to use the constant as a type hint (especially for enums).
			const bool is_type_import = is_constant && p_assignable->initializer != nullptr && p_assignable->initializer->type_constraint.is_meta_type;
			if (!is_type_import) {
				parser->push_warning(p_assignable, GDScriptWarning::INFERRED_DECLARATION, declaration_type, p_assignable->identifier->name);
			}
		} else {
			parser->push_warning(p_assignable, GDScriptWarning::UNTYPED_DECLARATION, declaration_type, p_assignable->identifier->name);
		}
	} else if (!is_parameter && specified_type.kind == GDScriptParser::DataType::ENUM && p_assignable->initializer == nullptr) {
		// Warn about enum variables without default value. Unless the enum defines the "0" value, then it's fine.
		bool has_zero_value = false;
		for (const KeyValue<StringName, int64_t> &kv : specified_type.enum_values) {
			if (kv.value == 0) {
				has_zero_value = true;
				break;
			}
		}
		if (!has_zero_value) {
			parser->push_warning(p_assignable, GDScriptWarning::ENUM_VARIABLE_WITHOUT_DEFAULT, p_assignable->identifier->name);
		}
	}
#endif // DEBUG_ENABLED

	type.is_constant = is_constant;
	type.is_read_only = false;
	p_assignable->type_constraint = type;
}

void GDScriptAnalyzer::resolve_variable(GDScriptParser::VariableNode *p_variable, bool p_is_local) {
	static constexpr const char *kind = "variable";
	resolve_assignable(p_variable, kind);

	if (!p_is_local && p_variable->sibling_dep != GDScriptParser::VariableNode::SIBLING_NONE) {
		const String ann = p_variable->sibling_dep == GDScriptParser::VariableNode::SIBLING_REQUIRED ? "@requires" : "@if_present";
		const GDScriptParser::DataType& dep_type = p_variable->type_constraint;
		if (parser->current_class == nullptr || !is_component_class(parser->current_class)) {
			push_error(vformat(R"([Reginleif] "%s" can only be used in classes that extend "Component".)", ann), p_variable);
		} else if (p_variable->exported || p_variable->onready) {
			push_error(vformat(R"([Reginleif] "%s" variables are filled by the Composer, so they can't also be exported or "@onready".)", ann), p_variable);
		} else if (p_variable->datatype_specifier == nullptr) {
			push_error(vformat(R"([Reginleif] "%s" needs an explicit Component type.)", ann, ann), p_variable);
		} else if (dep_type.kind == GDScriptParser::DataType::NATIVE) {
			if (dep_type.native_type == SNAME("Component") || !ClassDB::is_parent_class(dep_type.native_type, SNAME("Component"))) {
				push_error(vformat(R"([Reginleif] "%s" needs a specific Component class, but "%s" is not one.)", ann, dep_type.to_string()), p_variable);
			}
		} else if (dep_type.kind == GDScriptParser::DataType::CLASS && dep_type.class_type != nullptr) {
			if (!is_component_class(dep_type.class_type)) {
				push_error(vformat(R"([Reginleif] "%s" needs a Component class, but "%s" does not extend Component.)", ann, dep_type.to_string()), p_variable);
			} else if (dep_type.class_type->get_global_name() == StringName()) {
				push_error(vformat(R"([Reginleif] "%s" needs a Component class with a "class_name", so the Composer can find it.)", ann), p_variable);
			}
		} else {
			push_error(vformat(R"([Reginleif] "%s" needs a specific Component class, not "%s".)", ann, dep_type.to_string()), p_variable);
		}
	}

#ifdef DEBUG_ENABLED
	is_shadowing(p_variable->identifier, kind, p_is_local);
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_constant(GDScriptParser::ConstantNode *p_constant, bool p_is_local) {
	static constexpr const char *kind = "constant";
	resolve_assignable(p_constant, kind);

#ifdef DEBUG_ENABLED
	is_shadowing(p_constant->identifier, kind, p_is_local);
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_parameter(GDScriptParser::ParameterNode *p_parameter) {
	static constexpr const char *kind = "parameter";
	resolve_assignable(p_parameter, kind);
}


GDScriptParser::IdentifierNode* GDScriptAnalyzer::find_generic_param_decl(const StringName& p_generic_param) {
	
	if (parser->current_function != nullptr) { ///scan function level generics
		for (GDScriptParser::IdentifierNode* gp : parser->current_function->generic_parameters) {
			if (gp != nullptr && gp->name == p_generic_param) {
				return gp; 
			}
		}
	}
	if (parser->current_class != nullptr) {  ///scan class level generics
		for (GDScriptParser::IdentifierNode* gp : parser->current_class->generic_parameters) {
			if (gp != nullptr && gp->name == p_generic_param) {
				return gp;
			}
		}
	}
	return nullptr;
}

///[Monarch] checks that a default value is actually legal for a generic parameter.
///resolve_assignable can't do this itself because check_type_compatibility
///correctly lets concrete->open-generic through (it's fine at call sites),
///but defaults are provably wrong if they don't satisfy the upper bound

void GDScriptAnalyzer::check_generic_assignable(GDScriptParser::IdentifierNode* p_generic_decl, const StringName& p_generic_param, GDScriptParser::ExpressionNode* p_initializer, const char* p_kind) {

	const GDScriptParser::DataType& default_type = p_initializer->type_constraint;

	if (!default_type.is_set() || default_type.has_no_type()) {
		return;
	}

	const bool default_is_null = default_type.kind == GDScriptParser::DataType::BUILTIN && default_type.builtin_type == Variant::NIL;
	const bool default_is_generic = default_type.kind == GDScriptParser::DataType::GENERIC_TYPE;
	const bool default_is_concrete = default_type.is_hard_type() && !default_type.is_variant();

	if (default_is_generic) {
		if (String(p_kind) == "variable") {
			/// generic declarations can be represented as variable-like assignables during analysis!!!
			/// their generic upper-bound syntax (like `T: U`) must not be treated as a runtime default value!!!
			return;
		}

		push_error(vformat(
				R"([Reginleif] Default value for %s "%s" cannot be another generic parameter, as generic parameters have no value at definition time. Note: Use a proper value for expressions.)",
				p_kind, p_generic_param),
				p_initializer);
		return;
	}

	if (!default_is_null && !default_is_concrete) {
		mark_node_unsafe(p_initializer);
		return;
	}

	if (p_generic_decl->generic_upper_bound == nullptr) {
		if (default_is_null) {
			push_error(vformat(
					R"([Reginleif] Default "null" for unconstrained generic %s "%s" is not allowed, because you cannot guarantee %s is nullable. Note: If %s should always be an object-type (and thus nullable), add an upper bound: [%s: Object])",
					p_kind, p_generic_param, p_generic_param, p_generic_param, p_generic_param),
					p_initializer);
		} else if (default_is_concrete) {
			push_error(vformat(
					R"([Reginleif] Default value of type "%s" for unconstrained generic %s "%s" cannot be verified to necessarily be of that type. Note: Consider adding an upper bound on %s as such: [%s: %s])",
					default_type.to_string(), p_kind, p_generic_param, p_generic_param, p_generic_param, default_type.to_string()),
					p_initializer);
		} else {
			push_error(vformat(
					R"([Reginleif] Default expression for unconstrained generic %s "%s" has no determinable type and cannot be verified. Note: consider giving that expression a type.)",
					p_kind, p_generic_param),
					p_initializer);
		}
		return;
	}

	GDScriptParser::DataType upper_bound = type_from_metatype(resolve_datatype(p_generic_decl->generic_upper_bound));
	if (upper_bound.is_variant() && upper_bound.trait_bound_names.is_empty()) {
		return;
	}

	if (upper_bound.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		StringName terminal_param;
		GDScriptParser::DataType resolved_bound = upper_bound;
		if (!resolve_generic_bound_chain(upper_bound.generic_param, resolved_bound, terminal_param)) {
			if (default_is_null) {
				push_error(vformat(
						R"([Reginleif] Default "null" for %s "%s" is not allowed. Bound chain for "%s" ends at unconstrained "%s", so nullability cannot be guaranteed. Note: If null is intended, add an object-type upper bound as such: [%s: Object].)",
						p_kind, p_generic_param, p_generic_param, terminal_param, terminal_param),
						p_initializer);
			} else if (!default_is_concrete) {
				push_error(vformat(
						R"([Reginleif] Default value for %s "%s" has no determinable type and cannot be verified. Upper bound chain for "%s" ends at unconstrained "%s". Note: Consider giving the default expression an explicit type, or add an upper bound with its correct type.)",
						p_kind, p_generic_param, p_generic_param, terminal_param),
						p_initializer);
			} else {
				push_error(vformat(
						R"([Reginleif] Default value of type "%s" for %s "%s" cannot be verified. Upper bound chain for "%s" ends at unconstrained "%s". Note: Consider adding a concrete upper bound as such: [%s: %s].)",
						default_type.to_string(), p_kind, p_generic_param, p_generic_param, terminal_param, terminal_param, default_type.to_string()),
						p_initializer);
			}
			return;
		}
		upper_bound = resolved_bound;
	}

	if (default_is_null) {
		const bool upper_is_object = upper_bound.kind == GDScriptParser::DataType::NATIVE ||
				upper_bound.kind == GDScriptParser::DataType::CLASS ||
				upper_bound.kind == GDScriptParser::DataType::SCRIPT ||
				(upper_bound.kind == GDScriptParser::DataType::BUILTIN && upper_bound.builtin_type == Variant::OBJECT);
		if (!upper_is_object) {
			push_error(vformat(
					R"([Reginleif] Default "null" for %s "%s" is invalid, as %s is not a nullable type. Note: Consider removing the null default.)",
					p_kind, p_generic_param, upper_bound.to_string()),
					p_initializer);
		}
		return;
	}

	if (!default_is_concrete) {
		push_error(vformat(
				R"([Reginleif] Default value for %s "%s" has no determinable type and cannot be verified against upper bound "%s". Note: consider giving the default expression an explicit type.)",
				p_kind, p_generic_param, upper_bound.to_string()),
				p_initializer);
		return;
	}

	if (!is_type_compatible(upper_bound, default_type, true, p_initializer)) {
		push_error(vformat(
				R"([Reginleif] Default value of type "%s" for %s "%s" is not compatible with generic upper bound "%s". Note: consider changing the upper bound of %s to its type as such: [%s: %s])",
				default_type.to_string(), p_kind, p_generic_param, upper_bound.to_string(), p_generic_param, p_generic_param, default_type.to_string()),
				p_initializer);
	}
}

///[Monarch] chases a generic upper bound chain until it hits a concrete type or runs out.
///returns false if the chain ends unconstrained (meaning we know nothing about the type).
bool GDScriptAnalyzer::resolve_generic_bound_chain(const StringName& p_generic_param, GDScriptParser::DataType& r_resolved_bound, StringName& r_terminal_param) {

    GDScriptParser::IdentifierNode* decl = nullptr;
    if (parser->current_function != nullptr) {
        for (GDScriptParser::IdentifierNode* gp : parser->current_function->generic_parameters) {
            if (gp != nullptr && gp->name == p_generic_param) {
                decl = gp;
                break;
            }
        }
    }
    if (decl == nullptr && parser->current_class != nullptr) {
        for (GDScriptParser::IdentifierNode* gp : parser->current_class->generic_parameters) {
            if (gp != nullptr && gp->name == p_generic_param) {
                decl = gp;
                break;
            }
        }
    }

    if (decl == nullptr || decl->generic_upper_bound == nullptr) {
		r_terminal_param = p_generic_param;
        return false; ///unconstrained, chain ends here... yay?
    }

    r_resolved_bound = type_from_metatype(resolve_datatype(decl->generic_upper_bound));

    if (r_resolved_bound.kind == GDScriptParser::DataType::GENERIC_TYPE) {
        return resolve_generic_bound_chain(r_resolved_bound.generic_param, r_resolved_bound, r_terminal_param);
    }

    return true; ///chased something concrete and constrained! yay!
}

///returns true iff every control flow path through this ends in a return
static bool suite_always_exits(const GDScriptParser::SuiteNode* p_suite) {
	if (p_suite == nullptr || p_suite->statements.is_empty()) {
		return false;
	}
	const GDScriptParser::Node* last = p_suite->statements[p_suite->statements.size() - 1];
	if (last->type == GDScriptParser::Node::RETURN || last->type == GDScriptParser::Node::BREAK || last->type == GDScriptParser::Node::CONTINUE) {
		return true;
	}
	if (last->type == GDScriptParser::Node::IF) {
		const GDScriptParser::IfNode* if_node = static_cast<const GDScriptParser::IfNode*>(last); ///just let me auto...
		if (if_node->false_block == nullptr) {
			return false;
		}
		return suite_always_exits(if_node->true_block) && suite_always_exits(if_node->false_block);
	}
	return false;
}

void GDScriptAnalyzer::collect_type_narrowing(GDScriptParser::ExpressionNode* p_expr, bool p_positive, NarrowingScope& r_narrowed) {
	if (p_expr == nullptr) {
		return;
	}

	switch (p_expr->type) {
		case GDScriptParser::Node::TYPE_TEST: {

			GDScriptParser::TypeTestNode *type_test = static_cast<GDScriptParser::TypeTestNode*>(p_expr);

			if (type_test->operand == nullptr || type_test->operand->type != GDScriptParser::Node::IDENTIFIER || !type_test->test_datatype.is_set()) {
				break;
			}

			///my fucking blood boils each time i have to do this. 
			///why can't there be a nuanced auto ban instead of 'nope, no auto!!'
			///come on man...
			GDScriptParser::IdentifierNode* id = static_cast<GDScriptParser::IdentifierNode*>(type_test->operand);

			if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source != nullptr) {
				if (p_positive) {
					r_narrowed.variables.insert(id->variable_source, type_test->test_datatype);
				}
			} else if (id->source == GDScriptParser::IdentifierNode::LOCAL_ITERATOR && id->bind_source != nullptr) {
				if (p_positive) {
					r_narrowed.iterators.insert(id->bind_source, type_test->test_datatype);
				}
			} else if (id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER && id->parameter_source != nullptr) {
				if (p_positive) {
					r_narrowed.parameters.insert(id->parameter_source, type_test->test_datatype);
				}
			}

			///local variables, for iterators, and function parameters are narrowed
			///member/static narrowing is still unsafe here
			///negative narrowing (`x is not Foo`) just literally can't produce a concrete narrower
			///type in general (the complement of a type isn't expressible as a DataType lmao, fuck CFG semantics)
			///so no entryfor p_positive == false beyond what NOT/AND compose right below
			break;
		}

		case GDScriptParser::Node::UNARY_OPERATOR: {
			GDScriptParser::UnaryOpNode* unary = static_cast<GDScriptParser::UnaryOpNode*>(p_expr);
			if (unary->operation == GDScriptParser::UnaryOpNode::OP_LOGIC_NOT) {
				collect_type_narrowing(unary->operand, !p_positive, r_narrowed);
			}
			break;
		}
		case GDScriptParser::Node::BINARY_OPERATOR: {
			GDScriptParser::BinaryOpNode* binary = static_cast<GDScriptParser::BinaryOpNode*>(p_expr);
			if (binary->operation == GDScriptParser::BinaryOpNode::OP_LOGIC_AND && p_positive) {
				///`if x is Shit and ...`: narrowing from Shit holds while evaluating '...' and then both hold true
				collect_type_narrowing(binary->left_operand, true, r_narrowed);
				collect_type_narrowing(binary->right_operand, true, r_narrowed);
			}
			///`Shit or Ass`, and the nonpositive case for `and`, don't yield a sound single
			///narrowed type, so i genuinely can't be fucked to handle that case
			break;
		}
		default:
			break;
	}
}

void GDScriptAnalyzer::resolve_if(GDScriptParser::IfNode *p_if) {
	reduce_expression(p_if->condition);

	{
		NarrowingScope true_narrowed(narrowed_types);
		collect_type_narrowing(p_if->condition, true, true_narrowed);
		NarrowingScope saved(narrowed_types);

		///hmm, i wonder why i sneezed while writing this?
		Finally restore_narrowing([&]() { narrowed_types = saved; }); 

		narrowed_types = true_narrowed;
		resolve_suite(p_if->true_block);
	}

	if (p_if->false_block != nullptr) {
		NarrowingScope false_narrowed(narrowed_types);
		collect_type_narrowing(p_if->condition, false, false_narrowed);
		NarrowingScope saved(narrowed_types);
		Finally restore_narrowing([&]() { narrowed_types = saved; }); 
		narrowed_types = false_narrowed;
		resolve_suite(p_if->false_block);
	}

	///early return propagation case
	///`if shit is not Ass: return` should narrow shit to Ass here
	if (p_if->false_block == nullptr && suite_always_exits(p_if->true_block)) {
		collect_type_narrowing(p_if->condition, false, narrowed_types);
	}
}

void GDScriptAnalyzer::resolve_for(GDScriptParser::ForNode *p_for) {
	GDScriptParser::DataType variable_type;
	GDScriptParser::DataType list_type;

	if (p_for->list) {
		reduce_expression(p_for->list);

		bool is_range = false;
		if (p_for->list->type == GDScriptParser::Node::CALL) {
			GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(p_for->list);
			if (call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
				if (static_cast<GDScriptParser::IdentifierNode *>(call->callee)->name == "range") {
					if (call->arguments.is_empty()) {
						push_error(R"*(Invalid call for "range()" function. Expected at least 1 argument, none given.)*", call);
					} else if (call->arguments.size() > 3) {
						push_error(vformat(R"*(Invalid call for "range()" function. Expected at most 3 arguments, %d given.)*", call->arguments.size()), call);
					}
					is_range = true;
					variable_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
					variable_type.kind = GDScriptParser::DataType::BUILTIN;
					variable_type.builtin_type = Variant::INT;
				}
			}
		}

		list_type = p_for->list->type_constraint;

		if (!list_type.is_hard_type()) {
			mark_node_unsafe(p_for->list);
		}

		if (is_range) {
			// Already solved.
		} else if (list_type.is_variant()) {
			variable_type.kind = GDScriptParser::DataType::VARIANT;
			mark_node_unsafe(p_for->list);
		} else if (list_type.has_container_element_type(0)) {
			variable_type = list_type.get_container_element_type(0);
			variable_type.type_source = list_type.type_source;
		} else if (list_type.is_typed_container_type()) {
			variable_type = list_type.get_typed_container_type();
			variable_type.type_source = list_type.type_source;
		} else if (list_type.builtin_type == Variant::INT || list_type.builtin_type == Variant::FLOAT || list_type.builtin_type == Variant::STRING) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = list_type.builtin_type;
		} else if (list_type.builtin_type == Variant::VECTOR2I || list_type.builtin_type == Variant::VECTOR3I) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = Variant::INT;
		} else if (list_type.builtin_type == Variant::VECTOR2 || list_type.builtin_type == Variant::VECTOR3) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = Variant::FLOAT;
		} else if (list_type.builtin_type == Variant::OBJECT) {
			GDScriptParser::DataType return_type;
			List<GDScriptParser::DataType> par_types;
			int default_arg_count = 0;
			BitField<MethodFlags> method_flags = {};
			if (get_function_signature(p_for->list, false, list_type, CoreStringName(_iter_get), return_type, par_types, default_arg_count, method_flags)) {
				variable_type = return_type;
				variable_type.type_source = list_type.type_source;
			} else if (!list_type.is_hard_type()) {
				variable_type.kind = GDScriptParser::DataType::VARIANT;
			} else {
				push_error(vformat(R"(Unable to iterate on object of type "%s".)", list_type.to_string()), p_for->list);
			}
		} else if (list_type.builtin_type == Variant::ARRAY || list_type.builtin_type == Variant::DICTIONARY || !list_type.is_hard_type()) {
			variable_type.kind = GDScriptParser::DataType::VARIANT;
		} else {
			push_error(vformat(R"(Unable to iterate on value of type "%s".)", list_type.to_string()), p_for->list);
		}
	}

	if (p_for->variable) {
		if (p_for->datatype_specifier) {
			GDScriptParser::DataType specified_type = type_from_metatype(resolve_datatype(p_for->datatype_specifier));
			if (!specified_type.is_variant()) {
				if (variable_type.is_variant() || !variable_type.is_hard_type()) {
					mark_node_unsafe(p_for->variable);
					p_for->use_conversion_assign = true;
				} else if (!is_type_compatible(specified_type, variable_type, true, p_for->variable)) {
					if (is_type_compatible(variable_type, specified_type)) {
						mark_node_unsafe(p_for->variable);
						p_for->use_conversion_assign = true;
					} else {
						push_error(vformat(R"(Unable to iterate on value of type "%s" with variable of type "%s".)", list_type.to_string(), specified_type.to_string()), p_for->datatype_specifier);
					}
				} else if (!is_type_compatible(specified_type, variable_type)) {
					p_for->use_conversion_assign = true;
				}
				if (p_for->list) {
					if (p_for->list->type == GDScriptParser::Node::ARRAY) {
						update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(p_for->list), specified_type);
					} else if (p_for->list->type == GDScriptParser::Node::DICTIONARY) {
						update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode *>(p_for->list), specified_type, GDScriptParser::DataType::get_variant_type());
					}
				}
			}
			p_for->variable->type_constraint = specified_type;
		} else {
			p_for->variable->type_constraint = variable_type;
#ifdef DEBUG_ENABLED
			if (variable_type.is_hard_type()) {
				parser->push_warning(p_for->variable, GDScriptWarning::INFERRED_DECLARATION, R"("for" iterator variable)", p_for->variable->name);
			} else {
				parser->push_warning(p_for->variable, GDScriptWarning::UNTYPED_DECLARATION, R"("for" iterator variable)", p_for->variable->name);
			}
#endif // DEBUG_ENABLED
		}
	}

	{
		NarrowingScope saved(narrowed_types);
		Finally restore_narrowing([&]() { narrowed_types = saved; });
		resolve_suite(p_for->loop);
	}

#ifdef DEBUG_ENABLED
	if (p_for->variable) {
		is_shadowing(p_for->variable, R"("for" iterator variable)", true);
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_while(GDScriptParser::WhileNode *p_while) {
	reduce_expression(p_while->condition);

	NarrowingScope loop_narrowed(narrowed_types);
	collect_type_narrowing(p_while->condition, true, loop_narrowed);
	NarrowingScope saved(narrowed_types);
	Finally restore_narrowing([&]() { narrowed_types = saved; });
	narrowed_types = loop_narrowed;

	resolve_suite(p_while->loop);
}

void GDScriptAnalyzer::resolve_assert(GDScriptParser::AssertNode *p_assert) {
	reduce_expression(p_assert->condition);
	if (p_assert->message != nullptr) {
		reduce_expression(p_assert->message);
		if (!p_assert->message->type_constraint.has_no_type() && (p_assert->message->type_constraint.kind != GDScriptParser::DataType::BUILTIN || p_assert->message->type_constraint.builtin_type != Variant::STRING)) {
			push_error(R"(Expected string for assert error message.)", p_assert->message);
		}
	}

#ifdef DEBUG_ENABLED
	if (p_assert->condition->is_constant) {
		if (p_assert->condition->reduced_value.booleanize()) {
			parser->push_warning(p_assert->condition, GDScriptWarning::ASSERT_ALWAYS_TRUE);
		} else if (!(p_assert->condition->type == GDScriptParser::Node::LITERAL && static_cast<GDScriptParser::LiteralNode *>(p_assert->condition)->value.get_type() == Variant::BOOL)) {
			parser->push_warning(p_assert->condition, GDScriptWarning::ASSERT_ALWAYS_FALSE);
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_match(GDScriptParser::MatchNode *p_match) {
	reduce_expression(p_match->test);

	for (GDScriptParser::MatchBranchNode *branch : p_match->branches) {
		resolve_match_branch(branch, p_match->test);
	}
}

void GDScriptAnalyzer::resolve_match_branch(GDScriptParser::MatchBranchNode *p_match_branch, GDScriptParser::ExpressionNode *p_match_test) {
	// Apply annotations.
	for (GDScriptParser::AnnotationNode *&E : p_match_branch->annotations) {
		resolve_annotation(E);
		E->apply(parser, p_match_branch, nullptr); // TODO: Provide `p_class`.
	}

	for (GDScriptParser::PatternNode *pattern : p_match_branch->patterns) {
		resolve_match_pattern(pattern, p_match_test);
	}

	if (p_match_branch->guard_body) {
		resolve_suite(p_match_branch->guard_body, false);
	}

	resolve_suite(p_match_branch->block);

#ifdef DEBUG_ENABLED
	if (p_match_branch->patterns.size() == 1) {
		for (const KeyValue<StringName, GDScriptParser::IdentifierNode *> &E : p_match_branch->patterns[0]->binds) {
			if (E.value->usages == 0 && !String(E.value->name).begins_with("_")) {
				parser->push_warning(E.value, GDScriptWarning::UNUSED_VARIABLE, E.value->name);
			}
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_match_pattern(GDScriptParser::PatternNode *p_match_pattern, GDScriptParser::ExpressionNode *p_match_test) {
	if (p_match_pattern == nullptr) {
		return;
	}

	switch (p_match_pattern->pattern_type) {
		case GDScriptParser::PatternNode::PT_LITERAL:
			if (p_match_pattern->literal) {
				reduce_literal(p_match_pattern->literal);
			}
			break;
		case GDScriptParser::PatternNode::PT_EXPRESSION:
			if (p_match_pattern->expression) {
				GDScriptParser::ExpressionNode *expr = p_match_pattern->expression;
				reduce_expression(expr);
				if (!expr->is_constant) {
					while (expr && expr->type == GDScriptParser::Node::SUBSCRIPT) {
						GDScriptParser::SubscriptNode *sub = static_cast<GDScriptParser::SubscriptNode *>(expr);
						if (!sub->is_attribute) {
							expr = nullptr;
						} else {
							expr = sub->base;
						}
					}
					if (!expr || expr->type != GDScriptParser::Node::IDENTIFIER) {
						push_error(R"(Expression in match pattern must be a constant expression, an identifier, or an attribute access ("A.B").)", expr);
					}
				}
			}
			break;
		case GDScriptParser::PatternNode::PT_BIND: {
			GDScriptParser::DataType result;
			if (p_match_test != nullptr) {
				result = p_match_test->type_constraint;
			} else {
				result.kind = GDScriptParser::DataType::VARIANT;
			}
			p_match_pattern->bind->type_constraint = result;
#ifdef DEBUG_ENABLED
			is_shadowing(p_match_pattern->bind, "pattern bind", true);
#endif // DEBUG_ENABLED
		} break;
		case GDScriptParser::PatternNode::PT_ARRAY:
			for (GDScriptParser::PatternNode *element_pattern : p_match_pattern->array) {
				resolve_match_pattern(element_pattern, nullptr);
			}
			break;
		case GDScriptParser::PatternNode::PT_DICTIONARY:
			for (const GDScriptParser::PatternNode::Pair &element_pattern : p_match_pattern->dictionary) {
				if (element_pattern.key) {
					reduce_expression(element_pattern.key);
					if (!element_pattern.key->is_constant) {
						push_error(R"(Expression in dictionary pattern key must be a constant.)", element_pattern.key);
					}
				}

				if (element_pattern.value_pattern) {
					resolve_match_pattern(element_pattern.value_pattern, nullptr);
				}
			}
			break;
		case GDScriptParser::PatternNode::PT_WILDCARD:
		case GDScriptParser::PatternNode::PT_REST:
			break;
	}
}

static void _stamp_new_bindings_from_expected(GDScriptParser::ExpressionNode* p_expression, const GDScriptParser::DataType& p_expected) {
	if (p_expression == nullptr || p_expression->type != GDScriptParser::Node::CALL) {
		return;
	}

	if (p_expected.kind != GDScriptParser::DataType::CLASS || p_expected.generic_type_bindings.is_empty()) {
		return;
	}

	GDScriptParser::CallNode* call = static_cast<GDScriptParser::CallNode*>(p_expression);
	if (call->generic_new_class == nullptr || call->generic_new_class != p_expected.class_type) {
		return;
	}
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_expected.generic_type_bindings) {
		if (!call->resolved_generic_bindings.has(E.key)) {
			call->resolved_generic_bindings[E.key] = E.value;
		}
	}
}

void GDScriptAnalyzer::resolve_return(GDScriptParser::ReturnNode *p_return) {
	const bool has_expected_type = parser->current_function != nullptr;
	const GDScriptParser::DataType expected_type = has_expected_type ? parser->current_function->return_type_constraint : GDScriptParser::DataType();

	GDScriptParser::DataType result;

	if (p_return->return_value == nullptr) {
		// Return type is `null` by default.
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::NIL;
		result.is_constant = true;
	} else {
		bool is_void_function = has_expected_type && expected_type.is_hard_type() && expected_type.kind == GDScriptParser::DataType::BUILTIN && expected_type.builtin_type == Variant::NIL;
		const bool is_call = p_return->return_value->type == GDScriptParser::Node::CALL;
		const bool closure_call_probe = is_call && p_return->is_implicit_closure_return && has_expected_type && !expected_type.is_hard_type();

		if ((is_void_function || closure_call_probe) && is_call) {

			GDScriptParser::CallNode* return_call = static_cast<GDScriptParser::CallNode*>(p_return->return_value);
			reduce_call(return_call, false, true);

			if (closure_call_probe) {
				const GDScriptParser::DataType& probed = return_call->type_constraint;
				if (probed.is_hard_type() && probed.kind == GDScriptParser::DataType::BUILTIN && probed.builtin_type == Variant::NIL) {
					parser->current_function->return_type_constraint = probed;
					is_void_function = true;
				} else {

#ifdef DEBUG_ENABLED
					for (List<GDScriptParser::PendingWarning>::Element* E = parser->pending_warnings.front(); E;) {
						List<GDScriptParser::PendingWarning>::Element* next = E->next();
						if (E->get().code == GDScriptWarning::RETURN_VALUE_DISCARDED && E->get().start_line == return_call->start_line && E->get().start_column == return_call->start_column) {
							E->erase();
						}
						E = next;
					}
#endif

				}
			}
		} else {
			reduce_with_expected(p_return->return_value, has_expected_type ? expected_type : GDScriptParser::DataType());
		}
		if (is_void_function) {
			p_return->void_return = true;
			const GDScriptParser::DataType &return_type = p_return->return_value->type_constraint;
			if (is_call && !return_type.is_hard_type()) {
#ifdef DEBUG_ENABLED
				String function_name = parser->current_function->identifier ? parser->current_function->identifier->name.string() : String("<anonymous function>");
				String called_function_name = static_cast<GDScriptParser::CallNode *>(p_return->return_value)->function_name.string();
				parser->push_warning(p_return, GDScriptWarning::UNSAFE_VOID_RETURN, function_name, called_function_name);
#endif // DEBUG_ENABLED
				mark_node_unsafe(p_return);
			} else if (!is_call) {
				push_error("A void function cannot return a value.", p_return);
			}
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.kind = GDScriptParser::DataType::BUILTIN;
			result.builtin_type = Variant::NIL;
			result.is_constant = true;
		} else {
			if (has_expected_type) {
				_stamp_new_bindings_from_expected(p_return->return_value, expected_type);
			}
			update_collection_literal_element_type(p_return->return_value, expected_type);
			if (has_expected_type && expected_type.is_hard_type() && p_return->return_value->is_constant) {
				update_const_expression_builtin_type(p_return->return_value, expected_type, "return");
			}
			result = p_return->return_value->type_constraint;
		}
	}

	const bool expected_is_trait_bound = has_expected_type && expected_type.kind == GDScriptParser::DataType::TRAIT_OBJECT && !expected_type.trait_bound_names.is_empty();
	const bool result_is_trait_bound = result.kind == GDScriptParser::DataType::TRAIT_OBJECT && !result.trait_bound_names.is_empty();

	if (has_expected_type && (!expected_type.is_variant() || expected_is_trait_bound) && expected_type.is_hard_type()) {
		
		if ((result.is_variant() && !(expected_is_trait_bound && result_is_trait_bound)) || !result.is_hard_type()) {
			p_return->use_conversion = true;
			mark_node_unsafe(p_return);
		} else if (!is_type_compatible(expected_type, result, true, p_return)) {
			if (is_type_compatible(result, expected_type)) {
				/// don't allow conversion assignment when expected type is an open generic
				/// blocks you from returning 3 when return type is T or something

				if (expected_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
					push_error(vformat(R"(Cannot return value of type "%s" because the function return type is generic: "%s".)", result.to_string(), expected_type.to_string()), p_return);
				} else {
					// Returning a e.g. `Node` from a `func() -> Node2D` is allowed but unsafe.
					p_return->use_conversion = true;
					mark_node_unsafe(p_return);
				}
			} else {
				push_error(vformat(R"(Cannot return value of type "%s" because the function return type is "%s".)", result.to_string(), expected_type.to_string()), p_return);
			}
		} else {
			if (!is_type_compatible_strict_collections(expected_type, result)) {
				p_return->use_conversion = true;
				if (is_type_compatible(expected_type, result)) {
					// Returning untyped collections as typed ones is allowed but unsafe.
					mark_node_unsafe(p_return);
				}
			}
#ifdef DEBUG_ENABLED
			check_conversion_warnings(p_return->return_value, result, expected_type);
#endif // DEBUG_ENABLED
		}
	}

	/// if this function has generic parameters, check that the return value
	/// doesn't INDEPENDENTLY fix a generic that is already constrained by a parameter
	///
	/// for example: combine[T,U](opt_a: Option[T], opt_b: Option[U]) -> Option[Pair[T,U]]
	/// must not allow `return Option(Pair(3, 4))` because that fixes T=int
	/// and U=int independently of what opt_a and opt_b actually are
	///

	if (has_expected_type && parser->current_function != nullptr && parser->current_function->has_generic_parameters()) {

		HashMap<StringName, GDScriptParser::DataType> return_bindings;
		infer_generic_bindings_from_types(expected_type, result, return_bindings);

		for (const GDScriptParser::IdentifierNode* gp : parser->current_function->generic_parameters) {

			if (gp == nullptr) { continue; }

			const GDScriptParser::DataType* return_bound = return_bindings.getptr(gp->name);

			if (return_bound == nullptr) { continue; }
			if (return_bound->kind == GDScriptParser::DataType::GENERIC_TYPE) { continue; }

			bool appears_in_param = false;
			for (int i = 0; i < parser->current_function->parameters.size(); i++) {

				const GDScriptParser::DataType& param_type = parser->current_function->parameters[i]->type_constraint;

				if (type_contains_this_generic_param(param_type, gp->name, parser->current_function, parser->current_class)) {
					appears_in_param = true;
					push_error(vformat(
						R"([Reginleif] Return expression fixes generic '%s' to '%s', but '%s' is already determined by parameter '%s'. The return type must preserve the generic.)",
						gp->name, return_bound->to_string(), gp->name,
						parser->current_function->parameters[i]->identifier->name),
						p_return);
					break;

				}
			}

			if (!appears_in_param) {
				bool satisfies_bound = false;
				GDScriptParser::DataType upper;
				bool has_bound = gp->generic_upper_bound != nullptr;
				if (has_bound) {
					upper = type_from_metatype(resolve_datatype(gp->generic_upper_bound));

					///only exact match is safe! subtype isn't, the caller controls what T is!!
					if (*return_bound == upper) {
						satisfies_bound = true;
					}
				}

				if (!satisfies_bound) {
					if (has_bound) {
						push_error(vformat(

							///ah, if only i could COLOUR THE FUCKING ERROR MESSAGE to DIFF between the ERROR and the REASONING

							R"([Reginleif] Return expression fixes generic '%s' to '%s', which does not exactly match its upper bound '%s'. Reasoning: The caller controls what '%s' is, not the upper bound. Only returning exactly '%s' is provably correct here.)",
							gp->name, return_bound->to_string(), upper.to_string(), gp->name, upper.to_string()),
							p_return);
					} else {
						push_error(vformat(
							R"([Reginleif] Return expression fixes generic '%s' to '%s', but '%s' is not constrained by any parameter so the caller controls its type. The return type must remain generic.)",
							gp->name, return_bound->to_string(), gp->name),
							p_return);
					}
				}
			}
		}
	}

	p_return->return_type = result;
}

void GDScriptAnalyzer::reduce_expression(GDScriptParser::ExpressionNode *p_expression, bool p_is_root) {
	// This one makes some magic happen.

	if (p_expression == nullptr) {
		return;
	}

	if (p_expression->reduced) {
		// Don't do this more than once.
		return;
	}

	p_expression->reduced = true;

	switch (p_expression->type) {
		case GDScriptParser::Node::ARRAY:
			reduce_array(static_cast<GDScriptParser::ArrayNode *>(p_expression));
			break;
		case GDScriptParser::Node::ASSIGNMENT:
			reduce_assignment(static_cast<GDScriptParser::AssignmentNode *>(p_expression));
			break;
		case GDScriptParser::Node::AWAIT:
			reduce_await(static_cast<GDScriptParser::AwaitNode *>(p_expression));
			break;
		case GDScriptParser::Node::BINARY_OPERATOR:
			reduce_binary_op(static_cast<GDScriptParser::BinaryOpNode *>(p_expression));
			break;
		case GDScriptParser::Node::CALL:
			reduce_call(static_cast<GDScriptParser::CallNode *>(p_expression), false, p_is_root);
			break;
		case GDScriptParser::Node::CAST:
			reduce_cast(static_cast<GDScriptParser::CastNode *>(p_expression));
			break;
		case GDScriptParser::Node::DICTIONARY:
			reduce_dictionary(static_cast<GDScriptParser::DictionaryNode *>(p_expression));
			break;
		case GDScriptParser::Node::GET_NODE:
			reduce_get_node(static_cast<GDScriptParser::GetNodeNode *>(p_expression));
			break;
		case GDScriptParser::Node::IDENTIFIER:
			reduce_identifier(static_cast<GDScriptParser::IdentifierNode *>(p_expression));
			break;
		case GDScriptParser::Node::LAMBDA:
			reduce_lambda(static_cast<GDScriptParser::LambdaNode *>(p_expression));
			break;
		case GDScriptParser::Node::LITERAL:
			reduce_literal(static_cast<GDScriptParser::LiteralNode *>(p_expression));
			break;
		case GDScriptParser::Node::PRELOAD:
			reduce_preload(static_cast<GDScriptParser::PreloadNode *>(p_expression));
			break;
		case GDScriptParser::Node::SELF:
			reduce_self(static_cast<GDScriptParser::SelfNode *>(p_expression));
			break;
		case GDScriptParser::Node::SUBSCRIPT:
			reduce_subscript(static_cast<GDScriptParser::SubscriptNode *>(p_expression));
			break;
		case GDScriptParser::Node::TERNARY_OPERATOR:
			reduce_ternary_op(static_cast<GDScriptParser::TernaryOpNode *>(p_expression), p_is_root);
			break;
		case GDScriptParser::Node::TYPE_TEST:
			reduce_type_test(static_cast<GDScriptParser::TypeTestNode *>(p_expression));
			break;
		case GDScriptParser::Node::UNARY_OPERATOR:
			reduce_unary_op(static_cast<GDScriptParser::UnaryOpNode *>(p_expression));
			break;
		// Non-expressions. Here only to make sure new nodes aren't forgotten.
		case GDScriptParser::Node::NONE:
		case GDScriptParser::Node::ANNOTATION:
		case GDScriptParser::Node::ASSERT:
		case GDScriptParser::Node::BREAK:
		case GDScriptParser::Node::BREAKPOINT:
		case GDScriptParser::Node::CLASS:
		case GDScriptParser::Node::CONSTANT:
		case GDScriptParser::Node::CONTINUE:
		case GDScriptParser::Node::ENUM:
		case GDScriptParser::Node::FOR:
		case GDScriptParser::Node::FUNCTION:
		case GDScriptParser::Node::IF:
		case GDScriptParser::Node::MATCH:
		case GDScriptParser::Node::MATCH_BRANCH:
		case GDScriptParser::Node::PARAMETER:
		case GDScriptParser::Node::PASS:
		case GDScriptParser::Node::PATTERN:
		case GDScriptParser::Node::RETURN:
		case GDScriptParser::Node::SIGNAL:
		case GDScriptParser::Node::SUITE:
		case GDScriptParser::Node::TYPE:
		case GDScriptParser::Node::VARIABLE:
		case GDScriptParser::Node::WHILE:
		case GDScriptParser::Node::TRAIT:
		case GDScriptParser::Node::IMPL:
			ERR_FAIL_MSG("Reaching unreachable case");
	}

	if (p_expression->type_constraint.kind == GDScriptParser::DataType::UNRESOLVED) {
		// Prevent `is_type_compatible()` errors for incomplete expressions.
		// The error can still occur if `reduce_*()` is called directly.
		GDScriptParser::DataType dummy;
		dummy.kind = GDScriptParser::DataType::VARIANT;
		p_expression->type_constraint = dummy;
	}
}

void GDScriptAnalyzer::reduce_array(GDScriptParser::ArrayNode *p_array) {
	for (GDScriptParser::ExpressionNode *element : p_array->elements) {
		reduce_expression(element);
	}

	// It's array in any case.
	GDScriptParser::DataType arr_type;
	arr_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	arr_type.kind = GDScriptParser::DataType::BUILTIN;
	arr_type.builtin_type = Variant::ARRAY;
	arr_type.is_constant = true;

	p_array->type_constraint = arr_type;
}

#ifdef DEBUG_ENABLED
static bool enum_has_value(const GDScriptParser::DataType p_type, int64_t p_value) {
	for (const KeyValue<StringName, int64_t> &E : p_type.enum_values) {
		if (E.value == p_value) {
			return true;
		}
	}
	return false;
}
#endif // DEBUG_ENABLED

void GDScriptAnalyzer::update_const_expression_builtin_type(GDScriptParser::ExpressionNode *p_expression, const GDScriptParser::DataType &p_type, const char *p_usage, bool p_is_cast) {
	if (p_expression->type_constraint == p_type) {
		return;
	}
	if (p_type.kind != GDScriptParser::DataType::BUILTIN && p_type.kind != GDScriptParser::DataType::ENUM) {
		return;
	}

	GDScriptParser::DataType expression_type = p_expression->type_constraint;
	bool is_enum_cast = p_is_cast && p_type.kind == GDScriptParser::DataType::ENUM && p_type.is_meta_type == false && expression_type.builtin_type == Variant::INT;
	if (!is_enum_cast && !is_type_compatible(p_type, expression_type, true, p_expression)) {
		push_error(vformat(R"(Cannot %s a value of type "%s" as "%s".)", p_usage, expression_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

	GDScriptParser::DataType value_type = type_from_variant(p_expression->reduced_value, p_expression);
	if (expression_type.is_variant() && !is_enum_cast && !is_type_compatible(p_type, value_type, true, p_expression)) {
		push_error(vformat(R"(Cannot %s a value of type "%s" as "%s".)", p_usage, value_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

#ifdef DEBUG_ENABLED
	if (p_type.kind == GDScriptParser::DataType::ENUM && value_type.builtin_type == Variant::INT && !enum_has_value(p_type, p_expression->reduced_value)) {
		parser->push_warning(p_expression, GDScriptWarning::INT_AS_ENUM_WITHOUT_MATCH, p_usage, p_expression->reduced_value.stringify(), p_type.to_string());
	}
#endif // DEBUG_ENABLED

	if (value_type.builtin_type == p_type.builtin_type) {
		p_expression->type_constraint = p_type;
		return;
	}

	Variant converted_to;
	const Variant *converted_from = &p_expression->reduced_value;
	Callable::CallError call_error;
	Variant::construct(p_type.builtin_type, converted_to, &converted_from, 1, call_error);
	if (call_error.error) {
		push_error(vformat(R"(Failed to convert a value of type "%s" to "%s".)", value_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

#ifdef DEBUG_ENABLED
	check_conversion_warnings(p_expression, value_type, p_type);
#endif // DEBUG_ENABLED

	p_expression->reduced_value = converted_to;
	p_expression->type_constraint = p_type;
}

// When an array literal is stored (or passed as function argument) to a typed context, we then assume the array is typed.
// This function determines which type is that (if any).
void GDScriptAnalyzer::update_array_literal_element_type(GDScriptParser::ArrayNode *p_array, const GDScriptParser::DataType &p_element_type) {
	ERR_FAIL_COND_MSG(p_array->type_constraint.has_container_element_types(), "GDScript bug (please report): Array literal already has a determined type.");

	//nested typed containers are a thing in this fork, so no bailing on them. rebels.
	GDScriptParser::DataType expected_type = p_element_type;

	for (GDScriptParser::ExpressionNode *element_node : p_array->elements) {
		if (element_node->is_constant) {
			update_const_expression_builtin_type(element_node, p_element_type, "include");
		}
		if (element_node->type == GDScriptParser::Node::ARRAY && expected_type.builtin_type == Variant::ARRAY && expected_type.has_container_element_type(0)) {
			update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode*>(element_node), expected_type.get_container_element_type(0));
		}
		if (element_node->type == GDScriptParser::Node::DICTIONARY && expected_type.builtin_type == Variant::DICTIONARY && expected_type.has_container_element_types()) {
			update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode*>(element_node), expected_type.get_container_element_type_or_variant(0), expected_type.get_container_element_type_or_variant(1));
		}

		const GDScriptParser::DataType &actual_type = element_node->type_constraint;
		if (actual_type.has_no_type() || actual_type.is_variant() || !actual_type.is_hard_type()) {
			mark_node_unsafe(element_node);
			continue;
		}
		bool is_compatible = is_type_compatible(expected_type, actual_type, true, p_array);
		if (is_compatible && element_node->is_constant) {
			is_compatible = is_type_compatible_strict_collections(expected_type, actual_type);
		}

		if (!is_compatible) {
			if (is_type_compatible(actual_type, expected_type)) {
				mark_node_unsafe(element_node);
				continue;
			}
			push_error(vformat(R"(Cannot have an element of type "%s" in an array of type "Array[%s]".)", actual_type.to_string(), p_element_type.to_string()), element_node);
			return;
		}
	}

	p_array->type_constraint.set_container_element_type(0, p_element_type);
}

// When a dictionary literal is stored (or passed as function argument) to a typed context, we then assume the dictionary is typed.
// This function determines which type is that (if any).
void GDScriptAnalyzer::update_dictionary_literal_element_type(GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::DataType &p_key_element_type, const GDScriptParser::DataType &p_value_element_type) {
	ERR_FAIL_COND_MSG(p_dictionary->type_constraint.has_container_element_types(), "GDScript bug (please report): Dictionary literal already has a determined type.");

	//nested key/value types are allowed here, so no ERR_FAIL for those
	GDScriptParser::DataType expected_key_type = p_key_element_type;
	GDScriptParser::DataType expected_value_type = p_value_element_type;

	for (const GDScriptParser::DictionaryNode::Pair& element : p_dictionary->elements) {
		//aliases, because the shared lines below speak both dialects
		GDScriptParser::ExpressionNode* key_element_node = element.key;
		GDScriptParser::ExpressionNode* value_element_node = element.value;

		///keys first
		if (key_element_node->is_constant) {
			update_const_expression_builtin_type(key_element_node, expected_key_type, "include");
		}
		if (key_element_node->type == GDScriptParser::Node::ARRAY && expected_key_type.builtin_type == Variant::ARRAY && expected_key_type.has_container_element_type(0)) {
			update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode*>(key_element_node), expected_key_type.get_container_element_type(0));
		}
		if (key_element_node->type == GDScriptParser::Node::DICTIONARY && expected_key_type.builtin_type == Variant::DICTIONARY && expected_key_type.has_container_element_types()) {
			update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode*>(key_element_node), expected_key_type.get_container_element_type_or_variant(0), expected_key_type.get_container_element_type_or_variant(1));
		}

		const GDScriptParser::DataType& actual_key_type = key_element_node->type_constraint;
		if (actual_key_type.has_no_type() || actual_key_type.is_variant() || !actual_key_type.is_hard_type()) {
			mark_node_unsafe(key_element_node);
		} else if (!is_type_compatible(expected_key_type, actual_key_type, true, p_dictionary)) {
			if (is_type_compatible(actual_key_type, expected_key_type)) {
				mark_node_unsafe(key_element_node);
			} else {
				push_error(vformat(R"(Cannot have a key of type "%s" in a dictionary of type "Dictionary[%s, %s]".)", actual_key_type.to_string(), p_key_element_type.to_string(), p_value_element_type.to_string()), element.key);
				return;
			}
		} else if ((expected_key_type.has_container_element_type(0) && !actual_key_type.has_container_element_type(0)) || (expected_key_type.has_container_element_type(1) && !actual_key_type.has_container_element_type(1))) {
			///typed container key but untyped actual, unsafe!
			mark_node_unsafe(key_element_node);
		}

		///now verify values
		if (value_element_node->is_constant) {
			update_const_expression_builtin_type(value_element_node, expected_value_type, "include");
		}
		if (value_element_node->type == GDScriptParser::Node::ARRAY && expected_value_type.builtin_type == Variant::ARRAY && expected_value_type.has_container_element_type(0)) {
			update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode*>(value_element_node), expected_value_type.get_container_element_type(0));
		}
		if (value_element_node->type == GDScriptParser::Node::DICTIONARY && expected_value_type.builtin_type == Variant::DICTIONARY && expected_value_type.has_container_element_types()) {
			update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode*>(value_element_node), expected_value_type.get_container_element_type_or_variant(0), expected_value_type.get_container_element_type_or_variant(1));
		}

		const GDScriptParser::DataType& actual_value_type = value_element_node->type_constraint;
		if (actual_value_type.has_no_type() || actual_value_type.is_variant() || !actual_value_type.is_hard_type()) {
			mark_node_unsafe(value_element_node);
		} else if (!is_type_compatible(expected_value_type, actual_value_type, true, p_dictionary)) {
			if (is_type_compatible(actual_value_type, expected_value_type)) {
				mark_node_unsafe(value_element_node);
			} else {
				push_error(vformat(R"(Cannot have a value of type "%s" in a dictionary of type "Dictionary[%s, %s]".)", actual_value_type.to_string(), p_key_element_type.to_string(), p_value_element_type.to_string()), element.value);
				return;
			}
		} else if ((expected_value_type.has_container_element_type(0) && !actual_value_type.has_container_element_type(0)) || (expected_value_type.has_container_element_type(1) && !actual_value_type.has_container_element_type(1))) {
			///typed container value but untyped actual, unsafe!
			mark_node_unsafe(value_element_node);
		}
	}

	p_dictionary->type_constraint.set_container_element_type(0, p_key_element_type);
	p_dictionary->type_constraint.set_container_element_type(1, p_value_element_type);
}

void GDScriptAnalyzer::update_collection_literal_element_type(GDScriptParser::Node *p_node, const GDScriptParser::DataType &p_collection_type) {
	if (!p_node || !p_collection_type.is_hard_type() || p_collection_type.kind != GDScriptParser::DataType::BUILTIN || !p_collection_type.has_container_element_types()) {
		return;
	}

	if (p_node->type == GDScriptParser::Node::ARRAY && p_collection_type.builtin_type == Variant::ARRAY) {
		update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(p_node), p_collection_type.get_container_element_type(0));
	}

	if (p_node->type == GDScriptParser::Node::DICTIONARY && p_collection_type.builtin_type == Variant::DICTIONARY) {
		update_dictionary_literal_element_type(
				static_cast<GDScriptParser::DictionaryNode *>(p_node),
				p_collection_type.get_container_element_type_or_variant(0),
				p_collection_type.get_container_element_type_or_variant(1));
	}
}

void GDScriptAnalyzer::reduce_assignment(GDScriptParser::AssignmentNode *p_assignment) {
	bool assignee_reduced = false;
	GDScriptParser::DataType expected_value_type;
	if (p_assignment->operation == GDScriptParser::AssignmentNode::OP_NONE) {
		expected_value_type = local_assignee_type(p_assignment->assignee);
		const bool is_call = p_assignment->assigned_value != nullptr && p_assignment->assigned_value->type == GDScriptParser::Node::CALL;
		if (!expected_value_type.is_set() && (is_closure_node(p_assignment->assigned_value) || is_call) && is_unresolved_member_assignee(p_assignment->assignee)) {
			reduce_expression(p_assignment->assignee);
			assignee_reduced = true;
			expected_value_type = p_assignment->assignee->type_constraint;
		}
	}
	reduce_with_expected(p_assignment->assigned_value, expected_value_type);

	///invalidate narrowing on reassignment
	if (p_assignment->assignee->type == GDScriptParser::Node::IDENTIFIER) {
		GDScriptParser::IdentifierNode* narrow_check_id = static_cast<GDScriptParser::IdentifierNode*>(p_assignment->assignee);
		if (narrow_check_id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && narrow_check_id->variable_source) {
			narrowed_types.variables.erase(narrow_check_id->variable_source);
		} else if (narrow_check_id->source == GDScriptParser::IdentifierNode::LOCAL_ITERATOR && narrow_check_id->bind_source) {
			narrowed_types.iterators.erase(narrow_check_id->bind_source);
		} else if (narrow_check_id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER && narrow_check_id->parameter_source) {
			narrowed_types.parameters.erase(narrow_check_id->parameter_source);
		}
	}

#ifdef DEBUG_ENABLED
	// Increment assignment count for local variables.
	// Before we reduce the assignee because we don't want to warn about not being assigned when performing the assignment.
	if (p_assignment->assignee->type == GDScriptParser::Node::IDENTIFIER) {
		GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(p_assignment->assignee);
		if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source) {
			id->variable_source->assignments++;
			id->variable_source->usages--;
		} else if (id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER && id->parameter_source) {
			id->parameter_source->usages--;
		}
	}
#endif // DEBUG_ENABLED

	if (!assignee_reduced) {
		reduce_expression(p_assignment->assignee);
	}

#ifdef DEBUG_ENABLED
	{
		bool is_subscript = false;
		GDScriptParser::ExpressionNode *base = p_assignment->assignee;
		while (base && base->type == GDScriptParser::Node::SUBSCRIPT) {
			is_subscript = true;
			base = static_cast<GDScriptParser::SubscriptNode *>(base)->base;
		}
		if (base && base->type == GDScriptParser::Node::IDENTIFIER) {
			GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(base);
			if (current_lambda && current_lambda->captures_indices.has(id->name)) {
				bool need_warn = false;
				if (is_subscript) {
					const GDScriptParser::DataType &id_type = id->type_constraint;
					if (id_type.is_hard_type()) {
						switch (id_type.kind) {
							case GDScriptParser::DataType::BUILTIN:
								need_warn = !Variant::is_type_shared(id_type.builtin_type);
								break;
							case GDScriptParser::DataType::ENUM:
								need_warn = true;
								break;
							default:
								break;
						}
					}
				} else {
					need_warn = true;
				}
				if (need_warn) {
					parser->push_warning(p_assignment, GDScriptWarning::CONFUSABLE_CAPTURE_REASSIGNMENT, id->name);
				}
			}
		}
	}

	warn_confusable_temporary_modification(p_assignment);
#endif // DEBUG_ENABLED

	if (p_assignment->assigned_value == nullptr || p_assignment->assignee == nullptr) {
		return;
	}

	GDScriptParser::DataType assignee_type = p_assignment->assignee->type_constraint;

	if (assignee_type.is_constant) {
		push_error("Cannot assign a new value to a constant.", p_assignment->assignee);
		return;
	} else if (p_assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT && static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee)->base->is_constant) {
		const GDScriptParser::DataType &base_type = static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee)->base->type_constraint;
		if (base_type.kind != GDScriptParser::DataType::SCRIPT && base_type.kind != GDScriptParser::DataType::CLASS) { // Static variables.
			push_error("Cannot assign a new value to a constant.", p_assignment->assignee);
			return;
		}
	} else if (assignee_type.is_read_only) {
		push_error("Cannot assign a new value to a read-only property.", p_assignment->assignee);
		return;
	} else if (p_assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *sub = static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee);
		while (sub) {
			const GDScriptParser::DataType &base_type = sub->base->type_constraint;
			if (base_type.is_hard_type() && base_type.is_read_only) {
				if (base_type.kind == GDScriptParser::DataType::BUILTIN && !Variant::is_type_shared(base_type.builtin_type)) {
					push_error("Cannot assign a new value to a read-only property.", p_assignment->assignee);
					return;
				}
			} else {
				break;
			}
			if (sub->base->type == GDScriptParser::Node::SUBSCRIPT) {
				sub = static_cast<GDScriptParser::SubscriptNode *>(sub->base);
			} else {
				sub = nullptr;
			}
		}
	}

	if (assignee_type.is_hard_type()) {
		_stamp_new_bindings_from_expected(p_assignment->assigned_value, assignee_type);
	}
	update_collection_literal_element_type(p_assignment->assigned_value, assignee_type);

	if (p_assignment->operation == GDScriptParser::AssignmentNode::OP_NONE && assignee_type.is_hard_type() && p_assignment->assigned_value->is_constant) {
		update_const_expression_builtin_type(p_assignment->assigned_value, assignee_type, "assign");
	}

	/// [Monarch] validate assignments to generic-typed variables against their upper bound.
	if (assignee_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		GDScriptParser::IdentifierNode* decl = find_generic_param_decl(assignee_type.generic_param);
		if (decl != nullptr) {
			check_generic_assignable(decl, assignee_type.generic_param, p_assignment->assigned_value, "variable");
		}
	}

	GDScriptParser::DataType assigned_value_type = p_assignment->assigned_value->type_constraint;

	bool assignee_is_variant = assignee_type.is_variant();
	bool assignee_is_hard = assignee_type.is_hard_type();
	bool assigned_is_variant = assigned_value_type.is_variant();
	bool assigned_is_hard = assigned_value_type.is_hard_type();
	bool compatible = true;
	bool downgrades_assignee = false;
	bool downgrades_assigned = false;
	GDScriptParser::DataType op_type = assigned_value_type;
	if (p_assignment->operation != GDScriptParser::AssignmentNode::OP_NONE && !op_type.is_variant()) {
		op_type = get_operation_type(p_assignment->variant_op, assignee_type, assigned_value_type, compatible, p_assignment->assigned_value);

		if (assignee_is_variant) {
			// variant assignee
			mark_node_unsafe(p_assignment);
		} else if (!compatible) {
			// incompatible hard types and non-variant assignee
			mark_node_unsafe(p_assignment);
			if (assigned_is_variant) {
				// incompatible hard non-variant assignee and hard variant assigned
				p_assignment->use_conversion_assign = true;
			} else {
				// incompatible hard non-variant types
				push_error(vformat(R"(Invalid operands "%s" and "%s" for assignment operator.)", assignee_type.to_string(), assigned_value_type.to_string()), p_assignment);
			}
		} else if (op_type.type_source == GDScriptParser::DataType::UNDETECTED && !assigned_is_variant) {
			// incompatible non-variant types (at least one weak)
			downgrades_assignee = !assignee_is_hard;
			downgrades_assigned = !assigned_is_hard;
		}
	}
	p_assignment->type_constraint = op_type;

	if (assignee_is_variant) {
		if (!assignee_is_hard) {
			// weak variant assignee
			mark_node_unsafe(p_assignment);
		}
	} else {
		if (assignee_is_hard && !assigned_is_hard) {
			// hard non-variant assignee and weak assigned
			mark_node_unsafe(p_assignment);
			p_assignment->use_conversion_assign = true;
			downgrades_assigned = downgrades_assigned || (!assigned_is_variant && !is_type_compatible(assignee_type, op_type, true, p_assignment->assigned_value));
		} else if (compatible) {
			if (op_type.is_variant()) {
				// non-variant assignee and variant result
				mark_node_unsafe(p_assignment);
				if (assignee_is_hard) {
					// hard non-variant assignee and variant result
					p_assignment->use_conversion_assign = true;
				} else {
					// weak non-variant assignee and variant result
					downgrades_assignee = true;
				}
			} else if (!is_type_compatible(assignee_type, op_type, assignee_is_hard, p_assignment->assigned_value)) {
				// non-variant assignee and incompatible result
				mark_node_unsafe(p_assignment);
				if (assignee_is_hard) {
					if (assignee_type.kind != GDScriptParser::DataType::GENERIC_TYPE && op_type.kind != GDScriptParser::DataType::GENERIC_TYPE && is_type_compatible(op_type, assignee_type)) {
						// hard non-variant assignee and maybe compatible result
						p_assignment->use_conversion_assign = true;
					} else {
						// hard non-variant assignee and incompatible result
						push_error(vformat(R"(Value of type "%s" cannot be assigned to a variable of type "%s".)", assigned_value_type.to_string(), assignee_type.to_string()), p_assignment->assigned_value);
					}
				} else {
					// weak non-variant assignee and incompatible result
					downgrades_assignee = true;
				}
			} else if ((assignee_type.has_container_element_type(0) && !op_type.has_container_element_type(0)) || (assignee_type.has_container_element_type(1) && !op_type.has_container_element_type(1))) {
				// Typed assignee and untyped result.
				mark_node_unsafe(p_assignment);
			}
		}
	}

	if (downgrades_assignee) {
		downgrade_node_type_source(p_assignment->assignee);
	}
	if (downgrades_assigned) {
		downgrade_node_type_source(p_assignment->assigned_value);
	}

#ifdef DEBUG_ENABLED
	if (assignee_type.is_hard_type()) {
		check_conversion_warnings(p_assignment->assigned_value, assigned_value_type, assignee_type);
	}
	// Check for assignment with operation before assignment.
	if (p_assignment->operation != GDScriptParser::AssignmentNode::OP_NONE && p_assignment->assignee->type == GDScriptParser::Node::IDENTIFIER) {
		GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(p_assignment->assignee);
		// Use == 1 here because this assignment was already counted in the beginning of the function.
		if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source && id->variable_source->assignments == 1) {
			parser->push_warning(p_assignment, GDScriptWarning::UNASSIGNED_VARIABLE_OP_ASSIGN, id->name, Variant::get_operator_name(p_assignment->variant_op));
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::reduce_await(GDScriptParser::AwaitNode *p_await) {
	if (p_await->to_await == nullptr) {
		GDScriptParser::DataType await_type;
		await_type.kind = GDScriptParser::DataType::VARIANT;
		p_await->type_constraint = await_type;
		return;
	}

	if (p_await->to_await->type == GDScriptParser::Node::CALL) {
		reduce_call(static_cast<GDScriptParser::CallNode *>(p_await->to_await), true);
	} else {
		reduce_expression(p_await->to_await);
	}

	GDScriptParser::DataType await_type = p_await->to_await->type_constraint;
	// We cannot infer the type of the result of waiting for a signal.
	if (await_type.is_hard_type() && await_type.kind == GDScriptParser::DataType::BUILTIN && await_type.builtin_type == Variant::SIGNAL) {
		await_type.kind = GDScriptParser::DataType::VARIANT;
		await_type.type_source = GDScriptParser::DataType::UNDETECTED;
	} else if (p_await->to_await->is_constant) {
		p_await->is_constant = p_await->to_await->is_constant;
		p_await->reduced_value = p_await->to_await->reduced_value;
	}
	await_type.is_coroutine = false;
	p_await->type_constraint = await_type;

#ifdef DEBUG_ENABLED
	GDScriptParser::DataType to_await_type = p_await->to_await->type_constraint;

	bool is_callable_call = false;
	if (p_await->to_await->type == GDScriptParser::Node::CALL) {
		const GDScriptParser::CallNode* await_call = static_cast<const GDScriptParser::CallNode*>(p_await->to_await);
		if (await_call->function_name == SNAME("call") && await_call->callee && await_call->callee->type == GDScriptParser::Node::SUBSCRIPT) {
			const GDScriptParser::SubscriptNode* callee_subscript = static_cast<const GDScriptParser::SubscriptNode*>(await_call->callee);
			if (callee_subscript->base) {
				const GDScriptParser::DataType& callee_base_type = callee_subscript->base->type_constraint;
				is_callable_call = callee_base_type.kind == GDScriptParser::DataType::BUILTIN && callee_base_type.builtin_type == Variant::CALLABLE;
			}
		}
	}

	if (!is_callable_call && !to_await_type.is_coroutine && !to_await_type.is_variant() && to_await_type.builtin_type != Variant::SIGNAL) {
		parser->push_warning(p_await, GDScriptWarning::REDUNDANT_AWAIT);
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::reduce_binary_op(GDScriptParser::BinaryOpNode *p_binary_op) {
	reduce_expression(p_binary_op->left_operand);

	///push a temporary narrow ONLY for the right operand's reduction
	///this is so that `if shit is Ass and shit.ass()` can be narrowed
	if (p_binary_op->operation == GDScriptParser::BinaryOpNode::OP_LOGIC_AND) {
		NarrowingScope right_narrowed(narrowed_types);
		collect_type_narrowing(p_binary_op->left_operand, true, right_narrowed);
		NarrowingScope saved(narrowed_types);
		Finally restore_narrowing([&]() { narrowed_types = saved; });
		narrowed_types = right_narrowed;
		reduce_expression(p_binary_op->right_operand);
	} else {
		reduce_expression(p_binary_op->right_operand);
	}

	GDScriptParser::DataType left_type;
	if (p_binary_op->left_operand) {
		left_type = p_binary_op->left_operand->type_constraint;
	}
	GDScriptParser::DataType right_type;
	if (p_binary_op->right_operand) {
		right_type = p_binary_op->right_operand->type_constraint;
	}

	if (!left_type.is_set() || !right_type.is_set()) {
		return;
	}

#ifdef DEBUG_ENABLED
	if (p_binary_op->variant_op == Variant::OP_DIVIDE &&
			(left_type.builtin_type == Variant::INT ||
					left_type.builtin_type == Variant::VECTOR2I ||
					left_type.builtin_type == Variant::VECTOR3I ||
					left_type.builtin_type == Variant::VECTOR4I) &&
			(right_type.builtin_type == Variant::INT ||
					right_type.builtin_type == left_type.builtin_type)) {
		parser->push_warning(p_binary_op, GDScriptWarning::INTEGER_DIVISION);
	}
#endif // DEBUG_ENABLED

	if (p_binary_op->left_operand->is_constant &&
			p_binary_op->right_operand->is_constant &&
			!p_binary_op->left_operand->reduced_value.is_shared() &&
			!p_binary_op->right_operand->reduced_value.is_shared()) {
		p_binary_op->is_constant = true;
		if (p_binary_op->variant_op < Variant::OP_MAX) {
			bool valid = false;
			Variant::evaluate(p_binary_op->variant_op, p_binary_op->left_operand->reduced_value, p_binary_op->right_operand->reduced_value, p_binary_op->reduced_value, valid);
			if (!valid) {
				if (p_binary_op->reduced_value.get_type() == Variant::STRING) {
					push_error(vformat(R"(%s in operator %s.)", p_binary_op->reduced_value, Variant::get_operator_name(p_binary_op->variant_op)), p_binary_op);
				} else {
					push_error(vformat(R"(Invalid operands to operator %s, %s and %s.)",
									   Variant::get_operator_name(p_binary_op->variant_op),
									   Variant::get_type_name(p_binary_op->left_operand->reduced_value.get_type()),
									   Variant::get_type_name(p_binary_op->right_operand->reduced_value.get_type())),
							p_binary_op);
				}
			}
		} else {
			ERR_PRINT("Parser bug: unknown binary operation.");
		}
		p_binary_op->type_constraint = type_from_variant(p_binary_op->reduced_value, p_binary_op);

		return;
	}

	GDScriptParser::DataType result;

	if ((p_binary_op->variant_op == Variant::OP_EQUAL || p_binary_op->variant_op == Variant::OP_NOT_EQUAL) &&
			((left_type.kind == GDScriptParser::DataType::BUILTIN && left_type.builtin_type == Variant::NIL) || (right_type.kind == GDScriptParser::DataType::BUILTIN && right_type.builtin_type == Variant::NIL))) {
		// "==" and "!=" operators always return a boolean when comparing to null.
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::BOOL;
	} else if (p_binary_op->variant_op == Variant::OP_MODULE && left_type.builtin_type == Variant::STRING) {
		// The modulo operator (%) on string acts as formatting and will always return a string.
		result.type_source = left_type.type_source;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::STRING;
	} else if (left_type.is_variant() || right_type.is_variant()) {
		// Cannot infer type because one operand can be anything.
		result.kind = GDScriptParser::DataType::VARIANT;
		mark_node_unsafe(p_binary_op);
	} else if (p_binary_op->variant_op < Variant::OP_MAX) {
		bool valid = false;
		result = get_operation_type(p_binary_op->variant_op, left_type, right_type, valid, p_binary_op);
		if (!valid) {
			push_error(vformat(R"(Invalid operands "%s" and "%s" for "%s" operator.)", left_type.to_string(), right_type.to_string(), Variant::get_operator_name(p_binary_op->variant_op)), p_binary_op);
		} else if (!result.is_hard_type()) {
			mark_node_unsafe(p_binary_op);
		}
	} else {
		ERR_PRINT("Parser bug: unknown binary operation.");
	}

	p_binary_op->type_constraint = result;
}

#ifdef SUGGEST_GODOT4_RENAMES
const char *get_rename_from_map(const char *map[][2], String key) {
	for (int index = 0; map[index][0]; index++) {
		if (map[index][0] == key) {
			return map[index][1];
		}
	}
	return nullptr;
}

// Checks if an identifier/function name has been renamed in Godot 4, uses ProjectConverter3To4 for rename map.
// Returns the new name if found, nullptr otherwise.
const char *check_for_renamed_identifier(String identifier, GDScriptParser::Node::Type type) {
	switch (type) {
		case GDScriptParser::Node::IDENTIFIER: {
			// Check properties
			const char *result = get_rename_from_map(RenamesMap3To4::gdscript_properties_renames, identifier);
			if (result) {
				return result;
			}
			// Check enum values
			result = get_rename_from_map(RenamesMap3To4::enum_renames, identifier);
			if (result) {
				return result;
			}
			// Check color constants
			result = get_rename_from_map(RenamesMap3To4::color_renames, identifier);
			if (result) {
				return result;
			}
			// Check type names
			result = get_rename_from_map(RenamesMap3To4::class_renames, identifier);
			if (result) {
				return result;
			}
			return get_rename_from_map(RenamesMap3To4::builtin_types_renames, identifier);
		}
		case GDScriptParser::Node::CALL: {
			const char *result = get_rename_from_map(RenamesMap3To4::gdscript_function_renames, identifier);
			if (result) {
				return result;
			}
			// Built-in Types are mistaken for function calls when the built-in type is not found.
			// Check built-in types if function rename not found
			return get_rename_from_map(RenamesMap3To4::builtin_types_renames, identifier);
		}
		// Signal references don't get parsed through the GDScriptAnalyzer. No support for signal rename hints.
		default:
			// No rename found, return null
			return nullptr;
	}
}
#endif // SUGGEST_GODOT4_RENAMES

static bool native_generic_type_to_datatype(const GenericTypeDesc& p_desc, GDScriptParser::DataType& r_out) {
	if (p_desc.kind == GenericTypeDesc::UNSET) {
		return false;
	}
	if (p_desc.kind == GenericTypeDesc::VARIANT_TYPE) {
		r_out = GDScriptParser::DataType::get_variant_type();
		return true;
	}

	r_out = GDScriptParser::DataType();
	r_out.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	switch (p_desc.kind) {
		case GenericTypeDesc::GENERIC: {
			r_out.kind = GDScriptParser::DataType::GENERIC_TYPE;
			r_out.generic_param = p_desc.name;
			return true;
		}
		case GenericTypeDesc::VOID_TYPE: {
			r_out.kind = GDScriptParser::DataType::BUILTIN;
			r_out.builtin_type = Variant::NIL;
			return true;
		}
		case GenericTypeDesc::BUILTIN: {
			r_out.kind = GDScriptParser::DataType::BUILTIN;
			r_out.builtin_type = p_desc.builtin;
			return true;
		}
		case GenericTypeDesc::NATIVE: {
			if (!ClassDB::class_exists(p_desc.name)) {
				return false;
			}
			r_out.kind = GDScriptParser::DataType::NATIVE;
			r_out.native_type = p_desc.name;
			return true;
		}
		case GenericTypeDesc::ARRAY:
		case GenericTypeDesc::DICTIONARY: {
			r_out.kind = GDScriptParser::DataType::BUILTIN;
			r_out.builtin_type = p_desc.kind == GenericTypeDesc::ARRAY ? Variant::ARRAY : Variant::DICTIONARY;
			for (int i = 0; i < p_desc.elems.size(); i++) {
				GDScriptParser::DataType elem;
				if (!native_generic_type_to_datatype(p_desc.elems[i], elem)) {
					return false;
				}
				r_out.set_container_element_type(i, elem);
			}
			return true;
		}
		case GenericTypeDesc::CALLABLE: {
			if (p_desc.ret.size() != 1) {
				return false;
			}
			r_out.kind = GDScriptParser::DataType::BUILTIN;
			r_out.builtin_type = Variant::CALLABLE;
			r_out.has_callable_signature = true;
			for (int i = 0; i < p_desc.elems.size(); i++) {
				GDScriptParser::DataType param;
				if (!native_generic_type_to_datatype(p_desc.elems[i], param)) {
					return false;
				}
				r_out.callable_params.push_back(param);
			}
			GDScriptParser::DataType ret;
			if (!native_generic_type_to_datatype(p_desc.ret[0], ret)) {
				return false;
			}
			r_out.callable_return.push_back(ret);
			return true;
		}
		default: {
			return false;
		}
	}
}

void GDScriptAnalyzer::reduce_call(GDScriptParser::CallNode *p_call, bool p_is_await, bool p_is_root) {
	bool all_is_constant = true;
	Vector<uint32_t> deferred_closures;

	///holy mother of fuck
	const bool callee_is_builtin_identifier = !p_call->is_super && p_call->get_callee_type() == GDScriptParser::Node::IDENTIFIER &&
			(GDScriptParser::get_builtin_type(p_call->function_name) < Variant::VARIANT_MAX || 
			GDScriptUtilityFunctions::function_exists(p_call->function_name) || Variant::has_utility_function(p_call->function_name));

	for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
		if (!callee_is_builtin_identifier && is_closure_node(p_call->arguments[i])) {
			deferred_closures.push_back(i);
			all_is_constant = false;
			continue;
		}

		reduce_expression(p_call->arguments[i]);
		all_is_constant = all_is_constant && p_call->arguments[i]->is_constant;
	}

	GDScriptParser::Node::Type callee_type = p_call->get_callee_type();
	GDScriptParser::DataType call_type;

	if (!p_call->is_super && callee_type == GDScriptParser::Node::IDENTIFIER) {
		// Call to name directly.
		StringName function_name = p_call->function_name;

		if (function_name == SNAME("Object")) {
			push_error(R"*(Invalid constructor "Object()", use "Object.new()" instead.)*", p_call);
			p_call->type_constraint = call_type;
			return;
		}

		Variant::Type builtin_type = GDScriptParser::get_builtin_type(function_name);
		if (builtin_type < Variant::VARIANT_MAX) {
			// Is a builtin constructor.
			call_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			call_type.kind = GDScriptParser::DataType::BUILTIN;
			call_type.builtin_type = builtin_type;

			// Reference types are not suited for compile-time construction.
			// Because in this case they would be the same reference in all constructed values.
			if (all_is_constant && !Variant::is_type_shared(builtin_type)) {
				// A workaround for GH-89357.
				if (builtin_type == Variant::COLOR && !p_call->arguments.is_empty() && p_call->arguments[0]->reduced_value.get_type() == Variant::STRING) {
					const String code = p_call->arguments[0]->reduced_value;
					if (!Color::html_is_valid(code) && Color::find_named_color(code) == -1) {
						push_error(vformat(R"(Invalid color code "%s".)", code), p_call->arguments[0]);
						p_call->type_constraint = call_type;
						return;
					}
				}

				// Construct here.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Callable::CallError err;
				Variant value;
				Variant::construct(builtin_type, value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						push_error(vformat(R"*(Invalid argument for "%s()" constructor: argument %d should be "%s" but is "%s".)*", Variant::get_type_name(builtin_type), err.argument + 1,
										   Variant::get_type_name(Variant::Type(err.expected)), p_call->arguments[err.argument]->type_constraint.to_string()),
								p_call->arguments[err.argument]);
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD: {
						String signature = Variant::get_type_name(builtin_type) + "(";
						for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
							if (i > 0) {
								signature += ", ";
							}
							signature += p_call->arguments[i]->type_constraint.to_string();
						}
						signature += ")";
						push_error(vformat(R"(No constructor of "%s" matches the signature "%s".)", Variant::get_type_name(builtin_type), signature), p_call->callee);
					} break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" constructor. Received %d but expected %d.)*", Variant::get_type_name(builtin_type), p_call->arguments.size(), err.expected), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" constructor. Received %d but expected %d.)*", Variant::get_type_name(builtin_type), p_call->arguments.size(), err.expected), p_call);
						break;
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				// If there's one argument, try to use copy constructor (those aren't explicitly defined).
				if (p_call->arguments.size() == 1) {
					GDScriptParser::DataType arg_type = p_call->arguments[0]->type_constraint;
					if (arg_type.is_hard_type() && !arg_type.is_variant()) {
						if (arg_type.kind == GDScriptParser::DataType::BUILTIN && arg_type.builtin_type == builtin_type) {
							// Okay.
							p_call->type_constraint = call_type;
							return;
						}
					} else {
#ifdef DEBUG_ENABLED
						mark_node_unsafe(p_call);
						// Constructors support overloads.
						Vector<String> types;
						for (int i = 0; i < Variant::VARIANT_MAX; i++) {
							if (i != builtin_type && Variant::can_convert_strict((Variant::Type)i, builtin_type)) {
								types.push_back(Variant::get_type_name((Variant::Type)i));
							}
						}
						String expected_types = function_name;
						if (types.size() == 1) {
							expected_types += "\" or \"" + types[0];
						} else if (types.size() >= 2) {
							for (int i = 0; i < types.size() - 1; i++) {
								expected_types += "\", \"" + types[i];
							}
							expected_types += "\", or \"" + types[types.size() - 1];
						}
						parser->push_warning(p_call->arguments[0], GDScriptWarning::UNSAFE_CALL_ARGUMENT, "1", "constructor", function_name, expected_types, "Variant");
#endif // DEBUG_ENABLED
						p_call->type_constraint = call_type;
						return;
					}
				}

				List<MethodInfo> constructors;
				Variant::get_constructor_list(builtin_type, &constructors);
				bool match = false;

				for (const MethodInfo &info : constructors) {
					if (p_call->arguments.size() < info.arguments.size() - info.default_arguments.size()) {
						continue;
					}
					if (p_call->arguments.size() > info.arguments.size()) {
						continue;
					}

					bool types_match = true;

					for (uint32_t i = 0; i < p_call->arguments.size(); ++i) {
						GDScriptParser::DataType par_type = type_from_property(info.arguments[i], true, p_call);
						GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;
						if (!is_type_compatible(par_type, arg_type, true)) {
							types_match = false;
							break;
#ifdef DEBUG_ENABLED
						} else {
							if (par_type.builtin_type == Variant::INT && arg_type.builtin_type == Variant::FLOAT && builtin_type != Variant::INT) {
								parser->push_warning(p_call, GDScriptWarning::NARROWING_CONVERSION, function_name);
							}
#endif // DEBUG_ENABLED
						}
					}

					if (types_match) {
						for (uint32_t i = 0; i < p_call->arguments.size(); ++i) {
							GDScriptParser::DataType par_type = type_from_property(info.arguments[i], true, p_call);
							if (p_call->arguments[i]->is_constant) {
								update_const_expression_builtin_type(p_call->arguments[i], par_type, "pass");
							}
#ifdef DEBUG_ENABLED
							if (!(par_type.is_variant() && par_type.is_hard_type())) {
								GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;
								if (arg_type.is_variant() || !arg_type.is_hard_type()) {
									mark_node_unsafe(p_call);
									parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "constructor", function_name, par_type.to_string(), arg_type.to_string_strict());
								}
							}
#endif // DEBUG_ENABLED
						}
						match = true;
						call_type = type_from_property(info.return_val, false, p_call);
						break;
					}
				}

				if (!match) {
					String signature = Variant::get_type_name(builtin_type) + "(";
					for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
						if (i > 0) {
							signature += ", ";
						}
						signature += p_call->arguments[i]->type_constraint.to_string();
					}
					signature += ")";
					push_error(vformat(R"(No constructor of "%s" matches the signature "%s".)", Variant::get_type_name(builtin_type), signature), p_call);
				}
			}

#ifdef DEBUG_ENABLED
			// Consider `Signal(self, "my_signal")` as an implicit use of the signal.
			if (builtin_type == Variant::SIGNAL && p_call->arguments.size() >= 2) {
				const GDScriptParser::ExpressionNode *object_arg = p_call->arguments[0];
				if (object_arg && object_arg->type == GDScriptParser::Node::SELF) {
					const GDScriptParser::ExpressionNode *signal_arg = p_call->arguments[1];
					if (signal_arg && signal_arg->is_constant) {
						const StringName &signal_name = signal_arg->reduced_value;
						if (parser->current_class->has_member(signal_name)) {
							const GDScriptParser::ClassNode::Member &member = parser->current_class->get_member(signal_name);
							if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
								member.signal->usages++;
							}
						}
					}
				}
			}
#endif // DEBUG_ENABLED

			p_call->type_constraint = call_type;
			return;
		} else if (GDScriptUtilityFunctions::function_exists(function_name)) {
			MethodInfo function_info = GDScriptUtilityFunctions::get_function_info(function_name);

			if (!p_is_root && !p_is_await && function_info.return_val.type == Variant::NIL && ((function_info.return_val.usage & PROPERTY_USAGE_NIL_IS_VARIANT) == 0)) {
				push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", function_name), p_call);
			}

			if (all_is_constant && GDScriptUtilityFunctions::is_function_constant(function_name)) {
				// Can call on compilation.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Variant value;
				Callable::CallError err;
				GDScriptUtilityFunctions::get_function(function_name)(&value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						if (value.get_type() == Variant::STRING && !value.operator String().is_empty()) {
							push_error(vformat(R"*(Invalid argument for "%s()" function: %s)*", function_name, value), p_call->arguments[err.argument]);
						} else {
							// Do not use `type_from_property()` for expected type, since utility functions use their own checks.
							push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".)*", function_name, err.argument + 1,
											   Variant::get_type_name((Variant::Type)err.expected), p_call->arguments[err.argument]->type_constraint.to_string()),
									p_call->arguments[err.argument]);
						}
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD:
						push_error(vformat(R"(Invalid call for function "%s".)", function_name), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				validate_call_arg(function_info, p_call);
			}
			p_call->type_constraint = type_from_property(function_info.return_val, false, p_call);
			return;
		} else if (Variant::has_utility_function(function_name)) {
			MethodInfo function_info = info_from_utility_func(function_name);

			if (!p_is_root && !p_is_await && function_info.return_val.type == Variant::NIL && ((function_info.return_val.usage & PROPERTY_USAGE_NIL_IS_VARIANT) == 0)) {
				push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", function_name), p_call);
			}

			if (all_is_constant && Variant::get_utility_function_type(function_name) == Variant::UTILITY_FUNC_TYPE_MATH) {
				// Can call on compilation.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Variant value;
				Callable::CallError err;
				Variant::call_utility_function(function_name, &value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						if (value.get_type() == Variant::STRING && !value.operator String().is_empty()) {
							push_error(vformat(R"*(Invalid argument for "%s()" function: %s)*", function_name, value), p_call->arguments[err.argument]);
						} else {
							// Do not use `type_from_property()` for expected type, since utility functions use their own checks.
							push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".)*", function_name, err.argument + 1,
											   Variant::get_type_name((Variant::Type)err.expected), p_call->arguments[err.argument]->type_constraint.to_string()),
									p_call->arguments[err.argument]);
						}
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD:
						push_error(vformat(R"(Invalid call for function "%s".)", function_name), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				validate_call_arg(function_info, p_call);
			}
			p_call->type_constraint = type_from_property(function_info.return_val, false, p_call);
			return;
		}
	}

	GDScriptParser::DataType base_type;
	call_type.kind = GDScriptParser::DataType::VARIANT;
	bool is_self = false;

	if (p_call->is_super) {
		base_type = parser->current_class->base_type;
		base_type.is_meta_type = false;
		is_self = true;

		if (p_call->callee == nullptr && current_lambda != nullptr) {
			push_error("Cannot use `super()` inside a lambda.", p_call);
		}
	} else if (callee_type == GDScriptParser::Node::IDENTIFIER) {
		base_type = current_impl_self_type.is_set() ? current_impl_self_type : parser->current_class->self_type;
		base_type.is_meta_type = false;
		is_self = true;
	} else if (callee_type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee);
		if (subscript->base == nullptr) {
			// Invalid syntax, error already set on parser.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}
		if (!subscript->is_attribute) {
			// Invalid call. Error already sent in parser.
			// TODO: Could check if Callable here.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}
		if (subscript->attribute == nullptr) {
			// Invalid call. Error already sent in parser.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}

		GDScriptParser::IdentifierNode *base_id = nullptr;
		if (subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
			base_id = static_cast<GDScriptParser::IdentifierNode *>(subscript->base);
		}
		if (base_id && GDScriptParser::get_builtin_type(base_id->name) < Variant::VARIANT_MAX) {
			base_type = make_builtin_meta_type(GDScriptParser::get_builtin_type(base_id->name));
		} else if (subscript->base->type == GDScriptParser::Node::SELF) {
			if (current_impl_self_type.is_set()) {
				base_type = current_impl_self_type;
			} else {
				base_type = type_from_metatype(parser->current_class->self_type);
			}
			base_type.is_meta_type = false;
			is_self = true;
		} else {
			reduce_expression(subscript->base);
			base_type = subscript->base->type_constraint;
		}

#ifdef DEBUG_ENABLED
		warn_confusable_temporary_modification(subscript);
#endif // DEBUG_ENABLED
	} else {
		// Invalid call. Error already sent in parser.
		// TODO: Could check if Callable here too.
		p_call->type_constraint = call_type;
		mark_node_unsafe(p_call);
		return;
	}

	int default_arg_count = 0;
	BitField<MethodFlags> method_flags = {};
	GDScriptParser::DataType return_type;
	List<GDScriptParser::DataType> par_types;

	bool is_constructor = (base_type.is_meta_type || (p_call->callee && p_call->callee->type == GDScriptParser::Node::IDENTIFIER)) && p_call->function_name == SNAME("new");

	if (is_constructor) {
		if (Engine::get_singleton()->has_singleton(base_type.native_type)) {
			push_error(vformat(R"(Cannot construct native class "%s" because it is an engine singleton.)", base_type.native_type), p_call);
			p_call->type_constraint = call_type;
			return;
		}
		if ((base_type.kind == GDScriptParser::DataType::CLASS && base_type.class_type->is_abstract) || (base_type.kind == GDScriptParser::DataType::SCRIPT && base_type.script_type.is_valid() && base_type.script_type->is_abstract())) {
			push_error(vformat(R"(Cannot construct abstract class "%s".)", base_type.to_string()), p_call);
		}
	}

	if (get_function_signature(p_call, is_constructor, base_type, p_call->function_name, return_type, par_types, default_arg_count, method_flags)) {
		p_call->is_static = method_flags.has_flag(METHOD_FLAG_STATIC);

		const GenericMethodInfo* native_generic = nullptr;
		bool script_defines_method = false;

		for (GDScriptParser::ClassNode* script_class = base_type.class_type; script_class != nullptr && !script_defines_method; script_class = script_class->base_type.class_type) {
			script_defines_method = script_class->has_member(p_call->function_name) && script_class->get_member(p_call->function_name).type == GDScriptParser::ClassNode::Member::FUNCTION;
		}

		if (!script_defines_method && base_type.kind == GDScriptParser::DataType::SCRIPT) {
			for (Ref<Script> base_script = base_type.script_type; base_script.is_valid() && !script_defines_method; base_script = base_script->get_base_script()) {
				script_defines_method = base_script->has_method(p_call->function_name);
			}
		}
		
		if (!is_constructor && !script_defines_method && base_type.kind != GDScriptParser::DataType::BUILTIN && base_type.kind != GDScriptParser::DataType::ENUM && base_type.native_type != StringName()) {
			native_generic = GenericMethods::find(base_type.native_type, p_call->function_name);
		}

		p_call->native_generic = native_generic;
		if (native_generic != nullptr) {
			{
				int par_index = 0;
				const int token_count = native_generic->params.size();
				for (List<GDScriptParser::DataType>::Element* E = par_types.front(); E != nullptr; E = E->next(), par_index++) {
					const int user_index = par_index - token_count;
					if (user_index < 0 || user_index >= native_generic->arg_types.size() || native_generic->arg_types[user_index].kind == GenericTypeDesc::UNSET) {
						continue;
					}
					GDScriptParser::DataType generic_par;
					if (!native_generic_type_to_datatype(native_generic->arg_types[user_index], generic_par)) {
						push_error(vformat(R"([Reginleif] Bad native generic descriptor for '%s()' (maybe unknown native class?).)", p_call->function_name), p_call);
						continue;
					}
					E->get() = generic_par;
				}
			}
			for (int i = 0; i < native_generic->params.size() && !par_types.is_empty(); i++) {
				par_types.pop_front();
			}
		}

		if (!deferred_closures.is_empty()) {
			Vector<GDScriptParser::DataType> expected_params;
			for (const GDScriptParser::DataType& par_type : par_types) {
				expected_params.push_back(par_type);
			}
			HashMap<StringName, GDScriptParser::DataType> closure_bindings(base_type.generic_type_bindings);
			for (uint32_t i = 0; i < p_call->arguments.size() && i < (uint32_t)expected_params.size(); i++) {
				if (deferred_closures.has(i)) {
					continue;
				}
				const GDScriptParser::DataType param_type = resolve_generic_type(expected_params[i], closure_bindings);
				if (param_type_still_has_open_generics(param_type)) {
					infer_generic_bindings_from_types(param_type, p_call->arguments[i]->type_constraint, closure_bindings);
				}
			}
			for (uint32_t i : deferred_closures) {
				GDScriptParser::DataType expected;
				if (i < (uint32_t)expected_params.size()) {
					expected = resolve_generic_type(expected_params[i], closure_bindings);
				}
				reduce_with_expected(p_call->arguments[i], expected);
			}
		}

		// If the method is implemented in the class hierarchy, the virtual/abstract flag will not be set for that `MethodInfo` and the search stops there.
		// Virtual/abstract check only possible for super calls because class hierarchy is known. Objects may have scripts attached we don't know of at compile-time.
		if (p_call->is_super) {
			if (method_flags.has_flag(METHOD_FLAG_VIRTUAL)) {
				push_error(vformat(R"*(Cannot call the parent class' virtual function "%s()" because it hasn't been defined.)*", p_call->function_name), p_call);
			} else if (method_flags.has_flag(METHOD_FLAG_VIRTUAL_REQUIRED)) {
				push_error(vformat(R"*(Cannot call the parent class' abstract function "%s()" because it hasn't been defined.)*", p_call->function_name), p_call);
			}
		}

		// If the function requires typed arrays we must make literals be typed.
		for (uint32_t idx = 0; idx < (uint32_t)par_types.size(); idx++) {
			if (idx >= p_call->arguments.size()) {
				break;
			}
			update_collection_literal_element_type(p_call->arguments[idx], par_types.get(idx));
		}
		validate_call_arg(par_types, default_arg_count, method_flags.has_flag(METHOD_FLAG_VARARG), p_call);

		if (base_type.kind == GDScriptParser::DataType::ENUM && base_type.is_meta_type) {
			// Enum type is treated as a dictionary value for function calls.
			base_type.is_meta_type = false;
		}

		if (is_self && static_context && !p_call->is_static) {
			// Get the parent function above any lambda.
			GDScriptParser::FunctionNode *parent_function = parser->current_function;
			while (parent_function && parent_function->source_lambda) {
				parent_function = parent_function->source_lambda->parent_function;
			}

			if (parent_function) {
				push_error(vformat(R"*(Cannot call non-static function "%s()" from the static function "%s()".)*", p_call->function_name, parent_function->identifier->name), p_call);
			} else {
				push_error(vformat(R"*(Cannot call non-static function "%s()" from a static variable initializer.)*", p_call->function_name), p_call);
			}
		} else if (!is_self && base_type.is_meta_type && !p_call->is_static) {
			base_type.is_meta_type = false; // For `to_string()`.
			push_error(vformat(R"*(Cannot call non-static function "%s()" on the class "%s" directly. Make an instance instead.)*", p_call->function_name, base_type.to_string()), p_call);
		} else if (is_self && !p_call->is_static) {
			mark_lambda_use_self();
		}

		if (!p_is_root && !p_is_await && return_type.is_hard_type() && return_type.kind == GDScriptParser::DataType::BUILTIN && return_type.builtin_type == Variant::NIL) {
			push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", p_call->function_name), p_call);
		}

#ifdef DEBUG_ENABLED
		// FIXME: No warning for built-in constructors and utilities due to early return.
		if (p_is_root && return_type.kind != GDScriptParser::DataType::UNRESOLVED && return_type.builtin_type != Variant::NIL &&
				!(p_call->is_super && p_call->function_name == GDScriptLanguage::get_singleton()->strings._init)) {
			parser->push_warning(p_call, GDScriptWarning::RETURN_VALUE_DISCARDED, p_call->function_name);
		}

		if (method_flags.has_flag(METHOD_FLAG_STATIC) && !is_constructor && !base_type.is_meta_type && !is_self) {
			String caller_type = base_type.to_string();

			parser->push_warning(p_call, GDScriptWarning::STATIC_CALLED_ON_INSTANCE, p_call->function_name, caller_type);
		}

		// Consider `emit_signal()`, `connect()`, and `disconnect()` as implicit uses of the signal.
		if (is_self && (p_call->function_name == SNAME("emit_signal") || p_call->function_name == SNAME("connect") || p_call->function_name == SNAME("disconnect")) && !p_call->arguments.is_empty()) {
			const GDScriptParser::ExpressionNode *signal_arg = p_call->arguments[0];
			if (signal_arg && signal_arg->is_constant) {
				const StringName &signal_name = signal_arg->reduced_value;
				if (parser->current_class->has_member(signal_name)) {
					const GDScriptParser::ClassNode::Member &member = parser->current_class->get_member(signal_name);
					if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
						member.signal->usages++;
					}
				}
			}
		}
#endif // DEBUG_ENABLED

		/// [Monarch] Infer generic bindings from call arguments (Stuff.from(3) => T = int resolution chain)
		HashMap<StringName, GDScriptParser::DataType> call_generic_bindings(base_type.generic_type_bindings);

		const StringName member_lookup_name = is_constructor ? GDScriptLanguage::get_singleton()->strings._init : p_call->function_name;

		GDScriptParser::FunctionNode* script_func = nullptr;
		{
			GDScriptParser::ClassNode* base_class = base_type.class_type;
			while (base_class != nullptr) {
				if (base_class->has_member(member_lookup_name)) {
					const GDScriptParser::ClassNode::Member& member = base_class->get_member(member_lookup_name);
					if (!is_constructor && member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
						script_func = member.function;
					}
					break;
				}

				if (base_class->base_type.class_type == nullptr) {
					break;
				}

				HashMap<StringName, GDScriptParser::DataType> next_level_bindings;
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : base_class->base_type.generic_type_bindings) {
					next_level_bindings[E.key] = call_generic_bindings.is_empty() ? 
													E.value : 
													resolve_generic_type(E.value, call_generic_bindings);
				}

				call_generic_bindings = next_level_bindings;
				base_class = base_class->base_type.class_type;
			}
		}

		for (const KeyValue<StringName, GDScriptParser::DataType>& E : call_generic_bindings) {
			ensure_cached_external_parsers_for_datatype(E.value, base_type.class_type, "Trying to resolve generic binding of call", p_call);
		}

		HashMap<StringName, GDScriptParser::DataType> declarer_bindings;
		if (is_constructor) {
			declarer_bindings = call_generic_bindings;
			call_generic_bindings = base_type.generic_type_bindings;
		}

		bool has_turbobrick = p_call->has_explicit_generic_args;

		if (native_generic != nullptr && has_turbobrick) {
			const int native_expected = native_generic->params.size();
			if (p_call->explicit_generic_args.size() != native_expected) {
				push_error(vformat(R"([Reginleif] '%s()' has %d generic parameter(s) but %d were provided.)", p_call->function_name, native_expected, p_call->explicit_generic_args.size()), p_call);
				p_call->type_constraint = call_type;
				return;
			}
			for (int i = 0; i < native_expected; i++) {
				call_generic_bindings[native_generic->params[i]] = type_from_metatype(resolve_datatype(p_call->explicit_generic_args[i]));
			}
		}

		if (has_turbobrick && native_generic == nullptr) {
			const Vector<GDScriptParser::IdentifierNode*>* param_list = nullptr;

			if (script_func != nullptr && script_func->has_generic_parameters()) {
				param_list = &script_func->generic_parameters;
			} else if (base_type.class_type != nullptr && base_type.class_type->has_generic_parameters()) {
				param_list = &base_type.class_type->generic_parameters;
			}

			if (param_list == nullptr) {
				push_error(vformat(
					R"([Reginleif] Generic args provided for '%s()' but the function takes no generic call parameters.)",
					p_call->function_name), p_call);
				p_call->type_constraint = call_type;
				return;
			}

			int expected = param_list->size();
			int got = p_call->explicit_generic_args.size();
			if (got != expected) {
				push_error(vformat(
					R"([Reginleif] '%s()' has %d generic parameter(s) but %d parameters were provided.)",
					p_call->function_name, expected, got), p_call);
				p_call->type_constraint = call_type;
				return;
			}

			const bool is_class_level = script_func == nullptr || !script_func->has_generic_parameters();
			HashMap<StringName, GDScriptParser::DataType> explicit_class_bindings;

			for (int i = 0; i < got; i++) {
				GDScriptParser::DataType arg_type = type_from_metatype(resolve_datatype(p_call->explicit_generic_args[i]));
				const GDScriptParser::IdentifierNode* param = (*param_list)[i];

				if (param->generic_upper_bound != nullptr) {
					GDScriptParser::DataType upper = type_from_metatype(resolve_datatype(param->generic_upper_bound));
					bool upper_unconstrained = upper.is_variant() && upper.trait_bound_names.is_empty();
					if (!upper_unconstrained && !is_type_compatible(upper, arg_type, true, p_call->explicit_generic_args[i])) {
						push_error(vformat(
							R"([Reginleif] Generic call argument '%s' for parameter '%s' violates upper bound '%s'.)",
							arg_type.to_string(), param->name, upper.to_string()),
							p_call->explicit_generic_args[i]);
						p_call->type_constraint = call_type;
						return;
					}
				}

				(is_class_level ? explicit_class_bindings : call_generic_bindings)[param->name] = arg_type;
			}

			if (!explicit_class_bindings.is_empty()) {
				for (KeyValue<StringName, GDScriptParser::DataType>& E : call_generic_bindings) {
					E.value = resolve_generic_type(E.value, explicit_class_bindings);
				}
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : explicit_class_bindings) {
					if (!call_generic_bindings.has(E.key)) {
						call_generic_bindings[E.key] = E.value;
					}
				}
			}
		}



		const bool is_callable_call = base_type.kind == GDScriptParser::DataType::BUILTIN && base_type.builtin_type == Variant::CALLABLE && base_type.has_callable_signature && !base_type.is_meta_type;

		List<GDScriptParser::DataType>::ConstIterator par_itr = par_types.begin();
		for (int i = 0; i < p_call->arguments.size() && i < par_types.size(); ++i, ++par_itr) {
			GDScriptParser::DataType param_type = *par_itr;
			const bool param_needs_generic_validation = !is_callable_call && param_type_still_has_open_generics(param_type);
			const bool param_is_trait_object = param_type.kind == GDScriptParser::DataType::TRAIT_OBJECT;
			
			if (!declarer_bindings.is_empty()) {
				param_type = resolve_generic_type(param_type, declarer_bindings);
			}
			if (!call_generic_bindings.is_empty()) {
				param_type = resolve_generic_type(param_type, call_generic_bindings);
			}

			GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;

			if (is_callable_call && param_type_still_has_open_generics(param_type) && arg_type.is_hard_type() && !arg_type.is_variant() && !is_type_compatible(param_type, arg_type, true, p_call->arguments[i])) {
				push_error(vformat(R"(Invalid argument %d for typed call(): cannot convert from "%s" to "%s".)", i + 1, arg_type.to_string(), param_type.to_string()), p_call->arguments[i]);
				p_call->type_constraint = call_type;
				return;
			}

			if (param_needs_generic_validation && !has_turbobrick) { ///only try to infer if there's no explicit params
				if (!infer_generic_bindings_from_types(param_type, arg_type, call_generic_bindings)) {
					push_error(vformat(
							R"([Reginleif] Conflicting generic type inference for call '%s()'.)",
							p_call->function_name),
							p_call->arguments[i]);
					p_call->type_constraint = call_type;
					return;
				}
				param_type = resolve_generic_type(param_type, call_generic_bindings);
			}

			/// [Monarch] if param_type is now fully concrete (no longer an open generic),
			/// actually validate the argument type, infer_generic_bindings_from_types only
			/// catches inference conflicts, not type mismatches against resolved concrete types
			if ((param_needs_generic_validation || param_is_trait_object) &&
				param_type.kind != GDScriptParser::DataType::GENERIC_TYPE &&
				!param_type_still_has_open_generics(param_type) &&
				!arg_type.is_variant() &&
				arg_type.is_hard_type() &&
				is_object_type_fully_resolved(param_type) &&
				is_object_type_fully_resolved(arg_type)
			) {
				if (!is_type_compatible(param_type, arg_type, true, p_call->arguments[i])) {
					if (!is_type_compatible(arg_type, param_type)) {
						push_error(vformat(
								R"([Reginleif] Invalid argument %d for '%s()': cannot convert from '%s' to '%s'.)",
								i + 1,
								p_call->function_name,
								arg_type.to_string(),
								param_type.to_string()),
								p_call->arguments[i]);
						p_call->type_constraint = call_type;
						return;
#ifdef DEBUG_ENABLED
					} else {
						///Supertypes are FINE for dynamic compliance, but mark unsafe
						mark_node_unsafe(p_call);
						parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, param_type.to_string(), arg_type.to_string_strict());
#endif // DEBUG_ENABLED
					}
				}
			}
		}


		if (native_generic != nullptr) {
			for (int i = 0; i < native_generic->params.size(); i++) {
				const StringName& native_param = native_generic->params[i];
				const GDScriptParser::DataType* native_bound_arg = call_generic_bindings.getptr(native_param);
				if (native_bound_arg == nullptr) {
					push_error(vformat(R"([Reginleif] Could not infer type argument '%s' for '%s()'. Provide it explicitly: %s::Type().)", native_param, p_call->function_name, p_call->function_name), p_call);
					p_call->type_constraint = call_type;
					return;
				}
				if (native_bound_arg->kind == GDScriptParser::DataType::GENERIC_TYPE) {
					continue;
				}
				if (i < native_generic->bounds.size() && native_generic->bounds[i] != StringName() && native_generic->bounds[i] != StringName("Variant")) {
					GDScriptParser::DataType native_upper;
					native_upper.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
					if (ClassDB::class_exists(native_generic->bounds[i])) {
						native_upper.kind = GDScriptParser::DataType::NATIVE;
						native_upper.native_type = native_generic->bounds[i];
					} else if (trait_analyzer != nullptr && (!GDScriptCache::get_global_trait_path(native_generic->bounds[i]).is_empty() || trait_analyzer->get_local_trait(native_generic->bounds[i]).is_valid())) {
						native_upper.kind = GDScriptParser::DataType::TRAIT_OBJECT;
						native_upper.trait_bound_names.push_back(native_generic->bounds[i]);
					} else {
						push_error(vformat(R"([Reginleif] Native generic '%s()' declares bound '%s' for '%s', which is neither a native class nor a known trait.)", p_call->function_name, native_generic->bounds[i], native_param), p_call);
						p_call->type_constraint = call_type;
						return;
					}
					if (!is_type_compatible(native_upper, *native_bound_arg, true, p_call)) {
						push_error(vformat(R"([Reginleif] Type argument '%s' for generic parameter '%s' in '%s()' does not satisfy upper bound '%s'.)", native_bound_arg->to_string(), native_param, p_call->function_name, native_upper.to_string()), p_call);
						p_call->type_constraint = call_type;
						return;
					}
				}
			}
		}

		if (script_func != nullptr) {
			for (const GDScriptParser::IdentifierNode* generic_param : script_func->generic_parameters) {

				if (generic_param == nullptr || generic_param->generic_upper_bound == nullptr) {
					continue;
				}

				const GDScriptParser::DataType* bound_arg = call_generic_bindings.getptr(generic_param->name);

				if (bound_arg == nullptr) {
					continue;
				}

				GDScriptParser::DataType upper_bound_type = type_from_metatype(resolve_datatype(generic_param->generic_upper_bound));

				bool upper_bound_type_unconstrained = upper_bound_type.is_variant() && upper_bound_type.trait_bound_names.is_empty();

				if (!upper_bound_type_unconstrained && !is_type_compatible(upper_bound_type, *bound_arg, true, p_call)) {
					push_error(vformat(
							   R"([Reginleif] Type argument '%s' for generic parameter '%s' in '%s()' does not satisfy upper bound '%s'.)",
							   bound_arg->to_string(),
							   generic_param->name,
							   p_call->function_name,
							   upper_bound_type.to_string()),
							p_call);
					p_call->type_constraint = call_type;
					return;
				}
			}
		}

		if (base_type.class_type != nullptr && base_type.class_type->has_generic_parameters()) {
			for (const GDScriptParser::IdentifierNode* generic_param : base_type.class_type->generic_parameters) {

				if (generic_param == nullptr || generic_param->generic_upper_bound == nullptr) {
					continue;
				}

				const GDScriptParser::DataType* bound_arg = call_generic_bindings.getptr(generic_param->name);

				if (bound_arg == nullptr) {
					continue;
				}

				GDScriptParser::DataType upper_bound_type = type_from_metatype(resolve_datatype(generic_param->generic_upper_bound));

				bool upper_bound_type_unconstrained = upper_bound_type.is_variant() && upper_bound_type.trait_bound_names.is_empty();

				if (!upper_bound_type_unconstrained && !is_type_compatible(upper_bound_type, *bound_arg, true, p_call)) {

				/// if bound_arg is still an open generic, don't reject it outright!! it may have its own upper bound
				/// that already satisfies this constraint!! U: Node passed as T: Node is fine, you just can't prove
				/// it concretely yet. rejecting it here is wrong, instead throw it downstream
				if (bound_arg->kind == GDScriptParser::DataType::GENERIC_TYPE) {
					continue;
				}

					push_error(vformat(
							   R"([Reginleif] Type argument '%s' for class generic parameter '%s' does not satisfy upper bound '%s'.)",
							   bound_arg->to_string(),
							   generic_param->name,
							   upper_bound_type.to_string()),
							p_call);
					p_call->type_constraint = call_type;
					return;
				}
			}
		}


		if (is_constructor && !has_turbobrick && base_type.kind == GDScriptParser::DataType::CLASS && base_type.class_type != nullptr && base_type.class_type->has_generic_parameters() && base_type.generic_type_bindings.is_empty()) {
			HashMap<StringName, GDScriptParser::DataType> expected_bindings;
			if (infer_bindings_from_expected_supertype(base_type.class_type, p_call->expected_constructed_type, expected_bindings)) {
				GDScriptParser::ClassNode* declaring_class = base_type.class_type;
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : expected_bindings) {
					const GDScriptParser::DataType* existing = call_generic_bindings.getptr(E.key);
					if (existing == nullptr || type_contains_class_generic(*existing, declaring_class)) {
						call_generic_bindings[E.key] = E.value;
					}
				}
			}
		}

		if (!has_turbobrick && script_func != nullptr && script_func->has_generic_parameters() && p_call->expected_constructed_type.kind == GDScriptParser::DataType::CLASS) {
			HashMap<StringName, GDScriptParser::DataType> inferred_bindings(call_generic_bindings);
			if (infer_generic_bindings_from_types(return_type, p_call->expected_constructed_type, inferred_bindings)) {
				call_generic_bindings = inferred_bindings;
			}
		}

		p_call->generic_callee = (script_func != nullptr && script_func->has_generic_parameters()) ? script_func : nullptr;
		p_call->generic_new_class = (is_constructor && base_type.kind == GDScriptParser::DataType::CLASS && base_type.class_type != nullptr && base_type.class_type->has_generic_parameters()) ? base_type.class_type : nullptr;

		if (!call_generic_bindings.is_empty()) {
			return_type = resolve_generic_type(return_type, call_generic_bindings);

			p_call->resolved_generic_bindings.clear();
			for (const KeyValue<StringName, GDScriptParser::DataType>& E : call_generic_bindings) {
				p_call->resolved_generic_bindings[E.key] = resolve_generic_type(E.value, call_generic_bindings);
			}
		}

		if (native_generic != nullptr && native_generic->return_type.kind != GenericTypeDesc::UNSET) {
			GDScriptParser::DataType native_ret_desc;
			if (native_generic_type_to_datatype(native_generic->return_type, native_ret_desc)) {
				return_type = resolve_generic_type(native_ret_desc, call_generic_bindings);
				return_type.is_constant = false;
			} else {
				push_error(vformat(R"([Reginleif] Bad native generic return descriptor for '%s()'.)", p_call->function_name), p_call);
			}
		} else if (native_generic != nullptr && native_generic->return_param >= 0 && native_generic->return_param < native_generic->params.size()) {
			if (const GDScriptParser::DataType* native_ret = call_generic_bindings.getptr(native_generic->params[native_generic->return_param])) {
				return_type = *native_ret;
				return_type.is_constant = false;
			}
		}

		call_type = return_type;

		if (is_callable_call && p_call->function_name == SNAME("bind")) {
			const int bound_count = p_call->arguments.size();
			const int param_count = base_type.callable_params.size();
			if (bound_count > param_count) {
				push_error(vformat(R"([Reginleif] Cannot bind %d argument(s) to a typed Callable that only takes %d arguments.)", bound_count, param_count), p_call);
			} else {
				GDScriptParser::DataType bound_type = base_type;
				bound_type.is_constant = false;
				bound_type.callable_params.clear();
				for (int i = 0; i < param_count - bound_count; i++) {
					bound_type.callable_params.push_back(base_type.callable_params[i]);
				}
				for (int i = 0; i < bound_count; i++) {
					const GDScriptParser::DataType& expected = base_type.callable_params[param_count - bound_count + i];
					const GDScriptParser::DataType& actual = p_call->arguments[i]->type_constraint;
					if (actual.is_hard_type() && !actual.is_variant() && !is_type_compatible(expected, actual, true, p_call->arguments[i])) {
						push_error(vformat(R"([Reginleif] Cannot bind a value of type "%s" to a parameter of type "%s".)", actual.to_string(), expected.to_string()), p_call->arguments[i]);
					}
				}
				call_type = bound_type;
			}
		} else if (is_callable_call && p_call->function_name == SNAME("unbind")) {
			GDScriptParser::DataType unbound_type = base_type;
			unbound_type.is_constant = false;
			if (p_call->arguments.size() == 1 && p_call->arguments[0]->is_constant && p_call->arguments[0]->reduced_value.get_type() == Variant::INT && (int64_t)p_call->arguments[0]->reduced_value >= 0) {
				const int64_t unbind_count = p_call->arguments[0]->reduced_value;
				for (int64_t i = 0; i < unbind_count; i++) {
					unbound_type.callable_params.push_back(GDScriptParser::DataType::get_variant_type());
				}
			} else {
				unbound_type.has_callable_signature = false;
				unbound_type.callable_params.clear();
				unbound_type.callable_return.clear();
			}
			call_type = unbound_type;
			
		} else if (is_callable_call && p_call->function_name == SNAME("callv")) {
			call_type = base_type.callable_return[0];
			if (p_call->arguments.size() == 1 && p_call->arguments[0]->type == GDScriptParser::Node::ARRAY) {
				const GDScriptParser::ArrayNode* array = static_cast<const GDScriptParser::ArrayNode*>(p_call->arguments[0]);
				const int param_count = base_type.callable_params.size();
				const int element_count = array->elements.size();
				if (element_count != param_count) {
					push_error(vformat(R"([Reginleif] Typed Callable takes %d argument(s), but the array has %d element(s).)", param_count, element_count), p_call->arguments[0]);
				} else {
					for (int i = 0; i < param_count; i++) {
						const GDScriptParser::DataType& expected = base_type.callable_params[i];
						const GDScriptParser::DataType& actual = array->elements[i]->type_constraint;
						if (actual.is_hard_type() && !actual.is_variant() && !is_type_compatible(expected, actual, true, array->elements[i])) {
							push_error(vformat(R"([Reginleif] Invalid argument %d for typed callv(): cannot convert from "%s" to "%s".)", i + 1, actual.to_string(), expected.to_string()), array->elements[i]);
						}
					}
				}
			}
		}

		if (is_constructor && !call_generic_bindings.is_empty()) {
			{

				///no remap needed, it lives on the class itself. but we still gotta check invariance
				///against any bindings already fixed by the declared type (like Shitbox extends Box[Shit])
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : call_generic_bindings) {
					GDScriptParser::DataType resolved = resolve_generic_type(E.value, call_generic_bindings);
					const GDScriptParser::DataType* already_fixed = base_type.generic_type_bindings.getptr(E.key);
					if (already_fixed != nullptr && !already_fixed->is_variant() &&
						!check_type_compatibility(*already_fixed, resolved, false, p_call, parser->current_class, parser->current_function)) {
						push_error(vformat(
							R"([Reginleif] return type fixes '%s' to '%s' but '%s' is already locked to '%s' by the declared type.)",
							E.key, resolved.to_string(), E.key, already_fixed->to_string()),
							p_call);
						p_call->type_constraint = call_type;
						return;
					}
					call_type.generic_type_bindings[E.key] = resolved;
				}
			}
		}


	} else {
		bool found = false;

		auto apply_method_generics = [&](const Ref<GDScriptTraitSignatureSnapshot>& p_signature, List<GDScriptParser::DataType>& r_par_types, GDScriptParser::DataType& r_return_type) -> bool {
			const int expected = p_signature->generic_names.size();
			const int got = p_call->explicit_generic_args.size();
			if (p_call->has_explicit_generic_args && got != expected) {
				push_error(vformat(R"([Reginleif] '%s()' has %d generic parameter(s) but %d were provided.)", p_call->function_name, expected, got), p_call);
				return false;
			}
			if (expected == 0) {
				return true;
			}

			HashMap<StringName, GDScriptParser::DataType> bindings;
			if (p_call->has_explicit_generic_args) {
				for (int i = 0; i < expected; i++) {
					bindings[p_signature->generic_names[i]] = type_from_metatype(resolve_datatype(p_call->explicit_generic_args[i]));
				}
			} else {
				int i = 0;
				for (const GDScriptParser::DataType& par_type : r_par_types) {
					if (i >= (int)p_call->arguments.size()) {
						break;
					}
					if (!infer_generic_bindings_from_types(par_type, p_call->arguments[i]->type_constraint, bindings)) {
						push_error(vformat(R"([Reginleif] Conflicting generic type inference for call '%s()'.)", p_call->function_name), p_call->arguments[i]);
						return false;
					}
					i++;
				}
			}

			for (int i = 0; i < expected; i++) {
				const StringName& name = p_signature->generic_names[i];
				const GDScriptParser::DataType* bound_arg = bindings.getptr(name);
				if (bound_arg == nullptr) {
					push_error(vformat(R"([Reginleif] Could not infer type argument '%s' for '%s()'. Provide it explicitly: %s::Type().)", name, p_call->function_name, p_call->function_name), p_call);
					return false;
				}
				if (!p_signature->generic_has_bound[i] || bound_arg->kind == GDScriptParser::DataType::GENERIC_TYPE) {
					continue;
				}
				const GDScriptParser::DataType upper = type_from_metatype(resolve_generic_type(p_signature->generic_bounds[i].resolve(parser), bindings));
				const bool unconstrained = upper.kind == GDScriptParser::DataType::VARIANT;
				if (!unconstrained && !is_type_compatible(upper, *bound_arg, true, p_call)) {
					push_error(vformat(R"([Reginleif] Type argument '%s' for generic parameter '%s' in '%s()' does not satisfy upper bound '%s'.)", bound_arg->to_string(), name, p_call->function_name, upper.to_string()), p_call);
					return false;
				}
			}

			for (GDScriptParser::DataType& par_type : r_par_types) {
				par_type = resolve_generic_type(par_type, bindings);
			}
			r_return_type = resolve_generic_type(r_return_type, bindings);
			p_call->impl_generic_names = p_signature->generic_names;
			p_call->resolved_generic_bindings = bindings;
			return true;
		};

		auto note_static_impl_call = [&](const Ref<GDScriptTraitSignatureSnapshot>& p_signature) {
			if (p_signature.is_null() || base_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
				return;
			}
			if (is_self) {
				if (p_signature->is_static) {
					if (current_impl_self_type.is_set()) {
						p_call->static_trait_call = true;
					}
				} else if (static_context) {
					push_error(vformat(R"*([Reginleif] Cannot call non-static trait method "%s()" from a static context.)*", p_call->function_name), p_call);
				}
				return;
			}
			if (base_type.is_meta_type && !p_signature->is_static) {
				push_error(vformat(R"*([Reginleif] Trait method "%s()" is not static: call it on a value, not on the type "%s".)*", p_call->function_name, base_type.to_string()), p_call);
			} else if (!base_type.is_meta_type && p_signature->is_static) {
				push_error(vformat(R"*([Reginleif] Trait method "%s()" is static: call it on the type ("%s.%s()"), not on a value.)*", p_call->function_name, base_type.to_string(), p_call->function_name), p_call);
			} else if (base_type.is_meta_type) {
				p_call->static_trait_call = true;
			}
		};

		Ref<GDScriptTraitSignatureSnapshot> local_impl_signature = trait_analyzer != nullptr ? trait_analyzer->find_impl_method_signature(base_type, p_call->function_name) : Ref<GDScriptTraitSignatureSnapshot>();
		if (local_impl_signature.is_valid()) {
			found = true;
			note_static_impl_call(local_impl_signature);
			List<GDScriptParser::DataType> impl_par_types;
			for (const GDScriptParser::DataType& param_type : local_impl_signature->get_param_types(parser)) {
				impl_par_types.push_back(param_type);
			}
			GDScriptParser::DataType impl_return_type = local_impl_signature->get_return_type(parser);
			if (!apply_method_generics(local_impl_signature, impl_par_types, impl_return_type)) {
				p_call->type_constraint = call_type;
				return;
			}
			validate_call_arg(impl_par_types, local_impl_signature->default_arg_count, local_impl_signature->is_vararg, p_call);
			call_type = impl_return_type;
			if (!p_is_root && !p_is_await && call_type.is_hard_type() && call_type.kind == GDScriptParser::DataType::BUILTIN && call_type.builtin_type == Variant::NIL) {
				push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", p_call->function_name), p_call);
			}
		} else {
			Ref<GDScriptTraitSignatureSnapshot> trait_bound_signature = find_trait_bound_method_signature(base_type, p_call->function_name, trait_analyzer, parser->get_script_path());
			if (trait_bound_signature.is_valid()) {
				found = true;
				if (base_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
					if (base_type.is_meta_type && !trait_bound_signature->is_static) {
						push_error(vformat(R"*([Reginleif] Trait method "%s()" is not static: call it on a value, not on the type parameter "%s".)*", p_call->function_name, base_type.generic_param), p_call);
					} else if (!base_type.is_meta_type && trait_bound_signature->is_static) {
						push_error(vformat(R"*([Reginleif] Trait method "%s()" is static: call it on the type parameter ("%s.%s()"), not on a value.)*", p_call->function_name, base_type.generic_param, p_call->function_name), p_call);
					} else if (base_type.is_meta_type) {
						p_call->static_trait_call = true;
					}
				}
				List<GDScriptParser::DataType> trait_par_types;
				for (const GDScriptParser::DataType& param_type : trait_bound_signature->get_param_types(parser)) {
					trait_par_types.push_back(param_type);
				}
				GDScriptParser::DataType trait_return_type = trait_bound_signature->get_return_type(parser);
				if (!apply_method_generics(trait_bound_signature, trait_par_types, trait_return_type)) {
					p_call->type_constraint = call_type;
					return;
				}
				validate_call_arg(trait_par_types, trait_bound_signature->default_arg_count, trait_bound_signature->is_vararg, p_call);
				call_type = trait_return_type;
				if (!p_is_root && !p_is_await && call_type.is_hard_type() && call_type.kind == GDScriptParser::DataType::BUILTIN && call_type.builtin_type == Variant::NIL) {
					push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", p_call->function_name), p_call);
				}
			}

			GDScriptCache::GlobalImplClaim global_impl_claim;
			if (get_global_impl_method_claim_for_type(base_type, p_call->function_name, &global_impl_claim)) {
				found = true;
				Ref<GDScriptTraitSignatureSnapshot> signature = global_impl_claim.signature;
				Ref<GDScriptTrait> trait_ref;
				if (signature.is_null()) {
					Error trait_err = OK;
					String trait_path = GDScriptCache::get_global_trait_path(global_impl_claim.trait_name);
					if (trait_path.is_empty()) {
						trait_path = global_impl_claim.owning_path;
					}
					trait_ref = GDScriptCache::get_cached_trait(trait_path, global_impl_claim.trait_name, trait_err, parser->get_script_path());
					if (trait_ref.is_valid()) {
						const Ref<GDScriptTraitSignatureSnapshot>* cached_signature = trait_ref->required_signatures.getptr(p_call->function_name);
						if (cached_signature != nullptr) {
							signature = *cached_signature;
						}
					}
				}
				if (signature.is_valid()) {
					note_static_impl_call(signature);
					List<GDScriptParser::DataType> impl_par_types;
					for (const GDScriptParser::DataType& param_type : signature->get_param_types(parser)) {
						impl_par_types.push_back(param_type);
					}
					GDScriptParser::DataType impl_return_type = signature->get_return_type(parser);
					if (!apply_method_generics(signature, impl_par_types, impl_return_type)) {
						p_call->type_constraint = call_type;
						return;
					}
					validate_call_arg(impl_par_types, signature->default_arg_count, signature->is_vararg, p_call);
					call_type = impl_return_type;
					if (!p_is_root && !p_is_await && call_type.is_hard_type() && call_type.kind == GDScriptParser::DataType::BUILTIN && call_type.builtin_type == Variant::NIL) {
						push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", p_call->function_name), p_call);
					}
				} else {
					mark_node_unsafe(p_call);
				}
			}
		}

		// Enums do not have functions other than the built-in dictionary ones.
		if (base_type.kind == GDScriptParser::DataType::ENUM && base_type.is_meta_type && !p_call->static_trait_call) {
			if (base_type.builtin_type == Variant::DICTIONARY) {
				push_error(vformat(R"*(Enums only have Dictionary built-in methods. Function "%s()" does not exist for enum "%s".)*", p_call->function_name, base_type.enum_type), p_call->callee);
			} else {
				push_error(vformat(R"*(The native enum "%s" does not behave like Dictionary and does not have methods of its own.)*", base_type.enum_type), p_call->callee);
			}
		} else if (!found && !p_call->is_super && callee_type != GDScriptParser::Node::NONE) { // Check if the name exists as something else.
			GDScriptParser::IdentifierNode *callee_id;
			if (callee_type == GDScriptParser::Node::IDENTIFIER) {
				callee_id = static_cast<GDScriptParser::IdentifierNode *>(p_call->callee);
			} else {
				// Can only be attribute.
				callee_id = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee)->attribute;
			}
			if (callee_id) {
				reduce_identifier_from_base(callee_id, &base_type);
				const GDScriptParser::DataType &callee_datatype = callee_id->type_constraint;
				if (callee_datatype.is_set() && !callee_datatype.is_variant()) {
					bool is_trait_bound_callable = find_trait_bound_method_signature(base_type, p_call->function_name, trait_analyzer, parser->get_script_path()).is_valid();
					bool is_callable_type = callee_datatype.kind == GDScriptParser::DataType::BUILTIN && callee_datatype.builtin_type == Variant::CALLABLE;
					bool is_impl_callable = is_callable_type && (
							is_trait_bound_callable ||
							(trait_analyzer != nullptr && trait_analyzer->find_impl_method_signature(base_type, p_call->function_name).is_valid()) ||
							has_global_impl_method_claim_for_type(base_type, p_call->function_name));
					found = true;
					if (is_impl_callable) {
						///the subscript reducer thingy exposes trait/impl methods as Callables so member lookup succeeds
						///but direct method-call syntax should still be accepted for type-safe dispatch
					} else if (is_callable_type) {
						push_error(vformat(R"*(Name "%s" is a Callable. You can call it with "%s.call()" instead.)*", p_call->function_name, p_call->function_name), p_call->callee);
					} else {
						push_error(vformat(R"*(Name "%s" called as a function but is a "%s".)*", p_call->function_name, callee_datatype.to_string()), p_call->callee);
					}
#ifdef DEBUG_ENABLED
				} else if (!is_self && !(base_type.is_hard_type() && base_type.kind == GDScriptParser::DataType::BUILTIN)) {
					parser->push_warning(p_call, GDScriptWarning::UNSAFE_METHOD_ACCESS, p_call->function_name, base_type.to_string());
					mark_node_unsafe(p_call);
#endif // DEBUG_ENABLED
				}
			}
		}
		if (!found) {
			if (trait_analyzer != nullptr && trait_analyzer->find_impl_method_signature(base_type, p_call->function_name).is_valid()) {
				found = true;
			} else if (has_global_impl_method_claim_for_type(base_type, p_call->function_name)) {
				found = true;
			} else if (is_self && parser->is_trait_script() && trait_analyzer != nullptr) {
				///no concrete implementer exists yet atp, so check the trait's own methods
				const GDScriptParser::TraitNode* current_trait = parser->get_trait_tree();
				if (current_trait != nullptr && current_trait->identifier != nullptr) {

					Ref<GDScriptTrait> self_trait = trait_analyzer->get_local_trait(current_trait->identifier->name);
					if (self_trait.is_valid() && self_trait->has_method(p_call->function_name)) {
						found = true;
						const Ref<GDScriptTraitSignatureSnapshot>* sig = self_trait->required_signatures.getptr(p_call->function_name);
						if (sig != nullptr && sig->is_valid()) {
							List<GDScriptParser::DataType> par_types;
							for (const GDScriptParser::DataType& pt : (*sig)->get_param_types(parser)) {
								par_types.push_back(pt);
							}
							validate_call_arg(par_types, (*sig)->default_arg_count, (*sig)->is_vararg, p_call);
							call_type = (*sig)->get_return_type(parser);
						}
					}
				}
			}
		}

		if (!found && (is_self || (base_type.is_hard_type() && base_type.kind == GDScriptParser::DataType::BUILTIN))) {
			String base_name = is_self && !p_call->is_super ? "self" : base_type.to_string();
			String enum_hint;
			if (!is_self && base_type.kind == GDScriptParser::DataType::BUILTIN && base_type.builtin_type == Variant::INT) {
				enum_hint = get_enum_impl_hint_for_method(p_call->function_name);
			}
#ifdef SUGGEST_GODOT4_RENAMES
			String rename_hint;
			if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
				const char *renamed_function_name = check_for_renamed_identifier(p_call->function_name, p_call->type);
				if (renamed_function_name) {
					rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", String(renamed_function_name) + "()");
				}
			}
			push_error(vformat(R"*(Function "%s()" not found in base %s.%s)*", p_call->function_name, base_name, rename_hint) + enum_hint, p_call->is_super ? p_call : p_call->callee);
#else
			push_error(vformat(R"*(Function "%s()" not found in base %s.)*", p_call->function_name, base_name) + enum_hint, p_call->is_super ? p_call : p_call->callee);
#endif // SUGGEST_GODOT4_RENAMES
		} else if (!found && (!p_call->is_super && base_type.is_hard_type() && base_type.is_meta_type)) {
			push_error(vformat(R"*(Static function "%s()" not found in base "%s".)*", p_call->function_name, base_type.to_string()), p_call);
		}
	}

	if (call_type.is_coroutine && !p_is_await) {
		if (p_is_root) {
#ifdef DEBUG_ENABLED
			parser->push_warning(p_call, GDScriptWarning::MISSING_AWAIT);
#endif // DEBUG_ENABLED
		} else {
			push_error(vformat(R"*(Function "%s()" is a coroutine, so it must be called with "await".)*", p_call->function_name), p_call);
		}
	}

	for (uint32_t i : deferred_closures) {
		reduce_expression(p_call->arguments[i]);
	}

	// Emit an error if trying to call `self.free()`. While users can easily bypass this error, the risk is high enough to make this a hard error if we can detect it.
	if (p_call->function_name == CoreStringName(free_) && p_call->get_callee_type() == GDScriptParser::Node::SUBSCRIPT) {
		const GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee);
		if (subscript->base && subscript->base->type == GDScriptParser::Node::SELF) {
			push_error(R"*(Calling "self.free()" can lead to bugs and crashes. Consider using "queue_free()" instead.)*", p_call);
		}
	}

	if (!p_call->is_super && p_call->function_name == SNAME("get_parent") && p_call->arguments.is_empty() && base_type.kind == GDScriptParser::DataType::CLASS && base_type.class_type != nullptr && !is_component_class(base_type.class_type)) {
		GDScriptParser::DataType attached;
		if (make_component_host_type(base_type.class_type, attached)) {
			call_type = attached;
		}
	}

	if (!p_call->arguments.is_empty() && !p_call->is_super && (p_call->function_name == SNAME("add_child") || p_call->function_name == SNAME("reparent"))) {
		GDScriptParser::DataType base_type;
		if (is_self && parser->current_class != nullptr) {
			base_type = parser->current_class->self_type;
		} else if (p_call->get_callee_type() == GDScriptParser::Node::SUBSCRIPT) {
			const GDScriptParser::SubscriptNode* subscript = static_cast<GDScriptParser::SubscriptNode*>(p_call->callee);
			if (subscript->base != nullptr) {
				base_type = subscript->base->type_constraint;
			}
		}
		const GDScriptParser::DataType arg_type = p_call->arguments[0]->type_constraint;
		if (p_call->function_name == SNAME("add_child")) {
			check_static_attach(base_type, arg_type, p_call);
		} else {
			check_static_attach(arg_type, base_type, p_call);
		}
	}

	p_call->type_constraint = call_type;
}

void GDScriptAnalyzer::check_static_attach(const GDScriptParser::DataType& p_parent, const GDScriptParser::DataType& p_child, const GDScriptParser::Node* p_error_node) {
	using DataType = GDScriptParser::DataType;

	auto usable = [](const DataType& p_type) {
		return p_type.is_set() && !p_type.is_variant() && !p_type.is_meta_type && (p_type.kind == DataType::CLASS || p_type.kind == DataType::NATIVE);
	};

	if (!usable(p_parent) || !usable(p_child)) {
		return;
	}
	auto native_of = [](const DataType& p_type) -> StringName {
		return p_type.kind == DataType::NATIVE ? p_type.native_type : get_class_native_base(p_type.class_type);
	};

	const StringName parent_native = native_of(p_parent);
	const StringName child_native = native_of(p_child);

	if (child_native != StringName() && ClassDB::is_parent_class(child_native, "Component")) {
		if (parent_native != StringName() && !ClassDB::is_parent_class(parent_native, "Composer") && !ClassDB::is_parent_class("Composer", parent_native)) {
			push_error(vformat(R"([Reginleif] A Component can only be a child of a Composer, but the parent is "%s".)", p_parent.to_string()), p_error_node);
		}
		return;
	}

	if (p_child.kind != DataType::CLASS || p_child.class_type == nullptr) {
		return;
	}

	DataType required;
	if (!make_component_host_type(p_child.class_type, required)) {
		return;
	}

	if (required.kind == DataType::NATIVE || required.kind == DataType::CLASS) {
		DataType required_base = required;
		required_base.trait_bound_names.clear();
		if (!is_type_compatible(required_base, p_parent, false) && !is_type_compatible(p_parent, required_base, false)) {
			push_error(vformat(R"([Reginleif] "%s" can only be attached to "%s", but the parent is "%s".)", p_child.to_string(), required_base.to_string(), p_parent.to_string()), p_error_node);
			return;
		}
	}

	if (!required.trait_bound_names.is_empty()) {
		DataType trait_target;
		trait_target.kind = DataType::TRAIT_OBJECT;
		trait_target.trait_bound_names = required.trait_bound_names;
		if (!is_type_compatible(trait_target, p_parent, false)) {
			push_error(vformat(R"([Reginleif] "%s" needs a parent that implements all of its @attach_to traits, but "%s" does not.)", p_child.to_string(), p_parent.to_string()), p_error_node);
		}
	}
}

void GDScriptAnalyzer::reduce_cast(GDScriptParser::CastNode *p_cast) {
	reduce_expression(p_cast->operand);

	GDScriptParser::DataType cast_type = type_from_metatype(resolve_datatype(p_cast->cast_type));

	if (!cast_type.is_set()) {
		mark_node_unsafe(p_cast);
		return;
	}

	p_cast->type_constraint = cast_type;
	if (p_cast->operand->is_constant) {
		update_const_expression_builtin_type(p_cast->operand, cast_type, "cast", true);
		if (cast_type.is_variant() || p_cast->operand->type_constraint == cast_type) {
			p_cast->is_constant = true;
			p_cast->reduced_value = p_cast->operand->reduced_value;
		}
	}

	// This means casting collection literals works differently than casting collection variables.
	update_collection_literal_element_type(p_cast->operand, cast_type);

	if (!cast_type.is_variant()) {
		GDScriptParser::DataType op_type = p_cast->operand->type_constraint;
		if (op_type.is_variant() || !op_type.is_hard_type()) {
			mark_node_unsafe(p_cast);
#ifdef DEBUG_ENABLED
			parser->push_warning(p_cast, GDScriptWarning::UNSAFE_CAST, cast_type.to_string());
#endif // DEBUG_ENABLED
		} else {
			bool valid = false;
			if (op_type.builtin_type == Variant::INT && cast_type.kind == GDScriptParser::DataType::ENUM) {
				mark_node_unsafe(p_cast);
				valid = true;
			} else if (op_type.kind == GDScriptParser::DataType::ENUM && cast_type.builtin_type == Variant::INT) {
				valid = true;
			} else if (op_type.kind == GDScriptParser::DataType::BUILTIN && cast_type.kind == GDScriptParser::DataType::BUILTIN) {
				valid = Variant::can_convert(op_type.builtin_type, cast_type.builtin_type);
			} else if (op_type.kind != GDScriptParser::DataType::BUILTIN && cast_type.kind != GDScriptParser::DataType::BUILTIN) {
				valid = is_type_compatible(cast_type, op_type) || is_type_compatible(op_type, cast_type);
			}

			if (!valid) {
				push_error(vformat(R"(Invalid cast. Cannot convert from "%s" to "%s".)", op_type.to_string(), cast_type.to_string()), p_cast->cast_type);
			}
		}
	}
}

void GDScriptAnalyzer::reduce_dictionary(GDScriptParser::DictionaryNode *p_dictionary) {
	HashMap<Variant, GDScriptParser::ExpressionNode *, HashMapHasherDefault, StringLikeVariantComparator> elements;

	for (const GDScriptParser::DictionaryNode::Pair &element : p_dictionary->elements) {
		if (p_dictionary->style == GDScriptParser::DictionaryNode::PYTHON_DICT) {
			reduce_expression(element.key);
		}
		reduce_expression(element.value);

		if (element.key->is_constant) {
			if (elements.has(element.key->reduced_value)) {
				push_error(vformat(R"(Key "%s" was already used in this dictionary (at line %d).)", element.key->reduced_value, elements[element.key->reduced_value]->start_line), element.key);
			} else {
				elements[element.key->reduced_value] = element.value;
			}
		}
	}

	// It's dictionary in any case.
	GDScriptParser::DataType dict_type;
	dict_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	dict_type.kind = GDScriptParser::DataType::BUILTIN;
	dict_type.builtin_type = Variant::DICTIONARY;
	dict_type.is_constant = true;

	p_dictionary->type_constraint = dict_type;
}

void GDScriptAnalyzer::reduce_get_node(GDScriptParser::GetNodeNode *p_get_node) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::VARIANT;

	if (!ClassDB::is_parent_class(parser->current_class->base_type.native_type, SNAME("Node"))) {
		push_error(vformat(R"*(Cannot use shorthand "get_node()" notation ("%c") on a class that isn't a node.)*", p_get_node->use_dollar ? '$' : '%'), p_get_node);
		p_get_node->type_constraint = result;
		return;
	}

	if (static_context) {
		push_error(vformat(R"*(Cannot use shorthand "get_node()" notation ("%c") in a static function.)*", p_get_node->use_dollar ? '$' : '%'), p_get_node);
		p_get_node->type_constraint = result;
		return;
	}

	mark_lambda_use_self();

	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::NATIVE;
	result.builtin_type = Variant::OBJECT;
	result.native_type = SNAME("Node");
	p_get_node->type_constraint = result;
}

GDScriptParser::DataType GDScriptAnalyzer::make_global_class_meta_type(const StringName &p_class_name, const GDScriptParser::Node *p_source) const {
	GDScriptParser::DataType type;

	const String path = ScriptServer::get_global_class_path(p_class_name);
	if (path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
		Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(path);
		if (ref.is_null()) {
			push_error(vformat(R"(Could not find script for class "%s".)", p_class_name), p_source);
			type.type_source = GDScriptParser::DataType::UNDETECTED;
			type.kind = GDScriptParser::DataType::VARIANT;
			return type;
		}

		Error err = ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
		if (err) {
			push_error(vformat(R"(Could not resolve class "%s", because of a parser error.)", p_class_name), p_source);
			type.type_source = GDScriptParser::DataType::UNDETECTED;
			type.kind = GDScriptParser::DataType::VARIANT;
			return type;
		}

		return ref->get_parser()->head->self_type;
	} else {
		return make_script_meta_type(ResourceLoader::load(path, "Script"));
	}
}

GDScriptParser::DataType GDScriptAnalyzer::make_callable_type_with_signature(const MethodInfo& p_info, const GDScriptParser::Node* p_source) const {
	GDScriptParser::DataType type = make_callable_type(p_info);

	if (p_info.flags & METHOD_FLAG_VARARG) {
		return type;
	}

	type.has_callable_signature = true;
	type.callable_default_count = p_info.default_arguments.size();
	for (const PropertyInfo& argument : p_info.arguments) {
		GDScriptParser::DataType param_type = type_from_property(argument, true, p_source);
		param_type.is_constant = false;
		type.callable_params.push_back(param_type);
	}

	GDScriptParser::DataType return_type = type_from_property(p_info.return_val, false, p_source);
	return_type.is_constant = false;
	type.callable_return.push_back(return_type);
	return type;
}

Ref<GDScriptParserRef> GDScriptAnalyzer::ensure_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const GDScriptParser::ClassNode *p_from_class, const char *p_context, const GDScriptParser::Node *p_source) {
	// Delicate piece of code that intentionally doesn't use the GDScript cache or `get_depended_parser_for`.
	// Search dependencies for the parser that owns `p_class` and make a cache entry for it.
	// Required for how we store pointers to classes owned by other parser trees and need to call `resolve_class_member` and such on the same parser tree.
	// Since https://github.com/godotengine/godot/pull/94871 there can technically be multiple parsers for the same script in the same parser tree.
	// Even if unlikely, getting the wrong parser could lead to strange undefined behavior without errors.

	if (p_class == nullptr) {
		return nullptr;
	}

	if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = external_class_parser_cache.find(p_class)) {
		return E->value;
	}

	if (parser->has_class(p_class)) {
		return nullptr;
	}

	if (p_from_class == nullptr) {
		p_from_class = parser->head;
	}

	Ref<GDScriptParserRef> parser_ref;

	parser_ref = find_cached_external_parser_for_class(p_class, parser);

	for (const GDScriptParser::ClassNode *look_class = p_from_class; parser_ref.is_null() && look_class != nullptr; look_class = look_class->base_type.class_type) {
		if (parser->has_class(look_class)) {
			parser_ref = find_cached_external_parser_for_class(p_class, parser);
			if (parser_ref.is_valid()) {
				break;
			}
		}

		if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = external_class_parser_cache.find(look_class)) {
			parser_ref = find_cached_external_parser_for_class(p_class, E->value);
			if (parser_ref.is_valid()) {
				break;
			}
		}

		String look_class_script_path = look_class->self_type.script_path;
		if (HashMap<String, Ref<GDScriptParserRef>>::Iterator E = parser->depended_parsers.find(look_class_script_path)) {
			parser_ref = find_cached_external_parser_for_class(p_class, E->value);
			if (parser_ref.is_valid()) {
				break;
			}
		}
	}

	if (parser_ref.is_null()) {
		push_error(vformat(R"(Parser bug (please report): Could not find external parser for class "%s". (%s))", p_class->fqcn, p_context), p_source);
		// A null parser will be inserted into the cache, so this error won't spam for the same class.
		// This is ok, the values of external_class_parser_cache are not assumed to be valid references.
	}

	external_class_parser_cache.insert(p_class, parser_ref);
	return parser_ref;
}

void GDScriptAnalyzer::ensure_cached_external_parsers_for_datatype(const GDScriptParser::DataType& p_type, const GDScriptParser::ClassNode* p_from_class, const char* p_context, const GDScriptParser::Node* p_source, int p_depth) {
	if (p_depth > 64) {
		return;
	}
	if (p_type.class_type != nullptr) {
		ensure_cached_external_parser_for_class(p_type.class_type, p_from_class, p_context, p_source);
	}
	for (int i = 0; i < p_type.get_container_element_type_count(); i++) {
		ensure_cached_external_parsers_for_datatype(p_type.get_container_element_type(i), p_from_class, p_context, p_source, p_depth + 1);
	}
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
		ensure_cached_external_parsers_for_datatype(E.value, p_from_class, p_context, p_source, p_depth + 1);
	}
}

Ref<GDScriptParserRef> GDScriptAnalyzer::find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const Ref<GDScriptParserRef> &p_dependant_parser) {
	if (p_dependant_parser.is_null()) {
		return nullptr;
	}

	if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = p_dependant_parser->get_analyzer()->external_class_parser_cache.find(p_class)) {
		if (E->value.is_valid()) {
			// Silently ensure it's parsed.
			E->value->raise_status(GDScriptParserRef::PARSED);
			if (E->value->get_parser()->has_class(p_class)) {
				return E->value;
			}
		}
	}

	if (p_dependant_parser->get_parser()->has_class(p_class)) {
		return p_dependant_parser;
	}

	// Silently ensure it's parsed.
	p_dependant_parser->raise_status(GDScriptParserRef::PARSED);
	return find_cached_external_parser_for_class(p_class, p_dependant_parser->get_parser());
}

Ref<GDScriptParserRef> GDScriptAnalyzer::find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, GDScriptParser *p_dependant_parser) {
	if (p_dependant_parser == nullptr) {
		return nullptr;
	}

	String script_path = p_class->self_type.script_path;
	if (HashMap<String, Ref<GDScriptParserRef>>::Iterator E = p_dependant_parser->depended_parsers.find(script_path)) {
		if (E->value.is_valid()) {
			// Silently ensure it's parsed.
			E->value->raise_status(GDScriptParserRef::PARSED);
			if (E->value->get_parser()->has_class(p_class)) {
				return E->value;
			}
		}
	}

	return nullptr;
}

Ref<GDScript> GDScriptAnalyzer::get_depended_shallow_script(const String &p_path, Error &r_error) {
	// To keep a local cache of the parser for resolving external nodes later.
	const String path = ResourceUID::ensure_path(p_path);
	parser->get_depended_parser_for(path);
	Ref<GDScript> scr = GDScriptCache::get_shallow_script(path, r_error, parser->script_path);
	return scr;
}

StringName GDScriptAnalyzer::get_class_native_base(const GDScriptParser::ClassNode* p_class) {
	for (const GDScriptParser::ClassNode* c = p_class; c != nullptr;) {
		const GDScriptParser::DataType& parent = c->base_type;
		if (parent.kind == GDScriptParser::DataType::NATIVE) {
			return parent.native_type;
		}
		c = (parent.kind == GDScriptParser::DataType::CLASS) ? parent.class_type : nullptr;
	}
	return StringName();
}

bool GDScriptAnalyzer::is_component_class(const GDScriptParser::ClassNode* p_class) {
	const StringName native = get_class_native_base(p_class);
	return native != StringName() && ClassDB::is_parent_class(native, "Component");
}

bool GDScriptAnalyzer::make_component_host_type(const GDScriptParser::ClassNode* p_class, GDScriptParser::DataType& r_type) {
	GDScriptParser::DataType base;
	Vector<StringName> traits;
	for (const GDScriptParser::ClassNode* c = p_class; c != nullptr;) {
		if (c->attach_to_base.is_set() && !base.is_set()) {
			base = c->attach_to_base;
		}
		for (const StringName& t : c->attach_to_traits) {
			if (!traits.has(t)) {
				traits.push_back(t);
			}
		}
		const GDScriptParser::DataType& parent = c->base_type;
		c = (parent.kind == GDScriptParser::DataType::CLASS) ? parent.class_type : nullptr;
	}
	if (!base.is_set() && traits.is_empty()) {
		return false;
	}
	if (base.is_set()) {
		r_type = base;
	} else {
		r_type = GDScriptParser::DataType();
		r_type.kind = GDScriptParser::DataType::TRAIT_OBJECT;
	}
	r_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	r_type.is_meta_type = false;
	r_type.is_read_only = true;
	r_type.trait_bound_names = traits;
	return true;
}

void GDScriptAnalyzer::reduce_identifier_from_base_set_class(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType p_identifier_datatype) {
	ERR_FAIL_NULL(p_identifier);

	p_identifier->type_constraint = p_identifier_datatype;
	Error err = OK;
	Ref<GDScript> scr = get_depended_shallow_script(p_identifier_datatype.script_path, err);
	if (err) {
		push_error(vformat(R"(Error while getting cache for script "%s".)", p_identifier_datatype.script_path), p_identifier);
		return;
	}
	p_identifier->reduced_value = scr->find_class(p_identifier_datatype.class_type->fqcn);
	p_identifier->is_constant = true;
}

void GDScriptAnalyzer::reduce_identifier_from_base(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType *p_base) {
	if (!p_identifier->type_constraint.has_no_type()) {
		return;
	}

	GDScriptParser::DataType base;
	if (p_base == nullptr) {
		base = type_from_metatype(parser->current_class->self_type);
	} else {
		base = *p_base;
	}

	StringName name = p_identifier->name;

	if (base.kind == GDScriptParser::DataType::ENUM) {
		if (base.is_meta_type) {
			if (base.enum_values.has(name)) {
				p_identifier->type_constraint = type_from_metatype(base);
				p_identifier->is_constant = true;
				p_identifier->reduced_value = base.enum_values[name];
				return;
			}

			// Enum does not have this value, return.
			return;
		} else {
			///hey maybe it's a trait impl method before we start yelling
			GDScriptCache::GlobalImplClaim impl_claim;
			if (get_global_impl_method_claim_for_type(base, name, &impl_claim)) {
				GDScriptParser::DataType callable_type;
				callable_type.kind = GDScriptParser::DataType::BUILTIN;
				callable_type.builtin_type = Variant::CALLABLE;
				callable_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				p_identifier->type_constraint = callable_type;
				return;
			}
			if (trait_analyzer != nullptr) {
				GDScriptParser::FunctionNode* local_impl = trait_analyzer->find_impl_method(base, name);
				if (local_impl != nullptr) {
					GDScriptParser::DataType callable_type;
					callable_type.kind = GDScriptParser::DataType::BUILTIN;
					callable_type.builtin_type = Variant::CALLABLE;
					callable_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
					p_identifier->type_constraint = callable_type;
					return;
				}
			}
			push_error(R"(Cannot get property from enum value.)", p_identifier);
			return;
		}
	}

	if (base.kind == GDScriptParser::DataType::BUILTIN) {
		if (base.is_meta_type) {
			bool valid = false;

			if (Variant::has_constant(base.builtin_type, name)) {
				valid = true;

				const Variant constant_value = Variant::get_constant_value(base.builtin_type, name);

				p_identifier->is_constant = true;
				p_identifier->reduced_value = constant_value;
				p_identifier->type_constraint = type_from_variant(constant_value, p_identifier);
			}

			if (!valid) {
				const StringName enum_name = Variant::get_enum_for_enumeration(base.builtin_type, name);
				if (enum_name != StringName()) {
					valid = true;

					p_identifier->is_constant = true;
					p_identifier->reduced_value = Variant::get_enum_value(base.builtin_type, enum_name, name);
					p_identifier->type_constraint = make_builtin_enum_type(enum_name, base.builtin_type, false);
				}
			}

			if (!valid && Variant::has_enum(base.builtin_type, name)) {
				valid = true;

				p_identifier->type_constraint = make_builtin_enum_type(name, base.builtin_type, true);
			}

			if (!valid && base.is_hard_type()) {
#ifdef SUGGEST_GODOT4_RENAMES
				String rename_hint;
				if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
					const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
					if (renamed_identifier_name) {
						rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
					}
				}
				push_error(vformat(R"(Cannot find member "%s" in base "%s".%s)", name, base.to_string(), rename_hint), p_identifier);
#else
				push_error(vformat(R"(Cannot find member "%s" in base "%s".)", name, base.to_string()), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
			}
		} else {
			switch (base.builtin_type) {
				case Variant::NIL: {
					if (base.is_hard_type()) {
						push_error(vformat(R"(Cannot get property "%s" on a null object.)", name), p_identifier);
					}
					return;
				}
				case Variant::DICTIONARY: {
					GDScriptParser::DataType dummy;
					dummy.kind = GDScriptParser::DataType::VARIANT;
					p_identifier->type_constraint = dummy;
					return;
				}
				default: {
					Callable::CallError temp;
					Variant dummy;
					Variant::construct(base.builtin_type, dummy, nullptr, 0, temp);
					List<PropertyInfo> properties;
					dummy.get_property_list(&properties);
					for (const PropertyInfo &prop : properties) {
						if (prop.name == name) {
							p_identifier->type_constraint = type_from_property(prop, false, p_identifier);
							return;
						}
					}
					if (base.builtin_type == Variant::SIGNAL && base.has_signal_signature && name == SNAME("emit")) {
						GDScriptParser::DataType emit_type = make_callable_type(Variant::get_builtin_method_info(base.builtin_type, name));
						emit_type.has_callable_signature = true;
						emit_type.callable_default_count = 0;
						for (const GDScriptParser::DataType& param_type : base.callable_params) {
							GDScriptParser::DataType callable_param = param_type;
							callable_param.is_constant = false;
							emit_type.callable_params.push_back(callable_param);
						}
						GDScriptParser::DataType emit_return;
						emit_return.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
						emit_return.kind = GDScriptParser::DataType::BUILTIN;
						emit_return.builtin_type = Variant::NIL;
						emit_type.callable_return.push_back(emit_return);
						p_identifier->type_constraint = emit_type;
						return;
					}
					if (base.builtin_type == Variant::CALLABLE && base.has_callable_signature && is_typed_callable_invoke_method(name)) {
						GDScriptParser::DataType invoke_type = make_callable_type(Variant::get_builtin_method_info(base.builtin_type, name));
						invoke_type.has_callable_signature = true;
						invoke_type.callable_default_count = base.callable_default_count;
						for (const GDScriptParser::DataType& param_type : base.callable_params) {
							GDScriptParser::DataType callable_param = param_type;
							callable_param.is_constant = false;
							invoke_type.callable_params.push_back(callable_param);
						}
						GDScriptParser::DataType invoke_return;
						if (typed_callable_invoke_returns_void(name)) {
							invoke_return.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
							invoke_return.kind = GDScriptParser::DataType::BUILTIN;
							invoke_return.builtin_type = Variant::NIL;
						} else {
							invoke_return = base.callable_return[0];
						}
						invoke_type.callable_return.push_back(invoke_return);
						p_identifier->type_constraint = invoke_type;
						return;
					}
					if (Variant::has_builtin_method(base.builtin_type, name)) {
						p_identifier->type_constraint = make_callable_type_with_signature(Variant::get_builtin_method_info(base.builtin_type, name), p_identifier);
						return;
					}

					Ref<GDScriptTraitSignatureSnapshot> impl_signature = trait_analyzer != nullptr ? trait_analyzer->find_impl_method_signature(base, name) : Ref<GDScriptTraitSignatureSnapshot>();
					if (impl_signature.is_valid()) {
						p_identifier->type_constraint = make_callable_type(method_info_from_trait_signature(name, impl_signature));
						return;
					}

					if (has_global_impl_method_claim_for_type(base, name)) {
						MethodInfo method_info;
						method_info.name = name;
						p_identifier->type_constraint = make_callable_type(method_info);
						return;
					}

					if (base.is_hard_type()) {
#ifdef SUGGEST_GODOT4_RENAMES
						String rename_hint;
						if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
							const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
							if (renamed_identifier_name) {
								rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
							}
						}
						push_error(vformat(R"(Cannot find member "%s" in base "%s".%s)", name, base.to_string(), rename_hint), p_identifier);
#else
						push_error(vformat(R"(Cannot find member "%s" in base "%s".)", name, base.to_string()), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
					}
				}
			}
		}
		return;
	}

	GDScriptParser::ClassNode *base_class = base.class_type;
	List<GDScriptParser::ClassNode *> script_classes;
	bool is_base = true;

	if (base_class != nullptr) {
		get_class_node_current_scope_classes(base_class, &script_classes, p_identifier);
	}

	bool is_constructor = base.is_meta_type && p_identifier->name == SNAME("new");

	/// as we walk up from `base_class` up ahead the inheritance tree, `base.generic_type_bindings`
	/// only covers `base_class`'s own params. if a member is found further up the chain, we'll need
	/// bindings stuffed into some record 'per hop' (iteratively) somehow so they can be properly used for static analysis :>
	/// each ancestor's own `base_type.generic_type_bindings` (which may reference the *previous* class's open generics!!) 
	/// gets resolved through the accumulated map so far, so the final map is always expressed in terms of concrete types 
	/// (or the original call-site's open generics, if still unresolved at that level)

	HashMap<StringName, GDScriptParser::DataType> accumulated_bindings;
	accumulated_bindings = base.generic_type_bindings;
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : accumulated_bindings) {
		ensure_cached_external_parsers_for_datatype(E.value, base_class, "Trying to resolve generic binding of base type", p_identifier);
	}

	for (GDScriptParser::ClassNode *script_class : script_classes) {
		if (p_base == nullptr && script_class->identifier && script_class->identifier->name == name) {
			reduce_identifier_from_base_set_class(p_identifier, script_class->self_type);
			if (script_class->outer != nullptr) {
				p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CLASS;
			}
			return;
		}

		if (is_constructor) {
			name = "_init";
		}

		if (script_class->has_member(name)) {
			resolve_class_member(script_class, name, p_identifier);

			GDScriptParser::ClassNode::Member member = script_class->get_member(name);
			switch (member.type) {
				case GDScriptParser::ClassNode::Member::CONSTANT: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.constant->initializer->reduced_value;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					p_identifier->constant_source = member.constant;
					return;
				}

				case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.enum_value.value;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					return;
				}

				case GDScriptParser::ClassNode::Member::ENUM: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.m_enum->dictionary;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					return;
				}

				case GDScriptParser::ClassNode::Member::VARIABLE: {
					if (is_base && (!base.is_meta_type || member.variable->is_static)) {
						p_identifier->type_constraint = member.get_datatype();
						p_identifier->source = member.variable->is_static ? GDScriptParser::IdentifierNode::STATIC_VARIABLE : GDScriptParser::IdentifierNode::MEMBER_VARIABLE;
						p_identifier->variable_source = member.variable;
						member.variable->usages += 1;

						/// [Monarch] Inject generic params with resolved concrete types, stuffed
						/// across the full inheritance chain walked so far
						if (!accumulated_bindings.is_empty()) {
							p_identifier->type_constraint = substitute_once(p_identifier->type_constraint, script_class, accumulated_bindings);
						}

						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::SIGNAL: {
					if (is_base && !base.is_meta_type) {
						p_identifier->type_constraint = member.get_datatype();
						p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_SIGNAL;
						p_identifier->signal_source = member.signal;
						member.signal->usages += 1;
						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::FUNCTION: {
					if (is_base && (!base.is_meta_type || member.function->is_static || is_constructor)) {
						p_identifier->type_constraint = make_function_callable_type(member.function);
						p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_FUNCTION;
						p_identifier->function_source = member.function;
						p_identifier->function_source_is_static = member.function->is_static;

						if (!accumulated_bindings.is_empty()) {
							p_identifier->type_constraint = substitute_once(p_identifier->type_constraint, script_class, accumulated_bindings);
						}
						
						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::CLASS: {
					reduce_identifier_from_base_set_class(p_identifier, member.get_datatype());
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CLASS;
					return;
				}

				default: {
					// Do nothing
				}
			}
		}

		if (is_base) {
			is_base = script_class->base_type.class_type != nullptr;
			if (!is_base && p_base != nullptr) {
				break;
			}

			/// move up ahead one hop! fold `script_class`'s own base_type bindings (superclass's param -> expression, 
			/// possibly containing script_class's open generics) through what we've accumulated so far, so the result 
			/// is always in terms of the ORIGINAL base.

			if (is_base && !script_class->base_type.generic_type_bindings.is_empty()) {
				HashMap<StringName, GDScriptParser::DataType> next_level_bindings;
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : script_class->base_type.generic_type_bindings) {
					next_level_bindings[E.key] = substitute_once(E.value, script_class, accumulated_bindings);
				}
				accumulated_bindings = next_level_bindings;
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : accumulated_bindings) {
					ensure_cached_external_parsers_for_datatype(E.value, base_class, "Trying to resolve generic binding of base type", p_identifier);
				}
			}

		}
	}

	// Check non-GDScript scripts.
	Ref<Script> script_type = base.script_type;

	if (base_class == nullptr && script_type.is_valid()) {
		List<PropertyInfo> property_list;
		script_type->get_script_property_list(&property_list);

		for (const PropertyInfo &property_info : property_list) {
			if (property_info.name != p_identifier->name) {
				continue;
			}

			const GDScriptParser::DataType property_type = GDScriptAnalyzer::type_from_property(property_info, false, p_identifier);

			p_identifier->type_constraint = property_type;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_VARIABLE;
			return;
		}

		MethodInfo method_info = script_type->get_method_info(p_identifier->name);

		if (method_info.name == p_identifier->name) {
			p_identifier->type_constraint = make_callable_type_with_signature(method_info, p_identifier);
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_FUNCTION;
			p_identifier->function_source_is_static = method_info.flags & METHOD_FLAG_STATIC;
			return;
		}

		List<MethodInfo> signal_list;
		script_type->get_script_signal_list(&signal_list);

		for (const MethodInfo &signal_info : signal_list) {
			if (signal_info.name != p_identifier->name) {
				continue;
			}

			GDScriptParser::DataType signal_type = make_signal_type(signal_info);
			apply_signal_signature(&signal_type, signal_info, p_identifier);

			p_identifier->type_constraint = signal_type;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_SIGNAL;
			return;
		}

		HashMap<StringName, Variant> constant_map;
		script_type->get_constants(&constant_map);

		if (constant_map.has(p_identifier->name)) {
			Variant constant = constant_map.get(p_identifier->name);

			p_identifier->type_constraint = make_builtin_meta_type(constant.get_type());
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
			return;
		}
	}

	Ref<GDScriptTraitSignatureSnapshot> trait_bound_signature = find_trait_bound_method_signature(base, name, trait_analyzer, parser->get_script_path());
	if (trait_bound_signature.is_valid()) {
		p_identifier->type_constraint = make_callable_type(method_info_from_trait_signature(name, trait_bound_signature));
		p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
		return;
	}

	Ref<GDScriptTraitSignatureSnapshot> impl_signature = trait_analyzer != nullptr ? trait_analyzer->find_impl_method_signature(base, name) : Ref<GDScriptTraitSignatureSnapshot>();
	if (impl_signature.is_valid()) {
		p_identifier->type_constraint = make_callable_type(method_info_from_trait_signature(name, impl_signature));
		p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
		return;
	}

	if (has_global_impl_method_claim_for_type(base, name)) {
		MethodInfo method_info;
		method_info.name = name;
		p_identifier->type_constraint = make_callable_type(method_info);
		p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
		return;
	}

	// Check native members. No need for native class recursion because Node exposes all Object's properties.
	const StringName &native = base.native_type;

	if (class_exists(native)) {
		if (is_constructor) {
			name = "_init";
		}

		MethodInfo method_info;
		if (ClassDB::has_property(native, name)) {
			StringName getter_name = ClassDB::get_property_getter(native, name);
			const MethodBind *getter = ClassDB::get_method(native, getter_name);
			if (getter != nullptr) {
				bool has_setter = ClassDB::get_property_setter(native, name) != StringName();
				GDScriptParser::DataType ptype = type_from_property(getter->get_return_info(), false, p_identifier);
				ptype.is_read_only = !has_setter;
				if (name == SNAME("host") && ClassDB::is_parent_class(native, "Component") && parser->current_class != nullptr) {
					GDScriptParser::DataType host_type;
					if (make_component_host_type(parser->current_class, host_type)) {
						ptype = host_type;
					}
				}
				p_identifier->type_constraint = ptype;
				p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			}
			return;
		}
		if (ClassDB::get_method_info(native, name, &method_info)) {
			// Method is callable.
			p_identifier->type_constraint = make_callable_type_with_signature(method_info, p_identifier);
			p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			return;
		}
		if (ClassDB::get_signal(native, name, &method_info)) {
			// Signal is a type too.
			p_identifier->type_constraint = make_signal_type(method_info);
			apply_signal_signature(&p_identifier->type_constraint, method_info, p_identifier);
			p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			return;
		}
		if (ClassDB::has_enum(native, name)) {
			p_identifier->type_constraint = make_native_enum_type(name, native);
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
			return;
		}
		bool valid = false;

		int64_t int_constant = ClassDB::get_integer_constant(native, name, &valid);
		if (valid) {
			p_identifier->is_constant = true;
			p_identifier->reduced_value = int_constant;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;

			// Check whether this constant, which exists, belongs to an enum
			StringName enum_name = ClassDB::get_integer_constant_enum(native, name);
			if (enum_name != StringName()) {
				p_identifier->type_constraint = make_native_enum_type(enum_name, native, false);
			} else {
				p_identifier->type_constraint = type_from_variant(int_constant, p_identifier);
			}
		}
	}
}

void GDScriptAnalyzer::reduce_identifier(GDScriptParser::IdentifierNode *p_identifier, bool can_be_builtin) {
	// TODO: This is an opportunity to further infer types.

	// Check if we are inside an enum. This allows enum values to access other elements of the same enum.
	if (current_enum) {
		for (const GDScriptParser::EnumNode::Value &element : current_enum->values) {
			if (element.identifier->name == p_identifier->name) {
				StringName enum_name = current_enum->identifier ? current_enum->identifier->name : UNNAMED_ENUM;
				GDScriptParser::DataType type = make_class_enum_type(enum_name, parser->current_class, parser->script_path, false);
				if (element.parent_enum->identifier) {
					type.enum_type = element.parent_enum->identifier->name;
				}
				p_identifier->type_constraint = type;

				if (element.resolved) {
					p_identifier->is_constant = true;
					p_identifier->reduced_value = element.value;
				} else {
					push_error(R"(Cannot use another enum element before it was declared.)", p_identifier);
				}
				return; // Found anyway.
			}
		}
	}

	bool found_source = false;
	// Check if identifier is local.
	// If that's the case, the declaration already was solved before.
	switch (p_identifier->source) {
		case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
			p_identifier->parameter_source->usages++;

			///use narrows if found
			if (const GDScriptParser::DataType* narrowed = narrowed_types.parameters.getptr(p_identifier->parameter_source)) {
				p_identifier->type_constraint = *narrowed;
				found_source = true;
				break;
			}

			p_identifier->type_constraint = p_identifier->parameter_source->type_constraint;
			found_source = true;
			break;
		case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
			p_identifier->constant_source->usages++;
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
			p_identifier->type_constraint = p_identifier->constant_source->type_constraint;
			p_identifier->is_constant = true;
			// TODO: Constant should have a value on the node itself.
			p_identifier->reduced_value = p_identifier->constant_source->initializer->reduced_value;
			found_source = true;
			break;
		case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
			p_identifier->signal_source->usages++;
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::INHERITED_VARIABLE:
			mark_lambda_use_self();
			break;
		case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
			mark_lambda_use_self();
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
			p_identifier->variable_source->usages++;

			///use narrows if found
			if (const GDScriptParser::DataType* narrowed = narrowed_types.variables.getptr(p_identifier->variable_source)) {
				p_identifier->type_constraint = *narrowed;
				found_source = true;
				break;
			}

			[[fallthrough]];
		case GDScriptParser::IdentifierNode::STATIC_VARIABLE:
			p_identifier->type_constraint = p_identifier->variable_source->type_constraint;
			found_source = true;
#ifdef DEBUG_ENABLED
			if (p_identifier->variable_source && p_identifier->variable_source->assignments == 0 && !(p_identifier->type_constraint.is_hard_type() && p_identifier->type_constraint.kind == GDScriptParser::DataType::BUILTIN)) {
				parser->push_warning(p_identifier, GDScriptWarning::UNASSIGNED_VARIABLE, p_identifier->name);
			}
#endif // DEBUG_ENABLED
			break;
		case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
		
			p_identifier->bind_source->usages++;	
			if (const GDScriptParser::DataType* narrowed = narrowed_types.iterators.getptr(p_identifier->bind_source)) {
				p_identifier->type_constraint = *narrowed;
				found_source = true;
				break;
			}
			
			p_identifier->type_constraint = p_identifier->bind_source->type_constraint;
			found_source = true;
			break;
		case GDScriptParser::IdentifierNode::LOCAL_BIND: {
			GDScriptParser::DataType result = p_identifier->bind_source->type_constraint;
			result.is_constant = true;
			p_identifier->type_constraint = result;
			found_source = true;
			p_identifier->bind_source->usages++;
		} break;
		case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE:
		case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
		case GDScriptParser::IdentifierNode::MEMBER_CLASS:
		case GDScriptParser::IdentifierNode::NATIVE_CLASS:
			break;
	}

#ifdef DEBUG_ENABLED
	if (!found_source && p_identifier->suite != nullptr && p_identifier->suite->has_local(p_identifier->name)) {
		parser->push_warning(p_identifier, GDScriptWarning::CONFUSABLE_LOCAL_USAGE, p_identifier->name);
	}
#endif // DEBUG_ENABLED

	if (!found_source && p_identifier->source == GDScriptParser::IdentifierNode::UNDEFINED_SOURCE) {
		GDScriptParser::DataType generic_type;
		if (parser->current_function != nullptr && parser->current_function->is_generic_parameter(p_identifier)) {
			generic_type.kind = GDScriptParser::DataType::GENERIC_TYPE;
			generic_type.generic_owner_function = parser->current_function;
		} else if (parser->current_class != nullptr && parser->current_class->is_generic_parameter(p_identifier)) {
			generic_type.kind = GDScriptParser::DataType::GENERIC_TYPE;
			generic_type.generic_owner_class = parser->current_class;
		}
		if (generic_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
			generic_type.generic_param = p_identifier->name;
			generic_type.is_meta_type = true;
			generic_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			p_identifier->type_constraint = generic_type;
			return;
		}
	}

	// Not a local, so check members.

	if (!found_source) {
		reduce_identifier_from_base(p_identifier);
		if (p_identifier->source != GDScriptParser::IdentifierNode::UNDEFINED_SOURCE || p_identifier->type_constraint.is_set()) {
			// Found.
			found_source = true;
		}
	}

	if (found_source) {
		const bool source_is_instance_variable = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_VARIABLE || p_identifier->source == GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
		const bool source_is_instance_function = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_FUNCTION && !p_identifier->function_source_is_static;
		const bool source_is_signal = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_SIGNAL;

		if (static_context && (source_is_instance_variable || source_is_instance_function || source_is_signal)) {
			// Get the parent function above any lambda.
			GDScriptParser::FunctionNode *parent_function = parser->current_function;
			while (parent_function && parent_function->source_lambda) {
				parent_function = parent_function->source_lambda->parent_function;
			}

			String source_type;
			if (source_is_instance_variable) {
				source_type = "non-static variable";
			} else if (source_is_instance_function) {
				source_type = "non-static function";
			} else { // source_is_signal
				source_type = "signal";
			}

			if (parent_function) {
				push_error(vformat(R"*(Cannot access %s "%s" from the static function "%s()".)*", source_type, p_identifier->name, parent_function->identifier->name), p_identifier);
			} else {
				push_error(vformat(R"*(Cannot access %s "%s" from a static variable initializer.)*", source_type, p_identifier->name), p_identifier);
			}
		}

		if (current_lambda != nullptr) {
			// If the identifier is a member variable (including the native class properties), member function, or a signal,
			// we consider the lambda to be using `self`, so we keep a reference to the current instance.
			if (source_is_instance_variable || source_is_instance_function || source_is_signal) {
				mark_lambda_use_self();
				return; // No need to capture.
			}

			switch (p_identifier->source) {
				case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
				case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
				case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
				case GDScriptParser::IdentifierNode::LOCAL_BIND:
					break; // Need to capture.
				case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE: // A global.
				case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
				case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
				case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
				case GDScriptParser::IdentifierNode::MEMBER_CLASS:
				case GDScriptParser::IdentifierNode::INHERITED_VARIABLE:
				case GDScriptParser::IdentifierNode::STATIC_VARIABLE:
				case GDScriptParser::IdentifierNode::NATIVE_CLASS:
					return; // No need to capture.
			}

			GDScriptParser::FunctionNode *function_test = current_lambda->function;
			// Make sure we aren't capturing variable in the same lambda.
			// This also add captures for nested lambdas.
			while (function_test != nullptr && function_test != p_identifier->source_function && function_test->source_lambda != nullptr && !function_test->source_lambda->captures_indices.has(p_identifier->name)) {
				function_test->source_lambda->captures_indices[p_identifier->name] = function_test->source_lambda->captures.size();
				function_test->source_lambda->captures.push_back(p_identifier);
				function_test = function_test->source_lambda->parent_function;
			}
		}

		return;
	}

	StringName name = p_identifier->name;
	p_identifier->source = GDScriptParser::IdentifierNode::UNDEFINED_SOURCE;

	// Not a local or a member, so check globals.

	Variant::Type builtin_type = GDScriptParser::get_builtin_type(name);
	if (builtin_type < Variant::VARIANT_MAX) {
		if (can_be_builtin) {
			p_identifier->type_constraint = make_builtin_meta_type(builtin_type);
			return;
		} else {
			push_error(R"(Builtin type cannot be used as a name on its own.)", p_identifier);
		}
	}

	if (class_exists(name)) {
		p_identifier->source = GDScriptParser::IdentifierNode::NATIVE_CLASS;
		p_identifier->type_constraint = make_native_meta_type(name);
		return;
	}

	if (ScriptServer::is_global_class(name)) {
		p_identifier->type_constraint = make_global_class_meta_type(name, p_identifier);
		return;
	}

	// Try singletons.
	// Do this before globals because this might be a singleton loading another one before it's compiled.
	if (ProjectSettings::get_singleton()->has_autoload(name)) {
		const ProjectSettings::AutoloadInfo &autoload = ProjectSettings::get_singleton()->get_autoload(name);
		if (autoload.is_singleton) {
			// Singleton exists, so it's at least a Node.
			GDScriptParser::DataType result;
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.kind = GDScriptParser::DataType::NATIVE;
			result.builtin_type = Variant::OBJECT;
			result.native_type = SNAME("Node");
			if (ResourceLoader::get_resource_type(autoload.path) == "GDScript") {
				Ref<GDScriptParserRef> single_parser = parser->get_depended_parser_for(autoload.path);
				if (single_parser.is_valid()) {
					Error err = single_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
					if (err == OK) {
						result = type_from_metatype(single_parser->get_parser()->head->self_type);
					}
				}
			} else if (ResourceLoader::get_resource_type(autoload.path) == "PackedScene") {
				if (GDScriptLanguage::get_singleton()->has_any_global_constant(name)) {
					Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(name);
					Node *node = Object::cast_to<Node>(constant);
					if (node != nullptr) {
						Ref<GDScript> scr = node->get_script();
						if (scr.is_valid()) {
							Ref<GDScriptParserRef> single_parser = parser->get_depended_parser_for(scr->get_script_path());
							if (single_parser.is_valid()) {
								Error err = single_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
								if (err == OK) {
									result = type_from_metatype(single_parser->get_parser()->head->self_type);
								}
							}
						}
					}
				}
			}
			result.is_constant = true;
			p_identifier->type_constraint = result;
			return;
		}
	}

	if (CoreConstants::is_global_constant(name)) {
		int index = CoreConstants::get_global_constant_index(name);
		StringName enum_name = CoreConstants::get_global_constant_enum(index);
		int64_t value = CoreConstants::get_global_constant_value(index);
		if (enum_name != StringName()) {
			p_identifier->type_constraint = make_global_enum_type(enum_name, StringName(), false);
		} else {
			p_identifier->type_constraint = type_from_variant(value, p_identifier);
		}
		p_identifier->is_constant = true;
		p_identifier->reduced_value = value;
		return;
	}

	if (GDScriptLanguage::get_singleton()->has_any_global_constant(name)) {
		Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(name);
		p_identifier->type_constraint = type_from_variant(constant, p_identifier);
		p_identifier->is_constant = true;
		p_identifier->reduced_value = constant;
		return;
	}

	if (CoreConstants::is_global_enum(name)) {
		p_identifier->type_constraint = make_global_enum_type(name, StringName(), true);
		if (!can_be_builtin) {
			push_error(vformat(R"(Global enum "%s" cannot be used on its own.)", name), p_identifier);
		}
		return;
	}

	if (Variant::has_utility_function(name) || GDScriptUtilityFunctions::function_exists(name)) {
		p_identifier->is_constant = true;
		p_identifier->reduced_value = Callable(memnew(GDScriptUtilityCallable(name)));
		MethodInfo method_info;
		if (GDScriptUtilityFunctions::function_exists(name)) {
			method_info = GDScriptUtilityFunctions::get_function_info(name);
		} else {
			method_info = Variant::get_utility_function_info(name);
		}
		p_identifier->type_constraint = make_callable_type(method_info);
		return;
	}

	// Allow "Variant" here since it might be used for nested enums.
	if (can_be_builtin && name == SNAME("Variant")) {
		GDScriptParser::DataType variant;
		variant.kind = GDScriptParser::DataType::VARIANT;
		variant.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		variant.is_meta_type = true;
		variant.is_pseudo_type = true;
		p_identifier->type_constraint = variant;
		return;
	}

	// Not found.
#ifdef SUGGEST_GODOT4_RENAMES
	String rename_hint;
	if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
		const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
		if (renamed_identifier_name) {
			rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
		}
	}
	push_error(vformat(R"(Identifier "%s" not declared in the current scope.%s)", name, rename_hint), p_identifier);
#else
	push_error(vformat(R"(Identifier "%s" not declared in the current scope.)", name), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
	GDScriptParser::DataType dummy;
	dummy.kind = GDScriptParser::DataType::VARIANT;
	p_identifier->type_constraint = dummy; // Just so type is set to something.
}

void GDScriptAnalyzer::reduce_with_expected(GDScriptParser::ExpressionNode* p_expression, const GDScriptParser::DataType& p_expected) {
	if (p_expression != nullptr && p_expression->type == GDScriptParser::Node::CALL) {
		static_cast<GDScriptParser::CallNode*>(p_expression)->expected_constructed_type = p_expected;
	}
	if (is_closure_node(p_expression)) {
		expected_closure_type = p_expected;
	}
	reduce_expression(p_expression);
	expected_closure_type = GDScriptParser::DataType();
}

void GDScriptAnalyzer::apply_signal_signature(GDScriptParser::DataType* r_type, const MethodInfo& p_info, const GDScriptParser::Node* p_source) const {
	r_type->has_signal_signature = true;
	r_type->callable_params.clear();
	for (const PropertyInfo& argument : p_info.arguments) {
		GDScriptParser::DataType param_type = type_from_property(argument, true, p_source);
		param_type.is_constant = false;
		r_type->callable_params.push_back(param_type);
	}
}

bool GDScriptAnalyzer::is_rigid_generic(const GDScriptParser::DataType* p_type) const {
	if (p_type->kind != GDScriptParser::DataType::GENERIC_TYPE) {
		return false;
	}
	if (p_type->generic_owner_class != nullptr && p_type->generic_owner_class == parser->current_class) {
		return true;
	}
	if (p_type->generic_owner_function != nullptr) {
		if (p_type->generic_owner_function == parser->current_function) {
			return true;
		}
		for (const GDScriptParser::LambdaNode* lambda = current_lambda; lambda != nullptr; lambda = lambda->parent_lambda) {
			if (lambda->parent_function == p_type->generic_owner_function) {
				return true;
			}
		}
	}
	return false;
}

bool GDScriptAnalyzer::has_foreign_open_generics(const GDScriptParser::DataType* p_type) const {
	if (p_type->has_callable_signature) {
		for (int i = 0; i < p_type->callable_params.size(); i++) {
			if (has_foreign_open_generics(&p_type->callable_params[i])) {
				return true;
			}
		}
		if (!p_type->callable_return.is_empty() && has_foreign_open_generics(&p_type->callable_return[0])) {
			return true;
		}
	}
	if (p_type->kind == GDScriptParser::DataType::GENERIC_TYPE) {
		if (!p_type->trait_bound_names.is_empty()) {
			return false;
		}
		return !is_rigid_generic(p_type);
	}
	for (int i = 0; i < p_type->container_element_types.size(); i++) {
		if (has_foreign_open_generics(&p_type->container_element_types[i])) {
			return true;
		}
	}
	for (HashMap<StringName, GDScriptParser::DataType>::ConstIterator it = p_type->generic_type_bindings.begin(); it != p_type->generic_type_bindings.end(); ++it) {
		if (has_foreign_open_generics(&it->value)) {
			return true;
		}
	}
	return false;
}

void GDScriptAnalyzer::apply_expected_closure_type(GDScriptParser::LambdaNode* p_lambda, const GDScriptParser::DataType& p_expected) {
	GDScriptParser::FunctionNode* function = p_lambda->function;
	if (!p_expected.is_set() || p_expected.kind != GDScriptParser::DataType::BUILTIN || p_expected.builtin_type != Variant::CALLABLE || !p_expected.has_callable_signature) {
		return;
	}
	if (function->parameters.size() != (uint32_t)p_expected.callable_params.size()) {
		push_error(vformat(R"([Reginleif] Closure takes %d parameter(s), but "%s" expects %d.)", (int)function->parameters.size(), p_expected.to_string(), (int)p_expected.callable_params.size()), p_lambda);
		return;
	}
	for (uint32_t i = 0; i < function->parameters.size(); i++) {
		GDScriptParser::ParameterNode* param = function->parameters[i];
		const GDScriptParser::DataType& expected_param = p_expected.callable_params[i];
		if (has_foreign_open_generics(&expected_param)) {
			continue;
		}
		if (param->datatype_specifier != nullptr) {
			if (expected_param.is_hard_type() && !expected_param.is_variant() && !is_type_compatible(param->type_constraint, expected_param, true, param)) {
				push_error(vformat(R"([Reginleif] Closure parameter "%s" of type "%s" cannot accept "%s".)", param->identifier->name, param->type_constraint.to_string(), expected_param.to_string()), param);
			}
			continue;
		}
		GDScriptParser::DataType inferred = expected_param;
		inferred.is_constant = false;
		inferred.is_read_only = false;
		if (!inferred.is_hard_type()) {
			inferred.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
		}
		param->type_constraint = inferred;
	}
	if (function->return_type == nullptr) {
		const GDScriptParser::DataType& expected_return = p_expected.callable_return[0];
		const bool returns_void = expected_return.kind == GDScriptParser::DataType::BUILTIN && expected_return.builtin_type == Variant::NIL;
		if (expected_return.is_hard_type() && !expected_return.is_variant() && !returns_void && !has_foreign_open_generics(&expected_return)) {
			function->return_type_constraint = expected_return;
		}
	}
}

GDScriptParser::DataType GDScriptAnalyzer::make_closure_signature_type(GDScriptParser::LambdaNode* p_lambda) {
	const GDScriptParser::FunctionNode* function = p_lambda->function;
	GDScriptParser::DataType type = p_lambda->type_constraint;
	type.has_callable_signature = true;
	type.callable_params.clear();
	type.callable_return.clear();

	for (uint32_t i = p_lambda->captures.size(); i < function->parameters.size(); i++) {
		GDScriptParser::DataType param_type = function->parameters[i]->type_constraint;
		if (!param_type.is_set() || param_type.has_no_type()) {
			param_type = GDScriptParser::DataType::get_variant_type();
		}
		param_type.is_constant = false;
		type.callable_params.push_back(param_type);
	}

	GDScriptParser::DataType return_type = function->return_type_constraint;
	if (function->return_type == nullptr && !function->body->has_return) {
		return_type = GDScriptParser::DataType();
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		return_type.kind = GDScriptParser::DataType::BUILTIN;
		return_type.builtin_type = Variant::NIL;
	} else if (!return_type.is_set() || return_type.has_no_type() || return_type.is_variant()) {
		return_type = GDScriptParser::DataType::get_variant_type();
	} else if (!return_type.is_hard_type()) {
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	}
	return_type.is_constant = false;
	type.callable_return.push_back(return_type);
	return type;
}

void GDScriptAnalyzer::reduce_lambda(GDScriptParser::LambdaNode *p_lambda) {
	const GDScriptParser::DataType expected = expected_closure_type;
	expected_closure_type = GDScriptParser::DataType();

	// Lambda is always a Callable.
	GDScriptParser::DataType lambda_type;
	lambda_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	lambda_type.kind = GDScriptParser::DataType::BUILTIN;
	lambda_type.builtin_type = Variant::CALLABLE;
	p_lambda->type_constraint = lambda_type;

	if (p_lambda->function == nullptr) {
		return;
	}

	GDScriptParser::LambdaNode *previous_lambda = current_lambda;
	current_lambda = p_lambda;
	resolve_function_signature(p_lambda->function, p_lambda, true);
	current_lambda = previous_lambda;

	if (p_lambda->function->is_closure) {
		apply_expected_closure_type(p_lambda, expected);
	}

	if (!p_lambda->function->is_closure && !p_lambda->function->is_vararg()) {
		bool has_default_parameter = false;
		for (const GDScriptParser::ParameterNode* parameter : p_lambda->function->parameters) {
			if (parameter->initializer != nullptr) {
				has_default_parameter = true;
				break;
			}
		}
		if (!has_default_parameter) {
			GDScriptParser::DataType lambda_signature_type = p_lambda->type_constraint;
			lambda_signature_type.has_callable_signature = true;
			lambda_signature_type.callable_params.clear();
			lambda_signature_type.callable_return.clear();
			for (const GDScriptParser::ParameterNode* parameter : p_lambda->function->parameters) {
				GDScriptParser::DataType param_type = parameter->type_constraint;
				if (!param_type.is_set() || param_type.has_no_type()) {
					param_type = GDScriptParser::DataType::get_variant_type();
				}
				param_type.is_constant = false;
				lambda_signature_type.callable_params.push_back(param_type);
			}
			GDScriptParser::DataType lambda_return_type = GDScriptParser::DataType::get_variant_type();
			if (p_lambda->function->return_type != nullptr && p_lambda->function->return_type_constraint.is_set()) {
				lambda_return_type = p_lambda->function->return_type_constraint;
			}
			lambda_return_type.is_constant = false;
			lambda_signature_type.callable_return.push_back(lambda_return_type);
			p_lambda->type_constraint = lambda_signature_type;
		}
	}

	pending_body_resolution_lambdas.push_back(p_lambda);

	if (p_lambda->function->is_closure) {
		resolve_pending_lambda_bodies();
		p_lambda->type_constraint = make_closure_signature_type(p_lambda);
	}
}

void GDScriptAnalyzer::reduce_literal(GDScriptParser::LiteralNode *p_literal) {
	p_literal->reduced_value = p_literal->value;
	p_literal->is_constant = true;

	p_literal->type_constraint = type_from_variant(p_literal->reduced_value, p_literal);
}

void GDScriptAnalyzer::reduce_preload(GDScriptParser::PreloadNode *p_preload) {
	if (!p_preload->path) {
		return;
	}

	reduce_expression(p_preload->path);

	if (!p_preload->path->is_constant) {
		push_error("Preloaded path must be a constant string.", p_preload->path);
		return;
	}

	if (!Variant::can_convert_strict(p_preload->path->reduced_value.get_type(), Variant::STRING)) {
		push_error("Preloaded path must be a constant string.", p_preload->path);
	} else {
		p_preload->resolved_path = p_preload->path->reduced_value;
		// TODO: Save this as script dependency.
		if (p_preload->resolved_path.is_relative_path()) {
			p_preload->resolved_path = parser->script_path.get_base_dir().path_join(p_preload->resolved_path);
		}
		p_preload->resolved_path = p_preload->resolved_path.simplify_path();
		if (!ResourceLoader::exists(p_preload->resolved_path)) {
			Ref<FileAccess> file_check = FileAccess::create(FileAccess::ACCESS_RESOURCES);

			if (file_check->file_exists(p_preload->resolved_path)) {
				push_error(vformat(R"(Preload file "%s" has no resource loaders (unrecognized file extension).)", p_preload->resolved_path), p_preload->path);
			} else {
				push_error(vformat(R"(Preload file "%s" does not exist.)", p_preload->resolved_path), p_preload->path);
			}
		} else {
			// TODO: Don't load if validating: use completion cache.

			// Must load GDScript separately to permit cyclic references
			// as ResourceLoader::load() detects and rejects those.
			const String &res_type = ResourceLoader::get_resource_type(p_preload->resolved_path);
			if (res_type == "GDScript") {
				Error err = OK;
				Ref<GDScript> res = get_depended_shallow_script(p_preload->resolved_path, err);
				p_preload->resource = res;
				if (err != OK) {
					push_error(vformat(R"(Could not preload resource script "%s".)", p_preload->resolved_path), p_preload->path);
				}
			} else {
				Error err = OK;
				p_preload->resource = ResourceLoader::load(p_preload->resolved_path, res_type, ResourceFormatLoader::CACHE_MODE_REUSE, &err);
				if (err == ERR_BUSY) {
					p_preload->resource = ResourceLoader::ensure_resource_ref_override_for_outer_load(p_preload->resolved_path, res_type);
				}
				if (p_preload->resource.is_null()) {
					push_error(vformat(R"(Could not preload resource file "%s".)", p_preload->resolved_path), p_preload->path);
				}
			}
		}
	}

	p_preload->is_constant = true;
	p_preload->reduced_value = p_preload->resource;
	p_preload->type_constraint = type_from_variant(p_preload->reduced_value, p_preload);

	// TODO: Not sure if this is necessary anymore.
	// 'type_from_variant()' should call 'resolve_class_inheritance()' which would call 'ensure_cached_external_parser_for_class()'
	// Better safe than sorry.
	ensure_cached_external_parser_for_class(p_preload->type_constraint.class_type, nullptr, "Trying to resolve preload", p_preload);
}

void GDScriptAnalyzer::reduce_self(GDScriptParser::SelfNode *p_self) {
	p_self->is_constant = false;
	if (current_impl_self_type.is_set()) {
		p_self->type_constraint = current_impl_self_type;
	} else {
		p_self->type_constraint = type_from_metatype(parser->current_class->self_type);
	}
	mark_lambda_use_self();
}

void GDScriptAnalyzer::reduce_subscript(GDScriptParser::SubscriptNode *p_subscript, bool p_can_be_pseudo_type) {
	if (p_subscript->base == nullptr) {
		return;
	}
	if (p_subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
		reduce_identifier(static_cast<GDScriptParser::IdentifierNode *>(p_subscript->base), true);
	} else if (p_subscript->base->type == GDScriptParser::Node::SUBSCRIPT) {
		reduce_subscript(static_cast<GDScriptParser::SubscriptNode *>(p_subscript->base), true);
	} else {
		reduce_expression(p_subscript->base);
	}

	GDScriptParser::DataType result_type;

	if (p_subscript->is_attribute) {
		if (p_subscript->attribute == nullptr) {
			return;
		}

		GDScriptParser::DataType base_type = p_subscript->base->type_constraint;
		bool valid = false;

		// If the base is a metatype, use the analyzer instead.
		if (p_subscript->base->is_constant && !base_type.is_meta_type) {
			// GH-92534. If the base is a GDScript, use the analyzer instead.
			bool base_is_gdscript = false;
			if (p_subscript->base->reduced_value.get_type() == Variant::OBJECT) {
				Ref<GDScript> gdscript = Object::cast_to<GDScript>(p_subscript->base->reduced_value.get_validated_object());
				if (gdscript.is_valid()) {
					base_is_gdscript = true;
					// Makes a metatype from a constant GDScript, since `base_type` is not a metatype.
					GDScriptParser::DataType base_type_meta = type_from_variant(gdscript, p_subscript);
					// First try to reduce the attribute from the metatype.
					reduce_identifier_from_base(p_subscript->attribute, &base_type_meta);
					GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
					if (attr_type.is_set()) {
						valid = !attr_type.is_pseudo_type || p_can_be_pseudo_type;
						result_type = attr_type;
						p_subscript->is_constant = p_subscript->attribute->is_constant;
						p_subscript->reduced_value = p_subscript->attribute->reduced_value;
					}
					if (!valid) {
						// If unsuccessful, reset and return to the normal route.
						p_subscript->attribute->type_constraint = GDScriptParser::DataType();
					}
				}
			}
			if (!base_is_gdscript) {
				// Just try to get it.
				Variant value = p_subscript->base->reduced_value.get_named(p_subscript->attribute->name, valid);
				if (valid) {
					p_subscript->is_constant = true;
					p_subscript->reduced_value = value;
					result_type = type_from_variant(value, p_subscript);
				}
			}
		}

		if (valid) {
			// Do nothing.
		} else if ((base_type.is_variant() && base_type.kind != GDScriptParser::DataType::TRAIT_OBJECT) || !base_type.is_hard_type()) {
			valid = !base_type.is_pseudo_type || p_can_be_pseudo_type;
			result_type.kind = GDScriptParser::DataType::VARIANT;
			if (base_type.is_variant() && base_type.is_hard_type() && base_type.is_meta_type && base_type.is_pseudo_type) {
				// Special case: it may be a global enum with pseudo base (e.g. Variant.Type).
				String enum_name;
				if (p_subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
					enum_name = String(static_cast<GDScriptParser::IdentifierNode *>(p_subscript->base)->name) + ENUM_SEPARATOR + String(p_subscript->attribute->name);
				}
				if (CoreConstants::is_global_enum(enum_name)) {
					result_type = make_global_enum_type(enum_name, StringName());
				} else {
					valid = false;
					mark_node_unsafe(p_subscript);
				}
			} else {
				mark_node_unsafe(p_subscript);
			}
		} else {
			reduce_identifier_from_base(p_subscript->attribute, &base_type);
			GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
			if (attr_type.is_set()) {
				if (base_type.builtin_type == Variant::DICTIONARY && base_type.has_container_element_types()) {
					Variant::Type key_type = base_type.get_container_element_type_or_variant(0).builtin_type;
					valid = key_type == Variant::NIL || key_type == Variant::STRING || key_type == Variant::STRING_NAME;
					if (base_type.has_container_element_type(1)) {
						result_type = base_type.get_container_element_type(1);
						result_type.type_source = base_type.type_source;
					} else {
						result_type.builtin_type = Variant::NIL;
						result_type.kind = GDScriptParser::DataType::VARIANT;
						result_type.type_source = GDScriptParser::DataType::UNDETECTED;
					}
				} else {
					valid = !attr_type.is_pseudo_type || p_can_be_pseudo_type;
					result_type = attr_type;
					p_subscript->is_constant = p_subscript->attribute->is_constant;
					p_subscript->reduced_value = p_subscript->attribute->reduced_value;
				}
			} else if (!base_type.is_meta_type || !base_type.is_constant) {
				GDScriptParser::FunctionNode* impl_method = (trait_analyzer != nullptr &&
							(base_type.kind == GDScriptParser::DataType::BUILTIN ||
							base_type.kind == GDScriptParser::DataType::ENUM)) ?
						trait_analyzer->find_impl_method(base_type, p_subscript->attribute->name) :
						nullptr;

				GDScriptCache::GlobalImplClaim dummy_claim;
				if (impl_method != nullptr || get_global_impl_method_claim_for_type(base_type, p_subscript->attribute->name, &dummy_claim)) {
					valid = true;
					result_type.kind = GDScriptParser::DataType::BUILTIN;
					result_type.builtin_type = Variant::CALLABLE;
					result_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				} else {
					valid = base_type.kind != GDScriptParser::DataType::BUILTIN;
#ifdef DEBUG_ENABLED
					if (valid) {
						parser->push_warning(p_subscript, GDScriptWarning::UNSAFE_PROPERTY_ACCESS, p_subscript->attribute->name, base_type.to_string());
					}
#endif // DEBUG_ENABLED
					result_type.kind = GDScriptParser::DataType::VARIANT;
					mark_node_unsafe(p_subscript);
				}
			}
		}

		if (!valid) {
			GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
			if (!p_can_be_pseudo_type && (attr_type.is_pseudo_type || result_type.is_pseudo_type)) {
				push_error(vformat(R"(Type "%s" in base "%s" cannot be used on its own.)", p_subscript->attribute->name, type_from_metatype(base_type).to_string()), p_subscript->attribute);
			} else {
				push_error(vformat(R"(Cannot find member "%s" in base "%s".)", p_subscript->attribute->name, type_from_metatype(base_type).to_string()), p_subscript->attribute);
			}
			result_type.kind = GDScriptParser::DataType::VARIANT;
		}
	} else {
		if (p_subscript->index == nullptr) {
			return;
		}
		reduce_expression(p_subscript->index);

		if (p_subscript->base->is_constant && p_subscript->index->is_constant) {
			// Just try to get it.
			bool valid = false;
			// TODO: Check if `p_subscript->base->reduced_value` is GDScript.
			Variant value = p_subscript->base->reduced_value.get(p_subscript->index->reduced_value, &valid);
			if (!valid) {
				push_error(vformat(R"(Cannot get index "%s" from "%s".)", p_subscript->index->reduced_value, p_subscript->base->reduced_value), p_subscript->index);
				result_type.kind = GDScriptParser::DataType::VARIANT;
			} else {
				p_subscript->is_constant = true;
				p_subscript->reduced_value = value;
				result_type = type_from_variant(value, p_subscript);
			}
		} else {
			GDScriptParser::DataType base_type = p_subscript->base->type_constraint;
			GDScriptParser::DataType index_type = p_subscript->index->type_constraint;

			if (base_type.is_variant()) {
				result_type.kind = GDScriptParser::DataType::VARIANT;
				mark_node_unsafe(p_subscript);
			} else {
				if (base_type.kind == GDScriptParser::DataType::BUILTIN && !index_type.is_variant()) {
					// Check if indexing is valid.
					bool error = index_type.kind != GDScriptParser::DataType::BUILTIN && base_type.builtin_type != Variant::DICTIONARY && index_type.kind != GDScriptParser::DataType::GENERIC_TYPE;
					if (!error) {
						switch (base_type.builtin_type) {
							// Expect int or real as index.
							case Variant::PACKED_BYTE_ARRAY:
							case Variant::PACKED_FLOAT32_ARRAY:
							case Variant::PACKED_FLOAT64_ARRAY:
							case Variant::PACKED_INT32_ARRAY:
							case Variant::PACKED_INT64_ARRAY:
							case Variant::PACKED_STRING_ARRAY:
							case Variant::PACKED_VECTOR2_ARRAY:
							case Variant::PACKED_VECTOR3_ARRAY:
							case Variant::PACKED_COLOR_ARRAY:
							case Variant::PACKED_VECTOR4_ARRAY:
							case Variant::ARRAY:
							case Variant::STRING:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::FLOAT;
								break;
							// Expect String only.
							case Variant::RECT2:
							case Variant::RECT2I:
							case Variant::PLANE:
							case Variant::QUATERNION:
							case Variant::AABB:
							case Variant::OBJECT:
								error = index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Expect String or number.
							case Variant::BASIS:
							case Variant::VECTOR2:
							case Variant::VECTOR2I:
							case Variant::VECTOR3:
							case Variant::VECTOR3I:
							case Variant::VECTOR4:
							case Variant::VECTOR4I:
							case Variant::TRANSFORM2D:
							case Variant::TRANSFORM3D:
							case Variant::PROJECTION:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::FLOAT &&
										index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Expect String or int.
							case Variant::COLOR:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Don't support indexing, but we will check it later.
							case Variant::RID:
							case Variant::BOOL:
							case Variant::CALLABLE:
							case Variant::FLOAT:
							case Variant::INT:
							case Variant::NIL:
							case Variant::NODE_PATH:
							case Variant::SIGNAL:
							case Variant::STRING_NAME:
								break;
							// Support depends on if the dictionary has a typed key, otherwise anything is valid.
							case Variant::DICTIONARY:
								if (base_type.has_container_element_type(0)) {
									GDScriptParser::DataType key_type = base_type.get_container_element_type(0);
									if (!key_type.is_variant() && key_type.is_hard_type()) {
										if (index_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
											GDScriptParser::DataType resolved_index_bound;
											StringName terminal;
											if (resolve_generic_bound_chain(index_type.generic_param, resolved_index_bound, terminal)) {
												if (key_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
													GDScriptParser::DataType resolved_key_bound;
													StringName key_terminal;
													if (resolve_generic_bound_chain(key_type.generic_param, resolved_key_bound, key_terminal)) {
														error = !is_type_compatible(resolved_key_bound, resolved_index_bound, true);
													} else {
														error = false;
													}
												} else {
													error = !is_type_compatible(key_type, resolved_index_bound, true);
												}
											} else {
												if (key_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
													error = key_type.generic_param != index_type.generic_param;
												} else {
													error = false;
												}
											}
											break;
										}
										switch (index_type.builtin_type) {
											// Null value will be treated as an empty object, allow.
											case Variant::NIL:
												error = key_type.builtin_type != Variant::OBJECT;
												break;
											// Objects are parsed for validity in a similar manner to container types.
											case Variant::OBJECT:
												if (key_type.builtin_type == Variant::OBJECT) {
													error = !is_type_compatible(key_type, index_type);
												} else {
													error = key_type.builtin_type != Variant::NIL;
												}
												break;
											// String and StringName interchangeable in this context.
											case Variant::STRING:
											case Variant::STRING_NAME:
												error = key_type.builtin_type != Variant::STRING_NAME && key_type.builtin_type != Variant::STRING;
												break;
											// Ints are valid indices for floats, but not the other way around.
											case Variant::INT:
												error = key_type.builtin_type != Variant::INT && key_type.builtin_type != Variant::FLOAT;
												break;
											// All other cases require the types to match exactly.
											default:
												error = key_type.builtin_type != index_type.builtin_type;
												break;
										}
									}
								}
								break;
							// Here for completeness.
							case Variant::VARIANT_MAX:
								break;
						}

						if (error) {
							push_error(vformat(R"(Invalid index type "%s" for a base of type "%s".)", index_type.to_string(), base_type.to_string()), p_subscript->index);
						}
					}
				} else if (base_type.kind != GDScriptParser::DataType::BUILTIN && !index_type.is_variant()) {
					if (index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME) {
						push_error(vformat(R"(Only "String" or "StringName" can be used as index for type "%s", but received "%s".)", base_type.to_string(), index_type.to_string()), p_subscript->index);
					}
				}

				// Check resulting type if possible.
				result_type.builtin_type = Variant::NIL;
				result_type.kind = GDScriptParser::DataType::BUILTIN;
				result_type.type_source = base_type.is_hard_type() ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;

				if (base_type.kind != GDScriptParser::DataType::BUILTIN) {
					base_type.builtin_type = Variant::OBJECT;
				}
				switch (base_type.builtin_type) {
					// Can't index at all.
					case Variant::RID:
					case Variant::BOOL:
					case Variant::CALLABLE:
					case Variant::FLOAT:
					case Variant::INT:
					case Variant::NIL:
					case Variant::NODE_PATH:
					case Variant::SIGNAL:
					case Variant::STRING_NAME:
						result_type.kind = GDScriptParser::DataType::VARIANT;
						push_error(vformat(R"(Cannot use subscript operator on a base of type "%s".)", base_type.to_string()), p_subscript->base);
						break;
					// Return int.
					case Variant::PACKED_BYTE_ARRAY:
					case Variant::PACKED_INT32_ARRAY:
					case Variant::PACKED_INT64_ARRAY:
					case Variant::VECTOR2I:
					case Variant::VECTOR3I:
					case Variant::VECTOR4I:
						result_type.builtin_type = Variant::INT;
						break;
					// Return float.
					case Variant::PACKED_FLOAT32_ARRAY:
					case Variant::PACKED_FLOAT64_ARRAY:
					case Variant::VECTOR2:
					case Variant::VECTOR3:
					case Variant::VECTOR4:
					case Variant::QUATERNION:
						result_type.builtin_type = Variant::FLOAT;
						break;
					// Return String.
					case Variant::PACKED_STRING_ARRAY:
					case Variant::STRING:
						result_type.builtin_type = Variant::STRING;
						break;
					// Return Vector2.
					case Variant::PACKED_VECTOR2_ARRAY:
					case Variant::TRANSFORM2D:
					case Variant::RECT2:
						result_type.builtin_type = Variant::VECTOR2;
						break;
					// Return Vector2I.
					case Variant::RECT2I:
						result_type.builtin_type = Variant::VECTOR2I;
						break;
					// Return Vector3.
					case Variant::PACKED_VECTOR3_ARRAY:
					case Variant::AABB:
					case Variant::BASIS:
						result_type.builtin_type = Variant::VECTOR3;
						break;
					// Return Color.
					case Variant::PACKED_COLOR_ARRAY:
						result_type.builtin_type = Variant::COLOR;
						break;
					// Return Vector4.
					case Variant::PACKED_VECTOR4_ARRAY:
						result_type.builtin_type = Variant::VECTOR4;
						break;
					// Depends on the index.
					case Variant::TRANSFORM3D:
					case Variant::PROJECTION:
					case Variant::PLANE:
					case Variant::COLOR:
					case Variant::OBJECT:
						result_type.kind = GDScriptParser::DataType::VARIANT;
						result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						break;
					// Can have an element type.
					case Variant::ARRAY:
						if (base_type.has_container_element_type(0)) {
							result_type = base_type.get_container_element_type(0);
							result_type.type_source = base_type.type_source;
						} else {
							result_type.kind = GDScriptParser::DataType::VARIANT;
							result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						}
						break;
					// Can have two element types, but we only care about the value.
					case Variant::DICTIONARY:
						if (base_type.has_container_element_type(1)) {
							result_type = base_type.get_container_element_type(1);
							result_type.type_source = base_type.type_source;
						} else {
							result_type.kind = GDScriptParser::DataType::VARIANT;
							result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						}
						break;
					// Here for completeness.
					case Variant::VARIANT_MAX:
						break;
				}
			}
		}
	}

	p_subscript->type_constraint = result_type;

#ifdef DEBUG_ENABLED
	warn_confusable_temporary_modification(p_subscript);
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::reduce_ternary_op(GDScriptParser::TernaryOpNode *p_ternary_op, bool p_is_root) {
	reduce_expression(p_ternary_op->condition);
	reduce_expression(p_ternary_op->true_expr, p_is_root);
	reduce_expression(p_ternary_op->false_expr, p_is_root);

	GDScriptParser::DataType result;

	if (p_ternary_op->condition && p_ternary_op->condition->is_constant && p_ternary_op->true_expr->is_constant && p_ternary_op->false_expr && p_ternary_op->false_expr->is_constant) {
		p_ternary_op->is_constant = true;
		if (p_ternary_op->condition->reduced_value.booleanize()) {
			p_ternary_op->reduced_value = p_ternary_op->true_expr->reduced_value;
		} else {
			p_ternary_op->reduced_value = p_ternary_op->false_expr->reduced_value;
		}
	}

	GDScriptParser::DataType true_type;
	if (p_ternary_op->true_expr) {
		true_type = p_ternary_op->true_expr->type_constraint;
	} else {
		true_type.kind = GDScriptParser::DataType::VARIANT;
	}
	GDScriptParser::DataType false_type;
	if (p_ternary_op->false_expr) {
		false_type = p_ternary_op->false_expr->type_constraint;
	} else {
		false_type.kind = GDScriptParser::DataType::VARIANT;
	}

	if (true_type.is_variant() || false_type.is_variant()) {
		result.kind = GDScriptParser::DataType::VARIANT;
	} else {
		result = true_type;
		if (!is_type_compatible(true_type, false_type)) {
			result = false_type;
			if (!is_type_compatible(false_type, true_type)) {
				result.kind = GDScriptParser::DataType::VARIANT;
#ifdef DEBUG_ENABLED
				parser->push_warning(p_ternary_op, GDScriptWarning::INCOMPATIBLE_TERNARY);
#endif // DEBUG_ENABLED
			}
		}
	}
	result.type_source = true_type.is_hard_type() && false_type.is_hard_type() ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;

	p_ternary_op->type_constraint = result;
}

static bool _needs_runtime_type_test(const GDScriptParser::DataType& p_type) {
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE || p_type.kind == GDScriptParser::DataType::TRAIT_OBJECT || p_type.kind == GDScriptParser::DataType::ENUM || !p_type.trait_bound_names.is_empty()) {
		return true;
	}
	for (int i = 0; i < p_type.container_element_types.size(); i++) {
		if (_needs_runtime_type_test(p_type.get_container_element_type_or_variant(i))) {
			return true;
		}
	}
	for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
		if (_needs_runtime_type_test(E.value)) {
			return true;
		}
	}
	return false;
}

void GDScriptAnalyzer::reduce_type_test(GDScriptParser::TypeTestNode *p_type_test) {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::BOOL;
	p_type_test->type_constraint = result;

	if (!p_type_test->operand || !p_type_test->test_type) {
		return;
	}

	reduce_expression(p_type_test->operand);
	GDScriptParser::DataType operand_type = p_type_test->operand->type_constraint;
	if (p_type_test->test_type->type_chain.size() == 1 && p_type_test->test_type->container_types.is_empty()) {
		StringName trait_name = p_type_test->test_type->type_chain[0]->name;
		Ref<GDScriptTrait> trait_ref = trait_analyzer != nullptr ? trait_analyzer->get_local_trait(trait_name) : Ref<GDScriptTrait>();
		if (trait_ref.is_null()) {
			String trait_path = GDScriptCache::get_global_trait_path(trait_name);
			if (!trait_path.is_empty()) {
				Error trait_err = OK;
				trait_ref = GDScriptCache::get_cached_trait(trait_path, trait_name, trait_err, parser->get_script_path());
			}
		}

		if (trait_ref.is_valid()) {
			p_type_test->trait_test_name = trait_name;
			GDScriptParser::DataType trait_type;
			trait_type.kind = GDScriptParser::DataType::TRAIT_OBJECT;
			trait_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			trait_type.trait_bound_names.push_back(trait_name);
			p_type_test->test_type->resolved_type = trait_type;
			p_type_test->test_datatype = trait_type;

			if (p_type_test->operand->is_constant) {
				p_type_test->is_constant = true;
				p_type_test->reduced_value = trait_analyzer != nullptr && trait_analyzer->type_satisfies_trait(operand_type, trait_ref);
			}
			return;
		}
	}
	GDScriptParser::DataType test_type = type_from_metatype(resolve_datatype(p_type_test->test_type));
	p_type_test->test_datatype = test_type;

	if (!operand_type.is_set() || !test_type.is_set()) {
		return;
	}

	if (p_type_test->operand->is_constant && !_needs_runtime_type_test(test_type)) {
		p_type_test->is_constant = true;
		p_type_test->reduced_value = false;

		if (!is_type_compatible_strict_collections(test_type, operand_type)) {
			push_error(vformat(R"(Expression is of type "%s" so it can't be of type "%s".)", operand_type.to_string(), test_type.to_string()), p_type_test->operand);
		} else if (is_type_compatible_strict_collections(test_type, type_from_variant(p_type_test->operand->reduced_value, p_type_test->operand))) {
			p_type_test->reduced_value = test_type.builtin_type != Variant::OBJECT || !p_type_test->operand->reduced_value.is_null();
		}

		return;
	}

	if (!is_type_compatible(test_type, operand_type) && !is_type_compatible(operand_type, test_type)) {

		if (operand_type.kind == GDScriptParser::DataType::GENERIC_TYPE || test_type.kind == GDScriptParser::DataType::GENERIC_TYPE || test_type.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
			/// do nothing :fire: because T is unknown at compile-time
		} else if (operand_type.is_hard_type()) {
			push_error(vformat(R"(Expression is of type "%s" so it can't be of type "%s".)", operand_type.to_string(), test_type.to_string()), p_type_test->operand);
		} else {
			downgrade_node_type_source(p_type_test->operand);
		}
	}
}

void GDScriptAnalyzer::reduce_unary_op(GDScriptParser::UnaryOpNode *p_unary_op) {
	reduce_expression(p_unary_op->operand);

	GDScriptParser::DataType result;

	if (p_unary_op->operand == nullptr) {
		result.kind = GDScriptParser::DataType::VARIANT;
		p_unary_op->type_constraint = result;
		return;
	}

	GDScriptParser::DataType operand_type = p_unary_op->operand->type_constraint;

	if (p_unary_op->operand->is_constant) {
		p_unary_op->is_constant = true;
		p_unary_op->reduced_value = Variant::evaluate(p_unary_op->variant_op, p_unary_op->operand->reduced_value, Variant());
		result = type_from_variant(p_unary_op->reduced_value, p_unary_op);
	}

	if (operand_type.is_variant()) {
		result.kind = GDScriptParser::DataType::VARIANT;
		mark_node_unsafe(p_unary_op);
	} else {
		bool valid = false;
		result = get_operation_type(p_unary_op->variant_op, operand_type, valid, p_unary_op);

		if (!valid) {
			push_error(vformat(R"(Invalid operand of type "%s" for unary operator "%s".)", operand_type.to_string(), Variant::get_operator_name(p_unary_op->variant_op)), p_unary_op);
		}
	}

	p_unary_op->type_constraint = result;
}

Variant GDScriptAnalyzer::make_expression_reduced_value(GDScriptParser::ExpressionNode *p_expression, bool &r_is_reduced) {
	if (p_expression == nullptr) {
		return Variant();
	}

	if (p_expression->is_constant) {
		r_is_reduced = true;
		return p_expression->reduced_value;
	}

	switch (p_expression->type) {
		case GDScriptParser::Node::ARRAY:
			return make_array_reduced_value(static_cast<GDScriptParser::ArrayNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::DICTIONARY:
			return make_dictionary_reduced_value(static_cast<GDScriptParser::DictionaryNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::SUBSCRIPT:
			return make_subscript_reduced_value(static_cast<GDScriptParser::SubscriptNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::CALL:
			return make_call_reduced_value(static_cast<GDScriptParser::CallNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::BINARY_OPERATOR:
			return make_binary_op_reduced_value(static_cast<GDScriptParser::BinaryOpNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::TERNARY_OPERATOR:
			return make_ternary_op_reduced_value(static_cast<GDScriptParser::TernaryOpNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::CAST:
			return make_cast_reduced_value(static_cast<GDScriptParser::CastNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::TYPE_TEST:
			return make_type_test_reduced_value(static_cast<GDScriptParser::TypeTestNode *>(p_expression), r_is_reduced);
		default:
			break;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_array_reduced_value(GDScriptParser::ArrayNode *p_array, bool &r_is_reduced) {
	Array array = p_array->type_constraint.has_container_element_type(0) ? make_array_from_element_datatype(p_array->type_constraint.get_container_element_type(0)) : Array();

	array.resize(p_array->elements.size());
	for (uint32_t i = 0; i < p_array->elements.size(); i++) {
		GDScriptParser::ExpressionNode *element = p_array->elements[i];

		bool is_element_value_reduced = false;
		Variant element_value = make_expression_reduced_value(element, is_element_value_reduced);
		if (!is_element_value_reduced) {
			return Variant();
		}

		array[i] = element_value;
	}

	array.make_read_only();

	r_is_reduced = true;
	return array;
}

Variant GDScriptAnalyzer::make_dictionary_reduced_value(GDScriptParser::DictionaryNode *p_dictionary, bool &r_is_reduced) {
	Dictionary dictionary = p_dictionary->type_constraint.has_container_element_types()
			? make_dictionary_from_element_datatype(p_dictionary->type_constraint.get_container_element_type_or_variant(0), p_dictionary->type_constraint.get_container_element_type_or_variant(1))
			: Dictionary();

	for (const GDScriptParser::DictionaryNode::Pair &element : p_dictionary->elements) {
		bool is_element_key_reduced = false;
		Variant element_key = make_expression_reduced_value(element.key, is_element_key_reduced);
		if (!is_element_key_reduced) {
			return Variant();
		}

		bool is_element_value_reduced = false;
		Variant element_value = make_expression_reduced_value(element.value, is_element_value_reduced);
		if (!is_element_value_reduced) {
			return Variant();
		}

		dictionary[element_key] = element_value;
	}

	dictionary.make_read_only();

	r_is_reduced = true;
	return dictionary;
}

Variant GDScriptAnalyzer::make_subscript_reduced_value(GDScriptParser::SubscriptNode *p_subscript, bool &r_is_reduced) {
	if (p_subscript->base == nullptr || p_subscript->index == nullptr) {
		return Variant();
	}

	bool is_base_value_reduced = false;
	Variant base_value = make_expression_reduced_value(p_subscript->base, is_base_value_reduced);
	if (!is_base_value_reduced) {
		return Variant();
	}

	if (p_subscript->is_attribute) {
		bool is_valid = false;
		Variant value = base_value.get_named(p_subscript->attribute->name, is_valid);
		if (is_valid) {
			r_is_reduced = true;
			return value;
		} else {
			return Variant();
		}
	} else {
		bool is_index_value_reduced = false;
		Variant index_value = make_expression_reduced_value(p_subscript->index, is_index_value_reduced);
		if (!is_index_value_reduced) {
			return Variant();
		}

		bool is_valid = false;
		Variant value = base_value.get(index_value, &is_valid);
		if (is_valid) {
			r_is_reduced = true;
			return value;
		} else {
			return Variant();
		}
	}
}

Variant GDScriptAnalyzer::make_call_reduced_value(GDScriptParser::CallNode *p_call, bool &r_is_reduced) {
	if (p_call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
		Variant::Type type = Variant::NIL;
		if (p_call->function_name == SNAME("Array")) {
			type = Variant::ARRAY;
		} else if (p_call->function_name == SNAME("Dictionary")) {
			type = Variant::DICTIONARY;
		} else {
			return Variant();
		}

		Vector<Variant> args;
		args.resize(p_call->arguments.size());
		const Variant **argptrs = (const Variant **)alloca(sizeof(const Variant *) * args.size());
		for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
			bool is_arg_value_reduced = false;
			Variant arg_value = make_expression_reduced_value(p_call->arguments[i], is_arg_value_reduced);
			if (!is_arg_value_reduced) {
				return Variant();
			}
			args.write[i] = arg_value;
			argptrs[i] = &args[i];
		}

		Variant result;
		Callable::CallError ce;
		Variant::construct(type, result, argptrs, args.size(), ce);
		if (ce.error) {
			return Variant();
		}

		if (type == Variant::ARRAY) {
			Array array = result;
			array.make_read_only();
		} else if (type == Variant::DICTIONARY) {
			Dictionary dictionary = result;
			dictionary.make_read_only();
		}

		r_is_reduced = true;
		return result;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_binary_op_reduced_value(GDScriptParser::BinaryOpNode *p_binary_op, bool &r_is_reduced) {
	if (p_binary_op->variant_op == Variant::OP_MAX) {
		return Variant();
	}

	bool is_left_op_value_reduced = false;
	Variant left_op_value = make_expression_reduced_value(p_binary_op->left_operand, is_left_op_value_reduced);
	if (!is_left_op_value_reduced) {
		return Variant();
	}

	bool is_right_op_value_reduced = false;
	Variant right_op_value = make_expression_reduced_value(p_binary_op->right_operand, is_right_op_value_reduced);
	if (!is_right_op_value_reduced) {
		return Variant();
	}

	Variant result;
	bool valid = false;
	Variant::evaluate(p_binary_op->variant_op, left_op_value, right_op_value, result, valid);
	if (!valid) {
		return Variant();
	}

	if (result.get_type() == Variant::ARRAY) {
		Array array = result;
		array.make_read_only();
	} else if (result.get_type() == Variant::DICTIONARY) {
		Dictionary dictionary = result;
		dictionary.make_read_only();
	}

	r_is_reduced = true;
	return result;
}

Variant GDScriptAnalyzer::make_ternary_op_reduced_value(GDScriptParser::TernaryOpNode *p_ternary_op, bool &r_is_reduced) {
	bool is_condition_value_reduced = false;
	Variant condition_value = make_expression_reduced_value(p_ternary_op->condition, is_condition_value_reduced);
	if (!is_condition_value_reduced) {
		return Variant();
	}

	bool is_true_expr_value_reduced = false;
	Variant true_expr_value = make_expression_reduced_value(p_ternary_op->true_expr, is_true_expr_value_reduced);
	if (!is_true_expr_value_reduced) {
		return Variant();
	}

	bool is_false_expr_value_reduced = false;
	Variant false_expr_value = make_expression_reduced_value(p_ternary_op->false_expr, is_false_expr_value_reduced);
	if (!is_false_expr_value_reduced) {
		return Variant();
	}

	r_is_reduced = true;
	return condition_value.booleanize() ? true_expr_value : false_expr_value;
}

Variant GDScriptAnalyzer::make_cast_reduced_value(GDScriptParser::CastNode *p_cast, bool &r_is_reduced) {
	bool is_operand_value_reduced = false;
	Variant operand_value = make_expression_reduced_value(p_cast->operand, is_operand_value_reduced);
	if (!is_operand_value_reduced) {
		return Variant();
	}

	GDScriptParser::DataType cast_type = type_from_metatype(resolve_datatype(p_cast->cast_type));

	if (!cast_type.is_set()) {
		return Variant();
	}

	if (cast_type.is_variant()) {
		r_is_reduced = true;
		return operand_value;
	}

	if (cast_type.kind == GDScriptParser::DataType::BUILTIN || cast_type.kind == GDScriptParser::DataType::ENUM) {
		Variant result;
		const Variant *argptr = &operand_value;
		Callable::CallError ce;
		Variant::construct(cast_type.builtin_type, result, &argptr, 1, ce);
		if (ce.error) {
			return Variant();
		}

		if (result.get_type() == Variant::ARRAY) {
			Array array = cast_type.has_container_element_type(0) ? make_array_from_element_datatype(cast_type.get_container_element_type(0)) : Array();
			array.assign(result);
			array.make_read_only();
			result = array;
		} else if (result.get_type() == Variant::DICTIONARY) {
			Dictionary dictionary = cast_type.has_container_element_types()
					? make_dictionary_from_element_datatype(cast_type.get_container_element_type_or_variant(0), cast_type.get_container_element_type_or_variant(1))
					: Dictionary();
			dictionary.assign(result);
			dictionary.make_read_only();
			result = dictionary;
		}

		r_is_reduced = true;
		return result;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_type_test_reduced_value(GDScriptParser::TypeTestNode *p_type_test, bool &r_is_reduced) {
	bool is_operand_value_reduced = false;
	Variant operand_value = make_expression_reduced_value(p_type_test->operand, is_operand_value_reduced);
	if (!is_operand_value_reduced) {
		return Variant();
	}

	GDScriptParser::DataType test_type = type_from_metatype(p_type_test->test_type->resolved_type);
	if (!test_type.is_set() || _needs_runtime_type_test(test_type)) {
		return Variant();
	}

	GDScriptParser::DataType operand_type = type_from_variant(operand_value, p_type_test->operand);
	if (!operand_type.is_set()) {
		return Variant();
	}

	bool result = false;
	if (is_type_compatible_strict_collections(test_type, operand_type)) {
		result = test_type.builtin_type != Variant::OBJECT || !operand_value.is_null();
	}

	r_is_reduced = true;
	return result;
}

Array GDScriptAnalyzer::make_array_from_element_datatype(const GDScriptParser::DataType &p_element_datatype, const GDScriptParser::Node *p_source_node) {
	Array array;

	if (p_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_element_datatype.script_type;
		if (p_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_element_datatype.script_path), p_source_node);
				return array;
			}
			script_type.reference_ptr(scr->find_class(p_element_datatype.class_type->fqcn));
		}

		ContainerTypeValidate element;
		element.variant_type = p_element_datatype.builtin_type;
		element.class_name = p_element_datatype.native_type;
		element.script = script_type;
		element.trait_names = p_element_datatype.trait_bound_names;
		array.set_typed_nested(element);
	} else {
		ContainerTypeValidate element;
		element.variant_type = p_element_datatype.builtin_type;
		element.trait_names = p_element_datatype.trait_bound_names;
		array.set_typed_nested(element);
	}

	return array;
}

Dictionary GDScriptAnalyzer::make_dictionary_from_element_datatype(const GDScriptParser::DataType &p_key_element_datatype, const GDScriptParser::DataType &p_value_element_datatype, const GDScriptParser::Node *p_source_node) {
	Dictionary dictionary;
	StringName key_name;
	Variant key_script;
	StringName value_name;
	Variant value_script;

	if (p_key_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_key_element_datatype.script_type;
		if (p_key_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_key_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_key_element_datatype.script_path), p_source_node);
				return dictionary;
			}
			script_type.reference_ptr(scr->find_class(p_key_element_datatype.class_type->fqcn));
		}

		key_name = p_key_element_datatype.native_type;
		key_script = script_type;
	}

	if (p_value_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_value_element_datatype.script_type;
		if (p_value_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_value_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_value_element_datatype.script_path), p_source_node);
				return dictionary;
			}
			script_type.reference_ptr(scr->find_class(p_value_element_datatype.class_type->fqcn));
		}

		value_name = p_value_element_datatype.native_type;
		value_script = script_type;
	}

	ContainerTypeValidate key_validator;
	key_validator.variant_type = p_key_element_datatype.builtin_type;
	key_validator.class_name = key_name;
	key_validator.script = key_script;
	key_validator.trait_names = p_key_element_datatype.trait_bound_names;
	ContainerTypeValidate value_validator;
	value_validator.variant_type = p_value_element_datatype.builtin_type;
	value_validator.class_name = value_name;
	value_validator.script = value_script;
	value_validator.trait_names = p_value_element_datatype.trait_bound_names;
	dictionary.set_typed_nested(key_validator, value_validator);
	return dictionary;
}

Variant GDScriptAnalyzer::make_variable_default_value(GDScriptParser::VariableNode *p_variable) {
	Variant result = Variant();

	if (p_variable->initializer) {
		bool is_initializer_value_reduced = false;
		Variant initializer_value = make_expression_reduced_value(p_variable->initializer, is_initializer_value_reduced);
		if (is_initializer_value_reduced) {
			result = initializer_value;
		}
	} else {
		GDScriptParser::DataType datatype = p_variable->type_constraint;
		if (datatype.is_hard_type()) {
			if (datatype.kind == GDScriptParser::DataType::BUILTIN && datatype.builtin_type != Variant::OBJECT) {
				if (datatype.builtin_type == Variant::ARRAY && datatype.has_container_element_type(0)) {
					result = make_array_from_element_datatype(datatype.get_container_element_type(0));
				} else if (datatype.builtin_type == Variant::DICTIONARY && datatype.has_container_element_types()) {
					GDScriptParser::DataType key = datatype.get_container_element_type_or_variant(0);
					GDScriptParser::DataType value = datatype.get_container_element_type_or_variant(1);
					result = make_dictionary_from_element_datatype(key, value);
				} else {
					VariantInternal::initialize(&result, datatype.builtin_type);
				}
			} else if (datatype.kind == GDScriptParser::DataType::ENUM) {
				result = 0;
			}
		}
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::meta_type_from_container_type(const ContainerType &p_type, const GDScriptParser::Node *p_source) {
	if (p_type.script.is_valid()) {
		return type_from_script(p_type.script, p_source, true);
	} else if (p_type.class_name) {
		return make_native_meta_type(p_type.class_name);
	} else if (p_type.variant_type != Variant::Type::NIL) {
		return make_builtin_meta_type(p_type.variant_type);
	}
	ERR_FAIL_V_MSG(GDScriptParser::DataType(), "Internal error, please report: attempted to convert an untyped ContainerType to a DataType.");
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_script(const Ref<Script> &p_script, const GDScriptParser::Node *p_source, bool p_is_meta_type) {
	ERR_FAIL_COND_V(!p_script.is_valid(), GDScriptParser::DataType());

	GDScriptParser::DataType result;
	result.is_constant = true;
	result.kind = GDScriptParser::DataType::NATIVE;
	result.builtin_type = Variant::OBJECT;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT; // Constant has explicit type.
	result.is_meta_type = p_is_meta_type;

	Ref<GDScript> gds = p_script;
	if (gds.is_valid()) {
		// This might be an inner class, so we want to get the parser for the root.
		// But still get the inner class from that tree.
		String script_path = gds->get_script_path();
		Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(script_path);
		if (ref.is_null()) {
			push_error(vformat(R"(Could not find script "%s".)", script_path), p_source);
			GDScriptParser::DataType error_type;
			error_type.kind = GDScriptParser::DataType::VARIANT;
			return error_type;
		}
		Error err = ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
		GDScriptParser::ClassNode *found = nullptr;
		if (err == OK) {
			found = ref->get_parser()->find_class(gds->fully_qualified_name);
			if (found != nullptr) {
				err = resolve_class_inheritance(found, p_source);
			}
		}
		if (err || found == nullptr) {
			push_error(vformat(R"(Could not resolve script "%s".)", script_path), p_source);
			GDScriptParser::DataType error_type;
			error_type.kind = GDScriptParser::DataType::VARIANT;
			return error_type;
		}

		result.kind = GDScriptParser::DataType::CLASS;
		result.native_type = found->self_type.native_type;
		result.class_type = found;
		result.script_path = ref->get_parser()->script_path;
	} else {
		result.kind = GDScriptParser::DataType::SCRIPT;
		result.native_type = p_script->get_instance_base_type();
		result.script_path = p_script->get_path();
	}
	result.script_type = p_script;

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_variant(const Variant &p_value, const GDScriptParser::Node *p_source) {
	GDScriptParser::DataType result;
	result.is_constant = true;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = p_value.get_type();
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT; // Constant has explicit type.

	if (p_value.get_type() == Variant::ARRAY) {
		const Array &array = p_value;
		if (array.is_typed()) {
			result.set_container_element_type(0, type_from_metatype(meta_type_from_container_type(array.get_element_type(), p_source)));
		}
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary &dict = p_value;
		if (dict.is_typed_key()) {
			result.set_container_element_type(0, type_from_metatype(meta_type_from_container_type(dict.get_key_type(), p_source)));
		}
		if (dict.is_typed_value()) {
			result.set_container_element_type(1, type_from_metatype(meta_type_from_container_type(dict.get_value_type(), p_source)));
		}
	} else if (p_value.get_type() == Variant::OBJECT) {
		// Object is treated as a native type, not a builtin type.
		result.kind = GDScriptParser::DataType::NATIVE;

		Object *obj = p_value;
		if (!obj) {
			return GDScriptParser::DataType();
		}
		result.native_type = obj->get_class_name();

		Ref<Script> scr = p_value; // Check if value is a script itself.
		bool is_meta_type;
		if (scr.is_valid()) {
			is_meta_type = true;
		} else {
			is_meta_type = false;
			scr = obj->get_script();
		}

		if (scr.is_valid()) {
			result = type_from_script(scr, p_source, is_meta_type);
		} else {
			result.kind = GDScriptParser::DataType::NATIVE;
			if (result.native_type == GDScriptNativeClass::get_class_static()) {
				result.is_meta_type = true;
			}
		}
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_metatype(const GDScriptParser::DataType &p_meta_type) {
	GDScriptParser::DataType result = p_meta_type;
	result.is_meta_type = false;
	result.is_pseudo_type = false;
	if (p_meta_type.kind == GDScriptParser::DataType::ENUM) {
		result.builtin_type = Variant::INT;
	} else {
		result.is_constant = false;
	}
	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_property_hint_string(const String &p_type_name) const {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_constant = false;

	const Variant::Type builtin_type = GDScriptParser::get_builtin_type(p_type_name);
	if (builtin_type < Variant::VARIANT_MAX) {
		// Built-in type.
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = builtin_type;
	} else if (class_exists(p_type_name)) {
		result.kind = GDScriptParser::DataType::NATIVE;
		result.builtin_type = Variant::OBJECT;
		result.native_type = p_type_name;
	} else if (ScriptServer::is_global_class(p_type_name)) {
		// Just load this as it shouldn't be a GDScript.
		Ref<Script> script = ResourceLoader::load(ScriptServer::get_global_class_path(p_type_name));
		result.kind = GDScriptParser::DataType::SCRIPT;
		result.builtin_type = Variant::OBJECT;
		result.native_type = script->get_instance_base_type();
		result.script_type = script;
	} else if (p_type_name == SNAME("Variant")) {
		result.kind = GDScriptParser::DataType::VARIANT;
	} else {
		result.kind = GDScriptParser::DataType::VARIANT;
		ERR_FAIL_V_MSG(result, "Could not find type from property hint string.");
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_property(const PropertyInfo &p_property, bool p_is_arg, const GDScriptParser::Node *p_source) const {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	if (p_property.type == Variant::NIL && (p_is_arg || (p_property.usage & PROPERTY_USAGE_NIL_IS_VARIANT))) {
		// Variant
		result.kind = GDScriptParser::DataType::VARIANT;
		return result;
	}
	result.builtin_type = p_property.type;
	if (p_property.type == Variant::OBJECT) {
		const StringName &class_name = p_property.class_name.is_empty() ? Object::get_class_static() : p_property.class_name;
		if (ScriptServer::is_global_class(class_name)) {
			result = type_from_metatype(make_global_class_meta_type(class_name, p_source));
		} else if (class_exists(class_name)) {
			result.kind = GDScriptParser::DataType::NATIVE;
			result.native_type = class_name;
		} else {
			push_error(vformat("Parser Bug: Could not make datatype from class '%s'", class_name), nullptr);
			result.kind = GDScriptParser::DataType::VARIANT;
		}
	} else {
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = p_property.type;
		if (p_property.type == Variant::ARRAY && p_property.hint == PROPERTY_HINT_ARRAY_TYPE) {
			result.set_container_element_type(0, type_from_property_hint_string(p_property.hint_string));
		} else if (p_property.type == Variant::DICTIONARY && p_property.hint == PROPERTY_HINT_DICTIONARY_TYPE) {
			result.set_container_element_type(0, type_from_property_hint_string(p_property.hint_string.get_slicec(';', 0)));
			result.set_container_element_type(1, type_from_property_hint_string(p_property.hint_string.get_slicec(';', 1)));
		} else if (p_property.type == Variant::INT) {
			// Check if it's enum.
			if ((p_property.usage & PROPERTY_USAGE_CLASS_IS_ENUM) && p_property.class_name != StringName()) {
				if (CoreConstants::is_global_enum(p_property.class_name)) {
					result = make_global_enum_type(p_property.class_name, StringName(), false);
					result.is_constant = false;
				} else {
					Vector<String> names = String(p_property.class_name).split(ENUM_SEPARATOR);
					if (names.size() == 2) {
						result = make_enum_type(names[1], names[0], false);
						result.is_constant = false;
					}
				}
			}
			// PROPERTY_USAGE_CLASS_IS_BITFIELD: BitField[T] isn't supported (yet?), use plain int.
		}
	}
	return result;
}

bool GDScriptAnalyzer::get_function_signature(GDScriptParser::Node *p_source, bool p_is_constructor, GDScriptParser::DataType p_base_type, const StringName &p_function, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, StringName *r_native_class) {
	r_method_flags = METHOD_FLAGS_DEFAULT;
	r_default_arg_count = 0;
	if (r_native_class) {
		*r_native_class = StringName();
	}
	StringName function_name = p_function;

	bool was_enum = false;
	if (p_base_type.kind == GDScriptParser::DataType::ENUM) {
		was_enum = true;
		if (p_base_type.is_meta_type) {
			// Enum type can be treated as a dictionary value.
			p_base_type.kind = GDScriptParser::DataType::BUILTIN;
			p_base_type.is_meta_type = false;
		} else {
			return false;
		}
	}

	if (p_base_type.kind == GDScriptParser::DataType::BUILTIN) {
		if (p_base_type.builtin_type == Variant::SIGNAL && p_base_type.has_signal_signature && !p_base_type.is_meta_type) {
			if (p_function == SNAME("emit")) {
				r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				r_return_type.kind = GDScriptParser::DataType::BUILTIN;
				r_return_type.builtin_type = Variant::NIL;
				for (const GDScriptParser::DataType& param_type : p_base_type.callable_params) {
					r_par_types.push_back(param_type);
				}
				return true;
			}
			if (p_function == SNAME("connect")) {
				GDScriptParser::DataType handler_type;
				handler_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				handler_type.kind = GDScriptParser::DataType::BUILTIN;
				handler_type.builtin_type = Variant::CALLABLE;
				handler_type.has_callable_signature = true;
				handler_type.callable_params = p_base_type.callable_params;
				GDScriptParser::DataType handler_return;
				handler_return.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				handler_return.kind = GDScriptParser::DataType::BUILTIN;
				handler_return.builtin_type = Variant::NIL;
				handler_type.callable_return.push_back(handler_return);

				GDScriptParser::DataType int_type;
				int_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				int_type.kind = GDScriptParser::DataType::BUILTIN;
				int_type.builtin_type = Variant::INT;

				r_par_types.push_back(handler_type);
				r_par_types.push_back(int_type);
				r_default_arg_count = 1;
				r_return_type = int_type;
				return true;
			}
		}

		if (p_base_type.builtin_type == Variant::CALLABLE && p_base_type.has_callable_signature && !p_base_type.is_meta_type && is_typed_callable_invoke_method(p_function)) {
			if (typed_callable_invoke_returns_void(p_function)) {
				r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
				r_return_type.kind = GDScriptParser::DataType::BUILTIN;
				r_return_type.builtin_type = Variant::NIL;
			} else {
				r_return_type = p_base_type.callable_return[0];
			}
			for (const GDScriptParser::DataType& param_type : p_base_type.callable_params) {
				r_par_types.push_back(param_type);
			}
			r_default_arg_count = p_base_type.callable_default_count;
			return true;
		}
		// Construct a base type to get methods.
		Callable::CallError err;
		Variant dummy;
		Variant::construct(p_base_type.builtin_type, dummy, nullptr, 0, err);
		if (err.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(false, "Could not construct base Variant type.");
		}
		List<MethodInfo> methods;
		dummy.get_method_list(&methods);

		for (const MethodInfo &E : methods) {
			if (E.name == p_function) {
				function_signature_from_info(E, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
				// Cannot use non-const methods on enums.
				if (!r_method_flags.has_flag(METHOD_FLAG_STATIC) && was_enum && !(E.flags & METHOD_FLAG_CONST)) {
					push_error(vformat(R"*(Cannot call non-const Dictionary function "%s()" on enum "%s".)*", p_function, p_base_type.enum_type), p_source);
				}
				return true;
			}
		}

		return false;
	}

	StringName base_native = p_base_type.native_type;
	if (base_native != StringName()) {
		// Empty native class might happen in some Script implementations.
		// Just ignore it.
		if (!class_exists(base_native)) {
			push_error(vformat("Native class %s used in script doesn't exist or isn't exposed.", base_native), p_source);
			return false;
		} else if (p_is_constructor && ClassDB::is_abstract(base_native)) {
			if (p_base_type.kind == GDScriptParser::DataType::CLASS) {
				push_error(vformat(R"(Class "%s" cannot be constructed as it is based on abstract native class "%s".)", p_base_type.class_type->fqcn.get_file(), base_native), p_source);
			} else if (p_base_type.kind == GDScriptParser::DataType::SCRIPT) {
				push_error(vformat(R"(Script "%s" cannot be constructed as it is based on abstract native class "%s".)", p_base_type.script_path.get_file(), base_native), p_source);
			} else {
				push_error(vformat(R"(Native class "%s" cannot be constructed as it is abstract.)", base_native), p_source);
			}
			return false;
		}
	}

	if (p_is_constructor) {
		function_name = GDScriptLanguage::get_singleton()->strings._init;
		r_method_flags.set_flag(METHOD_FLAG_STATIC);
	}

	GDScriptParser::ClassNode *base_class = p_base_type.class_type;
	GDScriptParser::FunctionNode *found_function = nullptr;

	while (found_function == nullptr && base_class != nullptr) {
		if (base_class->has_member(function_name)) {
			if (base_class->get_member(function_name).type != GDScriptParser::ClassNode::Member::FUNCTION) {
				// TODO: If this is Callable it can have a better error message.
				push_error(vformat(R"(Member "%s" is not a function.)", function_name), p_source);
				return false;
			}

			resolve_class_member(base_class, function_name, p_source);
			found_function = base_class->get_member(function_name).function;
		}

		resolve_class_inheritance(base_class, p_source);
		base_class = base_class->base_type.class_type;
	}

	if (found_function != nullptr) {
		if (found_function->is_abstract) {
			r_method_flags.set_flag(METHOD_FLAG_VIRTUAL_REQUIRED);
		}
		if (p_is_constructor || found_function->is_static) {
			r_method_flags.set_flag(METHOD_FLAG_STATIC);
		}
		for (GDScriptParser::ParameterNode *param : found_function->parameters) {
			r_par_types.push_back(param->type_constraint);
			if (param->initializer != nullptr) {
				r_default_arg_count++;
			}
		}
		if (found_function->is_vararg()) {
			r_method_flags.set_flag(METHOD_FLAG_VARARG);
		}
		r_return_type = p_is_constructor ? p_base_type : found_function->return_type_constraint;
		r_return_type.is_meta_type = false;
		r_return_type.is_coroutine = found_function->is_coroutine;

		return true;
	}

	if (p_is_constructor) {
		r_return_type = p_base_type;
		r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		r_return_type.is_meta_type = false;
		return true;
	}

	Ref<Script> base_script = p_base_type.script_type;

	while (base_script.is_valid() && base_script->has_method(function_name)) {
		MethodInfo info = base_script->get_method_info(function_name);

		if (!(info == MethodInfo())) {
			return function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		}
		base_script = base_script->get_base_script();
	}

	// If the base is a script, it might be trying to access members of the Script class itself.
	if (p_base_type.is_meta_type && !p_is_constructor && (p_base_type.kind == GDScriptParser::DataType::SCRIPT || p_base_type.kind == GDScriptParser::DataType::CLASS)) {
		MethodInfo info;
		StringName script_class = p_base_type.kind == GDScriptParser::DataType::SCRIPT ? p_base_type.script_type->get_class_name() : StringName(GDScript::get_class_static());

		if (ClassDB::get_method_info(script_class, function_name, &info)) {
			return function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		}
	}

	MethodInfo info;
	if (ClassDB::get_method_info(base_native, function_name, &info)) {
		bool valid = function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		if (valid && Engine::get_singleton()->has_singleton(base_native)) {
			r_method_flags.set_flag(METHOD_FLAG_STATIC);
		}
#ifdef DEBUG_ENABLED
		const MethodBind *native_method = ClassDB::get_method(base_native, function_name);
		if (native_method && r_native_class) {
			*r_native_class = native_method->get_instance_class();
		}
#endif // DEBUG_ENABLED
		return valid;
	}

	return false;
}

bool GDScriptAnalyzer::function_signature_from_info(const MethodInfo &p_info, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, const GDScriptParser::Node *p_source) {
	r_return_type = type_from_property(p_info.return_val, false, p_source);
	r_default_arg_count = p_info.default_arguments.size();
	r_method_flags = p_info.flags;

	for (const PropertyInfo &E : p_info.arguments) {
		r_par_types.push_back(type_from_property(E, true, p_source));
	}
	return true;
}

void GDScriptAnalyzer::validate_call_arg(const MethodInfo &p_method, const GDScriptParser::CallNode *p_call) {
	List<GDScriptParser::DataType> arg_types;

	for (const PropertyInfo &E : p_method.arguments) {
		arg_types.push_back(type_from_property(E, true, p_call));
	}

	validate_call_arg(arg_types, p_method.default_arguments.size(), (p_method.flags & METHOD_FLAG_VARARG) != 0, p_call);
}

void GDScriptAnalyzer::validate_call_arg(const List<GDScriptParser::DataType> &p_par_types, int p_default_args_count, bool p_is_vararg, const GDScriptParser::CallNode *p_call) {
	if (p_call->arguments.size() < (uint32_t)(p_par_types.size() - p_default_args_count)) {
		push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", p_call->function_name, p_par_types.size() - p_default_args_count, p_call->arguments.size()), p_call);
	}
	if (!p_is_vararg && p_call->arguments.size() > (uint32_t)p_par_types.size()) {
		push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", p_call->function_name, p_par_types.size(), p_call->arguments.size()), p_call->arguments[p_par_types.size()]);
	}

	List<GDScriptParser::DataType>::ConstIterator par_itr = p_par_types.begin();
	for (uint32_t i = 0; i < p_call->arguments.size(); ++par_itr, ++i) {
		if (i >= (uint32_t)p_par_types.size()) {
			// Already on vararg place.
			break;
		}
		GDScriptParser::DataType par_type = *par_itr;

		/// skip type checking for parameters that contain unresolved generic types still
		/// those will be validated after generic inference in the call site
		if (param_type_still_has_open_generics(par_type)) {
			continue;
		}

		if (par_type.is_hard_type()) {
			_stamp_new_bindings_from_expected(p_call->arguments[i], par_type);
		}

		if (par_type.is_hard_type() && p_call->arguments[i]->is_constant) {
			update_const_expression_builtin_type(p_call->arguments[i], par_type, "pass");
		}
		GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;

#ifdef DEBUG_ENABLED
		if (par_type.is_hard_type() && arg_type.is_hard_type()) {
			warn_untyped_callable_assignment(par_type, arg_type, p_call->arguments[i]);
		}
#endif // DEBUG_ENABLED

		if (arg_type.is_variant() || !arg_type.is_hard_type()) {
#ifdef DEBUG_ENABLED
			// Argument can be anything, so this is unsafe (unless the parameter is a hard variant).
			if (!(par_type.is_hard_type() && par_type.is_variant())) {
				mark_node_unsafe(p_call->arguments[i]);
				parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, par_type.to_string(), arg_type.to_string_strict());
			}
#endif // DEBUG_ENABLED
		} else if (par_type.is_hard_type() && !is_type_compatible(par_type, arg_type, true)) {
			if (!is_type_compatible(arg_type, par_type)) {
				push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".)*",
								   p_call->function_name, i + 1, par_type.to_string(), arg_type.to_string()),
						p_call->arguments[i]);
#ifdef DEBUG_ENABLED
			} else {
				// Supertypes are acceptable for dynamic compliance, but it's unsafe.
				mark_node_unsafe(p_call);
				parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, par_type.to_string(), arg_type.to_string_strict());
#endif // DEBUG_ENABLED
			}
#ifdef DEBUG_ENABLED
		} else if (par_type.kind == GDScriptParser::DataType::BUILTIN && arg_type.kind == GDScriptParser::DataType::BUILTIN) {
			check_conversion_warnings(p_call->arguments[i], arg_type, par_type);
#endif // DEBUG_ENABLED
		}
	}
}

#ifdef DEBUG_ENABLED

void GDScriptAnalyzer::is_shadowing(GDScriptParser::IdentifierNode *p_identifier, const String &p_context, const bool p_in_local_scope) {
	const StringName &name = p_identifier->name;

	{
		List<MethodInfo> gdscript_funcs;
		GDScriptLanguage::get_singleton()->get_public_functions(&gdscript_funcs);

		for (MethodInfo &info : gdscript_funcs) {
			if (info.name == name) {
				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in function");
				return;
			}
		}
		if (Variant::has_utility_function(name)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in function");
			return;
		} else if (class_exists(name)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "native class");
			return;
		} else if (ScriptServer::is_global_class(name)) {
			String class_path = ScriptServer::get_global_class_path(name).get_file();
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, vformat(R"(global class defined in "%s")", class_path));
			return;
		} else if (GDScriptParser::get_builtin_type(name) < Variant::VARIANT_MAX) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in type");
			return;
		}
	}

	const GDScriptParser::DataType current_class_type = parser->current_class->self_type;
	if (p_in_local_scope) {
		GDScriptParser::ClassNode *base_class = current_class_type.class_type;

		if (base_class != nullptr) {
			if (base_class->has_member(name)) {
				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE, p_context, p_identifier->name, base_class->get_member(name).get_type_name(), itos(base_class->get_member(name).get_line()));
				return;
			}
			base_class = base_class->base_type.class_type;
		}

		while (base_class != nullptr) {
			if (base_class->has_member(name)) {
				String base_class_name = base_class->get_global_name();
				if (base_class_name.is_empty()) {
					base_class_name = base_class->fqcn;
				}

				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, base_class->get_member(name).get_type_name(), itos(base_class->get_member(name).get_line()), base_class_name);
				return;
			}
			base_class = base_class->base_type.class_type;
		}
	}

	StringName native_base_class = current_class_type.native_type;
	while (native_base_class != StringName()) {
		ERR_FAIL_COND_MSG(!class_exists(native_base_class), "Non-existent native base class.");

		if (ClassDB::has_method(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "method", native_base_class);
			return;
		} else if (ClassDB::has_signal(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "signal", native_base_class);
			return;
		} else if (ClassDB::has_property(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "property", native_base_class);
			return;
		} else if (ClassDB::has_integer_constant(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "constant", native_base_class);
			return;
		} else if (ClassDB::has_enum(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "enum", native_base_class);
			return;
		}
		native_base_class = ClassDB::get_parent_class(native_base_class);
	}
}

void GDScriptAnalyzer::warn_confusable_temporary_modification(GDScriptParser::ExpressionNode *p_expression) {
	ERR_FAIL_NULL(p_expression);

	GDScriptParser::ExpressionNode *current = nullptr;
	if (p_expression->type == GDScriptParser::Node::ASSIGNMENT) {
		current = static_cast<GDScriptParser::AssignmentNode *>(p_expression)->assignee;
	} else if (p_expression->type == GDScriptParser::Node::SUBSCRIPT) {
		current = static_cast<GDScriptParser::SubscriptNode *>(p_expression);
	} else {
		ERR_FAIL_MSG("GDScript bug: Invalid expression type.");
	}

	while (current && current->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(current);
		GDScriptParser::ExpressionNode *base = subscript->base;
		if (base && base->type_constraint.is_typed_container_type() && !base->type_constraint.is_meta_type) {
			GDScriptParser::IdentifierNode *base_id = nullptr;
			GDScriptParser::DataType scope_type;
			if (base->type == GDScriptParser::Node::IDENTIFIER) {
				base_id = static_cast<GDScriptParser::IdentifierNode *>(base);
				scope_type = type_from_metatype(parser->current_class->self_type);
			} else if (base->type == GDScriptParser::Node::SUBSCRIPT) {
				GDScriptParser::SubscriptNode *base_subscript = static_cast<GDScriptParser::SubscriptNode *>(base);
				if (base_subscript->is_attribute) {
					base_id = base_subscript->attribute;
					if (base_subscript->base) {
						scope_type = base_subscript->base->type_constraint;
					}
				}
			}

			if (base_id && base_id->source == GDScriptParser::IdentifierNode::INHERITED_VARIABLE) {
				const StringName &scope_native_type = scope_type.native_type;
				if (class_exists(scope_native_type) && ClassDB::has_property(scope_native_type, base_id->name)) {
					if (p_expression->type == GDScriptParser::Node::ASSIGNMENT) {
						parser->push_warning(p_expression, GDScriptWarning::CONFUSABLE_TEMPORARY_MODIFICATION, scope_native_type, base_id->name);
					} else if (p_expression->type == GDScriptParser::Node::SUBSCRIPT) {
						StringName member;
						if (subscript->is_attribute && subscript->attribute) {
							member = subscript->attribute->name;
						}

						const Variant::Type builtin_type = base->type_constraint.builtin_type;
						if (member && Variant::has_builtin_method(builtin_type, member) && !Variant::is_builtin_method_const(builtin_type, member)) {
							parser->push_warning(subscript, GDScriptWarning::CONFUSABLE_TEMPORARY_MODIFICATION, scope_native_type, base_id->name, member);
						}
					}
				}
			}
		}

		current = base;
	}
}

void GDScriptAnalyzer::check_conversion_warnings(const GDScriptParser::Node *p_source, const GDScriptParser::DataType &p_from_type, const GDScriptParser::DataType &p_to_type) {
	if (p_from_type.builtin_type == p_to_type.builtin_type) {
		return;
	}

	if (p_from_type.builtin_type == Variant::NIL || p_to_type.builtin_type == Variant::NIL) {
		return;
	}

	if (p_from_type.builtin_type == Variant::FLOAT && p_to_type.builtin_type == Variant::INT) {
		parser->push_warning(p_source, GDScriptWarning::NARROWING_CONVERSION);
		return;
	}

	bool conversion_causes_copy = Variant::is_type_shared(p_from_type.builtin_type) && Variant::is_type_shared(p_to_type.builtin_type);
	// We don't want to warn on copies if the use comes from a literal.
	bool from_literal = p_source && (p_source->type == GDScriptParser::Node::ARRAY || p_source->type == GDScriptParser::Node::DICTIONARY);
	if (!from_literal && conversion_causes_copy) {
		String from_name = p_from_type.to_string_strict();
		String to_name = p_to_type.to_string_strict();
		parser->push_warning(p_source, GDScriptWarning::IMPLICIT_CONVERSION_CAUSES_COPY, from_name, to_name);
	}
}
#endif // DEBUG_ENABLED

GDScriptParser::DataType GDScriptAnalyzer::get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, bool &r_valid, const GDScriptParser::Node *p_source) {
	// Unary version.
	GDScriptParser::DataType nil_type;
	nil_type.builtin_type = Variant::NIL;
	nil_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	return get_operation_type(p_operation, p_a, nil_type, r_valid, p_source);
}

GDScriptParser::DataType GDScriptAnalyzer::get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, const GDScriptParser::DataType &p_b, bool &r_valid, const GDScriptParser::Node *p_source) {
	if (p_operation == Variant::OP_AND || p_operation == Variant::OP_OR) {
		// Those work for any type of argument and always return a boolean.
		// They don't use the Variant operator since they have short-circuit semantics.
		r_valid = true;
		GDScriptParser::DataType result;
		result.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::BOOL;
		return result;
	}

	Variant::Type a_type = p_a.builtin_type;
	Variant::Type b_type = p_b.builtin_type;

	if (p_a.kind == GDScriptParser::DataType::ENUM) {
		if (p_a.is_meta_type) {
			a_type = Variant::DICTIONARY;
		} else {
			a_type = Variant::INT;
		}
	}
	if (p_b.kind == GDScriptParser::DataType::ENUM) {
		if (p_b.is_meta_type) {
			b_type = Variant::DICTIONARY;
		} else {
			b_type = Variant::INT;
		}
	}

	GDScriptParser::DataType result;
	bool hard_operation = p_a.is_hard_type() && p_b.is_hard_type();

	if (p_operation == Variant::OP_ADD && a_type == Variant::ARRAY && b_type == Variant::ARRAY) {
		if (p_a.has_container_element_type(0) && p_b.has_container_element_type(0) && p_a.get_container_element_type(0) == p_b.get_container_element_type(0)) {
			r_valid = true;
			result = p_a;
			result.type_source = hard_operation ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;
			return result;
		}
	}

	Variant::ValidatedOperatorEvaluator op_eval = Variant::get_validated_operator_evaluator(p_operation, a_type, b_type);
	bool validated = op_eval != nullptr;

	if (validated) {
		r_valid = true;
		result.type_source = hard_operation ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::get_operator_return_type(p_operation, a_type, b_type);
	} else {
		r_valid = !hard_operation;
		result.kind = GDScriptParser::DataType::VARIANT;
	}

	return result;
}

#ifdef DEBUG_ENABLED
void GDScriptAnalyzer::warn_untyped_callable_assignment(const GDScriptParser::DataType& p_target, const GDScriptParser::DataType& p_source, const GDScriptParser::Node* p_node) {
	if (p_node == nullptr) {
		return;
	}
	const bool target_is_typed_callable = p_target.kind == GDScriptParser::DataType::BUILTIN && p_target.builtin_type == Variant::CALLABLE && p_target.has_callable_signature && !p_target.is_meta_type;
	const bool source_is_untyped_callable = p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::CALLABLE && !p_source.has_callable_signature && !p_source.is_meta_type;
	if (!target_is_typed_callable || !source_is_untyped_callable) {
		return;
	}
	for (const GDScriptParser::PendingWarning& pending : parser->pending_warnings) {
		if (pending.code == GDScriptWarning::UNSAFE_CALLABLE_ASSIGNMENT && pending.start_line == p_node->start_line && pending.start_column == p_node->start_column) {
			return;
		}
	}
	parser->push_warning(p_node, GDScriptWarning::UNSAFE_CALLABLE_ASSIGNMENT, p_target.to_string());
}
#endif // DEBUG_ENABLED

bool GDScriptAnalyzer::is_type_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion, const GDScriptParser::Node *p_source_node) {
#ifdef DEBUG_ENABLED
	if (p_source_node) {
		if (p_target.kind == GDScriptParser::DataType::ENUM) {
			if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::INT) {
				parser->push_warning(p_source_node, GDScriptWarning::INT_AS_ENUM_WITHOUT_CAST);
			}
		}
	}
#endif // DEBUG_ENABLED
	const bool compatible = check_type_compatibility(p_target, p_source, p_allow_implicit_conversion, p_source_node, parser->current_class, parser->current_function, trait_analyzer);
#ifdef DEBUG_ENABLED
	if (compatible) {
		warn_untyped_callable_assignment(p_target, p_source, p_source_node);
	}
#endif // DEBUG_ENABLED
	return compatible;
}

// NOTE:`is_type_compatible()` considers typed arrays/dictionaries compatible with untyped ones (but the operation is unsafe).
// However, in the case of constant expressions, this leads to incorrect results.
bool GDScriptAnalyzer::is_type_compatible_strict_collections(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (p_target.builtin_type == Variant::ARRAY && p_source.builtin_type == Variant::ARRAY) {
		if (p_target.has_container_element_type(0) && !p_source.has_container_element_type(0)) {
			return false;
		}
	} else if (p_target.builtin_type == Variant::DICTIONARY && p_source.builtin_type == Variant::DICTIONARY) {
		if (p_target.has_container_element_types() && !p_source.has_container_element_types()) {
			return false;
		}
	}
	return is_type_compatible(p_target, p_source);
}

// TODO: Add safe/unsafe return variable (for variant cases)
static bool _same_element_traits(const GDScriptParser::DataType& p_a, const GDScriptParser::DataType& p_b) {
	if (p_a.trait_bound_names.size() != p_b.trait_bound_names.size()) {
		return false;
	}
	for (const StringName& trait_name : p_a.trait_bound_names) {
		if (!p_b.trait_bound_names.has(trait_name)) {
			return false;
		}
	}
	for (int i = 0; i < p_a.container_element_types.size() || i < p_b.container_element_types.size(); i++) {
		if (!_same_element_traits(p_a.get_container_element_type_or_variant(i), p_b.get_container_element_type_or_variant(i))) {
			return false;
		}
	}
	return true;
}

bool GDScriptAnalyzer::check_type_compatibility(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion, const GDScriptParser::Node *p_source_node, const GDScriptParser::ClassNode* p_class, const GDScriptParser::FunctionNode* p_func, GDScriptTraitAnalyzer* p_trait_analyzer) {
	// These return "true" so it doesn't affect users negatively.
	ERR_FAIL_COND_V_MSG(!p_target.is_set(), true, "Parser bug (please report): Trying to check compatibility of unset target type");
	ERR_FAIL_COND_V_MSG(!p_source.is_set(), true, "Parser bug (please report): Trying to check compatibility of unset value type");

	if ((p_target.kind == GDScriptParser::DataType::VARIANT || p_target.kind == GDScriptParser::DataType::TRAIT_OBJECT) && !p_target.trait_bound_names.is_empty()) {
		if (p_source.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
			for (const StringName& trait_name : p_target.trait_bound_names) {
				if (!p_source.trait_bound_names.has(trait_name)) {
					return false;
				}
			}
			return true;
		}

		GDScriptParser::DataType bound = p_source;
		HashSet<const GDScriptParser::IdentifierNode*> visited;
		while (bound.kind == GDScriptParser::DataType::GENERIC_TYPE) {
			const GDScriptParser::IdentifierNode* decl = find_generic_decl(bound);
			if (decl == nullptr || decl->generic_upper_bound == nullptr || visited.has(decl) || !decl->generic_upper_bound->resolved_type.is_set()) {
				break;
			}
			visited.insert(decl);
			bound = type_from_metatype(decl->generic_upper_bound->resolved_type);
		}
		if (p_source.kind == GDScriptParser::DataType::GENERIC_TYPE && bound.kind != GDScriptParser::DataType::GENERIC_TYPE) {
			return check_type_compatibility(p_target, bound, p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer);
		}
		
		for (const StringName& trait_name : p_target.trait_bound_names) {
			Ref<GDScriptTrait> trait_ref;
			if (p_trait_analyzer != nullptr) {
				trait_ref = p_trait_analyzer->get_local_trait(trait_name);
			}
			if (trait_ref.is_null()) {
				Error trait_err = OK;
				String trait_path = GDScriptCache::get_global_trait_path(trait_name);
				if (!trait_path.is_empty()) {
					trait_ref = GDScriptCache::get_cached_trait(trait_path, trait_name, trait_err, p_trait_analyzer != nullptr ? p_trait_analyzer->get_parser()->get_script_path() : String());
				}
			}
			bool satisfies_trait_validation = false;
			if (trait_ref.is_valid() && p_trait_analyzer != nullptr) {
				satisfies_trait_validation = p_trait_analyzer->type_satisfies_trait(p_source, trait_ref);
			}
			if (!satisfies_trait_validation) {
				satisfies_trait_validation = global_impl_claims_satisfy_trait_for_type(p_source, trait_name);
			}
			if (!satisfies_trait_validation) {
				return false;
			}
		}
#ifdef DEBUG_ENABLED
		if (p_source.kind == GDScriptParser::DataType::ENUM && p_source_node != nullptr && p_trait_analyzer != nullptr) {
			p_trait_analyzer->get_parser()->push_warning(p_source_node, GDScriptWarning::ENUM_AS_TRAIT_BOUND, p_source.to_string());
		}
#endif // DEBUG_ENABLED
		return true;
	}

	if (p_target.kind == GDScriptParser::DataType::VARIANT) {
		// Variant can receive anything.
		return true;
	}

	if (p_source.kind == GDScriptParser::DataType::VARIANT) {
		// TODO: This is acceptable but unsafe. Make sure unsafe line is set.
		return true;
	}

	if (p_target.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
		return false;
	}

	if (p_source.kind == GDScriptParser::DataType::TRAIT_OBJECT) {
		return false;
	}
	/// case 1, both sides are generic, in which case, same param owner and name is the only hard equality 
	if (p_target.kind == GDScriptParser::DataType::GENERIC_TYPE &&
		p_source.kind == GDScriptParser::DataType::GENERIC_TYPE) {
			
		///HACK: I REALLY need to make a short helper for insane equalities like these...
		const bool same_generic_owner =
				(p_target.generic_owner_class != nullptr && p_target.generic_owner_class == p_source.generic_owner_class) ||
				(p_target.generic_owner_function != nullptr && p_target.generic_owner_function == p_source.generic_owner_function);

		if (same_generic_owner) {
			return p_target == p_source;
		}

		if (is_generic_in_open_context(p_target, p_class) || is_generic_fn_in_open_context(p_target, p_func)) {
			return false;
		}
		
		return true;
	}
	

	/// case 2, source is a free param. only valid if target is the same T, and anything else
	/// is a definition site error.
	if (p_source.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		if (is_generic_in_open_context(p_target, p_class) || is_generic_fn_in_open_context(p_target, p_func)) {
			return p_target.kind == GDScriptParser::DataType::GENERIC_TYPE && p_target == p_source;
		}

		/// if the source is open-context generic but the target is a concrete non-generic type, reject
		/// prevents you from coercing T -> int or something stupid like that
		
		if (is_generic_in_open_context(p_source, p_class) || is_generic_fn_in_open_context(p_source, p_func)) {
			if (p_target.kind == GDScriptParser::DataType::GENERIC_TYPE) {
				return true;
			}
			const GDScriptParser::IdentifierNode* open_decl = find_generic_decl(p_source);
			if (open_decl == nullptr || open_decl->generic_upper_bound == nullptr) {
				return false;
			}
			const GDScriptParser::DataType& open_upper = open_decl->generic_upper_bound->resolved_type;
			if (!open_upper.is_set() || !open_upper.trait_bound_names.is_empty()) {
				return false;
			}
			return check_type_compatibility(p_target, type_from_metatype(open_upper), p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer);
		}

		///p_source is a closed generic belonging to some other random bumfuck function/class
		///if p_target is also that exact same generic, fine! go ahead!
		///otherwise this is a reverse-direction supertype probe and needs to be
		///checked against the generic's actual bound rather than blindly allowed through
		if (p_target.kind == GDScriptParser::DataType::GENERIC_TYPE) {
			return p_target == p_source;
		}

		GDScriptParser::IdentifierNode* decl = nullptr;
		if (p_source.generic_owner_function != nullptr) {
			for (GDScriptParser::IdentifierNode* gp : p_source.generic_owner_function->generic_parameters) {
				if (gp != nullptr && gp->name == p_source.generic_param) { decl = gp; break; }
			}
		}
		if (decl == nullptr && p_source.generic_owner_class != nullptr) {
			for (GDScriptParser::IdentifierNode* gp : p_source.generic_owner_class->generic_parameters) {
				if (gp != nullptr && gp->name == p_source.generic_param) { decl = gp; break; }
			}
		}

		if (decl == nullptr || decl->generic_upper_bound == nullptr) {
			return true; ///genuinely unconstrained, could be fucking anything
		}

		const GDScriptParser::DataType& closed_upper = decl->generic_upper_bound->resolved_type;
		if (!closed_upper.trait_bound_names.is_empty()) {
			return false;
		}

		GDScriptParser::DataType closed_upper_meta = type_from_metatype(closed_upper);
		return check_type_compatibility(closed_upper_meta, p_target, p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer);
	}

	/// case 3, target is generic, source is concrete
	if (p_target.kind == GDScriptParser::DataType::GENERIC_TYPE) {

		/// going to leave comments here as a note to future monarch, because this is a TOUCHY part of the analyser
		if (is_generic_in_open_context(p_target, p_class) || is_generic_fn_in_open_context(p_target, p_func)) {

			/// open context means we're inside the definition body, for example, assigning into a variable typed T or A or whatever
			/// so you can't just return true blindly, you still gotta check if int assigned to A: Node should still be an error
			///
			/// but now, you also can't return false, that incorrectly rejects perfectly legal shit like Node onto A: Node (notice the upper bound)
			/// so the right move becomes to redirect the check against the upper bound instead
			/// and not T or A or whatever
			///
			/// but if there's no upper bound, T is unconstrained (effectively Variant), anything goes

			GDScriptParser::IdentifierNode* decl = nullptr;


			if (p_func != nullptr) {
				for (GDScriptParser::IdentifierNode* gp : p_func->generic_parameters) {
					if (gp != nullptr && gp->name == p_target.generic_param) { decl = gp; break; }
				}
			}

			if (decl == nullptr && p_class != nullptr) {
				for (GDScriptParser::IdentifierNode* gp : p_class->generic_parameters) {
					if (gp != nullptr && gp->name == p_target.generic_param) { decl = gp; break; }
				}
			}

			if (decl == nullptr || decl->generic_upper_bound == nullptr) {
				return true; /// unconstrained generic! treat as Variant
			}

			const GDScriptParser::DataType& raw_upper = decl->generic_upper_bound->resolved_type;
			if (!raw_upper.trait_bound_names.is_empty()) {
				if (p_trait_analyzer == nullptr) {
					return false;
				}
				for (const StringName& trait_name : raw_upper.trait_bound_names) {
					Ref<GDScriptTrait> trait_ref = p_trait_analyzer->get_local_trait(trait_name);
					if (trait_ref.is_null()) {
						Error trait_err = OK;
						String trait_path = GDScriptCache::get_global_trait_path(trait_name);
						if (!trait_path.is_empty()) {
							trait_ref = GDScriptCache::get_cached_trait(trait_path, trait_name, trait_err, p_trait_analyzer != nullptr ? p_trait_analyzer->get_parser()->get_script_path() : String());
						}
					}
					if (trait_ref.is_null() || !p_trait_analyzer->type_satisfies_trait(p_source, trait_ref)) {
						return false;
					}
				}
				return true;
			}

			/// now delegate to the normal compatibility check against the upper bound
			/// Node -> A: Node becomes Node -> Node and int -> A: Node becomes int -> Node
			/// so it SHOULD fail correctly

			GDScriptParser::DataType upper = type_from_metatype(raw_upper);
			return check_type_compatibility(upper, p_source, p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer);

		}

		GDScriptParser::IdentifierNode* decl = nullptr;
		if (p_target.generic_owner_function != nullptr) {
			for (GDScriptParser::IdentifierNode* gp : p_target.generic_owner_function->generic_parameters) {
				if (gp != nullptr && gp->name == p_target.generic_param) { decl = gp; break; }
			}
		}
		if (decl == nullptr && p_target.generic_owner_class != nullptr) {
			for (GDScriptParser::IdentifierNode* gp : p_target.generic_owner_class->generic_parameters) {
				if (gp != nullptr && gp->name == p_target.generic_param) { decl = gp; break; }
			}
		}

		if (decl == nullptr || decl->generic_upper_bound == nullptr) {
			return true; ///genuinely unconstrained, once again, could be friggin anything
		}

		const GDScriptParser::DataType& closed_upper = decl->generic_upper_bound->resolved_type;
		if (!closed_upper.trait_bound_names.is_empty()) {
			if (p_trait_analyzer == nullptr) {
				return false;
			}
			for (const StringName& trait_name : closed_upper.trait_bound_names) {
				Ref<GDScriptTrait> trait_ref = p_trait_analyzer->get_local_trait(trait_name);
				if (trait_ref.is_null()) {
					Error trait_err = OK;
					String trait_path = GDScriptCache::get_global_trait_path(trait_name);
					if (!trait_path.is_empty()) {
						trait_ref = GDScriptCache::get_cached_trait(trait_path, trait_name, trait_err, p_trait_analyzer != nullptr ? p_trait_analyzer->get_parser()->get_script_path() : String());
					}
				}
				if (trait_ref.is_null() || !p_trait_analyzer->type_satisfies_trait(p_source, trait_ref)) {
					return false;
				}
			}
			return true;
		}

		GDScriptParser::DataType closed_upper_meta = type_from_metatype(closed_upper);
		return check_type_compatibility(closed_upper_meta, p_source, p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer);
	}

	if (p_target.kind == GDScriptParser::DataType::BUILTIN) {
		bool valid = p_source.kind == GDScriptParser::DataType::BUILTIN && p_target.builtin_type == p_source.builtin_type;
		if (!valid && p_allow_implicit_conversion) {
			valid = Variant::can_convert_strict(p_source.builtin_type, p_target.builtin_type);
		}
		if (!valid && p_target.builtin_type == Variant::INT && p_source.kind == GDScriptParser::DataType::ENUM && !p_source.is_meta_type) {
			// Enum value is also integer.
			valid = true;
		}
		if (valid && p_target.builtin_type == Variant::ARRAY && p_source.builtin_type == Variant::ARRAY) {
			// Check the element type.
			if (p_target.has_container_element_type(0) && p_source.has_container_element_type(0)) {
				valid = p_target.get_container_element_type(0) == p_source.get_container_element_type(0) && _same_element_traits(p_target.get_container_element_type(0), p_source.get_container_element_type(0));
			}
		}
		if (valid && p_target.builtin_type == Variant::DICTIONARY && p_source.builtin_type == Variant::DICTIONARY) {
			// Check the element types.
			if (p_target.has_container_element_type(0) && p_source.has_container_element_type(0)) {
				valid = p_target.get_container_element_type(0) == p_source.get_container_element_type(0) && _same_element_traits(p_target.get_container_element_type(0), p_source.get_container_element_type(0));
			}
			if (valid && p_target.has_container_element_type(1) && p_source.has_container_element_type(1)) {
				valid = p_target.get_container_element_type(1) == p_source.get_container_element_type(1) && _same_element_traits(p_target.get_container_element_type(1), p_source.get_container_element_type(1));
			}
		}
		if (valid && p_target.builtin_type == Variant::CALLABLE && p_target.has_callable_signature && p_source.has_callable_signature) {
			const int target_param_count = p_target.callable_params.size();
			const int source_max_params = p_source.callable_params.size();
			const int source_min_params = MAX(0, source_max_params - p_source.callable_default_count);
			if (target_param_count < source_min_params || target_param_count > source_max_params) {
				valid = false;
			} else {
				for (int i = 0; i < target_param_count; i++) {
					if (!check_type_compatibility(p_source.callable_params[i], p_target.callable_params[i], p_allow_implicit_conversion, nullptr, p_class, p_func, p_trait_analyzer)) {
						valid = false;
						break;
					}
				}
				const GDScriptParser::DataType& target_return = p_target.callable_return[0];
				const bool target_is_void = target_return.kind == GDScriptParser::DataType::BUILTIN && target_return.builtin_type == Variant::NIL;
				if (valid && !target_is_void) {
					valid = check_type_compatibility(target_return, p_source.callable_return[0], false, nullptr, p_class, p_func, p_trait_analyzer);
				}
			}
		}
		return valid;
	}

	if (p_target.kind == GDScriptParser::DataType::ENUM) {
		if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::INT) {
			return true;
		}
		if (p_source.kind == GDScriptParser::DataType::ENUM) {
			if (p_source.native_type == p_target.native_type) {
				return true;
			}
		}
		return false;
	}

	// From here on the target type is an object, so we have to test polymorphism.

	if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::NIL) {
		// null is acceptable in object.
		return true;
	}

	StringName src_native;
	Ref<Script> src_script;
	const GDScriptParser::ClassNode *src_class = nullptr;

	switch (p_source.kind) {
		case GDScriptParser::DataType::NATIVE:
			if (p_target.kind != GDScriptParser::DataType::NATIVE) {
				// Non-native class cannot be supertype of native.
				return false;
			}
			if (p_source.is_meta_type) {
				src_native = GDScriptNativeClass::get_class_static();
			} else {
				src_native = p_source.native_type;
			}
			break;
		case GDScriptParser::DataType::SCRIPT:
			if (p_target.kind == GDScriptParser::DataType::CLASS) {
				// A script type cannot be a subtype of a GDScript class.
				return false;
			}
			if (p_source.script_type.is_null()) {
				return false;
			}
			if (p_source.is_meta_type) {
				src_native = p_source.script_type->get_class_name();
			} else {
				src_script = p_source.script_type;
				src_native = src_script->get_instance_base_type();
			}
			break;
		case GDScriptParser::DataType::CLASS:
			if (p_source.is_meta_type) {
				src_native = GDScript::get_class_static();
			} else {
				src_class = p_source.class_type;
				const GDScriptParser::ClassNode *base = src_class;
				while (base->base_type.kind == GDScriptParser::DataType::CLASS) {
					base = base->base_type.class_type;
				}
				src_native = base->base_type.native_type;
				src_script = base->base_type.script_type;
			}
			break;
		case GDScriptParser::DataType::VARIANT:
		/// [Monarch]
		case GDScriptParser::DataType::GENERIC_TYPE:
		case GDScriptParser::DataType::TRAIT_OBJECT:
		case GDScriptParser::DataType::BUILTIN:
		case GDScriptParser::DataType::ENUM:
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED:
			break; // Already solved before.
	}

	switch (p_target.kind) {
		case GDScriptParser::DataType::NATIVE: {
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, GDScriptNativeClass::get_class_static());
			}
			return ClassDB::is_parent_class(src_native, p_target.native_type);
		}
		case GDScriptParser::DataType::SCRIPT:
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, p_target.script_type->get_class_name());
			}
			while (src_script.is_valid()) {
				if (src_script == p_target.script_type) {
					return true;
				}
				src_script = src_script->get_base_script();
			}
			return false;
		case GDScriptParser::DataType::CLASS: {
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, GDScript::get_class_static());
			}
			HashMap<StringName, GDScriptParser::DataType> src_accumulated_bindings;
			src_accumulated_bindings = p_source.generic_type_bindings;
			while (src_class != nullptr) {
				if (src_class == p_target.class_type || src_class->fqcn == p_target.class_type->fqcn) {

					/// [Monarch] if assigning to something that has generic parameters...
					if(p_target.class_type->has_generic_parameters()) {

						///impossible to check, just let it through and pray it doesn't explode on my face later
						if(p_target.generic_type_bindings.is_empty()) {
							return true;
						}

						///source has no bindings of its own, try to pull them from its base_type directly
						HashMap<StringName, GDScriptParser::DataType> effective_source_bindings(src_accumulated_bindings);
						if (effective_source_bindings.is_empty() && src_class->base_type.class_type != nullptr) {
							effective_source_bindings = src_class->base_type.generic_type_bindings;
						}

						///if still unbound even at this point, reject that shit
						if (effective_source_bindings.is_empty()) {
							return false;
						}

						for(const GDScriptParser::IdentifierNode* param : p_target.class_type->generic_parameters) {
							const GDScriptParser::DataType* target_bound = p_target.generic_type_bindings.getptr(param->name);
							const GDScriptParser::DataType* source_bound = effective_source_bindings.getptr(param->name);
							if(target_bound == nullptr || source_bound == nullptr) {
								return false;
							}

							if(!check_type_compatibility(*target_bound, *source_bound, p_allow_implicit_conversion, p_source_node, p_class, p_func, p_trait_analyzer)) {
								return false;
							}
						}
					}

					return true;
				}

				///same hack from the identifier reducer, eventually i'll have to refactor this shit
				if (!src_class->base_type.generic_type_bindings.is_empty()) {
					HashMap<StringName, GDScriptParser::DataType> next;
					for (const KeyValue<StringName, GDScriptParser::DataType>& E : src_class->base_type.generic_type_bindings) {
						next[E.key] = src_accumulated_bindings.is_empty() ? E.value : resolve_generic_type(E.value, src_accumulated_bindings);
					}
					src_accumulated_bindings = next;
				}

				src_class = src_class->base_type.class_type;
			}
		} return false;
		case GDScriptParser::DataType::VARIANT:
		/// [Monarch]
		case GDScriptParser::DataType::GENERIC_TYPE:
		case GDScriptParser::DataType::TRAIT_OBJECT:
		case GDScriptParser::DataType::BUILTIN:
		case GDScriptParser::DataType::ENUM:
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED:
			break; // Already solved before.
	}

	return false;
}

void GDScriptAnalyzer::push_error(const String &p_message, const GDScriptParser::Node *p_origin) const {
	mark_node_unsafe(p_origin);
	parser->push_error(p_message, p_origin);
}

void GDScriptAnalyzer::push_error(const String &p_message, const GDScriptParser::Node *p_origin, int p_start_line, int p_start_column, int p_end_line, int p_end_column) const {
	mark_node_unsafe(p_origin);
	parser->push_error(p_message, p_start_line, p_start_column, p_end_line, p_end_column);
}

void GDScriptAnalyzer::mark_node_unsafe(const GDScriptParser::Node *p_node) const {
#ifdef TOOLS_ENABLED
	if (p_node == nullptr) {
		return;
	}

	for (int i = p_node->start_line; i <= p_node->end_line; i++) {
		parser->unsafe_lines.insert(i);
	}
#endif // TOOLS_ENABLED
}

void GDScriptAnalyzer::downgrade_node_type_source(GDScriptParser::ExpressionNode *p_node) {
	GDScriptParser::IdentifierNode *identifier = nullptr;
	if (p_node->type == GDScriptParser::Node::IDENTIFIER) {
		identifier = static_cast<GDScriptParser::IdentifierNode *>(p_node);
	} else if (p_node->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_node);
		if (subscript->is_attribute) {
			identifier = subscript->attribute;
		}
	}
	if (identifier == nullptr) {
		return;
	}

	GDScriptParser::DataType *source_type = nullptr;
	switch (identifier->source) {
		case GDScriptParser::IdentifierNode::MEMBER_VARIABLE: {
			source_type = &identifier->variable_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER: {
			source_type = &identifier->parameter_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::LOCAL_VARIABLE: {
			source_type = &identifier->variable_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::LOCAL_ITERATOR: {
			source_type = &identifier->bind_source->type_constraint;
		} break;
		default:
			break;
	}
	if (source_type == nullptr) {
		return;
	}

	GDScriptParser::DataType datatype;
	datatype.kind = GDScriptParser::DataType::VARIANT;
	*source_type = datatype;
}

void GDScriptAnalyzer::mark_lambda_use_self() {
	GDScriptParser::LambdaNode *lambda = current_lambda;
	while (lambda != nullptr) {
		lambda->use_self = true;
		lambda = lambda->parent_lambda;
	}
}

void GDScriptAnalyzer::resolve_pending_lambda_bodies() {
	if (pending_body_resolution_lambdas.is_empty()) {
		return;
	}

	GDScriptParser::LambdaNode *previous_lambda = current_lambda;
	bool previous_static_context = static_context;

	List<GDScriptParser::LambdaNode *> lambdas = std::move(pending_body_resolution_lambdas);
	pending_body_resolution_lambdas.clear();

	for (GDScriptParser::LambdaNode *lambda : lambdas) {
		current_lambda = lambda;
		static_context = lambda->function->is_static;

		resolve_function_body(lambda->function, true);

		uint32_t captures_amount = lambda->captures.size();
		if (captures_amount > 0) {
			// Create space for lambda parameters.
			// At the beginning to not mess with optional parameters.
			int64_t param_count = lambda->function->parameters.size();
			lambda->function->parameters.resize(param_count + captures_amount);
			for (int64_t i = param_count - 1; i >= 0; i--) {
				lambda->function->parameters[i + captures_amount] = lambda->function->parameters[i];
				lambda->function->parameters_indices[lambda->function->parameters[i]->identifier->name] = i + captures_amount;
			}

			// Add captures as extra parameters at the beginning.
			for (uint32_t i = 0; i < lambda->captures.size(); i++) {
				GDScriptParser::IdentifierNode *capture = lambda->captures[i];
				GDScriptParser::ParameterNode *capture_param = parser->alloc_node<GDScriptParser::ParameterNode>();
				capture_param->identifier = capture;
				capture_param->usages = capture->usages;
				capture_param->type_constraint = capture->type_constraint;

				lambda->function->parameters[i] = capture_param;
				lambda->function->parameters_indices[capture->name] = i;
			}
		}
	}

	current_lambda = previous_lambda;
	static_context = previous_static_context;
}

bool GDScriptAnalyzer::class_exists(const StringName &p_class) {
	return ClassDB::class_exists(p_class) && ClassDB::is_class_exposed(p_class);
}

bool GDScriptAnalyzer::is_typed_callable_invoke_method(const StringName& p_method) {
	return p_method == SNAME("call") || p_method == SNAME("call_deferred");
}

bool GDScriptAnalyzer::typed_callable_invoke_returns_void(const StringName& p_method) {
	return p_method == SNAME("call_deferred");
}

Error GDScriptAnalyzer::resolve_inheritance() {
	return resolve_class_inheritance(parser->head, true);
}

Error GDScriptAnalyzer::resolve_interface() {
	resolve_class_interface(parser->head, true);
	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::resolve_body() {
	resolve_class_body(parser->head, true);

#ifdef DEBUG_ENABLED
	// Apply here, after all `@warning_ignore`s have been resolved and applied.
	parser->apply_pending_warnings();
#endif // DEBUG_ENABLED

	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::resolve_dependencies() {
	for (KeyValue<String, Ref<GDScriptParserRef>> &K : parser->depended_parsers) {
		if (K.value.is_null()) {
			return ERR_PARSE_ERROR;
		}
		K.value->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
	}

	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::analyze() {
	parser->errors.clear();

if (parser->is_trait_script()) {
		return trait_analyzer->resolve_trait(parser->get_trait_tree());
	}

	RETURN_IF_ERROR(resolve_inheritance());

	resolve_interface();
	RETURN_IF_ERROR(resolve_body());

	return resolve_dependencies();
}

GDScriptAnalyzer::GDScriptAnalyzer(GDScriptParser *p_parser) {
	parser = p_parser;
	trait_analyzer = memnew(GDScriptTraitAnalyzer(parser, this));
}

///
GDScriptAnalyzer::~GDScriptAnalyzer() {
    if (trait_analyzer != nullptr) {
        memdelete(trait_analyzer);
    }
}
