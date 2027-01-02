/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <unordered_map>
#include <functional>
#include <optional>
#include <string>
#include <cstdint>
#include <variant>
#include <vector>
#include "common.hpp"

namespace ebmgen {

    struct InverseRef {
        const char* name;
        std::optional<size_t> index;
        ebm::AnyRef ref;
        ebm::AliasHint hint;
    };

    using ObjectVariant = std::variant<std::monostate, const ebm::Identifier*, const ebm::StringLiteral*, const ebm::Type*, const ebm::Statement*, const ebm::Expression*>;

    struct EBMProxy {
        ebm::AnyRef max_id;
        const std::vector<ebm::Statement>& statements;
        const std::vector<ebm::Expression>& expressions;
        const std::vector<ebm::Type>& types;
        const std::vector<ebm::Identifier>& identifiers;
        const std::vector<ebm::StringLiteral>& strings;
        const std::vector<ebm::RefAlias>& aliases;
        const std::vector<ebm::Loc>& locs;
        const ebm::ExtendedBinaryModule* origin = nullptr;

        constexpr EBMProxy(const ebm::ExtendedBinaryModule& module)
            : max_id(module.max_id), statements(module.statements), expressions(module.expressions), types(module.types), identifiers(module.identifiers), strings(module.strings), aliases(module.aliases), locs(module.debug_info.locs), origin(&module) {
        }

        constexpr EBMProxy(const std::vector<ebm::Statement>& stmts,
                           const std::vector<ebm::Expression>& exprs,
                           const std::vector<ebm::Type>& tys,
                           const std::vector<ebm::Identifier>& idents,
                           const std::vector<ebm::StringLiteral>& strs,
                           const std::vector<ebm::RefAlias>& als,
                           const std::vector<ebm::Loc>& locs)
            : max_id{}, statements(stmts), expressions(exprs), types(tys), identifiers(idents), strings(strs), aliases(als), locs(locs), origin(nullptr) {
        }
    };

    struct lazy_init_tag {};

    constexpr lazy_init_tag lazy_init{};

    namespace mapping {
        enum class BuildMapOption {
            NONE = 0,
            BUILD_MAP_USE_DEBUG_LOC = 1 << 0,
            BUILD_MAP_USE_INVERSE_REF = 1 << 1,
            BUILD_MAP_SKIP_IF_UNCHANGED = 1 << 2,
        };
        constexpr BuildMapOption operator|(BuildMapOption a, BuildMapOption b) {
            return static_cast<BuildMapOption>(static_cast<int>(a) | static_cast<int>(b));
        }

        constexpr bool operator&(BuildMapOption a, BuildMapOption b) {
            return (static_cast<int>(a) & static_cast<int>(b)) != 0;
        }
    }  // namespace mapping

    struct MappingTable {
        explicit MappingTable(EBMProxy module)
            : module_(module) {
            build_maps();
        }

        explicit MappingTable(EBMProxy module, lazy_init_tag)
            : module_(module) {
        }

        bool valid() const;
        size_t original_id_count() const;
        size_t mapped_id_count() const;

        const ebm::Identifier* get_identifier(const ebm::IdentifierRef& ref) const;
        const ebm::StringLiteral* get_string_literal(const ebm::StringRef& ref) const;
        const ebm::Type* get_type(const ebm::TypeRef& ref) const;
        const ebm::Statement* get_statement(const ebm::StatementRef& ref) const;
        const ebm::Statement* get_statement(const ebm::WeakStatementRef& ref) const;
        const ebm::Expression* get_expression(const ebm::ExpressionRef& ref) const;

        ObjectVariant get_object(const ebm::AnyRef& ref) const;
        // useful for generic use
        ObjectVariant get_object(const ebm::StatementRef& ref) const;
        ObjectVariant get_object(const ebm::ExpressionRef& ref) const;
        ObjectVariant get_object(const ebm::TypeRef& ref) const;
        ObjectVariant get_object(const ebm::IdentifierRef& ref) const;
        ObjectVariant get_object(const ebm::StringRef& ref) const;

        std::optional<ebm::TypeKind> get_type_kind(const ebm::TypeRef& ref) const {
            if (const auto* type = get_type(ref)) {
                return type->body.kind;
            }
            return std::nullopt;
        }

        std::optional<ebm::StatementKind> get_statement_kind(const ebm::StatementRef& ref) const {
            if (const auto* stmt = get_statement(ref)) {
                return stmt->body.kind;
            }
            return std::nullopt;
        }

        std::optional<ebm::ExpressionKind> get_expression_kind(const ebm::ExpressionRef& ref) const {
            if (const auto* expr = get_expression(ref)) {
                return expr->body.kind;
            }
            return std::nullopt;
        }

        // Gets the identifier name associated with the given reference.
        // Code generator should use this, not direct access to IdentifierRef member access (via get_identifier).
        std::string get_associated_identifier(const ebm::StatementRef& ref, std::string_view prefix = "") const;
        std::string get_associated_identifier(const ebm::WeakStatementRef& ref, std::string_view prefix = "") const;
        expected<std::string> get_associated_identifier(const ebm::ExpressionRef& ref, std::string_view prefix = "") const;
        expected<std::string> get_associated_identifier(const ebm::TypeRef& ref, std::string_view prefix = "") const;

        const ebm::Identifier* get_identifier(const ebm::StatementRef& ref) const;
        const ebm::Identifier* get_identifier(const ebm::WeakStatementRef& ref) const;

        const ebm::Identifier* get_identifier(const ebm::ExpressionRef& ref) const;

        const ebm::Identifier* get_identifier(const ebm::TypeRef& ref) const;

        const ebm::Identifier* get_identifier(const ebm::AnyRef& ref) const;

        // same as get_statement(ebm::StatementRef{module().max_id.id})
        const ebm::Statement* get_entry_point() const;

        const EBMProxy& module() const {
            return module_;
        }

        const std::vector<InverseRef>* get_inverse_ref(const ebm::AnyRef& ref) const;

        void register_default_prefix(ebm::StatementKind kind, std::string_view prefix) {
            default_identifier_prefix_[kind] = prefix;
        }

        std::string_view get_default_prefix(ebm::StatementRef ref) const;

        std::string_view get_default_prefix(ebm::StatementKind kind) const {
            auto found = default_identifier_prefix_.find(kind);
            if (found != default_identifier_prefix_.end()) {
                return found->second;
            }
            return "tmp";
        }

        const ebm::Loc* get_debug_loc(const ebm::AnyRef& ref) const;

        void directly_map_statement_identifier(ebm::StatementRef ref, std::string&& name);
        void remove_directly_mapped_statement_identifier(ebm::StatementRef ref);
        void build_maps(mapping::BuildMapOption options = mapping::BuildMapOption::BUILD_MAP_USE_DEBUG_LOC | mapping::BuildMapOption::BUILD_MAP_USE_INVERSE_REF);

        void set_identifier_modifier(std::function<void(ebm::StatementRef, std::string&)>&& modifier) {
            identifier_modifier = std::move(modifier);
        }

        // The letters of a name of the .bgn in the language (ADR 0044), before the identifier modifier and
        // the style of the names of the place. By default a letter that is not ASCII is u<hex> (🎅 is
        // u1f385, データ is u30c7u30fcu30bf); a language that takes such letters keeps them
        // (keep_name_letters) or sets its own rule. A name of ASCII letters is never changed.
        void set_name_letters(std::function<std::string(std::string_view)> letters) {
            name_letters_ = std::move(letters);
        }
        void keep_name_letters() {
            name_letters_ = [](std::string_view name) { return std::string(name); };
        }
        std::string name_letters(std::string_view name) const;

        // Names of the parts that the .bgn does not name, made from the format and the place
        // (ADR 0083): the struct of a case of a union (<Format>_<place>, e.g. UnionFieldLength_kind_1),
        // the union itself (<Format>_<place of its condition>, e.g. UnionFieldLength_kind), and the
        // RuntimeState struct (<first format of the file>RuntimeState). They are unique in one file;
        // the formats of two files have other names, so their names differ too.
        // After this call, get_associated_identifier gives such a struct its name through `style`
        // (default: the name with the `_` of a prefix that starts with one, as _Struct gives).
        // style_unions: variant_name gives the name of a union through `style` too (a language whose
        // names of the place cannot be written as they are: Hike, Dart)
        void enable_location_names(std::function<std::string(std::string_view prefix, std::string_view name)> style = {}, bool style_unions = false);
        bool location_names_enabled() const {
            return location_names_enabled_;
        }
        // the name made for a statement (struct of a case) or a type (union), or nullptr
        const std::string* location_name(std::uint64_t id) const;
        // the place of a named part in the order of the .bgn (formats in the order they are written,
        // then the unions and cases inside each); for an order that does not depend on ids
        std::optional<size_t> location_order(std::uint64_t id) const {
            auto found = location_order_.find(id);
            return found == location_order_.end() ? std::nullopt : std::optional<size_t>(found->second);
        }
        // the name of a union type: its location name, or `prefix` with its id as before
        std::string variant_name(ebm::TypeRef type, std::string_view prefix = "Variant") const;
        // the RuntimeState struct (nil when the module has none)
        ebm::StatementRef runtime_state_struct() const;
        // the fields of a format that the .bgn does not name (`:"\0"`, the holder of a union, the storage
        // of a bit group), as the fields of the format refer to them: a field that is the same as another
        // one of the format is an alias of it, with a name of its own (unnamed2). Filled by
        // enable_location_names.
        const std::vector<ebm::StatementRef>& unnamed_fields() const {
            return unnamed_fields_;
        }

       private:
        EBMProxy module_;
        // Caches for faster lookups
        std::unordered_map<std::uint64_t, const ebm::Identifier*> identifier_map_;
        std::unordered_map<std::uint64_t, const ebm::StringLiteral*> string_literal_map_;
        std::unordered_map<std::uint64_t, const ebm::Type*> type_map_;
        std::unordered_map<std::uint64_t, const ebm::Statement*> statement_map_;
        std::unordered_map<std::uint64_t, const ebm::Expression*> expression_map_;
        std::unordered_map<std::uint64_t, std::vector<InverseRef>> inverse_refs_;
        std::unordered_map<ebm::StatementKind, std::string> default_identifier_prefix_;
        std::unordered_map<std::uint64_t, std::string> statement_identifier_direct_map_;
        std::unordered_map<std::uint64_t, const ebm::Loc*> debug_loc_map_;
        std::function<void(ebm::StatementRef, std::string&)> identifier_modifier;
        std::function<std::string(std::string_view)> name_letters_;
        bool location_names_enabled_ = false;
        std::unordered_map<std::uint64_t, std::string> location_names_;
        std::vector<ebm::StatementRef> unnamed_fields_;
        std::unordered_map<std::uint64_t, size_t> location_order_;
        std::function<std::string(std::string_view, std::string_view)> location_name_style_;
        bool style_union_names_ = false;
        void build_location_names();
    };
}  // namespace ebmgen