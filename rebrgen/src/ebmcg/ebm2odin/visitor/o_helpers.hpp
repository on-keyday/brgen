/*license*/
#pragma once
#include "../codegen.hpp"
#include <unordered_set>

namespace CODEGEN_NAMESPACE {

    // The keywords of Odin (core:odin/tokenizer/token.odin)
    inline const std::unordered_set<std::string>& o_keywords() {
        static const std::unordered_set<std::string> words = {
            "import", "foreign", "package", "typeid", "when", "where", "if", "else", "for", "switch", "in", "not_in",
            "do", "case", "break", "continue", "fallthrough", "defer", "return", "proc", "struct", "union", "enum",
            "bit_set", "bit_field", "map", "dynamic", "auto_cast", "cast", "transmute", "distinct", "using", "context",
            "or_else", "or_return", "or_break", "or_continue", "asm", "inline", "no_inline", "matrix",
            "const", "volatile", "macro", "typedef", "static", "extern"};
        return words;
    }

    // The names that the generated code uses for its own: a type, a function or a variable of the
    // .bgn that has one of them gets `_` after it. A field and a member of an enum can have them
    inline bool o_is_reserved(std::string_view name) {
        static const std::unordered_set<std::string> reserved = {
            // the types and the constants of Odin
            "bool", "b8", "b16", "b32", "b64", "int", "uint", "uintptr", "i8", "i16", "i32", "i64", "i128", "u8", "u16",
            "u32", "u64", "u128", "f16", "f32", "f64", "complex32", "complex64", "complex128", "quaternion64",
            "quaternion128", "quaternion256", "rune", "string", "cstring", "string16", "cstring16", "rawptr", "any", "byte",
            "true", "false", "nil", "Maybe", "ODIN_ENDIAN",
            // its procedures that the generated code calls
            "len", "cap", "append", "make", "new", "delete", "free", "copy", "reserve", "resize", "shrink", "min", "max",
            "raw_data", "size_of",
            // the names of the generated code
            "intrinsics", "Error", "Error_Kind", "Failure", "error_text", "encode", "destroy", "clone", "self", "main", "data", "allocator",
            "v", "err", "out", "size", "buf", "_"};
        return reserved.contains(std::string(name)) || name.starts_with("bgn_") || name.starts_with("Bgn_");
    }

    // A name of Odin for a name of the .bgn
    inline std::string o_fix_name(std::string name, bool member) {
        if (name.empty()) {
            return "x_";
        }
        if (o_keywords().contains(name) || name == "_" || (!member && o_is_reserved(name)) || (member && name.starts_with("bgn_"))) {
            name += "_";
        }
        return name;
    }

    inline bool o_is_codec(ebm::FunctionKind kind) {
        return kind == ebm::FunctionKind::ENCODE || kind == ebm::FunctionKind::DECODE;
    }

    inline void o_set_identifier_modifier(auto&& ctx) {
        auto* module_ = &ctx.module();
        ctx.module().set_identifier_modifier([module_](ebm::StatementRef ref, std::string& name) {
            bool member = false;
            if (auto stmt = module_->get_statement(ref)) {
                // a function of a format has the format in its name (o_function_name)
                if (auto fd = stmt->body.func_decl(); fd && (o_is_codec(fd->kind) || !is_nil(fd->parent_format))) {
                    return;
                }
                auto field = stmt->body.field_decl();
                member = (field && !is_nil(field->parent_struct) && !field->is_state_variable()) || stmt->body.enum_member_decl() ||
                         stmt->body.property_decl();
            }
            name = o_fix_name(std::move(name), member);
        });
    }

    // The Odin integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string o_int_type(std::uint64_t bits, bool is_signed) {
        std::string_view width = bits <= 8 ? "8" : bits <= 16 ? "16" : bits <= 32 ? "32" : "64";
        return std::format("{}{}", is_signed ? "i" : "u", width);
    }

    // A string literal of Odin
    inline std::string o_string_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"') {
                r += '\\';
                r += char(c);
            }
            else if (c >= 0x20 && c != 0x7f) {
                r += char(c);  // the text of the .bgn is UTF-8, as that of Odin
            }
            else {
                r += std::format("\\x{:02x}", c);
            }
        }
        r += "\"";
        return r;
    }

    // --- what can fail (o_finish): the code of a function has marks where the error of a call
    // would be, and they become code when it is known which of the functions can fail

    // `name(args)`, or `name(args) or_return`
    inline std::string o_call_text(std::string_view name, std::string_view args) {
        return std::format("{}({})\x01{}\x02", name, args, name);
    }

    // the whole text is between one pair of parentheses
    inline bool o_is_one_group(std::string_view s) {
        if (!s.starts_with("(") || !s.ends_with(")")) {
            return false;
        }
        size_t level = 0;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '(') {
                level++;
            }
            else if (s[i] == ')' && --level == 0) {
                return i == s.size() - 1;
            }
        }
        return false;
    }

    // --- what an expression that has memory of its own gives: bgn_temp keeps it until the function
    // returns. One that is stored is taken out of it again (o_owned)
    inline constexpr std::string_view o_temp_begin = "(bgn_temp(&bgn_temps, ";
    inline constexpr std::string_view o_temp_end = ") or_return)^";

    inline std::string o_temp(std::string_view v) {
        return std::format("{}{}{}", o_temp_begin, v, o_temp_end);
    }

    inline std::optional<std::string> o_untemp(std::string_view s) {
        if (!s.starts_with(o_temp_begin) || !s.ends_with(o_temp_end) || !o_is_one_group(s.substr(0, s.size() - 1))) {
            return std::nullopt;
        }
        // the call is the whole of the group
        auto call = s.substr(std::string_view("(bgn_temp").size());
        call = call.substr(0, call.size() - std::string_view(" or_return)^").size());
        if (!o_is_one_group(call)) {
            return std::nullopt;
        }
        return std::string(s.substr(o_temp_begin.size(), s.size() - o_temp_begin.size() - o_temp_end.size()));
    }

    // Whether a value of the type holds memory: `=` of Odin shares it, and destroy frees it. A value
    // that may not be there (of a getter) is a view of what the format has, which owns nothing
    template <typename Ctx>
    bool o_owns(Ctx& ctx, const ebm::TypeRef& type_ref, std::set<std::uint64_t>& seen) {
        auto type = ctx.get(type_ref);
        if (!type) {
            return false;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::VECTOR:
            case ebm::TypeKind::RECURSIVE_STRUCT:
                return true;
            case ebm::TypeKind::ARRAY: {
                auto elem = type->body.element_type();
                return elem && o_owns(ctx, *elem, seen);
            }
            case ebm::TypeKind::STRUCT: {
                auto id = type->body.id();
                if (!id || !seen.insert(get_id(*id)).second) {
                    return false;
                }
                auto decl = ctx.template get_field<"struct_decl">(from_weak(*id));
                if (!decl) {
                    return false;
                }
                for (auto& f : decl->fields.container) {
                    auto field = ctx.template get_field<"field_decl">(f);
                    if (field && !field->is_state_variable() && !is_whole_input_field(ctx, f) && o_owns(ctx, field->field_type, seen)) {
                        return true;
                    }
                }
                return false;
            }
            case ebm::TypeKind::STRUCT_UNION:
                for (auto& m : type->body.struct_union_desc()->variant_desc.members.container) {
                    if (o_owns(ctx, m, seen)) {
                        return true;
                    }
                }
                return false;
            case ebm::TypeKind::VARIANT: {
                auto desc = type->body.variant_desc();
                if (!desc || !is_nil(desc->common_type)) {
                    return false;
                }
                for (auto& m : desc->members.container) {
                    if (o_owns(ctx, m, seen)) {
                        return true;
                    }
                }
                return false;
            }
            default:
                return false;
        }
    }

    template <typename Ctx>
    bool o_owns(Ctx& ctx, const ebm::TypeRef& type_ref) {
        std::set<std::uint64_t> seen;
        return !is_nil(type_ref) && o_owns(ctx, type_ref, seen);
    }

    // A value of an expression to be stored: with memory of its own, where the type holds memory
    template <typename Ctx>
    std::string o_owned(Ctx& ctx, const ebm::TypeRef& type_ref, std::string value) {
        if (!o_owns(ctx, type_ref) || value == "nil" || value.ends_with("{}") || value.ends_with("{})") || value.starts_with("bgn_move(")) {
            return value;
        }
        if (auto inner = o_untemp(value)) {
            return *inner;
        }
        return std::format("(clone({}) or_return)", value);
    }

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is an i64 or an f64 in an expression
    enum class OValue {
        other,
        integer,
        float32,
        float64,
    };

    struct OTypeInfo {
        OValue value = OValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without the Maybe
    };

    template <typename Ctx>
    expected<OTypeInfo> o_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        OTypeInfo info;
        if (is_nil(type_ref)) {
            return info;
        }
        MAYBE(outer, ctx.get(type_ref));
        ebm::TypeRef inner_ref = type_ref;
        if (outer.body.kind == ebm::TypeKind::OPTIONAL) {
            MAYBE(i, outer.body.inner_type());
            inner_ref = i;
            info.optional = true;
        }
        else if (outer.body.kind == ebm::TypeKind::PTR) {
            // a getter gives the field, or none
            MAYBE(i, outer.body.pointee_type());
            inner_ref = i;
            info.optional = true;
        }
        MAYBE(inner_type, ctx.get(inner_ref));
        if (inner_type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            info.optional = false;  // a pointer: nil is none
        }
        switch (inner_type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = OValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner_type.body.size();
                info.value = size && size->value() == 32 ? OValue::float32 : OValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner_type.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, o_type_info(ctx, desc->common_type));
                    sub.optional = sub.optional || info.optional;
                    return sub;
                }
                break;
            }
            default:
                break;
        }
        MAYBE(kept, ctx.visit(inner_ref));
        info.kept = kept.to_string();
        return info;
    }

    // the text of a type; nothing for none
    template <typename Ctx>
    expected<std::string> o_type_text(Ctx& ctx, const ebm::TypeRef& type_ref) {
        if (is_nil(type_ref)) {
            return std::string();
        }
        MAYBE(t, ctx.visit(type_ref));
        return t.to_string();
    }

    inline std::string o_value_type_of(const OTypeInfo& info) {
        switch (info.value) {
            case OValue::integer:
                return "i64";
            case OValue::float32:
            case OValue::float64:
                return "f64";
            default:
                return info.kept;
        }
    }

    // The type of a value of an expression of the type: a local variable has it
    template <typename Ctx>
    expected<std::string> o_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, o_type_info(ctx, type_ref));
        auto base = o_value_type_of(info);
        return info.optional ? "Maybe(" + base + ")" : base;
    }

    inline bool o_same_as_value(const OTypeInfo& info) {
        return info.value == OValue::other || info.value == OValue::float64 || (info.value == OValue::integer && info.kept == "i64");
    }

    inline std::string o_scalar_to_value(OValue v, std::string_view s) {
        switch (v) {
            case OValue::integer:
                return std::format("i64({})", s);
            case OValue::float32:
                return std::format("f64({})", s);
            default:
                return std::string(s);
        }
    }

    // the integer that the text is, if it is only a literal (`5`, `(-3)`)
    inline std::optional<std::uint64_t> o_literal(std::string_view s) {
        while (o_is_one_group(s)) {
            s = s.substr(1, s.size() - 2);
        }
        const bool negative = s.starts_with("-");
        if (negative) {
            s = s.substr(1);
        }
        if (s.empty() || s.size() > 20 || s.find_first_not_of("0123456789") != std::string_view::npos) {
            return std::nullopt;
        }
        std::uint64_t v = 0;
        for (char c : s) {
            v = v * 10 + std::uint64_t(c - '0');
        }
        return negative ? std::uint64_t(0) - v : v;
    }

    // whether the compiler of Odin knows the value: no name of a variable and no call is in it
    inline bool o_is_constant(std::string_view s) {
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '0' && i + 1 < s.size() && s[i + 1] == 'x') {
                i += 2;
                while (i < s.size() && std::isxdigit((unsigned char)s[i])) {
                    i++;
                }
                if (i >= s.size()) {
                    break;
                }
            }
            if (std::isalpha((unsigned char)s[i]) || s[i] == '_' || (unsigned char)s[i] >= 0x80) {
                return false;
            }
        }
        return true;
    }

    // The value of an integer of an expression kept as an integer of Odin: its low bits. The
    // compiler refuses a constant that does not fit, so its low bits are taken here
    inline std::string o_keep(std::string_view kept_type, std::string_view v) {
        while (o_is_one_group(v)) {
            v = v.substr(1, v.size() - 2);
        }
        if (auto literal = o_literal(v)) {
            static const std::map<std::string, unsigned, std::less<>> widths = {{"8", 8}, {"16", 16}, {"32", 32}, {"64", 64}};
            auto width = kept_type.size() > 1 && (kept_type[0] == 'u' || kept_type[0] == 'i') ? widths.find(kept_type.substr(1)) : widths.end();
            if (width != widths.end()) {
                const unsigned unused = 64 - width->second;
                if (kept_type[0] == 'u') {
                    return std::format("{}({})", kept_type, (*literal << unused) >> unused);
                }
                return std::format("{}({})", kept_type, std::int64_t(*literal << unused) >> unused);
            }
            if (*literal < 128) {
                return std::format("{}({})", kept_type, *literal);
            }
        }
        if (o_is_constant(v)) {
            return std::format("bgn_low({}, {})", kept_type, v);
        }
        return std::format("{}({})", kept_type, v);
    }

    inline std::string o_scalar_to_kept(OValue v, std::string_view kept_type, std::string_view s) {
        switch (v) {
            case OValue::integer:
                return o_keep(kept_type, s);
            case OValue::float32:
                return std::format("f32({})", s);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> o_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, o_type_info(ctx, type_ref));
        if (o_same_as_value(info)) {
            return kept;
        }
        if (info.optional) {
            return std::format("bgn_map({}, {})", o_value_type_of(info), kept);
        }
        return o_scalar_to_value(info.value, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> o_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, o_type_info(ctx, from));
        MAYBE(to_info, o_type_info(ctx, to));
        if (value == "nil") {
            return value;
        }
        if (from_info.optional && !to_info.optional) {
            value = std::format("(bgn_get({}) or_return)", value);
            from_info.optional = false;
        }
        if (!from_info.optional && to_info.optional) {
            return std::format("Maybe({})({})", to_info.kept, o_same_as_value(to_info) ? value : o_scalar_to_kept(to_info.value, to_info.kept, value));
        }
        if (o_same_as_value(to_info)) {
            return value;
        }
        if (from_info.optional) {
            return std::format("bgn_map({}, {})", to_info.kept, value);
        }
        return o_scalar_to_kept(to_info.value, to_info.kept, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> o_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, o_type_info(ctx, from));
        MAYBE(to_info, o_type_info(ctx, to));
        if (value == "nil") {
            return value;
        }
        if (from_info.optional && !to_info.optional) {
            return std::format("(bgn_get({}) or_return)", value);
        }
        if (!from_info.optional && to_info.optional) {
            return std::format("Maybe({})({})", o_value_type_of(to_info), value);
        }
        return value;
    }

    // A field and an element of an array keep the type of their width; a variable is an i64
    template <typename Ctx>
    bool o_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        auto expr = ctx.get(target);
        if (!expr) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::INDEX_ACCESS || expr->body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            return true;
        }
        if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
            auto id = expr->body.id();
            if (!id) {
                return false;
            }
            auto field = ctx.template get_field<"field_decl">(from_weak(*id));
            return field && !is_nil(field->parent_struct);
        }
        return false;
    }

    template <typename Ctx>
    expected<std::string> o_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // the address of a place: the pointer itself where the place is what a pointer points to
    inline std::string o_address(std::string_view place) {
        if (place.ends_with("^")) {
            return std::string(place.substr(0, place.size() - 1));
        }
        return std::format("&{}", place);
    }

    // `"<path>"`: the last argument of a read, for its error (ADR 0074)
    template <typename Ctx>
    expected<std::string> o_io_path(Ctx& ctx, const ebm::WeakStatementRef& field) {
        if (is_nil(field)) {
            return std::string("\"\"");
        }
        MAYBE(path, ebmcodegen::util::io_error_path(ctx, from_weak(field)));
        return o_string_literal(path);
    }

    // The bytes that a value of the type takes, about (0 where it is not known)
    template <typename Ctx>
    std::uint64_t o_array_bytes(Ctx& ctx, const ebm::TypeRef& type_ref) {
        auto type = ctx.get(type_ref);
        if (!type) {
            return 0;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::FLOAT: {
                auto size = type->body.size();
                return size ? std::max<std::uint64_t>(1, (size->value() + 7) / 8) : 8;
            }
            case ebm::TypeKind::BOOL:
                return 1;
            case ebm::TypeKind::ARRAY: {
                auto length = type->body.length();
                auto elem = type->body.element_type();
                return length && elem ? length->value() * o_array_bytes(ctx, *elem) : 0;
            }
            case ebm::TypeKind::STRUCT: {
                auto id = type->body.id();
                auto decl = id ? ctx.template get_field<"struct_decl">(from_weak(*id)) : nullptr;
                auto size = decl ? decl->size() : nullptr;
                if (size && size->unit == ebm::SizeUnit::BYTE_FIXED) {
                    if (auto v = size->size()) {
                        return v->value();
                    }
                }
                return 0;
            }
            default:
                return 0;
        }
    }

    // A fixed length array is an `[N]T`: a value that may be another array is made one, with the
    // number of elements checked
    template <typename Ctx>
    expected<std::string> o_as_array(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(type, ctx.get(to));
        if (type.body.kind != ebm::TypeKind::ARRAY || value.ends_with("{}")) {
            return value;
        }
        MAYBE(length, type.body.length());
        if (auto from_type = is_nil(from) ? nullptr : ctx.get(from); from_type && from_type->body.kind == ebm::TypeKind::ARRAY) {
            if (auto from_length = from_type->body.length(); from_length && from_length->value() == length.value()) {
                return value;
            }
        }
        return std::format("(bgn_to_fixed({}, {}) or_return)", length.value(), value);
    }

    // `place = value`: the value is converted to the type of the place, which frees what it had and
    // gets a value of its own
    template <typename Ctx>
    expected<CodeWriter> o_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return o_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, o_place(ctx, target));
        std::string converted;
        if (o_is_kept_place(ctx, target)) {
            MAYBE(k, o_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, o_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        MAYBE(arr, o_as_array(ctx, value_type, expr.body.type, std::move(converted)));
        CodeWriter w;
        if (o_owns(ctx, expr.body.type)) {
            w.writeln("bgn_set(", o_address(place), ", ", o_owned(ctx, expr.body.type, std::move(arr)), ")");
        }
        else {
            w.writeln(place, " = ", tidy_condition_brace(std::move(arr)));
        }
        return w;
    }

    // `a[i]` with the index checked; a literal is checked here where the length is known
    template <typename Ctx>
    std::string o_element(Ctx& ctx, const ebm::ExpressionRef& base, std::string_view place, std::string_view index) {
        if (auto base_expr = ctx.get(base); base_expr && !is_nil(base_expr->body.type)) {
            auto type = ctx.get(base_expr->body.type);
            auto length = type && type->body.kind == ebm::TypeKind::ARRAY ? type->body.length() : nullptr;
            auto literal = o_literal(index);
            if (length && literal && *literal < length->value()) {
                return std::format("{}[{}]", place, *literal);
            }
        }
        return std::format("{}[bgn_index(len({}), {}) or_return]", place, place, index);
    }

    // An expression as a place to assign to: a field is not converted to an i64, and an element
    // of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> o_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return o_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, o_place(ctx, base));
            MAYBE(index_str, ctx.visit(index));
            return o_element(ctx, base, place, index_str.to_string());
        }
        const auto kind = expr.body.kind;
        if (kind == ebm::ExpressionKind::MEMBER_ACCESS || kind == ebm::ExpressionKind::IDENTIFIER || kind == ebm::ExpressionKind::TYPE_CAST) {
            auto saved = ctx.config().as_place;
            ctx.config().as_place = true;
            auto s = ctx.visit(target);
            ctx.config().as_place = saved;
            if (!s) {
                return unexpect_error(std::move(s.error()));
            }
            return s->to_string();
        }
        MAYBE(s, ctx.visit(target));
        return s.to_string();
    }

    // The type of the raw value of an enum
    template <typename Ctx>
    expected<std::string> o_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("i64");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from an i64
    template <typename Ctx>
    expected<std::string> o_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        return o_keep(ctx.identifier(*e), v);
    }

    template <typename Ctx>
    expected<std::string> o_enum_to_int(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::format("i64({})", v);
        }
        MAYBE(raw, o_enum_raw_type(ctx, *e));
        // the value of a member can be above max(i64), which the compiler refuses in i64(...)
        return raw == "u64" ? std::format("(transmute(i64)({}))", v) : std::format("i64({})", v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct OScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<OScalarIO>> o_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<OScalarIO>(OScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "bgn_little()")});
    }

}  // namespace CODEGEN_NAMESPACE
