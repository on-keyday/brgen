/*license*/
#include "bit_group.hpp"
#include "union_shape.hpp"
#include "field_io.hpp"
#include "int_bytes.hpp"
#include "../node/build.h"
#include "../node/util.h"

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <tuple>

namespace brgen::nast::lowering {

    namespace {
        constexpr const char* lost_after_open = "position unknown: an earlier group does not close";
        constexpr const char* route_not_aligned = "a path through the branches does not end on a byte boundary";


        // 式が入出力に触れうるか。呼び出し (input.get() も fn も) と、
        // input / output そのもの (input.offset のような位置の読み) を数える。
        // 群の途中で位置を読むと、どこを指すかが群をまとめて読む形と食い違う。
        bool touches_io(Arena& a, NodeAny n) {
            if (!is_side_effect_free(a, n)) {
                return true;
            }
            bool found = false;
            visit_all(a, n, [&](NodeAny x) {
                if (found) {
                    return false;
                }
                if (auto sl = x.as_any<SpecialLiteral>()) {
                    auto k = sl.ref(a)->kind;
                    if (k == SpecialLiteralKind::input_ || k == SpecialLiteralKind::output_) {
                        found = true;
                        return false;
                    }
                }
                return true;
            });
            return found;
        }

        // 群を閉じずに通してよい文。読み書きをしないもの: 入出力に触れない
        // 検査・定義・config・順の指定と、宣言 (fn / 入れ子の format / enum /
        // state)。順の指定は群を閉じないが、群の中で順が変われば order_of が
        // 断る。return / break / continue はここに入らない — 当たった経路は
        // 閉じない側に数える。
        bool is_transparent(Context& c, Node<Statement> s) {
            switch (s.type()) {
                case NodeType::Assert:
                case NodeType::VariableDefinition:
                case NodeType::Metadata:
                case NodeType::SpecifyOrder:
                    return !touches_io(c.a, s);
                case NodeType::Field:
                    return false;
                default:
                    return is_derived<NamedStatement>(s.type());
            }
        }

        std::optional<std::uint64_t> fixed_bits(Context& c, Node<Field> f) {
            auto type = f.ref(c.a)->type;
            auto* sz = type ? c.tables.table<TypeSize>().get(type) : nullptr;
            if (!sz || sz->kind != SizeKind::fixed) {
                return std::nullopt;
            }
            return sz->bits;
        }

        // members_of が通した群の幅。members_of は 64 bit を超える群を断るので、32 bit の
        // target の size_t にも入る。
        std::size_t checked_bits(const BitGroup& g) {
            return static_cast<std::size_t>(g.bits);
        }

        // field 1 つ分 (配列なら要素 1 つ分) の材料。読み書きに使う型と、期待値。
        struct Member {
            Node<Field> field;
            std::optional<std::size_t> element;  // `[N]uK` の何番目の要素か
            std::vector<BitStep> path;           // 群の field から、中の format の field か 2 重以上の配列の要素まで
            std::size_t ordinal = 0;             // 群の field 1 つから組んだ材料の中の番号
            std::size_t field_index = 0;         // 群の fields の中の添字 (members_of が入れる)
            Node<Type> type;   // field の型 (enum ならその enum)
            bool is_enum = false;
            bool is_signed = false;
            std::size_t bits = 0;
            std::size_t shift = 0;
            Node<Expr> expected;
        };

        // 組める群かを確かめて、field ごとの材料を返す。組めなければ空。
        // 群をどの順で読むか。byte は 2 バイト以上のときの整数の読み方、lsb は
        // 先頭の field を下位に置くか。
        struct Order {
            Endian byte = Endian::big;
            bool lsb = false;
            // 1 バイトの群で、bit 順が実行時か target で決まるバイト順に従う。lsb は
            // 決まらないので、読み書きは IsLittleEndian(follow_order) で両方の形に分ける
            // (follow_order が null なら target のバイト順)。
            bool follow = false;
            Node<SpecifyOrder> follow_order;
            // config.type の群で bit_order が書いてある: 分けるのは byte の順だけで、lsb は動かない
            bool fixed_bits = false;
        };

        // field の型 (enum なら下地) に綴りとして書かれたバイト順。
        Endian own_order(Arena& a, Node<Field> f) {
            auto type = strip_wrappers(a, f.ref(a)->type);
            if (auto e = type.as_any<EnumType>()) {
                auto base = e.ref(a)->base;
                type = base ? strip_wrappers(a, base.ref(a)->base_type) : Node<Type>{};
            }
            auto i = type.as_any<IntType>();
            return i ? i.ref(a)->endian : Endian::unspec;
        }

        // config.type の群の順。整数の byte の順は型の綴りか、無ければ input.endian。
        std::optional<Order> word_order(Context& c, const BitGroup& g, const char** why) {
            auto refuse = [&](const char* reason) {
                *why = reason;
                return std::nullopt;
            };
            const FieldEndian* first = nullptr;
            for (auto f : g.fields) {
                if (own_order(c.a, f) != Endian::unspec) {
                    return refuse("a field has a byte order of its own in a format with config.type");
                }
                auto* fe = c.tables.table<FieldEndian>().get(f);
                if (!fe) {
                    return refuse("field has no FieldEndian entry");
                }
                if (!first) {
                    first = fe;
                }
                else if (fe->endian != first->endian || fe->dynamic != first->dynamic ||
                         fe->bit_order != first->bit_order || fe->bit_order_dynamic != first->bit_order_dynamic) {
                    return refuse("byte or bit order changes within the group");
                }
            }
            if (!first) {
                return refuse("group has no field");
            }
            if (first->bit_order_dynamic) {
                return refuse("bit_order is decided at run time");
            }
            auto written = g.word.ref(c.a)->endian;
            Order o;
            o.fixed_bits = first->bit_order != BitOrder::unspec;
            auto endian = written != Endian::unspec ? written : first->endian;
            if (written == Endian::unspec && first->dynamic) {
                o.follow = true;
                o.follow_order = first->dynamic;
            }
            else if (endian == Endian::native) {
                o.follow = true;
            }
            o.byte = endian == Endian::little ? Endian::little : Endian::big;
            o.lsb = o.fixed_bits ? first->bit_order == BitOrder::lsb : o.byte == Endian::little;
            return o;
        }

        // 2 バイト以上の field で、群の中でも byte 境界から始まり byte 境界で終わる。
        bool whole_bytes(std::size_t offset, std::size_t bits) {
            return offset % 8 == 0 && bits % 8 == 0 && bits > 8;
        }

        // 群の順を決める。aligned は、群の中に whole_bytes の field があるか。field ごとの FieldEndian が全員一致していること。
        //
        // bit_order の指定が無ければバイト順に従う (big は msb から、little は
        // lsb から)。既存の生成器は全部この対角の 2 象限で動いている (ebmgen は
        // 2 軸を 1 つの Endian に潰していて、bit_manipulator の shift が
        // `big ? 8 - n - off : off`)。1 バイトの群はバイト順が効かないので
        // bit_order だけで決まる。2 バイト以上で対角でない組み合わせ
        // LSB の群は、バイト順が何でもビットの並びとして下から読む (= リトルの整数)。
        // 群の中の field は隣の field と同じ byte を分け合うので、バイト順に従うと隣の
        // bit を読んでしまう。LE×MSB は 8 bit を超える field の意味が決まっていないので
        // 組まない。
        std::optional<Order> order_of(Context& c, const BitGroup& g, const char** why, bool aligned = false) {
            if (g.word) {
                return word_order(c, g, why);
            }
            const FieldEndian* first = nullptr;
            std::vector<Node<Field>> fields;
            for (auto f : g.fields) {
                auto nested = nested_bit_members(c, f);
                if (nested.empty()) {
                    fields.push_back(f);
                }
                for (auto& m : nested) {
                    fields.push_back(m.field);
                }
            }
            for (auto f : fields) {
                auto* fe = c.tables.table<FieldEndian>().get(f);
                if (!fe) {
                    *why = "field has no FieldEndian entry";
                    return std::nullopt;
                }
                if (!first) {
                    first = fe;
                    continue;
                }
                if (fe->endian != first->endian || fe->dynamic != first->dynamic ||
                    fe->bit_order != first->bit_order || fe->bit_order_dynamic != first->bit_order_dynamic) {
                    *why = "byte or bit order changes within the group";
                    return std::nullopt;
                }
            }
            if (!first) {
                *why = "group has no field";
                return std::nullopt;
            }
            if (first->bit_order_dynamic) {
                *why = "bit_order is decided at run time";
                return std::nullopt;
            }
            bool multi = g.bits > 8;
            bool byte_known = !first->dynamic && first->endian != Endian::native;
            if (multi && first->bit_order == BitOrder::lsb) {
                if (first->dynamic || first->endian != Endian::little) {
                    if (aligned) {
                        *why = "a field of several whole bytes inside a group in lsb order could follow input.endian or input.bit_order";
                        return std::nullopt;
                    }
                }
                return Order{.byte = Endian::little, .lsb = true};
            }
            if (multi && !byte_known) {
                *why = "multi-byte group whose byte order is decided at run time or by the target";
                return std::nullopt;
            }
            Order o;
            o.byte = first->endian == Endian::little ? Endian::little : Endian::big;
            if (first->bit_order != BitOrder::unspec) {
                o.lsb = first->bit_order == BitOrder::lsb;
                if (multi && o.byte == Endian::little) {
                    *why = "a group of several bytes in msb order needs big endian";
                    return std::nullopt;
                }
                return o;
            }
            if (!byte_known) {
                if (multi) {
                    *why = "bit order follows a byte order decided at run time or by the target";
                    return std::nullopt;
                }
                o.follow = true;
                o.follow_order = first->dynamic;
                return o;
            }
            o.lsb = o.byte == Endian::little;
            return o;
        }

        std::vector<Member> field_members(Context& c, Node<Field> f, const char** why);

        // 群の中の format の field。中の field ごとに 1 つ (さらに中の format も同じ)。
        // path は fmt の field から始まる。
        std::vector<Member> format_members(Context& c, Node<Format> fmt, const char** why) {
            auto& a = c.a;
            auto refuse = [&](const char* reason) {
                *why = reason;
                return std::vector<Member>{};
            };
            if (auto* st = c.tables.table<FormatState>().get(fmt); st && (st->decode_custom || st->encode_custom)) {
                return refuse("a format in the group has its own encode / decode");
            }
            if (word_format(c, fmt)) {
                return refuse("a format in the group has config.type");
            }
            std::vector<Member> out;
            for (auto& s : fmt.ref(a)->body.ref(a)->statements) {
                auto inner = s.as_any<Field>();
                if (!inner) {
                    if (s.as_any<SpecifyOrder>() || s.as_any<Metadata>() ||
                        (is_derived<NamedStatement>(s.type()) && !s.as_any<VariableDefinition>())) {
                        continue;  // 順の指定は order_of が比べる
                    }
                    return refuse("a format in the group has something other than fields");
                }
                auto ms = field_members(c, inner, why);
                if (ms.empty()) {
                    return {};
                }
                for (auto& m : ms) {
                    if (m.path.empty()) {
                        m.path.push_back(BitStep{.field = inner});
                        if (m.element) {
                            m.path.back().at.push_back(*m.element);
                            m.element.reset();
                        }
                    }
                    m.ordinal = out.size();
                    out.push_back(std::move(m));
                }
            }
            if (out.empty()) {
                return refuse("a format in the group has no field");
            }
            return out;
        }

        // 配列の型の、一番内側の要素の数と型。定数個でない段があれば空。
        struct ArrayLeaf {
            std::vector<std::size_t> dims;  // 外側から
            std::size_t count = 1;          // max_bit_array_elements を超えたらそこで止めた数
            Node<Type> type;
        };
        std::optional<ArrayLeaf> array_leaf(Context& c, Node<Type> type) {
            ArrayLeaf out{.type = type ? strip_wrappers(c.a, type) : type};
            while (out.type && out.type.as_any<ArrayType>()) {
                auto arr = fixed_array(c, out.type);
                if (!arr) {
                    return std::nullopt;
                }
                auto n = static_cast<std::size_t>(std::min<std::uint64_t>(arr->count, max_bit_array_elements + 1));
                out.dims.push_back(n);
                out.count = std::min(out.count * n, max_bit_array_elements + 1);
                out.type = strip_wrappers(c.a, arr->type.ref(c.a)->element_type);
            }
            return out;
        }

        // field を群の一員として読み書きするときの並び。整数と enum は 1 つ、定数個の
        // 配列は一番内側の要素ごと、format は中の field ごとに 1 つ。組めなければ空。
        std::vector<Member> field_members(Context& c, Node<Field> f, const char** why) {
            auto& a = c.a;
            auto refuse = [&](const char* reason) {
                *why = reason;
                return std::vector<Member>{};
            };
            if (!is_layout_field(a, f)) {
                return refuse("field is not part of the layout");
            }
            auto args = field_args(a, f);
            if (args.named) {
                return refuse("field has named arguments");
            }
            if (is_unnamed_choice(a, f, args)) {
                return refuse(unnamed_choice_message);
            }
            Member m{.field = f, .expected = args.expected};
            auto leaf = array_leaf(c, f.ref(a)->type);
            if (!leaf) {
                return refuse("field is neither an integer nor an enum");  // 長さが定数でない配列
            }
            m.type = leaf->type;
            constexpr const char* too_many = "bit array has more elements than are expanded one by one";
            if (leaf->count > max_bit_array_elements) {
                return refuse(too_many);
            }
            // 要素の番号 (外側から)。i は並びの順。
            auto indices = [&](std::size_t i) {
                std::vector<std::size_t> at(leaf->dims.size());
                for (std::size_t d = at.size(); d-- > 0;) {
                    at[d] = i % leaf->dims[d];
                    i /= leaf->dims[d];
                }
                return at;
            };
            if (auto st = m.type.as_any<StructType>(); st && st.ref(a)->base.as_any<Format>()) {
                if (args.positional) {
                    return refuse("a format in the group has arguments");
                }
                if (!fixed_bits(c, f)) {
                    return refuse("a format in the group has no fixed size");
                }
                if (name_of(a, f).empty()) {
                    return refuse("a format in the group has no field name");
                }
                auto ms = format_members(c, st.ref(a)->base.as_any<Format>(), why);
                if (!leaf->dims.empty() && ms.size() * leaf->count > max_bit_array_elements) {
                    return refuse(too_many);
                }
                std::vector<Member> out;
                for (std::size_t i = 0; i < leaf->count; i++) {
                    for (auto inner : ms) {
                        inner.path.insert(inner.path.begin(), BitStep{.field = f, .at = indices(i)});
                        inner.ordinal = out.size();
                        out.push_back(std::move(inner));
                    }
                }
                return out;
            }
            if (!leaf->dims.empty()) {
                if (leaf->dims.size() > 1 && name_of(a, f).empty()) {
                    return refuse("an array of arrays in the group has no field name");
                }
                if (m.expected) {
                    // `[N]uK(0)` は要素ごとの期待値。配列全体と比べる形は組まない (field_io と同じ分け方)。
                    auto t = strip_wrappers(a, m.expected.ref(a)->type);
                    if (!t || t.as_any<ArrayType>()) {
                        return refuse("bit array compared with a whole array");
                    }
                }
            }
            if (auto e = m.type.as_any<EnumType>()) {
                m.is_enum = true;
                auto base = e.ref(a)->base;
                if (!base) {
                    return refuse("enum has no base type");
                }
                auto io = strip_wrappers(a, base.ref(a)->base_type).as_any<IntType>();
                if (!io || io.ref(a)->is_signed) {
                    return refuse("enum base type is not an unsigned integer");
                }
                m.bits = io.ref(a)->bit_size;
            }
            else if (auto i = m.type.as_any<IntType>()) {
                m.is_signed = i.ref(a)->is_signed;
                m.bits = i.ref(a)->bit_size;
            }
            else {
                return refuse(m.type ? "field is neither an integer nor an enum" : "field has no type");  // 入れ子 format / 配列
            }
            if (leaf->dims.empty()) {
                return {m};
            }
            std::vector<Member> out(leaf->count, m);
            for (std::size_t i = 0; i < out.size(); i++) {
                if (leaf->dims.size() == 1) {
                    out[i].element = i;
                }
                else {
                    out[i].path.push_back(BitStep{.field = f, .at = indices(i)});
                }
                out[i].ordinal = i;
            }
            return out;
        }

        // 分岐を跨ぐ群に載せた 1 つの材料。
        std::optional<Member> member_of(Context& c, const RoutedBitField& f, const char** why) {
            auto ms = field_members(c, f.field, why);
            auto i = f.element.value_or(0);
            if (i >= ms.size()) {
                return std::nullopt;
            }
            return ms[i];
        }

        // m の書き先。target は field 全体のもの。
        Node<Expr> element_target(Context& c, const Builder& b, const Member& m, Node<Expr> target) {
            if (!m.path.empty()) {
                return nested_bit_ref(c, m.path, target);
            }
            if (!target || !m.element) {
                return target;
            }
            return b.index(target, b.lit(*m.element), m.type);
        }

        // 由来の field から作る名前。同じ field の要素が同じ block に並ぶので、要素の番号を挟む。
        std::string member_name(std::string_view prefix, const Member& m) {
            if (!m.path.empty()) {
                return derived_name(prefix, m.field, m.path.front().field, m.ordinal);
            }
            return derived_name(prefix, m.field, m.field, m.element);
        }

        // little を渡せば順をそれにする (Order::follow の群の片方の形)。
        std::vector<Member> members_of(Context& c, const BitGroup& g, const char** why, Order* order,
                                       std::optional<bool> little = std::nullopt) {
            auto refuse = [&](const char* reason) {
                *why = reason;
                return std::vector<Member>{};
            };
            auto& a = c.a;
            if (g.close != BitGroup::Close::flat || g.bits == 0 || g.bits % 8 != 0) {
                return refuse("group does not close within its body");
            }
            if (g.bits > 64) {
                return refuse("group is wider than 64 bits");
            }
            bool aligned = false;
            std::size_t at = 0;
            for (auto f : g.fields) {
                const char* ignored = nullptr;
                for (auto& m : field_members(c, f, &ignored)) {
                    aligned = aligned || whole_bytes(at, m.bits);
                    at += m.bits;
                }
            }
            auto o = order_of(c, g, why, aligned);
            if (!o) {
                return {};
            }
            if (little) {
                o->byte = *little ? Endian::little : Endian::big;
                if (!o->fixed_bits) {
                    o->lsb = *little;
                }
            }
            *order = *o;
            std::vector<Member> ms;
            std::size_t used = 0;
            for (std::size_t i = 0; i < g.fields.size(); i++) {
                auto of_field = field_members(c, g.fields[i], why);
                if (of_field.empty()) {
                    return {};
                }
                for (auto& m : of_field) {
                    m.field_index = i;
                    used += m.bits;
                    ms.push_back(m);
                }
            }
            if (used != g.bits) {
                return refuse("TypeSize disagrees with the field types");
            }
            // msb なら先頭の field が上位、lsb なら下位。
            std::size_t pos = 0;
            for (auto& m : ms) {
                m.shift = o->lsb ? pos : checked_bits(g) - pos - m.bits;
                pos += m.bits;
            }
            return ms;
        }

        std::uint64_t mask_of(std::size_t bits) {
            return bits >= 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << bits) - 1;
        }

        // 切り出した値 (raw、符号なし) を field の型にする。符号つきなら
        // 符号拡張してから (bit_group.hpp 冒頭の注記)。
        Node<Expr> to_member(const Builder& b, const Member& m, Node<Expr> part, Node<Type> raw) {
            if (m.is_signed) {
                auto sign = b.lit(sign_bit(m.bits));
                part = b.bin(BinaryOp::sub, b.bin(BinaryOp::bit_xor, part, sign, raw), sign, raw);
            }
            return b.cast(m.type, part);
        }

        // 読んだ値を target に入れる文。中の format の名前の無い field は target が無いので、
        // 期待値と比べるための変数を作って target にする。
        Node<Statement> store_member(const Builder& b, const Member& m, Node<Expr>& target, Node<Expr> value) {
            if (target) {
                return b.assign(target, value);
            }
            auto def = b.define(member_name("value", m), value);
            if (def) {
                target = b.ref(def.ref(b.a)->name.ref(b.a)->identifier, m.type);
            }
            return def;
        }

        // field の値を群の整数 (raw、符号なし) の下位 bits ビットにする。負の値は
        // 2 の補数のまま上位が立つので、mask で落とす。
        // from_expected は v が期待値そのもの (名前の無い field) のとき。符号つきの
        // 期待値は先に field の型にする: 負の定数を符号なしへ直に変換できない言語が
        // ある (Go の uint8(-1) はコンパイルエラー) ので、defs に定義を置いて挟む。
        Node<Expr> from_member(const Builder& b, const Member& m, Node<Expr> v, bool from_expected, Node<Type> raw,
                               std::vector<Node<Statement>>& defs) {
            if (m.is_signed && from_expected) {
                auto def = b.define(member_name("value", m), b.cast(m.type, v));
                if (!def) {
                    return nullref;
                }
                defs.push_back(def);
                v = b.ref(def.ref(b.a)->name.ref(b.a)->identifier, m.type);
            }
            return b.bin(BinaryOp::bit_and, b.cast(raw, v), b.lit(mask_of(m.bits)), raw);
        }

    }  // namespace

    std::optional<FixedArray> fixed_array(Context& c, Node<Type> type) {
        auto& a = c.a;
        auto arr = type ? strip_wrappers(a, type).as_any<ArrayType>() : Node<ArrayType>{};
        if (!arr || !arr.ref(a)->length || arr.ref(a)->length.as_any<Range>()) {
            return std::nullopt;
        }
        auto n = const_uint(a, c.tables, arr.ref(a)->length);
        if (!n || *n == 0) {
            return std::nullopt;
        }
        return FixedArray{.type = arr, .count = *n};
    }

    const char* bit_group_refusal(Context& c, const BitGroup& g) {
        const char* why = nullptr;
        Order o;
        members_of(c, g, &why, &o);
        return why;
    }

    namespace {
        // statements[start] (バイト境界に乗らない field) から 1 群を切り出す。
        // 返す添字は群を閉じた文の次 (分岐などで閉じたならその文)。
        std::pair<BitGroup, std::size_t> scan_group(Context& c, Node<Body> body, std::size_t start) {
            BitGroup g;
            auto& stmts = body.ref(c.a)->statements;
            std::size_t i = start;
            auto close = [&](BitGroup::Close how) {
                g.close = how;
                return std::pair{std::move(g), i};
            };
            for (; i < stmts.size(); i++) {
                auto s = stmts[i];
                if (is_transparent(c, s)) {
                    continue;
                }
                auto fld = s.as<Field>();
                if (!fld) {
                    return close(is_derived<ConditionalExpr>(s.type()) ? BitGroup::Close::branch
                                                                       : BitGroup::Close::other_statement);
                }
                auto bits = fixed_bits(c, fld);
                if (!bits) {
                    return close(BitGroup::Close::variable_width);
                }
                g.fields.push_back(fld);
                g.bits += *bits;
                if (g.bits % 8 == 0) {
                    i++;
                    return close(BitGroup::Close::flat);
                }
            }
            return close(BitGroup::Close::body_end);
        }

        // 要素の幅が 8 bit の倍数でない、定数個の配列。
        bool splits_bytes(Context& c, Node<Field> f) {
            auto leaf = array_leaf(c, f.ref(c.a)->type);
            if (!leaf || leaf->dims.empty() || !leaf->type) {
                return false;
            }
            auto* sz = c.tables.table<TypeSize>().get(leaf->type);
            auto type = leaf->type;
            if (auto e = type.as_any<EnumType>()) {
                auto base = e.ref(c.a)->base;
                type = base ? strip_wrappers(c.a, base.ref(c.a)->base_type) : Node<Type>{};
            }
            if (auto i = type.as_any<IntType>()) {
                return i.ref(c.a)->bit_size % 8 != 0;
            }
            return type.as_any<StructType>() && sz && sz->kind == SizeKind::fixed && sz->bits % 8 != 0;
        }

        // 群の先頭になれる文 (幅が決まっていてバイト境界に乗らない field と、要素が乗らない配列)。
        // 配列は全体がバイト境界に乗っていても (`[64]u1`、`[2][2]u6`)、要素は byte 単位で
        // 読めないので群として組む。
        bool starts_group(Context& c, Node<Statement> s) {
            auto fld = s.as<Field>();
            if (!fld) {
                return false;
            }
            auto bits = fixed_bits(c, fld);
            return bits && (*bits % 8 != 0 || splits_bytes(c, fld));
        }
    }  // namespace

    std::vector<BitGroup> bit_groups(Context& c, Node<Body> body) {
        std::vector<BitGroup> out;
        if (!body) {
            return out;
        }
        auto& stmts = body.ref(c.a)->statements;
        for (std::size_t i = 0; i < stmts.size();) {
            if (!starts_group(c, stmts[i])) {
                i++;
                continue;
            }
            auto [g, next] = scan_group(c, body, i);
            out.push_back(std::move(g));
            i = next > i ? next : i + 1;
        }
        return out;
    }

    std::vector<BitRoute> bit_routes(Context& c, Node<Body> body, std::size_t start) {
        auto& a = c.a;
        struct Frame {
            Node<Body> body;
            std::size_t index;
        };
        struct State {
            std::vector<Frame> frames;
            BitRoute route;
        };
        std::vector<BitRoute> done;
        std::vector<State> work;
        work.push_back(State{.frames = {Frame{body, start}}});
        auto finish = [&](State& st, BitRoute::End end) {
            st.route.end = end;
            done.push_back(std::move(st.route));
        };
        while (!work.empty()) {
            auto st = std::move(work.back());
            work.pop_back();
            while (true) {
                if (st.frames.empty()) {
                    finish(st, BitRoute::End::body_end);
                    break;
                }
                auto& top = st.frames.back();
                auto& stmts = top.body.ref(a)->statements;
                if (top.index >= stmts.size()) {
                    st.frames.pop_back();  // 腕の終わり。分岐の後へ戻る
                    continue;
                }
                auto s = stmts[top.index++];
                if (is_transparent(c, s)) {
                    continue;
                }
                if (auto fld = s.as<Field>()) {
                    auto bits = fixed_bits(c, fld);
                    if (!bits) {
                        finish(st, BitRoute::End::variable_width);
                        break;
                    }
                    st.route.fields.push_back(fld);
                    st.route.bits += *bits;
                    if (st.route.bits % 8 == 0) {
                        for (auto it = st.frames.rbegin(); it != st.frames.rend(); ++it) {
                            st.route.rest.push_back(BitRoute::Resume{it->body, it->index});
                        }
                        finish(st, BitRoute::End::closed);
                        break;
                    }
                    continue;
                }
                if (auto cond = s.as_any<ConditionalExpr>()) {
                    bool has_default = false;
                    for (auto& blk : cond.ref(a)->blocks) {
                        auto cs = blk.as_any<ConditionalStatement>();
                        if (!cs || is_default_cond(a, cs.ref(a)->condition)) {
                            has_default = true;
                        }
                        auto fork = st;
                        fork.frames.push_back(Frame{blk.ref(a)->body, 0});
                        work.push_back(std::move(fork));
                    }
                    if (!has_default) {
                        if (auto m = cond.as_any<Match>(); m && is_exhaustive(c, m)) {
                            has_default = true;
                        }
                    }
                    if (has_default) {
                        break;  // 全経路が腕に入った
                    }
                    continue;  // 既定の腕が無い: 何も読まずに分岐の後へ
                }
                if (s.as_any<Loop>() || s.as_any<RangeLoop>()) {
                    finish(st, BitRoute::End::loop);
                    break;
                }
                if (s.as_any<ExplicitError>()) {
                    // error(...) で読み書きはそこで終わる。その経路は群の形に
                    // 関わらないので数えない (閉じも開きもしない)。
                    break;
                }
                finish(st, BitRoute::End::other_statement);
                break;
            }
        }
        return done;
    }

    // 順を決めた (little が空なら Order のとおりの) 平らな群の読み書き。
    Node<Body> bit_group_decode_as(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                   Node<Expr> bytes, Node<Expr> offset, std::optional<bool> little);
    Node<Body> bit_group_encode_as(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                   Node<Expr> bytes, Node<Expr> offset, std::optional<bool> little);

    namespace {
        // Order::follow の群: little の形と big の形を IsLittleEndian で分ける。
        template <class Build>
        Node<Body> either_bit_order(Context& c, const BitGroup& g, Build&& build) {
            auto& a = c.a;
            const char* why = nullptr;
            Order order;
            if (members_of(c, g, &why, &order).empty()) {
                return nullref;
            }
            if (!order.follow) {
                return build(std::optional<bool>{});
            }
            auto on_little = build(std::optional<bool>{true});
            auto on_big = build(std::optional<bool>{false});
            if (!on_little || !on_big) {
                return nullref;
            }
            auto loc = g.fields.front().ref(a).loc();
            auto cond = a.make<IsLittleEndian>(loc);
            cond->order = order.follow_order;
            cond->type = a.make<BoolType>(loc);
            auto then_branch = a.make<ConditionalStatement>(loc);
            then_branch->condition = cond;
            then_branch->body = on_little;
            auto else_branch = a.make<BodyStatement>(loc);  // 既定の分岐 (parse.cpp の else と同じ形)
            else_branch->body = on_big;
            auto if_ = a.make<If>(loc);
            if_->blocks.push_back(then_branch);
            if_->blocks.push_back(else_branch);
            auto body = a.make<Body>(loc);
            body->statements.push_back(if_);
            return body;
        }

    }  // namespace

    Node<Body> lower_bit_group_decode(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                      Node<Expr> bytes, Node<Expr> offset) {
        return either_bit_order(c, g, [&](std::optional<bool> little) { return bit_group_decode_as(c, g, targets, bytes, offset, little); });
    }

    Node<Body> lower_bit_group_encode(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                      Node<Expr> bytes, Node<Expr> offset) {
        return either_bit_order(c, g, [&](std::optional<bool> little) { return bit_group_encode_as(c, g, targets, bytes, offset, little); });
    }

    Node<Body> bit_group_decode_as(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                   Node<Expr> bytes, Node<Expr> offset, std::optional<bool> little) {
        auto& a = c.a;
        if (targets.size() != g.fields.size()) {
            return nullref;
        }
        const char* why = nullptr;
        Order order;
        auto ms = members_of(c, g, &why, &order, little);
        if (ms.empty()) {
            return nullref;
        }
        Builder b{a, g.fields.front().ref(a).loc()};
        auto raw = b.int_type(checked_bits(g));
        auto whole = combine_int(c, bytes, offset, raw, order.byte);
        auto def = b.define(derived_name("bits", g.fields.front()), whole);
        if (!def) {
            return nullref;
        }
        auto body = b.body(def);
        auto& stmts = body.ref(a)->statements;
        auto value = b.ref(def.ref(a)->name.ref(a)->identifier, raw);
        for (std::size_t i = 0; i < ms.size(); i++) {
            auto& m = ms[i];
            Builder fb = b.at(m.field.ref(a).loc());
            auto target = element_target(c, fb, m, targets[m.field_index]);
            if (!target && (m.path.empty() || !m.expected)) {
                continue;
            }
            Node<Expr> part = value;
            if (m.shift) {
                part = fb.bin(BinaryOp::right_logical_shift, part, fb.lit(m.shift), raw);
            }
            part = fb.bin(BinaryOp::bit_and, part, fb.lit(mask_of(m.bits)), raw);
            auto assign = store_member(fb, m, target, to_member(fb, m, part, raw));
            if (!assign) {
                return nullref;
            }
            stmts.push_back(assign);
            if (m.expected) {
                if (!add_expected_check(c, target, body, m.expected, true)) {
                    return nullref;
                }
            }
        }
        return body;
    }

    Node<Body> bit_group_encode_as(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                   Node<Expr> bytes, Node<Expr> offset, std::optional<bool> little) {
        auto& a = c.a;
        if (targets.size() != g.fields.size()) {
            return nullref;
        }
        const char* why = nullptr;
        Order order;
        auto ms = members_of(c, g, &why, &order, little);
        if (ms.empty()) {
            return nullref;
        }
        Builder b{a, g.fields.front().ref(a).loc()};
        auto raw = b.int_type(checked_bits(g));
        Node<Expr> acc;
        std::vector<std::pair<Node<Expr>, Node<Expr>>> checks;
        std::vector<Node<Statement>> defs;
        for (std::size_t i = 0; i < ms.size(); i++) {
            auto& m = ms[i];
            Builder fb = b.at(m.field.ref(a).loc());
            auto target = element_target(c, fb, m, targets[m.field_index]);
            Node<Expr> v = target;
            if (!v) {
                v = m.expected;
                if (!v) {
                    continue;  // 書き先も期待値も無い = 0
                }
            }
            else if (m.expected) {
                checks.emplace_back(target, m.expected);
            }
            Node<Expr> part = from_member(fb, m, v, !target, raw, defs);
            if (m.shift) {
                part = fb.bin(BinaryOp::left_logical_shift, part, fb.lit(m.shift), raw);
            }
            acc = fb.join(BinaryOp::bit_or, acc, part, raw);
        }
        if (!acc) {
            acc = b.lit(0);
        }
        // split_int は値の式をバイトごとに繰り返すので、先に 1 度だけ組む。
        auto def = b.define(derived_name("bits", g.fields.front()), acc);
        if (!def) {
            return nullref;
        }
        auto body = split_int(c, bytes, offset, b.ref(def.ref(a)->name.ref(a)->identifier, raw), raw, order.byte);
        if (!body) {
            return nullref;
        }
        auto& stmts = body.ref(a)->statements;
        stmts.insert(stmts.begin(), def);
        stmts.insert(stmts.begin(), defs.begin(), defs.end());
        // 検査は書く前。add_expected_check が先頭に積むので逆順に足す。
        for (auto it = checks.rbegin(); it != checks.rend(); ++it) {
            if (!add_expected_check(c, it->first, body, it->second, false)) {
                return nullref;
            }
        }
        return body;
    }

    std::optional<RoutedBitGroup> routed_bit_group(Context& c, Node<Body> body, std::size_t start, const char** why) {
        auto routes = bit_routes(c, body, start);
        if (routes.empty()) {
            *why = "no route";
            return std::nullopt;
        }
        // (field, 位置) ごとに 1 つ。経路で位置が変わる field は複数載る。bit の配列は
        // 要素ごとに載る (field の先頭の位置と要素の番号で引く)。
        std::map<std::tuple<std::uint32_t, std::size_t, std::size_t>, RoutedBitField> by_place;
        std::set<std::uint32_t> in_group;
        std::map<std::uint32_t, std::size_t> first_offset;
        bool dynamic = false;
        BitGroup all;  // order_of に渡す和集合
        for (auto& r : routes) {
            if (r.end != BitRoute::End::closed) {
                *why = route_not_aligned;
                return std::nullopt;
            }
            all.bits = std::max(all.bits, r.bits);
            std::size_t pos = 0;
            for (auto f : r.fields) {
                auto ms = field_members(c, f, why);
                if (ms.empty()) {
                    return std::nullopt;
                }
                auto start_of_field = pos;
                if (auto [it, fresh] = first_offset.try_emplace(f.id(), pos); !fresh && it->second != pos) {
                    dynamic = true;
                }
                if (in_group.insert(f.id()).second) {
                    all.fields.push_back(f);
                }
                for (std::size_t i = 0; i < ms.size(); i++) {
                    by_place.try_emplace({f.id(), start_of_field, i},
                                         RoutedBitField{.field = f, .element = ms.size() > 1 ? std::optional(ms[i].ordinal) : std::nullopt, .field_offset = start_of_field, .offset = pos, .bits = ms[i].bits});
                    pos += ms[i].bits;
                }
            }
        }
        // 閉じた経路の続きに群の field があれば、その経路ではその field を
        // バイト境界から読み直す — 群の中の位置と食い違う。
        //   prefix :u2 / if prefix == 0: v :u6 / tail :u6
        // は腕に入ると v で閉じ、その後 tail を新しいバイトから読む。
        for (auto& r : routes) {
            for (auto& at : r.rest) {
                auto& stmts = at.body.ref(c.a)->statements;
                for (auto k = at.index; k < stmts.size(); k++) {
                    bool hit = false;
                    visit_all(c.a, stmts[k], [&](NodeAny x) {
                        if (hit) {
                            return false;
                        }
                        if (auto f = x.as_any<Field>(); f && in_group.contains(f.id())) {
                            hit = true;
                        }
                        return !hit;
                    });
                    if (hit) {
                        *why = "a path through the branches reads a field of the group again after its end";
                        return std::nullopt;
                    }
                }
            }
        }
        all.close = BitGroup::Close::flat;
        const bool aligned = std::ranges::any_of(by_place, [](auto& kv) { return whole_bytes(kv.second.offset, kv.second.bits); });
        auto o = order_of(c, all, why, aligned);
        if (!o) {
            return std::nullopt;
        }
        if (o->follow) {
            // 分岐を跨ぐ群は field ごとに位置を持つ形で、bit 順の両方の形はまだ組まない。
            *why = "bit order follows a byte order decided at run time or by the target";
            return std::nullopt;
        }
        RoutedBitGroup g;
        g.lsb = o->lsb;
        g.max_bytes = all.bits / 8;
        g.dynamic = dynamic;
        for (auto& [_, f] : by_place) {
            auto end = f.offset + f.bits;
            // 読む前: 手前の field が offset まで読ませているので、その続きから end まで。
            f.fetch_from = (f.offset + 7) / 8;
            f.fetch_to = (end + 7) / 8;
            // 書いた後: offset の手前までのバイトは前の field で書き終わっている。
            f.flush_from = f.offset / 8;
            f.flush_to = end / 8;
            if (end - f.offset / 8 * 8 > 64) {
                *why = "a field spans more than 8 bytes";
                return std::nullopt;
            }
            g.fields.push_back(f);
        }
        std::ranges::sort(g.fields, [](auto& l, auto& r) {
            return l.offset != r.offset ? l.offset < r.offset : l.field.id() < r.field.id();
        });
        return g;
    }

    namespace {
        // field が乗っているバイト [first, first + n) と、その n バイトを 1 つの
        // 整数に見たときの field の下端の位置。
        struct Span {
            std::size_t first = 0;
            std::size_t n = 0;
            std::size_t shift = 0;
        };

        Span span_of(const RoutedBitGroup& g, const RoutedBitField& f) {
            Span s;
            s.first = f.offset / 8;
            auto last = (f.offset + f.bits - 1) / 8;
            s.n = last - s.first + 1;
            auto in_byte = f.offset % 8;
            // msb: n バイトをビッグで読んだ整数の上から in_byte 進んだところが
            // field の上端。lsb: リトルで読んだ整数の下から in_byte 進んだところが
            // field の下端。
            s.shift = g.lsb ? in_byte : s.n * 8 - in_byte - f.bits;
            return s;
        }

        Node<Expr> at_byte(Builder& b, Node<Expr> offset, std::size_t k) {
            if (!offset) {
                return b.lit(k);
            }
            if (k == 0) {
                return offset;
            }
            return b.bin(BinaryOp::add, offset, b.lit(k), b.int_type(64));
        }
    }  // namespace

    Node<Body> lower_routed_bit_decode(Context& c, const RoutedBitGroup& g, std::size_t index, Node<Expr> target,
                                       Node<Expr> bytes, Node<Expr> offset) {
        auto& a = c.a;
        if (index >= g.fields.size() || !target) {
            return nullref;
        }
        auto& f = g.fields[index];
        const char* why = nullptr;
        auto m = member_of(c, f, &why);
        if (!m) {
            return nullref;
        }
        auto sp = span_of(g, f);
        Builder b{a, f.field.ref(a).loc()};
        auto raw = b.int_type(sp.n * 8);
        auto whole = combine_int(c, bytes, at_byte(b, offset, sp.first), raw, g.lsb ? Endian::little : Endian::big);
        if (!whole) {
            return nullref;
        }
        Node<Expr> part = whole;
        if (sp.shift) {
            part = b.bin(BinaryOp::right_logical_shift, b.paren(part), b.lit(sp.shift), raw);
        }
        part = b.bin(BinaryOp::bit_and, part, b.lit(mask_of(f.bits)), raw);
        target = element_target(c, b, *m, target);
        if (!target && !m->expected) {
            return b.body();
        }
        auto stored = store_member(b, *m, target, to_member(b, *m, part, raw));
        if (!stored) {
            return nullref;
        }
        auto body = b.body(stored);
        return add_expected_check(c, target, body, m->expected, true);
    }

    Node<Body> lower_routed_bit_encode(Context& c, const RoutedBitGroup& g, std::size_t index, Node<Expr> target,
                                       Node<Expr> bytes, Node<Expr> offset) {
        auto& a = c.a;
        if (index >= g.fields.size()) {
            return nullref;
        }
        auto& f = g.fields[index];
        const char* why = nullptr;
        auto m = member_of(c, f, &why);
        if (!m) {
            return nullref;
        }
        Builder b{a, f.field.ref(a).loc()};
        target = element_target(c, b, *m, target);
        Node<Expr> v = target ? target : m->expected;
        if (!v) {
            return b.body();  // 書き先も期待値も無い = 0 のまま
        }
        auto sp = span_of(g, f);
        auto raw = b.int_type(sp.n * 8);
        std::vector<Node<Statement>> defs;
        Node<Expr> part = from_member(b, *m, v, !target, raw, defs);
        if (sp.shift) {
            part = b.bin(BinaryOp::left_logical_shift, part, b.lit(sp.shift), raw);
        }
        auto def = b.define(member_name("bits", *m), part);
        if (!def) {
            return nullref;
        }
        auto body = b.body(def);
        auto& stmts = body.ref(a)->statements;
        stmts.insert(stmts.begin(), defs.begin(), defs.end());
        auto value = b.ref(def.ref(a)->name.ref(a)->identifier, raw);
        auto u8 = b.int_type(8);
        for (std::size_t j = 0; j < sp.n; j++) {
            // msb はビッグ (先頭のバイトが上位)、lsb はリトル。
            auto byte_shift = g.lsb ? j * 8 : (sp.n - 1 - j) * 8;
            Node<Expr> piece = value;
            if (byte_shift) {
                piece = b.bin(BinaryOp::right_logical_shift, piece, b.lit(byte_shift), raw);
            }
            auto slot = b.index(bytes, at_byte(b, offset, sp.first + j), u8);
            stmts.push_back(b.assign(slot, b.bin(BinaryOp::bit_or, slot, b.cast(u8, piece), u8)));
        }
        if (target && m->expected) {
            return add_expected_check(c, target, body, m->expected, false);
        }
        return body;
    }

    const BitPlace* BitLayout::find(Node<Field> f) const {
        auto it = places.find(f.id());
        return it == places.end() ? nullptr : &it->second;
    }

    bool BitLayout::complete() const {
        return std::ranges::none_of(places, [](auto& kv) { return kv.second.kind == BitPlace::Kind::refused; });
    }

    namespace {

        const char* close_reason(BitGroup::Close how) {
            switch (how) {
                case BitGroup::Close::flat:
                    return "flat";
                case BitGroup::Close::branch:
                    return "branch before the group closes";
                case BitGroup::Close::other_statement:
                    return "statement that reads or writes before the group closes";
                case BitGroup::Close::variable_width:
                    return "variable-width field before the group closes";
                case BitGroup::Close::body_end:
                    return "body ends before the group closes";
            }
            return "?";
        }

        // `config.type = ul32` のように順を綴った型と、input.endian の両方がある。
        const char* two_orders_refusal(Context& c, Node<Format> fmt, const WordFormat& word) {
            if (!word.type || word.type.ref(c.a)->endian == Endian::unspec) {
                return nullptr;
            }
            bool both = false;
            visit_all(c.a, fmt.ref(c.a)->body, [&](NodeAny n) {
                if (n.as_any<Format>()) {
                    return false;
                }
                auto order = n.as_any<SpecifyOrder>();
                both = both || (order && order.ref(c.a)->name == "input.endian");
                return !both;
            });
            return both ? "config.type and input.endian both give a byte order; remove input.endian, or write config.type without a byte order (u32)" : nullptr;
        }

        // config.type を当てられない format の field を 1 つずつ読むと、書かれた順に従えないなら
        // その理由。従えるなら null。1 バイトなら順は 1 つしか無い。
        const char* one_by_one_refusal(Context& c, Node<Format> fmt, const WordFormat& word) {
            if (!word.type || word.type.ref(c.a)->bit_size <= 8) {
                return nullptr;
            }
            auto written = word.type.ref(c.a)->endian;
            const char* why = nullptr;
            visit_all(c.a, fmt.ref(c.a)->body, [&](NodeAny n) {
                if (why || n.as_any<Format>()) {
                    return false;
                }
                auto f = n.as_any<Field>();
                auto* fe = f ? c.tables.table<FieldEndian>().get(f) : nullptr;
                if (!fe) {
                    return true;
                }
                if (written != Endian::unspec && (fe->dynamic || fe->endian != written)) {
                    why = "config.type cannot be applied, and the fields read one by one would not follow the byte order of config.type";
                }
                else if (fe->bit_order_dynamic ||
                         (fe->bit_order != BitOrder::unspec &&
                          (fe->dynamic || fe->endian != (fe->bit_order == BitOrder::lsb ? Endian::little : Endian::big)))) {
                    why = "config.type cannot be applied, and the fields read one by one would not follow both input.endian and input.bit_order";
                }
                return !why;
            });
            return why;
        }

        struct LayoutWalk {
            Context& c;
            BitLayout& out;

            // config.type の format: 全部の field で 1 つの群。
            void place_word(const WordFormat& word) {
                BitGroup g{.fields = word.fields, .word = word.type};
                for (auto f : g.fields) {
                    g.bits += fixed_bits(c, f).value_or(0);
                }
                const char* why = nullptr;
                if (g.bits != word.type.ref(c.a)->bit_size) {
                    why = "the bits of the fields do not add up to the width of config.type";
                }
                else if (g.bits % 8 != 0) {
                    why = "config.type is not a whole number of bytes";
                }
                else {
                    why = bit_group_refusal(c, g);
                }
                for (std::size_t m = 0; m < g.fields.size(); m++) {
                    if (why) {
                        refuse(g.fields[m], why);
                        continue;
                    }
                    out.places.try_emplace(g.fields[m].id(), BitPlace{.kind = BitPlace::Kind::flat, .group = 0, .member = m});
                }
                if (!why) {
                    out.flat.push_back(std::move(g));
                }
            }

            void refuse(Node<Field> f, const char* why) {
                out.places.try_emplace(f.id(), BitPlace{.kind = BitPlace::Kind::refused, .why = why});
            }

            void add_routed(RoutedBitGroup g) {
                auto index = out.routed.size();
                for (std::size_t m = 0; m < g.fields.size(); m++) {
                    out.places.try_emplace(g.fields[m].field.id(),
                                           BitPlace{.kind = BitPlace::Kind::routed, .group = index, .member = m});
                }
                out.routed.push_back(std::move(g));
            }

            // statements[i] から群を作って載せる。後ろの位置が分からなくなったら
            // その理由を返す。
            const char* place_from(Node<Body> body, std::size_t i) {
                auto [g, _] = scan_group(c, body, i);
                if (g.close == BitGroup::Close::flat) {
                    if (g.bits > 64) {
                        // 1 つの整数に入らない平らな群は、経路 1 本の分岐を跨ぐ群として
                        // 組む (field ごとに載るバイトの範囲と shift を持つ)。断るのは
                        // 1 つの field が 8 バイトを跨ぐときなど。
                        const char* why = nullptr;
                        if (auto r = routed_bit_group(c, body, i, &why)) {
                            add_routed(std::move(*r));
                            return nullptr;
                        }
                        for (auto f : g.fields) {
                            refuse(f, why);
                        }
                        return nullptr;  // 閉じてはいる
                    }
                    if (auto why = bit_group_refusal(c, g)) {
                        for (auto f : g.fields) {
                            refuse(f, why);
                        }
                        return nullptr;  // 閉じてはいる
                    }
                    auto index = out.flat.size();
                    for (std::size_t m = 0; m < g.fields.size(); m++) {
                        out.places.try_emplace(g.fields[m].id(),
                                               BitPlace{.kind = BitPlace::Kind::flat, .group = index, .member = m});
                    }
                    out.flat.push_back(std::move(g));
                    return nullptr;
                }
                if (g.close != BitGroup::Close::branch) {
                    for (auto f : g.fields) {
                        refuse(f, close_reason(g.close));
                    }
                    return lost_after_open;
                }
                const char* why = nullptr;
                if (auto r = routed_bit_group(c, body, i, &why)) {
                    add_routed(std::move(*r));
                    return nullptr;
                }
                for (auto& route : bit_routes(c, body, i)) {
                    for (auto f : route.fields) {
                        refuse(f, why);
                    }
                }
                // どの経路も閉じていても、閉じた後に群の field を読み直す経路が
                // あれば後ろの位置は経路で変わる。組めなければ一律に分からない
                // 側に置く。
                return "position unknown: an earlier group across a branch was refused";
            }

            // body を歩く。lost は入るときに位置が分からなくなっている理由
            // (バイト境界にいるなら null)。出るときの同じものを返す。
            const char* walk(Node<Body> body, const char* lost) {
                if (!body) {
                    return lost;
                }
                auto& a = c.a;
                auto& stmts = body.ref(a)->statements;
                for (std::size_t i = 0; i < stmts.size(); i++) {
                    auto s = stmts[i];
                    if (auto fld = s.as<Field>()) {
                        if (out.places.contains(fld.id())) {
                            continue;  // 手前で始まった群の一員
                        }
                        if (lost) {
                            refuse(fld, lost);
                            continue;
                        }
                        if (starts_group(c, s)) {
                            lost = place_from(body, i);
                        }
                        continue;
                    }
                    if (auto cond = s.as_any<ConditionalExpr>()) {
                        auto arms = [&] {
                            const char* after = lost;
                            for (auto& blk : cond.ref(a)->blocks) {
                                auto r = walk(blk.ref(a)->body, lost);
                                if (!after) {
                                    after = r;
                                }
                            }
                            return after;
                        };
                        auto saved = out;
                        auto after = arms();
                        if (!lost && after) {
                            // 腕の中で始まった群が、腕の中では閉じない。分岐から始めて組めるなら組む。
                            const char* why = nullptr;
                            if (auto r = routed_bit_group(c, body, i, &why)) {
                                out = std::move(saved);
                                r->opens_in = cond;
                                add_routed(std::move(*r));
                                after = arms();
                            }
                        }
                        lost = after;
                        continue;
                    }
                    if (s.as_any<Loop>() || s.as_any<RangeLoop>()) {
                        // 回るたびに Body の頭から読むので、終わりでバイト境界に
                        // 戻っていないと 2 周目から位置が分からない。
                        auto r = walk(s.as_any<BodyStatement>().ref(a)->body, lost);
                        if (!lost) {
                            lost = r;
                        }
                        continue;
                    }
                }
                return lost;
            }
        };
    }  // namespace

    BitLayout bit_layout(Context& c, Node<Format> fmt) {
        BitLayout out;
        if (!fmt) {
            return out;
        }
        LayoutWalk w{c, out};
        auto word = word_format(c, fmt);
        auto why = word ? two_orders_refusal(c, fmt, *word) : nullptr;
        if (!why && word && word->not_applied.empty()) {
            w.place_word(*word);
            return out;
        }
        if (!why && word) {
            why = one_by_one_refusal(c, fmt, *word);
        }
        if (why) {
            visit_all(c.a, fmt.ref(c.a)->body, [&](NodeAny n) {
                if (n.as_any<Format>()) {
                    return false;
                }
                if (auto f = n.as_any<Field>()) {
                    w.refuse(f, why);
                }
                return true;
            });
            return out;
        }
        w.walk(fmt.ref(c.a)->body, nullptr);
        return out;
    }

    std::optional<WordFormat> word_format(Context& c, Node<Format> fmt) {
        auto& a = c.a;
        auto body = fmt ? fmt.ref(a)->body : Node<Body>{};
        if (!body) {
            return std::nullopt;
        }
        std::optional<WordFormat> out;
        std::vector<Node<Field>> body_fields;
        std::string why;
        auto because = [&](std::string reason) {
            if (why.empty()) {
                why = std::move(reason);
            }
        };
        for (auto& s : body.ref(a)->statements) {
            if (auto meta = s.as_any<Metadata>()) {
                if (meta.ref(a)->name != "config.type") {
                    continue;
                }
                out.emplace();
                auto args = meta.ref(a)->arguments;
                auto value = args && args.ref(a)->arguments.size() == 1 ? args.ref(a)->arguments[0].ref(a)->value : Node<Expr>{};
                auto lit = value.as_any<TypeLiteral>();
                out->type = lit ? strip_wrappers(a, lit.ref(a)->literal).as_any<IntType>() : Node<IntType>{};
                continue;
            }
            auto f = s.as_any<Field>();
            if (!f) {
                if (!is_transparent(c, s)) {
                    because(std::format("it has a statement of the kind {}", to_string(s.type())));
                }
                continue;
            }
            if (!is_layout_field(a, f)) {
                continue;
            }
            auto name = name_of(a, f);
            auto type = strip_wrappers(a, f.ref(a)->type);
            if (auto e = type.as_any<EnumType>()) {
                auto base = e.ref(a)->base;
                type = base ? strip_wrappers(a, base.ref(a)->base_type) : Node<Type>{};
            }
            if (!type.as_any<IntType>()) {
                because(std::format("field {} is not an integer of a fixed size", name.empty() ? "(no name)" : name));
            }
            else if (field_args(a, f).named) {
                because(std::format("field {} has arguments other than its values", name.empty() ? "(no name)" : name));
            }
            if (why.empty()) {
                body_fields.push_back(f);
            }
        }
        if (!out) {
            return std::nullopt;
        }
        if (!out->type) {
            why = "config.type is not an integer of a fixed size";
        }
        else if (out->type.ref(a)->bit_size > 64) {
            why = std::format("config.type has {} bits; up to 64 are supported", out->type.ref(a)->bit_size);
        }
        else if (body_fields.empty()) {
            because("it has no field");
        }
        out->fields = std::move(body_fields);
        out->not_applied = std::move(why);
        return out;
    }

    std::string word_format_note(Context& c, Node<Format> fmt) {
        auto word = word_format(c, fmt);
        if (!word || word->not_applied.empty()) {
            return {};
        }
        auto order = word->type ? word->type.ref(c.a)->endian : Endian::unspec;
        return std::format("config.type of {} is not applied, the fields are read one by one{}: {}", name_of(c.a, fmt),
                           order == Endian::little ? " in little endian" : order == Endian::big ? " in big endian" : "", word->not_applied);
    }

    std::vector<BitGroupMember> nested_bit_members(Context& c, Node<Field> f) {
        const char* why = nullptr;
        std::vector<BitGroupMember> out;
        for (auto& m : field_members(c, f, &why)) {
            if (m.path.empty()) {
                return {};
            }
            out.push_back(BitGroupMember{.field = m.field, .path = m.path, .ordinal = m.ordinal, .type = m.type, .is_enum = m.is_enum, .is_signed = m.is_signed, .bits = m.bits, .mask = mask_of(m.bits), .expected = m.expected});
        }
        return out;
    }

    std::optional<std::size_t> bits_without_codec(Context& c, Node<Format> fmt) {
        if (!fmt) {
            return std::nullopt;
        }
        for (auto& s : fmt.ref(c.a)->body.ref(c.a)->statements) {
            if (auto f = s.as_any<Field>(); f && !fixed_bits(c, f)) {
                return std::nullopt;
            }
        }
        const char* why = nullptr;
        std::size_t bits = 0;
        for (auto& m : format_members(c, fmt, &why)) {
            bits += m.bits;
        }
        return bits % 8 ? std::optional(bits) : std::nullopt;
    }

    std::string no_codec_message(std::string_view name, std::size_t bits) {
        return std::format("{} is {} bit{} wide, so it cannot be read or written on its own", name, bits, bits == 1 ? "" : "s");
    }

    Node<Expr> nested_bit_ref(Context& c, std::span<const BitStep> path, Node<Expr> base) {
        auto& a = c.a;
        if (!base || path.empty() || name_of(a, path.back().field).empty()) {
            return nullref;
        }
        for (std::size_t i = 0; i < path.size(); i++) {
            auto& step = path[i];
            auto loc = step.field.ref(a).loc();
            if (i > 0) {
                auto id = a.make<Ident>(loc);
                id->identifier = std::string(name_of(a, step.field));
                c.tables.table<Resolution>().set(id, Resolution{.target = step.field});
                auto ma = a.make<MemberAccess>(loc);
                ma->base = base;
                ma->member = id;
                ma->type = step.field.ref(a)->type;
                base = ma;
            }
            Builder b{a, loc};
            auto type = step.field.ref(a)->type;
            for (auto n : step.at) {
                type = strip_wrappers(a, type).as_any<ArrayType>().ref(a)->element_type;
                base = b.index(base, b.lit(n), type);
            }
        }
        return base;
    }

    std::optional<BitGroupShape> bit_group_shape(Context& c, const BitGroup& g, const char** why) {
        Order order;
        auto ms = members_of(c, g, why, &order);
        if (ms.empty()) {
            return std::nullopt;
        }
        BitGroupShape s{.bytes = checked_bits(g) / 8, .byte_order = order.byte, .lsb = order.lsb, .follows_byte_order = order.follow};
        for (auto& m : ms) {
            s.members.push_back(BitGroupMember{.field = m.field,
                                               .element = m.element,
                                               .path = m.path,
                                               .ordinal = m.ordinal,
                                               .type = m.type,
                                               .is_enum = m.is_enum,
                                               .is_signed = m.is_signed,
                                               .bits = m.bits,
                                               .shift = m.shift,
                                               .mask = mask_of(m.bits),
                                               .expected = m.expected});
        }
        return s;
    }

    std::optional<RoutedSpan> routed_span(Context& c, const RoutedBitGroup& g, std::size_t index) {
        if (index >= g.fields.size()) {
            return std::nullopt;
        }
        auto& f = g.fields[index];
        const char* why = nullptr;
        auto m = member_of(c, f, &why);
        if (!m) {
            return std::nullopt;
        }
        auto sp = span_of(g, f);
        return RoutedSpan{.first = sp.first,
                          .n = sp.n,
                          .shift = sp.shift,
                          .mask = mask_of(f.bits),
                          .member = BitGroupMember{.field = m->field,
                                                   .element = m->element,
                                                   .path = m->path,
                                                   .ordinal = m->ordinal,
                                                   .type = m->type,
                                                   .is_enum = m->is_enum,
                                                   .is_signed = m->is_signed,
                                                   .bits = m->bits,
                                                   .shift = sp.shift,
                                                   .mask = mask_of(f.bits),
                                                   .expected = m->expected}};
    }

    BitRefusal bit_refusal_kind(const char* why) {
        if (!why) {
            return BitRefusal::not_yet;
        }
        std::string_view w = why;
        // 平らな群が閉じない理由 (close_reason) と、経路が揃わない・その後ろの位置が
        // 分からないもの。どれも bit 単位の IO でしか読み書きできない。
        for (auto k : {close_reason(BitGroup::Close::body_end), close_reason(BitGroup::Close::other_statement),
                       close_reason(BitGroup::Close::variable_width), route_not_aligned, lost_after_open}) {
            if (w == k) {
                return BitRefusal::not_byte_io;
            }
        }
        return BitRefusal::not_yet;
    }

    std::string bit_refusal_message(const char* why) {
        auto kind = bit_refusal_kind(why) == BitRefusal::not_byte_io ? "not expressible with byte-level IO" : "not supported yet";
        return std::format("bit group {}: {}", kind, why ? why : "refused");
    }

}  // namespace brgen::nast::lowering
