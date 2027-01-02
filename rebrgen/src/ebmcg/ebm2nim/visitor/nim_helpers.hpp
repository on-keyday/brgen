/*license*/
#pragma once
#include "../codegen.hpp"
#include <unordered_set>

namespace CODEGEN_NAMESPACE {

    // The words of Nim: a name that is one is written in backticks
    inline const std::unordered_set<std::string>& nim_keywords() {
        static const std::unordered_set<std::string> words = {
            "addr", "and", "as", "asm", "bind", "block", "break", "case", "cast", "concept", "const",
            "continue", "converter", "defer", "discard", "distinct", "div", "do", "elif", "else", "end",
            "enum", "except", "export", "finally", "for", "from", "func", "if", "import", "in", "include",
            "interface", "is", "isnot", "iterator", "let", "macro", "method", "mixin", "mod", "nil", "not",
            "notin", "object", "of", "or", "out", "proc", "ptr", "raise", "ref", "return", "shl", "shr",
            "static", "template", "try", "tuple", "type", "using", "var", "when", "while", "xor", "yield"};
        return words;
    }

    // Two names of Nim are the same one if their first letters are the same and the rest are the
    // same without case and `_` (fooBar = foo_bar = foobar, but Foo is not foo)
    inline std::string nim_normalize(std::string_view name) {
        std::string r;
        bool first = true;
        for (unsigned char c : name) {
            if (c == '`') {
                continue;
            }
            if (first) {
                r += char(c);
                first = false;
                continue;
            }
            if (c == '_') {
                continue;
            }
            r += char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        }
        return r;
    }

    // The names that the generated code has of its own: a name of the .bgn that is one of them
    // (in the normalized form) gets `X` after it. The procs of the runtime start with `bgn` and its
    // types with `Bgn`.
    inline bool nim_is_reserved(std::string_view name) {
        static const std::unordered_set<std::string> reserved = {
            "result", "self", "system", "int", "int8", "int16", "int32", "int64", "uint", "uint8", "uint16",
            "uint32", "uint64", "float", "float32", "float64", "bool", "byte", "char", "string", "seq",
            "array", "openArray", "true", "false", "len", "high", "low", "add", "echo", "typedesc",
            "typeof", "sizeof", "ord", "chr", "new", "default", "copy", "items", "pairs", "repr",
            "Option", "some", "none", "isSome", "isNone", "get", "move", "quit", "Natural", "Positive"};
        auto n = nim_normalize(name);
        for (auto& r : reserved) {
            if (nim_normalize(r) == n) {
                return true;
            }
        }
        return n.starts_with("bgn") || n.starts_with("Bgn");
    }

    // A name of Nim for a name of the .bgn: `_` is not at the start nor at the end, nor twice
    // (`_a` is `x_a`, `a_` is `a_x`, `a__b` is `a_b`), a word of Nim is in backticks.
    inline std::string nim_fix_name(std::string name) {
        std::string r;
        for (char c : name) {
            if (c == '_' && !r.empty() && r.back() == '_') {
                continue;
            }
            r += c;
        }
        if (r.starts_with("_")) {
            r.insert(0, "x");
        }
        if (r.ends_with("_")) {
            r += "x";
        }
        if (r.empty()) {
            r = "x";
        }
        if (nim_is_reserved(r)) {
            r += "X";
        }
        if (nim_keywords().contains(r)) {
            r = "`" + r + "`";
        }
        return r;
    }

    template <class InitialContext>
    void nim_set_identifier_modifier(auto&& ctx) {
        ctx.module().set_identifier_modifier([](ebm::StatementRef, std::string& name) {
            name = nim_fix_name(std::move(name));
        });
    }

    // a name with a word after it: `foo` + `Kind`, without the backticks
    inline std::string nim_join(std::string_view a, std::string_view b) {
        std::string r;
        for (char c : a) {
            if (c != '`') {
                r += c;
            }
        }
        r += b;
        return r;
    }

    // a name made of two: `set_` + `addr` is set_addr, not set_`addr`; a word of Nim gets backticks
    inline std::string nim_name(std::string_view a, std::string_view b) {
        auto r = nim_join(a, "") + nim_join(b, "");
        if (nim_keywords().contains(r)) {
            r = "`" + r + "`";
        }
        return r;
    }

    // The Nim integer that holds an integer of n bits: the smallest of 8, 16, 32 and 64 bits
    inline std::string nim_int_type(std::uint64_t bits, bool is_signed) {
        std::uint64_t w = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64;
        return std::format("{}int{}", is_signed ? "" : "u", w);
    }

    // A string literal of Nim
    inline std::string nim_string_literal(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '\\' || c == '"') {
                r += '\\';
                r += char(c);
            }
            else if (c >= 0x20 && c < 0x7f) {
                r += char(c);
            }
            else {
                r += std::format("\\x{:02x}", c);
            }
        }
        r += "\"";
        return r;
    }

    // An integer, a float or an optional of one is kept in a field, a parameter or an element of
    // an array as the type of its width, and is an int64 or a float64 in an expression
    enum class NimValue {
        other,
        integer,
        float32,
        float64,
    };

    struct NimTypeInfo {
        NimValue value = NimValue::other;
        bool optional = false;
        std::string kept;  // the type of a field of the type, without the Option
    };

    template <typename Ctx>
    expected<NimTypeInfo> nim_type_info(Ctx& ctx, const ebm::TypeRef& type_ref) {
        NimTypeInfo info;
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
            info.optional = false;  // a ref: nil is none
        }
        switch (inner_type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                info.value = NimValue::integer;
                break;
            case ebm::TypeKind::FLOAT: {
                auto size = inner_type.body.size();
                info.value = size && size->value() == 32 ? NimValue::float32 : NimValue::float64;
                break;
            }
            case ebm::TypeKind::VARIANT: {
                // a union of integers of a common type
                if (auto desc = inner_type.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    MAYBE(sub, nim_type_info(ctx, desc->common_type));
                    sub.optional = sub.optional || info.optional;
                    return sub;
                }
                return info;
            }
            default:
                return info;
        }
        MAYBE(kept, ctx.visit(inner_ref));
        info.kept = kept.to_string();
        return info;
    }

    // The type of a value of an expression of the type: a local variable has it
    template <typename Ctx>
    expected<std::string> nim_value_type(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(info, nim_type_info(ctx, type_ref));
        std::string base;
        switch (info.value) {
            case NimValue::integer:
                base = "int64";
                break;
            case NimValue::float32:
            case NimValue::float64:
                base = "float64";
                break;
            default: {
                MAYBE(t, ctx.visit(type_ref));
                return t.to_string();
            }
        }
        return info.optional ? "Option[" + base + "]" : base;
    }

    inline bool nim_same_as_value(const NimTypeInfo& info) {
        return info.value == NimValue::other || info.value == NimValue::float64 || (info.value == NimValue::integer && info.kept == "int64");
    }

    inline std::string nim_scalar_to_value(NimValue v, std::string_view s) {
        switch (v) {
            case NimValue::integer:
                return std::format("bgnVal({})", s);
            case NimValue::float32:
                return std::format("float64({})", s);
            default:
                return std::string(s);
        }
    }

    // The one place where an integer of an expression is cut to the width of where it is kept
    inline std::string nim_scalar_to_kept(NimValue v, std::string_view kept_type, std::string_view s) {
        switch (v) {
            case NimValue::integer:
                return std::format("bgnKeep({}, {})", kept_type, s);
            case NimValue::float32:
                return std::format("float32({})", s);
            default:
                return std::string(s);
        }
    }

    // A value kept as the type, as a value of an expression
    template <typename Ctx>
    expected<std::string> nim_to_value(Ctx& ctx, const ebm::TypeRef& type_ref, std::string kept) {
        MAYBE(info, nim_type_info(ctx, type_ref));
        if (nim_same_as_value(info)) {
            return kept;
        }
        if (info.optional) {
            return std::format("bgnMap({}, proc (x: {}): {} = {})", kept, info.kept, info.value == NimValue::integer ? "int64" : "float64", nim_scalar_to_value(info.value, "x"));
        }
        return nim_scalar_to_value(info.value, kept);
    }

    // A value of an expression of the type `from`, as a value kept as the type `to`: its low bits,
    // as a cast of .bgn takes them. A value that is not set is an error where one is needed.
    template <typename Ctx>
    expected<std::string> nim_to_kept(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, nim_type_info(ctx, from));
        MAYBE(to_info, nim_type_info(ctx, to));
        if (value == "bgnNone") {
            if (to_info.optional) {
                MAYBE(t, ctx.visit(to));
                return std::format("default({})", t.to_string());
            }
            return value;
        }
        if (from_info.optional && !to_info.optional) {
            value = std::format("bgnGet({})", value);
            from_info.optional = false;
        }
        if (!from_info.optional && to_info.optional) {
            if (nim_same_as_value(to_info)) {
                return std::format("some({})", value);
            }
            return std::format("some({})", nim_scalar_to_kept(to_info.value, to_info.kept, value));
        }
        if (nim_same_as_value(to_info)) {
            return value;
        }
        if (from_info.optional) {
            return std::format("bgnMap({}, proc (x: {}): {} = {})", value, from_info.value == NimValue::integer ? "int64" : "float64", to_info.kept, nim_scalar_to_kept(to_info.value, to_info.kept, "x"));
        }
        return nim_scalar_to_kept(to_info.value, to_info.kept, value);
    }

    // A value of an expression of the type `from`, as one of the type `to` in an expression
    template <typename Ctx>
    expected<std::string> nim_to_value_of(Ctx& ctx, const ebm::TypeRef& from, const ebm::TypeRef& to, std::string value) {
        MAYBE(from_info, nim_type_info(ctx, from));
        MAYBE(to_info, nim_type_info(ctx, to));
        if (from_info.optional && !to_info.optional) {
            return std::format("bgnGet({})", value);
        }
        if (!from_info.optional && to_info.optional && value != "bgnNone") {
            return std::format("some({})", value);
        }
        if (value == "bgnNone" && to_info.optional) {
            MAYBE(t, nim_value_type(ctx, to));
            return std::format("none({})", t.substr(7, t.size() - 8));
        }
        return value;
    }

    // A field and an element of an array keep the type of their width; a variable is an int64
    // A variable with the default value, which ebmgen makes for an element that is read: an f32 stays an
    // f32 in it, as a way through an f64 makes a signalling NaN quiet
    template <typename Ctx>
    bool nim_is_f32_element(Ctx& ctx, const ebm::VariableDecl& var) {
        auto type = ctx.get(var.var_type);
        return type && type->body.kind == ebm::TypeKind::FLOAT && type->body.size() && type->body.size()->value() == 32 &&
               ctx.is(ebm::ExpressionKind::DEFAULT_VALUE, var.initial_value) && !var.is_reference();
    }

    template <typename Ctx>
    bool nim_is_f32_element(Ctx& ctx, const ebm::ExpressionRef& ref) {
        auto expr = ctx.get(ref);
        if (!expr || expr->body.kind != ebm::ExpressionKind::IDENTIFIER || !expr->body.id()) {
            return false;
        }
        auto var = ctx.template get_field<"var_decl">(from_weak(*expr->body.id()));
        return var && nim_is_f32_element(ctx, *var);
    }

    template <typename Ctx>
    bool nim_is_kept_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        if (nim_is_f32_element(ctx, target)) {
            return true;
        }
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
    expected<std::string> nim_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // `, "<path>"`: the last argument of a read, for its error (ADR 0074), or nothing
    template <typename Ctx>
    expected<std::string> nim_io_path(Ctx& ctx, const ebm::WeakStatementRef& field) {
        if (is_nil(field)) {
            return std::string();
        }
        MAYBE(path, ebmcodegen::util::io_error_path(ctx, from_weak(field)));
        if (path.empty()) {
            return std::string();
        }
        return ", " + nim_string_literal(path);
    }

    // The bytes that a value of the type takes in Nim, about (0 where it is not known: a seq, a ref,
    // a format of a dynamic size)
    template <typename Ctx>
    std::uint64_t nim_array_bytes(Ctx& ctx, const ebm::TypeRef& type_ref) {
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
                return length && elem ? length->value() * nim_array_bytes(ctx, *elem) : 0;
            }
            case ebm::TypeKind::STRUCT: {
                auto id = type->body.id();
                if (!id) {
                    return 0;
                }
                auto decl = ctx.template get_field<"struct_decl">(from_weak(*id));
                if (!decl) {
                    return 0;
                }
                auto size = decl->size();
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

    // A fixed length array is an `array[N, T]`: a value that may be a seq (what is read, a vector,
    // a mapped array) is made one with the number of elements checked
    template <typename Ctx>
    expected<std::string> nim_as_array(Ctx& ctx, const ebm::TypeRef& type_ref, std::string value) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ARRAY || value.starts_with("default(") || value.starts_with("bgnArrFill[")) {
            return value;
        }
        MAYBE(length, type.body.length());
        MAYBE(elem, type.body.element_type());
        MAYBE(elem_type, ctx.visit(elem));
        return std::format("bgnToArr[{}, {}]({})", length.value(), elem_type.to_string(), value);
    }

    // `place = value`: the value is converted to the type of the place
    template <typename Ctx>
    expected<CodeWriter> nim_store(Ctx& ctx, const ebm::ExpressionRef& target, const ebm::TypeRef& value_type, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return nim_store(ctx, var->initial_value, value_type, std::move(value));
            }
        }
        MAYBE(place, nim_place(ctx, target));
        std::string converted;
        if (nim_is_kept_place(ctx, target)) {
            MAYBE(k, nim_to_kept(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        else {
            MAYBE(k, nim_to_value_of(ctx, value_type, expr.body.type, std::move(value)));
            converted = std::move(k);
        }
        MAYBE(arr, nim_as_array(ctx, expr.body.type, std::move(converted)));
        CodeWriter w;
        w.writeln(place, " = ", arr);
        return w;
    }

    // An expression as a place to assign to: a field is not converted to an int64, and an element
    // of an array is `a[i]` with its index checked
    template <typename Ctx>
    expected<std::string> nim_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return nim_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, nim_place(ctx, base));
            // the index itself is a value
            const bool saved = std::exchange(ctx.config().as_place, false);
            auto index_str = ctx.visit(index);
            ctx.config().as_place = saved;
            if (!index_str) {
                return unexpect_error(std::move(index_str.error()));
            }
            return std::format("{0}[bgnIdx({0}, {1})]", place, index_str->to_string());
        }
        if (expr.body.kind == ebm::ExpressionKind::MEMBER_ACCESS || expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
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
    expected<std::string> nim_enum_raw_type(Ctx& ctx, ebm::StatementRef enum_ref) {
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        if (is_nil(decl.base_type)) {
            return std::string("int64");
        }
        MAYBE(base, ctx.visit(decl.base_type));
        return base.to_string();
    }

    // The enum of the type from an int64
    template <typename Ctx>
    expected<std::string> nim_int_to_enum(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::string(v);
        }
        MAYBE(raw, nim_enum_raw_type(ctx, *e));
        auto name = ctx.identifier(*e);
        return std::format("{}(bgnKeep({}, {}))", name, raw, v);
    }

    template <typename Ctx>
    expected<std::string> nim_enum_to_int(Ctx& ctx, const ebm::TypeRef& type_ref, std::string_view v) {
        MAYBE(e, enum_of(ctx, type_ref));
        if (!e) {
            return std::format("bgnVal({})", v);
        }
        MAYBE(raw, nim_enum_raw_type(ctx, *e));
        return std::format("bgnVal({}({}))", raw, v);
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct NimScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<NimScalarIO>> nim_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<NimScalarIO>(NimScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "bgnLe()")});
    }

}  // namespace CODEGEN_NAMESPACE
