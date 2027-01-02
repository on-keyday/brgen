/*license*/
#include "peek.hpp"

#include "../node/build.h"
#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"
#include "bit_group.hpp"
#include "field_io.hpp"
#include "self_ref.hpp"

#include <format>
#include <optional>
#include <set>

namespace brgen::nast::lowering {

    namespace {
        Node<Expr> peek_value(Context& c, Node<Field> f) {
            auto& a = c.a;
            auto args = f.ref(a)->arguments;
            if (!args) {
                return nullref;
            }
            for (auto& arg : args.ref(a)->arguments) {
                auto na = arg.as_any<NamedArgument>();
                auto m = na ? strip_paren(a, na.ref(a)->name).as_any<MemberAccess>() : Node<MemberAccess>{};
                auto base = m ? strip_paren(a, m.ref(a)->base).as_any<SpecialLiteral>() : Node<SpecialLiteral>{};
                if (base && base.ref(a)->kind == SpecialLiteralKind::input_ && ident_text(a, m.ref(a)->member) == "peek") {
                    return na.ref(a)->value;
                }
            }
            return nullref;
        }

        auto refuse(NodeAny where, std::string why) {
            return std::unexpected(PeekError{where, "input.peek of this field is not supported here: " + why});
        }

        std::string text_of(Context& c, Node<Field> f) {
            auto name = name_of(c.a, f);
            return name.empty() ? std::string("(no name)") : std::string(name);
        }

        // 後でもう一度、同じ結果で、それ自身の検査なしに評価できる条件か。
        bool can_repeat(Context& c, Node<Expr> e) {
            auto& a = c.a;
            e = e ? strip_paren(a, e) : e;
            if (!e) {
                return false;
            }
            if (e.as_any<IntLiteral>() || e.as_any<BoolLiteral>() || e.as_any<Self>()) {
                return true;
            }
            if (auto u = e.as_any<Unary>()) {
                return can_repeat(c, u.ref(a)->target);
            }
            if (auto b = e.as_any<Binary>()) {
                switch (b.ref(a)->op) {
                    case BinaryOp::equal:
                    case BinaryOp::not_equal:
                    case BinaryOp::less:
                    case BinaryOp::less_or_eq:
                    case BinaryOp::grater:
                    case BinaryOp::grater_or_eq:
                    case BinaryOp::logical_and:
                    case BinaryOp::logical_or:
                    case BinaryOp::bit_and:
                    case BinaryOp::bit_or:
                    case BinaryOp::bit_xor:
                        return can_repeat(c, b.ref(a)->left) && can_repeat(c, b.ref(a)->right);
                    default:
                        return false;
                }
            }
            auto member = e.as_any<MemberAccess>();
            auto name = member ? member.ref(a)->member : referenced_name(a, e);
            auto* res = name ? c.tables.table<Resolution>().get(name) : nullptr;
            if (!res || !res->target) {
                return false;
            }
            if (res->target.as_any<EnumMember>()) {
                return true;
            }
            if (auto f = res->target.as_any<Field>()) {
                if (strip_wrappers(a, f.ref(a)->type).as_any<UnionType>()) {
                    return false;
                }
                return !member || can_repeat(c, member.ref(a)->base);
            }
            return bool(const_int(a, c.tables, e));
        }

        bool is_plain_check(Context& c, Node<Statement> s) {
            auto check = s.as_any<Assert>();
            return check && is_side_effect_free(c.a, check.ref(c.a)->expr);
        }

        struct Way {
            Node<Expr> cond;
            bool holds = true;
        };
        using Path = std::vector<Way>;  // 全部が成り立つ

        struct Walk {
            Context& c;
            Node<Field> peek;
            ScalarShape shape;
            std::vector<PeekCheck>& checks;
            std::vector<Path> written = {};

            std::expected<void, PeekError> find_next(Node<Field> f, std::vector<Node<Field>>& path, std::set<std::uint32_t>& entered) {
                auto& a = c.a;
                if (f.ref(a)->arguments && field_args(a, f).named != state_assignments(c, f).size()) {
                    return refuse(peek, std::format("the next field {} has an argument that changes how it is read", text_of(c, f)));
                }
                path.push_back(f);
                auto type = strip_wrappers(a, f.ref(a)->type);
                if (auto s = scalar_shape(c, f, type); s && s->kind != ScalarShape::Kind::float_) {
                    if (s->bytes != shape.bytes || s->is_signed != shape.is_signed) {
                        return refuse(peek, std::format("the next field {} is not an integer of the same width and sign", text_of(c, f)));
                    }
                    if (s->bytes > 1 && (s->order != shape.order || s->native_order != shape.native_order || s->dynamic_order != shape.dynamic_order)) {
                        return refuse(peek, std::format("the next field {} has another byte order", text_of(c, f)));
                    }
                    if (name_of(a, f).empty()) {
                        return refuse(peek, "the next field has no name, so there is no value to compare with");
                    }
                    return {};
                }
                auto st = type.as_any<StructType>();
                auto fmt = st ? st.ref(a)->base.as_any<Format>() : Node<Format>{};
                if (!fmt || name_of(a, f).empty()) {
                    return refuse(peek, std::format("the next field {} is not an integer", text_of(c, f)));
                }
                if (!entered.insert(fmt.id()).second) {
                    return refuse(peek, std::format("the next field {} contains itself", text_of(c, f)));
                }
                auto* state = c.tables.table<FormatState>().get(fmt);
                if ((state && (state->decode_custom || state->encode_custom)) || word_format(c, fmt)) {
                    return refuse(peek, std::format("format {} of the next field does not write its fields one by one", name_of(a, fmt)));
                }
                for (auto& s : fmt.ref(a)->body.ref(a)->statements) {
                    if (auto inner = s.as_any<Field>()) {
                        if (!is_layout_field(a, inner)) {
                            continue;
                        }
                        return find_next(inner, path, entered);
                    }
                    auto role = codec_role(s.type());
                    if (role == CodecRole::declaration || role == CodecRole::directive || is_plain_check(c, s)) {
                        continue;  // 順の指定は field ごとの順に入っている
                    }
                    break;
                }
                return refuse(peek, std::format("format {} of the next field does not start with a field", name_of(a, fmt)));
            }

            Node<Expr> as_int(const Builder& b, Node<Expr> e) {
                auto type = strip_wrappers(c.a, e.ref(c.a)->type);
                return type.as_any<EnumType>() ? b.cast(b.int_type(64, shape.is_signed), e) : e;
            }

            std::expected<void, PeekError> add(Node<Field> f) {
                auto& a = c.a;
                std::vector<Node<Field>> path;
                std::set<std::uint32_t> entered;
                if (auto r = find_next(f, path, entered); !r) {
                    return r;
                }
                Builder b{a, peek.ref(a).loc()};
                Node<Expr> value = field_ref(c, path[0]);
                for (std::size_t i = 1; i < path.size(); i++) {
                    auto id = a.make<Ident>(b.loc);
                    id->identifier = std::string(name_of(a, path[i]));
                    c.tables.table<Resolution>().set(id, Resolution{.target = path[i]});
                    auto m = a.make<MemberAccess>(b.loc);
                    m->base = value;
                    m->member = id;
                    m->type = path[i].ref(a)->type;
                    value = m;
                }
                auto here = field_ref(c, peek);
                if (!here) {
                    return refuse(peek, "it has no name, so there is no value to compare with");
                }
                if (strip_wrappers(a, here.ref(a)->type).id() != strip_wrappers(a, value.ref(a)->type).id()) {
                    here = as_int(b, here);
                    value = as_int(b, value);
                }
                Node<Expr> before;
                for (auto& way : written) {
                    Node<Expr> taken;
                    for (auto& [cond, holds] : way) {
                        if (!can_repeat(c, cond)) {
                            return refuse(peek, std::format("whether {} is the next field depends on `{}`, which is not only fields and constants",
                                                            text_of(c, f), unparse_node(a, cond)));
                        }
                        taken = b.join(BinaryOp::logical_and, taken, holds ? cond : b.not_(cond, b.bool_type()), b.bool_type());
                    }
                    before = b.join(BinaryOp::logical_or, before, taken, b.bool_type());
                }
                checks.push_back(PeekCheck{
                    .peek = peek,
                    .next = f,
                    .holds = b.join(BinaryOp::logical_or, before, b.bin(BinaryOp::equal, here, value, b.bool_type()), b.bool_type()),
                });
                return {};
            }

            // 何も書かずに抜ける道があるか。path はここまでの条件。
            std::expected<bool, PeekError> walk(Node<Body> body, std::size_t from, const Path& path) {
                auto& a = c.a;
                if (!body) {
                    return true;
                }
                auto stmts = body.ref(a)->statements;
                for (std::size_t i = from; i < stmts.size(); i++) {
                    auto s = stmts[i];
                    auto f = s.as_any<Field>();
                    if (f && is_layout_field(a, f)) {
                        if (auto r = add(f); !r) {
                            return std::unexpected(r.error());
                        }
                        return false;
                    }
                    if (f || codec_role(s.type()) == CodecRole::declaration || is_empty_statement(a, s) || is_plain_check(c, s)) {
                        continue;
                    }
                    if (s.as_any<ExplicitError>()) {
                        return false;
                    }
                    if (auto br = s.as_any<ConditionalExpr>()) {
                        auto open = br.as_any<Match>() ? walk_match(br.as_any<Match>()) : walk_if(br, path);
                        if (!open || !*open) {
                            return open;
                        }
                        continue;
                    }
                    return refuse(peek, "only checks, `if` and `match` can be between it and the next field");
                }
                return true;
            }

            std::expected<bool, PeekError> walk_if(Node<ConditionalExpr> br, const Path& path) {
                auto& a = c.a;
                Path before = path;  // 前の条件はどれも成り立たない
                bool any_open = false;
                auto blocks = br.ref(a)->blocks;
                for (auto& blk : blocks) {
                    auto cs = blk.as_any<ConditionalStatement>();
                    auto cond = cs ? cs.ref(a)->condition : Node<Expr>{};
                    Path here = before;
                    if (cond) {
                        here.push_back({cond, true});
                    }
                    const auto known = checks.size();
                    auto open = walk(blk.ref(a)->body, 0, here);
                    if (!open) {
                        return open;
                    }
                    if (!*open && checks.size() != known) {  // error(...) で終わる腕は数えない
                        written.push_back(here);
                    }
                    any_open = any_open || *open;
                    if (!cond) {
                        return any_open;
                    }
                    before.push_back({cond, false});
                }
                return true;  // else が無い
            }

            std::expected<bool, PeekError> walk_match(Node<Match> m) {
                auto& a = c.a;
                const auto known = written;
                const auto known_checks = checks.size();
                bool any_open = false;
                bool has_default = false;
                auto blocks = m.ref(a)->blocks;
                for (auto& blk : blocks) {
                    auto cs = blk.as_any<ConditionalStatement>();
                    has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                    written = known;
                    auto open = walk(blk.ref(a)->body, 0, {});
                    if (!open) {
                        return open;
                    }
                    if (*open && written.size() != known.size()) {
                        return refuse(peek, "a branch of the `match` after it writes a field only sometimes");
                    }
                    any_open = any_open || *open;
                }
                written = known;
                if (!any_open && has_default) {
                    return false;
                }
                if (checks.size() == known_checks) {
                    return true;
                }
                return refuse(peek, has_default ? "only some branches of the `match` after it write a field"
                                                : "the `match` after it has no branch `..`, so nothing may be written; add one, for example `.. => error(\"...\")`");
            }
        };
    }  // namespace

    bool has_peek_argument(Context& c, Node<Field> f) {
        return bool(peek_value(c, f));
    }

    std::expected<bool, PeekError> is_peek(Context& c, Node<Field> f) {
        auto value = peek_value(c, f);
        if (!value) {
            return false;
        }
        if (auto lit = strip_paren(c.a, value).as_any<BoolLiteral>()) {
            return lit.ref(c.a)->value;
        }
        if (auto n = const_uint(c.a, c.tables, value)) {
            return *n != 0;
        }
        return refuse(f, "the value of input.peek is not a constant");
    }

    std::expected<std::vector<PeekCheck>, PeekError> peek_checks(Context& c, Node<Body> body) {
        auto& a = c.a;
        std::vector<PeekCheck> out;
        auto stmts = body.ref(a)->statements;
        for (std::size_t i = 0; i < stmts.size(); i++) {
            auto f = stmts[i].as_any<Field>();
            if (!f || !is_layout_field(a, f)) {
                continue;
            }
            auto peek = is_peek(c, f);
            if (!peek) {
                return std::unexpected(peek.error());
            }
            if (!*peek) {
                continue;
            }
            auto shape = scalar_shape(c, f, f.ref(a)->type);
            if (!shape || shape->kind == ScalarShape::Kind::float_) {
                return refuse(f, "its type is not an integer of whole bytes");
            }
            if (field_args(a, f).named != 1) {
                return refuse(f, "it has another argument that changes how it is read");
            }
            Walk walk{.c = c, .peek = f, .shape = *shape, .checks = out};
            auto open = walk.walk(body, i + 1, {});
            if (!open) {
                return std::unexpected(open.error());
            }
            if (*open) {
                return refuse(f, "nothing may follow it in the same statements, and encode could not tell what the next value is");
            }
        }
        return out;
    }

}  // namespace brgen::nast::lowering
