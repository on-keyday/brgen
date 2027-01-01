/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    template <typename Ctx>
    expected<std::string> php_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct PhpScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<PhpScalarIO>> php_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        return std::optional<PhpScalarIO>(PhpScalarIO{std::string(io->method()), io->bytes, io->order("true", "false", "Bgn::le()")});
    }

    // `target = value;`. An element of a byte array is a character of the string.
    // The index is checked first: PHP would make the array longer.
    template <typename Ctx>
    expected<CodeWriter> php_assign(Ctx& ctx, const ebm::ExpressionRef& target, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return php_assign(ctx, var->initial_value, std::move(value));
            }
        }
        CodeWriter w;
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, php_place(ctx, base));
            MAYBE(base_str, ctx.visit(base));
            MAYBE(index_str, ctx.visit(index));
            MAYBE(base_expr, ctx.get(base));
            if (is_bytes_type(ctx, base_expr.body.type)) {
                value = std::format("Bgn::chr({})", value);
            }
            w.writeln(place, "[Bgn::idx(", base_str.to_writer(), ", ", index_str.to_writer(), ")] = ", value, ";");
            return w;
        }
        MAYBE(target_str, ctx.visit(target));
        w.writeln(target_str.to_writer(), " = ", value, ";");
        return w;
    }

    // An expression as a place to assign to: an element of an array is `$a[i]` and not the
    // value read by Bgn::at
    template <typename Ctx>
    expected<std::string> php_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return php_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, php_place(ctx, base));
            MAYBE(base_str, ctx.visit(base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{}[Bgn::idx({}, {})]", place, base_str.to_string(), index_str.to_string());
        }
        MAYBE(s, ctx.visit(target));
        return s.to_string();
    }
    template <typename Ctx>
    expected<bool> php_is_backed_enum(Ctx& ctx, ebm::StatementRef enum_ref) {
        auto& cache = ctx.config().backed_enums;
        if (auto it = cache.find(get_id(enum_ref)); it != cache.end()) {
            return it->second;
        }
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        std::unordered_set<std::string> values;
        bool backed = true;
        for (auto& m : decl.members.container) {
            MAYBE(v, enum_member_value(ctx, m));
            if (!values.insert(v).second) {
                backed = false;
            }
        }
        cache[get_id(enum_ref)] = backed;
        return backed;
    }

    template <typename Ctx>
    expected<std::optional<ebm::StatementRef>> php_backed_enum_of(Ctx& ctx, ebm::TypeRef type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ENUM) {
            return std::nullopt;
        }
        MAYBE(id, type.body.id());
        MAYBE(backed, php_is_backed_enum(ctx, from_weak(id)));
        if (!backed) {
            return std::nullopt;
        }
        return from_weak(id);
    }

    // The value given to a place of the type: an integer of a backed enum is its member, if it has one
    template <typename Ctx>
    expected<std::string> php_to_enum(Ctx& ctx, ebm::TypeRef type_ref, std::string value) {
        MAYBE(backed, php_backed_enum_of(ctx, type_ref));
        if (!backed) {
            return value;
        }
        return std::format("Bgn::enum({}::class, {})", ctx.identifier(*backed), value);
    }

    // A string of PHP with these bytes
    inline std::string php_string(std::string_view s) {
        return "\"" + escape_bytes_as_hex(s, "$") + "\"";
    }

    // The kind of an error (ADR 0074), a constant of BgnError
    inline std::string_view php_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "BgnError::SHORT_INPUT";
            case ebm::ErrorKind::INVALID:
                return "BgnError::INVALID";
            case ebm::ErrorKind::VALUE:
                return "BgnError::VALUE";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "BgnError::SHORT_OUTPUT";
            case ebm::ErrorKind::UNSUPPORTED:
                return "BgnError::UNSUPPORTED";
            default:
                return "BgnError::UNSPECIFIED";
        }
    }

    // A failure (ADR 0074). what: an expression of PHP. The place comes from placedIn(), where the
    // error leaves the decode.
    inline std::string php_new_error(ebm::ErrorKind kind, std::string_view path, std::string_view what) {
        return std::format("BgnError::make({}, {}, {})", php_error_kind(kind), php_string(path), what);
    }

    // The variable of PHP with the place of the bytes of a field in the input (util::RangeSourcePlaces)
    inline std::string php_place_variable(std::string_view variable) {
        return std::format("$bgn{}", variable);
    }

    // The place of an error (BgnError only: another exception, of a reader or a fn of the user,
    // passes as it is) and what it means for the one outside. call: placedIn, inRange,
    // inWholeInput or inEncode, with its arguments
    inline void php_write_guarded(CodeWriter& w, const CodeWriter& inner, std::string_view call) {
        w.writeln("try {");
        {
            auto scope = w.indent_scope();
            w.write(inner);
        }
        w.writeln("} catch (BgnError $bgn_e) {");
        w.indent_writeln("throw $bgn_e->", call, ";");
        w.writeln("}");
    }

}  // namespace CODEGEN_NAMESPACE
