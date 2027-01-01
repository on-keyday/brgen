/*license*/
#include "follow.hpp"
#include "../node/util.h"
#include "../node/build.h"
#include "self_ref.hpp"

#include <fnet/util/base64.h>
#include <set>

namespace brgen::nast::lowering {

    namespace {
        // 並びの解析から外す field。peek は読み進めない (元実装の
        // ignore_on_follow_analysis と同じ)。
        bool ignored(Context& c, Node<Field> f) {
            auto& a = c.a;
            if (!is_layout_field(a, f)) {
                return true;
            }
            if (subrange_offset(c, f) || bytes_input(c, f)) {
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

        // field が読む幅。自前の fn decode を持つ型でも、読む範囲 (subrange) の長さが定数ならその長さ
        // (範囲の中が残るのは error なので、型の幅が分かる時は必ず同じになる)。
        std::optional<std::uint64_t> field_bits(Context& c, Node<Field> f) {
            if (auto bits = fixed_bits(c, f.ref(c.a)->type)) {
                return bits;
            }
            auto len = subrange_length(c, f);
            auto n = len ? const_uint(c.a, c.tables, len) : std::nullopt;
            return n && *n <= ~std::uint64_t(0) / 8 ? std::optional(*n * 8) : std::nullopt;
        }

        std::optional<std::uint64_t> branch_bits(Context& c, Node<ConditionalExpr> br);

        // 読んでも書いても必ず同じ幅になる文の、その幅。決まらなければ空。
        std::optional<std::uint64_t> statement_bits(Context& c, Node<Statement> s) {
            auto& a = c.a;
            if (auto f = s.as_any<Field>()) {
                return ignored(c, f) ? 0 : field_bits(c, f);
            }
            if (auto br = s.as_any<ConditionalExpr>()) {
                return branch_bits(c, br);
            }
            auto role = codec_role(s.type());
            if (role == CodecRole::declaration || role == CodecRole::directive) {
                return 0;
            }
            if (is_empty_statement(a, s)) {
                return 0;  // `.. => ..`
            }
            if ((s.as_any<Assert>() || s.as_any<VariableDefinition>()) && is_side_effect_free(a, s)) {
                return 0;
            }
            return std::nullopt;  // 代入、繰り返し、error、input.get を呼びうる物
        }

        // どの腕を通っても同じ幅なら、その幅。else / `..` が無ければ何も通らない事もあるので 0 だけ。
        std::optional<std::uint64_t> branch_bits(Context& c, Node<ConditionalExpr> br) {
            auto& a = c.a;
            std::optional<std::uint64_t> same;
            bool has_default = false;
            for (auto& blk : br.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                if (cs && cs.ref(a)->condition && !is_side_effect_free(a, cs.ref(a)->condition)) {
                    return std::nullopt;
                }
                std::uint64_t bits = 0;
                if (auto body = blk.ref(a)->body.ref(a)) {
                    for (auto& s : body->statements) {
                        auto n = statement_bits(c, s);
                        if (!n) {
                            return std::nullopt;
                        }
                        bits += *n;
                    }
                }
                if (same && *same != bits) {
                    return std::nullopt;
                }
                same = bits;
            }
            return same && (has_default || *same == 0) ? same : std::nullopt;
        }

        FieldFollow::Kind kind_of(Context& c, Node<Statement> s) {
            auto f = s.as_any<Field>();
            if (!f) {
                return statement_bits(c, s) ? FieldFollow::Kind::fixed : FieldFollow::Kind::normal;  // 分岐
            }
            auto t = strip_wrappers(c.a, f.ref(c.a)->type);
            if (t.as_any<StrLiteralType>()) {
                return FieldFollow::Kind::constant;
            }
            return field_bits(c, f) ? FieldFollow::Kind::fixed : FieldFollow::Kind::normal;
        }
    }  // namespace

    namespace {
        struct LeastBits {
            Context& c;
            std::set<std::uint32_t> open = {};

            std::uint64_t of(Node<Type> t) {
                auto& a = c.a;
                t = t ? strip_wrappers(a, t) : t;
                if (!t) {
                    return 0;
                }
                if (auto arr = t.as_any<ArrayType>()) {
                    auto len = arr.ref(a)->length;
                    auto n = len && !len.as_any<Range>() ? const_uint(a, c.tables, len) : std::nullopt;
                    return n && *n > 0 ? of(arr.ref(a)->element_type) : 0;
                }
                if (auto st = t.as_any<StructType>()) {
                    auto fmt = st.ref(a)->base.as_any<Format>();
                    if (!fmt) {
                        return 0;
                    }
                    auto* state = c.tables.table<FormatState>().get(fmt);
                    if (state && state->decode_kind == FormatKind::custom) {
                        return 0;  // fn decode が何を読むかは追わない
                    }
                    if (!open.insert(fmt.id()).second) {
                        return 0;
                    }
                    auto n = of(fmt.ref(a)->body);
                    open.erase(fmt.id());
                    return n;
                }
                return fixed_bits(c, t).value_or(0);
            }

            // 1 つでも読む物があれば足りるので、和でなく最初の 0 でない物を返す。
            std::uint64_t of(Node<Body> body) {
                auto& a = c.a;
                for (auto& s : body.ref(a)->statements) {
                    std::uint64_t n = 0;
                    if (auto f = s.as_any<Field>()) {
                        if (!ignored(c, f)) {
                            auto len = subrange_length(c, f);
                            auto size = len ? const_uint(a, c.tables, len) : std::nullopt;
                            n = !len ? of(f.ref(a)->type) : size.value_or(0);
                        }
                    }
                    else if (auto br = s.as_any<ConditionalExpr>()) {
                        n = of(br);
                    }
                    else if (s.as_any<ExplicitError>()) {
                        n = 1;  // ここで失敗するので、次の要素へは行かない
                    }
                    if (n > 0) {
                        return n;
                    }
                }
                return 0;
            }

            std::uint64_t of(Node<ConditionalExpr> br) {
                auto& a = c.a;
                auto& blocks = br.ref(a)->blocks;
                bool has_default = false;
                std::uint64_t least = 1;
                for (auto& blk : blocks) {
                    auto cs = blk.as_any<ConditionalStatement>();
                    has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                    if (blk.ref(a)->body && of(blk.ref(a)->body) == 0) {
                        least = 0;
                    }
                }
                return has_default ? least : 0;
            }
        };
    }  // namespace

    Progress element_progress(Context& c, Node<Type> t) {
        if (LeastBits{c}.of(t) > 0) {
            return Progress::some;
        }
        auto st = strip_wrappers(c.a, t).as_any<StructType>();
        auto fmt = st ? st.ref(c.a)->base.as_any<Format>() : Node<Format>{};
        auto* state = fmt ? c.tables.table<FormatState>().get(fmt) : nullptr;
        const bool custom = state && state->decode_kind == FormatKind::custom;
        return !custom && fixed_bits(c, t) == 0 ? Progress::none : Progress::maybe;
    }

    namespace {
        // content を読む前に値が決まっていて、いつ計算しても同じ値になる式か。
        // 分からない形は false に倒す。
        struct KnownBefore {
            Context& c;
            Node<Field> content;
            bool uses_state = false;

            bool target(Node<Ident> name) {
                auto& a = c.a;
                auto* res = name ? c.tables.table<Resolution>().get(name) : nullptr;
                if (!res || !res->target) {
                    return false;
                }
                if (res->target.as_any<StateVariable>()) {
                    uses_state = true;
                    return true;
                }
                if (res->target.as_any<EnumMember>()) {
                    return true;
                }
                if (!res->target.as_any<Field>() && !res->target.as_any<VariableDefinition>()) {
                    return false;
                }
                auto at = res->target.ref(a).loc();
                auto here = content.ref(a).loc();
                return at.file == here.file && at.pos.begin < here.pos.begin;
            }

            bool operator()(Node<Expr> e) {
                auto& a = c.a;
                if (!e) {
                    return false;
                }
                if (const_uint(a, c.tables, e)) {
                    return true;
                }
                if (auto p = e.as_any<Paren>()) {
                    return (*this)(p.ref(a)->expr);
                }
                if (auto r = e.as_any<Reference>()) {
                    return target(r.ref(a)->name);
                }
                if (auto m = e.as_any<MemberAccess>()) {
                    auto base = m.ref(a)->base;
                    return base.as_any<Self>() ? target(m.ref(a)->member) : (*this)(base);
                }
                if (auto cast = e.as_any<Cast>()) {
                    auto args = cast.ref(a)->arguments.ref(a);
                    return args && args->arguments.size() == 1 && !args->arguments[0].as_any<NamedArgument>() && (*this)(args->arguments[0].ref(a)->value);
                }
                if (auto bin = e.as_any<Binary>()) {
                    auto d = bin.ref(a);
                    switch (d->op) {
                        case BinaryOp::add:
                        case BinaryOp::sub:
                        case BinaryOp::mul:
                        case BinaryOp::bit_and:
                        case BinaryOp::bit_or:
                            return (*this)(d->left) && (*this)(d->right);
                        case BinaryOp::div:
                        case BinaryOp::mod:
                        case BinaryOp::left_logical_shift:
                        case BinaryOp::right_logical_shift:
                            // 0 で割る物と幅を超える shift は、field を読む時の検査に任せる
                            return const_uint(a, c.tables, d->right).value_or(0) != 0 && (*this)(d->left);
                        default:
                            return false;
                    }
                }
                return false;
            }
        };

        // 後ろに個数が実行時に決まる配列がある時の答え。決められなければ空。
        std::optional<FieldFollow> variable_tail(Context& c, Node<Body> body, std::size_t index) {
            auto& a = c.a;
            auto& stmts = body.ref(a)->statements;
            auto content = stmts[index].as_any<Field>();
            if (!content) {
                return std::nullopt;
            }
            auto content_type = strip_wrappers(a, content.ref(a)->type).as_any<ArrayType>();
            if (!content_type) {
                return std::nullopt;
            }
            FieldFollow out;
            KnownBefore known{c, content};
            bool nested = bool(strip_arrays(a, strip_wrappers(a, content_type.ref(a)->element_type)).as_any<StructType>());
            std::uint64_t tail = 0;
            for (auto i = index + 1; i < stmts.size(); i++) {
                auto s = stmts[i];
                auto f = s.as_any<Field>();
                if (!f) {
                    if (s.as_any<Assert>() || s.as_any<VariableDefinition>()) {
                        if (!is_side_effect_free(a, s)) {
                            return std::nullopt;
                        }
                        continue;
                    }
                    if (codec_role(s.type()) == CodecRole::declaration || codec_role(s.type()) == CodecRole::directive) {
                        continue;
                    }
                    return std::nullopt;  // 代入や分岐
                }
                if (!is_layout_field(a, f) || bytes_input(c, f)) {
                    continue;
                }
                auto args = field_args(a, f);
                if (args.named || (args.expected && !is_side_effect_free(a, args.expected))) {
                    return std::nullopt;
                }
                auto type = strip_wrappers(a, f.ref(a)->type);
                nested = nested || bool(strip_arrays(a, type).as_any<StructType>());
                if (!out.next) {
                    out.next = f;
                }
                if (auto bits = fixed_bits(c, f.ref(a)->type)) {
                    tail += *bits;
                    continue;
                }
                auto arr = type.as_any<ArrayType>();
                auto count = arr ? arr.ref(a)->length : Node<Expr>{};
                auto bits = arr ? fixed_bits(c, arr.ref(a)->element_type) : std::nullopt;
                if (!count || count.as_any<Range>() || !bits || *bits % 8 != 0 || !known(count)) {
                    return std::nullopt;
                }
                out.tail_lengths.push_back({count, *bits / 8});
            }
            if (known.uses_state && nested) {
                return std::nullopt;  // 中の format が state を変えうる
            }
            out.kind = FieldFollow::Kind::fixed;
            out.eventual = FieldFollow::Kind::end;
            out.tail_bits = tail;
            return out;
        }
    }  // namespace

    FieldFollow field_follow(Context& c, Node<Body> body, std::size_t index) {
        auto& a = c.a;
        FieldFollow out;
        auto& stmts = body.ref(a)->statements;
        bool first = true;
        bool only_checks = true;  // ここまでの後ろは、何も読まない分岐だけ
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
            else if (k == FieldFollow::Kind::constant && only_checks) {
                // 検査だけの分岐を挟んだ文字列が終端かどうかは決めていない。ebmgen も断る
                out.kind = FieldFollow::Kind::normal;
                out.eventual = k;
                return out;
            }
            else if (k == FieldFollow::Kind::constant && fixed_bits(c, s.as_any<Field>().ref(a)->type)) {
                k = FieldFollow::Kind::fixed;  // 終端になるのはすぐ後ろの文字列だけ。離れた所の物は長さだけを使う
            }
            if (k != FieldFollow::Kind::fixed) {
                out.eventual = k;
                if (out.kind != FieldFollow::Kind::constant) {
                    if (auto variable = variable_tail(c, body, index)) {
                        return *variable;
                    }
                }
                return out;
            }
            auto bits = *statement_bits(c, s);
            only_checks = only_checks && s.as_any<ConditionalExpr>() && bits == 0;
            tail += bits;
        }
        if (only_checks) {
            out.kind = FieldFollow::Kind::end;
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
            if (!f || !is_layout_field(a, f) || bytes_input(c, f)) {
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
