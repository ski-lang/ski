#include "pattern.h"

#include "bytecode.h"
#include "diagnostics.h"
#include "native_provider.h"
#include "refvalue.h"
#include "structeval.h"
#include "structtype.h"
#include "symbol.h"
#include "value_ops.h"
#include "valuetype.h"
#include "vm_helpers.h"
#include "vm_host.h"

#include <cstdint>
#include <string>
#include <vector>

namespace {

bool match_pattern_proto_runtime(
    const ski::bc::BytecodeIr &proto, uint32_t index, value_t *value,
    std::vector<pattern_binding> &bindings,
    value_t *(*eval_literal_expr)(const ski::bc::BytecodeIr &proto)) {
        if (index >= proto.patterns.size() || !value)
            return false;
        const ski::bc::PatternDesc &pattern = proto.patterns[index];

        struct RefTargetGuard {
            value_t *value = nullptr;
            ~RefTargetGuard() {
                if (value)
                    freeval(value);
            }
        } ref_target;
        if ((pattern.kind == ski::bc::PatternDesc::Kind::List ||
             pattern.kind == ski::bc::PatternDesc::Kind::Tuple ||
             pattern.kind == ski::bc::PatternDesc::Kind::Container) &&
            is_ref_value(value)) {
            ref_target.value = ref_iteration_target(value);
            if (!ref_target.value)
                return false;
            value = ref_target.value;
        }

        switch (pattern.kind) {
            case ski::bc::PatternDesc::Kind::Literal: {
                value_t *literal = NULL;
                if (pattern.literal_value) {
                    literal = dupval(pattern.literal_value.get());
                } else if (pattern.literal_expr) {
                    literal = eval_literal_expr(*pattern.literal_expr);
                }
                if (!literal)
                    return false;
                bool equal = value_equals(literal, value);
                freeval(literal);
                return equal;
            }
            case ski::bc::PatternDesc::Kind::Binding:
                return bind_pattern_value(bindings, pattern.name.c_str(),
                                          value);
            case ski::bc::PatternDesc::Kind::Type:
                return type_constraint_matches(&pattern.type, value, true);
            case ski::bc::PatternDesc::Kind::Or: {
                size_t mark = bindings.size();
                for (uint32_t item_index : pattern.items) {
                    if (match_pattern_proto_runtime(proto, item_index, value, bindings, eval_literal_expr))
                        return true;
                    for (size_t i = mark; i < bindings.size(); ++i)
                        freeval(bindings[i].value);
                    bindings.resize(mark);
                }
                return false;
            }
            case ski::bc::PatternDesc::Kind::And: {
                size_t mark = bindings.size();
                for (uint32_t item_index : pattern.items) {
                    if (match_pattern_proto_runtime(proto, item_index, value, bindings, eval_literal_expr))
                        continue;
                    for (size_t i = mark; i < bindings.size(); ++i)
                        freeval(bindings[i].value);
                    bindings.resize(mark);
                    return false;
                }
                return true;
            }
            case ski::bc::PatternDesc::Kind::Range:
                return value->type == T_int &&
                       ((struct int_value_t *)value)->value >=
                           pattern.range_start &&
                       ((struct int_value_t *)value)->value <=
                           pattern.range_end;
            case ski::bc::PatternDesc::Kind::As:
                if (!match_pattern_proto_runtime(proto, pattern.child, value, bindings, eval_literal_expr))
                    return false;
                return bind_pattern_value(bindings, pattern.name.c_str(),
                                          value);
            case ski::bc::PatternDesc::Kind::Rest:
                yyerror("rest pattern is only allowed at the end of a "
                        "list or dict pattern");
                return false;
            case ski::bc::PatternDesc::Kind::Never:
                return false;
            case ski::bc::PatternDesc::Kind::List: {
                if (value->type != T_list)
                    return false;
                struct list_value_t *list = (struct list_value_t *)value;
                size_t item_index = 0;
                for (size_t pattern_index_pos = 0;
                     pattern_index_pos < pattern.items.size();
                     ++pattern_index_pos) {
                    uint32_t pattern_index =
                        pattern.items[pattern_index_pos];
                    const ski::bc::PatternDesc &item =
                        proto.patterns[pattern_index];
                    if (item.kind ==
                        ski::bc::PatternDesc::Kind::Rest) {
                        if (pattern_index_pos + 1 !=
                            pattern.items.size()) {
                            yyerror("rest pattern must be last");
                            return false;
                        }
                        struct list_value_t *rest = newlistval();
                        while (item_index < list->payload->items.size())
                            rest->payload->items.push_back(
                                dupval(list->payload->items[item_index++]));
                        bool ok = bind_pattern_value(
                            bindings, item.name.c_str(),
                            (struct value_t *)rest);
                        freeval((struct value_t *)rest);
                        return ok;
                    }
                    if (item_index >= list->payload->items.size())
                        return false;
                    if (!match_pattern_proto_runtime(
                            proto, pattern_index,
                            list->payload->items[item_index], bindings, eval_literal_expr))
                        return false;
                    ++item_index;
                }
                return item_index == list->payload->items.size();
            }
            case ski::bc::PatternDesc::Kind::Tuple: {
                if (value->type != T_list)
                    return false;
                struct list_value_t *list = (struct list_value_t *)value;
                if (!list->payload || !list->payload->frozen)
                    return false;
                if (pattern.items.size() != list->payload->items.size())
                    return false;
                for (size_t i = 0; i < pattern.items.size(); ++i) {
                    if (!match_pattern_proto_runtime(
                            proto, pattern.items[i],
                            list->payload->items[i], bindings, eval_literal_expr))
                        return false;
                }
                return true;
            }
            case ski::bc::PatternDesc::Kind::Container: {
                const char *pattern_name =
                    pattern.type_name.empty()
                        ? nullptr
                        : pattern.type_name.c_str();
                const char *variant_name =
                    pattern.variant.empty()
                        ? nullptr
                        : pattern.variant.c_str();
                enum_def *qualified_enum = nullptr;
                struct_def *qualified_struct = nullptr;
                int qualified_variant = -1;
                std::string fallback_name;
                std::string fallback_variant;
                if (pattern.qualified) {
                    qualified_literal_type qualified;
                    bool resolved = false;
                    if (ski_vm_host().fn_resolve_qualified_literal_type)
                        resolved =
                            ski_vm_host().fn_resolve_qualified_literal_type(
                                pattern.source.c_str(),
                                pattern.type_name.c_str(), qualified);
                    if (resolved) {
                        if (qualified.structure) {
                            qualified_struct = qualified.structure;
                            pattern_name =
                                qualified.structure->name.c_str();
                            variant_name = nullptr;
                        } else if (qualified.enumeration) {
                            qualified_enum = qualified.enumeration;
                            qualified_variant = qualified.variant_index;
                            pattern_name =
                                qualified.enumeration->name.c_str();
                            fallback_variant = qualified.variant_name;
                            variant_name = fallback_variant.c_str();
                        }
                    } else {
                        const std::size_t dot =
                            pattern.type_name.rfind('.');
                        if (dot != std::string::npos && dot > 0 &&
                            dot + 1 < pattern.type_name.size()) {
                            fallback_name =
                                pattern.type_name.substr(0, dot);
                            fallback_variant =
                                pattern.type_name.substr(dot + 1);
                            pattern_name = fallback_name.c_str();
                            variant_name = fallback_variant.c_str();
                        }
                    }
                }
                if (variant_name || qualified_enum) {
                    if (value->type != T_enum)
                        return false;
                    struct enum_value_t *instance =
                        (struct enum_value_t *)value;
                    enum_def *def =
                        qualified_enum
                            ? qualified_enum
                            : structtype_find_enum(
                                  pattern.source.c_str(), pattern_name);
                    if (!def || instance->def != def)
                        return false;
                    int variant_index =
                        qualified_variant >= 0
                            ? qualified_variant
                            : structtype_variant_index(def,
                                                       variant_name);
                    if (variant_index < 0) {
                        yyerror("unknown enum variant %s.%s",
                                def->name.c_str(), variant_name);
                        return false;
                    }
                    if (instance->variant != variant_index)
                        return false;
                    const variant_def &variant =
                        def->variants[(size_t)variant_index];
                    SmallBoolSet seen(variant.fields.size());
                    for (const auto &field : pattern.fields) {
                        if (field.rest)
                            continue;
                        if (!private_member_access_allowed(
                                field.key.c_str(), def->package.c_str())) {
                            yyerror("private member %s", field.key.c_str());
                            return false;
                        }
                        int field_index =
                            structtype_variant_field_index(
                                &variant, field.key.c_str());
                        if (field_index < 0) {
                            yyerror("unknown field %s in %s.%s",
                                    field.key.c_str(), def->name.c_str(),
                                    variant.name.c_str());
                            return false;
                        }
                        if (seen.test((size_t)field_index)) {
                            yyerror("field %s repeated in pattern",
                                    field.key.c_str());
                            return false;
                        }
                        seen.set((size_t)field_index);
                        if (!match_pattern_proto_runtime(proto,
                                field.pattern,
                                instance->payload
                                    ->fields[(size_t)field_index],
                                bindings, eval_literal_expr))
                            return false;
                    }
                    for (const auto &field : pattern.fields) {
                        if (!field.rest)
                            continue;
                        if (!field.rest_name.empty()) {
                            struct dict_value_t *rest = newdictval();
                            for (size_t i = 0; i < variant.fields.size();
                                 ++i) {
                                if (seen.test(i))
                                    continue;
                                if (!private_member_access_allowed(
                                        variant.fields[i].name.c_str(),
                                        def->package.c_str())) {
                                    freeval((struct value_t *)rest);
                                    yyerror("private member %s",
                                            variant.fields[i].name.c_str());
                                    return false;
                                }
                                rest->payload->items.push_back(
                                    std::make_pair(
                                        newstrval(variant.fields[i]
                                                      .name.c_str()),
                                        dupval(instance->payload
                                                   ->fields[i])));
                            }
                            bool ok = bind_pattern_value(
                                bindings, field.rest_name.c_str(),
                                (struct value_t *)rest);
                            freeval((struct value_t *)rest);
                            if (!ok)
                                return false;
                        }
                        break;
                    }
                    return true;
                }

                if (pattern_name) {
                    if (value->type != T_struct)
                        return false;
                    struct struct_value_t *instance =
                        (struct struct_value_t *)value;
                    struct_def *def =
                        qualified_struct
                            ? qualified_struct
                            : structtype_find_struct(
                                  pattern.source.c_str(), pattern_name);
                    if (!def || instance->def != def)
                        return false;
                    SmallBoolSet seen(def->fields.size());
                    for (const auto &field : pattern.fields) {
                        if (field.rest)
                            continue;
                        if (!private_member_access_allowed(
                                field.key.c_str(), def->package.c_str())) {
                            yyerror("private member %s", field.key.c_str());
                            return false;
                        }
                        int field_index = structtype_field_index(
                            def, field.key.c_str());
                        if (field_index < 0) {
                            yyerror("unknown field %s in %s",
                                    field.key.c_str(), def->name.c_str());
                            return false;
                        }
                        if (seen.test((size_t)field_index)) {
                            yyerror("field %s repeated in pattern",
                                    field.key.c_str());
                            return false;
                        }
                        seen.set((size_t)field_index);
                        if (!match_pattern_proto_runtime(proto,
                                field.pattern,
                                instance->payload
                                    ->fields[(size_t)field_index],
                                bindings, eval_literal_expr))
                            return false;
                    }
                    for (const auto &field : pattern.fields) {
                        if (!field.rest)
                            continue;
                        if (!field.rest_name.empty()) {
                            struct dict_value_t *rest = newdictval();
                            for (size_t i = 0; i < def->fields.size(); ++i) {
                                if (seen.test(i))
                                    continue;
                                if (!private_member_access_allowed(
                                        def->fields[i].name.c_str(),
                                        def->package.c_str())) {
                                    freeval((struct value_t *)rest);
                                    yyerror("private member %s",
                                            def->fields[i].name.c_str());
                                    return false;
                                }
                                rest->payload->items.push_back(
                                    std::make_pair(
                                        newstrval(
                                            def->fields[i].name.c_str()),
                                        dupval(instance->payload
                                                   ->fields[i])));
                            }
                            bool ok = bind_pattern_value(
                                bindings, field.rest_name.c_str(),
                                (struct value_t *)rest);
                            freeval((struct value_t *)rest);
                            if (!ok)
                                return false;
                        }
                        break;
                    }
                    return true;
                }

                if (value->type != T_dict)
                    return false;
                struct dict_value_t *dict = (struct dict_value_t *)value;
                for (const auto &field : pattern.fields) {
                    if (field.rest)
                        continue;
                    int field_index = ski::vm::pattern_dict_string_key_index(
                        dict, field.key.c_str());
                    if (field_index < 0)
                        return false;
                    if (!match_pattern_proto_runtime(proto,
                            field.pattern,
                            dict->payload->items[(size_t)field_index].second,
                            bindings, eval_literal_expr))
                        return false;
                }
                for (const auto &field : pattern.fields) {
                    if (!field.rest)
                        continue;
                    if (!field.rest_name.empty()) {
                        struct dict_value_t *rest = newdictval();
                        for (const auto &entry : dict->payload->items) {
                            bool listed = false;
                            if (entry.first &&
                                entry.first->type == T_string) {
                                listed = ski::vm::pattern_fields_have_key(
                                    pattern.fields,
                                    ((struct string_value_t *)entry.first)
                                        ->value);
                            }
                            if (!listed) {
                                rest->payload->items.push_back(
                                    std::make_pair(
                                        dupval(entry.first),
                                        dupval(entry.second)));
                            }
                        }
                        bool ok = bind_pattern_value(
                            bindings, field.rest_name.c_str(),
                            (struct value_t *)rest);
                        freeval((struct value_t *)rest);
                        if (!ok)
                            return false;
                    }
                    break;
                }
                return true;
            }
        }
        return false;
    }

value_t *eval_native_pattern_literal(const ski::bc::BytecodeIr &proto) {
    bool handled = false;
    value_t *value = ski::aot::execute_native_proto(
        proto, nullptr, 0, true, handled);
    if (!handled) {
        freeval(value);
        yyerror("native-AOT runtime cannot evaluate a pattern literal");
        return nullptr;
    }
    return value;
}

} // namespace

bool match_pattern_proto_native(const ski::bc::BytecodeIr &proto, uint32_t index,
                                struct value_t *value,
                                std::vector<pattern_binding> &bindings) {
    return match_pattern_proto_runtime(proto, index, value, bindings,
                                       eval_native_pattern_literal);
}
