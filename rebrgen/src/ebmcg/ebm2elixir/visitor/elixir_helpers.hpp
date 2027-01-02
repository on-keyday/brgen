/*license*/
#pragma once
#include "../codegen.hpp"

// How a statement of the EBM becomes a list of statements of Elixir (ADR 0076). The hooks of the
// statements add to config().sink and give no text; those of the expressions give text, and add to
// the sink what has to be done before it.
namespace CODEGEN_NAMESPACE {
    using code::Body;
    using code::elixir_string;
    using code::elixir_variable;
    using code::Expr;
    using code::Stmt;
    using ebmcodegen::util::StateRoot;
    using ebmcodegen::util::StateRoots;

    // Runs f with a new list of statements; what f finds out about the union fields ends with it
    template <class F>
    expected<Body> in_new_body(auto&& ctx, F&& f) {
        auto& config = ctx.config();
        Body body;
        auto* outer = std::exchange(config.sink, &body.stmts);
        const auto arms = config.known_arms;
        const auto known_true = config.known_true;
        auto result = f(body);
        config.sink = outer;
        config.known_arms = arms;
        config.known_true = known_true;
        if (!result) {
            return unexpect_error(std::move(result.error()));
        }
        return body;
    }

    inline void emit(auto&& ctx, Stmt stmt) {
        std::erase_if(ctx.config().known_true, [&](auto& name) { return std::ranges::find(stmt.defs, name) != stmt.defs.end(); });
        ctx.config().sink->push_back(std::move(stmt));
    }

    inline void emit(auto&& ctx, std::vector<std::string> defs, Expr rhs) {
        emit(ctx, Stmt{.defs = std::move(defs), .rhs = std::move(rhs)});
    }

    // A name that no other variable of the function has
    inline std::string fresh_name(auto&& ctx, std::string base) {
        auto& used = ctx.config().local_names;
        auto name = base;
        for (int i = 2; !used.insert(name).second; i++) {
            name = std::format("{}_{}", base, i);
        }
        return name;
    }

    std::string root_name(auto&& ctx, StateRoot root) {
        if (root == ebmcodegen::util::state_root_self) {
            return ctx.config().self_value;
        }
        if (root == ebmcodegen::util::state_root_runtime_state) {
            return "runtime_state";
        }
        return std::string(ctx.identifier(ebm::StatementRef{root}));
    }

    // The names of the bytes of a buffer whose bytes are variables, or nothing
    const std::vector<std::string>* bytes_of_buffer(auto&& ctx, StateRoot root) {
        auto& buffers = ctx.config().buffers;
        auto found = buffers.find(root);
        return found != buffers.end() ? &found->second : nullptr;
    }

    // The variable that `buffer[1]` is, for such a buffer
    std::optional<std::string> byte_of_buffer(auto&& ctx, ebm::ExpressionRef place) {
        auto expr = ctx.get(place);
        if (!expr || expr->body.kind != ebm::ExpressionKind::INDEX_ACCESS) {
            return std::nullopt;
        }
        auto base = ctx.get(*expr->body.base());
        if (!base || base->body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return std::nullopt;
        }
        auto root = ctx.config().flow->root_of(*expr->body.base());
        auto bytes = root ? bytes_of_buffer(ctx, *root) : nullptr;
        auto index = constant_value_of(ctx, *expr->body.index());
        if (!bytes || !index || *index < 0 || size_t(*index) >= bytes->size()) {
            return std::nullopt;
        }
        return (*bytes)[size_t(*index)];
    }

    // The variables of the bytes that a read or a write moves
    expected<std::vector<std::string>> part_of_buffer(auto&& ctx, const ebm::IOData& io, StateRoot root) {
        const auto* bytes = bytes_of_buffer(ctx, root);
        const auto part = ebmcodegen::util::StateFlow::whole_bytes_at(io);
        if (!bytes || !part || part->first + part->second > bytes->size()) {
            return unexpect_error("ebm2elixir: a read or a write out of the range of a buffer");
        }
        return std::vector<std::string>(bytes->begin() + part->first, bytes->begin() + part->first + part->second);
    }

    std::vector<std::string> root_names(auto&& ctx, const StateRoots& roots) {
        std::vector<std::string> names;
        // self and the runtime state first: the others are in the order of their ids
        for (auto i = roots.rbegin(); i != roots.rend() && *i >= ebmcodegen::util::state_root_runtime_state; i++) {
            names.push_back(root_name(ctx, *i));
        }
        for (auto root : roots) {
            if (root >= ebmcodegen::util::state_root_runtime_state) {
                continue;
            }
            if (auto bytes = bytes_of_buffer(ctx, root)) {
                names.insert(names.end(), bytes->begin(), bytes->end());
            }
            else {
                names.push_back(root_name(ctx, root));
            }
        }
        return names;
    }

    // Every change of a variable goes through here, so that the analysis can be compared with it
    inline void note_change(auto&& ctx, StateRoot root) {
        ctx.config().changes.back().changed.insert(root);
    }

    // The changes that f makes have to be the ones that the analysis gives: a variable that is
    // missing there would silently keep its old value
    template <class F>
    auto check_changes(auto&& ctx, const StateRoots& known, std::string_view what, F&& f) -> decltype(f()) {
        auto& frames = ctx.config().changes;
        frames.push_back({});
        auto result = f();
        auto frame = std::move(frames.back());
        frames.pop_back();
        if (!result) {
            return result;
        }
        for (auto root : frame.changed) {
            if (frame.declared.contains(root)) {
                continue;
            }
            if (!known.contains(root)) {
                return unexpect_error("ebm2elixir: {} changes the variable {}, which the analysis of the state does not know", what, root_name(ctx, root));
            }
            if (!frames.empty()) {
                frames.back().changed.insert(root);
            }
        }
        return result;
    }

    // A failure of the function that is generated
    std::string fail(auto&& ctx, std::string_view message) {
        return std::format("Runtime.fail({}, {}, {})", ctx.config().fail_kind, elixir_string(ctx.config().function_path), elixir_string(message));
    }

    // The kinds of ADR 0074; `otherwise` for a report that does not say its kind
    inline std::string kind_atom(ebm::ErrorKind kind, std::string otherwise) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return ":short_input";
            case ebm::ErrorKind::INVALID:
                return ":invalid";
            case ebm::ErrorKind::VALUE:
                return ":value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return ":short_output";
            case ebm::ErrorKind::UNSUPPORTED:
                return ":unsupported";
            default:
                return otherwise;
        }
    }

    // The failure that the .bgn or ebmgen describes
    expected<std::string> fail(auto&& ctx, const ebm::ErrorReport& report) {
        MAYBE(text, error_text(ctx, report));
        const auto kind = kind_atom(report.kind, ctx.config().fail_kind);
        MAYBE(path, error_path(ctx, from_weak(report.related_field)));
        // a SHORT_INPUT can say how many bytes are missing and how many are left
        std::string place;
        const auto& arguments = report.arguments.container;
        if (report.kind == ebm::ErrorKind::SHORT_INPUT && !arguments.empty()) {
            if (arguments.size() != 2) {
                return unexpect_error("ebm2elixir: a report of SHORT_INPUT has {} arguments, not the missing and the left bytes", arguments.size());
            }
            MAYBE(missing, ctx.visit(arguments[0]));
            MAYBE(left, ctx.visit(arguments[1]));
            place = std::format(", offset: {{:left, {}}}, needed: {}", left.to_string(), missing.to_string());
        }
        if (path.empty()) {
            return place.empty() ? std::format("Runtime.fail({}, {})", kind, elixir_string(text))
                                 : std::format("Runtime.fail({}, \"\", {}{})", kind, elixir_string(text), place);
        }
        // the runtime puts them together again
        return std::format("Runtime.fail({}, {}, {}{})", kind, elixir_string(path), elixir_string(text.substr(path.size() + 2)), place);
    }

    // The path of the error of a read or a write, as a string of Elixir
    expected<std::string> path_of_io(auto&& ctx, ebm::StatementRef field) {
        MAYBE(path, io_error_path(ctx, field));
        return elixir_string(path);
    }

    // The path of the error of a range: that of the first read or write in it
    expected<std::string> path_of_range(auto&& ctx, ebm::StatementRef inside) {
        std::vector<ebm::StatementRef> pending{inside};
        while (!pending.empty()) {
            const auto ref = pending.back();
            pending.pop_back();
            MAYBE(stmt, ctx.get(ref));
            if (stmt.body.read_data() || stmt.body.write_data()) {
                return path_of_io(ctx, ref);
            }
            if (auto block = stmt.body.block()) {
                pending.insert(pending.end(), block->container.rbegin(), block->container.rend());
            }
        }
        return elixir_string(ctx.config().function_path);
    }

    // The value of a call or of an operator that comes later must not change a value that is already
    // read: `x + f(x)` where f changes x. The first value gets a name in front of it.
    inline std::string keep_value(auto&& ctx, std::string text, size_t from) {
        auto& sink = *ctx.config().sink;
        bool changed = false;
        for (size_t i = from; i < sink.size(); i++) {
            for (auto& def : sink[i].defs) {
                changed = changed || code::mentions(text, def);
            }
        }
        if (!changed) {
            return text;
        }
        auto name = fresh_name(ctx, "value");
        sink.insert(sink.begin() + from, Stmt{.defs = {name}, .rhs = std::move(text)});
        return name;
    }

    expected<std::string> visit_text(auto&& ctx, auto&& ref) {
        MAYBE(result, ctx.visit(ref));
        return tidy_condition_brace(result.to_string());
    }

    bool is_bytes(auto&& ctx, const ebm::TypeRef& ref) {
        return is_bytes_type(ctx, ref).has_value();
    }

    bool is_optional(auto&& ctx, const ebm::TypeRef& ref) {
        return ctx.is(ebm::TypeKind::OPTIONAL, ref) || ctx.is(ebm::TypeKind::PTR, ref);
    }

    // The value of an expression as one of the type: a value that can be missing has to be there
    expected<std::string> visit_as(auto&& ctx, ebm::ExpressionRef ref, ebm::TypeRef type) {
        MAYBE(text, visit_text(ctx, ref));
        MAYBE(from, effective_type(ctx, ref));
        if (!is_nil(type) && is_optional(ctx, from) && !is_optional(ctx, type) && text != "nil") {
            return std::format("Runtime.unwrap({})", text);
        }
        return text;
    }

    // The struct of a member of a union field, which is a map with the name of the arm
    std::optional<ebm::StatementRef> arm_of_type(auto&& ctx, ebm::TypeRef type_ref) {
        auto type = ctx.get(type_ref);
        if (!type || (type->body.kind != ebm::TypeKind::STRUCT && type->body.kind != ebm::TypeKind::RECURSIVE_STRUCT)) {
            return std::nullopt;
        }
        auto id = type->body.id();
        auto decl = id ? ctx.template get_field<"struct_decl">(from_weak(*id)) : nullptr;
        if (!decl || !decl->has_related_variant()) {
            return std::nullopt;
        }
        return from_weak(*id);
    }

    expected<std::string> default_value(auto&& ctx, ebm::TypeRef type) {
        MAYBE(value, as_DEFAULT_VALUE(ctx, type));
        return value.to_string();
    }

    // `key: value` for the fields of a struct with their first values. only_literals: for a
    // defstruct, where the struct of another module cannot be made.
    expected<std::vector<std::pair<std::string, std::string>>> field_defaults(auto&& ctx, const ebm::StructDecl& decl) {
        std::vector<std::pair<std::string, std::string>> result;
        MAYBE_VOID(ok, handle_fields(ctx, decl.fields, true, [&](ebm::StatementRef ref, const ebm::Statement& stmt) -> expected<void> {
                       auto field = stmt.body.field_decl();
                       if (!field || field->is_state_variable()) {
                           return {};
                       }
                       std::string value;
                       if (is_whole_input_field(ctx, ref)) {
                           value = "<<>>";
                       }
                       else {
                           MAYBE(text, default_value(ctx, field->field_type));
                           // there is no function here that could do a statement first
                           std::vector<code::Stmt> before;
                           auto* outer = std::exchange(ctx.config().sink, &before);
                           auto fixed_or_error = fixed_initial_value(ctx, ref);
                           ctx.config().sink = outer;
                           MAYBE(fixed, std::move(fixed_or_error));
                           if (!before.empty()) {
                               return unexpect_error("ebm2elixir: the constant of the field {} needs a statement", ctx.identifier(ref));
                           }
                           value = fixed ? *fixed : std::move(text);
                       }
                       result.emplace_back(ctx.identifier(ref), std::move(value));
                       return {};
                   }));
        return result;
    }

    // The type of a value, for the @type of a format
    expected<std::string> type_text(auto&& ctx, ebm::TypeRef ref) {
        MAYBE(type, ctx.get(ref));
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
                return "integer";
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                return "non_neg_integer";
            case ebm::TypeKind::BOOL:
                return "boolean";
            case ebm::TypeKind::FLOAT:
                return "float | Runtime.special_float()";
            case ebm::TypeKind::ENUM: {
                MAYBE(id, type.body.id());
                return std::format("{}.t()", ctx.identifier(id));
            }
            case ebm::TypeKind::ARRAY:
            case ebm::TypeKind::VECTOR: {
                if (is_bytes(ctx, ref)) {
                    return "binary";
                }
                MAYBE(element_type, type.body.element_type());
                MAYBE(element, type_text(ctx, element_type));
                return "[" + element + "]";
            }
            case ebm::TypeKind::OPTIONAL:
            case ebm::TypeKind::PTR: {
                auto inner = type.body.kind == ebm::TypeKind::PTR ? type.body.pointee_type() : type.body.inner_type();
                if (!inner) {
                    return "term";
                }
                MAYBE(text, type_text(ctx, *inner));
                return text + " | nil";
            }
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                MAYBE(id, type.body.id());
                if (!arm_of_type(ctx, ref)) {
                    return std::format("{}.t()", ctx.identifier(id));
                }
                MAYBE(decl, ctx.template get_field<"struct_decl">(from_weak(id)));
                std::string text = std::format("%{{arm: :{}", ctx.identifier(id));
                MAYBE_VOID(ok, handle_fields(ctx, decl.fields, true, [&](ebm::StatementRef field_ref, const ebm::Statement& stmt) -> expected<void> {
                               auto field = stmt.body.field_decl();
                               if (field && !field->is_state_variable()) {
                                   MAYBE(inner, type_text(ctx, field->field_type));
                                   text += std::format(", {}: {}", ctx.identifier(field_ref), inner);
                               }
                               return {};
                           }));
                return text + "}";
            }
            case ebm::TypeKind::STRUCT_UNION:
            case ebm::TypeKind::VARIANT: {
                std::vector<std::string> all;
                auto add = [&](const ebm::Types& members) -> expected<void> {
                    for (auto& member : members.container) {
                        MAYBE(text, type_text(ctx, member));
                        if (std::ranges::find(all, text) == all.end()) {
                            all.push_back(std::move(text));
                        }
                    }
                    return {};
                };
                if (auto desc = type.body.variant_desc()) {
                    MAYBE_VOID(added, add(desc->members));
                }
                if (auto desc = type.body.struct_union_desc()) {
                    MAYBE_VOID(added, add(desc->variant_desc.members));
                }
                all.push_back("nil");
                return code::join(all, " | ");
            }
            default:
                return "term";
        }
    }

    expected<std::string> arm_default(auto&& ctx, ebm::StatementRef arm) {
        MAYBE(decl, ctx.template get_field<"struct_decl">(arm));
        MAYBE(fields, field_defaults(ctx, decl));
        auto text = std::format("%{{arm: :{}", ctx.identifier(arm));
        for (auto& [key, value] : fields) {
            text += std::format(", {}: {}", key, value);
        }
        return text + "}";
    }

    // The value is of the type, as a condition: for the members of a union that are not structs of
    // the union
    expected<std::string> type_test(auto&& ctx, ebm::TypeRef type_ref, std::string_view value) {
        MAYBE(type, ctx.get(type_ref));
        switch (type.body.kind) {
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                if (auto arm = arm_of_type(ctx, type_ref)) {
                    return std::format("Runtime.arm?({}, :{})", value, ctx.identifier(*arm));
                }
                MAYBE(id, type.body.id());
                return std::format("is_struct({}, {})", value, ctx.identifier(id));
            }
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                return std::format("is_integer({})", value);
            case ebm::TypeKind::ENUM: {
                MAYBE(id, type.body.id());
                return std::format("{}.member?({})", ctx.identifier(id), value);
            }
            case ebm::TypeKind::BOOL:
                return std::format("is_boolean({})", value);
            case ebm::TypeKind::FLOAT:
                return std::format("Runtime.float?({})", value);
            case ebm::TypeKind::ARRAY:
            case ebm::TypeKind::VECTOR:
                return std::format("{}({})", is_bytes(ctx, type_ref) ? "is_binary" : "is_list", value);
            case ebm::TypeKind::VARIANT: {
                auto desc = type.body.variant_desc();
                if (desc && !is_nil(desc->common_type)) {
                    return type_test(ctx, desc->common_type, value);
                }
                break;
            }
            default:
                break;
        }
        return unexpect_error("ebm2elixir: a member of a union of the type {} is not supported", to_string(type.body.kind));
    }

    // The value of a member access whose base is a union field: the map of the arm
    std::string arm_value(auto&& ctx, const std::string& base, ebm::StatementRef arm) {
        auto name = std::string(ctx.identifier(arm));
        for (auto& [place, known] : ctx.config().known_arms) {
            if (place == base && known == name) {
                return base;
            }
        }
        return std::format("Runtime.arm({}, :{})", base, name);
    }

    // The base of a member access as a value, and the arm if the base is a union field
    expected<std::string> member_base(auto&& ctx, ebm::ExpressionRef base_ref, ebm::ExpressionRef member_ref) {
        MAYBE(base, visit_text(ctx, base_ref));
        MAYBE(expr, ctx.get(base_ref));
        auto source_type = expr.body.type;
        auto cast = expr.body.type_cast_desc();
        if (cast) {
            source_type = cast->from_type;
        }
        auto type = ctx.get(source_type);
        const bool in_union = type && (type->body.kind == ebm::TypeKind::STRUCT_UNION || type->body.kind == ebm::TypeKind::VARIANT);
        auto field = ctx.template get_field<"body.id.field_decl">(member_ref);
        if (!field) {
            return base;
        }
        auto decl = ctx.template get_field<"struct_decl">(from_weak(field->parent_struct));
        if (in_union && decl && decl->has_related_variant()) {
            return arm_value(ctx, base, from_weak(field->parent_struct));
        }
        return base;
    }

    // A struct that is a field of another one, and not in an array, an arm of a union or an optional value:
    // `this.head`, with the keys {"head"}
    struct NestedStruct {
        std::vector<std::string> keys;
        std::string path;
        bool operator<(const NestedStruct& o) const {
            return keys < o.keys;
        }
    };

    // The first key of the chain `.a.b` at the front of text, if it is a struct in decl
    expected<std::optional<std::pair<NestedStruct, ebm::StatementRef>>> nested_struct(auto&& ctx, ebm::StatementRef format, std::string_view& text) {
        std::optional<std::pair<NestedStruct, ebm::StatementRef>> found;
        if (!text.starts_with(".")) {
            return found;
        }
        size_t end = 1;
        while (end < text.size() && code::is_name_char(text[end])) {
            end++;
        }
        const auto name = text.substr(1, end - 1);
        text.remove_prefix(end);
        MAYBE(decl, ctx.template get_field<"struct_decl">(format));
        MAYBE_VOID(ok, handle_fields(ctx, decl.fields, true, [&](ebm::StatementRef ref, const ebm::Statement& stmt) -> expected<void> {
                       auto field = stmt.body.field_decl();
                       if (!field || field->is_state_variable() || std::string_view(ctx.identifier(ref)) != name || !ctx.is(ebm::TypeKind::STRUCT, field->field_type)) {
                           return {};
                       }
                       MAYBE(type, ctx.get(field->field_type));
                       MAYBE(path, error_path(ctx, ref));
                       found.emplace(NestedStruct{.keys = {std::string(name)}, .path = std::move(path)}, from_weak(*type.body.id()));
                       return {};
                   }));
        return found;
    }

    // The structs in a parameter that the code of a function uses. They are checked before it runs, by the
    // pattern of the parameter, so that the code can use them as they are.
    expected<std::set<NestedStruct>> nested_structs_in(auto&& ctx, const std::string& param, ebm::StatementRef format, std::string_view text) {
        std::set<NestedStruct> all;
        for (size_t at = text.find(param + "."); at != text.npos; at = text.find(param + ".", at + 1)) {
            if (at > 0 && (code::is_name_char(text[at - 1]) || text[at - 1] == '.')) {
                continue;
            }
            auto rest = text.substr(at + param.size());
            auto holder = format;
            std::vector<std::string> keys;
            while (true) {
                MAYBE(next, nested_struct(ctx, holder, rest));
                if (!next) {
                    break;
                }
                keys.push_back(next->first.keys[0]);
                all.insert({keys, next->first.path});
                holder = next->second;
            }
        }
        return all;
    }

    // `%{head: %{}, deep: %{inner: %{}}}` of the keys, which are in order
    inline std::string nested_pattern(const std::set<NestedStruct>& structs, const std::vector<std::string>& under = {}) {
        std::vector<std::string> keys;
        for (auto& s : structs) {
            if (s.keys.size() == under.size() + 1 && std::ranges::equal(under, std::span(s.keys).first(under.size()))) {
                keys.push_back(std::format("{}: {}", s.keys.back(), nested_pattern(structs, s.keys)));
            }
        }
        return "%{" + code::join(keys, ", ") + "}";
    }

    // A struct that the pattern of the function does not check: an element of an array or a struct in an arm
    expected<std::string> struct_there(auto&& ctx, ebm::ExpressionRef place, std::string text) {
        auto& config = ctx.config();
        if (!config.checks_structs || std::ranges::all_of(text, code::is_name_char)) {
            return text;
        }
        for (auto& [param, format] : config.struct_params) {
            if (!text.starts_with(param + ".")) {
                continue;
            }
            auto rest = std::string_view(text).substr(param.size());
            auto holder = format;
            while (!rest.empty()) {
                MAYBE(next, nested_struct(ctx, holder, rest));
                if (!next) {
                    break;
                }
                if (rest.empty()) {
                    return text;
                }
                holder = next->second;
            }
        }
        std::string path = config.function_path;
        for (auto expr = ctx.get(place); expr;) {
            if (auto arg = expr->body.as_arg()) {
                expr = ctx.get(arg->target_expr);
            }
            else if (expr->body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
                expr = ctx.get(*expr->body.base());
            }
            else if (expr->body.kind == ebm::ExpressionKind::TYPE_CAST) {
                expr = ctx.get(expr->body.type_cast_desc()->source_expr);
            }
            else {
                auto named = expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS ? ctx.get(*expr->body.member()) : expr;
                auto id = named ? named->body.id() : nullptr;
                if (id && ctx.template get_field<"field_decl">(from_weak(*id))) {
                    MAYBE(field_path, error_path(ctx, from_weak(*id)));
                    path = std::move(field_path);
                }
                break;
            }
        }
        return std::format("Runtime.there({}, {})", text, elixir_string(path));
    }

    // `place = value`
    expected<void> store(auto&& ctx, ebm::ExpressionRef place, Expr value) {
        auto& flow = *ctx.config().flow;
        MAYBE(expr, ctx.get(place));
        auto to_variable = [&](StateRoot root) -> expected<void> {
            note_change(ctx, root);
            emit(ctx, {root_name(ctx, root)}, std::move(value));
            return {};
        };
        // place.key = value, where base is the code of the place
        auto to_member = [&](std::string base, std::string key, auto&& store_base) -> expected<void> {
            if (std::ranges::all_of(base, code::is_name_char)) {
                Stmt update{.kind = Stmt::Kind::update, .defs = {base}, .var = base, .updates = {{std::move(key), std::move(value.text)}}};
                MAYBE(root, flow.root_of(place));
                note_change(ctx, root);
                emit(ctx, std::move(update));
                return {};
            }
            return store_base(Expr(std::format("%{{{} | {}: {}}}", base, key, value.text)));
        };
        switch (expr.body.kind) {
            case ebm::ExpressionKind::SELF:
                return to_variable(ebmcodegen::util::state_root_self);
            case ebm::ExpressionKind::AS_ARG:
                return store(ctx, expr.body.as_arg()->target_expr, std::move(value));
            case ebm::ExpressionKind::TYPE_CAST:
                return store(ctx, expr.body.type_cast_desc()->source_expr, std::move(value));
            case ebm::ExpressionKind::ADDRESS_OF:
            case ebm::ExpressionKind::OPTIONAL_OF:
                return store(ctx, *expr.body.target_expr(), std::move(value));
            case ebm::ExpressionKind::IDENTIFIER: {
                MAYBE(stmt, ctx.get(from_weak(*expr.body.id())));
                if (auto var = stmt.body.var_decl(); var && var->is_reference()) {
                    return store(ctx, var->initial_value, std::move(value));
                }
                if (ctx.config().global_variables.contains(get_id(stmt.id))) {
                    return unexpect_error("ebm2elixir: a change of the variable {} outside of all functions is not supported", ctx.identifier(stmt.id));
                }
                MAYBE(root, flow.root_of(place));
                if (auto field = stmt.body.field_decl(); field && !is_nil(field->parent_struct)) {
                    return to_member(ctx.config().self_value, std::string(ctx.identifier(from_weak(*expr.body.id()))), [&](Expr) -> expected<void> { return unexpect_error("unreachable"); });
                }
                return to_variable(root);
            }
            case ebm::ExpressionKind::MEMBER_ACCESS: {
                auto base_ref = *expr.body.base();
                auto member_ref = *expr.body.member();
                MAYBE(member, ctx.get(member_ref));
                MAYBE(property, analyze_property_member_access(ctx, member_ref, false));
                if (property) {
                    // the setter gives the changed object, or fails if no field has the value
                    auto setter = ctx.template get_field<"func_decl">(property->prop->setter_function.id);
                    if (!setter || setter->params.container.size() != 1 || property->inner_anon) {
                        return unexpect_error("ebm2elixir: an assignment to the property {} is not supported", property->member_ident);
                    }
                    MAYBE(object, visit_text(ctx, base_ref));
                    return store(ctx, base_ref, Expr(std::format("{}.{}({}, {})", ctx.identifier(from_weak(setter->parent_format)), ctx.identifier(property->prop->setter_function.id), object, value.text)));
                }
                auto id = member.body.id();
                auto field = id ? ctx.template get_field<"field_decl">(from_weak(*id)) : nullptr;
                if (!field) {
                    return unexpect_error("ebm2elixir: an assignment to a member that is not a field is not supported");
                }
                if (field->is_state_variable()) {
                    MAYBE(root, flow.root_of(member_ref));
                    return to_variable(root);
                }
                MAYBE(base, member_base(ctx, base_ref, member_ref));
                MAYBE(key, ctx.identifier(member_ref));
                return to_member(std::move(base), std::string(key), [&](Expr changed) { return store(ctx, base_ref, std::move(changed)); });
            }
            case ebm::ExpressionKind::INDEX_ACCESS: {
                if (auto name = byte_of_buffer(ctx, place)) {
                    MAYBE(root, flow.root_of(place));
                    note_change(ctx, root);
                    emit(ctx, {*name}, std::move(value));
                    return {};
                }
                auto base_ref = *expr.body.base();
                MAYBE(base, visit_text(ctx, base_ref));
                MAYBE(index, visit_text(ctx, *expr.body.index()));
                return store(ctx, base_ref, Expr(std::format("Runtime.put({}, {}, {})", base, index, value.text)));
            }
            default:
                return unexpect_error("ebm2elixir: an assignment to an expression of the kind {} is not supported", to_string(expr.body.kind));
        }
    }

    // The name of the variable that the place is, if it is one: a value can be bound to it directly
    std::optional<StateRoot> variable_of(auto&& ctx, ebm::ExpressionRef place) {
        auto expr = ctx.get(place);
        if (!expr) {
            return std::nullopt;
        }
        if (auto arg = expr->body.as_arg()) {
            return variable_of(ctx, arg->target_expr);
        }
        if (expr->body.kind == ebm::ExpressionKind::SELF) {
            return ebmcodegen::util::state_root_self;
        }
        if (expr->body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return std::nullopt;
        }
        auto stmt = ctx.get(from_weak(*expr->body.id()));
        if (!stmt || ctx.config().global_variables.contains(get_id(stmt->id))) {
            return std::nullopt;
        }
        if (auto var = stmt->body.var_decl(); var && var->is_reference()) {
            return variable_of(ctx, var->initial_value);
        }
        if (stmt->body.var_decl() || stmt->body.param_decl()) {
            return ctx.config().flow->root_of_declaration(from_weak(*expr->body.id()));
        }
        return std::nullopt;
    }

    // A name for the value that goes to the place, near to the one of the field
    std::string name_for(auto&& ctx, ebm::ExpressionRef place) {
        auto expr = ctx.get(place);
        while (expr) {
            if (auto arg = expr->body.as_arg()) {
                expr = ctx.get(arg->target_expr);
            }
            else if (auto cast = expr->body.type_cast_desc()) {
                expr = ctx.get(cast->source_expr);
            }
            else {
                break;
            }
        }
        std::string base = "value";
        if (expr && expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            if (auto name = ctx.identifier(*expr->body.member())) {
                base = std::string(*name);
            }
        }
        while (base.starts_with("_")) {
            base.erase(0, 1);
        }
        if (base.empty() || base == "tmp") {
            base = "value";
        }
        return fresh_name(ctx, elixir_variable(base));
    }

    // Binds a value to the place: the variable itself, or a new name that bind_done stores
    struct Binding {
        ebm::ExpressionRef place;
        std::string name;
        bool direct = false;
    };

    Binding bind(auto&& ctx, ebm::ExpressionRef place) {
        if (auto root = variable_of(ctx, place)) {
            note_change(ctx, *root);
            return {.place = place, .name = root_name(ctx, *root), .direct = true};
        }
        if (auto name = byte_of_buffer(ctx, place)) {
            note_change(ctx, *ctx.config().flow->root_of(place));
            return {.place = place, .name = *name, .direct = true};
        }
        return {.place = place, .name = name_for(ctx, place)};
    }

    expected<void> bind_done(auto&& ctx, const Binding& binding, std::optional<std::string> value = std::nullopt) {
        if (binding.direct && !value) {
            return {};
        }
        return store(ctx, binding.place, Expr(value ? *value : binding.name));
    }

    // What a function gives: its value, the object if it changes it, and the parameters that it
    // changes, in this order
    struct FunctionShape {
        bool value = false;
        bool self = false;
        std::set<size_t> params;
        bool setter = false;

        size_t size() const {
            return value + self + params.size();
        }
    };

    expected<FunctionShape> shape_of(auto&& ctx, ebm::StatementRef ref) {
        MAYBE(stmt, ctx.get(ref));
        MAYBE(decl, stmt.body.func_decl());
        auto& flow = *ctx.config().flow;
        FunctionShape shape{.self = flow.changes_self(stmt.id), .params = flow.changed_params(stmt.id)};
        shape.setter = is_setter_func(decl.kind);
        if (shape.setter) {
            shape.self = true;  // the changed object, or an error
        }
        if (decl.kind == ebm::FunctionKind::DECODE) {
            shape.self = true;
        }
        if (decl.kind == ebm::FunctionKind::DECODE || decl.kind == ebm::FunctionKind::ENCODE) {
            shape.params.insert(0);
        }
        if (!is_nil(decl.return_type)) {
            const auto kind = ctx.get_kind(decl.return_type);
            shape.value = kind != ebm::TypeKind::ENCODER_RETURN && kind != ebm::TypeKind::DECODER_RETURN &&
                          kind != ebm::TypeKind::PROPERTY_SETTER_RETURN && kind != ebm::TypeKind::VOID;
        }
        return shape;
    }

    // A call: binds what the function changes, and gives its value (nothing if it has none)
    expected<std::string> emit_call(auto&& ctx, const ebm::CallDesc& call, bool value_is_used) {
        auto& config = ctx.config();
        ebm::ExpressionRef receiver;
        auto fn = config.flow->callee_of(call, &receiver);
        if (!fn) {
            return unexpect_error("ebm2elixir: a call of something that is not a function of the file is not supported");
        }
        MAYBE(decl, fn->body.func_decl());
        MAYBE(shape, shape_of(ctx, fn->id));
        std::vector<std::string> args;
        std::string target(ctx.identifier(fn->id));
        const bool method = !is_nil(decl.parent_format);
        const auto from = config.sink->size();
        if (method) {
            if (is_nil(receiver)) {
                args.push_back(config.self_value);
            }
            else {
                MAYBE(base, visit_text(ctx, receiver));
                if (decl.kind == ebm::FunctionKind::ENCODE) {
                    MAYBE(there, struct_there(ctx, receiver, std::move(base)));
                    base = std::move(there);
                }
                args.push_back(std::move(base));
            }
        }
        for (size_t i = 0; i < call.arguments.container.size(); i++) {
            ebm::TypeRef type;
            if (i < decl.params.container.size()) {
                MAYBE(param, ctx.template get_field<"param_decl">(decl.params.container[i]));
                type = param.param_type;
            }
            MAYBE(arg, visit_as(ctx, call.arguments.container[i], type));
            args.push_back(std::move(arg));
        }
        for (auto& arg : args) {
            arg = keep_value(ctx, std::move(arg), from);
        }
        const auto module = method ? std::string(ctx.identifier(from_weak(decl.parent_format))) : config.root_module;
        const bool local = module == config.current_module && !config.kernel_functions.contains(target);
        auto text = std::format("{}{}({})", local ? "" : module + ".", target, code::join(args, ", "));
        std::vector<std::string> defs;
        std::vector<Binding> bindings;
        std::string value;
        if (shape.value) {
            value = value_is_used && shape.size() > 1 ? fresh_name(ctx, "result") : "_";
            defs.push_back(value);
        }
        // changed: decode gives back a reader also where it does not read
        auto bind_to = [&](std::optional<ebm::ExpressionRef> place, bool changed) {
            if (!changed) {
                defs.push_back("_");
                return;
            }
            if (!place) {
                note_change(ctx, ebmcodegen::util::state_root_self);
                defs.push_back(config.self_value);
                return;
            }
            auto binding = bind(ctx, *place);
            defs.push_back(binding.name);
            bindings.push_back(std::move(binding));
        };
        if (shape.self) {
            bind_to(is_nil(receiver) ? std::nullopt : std::optional(receiver), config.flow->changes_self(fn->id));
        }
        for (auto i : shape.params) {
            bind_to(call.arguments.container[i], config.flow->changed_params(fn->id).contains(i));
        }
        if (shape.size() == 1 && shape.value) {
            if (value_is_used) {
                return text;
            }
            emit(ctx, {"_"}, std::move(text));
            return std::string();
        }
        if (shape.self || !shape.params.empty()) {
            config.known_arms.clear();
        }
        emit(ctx, std::move(defs), std::move(text));
        for (auto& binding : bindings) {
            MAYBE_VOID(stored, bind_done(ctx, binding));
        }
        return shape.setter ? config.bool_true : value;
    }

    // The bytes that are read or written move the offset of the RuntimeState, where one counts them
    void count_offset_of(auto&& ctx, ebm::StatementRef io, std::string_view count) {
        if (!has_absolute_offset(ctx, io)) {
            return;
        }
        note_change(ctx, ebmcodegen::util::state_root_runtime_state);
        emit(ctx, Stmt{.kind = Stmt::Kind::other, .defs = {"runtime_state"}, .rhs = Expr(std::format("%{{runtime_state | offset: runtime_state.offset + {}}}", code::operand(std::string(count))))});
    }

    expected<void> count_offset(auto&& ctx, ebm::StatementRef io, const ebm::Size& size) {
        if (has_absolute_offset(ctx, io)) {
            MAYBE(count, get_size_str(ctx, size));
            count_offset_of(ctx, io, count.to_string());
        }
        return {};
    }

    // The number of bytes of a read or a write. A number that comes from the offset has a name: it is
    // used after the offset is moved too.
    expected<std::string> count_of_bytes(auto&& ctx, ebm::StatementRef io, const ebm::Size& size) {
        MAYBE(text, get_size_str(ctx, size));
        auto count = tidy_condition_brace(text.to_string());
        if (has_absolute_offset(ctx, io) && code::mentions(count, "runtime_state")) {
            auto name = fresh_name(ctx, "count");
            emit(ctx, {name}, Expr(std::move(count)));
            return name;
        }
        return count;
    }

    // The atom of a member of an enum: of those with the same value, the first
    std::string enum_atom(auto&& ctx, ebm::StatementRef ref, const ebm::EnumMemberDecl& member) {
        if (auto decl = ctx.template get_field<"enum_decl">(from_weak(member.enum_decl))) {
            const auto same = enum_members_of_same_value(ctx, *decl);
            if (auto first = same.find(get_id(ref)); first != same.end()) {
                return std::format(":{}", ctx.identifier(first->second));
            }
        }
        return std::format(":{}", ctx.identifier(ref));
    }

    // Where a sequence of statements goes on. Each adds what is to be done to the sink and gives the
    // value of the body there.
    struct Tail {
        std::function<expected<std::optional<Expr>>()> fall;                        // after the last statement
        std::function<expected<std::optional<Expr>>(std::optional<Expr>)> returns;  // a return
        std::function<expected<std::optional<Expr>>()> breaks;
        std::function<expected<std::optional<Expr>>()> continues;
    };

    // The same places, with the value in `before .. after`; what follows the statement is `fall`
    inline Tail wrapped(const Tail& tail, std::string before, std::string after, std::function<expected<std::optional<Expr>>()> fall) {
        auto wrap = [=](std::optional<Expr> value) -> std::optional<Expr> {
            return Expr(before + (value ? value->text : "nil") + after);
        };
        Tail result{.fall = std::move(fall)};
        if (tail.returns) {
            result.returns = [=, inner = tail.returns](std::optional<Expr> v) -> expected<std::optional<Expr>> {
                MAYBE(value, inner(std::move(v)));
                return wrap(std::move(value));
            };
        }
        if (tail.breaks) {
            result.breaks = [=, inner = tail.breaks]() -> expected<std::optional<Expr>> {
                MAYBE(value, inner());
                return wrap(std::move(value));
            };
        }
        if (tail.continues) {
            result.continues = [=, inner = tail.continues]() -> expected<std::optional<Expr>> {
                MAYBE(value, inner());
                return wrap(std::move(value));
            };
        }
        return result;
    }

    using Pending = std::vector<ebm::StatementRef>;  // the last one is the next

    expected<Body> emit_body(auto&& ctx, Pending pending, const Tail& tail);

    expected<void> emit_condition(auto&& ctx, ebm::ExpressionRef ref, std::string& condition) {
        MAYBE(text, visit_text(ctx, ref));
        condition = std::move(text);
        for (auto& name : ctx.config().known_true) {
            if (condition == "not(" + name + ")") {
                condition = "false";
            }
        }
        return {};
    }

    // The code of a branch that is done only if the condition is true
    template <class F>
    auto where_true(auto&& ctx, const std::string& condition, F&& f) {
        auto known = ctx.config().known_true;
        if (std::ranges::all_of(condition, code::is_name_char)) {
            ctx.config().known_true.push_back(condition);
        }
        auto result = f();
        ctx.config().known_true = std::move(known);
        return result;
    }

    // An `if` out of which no way leads: its value are the variables that it changes
    expected<void> emit_plain_if(auto&& ctx, const ebm::Statement& stmt) {
        auto& if_ = *stmt.body.if_statement();
        const auto changed = ctx.config().flow->changed_by({stmt.id});
        const auto names = root_names(ctx, changed);
        std::string condition;
        MAYBE_VOID(cond, emit_condition(ctx, if_.condition.cond, condition));
        if (condition == "false" && is_nil(if_.else_block)) {
            return {};
        }
        Tail tail{.fall = [&]() -> expected<std::optional<Expr>> {
            return names.empty() ? std::nullopt : std::optional(Expr(code::tuple(names)));
        }};
        auto branch = [&](Pending statements) -> expected<Body> {
            const bool falls = ctx.config().flow->flow_of(statements).falls;
            MAYBE(body, emit_body(ctx, std::move(statements), tail));
            if (falls) {
                body.names = names;
            }
            return body;
        };
        std::optional<Body> last;
        MAYBE_VOID(done, check_changes(ctx, changed, "an if", [&]() -> expected<void> {
                       MAYBE(then, where_true(ctx, condition, [&] { return branch({if_.then_block}); }));
                       if (!is_nil(if_.else_block) || !names.empty()) {
                           MAYBE(els, branch(is_nil(if_.else_block) ? Pending{} : Pending{if_.else_block}));
                           if (!els.stmts.empty() || els.value) {
                               last = std::move(els);
                           }
                       }
                       emit(ctx, Stmt{.defs = names, .defs_are_names = true, .rhs = code::make_if(std::move(condition), std::move(then), std::move(last))});
                       return {};
                   }));
        return {};
    }

    // An `if` with a way out of it. If one branch at most goes on, the rest is in that branch;
    // otherwise the `if` gives {:next, variables} or {:done, value}, and the rest is there once.
    expected<std::optional<Expr>> emit_escaping_if(auto&& ctx, const ebm::Statement& stmt, Pending rest, const Tail& tail) {
        auto& flow = *ctx.config().flow;
        auto& if_ = *stmt.body.if_statement();
        std::string condition;
        MAYBE_VOID(cond, emit_condition(ctx, if_.condition.cond, condition));
        const bool both = flow.flow_of(if_.then_block).falls && (is_nil(if_.else_block) || flow.flow_of(if_.else_block).falls);
        if (!both || rest.empty()) {
            auto branch = [&](ebm::StatementRef ref) {
                auto statements = is_nil(ref) || flow.flow_of(ref).falls ? rest : Pending{};
                if (!is_nil(ref)) {
                    statements.push_back(ref);
                }
                return emit_body(ctx, std::move(statements), tail);
            };
            MAYBE(then, where_true(ctx, condition, [&] { return branch(if_.then_block); }));
            MAYBE(els, branch(if_.else_block));
            std::optional<Body> last;
            if (!els.stmts.empty() || els.value) {
                last = std::move(els);
            }
            return code::make_if(std::move(condition), std::move(then), std::move(last));
        }
        const auto changed = flow.changed_by({stmt.id});
        const auto names = root_names(ctx, changed);
        auto next = [&]() -> expected<std::optional<Expr>> {
            return Expr("{:next, " + code::tuple(names, "nil") + "}");
        };
        auto inside = wrapped(tail, "{:done, ", "}", next);
        const auto step = fresh_name(ctx, "step");
        MAYBE_VOID(done, check_changes(ctx, changed, "an if", [&]() -> expected<void> {
                       MAYBE(then, where_true(ctx, condition, [&] { return emit_body(ctx, {if_.then_block}, inside); }));
                       MAYBE(els, emit_body(ctx, is_nil(if_.else_block) ? Pending{} : Pending{if_.else_block}, inside));
                       emit(ctx, {step}, code::make_if(std::move(condition), std::move(then), std::move(els)));
                       return {};
                   }));
        MAYBE(after, emit_body(ctx, std::move(rest), tail));
        return code::after_step(step, names, std::move(after));
    }

    // A loop: Runtime.loop calls the body with the variables that it changes until it gives
    // {:halt, variables}. A return in it gives {:halt, {:done, value}}.
    expected<std::optional<Expr>> emit_loop(auto&& ctx, const ebm::Statement& stmt, Pending rest, const Tail& tail, bool escapes) {
        auto& flow = *ctx.config().flow;
        auto& loop = *stmt.body.loop();
        if (auto init = loop.init(); init && !is_nil(*init)) {
            MAYBE_VOID(visited, ctx.visit(*init));
        }
        auto step = loop.increment() ? *loop.increment() : ebm::StatementRef{};
        auto condition_ref = loop.condition() ? loop.condition()->cond : ebm::ExpressionRef{};
        // An element at the end of a list and the element at an index of a list take time in proportion
        // to the length. Elements that are only added go to the front of a list of their own, and an
        // array that is only read is a tuple.
        struct Gathered {
            ebm::ExpressionRef array;
            std::string path;
            StateRoot root;
        };
        std::vector<Gathered> gathered;
        if (!escapes) {
            for (auto& append : flow.only_appended({loop.body, step}, condition_ref)) {
                MAYBE(append_stmt, ctx.get(append));
                MAYBE(array, append_stmt.body.target());
                MAYBE(type, effective_type(ctx, array));
                if (is_bytes(ctx, type)) {
                    continue;
                }
                gathered.push_back({array, *flow.path_of(array), get_id(append)});
                const auto items = fresh_name(ctx, "items");
                ctx.module().directly_map_statement_identifier(append, std::string(items));
                ctx.config().changes.back().declared.insert(get_id(append));
                emit(ctx, {items}, Expr("[]"));
            }
            for (auto& g : gathered) {
                flow.gather(g.path, g.root);
            }
        }
        const auto tables = ctx.config().tables.size();
        for (auto& array : flow.indexed_arrays({loop.body, step}, condition_ref)) {
            MAYBE(type, effective_type(ctx, array));
            if (is_bytes(ctx, type)) {
                continue;
            }
            MAYBE(text, visit_text(ctx, array));
            // a place that has to be checked is checked where it is used
            if (text.find('(') != std::string::npos || std::ranges::any_of(ctx.config().tables, [&](auto& t) { return t.first == text; })) {
                continue;
            }
            const auto name = fresh_name(ctx, "table");
            emit(ctx, {name}, Expr(std::format("Runtime.index_table({})", text)));
            ctx.config().tables.emplace_back(text, name);
        }
        const auto changed = flow.changed_by({loop.body, step}, {condition_ref});
        const auto names = root_names(ctx, changed);
        const auto state = code::tuple(names, "nil");
        auto next_round = [&]() -> expected<std::optional<Expr>> {
            if (!is_nil(step)) {
                MAYBE_VOID(visited, ctx.visit(step));
            }
            return Expr("{:cont, " + state + "}");
        };
        const auto end = Expr(escapes ? "{:halt, {:next, " + state + "}}" : "{:halt, " + state + "}");
        Tail inside{
            .fall = next_round,
            .breaks = [&]() -> expected<std::optional<Expr>> { return end; },
            .continues = next_round,
        };
        if (escapes) {
            inside.returns = wrapped(tail, "{:halt, {:done, ", "}}", {}).returns;
        }
        Body body;
        // what is known of the union fields in front of the loop can change in it
        const auto arms = ctx.config().known_arms;
        ctx.config().known_true.clear();  // the next round can change it
        std::erase_if(ctx.config().known_arms, [&](auto& arm) {
            return std::ranges::any_of(names, [&](auto& name) { return code::mentions(arm.first, name); });
        });
        MAYBE_VOID(done, check_changes(ctx, changed, "a loop", [&]() -> expected<void> {
                       MAYBE(code, in_new_body(ctx, [&](Body& out) -> expected<void> {
                                 if (is_nil(condition_ref)) {
                                     MAYBE(inner, emit_body(ctx, {loop.body}, inside));
                                     out = std::move(inner);
                                     return {};
                                 }
                                 std::string condition;
                                 MAYBE_VOID(cond, emit_condition(ctx, condition_ref, condition));
                                 MAYBE(inner, emit_body(ctx, {loop.body}, inside));
                                 out.value = code::make_if(std::move(condition), std::move(inner), Body{.value = end});
                                 return {};
                             }));
                       body = std::move(code);
                       return {};
                   }));
        ctx.config().known_arms = arms;
        std::erase_if(ctx.config().known_arms, [&](auto& arm) {
            return std::ranges::any_of(names, [&](auto& name) { return code::mentions(arm.first, name); });
        });
        ctx.config().tables.resize(tables);
        for (auto& g : gathered) {
            flow.gather_end(g.path);
        }
        auto text = code::render(std::move(body));
        auto before = std::format("Runtime.loop({}, fn {} ->\n", state, code::pattern(names, text));
        auto call = code::around(std::move(before), std::move(text), "\nend)", names, names);
        if (!escapes) {
            emit(ctx, names, std::move(call));
            for (auto& g : gathered) {
                MAYBE(array, visit_text(ctx, g.array));
                MAYBE_VOID(stored, store(ctx, g.array, Expr(std::format("Runtime.gathered({}, {})", array, root_name(ctx, g.root)))));
            }
            return std::nullopt;
        }
        const auto step_name = fresh_name(ctx, "step");
        emit(ctx, {step_name}, std::move(call));
        if (!flow.flow_of(stmt.id).falls) {
            return Expr(std::format("elem({}, 1)", step_name));
        }
        MAYBE(after, emit_body(ctx, std::move(rest), tail));
        return code::after_step(step_name, names, std::move(after));
    }

    // A statement that every way leaves at its end, or by a failure
    expected<void> emit_plain(auto&& ctx, ebm::StatementRef ref) {
        MAYBE(stmt, ctx.get(ref));
        if (stmt.body.kind == ebm::StatementKind::IF_STATEMENT) {
            if (ctx.config().flow->is_error_check(stmt)) {
                return {};
            }
            return emit_plain_if(ctx, stmt);
        }
        if (stmt.body.kind == ebm::StatementKind::METADATA) {
            return {};  // `config.x = y` between the fields does nothing
        }
        if (auto loop = stmt.body.loop()) {
            if (!is_nil(loop->lowered_statement.id)) {
                return emit_plain(ctx, loop->lowered_statement.id);
            }
            MAYBE_VOID(done, emit_loop(ctx, stmt, {}, {}, false));
            return {};
        }
        MAYBE(code, ctx.visit(ref));
        if (!code.to_writer().empty()) {
            return unexpect_error("ebm2elixir: a statement of the kind {} gives text and not statements", to_string(stmt.body.kind));
        }
        return {};
    }

    // INIT_CHECK of a getter: nil if the union field holds another member
    expected<std::optional<Expr>> emit_getter_check(auto&& ctx, const ebm::InitCheck& check, Pending rest, const Tail& tail) {
        MAYBE(place, visit_text(ctx, check.target_field));
        MAYBE(expect, ctx.get(check.expect_value));
        MAYBE(test, type_test(ctx, expect.body.type, place));
        MAYBE(then, in_new_body(ctx, [&](Body& out) -> expected<void> {
                  if (auto arm = arm_of_type(ctx, expect.body.type)) {
                      ctx.config().known_arms.emplace_back(place, ctx.identifier(*arm));
                  }
                  MAYBE(body, emit_body(ctx, std::move(rest), tail));
                  out = std::move(body);
                  return {};
              }));
        MAYBE(last, in_new_body(ctx, [&](Body& out) -> expected<void> {
                  MAYBE(value, tail.returns(Expr("nil")));
                  out.value = std::move(value);
                  return {};
              }));
        return code::make_if(std::move(test), std::move(then), std::move(last));
    }

    expected<std::optional<Expr>> emit_return(auto&& ctx, const ebm::Statement& stmt, const Tail& tail) {
        const auto value_ref = *stmt.body.value();
        auto& config = ctx.config();
        if (is_nil(value_ref)) {
            return tail.returns(std::nullopt);
        }
        MAYBE(value, ctx.get(value_ref));
        if (value.body.kind == ebm::ExpressionKind::SETTER_STATUS) {
            if (*value.body.setter_status() == ebm::SetterStatus::SUCCESS) {
                return tail.returns(std::nullopt);
            }
            return Expr(fail(ctx, "the value cannot be set"));
        }
        const auto kind = ctx.get_kind(value.body.type);
        if (kind == ebm::TypeKind::ENCODER_RETURN || kind == ebm::TypeKind::DECODER_RETURN || kind == ebm::TypeKind::PROPERTY_SETTER_RETURN) {
            if (auto call = value.body.call_desc()) {
                MAYBE_VOID(called, emit_call(ctx, *call, false));
            }
            else if (value.body.kind != ebm::ExpressionKind::DEFAULT_VALUE) {
                return unexpect_error("ebm2elixir: a return of the state of an encode or a decode of the kind {} is not supported", to_string(value.body.kind));
            }
            return tail.returns(std::nullopt);
        }
        MAYBE(text, visit_as(ctx, value_ref, config.return_type));
        return tail.returns(Expr(std::move(text)));
    }

    expected<Body> emit_body(auto&& ctx, Pending pending, const Tail& tail) {
        auto& flow = *ctx.config().flow;
        return in_new_body(ctx, [&](Body& body) -> expected<void> {
            auto end = [&](expected<std::optional<Expr>> value) -> expected<void> {
                MAYBE(v, std::move(value));
                body.value = std::move(v);
                return {};
            };
            while (!pending.empty()) {
                const auto ref = pending.back();
                pending.pop_back();
                if (is_nil(ref)) {
                    continue;
                }
                MAYBE(stmt, ctx.get(ref));
                if (auto block = stmt.body.block(); block && stmt.body.kind == ebm::StatementKind::BLOCK) {
                    pending.insert(pending.end(), block->container.rbegin(), block->container.rend());
                    continue;
                }
                if (auto match = stmt.body.match_statement()) {
                    pending.push_back(match->lowered_if_statement.id);
                    continue;
                }
                if (auto assert_ = stmt.body.assert_desc()) {
                    pending.push_back(assert_->lowered_statement.id);
                    continue;
                }
                const auto way = flow.flow_of(ref);
                if (!way.escapes()) {
                    if (stmt.body.kind == ebm::StatementKind::ERROR_REPORT) {
                        MAYBE(failure, fail(ctx, *stmt.body.error_report()));
                        return end(std::optional(Expr(std::move(failure))));
                    }
                    MAYBE_VOID(done, emit_plain(ctx, ref));
                    if (!way.falls) {
                        return {};
                    }
                    continue;
                }
                switch (stmt.body.kind) {
                    case ebm::StatementKind::RETURN:
                        return end(emit_return(ctx, stmt, tail));
                    case ebm::StatementKind::BREAK:
                        return end(tail.breaks());
                    case ebm::StatementKind::CONTINUE:
                        return end(tail.continues());
                    case ebm::StatementKind::IF_STATEMENT:
                        return end(emit_escaping_if(ctx, stmt, std::move(pending), tail));
                    case ebm::StatementKind::LENGTH_CHECK:
                        pending.push_back(stmt.body.length_check()->lowered_statement.id);
                        continue;
                    case ebm::StatementKind::FIELD_STORE:
                        pending.push_back(stmt.body.field_store()->lowered_statement.id);
                        continue;
                    case ebm::StatementKind::LOOP_STATEMENT:
                        if (auto loop = stmt.body.loop(); !is_nil(loop->lowered_statement.id)) {
                            pending.push_back(loop->lowered_statement.id);
                            continue;
                        }
                        return end(emit_loop(ctx, stmt, std::move(pending), tail, true));
                    case ebm::StatementKind::INIT_CHECK:
                        return end(emit_getter_check(ctx, *stmt.body.init_check(), std::move(pending), tail));
                    default:
                        return unexpect_error("ebm2elixir: a return, a break or a continue inside of a statement of the kind {} is not supported", to_string(stmt.body.kind));
                }
            }
            return tail.fall ? end(tail.fall()) : expected<void>{};
        });
    }

    // An expression with statements of its own that are done only if it is asked for
    struct LazyOperand {
        std::string text;
        Body body;
        StateRoots changed;  // the variables that the statements change
    };

    expected<LazyOperand> lazy_operand(auto&& ctx, ebm::ExpressionRef ref) {
        LazyOperand r{.changed = ctx.config().flow->changed_by({}, {ref})};
        MAYBE(inner, check_changes(ctx, r.changed, "an operand", [&]() -> expected<Body> {
                  return in_new_body(ctx, [&](Body&) -> expected<void> {
                      MAYBE(value, visit_text(ctx, ref));
                      r.text = std::move(value);
                      return {};
                  });
              }));
        r.body = std::move(inner);
        return r;
    }

    // The variable with the operand that the condition chooses. The variables that an operand changes
    // come out of the `if` with it.
    std::string choose_operand(auto&& ctx, const std::string& name, std::string condition, LazyOperand then, LazyOperand els) {
        auto changed = then.changed;
        changed.insert(els.changed.begin(), els.changed.end());
        const auto names = root_names(ctx, changed);
        auto finish = [&](LazyOperand& operand) {
            std::vector<std::string> values{std::move(operand.text)};
            values.insert(values.end(), names.begin(), names.end());
            operand.body.value = Expr(code::tuple(values));
        };
        finish(then);
        finish(els);
        auto chosen = fresh_name(ctx, name);
        std::vector<std::string> defs{chosen};
        defs.insert(defs.end(), names.begin(), names.end());
        emit(ctx, std::move(defs), code::make_if(std::move(condition), std::move(then.body), std::move(els.body)));
        return chosen;
    }

}  // namespace CODEGEN_NAMESPACE
