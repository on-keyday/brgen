/*license*/
#pragma once
#include "../codegen.hpp"
#include <format>
#include <string>
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // A string of SystemVerilog: \ and " escaped, the others that are not printed as an octal escape
    inline std::string sv_string_literal(std::string_view s) {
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
                r += std::format("\\{:03o}", c);
            }
        }
        r += "\"";
        return r;
    }

    // A typedef of the package, once
    inline void sv_typedef(auto&& ctx, const std::string& name, std::string definition) {
        if (ctx.config().typedef_names.insert(name).second) {
            ctx.config().typedefs.push_back(std::move(definition));
        }
    }

    // The integer of bits bits: `bgn_u8` (`typedef bit [7:0] bgn_u8;`), `bgn_i16`. Two-state bits, so
    // that no x comes into the values (ADR 0086)
    inline std::string sv_int_type(auto&& ctx, size_t bits, bool is_signed) {
        auto name = std::format("bgn_{}{}", is_signed ? "i" : "u", bits);
        sv_typedef(ctx, name, std::format("typedef bit {}[{}:0] {};", is_signed ? "signed " : "", bits - 1, name));
        return name;
    }

    // A literal of an integer: an int when it is one, else of 64 bits
    inline std::string sv_int_literal(std::uint64_t v) {
        if (v <= 0x7fffffff) {
            return std::format("{}", v);
        }
        return std::format("64'd{}", v);
    }

    // The name of a type in the name of a typedef of an array of it
    inline std::string sv_type_key(std::string_view type) {
        std::string r;
        for (char c : type) {
            r += (std::isalnum((unsigned char)c) || c == '_') ? c : '_';
        }
        return r;
    }

    // A declaration of a local of the function being written, at its start. The same name of the
    // same type is one variable (each place sets it first); a name that another type has is an error
    inline ebmgen::expected<void> sv_declare_local(auto&& ctx, const std::string& type, const std::string& name) {
        if (ctx.config().functions.empty()) {
            return ebmgen::unexpect_error("ebm2systemverilog: a local variable outside of a function: {}", name);
        }
        auto& fn = ctx.config().functions.back();
        auto decl = std::format("{} {};", type, name);
        if (!fn.names.insert(name).second) {
            for (auto& d : fn.declarations) {
                if (d == decl) {
                    return {};
                }
            }
            return ebmgen::unexpect_error("ebm2systemverilog: two local variables named {} of different types", name);
        }
        fn.declarations.push_back(std::move(decl));
        return {};
    }

    // The variable of the error in a function that can fail
    inline ebmgen::expected<std::string> sv_error_var(auto&& ctx) {
        MAYBE_VOID(declared, sv_declare_local(ctx, "BgnError", "bgn_e"));
        return std::string("bgn_e");
    }

}  // namespace CODEGEN_NAMESPACE
