/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/common.hpp>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

// `a = b` copies an array and a format. In many languages it only makes a second name of the
// same object, so the generated code has to copy it, unless nothing can see the difference.
// This finds the places where the copy is needed.
namespace ebmcodegen::util {

    struct ValueCopies {
        using Id = std::uint64_t;
        // ASSIGNMENT, VARIABLE_DECL, APPEND or RETURN -> its value, to be copied there
        std::unordered_map<Id, Id> values;
        // the body of a function -> the parameters to be copied at its start
        std::unordered_map<Id, std::vector<ebm::StatementRef>> parameters;
        // the variables and the fields with a store into an element or into a field of them, and with an append;
        // also those whose value becomes the value of such a one without a copy
        std::set<Id> changed;
        std::set<Id> appended;
        // a value is copied that holds other values that have to be copied: a format, an array of arrays
        bool nested = false;
        // the functions that were looked at: each statement in one -> the function, and a function ->
        // the functions that it calls (for a language in which a copy needs what the caller has, C)
        std::unordered_map<Id, Id> statement_functions;
        std::unordered_map<Id, std::set<Id>> calls;
        // ValueSharing::assign_frees: the ASSIGNMENTs that free the value that the target had. Each gives the target
        // a value of its own: a copy (the values that are not in `values` are copied as well)
        std::set<Id> frees;

        bool copies(Id statement, Id value) const {
            auto found = values.find(statement);
            return found != values.end() && found->second == value;
        }
    };

    // The types for which `a = b` gives a second name to the elements or the fields of b
    struct ValueSharing {
        bool bytes = false;   // [..]u8, and [4]u8 if `array` is set as well
        bool vector = false;  // the other [..]T
        bool array = false;   // the other [4]T
        bool format = false;
        // a format that holds itself, and a union of fields, if `format` is false
        bool recursive_format = false;
        bool union_field = false;
        // a parameter cannot be stored into: one that is becomes a variable at the start of the function
        bool constant_parameters = false;
        // a language with no garbage collector (C): an assignment frees the value that the target had, if the value
        // that it gets is its own (a copy, or the value of a variable that frees what it holds). That changes the
        // old value for those that share it, which are copied then; the assignment copies as well (ValueCopies::frees)
        bool assign_frees = false;
        // a variable that gets a value is another name of the place of that value (the interpreter ebm2rmw): an
        // assignment writes over the place, which changes the value for all names of it
        bool assign_in_place = false;
    };

    // How the elements of an array are copied
    enum class ValueForm {
        bytes,   // [..]u8 and [4]u8
        plain,   // an array of numbers or enums: a copy of the array is a copy of the value
        nested,  // what it holds has to be copied as well
    };

    ValueForm value_form(auto&& ctx, ebm::TypeRef ref) {
        auto type = ctx.get(ref);
        auto element = type && type->body.element_type() ? ctx.get(*type->body.element_type()) : nullptr;
        if (!element) {
            return ValueForm::nested;
        }
        switch (element->body.kind) {
            case ebm::TypeKind::UINT:
                return element->body.size()->value() == 8 ? ValueForm::bytes : ValueForm::plain;
            case ebm::TypeKind::INT:
            case ebm::TypeKind::USIZE:
            case ebm::TypeKind::FLOAT:
            case ebm::TypeKind::BOOL:
            case ebm::TypeKind::ENUM:
                return ValueForm::plain;
            default:
                return ValueForm::nested;
        }
    }

    // the code of a value, to be followed by `.f()`
    inline std::string receiver_of(std::string value) {
        const bool simple = std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '.' || c == '$'; });
        return simple ? value : "(" + value + ")";
    }

    // whether two values have something in common after `a = b`: a format that is copied by the
    // language has, if one of its fields has
    bool is_shared_type(auto&& ctx, const ValueSharing& sharing, ebm::TypeRef ref, std::set<std::uint64_t>& seen) {
        auto type = ctx.get(ref);
        if (!type || !seen.insert(get_id(ref)).second) {
            return false;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::VECTOR:
            case ebm::TypeKind::ARRAY: {
                auto element = ctx.get(*type->body.element_type());
                const bool is_byte = element && element->body.kind == ebm::TypeKind::UINT && element->body.size()->value() == 8;
                const bool is_vector = type->body.kind == ebm::TypeKind::VECTOR;
                const bool shared = is_byte ? sharing.bytes && (is_vector || sharing.array) : is_vector ? sharing.vector
                                                                                                        : sharing.array;
                return shared || is_shared_type(ctx, sharing, *type->body.element_type(), seen);
            }
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                if (sharing.format || (sharing.recursive_format && type->body.kind == ebm::TypeKind::RECURSIVE_STRUCT)) {
                    return true;
                }
                auto decl = ctx.get(from_weak(*type->body.id()));
                auto fields = decl ? decl->body.struct_decl() : nullptr;
                if (!fields) {
                    return false;
                }
                for (auto& field_ref : fields->fields.container) {
                    auto field = ctx.get(field_ref);
                    auto decl = field ? field->body.field_decl() : nullptr;
                    if (decl && is_shared_type(ctx, sharing, decl->field_type, seen)) {
                        return true;
                    }
                }
                return false;
            }
            case ebm::TypeKind::STRUCT_UNION:
            case ebm::TypeKind::VARIANT: {
                if (sharing.union_field) {
                    return true;
                }
                auto& members = type->body.variant_desc() ? type->body.variant_desc()->members : type->body.struct_union_desc()->variant_desc.members;
                for (auto& member : members.container) {
                    if (is_shared_type(ctx, sharing, member, seen)) {
                        return true;
                    }
                }
                return false;
            }
            default:
                return false;
        }
    }

    template <class Ctx>
    struct ValueCopyAnalysis {
        using Id = ValueCopies::Id;

        struct Node {
            ebm::StatementRef ref;
            const ebm::Statement* stmt = nullptr;
            Node* parent = nullptr;
            std::vector<std::unique_ptr<Node>> children;
            // of the statement itself, without the statements in it
            std::set<Id> used;
            std::set<Id> changed;
        };

        // A change is one of the array x (`x[i] = 1`, `x[x.length] = 1`) or of what its elements hold
        // (`x[i].y = 1`), which is one of the array as well. This is the name of the second.
        static Id elements_of(Id declaration) {
            return declaration | (Id(1) << 63);
        }

        // `x.y[i].z`: the declarations of x, y and z
        struct Place {
            std::vector<Id> path;
            std::vector<size_t> depth;  // the number of `[i]` after each
            ebm::ExpressionRef expr;
            bool of_self = false;

            bool ends_in_element() const {
                return !depth.empty() && depth.back() != 0;
            }
            // what a change has to name to be one of the value
            Id value() const {
                return path.empty() ? 0 : ends_in_element() ? elements_of(path.back()) : path.back();
            }
        };

        struct Edge {
            Node* node;
            ebm::ExpressionRef value;
            Place source;
            std::optional<Id> local;  // the variable that gets the value; another place outlives the function
            Id to = 0;                // the place that gets the value (Place::value), or the function that returns it
            bool copied = false;
        };

        // A value gets to a declaration, or to the result of a function, without a copy
        struct Flow {
            Id source;
            Id target;
        };

        struct Changes {
            std::set<Id> declarations;
            bool self = false;
        };

        Ctx& ctx;
        const ValueSharing& sharing;
        // the ASSIGNMENTs that free the old value of the target (ValueSharing::assign_frees), from the pass before
        const std::set<Id>& freeing;
        ValueCopies result;
        std::vector<Flow> flows;
        std::vector<std::unique_ptr<Node>> roots;  // of all functions
        std::vector<Edge> kept;                    // the edges whose target outlives the function
        Id current_function = 0;                   // the function that add_function looks at
        // what is changed in a value that is there already: not by the decode that makes the value
        std::set<Id> changed_fields;
        std::set<Id> stored_formats;  // those with a function that stores into a field of its own
        std::map<Id, Changes> functions;

        static ebm::StatementRef statement_ref(Id id) {
            return ebm::StatementRef{ebmgen::varint(id).value()};
        }

        static ebm::StatementRef declaration_of(Id changed) {
            return statement_ref(changed & ~(Id(1) << 63));
        }

        // two references can be to one statement
        Id id_of(ebm::StatementRef ref) {
            auto stmt = ctx.get(ref);
            return stmt ? get_id(stmt->id) : get_id(ref);
        }

        // ---- places ----

        std::optional<Place> place_of(ebm::ExpressionRef ref) {
            auto expr = ctx.get(ref);
            if (!expr) {
                return std::nullopt;
            }
            switch (expr->body.kind) {
                case ebm::ExpressionKind::SELF:
                    return Place{.expr = ref, .of_self = true};
                case ebm::ExpressionKind::IDENTIFIER: {
                    auto id = from_weak(*expr->body.id());
                    auto decl = ctx.get(id);
                    if (auto var = decl ? decl->body.var_decl() : nullptr; var && var->is_reference()) {
                        if (auto place = place_of(var->initial_value)) {
                            place->expr = ref;
                            place->path.push_back(id_of(id));
                            place->depth.push_back(0);
                            return place;
                        }
                    }
                    return Place{.path = {id_of(id)}, .depth = {0}, .expr = ref};
                }
                case ebm::ExpressionKind::MEMBER_ACCESS: {
                    auto place = place_of(*expr->body.base());
                    auto member = place_of(*expr->body.member());
                    if (!place || !member) {
                        return std::nullopt;
                    }
                    place->path.insert(place->path.end(), member->path.begin(), member->path.end());
                    place->depth.insert(place->depth.end(), member->depth.begin(), member->depth.end());
                    place->expr = ref;
                    return place;
                }
                case ebm::ExpressionKind::INDEX_ACCESS: {
                    auto place = place_of(*expr->body.base());
                    if (place) {
                        place->expr = ref;
                        if (!place->depth.empty()) {
                            place->depth.back()++;
                        }
                    }
                    return place;
                }
                case ebm::ExpressionKind::TYPE_CAST: {
                    auto place = place_of(expr->body.type_cast_desc()->source_expr);
                    if (place) {
                        place->expr = ref;
                    }
                    return place;
                }
                default:
                    return std::nullopt;
            }
        }

        bool is_shared(ebm::TypeRef ref) {
            std::set<Id> seen;
            return is_shared_type(ctx, sharing, ref, seen);
        }

        bool is_shared(ebm::ExpressionRef ref) {
            auto expr = ctx.get(ref);
            return expr && is_shared(expr->body.type);
        }

        enum class Store {
            assign,  // the place gets another value: the old one stays as it is
            append,  // the array at the place gets another element
            fill,    // the value at the place is changed
        };

        // the place that is stored into, and what holds it
        static void stored(std::set<Id>& changed, const Place& place, Store store) {
            for (size_t i = 0; i < place.path.size(); i++) {
                const bool last = i + 1 == place.path.size();
                // the number of arrays, one in the other, that the change is in
                const size_t arrays = place.depth[i] + (!last ? 1 : store == Store::append ? 1 : store == Store::fill ? 2 : 0);
                if (arrays == 0) {
                    continue;
                }
                changed.insert(place.path[i]);
                if (arrays > 1) {
                    changed.insert(elements_of(place.path[i]));
                }
            }
        }

        void stored(Node& node, ebm::ExpressionRef target, Store store) {
            if (auto place = place_of(target)) {
                stored(node.changed, *place, store);
            }
        }

        // ---- the statements of a function ----

        const ebm::FunctionDecl* function_of(ebm::ExpressionRef callee, std::optional<Place>& receiver, Id& id) {
            auto place = place_of(callee);
            if (!place || place->path.empty()) {
                return nullptr;
            }
            id = place->path.back();
            auto decl = ctx.get(statement_ref(id));
            auto func = decl ? decl->body.func_decl() : nullptr;
            if (func) {
                place->path.pop_back();
                place->depth.pop_back();
                receiver = std::move(place);
            }
            return func;
        }

        void called(Node& node, Id function, const Place& receiver) {
            auto changes = changes_of(function);
            node.changed.insert(changes.declarations.begin(), changes.declarations.end());
            if (changes.self) {
                stored(node.changed, receiver, Store::fill);
            }
        }

        // encode and decode of a format call the functions of the .bgn in it
        void codec_called(Node& node, const ebm::IOData& io) {
            auto type = ctx.get(io.data_type);
            while (type && type->body.element_type()) {
                type = ctx.get(*type->body.element_type());
            }
            if (!type || !type->body.id()) {
                return;
            }
            auto decl = ctx.get(from_weak(*type->body.id()));
            auto fields = decl ? decl->body.struct_decl() : nullptr;
            if (!fields) {
                return;
            }
            const bool write = node.stmt->body.kind == ebm::StatementKind::WRITE_DATA;
            if (auto function = write ? fields->encode_fn() : fields->decode_fn(); function && !is_nil(*function)) {
                called(node, id_of(*function), {});
            }
        }

        // the expressions of a statement that were walked
        struct Seen {
            std::set<Id> with_statements;
            std::set<Id> without_statements;
            bool statements = true;  // whether the statements in an expression get nodes
        };

        void add_expression(Node& node, ebm::ExpressionRef ref, Seen& seen) {
            if (is_nil(ref) || !(seen.statements ? seen.with_statements : seen.without_statements).insert(get_id(ref)).second) {
                return;
            }
            auto expr = ctx.get(ref);
            if (!expr) {
                return;
            }
            if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
                node.used.insert(id_of(from_weak(*expr->body.id())));
                return;
            }
            if (auto call = expr->body.call_desc()) {
                std::optional<Place> receiver;
                Id id = 0;
                if (function_of(call->callee, receiver, id)) {
                    called(node, id, *receiver);
                }
            }
            if (auto lowered = expr->body.lowered_expr(); lowered && !is_nil(lowered->id) && expr->body.kind == ebm::ExpressionKind::CONDITIONAL) {
                // The `if` that it is lowered to has the same values in it. With nodes for the statements
                // of both, each `x ? a : b` in another one would double their number.
                const bool outer = std::exchange(seen.statements, false);
                add_expression(node, *expr->body.condition(), seen);
                add_expression(node, *expr->body.then(), seen);
                add_expression(node, *expr->body.else_(), seen);
                seen.statements = outer;
                add_expression(node, lowered->id, seen);
                return;
            }
            add_body(node, expr->body, seen);
        }

        void add_body(Node& node, const auto& body, Seen& seen) {
            auto walk = [&](auto&& self, const char* name, const auto& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    add_expression(node, value, seen);
                }
                else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                    if (seen.statements && std::string_view(name) != "io_ref" && !is_nil(value)) {
                        add_statement(node, value);
                    }
                }
                else if constexpr (std::is_same_v<T, ebm::WeakStatementRef>) {
                    // the declaration of a name, or the loop of a `break`
                }
                else if constexpr (std::is_pointer_v<T>) {
                    if (value) {
                        self(self, name, *value);
                    }
                }
                else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                    if constexpr (std::is_class_v<typename T::value_type>) {
                        for (auto& elem : value) {
                            self(self, name, elem);
                        }
                    }
                }
                else if constexpr (requires { value.visit(self); }) {
                    value.visit(self);
                }
            };
            body.visit(walk);
        }

        void add_statement(Node& parent, ebm::StatementRef ref) {
            auto stmt = ctx.get(ref);
            if (!stmt || stmt->body.kind == ebm::StatementKind::FUNCTION_DECL || stmt->body.kind == ebm::StatementKind::STRUCT_DECL) {
                return;
            }
            for (auto p = &parent; p; p = p->parent) {
                if (get_id(p->ref) == get_id(stmt->id)) {
                    return;
                }
            }
            auto& node = *parent.children.emplace_back(std::make_unique<Node>());
            node.ref = stmt->id;
            node.stmt = stmt;
            node.parent = &parent;
            Seen seen;
            add_body(node, stmt->body, seen);
            switch (stmt->body.kind) {
                case ebm::StatementKind::ASSIGNMENT:
                    // an assignment that frees the old value changes it, for the values that share it
                    stored(node, *stmt->body.target(), sharing.assign_in_place || freeing.contains(get_id(stmt->id)) ? Store::fill : Store::assign);
                    break;
                case ebm::StatementKind::APPEND:
                    stored(node, *stmt->body.target(), Store::append);
                    break;
                case ebm::StatementKind::READ_DATA:
                    stored(node, stmt->body.read_data()->target, Store::fill);
                    codec_called(node, *stmt->body.read_data());
                    break;
                case ebm::StatementKind::WRITE_DATA:
                    codec_called(node, *stmt->body.write_data());
                    break;
                default:
                    break;
            }
        }

        std::unique_ptr<Node> tree_of(const ebm::FunctionDecl& func) {
            auto root = std::make_unique<Node>();
            root->stmt = ctx.get(func.body);
            if (root->stmt) {
                root->ref = root->stmt->id;
                Seen seen;
                add_body(*root, root->stmt->body, seen);
            }
            return root;
        }

        static void each(Node& node, auto&& f) {
            f(node);
            for (auto& child : node.children) {
                each(*child, f);
            }
        }

        // what a call of the function changes, except its own variables
        Changes changes_of(Id function) {
            if (auto found = functions.find(function); found != functions.end()) {
                return found->second;
            }
            functions[function] = {};  // a function that calls itself
            auto decl = ctx.get(statement_ref(function));
            auto func = decl ? decl->body.func_decl() : nullptr;
            if (!func) {
                return {};
            }
            Changes changes;
            auto root = tree_of(*func);
            each(*root, [&](Node& node) {
                for (auto id : node.changed) {
                    auto changed = ctx.get(declaration_of(id));
                    if (changed && !changed->body.var_decl()) {
                        changes.declarations.insert(id);
                    }
                }
                if (node.stmt && (node.stmt->body.kind == ebm::StatementKind::ASSIGNMENT || node.stmt->body.kind == ebm::StatementKind::APPEND)) {
                    if (auto place = place_of(*node.stmt->body.target()); place && place->of_self) {
                        changes.self = true;
                    }
                }
            });
            changes.self = changes.self || !changes.declarations.empty();
            functions[function] = changes;
            return changes;
        }

        // ---- what runs after a statement ----

        static bool declares(const Node& node, Id variable) {
            if (get_id(node.ref) == variable) {
                return true;
            }
            for (auto& child : node.children) {
                if (declares(*child, variable)) {
                    return true;
                }
            }
            return false;
        }

        static bool is_loop(const Node& node) {
            return node.stmt && node.stmt->body.kind == ebm::StatementKind::LOOP_STATEMENT;
        }

        // the statements that can run after `node` while `variable` is the same one
        static std::vector<Node*> after(Node& node, std::optional<Id> variable) {
            std::vector<Node*> nodes;
            if (node.stmt->body.kind == ebm::StatementKind::RETURN) {
                return nodes;
            }
            auto cur = &node;
            while (auto parent = cur->parent) {
                bool jumped = false;
                if (parent->stmt && parent->stmt->body.block()) {
                    bool behind = false;
                    for (auto& child : parent->children) {
                        if (!behind) {
                            behind = child.get() == cur;
                            continue;
                        }
                        nodes.push_back(child.get());
                        auto kind = child->stmt->body.kind;
                        if (kind == ebm::StatementKind::RETURN || kind == ebm::StatementKind::ERROR_REPORT || kind == ebm::StatementKind::ERROR_RETURN) {
                            return nodes;
                        }
                        if (kind == ebm::StatementKind::BREAK || kind == ebm::StatementKind::CONTINUE) {
                            auto loop = parent;
                            while (loop && !is_loop(*loop)) {
                                loop = loop->parent;
                            }
                            if (!loop || (variable && declares(*loop, *variable))) {
                                return nodes;
                            }
                            if (kind == ebm::StatementKind::CONTINUE) {
                                nodes.push_back(loop);
                            }
                            cur = loop;
                            jumped = true;
                            break;
                        }
                    }
                    if (jumped) {
                        continue;
                    }
                    for (auto& child : parent->children) {
                        if (variable && get_id(child->ref) == *variable) {
                            return nodes;
                        }
                    }
                }
                else if (is_loop(*parent)) {
                    if (variable && declares(*parent, *variable)) {
                        return nodes;
                    }
                    nodes.push_back(parent);
                }
                cur = parent;
            }
            return nodes;
        }

        static bool any_of(const std::vector<Node*>& nodes, auto&& f) {
            bool found = false;
            for (auto node : nodes) {
                each(*node, [&](Node& n) { found = found || f(n); });
            }
            return found;
        }

        // ---- the copies ----

        std::optional<Id> variable_of(const Place& place) {
            if (place.path.size() != 1 || place.ends_in_element() || place.of_self) {
                return std::nullopt;
            }
            auto decl = ctx.get(statement_ref(place.path[0]));
            if (!decl || !decl->body.var_decl()) {
                return std::nullopt;
            }
            return place.path[0];
        }

        // the values that the expression can have: `a` and `b` of `x ? a : b`
        std::vector<ebm::ExpressionRef> values_of(ebm::ExpressionRef ref) {
            auto expr = ctx.get(ref);
            if (expr && expr->body.kind == ebm::ExpressionKind::TYPE_CAST) {
                return values_of(expr->body.type_cast_desc()->source_expr);
            }
            if (!expr || expr->body.kind != ebm::ExpressionKind::CONDITIONAL) {
                return {ref};
            }
            auto values = values_of(*expr->body.then());
            auto others = values_of(*expr->body.else_());
            values.insert(values.end(), others.begin(), others.end());
            return values;
        }

        // `value` is one of the values that `whole` can have
        void add_edge(std::vector<Edge>& edges, Node& node, ebm::ExpressionRef whole, ebm::ExpressionRef value, std::optional<ebm::ExpressionRef> target) {
            auto source = place_of(value);
            if (!source || source->path.empty()) {
                return;  // a new value
            }
            Edge edge{.node = &node, .value = whole, .source = std::move(*source)};
            if (node.stmt->body.kind == ebm::StatementKind::VARIABLE_DECL) {
                edge.local = get_id(node.ref);
                edge.to = get_id(node.ref);
            }
            else if (target) {
                if (auto place = place_of(*target)) {
                    edge.to = place->value();
                    if (node.stmt->body.kind == ebm::StatementKind::APPEND) {
                        edge.to = place->path.empty() ? 0 : elements_of(place->path.back());
                    }
                    else {
                        edge.local = variable_of(*place);
                    }
                }
            }
            edges.push_back(std::move(edge));
        }

        static bool is_store(const Node& node) {
            return node.stmt && (node.stmt->body.kind == ebm::StatementKind::ASSIGNMENT || node.stmt->body.kind == ebm::StatementKind::APPEND);
        }

        // decode fills a value before anything else can have it
        static bool is_part_of_read(const Node& node) {
            for (auto p = &node; p; p = p->parent) {
                if (p->stmt && p->stmt->body.kind == ebm::StatementKind::READ_DATA) {
                    return true;
                }
            }
            return false;
        }

        // the declaration that the value is of, or the function that returns it
        std::optional<Id> origin_of(ebm::ExpressionRef value) {
            auto expr = ctx.get(value);
            if (auto call = expr ? expr->body.call_desc() : nullptr) {
                std::optional<Place> receiver;
                Id id = 0;
                return function_of(call->callee, receiver, id) ? std::optional<Id>(id) : std::nullopt;
            }
            auto place = place_of(value);
            return place && !place->path.empty() ? std::optional<Id>(place->value()) : std::nullopt;
        }

        void add_flow(ebm::ExpressionRef value, Id target) {
            if (is_nil(value) || !is_shared(value)) {
                return;
            }
            for (auto one : values_of(value)) {
                if (auto source = origin_of(one)) {
                    flows.push_back({.source = *source, .target = target});
                }
            }
        }

        // the arguments of the calls in the statement
        void add_argument_flows(const auto& body, std::set<Id>& seen) {
            auto walk = [&](auto&& self, const char* name, const auto& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    auto expr = is_nil(value) || !seen.insert(get_id(value)).second ? nullptr : ctx.get(value);
                    if (!expr) {
                        return;
                    }
                    if (auto call = expr->body.call_desc()) {
                        std::optional<Place> receiver;
                        Id id = 0;
                        if (auto func = function_of(call->callee, receiver, id)) {
                            if (current_function) {
                                result.calls[current_function].insert(id);
                            }
                            auto& params = func->params.container;
                            for (size_t i = 0; i < params.size() && i < call->arguments.container.size(); i++) {
                                add_flow(call->arguments.container[i], id_of(params[i]));
                            }
                        }
                    }
                    add_argument_flows(expr->body, seen);
                }
                else if constexpr (std::is_same_v<T, ebm::StatementRef> || std::is_same_v<T, ebm::WeakStatementRef>) {
                    // a statement in it has its own node
                }
                else if constexpr (std::is_pointer_v<T>) {
                    if (value) {
                        self(self, name, *value);
                    }
                }
                else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                    if constexpr (std::is_class_v<typename T::value_type>) {
                        for (auto& elem : value) {
                            self(self, name, elem);
                        }
                    }
                }
                else if constexpr (requires { value.visit(self); }) {
                    value.visit(self);
                }
            };
            body.visit(walk);
        }

        void set_copied(const Edge& edge) {
            result.values[get_id(edge.node->ref)] = get_id(ctx.get(edge.value)->id);
            result.nested = result.nested || value_form(ctx, ctx.get(edge.value)->body.type) == ValueForm::nested;
        }

        void add_function(Id id, const ebm::FunctionDecl& func) {
            auto& root = roots.emplace_back(tree_of(func));
            current_function = id;
            each(*root, [&](Node& node) {
                result.statement_functions[get_id(node.ref)] = id;
            });
            std::vector<Edge> edges;
            std::set<Id> from_call;  // the variables that get the result of a function
            each(*root, [&](Node& node) {
                if (!node.stmt) {
                    return;
                }
                auto& body = node.stmt->body;
                std::set<Id> seen;
                add_argument_flows(body, seen);
                std::optional<ebm::ExpressionRef> value;
                std::optional<ebm::ExpressionRef> target;
                switch (body.kind) {
                    case ebm::StatementKind::ASSIGNMENT:
                    case ebm::StatementKind::APPEND:
                        value = *body.value();
                        target = *body.target();
                        break;
                    case ebm::StatementKind::RETURN:
                        value = *body.value();
                        break;
                    case ebm::StatementKind::FALLIBLE_CALL:
                        value = body.fallible_call()->call;
                        if (!is_nil(body.fallible_call()->target)) {
                            target = body.fallible_call()->target;
                        }
                        break;
                    case ebm::StatementKind::VARIABLE_DECL:
                        if (!body.var_decl()->is_reference()) {
                            value = body.var_decl()->initial_value;
                        }
                        break;
                    default:
                        break;
                }
                for (auto one : value && !is_nil(*value) && is_shared(*value) ? values_of(*value) : std::vector<ebm::ExpressionRef>{}) {
                    const auto count = edges.size();
                    add_edge(edges, node, *value, one, target);
                    if (edges.size() != count) {
                        if (body.kind == ebm::StatementKind::RETURN) {
                            edges.back().to = id;
                        }
                        continue;
                    }
                    if (!origin_of(one)) {
                        continue;
                    }
                    // the result of a function can be a value that something else has as well
                    std::optional<Id> to = get_id(node.ref);
                    if (body.kind == ebm::StatementKind::RETURN) {
                        to = id;
                    }
                    else if (target) {
                        auto place = place_of(*target);
                        to = place && !place->path.empty() ? std::optional<Id>(place->value()) : std::nullopt;
                        if (to && body.kind == ebm::StatementKind::APPEND) {
                            to = elements_of(place->path.back());
                        }
                    }
                    if (to) {
                        from_call.insert(*to);
                        add_flow(one, *to);
                    }
                }
                if (is_store(node) && !is_part_of_read(node)) {
                    auto& names = body.kind == ebm::StatementKind::APPEND ? result.appended : result.changed;
                    names.insert(node.changed.begin(), node.changed.end());
                    auto place = place_of(*body.target());
                    // (ValueSharing::assign_frees: a decode that changes a field after the read copies it there, and
                    // the field owns the copy)
                    if (!place || !place->of_self || func.kind != ebm::FunctionKind::DECODE || sharing.assign_frees) {
                        changed_fields.insert(node.changed.begin(), node.changed.end());
                        if (place && place->of_self && !is_nil(func.parent_format)) {
                            stored_formats.insert(id_of(from_weak(func.parent_format)));
                        }
                    }
                }
            });

            std::set<Id> changed_here;
            each(*root, [&](Node& node) { changed_here.insert(node.changed.begin(), node.changed.end()); });
            std::set<Id> stored_here;  // a store into an element or a field of it or into all of it
            if (sharing.constant_parameters) {
                each(*root, [&](Node& node) {
                    if (is_store(node)) {
                        if (auto place = place_of(*node.stmt->body.target()); place && !place->path.empty()) {
                            stored_here.insert(place->path[0]);
                        }
                    }
                });
            }

            // a parameter that the function changes, or that can be a field that it changes
            std::set<Id> own;
            for (auto& ref : func.params.container) {
                auto decl = ctx.get(ref);
                auto param = decl ? decl->body.param_decl() : nullptr;
                if (!param || param->is_state_variable() || param->is_runtime_state()) {
                    continue;
                }
                bool copied = stored_here.contains(id_of(ref));
                const bool shared = is_shared(param->param_type);
                if (shared) {
                    copied = copied || changed_here.contains(id_of(ref));
                    for (auto id : changed_here) {
                        auto field = ctx.get(declaration_of(id));
                        copied = copied || (field && !field->body.var_decl() && !field->body.param_decl());
                    }
                }
                if (copied) {
                    result.parameters[id_of(func.body)].push_back(ref);
                }
                if (copied && shared) {
                    result.nested = result.nested || value_form(ctx, param->param_type) == ValueForm::nested;
                    own.insert(id_of(ref));
                }
            }

            for (auto& edge : edges) {
                if (!edge.local) {
                    continue;
                }
                auto nodes = after(*edge.node, *edge.local);
                edge.copied = any_of(nodes, [&](Node& n) {
                    return n.changed.contains(edge.source.value()) || n.changed.contains(*edge.local);
                });
                if (edge.copied) {
                    set_copied(edge);
                }
                else {
                    flows.push_back({.source = edge.source.value(), .target = *edge.local});
                }
            }
            for (auto& edge : edges) {
                if (edge.local) {
                    continue;
                }
                auto names = names_of(edges, from_call, own, edge.source);
                if (names.empty()) {
                    edge.copied = any_of(after(*edge.node, std::nullopt), [&](Node& n) {
                        return n.changed.contains(edge.source.value()) || n.changed.contains(edge.to);
                    });
                }
                else {
                    bool used = false;
                    for (auto name : names) {
                        each_after(*edge.node, name, [&](Node& n) {
                            used = used || n.used.contains(name);
                            edge.copied = edge.copied || n.changed.contains(name) || n.changed.contains(edge.to);
                        });
                    }
                    if (!used) {
                        edge.copied = false;
                        continue;  // the value has a new name
                    }
                }
                if (edge.copied) {
                    set_copied(edge);
                    continue;
                }
                kept.push_back(edge);
            }
        }

        void each_after(Node& node, Id variable, auto&& f) {
            for (auto n : after(node, variable)) {
                each(*n, f);
            }
        }

        // The variables that have the value, if nothing but they has it: a value that is made in the function,
        // or a parameter that was copied. Empty if something else can have it.
        std::set<Id> names_of(const std::vector<Edge>& edges, const std::set<Id>& from_call, const std::set<Id>& own, const Place& source) {
            if (source.path.size() != 1 || source.ends_in_element() || source.of_self) {
                return {};
            }
            std::set<Id> names{source.path[0]};
            for (bool more = true; more;) {
                more = false;
                for (auto& edge : edges) {
                    if (!edge.local || edge.copied) {
                        continue;
                    }
                    if (names.contains(*edge.local)) {
                        if (edge.source.path.size() != 1 || edge.source.ends_in_element()) {
                            return {};
                        }
                        more = names.insert(edge.source.path[0]).second || more;
                    }
                    else if (names.contains(edge.source.path[0])) {
                        more = names.insert(*edge.local).second || more;
                    }
                }
            }
            for (auto name : names) {
                auto decl = ctx.get(statement_ref(name));
                if (!decl || from_call.contains(name) || !(decl->body.var_decl() || own.contains(name))) {
                    return {};
                }
            }
            return names;
        }

        // whether a value of the type has a field that is changed somewhere
        bool has_changed_field(ebm::TypeRef ref, std::set<Id>& seen) {
            auto type = ctx.get(ref);
            if (!type || !seen.insert(get_id(type->id)).second) {
                return false;
            }
            if (auto element = type->body.element_type()) {
                return has_changed_field(*element, seen);
            }
            auto variant = type->body.variant_desc() ? type->body.variant_desc() : type->body.struct_union_desc() ? &type->body.struct_union_desc()->variant_desc
                                                                                                                 : nullptr;
            if (variant) {
                return std::any_of(variant->members.container.begin(), variant->members.container.end(), [&](ebm::TypeRef member) { return has_changed_field(member, seen); });
            }
            if (type->body.kind != ebm::TypeKind::STRUCT && type->body.kind != ebm::TypeKind::RECURSIVE_STRUCT) {
                return false;
            }
            auto id = id_of(from_weak(*type->body.id()));
            auto decl = ctx.get(statement_ref(id));
            auto fields = decl ? decl->body.struct_decl() : nullptr;
            if (stored_formats.contains(id) || !fields) {
                return true;
            }
            for (auto& field_ref : fields->fields.container) {
                auto field = ctx.get(field_ref);
                auto decl = field ? field->body.field_decl() : nullptr;
                if (decl && (changed_fields.contains(id_of(field_ref)) || has_changed_field(decl->field_type, seen))) {
                    return true;
                }
            }
            return false;
        }

        // The other functions can run at any time: a value that is kept in two places is copied, if one of
        // the places that it can get to without a copy is changed anywhere
        void add_kept() {
            std::map<Id, Id> parent;
            auto find = [&](Id id) {
                while (parent.contains(id) && parent[id] != id) {
                    id = parent[id];
                }
                return id;
            };
            auto join = [&](Id a, Id b) { parent[find(a)] = find(b); };
            auto flow = [&](Id source, Id target) {
                join(source, target);
                join(elements_of(source), elements_of(target));
            };
            for (auto& f : flows) {
                flow(f.source, f.target);
            }
            for (auto& edge : kept) {
                flow(edge.source.value(), edge.to);
            }
            // ValueSharing::assign_frees: a field that gets the memory of a vector with an append (the map of an input,
            // in a decode) owns it. A value that holds the field is copied where it is kept twice, or both would free it
            if (sharing.assign_frees) {
                for (auto& [stmt, function] : result.statement_functions) {
                    auto s = ctx.get(statement_ref(stmt));
                    if (!s || s->body.kind != ebm::StatementKind::ASSIGNMENT) {
                        continue;
                    }
                    auto value = place_of(*s->body.value());
                    auto target = place_of(*s->body.target());
                    if (value && target && !value->path.empty() && !target->path.empty() && result.appended.contains(value->path[0])) {
                        changed_fields.insert(target->path.back());
                    }
                }
            }
            std::set<Id> changed;
            for (auto names : {&result.changed, &result.appended}) {
                for (auto id : *names) {
                    changed.insert(find(id));
                }
            }
            for (auto& edge : kept) {
                std::set<Id> seen;
                if (changed.contains(find(edge.source.value())) || has_changed_field(ctx.get(edge.value)->body.type, seen)) {
                    set_copied(edge);
                }
                else {
                    flows.push_back({.source = edge.source.value(), .target = edge.to});
                }
            }
        }

        ValueCopies run() {
            for (auto& stmt : ctx.module().module().statements) {
                auto func = stmt.body.func_decl();
                if (!func) {
                    continue;
                }
                switch (func->kind) {
                    case ebm::FunctionKind::NORMAL:
                    case ebm::FunctionKind::METHOD:
                    case ebm::FunctionKind::ENCODE:
                    case ebm::FunctionKind::DECODE:
                    case ebm::FunctionKind::CAST:
                        add_function(id_of(stmt.id), *func);
                        break;
                    default:
                        break;
                }
            }
            current_function = 0;
            add_kept();
            for (auto names : {&result.changed, &result.appended}) {
                for (bool more = true; more;) {
                    more = false;
                    for (auto& flow : flows) {
                        more = (names->contains(flow.target) && names->insert(flow.source).second) || more;
                    }
                }
            }
            if (sharing.assign_frees) {
                result.frees = freeing_assignments();
            }
            return std::move(result);
        }

        // ValueSharing::assign_frees: the assignments that free what the target had. The variables that free what
        // they hold (the owners) are those that get a copy, in themselves or in a part of them, a copied parameter,
        // a variable with an append in a function of the .bgn, and one that gets the result of a function each of
        // whose returns copies.
        // An assignment frees if it copies, or if its value is in an owner: it is copied then, so that the owner
        // and the target do not both free it.
        std::set<Id> freeing_assignments() {
            std::map<Id, bool> returns_copies;
            for (auto& [stmt, function] : result.statement_functions) {
                auto s = ctx.get(statement_ref(stmt));
                if (s && s->body.kind == ebm::StatementKind::RETURN && !is_nil(*s->body.value()) && is_shared(*s->body.value())) {
                    auto [it, _] = returns_copies.emplace(function, true);
                    it->second = it->second && result.values.contains(stmt);
                }
            }
            auto is_local = [&](Id id) {
                auto decl = ctx.get(statement_ref(id));
                return decl && decl->body.var_decl();
            };
            std::set<Id> owners;
            for (auto& [stmt, function] : result.statement_functions) {
                auto s = ctx.get(statement_ref(stmt));
                if (!s) {
                    continue;
                }
                if (auto var = s->body.var_decl()) {
                    // a vector with an append owns its memory in a function of the .bgn; in an encode and a decode
                    // (the map of an input) it gives it to the field, which the free function of the format frees
                    auto func_stmt = ctx.get(statement_ref(function));
                    auto func = func_stmt ? func_stmt->body.func_decl() : nullptr;
                    const bool own_appends = func && (func->kind == ebm::FunctionKind::NORMAL || func->kind == ebm::FunctionKind::METHOD);
                    if (result.values.contains(stmt) || (own_appends && result.appended.contains(stmt))) {
                        owners.insert(stmt);
                    }
                    else if (auto init = is_nil(var->initial_value) ? nullptr : ctx.get(var->initial_value); init && init->body.call_desc()) {
                        std::optional<Place> receiver;
                        Id id = 0;
                        if (function_of(init->body.call_desc()->callee, receiver, id) && returns_copies.contains(id) && returns_copies[id]) {
                            owners.insert(stmt);
                        }
                    }
                }
                else if (s->body.kind == ebm::StatementKind::ASSIGNMENT && result.values.contains(stmt)) {
                    if (auto place = place_of(*s->body.target()); place && !place->of_self && !place->path.empty() && is_local(place->path[0])) {
                        owners.insert(place->path[0]);
                    }
                }
            }
            for (auto& [_, params] : result.parameters) {
                for (auto& ref : params) {
                    owners.insert(id_of(ref));
                }
            }
            // An owner frees what it has on every path: it gets a value of its own also where it is declared, and
            // where it is assigned without a copy (the value that it shared would be freed)
            for (auto& [stmt, function] : result.statement_functions) {
                auto s = ctx.get(statement_ref(stmt));
                auto var = s ? s->body.var_decl() : nullptr;
                if (!var || !owners.contains(stmt) || result.values.contains(stmt) || is_nil(var->initial_value) || !is_shared(var->initial_value)) {
                    continue;
                }
                auto init = ctx.get(var->initial_value);
                if (!init || init->body.kind == ebm::ExpressionKind::DEFAULT_VALUE) {
                    continue;
                }
                if (auto call = init->body.call_desc()) {
                    std::optional<Place> receiver;
                    Id id = 0;
                    if (function_of(call->callee, receiver, id) && returns_copies.contains(id) && returns_copies[id]) {
                        continue;  // the value is its own already
                    }
                }
                result.values[stmt] = get_id(init->id);
                result.nested = result.nested || value_form(ctx, init->body.type) == ValueForm::nested;
            }
            std::set<Id> frees;
            for (auto& [stmt, function] : result.statement_functions) {
                auto s = ctx.get(statement_ref(stmt));
                if (!s || s->body.kind != ebm::StatementKind::ASSIGNMENT || !is_shared(*s->body.value())) {
                    continue;
                }
                auto place = result.values.contains(stmt) ? std::nullopt : place_of(*s->body.value());
                auto target = result.values.contains(stmt) ? std::nullopt : place_of(*s->body.target());
                if (result.values.contains(stmt) || (place && !place->of_self && !place->path.empty() && owners.contains(place->path[0])) ||
                    (target && !target->of_self && target->path.size() == 1 && !target->ends_in_element() && owners.contains(target->path[0]))) {
                    frees.insert(stmt);
                }
            }
            return frees;
        }
    };

    // whether the .bgn changes the array that is read into `target`
    bool is_changed_after_read(auto&& ctx, const ValueCopies& copies, ebm::ExpressionRef target, bool also_appended) {
        auto expr = ctx.get(target);
        while (expr && (expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS || expr->body.kind == ebm::ExpressionKind::INDEX_ACCESS)) {
            expr = ctx.get(expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS ? *expr->body.member() : *expr->body.base());
        }
        if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return true;
        }
        auto decl = ctx.get(from_weak(*expr->body.id()));
        const auto id = decl ? get_id(decl->id) : 0;
        return copies.changed.contains(id) || (also_appended && copies.appended.contains(id));
    }

    // the fields of a format that hold a value, each part of a group of bit fields as well
    std::vector<ebm::StatementRef> stored_fields(auto&& ctx, const ebm::StructDecl& decl) {
        std::vector<ebm::StatementRef> fields;
        auto add = [&](auto&& self, const ebm::Block& block) -> void {
            for (auto& ref : block.container) {
                auto stmt = ctx.get(ref);
                if (auto group = stmt ? stmt->body.composite_field_decl() : nullptr) {
                    self(self, group->fields);
                }
                else if (auto field = stmt ? stmt->body.field_decl() : nullptr; field && !field->is_state_variable()) {
                    fields.push_back(ref);
                }
            }
        };
        add(add, decl.fields);
        return fields;
    }

    bool is_shared_type(auto&& ctx, const ValueSharing& sharing, ebm::TypeRef type) {
        std::set<std::uint64_t> seen;
        return is_shared_type(ctx, sharing, type, seen);
    }

    struct StatementInProgress {
        std::uint64_t id = 0;
        size_t depth = 0;  // the number of expressions around the next one
    };

    // Whether the expression that is being generated is the value that its statement copies. In `x.y = x`
    // it is not the x in the target, which is the same expression.
    bool is_copied_here(auto&& ctx) {
        auto& config = ctx.config();
        return config.value_copies && !config.statements_in_progress.empty() && config.statements_in_progress.back().depth == 0 &&
               config.value_copies->copies(config.statements_in_progress.back().id, get_id(ctx.in.id));
    }

    // whether the parameter is copied at the start of its function
    bool is_copied_parameter(auto&& ctx, ebm::StatementRef param) {
        auto& copies = ctx.config().value_copies;
        return copies && std::any_of(copies->parameters.begin(), copies->parameters.end(), [&](auto& function) {
            return std::any_of(function.second.begin(), function.second.end(), [&](ebm::StatementRef ref) {
                auto copied = ctx.get(ref);
                return get_id(ref) == get_id(param) || (copied && get_id(copied->id) == get_id(param));
            });
        });
    }

    ValueCopies find_value_copies(auto&& ctx, const ValueSharing& sharing) {
        // an assignment that frees is a change, which can make more copies, and more assignments that free
        std::set<ValueCopies::Id> freeing;
        for (;;) {
            auto result = ValueCopyAnalysis<std::remove_reference_t<decltype(ctx)>>{.ctx = ctx, .sharing = sharing, .freeing = freeing}.run();
            if (std::includes(freeing.begin(), freeing.end(), result.frees.begin(), result.frees.end())) {
                return result;
            }
            freeing.insert(result.frees.begin(), result.frees.end());
        }
    }
}  // namespace ebmcodegen::util
