/*license*/
#include "from_bytes.hpp"

#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"
#include "bit_group.hpp"
#include "field_io.hpp"
#include "follow.hpp"
#include "offset_range.hpp"

#include <format>
#include <map>

namespace brgen::nast::lowering {

    Node<Field> own_field(Context& c, Node<Expr> e) {
        e = e ? strip_paren(c.a, e) : e;
        auto name = e ? referenced_name(c.a, e) : Node<Ident>{};
        auto* res = name ? c.tables.table<Resolution>().get(name) : nullptr;
        return res && res->target ? res->target.as_any<Field>() : Node<Field>{};
    }

    namespace {
        Node<Format> read_format(Arena& a, Node<Field> f) {
            auto t = strip_arrays(a, strip_wrappers(a, f.ref(a)->type));
            t = t ? strip_wrappers(a, t) : t;
            auto st = t ? t.as_any<StructType>() : Node<StructType>{};
            return st ? st.ref(a)->base.as_any<Format>() : Node<Format>{};
        }

        // n の中 (format と fn の定義は除く) の node を見る。fn が真を返したら止めて真。
        bool any_node(Arena& a, NodeAny n, auto&& fn) {
            bool found = false;
            if (n) {
                visit_all(a, n, [&](NodeAny x) {
                    if (found || (x.id() != n.id() && (x.as_any<Format>() || x.as_any<Function>()))) {
                        return false;
                    }
                    found = fn(x);
                    return !found;
                });
            }
            return found;
        }

        NodeAny target_of(Context& c, NodeAny n) {
            Node<Ident> name;
            if (auto r = n.as_any<Reference>()) {
                name = r.ref(c.a)->name;
            }
            else if (auto m = n.as_any<MemberAccess>()) {
                name = m.ref(c.a)->member;
            }
            auto* res = name ? c.tables.table<Resolution>().get(name) : nullptr;
            return res ? NodeAny(res->target) : NodeAny{};
        }

        // x を前に出して書くと意味が変わる物。無ければ空。
        std::string moved_refusal(Context& c, Node<Format> fmt, Node<Body> body, const FromBytes& p) {
            auto& a = c.a;
            auto& stmts = body.ref(a)->statements;
            bool state = any_node(a, p.field, [&](NodeAny n) { return bool(target_of(c, n).as_any<StateVariable>()); });
            bool offset = false;
            bool recursive = false;
            if (auto inner = read_format(a, p.field)) {
                if (auto* req = c.tables.table<Requirements>().get(inner)) {
                    state = state || !req->decode_state_read.empty() || !req->decode_state_write.empty() ||
                            !req->encode_state_read.empty() || !req->encode_state_write.empty();
                }
                offset = reads_at_offset(c, inner);
                // data より前に 1 byte も読まないと、読む物が減らず、終わらない
                recursive = decode_reaches(c, inner, fmt) &&
                            (p.fixed || element_progress(c, fmt.ref(a)->struct_type) != Progress::some);
            }
            // x の型や引数に直に書いた input.offset (`x :[input.offset]u8(input = data)`) は、
            // 外と中のどちらの位置かが決まっていない
            bool direct = any_node(a, p.field, [&](NodeAny n) {
                auto m = n.as_any<MemberAccess>();
                auto base = m ? strip_paren(a, m.ref(a)->base).as_any<SpecialLiteral>() : Node<SpecialLiteral>{};
                return base && base.ref(a)->kind == SpecialLiteralKind::input_ && (ident_text(a, m.ref(a)->member) == "offset" || ident_text(a, m.ref(a)->member) == "bit_offset");
            });
            if (direct) {
                return "the field itself uses input.offset, and it is not decided which input it counts in";
            }
            if (state) {
                return "the field uses a state variable";
            }
            if (offset) {
                return "the field reads a part of the input at an offset (input.subrange(n, offset))";
            }
            if (recursive) {
                return std::format("format {} reads itself again from the same bytes, which can go on without end", name_of(a, fmt));
            }
            for (auto i = p.at; i < p.index; i++) {
                auto s = stmts[i];
                if (any_node(a, s, [](NodeAny n) { return bool(n.as_any<Return>()); })) {
                    return std::format("a return is between {} and the field", name_of(a, p.data));
                }
                auto def = s.as_any<VariableDefinition>();
                if (def && any_node(a, p.field, [&](NodeAny n) { return target_of(c, n) == NodeAny(def); })) {
                    return std::format("the field uses the variable {}, which is defined after the place where an encode makes the bytes", name_of(a, def));
                }
            }
            bool in_fn = false;
            visit_all(a, fmt, [&](NodeAny n) {
                if (auto fn = n.as_any<Function>()) {
                    in_fn = in_fn || any_node(a, fn.ref(a)->body, [&](NodeAny x) {
                                auto t = target_of(c, x);
                                return t && (t == NodeAny(p.data) || (p.length && t == NodeAny(p.length)));
                            });
                }
                return n.id() == fmt.id() || !n.as_any<Format>();
            });
            if (in_fn) {
                return std::format("a fn of the format uses {} or its length, which an encode makes again", name_of(a, p.data));
            }
            return {};
        }
    }  // namespace

    std::expected<std::vector<FromBytes>, FromBytesError> from_bytes(Context& c, Node<Format> fmt, Node<Body> body) {
        auto& a = c.a;
        std::vector<FromBytes> out;
        std::map<std::uint32_t, Node<Field>> taken;
        auto& stmts = body.ref(a)->statements;
        auto index_of = [&](Node<Field> f) -> std::optional<std::size_t> {
            for (std::size_t i = 0; i < stmts.size(); i++) {
                if (stmts[i].id() == f.id()) {
                    return i;
                }
            }
            return std::nullopt;
        };
        for (std::size_t i = 0; i < stmts.size(); i++) {
            auto f = stmts[i].as_any<Field>();
            auto source = f && is_layout_field(a, f) ? bytes_input(c, f) : Node<Expr>{};
            if (!source) {
                continue;
            }
            auto refuse = [&](NodeAny where, std::string why) {
                return std::unexpected(FromBytesError{where, std::format("input = {}: {}", unparse_node(a, source), why)});
            };
            FromBytes p{.field = f, .data = own_field(c, source), .index = i};
            auto arr = p.data ? strip_wrappers(a, p.data.ref(a)->type).as_any<ArrayType>() : Node<ArrayType>{};
            auto elem = arr ? strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>() : Node<IntType>{};
            if (!elem || elem.ref(a)->bit_size != 8 || elem.ref(a)->is_signed) {
                return refuse(source, "it takes the name of an earlier [n]u8 or [..]u8 field of the same format");
            }
            auto data_at = index_of(p.data);
            if (!data_at || *data_at > i) {
                return refuse(source, std::format("{} is not before the field in the same statements", name_of(a, p.data)));
            }
            if (name_of(a, f).empty()) {
                return refuse(source, "the field has no name, and an encode could not make the bytes");
            }
            if (field_args(a, f).named != 1) {
                return refuse(source, "another named argument of the same field is not supported by nast yet");
            }
            if (bytes_input(c, p.data) || subrange_length(c, p.data) || field_args(a, p.data).positional) {
                return refuse(source, std::format("{} has an input or a value of its own, which is not supported by nast yet", name_of(a, p.data)));
            }
            p.at = *data_at;
            auto len = arr.ref(a)->length;
            if (len && !len.as_any<Range>()) {
                if (auto n = const_uint(a, c.tables, len)) {
                    p.fixed = n;
                }
                else if (auto n = own_field(c, len); n && strip_wrappers(a, n.ref(a)->type).as_any<IntType>()) {
                    auto length_at = index_of(n);
                    if (!length_at) {
                        return refuse(source, std::format("the length of {} is not in the same statements, which is not supported yet", name_of(a, p.data)));
                    }
                    p.length = n;
                    p.at = std::min(p.at, *length_at);
                    // bit の群は先頭の field の所でまとめて書く
                    for (auto& g : bit_groups(c, body)) {
                        if (std::find(g.fields.begin(), g.fields.end(), n) != g.fields.end()) {
                            if (g.close != BitGroup::Close::flat) {
                                return refuse(source, std::format("the length of {} shares a byte with a branch, which is not supported by nast yet", name_of(a, p.data)));
                            }
                            p.at = std::min(p.at, index_of(g.fields.front()).value_or(p.at));
                        }
                    }
                }
                else {
                    p.length_expr = len;
                }
            }
            if (auto [it, first] = taken.emplace(p.data.id(), f); !first) {
                return refuse(source, std::format("{} is already the input of {}, and an encode could not tell which of them makes it", name_of(a, p.data), name_of(a, it->second)));
            }
            for (auto j = p.at; j < i; j++) {
                if (stmts[j].as_any<SpecifyOrder>()) {
                    return refuse(source, std::format("the byte order is changed between {} and the field, which is not supported yet", name_of(a, p.data)));
                }
            }
            if (auto why = moved_refusal(c, fmt, body, p); !why.empty()) {
                return refuse(source, why + ", which is not supported by nast here");
            }
            out.push_back(p);
        }
        return out;
    }

}  // namespace brgen::nast::lowering
