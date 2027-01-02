/*license*/
#pragma once
#include "nim_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    inline std::string nim_export(std::string_view name) {
        return std::string(name) + "*";
    }

    // A member of an enum is a constant `<Enum>_<member>`: Nim has one scope for the types and the
    // constants of a module, so that `Tag.integer` and a format `Integer` could not be both
    inline std::string nim_enum_member(std::string_view enum_name, std::string_view member) {
        return nim_name(enum_name, "_" + nim_join(member, ""));
    }

    inline std::string nim_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "bekShortInput";
            case ebm::ErrorKind::VALUE:
                return "bekValue";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "bekShortOutput";
            case ebm::ErrorKind::UNSUPPORTED:
                return "bekUnsupported";
            default:
                return "bekInvalid";
        }
    }

    // The types, the functions and the globals of the file are in one scope of Nim: two of them
    // whose names are one in Nim are an error (ADR 0044: no number is added)
    template <typename Ctx>
    expected<void> nim_check_top_level_names(Ctx& ctx) {
        struct Seen {
            std::string name;
            ebm::StatementRef ref;
        };
        std::unordered_map<std::string, Seen> seen;
        auto describe = [&](ebm::StatementRef ref, const std::string& name) {
            auto text = name;
            if (auto loc = ctx.module().get_debug_loc(to_any_ref(ref))) {
                text += std::format(" (line {}, column {})", loc->line.value(), loc->column.value());
            }
            return text;
        };
        for (auto& stmt : ctx.module().module().statements) {
            bool top = false;
            switch (stmt.body.kind) {
                case ebm::StatementKind::STRUCT_DECL:
                case ebm::StatementKind::ENUM_DECL:
                    top = true;
                    break;
                case ebm::StatementKind::FUNCTION_DECL: {
                    auto fd = stmt.body.func_decl();
                    top = fd && is_nil(fd->parent_format);
                    break;
                }
                default:
                    break;
            }
            if (auto ed = stmt.body.enum_decl()) {
                // the members of an enum are constants of one scope
                std::unordered_map<std::string, std::pair<std::string, ebm::StatementRef>> members;
                for (auto& m : ed->members.container) {
                    auto mid = ctx.module().get_identifier(m);
                    if (!mid) {
                        continue;
                    }
                    auto [mit, ins] = members.try_emplace(nim_normalize(nim_fix_name(mid->body.data)), mid->body.data, m);
                    if (!ins && get_id(mit->second.second) != get_id(m)) {
                        return unexpect_error("name collision: {} and {} are members of {} that are one name in Nim, which does not tell case and `_` after the first letter; rename one of them",
                                              describe(mit->second.second, mit->second.first), describe(m, mid->body.data), std::string(ctx.identifier(stmt.id)));
                    }
                }
            }
            if (!top) {
                continue;
            }
            auto id = ctx.module().get_identifier(stmt.id);
            // a struct without a name in the .bgn has the name of its place (ADR 0083)
            if (!id && !ctx.module().location_name(get_id(stmt.id))) {
                continue;
            }
            std::string given = id ? id->body.data : std::string(ctx.identifier(stmt.id));
            auto name = nim_fix_name(given);
            auto key = nim_normalize(name);
            auto [it, inserted] = seen.try_emplace(key, Seen{given, stmt.id});
            if (inserted || get_id(it->second.ref) == get_id(stmt.id)) {
                continue;
            }
            return unexpect_error("name collision: {} and {} are one name in Nim, which does not tell case and `_` after the first letter; rename one of them",
                                  describe(it->second.ref, it->second.name), describe(stmt.id, given));
        }
        return {};
    }

    // The Nim name of a type that is named after its place (ADR 0083): Bgn in front, as the other
    // names that the .bgn does not give. The names of the place differ without case only, and Nim
    // does not tell `_` after the first letter either (MapHeader_size_value_case1 and
    // Map_header_size_value_case1 of thrift_compact_protocol.bgn): the second gets a number
    template <typename Config>
    std::string nim_place_name(Config& config, const std::string& place) {
        if (auto found = config.place_names.find(place); found != config.place_names.end()) {
            return found->second;
        }
        auto name = "Bgn" + nim_fix_name(place);
        for (size_t k = 2; config.place_names_used.contains(nim_normalize(name)); k++) {
            name = std::format("Bgn{}_{}", nim_fix_name(place), k);
        }
        config.place_names_used.insert(nim_normalize(name));
        config.place_names[place] = name;
        return name;
    }

    // the members of a union: formats (STRUCT_UNION) or values of types without a common one
    template <typename Ctx>
    expected<std::vector<ebm::TypeRef>> nim_union_members(Ctx& ctx, const ebm::Type& type) {
        std::vector<ebm::TypeRef> members;
        if (auto su = type.body.struct_union_desc()) {
            for (auto& m : su->variant_desc.members.container) {
                members.push_back(m);
            }
        }
        else if (auto vd = type.body.variant_desc()) {
            for (auto& m : vd->members.container) {
                members.push_back(m);
            }
        }
        return members;
    }

    inline bool nim_is_union(const ebm::Type& type) {
        return type.body.kind == ebm::TypeKind::STRUCT_UNION ||
               (type.body.kind == ebm::TypeKind::VARIANT && type.body.variant_desc() && is_nil(type.body.variant_desc()->common_type));
    }

    // Each union gets the name of the format and of the field or the property that has it
    // (`<Format><Field>Union`), or the name of its place (ADR 0083)
    template <typename Ctx>
    expected<void> nim_collect_unions(Ctx& ctx) {
        auto add = [&](ebm::TypeRef type_ref, ebm::StatementRef owner_ref, ebm::StatementRef named) -> expected<void> {
            if (is_nil(type_ref) || ctx.config().unions.contains(get_id(type_ref))) {
                return {};
            }
            MAYBE(type, ctx.get(type_ref));
            if (!nim_is_union(type)) {
                return {};
            }
            MAYBE(members, nim_union_members(ctx, type));
            // the name of the place of the union (ADR 0083) when the field has no name in the .bgn
            // or the name of the format and the field is taken
            const auto place = ctx.module().location_name(get_id(type_ref));
            std::string name;
            if (ctx.module().get_identifier(named) || !place) {
                std::string field_name(ctx.identifier(named));
                if (!field_name.empty()) {
                    field_name[0] = std::toupper((unsigned char)field_name[0]);
                }
                std::string owner = is_nil(owner_ref) ? "Bgn" : std::string(ctx.identifier(owner_ref));
                name = nim_join(owner, nim_join(field_name, "Union"));
            }
            else {
                name = nim_place_name(ctx.config(), *place);
            }
            for (auto& [id, u] : ctx.config().unions) {
                if (nim_normalize(u.name) == nim_normalize(name)) {
                    name = place ? nim_place_name(ctx.config(), *place + "_union") : std::format("{}{}", name, get_id(type_ref));
                    break;
                }
            }
            ctx.config().unions[get_id(type_ref)] = {name, std::move(members)};
            return {};
        };
        for (auto& stmt : ctx.module().module().statements) {
            if (auto fd = stmt.body.field_decl()) {
                MAYBE_VOID(a, add(fd->field_type, from_weak(fd->parent_struct), stmt.id));
            }
            else if (auto pd = stmt.body.property_decl()) {
                MAYBE_VOID(a, add(pd->property_type, from_weak(pd->parent_format), stmt.id));
            }
        }
        for (auto& type : ctx.module().module().types) {
            if (nim_is_union(type) && !ctx.config().unions.contains(get_id(type.id))) {
                MAYBE(members, nim_union_members(ctx, type));
                auto place = ctx.module().location_name(get_id(type.id));
                ctx.config().unions[get_id(type.id)] = {place ? nim_place_name(ctx.config(), *place) : std::format("BgnUnion{}", get_id(type.id)), std::move(members)};
            }
        }
        return {};
    }

    // The index of the member `member` in the union `union_type`
    template <typename Ctx>
    expected<size_t> nim_union_arm(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::TypeRef& member) {
        auto it = ctx.config().unions.find(get_id(union_type));
        if (it == ctx.config().unions.end()) {
            return unexpect_error("not a union of a field: type {}", get_id(union_type));
        }
        auto& ms = it->second.members;
        for (size_t i = 0; i < ms.size(); i++) {
            if (get_id(ms[i]) == get_id(member)) {
                return i;
            }
        }
        // a member that is a group of integers kept in a common one (u8 | u16 as u32)
        for (size_t i = 0; i < ms.size(); i++) {
            MAYBE(t, ctx.get(ms[i]));
            if (auto vd = t.body.variant_desc(); vd && t.body.kind == ebm::TypeKind::VARIANT && !is_nil(vd->common_type)) {
                for (auto& inner : vd->members.container) {
                    if (get_id(inner) == get_id(member)) {
                        return i;
                    }
                }
            }
        }
        // the same format by another type reference
        MAYBE(m, ctx.get(member));
        if (auto id = m.body.id()) {
            for (size_t i = 0; i < ms.size(); i++) {
                MAYBE(t, ctx.get(ms[i]));
                if (auto tid = t.body.id(); tid && get_id(*tid) == get_id(*id)) {
                    return i;
                }
            }
        }
        // the same type of Nim (ul16 and u16 are both uint16)
        MAYBE(wanted, ctx.visit(member));
        for (size_t i = 0; i < ms.size(); i++) {
            MAYBE(t, ctx.visit(ms[i]));
            if (t.to_string() == wanted.to_string()) {
                return i;
            }
        }
        // an integer that the union keeps in a wider one
        if (m.body.kind == ebm::TypeKind::UINT || m.body.kind == ebm::TypeKind::INT) {
            for (int pass_ = 0; pass_ < 2; pass_++) {
                for (size_t i = 0; i < ms.size(); i++) {
                    MAYBE(t0, ctx.get(ms[i]));
                    ebm::TypeRef t_ref = ms[i];
                    if (auto vd = t0.body.variant_desc(); vd && t0.body.kind == ebm::TypeKind::VARIANT && !is_nil(vd->common_type)) {
                        t_ref = vd->common_type;
                    }
                    MAYBE(t, ctx.get(t_ref));
                    if ((t.body.kind == m.body.kind || (pass_ == 1 && (t.body.kind == ebm::TypeKind::UINT || t.body.kind == ebm::TypeKind::INT))) &&
                        t.body.size() && m.body.size() && t.body.size()->value() >= m.body.size()->value()) {
                        return i;
                    }
                }
            }
        }
        std::string names;
        for (auto& m : ms) {
            MAYBE(t, ctx.visit(m));
            names += " " + t.to_string();
        }
        return unexpect_error("type {} ({}) is not a member of the union {} ({})", get_id(member), wanted.to_string(), it->second.name, names);
    }

    // The index of the member whose format is `format`
    template <typename Ctx>
    expected<std::optional<size_t>> nim_union_arm_of_format(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::StatementRef& format) {
        auto it = ctx.config().unions.find(get_id(union_type));
        if (it == ctx.config().unions.end()) {
            return std::nullopt;
        }
        auto& ms = it->second.members;
        for (size_t i = 0; i < ms.size(); i++) {
            MAYBE(t, ctx.get(ms[i]));
            if (auto tid = t.body.id(); tid && get_id(*tid) == get_id(format)) {
                return i;
            }
        }
        return std::nullopt;
    }

    // The object of each union, and the procs that give a member: `u.arm0` raises if u does not
    // hold it (Nim's own check of a variant object is a Defect, which -d:danger removes)
    template <typename Ctx>
    expected<void> nim_write_unions(Ctx& ctx) {
        auto& t = ctx.config().type_section;
        auto& p = ctx.config().const_section;
        for (auto& [id, u] : ctx.config().unions) {
            auto scope = t.indent_scope();
            t.writeln(nim_export(u.name), " = object");
            {
                auto scope2 = t.indent_scope();
                t.writeln("kind*: int ## 0: none, i + 1: the member i");
                for (size_t i = 0; i < u.members.size(); i++) {
                    MAYBE(mt, ctx.visit(u.members[i]));
                    t.writeln("m", std::to_string(i), "*: ", mt.to_writer());
                }
            }
            for (size_t i = 0; i < u.members.size(); i++) {
                MAYBE(mt, ctx.visit(u.members[i]));
                auto n = std::to_string(i);
                auto check = std::format("  if u.kind != {}: raise newBgnError(bekInvalid, \"the union field does not hold the member that is read\")", i + 1);
                const bool is_ref = mt.to_string().starts_with("ref ");
                p.writeln("proc arm", n, "*(u: ", u.name, "): ", is_ref ? "" : "lent ", mt.to_writer(), " =");
                p.writeln(check);
                p.writeln("  u.m", n);
                p.writeln();
                p.writeln("proc arm", n, "*(u: var ", u.name, "): var ", mt.to_writer(), " =");
                p.writeln(check);
                p.writeln("  u.m", n);
                p.writeln();
            }
        }
        return {};
    }

    // The value of a new format: `T()`, with the fields whose value is not zero (a recursive format,
    // an array of them, or a format that has one) written out. They cannot be field defaults: a
    // field default is checked where the type is declared, before the format that it makes is
    template <typename Ctx>
    expected<std::string> nim_struct_default(Ctx& ctx, const ebm::StatementRef& format, std::string_view name) {
        MAYBE(decl, ctx.template get_field<"struct_decl">(format));
        std::string fields;
        for (auto& f : decl.fields.container) {
            auto field = ctx.template get_field<"field_decl">(f);
            if (!field || field->is_state_variable()) {
                continue;
            }
            MAYBE(ftype, ctx.get(field->field_type));
            if (ftype.body.kind != ebm::TypeKind::ARRAY && ftype.body.kind != ebm::TypeKind::STRUCT && ftype.body.kind != ebm::TypeKind::RECURSIVE_STRUCT) {
                continue;
            }
            MAYBE(d, ebmcodegen::util::as_DEFAULT_VALUE(ctx, field->field_type));
            auto v = d.to_string();
            // a recursive format is a ref that is made (`(ref T)()`), as the other languages have one
            if (v.starts_with("default(") || (v.ends_with("()") && ftype.body.kind != ebm::TypeKind::RECURSIVE_STRUCT)) {
                continue;
            }
            fields += std::format("{}{}: {}", fields.empty() ? "" : ", ", ctx.identifier(f), v);
        }
        return std::format("{}({})", name, fields);
    }

    // The name of a getter: a field of the format of the same name in Nim makes it `nameX`
    template <typename Ctx>
    std::string nim_accessor_name(Ctx& ctx, const ebm::StatementRef& format, std::string name) {
        auto decl = ctx.template get_field<"struct_decl">(format);
        if (!decl) {
            return name;
        }
        for (auto& f : decl->fields.container) {
            if (ctx.get_kind(f) == ebm::StatementKind::FIELD_DECL && nim_normalize(ctx.identifier(f)) == nim_normalize(name)) {
                return nim_name(name, "X");
            }
        }
        return name;
    }

    // A proc. A proc of a format has `self` first: `var` where it changes the format (decode and
    // the setters). A getter without parameters is called without parentheses. Each proc has a
    // forward declaration, so that the order of the procs does not matter.
    template <typename Ctx>
    expected<Result> nim_function_decl(Ctx& ctx) {
        std::string name(ctx.identifier());
        if (auto inner = hoisted_accessor_inner_ident(ctx)) {
            name = nim_name(*inner, "_" + name);
        }
        std::string ret;
        if (!is_nil(ctx.func_decl.return_type)) {
            MAYBE(ret_type, ctx.visit(ctx.func_decl.return_type));
            ret = ret_type.to_string();
        }
        const bool method = !is_nil(ctx.func_decl.parent_format);
        const bool getter = ctx.func_decl.kind == ebm::FunctionKind::PROPERTY_GETTER || ctx.func_decl.kind == ebm::FunctionKind::COMPOSITE_GETTER;
        const bool changes_self = ctx.func_decl.kind == ebm::FunctionKind::DECODE || is_setter_func(ctx.func_decl.kind) || ctx.config().flow->changes_self(ctx.item_id);
        std::string params;
        if (method) {
            params = std::format("self: {}{}", changes_self ? "var " : "", ctx.identifier(ctx.func_decl.parent_format));
        }
        for (const auto& param_ref : ctx.func_decl.params.container) {
            MAYBE(param, ctx.visit(param_ref));
            if (!params.empty()) {
                params += ", ";
            }
            params += param.to_string();
        }
        if (method && getter && ctx.func_decl.params.container.empty() && !ret.empty()) {
            name = nim_accessor_name(ctx, from_weak(ctx.func_decl.parent_format), name);
        }
        else if (is_setter_func(ctx.func_decl.kind)) {
            name = nim_name("set_", name);
        }
        // a codec that takes a BgnReader or a BgnWriter is of the module (ADR 0079): a program decodes
        // and encodes with the ones of arrays of bytes
        const bool of_module = params.find(": var BgnReader") != std::string::npos || params.find(": var BgnWriter") != std::string::npos;
        auto head = std::format("proc {}({}){}", of_module ? name : nim_export(name), params, ret.empty() ? "" : ": " + ret);
        ctx.config().forward_decls.writeln(head);
        CodeWriter w;
        w.writeln(head, " =");
        CodeWriter inner;
        {
            // Nim passes a large value by reference: a function that changes self or a state may
            // change what a parameter refers to (`g(self.d)` and `self.d[0] = 9` in g), so such a
            // parameter is copied where the function starts
            bool changes_other = changes_self;
            for (const auto& param_ref : ctx.func_decl.params.container) {
                if (auto param = ctx.template get_field<"param_decl">(param_ref); param && (param->is_state_variable() || param->is_runtime_state())) {
                    changes_other = true;
                }
            }
            // a parameter is a value of an expression in the body
            for (const auto& param_ref : ctx.func_decl.params.container) {
                MAYBE(param, ctx.template get_field<"param_decl">(param_ref));
                MAYBE(info, nim_type_info(ctx, param.param_type));
                auto pname = ctx.identifier(param_ref);
                const bool is_stored = ebmcodegen::util::is_copied_parameter(ctx, param_ref);
                if (changes_other && info.value == NimValue::other && !param.is_state_variable() && !param.is_runtime_state()) {
                    MAYBE(ptype, ctx.get(param.param_type));
                    if (ptype.body.kind == ebm::TypeKind::ARRAY || ptype.body.kind == ebm::TypeKind::VECTOR || ptype.body.kind == ebm::TypeKind::STRUCT) {
                        // not `var p = p`: ARC makes a variable that is not changed a view of the
                        // parameter (a cursor), which is the same reference
                        if (is_stored) {
                            ctx.config().variable_parameters.insert(get_id(param_ref));
                        }
                        inner.writeln(is_stored ? "var " : "let ", pname, " = bgnCopy(", pname, ")");
                        continue;
                    }
                }
                if (nim_same_as_value(info)) {
                    // (a ref is copied at the start of the body: Statement_dispatch_after)
                    if (is_stored && !ebmcodegen::util::is_shared_type(ctx, *ctx.config().value_sharing, param.param_type)) {
                        ctx.config().variable_parameters.insert(get_id(param_ref));
                        inner.writeln("var ", pname, " = ", pname);
                    }
                    continue;
                }
                MAYBE(v, nim_to_value(ctx, param.param_type, std::string(pname)));
                if (is_stored) {
                    ctx.config().variable_parameters.insert(get_id(param_ref));
                }
                inner.writeln(is_stored ? "var " : "let ", pname, " = ", v);
            }
            MAYBE(body, ctx.visit(ctx.func_decl.body));
            inner.write(body.to_writer());
        }
        {
            auto scope = w.indent_scope();
            if (inner.to_string().find_first_not_of(" \r\n") == std::string::npos) {
                w.writeln("discard");
            }
            else {
                w.write(inner);
            }
        }
        w.writeln();
        // a getter of a member of a union gives a copy; the setters change the member by this one
        if (method && getter && ctx.func_decl.params.container.empty() && !ret.starts_with("ref ") && (ctx.is(ebm::TypeKind::PTR, ctx.func_decl.return_type) || ctx.is(ebm::TypeKind::OPTIONAL, ctx.func_decl.return_type))) {
            MAYBE(ret_kind_type, ctx.get(ctx.func_decl.return_type));
            auto pointee = ret_kind_type.body.kind == ebm::TypeKind::PTR ? *ret_kind_type.body.pointee_type() : *ret_kind_type.body.inner_type();
            MAYBE(pointee_kind, ctx.get(pointee));
            if (nim_is_union(pointee_kind)) {
                // a union made from the member of a branch: not a field that can be changed
                goto no_var_getter;
            }
            MAYBE(pointee_type, ctx.visit(pointee));
            auto var_head = std::format("proc {}(self: var {}): var {}", nim_export(nim_name(name, "Var")), ctx.identifier(ctx.func_decl.parent_format), pointee_type.to_string());
            ctx.config().getter_as_var = true;
            ctx.config().getter_var_failed = false;
            ctx.config().getter_var_type = pointee_type.to_string();
            auto body = ctx.visit(ctx.func_decl.body);
            ctx.config().getter_as_var = false;
            if (!body) {
                return unexpect_error(std::move(body.error()));
            }
            if (!ctx.config().getter_var_failed) {
                ctx.config().forward_decls.writeln(var_head);
                w.writeln(var_head, " =");
                {
                    auto scope = w.indent_scope();
                    w.write(body->to_writer());
                    w.writeln("raise newBgnError(bekInvalid, \"the field is not present\")");
                }
                w.writeln();
            }
        }
    no_var_getter:
        if (auto wrapper_ref = ctx.func_decl.wrapper_function()) {
            MAYBE(wrapper, ctx.visit(*wrapper_ref));
            w.write(wrapper.to_writer());
        }
        return w;
    }

    // The object that a proc is called on: a place (a proc that changes it changes the object
    // itself, not a copy), and the object of a ref
    template <typename Ctx>
    expected<std::string> nim_receiver(Ctx& ctx, const ebm::ExpressionRef& base_ref) {
        auto saved = ctx.config().as_place;
        ctx.config().as_place = true;
        auto base = nim_place(ctx, base_ref);
        ctx.config().as_place = saved;
        if (!base) {
            return unexpect_error(std::move(base.error()));
        }
        MAYBE(base_expr, ctx.get(base_ref));
        if (base_expr.body.kind != ebm::ExpressionKind::SELF && !is_nil(base_expr.body.type) && ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, base_expr.body.type)) {
            return std::format("bgnDeref({})", *base);
        }
        return *base;
    }

    template <typename Ctx>
    expected<Result> nim_member_access(Ctx& mctx) {
        const bool as_place = mctx.config().as_place;
        mctx.config().as_place = false;
        auto emit_getter_call = [&](std::string_view name, const FuncParamNames& params, const ebm::FunctionDecl& getter, bool on_outer) -> expected<Result> {
            std::string base;
            if (on_outer) {
                base = "self";
            }
            else if (as_place) {
                MAYBE(b, nim_receiver(mctx, mctx.base));
                base = b;
            }
            else {
                MAYBE(base_str, mctx.visit(mctx.base));
                base = base_str.to_string();
                // a proc of a format is not called on a ref of it
                if (auto be = mctx.get(mctx.base); be && be->body.kind != ebm::ExpressionKind::SELF && !is_nil(be->body.type) && mctx.is(ebm::TypeKind::RECURSIVE_STRUCT, be->body.type)) {
                    base = std::format("bgnDeref({})", base);
                }
            }
            std::string call = params.params.empty() ? std::format("{}.{}", base, nim_accessor_name(mctx, from_weak(getter.parent_format), std::string(name))) : std::format("{}.{}({})", base, name, params.state_args);
            if (as_place && params.params.empty() && !is_nil(getter.return_type)) {
                // a ref is changed through itself
                MAYBE(ret_type, mctx.visit(getter.return_type));
                if (ret_type.to_string().starts_with("ref ")) {
                    return Result(call);
                }
            }
            if (as_place && params.params.empty()) {
                // the field itself, to change it
                return Result(std::format("{}.{}", base, nim_name(nim_accessor_name(mctx, from_weak(getter.parent_format), std::string(name)), "Var")));
            }
            MAYBE(v, nim_to_value(mctx, getter.return_type, call));
            if (mctx.config().getter_as_option == get_id(mctx.item_id)) {
                return Result(v);
            }
            MAYBE(v2, nim_to_value_of(mctx, getter.return_type, mctx.type, v));
            return Result(v2);
        };
        // a function of an imported file is in this file
        if (mctx.template get_field<"base.body.id.import_decl">(mctx.item_id)) {
            MAYBE(member_only, mctx.identifier(mctx.member));
            return Result(std::string(member_only));
        }
        MAYBE(prop_info, analyze_property_member_access(mctx, mctx.member, false));
        if (prop_info && prop_info->getter && !is_nil(prop_info->getter->parent_format)) {
            auto name = prop_info->inner_anon
                            ? nim_name(prop_info->hoisted_method_name("_"), "")
                            : std::string(mctx.identifier(prop_info->getter_ref));
            return emit_getter_call(name, prop_info->getter_params, *prop_info->getter, prop_info->inner_anon);
        }
        auto member_stmt = mctx.template get_field<"member.body.id.instance">();
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FUNCTION_DECL) {
            auto fd = member_stmt->body.func_decl();
            if (fd &&
                (fd->kind == ebm::FunctionKind::PROPERTY_GETTER || fd->kind == ebm::FunctionKind::COMPOSITE_GETTER) &&
                !is_nil(fd->parent_format)) {
                MAYBE(getter_params, collect_func_param_names(mctx, *fd));
                return emit_getter_call(mctx.identifier(member_stmt->id), getter_params, *fd, false);
            }
        }
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FUNCTION_DECL) {
            // a proc of the object: `base.f` of a call
            MAYBE(base, nim_receiver(mctx, mctx.base));
            MAYBE(fname, mctx.identifier(mctx.member));
            return Result(std::format("{}.{}", base, fname));
        }
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            if (auto fd = member_stmt->body.field_decl(); fd && fd->is_state_variable()) {
                MAYBE(member_ident, mctx.identifier(mctx.member));
                return Result(std::string(member_ident));
            }
        }
        if (as_place) {
            mctx.config().as_place = true;
        }
        auto base_res = mctx.visit(mctx.base);
        mctx.config().as_place = false;
        if (!base_res) {
            return unexpect_error(std::move(base_res.error()));
        }
        MAYBE(ident, mctx.identifier(mctx.member));
        std::string base = base_res->to_string();
        // a member of a union field: the member is taken out of the union
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            MAYBE(base_expr, mctx.get(mctx.base));
            if (auto fd = member_stmt->body.field_decl(); fd && !is_nil(fd->parent_struct)) {
                MAYBE(arm, nim_union_arm_of_format(mctx, base_expr.body.type, from_weak(fd->parent_struct)));
                if (arm) {
                    base = std::format("{}.arm{}", base, *arm);
                }
            }
        }
        std::string access = std::format("{}.{}", base, ident);
        if (as_place) {
            return Result(access);
        }
        MAYBE(v, nim_to_value(mctx, mctx.type, access));
        return Result(v);
    }

    // The arguments are of the types of the parameters, and the value is one of an expression
    template <typename Ctx>
    expected<Result> nim_call(Ctx& ctx) {
        MAYBE(callee, ctx.get(ctx.call_desc.callee));
        std::string target;
        const ebm::FunctionDecl* fd = nullptr;
        if (callee.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            MAYBE(member, callee.body.member());
            auto func = ctx.template get_field<"body.id.instance">(member);
            if (!func || func->body.kind != ebm::StatementKind::FUNCTION_DECL) {
                return pass;
            }
            fd = func->body.func_decl();
            if (!fd) {
                return pass;
            }
            if (is_nil(fd->parent_format)) {
                // a function of an imported file is in this file
                target = ctx.identifier(func->id);
            }
            else {
                MAYBE(base_ref, callee.body.base());
                // the receiver is a place only for a function that takes `var self`: in a function
                // whose self is not var, a field through a var getter cannot be one
                const bool var_self = fd->kind == ebm::FunctionKind::DECODE || is_setter_func(fd->kind) || ctx.config().flow->changes_self(func->id);
                std::string base;
                if (var_self) {
                    MAYBE(b, nim_receiver(ctx, base_ref));
                    base = std::move(b);
                    // a decode into a recursive format makes its object when the ref is nil (a value
                    // that is there, as in decodeInto, has nil there); one that is there is read into
                    if (fd->kind == ebm::FunctionKind::DECODE && base.starts_with("bgnDeref(")) {
                        base = "bgnMade(" + base.substr(std::string_view("bgnDeref(").size());
                    }
                }
                else {
                    MAYBE(b, ctx.visit(base_ref));
                    base = b.to_string();
                    if (auto be = ctx.get(base_ref); be && be->body.kind != ebm::ExpressionKind::SELF && !is_nil(be->body.type) && ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, be->body.type)) {
                        base = std::format("bgnDeref({})", base);
                    }
                }
                target = std::format("{}.{}", base, ctx.identifier(func->id));
            }
        }
        else if (callee.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, callee.body.id());
            fd = ctx.template get_field<"func_decl">(from_weak(id));
            if (!fd) {
                return pass;
            }
            target = ctx.identifier(from_weak(id));
            if (!is_nil(fd->parent_format)) {
                target = "self." + target;
            }
        }
        else {
            return pass;
        }
        std::string args;
        size_t i = 0;
        for (auto& arg : ctx.call_desc.arguments.container) {
            MAYBE(arg_str, ctx.visit(arg));
            std::string a = arg_str.to_string();
            if (i < fd->params.container.size()) {
                MAYBE(param, ctx.template get_field<"param_decl">(fd->params.container[i]));
                MAYBE(arg_type, effective_type(ctx, arg));
                MAYBE(k, nim_to_kept(ctx, arg_type, param.param_type, a));
                a = std::move(k);
            }
            if (i != 0) {
                args += ", ";
            }
            args += a;
            i++;
        }
        auto call = std::format("{}({})", target, args);
        if (is_nil(fd->return_type)) {
            return Result(call);
        }
        MAYBE(v, nim_to_value(ctx, fd->return_type, call));
        return Result(v);
    }

}  // namespace CODEGEN_NAMESPACE
