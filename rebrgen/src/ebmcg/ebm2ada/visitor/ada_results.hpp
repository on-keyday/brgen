/*license*/
#pragma once
// What is there after an encode or a decode that succeeded: the Has_X that the functions of the .bgn
// need of a format. It is the postcondition of Encode and Decode, so that a proof that calls such a
// function after them knows its precondition. It is checked at run time with assertions on, so it is said
// only where the body shows it: what cannot be seen here is left out.

namespace CODEGEN_NAMESPACE {

    // The fields that a call or a getter goes through (in a.b.f (), a and b), and the getter. The results of the other
    // fields are of no use, and cost time in every proof.
    const std::unordered_set<std::uint64_t>& looked_into_fields(auto&& ctx) {
        auto& known = ctx.config().looked_into;
        if (known) {
            return *known;
        }
        known.emplace();
        auto through = [&](ebm::ExpressionRef ref) {
            for (auto expr = ctx.get(ref); expr && expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS; expr = ctx.get(*expr->body.base())) {
                if (auto id = ctx.template get_field<"member.body.id">(expr->id)) {
                    known->insert(canonical_id(ctx, from_weak(*id)));
                }
            }
        };
        for (auto& expr : ctx.module().module().expressions) {
            if (expr.body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
                continue;
            }
            auto id = ctx.template get_field<"member.body.id">(expr.id);
            auto member = id ? ctx.get(from_weak(*id)) : decltype(ctx.get(ebm::StatementRef{})){};
            if (member && (member->body.func_decl() || member->body.property_decl())) {
                through(*expr.body.base());
                auto property = member->body.property_decl();
                if (property && !ctx.is(ebm::ExpressionKind::SELF, *expr.body.base())) {
                    known->insert(canonical_id(ctx, property->getter_function.id));
                }
            }
        }
        return *known;
    }

    // The statements of a body one after the other, up to the return
    void flatten_body(auto&& ctx, ebm::StatementRef ref, std::vector<ebm::StatementRef>& out) {
        auto stmt = ctx.get(ref);
        if (!stmt) {
            return;
        }
        if (auto block = stmt->body.block(); block && stmt->body.kind == ebm::StatementKind::BLOCK) {
            for (auto& s : block->container) {
                flatten_body(ctx, s, out);
            }
            return;
        }
        if (auto match = stmt->body.match_statement(); match && !is_nil(match->lowered_if_statement.id)) {
            return flatten_body(ctx, match->lowered_if_statement.id, out);
        }
        out.push_back(ref);
    }

    // The field or the property of Self that the place is, or is a part of; nil if it is not of Self
    ebm::StatementRef member_of_self(auto&& ctx, ebm::ExpressionRef ref, bool itself = false) {
        for (auto expr = ctx.get(ref); expr; expr = ctx.get(*expr->body.base())) {
            if (expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                if (ctx.is(ebm::ExpressionKind::SELF, *expr->body.base())) {
                    auto id = ctx.template get_field<"member.body.id">(expr->id);
                    return id ? from_weak(*id) : ebm::StatementRef{};
                }
            }
            else if (expr->body.kind != ebm::ExpressionKind::INDEX_ACCESS) {
                break;
            }
            if (itself) {
                break;
            }
        }
        return {};
    }

    // Does the statement return before the end, or can what it writes not be seen? written: the members
    // of Self that it writes
    bool hides_something(auto&& ctx, ebm::StatementRef ref, std::unordered_set<std::uint64_t>& written) {
        if (is_nil(ref)) {
            return false;
        }
        auto stmt = ctx.get(ref);
        if (!stmt) {
            return true;
        }
        const auto& body = stmt->body;
        auto writes = [&](ebm::ExpressionRef target) {
            const auto member = member_of_self(ctx, target);
            if (!is_nil(member)) {
                written.insert(canonical_id(ctx, member));
                return false;
            }
            // a variable or another parameter is not a part of Self
            auto place = ctx.get(target);
            while (place && (place->body.kind == ebm::ExpressionKind::MEMBER_ACCESS || place->body.kind == ebm::ExpressionKind::INDEX_ACCESS)) {
                place = ctx.get(*place->body.base());
            }
            return !place || place->body.kind != ebm::ExpressionKind::IDENTIFIER;
        };
        auto inside = [&](ebm::StatementRef s) {
            return hides_something(ctx, s, written);
        };
        switch (body.kind) {
            case ebm::StatementKind::BLOCK:
                return std::ranges::any_of(body.block()->container, inside);
            case ebm::StatementKind::IF_STATEMENT:
                return inside(body.if_statement()->then_block) || inside(body.if_statement()->else_block);
            case ebm::StatementKind::MATCH_STATEMENT:
                return is_nil(body.match_statement()->lowered_if_statement.id) || inside(body.match_statement()->lowered_if_statement.id);
            case ebm::StatementKind::LOOP_STATEMENT:
                return inside(body.loop()->body);
            case ebm::StatementKind::SUB_BYTE_RANGE:
                return inside(body.sub_byte_range()->io_statement);
            case ebm::StatementKind::ASSIGNMENT:
            case ebm::StatementKind::APPEND:
                return writes(*body.target());
            case ebm::StatementKind::READ_DATA: {
                // a read of some fields at once has no target of its own
                auto lowered = body.read_data()->lowered_statement();
                return is_nil(body.read_data()->target) && lowered ? inside(lowered->io_statement.id) : writes(body.read_data()->target);
            }
            case ebm::StatementKind::FIELD_STORE:
                return writes(body.field_store()->target);
            case ebm::StatementKind::ARRAY_TO_INT:
            case ebm::StatementKind::INT_TO_ARRAY:
                return writes(body.endian_convert()->target);
            case ebm::StatementKind::INIT_CHECK: {
                const auto type = body.init_check()->init_check_type;
                return type != ebm::InitCheckType::union_init_encode && type != ebm::InitCheckType::field_init_encode && writes(body.init_check()->target_field);
            }
            case ebm::StatementKind::VARIABLE_DECL:
            case ebm::StatementKind::ENDIAN_VARIABLE:
            case ebm::StatementKind::WRITE_DATA:
            case ebm::StatementKind::ASSERT:
            case ebm::StatementKind::LENGTH_CHECK:
            case ebm::StatementKind::RESERVE_DATA:
            case ebm::StatementKind::ERROR_RETURN:
            case ebm::StatementKind::ERROR_REPORT:
            case ebm::StatementKind::BREAK:
            case ebm::StatementKind::CONTINUE:
                return false;
            default:
                return true;
        }
    }

    struct BranchChain {
        std::vector<std::string> conditions;    // of the branches one after the other
        std::unordered_set<std::uint64_t> read;  // the members of Self in them
        bool all_values = false;                // every value of a field of few bits has its branch
    };

    void members_read(auto&& ctx, ebm::ExpressionRef ref, std::unordered_set<std::uint64_t>& read) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return;
        }
        const auto& body = expr->body;
        if (body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            read.insert(canonical_id(ctx, member_of_self(ctx, ref)));
            return;
        }
        for (auto part : {body.left(), body.right(), body.operand(), body.condition(), body.then(), body.else_()}) {
            if (part) {
                members_read(ctx, *part, read);
            }
        }
        if (auto cast = body.type_cast_desc()) {
            members_read(ctx, cast->source_expr, read);
        }
    }

    // Nothing if a condition is not of Self only
    ebmgen::expected<std::optional<BranchChain>> branch_chain(auto&& ctx, ebm::StatementRef ref) {
        BranchChain chain;
        std::set<std::uint64_t> values;
        std::string compared;
        std::optional<size_t> bits;
        bool only_values = true;
        while (!is_nil(ref)) {
            std::vector<ebm::StatementRef> first;
            flatten_body(ctx, ref, first);
            auto stmt = first.empty() ? decltype(ctx.get(ref)){} : ctx.get(first.front());
            auto branch = stmt ? stmt->body.if_statement() : nullptr;
            if (!branch) {
                break;
            }
            const auto cond = branch->condition.cond;
            RequirementWalk walk;
            MAYBE_VOID(walked, walk_expression(ctx, walk, cond));
            MAYBE(guard, guard_of(ctx, cond, true));
            if (guard.text.empty() || !guard.self_only || !walk.found.empty()) {
                return std::optional<BranchChain>{};
            }
            chain.conditions.push_back(guard.text);
            members_read(ctx, cond, chain.read);
            MAYBE(expr, ctx.get(cond));
            auto literal = expr.body.bop() && *expr.body.bop() == ebm::BinaryOp::equal ? *expr.body.right() : ebm::ExpressionRef{};
            for (auto cast = ctx.template get_field<"type_cast_desc">(literal); cast; cast = ctx.template get_field<"type_cast_desc">(literal)) {
                literal = cast->source_expr;
            }
            auto value = ctx.template get_field<"int_value">(literal);
            auto member = value ? member_of_self(ctx, *expr.body.left(), true) : ebm::StatementRef{};
            auto size = is_nil(member) ? nullptr : ctx.template get_field<"field_decl.field_type.body.size">(member);
            if (value && size) {
                MAYBE(text, guard_of(ctx, *expr.body.left(), true));
                only_values = only_values && (compared.empty() || compared == text.text);
                compared = text.text;
                bits = size->value();
                values.insert(value->value());
            }
            else {
                only_values = false;
            }
            ref = branch->else_block;
        }
        if (chain.conditions.empty()) {
            return std::optional<BranchChain>{};
        }
        chain.all_values = only_values && bits && *bits <= 8 && values.size() == (size_t(1) << *bits);
        return std::optional(std::move(chain));
    }

    // The conditions are for an encode or a decode of a format, or for a part of it
    ebmgen::expected<const std::vector<std::string>*> results_of(auto&& ctx, ebm::StatementRef function) {
        auto& config = ctx.config();
        const auto key = canonical_id(ctx, function);
        if (auto it = config.results.find(key); it != config.results.end()) {
            return &it->second;  // of a format in itself: what is known up to here is nothing
        }
        config.results[key] = {};
        MAYBE(fn, ctx.template get_field<"func_decl">(function));
        auto format = ctx.template get_field<"struct_decl">(from_weak(fn.parent_format));
        if (!format || is_nil(fn.body)) {
            return &config.results[key];
        }
        std::vector<ebm::StatementRef> getters;
        if (auto methods = format->methods()) {
            for (auto& method : methods->container) {
                MAYBE(needed, requirements_of(ctx, method));
                for (auto& need : *needed) {
                    if (!is_nil(need.getter) && std::ranges::find(getters, need.getter) == getters.end()) {
                        getters.push_back(need.getter);
                    }
                }
            }
        }
        // what the code of another format reads
        if (auto properties = format->properties()) {
            for (auto& ref : properties->container) {
                auto property = ctx.template get_field<"property_decl">(ref);
                if (!property || is_inner_anon_property(*property) || !looked_into_fields(ctx).contains(canonical_id(ctx, property->getter_function.id))) {
                    continue;
                }
                const ebm::StatementRef getter = property->getter_function.id;
                MAYBE(get, ctx.template get_field<"func_decl">(getter));
                MAYBE(optional, gives_optional(ctx, get));
                if (optional && get.params.container.empty() && std::ranges::find(getters, getter) == getters.end()) {
                    getters.push_back(getter);
                }
            }
        }
        const auto outer = std::exchange(config.fn, FnState{});
        const auto restore = futils::helper::defer([&] { config.fn = outer; });
        config.fn.mode = FnMode::has;
        std::vector<ebm::StatementRef> body;
        flatten_body(ctx, fn.body, body);
        std::vector<std::string> found;
        // is what the statement at i gave still there at the end?
        auto stays = [&](size_t i, std::unordered_set<std::uint64_t> members) {
            std::unordered_set<std::uint64_t> written;
            for (size_t k = i + 1; k < body.size(); k++) {
                if (ctx.is(ebm::StatementKind::RETURN, body[k])) {
                    break;
                }
                if (hides_something(ctx, body[k], written)) {
                    return false;
                }
            }
            return std::ranges::none_of(members, [&](auto m) { return written.contains(m); });
        };
        auto add = [&](std::string text) {
            if (std::ranges::find(found, text) == found.end()) {
                found.push_back(std::move(text));
            }
        };
        std::vector<std::pair<ebm::StatementRef, BranchChain>> wanted;
        for (auto& getter : getters) {
            MAYBE(get, ctx.template get_field<"func_decl">(getter));
            std::vector<ebm::StatementRef> parts;
            flatten_body(ctx, get.body, parts);
            if (parts.empty()) {
                continue;
            }
            MAYBE(chain, branch_chain(ctx, parts.front()));
            if (chain) {
                wanted.emplace_back(getter, std::move(*chain));
            }
        }
        const bool decodes = fn.kind == ebm::FunctionKind::DECODE;
        for (size_t i = 0; i < body.size(); i++) {
            MAYBE(stmt, ctx.get(body[i]));
            if (stmt.body.kind == ebm::StatementKind::RETURN) {
                break;
            }
            if (std::unordered_set<std::uint64_t> written; stmt.body.kind == ebm::StatementKind::IF_STATEMENT) {
                if (hides_something(ctx, body[i], written)) {
                    break;  // it can be the end
                }
                MAYBE(chain, branch_chain(ctx, body[i]));
                if (!chain) {
                    continue;
                }
                for (auto& [getter, its] : wanted) {
                    auto members = its.read;
                    auto property = ctx.template get_field<"func_decl.property">(getter);
                    if (property) {
                        members.insert(canonical_id(ctx, from_weak(*property)));
                    }
                    if (its.conditions != chain->conditions || !stays(i, members) ||
                        std::ranges::any_of(its.read, [&](auto m) { return written.contains(m); })) {
                        continue;
                    }
                    MAYBE(get, ctx.template get_field<"func_decl">(getter));
                    MAYBE(branches, has_expression(ctx, std::vector<ebm::StatementRef>{get.body}, true));
                    if (!branches || *branches == "False") {
                        continue;
                    }
                    const auto has = config.has_names[canonical_id(ctx, getter)] + " (Self)";
                    const bool each = std::ranges::none_of(std::array{"if ", "not ", "and then "}, [&](auto other) { return branches->find(other) != std::string::npos; });
                    add(*branches == "True" || (its.all_values && each) ? has : std::format("(if {} then {})", no_paren(*branches), has));
                }
                continue;
            }
            auto data = decodes ? stmt.body.read_data() : stmt.body.write_data();
            if (!data) {
                continue;
            }
            const auto field = member_of_self(ctx, data->target, true);
            auto type = is_nil(field) ? nullptr : ctx.template get_field<"field_decl.field_type">(field);
            if (!type || !looked_into_fields(ctx).contains(canonical_id(ctx, field)) || !ctx.is(ebm::TypeKind::STRUCT, *type)) {
                continue;
            }
            MAYBE(boxed, is_boxed(ctx, *type));
            auto inner = ctx.template get_field<"body.id.struct_decl">(*type);
            auto codec = !inner ? nullptr : decodes ? inner->decode_fn() : inner->encode_fn();
            if (boxed || !codec || is_nil(*codec) || !stays(i, {canonical_id(ctx, field)})) {
                continue;
            }
            MAYBE(there, results_of(ctx, *codec));
            for (auto& text : *there) {
                add(with_self(text, "Self." + std::string(ctx.identifier(field))));
            }
        }
        return &(config.results[key] = std::move(found));
    }

}  // namespace CODEGEN_NAMESPACE
