/*license*/
#pragma once

#include <algorithm>
#include <unordered_set>
#include "ebm/extended_binary_module.hpp"
#include "ebmcodegen/stub/util.hpp"
#include "ebmgen/access.hpp"
#include "ebmgen/common.hpp"
#include "ebmgen/mapping.hpp"
namespace ebmcodegen::util {

    ebmgen::expected<std::vector<ebm::StatementRef>> sorted_struct(auto&& ctx) {
        ebmgen::MappingTable& module_ = get_visitor(ctx).module_;

        // 構造体IDをキーとして、その参照と依存先リストを保持する構造
        struct Node {
            ebm::StatementRef ref;
            std::vector<std::uint64_t> deps;
        };
        std::unordered_map<std::uint64_t, Node> struct_graph;
        std::vector<std::uint64_t> order_of_appearance;

        auto do_handle = [&](ebm::StatementRef stmt_ref, const ebm::StructDecl* struct_ptr) -> ebmgen::expected<void> {
            uint64_t id = get_id(stmt_ref);
            order_of_appearance.push_back(id);

            std::vector<std::uint64_t> deps;
            auto res = handle_fields(ctx, struct_ptr->fields, true, [&](ebm::StatementRef field_ref, auto&) -> ebmgen::expected<void> {
                MAYBE(field_decl, ebmgen::access_field<"body.field_decl">(module_, field_ref));
                MAYBE(tree, get_type_tree(ctx, field_decl.field_type));

                const ebm::Type* last_type = tree.back();
                if (last_type->body.kind == ebm::TypeKind::STRUCT) {
                    MAYBE(decl, ebmgen::access_field<"body.id">(module_, last_type));
                    deps.push_back(get_id(decl.id));
                }
                else if (last_type->body.kind == ebm::TypeKind::STRUCT_UNION) {
                    MAYBE(struct_union_desc, last_type->body.struct_union_desc());
                    for (auto& mem : struct_union_desc.variant_desc.members.container) {
                        MAYBE(member_type, module_.get_type(mem));
                        MAYBE(stmt_id, member_type.body.id());
                        deps.push_back(get_id(stmt_id));
                    }
                }
                else if (last_type->body.kind == ebm::TypeKind::VARIANT) {
                    MAYBE(variant_desc, last_type->body.variant_desc());
                    for (auto& member_ref : variant_desc.members.container) {
                        MAYBE(member_decl, ebmgen::access_field<"body.id">(module_, member_ref));
                        deps.push_back(get_id(member_decl.id));
                    }
                }
                return {};
            });

            if (!res) return ebmgen::unexpect_error(std::move(res.error()));
            struct_graph[id] = Node{stmt_ref, std::move(deps)};
            return {};
        };

        // 1. 全ての構造体をスキャンし、依存関係を一度だけ解析してキャッシュする
        for (auto& s : module_.module().statements) {
            auto* struct_ptr = s.body.struct_decl();
            if (!struct_ptr) continue;
            MAYBE_VOID(ok, do_handle(s.id, struct_ptr));
        }
        // aliasの場合も
        for (auto& alias : module_.module().aliases) {
            if (alias.hint != ebm::AliasHint::STATEMENT) {
                continue;
            }
            auto ref = from_any_ref<ebm::StatementRef>(alias.from);
            auto struct_decl = ebmgen::access_field<"body.struct_decl">(module_, ref);
            if (!struct_decl) {
                continue;
            }
            MAYBE_VOID(ok, do_handle(ref, struct_decl));
        }

        // 2. トポロジカルソートの実行
        std::vector<ebm::StatementRef> result;
        std::unordered_set<std::uint64_t> visited;

        auto visit = [&](auto self, uint64_t id) -> ebmgen::expected<void> {
            if (visited.contains(id)) return {};

            auto it = struct_graph.find(id);
            if (it == struct_graph.end()) {
                return ebmgen::unexpect_error("Struct with id {} not found in struct graph", id);
            }
            // 依存先に先に訪れる
            for (uint64_t dep_id : it->second.deps) {
                self(self, dep_id);
            }
            // 全ての依存先を処理し終えたら、自分を追加
            result.push_back(it->second.ref);
            visited.insert(id);
            return {};
        };

        for (uint64_t id : order_of_appearance) {
            MAYBE_VOID(ok, visit(visit, id));
        }

        return result;
    }

    // The variables `decls` (constants of the file), each after those its initial value refers
    // to, else in the order given (a language that declares a constant before use needs it:
    // `TAIL ::= DOUBLE` after `DOUBLE ::= BASE * 2`).
    ebmgen::expected<std::vector<ebm::StatementRef>> sorted_constants(auto&& ctx, const std::vector<ebm::StatementRef>& decls) {
        ebmgen::MappingTable& module_ = get_visitor(ctx).module_;
        std::unordered_map<std::uint64_t, ebm::StatementRef> wanted;
        for (auto& d : decls) {
            wanted.emplace(get_id(d), d);
        }
        using ebmgen::is_container;
        auto refers = [&](auto self, ebm::ExpressionRef ref, std::vector<std::uint64_t>& deps, size_t depth) -> ebmgen::expected<void> {
            if (is_nil(ref) || depth > 256) {
                return {};
            }
            MAYBE(expr, module_.get_expression(ref));
            if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
                if (auto id = expr.body.id(); id && wanted.contains(get_id(*id))) {
                    deps.push_back(get_id(*id));
                }
            }
            std::vector<ebm::ExpressionRef> children;
            expr.body.visit([&](auto&& visitor, const char* name, auto&& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    children.push_back(value);
                }
                else if constexpr (std::is_same_v<T, ebm::LoweredExpressionRef> || std::is_same_v<T, ebm::LoweredStatementRef>) {
                    // ignore
                }
                else
                    VISITOR_RECURSE_CONTAINER(visitor, name, value)
                else VISITOR_RECURSE(visitor, name, value)
            });
            for (auto& child : children) {
                MAYBE_VOID(ok, self(self, child, deps, depth + 1));
            }
            return {};
        };
        std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> deps_of;
        for (auto& d : decls) {
            std::vector<std::uint64_t> deps;
            MAYBE(stmt, module_.get_statement(d));
            if (auto var = stmt.body.var_decl()) {
                MAYBE_VOID(ok, refers(refers, var->initial_value, deps, 0));
            }
            deps_of[get_id(d)] = std::move(deps);
        }
        std::vector<ebm::StatementRef> result;
        std::unordered_set<std::uint64_t> visited;
        auto place = [&](auto self, ebm::StatementRef d) -> void {
            if (!visited.insert(get_id(d)).second) {
                return;
            }
            for (auto dep : deps_of[get_id(d)]) {
                self(self, wanted.at(dep));
            }
            result.push_back(d);
        };
        for (auto& d : decls) {
            place(place, d);
        }
        return result;
    }
}  // namespace ebmcodegen::util