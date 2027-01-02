/*license*/
#include "offset_range.hpp"
#include "../node/traverse.h"
#include "../node/util.h"

#include <format>
#include <functional>
#include <unordered_set>
#include <vector>

namespace brgen::nast::lowering {

    namespace {
        // fmt が自分で読む field と、その場で decode する format を渡す。
        void each_decoded(Context& c, Node<Format> fmt, const std::function<void(Node<Field>)>& on_field, const std::function<void(Node<Format>)>& on_format, bool same_input = false) {
            auto& a = c.a;
            auto scan = [&](NodeAny owner) {
                visit_all(a, owner, [&](NodeAny n) {
                    if (n.id() != owner.id() && (n.as_any<Format>() || n.as_any<Function>() || n.as_any<Enum>() || n.as_any<State>())) {
                        return false;
                    }
                    if (auto f = n.as_any<Field>()) {
                        on_field(f);
                        if (same_input && bytes_input(c, f)) {
                            return true;
                        }
                        auto t = strip_wrappers(a, f.ref(a)->type);
                        while (auto arr = t.as_any<ArrayType>()) {
                            t = strip_wrappers(a, arr.ref(a)->element_type);
                        }
                        if (auto st = t.as_any<StructType>()) {
                            if (auto inner = st.ref(a)->base.as_any<Format>()) {
                                on_format(inner);
                            }
                        }
                    }
                    else if (auto call = n.as_any<Call>()) {  // input.get(Format)
                        auto args = call.ref(a)->arguments.ref(a);
                        if (args && !args->arguments.empty()) {
                            if (auto ref = args->arguments.front().ref(a)->value.as_any<Reference>()) {
                                if (auto* r = c.tables.table<Resolution>().get(ref.ref(a)->name)) {
                                    if (auto inner = r->target.as_any<Format>()) {
                                        on_format(inner);
                                    }
                                }
                            }
                        }
                    }
                    return true;
                });
            };
            scan(fmt);
            if (auto* st = c.tables.table<FormatState>().get(fmt); st && st->decode_custom) {
                scan(st->decode_custom);
            }
        }

        // fmt から decode で届く format を、fmt も含めて順に渡す。fn が真を返せば止めて真。
        // same_input なら、fmt と同じ入力を読む物だけ (`input = data` の先へ行かない)。
        bool any_decoded(Context& c, Node<Format> fmt, bool same_input, const std::function<bool(Node<Format>)>& fn) {
            std::unordered_set<std::uint32_t> seen;
            std::vector<Node<Format>> todo{fmt};
            while (!todo.empty()) {
                auto f = todo.back();
                todo.pop_back();
                if (!f || !seen.insert(f.id()).second) {
                    continue;
                }
                if (fn(f)) {
                    return true;
                }
                each_decoded(c, f, [](Node<Field>) {}, [&](Node<Format> inner) { todo.push_back(inner); }, same_input);
            }
            return false;
        }

        std::vector<Node<Field>> offset_fields(Context& c, Node<Format> fmt) {
            std::vector<Node<Field>> out;
            each_decoded(c, fmt, [&](Node<Field> f) {
                if (subrange_offset(c, f)) {
                    out.push_back(f);
                } }, [](Node<Format>) {});
            return out;
        }
    }  // namespace

    bool reads_at_offset(Context& c, Node<Format> fmt) {
        return any_decoded(c, fmt, true, [&](Node<Format> f) { return !offset_fields(c, f).empty(); });
    }

    bool decode_reaches(Context& c, Node<Format> from, Node<Format> to) {
        return any_decoded(c, from, false, [&](Node<Format> f) { return f.id() == to.id(); });
    }

    std::string offset_field_note(Context& c, Node<Format> fmt) {
        std::string names;
        for (auto f : offset_fields(c, fmt)) {
            names += (names.empty() ? "" : ", ") + std::string(name_of(c.a, f));
        }
        return names.empty() ? names : std::format("encoding {} always fails at a field that is read at an offset: {}", name_of(c.a, fmt), names);
    }

}  // namespace brgen::nast::lowering
