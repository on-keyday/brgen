/*license*/
#include "follow.hpp"
#include "../node/util.h"
#include "../node/build.h"
#include "self_ref.hpp"

#include <fnet/util/base64.h>

namespace brgen::nast::lowering {

    namespace {
        // 並びの解析から外す field。peek は読み進めない (元実装の
        // ignore_on_follow_analysis と同じ)。
        bool ignored(Context& c, Node<Field> f) {
            auto& a = c.a;
            if (!is_layout_field(a, f)) {
                return true;
            }
            if (subrange_offset(c, f)) {
                return true;  // 別の所を読み、今の位置は動かない
            }
            auto args = f.ref(a)->arguments.ref(a);
            if (!args) {
                return false;
            }
            for (auto& arg : args->arguments) {
                auto na = arg.as_any<NamedArgument>();
                if (!na) {
                    continue;
                }
                auto name = na.ref(a)->name;
                if (auto m = name.as_any<MemberAccess>(); m && ident_text(a, m.ref(a)->member) == "peek") {
                    return true;
                }
            }
            return false;
        }

        std::optional<std::uint64_t> fixed_bits(Context& c, Node<Type> t) {
            auto* sz = t ? c.tables.table<TypeSize>().get(t) : nullptr;
            if (!sz || sz->kind != SizeKind::fixed) {
                return std::nullopt;
            }
            return sz->bits;
        }

        FieldFollow::Kind kind_of(Context& c, Node<Statement> s) {
            auto f = s.as_any<Field>();
            if (!f) {
                return FieldFollow::Kind::normal;  // 分岐
            }
            auto t = strip_wrappers(c.a, f.ref(c.a)->type);
            if (t.as_any<StrLiteralType>()) {
                return FieldFollow::Kind::constant;
            }
            return fixed_bits(c, f.ref(c.a)->type) ? FieldFollow::Kind::fixed : FieldFollow::Kind::normal;
        }
    }  // namespace

    FieldFollow field_follow(Context& c, Node<Body> body, std::size_t index) {
        auto& a = c.a;
        FieldFollow out;
        auto& stmts = body.ref(a)->statements;
        bool first = true;
        std::uint64_t tail = 0;
        for (auto i = index + 1; i < stmts.size(); i++) {
            auto s = stmts[i];
            if (auto f = s.as_any<Field>(); f && ignored(c, f)) {
                continue;
            }
            if (!s.as_any<Field>() && !s.as_any<ConditionalExpr>()) {
                continue;  // 定義 / assert / 宣言は読まない
            }
            auto k = kind_of(c, s);
            if (first) {
                out.kind = k;
                out.next = s.as_any<Field>();
                first = false;
            }
            if (k != FieldFollow::Kind::fixed) {
                out.eventual = k;
                return out;
            }
            tail += *fixed_bits(c, s.as_any<Field>().ref(a)->type);
        }
        out.eventual = FieldFollow::Kind::end;
        out.tail_bits = tail;
        return out;
    }

    namespace {
        // 長さの無い配列の field なら、その型。
        Node<ArrayType> unbounded(Arena& a, Node<Field> f) {
            auto arr = strip_wrappers(a, f.ref(a)->type).as_any<ArrayType>();
            return arr && (!arr.ref(a)->length || arr.ref(a)->length.as_any<Range>()) ? arr : Node<ArrayType>{};
        }

        // type の値 value を書いた最後の shape.bytes バイトを、T の値として読む式。作れなければ null。
        Node<Expr> last_element(Context& c, const Builder& b, const TrailingRepeat& r, Node<Type> type, Node<Expr> value) {
            auto& a = c.a;
            type = strip_wrappers(a, type);
            if (auto arr = type.as_any<ArrayType>()) {
                auto n = arr.ref(a)->length ? const_uint(a, c.tables, arr.ref(a)->length) : std::nullopt;
                if (!n || *n == 0) {
                    return nullref;
                }
                auto elem = arr.ref(a)->element_type;
                return last_element(c, b, r, elem, b.index(value, b.lit(*n - 1), elem));
            }
            auto shape = scalar_shape(c, r.previous, type);
            if (!shape || shape->kind == ScalarShape::Kind::float_) {
                return nullref;
            }
            if (shape->bytes == r.shape.bytes) {
                if (shape->bytes > 1 && shape->order != r.shape.order) {
                    return nullref;
                }
                return b.cast(r.element, value);
            }
            if (r.shape.bytes != 1 || shape->order == Endian::unspec) {
                return nullref;
            }
            // 長い整数の、最後に書く 1 バイト
            auto raw = b.int_type(shape->bytes * 8);
            auto v = b.cast(raw, value);
            if (shape->order == Endian::little) {
                v = b.bin(BinaryOp::right_logical_shift, v, b.lit(shape->bytes * 8 - 8), raw);
            }
            return b.cast(r.element, b.cast(b.int_type(8), b.bin(BinaryOp::bit_and, v, b.lit(0xff), raw)));
        }
    }  // namespace

    std::optional<TrailingRepeat> trailing_repeat(Context& c, Node<Body> body, std::size_t index, const char** why) {
        auto& a = c.a;
        auto& stmts = body.ref(a)->statements;
        auto content = stmts[index].as_any<Field>();
        if (!content || !unbounded(a, content) || field_args(a, content).named) {
            return std::nullopt;
        }
        auto refuse = [&](const char* reason) {
            *why = reason;
            return std::nullopt;
        };
        TrailingRepeat out{.previous = content};
        std::uint64_t bits = 0;
        for (auto i = index + 1; i < stmts.size(); i++) {
            if (stmts[i].as_any<ConditionalExpr>()) {
                return std::nullopt;
            }
            auto f = stmts[i].as_any<Field>();
            if (!f || !is_layout_field(a, f)) {
                continue;
            }
            auto args = field_args(a, f);
            auto arr = unbounded(a, f);
            if (!arr) {
                auto n = fixed_bits(c, f.ref(a)->type);
                if (!n || args.named || (f == field_follow(c, body, index).next && literal_bytes(c, f.ref(a)->type))) {
                    return std::nullopt;  // 文字列がすぐ後ろなら、それが content の終端
                }
                bits += *n;
                out.previous = f;
                continue;
            }
            if (!args.expected || args.named || field_follow(c, body, i).kind != FieldFollow::Kind::end) {
                return std::nullopt;
            }
            if (field_args(a, content).positional) {
                return refuse("two arrays without length that both have a value cannot be told apart");
            }
            if (bits % 8 != 0) {
                return refuse("the fields between two arrays without length are not a whole number of bytes");
            }
            out.run = f;
            out.element = arr.ref(a)->element_type;
            out.expected = args.expected;
            out.fixed_bytes = bits / 8;
            auto shape = scalar_shape(c, f, out.element);
            if (!shape || shape->kind == ScalarShape::Kind::float_ || is_whole_array_value(c, strip_wrappers(a, args.expected.ref(a)->type)) ||
                (shape->bytes != 1 && shape->bytes != 2 && shape->bytes != 4 && shape->bytes != 8)) {
                return refuse("the elements of an array without length after another one have to be integers or enums of 8, 16, 32 or 64 bits");
            }
            if (shape->bytes > 1 && shape->order == Endian::unspec) {
                return refuse("the byte order has to be known at the generation to find a run of values at the end of the input");
            }
            out.shape = *shape;
            return out;
        }
        return std::nullopt;
    }

    std::optional<TrailingRepeat> trailing_repeat_of_run(Context& c, Node<Body> body, std::size_t index, const char** why) {
        for (std::size_t i = 0; i < index; i++) {
            if (auto r = trailing_repeat(c, body, i, why); r && NodeAny(r->run) == NodeAny(body.ref(c.a)->statements[index])) {
                return r;
            }
        }
        return std::nullopt;
    }

    Node<Expr> trailing_border(Context& c, const TrailingRepeat& r, const char** why) {
        auto& a = c.a;
        Builder b{a, r.run.ref(a).loc()};
        auto refuse = [&] {
            *why = r.shape.bytes == 1
                       ? "it cannot be checked on encode that the field in front does not end with the value of the elements, which has to end with an integer or an enum of whole bytes"
                       : "it cannot be checked on encode that the field in front does not end with the value of the elements, which has to end with an integer or an enum of the same width and byte order";
            return nullref;
        };
        auto type = r.previous.ref(a)->type;
        auto differs = [&](Node<Expr> last) {
            return b.not_(b.paren(b.bin(BinaryOp::equal, last, r.expected, b.bool_type())), b.bool_type());
        };
        if (auto bytes = literal_bytes(c, type)) {
            if (bytes->empty() || r.shape.bytes != 1) {
                return refuse();
            }
            return differs(b.cast(r.element, b.cast(b.int_type(8), b.lit(static_cast<unsigned char>(bytes->back())))));
        }
        if (name_of(a, r.previous).empty()) {
            return refuse();
        }
        auto value = field_ref(c, r.previous);
        auto arr = unbounded(a, r.previous);
        if (!arr) {
            auto last = last_element(c, b, r, type, value);
            return last ? differs(last) : Node<Expr>(refuse());
        }
        // 間に何も無い: content の最後の要素。空なら調べる物が無い
        auto member = a.make<Ident>(b.loc);
        member->identifier = "length";
        auto length = a.make<MemberAccess>(b.loc);
        length->base = value;
        length->member = member;
        length->type = b.int_type(64);
        auto elem = arr.ref(a)->element_type;
        auto last = last_element(c, b, r, elem, b.index(value, b.bin(BinaryOp::sub, length, b.lit(1), b.int_type(64)), elem));
        if (!last) {
            return refuse();
        }
        return b.bin(BinaryOp::logical_or, b.bin(BinaryOp::equal, length, b.lit(0), b.bool_type()), differs(last), b.bool_type());
    }

    std::optional<std::string> literal_bytes(Context& c, Node<Type> t) {
        auto s = strip_wrappers(c.a, t).as_any<StrLiteralType>();
        if (!s || !s.ref(c.a)->base) {
            return std::nullopt;
        }
        std::string decoded;
        if (!futils::base64::decode(s.ref(c.a)->base.ref(c.a)->binary_value, decoded)) {
            return std::nullopt;
        }
        return decoded;
    }

}  // namespace brgen::nast::lowering
