/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // A string literal of Lua
    inline std::string lua_text(std::string_view text) {
        return "\"" + ebmcodegen::util::escape_bytes_as_hex(text) + "\"";
    }

    // The call that raises an error (ADR 0074): what is a Lua expression of a string; needed one of
    // the bytes that are missing, or empty. In a decode the error says where the reader is.
    template <typename Ctx>
    std::string lua_fail(Ctx& ctx, ebm::ErrorKind kind, std::string_view path, std::string_view what, std::string_view needed = "") {
        const auto& input = ctx.config().error_input;
        auto offset = input.empty() ? std::string("nil") : std::format("{}:offset()", input);
        kind = ebmcodegen::util::error_kind_here(ctx, kind);
        if (kind == ebm::ErrorKind::SHORT_INPUT && !input.empty()) {
            // in a range of a known length more input does not help
            return std::format("_bgn.short({}, {}, {}{})", input, lua_text(path), what, needed.empty() ? "" : std::format(", {}", needed));
        }
        return std::format("_bgn.fail(\"{}\", {}, {}, {}{})", ebmcodegen::util::error_kind_name(ebmcodegen::util::error_kind_here(ctx, kind)), lua_text(path), what, offset,
                           needed.empty() ? "" : std::format(", {}", needed));
    }

    // The format of string.pack and string.unpack for an integer or a float of whole bytes.
    // nullopt: the value is not one (the lowered statements read or write it)
    template <typename Ctx>
    expected<std::optional<std::string>> lua_pack_format(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(io, ebmcodegen::util::scalar_io_of(ctx, type_ref, attribute, size));
        if (!io) {
            return std::nullopt;
        }
        auto endian = io->order("<", ">", "=");
        switch (io->kind) {
            case ebmcodegen::util::ScalarIO::Kind::float_:
                return endian + (io->bytes == 4 ? "f" : "d");
            case ebmcodegen::util::ScalarIO::Kind::int_:
                return std::format("{}i{}", endian, io->bytes);
            default:
                return std::format("{}I{}", endian, io->bytes);
        }
    }

    // `target = value`. An element of an array is not a place to assign to: the array is made
    // again with the element (a byte array is a string), and assigned to where it is.
    template <typename Ctx>
    expected<CodeWriter> lua_assign(Ctx& ctx, const ebm::ExpressionRef& target, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return lua_assign(ctx, var->initial_value, std::move(value));
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(base_str, ctx.visit(base));
            MAYBE(index_str, ctx.visit(index));
            return lua_assign(ctx, base, std::format("_bgn.set({}, {}, {})", base_str.to_string(), index_str.to_string(), value));
        }
        MAYBE(target_str, ctx.visit(target));
        CodeWriter w;
        w.writeln(target_str.to_writer(), " = ", value);
        return w;
    }

}  // namespace CODEGEN_NAMESPACE
