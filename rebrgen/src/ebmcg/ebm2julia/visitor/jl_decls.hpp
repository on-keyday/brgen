/*license*/
#pragma once
#include "jl_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    inline std::string jl_error_kind(ebm::ErrorKind kind) {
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

    // `bgnthrow(...)`: a BgnError with no offset
    inline std::string jl_throw(std::string_view kind, std::string_view msg_literal, std::string_view path_literal = "\"\"") {
        return std::format("bgnthrow({}, {}, {})", kind, msg_literal, path_literal);
    }

    // the members of a union: formats (STRUCT_UNION) or values of types without a common one
    template <typename Ctx>
    expected<std::vector<ebm::TypeRef>> jl_union_members(Ctx& ctx, const ebm::Type& type) {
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

    inline bool jl_is_union(const ebm::Type& type) {
        return type.body.kind == ebm::TypeKind::STRUCT_UNION ||
               (type.body.kind == ebm::TypeKind::VARIANT && type.body.variant_desc() && is_nil(type.body.variant_desc()->common_type));
    }

    // Each union gets the name of the format and of the field or the property that has it
    // (`<Format><Field>Union`), or the name of its place (ADR 0083)
    template <typename Ctx>
    expected<void> jl_collect_unions(Ctx& ctx) {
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
            if (!jl_is_union(type)) {
                return {};
            }
            MAYBE(members, jl_union_members(ctx, type));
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
            if (jl_is_union(type) && !ctx.config().unions.contains(get_id(type.id))) {
                MAYBE(members, jl_union_members(ctx, type));
                auto place = ctx.module().location_name(get_id(type.id));
                ctx.config().unions[get_id(type.id)] = {place ? *place : std::format("BgnUnion{}", get_id(type.id)), std::move(members)};
            }
        }
        return {};
    }

    // The index of the member `member` in the union `union_type`
    template <typename Ctx>
    expected<size_t> jl_union_arm(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::TypeRef& member) {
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
        // the same type of Julia (ul16 and u16 are both UInt16)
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
    expected<std::optional<size_t>> jl_union_arm_of_format(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::StatementRef& format) {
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

    // The types that a type needs to be declared before it: the formats (`s<id>`) and the unions
    // (`u<id>`) that it holds, not in a Union with Nothing of a format that holds itself
    template <typename Ctx>
    void jl_type_deps(Ctx& ctx, const ebm::TypeRef& type_ref, std::vector<std::string>& deps) {
        if (is_nil(type_ref)) {
            return;
        }
        auto type = ctx.get(type_ref);
        if (!type) {
            return;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::RECURSIVE_STRUCT:
                // the field has BgnAny<Name>, declared before all the types
                return;
            case ebm::TypeKind::STRUCT:
                if (auto id = type->body.id()) {
                    deps.push_back(std::format("s{}", get_id(*id)));
                }
                return;
            case ebm::TypeKind::ARRAY:
            case ebm::TypeKind::VECTOR:
                if (auto e = type->body.element_type()) {
                    jl_type_deps(ctx, *e, deps);
                }
                return;
            case ebm::TypeKind::OPTIONAL:
                if (auto i = type->body.inner_type()) {
                    jl_type_deps(ctx, *i, deps);
                }
                return;
            case ebm::TypeKind::PTR:
                if (auto i = type->body.pointee_type()) {
                    jl_type_deps(ctx, *i, deps);
                }
                return;
            case ebm::TypeKind::STRUCT_UNION:
            case ebm::TypeKind::VARIANT:
                if (jl_is_union(*type)) {
                    deps.push_back(std::format("u{}", get_id(type_ref)));
                }
                else if (auto desc = type->body.variant_desc()) {
                    jl_type_deps(ctx, desc->common_type, deps);
                }
                return;
            default:
                return;
        }
    }

    // A struct is made with its fields by name: `Name(a = 1, b = [...])`
    template <typename Ctx>
    expected<std::string> jl_struct_default(Ctx& ctx, const ebm::StatementRef& format, std::string_view name);

    // `==` and `hash` of a mutable struct by its fields (`==` of Julia is `===` for one)
    inline void jl_write_equality(CodeWriter& w, std::string_view name, const std::vector<std::string>& fields) {
        w.writeln("function Base.:(==)(a::", name, ", b::", name, ")");
        {
            auto scope = w.indent_scope();
            if (fields.empty()) {
                w.writeln("true");
            }
            else {
                std::string cmp;
                for (auto& f : fields) {
                    cmp += std::format("{}a.{} == b.{}", cmp.empty() ? "" : " && ", f, f);
                }
                w.writeln(cmp);
            }
        }
        w.writeln("end");
        w.writeln("function Base.hash(a::", name, ", h::Core.UInt)");
        {
            auto scope = w.indent_scope();
            std::string v = std::format("Base.hash(:{}, h)", name);
            for (auto& f : fields) {
                v = std::format("Base.hash(a.{}, {})", f, v);
            }
            w.writeln(v);
        }
        w.writeln("end");
        w.writeln();
    }

    // The struct of each union, and the functions that give a member: `bgnarm0(u)` throws if u does
    // not hold it
    template <typename Ctx>
    expected<void> jl_write_unions(Ctx& ctx, CodeWriter& functions) {
        for (auto& [id, u] : ctx.config().unions) {
            CodeWriter t;
            std::vector<std::string> deps;
            std::vector<std::string> fields = {"kind"};
            t.writeln("Base.@kwdef mutable struct ", u.name);
            {
                auto scope = t.indent_scope();
                auto outer = std::pair{ctx.config().in_type_def, ctx.config().type_def_self};
                ctx.config().in_type_def = true;
                ctx.config().type_def_self = 0;
                ctx.config().union_default = true;
                auto restore = futils::helper::defer([&] {
                    std::tie(ctx.config().in_type_def, ctx.config().type_def_self) = outer;
                    ctx.config().union_default = false;
                });
                t.writeln("kind::Core.Int64 = 0 # 0: none, i + 1: the member i");
                for (size_t i = 0; i < u.members.size(); i++) {
                    MAYBE(mt, ctx.visit(u.members[i]));
                    MAYBE(d, ebmcodegen::util::as_DEFAULT_VALUE(ctx, u.members[i]));
                    MAYBE(dv, jl_to_kept(ctx, u.members[i], u.members[i], d.to_string()));
                    jl_type_deps(ctx, u.members[i], deps);
                    t.writeln("m", std::to_string(i), "::", mt.to_writer(), " = ", dv);
                    fields.push_back("m" + std::to_string(i));
                }
            }
            t.writeln("end");
            t.writeln();
            ctx.config().type_defs.push_back({std::format("u{}", id), std::move(t), std::move(deps)});
            for (size_t i = 0; i < u.members.size(); i++) {
                auto n = std::to_string(i);
                functions.writeln("function bgnarm", n, "(u::", u.name, ")");
                functions.indent_writeln(std::format("u.kind != {} && ", i + 1), jl_throw("BgnErrorKind.invalid", "\"the union field does not hold the member that is read\""));
                functions.indent_writeln("u.m", n);
                functions.writeln("end");
            }
            jl_write_equality(functions, u.name, fields);
        }
        return {};
    }

    // true for a format that holds itself and a fixed length array of them: the field default of
    // the struct is nothing, and where a format is made one is made (as the other languages do)
    template <typename Ctx>
    bool jl_holds_recursive(Ctx& ctx, const ebm::TypeRef& type_ref) {
        auto t = ctx.get(type_ref);
        if (!t) {
            return false;
        }
        if (t->body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            return true;
        }
        if (t->body.kind == ebm::TypeKind::ARRAY) {
            if (auto e = t->body.element_type()) {
                return jl_holds_recursive(ctx, *e);
            }
        }
        return false;
    }

    template <typename Ctx>
    expected<std::string> jl_struct_default(Ctx& ctx, const ebm::StatementRef& format, std::string_view name) {
        MAYBE(decl, ctx.template get_field<"struct_decl">(format));
        std::string fields;
        for (auto& f : decl.fields.container) {
            auto field = ctx.template get_field<"field_decl">(f);
            if (!field || field->is_state_variable() || !jl_holds_recursive(ctx, field->field_type)) {
                continue;
            }
            MAYBE(d, ebmcodegen::util::as_DEFAULT_VALUE(ctx, field->field_type));
            fields += std::format("{}{} = {}", fields.empty() ? "" : ", ", ctx.identifier(f), d.to_string());
        }
        return std::format("{}({})", name, fields);
    }

    // A function. A function of a format takes the format first (`self`). A parameter that an
    // expression uses as an Int64 is given as `bgnarg_<name>` and declared again.
    template <typename Ctx>
    expected<Result> jl_function_decl(Ctx& ctx) {
        std::string name(ctx.identifier());
        if (auto inner = hoisted_accessor_inner_ident(ctx)) {
            name = jl_name(*inner, "_" + name);
        }
        std::string ret;
        if (!is_nil(ctx.func_decl.return_type)) {
            MAYBE(ret_type, ctx.visit(ctx.func_decl.return_type));
            ret = ret_type.to_string();
        }
        const bool method = !is_nil(ctx.func_decl.parent_format);
        std::string params;
        if (method) {
            params = "self::" + std::string(ctx.identifier(from_weak(ctx.func_decl.parent_format)));
        }
        CodeWriter inner;
        if (!ctx.config().global_names.empty()) {
            inner.writeln("global ", ctx.config().global_names);
        }
        for (const auto& param_ref : ctx.func_decl.params.container) {
            MAYBE(param, ctx.template get_field<"param_decl">(param_ref));
            MAYBE(info, jl_type_info(ctx, param.param_type));
            MAYBE(ptype, ctx.visit(param.param_type));
            auto pname = std::string(ctx.identifier(param_ref));
            if (!params.empty()) {
                params += ", ";
            }
            if (jl_same_as_value(info)) {
                params += std::format("{}::{}", pname, ptype.to_string());
                continue;
            }
            // a parameter is a value of an expression in the body
            auto given = "bgnarg_" + pname;
            params += std::format("{}::{}", given, ptype.to_string());
            MAYBE(v, jl_to_value(ctx, param.param_type, given));
            MAYBE(vt, jl_value_type(ctx, param.param_type));
            inner.writeln(pname, "::", vt, " = ", v);
        }
        if (is_setter_func(ctx.func_decl.kind)) {
            name = jl_name("set_", name) + "!";
        }
        CodeWriter w;
        w.writeln("function ", name, "(", params, ")", ret.empty() ? "" : "::" + ret);
        {
            MAYBE(body, ctx.visit(ctx.func_decl.body));
            inner.write(body.to_writer());
        }
        {
            auto scope = w.indent_scope();
            auto body_text = inner.to_string();
            w.write(inner);
            if (ret.empty() && !body_text.ends_with("return nothing\n")) {
                w.writeln("return nothing");
            }
        }
        w.writeln("end");
        w.writeln();
        if (auto wrapper_ref = ctx.func_decl.wrapper_function()) {
            MAYBE(wrapper, ctx.visit(*wrapper_ref));
            w.write(wrapper.to_writer());
        }
        return w;
    }

    // The object that a method is called on: that of a format that holds itself must be there
    template <typename Ctx>
    expected<std::string> jl_receiver(Ctx& ctx, const ebm::ExpressionRef& base_ref) {
        auto saved = ctx.config().as_place;
        ctx.config().as_place = true;
        auto base = jl_place(ctx, base_ref);
        ctx.config().as_place = saved;
        if (!base) {
            return unexpect_error(std::move(base.error()));
        }
        MAYBE(base_expr, ctx.get(base_ref));
        if (base_expr.body.kind != ebm::ExpressionKind::SELF && !is_nil(base_expr.body.type) && ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, base_expr.body.type)) {
            return std::format("bgnget({})", *base);
        }
        return *base;
    }

    template <typename Ctx>
    expected<Result> jl_member_access(Ctx& mctx) {
        const bool as_place = mctx.config().as_place;
        mctx.config().as_place = false;
        auto emit_getter_call = [&](std::string_view name, const FuncParamNames& params, const ebm::FunctionDecl& getter, bool on_outer) -> expected<Result> {
            std::string base;
            if (on_outer) {
                base = "self";
            }
            else {
                MAYBE(b, jl_receiver(mctx, mctx.base));
                base = b;
            }
            std::string call = params.params.empty() ? std::format("{}({})", name, base) : std::format("{}({}, {})", name, base, params.state_args);
            if (as_place) {
                // the value that the getter gives is a struct, which is changed through itself
                MAYBE(info, jl_type_info(mctx, getter.return_type));
                if (info.value != JlValue::other) {
                    return unexpect_error("a number that a getter gives cannot be assigned to: {}", name);
                }
                if (info.optional || mctx.is(ebm::TypeKind::PTR, getter.return_type) || mctx.is(ebm::TypeKind::OPTIONAL, getter.return_type)) {
                    return Result(std::format("bgnget({})", call));
                }
                return Result(call);
            }
            MAYBE(v, jl_to_value(mctx, getter.return_type, call));
            if (mctx.config().getter_as_option == get_id(mctx.item_id)) {
                return Result(v);
            }
            MAYBE(v2, jl_to_value_of(mctx, getter.return_type, mctx.type, v));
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
                            ? jl_name(prop_info->hoisted_method_name("_"), "")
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
            MAYBE(method_name, mctx.identifier(mctx.member));
            return unexpect_error("a method is only called: {}", std::string(method_name));
        }
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            if (auto fd = member_stmt->body.field_decl(); fd && fd->is_state_variable()) {
                MAYBE(member_ident, mctx.identifier(mctx.member));
                return Result(std::string(member_ident));
            }
        }
        MAYBE(base_res, jl_receiver(mctx, mctx.base));
        MAYBE(ident, mctx.identifier(mctx.member));
        std::string base = base_res;
        // a member of a union field: the member is taken out of the union
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            MAYBE(base_expr, mctx.get(mctx.base));
            if (auto fd = member_stmt->body.field_decl(); fd && !is_nil(fd->parent_struct)) {
                MAYBE(arm, jl_union_arm_of_format(mctx, base_expr.body.type, from_weak(fd->parent_struct)));
                if (arm) {
                    base = std::format("bgnarm{}({})", *arm, base);
                }
            }
        }
        std::string access = std::format("{}.{}", base, ident);
        if (as_place) {
            return Result(access);
        }
        MAYBE(v, jl_to_value(mctx, mctx.type, access));
        return Result(v);
    }

    // The arguments are of the types of the parameters, and the value is one of an expression. A
    // method takes the object first.
    template <typename Ctx>
    expected<Result> jl_call(Ctx& ctx) {
        MAYBE(callee, ctx.get(ctx.call_desc.callee));
        std::string target;
        std::string receiver;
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
            target = ctx.identifier(func->id);
            if (!is_nil(fd->parent_format)) {
                MAYBE(base_ref, callee.body.base());
                MAYBE(b, jl_receiver(ctx, base_ref));
                receiver = std::move(b);
                // a decode into a recursive format makes its value when the field is nothing (a
                // value that is there, as in decode!, has nothing there); one that is there is read into
                if (fd->kind == ebm::FunctionKind::DECODE && receiver.starts_with("bgnget(")) {
                    MAYBE(base_expr, ctx.get(base_ref));
                    MAYBE(made, ebmcodegen::util::as_DEFAULT_VALUE(ctx, base_expr.body.type));
                    auto place = receiver.substr(std::string_view("bgnget(").size());
                    place.pop_back();
                    receiver = std::format("({0} === nothing ? ({0} = {1}) : {0})", place, made.to_string());
                }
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
                receiver = "self";
            }
        }
        else {
            return pass;
        }
        if (is_setter_func(fd->kind)) {
            target = jl_name("set_", target) + "!";
        }
        std::string args = receiver;
        size_t i = 0;
        for (auto& arg : ctx.call_desc.arguments.container) {
            MAYBE(arg_str, ctx.visit(arg));
            std::string a = arg_str.to_string();
            if (i < fd->params.container.size()) {
                MAYBE(param, ctx.template get_field<"param_decl">(fd->params.container[i]));
                MAYBE(arg_type, effective_type(ctx, arg));
                MAYBE(k, jl_to_kept(ctx, arg_type, param.param_type, a));
                a = std::move(k);
            }
            if (!args.empty()) {
                args += ", ";
            }
            args += a;
            i++;
        }
        auto call = std::format("{}({})", target, args);
        if (is_nil(fd->return_type)) {
            return Result(call);
        }
        MAYBE(v, jl_to_value(ctx, fd->return_type, call));
        return Result(v);
    }

}  // namespace CODEGEN_NAMESPACE
