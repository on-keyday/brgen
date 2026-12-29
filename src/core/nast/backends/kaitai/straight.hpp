/*license*/
#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "../../backend/codec.hpp"
#include "../../lowering/bit_group.hpp"
#include "../../lowering/lowering.hpp"
#include "../../lowering/match_to_if.hpp"
#include "../../lowering/union_shape.hpp"
#include "../../node/util.h"

// 読む順にまっすぐ進む fn decode を、format の本体と同じ形 (読む順に並んだ field と分岐) に書き直す。
//
//   length :u16                     data :u8          (.ksy だけの名前)
//   fn decode():                    if data < 0xf0:
//       data ::= input.get(u8)          length = data      (計算した field)
//       if data < 0xf0:        →    else:
//           length = data               data2 :u8
//       else:                           length = (data & 0xf) << 8 | data2
//           data2 ::= input.get(u8)
//           length = ..
//
// field は、どの道でもちょうど 1 度入れてから使う事。文が 1 つでもこの形と違えば書き直さない。
namespace brgen::nast::kaitai {

    struct StraightDecodes {
        std::set<std::uint32_t> formats;
        std::map<std::uint32_t, std::vector<Node<Field>>> placed;  // format の field → 置き直した物
        std::map<std::uint32_t, Node<Expr>> value;                 // 読まずに計算する field の値
        std::map<std::uint32_t, Node<Field>> variables;            // 読んだ値の変数 → field
        std::map<std::uint32_t, Node<Field>> gets;                 // cast の中の input.get → field
        std::set<std::uint32_t> helpers;                           // .bgn では field でない物
    };

    class StraightDecode {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        StraightDecodes& all;
        StraightDecodes made;
        std::set<std::uint32_t> own;
        std::vector<std::pair<Node<Body>, std::vector<Node<Statement>>>> bodies;

        struct Flow {
            std::set<std::uint32_t> set;    // どの道でも入れた field
            std::set<std::uint32_t> maybe;  // 入れた道のある field
            bool dead = false;              // 必ず error で終わる
        };

        Node<Statement> target_of(Node<Ident> name) {
            auto* r = name ? tables.table<Resolution>().get(name) : nullptr;
            return r ? r->target : Node<Statement>{};
        }

        // n が読む field は全部入れてあり、n は入力を読まない。
        bool computes(NodeAny n, const Flow& flow, std::set<std::uint32_t>& seen) {
            bool ok = true;
            if (!n) {
                return ok;
            }
            visit_all(a, n, [&](NodeAny x) {
                if (auto call = x.as_any<Call>()) {
                    ok = ok && !is_stream_call(a, call, SpecialLiteralKind::input_, "get");
                }
                if (auto name = x.as_any<Ident>()) {
                    auto to = target_of(name);
                    ok = ok && (!to || !own.contains(to.id()) || flow.set.contains(to.id()));
                    if (auto fn = to.as_any<Function>(); ok && fn && seen.insert(fn.id()).second) {
                        ok = computes(fn.ref(a)->body, flow, seen);
                    }
                }
                return ok;
            });
            return ok;
        }
        bool computes(NodeAny n, const Flow& flow) {
            std::set<std::uint32_t> seen;
            return computes(n, flow, seen);
        }

        Node<Call> get_of(Node<Expr> e) {
            e = strip_paren(a, e);
            return e && is_stream_call(a, e, SpecialLiteralKind::input_, "get") ? e.as_any<Call>() : Node<Call>{};
        }

        // input.get(T) を field にする。数と enum と format だけ。
        Node<Field> read(Node<Call> get, std::string_view name) {
            auto args = get.ref(a)->arguments;
            if (args && args.ref(a)->arguments.size() > 1) {
                return nullref;
            }
            auto type = get.ref(a)->type;
            auto t = type ? strip_wrappers(a, type) : Node<Type>{};
            if (!t || !(t.as_any<IntType>() || t.as_any<FloatType>() || t.as_any<EnumType>() || backend::format_of(a, t))) {
                return nullref;
            }
            auto f = field(get, name, type);
            auto* given = tables.table<StreamField>().get(get);
            auto* order = given ? tables.table<FieldEndian>().get(given->field) : nullptr;
            tables.table<FieldEndian>().set(f, order ? FieldEndian(*order) : FieldEndian{.endian = Endian::big});  // 1 byte と format
            return f;
        }

        Node<Field> field(NodeAny at, std::string_view name, Node<Type> type) {
            auto ident = a.make<Ident>(at.ref(a).loc());
            ident->identifier = std::string(name);
            auto f = a.make<Field>(at.ref(a).loc());
            f->name = ident;
            f->type = type;
            return f;
        }

        bool same_type(Node<Type> x, Node<Type> y) {
            x = strip_wrappers(a, x);
            y = strip_wrappers(a, y);
            if (auto f = backend::format_of(a, x)) {
                return f == backend::format_of(a, y);
            }
            if (auto i = x.as_any<IntType>()) {
                auto j = y.as_any<IntType>();
                return j && i.ref(a)->bit_size == j.ref(a)->bit_size && i.ref(a)->is_signed == j.ref(a)->is_signed;
            }
            if (auto i = x.as_any<FloatType>()) {
                auto j = y.as_any<FloatType>();
                return j && i.ref(a)->bit_size == j.ref(a)->bit_size;
            }
            auto i = x.as_any<EnumType>();
            auto j = y.as_any<EnumType>();
            return i && j && i.ref(a)->base == j.ref(a)->base;
        }

        bool assign(Node<Assign> as, Flow& flow, std::vector<Node<Statement>>& out) {
            auto to = strip_paren(a, as.ref(a)->assignee);
            auto member = to.as_any<MemberAccess>();
            auto base = member ? strip_paren(a, member.ref(a)->base) : Node<Expr>{};
            auto value = as.ref(a)->value;
            Node<Field> f;
            if (auto r = to.as_any<Reference>()) {
                f = target_of(r.ref(a)->name).as_any<Field>();
            }
            else if (base.as_any<Self>()) {
                f = target_of(member.ref(a)->member).as_any<Field>();
            }
            else if (auto r = base.as_any<Reference>(); r && target_of(r.ref(a)->name).as_any<StateVariable>()) {
                out.push_back(as);
                return computes(as, flow);
            }
            if (!f || !own.contains(f.id()) || as.ref(a)->op != BinaryOp::assign || !flow.maybe.insert(f.id()).second) {
                return false;
            }
            const auto name = name_of(a, f);
            Node<Field> placed;
            if (auto get = get_of(value); get && same_type(get.ref(a)->type, f.ref(a)->type)) {
                placed = read(get, name);
                if (!placed) {
                    return false;
                }
            }
            else {
                // `x = u4(input.get(u8))`: 読む所だけを先に置く
                auto inner = strip_paren(a, value);
                while (auto c = inner.as_any<Cast>()) {
                    auto args = c.ref(a)->arguments.ref(a);
                    if (args->arguments.size() != 1) {
                        return false;
                    }
                    inner = strip_paren(a, args->arguments[0].ref(a)->value);
                }
                if (auto get = get_of(inner)) {
                    auto raw = read(get, std::string(name) + "_read");
                    if (!raw || backend::format_of(a, strip_wrappers(a, raw.ref(a)->type))) {
                        return false;
                    }
                    made.helpers.insert(raw.id());
                    made.gets[get.id()] = raw;
                    out.push_back(raw);
                }
                else if (!computes(value, flow)) {
                    return false;
                }
                placed = field(as, name, f.ref(a)->type);
                made.value[placed.id()] = value;
            }
            flow.set.insert(f.id());
            made.placed[f.id()].push_back(placed);
            out.push_back(placed);
            return true;
        }

        bool branch(Node<ConditionalExpr> c, Flow& flow) {
            if (lowering::is_trial_match(a, c)) {
                return false;
            }
            auto m = c.as_any<Match>();
            if (m && !computes(m.ref(a)->condition, flow)) {
                return false;
            }
            bool all_arms = m && lowering::is_exhaustive(lc, m);
            std::vector<Flow> ends;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                all_arms = all_arms || !cs || is_default_cond(a, cs.ref(a)->condition);
                if (cs && !computes(cs.ref(a)->condition, flow)) {
                    return false;
                }
                auto& end = ends.emplace_back(flow);
                if (!body(blk.ref(a)->body, end)) {
                    return false;
                }
            }
            if (!all_arms) {
                ends.push_back(flow);
            }
            std::optional<Flow> after;
            for (auto& end : ends) {
                if (end.dead) {
                    continue;
                }
                if (!after) {
                    after = end;
                    continue;
                }
                std::erase_if(after->set, [&](auto id) { return !end.set.contains(id); });
                after->maybe.insert(end.maybe.begin(), end.maybe.end());
            }
            if (after) {
                flow = *after;
            }
            flow.dead = flow.dead || !after;
            return true;
        }

        bool statement(Node<Statement> s, Flow& flow, std::vector<Node<Statement>>& out) {
            if (auto def = s.as_any<VariableDefinition>()) {
                if (auto get = get_of(def.ref(a)->value)) {
                    auto f = read(get, name_of(a, def));
                    if (!f) {
                        return false;
                    }
                    made.helpers.insert(f.id());
                    made.variables[def.id()] = f;
                    out.push_back(f);
                    return true;
                }
                out.push_back(def);
                return computes(def.ref(a)->value, flow);
            }
            if (auto as = s.as_any<Assign>()) {
                return assign(as, flow, out);
            }
            if (auto c = s.as_any<ConditionalExpr>()) {
                out.push_back(s);
                return branch(c, flow);
            }
            if (auto f = s.as_any<Field>()) {  // `:"<"`
                out.push_back(s);
                return name_of(a, f).empty() && strip_wrappers(a, f.ref(a)->type).as_any<StrLiteralType>();
            }
            if (s.as_any<ExplicitError>()) {
                flow.dead = true;
                out.push_back(s);
                return true;
            }
            if (s.as_any<Assert>() || s.as_any<SpecifyOrder>() || is_empty_statement(a, s)) {
                out.push_back(s);
                return computes(s, flow);
            }
            return false;
        }

        bool body(Node<Body> b, Flow& flow) {
            std::vector<Node<Statement>> out;
            if (b) {
                for (auto& s : std::vector(b.ref(a)->statements)) {
                    if (!statement(s, flow, out)) {
                        return false;
                    }
                }
            }
            bodies.emplace_back(b, std::move(out));
            return true;
        }

       public:
        StraightDecode(Arena& a, SideTables& t, StraightDecodes& all)
            : a(a), tables(t), lc{a, t}, all(all) {}

        bool rewrite(Node<Format> f, Node<Function> decode) {
            std::vector<Node<Statement>> rest;
            for (auto& s : f.ref(a)->body.ref(a)->statements) {
                if (auto field = s.as_any<Field>()) {
                    auto args = field_args(a, field);
                    auto t = strip_wrappers(a, field.ref(a)->type);
                    if (name_of(a, field).empty() || args.named || args.positional || !same_type(t, t)) {
                        return false;
                    }
                    own.insert(field.id());
                }
                else if (s.as_any<Function>() || s.as_any<Metadata>()) {
                    rest.push_back(s);
                }
                else {
                    return false;
                }
            }
            if (own.empty() || lowering::word_format(lc, f)) {
                return false;
            }
            std::set<std::string_view> names;
            for (auto& s : f.ref(a)->body.ref(a)->statements) {
                if (auto field = s.as_any<Field>()) {
                    names.insert(name_of(a, field));
                }
            }
            Flow flow;
            if (!body(decode.ref(a)->body, flow) || (!flow.dead && flow.set.size() != own.size())) {
                return false;
            }
            for (auto& [def, field] : made.variables) {
                if (names.contains(name_of(a, field))) {
                    return false;  // .ksy では field と同じ所に並ぶ
                }
            }
            for (auto& [b, statements] : bodies) {
                if (b) {
                    b.ref(a)->statements = std::move(statements);
                }
            }
            auto& list = decode.ref(a)->body.ref(a)->statements;
            rest.insert(rest.end(), list.begin(), list.end());
            f.ref(a)->body.ref(a)->statements = std::move(rest);
            all.formats.insert(f.id());
            all.placed.merge(made.placed);
            all.value.merge(made.value);
            all.variables.merge(made.variables);
            all.gets.merge(made.gets);
            all.helpers.merge(made.helpers);
            return true;
        }
    };
}  // namespace brgen::nast::kaitai
