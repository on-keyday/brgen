/*license*/
#include "field_io.hpp"
#include "peek.hpp"
#include "follow.hpp"
#include "int_bytes.hpp"
#include "../node/build.h"
#include "../node/util.h"

#include <format>

namespace brgen::nast::lowering {

    namespace {

        // 配列の個数。定数なら畳んだ値、式ならその式。`[..]` は決まらない。
        Node<Expr> element_count(Context& c, Builder b, Node<ArrayType> arr) {
            auto r = arr.ref(c.a);
            if (!r->length || r->length.as_any<Range>()) {
                return nullref;  // 末尾まで。位置の管理が要るので呼ぶ側の領分
            }
            if (auto n = const_uint(c.a, c.tables, r->length)) {
                return b.lit(*n);
            }
            return r->length;  // 元の木のノードを指す (複製しない)
        }

        // per_element は要素ごとに検査する期待値 (`[20]u8(0)` の 0)。要素まで
        // 降りてから使うので、配列の入れ子を越えて持ち回す。無ければ nullref。
        Node<Body> lower_one(Context& c, Node<Field> f, Node<Expr> target, Node<Type> type,
                             Node<Expr> bytes, Node<Expr> offset, bool decode,
                             Node<Expr> per_element);

        // 配列。要素を回す。要素幅が固定でないと位置が組めない。
        Node<Body> lower_array(Context& c, Node<Field> f, Node<ArrayType> arr, Node<Expr> target,
                               Node<Expr> bytes, Node<Expr> offset, bool decode,
                               Node<Expr> per_element) {
            auto& a = c.a;
            Builder b{a, arr.ref(a).loc()};
            auto elem_type = arr.ref(a)->element_type;
            auto width = byte_width(c, elem_type);
            if (!width) {
                return nullref;
            }
            auto count = element_count(c, b, arr);
            if (!count) {
                return nullref;
            }

            // 添字。名前は由来のノード番号から作る。
            auto index_name = derived_name("i", arr, f);
            auto index = b.ref(index_name, b.int_type(64));

            // 要素の位置は offset + i * 幅。
            Node<Expr> elem_offset = b.bin(BinaryOp::mul, index, b.lit(*width), b.int_type(64));
            if (offset) {
                elem_offset = b.bin(BinaryOp::add, offset, elem_offset, b.int_type(64));
            }

            auto elem_target = b.index(target, index, elem_type);
            auto inner = lower_one(c, f, elem_target, elem_type, bytes, elem_offset, decode,
                                   per_element);
            if (!inner) {
                return nullref;
            }
            return b.body(b.count_loop(index_name, count, inner));
        }

        Node<Body> lower_one(Context& c, Node<Field> f, Node<Expr> target, Node<Type> type,
                             Node<Expr> bytes, Node<Expr> offset, bool decode,
                             Node<Expr> per_element) {
            auto& a = c.a;
            if (!type) {
                return nullref;
            }
            auto stripped = strip_wrappers(a, type);
            Builder b{a, stripped.ref(a).loc()};

            if (auto arr = stripped.as_any<ArrayType>()) {
                return lower_array(c, f, arr, target, bytes, offset, decode, per_element);
            }

            // enum は下地の整数として読み書きし、値を型の側へ移す。
            Node<Type> io_type = stripped;
            bool is_enum = false;
            bool is_float = false;
            if (auto e = stripped.as_any<EnumType>()) {
                auto base = e.ref(a)->base;
                if (!base) {
                    return nullref;
                }
                io_type = strip_wrappers(a, base.ref(a)->base_type);
                is_enum = true;
            }
            else if (auto fl = stripped.as_any<FloatType>()) {
                // 浮動小数は同じ幅の整数として並べ、値はビットの読み替えで移す。
                // `<u32>(f)` (値の変換) とは別物なので BitCast で分ける —
                // 取り違えると 1.0 が 1065353216 になる。
                auto bits = fl.ref(a)->bit_size;
                if (bits == 0 || bits % 8 != 0) {
                    return nullref;
                }
                io_type = b.int_type(bits);
                is_float = true;
            }
            if (!io_type || !io_type.as_any<IntType>()) {
                return nullref;  // 入れ子 format などはまだ
            }

            // その field に効いているバイト順。実行時に決まるなら代入を指す。
            auto* fe = c.tables.table<FieldEndian>().get(f);
            auto undecided = fe && (fe->dynamic || fe->endian == Endian::native);
            auto dyn = fe ? fe->dynamic : nullref;
            auto order = fe && !fe->dynamic ? fe->endian : Endian::unspec;

            if (decode) {
                auto value = undecided ? combine_int_either(c, bytes, offset, io_type, dyn)
                                       : combine_int(c, bytes, offset, io_type, order);
                if (!value) {
                    return nullref;
                }
                if (is_enum) {
                    value = b.cast(stripped, value);
                }
                else if (is_float) {
                    auto bc = a.make<BitCast>(b.loc);
                    bc->target = b.paren(value);
                    bc->type = stripped;
                    value = bc;
                }
                return add_expected_check(c, target, b.body(b.assign(target, value)), per_element,
                                          true);
            }
            // 書く側。enum は下地へ上げ、浮動小数はビットを整数として見る。
            Node<Expr> value = target;
            if (is_enum) {
                value = b.cast(io_type, target);
            }
            else if (is_float) {
                auto bc = a.make<BitCast>(b.loc);
                bc->target = target;
                bc->type = io_type;
                value = bc;
            }
            auto written = undecided ? split_int_either(c, bytes, offset, value, io_type, dyn)
                                     : split_int(c, bytes, offset, value, io_type, order);
            return add_expected_check(c, target, written, per_element, false);
        }

        Node<Body> lower_field(Context& c, Node<Field> f, Node<Expr> target, Node<Expr> bytes,
                               Node<Expr> offset, bool decode) {
            auto& a = c.a;
            if (!f || !is_layout_field(a, f)) {
                return nullref;
            }
            auto args = field_args(a, f);
            if (args.named > has_peek_argument(c, f)) {  // input.peek: どこから読むかは呼ぶ側
                // 名前つきは読む材料そのものを差し替えるもので、ここの線引きの
                // 外 (ヘッダ)。
                return nullref;
            }
            auto field_type = f.ref(a)->type;
            if (strip_wrappers(a, field_type).as_any<ArrayType>() && target && target.ref(a)->type &&
                !strip_wrappers(a, target.ref(a)->type).as_any<ArrayType>()) {
                field_type = target.ref(a)->type;  // 配列の要素 1 つ。期待値もその要素と比べる
            }
            Node<Expr> whole = args.expected;   // field 全体と比べる
            Node<Expr> element = nullref;       // 要素ごとに比べる
            if (args.expected && strip_wrappers(a, field_type).as_any<ArrayType>()) {
                // 配列の field に期待値が付いたとき、それが配列そのものなのか
                // 要素なのかは書かれ方では決まらない。`[20]u8(0)` は 20 要素
                // すべてが 0 という意味 (原実装の repeat mapping) なので、
                // 期待値の型で分ける。型が付いていなければ決められない。
                auto arg_type = strip_wrappers(a, args.expected.ref(a)->type);
                if (!arg_type) {
                    return nullref;
                }
                if (!is_whole_array_value(c, arg_type)) {
                    whole = nullref;
                    element = args.expected;
                }
            }
            auto body = lower_one(c, f, target, field_type, bytes, offset, decode, element);
            return add_expected_check(c, target, body, whole, decode);
        }

    }  // namespace

    // `f :T(期待値)` の期待値を assert に落として並びに足す。読んだ値が
    // 違えば失敗する、という制約なので、書く側でも同じ式を検査する
    // (期待値を代入して黙って直す形ではない)。
    //
    // 位置は読み書きを挟む向き: 読む側は読んでから、書く側は書く前に。
    // 書いてから検査しても、失敗したときには既にバッファが汚れている。
    // `x.map(f, g)` の x。map の呼び出しでなければ null。
    static Node<Expr> map_base(Context& c, Node<Expr> e) {
        auto& a = c.a;
        auto call = e ? strip_paren(a, e).as_any<Call>() : Node<Call>{};
        auto m = call ? strip_paren(a, call.ref(a)->callee).as_any<MemberAccess>() : Node<MemberAccess>{};
        return m && ident_text(a, m.ref(a)->member) == "map" ? strip_paren(a, m.ref(a)->base) : Node<Expr>{};
    }

    // `input = ..` の右辺のうち、input.subrange(..) の値になる物。input.subrange(..).map(..) なら map の前。
    static Node<Expr> subrange_value(Context& c, Node<Field> f) {
        auto& a = c.a;
        auto args = f.ref(a)->arguments.ref(a);
        if (!args) {
            return nullref;
        }
        for (auto& arg : args->arguments) {
            auto na = arg.as_any<NamedArgument>();
            if (!na) {
                continue;
            }
            auto name = strip_paren(a, na.ref(a)->name).as_any<SpecialLiteral>();
            if (!name || name.ref(a)->kind != SpecialLiteralKind::input_) {
                continue;
            }
            auto value = na.ref(a)->value;
            if (auto base = map_base(c, value)) {
                value = base;
            }
            auto st = value ? value.ref(a)->type.as_any<StreamType>() : Node<StreamType>{};
            if (st && st.ref(a)->kind == SpecialLiteralKind::input_ && st.ref(a)->length) {
                return value;
            }
        }
        return nullref;
    }

    Node<Expr> bytes_input(Context& c, Node<Field> f) {
        auto& a = c.a;
        auto args = f.ref(a)->arguments.ref(a);
        if (!args) {
            return nullref;
        }
        for (auto& arg : args->arguments) {
            auto na = arg.as_any<NamedArgument>();
            if (!na) {
                continue;
            }
            auto name = strip_paren(a, na.ref(a)->name).as_any<SpecialLiteral>();
            if (!name || name.ref(a)->kind != SpecialLiteralKind::input_) {
                continue;
            }
            auto value = na.ref(a)->value;
            if (value && !value.ref(a)->type.as_any<StreamType>()) {
                return value;
            }
        }
        return nullref;
    }

    Node<Expr> subrange_length(Context& c, Node<Field> f) {
        auto value = subrange_value(c, f);
        return value ? value.ref(c.a)->type.as_any<StreamType>().ref(c.a)->length : Node<Expr>{};
    }

    static Node<Arguments> subrange_args(Context& c, Node<Field> f) {
        auto value = subrange_value(c, f);
        auto call = value ? strip_paren(c.a, value).as_any<Call>() : Node<Call>{};
        return call ? call.ref(c.a)->arguments : Node<Arguments>{};
    }

    std::size_t subrange_arg_count(Context& c, Node<Field> f) {
        auto args = subrange_args(c, f);
        return args ? args.ref(c.a)->arguments.size() : 0;
    }

    Node<Expr> subrange_offset(Context& c, Node<Field> f) {
        auto args = subrange_args(c, f);
        return args && args.ref(c.a)->arguments.size() == 2 ? args.ref(c.a)->arguments[1].ref(c.a)->value : Node<Expr>{};
    }

    std::optional<ByteMap> byte_map(Context& c, Node<Field> f) {
        auto& a = c.a;
        auto args = f.ref(a)->arguments.ref(a);
        if (!args) {
            return std::nullopt;
        }
        for (auto& arg : args->arguments) {
            auto na = arg.as_any<NamedArgument>();
            if (!na) {
                continue;
            }
            auto name = strip_paren(a, na.ref(a)->name).as_any<SpecialLiteral>();
            if (!name || name.ref(a)->kind != SpecialLiteralKind::input_) {
                continue;
            }
            auto call = strip_paren(a, na.ref(a)->value).as_any<Call>();
            auto m = call ? strip_paren(a, call.ref(a)->callee).as_any<MemberAccess>() : Node<MemberAccess>{};
            if (!m || ident_text(a, m.ref(a)->member) != "map") {
                continue;
            }
            ByteMap out{.call = call};
            auto base = strip_paren(a, m.ref(a)->base);
            if (auto lit = base.as_any<SpecialLiteral>(); !lit || lit.ref(a)->kind != SpecialLiteralKind::input_) {
                out.after_subrange = true;
            }
            if (auto margs = call.ref(a)->arguments.ref(a)) {
                if (margs->arguments.size() > 0) {
                    out.decode = margs->arguments[0].ref(a)->value;
                }
                if (margs->arguments.size() > 1) {
                    out.encode = margs->arguments[1].ref(a)->value;
                }
            }
            return out;
        }
        return std::nullopt;
    }

    ByteMapCall byte_map_call(Context& c, Node<Expr> fn) {
        auto& a = c.a;
        Builder b{a, fn.ref(a).loc()};
        ByteMapCall out;
        out.byte = b.ref("b", b.int_type(8));
        out.index = b.ref("i", b.int_type(64));
        auto args = a.make<Arguments>(b.loc);
        for (auto v : {out.byte, out.index}) {
            auto one = a.make<Argument>(b.loc);
            one->value = v;
            args->arguments.push_back(one);
        }
        auto call = a.make<Call>(b.loc);
        call->callee = fn;
        call->arguments = args;
        call->type = b.int_type(8);
        out.call = call;
        return out;
    }

    std::vector<Node<Statement>> state_assignments(Context& c, Node<Field> f) {
        auto& a = c.a;
        std::vector<Node<Statement>> out;
        auto args = f.ref(a)->arguments;
        if (!args) {
            return out;
        }
        std::vector<Node<NamedArgument>> found;
        for (auto& arg : args.ref(a)->arguments) {
            auto na = arg.as_any<NamedArgument>();
            if (!na) {
                continue;
            }
            auto base = strip_paren(a, na.ref(a)->name);
            if (!base.as_any<MemberAccess>()) {
                continue;
            }
            while (auto m = base.as_any<MemberAccess>()) {
                base = strip_paren(a, m.ref(a)->base);
            }
            auto ref = base.as_any<Reference>();
            auto* res = ref ? c.tables.table<Resolution>().get(ref.ref(a)->name) : nullptr;
            if (res && res->target.as_any<StateVariable>()) {
                found.push_back(na);
            }
        }
        for (auto na : found) {
            Builder b{a, na.ref(a).loc()};
            out.push_back(b.assign(na.ref(a)->name, na.ref(a)->value));
        }
        return out;
    }

    std::optional<std::uint64_t> align_bytes(Context& c, Node<Field> f, const char** why) {
        auto& a = c.a;
        *why = nullptr;
        auto args = f.ref(a)->arguments.ref(a);
        if (!args) {
            return std::nullopt;
        }
        Node<Expr> value;
        for (auto& arg : args->arguments) {
            auto na = arg.as_any<NamedArgument>();
            if (!na) {
                continue;
            }
            auto m = strip_paren(a, na.ref(a)->name).as_any<MemberAccess>();
            if (!m || ident_text(a, m.ref(a)->member) != "align") {
                continue;
            }
            auto base = strip_paren(a, m.ref(a)->base).as_any<SpecialLiteral>();
            if (base && base.ref(a)->kind == SpecialLiteralKind::input_) {
                value = na.ref(a)->value;
            }
        }
        if (!value) {
            return std::nullopt;
        }
        auto refuse = [&](const char* reason) {
            *why = reason;
            return std::nullopt;
        };
        if (args->arguments.size() != 1) {
            return refuse("input.align with other arguments");
        }
        auto arr = strip_wrappers(a, f.ref(a)->type).as_any<ArrayType>();
        auto elem = arr ? strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>() : Node<IntType>{};
        if (!elem || elem.ref(a)->bit_size != 8 || elem.ref(a)->is_signed) {
            return refuse("input.align on a field that is not an array of u8");
        }
        auto len = arr.ref(a)->length.as_any<Range>();
        if (!len || len.ref(a)->start || len.ref(a)->end) {
            return refuse("input.align on an array whose length is not `..`");
        }
        auto bits = const_uint(a, c.tables, value);
        if (!bits || *bits == 0 || *bits % 8 != 0) {
            return refuse("input.align is not a constant multiple of 8");
        }
        return *bits / 8;
    }

    std::optional<ScalarShape> scalar_shape(Context& c, Node<Field> f, Node<Type> type) {
        auto& a = c.a;
        auto stripped = strip_wrappers(a, type);
        if (!stripped) {
            return std::nullopt;
        }
        ScalarShape s{.type = stripped};
        Node<Type> io = stripped;
        if (auto e = stripped.as_any<EnumType>()) {
            auto base = e.ref(a)->base;
            if (!base) {
                return std::nullopt;
            }
            io = strip_wrappers(a, base.ref(a)->base_type);
            s.kind = ScalarShape::Kind::enum_;
        }
        else if (auto fl = stripped.as_any<FloatType>()) {
            auto bits = fl.ref(a)->bit_size;
            if (bits != 16 && bits != 32 && bits != 64) {
                return std::nullopt;
            }
            Builder b{a, stripped.ref(a).loc()};
            io = b.int_type(bits);
            s.kind = ScalarShape::Kind::float_;
        }
        auto it = io.as_any<IntType>();
        if (!it || it.ref(a)->bit_size == 0 || it.ref(a)->bit_size % 8 != 0 || it.ref(a)->bit_size > 64) {
            return std::nullopt;
        }
        s.io = it;
        s.bytes = it.ref(a)->bit_size / 8;
        s.is_signed = it.ref(a)->is_signed;
        // 型に綴られた順が先、無ければ FieldEndian (input.endian のスコープ)。
        auto spelled = it.ref(a)->endian;
        auto* fe = f ? c.tables.table<FieldEndian>().get(f) : nullptr;
        if (spelled == Endian::big || spelled == Endian::little) {
            s.order = spelled;
        }
        else if (fe && fe->dynamic) {
            s.order = Endian::unspec;
            s.dynamic_order = fe->dynamic;
        }
        else if (fe && fe->endian == Endian::native) {
            s.order = Endian::unspec;
            s.native_order = true;
        }
        else {
            s.order = fe && fe->endian == Endian::little ? Endian::little : Endian::big;
        }
        return s;
    }

    bool is_whole_array_value(Context& c, Node<Type> t) {
        return t && (t.as_any<ArrayType>() || literal_bytes(c, t));
    }

    Node<Body> add_expected_check(Context& c, Node<Expr> target, Node<Body> body,
                                  Node<Expr> expected, bool decode) {
        if (!body || !expected) {
            return body;
        }
        auto& a = c.a;
        Builder b{a, expected.ref(a).loc()};
        auto check = b.assert_(b.bin(BinaryOp::equal, target, expected, b.bool_type()));
        if (!check) {
            return nullref;
        }
        auto& stmts = body.ref(a)->statements;
        if (decode) {
            stmts.push_back(check);
        }
        else {
            stmts.insert(stmts.begin(), check);
        }
        return body;
    }

    Node<Body> lower_field_decode(Context& c, Node<Field> f, Node<Expr> target, Node<Expr> bytes,
                                  Node<Expr> offset) {
        return lower_field(c, f, target, bytes, offset, true);
    }

    Node<Body> lower_field_encode(Context& c, Node<Field> f, Node<Expr> target, Node<Expr> bytes,
                                  Node<Expr> offset) {
        return lower_field(c, f, target, bytes, offset, false);
    }

}  // namespace brgen::nast::lowering
