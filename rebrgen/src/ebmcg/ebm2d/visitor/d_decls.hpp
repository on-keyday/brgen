/*license*/
#pragma once
#include "d_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    inline std::string d_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "BgnErrorKind.shortInput";
            case ebm::ErrorKind::VALUE:
                return "BgnErrorKind.value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "BgnErrorKind.shortOutput";
            case ebm::ErrorKind::UNSUPPORTED:
                return "BgnErrorKind.unsupported";
            default:
                return "BgnErrorKind.invalid";
        }
    }

    // `throw new BgnException(...);`
    inline std::string d_throw(std::string_view kind, std::string_view msg_literal, std::string_view path_literal = "\"\"") {
        return std::format("throw new BgnException({}, {}, -1, 0, {});", kind, msg_literal, path_literal);
    }

    // the members of a union: formats (STRUCT_UNION) or values of types without a common one
    template <typename Ctx>
    expected<std::vector<ebm::TypeRef>> d_union_members(Ctx& ctx, const ebm::Type& type) {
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

    inline bool d_is_union(const ebm::Type& type) {
        return type.body.kind == ebm::TypeKind::STRUCT_UNION ||
               (type.body.kind == ebm::TypeKind::VARIANT && type.body.variant_desc() && is_nil(type.body.variant_desc()->common_type));
    }

    // Each union gets the name of the format and of the field or the property that has it
    // (`<Format><Field>Union`), or the name of its place (ADR 0083)
    template <typename Ctx>
    expected<void> d_collect_unions(Ctx& ctx) {
        std::set<std::string> type_names;
        for (auto& stmt : ctx.module().module().statements) {
            if (stmt.body.kind == ebm::StatementKind::STRUCT_DECL || stmt.body.kind == ebm::StatementKind::ENUM_DECL) {
                type_names.insert(std::string(ctx.identifier(stmt.id)));
            }
        }
        auto add = [&](ebm::TypeRef type_ref, ebm::StatementRef owner_ref, ebm::StatementRef named) -> expected<void> {
            if (is_nil(type_ref) || ctx.config().unions.contains(get_id(type_ref))) {
                return {};
            }
            MAYBE(type, ctx.get(type_ref));
            if (!d_is_union(type)) {
                return {};
            }
            MAYBE(members, d_union_members(ctx, type));
            // the name of the place of the union (ADR 0083) when the field has no name in the .bgn
            // or the name of the format and the field is taken
            const auto place = ctx.module().location_name(get_id(type_ref));
            auto is_taken = [&](const std::string& name) {
                bool taken = type_names.contains(name);
                for (auto& [id, u] : ctx.config().unions) {
                    taken = taken || u.name == name;
                }
                return taken;
            };
            std::string name;
            if (ctx.module().get_identifier(named) || !place) {
                std::string field_name(ctx.identifier(named));
                if (field_name.ends_with("_")) {
                    field_name.pop_back();
                }
                if (!field_name.empty()) {
                    field_name[0] = std::toupper((unsigned char)field_name[0]);
                }
                std::string owner = is_nil(owner_ref) ? "Bgn" : std::string(ctx.identifier(owner_ref));
                name = owner + field_name + "Union";
            }
            else {
                name = *place;
            }
            if (is_taken(name)) {
                name = place ? *place + "_union" : std::format("{}{}", name, get_id(type_ref));
                for (size_t k = 2; place && is_taken(name); k++) {
                    name = std::format("{}_union_{}", *place, k);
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
            if (d_is_union(type) && !ctx.config().unions.contains(get_id(type.id))) {
                MAYBE(members, d_union_members(ctx, type));
                auto place = ctx.module().location_name(get_id(type.id));
                ctx.config().unions[get_id(type.id)] = {place ? *place : std::format("BgnUnion{}", get_id(type.id)), std::move(members)};
            }
        }
        return {};
    }

    // The index of the member `member` in the union `union_type`
    template <typename Ctx>
    expected<size_t> d_union_arm(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::TypeRef& member) {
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
        // the same type of D (ul16 and u16 are both ushort)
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
    expected<std::optional<size_t>> d_union_arm_of_format(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::StatementRef& format) {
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

    // ` = <value>` for a field of the type whose .init of D is not the zero of .bgn: a float
    // (NaN in D), an enum (its first member in D) and a fixed length array of them
    template <typename Ctx>
    expected<std::string> d_field_init(Ctx& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(type, ctx.get(type_ref));
        switch (type.body.kind) {
            case ebm::TypeKind::FLOAT:
            case ebm::TypeKind::ENUM: {
                MAYBE(t, ctx.visit(type_ref));
                return std::format(" = bgnZero!({})", t.to_string());
            }
            case ebm::TypeKind::ARRAY: {
                MAYBE(elem, type.body.element_type());
                MAYBE(e, d_field_init(ctx, elem));
                if (e.empty()) {
                    return std::string();
                }
                MAYBE(t, ctx.visit(type_ref));
                return std::format(" = bgnZero!({})", t.to_string());
            }
            case ebm::TypeKind::VARIANT:
                if (auto desc = type.body.variant_desc(); desc && !is_nil(desc->common_type)) {
                    return d_field_init(ctx, desc->common_type);
                }
                return std::string();
            default:
                return std::string();
        }
    }

    // The struct of each union, and the methods that give a member: `u.arm0` throws if u does not
    // hold it
    template <typename Ctx>
    expected<void> d_write_unions(Ctx& ctx) {
        auto& t = ctx.config().type_section;
        for (auto& [id, u] : ctx.config().unions) {
            t.writeln("struct ", u.name, " {");
            {
                auto scope = t.indent_scope();
                t.writeln("long kind; /// 0: none, i + 1: the member i");
                for (size_t i = 0; i < u.members.size(); i++) {
                    MAYBE(mt, ctx.visit(u.members[i]));
                    MAYBE(init, d_field_init(ctx, u.members[i]));
                    t.writeln(mt.to_writer(), " m", std::to_string(i), init, ";");
                }
                for (size_t i = 0; i < u.members.size(); i++) {
                    MAYBE(mt, ctx.visit(u.members[i]));
                    auto n = std::to_string(i);
                    t.writeln("ref inout(", mt.to_writer(), ") arm", n, "() inout return {");
                    t.indent_writeln(std::format("if (kind != {}) ", i + 1), d_throw("BgnErrorKind.invalid", "\"the union field does not hold the member that is read\""));
                    t.indent_writeln("return m", n, ";");
                    t.writeln("}");
                }
            }
            t.writeln("}");
            t.writeln();
        }
        return {};
    }

    // The value of a new format: `T()`, with the fields whose value is not that of D (a recursive
    // format, an array of them, or a format that has one) written out by name
    template <typename Ctx>
    expected<std::string> d_struct_default(Ctx& ctx, const ebm::StatementRef& format, std::string_view name) {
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
            // a recursive format is a pointer that is made (`new T()`), as the other languages have one
            if (v.starts_with("bgnZero!") || (v.ends_with("()") && ftype.body.kind == ebm::TypeKind::STRUCT)) {
                continue;
            }
            fields += std::format("{}{}: {}", fields.empty() ? "" : ", ", ctx.identifier(f), v);
        }
        return std::format("{}({})", name, fields);
    }

    // A function. A function of a format is a method. A parameter that an expression uses as a long is given
    // as `bgnArg_<name>` and declared again.
    template <typename Ctx>
    expected<Result> d_function_decl(Ctx& ctx) {
        std::string name(ctx.identifier());
        if (auto inner = hoisted_accessor_inner_ident(ctx)) {
            name = d_name(*inner, "_" + name);
        }
        std::string ret = "void";
        if (!is_nil(ctx.func_decl.return_type)) {
            MAYBE(ret_type, ctx.visit(ctx.func_decl.return_type));
            if (!ret_type.to_string().empty()) {
                ret = ret_type.to_string();
            }
        }
        const bool method = !is_nil(ctx.func_decl.parent_format);
        const bool getter = ctx.func_decl.kind == ebm::FunctionKind::PROPERTY_GETTER || ctx.func_decl.kind == ebm::FunctionKind::COMPOSITE_GETTER;
        const bool changes_self = ctx.func_decl.kind == ebm::FunctionKind::DECODE || is_setter_func(ctx.func_decl.kind) || ctx.config().flow->changes_self(ctx.item_id);
        std::string params;
        CodeWriter inner;
        for (const auto& param_ref : ctx.func_decl.params.container) {
            MAYBE(param, ctx.template get_field<"param_decl">(param_ref));
            MAYBE(info, d_type_info(ctx, param.param_type));
            MAYBE(ptype, ctx.visit(param.param_type));
            auto pname = std::string(ctx.identifier(param_ref));
            const bool shared = param.is_state_variable() || param.is_runtime_state();
            if (!params.empty()) {
                params += ", ";
            }
            if (shared || d_same_as_value(info)) {
                params += std::format("{}{} {}", shared ? "ref " : "", ptype.to_string(), pname);
                continue;
            }
            // a parameter is a value of an expression in the body
            auto given = "bgnArg_" + pname;
            params += std::format("{} {}", ptype.to_string(), given);
            MAYBE(v, d_to_value(ctx, param.param_type, given));
            MAYBE(vt, d_value_type(ctx, param.param_type));
            inner.writeln(vt, " ", pname, " = ", v, ";");
        }
        if (method && getter && ctx.func_decl.params.container.empty() && ret != "void") {
            name = accessor_name(ctx, from_weak(ctx.func_decl.parent_format), name);
        }
        else if (is_setter_func(ctx.func_decl.kind)) {
            name = d_name("set_", name);
        }
        CodeWriter w;
        // no method is const: a slice or a pointer of a const value is const, and the value that
        // it gives would have to be copied (ADR 0082: the public encode is const)
        (void)changes_self;
        // a codec that takes a BgnReader or a BgnWriter is of the module (ADR 0079): a program decodes
        // and encodes with the ones of arrays of bytes
        const bool of_module = params.find("ref BgnReader ") != std::string::npos || params.find("ref BgnWriter ") != std::string::npos;
        w.writeln(of_module ? "private " : "", ret, " ", name, "(", params, ") {");
        {
            MAYBE(body, ctx.visit(ctx.func_decl.body));
            inner.write(body.to_writer());
        }
        {
            auto scope = w.indent_scope();
            w.write(inner);
        }
        w.writeln("}");
        // a getter of a member of a union gives a copy; the setters change the member by this one
        if (method && getter && ctx.func_decl.params.container.empty() && !ret.ends_with("*") && (ctx.is(ebm::TypeKind::PTR, ctx.func_decl.return_type) || ctx.is(ebm::TypeKind::OPTIONAL, ctx.func_decl.return_type))) {
            MAYBE(ret_kind_type, ctx.get(ctx.func_decl.return_type));
            auto pointee = ret_kind_type.body.kind == ebm::TypeKind::PTR ? *ret_kind_type.body.pointee_type() : *ret_kind_type.body.inner_type();
            MAYBE(pointee_kind, ctx.get(pointee));
            if (d_is_union(pointee_kind)) {
                // a union made from the member of a branch: not a field that can be changed
                goto no_ref_getter;
            }
            MAYBE(pointee_type, ctx.visit(pointee));
            ctx.config().getter_as_var = true;
            ctx.config().getter_var_failed = false;
            ctx.config().getter_var_type = pointee_type.to_string();
            auto body = ctx.visit(ctx.func_decl.body);
            ctx.config().getter_as_var = false;
            if (!body) {
                return unexpect_error(std::move(body.error()));
            }
            if (!ctx.config().getter_var_failed) {
                w.writeln("ref ", pointee_type.to_string(), " ", d_name(accessor_name(ctx, from_weak(ctx.func_decl.parent_format), name), "Ref"), "() return {");
                {
                    auto scope = w.indent_scope();
                    w.write(body->to_writer());
                    w.writeln(d_throw("BgnErrorKind.invalid", "\"the field is not present\""));
                }
                w.writeln("}");
            }
        }
    no_ref_getter:
        if (auto wrapper_ref = ctx.func_decl.wrapper_function()) {
            MAYBE(wrapper, ctx.visit(*wrapper_ref));
            w.write(wrapper.to_writer());
        }
        return w;
    }

    // The object that a method is called on: a place (a method that changes it changes the object
    // itself, not a copy), and the object of a pointer
    template <typename Ctx>
    expected<std::string> d_receiver(Ctx& ctx, const ebm::ExpressionRef& base_ref) {
        auto saved = ctx.config().as_place;
        ctx.config().as_place = true;
        auto base = d_place(ctx, base_ref);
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
    expected<Result> d_member_access(Ctx& mctx) {
        const bool as_place = mctx.config().as_place;
        mctx.config().as_place = false;
        auto emit_getter_call = [&](std::string_view name, const FuncParamNames& params, const ebm::FunctionDecl& getter, bool on_outer) -> expected<Result> {
            std::string base;
            if (on_outer) {
                base = "this";
            }
            else if (as_place) {
                MAYBE(b, d_receiver(mctx, mctx.base));
                base = b;
            }
            else {
                MAYBE(base_str, mctx.visit(mctx.base));
                base = base_str.to_string();
                // a method of a format is called on what a pointer points to
                if (auto be = mctx.get(mctx.base); be && be->body.kind != ebm::ExpressionKind::SELF && !is_nil(be->body.type) && mctx.is(ebm::TypeKind::RECURSIVE_STRUCT, be->body.type)) {
                    base = std::format("bgnDeref({})", base);
                }
            }
            std::string call = params.params.empty() ? std::format("{}.{}()", base, accessor_name(mctx, from_weak(getter.parent_format), std::string(name))) : std::format("{}.{}({})", base, name, params.state_args);
            if (as_place && params.params.empty() && !is_nil(getter.return_type)) {
                // a pointer is changed through itself
                MAYBE(ret_type, mctx.visit(getter.return_type));
                if (ret_type.to_string().ends_with("*")) {
                    return Result(call);
                }
            }
            if (as_place && params.params.empty()) {
                // the field itself, to change it
                return Result(std::format("{}.{}()", base, d_name(accessor_name(mctx, from_weak(getter.parent_format), std::string(name)), "Ref")));
            }
            MAYBE(v, d_to_value(mctx, getter.return_type, call));
            if (mctx.config().getter_as_option == get_id(mctx.item_id)) {
                return Result(v);
            }
            MAYBE(v2, d_to_value_of(mctx, getter.return_type, mctx.type, v));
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
                            ? d_name(prop_info->hoisted_method_name("_"), "")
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
            // a method of the struct: `base.f` of a call
            MAYBE(base, d_receiver(mctx, mctx.base));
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
                MAYBE(arm, d_union_arm_of_format(mctx, base_expr.body.type, from_weak(fd->parent_struct)));
                if (arm) {
                    base = std::format("{}.arm{}()", base, *arm);
                }
            }
        }
        std::string access = std::format("{}.{}", base, ident);
        if (as_place) {
            return Result(access);
        }
        MAYBE(v, d_to_value(mctx, mctx.type, access));
        return Result(v);
    }

    // The arguments are of the types of the parameters, and the value is one of an expression
    template <typename Ctx>
    expected<Result> d_call(Ctx& ctx) {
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
                // the receiver is a place only for a method that changes it: in a const method, a
                // field through a ref getter cannot be one
                const bool var_self = fd->kind == ebm::FunctionKind::DECODE || is_setter_func(fd->kind) || ctx.config().flow->changes_self(func->id);
                std::string base;
                if (var_self) {
                    MAYBE(b, d_receiver(ctx, base_ref));
                    base = std::move(b);
                    // a decode into a recursive format makes its value when the pointer is null (a
                    // value that is there, as in decodeInto, has null there); one that is there is read into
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
                target = "this." + target;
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
                MAYBE(k, d_to_kept(ctx, arg_type, param.param_type, a));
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
        MAYBE(v, d_to_value(ctx, fd->return_type, call));
        return Result(v);
    }

}  // namespace CODEGEN_NAMESPACE
