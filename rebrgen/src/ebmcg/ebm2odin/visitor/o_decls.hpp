/*license*/
#pragma once
#include "o_helpers.hpp"

namespace CODEGEN_NAMESPACE {

    inline std::string o_error_kind(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return ".Short_Input";
            case ebm::ErrorKind::VALUE:
                return ".Value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return ".Short_Output";
            case ebm::ErrorKind::UNSUPPORTED:
                return ".Unsupported";
            default:
                return ".Invalid";
        }
    }

    // `return bgn_fail(...)`, or `return {}, bgn_fail(...)` where the function gives a value
    template <typename Ctx>
    std::string o_fail(Ctx& ctx, std::string_view kind, std::string_view path_literal, std::string_view what_literal) {
        return std::format("return {}bgn_fail({}, {}, {})", ctx.config().current_has_value ? "{}, " : "", kind, path_literal, what_literal);
    }

    // A name of the package: a type, a function or a variable. Two things of one name are an error
    // of Odin: it is said here, with both of them
    template <typename Ctx>
    expected<void> o_claim_name(Ctx& ctx, const std::string& name, const std::string& what) {
        auto [it, inserted] = ctx.config().package_names.try_emplace(name, what);
        if (!inserted && it->second != what) {
            return unexpect_error("name collision: {} and {} both become {}; rename one of them", it->second, what, name);
        }
        return {};
    }

    // --- unions

    // the members of a union: formats (STRUCT_UNION) or values of types without a common one
    inline std::vector<ebm::TypeRef> o_union_members(const ebm::Type& type) {
        if (auto su = type.body.struct_union_desc()) {
            return {su->variant_desc.members.container.begin(), su->variant_desc.members.container.end()};
        }
        if (auto vd = type.body.variant_desc()) {
            return {vd->members.container.begin(), vd->members.container.end()};
        }
        return {};
    }

    inline bool o_is_union(const ebm::Type& type) {
        return type.body.kind == ebm::TypeKind::STRUCT_UNION ||
               (type.body.kind == ebm::TypeKind::VARIANT && type.body.variant_desc() && is_nil(type.body.variant_desc()->common_type));
    }

    // Each union gets the name of the format and of the field or the property that has it
    // (`<Format>_<field>_Union`), or of its place if they have none (`<place>_Union`, ADR 0083). A
    // member that is a format without a name has the name of its place, and another one is `<union><n>`
    template <typename Ctx>
    expected<void> o_collect_unions(Ctx& ctx) {
        auto& unions = ctx.config().unions;
        struct Owner {
            ebm::StatementRef format;
            ebm::StatementRef field;
        };
        std::map<std::uint64_t, Owner> owners;
        std::map<std::uint64_t, std::pair<std::uint64_t, size_t>> arm_of;  // a format -> the union and the place in it
        std::vector<std::uint64_t> order;
        auto add = [&](ebm::TypeRef type_ref, ebm::StatementRef format, ebm::StatementRef field) -> expected<void> {
            if (is_nil(type_ref) || unions.contains(get_id(type_ref))) {
                return {};
            }
            MAYBE(type, ctx.get(type_ref));
            if (!o_is_union(type)) {
                return {};
            }
            auto& u = unions[get_id(type_ref)];
            u.members = o_union_members(type);
            u.wrapped = type.body.kind != ebm::TypeKind::STRUCT_UNION;
            owners[get_id(type_ref)] = {format, field};
            order.push_back(get_id(type_ref));
            if (!u.wrapped) {
                for (size_t i = 0; i < u.members.size(); i++) {
                    MAYBE(member, ctx.get(u.members[i]));
                    MAYBE(id, member.body.id());
                    auto decl = ctx.template get_field<"struct_decl">(from_weak(id));
                    if (decl && is_nil(decl->name) && !ctx.module().location_name(get_id(id))) {
                        arm_of.try_emplace(get_id(id), get_id(type_ref), i);
                    }
                }
            }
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
            MAYBE_VOID(a, add(type.id, {}, {}));
        }
        std::set<std::string> taken;
        for (auto& stmt : ctx.module().module().statements) {
            auto decl = stmt.body.struct_decl();
            if ((decl && (!is_nil(decl->name) || ctx.module().location_name(get_id(stmt.id)))) || stmt.body.kind == ebm::StatementKind::ENUM_DECL) {
                taken.insert(std::string(ctx.identifier(stmt.id)));
            }
        }
        // a union in a member of another union has the name of that member in its own
        std::function<std::string(std::uint64_t, size_t)> name_union = [&](std::uint64_t id, size_t depth) -> std::string {
            auto& u = unions[id];
            if (!u.name.empty()) {
                return u.name;
            }
            auto& owner = owners[id];
            std::string base = "Bgn";
            if (!is_nil(owner.format)) {
                auto outer = arm_of.find(get_id(owner.format));
                base = outer != arm_of.end() && depth < 64 ? std::format("{}{}", name_union(outer->second.first, depth + 1), outer->second.second)
                                                           : std::string(ctx.identifier(owner.format));
            }
            std::string field;
            if (!is_nil(owner.field)) {
                auto fd = ctx.template get_field<"field_decl">(owner.field);
                auto pd = ctx.template get_field<"property_decl">(owner.field);
                if ((fd && !is_nil(fd->name)) || (pd && !is_nil(pd->name))) {
                    field = std::string(ctx.identifier(owner.field)) + "_";
                }
            }
            auto place = ctx.module().location_name(id);
            const auto first = (field.empty() && place ? *place + "_" : base + "_" + field) + "Union";
            auto name = first;
            for (size_t n = 2; !taken.insert(name).second; n++) {
                name = std::format("{}_{}", first, n);
            }
            return unions[id].name = name;
        };
        for (auto id : order) {
            name_union(id, 0);
        }
        for (auto& [format, arm] : arm_of) {
            ctx.module().directly_map_statement_identifier(ebm::StatementRef{format}, std::format("{}{}", unions[arm.first].name, arm.second));
        }
        // the arms: a format, or `struct { v: T }`
        for (auto& [id, u] : unions) {
            for (size_t i = 0; i < u.members.size(); i++) {
                if (u.wrapped) {
                    u.arms.push_back(std::format("{}{}", u.name, i));
                }
                else {
                    MAYBE(member, ctx.get(u.members[i]));
                    MAYBE(member_id, member.body.id());
                    u.arms.push_back(std::string(ctx.identifier(member_id)));
                }
            }
            std::set<std::string> distinct(u.arms.begin(), u.arms.end());
            if (distinct.size() != u.arms.size()) {
                return unexpect_error("the union {} has a format twice", u.name);
            }
        }
        return {};
    }

    // The place of the member `member` in the union `union_type`
    template <typename Ctx>
    expected<size_t> o_union_arm(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::TypeRef& member) {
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
        // the same type of Odin (ul16 and u16 are both u16)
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
        return unexpect_error("type {} ({}) is not a member of the union {}", get_id(member), wanted.to_string(), it->second.name);
    }

    // The place of the member whose format is `format`
    template <typename Ctx>
    expected<std::optional<size_t>> o_union_arm_of_format(Ctx& ctx, const ebm::TypeRef& union_type, const ebm::StatementRef& format) {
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

    // the arm of the union at the place, which must hold it: a pointer
    template <typename Ctx>
    std::string o_arm(Ctx& ctx, const ebm::TypeRef& union_type, size_t arm, std::string_view union_place) {
        return std::format("(bgn_arm({}, {}) or_return)", o_address(union_place), ctx.config().unions[get_id(union_type)].arms[arm]);
    }

    // destroy and clone of a struct with these fields (a name, and whether it holds memory)
    inline void o_write_memory_procs(CodeWriter& w, std::string_view name, const std::vector<std::pair<std::string, bool>>& fields) {
        bool owns = false;
        for (auto& f : fields) {
            owns = owns || f.second;
        }
        w.writeln("// frees what v holds. allocator: the one that v was made with");
        w.writeln("destroy_", name, " :: proc(v: ^", name, ", allocator := context.allocator) {");
        {
            auto scope = w.indent_scope();
            if (owns) {
                w.writeln("context.allocator = allocator");
                for (auto& f : fields) {
                    if (f.second) {
                        w.writeln("destroy(&v.", f.first, ")");
                    }
                }
            }
            w.writeln("v^ = {}");
        }
        w.writeln("}");
        w.writeln();
        w.writeln("clone_", name, " :: proc(v: ", name, ", allocator := context.allocator) -> (r: ", name, ", err: Error) {");
        {
            auto scope = w.indent_scope();
            if (!owns) {
                w.writeln("return v, nil");
            }
            else {
                w.writeln("context.allocator = allocator");
                // the results are copied before the defer runs: r stays empty when it fails
                w.writeln("bgn_r: ", name);
                w.writeln("defer if err != nil {");
                w.indent_writeln("destroy_", name, "(&bgn_r)");
                w.writeln("}");
                for (auto& f : fields) {
                    w.writeln("bgn_r.", f.first, " = ", f.second ? "clone(v." + f.first + ") or_return" : "v." + f.first);
                }
                w.writeln("return bgn_r, nil");
            }
        }
        w.writeln("}");
        w.writeln();
    }

    template <typename Ctx>
    expected<void> o_claim_type(Ctx& ctx, const std::string& name, const std::string& what) {
        MAYBE_VOID(a, o_claim_name(ctx, name, what));
        MAYBE_VOID(b, o_claim_name(ctx, "destroy_" + name, "destroy of " + what));
        MAYBE_VOID(c, o_claim_name(ctx, "clone_" + name, "clone of " + what));
        ctx.config().owned_types.push_back(name);
        return {};
    }

    template <typename Ctx>
    expected<void> o_write_unions(Ctx& ctx) {
        auto& t = ctx.config().type_section;
        for (auto& [id, u] : ctx.config().unions) {
            MAYBE_VOID(claimed, o_claim_type(ctx, u.name, "the union " + u.name));
            t.writeln(u.name, " :: union {");
            for (auto& arm : u.arms) {
                t.indent_writeln(arm, ",");
            }
            t.writeln("}");
            t.writeln();
            std::vector<bool> owns;
            for (size_t i = 0; i < u.arms.size(); i++) {
                owns.push_back(o_owns(ctx, u.members[i]));
                if (u.wrapped) {
                    MAYBE(mt, ctx.visit(u.members[i]));
                    MAYBE_VOID(arm_claimed, o_claim_type(ctx, u.arms[i], "the member " + u.arms[i]));
                    t.writeln(u.arms[i], " :: struct {");
                    t.indent_writeln("v: ", mt.to_writer(), ",");
                    t.writeln("}");
                    t.writeln();
                    o_write_memory_procs(t, u.arms[i], {{"v", owns[i]}});
                }
            }
            const bool any = std::find(owns.begin(), owns.end(), true) != owns.end();
            t.writeln("// frees what v holds. allocator: the one that v was made with");
            t.writeln("destroy_", u.name, " :: proc(v: ^", u.name, ", allocator := context.allocator) {");
            {
                auto scope = t.indent_scope();
                if (any) {
                    t.writeln("context.allocator = allocator");
                    t.writeln("#partial switch &arm in v {");
                    for (size_t i = 0; i < u.arms.size(); i++) {
                        if (owns[i]) {
                            t.writeln("case ", u.arms[i], ":");
                            t.indent_writeln("destroy(&arm)");
                        }
                    }
                    t.writeln("}");
                }
                t.writeln("v^ = nil");
            }
            t.writeln("}");
            t.writeln();
            t.writeln("clone_", u.name, " :: proc(v: ", u.name, ", allocator := context.allocator) -> (r: ", u.name, ", err: Error) {");
            {
                auto scope = t.indent_scope();
                if (any) {
                    t.writeln("context.allocator = allocator");
                    t.writeln("#partial switch arm in v {");
                    for (size_t i = 0; i < u.arms.size(); i++) {
                        if (owns[i]) {
                            t.writeln("case ", u.arms[i], ":");
                            t.indent_writeln("return clone(arm) or_return, nil");
                        }
                    }
                    t.writeln("}");
                }
                t.writeln("return v, nil");
            }
            t.writeln("}");
            t.writeln();
        }
        return {};
    }

    // --- functions

    // The name of a function. All the functions are in the package, so the format is in the name:
    // `<Format>_<function>`, and the codecs of the format `bgn_encode_<Format>`, which the public
    // ones call
    template <typename Ctx>
    std::string o_method_name(Ctx& ctx, const ebm::StatementRef& format, ebm::FunctionKind kind, std::string_view name) {
        if (is_nil(format)) {
            return std::string(name);
        }
        std::string type(ctx.identifier(format));
        if (o_is_codec(kind)) {
            return std::format("bgn_{}_{}", name, type);
        }
        return std::format("{}_{}{}", type, is_setter_func(kind) ? "set_" : "", name);
    }

    template <typename Ctx>
    expected<std::string> o_function_name(Ctx& ctx, const ebm::StatementRef& fn) {
        MAYBE(decl, ctx.template get_field<"func_decl">(fn));
        return o_method_name(ctx, from_weak(decl.parent_format), decl.kind, ctx.identifier(fn));
    }

    // A function of the file: the text of it is kept until it is known which functions can fail
    template <typename Ctx>
    expected<void> o_add_function(Ctx& ctx, const std::string& name, const std::string& text, const ebm::StatementRef& ref) {
        MAYBE_VOID(claimed, o_claim_name(ctx, name, std::format("the function {} (statement {})", name, get_id(ref))));
        ctx.config().functions[name] = text;
        return {};
    }

    // `-> (r: T, err: Error)`, with marks for the error (o_finish)
    inline std::string o_result_type(std::string_view name, std::string_view type) {
        if (type.empty()) {
            return std::format("\x03{}\x02", name);
        }
        return std::format(" -> \x05{}\x02{}\x04{}\x02", name, type, name);
    }

    // The code after a `return`, a `break` or a `continue` of the same block, which is an error of Odin
    inline std::string o_drop_unreachable(const std::string& text) {
        std::string out;
        std::optional<size_t> stopped;
        size_t start = 0;
        while (start < text.size()) {
            auto end = text.find('\n', start);
            if (end == std::string::npos) {
                end = text.size();
            }
            std::string_view line(text.data() + start, end - start);
            auto indent = line.find_first_not_of(" \t");
            if (indent != std::string_view::npos) {
                auto code = line.substr(indent);
                if (code.ends_with("\r")) {
                    code.remove_suffix(1);
                }
                if (stopped && indent < *stopped) {
                    stopped.reset();
                }
                if (!stopped) {
                    out += line;
                    out += '\n';
                    if (code == "return" || code.starts_with("return ") || code.starts_with("return\x08") || code == "break" || code == "continue") {
                        stopped = indent;
                    }
                }
            }
            start = end + 1;
        }
        return out;
    }

    // whether the last statement of the code is a return of the function itself
    inline bool o_ends_with_return(const std::string& text) {
        std::string_view last;
        size_t start = 0;
        while (start < text.size()) {
            auto end = text.find('\n', start);
            if (end == std::string::npos) {
                end = text.size();
            }
            std::string_view line(text.data() + start, end - start);
            if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
                last = line;
            }
            start = end + 1;
        }
        return last == "return" || last.starts_with("return ") || last.starts_with("return\x08");
    }

    // whether the code uses the address of the parameter, or of a part of it (`&p.x`, `p.x[:]`)
    inline bool o_needs_address(std::string_view code, std::string_view name) {
        auto in_name = [](char c) { return std::isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; };
        for (size_t at = code.find(name); at != std::string_view::npos; at = code.find(name, at + 1)) {
            const auto end = at + name.size();
            if ((at > 0 && (in_name(code[at - 1]) || code[at - 1] == '.')) || (end < code.size() && in_name(code[end]))) {
                continue;
            }
            if (at > 0 && code[at - 1] == '&') {
                return true;
            }
            auto rest = end;
            while (rest < code.size() && (in_name(code[rest]) || code[rest] == '.')) {
                rest++;
            }
            if (code.substr(rest).starts_with("[:")) {
                return true;
            }
        }
        return false;
    }

    template <typename Ctx>
    expected<Result> o_function_decl(Ctx& ctx) {
        auto& fd = ctx.func_decl;
        auto& config = ctx.config();
        std::string ident(ctx.identifier());
        if (auto inner = hoisted_accessor_inner_ident(ctx)) {
            ident = *inner + "_" + ident;
        }
        const bool method = !is_nil(fd.parent_format);
        const auto name = o_method_name(ctx, from_weak(fd.parent_format), fd.kind, ident);
        std::string ret;
        if (!is_nil(fd.return_type)) {
            MAYBE(ret_type, ctx.visit(fd.return_type));
            ret = ret_type.to_string();
        }
        const bool getter = fd.kind == ebm::FunctionKind::PROPERTY_GETTER || fd.kind == ebm::FunctionKind::COMPOSITE_GETTER;
        const bool setter = is_setter_func(fd.kind);
        const bool changes_self = fd.kind == ebm::FunctionKind::DECODE || config.flow->changes_self(ctx.item_id);
        const auto changed = config.flow->changed_params(ctx.item_id);
        std::string params;
        if (method) {
            params = std::format("self: ^{}", ctx.identifier(fd.parent_format));
        }
        CodeWriter inner;
        std::set<std::string> shared_params;
        std::vector<std::string> by_value;  // parameters that have no address in Odin
        size_t index = 0;
        for (const auto& param_ref : fd.params.container) {
            MAYBE(param, ctx.template get_field<"param_decl">(param_ref));
            MAYBE(info, o_type_info(ctx, param.param_type));
            MAYBE(ptype, ctx.visit(param.param_type));
            auto pname = std::string(ctx.identifier(param_ref));
            const bool stored = changed.contains(index) || config.changed_variables.contains(get_id(param_ref));
            index++;
            params += params.empty() ? "" : ", ";
            if (param.is_state_variable() || param.is_runtime_state()) {
                // shared with the caller
                params += std::format("{}: ^{}", pname, ptype.to_string());
                shared_params.insert(pname);
                continue;
            }
            params += std::format("{}: {}", pname, ptype.to_string());
            if (!o_same_as_value(info)) {
                // a parameter is a value of an expression in the body
                MAYBE(v, o_to_value(ctx, param.param_type, pname));
                inner.writeln(pname, " := ", v);
                continue;
            }
            // Odin gives a large argument by reference, so one that is a part of self changes with
            // it. A parameter cannot be stored into
            MAYBE(param_type, ctx.get(param.param_type));
            const auto pk = param_type.body.kind;
            const bool aggregate = pk == ebm::TypeKind::STRUCT || pk == ebm::TypeKind::ARRAY || pk == ebm::TypeKind::VECTOR || pk == ebm::TypeKind::STRUCT_UNION || pk == ebm::TypeKind::RECURSIVE_STRUCT || pk == ebm::TypeKind::VARIANT;
            if (pk == ebm::TypeKind::ENCODER_INPUT || pk == ebm::TypeKind::DECODER_INPUT) {
                continue;  // a pointer
            }
            if (stored || (aggregate && changes_self && !setter)) {
                if (o_owns(ctx, param.param_type)) {
                    inner.writeln(pname, " := clone(", pname, ") or_return");
                    inner.writeln("defer destroy(&", pname, ")");
                }
                else {
                    inner.writeln(pname, " := ", pname);
                }
            }
            else if (aggregate) {
                by_value.push_back(pname);
            }
        }
        auto write = [&](const std::string& fn_name, std::string_view result, std::string body) -> expected<void> {
            body = o_drop_unreachable(body);
            CodeWriter w;
            if (o_is_codec(fd.kind)) {
                w.writeln("@(private)");
            }
            w.writeln(fn_name, " :: proc(", params, ")", o_result_type(fn_name, result), " {");
            {
                auto scope = w.indent_scope();
                if (body.find(o_temp_begin) != std::string::npos || inner.to_string().find(o_temp_begin) != std::string::npos) {
                    w.writeln("bgn_temps: ^Bgn_Temp");
                    w.writeln("defer bgn_drop_temps(&bgn_temps)");
                }
                for (auto& p : by_value) {
                    if (o_needs_address(body, p)) {
                        w.writeln(p, " := ", p);
                    }
                }
                w.write(inner);
                w.write_unformatted(body);
                if (!o_ends_with_return(body)) {
                    w.writeln(result.empty() ? "return" : std::format("return {{}}\x08{}\x02", fn_name));
                }
            }
            w.writeln("}");
            MAYBE_VOID(added, o_add_function(ctx, fn_name, w.to_string(), ctx.item_id));
            return {};
        };
        auto body_of = [&](const std::string& fn_name, bool has_value) -> expected<std::string> {
            auto saved_name = std::exchange(config.current_function, fn_name);
            auto saved_value = std::exchange(config.current_has_value, has_value);
            auto saved_shared = std::exchange(config.shared_params, shared_params);
            auto saved_changes = std::exchange(config.current_changes_self, changes_self);
            auto body = ctx.visit(fd.body);
            config.current_function = saved_name;
            config.current_has_value = saved_value;
            config.shared_params = saved_shared;
            config.current_changes_self = saved_changes;
            if (!body) {
                return unexpect_error(std::move(body.error()));
            }
            return body->to_string();
        };
        MAYBE(body, body_of(name, !ret.empty()));
        if (getter && o_owns(ctx, fd.return_type) && body.find(o_temp_begin) != std::string::npos) {
            return unexpect_error("{}: a property that makes a new array is not supported", name);
        }
        MAYBE_VOID(written, write(name, ret, std::move(body)));
        // a getter of a member of a union gives a copy; the setters change the member by this one
        if (method && getter && (ctx.is(ebm::TypeKind::PTR, fd.return_type) || ctx.is(ebm::TypeKind::OPTIONAL, fd.return_type))) {
            MAYBE(ret_kind_type, ctx.get(fd.return_type));
            auto pointee = ret_kind_type.body.kind == ebm::TypeKind::PTR ? *ret_kind_type.body.pointee_type() : *ret_kind_type.body.inner_type();
            MAYBE(pointee_type, ctx.visit(pointee));
            config.getter_as_var = true;
            config.getter_var_failed = false;
            config.getter_var_type = pointee_type.to_string();
            auto ref_body = body_of(name + "_ref", true);
            config.getter_as_var = false;
            if (!ref_body) {
                return unexpect_error(std::move(ref_body.error()));
            }
            if (!config.getter_var_failed) {
                ref_body->append("return nil, bgn_fail(.Invalid, \"\", \"the field is not present\")\n");
                MAYBE_VOID(ref_written, write(name + "_ref", "^" + pointee_type.to_string(), std::move(*ref_body)));
            }
        }
        if (auto wrapper_ref = fd.wrapper_function()) {
            MAYBE(wrapper, ctx.visit(*wrapper_ref));
        }
        return Result{};
    }

    // Which functions can fail is known when all of them are there: one that has an `or_return`
    // or gives a failure, or that calls one that can. The marks become code
    inline std::string o_finish(const std::map<std::string, std::string>& functions, const std::string& text) {
        std::map<std::string, std::set<std::string>> callers;
        std::vector<std::string> pending;
        std::set<std::string> fails;
        for (auto& [name, body] : functions) {
            if (body.find(" or_return") != std::string::npos || body.find("bgn_fail(") != std::string::npos) {
                fails.insert(name);
                pending.push_back(name);
            }
            for (size_t at = body.find('\x01'); at != std::string::npos; at = body.find('\x01', at + 1)) {
                auto end = body.find('\x02', at);
                callers[body.substr(at + 1, end - at - 1)].insert(name);
            }
        }
        while (!pending.empty()) {
            auto name = pending.back();
            pending.pop_back();
            for (auto& caller : callers[name]) {
                if (fails.insert(caller).second) {
                    pending.push_back(caller);
                }
            }
        }
        std::string out;
        out.reserve(text.size());
        bool line_start = true;
        for (size_t i = 0; i < text.size(); i++) {
            const char c = text[i];
            // a block of Odin is indented with a tab
            if (line_start && text.compare(i, 4, "    ") == 0) {
                out += '\t';
                i += 3;
                continue;
            }
            line_start = c == '\n';
            if (c != '\x01' && c != '\x03' && c != '\x04' && c != '\x05' && c != '\x08') {
                out += c;
                continue;
            }
            auto end = text.find('\x02', i);
            const bool can_fail = fails.contains(text.substr(i + 1, end - i - 1));
            i = end;
            if (!can_fail) {
                continue;
            }
            switch (c) {
                case '\x01':
                    out += " or_return";
                    break;
                case '\x03':
                    out += " -> (bgn_err: Error)";
                    break;
                case '\x04':
                    out += ", bgn_err: Error)";
                    break;
                case '\x05':
                    out += "(bgn_value: ";
                    break;
                default:
                    out += ", nil";
                    break;
            }
        }
        return out;
    }

    // The object that a method is called on: its address
    template <typename Ctx>
    expected<std::string> o_receiver(Ctx& ctx, const ebm::ExpressionRef& base_ref, bool is_made) {
        MAYBE(base_expr, ctx.get(base_ref));
        if (base_expr.body.kind == ebm::ExpressionKind::SELF) {
            return std::string("self");
        }
        MAYBE(base, o_place(ctx, base_ref));
        if (!is_nil(base_expr.body.type) && ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, base_expr.body.type)) {
            // what a getter gives is a pointer of its own: there is no place to put a new one into
            return is_made && !base.ends_with(")") ? std::format("(bgn_ensure({}) or_return)", o_address(base)) : std::format("(bgn_deref({}) or_return)", base);
        }
        return o_address(base);
    }

    // the arguments for the state variables of a getter
    template <typename Ctx>
    std::string o_state_args(Ctx& ctx, const FuncParamNames& params) {
        std::string args;
        for (auto& p : params.state_params) {
            args += ", " + std::string(ctx.config().shared_params.contains(p) ? "" : "&") + p;
        }
        return args;
    }

    template <typename Ctx>
    std::string o_state_name(Ctx& ctx, std::string name) {
        return ctx.config().shared_params.contains(name) ? name + "^" : name;
    }

    template <typename Ctx>
    expected<Result> o_member_access(Ctx& mctx) {
        const bool as_place = std::exchange(mctx.config().as_place, false);
        auto emit_getter_call = [&](std::string_view name, const FuncParamNames& params, const ebm::FunctionDecl& getter, bool on_outer) -> expected<Result> {
            std::string self = "self";
            if (!on_outer) {
                MAYBE(b, o_receiver(mctx, mctx.base, false));
                self = b;
            }
            auto fn = o_method_name(mctx, from_weak(getter.parent_format), getter.kind, name);
            auto args = self + o_state_args(mctx, params);
            MAYBE(ret_type, o_type_text(mctx, getter.return_type));
            // a pointer is changed through itself
            if (as_place && ret_type.starts_with("Maybe(")) {
                // the field itself, to change it
                return Result(std::format("({})^", o_call_text(fn + "_ref", args)));
            }
            auto call = std::format("({})", o_call_text(fn, args));
            if (as_place) {
                return Result(call);
            }
            MAYBE(v, o_to_value(mctx, getter.return_type, call));
            if (mctx.config().getter_as_option == get_id(mctx.item_id)) {
                return Result(v);
            }
            MAYBE(v2, o_to_value_of(mctx, getter.return_type, mctx.type, v));
            return Result(v2);
        };
        // a function of an imported file is in this file
        if (mctx.template get_field<"base.body.id.import_decl">(mctx.item_id)) {
            MAYBE(member_only, mctx.identifier(mctx.member));
            return Result(std::string(member_only));
        }
        MAYBE(prop_info, analyze_property_member_access(mctx, mctx.member, false));
        if (prop_info && prop_info->getter && !is_nil(prop_info->getter->parent_format)) {
            auto name = prop_info->inner_anon ? prop_info->hoisted_method_name("_") : std::string(mctx.identifier(prop_info->getter_ref));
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
            return unexpect_error("a function is used as a value: {}", mctx.identifier(member_stmt->id));
        }
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            if (auto fd = member_stmt->body.field_decl(); fd && fd->is_state_variable()) {
                MAYBE(member_ident, mctx.identifier(mctx.member));
                return Result(o_state_name(mctx, std::string(member_ident)));
            }
        }
        MAYBE(base_expr, mctx.get(mctx.base));
        MAYBE(ident, mctx.identifier(mctx.member));
        std::string base;
        if (base_expr.body.kind == ebm::ExpressionKind::SELF) {
            base = "self";
        }
        else if (!is_nil(base_expr.body.type) && mctx.is(ebm::TypeKind::RECURSIVE_STRUCT, base_expr.body.type)) {
            MAYBE(b, o_receiver(mctx, mctx.base, as_place));
            base = b;
        }
        else {
            MAYBE(b, o_place(mctx, mctx.base));
            base = b;
        }
        // a member of a union field: the member is taken out of the union
        if (member_stmt && member_stmt->body.kind == ebm::StatementKind::FIELD_DECL) {
            if (auto fd = member_stmt->body.field_decl(); fd && !is_nil(fd->parent_struct)) {
                MAYBE(arm, o_union_arm_of_format(mctx, base_expr.body.type, from_weak(fd->parent_struct)));
                if (arm) {
                    base = o_arm(mctx, base_expr.body.type, *arm, base);
                }
            }
        }
        std::string access = std::format("{}.{}", base, ident);
        if (as_place) {
            return Result(access);
        }
        MAYBE(v, o_to_value(mctx, mctx.type, access));
        return Result(v);
    }

    // The arguments are of the types of the parameters, and the value is one of an expression
    template <typename Ctx>
    expected<Result> o_call(Ctx& ctx) {
        ctx.config().as_place = false;
        MAYBE(callee, ctx.get(ctx.call_desc.callee));
        std::string target;
        std::string args;
        const ebm::FunctionDecl* fd = nullptr;
        if (callee.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            MAYBE(member, callee.body.member());
            auto func = ctx.template get_field<"body.id.instance">(member);
            if (!func || func->body.kind != ebm::StatementKind::FUNCTION_DECL) {
                return pass;
            }
            fd = func->body.func_decl();
            MAYBE(name, o_function_name(ctx, func->id));
            target = name;
            if (!is_nil(fd->parent_format)) {
                MAYBE(base_ref, callee.body.base());
                // the format of a pointer is made where the function fills it
                const bool is_made = fd->kind == ebm::FunctionKind::DECODE || is_setter_func(fd->kind) || ctx.config().flow->changes_self(func->id);
                MAYBE(receiver, o_receiver(ctx, base_ref, is_made));
                args = receiver;
            }
        }
        else if (callee.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, callee.body.id());
            fd = ctx.template get_field<"func_decl">(from_weak(id));
            if (!fd) {
                return pass;
            }
            MAYBE(name, o_function_name(ctx, from_weak(id)));
            target = name;
            if (!is_nil(fd->parent_format)) {
                args = "self";
            }
        }
        else {
            return pass;
        }
        size_t i = 0;
        for (auto& arg : ctx.call_desc.arguments.container) {
            args += args.empty() ? "" : ", ";
            if (i < fd->params.container.size()) {
                MAYBE(param, ctx.template get_field<"param_decl">(fd->params.container[i]));
                if (param.is_state_variable() || param.is_runtime_state()) {
                    ebm::ExpressionRef place_ref = arg;
                    MAYBE(arg_expr, ctx.get(arg));
                    if (auto as_arg = arg_expr.body.as_arg()) {
                        place_ref = as_arg->target_expr;
                    }
                    MAYBE(place, o_place(ctx, place_ref));
                    args += o_address(place);
                }
                else {
                    MAYBE(arg_str, ctx.visit(arg));
                    MAYBE(arg_type, effective_type(ctx, arg));
                    MAYBE(k, o_to_kept(ctx, arg_type, param.param_type, arg_str.to_string()));
                    MAYBE(a, o_as_array(ctx, arg_type, param.param_type, std::move(k)));
                    args += a;
                }
            }
            else {
                MAYBE(arg_str, ctx.visit(arg));
                args += arg_str.to_string();
            }
            i++;
        }
        auto call = o_call_text(target, args);
        MAYBE(ret, o_type_text(ctx, fd->return_type));
        if (ret.empty()) {
            return Result(call);
        }
        const bool getter = fd->kind == ebm::FunctionKind::PROPERTY_GETTER || fd->kind == ebm::FunctionKind::COMPOSITE_GETTER;
        if (!getter && (o_owns(ctx, fd->return_type) || ctx.is(ebm::TypeKind::STRUCT, fd->return_type))) {
            return Result(o_temp(call));
        }
        MAYBE(v, o_to_value(ctx, fd->return_type, "(" + call + ")"));
        return Result(v);
    }

}  // namespace CODEGEN_NAMESPACE
