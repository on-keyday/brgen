/*license*/
// wirespec の .wspec のバックエンド (rebrgen の ADR 0080)。
//
//   ./nast2wirespec -i input.bgn -o out.wspec
//   ./nast2wirespec -i input.bgn --root Header --max-len 1024
//
// .wspec は宣言なので、nast の木を文に下ろさずに見る。.bgn と同じ意味にできない形は、場所つきの
// error で断る。wirespec 0.4.2 が黙って違う読み方をする形 (backends/wirespec/probe) は書かない:
//   field の match            腕ごとの `if`
//   24 / 40 / 48 / 56 bit の組  整数で読み、`let` で取り出す
//   隣り合う 2 つの組            間に 0 byte の field を置く (wirespec は 1 つの組にする)
//   配列の要素の little endian   整数 1 つの packet を要素にする
//   `h.x` (中の packet の field)  その packet を開いて、外の packet の field にする
//   `if` の中の長さのある物       長さに条件を掛ける (`bytes[length: (c == 1) * n]`)
#include "../../backend/entry.hpp"
#include "../../lowering/available.hpp"
#include "../../lowering/bit_group.hpp"
#include "../../lowering/enum_defined.hpp"
#include "../../lowering/field_io.hpp"
#include "value.hpp"

#include <memory>

using namespace brgen::nast;
using namespace brgen::nast::backend;

struct WirespecConfig {
    static constexpr auto lang_name = "wirespec";
    static constexpr auto lsp_name = "plaintext";
    static constexpr auto file_extension = ".wspec";
    std::string_view root;
    std::uint64_t max_len = 256;

    void bind(futils::cmdline::option::Context& ctx) {
        ctx.VarString<true>(&root, "root", "format that the .wspec reads (default: config.wirespec.root, or the last format of the file)", "FORMAT");
        ctx.VarInt(&max_len, "max-len", "most elements that an array without a fixed length can have (the C struct holds all of them)", "N");
    }
};

namespace {
    using namespace wirespec;

    // C の予約語と、wirespec の語。
    const std::set<std::string_view> reserved{
        "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else", "enum", "extern", "float", "for", "goto",
        "if", "inline", "int", "long", "register", "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch",
        "typedef", "union", "unsigned", "void", "volatile", "while", "asm", "typeof", "bool", "true", "false", "nullptr", "constexpr",
        "alignas", "alignof", "static_assert", "thread_local", "errno", "stdin", "stdout", "stderr", "unix", "linux", "NULL", "EOF",
        "class", "namespace", "template", "this", "new", "delete", "operator", "private", "public", "protected", "virtual", "friend", "try",
        "catch", "throw", "using", "typename", "explicit", "export", "mutable", "and", "or", "not", "xor", "bitand", "bitor", "compl",
        "module", "import", "flags", "type", "packet", "frame", "capsule", "state", "machine", "transition", "initial", "terminal", "on",
        "guard", "action", "delegate", "match", "let", "require", "within", "varint", "bytes", "bits", "bit", "fill", "remaining", "null",
        "in_state", "all", "verify", "src", "dst", "length", "length_or_remaining", "asn1", "_",
        "u8", "u16", "u24", "u32", "u64", "i8", "i16", "i32", "i64"};

    // comment の中の .bgn の名前。.wspec の名前と同じく ASCII だけ。
    std::string ascii_name(std::string_view name) {
        std::string out;
        for (std::size_t i = 0; i < name.size(); i++) {
            out += static_cast<unsigned char>(name[i]) >= 0x80 ? letter_code(name, i) : std::string(1, name[i]);
        }
        return out;
    }

    std::string spell(std::string_view name) {
        std::string out;
        for (unsigned char c : ascii_name(name)) {
            out += std::isalnum(c) || c == '_' ? char(c) : '_';
        }
        if (!out.empty() && std::isdigit(static_cast<unsigned char>(out[0]))) {
            out = "n" + out;
        }
        return reserved.contains(out) ? out + "_" : out;
    }

    // wirespec の C が型の名前に使う綴り (names.rs の to_snake_case)。
    std::string c_snake(std::string_view s) {
        std::string out;
        for (std::size_t i = 0; i < s.size(); i++) {
            const bool upper = std::isupper(static_cast<unsigned char>(s[i]));
            if (upper && i > 0 && (std::islower(static_cast<unsigned char>(s[i - 1])) || std::isdigit(static_cast<unsigned char>(s[i - 1])))) {
                out += '_';
            }
            out += char(std::tolower(static_cast<unsigned char>(s[i])));
        }
        return out;
    }

    // 書き直しながら決まる事。増えなくなるまで全体を書き直す。
    struct Decisions {
        std::set<std::string> open;     // 開く packet の field (packet の名前 / 道)
        std::set<std::string> words;    // `let` で取り出す bit の組
        std::set<std::string> tails;    // 整数で読んで、分岐の中でも続きから取り出す bit の組
        std::set<std::uint32_t> unaligned;  // byte の途中で終わる format
        std::set<std::string> indexed;  // 中身を見るので、要素の配列で持つ byte 列
        bool changed = false;
        bool little = false;            // module の endian (bit の組の向き)
        bool big = false;               // big の組が要る

        void add(std::set<std::string>& to, const std::string& key) {
            changed |= to.insert(key).second;
        }
    };

    struct Spelled {
        std::string name;
        Val value;
        Val guard = Val::truth("true", prec_atom);
        std::optional<Val> length;      // 配列と byte 列の長さ
        std::string why_hidden;         // 空でなければ、式に書けない理由
        std::string word_of;            // helper の packet に入った bit。見る所があるなら word にする
        Node<Type> element;
        bool seen = false;              // 式が見ている
    };

    struct Bits {
        std::string key;
        std::string name;
        std::size_t bits = 0;
        bool is_signed = false;
        std::string note;
        std::size_t shift = 0;  // words に渡す時だけ
    };

    struct Line {
        std::string text;
        std::string note;
        bool wire = true;
        bool last = false;   // 後ろに wire の field を置けない
        bool group = false;  // bits
        NodeAny at;
        std::string opens = {};  // 後ろに続きがあるなら、範囲を数えながら開く field
    };

    // 読んだ整数のうち、まだ取り出していない bit。
    struct Tail {
        bool on = false;
        bool little = false;
        Val word;  // left bit だけの値
        std::size_t left = 0;
    };

    // 長さの決まった範囲。中の field の長さを足していく。
    struct Region {
        Val length;
        std::vector<Val> used;  // 読んだ長さ。足すと全部になる
        NodeAny unknown;  // 長さの分からない物
    };

    struct Packet {
        std::string name;
        std::vector<Line> lines;
        std::vector<Line> held;  // bit の組を書いてから置く検査
        std::vector<Bits> pending;
        std::size_t pending_bits = 0;
        bool pending_little = false;
        std::vector<Val> pending_guard;
        NodeAny pending_at;
        std::vector<Val> guard;
        Tail tail;
        std::vector<Region> ranges;
        std::set<std::string> used;
        std::set<std::string> opened;  // この回で開いた packet の field
        std::map<std::string, Spelled> spelled;
        std::map<std::string, std::string> origin;   // 道 -> .bgn での道
        std::map<std::string, std::string> written;  // 付けた名前 -> .bgn での道 (違う時だけ)
        Wide size = 0;  // C の struct の大きさの見積もり
    };

    struct Emitter : FnInline<Emitter, Val> {
        Decisions& made;
        std::uint64_t max_len;
        Packet* cur = nullptr;
        std::map<std::uint32_t, Fields> infos;
        std::map<std::uint32_t, std::pair<std::string, Wide>> packets;  // format -> 名前と C の大きさ
        std::set<std::uint32_t> open_formats;
        std::map<std::string, NodeAny> types;  // C の名前
        std::map<std::pair<std::uint32_t, bool>, std::string> enums;
        std::map<std::string, std::string> helpers;  // 中身 -> 名前
        std::vector<std::string> out;
        std::set<std::uint32_t> hoisted;
        std::map<std::uint32_t, Val> variables;
        std::set<std::uint32_t> open_variables;

        Emitter(Arena& a, SideTables& t, Decisions& made, std::uint64_t max_len)
            : FnInline(a, t, ".wspec"), made(made), max_len(max_len) {}

        // ---- 名前 ----

        Fields& info(Node<Format> f) {
            auto [it, fresh] = infos.try_emplace(f.id());
            if (fresh) {
                name_fields(it->second, f, spell);
            }
            return it->second;
        }

        std::string type_name(std::string name) {
            name = spell(name);
            if (std::islower(static_cast<unsigned char>(name[0]))) {
                name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
            }
            auto id = name;
            for (int n = 2; !types.emplace(c_snake(id), nullref).second; n++) {
                id = std::format("{}{}", name, n);
            }
            return id;
        }

        // packet の中の名前。C の struct には has_x と x_count も出来る。
        std::string field_name(std::string path) {
            const auto in_bgn = cur->origin.find(path);
            std::ranges::replace(path, '.', '_');
            path = path.empty() ? "unnamed" : reserved.contains(path) ? path + "_" : path;
            auto id = path;
            for (int n = path == "unnamed" ? 1 : 2;; n++) {
                if (path == "unnamed") {
                    id = std::format("{}{}", path, n);
                }
                if (!cur->used.contains(id) && !cur->used.contains("has_" + id) && !cur->used.contains(id + "_count")) {
                    break;
                }
                id = std::format("{}{}", path, n);
            }
            cur->used.insert({id, "has_" + id, id + "_count"});
            if (in_bgn != cur->origin.end() && in_bgn->second != id) {
                cur->written[id] = in_bgn->second;
            }
            return id;
        }

        // 行の注釈。名前が .bgn と違えば、元の名前を書く。
        std::string comment(const std::string& id, const std::string& note) {
            auto it = cur->written.find(id);
            if (it == cur->written.end()) {
                return note.empty() ? "" : "  # " + note;
            }
            return std::format("  # {} in the .bgn{}{}", it->second, note.empty() ? "" : "; ", note);
        }

        static std::string name_in(std::string_view line) {
            for (std::string_view skip : {"@", "let "}) {
                if (line.starts_with(skip)) {
                    line.remove_prefix(line.find(' ') + 1);
                }
            }
            return std::string(line.substr(0, line.find(':')));
        }

        std::string key_of(const std::string& path) {
            return cur->name + "/" + path;
        }

        // ---- 式 ----

        Val as_int(Val v) {
            return wirespec::as_int(std::move(v));
        }

        expected<Val> or_refuse(std::optional<Val> v, const char* why, NodeAny at) {
            if (!v) {
                return unexpect_loc_error(at, "{} is not supported by nast2wirespec", why);
            }
            return std::move(*v);
        }

        expected<Val> math(BinaryOp op, const Val& l, const Val& r, NodeAny at) {
            const char* why = "";
            auto v = wirespec::arithmetic(op, l, r, why);
            return or_refuse(std::move(v), why, at);
        }

        expected<Val> choose(const Val& cond, const Val& x, const Val& y, NodeAny at) {
            const char* why = "";
            auto v = wirespec::choose(cond, x, y, why);
            return or_refuse(std::move(v), why, at);
        }

        expected<Val> constant(const ConstInt& n, NodeAny at, std::string_view spelled = {}) {
            return or_refuse(number(n.negative ? -Wide(n.magnitude) : Wide(n.magnitude), spelled), "a negative number of more than 32 bits", at);
        }

        static CType type_of(std::size_t bits, bool is_signed) {
            return is_signed ? (bits <= 32 ? CType::int_ : CType::i64) : bits <= 16 ? CType::int_ : bits <= 32 ? CType::u32 : CType::u64;
        }

        // 読んだ値 1 つ。
        expected<Val> read_kind(Node<Type> t, std::string text, NodeAny at) {
            Val v{std::move(text)};
            t = bare(t);
            if (auto [bits, is_signed] = int_width(t); bits && !t.as_any<UnionType>()) {
                if (bits > 64) {
                    return unexpect_loc_error(at, "an integer of more than 64 bits");
                }
                v.lo = is_signed ? -power(bits - 1) : 0;
                v.hi = (is_signed ? power(bits - 1) : power(bits)) - 1;
                v.type = type_of(bits, is_signed);
                return v;
            }
            if (t.as_any<BoolType>()) {
                return Val::truth(v.text, prec_atom);
            }
            if (t.as_any<StrLiteralType>()) {
                v.k = Val::K::bytes;
                return v;
            }
            if (auto arr = t.as_any<ArrayType>()) {
                v.k = is_byte(arr.ref(a)->element_type) ? Val::K::bytes : Val::K::array;
                return v;
            }
            if (t.as_any<StructType>()) {
                v.k = Val::K::struct_;
                return v;
            }
            return unexpect_loc_error(at, "a value of type {} in an expression", t ? kind_text(t.type()) : "unknown");
        }

        bool is_byte(Node<Type> t) {
            auto it = bare(t).as_any<IntType>();
            return it && it.ref(a)->bit_size == 8 && !it.ref(a)->is_signed;
        }

        expected<Val> expr(Node<Expr> e) {
            if (!e) {
                return unexpect_loc_error(e, "missing expression");
            }
            if (auto it = replaced.find(e.id()); it != replaced.end()) {
                return it->second;
            }
            if (auto* low = tables.table<LoweredImplicitInt>().get(e); low && low->expr && !implicit_open.contains(e.id())) {
                implicit_open.insert(e.id());
                auto r = expr(low->expr);
                implicit_open.erase(e.id());
                return r;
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
                auto& raw = lit.ref(a)->value;
                return constant(*n, e, raw.starts_with("0x") && !raw.contains('_') ? std::string_view(raw) : std::string_view());
            }
            if (auto ch = e.as_any<CharLiteral>()) {
                return constant({ch.ref(a)->code, false}, e);
            }
            if (auto lit = e.as_any<BoolLiteral>()) {
                return always(lit.ref(a)->value);
            }
            if (auto* v = decided_arm(tables, e); v && v->kind == EvalKind::boolean) {
                return always(v->boolean);
            }
            if (auto lit = e.as_any<StrLiteral>()) {
                std::string s;
                if (!futils::base64::decode(lit.ref(a)->binary_value, s)) {
                    return unexpect_loc_error(e, "string literal that cannot be decoded");
                }
                return Val{.k = Val::K::bytes, .data = s};
            }
            if (auto w = e.as_any<WithReceiver>()) {
                MAYBE(recv, expr(w.ref(a)->receiver));
                receivers.push_back(recv.text + ".");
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
                return unary(u);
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
                return constant({size->bits / 8, false}, e);
            }
            if (auto ix = e.as_any<Index>()) {
                return index(ix);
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
            if (auto c = e.as_any<Call>()) {
                auto ref = strip_paren(a, c.ref(a)->callee).as_any<Reference>();
                if (ref && target_of(ref.ref(a)->name).as_any<Enum>() && e.ref(a)->type) {
                    return cast(e, c.ref(a)->arguments, e.ref(a)->type);
                }
                return call(c);
            }
            return unexpect_loc_error(e, "{} cannot be written as an expression of a .wspec", kind_text(e.type()));
        }

        expected<Val> int_value(Node<Expr> e) {
            MAYBE(v, expr(e));
            v = as_int(v);
            if (v.k != Val::K::int_) {
                return unexpect_loc_error(e, "a value that is not an integer is used as one");
            }
            if (v.modular) {
                return unexpect_loc_error(e, "signed arithmetic whose value may not fit in its type is not supported by nast2wirespec");
            }
            return v;
        }

        expected<Val> condition(Node<Expr> e) {
            MAYBE(v, expr(e));
            if (v.k == Val::K::int_) {
                const char* why = "";
                return or_refuse(compare(BinaryOp::not_equal, v, *number(0), why), why, e);
            }
            if (v.k != Val::K::bool_) {
                return unexpect_loc_error(e, "a value that is not a bool is used as a condition");
            }
            return v;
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
                return unexpect_loc_error(e, "state variable {}: a .wspec has no state", ident_text(a, name));
            }
            return unexpect_loc_error(e, "name referring to {}", kind_text(target.type()));
        }

        expected<Val> variable(Node<VariableDefinition> def, NodeAny at) {
            if (auto it = variables.find(def.id()); it != variables.end()) {
                return it->second;
            }
            if (is_reassigned(def)) {
                return unexpect_loc_error(at, "variable {} is assigned to again, and a value of a .wspec cannot change", name_of(a, def));
            }
            if (!open_variables.insert(def.id()).second) {
                return unexpect_loc_error(at, "constant {} refers to itself", name_of(a, def));
            }
            auto n = const_int(a, tables, def.ref(a)->value);
            auto v = n ? constant(*n, at) : expr(def.ref(a)->value);
            open_variables.erase(def.id());
            return v;
        }

        // f が指す、実際に読む field の道。
        expected<std::vector<std::string>> paths_of(Node<Field> f, NodeAny at) {
            std::vector<std::string> out;
            std::vector<Node<Field>> stack{f};
            while (!stack.empty()) {
                auto one = stack.back();
                stack.pop_back();
                if (auto u = one.ref(a)->type.as_any<UnionType>()) {
                    for (auto& cand : u.ref(a)->candidates) {
                        if (auto cf = cand.ref(a)->field) {
                            stack.push_back(cf);
                        }
                    }
                    continue;
                }
                auto owner = owner_of(one);
                if (!owner) {
                    return unexpect_loc_error(at, "{} is not a field of a format", name_of(a, one));
                }
                for (auto& fi : info(owner).fields) {
                    if (fi.field == one && std::ranges::find(out, receivers.back() + fi.id) == out.end()) {
                        out.push_back(receivers.back() + fi.id);
                    }
                }
            }
            if (out.empty()) {
                return unexpect_loc_error(at, "{} is not read in any arm", name_of(a, f));
            }
            return out;
        }

        // 道が、まだ開いていない packet の中なら、開く事にする。
        bool open_parent(const std::string& path) {
            for (auto dot = path.find('.'); dot != path.npos; dot = path.find('.', dot + 1)) {
                auto parent = path.substr(0, dot);
                if (cur->spelled.contains(parent) && !cur->opened.contains(parent)) {
                    made.add(made.open, key_of(parent));
                    return true;
                }
            }
            return false;
        }

        expected<Val> value_at(const std::string& path, NodeAny at, std::string_view name) {
            if (path.contains('[')) {
                return unexpect_loc_error(at, "a field of an element of an array: the C of wirespec 0.4.2 loses the element");
            }
            auto it = cur->spelled.find(path);
            if (it == cur->spelled.end()) {
                if (open_parent(path)) {
                    return Val{"0", Val::K::int_};  // 次の回で本当の値になる
                }
                return unexpect_loc_error(at, "{} is used before it is read, or is not read by this format", name);
            }
            auto& s = it->second;
            s.seen = true;
            if (!s.word_of.empty()) {
                made.add(made.words, s.word_of);
                return s.value;
            }
            if (!s.why_hidden.empty()) {
                return unexpect_loc_error(at, "{}", s.why_hidden);
            }
            return s.value;
        }

        expected<Val> field_value(Node<Field> f, NodeAny at) {
            MAYBE(paths, paths_of(f, at));
            MAYBE(first, value_at(paths[0], at, name_of(a, f)));
            auto v = first;
            for (std::size_t i = 1; i < paths.size(); i++) {
                MAYBE(next, value_at(paths[i], at, name_of(a, f)));
                if (next.k != v.k || (v.k != Val::K::int_ && v.k != Val::K::bool_)) {
                    return unexpect_loc_error(at, "{} has different types in the arms, or is not a number, and an expression of a .wspec cannot choose between them", name_of(a, f));
                }
                auto it = cur->spelled.find(paths[i]);
                if (it != cur->spelled.end()) {
                    MAYBE(one, choose(it->second.guard, next, v, at));
                    v = one;
                }
            }
            return v;
        }

        expected<Val> member(Node<MemberAccess> m) {
            auto mr = m.ref(a);
            auto base = strip_paren(a, mr->base);
            auto name = ident_text(a, mr->member);
            auto target = target_of(mr->member);
            auto of_enum = [&](Node<Enum> en) -> expected<Val> {
                for (auto& x : en.ref(a)->members) {
                    if (name_of(a, x) == name) {
                        if (auto v = const_int(a, tables, x.ref(a)->value)) {
                            return constant(*v, m);
                        }
                    }
                }
                return unexpect_loc_error(m, "enum {} has no member {} with a constant value", name_of(a, en), name);
            };
            if (auto ref = base.as_any<Reference>()) {
                if (auto en = target_of(ref.ref(a)->name).as_any<Enum>()) {
                    return of_enum(en);
                }
            }
            if (base.as_any<SpecialLiteral>()) {
                return unexpect_loc_error(m, "{}: an expression of a .wspec cannot see the position", unparse_node(a, m));
            }
            if (auto constant_value = imported_constant(a, tables, m)) {
                return expr(constant_value);
            }
            if (auto lowered = lowering::lower_enum_is_defined(lc, m)) {
                return expr(lowered);
            }
            if (auto en = target.as_any<EnumMember>()) {
                return of_enum(en.ref(a)->belong);
            }
            if (base.as_any<Self>()) {
                if (auto f = target.as_any<Field>(); f && !replaced.contains(f.id())) {
                    return field_value(f, m);
                }
                return reference(m, mr->member);
            }
            if (auto ref = base.as_any<Reference>(); ref && target_of(ref.ref(a)->name).as_any<StateVariable>()) {
                return unexpect_loc_error(m, "state variable {}: a .wspec has no state", ident_text(a, ref.ref(a)->name));
            }
            MAYBE(b, expr(mr->base));
            if (name == "length" && (b.k == Val::K::bytes || b.k == Val::K::array)) {
                return length_of(b, m);
            }
            if (auto f = target.as_any<Field>()) {
                receivers.push_back(b.text + ".");
                auto v = field_value(f, m);
                receivers.pop_back();
                return v;
            }
            return unexpect_loc_error(m, "member {} is not supported by nast2wirespec", unparse_node(a, m));
        }

        expected<Val> length_of(const Val& b, NodeAny at) {
            if (b.data) {
                return constant({b.data->size(), false}, at);
            }
            auto it = cur->spelled.find(b.text);
            if (it == cur->spelled.end() || !it->second.length) {
                return unexpect_loc_error(at, "the length of an array that goes on to the end of the input: an expression of a .wspec cannot see it");
            }
            return *it->second.length;
        }

        // 中身を見る配列。byte 列は要素の配列として読む事にする。
        expected<Spelled*> items_of(const Val& b, NodeAny at) {
            auto it = cur->spelled.find(b.text);
            if (b.data || it == cur->spelled.end()) {
                return unexpect_loc_error(at, "an element of something that is not a field");
            }
            if (b.k == Val::K::bytes) {
                made.add(made.indexed, key_of(b.text));
            }
            if (!it->second.why_hidden.empty()) {
                return unexpect_loc_error(at, "{}", it->second.why_hidden);
            }
            return &it->second;
        }

        expected<Val> index(Node<Index> ix) {
            MAYBE(b, expr(ix.ref(a)->base));
            if (b.k != Val::K::bytes && b.k != Val::K::array) {
                return unexpect_loc_error(ix, "index of a value that is not an array");
            }
            MAYBE(i, int_value(ix.ref(a)->index));
            MAYBE(s, items_of(b, ix));
            auto elem = bare(s->element);
            if (elem.as_any<StructType>()) {
                return Val{.text = b.text + "[" + i.text + "]", .k = Val::K::struct_};
            }
            MAYBE(v, read_kind(elem, std::format("{}[{}]", s->name, i.text), ix));
            if (v.k != Val::K::int_) {
                return unexpect_loc_error(ix, "an element that is not a number");
            }
            v.traps = true;  // 範囲の外は、守られた所でだけ読まない
            return v;
        }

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
            auto prefix = receivers.back();
            if (!own) {
                MAYBE(b, expr(base));
                prefix = b.text + ".";
            }
            receivers.push_back(prefix);
            auto paths = paths_of(f, target);
            receivers.pop_back();
            if (!paths) {
                return unexpect(std::move(paths.error()));
            }
            auto out = always(false);
            for (auto& path : *paths) {
                auto it = cur->spelled.find(path);
                if (it == cur->spelled.end()) {
                    if (open_parent(path)) {
                        return always(false);
                    }
                    return unexpect_loc_error(target, "available() of a field that is not read yet");
                }
                out = either(out, it->second.guard);
            }
            return out;
        }

        expected<Val> unary(Node<Unary> u) {
            if (auto n = const_int(a, tables, u)) {
                return constant(*n, u);
            }
            MAYBE(v, expr(u.ref(a)->target));
            auto [bits, is_signed] = int_width(u.ref(a)->type);
            if (u.ref(a)->op == UnaryOp::not_) {
                if (v.k == Val::K::bool_) {
                    auto n = not_(v);
                    n.traps = v.traps;
                    return n;
                }
                v = as_int(v);
                if (v.k != Val::K::int_ || is_signed || v.lo < 0) {
                    return unexpect_loc_error(u, "`!` of this value");
                }
                if (!bits || bits == 64) {
                    MAYBE(all, math(BinaryOp::sub, *number(-1), v, u));
                    return wrapped(all, 64, false);
                }
                v = wrapped(v, bits, false);  // u4 の途中の値は 4 bit を超えている事がある
                return math(BinaryOp::bit_xor, v, *number(power(bits) - 1, mask_text(bits)), u);
            }
            v = as_int(v);
            if (v.k != Val::K::int_) {
                return unexpect_loc_error(u, "`-` of a value that is not a number");
            }
            MAYBE(r, math(BinaryOp::sub, *number(0), v, u));
            return wrapped(r, bits, is_signed);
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
                auto v = op == BinaryOp::logical_and ? both(l, r) : either(l, r);
                v.traps = l.traps || r.traps;
                return v;
            }
            MAYBE(l, expr(br->left));
            MAYBE(r, expr(br->right));
            switch (op) {
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                    if (l.k == Val::K::bytes && r.k == Val::K::bytes) {
                        MAYBE(same, same_bytes(l, r, bin));
                        return op == BinaryOp::equal ? same : not_(same);
                    }
                    if (l.k == Val::K::bool_ && r.k == Val::K::bool_) {
                        for (auto [x, y] : {std::pair{&l, &r}, std::pair{&r, &l}}) {
                            if (y->text == "true" || y->text == "false") {
                                return (y->text == "true") == (op == BinaryOp::equal) ? *x : not_(*x);
                            }
                        }
                    }
                    [[fallthrough]];
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq: {
                    l = as_int(l);
                    r = as_int(r);
                    if (l.k != Val::K::int_ || r.k != Val::K::int_) {
                        return unexpect_loc_error(bin, "`{}` between values that a .wspec cannot compare", to_string(op, 1));
                    }
                    const char* why = "";
                    return or_refuse(compare(op, l, r, why), why, bin);
                }
                default:
                    break;
            }
            l = as_int(l);
            r = as_int(r);
            if (l.k != Val::K::int_ || r.k != Val::K::int_) {
                return unexpect_loc_error(bin, "`{}` of values that are not integers", to_string(op, 1));
            }
            auto [bits, is_signed] = int_width(br->type);
            if (!bits) {
                if (auto n = const_int(a, tables, bin)) {
                    return constant(*n, bin);
                }
                auto [lb, ls] = int_width(br->left.ref(a)->type);
                auto [rb, rs] = int_width(br->right.ref(a)->type);
                bits = std::max(lb, rb) ? std::max(lb, rb) : 64;
                is_signed = ls || rs;
            }
            MAYBE(v, math(op, l, r, bin));
            return wrapped(v, compute_width(bits), is_signed);
        }

        // byte 列どうしの比較。1 つずつ比べる。
        expected<Val> same_bytes(Val l, Val r, NodeAny at) {
            if (l.data && r.data) {
                return always(*l.data == *r.data);
            }
            if (l.data) {
                std::swap(l, r);
            }
            if (!r.data) {
                return unexpect_loc_error(at, "two arrays of bytes compared with each other: a .wspec cannot repeat a comparison");
            }
            if (r.data->size() > 256) {
                return unexpect_loc_error(at, "an array of bytes compared with more than 256 bytes");
            }
            MAYBE(s, items_of(l, at));
            MAYBE(len, length_of(l, at));
            const char* why = "";
            MAYBE(out, or_refuse(compare(BinaryOp::equal, len, *number(Wide(r.data->size())), why), why, at));
            for (std::size_t i = 0; i < r.data->size(); i++) {
                out = both(out, Val::truth(std::format("{}[{}] == 0x{:02x}", s->name, i, static_cast<unsigned char>((*r.data)[i])), prec_compare));
            }
            out.traps = true;
            return out;
        }

        expected<Val> cast(Node<Expr> e, Node<Arguments> args, Node<Type> to) {
            if (!args || args.ref(a)->arguments.size() != 1) {
                return unexpect_loc_error(e, "conversion with other than one argument");
            }
            auto value = args.ref(a)->arguments[0].ref(a)->value;
            to = bare(to);
            if (to.as_any<BoolType>()) {
                return condition(value);
            }
            MAYBE(v, expr(value));
            if (to.as_any<IntType>() || to.as_any<EnumType>()) {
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
            return unexpect_loc_error(e, "conversion to {} is not supported by nast2wirespec", unparse_node(a, to));
        }

        // ---- 検査 ----

        Val guard() {
            auto v = always(true);
            for (auto& g : cur->guard) {
                v = both(v, g);
            }
            return v;
        }

        void require(const Val& cond, NodeAny at, std::string note = {}) {
            if (std::ranges::any_of(cur->guard, [&](auto& g) { return g.text == cond.text; })) {
                return;
            }
            auto v = either(not_(guard()), cond);
            if (v.text == "true") {
                return;
            }
            Line line{.text = "require " + v.text, .note = std::move(note), .wire = false, .at = at};
            (cur->pending.empty() ? cur->lines : cur->held).push_back(std::move(line));
        }

        codec::ReadChecks<Emitter> reads() {
            return {a, tables, *this, true, false, hoisted};
        }
        expected<void> emit_statement(Node<Statement> s) {
            auto as = s.as_any<Assert>();
            if (!as) {
                return unexpect_loc_error(s, "{} cannot stand in a format of a .wspec", kind_text(s.type()));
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
            require(v, s);
            return {};
        }
        Node<Expr> float_fits(Node<Expr>, Node<Type>) {
            return nullref;
        }
        Node<Expr> member_is_present(Node<Expr> e) {
            return present(e);
        }
        using FnInline::failing_call;
        expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
            return failing_call(c, skip, [&](Val v) -> expected<void> {
                require(v, c);
                return {};
            });
        }

        // ---- 行 ----

        // bytes は読む長さ。無ければ、範囲の中では続きを数えられない。
        expected<void> put(Line line, const std::optional<Val>& bytes) {
            MAYBE_VOID(ok, flush(line.at));
            if (bytes) {
                MAYBE_VOID(took, take(*bytes, guard(), line.at));
            }
            else if (!cur->ranges.empty() && !cur->ranges.back().unknown) {
                cur->ranges.back().unknown = line.at;
            }
            cur->lines.push_back(std::move(line));
            return {};
        }

        std::string guarded(std::string type) {
            auto g = guard();
            return g.text == "true" ? type : std::format("if {} {{ {} }}", g.text, type);
        }

        // 条件の中なら、無い時に 0 になる個数。
        Val counted(const Val& n) {
            auto g = guard();
            if (g.text == "true" || n.text == "0") {
                return n;
            }
            auto v = n;
            v.lo = 0;
            if (n.lo == 1 && n.hi == 1) {
                v.text = g.text;
                v.prec = g.prec;
                return v;
            }
            v.text = place(g, prec_atom) + " * " + place(n, prec_atom);
            v.prec = prec_arith;
            return v;
        }

        // 宣言 1 つの中身から、同じ物を 2 度作らない packet。
        std::string helper(const std::string& name, const std::string& body, const std::string& note) {
            auto [it, fresh] = helpers.try_emplace(body);
            if (fresh) {
                it->second = type_name(name);
                out.push_back(std::format("{}packet {} {{\n{}}}\n", note.empty() ? "" : "# " + note + "\n", it->second, body));
            }
            return it->second;
        }

        static std::string int_type(std::size_t bits, bool is_signed, bool little) {
            return std::format("{}{}{}", is_signed ? "i" : "u", bits, bits == 8 ? "" : little ? "le" : "be");
        }

        static bool native(std::size_t bits, bool is_signed) {
            return bits == 8 || bits == 16 || bits == 32 || bits == 64 || (bits == 24 && !is_signed);
        }

        void add_bits(Node<Field> f, const std::string& path, std::size_t bits, bool is_signed, bool little, const std::string& note) {
            if (cur->pending.empty()) {
                cur->pending_little = little;
                cur->pending_guard = cur->guard;
                cur->pending_at = f;
            }
            const bool named = is_named(path);
            cur->pending.push_back({path, field_name(named ? path : ""), bits, is_signed, note});
            cur->pending_bits += bits;
            if (named) {
                Val v{cur->pending.back().name};
                v.lo = is_signed ? -power(bits - 1) : 0;
                v.hi = (is_signed ? power(bits - 1) : power(bits)) - 1;
                v.type = type_of(bits, is_signed);
                cur->spelled[path] = Spelled{.name = v.text, .value = v, .guard = guard()};
            }
        }

        bool byte_aligned() {
            return cur->pending_bits % 8 == 0 && cur->tail.left == 0;
        }

        // 1 つに読む bit の組。
        struct Chunk {
            std::size_t from, to, bits;
            bool word = false;  // 整数で読んで let で取り出す
        };

        expected<void> flush(NodeAny at) {
            if (cur->pending.empty()) {
                return {};
            }
            if (!byte_aligned()) {
                made.add(made.tails, run_key(cur->pending.front()));
                return unexpect_loc_error(cur->pending_at, "{} bits from here end in the middle of a byte before something that a .wspec cannot join to them", cur->pending_bits);
            }
            MAYBE_VOID(took, take(Wide(cur->pending_bits / 8), joined_guard(cur->pending_guard), at));
            const auto all = std::exchange(cur->pending, {});
            cur->pending_bits = 0;
            const bool little = cur->pending_little;
            const auto outer = std::exchange(cur->guard, cur->pending_guard);
            MAYBE(chunks, split(all, at));
            const bool conditional = guard().text != "true";
            for (auto& c : chunks) {
                std::vector<Bits> members(all.begin() + std::ptrdiff_t(c.from), all.begin() + std::ptrdiff_t(c.to));
                std::size_t at_bit = 0;
                for (auto& m : members) {
                    m.shift = little ? at_bit : c.bits - at_bit - m.bits;
                    at_bit += m.bits;
                }
                const auto key = run_key(members[0]);
                if (members.size() == 1 && native(c.bits, members[0].is_signed)) {
                    cur->lines.push_back({.text = members[0].name + ": " + guarded(int_type(c.bits, members[0].is_signed, little)), .note = members[0].note, .at = at});
                    cur->size += 16;
                    continue;
                }
                const bool as_word = c.word || made.words.contains(key);
                if (as_word) {
                    MAYBE_VOID(ok, words(members, c.bits, little, at));
                    continue;
                }
                if (c.bits > 8 || !little) {
                    (little ? made.little : made.big) = true;
                }
                // 1 byte の組は、module の向きと違う時、逆の順に書けば同じ
                const bool reversed = c.bits == 8 && little && !made.little;
                std::vector<const Bits*> order;
                for (auto& m : members) {
                    order.insert(reversed ? order.begin() : order.end(), &m);
                }
                if (!conditional) {
                    if (!cur->lines.empty() && last_wire_is_bits()) {
                        cur->lines.push_back({.text = field_name("sep") + ": bytes[0]", .note = "keeps the next group of bits apart", .at = at});
                    }
                    for (auto* m : order) {
                        cur->lines.push_back({.text = std::format("{}: bits[{}]", m->name, m->bits), .note = m->note, .group = true, .at = at});
                    }
                    cur->size += 8 * members.size();
                    continue;
                }
                std::string body;
                for (auto* m : order) {
                    body += std::format("    {}: bits[{}],{}\n", m->name, m->bits, comment(m->name, m->note));
                }
                auto type = helper(cur->name + "_" + members[0].name, body, "");
                cur->lines.push_back({.text = field_name(members[0].name + "_bits") + ": " + guarded(type), .at = at});
                cur->size += 16 + 8 * members.size();
                for (auto& m : members) {
                    if (auto it = cur->spelled.find(m.key); it != cur->spelled.end()) {
                        it->second.word_of = key;
                        if (it->second.seen) {  // 組を書く前に、もう見ている
                            made.add(made.words, key);
                        }
                    }
                }
            }
            cur->guard = outer;
            std::ranges::move(cur->held, std::back_inserter(cur->lines));
            cur->held.clear();
            return {};
        }

        bool last_wire_is_bits() {
            for (auto it = cur->lines.rbegin(); it != cur->lines.rend(); ++it) {
                if (it->wire) {
                    return it->group;
                }
            }
            return false;
        }

        // byte の境で、8 / 16 / 32 / 64 bit の組か、整数 1 つに分ける。分けられない所は word にする。
        expected<std::vector<Chunk>> split(const std::vector<Bits>& all, NodeAny at) {
            struct Best {
                std::size_t cost = SIZE_MAX, from = 0;
                bool word = false;
            };
            std::vector<std::size_t> sums{0};
            for (auto& b : all) {
                sums.push_back(sums.back() + b.bits);
            }
            std::vector<Best> best(all.size() + 1);
            best[0].cost = 0;
            for (std::size_t to = 1; to <= all.size(); to++) {
                if (sums[to] % 8 != 0) {
                    continue;
                }
                for (std::size_t from = 0; from < to; from++) {
                    const auto bits = sums[to] - sums[from];
                    if (best[from].cost == SIZE_MAX || sums[from] % 8 != 0 || bits > 64) {
                        continue;
                    }
                    const bool has_sign = std::any_of(all.begin() + std::ptrdiff_t(from), all.begin() + std::ptrdiff_t(to), [](auto& b) { return b.is_signed; });
                    const bool single = to - from == 1 && native(bits, all[from].is_signed);
                    const bool group = !has_sign && (bits == 8 || bits == 16 || bits == 32 || bits == 64);
                    const auto cost = best[from].cost + (single || group ? 1 : 1000);
                    if (cost < best[to].cost) {
                        best[to] = {cost, from, !single && !group};
                    }
                }
            }
            if (best.back().cost == SIZE_MAX) {
                made.add(made.tails, run_key(all[0]));
                return unexpect_loc_error(cur->pending_at ? cur->pending_at : at, "bit fields that go on for more than 64 bits without coming to the start of a byte");
            }
            std::vector<Chunk> out;
            for (auto to = all.size(); to > 0; to = best[to].from) {
                out.insert(out.begin(), Chunk{best[to].from, to, sums[to] - sums[best[to].from], best[to].word});
            }
            return out;
        }

        // v の shift 番目からの bits。
        expected<Val> cut(Val v, std::size_t shift, std::size_t bits, NodeAny at) {
            if (shift) {
                MAYBE(moved, math(BinaryOp::right_logical_shift, v, *number(Wide(shift)), at));
                v = moved;
            }
            if (bits < 64 && v.hi >= power(bits)) {
                MAYBE(one, math(BinaryOp::bit_and, v, *number(power(bits) - 1, mask_text(bits)), at));
                v = one;
            }
            return v;
        }

        // 取り出した値に名前を付ける。条件の中では、無い時に 0 にする。
        void let(const Bits& m, Val v, NodeAny at) {
            if (m.is_signed) {
                const auto half = *number(power(m.bits - 1));
                v.text = std::format("({} ^ {}) - {}", place(v, prec_atom), place(half, prec_atom), place(half, prec_atom));
            }
            const auto g = guard();
            if (g.text != "true") {
                v.text = place(g, prec_atom) + " * " + (m.is_signed ? "(" + v.text + ")" : place(v, prec_atom));
            }
            const std::size_t width = m.bits <= 8 ? 8 : m.bits <= 16 ? 16 : m.bits <= 32 ? 32 : 64;
            cur->lines.push_back({.text = std::format("let {}: {}{} = {}", m.name, m.is_signed ? "i" : "u", width, v.text), .note = m.note, .wire = false, .at = at});
            cur->size += 8;
        }

        // 範囲の中なら、読んだ長さを足す。
        expected<void> take(const Val& bytes, const Val& g, NodeAny) {
            if (cur->ranges.empty()) {
                return {};
            }
            auto& range = cur->ranges.back();
            if (range.unknown) {
                return {};
            }
            auto outer = std::exchange(cur->guard, {g});
            const auto n = counted(bytes);
            cur->guard = std::move(outer);
            auto& all = range.used;
            if (!all.empty() && all.back().lo == all.back().hi && n.lo == n.hi) {
                all.back() = *number(all.back().lo + n.lo);
            }
            else if (n.text != "0") {
                all.push_back(n);
            }
            return {};
        }
        expected<void> take(Wide bytes, const Val& g, NodeAny at) {
            return take(*number(bytes), g, at);
        }

        expected<Val> sum(const std::vector<Val>& list, NodeAny at) {
            auto all = *number(0);
            for (auto& v : list) {
                if (all.text == "0") {
                    all = v;
                    continue;
                }
                MAYBE(next, math(BinaryOp::add, all, v, at));
                all = wrapped(next, 64, false);
            }
            return all;
        }

        // 今の範囲の残り。
        expected<Val> remaining(NodeAny at) {
            auto& range = cur->ranges.back();
            if (range.unknown) {
                return unexpect_loc_error(at, "the rest of a range, after something whose length is not known: a .wspec cannot see the position");
            }
            const char* why = "";
            MAYBE(used, sum(range.used, at));
            MAYBE(enough, or_refuse(compare(BinaryOp::grater_or_eq, range.length, used, why), why, at));
            require(enough, at);
            MAYBE(left, math(BinaryOp::sub, range.length, used, at));
            left.modular = false;
            left.lo = std::max<Wide>(left.lo, 0);
            return left;
        }

        // tail から、足りなければ次の byte を読んで、bits を取り出す。
        expected<Val> pull(std::size_t bits, const std::string& name, NodeAny at) {
            auto& tail = cur->tail;
            if (bits <= tail.left) {
                const auto rest = tail.left - bits;
                MAYBE(v, cut(tail.word, tail.little ? 0 : rest, bits, at));
                if (rest) {
                    MAYBE(word, cut(tail.word, tail.little ? bits : 0, rest, at));
                    tail.word = word;
                }
                tail.left = rest;
                return v;
            }
            const auto need = bits - tail.left;
            const std::size_t width = need <= 8 ? 8 : need <= 16 ? 16 : need <= 24 ? 24 : need <= 32 ? 32 : 64;
            if (need > 32 && need <= 56) {
                // 40 / 48 / 56 bit の整数は無いので、2 つに分けて読む
                MAYBE(one, pull(tail.little ? 32 : bits - 32, name, at));
                MAYBE(two, pull(tail.little ? bits - 32 : 32, name, at));
                MAYBE(moved, math(BinaryOp::left_logical_shift, tail.little ? two : one, *number(32), at));
                return math(BinaryOp::bit_or, moved, tail.little ? one : two, at);
            }
            const auto id = field_name(name + "_word");
            cur->lines.push_back({.text = id + ": " + guarded(int_type(width, false, tail.little)), .note = "the bits that follow are taken from it", .at = at});
            cur->size += 16;
            MAYBE_VOID(took, take(Wide(width / 8), guard(), at));
            Val word{.text = id, .lo = 0, .hi = power(width) - 1, .type = type_of(width, false)};
            const auto rest = width - need;
            MAYBE(v, cut(word, tail.little ? 0 : rest, need, at));
            if (tail.left) {
                auto high = tail.little ? v : tail.word;
                MAYBE(moved, math(BinaryOp::left_logical_shift, high, *number(Wide(tail.little ? tail.left : need)), at));
                MAYBE(sum, math(BinaryOp::bit_or, moved, tail.little ? tail.word : v, at));
                v = sum;
            }
            if (rest) {
                MAYBE(next, cut(word, tail.little ? need : 0, rest, at));
                tail.word = next;
            }
            tail.left = rest;
            return v;
        }

        static bool is_named(const std::string& path) {
            return !path.empty() && !path.ends_with('.');
        }
        // bit の組の鍵。最初の field の道か、名前が無ければ付けた名前。
        std::string run_key(const Bits& first) {
            return key_of(is_named(first.key) ? first.key : first.name);
        }

        // 整数で読んで、値は let で取り出す。
        expected<void> words(std::vector<Bits> members, std::size_t bits, bool little, NodeAny at) {
            std::vector<std::pair<std::string, std::size_t>> parts;
            auto left = bits;
            const auto base = members.size() == 1 ? members[0].name : members[0].name + "_word";
            const bool whole = native(bits, false);
            while (left) {
                const std::size_t n = whole ? left : left >= 32 ? 32 : left >= 24 ? 24 : left >= 16 ? 16 : 8;
                const auto name = field_name(whole ? base + (members.size() == 1 ? "_word" : "") : std::format("{}_part{}", base, parts.size()));
                std::string note;
                if (parts.empty()) {
                    note = "holds ";
                    for (auto& m : members) {
                        note += (&m == &members[0] ? "" : ", ") + m.name;
                    }
                }
                cur->lines.push_back({.text = name + ": " + guarded(int_type(n, false, little)), .note = note, .at = at});
                parts.push_back({name, n});
                left -= n;
                cur->size += 16;
            }
            Val all;
            std::size_t done = 0;
            for (auto& [name, n] : parts) {
                Val part{.text = name, .lo = 0, .hi = power(n) - 1, .type = type_of(n, false)};
                if (done == 0) {
                    all = part;
                }
                else if (little) {
                    MAYBE(moved, math(BinaryOp::left_logical_shift, part, *number(Wide(done)), at));
                    MAYBE(sum, math(BinaryOp::bit_or, all, moved, at));
                    all = sum;
                }
                else {
                    MAYBE(moved, math(BinaryOp::left_logical_shift, all, *number(Wide(n)), at));
                    MAYBE(sum, math(BinaryOp::bit_or, moved, part, at));
                    all = sum;
                }
                done += n;
            }
            for (auto& m : members) {
                MAYBE(v, cut(all, m.shift, m.bits, at));
                let(m, v, at);
            }
            return {};
        }

        // ---- field ----

        // 読む順。aligned でも、bit の並びの続きかもしれない。
        struct Order {
            bool little = false;
        };
        expected<bool> little_of(Node<Field> f, std::size_t bits, Endian written) {
            auto* order = tables.table<FieldEndian>().get(f);
            if (!order) {
                return unexpect_loc_error(f, "the byte order of this field is not known");
            }
            const bool whole = bits % 8 == 0 && byte_aligned();
            const auto endian = written != Endian::unspec ? written : order->endian;
            const bool dynamic = order->dynamic && written == Endian::unspec;
            auto fixed = [&]() -> expected<bool> {
                if (dynamic) {
                    return unexpect_loc_error(f, "the byte order is decided at run time, and the byte order of a .wspec is fixed");
                }
                if (endian == Endian::native) {
                    return unexpect_loc_error(f, "the byte order of the machine (config.endian.native) cannot be written in a .wspec");
                }
                return endian == Endian::little;
            };
            if (whole && bits == 8) {
                return false;
            }
            if (whole || (order->bit_order == BitOrder::unspec && !order->bit_order_dynamic)) {
                return fixed();
            }
            if (order->bit_order_dynamic) {
                return unexpect_loc_error(f, "input.bit_order is decided at run time, and the bit order of a .wspec is fixed");
            }
            const bool little = order->bit_order == BitOrder::lsb;
            const bool one_byte = cur->tail.left ? bits <= cur->tail.left : cur->pending_bits % 8 + bits <= 8;
            if (!one_byte) {
                MAYBE(little_bytes, fixed());
                if (little_bytes != little) {
                    return unexpect_loc_error(f, "a value over a byte boundary whose bit order and byte order differ");
                }
            }
            return little;
        }

        // 整数の型の、値の注釈。
        std::string enum_note(Node<Type> t) {
            auto en = t.as_any<EnumType>();
            return en ? "enum " + spell(name_of(a, en.ref(a)->base)) : "";
        }

        expected<std::string> enum_type(Node<Enum> en, std::size_t bits, bool is_signed, bool little) {
            little = little && bits > 8;
            auto& id = enums[{en.id(), little}];
            if (!id.empty()) {
                return id;
            }
            std::string body;
            std::set<std::string> seen;
            for (auto& m : en.ref(a)->members) {
                auto v = const_int(a, tables, m.ref(a)->value);
                if (!v || v->negative || v->magnitude > 0x7fffffff) {
                    return std::string();  // C の enum に入らない
                }
                auto name = spell(name_of(a, m));
                while (!seen.insert(name).second) {
                    name += "_";
                }
                body += std::format("    {} = {},\n", name, v->text());
            }
            if (body.empty()) {
                return std::string();
            }
            id = type_name(std::string(name_of(a, en)) + (little ? "Le" : ""));
            out.push_back(std::format("enum {}: {} {{\n{}}}\n", id, int_type(bits, is_signed, little), body));
            return id;
        }

        expected<void> scalar(Node<Field> f, const std::string& path, Node<Type> t) {
            auto [bits, is_signed] = int_width(t);
            if (t.as_any<FloatType>()) {
                return unexpect_loc_error(f, "a floating point value: a .wspec has no type for it");
            }
            if (!bits) {
                return unexpect_loc_error(f, "field of type {} is not supported by nast2wirespec", unparse_node(a, t));
            }
            if (bits > 64) {
                return unexpect_loc_error(f, "an integer of more than 64 bits");
            }
            auto io = t;
            auto en = t.as_any<EnumType>();
            if (en) {
                io = bare(en.ref(a)->base.ref(a)->base_type);
            }
            const auto written = io.as_any<IntType>() ? io.as_any<IntType>().ref(a)->endian : Endian::unspec;
            const bool named = is_named(path);
            if (!cur->tail.left && !(byte_aligned() && native(bits, is_signed))) {
                // 名前の無い field の鍵は、add_bits が付ける名前
                cur->tail.on = cur->pending.empty() && made.tails.contains(key_of(named ? path : next_unnamed()));
            }
            if (cur->tail.left || (cur->tail.on && !(byte_aligned() && native(bits, is_signed)))) {
                MAYBE(little, little_of(f, bits, written));
                if (cur->tail.left && cur->tail.little != little) {
                    return unexpect_loc_error(f, "the bit order changes in the middle of a byte");
                }
                cur->tail.little = little;
                const auto name = field_name(named ? path : "");
                MAYBE(v, pull(bits, name, f));
                let({.key = path, .name = name, .bits = bits, .is_signed = is_signed, .note = enum_note(t)}, v, f);
                MAYBE(kind, read_kind(t, name, f));
                if (named) {
                    cur->spelled[path] = Spelled{.name = name, .value = kind, .guard = guard()};
                }
                return {};
            }
            if (!cur->pending.empty() && byte_aligned()) {
                const bool other = guard().text != joined_guard(cur->pending_guard).text;
                if (other) {
                    MAYBE_VOID(ok, flush(f));
                }
            }
            else if (!cur->pending.empty() && guard().text != joined_guard(cur->pending_guard).text) {
                made.add(made.tails, run_key(cur->pending.front()));
                return unexpect_loc_error(f, "bits that go over the start or the end of a branch: a .wspec reads a group of bits at once");
            }
            MAYBE(little, little_of(f, bits, written));
            if (byte_aligned() && native(bits, is_signed)) {
                MAYBE_VOID(ok, flush(f));
                const auto name = field_name(named ? path : "");
                std::string type = int_type(bits, is_signed, little);
                std::string note = enum_note(t);
                if (en && bits != 24 && guard().text == "true") {
                    MAYBE(id, enum_type(en.ref(a)->base, bits, is_signed, little));
                    if (!id.empty()) {
                        type = id;
                        note.clear();
                    }
                }
                MAYBE(v, read_kind(t, name, f));
                if (named) {
                    cur->spelled[path] = Spelled{.name = name, .value = v, .guard = guard()};
                }
                cur->size += 16;
                return put({.text = name + ": " + guarded(type), .note = note, .at = f}, number(Wide(bits / 8)));
            }
            if (!cur->pending.empty() && cur->pending_little != little) {
                if (cur->pending_bits % 8 != 0) {
                    return unexpect_loc_error(f, "the bit order changes in the middle of a byte");
                }
                MAYBE_VOID(ok, flush(f));
            }
            add_bits(f, path, bits, is_signed, little, enum_note(t));
            return {};
        }

        std::string next_unnamed() {
            for (int n = 1;; n++) {
                auto id = std::format("unnamed{}", n);
                if (!cur->used.contains(id)) {
                    return id;
                }
            }
        }

        Val joined_guard(const std::vector<Val>& list) {
            auto v = always(true);
            for (auto& g : list) {
                v = both(v, g);
            }
            return v;
        }

        expected<void> need_byte(NodeAny at, std::string_view what) {
            if (!byte_aligned()) {
                if (!cur->pending.empty() && guard().text != joined_guard(cur->pending_guard).text) {
                    made.add(made.tails, run_key(cur->pending.front()));
                }
                return unexpect_loc_error(at, "{} starts in the middle of a byte", what);
            }
            return flush(at);
        }

        // 期待値と比べる。v は読んだ値。
        expected<Val> expected_check(Node<Field> f, Node<Type> t, Node<Expr> want, const Val& v) {
            MAYBE(pred, expected_value(f, t, want));
            replaced.insert_or_assign(pred.placeholder.id(), v);
            auto ok = condition(pred.condition);
            replaced.erase(pred.placeholder.id());
            return ok;
        }

        // 個数。引き算が負になる時は、型の幅で回さず失敗させる。
        expected<Val> count(Node<Expr> n, NodeAny at) {
            Val v;
            const char* why = "";
            auto bare_n = strip_paren(a, n);
            if (auto bin = bare_n.as_any<Binary>(); bin && bin.ref(a)->op == BinaryOp::sub && !const_int(a, tables, n)) {
                MAYBE(l, int_value(bin.ref(a)->left));
                MAYBE(r, int_value(bin.ref(a)->right));
                MAYBE(enough, or_refuse(compare(BinaryOp::grater_or_eq, l, r, why), why, at));
                require(enough, at);
                MAYBE(d, math(BinaryOp::sub, l, r, at));
                d.modular = false;
                d.lo = std::max<Wide>(d.lo, 0);
                v = d;
            }
            else {
                MAYBE(one, int_value(n));
                v = one;
            }
            if (v.hi < 0) {
                return unexpect_loc_error(at, "a negative length");
            }
            if (v.lo < 0) {
                MAYBE(ok, or_refuse(compare(BinaryOp::grater_or_eq, v, *number(0), why), why, at));
                require(ok, at);
                v.lo = 0;
            }
            return v;
        }

        // 配列の要素の型。
        struct Element {
            std::string type;
            Wide size = 0;
            std::string why_hidden;  // 式から見えない理由
        };

        expected<Element> element(Node<Field> f, const std::string& name, Node<Type> t, Node<Expr> want) {
            t = bare(t);
            if (auto s = format_of(a, t)) {
                if (want) {
                    return unexpect_loc_error(f, "an array of formats with a value to compare");
                }
                auto* size = tables.table<TypeSize>().get(t);
                if (size && size->kind == SizeKind::fixed && size->bits % 8 != 0) {
                    return unexpect_loc_error(f, "an array of {}, which does not end at the end of a byte", name_of(a, s));
                }
                MAYBE(p, packet(s, f));
                return Element{p.first, p.second};
            }
            if (auto inner = t.as_any<ArrayType>()) {
                auto len = inner.ref(a)->length;
                auto n = len ? const_int(a, tables, len) : std::nullopt;
                if (!n || n->negative) {
                    return unexpect_loc_error(f, "an array of arrays whose length is not a constant: an element of a .wspec cannot see the fields outside of it");
                }
                if (is_byte(inner.ref(a)->element_type) && !want) {
                    return Element{helper(cur->name + "_" + name + "_item", std::format("    value: bytes[{}],\n", n->magnitude), ""), 16, "an element of an array of arrays"};
                }
                MAYBE(e, element(f, name + "_item", inner.ref(a)->element_type, want));
                std::string limit = n->magnitude > 256 ? std::format("    @max_len({})\n", n->magnitude) : "";
                const auto size = 8 + e.size * std::max<Wide>(n->magnitude, 256);
                return Element{helper(cur->name + "_" + name + "_item", std::format("{}    value: [{}; {}],\n", limit, e.type, n->magnitude), ""), size, "an element of an array of arrays"};
            }
            auto [bits, is_signed] = int_width(t);
            if (t.as_any<FloatType>()) {
                return unexpect_loc_error(f, "a floating point value: a .wspec has no type for it");
            }
            if (!bits || t.as_any<UnionType>()) {
                return unexpect_loc_error(f, "an array of {} is not supported by nast2wirespec", unparse_node(a, t));
            }
            if (bits % 8 != 0) {
                return unexpect_loc_error(f, "an array of elements of {} bits: the elements of a .wspec are whole bytes", bits);
            }
            if (!native(bits, is_signed)) {
                return unexpect_loc_error(f, "an array of integers of {} bits: a .wspec has no type for it", bits);
            }
            auto io = t;
            if (auto en = t.as_any<EnumType>()) {
                io = bare(en.ref(a)->base.ref(a)->base_type);
            }
            MAYBE(little, little_of(f, bits, io.as_any<IntType>().ref(a)->endian));
            const auto type = int_type(bits, is_signed, little);
            if (!little && !want) {
                return Element{type, Wide(bits == 24 ? 4 : bits / 8)};
            }
            // wirespec 0.4.2 の C は要素の endian を見ない。1 つの packet にすると見る
            std::string body = std::format("    value: {},\n", type);
            std::string named = little ? std::format("{}{}Le", is_signed ? "I" : "U", bits) : cur->name + "_" + name + "_item";
            if (want) {
                // 要素の packet の中からは外の field が見えないので、式がそれを使えば断る
                Packet alone{.name = cur->name};
                auto* outer = std::exchange(cur, &alone);
                auto v = read_kind(t, "value", f);
                auto ok = v ? expected_check(f, t, want, *v) : v;
                cur = outer;
                if (!ok) {
                    return unexpect_loc_error(f, "elements compared with a value that is not a constant: an element of a .wspec cannot see the fields outside of it");
                }
                if (ok->text != "true") {
                    body += "    require " + ok->text + ",\n";
                    named = cur->name + "_" + name + "_item";
                }
            }
            return Element{helper(named, body, ""), 8, "an element of this array: the C of wirespec 0.4.2 loses the element of a little endian array, or of one whose elements are compared"};
        }

        expected<void> array(Node<Field> f, const std::string& path, Node<ArrayType> arr, const FieldArgs& args, Node<Expr> range, const lowering::FieldFollow& follow, bool is_last) {
            auto len = arr.ref(a)->length;
            auto elem = bare(arr.ref(a)->element_type);
            const bool each = args.expected && (!args.expected.ref(a)->type || !lowering::is_whole_array_value(lc, bare(args.expected.ref(a)->type)));
            const bool open_end = !len || bool(strip_paren(a, len).as_any<Range>());
            const bool named = is_named(path);
            MAYBE_VOID(ok, need_byte(f, "an array"));
            if (!open_end && range) {
                // 範囲をちょうど読み切るなら、範囲の外で読むのと同じ
                auto one = fixed_bytes(elem);
                if (!one) {
                    return unexpect_loc_error(f, "an array with a length, read from a range of another length");
                }
                MAYBE(all, count(range, f));
                MAYBE(n, count(len, f));
                MAYBE(size, math(BinaryOp::mul, n, *number(*one), f));
                const char* why = "";
                MAYBE(whole, or_refuse(compare(BinaryOp::equal, all, wrapped(size, 64, false), why), why, f));
                require(whole, f);
            }
            // 長さの無い配列が読める長さ
            std::optional<Val> within;
            if (open_end && range) {
                MAYBE(n, count(range, f));
                within = n;
            }
            else if (open_end && !cur->ranges.empty() && (is_last || follow.kind == lowering::FieldFollow::Kind::fixed)) {
                MAYBE(rest, remaining(f));
                if (!is_last) {
                    if (follow.eventual != lowering::FieldFollow::Kind::end || !follow.tail_bits || *follow.tail_bits % 8 != 0) {
                        return unexpect_loc_error(f, "an array without a length, followed by something whose size is not known before it is read");
                    }
                    auto tail = *number(Wide(*follow.tail_bits / 8));
                    for (auto& extra : follow.tail_lengths) {
                        MAYBE_VOID(read, reads().check_reads(extra.count));
                        MAYBE(n, count(extra.count, f));
                        MAYBE(size, math(BinaryOp::mul, n, *number(Wide(extra.element_bytes)), f));
                        MAYBE(sum, math(BinaryOp::add, tail, wrapped(size, 64, false), f));
                        tail = wrapped(sum, 64, false);
                    }
                    const char* why = "";
                    MAYBE(enough, or_refuse(compare(BinaryOp::grater_or_eq, rest, tail, why), why, f));
                    require(enough, f);
                    MAYBE(left, math(BinaryOp::sub, rest, tail, f));
                    left.modular = false;
                    left.lo = std::max<Wide>(left.lo, 0);
                    rest = left;
                }
                within = rest;
            }
            if (args.expected && !each) {
                made.add(made.indexed, key_of(path));
                if (!named) {
                    return unexpect_loc_error(f, "an array without a name compared with a value");
                }
            }
            const bool bytes = is_byte(elem) && !each;
            const bool as_items = bytes && made.indexed.contains(key_of(path));
            const auto name = field_name(named ? path : "");
            Spelled s{.name = name, .guard = guard(), .element = elem};
            s.value = Val{.text = path, .k = is_byte(elem) ? Val::K::bytes : Val::K::array};
            auto finish = [&](Line line, std::optional<Val> bytes) -> expected<void> {
                line.at = f;
                MAYBE_VOID(placed, put(std::move(line), bytes));
                if (named) {
                    cur->spelled[path] = s;
                }
                if (args.expected && !each) {
                    MAYBE(want, expr(args.expected));
                    MAYBE(same, same_bytes(s.value, want, f));
                    require(same, f);
                }
                return {};
            };
            auto limit = [&](const Val& n) {
                const auto most = n.lo == n.hi ? n.hi : Wide(max_len);
                return std::pair{most == 256 || (n.lo == n.hi && most < 256) ? "" : std::format("@max_len({}) ", decimal(most)), std::max<Wide>(most, n.lo == n.hi ? 256 : 0)};
            };
            if (bytes && !as_items) {
                cur->size += 16;
                if (open_end && !within) {
                    if (!is_last) {
                        return unexpect_loc_error(f, "an array without a length, followed by something else: a .wspec cannot leave bytes for what follows");
                    }
                    if (guard().text == "true") {
                        return finish({.text = name + ": bytes[remaining]", .last = true}, std::nullopt);
                    }
                    s.why_hidden = "the bytes of this array: they are in a packet of their own";
                    return finish({.text = name + ": " + guarded(helper("Rest", "    value: bytes[remaining],\n", ""))}, std::nullopt);
                }
                MAYBE(n, within ? expected<Val>(*within) : count(len, f));
                s.length = n;
                const auto c = counted(n);
                const bool fixed = c.lo == c.hi && c.text == decimal(c.hi);
                return finish({.text = fixed ? std::format("{}: bytes[{}]", name, c.text) : std::format("{}: bytes[length: {}]", name, c.text)}, n);
            }
            MAYBE(e, element(f, named ? path : name, elem, each ? args.expected : Node<Expr>{}));
            s.why_hidden = e.why_hidden;
            const auto each_bytes = fixed_bytes(elem);
            auto counted_items = [&](Val n) -> expected<void> {
                if (n.hi > Wide(max_len) && n.hi > 0xffffffff) {
                    // wirespec は個数を 32 bit に切る
                    const char* why = "";
                    MAYBE(ok, or_refuse(compare(BinaryOp::less_or_eq, n, *number(Wide(max_len)), why), why, f));
                    require(ok, f, "--max-len of nast2wirespec");
                    n.hi = Wide(max_len);
                }
                s.length = n;
                auto [mark, most] = limit(n);
                cur->size += 8 + e.size * most;
                std::optional<Val> size;
                if (each_bytes) {
                    MAYBE(all, math(BinaryOp::mul, n, *number(*each_bytes), f));
                    size = wrapped(all, 64, false);
                }
                return finish({.text = std::format("{}{}: [{}; {}]", mark, name, e.type, counted(n).text)}, size);
            };
            if (!open_end) {
                MAYBE(n, count(len, f));
                return counted_items(n);
            }
            if (lowering::element_progress(lc, elem) == lowering::Progress::none) {
                return unexpect_loc_error(f, "an element of this array takes no bytes, so an array without a length never ends");
            }
            if (within && each_bytes) {
                auto n = *within;
                if (*each_bytes != 1) {
                    const char* why = "";
                    MAYBE(left, math(BinaryOp::mod, n, *number(*each_bytes), f));
                    MAYBE(whole, or_refuse(compare(BinaryOp::equal, left, *number(0), why), why, f));
                    require(whole, f);
                    MAYBE(items, math(BinaryOp::div, n, *number(*each_bytes), f));
                    n = items;
                }
                return counted_items(n);
            }
            const auto [mark, most] = limit(Val{.lo = 0, .hi = 1});
            cur->size += 8 + e.size * most;
            if (within) {
                return finish({.text = std::format("{}{}: [{}; fill] within {}", mark, name, e.type, counted(*within).text), .last = true}, *within);
            }
            if (!is_last) {
                return unexpect_loc_error(f, "an array without a length, followed by something else: a .wspec cannot leave bytes for what follows");
            }
            if (guard().text == "true") {
                return finish({.text = std::format("{}{}: [{}; fill]", mark, name, e.type), .last = true}, std::nullopt);
            }
            s.why_hidden = "an element of this array: it is in a packet of its own";
            return finish({.text = name + ": " + guarded(helper(cur->name + "_" + (named ? path : name) + "_rest", std::format("    {}value: [{}; fill],\n", mark, e.type), ""))}, std::nullopt);
        }

        std::optional<Wide> fixed_bytes(Node<Type> t) {
            t = bare(t);
            if (auto [bits, is_signed] = int_width(t); bits && !t.as_any<UnionType>()) {
                return bits % 8 == 0 ? std::optional(Wide(bits / 8)) : std::nullopt;
            }
            auto* size = t ? tables.table<TypeSize>().get(t) : nullptr;
            return size && size->kind == SizeKind::fixed && size->bits % 8 == 0 ? std::optional(Wide(size->bits / 8)) : std::nullopt;
        }

        // 文字列の期待値。幅の合う整数に切る。
        expected<void> text_value(Node<Field> f, const std::string& path, const std::string& text) {
            if (text.empty()) {
                return unexpect_loc_error(f, "an empty string as the type of a field");
            }
            MAYBE_VOID(ok, need_byte(f, "a string"));
            const bool named = is_named(path);
            const auto base = named ? path : path + "magic";
            std::vector<Val> checks;
            for (std::size_t i = 0, n = 0; i < text.size(); n++) {
                const auto left = text.size() - i;
                const std::size_t width = left >= 4 ? 4 : left;
                const auto name = field_name(text.size() <= 4 ? base : std::format("{}_{}", base, n));
                std::uint64_t value = 0;
                for (std::size_t k = 0; k < width; k++) {
                    value = value << 8 | static_cast<unsigned char>(text[i + k]);
                }
                std::string note;
                for (std::size_t k = 0; k < width; k++) {
                    const char c = text[i + k];
                    note += ' ' <= c && c < 0x7f ? c : '.';
                }
                MAYBE_VOID(placed, put({.text = std::format("{}: {}", name, guarded(int_type(width * 8, false, false))), .note = "\"" + note + "\"", .at = f}, number(Wide(width))));
                cur->size += 16;
                checks.push_back(Val::truth(std::format("{} == 0x{:0{}x}", name, value, width * 2), prec_compare));
                i += width;
            }
            for (auto& c : checks) {
                require(c, f);
            }
            if (named) {
                cur->spelled[path] = Spelled{.name = base, .value = Val{.k = Val::K::bytes, .data = text}, .guard = guard(), .length = *number(Wide(text.size()))};
            }
            return {};
        }

        expected<void> nested(Node<Field> f, const std::string& path, Node<Format> s, const FieldArgs& args) {
            if (args.positional) {
                return unexpect_loc_error(f, "nested format with arguments");
            }
            const bool named = is_named(path);
            auto* size = tables.table<TypeSize>().get(bare(f.ref(a)->type));
            const bool bits = (size && size->kind == SizeKind::fixed && size->bits % 8 != 0) || made.unaligned.contains(s.id());
            const auto inner = prefix_of(f, path);
            if (!cur->ranges.empty() && !fixed_bytes(f.ref(a)->type)) {
                made.add(made.open, key_of(inner));  // 範囲の残りを数える
            }
            if (bits || !byte_aligned() || made.open.contains(key_of(inner))) {
                return open(f, path, s, std::nullopt);
            }
            MAYBE_VOID(ok, flush(f));
            MAYBE(p, packet(s, f));
            const auto name = field_name(named ? path : "");
            if (named) {
                cur->spelled[path] = Spelled{.name = name, .value = Val{.text = path, .k = Val::K::struct_}, .guard = guard()};
            }
            cur->size += 8 + p.second;
            const auto bytes = fixed_bytes(f.ref(a)->type);
            return put({.text = name + ": " + guarded(p.first), .at = f}, bytes ? number(*bytes) : std::nullopt);
        }

        // 中の field の道の頭。
        std::string prefix_of(Node<Field> f, const std::string& path) {
            return is_named(path) ? path : path + std::format("unnamed{}", f.id());
        }

        // 中の format を開いて、この packet の field にする。range は、ちょうど読み切る長さ。
        expected<void> open(Node<Field> f, const std::string& path, Node<Format> s, const std::optional<Val>& range) {
            const auto prefix = prefix_of(f, path);
            if (!open_formats.insert(s.id()).second) {
                return unexpect_loc_error(f, "format {} is a part of itself, and the C of wirespec 0.4.2 cannot hold it", name_of(a, s));
            }
            cur->spelled[prefix] = Spelled{.name = prefix, .value = Val{.text = prefix, .k = Val::K::struct_}, .guard = guard()};
            cur->opened.insert(prefix);
            receivers.push_back(prefix + ".");
            auto saved = variables;
            if (range) {
                cur->ranges.push_back({.length = *range});
            }
            auto r = contents(s);
            if (range && r) {
                r = need_byte(f, "the end of a range");
            }
            if (range && r) {
                auto in = cur->ranges.back();
                cur->ranges.pop_back();
                if (in.unknown) {
                    return unexpect_loc_error(in.unknown, "something whose length is not known, in a range that is not the last field: a .wspec cannot see the position");
                }
                MAYBE(used, sum(in.used, f));
                const char* why = "";
                MAYBE(all, or_refuse(compare(BinaryOp::equal, *range, used, why), why, f));
                require(all, f);
                MAYBE_VOID(took, take(*range, guard(), f));
            }
            variables = std::move(saved);
            receivers.pop_back();
            open_formats.erase(s.id());
            return r;
        }

        expected<void> field(Node<Field> f, Node<Body> body, std::size_t index) {
            if (!is_layout_field(a, f) || f.ref(a)->type.as_any<StructUnionType>()) {
                return {};
            }
            if (!lowering::state_assignments(lc, f).empty()) {
                return unexpect_loc_error(f, "a field that sets a state variable: a .wspec has no state");
            }
            std::string path;
            for (auto& fi : info(owner_of(f)).fields) {
                if (fi.field == f) {
                    path = fi.id;
                }
            }
            path = receivers.back() + path;
            auto parent = receivers.back().empty() ? "" : receivers.back().substr(0, receivers.back().size() - 1);
            if (auto it = cur->origin.find(parent); it != cur->origin.end()) {
                parent = it->second;
            }
            if (auto own = ascii_name(name_of(a, f)); !own.empty()) {
                cur->origin[path] = parent + (parent.empty() ? "" : ".") + own;
            }
            else {
                cur->origin[prefix_of(f, path)] = parent;
            }
            auto args = field_args(a, f);
            auto t = bare(f.ref(a)->type);
            if (is_unnamed_choice(a, f, args)) {
                return unexpect_loc_error(f, "{}", unnamed_choice_message);
            }
            if (lowering::bytes_input(lc, f)) {
                return unexpect_loc_error(f, "a field that is read from the bytes of another field: a .wspec reads only the input");
            }
            if (lowering::byte_map(lc, f)) {
                return unexpect_loc_error(f, "input.map: a .wspec cannot change the bytes that it reads");
            }
            const char* why = nullptr;
            if (lowering::align_bytes(lc, f, &why) || why) {
                return unexpect_loc_error(f, "input.align: a .wspec cannot see the position");
            }
            auto range = lowering::subrange_length(lc, f);
            if (lowering::subrange_offset(lc, f)) {
                return unexpect_loc_error(f, "input.subrange with a position: a .wspec reads forward only");
            }
            if (args.named && !(range && args.named == 1)) {
                return unexpect_loc_error(f, "a named argument of this field is not supported by nast2wirespec");
            }
            for (auto n = t; auto arr = n.as_any<ArrayType>(); n = bare(arr.ref(a)->element_type)) {
                MAYBE_VOID(ok, reads().check_reads(arr.ref(a)->length));
            }
            MAYBE_VOID(ok, reads().check_reads(range));
            MAYBE_VOID(ok2, reads().check_reads(args.expected));
            if (auto arr = t.as_any<ArrayType>()) {
                auto follow = lowering::field_follow(lc, body, index);
                const char* repeat = nullptr;
                const bool is_last = follow.kind == lowering::FieldFollow::Kind::end && !lowering::trailing_repeat(lc, body, index, &repeat) && !repeat;
                return array(f, path, arr, args, range, follow, is_last);
            }
            if (range) {
                MAYBE_VOID(ok, need_byte(f, "a range"));
                MAYBE(n, count(range, f));
                const char* reason = "";
                if (auto bytes = fixed_bytes(t)) {
                    // 幅の決まった値は、長さが合うなら範囲の外で読むのと同じ
                    MAYBE(whole, or_refuse(compare(BinaryOp::equal, n, *number(*bytes), reason), reason, f));
                    require(whole, f);
                }
                else {
                    auto s = format_of(a, t);
                    if (!s || args.positional) {
                        return unexpect_loc_error(f, "a field of type {}, read from a range", unparse_node(a, t));
                    }
                    const auto key = key_of(prefix_of(f, path));
                    if (lowering::element_progress(lc, t) != lowering::Progress::some) {
                        made.add(made.open, key);
                    }
                    if (made.open.contains(key)) {
                        return open(f, path, s, n);
                    }
                    // 1 つまでの配列が、範囲をちょうど読み切る
                    MAYBE(some, or_refuse(compare(BinaryOp::grater, n, *number(0), reason), reason, f));
                    require(some, f);
                    MAYBE(p, packet(s, f));
                    const auto name = field_name(is_named(path) ? path : "");
                    if (is_named(path)) {
                        cur->spelled[path] = Spelled{.name = name, .value = Val{.text = path, .k = Val::K::struct_}, .guard = guard()};
                    }
                    cur->size += 8 + p.second;
                    return put({.text = std::format("@max_len(1) {}: [{}; fill] within {}", name, p.first, counted(n).text), .note = "one value that fills the range", .last = true, .at = f, .opens = key}, n);
                }
            }
            if (auto text = lowering::literal_bytes(lc, t)) {
                return text_value(f, path, *text);
            }
            if (auto s = format_of(a, t)) {
                return nested(f, path, s, args);
            }
            const auto before = cur->pending.size();
            MAYBE_VOID(read, scalar(f, path, t));
            if (args.expected) {
                // 名前の無い field も、生成した名前で比べる
                const auto name = !cur->pending.empty() && cur->pending.size() != before ? cur->pending.back().name : last_name();
                MAYBE(v, read_kind(t, name, f));
                MAYBE(good, expected_check(f, t, args.expected, v));
                if (guard().text != "true" && !cur->pending.empty() && is_named(path)) {
                    // 条件の中の bit の組は packet に入るので、比べるなら外に出す
                    cur->spelled[path].seen = true;
                }
                require(good, f);
            }
            return {};
        }

        std::string last_name() {
            auto& text = cur->lines.back().text;
            const std::size_t from = text.starts_with("let ") ? 4 : 0;
            return text.substr(from, text.find(':') - from);
        }

        // ---- 文 ----

        expected<void> statements(Node<Body> b) {
            if (!b) {
                return {};
            }
            auto list = b.ref(a)->statements;
            for (std::size_t i = 0; i < list.size(); i++) {
                MAYBE_VOID(ok, statement(list[i], b, i));
            }
            return {};
        }

        expected<void> statement(Node<Statement> s, Node<Body> b, std::size_t index) {
            hoisted.clear();
            if (auto f = s.as_any<Field>()) {
                return field(f, b, index);
            }
            if (auto c = s.as_any<ConditionalExpr>()) {
                return branch(c);
            }
            if (auto def = s.as_any<VariableDefinition>()) {
                if (is_reassigned(def)) {
                    return unexpect_loc_error(def, "variable {} is assigned to again, and a value of a .wspec cannot change", name_of(a, def));
                }
                MAYBE_VOID(ok, reads().check_reads(def.ref(a)->value));
                variables.erase(def.id());
                MAYBE(v, variable(def, def));
                variables[def.id()] = v;
                return {};
            }
            if (auto as = s.as_any<Assert>()) {
                MAYBE_VOID(ok, reads().check_reads(s));
                MAYBE(v, condition(as.ref(a)->expr));
                require(v, s);
                return {};
            }
            if (s.as_any<ExplicitError>()) {
                require(always(false), s);
                return {};
            }
            if (s.as_any<Assign>()) {
                return unexpect_loc_error(s, "an assignment in a format: a .wspec has no state");
            }
            if (s.as_any<Loop>() || s.as_any<RangeLoop>()) {
                return unexpect_loc_error(s, "a loop in a format: a .wspec can only repeat a field");
            }
            switch (codec_role(s.type())) {
                case CodecRole::directive:
                case CodecRole::declaration:
                    return {};
                case CodecRole::expression:
                    return has_call(a, s.as_any<Expr>()) ? reads().check_reads(s) : expected<void>{};
                default:
                    return unexpect_loc_error(s, "{} in a format cannot be written in a .wspec", kind_text(s.type()));
            }
        }

        expected<void> branch(Node<ConditionalExpr> c) {
            Node<ConditionalExpr> chain = c;
            if (auto m = c.as_any<Match>(); m && !lowering::is_trial_match(a, c)) {
                MAYBE_VOID(ok, reads().check_reads(m.ref(a)->condition));
                chain = lowering::lower_match(lc, m);
            }
            bool all = false;
            MAYBE(list, arms_of(c, &all));
            if (chain) {
                MAYBE_VOID(ok, reads().check_conditions(chain));
            }
            std::vector<Val> conditions;  // 腕を書く前に全部作る
            for (auto& arm : list) {
                conditions.push_back(always(true));
                if (arm.condition) {
                    MAYBE(v, condition(arm.condition));
                    conditions.back() = v;
                }
            }
            const auto tail = cur->tail;
            const auto pending = cur->pending.size();
            std::optional<Tail> after;
            auto join = [&](const Val& cond) -> expected<void> {
                if (!after) {
                    after = cur->tail;
                    return {};
                }
                if (after->left != cur->tail.left || (after->left && after->little != cur->tail.little)) {
                    return unexpect_loc_error(c, "the arms of this branch end at different places in a byte");
                }
                if (after->left && after->word.text != cur->tail.word.text) {
                    MAYBE(one, choose(cond, cur->tail.word, after->word, c));
                    after->word = one;
                }
                return {};
            };
            std::vector<std::vector<Val>> used;
            for (auto& range : cur->ranges) {
                used.push_back(range.used);
            }
            auto merged = used;
            for (std::size_t i = 0; i < list.size(); i++) {
                auto outer = cur->guard;
                if (conditions[i].text != "true") {
                    cur->guard.push_back(conditions[i]);
                }
                auto saved = variables;
                cur->tail = tail;
                expected<void> r{};
                if (guard().text != "false") {
                    r = statements(list[i].body);
                    if (r && cur->pending.size() > pending && guard().text != joined_guard(cur->pending_guard).text) {
                        r = flush(c);
                    }
                }
                variables = std::move(saved);
                cur->guard = std::move(outer);
                if (!r) {
                    return r;
                }
                for (std::size_t k = 0; k < cur->ranges.size(); k++) {
                    auto& now = cur->ranges[k].used;
                    if (now != used[k]) {
                        // 前と同じ所まで (足し合わせた定数は、増えた分だけ)
                        std::size_t same = 0;
                        while (same < used[k].size() && same < now.size() && now[same] == used[k][same]) {
                            same++;
                        }
                        if (same < used[k].size()) {
                            now[same] = *number(now[same].lo - used[k][same].lo);
                        }
                        merged[k].insert(merged[k].end(), now.begin() + std::ptrdiff_t(same), now.end());
                    }
                    now = used[k];
                }
                if (!always_fails(list[i].body) && conditions[i].text != "false") {
                    MAYBE_VOID(ok, join(conditions[i]));
                }
            }
            if (!all) {
                cur->tail = tail;
                auto none = always(true);
                for (auto& v : conditions) {
                    none = both(none, not_(v));
                }
                MAYBE_VOID(ok, join(none));
            }
            cur->tail = after.value_or(tail);
            for (std::size_t k = 0; k < cur->ranges.size(); k++) {
                cur->ranges[k].used = merged[k];
            }
            return {};
        }

        // `error("..")` で必ず終わる腕。
        bool always_fails(Node<Body> b) {
            auto& list = b.ref(a)->statements;
            return !list.empty() && list.back().as_any<ExplicitError>();
        }

        expected<void> contents(Node<Format> f) {
            auto& in = info(f);
            if (in.bad) {
                return unexpect(LocError(*in.bad));
            }
            if (auto* st = tables.table<FormatState>().get(f)) {
                for (auto fn : {st->decode_custom, st->encode_custom}) {
                    if (fn) {
                        return unexpect_loc_error(fn, "format {} has its own fn {}, and a .wspec cannot run statements", name_of(a, f), name_of(a, fn));
                    }
                }
            }
            MAYBE(as_word, word(f));
            if (!as_word) {
                return statements(f.ref(a)->body);
            }
            for (auto s : std::vector(f.ref(a)->body.ref(a)->statements)) {
                if (!s.as_any<Field>()) {
                    MAYBE_VOID(ok, statement(s, f.ref(a)->body, 0));
                }
            }
            return {};
        }

        // `config.type = u32` の format。全体を 1 つの整数として読む。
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
                return unexpect_loc_error(f, "config.type with a byte order that is decided at run time: the byte order of a .wspec is fixed");
            }
            MAYBE_VOID(ok, need_byte(f, "a format with config.type"));
            std::vector<Bits> members;
            std::vector<std::pair<lowering::BitGroupMember, Val>> checks;
            for (auto& m : shape->members) {
                std::string path;
                for (auto& fi : info(f).fields) {
                    path = fi.field == m.field ? fi.id : path;
                }
                if (m.element || !m.path.empty()) {
                    return unexpect_loc_error(m.field, "config.type with this field");
                }
                path = receivers.back() + path;
                const auto name = field_name(is_named(path) ? path : "");
                members.push_back({path, name, m.bits, m.is_signed, enum_note(bare(m.type)), m.shift});
                MAYBE(v, read_kind(m.type, name, m.field));
                if (is_named(path)) {
                    cur->spelled[path] = Spelled{.name = name, .value = v, .guard = guard()};
                }
                checks.push_back({m, v});
            }
            MAYBE_VOID(read, words(members, shape->bytes * 8, shape->byte_order == Endian::little, f));
            MAYBE_VOID(took, take(Wide(shape->bytes), guard(), f));
            for (auto& [m, v] : checks) {
                if (m.expected) {
                    MAYBE(good, expected_check(m.field, m.type, m.expected, v));
                    require(good, m.field);
                }
            }
            return true;
        }

        // format を読む packet。中で使う物を先に書く。
        expected<std::pair<std::string, Wide>> packet(Node<Format> f, NodeAny at) {
            if (auto it = packets.find(f.id()); it != packets.end()) {
                return it->second;
            }
            if (!open_formats.insert(f.id()).second) {
                return unexpect_loc_error(at, "format {} is a part of itself, and the C of wirespec 0.4.2 cannot hold it", name_of(a, f));
            }
            if (name_of(a, f).empty()) {
                return unexpect_loc_error(f, "a format without a name in a field without a name");
            }
            Packet p{.name = type_name(std::string(name_of(a, f)))};
            auto* outer = std::exchange(cur, &p);
            auto receivers_before = std::exchange(receivers, {""});
            auto replaced_before = std::exchange(replaced, {});
            auto variables_before = std::exchange(variables, {});
            auto path_before = std::exchange(fn_path, {});
            auto* ok_before = std::exchange(fn_ok, nullptr);
            auto r = contents(f);
            if (r && !byte_aligned()) {
                // 使う所で開けば、続きの bit と一緒に読める
                made.changed |= made.unaligned.insert(f.id()).second;
                r = unexpect_loc_error(f, "format {} can end in the middle of a byte", name_of(a, f));
            }
            if (r) {
                r = flush(f);
            }
            receivers = std::move(receivers_before);
            replaced = std::move(replaced_before);
            variables = std::move(variables_before);
            fn_path = std::move(path_before);
            fn_ok = ok_before;
            open_formats.erase(f.id());
            if (!r) {
                cur = outer;
                return unexpect(std::move(r.error()));
            }
            NodeAny last;
            std::string opens;
            std::string body;
            for (auto& line : p.lines) {
                if (last && line.wire) {
                    if (!opens.empty()) {
                        made.add(made.open, opens);
                    }
                    cur = outer;
                    return unexpect_loc_error(last, "something follows this in the same packet, and a range or the rest of the input has to be the last field of a .wspec");
                }
                last = line.last ? line.at : last;
                opens = line.last ? line.opens : opens;
                body += std::format("    {},{}\n", line.text, comment(line.text.starts_with("require ") ? "" : name_in(line.text), line.note));
            }
            cur = outer;
            constexpr auto limit = Wide(1) << 28;
            if (p.size > limit) {
                return unexpect_loc_error(f, "the C struct of {} would take about {} MiB, because it holds all the elements of its arrays; lower --max-len", name_of(a, f), decimal(p.size >> 20));
            }
            out.push_back(std::format("packet {} {{\n{}}}\n", p.name, body));
            return packets[f.id()] = std::pair{p.name, p.size};
        }
    };

    std::string module_name(std::string_view file) {
        auto name = c_snake(spell(file.substr(0, file.rfind(".bgn"))));
        return name.empty() ? "input_" : name;
    }
}  // namespace

NAST_BACKEND_ENTRY(WirespecConfig) {
    knobs.bind_Module(ctx, [&flags](LangContext& c, Node<Module> n) -> expected<CodeWriter> {
        auto& a = c.arena();
        auto& tables = c.tables();
        prepare(a, tables, n);
        MAYBE(root, choose_root(a, tables, n, c.lang_config().root, ".wspec", "config.wirespec.root"));
        Decisions made;
        std::optional<Emitter> last;
        std::string root_name;
        do {
            made.changed = made.big = false;
            const bool little = made.little;
            last.emplace(a, tables, made, c.lang_config().max_len);
            auto p = last->packet(root.format, root.format);
            made.changed |= little != made.little;
            if (!p && !made.changed) {
                return unexpect(std::move(p.error()));
            }
            root_name = p ? p->first : "";
        } while (made.changed);
        if (made.little && made.big) {
            return unexpect_loc_error(root.format, "groups of bits in both bit orders: the bit order of a .wspec is one for the whole file");
        }
        std::string_view file = flags.input.empty() && !flags.args.empty() ? flags.args[0] : flags.input;
        file = file.substr(file.find_last_of("/\\") + 1);
        std::string left;
        for (auto& s : n.ref(a)->statements) {
            if (auto f = s.as_any<Format>(); f && !last->packets.contains(f.id())) {
                left += (left.empty() ? "" : ", ") + ascii_name(name_of(a, f));
            }
        }
        CodeWriter w;
        w.writeln("# Generated from ", ascii_name(file), " by nast2wirespec, for wirespec 0.4.2.");
        w.writeln("# Packet ", root_name, " reads format ", ascii_name(name_of(a, root.format)), " (", root.how, ").");
        if (!left.empty()) {
            w.writeln("# Formats that have no packet of their own here: ", left);
        }
        w.writeln("#");
        w.writeln("# The serializer that wirespec makes checks neither `require` nor the condition of `if`, and");
        w.writeln("# does not compare a length with the bytes that it counts. Check a value before you serialize it.");
        w.writeln("module ", module_name(file));
        w.writeln("@endian ", made.little ? "little" : "big");
        for (auto& text : last->out) {
            w.writeln("");
            for (std::string_view rest = text; !rest.empty();) {
                auto at = rest.find('\n');
                w.writeln(rest.substr(0, at));
                rest = at == rest.npos ? "" : rest.substr(at + 1);
            }
        }
        return w;
    });
    return {};
}
