/*license*/
#pragma once
#include "../node/util.h"

#include <cctype>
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

    // 識別子に使えない字 (ASCII 以外) は X と 16 進のバイト列にする。
    inline std::string ascii_identifier(std::string_view name) {
        std::string out;
        for (auto ch : name) {
            auto u = static_cast<unsigned char>(ch);
            if (u < 0x80) {
                out += ch;
                continue;
            }
            out += std::format("X{:02X}", u);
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

}  // namespace brgen::nast
