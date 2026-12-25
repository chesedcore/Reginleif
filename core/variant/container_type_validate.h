/**************************************************************************/
/*  container_type_validate.h                                             */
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

#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/templates/local_vector.h"
#include "core/variant/variant.h"

struct ContainerType {
	Variant::Type variant_type = Variant::NIL;
	StringName class_name;
	Ref<Script> script;

	_FORCE_INLINE_ bool operator==(const ContainerType &p_type) const {
		return variant_type == p_type.variant_type && class_name == p_type.class_name && script == p_type.script;
	}
	_FORCE_INLINE_ bool operator!=(const ContainerType &p_type) const {
		return variant_type != p_type.variant_type || class_name != p_type.class_name || script != p_type.script;
	}
};
struct ContainerTypeValidate : ContainerType {
	/// [Monarch] Imagine there's an `Array[Array[int]]`. `variant_type` (inherited) says the top-level
	///           type is an `Array`. `nested_types` holds the validators for what's inside, recursively.
	Vector<ContainerTypeValidate> nested_types;

	int16_t enum_id = 0;
	int16_t param_index = -1;
	bool has_param = false;

	const char *where = "container";

	Vector<StringName> trait_names;
	bool unresolved = false;

	inline static bool (*trait_checker)(const Variant& p_value, const StringName& p_trait_name) = nullptr;

	bool has_same_traits(const ContainerTypeValidate& p_type) const {
		if (trait_names.size() != p_type.trait_names.size()) {
			return false;
		}
		for (const StringName& trait_name : trait_names) {
			if (!p_type.trait_names.has(trait_name)) {
				return false;
			}
		}
		return true;
	}

	bool satisfies_traits(const Variant& p_variant) const {
		if (trait_names.is_empty() || trait_checker == nullptr || p_variant.get_type() == Variant::NIL) {
			return true;
		}
		if (p_variant.get_type() == Variant::OBJECT && p_variant.get_validated_object() == nullptr) {
			return true;
		}
		for (const StringName& trait_name : trait_names) {
			if (!trait_checker(p_variant, trait_name)) {
				return false;
			}
		}
		return true;
	}

	ContainerTypeValidate resolved(const ContainerTypeValidate *p_args, int p_count) const;

private:
	struct TypePair {
		const ContainerTypeValidate *lhs = nullptr;
		const ContainerTypeValidate *rhs = nullptr;
	};

	const Variant *_internal_convert_variant(const Variant &p_variant, Variant &r_tmp_variant) const;
	_FORCE_INLINE_ const Variant *_internal_validate(const Variant &p_variant, Variant &r_tmp_variant) const {
		if (variant_type == Variant::NIL) {
			return satisfies_traits(p_variant) ? &p_variant : nullptr;
		}
		if (p_variant.get_type() != variant_type) {
			if (p_variant.get_type() == Variant::NIL && variant_type == Variant::OBJECT) {
				return &p_variant;
			}
			return _internal_convert_variant(p_variant, r_tmp_variant);
		}
		if (variant_type != Variant::OBJECT) {
			return &p_variant;
		}
		return _internal_validate_object(p_variant) && satisfies_traits(p_variant) ? &p_variant : nullptr;
	}
	bool _internal_validate_object(const Variant &p_variant) const;

	const Variant *_validate_nested(const Variant *p_validated, Variant &r_tmp_variant) const;

	_FORCE_INLINE_ const Variant *_validate_full(const Variant &p_variant, Variant &r_tmp_variant) const {
		const Variant *validated = _internal_validate(p_variant, r_tmp_variant);
		if (validated == nullptr || nested_types.is_empty()) {
			return validated;
		}
		return _validate_nested(validated, r_tmp_variant);
	}

public:
	String error_string(const Variant &p_variant, const char *p_slot) const;

	// Returns a pointer to a Variant holding a compatible value.
	// Modifies and uses r_tmp_variant if conversions are needed.
	_FORCE_INLINE_ const Variant *validate(const Variant &p_variant, Variant &r_tmp_variant) const {
		return _validate_full(p_variant, r_tmp_variant);
	}

	_FORCE_INLINE_ bool validate_object(const Variant& p_variant) const {
		return _internal_validate_object(p_variant) && satisfies_traits(p_variant);
	}

	_FORCE_INLINE_ bool test_validate(const Variant &p_variant) const {
		Variant tmp;
		return _validate_full(p_variant, tmp) != nullptr;
	}

	_FORCE_INLINE_ bool can_reference(const ContainerTypeValidate &p_type) const {
		LocalVector<TypePair> stack;
		stack.push_back({ this, &p_type });

		while (!stack.is_empty()) {
			const TypePair current = stack[stack.size() - 1];
			stack.resize(stack.size() - 1);

			const ContainerTypeValidate &lhs = *current.lhs;
			const ContainerTypeValidate &rhs = *current.rhs;

			if (lhs.variant_type != rhs.variant_type || !lhs.has_same_traits(rhs)) {
				return false;
			}
			if (lhs.variant_type != Variant::OBJECT) {
				continue;
			}

			if (lhs.nested_types.size() != rhs.nested_types.size()) {
				return false;
			}
			for (int i = 0; i < lhs.nested_types.size(); i++) {
				stack.push_back({ &lhs.nested_types[i], &rhs.nested_types[i] });
			}

			if (lhs.class_name != StringName()) {
				if (rhs.class_name == StringName()) {
					return false;
				}
				if (lhs.class_name != rhs.class_name && !ClassDB::is_parent_class(rhs.class_name, lhs.class_name)) {
					return false;
				}
			}

			if (!lhs.script.is_null()) {
				if (rhs.script.is_null()) {
					return false;
				}
				if (lhs.script != rhs.script && !rhs.script->inherits_script(lhs.script)) {
					return false;
				}
			}
		}

		return true;
	}

	_FORCE_INLINE_ bool operator==(const ContainerTypeValidate &p_type) const {
		LocalVector<TypePair> stack;
		stack.push_back({ this, &p_type });

		while (!stack.is_empty()) {
			const TypePair current = stack[stack.size() - 1];
			stack.resize(stack.size() - 1);

			const ContainerTypeValidate &lhs = *current.lhs;
			const ContainerTypeValidate &rhs = *current.rhs;

			if (lhs.variant_type != rhs.variant_type || lhs.class_name != rhs.class_name || lhs.script != rhs.script || lhs.param_index != rhs.param_index || !lhs.has_same_traits(rhs)) {
				return false;
			}
			if (lhs.nested_types.size() != rhs.nested_types.size()) {
				return false;
			}

			for (int i = 0; i < lhs.nested_types.size(); i++) {
				stack.push_back({ &lhs.nested_types[i], &rhs.nested_types[i] });
			}
		}

		return true;
	}

	_FORCE_INLINE_ bool operator!=(const ContainerTypeValidate &p_type) const {
		return !(*this == p_type);
	}

};
