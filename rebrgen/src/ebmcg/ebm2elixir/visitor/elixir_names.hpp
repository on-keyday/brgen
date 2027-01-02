/*license*/
#pragma once
#include "../codegen.hpp"
#include "elixir_helpers.hpp"

// The names of everything in the file, made before the first line of code
namespace CODEGEN_NAMESPACE {

    // Gives a name that is not in the set, with `_` after it where it is
    inline std::string unique_name(std::set<std::string>& used, std::string name) {
        while (!used.insert(name).second) {
            name += "_";
        }
        return name;
    }

    // Bgn and the name of the .bgn file: Bgn.DnsPacket for dns_packet.bgn. The modules of two files
    // then do not have the same name.
    std::string default_module_name(auto&& ctx) {
        std::string file;
        const auto* origin = ctx.module().module().origin;
        if (origin && !origin->debug_info.files.empty()) {
            if (const auto* name = ctx.module().get_string_literal(origin->debug_info.files[0])) {
                file = name->body.data;
            }
        }
        if (const auto slash = file.find_last_of("/\\"); slash != std::string::npos) {
            file = file.substr(slash + 1);
        }
        file = file.substr(0, file.find('.'));
        std::string module;
        bool start = true;
        for (char c : file) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                start = true;
                continue;
            }
            module += start && c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c;
            start = false;
        }
        return "Bgn." + (module.empty() ? "Format" : code::elixir_module(module));
    }

    inline bool is_module_name(std::string_view name) {
        bool start = true;
        for (char c : name) {
            if (start ? !(c >= 'A' && c <= 'Z') : !((code::is_name_char(c) && static_cast<unsigned char>(c) < 0x80) || c == '.')) {
                return false;
            }
            start = c == '.';
        }
        return !start;
    }

    // The variables of a function: the names of the .bgn, and r, w and value for those without one
    void name_variables(auto&& ctx, const ebm::Statement& stmt) {
        auto& module = ctx.module();
        auto& flow = *ctx.config().flow;
        auto& decl = *stmt.body.func_decl();
        std::set<std::string> used = {"this", "runtime_state"};
        auto name_of = [&](ebm::StatementRef ref) {
            auto variable = ctx.get(ref);
            if (!variable) {
                return;
            }
            if (flow.root_of_declaration(ref) == ebmcodegen::util::state_root_runtime_state) {
                module.directly_map_statement_identifier(ref, "runtime_state");
                return;
            }
            std::string name;
            ebm::TypeRef type;
            if (auto param = variable->body.param_decl()) {
                type = param->param_type;
            }
            else if (auto var = variable->body.var_decl()) {
                type = var->var_type;
            }
            if (auto given = module.get_identifier(ref)) {
                name = given->body.data;
                while (name.starts_with("_")) {
                    name.erase(0, 1);  // a name with _ in front is for a value that nobody uses
                }
                name = name.empty() ? "value" : elixir_variable(name);
            }
            else if (!is_nil(type) && ctx.is(ebm::TypeKind::DECODER_INPUT, type)) {
                name = "r";
            }
            else if (!is_nil(type) && ctx.is(ebm::TypeKind::ENCODER_INPUT, type)) {
                name = "w";
            }
            else if (!variable->body.param_decl()) {
                return;  // named where it is declared
            }
            else {
                name = "value";
            }
            auto unique = name;
            for (int i = 2; !used.insert(unique).second; i++) {
                unique = std::format("{}_{}", name, i);
            }
            module.directly_map_statement_identifier(ref, std::move(unique));
        };
        // a state variable has the same name in every function
        for (const bool state : {true, false}) {
            for (auto& ref : decl.params.container) {
                auto param = ctx.template get_field<"param_decl">(ref);
                if (param && param->is_state_variable() == state) {
                    name_of(ref);
                    if (auto root = flow.root_of_declaration(ref); state && root) {
                        module.directly_map_statement_identifier(ebm::StatementRef{*root}, module.get_associated_identifier(ref));
                    }
                }
            }
        }
        for (auto& ref : flow.declarations_in(decl.body)) {
            name_of(ref);
        }
        ctx.config().names_of_function[get_id(stmt.id)] = std::move(used);
    }

    expected<void> set_elixir_names(auto&& ctx) {
        auto& module = ctx.module();
        auto& config = ctx.config();
        config.root_module = ctx.flags().module_name;
        if (config.root_module.empty()) {
            config.root_module = default_module_name(ctx);
        }
        if (!is_module_name(config.root_module)) {
            return unexpect_error("--module-name {}: the name of a module is needed, such as Bgn.Dns", config.root_module);
        }
        // a function in a module that has the name and the number of parameters of one of Kernel
        // hides it: such a function is called with its module
        config.kernel_functions = {
            "abs", "apply", "binary_part", "binding", "bit_size", "byte_size", "ceil", "dbg", "def", "defp", "destructure",
            "div", "elem", "exit", "floor", "get_in", "hd", "if", "inspect", "is_struct", "length", "make_ref", "map_size",
            "max", "min", "node", "pop_in", "put_elem", "put_in", "raise", "rem", "reraise", "round", "self", "send",
            "spawn", "struct", "tap", "then", "throw", "tl", "to_charlist", "to_string", "trunc", "tuple_size", "unless",
            "update_in", "use", "alias", "import", "require", "quote", "unquote", "super", "case", "cond", "for", "receive", "try", "with"};
        for (const char* type : {"atom", "binary", "bitstring", "boolean", "exception", "float", "function", "integer", "list", "map", "nil", "number", "pid", "port", "reference", "tuple"}) {
            config.kernel_functions.insert(std::string("is_") + type);
        }

        std::set<std::string> modules = {"Runtime", "Error"};
        size_t arms = 0;
        // the types with a name first: a type without one must not take it
        for (const bool named : {true, false}) {
            for (auto& stmt : module.module().statements) {
                auto decl = stmt.body.struct_decl();
                if (!decl && !stmt.body.enum_decl()) {
                    continue;
                }
                auto given = module.get_identifier(stmt.id);
                if ((given != nullptr) != named) {
                    continue;
                }
                if (decl && decl->has_related_variant()) {
                    module.directly_map_statement_identifier(stmt.id, std::format("arm{}", ++arms));
                    continue;
                }
                module.directly_map_statement_identifier(stmt.id, config.root_module + "." + unique_name(modules, given ? code::elixir_module(given->body.data) : "Unnamed"));
            }
        }

        // fields: the keys of the struct
        std::unordered_set<std::uint64_t> fields_with_name;
        std::vector<std::pair<ebm::StatementRef, std::string>> shared;
        auto name_field = [&](ebm::StatementRef ref, const std::string& name) {
            if (fields_with_name.insert(get_id(ref)).second) {
                module.directly_map_statement_identifier(ref, std::string(name));
            }
        };
        for (auto& stmt : module.module().statements) {
            auto decl = stmt.body.struct_decl();
            if (!decl) {
                continue;
            }
            std::set<std::string> keys = {"arm"};
            for (const bool named : {true, false}) {
                MAYBE_VOID(fields, handle_fields(ctx, decl->fields, true, [&](ebm::StatementRef ref, const ebm::Statement& field) -> expected<void> {
                               auto given = module.get_identifier(field.id);
                               auto field_decl = field.body.field_decl();
                               if ((given != nullptr) == named && field_decl) {
                                   const bool is_union = ctx.is(ebm::TypeKind::STRUCT_UNION, field_decl->field_type);
                                   const auto name = unique_name(keys, given ? elixir_variable(given->body.data) : is_union ? "union" : ctx.flags().number_unnamed_fields ? std::format("field{}", get_id(ref)) : "unnamed");
                                   // fields without a name can share one statement: the reference tells them apart
                                   name_field(ref, name);
                                   shared.emplace_back(field.id, name);
                               }
                               return {};
                           }));
            }
        }

        for (auto& [ref, name] : shared) {
            name_field(ref, name);
        }

        // members of enums: the atoms :nil, :true and :false are the values nil, true and false
        for (auto& stmt : module.module().statements) {
            auto decl = stmt.body.enum_decl();
            if (!decl) {
                continue;
            }
            std::set<std::string> atoms = {"nil", "true", "false"};
            for (auto& ref : decl->members.container) {
                atoms.insert(std::string(ctx.identifier(ref)));
            }
            for (auto& ref : decl->members.container) {
                const std::string member(ctx.identifier(ref));
                if (member == "nil" || member == "true" || member == "false") {
                    module.directly_map_statement_identifier(ref, unique_name(atoms, member + "_"));
                }
                else if (auto letters = code::elixir_letters(member, false); letters != member) {
                    module.directly_map_statement_identifier(ref, unique_name(atoms, std::move(letters)));
                }
            }
        }

        // functions: those of the .bgn first, then the accessors
        std::unordered_map<std::uint64_t, std::set<std::string>> functions;
        auto used_in = [&](ebm::StatementRef format) -> std::set<std::string>& {
            auto [it, inserted] = functions.try_emplace(is_nil(format) ? 0 : get_id(format));
            if (inserted) {
                it->second = {"new", "decode", "encode", "encode_to_iodata", "if", "def", "module_info", "behaviour_info", "decode_from", "encode_to"};
            }
            return it->second;
        };
        const auto is_codec = [](ebm::FunctionKind kind) { return kind == ebm::FunctionKind::ENCODE || kind == ebm::FunctionKind::DECODE; };
        const auto is_accessor = [](ebm::FunctionKind kind) {
            return is_setter_func(kind) || kind == ebm::FunctionKind::PROPERTY_GETTER || kind == ebm::FunctionKind::COMPOSITE_GETTER;
        };
        for (const bool accessors : {false, true}) {
            for (auto& stmt : module.module().statements) {
                auto decl = stmt.body.func_decl();
                if (!decl || is_accessor(decl->kind) != accessors) {
                    continue;
                }
                auto given = module.get_identifier(stmt.id);
                std::string name = given ? given->body.data : "value";
                if (is_codec(decl->kind)) {
                    // decode and encode take and give binaries; these take and give what is left
                    const bool decode = decl->kind == ebm::FunctionKind::DECODE;
                    const std::string_view word = decode ? "decode" : "encode";
                    if (name.starts_with(word)) {
                        // encode_without_checks_to next to encode_to (ADR 0087)
                        const auto& without_checks = ctx.config().without_checks_name;
                        const auto length = name.starts_with(without_checks) ? without_checks.size() : word.size();
                        name.insert(length, decode ? "_from" : "_to");
                    }
                    module.directly_map_statement_identifier(stmt.id, std::move(name));
                    continue;
                }
                name = elixir_variable(name);
                if (accessors) {
                    if (auto property = decl->property()) {
                        auto property_decl = ctx.template get_field<"property_decl">(property->id);
                        if (property_decl && get_id(property_decl->parent_struct) != get_id(decl->parent_format)) {
                            // the property of a branch in a branch
                            name = std::format("{}_{}", ctx.identifier(property_decl->parent_struct), name);
                        }
                    }
                    if (is_setter_func(decl->kind)) {
                        name.insert(0, "set_");
                    }
                }
                module.directly_map_statement_identifier(stmt.id, unique_name(used_in(from_weak(decl->parent_format)), std::move(name)));
            }
        }
        MAYBE(globals, global_variables_of(ctx));
        config.global_variables = std::move(globals);
        for (auto& stmt : module.module().statements) {
            if (stmt.body.var_decl() && config.global_variables.contains(get_id(stmt.id))) {
                auto given = module.get_identifier(stmt.id);
                module.directly_map_statement_identifier(stmt.id, unique_name(used_in({}), given ? elixir_variable(given->body.data) : "value"));
            }
        }
        // A constant whose value has statements (`V ::= if ...`) can have declarations of its own for
        // encode and decode that are in no function and not in the program: they are the constant.
        std::unordered_set<std::uint64_t> in_function;
        std::unordered_map<std::uint64_t, std::vector<ebm::StatementRef>> constants;
        for (auto& stmt : module.module().statements) {
            if (auto decl = stmt.body.func_decl(); decl && !is_nil(decl->body)) {
                for (auto& declared : config.flow->declarations_in(decl->body)) {
                    MAYBE(declaration, ctx.get(declared));
                    in_function.insert(get_id(declaration.id));
                }
            }
            if (auto var = stmt.body.var_decl(); var && !is_nil(var->name) && config.global_variables.contains(get_id(stmt.id))) {
                constants[get_id(var->name)].push_back(stmt.id);
            }
        }
        for (auto& stmt : module.module().statements) {
            auto var = stmt.body.var_decl();
            if (!var || is_nil(var->name) || in_function.contains(get_id(stmt.id)) || config.global_variables.contains(get_id(stmt.id))) {
                continue;
            }
            auto constant = constants.find(get_id(var->name));
            if (constant == constants.end()) {
                continue;
            }
            if (constant->second.size() != 1) {
                return unexpect_error("ebm2elixir: {} can be one of several constants of this name", ctx.identifier(stmt.id));
            }
            module.directly_map_statement_identifier(stmt.id, std::string(ctx.identifier(constant->second.front())));
            config.global_variables.insert(get_id(stmt.id));
            config.copies_of_constants.insert(get_id(stmt.id));
        }

        for (auto& stmt : module.module().statements) {
            if (auto decl = stmt.body.func_decl(); decl && !is_nil(decl->body)) {
                name_variables(ctx, stmt);
            }
            // a state variable is a parameter of the functions that use it
            if (auto field = stmt.body.field_decl(); field && (is_nil(field->parent_struct) || field->is_state_variable())) {
                if (auto given = module.get_identifier(stmt.id)) {
                    module.directly_map_statement_identifier(stmt.id, elixir_variable(given->body.data));
                }
            }
        }
        // a reference can be an alias of the declaration
        for (const auto& alias : module.module().aliases) {
            if (alias.hint != ebm::AliasHint::STATEMENT) {
                continue;
            }
            if (auto stmt = ctx.get(ebm::StatementRef{alias.from.id})) {
                const bool local = (stmt->body.var_decl() && !config.global_variables.contains(get_id(stmt->id))) || stmt->body.param_decl();
                if (!local && !fields_with_name.contains(alias.from.id.value()) && stmt->body.kind != ebm::StatementKind::ENUM_MEMBER_DECL && stmt->body.kind != ebm::StatementKind::METADATA) {
                    module.directly_map_statement_identifier(ebm::StatementRef{alias.from.id}, module.get_associated_identifier(stmt->id));
                }
            }
        }
        return {};
    }

}  // namespace CODEGEN_NAMESPACE
