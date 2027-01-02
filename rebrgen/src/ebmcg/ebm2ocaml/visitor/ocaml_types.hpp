/*license*/
#pragma once
// The types, the formats and the file of ebm2ocaml (ADR 0077)
#include "../codegen.hpp"
#include "ocaml_helpers.hpp"
#include "ocaml_codegen.hpp"
#include "runtime.hpp"

namespace CODEGEN_NAMESPACE {

    // The union type of a field whose members are formats: a variant in Bgn_t, with a constructor
    // for each member and Unset
    template <typename Ctx>
    expected<std::string> union_type_name(Ctx& ctx, ebm::TypeRef union_ref) {
        auto& names = ctx.config().union_names;
        if (auto found = names.find(get_id(union_ref)); found != names.end()) {
            return found->second;
        }
        MAYBE(type, ctx.get(union_ref));
        MAYBE(desc, type.body.struct_union_desc());
        auto field_ref = from_weak(desc.related_field);
        std::string name = "Union";
        if (auto field = ctx.template get_field<"field_decl">(field_ref)) {
            name = std::string(ctx.identifier(from_weak(field->parent_struct))) + "_" + std::string(ctx.identifier(field_ref));
        }
        ocaml_name(name, true);
        while (ctx.config().module_names.contains(name) || ctx.config().type_names.contains(name)) {
            name += "_";
        }
        ctx.config().type_names.insert(name);
        names[get_id(union_ref)] = name;
        // the members first: their types are written by the struct visitor
        MAYBE(members, struct_union_members(ctx, union_ref));
        std::string decl = std::format("{} : sig\n  type t =\n    | Unset\n", name);
        for (auto& m : members) {
            decl += std::format("    | {} of {}.t\n", ctx.identifier(m.first), type_module(ctx, m.first));
        }
        decl += std::format("end = {}", name);
        ctx.config().type_decls.push_back(std::move(decl));
        return name;
    }

    // The constructor of a member of a union: the format of the member
    template <typename Ctx>
    expected<std::string> union_constructor(Ctx& ctx, ebm::TypeRef union_ref, ebm::TypeRef member_type) {
        MAYBE(name, union_type_name(ctx, union_ref));
        MAYBE(member, ctx.get(member_type));
        MAYBE(id, member.body.id());
        return std::format("Bgn_t.{}.{}", name, ctx.identifier(from_weak(id)));
    }

    // The variant of values of a VARIANT type that has no common type: a constructor V<i> for each
    // type that its members are written as. Its name is that of the format and the property that
    // has it (<Format><Field>, as ebm2rust), or Variant<id>.
    template <typename Ctx>
    expected<const typename std::remove_cvref_t<decltype(std::declval<Ctx&>().config())>::OcamlVariant*> ocaml_variant(Ctx& ctx, ebm::TypeRef variant_ref) {
        auto& c = ctx.config();
        if (auto found = c.ocaml_variants.find(get_id(variant_ref)); found != c.ocaml_variants.end()) {
            return &found->second;
        }
        MAYBE(type, ctx.get(variant_ref));
        MAYBE(desc, type.body.variant_desc());
        std::string name;
        for (auto& stmt : ctx.module().module().statements) {
            auto prop = stmt.body.property_decl();
            if (!prop || is_nil(prop->parent_format) || get_id(prop->property_type) != get_id(variant_ref) ||
                get_id(prop->parent_struct) != get_id(prop->parent_format)) {
                continue;
            }
            std::string field(ctx.identifier(stmt.id));
            std::string pascal;
            bool upper = true;
            for (char ch : field) {
                if (ch == '_') {
                    upper = true;
                    continue;
                }
                pascal += upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(ch))) : ch;
                upper = false;
            }
            name = std::string(ctx.identifier(from_weak(prop->parent_format))) + pascal;
            break;
        }
        if (name.empty()) {
            // named after its place (ADR 0083) when the module has one
            name = ctx.module().variant_name(variant_ref, "Variant");
        }
        ocaml_name(name, true);
        while (c.module_names.contains(name) || c.type_names.contains(name)) {
            name += "_";
        }
        c.type_names.insert(name);
        typename std::remove_cvref_t<decltype(c)>::OcamlVariant v;
        v.name = name;
        for (auto& m : desc.members.container) {
            MAYBE(t, ctx.visit(m));
            auto text = t.to_string();
            if (std::find(v.members.begin(), v.members.end(), text) == v.members.end()) {
                v.members.push_back(text);
                v.member_types.push_back(m);
            }
        }
        std::string decl = std::format("{} : sig\n  type t =\n", name);
        for (size_t i = 0; i < v.members.size(); i++) {
            auto text = v.members[i];
            if (text.starts_with("Bgn_t.")) {
                text = text.substr(6);
            }
            decl += std::format("    | V{} of {}\n", i, text);
        }
        decl += std::format("end = {}", name);
        c.type_decls.push_back(std::move(decl));
        auto [it, _] = c.ocaml_variants.emplace(get_id(variant_ref), std::move(v));
        return &it->second;
    }

    // The constructor of a variant for a value of a type, by the type it is written as
    template <typename Ctx>
    expected<std::string> variant_constructor(Ctx& ctx, ebm::TypeRef variant_ref, ebm::TypeRef value_type) {
        MAYBE(v, ocaml_variant(ctx, variant_ref));
        MAYBE(t, ctx.visit(value_type));
        auto text = t.to_string();
        for (size_t i = 0; i < v->members.size(); i++) {
            if (v->members[i] == text) {
                return std::format("Bgn_t.{}.V{}", v->name, i);
            }
        }
        // an integer of a member that is held another way (int and Int64)
        MAYBE(num, num_of(ctx, value_type));
        if (num == Num::int_ || num == Num::int64) {
            for (size_t i = 0; i < v->members.size(); i++) {
                MAYBE(member_num, num_of(ctx, v->member_types[i]));
                if (member_num == Num::int_ || member_num == Num::int64) {
                    return std::format("Bgn_t.{}.V{}", v->name, i);
                }
            }
        }
        return unexpect_error("ebm2ocaml: the union {} has no member of the type {}", v->name, text);
    }

    // the getters, the setters and the fns of the format, by their names in the .bgn
    // (written after the codec: they can be named as one of it only when one is renamed)
    template <typename Ctx>
    expected<void> public_methods(Ctx& ctx, CodeWriter& w) {
        using namespace CODEGEN_NAMESPACE;
        auto& c = ctx.config();
        const auto prefix = format_value_name(ctx, ctx.item_id) + "__";
        static const std::set<std::string> taken = {"create", "decode", "decode_exn", "encode", "encode_to", "encode_exn"};
        bool first = true;
        for (const auto& stmt : ctx.module().module().statements) {
            auto decl = stmt.body.func_decl();
            if (!decl || get_id(decl->parent_format) != get_id(ctx.item_id) || !c.written_functions.contains(get_id(stmt.id))) {
                continue;
            }
            switch (decl->kind) {
                case ebm::FunctionKind::NORMAL:
                case ebm::FunctionKind::METHOD:
                case ebm::FunctionKind::PROPERTY_GETTER:
                case ebm::FunctionKind::PROPERTY_SETTER:
                case ebm::FunctionKind::COMPOSITE_GETTER:
                case ebm::FunctionKind::COMPOSITE_SETTER:
                    break;
                default:
                    continue;
            }
            auto fn = function_value_name(ctx, stmt.id);
            if (!fn.starts_with(prefix)) {
                continue;
            }
            auto name = fn.substr(prefix.size());
            if (taken.contains(name)) {
                name += "_";
            }
            if (first) {
                w.writeln();
                w.writeln("(* the getters, the setters and the fns; a failure in them raises Bgn.Failed *)");
                first = false;
            }
            w.writeln("let ", name, " = ", fn);
        }
        return {};
    }

    template <class Config>
    void set_types(Config& config) {
        config.make_int_type = [](size_t bits) -> expected<Result> { return Result(bits <= 62 ? "int" : "int64"); };
        config.make_uint_type = [](size_t bits) -> expected<Result> { return Result(bits <= 62 ? "int" : "int64"); };
        config.make_float_type = [](size_t) -> expected<Result> { return Result("float"); };
        config.usize_type_name = "int";
        config.encoder_return_type = "unit";
        config.decoder_return_type = "unit";
        config.encoder_input_type = "Bgn.output";
        config.decoder_input_type = "Bgn.input";
        config.enum_type_name_wrapper = [](Result name) -> expected<Result> { return CODE(name.to_writer(), ".t"); };
        config.array_type_wrapper = [](Context_Type_ARRAY& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (is_bytes_type(ctx, ctx.item_id)) {
                return Result("bytes");
            }
            MAYBE(elem, ctx.visit(ctx.element_type));
            return CODE("(", elem.to_writer(), ") array");
        };
        config.vector_type_wrapper = [](Context_Type_VECTOR& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (is_bytes_type(ctx, ctx.item_id)) {
                return Result("bytes");
            }
            MAYBE(elem, ctx.visit(ctx.element_type));
            return CODE("(", elem.to_writer(), ") array");
        };
        auto option = [](Result elem) -> expected<Result> {
            return CODE("(", elem.to_writer(), ") option");
        };
        config.optional_type_wrapper = option;
        config.pointer_type_wrapper = option;
        config.struct_type_custom = [](Context_Type_STRUCT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return Result(type_module(ctx, from_weak(ctx.id)) + ".t");
        };
        config.recursive_struct_type_custom = [](Context_Type_RECURSIVE_STRUCT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return Result(type_module(ctx, from_weak(ctx.id)) + ".t option");
        };
        config.struct_union_type_custom = [](Context_Type_STRUCT_UNION& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(name, union_type_name(ctx, ctx.item_id));
            return Result("Bgn_t." + name + ".t");
        };
        config.variant_type_custom = [](Context_Type_VARIANT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (!is_nil(ctx.variant_desc.common_type)) {
                return pass;
            }
            MAYBE(held, variant_held_type(ctx, ctx.variant_desc));
            if (held) {
                return ctx.visit(*held);
            }
            MAYBE(v, ocaml_variant(ctx, ctx.item_id));
            return Result("Bgn_t." + v->name + ".t");
        };

        config.default_value_custom = [](Context_Expression_DEFAULT_VALUE& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(type, ctx.get(ctx.type));
            switch (type.body.kind) {
                case ebm::TypeKind::INT:
                case ebm::TypeKind::UINT:
                case ebm::TypeKind::USIZE:
                case ebm::TypeKind::ENUM:
                case ebm::TypeKind::FLOAT: {
                    MAYBE(num, num_of(ctx, ctx.type));
                    return Result(int_literal(num, "0", false));
                }
                case ebm::TypeKind::BOOL:
                    return Result("false");
                case ebm::TypeKind::DECODER_INPUT:
                    return Result("Bgn.no_input");
                case ebm::TypeKind::STRUCT: {
                    MAYBE(id, type.body.id());
                    return Result(format_value_name(ctx, from_weak(id)) + "__new ()");
                }
                case ebm::TypeKind::RECURSIVE_STRUCT:
                case ebm::TypeKind::OPTIONAL:
                case ebm::TypeKind::PTR:
                    return Result("None");
                case ebm::TypeKind::STRUCT_UNION: {
                    MAYBE(name, union_type_name(ctx, ctx.type));
                    return Result("Bgn_t." + name + ".Unset");
                }
                case ebm::TypeKind::VARIANT:
                    if (auto desc = type.body.variant_desc()) {
                        MAYBE(held, variant_held_type(ctx, *desc));
                        if (held) {
                            return as_DEFAULT_VALUE(ctx, *held);
                        }
                    }
                    {
                        MAYBE(v, ocaml_variant(ctx, ctx.type));
                        if (v->members.empty()) {
                            return unexpect_error("ebm2ocaml: the default value of a union without members");
                        }
                        MAYBE(first, as_DEFAULT_VALUE(ctx, v->member_types[0]));
                        return Result(std::format("(Bgn_t.{}.V0 {})", v->name, atom(first.to_string())));
                    }
                case ebm::TypeKind::ARRAY: {
                    MAYBE(length, type.body.length());
                    MAYBE(elem, type.body.element_type());
                    if (is_bytes_type(ctx, ctx.type)) {
                        if (length.value() == 0) {
                            return Result("Stdlib.Bytes.empty");
                        }
                        return Result(std::format("(Stdlib.Bytes.make {} '\\000')", length.value()));
                    }
                    if (length.value() == 0) {
                        return Result("[||]");
                    }
                    MAYBE(elem_default, as_DEFAULT_VALUE(ctx, elem));
                    return CODE("(Stdlib.Array.init ", std::to_string(length.value()), " (fun _ -> ", elem_default.to_writer(), "))");
                }
                case ebm::TypeKind::VECTOR:
                    if (is_bytes_type(ctx, ctx.type)) {
                        return Result("Stdlib.Bytes.empty");
                    }
                    return Result("[||]");
                case ebm::TypeKind::ENCODER_RETURN:
                case ebm::TypeKind::DECODER_RETURN:
                case ebm::TypeKind::VOID:
                    return Result("()");
                default:
                    return unexpect_error("ebm2ocaml: no default value of a type of kind {}", to_string(type.body.kind));
            }
        };

        // An enum is a module of int constants: a value that is not of a member is kept as it is
        config.enum_decl_visitor = [](Context_Statement_ENUM_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto name = ctx.identifier();
            MAYBE(num, num_of(ctx, ctx.enum_decl.base_type));
            CodeWriter w;
            w.writeln("module ", name, " = struct");
            {
                auto scope = w.indent_scope();
                w.writeln("type t = ", num == Num::int64 ? "int64" : "int");
                for (auto& m : ctx.enum_decl.members.container) {
                    MAYBE(v, enum_member_value(ctx, m));
                    bool negative = !v.empty() && v.front() == '-';
                    w.writeln("let ", ctx.identifier(m), " : t = ", int_literal(num, negative ? v.substr(1) : v, negative));
                }
            }
            w.writeln("end");
            ctx.config().enum_decls.push_back(w.to_string());
            return Result{};
        };

        // A format: its record type goes to Bgn_t, its functions to the `let rec`, and its public
        // module after all of them
        config.struct_decl_custom = [](Context_Statement_STRUCT_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (!ctx.config().written_structs.insert(get_id(ctx.item_id)).second) {
                return Result{};
            }
            const auto name = std::string(ctx.identifier());
            const auto value_name = format_value_name(ctx, ctx.item_id);
            const auto mod = type_module(ctx, ctx.item_id);
            struct Field {
                std::string name;
                std::string type;
                std::string init;
            };
            std::vector<Field> fields;
            MAYBE_VOID(collected, handle_fields(ctx, ctx.struct_decl.fields, true, [&](auto&& field_ref, auto&& field) -> expected<void> {
                auto decl = field.body.field_decl();
                if (!decl || decl->is_state_variable()) {
                    return {};
                }
                MAYBE(type, ctx.visit(decl->field_type));
                MAYBE(init, as_DEFAULT_VALUE(ctx, decl->field_type));
                MAYBE(fixed, fixed_initial_value(ctx, field_ref));
                fields.push_back(Field{std::string(ctx.identifier(field_ref)), type.to_string(), fixed ? *fixed : init.to_string()});
                return {};
            }));
            std::string record;
            std::string make;
            if (fields.empty()) {
                record = "Empty";
                make = mod + ".Empty";
            }
            else {
                record = "{\n";
                make = "{ ";
                bool first = true;
                for (auto& f : fields) {
                    record += std::format("      mutable {} : {};\n", f.name, f.type);
                    make += std::format("{}{}{} = {}", first ? "" : "; ", first ? mod + "." : "", f.name, f.init);
                    first = false;
                }
                record += "    }";
                make += " }";
            }
            ctx.config().type_decls.push_back(std::format("{} : sig\n  type t = {}\nend = {}", name, record, name));
            ctx.config().function_decls.push_back(std::format("{}__new () : {}.t =\n  {}", value_name, mod, make));
            // the formats written inside this one
            MAYBE_VOID(nested, visit_nested_types(ctx, ctx.struct_decl, [](auto&&) -> expected<void> { return {}; }));
            // the functions go to function_decls by themselves
            CodeWriter ignored;
            MAYBE_VOID(methods, emit_struct_methods(ctx, ignored));
            if (ctx.struct_decl.has_related_variant()) {
                return Result{};
            }
            CodeWriter w;
            w.writeln("module ", name, " = struct");
            {
                auto scope = w.indent_scope();
                if (fields.empty()) {
                    w.writeln("type t = ", mod, ".t = Empty");
                }
                else {
                    w.writeln("type t = ", mod, ".t = {");
                    for (auto& f : fields) {
                        w.indent_writeln("mutable ", f.name, " : ", f.type, ";");
                    }
                    w.writeln("}");
                }
                w.writeln();
                w.writeln("let create : unit -> t = ", value_name, "__new");
                MAYBE(entries, public_codec_entries(ctx));
                if (auto& decode = entries.decode) {
                    if (!decode->extra_params.empty()) {
                        return unexpect_error("ebm2ocaml: a decode with parameters is not supported yet");
                    }
                    auto fn = function_value_name(ctx, decode->fn);
                    w.writeln();
                    w.writeln("(* decode ~pos data: the value and the position after it *)");
                    w.writeln("let decode ?(pos = 0) (data : string) : (t * int, Bgn.error) result =");
                    w.indent_writeln("Bgn.decode (fun i -> let v = create () in ", fn, " v i; v) pos data");
                    w.writeln();
                    w.writeln("let decode_exn ?(pos = 0) (data : string) : t * int =");
                    w.indent_writeln("match decode ~pos data with Ok v -> v | Error e -> raise (Bgn.Failed e)");
                }
                for (auto& encode : entries.encodes) {
                    if (!encode.extra_params.empty()) {
                        return unexpect_error("ebm2ocaml: an encode with parameters is not supported yet");
                    }
                    auto fn = function_value_name(ctx, encode.fn);
                    w.writeln();
                    w.writeln("(* ", encode.name, "_to buffer v: the bytes of v after those in the buffer *)");
                    w.writeln("let ", encode.name, "_to (o : Stdlib.Buffer.t) (v : t) : (unit, Bgn.error) result =");
                    w.indent_writeln("Bgn.encode (fun o -> ", fn, " v o) o");
                    w.writeln();
                    w.writeln("let ", encode.name, " (v : t) : (string, Bgn.error) result =");
                    w.indent_writeln("let o = Stdlib.Buffer.create 64 in");
                    w.indent_writeln("match ", encode.name, "_to o v with Ok () -> Ok (Stdlib.Buffer.contents o) | Error e -> Error e");
                    w.writeln();
                    w.writeln("let ", encode.name, "_exn (v : t) : string =");
                    w.indent_writeln("match ", encode.name, " v with Ok s -> s | Error e -> raise (Bgn.Failed e)");
                }
                MAYBE_VOID(methods_, public_methods(ctx, w));
            }
            w.writeln("end");
            ctx.config().public_modules.push_back(w.to_string());
            return Result{};
        };

        config.program_decl_custom = [](Context_Statement_PROGRAM_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            for (auto& stmt_ref : ctx.block.container) {
                MAYBE(d, ctx.visit(stmt_ref));
                if (!d.to_string().empty()) {
                    return unexpect_error("ebm2ocaml: a statement of the program that is not a declaration: {}", d.to_string());
                }
            }
            auto& c = ctx.config();
            CodeWriter w;
            write_generated_banner(ctx, w, "(*", " *)");
            // ADR 0077: the warnings of the things that are not used are left out, the others are not
            w.writeln("[@@@warning \"-26-27-32-33-35-37-39-69\"]");
            w.writeln();
            w.write_unformatted(std::string(ocaml_runtime));
            w.writeln();
            for (auto& e : c.enum_decls) {
                w.write_unformatted(e);
                w.writeln();
            }
            if (!c.type_decls.empty()) {
                w.writeln("module Bgn_t = struct");
                bool first = true;
                for (auto& t : c.type_decls) {
                    w.write_unformatted(first ? "  module rec " : "  and ");
                    first = false;
                    // indent the lines after the first
                    std::string indented;
                    // in Bgn_t, the types are named without it
                    std::string inside = t;
                    for (size_t at; (at = inside.find("Bgn_t.")) != std::string::npos;) {
                        inside.erase(at, 6);
                    }
                    for (char ch : inside) {
                        indented += ch;
                        if (ch == '\n') {
                            indented += "  ";
                        }
                    }
                    w.write_unformatted(indented);
                    w.write_unformatted("\n");
                }
                w.writeln("end");
                w.writeln();
            }
            for (auto& g : c.global_decls) {
                w.write_unformatted(g);
                w.writeln();
            }
            bool first = true;
            for (auto& f : c.function_decls) {
                w.write_unformatted(first ? "let rec " : "and ");
                first = false;
                w.write_unformatted(f);
                w.write_unformatted("\n\n");
            }
            for (auto& m : c.public_modules) {
                w.write_unformatted(m);
                w.writeln();
            }
            return w;
        };
    }

}  // namespace CODEGEN_NAMESPACE
