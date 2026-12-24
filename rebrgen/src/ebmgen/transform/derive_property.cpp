/*license*/
#include "transform.hpp"
#include "ebm/extended_binary_module.hpp"
#include "../convert/helper.hpp"

namespace ebmgen {
    namespace {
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

        expected<ebm::StatementRef> variant_check(ConverterContext& ctx, ebm::WeakStatementRef alt_struct, ebm::InitCheckType typ, ebm::StatementRef func) {
            ebm::TypeBody body{.kind = ebm::TypeKind::STRUCT};
            body.id(alt_struct);
            EBMA_ADD_TYPE(struct_type_ref, std::move(body));
            MAYBE(init_check_opt, handle_variant_alternative(ctx, struct_type_ref, typ, func));
            MAYBE(init_check_pair, init_check_opt);
            return init_check_pair.first;
        }
    }  // namespace

    expected<void> derive_property_setter_getter(TransformContext& tctx) {
        auto& ctx = tctx.context();
        auto& all_stmts = tctx.statement_repository().get_all();
        size_t current_index = all_stmts.size();
        for (size_t i = 0; i < current_index; i++) {
            auto& s = all_stmts[i];
            if (auto prop = s.body.property_decl()) {
                auto copy = *prop;  // avoid effect of memory relocation of adding object
                prop = &copy;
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
                MAYBE(encdec_ref, ctx.state().get_format_encode_decode(from_weak(getter.parent_format)));
                auto copy_state_vars = encdec_ref.state_variables;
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

                    for (auto& v : copy_state_vars) {
                        append(getter.params, v.prop_get_var_def);
                        // at here, fill prop_get_var_def's related_function field with getter_id
                        MAYBE(var_stmt, ctx.repository().get_statement(v.prop_get_var_def));
                        MAYBE(param_decl, var_stmt.body.param_decl());
                        param_decl.related_function = to_weak(getter_id);
                    }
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

                    for (auto& v : copy_state_vars) {
                        append(setter.params, v.prop_set_var_def);
                        // at here, fill prop_set_var_def's related_function field with setter_id
                        MAYBE(var_stmt, ctx.repository().get_statement(v.prop_set_var_def));
                        MAYBE(param_decl, var_stmt.body.param_decl());
                        param_decl.related_function = to_weak(setter_id);
                    }
                }
                // Variant alternatives whose fields the getter/setter conditions read.
                // Their INIT_CHECKs go in front of the match so the names they bind
                // exist where the conditions are evaluated. In the getter a missing
                // alternative then returns "absent" before any condition is read.
                std::vector<ebm::ExpressionRef> getter_conditions{prop->getter_condition}, setter_conditions{prop->setter_condition};
                for (auto& b : prop->members.container) {
                    MAYBE(stmt, ctx.repository().get_statement(b));
                    MAYBE(member, stmt.body.property_member_decl());
                    getter_conditions.push_back(member.getter_condition);
                    setter_conditions.push_back(member.setter_condition);
                }
                std::string prop_name = "(unnamed)";
                if (auto ident = tctx.identifier_repository().get(prop->name)) {
                    prop_name = ident->body.data;
                }
                MAYBE(hoisted_get, structs_read_by_conditions(ctx, getter_conditions, prop->parent_format, prop_name));
                MAYBE(hoisted_set, structs_read_by_conditions(ctx, setter_conditions, prop->parent_format, prop_name));
                std::vector<ebm::WeakStatementRef>* hoisted = &hoisted_get;
                auto is_hoisted = [&](ebm::WeakStatementRef level) {
                    return std::find_if(hoisted->begin(), hoisted->end(), [&](auto& h) { return get_id(h) == get_id(level); }) != hoisted->end();
                };
                // getter match
                {
                    ebm::MatchStatement m;
                    m.target = prop->getter_condition;
                    EBM_DEFAULT_VALUE(default_, getter.return_type);  // nullptr
                    EBM_RETURN(default_return, default_, getter_id);
                    for (auto& b : prop->members.container) {
                        MAYBE(stmt, ctx.repository().get_statement(b));
                        MAYBE(member_ref, stmt.body.property_member_decl());
                        auto member = member_ref;  // copy to avoid memory relocation
                        ebm::MatchBranch br;
                        br.condition = make_condition(member.getter_condition);
                        if (is_nil(member.field)) {
                            br.body = default_return;
                        }
                        else {
                            MAYBE(self_expr, ctx.state().get_self_ref_for_id(member.field));
                            ebm::StatementRef ret;
                            if (prop->merge_mode == ebm::MergeMode::STRICT_TYPE) {
                                EBM_ADDRESSOF(addr, getter.return_type, self_expr);
                                EBM_RETURN(ret_, addr, getter_id);
                                ret = ret_;
                            }
                            else {
                                MAYBE(self_expr_body, ctx.repository().get_expression(self_expr));
                                auto expr_type = self_expr_body.body.type;
                                EBM_CAST(casted, prop->property_type, expr_type, self_expr);
                                EBM_OPTIONALOF(opt, getter.return_type, casted);
                                EBM_RETURN(ret_, opt, getter_id);
                                ret = ret_;
                            }
                            MAYBE(field_stmt, ctx.repository().get_statement(member.field));
                            if (auto field_decl = field_stmt.body.field_decl()) {
                                // Walk the variant containment chain from the leaf
                                // field's parent_struct outward to the property's
                                // parent_format. Each level needs its own INIT_CHECK
                                // so backends that map variants to runtime-typed
                                // values (e.g. Go interface) can narrow at every
                                // chain step. ebm2c skips INIT_CHECK emission so
                                // chain depth has no cost there.
                                // Levels already checked in front of the match (see
                                // hoisted_get) are not checked again.
                                MAYBE(chain, variant_chain(ctx, field_decl->parent_struct, prop->parent_format));
                                std::vector<ebm::StatementRef> init_checks;
                                for (auto& level : chain) {
                                    if (is_hoisted(level)) {
                                        continue;
                                    }
                                    MAYBE(check, variant_check(ctx, level, ebm::InitCheckType::union_get, getter_id));
                                    init_checks.push_back(check);
                                }
                                ebm::Block block;
                                for (auto it = init_checks.rbegin(); it != init_checks.rend(); ++it) {
                                    append(block, *it);
                                }
                                append(block, ret);
                                EBM_BLOCK(block_ref, std::move(block));
                                br.body = block_ref;
                            }
                            else {
                                br.body = ret;
                            }
                        }
                        ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_BRANCH};
                        body.match_branch(std::move(br));
                        EBMA_ADD_STATEMENT(s, std::move(body));
                        append(m.branches, s);
                    }
                    MAYBE_VOID(getter_lowered, ctx.get_statement_converter().derive_match_lowered_if(m, false));
                    ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_STATEMENT};
                    body.match_statement(std::move(m));
                    EBMA_ADD_STATEMENT(match, std::move(body));
                    ebm::Block getter_block;
                    for (auto& level : hoisted_get) {
                        MAYBE(check, variant_check(ctx, level, ebm::InitCheckType::union_get, getter_id));
                        append(getter_block, check);
                    }
                    append(getter_block, match);
                    append(getter_block, default_return);
                    EBM_BLOCK(gblock, std::move(getter_block));
                    getter.body = gblock;
                }
                // setter match
                hoisted = &hoisted_set;
                {
                    ebm::MatchStatement m;
                    m.target = prop->setter_condition;
                    EBM_SETTER_STATUS(default_status, setter.return_type, ebm::SetterStatus::FAILED);
                    EBM_RETURN(default_return, default_status, setter_id);
                    for (auto& b : prop->members.container) {
                        MAYBE(stmt, ctx.repository().get_statement(b));
                        MAYBE(member_ref, stmt.body.property_member_decl());
                        auto member = member_ref;  // copy to avoid memory relocation
                        ebm::MatchBranch br;
                        br.condition = make_condition(member.setter_condition);
                        if (is_nil(member.field)) {
                            br.body = default_return;
                        }
                        else {
                            ebm::Block block;
                            MAYBE(field_stmt, ctx.repository().get_statement(member.field));
                            if (auto field_decl = field_stmt.body.field_decl()) {
                                // Walk variant containment chain outward to
                                // emit one INIT_CHECK per level. See getter
                                // branch above for rationale.
                                // Levels already checked in front of the match (see
                                // hoisted_set) are not checked again.
                                MAYBE(chain, variant_chain(ctx, field_decl->parent_struct, prop->parent_format));
                                std::vector<ebm::StatementRef> init_checks;
                                for (auto& level : chain) {
                                    if (is_hoisted(level)) {
                                        continue;
                                    }
                                    MAYBE(check, variant_check(ctx, level, ebm::InitCheckType::union_set, setter_id));
                                    init_checks.push_back(check);
                                }
                                for (auto it = init_checks.rbegin(); it != init_checks.rend(); ++it) {
                                    append(block, *it);
                                }
                            }
                            MAYBE(self_expr, ctx.state().get_self_ref_for_id(member.field));
                            MAYBE(field_expr, ctx.repository().get_expression(self_expr));
                            auto expr_type = field_expr.body.type;
                            EBM_CAST(casted_arg, expr_type, prop->property_type, arg);
                            EBM_ASSIGNMENT(assign, self_expr, casted_arg);
                            append(block, assign);
                            EBM_SETTER_STATUS(success_status, setter.return_type, ebm::SetterStatus::SUCCESS);
                            EBM_RETURN(success_return, success_status, setter_id);
                            append(block, success_return);
                            EBM_BLOCK(b, std::move(block));
                            br.body = b;
                        }
                        ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_BRANCH};
                        body.match_branch(std::move(br));
                        EBMA_ADD_STATEMENT(s, std::move(body));
                        append(m.branches, s);
                    }
                    MAYBE_VOID(setter_lowered, ctx.get_statement_converter().derive_match_lowered_if(m, false));
                    ebm::StatementBody body{.kind = ebm::StatementKind::MATCH_STATEMENT};
                    body.match_statement(std::move(m));
                    EBMA_ADD_STATEMENT(match, std::move(body));
                    ebm::Block setter_block;
                    for (auto& level : hoisted_set) {
                        MAYBE(check, variant_check(ctx, level, ebm::InitCheckType::union_set, setter_id));
                        append(setter_block, check);
                    }
                    append(setter_block, match);
                    append(setter_block, default_return);
                    EBM_BLOCK(sblock, std::move(setter_block));
                    setter.body = sblock;
                }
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
        return {};
    }
}  // namespace ebmgen