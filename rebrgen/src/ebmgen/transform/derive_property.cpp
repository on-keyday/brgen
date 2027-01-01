/*license*/
#include "transform.hpp"
#include "ebm/extended_binary_module.hpp"
#include "../access.hpp"
#include "../convert/helper.hpp"
#include "../convert/float.hpp"
#include <map>
#include <unordered_set>

namespace ebmgen {
    using StateSet = std::unordered_set<const brgen::ast::Field*>;

    // Structs from `current_struct` outward to `parent_format` (exclusive), innermost
    // first. Each of them is an alternative of a variant and needs an INIT_CHECK
    // before a field of it can be read or written.
    expected<std::vector<ebm::WeakStatementRef>> variant_chain(ConverterContext& ctx, ebm::WeakStatementRef current_struct, ebm::WeakStatementRef parent_format) {
        std::vector<ebm::WeakStatementRef> chain;
        while (get_id(current_struct) != get_id(parent_format)) {
            auto variant_ref = ctx.state().get_struct_variant_for_id(from_weak(current_struct));
            if (!variant_ref) {
                break;
            }
            chain.push_back(current_struct);
            MAYBE(variant_type, ctx.repository().get_type(*variant_ref));
            MAYBE(desc, variant_type.body.struct_union_desc());
            MAYBE(rf_stmt, ctx.repository().get_statement(from_weak(desc.related_field)));
            MAYBE(rf_decl, rf_stmt.body.field_decl());
            current_struct = rf_decl.parent_struct;
        }
        return chain;
    }

    expected<ebm::StatementRef> variant_check(ConverterContext& ctx, ebm::WeakStatementRef alt_struct, ebm::InitCheckType typ, ebm::StatementRef func) {
        ebm::TypeBody body{.kind = ebm::TypeKind::STRUCT};
        body.id(alt_struct);
        EBMA_ADD_TYPE(struct_type_ref, std::move(body));
        MAYBE(init_check_opt, handle_variant_alternative(ctx, struct_type_ref, typ, func));
        MAYBE(init_check_pair, init_check_opt);
        return init_check_pair.first;
    }

    // The check of a union property setter whose argument (the property type) is wider than the
    // field of the arm it stores to: `if (arg out of range) return FAILED;`, like the setter of a bit
    // field (bit_holder.cpp). It comes before the INIT_CHECKs of the arm, so a refused value stores
    // nothing and does not switch the arm. Only the side that can fail is compared. Nothing when every
    // value of the argument fits. It does not follow --no-encode-range-check, like the bit field setters.
    expected<std::optional<ebm::StatementRef>> setter_arm_range_check(ConverterContext& ctx, ebm::ExpressionRef arg, ebm::TypeRef arg_type, ebm::TypeRef field_type, ebm::TypeRef setter_return_type, ebm::StatementRef setter_id) {
        if (get_id(arg_type) == get_id(field_type)) {
            return std::nullopt;
        }
        MAYBE(from_decl, ctx.repository().get_type(arg_type));
        auto from = from_decl;  // copy: adding objects may relocate the repository
        // a property shared by arms of different types (COMMON_TYPE) takes the common type of the variant
        if (from.body.kind == ebm::TypeKind::VARIANT) {
            auto desc = from.body.variant_desc();
            if (!desc || is_nil(desc->common_type)) {
                return std::nullopt;
            }
            const auto variant_type = arg_type;
            arg_type = desc->common_type;
            if (get_id(arg_type) == get_id(field_type)) {
                return std::nullopt;
            }
            MAYBE(common, ctx.repository().get_type(arg_type));
            from = common;
            // compared as a value of the common type, as the assignment casts it
            EBM_CAST(common_arg, arg_type, variant_type, arg);
            arg = common_arg;
        }
        MAYBE(to_decl, ctx.repository().get_type(field_type));
        auto to = to_decl;
        const auto from_kind = from.body.kind;
        const auto to_kind = to.body.kind;
        const size_t from_size = from.body.size() ? from.body.size()->value() : 64;  // USIZE: 64 bits
        const size_t to_size = to.body.size() ? to.body.size()->value() : 64;
        auto is_int = [](ebm::TypeKind k) { return k == ebm::TypeKind::INT || k == ebm::TypeKind::UINT || k == ebm::TypeKind::USIZE; };
        EBMU_BOOL_TYPE(bool_type);
        std::optional<ebm::ExpressionRef> out_of_range;
        if (from_kind == ebm::TypeKind::FLOAT && to_kind == ebm::TypeKind::FLOAT) {
            if (to_size >= from_size) {
                return std::nullopt;
            }
            // as the encode of a float field: a finite value must not become infinite
            MAYBE(fails, becomes_infinite(ctx, arg, arg_type, to_size));
            out_of_range = fails;
        }
        else if (is_int(from_kind) && is_int(to_kind)) {
            const bool from_signed = from_kind == ebm::TypeKind::INT;
            const bool to_signed = to_kind == ebm::TypeKind::INT;
            if (to_size > 64 || from_size > 64) {
                return std::nullopt;
            }
            // the range of the field, and whether the argument can go past each end of it
            const std::uint64_t to_max = to_signed ? (std::uint64_t(1) << (to_size - 1)) - 1 : (to_size == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << to_size) - 1);
            const std::uint64_t from_max = from_signed ? (std::uint64_t(1) << (from_size - 1)) - 1 : (from_size == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << from_size) - 1);
            const bool below = from_signed && (!to_signed || to_size < from_size);
            const bool above = from_max > to_max;
            std::optional<ebm::ExpressionRef> below_expr, above_expr;
            if (below) {
                ebm::ExpressionRef min_value;
                if (to_signed) {
                    EBMA_ADD_EXPR(min_abs, get_int_literal_body(arg_type, std::uint64_t(1) << (to_size - 1)));
                    EBM_UNARY_OP(neg, ebm::UnaryOp::minus_sign, arg_type, min_abs);
                    min_value = neg;
                }
                else {
                    EBMA_ADD_EXPR(zero, get_int_literal_body(arg_type, 0));
                    min_value = zero;
                }
                EBM_BINARY_OP(cmp, ebm::BinaryOp::less, bool_type, arg, min_value);
                below_expr = cmp;
            }
            if (above) {
                EBMA_ADD_EXPR(max_value, get_int_literal_body(arg_type, to_max));
                EBM_BINARY_OP(cmp, ebm::BinaryOp::greater, bool_type, arg, max_value);
                above_expr = cmp;
            }
            if (below_expr && above_expr) {
                EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, *below_expr, *above_expr);
                out_of_range = either;
            }
            else if (below_expr) {
                out_of_range = *below_expr;
            }
            else if (above_expr) {
                out_of_range = *above_expr;
            }
        }
        if (!out_of_range) {
            return std::nullopt;
        }
        EBM_SETTER_STATUS(status_failed, setter_return_type, ebm::SetterStatus::FAILED);
        EBM_RETURN(failed_return, status_failed, setter_id);
        EBM_IF_STATEMENT(range_check, *out_of_range, failed_return, {});
        return range_check;
    }

    namespace {
        // A property condition is evaluated before any branch body runs, so a field of
        // a variant alternative it reads must have its INIT_CHECKs in front of the
        // match, not inside a branch. Returns those structs, outermost first.
        expected<std::vector<ebm::WeakStatementRef>> structs_read_by_conditions(ConverterContext& ctx, const std::vector<ebm::ExpressionRef>& conditions, ebm::WeakStatementRef parent_format, std::string_view prop_name) {
            std::vector<std::vector<ebm::WeakStatementRef>> chains;
            std::unordered_set<std::uint64_t> seen;
            std::function<expected<void>(ebm::ExpressionRef)> walk = [&](ebm::ExpressionRef ref) -> expected<void> {
                if (is_nil(ref) || !seen.insert(get_id(ref)).second) {
                    return {};
                }
                MAYBE(expr, ctx.repository().get_expression(ref));
                auto body = expr.body;  // copy: the repository may relocate
                if (auto member = body.member(); member && body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                    MAYBE(member_expr, ctx.repository().get_expression(*member));
                    if (auto id = member_expr.body.id()) {
                        MAYBE(field_stmt, ctx.repository().get_statement(from_weak(*id)));
                        if (auto field_decl = field_stmt.body.field_decl()) {
                            MAYBE(chain, variant_chain(ctx, field_decl->parent_struct, parent_format));
                            if (!chain.empty()) {
                                chains.push_back(std::move(chain));
                            }
                        }
                    }
                }
                expected<void> result = {};
                body.visit([&](auto&& visitor, std::string_view name, auto&& value) -> void {
                    using T = std::decay_t<decltype(value)>;
                    if (!result) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                        result = walk(value);
                    }
                    else if constexpr (std::is_same_v<T, ebm::StatementRef> || std::is_same_v<T, ebm::WeakStatementRef>) {
                        // declarations and lowered statements are not part of the condition value
                    }
                    else {
                        VISITOR_RECURSE(visitor, name, value)
                        else VISITOR_RECURSE_ARRAY(visitor, name, value)
                    }
                });
                return result;
            };
            for (auto& c : conditions) {
                MAYBE_VOID(ok, walk(c));
            }
            // depth of a struct = number of variant levels from the format down to it
            std::vector<std::pair<size_t, ebm::WeakStatementRef>> by_depth;
            std::unordered_map<std::uint64_t, std::uint64_t> holder_of;  // struct -> variant holder field
            for (auto& chain : chains) {
                for (size_t i = 0; i < chain.size(); i++) {
                    auto s = chain[i];
                    if (std::find_if(by_depth.begin(), by_depth.end(), [&](auto& p) { return get_id(p.second) == get_id(s); }) != by_depth.end()) {
                        continue;
                    }
                    auto variant_ref = ctx.state().get_struct_variant_for_id(from_weak(s));
                    MAYBE(variant_type, ctx.repository().get_type(*variant_ref));
                    MAYBE(desc, variant_type.body.struct_union_desc());
                    for (auto& entry : holder_of) {
                        if (entry.second == get_id(desc.related_field)) {
                            return unexpect_error("property {}: its conditions read fields of two different alternatives of the same variant, which are never present together", prop_name);
                        }
                    }
                    holder_of[get_id(s)] = get_id(desc.related_field);
                    by_depth.emplace_back(chain.size() - i, s);
                }
            }
            std::stable_sort(by_depth.begin(), by_depth.end(), [](auto& a, auto& b) { return a.first < b.first; });
            std::vector<ebm::WeakStatementRef> result;
            for (auto& [_, s] : by_depth) {
                result.push_back(s);
            }
            return result;
        }

        struct CodeRefs {
            std::unordered_set<std::uint64_t> declarations;                            // that an expression refers to
            std::vector<std::pair<ebm::StatementRef, ebm::ExpressionRef>> properties;  // that are read, and where
        };

        // What the code of a function refers to. A declaration that it refers to is not a part of the code.
        expected<CodeRefs> collect_refs(ConverterContext& ctx, ebm::StatementRef code) {
            CodeRefs refs;
            std::unordered_set<std::uint64_t> seen;
            expected<void> result = {};
            std::function<void(ebm::StatementRef)> walk_stmt;
            std::function<void(ebm::ExpressionRef)> walk_expr;
            auto walk_refs = [&](auto& body) {
                body.visit([&](auto&& visitor, std::string_view name, auto&& value) -> void {
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, ebm::WeakStatementRef>) {
                        // a declaration
                    }
                    else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                        walk_stmt(value);
                    }
                    else if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                        walk_expr(value);
                    }
                    else {
                        VISITOR_RECURSE(visitor, name, value)
                        else VISITOR_RECURSE_ARRAY(visitor, name, value)
                    }
                });
            };
            walk_stmt = [&](ebm::StatementRef ref) {
                if (!result || is_nil(ref) || !seen.insert(get_id(ref)).second) {
                    return;
                }
                auto stmt = ctx.repository().get_statement(ref);
                if (!stmt) {
                    result = unexpect_error("statement {} not found", get_id(ref));
                    return;
                }
                walk_refs(stmt->body);
            };
            auto note_member = [&](ebm::ExpressionRef access, ebm::ExpressionRef member) -> expected<void> {
                MAYBE(member_expr, ctx.repository().get_expression(member));
                if (auto id = member_expr.body.id()) {
                    MAYBE(decl, ctx.repository().get_statement(from_weak(*id)));
                    if (decl.body.property_decl()) {
                        refs.properties.emplace_back(from_weak(*id), access);
                    }
                }
                return {};
            };
            walk_expr = [&](ebm::ExpressionRef ref) {
                if (!result || is_nil(ref) || !seen.insert(get_id(ref)).second) {
                    return;
                }
                auto expr = ctx.repository().get_expression(ref);
                if (!expr) {
                    result = unexpect_error("expression {} not found", get_id(ref));
                    return;
                }
                if (auto id = expr->body.id()) {
                    refs.declarations.insert(get_id(*id));
                }
                if (auto member = expr->body.member(); member && expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                    result = note_member(ref, *member);
                }
                walk_refs(expr->body);
            };
            walk_stmt(code);
            MAYBE_VOID(walked, result);
            return refs;
        }

        // The states of `format` that are in `declarations`. The length that a setter of an array stores
        // is the expression of the decoder or the encoder, so the parameters of those count too.
        expected<void> add_states(ConverterContext& ctx, ebm::WeakStatementRef format, const std::unordered_set<std::uint64_t>& declarations, StateSet& states) {
            MAYBE(encdec, ctx.state().get_format_encode_decode(from_weak(format)));
            for (auto& v : encdec.state_variables) {
                for (auto& def : {v.prop_get_var_def, v.prop_set_var_def, v.enc_var_def, v.dec_var_def}) {
                    if (declarations.contains(get_id(def))) {
                        states.insert(v.ast_field.get());
                    }
                }
            }
            return {};
        }

        expected<void> append_state_params(ConverterContext& ctx, ebm::StatementRef func_ref, const StateSet& states, bool is_getter) {
            MAYBE(func, access_field<"func_decl">(ctx.repository(), func_ref));
            MAYBE(encdec, ctx.state().get_format_encode_decode(from_weak(func.parent_format)));
            for (auto& v : encdec.state_variables) {
                if (!states.contains(v.ast_field.get())) {
                    continue;
                }
                const auto def = is_getter ? v.prop_get_var_def : v.prop_set_var_def;
                append(func.params, def);
                MAYBE(param_decl, access_field<"param_decl">(ctx.repository(), def));
                param_decl.related_function = to_weak(func_ref);
            }
            return {};
        }

        // The accessors of a property take the states that decide whether the field is there: those
        // that its conditions read, and those of the getters that its conditions call.
        expected<void> add_state_params_of_accessors(TransformContext& tctx) {
            auto& ctx = tctx.context();
            struct Accessors {
                ebm::StatementRef getter, setter;
                CodeRefs getter_refs, setter_refs;
                StateSet getter_states;
            };
            std::map<std::uint64_t, Accessors> props;
            std::vector<ebm::StatementRef> functions;  // of the user; they have no state
            for (auto& stmt : tctx.statement_repository().get_all()) {
                if (auto prop = stmt.body.property_decl()) {
                    auto& a = props[get_id(stmt.id)];
                    a.getter = prop->getter_function.id;
                    a.setter = prop->setter_function.id;
                    MAYBE(getter, access_field<"func_decl">(ctx.repository(), a.getter));
                    MAYBE(setter, access_field<"func_decl">(ctx.repository(), a.setter));
                    MAYBE(getter_refs, collect_refs(ctx, getter.body));
                    MAYBE(setter_refs, collect_refs(ctx, setter.body));
                    a.getter_refs = std::move(getter_refs);
                    a.setter_refs = std::move(setter_refs);
                    MAYBE_VOID(direct, add_states(ctx, getter.parent_format, a.getter_refs.declarations, a.getter_states));
                }
                else if (auto func = stmt.body.func_decl();
                         func && (func->kind == ebm::FunctionKind::METHOD || func->kind == ebm::FunctionKind::NORMAL)) {
                    functions.push_back(stmt.id);
                }
            }
            auto add_from_getters = [&](const CodeRefs& refs, StateSet& states) {
                const auto before = states.size();
                for (auto& [prop, _] : refs.properties) {
                    if (auto found = props.find(get_id(prop)); found != props.end()) {
                        const auto from = found->second.getter_states;  // copy: it can be `states` itself
                        states.insert(from.begin(), from.end());
                    }
                }
                return states.size() != before;
            };
            for (bool changed = true; changed;) {
                changed = false;
                for (auto& [_, a] : props) {
                    changed = add_from_getters(a.getter_refs, a.getter_states) || changed;
                }
            }
            for (auto& [_, a] : props) {
                MAYBE_VOID(getter_params, append_state_params(ctx, a.getter, a.getter_states, true));
                MAYBE(setter, access_field<"func_decl">(ctx.repository(), a.setter));
                StateSet setter_states;
                MAYBE_VOID(direct, add_states(ctx, setter.parent_format, a.setter_refs.declarations, setter_states));
                add_from_getters(a.setter_refs, setter_states);
                MAYBE_VOID(setter_params, append_state_params(ctx, a.setter, setter_states, false));
            }
            for (auto& func_ref : functions) {
                MAYBE(func, access_field<"func_decl">(ctx.repository(), func_ref));
                MAYBE(refs, collect_refs(ctx, func.body));
                for (auto& [prop, access] : refs.properties) {
                    auto found = props.find(get_id(prop));
                    if (found == props.end() || found->second.getter_states.empty()) {
                        continue;
                    }
                    std::string at;
                    for (auto& loc : tctx.debug_locations()) {
                        if (get_id(loc.ident) == get_id(access)) {
                            at = std::format("{}:{}: ", ctx.state().get_source_file(loc.file_id.value()), loc.line.value());
                            break;
                        }
                    }
                    MAYBE(decl, access_field<"property_decl">(ctx.repository(), prop));
                    std::string name = "a field";
                    if (auto ident = tctx.identifier_repository().get(decl.name)) {
                        name = ident->body.data;
                    }
                    std::string_view state;
                    MAYBE(encdec, ctx.state().get_format_encode_decode(from_weak(decl.parent_format)));
                    for (auto& v : encdec.state_variables) {
                        if (found->second.getter_states.contains(v.ast_field.get())) {
                            state = v.ast_field->ident->ident;
                            break;
                        }
                    }
                    return unexpect_error("{}{}", at, state_decides_field_message(name, state));
                }
            }
            return {};
        }
    }  // namespace

    expected<void> add_state_params_of_setter(TransformContext& tctx, ebm::StatementRef setter) {
        auto& ctx = tctx.context();
        MAYBE(func, access_field<"func_decl">(ctx.repository(), setter));
        MAYBE(refs, collect_refs(ctx, func.body));
        StateSet states;
        MAYBE_VOID(direct, add_states(ctx, func.parent_format, refs.declarations, states));
        for (auto& [prop, _] : refs.properties) {
            MAYBE(decl, access_field<"property_decl">(ctx.repository(), prop));
            MAYBE(getter, access_field<"func_decl">(ctx.repository(), decl.getter_function.id));
            std::unordered_set<std::uint64_t> params;
            for (auto& p : getter.params.container) {
                params.insert(get_id(p));
            }
            MAYBE_VOID(from_getter, add_states(ctx, getter.parent_format, params, states));
        }
        return append_state_params(ctx, setter, states, false);
    }

    expected<void> derive_property_setter_getter(TransformContext& tctx) {
        auto& ctx = tctx.context();
        auto& all_stmts = tctx.statement_repository().get_all();
        size_t current_index = all_stmts.size();
        // A property of an arm (a union inside an arm of another union) is also a member of the
        // property of the outer struct. Its own conditions say nothing of the outer arm, so its
        // accessors are built from the outermost property, through only the branches that lead
        // to it: they then check that the outer arms are the current ones (ebm2c has no tag of
        // a union to check them with an INIT_CHECK).
        std::unordered_map<std::uint64_t, ebm::StatementRef> enclosing_property;  // property -> property that has it as a member
        for (size_t i = 0; i < current_index; i++) {
            if (auto outer = all_stmts[i].body.property_decl()) {
                for (auto& b : outer->members.container) {
                    MAYBE(member_stmt, ctx.repository().get_statement(b));
                    MAYBE(member, member_stmt.body.property_member_decl());
                    if (is_nil(member.field)) {
                        continue;
                    }
                    MAYBE(field_stmt, ctx.repository().get_statement(member.field));
                    if (field_stmt.body.property_decl()) {
                        enclosing_property[get_id(member.field)] = all_stmts[i].id;
                    }
                }
            }
        }
        for (size_t i = 0; i < current_index; i++) {
            auto& s = all_stmts[i];
            if (auto prop = s.body.property_decl()) {
                auto copy = *prop;  // avoid effect of memory relocation of adding object
                prop = &copy;
                std::vector<ebm::StatementRef> path{s.id};  // see build_accessor
                for (auto found = enclosing_property.find(get_id(s.id)); found != enclosing_property.end(); found = enclosing_property.find(get_id(found->second))) {
                    if (std::find_if(path.begin(), path.end(), [&](auto& r) { return get_id(r) == get_id(found->second); }) != path.end()) {
                        return unexpect_error("a property and the properties that enclose it make a cycle");
                    }
                    path.insert(path.begin(), found->second);
                }
                ebm::FunctionDecl getter, setter;
                MAYBE(getter_id, ctx.repository().new_statement_id());
                MAYBE(setter_id, ctx.repository().new_statement_id());
                getter.kind = ebm::FunctionKind::PROPERTY_GETTER;
                setter.kind = ebm::FunctionKind::PROPERTY_SETTER;
                setter.attribute.is_mutable(true);
                setter.property(to_weak(s.id));
                getter.property(to_weak(s.id));
                getter.name = prop->name;
                setter.name = prop->name;
                getter.parent_format = prop->parent_format;
                setter.parent_format = prop->parent_format;
                // getter return value
                {
                    ebm::TypeBody ptr_type;
                    ptr_type.kind = prop->merge_mode == ebm::MergeMode::STRICT_TYPE ? ebm::TypeKind::PTR : ebm::TypeKind::OPTIONAL;
                    if (ptr_type.kind == ebm::TypeKind::PTR) {
                        ptr_type.pointee_type(prop->property_type);
                    }
                    else {
                        ptr_type.inner_type(prop->property_type);
                    }
                    EBMA_ADD_TYPE(ret_type, std::move(ptr_type));
                    getter.return_type = ret_type;
                }
                // setter return value and arguments
                EBM_DEFINE_PARAMETER(arg, {}, prop->property_type, false, setter_id);
                {
                    ebm::TypeBody set_return;
                    set_return.kind = ebm::TypeKind::PROPERTY_SETTER_RETURN;
                    EBMA_ADD_TYPE(ret_type, std::move(set_return));
                    setter.return_type = ret_type;
                    append(setter.params, arg_def);
                    // ADR 0034: the setter stores this parameter into the owned
                    // field (`self.<field> = (cast)arg` in the setter match below),
                    // so it must be owned, not borrowed. The convert-time mutation
                    // analysis never sees that assignment because the setter is
                    // synthesized here in a transform; mark the parameter mutated so
                    // param_visitor / as_arg consistently pick owned over borrow.
                    {
                        MAYBE(arg_stmt, ctx.repository().get_statement(arg_def));
                        MAYBE(arg_param_decl, arg_stmt.body.param_decl());
                        arg_param_decl.is_mutated(true);
                    }
                }
                std::string prop_name = "(unnamed)";
                if (auto ident = tctx.identifier_repository().get(prop->name)) {
                    prop_name = ident->body.data;
                }
                // Builds the accessor body of property `p` for the getter or the setter:
                // [INIT_CHECKs of the variant alternatives the conditions read, match, default return].
                //
                // The INIT_CHECKs go in front of the match so the names they bind exist
                // where the conditions are evaluated; in the getter a missing alternative
                // then returns "absent" before any condition is read.
                //
                // A member that is itself a property (a union field inside a branch of
                // another union field) gets that property's body as its branch body, so
                // the accessor follows the inner property's own conditions and returns
                // "absent" / FAILED when they do not hold, instead of dereferencing the
                // inner getter's result.
                //
                // path: the properties from the outermost one in to this one (see enclosing_property);
                // at depth < path.size() - 1, only the branch to path[depth + 1] is built.
                std::function<expected<ebm::StatementRef>(const ebm::PropertyDecl&, bool, size_t)> build_accessor;
                build_accessor = [&](const ebm::PropertyDecl& p, bool is_getter, size_t depth) -> expected<ebm::StatementRef> {
                    const auto func_id = is_getter ? getter_id : setter_id;
                    const auto check_type = is_getter ? ebm::InitCheckType::union_get : ebm::InitCheckType::union_set;
                    std::vector<ebm::ExpressionRef> conditions{is_getter ? p.getter_condition : p.setter_condition};
                    std::vector<ebm::PropertyMemberDecl> members;  // copies: adding objects may relocate the repository
                    const bool to_inner = depth + 1 < path.size();
                    for (auto& b : p.members.container) {
                        MAYBE(stmt, ctx.repository().get_statement(b));
                        MAYBE(member, stmt.body.property_member_decl());
                        members.push_back(member);
                        if (to_inner && get_id(member.field) != get_id(path[depth + 1])) {
                            // not the branch to the property of the arm: it stays, so that a branch
                            // before that one still comes first, but gives "absent" / FAILED
                            members.back().field = {};
                        }
                        conditions.push_back(is_getter ? member.getter_condition : member.setter_condition);
                    }
                    MAYBE(hoisted, structs_read_by_conditions(ctx, conditions, p.parent_format, prop_name));
                    auto is_hoisted = [&](ebm::WeakStatementRef level) {
                        return std::find_if(hoisted.begin(), hoisted.end(), [&](auto& h) { return get_id(h) == get_id(level); }) != hoisted.end();
                    };
                    ebm::StatementRef default_return;
                    if (is_getter) {
                        EBM_DEFAULT_VALUE(default_, getter.return_type);  // nullptr
                        EBM_RETURN(ret_, default_, getter_id);
                        default_return = ret_;
                    }
                    else {
                        EBM_SETTER_STATUS(default_status, setter.return_type, ebm::SetterStatus::FAILED);
                        EBM_RETURN(ret_, default_status, setter_id);
                        default_return = ret_;
                    }
                    ebm::MatchStatement m;
                    m.target = is_getter ? p.getter_condition : p.setter_condition;
                    for (auto& member : members) {
                        ebm::MatchBranch br;
                        br.condition = make_condition(is_getter ? member.getter_condition : member.setter_condition);
                        if (is_nil(member.field)) {
                            br.body = default_return;
                        }
                        else {
                            MAYBE(field_stmt, ctx.repository().get_statement(member.field));
                            std::optional<ebm::PropertyDecl> nested;
                            if (auto nested_prop = field_stmt.body.property_decl()) {
                                nested = *nested_prop;
                            }
                            std::optional<ebm::WeakStatementRef> parent_struct;
                            if (auto field_decl = field_stmt.body.field_decl()) {
                                parent_struct = field_decl->parent_struct;
                            }
                            if (nested) {
                                MAYBE(nested_body, build_accessor(*nested, is_getter, to_inner ? depth + 1 : path.size()));
                                br.body = nested_body;
                            }
                            else {
                                ebm::Block block;
                                if (!is_getter) {
                                    // the type of the field, read without adding objects, so that only a setter with a check changes
                                    MAYBE(arm_field_stmt, ctx.repository().get_statement(member.field));
                                    MAYBE(arm_field_decl, arm_field_stmt.body.field_decl());
                                    const auto arm_field_type = arm_field_decl.field_type;
                                    MAYBE(range_check, setter_arm_range_check(ctx, arg, prop->property_type, arm_field_type, setter.return_type, setter_id));
                                    if (range_check) {
                                        append(block, *range_check);
                                    }
                                }
                                if (parent_struct) {
                                    // Walk the variant containment chain from the leaf
                                    // field's parent_struct outward to the property's
                                    // parent_format. Each level needs its own INIT_CHECK
                                    // so backends that map variants to runtime-typed
                                    // values (e.g. Go interface) can narrow at every
                                    // chain step. ebm2c skips INIT_CHECK emission so
                                    // chain depth has no cost there. Levels already
                                    // checked in front of the match are not checked again.
                                    MAYBE(chain, variant_chain(ctx, *parent_struct, p.parent_format));
                                    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                                        if (is_hoisted(*it)) {
                                            continue;
                                        }
                                        MAYBE(check, variant_check(ctx, *it, check_type, func_id));
                                        append(block, check);
                                    }
                                }
                                MAYBE(self_expr, ctx.state().get_self_ref_for_id(member.field));
                                MAYBE(self_expr_body, ctx.repository().get_expression(self_expr));
                                auto expr_type = self_expr_body.body.type;
                                if (is_getter) {
                                    if (prop->merge_mode == ebm::MergeMode::STRICT_TYPE) {
                                        EBM_ADDRESSOF(addr, getter.return_type, self_expr);
                                        EBM_RETURN(ret_, addr, getter_id);
                                        append(block, ret_);
                                    }
                                    else {
                                        EBM_CAST(casted, prop->property_type, expr_type, self_expr);
                                        EBM_OPTIONALOF(opt, getter.return_type, casted);
                                        EBM_RETURN(ret_, opt, getter_id);
                                        append(block, ret_);
                                    }
                                }
                                else {
                                    EBM_CAST(casted_arg, expr_type, prop->property_type, arg);
                                    EBM_ASSIGNMENT(assign, self_expr, casted_arg);
                                    append(block, assign);
                                    EBM_SETTER_STATUS(success_status, setter.return_type, ebm::SetterStatus::SUCCESS);
                                    EBM_RETURN(success_return, success_status, setter_id);
                                    append(block, success_return);
                                }
                                EBM_BLOCK(b, std::move(block));
                                br.body = b;
                            }
                        }
                        ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_BRANCH};
                        body.match_branch(std::move(br));
                        EBMA_ADD_STATEMENT(s, std::move(body));
                        append(m.branches, s);
                    }
                    MAYBE_VOID(lowered, ctx.get_statement_converter().derive_match_lowered_if(m, false));
                    ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_STATEMENT};
                    body.match_statement(std::move(m));
                    EBMA_ADD_STATEMENT(match, std::move(body));
                    ebm::Block accessor_block;
                    for (auto& level : hoisted) {
                        MAYBE(check, variant_check(ctx, level, check_type, func_id));
                        append(accessor_block, check);
                    }
                    append(accessor_block, match);
                    append(accessor_block, default_return);
                    EBM_BLOCK(block_ref, std::move(accessor_block));
                    return block_ref;
                };
                MAYBE(outermost_stmt, ctx.repository().get_statement(path.front()));
                MAYBE(outermost_decl, outermost_stmt.body.property_decl());
                const auto outermost = outermost_decl;  // copy: adding objects may relocate the repository
                MAYBE(gblock, build_accessor(outermost, true, 0));
                getter.body = gblock;
                MAYBE(sblock, build_accessor(outermost, false, 0));
                setter.body = sblock;
                ebm::StatementBody func{.kind = ebm::StatementKind::FUNCTION_DECL};
                func.func_decl(std::move(getter));
                EBMA_ADD_STATEMENT(getter_ref, getter_id, std::move(func));
                func.func_decl(std::move(setter));
                EBMA_ADD_STATEMENT(setter_ref, setter_id, std::move(func));
                prop = all_stmts[i].body.property_decl();  // refresh
                prop->getter_function = ebm::LoweredStatementRef{getter_ref};
                prop->setter_function = ebm::LoweredStatementRef{setter_ref};
            }
        }
        MAYBE_VOID(params, add_state_params_of_accessors(tctx));
        return {};
    }
}  // namespace ebmgen