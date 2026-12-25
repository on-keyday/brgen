/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // The lowered statements of an integer or a float of whole bytes only take or give its bytes one
    // by one. Those of a field in a group of bits take it from the bits of the group.
    inline bool lua_packable_lowering(const ebm::LoweredIOStatement* lowered) {
        if (!lowered) {
            return true;
        }
        switch (lowered->lowering_type) {
            case ebm::LoweringIOType::INT_TO_BYTE_ARRAY:
            case ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT:
            case ebm::LoweringIOType::FLOAT_TO_BYTE_ARRAY:
                return true;
            default:
                return false;
        }
    }

    // The format of string.pack and string.unpack for an integer or a float of whole bytes.
    // nullopt: the value is not one (the lowered statements read or write it)
    template <typename Ctx>
    expected<std::optional<std::string>> lua_pack_format(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(type, ctx.get(type_ref));
        std::string endian;
        switch (attribute.endian()) {
            case ebm::Endian::little:
                endian = "<";
                break;
            case ebm::Endian::big:
            case ebm::Endian::unspec:
                endian = ">";
                break;
            case ebm::Endian::native:
                endian = "=";
                break;
            default:
                return std::nullopt;
        }
        if (size.unit != ebm::SizeUnit::BYTE_FIXED || !size.size()) {
            return std::nullopt;
        }
        const auto bytes = size.size()->value();
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::ENUM: {
                if (bytes < 1 || bytes > 8) {
                    return std::nullopt;
                }
                return std::format("{}{}{}", endian, attribute.sign() ? "i" : "I", bytes);
            }
            case ebm::TypeKind::FLOAT: {
                if (bytes == 4) {
                    return endian + "f";
                }
                if (bytes == 8) {
                    return endian + "d";
                }
                return std::nullopt;
            }
            default:
                return std::nullopt;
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
