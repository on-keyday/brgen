/*license*/
#include "monomorphize.hpp"

#include "../node/access.h"
#include "../node/traverse.h"
#include "../node/util.h"
#include "binder.hpp"
#include "evaluator.hpp"
#include "rewrite.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <unordered_map>

namespace brgen::nast::bind {

    namespace {

        constexpr std::size_t max_rounds = 32;
        constexpr std::size_t max_types = 256;

        // 所有木の複製。weak の先が複製した範囲にあれば、複製のほうへ付け替える。
        struct Cloner {
            Arena& a;
            SideTables& tables;
            // 型パラメータの宣言 → 型引数。型引数そのものの複製では空。
            std::map<std::uint32_t, Node<Type>> arguments = {};
            // 置き換えた型引数の根。使う側のスコープの名前なので、名前解決は降りない。
            std::unordered_set<std::uint32_t>* outside = nullptr;
            std::unordered_map<std::uint32_t, NodeAny> copies = {};
            std::vector<std::pair<NodeAny, NodeAny>> made = {};  // 元, 複製

            Node<Type> argument_for(Node<Ident> name) {
                auto* r = tables.table<Resolution>().get(name);
                auto param = r ? r->target.as_any<TypeParameter>() : Node<TypeParameter>{};
                auto hit = param ? arguments.find(param.id()) : arguments.end();
                if (hit == arguments.end()) {
                    return nullref;
                }
                Cloner inner{a, tables};
                auto copy = inner.clone(hit->second).as_any<Type>();
                inner.finish(true);
                outside->insert(copy.id());
                return copy;
            }

            // 型パラメータの使用なら、その場所に置くもの。
            NodeAny replacement(NodeAny id) {
                if (arguments.empty()) {
                    return {};
                }
                if (auto t = id.as_any<IdentType>()) {
                    return argument_for(t.ref(a)->ident);
                }
                if (auto e = id.as_any<Reference>()) {
                    auto loc = e.ref(a).loc();
                    if (auto arg = argument_for(e.ref(a)->name)) {
                        auto lit = a.make<TypeLiteral>(loc);
                        lit->literal = arg;
                        return NodeAny(Node<TypeLiteral>(lit));
                    }
                }
                return {};
            }

            template <class U>
            Node<U> clone_slot(Node<U> v) {
                if (!v) {
                    return v;
                }
                if (auto r = replacement(NodeAny(v)).template as_any<U>()) {
                    return r;
                }
                return clone(NodeAny(v)).template as_any<U>();
            }

            NodeAny clone(NodeAny id) {
                if (auto it = copies.find(id.id()); it != copies.end()) {
                    return it->second;
                }
                return visit_node_type(id.type(), [&](auto tag) -> NodeAny {
                    using U = typename decltype(tag)::type;
                    // arena は make で動くので、実体は値で持って最後に入れる。
                    auto data = *id.as_any<U>().ref(a);
                    Node<U> copy = a.make<U>(a.header_at(id.id())->loc);
                    copies.emplace(id.id(), NodeAny(copy));
                    made.push_back({id, NodeAny(copy)});
                    data.for_each_field([&](const char*, auto& v, bool weak) {
                        using T = std::decay_t<decltype(v)>;
                        if (weak) {
                            return;
                        }
                        if constexpr (node_of<T>::is_node) {
                            v = clone_slot(v);
                        }
                        else if constexpr (vector_of<T>::is_vector) {
                            for (auto& e : v) {
                                e = clone_slot(e);
                            }
                        }
                    });
                    *copy.ref(a) = std::move(data);
                    return NodeAny(copy);
                });
            }

            template <class U>
            void retarget(Node<U>& v) {
                if (auto it = copies.find(v.id()); v && it != copies.end()) {
                    if (auto to = it->second.template as_any<U>()) {
                        v = to;
                    }
                }
            }

            // weak の付け替えと、表の引き継ぎ。
            void finish(bool keep_resolution) {
                for (auto& [from, to] : made) {
                    visit_node_type(to.type(), [&](auto tag) {
                        using U = typename decltype(tag)::type;
                        to.as_any<U>().ref(a)->for_each_field([&](const char*, auto& v, bool weak) {
                            using T = std::decay_t<decltype(v)>;
                            if (!weak) {
                                return;
                            }
                            if constexpr (node_of<T>::is_node) {
                                retarget(v);
                            }
                            else if constexpr (vector_of<T>::is_vector) {
                                for (auto& e : v) {
                                    retarget(e);
                                }
                            }
                        });
                    });
                    copy_entry<DocComment>(from, to);
                    if (keep_resolution) {
                        copy_entry<Resolution>(from, to);
                    }
                }
            }

            template <class Entry>
            void copy_entry(NodeAny from, NodeAny to) {
                auto& table = tables.table<Entry>();
                using Key = typename std::decay_t<decltype(table)>::node_type;
                auto key = from.as_any<Key>();
                if (auto* found = key ? table.get(key) : nullptr) {
                    auto copy = *found;
                    table.set(to.as_any<Key>(), std::move(copy));
                }
            }
        };

        bool before(const lexer::Loc& l, const lexer::Loc& r) {
            return l.file != r.file ? l.file < r.file : l.pos.begin < r.pos.begin;
        }

        // Go などは Foo_u8 を FooU8 と綴るので、綴りだけが違う名前も同じとみなす。
        std::string folded(std::string_view name) {
            std::string out;
            for (auto c : name) {
                if (c != '_') {
                    out += c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
                }
            }
            return out;
        }

        // 元の宣言の中は飛ばす。そこにある GenericType は型パラメータのままで、
        // 複製したときに初めて決まる。
        void visit_concrete(Arena& a, NodeAny root, auto&& fn) {
            visit_all(a, root, [&](NodeAny n) {
                if (n.as_any<GenericFormat>()) {
                    return false;
                }
                fn(n);
                return true;
            });
        }

    }  // namespace

    std::string Monomorphize::unique_name(const std::string& name) {
        auto result = name;
        for (std::size_t n = 2; !taken_.insert(folded(result)).second; n++) {
            result = name + "_" + std::to_string(n);
        }
        return result;
    }

    // 原文に書かれた名前は、書いた宣言の物。型はどこにあっても、fn と定数は file の直下だけ。
    void Monomorphize::collect_names(const std::vector<Node<Module>>& modules) {
        for (auto mod : modules) {
            visit_all(a, mod, [&](NodeAny n) {
                if (n.as_any<Format>() || n.as_any<GenericFormat>() || n.as_any<Enum>() || n.as_any<State>()) {
                    taken_.insert(folded(name_of(a, n.as_any<Statement>())));
                }
            });
            for (auto& s : mod.ref(a)->statements) {
                if (s.as_any<Function>() || s.as_any<VariableDefinition>()) {
                    taken_.insert(folded(name_of(a, s)));
                }
            }
        }
    }

    Node<Statement> Monomorphize::target_of(Node<Type> t) {
        if (auto id = t.as_any<IdentType>()) {
            auto* r = tables.table<Resolution>().get(id.ref(a)->ident);
            return r ? r->target : Node<Statement>{};
        }
        // `lib.T`。lib は `lib ::= config.import("..")` の lib。
        auto imported = t.as_any<ImportedType>();
        auto access = imported ? imported.ref(a)->import_ref.ref(a) : RefBase<Arena, MemberAccess>{};
        auto lib = access ? access->base.as_any<Reference>() : Node<Reference>{};
        auto* r = lib ? tables.table<Resolution>().get(lib.ref(a)->name) : nullptr;
        auto def = r ? r->target.as_any<VariableDefinition>() : Node<VariableDefinition>{};
        auto import_ = def ? strip_paren(a, def.ref(a)->value).as_any<Import>() : Node<Import>{};
        auto* file = import_ ? tables.table<ImportResolution>().get(import_) : nullptr;
        if (!file || !file->module) {
            return nullref;
        }
        for (auto& s : file->module.ref(a)->statements) {
            if (s.as_any<NamedStatement>() && name_of(a, s) == access->member.ref(a)->identifier) {
                return s;
            }
        }
        return nullref;
    }

    std::optional<std::uint64_t> Monomorphize::constant_length(Node<ArrayType> t) {
        auto length = t.ref(a)->length;
        if (!length) {
            return std::nullopt;
        }
        Evaluator evaluator{a, tables, err};
        auto* v = evaluator.eval(length);
        if (!v || v->kind != EvalKind::integer || v->is_negative) {
            return std::nullopt;
        }
        return v->integer;
    }

    // 使う側の format の field で決まる長さ。実体は 1 つの format なので、外の field は読めない。
    bool Monomorphize::uses_field(Node<Expr> length) {
        bool found = false;
        visit_all(a, length, [&](NodeAny n) {
            if (auto ref = n.as_any<Reference>()) {
                auto* r = tables.table<Resolution>().get(ref.ref(a)->name);
                found = found || (r && !r->target.as_any<VariableDefinition>());
            }
        });
        return found;
    }

    std::string Monomorphize::type_name(Node<Type> t) {
        auto endian = [](Endian e) {
            return e == Endian::little ? "l" : e == Endian::big ? "b"
                                                                : "";
        };
        if (auto it = t.as_any<IntType>()) {
            auto d = it.ref(a);
            return std::string(d->is_signed ? "i" : "u") + endian(d->endian) + std::to_string(d->bit_size);
        }
        if (auto ft = t.as_any<FloatType>()) {
            auto d = ft.ref(a);
            return std::string("f") + endian(d->endian) + std::to_string(d->bit_size);
        }
        if (t.as_any<BoolType>()) {
            return "bool";
        }
        if (auto id = t.as_any<IdentType>()) {
            return id.ref(a)->ident.ref(a)->identifier;
        }
        if (auto imported = t.as_any<ImportedType>()) {
            return imported.ref(a)->import_ref.ref(a)->member.ref(a)->identifier;
        }
        if (auto gt = t.as_any<GenericType>()) {
            auto out = type_name(gt.ref(a)->base_type);
            for (auto& arg : gt.ref(a)->type_arguments) {
                out += "_" + type_name(arg);
            }
            return out;
        }
        if (auto arr = t.as_any<ArrayType>()) {
            auto length = constant_length(arr);
            return (length ? std::to_string(*length) : "array") + "_" + type_name(arr.ref(a)->element_type);
        }
        if (t.as_any<StrLiteralType>()) {
            return "str";
        }
        if (t.as_any<RegexLiteralType>()) {
            return "regex";
        }
        return "T";
    }

    std::string Monomorphize::mangled(Node<GenericFormat> base, const std::vector<Node<Type>>& args) {
        auto out = std::string(name_of(a, base));
        for (auto& arg : args) {
            out += "_" + type_name(arg);
        }
        return out;
    }

    // 型引数として同じ型か。名前は別の宣言と重なり得るので、解決先で見る。
    // 分からないもの (定数でない長さなど) は別の型とする。
    bool Monomorphize::same_type(Node<Type> l, Node<Type> r) {
        if (l == r) {
            return true;
        }
        if (!l || !r) {
            return false;
        }
        if (auto target = target_of(l)) {
            return target == target_of(r);
        }
        if (l.type() != r.type()) {
            return false;
        }
        if (auto x = l.as_any<IntType>()) {
            auto dx = x.ref(a);
            auto dy = r.as_any<IntType>().ref(a);
            return dx->bit_size == dy->bit_size && dx->is_signed == dy->is_signed && dx->endian == dy->endian;
        }
        if (auto x = l.as_any<FloatType>()) {
            auto dx = x.ref(a);
            auto dy = r.as_any<FloatType>().ref(a);
            return dx->bit_size == dy->bit_size && dx->endian == dy->endian;
        }
        if (l.as_any<BoolType>()) {
            return true;
        }
        if (auto x = l.as_any<ArrayType>()) {
            auto y = r.as_any<ArrayType>();
            if (!same_type(x.ref(a)->element_type, y.ref(a)->element_type)) {
                return false;
            }
            auto lx = constant_length(x);
            auto ly = constant_length(y);
            if (lx || ly) {
                return lx == ly;
            }
            auto unbounded = [&](Node<Expr> e) {
                auto range = e.as_any<Range>();
                return range && !range.ref(a)->start && !range.ref(a)->end;
            };
            return unbounded(x.ref(a)->length) && unbounded(y.ref(a)->length);
        }
        if (auto x = l.as_any<StrLiteralType>()) {
            return x.ref(a)->base.ref(a)->value == r.as_any<StrLiteralType>().ref(a)->base.ref(a)->value;
        }
        if (auto x = l.as_any<GenericType>()) {
            auto y = r.as_any<GenericType>();
            auto xs = x.ref(a)->type_arguments;
            auto ys = y.ref(a)->type_arguments;
            return same_type(x.ref(a)->base_type, y.ref(a)->base_type) &&
                   std::equal(xs.begin(), xs.end(), ys.begin(), ys.end(),
                              [&](Node<Type> p, Node<Type> q) { return same_type(p, q); });
        }
        return false;
    }

    // 型引数に書かれた型の数。limit より先は数えない。自分を大きな引数で使う形
    // (H[Pair[T, T]]) は 1 段ごとに倍になる。
    std::size_t Monomorphize::count_types(Node<Type> t, std::size_t limit) {
        std::size_t count = 1;
        if (auto gt = t.as_any<GenericType>()) {
            for (auto& arg : gt.ref(a)->type_arguments) {
                if (count >= limit) {
                    break;
                }
                count += count_types(arg, limit - count);
            }
        }
        else if (auto arr = t.as_any<ArrayType>()) {
            count += count_types(arr.ref(a)->element_type, limit);
        }
        return count;
    }

    Node<Format> Monomorphize::instance_of(Node<GenericType> t, std::vector<Instance>& created) {
        auto loc = t.ref(a).loc();
        auto refuse = [&](auto&&... msg) -> Node<Format> {
            (void)err.error(loc, msg...);
            errors++;
            return nullref;
        };
        auto target = target_of(t.ref(a)->base_type);
        if (!target) {
            return refuse(type_name(t.ref(a)->base_type), " is not defined");
        }
        auto base = target.as_any<GenericFormat>();
        if (!base) {
            return refuse(name_of(a, target), " has no type parameters");
        }
        auto args = t.ref(a)->type_arguments;
        auto params = base.ref(a)->type_parameters;
        if (args.size() != params.size()) {
            return refuse(name_of(a, base), " has ", nums(params.size()), " type parameters, but ", nums(args.size()), " type arguments are given");
        }
        if (count_types(t, max_types) >= max_types) {
            return refuse("the instances of ", name_of(a, base), " do not end: the type arguments have more than ", nums(max_types), " types");
        }
        for (auto& i : instances_) {
            if (i.base == base && std::equal(args.begin(), args.end(), i.arguments.begin(), i.arguments.end(),
                                             [&](Node<Type> l, Node<Type> r) { return same_type(l, r); })) {
                return i.format;
            }
        }
        for (auto& arg : args) {
            for (auto arr = arg.as_any<ArrayType>(); arr; arr = arr.ref(a)->element_type.as_any<ArrayType>()) {
                auto length = arr.ref(a)->length;
                if (length && !constant_length(arr) && uses_field(length)) {
                    return refuse("the length of an array in a type argument cannot use a field of the format");
                }
            }
        }

        auto name_loc = base.ref(a)->name.ref(a).loc();
        Node<Ident> name = a.make<Ident>(name_loc, unique_name(mangled(base, args)));
        Node<Format> format = a.make<Format>(base.ref(a).loc());
        Cloner cloner{a, tables};
        cloner.outside = &resolver.skip;
        for (std::size_t i = 0; i < params.size(); i++) {
            cloner.arguments.emplace(params[i].id(), args[i]);
        }
        cloner.copies.emplace(base.id(), NodeAny(format));
        auto body = cloner.clone_slot(base.ref(a)->body);
        cloner.finish(false);
        cloner.copy_entry<DocComment>(base, format);
        format.ref(a)->name = name;
        format.ref(a)->belong = base.ref(a)->belong;
        format.ref(a)->body = body;

        instances_.push_back({base, args, format});
        created.push_back(instances_.back());
        instantiated++;
        return format;
    }

    void Monomorphize::place(const std::vector<Node<Module>>& modules, const Instance& made) {
        auto insert = [&](std::vector<Node<Statement>>& list) {
            auto at = std::find(list.begin(), list.end(), Node<Statement>(made.base));
            if (at == list.end()) {
                return false;
            }
            // 同じ宣言から作った物は、作った順に並べる。
            for (++at; at != list.end(); ++at) {
                auto same = std::any_of(instances_.begin(), instances_.end(), [&](const Instance& i) {
                    return i.base == made.base && Node<Statement>(i.format) == *at;
                });
                if (!same) {
                    break;
                }
            }
            list.insert(at, made.format);
            return true;
        };
        bool found = false;
        for (auto mod : modules) {
            visit_all(a, mod, [&](NodeAny n) {
                if (found) {
                    return false;
                }
                if (auto file = n.as_any<Module>()) {
                    found = insert(file.ref(a)->statements);
                }
                else if (auto fmt = n.as_any<NamedBodyStatement>(); fmt && fmt.ref(a)->body) {
                    // format の中の宣言。binder の表にも足す。
                    found = insert(fmt.ref(a)->body.ref(a)->statements);
                    if (auto* state = found ? tables.table<FormatState>().get(fmt) : nullptr) {
                        state->nested_formats.push_back(made.format);
                    }
                }
                return !found;
            });
        }
    }

    void Monomorphize::run(const std::vector<Node<Module>>& modules) {
        std::vector<Node<GenericType>> uses;
        std::unordered_set<std::uint32_t> generic_names;
        auto collect = [&](NodeAny root) {
            visit_concrete(a, root, [&](NodeAny n) {
                if (auto gt = n.as_any<GenericType>()) {
                    uses.push_back(gt);
                    generic_names.insert(gt.ref(a)->base_type.id());
                }
                else if (auto t = n.as_any<WrapperType>(); t && !generic_names.contains(t.id())) {
                    if (auto generic = target_of(t).as_any<GenericFormat>()) {
                        (void)err.error(t.ref(a).loc(), name_of(a, generic), " needs type arguments");
                        errors++;
                    }
                }
            });
            // 番号は書かれた順に付く (src/core/middle/monomorphize.cpp と揃える)。
            std::stable_sort(uses.begin(), uses.end(), [&](auto l, auto r) {
                return before(a.header_at(l.id())->loc, a.header_at(r.id())->loc);
            });
        };
        for (auto mod : modules) {
            collect(mod);
        }
        if (uses.empty()) {
            return;
        }
        collect_names(modules);

        std::unordered_map<std::uint32_t, Node<IdentType>> replaced;
        for (std::size_t round = 0; !uses.empty(); round++) {
            if (round == max_rounds) {
                (void)err.error(a.header_at(uses.front().id())->loc, "the instances of a generic format do not end (more than ", nums(max_rounds), " deep)");
                errors++;
                return;
            }
            std::vector<Instance> created;
            for (auto use : uses) {
                auto format = instance_of(use, created);
                if (!format) {
                    continue;
                }
                auto loc = use.ref(a).loc();
                auto spelled = format.ref(a)->name.ref(a)->identifier;
                Node<Ident> name = a.make<Ident>(loc, spelled);
                tables.table<Resolution>().set(name, Resolution{.target = format});
                auto type = a.make<IdentType>(loc);
                type->ident = name;
                type->is_explicit = true;
                replaced.emplace(use.id(), type);
            }
            uses.clear();
            if (created.empty()) {
                break;
            }
            for (auto& made : created) {
                place(modules, made);
                Binder binder{a, err, tables};
                binder.bind_formats(made.format);
            }
            // 複製の中の名前は、置いた場所から見える物に解決する。
            resolver.resolved = 0;
            resolver.unresolved = 0;
            for (auto mod : modules) {
                resolver.resolve(mod);
            }
            for (auto& made : created) {
                collect(made.format);
            }
        }

        Rewriter<Node<IdentType>> rewriter{a, replaced, {}};
        for (auto mod : modules) {
            rewriter.run(mod);
        }
        walk_tables(a, tables, [&](NodeAny n) { rewriter.run(n); });
    }

}  // namespace brgen::nast::bind
