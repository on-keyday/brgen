/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/common.hpp>
#include <ebmgen/mapping.hpp>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// For a language in which a value cannot be changed (ADR 0076): which variables a statement
// changes, and by which ways the control leaves it. An `if` or a loop of such a language gives the
// changed variables as its value, and a function gives those of its parameters to its caller.
// Nothing here depends on how the language writes that.
namespace ebmcodegen::util {

    // A variable whose value can change: the id of its declaration, or one of the two below
    using StateRoot = std::uint64_t;
    // the object of a method
    constexpr StateRoot state_root_self = ~std::uint64_t(0);
    // the RuntimeState (ADR 0039): a parameter in most functions, a variable in a wrapper
    constexpr StateRoot state_root_runtime_state = ~std::uint64_t(0) - 1;

    using StateRoots = std::set<StateRoot>;

    // How the control leaves a statement. A failure is not a way: it ends the function in the
    // language's own form (an exception, or an error that is passed on).
    struct ControlFlow {
        bool falls = true;       // to the next statement
        bool returns = false;    // out of the function
        bool breaks = false;     // out of the loop
        bool continues = false;  // to the next round of the loop

        constexpr bool escapes() const {
            return returns || breaks || continues;
        }

        constexpr void join(const ControlFlow& other) {
            falls = falls || other.falls;
            returns = returns || other.returns;
            breaks = breaks || other.breaks;
            continues = continues || other.continues;
        }
    };

    class StateFlow {
       private:
        const ebmgen::MappingTable& mapping;
        // a failure is an exception: `if IS_ERROR(x)` is never written
        bool failure_is_exception = false;

        // what a call of the function changes: self, and the parameters by their place
        struct FunctionEffects {
            bool self = false;
            std::set<size_t> params;
            bool operator==(const FunctionEffects&) const = default;
        };
        std::unordered_map<std::uint64_t, FunctionEffects> functions;

        // the variables that are used in another way than is_used_by_byte asks for
        mutable std::optional<std::unordered_set<std::uint64_t>> whole_arrays;

        bool is_constant(ebm::ExpressionRef ref) const {
            auto expr = expression(ref);
            while (expr && expr->body.type_cast_desc()) {
                expr = expression(expr->body.type_cast_desc()->source_expr);
            }
            return expr && expr->body.kind == ebm::ExpressionKind::LITERAL_INT;
        }

        // The statements and the expressions that a walk went through. Equal ones are one in the EBM, so
        // there can be many ways to the same one (exponentially many in nested conditions); each is
        // visited once.
        struct Seen {
            std::unordered_set<std::uint64_t> statements, expressions;

            bool add(ebm::StatementRef ref) {
                return statements.insert(get_id(ref)).second;
            }

            bool add(ebm::ExpressionRef ref) {
                return expressions.insert(get_id(ref)).second;
            }
        };

        struct Changes {
            Seen seen;
            StateRoots written;
            StateRoots declared;
        };

       public:
        // Calls f for the statements and the expressions right below the body: those that are only
        // referred to (the reader of a read, the declaration of a name) are not below it
        template <class Body, class F>
        static void for_each_child(const Body& body, F&& f) {
            using ebmgen::is_container;
            body.visit([&](auto&& self, std::string_view name, auto&& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                    if (name != "io_ref" && name != "endian_expr" && !is_nil(value)) {
                        f(value);
                    }
                }
                else if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    if (!is_nil(value)) {
                        f(value);
                    }
                }
                else if constexpr (std::is_same_v<T, ebm::LoweredStatementRef> || std::is_same_v<T, ebm::LoweredExpressionRef>) {
                    self(self, name, value.id);
                }
                else if constexpr (ebmgen::AnyRef<T> || ebmgen::WeakAnyRef<T>) {
                    // a weak reference, a type, a name or a string
                }
                else
                    VISITOR_RECURSE_CONTAINER(self, name, value)
                else VISITOR_RECURSE(self, name, value)
            });
        }

       private:
        // the first declaration of a state variable of the name
        mutable std::unordered_map<std::string, StateRoot> states;

        // A state variable is a parameter of every function that uses it, and what uses it can refer
        // to the parameter of another function: its name tells which one it is
        StateRoot root_of_state(ebm::StatementRef ref, const ebm::IdentifierRef& name) const {
            auto ident = mapping.get_identifier(name);
            return ident ? states.try_emplace(ident->body.data, get_id(ref)).first->second : get_id(ref);
        }

        const ebm::Statement* statement(ebm::StatementRef ref) const {
            return mapping.get_statement(ref);
        }

        const ebm::Expression* expression(ebm::ExpressionRef ref) const {
            return mapping.get_expression(ref);
        }

        bool counts_offset(ebm::StatementRef io) const {
            auto stmt = statement(io);
            if (!stmt) {
                return false;
            }
            ebm::TypeRef type_ref;
            if (auto param = stmt->body.param_decl()) {
                type_ref = param->param_type;
            }
            else if (auto var = stmt->body.var_decl()) {
                type_ref = var->var_type;
            }
            auto type = is_nil(type_ref) ? nullptr : mapping.get_type(type_ref);
            auto desc = type ? type->body.io_input_desc() : nullptr;
            return desc && desc->has_absolute_offset();
        }

        void write_io(ebm::StatementRef io, Changes& changes) const {
            if (auto root = root_of_declaration(io)) {
                changes.written.insert(*root);
            }
            if (counts_offset(io)) {
                changes.written.insert(state_root_runtime_state);
            }
        }

        void write_place(ebm::ExpressionRef place, Changes& changes) const {
            if (is_nil(place)) {
                return;
            }
            if (auto root = root_of(place)) {
                changes.written.insert(*root);
            }
        }

        void collect_call(const ebm::CallDesc& call, Changes& changes) const {
            ebm::ExpressionRef receiver;
            auto fn = callee_of(call, &receiver);
            if (!fn) {
                return;
            }
            auto found = functions.find(get_id(fn->id));
            if (found == functions.end()) {
                return;
            }
            if (found->second.self) {
                write_place(receiver, changes);
            }
            for (auto i : found->second.params) {
                if (i < call.arguments.container.size()) {
                    write_place(call.arguments.container[i], changes);
                }
            }
        }

        void collect(ebm::ExpressionRef ref, Changes& changes) const {
            auto expr = expression(ref);
            if (!expr || !changes.seen.add(ref)) {
                return;
            }
            if (auto call = expr->body.call_desc()) {
                collect_call(*call, changes);
            }
            for_each_child(expr->body, [&](auto child) { collect(child, changes); });
        }

        void collect(ebm::StatementRef ref, Changes& changes) const {
            auto stmt = statement(ref);
            if (!stmt || !changes.seen.add(ref)) {
                return;
            }
            const auto& body = stmt->body;
            switch (body.kind) {
                case ebm::StatementKind::FUNCTION_DECL:
                case ebm::StatementKind::STRUCT_DECL:
                case ebm::StatementKind::ENUM_DECL:
                case ebm::StatementKind::FIELD_DECL:
                case ebm::StatementKind::PARAMETER_DECL:
                    return;
                case ebm::StatementKind::IF_STATEMENT:
                    if (is_error_check(*stmt)) {
                        return;
                    }
                    break;
                case ebm::StatementKind::VARIABLE_DECL:
                    if (auto root = root_of_declaration(ref); root && !body.var_decl()->is_reference()) {
                        changes.declared.insert(*root);
                    }
                    break;
                case ebm::StatementKind::ENDIAN_VARIABLE:
                    changes.declared.insert(get_id(ref));
                    break;
                case ebm::StatementKind::APPEND:
                    if (auto path = gathered.empty() ? std::nullopt : path_of(*body.target())) {
                        if (auto found = gathered.find(*path); found != gathered.end()) {
                            changes.written.insert(found->second);
                            break;
                        }
                    }
                    write_place(*body.target(), changes);
                    break;
                case ebm::StatementKind::ASSIGNMENT:
                case ebm::StatementKind::YIELD:
                    write_place(*body.target(), changes);
                    break;
                case ebm::StatementKind::FALLIBLE_CALL:
                    write_place(body.fallible_call()->target, changes);
                    break;
                case ebm::StatementKind::ARRAY_TO_INT:
                case ebm::StatementKind::INT_TO_ARRAY:
                    write_place(body.endian_convert()->target, changes);
                    break;
                case ebm::StatementKind::READ_DATA:
                    write_place(body.read_data()->target, changes);
                    if (!body.read_data()->attribute.is_peek()) {
                        write_io(body.read_data()->io_ref, changes);
                    }
                    break;
                case ebm::StatementKind::WRITE_DATA:
                    write_io(body.write_data()->io_ref, changes);
                    break;
                case ebm::StatementKind::SUB_BYTE_RANGE: {
                    auto range = body.sub_byte_range();
                    changes.declared.insert(*root_of_declaration(range->io_ref));
                    if (counts_offset(range->io_ref)) {
                        changes.written.insert(state_root_runtime_state);
                    }
                    if (auto bytes = range->expression()) {
                        if (range->stream_type == ebm::StreamType::OUTPUT) {
                            write_place(*bytes, changes);
                        }
                    }
                    else if (range->range_type == ebm::SubByteRangeType::bytes || range->stream_type == ebm::StreamType::OUTPUT) {
                        write_io(from_weak(range->parent_io_ref), changes);
                    }
                    break;
                }
                case ebm::StatementKind::INIT_CHECK: {
                    auto type = body.init_check()->init_check_type;
                    if (type == ebm::InitCheckType::union_init_decode || type == ebm::InitCheckType::union_set) {
                        write_place(body.init_check()->target_field, changes);
                    }
                    break;
                }
                default:
                    break;
            }
            for_each_child(body, [&](auto child) { collect(child, changes); });
        }

        void collect_declarations(ebm::StatementRef ref, std::vector<ebm::StatementRef>& result, Seen& seen) const {
            auto stmt = statement(ref);
            if (!stmt || !seen.add(ref)) {
                return;
            }
            switch (stmt->body.kind) {
                case ebm::StatementKind::FUNCTION_DECL:
                case ebm::StatementKind::STRUCT_DECL:
                case ebm::StatementKind::ENUM_DECL:
                case ebm::StatementKind::FIELD_DECL:
                case ebm::StatementKind::PARAMETER_DECL:
                    return;
                case ebm::StatementKind::VARIABLE_DECL:
                case ebm::StatementKind::ENDIAN_VARIABLE:
                    result.push_back(ref);
                    break;
                case ebm::StatementKind::SUB_BYTE_RANGE:
                    result.push_back(stmt->body.sub_byte_range()->io_ref);
                    break;
                default:
                    break;
            }
            for_each_child(stmt->body, [&](auto child) { collect_declarations(child, result, seen); });
        }

        void collect_declarations(ebm::ExpressionRef ref, std::vector<ebm::StatementRef>& result, Seen& seen) const {
            if (auto expr = expression(ref); expr && seen.add(ref)) {
                for_each_child(expr->body, [&](auto child) { collect_declarations(child, result, seen); });
            }
        }

        // The variables and the members that are used, each by the longest path that it is written
        // with: the place of an APPEND, and all others
        struct Uses {
            Seen seen;
            std::vector<std::string> paths;
            std::vector<std::pair<std::string, ebm::StatementRef>> appends;
            std::vector<ebm::ExpressionRef> indexed;  // the arrays of `a[i]` where i is not a constant
        };

        void collect_uses(ebm::ExpressionRef ref, Uses& uses) const {
            auto expr = expression(ref);
            if (!expr || !uses.seen.add(ref)) {
                return;
            }
            if (auto path = path_of(ref)) {
                uses.paths.push_back(std::move(*path));
                return;
            }
            if (auto call = expr->body.call_desc()) {
                ebm::ExpressionRef receiver;
                auto fn = callee_of(*call, &receiver);
                if (fn && !is_nil(fn->body.func_decl()->parent_format) && is_nil(receiver)) {
                    uses.paths.push_back("self/");
                }
            }
            if (expr->body.kind == ebm::ExpressionKind::INDEX_ACCESS && !is_constant(*expr->body.index()) && path_of(*expr->body.base())) {
                uses.indexed.push_back(*expr->body.base());
            }
            for_each_child(expr->body, [&](auto child) { collect_uses(child, uses); });
        }

        void collect_uses(ebm::StatementRef ref, Uses& uses) const {
            auto stmt = statement(ref);
            if (!stmt || !uses.seen.add(ref)) {
                return;
            }
            if (auto store = stmt->body.field_store()) {
                collect_uses(store->lowered_statement.id, uses);
                return;
            }
            if (stmt->body.kind == ebm::StatementKind::APPEND) {
                if (auto path = path_of(*stmt->body.target())) {
                    uses.appends.emplace_back(std::move(*path), stmt->id);
                    collect_uses(*stmt->body.value(), uses);
                    return;
                }
            }
            for_each_child(stmt->body, [&](auto child) { collect_uses(child, uses); });
        }

        // the arrays whose elements are gathered in a variable of their own
        std::unordered_map<std::string, StateRoot> gathered;

        static StateRoots visible(Changes&& changes) {
            for (auto root : changes.declared) {
                changes.written.erase(root);
            }
            return std::move(changes.written);
        }

       public:
        explicit StateFlow(const ebmgen::MappingTable& mapping, bool failure_is_exception)
            : mapping(mapping), failure_is_exception(failure_is_exception) {
            // a function that calls another one changes what that one does: until nothing is added
            bool added = true;
            while (added) {
                added = false;
                for (auto& stmt : mapping.module().statements) {
                    auto decl = stmt.body.func_decl();
                    if (!decl || is_nil(decl->body)) {
                        continue;
                    }
                    Changes changes;
                    collect(decl->body, changes);
                    auto roots = visible(std::move(changes));
                    FunctionEffects effects{.self = roots.contains(state_root_self)};
                    for (size_t i = 0; i < decl->params.container.size(); i++) {
                        if (is_copied(decl->params.container[i])) {
                            continue;
                        }
                        if (auto root = root_of_declaration(decl->params.container[i]); root && roots.contains(*root)) {
                            effects.params.insert(i);
                        }
                    }
                    auto& known = functions[get_id(stmt.id)];
                    if (known != effects) {
                        known = std::move(effects);
                        added = true;
                    }
                }
            }
        }

        // a parameter of a fn in the source is a copy of the argument: what the function does to it is not seen outside
        bool is_copied(ebm::StatementRef ref) const {
            auto stmt = statement(ref);
            auto param = stmt ? stmt->body.param_decl() : nullptr;
            if (!param || param->is_runtime_state() || param->is_state_variable()) {
                return false;
            }
            auto type = mapping.get_type(param->param_type);
            return type && type->body.kind != ebm::TypeKind::DECODER_INPUT && type->body.kind != ebm::TypeKind::ENCODER_INPUT && type->body.kind != ebm::TypeKind::PTR;
        }

        // `if IS_ERROR(x)`, where a failure is an exception
        bool is_error_check(const ebm::Statement& stmt) const {
            auto if_ = stmt.body.if_statement();
            auto cond = failure_is_exception && if_ ? expression(if_->condition.cond) : nullptr;
            return cond && cond->body.kind == ebm::ExpressionKind::IS_ERROR;
        }

        // The number of bytes and their place in the array are known
        static std::optional<std::pair<std::uint64_t, std::uint64_t>> whole_bytes_at(const ebm::IOData& io) {
            const auto fixed = [](const ebm::Size& size) -> std::optional<std::uint64_t> {
                if (size.unit != ebm::SizeUnit::BYTE_FIXED || !size.size()) {
                    return std::nullopt;
                }
                return size.size()->value();
            };
            const auto size = fixed(io.size);
            const auto offset = io.offset() ? fixed(*io.offset()) : std::optional<std::uint64_t>(0);
            if (io.attribute.is_peek() || !size || !offset) {
                return std::nullopt;
            }
            return std::pair(*offset, *size);
        }

        // Whether an array of bytes is used only by its elements at constant places (`b[1]`), and by
        // reads and writes of a part that is known: a language in which an array cannot be changed can
        // keep each of them in a variable
        bool is_used_by_byte(ebm::StatementRef variable) const {
            if (!whole_arrays) {
                whole_arrays.emplace();
                auto find = [&](const auto& item) {
                    ebm::ExpressionRef element_base, moved;
                    if constexpr (std::is_same_v<std::decay_t<decltype(item)>, ebm::Expression>) {
                        if (item.body.kind == ebm::ExpressionKind::INDEX_ACCESS && is_constant(*item.body.index())) {
                            element_base = *item.body.base();
                        }
                    }
                    else if constexpr (std::is_same_v<std::decay_t<decltype(item)>, ebm::Statement>) {
                        auto io = item.body.write_data() ? item.body.write_data() : item.body.read_data();
                        if (io && whole_bytes_at(*io)) {
                            moved = io->target;
                        }
                    }
                    for_each_child(item.body, [&](auto child) {
                        if constexpr (std::is_same_v<decltype(child), ebm::ExpressionRef>) {
                            auto expr = expression(child);
                            if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER || get_id(child) == get_id(element_base) || get_id(child) == get_id(moved)) {
                                return;
                            }
                            whole_arrays->insert(get_id(*expr->body.id()));
                        }
                    });
                };
                for (auto& expr : mapping.module().expressions) {
                    find(expr);
                }
                for (auto& stmt : mapping.module().statements) {
                    find(stmt);
                }
            }
            return !whole_arrays->contains(get_id(variable));
        }

        // `self/1/2/` for a member of a member of the object, `3/1/` for a member of a variable. Only
        // for a place that is there without a check: no element, no property, no reference.
        std::optional<std::string> path_of(ebm::ExpressionRef ref) const {
            auto expr = expression(ref);
            if (!expr) {
                return std::nullopt;
            }
            switch (expr->body.kind) {
                case ebm::ExpressionKind::SELF:
                    return "self/";
                case ebm::ExpressionKind::TYPE_CAST:
                    return path_of(expr->body.type_cast_desc()->source_expr);
                case ebm::ExpressionKind::MEMBER_ACCESS: {
                    auto base = path_of(*expr->body.base());
                    auto member = expression(*expr->body.member());
                    auto id = member ? member->body.id() : nullptr;
                    auto decl = id ? statement(from_weak(*id)) : nullptr;
                    if (!base || !decl || !decl->body.field_decl()) {
                        return std::nullopt;
                    }
                    if (decl->body.field_decl()->is_state_variable()) {
                        return std::to_string(*root_of_declaration(from_weak(*id))) + "/";
                    }
                    return *base + std::to_string(get_id(decl->id)) + "/";
                }
                case ebm::ExpressionKind::IDENTIFIER: {
                    auto decl = statement(from_weak(*expr->body.id()));
                    if (decl && decl->body.field_decl() && !decl->body.field_decl()->is_state_variable()) {
                        return "self/" + std::to_string(get_id(decl->id)) + "/";
                    }
                    if (!decl || !(decl->body.var_decl() || decl->body.param_decl())) {
                        return std::nullopt;
                    }
                    if (auto var = decl->body.var_decl(); var && var->is_reference()) {
                        return path_of(var->initial_value);
                    }
                    auto root = root_of(ref);
                    return root ? std::optional(std::to_string(*root) + "/") : std::nullopt;
                }
                default:
                    return std::nullopt;
            }
        }

        // The arrays that a loop only appends to: nothing in the loop reads them or changes them in
        // another way. The APPEND statements, one for each array.
        std::vector<ebm::StatementRef> only_appended(const std::vector<ebm::StatementRef>& statements, ebm::ExpressionRef condition) const {
            Uses uses;
            for (auto& ref : statements) {
                collect_uses(ref, uses);
            }
            collect_uses(condition, uses);
            std::vector<ebm::StatementRef> result;
            std::set<std::string> seen;
            for (auto& [path, append] : uses.appends) {
                const auto touches = [&](const std::string& other) { return other.starts_with(path) || path.starts_with(other); };
                bool other = false;
                for (auto& use : uses.paths) {
                    other = other || touches(use);
                }
                for (auto& [place, _] : uses.appends) {
                    other = other || (place != path && touches(place));
                }
                if (!other && seen.insert(path).second && !gathered.contains(path)) {
                    result.push_back(append);
                }
            }
            return result;
        }

        // From here on, an APPEND to the array changes the variable `root` and not the array
        void gather(const std::string& path, StateRoot root) {
            gathered.emplace(path, root);
        }

        void gather_end(const std::string& path) {
            gathered.erase(path);
        }

        std::optional<StateRoot> gathers(ebm::ExpressionRef array) const {
            auto path = gathered.empty() ? std::nullopt : path_of(array);
            auto found = path ? gathered.find(*path) : gathered.end();
            return found != gathered.end() ? std::optional(found->second) : std::nullopt;
        }

        // The arrays that a loop reads by an index that is not a constant, and that it does not change
        std::vector<ebm::ExpressionRef> indexed_arrays(const std::vector<ebm::StatementRef>& statements, ebm::ExpressionRef condition) const {
            Uses uses;
            Changes changes;
            for (auto& ref : statements) {
                collect_uses(ref, uses);
                collect(ref, changes);
            }
            collect_uses(condition, uses);
            collect(condition, changes);
            std::vector<ebm::ExpressionRef> result;
            std::set<std::string> seen;
            for (auto& array : uses.indexed) {
                auto root = root_of(array);
                if (root && !changes.written.contains(*root) && !changes.declared.contains(*root) && seen.insert(*path_of(array)).second) {
                    result.push_back(array);
                }
            }
            return result;
        }

        // The declarations of variables in the statement, in the order they are written; the reader
        // or the writer of a subrange is one
        std::vector<ebm::StatementRef> declarations_in(ebm::StatementRef ref) const {
            std::vector<ebm::StatementRef> result;
            Seen seen;
            collect_declarations(ref, result, seen);
            return result;
        }

        // The variable that the declaration makes; nothing for one that refers to a place. Variables
        // without a name that have the same type and value share one statement, so what tells them
        // apart is the reference and not the id of the statement.
        std::optional<StateRoot> root_of_declaration(ebm::StatementRef ref) const {
            auto stmt = statement(ref);
            if (!stmt) {
                return std::nullopt;
            }
            if (auto param = stmt->body.param_decl()) {
                return param->is_runtime_state() ? state_root_runtime_state : param->is_state_variable() ? root_of_state(ref, param->name) : get_id(ref);
            }
            if (auto field = stmt->body.field_decl(); field && field->is_state_variable()) {
                return root_of_state(ref, field->name);
            }
            if (auto var = stmt->body.var_decl()) {
                if (var->is_reference()) {
                    return root_of(var->initial_value);
                }
                auto name = is_nil(var->name) ? nullptr : mapping.get_identifier(to_any_ref(var->name));
                return name && name->body.data == "runtime_state" ? state_root_runtime_state : get_id(ref);
            }
            return get_id(ref);
        }

        // The variable that a store to the place changes: x of `x.a[i].b = v`
        std::optional<StateRoot> root_of(ebm::ExpressionRef place) const {
            auto expr = expression(place);
            if (!expr) {
                return std::nullopt;
            }
            switch (expr->body.kind) {
                case ebm::ExpressionKind::SELF:
                    return state_root_self;
                case ebm::ExpressionKind::MEMBER_ACCESS:
                case ebm::ExpressionKind::INDEX_ACCESS:
                    return root_of(*expr->body.base());
                case ebm::ExpressionKind::AS_ARG:
                    return root_of(expr->body.as_arg()->target_expr);
                case ebm::ExpressionKind::TYPE_CAST:
                    return root_of(expr->body.type_cast_desc()->source_expr);
                case ebm::ExpressionKind::ADDRESS_OF:
                case ebm::ExpressionKind::OPTIONAL_OF:
                    return root_of(*expr->body.target_expr());
                case ebm::ExpressionKind::IDENTIFIER: {
                    auto stmt = statement(from_weak(*expr->body.id()));
                    if (!stmt) {
                        return std::nullopt;
                    }
                    if (auto field = stmt->body.field_decl(); field && !is_nil(field->parent_struct)) {
                        return state_root_self;  // a field by its name alone
                    }
                    return root_of_declaration(from_weak(*expr->body.id()));
                }
                default:
                    return std::nullopt;
            }
        }

        // The declaration of the function that is called, and the object it is called on
        const ebm::Statement* callee_of(const ebm::CallDesc& call, ebm::ExpressionRef* receiver = nullptr) const {
            auto callee = expression(call.callee);
            if (!callee) {
                return nullptr;
            }
            if (callee->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                if (receiver) {
                    *receiver = *callee->body.base();
                }
                callee = expression(*callee->body.member());
            }
            if (!callee || callee->body.kind != ebm::ExpressionKind::IDENTIFIER) {
                return nullptr;
            }
            auto fn = statement(from_weak(*callee->body.id()));
            return fn && fn->body.func_decl() ? fn : nullptr;
        }

        bool changes_self(ebm::StatementRef function) const {
            auto stmt = statement(function);
            auto found = stmt ? functions.find(get_id(stmt->id)) : functions.end();
            return found != functions.end() && found->second.self;
        }

        // the places of the parameters that a call of the function changes
        std::set<size_t> changed_params(ebm::StatementRef function) const {
            auto stmt = statement(function);
            auto found = stmt ? functions.find(get_id(stmt->id)) : functions.end();
            return found != functions.end() ? found->second.params : std::set<size_t>{};
        }

        // The variables declared outside of the statements that they change
        StateRoots changed_by(const std::vector<ebm::StatementRef>& statements, const std::vector<ebm::ExpressionRef>& expressions = {}) const {
            Changes changes;
            for (auto& ref : statements) {
                if (!is_nil(ref)) {
                    collect(ref, changes);
                }
            }
            for (auto& ref : expressions) {
                if (!is_nil(ref)) {
                    collect(ref, changes);
                }
            }
            return visible(std::move(changes));
        }

        ControlFlow flow_of(ebm::StatementRef ref) const {
            ControlFlow flow;
            auto stmt = is_nil(ref) ? nullptr : statement(ref);
            if (!stmt) {
                return flow;
            }
            const auto& body = stmt->body;
            switch (body.kind) {
                case ebm::StatementKind::BLOCK:
                    return flow_of(body.block()->container);
                case ebm::StatementKind::IF_STATEMENT: {
                    if (is_error_check(*stmt)) {
                        return flow;
                    }
                    auto if_ = body.if_statement();
                    flow = flow_of(if_->then_block);
                    flow.join(flow_of(if_->else_block));
                    return flow;
                }
                case ebm::StatementKind::MATCH_STATEMENT:
                    return flow_of(body.match_statement()->lowered_if_statement.id);
                case ebm::StatementKind::ASSERT:
                    // `return false` in a function that gives a bool (ADR 0033)
                    return flow_of(body.assert_desc()->lowered_statement.id);
                case ebm::StatementKind::LENGTH_CHECK:
                    // the setter of a vector refuses a length: `return false`
                    return flow_of(body.length_check()->lowered_statement.id);
                case ebm::StatementKind::FIELD_STORE:
                    return flow_of(body.field_store()->lowered_statement.id);
                case ebm::StatementKind::LOOP_STATEMENT: {
                    auto loop = body.loop();
                    if (!is_nil(loop->lowered_statement.id)) {
                        return flow_of(loop->lowered_statement.id);
                    }
                    auto inside = flow_of(loop->body);
                    flow.returns = inside.returns;
                    flow.falls = loop->loop_type != ebm::LoopType::INFINITE || inside.breaks;
                    return flow;
                }
                case ebm::StatementKind::SUB_BYTE_RANGE: {
                    auto inside = flow_of(body.sub_byte_range()->io_statement);
                    inside.falls = true;
                    return inside;
                }
                case ebm::StatementKind::INIT_CHECK:
                    // a getter gives nothing for a member that is not there
                    flow.returns = body.init_check()->init_check_type == ebm::InitCheckType::union_get;
                    return flow;
                case ebm::StatementKind::RETURN:
                    return ControlFlow{.falls = false, .returns = true};
                case ebm::StatementKind::BREAK:
                    return ControlFlow{.falls = false, .breaks = true};
                case ebm::StatementKind::CONTINUE:
                    return ControlFlow{.falls = false, .continues = true};
                case ebm::StatementKind::ERROR_REPORT:
                case ebm::StatementKind::ERROR_RETURN:
                    return ControlFlow{.falls = false};
                default:
                    return flow;
            }
        }

        ControlFlow flow_of(const std::vector<ebm::StatementRef>& statements) const {
            ControlFlow flow;
            for (auto& ref : statements) {
                auto next = flow_of(ref);
                flow.falls = false;
                flow.join(next);
                if (!next.falls) {
                    break;
                }
            }
            return flow;
        }
    };

    // Whether the condition of a case of the union (a STRUCT_UNION type) reads a state variable:
    // directly, or through a getter or a function that takes one. Such a union keeps the tag that
    // names the case it holds also where the tags are left out (--omit-union-tag): a getter of a
    // field that the state chooses looks at the case the union holds, as the state may have
    // changed since the case was written.
    inline bool union_case_reads_state(const ebmgen::MappingTable& mapping, const ebm::Type& union_type) {
        auto desc = union_type.body.struct_union_desc();
        if (!desc) {
            return false;
        }
        auto takes_state = [&](const ebm::FunctionDecl& func) {
            for (auto& param : func.params.container) {
                auto stmt = mapping.get_statement(param);
                auto decl = stmt ? stmt->body.param_decl() : nullptr;
                if (decl && decl->is_state_variable()) {
                    return true;
                }
            }
            return false;
        };
        auto is_state = [&](ebm::StatementRef ref) {
            auto stmt = mapping.get_statement(ref);
            if (!stmt) {
                return false;
            }
            if (auto field = stmt->body.field_decl()) {
                return field->is_state_variable();
            }
            if (auto param = stmt->body.param_decl()) {
                return param->is_state_variable();
            }
            if (auto func = stmt->body.func_decl()) {
                return takes_state(*func);
            }
            if (auto property = stmt->body.property_decl()) {
                auto getter = mapping.get_statement(property->getter_function.id);
                auto func = getter ? getter->body.func_decl() : nullptr;
                return func && takes_state(*func);
            }
            return false;
        };
        std::unordered_set<std::uint64_t> seen;
        bool found = false;
        std::function<void(ebm::ExpressionRef)> walk = [&](ebm::ExpressionRef ref) {
            if (found || !seen.insert(get_id(ref)).second) {
                return;
            }
            auto expr = mapping.get_expression(ref);
            if (!expr) {
                return;
            }
            // a name refers to its declaration weakly: for_each_child does not give it
            if (auto id = expr->body.id(); id && is_state(from_weak(*id))) {
                found = true;
                return;
            }
            StateFlow::for_each_child(expr->body, [&](auto child) {
                using T = std::decay_t<decltype(child)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    walk(child);
                }
                else if (is_state(child)) {
                    found = true;
                }
            });
        };
        auto match_stmt = mapping.get_statement(desc->lowered_match_statement.id);
        auto match = match_stmt ? match_stmt->body.match_statement() : nullptr;
        if (!match) {
            return false;
        }
        if (!is_nil(match->target)) {
            walk(match->target);
        }
        for (auto& branch_ref : match->branches.container) {
            auto branch = mapping.get_statement(branch_ref);
            if (auto b = branch ? branch->body.match_branch() : nullptr) {
                walk(b->condition.cond);
            }
        }
        return found;
    }

    // A name of each case of a union, from the condition that chooses it, in the order of the cases
    // (the same as the labels of nast2ts): a value is its decimal value, an enum member its name,
    // a range `2..4` (`2..`, `..4`), several values joined with ", ", and `..` the case of `..` or else.
    // A condition that is not a value of the target of a match nor `field == value` is `case<k>`
    // (k the place of the case, 1 first), which moves when a case is put before it.
    inline std::vector<std::string> union_case_labels(const ebmgen::MappingTable& mapping, const ebm::Type& union_type) {
        std::vector<std::string> labels;
        auto desc = union_type.body.struct_union_desc();
        if (!desc) {
            return labels;
        }
        const auto count = desc->variant_desc.members.container.size();
        for (size_t i = 0; i < count; i++) {
            labels.push_back(std::format("case{}", i + 1));
        }
        auto match_stmt = mapping.get_statement(desc->lowered_match_statement.id);
        auto match = match_stmt ? match_stmt->body.match_statement() : nullptr;
        if (!match || match->branches.container.size() != count) {
            return labels;  // the cases are not known one by one
        }
        std::function<std::optional<std::string>(ebm::ExpressionRef)> value = [&](ebm::ExpressionRef ref) -> std::optional<std::string> {
            auto expr = mapping.get_expression(ref);
            if (!expr) {
                return std::nullopt;
            }
            auto& b = expr->body;
            switch (b.kind) {
                case ebm::ExpressionKind::LITERAL_INT:
                    return std::to_string(b.int_value()->value());
                case ebm::ExpressionKind::LITERAL_INT64:
                    return std::to_string(static_cast<std::int64_t>(*b.int64_value()));
                case ebm::ExpressionKind::LITERAL_BOOL:
                    return *b.bool_value() ? "true" : "false";
                case ebm::ExpressionKind::LITERAL_CHAR:
                    return std::to_string(b.char_value()->value());
                case ebm::ExpressionKind::LITERAL_STRING: {
                    auto str = mapping.get_string_literal(*b.string_value());
                    if (!str) {
                        return std::nullopt;
                    }
                    return "\"" + str->body.data + "\"";
                }
                case ebm::ExpressionKind::ENUM_MEMBER: {
                    auto member = mapping.get_expression(*b.member());
                    auto id = member ? member->body.id() : nullptr;
                    auto name = id ? mapping.get_identifier(*id) : nullptr;
                    if (!name) {
                        return std::nullopt;
                    }
                    return name->body.data;
                }
                case ebm::ExpressionKind::UNARY_OP: {
                    if (*b.uop() != ebm::UnaryOp::minus_sign) {
                        return std::nullopt;
                    }
                    auto inner = value(*b.operand());
                    if (!inner) {
                        return std::nullopt;
                    }
                    return "-" + *inner;
                }
                case ebm::ExpressionKind::TYPE_CAST:
                    return value(b.type_cast_desc()->source_expr);
                default:
                    return std::nullopt;
            }
        };
        auto is_wildcard = [&](ebm::ExpressionRef ref) {
            auto expr = mapping.get_expression(ref);
            return expr && expr->body.kind == ebm::ExpressionKind::RANGE && is_nil(*expr->body.start()) && is_nil(*expr->body.end());
        };
        // one value of a match: 1, 2..4, 2.., ..4
        auto match_value = [&](ebm::ExpressionRef ref) -> std::optional<std::string> {
            auto expr = mapping.get_expression(ref);
            if (expr && expr->body.kind == ebm::ExpressionKind::RANGE) {
                std::string a, z;
                if (!is_nil(*expr->body.start())) {
                    auto v = value(*expr->body.start());
                    if (!v) {
                        return std::nullopt;
                    }
                    a = *v;
                }
                if (!is_nil(*expr->body.end())) {
                    auto v = value(*expr->body.end());
                    if (!v) {
                        return std::nullopt;
                    }
                    z = *v;
                }
                return a + ".." + z;
            }
            return value(ref);
        };
        auto is_field = [&](ebm::ExpressionRef ref) {
            auto expr = mapping.get_expression(ref);
            return expr && (expr->body.kind == ebm::ExpressionKind::IDENTIFIER || expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS);
        };
        for (size_t i = 0; i < count; i++) {
            auto branch = mapping.get_statement(match->branches.container[i]);
            auto b = branch ? branch->body.match_branch() : nullptr;
            if (!b) {
                continue;
            }
            const auto cond = b->condition.cond;
            if (is_wildcard(cond)) {
                labels[i] = "..";
                continue;
            }
            auto expr = mapping.get_expression(cond);
            if (!is_nil(match->target)) {
                if (expr && expr->body.kind == ebm::ExpressionKind::OR_COND) {
                    std::string joined;
                    bool all = true;
                    for (auto& e : expr->body.or_cond()->container) {
                        auto part = match_value(e);
                        if (!part) {
                            all = false;
                            break;
                        }
                        joined = joined.empty() ? *part : joined + ", " + *part;
                    }
                    if (all) {
                        labels[i] = joined;
                    }
                }
                else if (auto part = match_value(cond)) {
                    labels[i] = *part;
                }
                continue;
            }
            // a chain of if / elif / else: `field == value`
            if (expr && expr->body.kind == ebm::ExpressionKind::BINARY_OP && *expr->body.bop() == ebm::BinaryOp::equal) {
                auto l = *expr->body.left();
                auto r = *expr->body.right();
                for (auto [f, v] : {std::pair{l, r}, std::pair{r, l}}) {
                    if (!is_field(f)) {
                        continue;
                    }
                    if (auto part = value(v)) {
                        labels[i] = *part;
                        break;
                    }
                }
            }
        }
        // two cases of one name (`if a == 1` and `elif b == 1`) cannot be told apart by it: they are case<k>
        std::unordered_map<std::string, size_t> uses;
        for (auto& label : labels) {
            uses[label]++;
        }
        for (size_t i = 0; i < count; i++) {
            if (uses[labels[i]] > 1) {
                labels[i] = std::format("case{}", i + 1);
            }
        }
        return labels;
    }

    // The fields of the unions (not state variables) whose case a state chooses (union_case_reads_state).
    // Their getters ask which case the union holds (HOLDS_ALTERNATIVE, ADR 0089), so a language whose
    // union does not tell its case by itself keeps a tag for these unions only.
    inline std::unordered_set<std::uint64_t> union_fields_whose_case_reads_state(const ebmgen::MappingTable& mapping) {
        std::unordered_set<std::uint64_t> fields;
        for (auto& stmt : mapping.module().statements) {
            auto field = stmt.body.field_decl();
            if (!field || field->is_state_variable()) {
                continue;
            }
            auto type = mapping.get_type(field->field_type);
            if (type && type->body.kind == ebm::TypeKind::STRUCT_UNION && union_case_reads_state(mapping, *type)) {
                fields.insert(get_id(stmt.id));
            }
        }
        return fields;
    }

}  // namespace ebmcodegen::util
