/*license*/
#include "unused_check.hpp"

#include "../node/access.h"
#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"

#include <set>

namespace brgen::nast::bind {

    void UnusedCheck::check(Node<Expr> e) {
        if (e.as_any<ConditionalExpr>() || is_empty_statement(a, e)) {
            return;
        }
        auto type = e.ref(a)->type;
        bool is_bool = type && strip_wrappers(a, type).as_any<BoolType>();
        if (e.as_any<Call>() && !is_bool) {
            return;
        }
        auto warn = [&](auto&&... msg) {
            (void)err.warning(a.header_at(e.id())->loc, msg...);
            warnings++;
        };
        if (!is_bool || e.as_any<Literal>()) {
            warn("unused expression");
            return;
        }
        auto inner = strip_paren(a, e);
        if (auto b = inner.as_any<Binary>(); b && is_boolean_op(b.ref(a)->op)) {
            warn("unused expression; remove the parentheses to check it");
            return;
        }
        warn("unused expression; write \"", unparse_node(a, inner), " == true\" to check it");
    }

    void UnusedCheck::run(const std::vector<Node<Module>>& modules) {
        std::set<std::uint32_t> seen;
        std::set<std::uint32_t> as_statement;  // 値を使わない所に書いた if / match
        std::set<std::uint32_t> value_body;    // 最後の文が値になる本体
        auto statements = [&](const std::vector<Node<Statement>>& list, bool last_is_value) {
            for (std::size_t i = 0; i < list.size(); i++) {
                auto e = list[i].as_any<Expr>();
                if (!e || (last_is_value && i + 1 == list.size())) {
                    continue;
                }
                if (e.as_any<ConditionalExpr>()) {
                    as_statement.insert(e.id());
                }
                check(e);
            }
        };
        for (auto mod : modules) {
            // 親を先に見るので、本体に着く時には値になるかどうかが決まっている。
            visit_all(a, mod, [&](NodeAny n) {
                if (!seen.insert(n.id()).second || n.as_any<Test>()) {
                    return false;
                }
                if (auto m = n.as_any<Module>()) {
                    statements(m.ref(a)->statements, false);
                }
                else if (auto b = n.as_any<Body>()) {
                    statements(b.ref(a)->statements, value_body.contains(b.id()));
                }
                else if (auto c = n.as_any<ConditionalExpr>(); c && !as_statement.contains(c.id())) {
                    for (auto& block : c.ref(a)->blocks) {
                        if (auto body = block.ref(a)->body) {
                            value_body.insert(body.id());
                        }
                    }
                }
                return true;
            });
        }
    }

}  // namespace brgen::nast::bind
