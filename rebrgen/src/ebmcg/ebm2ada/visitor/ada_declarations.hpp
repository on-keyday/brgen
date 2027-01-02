/*license*/
#pragma once
#include "ada_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    // Gives every type, constant, function and field its name before anything is written: a name has
    // to be free of the words of Ada and of every other name that it would hide, without case.
    ebmgen::expected<void> assign_names(auto&& ctx) {
        auto& config = ctx.config();
        auto& module = ctx.module().module();
        for (auto& alias : module.aliases) {
            if (alias.hint != ebm::AliasHint::STATEMENT) {
                continue;
            }
            const auto from = from_any_ref<ebm::StatementRef>(alias.from);
            if (const auto id = canonical_id(ctx, from); id != get_id(from)) {
                config.alias_refs[id].push_back(from);
            }
        }

        // the package
        auto package = std::string(ctx.flags().get_config("config.ada.package"));
        if (package.empty()) {
            MAYBE(metadata, get_global_metadata(ctx));
            if (auto found = metadata.get_first("config.ada.package")) {
                MAYBE(name, found->get_string(ctx, 0));
                package = name;
            }
        }
        config.package_name = ada_unique(ada_case(package, "Bgn_Format"), [](auto&&) { return false; });
        config.global_names.insert(ada_lower(config.package_name));

        // the types: those with a name in the .bgn first
        MAYBE(sorted, sorted_struct(ctx));
        std::unordered_set<std::uint64_t> seen;
        for (auto& ref : sorted) {
            if (seen.insert(canonical_id(ctx, ref)).second) {
                MAYBE(stmt, ctx.get(ref));
                config.structs.push_back(stmt.id);
            }
        }
        for (auto& type : module.types) {
            if (type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
                config.recursive_structs.insert(canonical_id(ctx, from_weak(*type.body.id())));
            }
        }
        for (auto& stmt : module.statements) {
            if (stmt.body.kind == ebm::StatementKind::ENUM_DECL) {
                set_ada_name(ctx, stmt.id, claim_global(ctx, ada_case(raw_name(ctx, stmt.id), "Enum")));
            }
        }
        for (auto& ref : config.structs) {
            if (auto raw = raw_name(ctx, ref); !raw.empty()) {
                set_ada_name(ctx, ref, claim_global(ctx, ada_case(raw)));
            }
        }
        for (auto& ref : config.structs) {
            if (!raw_name(ctx, ref).empty()) {
                continue;
            }
            std::string name = "Unnamed";
            MAYBE(decl, ctx.template get_field<"struct_decl">(ref));
            if (decl.related_variant()) {
                if (auto format = parent_struct_to_parent_format(ctx, ref)) {
                    name = std::string(ctx.identifier(*format)) + "_Arm";
                }
            }
            else if (auto parent = decl.parent_struct(); parent && !is_nil(*parent) && !raw_name(ctx, from_weak(*parent)).empty()) {
                name = std::string(ctx.identifier(*parent)) + "_Unnamed";
            }
            set_ada_name(ctx, ref, claim_global(ctx, name));
        }

        // constants and functions
        for (auto& stmt : module.statements) {
            if (auto decl = stmt.body.enum_decl()) {
                for (auto& member : decl->members.container) {
                    set_ada_name(ctx, member, claim_global(ctx, std::string(ctx.identifier(stmt.id)) + "_" + ada_case(raw_name(ctx, member))));
                }
            }
        }
        MAYBE(globals, global_variables_of(ctx));
        for (auto& stmt : module.statements) {
            if (stmt.body.kind == ebm::StatementKind::VARIABLE_DECL && globals.contains(get_id(stmt.id))) {
                set_ada_name(ctx, stmt.id, claim_global(ctx, ada_case(raw_name(ctx, stmt.id))));
            }
        }
        for (auto& ref : functions_outside_of_structs(ctx)) {
            set_ada_name(ctx, ref, claim_global(ctx, ada_case(raw_name(ctx, ref))));
        }
        // The members of one name in branches of several types are put together in steps. Only the
        // property of the last step is one of the format: the accessors of the others are not
        // written and take no name.
        std::unordered_set<std::uint64_t> written_properties;
        for (auto& ref : config.structs) {
            MAYBE(decl, ctx.template get_field<"struct_decl">(ref));
            if (auto properties = decl.properties()) {
                for (auto& property : properties->container) {
                    written_properties.insert(canonical_id(ctx, property));
                }
            }
        }
        std::unordered_map<std::uint64_t, std::unordered_set<std::string>> of_format;
        for (auto& stmt : module.statements) {
            auto fn = stmt.body.func_decl();
            if (!fn || is_nil(fn->parent_format)) {
                continue;
            }
            auto& used = of_format[canonical_id(ctx, from_weak(fn->parent_format))];
            auto claim = [&](const std::string& name) {
                auto r = ada_unique(name, [&](const std::string& n) { return used.contains(n) || config.global_names.contains(n); });
                used.insert(ada_lower(r));
                config.method_names.insert(ada_lower(r));
                return r;
            };
            auto name = ada_case(raw_name(ctx, stmt.id));
            if (auto property = fn->property()) {
                // the getter of a field in a branch in a branch belongs to the format, too
                if (auto decl = ctx.template get_field<"property_decl">(from_weak(*property)); decl && is_inner_anon_property(*decl)) {
                    name = std::string(ctx.identifier(decl->parent_struct)) + "_" + name;
                }
            }
            if (fn->kind == ebm::FunctionKind::ENCODE || fn->kind == ebm::FunctionKind::DECODE) {
                // one name for all of the formats, told apart by the type of Self; the two of a
                // format with state variables are told apart by their parameters
                name = fn->kind == ebm::FunctionKind::DECODE ? "Decode" : is_encode_without_checks(ctx, *fn) ? "Encode_Without_Checks" : "Encode";
                used.insert(ada_lower(name));
                config.method_names.insert(ada_lower(name));
                set_ada_name(ctx, stmt.id, name);
                continue;
            }
            if (auto property = fn->property(); property && ctx.is(ebm::StatementKind::PROPERTY_DECL, from_weak(*property)) &&
                                                !written_properties.contains(canonical_id(ctx, from_weak(*property)))) {
                continue;
            }
            if (is_getter_func(fn->kind)) {
                // the two of a getter have the same number after them, if they need one
                const auto of_both = ada_unique("Get_" + name, [&](const std::string& n) {
                    const auto has = "has_" + n.substr(4);
                    return used.contains(n) || config.global_names.contains(n) || used.contains(has) || config.global_names.contains(has);
                });
                config.has_names[get_id(stmt.id)] = claim("Has_" + of_both.substr(4));
                name = of_both;
            }
            else if (is_setter_func(fn->kind)) {
                name = "Set_" + name;
            }
            set_ada_name(ctx, stmt.id, claim(name));
        }

        // fields
        for (auto& ref : config.structs) {
            MAYBE(decl, ctx.template get_field<"struct_decl">(ref));
            std::unordered_set<std::string> used;
            std::unordered_set<std::uint64_t> named_fields;
            MAYBE_VOID(named, handle_fields(ctx, decl.fields, true, [&](ebm::StatementRef field_ref, auto& stmt) -> ebmgen::expected<void> {
                       auto field_ = stmt.body.field_decl();
                       if (!field_) {
                           return {};
                       }
                       auto& field = *field_;
                           auto name = raw_name(ctx, field_ref);
                           if (name.empty()) {
                               name = ctx.is(ebm::TypeKind::STRUCT_UNION, field.field_type) ? "Union"
                                      : ctx.flags().number_unnamed_fields                  ? std::format("Unnamed_Field_{}", get_id(field_ref))
                                                                                          : "Unnamed";
                           }
                           name = ada_unique(ada_case(name), [&](const std::string& n) { return used.contains(n); });
                           used.insert(ada_lower(name));
                           if (named_fields.insert(canonical_id(ctx, field_ref)).second) {
                               set_ada_name(ctx, field_ref, name);
                           }
                           else {
                               // one statement stands for two fields that are the same: by the alias
                               ctx.module().directly_map_statement_identifier(field_ref, std::string(name));
                           }
                           return {};
                       }));
        }
        return {};
    }

    // The vectors of a type that is not complete yet: its own fields hold it in one. The elements
    // are in an instance of Bgn.Object_Vectors in the body, where the type is complete.
    void write_recursive_vectors(auto&& ctx, ebm::StatementRef ref) {
        auto& config = ctx.config();
        const std::string plain = ctx.identifier(ref);
        const auto name = struct_type_name(ctx, ref);
        const auto package = claim_global(ctx, plain + "_Vectors");
        config.made_types["vectors of " + name] = package;
        config.recursive_packages[package] = name;
        auto& s = config.types;
        s.writeln("type ", plain, ";");
        s.writeln();
        s.writeln("--  ", plain, " has fields of its own type: they hold it here, as 0 or 1 elements");
        s.writeln("package ", package, " is");
        {
            auto scope = s.indent_scope();
            s.write_unformatted(std::format(R"(type Vector is private;
--  a field of one value: with 0 elements, or 1
subtype Box is Vector;
function "=" (Left, Right : Vector) return Boolean;
function Length (V : Vector) return Bgn.U64;
function Element (V : Vector; Index : Bgn.U64) return {0};
function Ref (V : Vector; Index : Bgn.U64) return not null access {0};
function Empty return Vector;
procedure Replace (V : in out Vector; Index : Bgn.U64; Value : {0});
procedure Append (V : in out Vector; Value : {0});
procedure Clear (V : in out Vector);
--  V holds Value and nothing else
procedure Set (V : in out Vector; Value : {0});
--  V holds this many elements, new ones
procedure Reset (V : in out Vector; Length : Bgn.U64);
--  V holds one element: that of before, or a new one
procedure Fill (V : in out Vector);
)",
                                             name));
        }
        s.writeln("private");
        {
            auto scope = s.indent_scope();
            s.write_unformatted(R"(type Rep;
type Rep_Access is access Rep;
type Vector is new Ada.Finalization.Controlled with record
    Items : Rep_Access;
end record;
overriding
procedure Adjust (V : in out Vector);
overriding
procedure Finalize (V : in out Vector);
function Empty return Vector
is (Ada.Finalization.Controlled with Items => null);
)");
        }
        s.writeln("end ", package, ";");
        s.writeln();

        auto& b = config.bodies;
        b.writeln("package body ", package, " is");
        {
            auto scope = b.indent_scope();
            b.write_unformatted(std::format(R"(package Impl is new Bgn.Object_Vectors ({0});

type Rep is record
    V : Impl.Vector;
end record;

procedure Free is new Ada.Unchecked_Deallocation (Rep, Rep_Access);

function Length (V : Vector) return Bgn.U64
is (if V.Items = null then 0 else Impl.Length (V.Items.V));

function Element (V : Vector; Index : Bgn.U64) return {0}
is (Impl.Element (V.Items.V, Index));

function Ref (V : Vector; Index : Bgn.U64) return not null access {0}
is (Impl.Ref (V.Items.V, Index));

procedure Replace (V : in out Vector; Index : Bgn.U64; Value : {0}) is
begin
    Impl.Replace (V.Items.V, Index, Value);
end Replace;

procedure Append (V : in out Vector; Value : {0}) is
begin
    if V.Items = null then
        V.Items := new Rep;
    end if;
    Impl.Append (V.Items.V, Value);
end Append;

procedure Clear (V : in out Vector) is
begin
    Finalize (V);
end Clear;

--  Value can be a part of V, or hold it
procedure Set (V : in out Vector; Value : {0}) is
    Fresh : Rep_Access := new Rep;
    Old   : Rep_Access;
begin
    Impl.Append (Fresh.V, Value);
    Old := V.Items;
    V.Items := Fresh;
    Free (Old);
exception
    when others =>
        if Fresh /= V.Items then
            Free (Fresh);
        end if;
        raise;
end Set;

procedure Reset (V : in out Vector; Length : Bgn.U64) is
begin
    Finalize (V);
    for I in 1 .. Length loop
        Append (V, {0}'(others => <>));
    end loop;
end Reset;

procedure Fill (V : in out Vector) is
begin
    if Length (V) /= 1 then
        Set (V, {0}'(others => <>));
    end if;
end Fill;

procedure Adjust (V : in out Vector) is
    From : constant Rep_Access := V.Items;
begin
    V.Items := null;
    if From /= null then
        V.Items := new Rep;
        V.Items.all := From.all;
    end if;
exception
    when others =>
        Free (V.Items);
        raise;
end Adjust;

procedure Finalize (V : in out Vector) is
begin
    Free (V.Items);
end Finalize;

function "=" (Left, Right : Vector) return Boolean
is (Length (Left) = Length (Right)
    and then (Length (Left) = 0 or else Impl."=" (Left.Items.V, Right.Items.V)));
)",
                                             name));
        }
        b.writeln("end ", package, ";");
        b.writeln();
    }

    ebmgen::expected<void> write_struct(auto&& ctx, ebm::StatementRef ref) {
        auto& config = ctx.config();
        MAYBE(decl, ctx.template get_field<"struct_decl">(ref));
        struct Component {
            std::string name;
            std::string type;
            std::string init;
        };
        std::vector<Component> components;
        MAYBE_VOID(got, handle_fields(ctx, decl.fields, true, [&](ebm::StatementRef field_ref, auto& stmt) -> ebmgen::expected<void> {
                       auto field_ = stmt.body.field_decl();
                       if (!field_) {
                           return {};
                       }
                       auto& field = *field_;
                       if (field.is_state_variable()) {
                           return {};
                       }
                       Component c{.name = std::string(ctx.identifier(field_ref))};
                       MAYBE(boxed, is_boxed(ctx, field.field_type));
                       if (boxed) {
                           MAYBE(package, vector_package(ctx, field.field_type));
                           c.type = package + ".Box";
                       }
                       else {
                           MAYBE(type, ada_type(ctx, field.field_type));
                           MAYBE(value, value_type(ctx, field.field_type));
                           MAYBE(init, component_default(ctx, value));
                           MAYBE(fixed, fixed_initial_value(ctx, field_ref, [&](const ebm::TypeRef& from, std::string text) { return convert(ctx, text, from, field.field_type); }));
                           c.type = type;
                           c.init = fixed ? " := " + *fixed : init;
                       }
                       components.push_back(std::move(c));
                       return {};
                   }));
        auto& w = config.types;
        if (components.empty()) {
            w.writeln("type ", ctx.identifier(ref), " is null record;");
            w.writeln();
            return {};
        }
        w.writeln("type ", ctx.identifier(ref), " is record");
        {
            auto scope = w.indent_scope();
            for (auto& c : components) {
                // a component hides a type of its name in the whole record
                const auto head = ada_lower(c.type.substr(0, c.type.find('.')));
                const bool hidden = std::ranges::any_of(components, [&](auto& other) { return ada_lower(other.name) == head; });
                w.writeln(c.name, " : ", hidden ? config.package_name + "." : "", c.type, c.init, ";");
            }
        }
        w.writeln("end record;");
        w.writeln();
        return {};
    }

    ebmgen::expected<void> write_enum(auto&& ctx, const ebm::Statement& stmt) {
        MAYBE(decl, stmt.body.enum_decl());
        auto& w = ctx.config().types;
        std::string base = "Bgn.U64";
        if (!is_nil(decl.base_type)) {
            MAYBE(b, ada_type(ctx, decl.base_type));
            base = b;
        }
        const std::string name = ctx.identifier(stmt.id);
        w.writeln("--  An integer: a value that is not of a member is kept, too");
        w.writeln("type ", name, " is new ", base, ";");
        for (auto& member : decl.members.container) {
            MAYBE(value, enum_member_value(ctx, member));
            if (is_int_literal_text(value) && !is_nil(decl.base_type)) {
                // -5 is written as the literal of its own type, which can be u8
                MAYBE(type, value_type(ctx, decl.base_type));
                value = int_to_int(value, type.kind, type.bits, type.kind, type.bits, base);
            }
            else if (!is_literal_text(value)) {
                MAYBE(member_decl, ctx.template get_field<"enum_member_decl">(member));
                MAYBE(from, effective_type(ctx, member_decl.value));
                if (!is_nil(decl.base_type) && !ctx.is(ebm::TypeKind::ENUM, from)) {
                    MAYBE(converted, convert(ctx, value, from, decl.base_type));
                    value = converted;
                }
            }
            w.writeln(ctx.identifier(member), " : constant ", name, " := ", is_literal_text(value) ? std::string(value) : std::format("{} ({})", name, no_paren(value)), ";");
        }
        w.writeln();
        return {};
    }

    // ---- functions ----

    struct Profile {
        std::string params;
        std::string has_args;  // the arguments of the Has_ of the same parameters
    };

    // Names the parameters, and says how they are passed. copies: declarations of the variables for the
    // parameters that the body changes.
    // function: it gives a value, so it leaves the state variables as they are
    ebmgen::expected<Profile> profile_of(auto&& ctx, const ebm::FunctionDecl& fn, bool function, std::vector<std::string>& copies) {
        auto& config = ctx.config();
        Profile r;
        auto add = [&](const std::string& name, std::string_view mode, const std::string& type) {
            if (!r.params.empty()) {
                r.params += "; ";
                r.has_args += ", ";
            }
            r.params += std::format("{} : {}{}", name, mode, type);
            r.has_args += name;
        };
        if (!is_nil(fn.parent_format)) {
            const bool changes = fn.kind == ebm::FunctionKind::DECODE || is_setter_func(fn.kind) || (!is_getter_func(fn.kind) && fn.attribute.is_mutable());
            add("Self", changes ? "in out " : "", struct_type_name(ctx, from_weak(fn.parent_format)));
        }
        for (auto& ref : fn.params.container) {
            MAYBE(param, ctx.template get_field<"param_decl">(ref));
            MAYBE(type, ctx.get(param.param_type));
            if (type.body.kind == ebm::TypeKind::DECODER_INPUT) {
                add("Data", "", "Bgn.Bytes");
                add("Input", "in out ", "Bgn.Cursor");
                set_ada_name(ctx, ref, "Input");
                config.fn.data[canonical_id(ctx, ref)] = "Data";
                config.fn.cursors.emplace_back("Data", "Input");
                continue;
            }
            if (type.body.kind == ebm::TypeKind::ENCODER_INPUT) {
                add("Output", "in out ", "Bgn.Byte_Vector");
                set_ada_name(ctx, ref, "Output");
                continue;
            }
            MAYBE(type_name, ada_type(ctx, param.param_type));
            const auto raw = raw_name(ctx, ref);
            const bool state = param.is_state_variable() || param.is_runtime_state();
            std::string name;
            if (raw.empty() && is_setter_func(fn.kind)) {
                name = "Value";
            }
            else {
                name = new_local(ctx, ada_case(raw, "Param"));
            }
            if (state) {
                config.fn.state[raw] = name;
            }
            add(name, state && (param.is_mutated() || param.is_runtime_state() || !function) ? "in out " : "", type_name);
            if (!state && param.is_mutated() && !is_setter_func(fn.kind)) {
                const auto copy = new_local(ctx, name + "_Copy");
                copies.push_back(std::format("{} : {} := {};", copy, type_name, name));
                set_ada_name(ctx, ref, copy);
            }
            else {
                set_ada_name(ctx, ref, name);
            }
        }
        return r;
    }

    // The body of a getter as the condition of its Has_: nothing if it has other statements than
    // those of a choice between branches
    // branches_only: of the conditions of the branches, without a look at what the union holds
    ebmgen::expected<std::optional<std::string>> has_expression(auto&& ctx, std::vector<ebm::StatementRef> statements, bool branches_only = false) {
        using Text = std::optional<std::string>;
        if (statements.empty()) {
            return Text("False");
        }
        const auto first = statements.front();
        statements.erase(statements.begin());
        MAYBE(stmt, ctx.get(first));
        // a condition that needs statements of its own does not fit
        auto condition_of = [&](auto&& visit) -> ebmgen::expected<Text> {
            auto add = ctx.add_writer();
            ctx.config().fn.scopes.emplace_back();
            auto visited = visit();
            const bool declares = !ctx.config().fn.scopes.back().empty();
            ctx.config().fn.scopes.pop_back();
            MAYBE(text, std::move(visited));
            MAYBE(before, ctx.get_writer());
            if (declares || !before.get().empty()) {
                return Text{};
            }
            return Text(std::move(text));
        };
        switch (stmt.body.kind) {
            case ebm::StatementKind::BLOCK: {
                MAYBE(block, stmt.body.block());
                std::vector<ebm::StatementRef> all(block.container.begin(), block.container.end());
                all.insert(all.end(), statements.begin(), statements.end());
                return has_expression(ctx, std::move(all), branches_only);
            }
            case ebm::StatementKind::RETURN: {
                MAYBE(value, stmt.body.value());
                return Text(is_nil(value) || ctx.is(ebm::ExpressionKind::DEFAULT_VALUE, value) ? "False" : "True");
            }
            case ebm::StatementKind::IF_STATEMENT: {
                MAYBE(branch, stmt.body.if_statement());
                MAYBE(condition, condition_of([&]() -> ebmgen::expected<std::string> {
                          MAYBE(cond, ctx.visit(branch.condition.cond));
                          return cond.to_string();
                      }));
                auto with_rest = [&](ebm::StatementRef ref) {
                    auto all = statements;
                    if (!is_nil(ref)) {
                        all.insert(all.begin(), ref);
                    }
                    return has_expression(ctx, std::move(all), branches_only);
                };
                MAYBE(then, with_rest(branch.then_block));
                MAYBE(els, with_rest(branch.else_block));
                if (!condition || !then || !els) {
                    return Text{};
                }
                if (branches_only && *then == *els) {
                    return then;
                }
                if (branches_only && *then == "True" && *els != "False") {
                    return Text(std::format("({} or else {})", *condition, *els));
                }
                if (*els == "False") {
                    return *then == "False" ? Text("False") : *then == "True" ? condition : Text(std::format("({} and then {})", *condition, *then));
                }
                if (*then == "False") {
                    return Text(*els == "True" ? std::format("(not {})", *condition) : std::format("(not {} and then {})", *condition, *els));
                }
                return Text(std::format("(if {} then {} else {})", no_paren(*condition), no_paren(*then), no_paren(*els)));
            }
            case ebm::StatementKind::MATCH_STATEMENT: {
                MAYBE(match, stmt.body.match_statement());
                if (is_nil(match.lowered_if_statement.id)) {
                    return Text{};
                }
                statements.insert(statements.begin(), match.lowered_if_statement.id);
                return has_expression(ctx, std::move(statements), branches_only);
            }
            case ebm::StatementKind::INIT_CHECK: {
                MAYBE(check, stmt.body.init_check());
                if (check.init_check_type != ebm::InitCheckType::union_get) {
                    return Text{};
                }
                if (branches_only) {
                    return has_expression(ctx, std::move(statements), true);
                }
                MAYBE(there, condition_of([&]() -> ebmgen::expected<std::string> {
                          MAYBE(place, ctx.visit(check.target_field));
                          MAYBE(union_type_ref, ctx.template get_field<"type">(check.target_field));
                          MAYBE(expect_type_ref, ctx.template get_field<"type">(check.expect_value));
                          MAYBE(expect_id, ctx.template get_field<"body.id">(expect_type_ref));
                          MAYBE(arm, arm_of(ctx, union_type_ref, expect_id));
                          return std::format("({}.Kind = {})", place.to_string(), arm);
                      }));
                MAYBE(rest, has_expression(ctx, std::move(statements)));
                if (!there || !rest) {
                    return Text{};
                }
                return *rest == "True" ? there : *rest == "False" ? Text("False") : Text(std::format("({} and then {})", *there, *rest));
            }
            default:
                return Text{};
        }
    }

    // Writes the declaration into the specs and the body into the bodies
    ebmgen::expected<void> write_function_as(auto&& ctx, FnMode mode) {
        auto& config = ctx.config();
        const ebm::FunctionDecl& fn = ctx.func_decl;
        std::string needs;
        if (mode == FnMode::plain || mode == FnMode::fallible) {
            MAYBE(all_needs, requirements_of(ctx, ctx.item_id));
            for (auto& need : *all_needs) {
                needs += (needs.empty() ? "" : " and then ") + (all_needs->size() == 1 ? no_paren(need.text) : need.text);
            }
        }
        const auto outer = std::exchange(config.fn, FnState{});
        const auto restore = futils::helper::defer([&] { config.fn = outer; });
        config.fn.mode = mode;
        config.fn.return_type = fn.return_type;
        config.fn.what = raw_name(ctx, ctx.item_id);
        std::vector<std::string> copies;
        MAYBE(return_type, ada_type(ctx, fn.return_type));
        const bool function = mode == FnMode::has || mode == FnMode::get || (mode == FnMode::plain && !return_type.empty());
        MAYBE(profile, profile_of(ctx, fn, function, copies));
        std::string name = ctx.identifier();
        if (mode == FnMode::has) {
            name = config.has_names[canonical_id(ctx, ctx.item_id)];
        }
        const auto all = [&](std::string_view more) {
            return profile.params.empty() || more.empty() ? profile.params + std::string(more) : profile.params + "; " + std::string(more);
        };
        std::string params, returns, first, no_result;
        switch (mode) {
            case FnMode::codec:
                params = all("St : out Bgn.Status");
                first = "St := Bgn.Success;";
                break;
            case FnMode::fallible:
                params = all((return_type.empty() ? "" : std::format("Result : out {}; ", return_type)) + "St : out Bgn.Status");
                first = "St := Bgn.Success;";
                if (!return_type.empty()) {
                    // it has a value after a failure, too
                    MAYBE(none, default_value(ctx, fn.return_type));
                    no_result = "Result := " + none + ";";
                }
                break;
            case FnMode::setter:
                params = all("Done : out Boolean");
                first = "Done := False;";
                break;
            case FnMode::has:
                params = profile.params;
                returns = "Boolean";
                break;
            default:
                params = profile.params;
                returns = return_type;
                break;
        }
        if (!returns.empty() && params.find(" : in out ") != std::string::npos && config.not_spark.empty()) {
            config.not_spark = "the function " + name + " gives a value and changes a parameter";
        }
        std::string needs_first;
        if (mode == FnMode::has || mode == FnMode::setter || mode == FnMode::codec) {
            MAYBE(found, needs_of_body(ctx, fn, mode));
            needs_first = std::move(found);
        }
        std::string result;
        if (mode == FnMode::codec) {
            MAYBE(there, results_of(ctx, ctx.item_id));
            for (auto& r : *there) {
                result += (result.empty() ? "(if St.Ok then " : " and then ") + (there->size() == 1 ? no_paren(r) : r);
            }
            result += result.empty() ? "" : ")";
        }
        const auto head = std::format("{} {}{}{}", returns.empty() ? "procedure" : "function", name, params.empty() ? "" : " (" + params + ")", returns.empty() ? "" : " return " + returns);

        // the accessors of what is in a branch in a branch are for the code of this package only
        bool hidden = false;
        if (auto property = fn.property()) {
            auto decl = ctx.template get_field<"property_decl">(from_weak(*property));
            hidden = decl && is_inner_anon_property(*decl);
        }
        // for the accessor list of unictest (accessor_collect.hpp): the Has_ of a getter has its name, too
        if (!hidden && mode != FnMode::has && (is_getter_func(fn.kind) || is_setter_func(fn.kind))) {
            ctx.output().accessor_functions[get_id(ctx.item_id)] = ebmcodegen::AccessorName{
                .name = name,
                .style = "function",
                .returns = is_setter_func(fn.kind) ? "bool" : mode == FnMode::get ? "optional" : "value",
            };
        }
        CodeWriter spec;
        write_fail_reason(ctx, spec);
        if (mode == FnMode::get) {
            spec.writeln(head);
            spec.writeln("with Pre => ", config.has_names[canonical_id(ctx, ctx.item_id)], profile.has_args.empty() ? "" : " (" + profile.has_args + ")", ";");
        }
        else if (!config.fn.cursors.empty()) {
            spec.writeln(head);
            spec.writeln("with");
            spec.indent_writeln("Pre  => Bgn.Valid (Data, Input)", needs.empty() ? "" : " and then ", needs, ",");
            spec.indent_writeln("Post => Bgn.Valid (Data, Input) and then Bgn.Goes_On (Input'Old, Input)", result.empty() ? "" : " and then ", result, ";");
        }
        else if (!result.empty()) {
            spec.writeln(head);
            spec.writeln("with Post => ", result, ";");
        }
        else if (!needs.empty()) {
            spec.writeln(head);
            spec.writeln("with Pre => ", needs, ";");
        }
        else {
            spec.writeln(head, ";");
        }

        if (mode == FnMode::has) {
            // as an expression, a proof can look into it
            MAYBE(expression, has_expression(ctx, std::vector<ebm::StatementRef>{fn.body}));
            if (expression) {
                config.bodies.writeln(head);
                config.bodies.writeln("is (", needs_first.empty() ? no_paren(*expression) : needs_first + " and then " + *expression, ");");
                config.bodies.writeln();
                (hidden ? config.private_specs : config.specs).write(spec);
                return {};
            }
        }

        config.fn.scopes.emplace_back();
        MAYBE(body, ctx.visit(fn.body));
        auto decls = std::move(config.fn.scopes.back());
        config.fn.scopes.pop_back();
        auto& b = config.bodies;
        // an access to an element is not for SPARK
        if (Result(CodeWriter(body.to_writer())).to_string().find(".Ref (") != std::string::npos) {
            b.writeln(head);
            b.writeln("  with SPARK_Mode => Off");
            b.writeln("is");
        }
        else {
            b.writeln(head, " is");
        }
        for (auto& d : copies) {
            b.indent_writeln(d);
        }
        for (auto& d : decls) {
            b.indent_writeln(d);
        }
        b.writeln("begin");
        {
            auto scope = b.indent_scope();
            if (!first.empty()) {
                b.writeln(first);
            }
            if (!needs_first.empty()) {
                if (mode == FnMode::codec) {
                    // the one who calls gave no state, or not all of it
                    MAYBE(path, ebmcodegen::util::error_path(ctx, from_weak(fn.parent_format)));
                    MAYBE(fail, fail_if(ctx, "not (" + needs_first + ")", fn.kind == ebm::FunctionKind::DECODE ? ebm::ErrorKind::INVALID : ebm::ErrorKind::VALUE, path, "a value of the state that it needs is not there"));
                    b.write(fail);
                }
                else {
                    b.writeln("if not (", needs_first, ") then");
                    b.indent_writeln(mode == FnMode::has ? "return False;" : "return;");
                    b.writeln("end if;");
                }
            }
            if (!no_result.empty()) {
                b.writeln(no_result);
            }
            if (first.empty() && body.to_writer().empty()) {
                b.writeln("null;");
            }
            b.write(body.to_writer());
        }
        b.writeln("end ", name, ";");
        b.writeln();
        (hidden ? config.private_specs : config.specs).write(spec);
        return {};
    }

    // Does the getter give the value, or nothing? A getter of bits always gives a value.
    ebmgen::expected<bool> gives_optional(auto&& ctx, const ebm::FunctionDecl& fn) {
        MAYBE(type, ctx.get(fn.return_type));
        return type.body.kind == ebm::TypeKind::OPTIONAL || type.body.kind == ebm::TypeKind::PTR;
    }

    ebmgen::expected<void> write_function(auto&& ctx) {
        const ebm::FunctionDecl& fn = ctx.func_decl;
        if (fn.kind == ebm::FunctionKind::ENCODE || fn.kind == ebm::FunctionKind::DECODE) {
            MAYBE_VOID(codec, write_function_as(ctx, FnMode::codec));
        }
        else if (is_setter_func(fn.kind)) {
            MAYBE_VOID(setter, write_function_as(ctx, FnMode::setter));
        }
        else if (is_getter_func(fn.kind)) {
            MAYBE(optional, gives_optional(ctx, fn));
            if (optional) {
                MAYBE_VOID(has, write_function_as(ctx, FnMode::has));
            }
            MAYBE_VOID(get, write_function_as(ctx, optional ? FnMode::get : FnMode::plain));
        }
        else {
            MAYBE_VOID(plain, write_function_as(ctx, fn.attribute.can_fail() ? FnMode::fallible : FnMode::plain));
        }
        if (auto wrapper = fn.wrapper_function()) {
            MAYBE(written, ctx.visit(*wrapper));
        }
        return {};
    }

}  // namespace CODEGEN_NAMESPACE
