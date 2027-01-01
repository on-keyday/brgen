/*license*/
#pragma once
#include <algorithm>
#include <cctype>
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // Without the parentheses around all of it; those of `(if A then B else C)` are a part of it
    inline std::string no_paren(std::string text) {
        return text.starts_with("(if ") ? text : tidy_condition_brace(std::move(text));
    }

    // ---- names ----

    inline std::string ada_lower(std::string_view s) {
        std::string r(s);
        std::ranges::transform(r, r.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return r;
    }

    // The names that nothing of a .bgn can have: the words of Ada, and what the generated code
    // itself calls without the name of a package
    inline const std::unordered_set<std::string>& ada_reserved() {
        static const std::unordered_set<std::string> words = {
            "abort", "abs", "abstract", "accept", "access", "aliased", "all", "and", "array", "at", "begin", "body",
            "case", "constant", "declare", "delay", "delta", "digits", "do", "else", "elsif", "end", "entry",
            "exception", "exit", "for", "function", "generic", "goto", "if", "in", "interface", "is", "limited",
            "loop", "mod", "new", "not", "null", "of", "or", "others", "out", "overriding", "package", "parallel",
            "pragma", "private", "procedure", "protected", "raise", "range", "record", "rem", "renames", "requeue",
            "return", "reverse", "select", "separate", "some", "subtype", "synchronized", "tagged", "task",
            "terminate", "then", "type", "until", "use", "when", "while", "with", "xor",
            "bgn", "ada", "standard", "boolean", "true", "false", "natural", "positive", "integer", "string",
            "constraint_error", "program_error", "storage_error"};
        return words;
    }

    // The names of the parameters that are the same in every format. A type of such a name is
    // written with the name of the package in front, because the parameter hides it.
    inline bool is_parameter_name(const std::string& lower) {
        static const std::unordered_set<std::string> names = {"self", "data", "input", "output", "st", "value", "done", "result"};
        return names.contains(lower);
    }

    // src_port -> Src_Port. No underscore at the ends and no two of them together, which Ada refuses.
    inline std::string ada_case(std::string_view raw, std::string_view none = "Item") {
        std::string r;
        bool start = true;
        for (unsigned char c : raw) {
            if (c == '_') {
                start = true;
                continue;
            }
            if (start && !r.empty()) {
                r += '_';
            }
            if (c >= 0x80 || !std::isalnum(c)) {
                r += std::format("X{:02x}", c);
            }
            else {
                r += start ? char(std::toupper(c)) : char(c);
            }
            start = false;
        }
        if (r.empty()) {
            return std::string(none);
        }
        if (std::isdigit(static_cast<unsigned char>(r[0]))) {
            r = "N" + r;
        }
        return r;
    }

    // name, name_2, name_3 ...: the first that is not taken (Ada does not tell a from A)
    inline std::string ada_unique(const std::string& name, auto&& taken) {
        std::string r = name;
        for (size_t i = 2; ada_reserved().contains(ada_lower(r)) || taken(ada_lower(r)); i++) {
            r = std::format("{}_{}", name, i);
        }
        return r;
    }

    std::string claim_global(auto&& ctx, const std::string& name) {
        auto& used = ctx.config().global_names;
        auto r = ada_unique(name, [&](const std::string& n) { return used.contains(n); });
        used.insert(ada_lower(r));
        return r;
    }

    // An expression can name a statement by an alias of it
    void set_ada_name(auto&& ctx, ebm::StatementRef ref, const std::string& name) {
        auto stmt = ctx.get(ref);
        const auto id = stmt ? stmt->id : ref;
        ctx.module().directly_map_statement_identifier(id, std::string(name));
        if (auto it = ctx.config().alias_refs.find(get_id(id)); it != ctx.config().alias_refs.end()) {
            for (auto& alias : it->second) {
                ctx.module().directly_map_statement_identifier(alias, std::string(name));
            }
        }
    }

    // The name of a variable. Two declarations that look the same are one statement: only the alias
    // tells which of the two an expression means.
    void set_local_name(auto&& ctx, ebm::StatementRef ref, const std::string& name) {
        ctx.module().directly_map_statement_identifier(ref, std::string(name));
    }

    std::uint64_t canonical_id(auto&& ctx, ebm::StatementRef ref) {
        auto stmt = ctx.get(ref);
        return get_id(stmt ? stmt->id : ref);
    }

    // The name in the .bgn, without what set_ada_name gave
    std::string raw_name(auto&& ctx, ebm::StatementRef ref) {
        auto ident = ctx.module().get_identifier(ref);
        return ident ? ident->body.data : std::string{};
    }

    // ---- the declarations of a function ----

    std::string new_local(auto&& ctx, const std::string& name) {
        auto& config = ctx.config();
        auto r = ada_unique(name, [&](const std::string& n) {
            return config.fn.names.contains(n) || config.global_names.contains(n) || config.method_names.contains(n) || is_parameter_name(n);
        });
        config.fn.names.insert(ada_lower(r));
        return r;
    }

    ebmgen::expected<void> declare_local(auto&& ctx, std::string declaration) {
        if (ctx.config().fn.scopes.empty()) {
            return ebmgen::unexpect_error("a variable outside of a function: {}", declaration);
        }
        ctx.config().fn.scopes.back().push_back(std::move(declaration));
        return {};
    }

    // The statements that f gives, in a block of their own if they have variables
    ebmgen::expected<CodeWriter> in_block(auto&& ctx, auto&& f) {
        ctx.config().fn.scopes.emplace_back();
        ebmgen::expected<CodeWriter> body = f();
        auto decls = std::move(ctx.config().fn.scopes.back());
        ctx.config().fn.scopes.pop_back();
        if (!body) {
            return ebmgen::unexpect_error(std::move(body.error()));
        }
        CodeWriter w;
        if (decls.empty()) {
            if (body->empty()) {
                w.writeln("null;");
                return w;
            }
            return body;
        }
        w.writeln("declare");
        for (auto& d : decls) {
            w.indent_writeln(d);
        }
        w.writeln("begin");
        {
            auto scope = w.indent_scope();
            if (body->empty()) {
                w.writeln("null;");
            }
            w.write(*body);
        }
        w.writeln("end;");
        return w;
    }

    ebmgen::expected<CodeWriter> visit_in_block(auto&& ctx, ebm::StatementRef ref) {
        return in_block(ctx, [&]() -> ebmgen::expected<CodeWriter> {
            MAYBE(r, ctx.visit(ref));
            return r.to_writer();
        });
    }

    // Statements that an expression needs before the statement it is in
    ebmgen::expected<void> before_statement(auto&& ctx, auto&&... line) {
        MAYBE(w, ctx.get_writer());
        w.get().writeln(line...);
        return {};
    }

    // The variable that counts a loop: the loop runs while it is less than something, its last step
    // adds 1 to it, and nothing else in the loop assigns it. Empty for any other loop.
    inline std::string counter_of_loop(std::string_view condition, std::string_view step, std::string_view body) {
        const auto less = condition.find(" < ");
        if (less == std::string_view::npos || condition.find(" or else ") != std::string_view::npos) {
            return "";
        }
        const std::string name(condition.substr(0, less));
        const auto is_name = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
        if (name.empty() || !std::ranges::all_of(name, is_name)) {
            return "";
        }
        while (!step.empty() && std::isspace(static_cast<unsigned char>(step.back()))) {
            step.remove_suffix(1);
        }
        if (step != std::format("{} := {} + 1;", name, name)) {
            return "";
        }
        // an assignment, or another variable with the name
        for (auto at = body.find(name); at != std::string_view::npos; at = body.find(name, at + 1)) {
            const auto end = at + name.size();
            if ((at > 0 && is_name(body[at - 1])) || (end < body.size() && is_name(body[end]))) {
                continue;
            }
            if (body.substr(end).starts_with(" :")) {
                return "";
            }
        }
        return name;
    }

    // ---- failures ----

    inline std::string ada_string(std::string_view s) {
        std::string r = "\"";
        for (unsigned char c : s) {
            if (c == '"') {
                r += "\"\"";
            }
            else if (c >= 0x20 && c < 0x7f) {
                r += char(c);
            }
            else {
                r += std::format("\\x{:02x}", c);
            }
        }
        return r + "\"";
    }

    // The name of the constant of a text of an error
    std::string error_constant(auto&& ctx, std::string_view text) {
        auto& texts = ctx.config().messages;
        auto it = std::ranges::find(texts, text);
        const auto index = it - texts.begin();
        if (it == texts.end()) {
            texts.push_back(std::string(text));
        }
        return std::format("Bgn_Message_{}'Access", index + 1);
    }

    std::string_view error_kind_name(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "Short_Input";
            case ebm::ErrorKind::INVALID:
                return "Invalid";
            case ebm::ErrorKind::VALUE:
                return "Bad_Value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "Short_Output";
            case ebm::ErrorKind::UNSUPPORTED:
                return "Unsupported";
            default:
                return "Unspecified";
        }
    }

    // The statements that end this function with an error (ADR 0074)
    ebmgen::expected<CodeWriter> fail_with(auto&& ctx, ebm::ErrorKind kind, std::string_view path, std::string_view message) {
        auto& config = ctx.config();
        if (config.fn.mode != FnMode::codec && config.fn.mode != FnMode::fallible) {
            return ebmgen::unexpect_error("an error in a function that has no way to give it: {}", message);
        }
        CodeWriter w;
        w.writeln("St := (Ok => False, Kind => Bgn.", error_kind_name(kind), ", Path => ", path.empty() ? "null" : error_constant(ctx, path),
                  ", Message => ", error_constant(ctx, message), ", others => <>);");
        w.writeln("return;");
        return w;
    }

    ebmgen::expected<CodeWriter> fail_if(auto&& ctx, std::string_view condition, ebm::ErrorKind kind, std::string_view path, std::string_view message) {
        MAYBE(fail, fail_with(ctx, kind, path, message));
        CodeWriter w;
        w.writeln("if ", condition, " then");
        {
            auto scope = w.indent_scope();
            w.write(fail);
        }
        w.writeln("end if;");
        return w;
    }

    // After a call that sets St. path: of what the runtime read or wrote; a decode or an encode of
    // another format has said its own
    ebmgen::expected<void> check_status(auto&& ctx, auto& w, std::string_view path = "") {
        if (ctx.config().fn.mode != FnMode::codec && ctx.config().fn.mode != FnMode::fallible) {
            return ebmgen::unexpect_error("a call that can fail, in a function that has no way to give the failure");
        }
        w.writeln("if not St.Ok then");
        if (!path.empty()) {
            w.indent_writeln("St.Path := ", error_constant(ctx, path), ";");
        }
        w.indent_writeln("return;");
        w.writeln("end if;");
        return {};
    }

    // The path of the field that a subrange is read into or written from
    ebmgen::expected<std::string> range_field_error_path(auto&& ctx, const ebm::SubByteRange& range) {
        for (auto& stmt : ctx.module().module().statements) {
            const ebm::IOData* io = stmt.body.read_data() ? stmt.body.read_data() : stmt.body.write_data();
            if (io && get_id(io->io_ref) == get_id(range.io_ref)) {
                return ebmcodegen::util::io_error_path(ctx, from_weak(io->field));
            }
        }
        return std::string();
    }

    // Is a length made of the number of the bytes that are left in the input?
    bool is_of_remaining_bytes(auto&& ctx, ebm::ExpressionRef ref, size_t depth = 0) {
        auto expr = ctx.get(ref);
        if (!expr || depth > 16) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::GET_REMAINING_BYTES) {
            return true;
        }
        if (auto id = expr->body.id(); id && expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
            auto variable = ctx.template get_field<"var_decl">(from_weak(*id));
            return variable && !is_nil(variable->initial_value) && is_of_remaining_bytes(ctx, variable->initial_value, depth + 1);
        }
        if (auto cast = expr->body.type_cast_desc()) {
            return is_of_remaining_bytes(ctx, cast->source_expr, depth + 1);
        }
        auto left = expr->body.left();
        auto right = expr->body.right();
        return (left && is_of_remaining_bytes(ctx, *left, depth + 1)) || (right && is_of_remaining_bytes(ctx, *right, depth + 1));
    }

    // The bytes of a field that is read up to the end of the input (`[..]`): more bytes can come
    // if they can come in that input (ADR 0074)
    bool is_read_to_end(auto&& ctx, ebm::ExpressionRef bytes) {
        auto field = ctx.template get_field<"member.body.id">(bytes);
        if (!field) {
            return false;
        }
        for (auto& stmt : ctx.module().module().statements) {
            auto read = stmt.body.read_data();
            if (!read || canonical_id(ctx, from_weak(read->field)) != canonical_id(ctx, from_weak(*field))) {
                continue;
            }
            if (auto size = read->size.ref(); size && is_of_remaining_bytes(ctx, *size)) {
                return true;
            }
        }
        return false;
    }

    // ---- types ----

    enum class ValueKind {
        unsigned_int,
        signed_int,
        real,
        boolean,
        other,
    };

    struct ValueType {
        ValueKind kind = ValueKind::other;
        std::uint64_t bits = 0;  // of the storage: 8, 16, 32 or 64
        ebm::TypeRef type;       // without the optional, the pointer and the union of one common type around it
        ebm::TypeKind type_kind{};
        bool is_int() const {
            return kind == ValueKind::unsigned_int || kind == ValueKind::signed_int;
        }
    };

    inline std::uint64_t storage_bits(std::uint64_t bits) {
        return bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64;
    }

    inline std::string int_name(ValueKind kind, std::uint64_t bits) {
        return std::format("Bgn.{}{}", kind == ValueKind::signed_int ? "I" : "U", bits);
    }

    ebmgen::expected<ValueType> value_type(auto&& ctx, ebm::TypeRef ref) {
        MAYBE(type, ctx.get(ref));
        ValueType r{.type = ref, .type_kind = type.body.kind};
        switch (type.body.kind) {
            case ebm::TypeKind::OPTIONAL: {
                MAYBE(inner, type.body.inner_type());
                return value_type(ctx, inner);
            }
            case ebm::TypeKind::PTR: {
                MAYBE(inner, type.body.pointee_type());
                return value_type(ctx, inner);
            }
            case ebm::TypeKind::VARIANT: {
                MAYBE(desc, type.body.variant_desc());
                if (!is_nil(desc.common_type)) {
                    return value_type(ctx, desc.common_type);
                }
                return r;
            }
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT: {
                MAYBE(size, type.body.size());
                if (size.value() > 64) {
                    return ebmgen::unexpect_error("an integer of {} bits is not supported", size.value());
                }
                r.kind = type.body.kind == ebm::TypeKind::INT ? ValueKind::signed_int : ValueKind::unsigned_int;
                r.bits = storage_bits(size.value());
                return r;
            }
            case ebm::TypeKind::USIZE:
                r.kind = ValueKind::unsigned_int;
                r.bits = 64;
                return r;
            case ebm::TypeKind::ENUM: {
                auto base = type.body.base_type();
                if (!base || is_nil(*base)) {
                    r.kind = ValueKind::unsigned_int;
                    r.bits = 64;
                    return r;
                }
                MAYBE(base_type, value_type(ctx, *base));
                r.kind = base_type.kind;
                r.bits = base_type.bits;
                return r;
            }
            case ebm::TypeKind::FLOAT: {
                MAYBE(size, type.body.size());
                r.kind = ValueKind::real;
                r.bits = size.value() <= 32 ? 32 : 64;
                return r;
            }
            case ebm::TypeKind::BOOL:
            case ebm::TypeKind::PROPERTY_SETTER_RETURN:
                r.kind = ValueKind::boolean;
                return r;
            default:
                return r;
        }
    }

    ebmgen::expected<std::string> ada_type(auto&& ctx, ebm::TypeRef ref);

    // `Foo_Vectors.Vector` -> `Foo_Vector`, `Bgn.U16` -> `U16`: for the name of a type made of it
    inline std::string type_stem(std::string name) {
        if (name.ends_with("s.Vector")) {
            name = name.substr(0, name.size() - 8);
        }
        if (auto dot = name.rfind('.'); dot != std::string::npos) {
            name = name.substr(dot + 1);
        }
        return name;
    }

    // The name of the struct of a type, as a type
    std::string struct_type_name(auto&& ctx, ebm::StatementRef ref) {
        std::string name = ctx.identifier(ref);
        if (is_parameter_name(ada_lower(name))) {
            return ctx.config().package_name + "." + name;
        }
        return name;
    }

    // The package of the vectors with elements of the type
    ebmgen::expected<std::string> vector_package(auto&& ctx, ebm::TypeRef element) {
        MAYBE(elem, value_type(ctx, element));
        MAYBE(name, ada_type(ctx, element));
        if (name == "Bgn.U8") {
            return std::string("Bgn.Byte_Vectors");
        }
        auto& config = ctx.config();
        MAYBE(elem_type, ctx.get(elem.type));
        if (elem_type.body.kind == ebm::TypeKind::STRUCT || elem_type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            MAYBE(id, elem_type.body.id());
            if (config.recursive_structs.contains(canonical_id(ctx, from_weak(id)))) {
                return config.made_types["vectors of " + name];
            }
        }
        const auto key = "vectors of " + name;
        if (auto it = config.made_types.find(key); it != config.made_types.end()) {
            return it->second;
        }
        const auto package = claim_global(ctx, type_stem(name) + "_Vectors");
        // an element that is not flat has memory of its own
        const bool flat = elem.kind != ValueKind::other;
        config.types.writeln("package ", package, " is new Bgn.", flat ? "Vectors" : "Object_Vectors", " (", name, ");");
        config.types.writeln();
        config.made_types[key] = package;
        return package;
    }

    // An array of values of a format in that format: its type is not complete there, so the elements
    // are in a vector, which the decoder gives its length
    ebmgen::expected<bool> is_recursive_array(auto&& ctx, const ValueType& array) {
        if (array.type_kind != ebm::TypeKind::ARRAY) {
            return false;
        }
        MAYBE(type, ctx.get(array.type));
        MAYBE(element, ctx.get(*type.body.element_type()));
        return element.body.kind == ebm::TypeKind::RECURSIVE_STRUCT;
    }

    // A record with a discriminant that says which of the types it holds
    ebmgen::expected<std::string> union_type(auto&& ctx, ebm::TypeRef ref, const ebm::VariantDesc& desc, ebm::WeakStatementRef related_field = {}) {
        auto& config = ctx.config();
        MAYBE(type, ctx.get(ref));
        const auto key = std::format("union {}", get_id(type.id));
        if (auto it = config.made_types.find(key); it != config.made_types.end()) {
            return it->second;
        }
        std::vector<std::string> arms;
        for (auto& member : desc.members.container) {
            MAYBE(arm, ada_type(ctx, member));
            arms.push_back(std::move(arm));
        }
        std::string stem;
        if (auto field = ctx.template get_field<"field_decl">(from_weak(related_field)); field && !is_nil(field->parent_struct)) {
            MAYBE(format, parent_struct_to_parent_format(ctx, from_weak(field->parent_struct)));
            stem = std::string(ctx.identifier(format));
            if (auto raw = raw_name(ctx, from_weak(related_field)); !raw.empty()) {
                stem += "_" + ada_case(raw);
            }
            stem += "_";
        }
        const auto name = claim_global(ctx, stem + "Union");
        auto& w = config.types;
        w.writeln("--  Kind says which arm is there, 0 none");
        w.writeln("type ", name, " (Kind : Bgn.U16 := 0) is record");
        {
            auto scope = w.indent_scope();
            w.writeln("case Kind is");
            {
                auto scope2 = w.indent_scope();
                for (size_t i = 0; i < arms.size(); i++) {
                    w.writeln("when ", std::to_string(i + 1), " =>");
                    MAYBE(kind, value_type(ctx, desc.members.container[i]));
                    MAYBE(init, component_default(ctx, kind));
                    w.indent_writeln(std::format("Arm_{} : {}{};", i + 1, arms[i], init));
                }
                w.writeln("when others =>");
                w.indent_writeln("null;");
            }
            w.writeln("end case;");
        }
        w.writeln("end record;");
        w.writeln();
        config.made_types[key] = name;
        return name;
    }

    // ` := 0` for a component that has no default of its own
    ebmgen::expected<std::string> component_default(auto&& ctx, const ValueType& type) {
        switch (type.kind) {
            case ValueKind::unsigned_int:
            case ValueKind::signed_int:
                return std::string(" := 0");
            case ValueKind::real:
                return std::string(" := 0.0");
            case ValueKind::boolean:
                return std::string(" := False");
            default:
                break;
        }
        if (type.type_kind == ebm::TypeKind::ARRAY) {
            MAYBE(array, ctx.get(type.type));
            MAYBE(element, value_type(ctx, *array.body.element_type()));
            MAYBE(inner, component_default(ctx, element));
            if (!inner.empty()) {
                return std::format(" := (others => {})", inner.substr(4));
            }
        }
        return std::string{};
    }

    ebmgen::expected<std::string> ada_type(auto&& ctx, ebm::TypeRef ref) {
        if (is_nil(ref)) {
            return std::string{};
        }
        MAYBE(value, value_type(ctx, ref));
        MAYBE(type, ctx.get(value.type));
        auto& config = ctx.config();
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:
                return int_name(value.kind, value.bits);
            case ebm::TypeKind::FLOAT:
                return std::format("Bgn.F{}", value.bits);
            case ebm::TypeKind::BOOL:
            case ebm::TypeKind::PROPERTY_SETTER_RETURN:
                return std::string("Boolean");
            case ebm::TypeKind::ENUM:
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                MAYBE(id, type.body.id());
                return struct_type_name(ctx, from_weak(id));
            }
            case ebm::TypeKind::VECTOR: {
                MAYBE(element, type.body.element_type());
                MAYBE(package, vector_package(ctx, element));
                return package == "Bgn.Byte_Vectors" ? std::string("Bgn.Byte_Vector") : package + ".Vector";
            }
            case ebm::TypeKind::ARRAY: {
                MAYBE(element, type.body.element_type());
                MAYBE(length, type.body.length());
                MAYBE(element_name, ada_type(ctx, element));
                MAYBE(recursive, is_recursive_array(ctx, value));
                if (recursive) {
                    MAYBE(package, vector_package(ctx, element));
                    return package + ".Vector";
                }
                const auto key = std::format("array of {} {}", length.value(), element_name);
                if (auto it = config.made_types.find(key); it != config.made_types.end()) {
                    return it->second;
                }
                const auto range = length.value() == 0 ? std::string("1 .. 0") : std::format("0 .. {}", length.value() - 1);
                std::string name;
                if (element_name == "Bgn.U8") {
                    name = claim_global(ctx, std::format("Bytes_{}", length.value()));
                    config.types.writeln("subtype ", name, " is Bgn.Bytes (", range, ");");
                }
                else {
                    name = claim_global(ctx, std::format("{}_Array_{}", type_stem(element_name), length.value()));
                    config.types.writeln("type ", name, " is array (Natural range ", range, ") of ", element_name, ";");
                }
                config.types.writeln();
                config.made_types[key] = name;
                return name;
            }
            case ebm::TypeKind::STRUCT_UNION: {
                MAYBE(desc, type.body.struct_union_desc());
                return union_type(ctx, value.type, desc.variant_desc, desc.related_field);
            }
            case ebm::TypeKind::VARIANT: {
                MAYBE(desc, type.body.variant_desc());
                return union_type(ctx, value.type, desc);
            }
            case ebm::TypeKind::ENCODER_INPUT:
                return std::string("Bgn.Byte_Vector");
            case ebm::TypeKind::DECODER_INPUT:
                return std::string("Bgn.Cursor");
            case ebm::TypeKind::VOID:
            case ebm::TypeKind::ENCODER_RETURN:
            case ebm::TypeKind::DECODER_RETURN:
                return std::string{};
            default:
                return ebmgen::unexpect_error("unsupported type: {}", to_string(type.body.kind));
        }
    }

    // A field that has a value of its own format in it is a vector of 0 or 1 elements
    ebmgen::expected<bool> is_boxed(auto&& ctx, ebm::TypeRef ref) {
        MAYBE(type, ctx.get(ref));
        return type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT;
    }

    // ---- values ----

    // 5, (-1), 1.5: such a text has no type of its own
    inline bool is_literal_text(std::string_view s) {
        return !s.empty() && std::ranges::all_of(s, [](unsigned char c) { return std::isdigit(c) || c == ' ' || c == '(' || c == ')' || c == '-' || c == '.'; });
    }

    inline std::string typed(const std::string& text, std::string_view type) {
        return is_literal_text(text) ? std::format("{}'({})", type, text) : text;
    }

    inline std::string drop_all(std::string text) {
        if (text.ends_with(".all")) {
            text.resize(text.size() - 4);
        }
        return text;
    }

    inline std::string int128_text(__int128 v) {
        if (v == 0) {
            return "0";
        }
        const bool negative = v < 0;
        std::string digits;
        while (v != 0) {
            const int d = int(v % 10);
            digits.insert(digits.begin(), char('0' + (d < 0 ? -d : d)));
            v /= 10;
        }
        return negative ? "(-" + digits + ")" : digits;
    }

    inline __int128 int128_of(std::string_view literal) {
        __int128 v = 0;
        bool negative = false;
        for (char c : literal) {
            if (c == '-') {
                negative = !negative;
            }
            else if (c >= '0' && c <= '9') {
                v = v * 10 + (c - '0');
            }
        }
        return negative ? -v : v;
    }

    // One integer literal, and not an expression of some
    inline bool is_int_literal_text(std::string_view s) {
        if (!is_literal_text(s) || s.find('.') != std::string_view::npos) {
            return false;
        }
        bool digits = false, ended = false;
        for (char c : s) {
            const bool d = c >= '0' && c <= '9';
            if (d && ended) {
                return false;
            }
            if (!d && digits) {
                ended = true;
                if (c == '-') {
                    return false;
                }
            }
            digits = digits || d;
        }
        return digits;
    }

    // The low bits of an integer as an integer of another type
    inline std::string int_to_int(const std::string& text, ValueKind from, std::uint64_t from_bits, ValueKind to, std::uint64_t to_bits, const std::string& to_name) {
        if (is_int_literal_text(text)) {
            auto v = int128_of(text);
            const __int128 size = __int128(1) << to_bits;
            v %= size;
            if (v < 0) {
                v += size;
            }
            if (to == ValueKind::signed_int && v >= size / 2) {
                v -= size;
            }
            return int128_text(v);
        }
        const auto inside = text.starts_with("(") && text.ends_with(")") ? no_paren(text) : text;
        if (to == ValueKind::unsigned_int) {
            const bool fits = from == ValueKind::unsigned_int && from_bits <= to_bits;
            return std::format("{}{} ({})", to_name, fits ? "" : "'Mod", inside);
        }
        const bool fits = from == ValueKind::signed_int ? from_bits <= to_bits : from_bits < to_bits;
        if (fits) {
            return std::format("{} ({})", to_name, inside);
        }
        const auto converted = std::format("Bgn.To_I{0} (Bgn.U{0}'Mod ({1}))", to_bits, inside);
        return to_name == int_name(to, to_bits) ? converted : std::format("{} ({})", to_name, converted);
    }

    ebmgen::expected<std::string> convert(auto&& ctx, const std::string& text, ebm::TypeRef from_ref, ebm::TypeRef to_ref) {
        if (is_nil(from_ref) || is_nil(to_ref)) {
            return text;
        }
        MAYBE(from, value_type(ctx, from_ref));
        MAYBE(to, value_type(ctx, to_ref));
        MAYBE(from_name, ada_type(ctx, from.type));
        MAYBE(to_name, ada_type(ctx, to.type));
        if (to.is_int() && from.is_int()) {
            if (from_name == to_name && !is_int_literal_text(text)) {
                return text;
            }
            return int_to_int(text, from.kind, from.bits, to.kind, to.bits, to_name);
        }
        if (from_name == to_name) {
            return text;
        }
        if (to.is_int() && from.kind == ValueKind::boolean) {
            return std::format("{} (Bgn.To_Bit ({}))", to_name, text);
        }
        if (to.kind == ValueKind::boolean && from.is_int()) {
            return std::format("({} /= 0)", text);
        }
        if (to.kind == ValueKind::real && (from.kind == ValueKind::real || from.is_int())) {
            if (is_int_literal_text(text)) {
                return int128_text(int128_of(text)) + ".0";
            }
            return is_literal_text(text) ? text : std::format("{} ({})", to_name, text);
        }
        if (to_name == "Bgn.Byte_Vector" && (from.type_kind == ebm::TypeKind::ARRAY || text.starts_with("Bgn.Bytes'"))) {
            return std::format("Bgn.Byte_Vectors.To_Vector ({})", text);
        }
        if (from_name == "Bgn.Byte_Vector" && to.type_kind == ebm::TypeKind::ARRAY && !text.starts_with("Bgn.Bytes'")) {
            return std::format("Bgn.Byte_Vectors.To_Bytes ({})", text);
        }
        if (text.starts_with("Bgn.Bytes'") && to.type_kind == ebm::TypeKind::ARRAY) {
            return text;
        }
        return ebmgen::unexpect_error("unsupported conversion from {} to {}: {}", from_name, to_name, text);
    }

    // The value of an expression as one of the type
    ebmgen::expected<std::string> visit_as(auto&& ctx, ebm::ExpressionRef ref, ebm::TypeRef to) {
        MAYBE(value, ctx.visit(ref));
        MAYBE(from, effective_type(ctx, ref));
        return convert(ctx, value.to_string(), from, to);
    }

    // ---- the order of evaluation ----
    //
    // Ada leaves the order of the operands open, and the .bgn goes from left to right. A call that changes
    // something is a statement before the one it is in, in the order of the .bgn. What is left in the
    // expression is read after all of these calls: an operand before such a call is kept in a variable.

    // Calls f with each expression in the body, until it gives true
    bool any_expression_in(auto&& body, auto&& f) {
        bool found = false;
        body.visit([&](auto&& self, std::string_view name, auto&& value) -> void {
            using T = std::decay_t<decltype(value)>;
            if (found) {
                return;
            }
            if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                found = f(value);
            }
            else if constexpr (std::is_same_v<T, ebm::StatementRef> || std::is_same_v<T, ebm::WeakStatementRef> || std::is_same_v<T, ebm::TypeRef>) {
                // not evaluated here
            }
            else if constexpr (std::is_pointer_v<T>) {
                if (value) {
                    self(self, name, *value);
                }
            }
            else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                if constexpr (std::is_class_v<typename T::value_type>) {
                    for (auto& elem : value) {
                        self(self, name, elem);
                    }
                }
            }
            else if constexpr (requires { value.visit(self); }) {
                value.visit(self);
            }
        });
        return found;
    }

    // Does a call of the function change something that its caller can see?
    bool changes_something(auto&& ctx, const ebm::FunctionDecl& fn) {
        if (is_getter_func(fn.kind)) {
            return false;
        }
        if (fn.attribute.is_mutable() || fn.kind == ebm::FunctionKind::ENCODE || fn.kind == ebm::FunctionKind::DECODE || is_setter_func(fn.kind)) {
            return true;
        }
        return std::ranges::any_of(fn.params.container, [&](auto& ref) {
            auto param = ctx.template get_field<"param_decl">(ref);
            return param && ((param->is_state_variable() && param->is_mutated()) || param->is_runtime_state());
        });
    }

    std::optional<ebm::FunctionDecl> called_function(auto&& ctx, const ebm::ExpressionBody& call) {
        const auto callee = call.call_desc()->callee;
        auto function = ctx.template get_field<"member.body.id.func_decl">(callee);
        if (!function) {
            function = ctx.template get_field<"body.id.func_decl">(callee);
        }
        return function ? std::optional<ebm::FunctionDecl>(*function) : std::nullopt;
    }

    // Is there a call in the expression that changes something?
    bool has_effect(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = is_nil(ref) ? nullptr : ctx.get(ref);
        if (!expr) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::CALL) {
            if (auto function = called_function(ctx, expr->body); !function || changes_something(ctx, *function)) {
                return true;
            }
        }
        if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
            auto var = ctx.template get_field<"var_decl">(from_weak(*expr->body.id()));
            return var && var->is_reference() && has_effect(ctx, var->initial_value);
        }
        return any_expression_in(expr->body, [&](ebm::ExpressionRef inner) { return has_effect(ctx, inner); });
    }

    // Can a call give another value to what is left of the expression?
    bool can_be_changed(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = is_nil(ref) ? nullptr : ctx.get(ref);
        if (!expr) {
            return false;
        }
        switch (expr->body.kind) {
            case ebm::ExpressionKind::SELF:
            case ebm::ExpressionKind::GET_STREAM_OFFSET:
                return true;
            case ebm::ExpressionKind::CALL:
                if (auto function = called_function(ctx, expr->body); function && changes_something(ctx, *function)) {
                    return false;  // its result is in a variable already
                }
                break;
            case ebm::ExpressionKind::IDENTIFIER: {
                auto decl = ctx.get(from_weak(*expr->body.id()));
                if (!decl) {
                    return true;
                }
                auto is_whole = [&](ebm::TypeRef type) {
                    auto value = value_type(ctx, type);
                    return !value || value->kind == ValueKind::other;
                };
                if (auto param = decl->body.param_decl()) {
                    return param->is_state_variable() || param->is_runtime_state() || is_whole(param->param_type);
                }
                if (auto var = decl->body.var_decl()) {
                    if (var->is_reference()) {
                        return can_be_changed(ctx, var->initial_value);
                    }
                    return var->decl_kind() != ebm::VariableDeclKind::CONSTANT && is_whole(var->var_type);
                }
                return decl->body.field_decl() || decl->body.property_decl();
            }
            default:
                break;
        }
        return any_expression_in(expr->body, [&](ebm::ExpressionRef inner) { return can_be_changed(ctx, inner); });
    }

    // A new variable with the value, which is of the type
    ebmgen::expected<std::string> keep(auto&& ctx, const std::string& name, const std::string& type, std::string value) {
        const auto kept = new_local(ctx, name);
        MAYBE_VOID(declared, declare_local(ctx, std::format("{} : {};", kept, type)));
        MAYBE_VOID(written, before_statement(ctx, kept, " := ", no_paren(std::move(value)), ";"));
        return kept;
    }

    // The text of an operand that is evaluated before the one after it
    ebmgen::expected<std::string> keep_before(auto&& ctx, ebm::ExpressionRef ref, ebm::ExpressionRef after, const std::string& type, std::string text) {
        if (is_literal_text(text) || !has_effect(ctx, after) || !can_be_changed(ctx, ref)) {
            return text;
        }
        return keep(ctx, "Before", type, std::move(text));
    }

    // An object that an index, or an argument, comes after: the object is used later, but it is the one
    // that its own indices say now
    ebmgen::expected<std::string> visit_object(auto&& ctx, ebm::ExpressionRef ref, bool effect_after) {
        auto& keep_index = ctx.config().fn.keep_index;
        const bool outer = std::exchange(keep_index, keep_index || effect_after);
        auto visited = ctx.visit(ref);
        ctx.config().fn.keep_index = outer;
        MAYBE(object, std::move(visited));
        return object.to_string();
    }

    // What an expression is, and the statements that it needs before
    struct Apart {
        std::string text;
        CodeWriter before;
    };

    ebmgen::expected<Apart> visit_apart(auto&& ctx, auto&& visit) {
        auto add = ctx.add_writer();
        MAYBE(text, visit());
        MAYBE(before, ctx.get_writer());
        return Apart{text, std::move(before.get())};
    }

    // As a number of bytes, an index or an amount: a negative one is a very large one
    ebmgen::expected<std::string> visit_as_u64(auto&& ctx, ebm::ExpressionRef ref) {
        MAYBE(value, ctx.visit(ref));
        MAYBE(from_ref, effective_type(ctx, ref));
        MAYBE(from, value_type(ctx, from_ref));
        MAYBE(from_name, ada_type(ctx, from_ref));
        auto text = value.to_string();
        if (!from.is_int()) {
            return ebmgen::unexpect_error("not an integer: {}", text);
        }
        if (from_name == "Bgn.U64" && !is_int_literal_text(text)) {
            return text;
        }
        return int_to_int(text, from.kind, from.bits, ValueKind::unsigned_int, 64, "Bgn.U64");
    }

    ebmgen::expected<std::string> size_as_u64(auto&& ctx, const ebm::Size& size) {
        if (auto ref = size.ref()) {
            return visit_as_u64(ctx, *ref);
        }
        if (auto n = size.size()) {
            return std::to_string(n->value());
        }
        return ebmgen::unexpect_error("unsupported size: {}", to_string(size.unit));
    }

    inline std::string natural(const std::string& u64) {
        return is_literal_text(u64) ? u64 : std::format("Natural ({})", u64);
    }

    ebmgen::expected<std::string> default_value(auto&& ctx, ebm::TypeRef ref) {
        MAYBE(type, value_type(ctx, ref));
        MAYBE(scalar, component_default(ctx, type));
        MAYBE(name, ada_type(ctx, ref));
        MAYBE(recursive, is_recursive_array(ctx, type));
        if (recursive) {
            return name.substr(0, name.rfind('.')) + ".Empty";
        }
        if (type.type_kind == ebm::TypeKind::ARRAY) {
            return std::format("{}'{}", name, scalar.empty() ? "(others => <>)" : scalar.substr(4));
        }
        if (!scalar.empty()) {
            return scalar.substr(4);
        }
        switch (type.type_kind) {
            case ebm::TypeKind::VECTOR: {
                MAYBE(vector, ctx.get(type.type));
                MAYBE(package, vector_package(ctx, *vector.body.element_type()));
                return package + ".Empty";
            }
            case ebm::TypeKind::STRUCT_UNION:
            case ebm::TypeKind::VARIANT:
                return std::format("{}'(Kind => 0)", name);
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT:
                return std::format("{}'(others => <>)", name);
            case ebm::TypeKind::VOID:
            case ebm::TypeKind::ENCODER_RETURN:
            case ebm::TypeKind::DECODER_RETURN:
                return std::string{};
            default:
                return ebmgen::unexpect_error("no default value of {}", to_string(type.type_kind));
        }
    }

    // ---- places ----

    // The vector that has the element of an access, as its package, if it is not an array
    ebmgen::expected<std::optional<std::string>> package_of_base(auto&& ctx, ebm::ExpressionRef base) {
        MAYBE(base_type_ref, effective_type(ctx, base));
        MAYBE(value, value_type(ctx, base_type_ref));
        MAYBE(type, ctx.get(value.type));
        MAYBE(recursive, is_recursive_array(ctx, value));
        if (type.body.kind != ebm::TypeKind::VECTOR && !recursive) {
            return std::nullopt;
        }
        MAYBE(element, type.body.element_type());
        MAYBE(package, vector_package(ctx, element));
        return std::optional(std::move(package));
    }

    // The expression that a variable which refers to an element stands for
    ebmgen::expected<ebm::ExpressionRef> referred(auto&& ctx, ebm::ExpressionRef ref) {
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return referred(ctx, var->initial_value);
            }
        }
        return ref;
    }

    // The vector of 0 or 1 elements of a boxed field, if the expression is one
    ebmgen::expected<std::optional<std::pair<std::string, std::string>>> box_of(auto&& ctx, ebm::ExpressionRef ref_) {
        MAYBE(ref, referred(ctx, ref_));
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
            return std::nullopt;
        }
        MAYBE(boxed, is_boxed(ctx, expr.body.type));
        auto field = ctx.template get_field<"member.body.id.field_decl">(ref);
        if (!boxed || !field) {
            return std::nullopt;
        }
        MAYBE(package, vector_package(ctx, expr.body.type));
        const auto outer = std::exchange(ctx.config().as_box, get_id(ref));
        auto place = ctx.visit(ref);
        ctx.config().as_box = outer;
        MAYBE(text, std::move(place));
        return std::optional(std::pair{package, text.to_string()});
    }

    // Is it an element of a vector that only Replace can change?
    ebmgen::expected<bool> is_flat_element(auto&& ctx, ebm::ExpressionRef ref_) {
        MAYBE(ref, referred(ctx, ref_));
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind != ebm::ExpressionKind::INDEX_ACCESS) {
            return false;
        }
        MAYBE(package, package_of_base(ctx, *expr.body.base()));
        MAYBE(value, value_type(ctx, expr.body.type));
        return package && value.kind != ValueKind::other;
    }

    // The field in a branch that the target is or is a part of: the outermost one
    ebmgen::expected<std::optional<ebm::ExpressionRef>> property_of_place(auto&& ctx, ebm::ExpressionRef ref_) {
        MAYBE(ref, referred(ctx, ref_));
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            if (ctx.template get_field<"member.body.id.property_decl">(ref) && !ctx.config().taken_out.contains(get_id(ref))) {
                return std::optional(ref);
            }
            return property_of_place(ctx, *expr.body.base());
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            return property_of_place(ctx, *expr.body.base());
        }
        return std::nullopt;
    }

    ebmgen::expected<CodeWriter> assign(auto&& ctx, ebm::ExpressionRef target_, const std::string& value);

    // A getter gives a copy: it is changed in a variable, which goes back through the setter
    ebmgen::expected<CodeWriter> assign_in_property(auto&& ctx, ebm::ExpressionRef target, ebm::ExpressionRef access, const std::string& value) {
        auto& config = ctx.config();
        MAYBE(property, ctx.template get_field<"member.body.id.property_decl">(access));
        if (is_nil(property.setter_function.id)) {
            return ebmgen::unexpect_error("an assignment to a field in a branch without a setter");
        }
        return in_block(ctx, [&]() -> ebmgen::expected<CodeWriter> {
            CodeWriter w;
            MAYBE(expr, ctx.get(access));
            MAYBE(base, expr.body.base());
            std::string changed = value;
            if (get_id(target) != get_id(access)) {
                MAYBE(type, ada_type(ctx, expr.body.type));
                MAYBE(getter, ctx.visit(access));
                changed = new_local(ctx, "Changed");
                MAYBE_VOID(declared, declare_local(ctx, std::format("{} : {} := {};", changed, type, getter.to_string())));
                config.taken_out[get_id(access)] = changed;
                auto store = assign(ctx, target, value);
                config.taken_out.erase(get_id(access));
                MAYBE(stored, std::move(store));
                w.write(stored);
            }
            // the setter of a field in a branch of a field in a branch
            MAYBE(outer, property_of_place(ctx, base));
            std::string self = "Self";
            std::string whole;
            if (!is_inner_anon_property(property)) {
                MAYBE(place, ctx.visit(base));
                self = place.to_string();
                if (outer) {
                    MAYBE(base_type_ref, ctx.template get_field<"type">(base));
                    MAYBE(base_type, ada_type(ctx, base_type_ref));
                    whole = new_local(ctx, "Whole");
                    MAYBE_VOID(declared, declare_local(ctx, std::format("{} : {} := {};", whole, base_type, self)));
                    self = whole;
                }
            }
            MAYBE(setter, ctx.template get_field<"func_decl">(property.setter_function.id));
            std::string args = self;
            for (auto& ref : setter.params.container) {
                MAYBE(param, ctx.template get_field<"param_decl">(ref));
                if (!param.is_state_variable()) {
                    args += ", " + no_paren(changed);
                    continue;
                }
                const auto raw = raw_name(ctx, ref);
                auto it = config.fn.state.find(raw);
                if (it == config.fn.state.end()) {
                    return ebmgen::unexpect_error("the state variable {} is not given to this function", raw);
                }
                args += ", " + it->second;
            }
            const auto done = new_local(ctx, "Done_1");
            MAYBE_VOID(declared, declare_local(ctx, done + " : Boolean;"));
            w.writeln(ctx.identifier(property.setter_function.id), " (", args, ", ", done, ");");
            if (config.fn.mode == FnMode::setter) {
                w.writeln("if not ", done, " then");
                w.indent_writeln("Done := False;");
                w.indent_writeln("return;");
                w.writeln("end if;");
            }
            else {
                MAYBE(path, ebmcodegen::util::error_path(ctx, from_weak(*setter.property())));
                MAYBE(fail, fail_if(ctx, "not " + done, ctx.config().fn.cursors.empty() ? ebm::ErrorKind::VALUE : ebm::ErrorKind::INVALID, path, "not present"));
                w.write(fail);
            }
            if (!whole.empty()) {
                MAYBE(store, assign(ctx, base, whole));
                w.write(store);
            }
            return w;
        });
    }

    // A call that puts value into the vector at place. In a type that has values of itself the value can
    // hold the vector, or be a part of it: then the call gets a copy
    ebmgen::expected<CodeWriter> store_in_vector(auto&& ctx, const std::string& package, const std::string& place, const std::string& value, auto&& call) {
        auto& config = ctx.config();
        auto it = config.recursive_packages.find(package);
        const bool plain = std::ranges::all_of(value, [](unsigned char c) { return std::isalnum(c) || c == '_'; });
        // what a decode has just read is in a variable of its own
        const bool apart = config.fn.mode == FnMode::codec && plain && place.find(value) == std::string::npos;
        if (it == config.recursive_packages.end() || apart) {
            return CodeWriter(call(value));
        }
        return in_block(ctx, [&]() -> ebmgen::expected<CodeWriter> {
            const auto copy = new_local(ctx, "Copy");
            MAYBE_VOID(declared, declare_local(ctx, std::format("{} : constant {} := {};", copy, it->second, no_paren(value))));
            return CodeWriter(call(copy));
        });
    }

    // target := value, which is of the type of the target
    ebmgen::expected<CodeWriter> assign(auto&& ctx, ebm::ExpressionRef target_, const std::string& value) {
        MAYBE(target, referred(ctx, target_));
        MAYBE(property, property_of_place(ctx, target));
        if (property) {
            return assign_in_property(ctx, target, *property, value);
        }
        CodeWriter w;
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(package, package_of_base(ctx, base));
            if (package) {
                MAYBE(place, visit_object(ctx, base, has_effect(ctx, *expr.body.index())));
                MAYBE(index, visit_as_u64(ctx, *expr.body.index()));
                return store_in_vector(ctx, *package, place, value, [&](const std::string& stored) {
                    return CODELINE(*package, ".Replace (", place, ", ", index, ", ", stored, ");");
                });
            }
        }
        MAYBE(box, box_of(ctx, target));
        if (box) {
            return store_in_vector(ctx, box->first, box->second, value, [&](const std::string& stored) {
                return CODELINE(box->first, ".Set (", box->second, ", ", stored, ");");
            });
        }
        MAYBE(place, ctx.visit(target));
        // In a type that has values of itself, one of the two can be a part of the other. An assignment
        // of Ada ends the old value of the target first: the value is copied before
        const auto through_itself = [&](const std::string& text) {
            return std::ranges::any_of(ctx.config().recursive_packages, [&](const auto& package) { return text.find(package.first + ".Ref (") != std::string::npos; });
        };
        MAYBE(type, ctx.get(expr.body.type));
        const auto kind = type.body.kind;
        const bool has_parts = kind == ebm::TypeKind::STRUCT || kind == ebm::TypeKind::RECURSIVE_STRUCT || kind == ebm::TypeKind::VECTOR || kind == ebm::TypeKind::ARRAY || kind == ebm::TypeKind::VARIANT;
        if (has_parts && (through_itself(place.to_string()) || through_itself(value))) {
            MAYBE(name, ada_type(ctx, expr.body.type));
            return in_block(ctx, [&]() -> ebmgen::expected<CodeWriter> {
                const auto copy = new_local(ctx, "Copy");
                MAYBE_VOID(declared, declare_local(ctx, std::format("{} : constant {} := {};", copy, name, no_paren(value))));
                CodeWriter store;
                store.writeln(place.to_writer(), " := ", copy, ";");
                return store;
            });
        }
        w.writeln(place.to_writer(), " := ", no_paren(value), ";");
        return w;
    }

    // The array of bytes that a reader is a place in
    std::string data_name(auto&& ctx, ebm::StatementRef io) {
        auto& data = ctx.config().fn.data;
        auto it = data.find(canonical_id(ctx, io));
        return it == data.end() ? "Data" : it->second;
    }

    // The same for an argument of a call
    ebmgen::expected<std::string> data_of(auto&& ctx, ebm::ExpressionRef arg) {
        MAYBE(expr, ctx.get(arg));
        if (auto as_arg = expr.body.as_arg()) {
            return data_of(ctx, as_arg->target_expr);
        }
        MAYBE(id, expr.body.id());
        return data_name(ctx, from_weak(id));
    }

    // Get_X (base, state variables), or Has_X
    ebmgen::expected<std::string> getter_call(auto&& ctx, ebm::StatementRef getter, ebm::ExpressionRef base, bool on_self, bool has) {
        MAYBE(decl, ctx.template get_field<"func_decl">(getter));
        auto& config = ctx.config();
        std::string args = "Self";
        if (!on_self) {
            MAYBE(b, ctx.visit(base));
            args = b.to_string();
        }
        for (auto& ref : decl.params.container) {
            const auto raw = raw_name(ctx, ref);
            auto it = config.fn.state.find(raw);
            if (it == config.fn.state.end()) {
                return ebmgen::unexpect_error("the state variable {} is not given to this function", raw);
            }
            args += ", " + it->second;
        }
        return std::format("{} ({})", has ? config.has_names[canonical_id(ctx, getter)] : std::string(ctx.identifier(getter)), args);
    }

    std::string continue_label(auto&& ctx, ebm::StatementRef loop) {
        while (true) {
            auto lowered = ctx.template get_field<"loop.lowered_statement">(loop);
            if (!lowered || is_nil(lowered->id)) {
                break;
            }
            loop = lowered->id;
        }
        return std::format("Continue_{}", canonical_id(ctx, loop));
    }

    // The arm of the union that is a struct
    ebmgen::expected<std::string> arm_of(auto&& ctx, ebm::TypeRef union_ref, ebm::WeakStatementRef struct_ref) {
        MAYBE(type, ctx.get(union_ref));
        MAYBE(desc, type.body.struct_union_desc());
        for (size_t i = 0; i < desc.variant_desc.members.container.size(); i++) {
            MAYBE(member, ctx.get(desc.variant_desc.members.container[i]));
            MAYBE(id, member.body.id());
            if (canonical_id(ctx, from_weak(id)) == canonical_id(ctx, from_weak(struct_ref))) {
                return std::to_string(i + 1);
            }
        }
        return ebmgen::unexpect_error("{} is not an arm of the union", ctx.identifier(struct_ref));
    }

}  // namespace CODEGEN_NAMESPACE
