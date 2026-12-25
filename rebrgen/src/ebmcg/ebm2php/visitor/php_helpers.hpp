/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    template <typename Ctx>
    expected<std::string> php_place(Ctx& ctx, const ebm::ExpressionRef& target);

    // The lowered statements of an integer or a float of whole bytes only take or give its bytes one
    // by one. Those of a field in a group of bits take it from the bits of the group.
    inline bool php_whole_bytes_lowering(const ebm::LoweredIOStatement* lowered) {
        if (!lowered) {
            return true;
        }
        switch (lowered->lowering_type) {
            case ebm::LoweringIOType::INT_TO_BYTE_ARRAY:
            case ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT:
            case ebm::LoweringIOType::FLOAT_TO_BYTE_ARRAY:
                return true;
            default:
                return false;
        }
    }

    // How the reader or the writer of the runtime takes or gives an integer or a float of whole
    // bytes: the method, the number of bytes and the order of them.
    struct PhpScalarIO {
        std::string method;  // uint, int or float
        std::uint64_t bytes = 0;
        std::string little;  // true, false or the order of this machine
    };

    template <typename Ctx>
    expected<std::optional<PhpScalarIO>> php_scalar_io(Ctx& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(type, ctx.get(type_ref));
        PhpScalarIO io;
        switch (attribute.endian()) {
            case ebm::Endian::little:
                io.little = "true";
                break;
            case ebm::Endian::big:
            case ebm::Endian::unspec:
                io.little = "false";
                break;
            case ebm::Endian::native:
                io.little = "Bgn::le()";
                break;
            default:
                return std::nullopt;
        }
        if (size.unit != ebm::SizeUnit::BYTE_FIXED || !size.size()) {
            return std::nullopt;
        }
        io.bytes = size.size()->value();
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::ENUM:
                if (io.bytes < 1 || io.bytes > 8) {
                    return std::nullopt;
                }
                io.method = attribute.sign() ? "int" : "uint";
                return io;
            case ebm::TypeKind::FLOAT:
                if (io.bytes != 4 && io.bytes != 8) {
                    return std::nullopt;
                }
                io.method = "float";
                return io;
            default:
                return std::nullopt;
        }
    }

    // `target = value;`. An element of a byte array is a character of the string.
    // The index is checked first: PHP would make the array longer.
    template <typename Ctx>
    expected<CodeWriter> php_assign(Ctx& ctx, const ebm::ExpressionRef& target, std::string value) {
        MAYBE(expr, ctx.get(target));
        // A variable that refers to an element is the element
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return php_assign(ctx, var->initial_value, std::move(value));
            }
        }
        CodeWriter w;
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, php_place(ctx, base));
            MAYBE(base_str, ctx.visit(base));
            MAYBE(index_str, ctx.visit(index));
            MAYBE(base_expr, ctx.get(base));
            if (is_bytes_type(ctx, base_expr.body.type)) {
                value = std::format("Bgn::chr({})", value);
            }
            w.writeln(place, "[Bgn::idx(", base_str.to_writer(), ", ", index_str.to_writer(), ")] = ", value, ";");
            return w;
        }
        MAYBE(target_str, ctx.visit(target));
        w.writeln(target_str.to_writer(), " = ", value, ";");
        return w;
    }

    // An expression as a place to assign to: an element of an array is `$a[i]` and not the
    // value read by Bgn::at
    template <typename Ctx>
    expected<std::string> php_place(Ctx& ctx, const ebm::ExpressionRef& target) {
        MAYBE(expr, ctx.get(target));
        if (expr.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, expr.body.id());
            if (auto var = ctx.template get_field<"var_decl">(from_weak(id)); var && var->is_reference()) {
                return php_place(ctx, var->initial_value);
            }
        }
        if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, expr.body.base());
            MAYBE(index, expr.body.index());
            MAYBE(place, php_place(ctx, base));
            MAYBE(base_str, ctx.visit(base));
            MAYBE(index_str, ctx.visit(index));
            return std::format("{}[Bgn::idx({}, {})]", place, base_str.to_string(), index_str.to_string());
        }
        MAYBE(s, ctx.visit(target));
        return s.to_string();
    }
    // The value of a member of an enum: a member whose value is another member has the value of it
    template <typename Ctx>
    expected<std::string> php_enum_member_value(Ctx& ctx, ebm::StatementRef member_ref) {
        MAYBE(member, ctx.template get_field<"enum_member_decl">(member_ref));
        MAYBE(value, ctx.get(member.value));
        if (value.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, value.body.id());
            if (ctx.template get_field<"enum_member_decl">(from_weak(id))) {
                return php_enum_member_value(ctx, from_weak(id));
            }
        }
        if (value.body.kind == ebm::ExpressionKind::ENUM_MEMBER) {
            MAYBE(m, value.body.member());
            MAYBE(m_expr, ctx.get(m));
            if (auto id = m_expr.body.id()) {
                return php_enum_member_value(ctx, from_weak(*id));
            }
        }
        MAYBE(s, ctx.visit(member.value));
        return s.to_string();
    }

    template <typename Ctx>
    expected<bool> php_is_backed_enum(Ctx& ctx, ebm::StatementRef enum_ref) {
        auto& cache = ctx.config().backed_enums;
        if (auto it = cache.find(get_id(enum_ref)); it != cache.end()) {
            return it->second;
        }
        MAYBE(decl, ctx.template get_field<"enum_decl">(enum_ref));
        std::unordered_set<std::string> values;
        bool backed = true;
        for (auto& m : decl.members.container) {
            MAYBE(v, php_enum_member_value(ctx, m));
            if (!values.insert(v).second) {
                backed = false;
            }
        }
        cache[get_id(enum_ref)] = backed;
        return backed;
    }

    template <typename Ctx>
    expected<std::optional<ebm::StatementRef>> php_backed_enum_of(Ctx& ctx, ebm::TypeRef type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ENUM) {
            return std::nullopt;
        }
        MAYBE(id, type.body.id());
        MAYBE(backed, php_is_backed_enum(ctx, from_weak(id)));
        if (!backed) {
            return std::nullopt;
        }
        return from_weak(id);
    }

    // The value given to a place of the type: an integer of a backed enum is its member, if it has one
    template <typename Ctx>
    expected<std::string> php_to_enum(Ctx& ctx, ebm::TypeRef type_ref, std::string value) {
        MAYBE(backed, php_backed_enum_of(ctx, type_ref));
        if (!backed) {
            return value;
        }
        return std::format("Bgn::enum({}::class, {})", ctx.identifier(*backed), value);
    }

    inline bool php_is_u64(const ebm::Type& t) {
        auto size = t.body.size();
        // a count or a length (usize) is unsigned too
        return t.body.kind == ebm::TypeKind::USIZE || (t.body.kind == ebm::TypeKind::UINT && size && size->value() == 64);
    }

}  // namespace CODEGEN_NAMESPACE
