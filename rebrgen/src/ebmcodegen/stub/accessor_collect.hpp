/*license*/
#pragma once
#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "accessor_info.hpp"
#include "util.hpp"

// The walk over the EBM that lists the getters and setters of a struct (accessor_info.hpp).
namespace ebmcodegen {
    namespace util {
        // u8, i16, f32, bool, enum, struct#<id>, recursive#<id>, array<N>:<element>, vector:<element>,
        // optional:<inner>, union, other:<kind>
        ebmgen::expected<std::string> accessor_type_descriptor(auto&& ctx, ebm::TypeRef type_ref) {
            MAYBE(type, ctx.get(type_ref));
            switch (type.body.kind) {
                case ebm::TypeKind::UINT:
                case ebm::TypeKind::INT:
                case ebm::TypeKind::FLOAT: {
                    MAYBE(size, type.body.size());
                    const char* prefix = type.body.kind == ebm::TypeKind::UINT ? "u" : type.body.kind == ebm::TypeKind::INT ? "i" : "f";
                    return std::format("{}{}", prefix, size.value());
                }
                case ebm::TypeKind::BOOL:
                    return std::string("bool");
                case ebm::TypeKind::ENUM:
                    return std::string("enum");
                case ebm::TypeKind::STRUCT: {
                    MAYBE(id, type.body.id());
                    return std::format("struct#{}", get_id(id));
                }
                case ebm::TypeKind::RECURSIVE_STRUCT: {
                    MAYBE(id, type.body.id());
                    return std::format("recursive#{}", get_id(id));
                }
                case ebm::TypeKind::ARRAY: {
                    MAYBE(length, type.body.length());
                    MAYBE(element, type.body.element_type());
                    MAYBE(inner, accessor_type_descriptor(ctx, element));
                    return std::format("array{}:{}", length.value(), inner);
                }
                case ebm::TypeKind::VECTOR: {
                    MAYBE(element, type.body.element_type());
                    MAYBE(inner, accessor_type_descriptor(ctx, element));
                    return std::format("vector:{}", inner);
                }
                case ebm::TypeKind::OPTIONAL: {
                    MAYBE(inner_ref, type.body.inner_type());
                    MAYBE(inner, accessor_type_descriptor(ctx, inner_ref));
                    return std::format("optional:{}", inner);
                }
                case ebm::TypeKind::VARIANT:
                case ebm::TypeKind::STRUCT_UNION:
                    return std::string("union");
                default:
                    return std::format("other:{}", to_string(type.body.kind));
            }
        }

        // The statement a length expression names, when it is a field of the struct (`len` or `self.len`).
        inline std::optional<std::uint64_t> accessor_named_statement(auto&& ctx, ebm::ExpressionRef ref) {
            auto expr = ctx.get(ref);
            if (!expr) {
                return std::nullopt;
            }
            if (auto member = expr->body.member()) {
                return accessor_named_statement(ctx, *member);
            }
            if (auto id = expr->body.id(); id && expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
                return get_id(*id);
            }
            return std::nullopt;
        }

        // Where the first field that a property stands for is written in the .bgn
        inline std::optional<std::uint64_t> accessor_source_position(auto&& ctx, ebm::StatementRef ref) {
            std::optional<std::uint64_t> first;
            if (auto loc = ctx.module().get_debug_loc(to_any_ref(ref))) {
                first = loc->start.value();
            }
            if (auto property = ctx.template get_field<"property_decl">(ref)) {
                for (auto& member_ref : property->members.container) {
                    auto member = ctx.template get_field<"property_member_decl">(member_ref);
                    if (!member || is_nil(member->field)) {
                        continue;
                    }
                    if (auto position = accessor_source_position(ctx, member->field); position && (!first || *position < *first)) {
                        first = position;
                    }
                }
            }
            return first;
        }

        // What a condition names: the statements of the identifiers in it, also in the first value of a
        // local variable it reads
        inline void accessor_names_in(auto&& ctx, ebm::ExpressionRef ref, std::unordered_set<std::uint64_t>& names, std::unordered_set<std::uint64_t>& seen) {
            if (is_nil(ref) || !seen.insert(get_id(ref)).second) {
                return;
            }
            auto expr = ctx.get(ref);
            if (!expr) {
                return;
            }
            if (auto id = expr->body.id(); id && expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
                names.insert(get_id(*id));
                if (auto variable = ctx.template get_field<"var_decl">(from_weak(*id))) {
                    accessor_names_in(ctx, variable->initial_value, names, seen);
                }
                return;
            }
            using ebmgen::is_container;  // for the macro below
            expr->body.visit([&](auto&& visitor, const char* name, auto&& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    accessor_names_in(ctx, value, names, seen);
                }
                else if constexpr (std::is_same_v<T, ebm::LoweredExpressionRef>) {
                    accessor_names_in(ctx, value.id, names, seen);
                }
                else
                    VISITOR_RECURSE_CONTAINER(visitor, name, value)
                else VISITOR_RECURSE(visitor, name, value)
            });
        }

        // The fields and properties a property stands for, and what the conditions of its setter name
        inline void accessor_parts_of(auto&& ctx, ebm::StatementRef ref, std::unordered_set<std::uint64_t>& parts, std::unordered_set<std::uint64_t>& names, std::unordered_set<std::uint64_t>& seen) {
            if (is_nil(ref) || !parts.insert(get_id(ref)).second) {
                return;
            }
            auto property = ctx.template get_field<"property_decl">(ref);
            if (!property) {
                return;
            }
            accessor_names_in(ctx, property->setter_condition, names, seen);
            for (auto& member_ref : property->members.container) {
                if (auto member = ctx.template get_field<"property_member_decl">(member_ref)) {
                    accessor_names_in(ctx, member->setter_condition, names, seen);
                    accessor_parts_of(ctx, member->field, parts, names, seen);
                }
            }
        }

        // The properties in an order in which each can be set: in the order of their fields, but one
        // that a condition of another names goes before that one. A property that is in several arms
        // has the place of the first of them, and the condition of a later arm can name a field that
        // is written after that place.
        std::vector<ebm::StatementRef> accessor_property_order(auto&& ctx, const ebm::Block& properties) {
            struct Entry {
                ebm::StatementRef ref;
                std::uint64_t position = 0;
                std::unordered_set<std::uint64_t> parts;
                std::unordered_set<std::uint64_t> names;
            };
            std::vector<Entry> entries;
            for (auto& ref : properties.container) {
                Entry entry{.ref = ref, .position = accessor_source_position(ctx, ref).value_or(UINT64_MAX)};
                std::unordered_set<std::uint64_t> seen;
                accessor_parts_of(ctx, ref, entry.parts, entry.names, seen);
                entries.push_back(std::move(entry));
            }
            std::stable_sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a.position < b.position; });
            std::vector<ebm::StatementRef> ordered;
            std::vector<bool> visited(entries.size());
            auto add = [&](auto&& add, size_t i) -> void {
                if (visited[i]) {
                    return;  // done, or a cycle: the order of the fields stays
                }
                visited[i] = true;
                for (size_t k = 0; k < entries.size(); k++) {
                    if (std::any_of(entries[i].names.begin(), entries[i].names.end(), [&](auto id) { return entries[k].parts.contains(id); })) {
                        add(add, k);
                    }
                }
                ordered.push_back(entries[i].ref);
            };
            for (size_t i = 0; i < entries.size(); i++) {
                add(add, i);
            }
            return ordered;
        }

        // The items of the struct of ctx (a Context of STRUCT_DECL), in the order of the fields
        // (a tag before the arms it selects) and then the properties, in an order in which
        // each can be set (accessor_property_order). Call it after the functions
        // of the struct are written: the names and styles of getters and setters are those that
        // the language recorded in Output::accessor_functions when it wrote them.
        ebmgen::expected<AccessorStruct> collect_accessors(auto&& ctx) {
            AccessorStruct result;
            result.id = get_id(ctx.item_id);
            result.name = ctx.identifier();
            std::unordered_map<std::uint64_t, size_t> field_index;  // FieldDecl id -> index in items
            auto add_field = [&](ebm::StatementRef field_ref, const ebm::FieldDecl& field, bool packed) -> ebmgen::expected<void> {
                AccessorItem item;
                item.name = ctx.identifier(field_ref);
                item.kind = packed ? "packed" : "field";
                MAYBE(type, accessor_type_descriptor(ctx, field.field_type));
                item.type = std::move(type);
                if (packed) {
                    if (auto getter = field.composite_getter(); getter && !is_nil(getter->id)) {
                        item.getter_id = get_id(getter->id);
                    }
                    if (auto setter = field.composite_setter(); setter && !is_nil(setter->id)) {
                        item.setter_id = get_id(setter->id);
                    }
                }
                if (field.is_state_variable()) {
                    item.skip = "state variable";
                }
                else if (item.type == "union") {
                    item.skip = "union holder (copied through its properties)";
                }
                else if (!ctx.module().get_identifier(field_ref)) {
                    // not for the user of the file (ADR 0044): a constant, or bits that the format reserves
                    item.skip = "no name in the .bgn";
                }
                field_index[get_id(field_ref)] = result.items.size();
                result.items.push_back(std::move(item));
                return {};
            };
            for (auto& field_ref : ctx.struct_decl.fields.container) {
                MAYBE(stmt, ctx.get(field_ref));
                if (auto field = stmt.body.field_decl()) {
                    MAYBE_VOID(added, add_field(field_ref, *field, false));
                }
                else if (auto comp = stmt.body.composite_field_decl()) {
                    for (auto& inner_ref : comp->fields.container) {
                        MAYBE(inner, ctx.get(inner_ref));
                        if (auto inner_field = inner.body.field_decl()) {
                            MAYBE_VOID(added, add_field(inner_ref, *inner_field, true));
                        }
                    }
                }
            }
            auto add_properties = [&](const ebm::StructDecl& decl) -> ebmgen::expected<void> {
                auto props = decl.properties();
                if (!props) {
                    return {};
                }
                for (auto& prop_ref : accessor_property_order(ctx, *props)) {
                    MAYBE(stmt, ctx.get(prop_ref));
                    if (auto prop = stmt.body.property_decl()) {
                        AccessorItem item;
                        item.name = ctx.identifier(prop_ref);
                        item.kind = "property";
                        MAYBE(type, accessor_type_descriptor(ctx, prop->property_type));
                        item.type = std::move(type);
                        if (!is_nil(prop->getter_function.id)) {
                            item.getter_id = get_id(prop->getter_function.id);
                        }
                        if (!is_nil(prop->setter_function.id)) {
                            item.setter_id = get_id(prop->setter_function.id);
                        }
                        // a getter or setter that takes a state variable cannot be called by itself
                        auto param_count = [&](ebm::StatementRef fn) -> size_t {
                            auto decl = ctx.template get_field<"func_decl">(fn);
                            return decl ? decl->params.container.size() : 0;
                        };
                        if ((!is_nil(prop->getter_function.id) && param_count(prop->getter_function.id) > 0) ||
                            (!is_nil(prop->setter_function.id) && param_count(prop->setter_function.id) > 1)) {
                            item.skip = "takes a state variable";
                        }
                        result.items.push_back(std::move(item));
                    }
                    else if (auto func = stmt.body.func_decl(); func && func->kind == ebm::FunctionKind::VECTOR_SETTER) {
                        AccessorItem item;
                        item.kind = "vector_setter";
                        item.name = ctx.identifier(prop_ref);
                        item.setter_id = get_id(prop_ref);
                        if (func->params.container.size() > 1) {
                            item.skip = "takes a state variable";
                        }
                        if (auto target = func->property()) {
                            item.vector_field = ctx.identifier(*target);
                            auto vector_type = ctx.template get_field<"field_decl.field_type">(from_weak(*target));
                            if (vector_type) {
                                MAYBE(type, accessor_type_descriptor(ctx, *vector_type));
                                item.type = std::move(type);
                                MAYBE(vt, ctx.get(*vector_type));
                                if (auto length = vt.body.length_expr(); length && !is_nil(*length)) {
                                    if (auto named = accessor_named_statement(ctx, *length); named && field_index.contains(*named)) {
                                        item.length_field = result.items[field_index[*named]].name;
                                    }
                                }
                            }
                        }
                        result.items.push_back(std::move(item));
                    }
                }
                return {};
            };
            MAYBE_VOID(own, add_properties(ctx.struct_decl));
            // the properties of the arms of unions (and of unions in them), whose accessors the
            // language writes on this struct
            std::vector<ebm::WeakStatementRef> descendants;
            std::unordered_set<std::uint64_t> seen;
            ebm::WeakStatementRef self_weak{};
            self_weak.id = ctx.item_id;
            MAYBE_VOID(collected, collect_anon_inner_descendants(ctx, self_weak, descendants, seen));
            for (auto& inner_ref : descendants) {
                MAYBE(inner_stmt, ctx.get(from_weak(inner_ref)));
                if (auto inner_decl = inner_stmt.body.struct_decl()) {
                    MAYBE_VOID(inner, add_properties(*inner_decl));
                }
            }
            // the functions of the .bgn, for the "calls" of an input
            if (auto methods = ctx.struct_decl.methods()) {
                for (auto& method_ref : methods->container) {
                    auto func = ctx.template get_field<"func_decl">(method_ref);
                    if (!func || func->kind != ebm::FunctionKind::METHOD) {
                        continue;
                    }
                    AccessorMethod method;
                    method.name = ctx.identifier(method_ref);
                    if (auto original = ctx.module().get_identifier(method_ref)) {
                        method.bgn_name = original->body.data;
                    }
                    for (auto& param_ref : func->params.container) {
                        auto param_type = ctx.template get_field<"param_decl.param_type">(param_ref);
                        if (!param_type) {
                            continue;
                        }
                        MAYBE(type, accessor_type_descriptor(ctx, *param_type));
                        method.params.push_back(std::move(type));
                    }
                    MAYBE(returns, accessor_type_descriptor(ctx, func->return_type));
                    method.returns = std::move(returns);
                    method.can_fail = func->attribute.can_fail();
                    result.methods.push_back(std::move(method));
                }
            }
            // the names the language wrote; a field without a function is a member of the struct
            auto& written = ctx.output().accessor_functions;
            for (auto& item : result.items) {
                if (item.kind != "vector_setter") {
                    if (auto found = written.find(item.getter_id); item.getter_id && found != written.end()) {
                        item.getter = found->second.name;
                        item.get_style = found->second.style;
                        item.get_name = found->second.name;
                        item.get_returns = found->second.returns;
                    }
                    else if (item.kind == "property") {
                        item.get_style = "none";
                    }
                    else {
                        item.get_style = "field";
                        item.get_name = item.name;
                    }
                }
                else {
                    item.get_style = "none";
                }
                if (auto found = written.find(item.setter_id); item.setter_id && found != written.end()) {
                    item.setter = found->second.name;
                    item.set_style = found->second.style;
                    item.set_name = found->second.name;
                    item.set_returns = found->second.returns;
                }
                else if (item.kind == "property" || item.kind == "vector_setter") {
                    item.set_style = "none";
                }
                else {
                    item.set_style = "field";
                    item.set_name = item.name;
                    item.set_returns = "none";
                }
            }
            return result;
        }
    }  // namespace util
}  // namespace ebmcodegen
