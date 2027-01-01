/*license*/
#pragma once
// What a function of a format needs of its parameters: the Has_X of each Get_X that it calls for sure,
// with the conditions that lead to the call. It is the precondition of the function, so that the one who
// calls it sees what has to be there. What cannot be said with the values at the start of the function
// (a local variable, a statement that is not known here) is left out: the function then fails where it
// reads, as without a precondition.

namespace CODEGEN_NAMESPACE {

    struct RequirementWalk {
        struct Guard {
            std::string text;  // empty: it cannot be said
            bool self_only = false;
        };
        std::vector<Guard> guards;
        std::vector<Requirement> found;
        bool mutates = false;     // the function changes Self
        bool only_state = false;  // of an encode or a decode: what Self lacks, it finds itself

        void add(const std::string& text, bool self_only, ebm::StatementRef getter = {}) {
            if (only_state && self_only) {
                return;
            }
            std::string all;
            std::vector<std::string> conditions;
            for (auto& guard : guards) {
                if (guard.text.empty() || guard.text == text) {
                    return;
                }
                all += (all.empty() ? "" : " and then ") + guard.text;
                conditions.push_back(guard.text);
                self_only = self_only && guard.self_only;
            }
            // it is said already, for all of these conditions or for more cases
            for (auto& [said, its] : said_already) {
                if (said == text && std::ranges::all_of(its, [&](auto& c) { return std::ranges::find(conditions, c) != conditions.end(); })) {
                    return;
                }
            }
            said_already.emplace_back(text, std::move(conditions));
            found.push_back({all.empty() ? text : std::format("(if {} then {})", guards.size() == 1 ? no_paren(all) : all, no_paren(text)), self_only, self_only ? getter : ebm::StatementRef{}});
        }

       private:
        std::vector<std::pair<std::string, std::vector<std::string>>> said_already;
    };

    enum class EntryValue {
        no,         // not a value at the start of the function
        parameter,  // made of the parameters
        self,       // made of Self only
    };

    EntryValue entry_value(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return EntryValue::no;
        }
        const auto& body = expr->body;
        auto both = [&](std::initializer_list<const ebm::ExpressionRef*> parts) {
            auto r = EntryValue::self;
            for (auto part : parts) {
                r = part ? std::min(r, entry_value(ctx, *part)) : EntryValue::no;
            }
            return r;
        };
        switch (body.kind) {
            case ebm::ExpressionKind::LITERAL_INT:
            case ebm::ExpressionKind::LITERAL_INT64:
            case ebm::ExpressionKind::LITERAL_BOOL:
            case ebm::ExpressionKind::LITERAL_CHAR:
            case ebm::ExpressionKind::ENUM_MEMBER:
                return EntryValue::self;
            case ebm::ExpressionKind::SELF:
                return ctx.config().fn.self_at_start ? EntryValue::self : EntryValue::no;
            case ebm::ExpressionKind::IDENTIFIER: {
                auto param = ctx.template get_field<"param_decl">(from_weak(*body.id()));
                if (param && (param->is_state_variable() || param->is_runtime_state())) {
                    return ctx.config().fn.state_at_start && param->is_state_variable() ? EntryValue::parameter : EntryValue::no;
                }
                return param && !param->is_mutated() ? EntryValue::parameter : EntryValue::no;
            }
            case ebm::ExpressionKind::BINARY_OP:
                return both({body.left(), body.right()});
            case ebm::ExpressionKind::UNARY_OP:
                return both({body.operand()});
            case ebm::ExpressionKind::TYPE_CAST:
                return both({body.type_cast_desc()->cast_call() ? &body.type_cast_desc()->cast_call()->id : &body.type_cast_desc()->source_expr});
            case ebm::ExpressionKind::CONDITIONAL:
                return both({body.condition(), body.then(), body.else_()});
            case ebm::ExpressionKind::IS_PRESENT:
                return both({body.target_expr()});
            case ebm::ExpressionKind::AVAILABLE:
                return both({body.lowered_expr() ? &body.lowered_expr()->id : nullptr});
            case ebm::ExpressionKind::CALL: {
                // a function of a format that only gives a value
                auto call = body.call_desc();
                auto base = ctx.template get_field<"body.base">(call->callee);
                auto function = ctx.template get_field<"member.body.id.func_decl">(call->callee);
                if (!base || !function || is_nil(function->return_type) || function->attribute.is_mutable() || function->attribute.can_fail()) {
                    return EntryValue::no;
                }
                auto r = both({base});
                for (auto& arg : call->arguments.container) {
                    r = std::min(r, entry_value(ctx, arg));
                }
                return ctx.config().fn.self_plain && r == EntryValue::self ? EntryValue::no : r;
            }
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                auto member = ctx.template get_field<"member.body.id">(ref);
                if (!member) {
                    return EntryValue::no;
                }
                auto decl = ctx.get(from_weak(*member));
                if (!decl) {
                    return EntryValue::no;
                }
                if (auto field = decl->body.field_decl()) {
                    if (field->is_state_variable()) {
                        return ctx.config().fn.state_at_start ? EntryValue::parameter : EntryValue::no;
                    }
                    return both({body.base()});
                }
                if (ctx.config().fn.self_plain && both({body.base()}) == EntryValue::self) {
                    return EntryValue::no;
                }
                if (auto property = decl->body.property_decl()) {
                    auto getter = ctx.template get_field<"func_decl">(property->getter_function.id);
                    if (!getter || !getter->params.container.empty() || is_inner_anon_property(*property)) {
                        return EntryValue::no;
                    }
                    return both({body.base()});
                }
                if (auto function = decl->body.func_decl()) {
                    return is_getter_func(function->kind) && function->params.container.empty() ? both({body.base()}) : EntryValue::no;
                }
                return EntryValue::no;
            }
            default:
                return EntryValue::no;
        }
    }

    // The text of an expression; empty if it needs statements of its own, or is not of SPARK
    ebmgen::expected<std::string> entry_text(auto&& ctx, auto&& visit) {
        auto add = ctx.add_writer();
        ctx.config().fn.scopes.emplace_back();
        auto visited = visit();
        const bool declares = !ctx.config().fn.scopes.back().empty();
        ctx.config().fn.scopes.pop_back();
        MAYBE(text, std::move(visited));
        MAYBE(before, ctx.get_writer());
        if (declares || !before.get().empty() || text.find(".Ref (") != std::string::npos) {
            return std::string();
        }
        return text;
    }

    ebmgen::expected<RequirementWalk::Guard> guard_of(auto&& ctx, ebm::ExpressionRef cond, bool holds) {
        const auto value = entry_value(ctx, cond);
        if (value == EntryValue::no) {
            return RequirementWalk::Guard{};
        }
        MAYBE(text, entry_text(ctx, [&]() -> ebmgen::expected<std::string> {
                  MAYBE(r, ctx.visit(cond));
                  return r.to_string();
              }));
        if (!text.empty() && !holds) {
            text = "(not " + text + ")";
        }
        return RequirementWalk::Guard{text, value == EntryValue::self};
    }

    // `Self` of the text of a requirement is another value for the one who calls
    inline std::string with_self(const std::string& text, const std::string& self) {
        std::string r;
        auto part_of_name = [&](size_t i) {
            return i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_' || text[i] == '.');
        };
        for (size_t i = 0; i < text.size();) {
            if (text.compare(i, 4, "Self") == 0 && (i == 0 || !part_of_name(i - 1)) && (!part_of_name(i + 4) || text[i + 4] == '.')) {
                r += self;
                i += 4;
                continue;
            }
            r += text[i++];
        }
        return r;
    }

    ebmgen::expected<const std::vector<Requirement>*> requirements_of(auto&& ctx, ebm::StatementRef function);

    ebmgen::expected<void> walk_expression(auto&& ctx, RequirementWalk& walk, ebm::ExpressionRef ref) {
        if (is_nil(ref)) {
            return {};
        }
        MAYBE(expr, ctx.get(ref));
        const auto& body = expr.body;
        auto guarded = [&](ebm::ExpressionRef cond, bool holds, ebm::ExpressionRef then) -> ebmgen::expected<void> {
            MAYBE(guard, guard_of(ctx, cond, holds));
            walk.guards.push_back(guard);
            MAYBE_VOID(walked, walk_expression(ctx, walk, then));
            walk.guards.pop_back();
            return {};
        };
        switch (body.kind) {
            case ebm::ExpressionKind::BINARY_OP: {
                MAYBE_VOID(left, walk_expression(ctx, walk, *body.left()));
                if (*body.bop() == ebm::BinaryOp::logical_and || *body.bop() == ebm::BinaryOp::logical_or) {
                    return guarded(*body.left(), *body.bop() == ebm::BinaryOp::logical_and, *body.right());
                }
                return walk_expression(ctx, walk, *body.right());
            }
            case ebm::ExpressionKind::CONDITIONAL: {
                MAYBE_VOID(condition, walk_expression(ctx, walk, *body.condition()));
                MAYBE_VOID(then, guarded(*body.condition(), true, *body.then()));
                return guarded(*body.condition(), false, *body.else_());
            }
            case ebm::ExpressionKind::UNARY_OP:
                return walk_expression(ctx, walk, *body.operand());
            case ebm::ExpressionKind::TYPE_CAST: {
                // by a function of the format it is made of
                if (auto call = body.type_cast_desc()->cast_call()) {
                    return walk_expression(ctx, walk, call->id);
                }
                return walk_expression(ctx, walk, body.type_cast_desc()->source_expr);
            }
            case ebm::ExpressionKind::AS_ARG:
                return walk_expression(ctx, walk, body.as_arg()->target_expr);
            case ebm::ExpressionKind::ARRAY_SIZE:
                return walk_expression(ctx, walk, *body.array_expr());
            case ebm::ExpressionKind::AVAILABLE:
                return body.lowered_expr() ? walk_expression(ctx, walk, body.lowered_expr()->id) : ebmgen::expected<void>{};
            case ebm::ExpressionKind::INDEX_ACCESS: {
                MAYBE_VOID(base, walk_expression(ctx, walk, *body.base()));
                return walk_expression(ctx, walk, *body.index());
            }
            case ebm::ExpressionKind::CALL: {
                const auto& call = *body.call_desc();
                MAYBE(callee, ctx.get(call.callee));
                const bool member = callee.body.kind == ebm::ExpressionKind::MEMBER_ACCESS;
                if (member) {
                    MAYBE_VOID(base, walk_expression(ctx, walk, *callee.body.base()));
                }
                for (auto& arg : call.arguments.container) {
                    MAYBE_VOID(walked, walk_expression(ctx, walk, arg));
                }
                MAYBE(id, ctx.template get_field<"body.id">(member ? *callee.body.member() : call.callee));
                MAYBE(needed, requirements_of(ctx, from_weak(id)));
                if (needed->empty()) {
                    return {};
                }
                std::string self = "Self";
                auto value = EntryValue::self;
                if (member) {
                    value = entry_value(ctx, *callee.body.base());
                    if (value == EntryValue::no) {
                        return {};
                    }
                    MAYBE(text, entry_text(ctx, [&]() -> ebmgen::expected<std::string> {
                              MAYBE(r, ctx.visit(*callee.body.base()));
                              return r.to_string();
                          }));
                    if (text.empty()) {
                        return {};
                    }
                    self = text;
                }
                for (auto& n : *needed) {
                    if (n.self_only) {
                        walk.add(with_self(n.text, self), value == EntryValue::self, self == "Self" ? n.getter : ebm::StatementRef{});
                    }
                }
                return {};
            }
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                if (ctx.template get_field<"base.body.id.import_decl">(ref)) {
                    return {};
                }
                MAYBE(id, ctx.template get_field<"member.body.id">(ref));
                MAYBE(member, ctx.get(id));
                ebm::StatementRef getter;
                if (auto property = member.body.property_decl()) {
                    // the Has_ of what is in a branch in a branch is private
                    if (is_inner_anon_property(*property)) {
                        return {};
                    }
                    getter = property->getter_function.id;
                }
                else if (auto function = member.body.func_decl(); function && is_getter_func(function->kind)) {
                    getter = member.id;
                }
                MAYBE_VOID(base, walk_expression(ctx, walk, *body.base()));
                if (is_nil(getter)) {
                    return {};
                }
                MAYBE(function, ctx.template get_field<"func_decl">(getter));
                MAYBE(optional, gives_optional(ctx, function));
                const auto value = entry_value(ctx, *body.base());
                if (!optional || value == EntryValue::no) {
                    return {};
                }
                if (walk.only_state && value == EntryValue::self) {
                    return {};
                }
                for (auto& param : function.params.container) {
                    if (!ctx.config().fn.state.contains(raw_name(ctx, param))) {
                        return {};
                    }
                }
                MAYBE(has, entry_text(ctx, [&] { return getter_call(ctx, getter, *body.base(), false, true); }));
                if (!has.empty()) {
                    walk.add(has, value == EntryValue::self && function.params.container.empty(), ctx.is(ebm::ExpressionKind::SELF, *body.base()) ? getter : ebm::StatementRef{});
                }
                return {};
            }
            default:
                return {};
        }
    }

    // Is the value a call that gets a state variable? It can change it.
    bool passes_state(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return false;
        }
        auto call = expr->body.call_desc();
        return call && std::ranges::any_of(call->arguments.container, [&](ebm::ExpressionRef arg) {
                   if (auto as_arg = ctx.template get_field<"as_arg">(arg)) {
                       arg = as_arg->target_expr;
                   }
                   auto param = ctx.template get_field<"body.id.param_decl">(arg);
                   return param && (param->is_state_variable() || param->is_runtime_state());
               });
    }

    // Is the place a state variable, or a part of one?
    bool place_in_state(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return true;
        }
        switch (expr->body.kind) {
            case ebm::ExpressionKind::SELF:
                return false;
            case ebm::ExpressionKind::IDENTIFIER:
                return bool(ctx.template get_field<"body.id.param_decl">(ref));
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                auto field = ctx.template get_field<"member.body.id.field_decl">(ref);
                return (field && field->is_state_variable()) || place_in_state(ctx, *expr->body.base());
            }
            case ebm::ExpressionKind::INDEX_ACCESS:
                return place_in_state(ctx, *expr->body.base());
            default:
                return true;
        }
    }

    enum class Leaves {
        never,
        always,
        maybe,
    };

    // Does the statement leave the function? codec: of an encode or a decode, where a failure is not of
    // interest, and what changes a state variable is like a statement that may leave
    Leaves leaves(auto&& ctx, ebm::StatementRef ref, bool codec = false) {
        if (is_nil(ref)) {
            return Leaves::never;
        }
        auto stmt = ctx.get(ref);
        if (!stmt) {
            return Leaves::maybe;
        }
        const auto& body = stmt->body;
        if (codec) {
            auto keeps = [](bool changes) {
                return changes ? Leaves::maybe : Leaves::never;
            };
            auto io = [&](const ebm::IOData& data) {
                auto lowered = data.lowered_statement();
                return lowered ? leaves(ctx, lowered->io_statement.id, true) : Leaves::never;
            };
            switch (body.kind) {
                case ebm::StatementKind::ERROR_RETURN:
                case ebm::StatementKind::ERROR_REPORT:
                case ebm::StatementKind::ASSERT:
                case ebm::StatementKind::LENGTH_CHECK:
                case ebm::StatementKind::INIT_CHECK:
                case ebm::StatementKind::RESERVE_DATA:
                    return Leaves::never;
                case ebm::StatementKind::ASSIGNMENT:
                    return keeps(place_in_state(ctx, *body.target()) || passes_state(ctx, *body.value()));
                case ebm::StatementKind::APPEND:
                    return keeps(place_in_state(ctx, *body.target()));
                case ebm::StatementKind::VARIABLE_DECL:
                    return keeps(passes_state(ctx, body.var_decl()->initial_value));
                case ebm::StatementKind::EXPRESSION:
                    return keeps(passes_state(ctx, *body.expression()));
                case ebm::StatementKind::FALLIBLE_CALL:
                    return keeps(passes_state(ctx, body.fallible_call()->call));
                case ebm::StatementKind::READ_DATA:
                    return io(*body.read_data());
                case ebm::StatementKind::WRITE_DATA:
                    return io(*body.write_data());
                case ebm::StatementKind::SUB_BYTE_RANGE:
                    return leaves(ctx, body.sub_byte_range()->io_statement, true);
                case ebm::StatementKind::MATCH_STATEMENT: {
                    const auto lowered = body.match_statement()->lowered_if_statement.id;
                    return is_nil(lowered) ? Leaves::maybe : leaves(ctx, lowered, true);
                }
                default:
                    break;
            }
        }
        switch (body.kind) {
            case ebm::StatementKind::RETURN:
            case ebm::StatementKind::ERROR_RETURN:
            case ebm::StatementKind::ERROR_REPORT:
                return Leaves::always;
            case ebm::StatementKind::ASSIGNMENT:
            case ebm::StatementKind::APPEND:
            case ebm::StatementKind::VARIABLE_DECL:
            case ebm::StatementKind::EXPRESSION:
            case ebm::StatementKind::BREAK:
            case ebm::StatementKind::CONTINUE:
                return Leaves::never;
            case ebm::StatementKind::BLOCK: {
                for (auto& s : stmt->body.block()->container) {
                    if (auto l = leaves(ctx, s, codec); l != Leaves::never) {
                        return l;
                    }
                }
                return Leaves::never;
            }
            case ebm::StatementKind::IF_STATEMENT: {
                const auto then = leaves(ctx, stmt->body.if_statement()->then_block, codec);
                const auto els = leaves(ctx, stmt->body.if_statement()->else_block, codec);
                return then == els ? then : Leaves::maybe;
            }
            case ebm::StatementKind::LOOP_STATEMENT:
                return leaves(ctx, stmt->body.loop()->body, codec) == Leaves::never ? Leaves::never : Leaves::maybe;
            default:
                return Leaves::maybe;
        }
    }

    ebmgen::expected<bool> walk_statement(auto&& ctx, RequirementWalk& walk, ebm::StatementRef ref);

    // The statements that an encode or a decode has in another way than the other functions
    ebmgen::expected<std::optional<bool>> walk_codec_statement(auto&& ctx, RequirementWalk& walk, ebm::StatementRef ref) {
        using Known = std::optional<bool>;
        MAYBE(stmt, ctx.get(ref));
        const auto& body = stmt.body;
        auto io = [&](const ebm::IOData& data) -> ebmgen::expected<Known> {
            if (auto size = data.size.ref()) {
                MAYBE_VOID(walked, walk_expression(ctx, walk, *size));
            }
            if (auto lowered = data.lowered_statement()) {
                MAYBE(known, walk_statement(ctx, walk, lowered->io_statement.id));
                return Known(known);
            }
            return Known(true);
        };
        switch (body.kind) {
            case ebm::StatementKind::ASSERT: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, body.assert_desc()->condition.cond));
                return Known(true);
            }
            case ebm::StatementKind::LENGTH_CHECK: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, body.length_check()->expected_length));
                return Known(true);
            }
            case ebm::StatementKind::READ_DATA:
                return io(*body.read_data());
            case ebm::StatementKind::WRITE_DATA:
                return io(*body.write_data());
            case ebm::StatementKind::SUB_BYTE_RANGE: {
                const auto& range = *body.sub_byte_range();
                for (auto part : {range.offset(), range.length(), range.expression()}) {
                    if (part) {
                        MAYBE_VOID(walked, walk_expression(ctx, walk, *part));
                    }
                }
                MAYBE(known, walk_statement(ctx, walk, range.io_statement));
                return Known(known);
            }
            case ebm::StatementKind::INIT_CHECK:
            case ebm::StatementKind::RESERVE_DATA:
                return Known(true);
            case ebm::StatementKind::FALLIBLE_CALL: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, body.fallible_call()->call));
                return Known(leaves(ctx, ref, true) == Leaves::never);
            }
            case ebm::StatementKind::VARIABLE_DECL: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, body.var_decl()->initial_value));
                return Known(leaves(ctx, ref, true) == Leaves::never);
            }
            case ebm::StatementKind::EXPRESSION: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, *body.expression()));
                return Known(leaves(ctx, ref, true) == Leaves::never);
            }
            case ebm::StatementKind::ASSIGNMENT:
            case ebm::StatementKind::APPEND: {
                MAYBE_VOID(walked, walk_expression(ctx, walk, *body.value()));
                return Known(leaves(ctx, ref, true) == Leaves::never);
            }
            default:
                return Known{};
        }
    }

    // Gives false if nothing is known after the statement. The guards that are added stay for the
    // statements after it: the caller takes them back.
    ebmgen::expected<bool> walk_statement(auto&& ctx, RequirementWalk& walk, ebm::StatementRef ref) {
        if (is_nil(ref)) {
            return true;
        }
        MAYBE(stmt, ctx.get(ref));
        const auto& body = stmt.body;
        auto inside = [&](ebm::StatementRef s) -> ebmgen::expected<void> {
            const auto size = walk.guards.size();
            MAYBE(known, walk_statement(ctx, walk, s));
            walk.guards.resize(size);
            return {};
        };
        if (walk.only_state) {
            MAYBE(known, walk_codec_statement(ctx, walk, ref));
            if (known) {
                return *known;
            }
        }
        switch (body.kind) {
            case ebm::StatementKind::BLOCK: {
                for (auto& s : body.block()->container) {
                    MAYBE(known, walk_statement(ctx, walk, s));
                    if (!known) {
                        return false;
                    }
                }
                return true;
            }
            case ebm::StatementKind::VARIABLE_DECL: {
                MAYBE_VOID(value, walk_expression(ctx, walk, body.var_decl()->initial_value));
                return true;
            }
            case ebm::StatementKind::ASSIGNMENT: {
                MAYBE_VOID(value, walk_expression(ctx, walk, *body.value()));
                return !walk.mutates;
            }
            case ebm::StatementKind::EXPRESSION: {
                MAYBE_VOID(value, walk_expression(ctx, walk, *body.expression()));
                return !walk.mutates;
            }
            case ebm::StatementKind::RETURN: {
                MAYBE_VOID(value, walk_expression(ctx, walk, *body.value()));
                return false;
            }
            case ebm::StatementKind::IF_STATEMENT: {
                const auto& branch = *body.if_statement();
                const auto cond = branch.condition.cond;
                MAYBE_VOID(condition, walk_expression(ctx, walk, cond));
                MAYBE(holds, guard_of(ctx, cond, true));
                MAYBE(holds_not, guard_of(ctx, cond, false));
                walk.guards.push_back(holds);
                MAYBE_VOID(then, inside(branch.then_block));
                walk.guards.back() = holds_not;
                MAYBE_VOID(els, inside(branch.else_block));
                walk.guards.pop_back();
                if (walk.mutates) {
                    return false;
                }
                const auto then_leaves = leaves(ctx, branch.then_block, walk.only_state);
                const auto else_leaves = leaves(ctx, branch.else_block, walk.only_state);
                if (then_leaves == Leaves::never && else_leaves == Leaves::never) {
                    return true;
                }
                if (then_leaves == Leaves::always && else_leaves == Leaves::never) {
                    walk.guards.push_back(holds_not);
                    return true;
                }
                if (then_leaves == Leaves::never && else_leaves == Leaves::always) {
                    walk.guards.push_back(holds);
                    return true;
                }
                return false;
            }
            case ebm::StatementKind::LOOP_STATEMENT: {
                const auto& loop = *body.loop();
                if (!is_nil(loop.next_lowered_loop.id)) {
                    return walk_statement(ctx, walk, loop.next_lowered_loop.id);
                }
                // the condition is looked at once at least; the body perhaps never
                if (auto cond = loop.condition()) {
                    MAYBE_VOID(condition, walk_expression(ctx, walk, cond->cond));
                }
                return !walk.mutates && leaves(ctx, ref, walk.only_state) == Leaves::never;
            }
            case ebm::StatementKind::MATCH_STATEMENT: {
                const auto lowered = body.match_statement()->lowered_if_statement.id;
                if (is_nil(lowered)) {
                    return false;
                }
                return walk_statement(ctx, walk, lowered);
            }
            default:
                return false;
        }
    }

    // Of a function that the .bgn defines in a format; the other functions have none
    ebmgen::expected<const std::vector<Requirement>*> requirements_of(auto&& ctx, ebm::StatementRef function) {
        auto& config = ctx.config();
        const auto key = canonical_id(ctx, function);
        if (auto it = config.requirements.find(key); it != config.requirements.end()) {
            return &it->second;  // of a function that calls itself: what is known up to here is nothing
        }
        config.requirements[key] = {};
        MAYBE(fn, ctx.template get_field<"func_decl">(function));
        if (is_nil(fn.parent_format) || is_nil(fn.body) || is_getter_func(fn.kind) || is_setter_func(fn.kind) ||
            fn.kind == ebm::FunctionKind::ENCODE || fn.kind == ebm::FunctionKind::DECODE || fn.property()) {
            return &config.requirements[key];
        }
        const auto outer = std::exchange(config.fn, FnState{});
        const auto restore = futils::helper::defer([&] { config.fn = outer; });
        config.fn.mode = FnMode::plain;
        config.fn.return_type = fn.return_type;
        std::vector<std::string> copies;
        MAYBE(profile, profile_of(ctx, fn, !is_nil(fn.return_type), copies));
        RequirementWalk walk;
        walk.mutates = fn.attribute.is_mutable();
        MAYBE(known, walk_statement(ctx, walk, fn.body));
        return &(config.requirements[key] = std::move(walk.found));
    }

    // What the function that is being written (its parameters have their names) reads for sure, as one
    // condition; empty if there is nothing. Has_X and Set_X say that there is no x without it; an encode
    // or a decode fails without what it needs of a state variable.
    ebmgen::expected<std::string> needs_of_body(auto&& ctx, const ebm::FunctionDecl& fn, FnMode mode) {
        auto& config = ctx.config();
        const auto outer = config.fn;  // what is visited here takes no names from the body
        const auto restore = futils::helper::defer([&] { config.fn = outer; });
        RequirementWalk walk;
        config.fn.state_at_start = true;
        if (mode == FnMode::codec) {
            walk.only_state = true;
            config.fn.self_at_start = fn.kind == ebm::FunctionKind::ENCODE;
            config.fn.self_plain = true;
        }
        else {
            walk.mutates = mode == FnMode::setter;
        }
        MAYBE(known, walk_statement(ctx, walk, fn.body));
        std::string all;
        for (auto& need : walk.found) {
            all += (all.empty() ? "" : " and then ") + need.text;
        }
        return all;
    }

}  // namespace CODEGEN_NAMESPACE
