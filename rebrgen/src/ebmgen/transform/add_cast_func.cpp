/*license*/

#include <format>
#include <string>
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/access.hpp"
#include "ebmgen/converter.hpp"
#include "../convert/helper.hpp"

namespace ebmgen {
    // The integer a format stands for is known only if the format has a method that gives
    // it. Without one the cast has no meaning, and a backend would only find an object
    // where it needs a number. Runs before the other transforms: the accessors they derive
    // for merged fields hold casts of formats that are never generated.
    expected<void> check_format_casts(TransformContext& tctx) {
        for (auto& expr : tctx.expression_repository().get_all()) {
            auto cast = expr.body.type_cast_desc();
            if (!cast || cast->cast_kind != ebm::CastType::OTHER) {
                continue;
            }
            MAYBE(from_type, tctx.type_repository().get(cast->from_type));
            MAYBE(to_type, tctx.type_repository().get(expr.body.type));
            const auto to = to_type.body.kind;
            const bool to_integer = to == ebm::TypeKind::INT || to == ebm::TypeKind::UINT || to == ebm::TypeKind::USIZE || to == ebm::TypeKind::ENUM;
            if (!to_integer || (from_type.body.kind != ebm::TypeKind::STRUCT && from_type.body.kind != ebm::TypeKind::RECURSIVE_STRUCT)) {
                continue;
            }
            std::string name = "(no name)";
            if (auto id = from_type.body.id()) {
                if (auto decl = access_field<"struct_decl">(tctx.context().repository(), from_weak(*id))) {
                    if (auto ident = tctx.identifier_repository().get(decl->name)) {
                        name = ident->body.data;
                    }
                }
            }
            // The field that is used, or the last part of `a.b`
            std::string value;
            auto source = cast->source_expr;
            if (auto member = access_field<"body.member">(tctx.context().repository(), source)) {
                source = *member;
            }
            if (auto id = access_field<"body.id">(tctx.context().repository(), source)) {
                if (auto stmt = tctx.statement_repository().get(from_weak(*id))) {
                    if (auto field = stmt->body.field_decl()) {
                        if (auto ident = tctx.identifier_repository().get(field->name)) {
                            value = std::format(" (field '{}')", ident->body.data);
                        }
                    }
                }
            }
            return unexpect_error("format '{}' is used as an integer{}, but has no method that converts it to one, like `fn u64() -> u64: return value`", name, value);
        }
        return {};
    }

    expected<void> add_cast_func(TransformContext& tctx) {
        auto& ctx = tctx.context();
        auto& exprs = tctx.expression_repository().get_all();
        size_t max_size = exprs.size();
        for (size_t i = 0; i < max_size; i++) {
            auto& c = exprs[i];
            if (auto cast = c.body.type_cast_desc()) {
                if (cast->cast_kind != ebm::CastType::FUNCTION_CAST) {
                    continue;
                }
                MAYBE(from_type, ctx.repository().get_type(cast->from_type));
                auto id = from_type.body.id();
                if (!id) {
                    return unexpect_error("from_type has no id in add_cast_func: {}", to_string(from_type.body.kind));
                }
                MAYBE(stmt, ctx.repository().get_statement(id->id));
                auto fmt_decl = stmt.body.struct_decl();
                if (!fmt_decl) {
                    return unexpect_error("from_type is not struct in add_cast_func: {}", to_string(from_type.body.kind));
                }
                auto methods = fmt_decl->methods();
                if (!methods) {
                    return unexpect_error("from_type has no methods in add_cast_func: {}", to_string(from_type.body.kind));
                }
                MAYBE(to_type, ctx.repository().get_type(c.body.type));
                bool is_int_like = to_type.body.kind == ebm::TypeKind::INT ||
                                   to_type.body.kind == ebm::TypeKind::UINT ||
                                   to_type.body.kind == ebm::TypeKind::USIZE;
                const bool is_enum = to_type.body.kind == ebm::TypeKind::ENUM;
                size_t int_like_size = 0;
                ebm::WeakStatementRef candidate;
                for (auto& m : methods->container) {
                    MAYBE(decl, ctx.repository().get_statement(m));
                    auto func_decl = decl.body.func_decl();
                    if (!func_decl) {
                        return unexpect_error("method is not function in add_cast_func: {}", to_string(decl.body.kind));
                    }
                    if (func_decl->kind != ebm::FunctionKind::CAST) {
                        continue;
                    }
                    if (get_id(func_decl->return_type) == get_id(c.body.type)) {
                        candidate = to_weak(m);
                        break;
                    }
                    if (is_int_like || is_enum) {
                        MAYBE(ret_type, ctx.repository().get_type(func_decl->return_type));
                        if ((ret_type.body.kind == ebm::TypeKind::INT ||
                             ret_type.body.kind == ebm::TypeKind::UINT ||
                             ret_type.body.kind == ebm::TypeKind::USIZE)) {
                            candidate = to_weak(m);
                        }
                    }
                }
                if (is_nil(candidate)) {
                    return unexpect_error("no suitable cast function found in add_cast_func for type '{}'", to_string(from_type.body.kind));
                }

                MAYBE(func, access_field<"func_decl">(ctx.repository(), candidate));
                ebm::FuncTypeDesc fn_type;
                fn_type.return_type = func.return_type;
                for (auto& arg : func.params.container) {
                    MAYBE(param, access_field<"param_decl">(ctx.repository(), arg));
                    append(fn_type.params, param.param_type);
                }
                fn_type.annotation(ebm::FuncTypeAnnotation::METHOD);
                ebm::TypeBody fn_type_body{.kind = ebm::TypeKind::FUNCTION};
                fn_type_body.func_desc(std::move(fn_type));
                EBMA_ADD_TYPE(fn_type_ref, std::move(fn_type_body));

                // BE CAREFUL, from here we modify exprs
                auto cast_copy = *cast;
                EBM_IDENTIFIER(ident, candidate.id, fn_type_ref);
                EBM_MEMBER_ACCESS(member, fn_type_ref, cast_copy.source_expr, ident);
                ebm::CallDesc call;
                call.callee = member;
                EBM_CALL(method_call, fn_type.return_type, std::move(call));
                if (is_enum && get_id(fn_type.return_type) != get_id(exprs[i].body.type)) {
                    // The method gives the integer; what is left is the same conversion as
                    // for any other integer.
                    auto enum_type = exprs[i].body.type;
                    MAYBE(kind, ctx.get_type_converter().get_cast_type(enum_type, fn_type.return_type));
                    exprs[i].body = make_cast(enum_type, fn_type.return_type, method_call, kind);
                    continue;
                }
                exprs[i].body.type_cast_desc()->cast_call(ebm::LoweredExpressionRef{method_call});
            }
        }
        return {};
    }
}  // namespace ebmgen