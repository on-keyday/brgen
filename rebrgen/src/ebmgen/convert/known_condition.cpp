/*license*/
#include "../converter.hpp"
#include "float.hpp"
#include "helper.hpp"
#include <core/ast/tool/constant.h>
#include <core/ast/tool/eval.h>
#include <core/ast/tool/ident.h>
#include <core/ast/traverse.h>
#include <functional>
#include <optional>
#include <set>
#include <vector>

// Which reads and divisions in the body of a function cannot go wrong, see ADR 0057.
//
// A function that reads an element that is not there, reads a member of a union that the data does not
// have, or divides by 0 can fail, and its declaration says so in many languages. So a function is marked
// only where the check is needed: this goes through the body in the order of evaluation, keeps the
// conditions that hold at each place (the condition of the `if` around it, that of a loop, an assert
// in front of it), and notes the nodes that they make safe. What is not understood is not safe.
namespace ebmgen {

    namespace {
        using Expr = std::shared_ptr<ast::Expr>;
        using Node = std::shared_ptr<ast::Node>;
        using Op = ast::BinaryOp;
        using Int = __int128;

        struct Fact {
            // left op right, or `left` is `value` if there is no right
            Expr left;
            Expr right;
            Op op = Op::equal;
            bool value = true;
            bool alive = true;
        };

        struct Bounds {
            Int low;
            Int high;
        };

        std::shared_ptr<ast::Ident> definition_of(const std::shared_ptr<ast::Ident>& ident) {
            auto base = ast::tool::lookup_base(ident);
            return base ? base->first : nullptr;
        }

        std::optional<Int> constant(Expr e) {
            e = strip_paren(e);
            if (!e) {
                return std::nullopt;
            }
            if (auto value = ast::tool::plain_constant(e)) {
                return *value;
            }
            if (auto cast = ast::as<ast::Cast>(e); cast && cast->arguments.size() == 1) {
                auto to = ast::as<ast::IntType>(cast->expr_type);
                auto value = constant(cast->arguments[0]);
                if (to && to->bit_size && *to->bit_size <= 64 && value && *value >= 0 && *value < (Int(1) << (*to->bit_size - to->is_signed))) {
                    return value;
                }
                return std::nullopt;
            }
            std::shared_ptr<ast::Ident> name;
            if (ast::as<ast::Ident>(e)) {
                name = ast::cast_to<ast::Ident>(e);
            }
            else if (auto member = ast::as<ast::MemberAccess>(e)) {
                name = member->member;
            }
            if (name) {
                auto definition = definition_of(name);
                auto member = definition ? ast::as<ast::EnumMember>(definition->base.lock()) : nullptr;
                return member && member->value ? constant(member->value) : std::nullopt;
            }
            ast::tool::Evaluator evaluator;
            evaluator.ident_mode = ast::tool::EvalIdentMode::resolve_ident;
            auto value = evaluator.eval(e);
            if (!value || value->type() != ast::tool::EResultType::integer || value->get<ast::tool::EResultType::integer>() < 0) {
                return std::nullopt;
            }
            return Int(value->get<ast::tool::EResultType::integer>());
        }

        // the same value if nothing is changed between the two
        bool same(Expr a, Expr b) {
            a = strip_paren(a);
            b = strip_paren(b);
            if (!a || !b) {
                return false;
            }
            if (auto x = constant(a)) {
                auto y = constant(b);
                return y && *x == *y;
            }
            if (a->node_type != b->node_type) {
                return false;
            }
            auto same_list = [](auto& x, auto& y) {
                if (x.size() != y.size()) {
                    return false;
                }
                for (size_t i = 0; i < x.size(); i++) {
                    if (!same(x[i], y[i])) {
                        return false;
                    }
                }
                return true;
            };
            if (ast::as<ast::Ident>(a)) {
                auto x = definition_of(ast::cast_to<ast::Ident>(a));
                return x && x == definition_of(ast::cast_to<ast::Ident>(b));
            }
            if (auto x = ast::as<ast::MemberAccess>(a)) {
                auto y = ast::as<ast::MemberAccess>(b);
                return x->member && y->member && x->member->ident == y->member->ident && same(x->target, y->target);
            }
            if (auto x = ast::as<ast::Index>(a)) {
                auto y = ast::as<ast::Index>(b);
                return same(x->expr, y->expr) && same(x->index, y->index);
            }
            if (auto x = ast::as<ast::Binary>(a)) {
                auto y = ast::as<ast::Binary>(b);
                return x->op == y->op && same(x->left, y->left) && same(x->right, y->right);
            }
            if (auto x = ast::as<ast::Unary>(a)) {
                auto y = ast::as<ast::Unary>(b);
                return x->op == y->op && same(x->expr, y->expr);
            }
            if (auto x = ast::as<ast::Cast>(a)) {
                auto y = ast::as<ast::Cast>(b);
                auto from = ast::as<ast::IntType>(x->expr_type);
                auto to = ast::as<ast::IntType>(y->expr_type);
                if (from && to) {
                    return from->bit_size == to->bit_size && from->is_signed == to->is_signed && same_list(x->arguments, y->arguments);
                }
                auto bytes = ast::as<ast::ArrayType>(x->expr_type);
                auto other = ast::as<ast::ArrayType>(y->expr_type);
                auto element = bytes ? ast::as<ast::IntType>(bytes->element_type) : nullptr;
                auto other_element = other ? ast::as<ast::IntType>(other->element_type) : nullptr;
                return element && other_element && !bytes->length && !other->length && element->bit_size == 8 && other_element->bit_size == 8 &&
                       same_list(x->arguments, y->arguments);
            }
            if (auto x = ast::as<ast::Call>(a)) {
                auto y = ast::as<ast::Call>(b);
                auto fn = called_function(x->callee);
                if (!fn || fn != called_function(y->callee) || !same_list(x->arguments, y->arguments)) {
                    return false;
                }
                auto object = ast::as<ast::MemberAccess>(strip_paren(x->callee));
                auto other = ast::as<ast::MemberAccess>(strip_paren(y->callee));
                return bool(object) == bool(other) && (!object || same(object->target, other->target));
            }
            return false;
        }

        // `base.length`
        bool is_length_of(const Expr& e, const Expr& base) {
            auto member = ast::as<ast::MemberAccess>(strip_paren(e));
            return member && member->member && member->member->ident == "length" && same(member->target, base);
        }

        // 8, 16, 32 or 64: what an integer of this size is calculated in
        size_t width_of(size_t bits) {
            return bits <= 8 ? 8 : bits <= 16 ? 16
                               : bits <= 32   ? 32
                                              : 64;
        }

        // Whether the value fits in its declared type: that of a field, of an element and of a cast does.
        // The sum of two u4 is a u4 for the .bgn and can be 20, and so can a variable or an argument that
        // holds it: these are only known to fit in the width.
        bool fits_declared_type(const Expr& e) {
            if (ast::as<ast::Cast>(e) || ast::as<ast::Index>(e)) {
                return true;
            }
            auto member = ast::as<ast::MemberAccess>(e);
            auto ident = member ? member->member : ast::as<ast::Ident>(e) ? ast::cast_to<ast::Ident>(e)
                                                                          : nullptr;
            auto definition = ident ? definition_of(ident) : nullptr;
            auto field = definition ? ast::as<ast::Field>(definition->base.lock()) : nullptr;
            return field && !field->is_state_variable && ast::as<ast::Format>(field->belong.lock());
        }

        std::optional<Bounds> bounds_of_type(const Expr& e) {
            auto type = e->expr_type;
            if (auto ident = ast::as<ast::IdentType>(type)) {
                type = ident->base.lock();
            }
            if (auto enum_ = ast::as<ast::EnumType>(type)) {
                auto declaration = enum_->base.lock();
                type = declaration ? declaration->base_type : nullptr;
            }
            auto int_type = ast::as<ast::IntType>(type);
            if (!int_type || !int_type->bit_size || *int_type->bit_size == 0 || *int_type->bit_size > 64) {
                return std::nullopt;
            }
            const auto bits = fits_declared_type(strip_paren(e)) ? *int_type->bit_size : width_of(*int_type->bit_size);
            if (int_type->is_signed) {
                return Bounds{-(Int(1) << (bits - 1)), (Int(1) << (bits - 1)) - 1};
            }
            return Bounds{0, (Int(1) << bits) - 1};
        }

        // x of `u64(x)` if the cast does not change the value
        Expr without_widening(Expr e) {
            for (;;) {
                e = strip_paren(e);
                auto cast = ast::as<ast::Cast>(e);
                if (!cast || cast->arguments.size() != 1) {
                    return e;
                }
                auto to = bounds_of_type(e);
                auto from = ast::as<ast::IntType>(cast->expr_type) ? bounds_of_type(cast->arguments[0]) : std::nullopt;
                if (!to || !from || from->low < to->low || from->high > to->high) {
                    return e;
                }
                e = cast->arguments[0];
            }
        }

        // base + offset, or only the offset
        struct Linear {
            Expr base;
            Int offset = 0;
        };

        Linear linear(Expr e) {
            e = without_widening(e);
            if (auto value = constant(e)) {
                return {nullptr, *value};
            }
            if (auto binary = ast::as<ast::Binary>(e); binary && (binary->op == Op::add || binary->op == Op::sub)) {
                auto right = constant(binary->right);
                if (right) {
                    auto left = linear(binary->left);
                    left.offset += binary->op == Op::add ? *right : -*right;
                    return left;
                }
                if (auto left = binary->op == Op::add ? constant(binary->left) : std::nullopt) {
                    auto sum = linear(binary->right);
                    sum.offset += *left;
                    return sum;
                }
            }
            return {e, 0};
        }

        // The condition of a field of `object` names the fields of its own format: `flag` is `object.flag`
        // where the object is used. nullptr if there is something else in it.
        Expr rebased(Expr e, const Expr& object) {
            e = strip_paren(e);
            if (!e || constant(e) || ast::as<ast::BoolLiteral>(e) || ast::is_any_range(e)) {
                return e;
            }
            if (ast::as<ast::Ident>(e)) {
                auto name = ast::cast_to<ast::Ident>(e);
                auto definition = definition_of(name);
                if (!definition || !ast::as<ast::Field>(definition->base.lock())) {
                    return nullptr;
                }
                auto member = std::make_shared<ast::MemberAccess>();
                member->loc = e->loc;
                member->target = object;
                member->member = name;
                member->expr_type = e->expr_type;
                return member;
            }
            if (auto x = ast::as<ast::MemberAccess>(e)) {
                auto target = rebased(x->target, object);
                if (!target) {
                    return nullptr;
                }
                auto member = std::make_shared<ast::MemberAccess>(*x);
                member->target = target;
                return member;
            }
            if (auto x = ast::as<ast::Binary>(e)) {
                auto left = rebased(x->left, object);
                auto right = rebased(x->right, object);
                if (!left || !right) {
                    return nullptr;
                }
                auto binary = std::make_shared<ast::Binary>(*x);
                binary->left = left;
                binary->right = right;
                return binary;
            }
            if (auto x = ast::as<ast::Unary>(e)) {
                auto operand = rebased(x->expr, object);
                if (!operand) {
                    return nullptr;
                }
                auto unary = std::make_shared<ast::Unary>(*x);
                unary->expr = operand;
                return unary;
            }
            return nullptr;
        }

        std::optional<Op> negated(Op op) {
            switch (op) {
                case Op::equal:
                    return Op::not_equal;
                case Op::not_equal:
                    return Op::equal;
                case Op::less:
                    return Op::grater_or_eq;
                case Op::less_or_eq:
                    return Op::grater;
                case Op::grater:
                    return Op::less_or_eq;
                case Op::grater_or_eq:
                    return Op::less;
                default:
                    return std::nullopt;
            }
        }

        // Whether `a < b` is true where `a >= b` is false: not if one of them can be a NaN, and not if the
        // type is not known here (a parameter of a generic format can be a float).
        bool has_order(const Expr& e) {
            auto type = e->expr_type;
            if (auto ident = ast::as<ast::IdentType>(type)) {
                type = ident->base.lock();
            }
            return ast::as<ast::IntType>(type) || ast::as<ast::IntLiteralType>(type) || ast::as<ast::EnumType>(type);
        }

        Op mirrored(Op op) {
            switch (op) {
                case Op::less:
                    return Op::grater;
                case Op::less_or_eq:
                    return Op::grater_or_eq;
                case Op::grater:
                    return Op::less;
                case Op::grater_or_eq:
                    return Op::less_or_eq;
                default:
                    return op;
            }
        }

        struct FunctionBody {
            ConverterContext& ctx;
            std::vector<Fact> facts;

            // ---- what is known

            // Everything that `e` names stays as it is until an assignment: not the stream
            bool is_stable(const Expr& e) {
                if (auto available = ast::as<ast::Available>(e)) {
                    return is_stable(available->target);  // it is a call of a name without a definition
                }
                if (!e || may_read_stream(e) || has_changing_call(ctx, e)) {
                    return false;
                }
                bool stable = true;
                std::set<const ast::Node*> visited;
                std::function<void(const Node&)> walk = [&](const Node& n) {
                    if (!stable || !n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                        return;
                    }
                    if (ast::as<ast::SpecialLiteral>(n)) {
                        stable = false;
                        return;
                    }
                    ast::traverse(n, walk);
                };
                walk(e);
                return stable;
            }

            void add(const Expr& left, Op op, const Expr& right) {
                if (is_stable(left) && is_stable(right)) {
                    facts.push_back({.left = left, .right = right, .op = op});
                }
            }

            void assume(Expr cond, bool when) {
                cond = strip_paren(cond);
                if (!cond) {
                    return;
                }
                if (auto unary = ast::as<ast::Unary>(cond); unary && unary->op == ast::UnaryOp::not_) {
                    return assume(unary->expr, !when);
                }
                if (auto binary = ast::as<ast::Binary>(cond)) {
                    if (binary->op == (when ? Op::logical_and : Op::logical_or)) {
                        assume(binary->left, when);
                        assume(binary->right, when);
                        return;
                    }
                    if (auto other = negated(binary->op)) {
                        const auto op = when ? binary->op : *other;
                        for (auto [value, literal] : {std::pair{binary->left, binary->right}, std::pair{binary->right, binary->left}}) {
                            if (auto truth = ast::as<ast::BoolLiteral>(strip_paren(literal))) {
                                return assume(value, truth->value == (op == Op::equal));
                            }
                        }
                        if (auto range = ast::as<ast::Range>(strip_paren(binary->right))) {
                            return op == Op::equal ? assume_in_range(binary->left, range) : void();
                        }
                        if (ast::as<ast::Range>(strip_paren(binary->left))) {
                            return;
                        }
                        const bool keeps = when || binary->op == Op::equal || binary->op == Op::not_equal || (has_order(binary->left) && has_order(binary->right));
                        if (keeps) {
                            add(binary->left, op, binary->right);
                        }
                        else if (is_stable(cond)) {
                            facts.push_back({.left = cond, .value = false});
                        }
                        return;
                    }
                }
                if (is_stable(cond)) {
                    facts.push_back({.left = cond, .value = when});
                }
            }

            void assume_in_range(const Expr& value, const ast::Range* range) {
                if (range->start) {
                    add(value, Op::grater_or_eq, range->start);
                }
                if (range->end) {
                    add(value, range->op == Op::range_inclusive ? Op::less_or_eq : Op::less, range->end);
                }
            }

            // `target` is matched by the pattern of a branch, or `pattern` is true if there is no target
            void assume_match(const Expr& target, Expr pattern, bool when) {
                pattern = strip_paren(pattern);
                if (ast::is_any_range(pattern)) {
                    return;
                }
                if (auto any = ast::as<ast::OrCond>(pattern)) {
                    for (auto& one : any->conds) {
                        if (!when || any->conds.size() == 1) {
                            assume_match(target, one, when);
                        }
                    }
                    return;
                }
                if (!target) {
                    return assume(pattern, when);
                }
                if (auto range = ast::as<ast::Range>(pattern)) {
                    return when ? assume_in_range(target, range) : void();
                }
                if (auto truth = ast::as<ast::BoolLiteral>(pattern)) {
                    return assume(target, truth->value == when);
                }
                add(target, when ? Op::equal : Op::not_equal, pattern);
            }

            // ---- what is no longer known

            // What a branch changes is still known in the next branch. After them, only what no branch
            // that goes on has changed.
            struct Branches {
                std::vector<Fact>& facts;
                std::vector<bool> before;
                std::vector<bool> after;

                explicit Branches(std::vector<Fact>& facts)
                    : facts(facts), before(get()), after(before) {}

                std::vector<bool> get() const {
                    std::vector<bool> alive;
                    for (auto& fact : facts) {
                        alive.push_back(fact.alive);
                    }
                    return alive;
                }

                void set(const std::vector<bool>& alive) {
                    for (size_t i = 0; i < alive.size() && i < facts.size(); i++) {
                        facts[i].alive = alive[i];
                    }
                }

                // the facts of the branch itself are gone
                void end_branch(bool goes_on) {
                    for (size_t i = 0; goes_on && i < after.size(); i++) {
                        after[i] = after[i] && facts[i].alive;
                    }
                    set(before);
                }
            };

            void forget_if(auto&& mentions) {
                for (auto& fact : facts) {
                    if (!fact.alive) {
                        continue;
                    }
                    std::set<const ast::Node*> visited;
                    std::function<void(const Node&)> walk = [&](const Node& n) {
                        if (!fact.alive || !n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                            return;
                        }
                        if (mentions(n)) {
                            fact.alive = false;
                            return;
                        }
                        ast::traverse(n, walk);
                    };
                    walk(fact.left);
                    walk(fact.right);
                }
            }

            static Node defined_by(const Node& n) {
                auto ident = ast::as<ast::Ident>(n) ? definition_of(ast::cast_to<ast::Ident>(n)) : nullptr;
                return ident ? ident->base.lock() : nullptr;
            }

            bool is_variable(const Node& definition) {
                return ast::as<ast::Binary>(definition) || ctx.state().is_function_parameter(definition.get());
            }

            // the facts stay in the list: the scopes count them
            void forget_all() {
                for (auto& fact : facts) {
                    fact.alive = false;
                }
            }

            void forget_object() {
                // a call and an element of an array can depend on anything
                forget_if([&](const Node& n) {
                    return ast::as<ast::Call>(n) || ast::as<ast::Available>(n) || (ast::as<ast::Ident>(n) && !is_variable(defined_by(n)));
                });
            }

            void forget_place(Expr place) {
                place = strip_paren(place);
                while (auto index = ast::as<ast::Index>(place)) {
                    place = strip_paren(index->expr);
                }
                while (auto member = ast::as<ast::MemberAccess>(place)) {
                    place = strip_paren(member->target);
                }
                auto definition = defined_by(place);
                if (!definition) {
                    forget_all();  // what it is cannot be told
                    return;
                }
                if (!is_variable(definition)) {
                    return forget_object();
                }
                forget_if([&](const Node& n) { return defined_by(n) == definition; });
            }

            // what `n` can change, whether it is evaluated or not
            void forget_changes(const Node& n) {
                std::set<const ast::Node*> visited;
                std::function<void(const Node&)> walk = [&](const Node& n) {
                    if (!n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                        return;
                    }
                    if (auto store = ast::as<ast::Binary>(n); store && is_reassignment(store->op) && store->op != Op::in_assign) {
                        forget_place(store->left);
                    }
                    if (is_changing_call(ctx, n)) {
                        forget_all();
                    }
                    ast::traverse(n, walk);
                };
                walk(n);
            }

            // ---- what follows from it

            // The numbers that `e` can be
            std::optional<Bounds> bounds(Expr e) {
                e = without_widening(e);
                if (auto value = constant(e)) {
                    return Bounds{*value, *value};
                }
                auto known = bounds_of_type(e);
                if (!known) {
                    return std::nullopt;
                }
                if (auto binary = ast::as<ast::Binary>(e); binary && known->low == 0) {
                    auto right = constant(binary->right);
                    if (right && *right > 0 && binary->op == Op::mod) {
                        known->high = std::min(known->high, *right - 1);
                    }
                    if (right && *right >= 0 && binary->op == Op::bit_and) {
                        known->high = std::min(known->high, *right);
                    }
                }
                // again, for `x != 0` after `x >= 0`
                for (bool changed = true; changed;) {
                    changed = false;
                    for (auto& fact : facts) {
                        if (!fact.alive || !fact.right) {
                            continue;
                        }
                        for (auto [value, op, limit] : {std::tuple{fact.left, fact.op, fact.right}, std::tuple{fact.right, mirrored(fact.op), fact.left}}) {
                            auto number = constant(limit);
                            if (!number || !same(without_widening(value), e)) {
                                continue;
                            }
                            auto next = *known;
                            switch (op) {
                                case Op::equal:
                                    next = {std::max(next.low, *number), std::min(next.high, *number)};
                                    break;
                                case Op::not_equal:
                                    next = {next.low + (next.low == *number), next.high - (next.high == *number)};
                                    break;
                                case Op::less:
                                    next.high = std::min(next.high, *number - 1);
                                    break;
                                case Op::less_or_eq:
                                    next.high = std::min(next.high, *number);
                                    break;
                                case Op::grater:
                                    next.low = std::max(next.low, *number + 1);
                                    break;
                                case Op::grater_or_eq:
                                    next.low = std::max(next.low, *number);
                                    break;
                                default:
                                    break;
                            }
                            if (next.low > next.high) {
                                return std::nullopt;  // it is not reached, or this is wrong about it
                            }
                            if (next.low != known->low || next.high != known->high) {
                                known = next;
                                changed = true;
                            }
                        }
                    }
                }
                return known;
            }

            // x of `u16(x)`: the cast of an unsigned number is not larger than the number
            static Expr at_least(Expr e) {
                for (;;) {
                    e = without_widening(e);
                    auto cast = ast::as<ast::Cast>(e);
                    auto to = cast && ast::as<ast::IntType>(cast->expr_type) && cast->arguments.size() == 1 ? bounds_of_type(e) : std::nullopt;
                    auto from = to ? bounds_of_type(cast->arguments[0]) : std::nullopt;
                    if (!from || from->low != 0 || to->low != 0) {
                        return e;
                    }
                    e = cast->arguments[0];
                }
            }

            // base + offset < array.length, as numbers that do not wrap
            bool is_below_length(const Expr& base, Int offset, const Expr& array) {
                if (is_length_of(base, array)) {
                    return offset < 0;
                }
                auto type = bounds_of_type(base);
                if (!type) {
                    return false;
                }
                auto check = [&](bool with_offset) {
                    for (auto& fact : facts) {
                        if (!fact.alive || !fact.right) {
                            continue;
                        }
                        for (auto [value, op, limit] : {std::tuple{fact.left, fact.op, fact.right}, std::tuple{fact.right, mirrored(fact.op), fact.left}}) {
                            if (op != Op::less && op != Op::less_or_eq && op != Op::equal) {
                                continue;
                            }
                            auto left = linear(value);
                            auto right = linear(at_least(limit));
                            if (!left.base || !right.base || !same(left.base, base) || !is_length_of(right.base, array)) {
                                continue;
                            }
                            if (right.offset > 0) {
                                continue;
                            }
                            if (right.offset < 0) {
                                auto length = bounds(right.base);
                                if (!length || length->low < -right.offset) {
                                    continue;  // `xs.length - 1` wraps
                                }
                            }
                            if (left.offset < 0) {
                                auto low = bounds(base);
                                if (!low || low->low < -left.offset) {
                                    continue;
                                }
                            }
                            if (left.offset > 0 && !with_offset && left.offset != offset) {
                                continue;  // `i + 2` can wrap, which `i + 1` does not show
                            }
                            // base + left.offset <= length + right.offset - (1 if <)
                            if (offset - left.offset + right.offset - (op == Op::less) <= -1) {
                                return true;
                            }
                        }
                    }
                    return false;
                };
                // A number below the length of an array is far from the largest one
                const bool small = type->high < (Int(1) << 63) ? false : [&] {
                    for (auto& fact : facts) {
                        if (!fact.alive || !fact.right) {
                            continue;
                        }
                        for (auto [value, op, limit] : {std::tuple{fact.left, fact.op, fact.right}, std::tuple{fact.right, mirrored(fact.op), fact.left}}) {
                            auto right = linear(at_least(limit));
                            if ((op == Op::less || op == Op::less_or_eq) && right.base && right.offset == 0 && is_length_of(right.base, array) && same(without_widening(value), base)) {
                                return true;
                            }
                        }
                    }
                    return false;
                }();
                return check(small);
            }

            bool is_inside(const ast::Index* node) {
                auto array = ast::as<ast::ArrayType>(node->expr->expr_type);
                if (!array) {
                    return false;
                }
                auto number = bounds(node->index);
                if (array->length_value && number && number->low >= 0 && number->high < Int(*array->length_value)) {
                    return true;
                }
                auto index = linear(node->index);
                if (!index.base) {
                    // a number: what is known about the length?
                    for (auto& fact : facts) {
                        for (auto& side : {fact.left, fact.right}) {
                            auto length = without_widening(side);
                            if (fact.alive && fact.right && length && is_length_of(length, node->expr)) {
                                auto known = bounds(length);
                                return known && index.offset >= 0 && known->low > index.offset;
                            }
                        }
                    }
                    return false;
                }
                auto base = bounds(index.base);
                if (!base || base->low + index.offset < 0) {
                    return false;
                }
                return is_below_length(index.base, index.offset, node->expr);
            }

            bool is_not_zero(const Expr& e) {
                auto known = bounds(e);
                return known && (known->low > 0 || known->high < 0);
            }

            // Whether `cond` is true, if that can be told
            std::optional<bool> truth(Expr cond) {
                cond = strip_paren(cond);
                if (!cond) {
                    return std::nullopt;
                }
                if (auto literal = ast::as<ast::BoolLiteral>(cond)) {
                    return literal->value;
                }
                if (auto unary = ast::as<ast::Unary>(cond); unary && unary->op == ast::UnaryOp::not_) {
                    auto inner = truth(unary->expr);
                    return inner ? std::optional(!*inner) : std::nullopt;
                }
                if (auto binary = ast::as<ast::Binary>(cond)) {
                    if (binary->op == Op::logical_and || binary->op == Op::logical_or) {
                        const bool decides = binary->op == Op::logical_or;
                        auto left = truth(binary->left);
                        auto right = truth(binary->right);
                        if (left == decides || right == decides) {
                            return decides;
                        }
                        return left && right ? std::optional(!decides) : std::nullopt;
                    }
                    if (negated(binary->op)) {
                        for (auto [value, literal] : {std::pair{binary->left, binary->right}, std::pair{binary->right, binary->left}}) {
                            if (auto expected = ast::as<ast::BoolLiteral>(strip_paren(literal))) {
                                auto got = truth(value);
                                return got ? std::optional((*got == expected->value) == (binary->op == Op::equal)) : std::nullopt;
                            }
                        }
                        if (auto range = ast::as<ast::Range>(strip_paren(binary->right))) {
                            auto inside = in_range(binary->left, range);
                            return inside && binary->op == Op::not_equal ? std::optional(!*inside) : inside;
                        }
                        if (auto known = compare(binary->left, binary->op, binary->right)) {
                            return known;
                        }
                    }
                }
                for (auto& fact : facts) {
                    if (fact.alive && !fact.right && same(fact.left, cond)) {
                        return fact.value;
                    }
                }
                if (auto available = ast::as<ast::Available>(cond); available && !available->expected_type && is_present(available->target)) {
                    return true;
                }
                return std::nullopt;
            }

            std::optional<bool> compare(const Expr& left, Op op, const Expr& right) {
                for (auto& fact : facts) {
                    if (!fact.alive || !fact.right) {
                        continue;
                    }
                    auto known = fact.op;
                    if (same(fact.left, right) && same(fact.right, left)) {
                        known = mirrored(known);
                    }
                    else if (!same(fact.left, left) || !same(fact.right, right)) {
                        continue;
                    }
                    if (known == op) {
                        return true;
                    }
                    if (known == *negated(op)) {
                        return false;
                    }
                }
                auto a = bounds(left);
                auto b = bounds(right);
                if (!a || !b) {
                    return std::nullopt;
                }
                auto decide = [](bool always, bool never) { return always ? std::optional(true) : never ? std::optional(false)
                                                                                                          : std::nullopt; };
                const bool apart = a->high < b->low || b->high < a->low;
                const bool one = a->low == a->high && b->low == b->high && a->low == b->low;
                switch (op) {
                    case Op::equal:
                        return decide(one, apart);
                    case Op::not_equal:
                        return decide(apart, one);
                    case Op::less:
                        return decide(a->high < b->low, a->low >= b->high);
                    case Op::less_or_eq:
                        return decide(a->high <= b->low, a->low > b->high);
                    case Op::grater:
                        return decide(a->low > b->high, a->high <= b->low);
                    case Op::grater_or_eq:
                        return decide(a->low >= b->high, a->high < b->low);
                    default:
                        return std::nullopt;
                }
            }

            std::optional<bool> in_range(const Expr& value, const ast::Range* range) {
                auto above = range->start ? compare(value, Op::grater_or_eq, range->start) : std::optional(true);
                auto below = range->end ? compare(value, range->op == Op::range_inclusive ? Op::less_or_eq : Op::less, range->end) : std::optional(true);
                if (above == false || below == false) {
                    return false;
                }
                return above && below ? std::optional(true) : std::nullopt;
            }

            std::optional<bool> matches(const Expr& target, Expr pattern) {
                pattern = strip_paren(pattern);
                if (ast::is_any_range(pattern)) {
                    return true;
                }
                if (auto any = ast::as<ast::OrCond>(pattern)) {
                    bool all_false = true;
                    for (auto& one : any->conds) {
                        auto got = matches(target, one);
                        if (got == true) {
                            return true;
                        }
                        all_false = all_false && got == false;
                    }
                    return all_false ? std::optional(false) : std::nullopt;
                }
                if (!target) {
                    return truth(pattern);
                }
                if (auto range = ast::as<ast::Range>(pattern)) {
                    return in_range(target, range);
                }
                if (auto expected = ast::as<ast::BoolLiteral>(pattern)) {
                    auto got = truth(target);
                    return got ? std::optional(*got == expected->value) : std::nullopt;
                }
                return compare(target, Op::equal, pattern);
            }

            // Every branch that can be the one of the data has the member, which is one of `object` if
            // that is given
            bool has_member(const ast::UnionType* type, const Expr& object) {
                auto target = type->cond.lock();
                auto seen_target = target && object ? rebased(target, object) : target;
                for (auto& candidate : type->candidates) {
                    auto cond = candidate->cond.lock();
                    if (object) {
                        cond = rebased(cond, object);
                    }
                    auto chosen = cond && (seen_target || !target || ast::is_any_range(cond)) ? matches(seen_target, cond) : std::nullopt;
                    if (chosen == false) {
                        continue;
                    }
                    auto field = ast::as<ast::Field>(candidate->field.lock());
                    if (!field) {
                        return false;
                    }
                    if (auto inner = ast::as<ast::UnionType>(field->field_type); inner && !has_member(inner, object)) {
                        return false;
                    }
                    if (chosen == true) {
                        return true;
                    }
                }
                // one of the branches is taken, and the list has all of them
                auto branches = type->base_type.lock();
                return branches && branches->exhaustive && branches->conds.size() == type->candidates.size();
            }

            bool is_present(const Expr& node) {
                for (auto& fact : facts) {
                    auto available = fact.alive && !fact.right && fact.value ? ast::as<ast::Available>(fact.left) : nullptr;
                    if (available && same(available->target, node)) {
                        return true;
                    }
                }
                auto type = ast::as<ast::UnionType>(node->expr_type);
                auto member = ast::as<ast::MemberAccess>(node);
                return type && has_member(type, member ? member->target : nullptr);
            }

            // ---- the body

            void note(const Node& node, FunctionCheck check, bool safe) {
                ctx.state().set_safe_in_function(node.get(), check, safe);
            }

            void visit_expr(Expr e) {
                e = strip_paren(e);
                if (!e) {
                    return;
                }
                if (ast::as<ast::If>(e) || ast::as<ast::Match>(e)) {
                    visit(e);
                    return;
                }
                if (ast::as<ast::Available>(e)) {
                    return;  // it does not read the member
                }
                if (ast::as<ast::UnionType>(e->expr_type) && (ast::as<ast::Ident>(e) || ast::as<ast::MemberAccess>(e))) {
                    note(e, FunctionCheck::member, is_present(e));
                }
                if (auto binary = ast::as<ast::Binary>(e)) {
                    return visit_binary(binary, e);
                }
                if (auto cond = ast::as<ast::Cond>(e)) {
                    visit_expr(cond->cond);
                    const auto mark = facts.size();
                    assume(cond->cond, true);
                    visit_expr(cond->then);
                    facts.resize(mark);
                    assume(cond->cond, false);
                    visit_expr(cond->els);
                    facts.resize(mark);
                    return;
                }
                if (auto member = ast::as<ast::MemberAccess>(e)) {
                    return visit_expr(member->target);
                }
                if (auto index = ast::as<ast::Index>(e)) {
                    visit_expr(index->expr);
                    visit_expr(index->index);
                    note(e, FunctionCheck::index, is_inside(index));
                    return;
                }
                if (auto cast = ast::as<ast::Cast>(e)) {
                    for (auto& argument : cast->arguments) {
                        visit_expr(argument);
                    }
                    return;
                }
                if (auto call = ast::as<ast::Call>(e)) {
                    visit_expr(call->callee);
                    for (auto& argument : call->arguments) {
                        visit_expr(argument);
                    }
                    if (is_changing_call(ctx, e)) {
                        forget_changes(e);
                    }
                    return;
                }
                ast::traverse(e, [&](auto&& child) {
                    if (child && !ast::as<ast::Type>(child)) {
                        visit(child);
                    }
                });
            }

            void visit_binary(ast::Binary* node, const Expr& e) {
                if (node->op == Op::logical_and || node->op == Op::logical_or) {
                    visit_expr(node->left);
                    const auto mark = facts.size();
                    assume(node->left, node->op == Op::logical_and);
                    visit_expr(node->right);
                    facts.resize(mark);
                    return;
                }
                if (node->op == Op::define_assign || node->op == Op::const_assign) {
                    return visit_expr(node->right);
                }
                visit_expr(node->left);
                visit_expr(node->right);
                if (node->op == Op::div || node->op == Op::mod || node->op == Op::div_assign || node->op == Op::mod_assign) {
                    note(node->right, FunctionCheck::divisor, is_not_zero(node->right));
                    auto dividend = bounds(node->left);
                    auto type = bounds_of_type(e->expr_type ? e : node->left);
                    auto divisor = bounds(node->right);
                    note(e, FunctionCheck::quotient, (dividend && type && dividend->low > type->low) || (divisor && (divisor->low > -1 || divisor->high < -1)));
                }
                if (is_reassignment(node->op)) {
                    forget_place(node->left);
                }
            }

            // false if the place after the node is not reached
            bool visit(const Node& node) {
                if (!node) {
                    return true;
                }
                if (auto block = ast::as<ast::IndentBlock>(node)) {
                    const auto mark = facts.size();
                    bool goes_on = true;
                    for (auto& element : block->elements) {
                        goes_on = visit(element) && goes_on;
                    }
                    facts.resize(mark);
                    return goes_on;
                }
                if (auto scoped = ast::as<ast::ScopedStatement>(node)) {
                    const auto mark = facts.size();
                    const bool goes_on = visit(scoped->statement);
                    facts.resize(mark);
                    return goes_on;
                }
                if (auto if_ = ast::as<ast::If>(node)) {
                    visit_expr(if_->cond);
                    const auto mark = facts.size();
                    Branches branches(facts);
                    assume(if_->cond, true);
                    const bool then_goes_on = visit(if_->then);
                    facts.resize(mark);
                    branches.end_branch(then_goes_on);
                    // after a branch that does not go on, this also holds for what follows
                    assume(if_->cond, false);
                    const bool else_goes_on = visit(if_->els);
                    if (then_goes_on) {
                        facts.resize(mark);
                        branches.end_branch(else_goes_on);
                        branches.set(branches.after);
                    }
                    return then_goes_on || else_goes_on;
                }
                if (auto match = ast::as<ast::Match>(node)) {
                    visit_expr(match->cond);
                    const auto mark = facts.size();
                    bool goes_on = !match->struct_union_type || !match->struct_union_type->exhaustive;
                    Branches branches(facts);
                    for (auto& branch : match->branch) {
                        visit_expr(branch->cond);
                        const auto before = facts.size();
                        assume_match(match->cond, branch->cond, true);
                        const bool branch_goes_on = visit(branch->then);
                        goes_on = branch_goes_on || goes_on;
                        facts.resize(before);
                        branches.end_branch(branch_goes_on);
                        assume_match(match->cond, branch->cond, false);
                    }
                    facts.resize(mark);
                    branches.set(branches.after);
                    return goes_on;
                }
                if (auto loop = ast::as<ast::Loop>(node)) {
                    visit_loop(loop);
                    return true;
                }
                if (auto assert_ = ast::as<ast::Assert>(node)) {
                    visit_expr(assert_->cond);
                    assume(assert_->cond, true);
                    return true;
                }
                if (auto return_ = ast::as<ast::Return>(node)) {
                    visit_expr(return_->expr);
                    return false;
                }
                if (ast::as<ast::Break>(node) || ast::as<ast::Continue>(node)) {
                    return false;
                }
                if (ast::as<ast::ExplicitError>(node)) {
                    return false;
                }
                if (auto yield = ast::as<ast::ImplicitYield>(node)) {
                    visit_expr(yield->expr);
                    return true;
                }
                if (ast::as<ast::Expr>(node)) {
                    visit_expr(ast::cast_to<ast::Expr>(node));
                    return true;
                }
                // not understood
                forget_changes(node);
                return true;
            }

            void visit_loop(const ast::Loop* loop) {
                const auto mark = facts.size();
                auto in = ast::as<ast::Binary>(loop->init);
                if (in && in->op != Op::in_assign) {
                    in = nullptr;
                }
                if (in) {
                    visit_expr(in->right);
                }
                else {
                    visit_expr(loop->init);
                }
                // the second turn comes after the changes of the first
                forget_changes(loop->cond);
                forget_changes(loop->step);
                forget_changes(loop->body);
                if (in) {
                    auto over = strip_paren(in->right);
                    if (auto range = ast::as<ast::Range>(over)) {
                        assume_in_range(in->left, range);
                    }
                    else if (over && ast::as<ast::IntType>(over->expr_type)) {
                        add(in->left, Op::less, over);
                    }
                    // the end is evaluated once, and i is set again for each turn
                    forget_changes(loop->body);
                }
                visit_expr(loop->cond);
                assume(loop->cond, true);
                visit(loop->body);
                facts.resize(mark);
                visit_expr(loop->step);
                facts.resize(mark);
            }
        };
    }  // namespace

    void find_known_conditions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root) {
        std::set<const ast::Node*> seen;
        std::function<void(const Node&)> walk = [&](const Node& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (auto fn = ast::as<ast::Function>(node); fn && fn->body) {
                FunctionBody body{ctx};
                body.visit(fn->body);
            }
            ast::traverse(node, walk);
        };
        walk(root);
    }

}  // namespace ebmgen
