/*license*/
// Kaitai Struct の .ksy のバックエンド (rebrgen の ADR 0078)。
//
//   ./nast2kaitai -i input.bgn -o out.ksy
//   ./nast2kaitai -i input.bgn --root Header
//
// .ksy は宣言なので、nast の木を文に下ろさずに見る。.bgn と同じ意味にできない形は、
// 場所つきの error で断る。Kaitai の方が緩い所 (読み残し、負の個数、使うまで読まれない
// instance) には検査を足す。
#include "../../backend/entry.hpp"
#include "../../backend/codec.hpp"
#include "../../backend/function.hpp"
#include "../../lowering/available.hpp"
#include "../../lowering/bit_group.hpp"
#include "../../lowering/endian_variable.hpp"
#include "../../lowering/enum_defined.hpp"
#include "../../lowering/field_io.hpp"
#include "../../lowering/follow.hpp"
#include "../../lowering/implicit_int.hpp"
#include "../../lowering/match_to_if.hpp"
#include "../../lowering/offset_range.hpp"
#include "../../lowering/predicate.hpp"
#include "../../lowering/self_ref.hpp"
#include "../../lowering/union_shape.hpp"
#include "../../backend/names.hpp"
#include "../../node/access.h"
#include "../../parse/unparse.h"
#include "ksy.hpp"
#include "straight.hpp"

#include <fnet/util/base64.h>

#include <algorithm>
#include <deque>
#include <memory>

using namespace brgen::nast;
using namespace brgen::nast::backend;

#define MAYBE_VOID(x, v)                                                 \
    auto x##_nast_maybe = (v);                                           \
    if (!x##_nast_maybe) {                                               \
        return brgen::nast::unexpect(std::move(x##_nast_maybe.error())); \
    }

struct KaitaiConfig {
    static constexpr auto lang_name = "kaitai";
    static constexpr auto file_extension = ".ksy";
    static constexpr auto lsp_name = "yaml";
    std::string_view root;

    void bind(futils::cmdline::option::Context& ctx) {
        ctx.VarString<true>(&root, "root", "format that the .ksy reads (default: config.kaitai.root, or the last format of the file)", "FORMAT");
    }
};

namespace {
    using kaitai::Attr;
    using kaitai::EnumDef;
    using kaitai::TypeDef;
    using Wide = __int128;

    // PayloadLength -> payload_length、UDPHeader -> udp_header、IPv4Header -> ipv4_header
    std::string snake(std::string_view s) {
        auto upper = [](char c) { return 'A' <= c && c <= 'Z'; };
        auto lower = [](char c) { return 'a' <= c && c <= 'z'; };
        auto digit = [](char c) { return '0' <= c && c <= '9'; };
        std::string out;
        for (std::size_t i = 0; i < s.size(); i++) {
            const char c = s[i];
            if (!upper(c) && !lower(c) && !digit(c)) {
                if (!out.empty() && out.back() != '_') {
                    out += '_';
                }
                continue;
            }
            if (upper(c) && i > 0) {
                const bool after_word = lower(s[i - 1]) || digit(s[i - 1]);
                const bool starts_word = upper(s[i - 1]) && i + 2 < s.size() && lower(s[i + 1]) && lower(s[i + 2]);
                if ((after_word || starts_word) && out.back() != '_') {
                    out += '_';
                }
            }
            out += upper(c) ? char(c - 'A' + 'a') : c;
        }
        while (!out.empty() && out.back() == '_') {
            out.pop_back();
        }
        if (out.empty() || digit(out[0])) {
            out = "n" + out;
        }
        return out;
    }

    // ksc が識別子として読まない語と、生成される言語の予約語 (そのまま名前にすると、その言語で
    // compile できないか、別の物を指す)。
    std::string safe_id(std::string_view name) {
        static const std::set<std::string_view> words{
            "abstract", "alias", "and", "as", "assert", "async", "await", "base", "begin", "bool", "boolean", "break", "byte",
            "case", "catch", "char", "class", "clone", "close", "const", "continue", "debugger", "decimal", "def", "default",
            "defer", "defined", "del", "delegate", "delete", "display", "do", "double", "dup", "elif", "else", "elsif", "end",
            "ensure", "enum", "eval", "event", "except", "exec", "explicit", "export", "extend", "extends", "extern", "false",
            "final", "finally", "fixed", "float", "fn", "for", "foreach", "freeze", "friend", "from", "func", "function",
            "get_class", "global", "go", "goto", "hash", "if", "impl", "implements", "implicit", "import", "in", "inspect",
            "instanceof", "int", "interface", "internal", "is", "lambda", "let", "local", "lock", "long", "loop", "map", "match",
            "method", "methods", "mod", "module", "mut", "namespace", "native", "new", "next", "nil", "none", "nonlocal", "not",
            "notify", "null", "object", "object_id", "operator", "or", "out", "override", "package", "params", "pass", "print",
            "private", "protected", "pub", "public", "raise", "range", "readonly", "redo", "ref", "register", "repeat", "require",
            "rescue", "retry", "return", "sbyte", "sealed", "select", "self", "send", "short", "signed", "sizeof", "static",
            "strictfp", "string", "struct", "super", "switch", "synchronized", "tap", "template", "then", "this", "throw",
            "throws", "to_s", "trait", "transient", "true", "try", "type", "typedef", "typeof", "uint", "ulong", "undef",
            "union", "unless", "unsafe", "unsigned", "until", "use", "ushort", "using", "var", "virtual", "void", "volatile",
            "wait", "when", "where", "while", "with", "yield"};
        auto id = snake(name);
        return words.contains(id) ? id + "_" : id;
    }

    // 値の名前。Java の method になり、ksc は後ろの `_` を落とすので、`class_` では予約語のまま。
    // java.lang.Object の method と同じ名前も compile できない。
    std::string value_id(std::string_view name) {
        static const std::set<std::string_view> words{
            "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class", "clone", "const", "continue", "default",
            "do", "double", "else", "enum", "extends", "false", "final", "finalize", "finally", "float", "for", "get_class", "goto",
            "hash_code", "if", "implements", "import", "instanceof", "int", "interface", "long", "native", "new", "notify", "notify_all",
            "null", "package", "private", "protected", "public", "return", "short", "static", "strictfp", "super", "switch",
            "synchronized", "this", "throw", "throws", "to_string", "transient", "true", "try", "void", "volatile", "wait", "while"};
        auto id = snake(name);
        return words.contains(id) ? id + "_field" : safe_id(name);
    }

    // 型の名前。ksc は root の型を一番外の class にするので、言語が始めから持つ class と同じ名前だと
    // 動かない (Ruby の `class Float < Struct`)。`_` を付けても class の名前では消える。
    std::string type_name(std::string_view name) {
        static const std::set<std::string_view> classes{
            "argument_error", "array", "basic_object", "binding", "boolean", "byte", "character", "class", "closed_queue_error",
            "comparable", "complex", "condition_variable", "data", "date", "dir", "double", "encoding", "encoding_error", "enumerable",
            "enumerator", "errno", "error", "exception", "false_class", "fiber", "fiber_error", "file", "file_test", "float",
            "float_domain_error", "frozen_error", "function", "gem", "hash", "index_error", "integer", "interrupt", "io", "kaitai",
            "kernel", "key_error", "load_error", "local_jump_error", "long", "map", "marshal", "match_data", "math", "method", "module",
            "monitor", "mutex", "name_error", "nil_class", "no_matching_pattern_error", "no_memory_error", "no_method_error",
            "not_implemented_error", "number", "numeric", "object", "object_space", "pathname", "proc", "process", "promise", "queue",
            "ractor", "random", "range", "range_error", "rational", "refinement", "regexp", "regexp_error", "ruby", "runtime_error",
            "script_error", "security_error", "set", "short", "signal", "signal_exception", "sized_queue", "standard_error",
            "stop_iteration", "string", "string_io", "struct", "symbol", "syntax_error", "system_call_error", "system_exit",
            "system_stack_error", "thread", "thread_error", "thread_group", "time", "trace_point", "true_class", "type_error",
            "unbound_method", "uncaught_throw_error", "warning", "zero_division_error"};
        auto id = snake(name);
        // `u1` `b4` `str` は .ksy の組み込みの型になる
        const bool builtin = id == "str" || id == "strz" || (id.size() > 1 && std::string_view("bfsu").contains(id[0]) && std::isdigit(static_cast<unsigned char>(id[1])));
        return builtin || classes.contains(id) ? id + "_type" : safe_id(name);
    }

    // Kaitai の式。強さは「そのまま演算子の隣に置けるか」だけを持つ。
    enum : int {
        prec_or = 20,
        prec_and = 30,
        prec_not = 40,
        prec_compare = 50,
        prec_arith = 80,
        prec_atom = 100,
    };

    struct Val {
        enum class K {
            int_,
            bit,    // 値は 0 か 1、Kaitai では真偽値 (`b1`)
            bool_,
            enum_,
            float_,
            bytes,
            array,
            struct_,
            none,   // 値にならない道 (error() に届く)
        };
        std::string text;
        K k = K::int_;
        int prec = prec_atom;
        std::uint32_t enum_id = 0;
        Wide lo = 0;
        Wide hi = 0;
        Node<Type> element;  // array

        // 生成された言語での幅。ksc は、型の違う整数の演算を 32 bit の int と見て、instance の値を
        // そこで切る (Java、C#、C++)。途中の計算も、その言語の演算の幅でしか行わない。
        enum class Width {
            any,  // 読んだ型のまま。32 bit に収まる事だけを当てにする
            s8,
            u8,
        };
        Width width = Width::any;
        bool computed = false;  // ksc が int と見る式
        std::string raw;              // enum の field の、番号のままの項目
        std::uint32_t raw_field = 0;  // その field
        bool boxed = true;      // Java で object かもしれない。`==` は同じ物かを比べてしまう
    };

    std::string place(const Val& v, int at_least) {
        return v.prec >= at_least ? v.text : "(" + v.text + ")";
    }

    Val truth(std::string text, int prec) {
        return Val{std::move(text), Val::K::bool_, prec, 0, 0, 1};
    }

    Val not_(const Val& v) {
        if (v.text == "true" || v.text == "false") {
            return truth(v.text == "true" ? "false" : "true", prec_atom);
        }
        return truth("not " + place(v, prec_atom), prec_not);
    }

    Val both(const Val& l, const Val& r) {
        if (l.text == "true" || r.text == "false") {
            return r;
        }
        if (r.text == "true" || l.text == "false") {
            return l;
        }
        return truth(place(l, prec_and) + " and " + place(r, prec_and), prec_and);
    }

    Val either(const Val& l, const Val& r) {
        if (l.text == "false" || r.text == "true") {
            return r;
        }
        if (r.text == "false" || l.text == "true") {
            return l;
        }
        return truth(place(l, prec_or) + " or " + place(r, prec_or), prec_or);
    }

    Val::Width width_of(Wide lo, Wide hi) {
        if (hi > Wide(std::numeric_limits<std::int64_t>::max())) {
            return Val::Width::u8;
        }
        const bool narrow = lo >= std::numeric_limits<std::int32_t>::min() && hi <= std::numeric_limits<std::int32_t>::max();
        return narrow ? Val::Width::any : Val::Width::s8;
    }

    bool is_literal(const Val& v) {
        return v.k == Val::K::int_ && v.lo == v.hi && !v.text.empty() && v.text.find_first_not_of("0123456789abcdefx", v.text[0] == '-') == std::string::npos &&
               std::isdigit(static_cast<unsigned char>(v.text[v.text[0] == '-']));
    }

    // 幅を明示する。
    Val as_width(Val v, Val::Width w) {
        if (w == Val::Width::any) {
            return v;
        }
        v.text = place(v, prec_atom) + (w == Val::Width::u8 ? ".as<u8>" : ".as<s8>");
        v.prec = prec_atom;
        v.width = w;
        v.computed = false;
        v.boxed = false;
        return v;
    }

    // 演算の相手。数はどの幅にもなる。
    Val operand(Val v, Val::Width w) {
        return w == Val::Width::any || v.width == w || is_literal(v) ? v : as_width(v, w);
    }

    // instance の値。ここの型は式の一番外だけで決まる。
    Val stored(const Val& v) {
        return v.k == Val::K::int_ && v.computed ? as_width(v, width_of(v.lo, v.hi)) : v;
    }

    Val as_int(Val v) {
        if (v.k == Val::K::bit || v.k == Val::K::bool_ || v.k == Val::K::enum_) {
            v.computed = true;
            v.boxed = false;
            v.text = place(v, prec_atom) + ".to_i";
            v.prec = prec_atom;
            v.k = Val::K::int_;
            v.enum_id = 0;
            v.raw.clear();
        }
        return v;
    }

    Wide power(std::size_t bits) {
        return Wide(1) << bits;
    }

    std::string decimal(Wide v) {
        const bool negative = v < 0;
        auto n = negative ? -static_cast<unsigned __int128>(v) : static_cast<unsigned __int128>(v);
        std::string out;
        do {
            out.insert(out.begin(), char('0' + int(n % 10)));
            n /= 10;
        } while (n);
        return negative ? "-" + out : out;
    }

    std::string byte_list(std::string_view s) {
        std::string out = "[";
        for (std::size_t i = 0; i < s.size(); i++) {
            out += std::format("{}0x{:02x}", i ? ", " : "", static_cast<unsigned char>(s[i]));
        }
        return out + "]";
    }

    // 値の範囲が型に収まらないなら、型の幅で回す。Kaitai の式は桁あふれしない。
    Val wrapped(Val v, std::size_t bits, bool is_signed) {
        if (bits == 0 || bits > 64) {
            return v;
        }
        const Wide lo = is_signed ? -power(bits - 1) : 0;
        const Wide hi = (is_signed ? power(bits - 1) : power(bits)) - 1;
        if (lo <= v.lo && v.hi <= hi) {
            return v;
        }
        const auto mask = std::format("0x{:x}", bits == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << bits) - 1);
        v.k = Val::K::int_;
        if (bits == 64) {
            v = operand(v, Val::Width::u8);
        }
        if (is_signed) {
            const auto half = std::format("0x{:x}", std::uint64_t(1) << (bits - 1));
            v.text = std::format("(({} + {}) & {}) - {}", place(v, prec_atom), half, mask, half);
        }
        else {
            v.text = std::format("{} & {}", place(v, prec_atom), mask);
        }
        v.prec = prec_arith;
        v.lo = lo;
        v.hi = hi;
        v.computed = true;
        v.boxed = false;
        // 負の値を符号の無い型のまま残さない
        return is_signed && v.width == Val::Width::u8 ? as_width(v, Val::Width::s8) : v;
    }

    struct FieldInfo {
        Node<Field> field;
        std::string id;    // 腕の名前まで付けた物
        std::string base;  // .bgn の名前から作った物
        Node<Expr> guard;  // 囲む分岐の条件 (null ならいつも在る)
        std::vector<std::string> labels;
        std::uint32_t branch = 0;  // 直に囲む分岐
        std::size_t branch_arms = 0;
        bool branch_exhaustive = false;
    };

    // 腕の条件。前の腕に入らなかった事も足す。同じ値を違う定数と比べる match では要らない。
    struct Arm {
        Node<Body> body;
        Node<Expr> condition;
        std::string label;
    };

    struct FormatInfo {
        Node<Format> fmt;
        std::deque<FieldInfo> fields;
        std::map<std::string, std::vector<FieldInfo*>> by_base;
        std::map<std::uint32_t, std::pair<std::string, Val>> variables;  // instance にした変数
        std::optional<LocError> bad;
    };

    // state 変数の field 1 つ。.ksy の値は変わらないので、書くたびに別の名前の instance にする。
    struct StateKey {
        Node<StateVariable> variable;
        Node<Field> field;
        auto operator<=>(const StateKey& o) const {
            return std::pair{variable.id(), field.id()} <=> std::pair{o.variable.id(), o.field.id()};
        }
        bool operator==(const StateKey& o) const {
            return variable == o.variable && field == o.field;
        }
    };

    // 今の値。名前は今の format の型の中の物。
    struct StateValue {
        std::string id;
        bool operator==(const StateValue&) const = default;
        bool lost = false;  // 配列の要素が書いた。最後の要素の値は .ksy の式に書けない
    };
    using States = std::map<StateKey, StateValue>;

    // format を読む前に要る state (`params` になる) と、読んだ後に変わる state。
    // 中の format を見ないと決まらないので、変わらなくなるまで全体を書き直す。
    struct StateUse {
        std::vector<StateKey> params;
        std::map<StateKey, StateValue> after;
    };
    struct StateUses {
        std::map<std::uint32_t, StateUse> of;
        // 番号を式で使う enum の field と、そのうち番号のままの項目も置いた物
        std::set<std::uint32_t> numbers;
        std::map<std::uint32_t, std::string> raw;
        bool changed = false;
    };

    struct Emitter {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        std::string_view input;

        std::map<std::uint32_t, FormatInfo> infos;
        std::map<std::uint32_t, FieldInfo*> field_infos;
        std::map<std::uint32_t, std::unique_ptr<TypeDef>> types;
        std::map<std::uint32_t, std::unique_ptr<EnumDef>> enums;
        std::vector<std::unique_ptr<TypeDef>> helpers;  // 部分範囲の中の配列など
        std::map<std::string, Node<Statement>> names;   // 型と enum の名前
        std::vector<TypeDef*> type_order;
        std::vector<EnumDef*> enum_order;
        std::vector<Node<Format>> queue;

        // --- 今の format ---
        Node<Format> format;
        TypeDef* type = nullptr;
        std::set<int> bit_at{0};  // byte の中の位置として、ありうる物
        std::string bit_run;      // 続いている bit の並びの順 ("be" / "le")
        std::vector<std::pair<std::uint32_t, Node<Expr>>> arms;
        std::vector<Val> waiting;  // byte の頭に戻るまで置けない検査
        std::vector<std::size_t> cuts;  // seq の中で、どの道を通っても byte の頭にある位置
        std::set<std::uint32_t> hoisted;
        std::vector<Node<Function>> calling;
        std::vector<std::string>* fn_ok = nullptr;  // 今の fn が失敗しない条件
        std::vector<Val> fn_path;
        std::vector<std::string> receivers{""};
        std::map<std::uint32_t, Val> replaced;  // fn の引数と、中の変数
        bool reads_position = false;
        States states;
        // 条件や変数を後でまた式にする時に使う、書いてある所での state の値
        std::map<std::uint32_t, States> states_at;
        std::map<std::string, std::size_t> state_names;
        std::map<std::uint32_t, std::pair<std::vector<Arm>, bool>> arms_made;
        StateUses& uses;
        const kaitai::StraightDecodes& straight;
        std::vector<Val>* collected = nullptr;  // 検査を置かずに集める先
        Node<Field> hidden;                     // 式に使えない field

        Emitter(Arena& a, SideTables& t, std::string_view input, StateUses& uses, const kaitai::StraightDecodes& straight)
            : a(a), tables(t), lc{a, t}, input(input), uses(uses), straight(straight) {}

        Builder builder(NodeAny n) {
            return Builder{a, n.ref(a).loc()};
        }

        // 宣言の後でまた代入される変数か。
        std::optional<std::set<std::uint32_t>> reassigned;
        bool is_reassigned(Node<VariableDefinition> def) {
            if (!reassigned) {
                reassigned.emplace();
                each_node<Assign>(a, [&](Node<Assign> as) {
                    auto root = strip_paren(a, as.ref(a)->assignee);
                    while (auto ix = root.as_any<Index>()) {
                        root = strip_paren(a, ix.ref(a)->base);
                    }
                    if (auto name = root ? referenced_name(a, root) : Node<Ident>{}) {
                        if (auto to = target_of(name)) {
                            reassigned->insert(to.id());
                        }
                    }
                });
            }
            return reassigned->contains(def.id());
        }

        // ---- 名前 ----

        expected<void> claim(const std::string& id, Node<Statement> s) {
            auto [it, fresh] = names.emplace(id, s);
            if (!fresh && it->second != s) {
                auto loc = it->second.ref(a).loc();
                return unexpect_loc_error(s, "{} and {} (at {}:{}) both have the name {} in a .ksy", name_of(a, s), name_of(a, it->second), loc.line, loc.col, id);
            }
            return {};
        }

        expected<std::string> type_id(Node<Format> f) {
            auto& t = types[f.id()];
            if (!t) {
                if (name_of(a, f).empty()) {
                    return unexpect_loc_error(f, "a format without a name in a field without a name");
                }
                auto id = type_name(name_of(a, f));
                MAYBE_VOID(ok, claim(id, f));
                t = std::make_unique<TypeDef>(TypeDef{.id = id, .orig = std::string(name_of(a, f))});
                queue.push_back(f);
            }
            return t->id;
        }

        expected<EnumDef*> enum_def(Node<Enum> en) {
            auto& e = enums[en.id()];
            if (e) {
                return e.get();
            }
            auto id = safe_id(name_of(a, en));
            MAYBE_VOID(ok, claim(id, en));
            e = std::make_unique<EnumDef>(EnumDef{.id = id, .orig = std::string(name_of(a, en))});
            std::set<std::string> seen;
            std::set<std::string> values;
            for (auto& m : en.ref(a)->members) {
                auto v = const_int(a, tables, m.ref(a)->value);
                if (!v) {
                    return unexpect_loc_error(m, "enum member without a constant integer value");
                }
                auto name = safe_id(name_of(a, m));
                if (!seen.insert(name).second) {
                    return unexpect_loc_error(m, "two members of enum {} have the name {} in a .ksy", name_of(a, en), name);
                }
                if (!values.insert(v->text()).second) {
                    continue;  // 同じ値の別名。使う所では先に書いた方の名前になる
                }
                e->members.emplace_back(v->text(), name);
            }
            enum_order.push_back(e.get());
            return e.get();
        }

        expected<Val> enum_member(Node<Enum> en, std::string_view member, NodeAny at) {
            MAYBE(def, enum_def(en));
            for (auto& m : en.ref(a)->members) {
                if (name_of(a, m) != member) {
                    continue;
                }
                auto v = const_int(a, tables, m.ref(a)->value);
                for (auto& [value, name] : def->members) {
                    if (value == v->text()) {
                        const Wide n = v->negative ? -Wide(v->magnitude) : Wide(v->magnitude);
                        return Val{def->id + "::" + name, Val::K::enum_, prec_atom, en.id(), n, n};
                    }
                }
            }
            return unexpect_loc_error(at, "enum {} has no member {}", name_of(a, en), member);
        }

        // ---- format の中の field の一覧 ----

        FormatInfo& info(Node<Format> f) {
            auto [it, fresh] = infos.try_emplace(f.id());
            auto& out = it->second;
            if (!fresh) {
                return out;
            }
            out.fmt = f;
            std::vector<std::string> labels;
            if (auto r = scan(out, f.ref(a)->body, nullref, labels, 0, 0, false); !r) {
                out.bad = r.error();
            }
            for (auto& fi : out.fields) {
                if (!fi.base.empty()) {
                    out.by_base[fi.base].push_back(&fi);
                }
                field_infos[fi.field.id()] = &fi;
            }
            std::set<std::string> used;
            for (auto& [base, group] : out.by_base) {
                used.insert(base);
            }
            for (auto& [base, group] : out.by_base) {
                std::set<std::string_view> spelled;
                for (auto* fi : group) {
                    spelled.insert(name_of(a, fi->field));
                }
                if (spelled.size() > 1 && !out.bad) {
                    out.bad = LocError{group.back()->field, std::source_location::current(),
                                       std::format("fields {} and {} both have the name {} in a .ksy", *spelled.begin(), *spelled.rbegin(), base)};
                }
                if (group.size() == 1) {
                    continue;
                }
                // 腕の名前を、違いが付くまで内側から足す
                std::size_t most = 0;
                for (auto* fi : group) {
                    most = std::max(most, fi->labels.size());
                }
                for (std::size_t n = 1; n <= std::max<std::size_t>(most, 1); n++) {
                    std::set<std::string> ids;
                    for (auto* fi : group) {
                        fi->id = base;
                        for (std::size_t i = fi->labels.size() - std::min(n, fi->labels.size()); i < fi->labels.size(); i++) {
                            fi->id += "_" + fi->labels[i];
                        }
                        ids.insert(fi->id);
                    }
                    if (ids.size() == group.size() && std::ranges::none_of(ids, [&](auto& id) { return used.contains(id); })) {
                        used.insert(ids.begin(), ids.end());
                        most = 0;
                        break;
                    }
                }
                if (most != 0 && !out.bad) {
                    out.bad = LocError{group.back()->field, std::source_location::current(),
                                       std::format("the fields named {} cannot be told apart by the names of their arms", name_of(a, group.back()->field))};
                }
            }
            return out;
        }

        Node<Expr> conjunction(Node<Expr> l, Node<Expr> r) {
            return !l ? r : !r ? l : builder(r).bin(BinaryOp::logical_and, l, r, builder(r).bool_type());
        }

        expected<std::vector<Arm>> arms_of(Node<ConditionalExpr> c, bool* exhaustive = nullptr) {
            // 条件の節は 1 度だけ作る。states_at が節ごとに値を持つ
            auto it = arms_made.find(c.id());
            if (it == arms_made.end()) {
                bool all = false;
                MAYBE(made, make_arms(c, &all));
                it = arms_made.emplace(c.id(), std::pair{std::move(made), all}).first;
            }
            if (exhaustive) {
                *exhaustive = it->second.second;
            }
            return it->second.first;
        }

        expected<std::vector<Arm>> make_arms(Node<ConditionalExpr> c, bool* exhaustive) {
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "match without a value whose arms are tried in order: a .ksy cannot go back when an arm fails");
            }
            auto shape = lowering::classify_union(lc, c, [](auto, auto) { return false; });
            Node<ConditionalExpr> chain = c;
            bool distinct = false;
            if (auto m = c.as_any<Match>()) {
                chain = lowering::lower_match(lc, m);
                if (!chain) {
                    return unexpect_loc_error(c, "cannot turn this match into conditions");
                }
                std::set<std::string> seen;
                distinct = bool(m.ref(a)->condition);
                for (auto& blk : c.ref(a)->blocks) {
                    auto cs = blk.as_any<ConditionalStatement>();
                    if (!cs || is_default_cond(a, cs.ref(a)->condition)) {
                        continue;
                    }
                    auto any = strip_paren(a, cs.ref(a)->condition).as_any<OrCond>();
                    auto conds = any ? any.ref(a)->conds : std::vector{cs.ref(a)->condition};
                    for (auto& one : conds) {
                        auto v = const_int(a, tables, strip_paren(a, one));
                        distinct = distinct && v && seen.insert(v->text()).second;
                    }
                }
            }
            std::vector<Arm> out;
            Node<Expr> before;
            auto b = builder(c);
            auto blocks = chain.ref(a)->blocks;
            bool has_default = false;
            for (std::size_t i = 0; i < blocks.size(); i++) {
                auto cs = blocks[i].as_any<ConditionalStatement>();
                const bool is_default = !cs || is_default_cond(a, cs.ref(a)->condition);
                Node<Expr> cond = is_default ? Node<Expr>{} : cs.ref(a)->condition;
                has_default = has_default || is_default;
                std::string label = i < shape.arms.size() ? shape.arms[i].label : "";
                label = label == ".." || label.empty() ? "else" : snake("x" + label).substr(1);
                while (label.starts_with('_')) {
                    label.erase(0, 1);
                }
                Node<Expr> mine = cond;
                if (before && (is_default || !distinct)) {
                    mine = conjunction(b.not_(before, b.bool_type()), cond);
                }
                out.push_back({blocks[i].ref(a)->body, mine, label});
                if (cond) {
                    before = b.join(BinaryOp::logical_or, before, cond, b.bool_type());
                }
            }
            if (exhaustive) {
                auto m = c.as_any<Match>();
                *exhaustive = has_default || (m && lowering::is_exhaustive(lc, m));
            }
            return out;
        }

        expected<void> scan(FormatInfo& out, Node<Body> b, Node<Expr> guard, std::vector<std::string>& labels, std::uint32_t branch, std::size_t branch_arms, bool exhaustive) {
            if (!b) {
                return {};
            }
            for (auto s : std::vector(b.ref(a)->statements)) {
                if (auto f = s.as_any<Field>()) {
                    if (!is_layout_field(a, f) || f.ref(a)->type.as_any<StructUnionType>()) {
                        continue;
                    }
                    auto name = name_of(a, f);
                    auto id = name.empty() ? std::string() : value_id(name);
                    out.fields.push_back(FieldInfo{f, id, id, guard, labels, branch, branch_arms, exhaustive});
                }
                else if (auto c = s.as_any<ConditionalExpr>()) {
                    bool all = false;
                    MAYBE(list, arms_of(c, &all));
                    for (auto& arm : list) {
                        labels.push_back(arm.label);
                        MAYBE_VOID(ok, scan(out, arm.body, conjunction(guard, arm.condition), labels, c.id(), list.size(), all));
                        labels.pop_back();
                    }
                }
            }
            return {};
        }

        // ---- 型から決まる値の種類 ----

        Node<Type> bare(Node<Type> t) {
            return t ? strip_wrappers(a, t) : t;
        }

        static Val int_range(Val v, std::size_t bits, bool is_signed) {
            bits = bits == 0 || bits > 64 ? 64 : bits;
            v.lo = is_signed ? -power(bits - 1) : 0;
            v.hi = (is_signed ? power(bits - 1) : power(bits)) - 1;
            return v;
        }

        bool is_byte(Node<Type> t) {
            auto it = bare(t).as_any<IntType>();
            return it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed;
        }

        // 読んだ値の種類。1 bit の整数は `b1` で読むので、Kaitai では真偽値。
        expected<Val> read_kind(Node<Type> t, std::string text, NodeAny at) {
            Val v{std::move(text)};
            t = bare(t);
            if (auto it = t.as_any<IntType>()) {
                const auto bits = it.ref(a)->bit_size;
                v.k = bits == 1 && !it.ref(a)->is_signed ? Val::K::bit : Val::K::int_;
                return int_range(v, bits, it.ref(a)->is_signed);
            }
            if (auto et = t.as_any<EnumType>()) {
                v.k = Val::K::enum_;
                v.enum_id = et.ref(a)->base.id();
                auto it = bare(et.ref(a)->base.ref(a)->base_type).as_any<IntType>();
                return int_range(v, it ? it.ref(a)->bit_size : 64, it && it.ref(a)->is_signed);
            }
            if (t.as_any<FloatType>()) {
                v.k = Val::K::float_;
                return v;
            }
            if (t.as_any<BoolType>()) {
                return truth(v.text, prec_atom);
            }
            if (t.as_any<StrLiteralType>()) {
                v.k = Val::K::bytes;
                return v;
            }
            if (auto arr = t.as_any<ArrayType>()) {
                v.k = is_byte(arr.ref(a)->element_type) ? Val::K::bytes : Val::K::array;
                v.element = arr.ref(a)->element_type;
                return v;
            }
            if (t.as_any<StructType>()) {
                v.k = Val::K::struct_;
                return v;
            }
            return unexpect_loc_error(at, "a value of type {} in an expression", t ? kind_text(t.type()) : "unknown");
        }

        // 腕の中に同じ名前で並ぶ field を、1 つの値として選べるか。
        expected<Val> merged_kind(const std::vector<FieldInfo*>& group, NodeAny at) {
            std::optional<Val> out;
            std::uint32_t struct_id = 0;
            for (auto* fi : group) {
                auto t = bare(fi->field.ref(a)->type);
                MAYBE(v, read_kind(t, group[0]->base, at));
                if (v.k == Val::K::array) {
                    return unexpect_loc_error(at, "{} is an array in more than one arm, and a .ksy cannot choose between arrays", name_of(a, fi->field));
                }
                auto s = format_of(a, t);
                if (!out) {
                    out = v;
                    struct_id = s ? s.id() : 0;
                    continue;
                }
                auto number = [](const Val& x) { return x.k == Val::K::int_ || x.k == Val::K::bit; };
                if (number(*out) && number(v)) {
                    out->k = out->k == v.k ? v.k : Val::K::int_;
                }
                else if (out->k != v.k || out->enum_id != v.enum_id || struct_id != (s ? s.id() : 0)) {
                    return unexpect_loc_error(at, "{} has different types in the arms, and an expression of a .ksy cannot choose between them", name_of(a, fi->field));
                }
                out->lo = std::min(out->lo, v.lo);
                out->hi = std::max(out->hi, v.hi);
            }
            return *out;
        }

        // field を指す式。text は受け手 (`header.`) を含まない。
        expected<Val> field_value(Node<Field> f, NodeAny at) {
            if (hidden == f && receivers.back() == receivers.front()) {
                return unexpect_loc_error(at, "{} in a condition that ends it", name_of(a, f));
            }
            std::vector<FieldInfo*> group;
            MAYBE(found, group_of(f, at));
            group = std::move(found);
            Val v;
            if (group.size() == 1) {
                MAYBE(one, read_kind(group[0]->field.ref(a)->type, group[0]->id, at));
                v = one;
                if (v.k == Val::K::enum_) {
                    v.raw_field = group[0]->field.id();
                    if (auto it = uses.raw.find(v.raw_field); it != uses.raw.end()) {
                        v.raw = receivers.back() + it->second;
                    }
                }
            }
            else {
                MAYBE(all, merged_kind(group, at));
                v = all;
            }
            v.text = receivers.back() + v.text;
            return v;
        }

        // f が指す、実際に読む field。
        expected<std::vector<FieldInfo*>> group_of(Node<Field> f, NodeAny at) {
            std::vector<FieldInfo*> out;
            std::vector<Node<Field>> stack{f};
            while (!stack.empty()) {
                auto cur = stack.back();
                stack.pop_back();
                if (auto it = straight.placed.find(cur.id()); it != straight.placed.end()) {
                    stack.insert(stack.end(), it->second.rbegin(), it->second.rend());
                    continue;
                }
                if (auto u = cur.ref(a)->type.as_any<UnionType>()) {
                    for (auto& cand : u.ref(a)->candidates) {
                        if (auto cf = cand.ref(a)->field) {
                            stack.push_back(cf);
                        }
                    }
                    continue;
                }
                auto it = field_infos.find(cur.id());
                if (it == field_infos.end()) {
                    auto owner = owner_of(cur);
                    if (!owner) {
                        return unexpect_loc_error(at, "{} is not a field of a format", name_of(a, cur));
                    }
                    info(owner);
                    it = field_infos.find(cur.id());
                    if (it == field_infos.end()) {
                        return unexpect_loc_error(at, "{} is not read by its format", name_of(a, cur));
                    }
                }
                if (std::ranges::find(out, it->second) == out.end()) {
                    out.push_back(it->second);
                }
            }
            if (out.empty()) {
                return unexpect_loc_error(at, "{} is not read in any arm", name_of(a, f));
            }
            return out;
        }

        std::map<std::uint32_t, Node<Format>> owners;
        Node<Format> owner_of(Node<Field> f) {
            if (owners.empty()) {
                std::vector<Node<Format>> all;
                each_node<Format>(a, [&](Node<Format> x) { all.push_back(x); });
                auto walk = [&](auto&& self, Node<Format> owner, Node<Body> b) -> void {
                    if (!b) {
                        return;
                    }
                    for (auto& s : b.ref(a)->statements) {
                        if (auto g = s.as_any<Field>()) {
                            owners[g.id()] = owner;
                        }
                        else if (auto c = s.as_any<ConditionalExpr>()) {
                            for (auto& blk : c.ref(a)->blocks) {
                                self(self, owner, blk.ref(a)->body);
                            }
                        }
                    }
                };
                for (auto x : all) {
                    walk(walk, x, x.ref(a)->body);
                }
            }
            auto it = owners.find(f.id());
            return it == owners.end() ? Node<Format>{} : it->second;
        }

        // ---- 式 ----

        // ksc の Java は、名前の無い番号の enum を null にし、`.to_i` で例外になる。番号は、enum にする前の項目から取る。
        Val as_int(Val v) {
            if (v.k != Val::K::enum_ || !v.raw_field) {
                return ::as_int(v);
            }
            uses.changed |= uses.numbers.insert(v.raw_field).second;
            if (!uses.raw.contains(v.raw_field)) {
                return ::as_int(v);
            }
            v.text = std::exchange(v.raw, {});
            v.raw_field = 0;
            v.k = Val::K::int_;
            v.enum_id = 0;
            return v;
        }

        Node<Statement> target_of(Node<Ident> name) {
            auto* r = tables.table<Resolution>().get(name);
            return r ? r->target : Node<Statement>{};
        }

        expected<Val> int_value(Node<Expr> e) {
            MAYBE(v, expr(e));
            v = as_int(v);
            if (v.k != Val::K::int_) {
                return unexpect_loc_error(e, "a value that is not an integer is used as one");
            }
            return v;
        }

        expected<Val> condition(Node<Expr> e) {
            return with_states_of(e, [&] { return condition_now(e); });
        }

        expected<Val> condition_now(Node<Expr> e) {
            MAYBE(v, expr(e));
            if (v.k == Val::K::int_) {
                if (folding && v.lo == v.hi) {
                    return truth(v.lo != 0 ? "true" : "false", prec_atom);
                }
                return truth(place(v, prec_arith) + " != 0", prec_compare);
            }
            if (v.k != Val::K::bool_ && v.k != Val::K::bit) {
                return unexpect_loc_error(e, "a value that is not a bool is used as a condition");
            }
            v.k = Val::K::bool_;
            return v;
        }

        // x が在る事。field を囲む腕の条件そのもの。
        expected<Val> is_available(Node<Expr> target, Node<Available> av) {
            target = strip_paren(a, target);
            Node<Ident> name;
            Node<Expr> base;
            if (auto r = target.as_any<Reference>()) {
                name = r.ref(a)->name;
            }
            else if (auto m = target.as_any<MemberAccess>()) {
                name = m.ref(a)->member;
                base = strip_paren(a, m.ref(a)->base);
            }
            auto f = name ? target_of(name).as_any<Field>() : Node<Field>{};
            if (!f) {
                return unexpect_loc_error(target, "available() of something that is not a field");
            }
            const bool own = !base || base.as_any<Self>();
            if (av && av.ref(a)->selected_type) {
                if (!own) {
                    return unexpect_loc_error(av, "available() with a type, of a field of another format");
                }
                MAYBE(low, lowering::lower_available(lc, av));
                return condition(low);
            }
            MAYBE(group, group_of(f, target));
            std::string prefix = receivers.back();
            if (!own) {
                MAYBE(b, expr(base));
                prefix = place(b, prec_atom) + ".";
            }
            receivers.push_back(prefix);
            auto out = truth("false", prec_atom);
            for (auto* fi : group) {
                if (!fi->guard) {
                    out = truth("true", prec_atom);
                    break;
                }
                auto one = condition(fi->guard);
                if (!one) {
                    receivers.pop_back();
                    return one;
                }
                out = either(out, *one);
            }
            receivers.pop_back();
            return out;
        }

        Val constant(const ConstInt& n) {
            const Wide v = n.negative ? -Wide(n.magnitude) : Wide(n.magnitude);
            return Val{n.text(), Val::K::int_, n.negative ? prec_arith : prec_atom, 0, v, v};
        }

        std::pair<std::size_t, bool> int_width(Node<Type> t) {
            t = bare(t);
            if (auto u = t.as_any<UnionType>()) {
                t = bare(u.ref(a)->common_type);
            }
            if (auto et = t.as_any<EnumType>()) {
                t = bare(et.ref(a)->base.ref(a)->base_type);
            }
            auto it = t.as_any<IntType>();
            return it ? std::pair{std::size_t(it.ref(a)->bit_size), bool(it.ref(a)->is_signed)} : std::pair{std::size_t(0), false};
        }

        static Val ranged(std::string text, Wide lo, Wide hi, bool overflow) {
            Val v{std::move(text), Val::K::int_, prec_arith};
            v.lo = overflow ? -(Wide(1) << 126) : lo;
            v.hi = overflow ? Wide(1) << 126 : hi;
            return v;
        }

        static Val number(Wide v) {
            return Val{.text = decimal(v), .prec = v < 0 ? prec_arith : prec_atom, .lo = v, .hi = v, .boxed = false};
        }

        // 数どうしの計算。「整数を 7 bit ずつ」で、回ごとの式に残る物を減らす
        static std::optional<Val> fold(BinaryOp op, const Val& l, const Val& r) {
            const bool shift = op == BinaryOp::left_logical_shift || op == BinaryOp::left_arithmetic_shift || op == BinaryOp::right_logical_shift || op == BinaryOp::right_arithmetic_shift;
            if (r.lo != r.hi) {
                return std::nullopt;
            }
            if (shift && r.lo == 0) {
                return l;
            }
            if (l.lo != l.hi || (shift && (r.lo < 0 || r.lo > 63))) {
                return std::nullopt;
            }
            const auto x = l.lo, y = r.lo;
            Wide z = 0;
            switch (op) {
                case BinaryOp::add:
                    return number(x + y);
                case BinaryOp::sub:
                    return number(x - y);
                case BinaryOp::mul:
                    return __builtin_mul_overflow(x, y, &z) ? std::nullopt : std::optional(number(z));
                case BinaryOp::left_logical_shift:
                case BinaryOp::left_arithmetic_shift:
                    return __builtin_mul_overflow(x, power(std::size_t(y)), &z) ? std::nullopt : std::optional(number(z));
                case BinaryOp::right_logical_shift:
                case BinaryOp::right_arithmetic_shift:
                    return number(x >> int(y));
                case BinaryOp::bit_and:
                    return number(x & y);
                case BinaryOp::bit_or:
                    return number(x | y);
                case BinaryOp::bit_xor:
                    return number(x ^ y);
                default:
                    return std::nullopt;
            }
        }

        bool folding = false;  // 数どうしの計算と比較を、式に残さない

        expected<Val> arithmetic(BinaryOp op, Val l, Val r, NodeAny at) {
            l = as_int(l);
            r = as_int(r);
            if (auto v = folding ? fold(op, l, r) : std::nullopt) {
                return *v;
            }
            MAYBE(v, arithmetic_text(op, l, r, at));
            const bool shift = op == BinaryOp::left_logical_shift || op == BinaryOp::left_arithmetic_shift || op == BinaryOp::right_logical_shift || op == BinaryOp::right_arithmetic_shift;
            const bool keeps_sign = op == BinaryOp::div || op == BinaryOp::mod || op == BinaryOp::right_logical_shift || op == BinaryOp::right_arithmetic_shift;
            auto w = std::max(width_of(v.lo, v.hi), width_of(l.lo, l.hi));
            if (!shift) {
                w = std::max(w, width_of(r.lo, r.hi));
            }
            if (width_of(v.lo, v.hi) == Val::Width::any && (shift || w != Val::Width::u8 || is_literal(l) || is_literal(r))) {
                w = std::max(l.width, shift ? Val::Width::any : r.width);  // 結果が収まるなら、読んだ型のままで足りる
            }
            if (op == BinaryOp::sub && v.lo < 0 && ((l.computed && l.width == Val::Width::any) || (r.computed && r.width == Val::Width::any))) {
                w = std::max(w, Val::Width::s8);  // C++ では、符号の無い型のまま引くと負にならない
            }
            if (w == Val::Width::u8 && keeps_sign && (l.lo < 0 || (!shift && r.lo < 0))) {
                w = Val::Width::s8;
            }
            if (w != Val::Width::any) {
                l = operand(l, w);
                r = shift ? r : operand(r, w);
                if (is_literal(l) && (shift || is_literal(r))) {
                    l = as_width(l, w);
                }
                MAYBE(wide, arithmetic_text(op, l, r, at));
                v = wide;
            }
            v.width = w == Val::Width::any ? std::max(width_of(l.lo, l.hi), shift ? Val::Width::any : width_of(r.lo, r.hi)) : w;
            v.width = v.width == Val::Width::u8 ? v.width : w;  // u8 の field から取った物は、小さくても u8 の型
            v.computed = true;
            v.boxed = false;
            return v;
        }

        expected<Val> arithmetic_text(BinaryOp op, const Val& l, const Val& r, NodeAny at) {
            const auto L = place(l, prec_atom);
            const auto R = place(r, prec_atom);
            auto corners = [&](auto&& f, std::string text) {
                Wide lo = 0, hi = 0;
                bool first = true, over = false;
                for (auto x : {l.lo, l.hi}) {
                    for (auto y : {r.lo, r.hi}) {
                        Wide z = 0;
                        over = f(x, y, &z) || over;
                        lo = first ? z : std::min(lo, z);
                        hi = first ? z : std::max(hi, z);
                        first = false;
                    }
                }
                return ranged(std::move(text), lo, hi, over);
            };
            switch (op) {
                case BinaryOp::add:
                    return corners([](Wide x, Wide y, Wide* z) { return __builtin_add_overflow(x, y, z); }, L + " + " + R);
                case BinaryOp::sub:
                    return corners([](Wide x, Wide y, Wide* z) { return __builtin_sub_overflow(x, y, z); }, L + " - " + R);
                case BinaryOp::mul:
                    return corners([](Wide x, Wide y, Wide* z) { return __builtin_mul_overflow(x, y, z); }, L + " * " + R);
                case BinaryOp::left_logical_shift:
                case BinaryOp::left_arithmetic_shift:
                    return corners([](Wide x, Wide y, Wide* z) { return y < 0 || y > 63 || __builtin_mul_overflow(x, power(std::size_t(y)), z); }, L + " << " + R);
                case BinaryOp::right_logical_shift:
                case BinaryOp::right_arithmetic_shift:
                    if (r.lo < 0) {
                        return unexpect_loc_error(at, "shift by a value that may be negative");
                    }
                    if (r.lo == r.hi && r.lo > 0 && r.lo < 64 && l.lo >= 0 && width_of(l.lo, l.hi) == Val::Width::u8) {
                        // 符号の無い型の無い言語では、上の bit が 1 の時に 1 が入ってくる
                        const auto rest = l.hi >> int(r.lo);
                        return ranged(std::format("({} >> {}) & 0x{:x}", L, R, std::uint64_t(rest)), 0, rest, false);
                    }
                    return ranged(L + " >> " + R, std::min<Wide>(l.lo, 0), std::max<Wide>(l.hi, 0), false);
                case BinaryOp::bit_and:
                    if (l.lo >= 0 || r.lo >= 0) {
                        auto hi = l.lo < 0 ? r.hi : r.lo < 0 ? l.hi : std::min(l.hi, r.hi);
                        return ranged(L + " & " + R, 0, hi, false);
                    }
                    return ranged(L + " & " + R, -power(63), power(63) - 1, false);
                case BinaryOp::bit_or:
                case BinaryOp::bit_xor: {
                    const auto text = L + (op == BinaryOp::bit_or ? " | " : " ^ ") + R;
                    if (l.lo < 0 || r.lo < 0) {
                        // 両方が n bit の符号つきに入るなら、結果も入る
                        std::size_t n = 0;
                        while (n < 64 && (std::min(l.lo, r.lo) < -power(n) || std::max(l.hi, r.hi) >= power(n))) {
                            n++;
                        }
                        return ranged(text, -power(n), power(n) - 1, false);
                    }
                    Wide hi = 1;
                    while (hi <= std::max(l.hi, r.hi)) {
                        hi <<= 1;
                    }
                    return ranged(text, 0, hi - 1, false);
                }
                case BinaryOp::div:
                case BinaryOp::mod: {
                    const char* sign = op == BinaryOp::div ? " / " : " % ";
                    if (l.lo >= 0 && r.lo >= 0) {
                        return ranged(L + sign + R, 0, op == BinaryOp::div ? l.hi : std::min(l.hi, r.hi), false);
                    }
                    // Kaitai の割り算は、言語によって小さい方に丸める。大きさで割ってから符号を付ける。
                    auto size = [](const Val& v, const std::string& t) { return v.lo >= 0 ? t : v.hi <= 0 ? "(-" + t + ")" : std::format("({} < 0 ? -{} : {})", t, t, t); };
                    auto quotient = size(l, L) + sign + size(r, R);
                    std::string negative = l.lo >= 0 ? "" : L + " < 0";
                    if (op == BinaryOp::div && r.lo < 0) {
                        negative = l.lo >= 0 ? R + " < 0" : std::format("({} < 0) != ({} < 0)", L, R);
                    }
                    const auto bound = std::max(l.hi, -l.lo);
                    if (negative.empty()) {
                        return ranged(quotient, 0, bound, false);
                    }
                    auto v = ranged(std::format("({} ? -({}) : {})", negative, quotient, quotient), -bound, bound, false);
                    v.prec = prec_atom;
                    return v;
                }
                default:
                    return unexpect_loc_error(at, "operator {} is not supported in a .ksy", to_string(op, 1));
            }
        }

        expected<Val> compare(BinaryOp op, Val l, Val r, NodeAny at) {
            const std::string sign = to_string(op, 1);
            const bool equality = op == BinaryOp::equal || op == BinaryOp::not_equal;
            auto out = [&](const Val& x, const Val& y) { return truth(place(x, prec_arith) + " " + sign + " " + place(y, prec_arith), prec_compare); };
            if (l.k == Val::K::bytes && r.k == Val::K::bytes && equality) {
                return out(l, r);
            }
            if (l.k == Val::K::float_ || r.k == Val::K::float_) {
                if (l.k != r.k && !(l.k == Val::K::int_ && l.lo == l.hi) && !(r.k == Val::K::int_ && r.lo == r.hi)) {
                    return unexpect_loc_error(at, "`{}` between a floating point value and an integer", sign);
                }
                return out(l, r);
            }
            for (auto [x, y] : {std::pair{&l, &r}, std::pair{&r, &l}}) {
                // `flag == 1`、`cond == true`
                const bool logical = x->k == Val::K::bit || x->k == Val::K::bool_;
                const bool known = y->k == Val::K::bool_ ? y->text == "true" || y->text == "false" : y->k == Val::K::int_ && y->lo == y->hi && (y->lo == 0 || y->lo == 1);
                if (logical && known && equality && (x->k == Val::K::bit || y->k == Val::K::bool_)) {
                    const bool one = y->k == Val::K::bool_ ? y->text == "true" : y->lo == 1;
                    x->k = Val::K::bool_;
                    return one == (op == BinaryOp::equal) ? *x : not_(*x);
                }
            }
            if (equality && ((l.k == Val::K::bool_ && r.k == Val::K::bool_) || (l.k == Val::K::enum_ && r.k == Val::K::enum_ && l.enum_id == r.enum_id))) {
                return out(l, r);
            }
            l = as_int(l);
            r = as_int(r);
            if (l.k != Val::K::int_ || r.k != Val::K::int_) {
                return unexpect_loc_error(at, "`{}` between values that a .ksy cannot compare", sign);
            }
            if (folding && l.lo == l.hi && r.lo == r.hi) {
                const auto x = l.lo, y = r.lo;
                const bool ok = op == BinaryOp::equal ? x == y : op == BinaryOp::not_equal ? x != y : op == BinaryOp::less ? x < y : op == BinaryOp::less_or_eq ? x <= y : op == BinaryOp::grater ? x > y : x >= y;
                return truth(ok ? "true" : "false", prec_atom);
            }
            if (equality && l.boxed && r.boxed && !is_literal(l) && !is_literal(r)) {
                const auto w = std::max({width_of(l.lo, l.hi), width_of(r.lo, r.hi), Val::Width::s8});
                l = as_width(l, w);
                r = w == Val::Width::u8 ? as_width(r, w) : r;
            }
            return out(l, r);
        }

        expected<Val> choose(const Val& cond, Val x, Val y, NodeAny at) {
            if (cond.text == "true" || y.k == Val::K::none) {
                return x;
            }
            if (cond.text == "false" || x.k == Val::K::none) {
                return y;
            }
            if (x.k == Val::K::bool_ && y.k == Val::K::bool_) {
                if (x.text == "true" || x.text == "false" || y.text == "true" || y.text == "false") {
                    return either(both(cond, x), both(not_(cond), y));
                }
            }
            if (x.k != y.k || x.enum_id != y.enum_id) {
                x = as_int(x);
                y = as_int(y);
            }
            if (x.k != y.k || x.k == Val::K::array) {
                return unexpect_loc_error(at, "the two sides of a choice have different types, or are arrays");
            }
            const auto lo = std::min(x.lo, y.lo);
            const auto hi = std::max(x.hi, y.hi);
            if (x.k == Val::K::int_ && (!x.boxed || !y.boxed || lo < 0)) {
                const auto w = std::max({width_of(lo, hi), x.width, y.width});
                x = operand(x, w);
                y = operand(y, w);
            }
            Val v = x;
            v.text = std::format("({} ? {} : {})", cond.text, x.text, y.text);
            v.prec = prec_atom;
            v.lo = lo;
            v.hi = hi;
            v.computed = true;
            v.boxed = x.boxed && y.boxed;
            v.width = std::max(x.width, y.width);
            return v;
        }

        std::set<std::uint32_t> implicit_open;

        expected<Val> expr(Node<Expr> e) {
            if (!e) {
                return unexpect_loc_error(e, "missing expression");
            }
            if (auto* low = tables.table<LoweredImplicitInt>().get(e); low && low->expr && !implicit_open.contains(e.id())) {
                implicit_open.insert(e.id());
                auto r = expr(low->expr);
                implicit_open.erase(e.id());
                return r;
            }
            if (states_at.contains(e.id()) && !in_states_of.contains(e.id())) {
                return with_states_of(e, [&] { return expr(e); });
            }
            if (auto p = e.as_any<Paren>()) {
                return expr(p.ref(a)->expr);
            }
            if (auto id = e.as_any<Identity>()) {
                return expr(id.ref(a)->expr);
            }
            if (auto lit = e.as_any<IntLiteral>()) {
                auto n = const_int(a, tables, e);
                if (!n) {
                    return unexpect_loc_error(e, "integer literal that does not fit in 64 bits");
                }
                auto v = constant(*n);
                if (auto& raw = lit.ref(a)->value; raw.size() > 2 && (raw.starts_with("0x") || raw.starts_with("0b"))) {
                    v.text = raw;
                }
                return v;
            }
            if (auto ch = e.as_any<CharLiteral>()) {
                return constant({ch.ref(a)->code, false});
            }
            if (auto lit = e.as_any<BoolLiteral>()) {
                return truth(lit.ref(a)->value ? "true" : "false", prec_atom);
            }
            if (auto* v = decided_arm(tables, e); v && v->kind == EvalKind::boolean) {
                return truth(v->boolean ? "true" : "false", prec_atom);
            }
            if (auto lit = e.as_any<StrLiteral>()) {
                std::string s;
                if (!futils::base64::decode(lit.ref(a)->binary_value, s)) {
                    return unexpect_loc_error(e, "string literal that cannot be decoded");
                }
                return Val{s.empty() ? "[].as<bytes>" : byte_list(s), Val::K::bytes};
            }
            if (auto w = e.as_any<WithReceiver>()) {
                MAYBE(recv, expr(w.ref(a)->receiver));
                receivers.push_back(place(recv, prec_atom) + ".");
                auto r = expr(w.ref(a)->expr);
                receivers.pop_back();
                return r;
            }
            if (auto r = e.as_any<Reference>()) {
                return reference(e, r.ref(a)->name);
            }
            if (auto m = e.as_any<MemberAccess>()) {
                return member(m);
            }
            if (auto bin = e.as_any<Binary>()) {
                return binary(bin);
            }
            if (auto u = e.as_any<Unary>()) {
                if (auto n = const_int(a, tables, e)) {
                    return constant(*n);
                }
                MAYBE(v, expr(u.ref(a)->target));
                if (u.ref(a)->op == UnaryOp::not_) {
                    if (v.k == Val::K::bool_ || v.k == Val::K::bit) {
                        auto n = not_(v);
                        n.k = v.k;
                        return n;
                    }
                    v = as_int(v);
                    auto [bits, is_signed] = int_width(e.ref(a)->type);
                    if (v.k != Val::K::int_ || is_signed || v.lo < 0) {
                        return unexpect_loc_error(e, "`~` of this value");
                    }
                    bits = bits ? bits : 64;
                    v = operand(v, bits == 64 ? Val::Width::u8 : width_of(0, power(bits) - 1));
                    auto out = Val{std::format("{} ^ 0x{:x}", place(v, prec_atom), bits == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << bits) - 1), Val::K::int_, prec_arith};
                    out.width = v.width;
                    out.computed = true;
                    out.boxed = false;
                    return int_range(out, bits, false);
                }
                if (v.k == Val::K::float_) {
                    v.text = "-" + place(v, prec_atom);
                    v.prec = prec_arith;
                    return v;
                }
                v = as_int(v);
                if (v.k != Val::K::int_) {
                    return unexpect_loc_error(e, "`-` of a value that is not a number");
                }
                auto [bits, is_signed] = int_width(e.ref(a)->type);
                // 符号の無い型のまま負にしない
                v = operand(v, std::max(width_of(-v.hi, std::max(v.hi, -v.lo)), Val::Width::s8));
                auto out = ranged("-" + place(v, prec_atom), -v.hi, -v.lo, false);
                out.width = v.width;
                out.computed = true;
                out.boxed = false;
                return wrapped(out, bits, is_signed);
            }
            if (auto av = e.as_any<Available>()) {
                return is_available(av.ref(a)->target, av);
            }
            if (auto sz = e.as_any<Sizeof>()) {
                auto t = sizeof_type(a, tables, sz);
                auto* size = t ? tables.table<TypeSize>().get(t) : nullptr;
                if (!size || size->kind != SizeKind::fixed || size->bits % 8 != 0) {
                    return unexpect_loc_error(e, "sizeof of a type without a fixed byte size");
                }
                return constant({size->bits / 8, false});
            }
            if (auto ix = e.as_any<Index>()) {
                MAYBE(b, expr(ix.ref(a)->base));
                MAYBE(i, int_value(ix.ref(a)->index));
                const auto text = std::format("{}[{}]", place(b, prec_atom), i.text);
                if (b.k == Val::K::bytes) {
                    return int_range(Val{text}, 8, false);
                }
                if (b.k != Val::K::array) {
                    return unexpect_loc_error(e, "index of a value that is not an array");
                }
                auto inner = bare(b.element).as_any<ArrayType>();
                return read_kind(b.element, inner && !is_byte(inner.ref(a)->element_type) ? text + ".items" : text, e);
            }
            if (auto c = e.as_any<Cond>()) {
                MAYBE(cond, condition(c.ref(a)->cond));
                MAYBE(x, expr(c.ref(a)->then));
                MAYBE(y, expr(c.ref(a)->els));
                return choose(cond, x, y, e);
            }
            if (auto c = e.as_any<Cast>()) {
                return cast(e, c.ref(a)->arguments, c.ref(a)->type);
            }
            if (auto it = replaced.find(e.id()); it != replaced.end()) {
                return it->second;
            }
            if (auto it = straight.gets.find(e.id()); it != straight.gets.end()) {
                return read_value(it->second, e);
            }
            if (auto c = e.as_any<Call>()) {
                auto ref = strip_paren(a, c.ref(a)->callee).as_any<Reference>();
                if (ref && target_of(ref.ref(a)->name).as_any<Enum>() && e.ref(a)->type) {
                    return cast(e, c.ref(a)->arguments, e.ref(a)->type);
                }
                return call(c);
            }
            return unexpect_loc_error(e, "{} cannot be written as an expression of a .ksy", kind_text(e.type()));
        }

        expected<Val> reference(Node<Expr> e, Node<Ident> name) {
            auto target = target_of(name);
            if (!target) {
                return unexpect_loc_error(e, "undefined name {}", ident_text(a, name));
            }
            if (auto it = replaced.find(target.id()); it != replaced.end()) {
                return it->second;
            }
            if (auto f = target.as_any<Field>()) {
                return field_value(f, e);
            }
            if (auto def = target.as_any<VariableDefinition>()) {
                return variable(def, e);
            }
            if (target.as_any<StateVariable>()) {
                return unexpect_loc_error(e, "state variable {} as a whole: only its fields can be used in a .ksy", ident_text(a, name));
            }
            return unexpect_loc_error(e, "name referring to {}", kind_text(target.type()));
        }

        std::set<std::uint32_t> open_variables;

        // fn decode が読んだ、.bgn では field でない値
        expected<Val> read_value(Node<Field> f, NodeAny at) {
            receivers.push_back(receivers.front());
            auto v = field_value(f, at);
            receivers.pop_back();
            return v;
        }

        expected<Val> variable(Node<VariableDefinition> def, NodeAny at) {
            if (auto it = straight.variables.find(def.id()); it != straight.variables.end()) {
                return read_value(it->second, at);
            }
            if (format) {
                auto& vars = info(format).variables;
                if (auto it = vars.find(def.id()); it != vars.end()) {
                    auto v = it->second.second;
                    v.text = receivers.front() + it->second.first;
                    v.prec = prec_atom;
                    return v;
                }
            }
            if (is_reassigned(def)) {
                return unexpect_loc_error(at, "variable {} is assigned to again, and a value of a .ksy cannot change", name_of(a, def));
            }
            if (states_at.contains(def.id()) && !in_states_of.contains(def.id())) {
                return with_states_of(def, [&] { return variable(def, at); });
            }
            if (!open_variables.insert(def.id()).second) {
                return unexpect_loc_error(at, "constant {} refers to itself", name_of(a, def));
            }
            auto n = const_int(a, tables, def.ref(a)->value);
            auto v = n ? expected<Val>(constant(*n)) : expr(def.ref(a)->value);
            if (auto t = bare(def.ref(a)->value.ref(a)->type).as_any<EnumType>(); n && t) {
                v = expr(def.ref(a)->value);
            }
            open_variables.erase(def.id());
            return v;
        }

        expected<Val> member(Node<MemberAccess> m) {
            auto mr = m.ref(a);
            auto base = strip_paren(a, mr->base);
            auto name = ident_text(a, mr->member);
            if (auto ref = base.as_any<Reference>()) {
                if (auto en = target_of(ref.ref(a)->name).as_any<Enum>()) {
                    return enum_member(en, name, m);
                }
            }
            if (auto sp = base.as_any<SpecialLiteral>()) {
                if (sp.ref(a)->kind == SpecialLiteralKind::input_ && name == "offset") {
                    if (!bit_at.contains(0) || bit_at.size() != 1) {
                        return unexpect_loc_error(m, "input.offset in the middle of a byte");
                    }
                    reads_position = true;
                    return int_range(Val{"_io.pos"}, 63, false);
                }
                return unexpect_loc_error(m, "{} is not supported by nast2kaitai", unparse_node(a, m));
            }
            if (auto constant_value = imported_constant(a, tables, m)) {
                return expr(constant_value);
            }
            if (auto lowered = lowering::lower_enum_is_defined(lc, m)) {
                return expr(lowered);
            }
            auto target = target_of(mr->member);
            if (auto en = target.as_any<EnumMember>()) {
                return enum_member(en.ref(a)->belong, name, m);
            }
            if (base.as_any<Self>()) {
                if (auto f = target.as_any<Field>(); f && !replaced.contains(f.id())) {
                    return field_value(f, m);
                }
                return reference(m, mr->member);
            }
            if (auto key = state_key(m)) {
                return state_value(*key, m);
            }
            MAYBE(b, expr(mr->base));
            if (name == "length" && (b.k == Val::K::bytes || b.k == Val::K::array)) {
                return int_range(Val{place(b, prec_atom) + ".size"}, 32, false);
            }
            if (auto f = target.as_any<Field>()) {
                receivers.push_back(place(b, prec_atom) + ".");
                auto v = field_value(f, m);
                receivers.pop_back();
                return v;
            }
            return unexpect_loc_error(m, "member {} is not supported by nast2kaitai", unparse_node(a, m));
        }

        expected<Val> binary(Node<Binary> bin) {
            auto br = bin.ref(a);
            const auto op = br->op;
            if (op == BinaryOp::equal || op == BinaryOp::not_equal) {
                if (auto lowered = lowering::lower_range_compare(lc, bin)) {
                    return expr(lowered);
                }
            }
            if (op == BinaryOp::logical_and || op == BinaryOp::logical_or) {
                MAYBE(l, condition(br->left));
                MAYBE(r, condition(br->right));
                return op == BinaryOp::logical_and ? both(l, r) : either(l, r);
            }
            MAYBE(l, expr(br->left));
            MAYBE(r, expr(br->right));
            switch (op) {
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq:
                    return compare(op, l, r, bin);
                default:
                    break;
            }
            if (l.k == Val::K::float_ || r.k == Val::K::float_) {
                return unexpect_loc_error(bin, "`{}` of floating point values is not supported by nast2kaitai", to_string(op, 1));
            }
            for (auto* v : {&l, &r}) {
                if (v->k == Val::K::bytes || v->k == Val::K::array || v->k == Val::K::struct_) {
                    return unexpect_loc_error(bin, "`{}` of values that are not numbers", to_string(op, 1));
                }
            }
            auto [bits, is_signed] = int_width(br->type);
            if (!bits) {
                auto [lb, ls] = int_width(br->left.ref(a)->type);
                auto [rb, rs] = int_width(br->right.ref(a)->type);
                bits = std::max(lb, rb);
                is_signed = ls || rs;
                if (!bits) {
                    if (auto n = const_int(a, tables, bin)) {
                        return constant(*n);
                    }
                    bits = 64;
                }
            }
            MAYBE(v, arithmetic(op, l, r, bin));
            return wrapped(v, bits, is_signed);
        }

        expected<Val> cast(Node<Expr> e, Node<Arguments> args, Node<Type> to) {
            if (!args || args.ref(a)->arguments.size() != 1) {
                return unexpect_loc_error(e, "conversion with other than one argument");
            }
            auto value = args.ref(a)->arguments[0].ref(a)->value;
            to = bare(to);
            MAYBE(v, expr(value));
            if (to.as_any<BoolType>()) {
                return condition(value);
            }
            if (auto en = to.as_any<EnumType>()) {
                v = as_int(v);
                if (v.k != Val::K::int_) {
                    return unexpect_loc_error(e, "conversion of a value that is not an integer to an enum");
                }
                auto [bits, is_signed] = int_width(to);
                return wrapped(v, bits, is_signed);  // 比べる所では整数どうしになる
            }
            if (to.as_any<IntType>()) {
                if (v.k == Val::K::float_) {
                    return unexpect_loc_error(e, "conversion of a floating point value to an integer is not supported by nast2kaitai");
                }
                v = as_int(v);
                if (v.k != Val::K::int_) {
                    return unexpect_loc_error(e, "conversion of a value that is not a number to an integer");
                }
                auto [bits, is_signed] = int_width(to);
                return wrapped(v, bits, is_signed);
            }
            auto have = bare(value.ref(a)->type);
            if ((v.k == Val::K::bytes && to.as_any<ArrayType>() && is_byte(to.as_any<ArrayType>().ref(a)->element_type)) ||
                (v.k == Val::K::struct_ && format_of(a, to) && format_of(a, to) == format_of(a, have))) {
                return v;
            }
            return unexpect_loc_error(e, "conversion to {} is not supported by nast2kaitai", unparse_node(a, to));
        }

        // ---- fn: 本体を 1 つの式にする ----

        struct Rest {
            Node<Body> body;
            std::size_t index = 0;
        };

        expected<Val> run(Node<Function> fn, std::vector<Rest> rest, bool is_bool) {
            for (;;) {
                if (rest.empty()) {
                    if (is_bool) {
                        return unexpect_loc_error(fn, "fn {} may end without returning a value", name_of(a, fn));
                    }
                    return Val{"0", Val::K::none};
                }
                auto& top = rest.back();
                if (!top.body || top.index >= top.body.ref(a)->statements.size()) {
                    rest.pop_back();
                    continue;
                }
                auto s = top.body.ref(a)->statements[top.index++];
                if (auto c = s.as_any<ConditionalExpr>()) {
                    MAYBE(list, arms_of_fn(c));
                    MAYBE_VOID(ok, fn_reads(fn, c));
                    auto out = Val{"", Val::K::none};
                    std::vector<std::pair<Val, Val>> values;
                    auto none = truth("true", prec_atom);
                    bool closed = false;
                    for (auto& [cond, body] : list) {
                        auto here = truth("true", prec_atom);
                        if (cond) {
                            MAYBE(one, condition(cond));
                            here = one;
                        }
                        fn_path.push_back(both(none, here));
                        auto inner = rest;
                        inner.push_back({body, 0});
                        auto v = run(fn, std::move(inner), is_bool);
                        fn_path.pop_back();
                        if (!v) {
                            return v;
                        }
                        values.push_back({here, *v});
                        if (!cond) {
                            closed = true;
                            break;
                        }
                        none = both(none, not_(here));
                    }
                    if (!closed) {
                        fn_path.push_back(none);
                        auto v = run(fn, rest, is_bool);
                        fn_path.pop_back();
                        if (!v) {
                            return v;
                        }
                        out = *v;
                    }
                    for (auto it = values.rbegin(); it != values.rend(); ++it) {
                        MAYBE(v, choose(it->first, it->second, out, s));
                        out = v;
                    }
                    return out;
                }
                if (s.as_any<Loop>() || s.as_any<RangeLoop>()) {
                    return unexpect_loc_error(s, "fn {} has a loop, and an expression of a .ksy cannot repeat", name_of(a, fn));
                }
                if (s.as_any<Assign>()) {
                    return unexpect_loc_error(s, "fn {} assigns to a variable, and a value of a .ksy cannot change", name_of(a, fn));
                }
                MAYBE_VOID(ok, fn_reads(fn, s));
                if (auto ret = s.as_any<Return>()) {
                    if (!ret.ref(a)->expr) {
                        return Val{"0", Val::K::none};
                    }
                    return expr(ret.ref(a)->expr);
                }
                if (auto def = s.as_any<VariableDefinition>()) {
                    if (is_reassigned(def)) {
                        return unexpect_loc_error(s, "fn {} assigns to a variable, and a value of a .ksy cannot change", name_of(a, fn));
                    }
                    MAYBE(v, expr(def.ref(a)->value));
                    replaced[def.id()] = v;
                    continue;
                }
                if (auto as = s.as_any<Assert>()) {
                    MAYBE(cond, condition(as.ref(a)->expr));
                    if (is_bool) {
                        MAYBE(v, run(fn, rest, is_bool));
                        return both(cond, v);
                    }
                    must_hold(cond);
                    continue;
                }
                if (s.as_any<ExplicitError>()) {
                    must_hold(truth("false", prec_atom));
                    return Val{"0", Val::K::none};
                }
                if (s.as_any<Metadata>()) {
                    continue;
                }
                return unexpect_loc_error(s, "{} in a fn cannot be written as an expression of a .ksy", kind_text(s.type()));
            }
        }

        // 今の fn の、今の道で cond が要る。
        void must_hold(const Val& cond) {
            auto v = cond;
            for (auto it = fn_path.rbegin(); it != fn_path.rend(); ++it) {
                v = either(not_(*it), v);
            }
            if (fn_ok && v.text != "true") {
                fn_ok->push_back(v.text);
            }
        }

        expected<std::vector<std::pair<Node<Expr>, Node<Body>>>> arms_of_fn(Node<ConditionalExpr> c) {
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "match without a value whose arms are tried in order");
            }
            if (auto m = c.as_any<Match>()) {
                c = lowering::lower_match(lc, m);
                if (!c) {
                    return unexpect_loc_error(m, "cannot turn this match into conditions");
                }
            }
            std::vector<std::pair<Node<Expr>, Node<Body>>> out;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                const bool is_default = !cs || is_default_cond(a, cs.ref(a)->condition);
                out.push_back({is_default ? Node<Expr>{} : cs.ref(a)->condition, blk.ref(a)->body});
            }
            return out;
        }

        // 値と、失敗しない条件 (空ならいつも失敗しない)。
        struct Result {
            Val value;
            std::string ok;
        };

        expected<Result> evaluate(Node<Function> fn, const std::string& prefix, const std::vector<Val>& args, NodeAny at) {
            if (std::ranges::find(calling, fn) != calling.end()) {
                return unexpect_loc_error(at, "fn {} calls itself, and an expression of a .ksy cannot repeat", name_of(a, fn));
            }
            if (method_owner(a, tables, fn)) {
                MAYBE_VOID(ok, check_method(a, tables, fn));
            }
            else {
                MAYBE_VOID(ok, check_plain_function(a, tables, fn));
            }
            auto saved = std::pair{replaced, receivers};
            for (std::size_t i = 0; i < args.size(); i++) {
                auto t = fn.ref(a)->parameters[i].ref(a)->type;
                auto v = args[i];
                if (auto [bits, is_signed] = int_width(t); bits && !bare(t).as_any<EnumType>()) {
                    v = wrapped(as_int(v), bits, is_signed);
                }
                replaced[fn.ref(a)->parameters[i].id()] = v;
            }
            std::vector<std::string> ok;
            auto* outer_ok = std::exchange(fn_ok, &ok);
            auto outer_path = std::exchange(fn_path, {});
            receivers.push_back(prefix);
            calling.push_back(fn);
            auto rt = result_type(a, fn);
            auto v = run(fn, {{fn.ref(a)->body, 0}}, rt && bare(rt).as_any<BoolType>());
            calling.pop_back();
            fn_ok = outer_ok;
            fn_path = outer_path;
            std::tie(replaced, receivers) = std::move(saved);
            if (!v) {
                return unexpect(std::move(v.error()));
            }
            if (rt) {
                if (auto [bits, is_signed] = int_width(rt); bits && v->k != Val::K::none && !bare(rt).as_any<EnumType>()) {
                    *v = wrapped(as_int(*v), bits, is_signed);
                }
            }
            std::string all;
            for (auto& one : ok) {
                all += (all.empty() ? "" : " and ") + (ok.size() > 1 && one.contains(" or ") ? "(" + one + ")" : one);
            }
            return Result{*v, all};
        }

        struct Callee {
            Node<Function> fn;
            std::string prefix;
            std::vector<Val> args;
        };

        expected<Callee> callee(Node<Call> c) {
            Callee out;
            out.fn = callee_fn(a, tables, c);
            if (!out.fn) {
                auto m = callee_method(a, tables, c);
                if (!m) {
                    return unexpect_loc_error(c, "call of something that is not a fn: {}", unparse_node(a, c));
                }
                out.fn = m->fn;
                out.prefix = receivers.back();
                if (m->base && !strip_paren(a, m->base).as_any<Self>()) {
                    // 整数に直す fn の受け手は、表を引くとその呼び出し自身に戻る
                    auto base = strip_paren(a, m->base);
                    const bool fresh = implicit_open.insert(base.id()).second;
                    auto b = expr(base);
                    if (fresh) {
                        implicit_open.erase(base.id());
                    }
                    if (!b) {
                        return unexpect(std::move(b.error()));
                    }
                    out.prefix = place(*b, prec_atom) + ".";
                }
            }
            auto args = c.ref(a)->arguments;
            const auto n = args ? args.ref(a)->arguments.size() : 0;
            if (n != out.fn.ref(a)->parameters.size()) {
                return unexpect_loc_error(c, "{} takes {} argument(s), called with {}", name_of(a, out.fn), out.fn.ref(a)->parameters.size(), n);
            }
            for (std::size_t i = 0; i < n; i++) {
                MAYBE(v, expr(args.ref(a)->arguments[i].ref(a)->value));
                out.args.push_back(v);
            }
            return out;
        }

        expected<Val> call(Node<Call> c) {
            MAYBE(to, callee(c));
            MAYBE(r, evaluate(to.fn, to.prefix, to.args, c));
            if (r.value.k == Val::K::none) {
                return unexpect_loc_error(c, "fn {} does not give a value", name_of(a, to.fn));
            }
            return r.value;
        }

        // ---- ReadChecks の口 ----

        struct FnSink {
            Emitter& p;
            expected<void> emit_statement(Node<Statement> s) {
                MAYBE(v, p.condition(s.as_any<Assert>().ref(p.a)->expr));
                p.must_hold(v);
                return {};
            }
            Node<Expr> float_fits(Node<Expr>, Node<Type>) {
                return nullref;
            }
            Node<Expr> member_is_present(Node<Expr> e) {
                return p.present(e);
            }
            expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
                return p.failing_call(c, skip, [&](Val v) { p.must_hold(v); return expected<void>{}; });
            }
        };

        std::map<std::uint32_t, std::set<std::uint32_t>> safe;

        expected<void> fn_reads(Node<Function> fn, NodeAny n) {
            auto it = safe.find(fn.id());
            if (it == safe.end()) {
                it = safe.emplace(fn.id(), codec::safe_reads(a, tables, fn)).first;
            }
            FnSink sink{*this};
            std::set<std::uint32_t> once;
            codec::ReadChecks<FnSink> checks{a, tables, sink, true, true, once, nullptr, &it->second};
            if (auto c = n.as_any<ConditionalExpr>()) {
                if (auto m = c.as_any<Match>()) {
                    c = lowering::lower_match(lc, m);
                }
                return checks.check_conditions(c);
            }
            return checks.check_reads(n);
        }

        Node<Expr> present(Node<Expr> e) {
            auto av = a.make<Available>(e.ref(a).loc());
            av->target = e;
            av->type = builder(e).bool_type();
            return av;
        }

        template <class F>
        expected<void> failing_call(Node<Call> c, Node<Expr> skip, F&& place_check) {
            MAYBE(to, callee(c));
            MAYBE(r, evaluate(to.fn, to.prefix, to.args, c));
            if (r.ok.empty()) {
                return {};
            }
            auto ok = truth(r.ok, r.ok.contains(" or ") || r.ok.contains(" and ") || r.ok.starts_with("not ") ? prec_or : prec_compare);
            if (skip) {
                MAYBE(s, condition(skip));
                ok = either(s, ok);
            }
            return place_check(ok);
        }

        expected<void> emit_statement(Node<Statement> s) {
            auto as = s.as_any<Assert>();
            if (!as) {
                return unexpect_loc_error(s, "{} cannot stand in a format of a .ksy", kind_text(s.type()));
            }
            // `!available(x) || available(x)` は、書いた人が先に調べている
            if (auto bin = strip_paren(a, as.ref(a)->expr).as_any<Binary>(); bin && bin.ref(a)->op == BinaryOp::logical_or) {
                MAYBE(ok, condition(bin.ref(a)->right));
                std::vector<Node<Expr>> terms{bin.ref(a)->left};
                while (!terms.empty()) {
                    auto t = strip_paren(a, terms.back());
                    terms.pop_back();
                    if (auto inner = t.as_any<Binary>(); inner && inner.ref(a)->op == BinaryOp::logical_or) {
                        terms.push_back(inner.ref(a)->left);
                        terms.push_back(inner.ref(a)->right);
                        continue;
                    }
                    MAYBE(v, condition(t));
                    if (v.text == not_(ok).text) {
                        return {};
                    }
                }
            }
            MAYBE(v, condition(as.ref(a)->expr));
            return check(v, s);
        }
        Node<Expr> float_fits(Node<Expr>, Node<Type>) {
            return nullref;  // 浮動小数からの変換は cast が断る
        }
        Node<Expr> member_is_present(Node<Expr> e) {
            return present(e);
        }
        expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
            return failing_call(c, skip, [&](Val v) { return check(v, c); });
        }
        codec::ReadChecks<Emitter> reads() {
            return {a, tables, *this, true, false, hoisted};
        }

        // ---- state 変数 ----

        // n を書いてある所での state の値で、f を評価する。
        std::set<std::uint32_t> in_states_of;
        auto with_states_of(NodeAny n, auto&& f) -> decltype(f()) {
            auto it = n ? states_at.find(n.id()) : states_at.end();
            if (it == states_at.end() || !in_states_of.insert(n.id()).second) {
                return f();
            }
            auto now = std::exchange(states, it->second);
            auto r = f();
            states = std::move(now);
            in_states_of.erase(n.id());
            return r;
        }

        // `s.len` の s が state 変数なら、その field。
        std::optional<StateKey> state_key(Node<Expr> e) {
            auto m = strip_paren(a, e).as_any<MemberAccess>();
            auto base = m ? strip_paren(a, m.ref(a)->base).as_any<Reference>() : Node<Reference>{};
            auto var = base ? target_of(base.ref(a)->name).as_any<StateVariable>() : Node<StateVariable>{};
            auto f = var ? target_of(m.ref(a)->member).as_any<Field>() : Node<Field>{};
            if (!f) {
                return std::nullopt;
            }
            return StateKey{var, f};
        }

        std::string state_name(const StateKey& key) {
            return std::format("{}.{}", name_of(a, key.variable), name_of(a, key.field));
        }
        std::string state_id(const StateKey& key) {
            return snake(name_of(a, key.variable)) + "_" + snake(name_of(a, key.field));
        }

        // 今の format の始めの値。呼ぶ側が渡す。
        expected<StateValue> state_param(const StateKey& key, NodeAny at) {
            auto* own = types.at(format.id()).get();
            auto& params = uses.of[format.id()].params;
            if (std::ranges::find(params, key) == params.end()) {
                params.push_back(key);
                uses.changed = true;
            }
            if (std::ranges::any_of(own->params, [&](auto& p) { return p.id == state_id(key); })) {
                return StateValue{state_id(key)};
            }
            MAYBE(id, helper_id(at, state_id(key)));
            Attr p;
            p.id = id;
            auto t = bare(key.field.ref(a)->type);
            auto io = t;
            if (auto en = t.as_any<EnumType>()) {
                MAYBE(def, enum_def(en.ref(a)->base));
                io = bare(en.ref(a)->base.ref(a)->base_type);
                p.set("enum", def->id);
            }
            if (auto it = io.as_any<IntType>()) {
                const auto bits = it.ref(a)->bit_size;
                if (bits > 64) {
                    return unexpect_loc_error(at, "an integer of more than 64 bits");
                }
                const int bytes = bits <= 8 ? 1 : bits <= 16 ? 2 : bits <= 32 ? 4 : 8;
                const bool flag = bits == 1 && !it.ref(a)->is_signed && io == t;
                p.set("type", flag ? "bool" : std::format("{}{}{}", it.ref(a)->is_signed ? "s" : "u", bytes, bytes == 1 ? "" : std::string(kaitai::any_mark)));
            }
            else if (t.as_any<BoolType>()) {
                p.set("type", "bool");
            }
            else if (auto fl = t.as_any<FloatType>()) {
                p.set("type", "f8" + std::string(kaitai::any_mark));
            }
            else if (auto s = format_of(a, t)) {
                MAYBE(made, type_id(s));
                p.set("type", made);
            }
            else if (auto arr = t.as_any<ArrayType>(); arr && is_byte(arr.ref(a)->element_type)) {
                p.set("type", "bytes");
            }
            else {
                return unexpect_loc_error(at, "{} is of type {}, which cannot be a parameter of a .ksy", state_name(key), unparse_node(a, t));
            }
            own->params.push_back(std::move(p));
            return StateValue{id};
        }

        expected<StateValue> state_now(const StateKey& key, NodeAny at) {
            if (auto it = states.find(key); it != states.end()) {
                if (it->second.lost) {
                    return unexpect_loc_error(at, "{} was set by the elements of an array, and a .ksy has no value that changes from element to element", state_name(key));
                }
                return it->second;
            }
            return state_param(key, at);
        }

        expected<Val> state_value(const StateKey& key, NodeAny at) {
            MAYBE(now, state_now(key, at));
            return read_kind(key.field.ref(a)->type, receivers.front() + now.id, at);
        }

        // 型 t の name に入れる値。
        expected<Val> assigned(Node<Type> t, std::string_view name, Val v, NodeAny at) {
            MAYBE(kind, read_kind(t, "", at));
            if (kind.k == Val::K::bit) {
                kind.k = Val::K::bool_;
                v = v.k == Val::K::int_ ? truth(place(v, prec_arith) + " != 0", prec_compare) : v;
                v.k = v.k == Val::K::bit ? Val::K::bool_ : v.k;
            }
            else if (kind.k == Val::K::int_) {
                v = as_int(v);
            }
            if (kind.k != v.k || kind.enum_id != v.enum_id) {
                return unexpect_loc_error(at, "a value of another type is assigned to {}", name);
            }
            if (kind.k == Val::K::int_ && (v.lo < kind.lo || v.hi > kind.hi)) {
                return unexpect_loc_error(at, "the value assigned to {} may not fit in {}", name, unparse_node(a, bare(t)));
            }
            return v;
        }

        // 書いた値に名前を付ける。
        expected<std::string> state_instance(const StateKey& key, Val value, NodeAny at, bool guarded = true) {
            MAYBE(v, assigned(key.field.ref(a)->type, state_name(key), value, at));
            if (v.k == Val::K::array) {
                return unexpect_loc_error(at, "{} is an array, which cannot be a parameter of a .ksy", state_name(key));
            }
            MAYBE(id, helper_id(at, std::format("{}_{}", state_id(key), ++state_names[state_id(key)])));
            MAYBE_VOID(made, add_instance(at, id, "", stored(v).text, guarded));
            return id;
        }

        expected<void> assign(Node<Assign> as) {
            auto r = as.ref(a);
            auto key = state_key(r->assignee);
            if (!key) {
                return unexpect_loc_error(as, "an assignment in a format: a value of a .ksy cannot change");
            }
            MAYBE_VOID(ok, reads().check_reads(as));
            Node<Expr> value = r->value;
            if (r->op != BinaryOp::assign) {
                auto op = backend::compound_op(r->op);
                if (!op) {
                    return unexpect_loc_error(as, "this assignment operator is not supported by nast2kaitai");
                }
                value = builder(as).bin(*op, r->assignee, r->value, r->assignee.ref(a)->type);
            }
            MAYBE(v, expr(value));
            if (std::exchange(reads_position, false)) {
                return unexpect_loc_error(as, "input.offset in the value of {}", state_name(*key));
            }
            MAYBE(id, state_instance(*key, v, as));
            states[*key] = {id};
            return {};
        }

        // format s を読む項目の `type`。
        expected<std::string> type_ref(Node<Format> s, NodeAny at) {
            MAYBE(id, type_id(s));
            std::string args;
            for (auto key : std::vector(uses.of[s.id()].params)) {
                MAYBE(v, state_value(key, at));
                args += (args.empty() ? "" : ", ") + v.text;
            }
            return args.empty() ? id : kaitai::yaml_text(id + "(" + args + ")");
        }

        // f を読んだ後の state。
        expected<void> states_after(Node<Field> f, const FieldInfo& fi) {
            auto t = bare(f.ref(a)->type);
            const bool array = bool(t.as_any<ArrayType>());
            while (auto arr = t.as_any<ArrayType>()) {
                t = bare(arr.ref(a)->element_type);
            }
            auto s = format_of(a, t);
            if (!s) {
                return {};
            }
            auto& use = uses.of[s.id()];
            for (auto& [key, value] : std::map(use.after)) {
                if (array && std::ranges::find(use.params, key) != use.params.end()) {
                    return unexpect_loc_error(f, "{} changes from element to element of this array, and a value of a .ksy cannot change", state_name(key));
                }
                if (array || value.lost) {
                    states[key] = {"", true};
                    continue;
                }
                if (fi.id.empty()) {
                    return unexpect_loc_error(f, "a field without a name that sets {}", state_name(key));
                }
                MAYBE(v, read_kind(key.field.ref(a)->type, fi.id + "." + value.id, f));
                MAYBE(id, state_instance(key, v, f));
                states[key] = {id};
            }
            return {};
        }

        // 腕の後の state。腕ごとの値を、腕の条件で選ぶ。
        expected<void> merge_states(Node<ConditionalExpr> c, const std::vector<Arm>& list, bool all, const States& before, const std::vector<States>& ends) {
            std::set<StateKey> changed;
            for (std::size_t i = 0; i < ends.size(); i++) {
                if (always_fails(list[i].body)) {
                    continue;
                }
                for (auto& [key, v] : ends[i]) {
                    auto was = before.find(key);
                    if (was == before.end() || was->second.id != v.id || was->second.lost != v.lost) {
                        changed.insert(key);
                    }
                }
            }
            states = before;
            for (auto& key : changed) {
                std::optional<Val> out;
                bool lost = false;
                auto add_end = [&](const States& end, const Val& cond) -> expected<void> {
                    auto it = end.find(key);
                    lost = lost || (it != end.end() && it->second.lost);
                    if (lost) {
                        return {};
                    }
                    StateValue v;
                    if (it != end.end()) {
                        v = it->second;
                    }
                    else {
                        MAYBE(first, state_param(key, c));
                        v = first;
                    }
                    MAYBE(one, read_kind(key.field.ref(a)->type, v.id, c));
                    if (out) {
                        MAYBE(both_ways, choose(cond, one, *out, c));
                        out = both_ways;
                    }
                    else {
                        out = one;
                    }
                    return {};
                };
                if (!all) {
                    MAYBE_VOID(ok, add_end(before, truth("true", prec_atom)));
                }
                for (std::size_t i = list.size(); i-- > 0 && !lost;) {
                    if (always_fails(list[i].body)) {
                        continue;
                    }
                    auto cond = truth("true", prec_atom);
                    if (list[i].condition) {
                        MAYBE(v, condition(list[i].condition));
                        cond = v;
                    }
                    MAYBE_VOID(ok, add_end(ends[i], cond));
                }
                if (lost) {
                    states[key] = {"", true};
                    continue;
                }
                MAYBE(id, state_instance(key, *out, c));
                states[key] = {id};
            }
            return {};
        }

        // ---- 検査を置く ----

        bool aligned() const {
            return bit_at.size() == 1 && bit_at.contains(0);
        }

        std::vector<std::uint32_t> arm_ids() const {
            std::vector<std::uint32_t> out;
            for (auto& [id, cond] : arms) {
                out.push_back(id);
            }
            return out;
        }

        expected<std::string> guard_text() {
            auto all = truth("true", prec_atom);
            for (auto& [id, cond] : arms) {
                if (cond) {
                    MAYBE(v, condition(cond));
                    all = both(all, v);
                }
            }
            return all.text == "true" ? "" : all.text;
        }

        void mark_cut() {
            if (aligned() && (cuts.empty() || cuts.back() != type->seq.size())) {
                cuts.push_back(type->seq.size());
            }
        }

        expected<void> check(const Val& cond, NodeAny at) {
            const bool position = std::exchange(reads_position, false);
            if (cond.text == "true") {
                return {};
            }
            if (collected) {
                if (position) {
                    return unexpect_loc_error(at, "input.offset in a condition that ends an array");
                }
                collected->push_back(cond);
                return {};
            }
            if (position && !aligned()) {
                return unexpect_loc_error(at, "input.offset in the middle of a byte");
            }
            auto here = arm_ids();
            if (!type->seq.empty()) {
                auto& last = type->seq.back();
                if (last.can_check && last.arms == here) {
                    last.valid.push_back(cond.text);
                    last.fixed |= position;
                    return {};
                }
            }
            if (!aligned()) {
                // `size: 0` は bit の並びを切ってしまう。値は変わらないので、後で調べても同じ
                auto v = cond;
                MAYBE(guard, guard_text());
                waiting.push_back(guard.empty() ? v : either(not_(truth(guard, prec_or)), v));
                return {};
            }
            mark_cut();  // `size: 0` も byte を読む項目
            Attr at_place;
            at_place.set("size", "0");
            MAYBE(guard, guard_text());
            at_place.condition = guard;
            at_place.valid.push_back(cond.text);
            at_place.can_check = true;
            at_place.fixed = position;
            at_place.arms = here;
            type->seq.push_back(std::move(at_place));
            return {};
        }

        expected<void> settle() {
            if (!aligned() || waiting.empty()) {
                return {};
            }
            mark_cut();
            MAYBE(guard, guard_text());
            Attr at;
            at.set("size", "0");
            at.condition = guard;  // 他の腕を通る時に、bit の並びを切らない
            for (auto& v : waiting) {
                at.valid.push_back(v.text);
            }
            waiting.clear();
            at.arms = {std::uint32_t(-1)};  // 次の検査と混ぜない
            type->seq.push_back(std::move(at));
            return {};
        }

        // ---- field ----

        // .bgn での名前。.ksy のためだけの field には無い。
        std::string original_name(Node<Field> f) {
            return straight.helpers.contains(f.id()) ? std::string() : std::string(name_of(a, f));
        }

        expected<Attr*> add(Node<Field> f, std::string id, bool original = true) {
            Attr at;
            at.id = std::move(id);
            if (original && !at.id.empty()) {
                at.orig = original_name(f);
            }
            MAYBE(guard, guard_text());
            at.condition = guard;
            at.arms = arm_ids();
            type->seq.push_back(std::move(at));
            return &type->seq.back();
        }

        expected<void> add_instance(NodeAny at, std::string id, std::string orig, std::string value, bool guarded = true) {
            Attr v;
            v.id = std::move(id);
            v.orig = std::move(orig);
            v.set("value", kaitai::yaml_text(value));
            if (guarded) {
                MAYBE(guard, guard_text());
                v.condition = guard;
            }
            type->instances.push_back(std::move(v));
            return {};
        }

        // 他の名前とぶつからない、補助の項目の名前。
        expected<std::string> helper_id(NodeAny at, std::string id) {
            auto& in = info(format);
            const bool taken = in.by_base.contains(id) || std::ranges::any_of(in.fields, [&](auto& fi) { return fi.id == id; }) ||
                               std::ranges::any_of(type->seq, [&](auto& x) { return x.id == id; }) ||
                               std::ranges::any_of(type->instances, [&](auto& x) { return x.id == id; });
            if (taken) {
                return unexpect_loc_error(at, "the .ksy needs the name {} for itself, and the format has it already", id);
            }
            return id;
        }

        struct Scalar {
            std::string type;      // YAML の値
            std::string enum_id;
            std::size_t bits = 0;
            bool sign_apart = false;  // 符号は instance で付ける
            // ksc は `switch-on` の型に `enum` を受けないので、enum も instance で付ける
            bool enum_apart() const {
                return !enum_id.empty() && type.starts_with("{");
            }
        };

        expected<bool> little_static(Endian e, NodeAny at) {
            if (e == Endian::native) {
                return unexpect_loc_error(at, "the byte order of the machine (config.endian.native) cannot be written in a .ksy");
            }
            return e == Endian::little;
        }

        // 整数、enum、浮動小数 1 つの読み方。
        expected<Scalar> scalar(Node<Field> f, Node<Type> t) {
            t = bare(t);
            auto io = t;
            Scalar out;
            if (auto en = t.as_any<EnumType>()) {
                MAYBE(def, enum_def(en.ref(a)->base));
                out.enum_id = def->id;
                io = bare(en.ref(a)->base.ref(a)->base_type);
                if (!io) {
                    return unexpect_loc_error(f, "enum {} has no base type, so its width is not known", name_of(a, en.ref(a)->base));
                }
            }
            auto* order = tables.table<FieldEndian>().get(f);
            if (!order) {
                return unexpect_loc_error(f, "the byte order of this field is not known");
            }
            auto it = io.as_any<IntType>();
            auto fl = io.as_any<FloatType>();
            if (!it && !fl) {
                return unexpect_loc_error(f, "field of type {} is not supported by nast2kaitai", unparse_node(a, t));
            }
            const std::size_t bits = it ? it.ref(a)->bit_size : fl.ref(a)->bit_size;
            const bool is_signed = it && it.ref(a)->is_signed;
            const auto written = it ? it.ref(a)->endian : fl.ref(a)->endian;
            out.bits = bits;
            if (bits > 64) {
                return unexpect_loc_error(f, "an integer of more than 64 bits");
            }
            if (fl && bits != 32 && bits != 64) {
                return unexpect_loc_error(f, "f{}: a .ksy has only f32 and f64", bits);
            }
            if (fl && !aligned()) {
                return unexpect_loc_error(f, "a floating point value in the middle of a byte");
            }
            const bool dynamic = order->dynamic && written == Endian::unspec;
            const bool native_size = bits == 8 || bits == 16 || bits == 32 || bits == 64;
            if (aligned() && native_size) {
                const std::string base = std::format("{}{}", fl ? "f" : is_signed ? "s" : "u", bits / 8);
                if (bits == 8) {
                    out.type = base;
                }
                else if (dynamic) {
                    MAYBE(little, dynamic_order(order->dynamic, f));
                    out.type = std::format("{{switch-on: {}, cases: {{true: {}le, false: {}be}}}}", kaitai::yaml_text(little.text), base, base);
                }
                else {
                    MAYBE(little, little_static(written != Endian::unspec ? written : order->endian, f));
                    out.type = base + std::string(little ? kaitai::little_mark : kaitai::big_mark);
                }
                return out;
            }
            // bit の並び。msb から詰めるのは big endian、lsb からは little endian。
            const bool whole = bits % 8 == 0 && aligned();
            bool little = false;
            {
                if (order->bit_order_dynamic) {
                    return unexpect_loc_error(f, "input.bit_order is decided at run time, and the bit order of a .ksy is fixed");
                }
                if (whole || order->bit_order == BitOrder::unspec) {
                    if (dynamic) {
                        return unexpect_loc_error(f, "bits whose order follows input.endian, which is decided at run time");
                    }
                    MAYBE(l, little_static(written != Endian::unspec ? written : order->endian, f));
                    little = l;
                }
                else {
                    little = order->bit_order == BitOrder::lsb;
                    const bool little_bytes = order->endian == Endian::little || order->dynamic;
                    const int from = *bit_at.rbegin();
                    if (!little && little_bytes && from + bits > 8) {
                        return unexpect_loc_error(f, "a value over a byte boundary with input.bit_order msb and little endian");
                    }
                }
            }
            const std::string run = little ? "le" : "be";
            if (!aligned() && run != bit_run) {
                return unexpect_loc_error(f, "the bit order changes in the middle of a byte");
            }
            bit_run = run;
            out.type = std::format("b{}{}", bits, little ? "le" : "");
            out.sign_apart = is_signed;
            return out;
        }

        // `input.endian = x` の x を「little か」の式にする。値は変わらないので、使う所にそのまま書ける。
        expected<Val> dynamic_order(Node<SpecifyOrder> order, NodeAny at) {
            return with_states_of(order, [&] { return dynamic_order_now(order, at); });
        }

        expected<Val> dynamic_order_now(Node<SpecifyOrder> order, NodeAny at) {
            auto little = lowering::is_little_value(lc, order.ref(a)->order);
            if (!little) {
                return unexpect_loc_error(order, "input.endian set to {} (only config.endian.big / little, a bool, and conditionals of them are supported)", unparse_node(a, order.ref(a)->order));
            }
            MAYBE(v, condition(little));
            if (std::exchange(reads_position, false)) {
                return unexpect_loc_error(order, "input.endian decided by input.offset");
            }
            return v;
        }

        void advance(std::size_t bits) {
            std::set<int> next;
            for (auto at : bit_at) {
                next.insert(int((at + bits) % 8));
            }
            bit_at = std::move(next);
        }

        expected<void> need_byte(NodeAny f, std::string_view what) {
            if (!aligned()) {
                return unexpect_loc_error(f, "{} starts in the middle of a byte", what);
            }
            return {};
        }

        // 期待値 (`f :u8(3)`、`f :u8(1..=5)`)。配列の要素と比べる時、self は `_`。
        expected<std::string> expected_check(Node<Field> f, Node<Expr> want, const Val& self) {
            auto placeholder = a.make<VariableDefinition>(f.ref(a).loc());
            auto ident = a.make<Ident>(f.ref(a).loc());
            ident->identifier = "_";
            placeholder->name = ident;
            auto ref = a.make<Reference>(f.ref(a).loc());
            ref->name = ident;
            auto t = f.ref(a)->type;
            if (self.text == "_") {
                while (auto arr = bare(t).as_any<ArrayType>()) {
                    t = arr.ref(a)->element_type;
                }
            }
            ref->type = t;
            tables.table<Resolution>().set(ident, Resolution{placeholder});
            replaced.insert_or_assign(placeholder.id().id(), self);
            auto pred = lowering::branch_predicate(lc, ref, want);
            if (!pred) {
                return unexpect_loc_error(f, "the value of this field cannot be compared");
            }
            auto v = condition(pred);
            replaced.erase(placeholder.id().id());
            if (!v) {
                return unexpect(std::move(v.error()));
            }
            if (std::exchange(reads_position, false)) {
                return unexpect_loc_error(f, "input.offset in the value of a field; compare the field with it in a statement of its own");
            }
            return v->text;
        }

        expected<void> field(Node<Field> f, Node<Body> body, std::size_t index) {
            if (!is_layout_field(a, f) || f.ref(a)->type.as_any<StructUnionType>()) {
                return {};
            }
            if (auto it = straight.value.find(f.id()); it != straight.value.end()) {
                return computed(f, it->second);
            }
            auto set = lowering::state_assignments(lc, f);
            for (auto& s : set) {
                hoisted.clear();
                MAYBE_VOID(ok, assign(s.as_any<Assign>()));
            }
            hoisted.clear();
            MAYBE_VOID(ok, read_field(f, body, index, set.size()));
            return states_after(f, *field_infos.at(f.id()));
        }

        // fn decode が計算して入れる field。
        expected<void> computed(Node<Field> f, Node<Expr> value) {
            MAYBE_VOID(ok, reads().check_reads(value));
            MAYBE(given, expr(value));
            if (std::exchange(reads_position, false)) {
                return unexpect_loc_error(value, "input.offset in the value of {}", name_of(a, f));
            }
            MAYBE(v, assigned(f.ref(a)->type, name_of(a, f), given, value));
            return add_instance(f, field_infos.at(f.id())->id, original_name(f), stored(v).text);
        }

        // state_args は、名前つきの引数のうち state への代入の数。
        expected<void> read_field(Node<Field> f, Node<Body> body, std::size_t index, std::size_t state_args) {
            auto* fi = field_infos.at(f.id());
            auto args = field_args(a, f);
            args.named -= state_args;
            auto t = bare(f.ref(a)->type);
            if (is_unnamed_choice(a, f, args)) {
                return unexpect_loc_error(f, "{}", unnamed_choice_message);
            }
            MAYBE_VOID(readable, field_reads(f, t, args));
            if (!fi->id.empty() && is_read_again(f)) {
                MAYBE_VOID(kept, keep_start(f, *fi));
            }
            if (auto bytes = lowering::bytes_input(lc, f)) {
                return from_bytes(f, *fi, t, bytes, args);
            }
            if (auto map = lowering::byte_map(lc, f)) {
                return mapped(f, *fi, *map, t);
            }
            const char* why = nullptr;
            if (auto unit = lowering::align_bytes(lc, f, &why)) {
                MAYBE_VOID(ok, need_byte(f, "input.align"));
                MAYBE(at, add(f, fi->id));
                at->set("size", kaitai::yaml_text(std::format("({} - _io.pos % {}) % {}", *unit, *unit, *unit)));
                at->can_check = true;
                return {};
            }
            if (why) {
                return unexpect_loc_error(f, "{}", why);
            }
            if (auto len = lowering::subrange_length(lc, f)) {
                return subrange(f, *fi, t, len, args);
            }
            if (args.named) {
                return unexpect_loc_error(f, "a named argument of this field is not supported by nast2kaitai");
            }
            if (auto arr = t.as_any<ArrayType>()) {
                return array(f, *fi, arr, args, body, index);
            }
            if (auto text = lowering::literal_bytes(lc, t)) {
                if (text->empty()) {
                    return unexpect_loc_error(f, "an empty string as the type of a field");
                }
                MAYBE_VOID(ok, need_byte(f, "a string"));
                MAYBE(at, add(f, fi->id));
                at->set("contents", byte_list(*text));
                return {};
            }
            if (auto s = format_of(a, t)) {
                if (args.positional) {
                    return unexpect_loc_error(f, "nested format with arguments");
                }
                MAYBE_VOID(ok, need_byte(f, std::format("format {}", name_of(a, s))));
                MAYBE(id, type_ref(s, f));
                MAYBE(at, add(f, fi->id));
                at->set("type", id);
                at->can_check = true;
                return {};
            }
            MAYBE(s, scalar(f, t));
            auto id = fi->id;
            const auto raw_id = id + (id.ends_with('_') ? "raw" : "_raw");
            const bool number = !id.empty() && !s.enum_id.empty() && !s.sign_apart && uses.numbers.contains(f.id()) && (s.enum_apart() || helper_id(f, raw_id));
            const bool apart = s.sign_apart || s.enum_apart() || number;
            if (apart && !id.empty()) {
                MAYBE(raw, helper_id(f, raw_id));
                MAYBE_VOID(ok, add_instance(f, id, original_name(f), s.sign_apart ? sign_text(raw, s.bits) : raw));
                if (s.enum_apart() || number) {
                    type->instances.back().set("enum", s.enum_id);
                }
                if (number) {
                    uses.changed |= uses.raw.emplace(f.id(), raw).second;
                }
                id = raw;
            }
            MAYBE(at, add(f, id, !apart));
            at->set("type", s.type);
            if (!s.enum_id.empty() && !s.enum_apart() && !number) {
                at->set("enum", s.enum_id);
            }
            at->can_check = true;
            advance(s.bits);
            if (args.expected) {
                MAYBE(self, read_kind(t, fi->id.empty() || s.sign_apart ? "_" : fi->id, f));
                if (fi->id.empty() && s.enum_apart()) {
                    self.k = Val::K::int_;
                }
                if (self.k == Val::K::enum_ && !fi->id.empty() && !s.sign_apart) {
                    self.raw_field = f.id();
                    self.raw = number ? id : "";
                }
                if (s.sign_apart) {
                    self.text = fi->id.empty() ? sign_text("_", s.bits) : fi->id;
                    self.prec = fi->id.empty() ? prec_or : prec_atom;
                }
                const auto slot = type->seq.size() - 1;
                MAYBE(ok, expected_check(f, args.expected, self));
                type->seq[slot].valid.push_back(ok);
            }
            return {};
        }

        std::string sign_text(const std::string& raw, std::size_t bits) {
            if (bits == 1) {
                return std::format("-({}.to_i)", raw);
            }
            const auto half = std::uint64_t(1) << (bits - 1);
            // 32 bit までは int に収まる
            auto value = std::format("({}{} ^ {}) - {}", raw, bits >= 32 ? ".as<s8>" : "", half, half);
            return bits > 32 ? "(" + value + ").as<s8>" : value;
        }

        expected<void> field_reads(Node<Field> f, Node<Type> t, const FieldArgs& args) {
            auto r = reads().check_reads(lowering::subrange_length(lc, f));
            r = r ? reads().check_reads(lowering::subrange_offset(lc, f)) : r;
            while (auto arr = r ? t.as_any<ArrayType>() : Node<ArrayType>{}) {
                r = reads().check_reads(arr.ref(a)->length);
                t = bare(arr.ref(a)->element_type);
            }
            return r ? reads().check_reads(args.expected) : r;
        }

        // 個数か長さ。負になりうるなら、その検査を先に置く。Kaitai は負の個数を 0 と読む。
        expected<Val> count(Node<Expr> n, NodeAny at, bool bytes) {
            // 引き算の結果が負になる時は、型の幅で回さず負のまま失敗させる。
            auto bare_n = strip_paren(a, n);
            if (auto bin = bare_n.as_any<Binary>(); bin && bin.ref(a)->op == BinaryOp::sub && !const_int(a, tables, n)) {
                MAYBE(l, int_value(bin.ref(a)->left));
                MAYBE(r, int_value(bin.ref(a)->right));
                MAYBE(v, arithmetic(BinaryOp::sub, l, r, n));
                return non_negative(v, at, bytes);
            }
            MAYBE(v, int_value(n));
            return non_negative(v, at, bytes);
        }

        expected<Val> non_negative(Val v, NodeAny at, bool bytes) {
            const bool position = std::exchange(reads_position, false);
            // 符号の無い型の無い言語では 2^63 からが負で、0 個と読まれてしまう
            if ((v.lo < 0 || width_of(v.lo, v.hi) == Val::Width::u8) && !bytes) {
                if (position) {
                    return unexpect_loc_error(at, "a number of elements from input.offset");
                }
                MAYBE_VOID(ok, check(truth(place(v, prec_arith) + " >= 0", prec_compare), at));
            }
            return v;
        }

        // `repeat-expr`。ksc は Java、C#、C++ の `i < 個数` に括弧を付けないので、`<` より弱い演算は 1 つの値にする。
        static std::string times(const Val& n) {
            const bool weak = n.prec < prec_atom && n.text.find_first_of("&|^") != std::string::npos;
            return weak ? as_width(n, std::max(width_of(n.lo, n.hi), Val::Width::s8)).text : n.text;
        }

        // 1 要素の型を at に置く。
        expected<void> element(Attr* at, Node<Field> f, Node<Type> t, NodeAny where) {
            t = bare(t);
            const auto slot = std::size_t(at - type->seq.data());
            if (auto s = format_of(a, t)) {
                MAYBE_VOID(ok, need_byte(where, std::format("format {}", name_of(a, s))));
                MAYBE(id, type_ref(s, where));
                type->seq[slot].set("type", id);
                return {};
            }
            if (auto arr = t.as_any<ArrayType>()) {
                MAYBE_VOID(ok, need_byte(where, "an array of arrays"));
                auto len = arr.ref(a)->length;
                if (!len || strip_paren(a, len).as_any<Range>()) {
                    return unexpect_loc_error(where, "an array without a length as an element of an array");
                }
                if (is_byte(arr.ref(a)->element_type)) {
                    MAYBE(n, count(len, where, true));
                    type->seq[slot].set("size", kaitai::yaml_text(n.text));
                    return {};
                }
                auto n = const_uint(a, tables, len);
                if (!n) {
                    return unexpect_loc_error(where, "an array of arrays whose inner length is not a constant is not supported by nast2kaitai");
                }
                auto id = type->id + "_" + field_infos.at(f.id())->id + "_row";
                for (std::size_t i = 0; names.contains(id); i++) {
                    return unexpect_loc_error(where, "the .ksy needs a type named {} for itself", id);
                }
                names.emplace(id, f);
                helpers.push_back(std::make_unique<TypeDef>(TypeDef{.id = id}));
                auto* row = helpers.back().get();
                type_order.push_back(row);
                type->seq[slot].set("type", id);
                auto* outer = std::exchange(type, row);
                Attr items;
                items.id = "items";
                type->seq.push_back(items);
                auto outer_receivers = std::exchange(receivers, {"_parent." + receivers.front()});
                auto r = element(&type->seq.back(), f, arr.ref(a)->element_type, where);
                receivers = std::move(outer_receivers);
                if (r) {
                    type->seq.back().set("repeat", "expr").set("repeat-expr", std::to_string(*n));
                }
                type = outer;
                return r;
            }
            MAYBE(s, scalar(f, t));
            if (s.sign_apart) {
                return unexpect_loc_error(where, "i{} as an element of an array or alone in a range", s.bits);
            }
            if (s.enum_apart()) {
                return unexpect_loc_error(where, "an enum whose byte order is decided at run time, as an element of an array or alone in a range");
            }
            type->seq[slot].set("type", s.type);
            if (!s.enum_id.empty()) {
                type->seq[slot].set("enum", s.enum_id);
            }
            return {};
        }

        std::optional<std::uint64_t> fixed_bits(Node<Type> t) {
            auto* size = t ? tables.table<TypeSize>().get(t) : nullptr;
            return size && size->kind == SizeKind::fixed ? std::optional(size->bits) : std::nullopt;
        }

        expected<void> element_expected(Node<Field> f, Node<ArrayType> arr, const FieldArgs& args, std::size_t slot, bool bytes) {
            if (!args.expected) {
                return {};
            }
            auto& at = type->seq[slot];
            if (bytes) {
                auto want = expr(args.expected);
                if (want && want->k == Val::K::bytes) {
                    at.valid.push_back("_ == " + want->text);
                    return {};
                }
                return unexpect_loc_error(f, "every byte of an array compared with one value");
            }
            Node<Type> t = arr;
            while (auto inner = bare(t).as_any<ArrayType>()) {
                t = inner.ref(a)->element_type;
            }
            if (bare(arr.ref(a)->element_type).as_any<ArrayType>()) {
                return unexpect_loc_error(f, "array of arrays with a value to compare");
            }
            MAYBE(self, read_kind(t, "_", f));
            MAYBE(ok, expected_check(f, args.expected, self));
            type->seq[slot].valid.push_back(ok);
            return {};
        }

        // 要素ごとに比べる byte の列は、列でなく要素として読む。
        bool compares_each(Node<ArrayType> arr, const FieldArgs& args) {
            if (!args.expected) {
                return false;
            }
            auto t = args.expected.ref(a)->type;
            return !t || !lowering::is_whole_array_value(lc, bare(t));
        }

        expected<void> array(Node<Field> f, FieldInfo& fi, Node<ArrayType> arr, const FieldArgs& args, Node<Body> body, std::size_t index) {
            auto len = arr.ref(a)->length;
            auto elem = bare(arr.ref(a)->element_type);
            const bool each = compares_each(arr, args);
            const bool bytes = is_byte(elem) && aligned() && !each;
            if (is_byte(elem) && !aligned()) {
                return unexpect_loc_error(f, "an array of bytes starts in the middle of a byte");
            }
            if (is_byte(elem) && each && !fi.id.empty()) {
                // 値は byte 列のまま持ち、比べるのは 1 つずつ
                return bytes_of_one_value(f, fi, arr, args, body, index);
            }
            if (len && !strip_paren(a, len).as_any<Range>()) {
                MAYBE(n, count(len, f, bytes));
                MAYBE(at, add(f, fi.id));
                const auto slot = type->seq.size() - 1;
                if (bytes) {
                    at->set("size", kaitai::yaml_text(n.text));
                    at->can_check = true;
                    return element_expected(f, arr, args, slot, true);
                }
                MAYBE_VOID(ok, element(at, f, elem, f));
                type->seq[slot].set("repeat", "expr").set("repeat-expr", kaitai::yaml_text(times(n)));
                if (auto bits = fixed_bits(elem); bits && *bits % 8 != 0) {
                    if (n.lo == n.hi) {
                        advance(std::size_t(n.lo) * *bits);
                    }
                    else {
                        bit_at = {0, 1, 2, 3, 4, 5, 6, 7};
                    }
                }
                return element_expected(f, arr, args, slot, false);
            }
            return array_to_end(f, fi, arr, args, body, index, bytes);
        }

        // `pad :[n]u8(0)`: 読むのは byte 列、比べるのは同じ所を 1 byte ずつ。
        expected<void> bytes_of_one_value(Node<Field> f, FieldInfo& fi, Node<ArrayType> arr, const FieldArgs& args, Node<Body> body, std::size_t index) {
            MAYBE(id, helper_id(f, fi.id + "_items"));
            const auto before = type->seq.size();
            const auto name = std::exchange(fi.id, id);
            FieldArgs plain = args;
            auto len = arr.ref(a)->length;
            auto r = [&]() -> expected<void> {
                if (len && !strip_paren(a, len).as_any<Range>()) {
                    MAYBE(n, count(len, f, false));
                    MAYBE(at, add(f, id));
                    at->set("type", "u1").set("repeat", "expr").set("repeat-expr", kaitai::yaml_text(times(n)));
                    return element_expected(f, arr, plain, type->seq.size() - 1, false);
                }
                return array_to_end(f, fi, arr, plain, body, index, false);
            }();
            fi.id = name;
            if (!r) {
                return r;
            }
            // 同じ値の並びなので、長さから作り直せるが、名前はこの列に付ける
            type->seq.back().id = name;
            (void)before;
            return {};
        }

        expected<void> array_to_end(Node<Field> f, FieldInfo& fi, Node<ArrayType> arr, const FieldArgs& args, Node<Body> body, std::size_t index, bool bytes) {
            using Kind = lowering::FieldFollow::Kind;
            auto elem = bare(arr.ref(a)->element_type);
            MAYBE_VOID(ok, need_byte(f, "an array without a length"));
            const char* why = nullptr;
            if (lowering::trailing_repeat(lc, body, index, &why) || why) {
                return unexpect_loc_error(f, "an array whose end is found by going back over the repeated value at the end of the input: a .ksy cannot count from the end");
            }
            auto follow = lowering::field_follow(lc, body, index);
            bool may_stop = false;  // 要素が 0 byte のことがある
            if (!bytes) {
                switch (lowering::element_progress(lc, elem)) {
                    case lowering::Progress::none:
                        return unexpect_loc_error(f, "an element of this array takes no bytes, so an array without a length never ends");
                    case lowering::Progress::maybe: {
                        MAYBE_VOID(marked, mark_start(elem, f));
                        may_stop = true;
                        break;
                    }
                    default:
                        break;
                }
                if (auto bits = fixed_bits(elem); bits && *bits % 8 != 0) {
                    return unexpect_loc_error(f, "an array without a length whose elements are not whole bytes");
                }
            }
            if (follow.kind == Kind::end) {
                MAYBE(at, add(f, fi.id));
                const auto slot = type->seq.size() - 1;
                if (bytes) {
                    at->set("size-eos", "true");
                    at->can_check = true;
                }
                else {
                    MAYBE_VOID(set, element(at, f, elem, f));
                    type->seq[slot].set("repeat", "eos");
                    if (may_stop) {
                        type->seq[slot].valid.push_back(element_moves);
                    }
                }
                return element_expected(f, arr, args, slot, bytes);
            }
            if (follow.kind == Kind::constant) {
                auto text = lowering::literal_bytes(lc, bare(follow.next.ref(a)->type));
                if (!bytes) {
                    return elements_until(f, fi, elem, args, text ? *text : "", may_stop);
                }
                if (!text || text->size() != 1) {
                    return unexpect_loc_error(f, "an array that ends at a string of {} bytes: the terminator of a .ksy is one byte", text ? text->size() : 0);
                }
                MAYBE(at, add(f, fi.id));
                at->set("terminator", std::format("0x{:02x}", static_cast<unsigned char>((*text)[0]))).set("consume", "false");
                at->can_check = true;
                return element_expected(f, arr, args, type->seq.size() - 1, true);
            }
            if (follow.kind != Kind::fixed || follow.eventual != Kind::end || !follow.tail_bits || *follow.tail_bits % 8 != 0) {
                return unexpect_loc_error(f, "an array without a length, followed by something whose size is not known before it is read");
            }
            Val tail = constant({*follow.tail_bits / 8, false});
            for (auto& extra : follow.tail_lengths) {
                MAYBE_VOID(read, reads().check_reads(extra.count));
                MAYBE(n, count(extra.count, f, false));
                if (n.hi > Wide(std::numeric_limits<std::int64_t>::max()) / Wide(extra.element_bytes)) {
                    // 掛け算が 64 bit を超えない所まで。それより多ければ、どのみち入力が足りない
                    MAYBE_VOID(fits, check(truth(place(n, prec_arith) + " <= _io.size", prec_compare), f));
                    n.hi = power(40);
                }
                if (extra.element_bytes != 1) {
                    MAYBE(size, arithmetic(BinaryOp::mul, n, constant({extra.element_bytes, false}), f));
                    n = size;
                }
                if (tail.text == "0") {
                    tail = n;
                }
                else {
                    MAYBE(sum, arithmetic(BinaryOp::add, tail, n, f));
                    tail = sum;
                }
            }
            if (!bytes) {
                return elements_before(f, fi, arr, args, tail);
            }
            MAYBE(at, add(f, fi.id));
            const auto slot = type->seq.size() - 1;
            if (bytes) {
                at->set("size", kaitai::yaml_text("_io.size - _io.pos - " + place(tail, prec_atom)));
                at->can_check = true;
                return element_expected(f, arr, args, slot, true);
            }
            return unexpect_loc_error(f, "an array without a length");
        }

        // `x :T(input = input.subrange(n, at))`
        expected<void> subrange(Node<Field> f, FieldInfo& fi, Node<Type> t, Node<Expr> len, const FieldArgs& args) {
            if (auto n = lowering::subrange_arg_count(lc, f); n > 2) {
                return unexpect_loc_error(f, "input.subrange takes 1 or 2 arguments, got {}", n);
            }
            if (args.positional || args.named != 1) {
                return unexpect_loc_error(f, "input.subrange with other arguments");
            }
            MAYBE_VOID(ok, need_byte(f, "input.subrange"));
            auto offset = lowering::subrange_offset(lc, f);
            const bool to_end = bool(strip_paren(a, len).as_any<Range>());
            auto inner = format_of(a, t);
            auto arr = t.as_any<ArrayType>();
            auto of = inner ? inner : arr ? format_of(a, strip_arrays(a, arr)) : Node<Format>{};
            if (of) {
                if (auto* req = tables.table<Requirements>().get(of); req && req->decode_offset) {
                    return unexpect_loc_error(f, "input.offset or input.align inside input.subrange: _io.pos of a .ksy counts from the start of the range, not of the input");
                }
                if (offset && lowering::decode_reaches(lc, of, format)) {
                    return unexpect_loc_error(f, "format {} reads itself again through input.subrange with an offset, which can go on without end", name_of(a, format));
                }
            }
            std::string size;
            Val n;
            if (!to_end) {
                MAYBE(v, count(len, f, !offset));
                n = v;
                size = v.text;
            }
            if (!offset) {
                return region(f, fi, t, Region{.size = size, .range = truth(size, n.prec)});
            }
            MAYBE(where, count(offset, f, false));
            // 範囲が入力の中にある事。長さが 0 の時も確かめる
            auto end = to_end ? place(where, prec_arith) : std::format("{} + {}", place(where, prec_atom), place(n, prec_atom));
            MAYBE_VOID(inside, check(truth(end + " <= _root._io.size", prec_compare), f));
            return region(f, fi, t, Region{.size = size, .range = truth(size, n.prec), .instance = true, .io = "_root._io", .pos = where.text});
        }

        // 範囲の中で field を読む。
        struct Region {
            std::string size;  // 空なら終わりまで
            Val range;
            bool instance = false;  // 今の位置からではなく、pos から読む
            std::string io;
            std::string pos;
        };

        expected<void> region(Node<Field> f, FieldInfo& fi, Node<Type> t, const Region& at_range) {
            auto inner = format_of(a, t);
            auto arr = t.as_any<ArrayType>();
            std::string type_name;
            bool plain = false;
            bool holder = false;
            std::string exact;  // 個数の書いてある byte 列の長さ
            if (inner) {
                MAYBE(id, type_ref(inner, f));
                type_name = id;
            }
            else if (arr) {
                auto len = arr.ref(a)->length;
                const bool counted = len && !strip_paren(a, len).as_any<Range>();
                plain = is_byte(arr.ref(a)->element_type);
                if (counted) {
                    MAYBE(n, count(len, f, false));
                    exact = place(n, prec_arith);
                }
                if (!plain) {
                    MAYBE(id, holder_type(f, fi, arr, counted));
                    type_name = id;
                    holder = true;
                }
            }
            else {
                auto bits = fixed_bits(t);
                if (!bits || *bits % 8 != 0 || t.as_any<StrLiteralType>()) {
                    return unexpect_loc_error(f, "a field of type {}, read from a range", unparse_node(a, t));
                }
                MAYBE(id, value_type(f, fi, t));
                type_name = id;
                holder = true;
            }
            auto id = fi.id;
            if (holder) {
                MAYBE(raw, helper_id(f, id + "_range"));
                MAYBE_VOID(made, add_instance(f, id, std::string(name_of(a, f)), raw + (arr ? ".items" : ".value")));
                id = raw;
            }
            const bool rest = !plain && !at_range.size.empty();  // 読み残しは失敗 (rebrgen の ADR 0060)
            auto put = [&](Attr& at) {
                if (at_range.size.empty()) {
                    at.set("size-eos", "true");
                }
                else {
                    at.set("size", kaitai::yaml_text(at_range.size));
                }
                if (!plain) {
                    at.set("type", type_name);
                }
            };
            if (!at_range.instance) {
                MAYBE(at, add(f, id, !holder));
                put(*at);
                if (rest) {
                    at->valid.push_back("_._io.eof");
                }
                if (plain && !exact.empty()) {
                    at->valid.push_back("_.size == " + exact);
                }
                at->can_check = true;
                return {};
            }
            if (id.empty()) {
                MAYBE(made, helper_id(f, "at_offset"));
                id = made;
            }
            Attr at;
            at.id = id;
            if (!holder && !fi.id.empty()) {
                at.orig = original_name(f);
            }
            if (!at_range.io.empty()) {
                at.set("io", at_range.io);
            }
            at.set("pos", kaitai::yaml_text(at_range.pos));
            put(at);
            MAYBE(guard, guard_text());
            at.condition = guard;
            type->instances.push_back(std::move(at));
            // instance は使うまで読まれない。読める事を、この場で確かめる
            return check(truth(!plain ? id + "._io.eof" : exact.empty() ? id + ".size >= 0" : id + ".size == " + exact, prec_compare), f);
        }

        // 整数、浮動小数、enum の値 1 つだけを持つ型。
        expected<std::string> value_type(Node<Field> f, FieldInfo& fi, Node<Type> t) {
            auto id = type->id + "_" + fi.id + "_range";
            if (fi.id.empty() || names.contains(id)) {
                return unexpect_loc_error(f, "the .ksy needs a type named {} for itself", id);
            }
            names.emplace(id, f);
            helpers.push_back(std::make_unique<TypeDef>(TypeDef{.id = id}));
            auto* range = helpers.back().get();
            type_order.push_back(range);
            auto* outer = std::exchange(type, range);
            auto outer_receivers = std::exchange(receivers, {"_parent."});
            Attr value;
            value.id = "value";
            type->seq.push_back(value);
            auto r = element(&type->seq.back(), f, t, f);
            type = outer;
            receivers = std::move(outer_receivers);
            if (!r) {
                return unexpect(std::move(r.error()));
            }
            return id;
        }

        // 要素の並びだけを持つ型。範囲の中で、終わりまでか、書いてある数だけ読む。
        expected<std::string> holder_type(Node<Field> f, FieldInfo& fi, Node<ArrayType> arr, bool counted) {
            auto id = type->id + "_" + fi.id + "_range";
            if (fi.id.empty() || names.contains(id)) {
                return unexpect_loc_error(f, "the .ksy needs a type named {} for itself", id);
            }
            auto elem = bare(arr.ref(a)->element_type);
            const auto progress = counted ? lowering::Progress::some : lowering::element_progress(lc, elem);
            if (progress == lowering::Progress::none) {
                return unexpect_loc_error(f, "an element of this array takes no bytes, so an array without a length never ends");
            }
            if (progress == lowering::Progress::maybe) {
                MAYBE_VOID(marked, mark_start(elem, f));
            }
            names.emplace(id, f);
            helpers.push_back(std::make_unique<TypeDef>(TypeDef{.id = id}));
            auto* range = helpers.back().get();
            type_order.push_back(range);
            auto* outer = std::exchange(type, range);
            auto outer_arms = std::exchange(arms, {});
            auto outer_receivers = std::exchange(receivers, {"_parent."});
            Attr items;
            items.id = "items";
            type->seq.push_back(items);
            auto r = element(&type->seq.back(), f, elem, f);
            if (r && counted) {
                auto n = int_value(arr.ref(a)->length);
                if (n) {
                    type->seq.back().set("repeat", "expr").set("repeat-expr", kaitai::yaml_text(times(*n)));
                }
                else {
                    r = unexpect(std::move(n.error()));
                }
            }
            else if (r) {
                type->seq.back().set("repeat", "eos");
                if (progress == lowering::Progress::maybe) {
                    type->seq.back().valid.push_back(element_moves);
                }
            }
            type = outer;
            arms = std::move(outer_arms);
            receivers = std::move(outer_receivers);
            if (!r) {
                return unexpect(std::move(r.error()));
            }
            return id;
        }

        // 要素が進んだか。Kaitai の「終わりまで」は、進まない要素があると終わらない。
        static constexpr const char* element_moves = "_io.pos > _.start_pos";

        expected<TypeDef*> element_type(Node<Type> t, NodeAny at, const std::string& extra) {
            auto s = format_of(a, t);
            if (!s) {
                return unexpect_loc_error(at, "the elements of this array have to be formats for a .ksy to find the end of the array");
            }
            MAYBE(id, type_id(s));
            if (std::ranges::any_of(info(s).fields, [&](auto& fi) { return fi.base == extra || fi.id == extra; })) {
                return unexpect_loc_error(at, "the .ksy needs the name {} for itself, and format {} has it already", extra, name_of(a, s));
            }
            return types.at(s.id()).get();
        }

        // `repeat: until` の要素の検査。ksc は `valid` も書けるが、Java では compile できない
        // (`_it` を 2 度宣言する)。検査に落ちた要素で止め、最後の要素を後で調べる。
        expected<void> repeat_until_valid(Node<Field> f, std::size_t slot, const Val& until, const std::vector<std::string>& each, const std::string& unless = "") {
            auto& items = type->seq[slot];
            auto ok = truth("true", prec_atom);
            for (auto& one : each) {
                ok = both(ok, truth(one, prec_or));
            }
            items.set("repeat", "until").set("repeat-until", kaitai::yaml_text(either(until, not_(ok)).text));
            if (each.empty()) {
                return {};
            }
            if (items.id.empty()) {
                return unexpect_loc_error(f, "an array without a name whose elements are checked until one ends it");
            }
            auto last = [&](std::string_view text) {
                auto word = [](char c) { return c == '_' || std::isalnum(static_cast<unsigned char>(c)); };
                std::string out;
                for (std::size_t i = 0; i < text.size(); i++) {
                    const bool item = text[i] == '_' && (i == 0 || (!word(text[i - 1]) && text[i - 1] != '.')) && (i + 1 == text.size() || !word(text[i + 1]));
                    out += item ? items.id + ".last" : std::string(1, text[i]);
                }
                return out;
            };
            auto at_last = truth(last(ok.text), ok.prec);
            at_last = unless.empty() ? at_last : either(truth(unless, prec_or), at_last);
            return check(at_last, f);
        }

        // 要素の型に、始まりの位置を残す。
        expected<void> mark_start(Node<Type> elem, NodeAny at) {
            MAYBE(t, element_type(elem, at, "start_pos"));
            if (std::ranges::any_of(t->instances, [](auto& x) { return x.id == "start_pos"; })) {
                return {};
            }
            Attr v;
            v.id = "start_pos";
            v.set("value", "_io.pos");
            t->instances.push_back(std::move(v));
            Attr now;  // instance の値は最初に使った時に決まる
            now.set("size", "0");
            now.valid.push_back("start_pos >= 0");
            now.arms = {std::uint32_t(-1)};
            t->seq.insert(t->seq.begin(), std::move(now));
            return {};
        }

        // `items :[..]Item` の後ろが文字列: それが次に来るまで。
        expected<void> elements_until(Node<Field> f, FieldInfo& fi, Node<Type> elem, const FieldArgs& args, const std::string& end, bool may_stop) {
            if (end.empty() || args.expected || fi.id.empty()) {
                return unexpect_loc_error(f, "an array that ends at this string");
            }
            const auto ahead = std::format("ahead_{}", end.size());
            auto peek = [&](std::string id) {
                Attr v;
                v.id = std::move(id);
                v.set("pos", "_io.pos").set("size", std::to_string(end.size()));
                return v;
            };
            MAYBE(t, element_type(elem, f, ahead));
            if (std::ranges::none_of(t->instances, [&](auto& x) { return x.id == ahead; })) {
                t->instances.push_back(peek(ahead));
            }
            MAYBE(first, helper_id(f, fi.id + "_ahead"));
            type->instances.push_back(peek(first));
            MAYBE(at, add(f, fi.id));
            const auto slot = type->seq.size() - 1;
            MAYBE_VOID(set, element(at, f, elem, f));
            auto& done = type->seq[slot];
            auto more = truth(std::format("{} != {}", first, byte_list(end)), prec_compare);
            done.condition = done.condition.empty() ? more.text : both(truth(done.condition, prec_or), more).text;
            auto until = truth(std::format("_.{} == {}", ahead, byte_list(end)), prec_compare);
            auto none = truth(std::format("{} == {}", first, byte_list(end)), prec_compare);
            return repeat_until_valid(f, slot, until, may_stop ? std::vector<std::string>{element_moves} : std::vector<std::string>{}, none.text);
        }

        // `items :[..]Item` の後ろが、長さの分かる物: 残りからその長さを除いた所まで。
        expected<void> elements_before(Node<Field> f, FieldInfo& fi, Node<ArrayType> arr, const FieldArgs& args, const Val& tail) {
            auto elem = bare(arr.ref(a)->element_type);
            const auto left = "_io.size - _io.pos - " + place(tail, prec_atom);
            if (auto bits = fixed_bits(elem)) {
                MAYBE(at, add(f, fi.id));
                const auto slot = type->seq.size() - 1;
                MAYBE_VOID(set, element(at, f, elem, f));
                const auto n = *bits / 8;
                // 割り切れない時は 1 つ多く読もうとして、この配列か後ろの field が失敗する。
                // ksc の Java は 1 つ読むごとに個数の式を計算し直すので、位置を見る式は instance に置く
                MAYBE(id, helper_id(f, (fi.id.empty() ? std::format("items_{}", slot) : fi.id) + "_count"));
                MAYBE_VOID(made, add_instance(f, id, "", n == 1 ? left : std::format("({} + {}) / {}", left, n - 1, n)));
                type->seq[slot].set("repeat", "expr").set("repeat-expr", id);
                return element_expected(f, arr, args, slot, false);
            }
            if (args.expected) {
                return unexpect_loc_error(f, "an array without a length, of elements without a fixed size, with a value to compare");
            }
            auto s = format_of(a, elem);
            if (auto* req = s ? tables.table<Requirements>().get(s) : nullptr; !req || req->decode_offset || req->decode_remain) {
                return unexpect_loc_error(f, "elements that use the position or the end of the input, before other fields");
            }
            return region(f, fi, arr, Region{.size = left, .range = truth(left, prec_arith)});
        }

        // `x :T(input = data)`: data を読んだ所を、もう 1 度読む (rebrgen の ADR 0070)。
        std::optional<std::set<std::uint32_t>> read_again;

        Node<Field> bytes_field(Node<Expr> source) {
            auto name = referenced_name(a, strip_paren(a, source));
            return name ? target_of(name).as_any<Field>() : Node<Field>{};
        }

        bool is_read_again(Node<Field> f) {
            if (!read_again) {
                read_again.emplace();
                std::vector<Node<Field>> sources;
                each_node<Field>(a, [&](Node<Field> x) {
                    if (is_layout_field(a, x)) {
                        if (auto src = lowering::bytes_input(lc, x)) {
                            if (auto s = bytes_field(src)) {
                                sources.push_back(s);
                            }
                        }
                    }
                });
                for (auto s : sources) {
                    if (auto group = group_of(s, s)) {
                        for (auto* fi : *group) {
                            read_again->insert(fi->field.id());
                        }
                    }
                }
            }
            return read_again->contains(f.id());
        }

        expected<void> from_bytes(Node<Field> f, FieldInfo& fi, Node<Type> t, Node<Expr> source, const FieldArgs& args) {
            if (args.positional || args.named != 1) {
                return unexpect_loc_error(f, "input = <bytes> with other arguments");
            }
            auto data = bytes_field(source);
            if (!data) {
                return unexpect_loc_error(source, "input = <bytes>: only a field can be read again in a .ksy");
            }
            MAYBE(group, group_of(data, source));
            MAYBE(v, expr(source));
            if (v.k != Val::K::bytes || group.size() != 1 || !v.text.ends_with(group[0]->id)) {
                return unexpect_loc_error(source, "input = <bytes>: only one field of bytes can be read again in a .ksy");
            }
            if (lowering::byte_map(lc, group[0]->field) || lowering::subrange_offset(lc, group[0]->field) || lowering::bytes_input(lc, group[0]->field)) {
                return unexpect_loc_error(source, "input = <bytes>: these bytes are not in the input as they are, one after the other");
            }
            auto s = format_of(a, strip_arrays(a, t));
            if (auto* req = s ? tables.table<Requirements>().get(s) : nullptr; req && req->decode_offset) {
                return unexpect_loc_error(f, "input.offset or input.align inside input = <bytes>: _io.pos of a .ksy counts from the start of the range");
            }
            const auto prefix = v.text.substr(0, v.text.size() - group[0]->id.size());
            return region(f, fi, t, Region{.size = v.text + ".size", .range = truth("", prec_atom), .instance = true, .io = prefix.empty() ? "" : prefix + "_io", .pos = v.text + "_start"});
        }

        // 後でもう 1 度読む field の、始まりの位置を残す。
        expected<void> keep_start(Node<Field> f, FieldInfo& fi) {
            MAYBE_VOID(ok, need_byte(f, "a field that is read again"));
            MAYBE(id, helper_id(f, fi.id + "_start"));
            MAYBE_VOID(made, add_instance(f, id, "", "_io.pos"));
            reads_position = true;
            return check(truth(id + " >= 0", prec_compare), f);
        }

        // `Payload :[len]u8(input = input.map(unmask))` のうち、鍵との xor。
        struct Xor {
            Node<Expr> condition;  // null ならいつも
            Node<Expr> key;
        };

        expected<Xor> xor_map(const lowering::ByteMap& map) {
            auto refuse = [&]() {
                return unexpect_loc_error(map.call, "input.map with this fn: a .ksy can only write a fn that is `b ^ key[i % key.length]`, or that under an `if` with `return b` otherwise");
            };
            auto name = referenced_name(a, strip_paren(a, map.decode));
            auto fn = name ? target_of(name).as_any<Function>() : Node<Function>{};
            if (!fn || fn.ref(a)->parameters.size() != 2) {
                return refuse();
            }
            auto params = fn.ref(a)->parameters;
            auto is_param = [&](Node<Expr> e, std::size_t i) {
                e = strip_paren(a, e);
                while (auto c = e.as_any<Cast>()) {
                    e = strip_paren(a, c.ref(a)->arguments.ref(a)->arguments[0].ref(a)->value);
                }
                auto r = e.as_any<Reference>();
                return r && target_of(r.ref(a)->name) == params[i];
            };
            auto returned = [&](Node<Body> b) -> Node<Expr> {
                if (!b || b.ref(a)->statements.size() != 1) {
                    return nullref;
                }
                auto r = b.ref(a)->statements[0].as_any<Return>();
                return r ? strip_paren(a, r.ref(a)->expr) : Node<Expr>{};
            };
            auto key_of = [&](Node<Expr> e) -> Node<Expr> {
                auto x = e.as_any<Binary>();
                if (!x || x.ref(a)->op != BinaryOp::bit_xor) {
                    return nullref;
                }
                auto l = x.ref(a)->left;
                auto r = x.ref(a)->right;
                auto ix = strip_paren(a, is_param(l, 0) ? r : l).as_any<Index>();
                if (!ix || !(is_param(l, 0) || is_param(r, 0))) {
                    return nullref;
                }
                auto at = strip_paren(a, ix.ref(a)->index).as_any<Binary>();
                auto arr = bare(ix.ref(a)->base.ref(a)->type);
                if (arr.as_any<UnionType>()) {
                    auto key_name = referenced_name(a, strip_paren(a, ix.ref(a)->base));
                    auto key_field = key_name ? target_of(key_name).as_any<Field>() : Node<Field>{};
                    auto group = key_field ? group_of(key_field, e) : expected<std::vector<FieldInfo*>>{};
                    arr = group && group->size() == 1 ? bare((*group)[0]->field.ref(a)->type) : Node<Type>{};
                }
                auto bytes = arr.as_any<ArrayType>();
                if (!at || at.ref(a)->op != BinaryOp::mod || !is_param(at.ref(a)->left, 1) || !bytes || !is_byte(bytes.ref(a)->element_type)) {
                    return nullref;
                }
                auto n = const_uint(a, tables, at.ref(a)->right);
                auto have = const_uint(a, tables, bytes.ref(a)->length);
                auto length = strip_paren(a, at.ref(a)->right).as_any<MemberAccess>();
                const bool whole = (n && have && *n == *have && *n > 0) ||
                                   (length && ident_text(a, length.ref(a)->member) == "length" && unparse_node(a, length.ref(a)->base) == unparse_node(a, ix.ref(a)->base));
                return whole ? ix.ref(a)->base : Node<Expr>{};
            };
            auto& body = fn.ref(a)->body.ref(a)->statements;
            Xor out;
            if (body.size() == 1) {
                out.key = key_of(returned(fn.ref(a)->body));
            }
            else if (auto branch = body.size() == 2 ? body[0].as_any<If>() : Node<If>{}; branch && branch.ref(a)->blocks.size() == 1) {
                auto cs = branch.ref(a)->blocks[0].as_any<ConditionalStatement>();
                auto rest = body[1].as_any<Return>();
                if (cs && rest && is_param(rest.ref(a)->expr, 0)) {
                    out.condition = cs.ref(a)->condition;
                    out.key = key_of(returned(cs.ref(a)->body));
                }
            }
            if (!out.key) {
                return refuse();
            }
            return out;
        }

        expected<void> mapped(Node<Field> f, FieldInfo& fi, const lowering::ByteMap& map, Node<Type> t) {
            auto arr = t.as_any<ArrayType>();
            auto len = arr ? arr.ref(a)->length : Node<Expr>{};
            if (map.after_subrange || !len || strip_paren(a, len).as_any<Range>() || !is_byte(arr.ref(a)->element_type) || fi.id.empty()) {
                return unexpect_loc_error(map.call, "input.map of a field other than [n]u8 is not supported by nast2kaitai");
            }
            MAYBE_VOID(ok, need_byte(f, "input.map"));
            MAYBE(how, xor_map(map));
            MAYBE(n, count(len, f, true));
            MAYBE(key, expr(how.key));
            auto put = [&](std::string id, bool masked, bool original) -> expected<void> {
                MAYBE(at, add(f, std::move(id), original));
                at->set("size", kaitai::yaml_text(n.text));
                if (masked) {
                    at->set("process", std::format("xor({})", key.text));
                }
                return {};
            };
            if (!how.condition) {
                return put(fi.id, true, true);
            }
            MAYBE(cond, condition(how.condition));
            MAYBE(masked, helper_id(f, fi.id + "_masked"));
            MAYBE(plain, helper_id(f, fi.id + "_plain"));
            auto b = builder(f);
            arms.push_back({f.id(), how.condition});
            auto r = put(masked, true, false);
            arms.back().second = b.not_(how.condition, b.bool_type());
            r = r ? put(plain, false, false) : r;
            arms.pop_back();
            if (!r) {
                return r;
            }
            return add_instance(f, fi.id, std::string(name_of(a, f)), std::format("{} ? {} : {}", cond.text, masked, plain));
        }

        // ---- 文 ----

        expected<void> body(Node<Body> b) {
            if (!b) {
                return {};
            }
            auto list = b.ref(a)->statements;
            for (std::size_t i = 0; i < list.size(); i++) {
                MAYBE_VOID(ok, statement(list[i], b, i));
                MAYBE_VOID(placed, settle());
                mark_cut();
            }
            return {};
        }

        // 1 つの腕が seq に置いた項目
        struct ArmItems {
            std::size_t from = 0;
            std::size_t to = 0;
            std::vector<std::size_t> cuts;
        };

        // ksc は、bit の並びの後で byte を読む項目の前に、`if` の外で byte に揃える命令を置く
        // (Python と Java だけは読む時に揃える)。だから byte を読む所では、通らない腕も含めて
        // どの道も byte の頭にいなければならない。腕は 1 つしか通らないので、
        // 全部の腕の始めの bit、byte の頭から頭まで、終わりの bit、の順に並べ替えてよい。
        expected<void> order_arms(Node<ConditionalExpr> c, const std::vector<ArmItems>& parts) {
            if (parts.empty()) {
                return {};
            }
            auto& seq = type->seq;
            const auto begin = parts.front().from;
            std::vector<Attr> out;
            auto take = [&](std::size_t from, std::size_t to) {
                for (auto i = from; i < to; i++) {
                    out.push_back(std::move(seq[i]));
                }
            };
            if (std::ranges::any_of(parts, [](auto& p) { return p.cuts.empty(); })) {
                // どこにも揃う所が無い腕がある。全部が bit なら、そのままでよい
                for (auto i = begin; i < seq.size(); i++) {
                    auto& at = seq[i];
                    if (at.is_bits()) {
                        continue;
                    }
                    const bool only_check = at.id.empty() && !at.fixed && at.props.size() == 1 && at.props[0] == std::pair<std::string, std::string>{"size", "0"};
                    if (!only_check) {
                        return unexpect_loc_error(c, "one arm of this branch reads whole bytes while another is in the middle of a byte, and most targets of Kaitai align to a byte for both");
                    }
                }
                std::vector<Attr> kept;
                for (auto i = begin; i < seq.size(); i++) {
                    auto& at = seq[i];
                    if (at.is_bits()) {
                        kept.push_back(std::move(at));
                        continue;
                    }
                    for (auto& v : at.valid) {
                        auto ok = truth(v, prec_or);
                        waiting.push_back(at.condition.empty() ? ok : either(not_(truth(at.condition, prec_or)), ok));
                    }
                }
                seq.resize(begin);
                std::ranges::move(kept, std::back_inserter(seq));
                return {};
            }
            for (auto& p : parts) {
                for (auto i = p.from; i < p.to; i++) {
                    if ((i < p.cuts.front() || i >= p.cuts.back()) && !seq[i].is_bits()) {
                        return unexpect_loc_error(c, "an arm of this branch reads whole bytes in the middle of a byte");
                    }
                }
            }
            for (auto& p : parts) {
                take(p.from, p.cuts.front());
            }
            for (auto& p : parts) {
                for (auto cut : p.cuts) {
                    cuts.push_back(begin + out.size() + cut - p.cuts.front());
                }
                take(p.cuts.front(), p.cuts.back());
            }
            for (auto& p : parts) {
                take(p.cuts.back(), p.to);
            }
            seq.resize(begin);
            std::ranges::move(out, std::back_inserter(seq));
            return {};
        }

        expected<void> statement(Node<Statement> s, Node<Body> b, std::size_t index) {
            hoisted.clear();
            reads_position = false;
            if (auto f = s.as_any<Field>()) {
                return field(f, b, index);
            }
            if (auto c = s.as_any<ConditionalExpr>()) {
                return branch(c);
            }
            if (auto def = s.as_any<VariableDefinition>()) {
                return define(def);
            }
            if (auto as = s.as_any<Assert>()) {
                MAYBE_VOID(ok, reads().check_reads(s));
                MAYBE(v, condition(as.ref(a)->expr));
                return check(v, s);
            }
            if (s.as_any<ExplicitError>()) {
                return check(truth("false", prec_atom), s);
            }
            if (auto as = s.as_any<Assign>()) {
                return assign(as);
            }
            if (s.as_any<Loop>() || s.as_any<RangeLoop>()) {
                return unexpect_loc_error(s, "a loop in a format: a .ksy can only repeat a field");
            }
            if (auto order = s.as_any<SpecifyOrder>()) {
                states_at[order.id()] = states;
            }
            switch (codec_role(s.type())) {
                case CodecRole::directive:
                case CodecRole::declaration:
                    return {};
                case CodecRole::expression:
                    if (!has_call(a, s.as_any<Expr>())) {
                        return {};
                    }
                    return reads().check_reads(s);
                default:
                    return unexpect_loc_error(s, "{} in a format cannot be written in a .ksy", kind_text(s.type()));
            }
        }

        // `error("..")` で必ず終わる腕。後ろを読まないので、位置も state も他の腕と合わせなくてよい。
        bool always_fails(Node<Body> b) {
            auto& list = b.ref(a)->statements;
            return !list.empty() && list.back().as_any<ExplicitError>();
        }

        expected<void> branch(Node<ConditionalExpr> c) {
            Node<ConditionalExpr> chain = c;
            if (auto m = c.as_any<Match>(); m && !lowering::is_trial_match(a, c)) {
                MAYBE_VOID(ok, reads().check_reads(m.ref(a)->condition));
                chain = lowering::lower_match(lc, m);
            }
            bool all = false;
            MAYBE(list, arms_of(c, &all));
            const auto states_before = states;
            std::vector<States> states_end;
            for (auto& arm : list) {
                if (arm.condition) {
                    states_at[arm.condition.id()] = states;
                }
            }
            if (chain) {
                MAYBE_VOID(ok, reads().check_conditions(chain));
            }
            const auto before = bit_at;
            const auto run = bit_run;
            std::set<int> after;
            std::optional<std::string> merged_run;
            auto merge_run = [&]() -> expected<void> {
                if (!aligned()) {
                    if (merged_run && *merged_run != bit_run) {
                        return unexpect_loc_error(c, "the arms of this branch end in the middle of a byte with different bit orders");
                    }
                    merged_run = bit_run;
                }
                return {};
            };
            std::vector<ArmItems> parts;
            auto outer_cuts = std::exchange(cuts, {});
            auto held = std::exchange(waiting, {});  // 腕の外の検査は、1 つの腕の中に置けない
            for (auto& arm : list) {
                bit_at = before;
                bit_run = run;
                const auto from = type->seq.size();
                cuts.clear();
                if (aligned()) {
                    cuts.push_back(from);
                }
                if (arm.condition) {
                    MAYBE(v, condition(arm.condition));
                    if (std::exchange(reads_position, false)) {
                        return unexpect_loc_error(c, "input.offset in the condition of a branch");
                    }
                }
                states = states_before;
                arms.push_back({arm.body.id(), arm.condition});
                auto r = body(arm.body);
                arms.pop_back();
                states_end.push_back(states);
                if (!r) {
                    return r;
                }
                if (!always_fails(arm.body)) {
                    after.insert(bit_at.begin(), bit_at.end());
                    MAYBE_VOID(same, merge_run());
                }
                else if (cuts.empty()) {
                    cuts.push_back(type->seq.size());  // この後は読まないので、byte の頭かを問わない
                }
                parts.push_back({from, type->seq.size(), std::exchange(cuts, {})});
                std::ranges::move(waiting, std::back_inserter(held));
                waiting.clear();
            }
            if (!all) {
                after.insert(before.begin(), before.end());
                bit_at = before;
                bit_run = run;
                MAYBE_VOID(same, merge_run());
                const auto end = type->seq.size();
                parts.push_back({end, end, aligned() ? std::vector{end} : std::vector<std::size_t>{}});
            }
            waiting = std::move(held);
            cuts = std::move(outer_cuts);
            bit_at = after.empty() ? before : after;
            bit_run = merged_run.value_or(run);
            MAYBE_VOID(chosen, merge_states(c, list, all, states_before, states_end));
            return order_arms(c, parts);
        }

        expected<void> define(Node<VariableDefinition> def) {
            if (is_reassigned(def)) {
                return unexpect_loc_error(def, "variable {} is assigned to again, and a value of a .ksy cannot change", name_of(a, def));
            }
            MAYBE_VOID(ok, reads().check_reads(def.ref(a)->value));
            MAYBE(v, expr(def.ref(a)->value));
            auto& in = info(format);
            const auto id = value_id(name_of(a, def));
            const bool position = std::exchange(reads_position, false);
            const bool taken = !helper_id(def, id);
            states_at[def.id()] = states;
            if (taken || const_int(a, tables, def.ref(a)->value)) {
                if (position) {
                    return unexpect_loc_error(def, "the .ksy needs the name {} for the position, and the format has it already", id);
                }
                return {};  // 使う所にそのまま書く
            }
            MAYBE_VOID(made, add_instance(def, id, "", stored(v).text));
            in.variables[def.id()] = {id, v};
            if (position) {
                // instance の値は最初に使った時に決まり、そのまま残る。ここで使っておく
                reads_position = true;
                return check(truth(id + " >= 0", prec_compare), def);
            }
            return {};
        }

        // 腕に分かれた同じ名前の field を、元の名前の 1 つの値にする。
        expected<void> merge(FormatInfo& in) {
            for (auto& [base, group] : in.by_base) {
                if (group.size() == 1) {
                    continue;
                }
                auto kind = merged_kind(group, group[0]->field);
                if (!kind) {
                    continue;  // 腕ごとの名前だけになる。式で使う所は error になる
                }
                std::optional<Val> value;
                auto any = truth("false", prec_atom);
                const bool everywhere = group[0]->branch_exhaustive && group.size() == group[0]->branch_arms &&
                                        std::ranges::all_of(group, [&](auto* fi) { return fi->branch == group[0]->branch; });
                std::vector<Val> guards;
                for (auto* fi : group) {
                    Val g = truth("true", prec_atom);
                    if (fi->guard) {
                        MAYBE(v, condition(fi->guard));
                        g = v;
                    }
                    guards.push_back(g);
                    any = either(any, g);
                }
                for (std::size_t i = group.size(); i-- > 0;) {
                    MAYBE(v, read_kind(group[i]->field.ref(a)->type, group[i]->id, group[i]->field));
                    if (kind->k == Val::K::int_) {
                        v = as_int(v);
                    }
                    if (value) {
                        MAYBE(next, choose(guards[i], v, *value, group[i]->field));
                        v = next;
                    }
                    value = v;
                }
                Attr at;
                at.id = base;
                at.orig = original_name(group[0]->field);
                at.set("value", kaitai::yaml_text(stored(*value).text));
                if (!(everywhere && group[0]->labels.size() == 1)) {
                    at.condition = any.text == "true" ? "" : any.text;
                }
                type->instances.push_back(std::move(at));
            }
            return {};
        }

        // `config.type = u16`: 全体を 1 つの整数で読み、field は instance で切り出す (ADR 0052)。
        expected<bool> word(Node<Format> f) {
            auto w = lowering::word_format(lc, f);
            if (!w || !w->not_applied.empty() || !w->type) {
                return false;
            }
            auto layout = lowering::bit_layout(lc, f);
            if (layout.flat.size() != 1 || !layout.complete()) {
                return unexpect_loc_error(f, "config.type of this format");
            }
            const char* why = nullptr;
            auto shape = lowering::bit_group_shape(lc, layout.flat[0], &why);
            if (!shape) {
                return unexpect_loc_error(f, "{}", why ? why : "config.type of this format");
            }
            if (shape->follows_byte_order || shape->byte_order == Endian::native) {
                return unexpect_loc_error(f, "config.type with a byte order that is not fixed is not supported by nast2kaitai");
            }
            MAYBE(raw, helper_id(f, "word"));
            Attr at;
            at.id = raw;
            const auto n = shape->bytes;
            const bool little = shape->byte_order == Endian::little;
            const bool native_size = n == 1 || n == 2 || n == 4 || n == 8;
            at.set("type", native_size ? std::format("u{}{}", n, n == 1 ? "" : std::string(little ? kaitai::little_mark : kaitai::big_mark))
                                       : std::format("b{}{}", n * 8, little ? "le" : ""));
            at.can_check = true;
            type->seq.push_back(at);
            for (auto& m : shape->members) {
                auto* fi = field_infos.at(m.field.id());
                if (m.element || !m.path.empty()) {
                    return unexpect_loc_error(m.field, "config.type with this field");
                }
                std::string part = m.shift ? std::format("({} >> {}) & 0x{:x}", raw, m.shift, m.mask) : std::format("{} & 0x{:x}", raw, m.mask);
                if (m.bits >= 32) {
                    part = std::format("({}).as<{}8>", part, m.bits == 64 && !m.is_signed ? 'u' : 's');
                }
                if (m.is_signed) {
                    part = std::format("(({}) ^ {}) - {}", part, lowering::sign_bit(m.bits), lowering::sign_bit(m.bits));
                    part = m.bits > 32 ? "(" + part + ").as<s8>" : part;
                }
                else if (m.bits == 1 && !m.is_enum) {
                    part = std::format("({}) != 0", part);
                }
                Val self;
                if (fi->id.empty()) {
                    MAYBE(kind, read_kind(m.type, "(" + part + ")", m.field));
                    self = kind;
                }
                else {
                    Attr v;
                    v.id = fi->id;
                    v.orig = std::string(name_of(a, m.field));
                    v.set("value", kaitai::yaml_text(part));
                    if (auto en = bare(m.type).as_any<EnumType>()) {
                        MAYBE(def, enum_def(en.ref(a)->base));
                        v.set("enum", def->id);
                    }
                    type->instances.push_back(std::move(v));
                    MAYBE(kind, read_kind(m.type, fi->id, m.field));
                    self = kind;
                }
                if (m.expected) {
                    if (fi->id.empty() && self.k == Val::K::enum_) {
                        self.k = Val::K::int_;
                    }
                    MAYBE(ok, expected_check(m.field, m.expected, self));
                    type->seq.back().valid.push_back(ok);
                }
            }
            return true;
        }

        // ---- 決まった形の fn decode ----

        // 要素を 1 つずつ読み、配列の後ろに足し、条件で止まる fn decode。`repeat: until` と同じ。
        //   items :[]T
        //   fn decode():
        //       for:
        //           b := input.get(T)
        //           items[items.length] = b
        //           if <b の条件>:
        //               break
        struct ReadUntil {
            Node<Field> field;
            Node<VariableDefinition> element;
            std::vector<Node<Statement>> steps;  // 止まる `if` と、要素から計算する変数。書いてある順
        };

        // 文が 1 つでもこの形と違えば無い。似た形を推測で直さない。
        std::optional<ReadUntil> read_until(Node<Format> f, Node<Function> decode) {
            ReadUntil out;
            for (auto& s : f.ref(a)->body.ref(a)->statements) {
                if (auto field = s.as_any<Field>(); field && !out.field) {
                    out.field = field;
                }
                else if (!s.as_any<Function>() && !s.as_any<Metadata>()) {
                    return std::nullopt;
                }
            }
            auto arr = out.field ? bare(out.field.ref(a)->type).as_any<ArrayType>() : Node<ArrayType>{};
            auto args = out.field ? field_args(a, out.field) : FieldArgs{};
            if (!arr || args.named || args.positional) {
                return std::nullopt;
            }
            auto len = arr.ref(a)->length;
            auto range = len ? strip_paren(a, len).as_any<Range>() : Node<Range>{};
            if (len && (!range || range.ref(a)->start || range.ref(a)->end)) {
                return std::nullopt;
            }
            auto& outer = decode.ref(a)->body.ref(a)->statements;
            auto loop = outer.size() == 1 ? outer[0].as_any<Loop>() : Node<Loop>{};
            if (!loop || loop.ref(a)->init || loop.ref(a)->condition || loop.ref(a)->step || loop.ref(a)->body.ref(a)->statements.empty()) {
                return std::nullopt;
            }
            auto& inner = loop.ref(a)->body.ref(a)->statements;
            out.element = inner[0].as_any<VariableDefinition>();
            auto get = out.element ? strip_paren(a, out.element.ref(a)->value).as_any<Call>() : Node<Call>{};
            if (!get || is_reassigned(out.element) || !is_stream_call(a, get, SpecialLiteralKind::input_, "get")) {
                return std::nullopt;
            }
            auto get_args = get.ref(a)->arguments;
            auto read = bare(get.ref(a)->type);
            auto elem = bare(arr.ref(a)->element_type);
            const bool same = format_of(a, elem) ? format_of(a, elem) == format_of(a, read) : is_byte(elem) && is_byte(read);
            if (!same || (get_args && get_args.ref(a)->arguments.size() > 1)) {
                return std::nullopt;
            }
            auto appends = [&](Node<Statement> s) {
                auto as = s.as_any<Assign>();
                auto ix = as && as.ref(a)->op == BinaryOp::assign ? strip_paren(a, as.ref(a)->assignee).as_any<Index>() : Node<Index>{};
                auto at = ix ? strip_paren(a, ix.ref(a)->index).as_any<MemberAccess>() : Node<MemberAccess>{};
                auto refers = [&](Node<Expr> e, Node<Statement> to) {
                    e = strip_paren(a, e);
                    if (auto m = e.as_any<MemberAccess>(); m && strip_paren(a, m.ref(a)->base).as_any<Self>()) {
                        return target_of(m.ref(a)->member) == to;  // fn の中の field は `self.items`
                    }
                    auto ref = e.as_any<Reference>();
                    return ref && target_of(ref.ref(a)->name) == to;
                };
                return at && ident_text(a, at.ref(a)->member) == "length" && refers(ix.ref(a)->base, out.field) && refers(at.ref(a)->base, out.field) &&
                       refers(as.ref(a)->value, out.element);
            };
            bool added = false, stops = false;
            for (std::size_t i = 1; i < inner.size(); i++) {
                if (!added && appends(inner[i])) {
                    added = true;
                    continue;
                }
                if (auto def = inner[i].as_any<VariableDefinition>()) {
                    bool reads_input = false;
                    visit_all(a, def.ref(a)->value, [&](NodeAny n) {
                        reads_input = reads_input || n.as_any<SpecialLiteral>();
                        return !reads_input;
                    });
                    if (reads_input || is_reassigned(def)) {
                        return std::nullopt;
                    }
                    out.steps.push_back(def);
                    continue;
                }
                auto stop = inner[i].as_any<If>();
                if (!stop || stop.ref(a)->blocks.size() != 1) {
                    return std::nullopt;
                }
                auto& then = stop.ref(a)->blocks[0].ref(a)->body.ref(a)->statements;
                const std::size_t adds = added ? 0 : 1;
                if (then.size() != adds + 1 || (adds && !appends(then[0])) || !then.back().as_any<Break>()) {
                    return std::nullopt;
                }
                out.steps.push_back(stop);
                stops = true;
            }
            return added && stops ? std::optional(out) : std::nullopt;
        }

        expected<void> repeat_until(const ReadUntil& loop) {
            auto f = loop.field;
            auto elem = bare(f.ref(a)->type).as_any<ArrayType>().ref(a)->element_type;
            auto* fi = field_infos.at(f.id());
            MAYBE(at, add(f, fi->id));
            const auto slot = type->seq.size() - 1;
            MAYBE_VOID(set, element(at, f, elem, f));
            MAYBE(one, read_kind(elem, "_", f));
            replaced[loop.element.id()] = one;
            std::vector<Val> checks;
            collected = &checks;
            hidden = f;
            auto until = truth("false", prec_atom);
            std::vector<std::string> each;
            auto r = [&]() -> expected<void> {
                for (auto& step : loop.steps) {
                    checks.clear();
                    auto cond = truth("false", prec_atom);
                    if (auto def = step.as_any<VariableDefinition>()) {
                        MAYBE_VOID(ok, reads().check_reads(def.ref(a)->value));  // 値は使う所にそのまま書く
                    }
                    else {
                        auto stop = step.as_any<ConditionalExpr>();
                        MAYBE_VOID(ok, reads().check_conditions(stop));
                        MAYBE(v, condition(stop.ref(a)->blocks[0].as_any<ConditionalStatement>().ref(a)->condition));
                        cond = v;
                    }
                    for (auto& c : checks) {
                        // 前の条件で止まった要素では、この条件は見ない
                        each.push_back(either(until, c).text);
                    }
                    until = either(until, cond);
                }
                return {};
            }();
            collected = nullptr;
            hidden = nullref;
            MAYBE_VOID(ok, std::move(r));
            if (std::exchange(reads_position, false)) {
                return unexpect_loc_error(f, "input.offset in a condition that ends an array");
            }
            MAYBE_VOID(checked, repeat_until_valid(f, slot, until, each));
            return states_after(f, *fi);
        }

        // 整数を 7 bit ずつ読む fn decode。続く byte は 0x80 の bit が立ち、回数に上限がある物だけ。
        //   fn decode():
        //       value = 0
        //       shift := 0
        //       for:
        //           b := input.get()
        //           shift < 28 || b <= 0x0f
        //           value = value | u32(b & 0x7f) << shift     # または value = (value << 7) | u32(b & 0x7f)
        //           if b < 0x80:
        //               break
        //           shift = shift + 7
        //
        // 文の形は下の物だけを受ける。回数、止まる条件、読んでよい byte は、形から推測せず、byte の 256 個の値で
        // 1 回ずつ実行して決める。
        struct Septets {
            std::string bytes;       // byte の列の名前
            Node<Statement> sum;     // 値をためる変数か field
            Val value;
            std::string value_id;    // sum が変数の時の名前
            std::size_t count = 0;   // 最大の回数
            int last = 0;            // 最後の byte の最大
            std::vector<std::pair<Node<Field>, Val>> fields;  // 値を計算する他の field
        };

        struct Carried {
            Node<Type> type;
            Val now;
            std::vector<Wide> at_stop;  // 回ごとの、止まった時の値
        };

        // 代入先。field か変数だけ。
        Node<Statement> assigned_to(Node<Assign> as) {
            auto to = as ? strip_paren(a, as.ref(a)->assignee) : Node<Expr>{};
            if (auto r = to.as_any<Reference>()) {
                return target_of(r.ref(a)->name);
            }
            if (auto m = to.as_any<MemberAccess>(); m && strip_paren(a, m.ref(a)->base).as_any<Self>()) {
                return target_of(m.ref(a)->member);
            }
            return nullref;
        }

        bool mentions(NodeAny n, Node<Statement> what) {
            bool found = false;
            visit_all(a, n, [&](NodeAny x) {
                auto name = x.as_any<Ident>();
                found = found || (name && target_of(name) == what);
                return !found;
            });
            return found;
        }

        // 合わない時は理由を言わずに空。自前の decode として断る。
        std::optional<Septets> septets(Node<Format> f, Node<Function> decode) {
            auto saved = replaced;
            folding = true;
            auto out = septets_of(f, decode);
            folding = false;
            replaced = std::move(saved);
            reads_position = false;
            return out;
        }

        std::optional<Septets> septets_of(Node<Format> f, Node<Function> decode) {
            constexpr std::size_t most = 10;  // 64 bit
            std::map<std::uint32_t, Carried> carried;
            std::vector<Node<Field>> own;
            for (auto& s : f.ref(a)->body.ref(a)->statements) {
                if (auto field = s.as_any<Field>()) {
                    auto args = field_args(a, field);
                    auto t = bare(field.ref(a)->type).as_any<IntType>();
                    if (!t || t.ref(a)->bit_size < 8 || t.ref(a)->bit_size > 64 || args.named || args.positional || args.expected || name_of(a, field).empty()) {
                        return std::nullopt;
                    }
                    own.push_back(field);
                    carried[field.id()] = {.type = t, .now = number(0)};  // 読む前の field は 0
                }
                else if (!s.as_any<Function>() && !s.as_any<Metadata>()) {
                    return std::nullopt;
                }
            }
            if (own.empty() || lowering::word_format(lc, f)) {
                return std::nullopt;
            }
            auto fits = [&](const Val& v, Node<Type> t) {
                auto [bits, is_signed] = int_width(t);
                bits = bits ? bits : 64;
                return v.k == Val::K::int_ && v.lo >= (is_signed ? -power(bits - 1) : 0) && v.hi < power(is_signed ? bits - 1 : bits);
            };
            // 数になる代入だけを進める
            auto step = [&](Node<Assign> as) {
                auto it = carried.find(assigned_to(as).id());
                if (it == carried.end()) {
                    return false;
                }
                auto v = expr(as.ref(a)->value);
                if (v && as.ref(a)->op != BinaryOp::assign) {
                    auto op = compound_op(as.ref(a)->op);
                    v = op ? arithmetic(*op, it->second.now, *v, as) : expected<Val>(Val{.k = Val::K::none});
                }
                if (!v || v->lo != v->hi || !fits(*v, it->second.type)) {
                    return false;
                }
                it->second.now = number(v->lo);
                replaced[it->first] = it->second.now;
                return true;
            };
            for (auto& [id, c] : carried) {
                replaced[id] = c.now;
            }

            auto& list = decode.ref(a)->body.ref(a)->statements;
            std::size_t at = 0;
            for (; at < list.size() && !list[at].as_any<Loop>(); at++) {
                if (auto def = list[at].as_any<VariableDefinition>()) {
                    auto v = expr(def.ref(a)->value);
                    if (!v || v->k != Val::K::int_ || v->lo != v->hi) {
                        return std::nullopt;
                    }
                    carried[def.id()] = {.type = def.ref(a)->value.ref(a)->type, .now = number(v->lo)};
                    replaced[def.id()] = number(v->lo);
                }
                else if (auto as = list[at].as_any<Assign>(); !as || !step(as)) {
                    return std::nullopt;
                }
            }
            auto loop = at < list.size() ? list[at].as_any<Loop>() : Node<Loop>{};
            if (!loop || loop.ref(a)->init || loop.ref(a)->condition || loop.ref(a)->step || !loop.ref(a)->body) {
                return std::nullopt;
            }
            const std::vector<Node<Statement>> after(list.begin() + std::ptrdiff_t(at) + 1, list.end());

            // loop の文の形
            Node<VariableDefinition> byte;
            Node<Call> get;
            Node<Assign> adds;
            Node<Expr> part;  // 1 回に足す物
            bool high_first = false;
            Node<Statement> stop;
            std::vector<Node<Statement>> steps = loop.ref(a)->body.ref(a)->statements;
            for (auto& s : steps) {
                if (auto def = s.as_any<VariableDefinition>()) {
                    visit_all(a, def.ref(a)->value, [&](NodeAny n) {
                        if (auto call = n.as_any<Call>(); call && is_stream_call(a, call, SpecialLiteralKind::input_, "get")) {
                            get = call;
                        }
                        return true;
                    });
                    auto args = get ? get.ref(a)->arguments : Node<Arguments>{};
                    if (byte || stop || !get || is_reassigned(def) || !is_byte(get.ref(a)->type) || (args && args.ref(a)->arguments.size() > 1)) {
                        return std::nullopt;
                    }
                    byte = def;
                }
                else if (auto as = s.as_any<Assign>()) {
                    auto to = assigned_to(as);
                    if (!to || !carried.contains(to.id())) {
                        return std::nullopt;
                    }
                    auto sum = as.ref(a)->op == BinaryOp::assign ? strip_paren(a, as.ref(a)->value).as_any<Binary>() : Node<Binary>{};
                    Node<Expr> more;
                    bool high = false;
                    if (as.ref(a)->op == BinaryOp::bit_or_assign) {
                        more = as.ref(a)->value;
                    }
                    else if (sum && sum.ref(a)->op == BinaryOp::bit_or) {
                        auto left = strip_paren(a, sum.ref(a)->left);
                        if (auto shifted = left.as_any<Binary>(); shifted && shifted.ref(a)->op == BinaryOp::left_logical_shift) {
                            auto n = const_int(a, tables, shifted.ref(a)->right);
                            high = n && !n->negative && n->magnitude == 7;
                            left = high ? strip_paren(a, shifted.ref(a)->left) : Node<Expr>{};
                        }
                        auto ref = left.as_any<Reference>();
                        auto m = left.as_any<MemberAccess>();
                        if ((ref && target_of(ref.ref(a)->name) == to) || (m && strip_paren(a, m.ref(a)->base).as_any<Self>() && target_of(m.ref(a)->member) == to)) {
                            more = sum.ref(a)->right;
                        }
                    }
                    if (more) {
                        if (adds || !byte || stop || mentions(more, to)) {
                            return std::nullopt;
                        }
                        adds = as;
                        part = more;
                        high_first = high;
                    }
                }
                else if (auto c = s.as_any<If>()) {
                    if (c.ref(a)->blocks.size() != 1) {
                        return std::nullopt;
                    }
                    auto& then = c.ref(a)->blocks[0].ref(a)->body.ref(a)->statements;
                    auto ret = then.size() == 1 ? then[0].as_any<Return>() : Node<Return>{};
                    if (then.size() == 1 && (then[0].as_any<Break>() || ret)) {
                        if (stop || !byte || !adds || (ret && (ret.ref(a)->expr || !after.empty()))) {
                            return std::nullopt;
                        }
                        stop = s;
                    }
                    else if (!std::ranges::all_of(then, [](auto& x) { return bool(x.template as_any<Assert>()); })) {
                        return std::nullopt;
                    }
                }
                else if (!s.as_any<Assert>()) {
                    return std::nullopt;
                }
            }
            if (!byte || !adds || !stop) {
                return std::nullopt;
            }
            const auto sum = assigned_to(adds);
            const auto total = carried[sum.id()];
            if (total.now.lo != 0) {
                return std::nullopt;
            }
            Septets out;
            out.sum = sum;
            const auto base = value_id(sum.as_any<Field>() ? name_of(a, sum.as_any<Field>()) : name_of(a, sum.as_any<VariableDefinition>()));
            auto bytes = helper_id(f, base + "_bytes");
            if (!bytes) {
                return std::nullopt;
            }
            out.bytes = *bytes;

            // 1 回分を、1 つの byte で実行する
            enum class End {
                refused,
                stopped,
                goes_on,
                unknown,
            };
            auto holds = [&](Node<Expr> e) -> std::optional<bool> {
                auto v = condition(e);
                return v && (v->text == "true" || v->text == "false") ? std::optional(v->text == "true") : std::nullopt;
            };
            auto run = [&](const Val& read, std::optional<Val>* term) {
                replaced.erase(byte.id());
                replaced.erase(get.id());
                for (auto& s : steps) {
                    if (s == Node<Statement>(byte)) {
                        replaced[get.id()] = read;
                        auto v = expr(byte.ref(a)->value);
                        if (!v) {
                            return End::unknown;
                        }
                        replaced[byte.id()] = *v;
                    }
                    else if (auto as = s.as_any<Assign>()) {
                        if (as == adds) {
                            auto v = term ? expr(part) : expected<Val>(read);
                            if (!v) {
                                return End::unknown;
                            }
                            if (term) {
                                *term = as_int(*v);
                            }
                        }
                        else if (!step(as)) {
                            return End::unknown;
                        }
                    }
                    else if (term) {
                        // 条件は 256 個の値で調べてある。止まるかは、読む側が見る
                    }
                    else if (auto c = s.as_any<Assert>()) {
                        auto ok = holds(c.ref(a)->expr);
                        if (!ok || !*ok) {
                            return ok ? End::refused : End::unknown;
                        }
                    }
                    else {
                        auto blk = s.as_any<If>().ref(a)->blocks[0].as_any<ConditionalStatement>();
                        auto yes = holds(blk.ref(a)->condition);
                        if (!yes) {
                            return End::unknown;
                        }
                        if (*yes && s == stop) {
                            return End::stopped;
                        }
                        if (*yes) {
                            for (auto& x : blk.ref(a)->body.ref(a)->statements) {
                                auto ok = holds(x.as_any<Assert>().ref(a)->expr);
                                if (!ok || !*ok) {
                                    return ok ? End::refused : End::unknown;
                                }
                            }
                        }
                    }
                }
                return End::goes_on;
            };
            auto state = [&] {
                std::vector<Wide> v;
                for (auto& [id, c] : carried) {
                    if (id != sum.id()) {
                        v.push_back(c.now.lo);
                    }
                }
                return v;
            };
            auto restore = [&](const std::map<std::uint32_t, Carried>& to) {
                for (auto& [id, c] : to) {
                    carried[id].now = c.now;
                    replaced[id] = c.now;
                }
                replaced[sum.id()] = int_range(Val{"?"}, 64, false);  // 途中の値は、数としては使えない
            };
            std::vector<Val> terms;
            bool ends = false;
            for (std::size_t i = 0; !ends; i++) {
                const auto before = carried;
                std::optional<std::vector<Wide>> stop_state, next_state;
                std::map<std::uint32_t, Carried> next;
                std::set<int> stops;
                std::size_t refused = 0;
                for (int k = 0; k < 256; k++) {
                    restore(before);
                    auto end = run(number(k), nullptr);
                    if (end == End::unknown || (end == End::stopped && k >= 0x80) || (end == End::goes_on && k < 0x80)) {
                        return std::nullopt;
                    }
                    if (end == End::refused) {
                        refused++;
                        continue;
                    }
                    auto& want = end == End::stopped ? stop_state : next_state;
                    if (want && *want != state()) {
                        return std::nullopt;  // byte の値で変わる
                    }
                    want = state();
                    if (end == End::stopped) {
                        stops.insert(k);
                        for (auto& [id, c] : carried) {
                            c.at_stop.resize(i + 1);
                            c.at_stop[i] = c.now.lo;
                        }
                    }
                    else {
                        next = carried;
                    }
                }
                if (refused == 256) {
                    if (i == 0) {
                        return std::nullopt;
                    }
                    break;  // 前の byte が続くと言えば、ここで必ず失敗する
                }
                if (i == most || stops.empty() || int(stops.size()) != *stops.rbegin() + 1 || (next_state && refused)) {
                    return std::nullopt;  // 上限が無いか、途中の byte に別の条件がある
                }
                out.count = i + 1;
                out.last = *stops.rbegin();
                restore(before);
                std::optional<Val> term;
                if (run(int_range(Val{std::format("{}[{}].b", out.bytes, i)}, 8, false), &term) == End::unknown || !term || term->k != Val::K::int_ || term->lo != 0 || !fits(*term, total.type)) {
                    return std::nullopt;
                }
                terms.push_back(*term);
                ends = !next_state;
                if (!ends) {
                    for (auto& [id, c] : next) {
                        c.at_stop = carried[id].at_stop;
                    }
                    carried = next;
                }
            }
            if (out.count < 2) {
                return std::nullopt;
            }

            const auto size = int_range(Val{out.bytes + ".size"}, 31, false);
            Wide hi = 0;
            for (std::size_t i = 0; i < terms.size(); i++) {
                auto& t = terms[i];
                if (high_first) {
                    // 後から来る byte の数だけ上にある
                    if (t.hi > 0x7f || !fits(number(power(7 * out.count) - 1), total.type)) {
                        return std::nullopt;
                    }
                    const auto top = out.count - 1 - i;
                    auto shift = arithmetic(BinaryOp::mul, ranged(std::format("{} - {}", size.text, i + 1), 0, Wide(top), false), number(7), f);
                    auto moved = shift ? arithmetic(BinaryOp::left_logical_shift, t, *shift, f) : shift;
                    if (!moved) {
                        return std::nullopt;
                    }
                    t = *moved;
                }
                hi = std::max(hi, t.hi);
            }
            Wide full = 1;
            while (full <= hi) {
                full <<= 1;
            }
            const auto w = width_of(0, full - 1);
            for (std::size_t i = 0; i < terms.size(); i++) {
                auto one = operand(terms[i], w);
                if (i > 0) {
                    auto there = choose(truth(std::format("{} > {}", size.text, i), prec_compare), one, number(0), f);
                    if (!there) {
                        return std::nullopt;
                    }
                    one = *there;
                }
                out.value.text += (i ? " | " : "") + place(one, prec_atom);
            }
            out.value.prec = prec_arith;
            out.value.hi = full - 1;
            out.value.width = w;
            out.value.computed = true;
            out.value.boxed = false;

            // 止まった後の値
            for (auto& [id, c] : carried) {
                if (id == sum.id()) {
                    continue;
                }
                const auto first = c.at_stop[0], by = c.at_stop[1] - c.at_stop[0];
                for (std::size_t i = 0; i < out.count; i++) {
                    if (c.at_stop[i] != first + by * Wide(i)) {
                        return std::nullopt;
                    }
                }
                auto n = size;
                n.lo = 1;
                n.hi = Wide(out.count);
                auto times = by == 1 ? expected<Val>(n) : arithmetic(BinaryOp::mul, n, number(by), f);
                auto v = times && first != by ? arithmetic(first > by ? BinaryOp::add : BinaryOp::sub, *times, number(first > by ? first - by : by - first), f) : times;
                if (!v) {
                    return std::nullopt;
                }
                c.now = by == 0 ? number(first) : *v;
                replaced[id] = c.now;
            }
            auto sum_field = sum.as_any<Field>();
            if (!sum_field) {
                auto id = helper_id(f, base);
                if (!id) {
                    return std::nullopt;
                }
                out.value_id = *id;
            }
            replaced[sum.id()] = Val{.text = sum_field ? field_infos.at(sum_field.id())->id : out.value_id, .lo = 0, .hi = full - 1};
            std::set<std::uint32_t> done;
            for (auto& s : after) {
                auto as = s.as_any<Assign>();
                auto to = assigned_to(as).as_any<Field>();
                if (!as || as.ref(a)->op != BinaryOp::assign || !to || to == sum_field || !done.insert(to.id()).second) {
                    return std::nullopt;
                }
                auto v = expr(as.ref(a)->value);
                auto kept = v ? assigned(to.ref(a)->type, name_of(a, to), *v, as) : v;
                if (!kept) {
                    return std::nullopt;
                }
                out.fields.emplace_back(to, *kept);
                replaced[to.id()] = int_range(Val{field_infos.at(to.id())->id}, bare(to.ref(a)->type).as_any<IntType>().ref(a)->bit_size, bare(to.ref(a)->type).as_any<IntType>().ref(a)->is_signed);
            }
            for (auto& field : own) {
                if (field == sum_field || done.contains(field.id())) {
                    continue;
                }
                const bool written = std::ranges::any_of(steps, [&](auto& s) { return assigned_to(s.template as_any<Assign>()) == Node<Statement>(field); });
                if (!written) {
                    return std::nullopt;  // 読む前の値のまま
                }
                out.fields.emplace_back(field, carried[field.id()].now);
            }
            return out;
        }

        expected<void> septets(Node<Format> f, const Septets& s) {
            const auto id = type->id + (type->id.ends_with('_') ? "octet" : "_octet");
            if (names.contains(id)) {
                return unexpect_loc_error(f, "the .ksy needs a type named {} for itself", id);
            }
            names.emplace(id, f);
            helpers.push_back(std::make_unique<TypeDef>(TypeDef{.id = id}));
            auto* octet = helpers.back().get();
            type_order.push_back(octet);
            Attr index;
            index.id = "index";
            index.set("type", "s4");
            octet->params.push_back(std::move(index));
            Attr b;
            b.id = "b";
            b.set("type", "u1");
            b.valid.push_back(std::format("index < {} or b <= {}", s.count - 1, s.last));
            octet->seq.push_back(std::move(b));
            Attr bytes;
            bytes.id = s.bytes;
            bytes.set("type", id + "(_index)").set("repeat", "until").set("repeat-until", "_.b < 0x80");
            type->seq.push_back(std::move(bytes));
            if (auto field = s.sum.as_any<Field>()) {
                MAYBE_VOID(made, add_instance(f, field_infos.at(field.id())->id, original_name(field), stored(s.value).text));
            }
            else {
                MAYBE_VOID(made, add_instance(f, s.value_id, "", stored(s.value).text));
            }
            for (auto& [field, v] : s.fields) {
                MAYBE_VOID(made, add_instance(field, field_infos.at(field.id())->id, original_name(field), stored(v).text));
            }
            return {};
        }

        expected<void> all(Node<Format> root) {
            MAYBE(root_id, type_id(root));
            for (std::size_t i = 0; i < queue.size(); i++) {
                auto f = queue[i];
                if (i > 0) {
                    type_order.push_back(types.at(f.id()).get());
                }
                MAYBE_VOID(ok, emit(f));
            }
            return {};
        }

        expected<void> emit(Node<Format> f) {
            format = f;
            type = types.at(f.id()).get();
            bit_at = {0};
            bit_run.clear();
            cuts.clear();
            arms.clear();
            waiting.clear();
            receivers = {""};
            replaced.clear();
            states.clear();
            states_at.clear();
            state_names.clear();
            auto& in = info(f);
            if (in.bad) {
                return unexpect(LocError(*in.bad));
            }
            if (auto* st = tables.table<FormatState>().get(f); st && st->decode_custom && !straight.formats.contains(f.id())) {
                if (auto loop = read_until(f, st->decode_custom)) {
                    MAYBE_VOID(ok, repeat_until(*loop));
                    return end_of_format(f);
                }
                if (auto number = septets(f, st->decode_custom)) {
                    MAYBE_VOID(ok, septets(f, *number));
                    return end_of_format(f);
                }
                return unexpect_loc_error(st->decode_custom, "format {} has its own fn decode, and a .ksy cannot run statements", name_of(a, f));
            }
            MAYBE(as_word, word(f));
            if (as_word) {
                for (auto s : std::vector(f.ref(a)->body.ref(a)->statements)) {
                    if (!s.as_any<Field>()) {
                        MAYBE_VOID(ok, statement(s, f.ref(a)->body, 0));
                    }
                }
                return {};
            }
            MAYBE_VOID(ok, body(f.ref(a)->body));
            if (!aligned()) {
                return unexpect_loc_error(f, "format {} can end in the middle of a byte: whether the next value starts there depends on the target language of Kaitai", name_of(a, f));
            }
            MAYBE_VOID(ok2, merge(in));
            return end_of_format(f);
        }

        expected<void> end_of_format(Node<Format> f) {
            auto& after = uses.of[f.id()].after;
            if (after != states) {
                after = states;
                uses.changed = true;
            }
            return {};
        }
    };

    // format の中の `return` は、後ろの全部を読まない事なので、後ろを return しない側の腕に移す。
    //   if c:                if c:
    //       x                    x
    //       return     →     else:
    //   y                        y
    // return しない腕が 2 つ以上あると、後ろを 2 度書く事になるので移さない (statement が断る)。
    void move_after_return(Arena& a, Node<Body> b) {
        if (!b) {
            return;
        }
        for (std::size_t i = 0; i < b.ref(a)->statements.size(); i++) {
            auto is_return = [&](Node<Statement> s) {
                auto ret = s.as_any<Return>();
                return ret && !ret.ref(a)->expr;
            };
            auto s = b.ref(a)->statements[i];
            if (is_return(s)) {
                b.ref(a)->statements.resize(i);
                return;
            }
            auto c = s.as_any<ConditionalExpr>();
            if (!c || lowering::is_trial_match(a, c)) {
                continue;
            }
            bool has_default = false, returns = false;
            std::vector<Node<Body>> open;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                auto& inner = blk.ref(a)->body.ref(a)->statements;
                if (!inner.empty() && is_return(inner.back())) {
                    returns = true;
                }
                else {
                    open.push_back(blk.ref(a)->body);
                }
            }
            if (!returns || open.size() + !has_default > 1 || (!has_default && !c.as_any<If>())) {
                continue;
            }
            auto& all = b.ref(a)->statements;
            std::vector<Node<Statement>> rest(all.begin() + std::ptrdiff_t(i) + 1, all.end());
            all.resize(i + 1);
            if (!has_default) {
                auto arm = a.make<BodyStatement>(c.ref(a).loc());
                arm->belong = c;
                arm->body = a.make<Body>(c.ref(a).loc());
                c.ref(a)->blocks.push_back(arm);
                open.push_back(arm->body);
            }
            if (!open.empty()) {
                auto& to = open[0].ref(a)->statements;
                to.insert(to.end(), rest.begin(), rest.end());
            }
            break;
        }
        // 腕の中の return も、腕の後ろに何も残っていない時だけ動かせる
        auto last = b.ref(a)->statements.empty() ? Node<ConditionalExpr>{} : b.ref(a)->statements.back().as_any<ConditionalExpr>();
        if (last) {
            for (auto& blk : std::vector(last.ref(a)->blocks)) {
                move_after_return(a, blk.ref(a)->body);
            }
        }
    }

    // 入口にする format。
    struct Root {
        Node<Format> format;
        std::string how;
    };

    expected<Root> choose_root(Arena& a, SideTables& tables, Node<Module> module, std::string_view flag) {
        std::vector<Node<Format>> all;
        std::string wanted(flag);
        std::string how = "--root";
        for (auto& s : module.ref(a)->statements) {
            if (auto f = s.as_any<Format>()) {
                all.push_back(f);
            }
            if (auto m = s.as_any<Metadata>(); m && m.ref(a)->name == "config.kaitai.root" && flag.empty()) {
                auto args = m.ref(a)->arguments;
                auto lit = args && args.ref(a)->arguments.size() == 1 ? strip_paren(a, args.ref(a)->arguments[0].ref(a)->value).as_any<StrLiteral>() : Node<StrLiteral>{};
                if (!lit || !futils::base64::decode(lit.ref(a)->binary_value, wanted)) {
                    return unexpect_loc_error(m, "config.kaitai.root takes the name of a format as a string");
                }
                how = "config.kaitai.root";
            }
        }
        if (all.empty()) {
            return unexpect_loc_error(module, "no format to read: a .ksy needs one");
        }
        if (!wanted.empty()) {
            Node<Format> found;
            each_node<Format>(a, [&](Node<Format> f) {
                if (name_of(a, f) == wanted && (!found || std::ranges::find(all, f) != all.end())) {
                    found = f;
                }
            });
            if (!found) {
                // the Web Playground keeps the option root when the source changes
                return unexpect_loc_error(module, "{}: there is no format {}{}", how, wanted, how == "--root" ? " (leave root empty to read the default format)" : "");
            }
            return Root{found, std::format("chosen by {}", how)};
        }
        auto last = all.back();
        for (auto f : all) {
            if (f == last) {
                continue;
            }
            lowering::Context lc{a, tables};
            if (lowering::decode_reaches(lc, f, last)) {
                return unexpect_loc_error(last, "{}, the last format of the file, is a part of {}; choose the format to read with --root or config.kaitai.root", name_of(a, last), name_of(a, f));
            }
        }
        return Root{last, "the last format of the file"};
    }
}  // namespace

NAST_BACKEND_ENTRY(KaitaiConfig) {
    knobs.bind_Module(ctx, [&flags](LangContext& c, Node<Module> n) -> expected<CodeWriter> {
        auto& a = c.arena();
        auto& tables = c.tables();
        std::vector<Node<Module>> modules{n};
        each_node<Import>(a, [&](Node<Import> imp) {
            if (auto* res = tables.table<ImportResolution>().get(imp); res && res->module && std::ranges::find(modules, res->module) == modules.end()) {
                modules.push_back(res->module);
            }
        });
        for (auto m : modules) {
            lowering::Context lc{a, tables};
            lowering::pick_implicit_ints(lc, m);
            auto top = a.make<Body>(m.ref(a).loc());
            top->statements = m.ref(a)->statements;
            name_inline_formats(a, top, "");
        }
        std::vector<Node<Format>> formats;
        each_node<Format>(a, [&](Node<Format> f) { formats.push_back(f); });
        for (auto f : formats) {
            move_after_return(a, f.ref(a)->body);
        }
        MAYBE(root, choose_root(a, tables, n, c.lang_config().root));
        kaitai::StraightDecodes straight;
        for (auto f : formats) {
            if (auto* st = tables.table<FormatState>().get(f); st && st->decode_custom) {
                move_after_return(a, st->decode_custom.ref(a)->body);
                kaitai::StraightDecode{a, tables, straight}.rewrite(f, st->decode_custom);
            }
        }
        StateUses uses;
        std::optional<Emitter> made;
        do {
            uses.changed = false;
            made.emplace(a, tables, flags.input, uses, straight);
            MAYBE_VOID(ok, made->all(root.format));
        } while (uses.changed);
        auto& e = *made;
        std::string left;
        for (auto& s : n.ref(a)->statements) {
            if (auto f = s.as_any<Format>(); f && !e.types.contains(f.id())) {
                left += (left.empty() ? "" : ", ") + std::string(name_of(a, f));
            }
        }
        kaitai::Schema schema;
        std::string_view file = flags.input.empty() && !flags.args.empty() ? flags.args[0] : flags.input;
        file = file.substr(file.find_last_of("/\\") + 1);
        schema.doc = std::format("Generated from {} by nast2kaitai.\nIt reads format {} ({}).", file, name_of(a, root.format), root.how);
        if (!left.empty()) {
            schema.doc += "\nFormats that it does not use, and that are not here: " + left;
        }
        if (auto& params = e.types.at(root.format.id())->params; !params.empty()) {
            std::string names;
            for (auto& key : uses.of[root.format.id()].params) {
                names += (names.empty() ? "" : ", ") + e.state_name(key);
            }
            schema.doc += "\nParameters, the state that it reads before it sets it: " + names;
        }
        schema.root = e.types.at(root.format.id()).get();
        schema.types = e.type_order;
        schema.enums = e.enum_order;
        CodeWriter w;
        auto text = kaitai::Writer{}.write(schema);
        for (std::string_view rest = text; !rest.empty();) {
            auto at = rest.find('\n');
            w.writeln(rest.substr(0, at));
            rest = at == rest.npos ? "" : rest.substr(at + 1);
        }
        return w;
    });
    return {};
}
