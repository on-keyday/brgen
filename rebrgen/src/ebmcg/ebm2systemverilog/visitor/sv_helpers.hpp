/*license*/
#pragma once
#include "../codegen.hpp"
#include <format>
#include <set>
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

    // Bytes of a string literal of bgn, as a value of type: `T'{8'h52, 8'h45}` (`{}` when empty)
    inline std::string sv_bytes_literal(std::string_view type, std::string_view data) {
        if (data.empty()) {
            return "{}";
        }
        std::string s = std::string(type) + "'{";
        bool first = true;
        for (unsigned char c : data) {
            s += std::format("{}8'h{:02x}", first ? "" : ", ", c);
            first = false;
        }
        s += "}";
        return s;
    }

    // The keywords of SystemVerilog (IEEE 1800-2023 Annex B), the names of the runtime, and the
    // names that the generated code has (bgn_*)
    inline bool sv_is_reserved(const std::string& name) {
        static const std::set<std::string> reserved = {
            "accept_on", "alias", "always", "always_comb", "always_ff", "always_latch", "and", "assert", "assign",
            "assume", "automatic", "before", "begin", "bind", "bins", "binsof", "bit", "break", "buf", "bufif0",
            "bufif1", "byte", "case", "casex", "casez", "cell", "chandle", "checker", "class", "clocking", "cmos",
            "config", "const", "constraint", "context", "continue", "cover", "covergroup", "coverpoint", "cross",
            "deassign", "default", "defparam", "design", "disable", "dist", "do", "edge", "else", "end", "endcase",
            "endchecker", "endclass", "endclocking", "endconfig", "endfunction", "endgenerate", "endgroup",
            "endinterface", "endmodule", "endpackage", "endprimitive", "endprogram", "endproperty", "endspecify",
            "endsequence", "endtable", "endtask", "enum", "event", "eventually", "expect", "export", "extends",
            "extern", "final", "first_match", "for", "force", "foreach", "forever", "fork", "forkjoin", "function",
            "generate", "genvar", "global", "highz0", "highz1", "if", "iff", "ifnone", "ignore_bins",
            "illegal_bins", "implements", "implies", "import", "incdir", "include", "initial", "inout", "input",
            "inside", "instance", "int", "integer", "interconnect", "interface", "intersect", "join", "join_any",
            "join_none", "large", "let", "liblist", "library", "local", "localparam", "logic", "longint",
            "macromodule", "matches", "medium", "modport", "module", "nand", "negedge", "nettype", "new", "nexttime",
            "nmos", "nor", "noshowcancelled", "not", "notif0", "notif1", "null", "or", "output", "package", "packed",
            "parameter", "pmos", "posedge", "primitive", "priority", "program", "property", "protected", "pull0",
            "pull1", "pulldown", "pullup", "pulsestyle_ondetect", "pulsestyle_onevent", "pure", "rand", "randc",
            "randcase", "randsequence", "rcmos", "real", "realtime", "ref", "reg", "reject_on", "release", "repeat",
            "restrict", "return", "rnmos", "rpmos", "rtran", "rtranif0", "rtranif1", "s_always", "s_eventually",
            "s_nexttime", "s_until", "s_until_with", "scalared", "sequence", "shortint", "shortreal", "showcancelled",
            "signed", "small", "soft", "solve", "specify", "specparam", "static", "string", "strong", "strong0",
            "strong1", "struct", "super", "supply0", "supply1", "sync_accept_on", "sync_reject_on", "table", "tagged",
            "task", "this", "throughout", "time", "timeprecision", "timeunit", "tran", "tranif0", "tranif1", "tri",
            "tri0", "tri1", "triand", "trior", "trireg", "type", "typedef", "union", "unique", "unique0", "unsigned",
            "until", "until_with", "untyped", "use", "uwire", "var", "vectored", "virtual", "void", "wait",
            "wait_order", "wand", "weak", "weak0", "weak1", "while", "wildcard", "wire", "with", "within", "wor",
            "xnor", "xor",
            // the runtime
            "BgnAny", "BgnError", "BgnReader", "BgnWriter", "bgn_error_kind",
        };
        return reserved.contains(name) || name.starts_with("bgn_") || name.starts_with("BGN_");
    }

    inline std::string sv_fix_name(std::string name) {
        if (name.empty()) {
            return "x_";
        }
        if (sv_is_reserved(name)) {
            name += "_";
        }
        // Verilator takes only ASCII names: each other byte is `_x<hex>`
        std::string r;
        for (unsigned char c : name) {
            if (c < 0x80) {
                r += char(c);
            }
            else {
                r += std::format("_x{:02x}", c);
            }
        }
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
    // a queue of the elements of a fixed array: Verilator does not cast an array to a queue, nor
    // compare the two
    inline ebmgen::expected<std::string> sv_vec_of(auto&& ctx, ebm::TypeRef vec_type, ebm::TypeRef array_type, const std::string& array) {
        MAYBE(to_name, ctx.visit(vec_type));
        MAYBE(from_name, ctx.visit(array_type));
        auto fn = std::format("bgn_vec_of_{}", from_name.to_string());
        sv_typedef(ctx, fn, std::format("function automatic {0} {1}({2} a);\n    {0} q;\n    foreach (a[i]) q.push_back(a[i]);\n    return q;\nendfunction", to_name.to_string(), fn, from_name.to_string()));
        return std::format("{}({})", fn, array);
    }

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
        // signed while it can be: `-64'd2147483648` would make a comparison with it unsigned
        if (v <= 0x7fffffffffffffff) {
            return std::format("64'sd{}", v);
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

    // A union that is a BgnAny: of formats, or of values without a common type
    inline bool sv_is_any_union(const ebm::Type& type) {
        if (type.body.kind == ebm::TypeKind::STRUCT_UNION) {
            return true;
        }
        if (type.body.kind == ebm::TypeKind::VARIANT) {
            auto desc = type.body.variant_desc();
            return desc && is_nil(desc->common_type);
        }
        return false;
    }

    // The class that holds a member of a union: the class of a format, or `bgn_box_<type>` (a class
    // with the value in `v`) for the others. value is set when the member is held in a box
    inline ebmgen::expected<std::string> sv_union_arm(auto&& ctx, ebm::TypeRef member, bool* boxed = nullptr) {
        MAYBE(type, ctx.get(member));
        MAYBE(name, ctx.visit(member));
        if (boxed) {
            *boxed = false;
        }
        if (type.body.kind == ebm::TypeKind::STRUCT || type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            // bgn_as_<Format> and bgn_new_<Format>
            auto arm = name.to_string();
            if (ctx.config().union_arm_names.insert(arm).second) {
                ctx.config().union_arms.push_back(arm);
            }
            return arm;
        }
        if (sv_is_any_union(type)) {
            return ebmgen::unexpect_error("ebm2systemverilog: a union in a union is not supported");
        }
        if (boxed) {
            *boxed = true;
        }
        auto box = "bgn_box_" + sv_type_key(name.to_string());
        auto& c = ctx.config();
        if (c.union_arm_names.insert(box).second) {
            c.union_arms.push_back(box);
            c.class_names.push_back(box);
            c.union_section.writeln("class ", box, " extends BgnAny;");
            c.union_section.indent_writeln(name.to_string(), " v;");
            c.union_section.writeln("endclass");
            c.union_section.writeln("function automatic BgnAny ", box, "_of(", name.to_string(), " x);");
            c.union_section.indent_writeln(box, " b = new;");
            c.union_section.indent_writeln("b.v = x;");
            c.union_section.indent_writeln("return b;");
            c.union_section.writeln("endfunction");
            c.union_section.writeln();
        }
        return box;
    }

    // `foreach (f[i0, i1]) f[i0][i1] = new;` for an array of fixed length (of arrays) of classes,
    // or empty
    inline ebmgen::expected<std::string> sv_new_elements(auto&& ctx, const std::string& name, ebm::TypeRef type) {
        size_t depth = 0;
        auto elem_ref = type;
        while (ctx.is(ebm::TypeKind::ARRAY, elem_ref)) {
            MAYBE(t, ctx.get(elem_ref));
            MAYBE(e, t.body.element_type());
            elem_ref = e;
            depth++;
        }
        if (depth == 0 || !(ctx.is(ebm::TypeKind::STRUCT, elem_ref) || ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, elem_ref))) {
            return std::string();
        }
        std::string vars, index;
        for (size_t i = 0; i < depth; i++) {
            vars += std::format("{}i{}", i ? ", " : "", i);
            index += std::format("[i{}]", i);
        }
        return std::format("foreach ({}[{}]) {}{} = new;", name, vars, name, index);
    }

}  // namespace CODEGEN_NAMESPACE
