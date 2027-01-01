/*license*/
#pragma once
#include <format>
#include <string>
#include <string_view>
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // The words of OCaml: a value or a field of one of these names gets `_` after it
    inline bool is_ocaml_keyword(std::string_view s) {
        static const std::unordered_set<std::string_view> words = {
            "and", "as", "assert", "asr", "begin", "class", "constraint", "do", "done", "downto", "else", "end",
            "exception", "external", "false", "for", "fun", "function", "functor", "if", "in", "include", "inherit",
            "initializer", "land", "lazy", "let", "lor", "lsl", "lsr", "lxor", "match", "method", "mod", "module",
            "mutable", "new", "nonrec", "object", "of", "open", "or", "private", "rec", "sig", "struct", "then", "to",
            "true", "try", "type", "val", "virtual", "when", "while", "with", "effect",
            // the names that the generated code uses itself
            "this", "ignore", "not", "fst", "snd", "ref", "incr", "decr", "raise", "raise_notrace", "failwith"};
        return words.contains(s);
    }

    // A name of OCaml: a module starts with a capital letter, a value and a field with a small one
    // (or `_`). A name that cannot be one (non-ASCII letters) has its bytes written in hex.
    inline void ocaml_name(std::string& name, bool is_module) {
        std::string out;
        for (unsigned char c : name) {
            if (std::isalnum(c) || c == '_') {
                out += char(c);
            }
            else {
                out += std::format("u{:02x}", c);
            }
        }
        if (is_module) {
            while (!out.empty() && out.front() == '_') {
                out.erase(0, 1);
            }
            if (out.empty() || std::isdigit((unsigned char)out.front())) {
                out.insert(0, "M");
            }
            out[0] = std::toupper((unsigned char)out[0]);
            // the runtime, the module of the types and the standard library
            while (out == "Bgn" || out == "Bgn_t" || out == "Stdlib") {
                out += "_";
            }
        }
        else {
            if (out.empty() || std::isdigit((unsigned char)out.front())) {
                out.insert(0, "v");
            }
            out[0] = std::tolower((unsigned char)out[0]);
            while (is_ocaml_keyword(out)) {
                out += "_";
            }
        }
        name = std::move(out);
    }

    // A string literal of OCaml
    inline std::string ocaml_string_literal(std::string_view s) {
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

    // How a value of a type is held in OCaml (ADR 0077)
    enum class Num {
        int_,    // int: an integer of 62 bits or less (signed: 63), usize, an enum of one
        int64,   // Int64: the other integers
        float_,  // float
        bool_,   // bool
        other,
    };

    // The type that holds a union of values: its common type, or the type that all its members
    // are written as (arrays of one element type with different lengths)
    template <typename Ctx>
    expected<std::optional<ebm::TypeRef>> variant_held_type(Ctx& ctx, const ebm::VariantDesc& desc) {
        if (!is_nil(desc.common_type)) {
            return desc.common_type;
        }
        if (desc.members.container.empty()) {
            return std::nullopt;
        }
        std::optional<std::string> written;
        for (auto& m : desc.members.container) {
            MAYBE(t, ctx.visit(m));
            auto text = t.to_string();
            if (written && *written != text) {
                return std::nullopt;
            }
            written = std::move(text);
        }
        return desc.members.container[0];
    }

    template <typename Ctx>
    expected<Num> num_of(Ctx& ctx, ebm::TypeRef type_ref) {
        if (is_nil(type_ref)) {
            return Num::other;
        }
        MAYBE(type, ctx.get(type_ref));
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT: {
                MAYBE(size, type.body.size());
                return size.value() <= 62 ? Num::int_ : Num::int64;
            }
            case ebm::TypeKind::USIZE:
                return Num::int_;
            case ebm::TypeKind::ENUM: {
                MAYBE(base, type.body.base_type());
                if (is_nil(base)) {
                    return Num::int_;
                }
                return num_of(ctx, base);
            }
            case ebm::TypeKind::FLOAT:
                return Num::float_;
            case ebm::TypeKind::BOOL:
                return Num::bool_;
            case ebm::TypeKind::VARIANT: {
                if (auto desc = type.body.variant_desc()) {
                    MAYBE(held, variant_held_type(ctx, *desc));
                    if (held) {
                        return num_of(ctx, *held);
                    }
                }
                return Num::other;
            }
            default:
                return Num::other;
        }
    }

    template <typename Ctx>
    expected<Num> num_of_expr(Ctx& ctx, ebm::ExpressionRef ref) {
        MAYBE(expr, ctx.get(ref));
        return num_of(ctx, expr.body.type);
    }

    template <typename Ctx>
    expected<bool> is_unsigned_type(Ctx& ctx, ebm::TypeRef type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind == ebm::TypeKind::ENUM) {
            MAYBE(base, type.body.base_type());
            if (is_nil(base)) {
                return true;
            }
            return is_unsigned_type(ctx, base);
        }
        return type.body.kind == ebm::TypeKind::UINT || type.body.kind == ebm::TypeKind::USIZE;
    }

    // The bits of an integer type (0 if it is not one with a size)
    template <typename Ctx>
    expected<std::uint64_t> int_bits(Ctx& ctx, ebm::TypeRef type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind == ebm::TypeKind::ENUM) {
            MAYBE(base, type.body.base_type());
            if (is_nil(base)) {
                return 0;
            }
            return int_bits(ctx, base);
        }
        if (type.body.kind == ebm::TypeKind::INT || type.body.kind == ebm::TypeKind::UINT || type.body.kind == ebm::TypeKind::FLOAT) {
            MAYBE(size, type.body.size());
            return size.value();
        }
        return 0;
    }

    // A literal of an integer as the type holds it
    inline std::string int_literal(Num num, std::string_view digits, bool negative) {
        if (num == Num::int64) {
            return negative ? std::format("(-{}L)", digits) : std::format("{}L", digits);
        }
        if (num == Num::float_) {
            return negative ? std::format("(-{}.)", digits) : std::format("{}.", digits);
        }
        return negative ? std::format("(-{})", digits) : std::string(digits);
    }

    // The module of the type of a format (or of a member of a union field): Bgn_t.Name
    template <typename Ctx>
    std::string type_module(Ctx& ctx, ebm::StatementRef struct_ref) {
        return std::format("Bgn_t.{}", ctx.identifier(struct_ref));
    }

    // The value name of a format, to name its functions: the module name with a small letter
    template <typename Ctx>
    std::string format_value_name(Ctx& ctx, ebm::StatementRef struct_ref) {
        std::string name(ctx.identifier(struct_ref));
        name[0] = std::tolower((unsigned char)name[0]);
        return name;
    }

    // `begin ... end` around a block of statements: each statement ends with `;` or `in`, so the
    // block ends with `()`.
    inline CodeWriter ocaml_block(CodeWriter body) {
        CodeWriter w;
        if (body.empty()) {
            w.writeln("()");
            return w;
        }
        w.writeln("begin");
        {
            auto scope = w.indent_scope();
            w.write(body);
            w.writeln("()");
        }
        w.writeln("end");
        return w;
    }

    // s is one expression in parentheses: the first `(` closes at the end
    inline bool balanced_outer(std::string_view s) {
        int depth = 0;
        bool in_string = false;
        for (size_t i = 0; i < s.size(); i++) {
            char c = s[i];
            if (in_string) {
                if (c == '\\') {
                    i++;
                }
                else if (c == '"') {
                    in_string = false;
                }
                continue;
            }
            if (c == '"') {
                in_string = true;
            }
            else if (c == '(') {
                depth++;
            }
            else if (c == ')') {
                depth--;
                if (depth == 0 && i + 1 != s.size()) {
                    return false;
                }
            }
        }
        return depth == 0;
    }

    // An expression as an argument of a function: in parentheses unless it is one name or a literal
    inline std::string atom(std::string s) {
        bool simple = !s.empty();
        for (unsigned char c : s) {
            if (!(std::isalnum(c) || c == '_' || c == '.' || c == '!' || c == '\'')) {
                simple = false;
                break;
            }
        }
        if (simple || (s.size() >= 2 && s.front() == '(' && s.back() == ')' && balanced_outer(s))) {
            return s;
        }
        return "(" + s + ")";
    }

    inline std::string trim_newline(std::string s) {
        while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r')) {
            s.pop_back();
        }
        return s;
    }

}  // namespace CODEGEN_NAMESPACE
