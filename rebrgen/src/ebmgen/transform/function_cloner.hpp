/*license*/
#pragma once
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>
#include "../converter.hpp"
#include "../convert/helper.hpp"
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"
#include "transform.hpp"

namespace ebmgen {

    inline bool is_decl_boundary(ebm::StatementKind k) {
        switch (k) {
            case ebm::StatementKind::FUNCTION_DECL:
            case ebm::StatementKind::FIELD_DECL:
            case ebm::StatementKind::COMPOSITE_FIELD_DECL:
            case ebm::StatementKind::ENUM_DECL:
            case ebm::StatementKind::ENUM_MEMBER_DECL:
            case ebm::StatementKind::STRUCT_DECL:
            case ebm::StatementKind::UNION_DECL:
            case ebm::StatementKind::UNION_MEMBER_DECL:
            case ebm::StatementKind::PROGRAM_DECL:
            case ebm::StatementKind::PROPERTY_DECL:
            case ebm::StatementKind::PROPERTY_MEMBER_DECL:
            case ebm::StatementKind::METADATA:
            case ebm::StatementKind::IMPORT_MODULE:
            case ebm::StatementKind::ENDIAN_VARIABLE:  // shared endian state; may live outside the function body
                return true;
            default:
                return false;
        }
    }

    // The functions share the declaration of a constant, as encode and decode do: some languages write it
    // outside of them
    inline bool is_shared_declaration(const ebm::StatementBody& body) {
        if (is_decl_boundary(body.kind)) {
            return true;
        }
        auto* var = body.var_decl();
        return var && var->decl_kind() == ebm::VariableDeclKind::CONSTANT;
    }

    // Copies the body of a function for a second function that is made from it. What is not the same
    // in the second one is in clone_stmt and clone_expr of each pass.
    struct FunctionCloner {
        TransformContext& tctx;
        ConverterContext& ctx;

        const char* pass;  // for messages

        std::unordered_map<std::uint64_t, ebm::StatementRef> stmt_map;
        std::unordered_map<std::uint64_t, ebm::ExpressionRef> expr_map;
        std::vector<ebm::StatementRef> cloned_stmts;
        std::vector<ebm::ExpressionRef> cloned_exprs;

        FunctionCloner(TransformContext& tctx, const char* pass)
            : tctx(tctx), ctx(tctx.context()), pass(pass) {}
        virtual ~FunctionCloner() = default;

        virtual expected<ebm::StatementRef> clone_stmt(ebm::StatementRef ref) = 0;
        virtual expected<ebm::ExpressionRef> clone_expr(ebm::ExpressionRef ref) = 0;

        template <class Body>
        expected<void> rewrite_refs(Body& body) {
            std::optional<Error> deferred;
            body.visit([&](auto&& visitor, const char* name, auto&& val) -> void {
                if (deferred) {
                    return;
                }
                using U = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<U, ebm::WeakStatementRef>) {
                    // deferred to fix_weak_refs (identity if target not cloned)
                }
                else if constexpr (std::is_same_v<U, ebm::LoweredStatementRef>) {
                    auto r = clone_stmt(val.id);
                    if (!r) {
                        deferred = std::move(r.error());
                        return;
                    }
                    val.id = *r;
                }
                else if constexpr (std::is_same_v<U, ebm::LoweredExpressionRef>) {
                    auto r = clone_expr(val.id);
                    if (!r) {
                        deferred = std::move(r.error());
                        return;
                    }
                    val.id = *r;
                }
                else if constexpr (std::is_same_v<U, ebm::StatementRef>) {
                    auto r = clone_stmt(val);
                    if (!r) {
                        deferred = std::move(r.error());
                        return;
                    }
                    val = *r;
                }
                else if constexpr (std::is_same_v<U, ebm::ExpressionRef>) {
                    auto r = clone_expr(val);
                    if (!r) {
                        deferred = std::move(r.error());
                        return;
                    }
                    val = *r;
                }
                else if constexpr (std::is_same_v<U, ebm::TypeRef> || std::is_same_v<U, ebm::IdentifierRef> ||
                                   std::is_same_v<U, ebm::StringRef> || std::is_same_v<U, ebm::AnyRef>) {
                    // shared tables; keep as-is
                }
                else
                    VISITOR_RECURSE_CONTAINER(visitor, name, val)
                else VISITOR_RECURSE(visitor, name, val)
            });
            if (deferred) {
                return unexpect_error(std::move(*deferred));
            }
            return {};
        }

        template <class Body>
        void rewrite_weak(Body& body) {
            body.visit([&](auto&& visitor, const char* name, auto&& val) -> void {
                using U = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<U, ebm::WeakStatementRef>) {
                    if (auto it = stmt_map.find(get_id(val.id)); it != stmt_map.end()) {
                        val.id = it->second;
                    }
                }
                else if constexpr (std::is_same_v<U, ebm::StatementRef> || std::is_same_v<U, ebm::ExpressionRef> ||
                                   std::is_same_v<U, ebm::LoweredStatementRef> || std::is_same_v<U, ebm::LoweredExpressionRef> ||
                                   std::is_same_v<U, ebm::TypeRef> || std::is_same_v<U, ebm::IdentifierRef> ||
                                   std::is_same_v<U, ebm::StringRef> || std::is_same_v<U, ebm::AnyRef>) {
                    // already final
                }
                else
                    VISITOR_RECURSE_CONTAINER(visitor, name, val)
                else VISITOR_RECURSE(visitor, name, val)
            });
        }

        // after all of the functions are copied: the weak references go to the copies
        expected<void> rebind_weak_refs() {
            for (auto& ref : cloned_stmts) {
                auto* s = ctx.repository().get_statement(ref);
                if (!s) {
                    return unexpect_error("{}: cloned statement {} not found", pass, get_id(ref));
                }
                rewrite_weak(s->body);
            }
            for (auto& ref : cloned_exprs) {
                auto* e = ctx.repository().get_expression(ref);
                if (!e) {
                    return unexpect_error("{}: cloned expression {} not found", pass, get_id(ref));
                }
                rewrite_weak(e->body);
            }
            return {};
        }

        expected<void> register_method(ebm::WeakStatementRef parent_format, ebm::StatementRef variant) {
            auto format_ref = from_weak(parent_format);
            if (is_nil(format_ref)) {
                print_if_verbose(pass, ": variant ", get_id(variant), " has no parent format; it may be removed as unused\n");
                return {};
            }
            auto* fmt = ctx.repository().get_statement(format_ref);
            if (!fmt) {
                return unexpect_error("{}: parent format {} not found", pass, get_id(format_ref));
            }
            auto struct_decl = fmt->body.struct_decl();
            if (!struct_decl) {
                return unexpect_error("{}: parent format {} is not a struct decl but {}", pass, get_id(format_ref), to_string(fmt->body.kind));
            }
            if (struct_decl->has_functions()) {
                append(*struct_decl->methods(), variant);
            }
            else {
                struct_decl->has_functions(true);
                ebm::Block methods;
                append(methods, variant);
                struct_decl->methods(std::move(methods));
            }
            return {};
        }
    };
}  // namespace ebmgen
