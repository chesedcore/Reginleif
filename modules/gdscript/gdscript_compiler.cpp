/**************************************************************************/
/*  gdscript_compiler.cpp                                                 */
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

#include "gdscript_compiler.h"

#include "gdscript.h"
#include "gdscript_analyzer.h"
#include "gdscript_byte_codegen.h"
#include "gdscript_cache.h"
#include "core/config/project_settings.h"
#include "gdscript_optimiser.h"
#include "gdscript_trait_analyzer.h"
#include "gdscript_utility_functions.h"
#include "program_index.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"

struct ImplTargetScope {
	GDScriptParser::DataType& slot;
	GDScriptParser::DataType previous;
	ImplTargetScope(GDScriptParser::DataType& p_slot, const GDScriptParser::DataType& p_new) :
			slot(p_slot), previous(p_slot) { slot = p_new; }
	~ImplTargetScope() { slot = previous; }
};

bool GDScriptCompiler::_is_class_member_property(CodeGen &codegen, const StringName &p_name) {
	if (codegen.function_node && codegen.function_node->is_static) {
		return false;
	}

	if (_is_local_or_parameter(codegen, p_name)) {
		return false; //shadowed
	}

	return _is_class_member_property(codegen.script, p_name);
}

bool GDScriptCompiler::_is_class_member_property(GDScript *owner, const StringName &p_name) {
	GDScript *scr = owner;
	GDScriptNativeClass *nc = nullptr;
	while (scr) {
		if (scr->native.is_valid()) {
			nc = scr->native.ptr();
		}
		scr = scr->base.ptr();
	}

	ERR_FAIL_NULL_V(nc, false);

	return ClassDB::has_property(nc->get_name(), p_name);
}

const GDType::Member* GDScriptCompiler::_get_native_member_property_by_class(const StringName &p_native_class, const StringName &p_name) {
	if (p_native_class == StringName()) {
		return nullptr;
	}

	const GDType* gdtype = ClassDB::get_gdtype(p_native_class);
	if (!gdtype) {
		return nullptr;
	}

	const GDType::Member* member = gdtype->members().getptr(p_name);
	if (member && member->type == GDType::Member::Type::PROPERTY) {
		return member;
	}
	return nullptr;
}

const GDType::Member* GDScriptCompiler::_get_native_member_property(GDScript* owner, const StringName &p_name) {
	GDScript* scr = owner;
	GDScriptNativeClass* nc = nullptr;
	while (scr) {
		if (scr->native.is_valid()) {
			nc = scr->native.ptr();
		}
		scr = scr->base.ptr();
	}
	if (!nc) {
		return nullptr;
	}

	return _get_native_member_property_by_class(nc->get_name(), p_name);
}

const GDType::Member* GDScriptCompiler::_get_native_member_property_for_base(const GDScriptDataType &p_base_type, const StringName &p_name) {
	switch (p_base_type.kind) {
		case GDScriptDataType::NATIVE: {
			return _get_native_member_property_by_class(p_base_type.native_type, p_name);
		}
		case GDScriptDataType::GDSCRIPT:
		case GDScriptDataType::SCRIPT: {
			GDScript* scr = Object::cast_to<GDScript>(p_base_type.script_type);
			if (!scr && p_base_type.script_type_ref.is_valid()) {
				scr = Object::cast_to<GDScript>(p_base_type.script_type_ref.ptr());
			}
			if (!scr) {
				return nullptr;
			}
			return _get_native_member_property(scr, p_name);
		}
		default:
			return nullptr;
	}
}

bool GDScriptCompiler::_is_local_or_parameter(CodeGen &codegen, const StringName &p_name) {
	return codegen.parameters.has(p_name) || codegen.locals.has(p_name);
}

void GDScriptCompiler::_write_get_named_smart(GDScriptCodeGenerator* gen, const GDScriptCodeGenerator::Address &p_target, const StringName &p_name, const GDScriptCodeGenerator::Address &p_base) {
	if (p_base.type.kind == GDScriptDataType::NATIVE || p_base.type.kind == GDScriptDataType::SCRIPT || p_base.type.kind == GDScriptDataType::GDSCRIPT) {
		const GDType::Member* native_member = _get_native_member_property_for_base(p_base.type, p_name);
		if (native_member && native_member->payload.property.getter) {
			static_cast<GDScriptByteCodeGenerator*>(gen)->write_get_named_member_validated(p_target, p_base, native_member->payload.property.getter, native_member->payload.property.index);
			return;
		}
	}
	gen->write_get_named(p_target, p_name, p_base);
}

void GDScriptCompiler::_write_set_named_smart(GDScriptCodeGenerator* gen, const GDScriptCodeGenerator::Address &p_base, const StringName &p_name, const GDScriptCodeGenerator::Address &p_source) {
	if (p_base.type.kind == GDScriptDataType::NATIVE || p_base.type.kind == GDScriptDataType::SCRIPT || p_base.type.kind == GDScriptDataType::GDSCRIPT) {
		const GDType::Member* native_member = _get_native_member_property_for_base(p_base.type, p_name);
		if (native_member && native_member->payload.property.setter) {
			static_cast<GDScriptByteCodeGenerator*>(gen)->write_set_named_member_validated(p_base, p_source, native_member->payload.property.setter, native_member->payload.property.index);
			return;
		}
	}
	gen->write_set_named(p_base, p_name, p_source);
}

void GDScriptCompiler::_set_error(const String &p_error, const GDScriptParser::Node *p_node) {
	if (!error.is_empty()) {
		return;
	}

	error = p_error;
	if (p_node) {
		err_line = p_node->start_line;
		err_column = p_node->start_column;
	} else {
		err_line = 0;
		err_column = 0;
	}
}

GDScriptDataType GDScriptCompiler::_gdtype_from_datatype(const GDScriptParser::DataType &p_datatype, GDScript *p_owner, bool p_handle_metatype) {
	// TODO: Remove the `p_datatype.is_coroutine` condition in the future?
	if (!p_datatype.is_set() || !p_datatype.is_hard_type() || p_datatype.is_coroutine) {
		return GDScriptDataType();
	}

	GDScriptDataType result;

	switch (p_datatype.kind) {
		case GDScriptParser::DataType::VARIANT: {
			result.kind = GDScriptDataType::VARIANT;
		} break;
		case GDScriptParser::DataType::BUILTIN: {
			result.kind = GDScriptDataType::BUILTIN;
			result.builtin_type = p_datatype.builtin_type;
		} break;
		case GDScriptParser::DataType::NATIVE: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				// Fixes GH-82255. `GDScriptNativeClass` is obtainable in GDScript,
				// but is not a registered and exposed class, so `GDScriptNativeClass`
				// is missing from `GDScriptLanguage::get_singleton()->get_global_map()`.
				//result.native_type = GDScriptNativeClass::get_class_static();
				result.native_type = Object::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::NATIVE;
			result.builtin_type = p_datatype.builtin_type;
			result.native_type = p_datatype.native_type;

#ifdef DEBUG_ENABLED
			if (unlikely(!GDScriptLanguage::get_singleton()->get_global_map().has(result.native_type))) {
				_set_error(vformat(R"(GDScript bug (please report): Native class "%s" not found.)", result.native_type), nullptr);
				return GDScriptDataType();
			}
#endif
		} break;
		case GDScriptParser::DataType::SCRIPT: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				result.native_type = p_datatype.script_type.is_valid() ? p_datatype.script_type->get_class_name() : Script::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::SCRIPT;
			result.builtin_type = p_datatype.builtin_type;
			result.script_type_ref = p_datatype.script_type;
			result.script_type = result.script_type_ref.ptr();
			result.native_type = p_datatype.native_type;
		} break;

		/// [Monarch] I've got no idea if this is what I'm supposed to do
		/// But I'm sure as hell gonna pray it works until it explodes in my face.
		case GDScriptParser::DataType::GENERIC_TYPE: {
			return GDScriptDataType(); /// return Variant for now, just type erasure
		} break;

		case GDScriptParser::DataType::TRAIT_OBJECT: {
			result.trait_names = p_datatype.trait_bound_names;
			return result;
		} break;

		case GDScriptParser::DataType::CLASS: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				result.native_type = GDScript::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::GDSCRIPT;
			result.builtin_type = p_datatype.builtin_type;
			result.native_type = p_datatype.native_type;

			bool is_local_class = parser->has_class(p_datatype.class_type);

			Ref<GDScript> script;
			if (is_local_class) {
				script = Ref<GDScript>(main_script);
			} else {
				Error err = OK;
				script = GDScriptCache::get_shallow_script(p_datatype.script_path, err, p_owner->path);
				if (err) {
					_set_error(vformat(R"(Could not find script "%s": %s)", p_datatype.script_path, error_names[err]), nullptr);
					return GDScriptDataType();
				}
			}

			if (script.is_valid()) {
				script = Ref<GDScript>(script->find_class(p_datatype.class_type->fqcn));
			}

			if (script.is_null()) {
				_set_error(vformat(R"(Could not find class "%s" in "%s".)", p_datatype.class_type->fqcn, p_datatype.script_path), nullptr);
				return GDScriptDataType();
			} else {
				// Only hold a strong reference if the owner of the element qualified with this type is not local, to avoid cyclic references (leaks).
				// TODO: Might lead to use after free if script_type is a subclass and is used after its parent is freed.
				if (!is_local_class) {
					result.script_type_ref = script;
				}
				result.script_type = script.ptr();
				result.native_type = p_datatype.native_type;

				if (p_datatype.class_type != nullptr && p_datatype.class_type->generic_parameters.size() > 0 && !p_datatype.generic_type_bindings.is_empty()) {
					for (int i = 0; i < p_datatype.class_type->generic_parameters.size(); i++) {
						const GDScriptParser::DataType* binding = p_datatype.generic_type_bindings.getptr(p_datatype.class_type->generic_parameters[i]->name);
						result.set_container_element_type(i, binding != nullptr ? _type_argument_from_datatype(*binding, p_owner) : GDScriptDataType());
					}
				}
			}
		} break;
		case GDScriptParser::DataType::ENUM:
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::BUILTIN;
				result.builtin_type = Variant::DICTIONARY;
				break;
			}

			result.kind = GDScriptDataType::BUILTIN;
			result.builtin_type = p_datatype.builtin_type;
			result.enum_native_type = p_datatype.native_type;
			for (const KeyValue<StringName, int64_t>& E : p_datatype.enum_values) {
				result.enum_values.push_back(E.value);
			}
			break;
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED: {
			_set_error("Parser bug (please report): converting unresolved type.", nullptr);
			return GDScriptDataType();
		}
	}

	for (int i = 0; i < p_datatype.container_element_types.size(); i++) {

		if (p_datatype.get_container_element_type_or_variant(i).kind == GDScriptParser::DataType::GENERIC_TYPE) {
			const int param_index = _generic_param_index_in_scope(p_datatype.get_container_element_type_or_variant(i));
			if (param_index >= 0) {
				GDScriptDataType param_element;
				param_element.generic_param_index = param_index;
				result.set_container_element_type(i, param_element);
			}
			continue;
		}
		result.set_container_element_type(i, _gdtype_from_datatype(p_datatype.get_container_element_type_or_variant(i), p_owner, false));
	}

	result.trait_names = p_datatype.trait_bound_names;
	return result;
}

int GDScriptCompiler::_generic_param_index_in_scope(const GDScriptParser::DataType& p_type) const {
	if (p_type.kind != GDScriptParser::DataType::GENERIC_TYPE) {
		return -1;
	}

	const int class_param_count = reified_generic_class != nullptr ? reified_generic_class->generic_parameters.size() : 0;
	if (reified_generic_class != nullptr && p_type.generic_owner_class == reified_generic_class) {
		for (int i = 0; i < class_param_count; i++) {
			if (reified_generic_class->generic_parameters[i]->name == p_type.generic_param) {
				return i;
			}
		}
	}
	if (reified_generic_function != nullptr && p_type.generic_owner_function == reified_generic_function) {
		for (int i = 0; i < reified_generic_function->generic_parameters.size(); i++) {
			if (reified_generic_function->generic_parameters[i]->name == p_type.generic_param) {
				return class_param_count + i;
			}
		}
	}
	return -1;
}

GDScriptDataType GDScriptCompiler::_type_argument_from_datatype(const GDScriptParser::DataType& p_type, GDScript* p_owner) {
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		GDScriptDataType result;
		result.generic_param_index = _generic_param_index_in_scope(p_type);
		return result;
	}

	return _gdtype_from_datatype(p_type, p_owner, false);
}

static bool _datatype_mentions_generic(const GDScriptParser::DataType& p_type) {
	if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
		return true;
	}
	for (int i = 0; i < p_type.container_element_types.size(); i++) {
		if (_datatype_mentions_generic(p_type.get_container_element_type_or_variant(i))) {
			return true;
		}
	}
	return false;
}

static bool _is_exact_type(const PropertyInfo &p_par_type, const GDScriptDataType &p_arg_type) {
	if (!p_arg_type.has_type()) {
		return false;
	}
	if (p_par_type.type == Variant::NIL) {
		return false;
	}
	if (p_par_type.type == Variant::OBJECT) {
		if (p_arg_type.kind == GDScriptDataType::BUILTIN) {
			return false;
		}
		StringName class_name;
		if (p_arg_type.kind == GDScriptDataType::NATIVE) {
			class_name = p_arg_type.native_type;
		} else {
			class_name = p_arg_type.native_type == StringName() ? p_arg_type.script_type->get_instance_base_type() : p_arg_type.native_type;
		}
		return p_par_type.class_name == class_name || ClassDB::is_parent_class(class_name, p_par_type.class_name);
	} else {
		if (p_arg_type.kind != GDScriptDataType::BUILTIN) {
			return false;
		}
		return p_par_type.type == p_arg_type.builtin_type;
	}
}

static bool _can_use_validate_call(const MethodBind *p_method, const Vector<GDScriptCodeGenerator::Address> &p_arguments) {
	if (p_method->is_vararg()) {
		// Validated call won't work with vararg methods.
		return false;
	}
	if (p_method->get_argument_count() != p_arguments.size()) {
		// Validated call won't work with default arguments.
		return false;
	}
	MethodInfo info;
	ClassDB::get_method_info(p_method->get_instance_class(), p_method->get_name(), &info);
	for (int64_t i = 0; i < info.arguments.size(); ++i) {
		if (!_is_exact_type(info.arguments[i], p_arguments[i].type)) {
			return false;
		}
	}
	return true;
}

GDScriptCodeGenerator::Address GDScriptCompiler::_parse_expression(CodeGen &codegen, Error &r_error, const GDScriptParser::ExpressionNode *p_expression, bool p_root, bool p_initializer) {
	if (p_expression->is_constant && !(p_expression->type_constraint.is_meta_type && p_expression->type_constraint.kind == GDScriptParser::DataType::CLASS)) {
		return codegen.add_constant(p_expression->reduced_value);
	}

	GDScriptCodeGenerator *gen = codegen.generator;

	switch (p_expression->type) {
		case GDScriptParser::Node::IDENTIFIER: {
			// Look for identifiers in current scope.
			const GDScriptParser::IdentifierNode *in = static_cast<const GDScriptParser::IdentifierNode *>(p_expression);

			StringName identifier = in->name;

			switch (in->source) {
				// LOCALS.
				case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
				case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
				case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
				case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
				case GDScriptParser::IdentifierNode::LOCAL_BIND: {
					// Try function parameters.
					if (codegen.parameters.has(identifier)) {
						return codegen.parameters[identifier];
					}

					// Try local variables and constants.
					if (!p_initializer && codegen.locals.has(identifier)) {
						GDScriptCodeGenerator::Address resolved_addr = codegen.locals[identifier];
						return resolved_addr;
					}
				} break;

				// MEMBERS.
				case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
				case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
				case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
				case GDScriptParser::IdentifierNode::INHERITED_VARIABLE: {
					// Try class members.
					if (_is_class_member_property(codegen, identifier)) {
						// Get property.
						GDScriptCodeGenerator::Address temp = codegen.add_temporary(_gdtype_from_datatype(p_expression->type_constraint, codegen.script));
						const GDType::Member* native_member = _get_native_member_property(codegen.script, identifier);
						if (native_member && native_member->payload.property.getter) {
							static_cast<GDScriptByteCodeGenerator*>(gen)->write_get_member_validated(temp, native_member->payload.property.getter, native_member->payload.property.index);
						} else {
							gen->write_get_member(temp, identifier);
						}
						return temp;
					}

					// Try members.
					if (!codegen.function_node || !codegen.function_node->is_static) {
						// Try member variables.
						if (codegen.script->member_indices.has(identifier)) {
							if (codegen.script->member_indices[identifier].getter != StringName() && codegen.script->member_indices[identifier].getter != codegen.function_name) {
								// Perform getter.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(codegen.script->member_indices[identifier].data_type);
								Vector<GDScriptCodeGenerator::Address> args; // No argument needed.
								gen->write_call_self(temp, codegen.script->member_indices[identifier].getter, args);
								return temp;
							} else {
								// No getter or inside getter: direct member access.
								int idx = codegen.script->member_indices[identifier].index;
								return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::MEMBER, idx, codegen.script->get_member_type(identifier));
							}
						}
					}

					// Try methods and signals (can be Callable and Signal).
					{
						// Search upwards through parent classes:
						const GDScriptParser::ClassNode *base_class = codegen.class_node;
						while (base_class != nullptr) {
							if (base_class->has_member(identifier)) {
								const GDScriptParser::ClassNode::Member &member = base_class->get_member(identifier);
								if (member.type == GDScriptParser::ClassNode::Member::FUNCTION || member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
									// Get like it was a property.
									GDScriptCodeGenerator::Address temp = codegen.add_temporary(); // TODO: Get type here.

									GDScriptCodeGenerator::Address base(GDScriptCodeGenerator::Address::SELF);
									if (member.type == GDScriptParser::ClassNode::Member::FUNCTION && member.function->is_static) {
										base = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS);
									}

									gen->write_get_named(temp, identifier, base);
									return temp;
								}
							}
							base_class = base_class->base_type.class_type;
						}

						// Try in native base.
						GDScript *scr = codegen.script;
						GDScriptNativeClass *nc = nullptr;
						while (scr) {
							if (scr->native.is_valid()) {
								nc = scr->native.ptr();
							}
							scr = scr->base.ptr();
						}

						if (nc && (identifier == CoreStringName(free_) || ClassDB::has_signal(nc->get_name(), identifier) || ClassDB::has_method(nc->get_name(), identifier))) {
							// Get like it was a property.
							GDScriptCodeGenerator::Address temp = codegen.add_temporary(); // TODO: Get type here.
							GDScriptCodeGenerator::Address self(GDScriptCodeGenerator::Address::SELF);

							gen->write_get_named(temp, identifier, self);
							return temp;
						}

						if (in->type_constraint.kind == GDScriptParser::DataType::BUILTIN && in->type_constraint.builtin_type == Variant::CALLABLE) {
							///the analyser resolved this as a trait impl method callable. remember to fetch it through
							///GET_NAMED so the VM can build the right GDScriptImplCallable for self
							GDScriptCodeGenerator::Address temp = codegen.add_temporary();
							GDScriptCodeGenerator::Address self(GDScriptCodeGenerator::Address::SELF);
							gen->write_get_named(temp, identifier, self);
							return temp;
						}
					}
				} break;
				case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_CLASS: {
					// Try class constants.
					GDScript *owner = codegen.script;
					while (owner) {
						GDScript *scr = owner;
						GDScriptNativeClass *nc = nullptr;

						while (scr) {
							if (scr->constants.has(identifier)) {
								return codegen.add_constant(scr->constants[identifier]); // TODO: Get type here.
							}
							if (scr->native.is_valid()) {
								nc = scr->native.ptr();
							}
							scr = scr->base.ptr();
						}

						// Class C++ integer constant.
						if (nc) {
							bool success = false;
							int64_t constant = ClassDB::get_integer_constant(nc->get_name(), identifier, &success);
							if (success) {
								return codegen.add_constant(constant);
							}
						}

						owner = owner->_owner;
					}
				} break;
				case GDScriptParser::IdentifierNode::STATIC_VARIABLE: {
					// Try static variables.
					GDScript *scr = codegen.script;
					while (scr) {
						if (scr->static_variables_indices.has(identifier)) {
							if (scr->static_variables_indices[identifier].getter != StringName() && scr->static_variables_indices[identifier].getter != codegen.function_name) {
								// Perform getter.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(scr->static_variables_indices[identifier].data_type);
								GDScriptCodeGenerator::Address class_addr(GDScriptCodeGenerator::Address::CLASS);
								Vector<GDScriptCodeGenerator::Address> args; // No argument needed.
								gen->write_call(temp, class_addr, scr->static_variables_indices[identifier].getter, args);
								return temp;
							} else {
								// No getter or inside getter: direct variable access.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(scr->static_variables_indices[identifier].data_type);
								GDScriptCodeGenerator::Address _class = codegen.add_constant(scr);
								int index = scr->static_variables_indices[identifier].index;
								gen->write_get_static_variable(temp, _class, index);
								return temp;
							}
						}
						scr = scr->base.ptr();
					}
				} break;

				// GLOBALS.
				case GDScriptParser::IdentifierNode::NATIVE_CLASS:
				case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE: {
					// Try globals.
					if (GDScriptLanguage::get_singleton()->get_global_map().has(identifier)) {
						// If it's an autoload singleton, we postpone to load it at runtime.
						// This is so one autoload doesn't try to load another before it's compiled.
						HashMap<StringName, ProjectSettings::AutoloadInfo> autoloads(ProjectSettings::get_singleton()->get_autoload_list());
						if (autoloads.has(identifier) && autoloads[identifier].is_singleton) {
							GDScriptCodeGenerator::Address global = codegen.add_temporary(_gdtype_from_datatype(in->type_constraint, codegen.script));
							int idx = GDScriptLanguage::get_singleton()->get_global_map()[identifier];
							gen->write_store_global(global, idx);
							return global;
						} else {
							int idx = GDScriptLanguage::get_singleton()->get_global_map()[identifier];
							Variant global = GDScriptLanguage::get_singleton()->get_global_array()[idx];
							return codegen.add_constant(global);
						}
					}

					// Try global classes.
					if (ScriptServer::is_global_class(identifier)) {
						const GDScriptParser::ClassNode *class_node = codegen.class_node;
						while (class_node->outer) {
							class_node = class_node->outer;
						}

						Ref<Resource> res;

						if (class_node->identifier && class_node->identifier->name == identifier) {
							res = Ref<GDScript>(main_script);
						} else {
							String global_class_path = ScriptServer::get_global_class_path(identifier);
							if (ResourceLoader::get_resource_type(global_class_path) == "GDScript") {
								Error err = OK;
								// Should not need to pass p_owner since analyzer will already have done it.
								res = GDScriptCache::get_shallow_script(global_class_path, err);
								if (err != OK) {
									_set_error("Can't load global class " + String(identifier), p_expression);
									r_error = ERR_COMPILATION_FAILED;
									return GDScriptCodeGenerator::Address();
								}
							} else {
								res = ResourceLoader::load(global_class_path);
								if (res.is_null()) {
									_set_error("Can't load global class " + String(identifier) + ", cyclic reference?", p_expression);
									r_error = ERR_COMPILATION_FAILED;
									return GDScriptCodeGenerator::Address();
								}
							}
						}

						return codegen.add_constant(res);
					}

#ifdef TOOLS_ENABLED
					if (GDScriptLanguage::get_singleton()->get_named_globals_map().has(identifier)) {
						GDScriptCodeGenerator::Address global = codegen.add_temporary(); // TODO: Get type.
						gen->write_store_named_global(global, identifier);
						return global;
					}
#endif

				} break;
			}

			// Not found, error.
			_set_error("Identifier not found: " + String(identifier), p_expression);
			r_error = ERR_COMPILATION_FAILED;
			return GDScriptCodeGenerator::Address();
		} break;
		case GDScriptParser::Node::LITERAL: {
			// Return constant.
			const GDScriptParser::LiteralNode *cn = static_cast<const GDScriptParser::LiteralNode *>(p_expression);

			return codegen.add_constant(cn->value);
		} break;
		case GDScriptParser::Node::SELF: {
			//return constant
			if (codegen.function_node && codegen.function_node->is_static) {
				_set_error("'self' not present in static function.", p_expression);
				r_error = ERR_COMPILATION_FAILED;
				return GDScriptCodeGenerator::Address();
			}
			if (codegen.is_native_impl_method) {
				///no GDScriptInstance* here! self is the implicit leading Variant parameter instead
				return codegen.parameters[StringName("@impl_self")];
			}
			return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
		} break;
		case GDScriptParser::Node::ARRAY: {
			const GDScriptParser::ArrayNode *an = static_cast<const GDScriptParser::ArrayNode *>(p_expression);
			Vector<GDScriptCodeGenerator::Address> values;

			// Create the result temporary first since it's the last to be killed.
			GDScriptDataType array_type = _gdtype_from_datatype(an->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(array_type);

			for (GDScriptParser::ExpressionNode *expr : an->elements) {
				GDScriptCodeGenerator::Address val = _parse_expression(codegen, r_error, expr);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				values.push_back(val);
			}

			if (array_type.has_container_element_type(0)) {
				gen->write_construct_typed_array(result, array_type.get_container_element_type(0), values);
			} else {
				gen->write_construct_array(result, values);
			}

			for (int i = 0; i < values.size(); i++) {
				if (values[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		case GDScriptParser::Node::DICTIONARY: {
			const GDScriptParser::DictionaryNode *dn = static_cast<const GDScriptParser::DictionaryNode *>(p_expression);
			Vector<GDScriptCodeGenerator::Address> elements;

			// Create the result temporary first since it's the last to be killed.
			GDScriptDataType dict_type = _gdtype_from_datatype(dn->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(dict_type);

			for (const GDScriptParser::DictionaryNode::Pair &E : dn->elements) {
				// Key.
				GDScriptCodeGenerator::Address element;
				switch (dn->style) {
					case GDScriptParser::DictionaryNode::PYTHON_DICT:
						// Python-style: key is any expression.
						element = _parse_expression(codegen, r_error, E.key);
						if (r_error) {
							return GDScriptCodeGenerator::Address();
						}
						break;
					case GDScriptParser::DictionaryNode::LUA_TABLE:
						// Lua-style: key is an identifier interpreted as StringName.
						StringName key = E.key->reduced_value.operator StringName();
						element = codegen.add_constant(key);
						break;
				}

				elements.push_back(element);

				element = _parse_expression(codegen, r_error, E.value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				elements.push_back(element);
			}

			if (dict_type.has_container_element_types()) {
				gen->write_construct_typed_dictionary(result, dict_type.get_container_element_type_or_variant(0), dict_type.get_container_element_type_or_variant(1), elements);
			} else {
				gen->write_construct_dictionary(result, elements);
			}

			for (int i = 0; i < elements.size(); i++) {
				if (elements[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		case GDScriptParser::Node::CAST: {
			const GDScriptParser::CastNode *cn = static_cast<const GDScriptParser::CastNode *>(p_expression);
			GDScriptDataType cast_type = _gdtype_from_datatype(cn->type_constraint, codegen.script, false);

			GDScriptCodeGenerator::Address result;
			if (cast_type.has_type()) {
				// Create temporary for result first since it will be deleted last.
				result = codegen.add_temporary(cast_type);

				GDScriptCodeGenerator::Address src = _parse_expression(codegen, r_error, cn->operand);

				gen->write_cast(result, src, cast_type);

				if (src.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			} else {
				result = _parse_expression(codegen, r_error, cn->operand);
			}

			return result;
		} break;
		case GDScriptParser::Node::CALL: {
			const GDScriptParser::CallNode *call = static_cast<const GDScriptParser::CallNode *>(p_expression);
			bool is_awaited = p_expression == awaited_node;
			GDScriptCodeGenerator::Address result;
			if (p_root) {
				result = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::NIL);
			} else if (is_awaited) {
				// When called with await, we need to use an untyped temporary regardless of whether the base
				// class function is a coroutine, because an inherited class could return a function state object.
				result = codegen.add_temporary();
			} else {
				result = codegen.add_temporary(_gdtype_from_datatype(call->type_constraint, codegen.script));
			}

			GDScriptCodeGenerator::Address native_generic_typed_result;
			const bool verify_native_generic_result = call->native_generic != nullptr && !p_root && !is_awaited && result.type.has_type() && !(result.type.kind == GDScriptDataType::BUILTIN && result.type.builtin_type == Variant::NIL);
			if (verify_native_generic_result) {
				native_generic_typed_result = result;
				result = codegen.add_temporary();
			}

			Vector<GDScriptCodeGenerator::Address> arguments;
			for (uint32_t i = 0; i < call->arguments.size(); i++) {
				GDScriptCodeGenerator::Address arg = _parse_expression(codegen, r_error, call->arguments[i]);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				arguments.push_back(arg);
			}

			if (call->native_generic != nullptr) {
				for (int i = call->native_generic->params.size() - 1; i >= 0; i--) {
					const GDScriptParser::DataType* bound = call->resolved_generic_bindings.getptr(call->native_generic->params[i]);
					GDScriptCodeGenerator::Address token = codegen.add_temporary();
					gen->write_load_type_arg_value(token, bound != nullptr ? _type_argument_from_datatype(*bound, codegen.script) : GDScriptDataType());
					arguments.insert(0, token);
				}
			}

			const Vector<GDScriptParser::IdentifierNode*>* generic_params = nullptr;
			StringName generic_fuckoff_name = call->function_name;
			///man. just need to vent.
			///...
			///i'm so tired. so very tired. ugh. fuck me. fuck my life.
			///i'm the only one with eyes on this goddamn engine. fuck.
			///i feel so lonely, man. i just wish i had someone to vent to about how horrendous this codebase is
			///i forget so much shit. c++ is so horrendous. why are there no tagged unions in this shit
			///look at like. half of the if statements in my code. fucking ugly ass horrendous ass bullshit

			if (call->generic_callee != nullptr) {
				generic_params = &call->generic_callee->generic_parameters;
			} else if (call->generic_new_class != nullptr) {
				generic_params = &call->generic_new_class->generic_parameters;
				generic_fuckoff_name = SNAME("new");
			}
			if (generic_params == nullptr && !call->impl_generic_names.is_empty()) {
				Vector<GDScriptDataType> type_args;
				for (const StringName& generic_name : call->impl_generic_names) {
					const GDScriptParser::DataType* bound = call->resolved_generic_bindings.getptr(generic_name);
					type_args.push_back(bound != nullptr ? _type_argument_from_datatype(*bound, codegen.script) : GDScriptDataType());
				}
				gen->write_set_type_args(generic_fuckoff_name, type_args);
			}
			if (generic_params != nullptr) {
				Vector<GDScriptDataType> type_args;
				for (const GDScriptParser::IdentifierNode* generic_param : *generic_params) {
					const GDScriptParser::DataType* bound = call->resolved_generic_bindings.getptr(generic_param->name);
					type_args.push_back(bound != nullptr ? _type_argument_from_datatype(*bound, codegen.script) : GDScriptDataType());
				}
				gen->write_set_type_args(generic_fuckoff_name, type_args);
			}

			if (call->static_trait_call) {
				GDScriptParser::DataType static_call_base;
				if (call->callee != nullptr && call->callee->type == GDScriptParser::Node::SUBSCRIPT) {
					static_call_base = static_cast<const GDScriptParser::SubscriptNode*>(call->callee)->base->type_constraint;
				} else if (current_impl_target.is_set()) {
					static_call_base = current_impl_target;
				} else {
					_set_error(R"*([Reginleif] Compiler bug (please report!): implicit static trait call outside of an impl body.)*", call);
					r_error = ERR_COMPILATION_FAILED;
					return GDScriptCodeGenerator::Address();
				}

				const GDScriptDataType static_call_type = _type_argument_from_datatype(static_call_base, codegen.script);
				if (static_call_base.kind == GDScriptParser::DataType::GENERIC_TYPE && static_call_type.generic_param_index < 0) {
					_set_error(vformat(R"*([Reginleif] The type parameter cannot be used to call "%s()" here. Its type argument is not available at runtime in this scope (static members are not supported).)*", String(call->function_name)), call);
					r_error = ERR_COMPILATION_FAILED;
					return GDScriptCodeGenerator::Address();
				}
				if (static_call_base.kind == GDScriptParser::DataType::NATIVE) {
					GDScriptCache::ensure_impl_providers_loaded_for_native_class(static_call_type.native_type);
				} else if (static_call_base.kind == GDScriptParser::DataType::ENUM) {
					GDScriptCache::ensure_impl_providers_loaded_for_enums();
				} else if (static_call_base.kind == GDScriptParser::DataType::BUILTIN) {
					GDScriptCache::ensure_impl_providers_loaded_for_builtin(static_call_type.builtin_type);
				}
				gen->write_call_on_type_arg(result, static_call_type, call->function_name, arguments);
			} else if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && GDScriptParser::get_builtin_type(call->function_name) < Variant::VARIANT_MAX) {
				gen->write_construct(result, GDScriptParser::get_builtin_type(call->function_name), arguments);
			} else if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && Variant::has_utility_function(call->function_name)) {
				// Variant utility function.
				gen->write_call_utility(result, call->function_name, arguments);
			} else if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && GDScriptUtilityFunctions::function_exists(call->function_name)) {
				// GDScript utility function.
				gen->write_call_gdscript_utility(result, call->function_name, arguments);
			} else {
				// Regular function.
				const GDScriptParser::ExpressionNode *callee = call->callee;

				if (call->is_super) {
					// Super call.
					gen->write_super_call(result, call->function_name, arguments);
				} else {
					if (callee->type == GDScriptParser::Node::IDENTIFIER) {
						// Self function call.
                        if (codegen.is_native_impl_method) {
                            GDScriptCodeGenerator::Address self = codegen.parameters[StringName("@impl_self")];
                            if (is_awaited) {
                                gen->write_call_async(result, self, call->function_name, arguments);
                            } else {
                                gen->write_call(result, self, call->function_name, arguments);
                            }
                        } else if (codegen.script->native.is_valid() && ClassDB::has_method(codegen.script->native->get_name(), call->function_name)) {
							// Native method, use faster path.
							GDScriptCodeGenerator::Address self;
							self.mode = GDScriptCodeGenerator::Address::SELF;
							const MethodBind *method = ClassDB::get_method(codegen.script->native->get_name(), call->function_name);

							if (_can_use_validate_call(method, arguments)) {
								// Exact arguments, use validated call.
								gen->write_call_method_bind_validated(result, self, method, arguments);
							} else {
								// Not exact arguments, but still can use method bind call.
								gen->write_call_method_bind(result, self, method, arguments);
							}
						} else if (call->is_static || codegen.is_static || (codegen.function_node && codegen.function_node->is_static) || call->function_name == "new") {
							GDScriptCodeGenerator::Address self;
							self.mode = GDScriptCodeGenerator::Address::CLASS;
							if (is_awaited) {
								gen->write_call_async(result, self, call->function_name, arguments);
							} else {
								gen->write_call(result, self, call->function_name, arguments);
							}
						} else {
							///self.balls()
							const GDScriptParser::FunctionNode* inline_target = nullptr;
							if (!is_awaited) {
								inline_target = _get_inline_candidate(codegen, codegen.script, call->function_name, call->is_static || codegen.is_static);
							}
							if (inline_target != nullptr) {
								r_error = _emit_inline_call(codegen, inline_target, arguments, result, call->start_line);
								if (r_error) {
									return GDScriptCodeGenerator::Address();
								}
							} else if (is_awaited) {
								gen->write_call_self_async(result, call->function_name, arguments);
							} else {
								gen->write_call_self(result, call->function_name, arguments);
							}
						}
					} else if (callee->type == GDScriptParser::Node::SUBSCRIPT) {
						const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(call->callee);

						if (subscript->is_attribute) {
							// May be static built-in method call.
							if (!call->is_super && subscript->base->type == GDScriptParser::Node::IDENTIFIER && GDScriptParser::get_builtin_type(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name) < Variant::VARIANT_MAX) {
								gen->write_call_builtin_type_static(result, GDScriptParser::get_builtin_type(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name), subscript->attribute->name, arguments);
							} else if (!call->is_super && subscript->base->type == GDScriptParser::Node::IDENTIFIER && call->function_name != SNAME("new") &&
									static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->source == GDScriptParser::IdentifierNode::NATIVE_CLASS && !Engine::get_singleton()->has_singleton(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name)) {
								// It's a static native method call.
								StringName class_name = static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name;
								const MethodBind *method = ClassDB::get_method(class_name, subscript->attribute->name);
								if (_can_use_validate_call(method, arguments)) {
									// Exact arguments, use validated call.
									gen->write_call_native_static_validated(result, method, arguments);
								} else {
									// Not exact arguments, use regular static call
									gen->write_call_native_static(result, class_name, subscript->attribute->name, arguments);
								}
							} else {
								GDScriptCodeGenerator::Address base;
								if (call->is_static && subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
									const StringName base_identifier = static_cast<GDScriptParser::IdentifierNode*>(subscript->base)->name;
									if (ScriptServer::is_global_class(base_identifier)) {
										const String global_class_path = ScriptServer::get_global_class_path(base_identifier);
										if (ResourceLoader::get_resource_type(global_class_path) == "GDScript") {
											Error err = OK;
											Ref<GDScript> script = GDScriptCache::get_full_script(global_class_path, err);
											if (err == OK && script.is_valid()) {
												base = codegen.add_constant(script);
											}
										}
									}
								}
								if (base.mode == GDScriptCodeGenerator::Address::NIL) {
									base = _parse_expression(codegen, r_error, subscript->base);
								}
								if (r_error) {
									return GDScriptCodeGenerator::Address();
								}
								if (is_awaited) {
									gen->write_call_async(result, base, call->function_name, arguments);
								} else if (base.type.kind != GDScriptDataType::VARIANT && base.type.kind != GDScriptDataType::BUILTIN) {
									// Native method, use faster path.
									StringName class_name;
									if (base.type.kind == GDScriptDataType::NATIVE) {
										class_name = base.type.native_type;
									} else {
										class_name = base.type.native_type == StringName() ? base.type.script_type->get_instance_base_type() : base.type.native_type;
									}
									if (GDScriptAnalyzer::class_exists(class_name) && ClassDB::has_method(class_name, call->function_name)) {
										const MethodBind *method = ClassDB::get_method(class_name, call->function_name);
										if (_can_use_validate_call(method, arguments)) {
											// Exact arguments, use validated call.
											gen->write_call_method_bind_validated(result, base, method, arguments);
										} else {
											// Not exact arguments, but still can use method bind call.
											gen->write_call_method_bind(result, base, method, arguments);
										}
									} else {
										GDScriptCache::ensure_impl_providers_loaded_for_native_class(class_name);
										if (GDScriptFunction* impl_function = GDScriptLanguage::get_singleton()->find_native_class_impl_method_cached(class_name, call->function_name)) {
											gen->write_call_native_impl_cached(result, base, impl_function, arguments);
										} else {
											gen->write_call(result, base, call->function_name, arguments);
										}
									}
								} else if (base.type.kind == GDScriptDataType::BUILTIN) {
									GDScriptDataType base_enum_type = base.type;
									if (base_enum_type.enum_native_type == StringName() && subscript->base->type_constraint.kind == GDScriptParser::DataType::ENUM) {
										base_enum_type = _gdtype_from_datatype(subscript->base->type_constraint, codegen.script);
									}

									if (Variant::has_builtin_method(base.type.builtin_type, call->function_name)) {
										gen->write_call_builtin_type(result, base, base.type.builtin_type, call->function_name, arguments);
									} else if (base_enum_type.enum_native_type != StringName()) {
										GDScriptCache::ensure_impl_providers_loaded_for_enums();
										if (GDScriptFunction* impl_function = GDScriptLanguage::get_singleton()->get_enum_impl_method(base_enum_type.enum_native_type, call->function_name)) {
											gen->write_call_native_impl_cached(result, base, impl_function, arguments);
										} else {
											gen->write_call(result, base, call->function_name, arguments);
										}
									} else {
										GDScriptCache::ensure_impl_providers_loaded_for_builtin(base.type.builtin_type);
										if (GDScriptFunction* impl_function = GDScriptLanguage::get_singleton()->get_native_impl_method(base.type.builtin_type, call->function_name)) {
											gen->write_call_native_impl_cached(result, base, impl_function, arguments);
										} else {
											///not a real Variant builtin method, likely an `impl` method on a builtin type.
											///fallback to dynamic dispatch, which knows how to fuck with native impl methods
											///via GDScriptLanguage::get_singleton()->get_native_impl_method() at runtime
											gen->write_call(result, base, call->function_name, arguments);
										}
									}
								} else {
									gen->write_call(result, base, call->function_name, arguments);
								}
								if (base.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
									gen->pop_temporary();
								}
							}
						} else {
							_set_error("Cannot call something that isn't a function.", call->callee);
							r_error = ERR_COMPILATION_FAILED;
							return GDScriptCodeGenerator::Address();
						}
					} else {
						_set_error("Compiler bug (please report): incorrect callee type in call node.", call->callee);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
				}
			}

			if (verify_native_generic_result) {
				gen->write_assign_with_conversion(native_generic_typed_result, result);
			}

			for (int i = 0; i < arguments.size(); i++) {
				if (arguments[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}
			if (verify_native_generic_result) {
				gen->pop_temporary(); ///the untyped receiving temporary
				result = native_generic_typed_result;
			}
			return result;
		} break;
		case GDScriptParser::Node::GET_NODE: {
			const GDScriptParser::GetNodeNode *get_node = static_cast<const GDScriptParser::GetNodeNode *>(p_expression);

			Vector<GDScriptCodeGenerator::Address> args;
			args.push_back(codegen.add_constant(NodePath(get_node->full_path)));

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(get_node->type_constraint, codegen.script));

			const MethodBind *get_node_method = ClassDB::get_method("Node", "get_node");
			gen->write_call_method_bind_validated(result, GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF), get_node_method, args);

			return result;
		} break;
		case GDScriptParser::Node::PRELOAD: {
			const GDScriptParser::PreloadNode *preload = static_cast<const GDScriptParser::PreloadNode *>(p_expression);

			// Add resource as constant.
			return codegen.add_constant(preload->resource);
		} break;
		case GDScriptParser::Node::AWAIT: {
			const GDScriptParser::AwaitNode *await = static_cast<const GDScriptParser::AwaitNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(p_expression->type_constraint, codegen.script));
			GDScriptParser::ExpressionNode *previous_awaited_node = awaited_node;
			awaited_node = await->to_await;
			GDScriptCodeGenerator::Address argument = _parse_expression(codegen, r_error, await->to_await);
			awaited_node = previous_awaited_node;
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			gen->write_await(result, argument);

			if (argument.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		// Indexing operator.
		case GDScriptParser::Node::SUBSCRIPT: {
			const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(subscript->type_constraint, codegen.script));

			GDScriptCodeGenerator::Address base = _parse_expression(codegen, r_error, subscript->base);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			bool named = subscript->is_attribute;
			StringName name;
			GDScriptCodeGenerator::Address index;
			if (subscript->is_attribute) {
				if (subscript->base->type == GDScriptParser::Node::SELF && codegen.script) {
					GDScriptParser::IdentifierNode *identifier = subscript->attribute;
					HashMap<StringName, GDScript::MemberInfo>::Iterator MI = codegen.script->member_indices.find(identifier->name);

#ifdef DEBUG_ENABLED
					if (MI && MI->value.getter == codegen.function_name) {
						String n = identifier->name;
						_set_error("Must use '" + n + "' instead of 'self." + n + "' in getter.", identifier);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
#endif

					if (MI && MI->value.getter == "") {
						// Remove result temp as we don't need it.
						gen->pop_temporary();
						// Faster than indexing self (as if no self. had been used).
						return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::MEMBER, MI->value.index, _gdtype_from_datatype(subscript->type_constraint, codegen.script));
					}
				}

				name = subscript->attribute->name;
				named = true;
			} else {
				if (subscript->index->is_constant && subscript->index->reduced_value.get_type() == Variant::STRING_NAME) {
					// Also, somehow, named (speed up anyway).
					name = subscript->index->reduced_value;
					named = true;
				} else {
					// Regular indexing.
					index = _parse_expression(codegen, r_error, subscript->index);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}
			}

			if (named) {
				bool wrote_enum_impl_cached = false;

				///constants lose their enum type info when compiled to bare values, so uhh
				///fish the enum type directly from the subscript base lmfao :sob:

				GDScriptDataType base_enum_type = base.type;
				if (base_enum_type.enum_native_type == StringName() && subscript->base->type_constraint.kind == GDScriptParser::DataType::ENUM) {
					base_enum_type = _gdtype_from_datatype(subscript->base->type_constraint, codegen.script);
				}
				if (base_enum_type.kind == GDScriptDataType::BUILTIN && base_enum_type.enum_native_type != StringName()) {

					///bare `x.method_name` (no call, but instead callable access) on an enum
					///runtime can't disambiguate which enum a plain int came from,
					///so resolve the impl function now, at compile time
					///while we still have the enum's identity, same shit as above

					GDScriptCache::ensure_impl_providers_loaded_for_enums();
					if (GDScriptFunction* impl_function = GDScriptLanguage::get_singleton()->get_enum_impl_method(base_enum_type.enum_native_type, name)) {
						gen->write_get_named_enum_impl_cached(result, name, base, impl_function);
						wrote_enum_impl_cached = true;
					}
				}
				if (!wrote_enum_impl_cached) {
					_write_get_named_smart(gen, result, name, base);
				}
			} else {
				gen->write_get(result, index, base);
			}

			if (index.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}
			if (base.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		case GDScriptParser::Node::UNARY_OPERATOR: {
			const GDScriptParser::UnaryOpNode *unary = static_cast<const GDScriptParser::UnaryOpNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(unary->type_constraint, codegen.script));

			GDScriptCodeGenerator::Address operand = _parse_expression(codegen, r_error, unary->operand);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			gen->write_unary_operator(result, unary->variant_op, operand);

			if (operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		}
		case GDScriptParser::Node::BINARY_OPERATOR: {
			const GDScriptParser::BinaryOpNode *binary = static_cast<const GDScriptParser::BinaryOpNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(binary->type_constraint, codegen.script));

			switch (binary->operation) {
				case GDScriptParser::BinaryOpNode::OP_LOGIC_AND: {
					// AND operator with early out on failure.
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					gen->write_and_left_operand(left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);
					gen->write_and_right_operand(right_operand);

					gen->write_end_and(result);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} break;
				case GDScriptParser::BinaryOpNode::OP_LOGIC_OR: {
					// OR operator with early out on success.
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					gen->write_or_left_operand(left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);
					gen->write_or_right_operand(right_operand);

					gen->write_end_or(result);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} break;
				default: {
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);

					gen->write_binary_operator(result, binary->variant_op, left_operand, right_operand);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				}
			}
			return result;
		} break;
		case GDScriptParser::Node::TERNARY_OPERATOR: {
			// x IF a ELSE y operator with early out on failure.
			const GDScriptParser::TernaryOpNode *ternary = static_cast<const GDScriptParser::TernaryOpNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(ternary->type_constraint, codegen.script));

			gen->write_start_ternary(result);

			GDScriptCodeGenerator::Address condition = _parse_expression(codegen, r_error, ternary->condition);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_condition(condition);

			if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			GDScriptCodeGenerator::Address true_expr = _parse_expression(codegen, r_error, ternary->true_expr);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_true_expr(true_expr);
			if (true_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			GDScriptCodeGenerator::Address false_expr = _parse_expression(codegen, r_error, ternary->false_expr);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_false_expr(false_expr);
			if (false_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			gen->write_end_ternary();

			return result;
		} break;
		case GDScriptParser::Node::TYPE_TEST: {
			const GDScriptParser::TypeTestNode *type_test = static_cast<const GDScriptParser::TypeTestNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(type_test->type_constraint, codegen.script));

			GDScriptCodeGenerator::Address operand = _parse_expression(codegen, r_error, type_test->operand);
			const bool tests_type_param = type_test->test_datatype.kind == GDScriptParser::DataType::GENERIC_TYPE;
			GDScriptDataType test_type = tests_type_param ? _type_argument_from_datatype(type_test->test_datatype, codegen.script) : _gdtype_from_datatype(type_test->test_datatype, codegen.script, false);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			const auto mentions_unavailable_param = [this](const auto& p_self, const GDScriptParser::DataType& p_type) -> bool {
				if (p_type.kind == GDScriptParser::DataType::GENERIC_TYPE) {
					return _generic_param_index_in_scope(p_type) < 0;
				}
				for (int i = 0; i < p_type.container_element_types.size(); i++) {
					if (p_self(p_self, p_type.get_container_element_type_or_variant(i))) {
						return true;
					}
				}
				for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_type.generic_type_bindings) {
					if (p_self(p_self, E.value)) {
						return true;
					}
				}
				return false;
			};

			if (type_test->trait_test_name != StringName()) {
				gen->write_trait_test(result, operand, type_test->trait_test_name);
			} else if (mentions_unavailable_param(mentions_unavailable_param, type_test->test_datatype)) {
				_set_error(R"([Reginleif] The type parameter cannot be used with "is" here. Its type argument is not available at runtime in this scope (static members are not supported).)", type_test);
				r_error = ERR_COMPILATION_FAILED;
				return GDScriptCodeGenerator::Address();
			} else if (tests_type_param || test_type.has_type() || !test_type.trait_names.is_empty()) {
				gen->write_type_test(result, operand, test_type);
			} else if (!type_test->test_datatype.is_set()) {
				ERR_PRINT("[Reginleif] Compiler bug, please report: `is` check compiled with no resolved type (defaulting to false, NOT true).");
				gen->write_assign_false(result);
			} else {
				gen->write_assign_true(result);
			}

			if (operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		case GDScriptParser::Node::ASSIGNMENT: {
			const GDScriptParser::AssignmentNode *assignment = static_cast<const GDScriptParser::AssignmentNode *>(p_expression);

			if (assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT) {
				// SET (chained) MODE!
				const GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(assignment->assignee);
#ifdef DEBUG_ENABLED
				if (subscript->is_attribute && subscript->base->type == GDScriptParser::Node::SELF && codegen.script) {
					HashMap<StringName, GDScript::MemberInfo>::Iterator MI = codegen.script->member_indices.find(subscript->attribute->name);
					if (MI && MI->value.setter == codegen.function_name) {
						String n = subscript->attribute->name;
						_set_error("Must use '" + n + "' instead of 'self." + n + "' in setter.", subscript);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
				}
#endif
				/* Find chain of sets */

				StringName assign_class_member_property;

				GDScriptCodeGenerator::Address target_member_property;
				bool is_member_property = false;
				bool member_property_has_setter = false;
				bool member_property_is_in_setter = false;
				bool is_static = false;
				GDScriptCodeGenerator::Address static_var_class;
				int static_var_index = 0;
				GDScriptDataType static_var_data_type;
				StringName var_name;
				StringName member_property_setter_function;

				List<const GDScriptParser::SubscriptNode *> chain;

				{
					// Create get/set chain.
					const GDScriptParser::SubscriptNode *n = subscript;
					while (true) {
						chain.push_back(n);
						if (n->base->type != GDScriptParser::Node::SUBSCRIPT) {
							// Check for a property.
							if (n->base->type == GDScriptParser::Node::IDENTIFIER) {
								GDScriptParser::IdentifierNode *identifier = static_cast<GDScriptParser::IdentifierNode *>(n->base);
								var_name = identifier->name;
								if (_is_class_member_property(codegen, var_name)) {
									assign_class_member_property = var_name;
								} else if (!_is_local_or_parameter(codegen, var_name)) {
									if (codegen.script->member_indices.has(var_name)) {
										is_member_property = true;
										is_static = false;
										const GDScript::MemberInfo &minfo = codegen.script->member_indices[var_name];
										member_property_setter_function = minfo.setter;
										member_property_has_setter = member_property_setter_function != StringName();
										member_property_is_in_setter = member_property_has_setter && member_property_setter_function == codegen.function_name;
										target_member_property.mode = GDScriptCodeGenerator::Address::MEMBER;
										target_member_property.address = minfo.index;
										target_member_property.type = minfo.data_type;
									} else {
										// Try static variables.
										GDScript *scr = codegen.script;
										while (scr) {
											if (scr->static_variables_indices.has(var_name)) {
												is_member_property = true;
												is_static = true;
												const GDScript::MemberInfo &minfo = scr->static_variables_indices[var_name];
												member_property_setter_function = minfo.setter;
												member_property_has_setter = member_property_setter_function != StringName();
												member_property_is_in_setter = member_property_has_setter && member_property_setter_function == codegen.function_name;
												static_var_class = codegen.add_constant(scr);
												static_var_index = minfo.index;
												static_var_data_type = minfo.data_type;
												break;
											}
											scr = scr->base.ptr();
										}
									}
								}
							}
							break;
						}
						n = static_cast<const GDScriptParser::SubscriptNode *>(n->base);
					}
				}

				/* Chain of gets */

				// Get at (potential) root stack pos, so it can be returned.
				GDScriptCodeGenerator::Address base = _parse_expression(codegen, r_error, chain.back()->get()->base);
				const bool base_known_type = base.type.has_type();
				const bool base_is_shared = Variant::is_type_shared(base.type.builtin_type);

				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address prev_base = base;

				// In case the base has a setter, don't use the address directly, as we want to call that setter.
				// So use a temp value instead and call the setter at the end.
				GDScriptCodeGenerator::Address base_temp;
				if ((!base_known_type || !base_is_shared) && base.mode == GDScriptCodeGenerator::Address::MEMBER && member_property_has_setter && !member_property_is_in_setter) {
					base_temp = codegen.add_temporary(base.type);
					gen->write_assign(base_temp, base);
					prev_base = base_temp;
				}

				struct ChainInfo {
					bool is_named = false;
					GDScriptCodeGenerator::Address base;
					GDScriptCodeGenerator::Address key;
					StringName name;
				};

				List<ChainInfo> set_chain;

				for (List<const GDScriptParser::SubscriptNode *>::Element *E = chain.back(); E; E = E->prev()) {
					if (E == chain.front()) {
						// Skip the main subscript, since we'll assign to that.
						break;
					}
					const GDScriptParser::SubscriptNode *subscript_elem = E->get();
					GDScriptCodeGenerator::Address value = codegen.add_temporary(_gdtype_from_datatype(subscript_elem->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address key;
					StringName name;

					if (subscript_elem->is_attribute) {
						name = subscript_elem->attribute->name;
						_write_get_named_smart(gen, value, name, prev_base);
					} else {
						key = _parse_expression(codegen, r_error, subscript_elem->index);
						if (r_error) {
							return GDScriptCodeGenerator::Address();
						}
						gen->write_get(value, key, prev_base);
					}

					// Store base and key for setting it back later.
					set_chain.push_front({ subscript_elem->is_attribute, prev_base, key, name }); // Push to front to invert the list.
					prev_base = value;
				}

				// Get value to assign.
				GDScriptCodeGenerator::Address assigned = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				// Get the key if needed.
				GDScriptCodeGenerator::Address key;
				StringName name;
				if (subscript->is_attribute) {
					name = subscript->attribute->name;
				} else {
					key = _parse_expression(codegen, r_error, subscript->index);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}

				// Perform operator if any.
				if (assignment->operation != GDScriptParser::AssignmentNode::OP_NONE) {
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address value = codegen.add_temporary(_gdtype_from_datatype(subscript->type_constraint, codegen.script));
					if (subscript->is_attribute) {
						_write_get_named_smart(gen, value, name, prev_base);
					} else {
						gen->write_get(value, key, prev_base);
					}
					gen->write_binary_operator(op_result, assignment->variant_op, value, assigned);
					gen->pop_temporary();
					if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					assigned = op_result;
				}

				// Perform assignment.
				if (subscript->is_attribute) {
					_write_set_named_smart(gen, prev_base, name, assigned);
				} else {
					gen->write_set(prev_base, key, assigned);
				}
				if (key.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
				if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}

				assigned = prev_base;

				// Set back the values into their bases.
				for (const ChainInfo &info : set_chain) {
					bool known_type = assigned.type.has_type();
					bool is_shared = Variant::is_type_shared(assigned.type.builtin_type);

					if (!known_type || !is_shared) {
						if (!known_type) {
							// Jump shared values since they are already updated in-place.
							gen->write_jump_if_shared(assigned);
						}
						if (!info.is_named) {
							gen->write_set(info.base, info.key, assigned);
						} else {
							_write_set_named_smart(gen, info.base, info.name, assigned);
						}
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					}
					if (!info.is_named && info.key.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					assigned = info.base;
				}

				bool known_type = assigned.type.has_type();
				bool is_shared = Variant::is_type_shared(assigned.type.builtin_type);

				if (!known_type || !is_shared) {
					// If this is a class member property, also assign to it.
					// This allow things like: position.x += 2.0
					if (assign_class_member_property != StringName()) {
						if (!known_type) {
							gen->write_jump_if_shared(assigned);
						}
						const GDType::Member* native_member = _get_native_member_property(codegen.script, assign_class_member_property);
						if (native_member && native_member->payload.property.setter) {
							static_cast<GDScriptByteCodeGenerator*>(gen)->write_set_member_validated(assigned, native_member->payload.property.setter, native_member->payload.property.index);
						} else {
							gen->write_set_member(assigned, assign_class_member_property);
						}
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					} else if (is_member_property) {
						// Same as above but for script members.
						if (!known_type) {
							gen->write_jump_if_shared(assigned);
						}
						if (member_property_has_setter && !member_property_is_in_setter) {
							Vector<GDScriptCodeGenerator::Address> args;
							args.push_back(assigned);
							GDScriptCodeGenerator::Address call_base = is_static ? GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS) : GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
							gen->write_call(GDScriptCodeGenerator::Address(), call_base, member_property_setter_function, args);
						} else if (is_static) {
							GDScriptCodeGenerator::Address temp = codegen.add_temporary(static_var_data_type);
							gen->write_assign(temp, assigned);
							gen->write_set_static_variable(temp, static_var_class, static_var_index);
							gen->pop_temporary();
						} else {
							gen->write_assign(target_member_property, assigned);
						}
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					}
				} else if (base_temp.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					if (!base_known_type) {
						gen->write_jump_if_shared(base);
					}
					// Save the temp value back to the base by calling its setter.
					gen->write_call(GDScriptCodeGenerator::Address(), base, member_property_setter_function, { assigned });
					if (!base_known_type) {
						gen->write_end_jump_if_shared();
					}
				}

				if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			} else if (assignment->assignee->type == GDScriptParser::Node::IDENTIFIER && _is_class_member_property(codegen, static_cast<GDScriptParser::IdentifierNode *>(assignment->assignee)->name)) {
				// Assignment to member property.
				GDScriptCodeGenerator::Address assigned_value = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address to_assign = assigned_value;
				bool has_operation = assignment->operation != GDScriptParser::AssignmentNode::OP_NONE;

				StringName name = static_cast<GDScriptParser::IdentifierNode *>(assignment->assignee)->name;

				if (has_operation) {
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address member = codegen.add_temporary(_gdtype_from_datatype(assignment->assignee->type_constraint, codegen.script));
					const GDType::Member* native_read_member = _get_native_member_property(codegen.script, name);
					if (native_read_member && native_read_member->payload.property.getter) {
						static_cast<GDScriptByteCodeGenerator*>(gen)->write_get_member_validated(member, native_read_member->payload.property.getter, native_read_member->payload.property.index);
					} else {
						gen->write_get_member(member, name);
					}
					gen->write_binary_operator(op_result, assignment->variant_op, member, assigned_value);
					gen->pop_temporary(); // Pop member temp.
					to_assign = op_result;
				}

				{
					const GDType::Member* native_member = _get_native_member_property(codegen.script, name);
					if (native_member && native_member->payload.property.setter) {
						static_cast<GDScriptByteCodeGenerator*>(gen)->write_set_member_validated(to_assign, native_member->payload.property.setter, native_member->payload.property.index);
					} else {
						gen->write_set_member(to_assign, name);
					}
				}

				if (to_assign.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the assigned expression or the temp result if it has operation.
				}
				if (has_operation && assigned_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the assigned expression if not done before.
				}
			} else {
				// Regular assignment.
				if (assignment->assignee->type != GDScriptParser::Node::IDENTIFIER) {
					_set_error("Compiler bug (please report): Expected the assignee to be an identifier here.", assignment->assignee);
					r_error = ERR_COMPILATION_FAILED;
					return GDScriptCodeGenerator::Address();
				}
				GDScriptCodeGenerator::Address member;
				bool is_member = false;
				bool has_setter = false;
				bool is_in_setter = false;
				bool is_static = false;
				GDScriptCodeGenerator::Address static_var_class;
				int static_var_index = 0;
				GDScriptDataType static_var_data_type;
				StringName var_name;
				StringName setter_function;
				var_name = static_cast<const GDScriptParser::IdentifierNode *>(assignment->assignee)->name;
				if (!_is_local_or_parameter(codegen, var_name)) {
					if (codegen.script->member_indices.has(var_name)) {
						is_member = true;
						is_static = false;
						GDScript::MemberInfo &minfo = codegen.script->member_indices[var_name];
						setter_function = minfo.setter;
						has_setter = setter_function != StringName();
						is_in_setter = has_setter && setter_function == codegen.function_name;
						member.mode = GDScriptCodeGenerator::Address::MEMBER;
						member.address = minfo.index;
						member.type = minfo.data_type;
					} else {
						// Try static variables.
						GDScript *scr = codegen.script;
						while (scr) {
							if (scr->static_variables_indices.has(var_name)) {
								is_member = true;
								is_static = true;
								GDScript::MemberInfo &minfo = scr->static_variables_indices[var_name];
								setter_function = minfo.setter;
								has_setter = setter_function != StringName();
								is_in_setter = has_setter && setter_function == codegen.function_name;
								static_var_class = codegen.add_constant(scr);
								static_var_index = minfo.index;
								static_var_data_type = minfo.data_type;
								break;
							}
							scr = scr->base.ptr();
						}
					}
				}

				GDScriptCodeGenerator::Address target;
				if (is_member) {
					target = member; // _parse_expression could call its getter, but we want to know the actual address
				} else {
					target = _parse_expression(codegen, r_error, assignment->assignee);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}

				GDScriptCodeGenerator::Address assigned_value = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address to_assign;
				bool has_operation = assignment->operation != GDScriptParser::AssignmentNode::OP_NONE;
				if (has_operation) {
					// Perform operation.
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address og_value = _parse_expression(codegen, r_error, assignment->assignee);
					gen->write_binary_operator(op_result, assignment->variant_op, og_value, assigned_value);
					to_assign = op_result;

					if (og_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} else {
					to_assign = assigned_value;
				}

				if (has_setter && !is_in_setter) {
					// Call setter.
					Vector<GDScriptCodeGenerator::Address> args;
					args.push_back(to_assign);
					GDScriptCodeGenerator::Address call_base = is_static ? GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS) : GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
					gen->write_call(GDScriptCodeGenerator::Address(), call_base, setter_function, args);
				} else if (is_static) {
					GDScriptCodeGenerator::Address temp = codegen.add_temporary(static_var_data_type);
					if (assignment->use_conversion_assign) {
						gen->write_assign_with_conversion(temp, to_assign);
					} else {
						gen->write_assign(temp, to_assign);
					}
					gen->write_set_static_variable(temp, static_var_class, static_var_index);
					gen->pop_temporary();
				} else {
					// Just assign.
					if (assignment->use_conversion_assign) {
						gen->write_assign_with_conversion(target, to_assign);
					} else {
						gen->write_assign(target, to_assign);
					}
				}

				if (to_assign.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop assigned value or temp operation result.
				}
				if (has_operation && assigned_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop assigned value if not done before.
				}
				if (target.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the target to assignment.
				}
			}
			return GDScriptCodeGenerator::Address(); // Assignment does not return a value.
		} break;
		case GDScriptParser::Node::LAMBDA: {
			const GDScriptParser::LambdaNode *lambda = static_cast<const GDScriptParser::LambdaNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(lambda->type_constraint, codegen.script));

			Vector<GDScriptCodeGenerator::Address> captures;
			captures.resize(lambda->captures.size());
			for (uint32_t i = 0; i < lambda->captures.size(); i++) {
				captures.write[i] = _parse_expression(codegen, r_error, lambda->captures[i]);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
			}

			GDScriptFunction* function = _parse_function(r_error, codegen.script, codegen.class_node, lambda->function, false, true, false, &codegen.inline_call_stack, inline_budget_used);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			codegen.script->lambda_info.insert(function, { (int)lambda->captures.size(), lambda->use_self });
			gen->write_lambda(result, function, captures, lambda->use_self);

			for (int i = 0; i < captures.size(); i++) {
				if (captures[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		default: {
			_set_error("Compiler bug (please report): Unexpected node in parse tree while parsing expression.", p_expression); // Unreachable code.
			r_error = ERR_COMPILATION_FAILED;
			return GDScriptCodeGenerator::Address();
		} break;
	}
}

GDScriptCodeGenerator::Address GDScriptCompiler::_parse_match_pattern(CodeGen &codegen, Error &r_error, const GDScriptParser::PatternNode *p_pattern, const GDScriptCodeGenerator::Address &p_value_addr, const GDScriptCodeGenerator::Address &p_type_addr, const GDScriptCodeGenerator::Address &p_previous_test, bool p_is_first, bool p_is_nested) {
	switch (p_pattern->pattern_type) {
		case GDScriptParser::PatternNode::PT_LITERAL: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}

			// Get literal type into constant map.
			Variant::Type literal_type = p_pattern->literal->value.get_type();
			GDScriptCodeGenerator::Address literal_type_addr = codegen.add_constant(literal_type);

			// Equality is always a boolean.
			GDScriptDataType equality_type;
			equality_type.kind = GDScriptDataType::BUILTIN;
			equality_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address type_equality_addr = codegen.add_temporary(equality_type);
			codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_EQUAL, p_type_addr, literal_type_addr);

			if (literal_type == Variant::STRING) {
				GDScriptCodeGenerator::Address type_stringname_addr = codegen.add_constant(Variant::STRING_NAME);

				// Check StringName <-> String type equality.
				GDScriptCodeGenerator::Address tmp_comp_addr = codegen.add_temporary(equality_type);

				codegen.generator->write_binary_operator(tmp_comp_addr, Variant::OP_EQUAL, p_type_addr, type_stringname_addr);
				codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_OR, type_equality_addr, tmp_comp_addr);

				codegen.generator->pop_temporary(); // Remove tmp_comp_addr from stack.
			} else if (literal_type == Variant::STRING_NAME) {
				GDScriptCodeGenerator::Address type_string_addr = codegen.add_constant(Variant::STRING);

				// Check String <-> StringName type equality.
				GDScriptCodeGenerator::Address tmp_comp_addr = codegen.add_temporary(equality_type);

				codegen.generator->write_binary_operator(tmp_comp_addr, Variant::OP_EQUAL, p_type_addr, type_string_addr);
				codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_OR, type_equality_addr, tmp_comp_addr);

				codegen.generator->pop_temporary(); // Remove tmp_comp_addr from stack.
			}

			codegen.generator->write_and_left_operand(type_equality_addr);

			// Get literal.
			GDScriptCodeGenerator::Address literal_addr = _parse_expression(codegen, r_error, p_pattern->literal);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			// Check value equality.
			GDScriptCodeGenerator::Address equality_addr = codegen.add_temporary(equality_type);
			codegen.generator->write_binary_operator(equality_addr, Variant::OP_EQUAL, p_value_addr, literal_addr);
			codegen.generator->write_and_right_operand(equality_addr);

			// AND both together (reuse temporary location).
			codegen.generator->write_end_and(type_equality_addr);

			codegen.generator->pop_temporary(); // Remove equality_addr from stack.

			if (literal_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(type_equality_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(type_equality_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, type_equality_addr);
			}
			codegen.generator->pop_temporary(); // Remove type_equality_addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_EXPRESSION: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}

			GDScriptCodeGenerator::Address type_string_addr = codegen.add_constant(Variant::STRING);
			GDScriptCodeGenerator::Address type_stringname_addr = codegen.add_constant(Variant::STRING_NAME);

			// Equality is always a boolean.
			GDScriptDataType equality_type;
			equality_type.kind = GDScriptDataType::BUILTIN;
			equality_type.builtin_type = Variant::BOOL;

			// Create the result temps first since it's the last to go away.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address equality_test_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address stringy_comp_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address stringy_comp_addr_2 = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address expr_type_addr = codegen.add_temporary();

			// Evaluate expression.
			GDScriptCodeGenerator::Address expr_addr;
			expr_addr = _parse_expression(codegen, r_error, p_pattern->expression);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			// Evaluate expression type.
			Vector<GDScriptCodeGenerator::Address> typeof_args;
			typeof_args.push_back(expr_addr);
			codegen.generator->write_call_utility(expr_type_addr, "typeof", typeof_args);

			// Check type equality.
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, expr_type_addr);

			// Check for String <-> StringName comparison.
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_EQUAL, p_type_addr, type_string_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr_2, Variant::OP_EQUAL, expr_type_addr, type_stringname_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_AND, stringy_comp_addr, stringy_comp_addr_2);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_OR, result_addr, stringy_comp_addr);

			// Check for StringName <-> String comparison.
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_EQUAL, p_type_addr, type_stringname_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr_2, Variant::OP_EQUAL, expr_type_addr, type_string_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_AND, stringy_comp_addr, stringy_comp_addr_2);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_OR, result_addr, stringy_comp_addr);

			codegen.generator->pop_temporary(); // Remove expr_type_addr from stack.
			codegen.generator->pop_temporary(); // Remove stringy_comp_addr_2 from stack.
			codegen.generator->pop_temporary(); // Remove stringy_comp_addr from stack.

			codegen.generator->write_and_left_operand(result_addr);

			// Check value equality.
			codegen.generator->write_binary_operator(equality_test_addr, Variant::OP_EQUAL, p_value_addr, expr_addr);
			codegen.generator->write_and_right_operand(equality_test_addr);

			// AND both type and value equality.
			codegen.generator->write_end_and(result_addr);

			// We don't need the expression temporary anymore.
			if (expr_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}
			codegen.generator->pop_temporary(); // Remove equality_test_addr from stack.

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_ARRAY: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get array type into constant map.
			GDScriptCodeGenerator::Address array_type_addr = codegen.add_constant((int)Variant::ARRAY);

			// Equality is always a boolean.
			GDScriptDataType temp_type;
			temp_type.kind = GDScriptDataType::BUILTIN;
			temp_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, array_type_addr);
			codegen.generator->write_and_left_operand(result_addr);

			// Store pattern length in constant map.
			GDScriptCodeGenerator::Address array_length_addr = codegen.add_constant(p_pattern->rest_used ? p_pattern->array.size() - 1 : p_pattern->array.size());

			// Get value length.
			temp_type.builtin_type = Variant::INT;
			GDScriptCodeGenerator::Address value_length_addr = codegen.add_temporary(temp_type);
			Vector<GDScriptCodeGenerator::Address> len_args;
			len_args.push_back(p_value_addr);
			codegen.generator->write_call_gdscript_utility(value_length_addr, "len", len_args);

			// Test length compatibility.
			temp_type.builtin_type = Variant::BOOL;
			GDScriptCodeGenerator::Address length_compat_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(length_compat_addr, p_pattern->rest_used ? Variant::OP_GREATER_EQUAL : Variant::OP_EQUAL, value_length_addr, array_length_addr);
			codegen.generator->write_and_right_operand(length_compat_addr);

			// AND type and length check.
			codegen.generator->write_end_and(result_addr);

			// Remove length temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// Create temporaries outside the loop so they can be reused.
			GDScriptCodeGenerator::Address element_addr = codegen.add_temporary();
			GDScriptCodeGenerator::Address element_type_addr = codegen.add_temporary();

			// Evaluate element by element.
			for (uint32_t i = 0; i < p_pattern->array.size(); i++) {
				if (p_pattern->array[i]->pattern_type == GDScriptParser::PatternNode::PT_REST) {
					// Don't want to access an extra element of the user array.
					break;
				}

				// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
				codegen.generator->write_and_left_operand(result_addr);

				// Add index to constant map.
				GDScriptCodeGenerator::Address index_addr = codegen.add_constant(i);

				// Get the actual element from the user-sent array.
				codegen.generator->write_get(element_addr, index_addr, p_value_addr);

				// Also get type of element.
				Vector<GDScriptCodeGenerator::Address> typeof_args;
				typeof_args.push_back(element_addr);
				codegen.generator->write_call_utility(element_type_addr, "typeof", typeof_args);

				// Try the pattern inside the element.
				result_addr = _parse_match_pattern(codegen, r_error, p_pattern->array[i], element_addr, element_type_addr, result_addr, false, true);
				if (r_error != OK) {
					return GDScriptCodeGenerator::Address();
				}

				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(result_addr);
			}
			// Remove element temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_DICTIONARY: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get dictionary type into constant map.
			GDScriptCodeGenerator::Address dict_type_addr = codegen.add_constant((int)Variant::DICTIONARY);

			// Equality is always a boolean.
			GDScriptDataType temp_type;
			temp_type.kind = GDScriptDataType::BUILTIN;
			temp_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, dict_type_addr);
			codegen.generator->write_and_left_operand(result_addr);

			// Store pattern length in constant map.
			GDScriptCodeGenerator::Address dict_length_addr = codegen.add_constant(p_pattern->rest_used ? p_pattern->dictionary.size() - 1 : p_pattern->dictionary.size());

			// Get user's dictionary length.
			temp_type.builtin_type = Variant::INT;
			GDScriptCodeGenerator::Address value_length_addr = codegen.add_temporary(temp_type);
			Vector<GDScriptCodeGenerator::Address> func_args;
			func_args.push_back(p_value_addr);
			codegen.generator->write_call_gdscript_utility(value_length_addr, "len", func_args);

			// Test length compatibility.
			temp_type.builtin_type = Variant::BOOL;
			GDScriptCodeGenerator::Address length_compat_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(length_compat_addr, p_pattern->rest_used ? Variant::OP_GREATER_EQUAL : Variant::OP_EQUAL, value_length_addr, dict_length_addr);
			codegen.generator->write_and_right_operand(length_compat_addr);

			// AND type and length check.
			codegen.generator->write_end_and(result_addr);

			// Remove length temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// Create temporaries outside the loop so they can be reused.
			GDScriptCodeGenerator::Address element_addr = codegen.add_temporary();
			GDScriptCodeGenerator::Address element_type_addr = codegen.add_temporary();

			// Evaluate element by element.
			for (const GDScriptParser::PatternNode::Pair &element : p_pattern->dictionary) {
				if (element.value_pattern && element.value_pattern->pattern_type == GDScriptParser::PatternNode::PT_REST) {
					// Ignore rest pattern.
					break;
				}

				// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
				codegen.generator->write_and_left_operand(result_addr);

				// Get the pattern key.
				GDScriptCodeGenerator::Address pattern_key_addr = _parse_expression(codegen, r_error, element.key);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				// Check if pattern key exists in user's dictionary. This will be AND-ed with next result.
				func_args.clear();
				func_args.push_back(pattern_key_addr);
				codegen.generator->write_call(result_addr, p_value_addr, "has", func_args);

				if (element.value_pattern != nullptr) {
					// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
					codegen.generator->write_and_left_operand(result_addr);

					// Get actual value from user dictionary.
					codegen.generator->write_get(element_addr, pattern_key_addr, p_value_addr);

					// Also get type of value.
					func_args.clear();
					func_args.push_back(element_addr);
					codegen.generator->write_call_utility(element_type_addr, "typeof", func_args);

					// Try the pattern inside the value.
					result_addr = _parse_match_pattern(codegen, r_error, element.value_pattern, element_addr, element_type_addr, result_addr, false, true);
					if (r_error != OK) {
						return GDScriptCodeGenerator::Address();
					}
					codegen.generator->write_and_right_operand(result_addr);
					codegen.generator->write_end_and(result_addr);
				}

				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(result_addr);

				// Remove pattern key temporary.
				if (pattern_key_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}

			// Remove element temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_REST:
			// Do nothing.
			return p_previous_test;
			break;
		case GDScriptParser::PatternNode::PT_BIND: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get the bind address.
			GDScriptCodeGenerator::Address bind = codegen.locals[p_pattern->bind->name];

			// Assign value to bound variable.
			codegen.generator->write_assign(bind, p_value_addr);
		}
			[[fallthrough]]; // Act like matching anything too.
		case GDScriptParser::PatternNode::PT_WILDCARD:
			// If this is a fall through we don't want to do this again.
			if (p_pattern->pattern_type != GDScriptParser::PatternNode::PT_BIND) {
				if (p_is_nested) {
					codegen.generator->write_and_left_operand(p_previous_test);
				} else if (!p_is_first) {
					codegen.generator->write_or_left_operand(p_previous_test);
				}
			}
			// This matches anything so just do the same as `if(true)`.
			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the operator with the `true` constant so it works as always matching.
				GDScriptCodeGenerator::Address constant = codegen.add_constant(true);
				codegen.generator->write_and_right_operand(constant);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the operator with the `true` constant so it works as always matching.
				GDScriptCodeGenerator::Address constant = codegen.add_constant(true);
				codegen.generator->write_or_right_operand(constant);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign_true(p_previous_test);
			}
			return p_previous_test;
	}

	_set_error("Compiler bug (please report): Reaching the end of pattern compilation without matching a pattern.", p_pattern);
	r_error = ERR_COMPILATION_FAILED;
	return p_previous_test;
}

List<GDScriptCodeGenerator::Address> GDScriptCompiler::_add_block_locals(CodeGen &codegen, const GDScriptParser::SuiteNode *p_block, GDScriptOptimiser::SiblingSlotPool* p_sibling_pool) {
	List<GDScriptCodeGenerator::Address> addresses;

	///NOTE:!!! this doesn't yet try to reuse stack slots between sibling branches!
	///that's a separate problem for future me
	for (const GDScriptParser::SuiteNode::Local &local : p_block->locals) {
		if (local.type == GDScriptParser::SuiteNode::Local::PARAMETER || local.type == GDScriptParser::SuiteNode::Local::FOR_VARIABLE) {
			// Parameters are added directly from function and loop variables are declared explicitly.
			continue;
		}

		GDScriptDataType type = _gdtype_from_datatype(local.get_datatype(), codegen.script);
		GDScriptCodeGenerator::Address addr;
		bool reused = false;

		if (p_sibling_pool != nullptr) {
			int current_ip = codegen.generator->get_current_ip();
			GDScriptByteCodeGenerator* bytecode_gen = static_cast<GDScriptByteCodeGenerator*>(codegen.generator);
			uint32_t locals_ceiling = bytecode_gen->get_locals_top();
			GDScriptOptimiser::SlotDecision decision = GDScriptOptimiser::try_reuse_slot(*p_sibling_pool, current_ip, /*eligible=*/true, /*floor=*/UINT32_MAX, locals_ceiling);
			if (decision.reused) {
				uint32_t pos = bytecode_gen->reuse_local_slot(local.name, type, decision.existing_stack_pos);
				addr = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::LOCAL_VARIABLE, pos, type);
				codegen.locals[local.name] = addr;
				reused = true;
			}
		}

		if (!reused) {
			addr = codegen.add_local(local.name, type);
		}

		addresses.push_back(addr);
	}
	return addresses;
}

// Avoid keeping in the stack long-lived references to objects, which may prevent `RefCounted` objects from being freed.
void GDScriptCompiler::_clear_block_locals(CodeGen &codegen, const List<GDScriptCodeGenerator::Address> &p_locals, GDScriptOptimiser::SiblingSlotPool* p_sibling_pool) {
	int freed_at_ip = (p_sibling_pool != nullptr) ? codegen.generator->get_current_ip() : -1;
	for (const GDScriptCodeGenerator::Address &local : p_locals) {
		if (local.type.can_contain_object()) {
			codegen.generator->clear_address(local);
		}
		if (p_sibling_pool != nullptr) {
			GDScriptOptimiser::register_freed_slot(*p_sibling_pool, StringName(), local.address, freed_at_ip);
		}
	}
}

Error GDScriptCompiler::_parse_if_chain(CodeGen &codegen, const GDScriptParser::IfNode *p_if, GDScriptOptimiser::SiblingSlotPool* p_pool) {
	Error err = OK;
	GDScriptCodeGenerator* gen = codegen.generator;

	GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, p_if->condition);
	if (err) {
		return err;
	}

	gen->write_if(condition);

	if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
		codegen.generator->pop_temporary();
	}

	err = _parse_block(codegen, p_if->true_block, true, true, p_pool);
	if (err) {
		return err;
	}

	if (p_if->false_block) {
		gen->write_else();

		bool is_elif = p_if->false_block->statements.size() == 1 &&
				p_if->false_block->statements[0]->type == GDScriptParser::Node::IF;

		if (is_elif) {
			gen->clear_temporaries();
			codegen.start_block();
			List<GDScriptCodeGenerator::Address> wrapper_locals = _add_block_locals(codegen, p_if->false_block, p_pool);

			const GDScriptParser::IfNode* elif = static_cast<const GDScriptParser::IfNode*>(p_if->false_block->statements[0]);
			gen->write_newline(elif->start_line);
			err = _parse_if_chain(codegen, elif, p_pool);
			if (err) {
				return err;
			}

			_clear_block_locals(codegen, wrapper_locals, p_pool);
			codegen.end_block();
		} else {
			err = _parse_block(codegen, p_if->false_block, true, true, p_pool);
			if (err) {
				return err;
			}
		}
	}

	gen->write_endif();
	return OK;
}

///only a budget estimate, doesn't exact out bytecode sizes or anything.
///intentionally biased towards undercounting btw
int GDScriptCompiler::_count_ast_nodes(const GDScriptParser::Node* p_node) {
	if (p_node == nullptr) {
		return 0;
	}
	int count = 1;
	switch (p_node->type) {
		case GDScriptParser::Node::SUITE: {
			const GDScriptParser::SuiteNode* suite = static_cast<const GDScriptParser::SuiteNode*>(p_node);
			for (const GDScriptParser::Node* s : suite->statements) {
				count += _count_ast_nodes(s);
			}
		} break;
		case GDScriptParser::Node::IF: {
			const GDScriptParser::IfNode* if_n = static_cast<const GDScriptParser::IfNode*>(p_node);
			count += _count_ast_nodes(if_n->true_block);
			count += _count_ast_nodes(if_n->false_block);
		} break;
		case GDScriptParser::Node::FOR: {
			const GDScriptParser::ForNode* for_n = static_cast<const GDScriptParser::ForNode*>(p_node);
			count += _count_ast_nodes(for_n->loop);
		} break;
		case GDScriptParser::Node::WHILE: {
			const GDScriptParser::WhileNode* while_n = static_cast<const GDScriptParser::WhileNode*>(p_node);
			count += _count_ast_nodes(while_n->loop);
		} break;
		case GDScriptParser::Node::MATCH: {
			const GDScriptParser::MatchNode* match_n = static_cast<const GDScriptParser::MatchNode*>(p_node);
			for (const GDScriptParser::MatchBranchNode* branch : match_n->branches) {
				count += _count_ast_nodes(branch->block);
				count += _count_ast_nodes(branch->guard_body);
			}
		} break;
		default:
			break;
	}
	return count;
}

bool GDScriptCompiler::_no_reachable_subclass_overrides(const StringName& p_base_fqcn, const StringName& p_method_name) {
	RGIndex::ProgramIndexService* index_service = RGIndex::ProgramIndexService::get_singleton();
	if (index_service == nullptr) {
		return false;
	}
	index_service->ensure_populated();
	RGIndex::IndexView view(index_service->get_snapshot(), &inline_deps);
	if (view.raw()->resolve_class_key(p_base_fqcn) == StringName()) {
		return false;
	}
	return view.no_reachable_subclass_overrides(p_base_fqcn, p_method_name);
}

///chokepoint for the entire inline feature! everything inline related sets off here
const GDScriptParser::FunctionNode* GDScriptCompiler::_get_inline_candidate(CodeGen& codegen, GDScript* p_owner_script, const StringName& p_function_name, bool p_is_static_call) {
	///methods of generic classes read their type arguments from the instance they run on! inlining would bake in 
	///the caller's... and you can probs tell why that isn't the most INCREDIBLE idea
	if (p_owner_script != nullptr && p_owner_script->generic_param_count > 0) {
		return nullptr;
	}
	static bool inlining_enabled_cached = false;
	static bool inlining_enabled_resolved = false;
	if (!inlining_enabled_resolved) {
		inlining_enabled_cached = GLOBAL_DEF("reginleif/optimisations/enable_inlining", true);
		inlining_enabled_resolved = true;
	}
	if (!inlining_enabled_cached) {
		return nullptr;
	}

	if (p_owner_script == nullptr) {
		return nullptr;
	}

	const GDScriptParser::ClassNode* class_node = codegen.class_node;
	if (class_node == nullptr) {
		return nullptr;
	}
	GDScriptParser::ClassNode::Member const* member_ptr = nullptr;
	const GDScriptParser::ClassNode* defining_class = class_node;
	while (defining_class != nullptr) {
		if (defining_class->members_indices.has(p_function_name)) {
			uint32_t idx = defining_class->members_indices[p_function_name];
			if (idx < defining_class->members.size()) {
				const GDScriptParser::ClassNode::Member* candidate_member = &defining_class->members[idx];
				if (candidate_member->type == GDScriptParser::ClassNode::Member::FUNCTION) {
					member_ptr = candidate_member;
				}
				break; ///found SOMETHING, don't look further
			}
		}
		if (defining_class->base_type.kind == GDScriptParser::DataType::CLASS) {
			defining_class = defining_class->base_type.class_type;
		} else {
			defining_class = nullptr;
		}
	}
	if (member_ptr == nullptr || member_ptr->type != GDScriptParser::ClassNode::Member::FUNCTION) {
		return nullptr;
	}

	const GDScriptParser::FunctionNode* candidate = member_ptr->function;
	if (candidate == nullptr) {
		return nullptr;
	}
	if (p_is_static_call != candidate->is_static) {
		return nullptr;
	}
	if (candidate->is_coroutine || candidate->is_vararg()) {
		return nullptr;
	}
	if (defining_class != nullptr && defining_class->has_generic_parameters()) {
		return nullptr;
	}
	if (candidate->has_generic_parameters() || _datatype_mentions_generic(candidate->return_type_constraint)) {
		return nullptr;
	}
	for (const GDScriptParser::ParameterNode* parameter : candidate->parameters) {
		if (_datatype_mentions_generic(parameter->type_constraint)) {
			return nullptr;
		}
		if (parameter->type_constraint.is_variant()) {
			return nullptr;
		}
	}

	if (!_no_reachable_subclass_overrides(defining_class->fqcn, p_function_name)) {
		return nullptr;
	}

	{
		if (RGIndex::ProgramIndexService* index_service = RGIndex::ProgramIndexService::get_singleton()) {
			RGIndex::IndexView view(index_service->get_snapshot(), &inline_deps);
			RGIndex::ProgramIndex::MethodHashes hashes;
			view.get_inline_body_hashes(defining_class->fqcn, p_function_name, hashes);
		}
	}

	for (uint32_t i = 0; i < codegen.inline_call_stack.size(); i++) {
		if (codegen.inline_call_stack[i] == candidate) {
			return nullptr;
		}
	}

	if (codegen.inline_call_stack.size() >= INLINE_MAX_DEPTH) {
		return nullptr;
	}

	int candidate_size = _count_ast_nodes(candidate->body);
	if (inline_budget_used + candidate_size > INLINE_BUDGET_MAX) {
		return nullptr;
	}

	return candidate;
}

Error GDScriptCompiler::_emit_inline_call(CodeGen& codegen, const GDScriptParser::FunctionNode* p_target, const Vector<GDScriptCodeGenerator::Address>& p_arguments, const GDScriptCodeGenerator::Address& p_result, int p_call_site_line, GDScriptOptimiser::SiblingSlotPool* p_sibling_pool) {
	Error err = OK;
	GDScriptCodeGenerator* gen = codegen.generator;

	inline_budget_used += _count_ast_nodes(p_target->body);

	DEV_ASSERT(p_target->identifier != nullptr);
	const GDScriptDataType callee_return_type = _gdtype_from_datatype(p_target->return_type_constraint, codegen.script);
	gen->start_inline_call(p_result);
#ifdef DEBUG_ENABLED
	gen->begin_inline_call_debug(p_result, callee_return_type, p_target->identifier->name, codegen.script->get_script_path(), p_call_site_line);
#endif
	codegen.start_block();

	GDScriptOptimiser::SiblingSlotPool inline_pool;
	inline_pool.inline_generation = GDScriptOptimiser::new_inline_generation();

	GDScriptByteCodeGenerator* bytecode_gen = static_cast<GDScriptByteCodeGenerator*>(codegen.generator);
	uint32_t locals_top_before_inline = bytecode_gen->get_locals_top();

	const GDScriptParser::FunctionNode* saved_function_node = codegen.function_node;
	codegen.function_node = p_target;

	codegen.inline_call_stack.push_back(p_target);
	codegen.inline_call_depth++;
	codegen.push_inline_parameters();

	for (uint32_t i = 0; i < p_target->parameters.size() && i < (uint32_t)p_arguments.size(); i++) {
		const GDScriptParser::ParameterNode* param = p_target->parameters[i];
		GDScriptDataType param_type = _gdtype_from_datatype(param->type_constraint, codegen.script);
		GDScriptCodeGenerator::Address local = codegen.add_local(param->identifier->name, param_type);
		if (param_type.kind == GDScriptDataType::BUILTIN && param_type.builtin_type == Variant::ARRAY && param_type.has_container_element_type(0)) {
			gen->write_check_typed_array_arg(local, p_arguments[i], param_type.get_container_element_type(0));
		} else if (param_type.kind == GDScriptDataType::BUILTIN && param_type.builtin_type == Variant::DICTIONARY && param_type.has_container_element_types()) {
			gen->write_check_typed_dictionary_arg(local, p_arguments[i], param_type.get_container_element_type_or_variant(0), param_type.get_container_element_type_or_variant(1));
		} else {
			gen->write_assign_with_conversion(local, p_arguments[i]);
		}
	}

#ifdef DEBUG_ENABLED
	gen->end_inline_call_arguments_debug();
#endif

	for (uint32_t i = (uint32_t)p_arguments.size(); i < p_target->parameters.size(); i++) {
		const GDScriptParser::ParameterNode* param = p_target->parameters[i];
		GDScriptDataType param_type = _gdtype_from_datatype(param->type_constraint, codegen.script);
		GDScriptCodeGenerator::Address local = codegen.add_local(param->identifier->name, param_type);
		gen->write_newline(param->initializer->start_line);
		GDScriptCodeGenerator::Address default_value = _parse_expression(codegen, err, param->initializer);
		if (err) {
			codegen.function_node = saved_function_node;
			codegen.inline_call_depth--;
			codegen.inline_call_stack.resize(codegen.inline_call_stack.size() - 1);
			codegen.pop_inline_parameters();
			return err;
		}
		gen->write_assign_with_conversion(local, default_value);
		if (default_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
			gen->pop_temporary();
		}
	}

	///splice gaming 2026
	err = _parse_block(codegen, p_target->body, /*add_locals=*/true, /*clear_locals=*/true, &inline_pool);

	///snapshot locals at peak, must do it here before end_block() shrinks em
	uint32_t locals_top_peak_inline = bytecode_gen->get_locals_top();

	codegen.function_node = saved_function_node;
	codegen.inline_call_depth--;
	codegen.inline_call_stack.resize(codegen.inline_call_stack.size() - 1);
	codegen.pop_inline_parameters();

	if (err) {
		return err;
	}

	codegen.end_block();

	///sooo the stack frame just collapsed.
	///everything in [locals_top_before_inline, locals_top_peak_inline) is now dead,
	///so we can hand it to the outer sibling pool so the next sibling can reuse those slotsW
	if (p_sibling_pool != nullptr) {
		uint32_t freed_count = locals_top_peak_inline - locals_top_before_inline;
		if (freed_count > 0) {
			int freed_at_ip = gen->get_current_ip();
			GDScriptOptimiser::register_freed_slot_range(*p_sibling_pool, locals_top_before_inline, freed_count, freed_at_ip);
		}
	}

	gen->end_inline_call();
#ifdef DEBUG_ENABLED
	gen->end_inline_call_debug();
#endif
	gen->write_newline(p_call_site_line);

	return OK;
}

Error GDScriptCompiler::_parse_block(CodeGen &codegen, const GDScriptParser::SuiteNode *p_block, bool p_add_locals, bool p_clear_locals, GDScriptOptimiser::SiblingSlotPool* p_sibling_pool) {
	Error err = OK;
	GDScriptCodeGenerator *gen = codegen.generator;
	List<GDScriptCodeGenerator::Address> block_locals;

	gen->clear_temporaries();
	codegen.start_block();

	if (p_add_locals) {
		block_locals = _add_block_locals(codegen, p_block, p_sibling_pool);
	}

	for (const GDScriptParser::Node *s : p_block->statements) {
		gen->write_newline(s->start_line);

		switch (s->type) {
			case GDScriptParser::Node::MATCH: {
				const GDScriptParser::MatchNode *match = static_cast<const GDScriptParser::MatchNode *>(s);

				codegen.start_block(); // Add an extra block, since @special locals belong to the match scope.

				// Evaluate the match expression.
				GDScriptCodeGenerator::Address value = codegen.add_local("@match_value", _gdtype_from_datatype(match->test->type_constraint, codegen.script));
				GDScriptCodeGenerator::Address value_expr = _parse_expression(codegen, err, match->test);
				if (err) {
					return err;
				}

				// Assign to local.
				// TODO: This can be improved by passing the target to parse_expression().
				gen->write_assign(value, value_expr);

				if (value_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}

				// Then, let's save the type of the value in the stack too, so we can reuse for later comparisons.
				GDScriptDataType typeof_type;
				typeof_type.kind = GDScriptDataType::BUILTIN;
				typeof_type.builtin_type = Variant::INT;
				GDScriptCodeGenerator::Address type = codegen.add_local("@match_type", typeof_type);

				Vector<GDScriptCodeGenerator::Address> typeof_args;
				typeof_args.push_back(value);
				gen->write_call_utility(type, "typeof", typeof_args);

				// Now we can actually start testing.
				// For each branch.
				GDScriptOptimiser::SiblingSlotPool match_pool;
				match_pool.inline_generation = GDScriptOptimiser::new_inline_generation();
				for (uint32_t j = 0; j < match->branches.size(); j++) {
					if (j > 0) {
						// Use `else` to not check the next branch after matching.
						gen->write_else();
					}

					const GDScriptParser::MatchBranchNode *branch = match->branches[j];

					codegen.start_block(); // Add an extra block, since binds belong to the match branch scope.

					// Add locals in block before patterns, so temporaries don't use the stack address for binds.
					List<GDScriptCodeGenerator::Address> branch_locals = _add_block_locals(codegen, branch->block, &match_pool);

					gen->write_newline(branch->start_line);

					// For each pattern in branch.
					GDScriptCodeGenerator::Address pattern_result = codegen.add_temporary();
					for (uint32_t k = 0; k < branch->patterns.size(); k++) {
						pattern_result = _parse_match_pattern(codegen, err, branch->patterns[k], value, type, pattern_result, k == 0, false);
						if (err != OK) {
							return err;
						}
					}

					// If there's a guard, check its condition too.
					if (branch->guard_body != nullptr) {
						// Do this first so the guard does not run unless the pattern matched.
						gen->write_and_left_operand(pattern_result);

						// Don't actually use the block for the guard.
						// The binds are already in the locals and we don't want to clear the result of the guard condition before we check the actual match.
						GDScriptCodeGenerator::Address guard_result = _parse_expression(codegen, err, static_cast<GDScriptParser::ExpressionNode *>(branch->guard_body->statements[0]));
						if (err) {
							return err;
						}

						gen->write_and_right_operand(guard_result);
						gen->write_end_and(pattern_result);

						if (guard_result.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
							codegen.generator->pop_temporary();
						}
					}

					// Check if pattern did match.
					gen->write_if(pattern_result);

					// Remove the result from stack.
					gen->pop_temporary();

					// Parse the branch block.
					err = _parse_block(codegen, branch->block, false); // Don't add locals again.
					if (err) {
						return err;
					}

					_clear_block_locals(codegen, branch_locals, &match_pool);

					codegen.end_block(); // Get out of extra block for binds.
				}

				// End all nested `if`s.
				for (uint32_t j = 0; j < match->branches.size(); j++) {
					gen->write_endif();
				}

				codegen.end_block(); // Get out of extra block for match's @special locals.
			} break;
			case GDScriptParser::Node::IF: {
				const GDScriptParser::IfNode *if_n = static_cast<const GDScriptParser::IfNode *>(s);

				GDScriptOptimiser::SiblingSlotPool if_pool;
				if_pool.inline_generation = GDScriptOptimiser::new_inline_generation();

				err = _parse_if_chain(codegen, if_n, &if_pool);
				if (err) {
					return err;
				}
			} break;
			case GDScriptParser::Node::FOR: {
				const GDScriptParser::ForNode *for_n = static_cast<const GDScriptParser::ForNode *>(s);

				// Add an extra block, since the iterator and @special locals belong to the loop scope.
				// Also we use custom logic to clear block locals.
				codegen.start_block();

				GDScriptCodeGenerator::Address iterator = codegen.add_local(for_n->variable->name, _gdtype_from_datatype(for_n->variable->type_constraint, codegen.script));

				// Optimize `range()` call to not allocate an array.
				GDScriptParser::CallNode *range_call = nullptr;
				if (for_n->list && for_n->list->type == GDScriptParser::Node::CALL) {
					GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(for_n->list);
					if (call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
						if (static_cast<GDScriptParser::IdentifierNode *>(call->callee)->name == "range") {
							range_call = call;
						}
					}
				}

				gen->start_for(iterator.type, _gdtype_from_datatype(for_n->list->type_constraint, codegen.script), range_call != nullptr);

				if (range_call != nullptr) {
					Vector<GDScriptCodeGenerator::Address> args;
					args.resize(range_call->arguments.size());

					for (int j = 0; j < args.size(); j++) {
						args.write[j] = _parse_expression(codegen, err, range_call->arguments[j]);
						if (err) {
							return err;
						}
					}

					switch (args.size()) {
						case 1:
							gen->write_for_range_assignment(codegen.add_constant(0), args[0], codegen.add_constant(1));
							break;
						case 2:
							gen->write_for_range_assignment(args[0], args[1], codegen.add_constant(1));
							break;
						case 3:
							gen->write_for_range_assignment(args[0], args[1], args[2]);
							break;
						default:
							_set_error(R"*(Analyzer bug: Wrong "range()" argument count.)*", range_call);
							return ERR_BUG;
					}

					for (int j = 0; j < args.size(); j++) {
						if (args[j].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
							codegen.generator->pop_temporary();
						}
					}
				} else {
					GDScriptCodeGenerator::Address list = _parse_expression(codegen, err, for_n->list);
					if (err) {
						return err;
					}

					gen->write_for_list_assignment(list);

					if (list.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
				}

				gen->write_for(iterator, for_n->use_conversion_assign, range_call != nullptr);
				if (!iterator.type.trait_names.is_empty()) {
					gen->write_assign(iterator, iterator);
				}

				// Loop variables must be cleared even when `break`/`continue` is used.
				List<GDScriptCodeGenerator::Address> loop_locals = _add_block_locals(codegen, for_n->loop, p_sibling_pool);

				//_clear_block_locals(codegen, loop_locals); // Inside loop, before block - for `continue`. // TODO

				err = _parse_block(codegen, for_n->loop, false); // Don't add locals again.
				if (err) {
					return err;
				}

				gen->write_endfor(range_call != nullptr);

				_clear_block_locals(codegen, loop_locals, p_sibling_pool); // Outside loop, after block - for `break` and normal exit.

				codegen.end_block(); // Get out of extra block for loop iterator, @special locals, and custom locals clearing.
			} break;
			case GDScriptParser::Node::WHILE: {
				const GDScriptParser::WhileNode *while_n = static_cast<const GDScriptParser::WhileNode *>(s);

				codegen.start_block(); // Add an extra block, since we use custom logic to clear block locals.

				gen->start_while_condition();

				GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, while_n->condition);
				if (err) {
					return err;
				}

				gen->write_while(condition);

				if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}

				// Loop variables must be cleared even when `break`/`continue` is used.
				List<GDScriptCodeGenerator::Address> loop_locals = _add_block_locals(codegen, while_n->loop, p_sibling_pool);

				//_clear_block_locals(codegen, loop_locals); // Inside loop, before block - for `continue`. // TODO

				err = _parse_block(codegen, while_n->loop, false); // Don't add locals again.
				if (err) {
					return err;
				}

				gen->write_endwhile();

				_clear_block_locals(codegen, loop_locals, p_sibling_pool); // Outside loop, after block - for `break` and normal exit.

				codegen.end_block(); // Get out of extra block for custom locals clearing.
			} break;
			case GDScriptParser::Node::BREAK: {
				gen->write_break();
			} break;
			case GDScriptParser::Node::CONTINUE: {
				gen->write_continue();
			} break;
			case GDScriptParser::Node::RETURN: {
				const GDScriptParser::ReturnNode *return_n = static_cast<const GDScriptParser::ReturnNode *>(s);

				GDScriptCodeGenerator::Address return_value;
				bool wrote_into_target = false;
				///all chill when inlined (don't jump)
				const bool is_tail = codegen.function_node != nullptr && p_block == codegen.function_node->body &&
						s == p_block->statements[p_block->statements.size() - 1];

				if (return_n->return_value != nullptr) {
					bool is_void_function = false;
					if (codegen.function_node != nullptr) {
						const GDScriptDataType function_return_type = _gdtype_from_datatype(codegen.function_node->return_type_constraint, codegen.script);
						is_void_function = function_return_type.kind == GDScriptDataType::BUILTIN && function_return_type.builtin_type == Variant::NIL;
					}
					bool is_call = return_n->return_value->type == GDScriptParser::Node::CALL;
					bool return_as_root = is_void_function && is_call;

					if (codegen.inline_call_depth > 0 && !return_n->void_return && !return_n->return_value->is_constant &&
							return_n->return_value->type == GDScriptParser::Node::BINARY_OPERATOR) {
						const GDScriptParser::BinaryOpNode* binary = static_cast<const GDScriptParser::BinaryOpNode*>(return_n->return_value);
						const GDScriptCodeGenerator::Address target = gen->get_inline_return_target();
						const GDScriptDataType type = _gdtype_from_datatype(binary->type_constraint, codegen.script);
						if (binary->operation != GDScriptParser::BinaryOpNode::OP_LOGIC_AND && binary->operation != GDScriptParser::BinaryOpNode::OP_LOGIC_OR &&
								target.mode == GDScriptCodeGenerator::Address::TEMPORARY &&
								type.kind == GDScriptDataType::BUILTIN && target.type.kind == GDScriptDataType::BUILTIN && type.builtin_type == target.type.builtin_type) {
							GDScriptCodeGenerator::Address left = _parse_expression(codegen, err, binary->left_operand);
							if (err) {
								return err;
							}
							GDScriptCodeGenerator::Address right = _parse_expression(codegen, err, binary->right_operand);
							if (err) {
								return err;
							}
							gen->write_binary_operator(target, binary->variant_op, left, right);
							if (right.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
								gen->pop_temporary();
							}
							if (left.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
								gen->pop_temporary();
							}
							return_value = target;
							wrote_into_target = true;
						}
					}

					if (!wrote_into_target) {
						return_value = _parse_expression(codegen, err, return_n->return_value, return_as_root);
						if (err) {
							return err;
						}
					}
				}

				bool is_inline_return = codegen.inline_call_depth > 0;

				if (return_n->void_return) {
					if (is_inline_return) {
						gen->write_inline_return(codegen.add_constant(Variant()), false, is_tail);
					} else {
						gen->write_return(codegen.add_constant(Variant()), false);
					}

				///always force typed return for dicts
				} else {
					bool use_conversion = return_n->use_conversion;
					if (codegen.function_node) {
						const GDScriptDataType function_return_type = _gdtype_from_datatype(codegen.function_node->return_type_constraint, codegen.script);
						if (function_return_type.kind == GDScriptDataType::BUILTIN &&
								function_return_type.builtin_type == Variant::DICTIONARY &&
								function_return_type.has_container_element_types()) {
							use_conversion = true;
						}
					}
					if (is_inline_return) {
						gen->write_inline_return(return_value, use_conversion, is_tail);
					} else {
						gen->write_return(return_value, use_conversion);
					}
				}

				if (!wrote_into_target && return_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			} break;
			case GDScriptParser::Node::ASSERT: {
#ifdef DEBUG_ENABLED
				const GDScriptParser::AssertNode *as = static_cast<const GDScriptParser::AssertNode *>(s);

				GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, as->condition);
				if (err) {
					return err;
				}

				GDScriptCodeGenerator::Address message;

				if (as->message) {
					message = _parse_expression(codegen, err, as->message);
					if (err) {
						return err;
					}
				}
				gen->write_assert(condition, message);

				if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
				if (message.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
#endif
			} break;
			case GDScriptParser::Node::BREAKPOINT: {
#ifdef DEBUG_ENABLED
				gen->write_breakpoint();
#endif
			} break;
			case GDScriptParser::Node::VARIABLE: {
				const GDScriptParser::VariableNode *lv = static_cast<const GDScriptParser::VariableNode *>(s);
				// Should be already in stack when the block began.
				GDScriptCodeGenerator::Address local = codegen.locals[lv->identifier->name];
				GDScriptDataType local_type = _gdtype_from_datatype(lv->type_constraint, codegen.script);

				bool initialized = false;
				if (lv->initializer != nullptr) {
					GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, err, lv->initializer);
					if (err) {
						return err;
					}
					if (lv->use_conversion_assign) {
						gen->write_assign_with_conversion(local, src_address);
					} else {
						gen->write_assign(local, src_address);
					}
					if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
					initialized = true;
				} else if (local_type.kind == GDScriptDataType::BUILTIN || codegen.generator->is_local_dirty(local)) {
					// Initialize with default for the type. Built-in types must always be cleared (they cannot be `null`).
					// Objects and untyped variables are assigned to `null` only if the stack address has been reused and not cleared.
					codegen.generator->clear_address(local);
					initialized = true;
				}

				// Don't check `is_local_dirty()` since the variable must be assigned to `null` **on each iteration**.
				if (!initialized && p_block->is_in_loop) {
					codegen.generator->clear_address(local);
				}
			} break;
			case GDScriptParser::Node::CONSTANT: {
				// Local constants.
				const GDScriptParser::ConstantNode *lc = static_cast<const GDScriptParser::ConstantNode *>(s);
				if (!lc->initializer->is_constant) {
					_set_error("Local constant must have a constant value as initializer.", lc->initializer);
					return ERR_PARSE_ERROR;
				}

				codegen.add_local_constant(lc->identifier->name, lc->initializer->reduced_value);
			} break;
			case GDScriptParser::Node::PASS:
				// Nothing to do.
				break;
			default: {
				// Expression.
				if (s->is_expression()) {
					GDScriptCodeGenerator::Address expr = _parse_expression(codegen, err, static_cast<const GDScriptParser::ExpressionNode *>(s), true);
					if (err) {
						return err;
					}
					if (expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
				} else {
					_set_error("Compiler bug (please report): unexpected node in parse tree while parsing statement.", s); // Unreachable code.
					return ERR_INVALID_DATA;
				}
			} break;
		}

		gen->clear_temporaries();
	}

	if (p_add_locals && p_clear_locals) {
		_clear_block_locals(codegen, block_locals, p_sibling_pool);
	}

	codegen.end_block();
	return OK;
}

GDScriptFunction *GDScriptCompiler::_parse_function(Error &r_error, GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser::FunctionNode *p_func, bool p_for_ready, bool p_for_lambda, bool p_func_is_native_impl_method, const LocalVector<const GDScriptParser::FunctionNode*>* p_enclosing_inline_stack, int p_enclosing_inline_budget_used) {
	r_error = OK;
	CodeGen codegen;
	codegen.generator = memnew(GDScriptByteCodeGenerator);
	inline_budget_used = p_enclosing_inline_budget_used;

	struct ReifiedScope {
		const GDScriptParser::FunctionNode*& function_slot;
		const GDScriptParser::ClassNode*& class_slot;
		const GDScriptParser::FunctionNode* previous_function;
		const GDScriptParser::ClassNode* previous_class;
		ReifiedScope(const GDScriptParser::FunctionNode*& p_function_slot, const GDScriptParser::ClassNode*& p_class_slot, const GDScriptParser::FunctionNode* p_function, const GDScriptParser::ClassNode* p_class) :
				function_slot(p_function_slot), class_slot(p_class_slot), previous_function(p_function_slot), previous_class(p_class_slot) {
			
			function_slot = p_function;
			class_slot = p_class;
		}
		~ReifiedScope() {
			function_slot = previous_function;
			class_slot = previous_class;
		}
	};
	const bool can_reify = !p_for_lambda && !p_func_is_native_impl_method;
	ReifiedScope reified_scope(reified_generic_function, reified_generic_class,
			p_for_lambda ? reified_generic_function : ((p_func != nullptr && p_func->has_generic_parameters()) ? p_func : nullptr),
			p_for_lambda ? reified_generic_class : ((can_reify && p_class != nullptr && p_class->generic_parameters.size() > 0 && !(p_func != nullptr && p_func->is_static)) ? p_class : nullptr));

	codegen.class_node = p_class;
	codegen.script = p_script;
	codegen.function_node = p_func;

	if (p_enclosing_inline_stack != nullptr) {
		codegen.inline_call_stack = *p_enclosing_inline_stack;
	}

	///seed the recursion guard with p_func itself before compiling its body
	///so you don't inline yourself within yourself lol
	if (p_func != nullptr) {
		codegen.inline_call_stack.push_back(p_func);
	}

	StringName func_name;
	bool is_abstract = false;
	bool is_static = false;
	MethodInfo method_info;
	Variant rpc_config;

	GDScriptDataType return_type;
	return_type.kind = GDScriptDataType::BUILTIN;
	return_type.builtin_type = Variant::NIL;

	if (p_func) {
		if (p_func->identifier) {
			func_name = p_func->identifier->name;
		} else {
			func_name = "<anonymous lambda>";
		}
		is_abstract = p_func->is_abstract;
		is_static = p_func->is_static;
		rpc_config = p_func->rpc_config;

		// TODO: `_gdtype_from_datatype()` always uses `Variant` for coroutines, so we compensate for that here.
		// Perhaps the behavior of `_gdtype_from_datatype()` should be changed instead?
		GDScriptParser::DataType type = p_func->return_type_constraint;
		type.is_coroutine = false;
		return_type = _gdtype_from_datatype(type, p_script);

		if (func_name == GDScriptLanguage::get_singleton()->strings._init) {
			// TODO: The analyzer and editor use the current class instead of `void` as the return type for `_init()`.
			// We should clear up the confusion between `new()` and `_init()` to remove the special handling here.

			GDScriptParser::DataType void_type;
			void_type.kind = GDScriptParser::DataType::BUILTIN;
			void_type.builtin_type = Variant::NIL;
			void_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;

			method_info.return_val = void_type.to_property_info(String());
		} else {
			method_info.return_val = p_func->return_type_constraint.to_property_info(String());
		}
	} else {
		if (p_for_ready) {
			func_name = "@implicit_ready";
		} else {
			func_name = "@implicit_new";
		}
	}

	codegen.function_name = func_name;
	method_info.name = func_name;

	codegen.is_static = is_static;
	if (is_abstract) {
		method_info.flags |= METHOD_FLAG_VIRTUAL_REQUIRED;
	}
	if (is_static) {
		method_info.flags |= METHOD_FLAG_STATIC;
	}

	codegen.generator->write_start(p_script, func_name, is_static, rpc_config, return_type);

	int optional_parameters = 0;
	GDScriptCodeGenerator::Address vararg_addr;

	if (p_func_is_native_impl_method) {
		///implicit leading `self` slot. untyped (Variant), no default, invisible to method_info
		///so reflection/autocomplete/error/whatever_the_fuck messages never show this.
		///codegen.parameters gets an entry keyed by a name no GDScript identifier
		///can ever collide with.
		GDScriptDataType self_type; ///VARIANT kind by default
		uint32_t self_addr = codegen.generator->add_parameter("@impl_self", false, self_type);
		codegen.parameters[StringName("@impl_self")] = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::FUNCTION_PARAMETER, self_addr, self_type);
		codegen.is_native_impl_method = true;
	}

	if (p_func) {
		for (const GDScriptParser::ParameterNode *parameter : p_func->parameters) {
			GDScriptDataType par_type = _gdtype_from_datatype(parameter->type_constraint, p_script);
			uint32_t par_addr = codegen.generator->add_parameter(parameter->identifier->name, parameter->initializer != nullptr, par_type);
			codegen.parameters[parameter->identifier->name] = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::FUNCTION_PARAMETER, par_addr, par_type);

			method_info.arguments.push_back(parameter->type_constraint.to_property_info(parameter->identifier->name));

			if (parameter->initializer != nullptr) {
				optional_parameters++;
			}
		}

		if (p_func->is_vararg()) {
			vararg_addr = codegen.add_local(p_func->rest_parameter->identifier->name, _gdtype_from_datatype(p_func->rest_parameter->type_constraint, codegen.script));
			method_info.flags |= METHOD_FLAG_VARARG;
		}

		method_info.default_arguments.append_array(p_func->default_arg_values);
	}

	if (p_for_lambda) {
		int count = reified_generic_class != nullptr ? reified_generic_class->generic_parameters.size() : 0;
		count += reified_generic_function != nullptr ? reified_generic_function->generic_parameters.size() : 0;
		if (count > 0) {
			codegen.generator->write_load_type_args(count);
		}
	} else {
		if (reified_generic_class != nullptr) {
			codegen.generator->write_load_instance_type_args(reified_generic_class->generic_parameters.size());
		}
		if (reified_generic_function != nullptr) {
			codegen.generator->write_load_type_args(reified_generic_function->generic_parameters.size());
		}
	}

	// Parse initializer if applies.
	bool is_implicit_initializer = !p_for_ready && !p_func && !p_for_lambda;
	bool is_initializer = p_func && !p_for_lambda && p_func->identifier->name == GDScriptLanguage::get_singleton()->strings._init;
	bool is_implicit_ready = !p_func && p_for_ready;

	if (!p_for_lambda && is_implicit_initializer) {
		// Initialize the default values for typed variables before anything.
		// This avoids crashes if they are accessed with validated calls before being properly initialized.
		// It may happen with out-of-order access or with `@onready` variables.
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
				continue;
			}

			const GDScriptParser::VariableNode *field = member.variable;
			if (field->is_static) {
				continue;
			}

			GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
			if (field_type.has_type()) {
				codegen.generator->write_newline(field->start_line);

				GDScriptCodeGenerator::Address dst_address(GDScriptCodeGenerator::Address::MEMBER, codegen.script->member_indices[field->identifier->name].index, field_type);

				if (field_type.builtin_type == Variant::ARRAY && field_type.has_container_element_type(0)) {
					codegen.generator->write_construct_typed_array(dst_address, field_type.get_container_element_type(0), Vector<GDScriptCodeGenerator::Address>());
				} else if (field_type.builtin_type == Variant::DICTIONARY && field_type.has_container_element_types()) {
					codegen.generator->write_construct_typed_dictionary(dst_address, field_type.get_container_element_type_or_variant(0),
							field_type.get_container_element_type_or_variant(1), Vector<GDScriptCodeGenerator::Address>());
				} else if (field_type.kind == GDScriptDataType::BUILTIN) {
					codegen.generator->write_construct(dst_address, field_type.builtin_type, Vector<GDScriptCodeGenerator::Address>());
				}
				// The `else` branch is for objects, in such case we leave it as `null`.
			}
		}
	}

	if (!p_for_lambda && (is_implicit_initializer || is_implicit_ready)) {
		// Initialize class fields.
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
				continue;
			}
			const GDScriptParser::VariableNode *field = member.variable;
			if (field->is_static) {
				continue;
			}

			if (field->onready != is_implicit_ready) {
				// Only initialize in `@implicit_ready()`.
				continue;
			}

			if (field->initializer) {
				codegen.generator->write_newline(field->initializer->start_line);

				GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, r_error, field->initializer, false, true);
				if (r_error) {
					memdelete(codegen.generator);
					return nullptr;
				}

				GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
				GDScriptCodeGenerator::Address dst_address(GDScriptCodeGenerator::Address::MEMBER, codegen.script->member_indices[field->identifier->name].index, field_type);

				if (field->use_conversion_assign) {
					codegen.generator->write_assign_with_conversion(dst_address, src_address);
				} else {
					codegen.generator->write_assign(dst_address, src_address);
				}
				if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}
		}
	}

	// Parse default argument code if applies.
	if (p_func) {
		if (optional_parameters > 0) {
			codegen.generator->start_parameters();
			for (uint32_t i = p_func->parameters.size() - optional_parameters; i < p_func->parameters.size(); i++) {
				const GDScriptParser::ParameterNode *parameter = p_func->parameters[i];
				GDScriptCodeGenerator::Address src_addr = _parse_expression(codegen, r_error, parameter->initializer);
				if (r_error) {
					memdelete(codegen.generator);
					return nullptr;
				}
				GDScriptCodeGenerator::Address dst_addr = codegen.parameters[parameter->identifier->name];
				codegen.generator->write_assign_default_parameter(dst_addr, src_addr, parameter->use_conversion_assign);
				if (src_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}
			codegen.generator->end_parameters();
		}

		// No need to reset locals at the end of the function, the stack will be cleared anyway.
		r_error = _parse_block(codegen, p_func->body, true, false);
		if (r_error) {
			memdelete(codegen.generator);
			return nullptr;
		}
	}

#ifdef DEBUG_ENABLED
	if (EngineDebugger::is_active()) {
		String signature;
		// Path.
		if (!p_script->get_script_path().is_empty()) {
			signature += p_script->get_script_path();
		}
		// Location.
		if (p_func) {
			signature += "::" + itos(p_func->body->start_line);
		} else {
			signature += "::0";
		}

		// Function and class.

		if (p_class->identifier) {
			signature += "::" + String(p_class->identifier->name) + "." + String(func_name);
		} else {
			signature += "::" + String(func_name);
		}

		if (p_for_lambda) {
			signature += "(lambda)";
		}

		codegen.generator->set_signature(signature);
	}
#endif

	if (p_func) {
		codegen.generator->set_initial_line(p_func->start_line);
	} else {
		codegen.generator->set_initial_line(0);
	}

	GDScriptFunction *gd_function = codegen.generator->write_end();

	if (is_initializer) {
		p_script->initializer = gd_function;
	} else if (is_implicit_initializer) {
		p_script->implicit_initializer = gd_function;
	} else if (is_implicit_ready) {
		p_script->implicit_ready = gd_function;
	}

	if (p_func && p_func->is_vararg()) {
		gd_function->_vararg_index = vararg_addr.address;
	}

	gd_function->method_info = method_info;

	///native impl methods get a mangled key from the caller to avoid same-name collisions
	///across different impl targets clobbering each other and leaking away the old pointer
	///how'd i even realise that happened? across the course of 4 fucking hours that's how
	///thank you valgrind thank you c++ and the non-existence of a Pin<Ptr>
	if (!is_implicit_initializer && !is_implicit_ready && !p_for_lambda && !p_func_is_native_impl_method) {
		p_script->member_functions[func_name] = gd_function;

		if (!is_static) {
			// Cache for fast access.
			if (func_name == GDScriptLanguage::get_singleton()->strings._get) {
				p_script->_get_function = gd_function;
			} else if (func_name == GDScriptLanguage::get_singleton()->strings._set) {
				p_script->_set_function = gd_function;
			}
		}
	}

	memdelete(codegen.generator);

	return gd_function;
}

GDScriptFunction *GDScriptCompiler::_make_static_initializer(Error &r_error, GDScript *p_script, const GDScriptParser::ClassNode *p_class) {
	r_error = OK;
	CodeGen codegen;
	codegen.generator = memnew(GDScriptByteCodeGenerator);

	codegen.class_node = p_class;
	codegen.script = p_script;

	StringName func_name = SNAME("@static_initializer");
	bool is_static = true;
	Variant rpc_config;

	GDScriptDataType return_type;
	return_type.kind = GDScriptDataType::BUILTIN;
	return_type.builtin_type = Variant::NIL;

	codegen.function_name = func_name;
	codegen.is_static = is_static;
	codegen.generator->write_start(p_script, func_name, is_static, rpc_config, return_type);

	// The static initializer is always called on the same class where the static variables are defined,
	// so the CLASS address (current class) can be used instead of `codegen.add_constant(p_script)`.
	GDScriptCodeGenerator::Address class_addr(GDScriptCodeGenerator::Address::CLASS);

	// Initialize the default values for typed variables before anything.
	// This avoids crashes if they are accessed with validated calls before being properly initialized.
	// It may happen with out-of-order access or with `@onready` variables.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
			continue;
		}

		const GDScriptParser::VariableNode *field = member.variable;
		if (!field->is_static) {
			continue;
		}

		GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
		if (field_type.has_type()) {
			codegen.generator->write_newline(field->start_line);

			if (field_type.builtin_type == Variant::ARRAY && field_type.has_container_element_type(0)) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct_typed_array(temp, field_type.get_container_element_type(0), Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			} else if (field_type.builtin_type == Variant::DICTIONARY && field_type.has_container_element_types()) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct_typed_dictionary(temp, field_type.get_container_element_type_or_variant(0),
						field_type.get_container_element_type_or_variant(1), Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			} else if (field_type.kind == GDScriptDataType::BUILTIN) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct(temp, field_type.builtin_type, Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			}
			// The `else` branch is for objects, in such case we leave it as `null`.
		}
	}

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		// Initialize static fields.
		if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
			continue;
		}
		const GDScriptParser::VariableNode *field = member.variable;
		if (!field->is_static) {
			continue;
		}

		if (field->initializer) {
			codegen.generator->write_newline(field->initializer->start_line);

			GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, r_error, field->initializer, false, true);
			if (r_error) {
				memdelete(codegen.generator);
				return nullptr;
			}

			GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);

			if (field->use_conversion_assign) {
				codegen.generator->write_assign_with_conversion(temp, src_address);
			} else {
				codegen.generator->write_assign(temp, src_address);
			}
			if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}

			codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
			codegen.generator->pop_temporary();
		}
	}

	if (p_script->has_method(GDScriptLanguage::get_singleton()->strings._static_init)) {
		codegen.generator->write_newline(p_class->start_line);
		codegen.generator->write_call(GDScriptCodeGenerator::Address(), class_addr, GDScriptLanguage::get_singleton()->strings._static_init, Vector<GDScriptCodeGenerator::Address>());
	}

#ifdef DEBUG_ENABLED
	if (EngineDebugger::is_active()) {
		String signature;
		// Path.
		if (!p_script->get_script_path().is_empty()) {
			signature += p_script->get_script_path();
		}
		// Location.
		signature += "::0";

		// Function and class.

		if (p_class->identifier) {
			signature += "::" + String(p_class->identifier->name) + "." + String(func_name);
		} else {
			signature += "::" + String(func_name);
		}

		codegen.generator->set_signature(signature);
	}
#endif

	codegen.generator->set_initial_line(p_class->start_line);

	GDScriptFunction *gd_function = codegen.generator->write_end();

	memdelete(codegen.generator);

	return gd_function;
}

Error GDScriptCompiler::_parse_setter_getter(GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser::VariableNode *p_variable, bool p_is_setter) {
	Error err = OK;

	GDScriptParser::FunctionNode *function;

	if (p_is_setter) {
		function = p_variable->setter;
	} else {
		function = p_variable->getter;
	}

	_parse_function(err, p_script, p_class, function);

	return err;
}

// Prepares given script, and inner class scripts, for compilation. It populates class members and
// initializes method RPC info for its base classes first, then for itself, then for inner classes.
// WARNING: This function cannot initiate compilation of other classes, or it will result in
// cyclic dependency issues.
Error GDScriptCompiler::_prepare_compilation(GDScript *p_script, const GDScriptParser::ClassNode *p_class, bool p_keep_state) {
	p_script->generic_param_count = p_class->generic_parameters.size();
	if (parsed_classes.has(p_script)) {
		return OK;
	}

	if (parsing_classes.has(p_script)) {
		String class_name = p_class->identifier ? String(p_class->identifier->name) : p_class->fqcn;
		_set_error(vformat(R"(Cyclic class reference for "%s".)", class_name), p_class);
		return ERR_PARSE_ERROR;
	}

	parsing_classes.insert(p_script);

#ifdef DEBUG_ENABLED
	p_script->old_member_indices = p_script->member_indices;
#endif // DEBUG_ENABLED

	p_script->clearing = true;

	p_script->cancel_pending_functions(true);

	p_script->native = Ref<GDScriptNativeClass>();
	p_script->base = Ref<GDScript>();
	p_script->members.clear();

	// This makes possible to clear script constants and member_functions without heap-use-after-free errors.
	HashMap<StringName, Variant> constants;
	for (const KeyValue<StringName, Variant> &E : p_script->constants) {
		constants.insert(E.key, E.value);
	}
	p_script->constants.clear();
	constants.clear();
	HashMap<StringName, GDScriptFunction *> member_functions;
	for (const KeyValue<StringName, GDScriptFunction *> &E : p_script->member_functions) {
		member_functions.insert(E.key, E.value);
	}
	p_script->member_functions.clear();
	for (const KeyValue<StringName, GDScriptFunction *> &E : member_functions) {
		memdelete(E.value);
	}
	member_functions.clear();

	p_script->static_variables.clear();

	memdelete(p_script->implicit_initializer);
	memdelete(p_script->implicit_ready);
	memdelete(p_script->static_initializer);

	p_script->member_functions.clear();
	p_script->_get_function = nullptr;
	p_script->_set_function = nullptr;
	p_script->member_indices.clear();
	p_script->static_variables_indices.clear();
	p_script->static_variables.clear();
	p_script->_signals.clear();
	p_script->initializer = nullptr;
	p_script->implicit_initializer = nullptr;
	p_script->implicit_ready = nullptr;
	p_script->static_initializer = nullptr;
	p_script->rpc_config.clear();
	p_script->lambda_info.clear();
#ifdef TOOLS_ENABLED
	p_script->generic_param_names.clear();
	p_script->base_generic_args.clear();
#endif // TOOLS_ENABLED

	p_script->clearing = false;

	p_script->tool = parser->is_tool();
	p_script->_is_abstract = p_class->is_abstract;

	p_script->attach_to_base = StringName();
	p_script->attach_to_traits.clear();
	if (p_class->attach_to_base.is_set()) {
		const GDScriptParser::DataType& attach_base = p_class->attach_to_base;
		if (attach_base.kind == GDScriptParser::DataType::NATIVE) {
			p_script->attach_to_base = attach_base.native_type;
		} else if (attach_base.kind == GDScriptParser::DataType::CLASS && attach_base.class_type != nullptr) {
			const StringName global = attach_base.class_type->get_global_name();
			p_script->attach_to_base = global != StringName() ? global : (attach_base.class_type->identifier ? attach_base.class_type->identifier->name : StringName());
		}
	}
	
	for (const StringName& trait_name : p_class->attach_to_traits) {
		p_script->attach_to_traits.push_back(trait_name);
	}

	p_script->sibling_deps.clear();
	for (const GDScriptParser::ClassNode::Member& member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::VARIABLE || member.variable->sibling_dep == GDScriptParser::VariableNode::SIBLING_NONE) {
			continue;
		}
		const GDScriptParser::DataType& dep_type = member.variable->type_constraint;
		StringName type_name;
		if (dep_type.kind == GDScriptParser::DataType::NATIVE) {
			type_name = dep_type.native_type;
		} else if (dep_type.kind == GDScriptParser::DataType::CLASS && dep_type.class_type != nullptr) {
			type_name = dep_type.class_type->get_global_name();
		}
		if (type_name == StringName()) {
			continue;
		}
		GDScript::SiblingDep dep;
		dep.member = member.variable->identifier->name;
		dep.type = type_name;
		dep.required = member.variable->sibling_dep == GDScriptParser::VariableNode::SIBLING_REQUIRED;
		p_script->sibling_deps.push_back(dep);
	}

	if (p_script->local_name != StringName()) {
		if (GDScriptAnalyzer::class_exists(p_script->local_name)) {
			_set_error(vformat(R"(The class "%s" shadows a native class)", p_script->local_name), p_class);
			return ERR_ALREADY_EXISTS;
		}
	}

	GDScriptDataType base_type = _gdtype_from_datatype(p_class->base_type, p_script, false);

	if (base_type.native_type == StringName()) {
		_set_error(vformat(R"(Parser bug (please report): Empty native type in base class "%s")", p_script->path), p_class);
		return ERR_BUG;
	}

	int native_idx = GDScriptLanguage::get_singleton()->get_global_map()[base_type.native_type];

	p_script->native = GDScriptLanguage::get_singleton()->get_global_array()[native_idx];
	if (p_script->native.is_null()) {
		_set_error("Compiler bug (please report): script native type is null.", nullptr);
		return ERR_BUG;
	}

	// Inheritance
	switch (base_type.kind) {
		case GDScriptDataType::NATIVE:
			// Nothing more to do.
			break;
		case GDScriptDataType::GDSCRIPT: {
			Ref<GDScript> base = Ref<GDScript>(base_type.script_type);
			if (base.is_null()) {
				_set_error("Compiler bug (please report): base script type is null.", nullptr);
				return ERR_BUG;
			}

			if (main_script->has_class(base.ptr())) {
				RETURN_IF_ERROR(_prepare_compilation(base.ptr(), p_class->base_type.class_type, p_keep_state));
			} else if (!base->is_script_valid()) {
				String base_qualified_name = base->fully_qualified_name;
				String base_path = base->path;

				Error err = OK;
				Ref<GDScript> base_root = GDScriptCache::get_shallow_script(base_path, err, p_script->path);
				if (err) {
					_set_error(vformat(R"(Could not parse base class "%s" from "%s": %s)", base_qualified_name, base_path, error_names[err]), nullptr);
					return err;
				}
				if (base_root.is_valid()) {
					base = Ref<GDScript>(base_root->find_class(base_qualified_name));
				}
				if (base.is_null()) {
					_set_error(vformat(R"(Could not find class "%s" in "%s".)", base_qualified_name, base_path), nullptr);
					return ERR_COMPILATION_FAILED;
				}

				err = _prepare_compilation(base.ptr(), p_class->base_type.class_type, p_keep_state);
				if (err) {
					_set_error(vformat(R"(Could not populate class members of base class "%s" in "%s".)", base_qualified_name, base_path), nullptr);
					return err;
				}
			}

			p_script->base = base;
			p_script->member_indices = base->member_indices;

#ifdef TOOLS_ENABLED
			for (const GDScriptParser::IdentifierNode* param : p_class->generic_parameters) {
				if (param != nullptr) {
					p_script->generic_param_names.push_back(param->name);
				}
			}
			for (const KeyValue<StringName, GDScriptParser::DataType>& E : p_class->base_type.generic_type_bindings) {
				p_script->base_generic_args[E.key] = StringName(E.value.to_property_info_hint_string());
			}
#endif // TOOLS_ENABLED

			HashMap<StringName, PropertyInfo> specialized_exports;
			collect_specialized_generic_exports(p_class, specialized_exports);
			for (const KeyValue<StringName, PropertyInfo>& E : specialized_exports) {
				HashMap<StringName, GDScript::MemberInfo>::Iterator mi = p_script->member_indices.find(E.key);
				if (mi) {
					PropertyInfo& info = mi->value.property_info;
					info.type = E.value.type;
					info.hint = E.value.hint;
					info.hint_string = E.value.hint_string;
					info.class_name = E.value.class_name;
					info.usage = E.value.usage | PROPERTY_USAGE_SCRIPT_VARIABLE;
				}
			}
		} break;
		default: {
			_set_error("Parser bug (please report): invalid inheritance.", nullptr);
			return ERR_BUG;
		} break;
	}

	// Duplicate RPC information from base GDScript
	// Base script isn't valid because it should not have been compiled yet, but the reference contains relevant info.
	if (base_type.kind == GDScriptDataType::GDSCRIPT && p_script->base.is_valid()) {
		p_script->rpc_config = p_script->base->rpc_config.duplicate();
	}

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		switch (member.type) {
			case GDScriptParser::ClassNode::Member::VARIABLE: {
				const GDScriptParser::VariableNode *variable = member.variable;
				StringName name = variable->identifier->name;

				GDScript::MemberInfo minfo;
				switch (variable->property) {
					case GDScriptParser::VariableNode::PROP_NONE:
						break; // Nothing to do.
					case GDScriptParser::VariableNode::PROP_SETGET:
						if (variable->setter_pointer != nullptr) {
							minfo.setter = variable->setter_pointer->name;
						}
						if (variable->getter_pointer != nullptr) {
							minfo.getter = variable->getter_pointer->name;
						}
						break;
					case GDScriptParser::VariableNode::PROP_INLINE:
						if (variable->setter != nullptr) {
							minfo.setter = "@" + variable->identifier->name + "_setter";
						}
						if (variable->getter != nullptr) {
							minfo.getter = "@" + variable->identifier->name + "_getter";
						}
						break;
				}

				const GDScriptParser::DataType variable_type = variable->type_constraint;
				const GDScriptParser::ClassNode* previous_class = reified_generic_class;
				if (!variable->is_static && p_class->generic_parameters.size() > 0) {
					reified_generic_class = p_class;
				}
				minfo.data_type = _gdtype_from_datatype(variable_type, p_script);
				reified_generic_class = previous_class;

				PropertyInfo prop_info = variable_type.to_property_info(name);
				PropertyInfo export_info = variable->export_info;

				if (variable->exported) {
					if (!minfo.data_type.has_type()) {
						prop_info.type = export_info.type;
						prop_info.class_name = export_info.class_name;
					}
					prop_info.hint = export_info.hint;
					prop_info.hint_string = export_info.hint_string;
					prop_info.usage = export_info.usage;

					///
					if ((export_info.usage & PROPERTY_USAGE_GENERIC) != 0) {
						const PropertyInfo resolved_type_info = variable_type.to_property_info(name);
						if (resolved_type_info.type != Variant::NIL) {
							prop_info.type = resolved_type_info.type;
							prop_info.class_name = resolved_type_info.class_name;
						}
						if (resolved_type_info.hint != PROPERTY_HINT_NONE || !resolved_type_info.hint_string.is_empty()) {
							prop_info.hint = resolved_type_info.hint;
							prop_info.hint_string = resolved_type_info.hint_string;
						}
						prop_info.usage |= resolved_type_info.usage;
					}

				} else {
					// Enum hint doesn't really belong to the data type information, so we don't want to add it to
					// `GDScriptParser::DataType::to_property_info()`. However, we still want to add this metadata
					// for unexported properties so they display nicely in the Remote Tree Inspector.
					if (variable_type.kind == GDScriptParser::DataType::ENUM && !variable_type.is_meta_type) {
						prop_info.hint = PROPERTY_HINT_ENUM;

						String enum_hint_string;
						bool first = true;
						for (const KeyValue<StringName, int64_t> &E : variable_type.enum_values) {
							if (first) {
								first = false;
							} else {
								enum_hint_string += ",";
							}
							enum_hint_string += E.key.string().capitalize().xml_escape();
							enum_hint_string += ":";
							enum_hint_string += String::num_int64(E.value).xml_escape();
						}

						prop_info.hint_string = enum_hint_string;
					}
				}
				prop_info.usage |= PROPERTY_USAGE_SCRIPT_VARIABLE;
				minfo.property_info = prop_info;

				if (variable->is_static) {
					minfo.index = p_script->static_variables_indices.size();
					p_script->static_variables_indices[name] = minfo;
				} else {
					minfo.index = p_script->member_indices.size();
					p_script->member_indices[name] = minfo;
					p_script->members.insert(name);
				}

#ifdef TOOLS_ENABLED
				if (variable->initializer != nullptr && variable->initializer->is_constant) {
					p_script->member_default_values[name] = variable->initializer->reduced_value;
					GDScriptCompiler::convert_to_initializer_type(p_script->member_default_values[name], variable);
				} else {
					p_script->member_default_values.erase(name);
				}
#endif
			} break;

			case GDScriptParser::ClassNode::Member::CONSTANT: {
				const GDScriptParser::ConstantNode *constant = member.constant;
				StringName name = constant->identifier->name;

				p_script->constants.insert(name, constant->initializer->reduced_value);
			} break;

			case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
				const GDScriptParser::EnumNode::Value &enum_value = member.enum_value;
				StringName name = enum_value.identifier->name;

				p_script->constants.insert(name, enum_value.value);
			} break;

			case GDScriptParser::ClassNode::Member::SIGNAL: {
				const GDScriptParser::SignalNode *signal = member.signal;
				StringName name = signal->identifier->name;

				p_script->_signals[name] = signal->method_info;
			} break;

			case GDScriptParser::ClassNode::Member::ENUM: {
				const GDScriptParser::EnumNode *enum_n = member.m_enum;
				StringName name = enum_n->identifier->name;

				p_script->constants.insert(name, enum_n->dictionary);
			} break;

			case GDScriptParser::ClassNode::Member::GROUP: {
				const GDScriptParser::AnnotationNode *annotation = member.annotation;
				// Avoid name conflict. See GH-78252.
				StringName name = vformat("@group_%d_%s", p_script->members.size(), annotation->export_info.name);

				// This is not a normal member, but we need this to keep indices in order.
				GDScript::MemberInfo minfo;
				minfo.index = p_script->member_indices.size();

				PropertyInfo prop_info;
				prop_info.name = annotation->export_info.name;
				prop_info.usage = annotation->export_info.usage;
				prop_info.hint_string = annotation->export_info.hint_string;
				minfo.property_info = prop_info;

				p_script->member_indices[name] = minfo;
				p_script->members.insert(name);
			} break;

			case GDScriptParser::ClassNode::Member::FUNCTION: {
				const GDScriptParser::FunctionNode *function_n = member.function;

				Variant config = function_n->rpc_config;
				if (config.get_type() != Variant::NIL) {
					p_script->rpc_config[function_n->identifier->name] = config;
				}
			} break;
			default:
				break; // Nothing to do here.
		}
	}

	p_script->static_variables.resize(p_script->static_variables_indices.size());

	parsed_classes.insert(p_script);
	parsing_classes.erase(p_script);

	// Populate inner classes.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != member.CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;
		Ref<GDScript> &subclass = p_script->subclasses[name];
		GDScript *subclass_ptr = subclass.ptr();

		// Subclass might still be parsing, just skip it
		if (!parsing_classes.has(subclass_ptr)) {
			RETURN_IF_ERROR(_prepare_compilation(subclass_ptr, inner_class, p_keep_state));
		}

		p_script->constants.insert(name, subclass); //once parsed, goes to the list of constants
	}

	return OK;
}

Error GDScriptCompiler::_compile_class(GDScript* p_script, const GDScriptParser::ClassNode* p_class, bool p_keep_state) {
	p_script->base_type_args.clear();
	if (p_class->base_type.kind == GDScriptParser::DataType::CLASS && p_class->base_type.class_type != nullptr && p_class->base_type.class_type->generic_parameters.size() > 0) {
		
		const GDScriptParser::ClassNode* previous_class = reified_generic_class;
		const GDScriptParser::FunctionNode* previous_function = reified_generic_function;
		reified_generic_class = p_class;
		reified_generic_function = nullptr;

		for (const GDScriptParser::IdentifierNode* generic_param : p_class->base_type.class_type->generic_parameters) {
			const GDScriptParser::DataType* binding = p_class->base_type.generic_type_bindings.getptr(generic_param->name);
			const GDScriptDataType argument = binding != nullptr ? _type_argument_from_datatype(*binding, p_script) : GDScriptDataType();
			p_script->base_type_args.push_back(argument.make_element_validator());
		}

		reified_generic_class = previous_class;
		reified_generic_function = previous_function;
	}

	///compile impl-provided methods!  these are funcs from `impl Trait for X` blocks, stashed by
	///the trait analyzer onto the ImplNode itself since we've got no analyzer handle of our own :sob:
	///what the fuck is this architecture
	for (const GDScriptParser::ImplNode* impl_node : p_class->impls) {
		if (impl_node == nullptr || impl_node->resolved_gd_impl.is_null()) {
			continue; ///impl failed analysis earlier, nothing valid to compile
		}

		const GDScriptParser::DataType& impl_target = impl_node->resolved_gd_impl->impl_target_type;
		ImplTargetScope impl_target_scope(current_impl_target, impl_target);

		bool is_builtin_target = impl_target.kind == GDScriptParser::DataType::BUILTIN;
		bool is_enum_target = impl_target.kind == GDScriptParser::DataType::ENUM;
		bool is_native_class_target = impl_target.kind == GDScriptParser::DataType::NATIVE;
		bool is_native_impl_target = is_builtin_target || is_enum_target || is_native_class_target;
		HashSet<StringName> explicit_impl_methods;
		for (const GDScriptParser::FunctionNode* impl_method_node : impl_node->methods) {
			if (impl_method_node == nullptr || impl_method_node->identifier == nullptr) {
				continue;
			}
			const StringName method_name = impl_method_node->identifier->name;
			explicit_impl_methods.insert(method_name);
			Error err = OK;
			GDScriptFunction* impl_function = _parse_function(err, p_script, p_class, impl_method_node, false, false, is_native_impl_target && !impl_method_node->is_static);
			if (err) {
				return err;
			}

			if (is_builtin_target) {
				impl_function->set_is_native_impl_method(!impl_function->is_static());
				///mangle the key so two impls of the same method for different targets
				///don't overwrite each other in member_functions and fuckup the old pointer
				StringName mangled_key = StringName("@impl:builtin:" + itos((int)impl_target.builtin_type) + "::" + String(method_name));
				p_script->member_functions[mangled_key] = impl_function;
				GDScriptLanguage::get_singleton()->register_native_impl_method(impl_target.builtin_type, method_name, impl_function);
			} else if (is_enum_target) {
				impl_function->set_is_native_impl_method(!impl_function->is_static());
				StringName mangled_key = StringName("@impl:enum:" + String(impl_target.native_type) + "::" + String(method_name));
				p_script->member_functions[mangled_key] = impl_function;
				GDScriptLanguage::get_singleton()->register_enum_impl_method(impl_target.native_type, method_name, impl_function);
			} else if (is_native_class_target) {
				impl_function->set_is_native_impl_method(!impl_function->is_static());
				StringName mangled_key = StringName("@impl:native:" + String(impl_target.native_type) + "::" + String(method_name));
				p_script->member_functions[mangled_key] = impl_function;
				GDScriptLanguage::get_singleton()->register_native_class_impl_method(impl_target.native_type, method_name, impl_function);
			}
			///class-target impls: _parse_function() already inserted ts with func_name, which is
			///fine since a class only ever has one impl per method name (analyzser enforces that) ((or at least it should))
		}

		if (impl_node->trait_name != nullptr) {
			Error trait_err = OK;
			Ref<GDScriptTrait> gd_trait = GDScriptCache::get_cached_trait(
					GDScriptCache::get_global_trait_path(impl_node->trait_name->name),
					impl_node->trait_name->name,
					trait_err,
					parser->get_script_path());
			if (trait_err == OK && gd_trait.is_valid()) {
				for (const KeyValue<StringName, Ref<GDScriptTraitSignatureSnapshot>>& E : impl_node->resolved_gd_impl->provided_signatures) {
					if (explicit_impl_methods.has(E.key)) {
						continue;
					}
					GDScriptParser::FunctionNode* const* default_method_node = gd_trait->default_methods.getptr(E.key);
					if (default_method_node == nullptr) {
						continue;
					}
					Error err = OK;
					GDScriptFunction* impl_function = _parse_function(err, p_script, p_class, *default_method_node, false, false, is_native_impl_target && !(*default_method_node)->is_static);
					if (err) {
						return err;
					}

					if (is_builtin_target) {
						impl_function->set_is_native_impl_method(!impl_function->is_static());
						StringName mangled_key = StringName("@impl:builtin:" + itos((int)impl_target.builtin_type) + "::" + String(E.key));
						p_script->member_functions[mangled_key] = impl_function;
						GDScriptLanguage::get_singleton()->register_native_impl_method(impl_target.builtin_type, E.key, impl_function);
					} else if (is_enum_target) {
						impl_function->set_is_native_impl_method(!impl_function->is_static());
						StringName mangled_key = StringName("@impl:enum:" + String(impl_target.native_type) + "::" + String(E.key));
						p_script->member_functions[mangled_key] = impl_function;
						GDScriptLanguage::get_singleton()->register_enum_impl_method(impl_target.native_type, E.key, impl_function);
					} else if (is_native_class_target) {
						impl_function->set_is_native_impl_method(!impl_function->is_static());
						StringName mangled_key = StringName("@impl:native:" + String(impl_target.native_type) + "::" + String(E.key));
						p_script->member_functions[mangled_key] = impl_function;
						GDScriptLanguage::get_singleton()->register_native_class_impl_method(impl_target.native_type, E.key, impl_function);
					}
				}
			}
		}
	}

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == member.FUNCTION) {
			const GDScriptParser::FunctionNode *function = member.function;
			Error err = OK;
			_parse_function(err, p_script, p_class, function);
			if (err) {
				return err;
			}
		} else if (member.type == member.VARIABLE) {
			const GDScriptParser::VariableNode *variable = member.variable;
			if (variable->property == GDScriptParser::VariableNode::PROP_INLINE) {
				if (variable->setter != nullptr) {
					RETURN_IF_ERROR(_parse_setter_getter(p_script, p_class, variable, true));
				}
				if (variable->getter != nullptr) {
					RETURN_IF_ERROR(_parse_setter_getter(p_script, p_class, variable, false));
				}
			}
		}
	}

	{
		// Create `@implicit_new()` special function in any case.
		Error err = OK;
		_parse_function(err, p_script, p_class, nullptr);
		if (err) {
			return err;
		}
	}

	if (p_class->onready_used) {
		// Create `@implicit_ready()` special function.
		Error err = OK;
		_parse_function(err, p_script, p_class, nullptr, true);
		if (err) {
			return err;
		}
	}

	if (p_class->has_static_data) {
		Error err = OK;
		GDScriptFunction *func = _make_static_initializer(err, p_script, p_class);
		p_script->static_initializer = func;
		if (err) {
			return err;
		}
	}

#ifdef DEBUG_ENABLED

	//validate instances if keeping state

	if (p_keep_state) {
		for (GDScriptInstance &instance : p_script->instances) {
			instance.reload_members();
		}
	}
#endif //DEBUG_ENABLED

	has_static_data = p_class->has_static_data;

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;
		GDScript *subclass = p_script->subclasses[name].ptr();

		RETURN_IF_ERROR(_compile_class(subclass, inner_class, p_keep_state));

		has_static_data = has_static_data || inner_class->has_static_data;
	}

	p_script->_static_default_init();

#ifdef DEBUG_ENABLED
	p_script->old_member_indices.clear();
#endif // DEBUG_ENABLED

	p_script->valid = true;
	return OK;
}

static bool _object_export_hint(const GDScriptParser::DataType& p_type, PropertyHint& r_hint, String& r_hint_string) {
	if (p_type.is_meta_type || (p_type.kind != GDScriptParser::DataType::CLASS && p_type.kind != GDScriptParser::DataType::NATIVE && p_type.kind != GDScriptParser::DataType::SCRIPT)) {
		return false;
	}
	if (ClassDB::is_parent_class(p_type.native_type, SNAME("Resource"))) {
		r_hint = PROPERTY_HINT_RESOURCE_TYPE;
	} else if (ClassDB::is_parent_class(p_type.native_type, SNAME("Node"))) {
		r_hint = PROPERTY_HINT_NODE_TYPE;
	} else {
		return false;
	}
	r_hint_string = p_type.to_property_info_hint_string();
	return true;
}

static String _enum_hint_string(const GDScriptParser::DataType& p_enum) {
	String result;
	bool first = true;
	for (const KeyValue<StringName, int64_t>& E : p_enum.enum_values) {
		if (!first) {
			result += ",";
		}
		first = false;
		result += E.key.string().capitalize().xml_escape();
		result += ":";
		result += String::num_int64(E.value).xml_escape();
	}
	return result;
}

static bool _container_element_prefix(const GDScriptParser::DataType& p_element, String& r_prefix) {
	PropertyHint hint = PROPERTY_HINT_NONE;
	String hint_string;

	if (p_element.is_variant()) {
		r_prefix = itos(Variant::NIL) + ":";
		return true;
	}

	if (_object_export_hint(p_element, hint, hint_string)) {
		r_prefix = itos(Variant::OBJECT) + "/" + itos(hint) + ":" + hint_string;
		return true;
	}

	if (p_element.kind == GDScriptParser::DataType::ENUM && !p_element.is_meta_type) {
		r_prefix = itos(Variant::INT) + "/" + itos(PROPERTY_HINT_ENUM) + ":" + _enum_hint_string(p_element);
		return true;
	}

	if (p_element.kind == GDScriptParser::DataType::BUILTIN && p_element.builtin_type != Variant::NIL) {
		if (p_element.builtin_type == Variant::ARRAY && p_element.has_container_element_type(0)) {
			String inner_prefix;
			if (!_container_element_prefix(p_element.get_container_element_type(0), inner_prefix)) {
				return false; ///inner is still open
			}
			r_prefix = itos(Variant::ARRAY) + "/" + itos(PROPERTY_HINT_TYPE_STRING) + ":" + inner_prefix;
			return true;
		}

		if (p_element.builtin_type == Variant::DICTIONARY && p_element.has_container_element_types()) {
			String nested_key_prefix;
			String nested_value_prefix;
			if (!_container_element_prefix(p_element.get_container_element_type_or_variant(0), nested_key_prefix) ||
					!_container_element_prefix(p_element.get_container_element_type_or_variant(1), nested_value_prefix)) {
				return false;
			}
			r_prefix = itos(Variant::DICTIONARY) + "/" + itos(PROPERTY_HINT_TYPE_STRING) + ":" + nested_key_prefix + ";" + nested_value_prefix;
			return true;
		}
		r_prefix = itos(p_element.builtin_type) + ":";
		return true;
	}

	return false;
}

static bool _specialize_generic_export(PropertyInfo& r_info, const GDScriptParser::DataType& p_declared, const HashMap<StringName, GDScriptParser::DataType>& p_bindings) {
	const GDScriptParser::DataType resolved = GDScriptAnalyzer::substitute_generic_bindings(p_declared, p_bindings);

	const uint32_t cleaned_usage = r_info.usage & ~(uint32_t)(PROPERTY_USAGE_GENERIC | PROPERTY_USAGE_NIL_IS_VARIANT);

	PropertyHint hint = PROPERTY_HINT_NONE;
	String hint_string;

	if (_object_export_hint(resolved, hint, hint_string)) {
		r_info.type = Variant::OBJECT;
		r_info.hint = hint;
		r_info.hint_string = hint_string;
		r_info.class_name = StringName();
		r_info.usage = cleaned_usage;
		return true;
	}

	if (resolved.kind == GDScriptParser::DataType::BUILTIN && resolved.builtin_type == Variant::ARRAY && resolved.has_container_element_type(0)) {
		String prefix;
		if (!_container_element_prefix(resolved.get_container_element_type(0), prefix)) {
			return false;
		}
		r_info.type = Variant::ARRAY;
		r_info.hint = PROPERTY_HINT_TYPE_STRING;
		r_info.hint_string = prefix;
		r_info.class_name = StringName();
		r_info.usage = PROPERTY_USAGE_DEFAULT;
		return true;
	}

	if (resolved.kind == GDScriptParser::DataType::BUILTIN && resolved.builtin_type == Variant::DICTIONARY && resolved.has_container_element_types()) {
		String key_prefix;
		String value_prefix;
		if (!_container_element_prefix(resolved.get_container_element_type_or_variant(0), key_prefix) ||
				!_container_element_prefix(resolved.get_container_element_type_or_variant(1), value_prefix)) {
			return false;
		}
		///from the parser's layout: "<key prefix>;<value prefix>"
		r_info.type = Variant::DICTIONARY;
		r_info.hint = PROPERTY_HINT_TYPE_STRING;
		r_info.hint_string = key_prefix + ";" + value_prefix;
		r_info.class_name = StringName();
		r_info.usage = PROPERTY_USAGE_DEFAULT;
		return true;
	}

	///bare T that resolved to an enum
	if (p_declared.kind == GDScriptParser::DataType::GENERIC_TYPE && resolved.kind == GDScriptParser::DataType::ENUM && !resolved.is_meta_type) {
		r_info.type = Variant::INT;
		r_info.hint = PROPERTY_HINT_ENUM;
		r_info.hint_string = _enum_hint_string(resolved);
		r_info.class_name = String(resolved.native_type).replace("::", ".");
		r_info.usage = cleaned_usage | PROPERTY_USAGE_CLASS_IS_ENUM;
		return true;
	}

	///bare T that resolved to a builtin like int
	if (p_declared.kind == GDScriptParser::DataType::GENERIC_TYPE && resolved.kind == GDScriptParser::DataType::BUILTIN && resolved.builtin_type != Variant::NIL) {
		r_info.type = resolved.builtin_type;
		r_info.hint = PROPERTY_HINT_NONE;
		r_info.hint_string = String();
		r_info.class_name = StringName();
		r_info.usage = cleaned_usage;
		return true;
	}

	return false;
}

void GDScriptCompiler::collect_specialized_generic_exports(const GDScriptParser::ClassNode* p_class, HashMap<StringName, PropertyInfo>& r_specialized) {
	ERR_FAIL_NULL(p_class);

	HashMap<StringName, GDScriptParser::DataType> bindings(p_class->base_type.generic_type_bindings);
	const GDScriptParser::ClassNode* ancestor = p_class->base_type.class_type;

	while (ancestor != nullptr) {
		if (!bindings.is_empty()) {
			for (const GDScriptParser::ClassNode::Member& member : ancestor->members) {
				if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
					continue;
				}
				const GDScriptParser::VariableNode* variable = member.variable;
				if (!variable->exported || variable->is_static || (variable->export_info.usage & PROPERTY_USAGE_GENERIC) == 0) {
					continue;
				}
				PropertyInfo info = variable->export_info;
				if (_specialize_generic_export(info, variable->type_constraint, bindings)) {
					r_specialized[variable->identifier->name] = info;
				}
			}
		}

		HashMap<StringName, GDScriptParser::DataType> next_bindings;
		for (const KeyValue<StringName, GDScriptParser::DataType>& E : ancestor->base_type.generic_type_bindings) {
			next_bindings[E.key] = bindings.is_empty() ? E.value : GDScriptAnalyzer::substitute_generic_bindings(E.value, bindings);
		}
		bindings = next_bindings;
		ancestor = ancestor->base_type.class_type;
	}
}

void GDScriptCompiler::convert_to_initializer_type(Variant &p_variant, const GDScriptParser::VariableNode *p_node) {
	// Set p_variant to the value of p_node's initializer, with the type of p_node's variable.
	GDScriptParser::DataType member_t = p_node->type_constraint;
	GDScriptParser::DataType init_t = p_node->initializer->type_constraint;
	if (member_t.is_hard_type() && init_t.is_hard_type() &&
			member_t.kind == GDScriptParser::DataType::BUILTIN && init_t.kind == GDScriptParser::DataType::BUILTIN) {
		if (Variant::can_convert_strict(init_t.builtin_type, member_t.builtin_type)) {
			const Variant *v = &p_node->initializer->reduced_value;
			Callable::CallError ce;
			Variant::construct(member_t.builtin_type, p_variant, &v, 1, ce);
		}
	}
}

void GDScriptCompiler::make_scripts(GDScript *p_script, const GDScriptParser::ClassNode *p_class, bool p_keep_state) {
	p_script->fully_qualified_name = p_class->fqcn;
	p_script->local_name = p_class->identifier ? p_class->identifier->name : StringName();
	p_script->global_name = p_class->get_global_name();
	p_script->simplified_icon_path = p_class->simplified_icon_path;

	HashMap<StringName, Ref<GDScript>> old_subclasses;

	if (p_keep_state) {
		old_subclasses = p_script->subclasses;
	}

	p_script->subclasses.clear();

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;

		Ref<GDScript> subclass;

		if (old_subclasses.has(name)) {
			subclass = old_subclasses[name];
		} else {
			subclass = GDScriptLanguage::get_singleton()->get_orphan_subclass(inner_class->fqcn);
		}

		if (subclass.is_null()) {
			subclass.instantiate();
		}

		subclass->_owner = p_script;
		subclass->path = p_script->path;
		p_script->subclasses.insert(name, subclass);

		make_scripts(subclass.ptr(), inner_class, p_keep_state);
	}
}

GDScriptCompiler::FunctionLambdaInfo GDScriptCompiler::_get_function_replacement_info(GDScriptFunction *p_func, int p_index, int p_depth, GDScriptFunction *p_parent_func) {
	FunctionLambdaInfo info;
	info.function = p_func;
	info.parent = p_parent_func;
	info.script = p_func->get_script();
	info.name = p_func->get_name();
	info.line = p_func->_initial_line;
	info.index = p_index;
	info.depth = p_depth;
	info.capture_count = 0;
	info.use_self = false;
	info.arg_count = p_func->_argument_count;
	info.default_arg_count = p_func->_default_arg_count;
	info.sublambdas = _get_function_lambda_replacement_info(p_func, p_depth, p_parent_func);

	ERR_FAIL_NULL_V(info.script, info);
	GDScript::LambdaInfo *extra_info = info.script->lambda_info.getptr(p_func);
	if (extra_info != nullptr) {
		info.capture_count = extra_info->capture_count;
		info.use_self = extra_info->use_self;
	} else {
		info.capture_count = 0;
		info.use_self = false;
	}

	return info;
}

Vector<GDScriptCompiler::FunctionLambdaInfo> GDScriptCompiler::_get_function_lambda_replacement_info(GDScriptFunction *p_func, int p_depth, GDScriptFunction *p_parent_func) {
	Vector<FunctionLambdaInfo> result;
	// Only scrape the lambdas inside p_func.
	for (int i = 0; i < p_func->lambdas.size(); ++i) {
		result.push_back(_get_function_replacement_info(p_func->lambdas[i], i, p_depth + 1, p_func));
	}
	return result;
}

GDScriptCompiler::ScriptLambdaInfo GDScriptCompiler::_get_script_lambda_replacement_info(GDScript *p_script) {
	ScriptLambdaInfo info;

	if (p_script->implicit_initializer) {
		info.implicit_initializer_info = _get_function_lambda_replacement_info(p_script->implicit_initializer);
	}
	if (p_script->implicit_ready) {
		info.implicit_ready_info = _get_function_lambda_replacement_info(p_script->implicit_ready);
	}
	if (p_script->static_initializer) {
		info.static_initializer_info = _get_function_lambda_replacement_info(p_script->static_initializer);
	}

	for (const KeyValue<StringName, GDScriptFunction *> &E : p_script->member_functions) {
		info.member_function_infos.insert(E.key, _get_function_lambda_replacement_info(E.value));
	}

	for (const KeyValue<StringName, Ref<GDScript>> &KV : p_script->get_subclasses()) {
		info.subclass_info.insert(KV.key, _get_script_lambda_replacement_info(KV.value.ptr()));
	}

	return info;
}

bool GDScriptCompiler::_do_function_infos_match(const FunctionLambdaInfo &p_old_info, const FunctionLambdaInfo *p_new_info) {
	if (p_new_info == nullptr) {
		return false;
	}

	if (p_new_info->capture_count != p_old_info.capture_count || p_new_info->use_self != p_old_info.use_self) {
		return false;
	}

	int old_required_arg_count = p_old_info.arg_count - p_old_info.default_arg_count;
	int new_required_arg_count = p_new_info->arg_count - p_new_info->default_arg_count;
	if (new_required_arg_count > old_required_arg_count || p_new_info->arg_count < old_required_arg_count) {
		return false;
	}

	return true;
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const FunctionLambdaInfo &p_old_info, const FunctionLambdaInfo *p_new_info) {
	ERR_FAIL_COND(r_replacements.has(p_old_info.function));
	if (!_do_function_infos_match(p_old_info, p_new_info)) {
		p_new_info = nullptr;
	}

	r_replacements.insert(p_old_info.function, p_new_info != nullptr ? p_new_info->function : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.sublambdas, p_new_info != nullptr ? &p_new_info->sublambdas : nullptr);
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const Vector<FunctionLambdaInfo> &p_old_infos, const Vector<FunctionLambdaInfo> *p_new_infos) {
	for (int i = 0; i < p_old_infos.size(); ++i) {
		const FunctionLambdaInfo &old_info = p_old_infos[i];
		const FunctionLambdaInfo *new_info = nullptr;
		if (p_new_infos != nullptr && p_new_infos->size() == p_old_infos.size()) {
			// For now only attempt if the size is the same.
			new_info = &p_new_infos->get(i);
		}
		_get_function_ptr_replacements(r_replacements, old_info, new_info);
	}
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const ScriptLambdaInfo &p_old_info, const ScriptLambdaInfo *p_new_info) {
	_get_function_ptr_replacements(r_replacements, p_old_info.implicit_initializer_info, p_new_info != nullptr ? &p_new_info->implicit_initializer_info : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.implicit_ready_info, p_new_info != nullptr ? &p_new_info->implicit_ready_info : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.static_initializer_info, p_new_info != nullptr ? &p_new_info->static_initializer_info : nullptr);

	for (const KeyValue<StringName, Vector<FunctionLambdaInfo>> &old_kv : p_old_info.member_function_infos) {
		_get_function_ptr_replacements(r_replacements, old_kv.value, p_new_info != nullptr ? p_new_info->member_function_infos.getptr(old_kv.key) : nullptr);
	}
	for (int i = 0; i < p_old_info.other_function_infos.size(); ++i) {
		const FunctionLambdaInfo &old_other_info = p_old_info.other_function_infos[i];
		const FunctionLambdaInfo *new_other_info = nullptr;
		if (p_new_info != nullptr && p_new_info->other_function_infos.size() == p_old_info.other_function_infos.size()) {
			// For now only attempt if the size is the same.
			new_other_info = &p_new_info->other_function_infos[i];
		}
		// Needs to be called on all old lambdas, even if there's no replacement.
		_get_function_ptr_replacements(r_replacements, old_other_info, new_other_info);
	}
	for (const KeyValue<StringName, ScriptLambdaInfo> &old_kv : p_old_info.subclass_info) {
		const ScriptLambdaInfo &old_subinfo = old_kv.value;
		const ScriptLambdaInfo *new_subinfo = p_new_info != nullptr ? p_new_info->subclass_info.getptr(old_kv.key) : nullptr;
		_get_function_ptr_replacements(r_replacements, old_subinfo, new_subinfo);
	}
}

Error GDScriptCompiler::compile(const GDScriptParser *p_parser, GDScript *p_script, bool p_keep_state) {
	err_line = -1;
	err_column = -1;
	error = "";
	parser = p_parser;
	main_script = p_script;
	inline_deps.clear();

	const GDScriptParser::ClassNode* root = parser->get_tree();

	///traits are contracts only, yeah, i know, so they don't get ordinary script classes,
	///but their builtin/native/script-class-target impl methods still need bytecode registered
	///before another script can call 3.yap(), node.yap(), or demo.yap() at runtime. make sure that happens in here
	if (parser->is_trait_script()) {
		const GDScriptParser::TraitNode* trait = parser->get_trait_tree();
		if (trait != nullptr && root != nullptr) {
			for (const GDScriptParser::ImplNode* impl_node : trait->impls) {
				if (impl_node == nullptr || impl_node->resolved_gd_impl.is_null()) {
					continue;
				}

				const GDScriptParser::DataType& impl_target = impl_node->resolved_gd_impl->impl_target_type;
				ImplTargetScope impl_target_scope(current_impl_target, impl_target);
				bool is_builtin_target = impl_target.kind == GDScriptParser::DataType::BUILTIN;
				bool is_enum_target = impl_target.kind == GDScriptParser::DataType::ENUM;
				bool is_native_class_target = impl_target.kind == GDScriptParser::DataType::NATIVE;
				bool is_script_class_target = impl_target.kind == GDScriptParser::DataType::CLASS && impl_target.class_type != nullptr;
				if (!is_builtin_target && !is_enum_target && !is_native_class_target && !is_script_class_target) {
					continue;
				}

				HashSet<StringName> explicit_impl_methods;
				auto compile_and_register_impl_method = [&](const GDScriptParser::FunctionNode* p_impl_method_node, const StringName& p_method_name) -> Error {
					Error err = OK;
					GDScriptFunction* impl_function = _parse_function(err, p_script, root, p_impl_method_node, false, false, !p_impl_method_node->is_static);
					if (err) {
						return err;
					}
					impl_function->set_is_native_impl_method(!impl_function->is_static());

					///mangle format: @impl:<target>::<method>
					String target_key_str;
					if (is_builtin_target) {
						target_key_str = "builtin:" + itos((int)impl_target.builtin_type);
					} else if (is_enum_target) {
						target_key_str = "enum:" + String(impl_target.native_type);
					} else if (is_native_class_target) {
						target_key_str = "native:" + String(impl_target.native_type);
					} else {
						target_key_str = "class:" + impl_target.class_type->fqcn;
					}
					StringName mangled_key = StringName("@impl:" + target_key_str + "::" + String(p_method_name));
					p_script->member_functions[mangled_key] = impl_function;

					if (is_builtin_target) {
						GDScriptLanguage::get_singleton()->register_native_impl_method(impl_target.builtin_type, p_method_name, impl_function);
					} else if (is_enum_target) {
						GDScriptLanguage::get_singleton()->register_enum_impl_method(impl_target.native_type, p_method_name, impl_function);
					} else if (is_native_class_target) {
						GDScriptLanguage::get_singleton()->register_native_class_impl_method(impl_target.native_type, p_method_name, impl_function);
					} else {
						GDScriptLanguage::get_singleton()->register_script_class_impl_method(impl_target.class_type->fqcn, p_method_name, impl_function);
					}
					return OK;
				};

				for (const GDScriptParser::FunctionNode* impl_method_node : impl_node->methods) {
					if (impl_method_node == nullptr || impl_method_node->identifier == nullptr) {
						continue;
					}
					const StringName method_name = impl_method_node->identifier->name;
					explicit_impl_methods.insert(method_name);
					RETURN_IF_ERROR(compile_and_register_impl_method(impl_method_node, method_name));
				}

				for (const KeyValue<StringName, Ref<GDScriptTraitSignatureSnapshot>>& E : impl_node->resolved_gd_impl->provided_signatures) {
					if (explicit_impl_methods.has(E.key)) {
						continue;
					}
					for (const GDScriptParser::FunctionNode* default_method_node : trait->default_methods) {
						if (default_method_node == nullptr || default_method_node->identifier == nullptr || default_method_node->identifier->name != E.key) {
							continue;
						}
						RETURN_IF_ERROR(compile_and_register_impl_method(default_method_node, E.key));
						break;
					}
				}
			}
		}
		p_script->valid = true;
		return OK;
	}


	source = p_script->get_path();

	ScriptLambdaInfo old_lambda_info = _get_script_lambda_replacement_info(p_script);

	// Create scripts for subclasses beforehand so they can be referenced
	make_scripts(p_script, root, p_keep_state);

	main_script->_owner = nullptr;
	RETURN_IF_ERROR(_prepare_compilation(main_script, parser->get_tree(), p_keep_state));

	RETURN_IF_ERROR(_compile_class(main_script, root, p_keep_state));

	ScriptLambdaInfo new_lambda_info = _get_script_lambda_replacement_info(p_script);

	HashMap<GDScriptFunction *, GDScriptFunction *> func_ptr_replacements;
	_get_function_ptr_replacements(func_ptr_replacements, old_lambda_info, &new_lambda_info);
	main_script->_recurse_replace_function_ptrs(func_ptr_replacements);

	if (has_static_data && !root->annotated_static_unload) {
		GDScriptCache::add_static_script(p_script);
	}

	if (RGIndex::ProgramIndexService* index_service = RGIndex::ProgramIndexService::get_singleton()) {
		index_service->set_dependencies(main_script->path, inline_deps);
	}

	Error err = GDScriptCache::finish_compiling(main_script->path);
	if (err) {
		_set_error(R"(Failed to compile depended scripts.)", nullptr);
	}
	return err;
}

String GDScriptCompiler::get_error() const {
	return error;
}

int GDScriptCompiler::get_error_line() const {
	return err_line;
}

int GDScriptCompiler::get_error_column() const {
	return err_column;
}

GDScriptCompiler::GDScriptCompiler() {
}
