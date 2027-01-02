/*license*/
// Go のバックエンド。
//
//   ./nast2go -i input.bgn            標準出力へ
//   ./nast2go input1.bgn input2.bgn   まとめて (--survey と併用)
//
// 公開 API は ebm2go と同じ形 (unictest の Go の runner がそのまま使える):
//
//   DecodeSlice(buf []byte, off *int) error    スライスから。[]byte の field は切り出すだけ (コピーしない)
//   Read(r io.Reader) error                    reader から
//   Append(out []byte) ([]byte, error)         out に足す
//   EncodedSize() (int, error)                 書かずに、確保もせずにバイト数を数える
//   Decode / Encode / Write                    上の 3 つの薄いラッパ
//
// 本体は 1 つ (backend/codec.hpp の Walker が format の Body を歩く) で、
// 入出力の口ごとに展開する。口ごとに本体を物理的に複製するのは、1 つの本体を
// 口の分岐で共有すると、interface に渡すバッファがエスケープ解析で
// スライスの口までヒープに逃がしてしまうため (2026-11-17 に udp で測った)。
//
// 読み書きの形は lowering から選ぶ:
//   1/2/4/8 バイトの整数   scalar_shape のデータ → binary.BigEndian / LittleEndian / NativeEndian
//   それ以外の幅            lower_field_* の文 (combine_int / split_int) — Walker の既定
//   []byte                  スライスの切り出し / append
//   それ以外の配列          lower_field_* の文 (要素のループ) — Walker の既定
//   平らなビット群          bit_group_shape のデータ → 1 つの整数を読んで shift / mask
//   分岐を跨ぐビット群      lower_routed_bit_* の文 — Walker の既定
//
// 組めない format は飛ばし、それを使う format も落とす。
#include "../../backend/codec.hpp"
#include "../../backend/names.hpp"
#include "../../backend/entry.hpp"
#include "../../backend/function.hpp"
#include "../../backend/precedence.hpp"
#include "../../bind/typer.hpp"
#include "../../backend/union_mode.hpp"
#include "../../backend/range_check.hpp"
#include "../../lowering/endian_variable.hpp"
#include "../../lowering/union_shape.hpp"
#include "../../lowering/available.hpp"
#include "../../lowering/enum_defined.hpp"
#include "../../lowering/implicit_int.hpp"
#include "../../lowering/predicate.hpp"

#include <fnet/util/base64.h>
#include "../../parse/unparse.h"

#include <bit>
#include <format>
#include <functional>
#include <map>
#include <set>

using namespace brgen::nast;
using namespace brgen::nast::backend;

// 値の無い expected 用の MAYBE (backend/common.hpp の MAYBE と同じ形)。
#define MAYBE_VOID(x, v)                                                 \
    auto x##_nast_maybe = (v);                                           \
    if (!x##_nast_maybe) {                                               \
        return brgen::nast::unexpect(std::move(x##_nast_maybe.error())); \
    }

struct GoConfig {
    static constexpr auto lang_name = "go";
    static constexpr auto file_extension = ".go";

    std::string_view package = "main";
    // 言語内テスト (backend/entry.hpp の HasTestOutput)。
    std::string_view test_output;
    std::string_view input_path;
    std::string test_text;
    // 分岐の中の field の持ち方の既定 (.bgn の config.go.union が勝つ)。
    std::string_view union_mode = "interface";
    bool no_encode_range_check = false;
    bool no_peek_check = false;
    bool no_terminator_check = false;
    bool no_literal_check = false;
    bool native_float_cast = false;

    void bind(futils::cmdline::option::Context& ctx) {
        ctx.VarString<true>(&package, "package", "package name of the generated file", "NAME");
        ctx.VarString<true>(&union_mode, "union", "how to hold the fields inside a branch when config.go.union does not say: interface or noheap", "MODE");
        ctx.VarBool(&no_encode_range_check, "no-encode-range-check", "do not check that an integer fits its field before encode writes it (faster; a value that does not fit loses its upper bits) when config.go.no_encode_range_check does not say");
        ctx.VarBool(&no_peek_check, "no-peek-check", "do not check that the value of a field with (input.peek = true) is the one that encode writes next (faster; such an object encodes into bytes that decode to another one). config.<lang>.no_peek_check in the .bgn comes first");
        ctx.VarBool(&no_terminator_check, "no-terminator-check", "do not check that an array that ends at a string does not have that string in it before encode writes it (faster; such an object encodes into bytes that decode to another one). config.<lang>.no_terminator_check in the .bgn comes first");
        ctx.VarBool(&no_literal_check, "no-literal-check", "do not check that the value of a field that is a string of the .bgn is that string or not set when encode writes it (encode writes the string of the .bgn whatever the value is). config.<lang>.no_literal_check in the .bgn comes first");
        ctx.VarBool(&native_float_cast, "native-float-cast", "convert with f32(x) and f16(x) the way the language does (faster; a finite value that is too large gives an infinity and does not fail, and f16(x) is only rounded to f32) when config.go.native_float_cast does not say");
        ctx.VarString<true>(&test_output, "test-output", "also write the test blocks of the input as a Go test (name it *_test.go)", "FILE");
    }

    IndentStyle indent_style() {
        return IndentStyle::tab();
    }
};

namespace {

    // --- 名前 --------------------------------------------------------------

    // 公開の名前 (src_port -> SrcPort)。ebm2go と同じ綴り。
    std::string camel(std::string_view raw) {
        auto out = camel_case(raw);
        return out.empty() ? "X" : out;
    }

    // format / enum / state の型の名前。大文字で始まるものは Go の公開名としてそのまま使えるので、
    // 書かれたとおりに出す (IMAGE_FILE_HEADER)。小文字で始まるものは camel。
    std::string decl_name(std::string_view raw) {
        auto name = ascii_identifier(raw);
        return !name.empty() && std::isupper(static_cast<unsigned char>(name[0])) ? name : camel(raw);
    }

    const LocalNames::Set& reserved_names() {
        static const LocalNames::Set reserved = {
            "break", "case", "chan", "const", "continue", "default", "defer", "else", "fallthrough", "for",
            "func", "go", "goto", "if", "import", "interface", "map", "package", "range", "return",
            "select", "struct", "switch", "type", "var", "len", "cap", "make", "new", "append", "copy",
            "string", "byte", "int", "uint", "error", "true", "false", "nil", "t", "r", "w", "buf", "off",
            "out", "err"};
        return reserved;
    }

    // Go の組み込みの名前と、生成物が import するパッケージ (Module の import の一覧と揃える)。
    const LocalNames::Set& predeclared_names() {
        static const LocalNames::Set predeclared = {
            "any", "bool", "byte", "comparable", "complex64", "complex128", "error", "float32", "float64",
            "int", "int8", "int16", "int32", "int64", "rune", "string", "uint", "uint8", "uint16", "uint32",
            "uint64", "uintptr", "true", "false", "iota", "nil", "append", "cap", "clear", "close", "complex",
            "copy", "delete", "imag", "len", "make", "max", "min", "new", "panic", "print", "println", "real",
            "recover",
            "bytes", "binary", "errors", "fmt", "io", "math"};
        return predeclared;
    }

    // 合成した局所変数が避ける名前。最後の組は、本体の中で固定の綴りで宣言する変数。
    const LocalNames::Set& fixed_names() {
        static const LocalNames::Set names = [] {
            LocalNames::Set out = {"_", "b", "k", "lr", "old", "rest", "want"};
            out.insert(reserved_names().begin(), reserved_names().end());
            out.insert(predeclared_names().begin(), predeclared_names().end());
            return out;
        }();
        return names;
    }

    // 利用者の書いた局所変数と定数の名前。Go の予約語、組み込み、import するパッケージ、
    // 生成した関数の引数の名前を避ける (`errors := input.get()` が errors.New を隠さないように)。
    // 合成した変数の名前も含めて決めるのは LocalNames で、本体を綴る所はそちらに聞く。
    std::string local_name(std::string_view raw) {
        auto name = ascii_identifier(raw);
        auto base = trim_underscores(name);
        return reserved_names().contains(base) || predeclared_names().contains(base) ? name + "_" : name;
    }

    // struct の field の Go での名前。生成する method と重なるものだけ `_` を足す
    // (Go では field と method の同名はコンパイルエラーになる)。
    std::string field_name(std::string_view raw) {
        static const std::set<std::string_view> methods = {
            "DecodeSlice", "Read", "Append", "EncodedSize", "Decode", "Encode", "Write", "Variant"};
        auto name = camel(raw);
        return methods.contains(name) ? name + "_" : name;
    }

    std::string go_string(std::string_view s) {
        std::string out = "\"";
        for (auto ch : s) {
            if (ch == '"' || ch == '\\') {
                out += '\\';
            }
            if (ch == '\n') {
                out += "\\n";
                continue;
            }
            out += ch;
        }
        out += '"';
        return out;
    }

    // 検査に落ちたときのエラー。
    std::string assert_error(std::string_view what) {
        return std::format("errors.New({})", go_string("assertion failed: " + std::string(what)));
    }

    // バイト列を Go の文字列リテラルに。印字できない字は \xNN で逃がす。
    std::string go_bytes(std::string_view s) {
        std::string out = "\"";
        for (auto ch : s) {
            auto u = static_cast<unsigned char>(ch);
            if (u >= 0x20 && u < 0x7f && ch != '"' && ch != '\\') {
                out += ch;
                continue;
            }
            out += std::format("\\x{:02x}", u);
        }
        out += '"';
        return out;
    }

    // --- 型 ----------------------------------------------------------------

    std::size_t int_bits_of(std::string_view go) {
        auto p = go.find_first_of("0123456789");
        std::size_t n = 0;
        for (auto c : go.substr(p == std::string_view::npos ? go.size() : p)) {
            n = n * 10 + (c - '0');
        }
        return n;
    }

    bool is_go_int(std::string_view go) {
        return go.starts_with("uint") || go.starts_with("int");
    }

    // 式の Go の型。型の無いリテラルは空、分からなければ unknown_type。
    constexpr std::string_view unknown_type = "?";

    bool known(std::string_view t) {
        return !t.empty() && t != unknown_type;
    }

    std::string wider(std::string_view l, std::string_view r) {
        if (!is_go_int(l) || !is_go_int(r)) {
            return std::string(l);
        }
        auto bits = std::max(int_bits_of(l), int_bits_of(r));
        bool sign = l.starts_with("int") || r.starts_with("int");
        return std::format("{}int{}", sign ? "" : "u", bits);
    }

    // 符号の違う整数を、値で比べる。型をそろえて比べると、-1 と u8 の 255 が等しくなる。
    // have が空の側は型の無い定数で、その値が value。同じ型にそろえてよければ空を返す。
    std::string compare_by_value(std::string_view l, std::string_view lt, std::optional<ConstInt> lv, std::string_view op,
                                 std::string_view r, std::string_view rt, std::optional<ConstInt> rv) {
        struct Side {
            bool sign = false;
            size_t bits = 0;  // 値を持てる整数の幅
        };
        auto side = [](std::string_view t, const std::optional<ConstInt>& v) -> std::optional<Side> {
            if (!t.empty()) {
                return is_go_int(t) ? std::optional(Side{t.starts_with("int"), size_t(int_bits_of(t))}) : std::nullopt;
            }
            if (!v) {
                return std::nullopt;
            }
            size_t bits = v->negative ? std::bit_width(v->magnitude - 1) + 1 : std::bit_width(v->magnitude);
            return bits <= 64 ? std::optional(Side{v->negative, bits}) : std::nullopt;
        };
        auto ls = side(lt, lv);
        auto rs = side(rt, rv);
        if (!ls || !rs) {
            return {};
        }
        if (lt.empty() || rt.empty()) {
            // 定数が相手の型に入るなら、そのまま比べられる。
            auto& c = lt.empty() ? *ls : *rs;
            auto& t = lt.empty() ? *rs : *ls;
            if (c.sign ? t.sign && c.bits <= t.bits : c.bits <= t.bits - (t.sign ? 1 : 0)) {
                return {};
            }
        }
        else if (ls->sign == rs->sign) {
            return {};
        }
        auto fits = [&](const Side& x) { return x.sign || x.bits < 64; };
        auto as = [](std::string_view text, std::string_view t, std::string_view to) {
            return t == to || t.empty() ? std::string(text) : std::format("{}({})", to, text);
        };
        if (fits(*ls) && fits(*rs)) {
            auto need = [](const Side& x) { return x.bits + (x.sign ? 0 : 1); };
            auto to = std::format("int{}", std::bit_ceil(std::max({need(*ls), need(*rs), size_t(8)})));
            return std::format("{} {} {}", as(l, lt, to), op, as(r, rt, to));
        }
        if (ls->sign == rs->sign) {
            return std::format("{} {} {}", as(l, lt, "uint64"), op, as(r, rt, "uint64"));
        }
        // 片方が 64 bit の符号なし。両方を持てる型は無いので、負かどうかを先に見る。
        auto less = op.starts_with("<") || op == "!=";
        auto greater = op.starts_with(">") || op == "!=";
        auto name = [](const Side& x) { return x.sign ? "int64" : "uint64"; };
        bool negative_holds = ls->sign ? less : greater;
        return std::format("func(l {}, r {}) bool {{ return {} {} {} }}({}, {})", name(*ls), name(*rs),
                           std::format("{} {} 0", ls->sign ? "l" : "r", negative_holds ? "<" : ">="), negative_holds ? "||" : "&&",
                           ls->sign ? std::format("uint64(l) {} r", op) : std::format("l {} uint64(r)", op), as(l, lt, name(*ls)), as(r, rt, name(*rs)));
    }

    // 配列かスライスの型の、要素の型。それ以外は空。
    std::string_view array_elem(std::string_view t) {
        auto p = t.find(']');
        return t.starts_with("[") && p != std::string_view::npos ? t.substr(p + 1) : std::string_view{};
    }

    // 型の無いリテラル (have が空) はそのまま。型が分からないものは want に
    // 包む (同じ型なら何も起きない)。
    std::string convert(std::string_view text, std::string_view have, std::string_view want) {
        if (!known(want) || have.empty() || have == want) {
            return std::string(text);
        }
        return std::format("{}({})", want, text);
    }

    bool is_compare(BinaryOp op) {
        switch (op) {
            case BinaryOp::equal:
            case BinaryOp::not_equal:
            case BinaryOp::less:
            case BinaryOp::less_or_eq:
            case BinaryOp::grater:
            case BinaryOp::grater_or_eq:
                return true;
            default:
                return false;
        }
    }

    // 入出力の口。本体はこの 4 つに展開する。
    enum class Mode : std::uint8_t {
        slice,   // DecodeSlice(buf []byte, off *int) error
        reader,  // Read(r io.Reader) error
        append,  // Append(out []byte) ([]byte, error)
        // encodedSize(out int) (int, error)。append と同じ形で、[]byte の代わりに
        // ここまでのバイト数を受けて返す (EncodedSize の本体)。
        count,
    };

    // --- 式と文 ------------------------------------------------------------
    //
    // lowering が組んだ nast のノード (と .bgn に書かれた式) を Go に綴る。
    // Go は暗黙の型変換が無いので、型の違う演算と代入には変換を挟む。

    // 整数か enum の型の、幅と符号。それ以外は空。
    Node<IntType> int_type_of(Arena& a, Node<Type> t) {
        t = t ? strip_wrappers(a, t) : t;
        if (auto en = t.as_any<EnumType>()) {
            auto base = en.ref(a)->base.ref(a)->base_type;
            t = base ? strip_wrappers(a, base) : Node<Type>{};
        }
        return t.as_any<IntType>();
    }

    // value の値がどれも型 to に収まるか。
    bool fits(Arena& a, SideTables& tables, Node<Expr> value, Node<IntType> to) {
        auto bits = to.ref(a)->bit_size;
        bool sign = to.ref(a)->is_signed;
        if (auto n = const_int(a, tables, value)) {
            return wrap_const(*n, bits, sign) == *n;
        }
        value = strip_paren(a, value);
        if (auto bin = value.as_any<Binary>(); bin && !sign && bin.ref(a)->op == BinaryOp::bit_and) {
            auto mask = const_uint(a, tables, bin.ref(a)->right);  // `(x >> 4) & 15`
            if (mask && bits < 64 && *mask >> bits == 0) {
                return true;
            }
        }
        if (auto bin = value.as_any<Binary>(); bin && sign && bin.ref(a)->op == BinaryOp::sub) {
            // lowering が組む符号拡張 `(x ^ h) - h` (h は符号のビット)。
            auto h = const_uint(a, tables, bin.ref(a)->right);
            auto x = strip_paren(a, bin.ref(a)->left).as_any<Binary>();
            if (h && *h == std::uint64_t(1) << (bits - 1) && x && x.ref(a)->op == BinaryOp::bit_xor &&
                const_uint(a, tables, x.ref(a)->right) == h) {
                return true;
            }
        }
        auto from = int_type_of(a, value.ref(a)->type);
        if (!from) {
            return false;
        }
        auto have = from.ref(a)->bit_size;
        return from.ref(a)->is_signed ? sign && have <= bits : have + (sign ? 1 : 0) <= bits;
    }

    // 言語内テストを綴る間の名前。
    struct TestNames {
        std::string file;    // 失敗の表示に出す .bgn の名前
        std::string prefix;  // file ごとの補助の宣言の頭 (同じ package の別の生成物と重ねない)
    };

    // 分岐の中の field を、値のどこから読むか (平らな field は入らない)。
    struct Place {
        std::string type;                   // Go の型
        Node<Body> arm;                     // この field を持つ腕
        std::optional<std::string> access;  // accessor の型。空の文字列は accessor が無い。値に無い field は nullopt
        bool outside = false;               // 分岐の外から同じ名前で読む所
    };

    // 腕に入った所ですること。type が空なら、Variant を nil にする (確かめる)。
    struct ArmEntry {
        Node<Body> parent;  // Variant を持つ腕。無ければ値そのもの
        std::string field;  // Variant の名前
        std::string variant_type;
        std::string type;  // 腕の型
        std::string arm_field;
        std::string tag;
        std::string local;  // 必ず失敗する腕: 読んだ物を置く struct の中身
        bool noheap = false;
        bool has_members = false;
    };

    struct UnionTables {
        std::map<std::uint32_t, Place> places;     // field から
        std::map<std::uint32_t, ArmEntry> arms;    // 腕の body から
        std::map<std::uint32_t, ArmEntry> no_arm;  // 分岐から。どの腕にも入らない時
        UnionModes modes;

        bool noheap(Node<Format> f) const {
            auto it = modes.find(f.id());
            return it != modes.end() && it->second == "noheap";
        }
    };

    // 失敗した fn が error と一緒に返す値。
    std::string zero_value(std::string_view go) {
        if (is_go_int(go) || go.starts_with("float")) {
            return "0";
        }
        return go == "bool" ? "false" : go.starts_with("[]") ? "nil" : std::format("*new({})", go);
    }

    void leave_unless(CodeWriter& w, std::string_view cond);

    struct GoPrinter {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        // 綴る関数の局所変数の名前 (関数ごとに begin で始める)。
        LocalNames names{a, local_name, fixed_names()};
        // struct のメンバ。.bgn の名前から Go の型へ。
        std::map<std::string, std::string> members;
        // 局所変数。名前から Go の型へ (分かるものだけ)。
        std::map<std::string, std::string> locals;
        // 文の前に出した式 (input.get()) の代わりに読む名前。
        std::map<std::uint32_t, std::string> replaced;
        // 大きさを数える間だけ: `x :T(input = data)` の data と、その長さの field の id から、
        // encode が入れる長さの綴り (int)。値は変えない。
        std::map<std::uint32_t, std::string> made_data, made_length;
        // WithReceiver が積むレシーバの綴り。空なら self (t)。
        std::vector<std::string> receivers;
        Mode mode = Mode::slice;
        // 呼んだ fn (Go の名前。メソッドは `Format.name`)。宣言を出すか・落とすかを決めるのに使う。
        std::set<std::string> called;
        // 使ったトップレベルの定数 (Go の名前)。飛ばした定数を使う宣言を落とすのに使う。
        std::set<std::string> consts;
        // 今綴っている format (その format の本体か、メソッドの本体)。裸のメソッド
        // 呼び出し (`value()`) のレシーバが t になるのはこの format のメソッドだけ。
        Node<Format> self_format;
        // 暗黙の変換に置き換えて綴っている元の式 (レシーバとして綴るときは置き換えない)。
        std::set<std::uint32_t> implicit_open;
        // fn の本体を綴っている間だけ立つ。式だけの文 / assert は、偽なら戻り値の
        // 型が bool なら false を返す (ADR 0033)。bool でない fn は error を返す (ADR 0057)。
        bool in_function = false;
        // encode / decode の中の、計算だけのループ。文の綴りと検査は fn の中と同じで、失敗の返し方は codec のまま。
        bool in_local_loop = false;
        // そのループが format の本体に直にある。codec は失敗を返せるので、添字も分岐の中の field も確かめる。
        bool loop_in_format = false;
        std::string fn_return;
        bool fn_bool = false;
        bool fn_fails = false;  // error も返す fn (codec::why_fails)
        std::optional<std::set<std::uint32_t>> fn_safe = std::nullopt;  // fn の中の守られた読み (codec::safe_reads)
        std::size_t results = 0;  // 先に呼んだ fn の結果の変数の番号
        // 今綴っている式を置く場所が要求するもの (backend/precedence.hpp)。Go は
        // .bgn と同じ層なので、効くのは別の木に差し替えて綴る所 (available /
        // 範囲との比較の lowering) だけ。
        precedence::Need need_here;
        // 言語内テストの本体を綴っている間だけ。
        const TestNames* test = nullptr;
        std::string test_at;  // 今の文の場所
        // 分岐の中の field の置き場所と、今いる腕の値を持つ変数 (腕の body から)。
        const UnionTables* unions = nullptr;
        std::map<std::uint32_t, std::string> arm_vars;
        std::set<std::uint32_t> present_checks;  // 値が持つ腕を見る available() (present_text)
        bool native_float_cast = false;  // backend/range_check.hpp
        std::map<std::uint32_t, Node<Type>> fit_checks;  // 変換できる値かを見る available() (fits_text)

        const Place* place_of(NodeAny f) const {
            if (!f || !unions) {
                return nullptr;
            }
            auto it = unions->places.find(f.id());
            return it == unions->places.end() ? nullptr : &it->second;
        }
        const Place* member_place(Node<MemberAccess> m) {
            auto* res = tables.table<Resolution>().get(m.ref(a)->member);
            auto f = res ? res->target.as_any<Field>() : Node<Field>{};
            return f ? place_of(f) : nullptr;
        }
        // 今の値の腕の中で、腕の field を直に指せるか。
        const std::string* arm_var(const Place& p, bool own) const {
            if (!own || !p.arm) {
                return nullptr;
            }
            auto it = arm_vars.find(p.arm.id());
            return it == arm_vars.end() ? nullptr : &it->second;
        }
        std::string place_type(const Place& p, bool own) const {
            if (arm_var(p, own) || !p.access || p.access->empty()) {
                return p.type;
            }
            return array_elem(*p.access).empty() ? *p.access : "[]" + std::string(array_elem(*p.access));
        }
        // 腕の中の field などは即時の関数の戻り値で、番地が取れない。メソッドと getter の
        // 受け手は pointer なので、写しの番地にする。
        static std::string addressable(std::string recv, std::string_view type) {
            if (!recv.starts_with("func() ")) {
                return recv;
            }
            return std::format("func() *{} {{ v := {}; return &v }}()", type, recv);
        }
        // recv の、腕の中の field を読む綴り。own は recv が今の値そのものか。
        expected<std::string> place_text(NodeAny origin, const Place& p, std::string_view recv, std::string_view name, bool own) {
            if (auto* var = arm_var(p, own)) {
                return *var + "." + field_name(name);
            }
            if (!p.access || p.access->empty()) {
                return unexpect_loc_error(origin, "field {} has different types in different branches", name);
            }
            // 関数の返した固定長の配列は [:] で切れないので、スライスにして返す。
            bool array = !p.access->starts_with("[]") && !array_elem(*p.access).empty();
            return std::format("func() {} {{ v, _ := {}.{}(); return v{} }}()", place_type(p, own), recv, field_name(name), array ? "[:]" : "");
        }

        expected<std::string> present_text(Node<Expr> e);
        // 分岐の中の field が在るかを聞く式。
        Node<Expr> is_present_expr(Node<Expr> e) {
            auto av = a.make<Available>(e.ref(a).loc());
            av->target = e;
            av->type = Builder{a, a.header_at(e.id())->loc}.bool_type();
            present_checks.insert(Node<Available>(av).id());
            return av;
        }
        expected<std::string> fits_text(Node<Expr> value, Node<Type> to);

        // エラーを返す文。Append と encodedSize は値も返す。
        std::string fail(std::string_view err) const {
            if (test) {
                return std::format("t.Fatalf(\"%s: %v\", {}, {})", test_at, err);
            }
            if (in_function) {
                return fn_return.empty() ? std::format("return {}", err) : std::format("return {}, {}", zero_value(fn_return), err);
            }
            switch (mode) {
                case Mode::append:
                    return std::format("return nil, {}", err);
                case Mode::count:
                    return std::format("return 0, {}", err);
                default:
                    return std::format("return {}", err);
            }
        }

        expected<std::string> type_name(Node<Type> t);
        std::string type_of(Node<Expr> e);
        std::string literal_local_type(Node<Expr> value);
        Node<Expr> implicit_int(Node<Expr> e);
        expected<std::string> range_head(const std::string& name, Node<Range> range);
        Node<Format> format_value(Node<Expr> e);
        Node<Format> converted_format(Node<Expr> e);
        expected<std::string> expr(Node<Expr> e);
        // need の場所に e を綴る。
        expected<std::string> sub(Node<Expr> e, precedence::Need need) {
            need_here = need;
            return expr(e);
        }
        // 失敗しうる fn は式の中では呼べない。failing_call だけが checked で呼ぶ。
        expected<std::string> call(Node<Call> c, bool checked = false);
        // 失敗しうる fn を、式の前で呼ぶ (codec::ReadChecks の口)。
        expected<void> failing_call(CodeWriter& w, Node<Call> c, Node<Expr> skip);
        Node<Expr> float_fits(Node<Expr> value, Node<Type> to);
        // Walker を通らない文 (fn と test) の、式の前の検査。
        expected<void> checks(CodeWriter& w, NodeAny n);
        expected<void> check_conditions(CodeWriter& w, Node<ConditionalExpr> c);
        expected<std::string> as_type(Node<Expr> value, std::string_view want);
        // value が文字列のリテラルか、文字列の定数の名前なら、Go の文字列としての綴り。
        expected<std::optional<std::string>> string_text(Node<Expr> value);
        // Go の型 go の値 text を、半端な幅の型 t の値に揃える。
        std::string narrow(std::string text, std::string_view go, Node<IntType> t, precedence::Need need);
        expected<void> stmt(CodeWriter& w, Node<Statement> s);
        expected<void> body(CodeWriter& w, Node<Body> b);
        expected<void> fn_stmt(CodeWriter& w, Node<Statement> s);
        expected<void> discard(CodeWriter& w, Node<Expr> e);
        // if / else if / else の連なり (Match は先に If に直しておく)。
        expected<void> if_chain(CodeWriter& w, Node<ConditionalExpr> c);
        expected<void> check_or_return(CodeWriter& w, Node<Expr> cond);
        // 言語内テスト。
        std::string position(NodeAny n) const;
        // 今の位置 (input.offset) の綴り。本体を展開している間だけある。
        std::function<std::string()> stream_position = {};
        std::string test_member_type(Node<MemberAccess> m);
        expected<std::string> fallible(Node<Expr> e);
        expected<std::string> test_equal(Node<Binary> b);
        expected<void> test_stmt(CodeWriter& w, Node<Statement> s);
    };

    // .bgn の fn の Go での名前。名前を決めるのはここだけ (今は .bgn の綴りのまま、
    // 予約語と生成した関数の引数の名前を避ける — トップレベルの定数と同じ)。
    //
    // fn はパッケージ直下の func なので、組み込みを隠すと型の合う変換が黙ってその関数の
    // 呼び出しになる (`fn uint16(x :u8) -> u8` があると `u16(a)` が fn を呼ぶ)。
    // local_name が組み込みの名前を避けるので、そうはならない。
    std::string fn_name(Arena& a, Node<Function> fn) {
        return local_name(name_of(a, fn));
    }

    // メソッドの Go での名前。fn_name と同じ規則に加えて、同じ型の上の名前
    // (生成する口と、field の Go の名前) とぶつかれば `_` を足す。Go では field と
    // メソッドの同名はコンパイルエラーになる。
    std::string method_name(Arena& a, Node<Function> fn, Node<Format> owner) {
        static const std::set<std::string_view> generated = {
            "DecodeSlice", "Read", "Append", "EncodedSize", "Decode", "Encode", "Write",
            "decodeSliceImpl", "readImpl", "appendImpl", "encodedSize"};
        auto name = fn_name(a, fn);
        std::set<std::string> fields;
        visit_all(a, owner.ref(a)->body, [&](NodeAny n) {
            if (auto f = n.as_any<Field>(); f && f.ref(a)->belong == owner) {
                fields.insert(field_name(name_of(a, f)));
                fields.insert("Set" + camel(name_of(a, f)));  // 腕の field の setter
            }
            return !n.as_any<Format>() || n == owner;
        });
        while (generated.contains(name) || fields.contains(name)) {
            name += "_";
        }
        return name;
    }

    // 宣言を出す / 落とす判断に使う鍵 (`called` と Decl の名前)。
    std::string method_key(Arena& a, Node<Function> fn, Node<Format> owner) {
        return decl_name(name_of(a, owner)) + "." + method_name(a, fn, owner);
    }

    expected<std::string> GoPrinter::type_name(Node<Type> t) {
        if (!t) {
            return unexpect_loc_error(t, "missing type");
        }
        t = strip_wrappers(a, t);
        if (auto i = t.as_any<IntType>()) {
            auto r = i.ref(a);
            auto bits = r->bit_size;
            if (bits == 0 || bits > 64) {
                return unexpect_loc_error(t, "{}-bit integer has no Go type", bits);
            }
            std::size_t go_bits = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64;
            return std::format("{}int{}", r->is_signed ? "" : "u", go_bits);
        }
        if (auto f = t.as_any<FloatType>()) {
            return std::string(f.ref(a)->bit_size == 64 ? "float64" : "float32");  // Go に f16 は無い。広い方で持つ
        }
        if (t.as_any<BoolType>()) {
            return std::string("bool");
        }
        if (auto arr = t.as_any<ArrayType>()) {
            auto r = arr.ref(a);
            MAYBE(elem, type_name(r->element_type));
            if (r->length && !r->length.as_any<Range>()) {
                if (auto n = const_uint(a, tables, r->length)) {
                    return std::format("[{}]{}", *n, elem);
                }
            }
            return std::format("[]{}", elem);
        }
        if (auto s = t.as_any<StructType>()) {
            if (auto f = s.ref(a)->base.as_any<Format>()) {
                if (name_of(a, f).empty()) {
                    return unexpect_loc_error(f, "format without a name in the type of a field");
                }
                return decl_name(name_of(a, f));
            }
            if (auto st = s.ref(a)->base.as_any<State>()) {
                return decl_name(name_of(a, st));
            }
        }
        if (auto e = t.as_any<EnumType>()) {
            return decl_name(name_of(a, e.ref(a)->base));
        }
        if (auto bytes = lowering::literal_bytes(lc, t)) {
            return std::format("[{}]uint8", bytes->size());  // 文字列の期待値は固定長のバイト列
        }
        return unexpect_loc_error(t, "no Go type for {} yet", kind_text(t.type()));
    }

    // lowering/implicit_int が e を整数として読む呼び出しに置き換えていれば、その式。
    Node<Expr> GoPrinter::implicit_int(Node<Expr> e) {
        if (!e || implicit_open.contains(e.id())) {
            return nullref;
        }
        auto* got = tables.table<LoweredImplicitInt>().get(e);
        return got ? got->expr : nullref;
    }

    // 変換 (`u64(x)`) の元が format の値なら、その format。分岐の中の field も含む。
    Node<Format> GoPrinter::converted_format(Node<Expr> e) {
        if (!e || !e.ref(a)->type || implicit_int(e)) {
            return nullref;
        }
        return lowering::format_of_type(lc, e.ref(a)->type);
    }

    // e が format の値で、lowering/implicit_int が整数として読む所に拾っていなければ、その
    // format。整数の要る所 (変換、fn の引数、戻り値、代入、添字) に来ると Go の型の誤りに
    // なるので、そこで断る。暗黙の変換は配列と subrange の長さだけ (docs/size_and_lowering.md)。
    Node<Format> GoPrinter::format_value(Node<Expr> e) {
        if (!e || !e.ref(a)->type || implicit_int(e)) {
            return nullref;
        }
        return format_of(a, e.ref(a)->type);
    }

    std::string GoPrinter::type_of(Node<Expr> e) {
        if (!e) {
            return std::string(unknown_type);
        }
        if (auto conv = implicit_int(e)) {
            implicit_open.insert(e.id());
            auto t = type_of(conv);
            implicit_open.erase(e.id());
            return t;
        }
        e = strip_paren(a, e);
        if (e.as_any<IntLiteral>() || e.as_any<CharLiteral>()) {
            return {};
        }
        if (auto r = e.as_any<Reference>()) {
            auto name = ident_text(a, r.ref(a)->name);
            auto* res = tables.table<Resolution>().get(r.ref(a)->name);
            if (auto f = res ? res->target.as_any<Field>() : Node<Field>{}) {
                if (auto* pl = place_of(f)) {
                    return place_type(*pl, receivers.empty());
                }
                if (auto it = members.find(std::string(name)); it != members.end()) {
                    return it->second;
                }
            }
            if (auto it = locals.find(names.of(name)); it != locals.end()) {
                return it->second;
            }
        }
        if (auto m = e.as_any<MemberAccess>()) {
            if (test) {
                if (auto t = test_member_type(m); !t.empty()) {
                    return t;
                }
            }
            if (auto* pl = member_place(m)) {
                return place_type(*pl, receivers.empty() && strip_paren(a, m.ref(a)->base).as_any<Self>());
            }
            if (strip_paren(a, m.ref(a)->base).as_any<Self>()) {
                if (auto it = members.find(std::string(ident_text(a, m.ref(a)->member))); it != members.end()) {
                    return it->second;
                }
            }
        }
        if (auto w = e.as_any<WithReceiver>()) {
            return type_of(w.ref(a)->expr);
        }
        if (auto ix = e.as_any<Index>()) {
            auto base = type_of(ix.ref(a)->base);
            if (auto p = base.find(']'); p != std::string::npos) {
                return base.substr(p + 1);
            }
        }
        if (auto t = e.ref(a)->type) {
            if (strip_wrappers(a, t).as_any<IntLiteralType>()) {
                return {};
            }
            if (auto n = type_name(t)) {
                return *n;
            }
        }
        return std::string(unknown_type);
    }

    // Go の演算子の強さ (仕様の Operator precedence)。.bgn の層 (precedence::bgn_binary)
    // と同じ並びで、どちらも左結合。backend/precedence.hpp の Table の契約どおり。
    struct GoPrec {
        static int binary(BinaryOp op) {
            switch (op) {
                case BinaryOp::mul:
                case BinaryOp::div:
                case BinaryOp::mod:
                case BinaryOp::left_arithmetic_shift:
                case BinaryOp::right_arithmetic_shift:
                case BinaryOp::left_logical_shift:
                case BinaryOp::right_logical_shift:
                case BinaryOp::bit_and:
                    return 5;
                case BinaryOp::add:
                case BinaryOp::sub:
                case BinaryOp::bit_or:
                case BinaryOp::bit_xor:
                    return 4;
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq:
                    return 3;
                case BinaryOp::logical_and:
                    return 2;
                case BinaryOp::logical_or:
                    return 1;
                default:
                    return 0;
            }
        }
        static precedence::Assoc assoc(BinaryOp) {
            return precedence::Assoc::left;
        }
        // && / || は右に同じものが来ても値が変わらない (既存の出力に括弧を足さない)。
        static bool associative(BinaryOp op) {
            return op == BinaryOp::logical_and || op == BinaryOp::logical_or;
        }
        static bool mix_needs_paren(BinaryOp, BinaryOp) {
            return false;
        }
        static constexpr int unary = 6;
        static constexpr int postfix = 7;
    };
    static_assert(precedence::Table<GoPrec>);

    // struct に直に置く field の型を g.members に入れる。
    expected<void> set_members(GoPrinter& g, Node<Body> b);

    // 分岐の外から読む field が在るか。条件をもう 1 度評価せず、値が持つ腕を見る。
    expected<std::string> GoPrinter::present_text(Node<Expr> e) {
        auto text = [&](const Place* p, std::string_view recv, std::string_view name, bool own) -> std::string {
            if (!p || arm_var(*p, own) || !p->access || p->access->empty()) {
                return "true";
            }
            return std::format("func() bool {{ _, ok := {}.{}(); return ok }}()", recv, field_name(name));
        };
        if (auto m = e.as_any<MemberAccess>()) {
            auto base = m.ref(a)->base;
            MAYBE(b, sub(base, precedence::postfix_base<GoPrec>()));
            return text(member_place(m), addressable(b, type_of(base)), ident_text(a, m.ref(a)->member), receivers.empty() && strip_paren(a, base).as_any<Self>());
        }
        auto name = e.as_any<Reference>().ref(a)->name;
        auto* res = tables.table<Resolution>().get(name);
        return text(place_of(res ? res->target : NodeAny{}), receivers.empty() ? std::string("t") : receivers.back(), ident_text(a, name), receivers.empty());
    }

    // 浮動小数の値が、0 の方向に丸めて to に入るか。NaN はどの比較も偽になる。
    // to が浮動小数なら、有限の値が無限大に丸まらないか。無限大と NaN は入る。
    expected<std::string> GoPrinter::fits_text(Node<Expr> value, Node<Type> want) {
        MAYBE(v, sub(value, precedence::operand_need<GoPrec>(BinaryOp::grater, precedence::Side::left)));
        if (auto bits = backend::codec::float_bits(a, want)) {
            auto end = backend::codec::float_end(bits);
            if (backend::codec::float_bits(a, value.ref(a)->type) == 0) {
                auto t = int_type_of(a, value.ref(a)->type);
                return t && t.ref(a)->is_signed ? std::format("({} < {} && {} > -{})", v, end, v, end) : std::format("({} < {})", v, end);
            }
            return std::format("({} < {} && {} > -{} || {} != {} || math.IsInf(float64({}), 0))", v, end, v, end, v, v, v);
        }
        auto to = strip_wrappers(a, want).as_any<IntType>();
        const std::size_t digits = backend::codec::float_bits(a, value.ref(a)->type) == 64 ? 53 : 24;
        const bool sign = to.ref(a)->is_signed;
        const std::size_t bits = to.ref(a)->bit_size - sign;
        auto end = bits == 64 ? std::string("18446744073709551616") : std::to_string(std::uint64_t(1) << bits);
        auto low = !sign ? std::string("> -1")
                   : bits < digits ? std::format("> -{}", (std::uint64_t(1) << bits) + 1)
                                   : std::format(">= -{}", std::uint64_t(1) << bits);  // -2^n - 1 は持てない値
        return std::format("({} {} && {} < {})", v, low, v, end);
    }

    expected<std::string> GoPrinter::expr(Node<Expr> e) {
        auto need = std::exchange(need_here, precedence::Need{});
        if (!e) {
            return unexpect_loc_error(e, "missing expression");
        }
        if (auto it = replaced.find(strip_paren(a, e).id()); it != replaced.end()) {
            return it->second;
        }
        if (test) {
            if (e.ref(a)->type.as_any<FallibleType>()) {
                // 失敗しうる値をそのまま使う所。失敗していれば、その test はここで失敗する。
                MAYBE(v, fallible(e));
                return std::format("{}.use(t, {})", v, position(e));
            }
            if (auto ie = e.as_any<IsError>()) {
                MAYBE(v, fallible(ie.ref(a)->target));
                return v + ".failed()";
            }
            if (auto lit = e.as_any<StrLiteral>()) {
                std::string bytes;
                if (!futils::base64::decode(lit.ref(a)->binary_value, bytes)) {
                    return unexpect_loc_error(e, "string literal that cannot be decoded");
                }
                std::string out = std::format("[{}]uint8{{", bytes.size());
                for (std::size_t i = 0; i < bytes.size(); i++) {
                    out += std::format("{}0x{:02x}", i ? ", " : "", static_cast<unsigned char>(bytes[i]));
                }
                return out + "}";
            }
        }
        if (receivers.empty() && !made_data.empty()) {
            if (auto f = lowering::own_field(lc, e)) {
                if (auto it = made_length.find(f.id()); it != made_length.end()) {
                    MAYBE(t, type_name(f.ref(a)->type));
                    return std::format("{}({})", t, it->second);
                }
                if (made_data.contains(f.id())) {
                    return unexpect_loc_error(e, "the bytes of {} are made by an encode, and only their length is known when its size is counted", name_of(a, f));
                }
            }
        }
        if (auto conv = implicit_int(e)) {
            // format 型の値を整数として読む所 (lowering/implicit_int)。呼び出しの
            // レシーバは e 自身なので、綴っている間は表を引かない。
            implicit_open.insert(e.id());
            auto r = expr(conv);
            implicit_open.erase(e.id());
            return r;
        }
        if (auto il = e.as_any<IsLittleEndian>()) {
            if (auto order = il.ref(a)->order) {
                // 実行時に決まる順は endian<id> (little なら true)。
                auto* var = tables.table<LoweredEndianVariable>().get(order);
                if (!var) {
                    return unexpect_loc_error(e, "byte order decided at run time, but its variable is not placed");
                }
                return names.of(ident_text(a, var->name));
            }
            // target のバイト順。binary.NativeEndian が 1 を下位のバイトに置くか。
            return std::string("(binary.NativeEndian.Uint16([]byte{1, 0}) == 1)");
        }
        if (auto p = e.as_any<Paren>()) {
            MAYBE(inner, expr(p.ref(a)->expr));
            return "(" + inner + ")";
        }
        if (auto lit = e.as_any<IntLiteral>()) {
            if (auto v = const_uint(a, tables, e)) {
                return std::format("{}", *v);
            }
            return std::string(lit.ref(a)->value);
        }
        if (auto lit = e.as_any<BoolLiteral>()) {
            return std::string(lit.ref(a)->value ? "true" : "false");
        }
        if (auto* v = decided_arm(tables, e); v && v->kind == EvalKind::boolean) {
            return std::string(v->boolean ? "true" : "false");
        }
        if (decided_arm(tables, e)) {
            if (auto n = const_int(a, tables, e)) {
                return n->text();
            }
        }
        if (auto lit = e.as_any<CharLiteral>()) {
            return std::format("{}", lit.ref(a)->code);
        }
        if (e.as_any<Self>()) {
            return receivers.empty() ? std::string("t") : receivers.back();
        }
        if (auto w = e.as_any<WithReceiver>()) {
            // レシーバを付け替えて中の式を綴る (`available(lab.pointer)` の lab)。
            MAYBE(recv, sub(w.ref(a)->receiver, precedence::postfix_base<GoPrec>()));
            receivers.push_back(recv);
            need_here = need;
            auto r = expr(w.ref(a)->expr);
            receivers.pop_back();
            return r;
        }
        if (auto r = e.as_any<Reference>()) {
            auto name = ident_text(a, r.ref(a)->name);
            auto* res = tables.table<Resolution>().get(r.ref(a)->name);
            if (!res) {
                if (!parse_derived_name(name)) {
                    // 宣言の無い名前。囲む format の field も、中の format からは見えない。
                    return unexpect_loc_error(e, "undefined name {}", name);
                }
                return names.of(name);  // lowering が合成した名前
            }
            auto target = res->target;
            if (auto f = target.as_any<Field>()) {
                if (auto* pl = place_of(f)) {
                    return place_text(e, *pl, receivers.empty() ? std::string("t") : receivers.back(), name, receivers.empty());
                }
                if (!receivers.empty()) {
                    return receivers.back() + "." + field_name(name);
                }
                if (members.contains(std::string(name))) {
                    return "t." + field_name(name);
                }
                return unexpect_loc_error(e, "field {} does not belong to this format", name);
            }
            if (target.as_any<VariableDefinition>()) {
                if (auto* v = tables.table<ConstantValue>().get(e); v && v->kind == EvalKind::string) {
                    return unexpect_loc_error(e, "string constant {} used as a value", name);
                }
                auto spelled = names.of(name_of(a, target));  // 使う所と違う綴りになりうる (separate_module_names)
                consts.insert(spelled);
                return spelled;
            }
            if (target.as_any<Parameter>()) {
                return names.of(name);
            }
            if (target.as_any<StateVariable>()) {
                return names.of(name);  // 受け取った state (ポインタ)
            }
            return unexpect_loc_error(e, "name referring to {}", kind_text(target.type()));
        }
        if (auto m = e.as_any<MemberAccess>()) {
            auto mr = m.ref(a);
            auto base = strip_paren(a, mr->base);
            auto member = ident_text(a, mr->member);
            if (auto en = enum_named_by(a, tables, base)) {
                return decl_name(name_of(a, en)) + camel(member);
            }
            if (auto sp = base.as_any<SpecialLiteral>()) {
                if (auto at = sp.ref(a)->kind == SpecialLiteralKind::input_ && member == "offset" && stream_position ? stream_position() : std::string{}; !at.empty()) {
                    return "uint64(" + at + ")";
                }
                return unexpect_loc_error(e, "member {} of input / output", member);
            }
            if (auto constant = imported_constant(a, tables, m)) {
                need_here = need;
                return expr(constant);
            }
            if (auto lowered = lowering::lower_enum_is_defined(lc, m)) {
                need_here = need;  // 差し替えた木を、元の式の置き場所に綴る
                return expr(lowered);
            }
            if (auto f = member == "length" && receivers.empty() && !made_data.empty() ? lowering::own_field(lc, mr->base) : Node<Field>{}) {
                if (auto it = made_data.find(f.id()); it != made_data.end()) {
                    return std::format("uint64({})", it->second);
                }
            }
            MAYBE(b, sub(mr->base, precedence::postfix_base<GoPrec>()));
            if (member == "length" && type_of(mr->base).starts_with("[")) {
                auto t = type_of(e);
                return std::format("{}(len({}))", known(t) ? t : "uint64", b);
            }
            if (auto* pl = member_place(m)) {
                return place_text(e, *pl, addressable(b, type_of(mr->base)), member, receivers.empty() && base.as_any<Self>());
            }
            return b + "." + field_name(member);
        }
        if (auto bin = e.as_any<Binary>()) {
            auto br = bin.ref(a);
            if ((br->op == BinaryOp::div || br->op == BinaryOp::mod) && !backend::codec::float_bits(a, br->left.ref(a)->type)) {
                if (auto n = const_int(a, tables, strip_paren(a, br->right)); n && n->magnitude == 0) {
                    return unexpect_loc_error(br->right, "division by zero");
                }
            }
            // format の値と整数の演算 (`len != 3` で len :VarInt)。元の front end は型の
            // 誤りとして拒否する。暗黙の変換は配列と subrange の長さだけ (lowering/implicit_int)。
            for (auto [side, other] : {std::pair{br->left, br->right}, std::pair{br->right, br->left}}) {
                auto st = side && side.ref(a)->type ? strip_wrappers(a, side.ref(a)->type).as_any<StructType>() : Node<StructType>{};
                auto ot = other && other.ref(a)->type ? strip_wrappers(a, other.ref(a)->type) : Node<Type>{};
                if (st && st.ref(a)->base.as_any<Format>() && !implicit_int(side) &&
                    ot && (ot.as_any<IntType>() || ot.as_any<IntLiteralType>())) {
                    return unexpect_loc_error(e, "`{}` between a value of format {} and an integer", to_string(br->op, 1), name_of(a, st.ref(a)->base));
                }
            }
            if (br->op == BinaryOp::equal || br->op == BinaryOp::not_equal) {
                if (auto lowered = lowering::lower_range_compare(lc, bin)) {
                    need_here = need;  // 差し替えた木を、元の式の置き場所に綴る
                    return expr(lowered);
                }
                // バイト列と文字列リテラルの比較 (`magic == "CDF\x01"`)。Go では
                // string(b) == "..." (比較だけなら確保しない)。
                MAYBE(str, string_text(br->left));
                auto other = br->right;
                if (!str) {
                    MAYBE(right, string_text(br->right));
                    str = std::move(right);
                    other = br->left;
                }
                if (str) {
                    auto t = type_of(other);
                    if (!t.starts_with("[") || t.substr(t.find(']') + 1) != "uint8") {
                        return unexpect_loc_error(e, "comparing {} with a string literal", t);
                    }
                    MAYBE(o, as_type(other, "[]uint8"));
                    auto text = std::format("string({}) {} {}", o, br->op == BinaryOp::equal ? "==" : "!=", *str);
                    if (precedence::wrap<GoPrec>(need, br->op)) {
                        return "(" + text + ")";
                    }
                    return text;
                }
                if (test) {
                    MAYBE(eq, test_equal(bin));
                    if (!eq.empty()) {
                        return eq;
                    }
                }
                // Go の `==` は、スライスと、長さの違う配列を比べられない。中身を比べる。
                auto lt = type_of(br->left);
                auto rt = type_of(br->right);
                if (lt.starts_with("[") && rt.starts_with("[") && (lt != rt || lt.starts_with("[]"))) {
                    if (lt.substr(lt.find(']') + 1) != "uint8" || rt.substr(rt.find(']') + 1) != "uint8") {
                        return unexpect_loc_error(e, "comparing {} with {}", lt, rt);
                    }
                    MAYBE(l, as_type(br->left, "[]uint8"));
                    MAYBE(r, as_type(br->right, "[]uint8"));
                    return std::format("{}bytes.Equal({}, {})", br->op == BinaryOp::equal ? "" : "!", l, r);
                }
            }
            if (is_compare(br->op)) {
                // 値の分かっている定数どうしは、値どうしで比べる。Go は `m := uint8(7)` の
                // 後の `m > -10` を、-10 が uint8 に入らないので断る。
                auto l = const_int(a, tables, br->left);
                auto r = const_int(a, tables, br->right);
                if (l && r && (l->negative || r->negative)) {
                    auto text = std::format("{} {} {}", l->text(), to_string(br->op, 1), r->text());
                    return precedence::wrap<GoPrec>(need, br->op) ? "(" + text + ")" : text;
                }
            }
            if (test && is_compare(br->op) && (format_value(br->left) || format_value(br->right)) &&
                !(br->op == BinaryOp::equal || br->op == BinaryOp::not_equal)) {
                return unexpect_loc_error(e, "`{}` between values of a format", to_string(br->op, 1));
            }
            MAYBE(text, ([&]() -> expected<std::string> {
            MAYBE(l, sub(br->left, precedence::operand_need<GoPrec>(br->op, precedence::Side::left)));
            MAYBE(r, sub(br->right, precedence::operand_need<GoPrec>(br->op, precedence::Side::right)));
            auto lt = type_of(br->left);
            auto rt = type_of(br->right);
            std::string op = to_string(br->op, 1);
            if (br->op == BinaryOp::right_arithmetic_shift) {
                op = ">>";
            }
            else if (br->op == BinaryOp::left_arithmetic_shift) {
                op = "<<";
            }
            if (br->op == BinaryOp::logical_and || br->op == BinaryOp::logical_or) {
                return l + " " + op + " " + r;
            }
            if (lt.starts_with("float") || rt.starts_with("float")) {
                if (is_go_int(lt) || is_go_int(rt)) {
                    return unexpect_loc_error(e, "`{}` between a floating point value and an integer", to_string(br->op, 1));
                }
                if (!is_compare(br->op) && br->op != BinaryOp::add && br->op != BinaryOp::sub && br->op != BinaryOp::mul && br->op != BinaryOp::div) {
                    return unexpect_loc_error(e, "`{}` of floating point values", to_string(br->op, 1));
                }
            }
            if (is_compare(br->op)) {
                if (auto text = compare_by_value(l, lt, const_int(a, tables, br->left), op, r, rt, const_int(a, tables, br->right)); !text.empty()) {
                    return text;
                }
                if (known(lt) && known(rt) && lt != rt) {
                    auto w = wider(lt, rt);
                    return convert(l, lt, w) + " " + op + " " + convert(r, rt, w);
                }
                if (known(lt) != known(rt) && !lt.empty() && !rt.empty()) {
                    auto w = known(lt) ? lt : rt;
                    return convert(l, lt, w) + " " + op + " " + convert(r, rt, w);
                }
                return l + " " + op + " " + r;
            }
            auto want = type_of(e);
            if (!known(want)) {
                want = known(lt) ? lt : rt;
            }
            bool shift = br->op == BinaryOp::left_logical_shift || br->op == BinaryOp::right_logical_shift ||
                         br->op == BinaryOp::right_arithmetic_shift || br->op == BinaryOp::left_arithmetic_shift;
            // 型の無いリテラルを左に置いたシフトは、右が定数でないと型が決まらない。
            auto left = lt.empty() && shift && known(want) ? std::format("{}({})", want, l) : convert(l, lt, want);
            auto right = shift ? r : convert(r, rt, want);
            return left + " " + op + " " + right;
            }()));
            if (precedence::wrap<GoPrec>(need, br->op)) {
                return "(" + text + ")";
            }
            return text;
        }
        if (auto u = e.as_any<Unary>()) {
            MAYBE(inner, sub(u.ref(a)->target, precedence::unary_operand<GoPrec>()));
            auto go = type_of(u.ref(a)->target);
            bool minus = u.ref(a)->op == UnaryOp::minus_sign;
            if (!minus && go.starts_with("float")) {
                return unexpect_loc_error(e, "`~` of a floating point value");
            }
            auto text = (minus ? "-" : go == "bool" ? "!" : "^") + inner;
            // 半端な幅 (u4) の値は、その幅で折り返す。符号付きの `!` は幅を出ない。
            auto t = int_type_of(a, u.ref(a)->target.ref(a)->type);
            return t && (minus || !t.ref(a)->is_signed) ? narrow(text, go, t, need) : text;
        }
        if (auto bc = e.as_any<BitCast>()) {
            auto target = bc.ref(a)->target;
            if (auto bits = backend::codec::float_bits(a, bc.ref(a)->type)) {
                MAYBE(v, as_type(target, std::format("uint{}", bits)));
                if (bits != 16) {
                    return std::format("math.Float{}frombits({})", bits, v);
                }
                return "func(h uint32) float32 { "
                       "v := math.Float32frombits(h&0x7fff<<13) * (1 << 112); "
                       "if h&0x7c00 == 0x7c00 { v = math.Float32frombits(h&0x3ff<<13 | 0x7f800000) }; "
                       "return math.Float32frombits(math.Float32bits(v) | h&0x8000<<16) }(uint32(" + v + "))";
            }
            const auto bits = backend::codec::float_bits(a, target.ref(a)->type);
            MAYBE(v, as_type(target, bits == 64 ? "float64" : "float32"));
            if (bits != 16) {
                return std::format("math.Float{}bits({})", bits, v);
            }
            return "func(x float32) uint16 { "
                   "v := math.Float32bits(x); h := v >> 16 & 0x8000; v &= 0x7fffffff; "
                   "if v > 0x7f800000 { h |= 0x7c00 | v>>13&0x3ff; if h&0x3ff == 0 { h |= 0x200 }; return uint16(h) }; "
                   "if v >= 0x477ff000 { return uint16(h | 0x7c00) }; "
                   "if v >= 0x38800000 { return uint16(h | (v-0x38000000+0xfff+v>>13&1)>>13) }; "
                   "return uint16(h | uint32(math.RoundToEven(float64(math.Float32frombits(v))*(1<<24)))) }(" + v + ")";
        }
        if (auto c = e.as_any<Cast>()) {
            auto args = c.ref(a)->arguments.ref(a);
            if (!args || args->arguments.size() != 1) {
                return unexpect_loc_error(e, "conversion with other than one argument");
            }
            auto value = args->arguments[0].ref(a)->value;
            MAYBE(to, type_name(c.ref(a)->type));
            if (auto f = converted_format(value); f && format_of(a, c.ref(a)->type) != f) {
                return unexpect_loc_error(e, "conversion of a value of format {} to {}", name_of(a, f), to);
            }
            if (auto why = native_float_cast && backend::codec::float_bits(a, c.ref(a)->type) ? std::nullopt : backend::codec::const_out_of_range(a, tables, value, c.ref(a)->type)) {
                return unexpect_loc_error(value, "{}", *why);
            }
            if (auto it = strip_wrappers(a, c.ref(a)->type).as_any<IntType>()) {
                // Go は、収まらない定数の変換をコンパイルエラーにする。
                if (auto n = const_int(a, tables, value)) {
                    if (auto wrapped = wrap_const(*n, it.ref(a)->bit_size, it.ref(a)->is_signed); wrapped != *n) {
                        return to + "(" + wrapped.text() + ")";
                    }
                }
            }
            MAYBE(v, expr(value));
            auto have = type_of(value);
            if (to == "bool" && is_go_int(have)) {
                return "(" + v + " != 0)";
            }
            if (backend::codec::float_bits(a, c.ref(a)->type) == 16 && backend::codec::float_bits(a, value.ref(a)->type) != 16) {
                // f16 は float32 で持つので、f16 の値へ自分で丸める。近い方 (真ん中は偶数)、65520 から先は無限大。
                if (native_float_cast) {
                    return "float32(" + v + ")";
                }
                return "func(x float64) float32 { "
                       "if x != x || math.IsInf(x, 0) { return float32(x) }; "
                       "if x >= 65520 || x <= -65520 { return float32(math.Copysign(math.Inf(1), x)) }; "
                       "e := math.Ilogb(x); if e < -14 { e = -14 }; "
                       "return float32(math.Ldexp(math.RoundToEven(math.Ldexp(x, 10-e)), e-10)) }(float64(" + v + "))";
            }
            if (to == "bool" && have.starts_with("float")) {
                return unexpect_loc_error(e, "conversion of a floating point value to bool");
            }
            if (have == "bool" && is_go_int(to)) {
                return std::format("func() {} {{ if {} {{ return 1 }}; return 0 }}()", to, v);
            }
            if (to.starts_with("[]") && have.starts_with("[") && !have.starts_with("[]")) {
                // 固定長の配列からスライスへ (`<[]u8>(size)`)。Go では変換でなく切り出し。
                return as_type(value, to);
            }
            auto text = to + "(" + v + ")";
            auto t = int_type_of(a, c.ref(a)->type);
            return t && !fits(a, tables, value, t) ? narrow(text, to, t, need) : text;
        }
        if (auto c = e.as_any<Call>(); c && (callee_fn(a, tables, c) || callee_method(a, tables, c))) {
            return call(c);
        }
        if (auto c = e.as_any<Call>()) {
            // `Enum(x)`: 型付けは呼び出しの型を enum にしている (typer の call_to_cast)。
            // Go の型変換で綴る。値の範囲は確かめない (Cast と同じ)。
            if (auto en = enum_named_by(a, tables, c.ref(a)->callee)) {
                auto args = c.ref(a)->arguments.ref(a);
                if (!args || args->arguments.size() != 1) {
                    return unexpect_loc_error(e, "conversion with other than one argument");
                }
                auto arg = args->arguments[0].ref(a)->value;
                if (auto f = converted_format(arg)) {
                    return unexpect_loc_error(e, "conversion of a value of format {} to {}", name_of(a, f), name_of(a, en));
                }
                if (type_of(arg).starts_with("float") && !(en.ref(a)->base_type)) {
                    return unexpect_loc_error(e, "conversion of a floating point value to an enum without a base type");
                }
                MAYBE(v, expr(arg));
                return decl_name(name_of(a, en)) + "(" + v + ")";
            }
        }
        if (auto av = e.as_any<Available>()) {
            if (auto it = fit_checks.find(av.id()); it != fit_checks.end()) {
                return fits_text(av.ref(a)->target, it->second);
            }
            if (present_checks.contains(av.id())) {
                return present_text(av.ref(a)->target);
            }
            MAYBE(lowered, lowering::lower_available(lc, av));
            need_here = need;  // 差し替えた木を、元の式の置き場所に綴る
            return expr(lowered);
        }
        if (auto sz = e.as_any<Sizeof>()) {
            // 幅の決まった型か値のバイト数。TypeSize から。
            auto t = sizeof_type(a, tables, sz);
            auto* size = t ? tables.table<TypeSize>().get(t) : nullptr;
            if (!size || size->kind != SizeKind::fixed || size->bits % 8 != 0) {
                return unexpect_loc_error(e, "sizeof of a type without a fixed byte size");
            }
            return std::format("{}", size->bits / 8);
        }
        if (auto ix = e.as_any<Index>()) {
            if (auto f = format_value(ix.ref(a)->index)) {
                return unexpect_loc_error(e, "index by a value of format {}", name_of(a, f));
            }
            MAYBE(b, sub(ix.ref(a)->base, precedence::postfix_base<GoPrec>()));
            MAYBE(i, expr(ix.ref(a)->index));
            return b + "[" + i + "]";
        }
        if (auto c = e.as_any<Cond>()) {
            // Go に式の分岐が無いので、即時の関数で包む。
            auto cr = c.ref(a);
            MAYBE(cond, expr(cr->cond));
            MAYBE(then, expr(cr->then));
            MAYBE(els, expr(cr->els));
            auto t = type_of(e);
            if (!known(t)) {
                t = type_of(cr->then);
            }
            if (!known(t)) {
                t = type_of(cr->els);
            }
            if (!known(t)) {
                t = "uint64";
            }
            return std::format("func() {} {{ if {} {{ return {} }}; return {} }}()", t, cond,
                               convert(then, type_of(cr->then), t), convert(els, type_of(cr->els), t));
        }
        return unexpect_loc_error(e, "{} is not supported as a Go expression yet", kind_text(e.type()));
    }

    // value を Go の型 want の値として綴る。固定長の配列をスライスとして渡すときは
    // 切り出す (`x[:]`)。切り出せるのはアドレスの取れる式だけ。
    std::string GoPrinter::narrow(std::string text, std::string_view go, Node<IntType> t, precedence::Need need) {
        auto bits = t.ref(a)->bit_size;
        auto have = static_cast<std::size_t>(int_bits_of(go));
        if (have == 0) {
            have = std::bit_ceil(std::max<std::size_t>(bits, 8));  // 名前の付いた型 (enum)
        }
        if (bits == 0 || bits >= have) {
            return text;
        }
        text = t.ref(a)->is_signed ? std::format("{} << {} >> {}", text, have - bits, have - bits)
                                   : std::format("{} & {}", text, (std::uint64_t(1) << bits) - 1);
        // Go の & と >> は同じ層。
        return precedence::wrap<GoPrec>(need, BinaryOp::bit_and) ? "(" + text + ")" : text;
    }

    expected<std::optional<std::string>> GoPrinter::string_text(Node<Expr> value) {
        value = strip_paren(a, value);
        auto* v = tables.table<ConstantValue>().get(value);
        auto lit = value.as_any<StrLiteral>();
        if (!lit && !(v && v->kind == EvalKind::string)) {
            return std::optional<std::string>{};
        }
        if (auto r = value.as_any<Reference>()) {
            auto* res = tables.table<Resolution>().get(r.ref(a)->name);
            auto name = names.of(res ? name_of(a, res->target) : ident_text(a, r.ref(a)->name));
            consts.insert(name);
            return std::optional(name);
        }
        std::string bytes;
        if (!futils::base64::decode(lit ? lit.ref(a)->binary_value : v->string, bytes)) {
            return unexpect_loc_error(value, "string literal that cannot be decoded");
        }
        return std::optional(go_bytes(bytes));
    }

    expected<std::string> GoPrinter::as_type(Node<Expr> value, std::string_view want) {
        if (want == "[]uint8") {
            MAYBE(str, string_text(value));
            if (str) {
                return "[]uint8(" + *str + ")";
            }
        }
        MAYBE(text, expr(value));
        auto have = type_of(value);
        if (want.starts_with("[]") && have.starts_with("[") && !have.starts_with("[]")) {
            auto p = have.find(']');
            if (have.substr(p + 1) != want.substr(2)) {
                return unexpect_loc_error(value, "{} cannot be used as {}", have, want);
            }
            auto base = strip_paren(a, value);
            if (!base.as_any<Reference>() && !base.as_any<MemberAccess>() && !base.as_any<Index>()) {
                return unexpect_loc_error(value, "slicing a fixed-size array that is not addressable");
            }
            return text + "[:]";
        }
        return convert(text, have, want);
    }

    Node<Expr> GoPrinter::float_fits(Node<Expr> value, Node<Type> to) {
        auto av = a.make<Available>(value.ref(a).loc());
        av->target = value;
        av->type = Builder{a, value.ref(a).loc()}.bool_type();
        fit_checks[Node<Available>(av).id()] = to;
        return av;
    }

    expected<void> GoPrinter::failing_call(CodeWriter& w, Node<Call> c, Node<Expr> skip) {
        auto fn = codec::called_fn(a, tables, c);
        // 受け手は format の値そのもの。整数として読む変換 (この呼び出し) に置き換えない。
        auto method = callee_method(a, tables, c);
        const bool opened = method && method->base && implicit_open.insert(method->base.id()).second;
        auto written = call(c, true);
        if (opened) {
            implicit_open.erase(method->base.id());
        }
        MAYBE(text, std::move(written));
        auto line = [&](std::string_view s) {
            auto sc = w.indent_scope();
            w.writeln(s);
        };
        std::string guard;
        if (skip) {
            MAYBE(s, expr(skip));
            guard = s;
        }
        if (!result_type(a, fn)) {
            if (skip) {
                return unexpect_loc_error(c, "a value of fn {}, which returns nothing", name_of(a, fn));
            }
            w.writeln("if err := ", text, "; err != nil {");
            line(fail("err"));
            w.writeln("}");
            replaced[c.id()] = "";
            return {};
        }
        MAYBE(t, type_name(result_type(a, fn)));
        auto name = names.of(derived_name("result", c, {}, results ? std::optional(results + 1) : std::nullopt));
        results++;
        if (!skip) {
            w.writeln(name, ", err := ", text);
            w.writeln("if err != nil {");
            line(fail("err"));
            w.writeln("}");
        }
        else {
            w.writeln("var ", name, " ", t);
            w.writeln("if !(", guard, ") {");
            {
                auto sc = w.indent_scope();
                w.writeln("var err error");
                w.writeln("if ", name, ", err = ", text, "; err != nil {");
                line(fail("err"));
                w.writeln("}");
            }
            w.writeln("}");
        }
        w.writeln("_ = ", name);
        replaced[c.id()] = name;
        return {};
    }

    struct FnChecks {
        GoPrinter& p;
        CodeWriter& w;
        std::set<std::uint32_t> hoisted = {};

        expected<void> emit_statement(Node<Statement> s) {
            return p.stmt(w, s);
        }
        Node<Expr> float_fits(Node<Expr> value, Node<Type> to) {
            return p.float_fits(value, to);
        }
        Node<Expr> member_is_present(Node<Expr> e) {
            return p.is_present_expr(e);
        }
        expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
            return p.failing_call(w, c, skip);
        }
        codec::ReadChecks<FnChecks> run() {
            return {p.a, p.tables, *this, p.native_float_cast, !p.loop_in_format, hoisted, nullptr, p.fn_safe ? &*p.fn_safe : nullptr};
        }
    };

    expected<void> GoPrinter::checks(CodeWriter& w, NodeAny n) {
        return FnChecks{*this, w}.run().check_reads(n);
    }

    expected<void> GoPrinter::check_conditions(CodeWriter& w, Node<ConditionalExpr> c) {
        return FnChecks{*this, w}.run().check_conditions(c);
    }

    // トップレベルの fn とメソッドの呼び出し。
    expected<std::string> GoPrinter::call(Node<Call> c, bool checked) {
        auto fn = callee_fn(a, tables, c);
        std::string head;
        std::string key;
        if (fn) {
            head = fn_name(a, fn);
            key = head;
        }
        else if (auto m = callee_method(a, tables, c)) {
            fn = m->fn;
            std::string recv;
            if (m->base) {
                MAYBE(b, sub(m->base, precedence::postfix_base<GoPrec>()));
                recv = b;
                // メソッドは値を変えない (check_method) ので、写しを渡せる。
                recv = addressable(recv, decl_name(name_of(a, m->owner)));
            }
            else if (!receivers.empty()) {
                recv = receivers.back();
            }
            else if (self_format == m->owner) {
                recv = "t";
            }
            else {
                return unexpect_loc_error(c, "method {} of {} called without a value of that format", name_of(a, fn), name_of(a, m->owner));
            }
            head = recv + "." + method_name(a, fn, m->owner);
            key = method_key(a, fn, m->owner);
        }
        else {
            return unexpect_loc_error(c, "call of something that is not a fn");
        }
        if (!checked && codec::why_fails(a, tables, fn, native_float_cast)) {
            return unexpect_loc_error(c, "fn {} can fail, and a failure cannot be passed on from here", name_of(a, fn));
        }
        auto& params = fn.ref(a)->parameters;
        auto args = c.ref(a)->arguments.ref(a);
        auto n = args ? args->arguments.size() : 0;
        if (n != params.size()) {
            return unexpect_loc_error(c, "{} takes {} argument(s), called with {}", name_of(a, fn), params.size(), n);
        }
        std::string out = head + "(";
        for (std::size_t i = 0; i < n; i++) {
            auto arg = args->arguments[i].ref(a)->value;
            // format 型の引数を取る fn は emit_function が断る (その理由を先に出す)。
            if (auto f = format_value(arg); f && format_of(a, params[i].ref(a)->type) != f) {
                return unexpect_loc_error(arg, "argument {} of {} is a value of format {}", i + 1, name_of(a, fn), name_of(a, f));
            }
            MAYBE(pt, type_name(params[i].ref(a)->type));
            MAYBE(v, as_type(arg, pt));
            out += (i ? ", " : "") + v;
        }
        called.insert(key);
        return out + ")";
    }

    expected<void> GoPrinter::body(CodeWriter& w, Node<Body> b) {
        if (!b) {
            return unexpect_loc_error(b, "missing body");
        }
        for (auto& s : b.ref(a)->statements) {
            MAYBE_VOID(r, in_function || in_local_loop ? fn_stmt(w, s) : stmt(w, s));
        }
        return {};
    }

    std::string GoPrinter::literal_local_type(Node<Expr> value) {
        auto t = value ? value.ref(a)->type : Node<Type>{};
        if (!t) {
            return "uint64";
        }
        auto n = type_name(bind::literal_value_type(a, value, strip_wrappers(a, t)));
        return n && known(*n) && is_go_int(*n) ? *n : "uint64";
    }

    expected<void> GoPrinter::if_chain(CodeWriter& w, Node<ConditionalExpr> c) {
        bool first = true;
        for (auto& blk : c.ref(a)->blocks) {
            auto cs = blk.as_any<ConditionalStatement>();
            if (cs && !is_default_cond(a, cs.ref(a)->condition)) {
                MAYBE(cond, expr(cs.ref(a)->condition));
                w.writeln(first ? "if " : "} else if ", cond, " {");
            }
            else {
                w.writeln(first ? "{" : "} else {");
            }
            first = false;
            auto sc = w.indent_scope();
            MAYBE_VOID(r, body(w, blk.ref(a)->body));
        }
        if (!first) {
            w.writeln("}");
        }
        return {};
    }

    // 値を捨てる文。呼び出しが無ければ何も出さない (warning は bind/unused_check)。
    expected<void> GoPrinter::discard(CodeWriter& w, Node<Expr> e) {
        if (!has_call(a, e) || replaced.contains(e.id())) {
            return {};
        }
        if (auto c = e.as_any<Call>(); c && (callee_fn(a, tables, c) || callee_method(a, tables, c))) {
            MAYBE(text, call(c));
            w.writeln(text);
            return {};
        }
        MAYBE(text, expr(e));
        w.writeln("_ = ", text);
        return {};
    }

    expected<void> GoPrinter::stmt(CodeWriter& w, Node<Statement> s) {
        if (auto e = s.as_any<Expr>(); e && !e.as_any<ConditionalExpr>()) {
            return discard(w, e);
        }
        if (auto c = s.as_any<If>()) {
            // lowering が組んだ分岐 (bit 順を target のバイト順で選ぶ群など)。
            return if_chain(w, c);
        }
        if (auto as = s.as_any<Assign>()) {
            auto r = as.ref(a);
            if (auto f = format_value(r->value); f && (!r->assignee.ref(a)->type || format_of(a, r->assignee.ref(a)->type) != f)) {
                return unexpect_loc_error(s, "assignment of a value of format {} to a variable of another type", name_of(a, f));
            }
            MAYBE(lhs, expr(r->assignee));
            MAYBE(rhs, expr(r->value));
            std::string op = r->op == BinaryOp::assign ? "=" : to_string(r->op, 1);
            w.writeln(lhs, " ", op, " ", convert(rhs, type_of(r->value), type_of(r->assignee)));
            return {};
        }
        if (auto def = s.as_any<VariableDefinition>()) {
            auto r = def.ref(a);
            auto name = names.of(ident_text(a, r->name));
            MAYBE(v, expr(r->value));
            if (auto n = bind::wrapped_literal(a, tables, r->value)) {
                v = n->text();  // `x := 1 << 8` は u8 の 0。Go は uint8(1 << 8) を断る
            }
            auto t = type_of(r->value);
            if (t.empty()) {
                // 型の無いリテラル (`v := 0`)。typer が x に付ける型と同じ規則
                // (bind::literal_int_type) で幅を決める。読めなければ uint64。
                t = literal_local_type(r->value);
                v = t + "(" + v + ")";
            }
            else if (is_go_int(t) && const_int(a, tables, r->value)) {
                v = t + "(" + v + ")";  // 定数の名前 (`k := K`)。Go の定数も型が無い
            }
            if (known(t)) {
                locals[name] = t;
            }
            else {
                locals.erase(name);
            }
            w.writeln(name, " := ", v);
            w.writeln("_ = ", name);
            return {};
        }
        if (auto as = s.as_any<Assert>()) {
            auto cond = as.ref(a)->expr;
            MAYBE(c, expr(cond));
            auto what = assert_error(names.in_text(unparse_node(a, cond)));
            auto last = strip_paren(a, cond);
            if (auto either = last.as_any<Binary>(); either && either.ref(a)->op == BinaryOp::logical_or) {
                last = strip_paren(a, either.ref(a)->right);
            }
            if (auto it = fit_checks.find(last.id()); it != fit_checks.end()) {
                auto to = strip_wrappers(a, it->second).as_any<IntType>();
                auto kind = to ? std::format("{}{}", to.ref(a)->is_signed ? "i" : "u", to.ref(a)->bit_size) : std::format("f{}", backend::codec::float_bits(a, it->second));
                what = std::format("errors.New({})", go_string(std::format("{} does not fit in {}", names.in_text(unparse_node(a, last.as_any<Available>().ref(a)->target)), kind)));
            }
            w.writeln("if !(", c, ") {");
            {
                auto sc = w.indent_scope();
                w.writeln(fail(what));
            }
            w.writeln("}");
            return {};
        }
        if (auto loop = s.as_any<Loop>()) {
            auto r = loop.ref(a);
            auto init = r->init.as_any<VariableDefinition>();
            auto step = r->step.as_any<Assign>();
            if (!init || (!step && r->step) || !r->condition) {
                return unexpect_loc_error(s, "only counting loops are supported");
            }
            auto name = names.of(ident_text(a, init.ref(a)->name));
            if (in_function || in_local_loop) {
                MAYBE_VOID(ok, checks(w, init.ref(a)->value));
            }
            MAYBE(v, expr(init.ref(a)->value));
            // fn の中では、型の付いた初期値 (`i := u8(0)`) はその型。lowering が組む
            // ループと型の無いリテラルは uint64 (既存の出力を変えない)。
            auto it = type_of(init.ref(a)->value);
            bool typed = (in_function || in_local_loop) && known(it) && is_go_int(it);
            auto init_text = typed ? v : "uint64(" + v + ")";
            locals[name] = typed ? it : "uint64";
            CodeWriter pre;
            CodeWriter step_pre;
            if (in_function || in_local_loop) {
                MAYBE_VOID(c_ok, checks(pre, r->condition));
                if (step) {
                    MAYBE_VOID(s_ok, checks(step_pre, step));
                }
            }
            MAYBE(cond, expr(r->condition));
            std::string step_text;  // 増分の無い `for i := 0; 条件; :` は空
            if (step) {
                MAYBE(sl, expr(step.ref(a)->assignee));
                MAYBE(sr, expr(step.ref(a)->value));
                auto sop = step.ref(a)->op;
                std::string op = sop == BinaryOp::assign ? "=" : to_string(sop, 1);
                step_text = " " + sl + " " + op + " " + convert(sr, type_of(step.ref(a)->value), locals[name]);
            }
            if (!pre.empty() || !step_pre.empty()) {
                leave_unless(pre, cond);  // 条件は回るたびに調べる
            }
            if (!step_pre.empty()) {
                // 増分の検査は、2 回目からの頭で (continue も通る)。
                auto next = names.of(derived_name("next", loop));
                w.writeln("for ", name, ", ", next, " := ", init_text, ", false; ; ", next, " = true {");
                auto sc = w.indent_scope();
                w.writeln("if ", next, " {");
                {
                    auto in = w.indent_scope();
                    w.write(std::move(step_pre));
                    w.writeln(step_text.substr(1));
                }
                w.writeln("}");
            }
            else {
                w.writeln("for ", name, " := ", init_text, "; ", pre.empty() ? cond : "", ";", step_text, " {");
            }
            {
                auto sc = w.indent_scope();
                w.write(std::move(pre));
                MAYBE_VOID(b, body(w, r->body));
            }
            w.writeln("}");
            return {};
        }
        if (auto ee = s.as_any<ExplicitError>()) {
            std::string msg = "error";
            if (auto lit = ee.ref(a)->message) {
                std::string decoded;
                if (futils::base64::decode(lit.ref(a)->binary_value, decoded)) {
                    msg = decoded;
                }
            }
            w.writeln(fail(std::format("errors.New({})", go_string(msg))));
            return {};
        }
        return unexpect_loc_error(s, "{} is not supported as a Go statement yet", kind_text(s.type()));
    }

    void leave_unless(CodeWriter& w, std::string_view cond) {
        w.writeln("if !(", cond, ") {");
        {
            auto sc = w.indent_scope();
            w.writeln("break");
        }
        w.writeln("}");
    }

    bool is_bool_type(Arena& a, Node<Type> t) {
        return t && strip_wrappers(a, t).as_any<BoolType>();
    }

    // fn の中の検査: 偽なら戻り値の型のゼロ値を返す (ADR 0033、ebm2go / ebm2rust と同じ)。
    expected<void> GoPrinter::check_or_return(CodeWriter& w, Node<Expr> cond) {
        MAYBE(c, expr(cond));
        w.writeln("if !(", c, ") {");
        {
            auto sc = w.indent_scope();
            w.writeln(fn_fails ? "return false, nil" : "return false");
        }
        w.writeln("}");
        return {};
    }

    // fn の本体の文。読み書きの無い文だけで、それ以外は stmt に任せる。
    expected<void> GoPrinter::fn_stmt(CodeWriter& w, Node<Statement> s) {
        if (!s.as_any<ConditionalExpr>() && !s.as_any<Loop>() && !s.as_any<RangeLoop>()) {
            MAYBE_VOID(ok, checks(w, s));
        }
        if (auto ret = s.as_any<Return>()) {
            auto e = ret.ref(a)->expr;
            if (!e) {
                if (!fn_return.empty()) {
                    return unexpect_loc_error(s, "return without a value in a fn that returns {}", fn_return);
                }
                w.writeln(fn_fails ? "return nil" : "return");
                return {};
            }
            if (fn_return.empty()) {
                return unexpect_loc_error(s, "return with a value in a fn without a return type");
            }
            if (auto f = format_value(e)) {
                return unexpect_loc_error(s, "return of a value of format {} from a fn that returns {}", name_of(a, f), fn_return);
            }
            MAYBE(v, as_type(e, fn_return));
            w.writeln("return ", v, fn_fails ? ", nil" : "");
            return {};
        }
        if (s.as_any<Break>()) {
            w.writeln("break");
            return {};
        }
        if (s.as_any<Continue>()) {
            w.writeln("continue");
            return {};
        }
        if (auto c = s.as_any<ConditionalExpr>()) {
            if (auto m = c.as_any<Match>()) {
                auto lowered = lowering::lower_match(lc, m);
                if (!lowered) {
                    return unexpect_loc_error(s, "cannot lower match to if");
                }
                c = lowered;
            }
            MAYBE_VOID(ok, check_conditions(w, c));
            return if_chain(w, c);
        }
        if (auto rl = s.as_any<RangeLoop>()) {
            // `for i in n:` は 0 から n - 1 まで。`for x in xs:` (配列) は要素を順に。
            auto r = rl.ref(a)->binding.ref(a);
            MAYBE_VOID(ok, checks(w, r->value));
            auto name = names.of(ident_text(a, r->name));
            if (auto range = strip_paren(a, r->value).as_any<Range>()) {
                MAYBE(head, range_head(name, range));
                w.writeln(head);
                {
                    auto sc = w.indent_scope();
                    MAYBE_VOID(b, body(w, rl.ref(a)->body));
                }
                w.writeln("}");
                return {};
            }
            MAYBE(n, expr(r->value));
            auto t = type_of(r->value);
            if (t.starts_with("[")) {
                locals[name] = t.substr(t.find(']') + 1);
                w.writeln("for _, ", name, " := range ", n, " {");
                {
                    auto sc = w.indent_scope();
                    MAYBE_VOID(b, body(w, rl.ref(a)->body));
                }
                w.writeln("}");
                return {};
            }
            if (known(t) && !is_go_int(t)) {
                return unexpect_loc_error(s, "for-in over {}", t);
            }
            if (!known(t) || !is_go_int(t)) {
                t = "uint64";
            }
            locals[name] = t;
            w.writeln("for ", name, " := ", t, "(0); ", name, " < ", convert(n, type_of(r->value), t), "; ", name, "++ {");
            {
                auto sc = w.indent_scope();
                MAYBE_VOID(b, body(w, rl.ref(a)->body));
            }
            w.writeln("}");
            return {};
        }
        if (auto loop = s.as_any<Loop>(); loop && !codec::loop_init(a, loop) && !loop.ref(a)->step) {
            CodeWriter pre;
            if (auto cond = loop.ref(a)->condition) {
                MAYBE_VOID(ok, checks(pre, cond));
                MAYBE(c, expr(cond));
                if (pre.empty()) {
                    w.writeln("for ", c, " {");
                }
                else {
                    w.writeln("for {");  // 条件は回るたびに調べる
                    leave_unless(pre, c);
                }
            }
            else {
                w.writeln("for {");
            }
            {
                auto sc = w.indent_scope();
                w.write(std::move(pre));
                MAYBE_VOID(b, body(w, loop.ref(a)->body));
            }
            w.writeln("}");
            return {};
        }
        if (auto as = s.as_any<Assert>(); as && fn_bool) {
            return check_or_return(w, as.ref(a)->expr);
        }
        return stmt(w, s);
    }

    // --- 言語内テスト ------------------------------------------------------
    //
    // 1 つの .bgn の test は、1 つの Go の関数の中の subtest になる (名前は .bgn のまま)。
    // 失敗しうる値は {prefix}Value[T] で持つ。

    std::string GoPrinter::position(NodeAny n) const {
        return go_string(std::format("{}:{}", test->file, a.header_at(n.id())->loc.line));
    }

    // format の値の field の Go の型。腕ごとに幅の違う field は struct の宣言と同じ幅になる。
    std::string GoPrinter::test_member_type(Node<MemberAccess> m) {
        auto base = m.ref(a)->base;
        auto fmt = base && base.ref(a)->type ? format_of(a, base.ref(a)->type) : Node<Format>{};
        if (!fmt) {
            return {};
        }
        if (auto* pl = member_place(m)) {
            return place_type(*pl, false);
        }
        GoPrinter g{.a = a, .tables = tables, .lc = lowering::Context{a, tables}};
        if (!set_members(g, fmt.ref(a)->body)) {
            return {};
        }
        auto it = g.members.find(std::string(ident_text(a, m.ref(a)->member)));
        return it == g.members.end() ? std::string{} : it->second;
    }

    // `for i in a..b:` / `a..=b` の先頭の行。i の型は両端の型。
    expected<std::string> GoPrinter::range_head(const std::string& name, Node<Range> range) {
        auto r = range.ref(a);
        if (!r->start || !r->end) {
            return unexpect_loc_error(range, "for-in over a range without {}", r->start ? "an end" : "a start");
        }
        MAYBE(from, expr(r->start));
        MAYBE(to, expr(r->end));
        auto from_type = type_of(r->start), to_type = type_of(r->end);
        for (auto& t : {from_type, to_type}) {
            if (known(t) && !is_go_int(t)) {
                return unexpect_loc_error(range, "for-in over a range of {}", t);
            }
        }
        auto t = known(from_type) ? from_type : to_type;
        if (known(from_type) && known(to_type) && from_type != to_type) {
            if (from_type.starts_with("u") != to_type.starts_with("u")) {
                return unexpect_loc_error(range, "for-in over a range from {} to {}", from_type, to_type);
            }
            auto width = [](std::string_view t) { return t.substr(t.find("int") + 3); };
            auto wider = [&](std::string_view l, std::string_view r) { return l.size() != r.size() ? l.size() > r.size() : l > r; };
            t = wider(width(to_type), width(from_type)) ? to_type : from_type;
        }
        auto low = const_int(a, tables, r->start);
        if (!known(t)) {
            t = low && low->negative ? "int64" : "uint64";
        }
        if (low && low->negative && t.starts_with("u")) {
            return unexpect_loc_error(range, "for-in over a range from a negative value to {}", t);
        }
        locals[name] = t;
        from = convert(from, from_type, t);
        to = convert(to, to_type, t);
        if (r->op != BinaryOp::range_inclusive) {
            return std::format("for {} := {}({}); {} < {}; {}++ {{", name, t, from, name, to, name);
        }
        // 型の最大値で終わると i <= b はずっと真なので、b を回した後で止める。
        auto more = names.of(derived_name("more", range));
        return std::format("for {}, {} := {}({}), {}({}) <= {}; {}; {}, {} = {}+1, {} < {} {{", name, more, t, from, t, from, to, more, name, more, name, name, to);
    }

    // 失敗しうる値を、失敗したかどうかを見ずに綴る。
    expected<std::string> GoPrinter::fallible(Node<Expr> e) {
        e = strip_paren(a, e);
        if (auto r = e.as_any<Reference>()) {
            return names.of(ident_text(a, r.ref(a)->name));
        }
        auto c = e.as_any<Call>();
        auto args = c ? c.ref(a)->arguments.ref(a) : decltype(c.ref(a)->arguments.ref(a)){};
        if (!args || args->arguments.size() != 1) {
            return unexpect_loc_error(e, "{} as a value that may fail", kind_text(e.type()));
        }
        MAYBE(format, type_name(e.ref(a)->type));
        if (auto callee = format_of(a, e.ref(a)->type)) {
            if (auto bits = lowering::bits_without_codec(lc, callee)) {
                return unexpect_loc_error(e, "{}", lowering::no_codec_message(name_of(a, callee), *bits));
            }
        }
        auto arg = strip_paren(a, args->arguments[0].ref(a)->value);
        std::string bytes;
        if (auto lit = arg.as_any<StrLiteral>()) {
            if (!futils::base64::decode(lit.ref(a)->binary_value, bytes)) {
                return unexpect_loc_error(arg, "string literal that cannot be decoded");
            }
            bytes = "[]byte(" + go_bytes(bytes) + ")";
        }
        else {
            MAYBE(v, as_type(arg, "[]uint8"));
            bytes = std::move(v);
        }
        return std::format("{}Decode((*{}).DecodeSlice, {})", test->prefix, format, bytes);
    }

    // Go の `==` で比べられない値の比較。普通の比較でよければ空。
    expected<std::string> GoPrinter::test_equal(Node<Binary> b) {
        auto r = b.ref(a);
        std::string_view no = r->op == BinaryOp::equal ? "" : "!";
        auto lf = format_value(r->left);
        auto rf = format_value(r->right);
        if (lf || rf) {
            if (lf != rf) {
                return unexpect_loc_error(b, "comparing a value of format {} with something else", name_of(a, lf ? lf : rf));
            }
            auto value = [&](Node<Expr> e) -> expected<std::string> {
                MAYBE(v, sub(e, precedence::unary_operand<GoPrec>()));
                return (e.ref(a)->type.as_any<FallibleType>() ? "*" : "") + v;
            };
            MAYBE(l, value(r->left));
            MAYBE(rt, value(r->right));
            return std::format("{}reflect.DeepEqual({}, {})", no, l, rt);
        }
        auto lt = type_of(r->left);
        auto rt = type_of(r->right);
        if (!lt.starts_with("[") && !rt.starts_with("[")) {
            return std::string{};
        }
        auto elem = [](std::string_view t) { return t.starts_with("[") ? t.substr(t.find(']') + 1) : std::string_view{}; };
        if (elem(lt) == "uint8" && elem(rt) == "uint8") {
            MAYBE(l, as_type(r->left, "[]uint8"));
            MAYBE(rv, as_type(r->right, "[]uint8"));
            return std::format("{}bytes.Equal({}, {})", no, l, rv);
        }
        if (lt == rt && !lt.starts_with("[]")) {
            MAYBE(l, expr(r->left));
            MAYBE(rv, expr(r->right));
            return std::format("{}reflect.DeepEqual({}, {})", no, l, rv);
        }
        return unexpect_loc_error(b, "comparing {} with {}", lt, rt);
    }

    expected<void> GoPrinter::test_stmt(CodeWriter& w, Node<Statement> s) {
        test_at = position(s);
        MAYBE_VOID(ok, checks(w, s));
        if (auto def = s.as_any<VariableDefinition>()) {
            auto r = def.ref(a);
            auto name = names.of(ident_text(a, r->name));
            if (locals.contains(name)) {
                return unexpect_loc_error(s, "variable {} is defined more than once in a test", ident_text(a, r->name));
            }
            if (!r->value.ref(a)->type.as_any<FallibleType>()) {
                MAYBE_VOID(ok, stmt(w, s));
                locals.try_emplace(name, unknown_type);
                return {};
            }
            MAYBE(v, fallible(r->value));
            locals[name] = type_of(r->value);
            w.writeln(name, " := ", v);
            w.writeln("_ = ", name);
            return {};
        }
        auto as = s.as_any<Assert>();
        auto cond = as ? as.ref(a)->expr : s.as_any<Expr>();
        if (!cond) {
            return unexpect_loc_error(s, "{} in a test", kind_text(s.type()));
        }
        MAYBE(c, expr(cond));
        w.writeln("if !(", c, ") {");
        {
            auto sc = w.indent_scope();
            std::string format = "%s: check failed: %s";
            std::string args = position(cond) + ", " + go_string(unparse_node(a, cond));
            // 比較なら両辺の値も出す。両辺とももう評価した後なので、ここで新しく失敗することはない。
            if (auto b = strip_paren(a, cond).as_any<Binary>(); b && is_compare(b.ref(a)->op)) {
                for (auto side : {b.ref(a)->left, b.ref(a)->right}) {
                    if (strip_paren(a, side).as_any<Literal>() || const_uint(a, tables, side) || !known(type_of(side)) || type_of(side).empty()) {
                        continue;
                    }
                    MAYBE(v, expr(side));
                    format += "\n\t%s = %v";
                    args += ", " + go_string(unparse_node(a, side)) + ", " + v;
                }
            }
            w.writeln("t.Errorf(", go_string(format), ", ", args, ")");
        }
        w.writeln("}");
        return {};
    }

    // --- codec -------------------------------------------------------------

    // その format が decode / encode で受け取る state 変数 (Requirements から、id 順)。
    std::vector<Node<StateVariable>> state_params(SideTables& tables, Node<Format> fmt, bool decode) {
        std::vector<Node<StateVariable>> out;
        auto* req = fmt ? tables.table<Requirements>().get(fmt) : nullptr;
        if (!req) {
            return out;
        }
        for (auto* v : {decode ? &req->decode_state_read : &req->encode_state_read,
                        decode ? &req->decode_state_write : &req->encode_state_write}) {
            for (auto sv : *v) {
                if (std::find(out.begin(), out.end(), sv) == out.end()) {
                    out.push_back(sv);
                }
            }
        }
        std::ranges::sort(out, [](auto l, auto r) { return l.id() < r.id(); });
        return out;
    }

    // その format の decode / encode が今の位置を要るか (input.align を自分か
    // 入れ子が使う)。要るときだけ *Impl の形にして位置を引数で渡す。
    bool needs_position(SideTables& tables, Node<Format> fmt, bool decode) {
        auto* req = fmt ? tables.table<Requirements>().get(fmt) : nullptr;
        return req && (decode ? req->decode_offset : req->encode_offset);
    }

    // `, HeaderState` (呼ぶ側の引数) / `, HeaderState *FrameHeaderState` (受ける側)。
    // state 変数の引数名。型名 (CamelCase) と衝突しないよう snake_case のまま。
    std::string state_name(Arena& a, Node<StateVariable> sv) {
        return local_name(name_of(a, sv));
    }

    std::string state_args(Arena& a, const std::vector<Node<StateVariable>>& v) {
        std::string out;
        for (auto sv : v) {
            out += ", " + state_name(a, sv);
        }
        return out;
    }

    // 読んでいる入力の at から n バイト (to_end なら終わりまで) を返す関数。入口と `input = data` で
    // 作り、入れ子へ渡す。
    constexpr std::string_view input_at_type = " func(at, n int64, toEnd bool) ([]byte, error)";

    // その本体。入力は buf の begin から後ろの全部。
    std::vector<std::string> input_at_lines(const std::string& begin) {
        const bool whole = begin == "0";
        std::vector<std::string> lines{
            whole ? "\tsize := int64(len(buf))" : "\tsize := int64(len(buf) - " + begin + ")",
            "\tif toEnd {",
            "\t\tn = size - at",
            "\t}",
            "\tif at < 0 || n < 0 || at > size || n > size-at {",
            "\t\treturn nil, io.ErrUnexpectedEOF",
            "\t}",
        };
        if (!whole) {
            lines.push_back("\tat += int64(" + begin + ")");
        }
        lines.push_back("\treturn buf[at : at+n : at+n], nil");
        return lines;
    }

    using Walker = codec::Walker<struct GoCodec>;

    // 本体を 1 つの口に展開する。
    struct GoCodec : Walker {
        GoPrinter& p;
        CodeWriter& w;
        Mode mode;
        IndentStack ind;
        // 絶対位置 (公開の口を呼んだ時点が 0。subrange の中でも戻さない) の材料。
        // 位置の要らない format では空で、何も綴らない。
        //   base  slice は buf[0] の位置、append は len(out) に足すと位置になる値
        //   pos   reader が読んだバイト数 (*int)
        // count は out がそのまま位置なので要らない。
        std::string base;
        std::string pos;
        // 入力全体から切り出す関数の名前 (lowering/offset_range)。要らない format では空。
        std::string input_at;

        GoCodec(GoPrinter& p, CodeWriter& w, Mode m)
            : Walker(p.a, p.tables), p(p), w(w), mode(m), ind(w) {
            counting = m == Mode::count;
        }

        // ---- 小道具 ----

        void block(std::string_view head, std::string_view line) {
            w.writeln(head, " {");
            {
                auto s = w.indent_scope();
                w.writeln(line);
            }
            w.writeln("}");
        }

        // encode: バイト列 (スライスか文字列の綴り) を足す。count の口では長さだけ足す。
        void put_bytes(std::string_view bytes) {
            if (mode == Mode::count) {
                w.writeln("out += len(", bytes, ")");
                return;
            }
            w.writeln("out = append(out, ", bytes, "...)");
        }

        // ここまでに書いた (数えた) バイト数の綴り。
        std::string_view written() const {
            return mode == Mode::count ? "out" : "len(out)";
        }

        // スライスの口: 残りが n バイト以上あること。
        void need(std::string_view n) {
            block(std::format("if len(buf)-*off < {}", n), "return " + short_err());
        }

        // reader の口: dst を埋める。
        void read_full(std::string_view dst) {
            block(std::format("if _, err := io.ReadFull(r, {}); err != nil", dst), "return " + read_err());
            advance(std::format("len({})", dst));
        }

        // reader の口: 読んだ分だけ位置を進める。
        void advance(std::string_view n) {
            if (!pos.empty()) {
                w.writeln("*", pos, " += ", n);
            }
        }

        // 今の位置の綴り。持っていなければ空。
        std::string position() const {
            switch (mode) {
                case Mode::slice:
                    return base.empty() ? "" : base == "0" ? "*off" : base + " + *off";
                case Mode::reader:
                    return pos.empty() ? "" : "*" + pos;
                case Mode::append:
                    return base.empty() ? "" : base == "0" ? "len(out)" : base + " + len(out)";
                case Mode::count:
                    return "out";
            }
            return "";
        }

        // 今の位置から始まる部分範囲の base を作る。位置の要らない format では空。
        std::string sub_base(NodeAny origin) {
            auto at = position();
            if (at.empty()) {
                return {};
            }
            auto name = p.names.of(derived_name("base", origin));
            w.writeln(name, " := ", at);
            w.writeln("_ = ", name);
            return name;
        }

        // 足りないときのエラー。どの field かは walker が決める (ebm2go と同じ文言)。
        std::string short_err() {
            return std::format("errors.New({})", go_string("not enough data to read for field \"" + where() + "\""));
        }

        // reader の読み込みに失敗したときのエラー。元のエラー (io.EOF など) は
        // errors.Is で辿れるよう %w で包む。
        std::string read_err() {
            return std::format("fmt.Errorf({}, err)", go_string("read field \"" + where() + "\": %w"));
        }

        // reader から n バイト読み、dst ([]byte) に入れる。n は入力から来るので、
        // 一度に確保せず 64 KiB ずつ伸ばす。パッケージ直下に routine を置かない
        // (生成ファイルを同じパッケージに複数置けるように) ので、その場に展開する。
        void read_n(std::string_view dst, std::string_view n) {
            w.writeln("var ", dst, " []byte");
            w.writeln("{");
            {
                auto s = w.indent_scope();
                w.writeln("want := ", n);
                block("if want < 0", "return " + short_err());
                w.writeln("for len(", dst, ") < want {");
                {
                    auto s2 = w.indent_scope();
                    w.writeln("k := want - len(", dst, ")");
                    block("if k > 1<<16", "k = 1 << 16");
                    w.writeln("old := len(", dst, ")");
                    w.writeln(dst, " = append(", dst, ", make([]byte, k)...)");
                    read_full(std::string(dst) + "[old:]");
                }
                w.writeln("}");
            }
            w.writeln("}");
        }


        std::string ref_name(Node<Expr> e) {
            auto r = p.expr(e);
            return r ? *r : std::string("?");
        }

        // 順の指定の位置。実行時に決まる順を読む field のために endian<id> (little なら true) を置く。
        // 値は代入の位置で 1 度だけ評価する。指定は bind の EndianScope が決めた block の中だけに
        // 効き、変数もその block に置くので範囲が一致する (nast2ts の directive と同じ)。
        expected<void> directive(Node<Statement> s) {
            auto so = s.as_any<SpecifyOrder>();
            if (!so || so.ref(a)->name != "input.endian") {
                return {};
            }
            auto* var = lowering::lower_endian_variable(lc, so);
            if (!var) {
                return {};
            }
            auto little = lowering::is_little_value(lc, var->value);
            if (!little) {
                return unexpect_loc_error(s, "input.endian set to {} (only config.endian.big / little / native, a bool, and conditionals of them are supported)",
                                          unparse_node(a, var->value));
            }
            MAYBE(v, p.expr(little));
            auto name = p.names.of(ident_text(a, var->name));
            p.locals[name] = "bool";
            w.writeln(name, " := ", v);
            w.writeln("_ = ", name);
            return {};
        }

        // ---- Walker の既定の無い口 ----

        // 式の中では失敗を返せないので、読む前に確かめる。
        Node<Expr> member_is_present(Node<Expr> e) {
            return p.is_present_expr(e);
        }

        Node<Expr> float_fits(Node<Expr> value, Node<Type> to) {
            return p.float_fits(value, to);
        }

        expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
            return p.failing_call(w, c, skip);
        }

        expected<void> emit_statement(Node<Statement> s) {
            return p.stmt(w, s);
        }

        expected<void> local_loop(Node<Statement> s) {
            p.in_local_loop = true;
            p.loop_in_format = current_fn.empty();
            auto r = p.fn_stmt(w, s);
            p.in_local_loop = false;
            p.loop_in_format = false;
            return r;
        }

        expected<void> emit_body(Node<Body> b) {
            return p.body(w, b);
        }

        Node<Expr> temp_target(Node<Field> f) {
            auto name = p.names.of(derived_name("pad", f));
            auto t = p.type_name(f.ref(a)->type);
            w.writeln("var ", name, " ", t ? *t : "uint8");
            w.writeln("_ = ", name);
            if (t) {
                p.locals[name] = *t;
            }
            return builder(f).ref(derived_name("pad", f), f.ref(a)->type);
        }

        // encode で名前の無い field の値。期待値があればそれ、無ければ 0。
        expected<Node<Expr>> preset_target(Node<Field> f) {
            auto ref = temp_target(f);
            if (auto ex = field_args(a, f).expected) {
                auto name = p.names.of(derived_name("pad", f));
                auto to = p.locals[name];
                MAYBE(str, p.string_text(ex));
                if (str && to.starts_with("[]")) {
                    w.writeln(name, " = []byte(", *str, ")");
                }
                else if (str && to.starts_with("[")) {
                    w.writeln("copy(", name, "[:], ", *str, ")");  // 長さの違いは後の検査が断る
                }
                else {
                    MAYBE(v, p.expr(ex));
                    w.writeln(name, " = ", convert(v, p.type_of(ex), to));
                }
            }
            return ref;
        }

        // decode: 個数 * 要素のバイト数が Go の int に収まるか。収まらない長さの入力は無い。
        // u16 までの個数はどの幅の int でも収まる。
        expected<void> check_size(Node<Expr> nbytes) {
            auto mul = strip_paren(a, nbytes).as_any<Binary>();
            auto size = mul && mul.ref(a)->op == BinaryOp::mul ? const_uint(a, tables, mul.ref(a)->right) : std::nullopt;
            if (!size || *size < 2) {
                return {};
            }
            auto count = strip_paren(a, mul.ref(a)->left);
            auto from = count;
            if (auto c = from.as_any<Cast>(); c && c.ref(a)->arguments.ref(a)->arguments.size() == 1) {
                from = c.ref(a)->arguments.ref(a)->arguments[0].ref(a)->value;
            }
            if (auto bits = int_bits_of(p.type_of(from)); bits == 8 || bits == 16) {
                return {};
            }
            MAYBE(text, p.sub(count, precedence::operand_need<GoPrec>(BinaryOp::grater, precedence::Side::left)));
            if (p.type_of(count) != "uint64") {
                text = "uint64(" + text + ")";
            }
            block(std::format("if {} > math.MaxInt/{}", text, *size), "return " + short_err());
            return {};
        }

        // decode: nbytes (式) か fixed (定数) バイトを手元に揃え、その名前を返す。
        expected<Node<Expr>> acquire(Node<Field> f, Node<Expr> nbytes, std::uint64_t fixed) {
            auto name = p.names.of(derived_name("in", f));
            std::string n;
            if (nbytes) {
                MAYBE(text, p.expr(nbytes));
                n = p.names.of(derived_name("n", f));
                MAYBE_VOID(r, check_size(nbytes));
                w.writeln(n, " := int(", text, ")");
            }
            if (mode == Mode::slice) {
                auto count = nbytes ? n : std::to_string(fixed);
                if (nbytes) {
                    block(std::format("if {} < 0 || len(buf)-*off < {}", n, n), "return " + short_err());
                }
                else {
                    need(count);
                }
                w.writeln(name, " := buf[*off : *off+", count, "]");
                w.writeln("*off += ", count);
                p.locals[name] = "[]uint8";
            }
            else if (!nbytes) {
                w.writeln("var ", name, " [", std::to_string(fixed), "]byte");
                read_full(name + "[:]");
                p.locals[name] = std::format("[{}]uint8", fixed);
            }
            else {
                read_n(name, n);
                p.locals[name] = "[]uint8";
            }
            return builder(f).ref(derived_name("in", f));
        }

        // encode: 書くバイトの置き場所。
        expected<Node<Expr>> declare_out(Node<Field> f, Node<Expr> nbytes, std::uint64_t fixed) {
            auto name = p.names.of(derived_name("out", f));
            if (nbytes) {
                MAYBE(text, p.expr(nbytes));
                w.writeln(name, " := make([]byte, int(", text, "))");
                p.locals[name] = "[]uint8";
            }
            else {
                w.writeln("var ", name, " [", std::to_string(fixed), "]byte");
                p.locals[name] = std::format("[{}]uint8", fixed);
            }
            return builder(f).ref(derived_name("out", f));
        }

        expected<void> flush(Node<Expr> buf, std::size_t from, Node<Expr> count) {
            MAYBE(b, p.expr(buf));
            MAYBE(c, p.expr(count));
            w.writeln("out = append(out, ", b, "[", std::to_string(from), ":", std::to_string(from), "+", c, "]...)");
            return {};
        }

        // count の口: 書くはずのバイト数を足す。
        expected<void> count_bytes(Node<Expr> n) {
            MAYBE(text, p.expr(n));
            w.writeln("out += ", n.as_any<IntLiteral>() ? text : "int(" + text + ")");
            return {};
        }

        expected<void> declare_group_buffer(Node<Expr> buf, std::uint64_t max_bytes) {
            auto name = ref_name(buf);
            w.writeln("var ", name, " [", std::to_string(max_bytes), "]byte");
            w.writeln("_ = ", name);
            p.locals[name] = std::format("[{}]uint8", max_bytes);
            return {};
        }

        expected<void> fetch_into(Node<Expr> buf, std::size_t from, std::size_t n) {
            auto name = ref_name(buf);
            auto range = std::format("{}[{}:{}]", name, from, from + n);
            if (mode == Mode::slice) {
                need(std::to_string(n));
                w.writeln("copy(", range, ", buf[*off:*off+", std::to_string(n), "])");
                w.writeln("*off += ", std::to_string(n));
                return {};
            }
            read_full(range);
            return {};
        }

        expected<void> allocate(Node<Expr> target, Node<ArrayType> arr, Node<Expr> count) {
            MAYBE(t, p.expr(target));
            MAYBE(tn, p.type_name(arr));
            MAYBE(n, p.expr(count));
            w.writeln(t, " = make(", tn, ", int(", n, "))");
            return {};
        }

        expected<void> check_count(Node<Expr> target, Node<Expr> count) {
            MAYBE(t, p.expr(target));
            MAYBE(n, p.expr(count));
            block(std::format("if len({}) != int({})", t, n),
                  p.fail(assert_error(("length of " + (current_field ? std::string(name_of(a, current_field)) : t) + " matches " + p.names.in_text(unparse_node(a, count))))));
            return {};
        }

        // 入れ子 format を読む / 書く。呼ぶ先が state を受け取るなら、自分が
        // 受け取ったものをそのまま渡す (Requirements が親へ伝播させてある)。
        expected<void> call_nested(NodeAny origin, std::string_view target, Node<Format> callee) {
            if (auto bits = lowering::bits_without_codec(lc, callee)) {
                return unexpect_loc_error(origin, "{}", lowering::no_codec_message(name_of(a, callee), *bits));
            }
            auto states = state_args(a, state_params(tables, callee, decode));
            if (mode != Mode::count && needs_position(tables, callee, decode)) {
                auto& at = mode == Mode::reader ? pos : base;
                if (at.empty()) {
                    // Requirements に載らない使い方 (fn encode の output.put(x) など)。
                    return unexpect_loc_error(origin, "nested format needs the stream position, which is not tracked here");
                }
                states = ", " + at + states;
            }
            if (decode && lowering::reads_at_offset(lc, callee)) {
                if (input_at.empty()) {
                    return unexpect_loc_error(origin, "nested format reads a field at an offset, which is not tracked here");
                }
                states = ", " + input_at + states;
            }
            switch (mode) {
                case Mode::slice:
                    block(std::format("if err := {}.{}(buf, off{}); err != nil", target, states.empty() ? "DecodeSlice" : "decodeSliceImpl", states), "return err");
                    break;
                case Mode::reader: {
                    auto fn = states.empty() ? "Read" : "readImpl";
                    if (!pos.empty() && !needs_position(tables, callee, decode)) {
                        // 呼ぶ先は位置を数えない。読んだ量は LimitedReader の残りの減りで知る
                        // (呼ぶ先の形を変えず、数えるための型も持ち込まない)。
                        w.writeln("{");
                        {
                            auto s = w.indent_scope();
                            w.writeln("lr := &io.LimitedReader{R: r, N: math.MaxInt64}");
                            block(std::format("if err := {}.{}(lr{}); err != nil", target, fn, states), "return err");
                            advance("int(math.MaxInt64 - lr.N)");
                        }
                        w.writeln("}");
                        break;
                    }
                    block(std::format("if err := {}.{}(r{}); err != nil", target, fn, states), "return err");
                    break;
                }
                case Mode::append:
                    block(std::format("if out, err = {}.{}(out{}); err != nil", target, states.empty() ? "Append" : "appendImpl", states), "return nil, err");
                    break;
                case Mode::count:
                    block(std::format("if out, err = {}.encodedSize(out{}); err != nil", target, states), "return 0, err");
                    break;
            }
            return {};
        }

        expected<void> nested(Node<Field> f, Node<Expr> target) {
            if (!target) {
                MAYBE_VOID(named, p.type_name(f.ref(a)->type));
                target = temp_target(f);
            }
            MAYBE(t, p.expr(target));
            return call_nested(f, t, format_of(a, f.ref(a)->type));
        }

        expected<void> nested_array(Node<Field> f, Node<ArrayType> arr, Node<Expr> target) {
            if (!target) {
                return unexpect_loc_error(f, "unnamed array of formats");
            }
            MAYBE(t, p.expr(target));
            auto len = arr.ref(a)->length;
            auto i = p.names.of(derived_name("i", f));
            bool fixed = const_uint(a, tables, len).has_value();
            if (fixed) {
                w.writeln("for ", i, " := range ", t, " {");
                {
                    auto s = w.indent_scope();
                    MAYBE_VOID(r, call_nested(f, t + "[" + i + "]", format_of(a, arr.ref(a)->element_type)));
                }
                w.writeln("}");
                return {};
            }
            MAYBE(n, p.expr(len));
            if (!decode) {
                MAYBE_VOID(r, check_count(target, len));
                w.writeln("for ", i, " := range ", t, " {");
                {
                    auto s = w.indent_scope();
                    MAYBE_VOID(r, call_nested(f, t + "[" + i + "]", format_of(a, arr.ref(a)->element_type)));
                }
                w.writeln("}");
                return {};
            }
            // 入力から来た数で先に確保しない。読めた分だけ足す。
            MAYBE(elem, p.type_name(arr.ref(a)->element_type));
            w.writeln(t, " = nil");
            auto e = p.names.of(derived_name("e", f));
            auto count = "int(" + n + ")";
            if (auto lt = p.type_of(len); lt != "uint8" && lt != "uint16") {
                // 負の個数と、int に収まらない個数を 0 回の loop にしない。
                block(std::format("if {} < 0", count), "return " + short_err());
            }
            w.writeln("for ", i, " := 0; ", i, " < ", count, "; ", i, "++ {");
            {
                auto s = w.indent_scope();
                w.writeln("var ", e, " ", elem);
                MAYBE_VOID(r, call_nested(f, e, format_of(a, arr.ref(a)->element_type)));
                w.writeln(t, " = append(", t, ", ", e, ")");
            }
            w.writeln("}");
            return {};
        }

        // 読み残しは失敗。余りを許す形式は、最後に rest :[..]u8 と書いて受ける。
        void check_rest() {
            block("if *off != len(buf)", p.fail(std::format("errors.New({})", go_string(std::format("data is left after field \"{}\" in its subrange", where())))));
        }

        // `input = input.subrange(n, at)`: どちらの口も、切り出したスライスを読む。外の位置は動かない。
        template <class Inner>
        expected<void> subrange_at(Node<Field> f, Node<Expr> len, Node<Expr> at, Inner&& inner) {
            if (!decode) {
                w.writeln(p.fail(std::format("errors.New({})", go_string(std::format("field \"{}\" is read at an offset and cannot be encoded", where())))));
                return {};
            }
            if (input_at.empty()) {
                return unexpect_loc_error(f, "input.subrange with an offset is not supported here");
            }
            const bool to_end = static_cast<bool>(strip_paren(a, len).as_any<Range>());
            MAYBE_VOID(checked, check_length(f, at, "subrange offset"));
            MAYBE(start, p.expr(at));
            std::string n = "0";
            if (!to_end) {
                MAYBE_VOID(checked, check_length(f, len, "subrange length"));
                MAYBE(nt, p.expr(len));
                n = nt;
            }
            auto at_name = p.names.of(derived_name("at", f));
            auto sub_off = p.names.of(derived_name("subOff", f));
            w.writeln("{");
            ind.enter();
            w.writeln(at_name, " := int64(", start, ")");
            w.writeln("buf, err := ", input_at, "(", at_name, ", int64(", n, "), ", to_end ? "true" : "false", ")");
            block("if err != nil", "return " + read_err());
            auto saved_base = base;
            auto saved_mode = mode;
            if (!position().empty()) {  // 中の位置は at から数える
                base = p.names.of(derived_name("base", f));
                w.writeln(base, " := int(", at_name, ")");
                w.writeln("_ = ", base);
            }
            w.writeln(sub_off, " := 0");
            w.writeln("off := &", sub_off);
            w.writeln("_, _ = buf, off");
            mode = Mode::slice;
            auto r = inner();
            mode = saved_mode;
            base = saved_base;
            if (!r) {
                return r;
            }
            if (!to_end) {
                check_rest();
            }
            ind.leave();
            w.writeln("}");
            return {};
        }

        // `input = data`: data のバイト列を、新しい入力としてスライスの口で読む。今の位置は動かない。
        template <class Inner>
        expected<void> bytes_range(Node<Field> f, Node<Expr> data, Inner&& inner) {
            MAYBE(bytes, p.as_type(data, "[]uint8"));
            auto sub_off = p.names.of(derived_name("subOff", f));
            w.writeln("{");
            ind.enter();
            w.writeln("buf := ", bytes);
            w.writeln(sub_off, " := 0");
            w.writeln("off := &", sub_off);
            w.writeln("_, _ = buf, off");
            auto saved = mode;
            auto saved_base = std::exchange(base, "0");  // 中の位置は data の先頭から数える
            auto saved_input_at = input_at;
            auto callee = format_of(a, strip_arrays(a, strip_wrappers(a, f.ref(a)->type)));
            if (callee && lowering::reads_at_offset(lc, callee)) {  // 部分範囲の offset も
                input_at = p.names.of(derived_name("inputAt", f));
                w.writeln(input_at, " :=", input_at_type, " {");
                for (auto line : input_at_lines("0")) {
                    w.writeln(line);
                }
                w.writeln("}");
            }
            mode = Mode::slice;
            auto r = inner();
            mode = saved;
            input_at = std::move(saved_input_at);
            base = std::move(saved_base);
            if (!r) {
                return r;
            }
            check_rest();
            ind.leave();
            w.writeln("}");
            return {};
        }

        // encode: x を別のスライスに書き、長さの検査が全部済んでから data とその長さに入れる。
        // count の口では x の長さだけを求め、値は変えない。
        template <class Inner>
        expected<void> make_bytes(const lowering::FromBytes& plan, Inner&& inner) {
            const bool count = mode == Mode::count;
            auto made = p.names.of(derived_name(count ? "size" : "bytes", plan.field));
            w.writeln("var ", made, count ? " int" : " []byte");
            w.writeln("{");
            {
                auto s = w.indent_scope();
                w.writeln("out := ", count ? "0" : "[]byte{}");
                auto saved_base = std::exchange(base, "0");
                auto r = inner();
                base = std::move(saved_base);
                if (!r) {
                    return r;
                }
                w.writeln(made, " = out");
            }
            w.writeln("}");
            auto size = count ? made : "len(" + made + ")";
            auto data_name = std::string(name_of(a, plan.data));
            auto refuse = [&](std::string cond, std::string why) {
                block("if " + cond, p.fail(std::format("errors.New({})", go_string(std::format("field \"{}\": {}", where(), why)))));
            };
            if (plan.fixed) {
                refuse(std::format("{} != {}", size, *plan.fixed), "the bytes it is written to do not fit the length of " + data_name);
            }
            if (plan.length_expr) {
                MAYBE(n, p.expr(plan.length_expr));
                refuse(std::format("{} != int({})", size, n), std::format("the bytes it is written to do not fit the length of {} ({}), which an encode does not set", data_name, p.names.in_text(unparse_node(a, plan.length_expr))));
            }
            if (plan.length) {
                auto type = strip_wrappers(a, plan.length.ref(a)->type).as_any<IntType>().ref(a);
                auto bits = type->bit_size - (type->is_signed ? 1 : 0);
                if (bits < 63) {
                    refuse(std::format("uint64({}) > {}", size, (std::uint64_t(1) << bits) - 1), std::format("the bytes it is written to are longer than {} can hold", name_of(a, plan.length)));
                }
            }
            if (count) {
                p.made_data[plan.data.id()] = size;
                if (plan.length) {
                    p.made_length[plan.length.id()] = size;
                }
                return {};
            }
            if (plan.length) {
                MAYBE(n, p.expr(lowering::field_ref(lc, plan.length)));
                MAYBE(t, p.type_name(plan.length.ref(a)->type));
                w.writeln(n, " = ", t, "(", size, ")");
            }
            auto data = lowering::field_ref(lc, plan.data);
            MAYBE(d, p.expr(data));
            if (plan.fixed) {
                w.writeln("copy(", d, "[:], ", made, ")");
            }
            else {
                w.writeln(d, " = ", made);
            }
            return {};
        }

        expected<void> count_made(Node<Field> data) {
            w.writeln("out += ", p.made_data.at(data.id()));
            return {};
        }

        // `input = input.subrange(n)`: n バイトの部分範囲を作り、inner をその中で
        // スライスの口として綴る。reader の口は n バイトを読んでからスライスに
        // する。append / count の口は書いた (数えた) 長さが n と合うかを確かめる。
        // at があれば、入力全体の at から読む。
        template <class Inner>
        expected<void> subrange(Node<Field> f, Node<Expr> len, Node<Expr> at, Inner&& inner) {
            if (at) {
                return subrange_at(f, len, at, inner);
            }
            MAYBE_VOID(checked, check_length(f, len, "subrange length"));
            MAYBE(n, p.expr(len));
            auto nv = p.names.of(derived_name("sub", f));
            auto sub_off = p.names.of(derived_name("subOff", f));
            w.writeln("{");
            ind.enter();
            if (!decode) {
                auto start = p.names.of(derived_name("start", f));
                w.writeln(start, " := ", written());
                MAYBE_VOID(r, inner());
                block(std::format("if {}-{} != int({})", written(), start, n),
                      p.fail(assert_error("length of " + std::string(name_of(a, f)) + " matches " + p.names.in_text(unparse_node(a, len)))));
                ind.leave();
                w.writeln("}");
                return {};
            }
            w.writeln(nv, " := int(", n, ")");
            // 部分範囲の中の位置は外から続ける (ADR 0038)。
            auto saved_base = base;
            auto inner_base = sub_base(f);
            if (mode == Mode::slice) {
                block(std::format("if {} < 0 || len(buf)-*off < {}", nv, nv), "return " + short_err());
                auto outer = p.names.of(derived_name("outer", f));
                w.writeln(outer, " := off");
                w.writeln("buf := buf[*off : *off+", nv, "]");
                w.writeln(sub_off, " := 0");
                w.writeln("off := &", sub_off);
                w.writeln("_, _ = buf, off");
                base = inner_base;
                MAYBE_VOID(r, inner());
                base = saved_base;
                check_rest();
                w.writeln("*", outer, " += ", nv);
            }
            else {
                auto bytes_name = p.names.of(derived_name("subBytes", f));
                read_n(bytes_name, nv);
                w.writeln("buf := ", bytes_name);
                w.writeln(sub_off, " := 0");
                w.writeln("off := &", sub_off);
                w.writeln("_, _ = buf, off");
                mode = Mode::slice;
                base = inner_base;
                auto r = inner();
                base = saved_base;
                mode = Mode::reader;
                if (!r) {
                    return r;
                }
                check_rest();
            }
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 要素の配列。要素を 1 つずつ読み書きし、要素も配列なら繰り返す。depth は名前を分ける。
        expected<void> array_elements(Node<Field> f, Node<ArrayType> arr, Node<Expr> target, std::size_t depth) {
            auto len = arr.ref(a)->length;
            if (!len || len.as_any<Range>()) {
                return unexpect_loc_error(f, "array without length inside an array");
            }
            auto elem_type = arr.ref(a)->element_type;
            auto elem = strip_wrappers(a, elem_type);
            auto callee = format_of(a, elem_type);
            auto inner = elem.as_any<ArrayType>();
            auto shape = callee || inner ? std::nullopt : lowering::scalar_shape(lc, f, elem_type);
            if (!callee && !inner && !shape) {
                return unexpect_loc_error(f, "array of {} elements", kind_text(elem.type()));
            }
            auto b = builder(f);
            auto one = [&](Node<Expr> e) -> expected<void> {
                if (inner) {
                    return array_elements(f, inner, e, depth + 1);
                }
                if (shape) {
                    return scalar(f, *shape, e);
                }
                MAYBE(t, p.expr(e));
                return call_nested(f, t, callee);
            };
            MAYBE(t, p.expr(target));
            auto n_const = const_uint(a, tables, len);
            const bool bytes = shape && shape->bytes == 1 && shape->kind == lowering::ScalarShape::Kind::int_ && !shape->is_signed;
            if (!decode && !n_const) {
                MAYBE_VOID(r, check_count(target, len));
            }
            if (mode == Mode::count && shape) {  // 幅に入るかは field の口が確かめている
                w.writeln("out += len(", t, ") * ", std::to_string(shape->bytes));
                return {};
            }
            if (!decode && bytes) {
                put_bytes(n_const ? t + "[:]" : t);
                return {};
            }
            auto i_name = derived_name("i", f, f, depth);
            auto i = p.names.of(i_name);
            if (n_const || !decode) {
                if (bytes) {
                    if (mode == Mode::reader) {
                        read_full(t + "[:]");
                        return {};
                    }
                    need(std::to_string(*n_const));
                    w.writeln("*off += copy(", t, "[:], buf[*off:])");
                    return {};
                }
                w.writeln("for ", i, " := range ", t, " {");
                ind.enter();
                MAYBE_VOID(r, one(b.index(target, b.ref(i_name, b.int_type(64)), elem_type)));
                ind.leave();
                w.writeln("}");
                return {};
            }
            MAYBE(n, p.expr(len));
            auto count = "int(" + n + ")";
            if (auto lt = p.type_of(len); lt != "uint8" && lt != "uint16") {
                // 負の個数と、int に収まらない個数を 0 回の loop にしない。
                block(std::format("if {} < 0", count), "return " + short_err());
            }
            if (bytes) {
                auto name = p.names.of(derived_name("in", f, f, depth));
                if (mode == Mode::reader) {
                    read_n(name, count);
                    w.writeln(t, " = ", name);
                    return {};
                }
                w.writeln(name, " := ", count);
                need(name);
                w.writeln(t, " = buf[*off : *off+", name, "]");
                w.writeln("*off += ", name);
                return {};
            }
            // 入力から来た数で先に確保しない。読めた分だけ足す。
            MAYBE(et, p.type_name(elem_type));
            auto e_name = derived_name("e", f, f, depth);
            auto e = p.names.of(e_name);
            p.locals[e] = et;
            w.writeln(t, " = nil");
            w.writeln("for ", i, " := 0; ", i, " < ", count, "; ", i, "++ {");
            ind.enter();
            w.writeln("var ", e, " ", et);
            MAYBE_VOID(r, one(b.ref(e_name, elem_type)));
            w.writeln(t, " = append(", t, ", ", e, ")");
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 長さの無い配列の field に付いた期待値。要素の値なら要素ごとに、配列全体の値
        // (文字列など) なら全体と比べる。長さのある配列は lower_field_* が比べている。
        expected<void> check_elements(Node<Field> f, Node<ArrayType> arr, Node<Expr> target) {
            auto ex = field_args(a, f).expected;
            if (!ex || !target) {
                return {};
            }
            if (lowering::is_whole_array_value(lc, strip_wrappers(a, ex.ref(a)->type))) {
                return check_equal(f, target, ex);
            }
            auto elem_type = arr.ref(a)->element_type;
            MAYBE(t, p.expr(target));
            auto elem = p.names.of(derived_name("elem", f));
            MAYBE(et, p.type_name(elem_type));
            p.locals[elem] = et;
            w.writeln("for _, ", elem, " := range ", t, " {");
            ind.enter();
            MAYBE_VOID(r, check_equal(f, builder(f).ref(derived_name("elem", f), elem_type), ex));
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 長さの無い配列で、要素がバイトでないもの (入れ子 format / 整数)。
        // 要素を 1 つずつ読んで足す。どこで止まるかは follow で決まる。
        expected<void> elements_until_end(Node<Field> f, Node<ArrayType> arr, Node<Expr> target,
                                          const lowering::FieldFollow& follow) {
            using Kind = lowering::FieldFollow::Kind;
            auto elem_type = arr.ref(a)->element_type;
            auto elem = strip_wrappers(a, elem_type);
            bool is_format = elem.as_any<StructType>() && elem.as_any<StructType>().ref(a)->base.as_any<Format>();
            auto shape = is_format ? std::nullopt : lowering::scalar_shape(lc, f, elem_type);
            auto inner = elem.as_any<ArrayType>();
            if (!is_format && !shape && !inner) {
                return unexpect_loc_error(f, "array without length of {} elements", kind_text(elem.type()));
            }
            MAYBE(elem_name, p.type_name(elem_type));
            auto b = builder(f);
            // 要素 1 つを e に読む / 書く。
            auto one = [&](std::string_view e, Node<Expr> e_ref) -> expected<void> {
                if (is_format) {
                    return call_nested(f, e, format_of(a, elem_type));
                }
                if (inner) {
                    return array_elements(f, inner, e_ref, 1);
                }
                return scalar(f, *shape, e_ref);
            };
            if (!target) {
                return unexpect_loc_error(f, "unnamed array without length");
            }
            if (auto ex = field_args(a, f).expected; ex && (is_format || inner || lowering::is_whole_array_value(lc, strip_wrappers(a, ex.ref(a)->type)))) {
                return unexpect_loc_error(f, "array without length with arguments");
            }
            MAYBE(t, p.expr(target));
            if (mode == Mode::count && shape) {
                MAYBE_VOID(checked, check_elements(f, arr, target));
                w.writeln("out += len(", t, ") * ", std::to_string(shape->bytes));
                return {};
            }
            if (!decode) {
                auto i = p.names.of(derived_name("i", f));
                auto idx = b.index(target, b.ref(derived_name("i", f)), elem_type);
                MAYBE(e, p.expr(idx));
                // 印は要素の始まる所だけで比べる (decode と同じ)。byte で比べるので順や中の形に依らない。
                auto mark = checked_terminator(follow);
                auto start = mark ? p.names.of(derived_name("start", f)) : std::string();
                if (mark) {
                    w.writeln(shape ? start + " := len(out)" : std::format("{} := make([]int, 0, len({}))", start, t));
                }
                w.writeln("for ", i, " := range ", t, " {");
                {
                    auto s = w.indent_scope();
                    if (mark && !shape) {
                        w.writeln(start, " = append(", start, ", len(out))");
                    }
                    MAYBE_VOID(r, one(e, idx));
                }
                w.writeln("}");
                if (mark) {
                    auto at = p.names.of(derived_name("at", f));
                    w.writeln(shape ? std::format("for {} := {}; {} < len(out); {} += {} {{", at, start, at, at, shape->bytes)
                                    : std::format("for _, {} := range {} {{", at, start));
                    ind.enter();
                    auto cond = std::format("bytes.HasPrefix(out[{}:], []byte({}))", at, go_bytes(*mark));
                    for (auto n : mark_overlaps(*mark)) {
                        cond += std::format(" || string(out[{}:]) == {}", at, go_bytes(mark->substr(0, n)));
                    }
                    block("if " + cond, p.fail(assert_error(std::string(name_of(a, f)) + ": " + std::string(terminator_error))));
                    ind.leave();
                    w.writeln("}");
                }
                return {};
            }
            auto e_name = p.names.of(derived_name("e", f));
            auto e_ref = b.ref(derived_name("e", f), elem_type);
            p.locals[e_name] = elem_name;
            // 何も読まない要素があると配列が終わらない。reader は読んだ量を LimitedReader で数える。
            const bool may_stay = element_progress == lowering::Progress::maybe;
            auto body = [&]() -> expected<void> {
                auto before = may_stay ? p.names.of(derived_name("before", f)) : std::string();
                if (may_stay && mode == Mode::slice) {
                    w.writeln(before, " := *off");
                }
                else if (may_stay) {
                    w.writeln(before, " := &io.LimitedReader{R: r, N: math.MaxInt64}");
                }
                w.writeln("var ", e_name, " ", elem_name);
                if (may_stay && mode == Mode::reader) {
                    w.writeln("{");
                    ind.enter();
                    w.writeln("r := io.Reader(", before, ")");
                    w.writeln("_ = r");
                }
                MAYBE_VOID(r, one(e_name, e_ref));
                if (may_stay && mode == Mode::reader) {
                    ind.leave();
                    w.writeln("}");
                }
                if (may_stay) {
                    block(mode == Mode::slice ? std::format("if *off == {}", before) : std::format("if {}.N == math.MaxInt64", before),
                          p.fail(std::format("errors.New({})", go_string(std::format("an element of \"{}\" takes no bytes, so the array never ends", where())))));
                }
                w.writeln(t, " = append(", t, ", ", e_name, ")");
                return {};
            };
            w.writeln(t, " = nil");
            if (follow.kind == Kind::end) {
                if (mode == Mode::slice) {
                    w.writeln("for *off < len(buf) {");
                    ind.enter();
                    MAYBE_VOID(r, body());
                    ind.leave();
                    w.writeln("}");
                    return {};
                }
                // reader: 1 バイト覗けたら要素が始まっている。覗いた分は要素の
                // 読み込みに戻す。要素の途中で尽きたらその読み込みが失敗を返す。
                auto peek = p.names.of(derived_name("peek", f));
                w.writeln("for {");
                ind.enter();
                w.writeln("var ", peek, " [1]byte");
                w.writeln("if _, err := io.ReadFull(r, ", peek, "[:]); err != nil {");
                {
                    auto s = w.indent_scope();
                    block("if err == io.EOF", "break");
                    w.writeln("return err");
                }
                w.writeln("}");
                w.writeln("r := io.MultiReader(bytes.NewReader(", peek, "[:]), r)");
                w.writeln("_ = r");
                MAYBE_VOID(r, body());
                ind.leave();
                w.writeln("}");
                return {};
            }
            if (follow.kind == Kind::fixed && follow.eventual == Kind::end && follow.tail_bits && *follow.tail_bits % 8 == 0) {
                auto tail = tail_text(f, follow);
                if (mode == Mode::slice) {
                    w.writeln("for len(buf)-*off > ", tail, " {");
                    ind.enter();
                    MAYBE_VOID(r, body());
                    ind.leave();
                    w.writeln("}");
                    if (run_tails.contains(f.id())) {  // 要素の途中が後ろの並びに食い込んだ
                        block("if len(buf)-*off != " + tail, "return " + short_err());
                    }
                    return {};
                }
                // reader: 全部読み、後ろの固定幅を残りの field 用の reader に戻して、
                // 要素はスライスの口で読む。
                auto rest = p.names.of(derived_name("rest", f));
                auto sub_off = p.names.of(derived_name("subOff", f));
                w.writeln("{");
                ind.enter();
                auto saved_base = base;
                auto inner_base = sub_base(f);
                w.writeln(rest, ", err := io.ReadAll(r)");
                block("if err != nil", "return err");
                block(std::format("if len({}) < {}", rest, tail), "return " + short_err());
                w.writeln("r = bytes.NewReader(", rest, "[len(", rest, ")-", tail, ":])");
                w.writeln("buf := ", rest, "[:len(", rest, ")-", tail, "]");
                w.writeln(sub_off, " := 0");
                w.writeln("off := &", sub_off);
                mode = Mode::slice;
                base = inner_base;
                w.writeln("for *off < len(buf) {");
                ind.enter();
                auto r = body();
                ind.leave();
                w.writeln("}");
                base = saved_base;
                mode = Mode::reader;
                advance("len(buf)");
                if (!r) {
                    return r;
                }
                ind.leave();
                w.writeln("}");
                return {};
            }
            if (follow.kind == Kind::constant && follow.next) {
                // 要素の前ごとに次のバイト列を (読み進めずに) 終端と比べ、同じなら
                // 止まる。終端そのものは後ろの field が読む。終端の長さも残って
                // いなければ、終端は現れようがないので失敗。
                auto term = lowering::literal_bytes(lc, follow.next.ref(a)->type);
                if (!term || term->empty()) {
                    return unexpect_loc_error(f, "terminator is not a byte string");
                }
                auto n = std::to_string(term->size());
                w.writeln("for {");
                ind.enter();
                if (mode == Mode::slice) {
                    block("if len(buf)-*off < " + n, "return " + short_err());
                    block(std::format("if string(buf[*off:*off+{}]) == {}", n, go_bytes(*term)), "break");
                }
                else {
                    // 覗いた分は r に戻す。要素が覗いた分より短くても残りが
                    // 失われないよう、外の r を置き換える。
                    auto peek = p.names.of(derived_name("peek", f));
                    w.writeln("var ", peek, " [", n, "]byte");
                    w.writeln("if _, err := io.ReadFull(r, ", peek, "[:]); err != nil {");
                    {
                        auto s = w.indent_scope();
                        block("if err == io.EOF", "return io.ErrUnexpectedEOF");
                        w.writeln("return err");
                    }
                    w.writeln("}");
                    w.writeln("r = io.MultiReader(bytes.NewReader(", peek, "[:]), r)");
                    block(std::format("if string({}[:]) == {}", peek, go_bytes(*term)), "break");
                }
                MAYBE_VOID(r, body());
                ind.leave();
                w.writeln("}");
                return {};
            }
            return unexpect_loc_error(f, "array without length followed by a variable-width field");
        }

        // 後ろの field の長さの和を求め、その変数を返す。残りの入力より長ければ失敗。
        expected<std::string> sum_tail(Node<Field> f, const lowering::FieldFollow& follow) {
            std::string left = "len(buf)-*off";
            if (mode != Mode::slice) {
                // reader は残りの長さが分からないので、全部読んで後の field に戻す。
                auto all = p.names.of(derived_name("rest", follow.next));
                left = "len(" + all + ")";
                w.writeln(all, ", err := io.ReadAll(r)");
                block("if err != nil", "return err");
                w.writeln("r = bytes.NewReader(", all, ")");
            }
            auto tail = p.names.of(derived_name("tail", f));
            w.writeln(tail, " := ", std::to_string(*follow.tail_bits / 8));
            for (auto& t : follow.tail_lengths) {
                MAYBE(count, p.expr(t.count));
                auto size = t.element_bytes == 1 ? "" : std::format("/{}", t.element_bytes);
                block(std::format("if {} < {} || uint64({}) > uint64({}-{}){}", left, tail, count, left, tail, size), "return " + short_err());
                w.writeln(tail, " += int(", count, ")", t.element_bytes == 1 ? "" : std::format(" * {}", t.element_bytes));
            }
            return tail;
        }

        // 入力の末尾に続く r.expected の長さを数え、r.fixed_bytes を足した値の変数を返す。
        expected<std::string> scan_run(Node<Field> f, const lowering::TrailingRepeat& r) {
            auto n = std::to_string(r.shape.bytes);
            std::string all = "buf", left = "len(buf)-*off";
            if (mode != Mode::slice) {
                // reader は末尾から見られないので、残りを全部読んで後の field に戻す。
                all = p.names.of(derived_name("rest", r.run));
                left = "len(" + all + ")";
                w.writeln(all, ", err := io.ReadAll(r)");
                block("if err != nil", "return err");
                w.writeln("r = bytes.NewReader(", all, ")");
            }
            auto run = p.names.of(derived_name("run", f));
            auto item = p.names.of(derived_name("item", f));
            MAYBE(type, p.type_name(r.element));
            p.locals[item] = type;
            w.writeln(run, " := 0");
            w.writeln("for ", left, "-", run, " >= ", n, " {");
            ind.enter();
            auto src = std::format("{}[len({})-{}-{}:]", all, all, run, n);
            w.writeln(item, " := ", type, "(", read_uint(order_of(r.shape.order, false), r.shape.bytes, src), ")");
            auto b = builder(r.run);
            MAYBE(same, p.expr(b.bin(BinaryOp::equal, b.ref(derived_name("item", f), r.element), r.expected, b.bool_type())));
            block(std::format("if !({})", same), "break");
            w.writeln(run, " += ", n);
            ind.leave();
            w.writeln("}");
            auto tail = p.names.of(derived_name("tail", f));
            w.writeln(tail, " := ", run, " + ", std::to_string(r.fixed_bytes));
            return tail;
        }

        // 長さの無いバイト列。どこまで読むかは後ろに何が来るか (follow) で決まる:
        //   end                      入力の終わりまで
        //   fixed で eventual が end  残りから後ろの固定幅を除いたところまで
        //   constant                  終端の文字列が現れるところまで
        expected<void> array_until_end(Node<Field> f, Node<ArrayType> arr, Node<Expr> target,
                                       const lowering::FieldFollow& follow) {
            auto args = field_args(a, f);
            if ((args.positional && !args.expected) || named_args(f)) {
                return unexpect_loc_error(f, "array without length with arguments");
            }
            auto it = strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>();
            if (!it || it.ref(a)->bit_size != 8 || it.ref(a)->is_signed) {
                return elements_until_end(f, arr, target, follow);
            }
            if (!decode) {
                MAYBE_VOID(checked, check_elements(f, arr, target));
            }
            auto map = target ? lowering::byte_map(lc, f) : std::nullopt;
            if (map && !decode) {
                MAYBE(t, p.expr(target));
                return put_mapped(f, *map, t);
            }
            MAYBE_VOID(done, bytes_until_end(f, arr, target, follow));
            if (map) {
                MAYBE(t, p.expr(target));
                auto raw = p.names.of(derived_name("raw", f));
                w.writeln(raw, " := ", t);
                MAYBE_VOID(r, unmap_bytes(f, *map, t, raw, true));
            }
            return decode ? check_elements(f, arr, target) : expected<void>{};
        }

        expected<void> bytes_until_end(Node<Field> f, Node<ArrayType> arr, Node<Expr> target,
                                       const lowering::FieldFollow& follow) {
            using Kind = lowering::FieldFollow::Kind;
            if (!decode) {
                if (target) {
                    MAYBE(t, p.expr(target));
                    auto mark = checked_terminator(follow);
                    auto start = mark ? p.names.of(derived_name("start", f)) : std::string();
                    if (mark) {
                        w.writeln(start, " := len(out)");
                    }
                    put_bytes(t);
                    if (mark) {
                        auto cond = std::format("bytes.Contains(out[{}:], []byte({}))", start, go_bytes(*mark));
                        for (auto n : mark_overlaps(*mark)) {
                            cond += std::format(" || bytes.HasSuffix(out[{}:], []byte({}))", start, go_bytes(mark->substr(0, n)));
                        }
                        block("if " + cond, p.fail(assert_error(std::string(name_of(a, f)) + ": " + std::string(terminator_error))));
                    }
                }
                return {};
            }
            MAYBE(t, p.expr(target));
            if (follow.kind == Kind::end) {
                if (mode == Mode::slice) {
                    w.writeln(t, " = buf[*off:]");
                    w.writeln("*off = len(buf)");
                    return {};
                }
                w.writeln("{");
                {
                    auto s = w.indent_scope();
                    w.writeln("rest, err := io.ReadAll(r)");
                    block("if err != nil", "return err");
                    w.writeln(t, " = rest");
                    advance("len(rest)");
                }
                w.writeln("}");
                return {};
            }
            if (follow.kind == Kind::fixed && follow.eventual == Kind::end && follow.tail_bits && *follow.tail_bits % 8 == 0) {
                auto tail = tail_text(f, follow);
                if (mode == Mode::slice) {
                    auto n = p.names.of(derived_name("n", f));
                    w.writeln(n, " := len(buf) - *off - ", tail);
                    block(std::format("if {} < 0", n), "return " + short_err());
                    w.writeln(t, " = buf[*off : *off+", n, "]");
                    w.writeln("*off += ", n);
                    return {};
                }
                // reader には残りの長さが無い。全部読んで、後ろの固定幅を残りの
                // field 用の reader に戻す。
                w.writeln("{");
                {
                    auto s = w.indent_scope();
                    w.writeln("rest, err := io.ReadAll(r)");
                    block("if err != nil", "return err");
                    block(std::format("if len(rest) < {}", tail), "return " + short_err());
                    w.writeln(t, " = rest[:len(rest)-", tail, "]");
                    w.writeln("r = bytes.NewReader(rest[len(rest)-", tail, ":])");
                    advance("len(rest) - " + tail);
                }
                w.writeln("}");
                return {};
            }
            if (follow.kind == Kind::constant && follow.next) {
                auto term = lowering::literal_bytes(lc, follow.next.ref(a)->type);
                if (!term || term->empty()) {
                    return unexpect_loc_error(f, "terminator is not a byte string");
                }
                if (mode == Mode::slice) {
                    // 終端の手前まで切り出す。終端そのものは後ろの field が読んで比べる。
                    auto i = p.names.of(derived_name("n", f));
                    w.writeln(i, " := bytes.Index(buf[*off:], []byte(", go_bytes(*term), "))");
                    block(std::format("if {} < 0", i), "return " + short_err());
                    w.writeln(t, " = buf[*off : *off+", i, "]");
                    w.writeln("*off += ", i);
                    return {};
                }
                if (term->size() != 1) {
                    // 1 バイトずつ読んで溜め、末尾が終端になったところで止まる。最初に
                    // 現れた終端で止まるので、slice の bytes.Index と同じ所で切れる
                    // (終端の一部が途中に現れても、末尾の比較は読み進めるだけで済む)。
                    // 終端は読み終えているので、終端の field には値を入れて読み飛ばす。
                    auto term_bytes = p.names.of(derived_name("term", f));
                    w.writeln(t, " = nil");
                    w.writeln(term_bytes, " := []byte(", go_bytes(*term), ")");
                    w.writeln("for {");
                    {
                        auto s = w.indent_scope();
                        w.writeln("var b [1]byte");
                        read_full("b[:]");
                        w.writeln(t, " = append(", t, ", b[0])");
                        w.writeln("if bytes.HasSuffix(", t, ", ", term_bytes, ") {");
                        {
                            auto s2 = w.indent_scope();
                            w.writeln(t, " = ", t, "[:len(", t, ")-len(", term_bytes, ")]");
                            if (!name_of(a, follow.next).empty()) {
                                MAYBE(term_target, p.expr(lowering::field_ref(lc, follow.next)));
                                w.writeln("copy(", term_target, "[:], ", term_bytes, ")");
                            }
                            w.writeln("break");
                        }
                        w.writeln("}");
                    }
                    w.writeln("}");
                    consumed.insert(follow.next.id());
                    return {};
                }
                // 1 バイトずつ読み、終端に当たったらそれを終端の field に入れて止まる。
                auto sentinel = std::to_string(static_cast<unsigned char>((*term)[0]));
                w.writeln(t, " = nil");
                w.writeln("for {");
                {
                    auto s = w.indent_scope();
                    w.writeln("var b [1]byte");
                    read_full("b[:]");
                    w.writeln("if b[0] == ", sentinel, " {");
                    {
                        auto s2 = w.indent_scope();
                        if (!name_of(a, follow.next).empty()) {
                            MAYBE(term_target, p.expr(lowering::field_ref(lc, follow.next)));
                            w.writeln(term_target, "[0] = b[0]");
                        }
                        w.writeln("break");
                    }
                    w.writeln("}");
                    w.writeln(t, " = append(", t, ", b[0])");
                }
                w.writeln("}");
                consumed.insert(follow.next.id());
                return {};
            }
            return unexpect_loc_error(f, "array without length followed by a variable-width field");
        }

        // `input.peek = true`: n byte 先を見て、位置は元のまま (lowering/peek)。reader は読んだ
        // byte を r の前に戻す。読むのは [n]byte なので、scalar は slice の口で読ませる。
        expected<void> peeked(Node<Field> f, std::size_t n, auto&& read) {
            auto at = p.names.of(derived_name("peekOff", f));
            w.writeln("{");
            ind.enter();
            auto saved = mode;
            if (mode == Mode::reader) {
                auto bytes = p.names.of(derived_name("peek", f));
                w.writeln("var ", bytes, " [", std::to_string(n), "]byte");
                block(std::format("if _, err := io.ReadFull(r, {}[:]); err != nil", bytes), "return " + read_err());
                w.writeln("r = io.MultiReader(bytes.NewReader(", bytes, "[:]), r)");
                w.writeln("buf := ", bytes, "[:]");
                w.writeln(at, " := 0");
                mode = Mode::slice;
            }
            else {
                w.writeln(at, " := *off");
            }
            w.writeln("off := &", at);
            w.writeln("_ = off");
            auto r = read();
            mode = saved;
            ind.leave();
            w.writeln("}");
            return r;
        }

        // `input.align`: 次の境界までの padding を読む / 書く。unit はバイト。
        // field は []uint8 で、読んだ padding の長さを持つ。書くときは field の先頭から
        // padding の長さだけ書き、足りない分は 0 で埋める (呼ぶ側は padding の長さを
        // 知らなくてよい)。長い分は黙って捨てずに失敗する (ADR 0051)。nast2ts と同じ。
        expected<void> align_padding(Node<Field> f, std::uint64_t unit) {
            auto at = position();
            if (at.empty()) {
                return unexpect_loc_error(f, "input.align where the stream position is not tracked");
            }
            auto pad = p.names.of(derived_name("pad", f));
            if ((unit & (unit - 1)) == 0) {
                w.writeln(pad, " := ", std::format("({} - ({})&{}) & {}", unit, at, unit - 1, unit - 1));
            }
            else {
                w.writeln(pad, " := ", std::format("({} - ({})%{}) % {}", unit, at, unit, unit));
            }
            std::string t;
            if (!name_of(a, f).empty()) {
                MAYBE(text, p.expr(lowering::field_ref(lc, f)));
                t = text;
            }
            if (!t.empty() && (mode == Mode::count || mode == Mode::append)) {
                block("if len(" + t + ") > " + pad, p.fail(assert_error("length of " + std::string(name_of(a, f)) + " is at most the padding")));
            }
            if (mode == Mode::count) {
                w.writeln("out += ", pad);
                return {};
            }
            if (mode == Mode::append) {
                auto zero = p.names.of(derived_name("zero", f));
                w.writeln("var ", zero, " [", std::to_string(unit - 1), "]byte");
                if (!t.empty()) {
                    w.writeln("copy(", zero, "[:", pad, "], ", t, ")");
                }
                put_bytes(zero + "[:" + pad + "]");
                return {};
            }
            if (mode == Mode::reader) {
                if (t.empty()) {
                    auto skip = p.names.of(derived_name("skip", f));
                    w.writeln("var ", skip, " [", std::to_string(unit - 1), "]byte");
                    t = skip + "[:" + pad + "]";
                }
                else {
                    w.writeln(t, " = make([]uint8, ", pad, ")");
                }
                read_full(t);
                return {};
            }
            need(pad);
            if (!t.empty()) {
                w.writeln(t, " = buf[*off : *off+", pad, "]");
            }
            w.writeln("*off += ", pad);
            return {};
        }

        // 文字列の期待値。読んで比べる / そのまま書く。
        expected<void> literal_field(Node<Field> f, const std::string& bytes, Node<Expr> target) {
            auto lit = go_bytes(bytes);
            if (!decode) {
                // 全部 0 は「入れていない」(ADR 0093)
                if (target && !no_literal_check && !bytes.empty()) {
                    MAYBE(t, p.expr(target));
                    block(std::format("if string({}[:]) != {} && {} != ([{}]byte{{}})", t, lit, t, bytes.size()),
                          p.fail(assert_error(std::string(name_of(a, f)) + " == " + lit)));
                }
                if (mode == Mode::count) {
                    w.writeln("out += ", std::to_string(bytes.size()));
                    return {};
                }
                put_bytes(lit);
                return {};
            }
            auto src = take(f, bytes.size());
            block(std::format("if string({}) != {}", src, lit),
                  p.fail(assert_error((std::string(name_of(a, f)) + " == " + lit))));
            if (target && !name_of(a, f).empty()) {
                MAYBE(t, p.expr(target));
                w.writeln("copy(", t, "[:], ", src, ")");
            }
            return {};
        }

        expected<void> branch_arm(Node<Expr> cond, bool first) {
            if (!first) {
                ind.leave();
            }
            if (cond) {
                MAYBE(c, p.expr(cond));
                w.writeln(first ? "if " : "} else if ", c, " {");
            }
            else {
                w.writeln(first ? "{" : "} else {");
            }
            ind.enter();
            return {};
        }

        expected<void> branch_end() {
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 腕に入った所。decode は腕の値を作って Variant に入れ、encode は Variant が条件の
        // 選んだ腕であることを確かめる。
        expected<void> enter(NodeAny origin, const ArmEntry& e) {
            if (!e.local.empty()) {
                auto var = p.arm_vars[origin.id()] = p.names.of(derived_name("arm", origin));
                w.writeln("var ", var, " struct{ ", e.local, " }");
                return {};
            }
            std::string base = "t";
            if (e.parent) {
                auto it = p.arm_vars.find(e.parent.id());
                if (it == p.arm_vars.end()) {
                    return unexpect_loc_error(origin, "a branch inside a case that has no value");
                }
                base = it->second;
            }
            auto at = base + "." + e.field;
            if (e.type.empty()) {
                if (decode) {
                    w.writeln(at, e.noheap ? ".Arm = 0" : " = nil");
                }
                else {
                    block(std::format("if {}{}", at, e.noheap ? ".Arm != 0" : " != nil"),
                          p.fail(std::format("errors.New({})", go_string(std::format("{} is set, but the other fields say that no case applies", e.variant_type)))));
                }
                return {};
            }
            auto mismatch = p.fail(std::format("errors.New({})", go_string(std::format("{} is not {}, which the other fields select", e.variant_type, e.type))));
            auto name = [&] {
                return p.arm_vars[origin.id()] = p.names.of(derived_name("arm", origin));
            };
            if (e.noheap) {
                if (decode) {
                    w.writeln(at, ".Arm = ", e.tag);
                }
                else {
                    block(std::format("if {}.Arm != {}", at, e.tag), mismatch);
                }
                if (e.has_members) {
                    auto var = name();
                    w.writeln(var, " := &", at, ".", e.arm_field);
                    if (decode) {
                        w.writeln("*", var, " = ", e.type, "{}");
                    }
                    else {
                        w.writeln("_ = ", var);
                    }
                }
                return {};
            }
            if (decode) {
                if (!e.has_members) {
                    w.writeln(at, " = &", e.type, "{}");
                    return {};
                }
                auto var = name();
                w.writeln(var, " := &", e.type, "{}");
                w.writeln(at, " = ", var);
                return {};
            }
            auto ok = p.names.of(derived_name("ok", origin));
            auto var = e.has_members ? name() : std::string("_");
            w.writeln(var, ", ", ok, " := ", at, ".(*", e.type, ")");
            block(e.has_members ? std::format("if !{} || {} == nil", ok, var) : std::format("if !{}", ok), mismatch);
            if (e.has_members) {
                w.writeln("_ = ", var);
            }
            return {};
        }

        expected<void> arm_begin(Node<Body> body) {
            if (p.unions) {
                if (auto it = p.unions->arms.find(body.id()); it != p.unions->arms.end()) {
                    return enter(body, it->second);
                }
            }
            return {};
        }

        // 分岐の中の field に代入する所。選ばれた腕が Variant に無ければ、空の腕を入れる。
        expected<void> arm_ensure(Node<Body> body) {
            auto it = p.unions ? p.unions->arms.find(body.id()) : std::map<std::uint32_t, ArmEntry>::const_iterator{};
            if (!p.unions || it == p.unions->arms.end()) {
                return {};  // 腕に分けていない field
            }
            auto& e = it->second;
            std::string base = "t";
            if (e.parent) {
                auto outer = p.arm_vars.find(e.parent.id());
                if (outer == p.arm_vars.end()) {
                    return unexpect_loc_error(body, "a branch inside a case that has no value");
                }
                base = outer->second;
            }
            if (e.type.empty() || !e.has_members) {
                return unexpect_loc_error(body, "a store to a case that has no value");
            }
            auto at = base + "." + e.field;
            auto var = p.arm_vars[body.id()] = p.names.of(derived_name("arm", body));
            if (e.noheap) {
                w.writeln("if ", at, ".Arm != ", e.tag, " {");
                {
                    auto s = w.indent_scope();
                    w.writeln(at, ".Arm = ", e.tag);
                    w.writeln(at, ".", e.arm_field, " = ", e.type, "{}");
                }
                w.writeln("}");
                w.writeln(var, " := &", at, ".", e.arm_field);
                return {};
            }
            w.writeln(var, ", _ := ", at, ".(*", e.type, ")");
            w.writeln("if ", var, " == nil {");
            {
                auto s = w.indent_scope();
                w.writeln(var, " = &", e.type, "{}");
                w.writeln(at, " = ", var);
            }
            w.writeln("}");
            return {};
        }

        void store_absent(Node<Field> f) {
            w.writeln(p.fail(std::format("errors.New({})", go_string(std::format("{} is not present", name_of(a, f))))));
        }

        void arm_leave(Node<Body> body) {
            p.arm_vars.erase(body.id());
        }

        expected<void> no_arm(Node<ConditionalExpr> branch) {
            if (p.unions) {
                if (auto it = p.unions->no_arm.find(branch.id()); it != p.unions->no_arm.end()) {
                    MAYBE_VOID(r, branch_arm(nullref, false));
                    return enter(branch, it->second);
                }
            }
            return {};
        }

        // ---- 手書きの fn の口 ----

        expected<void> stream_get(Node<Call> call) {
            MAYBE(value, stream_value(call));
            if (value) {
                auto target = temp_target(value->field);
                MAYBE_VOID(r, scalar(value->field, value->shape, target));
                MAYBE(text, p.expr(target));
                p.replaced[call.id()] = text;
                return {};
            }
            auto name = p.names.of(derived_name("g", call));
            auto args = call.ref(a)->arguments.ref(a);
            Node<Type> fmt_type;
            if (args && !args->arguments.empty()) {
                auto t = strip_wrappers(a, call.ref(a)->type);
                auto st = t.as_any<StructType>();
                auto it = t.as_any<IntType>();
                if (it && it.ref(a)->bit_size == 8) {
                    // input.get(u8) / input.get(i8) は引数なしと同じ 1 バイト
                }
                else if (!st || !st.ref(a)->base.as_any<Format>()) {
                    return unexpect_loc_error(call, "input.get takes numbers and enums of whole bytes, and formats");
                }
                else {
                    fmt_type = t;
                }
            }
            if (fmt_type) {
                MAYBE(tn, p.type_name(fmt_type));
                w.writeln("var ", name, " ", tn);
                MAYBE_VOID(r, call_nested(call, name, format_of(a, fmt_type)));
                p.locals[name] = tn;
            }
            else if (mode == Mode::slice) {
                need("1");
                w.writeln(name, " := buf[*off]");
                w.writeln("*off++");
                p.locals[name] = "uint8";
            }
            else {
                auto tmp = p.names.of(derived_name("gByte", call));
                w.writeln("var ", tmp, " [1]byte");
                read_full(tmp + "[:]");
                w.writeln(name, " := ", tmp, "[0]");
                p.locals[name] = "uint8";
            }
            w.writeln("_ = ", name);
            p.replaced[call.id()] = name;
            return {};
        }

        expected<void> stream_put(Node<Call> call) {
            auto args = call.ref(a)->arguments.ref(a);
            if (!args || args->arguments.size() != 1) {
                return unexpect_loc_error(call, "output.put with other than one argument");
            }
            auto v = args->arguments[0].ref(a)->value;
            MAYBE(value, stream_value(call));
            if (value) {
                return scalar(value->field, value->shape, v);
            }
            MAYBE(text, p.expr(v));
            auto t = strip_wrappers(a, v.ref(a)->type);
            if (auto st = t.as_any<StructType>(); st && st.ref(a)->base.as_any<Format>()) {
                return call_nested(call, text, format_of(a, t));
            }
            auto have = p.type_of(v);
            if (known(have) && have != "uint8" && have != "int8") {
                return unexpect_loc_error(call, "output.put of {} (only numbers and enums of whole bytes, and formats)", have);
            }
            if (mode == Mode::count) {
                w.writeln("out++");
                return {};
            }
            w.writeln("out = append(out, byte(", text, "))");
            return {};
        }

        expected<void> append_element(Node<Expr> base, Node<Expr> value) {
            MAYBE(b, p.expr(base));
            MAYBE(v, p.expr(value));
            auto elem = p.type_of(base);
            if (auto pos = elem.find(']'); pos != std::string::npos) {
                elem = elem.substr(pos + 1);
            }
            w.writeln(b, " = append(", b, ", ", convert(v, p.type_of(value), elem), ")");
            return {};
        }

        expected<void> loop_begin(Node<Expr> cond) {
            if (cond) {
                MAYBE(c, p.expr(cond));
                w.writeln("for ", c, " {");
            }
            else {
                w.writeln("for {");
            }
            ind.enter();
            return {};
        }

        expected<void> range_begin(Node<VariableDefinition> binding) {
            auto r = binding.ref(a);
            auto name = p.names.of(ident_text(a, r->name));
            if (auto range = strip_paren(a, r->value).as_any<Range>()) {
                MAYBE(head, p.range_head(name, range));
                w.writeln(head);
                ind.enter();
                return {};
            }
            MAYBE(n, p.expr(r->value));
            auto t = p.type_of(r->value);
            if (!known(t) || !is_go_int(t)) {
                t = "uint64";
            }
            p.locals[name] = t;
            w.writeln("for ", name, " := ", t, "(0); ", name, " < ", convert(n, p.type_of(r->value), t), "; ", name, "++ {");
            ind.enter();
            return {};
        }

        expected<void> loop_end() {
            ind.leave();
            w.writeln("}");
            return {};
        }

        expected<void> flow(Node<Statement> s) {
            if (s.as_any<Break>()) {
                w.writeln("break");
            }
            else if (s.as_any<Continue>()) {
                w.writeln("continue");
            }
            else {
                if (s.as_any<Return>().ref(a)->expr) {
                    return unexpect_loc_error(s, "return with a value in encode / decode");
                }
                w.writeln(decode ? "return nil" : "return out, nil");
            }
            return {};
        }

        // ---- Walker の既定のある口: Go が native に書けるものだけ上書き ----

        static bool native_width(std::size_t bytes) {
            return bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8;
        }

        // 1/2/4/8 バイトの値を読む式。src はそのバイトの先頭から始まるスライス。
        static std::string read_uint(std::string_view order, std::size_t bytes, std::string_view src) {
            if (bytes == 1) {
                return std::format("{}[0]", src);
            }
            return std::format("{}.Uint{}({})", order, bytes * 8, src);
        }

        static std::string order_of(Endian e, bool native) {
            if (native) {
                return "binary.NativeEndian";
            }
            return e == Endian::little ? "binary.LittleEndian" : "binary.BigEndian";
        }

        // 実行時に決まる順で文を選ぶ。
        void if_little(std::string_view little, std::string_view then, std::string_view els) {
            w.writeln("if ", little, " {");
            {
                auto sc = w.indent_scope();
                w.writeln(then);
            }
            w.writeln("} else {");
            {
                auto sc = w.indent_scope();
                w.writeln(els);
            }
            w.writeln("}");
        }

        // decode: bytes バイトを読み、それを指すスライスの綴りを返す。
        std::string take(NodeAny origin, std::size_t bytes) {
            auto n = std::to_string(bytes);
            if (mode == Mode::slice) {
                auto name = p.names.of(derived_name("in", origin));
                need(n);
                w.writeln(name, " := buf[*off : *off+", n, "]");
                w.writeln("*off += ", n);
                return name;
            }
            auto name = p.names.of(derived_name("in", origin));
            w.writeln("var ", name, " [", n, "]byte");
            read_full(name + "[:]");
            return name + "[:]";
        }

        // encode: 1/2/4/8 バイトの値 v を out に足す。
        void put_uint(std::string_view order, std::size_t bytes, std::string_view v) {
            if (mode == Mode::count) {
                w.writeln("out += ", std::to_string(bytes));
                return;
            }
            if (bytes == 1) {
                w.writeln("out = append(out, byte(", v, "))");
                return;
            }
            w.writeln("out = ", order, ".AppendUint", std::to_string(bytes * 8), "(out, uint", std::to_string(bytes * 8),
                      "(", v, "))");
        }

        // u8 / i16 などは Go の型がそのまま幅なので、入らない値を持てない。
        expected<void> width_check(Node<Field> f, Node<Expr> target, std::size_t depth, std::size_t bits, bool is_signed) {
            if (bits % 8 == 0 && native_width(bits / 8)) {
                return {};
            }
            MAYBE(text, p.expr(target));
            for (std::size_t i = 0; i < depth; i++) {
                auto elem = p.names.of(derived_name("elem", f, f, i));
                w.writeln("for _, ", elem, " := range ", text, " {");
                ind.enter();
                text = elem;
            }
            auto max = (std::uint64_t(1) << (bits - is_signed)) - 1;
            auto cond = std::format("{} > {}", text, max);
            if (is_signed) {
                cond = std::format("{} < -{} || {}", text, max + 1, cond);
            }
            block("if " + cond, p.fail(std::format("errors.New({})", go_string(std::format("the value of field \"{}\" does not fit in {}{}", where(), is_signed ? "i" : "u", bits)))));
            for (std::size_t i = 0; i < depth; i++) {
                ind.leave();
                w.writeln("}");
            }
            return {};
        }

        // float32 / float64 の Go の値は幅を出ない。f16 は float32 で持つので、65504 に
        // 丸まらない有限の値を断る。無限大と NaN は f16 にもある。
        expected<void> float_width_check(Node<Field> f, Node<Expr> target, std::size_t depth, std::size_t bits) {
            if (bits != 16) {
                return {};
            }
            MAYBE(text, p.expr(target));
            for (std::size_t i = 0; i < depth; i++) {
                auto elem = p.names.of(derived_name("elem", f, f, i));
                w.writeln("for _, ", elem, " := range ", text, " {");
                ind.enter();
                text = elem;
            }
            block(std::format("if x := math.Abs(float64({})); x >= 65520 && x <= math.MaxFloat32", text),
                  p.fail(std::format("errors.New({})", go_string(std::format("the value of field \"{}\" does not fit in f16", where())))));
            for (std::size_t i = 0; i < depth; i++) {
                ind.leave();
                w.writeln("}");
            }
            return {};
        }

        // f16 の bit 列から float32 の変数を作り、その名前を返す。
        std::string f16_value(Node<Field> f, std::string_view raw) {
            auto h = p.names.of(derived_name("half", f));
            auto v = p.names.of(derived_name("value", f));
            w.writeln(h, " := uint32(", raw, ")");
            w.writeln(v, " := math.Float32frombits(", h, "&0x7fff<<13) * (1 << 112)");
            block(std::format("if {}&0x7c00 == 0x7c00", h), std::format("{} = math.Float32frombits({}&0x3ff<<13 | 0x7f800000)", v, h));  // 無限大と NaN
            return std::format("math.Float32frombits(math.Float32bits({}) | {}&0x8000<<16)", v, h);
        }

        // float32 の値から f16 の bit 列の変数を作り、その名前を返す。近い方 (真ん中は偶数) に丸める。
        std::string f16_bits(Node<Field> f, std::string_view text) {
            auto h = p.names.of(derived_name("half", f));
            auto v = p.names.of(derived_name("value", f));
            w.writeln(v, " := math.Float32bits(float32(", text, "))");
            w.writeln(h, " := ", v, " >> 16 & 0x8000");
            w.writeln("switch ", v, " &= 0x7fffffff; {");
            w.writeln("case ", v, " > 0x7f800000:");  // NaN。中身の上位を残す
            auto line = [&](std::string_view s) {
                auto sc = w.indent_scope();
                w.writeln(s);
            };
            line(std::format("{} |= 0x7c00 | {}>>13&0x3ff", h, v));
            {
                auto sc = w.indent_scope();
                block(std::format("if {}&0x3ff == 0", h), std::format("{} |= 0x200", h));
            }
            w.writeln("case ", v, " >= 0x477ff000:");  // 65520
            line(std::format("{} |= 0x7c00", h));
            w.writeln("case ", v, " >= 0x38800000:");  // 2^-14
            line(std::format("{} |= ({} - 0x38000000 + 0xfff + {}>>13&1) >> 13", h, v, v));
            w.writeln("default:");
            line(std::format("{} |= uint32(math.RoundToEven(float64(math.Float32frombits({})) * (1 << 24)))", h, v));
            w.writeln("}");
            return h;
        }

        expected<void> check_equal(Node<Field> f, Node<Expr> target, Node<Expr> ex) {
            auto b = builder(f);
            return p.stmt(w, b.assert_(b.bin(BinaryOp::equal, target, ex, b.bool_type())));
        }

        expected<void> scalar(Node<Field> f, const lowering::ScalarShape& s, Node<Expr> target) {
            std::string dynamic;  // 実行時に決まる順の変数 (endian<id>)。1 バイトなら順は効かない
            if (s.dynamic_order && s.bytes > 1) {
                if (auto* var = tables.table<LoweredEndianVariable>().get(s.dynamic_order)) {
                    dynamic = p.names.of(ident_text(a, var->name));
                }
            }
            bool order_known = s.order != Endian::unspec || s.native_order || !dynamic.empty() || s.bytes == 1;
            if (!native_width(s.bytes) || !order_known) {
                return Walker::scalar(f, s, target);  // lowering の文の形
            }
            auto order = order_of(s.order, s.native_order);
            auto bits = std::to_string(s.bytes * 8);
            auto ex = field_args(a, f).expected;
            if (decode) {
                auto src = take(f, s.bytes);
                if (!dynamic.empty()) {
                    // 両方の順を分岐で書く。interface (binary.ByteOrder) を介すと、呼び出しが間接になり、
                    // 読んだ配列が heap へ逃げる。
                    auto name = p.names.of(derived_name("raw", f));
                    w.writeln("var ", name, " uint", bits);
                    if_little(dynamic, name + " = " + read_uint("binary.LittleEndian", s.bytes, src), name + " = " + read_uint("binary.BigEndian", s.bytes, src));
                    src = name;
                }
                auto raw = dynamic.empty() ? read_uint(order, s.bytes, src) : src;
                std::string value;
                std::string have;
                switch (s.kind) {
                    case lowering::ScalarShape::Kind::float_:
                        value = s.bytes == 2 ? f16_value(f, raw) : std::format("math.Float{}frombits({})", bits, raw);
                        have = s.bytes == 8 ? "float64" : "float32";
                        break;
                    case lowering::ScalarShape::Kind::enum_: {
                        MAYBE(en, p.type_name(s.type));
                        value = std::format("{}({})", en, raw);
                        have = en;
                        break;
                    }
                    case lowering::ScalarShape::Kind::int_:
                        have = (s.is_signed ? "int" : "uint") + bits;
                        value = s.is_signed ? std::format("{}({})", have, raw) : raw;
                        break;
                }
                MAYBE(t, p.expr(target));
                w.writeln(t, " = ", convert(value, have, p.type_of(target)));
                if (ex) {
                    MAYBE_VOID(r, check_equal(f, target, ex));
                }
                return {};
            }
            Node<Expr> v = target ? target : ex;
            std::string text = "0";
            if (v) {
                MAYBE(t, p.expr(v));
                text = t;
            }
            if (target && ex) {
                MAYBE_VOID(r, check_equal(f, target, ex));
            }
            if (!target && ex && s.is_signed && s.kind == lowering::ScalarShape::Kind::int_ && mode != Mode::count) {
                // 負の定数は符号なしへ直に変換できないので、field の型の変数を挟む (平らな群と同じ)。
                MAYBE(tn, p.type_name(s.type));
                auto name = p.names.of(derived_name("value", f));
                w.writeln("var ", name, " ", tn, " = ", convert(text, p.type_of(ex), tn));
                text = name;
            }
            if (s.kind == lowering::ScalarShape::Kind::float_ && mode != Mode::count) {
                text = s.bytes == 2 ? f16_bits(f, text) : std::format("math.Float{}bits({})", bits, text);
            }
            if (dynamic.empty() || mode == Mode::count) {
                put_uint(order, s.bytes, text);
                return {};
            }
            auto append = [&](std::string_view o) {
                return std::format("out = {}.AppendUint{}(out, uint{}({}))", o, bits, bits, text);
            };
            if_little(dynamic, append("binary.LittleEndian"), append("binary.BigEndian"));
            return {};
        }

        // 平らなビット群: 群を 1 つの整数として読み、shift と mask で切り出す。
        expected<void> flat_group(const lowering::BitGroup& g) {
            const char* why = nullptr;
            auto shape = lowering::bit_group_shape(lc, g, &why);
            if (!shape) {
                return unexpect_loc_error(g.fields.front(), "{}", lowering::bit_refusal_message(why));
            }
            if (!native_width(shape->bytes) || shape->follows_byte_order) {
                return Walker::flat_group(g);  // lowering の文の形 (bit 順が決まらなければ IsLittleEndian で分ける)
            }
            auto first = g.fields.front();
            auto order = order_of(shape->byte_order, false);
            auto uint = "uint" + std::to_string(shape->bytes * 8);
            auto v = p.names.of(derived_name("bits", first));
            if (decode) {
                auto src = take(first, shape->bytes);
                w.writeln(v, " := ", uint, "(", read_uint(order, shape->bytes, src), ")");
                for (auto& m : shape->members) {
                    auto part = std::format("({} >> {}) & {}", v, m.shift, m.mask);
                    MAYBE(tn, p.type_name(m.type));
                    auto value = std::format("{}({})", tn, part);
                    if (m.is_signed) {
                        // 符号拡張。Go の符号なし整数は桁借りで回り、変換は切り詰める。
                        auto sign = lowering::sign_bit(m.bits);
                        value = std::format("{}((({}) ^ {}) - {})", tn, part, sign, sign);
                    }
                    if (name_of(a, m.field).empty()) {
                        if (m.expected) {
                            MAYBE(e, p.expr(m.expected));
                            auto have = p.type_of(m.expected);
                            block(m.is_signed ? std::format("if {} != {}", value, convert(e, have, tn))
                                              : std::format("if {} != {}", part, convert(e, have, uint)),
                                  p.fail(assert_error((p.names.in_text(unparse_node(a, m.expected))))));
                        }
                        continue;
                    }
                    auto target = member_ref(m);
                    MAYBE(t, p.expr(target));
                    w.writeln(t, " = ", convert(value, tn, p.type_of(target)));
                    if (m.expected) {
                        MAYBE_VOID(r, check_equal(m.field, target, m.expected));
                    }
                }
                return {};
            }
            if (mode != Mode::count) {
                w.writeln(v, " := ", uint, "(0)");
            }
            for (auto& m : shape->members) {
                Node<Expr> value;
                if (!name_of(a, m.field).empty()) {
                    value = member_ref(m);
                    if (m.expected) {
                        MAYBE_VOID(r, check_equal(m.field, value, m.expected));
                    }
                }
                else {
                    value = m.expected;  // 無ければ 0 のまま
                }
                if (!value || mode == Mode::count) {
                    continue;  // count の口に要るのは上の検査だけ
                }
                MAYBE(text, p.expr(value));
                if (m.is_signed && name_of(a, m.field).empty()) {
                    // 負の定数は符号なしへ直に変換できないので、field の型の変数を挟む。
                    MAYBE(tn, p.type_name(m.type));
                    auto name = p.names.of(m.path.empty() ? derived_name("value", m.field, m.field, m.element) : derived_name("value", m.field, m.path.front().field, m.ordinal));
                    w.writeln("var ", name, " ", tn, " = ", convert(text, p.type_of(value), tn));
                    text = name;
                }
                w.writeln(v, " |= (", uint, "(", text, ") & ", std::to_string(m.mask), ") << ", std::to_string(m.shift));
            }
            put_uint(order, shape->bytes, v);
            return {};
        }

        // 長さが整数か、整数を返す cast method を持つ format の値か。
        expected<void> check_length(Node<Field> f, Node<Expr> len, std::string_view what) {
            if (auto lt = p.type_of(len); known(lt) && !is_go_int(lt)) {
                std::string why;
                lowering::lower_implicit_int(lc, len, nullref, &why);
                return unexpect_loc_error(f, "{} is not an integer ({}){}", what, lt, why.empty() ? "" : ": " + why);
            }
            return {};
        }

        // `input = input.map(f, g)`: fn(byte, i) の綴り。i はその field の先頭から数える。
        expected<std::string> mapped_byte(Node<Field> f, Node<Expr> fn, std::string byte) {
            auto mc = lowering::byte_map_call(lc, fn);
            p.replaced[mc.byte.id()] = std::move(byte);
            p.replaced[mc.index.id()] = "uint64(" + p.names.of(derived_name("i", f)) + ")";
            return p.call(mc.call);
        }

        // 読んだバイト列 raw の i 番目を f(b, i) に替えて t に入れる。読んだ元を書き換えないよう、
        // スライスの口でも別の領域に入れる。
        expected<void> unmap_bytes(Node<Field> f, const lowering::ByteMap& m, const std::string& t, const std::string& raw, bool make) {
            if (make) {
                w.writeln(t, " = make([]byte, len(", raw, "))");
            }
            auto i = p.names.of(derived_name("i", f));
            MAYBE(mapped, mapped_byte(f, m.decode, raw + "[" + i + "]"));
            block("for " + i + " := range " + raw, t + "[" + i + "] = " + mapped);
            return {};
        }

        // t の i 番目を g(b, i) に替えて書く。
        expected<void> put_mapped(Node<Field> f, const lowering::ByteMap& m, const std::string& t) {
            if (!m.encode) {
                w.writeln(p.fail(std::format("errors.New({})", go_string(std::format("field \"{}\" has no function of encode in input.map", where())))));
                return {};
            }
            if (mode == Mode::count) {
                put_bytes(t);  // 1 バイトずつ替えても長さは変わらない
                return {};
            }
            auto i = p.names.of(derived_name("i", f));
            auto at = p.names.of(derived_name(f == subrange_field ? "mapStart" : "start", f));  // start は部分範囲の先頭
            w.writeln(at, " := len(out)");
            put_bytes(t + "[:]");
            MAYBE(mapped, mapped_byte(f, m.encode, t + "[" + i + "]"));
            block("for " + i + " := range " + t, "out[" + at + "+" + i + "] = " + mapped);
            return {};
        }

        // []byte はスライスのまま切り出す / 足す。それ以外は lowering の文の形。
        expected<void> array(Node<Field> f, Node<ArrayType> arr) {
            auto it = strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>();
            auto len = arr.ref(a)->length;
            if (len && !len.as_any<Range>() && !const_uint(a, tables, len)) {
                MAYBE_VOID(r, check_length(f, len, "array length"));
            }
            auto args = field_args(a, f);
            bool bytes = it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed;
            if (!bytes || args.positional || named_args(f) || !len || len.as_any<Range>() || name_of(a, f).empty()) {
                return Walker::array(f, arr);
            }
            auto target = lowering::field_ref(lc, f);
            MAYBE(t, p.expr(target));
            if (auto m = lowering::byte_map(lc, f)) {
                auto fixed = const_uint(a, tables, len);
                if (decode) {
                    MAYBE(raw, acquire(f, fixed ? Node<Expr>{} : len, fixed ? *fixed : 0));
                    MAYBE(rt, p.expr(raw));
                    return unmap_bytes(f, *m, t, rt, !fixed);
                }
                if (m->encode && !fixed) {
                    MAYBE_VOID(r, check_count(target, len));
                }
                return put_mapped(f, *m, t);
            }
            if (auto n = const_uint(a, tables, len); n && !p.type_of(target).starts_with("[]")) {
                auto count = std::to_string(*n);
                switch (mode) {
                    case Mode::slice:
                        need(count);
                        w.writeln("copy(", t, "[:], buf[*off:*off+", count, "])");
                        w.writeln("*off += ", count);
                        break;
                    case Mode::reader:
                        read_full(t + "[:]");
                        break;
                    case Mode::append:
                        put_bytes(t + "[:]");
                        break;
                    case Mode::count:
                        w.writeln("out += ", count);
                        break;
                }
                return {};
            }
            MAYBE(n, p.expr(len));
            auto nv = p.names.of(derived_name("n", f));
            switch (mode) {
                case Mode::slice:
                    w.writeln(nv, " := int(", n, ")");
                    block(std::format("if {} < 0 || len(buf)-*off < {}", nv, nv), "return " + short_err());
                    w.writeln(t, " = buf[*off : *off+", nv, "]");
                    w.writeln("*off += ", nv);
                    break;
                case Mode::reader:
                    w.writeln("{");
                    {
                        auto s = w.indent_scope();
                        read_n("b", "int(" + n + ")");
                        w.writeln(t, " = b");
                    }
                    w.writeln("}");
                    break;
                case Mode::append:
                case Mode::count:
                    MAYBE_VOID(r, check_count(target, len));
                    put_bytes(t);
                    break;
            }
            return {};
        }
    };

    // --- 値の形 ------------------------------------------------------------
    //
    // 分岐の腕の field は、どの腕にも同じ名前と Go の型である物だけが普通の field。それ以外は
    // 腕ごとの型 X_<腕> に入れ、X の `Variant` がどれか 1 つを指す。
    //
    //   既定 (interface)  Variant は X_Variant (interface)。nil はどの腕でもない
    //   noheap            Variant は全部の腕を並べた struct。Arm がどの腕か (0 はどれでもない)
    //
    // どちらでも、腕の field は accessor `Name() (値, bool)` と `SetName(値) bool` で触れる。

    struct Member {
        std::string name;
        std::string type;
        std::vector<Node<Field>> leaves;  // この member になる field (平らなら腕の数だけ)
    };
    struct Variant;
    struct Shape {
        std::vector<Member> members;
        std::vector<Variant> variants;
    };
    struct VariantArm {
        std::string type;   // X_<腕>
        std::string field;  // noheap で Variant の中に並べる名前
        std::string tag;    // noheap の Arm の値
        Node<Body> body;
        Shape shape;

        bool empty() const {
            return shape.members.empty() && shape.variants.empty();
        }
    };
    struct Variant {
        std::string field;  // Variant / Variant_<対象>
        std::string type;   // interface か struct の名前
        std::string arm_type;
        bool noheap = false;
        Node<ConditionalExpr> branch;
        std::vector<VariantArm> arms;
        std::vector<Node<Body>> none;  // 値を持たない腕 (Variant は nil)
        bool fallthrough = false;
    };

    // 腕の条件の綴りを Go の名前の一部にする。名前と数はそのまま、それ以外は記号を語にする。
    // `Default` は既定の腕、`Variant` と `Arm` は生成する型の名前なので、同じ綴りの腕に `_` を足す。
    std::string arm_name(const lowering::UnionArm& arm) {
        if (arm.is_default) {
            return "Default";
        }
        auto& s = arm.label;
        // ASCII でない字も語の字 (camel が u<16 進> にする): 捨てると 小 と 大 が同じ名前になる
        auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
        if (std::ranges::all_of(s, [&](char c) { return word(c) && static_cast<unsigned char>(c) < 0x80; })) {
            return s == "Default" || s == "Variant" || s == "Arm" ? s + "_" : s;
        }
        static constexpr std::pair<std::string_view, std::string_view> marks[] = {
            {"..=", "To"}, {"..", "Until"}, {"==", "Eq"}, {"!=", "Ne"}, {">=", "Ge"}, {"<=", "Le"}, {"&&", "And"}, {"||", "Or"},
            {"<<", "Shl"}, {">>", "Shr"}, {">", "Gt"}, {"<", "Lt"}, {"&", "BitAnd"}, {"|", "BitOr"}, {"^", "BitXor"}, {"~", "BitNot"},
            {"!", "Not"}, {"+", "Plus"}, {"-", "Minus"}, {"*", "Mul"}, {"/", "Div"}, {"%", "Mod"}, {",", "Or"}, {"?", "Then"}, {":", "Else"}};
        std::string out;
        for (std::size_t i = 0; i < s.size();) {
            if (word(s[i])) {
                auto j = i;
                while (j < s.size() && word(s[j])) {
                    j++;
                }
                auto text = s.substr(i, j - i);
                out += std::isdigit(static_cast<unsigned char>(text[0])) ? text : camel(text);
                i = j;
                continue;
            }
            auto it = std::ranges::find_if(marks, [&](auto& m) { return std::string_view(s).substr(i).starts_with(m.first); });
            if (it != std::end(marks)) {
                out += it->second;
                i += it->first.size();
                continue;
            }
            i++;  // 空白、括弧、`.`
        }
        return out;
    }

    // 2 つの型の値を両方入れられる Go の型。無ければ空。
    std::string merged_type(std::string_view l, std::string_view r) {
        if (l == r) {
            return std::string(l);
        }
        if (is_go_int(l) && is_go_int(r)) {
            auto lb = int_bits_of(l), rb = int_bits_of(r);
            bool ls = l.starts_with("int"), rs = r.starts_with("int");
            if (ls == rs) {
                return std::string(lb >= rb ? l : r);
            }
            auto unsigned_bits = ls ? rb : lb;
            auto signed_bits = ls ? lb : rb;
            auto bits = signed_bits > unsigned_bits ? signed_bits : unsigned_bits * 2;
            return bits <= 64 ? std::format("int{}", bits) : std::string{};
        }
        // 長さの違う固定長の配列 (`[16]u8` / `[4]u8`) はスライスにする。
        if (!array_elem(l).empty() && array_elem(l) == array_elem(r)) {
            return "[]" + std::string(array_elem(l));
        }
        return {};
    }

    // `fn decode` の本体が、他の事をする前に field 全体へ代入する field。前の値は見えないので、
    // 新しい値に戻す代入が要らない。見るのは本体の直下の文だけ (分岐や loop の中の代入は
    // 起きないことがある)。
    std::set<std::uint32_t> fields_stored_first(Arena& a, SideTables& tables, Node<Function> decode) {
        std::set<std::uint32_t> stored, used;
        const auto format = decode.ref(a)->belong;
        bool use_all = false;
        auto look = [&](NodeAny root) {
            if (!root) {
                return;
            }
            visit_all(a, root, [&](NodeAny n) {
                if (n.as_any<Return>()) {
                    use_all = true;  // この後の文は実行されないことがある
                }
                if (auto id = n.as_any<Ident>()) {
                    if (auto* r = tables.table<Resolution>().get(id); r && r->target) {
                        used.insert(r->target.id());
                        if (auto fn = r->target.as_any<Function>(); fn && fn.ref(a)->belong == format) {
                            use_all = true;  // メソッドはどの field も使える
                        }
                    }
                }
                return !use_all;
            });
        };
        for (auto& s : decode.ref(a)->body.ref(a)->statements) {
            auto assign = s.as_any<Assign>();
            auto left = assign && assign.ref(a)->op == BinaryOp::assign ? referenced_name(a, assign.ref(a)->assignee) : nullref;
            if (left) {
                look(assign.ref(a)->value);
                auto* r = tables.table<Resolution>().get(left);
                if (r && r->target.as_any<Field>() && !use_all && !used.contains(r->target.id())) {
                    stored.insert(r->target.id());
                }
            }
            else {
                look(s);
            }
            if (use_all) {
                break;
            }
        }
        return stored;
    }

    struct ShapeBuilder {
        GoPrinter& g;
        bool noheap;
        // この format から作る型と定数の名前。重なれば断る。
        std::set<std::string> types;
        std::optional<std::set<std::string>> declared;  // 利用者の書いた型の名前

        expected<Shape> body(Node<Body> b, const std::string& prefix) {
            auto& a = g.a;
            Shape out;
            std::set<std::string> fields;  // この struct の Variant の名前
            MAYBE_VOID(r, statements(b, prefix, fields, out));
            return out;
        }

        expected<void> statements(Node<Body> b, const std::string& prefix, std::set<std::string>& fields, Shape& out) {
            auto& a = g.a;
            for (auto& s : b.ref(a)->statements) {
                if (auto f = s.as_any<Field>()) {
                    if (!is_layout_field(a, f) || strip_wrappers(a, f.ref(a)->type).as_any<StructUnionType>()) {
                        continue;
                    }
                    auto name = std::string(name_of(a, f));
                    if (name.empty()) {
                        continue;
                    }
                    MAYBE(t, type_of(f));
                    out.members.push_back(Member{.name = name, .type = t, .leaves = {f}});
                }
                else if (auto c = s.as_any<ConditionalExpr>()) {
                    MAYBE_VOID(r, branch(c, prefix, fields, out));
                }
            }
            return {};
        }

        expected<std::string> type_of(Node<Field> f) {
            return g.type_name(f.ref(g.a)->type);
        }

        expected<void> branch(Node<ConditionalExpr> c, const std::string& prefix, std::set<std::string>& fields, Shape& out) {
            auto& a = g.a;
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "a match with several default cases is not supported yet");
            }
            auto info = lowering::classify_union(g.lc, c, [&](Node<Field> l, Node<Field> r) {
                auto lt = type_of(l);
                auto rt = type_of(r);
                return lt && rt && *lt == *rt;
            });
            if (info.shape == lowering::UnionShape::none) {
                return {};
            }
            if (info.shape == lowering::UnionShape::flat) {
                std::vector<Member> merged;
                for (auto& arm : info.arms) {
                    if (arm.fails) {
                        continue;
                    }
                    Shape sub;
                    MAYBE_VOID(r, statements(arm.block.ref(a)->body, prefix, fields, sub));
                    for (auto& m : sub.members) {
                        auto it = std::ranges::find(merged, m.name, &Member::name);
                        if (it == merged.end()) {
                            merged.push_back(std::move(m));
                        }
                        else {
                            it->leaves.insert(it->leaves.end(), m.leaves.begin(), m.leaves.end());
                        }
                    }
                }
                std::ranges::move(merged, std::back_inserter(out.members));
                return {};
            }
            const bool first = fields.empty();
            const bool optional = info.shape == lowering::UnionShape::optional;
            const auto subject = camel(lowering::union_subject(g.lc, c));
            Variant v{.noheap = noheap, .branch = c, .fallthrough = info.fallthrough};
            v.field = first ? "Variant" : "Variant_" + subject;
            if (fields.contains(v.field)) {
                // 同じ対象を見る分岐が並ぶ (`if flags & 1 == 1:` の次に `if flags & 2 == 2:`)。
                // 最初の腕の条件の名前で分ける。
                v.field = "Variant_" + arm_name(info.arms.front());
            }
            if (!fields.insert(v.field).second) {
                return unexpect_loc_error(c, "two branches of this format would both use the name {}", v.field);
            }
            v.type = prefix + "_" + v.field;
            v.arm_type = prefix + "_Arm" + v.field.substr(std::string_view("Variant").size());
            MAYBE_VOID(own, declare(c, v.type));
            if (noheap) {
                MAYBE_VOID(tag, declare(c, v.arm_type));
            }
            std::set<std::string> labels;
            for (auto& arm : info.arms) {
                auto b = arm.block.ref(a)->body;
                if (arm.fails) {
                    continue;
                }
                if (optional && arm.fields.empty() && arm.nested.empty()) {
                    v.none.push_back(b);
                    continue;
                }
                auto name = arm_name(arm);
                if (!labels.insert(name).second) {
                    return unexpect_loc_error(arm.block, "two cases of this branch have the same name {}, so a value cannot say which one it is", name);
                }
                VariantArm x{.body = b};
                // 2 つ目からの分岐の、対象の名前を含まない腕には、対象の名前を付ける。
                bool bare = c.as_any<Match>() || arm.is_default;
                x.type = prefix + "_" + name;
                if (!first && (bare || types.contains(x.type))) {
                    x.type = prefix + "_" + v.field.substr(std::string_view("Variant_").size()) + "_" + name;
                }
                x.tag = v.arm_type + "_" + name;
                x.field = name;
                MAYBE_VOID(t, declare(arm.block, x.type));
                if (noheap) {
                    MAYBE_VOID(t2, declare(arm.block, x.tag));
                }
                MAYBE(sub, body(b, x.type));
                x.shape = std::move(sub);
                v.arms.push_back(std::move(x));
            }
            // noheap の field の名前は大文字で始める。他の腕と重なれば頭に X を足す。
            for (auto& x : v.arms) {
                auto upper = x.field;
                upper[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(upper[0])));
                x.field = std::isupper(static_cast<unsigned char>(upper[0])) && (upper == x.field || !labels.contains(upper)) && upper != "Arm" ? upper : "X" + x.field;
            }
            out.variants.push_back(std::move(v));
            return {};
        }

        expected<void> declare(NodeAny origin, const std::string& name) {
            if (!types.insert(name).second) {
                return unexpect_loc_error(origin, "two generated names of this format are both {}", name);
            }
            // 腕の型の名前には `_` が入る。利用者の型の名前も `_` を残すので、重なりうる。
            if (!declared) {
                declared.emplace();
                auto add = [&](auto n) { declared->insert(decl_name(name_of(g.a, n))); };
                each_node<Format>(g.a, add);
                each_node<Enum>(g.a, add);
                each_node<State>(g.a, add);
            }
            if (declared->contains(name)) {
                return unexpect_loc_error(origin, "the generated name {} is also the name of a type in the source", name);
            }
            return {};
        }

        // 1 つの値の中で名前が重ならないこと。別々の分岐の腕も、同時に 1 つの値に入りうる。
        expected<std::set<std::string>> names(const Shape& s) {
            std::set<std::string> all;
            std::map<std::string, std::string> go;  // Go の名前から .bgn の名前へ
            auto add = [&](NodeAny at, const std::string& n) -> expected<void> {
                if (!all.insert(n).second) {
                    return unexpect_loc_error(at, "field {} is declared more than once for the same value", n);
                }
                auto [it, fresh] = go.emplace(field_name(n), n);
                if (!fresh) {
                    return unexpect_loc_error(at, "fields {} and {} have the same Go name {}", it->second, n, it->first);
                }
                return {};
            };
            for (auto& m : s.members) {
                MAYBE_VOID(r, add(m.leaves.front(), m.name));
            }
            for (auto& v : s.variants) {
                std::set<std::string> here;
                for (auto& arm : v.arms) {
                    MAYBE(inner, names(arm.shape));
                    here.insert(inner.begin(), inner.end());
                }
                for (auto& n : here) {
                    MAYBE_VOID(r, add(v.branch, n));
                }
            }
            return all;
        }
    };

    std::string setter_name(std::string_view raw) {
        return "Set" + camel(raw);
    }

    expected<Shape> value_shape(GoPrinter& g, Node<Body> b, const std::string& name, bool noheap) {
        ShapeBuilder s{.g = g, .noheap = noheap};
        MAYBE(shape, s.body(b, name));
        MAYBE(names, s.names(shape));
        // accessor と setter は、struct の field と名前が重なってはいけない。
        std::set<std::string> fields;
        for (auto& m : shape.members) {
            fields.insert(field_name(m.name));
        }
        for (auto& v : shape.variants) {
            for (auto& n : names) {
                if (fields.contains(setter_name(n)) && !std::ranges::contains(shape.members, n, &Member::name)) {
                    return unexpect_loc_error(v.branch, "field {} needs a method {}, which is also the name of a field", n, setter_name(n));
                }
            }
        }
        return std::move(shape);
    }

    // f(腕の中の member、その腕)
    void each_arm_member(const Shape& s, const std::function<void(const Member&, const VariantArm&)>& f) {
        for (auto& v : s.variants) {
            for (auto& arm : v.arms) {
                for (auto& m : arm.shape.members) {
                    f(m, arm);
                }
                each_arm_member(arm.shape, f);
            }
        }
    }

    // 腕の field ごとの accessor の型。1 つの型にできなければ空 (accessor を出さない)。
    std::map<std::string, std::string> accessor_types(const Shape& s) {
        std::map<std::string, std::string> out;
        each_arm_member(s, [&](const Member& m, const VariantArm&) {
            auto [it, fresh] = out.emplace(m.name, m.type);
            if (!fresh && !it->second.empty()) {
                it->second = merged_type(it->second, m.type);
            }
        });
        return out;
    }

    // 分岐の中の field の置き場所と、腕に入った所ですることを表に入れる。
    void place_fields(GoPrinter& g, Node<Format> fmt, const Shape& shape, UnionTables& out) {
        auto& a = g.a;
        auto access = accessor_types(shape);
        std::function<void(const Shape&, Node<Body>)> walk = [&](const Shape& s, Node<Body> parent) {
            for (auto& v : s.variants) {
                ArmEntry base{.parent = parent, .field = v.field, .variant_type = v.type, .noheap = v.noheap};
                for (auto b : v.none) {
                    out.arms[b.id()] = base;
                }
                if (v.fallthrough) {
                    out.no_arm[v.branch.id()] = base;
                }
                for (auto& arm : v.arms) {
                    auto e = base;
                    e.type = arm.type;
                    e.arm_field = arm.field;
                    e.tag = arm.tag;
                    e.has_members = !arm.empty();
                    out.arms[arm.body.id()] = e;
                    for (auto& m : arm.shape.members) {
                        for (auto f : m.leaves) {
                            out.places[f.id()] = Place{.type = m.type, .arm = arm.body, .access = access[m.name]};
                        }
                    }
                    walk(arm.shape, arm.body);
                }
            }
        };
        walk(shape, nullref);
        // 必ず失敗する腕の field は値に無いので、その腕の中だけの struct に読む。
        visit_all(a, fmt.ref(a)->body, [&](NodeAny n) {
            if (n.as_any<Format>() || n.as_any<Function>()) {
                return false;
            }
            auto c = n.as_any<ConditionalExpr>();
            if (!c) {
                return true;
            }
            for (auto& blk : c.ref(a)->blocks) {
                auto b = blk.ref(a)->body;
                bool fails = std::ranges::any_of(b.ref(a)->statements, [](auto& s) { return static_cast<bool>(s.template as_any<ExplicitError>()); });
                if (!fails || out.arms.contains(b.id())) {
                    continue;
                }
                std::map<std::string, std::string> fields;
                visit_all(a, b, [&](NodeAny x) {
                    if (auto f = x.as_any<Field>(); f && is_layout_field(a, f) && !name_of(a, f).empty()) {
                        if (auto t = g.type_name(f.ref(a)->type)) {
                            auto [it, _] = fields.emplace(field_name(name_of(a, f)), *t);
                            out.places[f.id()] = Place{.type = it->second, .arm = b};
                        }
                    }
                    return true;
                });
                if (!fields.empty()) {
                    ArmEntry e;
                    for (auto& [n2, t] : fields) {
                        e.local += (e.local.empty() ? "" : "; ") + n2 + " " + t;
                    }
                    out.arms[b.id()] = e;
                }
            }
            return true;
        });
    }

    // 分岐の外から同じ名前で読む field (binder が合成した UnionType の field) の置き場所。
    void place_merged(Arena& a, UnionTables& out) {
        std::vector<Node<Field>> merged;
        each_node<Field>(a, [&](Node<Field> f) {
            if (f.ref(a)->type.as_any<UnionType>()) {
                merged.push_back(f);
            }
        });
        for (auto f : merged) {
            std::vector<Node<UnionType>> stack{f.ref(a)->type.as_any<UnionType>()};
            const Place* found = nullptr;
            bool one_arm = true;
            while (!stack.empty()) {
                auto u = stack.back();
                stack.pop_back();
                for (auto& cand : u.ref(a)->candidates) {
                    auto cf = cand.ref(a)->field;
                    if (!cf) {
                        continue;
                    }
                    if (auto inner = cf.ref(a)->type.as_any<UnionType>()) {
                        stack.push_back(inner);
                    }
                    else if (auto it = out.places.find(cf.id()); it != out.places.end() && it->second.access) {
                        one_arm = one_arm && (!found || found->arm == it->second.arm);
                        found = &it->second;
                    }
                }
            }
            if (found) {
                auto p = *found;
                p.outside = true;
                if (!one_arm) {
                    p.arm = nullref;
                }
                out.places[f.id()] = std::move(p);
            }
        }
    }

    void write_members(CodeWriter& w, const Shape& s) {
        for (auto& m : s.members) {
            w.writeln(field_name(m.name), " ", m.type);
        }
        for (auto& v : s.variants) {
            w.writeln(v.field, " ", v.type, v.noheap ? "" : " // nil: no case applies");
        }
    }

    // 腕の型と、それを入れる Variant の型。
    void write_variants(CodeWriter& w, const Shape& s) {
        for (auto& v : s.variants) {
            w.writeln();
            if (v.noheap) {
                w.writeln("type ", v.arm_type, " uint16");
                w.writeln();
                w.writeln("// 0: no case applies");
                w.writeln("const (");
                {
                    auto in = w.indent_scope();
                    for (std::size_t i = 0; i < v.arms.size(); i++) {
                        w.writeln(v.arms[i].tag, i ? "" : std::format(" {} = iota + 1", v.arm_type));
                    }
                }
                w.writeln(")");
                w.writeln();
                w.writeln("type ", v.type, " struct {");
                {
                    auto in = w.indent_scope();
                    w.writeln("Arm ", v.arm_type);
                    for (auto& arm : v.arms) {
                        w.writeln(arm.field, " ", arm.type);
                    }
                }
                w.writeln("}");
            }
            else {
                w.writeln("type ", v.type, " interface {");
                {
                    auto in = w.indent_scope();
                    w.writeln("is", v.type, "()");
                }
                w.writeln("}");
            }
            for (auto& arm : v.arms) {
                w.writeln();
                w.writeln("type ", arm.type, " struct {");
                {
                    auto in = w.indent_scope();
                    write_members(w, arm.shape);
                }
                w.writeln("}");
                if (!v.noheap) {
                    w.writeln();
                    w.writeln("func (*", arm.type, ") is", v.type, "() {}");
                }
                write_variants(w, arm.shape);
            }
        }
    }

    // name を持つ腕の中で emit(腕の値の綴り、member) を綴る switch。
    void switch_arms(CodeWriter& w, const Shape& s, const std::string& base, const std::string& name, std::size_t depth,
                     const std::function<void(const std::string&, const Member&)>& emit) {
        std::function<bool(const Shape&)> has = [&](const Shape& x) {
            return std::ranges::contains(x.members, name, &Member::name) ||
                   std::ranges::any_of(x.variants, [&](auto& v) { return std::ranges::any_of(v.arms, [&](auto& arm) { return has(arm.shape); }); });
        };
        for (auto& v : s.variants) {
            if (!std::ranges::any_of(v.arms, [&](auto& arm) { return has(arm.shape); })) {
                continue;
            }
            auto var = depth ? std::format("arm{}", depth + 1) : std::string("arm");
            auto at = base + "." + v.field;
            w.writeln("switch ", v.noheap ? at + ".Arm" : std::format("{} := {}.(type)", var, at), " {");
            for (auto& arm : v.arms) {
                if (!has(arm.shape)) {
                    continue;
                }
                w.writeln("case ", v.noheap ? arm.tag : "*" + arm.type, ":");
                auto in = w.indent_scope();
                if (v.noheap) {
                    w.writeln(var, " := &", at, ".", arm.field);
                }
                else {
                    w.writeln("if ", var, " == nil {");
                    {
                        auto in2 = w.indent_scope();
                        w.writeln("break");
                    }
                    w.writeln("}");
                }
                if (auto it = std::ranges::find(arm.shape.members, name, &Member::name); it != arm.shape.members.end()) {
                    emit(var, *it);
                }
                else {
                    switch_arms(w, arm.shape, var, name, depth + 1, emit);
                }
            }
            w.writeln("}");
        }
    }

    // 型 t の value が、field m の .bgn の幅に入らない条件 (if の頭)。必ず入るなら空。
    std::string overflow(Arena& a, const Member& m, std::string_view t) {
        if (backend::codec::float_bits(a, m.leaves.front().ref(a)->type) == 16) {
            return "x := math.Abs(float64(value)); x >= 65520 && x <= math.MaxFloat32";
        }
        auto it = strip_wrappers(a, m.leaves.front().ref(a)->type).as_any<IntType>();
        if (!it || !is_go_int(t)) {
            return {};
        }
        std::size_t bits = it.ref(a)->bit_size, have = int_bits_of(t);
        bool sign = it.ref(a)->is_signed, have_sign = t.starts_with("int");
        std::string out;
        auto top = bits - sign;
        if (top < have - have_sign) {
            out = std::format("value > {}", (std::uint64_t(1) << top) - 1);
        }
        if (have_sign && !sign) {
            out = "value < 0" + (out.empty() ? "" : " || " + out);
        }
        else if (have_sign && bits < have) {
            out = std::format("value < -{}", std::uint64_t(1) << (bits - 1)) + (out.empty() ? "" : " || " + out);
        }
        return out;
    }

    void write_accessors(CodeWriter& w, Arena& a, const std::string& type, const Shape& shape) {
        std::vector<std::string> order;
        each_arm_member(shape, [&](const Member& m, const VariantArm&) {
            if (std::ranges::find(order, m.name) == order.end()) {
                order.push_back(m.name);
            }
        });
        auto types = accessor_types(shape);
        for (auto& name : order) {
            auto t = types[name];
            if (t.empty()) {
                continue;  // 腕ごとに別の物。Variant から読む
            }
            auto get = field_name(name);
            auto set = setter_name(name);
            w.writeln();
            w.writeln("// ", get, " returns the field ", name, ", or false if the current case does not have it.");
            w.writeln("func (t *", type, ") ", get, "() (value ", t, ", ok bool) {");
            {
                auto in = w.indent_scope();
                switch_arms(w, shape, "t", name, 0, [&](const std::string& arm, const Member& m) {
                    auto x = arm + "." + get;
                    w.writeln("return ", m.type == t ? x : t.starts_with("[]") ? x + "[:]" : std::format("{}({})", t, x), ", true");
                });
                w.writeln("return value, false");
            }
            w.writeln("}");
            w.writeln();
            w.writeln("// ", set, " sets the field ", name, ". It returns false, and changes nothing, if the");
            w.writeln("// current case does not have the field or its type cannot hold the value.");
            w.writeln("func (t *", type, ") ", set, "(value ", t, ") bool {");
            {
                auto in = w.indent_scope();
                switch_arms(w, shape, "t", name, 0, [&](const std::string& arm, const Member& m) {
                    auto x = arm + "." + get;
                    if (t.starts_with("[]") && m.type != t) {
                        w.writeln("if len(value) != len(", x, ") {");
                        {
                            auto in2 = w.indent_scope();
                            w.writeln("return false");
                        }
                        w.writeln("}");
                        w.writeln("copy(", x, "[:], value)");
                        w.writeln("return true");
                        return;
                    }
                    if (auto cond = overflow(a, m, t); !cond.empty()) {
                        w.writeln("if ", cond, " {");
                        {
                            auto in2 = w.indent_scope();
                            w.writeln("return false");
                        }
                        w.writeln("}");
                    }
                    w.writeln(x, " = ", m.type == t ? "value" : std::format("{}(value)", m.type));
                    w.writeln("return true");
                });
                w.writeln("return false");
            }
            w.writeln("}");
        }
    }

    expected<void> set_members(GoPrinter& g, Node<Body> b) {
        MAYBE(shape, value_shape(g, b, "X", false));
        for (auto& m : shape.members) {
            g.members[m.name] = m.type;
        }
        return {};
    }

    // 生成した宣言と、それが型として使う名前 (値で持つものと全部)。
    struct Emitted {
        CodeWriter w;
        std::set<std::string> uses;
        std::set<std::string> value_uses;  // スライス越しでないもの (再帰すると Go の型にならない)
        std::set<std::string> fns;         // 呼ぶ fn (Go の名前)
        std::set<std::string> consts;      // 使うトップレベルの定数 (Go の名前)
        std::string note;  // 使う人に伝える文 (型だけを出した、config.type を当てていない)
    };

    void names_in(std::string_view type, std::set<std::string>& out) {
        std::string cur;
        for (std::size_t i = 0; i <= type.size(); i++) {
            char ch = i < type.size() ? type[i] : ' ';
            if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') {
                cur += ch;
                continue;
            }
            if (!cur.empty() && std::isupper(static_cast<unsigned char>(cur[0]))) {
                out.insert(cur);
            }
            cur.clear();
        }
    }

    expected<Emitted> emit_format(Arena& a, SideTables& tables, Node<Format> fmt, const LocalNames::Set& globals, const UnionTables& unions, bool no_range_check, bool no_peek_check, bool no_terminator_check, bool no_literal_check, bool native_float_cast) {
        GoPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .self_format = fmt, .unions = &unions, .native_float_cast = native_float_cast};
        auto* state = tables.table<FormatState>().get(fmt);
        Node<Function> custom_decode = state && state->decode_kind == FormatKind::custom ? state->decode_custom : nullref;
        Node<Function> custom_encode = state && state->encode_kind == FormatKind::custom ? state->encode_custom : nullref;
        if ((state && state->decode_kind == FormatKind::custom && !custom_decode) ||
            (state && state->encode_kind == FormatKind::custom && !custom_encode)) {
            return unexpect_loc_error(fmt, "custom encode / decode without its function");
        }
        // encode は値を変えない。fn encode の中で自分の field に代入すると、
        // Append / EncodedSize を呼ぶたびに値が変わる (EncodedSize の後の Encode が違うバイトを出す)。
        if (custom_encode) {
            MAYBE_VOID(ok, check_custom_encode(a, tables, custom_encode));
        }
        auto name = decl_name(name_of(a, fmt));
        const bool noheap = unions.noheap(fmt);
        MAYBE(shape, value_shape(p, fmt.ref(a)->body, name, noheap));
        for (auto& m : shape.members) {
            p.members[m.name] = m.type;
        }

        bool dec_position = needs_position(tables, fmt, true);
        bool enc_position = needs_position(tables, fmt, false);
        const bool at_offset = lowering::reads_at_offset(p.lc, fmt);

        // 口ごとに本体を展開する。局所変数の名前も口ごとに決めるので、位置を受ける引数の
        // 名前 (要らない口では空) は本体と一緒に返す。
        struct Expanded {
            CodeWriter w;
            std::string place;
            std::string input_at;
        };
        auto expand = [&](Mode mode, bool decode) -> expected<Expanded> {
            CodeWriter w;
            std::string place;
            auto custom = decode ? custom_decode : custom_encode;
            p.names.begin(globals, custom ? custom.ref(a)->body : fmt.ref(a)->body);
            for (auto sv : state_params(tables, fmt, decode)) {
                p.names.reserve(name_of(a, sv));
            }
            p.locals.clear();
            p.mode = mode;
            p.replaced.clear();
            p.made_data.clear();
            p.made_length.clear();
            p.arm_vars.clear();
            GoCodec g{p, w, mode};
            g.no_range_check = no_range_check;
            g.no_peek_check = no_peek_check;
            g.no_terminator_check = no_terminator_check;
            g.no_literal_check = no_literal_check;
            g.native_float_cast = native_float_cast;
            p.stream_position = [&g] { return g.position(); };
            struct Leave {
                GoPrinter& p;
                ~Leave() {
                    p.stream_position = {};
                }
            } leave{p};
            if (needs_position(tables, fmt, decode)) {
                if (mode == Mode::reader) {
                    g.pos = place = p.names.of(derived_name("pos", fmt));
                }
                else if (mode != Mode::count) {
                    g.base = place = p.names.of(derived_name("base", fmt));
                }
            }
            if (at_offset && decode) {
                g.input_at = p.names.of(derived_name("inputAt", fmt));
            }
            auto input_at = g.input_at;
            if (custom) {
                if (decode) {
                    // 新しい値から始める。前の decode の値は残さない。
                    const auto stored_first = fields_stored_first(a, tables, custom);
                    for (auto& m : shape.members) {
                        if (m.leaves.size() != 1 || !stored_first.contains(m.leaves[0].id())) {
                            w.writeln("t.", field_name(m.name), " = ", zero_value(m.type));
                        }
                    }
                    // 腕は代入が作る。
                    for (auto& v : shape.variants) {
                        w.writeln("t.", v.field, " = ", v.noheap ? v.type + "{}" : "nil");
                    }
                }
                MAYBE_VOID(r, g.run_custom(custom, decode));
            }
            else {
                MAYBE_VOID(r, g.run(fmt, decode));
            }
            return Expanded{std::move(w), std::move(place), std::move(input_at)};
        };
        auto use_types = [&](Emitted& out) {
            auto use = [&](const std::string& t, bool by_value) {
                names_in(t, out.uses);
                if (by_value && !t.starts_with("[]")) {
                    names_in(t, out.value_uses);
                }
            };
            for (auto& m : shape.members) {
                use(m.type, true);
            }
            each_arm_member(shape, [&](const Member& m, const VariantArm&) { use(m.type, noheap); });
        };
        if (auto bits = lowering::bits_without_codec(p.lc, fmt)) {
            auto why = lowering::no_codec_message(name, *bits);
            Emitted out{.note = why + "; only its type is generated"};
            out.w.writeln("// ", why, ".");
            out.w.writeln("// The format that holds it reads and writes its fields.");
            out.w.writeln("type ", name, " struct {");
            {
                auto s = out.w.indent_scope();
                write_members(out.w, shape);
            }
            out.w.writeln("}");
            use_types(out);
            return out;
        }
        MAYBE(slice, expand(Mode::slice, true));
        MAYBE(reader, expand(Mode::reader, true));
        MAYBE(append, expand(Mode::append, false));
        MAYBE(count, expand(Mode::count, false));

        CodeWriter w;
        w.writeln("type ", name, " struct {");
        {
            auto s = w.indent_scope();
            write_members(w, shape);
        }
        w.writeln("}");
        write_variants(w, shape);
        write_accessors(w, a, name, shape);
        auto func = [&](std::string_view sig, CodeWriter&& b, std::initializer_list<std::string_view> head,
                        std::string_view tail) {
            w.writeln();
            w.writeln("func (t *", name, ") ", sig, " {");
            {
                auto s = w.indent_scope();
                for (auto h : head) {
                    w.writeln(h);
                }
                w.write(std::move(b));
                w.writeln(tail);
            }
            w.writeln("}");
        };
        // state か位置を受け取る format は本体を *Impl にして引数で受け、公開の
        // 口は新しい state を作って呼ぶ (ebm2go の *_impl と同じ形)。位置は公開の
        // 口を呼んだ時点を 0 とする: off や out に既に入っている分は数えない。
        // 本体の最後が return / 抜け出しの無いループなら、末尾の return は届かない (vet が咎める)。
        bool dec_terminal = ends_terminal(a, custom_decode ? custom_decode.ref(a)->body : fmt.ref(a)->body);
        bool enc_terminal = ends_terminal(a, custom_encode ? custom_encode.ref(a)->body : fmt.ref(a)->body);
        std::string_view dec_tail = dec_terminal ? "" : "return nil";
        std::string_view enc_tail = enc_terminal ? "" : "return out, nil";
        auto dec_states = state_params(tables, fmt, true);
        auto enc_states = state_params(tables, fmt, false);
        auto sig = [&](const std::vector<Node<StateVariable>>& v) {
            std::string out;
            for (auto sv : v) {
                auto t = p.type_name(sv.ref(a)->type);
                out += std::format(", {} *{}", state_name(a, sv), t ? *t : "struct{}");
            }
            return out;
        };
        auto fresh = [&](const std::vector<Node<StateVariable>>& v) {
            std::vector<std::string> out;
            for (auto sv : v) {
                auto t = p.type_name(sv.ref(a)->type);
                out.push_back(std::format("{} := &{}{{}}", state_name(a, sv), t ? *t : "struct{}"));
            }
            return out;
        };
        auto wrapper = [&](std::string_view public_sig, const std::vector<Node<StateVariable>>& v, std::string call,
                           std::initializer_list<std::string_view> doc = {}, const std::vector<std::string>& head = {}) {
            w.writeln();
            for (auto line : doc) {
                w.writeln(line);
            }
            w.writeln("func (t *", name, ") ", public_sig, " {");
            {
                auto s = w.indent_scope();
                for (auto& line : fresh(v)) {
                    w.writeln(line);
                }
                for (auto& line : head) {
                    w.writeln(line);
                }
                w.writeln("return ", call);
            }
            w.writeln("}");
        };
        if (dec_states.empty() && !dec_position && !at_offset) {
            func("DecodeSlice(buf []byte, off *int) error", std::move(slice.w), {}, dec_tail);
            func("Read(r io.Reader) error", std::move(reader.w), {}, dec_tail);
        }
        else {
            auto args = state_args(a, dec_states);
            auto input_param = [&](const Expanded& e) { return at_offset ? ", " + e.input_at + std::string(input_at_type) : std::string(); };
            func(std::format("decodeSliceImpl(buf []byte, off *int{}{}{}) error", dec_position ? ", " + slice.place + " int" : "", input_param(slice), sig(dec_states)), std::move(slice.w), {}, dec_tail);
            func(std::format("readImpl(r io.Reader{}{}{}) error", dec_position ? ", " + reader.place + " *int" : "", input_param(reader), sig(dec_states)), std::move(reader.w), {}, dec_tail);
            if (at_offset) {
                // state の引数名と重ならない名前にする
                LocalNames::Set taken;
                for (auto sv : dec_states) {
                    taken.insert(state_name(a, sv));
                }
                auto pick = [&](std::string n) {
                    while (taken.contains(n)) {
                        n += "_";
                    }
                    return n;
                };
                auto fn = pick("inputAt"), begin = pick("begin"), seen = pick("seen"), src = pick("src"), in = pick("in");
                auto head = fn + " :=" + std::string(input_at_type) + " {";
                std::vector<std::string> slice_head{begin + " := *off", head};
                for (auto& line : input_at_lines(begin)) {
                    slice_head.push_back(std::move(line));
                }
                slice_head.push_back("}");
                wrapper("DecodeSlice(buf []byte, off *int) error", dec_states, std::format("t.decodeSliceImpl(buf, off{}, {}{})", dec_position ? ", -*off" : "", fn, args), {}, slice_head);
                wrapper("Read(r io.Reader) error", dec_states, std::format("t.readImpl({}{}, {}{})", in, dec_position ? ", new(int)" : "", fn, args),
                        {"// Read keeps all bytes it takes from r in memory until it returns, because some",
                         "// fields are at an offset from the start of the input. To reach them it reads",
                         "// ahead, so r may end up past the end of the last field."},
                        {"var " + seen + " bytes.Buffer",
                         src + " := io.TeeReader(r, &" + seen + ")",
                         in + " := &io.LimitedReader{R: " + src + ", N: math.MaxInt64}",
                         head,
                         "\tif at < 0 || n < 0 || n > math.MaxInt64-at {",
                         "\t\treturn nil, io.ErrUnexpectedEOF",
                         "\t}",
                         "\tif more := at + n - int64(" + seen + ".Len()); toEnd || more > 0 {",
                         "\t\tvar err error",
                         "\t\tif toEnd {",
                         "\t\t\t_, err = io.Copy(io.Discard, " + src + ")",
                         "\t\t} else {",
                         "\t\t\t_, err = io.CopyN(io.Discard, " + src + ", more)",
                         "\t\t}",
                         "\t\t// what was read ahead is still to be read by the fields that follow",
                         "\t\t" + in + ".R = io.MultiReader(bytes.NewReader(" + seen + ".Bytes()[math.MaxInt64-" + in + ".N:]), " + src + ")",
                         "\t\tif err == io.EOF {",
                         "\t\t\terr = io.ErrUnexpectedEOF",
                         "\t\t}",
                         "\t\tif err != nil {",
                         "\t\t\treturn nil, err",
                         "\t\t}",
                         "\t}",
                         "\tif toEnd {",
                         "\t\tn = int64(" + seen + ".Len()) - at",
                         "\t}",
                         "\tif n < 0 {",
                         "\t\treturn nil, io.ErrUnexpectedEOF",
                         "\t}",
                         "\treturn " + seen + ".Bytes()[at : at+n : at+n], nil",
                         "}"});
            }
            else {
                wrapper("DecodeSlice(buf []byte, off *int) error", dec_states, std::format("t.decodeSliceImpl(buf, off{}{})", dec_position ? ", -*off" : "", args));
                wrapper("Read(r io.Reader) error", dec_states, std::format("t.readImpl(r{}{})", dec_position ? ", new(int)" : "", args));
            }
        }
        if (enc_states.empty() && !enc_position) {
            func("Append(out []byte) ([]byte, error)", std::move(append.w), {"var err error", "_ = err"}, enc_tail);
        }
        else {
            func(std::format("appendImpl(out []byte{}{}) ([]byte, error)", enc_position ? ", " + append.place + " int" : "", sig(enc_states)), std::move(append.w),
                 {"var err error", "_ = err"}, enc_tail);
            wrapper("Append(out []byte) ([]byte, error)", enc_states,
                    std::format("t.appendImpl(out{}{})", enc_position ? ", -len(out)" : "", state_args(a, enc_states)));
        }
        // 数える本体は state の有無によらず encodedSize で、公開の口は 0 から数え始める。
        func(std::format("encodedSize(out int{}) (int, error)", sig(enc_states)), std::move(count.w),
             {"var err error", "_ = err"}, enc_tail);
        wrapper("EncodedSize() (int, error)", enc_states,
                std::format("t.encodedSize(0{})", state_args(a, enc_states)),
                {"// EncodedSize returns how many bytes encoding this value produces, without",
                 "// encoding it (so a buffer can be allocated once). It fails where encoding would."});
        CodeWriter none;
        func("Decode(buf []byte) ([]byte, error)", std::move(none),
             {"var off int", "if err := t.DecodeSlice(buf, &off); err != nil {", "\treturn nil, err", "}"},
             "return buf[off:], nil");
        CodeWriter none2;
        func("Encode(buf []byte) ([]byte, error)", std::move(none2), {}, "return t.Append(buf[:0])");
        CodeWriter none3;
        func("Write(w io.Writer) error", std::move(none3),
             {"b, err := t.Append(nil)", "if err != nil {", "\treturn err", "}", "_, err = w.Write(b)"}, "return err");

        Emitted out{.w = std::move(w), .fns = p.called, .consts = p.consts};
        out.note = join_notes(lowering::word_format_note(p.lc, fmt), lowering::offset_field_note(p.lc, fmt));
        for (auto* v : {&dec_states, &enc_states}) {
            for (auto sv : *v) {
                if (auto t = p.type_name(sv.ref(a)->type)) {
                    names_in(*t, out.uses);
                }
            }
        }
        use_types(out);
        return out;
    }

    // トップレベルの fn を Go の関数にする。読み書きの無い fn だけ。失敗しうる fn は error も返す
    // (docs/size_and_lowering.md)。
    // owner があれば、その format のメソッド (`func (t *Owner) name(...)`)。
    expected<Emitted> emit_function(Arena& a, SideTables& tables, Node<Function> fn, const LocalNames::Set& globals, const UnionTables& unions, bool native_float_cast, Node<Format> owner = {}) {
        GoPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .unions = &unions, .native_float_cast = native_float_cast};
        auto r = fn.ref(a);
        if (owner) {
            MAYBE_VOID(ok, check_method(a, tables, fn));
            MAYBE_VOID(m, set_members(p, owner.ref(a)->body));
            p.self_format = owner;
        }
        else {
            MAYBE_VOID(ok, check_plain_function(a, tables, fn));
        }
        std::string params;
        p.names.begin(globals, r->body);
        for (auto& prm : r->parameters) {
            p.names.reserve(name_of(a, prm));
            MAYBE(t, p.type_name(prm.ref(a)->type));
            auto name = local_name(name_of(a, prm));
            p.locals[name] = t;
            params += (params.empty() ? "" : ", ") + name + " " + t;
        }
        p.in_function = true;
        auto why = codec::why_fails(a, tables, fn, native_float_cast);
        p.fn_fails = why.has_value();
        p.fn_safe = codec::safe_reads(a, tables, fn);
        if (auto rt = result_type(a, fn)) {
            MAYBE(t, p.type_name(rt));
            p.fn_return = t;
            p.fn_bool = static_cast<bool>(strip_wrappers(a, rt).as_any<BoolType>());
            if (!returns_on_all_paths(a, tables, r->body)) {
                return unexpect_loc_error(fn, "fn {} may end without returning a value", name_of(a, fn));
            }
        }
        CodeWriter body;
        MAYBE_VOID(b, p.body(body, r->body));
        CodeWriter w;
        auto head = owner ? std::format("func (t *{}) {}", decl_name(name_of(a, owner)), method_name(a, fn, owner)) : "func " + fn_name(a, fn);
        auto result = p.fn_return.empty() ? "" : " " + p.fn_return;
        if (why) {
            w.writeln("// It can fail: ", *why, ".");
            result = p.fn_return.empty() ? " error" : std::format(" ({}, error)", p.fn_return);
        }
        w.writeln(head, "(", params, ")", result, " {");
        {
            auto s = w.indent_scope();
            w.write(std::move(body));
            if (why && p.fn_return.empty() && !returns_on_all_paths(a, tables, r->body)) {
                w.writeln("return nil");
            }
        }
        w.writeln("}");
        Emitted out{.w = std::move(w), .fns = p.called, .consts = p.consts};
        if (why) {
            out.note = codec::failing_fn_note(a, tables, fn, native_float_cast);
        }
        for (auto& [_, t] : p.locals) {
            names_in(t, out.uses);
        }
        if (owner) {
            out.uses.insert(decl_name(name_of(a, owner)));
            out.fns.erase(method_key(a, fn, owner));  // 自分を呼ぶ再帰
        }
        return out;
    }

    expected<CodeWriter> emit_enum(Arena& a, SideTables& tables, Node<Enum> en) {
        GoPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}};
        auto r = en.ref(a);
        // 下地の型の無い enum は読み書きされない (field の型にならない)。値を
        // 区別できればよいので Go の int にする。
        std::string base = "int";
        if (r->base_type) {
            MAYBE(b, p.type_name(r->base_type));
            base = b;
        }
        auto name = decl_name(name_of(a, en));
        CodeWriter w;
        w.writeln("type ", name, " ", base);
        w.writeln();
        w.writeln("const (");
        {
            auto s = w.indent_scope();
            std::map<std::string, std::string> go;  // Go の名前から .bgn の名前へ
            for (auto& m : r->members) {
                if (auto [it, fresh] = go.emplace(camel(name_of(a, m)), name_of(a, m)); !fresh) {
                    return unexpect_loc_error(m, "enum members {} and {} have the same Go name {}{}", it->second, name_of(a, m), name, it->first);
                }
                auto v = const_int(a, tables, m.ref(a)->value);
                if (!v) {
                    return unexpect_loc_error(m, "enum member whose value is not a constant");
                }
                MAYBE_VOID(fits, codec::enum_value_fits(a, m, *v, r->base_type));
                w.writeln(name, camel(name_of(a, m)), " ", name, " = ", v->text());
            }
        }
        w.writeln(")");
        return w;
    }

    // 生成物が使いうるパッケージ (綴る名前と import の path)。最後の 2 つは言語内テストだけが使う。
    constexpr std::pair<std::string_view, std::string_view> go_packages[] = {
        {"bytes", "bytes"}, {"binary", "encoding/binary"}, {"errors", "errors"}, {"fmt", "fmt"}, {"io", "io"}, {"math", "math"}, {"reflect", "reflect"}, {"testing", "testing"}};

    // pkg の公開名 (`pkg.Upper`) を使っているか。使っていない import は Go のコンパイル
    // エラーなので、本体を組んでから import を決める。
    bool uses_pkg(std::string_view text, std::string_view pkg) {
        for (std::size_t pos = text.find(pkg); pos != std::string_view::npos; pos = text.find(pkg, pos + 1)) {
            auto end = pos + pkg.size();
            bool head = pos == 0 || !(std::isalnum(static_cast<unsigned char>(text[pos - 1])) || text[pos - 1] == '_' || text[pos - 1] == '.');
            bool tail = end + 1 < text.size() && text[end] == '.' && std::isupper(static_cast<unsigned char>(text[end + 1]));
            if (head && tail) {
                return true;
            }
        }
        return false;
    }

    void report(std::string_view msg) {
        futils::wrap::cerr_wrap() << "nast2go: " << msg << '\n';
    }

}  // namespace

NAST_BACKEND_ENTRY(GoConfig) {
    knobs.bind_Module(ctx, [](LangContext& c, Node<Module> n) -> expected<CodeWriter> {
        auto& a = c.arena();
        auto& tables = c.tables();
        // 入れ子の format / enum も外へ出す (Go に入れ子の型宣言は無い)。
        // 全部組んでから、飛ばした宣言を使うものと、値で自分を含むものを落とす。
        struct Decl {
            std::string name;
            std::string at = {};  // 宣言の場所 (行:桁)
            std::optional<Emitted> out = {};
            std::string skipped = {};  // 飛ばした理由
            // fn は呼ばれたときだけ出す。呼ばれない fn は組めなくても黙って外す
            // (組めない理由は呼ぶ側の format の理由に載せる)。
            bool is_fn = false;
            bool silent = false;
            // 呼ばれないので外した fn。言語内テストが使うなら、そちらの file に出す。
            std::optional<Emitted> unused = {};
        };
        bool no_peek_check = false;
        bool no_terminator_check = false;
        bool no_literal_check = false;
        bool no_range_check = false;  // 下で、modules を集めてから決める
        bool native_float_cast = false;
        std::vector<Decl> decls;
        LocalNames::Set globals;  // module の名前を分けた後で入れる
        UnionTables unions;
        std::set<std::string> seen;
        std::vector<std::string> skipped;  // 外した宣言 (--unhandled error で失敗にする)
        auto skip = [&](std::string msg) {
            report(msg);
            skipped.push_back(std::move(msg));
        };
        // 別の場所 (format の中、別の module) にある 2 つの型が同じ名前になる。片方だけ出すと、
        // もう片方を使う所が違う型を読むので、どちらも出さない。
        auto clash = [&](std::string_view name, Node<Statement> second) {
            if (auto it = std::ranges::find(decls, name, &Decl::name); it != decls.end()) {
                it->out.reset();
                auto loc = second.ref(a).loc();
                it->skipped = std::format("{}: two types have the name {} (the other one is at {}:{})", it->at, name, loc.line, loc.col);
            }
        };
        auto at = [&](Node<Statement> s) {
            auto loc = s.ref(a).loc();
            return std::format("{}:{}", loc.line, loc.col);
        };
        auto each_decl = [&](auto&& self, Node<Body> b) -> void {
            for (auto s : with_inline_formats(a, b)) {
                std::string name(name_of(a, s));
                if (auto fn = s.as_any<Function>(); fn && !fn.ref(a)->belong.as_any<Format>()) {
                    // トップレベルの fn。Go の名前空間は型と同じなので、型の Decl とは
                    // 別の鍵 (fn:) で持つ。
                    auto key = "fn:" + fn_name(a, fn);
                    if (!seen.insert(key).second) {
                        continue;
                    }
                    Decl d{.name = key, .is_fn = true};
                    if (auto r = emit_function(a, tables, fn, globals, unions, native_float_cast)) {
                        d.out = std::move(*r);
                    }
                    else {
                        auto loc = r.error().node.ref(a).loc();
                        d.skipped = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                    }
                    decls.push_back(std::move(d));
                    continue;
                }
                if (auto fn = s.as_any<Function>()) {
                    // format のメソッド。呼ばれたときだけ出す (トップレベルの fn と同じ)。
                    auto owner = method_owner(a, tables, fn);
                    if (!owner) {
                        continue;
                    }
                    auto key = "fn:" + method_key(a, fn, owner);
                    if (!seen.insert(key).second) {
                        continue;
                    }
                    Decl d{.name = key, .is_fn = true};
                    if (auto r = emit_function(a, tables, fn, globals, unions, native_float_cast, owner)) {
                        d.out = std::move(*r);
                    }
                    else {
                        auto loc = r.error().node.ref(a).loc();
                        d.skipped = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                    }
                    decls.push_back(std::move(d));
                    continue;
                }
                auto f = s.as_any<Format>();
                auto en = s.as_any<Enum>();
                if (auto st = s.as_any<State>()) {
                    // `state X:` は読み書きしない入れ物。struct だけ出す。
                    if (!seen.insert(decl_name(name)).second) {
                        clash(decl_name(name), s);
                        continue;
                    }
                    Decl d{.name = decl_name(name), .at = at(s)};
                    GoPrinter sp{.a = a, .tables = tables, .lc = lowering::Context{a, tables}};
                    auto shape = value_shape(sp, st.ref(a)->body, decl_name(name), false);
                    if (!shape) {
                        d.skipped = shape.error().message;
                    }
                    else if (!shape->variants.empty()) {
                        d.skipped = "fields inside a branch of a state";
                    }
                    else {
                        Emitted e;
                        e.w.writeln("type ", decl_name(name), " struct {");
                        {
                            auto ind = e.w.indent_scope();
                            write_members(e.w, *shape);
                        }
                        e.w.writeln("}");
                        for (auto& m : shape->members) {
                            auto& t = m.type;
                            names_in(t, e.uses);
                            if (!t.starts_with("[]")) {
                                names_in(t, e.value_uses);
                            }
                        }
                        d.out = std::move(e);
                    }
                    decls.push_back(std::move(d));
                    continue;
                }
                if (!f && !en) {
                    continue;
                }
                if (name.empty()) {
                    continue;  // field の型の位置に書いた名前の無い format。使う field が理由を言う
                }
                if (!seen.insert(decl_name(name)).second) {
                    clash(decl_name(name), s);
                    continue;
                }
                Decl d{.name = decl_name(name), .at = at(s)};
                if (f) {
                    auto r = emit_format(a, tables, f, globals, unions, no_range_check, no_peek_check, no_terminator_check, no_literal_check, native_float_cast);
                    if (r) {
                        d.out = std::move(*r);
                    }
                    else {
                        auto loc = r.error().node.ref(a).loc();
                        d.skipped = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                    }
                }
                else {
                    auto r = emit_enum(a, tables, en);
                    if (r) {
                        d.out = Emitted{.w = std::move(*r)};
                    }
                    else {
                        auto loc = r.error().node.ref(a).loc();
                        d.skipped = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                    }
                }
                decls.push_back(std::move(d));
                if (f) {
                    self(self, f.ref(a)->body);
                }
            }
        };
        // import した module の宣言も同じファイルに出す (Go のパッケージは 1 つ)。
        std::vector<Node<Module>> modules{n};
        each_node<Import>(a, [&](Node<Import> imp) {
            if (auto* res = tables.table<ImportResolution>().get(imp); res && res->module) {
                if (std::find(modules.begin(), modules.end(), res->module) == modules.end()) {
                    modules.push_back(res->module);
                }
            }
        });
        // format 型の値を整数として読む所 (配列の長さ / 整数との比較) を先に拾う。
        for (auto m : modules) {
            lowering::Context lc{a, tables};
            lowering::pick_implicit_ints(lc, m);
        }
        separate_module_types(a, tables, modules, [](std::string_view name) { return std::string(decl_name(name)); });
        for (auto m : modules) {
            auto top = a.make<Body>(m.ref(a).loc());
            top->statements = m.ref(a)->statements;
            name_inline_formats(a, top, "");
        }
        auto fn_spelling = [&](Node<Function> fn) { return fn_name(a, fn); };
        separate_module_names(a, tables, modules, fn_spelling, local_name, [&] {
            LocalNames::Set out;
            each_node<Format>(a, [&](Node<Format> f) { out.insert(decl_name(name_of(a, f))); });
            each_node<State>(a, [&](Node<State> st) { out.insert(decl_name(name_of(a, st))); });
            each_node<Enum>(a, [&](Node<Enum> en) {
                out.insert(decl_name(name_of(a, en)));
                for (auto& mem : en.ref(a)->members) {
                    out.insert(decl_name(name_of(a, en)) + camel(name_of(a, mem)));
                }
            });
            return out;
        });
        globals = module_names(a, fn_spelling, local_name);
        // 分岐の中の field の置き場所。別の format の field も読むので、先に全部集める
        // (組めない format の理由は、その format を出す所で言う)。
        if (auto flag = c.lang_config().union_mode; flag != "interface" && flag != "noheap") {
            return unexpect_loc_error(n, "unknown value \"{}\" for --union; use \"interface\" or \"noheap\"", flag);
        }
        std::vector<std::string> ignored;
        MAYBE(range_opt_out, check_setting(a, modules, "config.go.no_encode_range_check", c.lang_config().no_encode_range_check, ignored));
        no_range_check = range_opt_out;
        MAYBE(peek_opt_out, check_setting(a, modules, "config.go.no_peek_check", c.lang_config().no_peek_check, ignored));
        no_peek_check = peek_opt_out;
        MAYBE(terminator_opt_out, check_setting(a, modules, "config.go.no_terminator_check", c.lang_config().no_terminator_check, ignored));
        no_terminator_check = terminator_opt_out;
        MAYBE(literal_opt_out, check_setting(a, modules, "config.go.no_literal_check", c.lang_config().no_literal_check, ignored));
        no_literal_check = literal_opt_out;
        MAYBE(float_opt_out, check_setting(a, modules, "config.go.native_float_cast", c.lang_config().native_float_cast, ignored));
        native_float_cast = float_opt_out;
        for (auto& msg : ignored) {
            report(msg);
        }
        MAYBE(modes, union_modes(a, modules, "config.go.union", {"interface", "noheap"}, c.lang_config().union_mode));
        unions.modes = std::move(modes);
        {
            GoPrinter g{.a = a, .tables = tables, .lc = lowering::Context{a, tables}};
            std::vector<Node<Format>> formats;
            each_node<Format>(a, [&](Node<Format> f) { formats.push_back(f); });
            for (auto f : formats) {
                if (auto shape = value_shape(g, f.ref(a)->body, decl_name(name_of(a, f)), unions.noheap(f))) {
                    place_fields(g, f, *shape, unions);
                }
            }
            place_merged(a, unions);
        }
        for (auto m : modules) {
            auto top = a.make<Body>(m.ref(a).loc());
            top->statements = m.ref(a)->statements;
            each_decl(each_decl, top);
        }

        std::map<std::string, Decl*> by_name;
        for (auto& d : decls) {
            by_name[d.name] = &d;
        }
        // 値で自分へ戻ってくるもの (A が B を、B が A を値で持つ)。
        for (auto& d : decls) {
            if (!d.out) {
                continue;
            }
            std::set<std::string> visited;
            std::vector<std::string> stack(d.out->value_uses.begin(), d.out->value_uses.end());
            while (!stack.empty()) {
                auto cur = stack.back();
                stack.pop_back();
                if (cur == d.name) {
                    d.skipped = "contains itself by value (not a valid Go type)";
                    break;
                }
                if (!visited.insert(cur).second) {
                    continue;
                }
                if (auto it = by_name.find(cur); it != by_name.end() && it->second->out) {
                    stack.insert(stack.end(), it->second->out->value_uses.begin(), it->second->out->value_uses.end());
                }
            }
            if (!d.skipped.empty()) {
                d.out.reset();
            }
        }
        CodeWriter const_body;
        // トップレベルの定数 (`MAGIC ::= 0x...`)。整数に畳めたものは型を付けない
        // Go の定数にして、使う側の型に合わせさせる。
        std::set<std::string> seen_consts;
        std::set<std::string> skipped_consts;
        struct Const {
            std::string name;
            expected<std::string> text;
            std::set<std::string> uses;
        };
        std::vector<Const> consts;  // 式のまま出す定数
        std::vector<Node<Statement>> top_statements;
        for (auto m : modules) {
            for (auto& s : m.ref(a)->statements) {
                top_statements.push_back(s);
            }
        }
        for (auto& s : top_statements) {
            auto def = s.as_any<VariableDefinition>();
            if (!def || strip_paren(a, def.ref(a)->value).as_any<Import>()) {
                continue;  // `q ::= import(...)` は名前空間で、値ではない
            }
            if (!seen_consts.insert(local_name(name_of(a, def))).second) {
                continue;
            }
            auto name = local_name(name_of(a, def));
            if (auto v = const_uint(a, tables, def.ref(a)->value)) {
                const_body.writeln();
                const_body.writeln("const ", name, " = ", std::to_string(*v));
                continue;
            }
            // `TypeA ::= u16(1)` のような型つきの定数。定数どうしの参照が自分へ
            // 戻るものは Go で初期化できない。
            GoPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .native_float_cast = native_float_cast};
            if (auto* v = tables.table<ConstantValue>().get(def.ref(a)->value); v && v->kind == EvalKind::string) {
                std::string bytes;
                if (futils::base64::decode(v->string, bytes)) {
                    const_body.writeln();
                    const_body.writeln("const ", name, " = ", go_bytes(bytes));
                    continue;
                }
            }
            auto text = p.expr(def.ref(a)->value);
            bool cyclic = false;
            std::set<std::uint32_t> visited;
            std::vector<NodeAny> stack{def.ref(a)->value};
            while (!stack.empty() && !cyclic) {
                auto cur = stack.back();
                stack.pop_back();
                visit_all(a, cur, [&](NodeAny x) {
                    if (auto r = x.as_any<Reference>()) {
                        auto* res = tables.table<Resolution>().get(r.ref(a)->name);
                        if (auto d2 = res ? res->target.as_any<VariableDefinition>() : Node<VariableDefinition>{}) {
                            if (d2 == def) {
                                cyclic = true;
                            }
                            else if (visited.insert(d2.id()).second) {
                                stack.push_back(d2.ref(a)->value);
                            }
                        }
                    }
                    return !cyclic;
                });
            }
            if (cyclic) {
                text = unexpect_loc_error(def, "refers to itself");
            }
            consts.push_back({name, std::move(text), std::move(p.consts)});
        }
        // 飛ばした定数を使う定数も飛ばす。
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& k : consts) {
                if (skipped_consts.contains(k.name)) {
                    continue;
                }
                for (auto& u : k.uses) {
                    if (k.text && skipped_consts.contains(u)) {
                        k.text = unexpect_loc_error(n, "uses constant {}, which was skipped", u);
                    }
                }
                if (!k.text) {
                    skipped_consts.insert(k.name);
                    changed = true;
                }
            }
        }
        for (auto& k : consts) {
            if (!k.text) {
                skip(std::format("skipped constant {}: {}", k.name, k.text.error().message));
                continue;
            }
            // 三項 (即時の関数) と package math の関数は Go の定数にならないので var にする。
            const_body.writeln();
            const_body.writeln(k.text->find("func(") == std::string::npos && k.text->find("math.") == std::string::npos ? "const " : "var ", k.name, " = ", *k.text);
        }
        // 飛ばした宣言を使うものを落とす。落とすと次が出るので止まるまで。
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& d : decls) {
                if (!d.out) {
                    continue;
                }
                for (auto& u : d.out->uses) {
                    auto it = by_name.find(u);
                    if (it == by_name.end() || !it->second->out) {
                        d.skipped = it == by_name.end() ? std::format("uses undeclared type {}", u)
                                                        : std::format("uses skipped {}", u);
                        d.out.reset();
                        changed = true;
                        break;
                    }
                }
                if (!d.out) {
                    continue;
                }
                for (auto& u : d.out->consts) {
                    if (skipped_consts.contains(u)) {
                        d.skipped = std::format("uses constant {}, which was skipped", u);
                        d.out.reset();
                        changed = true;
                        break;
                    }
                }
                if (!d.out) {
                    continue;
                }
                for (auto& u : d.out->fns) {
                    auto it = by_name.find("fn:" + u);
                    if (it == by_name.end() || !it->second->out) {
                        d.skipped = it == by_name.end() ? std::format("calls undeclared fn {}", u)
                                                        : std::format("calls fn {}, which was skipped: {}", u, it->second->skipped);
                        d.out.reset();
                        changed = true;
                        break;
                    }
                }
            }
        }
        // 出す宣言から呼ばれる fn だけを残す。
        {
            std::set<std::string> reached;
            std::vector<std::string> stack;
            for (auto& d : decls) {
                if (!d.is_fn && d.out) {
                    stack.insert(stack.end(), d.out->fns.begin(), d.out->fns.end());
                }
            }
            while (!stack.empty()) {
                auto key = "fn:" + stack.back();
                stack.pop_back();
                if (!reached.insert(key).second) {
                    continue;
                }
                if (auto it = by_name.find(key); it != by_name.end() && it->second->out) {
                    stack.insert(stack.end(), it->second->out->fns.begin(), it->second->out->fns.end());
                }
            }
            for (auto& d : decls) {
                if (d.is_fn && !reached.contains(d.name)) {
                    d.unused = std::exchange(d.out, std::nullopt);
                    d.silent = true;
                }
            }
        }
        CodeWriter body;
        body.write(std::move(const_body));
        for (auto& d : decls) {
            if (d.silent) {
                continue;
            }
            body.writeln();
            if (d.out) {
                if (!d.out->note.empty()) {
                    report(d.is_fn ? d.out->note : std::format("{}: {}", d.at, d.out->note));
                }
                body.write(std::move(d.out->w));
                continue;
            }
            auto msg = std::format("skipped {}: {}", d.name, d.skipped);
            skip(msg);
            if (c.config().unhandled_mode == UnhandledMode::dummy) {
                body.writeln("// nast2go: ", msg);
            }
        }
        if (!c.lang_config().test_output.empty()) {
            auto& lang = c.lang_config();
            std::vector<Node<Test>> tests;
            for (auto& s : n.ref(a)->statements) {
                if (auto t = s.as_any<Test>()) {
                    tests.push_back(t);
                }
            }
            CodeWriter helpers;
            std::set<std::string> written;
            // 出した宣言だけで test が compile できるか。できなければその理由。
            // 普通の出力に無い fn は helpers に足す。
            auto need_fn = [&](auto&& self, const std::string& fn) -> std::string {
                auto it = by_name.find("fn:" + fn);
                if (it == by_name.end()) {
                    return std::format("calls undeclared fn {}", fn);
                }
                auto& d = *it->second;
                if (d.out || written.contains(d.name)) {
                    return {};
                }
                if (!d.unused) {
                    return std::format("calls fn {}, which was skipped: {}", fn, d.skipped);
                }
                written.insert(d.name);
                for (auto& f : d.unused->fns) {
                    if (auto why = self(self, f); !why.empty()) {
                        return why;
                    }
                }
                helpers.writeln();
                helpers.write(std::move(d.unused->w));
                return {};
            };
            auto missing = [&](Node<Test> t, const std::set<std::string>& fns) -> std::string {
                std::string why;
                visit_all(a, t.ref(a)->body, [&](NodeAny x) {
                    Node<Statement> target;
                    if (auto e = x.as_any<Expr>(); e && e.ref(a)->type) {
                        if (auto f = format_of(a, e.ref(a)->type)) {
                            target = f;
                        }
                    }
                    if (auto r = x.as_any<Reference>()) {
                        if (auto* res = tables.table<Resolution>().get(r.ref(a)->name)) {
                            target = res->target;
                        }
                    }
                    if (target.as_any<Format>() || target.as_any<Enum>()) {
                        auto it = by_name.find(decl_name(name_of(a, target)));
                        if (why.empty() && (it == by_name.end() || !it->second->out)) {
                            why = std::format("uses {}, which was skipped{}", name_of(a, target),
                                              it == by_name.end() ? "" : ": " + it->second->skipped);
                        }
                    }
                    else if (target.as_any<VariableDefinition>() && why.empty() && skipped_consts.contains(local_name(name_of(a, target)))) {
                        why = std::format("uses constant {}, which was skipped", name_of(a, target));
                    }
                    return true;
                });
                for (auto& f : fns) {
                    if (why.empty()) {
                        why = need_fn(need_fn, f);
                    }
                }
                return why;
            };
            auto slash = lang.input_path.find_last_of("/\\");
            auto file = std::string(lang.input_path.substr(slash == std::string_view::npos ? 0 : slash + 1));
            auto stem = file.substr(0, file.find('.'));
            for (auto& ch : stem) {
                if (!std::isalnum(static_cast<unsigned char>(ch)) && static_cast<unsigned char>(ch) < 0x80) {
                    ch = '_';
                }
            }
            // 補助の宣言は、test の中の名前と module 直下の名前のどれとも重ねない。
            LocalNames::Set used = globals;
            for (auto& d : decls) {
                used.insert(d.name);
            }
            for (auto t : tests) {
                visit_all(a, t.ref(a)->body, [&](NodeAny x) {
                    if (auto def = x.as_any<VariableDefinition>()) {
                        used.insert(local_name(name_of(a, def)));
                    }
                    return true;
                });
            }
            for (auto pkg : {"testing", "reflect"}) {
                if (!tests.empty() && used.contains(pkg)) {
                    return unexpect_loc_error(tests[0], "the name `{}` hides the Go package that the generated test uses", pkg);
                }
            }
            TestNames info{.file = file, .prefix = "test" + camel(stem)};
            while (used.contains(info.prefix + "Value") || used.contains(info.prefix + "Decode")) {
                info.prefix += "_";
            }
            auto entry = "Test" + camel(stem);
            while (used.contains(entry)) {
                entry += "_";
            }

            CodeWriter cases;
            for (auto t : tests) {
                auto name = t.ref(a)->name;
                std::string text;
                if (!futils::base64::decode(name.ref(a)->binary_value, text)) {
                    return unexpect_loc_error(t, "test name that cannot be decoded");
                }
                GoPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .test = &info, .unions = &unions, .native_float_cast = native_float_cast};
                p.names.begin(globals, t.ref(a)->body);
                CodeWriter w;
                std::string why;
                for (auto& s : t.ref(a)->body.ref(a)->statements) {
                    if (auto r = p.test_stmt(w, s); !r) {
                        auto loc = r.error().node.ref(a).loc();
                        why = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                        break;
                    }
                }
                if (why.empty()) {
                    why = missing(t, p.called);
                }
                cases.writeln("t.Run(", go_string(text), ", func(t *testing.T) {");
                {
                    auto ind = cases.indent_scope();
                    if (why.empty()) {
                        cases.write(std::move(w));
                    }
                    else {
                        // 出せなかった test は、黙って消さずに失敗させる。
                        skip(std::format("cannot generate test {}: {}", name.ref(a)->value, why));
                        cases.writeln("t.Fatalf(\"%s: %s\", ", p.position(t), ", ", go_string("this test could not be generated: " + why), ")");
                    }
                }
                cases.writeln("})");
            }

            CodeWriter all;
            if (!tests.empty()) {
                auto type = info.prefix + "Value";
                all.writeln();
                // decode の結果: 値か、失敗
                all.writeln("type ", type, "[T any] struct {");
                all.writeln("\tvalue *T");
                all.writeln("\terr   error");
                all.writeln("}");
                all.writeln();
                all.writeln("func ", info.prefix, "Decode[T any](decode func(*T, []byte, *int) error, data []byte) ", type, "[T] {");
                all.writeln("\tv, off := new(T), 0");
                all.writeln("\terr := decode(v, data, &off)");
                // 入力を全部読まなければ失敗 (docs/in_language_testing.md)
                all.writeln("\tif err == nil && off != len(data) {");
                all.writeln("\t\terr = fmt.Errorf(\"%d byte(s) left over\", len(data)-off)");
                all.writeln("\t}");
                all.writeln("\treturn ", type, "[T]{v, err}");
                all.writeln("}");
                all.writeln();
                all.writeln("func (v ", type, "[T]) failed() bool { return v.err != nil }");
                all.writeln();
                // use は値を返す。失敗していたら test を終わらせる
                all.writeln("func (v ", type, "[T]) use(t *testing.T, at string) *T {");
                all.writeln("\tt.Helper()");
                all.writeln("\tif v.err != nil {");
                all.writeln("\t\tt.Fatalf(\"%s: decoding failed: %v\", at, v.err)");
                all.writeln("\t}");
                all.writeln("\treturn v.value");
                all.writeln("}");
                all.write(std::move(helpers));
                all.writeln();
                all.writeln("func ", entry, "(t *testing.T) {");
                {
                    auto ind = all.indent_scope();
                    all.write(std::move(cases));
                }
                all.writeln("}");
            }
            auto text = all.to_string("\t");
            CodeWriter head;
            head.writeln("// Code generated by nast2go. DO NOT EDIT.");
            head.writeln("package ", lang.package);
            head.writeln();
            for (auto [pkg, path] : go_packages) {
                if (uses_pkg(text, pkg)) {
                    head.writeln("import \"", path, "\"");
                }
            }
            lang.test_text = head.to_string("\t") + text;
        }
        // 書けなかった宣言は丸ごと外す (書きかけを 1 つ混ぜると Go はパッケージ
        // ごとコンパイルできなくなり、書けた宣言まで使えなくなる)。外したことの
        // 扱いは --unhandled に従う: dummy は出力に理由を残す、ignore は残さない、
        // error は失敗にする。理由はどれでも stderr に出す。
        if (c.config().unhandled_mode == UnhandledMode::error && !skipped.empty()) {
            return unexpect_loc_error(n, "{} declaration(s) could not be generated; the first: {}", skipped.size(), skipped.front());
        }
        // パッケージ直下には .bgn に書かれた宣言 (型・定数・fn) しか出さない。生成器の
        // routine を置くと、生成したファイルを 2 つ同じパッケージに置いた時点で衝突する
        // (ebm2go と同じ性質)。
        // import は使った分だけ。
        auto text = body.to_string("\t");
        CodeWriter w;
        w.writeln("// Code generated by nast2go. DO NOT EDIT.");
        w.writeln("package ", c.lang_config().package);
        std::vector<std::string_view> imports;
        for (auto [pkg, path] : go_packages) {
            if (uses_pkg(text, pkg)) {
                imports.push_back(path);
            }
        }
        if (!imports.empty()) {
            w.writeln();
            w.writeln("import (");
            {
                auto s = w.indent_scope();
                for (auto path : imports) {
                    w.writeln("\"", path, "\"");
                }
            }
            w.writeln(")");
        }
        w.write(std::move(body));
        return w;
    });
    return {};
}
