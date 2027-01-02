/*license*/
#include <cstddef>
#include <memory>
#include <format>
#include "../converter.hpp"
#include "core/ast/ast.h"
#include "core/ast/node/statement.h"
#include "core/ast/node/type.h"
#include "core/ast/traverse.h"
#include <core/ast/tool/source_text.h>
#include <functional>
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"
#include "float.hpp"
#include "helper.hpp"
#include "terminator.hpp"
#include <fnet/util/base64.h>

namespace ebmgen {
    // The length of a vector field read through a member of a union (`data :[inner.n]u8` where
    // inner is in an `if`): the setter of the vector writes the length there, and the data may
    // not have that member. Record whether it has, for the setter to refuse the value then.
    static expected<void> record_length_availability(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& length, ebm::StatementRef field) {
        if (is_nil(field)) {
            return {};
        }
        std::vector<std::shared_ptr<ast::Expr>> members;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (!n || ast::as<ast::Type>(n)) {
                return;
            }
            // `a.b`: whether there is an `a` comes first, and `b` is a name in it, not in this format
            auto access = ast::as<ast::MemberAccess>(n);
            if (access) {
                walk(access->target);
            }
            if (auto e = ast::as<ast::Expr>(n); e && (ast::as<ast::Ident>(n) || access) && ast::as<ast::UnionType>(e->expr_type)) {
                members.push_back(ast::cast_to<ast::Expr>(n));
            }
            if (!access) {
                ast::traverse(n, [&](auto&& child) { walk(child); });
            }
        };
        walk(length);
        if (members.empty()) {
            return {};
        }
        const auto _suppress = ctx.state().suppress_guards();
        std::vector<ebm::ExpressionRef> conditions;
        for (auto& m : members) {
            auto available = std::make_shared<ast::Available>();
            available->loc = m->loc;
            available->target = m;
            available->expr_type = std::make_shared<ast::BoolType>(m->loc);
            EBMA_CONVERT_EXPRESSION(cond, available);
            conditions.push_back(cond);
        }
        ctx.state().set_length_availability(field, std::move(conditions));
        return {};
    }


    ebm::Size get_size(size_t bit_size) {
        if (bit_size % 8 == 0) {
            return make_fixed_size(bit_size / 8, ebm::SizeUnit::BYTE_FIXED).value();
        }
        else {
            return make_fixed_size(bit_size, ebm::SizeUnit::BIT_FIXED).value();
        }
    }

    expected<ebm::StatementRef> EncoderConverter::encode_multi_byte_int_with_fixed_array(ebm::StatementRef io_ref, ebm::StatementRef field_ref, size_t n, ebm::IOAttribute endian, ebm::ExpressionRef from, ebm::TypeRef cast_from) {
        COMMON_BUFFER_SETUP(EBM_WRITE_DATA, write_ref, io_ref, field_ref, ebm::ArrayAnnotation::write_temporary);
        EBM_BITS_CAST(casted, value_type, cast_from, from);  // if value_type == cast_from, then this is a no-op
        MAYBE(fixed_size, make_fixed_size(n, ebm::SizeUnit::BYTE_FIXED));
        ebm::ReserveData reserve_data;
        reserve_data.write_data = to_weak(write_ref);
        reserve_data.size = fixed_size;
        EBM_RESERVE_DATA(reserve, reserve_data);

        if (n == 1) {  // special case for 1 byte
            EBM_INDEX(array_index, u8_t, buffer, zero);
            EBM_ASSIGNMENT(assign, array_index, casted);
            ebm::Block block;
            block.container.reserve(4);
            append(block, buffer_def);
            append(block, reserve);
            append(block, assign);
            append(block, write_ref);
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        }

        EBMU_COUNTER_TYPE(counter_type);

        EBMU_INT_LITERAL(eight, 8);
        EBMU_INT_LITERAL(xFF, 0xff);

        // casted = value_type(from)
        // buffer = [0] * n
        // for counter in 0..len:
        //   if little endian
        //     shift_index = counter
        //   else
        //     // len - 1 can be constant
        //     shift_index = len - 1 - counter
        //   buffer[counter] = (casted >> (8 * shift_index)) & 0xff
        // write(buffer)
        auto do_assign = [&](size_t index, size_t shift_index) -> expected<ebm::StatementRef> {
            EBMU_INT_LITERAL(shift, shift_index * 8);
            EBM_BINARY_OP(shifted, ebm::BinaryOp::right_shift, value_type, casted, shift);
            EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, value_type, shifted, xFF);
            EBM_CAST(casted2, u8_t, value_type, masked);
            EBMU_INT_LITERAL(idx, index);
            EBM_INDEX(array_index, u8_t, buffer, idx);
            EBM_ASSIGNMENT(res, array_index, casted2);
            return res;
        };

        ebm::Block encode_loop;

        auto do_it = add_endian_specific(
            ctx, endian,
            [&] -> expected<ebm::StatementRef> {
                for (size_t i = 0; i < n; i++) {
                    MAYBE(elem, do_assign(i, i));
                    append(encode_loop, elem);
                }
                EBM_BLOCK(enc_block, std::move(encode_loop));
                EBM_ENDIAN_CONVERT(conv, ebm::StatementKind::INT_TO_ARRAY, ebm::Endian::little, casted, buffer, enc_block);
                return conv;
            },
            [&] -> expected<ebm::StatementRef> {
                for (size_t i = 0; i < n; i++) {
                    size_t shift_idx = n - 1 - i;
                    MAYBE(elem, do_assign(i, shift_idx));
                    append(encode_loop, elem);
                }
                EBM_BLOCK(enc_block, std::move(encode_loop));
                EBM_ENDIAN_CONVERT(conv, ebm::StatementKind::INT_TO_ARRAY, ebm::Endian::big, casted, buffer, enc_block);
                return conv;
            });
        if (!do_it) {
            return unexpect_error(std::move(do_it.error()));
        }

        ebm::Block block;
        block.container.reserve(4);
        append(block, buffer_def);
        append(block, reserve);
        append(block, *do_it);
        append(block, write_ref);
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    expected<void> EncoderConverter::encode_int_type(ebm::IOData& io_desc, const std::shared_ptr<ast::IntType>& ity, ebm::ExpressionRef base_ref) {
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(ity->endian), ity->is_signed, *ity->bit_size));
        ctx.state().set_written_order(from_weak(io_desc.field), attr);
        io_desc.attribute = attr;
        io_desc.size = get_size(*ity->bit_size);
        if (io_desc.size.unit == ebm::SizeUnit::BYTE_FIXED) {
            MAYBE(multi_byte_int, encode_multi_byte_int_with_fixed_array(io_desc.io_ref, from_weak(io_desc.field), *ity->bit_size / 8, attr, base_ref, io_desc.data_type));
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, multi_byte_int));
        }
        return {};
    }

    expected<void> EncoderConverter::encode_float_type(ebm::IOData& io_desc, const std::shared_ptr<ast::FloatType>& fty, ebm::ExpressionRef base_ref) {
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(fty->endian), false, *fty->bit_size));
        io_desc.attribute = attr;
        io_desc.size = get_size(*fty->bit_size);
        if (io_desc.size.unit == ebm::SizeUnit::BYTE_FIXED) {
            MAYBE(multi_byte_int, encode_multi_byte_int_with_fixed_array(io_desc.io_ref, from_weak(io_desc.field), *fty->bit_size / 8, attr, base_ref, io_desc.data_type));
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::FLOAT_TO_BYTE_ARRAY, multi_byte_int));
        }
        return {};
    }

    expected<void> EncoderConverter::encode_enum_type(ebm::IOData& io_desc, const std::shared_ptr<ast::EnumType>& ety, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field) {
        if (auto locked_enum = ety->base.lock()) {
            if (locked_enum->base_type) {
                EBMA_CONVERT_TYPE(to_ty, locked_enum->base_type);
                EBM_CAST(casted, to_ty, io_desc.data_type, base_ref);
                MAYBE(encode_info, encode_field_type(locked_enum->base_type, casted, nullptr, from_weak(io_desc.field)));
                EBMA_ADD_STATEMENT(encode_stmt, std::move(encode_info));
                auto io_data = ctx.repository().get_statement(encode_stmt)->body.write_data();
                io_desc.attribute = io_data->attribute;
                io_desc.size = io_data->size;
                io_desc.attribute.has_lowered_statement(true);
                io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT, encode_stmt));
            }
            else {
                return unexpect_error("EnumType without base type cannot be used in encoding");
            }
        }
        else {
            return unexpect_error("EnumType has no base enum");
        }
        return {};
    }

    bool is_alignment_vector(const std::shared_ptr<ast::Field>& t) {
        if (!t) {
            return false;
        }
        if (auto arr = ast::as<ast::ArrayType>(t->field_type)) {
            auto elm_is_int = ast::as<ast::IntType>(arr->element_type);
            if (elm_is_int && !elm_is_int->is_signed &&
                elm_is_int->bit_size == 8 &&
                t->arguments &&
                t->arguments->alignment_value &&
                *t->arguments->alignment_value != 0 &&
                *t->arguments->alignment_value % 8 == 0) {
                return true;
            }
        }
        return false;
    }

    expected<ebm::StatementRef> assert_statement(ConverterContext& ctx, ebm::ExpressionRef condition, ebm::StatementRef related, ebm::StringRef check_text) {
        MAYBE(assert_stmt, assert_statement_body(ctx, condition, related, check_text));
        EBMA_ADD_STATEMENT(stmt_ref, std::move(assert_stmt));
        return stmt_ref;
    }

    expected<ebm::StatementBody> assert_statement_body(ConverterContext& ctx, ebm::ExpressionRef condition, ebm::StatementRef related, ebm::StringRef check_text) {
        EBMU_BOOL_TYPE(bool_type);
        EBM_UNARY_OP(not_condition, ebm::UnaryOp::logical_not, bool_type, condition);

        // The failure action of an assertion depends on the surrounding function context.
        ebm::StatementRef then_stmt;
        const auto ret_type = ctx.state().get_current_function_return_type();
        bool returns_bool = false;
        if (ctx.state().get_current_generate_type() == ebm::GenerateType::Normal) {
            MAYBE(ret_type_body, ctx.repository().get_type(ret_type));
            returns_bool = ret_type_body.body.kind == ebm::TypeKind::BOOL;
            if (!returns_bool && !ctx.state().is_current_function_can_fail()) {
                return unexpect_error("assert in a function that returns {}, which is not known to be able to fail", to_string(ret_type_body.body.kind));
            }
        }
        if (returns_bool) {
            // A predicate like isUTF8: an assertion that fails is the result `false`. See ADR 0033.
            EBM_DEFAULT_VALUE(default_value, ret_type);
            EBM_RETURN(return_stmt, default_value, ctx.state().get_current_function_id());
            then_stmt = return_stmt;
        }
        else {
            // Encoder/decoder context, or a function that can fail (ADR 0057): report an error
            // on assertion failure.
            EBMA_ADD_STRING(error_msg, "Assertion failed");
            auto body = make_error_report(error_msg, {}, ctx.state().failed_check_kind(), is_nil(related) ? ctx.state().get_current_function_id() : related);
            body.error_report()->check_text = check_text;
            EBMA_ADD_STATEMENT(error_report, std::move(body));
            then_stmt = error_report;
        }

        EBM_IF_STATEMENT(if_stmt, not_condition, then_stmt, {});
        return make_assert_statement(condition, if_stmt);
    }

    // The array that the user gives may have another length than its type ([4]u8) where the type of the
    // language does not have it. Languages whose type has it leave the check out (array_type_has_length).
    expected<ebm::StatementRef> make_fixed_length_check(ConverterContext& ctx, ebm::ExpressionRef array, std::uint64_t length, ebm::StatementRef field_ref, const std::shared_ptr<ast::Field>& field) {
        EBM_ARRAY_SIZE(array_size, array);
        EBMU_INT_LITERAL(expected_length, length);
        EBMU_BOOL_TYPE(bool_type);
        EBM_BINARY_OP(eq, ebm::BinaryOp::equal, bool_type, array_size, expected_length);
        EBMA_ADD_STRING(length_text, cut_check_text(std::format("{}.length == {}", field && field->ident ? field->ident->ident : "data", length)));
        MAYBE(assert_stmt, assert_statement(ctx, eq, field_ref, length_text));
        EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_VECTOR_LENGTH, array_size, expected_length, field_ref, ctx.state().get_current_function_id(), assert_stmt);
        return check;
    }

    expected<void> EncoderConverter::encode_array_type(ebm::IOData& io_desc, const std::shared_ptr<ast::ArrayType>& aty, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, std::vector<ebm::StatementRef>& pre_statements, const std::shared_ptr<ast::Field>& range_field) {
        EBMA_CONVERT_TYPE(element_type, aty->element_type);
        const auto elem_body = ctx.repository().get_type(element_type);
        const auto is_byte = elem_body->body.kind == ebm::TypeKind::UINT && elem_body->body.size()->value() == 8;
        auto fixed_unit = [is_byte]() -> ebm::SizeUnit {
            return is_byte ? ebm::SizeUnit::BYTE_FIXED : ebm::SizeUnit::ELEMENT_FIXED;
        };
        auto dynamic_unit = [is_byte]() -> ebm::SizeUnit {
            return is_byte ? ebm::SizeUnit::BYTE_DYNAMIC : ebm::SizeUnit::ELEMENT_DYNAMIC;
        };
        auto set_fixed_size = [&](size_t n) -> expected<void> {
            MAYBE(size, make_fixed_size(n, fixed_unit()));
            io_desc.size = size;
            return {};
        };
        auto set_dynamic_size = [&](ebm::ExpressionRef n) -> expected<void> {
            MAYBE(size, make_dynamic_size(n, dynamic_unit()));
            io_desc.size = size;
            return {};
        };
        ebm::ExpressionRef length;
        ebm::StatementRef assert_;
        if (aty->length_value) {
            EBMU_INT_LITERAL(imm_len, *aty->length_value);
            MAYBE_VOID(ok, set_fixed_size(*aty->length_value));
            length = imm_len;
            MAYBE(check, make_fixed_length_check(ctx, base_ref, *aty->length_value, from_weak(io_desc.field), field));
            assert_ = check;
        }
        else {
            if (!aty->length) {
                return unexpect_error("Array length is not specified");
            }
            EBM_ARRAY_SIZE(array_size, base_ref);

            if (ast::is_any_range(aty->length)) {
                if (is_alignment_vector(field)) {  // this means array is fixed size, but we need to calculate the alignment at runtime
                    MAYBE(req_size, get_alignment_requirement(ctx, *field->arguments->alignment_value / 8, ebm::StreamType::OUTPUT, io_desc.io_ref));
                    MAYBE_VOID(ok, set_dynamic_size(req_size));
                    length = req_size;
                }
                else {
                    MAYBE_VOID(ok, set_dynamic_size(array_size));
                    length = array_size;
                }
            }
            else {
                EBMA_CONVERT_EXPRESSION(len_init_raw, aty->length);
                MAYBE_VOID(avail, record_length_availability(ctx, aty->length, from_weak(io_desc.field)));
                auto len_body = ctx.repository().get_expression(len_init_raw);
                if (!len_body) {
                    return unexpect_error("Array length expression is not found");
                }
                // Cast to counter type (USIZE) so LENGTH_CHECK, loop bound, and
                // size storage all operate on an integer. Mirrors decode.cpp.
                EBMU_COUNTER_TYPE(counter_type);
                EBM_CAST(len_init, counter_type, len_body->body.type, len_init_raw);
                auto expr_type = aty->length->expr_type;
                if (auto u = ast::as<ast::UnionType>(expr_type)) {
                    if (!u->common_type) {
                        return unexpect_error("Union type must have common type");
                    }
                    expr_type = u->common_type;
                }
                EBMU_BOOL_TYPE(bool_type);
                EBM_BINARY_OP(eq, ebm::BinaryOp::equal, bool_type, array_size, len_init);
                EBMA_ADD_STRING(length_text, cut_check_text(std::format("{}.length == {}", field && field->ident ? field->ident->ident : "data", ast::tool::source_text(aty->length))));
                MAYBE(assert_stmt, assert_statement(ctx, eq, from_weak(io_desc.field), length_text));
                EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_VECTOR_LENGTH, array_size, len_init, from_weak(io_desc.field), ctx.state().get_current_function_id(), assert_stmt);
                assert_ = check;
                MAYBE_VOID(ok, set_dynamic_size(len_init));
                length = len_init;
            }
        }
        // For byte arrays, the size is already set correctly and no element-by-element
        // loop is needed. Code generators handle bytes IO as a primitive bulk operation.
        // If a LENGTH_CHECK exists, it is emitted as a pre-statement (before the WRITE_DATA).
        if (is_byte) {
            if (!is_nil(assert_)) {
                pre_statements.push_back(assert_);
            }
            return {};
        }

        EBM_COUNTER_LOOP_START(counter);
        EBM_INDEX(indexed, element_type, base_ref, counter);
        MAYBE(encode_info, encode_field_type(aty->element_type, indexed, nullptr, from_weak(io_desc.field), field ? field : range_field));
        EBMA_ADD_STATEMENT(encode_stmt, std::move(encode_info));
        EBM_COUNTER_LOOP_END(loop_stmt, counter, length, encode_stmt);

        ebm::Block block;
        block.container.reserve(2 + (!is_nil(assert_)));
        if (!is_nil(assert_)) {
            append(block, assert_);
        }
        append(block, loop_stmt);

        EBM_BLOCK(loop_block, std::move(block));

        io_desc.attribute.has_lowered_statement(true);
        io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ARRAY_FOR_EACH, loop_block));

        return {};
    }

    expected<void> construct_string_array(ConverterContext& ctx, ebm::Block& block, ebm::ExpressionRef n_array, const std::string& candidate) {
        EBMU_U8(u8_t);
        for (size_t i = 0; i < candidate.size(); i++) {
            EBMU_INT_LITERAL(i_ref, i);
            EBMU_INT_LITERAL(literal, static_cast<unsigned char>(candidate[i]));
            EBM_INDEX(array_index, u8_t, n_array, i_ref);
            EBM_ASSIGNMENT(assign, array_index, literal);
            append(block, assign);
        }
        return {};
    }

    expected<std::string> decode_base64(const std::shared_ptr<ast::StrLiteral>& lit) {
        std::string candidate;
        if (!futils::base64::decode(lit->binary_value, candidate)) {
            return unexpect_error("Invalid base64 string: {}", lit->binary_value);
        }
        return candidate;
    }

    expected<void> EncoderConverter::encode_str_literal_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StrLiteralType>& typ, ebm::ExpressionRef base_ref) {
        MAYBE(candidate, decode_base64(typ->strong_ref));

        EBMU_U8_N_ARRAY(u8_n_array, candidate.size(), ebm::ArrayAnnotation::write_temporary);
        EBM_DEFAULT_VALUE(new_obj_ref, u8_n_array);
        EBM_DEFINE_ANONYMOUS_VARIABLE(buffer, u8_n_array, new_obj_ref);

        MAYBE(io_size, make_fixed_size(candidate.size(), ebm::SizeUnit::BYTE_FIXED));
        io_desc.size = io_size;
        EBM_WRITE_DATA(write_ref, make_io_data(io_desc.io_ref, from_weak(io_desc.field), buffer, u8_n_array, io_desc.attribute, io_size));
        // A write_temporary buffer must be reserved before it is filled, as in
        // encode_multi_byte_int_with_fixed_array: backends that write in place
        // (ebm2go's slice IO) bind the buffer to the output there, and filling an
        // unbound buffer indexes an empty slice.
        ebm::ReserveData reserve_data;
        reserve_data.write_data = to_weak(write_ref);
        reserve_data.size = io_size;
        EBM_RESERVE_DATA(reserve, reserve_data);

        ebm::Block block;
        append(block, buffer_def);
        append(block, reserve);
        MAYBE_VOID(ok, construct_string_array(ctx, block, buffer, candidate));
        append(block, write_ref);
        EBM_BLOCK(block_ref, std::move(block));

        io_desc.attribute.has_lowered_statement(true);
        io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::STRING_FOR_EACH, block_ref));
        return {};
    }

    expected<void> EncoderConverter::encode_struct_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StructType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field) {
        auto base = typ->base.lock();
        auto fmt = ast::as<ast::Format>(base);
        if (typ->bit_size && (!fmt || !(fmt->encode_fn.lock() || fmt->decode_fn.lock()))) {
            auto size = get_size(*typ->bit_size);
            io_desc.size = size;
        }
        else {
            io_desc.size = ebm::Size{.unit = ebm::SizeUnit::DYNAMIC};
        }
        ebm::CallDesc call_desc;
        // force convert encode and decode functions
        {
            auto normal = ctx.state().set_current_generate_type(GenerateType::Normal);
            EBMA_CONVERT_STATEMENT(ok, base);
        }
        MAYBE(par_encdec, ctx.state().get_format_encode_decode(base));
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));

        ctx.state().add_propagated_io_input_desc_hierarchy(cur_encdec.encoder_input_type, par_encdec.encoder_input_type);

        EBM_MEMBER_ACCESS(enc_access, par_encdec.encode_type, base_ref, par_encdec.encode);
        call_desc.callee = enc_access;
        // ADR 0034: tag each argument with the callee param it targets, so the call site
        // and the declaration agree on borrow vs own.
        //
        // Take the PARAMETER_DECLs straight from par_encdec rather than resolving them
        // out of the callee expression. resolve_callee_params() walks the callee id back
        // to its FUNCTION_DECL, which needs that statement to be materialized - and on a
        // cyclic type graph it is not: the force-convert above re-enters a format still
        // on the conversion stack and returns early from is_visited, so the body has not
        // been stored yet (see the INVARIANT note on convert_statement in statement.cpp).
        // convert_format records these same refs before converting the bodies, so they
        // are always available here. This also drops the positional assumption that
        // state var i lives at params[i + 1].
        MAYBE(enc_in_def, ctx.repository().get_expression(cur_encdec.encoder_input));
        EBM_AS_ARG_PARAM(enc_in_arg, enc_in_def.body.type, cur_encdec.encoder_input, par_encdec.encoder_input_def);
        append(call_desc.arguments, enc_in_arg);
        for (auto& st : par_encdec.state_variables) {
            for (auto& cur_st : cur_encdec.state_variables) {
                if (cur_st.ast_field == st.ast_field) {
                    MAYBE(expr, ctx.repository().get_expression(cur_st.enc_var_expr));
                    EBM_AS_ARG_PARAM(as_arg, expr.body.type, cur_st.enc_var_expr, st.enc_var_def);
                    append(call_desc.arguments, as_arg);
                    break;
                }
            }
        }

        // TODO: add arguments
        auto func = ctx.state().get_current_function_id();
        MAYBE(init_field, make_field_init_check(ctx, base_ref, true, func));
        MAYBE(typ_ref, get_encoder_return_type(ctx));
        EBM_CALL(call_ref, typ_ref, std::move(call_desc));
        EBM_DEFINE_VARIABLE(result, {}, typ_ref, call_ref, ebm::VariableDeclKind::IMMUTABLE, false);
        EBM_IS_ERROR(is_error, result);
        EBM_ERROR_RETURN(error_return, result, ctx.state().get_current_function_id(), from_weak(io_desc.field));
        EBM_IF_STATEMENT(if_stmt, is_error, error_return, {});

        ebm::Block block;
        block.container.reserve(3);
        append(block, init_field);
        append(block, result_def);
        append(block, if_stmt);
        EBM_BLOCK(block_ref, std::move(block));

        io_desc.attribute.has_lowered_statement(true);
        io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::STRUCT_CALL, block_ref));
        return {};
    }

    // ENCODE_INT_RANGE: `value` must fit in `bits` bits. The comparison is on `value` as it is, before
    // any cast to a narrower type. For an unsigned value the lowered statement is a block of two ifs,
    // [value > max, value < 0], so that a language that holds the value in an unsigned type can
    // write the first alone (the second is always false there). For a signed value it is one if.
    expected<ebm::StatementRef> make_int_range_check(ConverterContext& ctx, ebm::ExpressionRef value, ebm::TypeRef value_type, size_t bits, bool is_signed, ebm::StatementRef field_ref, std::string_view field_name, ebm::StatementRef related_function) {
        EBMU_BOOL_TYPE(bool_type);
        EBMA_ADD_STRING(error_msg, std::format("does not fit in {} bit{}", bits, bits == 1 ? "" : "s"));  // the path names the field (ADR 0074)
        EBM_ERROR_REPORT(error_report, error_msg, {}, ebm::ErrorKind::VALUE, field_ref);
        ebm::StatementRef lowered;
        if (is_signed) {
            auto half = std::uint64_t(1) << (bits - 1);
            EBMA_ADD_EXPR(min_abs, get_int_literal_body(value_type, half));
            EBM_UNARY_OP(min_value, ebm::UnaryOp::minus_sign, value_type, min_abs);
            EBMA_ADD_EXPR(max_value, get_int_literal_body(value_type, half - 1));
            EBM_BINARY_OP(below, ebm::BinaryOp::less, bool_type, value, min_value);
            EBM_BINARY_OP(above, ebm::BinaryOp::greater, bool_type, value, max_value);
            EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, below, above);
            EBM_IF_STATEMENT(if_out, either, error_report, {});
            lowered = if_out;
        }
        else {
            auto max = bits == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << bits) - 1;
            EBMA_ADD_EXPR(max_value, get_int_literal_body(value_type, max));
            EBMA_ADD_EXPR(zero, get_int_literal_body(value_type, 0));
            EBM_BINARY_OP(above, ebm::BinaryOp::greater, bool_type, value, max_value);
            EBM_BINARY_OP(below, ebm::BinaryOp::less, bool_type, value, zero);
            EBM_IF_STATEMENT(if_above, above, error_report, {});
            EBM_IF_STATEMENT(if_below, below, error_report, {});
            ebm::Block block;
            append(block, if_above);
            append(block, if_below);
            EBM_BLOCK(block_ref, std::move(block));
            lowered = block_ref;
        }
        EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_INT_RANGE, value, {}, field_ref, related_function, lowered);
        return check;
    }

    expected<ebm::StatementBody> EncoderConverter::encode_mapped_bytes(const std::shared_ptr<ast::ArrayType>& aty, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref,
                                                                       const std::function<expected<ebm::ExpressionRef>(ebm::ExpressionRef byte, ebm::ExpressionRef index)>& map) {
        ebm::Block block;
        EBM_ARRAY_SIZE(array_size, base_ref);
        // [len]u8: the length is checked as for a field without map
        if (!aty->length_value && aty->length && !ast::is_any_range(aty->length)) {
            EBMA_CONVERT_EXPRESSION(len_init_raw, aty->length);
            MAYBE(len_body, ctx.repository().get_expression(len_init_raw));
            EBMU_COUNTER_TYPE(counter_type);
            EBM_CAST(len_init, counter_type, len_body.body.type, len_init_raw);
            EBMU_BOOL_TYPE(bool_type);
            EBM_BINARY_OP(eq, ebm::BinaryOp::equal, bool_type, array_size, len_init);
            EBMA_ADD_STRING(length_text, cut_check_text(std::format("{}.length == {}", field && field->ident ? field->ident->ident : "data", ast::tool::source_text(aty->length))));
            MAYBE(assert_stmt, assert_statement(ctx, eq, field_ref, length_text));
            EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_VECTOR_LENGTH, array_size, len_init, field_ref, ctx.state().get_current_function_id(), assert_stmt);
            append(block, check);
        }
        if (aty->length_value) {
            MAYBE(check, make_fixed_length_check(ctx, base_ref, *aty->length_value, field_ref, field));
            append(block, check);
        }
        MAYBE(mark_check, make_terminator_check(ctx, field, aty, base_ref, field_ref, map));
        if (mark_check) {
            append(block, *mark_check);
        }
        EBMA_CONVERT_TYPE(element_type, aty->element_type);
        EBM_COUNTER_LOOP_START(counter);
        EBM_INDEX(indexed, element_type, base_ref, counter);
        MAYBE(mapped, map(indexed, counter));
        MAYBE(encode_info, encode_field_type(aty->element_type, mapped, nullptr, field_ref, field));
        EBMA_ADD_STATEMENT(encode_stmt, std::move(encode_info));
        EBM_COUNTER_LOOP_END(loop_stmt, counter, array_size, encode_stmt);
        append(block, loop_stmt);
        ebm::StatementBody body;
        body.kind = ebm::StatementKind::BLOCK;
        body.block(std::move(block));
        return body;
    }

    expected<ebm::StatementBody> EncoderConverter::encode_field_type(const std::shared_ptr<ast::Type>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref, const std::shared_ptr<ast::Field>& range_field_arg) {
        if (auto ity = ast::as<ast::IdentType>(typ)) {
            return encode_field_type(ity->base.lock(), base_ref, field, field_ref, range_field_arg);
        }
        // the field whose values are checked against their width (null: no check)
        const auto& range_field = field ? field : range_field_arg;
        auto range_field_name = [&]() -> std::string {
            if (range_field->ident) {
                return range_field->ident->ident;
            }
            return "an unnamed field";
        };
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));

        EBMA_CONVERT_TYPE(typ_ref, typ, field);
        // Seed with the ambient endian instead of leaving it unspec. Only the int, float
        // and enum branches below overwrite the attribute, so a struct / array / string
        // member keeps whatever this holds. Unspec is harmless while the member is a plain
        // byte copy, but transform/bit_fields.cpp hands the attribute of every member it
        // merges into a bit run to add_endian_specific(), which rejects unspec. That is
        // reachable: `format Outer: flag :ub1  inner :Inner` with Inner made of bit fields
        // puts a struct-typed IOData in the middle of a bit run.
        MAYBE(ambient_attr, ctx.state().get_io_attribute(ebm::Endian::unspec, false, typ->bit_size.value_or(0)));
        ebm::IOData io_desc = make_io_data(cur_encdec.encoder_input_def, field_ref, base_ref, typ_ref, ambient_attr, ebm::Size{});
        std::vector<ebm::StatementRef> pre_statements;

        if (auto ity = ast::as<ast::IntType>(typ)) {
            MAYBE_VOID(ok, encode_int_type(io_desc, ast::cast_to<ast::IntType>(typ), base_ref));
            if (range_field && ity->bit_size && *ity->bit_size > 0 && *ity->bit_size <= 64) {
                MAYBE(check, make_int_range_check(ctx, base_ref, typ_ref, *ity->bit_size, ity->is_signed, field_ref, range_field_name(), ctx.state().get_current_function_id()));
                pre_statements.push_back(check);
            }
        }
        else if (auto fty = ast::as<ast::FloatType>(typ)) {
            MAYBE_VOID(ok, encode_float_type(io_desc, ast::cast_to<ast::FloatType>(typ), base_ref));
            if (range_field && (*fty->bit_size == 16 || *fty->bit_size == 32)) {
                MAYBE(check, make_float_range_check(ctx, base_ref, typ_ref, *fty->bit_size, field_ref, range_field_name(), ctx.state().get_current_function_id()));
                pre_statements.push_back(check);
            }
        }
        else if (auto str_lit = ast::as<ast::StrLiteralType>(typ)) {
            if (field && field->ident) {
                MAYBE(check, make_literal_check(ctx, field, ast::cast_to<ast::StrLiteralType>(typ), base_ref, field_ref));
                pre_statements.push_back(check);
            }
            MAYBE_VOID(ok, encode_str_literal_type(io_desc, ast::cast_to<ast::StrLiteralType>(typ), base_ref));
        }
        else if (auto ety = ast::as<ast::EnumType>(typ)) {
            MAYBE_VOID(ok, encode_enum_type(io_desc, ast::cast_to<ast::EnumType>(typ), base_ref, field));
            // Only the width of the base type is checked: a value that fits but names no member is written as before.
            // The value is widened to 64 bits of the sign of the base type, not cast to the base type, which may be narrower.
            auto locked_enum = ety->base.lock();
            auto base_int = locked_enum ? ast::as<ast::IntType>(locked_enum->base_type) : nullptr;
            if (range_field && base_int && base_int->bit_size && *base_int->bit_size > 0 && *base_int->bit_size <= 64) {
                ebm::TypeBody wide_body;
                wide_body.kind = base_int->is_signed ? ebm::TypeKind::INT : ebm::TypeKind::UINT;
                MAYBE(wide_size, varint(64));
                wide_body.size(wide_size);
                EBMA_ADD_TYPE(wide_type, std::move(wide_body));
                EBM_CAST(widened, wide_type, typ_ref, base_ref);
                MAYBE(check, make_int_range_check(ctx, widened, wide_type, *base_int->bit_size, base_int->is_signed, field_ref, range_field_name(), ctx.state().get_current_function_id()));
                pre_statements.push_back(check);
            }
        }
        else if (auto aty = ast::as<ast::ArrayType>(typ)) {
            MAYBE(check, make_terminator_check(ctx, field, ast::cast_to<ast::ArrayType>(typ), base_ref, field_ref));
            if (check) {
                pre_statements.push_back(*check);
            }
            MAYBE_VOID(ok, encode_array_type(io_desc, ast::cast_to<ast::ArrayType>(typ), base_ref, field, pre_statements, range_field));
        }
        else if (auto sty = ast::as<ast::StructType>(typ)) {
            MAYBE_VOID(ok, encode_struct_type(io_desc, ast::cast_to<ast::StructType>(typ), base_ref, field));
        }
        else {
            return unexpect_error("Unsupported type for encoding: {}", node_type_to_string(typ->node_type));
        }
        assert(io_desc.size.unit != ebm::SizeUnit::UNKNOWN);
        if (!pre_statements.empty()) {
            // Wrap pre-statements (e.g. LENGTH_CHECK) + WRITE_DATA in a BLOCK.
            // This occurs for byte arrays with expression-length validation.
            EBM_WRITE_DATA(write_ref, io_desc);
            ebm::Block block;
            block.container.reserve(pre_statements.size() + 1);
            for (auto& stmt : pre_statements) {
                append(block, stmt);
            }
            append(block, write_ref);
            return make_block(std::move(block));
        }
        return make_write_data(io_desc);
    }

}  // namespace ebmgen
