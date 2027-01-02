/*license*/
// TypeScript のバックエンド。
//
//   ./nast2ts -i input.bgn                 標準出力へ
//   ./nast2ts -i input.bgn --use-bigint    33 ビット以上の整数を bigint で持つ
//
// 公開 API は docs/target_api.md の TypeScript の節 (format X ごと):
//
//   decodeX(buf: Uint8Array, offset = 0): { value: X; offset: number }
//   decodeXExact(buf: Uint8Array): X                     余りはエラー
//   encodeX(v: X): Uint8Array                            ちょうどの長さで確保する
//   encodeXInto(v: X, buf: Uint8Array, offset: number): number
//                                                        書いた後の offset を返す
//   encodedSizeX(v: X): number                           書かずに数える
//
// 値は `export interface X`、enum は frozen な object と同名の型 (node の型の除去は
// TS の enum を通さない。ebm2ts と同じ)。失敗は DecodeError / EncodeError を throw
// し、どの field かを field に持つ。
//
// 本体は backend/codec.hpp の Walker が歩き、read / write / count の 3 つに展開する
// (decodeX が read、encodeXInto が write、encodedSizeX が count)。補助は module の
// 中に閉じる (ES module がファイルごとに名前空間なので、生成物を並べても衝突しない)。
//
// 整数 (ebm2ts と同じ意味):
//   32 ビット以下      number。演算は int32 のまま行い、最後に型へ合わせる
//                      (u32 は >>> 0、i32 は | 0、uN は & mask、iN は << k >> k)
//                      u4 や u24 の + - * << / は、nast2go と同じく 8 / 16 / 32 ビットで計算する
//   33 から 64 ビット  --use-bigint なら bigint。無ければ number で持ち、
//                      2^53-1 を超える値は toNumber が throw する。ビット演算と
//                      桁あふれしうる演算は bigint で計算し、最後に number へ戻す
//
// --unictest-compat を付けると、unictest の ebm2ts のハーネスが呼ぶ
// X_decode({view, offset}) / X_encode({view, offset}, v) を足す。
#include "../../backend/range_check.hpp"
#include "../../backend/codec.hpp"
#include "../../backend/names.hpp"
#include "../../backend/entry.hpp"
#include "../../bind/typer.hpp"
#include "../../lowering/available.hpp"
#include "../../lowering/union_shape.hpp"
#include "../../lowering/predicate.hpp"
#include "../../lowering/endian_variable.hpp"
#include "../../lowering/enum_defined.hpp"
#include "../../lowering/implicit_int.hpp"
#include "../../backend/precedence.hpp"
#include "../../backend/function.hpp"

#include <fnet/util/base64.h>
#include "../../parse/unparse.h"

#include <format>
#include <functional>
#include <map>
#include <bit>
#include <set>
#include <tuple>

using namespace brgen::nast;
using namespace brgen::nast::backend;

#define MAYBE_VOID(x, v)                                                 \
    auto x##_nast_maybe = (v);                                           \
    if (!x##_nast_maybe) {                                               \
        return brgen::nast::unexpect(std::move(x##_nast_maybe.error())); \
    }

struct TsConfig {
    static constexpr auto lang_name = "ts";
    static constexpr auto file_extension = ".ts";
    static constexpr auto lsp_name = "typescript";

    bool use_bigint = false;
    bool unictest_compat = false;
    bool no_encode_range_check = false;
    bool no_peek_check = false;
    bool no_terminator_check = false;
    bool no_literal_check = false;
    bool native_float_cast = false;

    void bind(futils::cmdline::option::Context& ctx) {
        ctx.VarBool(&use_bigint, "use-bigint", "hold integers wider than 32 bits as bigint (otherwise number, which fails above 2^53-1)");
        ctx.VarBool(&no_encode_range_check, "no-encode-range-check", "do not check that an integer fits its field before encode writes it (faster; a value that does not fit loses its upper bits) when config.ts.no_encode_range_check does not say");
        ctx.VarBool(&no_peek_check, "no-peek-check", "do not check that the value of a field with (input.peek = true) is the one that encode writes next (faster; such an object encodes into bytes that decode to another one). config.<lang>.no_peek_check in the .bgn comes first");
        ctx.VarBool(&no_terminator_check, "no-terminator-check", "do not check that an array that ends at a string does not have that string in it before encode writes it (faster; such an object encodes into bytes that decode to another one). config.<lang>.no_terminator_check in the .bgn comes first");
        ctx.VarBool(&no_literal_check, "no-literal-check", "do not check that the value of a field that is a string of the .bgn is that string or not set when encode writes it (encode writes the string of the .bgn whatever the value is). config.<lang>.no_literal_check in the .bgn comes first");
        ctx.VarBool(&native_float_cast, "native-float-cast", "convert with f32(x) and f16(x) the way the language does (faster; a finite value that is too large gives an infinity and does not fail, and f16(x) is only rounded to f32) when config.ts.native_float_cast does not say");
        ctx.VarBool(&unictest_compat, "unictest-compat", "also export X_decode / X_encode taking {view, offset} (the unictest harness of ebm2ts)");
    }
};

namespace {

    // --- 名前 --------------------------------------------------------------

    // JavaScript の識別子に使えない字 (ASCII 以外) は u<16 進の code point> にする (ascii_identifier)。
    std::string sanitize(std::string_view name) {
        std::string out = ascii_identifier(name);
        if (out.empty()) {
            out = "X";
        }
        return out;
    }

    // 公開する property の名前。field の名前を決めるのはここだけ (今は .bgn の名前のまま。
    // camelCase にするかは未決 — docs/target_api.md の TypeScript の節)。
    std::string field_name(std::string_view raw) {
        return sanitize(raw);
    }

    // 型の名前 (format / enum / state)。.bgn の名前のまま。
    std::string type_name_of(std::string_view raw) {
        return sanitize(raw);
    }

    // 公開する関数の名前の接尾 (decode<X>)。型の名前の先頭を大文字にする。
    std::string fn_suffix(std::string_view type) {
        std::string out(type);
        if (!out.empty()) {
            out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
        }
        return out;
    }

    const LocalNames::Set& reserved_names() {
        static const LocalNames::Set reserved = {
            "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do",
            "else", "enum", "export", "extends", "false", "finally", "for", "function", "if", "import", "in",
            "instanceof", "new", "null", "return", "super", "switch", "this", "throw", "true", "try", "typeof",
            "var", "void", "while", "with", "yield", "let", "static", "implements", "interface", "package",
            "private", "protected", "public", "await", "async", "of", "arguments", "eval", "undefined", "NaN",
            "Infinity", "Number", "BigInt", "Math", "Error", "Uint8Array", "DataView", "Array",
            "r", "w", "c", "v", "buf", "offset", "need", "room", "toNumber"};
        return reserved;
    }

    // JS の組み込みの名前。
    const LocalNames::Set& builtin_names() {
        static const LocalNames::Set builtins = {
            "Object", "String", "Boolean", "Symbol", "JSON", "RangeError", "TypeError", "Map", "Set",
            "Promise", "Date", "RegExp", "globalThis", "console", "parseInt", "parseFloat", "isNaN",
            "isFinite"};
        return builtins;
    }

    // prelude と、使ったときだけ出す補助の名前。
    const LocalNames::Set& helper_names() {
        static const LocalNames::Set helpers = {
            "DecodeError", "EncodeError", "Reader", "Writer", "Counter", "nativeLittle", "reader", "writer",
            "need", "room", "sameBytes", "findBytes", "markAt", "hasMark", "appendByte", "toNumber", "safeInt",
            "present", "checkKind", "floatView", "f16FromBits", "f16ToBits", "floatToInt", "intToF32", "fitsFloat",
            "f32FromBits", "f32ToBits", "f64FromBits", "f64ToBits"};
        return helpers;
    }

    // 合成した局所変数が避ける名前。
    const LocalNames::Set& fixed_names() {
        static const LocalNames::Set names = [] {
            LocalNames::Set out = {"_"};
            out.insert(reserved_names().begin(), reserved_names().end());
            out.insert(builtin_names().begin(), builtin_names().end());
            out.insert(helper_names().begin(), helper_names().end());
            return out;
        }();
        return names;
    }

    // 利用者の書いた局所変数と定数の名前。予約語、生成物の補助、生成した関数の引数の名前を避ける。
    // 合成した変数の名前も含めて決めるのは LocalNames で、本体を綴る所はそちらに聞く。
    std::string local_name(std::string_view raw) {
        auto name = sanitize(raw);
        auto base = trim_underscores(name);
        return reserved_names().contains(base) || helper_names().contains(base) ? name + "_" : name;
    }

    std::string js_string(std::string_view s) {
        std::string out = "\"";
        for (auto ch : s) {
            auto u = static_cast<unsigned char>(ch);
            if (ch == '"' || ch == '\\') {
                out += '\\';
                out += ch;
            }
            else if (ch == '\n') {
                out += "\\n";
            }
            else if (u < 0x20 || u == 0x7f) {
                out += std::format("\\x{:02x}", u);
            }
            else {
                out += ch;
            }
        }
        return out + "\"";
    }

    // バイト列の綴り (new Uint8Array([...]))。
    std::string js_bytes(std::string_view s) {
        std::string out = "new Uint8Array([";
        for (std::size_t i = 0; i < s.size(); i++) {
            if (i) {
                out += ", ";
            }
            out += std::to_string(static_cast<unsigned char>(s[i]));
        }
        return out + "])";
    }

    constexpr std::uint64_t max_safe = (std::uint64_t(1) << 53) - 1;

    // --- 値の表し方 ----------------------------------------------------------

    // 式の綴りがどの JavaScript の値か。
    struct Repr {
        enum class K : std::uint8_t {
            num,    // number (整数の値。正確に表せる範囲)
            big,    // bigint
            lit,    // 型の無い整数の定数 (value に値)
            bool_,  // boolean
            bytes,  // Uint8Array
            other,  // 配列 / object / 浮動小数点 / 分からないもの
        };
        K k = K::other;
        std::size_t bits = 0;  // 整数の幅 (num / big)。0 は分からない
        bool sign = false;
        std::uint64_t value = 0;  // lit の値
        std::string enum_name;    // enum の値なら、その型の名前 (代入で as を付ける)

        bool is_int() const {
            return k == K::num || k == K::big || k == K::lit;
        }
    };

    struct Val {
        std::string text;
        Repr r;
        // text の一番外側の演算子 (括弧の判定用、backend/precedence.hpp)。どちらも
        // 無いものは、place が綴りを見て「原子でなければ包む」に倒す。
        std::optional<BinaryOp> top;
        bool unary = false;
            std::size_t fits = 0;  // r.bits より狭い幅に収まると分かっている値の、その幅 (0 は分からない)
            Val&& within(std::size_t bits) && {
                fits = bits;
                return std::move(*this);
            }
    };

    // 値の決まった整数。負の値はリテラル (Repr::K::lit、符号を持たない) にせず、符号付きの数にする。
    Val const_val(ConstInt v) {
        Repr r;
        if (!v.negative) {
            r.k = Repr::K::lit;
            r.value = v.magnitude;
            return Val{v.text(), r};
        }
        r.bits = v.magnitude <= (std::uint64_t(1) << 31) ? 32 : 64;
        r.sign = true;
        bool big = v.magnitude > max_safe;
        r.k = big ? Repr::K::big : Repr::K::num;
        return Val{v.text() + (big ? "n" : ""), r, std::nullopt, true};
    }

    // JS の演算子の強さ (MDN の Operator precedence)。大きいほど強く結ぶ。.bgn と違い
    // & ^ | が比較より弱く、等値と大小が別の層。
    struct JsPrec {
        static int binary(BinaryOp op) {
            switch (op) {
                case BinaryOp::mul:
                case BinaryOp::div:
                case BinaryOp::mod:
                    return 13;
                case BinaryOp::add:
                case BinaryOp::sub:
                    return 12;
                case BinaryOp::left_arithmetic_shift:
                case BinaryOp::right_arithmetic_shift:
                case BinaryOp::left_logical_shift:
                case BinaryOp::right_logical_shift:
                    return 11;
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq:
                    return 10;
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                    return 9;
                case BinaryOp::bit_and:
                    return 8;
                case BinaryOp::bit_xor:
                    return 7;
                case BinaryOp::bit_or:
                    return 6;
                case BinaryOp::logical_and:
                    return 5;
                case BinaryOp::logical_or:
                    return 4;
                default:
                    return 0;
            }
        }
        static precedence::Assoc assoc(BinaryOp) {
            return precedence::Assoc::left;
        }
        static bool associative(BinaryOp op) {
            return op == BinaryOp::logical_and || op == BinaryOp::logical_or;
        }
        static bool is_bitwise(BinaryOp op) {
            return op == BinaryOp::bit_and || op == BinaryOp::bit_xor || op == BinaryOp::bit_or;
        }
        static bool is_compare(BinaryOp op) {
            return binary(op) == 9 || binary(op) == 10;
        }
        // & ^ | と比較を混ぜる所は、強さで足りても包む (.bgn と読み方が逆になる組)。
        // `**` と `??` は綴らない。
        static bool mix_needs_paren(BinaryOp parent, BinaryOp child) {
            return (is_bitwise(parent) && is_compare(child)) || (is_compare(parent) && is_bitwise(child)) ||
                   (is_bitwise(parent) && is_bitwise(child) && parent != child);
        }
        static constexpr int unary = 15;
        static constexpr int postfix = 17;
    };
    static_assert(precedence::Table<JsPrec>);

    enum class Mode : std::uint8_t {
        read,   // function readX(r: Reader): X
        write,  // function writeX(w: Writer, v: X): void
        count,  // function countX(c: Counter, v: X): void
    };

    // .bgn の fn の TS での名前。名前を決めるのはここだけ (今は .bgn の綴りのまま)。
    // fn はモジュール直下の function なので、局所変数の予約 (local_name) に加えて、
    // JS の組み込み、生成物の補助 (prelude)、生成する関数 (readX / decodeX / newX など)、
    // enum の値 (`export const E = {...}`) と同じ名前を避ける。
    std::string fn_name(Arena& a, Node<Function> fn) {
        auto name = local_name(name_of(a, fn));
        if (name.ends_with("_")) {
            return name;  // local_name が避けた
        }
        bool clash = builtin_names().contains(name);
        for (std::string_view prefix : {"read", "write", "count", "decode", "encode", "encodedSize", "new"}) {
            if (name.size() > prefix.size() && name.starts_with(prefix) && std::isupper(static_cast<unsigned char>(name[prefix.size()]))) {
                clash = true;
            }
        }
        if (!clash) {
            each_node<Enum>(a, [&](Node<Enum> en) {
                if (type_name_of(name_of(a, en)) == name) {
                    clash = true;
                }
            });
        }
        return clash ? name + "_" : name;
    }

    // メソッドの TS での名前 `X_name` (X は format の型名)。モジュール直下の function なので、
    // トップレベルの fn と型の名前とぶつかれば `_` を足す (`fn Leb_u64()` があれば `Leb_u64_`)。
    // メソッドどうし (format `X_a` の `b` と format `X` の `a_b`) は、ノードの順で先のものが
    // 名前を取り、後のものが `_` を足す (黙って二重に定義しない)。
    std::string method_name(Arena& a, SideTables& tables, Node<Function> fn, Node<Format> owner) {
        std::set<std::string> taken;
        each_node<Function>(a, [&](Node<Function> f) {
            if (callable_fn(a, f)) {
                taken.insert(fn_name(a, f));
            }
        });
        each_node<Format>(a, [&](Node<Format> f) {
            taken.insert(type_name_of(name_of(a, f)));
        });
        each_node<Enum>(a, [&](Node<Enum> en) {
            taken.insert(type_name_of(name_of(a, en)));
        });
        each_node<State>(a, [&](Node<State> st) {
            taken.insert(type_name_of(name_of(a, st)));
        });
        std::string mine;
        each_node<Function>(a, [&](Node<Function> f) {
            auto o = mine.empty() ? method_owner(a, tables, f) : Node<Format>{};
            if (!o) {
                return;
            }
            auto name = type_name_of(name_of(a, o)) + "_" + sanitize(name_of(a, f));
            while (taken.contains(name)) {
                name += "_";
            }
            taken.insert(name);
            if (f == fn) {
                mine = name;
            }
        });
        return mine;
    }

    // --- 式と文 ------------------------------------------------------------

    // 分岐の中の field を、値のどこから読むか。
    struct Place {
        bool in_arm = false;    // `$kind` で見分ける腕の型だけが持つ
        bool optional = false;  // 在るか無いか (`x?: T`)
        bool fails = false;     // 必ず失敗する腕の field。値の型には無い
        bool outside = false;   // 分岐の外から同じ名前で読む所
        bool mixed = false;     // outside: 腕によって number か bigint
        Repr repr;
        std::string type;
        Node<Type> type_node;
    };

    // 腕に入った所で確かめる物。
    struct ArmEntry {
        std::string key;                      // `$kind`。空なら無い
        std::string label = "null";           // 綴り (null か文字列)
        bool nested = false;                  // key が別の腕の中にある
        std::vector<Node<Field>> required;    // 在るはずの optional の field
        std::vector<Node<Field>> absent;      // 在ってはいけない optional の field
        std::vector<Node<Field>> fields;      // 腕の直下の field (代入で腕を作る時に置く)
        std::vector<std::string> keys;        // 腕の中の分岐の `$kind`
        bool fails = false;
    };

    // 定数の値を辿ると自分へ戻るか。戻るものは初期化できない (Go と同じく外す)。
    bool reaches_itself(Arena& a, SideTables& tables, Node<VariableDefinition> def) {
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
        return cyclic;
    }

    struct UnionTables {
        std::map<std::uint32_t, Place> places;     // field から
        std::map<std::uint32_t, ArmEntry> arms;    // 腕の body から
        std::map<std::uint32_t, ArmEntry> no_arm;  // 分岐から。どの腕にも入らない時
        std::map<std::uint32_t, std::string> dead_consts;  // 出せない定数の定義から、その理由
    };

    struct TsPrinter {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        // 綴る関数の局所変数の名前 (関数ごとに begin で始める)。
        LocalNames names{a, local_name, fixed_names()};
        bool use_bigint = false;
        // 局所変数。名前から表し方へ。
        std::map<std::string, Repr> locals;
        // 文の前に出した式 (input.get()) の代わりに読む名前。
        std::map<std::uint32_t, Val> replaced;
        // 大きさを数える間だけ: `x :T(input = data)` の data と、その長さの field の id から、
        // encode が入れる長さの綴り (number)。値は変えない。
        std::map<std::uint32_t, std::string> made_data, made_length;
        // WithReceiver が積むレシーバの綴り。空なら v。
        std::vector<std::string> receivers;
        Mode mode = Mode::read;
        // 今どこを読み書きしているか (Walker::where() を写す)。
        std::function<std::string()> where;
        // toNumber を使ったか (使ったときだけ補助を出す)。
        bool* used_to_number = nullptr;
        // safeInt を使ったか。
        bool* used_safe_int = nullptr;
        // present / checkKind を使ったか。
        bool* used_present = nullptr;
        // f16FromBits / f16ToBits、floatToInt を使ったか。
        bool* used_f16 = nullptr;
        bool* used_float_to_int = nullptr;
        bool* used_int_to_f32 = nullptr;
        bool* used_narrow = nullptr;
        std::set<std::string>* used_float_bits = nullptr;  // f32FromBits など
        bool native_float_cast = false;  // backend/range_check.hpp
        bool* used_check_kind = nullptr;
        // 分岐の中の field の置き場所。
        const UnionTables* unions = nullptr;
        // 代入の左辺を綴っている間だけ立つ。
        bool assigning = false;
        // 呼んだ fn (TS の名前。メソッドは `X_name`)。宣言を出すか・落とすかを決めるのに使う。
        std::set<std::string> called;
        // 今綴っている format (その format の本体か、メソッドの本体)。裸のメソッド
        // 呼び出し (`value()`) のレシーバが v になるのはこの format のメソッドだけ。
        Node<Format> self_format;
        // 暗黙の変換に置き換えて綴っている元の式 (レシーバとして綴るときは置き換えない)。
        std::set<std::uint32_t> implicit_open;
        // fn の本体を綴っている間だけ立つ。式だけの文 / assert は、偽なら戻り値の型の
        // 型が bool なら false を返す (ADR 0033、nast2go と同じ)。bool でない fn は投げる (ADR 0057)。
        bool in_function = false;
        // encode / decode の中の、計算だけのループ。文の綴りと検査は fn の中と同じで、失敗の返し方は codec のまま。
        bool in_local_loop = false;
        // そのループが format の本体に直にある。codec は失敗を返せるので、添字も分岐の中の field も確かめる。
        bool loop_in_format = false;
        Node<Type> fn_return;
        bool fn_bool = false;
        // 失敗しうる fn (codec::why_fails) が受け取る、呼び出し側の場所とエラーの型。空なら受け取らない。
        std::string fn_where;
        std::string fn_kind;
        std::optional<std::set<std::uint32_t>> fn_safe = std::nullopt;  // fn の中の守られた読み (codec::safe_reads)

        // 失敗した時に見せる場所の綴り。
        std::string place_text() const {
            return !fn_where.empty() ? fn_where : js_string(where ? where() : "");
        }
        std::string error_kind() const {
            return !fn_kind.empty() ? fn_kind : in_function ? "RangeError" : error_class();
        }

        std::string error_class() const {
            return mode == Mode::read ? "DecodeError" : "EncodeError";
        }

        // エラーを投げる文。
        std::string fail(std::string_view msg) const {
            if (!fn_kind.empty()) {
                return std::format("throw new ({} as typeof DecodeError)({}, {});", fn_kind, fn_where, js_string(msg));
            }
            return std::format("throw new {}({}, {});", error_class(), place_text(), js_string(msg));
        }

        // 今の位置 (input.offset) の綴り。1 つの式に収まる (括弧か member)。本体を展開している間だけある。
        std::function<std::string()> stream_position = {};

        Repr int_repr(std::size_t bits, bool sign) const {
            Repr r;
            r.k = bits > 32 && use_bigint ? Repr::K::big : Repr::K::num;
            r.bits = bits;
            r.sign = sign;
            return r;
        }

        // 計算する幅。u4 や u24 の途中の値は型の幅で切らず、nast2go が使う Go の整数と同じ
        // 8 / 16 / 32 / 64 ビットで計算する (`u8(x * 4)` の x が u4 でも、5 * 4 は 20)。
        static std::size_t compute_bits(std::size_t bits) {
            return bits == 0 ? 0 : bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64;
        }

        // 変数・引数・戻り値の表し方。計算した値がそのまま入るので、型の幅を超える値もある。
        static Repr computed(Repr r) {
            if (r.is_int()) {
                r.bits = compute_bits(r.bits);
            }
            return r;
        }

        // 型の値を持つときの表し方。
        Repr repr_of_type(Node<Type> t) {
            Repr r;
            if (!t) {
                return r;
            }
            t = strip_wrappers(a, t);
            if (auto i = t.as_any<IntType>()) {
                return int_repr(i.ref(a)->bit_size, i.ref(a)->is_signed);
            }
            if (auto e = t.as_any<EnumType>()) {
                auto en = e.ref(a)->base;
                auto base = en ? en.ref(a)->base_type : Node<Type>{};
                if (base) {
                    r = repr_of_type(base);
                }
                else {
                    r.k = Repr::K::num;
                    r.bits = 32;
                }
                r.enum_name = type_name_of(name_of(a, en));
                return r;
            }
            if (t.as_any<IntLiteralType>()) {
                r.k = Repr::K::lit;
                return r;
            }
            if (t.as_any<BoolType>()) {
                r.k = Repr::K::bool_;
                return r;
            }
            if (auto arr = t.as_any<ArrayType>()) {
                auto it = strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>();
                if (it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed) {
                    r.k = Repr::K::bytes;
                }
                return r;
            }
            if (lowering::literal_bytes(lc, t)) {
                r.k = Repr::K::bytes;
            }
            return r;
        }

        // field f の値の表し方。place があればそちらが正しい (平らにした field は、腕の型より
        // 広いことがある)。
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
        Repr repr_of_field(Node<Field> f) {
            auto* p = place_of(f);
            return p ? p->repr : repr_of_type(f.ref(a)->type);
        }

        // recv の field を読む綴り。腕の中だけにある field は、その field を持つ型として読む。
        std::string field_text(std::string_view recv, std::string_view raw, const Place* p) {
            auto name = field_name(raw);
            if (!p || (!p->in_arm && !p->optional && !p->fails)) {
                return std::format("{}.{}", recv, name);
            }
            if (p->fails) {
                return std::format("({} as unknown as {{ {}: {} }}).{}", recv, name, p->type, name);
            }
            if (!p->outside || assigning) {
                return p->in_arm ? std::format("({} as {{ {}: {} }}).{}", recv, name, p->type, name)
                                 : std::format("{}.{}!", recv, name);
            }
            if (used_present) {
                *used_present = true;
            }
            auto text = p->in_arm ? std::format("({} as {{ {}?: {} }}).{}", recv, name, p->type, name)
                                  : std::format("{}.{}", recv, name);
            text = std::format("present({}, {}, {}, {})", text, place_text(), js_string(name), error_kind());
            return p->mixed ? std::format("BigInt({})", text) : text;
        }

        expected<std::string> type_name(Node<Type> t);
        expected<std::string> default_value(Node<Type> t);
        Repr repr_of(Node<Expr> e);
        // 式の型。field を指す名前は field の型 (lowering が組んだ参照は型を持たないことがある)。
        Node<Type> type_of(Node<Expr> e) {
            if (auto conv = implicit_int(e)) {
                return conv.ref(a)->type;
            }
            auto s = strip_paren(a, e);
            if (auto r = s.as_any<Reference>()) {
                auto* res = tables.table<Resolution>().get(r.ref(a)->name);
                if (auto f = res ? res->target.as_any<Field>() : Node<Field>{}) {
                    auto* p = place_of(f);
                    return p ? p->type_node : f.ref(a)->type;
                }
            }
            if (auto m = s.as_any<MemberAccess>()) {
                if (auto* p = member_place(m)) {
                    return p->type_node;
                }
            }
            return e ? e.ref(a)->type : Node<Type>{};
        }
        expected<Val> expr(Node<Expr> e);

        expected<std::string> range_head(const std::string& name, Node<Range> range);

        // lowering/implicit_int が e を整数として読む呼び出しに置き換えていれば、その式。
        Node<Expr> implicit_int(Node<Expr> e) {
            if (!e || implicit_open.contains(e.id())) {
                return nullref;
            }
            auto* got = tables.table<LoweredImplicitInt>().get(e);
            return got ? got->expr : nullref;
        }

        // e が format の値で、lowering/implicit_int が整数として読む所に拾っていなければ、その
        // format。整数の要る所 (変換、fn の引数、戻り値、代入、添字) では断る (nast2go と同じ。
        // 暗黙の変換は配列と subrange の長さだけ。docs/size_and_lowering.md)。
        Node<Format> format_value(Node<Expr> e) {
            if (!e || !e.ref(a)->type || implicit_int(e)) {
                return nullref;
            }
            return format_of(a, e.ref(a)->type);
        }

        // 変換 (`u64(x)`) の元が format の値なら、その format。分岐の中の field も含む。
        Node<Format> converted_format(Node<Expr> e) {
            if (!e || !e.ref(a)->type || implicit_int(e)) {
                return nullref;
            }
            return lowering::format_of_type(lc, e.ref(a)->type);
        }

        // 数 (長さ・回数) として使う式。整数でなければ断る。what (`array length`) を
        // 渡した所に来た format の値は、cast method を選べなかった理由を付けて断る
        // (選べれば implicit_int が呼び出しに置き換えている)。
        expected<Val> int_expr(Node<Expr> e, std::string_view what = {}) {
            if (auto f = format_value(e); f && !what.empty()) {
                std::string why;
                lowering::lower_implicit_int(lc, e, nullref, &why);
                return unexpect_loc_error(e, "{} is not an integer ({}){}", what, type_name_of(name_of(a, f)), why.empty() ? "" : ": " + why);
            }
            MAYBE(v, expr(e));
            if (!v.r.is_int() && v.r.k != Repr::K::bool_) {
                auto t = e && e.ref(a)->type ? strip_wrappers(a, e.ref(a)->type) : Node<Type>{};
                return unexpect_loc_error(e, "{} used as a number (implicit conversion is not supported in TypeScript)", t ? kind_text(t.type()) : "untyped value");
            }
            return v;
        }
        expected<void> stmt(CodeWriter& w, Node<Statement> s);
        expected<Node<Expr>> assigned_value(Node<Assign> as);
        expected<void> body(CodeWriter& w, Node<Body> b);
        expected<void> if_chain(CodeWriter& w, Node<ConditionalExpr> c);
        expected<Val> call(Node<Call> c);
        // Walker を通らない fn の文の、式の前の検査 (codec::ReadChecks)。
        expected<void> checks(CodeWriter& w, NodeAny n);
        expected<void> check_conditions(CodeWriter& w, Node<ConditionalExpr> c);
        expected<void> fn_stmt(CodeWriter& w, Node<Statement> s);
        expected<void> discard(CodeWriter& w, Node<Expr> e);
        expected<void> check_or_return(CodeWriter& w, Node<Expr> cond);

        // number の演算結果が正確な整数 (符号なしなら 0 以上) であることを確かめる。
        std::string safe_int(std::string_view text, bool sign) {
            if (used_safe_int) {
                *used_safe_int = true;
            }
            return std::format("safeInt({}, {}, {})", text, sign ? "true" : "false", place_text());
        }

        std::string to_number_call(std::string_view big) {
            if (used_to_number) {
                *used_to_number = true;
            }
            return std::format("toNumber({}, {})", big, place_text());
        }

        // bigint の綴りにする。
        std::string to_big(const Val& v) {
            switch (v.r.k) {
                case Repr::K::big:
                    return v.text;
                case Repr::K::lit:
                    return std::format("{}n", v.r.value);
                case Repr::K::bool_:
                    return std::format("({} ? 1n : 0n)", v.text);
                default:
                    return std::format("BigInt({})", v.text);
            }
        }

        // number の綴りにする。bigint は正確に表せなければ throw する。
        std::string to_num(const Val& v) {
            switch (v.r.k) {
                case Repr::K::big:
                    if (v.r.bits && v.r.bits <= 32) {
                        return std::format("Number({})", v.text);
                    }
                    return to_number_call(v.text);
                case Repr::K::lit:
                    if (v.r.value > max_safe) {
                        return to_number_call(std::format("{}n", v.r.value));
                    }
                    return std::to_string(v.r.value);
                case Repr::K::bool_:
                    return std::format("({} ? 1 : 0)", v.text);
                default:
                    return v.text;
            }
        }

        // 表し方 want の値として綴る (代入や引数)。
        std::string convert(const Val& v, const Repr& want) {
            std::string text;
            if (want.k == Repr::K::big) {
                text = to_big(v);
            }
            else if (want.k == Repr::K::num) {
                text = to_num(v);
            }
            else if (want.k == Repr::K::bool_ && v.r.is_int()) {
                text = v.r.k == Repr::K::big ? std::format("({} !== 0n)", v.text) : std::format("({} !== 0)", to_num(v));
            }
            else {
                text = v.text;
            }
            if (!want.enum_name.empty() && v.r.enum_name != want.enum_name) {
                return std::format("({} as {})", text, want.enum_name);
            }
            return text;
        }

        // 32 ビット以下の number の演算結果を型に合わせる。
        static std::string norm(std::string_view text, std::size_t bits, bool sign) {
            if (bits == 0 || bits > 32) {
                return std::string(text);
            }
            if (bits == 32) {
                return sign ? std::format("(({}) | 0)", text) : std::format("(({}) >>> 0)", text);
            }
            if (sign) {
                auto k = 32 - bits;
                return std::format("((({}) << {}) >> {})", text, k, k);
            }
            return std::format("(({}) & {})", text, (std::uint64_t(1) << bits) - 1);
        }

        // v を need の場所に綴る。text は v を変換した綴り (to_num / to_big)。変換で
        // 綴りが変わったものと、一番外側の演算子が分からないものは operand に任せる。
        static std::string place(const Val& v, std::string_view text, precedence::Need need) {
            if (text == v.text && v.top) {
                return precedence::wrap<JsPrec>(need, *v.top) ? "(" + std::string(text) + ")" : std::string(text);
            }
            if (text == v.text && v.unary) {
                return need.prec > JsPrec::unary ? "(" + std::string(text) + ")" : std::string(text);
            }
            return operand(text);
        }
        static std::string place(const Val& v, precedence::Need need) {
            return place(v, v.text, need);
        }
        static precedence::Need left_of(BinaryOp op) {
            return precedence::operand_need<JsPrec>(op, precedence::Side::left);
        }
        static precedence::Need right_of(BinaryOp op) {
            return precedence::operand_need<JsPrec>(op, precedence::Side::right);
        }
        // 単項の被演算子。単項が続く形 (`- -x` が `--x` になる) を避けるため単項も包む。
        static precedence::Need after_unary() {
            return precedence::Need{.prec = JsPrec::unary + 1};
        }

        // 一番外側の演算子が分からない綴りを被演算子にするとき: 名前・数・メンバ参照・
        // 添字・呼び出し・括弧で閉じたもの以外は包む。
        static std::string operand(std::string_view text) {
            bool simple = !text.empty();
            int depth = 0;
            for (auto ch : text) {
                if (ch == '(' || ch == '[') {
                    depth++;
                }
                else if (ch == ')' || ch == ']') {
                    depth--;
                }
                else if (depth == 0 && !(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '.' || ch == '$')) {
                    simple = false;
                }
            }
            if (simple && (text.front() == '-' || text.front() == '!' || text.front() == '~')) {
                simple = false;
            }
            return simple ? std::string(text) : "(" + std::string(text) + ")";
        }

        static std::string wrap_big(std::string_view text, std::size_t bits, bool sign) {
            return std::format("BigInt.as{}ntN({}, {})", sign ? "I" : "Ui", bits ? bits : 64, text);
        }
    };

    expected<std::string> TsPrinter::type_name(Node<Type> t) {
        if (!t) {
            return unexpect_loc_error(t, "missing type");
        }
        t = strip_wrappers(a, t);
        if (auto i = t.as_any<IntType>()) {
            auto bits = i.ref(a)->bit_size;
            if (bits == 0 || bits > 64) {
                return unexpect_loc_error(t, "{}-bit integer has no TypeScript type", bits);
            }
            return std::string(bits > 32 && use_bigint ? "bigint" : "number");
        }
        if (t.as_any<FloatType>()) {
            return std::string("number");
        }
        if (t.as_any<BoolType>()) {
            return std::string("boolean");
        }
        if (auto arr = t.as_any<ArrayType>()) {
            auto r = arr.ref(a);
            auto it = strip_wrappers(a, r->element_type).as_any<IntType>();
            if (it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed) {
                return std::string("Uint8Array");
            }
            MAYBE(elem, type_name(r->element_type));
            return elem + "[]";
        }
        if (auto s = t.as_any<StructType>()) {
            if (auto f = s.ref(a)->base.as_any<Format>()) {
                if (name_of(a, f).empty()) {
                    return unexpect_loc_error(f, "format without a name in the type of a field");
                }
                return type_name_of(name_of(a, f));
            }
            if (auto st = s.ref(a)->base.as_any<State>()) {
                return type_name_of(name_of(a, st));
            }
        }
        if (auto e = t.as_any<EnumType>()) {
            return type_name_of(name_of(a, e.ref(a)->base));
        }
        if (lowering::literal_bytes(lc, t)) {
            return std::string("Uint8Array");  // 文字列の期待値
        }
        return unexpect_loc_error(t, "no TypeScript type for {} yet", kind_text(t.type()));
    }

    // 型の既定値 (配列を作るときの要素)。固定長の配列は要素まで作る (要素ごとの代入が
    // その中へ書くため)。format の値は作れない (読む口が作る)。
    expected<std::string> TsPrinter::default_value(Node<Type> t) {
        t = strip_wrappers(a, t);
        auto r = repr_of_type(t);
        if (!r.enum_name.empty()) {
            return std::format("{} as {}", r.k == Repr::K::big ? "0n as bigint" : "0 as number", r.enum_name);  // 0 が member に無い enum でも通るように
        }
        if (r.k == Repr::K::big) {
            return std::string("0n");
        }
        if (r.k == Repr::K::num || t.as_any<FloatType>()) {
            return std::string("0");
        }
        if (r.k == Repr::K::bool_) {
            return std::string("false");
        }
        if (auto arr = t.as_any<ArrayType>()) {
            auto len = arr.ref(a)->length;
            auto n = len && !len.as_any<Range>() ? const_uint(a, tables, len) : std::nullopt;
            if (r.k == Repr::K::bytes) {
                return std::format("new Uint8Array({})", n ? *n : 0);
            }
            if (!n) {
                return std::string("[]");
            }
            MAYBE(elem, default_value(arr.ref(a)->element_type));
            return std::format("Array.from({{ length: {} }}, () => {})", *n, elem);
        }
        return unexpect_loc_error(t, "no default value for {} in TypeScript", kind_text(t.type()));
    }

    // 式の値の表し方 (綴らずに)。型の付いていない合成した名前は locals から。
    // `for i in a..b:` / `a..=b` の先頭の行。i の型は両端の型。
    expected<std::string> TsPrinter::range_head(const std::string& name, Node<Range> range) {
        auto r = range.ref(a);
        if (!r->start || !r->end) {
            return unexpect_loc_error(range, "for-in over a range without {}", r->start ? "an end" : "a start");
        }
        MAYBE(from, expr(r->start));
        MAYBE(to, expr(r->end));
        if (!from.r.is_int() || !to.r.is_int()) {
            return unexpect_loc_error(range, "for-in over a range of a type other than integers");
        }
        auto rep = from.r.k == Repr::K::lit ? to.r : from.r;
        if (rep.k == Repr::K::lit) {
            auto low = const_int(a, tables, r->start);
            rep = int_repr(64, low && low->negative);
        }
        else if (from.r.k != Repr::K::lit && to.r.k != Repr::K::lit) {
            if (from.r.sign != to.r.sign) {
                return unexpect_loc_error(range, "for-in over a range whose ends differ in their sign");
            }
            rep.bits = std::max(from.r.bits, to.r.bits);
        }
        if (auto low = const_int(a, tables, r->start); low && low->negative && !rep.sign) {
            return unexpect_loc_error(range, "for-in over a range from a negative value to an unsigned one");
        }
        if (from.r.k == Repr::K::big || to.r.k == Repr::K::big) {
            rep.k = Repr::K::big;
        }
        rep.enum_name.clear();
        locals[name] = rep;
        return std::format("for (let {} = {}; {} {} {}; {}++) {{", name, convert(from, rep), name,
                           r->op == BinaryOp::range_inclusive ? "<=" : "<", convert(to, rep), name);
    }

    Repr TsPrinter::repr_of(Node<Expr> e) {
        if (!e) {
            return {};
        }
        if (auto conv = implicit_int(e)) {
            implicit_open.insert(e.id());
            auto r = repr_of(conv);
            implicit_open.erase(e.id());
            return r;
        }
        if (auto it = replaced.find(strip_paren(a, e).id()); it != replaced.end()) {
            return it->second.r;
        }
        auto s = strip_paren(a, e);
        if (auto r = s.as_any<Reference>()) {
            auto* res = tables.table<Resolution>().get(r.ref(a)->name);
            if (!res) {
                if (auto it = locals.find(names.of(ident_text(a, r.ref(a)->name))); it != locals.end()) {
                    return it->second;
                }
            }
            else if (auto f = res->target.as_any<Field>()) {
                return repr_of_field(f);
            }
            else if (res->target.as_any<VariableDefinition>()) {
                if (auto it = locals.find(names.of(ident_text(a, r.ref(a)->name))); it != locals.end()) {
                    return it->second;
                }
                // 局所変数でない = トップレベルの定数。畳めた値なら値として扱う (定数は
                // 2^53 以上なら bigint で出すので、型だけを見ると number と bigint を比べてしまう)。
                if (auto v = const_uint(a, tables, s)) {
                    Repr lit;
                    lit.k = Repr::K::lit;
                    lit.value = *v;
                    return lit;
                }
            }
        }
        if (auto w = s.as_any<WithReceiver>()) {
            return repr_of(w.ref(a)->expr);
        }
        if (auto m = s.as_any<MemberAccess>()) {
            if (auto constant = imported_constant(a, tables, m)) {
                return repr_of(constant);
            }
            if (auto* p = member_place(m)) {
                return p->repr;
            }
        }
        if (auto ix = s.as_any<Index>()) {
            // 配列の要素は配列の型から (lowering が組んだ添字の式は下地の整数の型を持つことがある)
            auto bt = ix.ref(a)->base ? strip_wrappers(a, type_of(ix.ref(a)->base)) : Node<Type>{};
            if (auto arr = bt.as_any<ArrayType>()) {
                return repr_of_type(arr.ref(a)->element_type);
            }
        }
        auto r = repr_of_type(e.ref(a)->type);
        if (r.k == Repr::K::lit) {
            // 型の無い整数: 値は畳めたものだけ。畳めなければ 64 ビットの符号なしとして持つ
            // (値の分からない lit を綴ると 0 になる)。
            if (auto v = const_uint(a, tables, s)) {
                r.value = *v;
            }
            else {
                r = int_repr(64, false);
            }
        }
        return r;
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

    bool is_shift(BinaryOp op) {
        return op == BinaryOp::left_logical_shift || op == BinaryOp::right_logical_shift ||
               op == BinaryOp::left_arithmetic_shift || op == BinaryOp::right_arithmetic_shift;
    }

    expected<Val> TsPrinter::expr(Node<Expr> e) {
        if (!e) {
            return unexpect_loc_error(e, "missing expression");
        }
        if (auto it = replaced.find(strip_paren(a, e).id()); it != replaced.end()) {
            return it->second;
        }
        if (receivers.empty() && !made_data.empty()) {
            if (auto f = lowering::own_field(lc, e)) {
                if (auto it = made_length.find(f.id()); it != made_length.end()) {
                    auto r = repr_of_field(f);
                    return Val{r.k == Repr::K::big ? "BigInt(" + it->second + ")" : it->second, r};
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
        if (auto p = e.as_any<Paren>()) {
            MAYBE(inner, expr(p.ref(a)->expr));
            if (inner.r.k == Repr::K::lit) {
                return inner;
            }
            if (inner.top || inner.unary) {
                return inner;  // 括弧は置く場所が決める (place)
            }
            return Val{operand(inner.text), inner.r}.within(inner.fits);
        }
        if (e.as_any<IntLiteral>() || e.as_any<CharLiteral>()) {
            std::uint64_t v = 0;
            if (auto c = const_uint(a, tables, e)) {
                v = *c;
            }
            else if (auto ch = e.as_any<CharLiteral>()) {
                v = ch.ref(a)->code;
            }
            else {
                return unexpect_loc_error(e, "integer literal that does not fit in 64 bits");
            }
            Repr r;
            r.k = Repr::K::lit;
            r.value = v;
            return Val{std::to_string(v), r};
        }
        if (auto lit = e.as_any<StrLiteral>()) {
            // 文字列はバイト列 (Uint8Array) として扱う (`end_magic == "\x60\n"`)。
            std::string decoded;
            if (!futils::base64::decode(lit.ref(a)->binary_value, decoded)) {
                return unexpect_loc_error(e, "string literal that cannot be decoded");
            }
            Repr r;
            r.k = Repr::K::bytes;
            return Val{js_bytes(decoded), r};
        }
        if (auto lit = e.as_any<BoolLiteral>()) {
            Repr r;
            r.k = Repr::K::bool_;
            return Val{lit.ref(a)->value ? "true" : "false", r};
        }
        if (auto* v = decided_arm(tables, e); v && v->kind == EvalKind::boolean) {
            Repr r;
            r.k = Repr::K::bool_;
            return Val{v->boolean ? "true" : "false", r};
        }
        if (e.as_any<Self>()) {
            return Val{receivers.empty() ? std::string("v") : receivers.back(), {}};
        }
        if (auto w = e.as_any<WithReceiver>()) {
            MAYBE(recv, expr(w.ref(a)->receiver));
            receivers.push_back(recv.text);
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
                return Val{names.of(name), repr_of(e)};  // lowering が合成した名前
            }
            auto target = res->target;
            if (auto f = target.as_any<Field>()) {
                auto recv = receivers.empty() ? std::string("v") : receivers.back();
                return Val{field_text(recv, name, place_of(f)), repr_of_field(f)};
            }
            if (unions && unions->dead_consts.contains(target.id())) {
                return unexpect_loc_error(e, "uses constant {}, which was skipped", name);
            }
            if (target.as_any<VariableDefinition>()) {
                return Val{names.of(name_of(a, target)), computed(repr_of(e))};  // 使う所と違う綴りになりうる (separate_module_names)
            }
            if (target.as_any<Parameter>() || target.as_any<StateVariable>()) {
                return Val{names.of(name), computed(repr_of(e))};
            }
            return unexpect_loc_error(e, "name referring to {}", kind_text(target.type()));
        }
        if (auto il = e.as_any<IsLittleEndian>()) {
            // 実行時に決まる順は endian<id> (little なら true の boolean)、無ければ実行する環境の順。
            Repr br;
            br.k = Repr::K::bool_;
            if (auto order = il.ref(a)->order) {
                auto* var = tables.table<LoweredEndianVariable>().get(order);
                if (!var) {
                    return unexpect_loc_error(e, "byte order decided at run time, but its variable is not placed");
                }
                return Val{names.of(ident_text(a, var->name)), br};
            }
            return Val{"nativeLittle", br};
        }
        if (auto m = e.as_any<MemberAccess>()) {
            if (auto text = unparse_node(a, e); text.starts_with("config.endian.")) {
                // input.endian の値。endian<id> と同じく little なら true
                Repr br;
                br.k = Repr::K::bool_;
                if (text == "config.endian.little") {
                    return Val{"true", br};
                }
                if (text == "config.endian.big") {
                    return Val{"false", br};
                }
                if (text == "config.endian.native") {
                    return Val{"nativeLittle", br};
                }
            }
            auto mr = m.ref(a);
            auto base = strip_paren(a, mr->base);
            auto member = ident_text(a, mr->member);
            if (auto en = enum_named_by(a, tables, base)) {
                return Val{type_name_of(name_of(a, en)) + "." + sanitize(member), repr_of_type(e.ref(a)->type)};
            }
            if (auto sp = base.as_any<SpecialLiteral>()) {
                if (sp.ref(a)->kind == SpecialLiteralKind::input_ && member == "offset" && stream_position) {
                    auto r = int_repr(64, false);
                    return Val{r.k == Repr::K::big ? "BigInt(" + stream_position() + ")" : stream_position(), r};
                }
                return unexpect_loc_error(e, "member {} of input / output", member);
            }
            if (auto constant = imported_constant(a, tables, m)) {
                return expr(constant);
            }
            if (auto lowered = lowering::lower_enum_is_defined(lc, m)) {
                return expr(lowered);
            }
            if (auto f = member == "length" && receivers.empty() && !made_data.empty() ? lowering::own_field(lc, mr->base) : Node<Field>{}) {
                if (auto it = made_data.find(f.id()); it != made_data.end()) {
                    auto r = int_repr(64, false);
                    return Val{r.k == Repr::K::big ? "BigInt(" + it->second + ")" : it->second, r};
                }
            }
            MAYBE(b, expr(mr->base));
            auto bt = strip_wrappers(a, mr->base.ref(a)->type);
            if (member == "length" && (bt.as_any<ArrayType>() || b.r.k == Repr::K::bytes)) {
                Repr r = repr_of_type(e.ref(a)->type);
                if (!r.is_int() || r.k == Repr::K::lit) {
                    r = int_repr(64, false);
                }
                if (r.k == Repr::K::big) {
                    return Val{std::format("BigInt({}.length)", b.text), r};
                }
                r.k = Repr::K::num;
                return Val{place(b, precedence::postfix_base<JsPrec>()) + ".length", r};
            }
            auto* pl = member_place(m);
            return Val{field_text(place(b, precedence::postfix_base<JsPrec>()), member, pl), pl ? pl->repr : repr_of_type(e.ref(a)->type)};
        }
        if (auto bin = e.as_any<Binary>()) {
            auto br = bin.ref(a);
            if ((br->op == BinaryOp::div || br->op == BinaryOp::mod) && !backend::codec::float_bits(a, br->left.ref(a)->type)) {
                if (auto n = const_int(a, tables, strip_paren(a, br->right)); n && n->magnitude == 0) {
                    return unexpect_loc_error(br->right, "division by zero");
                }
            }
            if (br->op == BinaryOp::equal || br->op == BinaryOp::not_equal) {
                if (auto lowered = lowering::lower_range_compare(lc, bin)) {
                    return expr(lowered);
                }
            }
            // format の値と整数の演算 (`len != 3` で len :VarInt)。元の front end は型の
            // 誤りとして拒否する。暗黙の変換は配列と subrange の長さだけ (nast2go と同じ文)。
            for (auto [side, other] : {std::pair{br->left, br->right}, std::pair{br->right, br->left}}) {
                auto ot = other && other.ref(a)->type ? strip_wrappers(a, other.ref(a)->type) : Node<Type>{};
                if (auto f = format_value(side); f && ot && (ot.as_any<IntType>() || ot.as_any<IntLiteralType>())) {
                    return unexpect_loc_error(e, "`{}` between a value of format {} and an integer", to_string(br->op, 1), name_of(a, f));
                }
            }
            for (auto side : {br->left, br->right}) {
                auto st = side && side.ref(a)->type && !implicit_int(side) ? strip_wrappers(a, side.ref(a)->type) : Node<Type>{};
                if (st.as_any<UnionType>() && (repr_of(side).is_int() || backend::codec::float_bits(a, st))) {
                    continue;  // どの腕でも整数 (浮動小数) の field
                }
                if (st.as_any<StructType>() || st.as_any<UnionType>() || st.as_any<StructUnionType>()) {
                    // format の値を整数として使う (fn による暗黙の変換) は綴れない
                    return unexpect_loc_error(side, "{} used as an operand of {} (implicit conversion is not supported in TypeScript)", kind_text(st.type()), to_string(br->op, 1));
                }
            }
            MAYBE(l, expr(br->left));
            MAYBE(r, expr(br->right));
            Repr boolr;
            boolr.k = Repr::K::bool_;
            if (br->op == BinaryOp::logical_and || br->op == BinaryOp::logical_or) {
                return Val{place(l, left_of(br->op)) + (br->op == BinaryOp::logical_and ? " && " : " || ") + place(r, right_of(br->op)), boolr, br->op};
            }
            if (is_compare(br->op)) {
                std::string op = to_string(br->op, 1);
                if (br->op == BinaryOp::equal) {
                    op = "===";
                }
                else if (br->op == BinaryOp::not_equal) {
                    op = "!==";
                }
                if (l.r.k == Repr::K::lit && r.r.k == Repr::K::lit) {
                    // 定数どうし (TS は literal の型どうしの比較を咎める)
                    auto x = l.r.value;
                    auto y = r.r.value;
                    bool v = false;
                    switch (br->op) {
                        case BinaryOp::equal: v = x == y; break;
                        case BinaryOp::not_equal: v = x != y; break;
                        case BinaryOp::less: v = x < y; break;
                        case BinaryOp::less_or_eq: v = x <= y; break;
                        case BinaryOp::grater: v = x > y; break;
                        default: v = x >= y; break;
                    }
                    return Val{v ? "true" : "false", boolr};
                }
                if ((l.r.k == Repr::K::bytes || r.r.k == Repr::K::bytes) &&
                    (br->op == BinaryOp::equal || br->op == BinaryOp::not_equal)) {
                    // バイト列の比較は中身で (=== は同じ object かどうかになる)
                    return Val{std::format("{}sameBytes({}, {})", br->op == BinaryOp::not_equal ? "!" : "", l.text, r.text), boolr, std::nullopt, br->op == BinaryOp::not_equal};
                }
                if ((backend::codec::float_bits(a, br->left.ref(a)->type) && r.r.is_int() && r.r.k != Repr::K::lit) ||
                    (backend::codec::float_bits(a, br->right.ref(a)->type) && l.r.is_int() && l.r.k != Repr::K::lit)) {
                    return unexpect_loc_error(e, "`{}` between a floating point value and an integer", to_string(br->op, 1));
                }
                if (l.r.k == Repr::K::bool_ || r.r.k == Repr::K::bool_ || !l.r.is_int() || !r.r.is_int()) {
                    return Val{place(l, left_of(br->op)) + " " + op + " " + place(r, right_of(br->op)), boolr, br->op};
                }
                // enum の値は member に無い数でもありうるが、TS の型は member だけなので、
                // 数と比べる所では number / bigint として読む。
                for (auto [x, y] : {std::pair{&l, &r}, std::pair{&r, &l}}) {
                    if (!x->r.enum_name.empty() && x->r.k != Repr::K::lit && y->r.k == Repr::K::lit && y->r.enum_name.empty()) {
                        *x = Val{std::format("({} as {})", x->text, x->r.k == Repr::K::big ? "bigint" : "number"), x->r};
                    }
                }
                // number で正確に表せない定数は、number にすると必ず throw する。相手の値は表せて
                // いるので、bigint で比べれば答えが出る。
                auto too_wide = [](const Val& x) { return x.r.k == Repr::K::lit && x.r.value > max_safe; };
                if (l.r.k == Repr::K::big || r.r.k == Repr::K::big || too_wide(l) || too_wide(r)) {
                    return Val{place(l, to_big(l), left_of(br->op)) + " " + op + " " + place(r, to_big(r), right_of(br->op)), boolr, br->op};
                }
                return Val{place(l, to_num(l), left_of(br->op)) + " " + op + " " + place(r, to_num(r), right_of(br->op)), boolr, br->op};
            }
            if (auto lf = backend::codec::float_bits(a, br->left.ref(a)->type), rf = backend::codec::float_bits(a, br->right.ref(a)->type); lf || rf) {
                // f32 (と、f32 で持つ f16) の計算は f64 でしてから f32 に丸めても同じ値になる。
                bool both = (lf || l.r.k == Repr::K::lit) && (rf || r.r.k == Repr::K::lit);
                if (!both || (br->op != BinaryOp::add && br->op != BinaryOp::sub && br->op != BinaryOp::mul && br->op != BinaryOp::div)) {
                    return unexpect_loc_error(e, "`{}` {}", to_string(br->op, 1), both ? "of floating point values" : "between a floating point value and an integer");
                }
                auto text = std::format("{} {} {}", lf ? place(l, left_of(br->op)) : place(l, to_num(l), left_of(br->op)), to_string(br->op, 1),
                                        rf ? place(r, right_of(br->op)) : place(r, to_num(r), right_of(br->op)));
                if (std::max(lf, rf) == 64) {
                    return Val{text, Repr{}, br->op};
                }
                return Val{"Math.fround(" + text + ")", Repr{}};
            }
            // 算術とビット演算。結果の型は typer が付けたもの。型の無い定数どうしなら
            // 畳めているはずだが、畳めていなければ 64 ビットの符号なしとして扱う。
            Repr want = repr_of_type(e.ref(a)->type);
            if (!want.is_int() || want.k == Repr::K::lit) {
                if (l.r.is_int() && l.r.k != Repr::K::lit) {
                    want = l.r;
                }
                else if (r.r.is_int() && r.r.k != Repr::K::lit) {
                    want = r.r;
                }
                else if (auto v = const_uint(a, tables, e)) {
                    Repr lr;
                    lr.k = Repr::K::lit;
                    lr.value = *v;
                    return Val{std::to_string(*v), lr};
                }
                else {
                    want = int_repr(64, false);
                }
            }
            want.enum_name.clear();
            auto op = br->op;
            auto value_bits = [](const Val& x) -> std::size_t {
                return x.r.k == Repr::K::lit ? std::bit_width(x.r.value) : x.fits ? x.fits : x.r.bits;
            };
            // 結果が要りうる幅。型の幅に収まると分かれば、型の幅のままで同じ値になる。
            const auto lbits = value_bits(l), rbits = value_bits(r);
            auto needed = std::max(lbits, rbits);  // `& | ^ % >>` は両辺の幅を超えない
            switch (op) {
                case BinaryOp::add:
                    needed += 1;
                    break;
                case BinaryOp::mul:
                    needed = lbits + rbits;
                    break;
                case BinaryOp::left_logical_shift:
                case BinaryOp::left_arithmetic_shift:
                    needed = r.r.k == Repr::K::lit && r.r.value < 64 ? lbits + r.r.value : 64;
                    break;
                case BinaryOp::sub:
                    needed = 64;  // 負になると、計算する幅で回る
                    break;
                case BinaryOp::bit_and:
                    if (!l.r.sign && !r.r.sign) {
                        needed = std::min(lbits, rbits);
                    }
                    break;
                default:
                    break;
            }
            // 符号付きの値は幅の見積もりをしない
            const bool bounded = !want.sign && !l.r.sign && !r.r.sign;
            if (!bounded || needed > want.bits) {
                want.bits = compute_bits(want.bits);
            }
            const auto fits = bounded ? std::min(needed, want.bits) : 0;
            bool wide = want.bits > 32 || l.r.k == Repr::K::big || r.r.k == Repr::K::big;
            if (wide && !use_bigint && l.r.k != Repr::K::big && r.r.k != Repr::K::big &&
                (op == BinaryOp::add || op == BinaryOp::sub || op == BinaryOp::mul || op == BinaryOp::mod)) {
                // number で持つ型の + - * %。両辺は正確な整数なので、number の演算の
                // 結果が正確に表せる範囲 (と符号なしなら 0 以上) にあれば、それが
                // 64 ビットの演算の結果と同じ。外れたら正しい値は number で表せないか、
                // 桁あふれで回った値なので throw する (safeInt)。
                auto bits_of = [](const Val& x) -> std::size_t {
                    if (x.r.k == Repr::K::lit) {
                        return std::bit_width(x.r.value);
                    }
                    return x.r.bits ? x.r.bits : 64;
                };
                auto L = place(l, to_num(l), left_of(op));
                auto R = place(r, to_num(r), right_of(op));
                Repr out = want;
                out.k = Repr::K::num;
                if (op == BinaryOp::mod) {
                    return Val{std::format("({} % {})", L, R), out};
                }
                auto text = std::format("{} {} {}", L, op == BinaryOp::mul ? "*" : to_string(op, 1), R);
                bool small = std::max(bits_of(l), bits_of(r)) <= 52 && !l.r.sign && !r.r.sign;
                if (op == BinaryOp::add && small && !want.sign) {
                    return Val{"(" + text + ")", out};  // 2^53 未満の 0 以上で、回らない
                }
                return Val{safe_int(text, want.sign), out};
            }
            if (wide) {
                // bigint で正確に計算する。number で持つ型 (--use-bigint なし) でも
                // ここでは bigint のまま返し、number が要る所で toNumber を通す。
                auto L = place(l, to_big(l), left_of(op));
                auto R = place(r, to_big(r), right_of(op));
                std::string text;
                switch (op) {
                    case BinaryOp::add:
                    case BinaryOp::sub:
                    case BinaryOp::mul:
                    case BinaryOp::left_logical_shift:
                    case BinaryOp::left_arithmetic_shift:
                        text = wrap_big(std::format("{} {} {}", L, op == BinaryOp::left_arithmetic_shift ? "<<" : to_string(op, 1), R), want.bits, want.sign);
                        break;
                    case BinaryOp::right_logical_shift:
                    case BinaryOp::right_arithmetic_shift:
                        text = std::format("({} >> {})", L, R);
                        break;
                    case BinaryOp::div:
                    case BinaryOp::mod:
                    case BinaryOp::bit_and:
                    case BinaryOp::bit_or:
                    case BinaryOp::bit_xor:
                        text = std::format("({} {} {})", L, to_string(op, 1), R);
                        break;
                    default:
                        return unexpect_loc_error(e, "operator {} is not supported in TypeScript yet", to_string(op, 1));
                }
                Repr out = want;
                out.k = Repr::K::big;
                if (want.bits && want.bits <= 32) {
                    // 32 ビット以下の結果を bigint の値から作った: number に戻す
                    out.k = Repr::K::num;
                    return Val{std::format("Number({})", wrap_big(text, want.bits, want.sign)), out};
                }
                return Val{text, out}.within(fits);
            }
            auto L = place(l, to_num(l), left_of(op));
            auto R = place(r, to_num(r), right_of(op));
            std::optional<BinaryOp> top;  // norm が包まなかったときの一番外側
            std::string text;
            switch (op) {
                case BinaryOp::add:
                case BinaryOp::sub:
                    text = norm(std::format("{} {} {}", L, to_string(op, 1), R), want.bits, want.sign);
                    top = op;
                    break;
                case BinaryOp::mul:
                    text = norm(std::format("Math.imul({}, {})", place(l, to_num(l), {}), place(r, to_num(r), {})), want.bits, want.sign);
                    break;
                case BinaryOp::div:
                    text = norm(std::format("Math.trunc({} / {})", L, R), want.bits, want.sign);
                    break;
                case BinaryOp::mod:
                    text = std::format("({} % {})", L, R);
                    break;
                case BinaryOp::bit_and:
                case BinaryOp::bit_or:
                case BinaryOp::bit_xor:
                    text = want.bits == 32 ? norm(std::format("{} {} {}", L, to_string(op, 1), R), 32, want.sign)
                                           : std::format("({} {} {})", L, to_string(op, 1), R);
                    break;
                case BinaryOp::left_logical_shift:
                case BinaryOp::left_arithmetic_shift:
                    text = norm(std::format("{} << {}", L, R), want.bits, want.sign);
                    top = op;
                    break;
                case BinaryOp::right_logical_shift:
                case BinaryOp::right_arithmetic_shift:
                    text = std::format("({} {} {})", L, want.sign ? ">>" : ">>>", R);
                    break;
                default:
                    return unexpect_loc_error(e, "operator {} is not supported in TypeScript yet", to_string(op, 1));
            }
            Repr out = want;
            out.k = Repr::K::num;
            if (want.bits != 0 && want.bits <= 32) {
                top.reset();  // norm が括弧で包んだ
            }
            return Val{text, out, top}.within(fits);
        }
        if (auto u = e.as_any<Unary>()) {
            if (auto n = const_int(a, tables, e); n && n->negative && e.ref(a)->type.as_any<IntLiteralType>()) {
                // 負のリテラル。符号なしに折り返さない。
                return const_val(*n);
            }
            MAYBE(inner, expr(u.ref(a)->target));
            if (inner.r.k == Repr::K::bool_) {
                return Val{"!" + place(inner, after_unary()), inner.r, std::nullopt, true};
            }
            if (backend::codec::float_bits(a, u.ref(a)->target.ref(a)->type)) {
                if (u.ref(a)->op != UnaryOp::minus_sign) {
                    return unexpect_loc_error(e, "`~` of a floating point value");
                }
                return Val{"-" + place(inner, after_unary()), inner.r, std::nullopt, true};
            }
            Repr want = repr_of_type(e.ref(a)->type);
            if (!want.is_int() || want.k == Repr::K::lit) {
                want = inner.r.k == Repr::K::lit ? int_repr(64, false) : inner.r;
            }
            want.enum_name.clear();
            bool minus = u.ref(a)->op == UnaryOp::minus_sign;
            if (want.bits > 32 || inner.r.k == Repr::K::big) {
                Repr out = want;
                out.k = Repr::K::big;
                return Val{wrap_big(std::format("{}{}", minus ? "-" : "~", place(inner, to_big(inner), after_unary())), want.bits, want.sign), out};
            }
            Repr out = want;
            out.k = Repr::K::num;
            return Val{norm(std::format("{}{}", minus ? "-" : "~", place(inner, to_num(inner), after_unary())), want.bits, want.sign), out, std::nullopt, want.bits == 0 || want.bits > 32};
        }
        if (auto bc = e.as_any<BitCast>()) {
            auto target = bc.ref(a)->target;
            const auto to = backend::codec::float_bits(a, bc.ref(a)->type);
            const auto bits = to ? to : backend::codec::float_bits(a, target.ref(a)->type);
            MAYBE(v, expr(target));
            auto name = std::format("f{}{}", bits, to ? "FromBits" : "ToBits");
            if (bits == 16) {
                if (used_f16) {
                    *used_f16 = true;
                }
            }
            else if (used_float_bits) {
                used_float_bits->insert(name);
            }
            if (to) {
                return Val{std::format("{}({})", name, bits == 64 ? to_big(v) : to_num(v)), Repr{}};
            }
            Repr out = int_repr(bits, false);
            out.k = bits == 64 ? Repr::K::big : Repr::K::num;
            return Val{std::format("{}({})", name, v.text), out};
        }
        // 変換: `T(x)` / `<T>(x)` (Cast) と `Enum(x)` (Call。typer の call_to_cast が呼び出しの
        // 型を enum にしている)。値の範囲は確かめない。
        Node<Type> cast_type;
        Node<Arguments> cast_args;
        Node<Enum> cast_enum;
        if (auto c = e.as_any<Cast>()) {
            cast_type = c.ref(a)->type;
            cast_args = c.ref(a)->arguments;
        }
        else if (auto c = e.as_any<Call>()) {
            if (auto en = enum_named_by(a, tables, c.ref(a)->callee); en && e.ref(a)->type) {
                cast_type = e.ref(a)->type;
                cast_args = c.ref(a)->arguments;
                cast_enum = en;
            }
        }
        if (cast_type) {
            auto args = cast_args.ref(a);
            if (!args || args->arguments.size() != 1) {
                return unexpect_loc_error(e, "conversion with other than one argument");
            }
            auto value = args->arguments[0].ref(a)->value;
            if (auto f = converted_format(value); f && cast_enum) {
                return unexpect_loc_error(e, "conversion of a value of format {} to {}", name_of(a, f), name_of(a, cast_enum));
            }
            if (auto f = converted_format(value); f && format_of(a, cast_type) != f) {
                MAYBE(to, type_name(cast_type));
                return unexpect_loc_error(e, "conversion of a value of format {} to {}", name_of(a, f), to);
            }
            if (auto why = native_float_cast && backend::codec::float_bits(a, cast_type) ? std::nullopt : backend::codec::const_out_of_range(a, tables, value, cast_type)) {
                return unexpect_loc_error(value, "{}", *why);
            }
            if (auto it = strip_wrappers(a, cast_type).as_any<IntType>()) {
                if (auto n = const_int(a, tables, value)) {
                    if (auto wrapped = wrap_const(*n, it.ref(a)->bit_size, it.ref(a)->is_signed); wrapped != *n) {
                        return const_val(wrapped);
                    }
                }
            }
            MAYBE(v, expr(value));
            if (auto tt = strip_wrappers(a, cast_type); tt.as_any<ArrayType>() || tt.as_any<StructType>()) {
                // 配列 / format への変換は、TS で同じ型になるもの (`<[]u8>(固定長の u8 配列)`、
                // `<Chunk>(c)`) だけ。値はそのまま。
                MAYBE(want, type_name(tt));
                auto vt = type_of(value);
                auto have = vt ? type_name(vt) : expected<std::string>(want + "?");
                if (!have || *have != want) {
                    return unexpect_loc_error(e, "conversion to {} from a value of another TypeScript type", want);
                }
                return v;
            }
            if (auto et = strip_wrappers(a, cast_type).as_any<EnumType>();
                et && et.ref(a)->base && !et.ref(a)->base.ref(a)->base_type && v.r.is_int()) {
                // 下地の無い enum は幅を持たないので、値を切らずにそのまま比べる。
                Repr out = v.r;
                out.enum_name.clear();
                return Val{v.text, out, v.top, v.unary};
            }
            auto to = repr_of_type(cast_type);
            to.enum_name.clear();  // 綴りは number のまま。enum の型へは代入の所で as を付ける
            if (to.k == Repr::K::bool_) {
                if (v.r.k == Repr::K::big) {
                    return Val{std::format("({} !== 0n)", v.text), to};
                }
                if (v.r.is_int()) {
                    return Val{std::format("({} !== 0)", to_num(v)), to};
                }
                return Val{v.text, to, v.top, v.unary};
            }
            if (auto bits = backend::codec::float_bits(a, cast_type)) {
                // 数の変換。近い方に丸める。
                auto have = backend::codec::float_bits(a, value.ref(a)->type);
                if (!have && !v.r.is_int()) {
                    return unexpect_loc_error(e, "conversion to f{} of a value that is not a number", bits);
                }
                if (native_float_cast && (bits != 64 || !have) && have != bits) {
                    auto text = have ? v.text : v.r.k == Repr::K::big ? std::format("Number({})", v.text) : to_num(v);
                    return Val{bits == 64 ? "(" + text + ")" : "Math.fround(" + text + ")", Repr{}};
                }
                if (bits == 16 ? have != 16 : bits < have) {
                    auto text = have ? v.text : v.r.k == Repr::K::big ? std::format("Number({})", v.text) : to_num(v);
                    if (backend::codec::narrows_float(a, tables, value, cast_type)) {
                        if (used_narrow) {
                            *used_narrow = true;
                        }
                        text = std::format("fitsFloat({}, {}, {}, {}, {})", text, backend::codec::float_end(bits), place_text(),
                                           js_string(std::format("{} does not fit in f{}", names.in_text(unparse_node(a, value)), bits)), error_kind());
                    }
                    if (bits == 16 && used_f16) {
                        *used_f16 = true;
                    }
                    return Val{(bits == 16 ? "f16FromBits(f16ToBits(" + text + "))" : "Math.fround(" + text + ")"), Repr{}};
                }
                if (have) {
                    return Val{v.text, Repr{}, v.top, v.unary};
                }
                if (v.r.k == Repr::K::big) {
                    if (bits == 64) {
                        return Val{std::format("Number({})", v.text), Repr{}};
                    }
                    if (used_int_to_f32) {
                        *used_int_to_f32 = true;
                    }
                    return Val{std::format("intToF32({})", v.text), Repr{}};
                }
                if (bits == 64) {
                    return Val{to_num(v), Repr{}, v.top, v.unary};
                }
                return Val{std::format("Math.fround({})", to_num(v)), Repr{}};
            }
            if (!to.is_int() || to.k == Repr::K::lit) {
                return unexpect_loc_error(e, "conversion to {} is not supported in TypeScript yet", kind_text(strip_wrappers(a, cast_type).type()));
            }
            if (v.r.k == Repr::K::bool_) {
                Repr out = to;
                out.k = Repr::K::num;
                return Val{std::format("({} ? 1 : 0)", v.text), out};
            }
            if (v.r.k == Repr::K::lit) {
                Repr out = v.r;
                out.enum_name.clear();  // 綴りは number のまま。enum の型へは代入の所で as を付ける
                return Val{v.text, out, v.top, v.unary};
            }
            if (backend::codec::float_bits(a, value.ref(a)->type)) {
                // 0 の方向に丸める。入らない値と NaN は投げる。
                if (to.bits == 0) {
                    return unexpect_loc_error(e, "conversion of a floating point value to an enum without a base type");
                }
                if (used_float_to_int) {
                    *used_float_to_int = true;
                }
                const auto end = to.bits - to.sign >= 64 ? std::string("18446744073709551616") : std::to_string(std::uint64_t(1) << (to.bits - to.sign));
                auto text = std::format("floatToInt({}, {}, {}, {}, {}, {})", v.text, to.sign ? "-" + end : "0", end, place_text(),
                                        js_string(std::format("{} does not fit in {}{}", names.in_text(unparse_node(a, value)), to.sign ? "i" : "u", to.bits)), error_kind());
                Repr out = to;
                out.k = to.bits > 32 ? Repr::K::big : Repr::K::num;
                return Val{to.bits > 32 ? "BigInt(" + text + ")" : text, out};
            }
            if (!v.r.is_int()) {
                return unexpect_loc_error(e, "conversion from a non-integer to an integer");
            }
            // 値が変わりうるか (狭める / 符号が変わる)。
            bool changes = v.r.bits == 0 || v.r.bits > to.bits || (v.r.sign != to.sign);
            if (!v.r.sign && !to.sign && v.r.bits <= to.bits) {
                changes = false;
            }
            if (v.r.sign && to.sign && v.r.bits <= to.bits) {
                changes = false;
            }
            const auto fits = v.r.sign || to.sign ? 0 : v.fits ? v.fits : v.r.bits;
            if (to.bits > 32) {
                if (!changes) {
                    Repr out = v.r;
                    out.bits = to.bits;
                    out.sign = to.sign;
                    out.enum_name.clear();  // 綴りは number のまま。enum の型へは代入の所で as を付ける
                    if (to.k == Repr::K::big && v.r.k != Repr::K::big) {
                        out.k = Repr::K::big;
                        return Val{to_big(v), out}.within(fits);
                    }
                    return Val{v.text, out, v.top, v.unary}.within(fits);
                }
                Repr out = to;
                out.k = Repr::K::big;
                return Val{wrap_big(to_big(v), to.bits, to.sign), out};
            }
            Repr out = to;
            out.k = Repr::K::num;
            if (v.r.k == Repr::K::big) {
                return Val{std::format("Number({})", wrap_big(v.text, to.bits, to.sign)), out};
            }
            if (!changes) {
                return Val{v.text, out, v.top, v.unary}.within(fits);
            }
            if (to.bits == 0 || to.bits > 32) {
                return Val{norm(v.text, to.bits, to.sign), out, v.top, v.unary};
            }
            return Val{norm(v.text, to.bits, to.sign), out};
        }
        if (auto av = e.as_any<Available>()) {
            MAYBE(lowered, lowering::lower_available(lc, av));
            return expr(lowered);
        }
        if (auto sz = e.as_any<Sizeof>()) {
            auto t = sizeof_type(a, tables, sz);
            auto* size = t ? tables.table<TypeSize>().get(t) : nullptr;
            if (!size || size->kind != SizeKind::fixed || size->bits % 8 != 0) {
                return unexpect_loc_error(e, "sizeof of a type without a fixed byte size");
            }
            Repr r;
            r.k = Repr::K::lit;
            r.value = size->bits / 8;
            return Val{std::to_string(r.value), r};
        }
        if (auto ix = e.as_any<Index>()) {
            if (auto f = format_value(ix.ref(a)->index)) {
                return unexpect_loc_error(e, "index by a value of format {}", name_of(a, f));
            }
            MAYBE(b, expr(ix.ref(a)->base));
            MAYBE(i, expr(ix.ref(a)->index));
            Repr r = repr_of_type(e.ref(a)->type);
            if (b.r.k == Repr::K::bytes) {
                r = int_repr(8, false);
            }
            if (r.k == Repr::K::lit || r.k == Repr::K::other) {
                r = int_repr(8, false);
            }
            return Val{place(b, precedence::postfix_base<JsPrec>()) + "[" + to_num(i) + "]", r};
        }
        if (auto c = e.as_any<Call>(); c && (callee_fn(a, tables, c) || callee_method(a, tables, c))) {
            return call(c);
        }
        if (auto c = e.as_any<Cond>()) {
            auto cr = c.ref(a);
            MAYBE(cond, expr(cr->cond));
            MAYBE(then, expr(cr->then));
            MAYBE(els, expr(cr->els));
            Repr want = repr_of_type(e.ref(a)->type);
            if (then.r.k == Repr::K::big || els.r.k == Repr::K::big) {
                want.k = Repr::K::big;
            }
            else if (!want.is_int() || want.k == Repr::K::lit) {
                want = then.r.k != Repr::K::lit ? then.r : els.r;
            }
            if (want.k == Repr::K::big || want.k == Repr::K::num) {
                return Val{std::format("({} ? {} : {})", cond.text, convert(then, want), convert(els, want)), want};
            }
            return Val{std::format("({} ? {} : {})", cond.text, then.text, els.text), want};
        }
        return unexpect_loc_error(e, "{} is not supported as a TypeScript expression yet", kind_text(e.type()));
    }

    expected<void> TsPrinter::body(CodeWriter& w, Node<Body> b) {
        if (!b) {
            return unexpect_loc_error(b, "missing body");
        }
        for (auto& s : b.ref(a)->statements) {
            MAYBE_VOID(r, in_function || in_local_loop ? fn_stmt(w, s) : stmt(w, s));
        }
        return {};
    }

    // fn の呼び出し。失敗しうる fn は、受け取った場所とエラーの型で投げる。
    // メソッドは `X_name(レシーバ, ...)` (案 A。nast2go の `t.name(...)` と同じ意味)。
    expected<Val> TsPrinter::call(Node<Call> c) {
        auto fn = callee_fn(a, tables, c);
        std::string name;
        std::string recv;
        if (fn) {
            name = fn_name(a, fn);
        }
        else if (auto m = callee_method(a, tables, c)) {
            fn = m->fn;
            if (m->base) {
                MAYBE(b, expr(m->base));
                recv = b.text;
            }
            else if (!receivers.empty()) {
                recv = receivers.back();
            }
            else if (self_format == m->owner) {
                recv = "v";
            }
            else {
                return unexpect_loc_error(c, "method {} of {} called without a value of that format", name_of(a, fn), name_of(a, m->owner));
            }
            name = method_name(a, tables, fn, m->owner);
        }
        else {
            return unexpect_loc_error(c, "call of something that is not a fn");
        }
        const bool fails = codec::why_fails(a, tables, fn, native_float_cast).has_value();
        if (fails && !where) {
            return unexpect_loc_error(c, "fn {} can fail, and a failure cannot be passed on from here", name_of(a, fn));
        }
        auto& params = fn.ref(a)->parameters;
        auto args = c.ref(a)->arguments.ref(a);
        auto n = args ? args->arguments.size() : 0;
        if (n != params.size()) {
            return unexpect_loc_error(c, "{} takes {} argument(s), called with {}", name_of(a, fn), params.size(), n);
        }
        std::string out = name + "(" + recv;
        for (std::size_t i = 0; i < n; i++) {
            auto arg = args->arguments[i].ref(a)->value;
            // format 型の引数を取る fn は emit_function が断る (その理由を先に出す)。
            if (auto f = format_value(arg); f && format_of(a, params[i].ref(a)->type) != f) {
                return unexpect_loc_error(arg, "argument {} of {} is a value of format {}", i + 1, name_of(a, fn), name_of(a, f));
            }
            MAYBE(v, expr(arg));
            auto want = repr_of_type(params[i].ref(a)->type);
            if (want.k == Repr::K::lit) {
                want = int_repr(64, false);
            }
            out += (i || !recv.empty() ? ", " : "") + convert(v, want);
        }
        if (fails) {
            out += std::format("{}{}, {}", n || !recv.empty() ? ", " : "", place_text(), error_kind());
        }
        called.insert(name);
        Repr r;
        if (auto rt = result_type(a, fn)) {
            r = computed(repr_of_type(rt));
        }
        return Val{out + ")", r};
    }

    struct FnChecks {
        TsPrinter& p;
        CodeWriter& w;
        std::set<std::uint32_t> hoisted = {};

        expected<void> emit_statement(Node<Statement> s) {
            return p.stmt(w, s);
        }
        Node<Expr> float_fits(Node<Expr>, Node<Type>) {
            return nullref;
        }
        Node<Expr> member_is_present(Node<Expr>) {
            return nullref;
        }
        expected<void> failing_call(Node<Call>, Node<Expr>) {
            return {};  // 呼ばれた fn が投げる
        }
        codec::ReadChecks<FnChecks> run() {
            return {p.a, p.tables, *this, p.native_float_cast, !p.loop_in_format, hoisted, nullptr, p.fn_safe ? &*p.fn_safe : nullptr};
        }
    };

    expected<void> TsPrinter::checks(CodeWriter& w, NodeAny n) {
        return FnChecks{*this, w}.run().check_reads(n);
    }

    expected<void> TsPrinter::check_conditions(CodeWriter& w, Node<ConditionalExpr> c) {
        return FnChecks{*this, w}.run().check_conditions(c);
    }

    void leave_unless(CodeWriter& w, std::string_view cond) {
        w.writeln("if (!(", cond, ")) {");
        {
            auto sc = w.indent_scope();
            w.writeln("break;");
        }
        w.writeln("}");
    }

    // fn の中の検査: 偽なら戻り値の型の既定値を返す (ADR 0033、nast2go と同じ)。
    expected<void> TsPrinter::check_or_return(CodeWriter& w, Node<Expr> cond) {
        MAYBE(c, expr(cond));
        w.writeln("if (!(", c.text, ")) {");
        {
            auto sc = w.indent_scope();
            w.writeln("return false;");
        }
        w.writeln("}");
        return {};
    }

    // fn の本体の文。読み書きの無い文だけで、それ以外は stmt に任せる (nast2go の fn_stmt と同じ意味)。
    expected<void> TsPrinter::fn_stmt(CodeWriter& w, Node<Statement> s) {
        if (!s.as_any<ConditionalExpr>() && !s.as_any<Loop>() && !s.as_any<RangeLoop>()) {
            MAYBE_VOID(ok, checks(w, s));
        }
        if (auto ret = s.as_any<Return>()) {
            auto e = ret.ref(a)->expr;
            if (!e) {
                if (fn_return) {
                    return unexpect_loc_error(s, "return without a value in a fn that returns {}", unparse_node(a, fn_return));
                }
                w.writeln("return;");
                return {};
            }
            if (!fn_return) {
                return unexpect_loc_error(s, "return with a value in a fn without a return type");
            }
            if (auto f = format_value(e)) {
                MAYBE(rt, type_name(fn_return));
                return unexpect_loc_error(s, "return of a value of format {} from a fn that returns {}", name_of(a, f), rt);
            }
            MAYBE(v, expr(e));
            auto want = repr_of_type(fn_return);
            if (want.k == Repr::K::lit) {
                want = int_repr(64, false);
            }
            w.writeln("return ", convert(v, want), ";");
            return {};
        }
        if (s.as_any<Break>()) {
            w.writeln("break;");
            return {};
        }
        if (s.as_any<Continue>()) {
            w.writeln("continue;");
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
            auto vt = r->value.ref(a)->type ? strip_wrappers(a, r->value.ref(a)->type) : Node<Type>{};
            if (auto arr = vt.as_any<ArrayType>()) {
                auto er = repr_of_type(arr.ref(a)->element_type);
                if (n.r.k == Repr::K::bytes) {
                    er = int_repr(8, false);
                    er.k = Repr::K::num;
                }
                locals[name] = er;
                w.writeln("for (const ", name, " of ", n.text, ") {");
            }
            else {
                if (!n.r.is_int()) {
                    return unexpect_loc_error(s, "for-in over {}", vt ? kind_text(vt.type()) : "an untyped value");
                }
                auto rep = n.r.k == Repr::K::lit ? int_repr(64, false) : n.r;
                rep.enum_name.clear();
                locals[name] = rep;
                w.writeln("for (let ", name, " = ", rep.k == Repr::K::big ? "0n" : "0", "; ", name, " < ", convert(n, rep), "; ", name, "++) {");
            }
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
                    w.writeln("while (", c.text, ") {");
                }
                else {
                    w.writeln("for (;;) {");  // 条件は回るたびに調べる
                    leave_unless(pre, c.text);
                }
            }
            else {
                w.writeln("for (;;) {");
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

    expected<void> TsPrinter::if_chain(CodeWriter& w, Node<ConditionalExpr> c) {
        bool first = true;
        for (auto& blk : c.ref(a)->blocks) {
            auto cs = blk.as_any<ConditionalStatement>();
            if (cs && !is_default_cond(a, cs.ref(a)->condition)) {
                MAYBE(cond, expr(cs.ref(a)->condition));
                w.writeln(first ? "if (" : "} else if (", cond.text, ") {");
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

    // 代入の右辺。`x |= y` は `x | y` の式にする。
    expected<Node<Expr>> TsPrinter::assigned_value(Node<Assign> as) {
        auto r = as.ref(a);
        Node<Expr> value = r->value;
        if (r->op != BinaryOp::assign) {
            // `x |= y` は `x = x | y` として綴る (整数の規則を通すため)。
            Builder b{a, as.ref(a).loc()};
            auto op = backend::compound_op(r->op);
            if (!op) {
                return unexpect_loc_error(as, "assignment operator {} is not supported yet", to_string(r->op, 1));
            }
            value = b.bin(*op, r->assignee, r->value, r->assignee.ref(a)->type);
        }
        return value;
    }

    // 値を捨てる文。呼び出しが無ければ何も出さない (warning は bind/unused_check)。
    expected<void> TsPrinter::discard(CodeWriter& w, Node<Expr> e) {
        if (!has_call(a, e)) {
            return {};
        }
        if (auto c = e.as_any<Call>(); c && (callee_fn(a, tables, c) || callee_method(a, tables, c))) {
            MAYBE(v, call(c));
            w.writeln(v.text, ";");
            return {};
        }
        MAYBE(v, expr(e));
        w.writeln("void (", v.text, ");");
        return {};
    }

    expected<void> TsPrinter::stmt(CodeWriter& w, Node<Statement> s) {
        if (auto e = s.as_any<Expr>(); e && !e.as_any<ConditionalExpr>()) {
            return discard(w, e);
        }
        if (auto c = s.as_any<If>()) {
            // lowering が組んだ分岐 (bit 順を実行する環境のバイト順で選ぶ群など)。
            return if_chain(w, c);
        }
        if (auto as = s.as_any<Assign>()) {
            auto r = as.ref(a);
            if (auto f = format_value(r->value); f && (!r->assignee.ref(a)->type || format_of(a, r->assignee.ref(a)->type) != f)) {
                return unexpect_loc_error(s, "assignment of a value of format {} to a variable of another type", name_of(a, f));
            }
            assigning = true;
            auto lhs_text = expr(r->assignee);
            assigning = false;
            MAYBE(lhs, std::move(lhs_text));
            MAYBE(value, assigned_value(as));
            MAYBE(rhs, expr(value));
            auto want = repr_of(r->assignee);
            if (want.k == Repr::K::lit) {
                want = int_repr(64, false);
            }
            w.writeln(lhs.text, " = ", convert(rhs, want), ";");
            return {};
        }
        if (auto def = s.as_any<VariableDefinition>()) {
            auto r = def.ref(a);
            auto name = names.of(ident_text(a, r->name));
            MAYBE(v, expr(r->value));
            if (auto n = bind::wrapped_literal(a, tables, r->value)) {
                v = const_val(*n);  // `x := 1 << 8` は u8 の 0
            }
            auto rep = v.r;
            std::string text = v.text;
            if (rep.k == Repr::K::lit) {
                // 型の無い定数: 型が付いていればそれ、無ければ 64 ビットの符号なし
                auto t = repr_of_type(r->value.ref(a)->type);
                rep = t.is_int() && t.k != Repr::K::lit ? t : int_repr(64, false);
                text = convert(v, rep);
            }
            else if (rep.k == Repr::K::big && !use_bigint && rep.bits > 32) {
                // number で持つ型を bigint で計算した: 変数は bigint のまま持つ
                // (後の演算が bigint に乗る。number が要る所で toNumber を通す)
            }
            locals[name] = rep;
            w.writeln("let ", name, " = ", text, ";");
            return {};
        }
        if (auto as = s.as_any<Assert>()) {
            auto cond = as.ref(a)->expr;
            MAYBE(c, expr(cond));
            w.writeln("if (!(", c.text, ")) {");
            {
                auto sc = w.indent_scope();
                w.writeln(fail("assertion failed: " + names.in_text(unparse_node(a, cond))));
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
            locals[name] = int_repr(53, false);
            locals[name].k = Repr::K::num;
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
                MAYBE(step_value, assigned_value(step));
                MAYBE(sr, expr(step_value));
                step_text = " " + sl.text + " = " + to_num(sr);
            }
            if (!pre.empty() || !step_pre.empty()) {
                leave_unless(pre, cond.text);  // 条件は回るたびに調べる
            }
            if (!step_pre.empty()) {
                // 増分の検査は、2 回目からの頭で (continue も通る)。
                auto next = names.of(derived_name("next", loop));
                w.writeln("for (let ", name, " = ", to_num(v), ", ", next, " = false; ; ", next, " = true) {");
                auto sc = w.indent_scope();
                w.writeln("if (", next, ") {");
                {
                    auto in = w.indent_scope();
                    w.write(std::move(step_pre));
                    w.writeln(step_text.substr(1), ";");
                }
                w.writeln("}");
            }
            else {
                w.writeln("for (let ", name, " = ", to_num(v), "; ", pre.empty() ? cond.text : "", ";", step_text, ") {");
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
            w.writeln(fail(msg));
            return {};
        }
        return unexpect_loc_error(s, "{} is not supported as a TypeScript statement yet", kind_text(s.type()));
    }

    // --- codec -------------------------------------------------------------

    // TODO(on-keyday): 以下 3 つは backends/go/main.cpp と同じもの。gen/nast-go-fn が
    // 入った後に backend/ へ上げる。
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

    using Walker = codec::Walker<struct TsCodec>;

    // 本体を 1 つの口に展開する。
    expected<std::string> zero_value(TsPrinter& p, Node<Type> t, std::set<std::uint32_t> open = {});

    struct TsCodec : Walker {
        TsPrinter& p;
        CodeWriter& w;
        Mode mode;
        IndentStack ind;
        // 読む口の Reader の名前 (subrange の中では子の Reader)。
        std::string rd = "r";

        TsCodec(TsPrinter& p, CodeWriter& w, Mode m)
            : Walker(p.a, p.tables), p(p), w(w), mode(m), ind(w) {
            counting = m == Mode::count;
            p.where = [this]() { return where(); };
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

        std::string here() {
            return js_string(where());
        }

        // 負の個数を 0 回の loop にしない。
        void refuse_negative(const Val& n) {
            if (n.r.sign) {
                block(std::format("if (0 > {})", p.to_num(n)), p.fail("the array length is negative"));
            }
        }

        // 読む口: 残りが n バイト以上あること。
        void need(std::string_view n) {
            w.writeln("need(", rd, ", ", n, ", ", here(), ");");
        }

        // 書く口: バッファに n バイトの余地があること。
        void room(std::string_view n) {
            w.writeln("room(w, ", n, ", ", here(), ");");
        }

        // 読む口: n バイトを切り出す (入力を借りる)。
        std::string take_bytes(NodeAny origin, std::string_view n) {
            auto name = p.names.of(derived_name("in", origin));
            need(n);
            w.writeln("const ", name, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", n, ");");
            w.writeln(rd, ".off += ", n, ";");
            Repr r;
            r.k = Repr::K::bytes;
            p.locals[name] = r;
            return name;
        }

        // 書く口: バイト列 (Uint8Array の綴り) を足す。count の口では長さだけ足す。
        void put_bytes(std::string_view bytes) {
            if (mode == Mode::count) {
                w.writeln("c.n += ", bytes, ".length;");
                return;
            }
            w.writeln("{");
            {
                auto s = w.indent_scope();
                auto b = p.names.of(derived_name("bytes", current_field));
                w.writeln("const ", b, " = ", bytes, ";");
                room(b + ".length");
                w.writeln("w.buf.set(", b, ", w.off);");
                w.writeln("w.off += ", b, ".length;");
            }
            w.writeln("}");
        }

        // ここまでに書いた (数えた) バイト数の綴り。
        std::string written() const {
            return mode == Mode::count ? "c.n" : "w.off";
        }

        // 順の指定の位置。実行時に決まる順を読む field のために endian<id> を置く
        // (lowering/endian_variable。値は代入の位置で 1 度だけ評価する)。endian<id> は
        // little なら true。スコープは bind の EndianScope が決めていて、腕の中の指定は
        // その腕の block の中だけに効く。変数もその block に置くので範囲が一致する。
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
            Repr br;
            br.k = Repr::K::bool_;
            p.locals[name] = br;
            w.writeln("const ", name, " = ", v.text, ";");
            return {};
        }

        // ---- Walker の既定の無い口 ----

        // 式の中の present() が、無ければ投げる。
        Node<Expr> float_fits(Node<Expr>, Node<Type>) {
            return nullref;  // floatToInt() / fitsFloat() が投げる
        }

        Node<Expr> member_is_present(Node<Expr>) {
            return nullref;
        }

        expected<void> failing_call(Node<Call>, Node<Expr>) {
            return {};  // 呼ばれた fn が投げる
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
            auto rep = p.repr_of_type(f.ref(a)->type);
            std::string init = rep.k == Repr::K::big ? "0n" : rep.k == Repr::K::bytes ? "new Uint8Array(0)" : "0";
            if (rep.k == Repr::K::bool_) {
                init = "false";
            }
            if (auto arr = strip_wrappers(a, f.ref(a)->type).as_any<ArrayType>()) {
                if (rep.k != Repr::K::bytes) {
                    auto v = p.default_value(f.ref(a)->type);  // 要素まで在る配列
                    init = v ? *v : "[]";
                }
                else if (auto n = const_uint(a, tables, arr.ref(a)->length)) {
                    init = std::format("new Uint8Array({})", *n);
                }
            }
            if (!rep.enum_name.empty()) {
                init = std::format("{} as {}", init, rep.enum_name);
            }
            w.writeln("let ", name, ": ", t ? *t : "number", " = ", init, ";");
            p.locals[name] = rep;
            return builder(f).ref(derived_name("pad", f), f.ref(a)->type);
        }

        // encode で名前の無い field の値。期待値があればそれ、無ければ 0。
        expected<Node<Expr>> preset_target(Node<Field> f) {
            auto ref = temp_target(f);
            if (auto ex = field_args(a, f).expected) {
                MAYBE(v, p.expr(ex));
                auto name = p.names.of(derived_name("pad", f));
                w.writeln(name, " = ", p.convert(v, p.locals[name]), ";");
            }
            return ref;
        }

        // decode: nbytes (式) か fixed (定数) バイトを手元に揃え、その名前を返す。
        expected<Node<Expr>> acquire(Node<Field> f, Node<Expr> nbytes, std::uint64_t fixed) {
            std::string n = std::to_string(fixed);
            if (nbytes) {
                MAYBE(text, p.int_expr(nbytes));
                n = p.names.of(derived_name("n", f));
                w.writeln("const ", n, " = ", p.to_num(text), ";");
            }
            auto name = take_bytes(f, n);
            return builder(f).ref(derived_name("in", f));
        }

        // encode: 書くバイトの置き場所。
        expected<Node<Expr>> declare_out(Node<Field> f, Node<Expr> nbytes, std::uint64_t fixed) {
            auto name = p.names.of(derived_name("out", f));
            std::string n = std::to_string(fixed);
            if (nbytes) {
                MAYBE(text, p.int_expr(nbytes));
                n = p.to_num(text);
            }
            w.writeln("const ", name, " = new Uint8Array(", n, ");");
            Repr r;
            r.k = Repr::K::bytes;
            p.locals[name] = r;
            return builder(f).ref(derived_name("out", f));
        }

        expected<void> flush(Node<Expr> buf, std::size_t from, Node<Expr> count) {
            MAYBE(b, p.expr(buf));
            MAYBE(c, p.int_expr(count));
            auto n = p.to_num(c);
            room(n);
            w.writeln("w.buf.set(", b.text, ".subarray(", std::to_string(from), ", ", std::to_string(from), " + ", n, "), w.off);");
            w.writeln("w.off += ", n, ";");
            return {};
        }

        expected<void> count_bytes(Node<Expr> n) {
            MAYBE(text, p.int_expr(n));
            w.writeln("c.n += ", p.to_num(text), ";");
            return {};
        }

        expected<void> declare_group_buffer(Node<Expr> buf, std::uint64_t max_bytes) {
            MAYBE(b, p.expr(buf));
            w.writeln("const ", b.text, " = new Uint8Array(", std::to_string(max_bytes), ");");
            Repr r;
            r.k = Repr::K::bytes;
            p.locals[b.text] = r;
            return {};
        }

        expected<void> fetch_into(Node<Expr> buf, std::size_t from, std::size_t n) {
            MAYBE(b, p.expr(buf));
            need(std::to_string(n));
            w.writeln(b.text, ".set(", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", std::to_string(n), "), ", std::to_string(from), ");");
            w.writeln(rd, ".off += ", std::to_string(n), ";");
            return {};
        }

        expected<void> allocate(Node<Expr> target, Node<ArrayType> arr, Node<Expr> count) {
            MAYBE(t, p.expr(target));
            MAYBE(n, p.int_expr(count));
            auto rep = p.repr_of_type(arr);
            if (rep.k == Repr::K::bytes) {
                w.writeln(t.text, " = new Uint8Array(", p.to_num(n), ");");
                return {};
            }
            auto elem = p.repr_of_type(arr.ref(a)->element_type);
            MAYBE(et, p.type_name(arr.ref(a)->element_type));
            MAYBE(dv, p.default_value(arr.ref(a)->element_type));
            (void)elem;
            w.writeln(t.text, " = Array.from<unknown, ", et, ">({ length: ", p.to_num(n), " }, () => ", dv, ");");
            return {};
        }

        expected<void> check_count(Node<Expr> target, Node<Expr> count) {
            MAYBE(t, p.expr(target));
            MAYBE(n, p.int_expr(count));
            block(std::format("if ({}.length !== {})", t.text, p.to_num(n)),
                  p.fail("length of " + std::string(name_of(a, current_field)) + " does not match " + p.names.in_text(unparse_node(a, count))));
            return {};
        }

        // 入れ子 format を読む / 書く (本体を直に呼ぶ)。
        expected<void> call_nested(NodeAny origin, std::string_view target, Node<Format> callee, bool define = false) {
            if (auto bits = lowering::bits_without_codec(lc, callee)) {
                return unexpect_loc_error(origin, "{}", lowering::no_codec_message(name_of(a, callee), *bits));
            }
            // 呼ぶ先が state を受け取るなら、自分が受け取ったものをそのまま渡す
            // (Requirements が親へ伝播させてある)。
            std::string states;
            for (auto sv : state_params(tables, callee, decode)) {
                states += ", " + local_name(name_of(a, sv));
            }
            auto name = fn_suffix(type_name_of(name_of(a, callee)));
            switch (mode) {
                case Mode::read:
                    w.writeln(define ? "const " : "", target, " = read", name, "(", rd, states, ");");
                    break;
                case Mode::write:
                    w.writeln("write", name, "(w, ", target, states, ");");
                    break;
                case Mode::count:
                    w.writeln("count", name, "(c, ", target, states, ");");
                    break;
            }
            return {};
        }

        expected<void> nested(Node<Field> f, Node<Expr> target) {
            auto callee = format_of(a, f.ref(a)->type);
            if (!target) {
                MAYBE_VOID(named, p.type_name(f.ref(a)->type));
                if (decode) {
                    auto name = p.names.of(derived_name("pad", f));
                    return call_nested(f, name, callee, true);
                }
                return unexpect_loc_error(f, "unnamed nested format in encode");
            }
            MAYBE(t, p.expr(target));
            return call_nested(f, t.text, callee);
        }

        expected<void> nested_array(Node<Field> f, Node<ArrayType> arr, Node<Expr> target) {
            if (!target) {
                return unexpect_loc_error(f, "unnamed array of formats");
            }
            MAYBE(t, p.expr(target));
            auto len = arr.ref(a)->length;
            auto callee = format_of(a, arr.ref(a)->element_type);
            if (!decode) {
                MAYBE_VOID(r, check_count(target, len));
                auto e = p.names.of(derived_name("e", f));
                w.writeln("for (const ", e, " of ", t.text, ") {");
                {
                    auto s = w.indent_scope();
                    MAYBE_VOID(r2, call_nested(f, e, callee));
                }
                w.writeln("}");
                return {};
            }
            MAYBE(n, p.int_expr(len, "array length"));
            refuse_negative(n);
            // 入力から来た数で先に確保しない。読めた分だけ足す。
            auto i = p.names.of(derived_name("i", f));
            auto e = p.names.of(derived_name("e", f));
            w.writeln(t.text, " = [];");
            w.writeln("for (let ", i, " = 0; ", i, " < ", p.to_num(n), "; ", i, "++) {");
            {
                auto s = w.indent_scope();
                MAYBE_VOID(r, call_nested(f, e, callee, true));
                w.writeln(t.text, ".push(", e, ");");
            }
            w.writeln("}");
            return {};
        }

        // `input = input.subrange(n, at)`: Reader は常に buf の全体を持つので、start から数えた
        // at に子の Reader を作る。外の位置は動かない。
        template <class Inner>
        expected<void> subrange_at(Node<Field> f, Node<Expr> len, Node<Expr> at, Inner&& inner) {
            if (!decode) {
                w.writeln(p.fail("this field is read at an offset and cannot be encoded"));
                return {};
            }
            const bool to_end = static_cast<bool>(strip_paren(a, len).as_any<Range>());
            MAYBE(start, p.int_expr(at, "subrange offset"));
            auto at_name = p.names.of(derived_name("at", f));
            auto nv = p.names.of(derived_name("subLen", f));
            auto sub = p.names.of(derived_name("sub", f));
            auto size = std::format("{}.buf.length - {}.start", rd, rd);
            w.writeln("{");
            ind.enter();
            w.writeln("const ", at_name, " = ", p.to_num(start), ";");
            if (to_end) {
                w.writeln("const ", nv, " = ", size, " - ", at_name, ";");
            }
            else {
                MAYBE(n, p.int_expr(len, "subrange length"));
                w.writeln("const ", nv, " = ", p.to_num(n), ";");
            }
            block(std::format("if ({} < 0 || {} < 0 || {} + {} > {})", at_name, nv, at_name, nv, size),
                  std::format("throw new DecodeError({}, `not enough data: need ${{{}}} bytes at offset ${{{}}}, the input has ${{{}}}`);", here(), nv, at_name, size));
            w.writeln("const ", sub, ": Reader = { buf: ", rd, ".buf, view: ", rd, ".view, off: ", rd, ".start + ", at_name, ", end: ", rd, ".start + ", at_name, " + ", nv, ", start: ", rd, ".start };");
            auto saved = rd;
            rd = sub;
            auto r = inner();
            rd = saved;
            if (!r) {
                return r;
            }
            if (!to_end) {
                block(std::format("if ({}.off !== {}.end)", sub, sub), p.fail("data is left after the field in its subrange"));
            }
            ind.leave();
            w.writeln("}");
            return {};
        }

        // `input = data`: data のバイト列の上に新しい Reader を作る。今の位置は動かない。
        template <class Inner>
        expected<void> bytes_range(Node<Field> f, Node<Expr> data, Inner&& inner) {
            MAYBE(bytes, p.expr(data));
            auto sub = p.names.of(derived_name("sub", f));
            w.writeln("{");
            ind.enter();
            w.writeln("const ", sub, " = reader(", bytes.text, ", 0);");
            auto saved = rd;
            rd = sub;
            auto r = inner();
            rd = saved;
            if (!r) {
                return r;
            }
            block(std::format("if ({}.off !== {}.end)", sub, sub), p.fail("data is left after the field in its subrange"));
            ind.leave();
            w.writeln("}");
            return {};
        }

        void set_mode(Mode m) {
            mode = p.mode = m;
            counting = m == Mode::count;
        }

        // encode: x を別のバイト列に書き、長さの検査が全部済んでから data とその長さに入れる。
        // 数える口では x の長さだけを求め、値は変えない。
        template <class Inner>
        expected<void> make_bytes(const lowering::FromBytes& plan, Inner&& inner) {
            const auto outer = mode;
            auto counter = p.names.of(derived_name("size", plan.field));
            auto made = p.names.of(derived_name("made", plan.field));
            w.writeln("const ", counter, ": Counter = { n: 0 };");
            w.writeln("{");
            {
                auto s = w.indent_scope();
                w.writeln("const c = ", counter, ";");
                set_mode(Mode::count);
                auto r = inner();
                set_mode(outer);
                if (!r) {
                    return r;
                }
            }
            w.writeln("}");
            auto size = counter + ".n";
            auto data_name = std::string(name_of(a, plan.data));
            auto refuse = [&](std::string cond, std::string why) { block("if (" + cond + ")", p.fail(why)); };
            if (plan.fixed) {
                refuse(std::format("{} !== {}", size, *plan.fixed), "the bytes it is written to do not fit the length of " + data_name);
            }
            if (plan.length_expr) {
                MAYBE(n, p.int_expr(plan.length_expr));
                refuse(std::format("{} !== {}", size, p.to_num(n)), std::format("the bytes it is written to do not fit the length of {} ({}), which an encode does not set", data_name, p.names.in_text(unparse_node(a, plan.length_expr))));
            }
            if (plan.length) {
                auto type = strip_wrappers(a, plan.length.ref(a)->type).as_any<IntType>().ref(a);
                auto bits = type->bit_size - (type->is_signed ? 1 : 0);
                if (bits < 53) {
                    refuse(std::format("{} > {}", size, (std::uint64_t(1) << bits) - 1), std::format("the bytes it is written to are longer than {} can hold", name_of(a, plan.length)));
                }
            }
            if (outer == Mode::count) {
                p.made_data[plan.data.id()] = size;
                if (plan.length) {
                    p.made_length[plan.length.id()] = size;
                }
                return {};
            }
            w.writeln("const ", made, " = new Uint8Array(", size, ");");
            w.writeln("{");
            {
                auto s = w.indent_scope();
                w.writeln("const w = writer(", made, ", 0);");
                MAYBE_VOID(r, inner());
            }
            w.writeln("}");
            if (plan.length) {
                MAYBE(n, p.expr(lowering::field_ref(lc, plan.length)));
                auto r = p.repr_of_field(plan.length);
                w.writeln(n.text, " = ", r.k == Repr::K::big ? "BigInt(" + size + ")" : size, ";");
            }
            MAYBE(d, p.expr(lowering::field_ref(lc, plan.data)));
            w.writeln(d.text, " = ", made, ";");
            return {};
        }

        expected<void> count_made(Node<Field> data) {
            w.writeln("c.n += ", p.made_data.at(data.id()), ";");
            return {};
        }

        // `input = input.subrange(n)`: 読む口は n バイトの子の Reader を作り、その中で
        // inner を綴る。書く口 / 数える口は書いた長さが n と合うかを確かめる。
        // at があれば、入力全体の at から読む。
        template <class Inner>
        expected<void> subrange(Node<Field> f, Node<Expr> len, Node<Expr> at, Inner&& inner) {
            if (at) {
                return subrange_at(f, len, at, inner);
            }
            MAYBE(n, p.int_expr(len, "subrange length"));
            w.writeln("{");
            ind.enter();
            if (!decode) {
                auto start = p.names.of(derived_name("start", f));
                w.writeln("const ", start, " = ", written(), ";");
                MAYBE_VOID(r, inner());
                block(std::format("if ({} - {} !== {})", written(), start, p.to_num(n)),
                      p.fail("length of " + std::string(name_of(a, f)) + " does not match " + p.names.in_text(unparse_node(a, len))));
                ind.leave();
                w.writeln("}");
                return {};
            }
            auto nv = p.names.of(derived_name("subLen", f));
            auto sub = p.names.of(derived_name("sub", f));
            w.writeln("const ", nv, " = ", p.to_num(n), ";");
            need(nv);
            w.writeln("const ", sub, ": Reader = { buf: ", rd, ".buf, view: ", rd, ".view, off: ", rd, ".off, end: ", rd, ".off + ", nv, ", start: ", rd, ".start };");
            auto saved = rd;
            rd = sub;
            auto r = inner();
            rd = saved;
            if (!r) {
                return r;
            }
            // 読み残しは失敗。余りを許す形式は、最後に rest :[..]u8 と書いて受ける。
            block(std::format("if ({}.off !== {}.end)", sub, sub), p.fail("data is left after the field in its subrange"));
            w.writeln(rd, ".off += ", nv, ";");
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
            MAYBE(t, p.expr(target));
            if (!decode) {
                MAYBE_VOID(r, check_count(target, len));
            }
            if (p.repr_of_type(arr).k == Repr::K::bytes) {
                if (!decode) {
                    put_bytes(t.text);
                    return {};
                }
                MAYBE(n, p.int_expr(len, "array length"));
                auto n_name = p.names.of(derived_name("n", f, f, depth));
                w.writeln("const ", n_name, " = ", p.to_num(n), ";");
                need(n_name);
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", n_name, ");");
                w.writeln(rd, ".off += ", n_name, ";");
                return {};
            }
            auto e_name = derived_name("e", f, f, depth);
            auto e = p.names.of(e_name);
            auto e_ref = builder(f).ref(e_name, elem_type);
            p.locals[e] = p.repr_of_type(elem_type);
            auto one = [&]() -> expected<void> {
                if (callee) {
                    return call_nested(f, e, callee, decode);
                }
                if (decode) {
                    MAYBE(et, p.type_name(elem_type));
                    std::string init = "[]";
                    if (shape) {
                        MAYBE(zero, p.default_value(elem_type));
                        init = zero;
                    }
                    else if (p.locals[e].k == Repr::K::bytes) {
                        init = "new Uint8Array(0)";
                    }
                    w.writeln("let ", e, ": ", et, " = ", init, ";");
                }
                if (inner) {
                    return array_elements(f, inner, e_ref, depth + 1);
                }
                return scalar(f, *shape, e_ref);
            };
            if (!decode) {
                w.writeln("for (const ", e, " of ", t.text, ") {");
                ind.enter();
                MAYBE_VOID(r, one());
                ind.leave();
                w.writeln("}");
                return {};
            }
            MAYBE(n, p.int_expr(len, "array length"));
            refuse_negative(n);
            // 入力から来た数で先に確保しない。読めた分だけ足す。
            auto i = p.names.of(derived_name("i", f, f, depth));
            w.writeln(t.text, " = [];");
            w.writeln("for (let ", i, " = 0; ", i, " < ", p.to_num(n), "; ", i, "++) {");
            ind.enter();
            MAYBE_VOID(r, one());
            w.writeln(t.text, ".push(", e, ");");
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
            p.locals[elem] = p.repr_of_type(elem_type);
            w.writeln("for (const ", elem, " of ", t.text, ") {");
            ind.enter();
            MAYBE_VOID(r, check_equal(f, builder(f).ref(derived_name("elem", f), elem_type), ex));
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 長さの無い配列で、要素がバイトでないもの (入れ子 format / 整数)。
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
            if (!target) {
                return unexpect_loc_error(f, "unnamed array without length");
            }
            if (auto ex = field_args(a, f).expected; ex && (is_format || inner || lowering::is_whole_array_value(lc, strip_wrappers(a, ex.ref(a)->type)))) {
                return unexpect_loc_error(f, "array without length with arguments");
            }
            MAYBE(t, p.expr(target));
            auto b = builder(f);
            auto e_name = p.names.of(derived_name("e", f));
            auto e_ref = b.ref(derived_name("e", f), elem_type);
            p.locals[e_name] = p.repr_of_type(elem_type);
            auto one = [&]() -> expected<void> {
                if (is_format) {
                    return call_nested(f, e_name, format_of(a, elem_type), decode);
                }
                if (decode) {
                    MAYBE(et, p.type_name(elem_type));
                    auto rep = p.repr_of_type(elem_type);
                    if (inner) {
                        w.writeln("let ", e_name, ": ", et, " = ", rep.k == Repr::K::bytes ? "new Uint8Array(0);" : "[];");
                        return array_elements(f, inner, e_ref, 1);
                    }
                    w.writeln("let ", e_name, ": ", et, " = ", rep.k == Repr::K::big ? "0n" : "0", rep.enum_name.empty() ? "" : " as " + rep.enum_name, ";");
                }
                if (inner) {
                    return array_elements(f, inner, e_ref, 1);
                }
                return scalar(f, *shape, e_ref);
            };
            if (mode == Mode::count && shape) {
                MAYBE_VOID(checked, check_elements(f, arr, target));
                w.writeln("c.n += ", t.text, ".length * ", std::to_string(shape->bytes), ";");
                return {};
            }
            if (!decode) {
                // 印は要素の始まる所だけで比べる (decode と同じ)。byte で比べるので順や中の形に依らない。
                auto mark = checked_terminator(follow);
                auto start = mark ? p.names.of(derived_name("start", f)) : std::string();
                if (mark) {
                    w.writeln("const ", start, shape ? " = w.off;" : ": number[] = [];");
                }
                w.writeln("for (const ", e_name, " of ", t.text, ") {");
                ind.enter();
                if (mark && !shape) {
                    w.writeln(start, ".push(w.off);");
                }
                MAYBE_VOID(r, one());
                ind.leave();
                w.writeln("}");
                if (mark) {
                    auto at = p.names.of(derived_name("at", f));
                    w.writeln(shape ? std::format("for (let {} = {}; {} < w.off; {} += {}) {{", at, start, at, at, shape->bytes)
                                    : std::format("for (const {} of {}) {{", at, start));
                    ind.enter();
                    block(std::format("if (markAt(w, {}, {}))", at, js_bytes(*mark)), p.fail(terminator_error));
                    ind.leave();
                    w.writeln("}");
                }
                return {};
            }
            // 何も読まない要素があると配列が終わらない。
            auto element = [&]() -> expected<void> {
                if (element_progress != lowering::Progress::maybe) {
                    return one();
                }
                auto before = p.names.of(derived_name("before", f));
                w.writeln("const ", before, " = ", rd, ".off;");
                MAYBE_VOID(r, one());
                block(std::format("if ({}.off === {})", rd, before), p.fail("an element takes no bytes, so the array never ends"));
                return {};
            };
            auto loop = [&](std::string_view cond) -> expected<void> {
                w.writeln(t.text, " = [];");
                w.writeln("while (", cond, ") {");
                ind.enter();
                MAYBE_VOID(r, element());
                w.writeln(t.text, ".push(", e_name, ");");
                ind.leave();
                w.writeln("}");
                return {};
            };
            if (follow.kind == Kind::end) {
                return loop(std::format("{}.off < {}.end", rd, rd));
            }
            if (follow.kind == Kind::fixed && follow.eventual == Kind::end && follow.tail_bits && *follow.tail_bits % 8 == 0) {
                auto tail = tail_text(f, follow);
                MAYBE_VOID(r, loop(std::format("{}.end - {}.off > {}", rd, rd, tail)));
                if (run_tails.contains(f.id())) {  // 要素の途中が後ろの並びに食い込んだ
                    block(std::format("if ({}.end - {}.off !== {})", rd, rd, tail), std::format("throw new DecodeError({}, \"not enough data\");", here()));
                }
                return {};
            }
            if (follow.kind == Kind::constant && follow.next) {
                // 要素の前ごとに次のバイト列を (読み進めずに) 終端と比べ、同じなら
                // 止まる。終端そのものは後ろの field が読む。
                auto term = lowering::literal_bytes(lc, follow.next.ref(a)->type);
                if (!term || term->empty()) {
                    return unexpect_loc_error(f, "terminator is not a byte string");
                }
                auto n = std::to_string(term->size());
                auto term_name = p.names.of(derived_name("term", f));
                w.writeln("const ", term_name, " = ", js_bytes(*term), ";");
                w.writeln(t.text, " = [];");
                w.writeln("while (true) {");
                ind.enter();
                need(n);
                block(std::format("if (sameBytes({}.buf.subarray({}.off, {}.off + {}), {}))", rd, rd, rd, n, term_name), "break;");
                MAYBE_VOID(r, element());
                w.writeln(t.text, ".push(", e_name, ");");
                ind.leave();
                w.writeln("}");
                return {};
            }
            return unexpect_loc_error(f, "array without length followed by a variable-width field");
        }

        // 後ろの field の長さの和を求め、その変数を返す。残りの入力より長ければ失敗。
        expected<std::string> sum_tail(Node<Field> f, const lowering::FieldFollow& follow) {
            auto tail = p.names.of(derived_name("tail", f));
            w.writeln("let ", tail, " = ", std::to_string(*follow.tail_bits / 8), ";");
            for (auto& t : follow.tail_lengths) {
                MAYBE(count, p.int_expr(t.count, "array length"));
                refuse_negative(count);
                w.writeln(tail, " += ", t.element_bytes == 1 ? p.to_num(count) : std::format("({}) * {}", p.to_num(count), t.element_bytes), ";");
            }
            need(tail);
            return tail;
        }

        // 入力の末尾に続く r.expected の長さを数え、r.fixed_bytes を足した値の変数を返す。
        expected<std::string> scan_run(Node<Field> f, const lowering::TrailingRepeat& r) {
            auto n = std::to_string(r.shape.bytes);
            auto run = p.names.of(derived_name("run", f));
            auto item = p.names.of(derived_name("item", f));
            auto rep = p.repr_of_type(r.element);
            Repr raw;
            raw.k = r.shape.bytes == 8 ? Repr::K::big : Repr::K::num;
            raw.bits = r.shape.bytes * 8;
            raw.sign = r.shape.is_signed;
            if (r.shape.bytes == 8) {
                rep = raw;  // number で持てない値もあるので、bigint のまま比べる
            }
            p.locals[item] = rep;
            w.writeln("let ", run, " = 0;");
            w.writeln("while (", rd, ".end - ", rd, ".off - ", run, " >= ", n, ") {");
            ind.enter();
            auto get = std::format("{}.view.get{}{}{}({}.end - {} - {}{})", rd, r.shape.bytes == 8 ? "Big" : "", r.shape.is_signed ? "Int" : "Uint", r.shape.bytes * 8,
                                   rd, run, n, r.shape.bytes == 1 ? "" : ", " + little_arg(r.shape.order, false));
            w.writeln("const ", item, " = ", p.convert(Val{get, raw}, rep), ";");
            auto b = builder(r.run);
            MAYBE(same, p.expr(b.bin(BinaryOp::equal, b.ref(derived_name("item", f), r.element), r.expected, b.bool_type())));
            block(std::format("if (!({}))", same.text), "break;");
            w.writeln(run, " += ", n, ";");
            ind.leave();
            w.writeln("}");
            auto tail = p.names.of(derived_name("tail", f));
            w.writeln("const ", tail, " = ", run, " + ", std::to_string(r.fixed_bytes), ";");
            return tail;
        }

        // `input = input.map(f, g)`: src の i 番目を fn(b, i) に替えた新しい Uint8Array を作り、その名前を返す。
        // i はその field の先頭から数える。
        expected<std::string> map_into(Node<Field> f, Node<Expr> fn, const std::string& src) {
            auto i = p.names.of(derived_name("i", f));
            auto mapped = p.names.of(derived_name("mapped", f));
            auto mc = lowering::byte_map_call(lc, fn);
            p.replaced[mc.byte.id()] = Val{src + "[" + i + "]", p.int_repr(8, false)};
            p.replaced[mc.index.id()] = Val{i, p.int_repr(32, false)};
            MAYBE(called, p.call(mc.call));
            w.writeln("const ", mapped, " = new Uint8Array(", src, ".length);");
            block(std::format("for (let {} = 0; {} < {}.length; {}++)", i, i, src, i), mapped + "[" + i + "] = " + p.to_num(called) + ";");
            return mapped;
        }

        expected<void> unmap_bytes(Node<Field> f, const lowering::ByteMap& m, const std::string& t, const std::string& raw) {
            MAYBE(mapped, map_into(f, m.decode, raw));
            w.writeln(t, " = ", mapped, ";");
            return {};
        }

        expected<void> put_mapped(Node<Field> f, const lowering::ByteMap& m, const std::string& t) {
            if (!m.encode) {
                w.writeln(p.fail("field " + std::string(name_of(a, f)) + " has no function of encode in input.map"));
                return {};
            }
            if (mode == Mode::count) {
                put_bytes(t);  // 1 バイトずつ替えても長さは変わらない
                return {};
            }
            MAYBE(mapped, map_into(f, m.encode, t));
            put_bytes(mapped);
            return {};
        }

        // 長さの無いバイト列。どこまで読むかは後ろに何が来るか (follow) で決まる。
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
                return put_mapped(f, *map, t.text);
            }
            MAYBE_VOID(done, bytes_until_end(f, arr, target, follow));
            if (map) {
                MAYBE(t, p.expr(target));
                auto raw = p.names.of(derived_name("raw", f));
                w.writeln("const ", raw, " = ", t.text, ";");
                MAYBE_VOID(r, unmap_bytes(f, *map, t.text, raw));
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
                        w.writeln("const ", start, " = w.off;");
                    }
                    put_bytes(t.text);
                    if (mark) {
                        block(std::format("if (hasMark(w, {}, {}))", start, js_bytes(*mark)), p.fail(terminator_error));
                    }
                }
                return {};
            }
            if (!target) {
                return unexpect_loc_error(f, "unnamed array without length");
            }
            MAYBE(t, p.expr(target));
            if (follow.kind == Kind::end) {
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".end);");
                w.writeln(rd, ".off = ", rd, ".end;");
                return {};
            }
            if (follow.kind == Kind::fixed && follow.eventual == Kind::end && follow.tail_bits && *follow.tail_bits % 8 == 0) {
                auto n = p.names.of(derived_name("n", f));
                w.writeln("const ", n, " = ", rd, ".end - ", rd, ".off - ", tail_text(f, follow), ";");
                need(n);
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", n, ");");
                w.writeln(rd, ".off += ", n, ";");
                return {};
            }
            if (follow.kind == Kind::constant && follow.next) {
                auto term = lowering::literal_bytes(lc, follow.next.ref(a)->type);
                if (!term || term->empty()) {
                    return unexpect_loc_error(f, "terminator is not a byte string");
                }
                // 終端の手前まで切り出す。終端そのものは後ろの field が読んで比べる。
                auto n = p.names.of(derived_name("n", f));
                w.writeln("const ", n, " = findBytes(", rd, ", ", js_bytes(*term), ");");
                block(std::format("if ({} < 0)", n), std::format("throw new DecodeError({}, \"terminator not found\");", here()));
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", n, ");");
                w.writeln(rd, ".off += ", n, ";");
                return {};
            }
            return unexpect_loc_error(f, "array without length followed by a variable-width field");
        }

        // 今の位置 (公開の関数を呼んだ時点が 0)。
        std::string position() const {
            switch (mode) {
                case Mode::read:
                    return std::format("({}.off - {}.start)", rd, rd);
                case Mode::write:
                    return "(w.off - w.start)";
                case Mode::count:
                    return "c.n";
            }
            return "0";
        }

        // `input.peek = true`: 読んだ後、位置を元に戻す (lowering/peek)。
        expected<void> peeked(Node<Field> f, std::size_t, auto&& read) {
            auto at = p.names.of(derived_name("peekOff", f));
            w.writeln("const ", at, " = ", rd, ".off;");
            auto r = read();
            w.writeln(rd, ".off = ", at, ";");
            return r;
        }

        // `input.align`: 次の境界までの padding を読む / 書く。field は読んだ padding の
        // バイト列 (長さは位置で決まる)。書くときは field の先頭から padding の長さだけ
        // 書き、足りない分は 0 で埋める (呼ぶ側は padding の長さを知らなくてよい)。
        // 長い分は黙って捨てずに失敗する (ADR 0051)。
        expected<void> align_padding(Node<Field> f, std::uint64_t unit) {
            auto pad = p.names.of(derived_name("pad", f));
            w.writeln("const ", pad, " = (", std::to_string(unit), " - ", position(), " % ", std::to_string(unit), ") % ", std::to_string(unit), ";");
            bool named = !name_of(a, f).empty();
            if (named && (mode == Mode::count || mode == Mode::write)) {
                MAYBE(t, p.expr(lowering::field_ref(lc, f)));
                block("if (" + t.text + ".length > " + pad + ")", p.fail("length of " + std::string(name_of(a, f)) + " is longer than the padding"));
            }
            if (mode == Mode::count) {
                w.writeln("c.n += ", pad, ";");
                return {};
            }
            if (mode == Mode::write) {
                room(pad);
                w.writeln("w.buf.fill(0, w.off, w.off + ", pad, ");");
                if (named) {
                    MAYBE(t, p.expr(lowering::field_ref(lc, f)));
                    w.writeln("w.buf.set(", t.text, ", w.off);");
                }
                w.writeln("w.off += ", pad, ";");
                return {};
            }
            need(pad);
            if (named) {
                MAYBE(t, p.expr(lowering::field_ref(lc, f)));
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", pad, ");");
            }
            w.writeln(rd, ".off += ", pad, ";");
            return {};
        }

        // 文字列の期待値。読んで比べる / そのまま書く。
        expected<void> literal_field(Node<Field> f, const std::string& bytes, Node<Expr> target) {
            auto lit = js_bytes(bytes);
            if (!decode) {
                // 全部 0 は「入れていない」(ADR 0093)
                if (target && !no_literal_check && !bytes.empty()) {
                    MAYBE(t, p.expr(target));
                    block(std::format("if (!sameBytes({}, {}) && {}.some((b) => b !== 0))", t.text, lit, t.text),
                          p.fail("expected " + unparse_node(a, f.ref(a)->type)));
                }
                if (mode == Mode::count) {
                    w.writeln("c.n += ", std::to_string(bytes.size()), ";");
                    return {};
                }
                put_bytes(lit);
                return {};
            }
            auto src = take_bytes(f, std::to_string(bytes.size()));
            block(std::format("if (!sameBytes({}, {}))", src, lit),
                  std::format("throw new DecodeError({}, {});", here(), js_string("expected " + unparse_node(a, f.ref(a)->type))));
            if (target && !name_of(a, f).empty()) {
                MAYBE(t, p.expr(target));
                w.writeln(t.text, " = ", src, ";");
            }
            return {};
        }

        expected<void> branch_arm(Node<Expr> cond, bool first) {
            if (!first) {
                ind.leave();
            }
            if (cond) {
                MAYBE(c, p.expr(cond));
                w.writeln(first ? "if (" : "} else if (", c.text, ") {");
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

        // 腕に入った所。decode は `$kind` を残し、encode は値の腕が条件の選んだ腕と同じで
        // あることを確かめる。
        expected<void> enter(const ArmEntry& e) {
            if (decode) {
                if (!e.key.empty()) {
                    w.writeln("(v as { ", e.key, ": string | null }).", e.key, " = ", e.label, ";");
                }
                return {};
            }
            if (e.fails) {
                w.writeln(p.fail("no value can be encoded here: this case of the branch always fails"));
                return {};
            }
            if (!e.key.empty()) {
                auto got = e.nested ? std::format("(v as {{ {}?: string | null }}).{}", e.key, e.key) : "v." + e.key;
                w.writeln("checkKind(", got, ", ", e.label, ", ", here(), ", ", js_string(e.key), ");");
                used_check_kind();
            }
            auto text_of = [&](Node<Field> f) {
                auto n = name_of(a, f);
                auto* pl = p.place_of(f);
                return pl && pl->in_arm ? std::format("(v as {{ {}?: {} }}).{}", field_name(n), pl->type, field_name(n))
                                        : "v." + field_name(n);
            };
            for (auto f : e.required) {
                block(std::format("if ({} === undefined)", text_of(f)), p.fail(std::format("{} is missing, but the other fields say that it is present", name_of(a, f))));
            }
            for (auto f : e.absent) {
                block(std::format("if ({} !== undefined)", text_of(f)), p.fail(std::format("{} is set, but the other fields say that it is absent", name_of(a, f))));
            }
            return {};
        }

        void used_check_kind() {
            if (p.used_check_kind) {
                *p.used_check_kind = true;
            }
        }

        expected<void> arm_begin(Node<Body> body) {
            if (p.unions) {
                if (auto it = p.unions->arms.find(body.id()); it != p.unions->arms.end()) {
                    return enter(it->second);
                }
            }
            return {};
        }

        // 分岐の中の field に代入する所。値が選ばれた腕の物でなければ、その腕の field を空の値で置く。
        expected<void> arm_ensure(Node<Body> body) {
            auto it = p.unions ? p.unions->arms.find(body.id()) : std::map<std::uint32_t, ArmEntry>::const_iterator{};
            if (!p.unions || it == p.unions->arms.end()) {
                return {};  // 腕に分けていない field
            }
            auto& e = it->second;
            if (e.fails) {
                return unexpect_loc_error(body, "a store to a case that has no value");
            }
            std::string values;
            auto add = [&](std::string_view name, std::string_view value) {
                values += std::format("{}{}: {}", values.empty() ? "" : ", ", name, value);
            };
            if (!e.key.empty()) {
                add(e.key, e.label);
            }
            for (auto f : e.key.empty() ? e.required : e.fields) {
                auto* pl = p.place_of(f);
                MAYBE(zero, zero_value(p, pl ? pl->type_node : f.ref(a)->type));
                add(field_name(name_of(a, f)), zero);
            }
            for (auto& k : e.keys) {
                add(k, "null");
            }
            if (values.empty()) {
                return {};
            }
            auto missing = e.key.empty() ? std::format("v.{} === undefined", field_name(name_of(a, e.required.front())))
                                         : std::format("(v as {{ {}?: string | null }}).{} !== {}", e.key, e.key, e.label);
            block(std::format("if ({})", missing), std::format("Object.assign(v, {{ {} }});", values));
            return {};
        }

        void store_absent(Node<Field> f) {
            w.writeln(p.fail(std::format("{} is not present", name_of(a, f))));
        }

        expected<void> no_arm(Node<ConditionalExpr> branch) {
            if (p.unions) {
                if (auto it = p.unions->no_arm.find(branch.id()); it != p.unions->no_arm.end() && (!decode || !it->second.key.empty())) {
                    MAYBE_VOID(r, branch_arm(nullref, false));
                    return enter(it->second);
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
                    // input.get(u8) は引数なしと同じ 1 バイト
                }
                else if (!st || !st.ref(a)->base.as_any<Format>()) {
                    return unexpect_loc_error(call, "input.get takes numbers and enums of whole bytes, and formats");
                }
                else {
                    fmt_type = t;
                }
            }
            Repr rep;
            if (fmt_type) {
                MAYBE_VOID(r, call_nested(call, name, format_of(a, fmt_type), true));
            }
            else {
                need("1");
                w.writeln("const ", name, " = ", rd, ".buf[", rd, ".off++];");
                rep = p.int_repr(8, false);
            }
            p.locals[name] = rep;
            p.replaced[call.id()] = Val{name, rep};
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
                return call_nested(call, text.text, format_of(a, t));
            }
            if (text.r.is_int() && text.r.bits > 8) {
                return unexpect_loc_error(call, "output.put of a {}-bit integer (only numbers and enums of whole bytes, and formats)", text.r.bits);
            }
            if (mode == Mode::count) {
                w.writeln("c.n += 1;");
                return {};
            }
            room("1");
            w.writeln("w.buf[w.off++] = ", p.to_num(text), ";");
            return {};
        }

        expected<void> append_element(Node<Expr> base, Node<Expr> value) {
            p.assigning = true;
            auto base_text = p.expr(base);
            p.assigning = false;
            MAYBE(b, std::move(base_text));
            MAYBE(v, p.expr(value));
            if (b.r.k == Repr::K::bytes) {
                w.writeln(b.text, " = appendByte(", b.text, ", ", p.to_num(v), ");");
                return {};
            }
            auto elem = p.repr_of_type(strip_wrappers(a, base.ref(a)->type).as_any<ArrayType>() ? strip_wrappers(a, base.ref(a)->type).as_any<ArrayType>().ref(a)->element_type : Node<Type>{});
            w.writeln(b.text, ".push(", p.convert(v, elem), ");");
            return {};
        }

        expected<void> loop_begin(Node<Expr> cond) {
            if (cond) {
                MAYBE(c, p.expr(cond));
                w.writeln("while (", c.text, ") {");
            }
            else {
                w.writeln("for (;;) {");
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
            MAYBE(n, p.int_expr(r->value));
            auto rep = n.r;
            if (rep.k == Repr::K::lit) {
                rep = p.int_repr(64, false);
            }
            if (rep.k == Repr::K::big) {
                p.locals[name] = rep;
                w.writeln("for (let ", name, " = 0n; ", name, " < ", p.to_big(n), "; ", name, "++) {");
            }
            else {
                rep.k = Repr::K::num;
                p.locals[name] = rep;
                w.writeln("for (let ", name, " = 0; ", name, " < ", p.to_num(n), "; ", name, "++) {");
            }
            ind.enter();
            return {};
        }

        expected<void> loop_end() {
            ind.leave();
            w.writeln("}");
            return {};
        }

        // 途中の return の前に、まだ読んでいない field を埋める (UnreadFields)。
        std::function<expected<void>(CodeWriter&, Node<Statement>)> fill_unread;

        expected<void> flow(Node<Statement> s) {
            if (s.as_any<Break>()) {
                w.writeln("break;");
            }
            else if (s.as_any<Continue>()) {
                w.writeln("continue;");
            }
            else {
                if (s.as_any<Return>().ref(a)->expr) {
                    return unexpect_loc_error(s, "return with a value in encode / decode");
                }
                if (mode == Mode::read && fill_unread) {
                    auto r = fill_unread(w, s);
                    if (!r) {
                        return r;
                    }
                }
                w.writeln(mode == Mode::read ? "return v;" : "return;");
            }
            return {};
        }

        // ---- Walker の既定のある口: DataView で書けるものだけ上書き ----

        static bool native_width(std::size_t bytes) {
            return bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8;
        }

        static std::string little_arg(Endian e, bool native) {
            if (native) {
                return "nativeLittle";
            }
            return e == Endian::little ? "true" : "false";
        }

        // DataView の get / set の名前 (Uint16、BigInt64、Float32 ...)。
        static std::string view_kind(const lowering::ScalarShape& s) {
            auto bits = s.bytes * 8;
            if (s.kind == lowering::ScalarShape::Kind::float_ && bits != 16) {
                return std::format("Float{}", bits);
            }
            if (bits == 64) {
                return s.is_signed ? "BigInt64" : "BigUint64";
            }
            return std::format("{}{}", s.is_signed ? "Int" : "Uint", bits);
        }

        // 検査の文言に出す名前。output.put(xs[i]) の f は名前を持たないので、xs の方を出す。
        std::string_view checked_name(Node<Field> f) {
            auto name = name_of(a, f);
            return name.empty() && current_field ? name_of(a, current_field) : name;
        }

        // number / bigint は幅を持たないので、どの整数も確かめる。number なら整数であることも。
        expected<void> width_check(Node<Field> f, Node<Expr> target, std::size_t depth, std::size_t bits, bool is_signed) {
            auto type = strip_wrappers(a, f.ref(a)->type);
            for (std::size_t i = 0; i < depth; i++) {
                if (p.repr_of_type(type).k == Repr::K::bytes) {
                    if (i + 1 == depth) {
                        return {};  // Uint8Array は u8 の値しか持てない
                    }
                }
                type = strip_wrappers(a, type.as_any<ArrayType>().ref(a)->element_type);
            }
            bool element = depth > 0;
            while (auto arr = type.as_any<ArrayType>()) {  // target が要素 1 つ (群の中の format の配列)
                type = strip_wrappers(a, arr.ref(a)->element_type);
                element = true;
            }
            bool big = (element ? p.repr_of_type(type) : p.repr_of_field(f)).k == Repr::K::big;
            MAYBE(v, p.expr(target));
            auto text = v.text;
            for (std::size_t i = 0; i < depth; i++) {
                auto elem = p.names.of(derived_name("elem", f, f, i));
                w.writeln("for (const ", elem, " of ", text, ") {");
                ind.enter();
                text = elem;
            }
            auto value_bits = bits - is_signed;
            auto end = value_bits >= 64 ? std::string("18446744073709551616") : std::to_string(std::uint64_t(1) << value_bits);
            if (big) {
                end += "n";
            }
            auto cond = std::format("{} >= {} && {} < {}", text, is_signed ? "-" + end : std::string(big ? "0n" : "0"), text, end);
            if (!big) {
                cond = std::format("Number.isInteger({}) && {}", text, cond);
            }
            block(std::format("if (!({}))", cond), p.fail(std::format("{} does not fit in {}{}", checked_name(f), is_signed ? "i" : "u", bits)));
            for (std::size_t i = 0; i < depth; i++) {
                ind.leave();
                w.writeln("}");
            }
            return {};
        }

        // number は f64 なので、f32 / f16 では無限大に丸まる有限の値を断る。
        expected<void> float_width_check(Node<Field> f, Node<Expr> target, std::size_t depth, std::size_t bits) {
            if (bits == 64) {
                return {};
            }
            MAYBE(v, p.expr(target));
            auto text = v.text;
            for (std::size_t i = 0; i < depth; i++) {
                auto elem = p.names.of(derived_name("elem", f, f, i));
                w.writeln("for (const ", elem, " of ", text, ") {");
                ind.enter();
                text = elem;
            }
            block(std::format("if (Number.isFinite({}) && {})", text, bits == 16 ? std::format("Math.abs({}) >= 65520", text) : std::format("!Number.isFinite(Math.fround({}))", text)),
                  p.fail(std::format("{} does not fit in f{}", checked_name(f), bits)));
            for (std::size_t i = 0; i < depth; i++) {
                ind.leave();
                w.writeln("}");
            }
            return {};
        }

        expected<void> check_equal(Node<Field> f, Node<Expr> target, Node<Expr> ex) {
            auto b = builder(f);
            return p.stmt(w, b.assert_(b.bin(BinaryOp::equal, target, ex, b.bool_type())));
        }

        expected<void> scalar(Node<Field> f, const lowering::ScalarShape& s, Node<Expr> target) {
            std::string dynamic;  // 実行時に決まる順の変数 (endian<id>)
            if (s.dynamic_order) {
                if (auto* var = tables.table<LoweredEndianVariable>().get(s.dynamic_order)) {
                    dynamic = p.names.of(ident_text(a, var->name));
                }
            }
            bool order_known = s.order != Endian::unspec || s.native_order || !dynamic.empty();
            if (!native_width(s.bytes) || !order_known) {
                return Walker::scalar(f, s, target);  // lowering の文の形
            }
            auto kind = view_kind(s);
            auto little = dynamic.empty() ? little_arg(s.order, s.native_order) : dynamic;
            auto n = std::to_string(s.bytes);
            auto ex = field_args(a, f).expected;
            bool is_float = s.kind == lowering::ScalarShape::Kind::float_;
            bool is_f16 = is_float && s.bytes == 2;
            if (is_f16 && p.used_f16) {
                *p.used_f16 = true;
            }
            Repr raw;
            if (is_float) {
                raw.k = Repr::K::other;
            }
            else {
                raw.k = s.bytes == 8 ? Repr::K::big : Repr::K::num;
                raw.bits = s.bytes * 8;
                raw.sign = s.is_signed;
            }
            if (decode) {
                need(n);
                std::string get = s.bytes == 1 ? std::format("{}.view.get{}({}.off)", rd, kind, rd)
                                               : std::format("{}.view.get{}({}.off, {})", rd, kind, rd, little);
                MAYBE(t, p.expr(target));
                auto want = p.repr_of(target);
                if (is_f16) {
                    get = "f16FromBits(" + get + ")";  // DataView の getFloat16 は新しい engine だけ
                }
                if (is_float) {
                    w.writeln(t.text, " = ", get, ";");
                }
                else {
                    w.writeln(t.text, " = ", p.convert(Val{get, raw}, want), ";");
                }
                w.writeln(rd, ".off += ", n, ";");
                if (ex) {
                    MAYBE_VOID(r, check_equal(f, target, ex));
                }
                return {};
            }
            if (target && ex) {
                MAYBE_VOID(r, check_equal(f, target, ex));
            }
            if (mode == Mode::count) {
                w.writeln("c.n += ", n, ";");
                return {};
            }
            Node<Expr> v = target ? target : ex;
            std::string text = s.bytes == 8 && !is_float ? "0n" : "0";
            if (v) {
                MAYBE(val, p.expr(v));
                if (is_float) {
                    text = is_f16 ? "f16ToBits(" + val.text + ")" : val.text;
                }
                else if (s.bytes == 8) {
                    text = p.to_big(val);
                }
                else {
                    text = p.to_num(val);
                }
            }
            room(n);
            if (s.bytes == 1) {
                w.writeln("w.view.set", kind, "(w.off, ", text, ");");
            }
            else {
                w.writeln("w.view.set", kind, "(w.off, ", text, ", ", little, ");");
            }
            w.writeln("w.off += ", n, ";");
            return {};
        }

        // 配列は長さを型に持たない。decode は入れ物を作り、encode は長さを確かめる
        // (短い配列の足りない要素は undefined で、黙って 0 を書いてしまう)。
        expected<void> prepare_bit_array(Node<Field> f, const lowering::FixedArray& array, Node<Expr> target) {
            if (name_of(a, f).empty()) {
                return {};  // temp_target が空の配列で作っている
            }
            auto count = builder(f).lit(array.count);
            if (decode) {
                auto elem = strip_wrappers(a, array.type.ref(a)->element_type);
                if (elem.as_any<ArrayType>() || elem.as_any<StructType>()) {  // 要素はこの後 prepare_bits_of が作る
                    MAYBE(t, p.expr(target));
                    w.writeln(t.text, " = new Array(", std::to_string(array.count), ");");
                    return {};
                }
                return allocate(target, array.type, count);
            }
            return check_count(target, count);
        }

        expected<void> prepare_nested_bits(Node<Type> of, Node<Expr> target) {
            MAYBE(t, p.expr(target));
            MAYBE(type, p.type_name(of));
            w.writeln(t.text, " = {} as ", type, ";");
            return {};
        }

        // 平らなビット群: 群を 1 つの整数として読み、shift と mask で切り出す。
        // 32 ビット以下は number、それより広い群は bigint で組む。
        expected<void> flat_group(const lowering::BitGroup& g) {
            const char* why = nullptr;
            auto shape = lowering::bit_group_shape(lc, g, &why);
            if (!shape) {
                return unexpect_loc_error(g.fields.front(), "{}", lowering::bit_refusal_message(why));
            }
            if (!native_width(shape->bytes) || shape->follows_byte_order) {
                return Walker::flat_group(g);  // lowering の文の形 (bit 順が決まらなければ IsLittleEndian で分ける)
            }
            for (auto f : g.fields) {
                if (!name_of(a, f).empty()) {
                    MAYBE_VOID(r, prepare_bits(f, lowering::field_ref(lc, f)));
                }
            }
            auto first = g.fields.front();
            auto little = little_arg(shape->byte_order, false);
            bool big = shape->bytes == 8;
            auto kind = big ? std::string("BigUint64") : std::format("Uint{}", shape->bytes * 8);
            auto vname = p.names.of(derived_name("bits", first));
            auto lit = [&](std::uint64_t x) { return big ? std::format("{}n", x) : std::to_string(x); };
            auto n = std::to_string(shape->bytes);
            if (decode) {
                need(n);
                w.writeln("const ", vname, " = ", rd, ".view.get", kind, "(", rd, ".off", shape->bytes == 1 ? "" : std::string(", ") + little, ");");
                w.writeln(rd, ".off += ", n, ";");
                for (auto& m : shape->members) {
                    auto part = big ? std::format("(({} >> {}n) & {}n)", vname, m.shift, m.mask)
                                    : std::format("(({} >>> {}) & {})", vname, m.shift, m.mask);
                    Repr pr;
                    pr.k = big ? Repr::K::big : Repr::K::num;
                    pr.bits = m.bits;
                    std::string value = part;
                    if (m.is_signed) {
                        auto sign = lowering::sign_bit(m.bits);
                        value = big ? std::format("BigInt.asIntN({}, ({} ^ {}) - {})", m.bits, part, lit(sign), lit(sign))
                                    : TsPrinter::norm(std::format("({} ^ {}) - {}", part, sign, sign), m.bits, true);
                        pr.sign = true;
                    }
                    Val pv{value, pr};
                    if (name_of(a, m.field).empty()) {
                        if (m.expected) {
                            MAYBE(e, p.expr(m.expected));
                            auto cmp = big ? std::format("{} !== {}", value, p.to_big(e)) : std::format("{} !== {}", value, p.to_num(e));
                            block(std::format("if ({})", cmp), p.fail("assertion failed: " + p.names.in_text(unparse_node(a, m.expected))));
                        }
                        continue;
                    }
                    auto target = member_ref(m);
                    MAYBE(t, p.expr(target));
                    w.writeln(t.text, " = ", p.convert(pv, p.repr_of(target)), ";");
                    if (m.expected) {
                        MAYBE_VOID(r, check_equal(m.field, target, m.expected));
                    }
                }
                return {};
            }
            if (mode != Mode::count) {
                w.writeln("let ", vname, " = ", big ? "0n" : "0", ";");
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
                    continue;
                }
                MAYBE(text, p.expr(value));
                if (big) {
                    w.writeln(vname, " |= (BigInt.asUintN(64, ", p.to_big(text), ") & ", std::to_string(m.mask), "n) << ", std::to_string(m.shift), "n;");
                }
                else {
                    w.writeln(vname, " |= (", p.to_num(text), " & ", std::to_string(m.mask), ") << ", std::to_string(m.shift), ";");
                }
            }
            if (mode == Mode::count) {
                w.writeln("c.n += ", n, ";");
                return {};
            }
            room(n);
            if (shape->bytes == 1) {
                w.writeln("w.view.set", kind, "(w.off, ", vname, ");");
            }
            else {
                w.writeln("w.view.set", kind, "(w.off, ", big ? vname : vname + " >>> 0", ", ", little, ");");
            }
            w.writeln("w.off += ", n, ";");
            return {};
        }

        // 要素が固定長の配列なら、要素ごとの長さも確かめる (内側の全部の段)。
        expected<void> check_inner_lengths(Node<Field> f, Node<Type> elem, const std::string& outer, std::size_t depth) {
            auto inner = elem.as_any<ArrayType>();
            auto len = inner ? inner.ref(a)->length : Node<Expr>{};
            auto n = len && !len.as_any<Range>() ? const_uint(a, tables, len) : std::nullopt;
            if (!n) {
                return {};
            }
            auto e = p.names.of(derived_name("e", f, f, depth ? std::optional(depth) : std::nullopt));
            w.writeln("for (const ", e, " of ", outer, ") {");
            {
                auto sc = w.indent_scope();
                block(std::format("if ({}.length !== {})", e, *n), p.fail(std::format("each element of {} must have {} elements", name_of(a, f), *n)));
                MAYBE_VOID(r, check_inner_lengths(f, strip_wrappers(a, inner.ref(a)->element_type), e, depth + 1));
            }
            w.writeln("}");
            return {};
        }

        // u8 の配列は Uint8Array のまま切り出す (入力を借りる) / 足す。それ以外は lowering の文の形。
        expected<void> array(Node<Field> f, Node<ArrayType> arr) {
            if (by_element(arr)) {
                return Walker::array(f, arr);
            }
            auto it = strip_wrappers(a, arr.ref(a)->element_type).as_any<IntType>();
            auto len = arr.ref(a)->length;
            auto args = field_args(a, f);
            bool bytes = it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed;
            if (!bytes || args.positional || named_args(f) || !len || len.as_any<Range>() || name_of(a, f).empty()) {
                // 定数の長さの配列は、Walker の既定 (要素ごとの代入) の前に入れ物を作る
                // (Go の固定長配列と違い、TS の配列は値として最初から在るわけではない)。
                auto elem = strip_wrappers(a, arr.ref(a)->element_type);
                bool is_format = elem.as_any<StructType>() && elem.as_any<StructType>().ref(a)->base.as_any<Format>();
                if (decode && len && !len.as_any<Range>() && !is_format && !name_of(a, f).empty()) {
                    if (auto n = const_uint(a, tables, len)) {
                        MAYBE_VOID(r, allocate(lowering::field_ref(lc, f), arr, builder(f).lit(*n)));
                    }
                }
                if (!decode && !name_of(a, f).empty()) {
                    // TS の配列は長さを型に持たない。短い配列は undefined を 0 として黙って
                    // 書き、長い配列は余りを黙って捨ててしまうので、長さを先に確かめる
                    // (実行時に決まる長さと format の配列は、それぞれの口が確かめる)。
                    auto target = lowering::field_ref(lc, f);
                    if (!is_format && len && !len.as_any<Range>()) {
                        if (auto n = const_uint(a, tables, len)) {
                            MAYBE_VOID(r, check_count(target, builder(f).lit(*n)));
                        }
                    }
                    MAYBE(t, p.expr(target));
                    MAYBE_VOID(r, check_inner_lengths(f, elem, t.text, 0));
                }
                return Walker::array(f, arr);
            }
            auto target = lowering::field_ref(lc, f);
            MAYBE(t, p.expr(target));
            MAYBE(nv, p.int_expr(len, "array length"));
            auto n = p.to_num(nv);
            if (auto m = lowering::byte_map(lc, f)) {
                if (decode) {
                    auto name = p.names.of(derived_name("n", f));
                    auto raw = p.names.of(derived_name("raw", f));
                    w.writeln("const ", name, " = ", n, ";");
                    need(name);
                    w.writeln("const ", raw, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", name, ");");
                    w.writeln(rd, ".off += ", name, ";");
                    return unmap_bytes(f, *m, t.text, raw);
                }
                if (m->encode) {
                    MAYBE_VOID(r, check_count(target, len));
                }
                return put_mapped(f, *m, t.text);
            }
            if (decode) {
                auto name = p.names.of(derived_name("n", f));
                w.writeln("const ", name, " = ", n, ";");
                need(name);
                w.writeln(t.text, " = ", rd, ".buf.subarray(", rd, ".off, ", rd, ".off + ", name, ");");
                w.writeln(rd, ".off += ", name, ";");
                return {};
            }
            MAYBE_VOID(r, check_count(target, len));
            put_bytes(t.text);
            return {};
        }
    };

    // 公開する型の形。分岐の腕の field をどこに置くかは lowering/union_shape の分け方で
    // 決まる: 平ら → 普通の member、在るか無いか → `x?: T`、腕ごと → `$kind` の union。
    struct Member {
        std::string name;
        std::string type;
        bool optional = false;
        bool big = false;  // 平らにした整数で、腕によって number と bigint に分かれる物
        Node<Type> type_node;
        std::vector<Node<Field>> leaves;  // この member になる field (平らなら腕の数だけ)
    };
    struct Variant;
    struct Shape {
        std::vector<Member> members;
        std::vector<Variant> variants;
        std::vector<std::pair<std::uint32_t, ArmEntry>> arms;     // 腕の body の id
        std::vector<std::pair<std::uint32_t, ArmEntry>> no_arms;  // 分岐の id
        std::vector<Node<Field>> failing;                         // 必ず失敗する腕の field
    };
    struct VariantArm {
        std::string label;  // 綴り (null か文字列)
        Shape shape;
    };
    struct Variant {
        std::string key;
        Node<ConditionalExpr> branch;
        std::vector<VariantArm> arms;
    };

    // f(member, 腕の中か)
    void each_member(const Shape& s, const std::function<void(const Member&, bool)>& f, bool in_arm = false) {
        for (auto& m : s.members) {
            f(m, in_arm);
        }
        for (auto& v : s.variants) {
            for (auto& arm : v.arms) {
                each_member(arm.shape, f, true);
            }
        }
    }

    // `$kind` の名前。2 つ目からは分岐の対象の名前を付ける。公開の名前を決めるのはここだけ。
    std::string kind_key(lowering::Context& lc, Node<ConditionalExpr> branch, bool first) {
        return first ? "$kind" : "$kind_" + sanitize(lowering::union_subject(lc, branch));
    }

    // 2 つの腕の同名 field を、TS で 1 つの member にできるか。整数どうしは幅が違っても
    // できる (encode が腕の幅に入ることを確かめる)。
    bool same_member_type(TsPrinter& g, Node<Type> l, Node<Type> r) {
        auto& a = g.a;
        l = strip_wrappers(a, l);
        r = strip_wrappers(a, r);
        if (l.as_any<IntType>() && r.as_any<IntType>()) {
            return true;
        }
        for (;;) {
            auto la = l.as_any<ArrayType>();
            auto ra = r.as_any<ArrayType>();
            if (!la || !ra) {
                break;
            }
            l = strip_wrappers(a, la.ref(a)->element_type);
            r = strip_wrappers(a, ra.ref(a)->element_type);
        }
        auto li = l.as_any<IntType>();
        auto ri = r.as_any<IntType>();
        if (li && ri) {
            return li.ref(a)->bit_size == ri.ref(a)->bit_size && li.ref(a)->is_signed == ri.ref(a)->is_signed;
        }
        auto lt = g.type_name(l);
        auto rt = g.type_name(r);
        return lt && rt && *lt == *rt && l.type() == r.type();
    }

    bool has_tagged(lowering::Context& lc, const lowering::UnionInfo& info, const lowering::SameType& same) {
        return info.shape == lowering::UnionShape::tagged || std::ranges::any_of(info.arms, [&](auto& arm) {
                   return !arm.fails && std::ranges::any_of(arm.nested, [&](auto n) {
                              return has_tagged(lc, lowering::classify_union(lc, n, same), same);
                          });
               });
    }

    expected<Shape> body_shape(TsPrinter& g, Node<Body> b, std::set<std::string>& keys, const std::string& outer_key);

    expected<void> branch_shape(TsPrinter& g, Node<ConditionalExpr> c, std::set<std::string>& keys, const std::string& outer_key, Shape& out) {
        const bool nested = !outer_key.empty();
        auto& a = g.a;
        if (lowering::is_trial_match(a, c)) {
            return unexpect_loc_error(c, "a match with several default cases is not supported yet");
        }
        lowering::SameType same = [&](Node<Field> l, Node<Field> r) { return same_member_type(g, l.ref(a)->type, r.ref(a)->type); };
        auto info = lowering::classify_union(g.lc, c, same);
        for (auto& arm : info.arms) {
            if (!arm.fails) {
                continue;
            }
            bool any = false;
            visit_all(a, arm.block, [&](NodeAny n) {
                if (n.as_any<Format>() || n.as_any<Function>()) {
                    return false;
                }
                if (auto f = n.as_any<Field>(); f && is_layout_field(a, f) && !name_of(a, f).empty()) {
                    out.failing.push_back(f);
                    any = true;
                }
                return true;
            });
            if (any) {
                out.arms.emplace_back(arm.block.ref(a)->body.id(), ArmEntry{.fails = true});
            }
        }
        if (info.shape == lowering::UnionShape::none) {
            return {};
        }
        bool tagged = has_tagged(g.lc, info, same);
        Variant variant{.branch = c};
        if (tagged) {
            variant.key = kind_key(g.lc, c, keys.empty());
            if (keys.contains(variant.key) && !outer_key.empty()) {
                // 腕の中でもう一度同じ対象を見る分岐。外側の名前につなげる。
                variant.key = outer_key + "_" + sanitize(lowering::union_subject(g.lc, c));
            }
            if (!keys.insert(variant.key).second) {
                return unexpect_loc_error(c, "two branches of this format would both use the name {}", variant.key);
            }
        }
        std::vector<Shape> shapes;
        std::set<std::string> labels;
        // 別々の腕の中の分岐は同時に 1 つの値に入らないので、同じ名前を使ってよい。
        const auto outer_keys = keys;
        for (auto& arm : info.arms) {
            if (arm.fails) {
                continue;
            }
            auto arm_keys = outer_keys;
            MAYBE(sub, body_shape(g, arm.block.ref(a)->body, arm_keys, tagged ? variant.key : outer_key));
            keys.insert(arm_keys.begin(), arm_keys.end());
            if (tagged) {
                if (!labels.insert(arm.label).second) {
                    return unexpect_loc_error(arm.block, "two cases of this branch have the same name {}, so a value cannot say which one it is", js_string(arm.label));
                }
                ArmEntry e{.key = variant.key, .label = js_string(arm.label), .nested = nested};
                for (auto& m : sub.members) {
                    if (!m.optional) {
                        e.fields.push_back(m.leaves.front());
                    }
                }
                for (auto& v : sub.variants) {
                    e.keys.push_back(v.key);
                }
                out.arms.emplace_back(arm.block.ref(a)->body.id(), std::move(e));
                variant.arms.push_back(VariantArm{js_string(arm.label), std::move(sub)});
            }
            else {
                shapes.push_back(std::move(sub));
            }
        }
        if (tagged) {
            if (info.fallthrough) {
                out.no_arms.emplace_back(c.id(), ArmEntry{.key = variant.key, .nested = nested});
                variant.arms.push_back(VariantArm{"null", {}});
            }
            out.variants.push_back(std::move(variant));
            return {};
        }
        // 平ら / 在るか無いか: 腕の member を合わせる。
        std::vector<Member> merged;
        for (auto& s : shapes) {
            for (auto& m : s.members) {
                auto it = std::ranges::find(merged, m.name, &Member::name);
                if (it == merged.end()) {
                    merged.push_back(m);
                    continue;
                }
                if (it->type != m.type) {
                    it->big = true;  // same_member_type が認めた整数どうし
                    it->type = "bigint";
                }
                it->big = it->big || m.big;
                it->leaves.insert(it->leaves.end(), m.leaves.begin(), m.leaves.end());
            }
            std::ranges::move(s.arms, std::back_inserter(out.arms));
            std::ranges::move(s.no_arms, std::back_inserter(out.no_arms));
            std::ranges::move(s.failing, std::back_inserter(out.failing));
        }
        if (info.shape == lowering::UnionShape::optional) {
            std::vector<Node<Field>> all;
            for (auto& m : merged) {
                all.push_back(m.leaves.front());
            }
            for (std::size_t i = 0, k = 0; i < info.arms.size(); i++) {
                if (info.arms[i].fails) {
                    continue;
                }
                ArmEntry e;
                for (auto& m : shapes[k].members) {
                    if (!m.optional) {
                        e.required.push_back(m.leaves.front());
                    }
                }
                if (shapes[k].members.empty()) {
                    e.absent = all;
                }
                out.arms.emplace_back(info.arms[i].block.ref(a)->body.id(), std::move(e));
                k++;
            }
            if (info.fallthrough) {
                out.no_arms.emplace_back(c.id(), ArmEntry{.absent = all});
            }
            for (auto& m : merged) {
                m.optional = true;
            }
        }
        std::ranges::move(merged, std::back_inserter(out.members));
        return {};
    }

    expected<Shape> body_shape(TsPrinter& g, Node<Body> b, std::set<std::string>& keys, const std::string& outer_key) {
        auto& a = g.a;
        Shape out;
        for (auto& s : b.ref(a)->statements) {
            if (auto f = s.as_any<Field>()) {
                if (!is_layout_field(a, f) || strip_wrappers(a, f.ref(a)->type).as_any<StructUnionType>()) {
                    continue;
                }
                auto name = std::string(name_of(a, f));
                if (name.empty()) {
                    continue;
                }
                MAYBE(t, g.type_name(f.ref(a)->type));
                out.members.push_back(Member{.name = name, .type = t, .type_node = f.ref(a)->type, .leaves = {f}});
                continue;
            }
            if (auto c = s.as_any<ConditionalExpr>()) {
                MAYBE_VOID(r, branch_shape(g, c, keys, outer_key, out));
            }
        }
        return out;
    }

    // 1 つの値の中で名前が重ならないこと。別々の分岐の腕も、同時に 1 つの値に入りうる。
    expected<std::set<std::string>> check_names(TsPrinter& g, const Shape& s) {
        std::set<std::string> all;
        for (auto& m : s.members) {
            if (!all.insert(m.name).second) {
                return unexpect_loc_error(m.leaves.front(), "field {} is declared twice", m.name);
            }
        }
        for (auto& v : s.variants) {
            std::set<std::string> here;
            for (auto& arm : v.arms) {
                MAYBE(inner, check_names(g, arm.shape));
                here.insert(inner.begin(), inner.end());
            }
            for (auto& n : here) {
                if (!all.insert(n).second) {
                    return unexpect_loc_error(v.branch, "field {} is declared both inside and outside this branch", n);
                }
            }
        }
        return all;
    }

    expected<Shape> value_shape(TsPrinter& g, Node<Body> b) {
        std::set<std::string> keys;
        MAYBE(s, body_shape(g, b, keys, {}));
        MAYBE(names, check_names(g, s));
        (void)names;
        return std::move(s);
    }

    // 分岐の中の field の置き場所と、腕に入った所で確かめる物を表に入れる。
    void place_fields(TsPrinter& g, const Shape& s, UnionTables& out) {
        auto& a = g.a;
        each_member(s, [&](const Member& m, bool in_arm) {
            if (!in_arm && !m.optional && m.leaves.size() == 1) {
                return;  // 分岐の外の field
            }
            for (auto f : m.leaves) {
                Place p{.in_arm = in_arm, .optional = m.optional, .repr = g.repr_of_type(f.ref(a)->type), .type = m.type, .type_node = f.ref(a)->type};
                if (m.big) {
                    p.repr.k = Repr::K::big;
                }
                out.places[f.id()] = std::move(p);
            }
        });
        auto put = [](auto& from, auto& to) {
            for (auto& [id, e] : from) {
                to[id] = e;
            }
        };
        std::function<void(const Shape&)> entries = [&](const Shape& x) {
            put(x.arms, out.arms);
            put(x.no_arms, out.no_arm);
            for (auto f : x.failing) {
                if (auto t = g.type_name(f.ref(a)->type)) {
                    out.places[f.id()] = Place{.fails = true, .repr = g.repr_of_type(f.ref(a)->type), .type = *t, .type_node = f.ref(a)->type};
                }
            }
            for (auto& v : x.variants) {
                for (auto& arm : v.arms) {
                    entries(arm.shape);
                }
            }
        };
        entries(s);
    }

    // 分岐の外から同じ名前で読む field (binder が合成した UnionType の field) の置き場所。
    void place_merged(TsPrinter& g, UnionTables& out) {
        auto& a = g.a;
        std::vector<Node<Field>> merged;
        each_node<Field>(a, [&](Node<Field> f) {
            if (f.ref(a)->type.as_any<UnionType>()) {
                merged.push_back(f);
            }
        });
        for (auto f : merged) {
            std::vector<const Place*> found;
            std::vector<Node<UnionType>> stack{f.ref(a)->type.as_any<UnionType>()};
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
                    else if (auto it = out.places.find(cf.id()); it != out.places.end() && !it->second.fails) {
                        found.push_back(&it->second);
                    }
                }
            }
            if (found.empty()) {
                continue;
            }
            auto p = *found.front();
            bool same = true;
            for (auto* q : found) {
                if (q->repr.is_int() && p.repr.is_int()) {
                    p.mixed = p.mixed || q->repr.k != p.repr.k;
                    if (q->repr.bits > p.repr.bits) {
                        p.repr.bits = q->repr.bits;
                        p.type_node = q->type_node;
                    }
                    p.repr.sign = p.repr.sign || q->repr.sign;
                    if (q->repr.enum_name != p.repr.enum_name) {
                        p.repr.enum_name.clear();
                    }
                }
                else {
                    same = same && q->type == p.type && q->repr.k == p.repr.k;
                }
            }
            if (!same) {
                continue;  // 腕によって別の物。1 つの式としては読めない (使う所が断る)
            }
            if (p.mixed) {
                p.repr.k = Repr::K::big;
                p.type = "number | bigint";
            }
            p.outside = true;
            out.places[f.id()] = std::move(p);
        }
    }

    // `export interface X { ... }`。腕ごとの分岐があれば `export type X = { ... } & ( | ... );`。
    void write_members(CodeWriter& w, const Shape& s) {
        for (auto& m : s.members) {
            w.writeln(field_name(m.name), m.optional ? "?: " : ": ", m.type, ";");
        }
    }

    void write_variants(CodeWriter& w, const Shape& s) {
        for (std::size_t i = 0; i < s.variants.size(); i++) {
            auto& v = s.variants[i];
            w.writeln(i ? ") & (" : "} & (");
            {
                auto in = w.indent_scope();
                for (auto& arm : v.arms) {
                    w.writeln("| {");
                    {
                        auto in2 = w.indent_scope();
                        w.writeln(v.key, ": ", arm.label, ";");
                        write_members(w, arm.shape);
                    }
                    if (arm.shape.variants.empty()) {
                        w.writeln("}");
                    }
                    else {
                        write_variants(w, arm.shape);
                        w.writeln(")");
                    }
                }
            }
        }
    }

    void write_type(CodeWriter& w, std::string_view name, const Shape& s) {
        w.writeln(s.variants.empty() ? "export interface " : "export type ", name, s.variants.empty() ? " {" : " = {");
        {
            auto in = w.indent_scope();
            write_members(w, s);
        }
        if (s.variants.empty()) {
            w.writeln("}");
            return;
        }
        write_variants(w, s);
        w.writeln(");");
    }

    // 使ったときだけ出す補助。
    struct Helpers {
        bool to_number = false;
        bool safe_int = false;
        bool present = false;
        bool f16 = false;
        bool float_to_int = false;
        bool int_to_f32 = false;
        bool narrow = false;
        std::set<std::string> float_bits;
        bool native_float_cast = false;  // 印でなく設定
        bool check_kind = false;
        UnionTables unions;
    };

    struct Emitted {
        CodeWriter w;
        std::set<std::string> uses;
        std::set<std::string> fns;  // 呼んだ fn (TS の名前)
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
            static const std::set<std::string> builtin = {"number", "bigint", "boolean", "Uint8Array"};
            if (!cur.empty() && !builtin.contains(cur)) {
                out.insert(cur);
            }
            cur.clear();
        }
    }

    // format の本体の途中の return (fn の中は見ない)。
    std::vector<Node<Return>> early_returns(Arena& a, NodeAny n) {
        std::vector<Node<Return>> out;
        std::function<void(NodeAny)> walk = [&](NodeAny x) {
            if (!x || x.as_any<Function>() || x.as_any<Type>() || x.as_any<Format>()) {
                return;
            }
            if (auto r = x.as_any<Return>()) {
                out.push_back(r);
            }
            traverse(a, x, walk);
        };
        walk(n);
        return out;
    }

    bool is_after(Arena& a, NodeAny x, NodeAny y) {
        return x.ref(a).loc().pos.begin > y.ref(a).loc().pos.begin;
    }

    bool contains(Arena& a, NodeAny outer, NodeAny inner) {
        bool found = false;
        visit_all(a, outer, [&](NodeAny x) { found = found || x.id() == inner.id(); });
        return found;
    }

    // 途中の return より後ろの分岐は、どの腕にも入らないことがある。
    void allow_unread(Arena& a, Shape& s, const std::vector<Node<Return>>& returns) {
        for (auto& v : s.variants) {
            bool skipped = std::ranges::any_of(returns, [&](auto r) { return is_after(a, v.branch, r) && !contains(a, v.branch, r); });
            if (skipped && std::ranges::none_of(v.arms, [](auto& arm) { return arm.label == "null"; })) {
                v.arms.push_back(VariantArm{"null", {}});
            }
            for (auto& arm : v.arms) {
                allow_unread(a, arm.shape, returns);
            }
        }
    }

    // t の 0 にあたる値。default_value と違い、format の値も作る (Go の zero value と同じ物)。
    expected<std::string> zero_value(TsPrinter& p, Node<Type> t, std::set<std::uint32_t> open) {
        auto& a = p.a;
        t = strip_wrappers(a, t);
        if (auto arr = t.as_any<ArrayType>()) {
            auto elem = strip_wrappers(a, arr.ref(a)->element_type);
            auto len = arr.ref(a)->length;
            auto n = len && !len.as_any<Range>() ? const_uint(a, p.tables, len) : std::nullopt;
            if (n && elem.as_any<StructType>()) {
                MAYBE(e, zero_value(p, elem, open));
                return std::format("Array.from({{ length: {} }}, () => ({}))", *n, e);
            }
        }
        auto st = t.as_any<StructType>();
        auto f = st ? st.ref(a)->base.as_any<Format>() : Node<Format>{};
        if (!f) {
            return p.default_value(t);
        }
        if (!open.insert(f.id()).second) {
            return unexpect_loc_error(t, "no default value for {}, which holds itself, in TypeScript", name_of(a, f));
        }
        MAYBE(shape, value_shape(p, f.ref(a)->body));
        std::string text;
        for (auto& m : shape.members) {
            if (!m.optional) {
                MAYBE(v, zero_value(p, m.type_node, open));
                text += std::format("{}{}: {}", text.empty() ? "" : ", ", field_name(m.name), v);
            }
        }
        for (auto& v : shape.variants) {
            text += std::format("{}{}: null", text.empty() ? "" : ", ", v.key);
        }
        text = text.empty() ? "{}" : "{ " + text + " }";
        return shape.variants.empty() ? text : std::format("({} as unknown as {})", text, type_name_of(name_of(a, f)));
    }

    // ret で終わる時に、まだ読んでいない field と分岐を埋める。型はどれも在ると言うので、
    // undefined のままだと、使う所で落ちるか黙って NaN になる。scope は s の field を探す所。
    expected<void> fill_unread(TsPrinter& p, CodeWriter& w, const Shape& s, NodeAny scope, Node<Statement> ret, bool in_arm = false) {
        auto& a = p.a;
        for (auto& m : s.members) {
            bool unread = std::ranges::any_of(m.leaves, [&](auto f) { return is_after(a, f, ret) && contains(a, scope, f); });
            if (m.optional || !unread) {
                continue;
            }
            MAYBE(v, zero_value(p, m.type_node));
            auto name = field_name(m.name);
            w.writeln(in_arm ? std::format("(v as {{ {}: {} }}).{}", name, m.type, name) : "v." + name, " ??= ", v, ";");
        }
        for (auto& v : s.variants) {
            if (contains(a, v.branch, ret)) {
                for (auto& blk : v.branch.ref(a)->blocks) {
                    if (!contains(a, blk, ret)) {
                        continue;
                    }
                    for (auto& arm : v.arms) {
                        auto r = fill_unread(p, w, arm.shape, blk, ret, true);
                        if (!r) {
                            return r;
                        }
                    }
                }
            }
            else if (is_after(a, v.branch, ret) && contains(a, scope, v.branch)) {
                w.writeln("(v as { ", v.key, ": string | null }).", v.key, " = null;");
            }
        }
        return {};
    }

    expected<Emitted> emit_format(Arena& a, SideTables& tables, Node<Format> fmt, const TsConfig& conf, Helpers& used, const LocalNames::Set& globals, bool no_range_check, bool no_peek_check, bool no_terminator_check, bool no_literal_check) {
        TsPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint, .used_to_number = &used.to_number, .used_safe_int = &used.safe_int, .used_present = &used.present, .used_f16 = &used.f16, .used_float_to_int = &used.float_to_int, .used_int_to_f32 = &used.int_to_f32, .used_narrow = &used.narrow, .used_float_bits = &used.float_bits, .native_float_cast = used.native_float_cast, .used_check_kind = &used.check_kind, .unions = &used.unions, .self_format = fmt};
        auto* state = tables.table<FormatState>().get(fmt);
        Node<Function> custom_decode = state && state->decode_kind == FormatKind::custom ? state->decode_custom : nullref;
        Node<Function> custom_encode = state && state->encode_kind == FormatKind::custom ? state->encode_custom : nullref;
        if ((state && state->decode_kind == FormatKind::custom && !custom_decode) ||
            (state && state->encode_kind == FormatKind::custom && !custom_encode)) {
            return unexpect_loc_error(fmt, "custom encode / decode without its function");
        }
        // encode は値を変えない (backend/function.hpp)。
        if (custom_encode) {
            MAYBE_VOID(ce, check_custom_encode(a, tables, custom_encode));
        }
        // state 変数 (Requirements が伝播させたもの) は本体の引数で受け、公開の関数は
        // 新しい state を作って渡す (nast2go の *Impl と同じ形)。
        auto dec_states = state_params(tables, fmt, true);
        auto enc_states = state_params(tables, fmt, false);
        std::string dec_params, enc_params, dec_args, enc_args, dec_fresh, enc_fresh;
        for (auto [v, params, args, fresh] : {std::tuple{&dec_states, &dec_params, &dec_args, &dec_fresh},
                                              std::tuple{&enc_states, &enc_params, &enc_args, &enc_fresh}}) {
            for (auto sv : *v) {
                MAYBE(t, p.type_name(sv.ref(a)->type));
                auto n = local_name(name_of(a, sv));
                *params += std::format(", {}: {}", n, t);
                *args += ", " + n;
                *fresh += std::format("const {} = new{}();\n", n, t);
            }
        }
        auto split = [](const std::string& lines) {
            std::vector<std::string> out;
            std::size_t pos = 0;
            while (pos < lines.size()) {
                auto e = lines.find('\n', pos);
                out.push_back(lines.substr(pos, e - pos));
                pos = e + 1;
            }
            return out;
        };
        auto name = type_name_of(name_of(a, fmt));
        auto fn = fn_suffix(name);
        MAYBE(shape, value_shape(p, fmt.ref(a)->body));
        allow_unread(a, shape, early_returns(a, fmt.ref(a)->body));

        if (auto bits = lowering::bits_without_codec(p.lc, fmt)) {
            auto why = lowering::no_codec_message(name, *bits);
            Emitted out{.note = why + "; only its type is generated"};
            out.w.writeln("// ", why, ".");
            out.w.writeln("// The format that holds it reads and writes its fields.");
            write_type(out.w, name, shape);
            each_member(shape, [&](const Member& m, bool) { names_in(m.type, out.uses); });
            return out;
        }

        auto expand = [&](Mode mode) -> expected<CodeWriter> {
            CodeWriter w;
            bool decode = mode == Mode::read;
            auto custom = decode ? custom_decode : custom_encode;
            p.names.begin(globals, custom ? custom.ref(a)->body : fmt.ref(a)->body);
            for (auto sv : decode ? dec_states : enc_states) {
                p.names.reserve(name_of(a, sv));
            }
            p.locals.clear();
            p.replaced.clear();
            p.made_data.clear();
            p.made_length.clear();
            p.mode = mode;
            TsCodec g{p, w, mode};
            p.stream_position = [&g] { return g.position(); };
            struct Leave {
                TsPrinter& p;
                ~Leave() {
                    p.stream_position = {};
                }
            } leave{p};
            g.no_range_check = no_range_check;
            g.no_peek_check = no_peek_check;
            g.no_terminator_check = no_terminator_check;
            g.no_literal_check = no_literal_check;
            if (!custom) {
                g.fill_unread = [&](CodeWriter& out, Node<Statement> ret) { return fill_unread(p, out, shape, fmt.ref(a)->body, ret); };
            }
            if (custom) {
                MAYBE_VOID(r, g.run_custom(custom, decode));
            }
            else {
                MAYBE_VOID(r, g.run(fmt, decode));
            }
            p.where = nullptr;
            return w;
        };
        MAYBE(read, expand(Mode::read));
        MAYBE(write, expand(Mode::write));
        MAYBE(count, expand(Mode::count));

        CodeWriter w;
        write_type(w, name, shape);
        bool dec_terminal = ends_terminal(a, custom_decode ? custom_decode.ref(a)->body : fmt.ref(a)->body);
        bool enc_terminal = ends_terminal(a, custom_encode ? custom_encode.ref(a)->body : fmt.ref(a)->body);
        auto func = [&](std::string_view sig, CodeWriter&& b, std::initializer_list<std::string_view> head, std::string_view tail) {
            w.writeln();
            w.writeln("function ", sig, " {");
            {
                auto s = w.indent_scope();
                for (auto h : head) {
                    w.writeln(h);
                }
                w.write(std::move(b));
                if (!tail.empty()) {
                    w.writeln(tail);
                }
            }
            w.writeln("}");
        };
        // 手で書いた decode は、配列に要素を足していき、代入しない field があってもよい。
        std::string init = "{}";
        if (custom_decode) {
            std::string fields;
            for (auto& m : shape.members) {
                if (!m.optional) {
                    MAYBE(dv, zero_value(p, m.type_node));
                    fields += std::format("{}{}: {}", fields.empty() ? "" : ", ", field_name(m.name), dv);
                }
            }
            for (auto& v : shape.variants) {
                fields += std::format("{}{}: null", fields.empty() ? "" : ", ", v.key);
            }
            init = fields.empty() ? init : "{ " + fields + " }";
        }
        func(std::format("read{}(r: Reader{}): {}", fn, dec_params, name), std::move(read), {std::format("const v = {} as {};", init, name)}, dec_terminal ? "" : "return v;");
        func(std::format("write{}(w: Writer, v: {}{}): void", fn, name, enc_params), std::move(write), {}, "");
        func(std::format("count{}(c: Counter, v: {}{}): void", fn, name, enc_params), std::move(count), {}, "");
        (void)enc_terminal;

        auto pub = [&](std::string_view sig, std::vector<std::string> lines) {
            w.writeln();
            w.writeln("export function ", sig, " {");
            {
                auto s = w.indent_scope();
                for (auto& l : lines) {
                    w.writeln(l);
                }
            }
            w.writeln("}");
        };
        auto with = [&](const std::string& fresh, std::vector<std::string> lines) {
            auto out = split(fresh);
            out.insert(out.end(), lines.begin(), lines.end());
            return out;
        };
        auto q = js_string(name);
        pub(std::format("decode{}(buf: Uint8Array, offset = 0): {{ value: {}; offset: number }}", fn, name),
            with(dec_fresh, {"const r = reader(buf, offset);", std::format("const value = read{}(r{});", fn, dec_args), "return { value, offset: r.off };"}));
        pub(std::format("decode{}Exact(buf: Uint8Array): {}", fn, name),
            with(dec_fresh, {"const r = reader(buf, 0);", std::format("const value = read{}(r{});", fn, dec_args),
             "if (r.off !== buf.length) {", std::format("    throw new DecodeError({}, `${{buf.length - r.off}} bytes left over`);", q), "}", "return value;"}));
        pub(std::format("encodedSize{}(v: {}): number", fn, name),
            with(enc_fresh, {"const c: Counter = { n: 0 };", std::format("count{}(c, v{});", fn, enc_args), "return c.n;"}));
        pub(std::format("encode{}(v: {}): Uint8Array", fn, name),
            with(enc_fresh, {std::format("const buf = new Uint8Array(encodedSize{}(v));", fn), "const w = writer(buf, 0);", std::format("write{}(w, v{});", fn, enc_args),
             "if (w.off !== buf.length) {", std::format("    throw new EncodeError({}, `wrote ${{w.off}} bytes but counted ${{buf.length}}`);", q), "}", "return buf;"}));
        pub(std::format("encode{}Into(v: {}, buf: Uint8Array, offset: number): number", fn, name),
            with(enc_fresh, {"const w = writer(buf, offset);", std::format("write{}(w, v{});", fn, enc_args), "return w.off;"}));
        if (conf.unictest_compat) {
            pub(std::format("{}_decode(io: {{ view: DataView; offset: number }}): {}", name, name),
                {"const buf = new Uint8Array(io.view.buffer, io.view.byteOffset, io.view.byteLength);",
                 std::format("const r = decode{}(buf, io.offset);", fn), "io.offset = r.offset;", "return r.value;"});
            pub(std::format("{}_encode(io: {{ view: DataView; offset: number }}, v: {}): void", name, name),
                {"const buf = new Uint8Array(io.view.buffer, io.view.byteOffset, io.view.byteLength);",
                 std::format("io.offset = encode{}Into(v, buf, io.offset);", fn)});
        }

        Emitted out{.w = std::move(w), .fns = p.called};
        out.note = join_notes(lowering::word_format_note(p.lc, fmt), lowering::offset_field_note(p.lc, fmt));
        each_member(shape, [&](const Member& m, bool) { names_in(m.type, out.uses); });
        // state の型も使う (飛ばされた state を受け取る format は一緒に落とす)
        for (auto* v : {&dec_states, &enc_states}) {
            for (auto sv : *v) {
                if (auto t = p.type_name(sv.ref(a)->type)) {
                    names_in(*t, out.uses);
                }
            }
        }
        return out;
    }

    // トップレベルの fn を TS の function にする。読み書きの無い fn だけ
    // (backend/function.hpp の check_plain_function)。
    // owner があれば、その format のメソッド。export しない function `X_name(v: X, ...)`
    // (案 A)。値を読むだけのもの (check_method)。
    expected<Emitted> emit_function(Arena& a, SideTables& tables, Node<Function> fn, const TsConfig& conf, Helpers& used, const LocalNames::Set& globals, Node<Format> owner = {}) {
        TsPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint, .used_to_number = &used.to_number, .used_safe_int = &used.safe_int, .used_present = &used.present, .used_f16 = &used.f16, .used_float_to_int = &used.float_to_int, .used_int_to_f32 = &used.int_to_f32, .used_narrow = &used.narrow, .used_float_bits = &used.float_bits, .native_float_cast = used.native_float_cast, .used_check_kind = &used.check_kind, .unions = &used.unions};
        auto name = owner ? method_name(a, tables, fn, owner) : fn_name(a, fn);
        p.where = [name] { return name; };
        std::string params;
        Emitted out;
        if (owner) {
            MAYBE_VOID(ok, check_method(a, tables, fn));
            p.self_format = owner;
            auto t = type_name_of(name_of(a, owner));
            params = "v: " + t;
            out.uses.insert(t);
        }
        else {
            MAYBE_VOID(ok, check_plain_function(a, tables, fn));
        }
        auto r = fn.ref(a);
        p.names.begin(globals, r->body);
        for (auto& prm : r->parameters) {
            p.names.reserve(name_of(a, prm));
            MAYBE(t, p.type_name(prm.ref(a)->type));
            auto pn = local_name(name_of(a, prm));
            auto rep = p.repr_of_type(prm.ref(a)->type);
            rep.enum_name.clear();  // 値は number / bigint のまま比べる
            p.locals[pn] = rep;
            params += (params.empty() ? "" : ", ") + pn + ": " + t;
            names_in(t, out.uses);
        }
        p.in_function = true;
        auto why = codec::why_fails(a, tables, fn, used.native_float_cast);
        p.fn_safe = codec::safe_reads(a, tables, fn);
        if (why) {
            p.fn_where = p.names.of(derived_name("where", fn));
            p.fn_kind = p.names.of(derived_name("kind", fn));
            params += std::format("{}{}: string, {}: typeof DecodeError | typeof EncodeError", params.empty() ? "" : ", ", p.fn_where, p.fn_kind);
        }
        std::string ret = "void";
        if (auto rt = result_type(a, fn)) {
            MAYBE(t, p.type_name(rt));
            ret = t;
            p.fn_return = rt;
            p.fn_bool = static_cast<bool>(strip_wrappers(a, rt).as_any<BoolType>());
            names_in(t, out.uses);
            if (!returns_on_all_paths(a, tables, r->body)) {
                return unexpect_loc_error(fn, "fn {} may end without returning a value", name_of(a, fn));
            }
        }
        CodeWriter body;
        MAYBE_VOID(b, p.body(body, r->body));
        if (why) {
            out.w.writeln("// It can fail: ", *why, ".");
            out.note = codec::failing_fn_note(a, tables, fn, used.native_float_cast);
        }
        out.w.writeln("function ", name, "(", params, "): ", ret, " {");
        {
            auto sc = out.w.indent_scope();
            out.w.write(std::move(body));
        }
        out.w.writeln("}");
        out.fns = p.called;
        if (owner) {
            out.fns.erase(name);  // 自分を呼ぶ再帰
        }
        return out;
    }

    expected<CodeWriter> emit_enum(Arena& a, SideTables& tables, Node<Enum> en, const TsConfig& conf) {
        TsPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint};
        auto r = en.ref(a);
        bool big = false;
        if (r->base_type) {
            big = p.repr_of_type(r->base_type).k == Repr::K::big;
        }
        auto name = type_name_of(name_of(a, en));
        CodeWriter w;
        w.writeln("export const ", name, " = {");
        {
            auto s = w.indent_scope();
            for (auto& m : r->members) {
                auto v = const_int(a, tables, m.ref(a)->value);
                if (!v) {
                    return unexpect_loc_error(m, "enum member whose value is not a constant");
                }
                MAYBE_VOID(fits, codec::enum_value_fits(a, m, *v, r->base_type));
                if (!big && v->magnitude > max_safe) {
                    return unexpect_loc_error(m, "enum member value {} is above 2^53-1 (generate with --use-bigint)", v->text());
                }
                w.writeln(sanitize(name_of(a, m)), ": ", v->text(), big ? "n" : "", ",");
            }
        }
        w.writeln("} as const;");
        w.writeln("export type ", name, " = (typeof ", name, ")[keyof typeof ", name, "];");
        return w;
    }

    // 生成物は利用者が読むので、中に日本語の comment、ADR の番号、内部の名前を書かない
    // (test/comments_test.py)。補助の説明はここに書く:
    // Reader / Writer の start は公開の関数を呼んだ時点の off。input.align の位置は off - start で、
    // subrange の中でも 0 に戻さない (ADR 0038)。
    // module の中に閉じた補助。export するのはエラーの型だけ (呼ぶ側が instanceof で見分ける)。
    constexpr std::string_view prelude = R"(export class DecodeError extends Error {
    field: string;
    constructor(field: string, message: string) {
        super(`${field}: ${message}`);
        this.name = "DecodeError";
        this.field = field;
    }
}

export class EncodeError extends Error {
    field: string;
    constructor(field: string, message: string) {
        super(`${field}: ${message}`);
        this.name = "EncodeError";
        this.field = field;
    }
}

interface Reader {
    buf: Uint8Array;
    view: DataView;
    off: number;
    end: number;
    start: number;
}

interface Writer {
    buf: Uint8Array;
    view: DataView;
    off: number;
    start: number;
}

interface Counter {
    n: number;
}

const nativeLittle = new Uint8Array(new Uint16Array([1]).buffer)[0] === 1;

function reader(buf: Uint8Array, offset: number): Reader {
    return { buf, view: new DataView(buf.buffer, buf.byteOffset, buf.byteLength), off: offset, end: buf.length, start: offset };
}

function writer(buf: Uint8Array, offset: number): Writer {
    return { buf, view: new DataView(buf.buffer, buf.byteOffset, buf.byteLength), off: offset, start: offset };
}

function need(r: Reader, n: number, field: string): void {
    if (!(n >= 0) || r.end - r.off < n) {
        throw new DecodeError(field, `not enough data: need ${n} bytes, have ${r.end - r.off}`);
    }
}

function room(w: Writer, n: number, field: string): void {
    if (w.buf.length - w.off < n) {
        throw new EncodeError(field, `buffer too small: need ${n} bytes, have ${w.buf.length - w.off}`);
    }
}

function sameBytes(a: Uint8Array, b: Uint8Array): boolean {
    if (a.length !== b.length) {
        return false;
    }
    for (let i = 0; i < a.length; i++) {
        if (a[i] !== b[i]) {
            return false;
        }
    }
    return true;
}

function findBytes(r: Reader, term: Uint8Array): number {
    for (let i = r.off; i + term.length <= r.end; i++) {
        if (sameBytes(r.buf.subarray(i, i + term.length), term)) {
            return i - r.off;
        }
    }
    return -1;
}

function markAt(w: Writer, at: number, mark: Uint8Array): boolean {
    for (let i = 0; i < mark.length; i++) {
        const b = at + i < w.off ? w.buf[at + i] : mark[at + i - w.off];
        if (b !== mark[i]) {
            return false;
        }
    }
    return true;
}

function hasMark(w: Writer, start: number, mark: Uint8Array): boolean {
    const out = w.buf.subarray(start, w.off);
    for (let i = out.indexOf(mark[0]); i >= 0; i = out.indexOf(mark[0], i + 1)) {
        if (markAt(w, start + i, mark)) {
            return true;
        }
    }
    return false;
}

function appendByte(a: Uint8Array, b: number): Uint8Array {
    const out = new Uint8Array(a.length + 1);
    out.set(a);
    out[a.length] = b;
    return out;
}
)";

    constexpr std::string_view to_number_helper = R"(
function toNumber(value: bigint, field: string): number {
    if (value > 9007199254740991n || value < -9007199254740991n) {
        throw new RangeError(`${field}: integer ${value} is out of the range a number represents exactly; generate with --use-bigint to handle it`);
    }
    return Number(value);
}
)";

    constexpr std::string_view safe_int_helper = R"(
function safeInt(value: number, signed: boolean, field: string): number {
    if (!Number.isSafeInteger(value) || (!signed && value < 0)) {
        throw new RangeError(`${field}: integer result ${value} is out of the range a number represents exactly (or wrapped around); generate with --use-bigint to handle it`);
    }
    return value;
}
)";

    constexpr std::string_view present_helper = R"(
function present<T>(value: T | undefined, where: string, name: string, kind: typeof RangeError | typeof DecodeError | typeof EncodeError): T {
    if (value === undefined) {
        const message = `${name} is not present in this value`;
        throw kind === RangeError ? new RangeError(`${where}: ${message}`) : new (kind as typeof DecodeError)(where, message);
    }
    return value;
}
)";

    // f16ToBits は近い方に丸める (真ん中は偶数)。
    constexpr std::string_view float_view_helper = R"(
const floatView = new DataView(new ArrayBuffer(8));
)";

    constexpr std::pair<std::string_view, std::string_view> float_bits_helpers[] = {
        {"f32FromBits", R"(
function f32FromBits(bits: number): number {
    floatView.setUint32(0, bits);
    return floatView.getFloat32(0);
}
)"},
        {"f32ToBits", R"(
function f32ToBits(value: number): number {
    floatView.setFloat32(0, value);
    return floatView.getUint32(0);
}
)"},
        {"f64FromBits", R"(
function f64FromBits(bits: bigint): number {
    floatView.setBigUint64(0, bits);
    return floatView.getFloat64(0);
}
)"},
        {"f64ToBits", R"(
function f64ToBits(value: number): bigint {
    floatView.setFloat64(0, value);
    return floatView.getBigUint64(0);
}
)"},
    };

    constexpr std::string_view f16_helper = R"(
function f16FromBits(bits: number): number {
    const exponent = (bits >>> 10) & 0x1f;
    const fraction = bits & 0x3ff;
    if (exponent === 0x1f) {
        floatView.setUint32(0, (((bits & 0x8000) << 16) | 0x7ff00000 | (fraction << 10)) >>> 0);
        floatView.setUint32(4, 0);
        return floatView.getFloat64(0);
    }
    const magnitude = exponent === 0 ? fraction * 2 ** -24 : (1024 + fraction) * 2 ** (exponent - 25);
    return (bits & 0x8000) !== 0 ? -magnitude : magnitude;
}

function f16ToBits(value: number): number {
    floatView.setFloat64(0, value);
    const high = floatView.getUint32(0);
    const sign = (high >>> 16) & 0x8000;
    const magnitude = Math.abs(value);
    if (Number.isNaN(value)) {
        return sign | 0x7c00 | (((high >>> 10) & 0x3ff) || 0x200);
    }
    if (magnitude >= 65520) {
        return sign | 0x7c00;
    }
    let base = 0;
    let scaled = magnitude * 2 ** 24;
    if (magnitude >= 2 ** -14) {
        const exponent = ((high >>> 20) & 0x7ff) - 1023;
        base = (exponent + 14) << 10;
        scaled = magnitude * 2 ** (10 - exponent);
    }
    let bits = Math.floor(scaled);
    const rest = scaled - bits;
    if (rest > 0.5 || (rest === 0.5 && (bits & 1) !== 0)) {
        bits++;
    }
    return sign | (base + bits);
}
)";

    // 最後の + 0 は -0 を 0 にする。
    constexpr std::string_view float_to_int_helper = R"(
function floatToInt(value: number, min: number, end: number, where: string, message: string, kind: typeof RangeError | typeof DecodeError | typeof EncodeError): number {
    const integer = Math.trunc(value);
    if (!(integer >= min && integer < end)) {
        throw kind === RangeError ? new RangeError(`${where}: ${message}`) : new (kind as typeof DecodeError)(where, message);
    }
    return integer + 0;
}
)";

    // 2^53 以上の整数を Number() にしてから fround すると 2 度丸めるので、f64 に入る桁までに
    // 縮める時に、落とす桁が 0 でないことを最下位の bit に残す。
    constexpr std::string_view int_to_f32_helper = R"(
function intToF32(value: bigint): number {
    const magnitude = value < 0n ? -value : value;
    const exact = magnitude < 0x20000000000000n ? magnitude : ((magnitude >> 11n) | ((magnitude & 0x7ffn) !== 0n ? 1n : 0n)) << 11n;
    return Math.fround(Number(value < 0n ? -exact : exact));
}
)";

    constexpr std::string_view fits_float_helper = R"(
function fitsFloat(value: number, end: number, where: string, message: string, kind: typeof RangeError | typeof DecodeError | typeof EncodeError): number {
    if (Number.isFinite(value) && Math.abs(value) >= end) {
        throw kind === RangeError ? new RangeError(`${where}: ${message}`) : new (kind as typeof DecodeError)(where, message);
    }
    return value;
}
)";

    constexpr std::string_view check_kind_helper = R"(
function checkKind(got: string | null | undefined, want: string | null, field: string, key: string): void {
    if (got !== want) {
        throw new EncodeError(field, `${key} is ${JSON.stringify(got)}, but the other fields select ${JSON.stringify(want)}`);
    }
}
)";

    void report(std::string_view msg) {
        futils::wrap::cerr_wrap() << "nast2ts: " << msg << '\n';
    }

}  // namespace

NAST_BACKEND_ENTRY(TsConfig) {
    knobs.bind_Module(ctx, [](LangContext& c, Node<Module> n) -> expected<CodeWriter> {
        auto& a = c.arena();
        auto& tables = c.tables();
        auto& conf = c.lang_config();
        Helpers used;
        // TODO(on-keyday): 宣言の集め方と、飛ばした宣言を使うものを落とす所は
        // backends/go/main.cpp と同じ。gen/nast-go-fn が入った後に backend/ へ上げる。
        struct Decl {
            std::string name;
            std::string at = {};  // 宣言の場所 (行:桁)
            std::optional<Emitted> out = {};
            std::string skipped = {};
            // fn は呼ばれたときだけ出す。呼ばれない fn は組めなくても黙って外す
            // (組めない理由は呼ぶ側の format の理由に載せる)。nast2go と同じ。
            bool is_fn = false;
            bool silent = false;
        };
        bool no_peek_check = false;
        bool no_terminator_check = false;
        bool no_literal_check = false;
        bool no_range_check = false;  // 下で、modules を集めてから決める
        std::vector<Decl> decls;
        LocalNames::Set globals;  // module の名前を分けた後で入れる
        std::set<std::string> seen;
        std::vector<std::string> skipped;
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
                if (auto fn = s.as_any<Function>(); fn && callable_fn(a, fn)) {
                    // 型と別の鍵 (fn:) で持つ。
                    auto key = "fn:" + fn_name(a, fn);
                    if (!seen.insert(key).second) {
                        continue;
                    }
                    Decl d{.name = key, .is_fn = true};
                    if (auto r = emit_function(a, tables, fn, conf, used, globals)) {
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
                    auto key = "fn:" + method_name(a, tables, fn, owner);
                    if (!seen.insert(key).second) {
                        continue;
                    }
                    Decl d{.name = key, .is_fn = true};
                    if (auto r = emit_function(a, tables, fn, conf, used, globals, owner)) {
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
                    if (!seen.insert(type_name_of(name)).second) {
                        clash(type_name_of(name), s);
                        continue;
                    }
                    Decl d{.name = type_name_of(name), .at = at(s)};
                    TsPrinter sp{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint};
                    auto shape = value_shape(sp, st.ref(a)->body);
                    if (!shape) {
                        d.skipped = shape.error().message;
                    }
                    else if (!shape->variants.empty() || std::ranges::any_of(shape->members, &Member::optional)) {
                        d.skipped = "fields inside a branch of a state";
                    }
                    else {
                        auto& order = shape->members;
                        Emitted e;
                        e.w.writeln("export interface ", type_name_of(name), " {");
                        {
                            auto ind = e.w.indent_scope();
                            for (auto& m : order) {
                                e.w.writeln(field_name(m.name), ": ", m.type, ";");
                                names_in(m.type, e.uses);
                            }
                        }
                        e.w.writeln("}");
                        e.w.writeln("");
                        // 公開の関数が作る state の初期値。読む前に代入されない member が
                        // undefined のままだと、比較や算術が黙って別の意味になる (NaN、=== の偽)。
                        e.w.writeln("function new", type_name_of(name), "(): ", type_name_of(name), " {");
                        {
                            auto ind = e.w.indent_scope();
                            e.w.writeln("return {");
                            {
                                auto ind2 = e.w.indent_scope();
                                for (auto& m : order) {
                                    std::string init;
                                    auto mt = strip_wrappers(a, m.type_node);
                                    auto stt = mt.as_any<StructType>();
                                    if (stt && stt.ref(a)->base.as_any<State>()) {
                                        init = "new" + m.type + "()";
                                    }
                                    else if (stt && stt.ref(a)->base.as_any<Format>()) {
                                        // format の値は作れない。代入前に読めば TypeError で止まる
                                        // (黙って別の意味にはならない)。
                                        init = std::format("undefined as unknown as {}", m.type);
                                    }
                                    else if (auto dv = sp.default_value(m.type_node)) {
                                        init = *dv;
                                    }
                                    else {
                                        d.skipped = std::format("state member {}: {}", m.name, dv.error().message);
                                        break;
                                    }
                                    e.w.writeln(field_name(m.name), ": ", init, ",");
                                }
                            }
                            e.w.writeln("};");
                        }
                        e.w.writeln("}");
                        if (d.skipped.empty()) {
                            d.out = std::move(e);
                        }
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
                if (!seen.insert(type_name_of(name)).second) {
                    clash(type_name_of(name), s);
                    continue;
                }
                Decl d{.name = type_name_of(name), .at = at(s)};
                if (f) {
                    auto r = emit_format(a, tables, f, conf, used, globals, no_range_check, no_peek_check, no_terminator_check, no_literal_check);
                    if (r) {
                        d.out = std::move(*r);
                    }
                    else {
                        auto loc = r.error().node.ref(a).loc();
                        d.skipped = std::format("{}:{}: {}", loc.line, loc.col, r.error().message);
                    }
                }
                else {
                    auto r = emit_enum(a, tables, en, conf);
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
        std::vector<Node<Module>> modules{n};
        each_node<Import>(a, [&](Node<Import> imp) {
            if (auto* res = tables.table<ImportResolution>().get(imp); res && res->module) {
                if (std::find(modules.begin(), modules.end(), res->module) == modules.end()) {
                    modules.push_back(res->module);
                }
            }
        });
        std::vector<std::string> ignored;
        MAYBE(range_opt_out, check_setting(a, modules, "config.ts.no_encode_range_check", conf.no_encode_range_check, ignored));
        no_range_check = range_opt_out;
        MAYBE(peek_opt_out, check_setting(a, modules, "config.ts.no_peek_check", conf.no_peek_check, ignored));
        no_peek_check = peek_opt_out;
        MAYBE(terminator_opt_out, check_setting(a, modules, "config.ts.no_terminator_check", conf.no_terminator_check, ignored));
        no_terminator_check = terminator_opt_out;
        MAYBE(literal_opt_out, check_setting(a, modules, "config.ts.no_literal_check", conf.no_literal_check, ignored));
        no_literal_check = literal_opt_out;
        MAYBE(float_opt_out, check_setting(a, modules, "config.ts.native_float_cast", conf.native_float_cast, ignored));
        used.native_float_cast = float_opt_out;
        for (auto& msg : ignored) {
            report(msg);
        }
        // format 型の値を整数として読む所 (配列の長さ) を先に拾う。
        for (auto m : modules) {
            lowering::Context lc{a, tables};
            lowering::pick_implicit_ints(lc, m);
        }
        separate_module_types(a, tables, modules, [](std::string_view name) { return std::string(type_name_of(name)); });
        for (auto m : modules) {
            auto top = a.make<Body>(m.ref(a).loc());
            top->statements = m.ref(a)->statements;
            name_inline_formats(a, top, "");
        }
        auto fn_spelling = [&](Node<Function> fn) { return fn_name(a, fn); };
        separate_module_names(a, tables, modules, fn_spelling, local_name, [&] {
            LocalNames::Set out;
            each_node<Format>(a, [&](Node<Format> f) { out.insert(type_name_of(name_of(a, f))); });
            each_node<State>(a, [&](Node<State> st) { out.insert(type_name_of(name_of(a, st))); });
            each_node<Enum>(a, [&](Node<Enum> en) { out.insert(type_name_of(name_of(a, en))); });
            std::vector<std::pair<Node<Function>, Node<Format>>> methods;
            each_node<Function>(a, [&](Node<Function> fn) {
                if (auto owner = method_owner(a, tables, fn)) {
                    methods.push_back({fn, owner});
                }
            });
            for (auto& [fn, owner] : methods) {
                out.insert(method_name(a, tables, fn, owner));
            }
            return out;
        });
        globals = module_names(a, fn_spelling, local_name);
        // 分岐の中の field の置き場所。別の format の field も読むので、先に全部集める
        // (組めない format の理由は、その format を出す所で言う)。
        {
            TsPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint};
            std::vector<Node<Format>> formats;
            each_node<Format>(a, [&](Node<Format> f) { formats.push_back(f); });
            for (auto f : formats) {
                if (auto shape = value_shape(p, f.ref(a)->body)) {
                    place_fields(p, *shape, used.unions);
                }
            }
            place_merged(p, used.unions);
            // 出せない定数 (自分へ戻る、綴れない)。それを使う定数も出せないので、増えなくなるまで回す。
            auto& dead = used.unions.dead_consts;
            for (bool changed = true; changed;) {
                changed = false;
                for (auto m : modules) {
                    for (auto& s : m.ref(a)->statements) {
                        auto def = s.as_any<VariableDefinition>();
                        if (!def || dead.contains(def.id()) || strip_paren(a, def.ref(a)->value).as_any<Import>() || const_int(a, tables, def.ref(a)->value)) {
                            continue;
                        }
                        if (reaches_itself(a, tables, def)) {
                            dead.emplace(def.id(), "refers to itself");
                            changed = true;
                            continue;
                        }
                        TsPrinter q{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint, .unions = &used.unions};
                        if (auto text = q.expr(def.ref(a)->value); !text) {
                            dead.emplace(def.id(), text.error().message);
                            changed = true;
                        }
                    }
                }
            }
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
                    d.out.reset();
                    d.silent = true;
                }
            }
        }
        CodeWriter body;
        // トップレベルの定数 (`MAGIC ::= 0x...`)。
        std::set<std::string> seen_consts;
        for (auto m : modules) {
            for (auto& s : m.ref(a)->statements) {
                auto def = s.as_any<VariableDefinition>();
                if (!def || strip_paren(a, def.ref(a)->value).as_any<Import>()) {
                    continue;
                }
                auto name = local_name(name_of(a, def));
                if (!seen_consts.insert(name).second) {
                    continue;
                }
                if (auto v = const_int(a, tables, def.ref(a)->value)) {
                    body.writeln();
                    // 型を書く: 書かないとリテラル型になり、定数どうしの比較 (`a === b`) を
                    // TS が咎める (TS2367)。
                    if (v->magnitude > max_safe) {
                        body.writeln("export const ", name, ": bigint = ", v->text(), "n;");
                    }
                    else {
                        body.writeln("export const ", name, ": number = ", v->text(), ";");
                    }
                    continue;
                }
                TsPrinter p{.a = a, .tables = tables, .lc = lowering::Context{a, tables}, .use_bigint = conf.use_bigint, .used_to_number = &used.to_number, .used_safe_int = &used.safe_int, .used_present = &used.present, .used_f16 = &used.f16, .used_float_to_int = &used.float_to_int, .used_int_to_f32 = &used.int_to_f32, .used_narrow = &used.narrow, .used_float_bits = &used.float_bits, .native_float_cast = used.native_float_cast, .used_check_kind = &used.check_kind, .unions = &used.unions};
                auto text = p.expr(def.ref(a)->value);
                if (auto dead = used.unions.dead_consts.find(def.id()); dead != used.unions.dead_consts.end()) {
                    skip(std::format("skipped constant {}: {}", name, dead->second));
                    continue;
                }
                if (!text) {
                    skip(std::format("skipped constant {}: {}", name, text.error().message));
                    continue;
                }
                std::string annot;
                switch (text->r.k) {
                    case Repr::K::num:
                    case Repr::K::lit:
                        annot = ": number";
                        break;
                    case Repr::K::big:
                        annot = ": bigint";
                        break;
                    case Repr::K::bool_:
                        annot = ": boolean";
                        break;
                    case Repr::K::bytes:
                        annot = ": Uint8Array";
                        break;
                    default:
                        break;
                }
                body.writeln();
                body.writeln("export const ", name, annot, " = ", text->text, ";");
            }
        }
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
                body.writeln("// nast2ts: ", msg);
            }
        }
        if (c.config().unhandled_mode == UnhandledMode::error && !skipped.empty()) {
            return unexpect_loc_error(n, "{} declaration(s) could not be generated; the first: {}", skipped.size(), skipped.front());
        }
        CodeWriter w;
        w.writeln("// Code generated by nast2ts. DO NOT EDIT.");
        w.writeln();
        w.write_unformatted(std::string(prelude));
        if (used.to_number) {
            w.write_unformatted(std::string(to_number_helper));
        }
        if (used.safe_int) {
            w.write_unformatted(std::string(safe_int_helper));
        }
        if (used.present) {
            w.write_unformatted(std::string(present_helper));
        }
        if (used.f16 || !used.float_bits.empty()) {
            w.write_unformatted(std::string(float_view_helper));
        }
        for (auto& [name, text] : float_bits_helpers) {
            if (used.float_bits.contains(std::string(name))) {
                w.write_unformatted(std::string(text));
            }
        }
        if (used.f16) {
            w.write_unformatted(std::string(f16_helper));
        }
        if (used.float_to_int) {
            w.write_unformatted(std::string(float_to_int_helper));
        }
        if (used.int_to_f32) {
            w.write_unformatted(std::string(int_to_f32_helper));
        }
        if (used.narrow) {
            w.write_unformatted(std::string(fits_float_helper));
        }
        if (used.check_kind) {
            w.write_unformatted(std::string(check_kind_helper));
        }
        w.write(std::move(body));
        return w;
    });
    return {};
}
