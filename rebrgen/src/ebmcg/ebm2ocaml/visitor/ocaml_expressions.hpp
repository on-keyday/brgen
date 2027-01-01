/*license*/
#pragma once
// The expressions of ebm2ocaml (ADR 0077). Each expression that is not one name is in parentheses.
#include "../codegen.hpp"
#include "ocaml_helpers.hpp"
#include "ocaml_codegen.hpp"

namespace CODEGEN_NAMESPACE {

    template <class Config>
    void set_expressions(Config& config) {
        config.identifier_custom = [](Context_Expression_IDENTIFIER& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto ref = from_weak(ctx.id);
            if (auto member = ctx.template get_field<"enum_member_decl">(ref)) {
                return CODE(ctx.identifier(from_weak(member->enum_decl)), ".", ctx.identifier(ref));
            }
            if (ctx.config().ref_variables.contains(get_id(ref))) {
                return CODE("!", ctx.identifier(ref));
            }
            // a name of another expression is that expression
            if (auto var = ctx.template get_field<"var_decl">(ref); var && var->is_reference() && !is_nil(var->initial_value)) {
                return ctx.visit(var->initial_value);
            }
            if (auto field = ctx.template get_field<"field_decl">(ref); field && !is_nil(field->parent_struct)) {
                return Result(field_of(ctx, "this", ref));
            }
            return pass;
        };

        config.enum_member_custom = [](Context_Expression_ENUM_MEMBER& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(member, ctx.get(ctx.member));
            MAYBE(id, member.body.id());
            auto decl = ctx.template get_field<"enum_member_decl">(from_weak(id));
            if (!decl) {
                return pass;
            }
            return CODE(ctx.identifier(from_weak(decl->enum_decl)), ".", ctx.identifier(from_weak(id)));
        };

        config.member_access_custom = [](Context_Expression_MEMBER_ACCESS& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(member, ctx.get(ctx.member));
            auto id = member.body.id();
            if (!id) {
                return pass;
            }
            auto ref = from_weak(*id);
            // a property is the call of its getter; a getter that can give nothing gives an option,
            // and a value that is not there is invalid
            MAYBE(property, analyze_property_member_access(ctx, ctx.member, false));
            const ebm::FunctionDecl* getter = nullptr;
            ebm::StatementRef getter_ref;
            bool on_self = false;
            if (property && property->getter && !is_nil(property->getter->parent_format)) {
                getter = property->getter;
                getter_ref = property->getter_ref;
                on_self = property->inner_anon;
            }
            else if (auto fd = ctx.template get_field<"func_decl">(ref); fd && (fd->kind == ebm::FunctionKind::PROPERTY_GETTER || fd->kind == ebm::FunctionKind::COMPOSITE_GETTER) && !is_nil(fd->parent_format)) {
                getter = &*fd;
                getter_ref = ref;
            }
            if (getter) {
                std::string base = "this";
                if (!on_self) {
                    MAYBE(b, visit_value(ctx, ctx.base));
                    base = std::move(b);
                }
                std::string call = function_value_name(ctx, getter_ref) + " " + atom(base);
                for (auto& param : getter->params.container) {
                    call += " " + std::string(ctx.identifier(param));
                }
                call = "(" + call + ")";
                if (is_option_type(ctx, getter->return_type) && !is_option_type(ctx, ctx.type)) {
                    MAYBE(path, error_path(ctx, getter_ref));
                    call = std::format("(Bgn.unwrap {} {})", ocaml_string_literal(path), call);
                }
                return Result(std::move(call));
            }
            if (auto field = ctx.template get_field<"field_decl">(ref); field && !is_nil(field->parent_struct)) {
                MAYBE(base, arm_or_value(ctx, ctx.base, from_weak(field->parent_struct)));
                // (the field as its expression is typed)
                MAYBE(from_num, num_of(ctx, field->field_type));
                MAYBE(to_num, num_of(ctx, ctx.type));
                auto v = field_of(ctx, base, ref);
                if ((from_num == Num::int_ || from_num == Num::int64) && (to_num == Num::int_ || to_num == Num::int64)) {
                    v = convert_num(from_num, to_num, v);
                }
                return Result(std::move(v));
            }
            return pass;
        };

        auto some = [](Result v) -> expected<Result> { return Result("(Some " + atom(v.to_string()) + ")"); };
        config.make_pointer_wrapper = some;
        config.make_optional_wrapper = some;

        config.call_custom = [](Context_Expression_CALL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(callee, ctx.get(ctx.call_desc.callee));
            std::string fn;
            std::string args;
            ebm::TypeRef return_type{};
            ebm::StatementRef fn_ref{};
            if (callee.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
                MAYBE(member, callee.body.member());
                auto func = ctx.template get_field<"body.id.instance">(member);
                if (!func || func->body.kind != ebm::StatementKind::FUNCTION_DECL) {
                    return unexpect_error("ebm2ocaml: a call of a member that is not a function");
                }
                fn = function_value_name(ctx, func->id);
                fn_ref = func->id;
                auto fd = func->body.func_decl();
                if (fd) {
                    return_type = fd->return_type;
                }
                if (fd && !is_nil(fd->parent_format)) {
                    MAYBE(base_ref, callee.body.base());
                    MAYBE(base_expr, ctx.get(base_ref));
                    MAYBE(base, ctx.visit(base_ref));
                    auto b = base.to_string();
                    // a format that a pointer or an option holds
                    if (base_expr.body.kind != ebm::ExpressionKind::SELF && (ctx.is(ebm::TypeKind::PTR, base_expr.body.type) || ctx.is(ebm::TypeKind::OPTIONAL, base_expr.body.type) || ctx.is(ebm::TypeKind::RECURSIVE_STRUCT, base_expr.body.type))) {
                        if (fd->kind == ebm::FunctionKind::DECODE) {
                            // the format that is decoded is made first: the field holds nothing before
                            MAYBE(store, ocaml_assign(ctx, base_ref, "(Some decoded)"));
                            auto stored = trim_newline(store.to_string());
                            b = std::format("let decoded = {}__new () in {} decoded", format_value_name(ctx, from_weak(fd->parent_format)), stored);
                        }
                        else {
                            MAYBE(path, error_path(ctx, func->id));
                            b = std::format("Bgn.unwrap {} {}", ocaml_string_literal(path), atom(b));
                        }
                    }
                    args += " (" + b + ")";
                }
            }
            else if (callee.body.kind == ebm::ExpressionKind::IDENTIFIER) {
                MAYBE(id, callee.body.id());
                auto func = ctx.template get_field<"func_decl">(from_weak(id));
                if (!func) {
                    return unexpect_error("ebm2ocaml: a call of a name that is not a function");
                }
                fn = function_value_name(ctx, from_weak(id));
                fn_ref = from_weak(id);
                return_type = func->return_type;
                if (!is_nil(func->parent_format)) {
                    args += " this";
                }
            }
            else {
                return unexpect_error("ebm2ocaml: a call of an expression of kind {}", to_string(callee.body.kind));
            }
            for (auto& arg : ctx.call_desc.arguments.container) {
                MAYBE(a, ctx.visit(arg));
                args += " " + atom(a.to_string());
            }
            if (args.empty()) {
                args = " ()";
            }
            auto call = "(" + fn + args + ")";
            // a getter that can give nothing, where a value is needed
            if (!is_nil(return_type) && is_option_type(ctx, return_type) && !is_option_type(ctx, ctx.type)) {
                MAYBE(path, error_path(ctx, fn_ref));
                call = std::format("(Bgn.unwrap {} {})", ocaml_string_literal(path), call);
            }
            // the integer that the function gives, as the call is typed
            else if (!is_nil(return_type)) {
                MAYBE(from_num, num_of(ctx, return_type));
                MAYBE(to_num, num_of(ctx, ctx.type));
                if ((from_num == Num::int_ || from_num == Num::int64) && (to_num == Num::int_ || to_num == Num::int64)) {
                    call = convert_num(from_num, to_num, call);
                }
            }
            return Result(std::move(call));
        };

        config.binary_op_custom = [](Context_Expression_BINARY_OP& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(left_expr, ctx.get(ctx.left));
            MAYBE(right_expr, ctx.get(ctx.right));
            MAYBE(num, num_of(ctx, left_expr.body.type));
            MAYBE(right_num, num_of(ctx, right_expr.body.type));
            MAYBE(left, ctx.visit(ctx.left));
            MAYBE(right, ctx.visit(ctx.right));
            auto l = left.to_string();
            auto r = right.to_string();
            // a getter that can give nothing, compared with a value: the value that is there
            {
                const bool lo = is_option_type(ctx, left_expr.body.type);
                const bool ro = is_option_type(ctx, right_expr.body.type);
                if (lo != ro) {
                    auto& side = lo ? l : r;
                    auto opt_type = lo ? left_expr.body.type : right_expr.body.type;
                    side = std::format("(Bgn.unwrap \"\" {})", atom(side));
                    auto inner = value_type(ctx, opt_type);
                    MAYBE(inner_num, num_of(ctx, inner));
                    (lo ? num : right_num) = inner_num;
                }
            }
            // the two sides of an operator other than a shift are held the same way
            const bool shift = ctx.bop == ebm::BinaryOp::left_shift || ctx.bop == ebm::BinaryOp::right_shift;
            const auto is_int = [](Num n) { return n == Num::int_ || n == Num::int64; };
            if (!shift && is_int(num) && is_int(right_num) && num != right_num) {
                l = convert_num(num, Num::int64, l);
                r = convert_num(right_num, Num::int64, r);
                num = Num::int64;
                right_num = Num::int64;
            }
            bool is_unsigned = false;
            if (num == Num::int64 || num == Num::int_) {
                MAYBE(u, is_unsigned_type(ctx, left_expr.body.type));
                is_unsigned = u;
            }
            auto op = [&](std::string_view o) {
                return Result(std::format("({} {} {})", l, o, r));
            };
            auto call = [&](std::string_view f) {
                return Result(std::format("({} {} {})", f, l, r));
            };
            using B = ebm::BinaryOp;
            switch (ctx.bop) {
                case B::logical_and:
                    return op("&&");
                case B::logical_or:
                    return op("||");
                default:
                    break;
            }
            switch (num) {
                case Num::int_:
                    switch (ctx.bop) {
                        case B::add:
                            return op("+");
                        case B::sub:
                            return op("-");
                        case B::mul:
                            return op("*");
                        case B::div:
                            return call("Bgn.div");
                        case B::mod:
                            return call("Bgn.rem");
                        case B::equal:
                            return op("=");
                        case B::not_equal:
                            return op("<>");
                        case B::less:
                            return op("<");
                        case B::less_or_eq:
                            return op("<=");
                        case B::greater:
                            return op(">");
                        case B::greater_or_eq:
                            return op(">=");
                        case B::bit_and:
                            return op("land");
                        case B::bit_or:
                            return op("lor");
                        case B::bit_xor:
                            return op("lxor");
                        case B::left_shift:
                        case B::right_shift: {
                            r = convert_num(right_num, Num::int_, r);
                            const bool left_shift = ctx.bop == B::left_shift;
                            if (is_shift_literal_below_64(right_expr)) {
                                if (auto v = constant_value_of(ctx, ctx.right); v && *v >= 0 && *v < 63) {
                                    return op(left_shift ? "lsl" : (is_unsigned ? "lsr" : "asr"));
                                }
                            }
                            return Result(std::format("({} {} {})", left_shift ? "Bgn.shl" : "Bgn.shr", l, r));
                        }
                        default:
                            break;
                    }
                    break;
                case Num::int64:
                    switch (ctx.bop) {
                        case B::add:
                            return call("Stdlib.Int64.add");
                        case B::sub:
                            return call("Stdlib.Int64.sub");
                        case B::mul:
                            return call("Stdlib.Int64.mul");
                        case B::div:
                            return call(is_unsigned ? "Bgn.udiv64" : "Bgn.div64");
                        case B::mod:
                            return call(is_unsigned ? "Bgn.urem64" : "Bgn.rem64");
                        case B::equal:
                            return call("Stdlib.Int64.equal");
                        case B::not_equal:
                            return Result(std::format("(not (Stdlib.Int64.equal {} {}))", l, r));
                        case B::less:
                        case B::less_or_eq:
                        case B::greater:
                        case B::greater_or_eq: {
                            auto cmp = is_unsigned ? "Stdlib.Int64.unsigned_compare" : "Stdlib.Int64.compare";
                            auto o = ctx.bop == B::less ? "<" : ctx.bop == B::less_or_eq ? "<=" : ctx.bop == B::greater ? ">" : ">=";
                            return Result(std::format("({} {} {} {} 0)", cmp, l, r, o));
                        }
                        case B::bit_and:
                            return call("Stdlib.Int64.logand");
                        case B::bit_or:
                            return call("Stdlib.Int64.logor");
                        case B::bit_xor:
                            return call("Stdlib.Int64.logxor");
                        case B::left_shift:
                            return Result(std::format("(Bgn.shl64 {} {})", l, convert_num(right_num, Num::int_, r)));
                        case B::right_shift:
                            return Result(std::format("({} {} {})", is_unsigned ? "Bgn.shr64" : "Bgn.sar64", l, convert_num(right_num, Num::int_, r)));
                        default:
                            break;
                    }
                    break;
                case Num::float_:
                    switch (ctx.bop) {
                        case B::add:
                            return op("+.");
                        case B::sub:
                            return op("-.");
                        case B::mul:
                            return op("*.");
                        case B::div:
                            return op("/.");
                        case B::mod:
                            return call("Stdlib.Float.rem");
                        case B::equal:
                            return op("=");
                        case B::not_equal:
                            return op("<>");
                        case B::less:
                            return op("<");
                        case B::less_or_eq:
                            return op("<=");
                        case B::greater:
                            return op(">");
                        case B::greater_or_eq:
                            return op(">=");
                        default:
                            break;
                    }
                    break;
                default:
                    switch (ctx.bop) {
                        case B::equal:
                            return op("=");
                        case B::not_equal:
                            return op("<>");
                        default:
                            break;
                    }
                    break;
            }
            return unexpect_error("ebm2ocaml: the operator {} of these types is not supported", to_string(ctx.bop));
        };

        // a size known when it is generated is a literal of the type of the expression
        config.sizeof_custom = [](Context_Expression_SIZEOF& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(size, get_size_str(ctx, ctx.sizeof_desc.size));
            MAYBE(num, num_of(ctx, ctx.type));
            auto text = size.to_string();
            if (!text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c); })) {
                return Result(int_literal(num, text, false));
            }
            return Result(convert_num(Num::int_, num, atom(text)));
        };

        // the offset of RuntimeState (ADR 0039), as the expression is typed
        config.get_stream_offset_custom = [](Context_Expression_GET_STREAM_OFFSET& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (is_nil(ctx.lowered_expr.id)) {
                return unexpect_error("ebm2ocaml: the offset of a stream without a RuntimeState is not supported");
            }
            MAYBE(v, ctx.visit(ctx.lowered_expr.id));
            MAYBE(from, num_of_expr(ctx, ctx.lowered_expr.id));
            MAYBE(to, num_of(ctx, ctx.type));
            if ((from == Num::int_ || from == Num::int64) && (to == Num::int_ || to == Num::int64)) {
                return Result(convert_num(from, to, v.to_string()));
            }
            return v;
        };

        config.unary_op_custom = [](Context_Expression_UNARY_OP& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(operand, ctx.visit(ctx.operand));
            MAYBE(operand_num, num_of_expr(ctx, ctx.operand));
            MAYBE(result_num, num_of(ctx, ctx.type));
            auto num = operand_num;
            auto v = operand.to_string();
            if ((operand_num == Num::int_ || operand_num == Num::int64) && (result_num == Num::int_ || result_num == Num::int64)) {
                v = convert_num(operand_num, result_num, v);
                num = result_num;
            }
            switch (ctx.uop) {
                case ebm::UnaryOp::minus_sign:
                    if (num == Num::float_) return Result(std::format("(-. {})", v));
                    if (num == Num::int64) return Result(std::format("(Stdlib.Int64.neg {})", v));
                    return Result(std::format("(- {})", v));
                case ebm::UnaryOp::logical_not:
                    return Result(std::format("(not {})", v));
                case ebm::UnaryOp::bit_not:
                    if (num == Num::int64) return Result(std::format("(Stdlib.Int64.lognot {})", v));
                    return Result(std::format("(lnot {})", v));
                default:
                    return unexpect_error("ebm2ocaml: the unary operator {} is not supported", to_string(ctx.uop));
            }
        };

        config.type_cast_custom = [](Context_Expression_TYPE_CAST& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (auto call = ctx.type_cast_desc.cast_call()) {
                // (the function that the cast calls gives a value of the type it is held as)
                MAYBE(v, ctx.visit(call->id));
                MAYBE(from, num_of_expr(ctx, call->id));
                MAYBE(to, num_of(ctx, ctx.type));
                if ((from == Num::int_ || from == Num::int64) && (to == Num::int_ || to == Num::int64)) {
                    return Result(convert_num(from, to, v.to_string()));
                }
                return v;
            }
            // a variant of values that have a common type is held as that type
            auto held = [&](ebm::TypeRef t) -> expected<ebm::TypeRef> {
                if (auto v = ctx.template get_field<"variant_desc">(t)) {
                    MAYBE(h, variant_held_type(ctx, *v));
                    if (h) {
                        return *h;
                    }
                }
                return t;
            };
            MAYBE(to_ref, held(ctx.type));
            MAYBE(from_ref, held(ctx.type_cast_desc.from_type));
            // (the type of the source is the one of its value, where it is not from_type)
            MAYBE(to_num, num_of(ctx, to_ref));
            MAYBE(from_num, num_of_expr(ctx, ctx.type_cast_desc.source_expr));
            if (get_id(to_ref) == get_id(from_ref)) {
                MAYBE(same, ctx.visit(ctx.type_cast_desc.source_expr));
                return Result(convert_num(from_num, to_num, same.to_string()));
            }
            MAYBE(extension, sign_extension_of_cast(ctx));
            if (extension) {
                MAYBE(source, ctx.visit(extension->source));
                MAYBE(src_num, num_of_expr(ctx, extension->source));
                auto src = source.to_string();
                if (to_num == Num::int64) {
                    // the low N bits of the Int64, extended
                    auto as64 = convert_num(src_num, Num::int64, src);
                    if (extension->bits == 64) {
                        return Result(as64);
                    }
                    const auto shift = 64 - extension->bits;
                    return Result(std::format("(Stdlib.Int64.shift_right (Stdlib.Int64.shift_left {} {}) {})", as64, shift, shift));
                }
                return Result(std::format("(Bgn.sign_extend {} {})", convert_num(src_num, Num::int_, src), extension->bits));
            }
            MAYBE(cast_type, ctx.get(to_ref));
            MAYBE(from_type, ctx.get(from_ref));
            auto to_kind = cast_type.body.kind;
            auto from_kind = from_type.body.kind;
            auto is_integer = [](ebm::TypeKind k) {
                return k == ebm::TypeKind::INT || k == ebm::TypeKind::UINT || k == ebm::TypeKind::USIZE || k == ebm::TypeKind::ENUM;
            };
            MAYBE(source, ctx.visit(ctx.type_cast_desc.source_expr));
            auto src = source.to_string();
            if (is_integer(to_kind) && is_integer(from_kind)) {
                auto v = convert_num(from_num, to_num, src);
                // a size (a length, a count, an index) of an Int64 that int does not hold is the
                // largest int, or the smallest: then the input is too short for it, or it is negative
                if (to_kind == ebm::TypeKind::USIZE && from_num == Num::int64 && to_num == Num::int_) {
                    MAYBE(source_unsigned, is_unsigned_type(ctx, from_ref));
                    v = std::format("({} {})", source_unsigned ? "Bgn.size_of_u64" : "Bgn.size_of_i64", atom(src));
                }
                // uN of a wider integer or of a negative one is its low N bits
                MAYBE(to_bits, int_bits(ctx, to_ref));
                MAYBE(from_bits, int_bits(ctx, from_ref));
                MAYBE(to_unsigned, is_unsigned_type(ctx, to_ref));
                MAYBE(from_unsigned, is_unsigned_type(ctx, from_ref));
                const bool fits = from_unsigned && from_kind != ebm::TypeKind::USIZE && from_bits != 0 && from_bits <= to_bits;
                if (to_unsigned && to_kind != ebm::TypeKind::USIZE && to_bits != 0 && to_bits < 63 && !fits) {
                    return Result(std::format("({} land 0x{:x})", v, ~std::uint64_t(0) >> (64 - to_bits)));
                }
                return Result(v);
            }
            if (is_integer(to_kind) && from_kind == ebm::TypeKind::BOOL) {
                return Result(std::format("(if {} then {} else {})", src, int_literal(to_num, "1", false), int_literal(to_num, "0", false)));
            }
            if (to_kind == ebm::TypeKind::BOOL && is_integer(from_kind)) {
                return Result(std::format("({} <> {})", src, int_literal(from_num, "0", false)));
            }
            // a value as a member of a union without a common type, and the member that it holds
            if (to_kind == ebm::TypeKind::VARIANT || from_kind == ebm::TypeKind::VARIANT) {
                if (to_kind == ebm::TypeKind::VARIANT && from_kind == ebm::TypeKind::VARIANT) {
                    MAYBE(to_v, ocaml_variant(ctx, to_ref));
                    MAYBE(from_v, ocaml_variant(ctx, from_ref));
                    if (to_v->name == from_v->name) {
                        return Result(src);
                    }
                    return unexpect_error("ebm2ocaml: a cast from the union {} to the union {} is not supported", from_v->name, to_v->name);
                }
                // (an integer is converted to the way the member holds it)
                auto member_num = [&](ebm::TypeRef variant, const std::string& constructor) -> expected<Num> {
                    MAYBE(v, ocaml_variant(ctx, variant));
                    auto index = std::stoul(constructor.substr(constructor.rfind(".V") + 2));
                    return num_of(ctx, v->member_types[index]);
                };
                if (to_kind == ebm::TypeKind::VARIANT) {
                    MAYBE(constructor, variant_constructor(ctx, to_ref, from_ref));
                    MAYBE(held, member_num(to_ref, constructor));
                    return Result(std::format("({} {})", constructor, atom(convert_num(from_num, held, src))));
                }
                MAYBE(constructor, variant_constructor(ctx, from_ref, to_ref));
                MAYBE(held, member_num(from_ref, constructor));
                return Result(convert_num(held, to_num, std::format("(match {} with {} v -> v | _ -> Bgn.fail `Invalid \"\" \"the union holds a value of another type\")", src, constructor)));
            }
            // the bits of a float, and a float of bits (ADR 0058)
            if (ctx.type_cast_desc.cast_kind == ebm::CastType::INT_TO_FLOAT_BIT || ctx.type_cast_desc.cast_kind == ebm::CastType::FLOAT_TO_INT_BIT) {
                const bool to_float = ctx.type_cast_desc.cast_kind == ebm::CastType::INT_TO_FLOAT_BIT;
                MAYBE(bits, int_bits(ctx, to_float ? to_ref : from_ref));
                if (bits == 32) {
                    if (to_float) {
                        return Result(std::format("(Stdlib.Int32.float_of_bits (Stdlib.Int32.of_int {}))", atom(convert_num(from_num, Num::int_, src))));
                    }
                    return Result(convert_num(Num::int_, to_num, std::format("((Stdlib.Int32.to_int (Stdlib.Int32.bits_of_float {})) land 0xffffffff)", atom(src))));
                }
                if (bits == 16) {
                    if (to_float) {
                        return Result(std::format("(Bgn.f16_of_bits {})", atom(convert_num(from_num, Num::int_, src))));
                    }
                    return Result(convert_num(Num::int_, to_num, std::format("(Bgn.bits_of_f16 {})", atom(src))));
                }
                if (bits == 64) {
                    if (to_float) {
                        return Result(std::format("(Stdlib.Int64.float_of_bits {})", atom(convert_num(from_num, Num::int64, src))));
                    }
                    return Result(convert_num(Num::int64, to_num, std::format("(Stdlib.Int64.bits_of_float {})", atom(src))));
                }
                return unexpect_error("ebm2ocaml: the bits of a float of {} bits are not supported", bits);
            }
            if (to_kind == ebm::TypeKind::FLOAT && from_kind == ebm::TypeKind::FLOAT) {
                MAYBE(to_bits, int_bits(ctx, to_ref));
                if (to_bits == 32) {
                    // rounded to the nearest f32; a finite value that becomes infinite fails
                    return Result(std::format("(Bgn.to_f32 {})", atom(src)));
                }
                if (to_bits == 16) {
                    return Result(std::format("(Bgn.to_f16 {})", atom(src)));
                }
                if (to_bits != 64) {
                    return unexpect_error("ebm2ocaml: a float of {} bits is not supported", to_bits);
                }
                return Result(src);
            }
            if (is_integer(to_kind) && from_kind == ebm::TypeKind::FLOAT) {
                // toward 0; NaN and a value out of the range fail (ADR 0058)
                MAYBE(to_bits, int_bits(ctx, to_ref));
                MAYBE(to_unsigned, is_unsigned_type(ctx, to_ref));
                if (to_bits == 0) {
                    to_bits = 63;  // usize
                    to_unsigned = true;
                }
                if (to_num == Num::int64) {
                    return Result(std::format("(Bgn.{} {})", to_unsigned ? "float_to_u64" : "float_to_i64", atom(src)));
                }
                return Result(std::format("(Bgn.float_to_int {} {} {})", to_unsigned ? "true" : "false", to_bits, atom(src)));
            }
            if (to_kind == ebm::TypeKind::FLOAT && is_integer(from_kind)) {
                MAYBE(to_bits, int_bits(ctx, to_ref));
                MAYBE(from_unsigned, is_unsigned_type(ctx, from_ref));
                std::string v;
                if (to_bits == 32 || to_bits == 16) {
                    auto i64 = from_num == Num::int64 ? atom(src) : std::format("(Stdlib.Int64.of_int {})", atom(src));
                    v = std::format("(Bgn.narrow_of_i64 {} {})", from_unsigned ? "true" : "false", i64);
                }
                else if (from_num == Num::int64) {
                    v = std::format("({} {})", from_unsigned ? "Bgn.u64_to_float" : "Stdlib.Int64.to_float", atom(src));
                }
                else {
                    v = std::format("(Stdlib.float_of_int {})", atom(src));
                }
                if (to_bits == 32) {
                    return Result(std::format("(Bgn.to_f32 {})", v));
                }
                if (to_bits == 16) {
                    return Result(std::format("(Bgn.to_f16 {})", v));
                }
                return Result(v);
            }
            const auto is_array = [](ebm::TypeKind k) { return k == ebm::TypeKind::ARRAY || k == ebm::TypeKind::VECTOR; };
            if ((to_kind == from_kind && to_kind == ebm::TypeKind::STRUCT) || (is_array(to_kind) && is_array(from_kind))) {
                MAYBE(to_str, ctx.visit(to_ref));
                MAYBE(from_str, ctx.visit(from_ref));
                if (to_str.to_string() == from_str.to_string()) {
                    return Result(src);
                }
            }
            return unexpect_error("ebm2ocaml: a cast from {} to {} is not supported yet", to_string(from_kind), to_string(to_kind));
        };

        config.index_access_custom = [](Context_Expression_INDEX_ACCESS& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(base_expr, ctx.get(ctx.base));
            MAYBE(base_str, visit_value(ctx, ctx.base));
            Result base(std::move(base_str));
            MAYBE(index, ctx.visit(ctx.index));
            MAYBE(index_num, num_of_expr(ctx, ctx.index));
            auto i = convert_num(index_num, Num::int_, atom(index.to_string()));
            if (is_bytes_type(ctx, value_type(ctx, base_expr.body.type))) {
                return Result(std::format("(Bgn.byte_at {} {})", base.to_string(), i));
            }
            return Result(std::format("(Bgn.at {} {})", base.to_string(), i));
        };

        config.array_size_visitor = [](Context_Expression_ARRAY_SIZE& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(array_expr, ctx.get(ctx.array_expr));
            MAYBE(array_str, visit_value(ctx, ctx.array_expr));
            Result array(std::move(array_str));
            MAYBE(num, num_of(ctx, ctx.type));
            if (is_bytes_type(ctx, value_type(ctx, array_expr.body.type))) {
                return Result(convert_num(Num::int_, num, std::format("(Stdlib.Bytes.length {})", array.to_string())));
            }
            return Result(convert_num(Num::int_, num, std::format("(Stdlib.Array.length {})", array.to_string())));
        };

        config.conditional_visitor = [](Context_Expression_CONDITIONAL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(cond, ctx.visit(ctx.condition));
            MAYBE(then, ctx.visit(ctx.then));
            MAYBE(els, ctx.visit(ctx.else_));
            return Result(std::format("(if {} then {} else {})", cond.to_string(), then.to_string(), els.to_string()));
        };

        config.get_remaining_bytes_custom = [](Context_Expression_GET_REMAINING_BYTES& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return Result(std::format("(Bgn.remaining {})", ctx.identifier(ctx.io_ref)));
        };

        config.can_read_stream_visitor = [](Context_Expression_CAN_READ_STREAM& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(size_str, get_size_str(ctx, ctx.num_bytes));
            return Result(std::format("(Bgn.remaining {} >= ({}))", ctx.identifier(ctx.io_ref), size_str.to_string()));
        };
    }

}  // namespace CODEGEN_NAMESPACE
