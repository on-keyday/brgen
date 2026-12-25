/*license*/
#include "test_check.hpp"

#include "../node/access.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <map>

namespace brgen::nast::bind {

    namespace {

        bool is_fallible(Arena& a, Node<Expr> e) {
            return e && e.ref(a)->type.as_any<FallibleType>();
        }

        bool is_bytes(Arena& a, Node<Type> t) {
            if (!t) {
                return false;
            }
            t = strip_wrappers(a, t);
            if (t.as_any<StrLiteralType>()) {
                return true;
            }
            auto arr = t.as_any<ArrayType>();
            auto elem = arr ? strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>() : Node<IntType>{};
            return elem && elem.ref(a)->bit_size == 8 && !elem.ref(a)->is_signed;
        }

    }  // namespace

    void TestCheck::check_body(Node<Test> test) {
        for (auto& s : test.ref(a)->body.ref(a)->statements) {
            if (auto def = s.as_any<VariableDefinition>()) {
                if (!def.ref(a)->value || !def.ref(a)->value.ref(a)->type) {
                    report(s, "cannot determine the type of `", name_of(a, s), "` in a test");
                }
                continue;
            }
            Node<Expr> check;
            if (auto as = s.as_any<Assert>()) {
                check = as.ref(a)->expr;
            }
            else if (!s.as_any<ConditionalExpr>()) {
                check = s.as_any<Expr>();
            }
            if (!check) {
                report(s, "only variable definitions and checks (boolean expressions) can be written in a test, not ", to_string(s.type()));
                continue;
            }
            auto type = check.ref(a)->type;
            if (!type) {
                report(check, "cannot determine the type of this check in a test; is every name in it defined?");
            }
            else if (!strip_wrappers(a, type).as_any<BoolType>()) {
                report(check, "a check in a test must be a boolean expression");
            }
        }
        visit_all(a, test.ref(a)->body, [&](NodeAny n) {
            if (auto sp = n.as_any<SpecialLiteral>(); sp && sp.ref(a)->kind != SpecialLiteralKind::config_) {
                report(n, "input / output cannot be used in a test; give the bytes to K.decode(...)");
            }
            else if (auto ref = n.as_any<Reference>()) {
                auto* r = tables.table<Resolution>().get(ref.ref(a)->name);
                if (!r) {
                    report(n, "`", ref.ref(a)->name.ref(a)->identifier, "` is not defined");
                }
                else if (r->target.as_any<StateVariable>()) {
                    report(n, "a state variable cannot be used in a test");
                }
            }
            else if (auto call = n.as_any<Call>(); call && !call.ref(a)->type) {
                if (auto m = call.ref(a)->callee.as_any<MemberAccess>(); m && m.ref(a)->member.ref(a)->identifier == "decode") {
                    report(n, "decode needs the name of a format without type parameters, like K.decode(\"\\x01\")");
                }
            }
            return true;
        });
    }

    void TestCheck::check_decode(Node<Call> call) {
        auto base = strip_wrappers(a, call.ref(a)->type).as_any<StructType>();
        auto fmt = base ? base.ref(a)->base.as_any<Format>() : Node<Format>{};
        auto name = name_of(a, fmt);
        auto args = call.ref(a)->arguments.ref(a);
        if (!args || args->arguments.size() != 1 || args->arguments[0].as_any<NamedArgument>()) {
            report(call, name, ".decode takes exactly one argument, the bytes to decode");
        }
        else if (auto v = args->arguments[0].ref(a)->value; !is_bytes(a, v.ref(a)->type)) {
            report(v, "the argument of ", name, ".decode must be bytes: a string literal or an array of u8");
        }
        if (auto* req = tables.table<Requirements>().get(fmt)) {
            for (auto* list : {&req->decode_state_read, &req->decode_state_write}) {
                if (!list->empty()) {
                    report(call, name, ".decode needs the state variable `", name_of(a, list->front()),
                           "`, and a test cannot give one yet");
                    break;
                }
            }
        }
    }

    void TestCheck::collect_places(Node<Module> mod, std::set<std::uint32_t>& allowed) {
        // 括弧は綴りの都合なので、括弧も中身も同じ場所にあるとみなす。
        auto allow = [&](Node<Expr> e) {
            while (e) {
                allowed.insert(e.id());
                auto p = e.as_any<Paren>();
                e = p ? p.ref(a)->expr : Node<Expr>{};
            }
        };
        visit_all(a, mod, [&](NodeAny n) {
            if (auto def = n.as_any<VariableDefinition>()) {
                if (def.ref(a)->op == BinaryOp::define_assign) {
                    allow(def.ref(a)->value);
                }
            }
            else if (auto m = n.as_any<MemberAccess>()) {
                allow(m.ref(a)->base);
            }
            else if (auto ie = n.as_any<IsError>()) {
                allow(ie.ref(a)->target);
            }
            else if (auto b = n.as_any<Binary>(); b && (b.ref(a)->op == BinaryOp::equal || b.ref(a)->op == BinaryOp::not_equal)) {
                allow(b.ref(a)->left);
                allow(b.ref(a)->right);
            }
            return true;
        });
    }

    void TestCheck::run(const std::vector<Node<Module>>& modules) {
        for (auto mod : modules) {
            std::map<std::string, Node<Test>> names;
            std::set<std::uint32_t> in_test;
            for (auto& s : mod.ref(a)->statements) {
                auto test = s.as_any<Test>();
                if (!test) {
                    continue;
                }
                auto name = test.ref(a)->name;
                if (!names.emplace(name.ref(a)->binary_value, test).second) {
                    report(name, "test ", name.ref(a)->value, " is defined more than once");
                }
                visit_all(a, test.ref(a)->body, [&](NodeAny n) {
                    in_test.insert(n.id());
                    return true;
                });
                check_body(test);
            }
            std::set<std::uint32_t> allowed;
            collect_places(mod, allowed);
            std::set<std::uint32_t> seen;
            visit_all(a, mod, [&](NodeAny n) {
                auto e = n.as_any<Expr>();
                if (!e || !seen.insert(n.id()).second) {
                    return true;
                }
                if (auto ie = e.as_any<IsError>(); ie && !is_fallible(a, ie.ref(a)->target)) {
                    report(n, "the argument of is_error() must be a value that may fail, the result of K.decode(...)");
                }
                if (!is_fallible(a, e)) {
                    return true;
                }
                bool inside = in_test.contains(n.id());
                if (auto call = e.as_any<Call>()) {
                    if (!inside) {
                        report(n, "K.decode(...) can be used only in a test");
                        return true;
                    }
                    check_decode(call);
                }
                if (inside && !allowed.contains(n.id())) {
                    report(n, "a value that may fail can be kept only in a variable defined with `:=`, and used only by is_error, `.field`, `==` or `!=`");
                }
                return true;
            });
        }
    }

}  // namespace brgen::nast::bind
