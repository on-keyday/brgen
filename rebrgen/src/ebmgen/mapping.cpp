/*license*/
#include "mapping.hpp"
#include "common.hpp"
#include "ebm/extended_binary_module.hpp"
#include <algorithm>
#include <cctype>
#include <format>
#include <unordered_set>

namespace ebmgen {
    bool verbose_error;
    // Builds maps from vector data for faster access
    void MappingTable::build_maps(mapping::BuildMapOption options) {
        if (options & mapping::BuildMapOption::BUILD_MAP_SKIP_IF_UNCHANGED) {
            if (original_id_count() == mapped_id_count()) {
                return;
            }
        }

        auto map_to = [&](auto& map, const auto& vec, ebm::AliasHint hint) {
            for (const auto& item : vec) {
                map[get_id(item.id)] = &item;
                if (!(options & mapping::BuildMapOption::BUILD_MAP_USE_INVERSE_REF)) {
                    continue;
                }
                item.body.visit([&](auto&& visitor, const char* name, auto&& val, std::optional<size_t> index = std::nullopt) -> void {
                    if constexpr (AnyRef<decltype(val)>) {
                        if (!is_nil(val)) {
                            inverse_refs_[get_id(val)].push_back(InverseRef{
                                .name = name,
                                .index = index,
                                .ref = to_any_ref(item.id),
                                .hint = hint,
                            });
                        }
                    }
                    else if constexpr (is_container<decltype(val)>) {
                        for (size_t i = 0; i < val.container.size(); ++i) {
                            visitor(visitor, name, val.container[i], i);
                        }
                    }
                    else
                        VISITOR_RECURSE(visitor, name, val)
                });
            }
        };
        map_to(identifier_map_, module_.identifiers, ebm::AliasHint::IDENTIFIER);
        map_to(string_literal_map_, module_.strings, ebm::AliasHint::STRING);
        map_to(type_map_, module_.types, ebm::AliasHint::TYPE);
        map_to(statement_map_, module_.statements, ebm::AliasHint::STATEMENT);
        map_to(expression_map_, module_.expressions, ebm::AliasHint::EXPRESSION);

        auto map_alias = [&](auto& map, const auto& alias) {
            map[get_id(alias.from)] = map[get_id(alias.to)];
            inverse_refs_[get_id(alias.to)].push_back(InverseRef{
                .name = to_string(alias.hint),
                .ref = to_any_ref(alias.from),
                .hint = ebm::AliasHint::ALIAS,
            });
        };

        for (const auto& alias : module_.aliases) {
            switch (alias.hint) {
                case ebm::AliasHint::IDENTIFIER:
                    map_alias(identifier_map_, alias);
                    break;
                case ebm::AliasHint::STRING:
                    map_alias(string_literal_map_, alias);
                    break;
                case ebm::AliasHint::TYPE:
                    map_alias(type_map_, alias);
                    break;
                case ebm::AliasHint::EXPRESSION:
                    map_alias(expression_map_, alias);
                    break;
                case ebm::AliasHint::STATEMENT:
                    map_alias(statement_map_, alias);
                    break;
                case ebm::AliasHint::ALIAS:
                    // ALIAS hint is not used for mapping, it's just a marker
                    break;
            }
        }
        if (options & mapping::BuildMapOption::BUILD_MAP_USE_DEBUG_LOC) {
            for (const auto& debug_loc : module_.locs) {
                debug_loc_map_[get_id(debug_loc.ident)] = &debug_loc;
            }
        }
    }

    // --- Helper functions to get objects from references ---
    const ebm::Identifier* MappingTable::get_identifier(const ebm::IdentifierRef& ref) const {
        auto it = identifier_map_.find(get_id(ref));
        return (it != identifier_map_.end()) ? it->second : nullptr;
    }

    const ebm::StringLiteral* MappingTable::get_string_literal(const ebm::StringRef& ref) const {
        auto it = string_literal_map_.find(get_id(ref));
        return (it != string_literal_map_.end()) ? it->second : nullptr;
    }

    const ebm::Type* MappingTable::get_type(const ebm::TypeRef& ref) const {
        auto it = type_map_.find(get_id(ref));
        return (it != type_map_.end()) ? it->second : nullptr;
    }

    const ebm::Statement* MappingTable::get_statement(const ebm::StatementRef& ref) const {
        auto it = statement_map_.find(get_id(ref));
        return (it != statement_map_.end()) ? it->second : nullptr;
    }

    const ebm::Statement* MappingTable::get_statement(const ebm::WeakStatementRef& ref) const {
        return get_statement(from_weak(ref));
    }

    const ebm::Expression* MappingTable::get_expression(const ebm::ExpressionRef& ref) const {
        auto it = expression_map_.find(get_id(ref));
        return (it != expression_map_.end()) ? it->second : nullptr;
    }

    ObjectVariant MappingTable::get_object(const ebm::AnyRef& ref) const {
        if (auto i = get_identifier(ebm::IdentifierRef{ref.id})) {
            return i;
        }
        if (auto s = get_string_literal(ebm::StringRef{ref.id})) {
            return s;
        }
        if (auto t = get_type(ebm::TypeRef{ref.id})) {
            return t;
        }
        if (auto s = get_statement(ebm::StatementRef{ref.id})) {
            return s;
        }
        if (auto e = get_expression(ebm::ExpressionRef{ref.id})) {
            return e;
        }
        return std::monostate{};
    }

    ObjectVariant MappingTable::get_object(const ebm::StatementRef& ref) const {
        if (auto t = get_statement(ref)) {
            return t;
        }
        return std::monostate{};
    }

    ObjectVariant MappingTable::get_object(const ebm::ExpressionRef& ref) const {
        if (auto e = get_expression(ref)) {
            return e;
        }
        return std::monostate{};
    }
    ObjectVariant MappingTable::get_object(const ebm::TypeRef& ref) const {
        if (auto t = get_type(ref)) {
            return t;
        }
        return std::monostate{};
    }
    ObjectVariant MappingTable::get_object(const ebm::IdentifierRef& ref) const {
        if (auto i = get_identifier(ref)) {
            return i;
        }
        return std::monostate{};
    }
    ObjectVariant MappingTable::get_object(const ebm::StringRef& ref) const {
        if (auto s = get_string_literal(ref)) {
            return s;
        }
        return std::monostate{};
    }

    const std::vector<InverseRef>* MappingTable::get_inverse_ref(const ebm::AnyRef& ref) const {
        auto it = inverse_refs_.find(get_id(ref));
        if (it != inverse_refs_.end()) {
            return &it->second;
        }
        return nullptr;
    }

    const ebm::Statement* MappingTable::get_entry_point() const {
        return get_statement(ebm::StatementRef{module_.max_id.id});
    }

    const ebm::Identifier* MappingTable::get_identifier(const ebm::StatementRef& ref) const {
        auto stmt = get_statement(ref);
        if (!stmt) {
            return nullptr;
        }
        ebm::IdentifierRef ident;
        stmt->body.visit([&](auto&& visitor, std::string_view name, auto&& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, ebm::IdentifierRef>) {
                // if (name == "name") {
                ident = value;
                //}
            }
            else
                VISITOR_RECURSE(visitor, name, value)
        });
        return get_identifier(ident);
    }

    const ebm::Identifier* MappingTable::get_identifier(const ebm::WeakStatementRef& ref) const {
        return get_identifier(ref.id);
    }

    std::string_view MappingTable::get_default_prefix(ebm::StatementRef ref) const {
        if (auto stmt = get_statement(ref)) {
            return get_default_prefix(stmt->body.kind);
        }
        return "tmp";
    }

    std::string MappingTable::get_associated_identifier(const ebm::StatementRef& ref, std::string_view prefix) const {
        if (auto it = statement_identifier_direct_map_.find(get_id(ref)); it != statement_identifier_direct_map_.end()) {
            return it->second;
        }
        if (const ebm::Identifier* id = get_identifier(ref)) {
            std::string name = name_letters(id->body.data);
            if (identifier_modifier) {
                identifier_modifier(ref, name);
            }
            return name;
        }
        if (prefix.empty()) {
            prefix = get_default_prefix(ref);
        }
        if (auto place = location_name(get_id(ref))) {
            auto name = name_letters(*place);
            if (location_name_style_) {
                return location_name_style_(prefix, name);
            }
            return prefix.starts_with("_") ? "_" + name : name;
        }
        return std::format("{}{}", prefix, get_id(ref));
    }

    std::string MappingTable::get_associated_identifier(const ebm::WeakStatementRef& ref, std::string_view prefix) const {
        return get_associated_identifier(ref.id, prefix);
    }

    expected<std::string> MappingTable::get_associated_identifier(const ebm::ExpressionRef& ref, std::string_view prefix) const {
        auto expr = get_expression(ref);
        if (!expr) {
            return unexpect_error("Invalid expression reference: {}", get_id(ref));
        }
        if (auto id = expr->body.id()) {
            return get_associated_identifier(*id, prefix);
        }
        return unexpect_error("Expression does not have an associated identifier: {}", get_id(ref));
    }

    expected<std::string> MappingTable::get_associated_identifier(const ebm::TypeRef& ref, std::string_view prefix) const {
        auto type = get_type(ref);
        if (!type) {
            return unexpect_error("Invalid type reference: {}", get_id(ref));
        }
        if (auto id = type->body.id()) {
            return get_associated_identifier(*id, prefix);
        }
        return unexpect_error("Type does not have an associated identifier: {}", get_id(ref));
    }

    const ebm::Identifier* MappingTable::get_identifier(const ebm::ExpressionRef& ref) const {
        if (auto expr = get_expression(ref); expr && expr->body.id()) {
            return get_identifier(*expr->body.id());
        }
        return nullptr;
    }

    const ebm::Identifier* MappingTable::get_identifier(const ebm::TypeRef& ref) const {
        if (auto type = get_type(ref); type && type->body.id()) {
            return get_identifier(*type->body.id());
        }
        return nullptr;
    }

    const ebm::Identifier* MappingTable::get_identifier(const ebm::AnyRef& ref) const {
        auto obj = get_object(ref);
        return std::visit(
            [&](auto&& obj) -> const ebm::Identifier* {
                using T = std::decay_t<decltype(obj)>;
                if constexpr (std::is_same_v<T, const ebm::Identifier*>) {
                    return obj;
                }
                else if constexpr (std::is_same_v<T, const ebm::Type*>) {
                    if (obj->body.id()) {
                        return get_identifier(*obj->body.id());
                    }
                }
                else if constexpr (std::is_same_v<T, const ebm::Statement*>) {
                    return get_identifier(ebm::StatementRef{obj->id.id});
                }
                else if constexpr (std::is_same_v<T, const ebm::Expression*>) {
                    if (obj->body.id()) {
                        return get_identifier(*obj->body.id());
                    }
                }
                return nullptr;
            },
            obj);
    }

    size_t MappingTable::original_id_count() const {
        return module_.identifiers.size() +
               module_.strings.size() +
               module_.types.size() +
               module_.statements.size() +
               module_.expressions.size() +
               module_.aliases.size();
    }

    size_t MappingTable::mapped_id_count() const {
        return identifier_map_.size() +
               string_literal_map_.size() +
               type_map_.size() +
               statement_map_.size() +
               expression_map_.size();
    }

    bool MappingTable::valid() const {
        return original_id_count() == mapped_id_count();
    }

    const ebm::Loc* MappingTable::get_debug_loc(const ebm::AnyRef& ref) const {
        auto it = debug_loc_map_.find(get_id(ref));
        if (it != debug_loc_map_.end()) {
            return it->second;
        }
        return nullptr;
    }

    void MappingTable::directly_map_statement_identifier(ebm::StatementRef ref, std::string&& name) {
        statement_identifier_direct_map_[get_id(ref)] = std::move(name);
    }

    void MappingTable::remove_directly_mapped_statement_identifier(ebm::StatementRef ref) {
        statement_identifier_direct_map_.erase(get_id(ref));
    }

}  // namespace ebmgen

namespace ebmgen {
    namespace {
        // [A-Za-z0-9_] and the letters that are not ASCII (the name of a format of the .bgn, written as
        // it is: each language writes the letters that it does not take as u<hex>, ADR 0044), no `__`,
        // no `_` at either end (a C or C++ name with `__`, or with `_` and an upper case letter at the
        // start, is reserved)
        std::string clean_name_part(std::string_view in) {
            std::string out;
            for (char c : in) {
                const auto u = static_cast<unsigned char>(c);
                const bool ok = u >= 0x80 || std::isalnum(u) || c == '_';
                const char put = ok ? c : '_';
                if (put == '_' && (out.empty() || out.back() == '_')) {
                    continue;
                }
                out.push_back(put);
            }
            while (!out.empty() && out.back() == '_') {
                out.pop_back();
            }
            return out;
        }

        std::string join_name(std::string_view a, std::string_view b) {
            if (a.empty()) {
                return std::string(b);
            }
            if (b.empty()) {
                return std::string(a);
            }
            return std::string(a) + "_" + std::string(b);
        }

        // a value written in a name is cut off at this length; a longer one names the case by its place
        constexpr size_t max_value_length = 24;
    }  // namespace

    void MappingTable::enable_location_names(std::function<std::string(std::string_view, std::string_view)> style, bool style_unions) {
        location_name_style_ = std::move(style);
        style_union_names_ = style_unions && location_name_style_;
        location_names_enabled_ = true;
        build_location_names();
    }

    const std::string* MappingTable::location_name(std::uint64_t id) const {
        if (!location_names_enabled_) {
            return nullptr;
        }
        auto found = location_names_.find(id);
        return found == location_names_.end() ? nullptr : &found->second;
    }

    std::string MappingTable::name_letters(std::string_view name) const {
        if (std::ranges::all_of(name, [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
            return std::string(name);
        }
        if (name_letters_) {
            return name_letters_(name);
        }
        // the default: every letter that is not ASCII is u<hex> (the code point of its UTF-8)
        std::string result;
        for (size_t i = 0; i < name.size();) {
            const auto first = static_cast<unsigned char>(name[i]);
            if (first < 0x80) {
                result += name[i++];
                continue;
            }
            const size_t size = std::min(first < 0xe0 ? size_t(2) : first < 0xf0 ? size_t(3) : size_t(4), name.size() - i);
            std::uint32_t code = first & (0xffu >> (size + 1));
            for (size_t k = 1; k < size; k++) {
                code = code << 6 | (static_cast<unsigned char>(name[i + k]) & 0x3fu);
            }
            result += std::format("u{:x}", code);
            i += size;
        }
        return result;
    }

    std::string MappingTable::variant_name(ebm::TypeRef type, std::string_view prefix) const {
        if (auto place = location_name(get_id(type))) {
            auto name = name_letters(*place);
            return style_union_names_ ? location_name_style_(prefix, name) : name;
        }
        return std::format("{}{}", prefix, get_id(type));
    }

    ebm::StatementRef MappingTable::runtime_state_struct() const {
        for (auto& stmt : module_.statements) {
            auto decl = stmt.body.struct_decl();
            if (!decl) {
                continue;
            }
            auto ident = get_identifier(decl->name);
            if (ident && ident->body.data == "RuntimeState") {
                return stmt.id;
            }
        }
        return {};
    }

    void MappingTable::build_location_names() {
        location_names_.clear();
        location_order_.clear();
        unnamed_fields_.clear();
        // the names of the module, compared without case (a language like PHP does not tell the case
        // of a class name): a made name that is one of them gets _2, _3, ...
        std::unordered_set<std::string> used;
        auto lower = [](std::string_view s) {
            std::string out(s);
            for (auto& c : out) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return out;
        };
        for (auto& ident : module_.identifiers) {
            used.insert(lower(ident.body.data));
        }
        auto make_unique = [&](std::string base) {
            auto name = base;
            for (size_t n = 2; used.contains(lower(name)); n++) {
                name = std::format("{}_{}", base, n);
            }
            used.insert(lower(name));
            return name;
        };
        auto ident_of = [&](ebm::WeakStatementRef ref) -> std::string {
            if (auto id = get_identifier(ref)) {
                return clean_name_part(id->body.data);
            }
            return {};
        };
        // the name of the field (or the path of fields) an expression reads: `kind`, `header_type`
        std::function<std::string(ebm::ExpressionRef)> field_path = [&](ebm::ExpressionRef ref) -> std::string {
            auto expr = get_expression(ref);
            if (!expr) {
                return {};
            }
            auto& b = expr->body;
            switch (b.kind) {
                case ebm::ExpressionKind::IDENTIFIER: {
                    auto stmt = get_statement(*b.id());
                    if (stmt && (stmt->body.field_decl() || stmt->body.property_decl() || stmt->body.var_decl() || stmt->body.param_decl())) {
                        return ident_of(*b.id());
                    }
                    return {};
                }
                case ebm::ExpressionKind::MEMBER_ACCESS: {
                    auto base = get_expression(*b.base());
                    auto member = field_path(*b.member());
                    if (member.empty()) {
                        return {};
                    }
                    if (base && base->body.kind == ebm::ExpressionKind::SELF) {
                        return member;
                    }
                    auto base_path = field_path(*b.base());
                    if (base_path.empty()) {
                        return member;
                    }
                    return join_name(base_path, member);
                }
                case ebm::ExpressionKind::TYPE_CAST:
                    return field_path(b.type_cast_desc()->source_expr);
                default:
                    return {};
            }
        };
        // the first field a condition reads
        std::function<std::string(ebm::ExpressionRef)> first_field = [&](ebm::ExpressionRef ref) -> std::string {
            if (auto path = field_path(ref); !path.empty()) {
                return path;
            }
            auto expr = get_expression(ref);
            if (!expr) {
                return {};
            }
            auto& b = expr->body;
            if (b.kind == ebm::ExpressionKind::ENUM_MEMBER) {
                return {};
            }
            std::string found;
            auto look = [&](auto&& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    if (found.empty() && !is_nil(val)) {
                        found = first_field(val);
                    }
                }
                else if constexpr (std::is_same_v<T, ebm::Expressions>) {
                    for (auto& e : val.container) {
                        if (found.empty()) {
                            found = first_field(e);
                        }
                    }
                }
            };
            b.visit([&](auto&& visitor, const char* name, auto&& val, std::optional<size_t> index = std::nullopt) -> void {
                // a member of a union of the body comes as a pointer, null when it is not the current one
                if constexpr (std::is_pointer_v<std::decay_t<decltype(val)>>) {
                    if (val) {
                        look(*val);
                    }
                }
                else {
                    look(val);
                }
            });
            return found;
        };
        // a value as a part of a name: 1, m1 (-1), SETTINGS (an enum member), true
        std::function<std::optional<std::string>(ebm::ExpressionRef)> value_part = [&](ebm::ExpressionRef ref) -> std::optional<std::string> {
            auto expr = get_expression(ref);
            if (!expr) {
                return std::nullopt;
            }
            auto& b = expr->body;
            std::string out;
            switch (b.kind) {
                case ebm::ExpressionKind::LITERAL_INT:
                    out = std::to_string(b.int_value()->value());
                    break;
                case ebm::ExpressionKind::LITERAL_INT64: {
                    auto v = static_cast<std::int64_t>(*b.int64_value());
                    out = v < 0 ? "m" + std::to_string(0 - static_cast<std::uint64_t>(v)) : std::to_string(v);
                    break;
                }
                case ebm::ExpressionKind::LITERAL_BOOL:
                    out = *b.bool_value() ? "true" : "false";
                    break;
                case ebm::ExpressionKind::LITERAL_CHAR:
                    out = std::to_string(b.char_value()->value());
                    break;
                case ebm::ExpressionKind::LITERAL_STRING: {
                    auto str = get_string_literal(*b.string_value());
                    if (!str) {
                        return std::nullopt;
                    }
                    for (char c : str->body.data) {
                        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
                            return std::nullopt;
                        }
                    }
                    out = clean_name_part(str->body.data);
                    break;
                }
                case ebm::ExpressionKind::ENUM_MEMBER: {
                    auto member = get_expression(*b.member());
                    if (!member || !member->body.id()) {
                        return std::nullopt;
                    }
                    out = ident_of(*member->body.id());
                    break;
                }
                case ebm::ExpressionKind::UNARY_OP: {
                    if (*b.uop() != ebm::UnaryOp::minus_sign) {
                        return std::nullopt;
                    }
                    auto inner = value_part(*b.operand());
                    if (!inner) {
                        return std::nullopt;
                    }
                    out = "m" + *inner;
                    break;
                }
                case ebm::ExpressionKind::TYPE_CAST:
                    return value_part(b.type_cast_desc()->source_expr);
                default:
                    return std::nullopt;
            }
            if (out.empty() || out.size() > max_value_length) {
                return std::nullopt;
            }
            return out;
        };
        // the part of one value of a match: 1, 2_4 (2..4), 2_up (2..), to_4 (..4)
        auto match_value_part = [&](ebm::ExpressionRef ref) -> std::optional<std::string> {
            auto expr = get_expression(ref);
            if (expr && expr->body.kind == ebm::ExpressionKind::RANGE) {
                auto start = *expr->body.start();
                auto end = *expr->body.end();
                std::optional<std::string> a, z;
                if (!is_nil(start) && !(a = value_part(start))) {
                    return std::nullopt;
                }
                if (!is_nil(end) && !(z = value_part(end))) {
                    return std::nullopt;
                }
                if (a && z) {
                    return *a + "_" + *z;
                }
                if (a) {
                    return *a + "_up";
                }
                if (z) {
                    return "to_" + *z;
                }
                return std::nullopt;
            }
            return value_part(ref);
        };
        auto is_wildcard = [&](ebm::ExpressionRef ref) {
            auto expr = get_expression(ref);
            return expr && expr->body.kind == ebm::ExpressionKind::RANGE && is_nil(*expr->body.start()) && is_nil(*expr->body.end());
        };
        // the place of the case `index` of the match of a union: kind_1, x_else, flags_case2
        auto case_place = [&](const ebm::MatchStatement& match, size_t index) -> std::string {
            auto branch_cond = [&](size_t i) -> ebm::ExpressionRef {
                auto branch = get_statement(match.branches.container[i]);
                if (!branch || !branch->body.match_branch()) {
                    return {};
                }
                return branch->body.match_branch()->condition.cond;
            };
            const auto cond = branch_cond(index);
            const auto numbered = std::format("case{}", index + 1);
            if (!is_nil(match.target)) {
                auto target = field_path(match.target);
                if (target.empty()) {
                    target = first_field(match.target);
                }
                if (is_wildcard(cond)) {
                    return join_name(target, "else");
                }
                auto expr = get_expression(cond);
                if (expr && expr->body.kind == ebm::ExpressionKind::OR_COND) {
                    std::string joined;
                    for (auto& e : expr->body.or_cond()->container) {
                        auto part = match_value_part(e);
                        if (!part) {
                            return join_name(target, numbered);
                        }
                        joined = joined.empty() ? *part : joined + "_or_" + *part;
                    }
                    return join_name(target, joined);
                }
                if (auto part = match_value_part(cond)) {
                    return join_name(target, *part);
                }
                return join_name(target, numbered);
            }
            // a chain of if / elif / else
            if (is_wildcard(cond)) {
                auto first = match.branches.container.empty() ? std::string{} : first_field(branch_cond(0));
                return join_name(first, "else");
            }
            auto expr = get_expression(cond);
            if (expr && expr->body.kind == ebm::ExpressionKind::BINARY_OP && *expr->body.bop() == ebm::BinaryOp::equal) {
                auto l = *expr->body.left();
                auto r = *expr->body.right();
                for (auto [f, v] : {std::pair{l, r}, std::pair{r, l}}) {
                    auto path = field_path(f);
                    if (path.empty()) {
                        continue;
                    }
                    if (auto part = value_part(v)) {
                        return join_name(path, *part);
                    }
                }
            }
            return join_name(first_field(cond), numbered);
        };
        std::unordered_set<std::uint64_t> visited;
        // the formats written at the top of the file and of its imports
        std::unordered_set<std::uint64_t> top_level;
        std::function<void(ebm::StatementRef)> collect_top_level = [&](ebm::StatementRef ref) {
            auto program = get_statement(ref);
            if (!program || !program->body.block()) {
                return;
            }
            for (auto& s : program->body.block()->container) {
                auto stmt = get_statement(s);
                if (!stmt) {
                    continue;
                }
                if (stmt->body.struct_decl()) {
                    top_level.insert(get_id(s));
                }
                else if (auto imp = stmt->body.import_decl()) {
                    collect_top_level(imp->program);
                }
            }
        };
        if (auto entry = get_entry_point()) {
            collect_top_level(entry->id);
        }
        std::function<void(ebm::StatementRef, const std::string&)> walk_struct;
        auto walk_union = [&](ebm::TypeRef union_ref, const std::string& owner) {
            if (!visited.insert(get_id(union_ref)).second) {
                return;
            }
            auto type = get_type(union_ref);
            if (!type || !type->body.struct_union_desc()) {
                return;
            }
            auto& desc = *type->body.struct_union_desc();
            auto match_stmt = get_statement(desc.lowered_match_statement.id);
            auto match = match_stmt ? match_stmt->body.match_statement() : nullptr;
            auto& members = desc.variant_desc.members.container;
            if (!match || match->branches.container.size() != members.size()) {
                // the cases are not known one by one (no match statement to read the conditions
                // from): <Format>_union and <Format>_union_case<k>, k the place of the case
                auto union_name = make_unique(join_name(owner, "union"));
                location_names_[get_id(union_ref)] = union_name;
                location_order_[get_id(union_ref)] = location_order_.size();
                std::vector<std::pair<ebm::StatementRef, std::string>> cases;
                for (size_t i = 0; i < members.size(); i++) {
                    auto case_type = get_type(members[i]);
                    if (!case_type || !case_type->body.id()) {
                        continue;
                    }
                    auto case_struct = from_weak(*case_type->body.id());
                    if (get_identifier(case_struct)) {
                        continue;
                    }
                    auto name = make_unique(join_name(union_name, std::format("case{}", i + 1)));
                    location_names_[get_id(case_struct)] = name;
                    location_order_[get_id(case_struct)] = location_order_.size();
                    cases.emplace_back(case_struct, name);
                }
                for (auto& [s, name] : cases) {
                    walk_struct(s, name);
                }
                return;
            }
            std::string union_place;
            if (!is_nil(match->target)) {
                union_place = field_path(match->target);
                if (union_place.empty()) {
                    union_place = first_field(match->target);
                }
            }
            else if (!match->branches.container.empty()) {
                if (auto branch = get_statement(match->branches.container[0]); branch && branch->body.match_branch()) {
                    union_place = first_field(branch->body.match_branch()->condition.cond);
                }
            }
            location_names_[get_id(union_ref)] = make_unique(join_name(owner, union_place.empty() ? "union" : union_place));
            location_order_[get_id(union_ref)] = location_order_.size();
            std::vector<std::pair<ebm::StatementRef, std::string>> cases;
            for (size_t i = 0; i < members.size(); i++) {
                auto case_type = get_type(members[i]);
                if (!case_type || !case_type->body.id()) {
                    continue;
                }
                auto case_struct = from_weak(*case_type->body.id());
                if (get_identifier(case_struct)) {
                    continue;  // named by the .bgn
                }
                auto name = make_unique(join_name(owner, case_place(*match, i)));
                location_names_[get_id(case_struct)] = name;
                location_order_[get_id(case_struct)] = location_order_.size();
                cases.emplace_back(case_struct, name);
            }
            for (auto& [s, name] : cases) {
                walk_struct(s, name);
            }
        };
        walk_struct = [&](ebm::StatementRef ref, const std::string& owner) {
            if (!visited.insert(get_id(ref)).second) {
                return;
            }
            auto stmt = get_statement(ref);
            if (!stmt || !stmt->body.struct_decl()) {
                return;
            }
            // a field of a bit group (a composite field) is in the fields of that group
            std::function<void(const ebm::Block&)> walk_fields = [&](const ebm::Block& fields) {
                for (auto& f : fields.container) {
                    auto field = get_statement(f);
                    if (!field) {
                        continue;
                    }
                    if (auto composite = field->body.composite_field_decl()) {
                        walk_fields(composite->fields);
                        continue;
                    }
                    if (!field->body.field_decl()) {
                        continue;
                    }
                    auto field_type = get_type(field->body.field_decl()->field_type);
                    if (field_type && field_type->body.struct_union_desc()) {
                        walk_union(field->body.field_decl()->field_type, owner);
                        continue;
                    }
                    // the element of an array
                    for (size_t depth = 0; field_type && depth < 16; depth++) {
                        auto element = field_type->body.element_type();
                        if (!element) {
                            break;
                        }
                        field_type = get_type(*element);
                    }
                    auto inner = field_type && field_type->body.kind == ebm::TypeKind::STRUCT ? field_type->body.id() : nullptr;
                    if (!inner) {
                        continue;
                    }
                    auto inner_ref = from_weak(*inner);
                    auto inner_stmt = get_statement(inner_ref);
                    auto inner_decl = inner_stmt ? inner_stmt->body.struct_decl() : nullptr;
                    if (!inner_decl || inner_decl->related_variant()) {
                        continue;
                    }
                    if (get_identifier(inner_ref)) {
                        // a format written inside another (`items :[n]format Item:`) is walked
                        // under its own name; one of the file is walked in the order of the file
                        if (!top_level.contains(get_id(inner_ref))) {
                            walk_struct(inner_ref, ident_of(to_weak(inner_ref)));
                        }
                    }
                    else if (!location_names_.contains(get_id(inner_ref))) {
                        // a format without a name (`inline :format:`) is named after its field
                        auto field_name = ident_of(to_weak(f));
                        auto name = make_unique(join_name(owner, field_name.empty() ? "format" : field_name));
                        location_names_[get_id(inner_ref)] = name;
                        location_order_[get_id(inner_ref)] = location_order_.size();
                        walk_struct(inner_ref, name);
                    }
                }
            };
            walk_fields(stmt->body.struct_decl()->fields);
        };
        // the formats in the order of the .bgn: those of the file, then those of its imports
        std::function<void(ebm::StatementRef)> walk_program = [&](ebm::StatementRef ref) {
            auto program = get_statement(ref);
            if (!program || !program->body.block()) {
                return;
            }
            std::vector<ebm::StatementRef> imports;
            for (auto& s : program->body.block()->container) {
                auto stmt = get_statement(s);
                if (!stmt) {
                    continue;
                }
                if (auto decl = stmt->body.struct_decl(); decl && !is_nil(decl->name)) {
                    walk_struct(s, ident_of(to_weak(s)));
                }
                else if (auto imp = stmt->body.import_decl()) {
                    imports.push_back(imp->program);
                }
            }
            for (auto& imp : imports) {
                walk_program(imp);
            }
        };
        if (auto entry = get_entry_point()) {
            walk_program(entry->id);
        }
        // a field without a name (`:"GIF89a"`, `:u3` in a bit group) is unnamed<k>, the k-th such
        // field of its format (its getter and setter too); the storage of a bit group is
        // bits_<first field>_<last field>. The holder of a union keeps its name (decision 3).
        // These names are of the format only, so they are not made unique in the file.
        for (auto& stmt : module_.statements) {
            auto decl = stmt.body.struct_decl();
            if (!decl) {
                continue;
            }
            std::unordered_set<std::string> names;
            std::vector<ebm::StatementRef> fields;
            std::function<void(const ebm::Block&)> flatten = [&](const ebm::Block& block) {
                for (auto& f : block.container) {
                    auto field = get_statement(f);
                    if (!field) {
                        continue;
                    }
                    if (auto composite = field->body.composite_field_decl()) {
                        fields.push_back(f);
                        unnamed_fields_.push_back(f);
                        flatten(composite->fields);
                        continue;
                    }
                    fields.push_back(f);
                    if (auto id = get_identifier(f)) {
                        names.insert(lower(id->body.data));
                    }
                    else if (field->body.field_decl()) {
                        unnamed_fields_.push_back(f);
                    }
                }
            };
            flatten(decl->fields);
            auto unique_in_format = [&](std::string name) {
                while (names.contains(lower(name))) {
                    name += "_";
                }
                names.insert(lower(name));
                return name;
            };
            size_t k = 0;
            for (auto& f : fields) {
                auto field = get_statement(f);
                auto fd = field ? field->body.field_decl() : nullptr;
                if (!fd || get_identifier(f) || location_names_.contains(get_id(f))) {
                    continue;
                }
                auto type = get_type(fd->field_type);
                if (type && (type->body.kind == ebm::TypeKind::STRUCT_UNION || type->body.kind == ebm::TypeKind::VARIANT)) {
                    // the holder of a union keeps its name; its getter and setter (a holder in a
                    // bit group) are named after the union
                    if (auto union_name = location_names_.find(get_id(fd->field_type)); union_name != location_names_.end()) {
                        for (auto fn : {fd->composite_getter(), fd->composite_setter()}) {
                            if (fn && !is_nil(fn->id) && !get_identifier(fn->id)) {
                                location_names_[get_id(fn->id)] = union_name->second;
                            }
                        }
                    }
                    continue;
                }
                auto name = unique_in_format(std::format("unnamed{}", ++k));
                location_names_[get_id(f)] = name;
                for (auto fn : {fd->composite_getter(), fd->composite_setter()}) {
                    if (fn && !is_nil(fn->id) && !get_identifier(fn->id)) {
                        location_names_[get_id(fn->id)] = name;
                    }
                }
            }
            for (auto& f : fields) {
                auto field = get_statement(f);
                auto composite = field ? field->body.composite_field_decl() : nullptr;
                if (!composite || location_names_.contains(get_id(f))) {
                    continue;
                }
                std::vector<std::string> parts;
                for (auto& inner : composite->fields.container) {
                    if (auto id = get_identifier(inner)) {
                        parts.push_back(clean_name_part(id->body.data));
                    }
                    else if (auto found = location_names_.find(get_id(inner)); found != location_names_.end()) {
                        parts.push_back(found->second);
                    }
                }
                if (parts.empty()) {
                    continue;
                }
                auto name = "bits_" + parts.front() + (parts.size() > 1 ? "_" + parts.back() : std::string());
                location_names_[get_id(f)] = unique_in_format(name);
            }
        }
        // the struct that is the type of an imported file where it is used (`utf8.is_utf8(x)`):
        // <import>_module
        for (auto& expr : module_.expressions) {
            if (expr.body.kind != ebm::ExpressionKind::IDENTIFIER || !expr.body.id()) {
                continue;
            }
            auto target = get_statement(from_weak(*expr.body.id()));
            if (!target || target->body.kind != ebm::StatementKind::IMPORT_MODULE) {
                continue;
            }
            auto type = get_type(expr.body.type);
            auto struct_ref = type && type->body.kind == ebm::TypeKind::STRUCT ? type->body.id() : nullptr;
            if (!struct_ref || get_identifier(from_weak(*struct_ref)) || location_names_.contains(get_id(from_weak(*struct_ref)))) {
                continue;
            }
            auto import_name = ident_of(*expr.body.id());
            location_names_[get_id(from_weak(*struct_ref))] = make_unique(join_name(import_name.empty() ? "import" : import_name, "module"));
            location_order_[get_id(from_weak(*struct_ref))] = location_order_.size();
        }
        // the type of a member that has another type in each case of a union (a property):
        // <Format>_<member>_value
        for (auto& stmt : module_.statements) {
            auto prop = stmt.body.property_decl();
            if (!prop) {
                continue;
            }
            auto type = get_type(prop->property_type);
            if (!type || type->body.kind != ebm::TypeKind::VARIANT || location_names_.contains(get_id(prop->property_type))) {
                continue;
            }
            auto format = ident_of(prop->parent_format);
            auto member = ident_of(to_weak(stmt.id));
            if (format.empty() || member.empty()) {
                continue;
            }
            location_names_[get_id(prop->property_type)] = make_unique(join_name(format, member + "_value"));
            location_order_[get_id(prop->property_type)] = location_order_.size();
        }
        // the RuntimeState: <first format of the file>RuntimeState, or of its first import
        // when the file has no format of its own
        if (auto runtime = runtime_state_struct(); !is_nil(runtime)) {
            std::function<std::string(ebm::StatementRef)> first_format = [&](ebm::StatementRef ref) -> std::string {
                auto program = get_statement(ref);
                if (!program || !program->body.block()) {
                    return {};
                }
                std::vector<ebm::StatementRef> imports;
                for (auto& s : program->body.block()->container) {
                    auto stmt = get_statement(s);
                    if (!stmt) {
                        continue;
                    }
                    if (auto decl = stmt->body.struct_decl(); decl && !is_nil(decl->name) && get_id(s) != get_id(runtime)) {
                        return ident_of(to_weak(s));
                    }
                    if (auto imp = stmt->body.import_decl()) {
                        imports.push_back(imp->program);
                    }
                }
                for (auto& imp : imports) {
                    if (auto name = first_format(imp); !name.empty()) {
                        return name;
                    }
                }
                return {};
            };
            auto entry = get_entry_point();
            auto first = entry ? first_format(entry->id) : std::string{};
            used.erase(lower("RuntimeState"));
            auto name = make_unique(first + "RuntimeState");
            location_names_[get_id(runtime)] = name;
            statement_identifier_direct_map_[get_id(runtime)] = name;
        }
    }
}  // namespace ebmgen
