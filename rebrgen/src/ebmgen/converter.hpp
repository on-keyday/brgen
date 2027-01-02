#pragma once

#include "convert/peek.hpp"
#include "common.hpp"
#include <core/ast/ast.h>
#include <ebm/extended_binary_module.hpp>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include "core/ast/node/ast_enum.h"
#include "core/ast/node/base.h"
#include "core/ast/node/expr.h"
#include "core/ast/node/translated.h"
#include "core/ast/node/type.h"
#include "ebmgen/common.hpp"
#include "helper/scoped.h"
#include "reloc_ptr.hpp"
#include <wrap/cout.h>

namespace ebmgen {
    using GenerateType = ebm::GenerateType;
    struct VisitedKey {
        std::shared_ptr<ast::Node> node;
        GenerateType type;

        friend constexpr auto operator<=>(const VisitedKey& a, const VisitedKey& b) noexcept = default;
    };
}  // namespace ebmgen

namespace std {
    template <>
    struct hash<ebmgen::VisitedKey> {
        size_t operator()(const ebmgen::VisitedKey& key) const {
            return std::hash<std::shared_ptr<brgen::ast::Node>>{}(key.node) ^ std::hash<int>{}(static_cast<int>(key.type));
        }
    };
}  // namespace std

namespace ebmgen {

    enum class DebugIDInspect {
        issue,
        alias_creation_to,
        alias_creation_from,
        creation,
        alias_rewrite_target,
        alias_rewrite_old,
        alias_rewrite_new,
        alias_recalculation_from,
        alias_recalculation_to,
    };

    void debug_id_inspect(std::uint64_t id, DebugIDInspect issue);

    struct ReferenceSource {
       private:
        std::uint64_t next_id = 1;

       public:
        expected<ebm::Varint> new_id() {
            debug_id_inspect(next_id, DebugIDInspect::issue);
            auto v = varint(next_id);
            if (!v) {
                return unexpect_error(std::move(v.error()));
            }
            next_id++;
            return v;
        }

        expected<ebm::Varint> current_id() const {
            if (next_id == 1) {
                return null_varint;
            }
            return varint(next_id - 1);
        }

        void set_current_id(std::uint64_t id) {
            next_id = id + 1;
        }
    };

    template <typename T>
    expected<std::string> serialize(const T& body) {
        std::string buffer;
        futils::binary::writer w{futils::binary::resizable_buffer_writer<std::string>(), &buffer};
        Error err = body.encode(w);
        if (err) {
            return unexpect_error(std::move(err));
        }
        return buffer;
    }

    template <AnyRef ID, class Instance, class Body, ebm::AliasHint hint>
    struct ReferenceRepository {
        using RelocPtr = RelocPtr<ReferenceRepository, ID, Instance>;
        ReferenceRepository(std::vector<ebm::RefAlias>& aliases)
            : aliases(aliases) {}

        expected<ID> new_id(ReferenceSource& source) {
            return source.new_id().and_then([this](ebm::Varint id) -> expected<ID> {
                return ID{id};
            });
        }

       private:
        expected<ID> add_internal(ID id, Body&& body) {
            debug_id_inspect(get_id(id), DebugIDInspect::creation);
            id_index_map[get_id(id)] = instances.size();
            Instance instance;
            instance.id = id;
            instance.body = std::move(body);
            instances.push_back(std::move(instance));
            return id;
        }

       public:
        expected<ID> add(ID id, Body&& body) {
            auto serialized = serialize(body);
            if (!serialized) {
                return unexpect_error(std::move(serialized.error()));
            }
            if (auto it = cache.find(*serialized); it != cache.end()) {
                debug_id_inspect(get_id(it->second), DebugIDInspect::alias_creation_to);
                debug_id_inspect(get_id(id), DebugIDInspect::alias_creation_from);
                // add alias if the same body is already present
                aliases.push_back(ebm::RefAlias{
                    .hint = hint,
                    .from = to_any_ref(id),
                    .to = to_any_ref(it->second),
                });
                alias_id_map[get_id(id)] = get_id(it->second);
                return id;
            }
            cache[*serialized] = id;
            return add_internal(id, std::move(body));
        }

        // Clone path (very_slow_bit_ops etc.): skip content dedup so the new node
        // keeps its own identity. Deduping a clone whose deferred fixups make it
        // momentarily byte-identical to the original would alias it to the original,
        // and later fixups would then mutate the original through the alias.
        expected<ID> add_unique(ID id, Body&& body) {
            return add_internal(id, std::move(body));
        }

        expected<ID> add(ReferenceSource& source, Body&& body) {
            auto serialized = serialize(body);
            if (!serialized) {
                return unexpect_error(std::move(serialized.error()));
            }
            if (auto it = cache.find(*serialized); it != cache.end()) {
                return it->second;
            }
            auto id = new_id(source);
            if (!id) {
                return unexpect_error(std::move(id.error()));
            }
            cache[*serialized] = id.value();
            return add_internal(*id, std::move(body));
        }

        Instance* get(const ID& id) {
            auto ref = get_id(id);
            if (auto found = alias_id_map.find(ref); found != alias_id_map.end()) {
                ref = found->second;
            }
            auto it = id_index_map.find(ref);
            if (it == id_index_map.end()) {
                return nullptr;
            }
            if (it->second >= instances.size()) {
                return nullptr;  // for safety
            }
            return &instances[it->second];
        }

        expected<RelocPtr> get_reloc_ptr(const ID& id) {
            auto instance = get(id);
            if (!instance) {
                return unexpect_error("{}: ID not found: {}", Instance::visitor_name, get_id(id));
            }
            return RelocPtr{this, id};
        }

        std::vector<Instance>& get_all() {
            return instances;
        }

        void clear() {
            cache.clear();
            id_index_map.clear();
            instances.clear();
            alias_id_map.clear();
        }

        void recalculate_id_index_map() {
            id_index_map.clear();
            for (size_t i = 0; i < instances.size(); ++i) {
                id_index_map[get_id(instances[i].id)] = i;
            }
            alias_id_map.clear();
            for (auto& alias : aliases) {
                if (alias.hint == hint) {
                    debug_id_inspect(get_id(alias.from), DebugIDInspect::alias_recalculation_from);
                    debug_id_inspect(get_id(alias.to), DebugIDInspect::alias_recalculation_to);
                    alias_id_map[get_id(alias.from)] = get_id(alias.to);
                }
            }
        }

        void recalculate_cache() {
            cache.clear();
            for (const auto& instance : instances) {
                cache[serialize(instance.body).value()] = instance.id;
            }
        }

        expected<void> rewrite_alias_target(const ID& alias_id, const ID& new_target_id) {
            debug_id_inspect(get_id(alias_id), DebugIDInspect::alias_rewrite_target);
            auto alias_it = alias_id_map.find(get_id(alias_id));
            if (alias_it == alias_id_map.end()) {
                return unexpect_error("Alias ID not found: {}", get_id(alias_id));
            }
            debug_id_inspect(alias_it->second, DebugIDInspect::alias_rewrite_old);
            debug_id_inspect(get_id(new_target_id), DebugIDInspect::alias_rewrite_new);
            auto old_target_ref = alias_it->second;
            alias_it->second = get_id(new_target_id);
            for (auto& alias : aliases) {
                if (alias.hint == hint && get_id(alias.from) == get_id(alias_id) && get_id(alias.to) == old_target_ref) {
                    alias.to = to_any_ref(new_target_id);
                    return {};
                }
            }
            return unexpect_error("Alias target not found for alias ID: {}", get_id(alias_id));
        }

       private:
        std::unordered_map<std::string, ID> cache;
        std::unordered_map<uint64_t, size_t> id_index_map;
        std::vector<Instance> instances;
        std::vector<ebm::RefAlias>& aliases;  // for aliasing references
        std::unordered_map<uint64_t, uint64_t> alias_id_map;
    };
    bool is_alignment_vector(const std::shared_ptr<ast::Field>& t);

    struct StateVariable {
        ebm::StatementRef enc_var_def;
        ebm::ExpressionRef enc_var_expr;
        ebm::StatementRef dec_var_def;
        ebm::ExpressionRef dec_var_expr;
        ebm::StatementRef prop_get_var_def;
        ebm::ExpressionRef prop_get_var_expr;
        ebm::StatementRef prop_set_var_def;
        ebm::ExpressionRef prop_set_var_expr;
        std::shared_ptr<ast::Field> ast_field;
    };

    using StateVariables = std::vector<StateVariable>;

    inline std::string state_decides_field_message(std::string_view field, std::string_view state) {
        return std::format("{} cannot be read in a fn: the state variable {} decides whether the data has it, and a fn is not given the state", field, state);
    }

    struct FormatEncodeDecode {
        ebm::ExpressionRef encode;
        ebm::TypeRef encode_type;
        ebm::ExpressionRef encoder_input;
        ebm::StatementRef encoder_input_def;
        ebm::TypeRef encoder_input_type;
        ebm::ExpressionRef decode;
        ebm::TypeRef decode_type;
        ebm::ExpressionRef decoder_input;
        ebm::StatementRef decoder_input_def;
        ebm::TypeRef decoder_input_type;
        StateVariables state_variables;
    };

    struct StatementConverter;
    struct ExpressionConverter;
    struct EncoderConverter;
    struct DecoderConverter;
    struct TypeConverter;

    // A condition that must hold before an expression of the user is evaluated: a member of a
    // union that the data has (AVAILABLE), an index inside its array, or a divisor that is not 0. The statement that
    // evaluates the expression is preceded by `if !(cond) { error }` (decode and encode only).
    struct Guard {
        ebm::ExpressionRef cond;
        std::string message;
        // what the guard is about, to see that a condition the user wrote already makes it true:
        // available(available_target), index < index_base.length or divisor != 0
        std::shared_ptr<ast::Expr> available_target;
        std::shared_ptr<ast::Expr> index_base;
        std::shared_ptr<ast::Expr> index;
        std::shared_ptr<ast::Expr> divisor;
        // The number that f32(x) or f16(x) converts. Its check is a LENGTH_CHECK (FLOAT_CAST_RANGE),
        // which a setting of the generator can leave out.
        std::optional<ebm::ExpressionRef> float_value;
        // A member of a union is read in encode: the INIT_CHECKs that the union holds the case that
        // its condition chooses (ADR 0092). They come after the check of `cond`, which may be null
        // (a condition that the user wrote already makes it true).
        ebm::StatementRef case_check;
        // not a condition but a part of the expression that is evaluated before the statement:
        // `declaration` defines a variable that `statement` sets (one of them may be null).
        // They are apart because the statement may go into a branch. See ADR 0057.
        ebm::StatementRef declaration;
        ebm::StatementRef statement;
        // where it is in the source, if none of the nodes above is there
        std::shared_ptr<ast::Node> at;

        bool is_hoisted() const {
            return !is_nil(declaration) || !is_nil(statement);
        }
    };

    // What is checked in the body of a function, see find_known_conditions
    enum class FunctionCheck {
        member,
        index,
        divisor,
        quotient,
    };

    struct GuardScope {
        std::vector<Guard> guards;
        // the statement has a call of a function that can fail: every call and every read of the
        // stream is moved in front of the statement, to keep their order
        bool hoist_all = false;
    };

    struct ConverterState {
       private:
        // `[..]T(v)` at the end of the input -> the byte order it was searched with,
        // the field in front of it -> the byte order it is written with
        std::unordered_map<const ast::Field*, ebm::Endian> trailing_repeat_order;
        ebm::Endian global_endian = ebm::Endian::big;
        ebm::Endian local_endian = ebm::Endian::unspec;
        ebm::StatementRef current_dynamic_endian = ebm::StatementRef{};
        // `input.bit_order`, if given: the order of the bits in a group of fields that do not
        // start or end at a byte. Without it such a group follows the endian.
        std::optional<std::pair<ebm::Endian, ebm::StatementRef>> bit_order;
        // The field being converted starts or ends in the middle of a byte
        bool in_bit_group = false;
        // Where in a byte the enclosing struct starts, and where the last converted field of it
        // ended. The alignment of a field in the AST counts from the start of its own struct,
        // and that of an arm of `if` / `match` is wherever the field before the `if` ended.
        size_t bit_base = 0;
        size_t bit_position = 0;
        bool on_function = false;
        bool only_big_endian = true;
        // The checks in front of a field that can come next after one with (input.peek = true)
        std::unordered_map<const ast::Field*, std::vector<PeekCheck>> peek_checks;
        // The byte order that encode writes the integer of a field in
        std::unordered_map<std::uint64_t, ebm::IOAttribute> written_orders;
        std::shared_ptr<ast::Node> current_node;
        GenerateType current_generate_type = GenerateType::Normal;
        std::vector<std::string> source_files;
        std::unordered_map<std::string, std::string> types_without_module_name;
        std::unordered_map<const ast::Ident*, std::string> local_names;
        std::unordered_map<VisitedKey, ebm::StatementRef> visited_nodes;
        std::unordered_map<std::shared_ptr<ast::Node>, FormatEncodeDecode> format_encode_decode;
        std::unordered_map<std::uint64_t, FormatEncodeDecode*> format_encode_decode_cache;
        ebm::Block* current_block = nullptr;
        ebm::StatementRef current_loop_id;
        ebm::StatementRef current_yield_statement;
        std::unordered_map<std::shared_ptr<ast::Node>, ebm::TypeRef> type_cache;
        std::optional<ebm::ExpressionRef> self_ref;
        std::optional<ebm::ExpressionRef> format_self_ref;
        std::unordered_map<std::uint64_t, ebm::ExpressionRef> self_ref_map;
        std::unordered_map<std::uint64_t, ebm::TypeRef> struct_variant_map;
        bool on_available_check = false;
        GuardScope* guard_scope = nullptr;
        GuardScope* pending_guard_scope = nullptr;
        bool guard_suppressed = false;
        // functions whose call can fail, with the reason
        std::unordered_map<const ast::Function*, std::string> failing_functions;
        bool current_function_can_fail = false;
        // the function that is converted under an id
        std::unordered_map<std::uint64_t, std::shared_ptr<ast::Function>> functions_by_id;
        // whether the conditions around a node make its check unnecessary
        std::map<std::pair<const ast::Node*, FunctionCheck>, bool> safe_in_function;
        bool check_functions = true;
        // functions that have a check, and are not marked yet, with the reason; without check_functions,
        // the functions that would need one
        std::map<std::shared_ptr<ast::Function>, std::string> functions_with_checks;
        // functions whose call changes something that the caller can see
        std::unordered_set<const ast::Function*> changing_functions;
        std::unordered_set<const ast::Node*> function_parameters;
        bool in_order = false;
        // the index of a place that is evaluated already -> its variable
        std::unordered_map<const ast::Expr*, ebm::ExpressionRef> settled_indices;
        const ast::Call* statement_call = nullptr;
        std::shared_ptr<ast::Expr> union_read;
        const ast::Expr* assign_target = nullptr;
        // a member of a union in the target of a store -> the field of the arm that is written
        std::unordered_map<const ast::Expr*, ebm::ExpressionRef> union_store_fields;
        // a vector field whose length is read through members of unions -> the AVAILABLE of each
        // member, the outer one first, for the setter that writes the length
        std::unordered_map<std::uint64_t, std::vector<ebm::ExpressionRef>> length_availability;
        // the statements of an encode that only check what the .bgn says, or make a field again from
        // another: encode_without_checks leaves them out (ADR 0087)
        std::unordered_set<std::uint64_t> encode_checks;
        // (the variable, the call) of each call of an encode that stands in front of the statement with its
        // value, and that changes nothing: encode_without_checks leaves it out if only a check had the value.
        // The call is nil if it is in the declaration of the variable
        std::vector<std::pair<ebm::StatementRef, ebm::StatementRef>> encode_calls_for_value;
        // `for i in a.length` whose body does not change a: a[i] is inside a
        std::vector<std::pair<std::shared_ptr<ast::Expr>, std::shared_ptr<ast::Expr>>> index_ranges;
        ebm::StatementRef current_function_id;
        ebm::TypeRef current_function_return_type;
        ebm::IOInputDesc current_io_input_desc;
        std::unordered_map<std::uint64_t, ebm::IOInputDesc> variable_io_input_descs;
        bool needs_propagate_io_input_desc = false;
        std::unordered_map<ebm::TypeRef, std::vector<ebm::TypeRef>> propagated_io_input_desc_hierarchy;
        std::unordered_set<ebm::TypeRef> recursive_io_input_descs;
        bool function_has_modified_self = false;
        std::unordered_set<std::uint64_t> mutated_decls;

        std::unordered_set<std::shared_ptr<ast::Node>> decode_read_skipped_fields;
        std::unordered_map<std::uint64_t, std::vector<ebm::StatementRef>> function_params;
        std::unordered_set<std::shared_ptr<ast::Node>> postponed_methods;

        void debug_visited(const char* action, const std::shared_ptr<ast::Node>& node, ebm::StatementRef ref, GenerateType typ) const;

       public:
        [[nodiscard]] auto enter_function_has_modified_self() {
            auto old = function_has_modified_self;
            function_has_modified_self = false;
            return futils::helper::defer([this, old]() {
                function_has_modified_self = old;
            });
        }

        void mark_function_has_modified_self() {
            function_has_modified_self = true;
        }

        [[nodiscard]] bool has_modified_self() const {
            return function_has_modified_self;
        }

        // ADR 0034: track which parameter/local decls are mutated in the current function so
        // codegen can choose borrow vs owned. Mirrors function_has_modified_self (self version).
        [[nodiscard]] auto enter_mutated_decls() {
            auto old = std::move(mutated_decls);
            mutated_decls.clear();
            return futils::helper::defer([this, old = std::move(old)]() mutable {
                mutated_decls = std::move(old);
            });
        }

        void mark_decl_mutated(ebm::StatementRef ref) {
            mutated_decls.insert(get_id(ref));
        }

        [[nodiscard]] bool is_decl_mutated(ebm::StatementRef ref) const {
            return mutated_decls.contains(get_id(ref));
        }

        [[nodiscard]] auto set_self_ref(ebm::ExpressionRef self_ref) {
            auto old = this->self_ref;
            this->self_ref = self_ref;
            return futils::helper::defer([this, old]() {
                this->self_ref = old;
            });
        }

        [[nodiscard]] auto set_current_block(ebm::Block* block) {
            auto old = current_block;
            current_block = block;
            return futils::helper::defer([this, old]() {
                current_block = old;
            });
        }

        GenerateType get_current_generate_type() const {
            return current_generate_type;
        }

        // the kind of a check that fails here (ADR 0074): on the value being written in encode
        // and a setter, else on the input
        ebm::ErrorKind failed_check_kind() const {
            return current_generate_type == GenerateType::Encode || current_generate_type == GenerateType::PropertySetter
                       ? ebm::ErrorKind::VALUE
                       : ebm::ErrorKind::INVALID;
        }

        [[nodiscard]] auto set_current_generate_type(GenerateType type) {
            auto old = current_generate_type;
            current_generate_type = type;
            return futils::helper::defer([this, old]() {
                current_generate_type = old;
            });
        }

        expected<ebm::StatementRef> get_current_loop_id() const {
            if (is_nil(current_loop_id)) {
                return unexpect_error("No current loop");
            }
            return current_loop_id;
        }

        [[nodiscard]] auto set_current_loop_id(ebm::StatementRef id) {
            auto old = current_loop_id;
            current_loop_id = id;
            return futils::helper::defer([this, old]() {
                current_loop_id = old;
            });
        }

        ebm::StatementRef get_current_function_id() const {
            return current_function_id;
        }

        ebm::IOInputDesc& get_current_io_input_desc() {
            return current_io_input_desc;
        }

        // what the conversion of a variable needs of the input, for each function that contains it
        void keep_io_input_desc_of(ebm::StatementRef variable) {
            variable_io_input_descs[get_id(variable)] = current_io_input_desc;
        }

        void add_io_input_desc_of(ebm::StatementRef variable) {
            if (auto found = variable_io_input_descs.find(get_id(variable)); found != variable_io_input_descs.end()) {
                current_io_input_desc.has_absolute_offset(current_io_input_desc.has_absolute_offset() || found->second.has_absolute_offset());
                current_io_input_desc.has_bit_offset(current_io_input_desc.has_bit_offset() || found->second.has_bit_offset());
            }
        }

        void need_propagate_io_input_desc() {
            needs_propagate_io_input_desc = true;
        }

        void set_recursive_io_input_desc(ebm::TypeRef type) {
            recursive_io_input_descs.insert(type);
        }

        auto& get_recursive_io_input_descs() {
            return recursive_io_input_descs;
        }

        [[nodiscard]] bool should_propagate_io_input_desc() const {
            return needs_propagate_io_input_desc;
        }

        ebm::TypeRef get_current_function_return_type() const {
            return current_function_return_type;
        }

        void add_propagated_io_input_desc_hierarchy(ebm::TypeRef parent, ebm::TypeRef child) {
            propagated_io_input_desc_hierarchy[parent].push_back(child);
        }

        auto& get_propagated_io_input_desc_hierarchy() {
            return propagated_io_input_desc_hierarchy;
        }

        [[nodiscard]] auto enter_io_input_desc() {
            auto old = current_io_input_desc;
            current_io_input_desc = ebm::IOInputDesc{};
            return futils::helper::defer([this, old]() {
                current_io_input_desc = old;
            });
        }

        [[nodiscard]] auto set_current_function_id(ebm::StatementRef id, ebm::TypeRef return_type) {
            auto old = current_function_id;
            auto old_return_type = current_function_return_type;
            current_function_id = id;
            current_function_return_type = return_type;
            return futils::helper::defer([this, old, old_return_type]() {
                current_function_id = old;
                current_function_return_type = old_return_type;
            });
        }

        expected<ebm::StatementRef> get_current_yield_statement() const {
            if (is_nil(current_yield_statement)) {
                return unexpect_error("No current yield statement");
            }
            return current_yield_statement;
        }

        [[nodiscard]] auto set_current_yield_statement(ebm::StatementRef id) {
            auto old = current_yield_statement;
            current_yield_statement = id;
            return futils::helper::defer([this, old]() {
                current_yield_statement = old;
            });
        }

        expected<ebm::IOAttribute> get_io_attribute(ebm::Endian base, bool sign, size_t bit_size);
        // aligned: where in a byte the field ends, from the start of its struct
        [[nodiscard]] auto enter_field_bits(size_t aligned) {
            auto old = in_bit_group;
            const auto end = (bit_base + aligned) % 8;
            in_bit_group = end != 0;
            return futils::helper::defer([this, old, end]() {
                in_bit_group = old;
                bit_position = end;
            });
        }
        // encode: the arms whose blocks hold only an if or a match, outer first. Their union
        // checks are written at the head of each inner block that writes a field, not at
        // their own head: an inner match that selects no branch writes nothing and needs no arm.
        struct DeferredArmCheck {
            ebm::TypeRef alt_type;
            ebm::StatementRef function;
            ebm::ExpressionRef self_ref;
        };
        std::vector<DeferredArmCheck> deferred_arm_checks;
        [[nodiscard]] auto defer_arm_check(DeferredArmCheck check) {
            deferred_arm_checks.push_back(check);
            return futils::helper::defer([this]() {
                deferred_arm_checks.pop_back();
            });
        }
        const std::vector<DeferredArmCheck>& get_deferred_arm_checks() const {
            return deferred_arm_checks;
        }
        [[nodiscard]] auto enter_struct_bits(bool is_arm) {
            auto old_base = bit_base;
            auto old_position = bit_position;
            bit_base = is_arm ? bit_position : 0;
            bit_position = bit_base;
            return futils::helper::defer([this, old_base, old_position]() {
                bit_base = old_base;
                bit_position = old_position;
            });
        }
        void set_bit_order(ebm::Endian e, ebm::StatementRef id = ebm::StatementRef{}) {
            bit_order = std::make_pair(e, id);
        }
        const std::optional<std::pair<ebm::Endian, ebm::StatementRef>>& get_bit_order() const {
            return bit_order;
        }
        void set_local_name(const ast::Ident* definition, std::string name) {
            local_names[definition] = std::move(name);
        }
        // The name of a variable, which no other variable of the function has (see name_local_variables), or of
        // a declaration of a file, which none of another file has (see separate_module_names)
        const std::string& get_local_name(const ast::Ident* definition) const {
            auto found = local_names.find(definition);
            return found == local_names.end() ? definition->ident : found->second;
        }
        // The types of the files that are imported without a name: a use of them finds nothing
        void add_type_without_module_name(const std::string& type, std::string file) {
            types_without_module_name.emplace(type, std::move(file));
        }

        // The text of the error for a type that is not found
        std::string undefined_type(const ast::Ident& ident) const {
            auto text = std::format("{}:{}: type {} is not defined", get_source_file(ident.loc.file), ident.loc.line, ident.ident);
            if (auto found = types_without_module_name.find(ident.ident); found != types_without_module_name.end()) {
                text += std::format("; {} has one, but is imported without a name: write `name ::= config.import(...)` and `name.{}`", found->second, ident.ident);
            }
            return text;
        }

        // The repository gets the names after the conversion; messages need them during it
        void set_source_files(const std::vector<std::string>& files) {
            source_files = files;
        }
        // file: 1-based index as in brgen::lexer::Loc. Empty if there is no such file.
        std::string_view get_source_file(size_t file) const {
            return file == 0 || file > source_files.size() ? std::string_view{} : source_files[file - 1];
        }
        bool set_endian(ebm::Endian e, ebm::StatementRef id = ebm::StatementRef{});

        void set_trailing_repeat_order(const ast::Field* field, ebm::Endian order) {
            trailing_repeat_order[field] = order;
        }
        std::optional<ebm::Endian> get_trailing_repeat_order(const ast::Field* field) const {
            auto found = trailing_repeat_order.find(field);
            return found == trailing_repeat_order.end() ? std::nullopt : std::make_optional(found->second);
        }

        // `input.endian = ...` is lexically scoped: it applies from the statement to the
        // end of the block it is written in, and does not follow the call graph into
        // nested formats. Callers enter a scope on every ast::IndentBlock (a format body,
        // an if/match/loop body); a top-level assignment lives in ast::Program, which is
        // not a block, so it keeps applying to the whole file - see netlink.bgn / yara.bgn
        // for that form, and bpf.bgn for the per-format form.
        [[nodiscard]] auto scoped_endian() {
            auto old_global = global_endian;
            auto old_local = local_endian;
            auto old_dynamic = current_dynamic_endian;
            auto old_bit_order = bit_order;
            return futils::helper::defer([this, old_global, old_local, old_dynamic, old_bit_order]() {
                global_endian = old_global;
                local_endian = old_local;
                current_dynamic_endian = old_dynamic;
                bit_order = old_bit_order;
            });
        }

        // nothing converted so far has set another byte order than the default one
        bool is_only_big_endian() const {
            return only_big_endian;
        }

        bool is_on_function() const {
            return on_function;
        }

        void add_peek_check(PeekCheck&& check) {
            auto next = check.next[0].get();
            peek_checks[next].push_back(std::move(check));
        }

        const std::vector<PeekCheck>& get_peek_checks(const ast::Field* next) {
            return peek_checks[next];
        }

        void set_written_order(ebm::StatementRef field, const ebm::IOAttribute& order) {
            written_orders[get_id(field)] = order;
        }

        const ebm::IOAttribute* get_written_order(ebm::StatementRef field) const {
            auto found = written_orders.find(get_id(field));
            return found == written_orders.end() ? nullptr : &found->second;
        }

        void set_on_function(bool value) {
            on_function = value;
        }

        void add_visited_node(const std::shared_ptr<ast::Node>& node, ebm::StatementRef ref) {
            visited_nodes[{node, current_generate_type}] = ref;
            debug_visited("Add", node, ref, current_generate_type);
        }

        expected<ebm::StatementRef> is_visited(const std::shared_ptr<ast::Node>& node, std::optional<GenerateType> t = std::nullopt) const {
            if (!t.has_value()) {
                t = current_generate_type;
            }
            auto it = visited_nodes.find({node, *t});
            if (it != visited_nodes.end()) {
                debug_visited("Found", node, it->second, *t);
                return it->second;
            }
            debug_visited("Not found", node, ebm::StatementRef{}, *t);
            auto ident = ast::as<ast::Member>(node);
            return unexpect_error("Node not visited: {} {}", !node ? "(null)" : node_type_to_string(node->node_type), ident && ident->ident ? ident->ident->ident : "(no ident)");
        }

        // A function gets its id and its parameters before its body, because the body can call
        // the function again, directly or through another function.
        void set_function_params(ebm::StatementRef func, std::vector<ebm::StatementRef> params) {
            function_params[get_id(func)] = std::move(params);
        }

        const std::vector<ebm::StatementRef>* get_function_params(ebm::StatementRef func) const {
            auto it = function_params.find(get_id(func));
            return it == function_params.end() ? nullptr : &it->second;
        }

        // A method that was called before the conversion of its format came to it.
        // convert_struct_decl converts the body.
        void add_postponed_method(const std::shared_ptr<ast::Node>& node) {
            postponed_methods.insert(node);
        }

        bool take_postponed_method(const std::shared_ptr<ast::Node>& node) {
            return postponed_methods.erase(node) != 0;
        }

        void mark_decode_read_skipped(const std::shared_ptr<ast::Node>& node) {
            decode_read_skipped_fields.insert(node);
        }

        bool is_decode_read_skipped(const std::shared_ptr<ast::Node>& node) const {
            return decode_read_skipped_fields.contains(node);
        }

        void add_format_encode_decode(const std::shared_ptr<ast::Node>& node,
                                      ebm::StatementRef format_id,
                                      ebm::ExpressionRef encode,
                                      ebm::TypeRef encode_type,
                                      ebm::ExpressionRef encoder_input,
                                      ebm::StatementRef encoder_input_def,
                                      ebm::TypeRef encoder_input_type,
                                      ebm::ExpressionRef decode,
                                      ebm::TypeRef decode_type,
                                      ebm::ExpressionRef decoder_input,
                                      ebm::StatementRef decoder_input_def,
                                      ebm::TypeRef decoder_input_type,
                                      StateVariables state_variables) {
            format_encode_decode[node] = FormatEncodeDecode{
                .encode = encode,
                .encode_type = encode_type,
                .encoder_input = encoder_input,
                .encoder_input_def = encoder_input_def,
                .encoder_input_type = encoder_input_type,
                .decode = decode,
                .decode_type = decode_type,
                .decoder_input = decoder_input,
                .decoder_input_def = decoder_input_def,
                .decoder_input_type = decoder_input_type,
                .state_variables = std::move(state_variables),
            };
            format_encode_decode_cache[get_id(format_id)] = &format_encode_decode[node];
        }

        auto set_current_node(const std::shared_ptr<ast::Node>& node) {
            auto old = std::move(current_node);
            current_node = node;
            return futils::helper::defer([this, old = std::move(old)]() mutable {
                current_node = std::move(old);
            });
        }

        std::shared_ptr<ast::Node> get_current_node() const {
            return current_node;
        }

        FormatEncodeDecode* get_format_encode_decode(const std::shared_ptr<ast::Node>& node) {
            auto it = format_encode_decode.find(node);
            if (it != format_encode_decode.end()) {
                return &it->second;
            }
            return nullptr;
        }

        FormatEncodeDecode* get_format_encode_decode(ebm::StatementRef id) {
            auto it = format_encode_decode_cache.find(get_id(id));
            if (it != format_encode_decode_cache.end()) {
                return it->second;
            }
            return nullptr;
        }

        void cache_type(const std::shared_ptr<ast::Node>& node, ebm::TypeRef type) {
            type_cache[node] = type;
        }

        ebm::TypeRef get_cached_type(const std::shared_ptr<ast::Node>& node) const {
            auto it = type_cache.find(node);
            if (it != type_cache.end()) {
                return it->second;
            }
            return ebm::TypeRef{};
        }

        [[nodiscard]] auto set_self_ref(std::optional<ebm::ExpressionRef> ref) {
            auto old = self_ref;
            self_ref = ref;
            return futils::helper::defer([this, old]() {
                self_ref = old;
            });
        }

        std::optional<ebm::ExpressionRef> get_self_ref() const {
            return self_ref;
        }

        // The format itself. In a branch, self_ref is the struct that has the fields of the
        // branch, but a function belongs to the format wherever it is called.
        [[nodiscard]] auto set_format_self_ref(ebm::ExpressionRef ref) {
            auto old = self_ref;
            auto old_format = format_self_ref;
            self_ref = ref;
            format_self_ref = ref;
            return futils::helper::defer([this, old, old_format]() {
                self_ref = old;
                format_self_ref = old_format;
            });
        }

        std::optional<ebm::ExpressionRef> get_format_self_ref() const {
            return self_ref && format_self_ref ? format_self_ref : self_ref;
        }

        void set_self_ref_for_id(ebm::StatementRef id, ebm::ExpressionRef ref) {
            self_ref_map[get_id(id)] = ref;
        }

        std::optional<ebm::ExpressionRef> get_self_ref_for_id(ebm::StatementRef id) const {
            auto it = self_ref_map.find(get_id(id));
            if (it != self_ref_map.end()) {
                return it->second;
            }
            return std::nullopt;
        }

        void set_struct_variant_for_id(ebm::StatementRef id, ebm::TypeRef type) {
            struct_variant_map[get_id(id)] = type;
        }

        std::optional<ebm::TypeRef> get_struct_variant_for_id(ebm::StatementRef id) const {
            auto it = struct_variant_map.find(get_id(id));
            if (it != struct_variant_map.end()) {
                return it->second;
            }
            return std::nullopt;
        }

        bool is_on_available_check() const {
            return on_available_check;
        }

        auto set_on_available_check(bool value) {
            auto old = on_available_check;
            on_available_check = value;
            return futils::helper::defer([this, old]() {
                on_available_check = old;
            });
        }

        // The scope that the next convert_statement takes; any other statement converted on
        // the way gets no scope, so its guards do not move out of it.
        void set_pending_guard_scope(GuardScope* scope) {
            pending_guard_scope = scope;
        }

        GuardScope* take_pending_guard_scope() {
            auto s = pending_guard_scope;
            pending_guard_scope = nullptr;
            return s;
        }

        [[nodiscard]] auto enter_guard_scope(GuardScope* scope) {
            auto old = guard_scope;
            guard_scope = scope;
            return futils::helper::defer([this, old]() {
                guard_scope = old;
            });
        }

        bool can_add_guard() const {
            return guard_scope && !guard_suppressed;
        }

        GuardScope* get_guard_scope() const {
            return guard_scope;
        }

        void set_failing_function(const ast::Function* fn, std::string reason) {
            failing_functions[fn] = std::move(reason);
        }

        void add_function_parameter(const ast::Node* field) {
            function_parameters.insert(field);
        }

        bool is_function_parameter(const ast::Node* field) const {
            return function_parameters.contains(field);
        }

        void set_changing_function(const ast::Function* fn) {
            changing_functions.insert(fn);
        }

        bool has_changing_functions() const {
            return !changing_functions.empty();
        }

        bool is_changing_function(const ast::Function* fn) const {
            return changing_functions.contains(fn);
        }

        // The expression is taken apart: each call in it that changes something is moved in front of
        // the statement
        [[nodiscard]] auto set_in_order(bool value) {
            auto old = in_order;
            in_order = value;
            return futils::helper::defer([this, old]() {
                in_order = old;
            });
        }

        bool is_in_order() const {
            return in_order;
        }

        void set_settled_index(const ast::Expr* index, std::optional<ebm::ExpressionRef> value) {
            if (value) {
                settled_indices[index] = *value;
            }
            else {
                settled_indices.erase(index);
            }
        }

        std::optional<ebm::ExpressionRef> get_settled_index(const ast::Expr* index) const {
            auto it = settled_indices.find(index);
            return it == settled_indices.end() ? std::nullopt : std::optional(it->second);
        }

        bool has_failing_functions() const {
            return !failing_functions.empty();
        }

        // nullptr: the function cannot fail
        const std::string* get_fail_reason(const ast::Function* fn) const {
            auto found = failing_functions.find(fn);
            return found == failing_functions.end() ? nullptr : &found->second;
        }

        void set_function_of_id(ebm::StatementRef id, const std::shared_ptr<ast::Function>& fn) {
            functions_by_id[get_id(id)] = fn;
        }

        // the function of the .bgn whose body is converted; nullptr in an encode, a decode or an accessor
        std::shared_ptr<ast::Function> get_current_function() const {
            auto found = functions_by_id.find(get_id(current_function_id));
            return current_generate_type == GenerateType::Normal && found != functions_by_id.end() ? found->second : nullptr;
        }

        // A node that is found twice is safe if it is in both places
        void set_safe_in_function(const ast::Node* node, FunctionCheck check, bool safe) {
            auto [found, added] = safe_in_function.try_emplace({node, check}, safe);
            found->second = found->second && safe;
        }

        bool is_safe_in_function(const ast::Node* node, FunctionCheck check) const {
            auto found = safe_in_function.find({node, check});
            return current_generate_type == GenerateType::Normal && found != safe_in_function.end() && found->second;
        }

        void set_check_functions(bool value) {
            check_functions = value;
        }

        bool is_check_functions() const {
            return check_functions;
        }

        void add_function_with_check(const std::shared_ptr<ast::Function>& fn, std::string reason) {
            functions_with_checks.try_emplace(fn, std::move(reason));
        }

        const auto& get_functions_with_checks() const {
            return functions_with_checks;
        }

        [[nodiscard]] auto set_current_function_can_fail(bool value) {
            auto old = current_function_can_fail;
            current_function_can_fail = value;
            return futils::helper::defer([this, old]() {
                current_function_can_fail = old;
            });
        }

        bool is_current_function_can_fail() const {
            return current_function_can_fail;
        }

        // the call that is a statement by itself: it stays where it is
        [[nodiscard]] auto set_statement_call(const ast::Call* call) {
            auto old = statement_call;
            statement_call = call;
            return futils::helper::defer([this, old]() {
                statement_call = old;
            });
        }

        bool is_statement_call(const ast::Call* call) const {
            return call == statement_call;
        }

        bool can_hoist() const {
            return can_add_guard();
        }

        bool should_hoist_all() const {
            return can_hoist() && guard_scope->hoist_all;
        }

        void hoist(ebm::StatementRef declaration, ebm::StatementRef statement) {
            guard_scope->guards.push_back(Guard{.declaration = declaration, .statement = statement});
        }

        void add_guard(Guard&& guard) {
            if (!can_add_guard()) {
                return;
            }
            for (auto& g : guard_scope->guards) {
                if (!g.is_hoisted() && get_id(g.cond) == get_id(guard.cond) && (!is_nil(g.cond) || get_id(g.case_check) == get_id(guard.case_check))) {
                    return;
                }
            }
            guard_scope->guards.push_back(std::move(guard));
        }

        // The place in the source that reads a member of a union, while its conditions are converted.
        [[nodiscard]] auto set_union_read(const std::shared_ptr<ast::Expr>& node) {
            auto old = union_read;
            if (!union_read) {
                union_read = node;
            }
            return futils::helper::defer([this, old]() {
                union_read = old;
            });
        }

        const std::shared_ptr<ast::Expr>& get_union_read() const {
            return union_read;
        }

        [[nodiscard]] auto suppress_guards() {
            auto old = guard_suppressed;
            guard_suppressed = true;
            return futils::helper::defer([this, old]() {
                guard_suppressed = old;
            });
        }

        // the target of `=`: a member of a union is written there, not read
        [[nodiscard]] auto set_assign_target(const ast::Expr* target) {
            auto old = assign_target;
            assign_target = target;
            return futils::helper::defer([this, old]() {
                assign_target = old;
            });
        }

        bool is_assign_target(const ast::Expr* e) const {
            return e && e == assign_target;
        }

        [[nodiscard]] auto set_union_store_field(const ast::Expr* member, ebm::ExpressionRef field) {
            union_store_fields[member] = field;
            return futils::helper::defer([this, member]() {
                union_store_fields.erase(member);
            });
        }

        // the ones of `statements` from the index `begin`; nothing if this is not an encode
        void mark_encode_checks(const ebm::Block& statements, size_t begin = 0) {
            if (current_generate_type != GenerateType::Encode) {
                return;
            }
            for (size_t i = begin; i < statements.container.size(); i++) {
                encode_checks.insert(get_id(statements.container[i]));
            }
        }

        void add_encode_call_for_value(ebm::StatementRef variable, ebm::StatementRef call) {
            if (current_generate_type == GenerateType::Encode) {
                encode_calls_for_value.emplace_back(variable, call);
            }
        }

        const auto& get_encode_calls_for_value() const {
            return encode_calls_for_value;
        }

        bool is_encode_check(ebm::StatementRef ref) const {
            return encode_checks.contains(get_id(ref));
        }

        void set_length_availability(ebm::StatementRef field, std::vector<ebm::ExpressionRef> conditions) {
            length_availability[get_id(field)] = std::move(conditions);
        }

        std::vector<ebm::ExpressionRef> get_length_availability(ebm::StatementRef field) const {
            auto it = length_availability.find(get_id(field));
            if (it == length_availability.end()) {
                return {};
            }
            return it->second;
        }

        std::optional<ebm::ExpressionRef> get_union_store_field(const ast::Expr* e) const {
            auto it = union_store_fields.find(e);
            if (it == union_store_fields.end()) {
                return std::nullopt;
            }
            return it->second;
        }

        [[nodiscard]] auto push_index_range(std::shared_ptr<ast::Expr> index, std::shared_ptr<ast::Expr> base) {
            index_ranges.emplace_back(std::move(index), std::move(base));
            return futils::helper::defer([this]() {
                index_ranges.pop_back();
            });
        }

        const auto& get_index_ranges() const {
            return index_ranges;
        }
    };

    struct EBMRepository {
       private:
        ReferenceSource ident_source;
        std::vector<ebm::RefAlias> aliases;
        ReferenceRepository<ebm::IdentifierRef, ebm::Identifier, ebm::String, ebm::AliasHint::IDENTIFIER> identifier_repo{aliases};
        ReferenceRepository<ebm::StringRef, ebm::StringLiteral, ebm::String, ebm::AliasHint::STRING> string_repo{aliases};
        ReferenceRepository<ebm::TypeRef, ebm::Type, ebm::TypeBody, ebm::AliasHint::TYPE> type_repo{aliases};
        ReferenceRepository<ebm::ExpressionRef, ebm::Expression, ebm::ExpressionBody, ebm::AliasHint::EXPRESSION> expression_repo{aliases};
        ReferenceRepository<ebm::StatementRef, ebm::Statement, ebm::StatementBody, ebm::AliasHint::STATEMENT> statement_repo{aliases};
        std::vector<ebm::Loc> debug_locs;
        std::vector<ebm::StringRef> file_names;

        friend struct TransformContext;
        friend struct TestRepositoryAccessor;  // For test use only

       public:
        EBMRepository() = default;
        EBMRepository(const EBMRepository&) = delete;
        EBMRepository& operator=(const EBMRepository&) = delete;
        EBMRepository(EBMRepository&&) = delete;
        EBMRepository& operator=(EBMRepository&&) = delete;

        void clear() {
            ident_source = ReferenceSource{};
            identifier_repo.clear();
            string_repo.clear();
            type_repo.clear();
            expression_repo.clear();
            statement_repo.clear();
            debug_locs.clear();
        }

        // after this call, getter functions will returns nullptr
        // before reuse it, you should call clear()
        expected<void> finalize(ebm::ExtendedBinaryModule& mod, bool verify_uniqueness);

        expected<void> add_files(std::vector<std::string>&& names);

        template <AnyRef T>
        expected<void> add_debug_loc(brgen::lexer::Loc loc, T ref) {
            ebm::Loc debug_loc;
            MAYBE(file_id, varint(loc.file));
            MAYBE(line, varint(loc.line));
            MAYBE(column, varint(loc.col));
            MAYBE(start, varint(loc.pos.begin));
            MAYBE(end, varint(loc.pos.end));
            debug_loc.ident = to_any_ref(ref);
            debug_loc.file_id = file_id;
            debug_loc.line = line;
            debug_loc.column = column;
            debug_loc.start = start;
            debug_loc.end = end;
            debug_locs.push_back(debug_loc);
            return {};
        }

        expected<ebm::StatementRef> new_statement_id() {
            return statement_repo.new_id(ident_source);
        }

        expected<ebm::TypeRef> new_type_id() {
            return type_repo.new_id(ident_source);
        }

        expected<ebm::ExpressionRef> new_expression_id() {
            return expression_repo.new_id(ident_source);
        }

        ReferenceSource& get_identifier_source() {
            return ident_source;
        }

        expected<ebm::IdentifierRef> add_identifier(const std::string& name) {
            auto len = varint(name.size());
            if (!len) {
                return unexpect_error("Failed to create varint for identifier length: {}", len.error().error());
            }
            ebm::String string_literal;
            string_literal.data = name;
            string_literal.length = *len;
            return identifier_repo.add(ident_source, std::move(string_literal));
        }

        expected<ebm::TypeRef> add_type(ebm::TypeBody&& body) {
            return type_repo.add(ident_source, std::move(body));
        }

        expected<ebm::TypeRef> add_type(ebm::TypeRef id, ebm::TypeBody&& body) {
            return type_repo.add(id, std::move(body));
        }

        expected<ebm::StatementRef> add_statement(ebm::StatementRef id, ebm::StatementBody&& body) {
            return statement_repo.add(id, std::move(body));
        }

        expected<ebm::StatementRef> add_statement_unique(ebm::StatementRef id, ebm::StatementBody&& body) {
            return statement_repo.add_unique(id, std::move(body));
        }

        expected<ebm::StatementRef> add_statement(ebm::StatementBody&& body) {
            return statement_repo.add(ident_source, std::move(body));
        }

        expected<ebm::StringRef> add_string(const std::string& str) {
            auto len = varint(str.size());
            if (!len) {
                return unexpect_error("Failed to create varint for string length: {}", len.error().error());
            }
            ebm::String string_literal;
            string_literal.data = str;
            string_literal.length = *len;
            return string_repo.add(ident_source, std::move(string_literal));
        }

        expected<ebm::ExpressionRef> add_expr(ebm::ExpressionBody&& body) {
            if (is_nil(body.type)) {
                return unexpect_error("Expression type is not set: {}", to_string(body.kind));
            }
            return expression_repo.add(ident_source, std::move(body));
        }

        expected<ebm::ExpressionRef> add_expr(ebm::ExpressionRef id, ebm::ExpressionBody&& body) {
            if (is_nil(body.type)) {
                return unexpect_error("Expression type is not set: {}", to_string(body.kind));
            }
            return expression_repo.add(id, std::move(body));
        }

        expected<ebm::ExpressionRef> add_expr_unique(ebm::ExpressionRef id, ebm::ExpressionBody&& body) {
            if (is_nil(body.type)) {
                return unexpect_error("Expression type is not set: {}", to_string(body.kind));
            }
            return expression_repo.add_unique(id, std::move(body));
        }

        ebm::Statement* get_statement(const ebm::StatementRef& ref) {
            return statement_repo.get(ref);
        }

        ebm::Expression* get_expression(const ebm::ExpressionRef& ref) {
            return expression_repo.get(ref);
        }

        ebm::Type* get_type(const ebm::TypeRef& ref) {
            return type_repo.get(ref);
        }

        expected<void> rewrite_type_alias(ebm::TypeRef alias_id, ebm::TypeRef new_target_id) {
            return type_repo.rewrite_alias_target(alias_id, new_target_id);
        }
    };

    struct ConverterContext {
       private:
        std::shared_ptr<StatementConverter> statement_converter;
        std::shared_ptr<ExpressionConverter> expression_converter;
        std::shared_ptr<EncoderConverter> encoder_converter;
        std::shared_ptr<DecoderConverter> decoder_converter;
        std::shared_ptr<TypeConverter> type_converter;

        EBMRepository repo_;
        ConverterState state_;

       public:
        ConverterContext();

        EBMRepository& repository() {
            return repo_;
        }

        ConverterState& state() {
            return state_;
        }

        StatementConverter& get_statement_converter();

        ExpressionConverter& get_expression_converter();

        EncoderConverter& get_encoder_converter();

        DecoderConverter& get_decoder_converter();

        TypeConverter& get_type_converter();

        // shorthand for creating a type with a single kind
        expected<ebm::StatementRef> convert_statement(const std::shared_ptr<ast::Node>& node);
        expected<ebm::StatementRef> convert_statement(ebm::StatementRef, const std::shared_ptr<ast::Node>& node);
        expected<ebm::ExpressionRef> convert_expr(const std::shared_ptr<ast::Expr>& node);
        expected<ebm::TypeRef> convert_type(const std::shared_ptr<ast::Type>& type, const std::shared_ptr<ast::Field>& field = nullptr);
    };

    expected<ebm::TypeRef> get_single_type(ebm::TypeKind kind, ConverterContext& ctx);
    expected<ebm::TypeRef> get_counter_type(ConverterContext& ctx);
    expected<ebm::TypeRef> get_unsigned_n_int(ConverterContext& ctx, size_t n);
    expected<ebm::TypeRef> get_u8_n_array(ConverterContext& ctx, size_t n, ebm::ArrayAnnotation annot);
    expected<ebm::TypeRef> get_bool_type(ConverterContext& ctx);
    expected<ebm::TypeRef> get_void_type(ConverterContext& ctx);
    expected<ebm::TypeRef> get_encoder_return_type(ConverterContext& ctx);
    expected<ebm::TypeRef> get_decoder_return_type(ConverterContext& ctx);
    expected<ebm::ExpressionRef> get_int_literal(ConverterContext& ctx, std::uint64_t value);
    ebm::ExpressionBody get_int_literal_body(ebm::TypeRef type, std::uint64_t value);

    expected<std::string> decode_base64(const std::shared_ptr<ast::StrLiteral>& lit);

    // convert/statement.cpp
    expected<void> append_guard_checks(ConverterContext& ctx, GuardScope& scope, ebm::Block& block);

    // convert/failing_function.cpp (ADR 0057)

    // the function that `callee` of a call names, or nullptr
    std::shared_ptr<ast::Function> called_function(const std::shared_ptr<ast::Expr>& callee);
    // The functions whose body has a check (ADR 0057), with the reason
    using FunctionsWithChecks = std::map<std::shared_ptr<ast::Function>, std::string>;
    // marks the functions that can fail
    expected<void> find_failing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root, const FunctionsWithChecks& with_checks);
    // names them on stderr
    void report_failing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root);
    // with --no-function-check: a warning for each function that reads what may not be there
    void report_unchecked_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root);
    // file:line, for the reason of a failure: without the directories
    std::string position_of(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node);
    // convert/known_condition.cpp: notes the places in functions that need no check
    void find_known_conditions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root);
    bool has_failing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node);
    // whether every call and every read of the stream goes in front of the statement (GuardScope): it has
    // a call that can fail, or an index that is read from the stream and has to be checked before its use
    bool must_hoist_all(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node);
    // The condition of a branch that has fields: the accessors of the fields evaluate it too, and
    // have no way to report a failure
    expected<void> check_branch_condition(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& cond);
    // `body` (a CALL of `fn`) becomes a variable that a statement in front sets
    expected<void> hoist_failing_call(ConverterContext& ctx, const std::shared_ptr<ast::Call>& node, const std::shared_ptr<ast::Function>& fn, ebm::ExpressionBody& body);
    // a variable that has the value, defined in front of the statement
    expected<ebm::ExpressionRef> hoist_value(ConverterContext& ctx, ebm::ExpressionRef value);
    // convert/expression.cpp
    std::shared_ptr<ast::Expr> strip_paren(std::shared_ptr<ast::Expr> e);
    // `=`, `+=` and the like, and not `:=`
    bool is_reassignment(ast::BinaryOp op);

    // convert/evaluation_order.cpp

    // marks the functions whose call changes something that the caller can see
    void find_changing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root);
    // a call of such a function
    bool is_changing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node);
    bool has_changing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node);
    // Whether the operands have such a call and another part that it could change.
    // reads_object: what the operands belong to reads the object that they are in
    bool needs_order(ConverterContext& ctx, const std::vector<std::shared_ptr<ast::Expr>>& operands, bool reads_object = false);
    // The value of node, in a variable if an operand after it changes something
    expected<ebm::ExpressionRef> keep_before(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::ExpressionRef value, bool changing_after);

    // Indices that are evaluated before the place that they are in is converted
    struct SettledIndices {
       private:
        ConverterState& state;
        std::vector<const ast::Expr*> indices;

       public:
        explicit SettledIndices(ConverterState& state)
            : state(state) {}
        SettledIndices(const SettledIndices&) = delete;

        void add(const ast::Expr* index, ebm::ExpressionRef value) {
            state.set_settled_index(index, value);
            indices.push_back(index);
        }

        ~SettledIndices() {
            for (auto index : indices) {
                state.set_settled_index(index, std::nullopt);
            }
        }
    };
    // `a[i].b[j]` stays a place, with a variable for each index that can change or changes something
    expected<void> settle_place(ConverterContext& ctx, std::shared_ptr<ast::Expr> place, SettledIndices& settled);

    // `f(x)` as a statement, if f can fail; false: it is something else, and body is not changed
    expected<bool> convert_failing_call_statement(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::StatementBody& body);

    struct StatementConverter {
        ConverterContext& ctx;
        expected<ebm::StatementRef> convert_statement(const std::shared_ptr<ast::Node>& node);

        expected<ebm::StructDecl> convert_struct_decl(ebm::IdentifierRef name, const std::shared_ptr<ast::StructType>& node, ebm::TypeRef related_variant = {});
        expected<ebm::StatementRef> convert_statement(ebm::StatementRef ref, const std::shared_ptr<ast::Node>& node);
        expected<ebm::FunctionDecl> convert_function_decl(ebm::StatementRef func_id, const std::shared_ptr<ast::Function>& node, GenerateType typ, ebm::StatementRef coder_input_ref);
        expected<void> declare_function_params(ebm::StatementRef func_id, const std::shared_ptr<ast::Function>& node);
        expected<void> prepare_method_call(const std::shared_ptr<ast::Function>& node);
        expected<void> derive_match_lowered_if(ebm::MatchStatement& match_stmt, bool trial_match);
        expected<ebm::StatementRef> convert_struct_decl(const std::shared_ptr<ast::StructType>& node, ebm::TypeRef related_variant = {});

       private:
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Assert>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Return>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Break>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Continue>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::If>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Loop>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Match>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::IndentBlock>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::MatchBranch>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Program>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Format>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Enum>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::EnumMember>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Function>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Metadata>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::State>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Field>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::ExplicitError>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Import>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::ImplicitYield>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Binary>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::ScopedStatement>& node, ebm::StatementRef id, ebm::StatementBody& body);
        expected<void> convert_statement_impl(const std::shared_ptr<ast::SpecifyOrder>& node, ebm::StatementRef id, ebm::StatementBody& body);

        // Fallback for unhandled types
        expected<void> convert_statement_impl(const std::shared_ptr<ast::Node>& node, ebm::StatementRef id, ebm::StatementBody& body);

        expected<ebm::StatementBody> convert_loop_body(const std::shared_ptr<ast::Loop>& node);

        expected<ebm::StatementBody> convert_property_decl(const std::shared_ptr<ast::Field>& node);
    };

    struct ExpressionConverter {
        ConverterContext& ctx;
        expected<ebm::ExpressionRef> convert_expr(const std::shared_ptr<ast::Expr>& node);

        // for match statement lowering
        expected<ebm::ExpressionRef> convert_equal(ebm::ExpressionRef a, ebm::ExpressionRef b);
        // The condition of a branch of a match without a target, as one boolean expression.
        expected<ebm::ExpressionRef> convert_condition_without_target(ebm::ExpressionRef cond);

       private:
        expected<void> convert_expr_impl(const std::shared_ptr<ast::IntLiteral>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::BoolLiteral>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::StrLiteral>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::TypeLiteral>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Ident>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Binary>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Unary>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Index>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::MemberAccess>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Cast>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::BitCast>& node, ebm::ExpressionBody& body);  // convert/float.cpp
        // the cast from or to a float; false if it is another one (convert/float.cpp)
        expected<bool> convert_float_cast(const std::shared_ptr<ast::Cast>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Range>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::IOOperation>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Paren>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Cond>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Call>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Available>& node, ebm::ExpressionBody& body);

        expected<void> convert_expr_impl(const std::shared_ptr<ast::If>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Match>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::CharLiteral>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::OrCond>& node, ebm::ExpressionBody& body);
        expected<void> convert_expr_impl(const std::shared_ptr<ast::SizeOf>& node, ebm::ExpressionBody& body);

        // Fallback for unhandled types
        expected<void> convert_expr_impl(const std::shared_ptr<ast::Expr>& node, ebm::ExpressionBody& body);
    };

    expected<ebm::ExpressionRef> get_alignment_requirement(ConverterContext& ctx, std::uint64_t alignment_bytes, ebm::StreamType type, ebm::StatementRef io_ref);

    struct EncoderConverter {
        ConverterContext& ctx;
        // range_field: the field whose integer (or enum) values are written here when `field` is null,
        // e.g. for the elements of an array field. The range check (ENCODE_INT_RANGE) is made only
        // for the values of a field; `output.put(x)` and the inner write of an enum have none.
        expected<ebm::StatementBody> encode_field_type(const std::shared_ptr<ast::Type>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref, const std::shared_ptr<ast::Field>& range_field = nullptr);
        // input = input.map(f, g) (ADR 0068): writes map(byte, index) for each byte of the field
        expected<ebm::StatementBody> encode_mapped_bytes(const std::shared_ptr<ast::ArrayType>& aty, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref,
                                                         const std::function<expected<ebm::ExpressionRef>(ebm::ExpressionRef byte, ebm::ExpressionRef index)>& map);
        // internally, this method casts base_ref to unsigned n int type if necessary
        // so no need to cast it before calling this method
        expected<ebm::StatementRef> encode_multi_byte_int_with_fixed_array(ebm::StatementRef io_ref, ebm::StatementRef field, size_t n, ebm::IOAttribute endian, ebm::ExpressionRef from, ebm::TypeRef cast_from);

        expected<void> encode_int_type(ebm::IOData& io_desc, const std::shared_ptr<ast::IntType>& typ, ebm::ExpressionRef base_ref);

       private:
        expected<void> encode_float_type(ebm::IOData& io_desc, const std::shared_ptr<ast::FloatType>& typ, ebm::ExpressionRef base_ref);
        expected<void> encode_enum_type(ebm::IOData& io_desc, const std::shared_ptr<ast::EnumType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field);
        expected<void> encode_array_type(ebm::IOData& io_desc, const std::shared_ptr<ast::ArrayType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, std::vector<ebm::StatementRef>& pre_statements, const std::shared_ptr<ast::Field>& range_field);
        expected<void> encode_str_literal_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StrLiteralType>& typ, ebm::ExpressionRef base_ref);
        expected<void> encode_struct_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StructType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field);
    };

    // `if length < 0 { error }` for a length (or an offset) of a signed type. An unsigned one
    // cannot be negative and gets no statement.
    // related: the field whose length it is, for the path of the error (ADR 0074)
    expected<std::optional<ebm::StatementRef>> reject_negative_length(ConverterContext& ctx, ebm::ExpressionRef length, ebm::StatementRef related);
    // The FieldDecl of a field, for the path of an error (ADR 0074). Nil if it is not converted yet.
    ebm::StatementRef field_decl_of(ConverterContext& ctx, const ast::Field& field);

    struct DecoderConverter {
        ConverterContext& ctx;
        // for a field with (input.peek = true): reads `type` into base_ref and does not move on
        expected<ebm::StatementBody> decode_peeked_field(const std::shared_ptr<ast::IntType>& type, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref);
        expected<ebm::StatementBody> decode_field_type(const std::shared_ptr<ast::Type>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref);
        expected<ebm::StatementRef> decode_multi_byte_int_with_fixed_array(ebm::StatementRef io_ref, ebm::StatementRef field_ref, size_t n, ebm::IOAttribute endian, ebm::ExpressionRef to, ebm::TypeRef cast_to);

        expected<void> decode_int_type(ebm::IOData& io_desc, const std::shared_ptr<ast::IntType>& typ, ebm::ExpressionRef base_ref);

       private:
        expected<void> decode_float_type(ebm::IOData& io_desc, const std::shared_ptr<ast::FloatType>& typ, ebm::ExpressionRef base_ref);
        expected<void> decode_enum_type(ebm::IOData& io_desc, const std::shared_ptr<ast::EnumType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field);
        expected<void> decode_array_type(ebm::IOData& io_desc, const std::shared_ptr<ast::ArrayType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, std::vector<ebm::StatementRef>& pre_statements);
        expected<void> decode_str_literal_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StrLiteralType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field);
        expected<void> decode_struct_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StructType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field);
    };

    struct TypeConverter {
        ConverterContext& ctx;
        expected<ebm::TypeRef> convert_type(const std::shared_ptr<ast::Type>& type, const std::shared_ptr<ast::Field>& field = nullptr);
        expected<ebm::TypeBody> convert_function_type(const std::shared_ptr<ast::FunctionType>& type);

        expected<ebm::CastType> get_cast_type(ebm::TypeRef dest, ebm::TypeRef src);
    };

    expected<ebm::StatementRef> add_endian_specific(ConverterContext& ctx, ebm::IOAttribute endian, std::function<expected<ebm::StatementRef>()> on_little_endian, std::function<expected<ebm::StatementRef>()> on_big_endian);
    expected<void> construct_string_array(ConverterContext& ctx, ebm::Block& block, ebm::ExpressionRef n_array, const std::string& candidate);

    // related: what names the error (ADR 0074; nil: the current function). check_text: the text
    // of the condition in the .bgn (nil: not known)
    expected<ebm::StatementBody> assert_statement_body(ConverterContext& ctx, ebm::ExpressionRef condition, ebm::StatementRef related = {}, ebm::StringRef check_text = {});
    expected<ebm::StatementRef> assert_statement(ConverterContext& ctx, ebm::ExpressionRef condition, ebm::StatementRef related = {}, ebm::StringRef check_text = {});
    // The text of a condition for check_text (ADR 0074): cut to 80 bytes, 77 and "..." (at a
    // boundary of UTF-8 characters)
    std::string cut_check_text(std::string text);
    // For a `[..]T(v)` that ends the input after another `[..]` (docs/decisions/0055): on
    // encode, the check that the bytes in front of it are not one more v.
    expected<std::optional<ebm::StatementRef>> check_trailing_repeat_border(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, bool is_enc);
    // Whether target is one of the arguments of the field.
    expected<ebm::ExpressionRef> is_one_of_arguments(ConverterContext& ctx, ast::Field& node, ebm::ExpressionRef target);
    expected<ebm::ExpressionRef> get_max_value_expr(ConverterContext& ctx, ebm::TypeRef type);
    // ADR 0034: resolve a call target to its parameter list, so each AS_ARG can be tagged
    // with the PARAMETER_DECL it is passed to. nullopt when the callee isn't a plain fn/method ref.
    expected<std::optional<std::vector<ebm::StatementRef>>> resolve_callee_params(ConverterContext& ctx, ebm::ExpressionRef callee);
    expected<ebm::BinaryOp> convert_assignment_binary_op(ast::BinaryOp op);
    expected<std::pair<ebm::ExpressionRef, ebm::ExpressionRef>> insert_binary_op_cast(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef dst_type, ebm::ExpressionRef left, ebm::ExpressionRef right);
    // Adds `left bop right` with the casts it needs. A comparison of a signed and an unsigned
    // integer compares the values.
    expected<ebm::ExpressionRef> add_binary_op(ConverterContext& ctx, ebm::BinaryOp bop, ebm::TypeRef type, ebm::ExpressionRef left, ebm::ExpressionRef right);
    expected<ebm::BinaryOp> convert_binary_op(ast::BinaryOp op);
    expected<std::pair<ebm::ExpressionRef, ebm::TypeRef>> cast_to_common_type(ConverterContext& ctx, ebm::ExpressionRef expr, ebm::TypeRef type);
    expected<std::optional<ebm::TypeRef>> get_common_type(ConverterContext& ctx, ebm::TypeRef a, ebm::TypeRef b);
    expected<ebm::ExpressionBody> make_conditional(ConverterContext& ctx, ebm::TypeRef type, ebm::ExpressionRef cond, ebm::ExpressionRef then, ebm::ExpressionRef els);
    expected<std::optional<std::pair<ebm::StatementRef, ebm::ExpressionRef>>> handle_variant_alternative(ConverterContext& ctx, ebm::TypeRef alt_type, ebm::InitCheckType typ, ebm::StatementRef related_function);
    // Structs from `current_struct` outward to `parent_format` (exclusive), innermost first: each is an arm of a union
    expected<std::vector<ebm::WeakStatementRef>> variant_chain(ConverterContext& ctx, ebm::WeakStatementRef current_struct, ebm::WeakStatementRef parent_format);
    expected<ebm::StatementRef> make_union_init_check(ConverterContext& ctx, ebm::TypeRef alt_type, ebm::InitCheckType typ, ebm::StatementRef related_function, ebm::ExpressionRef self_ref);
    expected<ebm::StatementRef> variant_check(ConverterContext& ctx, ebm::WeakStatementRef alt_struct, ebm::InitCheckType typ, ebm::StatementRef func);
    expected<ebm::StatementRef> make_field_init_check(ConverterContext& ctx, ebm::ExpressionRef base_ref, bool encode, ebm::StatementRef function_ref);
    // ENCODE_INT_RANGE check of `value` against `bits` bits (convert/encode.cpp). Also used by
    // transform/bit_fields.cpp to check the fields of a format packed into a bit group.
    expected<ebm::StatementRef> make_int_range_check(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t bits, bool is_signed, ebm::StatementRef field_ref, std::string_view field_name, ebm::StatementRef related_function);

    struct TransformContext {
       private:
        ConverterContext& ctx;

       public:
        TransformContext(ConverterContext& ctx)
            : ctx(ctx) {}

        auto& type_repository() {
            return ctx.repository().type_repo;
        }

        auto& statement_repository() {
            return ctx.repository().statement_repo;
        }

        auto& expression_repository() {
            return ctx.repository().expression_repo;
        }

        auto& identifier_repository() {
            return ctx.repository().identifier_repo;
        }

        auto& string_repository() {
            return ctx.repository().string_repo;
        }

        auto& alias_vector() {
            return ctx.repository().aliases;
        }

        auto& file_names() {
            return ctx.repository().file_names;
        }

        auto& debug_locations() {
            return ctx.repository().debug_locs;
        }

        auto max_id() const {
            return ctx.repository().ident_source.current_id();
        }

        void set_max_id(std::uint64_t id) {
            ctx.repository().ident_source.set_current_id(id);
        }

        expected<ebm::AnyRef> new_id() {
            return ctx.repository().ident_source.new_id().transform([](ebm::Varint id) {
                return ebm::AnyRef{id};
            });
        }

        auto& context() {
            return ctx;
        }

        // RuntimeState companion synthesized by lower_runtime_state (ADR 0039).
        // nil struct_id means no companion exists yet; later passes
        // (derive_very_slow_bit_ops) may synthesize or extend it.
        struct RuntimeStateInfo {
            ebm::StatementRef struct_id;
            ebm::TypeRef type;
            ebm::StatementRef offset_field;
            ebm::StatementRef bit_offset_field;   // absolute bit offset (gated)
            ebm::StatementRef current_bit_field;  // very_slow: bit position 0-7 in current_byte
            ebm::StatementRef current_byte_field;  // very_slow: partially consumed/filled byte
        };

        RuntimeStateInfo& runtime_state_info() {
            return runtime_state_info_;
        }

        void recalculate_id_index_map() {
            type_repository().recalculate_id_index_map();
            identifier_repository().recalculate_id_index_map();
            expression_repository().recalculate_id_index_map();
            statement_repository().recalculate_id_index_map();
            string_repository().recalculate_id_index_map();
        }

       private:
        RuntimeStateInfo runtime_state_info_;
    };

    auto print_if_verbose(auto&&... args) {
        if (verbose_error) {
            (futils::wrap::cerr_wrap() << ... << args);
        }
    }

    // The value an if or a match of constants takes (the one value of the arm its constant
    // conditions choose), else nullptr. convert/expression.cpp.
    std::shared_ptr<ast::Expr> constant_arm_value(const std::shared_ptr<ast::Node>& node, size_t depth = 0);
}  // namespace ebmgen
