/*license*/
#pragma once
#include "../node/util.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>
#include <map>
#include <set>
#include <string>
#include <string_view>

// 生成する関数の局所変数の名前。名前を決めるのも、衝突を避けるのもここだけ。
//
// lowering と backend は合成した変数を derived_name の鍵 (役割と由来) で指し、綴る所は
// 必ず LocalNames::of に聞く。名前は「役割 + field の名前」(inSrcPort)、field が無ければ
// 役割だけ。同じ関数の中で他の名前と重なる時だけ番号を付ける (inSrcPort2)。
// 他の関数や format がいくつあるかには依らないので、.bgn の 1 か所を直しても、
// 関係の無い関数の出力は変わらない。
namespace brgen::nast {

    // 識別子に使えない字 (ASCII 以外) は u<16 進の code point> にする (データ -> u30c7u30fcu30bf、
    // rebrgen の生成器と同じ形。ADR 0044)。
    inline std::string ascii_identifier(std::string_view name) {
        std::string out;
        for (std::size_t i = 0; i < name.size();) {
            const auto first = static_cast<unsigned char>(name[i]);
            if (first < 0x80) {
                out += name[i++];
                continue;
            }
            const std::size_t size = std::min<std::size_t>(first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4, name.size() - i);
            std::uint32_t code = first & (0xffu >> (size + 1));
            for (std::size_t k = 1; k < size; k++) {
                code = code << 6 | (static_cast<unsigned char>(name[i + k]) & 0x3fu);
            }
            out += std::format("u{:x}", code);
            i += size;
        }
        return out;
    }

    // snake_case を CamelCase に (src_port -> SrcPort)。字が残らなければ空。
    inline std::string camel_case(std::string_view raw) {
        std::string out;
        bool up = true;
        for (auto ch : ascii_identifier(raw)) {
            if (ch == '_') {
                up = true;
                continue;
            }
            out += up ? static_cast<char>(std::toupper(static_cast<unsigned char>(ch))) : ch;
            up = false;
        }
        return out;
    }

    // 末尾の `_` を除いた名前。避ける名前に `_` を足す時は、これで判定する。`len` だけでなく
    // `len_` にも足すので、利用者の書いた 2 つの名前が同じ綴りになることは無い。
    inline std::string_view trim_underscores(std::string_view name) {
        auto end = name.find_last_not_of('_');
        return end == std::string_view::npos ? name : name.substr(0, end + 1);
    }

    struct LocalNames {
        using Spell = std::string (*)(std::string_view);
        using Set = std::set<std::string, std::less<>>;

       private:
        Arena& a;
        Spell spell;                   // 利用者の書いた名前の綴り方 (言語ごと)
        const Set& fixed;              // 予約語・組み込み・import・生成物が固定の綴りで使う名前
        const Set* globals = nullptr;  // module 直下の名前 (module_names)
        Set taken;                     // この関数で使った名前
        std::map<std::string, std::string, std::less<>> chosen;

        bool is_taken(std::string_view name) const {
            return fixed.contains(name) || taken.contains(name) || (globals && globals->contains(name));
        }

        std::string choose(const DerivedName& d) {
            auto base = d.role;
            if (auto f = a.header_at(d.field) ? node_at(a, d.field).as_any<Field>() : Node<Field>{}) {
                base += camel_case(name_of(a, f));
            }
            if (d.index) {
                base += std::to_string(*d.index);
            }
            auto name = base;
            // 数字で終わる名前にそのまま番号を続けると、別の field の名前に見える。
            std::string_view sep = std::isdigit(static_cast<unsigned char>(base.back())) ? "_" : "";
            for (std::size_t n = 2; is_taken(name); n++) {
                name = std::format("{}{}{}", base, sep, n);
            }
            taken.insert(name);
            return name;
        }

       public:
        LocalNames(Arena& a, Spell spell, const Set& fixed)
            : a(a), spell(spell), fixed(fixed) {}

        // 新しい関数を始める。body はその関数になる .bgn の本体で、中の利用者の局所変数を
        // 先に全部押さえる (合成した名前を、後で宣言される利用者の変数が隠さないように)。
        void begin(const Set& module_level, Node<Body> body) {
            globals = &module_level;
            taken.clear();
            chosen.clear();
            visit_all(a, body, [&](NodeAny n) {
                if (n.as_any<Function>() || n.as_any<Format>()) {
                    return false;  // 別の関数になる
                }
                if (auto def = n.as_any<VariableDefinition>()) {
                    reserve(name_of(a, def));
                }
                return true;
            });
        }

        // 利用者の書いた名前 (引数、state) を押さえる。
        void reserve(std::string_view raw) {
            if (!raw.empty()) {
                taken.insert(spell(raw));
            }
        }

        // 木の中の識別子の綴り。合成した変数なら決めた名前、そうでなければ利用者の名前。
        std::string of(std::string_view ident) {
            auto d = parse_derived_name(ident);
            if (!d) {
                return spell(ident);
            }
            auto it = chosen.find(ident);
            if (it == chosen.end()) {
                it = chosen.emplace(std::string(ident), choose(*d)).first;
            }
            return it->second;
        }

        // エラーの文に入れる .bgn の綴り (unparse) の中の鍵を、決めた名前にする。
        std::string in_text(std::string_view text) {
            std::string out;
            auto word = [](char ch) {
                return std::isalnum(static_cast<unsigned char>(ch)) || ch == '#';
            };
            for (std::size_t i = 0; i < text.size();) {
                if (!word(text[i])) {
                    out += text[i++];
                    continue;
                }
                auto from = i;
                while (i < text.size() && word(text[i])) {
                    i++;
                }
                auto part = text.substr(from, i - from);
                auto it = chosen.find(part);
                out += it != chosen.end() ? std::string_view(it->second) : part;
            }
            return out;
        }
    };

    // module 直下に出る値の名前 (fn / 定数 / enum)。局所変数が隠すと、本体の中の参照が
    // 黙ってその局所変数を指す。fn_name と const_name は言語ごとの綴り方。
    inline LocalNames::Set module_names(Arena& a, auto&& fn_name, auto&& const_name) {
        LocalNames::Set out;
        each_node<Module>(a, [&](Node<Module> m) {
            for (auto& s : m.ref(a)->statements) {
                if (auto fn = s.as_any<Function>()) {
                    out.insert(fn_name(fn));
                }
                else if (s.as_any<VariableDefinition>() || s.as_any<Enum>()) {
                    out.insert(const_name(name_of(a, s)));
                }
            }
        });
        return out;
    }

    // import した file の、module から引ける名前の頭 (`./a/lib.bgn` は lib)。
    inline std::map<std::uint32_t, std::string> imported_file_names(Arena& a, SideTables& tables) {
        std::map<std::uint32_t, std::string> files;
        each_node<Import>(a, [&](Node<Import> imp) {
            auto* res = tables.table<ImportResolution>().get(imp);
            if (res && res->module) {
                std::string path = imp.ref(a)->path;
                path = path.substr(path.find_last_of("/\\") + 1);
                path = path.substr(0, path.find('.'));
                for (auto& ch : path) {
                    if (static_cast<unsigned char>(ch) < 0x80 && !std::isalnum(static_cast<unsigned char>(ch))) {
                        ch = '_';
                    }
                }
                if (path.empty() || std::isdigit(static_cast<unsigned char>(path[0]))) {
                    path = "_" + path;
                }
                files.emplace(res->module.id(), path);
            }
        });
        return files;
    }

    // 名前を変えた定義の綴りが taken に無くなるまで、番号を足す。
    inline void rename_apart(Arena& a, Node<NamedStatement> def, const std::string& file, LocalNames::Set& taken, auto&& spelled) {
        auto base = file + "_" + std::string(name_of(a, def));
        std::string_view sep = std::isdigit(static_cast<unsigned char>(base.back())) ? "_" : "";
        auto name = a.make<Ident>(def.ref(a).loc());
        name->identifier = base;
        def.ref(a)->name = name;
        for (std::size_t n = 2; !taken.insert(spelled(def)).second; n++) {
            def.ref(a)->name.ref(a)->identifier = std::format("{}{}{}", base, sep, n);
        }
    }

    // format / enum / state も、別の file の物と同じ名前になる物だけ file の名前を頭に付ける
    // (`lib.bgn` の Part は lib_Part。ebmgen と同じ)。先の module (根が先頭) が元の名前を持つ。
    // 中の型の名前は外の名前から作るので、name_inline_formats と separate_module_names より先に呼ぶ。
    inline void separate_module_types(Arena& a, SideTables& tables, const std::vector<Node<Module>>& modules, auto&& type_name) {
        auto spelled = [&](Node<NamedStatement> def) -> std::string { return type_name(name_of(a, def)); };
        std::map<std::string, std::uint32_t> owner;
        LocalNames::Set taken;
        std::vector<std::pair<Node<NamedStatement>, std::uint32_t>> again;
        for (auto m : modules) {
            for (auto& s : m.ref(a)->statements) {
                if (!s.template as_any<Format>() && !s.template as_any<Enum>() && !s.template as_any<State>()) {
                    continue;
                }
                auto def = s.template as_any<NamedStatement>();
                auto name = spelled(def);
                taken.insert(name);
                if (owner.emplace(name, m.id()).first->second != m.id()) {
                    again.push_back({def, m.id()});
                }
            }
        }
        if (again.empty()) {
            return;
        }
        auto files = imported_file_names(a, tables);
        for (auto& [def, module] : again) {
            rename_apart(a, def, files[module], taken, spelled);
        }
    }

    // import した file の fn と定数は、import する側と同じ 1 つの名前空間に出る。別の file の物と
    // 同じ名前になる物だけ、file の名前を頭に付ける (`lib.bgn` の f は lib_f)。それも使われていれば
    // 番号を足す。同じ名前のまま出すと、片方の fn や定数が黙ってもう片方の代わりに使われる。
    // 先の module (根が先頭) が元の名前を持つ。taken は他の宣言が使う名前で、要る時だけ聞く。
    inline void separate_module_names(Arena& a, SideTables& tables, const std::vector<Node<Module>>& modules,
                                      auto&& fn_name, auto&& const_name, auto&& other_names) {
        struct Item {
            Node<NamedStatement> def;
            std::uint32_t module;
        };
        auto spelled = [&](Node<NamedStatement> def) -> std::string {
            auto fn = def.template as_any<Function>();
            return fn ? fn_name(fn) : const_name(name_of(a, def));
        };
        std::map<std::string, std::uint32_t> owner;
        LocalNames::Set taken;
        std::vector<Item> again;
        for (auto m : modules) {
            for (auto& s : m.ref(a)->statements) {
                auto var = s.template as_any<VariableDefinition>();
                if (!s.template as_any<Function>() && (!var || strip_paren(a, var.ref(a)->value).template as_any<Import>())) {
                    continue;
                }
                auto def = s.template as_any<NamedStatement>();
                auto name = spelled(def);
                taken.insert(name);
                if (owner.emplace(name, m.id()).first->second != m.id()) {
                    again.push_back({def, m.id()});
                }
            }
        }
        if (again.empty()) {
            return;
        }
        for (auto& name : other_names()) {
            taken.insert(name);
        }
        auto files = imported_file_names(a, tables);
        for (auto& [def, module] : again) {
            rename_apart(a, def, files[module], taken, spelled);
        }
    }

    // 型の名前として書いた式 (`Kind`、`lib.Kind`) が指す enum。それ以外は空。
    inline Node<Enum> enum_named_by(Arena& a, SideTables& tables, Node<Expr> e) {
        e = strip_paren(a, e);
        Node<Ident> name;
        if (auto r = e.as_any<Reference>()) {
            name = r.ref(a)->name;
        }
        else if (auto m = e.as_any<MemberAccess>()) {
            name = m.ref(a)->member;
        }
        auto* res = name ? tables.table<Resolution>().get(name) : nullptr;
        return res ? res->target.as_any<Enum>() : Node<Enum>{};
    }

    // `lib.X` が import した file の定数なら、同じ定数を指す裸の参照。それ以外は空。
    inline Node<Expr> imported_constant(Arena& a, SideTables& tables, Node<MemberAccess> m) {
        auto* res = tables.table<Resolution>().get(m.ref(a)->member);
        if (!res || !res->target.as_any<VariableDefinition>()) {
            return nullref;
        }
        auto ref = a.make<Reference>(m.ref(a).loc());
        ref->name = m.ref(a)->member;
        ref->type = m.ref(a)->type;
        Node<Expr> out = ref;
        if (auto* v = tables.table<ConstantValue>().get(m)) {
            auto copy = *v;
            tables.table<ConstantValue>().set(out, std::move(copy));
        }
        return out;
    }

}  // namespace brgen::nast
