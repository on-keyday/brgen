/*license*/
#include <optional>
#include "element_width.hpp"
#include "ebm/extended_binary_module.hpp"
#include "float.hpp"
#include "helper.hpp"
#include "../converter.hpp"
#include "../access.hpp"
#include <core/ast/expr_layer.h>
#include <core/ast/tool/ident.h>

namespace ebmgen {

    // Wrap an already-created ASSIGNMENT/APPEND statement that stores into
    // `this.<field>` as a FIELD_STORE marker (lowered_statement = the original
    // store), so streaming backends can emit instead of materialize. Returns the
    // FIELD_STORE ref to use in place of `store_ref`, or `store_ref` unchanged if
    // `target` is not a field member access (e.g. a temp). See ADR 0032.
    static expected<ebm::StatementRef> wrap_field_store_ref(ConverterContext& ctx, ebm::StatementRef store_ref, ebm::ExpressionRef target, ebm::ExpressionRef value) {
        auto field_opt = access_field<"member.body.id.id">(ctx.repository(), target);
        auto field_decl = access_field<"field_decl">(ctx.repository(), field_opt);
        if (!field_opt || !field_decl) {
            return store_ref;
        }
        ebm::FieldStoreDesc desc;
        desc.field = to_weak(*field_opt);
        desc.target = target;
        desc.source = value;
        desc.lowered_statement = ebm::LoweredStatementRef{store_ref};
        ebm::StatementBody body;
        body.kind = ebm::StatementKind::FIELD_STORE;
        body.field_store(desc);
        MAYBE(new_id, ctx.repository().new_statement_id());
        EBMA_ADD_STATEMENT(fs_ref, new_id, std::move(body));
        return fs_ref;
    }
    expected<ebm::StatementRef> DecoderConverter::decode_multi_byte_int_with_fixed_array(ebm::StatementRef io_ref, ebm::StatementRef field_ref, size_t n, ebm::IOAttribute endian, ebm::ExpressionRef to, ebm::TypeRef cast_to) {
        COMMON_BUFFER_SETUP(EBM_READ_DATA, read_ref, io_ref, field_ref, ebm::ArrayAnnotation::read_temporary);

        if (n == 1) {  // special case for 1 byte
            EBM_INDEX(array_index, u8_t, buffer, zero);
            EBM_BITS_CAST(cast_ref, cast_to, value_type, array_index);
            EBM_ASSIGNMENT(assign, to, cast_ref);
            MAYBE(stored, wrap_field_store_ref(ctx, assign, to, cast_ref));
            ebm::Block block;
            block.container.reserve(3);
            append(block, buffer_def);
            append(block, read_ref);
            append(block, stored);
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        }

        EBMU_INT_LITERAL(xFF, 0xff);
        // value_holder = value_type(0)
        // buffer = [0] * n
        // read(buffer)
        // for counter in 0..len:
        //   if little endian
        //     shift_index = counter
        //   else
        //     // len - 1 can be constant
        //     shift_index = len - 1 - counter
        //   value_holder |= (value_type(buffer[counter]) << (8 * shift_index))
        // to = (may cast) value_holder
        auto generate_mask = [&](std::optional<ebm::ExpressionRef> prev, size_t i, size_t shift_index) -> expected<ebm::ExpressionRef> {
            EBMU_INT_LITERAL(shift, shift_index * 8);
            EBMU_INT_LITERAL(idx, i);
            EBM_INDEX(array_index, u8_t, buffer, idx);
            EBM_CAST(casted, value_type, u8_t, array_index);
            EBM_BINARY_OP(shifted, ebm::BinaryOp::left_shift, value_type, casted, shift);
            if (prev) {
                EBM_BINARY_OP(combined, ebm::BinaryOp::bit_or, value_type, *prev, shifted);
                return combined;
            }
            return shifted;
        };

        auto do_it = add_endian_specific(
            ctx,
            endian,
            [&] -> expected<ebm::StatementRef> {
                std::optional<ebm::ExpressionRef> prev;
                for (size_t i = 0; i < n; i++) {
                    MAYBE(mask, generate_mask(prev, i, i));
                    prev = mask;
                }
                EBM_BITS_CAST(cast_ref, cast_to, value_type, *prev);
                EBM_ASSIGNMENT(assign, to, cast_ref);
                MAYBE(stored, wrap_field_store_ref(ctx, assign, to, cast_ref));
                EBM_ENDIAN_CONVERT(conv, ebm::StatementKind::ARRAY_TO_INT, ebm::Endian::little, buffer, to, stored);
                return conv;
            },
            [&] -> expected<ebm::StatementRef> {
                std::optional<ebm::ExpressionRef> prev;
                for (size_t i = 0; i < n; i++) {
                    size_t shift_index = n - 1 - i;
                    MAYBE(mask, generate_mask(prev, i, shift_index));
                    prev = mask;
                }
                EBM_BITS_CAST(cast_ref, cast_to, value_type, *prev);
                EBM_ASSIGNMENT(assign, to, cast_ref);
                MAYBE(stored, wrap_field_store_ref(ctx, assign, to, cast_ref));
                EBM_ENDIAN_CONVERT(conv, ebm::StatementKind::ARRAY_TO_INT, ebm::Endian::big, buffer, to, stored);
                return conv;
            });
        if (!do_it) {
            return unexpect_error(std::move(do_it.error()));
        }

        ebm::Block block;
        block.container.reserve(3);
        append(block, buffer_def);
        append(block, read_ref);
        append(block, *do_it);
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    expected<void> DecoderConverter::decode_int_type(ebm::IOData& io_desc, const std::shared_ptr<ast::IntType>& ity, ebm::ExpressionRef base_ref) {
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(ity->endian), ity->is_signed, *ity->bit_size));
        io_desc.attribute = attr;
        io_desc.size = get_size(*ity->bit_size);
        if (io_desc.size.unit == ebm::SizeUnit::BYTE_FIXED) {
            MAYBE(multi_byte_int, decode_multi_byte_int_with_fixed_array(io_desc.io_ref, from_weak(io_desc.field), *ity->bit_size / 8, attr, base_ref, io_desc.data_type));
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, multi_byte_int));
        }
        return {};
    }

    expected<void> DecoderConverter::decode_float_type(ebm::IOData& io_desc, const std::shared_ptr<ast::FloatType>& fty, ebm::ExpressionRef base_ref) {
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(fty->endian), false, *fty->bit_size));
        io_desc.attribute = attr;
        io_desc.size = get_size(*fty->bit_size);
        if (io_desc.size.unit == ebm::SizeUnit::BYTE_FIXED) {
            MAYBE(multi_byte_int, decode_multi_byte_int_with_fixed_array(io_desc.io_ref, from_weak(io_desc.field), *fty->bit_size / 8, attr, base_ref, io_desc.data_type));
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, multi_byte_int));
        }
        return {};
    }

    expected<void> DecoderConverter::decode_enum_type(ebm::IOData& io_desc, const std::shared_ptr<ast::EnumType>& ety, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field) {
        if (auto locked_enum = ety->base.lock()) {
            if (locked_enum->base_type) {
                EBMA_CONVERT_TYPE(to_ty, locked_enum->base_type);
                EBM_DEFAULT_VALUE(default_, to_ty);
                EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_var, to_ty, default_);
                MAYBE(decode_info, decode_field_type(locked_enum->base_type, tmp_var, nullptr, from_weak(io_desc.field)));
                EBMA_ADD_STATEMENT(decode_stmt, std::move(decode_info));
                EBM_CAST(casted, io_desc.data_type, to_ty, tmp_var);
                EBM_ASSIGNMENT(assign, base_ref, casted);
                MAYBE(stored, wrap_field_store_ref(ctx, assign, base_ref, casted));
                ebm::Block block;
                append(block, tmp_var_def);
                append(block, decode_stmt);
                append(block, stored);
                EBM_BLOCK(block_ref, std::move(block));
                auto io_data = ctx.repository().get_statement(decode_stmt)->body.read_data();
                io_desc.attribute = io_data->attribute;
                io_desc.size = io_data->size;
                io_desc.attribute.has_lowered_statement(true);
                io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT, block_ref));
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

    expected<ebm::StatementBody> DecoderConverter::decode_peeked_field(const std::shared_ptr<ast::IntType>& type, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref) {
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(type->endian), type->is_signed, *type->bit_size));
        attr.is_peek(true);
        EBMA_CONVERT_TYPE(field_type, field->field_type, field);
        EBMA_CONVERT_TYPE(int_type, type);
        // The bytes are peeked, and the integer is made of them: a peek of bytes is what every language has.
        ebm::Block block;
        if (get_id(field_type) == get_id(int_type)) {
            MAYBE(read, decode_multi_byte_int_with_fixed_array(cur_encdec.decoder_input_def, field_ref, *type->bit_size / 8, attr, base_ref, int_type));
            append(block, read);
        }
        else {
            EBM_DEFAULT_VALUE(default_, int_type);
            EBM_DEFINE_ANONYMOUS_VARIABLE(value, int_type, default_);
            MAYBE(read, decode_multi_byte_int_with_fixed_array(cur_encdec.decoder_input_def, field_ref, *type->bit_size / 8, attr, value, int_type));
            EBM_CAST(casted, field_type, int_type, value);
            EBM_ASSIGNMENT(assign, base_ref, casted);
            MAYBE(stored, wrap_field_store_ref(ctx, assign, base_ref, casted));
            append(block, value_def);
            append(block, read);
            append(block, stored);
        }
        return make_block(std::move(block));
    }

    // The type of the integer that a format used as a length gives: what the function returns that
    // add_cast_func calls for a cast to the counter type.
    static expected<ebm::TypeRef> length_type_of_format(ConverterContext& ctx, const ebm::TypeBody& format) {
        auto id = format.id();
        if (!id) {
            return ebm::TypeRef{};
        }
        MAYBE(decl, ctx.repository().get_statement(id->id));
        auto struct_decl = decl.body.struct_decl();
        auto methods = struct_decl ? struct_decl->methods() : nullptr;
        ebm::TypeRef found;
        if (!methods) {
            return found;
        }
        for (auto& method : methods->container) {
            auto fn = ctx.repository().get_statement(method);
            auto func_decl = fn ? fn->body.func_decl() : nullptr;
            if (!func_decl || func_decl->kind != ebm::FunctionKind::CAST) {
                continue;
            }
            MAYBE(result, ctx.repository().get_type(func_decl->return_type));
            if (result.body.kind == ebm::TypeKind::INT || result.body.kind == ebm::TypeKind::UINT || result.body.kind == ebm::TypeKind::USIZE) {
                found = func_decl->return_type;
            }
        }
        return found;
    }

    expected<std::optional<ebm::StatementRef>> reject_negative_length(ConverterContext& ctx, ebm::ExpressionRef length, ebm::StatementRef related) {
        MAYBE(length_expr, ctx.repository().get_expression(length));
        const auto length_type = length_expr.body.type;
        MAYBE(type, ctx.repository().get_type(length_type));
        if (auto base = type.body.base_type(); base && type.body.kind == ebm::TypeKind::ENUM && !is_nil(*base)) {
            const auto base_type = *base;
            EBM_CAST(as_int, base_type, length_type, length);
            return reject_negative_length(ctx, as_int, related);
        }
        if (type.body.kind == ebm::TypeKind::STRUCT || type.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
            const auto format = type.body;
            MAYBE(result_type, length_type_of_format(ctx, format));
            if (is_nil(result_type)) {
                return std::nullopt;  // the cast to the counter type is an error later
            }
            MAYBE(result, ctx.repository().get_type(result_type));
            if (result.body.kind != ebm::TypeKind::INT) {
                return std::nullopt;
            }
            EBM_CAST(as_int, result_type, length_type, length);
            return reject_negative_length(ctx, as_int, related);
        }
        if (type.body.kind != ebm::TypeKind::INT) {
            return std::nullopt;
        }
        EBMU_BOOL_TYPE(bool_type);
        // of the same type: Hike does not compile a comparison of an i32 with a u8
        EBM_AST_EXPRESSION(zero, get_int_literal_body, length_type, 0);
        EBM_BINARY_OP(is_negative, ebm::BinaryOp::less, bool_type, length, zero);
        EBMA_ADD_STRING(error_msg, "Length is negative");
        EBM_ERROR_REPORT(error_report, error_msg, {}, ebm::ErrorKind::INVALID, related);
        EBM_IF_STATEMENT(if_stmt, is_negative, error_report, {});
        return if_stmt;
    }

    static std::string field_name(const ast::Field& field) {
        return field.ident ? field.ident->ident : "(no name)";
    }

    static bool is_unbounded_array(const ast::Field& field) {
        auto array = ast::as<ast::ArrayType>(field.field_type);
        return array && ast::is_any_range(array->length);
    }

    static bool has_values(const ast::Field& field) {
        return field.arguments && !field.arguments->arguments.empty();
    }

    // The integer behind an integer or enum type whose length is a whole number of bytes.
    static std::shared_ptr<ast::IntType> underlying_byte_int(std::shared_ptr<ast::Type> type) {
        while (true) {
            if (auto ident = ast::as<ast::IdentType>(type)) {
                type = ident->base.lock();
            }
            else if (auto enum_ = ast::as<ast::EnumType>(type)) {
                auto base = enum_->base.lock();
                type = base ? base->base_type : nullptr;
            }
            else {
                break;
            }
        }
        auto int_type = ast::as<ast::IntType>(type);
        if (!int_type || !int_type->bit_size) {
            return nullptr;
        }
        const auto bits = *int_type->bit_size;
        return bits == 8 || bits == 16 || bits == 32 || bits == 64 ? ast::cast_to<ast::IntType>(type) : nullptr;
    }

    // `content :[..]u8`, fields of a fixed length, `zeros :[..]T(v)` as the last field
    // (docs/decisions/0055).
    struct TrailingRepeat {
        std::shared_ptr<ast::Field> field;       // zeros
        std::shared_ptr<ast::Type> element;      // T
        std::shared_ptr<ast::IntType> integer;   // the integer behind T
        std::shared_ptr<ast::Field> previous;    // the field in front of zeros, maybe content
        size_t fixed_bytes = 0;                  // between content and zeros
        size_t element_bytes() const {
            return *integer->bit_size / 8;
        }
    };

    static expected<std::optional<TrailingRepeat>> find_trailing_repeat(const std::shared_ptr<ast::Field>& content) {
        if (!is_unbounded_array(*content) || content->follow == ast::Follow::constant) {
            return std::nullopt;
        }
        size_t fixed_bits = 0;
        auto previous = content;
        for (auto next = content->next.lock(); next; previous = next, next = next->next.lock()) {
            if (!is_unbounded_array(*next)) {
                const auto& args = next->arguments;
                if (!next->field_type->bit_size || (args && (args->sub_byte_length || args->sub_byte_expr || args->alignment_value || args->peek))) {
                    return std::nullopt;
                }
                fixed_bits += *next->field_type->bit_size;
                continue;
            }
            if (next->follow != ast::Follow::end || !has_values(*next)) {
                return std::nullopt;
            }
            if (has_values(*content)) {
                return unexpect_error("field {}: two `[..]` with a value ({} and {}) cannot be told apart", field_name(*content), field_name(*content), field_name(*next));
            }
            if (fixed_bits % 8 != 0) {
                return unexpect_error("field {}: the fields between {} and {} have {} bits, which is not a whole number of bytes", field_name(*next), field_name(*content), field_name(*next), fixed_bits);
            }
            auto element = ast::as<ast::ArrayType>(next->field_type)->element_type;
            auto integer = underlying_byte_int(element);
            if (!integer) {
                return unexpect_error("field {}: the elements of a `[..]` that ends the input after another `[..]` have to be integers or enums of 8, 16, 32 or 64 bits", field_name(*next));
            }
            return TrailingRepeat{next, element, integer, previous, fixed_bits / 8};
        }
        return std::nullopt;
    }

    // `payload :[..]u8`, `next :u8`, `icv :[state.n]u8`: the fields after payload take a number of
    // bytes that is known before payload is read.
    struct KnownTail {
        struct Counted {
            std::shared_ptr<ast::Expr> count;
            size_t element_bytes = 0;
            const ast::Field* field = nullptr;  // the array, for the path of an error
        };
        size_t fixed_bytes = 0;
        std::vector<Counted> counted;
    };

    // Whether the value of an expression is settled before content is read and stays the same
    // until the end of the body. An expression of an unknown form is not.
    static bool is_settled_before(const std::shared_ptr<ast::Expr>& expr, const ast::Field& content, bool& uses_state) {
        auto recurse = [&](const std::shared_ptr<ast::Expr>& e) {
            return is_settled_before(e, content, uses_state);
        };
        auto literal = [](const std::shared_ptr<ast::Expr>& e) -> std::optional<uint64_t> {
            auto lit = ast::as<ast::IntLiteral>(e);
            return lit ? lit->parse_as<uint64_t>() : std::nullopt;
        };
        if (!expr) {
            return false;
        }
        if (ast::as<ast::IntLiteral>(expr)) {
            return true;
        }
        if (auto paren = ast::as<ast::Paren>(expr)) {
            return recurse(paren->expr);
        }
        if (auto identity = ast::as<ast::Identity>(expr)) {
            return recurse(identity->expr);
        }
        if (auto cast = ast::as<ast::Cast>(expr)) {
            return cast->arguments.size() == 1 && recurse(cast->arguments[0]);
        }
        if (auto access = ast::as<ast::MemberAccess>(expr)) {
            return recurse(access->target);
        }
        if (ast::as<ast::Ident>(expr)) {
            auto found = ast::tool::lookup_base(ast::cast_to<ast::Ident>(expr));
            if (!found) {
                return false;
            }
            const auto& definition = found->first;
            if (definition->usage == ast::IdentUsage::define_const || definition->usage == ast::IdentUsage::define_enum_member || definition->usage == ast::IdentUsage::define_enum) {
                return true;
            }
            if (definition->usage != ast::IdentUsage::define_field && definition->usage != ast::IdentUsage::define_variable) {
                return false;
            }
            if (auto field = ast::as<ast::Field>(definition->base.lock()); field && field->is_state_variable) {
                uses_state = true;
                return true;
            }
            return definition->loc.file == content.loc.file && definition->loc.pos.begin < content.loc.pos.begin;
        }
        if (auto binary = ast::as<ast::Binary>(expr)) {
            switch (binary->op) {
                case ast::BinaryOp::add:
                case ast::BinaryOp::sub:
                case ast::BinaryOp::mul:
                case ast::BinaryOp::bit_and:
                case ast::BinaryOp::bit_or:
                    return recurse(binary->left) && recurse(binary->right);
                case ast::BinaryOp::div:
                case ast::BinaryOp::mod:
                case ast::BinaryOp::left_logical_shift:
                case ast::BinaryOp::right_logical_shift:
                    return literal(binary->right).value_or(0) != 0 && recurse(binary->left);
                default:
                    return false;
            }
        }
        return false;
    }

    static bool has_side_effect(const std::shared_ptr<ast::Node>& node) {
        bool found = false;
        auto visit = [&](auto&& self, const std::shared_ptr<ast::Node>& n) -> void {
            if (found || !n || ast::as<ast::Type>(n)) {
                return;
            }
            if (auto cast = ast::as<ast::Cast>(n)) {  // it also holds the call that it was written as
                for (auto& value : cast->arguments) {
                    self(self, value);
                }
                return;
            }
            if (ast::as<ast::Call>(n) || ast::as<ast::IOOperation>(n)) {
                found = true;
                return;
            }
            if (auto binary = ast::as<ast::Binary>(n);
                binary && ast::is_assign_op(binary->op) && binary->op != ast::BinaryOp::define_assign && binary->op != ast::BinaryOp::const_assign) {
                found = true;
                return;
            }
            ast::traverse(n, [&](auto&& child) {
                self(self, child);
            });
        };
        visit(visit, node);
        return found;
    }

    static bool holds_struct(std::shared_ptr<ast::Type> type) {
        while (true) {
            if (auto ident = ast::as<ast::IdentType>(type)) {
                type = ident->base.lock();
            }
            else if (auto array = ast::as<ast::ArrayType>(type)) {
                type = array->element_type;
            }
            else {
                return ast::as<ast::StructType>(type) != nullptr;
            }
        }
    }

    // The statements of the body that has these fields.
    static const ast::node_list* body_of(const std::shared_ptr<ast::StructType>& type) {
        auto owner = type ? type->base.lock() : nullptr;
        std::vector<std::shared_ptr<ast::Node>> bodies;
        if (auto format = ast::as<ast::Format>(owner)) {
            bodies.push_back(format->body);
        }
        else if (auto branch = ast::as<ast::MatchBranch>(owner)) {
            bodies.push_back(branch->then);
        }
        else if (auto if_ = ast::as<ast::If>(owner)) {
            bodies.push_back(if_->then);
            bodies.push_back(if_->els);
        }
        for (auto& body : bodies) {
            if (auto block = ast::as<ast::IndentBlock>(body); block && block->struct_type == type) {
                return &block->elements;
            }
        }
        return nullptr;
    }

    static std::optional<KnownTail> find_known_tail(const std::shared_ptr<ast::Field>& content) {
        auto statements = body_of(content->belong_struct.lock());
        if (!statements) {
            return std::nullopt;
        }
        KnownTail tail;
        size_t fixed_bits = 0;
        bool uses_state = false;
        bool nested = holds_struct(content->field_type);
        bool after = false;
        for (auto& statement : *statements) {
            if (!after) {
                after = statement == content;
                continue;
            }
            auto field = ast::as<ast::Field>(statement);
            if (!field) {
                if (ast::as<ast::Comment>(statement) || ast::as<ast::CommentGroup>(statement) || ast::as<ast::Function>(statement) ||
                    ast::as<ast::Metadata>(statement) || ast::as<ast::SpecifyOrder>(statement) || ast::as<ast::Format>(statement) || ast::as<ast::Enum>(statement)) {
                    continue;
                }
                auto binary = ast::as<ast::Binary>(statement);
                const bool defines = binary && (binary->op == ast::BinaryOp::define_assign || binary->op == ast::BinaryOp::const_assign);
                if ((!defines && !ast::as<ast::Assert>(statement)) || has_side_effect(statement)) {
                    return std::nullopt;  // an assignment, a branch, ...
                }
                continue;
            }
            if (field->is_state_variable || field->follow == ast::Follow::unknown) {
                continue;  // reads nothing from here
            }
            if (const auto& args = field->arguments) {
                if (args->sub_byte_length || args->sub_byte_expr || args->alignment || args->peek || args->type_map || !args->assigns.empty()) {
                    return std::nullopt;
                }
                for (auto& value : args->arguments) {
                    if (has_side_effect(value)) {
                        return std::nullopt;
                    }
                }
            }
            nested = nested || holds_struct(field->field_type);
            if (field->field_type->bit_size) {
                fixed_bits += *field->field_type->bit_size;
                continue;
            }
            auto array = ast::as<ast::ArrayType>(field->field_type);
            if (!array || !array->length || ast::is_any_range(array->length)) {
                return std::nullopt;
            }
            const auto element_bits = array->element_type->bit_size;
            if (!element_bits || *element_bits == 0 || *element_bits % 8 != 0 || !is_settled_before(array->length, *content, uses_state)) {
                return std::nullopt;
            }
            tail.counted.push_back({array->length, *element_bits / 8, field});
        }
        if (!after || fixed_bits % 8 != 0 || (uses_state && nested)) {
            return std::nullopt;  // a nested format can change the state
        }
        tail.fixed_bytes = fixed_bits / 8;
        return tail;
    }

    // The arguments of a SHORT_INPUT report: how many bytes are missing at least, and how many are left, as u64
    static expected<ebm::Expressions> missing_and_left(ConverterContext& ctx, ebm::ExpressionRef missing, ebm::ExpressionRef left) {
        EBMU_UINT_TYPE(wide_type, 64);
        ebm::Expressions arguments;
        for (auto& value : {missing, left}) {
            MAYBE(expr, ctx.repository().get_expression(value));
            const auto type = expr.body.type;
            EBM_CAST(wide, wide_type, type, value);
            append(arguments, wide);
        }
        return arguments;
    }

    // The number of bytes after content, checked not to be more than the input has.
    //    left = remaining
    //    if left < fixed: error
    //    tail = fixed
    //    if n > (left - tail) / size: error      # for each array
    //    tail = tail + n * size
    static expected<ebm::ExpressionRef> sum_known_tail(ConverterContext& ctx, const KnownTail& known, ebm::IOData& io_desc, std::vector<ebm::StatementRef>& pre_statements) {
        EBMU_COUNTER_TYPE(counter_type);
        EBMU_BOOL_TYPE(bool_type);
        EBMU_INT_LITERAL(fixed_literal, known.fixed_bytes);
        EBMU_U8(u8_t);
        EBM_CAST(fixed, counter_type, u8_t, fixed_literal);
        EBMA_ADD_STRING(error_msg, "Input is too short for the fields after the array");
        EBM_GET_REMAINING_BYTES(remaining_now, ebm::StreamType::INPUT, io_desc.io_ref);
        EBM_DEFINE_ANONYMOUS_VARIABLE(left, counter_type, remaining_now);
        pre_statements.push_back(left_def);
        EBM_BINARY_OP(too_short, ebm::BinaryOp::less, bool_type, left, fixed);
        // only where too_short holds, so fixed - left is not negative
        EBM_BINARY_OP(missing_fixed, ebm::BinaryOp::sub, counter_type, fixed, left);
        MAYBE(fixed_arguments, missing_and_left(ctx, missing_fixed, left));
        EBM_ERROR_REPORT(fixed_report, error_msg, std::move(fixed_arguments), ebm::ErrorKind::SHORT_INPUT, from_weak(io_desc.field));
        EBM_IF_STATEMENT(check_fixed, too_short, fixed_report, {});
        pre_statements.push_back(check_fixed);
        EBM_DEFINE_ANONYMOUS_VARIABLE(tail, counter_type, fixed);
        pre_statements.push_back(tail_def);
        for (auto& counted : known.counted) {
            EBMA_CONVERT_EXPRESSION(count, counted.count);
            // the array is after content; if its FieldDecl is not made yet, the path is the function's
            auto array_ref = counted.field ? field_decl_of(ctx, *counted.field) : ebm::StatementRef{};
            MAYBE(negative_check, reject_negative_length(ctx, count, is_nil(array_ref) ? ctx.state().get_current_function_id() : array_ref));
            if (negative_check) {
                pre_statements.push_back(*negative_check);
            }
            MAYBE(count_expr, ctx.repository().get_expression(count));
            const auto count_type = count_expr.body.type;
            EBM_CAST(number, counter_type, count_type, count);
            EBM_BINARY_OP(room, ebm::BinaryOp::sub, counter_type, left, tail);
            auto most = room;
            auto bytes = number;
            if (counted.element_bytes != 1) {
                EBMU_INT_LITERAL(size, counted.element_bytes);
                EBM_BINARY_OP(elements, ebm::BinaryOp::div, counter_type, room, size);
                EBM_BINARY_OP(product, ebm::BinaryOp::mul, counter_type, number, size);
                most = elements;
                bytes = product;
            }
            // compared as u64: the counter type can be signed, or narrower than the count
            EBMU_UINT_TYPE(wide_type, 64);
            EBM_CAST(wide_count, wide_type, count_type, count);
            EBM_CAST(wide_most, wide_type, counter_type, most);
            EBM_BINARY_OP(too_many, ebm::BinaryOp::greater, bool_type, wide_count, wide_most);
            // Only where too_many holds, so wide_count - wide_most is not negative. It is the number of
            // elements and not of bytes that are missing: a count of the input times the size can
            // be more than a u64 has.
            EBM_BINARY_OP(missing_elements, ebm::BinaryOp::sub, wide_type, wide_count, wide_most);
            MAYBE(count_arguments, missing_and_left(ctx, missing_elements, left));
            EBM_ERROR_REPORT(count_report, error_msg, std::move(count_arguments), ebm::ErrorKind::SHORT_INPUT, from_weak(io_desc.field));
            EBM_IF_STATEMENT(check_count, too_many, count_report, {});
            pre_statements.push_back(check_count);
            EBM_BINARY_OP(sum, ebm::BinaryOp::add, counter_type, tail, bytes);
            EBM_ASSIGNMENT(grow, tail, sum);
            pre_statements.push_back(grow);
        }
        return tail;
    }

    static expected<ebm::Endian> static_byte_order(ConverterContext& ctx, const ast::Field& field, const ast::IntType& type) {
        MAYBE(attr, ctx.state().get_io_attribute(ebm::Endian(type.endian), type.is_signed, *type.bit_size));
        if (attr.endian() != ebm::Endian::big && attr.endian() != ebm::Endian::little) {
            return unexpect_error("field {}: the byte order has to be known at the generation to find a run of values at the end of the input", field_name(field));
        }
        return attr.endian();
    }

    // The number of bytes after content, i.e. the fixed fields and the run of v:
    //    rest = peek(remaining)
    //    run = 0
    //    for:
    //        if remaining - run < sizeof(T): break
    //        start = remaining - run - sizeof(T)
    //        if !(T(rest[start..]) == v): break
    //        run = run + sizeof(T)
    //    run + fixed_bytes
    static expected<ebm::ExpressionRef> scan_trailing_repeat(ConverterContext& ctx, const TrailingRepeat& repeat, ebm::IOData& io_desc, std::vector<ebm::StatementRef>& pre_statements) {
        const auto element_bytes = repeat.element_bytes();
        auto byte_order = ebm::Endian::big;
        if (element_bytes > 1) {
            MAYBE(order, static_byte_order(ctx, *repeat.field, *repeat.integer));
            byte_order = order;
            ctx.state().set_trailing_repeat_order(repeat.field.get(), order);
        }
        EBMU_COUNTER_TYPE(counter_type);
        EBMU_BOOL_TYPE(bool_type);
        EBMU_U8(u8_t);
        EBMU_INT_LITERAL(zero, 0);
        EBMU_INT_LITERAL(width, element_bytes);
        EBM_GET_REMAINING_BYTES(remaining_now, ebm::StreamType::INPUT, io_desc.io_ref);
        EBM_DEFINE_ANONYMOUS_VARIABLE(remaining, counter_type, remaining_now);
        ebm::TypeBody rest_body;
        rest_body.kind = ebm::TypeKind::VECTOR;
        rest_body.element_type(u8_t);
        EBMA_ADD_TYPE(rest_type, std::move(rest_body));
        EBM_DEFAULT_VALUE(rest_default, rest_type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(rest, rest_type, rest_default);
        MAYBE(size, make_dynamic_size(remaining, ebm::SizeUnit::BYTE_DYNAMIC));
        auto peek_io = make_io_data(io_desc.io_ref, from_weak(io_desc.field), rest, rest_type, io_desc.attribute, size);
        peek_io.attribute.is_peek(true);
        EBM_READ_DATA(peek, std::move(peek_io));
        EBM_CAST(run_init, counter_type, u8_t, zero);
        EBM_DEFINE_ANONYMOUS_VARIABLE(run, counter_type, run_init);

        MAYBE(loop_id, ctx.repository().new_statement_id());
        EBM_BREAK(break_stmt, loop_id);
        EBM_BINARY_OP(left, ebm::BinaryOp::sub, counter_type, remaining, run);
        EBM_BINARY_OP(too_few, ebm::BinaryOp::less, bool_type, left, width);
        EBM_IF_STATEMENT(stop_at_start, too_few, break_stmt, {});
        EBM_BINARY_OP(start, ebm::BinaryOp::sub, counter_type, left, width);

        EBMU_UINT_TYPE(raw_type, element_bytes * 8);
        ebm::ExpressionRef raw;
        for (size_t i = 0; i < element_bytes; i++) {
            auto index = start;
            if (i != 0) {
                EBMU_INT_LITERAL(offset, i);
                EBM_BINARY_OP(moved, ebm::BinaryOp::add, counter_type, start, offset);
                index = moved;
            }
            EBM_INDEX(byte, u8_t, rest, index);
            if (element_bytes == 1) {
                raw = byte;
                break;
            }
            EBMU_INT_LITERAL(shift, 8 * (byte_order == ebm::Endian::big ? element_bytes - 1 - i : i));
            EBM_CAST(wide, raw_type, u8_t, byte);
            EBM_BINARY_OP(shifted, ebm::BinaryOp::left_shift, raw_type, wide, shift);
            if (i == 0) {
                raw = shifted;
            }
            else {
                EBM_BINARY_OP(joined, ebm::BinaryOp::bit_or, raw_type, raw, shifted);
                raw = joined;
            }
        }
        EBMA_CONVERT_TYPE(integer_type, repeat.integer);
        EBMA_CONVERT_TYPE(element_type, repeat.element);
        EBM_CAST(integer, integer_type, raw_type, raw);
        EBM_CAST(element, element_type, integer_type, integer);
        MAYBE(matches, is_one_of_arguments(ctx, *repeat.field, element));
        EBM_UNARY_OP(differs, ebm::UnaryOp::logical_not, bool_type, matches);
        EBM_IF_STATEMENT(stop_at_other, differs, break_stmt, {});
        EBM_BINARY_OP(longer, ebm::BinaryOp::add, counter_type, run, width);
        EBM_ASSIGNMENT(grow, run, longer);
        ebm::Block loop_body;
        append(loop_body, stop_at_start);
        append(loop_body, stop_at_other);
        append(loop_body, grow);
        EBM_BLOCK(loop_body_ref, std::move(loop_body));
        ebm::LoopStatement loop_stmt;
        loop_stmt.loop_type = ebm::LoopType::INFINITE;
        loop_stmt.body = loop_body_ref;
        EBMA_ADD_STATEMENT(loop, loop_id, make_loop(std::move(loop_stmt)));
        for (auto stmt : {remaining_def, rest_def, peek, run_def, loop}) {
            pre_statements.push_back(stmt);
        }
        EBMU_INT_LITERAL(fixed, repeat.fixed_bytes);
        EBM_BINARY_OP(tail_size, ebm::BinaryOp::add, counter_type, run, fixed);
        return tail_size;
    }

    // `input.endian` may change between the field in front of the run and the run, so the
    // order is recorded where that field is written.
    static void record_byte_order(ConverterContext& ctx, const ast::Field& field) {
        auto next = field.next.lock();
        if (!next || !is_unbounded_array(*next) || !has_values(*next)) {
            return;
        }
        auto type = field.field_type;
        while (auto array = ast::as<ast::ArrayType>(type)) {
            type = array->element_type;
        }
        auto integer = underlying_byte_int(type);
        if (!integer || *integer->bit_size == 8) {
            return;
        }
        if (auto order = static_byte_order(ctx, field, *integer)) {
            ctx.state().set_trailing_repeat_order(&field, *order);
        }
    }

    static expected<ebm::Endian> written_byte_order(ConverterContext& ctx, const ast::Field& field) {
        auto order = ctx.state().get_trailing_repeat_order(&field);
        if (!order) {
            return unexpect_error("field {}: the byte order has to be known at the generation to check that it does not end with the value of the elements after it", field_name(field));
        }
        return *order;
    }

    // The last element_bytes bytes that `value` of `type` is written as, as a value of the
    // integer behind T. nullopt if they are not known here.
    static expected<std::optional<ebm::ExpressionRef>> last_bytes_of(ConverterContext& ctx, const TrailingRepeat& repeat, const std::shared_ptr<ast::Type>& type, ebm::ExpressionRef value) {
        std::shared_ptr<ast::Type> element;
        std::optional<size_t> length;
        if (auto array = ast::as<ast::ArrayType>(type)) {
            element = array->element_type;
            length = array->length_value;
        }
        else if (ast::as<ast::StrLiteralType>(type)) {
            element = std::make_shared<ast::IntType>(type->loc, 8, ast::Endian::unspec, false);
            length = *type->bit_size / 8;
        }
        if (element) {
            if (!length || *length == 0) {
                return std::nullopt;
            }
            EBMA_CONVERT_TYPE(element_type, element);
            EBMU_INT_LITERAL(last, *length - 1);
            EBM_INDEX(item, element_type, value, last);
            return last_bytes_of(ctx, repeat, element, item);
        }
        auto integer = underlying_byte_int(type);
        const auto element_bits = *repeat.integer->bit_size;
        if (!integer || (*integer->bit_size != element_bits && element_bits != 8)) {
            return std::nullopt;
        }
        EBMA_CONVERT_TYPE(from_type, type);
        EBMA_CONVERT_TYPE(integer_type, integer);
        EBMA_CONVERT_TYPE(to_type, repeat.integer);
        EBM_CAST(as_integer, integer_type, from_type, value);
        if (*integer->bit_size == element_bits) {
            if (element_bits != 8) {
                MAYBE(order, written_byte_order(ctx, *repeat.previous));
                MAYBE(element_order, static_byte_order(ctx, *repeat.field, *repeat.integer));
                if (order != element_order) {
                    return std::nullopt;
                }
            }
            EBM_CAST(same_width, to_type, integer_type, as_integer);
            return same_width;
        }
        // one byte of a longer integer
        MAYBE(order, written_byte_order(ctx, *repeat.previous));
        const auto bits = *integer->bit_size;
        EBMU_UINT_TYPE(raw_type, bits);
        EBMU_U8(u8_t);
        EBM_CAST(raw, raw_type, integer_type, as_integer);
        if (order == ebm::Endian::little) {
            EBMU_INT_LITERAL(shift, bits - 8);
            EBM_BINARY_OP(shifted, ebm::BinaryOp::right_shift, raw_type, raw, shift);
            raw = shifted;
        }
        EBMU_INT_LITERAL(mask, 0xff);
        EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, raw_type, raw, mask);
        EBM_CAST(byte, u8_t, raw_type, masked);
        EBM_CAST(last_byte, to_type, u8_t, byte);
        return last_byte;
    }

    // Decode takes as many elements for `field` as there are. If the bytes in front of it
    // are one more of them, what is written here is read back with another border.
    expected<std::optional<ebm::StatementRef>> check_trailing_repeat_border(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, bool is_enc) {
        if (is_enc) {
            record_byte_order(ctx, *field);
        }
        auto belong = field->belong_struct.lock();
        if (!belong || !is_unbounded_array(*field) || !has_values(*field)) {
            return std::nullopt;
        }
        std::optional<TrailingRepeat> repeat;
        for (auto& member : belong->fields) {
            if (auto content = ast::as<ast::Field>(member); content && member != field && is_unbounded_array(*content)) {
                MAYBE(found, find_trailing_repeat(ast::cast_to<ast::Field>(member)));
                if (found && found->field == field) {
                    repeat = found;
                    break;
                }
            }
        }
        if (!repeat) {
            return std::nullopt;
        }
        if (!is_enc) {
            if (auto used = ctx.state().get_trailing_repeat_order(field.get())) {
                MAYBE(order, static_byte_order(ctx, *field, *repeat->integer));
                if (order != *used) {
                    return unexpect_error("field {}: the byte order must not change between the `[..]` in front of it and here", field_name(*field));
                }
            }
            return std::nullopt;
        }
        const auto& previous = repeat->previous;
        MAYBE(previous_ref, ctx.state().is_visited(previous, GenerateType::Normal));
        MAYBE(value, ctx.state().get_self_ref_for_id(previous_ref));
        EBMU_BOOL_TYPE(bool_type);
        auto assert_differs = [&](const std::shared_ptr<ast::Type>& type, ebm::ExpressionRef target) -> expected<ebm::StatementRef> {
            MAYBE(last, last_bytes_of(ctx, *repeat, type, target));
            if (!last) {
                return unexpect_error("field {}: decode takes every element at the end of the input that has its value, but it cannot be checked on encode that {} does not end with one; {} has to end with an integer or an enum of {} bits{}",
                                      field_name(*field), field_name(*previous), field_name(*previous), *repeat->integer->bit_size, repeat->element_bytes() == 1 ? " or of more whole bytes" : " in the same byte order");
            }
            EBMA_CONVERT_TYPE(integer_type, repeat->integer);
            EBMA_CONVERT_TYPE(element_type, repeat->element);
            EBM_CAST(element, element_type, integer_type, *last);
            MAYBE(matches, is_one_of_arguments(ctx, *field, element));
            EBM_UNARY_OP(differs, ebm::UnaryOp::logical_not, bool_type, matches);
            MAYBE(field_stmt, ctx.state().is_visited(field, GenerateType::Normal));
            return assert_statement(ctx, differs, field_stmt);
        };
        if (!is_unbounded_array(*previous)) {
            MAYBE(check, assert_differs(previous->field_type, value));
            return check;
        }
        // nothing between content and field: the last element of content, if there is one
        auto element = ast::as<ast::ArrayType>(previous->field_type)->element_type;
        EBMA_CONVERT_TYPE(content_type, element);
        EBMU_COUNTER_TYPE(counter_type);
        EBMU_INT_LITERAL(zero, 0);
        EBMU_INT_LITERAL(one, 1);
        EBM_ARRAY_SIZE(length, value);
        EBM_BINARY_OP(not_empty, ebm::BinaryOp::not_equal, bool_type, length, zero);
        EBM_BINARY_OP(last_index, ebm::BinaryOp::sub, counter_type, length, one);
        EBM_INDEX(last, content_type, value, last_index);
        MAYBE(check, assert_differs(element, last));
        EBM_IF_STATEMENT(checked, not_empty, check, {});
        return checked;
    }

    expected<void> DecoderConverter::decode_array_type(ebm::IOData& io_desc, const std::shared_ptr<ast::ArrayType>& aty, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, std::vector<ebm::StatementRef>& pre_statements) {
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
        std::optional<ebm::ExpressionRef> length;
        std::optional<ebm::StatementRef> cond_loop;
        // An element that takes no byte leaves the input as it was, so a loop that reads up to
        // the end, or up to a terminator, would read it again and again.
        auto stream_position = [&]() -> expected<ebm::ExpressionRef> {
            ebm::ExpressionBody body;
            EBMU_COUNTER_TYPE(counter_type);
            body.type = counter_type;
            body.kind = ebm::ExpressionKind::GET_STREAM_OFFSET;
            body.stream_type(ebm::StreamType::INPUT);
            body.unit(ebm::SizeUnit::BYTE_FIXED);
            body.io_ref(io_desc.io_ref);
            EBMA_ADD_EXPR(position, std::move(body));
            ctx.state().get_current_io_input_desc().has_absolute_offset(true);
            ctx.state().need_propagate_io_input_desc();
            return position;
        };
        auto element_decoder_until = [&](auto&& underlying_decoder) -> expected<ebm::StatementRef> {
            const auto width = decoded_width(aty->element_type);
            if (width.none && !width.some) {
                return unexpect_error("{}:{}: field {}: an element of this `[..]` never takes a byte of the input, so reading would not end; use `[n]` with the number of the elements",
                                      ctx.state().get_source_file(field->loc.file), field->loc.line, field_name(*field));
            }
            MAYBE(element_decoder, underlying_decoder(std::nullopt));
            if (!width.none) {
                return element_decoder;
            }
            EBMU_COUNTER_TYPE(counter_type);
            EBMU_BOOL_TYPE(bool_type);
            MAYBE(before, stream_position());
            EBM_DEFINE_ANONYMOUS_VARIABLE(element_start, counter_type, before);
            MAYBE(after, stream_position());
            EBM_BINARY_OP(no_progress, ebm::BinaryOp::equal, bool_type, after, element_start);
            EBMA_ADD_STRING(error_msg, "An element of an array without a length took no byte, so reading would not end");
            EBM_ERROR_REPORT(error_report, error_msg, {}, ebm::ErrorKind::INVALID, from_weak(io_desc.field));
            EBM_IF_STATEMENT(check, no_progress, error_report, {});
            ebm::Block block;
            append(block, element_start_def);
            append(block, element_decoder);
            append(block, check);
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        };
        auto underlying_decoder = [&](std::optional<ebm::ExpressionRef> fixed_iter) -> expected<ebm::StatementRef> {
            ebm::Block block;
            if (fixed_iter) {
                EBM_INDEX(array_index, element_type, base_ref, *fixed_iter);
                EBM_DEFINE_VARIABLE(element, {}, element_type, array_index, ebm::VariableDeclKind::MUTABLE, true);
                MAYBE(decode_info, decode_field_type(aty->element_type, element, nullptr, from_weak(io_desc.field)));
                EBMA_ADD_STATEMENT(decode_stmt, std::move(decode_info));
                append(block, element_def);
                append(block, decode_stmt);
            }
            else {
                EBM_DEFAULT_VALUE(new_, element_type);
                EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_var, element_type, new_);
                MAYBE(decode_info, decode_field_type(aty->element_type, tmp_var, nullptr, from_weak(io_desc.field)));
                EBMA_ADD_STATEMENT(decode_stmt, std::move(decode_info));
                EBM_APPEND(appended, base_ref, tmp_var);
                MAYBE(stored, wrap_field_store_ref(ctx, appended, base_ref, tmp_var));
                append(block, tmp_var_def);
                append(block, decode_stmt);
                append(block, stored);
            }
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        };
        if (aty->length_value) {
            EBMU_INT_LITERAL(imm_len, *aty->length_value);
            MAYBE_VOID(ok, set_fixed_size(*aty->length_value));
            length = imm_len;
        }
        else if (ast::is_any_range(aty->length)) {
            if (field) {
                MAYBE(repeat, find_trailing_repeat(field));
                std::optional<KnownTail> known_tail;
                if (!repeat && field->follow != ast::Follow::end && field->follow != ast::Follow::constant && field->eventual_follow != ast::Follow::end) {
                    known_tail = find_known_tail(field);
                }
                if (is_alignment_vector(field)) {
                    MAYBE(req_size, get_alignment_requirement(ctx, *field->arguments->alignment_value / 8, ebm::StreamType::INPUT, io_desc.io_ref));
                    MAYBE_VOID(ok, set_dynamic_size(req_size));
                    length = req_size;
                }
                else if (field->follow == ast::Follow::end ||
                         (field->arguments && field->arguments->sub_byte_length)  // this means that the field is a sub-bytes field
                ) {
                    if (!is_byte) {
                        const auto single_byte = get_size(8);
                        EBM_CAN_READ_STREAM(can_read, io_desc.io_ref, ebm::StreamType::INPUT, single_byte);
                        MAYBE(element_decoder, element_decoder_until(underlying_decoder));
                        EBM_WHILE_LOOP(loop, can_read, element_decoder);
                        cond_loop = loop;
                    }

                    EBM_GET_REMAINING_BYTES(remain_size, ebm::StreamType::INPUT, io_desc.io_ref);
                    MAYBE_VOID(ok, set_dynamic_size(remain_size));
                }
                else if (repeat || known_tail || (field->eventual_follow == ast::Follow::end && field->follow == ast::Follow::fixed)) {
                    ebm::ExpressionRef last;
                    if (repeat) {
                        MAYBE(tail_size, scan_trailing_repeat(ctx, *repeat, io_desc, pre_statements));
                        last = tail_size;
                    }
                    else if (known_tail) {
                        MAYBE(tail_size, sum_known_tail(ctx, *known_tail, io_desc, pre_statements));
                        last = tail_size;
                    }
                    else {
                        EBMU_INT_LITERAL(tail, field->belong_struct.lock()->fixed_tail_size / 8);
                        last = tail;
                    }
                    EBM_GET_REMAINING_BYTES(remain_bytes, ebm::StreamType::INPUT, io_desc.io_ref);

                    if (!is_byte) {
                        EBMU_BOOL_TYPE(bool_type);
                        EBM_BINARY_OP(cond, ebm::BinaryOp::greater, bool_type, remain_bytes, last);
                        MAYBE(element_decoder, element_decoder_until(underlying_decoder));
                        EBM_WHILE_LOOP(loop, cond, element_decoder);
                        cond_loop = loop;
                    }
                    else {
                        // Without this the size below wraps around if the input is too short
                        // for the fields after the array. The loop above just does not run then.
                        EBMU_BOOL_TYPE(bool_type);
                        EBM_BINARY_OP(too_short, ebm::BinaryOp::less, bool_type, remain_bytes, last);
                        EBMA_ADD_STRING(error_msg, "Input is too short for the fields after the array");
                        EBMU_COUNTER_TYPE(missing_type);
                        ebm::ExpressionRef missing;
                        if (repeat) {
                            // The run at the end is that of the bytes so far: after one more byte, the
                            // bytes of the run can be those of the fields. More than 1 is not certain.
                            EBMU_INT_LITERAL(one, 1);
                            missing = one;
                        }
                        else {
                            // only where too_short holds, so last - remain_bytes is not negative
                            EBM_BINARY_OP(difference, ebm::BinaryOp::sub, missing_type, last, remain_bytes);
                            missing = difference;
                        }
                        MAYBE(arguments, missing_and_left(ctx, missing, remain_bytes));
                        EBM_ERROR_REPORT(error_report, error_msg, std::move(arguments), ebm::ErrorKind::SHORT_INPUT, from_weak(io_desc.field));
                        EBM_IF_STATEMENT(if_stmt, too_short, error_report, {});
                        pre_statements.push_back(if_stmt);
                    }

                    EBMU_COUNTER_TYPE(counter_type);
                    EBM_BINARY_OP(remain_size, ebm::BinaryOp::sub, counter_type, remain_bytes, last);
                    MAYBE_VOID(ok, set_dynamic_size(remain_size));
                }
                else if (field->follow == ast::Follow::constant) {
                    auto next = field->next.lock();
                    if (!next) {
                        return unexpect_error("Invalid next field");
                    }
                    auto str = ast::cast_to<ast::StrLiteralType>(next->field_type);
                    MAYBE(candidate, decode_base64(str->strong_ref));
                    if (is_byte && candidate.size() == 1) {
                        // Single-byte sentinel (e.g. a null terminator): emit a
                        // peek-free fused loop reusing the element decode + append of
                        // underlying_decoder, with a terminator check inserted between:
                        //    tmp = decode_element()       # consumes one byte
                        //    if tmp == sentinel:           # terminator: store + stop
                        //        this.<terminator>[0] = tmp
                        //        break
                        //    append(base_ref, tmp)
                        // Needs neither peek nor seek, so any backend can realize it.
                        // The terminator field's own read is skipped on the decode pass
                        // (it is stored here); see IndentBlock for_each_node. Its
                        // member-access comes from the Normal (struct decl) pass, which
                        // has already run by the time decode is generated.
                        MAYBE(next_id, ctx.state().is_visited(next, GenerateType::Normal));
                        auto next_member = ctx.state().get_self_ref_for_id(next_id);
                        if (!next_member) {
                            return unexpect_error("terminator field member-access not found");
                        }
                        EBMU_BOOL_TYPE(bool_type);
                        EBMU_INT_LITERAL(sentinel, static_cast<unsigned char>(candidate[0]));
                        EBMU_INT_LITERAL(zero_index, 0);

                        EBM_DEFAULT_VALUE(new_, element_type);
                        EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_var, element_type, new_);
                        MAYBE(decode_info, decode_field_type(aty->element_type, tmp_var, nullptr, from_weak(io_desc.field)));
                        EBMA_ADD_STATEMENT(decode_stmt, std::move(decode_info));

                        EBM_BINARY_OP(cond, ebm::BinaryOp::equal, bool_type, tmp_var, sentinel);
                        MAYBE(loop_id, ctx.repository().new_statement_id());
                        EBM_BREAK(break_stmt, loop_id);
                        EBM_INDEX(term_elem, element_type, *next_member, zero_index);
                        EBM_ASSIGNMENT(term_assign, term_elem, tmp_var);
                        MAYBE(term_stored, wrap_field_store_ref(ctx, term_assign, term_elem, tmp_var));
                        ebm::Block then_block;
                        append(then_block, term_stored);
                        append(then_block, break_stmt);
                        EBM_BLOCK(then_ref, std::move(then_block));
                        EBM_IF_STATEMENT(if_stmt, cond, then_ref, {});

                        EBM_APPEND(appended, base_ref, tmp_var);
                        MAYBE(stored, wrap_field_store_ref(ctx, appended, base_ref, tmp_var));

                        ebm::Block loop_body;
                        append(loop_body, tmp_var_def);
                        append(loop_body, decode_stmt);
                        append(loop_body, if_stmt);
                        append(loop_body, stored);
                        EBM_BLOCK(loop_body_ref, std::move(loop_body));

                        ebm::LoopStatement loop_stmt;
                        loop_stmt.loop_type = ebm::LoopType::INFINITE;
                        loop_stmt.body = loop_body_ref;
                        auto loop = make_loop(std::move(loop_stmt));
                        EBMA_ADD_STATEMENT(loop_ref, loop_id, std::move(loop));
                        cond_loop = loop_ref;
                        io_desc.size.unit = ebm::SizeUnit::DYNAMIC;

                        ctx.state().mark_decode_read_skipped(next);
                    }
                    else {
                        EBMU_U8_N_ARRAY(array_type, candidate.size(), ebm::ArrayAnnotation::read_temporary);
                        EBM_DEFAULT_VALUE(array_default, array_type);
                        EBM_DEFINE_ANONYMOUS_VARIABLE(temporary_read_buffer, array_type, array_default);

                        MAYBE(size, make_fixed_size(candidate.size(), ebm::SizeUnit::BYTE_FIXED));

                        auto peek_io = make_io_data(io_desc.io_ref, from_weak(io_desc.field), temporary_read_buffer, array_type, io_desc.attribute, size);
                        peek_io.attribute.is_peek(true);
                        EBM_READ_DATA(temporary_read, std::move(peek_io));

                        ebm::ExpressionRef cond;
                        EBMU_BOOL_TYPE(bool_type);
                        EBMU_U8(u8_t);
                        for (size_t i = 0; i < candidate.size(); i++) {
                            EBMU_INT_LITERAL(i_ref, i);
                            EBMU_INT_LITERAL(literal, static_cast<unsigned char>(candidate[i]));
                            EBM_INDEX(array_index, u8_t, temporary_read_buffer, i_ref);
                            EBM_BINARY_OP(check, ebm::BinaryOp::equal, bool_type, array_index, literal);
                            if (i == 0) {
                                cond = check;
                            }
                            else {
                                EBM_BINARY_OP(new_cond, ebm::BinaryOp::logical_and, bool_type, cond, check);
                                cond = new_cond;
                            }
                        }
                        if (is_nil(cond)) {
                            return unexpect_error("Condition expression is empty");
                        }
                        MAYBE(loop_id, ctx.repository().new_statement_id());
                        EBM_BREAK(break_stmt, loop_id);

                        EBM_IF_STATEMENT(if_stmt, cond, break_stmt, {});
                        MAYBE(data_decoder, element_decoder_until(underlying_decoder));

                        ebm::LoopStatement loop_stmt;
                        loop_stmt.loop_type = ebm::LoopType::INFINITE;
                        // for:
                        //    temporary_read_buffer = peek(candidate.size())
                        //    if temporary_read_buffer == candidate:
                        //        break
                        //    data = decode_element()
                        //    append(base_ref, data)
                        ebm::Block loop_body;
                        append(loop_body, temporary_read_buffer_def);
                        append(loop_body, temporary_read);
                        append(loop_body, if_stmt);
                        append(loop_body, data_decoder);
                        EBM_BLOCK(loop_body_ref, std::move(loop_body));
                        loop_stmt.body = loop_body_ref;

                        auto loop = make_loop(std::move(loop_stmt));

                        EBMA_ADD_STATEMENT(loop_ref, loop_id, std::move(loop));
                        cond_loop = loop_ref;
                        io_desc.size.unit = ebm::SizeUnit::DYNAMIC;
                    }
                }
                else {
                    return unexpect_error("field {}: where `[..]` ends is not known (follow: {}, {}); after it there can be nothing, a string literal, fields whose length is known before the array is read, or fields of a fixed length and a last field like `[..]u8(0)`",
                                          field_name(*field), to_string(field->follow), to_string(field->eventual_follow));
                }
            }
            else {
                return unexpect_error("expected field but got nullptr");
            }
        }
        else {
            EBMA_CONVERT_EXPRESSION(length_v, aty->length);
            auto body = ctx.repository().get_expression(length_v);
            if (!body) {
                return unexpect_error("Array length expression is not found");
            }
            MAYBE(negative_check, reject_negative_length(ctx, length_v, from_weak(io_desc.field)));
            if (negative_check) {
                pre_statements.push_back(*negative_check);
            }
            EBMU_COUNTER_TYPE(counter_type);
            EBM_CAST(casted_length, counter_type, body->body.type, length_v);
            MAYBE_VOID(ok, set_dynamic_size(casted_length));
            length = casted_length;
        }
        if (length && cond_loop) {
            return unexpect_error("Both length and cond_loop are set, which is not allowed; maybe BUG");
        }
        // For byte arrays (is_byte == true), the size is already set correctly
        // and no element-by-element loop is needed. Code generators handle
        // bytes IO as a primitive bulk operation.
        // Exception: Follow::constant sets cond_loop with DYNAMIC size (peek-until-marker loop).
        if (is_byte && !cond_loop) {
            return {};
        }
        // The loops below append to the vector: what an earlier decode of the same object left
        // in it has to go first.
        auto with_empty_vector = [&](ebm::StatementRef loop) -> expected<ebm::StatementRef> {
            MAYBE(vector, ctx.repository().get_expression(base_ref));
            const auto vector_type = vector.body.type;
            EBM_DEFAULT_VALUE(empty, vector_type);
            EBM_ASSIGNMENT(clear, base_ref, empty);
            ebm::Block block;
            append(block, clear);
            append(block, loop);
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        };
        if (cond_loop) {
            MAYBE(lowered, with_empty_vector(*cond_loop));
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::SCAN_UNTIL, lowered));
        }
        else if (length) {
            EBMU_COUNTER_TYPE(counter_type);
            EBM_COUNTER_LOOP_START(counter);
            MAYBE(decode_info, underlying_decoder(aty->length_value.has_value() ? std::make_optional(counter) : std::nullopt));
            EBM_COUNTER_LOOP_END(lowered_stmt, counter, *length, decode_info);
            if (!aty->length_value) {
                MAYBE(lowered, with_empty_vector(lowered_stmt));
                lowered_stmt = lowered;
            }
            io_desc.attribute.has_lowered_statement(true);
            io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ARRAY_FOR_EACH, lowered_stmt));
        }
        else {
            return unexpect_error("Neither length nor cond_loop is set, which is not allowed; maybe BUG");
        }
        return {};
    }

    // related and check_text name the error of each byte (ADR 0074): all the bytes have the same
    // text, `magic == "\177ELF"`, so that a language keeps one copy of it
    expected<void> compare_string_array(ConverterContext& ctx, ebm::Block& block, ebm::ExpressionRef n_array, const std::string& candidate,
                                        ebm::StatementRef related, ebm::StringRef check_text) {
        EBMU_U8(u8_t);
        for (size_t i = 0; i < candidate.size(); i++) {
            EBMU_INT_LITERAL(i_ref, i);
            EBMU_INT_LITERAL(literal, static_cast<unsigned char>(candidate[i]));
            EBM_INDEX(array_index, u8_t, n_array, i_ref);
            EBM_BINARY_OP(check, ebm::BinaryOp::equal, u8_t, array_index, literal);
            MAYBE(body, assert_statement_body(ctx, check, related, check_text));
            EBMA_ADD_STATEMENT(assert_stmt, std::move(body));
            append(block, assert_stmt);
        }
        return {};
    }

    expected<void> DecoderConverter::decode_str_literal_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StrLiteralType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field) {
        MAYBE(candidate, decode_base64(typ->strong_ref));

        MAYBE(io_size, make_fixed_size(candidate.size(), ebm::SizeUnit::BYTE_FIXED));
        io_desc.size = io_size;
        // Read straight into the field, so the read has the field's own type. A
        // read_temporary array type here told backends the target was a temporary
        // they may alias (ebm2go assigned a slice to the [N]uint8 field).
        EBM_READ_DATA(read_ref, make_io_data(io_desc.io_ref, from_weak(io_desc.field), base_ref, io_desc.data_type, io_desc.attribute, io_size));

        ebm::Block block;
        append(block, read_ref);
        // the literal as it is written in the .bgn (an escape stays an escape)
        ebm::StringRef check_text;
        if (field && field->ident && typ->strong_ref) {
            EBMA_ADD_STRING(text, cut_check_text(field->ident->ident + " == " + typ->strong_ref->value));
            check_text = text;
        }
        MAYBE_VOID(ok, compare_string_array(ctx, block, base_ref, candidate, from_weak(io_desc.field), check_text));
        EBM_BLOCK(block_ref, std::move(block));
        io_desc.attribute.has_lowered_statement(true);
        io_desc.lowered_statement(make_lowered_statement(ebm::LoweringIOType::STRING_FOR_EACH, block_ref));
        return {};
    }

    expected<void> DecoderConverter::decode_struct_type(ebm::IOData& io_desc, const std::shared_ptr<ast::StructType>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field) {
        auto base = typ->base.lock();
        auto fmt = ast::as<ast::Format>(base);
        if (!fmt) {
            return unexpect_error("Struct type must have a format");
        }
        if (typ->bit_size && !(fmt->encode_fn.lock() || fmt->decode_fn.lock())) {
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

        ctx.state().add_propagated_io_input_desc_hierarchy(cur_encdec.decoder_input_type, par_encdec.decoder_input_type);

        EBM_MEMBER_ACCESS(dec_access, par_encdec.decode_type, base_ref, par_encdec.decode);
        call_desc.callee = dec_access;

        // ADR 0034: tag each argument with the callee param it targets, so the call site
        // and the declaration agree on borrow vs own. Mirror of the encode side - see the
        // longer note in encode.cpp for why par_encdec is used instead of
        // resolve_callee_params (cyclic type graphs leave the callee's FUNCTION_DECL body
        // unmaterialized at this point).
        MAYBE(dec_in_def, ctx.repository().get_expression(cur_encdec.decoder_input));
        EBM_AS_ARG_PARAM(dec_in_arg, dec_in_def.body.type, cur_encdec.decoder_input, par_encdec.decoder_input_def);
        append(call_desc.arguments, dec_in_arg);
        for (auto& st : par_encdec.state_variables) {
            for (auto& cur_st : cur_encdec.state_variables) {
                if (cur_st.ast_field == st.ast_field) {
                    MAYBE(expr, ctx.repository().get_expression(cur_st.dec_var_expr));
                    EBM_AS_ARG_PARAM(as_arg, expr.body.type, cur_st.dec_var_expr, st.dec_var_def);
                    append(call_desc.arguments, as_arg);
                    break;
                }
            }
        }

        // TODO: add arguments
        auto func = ctx.state().get_current_function_id();
        MAYBE(init_field, make_field_init_check(ctx, base_ref, false, func));
        MAYBE(typ_ref, get_decoder_return_type(ctx));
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

    expected<ebm::StatementBody> DecoderConverter::decode_field_type(const std::shared_ptr<ast::Type>& typ, ebm::ExpressionRef base_ref, const std::shared_ptr<ast::Field>& field, ebm::StatementRef field_ref) {
        if (auto ity = ast::as<ast::IdentType>(typ)) {
            return decode_field_type(ity->base.lock(), base_ref, field, field_ref);
        }
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));

        EBMA_CONVERT_TYPE(typ_ref, typ, field);
        // Mirror of the encode side - see the note in encode.cpp::encode_field_type for why
        // this is the ambient endian rather than a default-constructed (unspec) attribute.
        MAYBE(ambient_attr, ctx.state().get_io_attribute(ebm::Endian::unspec, false, typ->bit_size.value_or(0)));
        ebm::IOData io_desc = make_io_data(cur_encdec.decoder_input_def, field_ref, base_ref, typ_ref, ambient_attr, ebm::Size{});
        std::vector<ebm::StatementRef> pre_statements;

        if (auto ity = ast::as<ast::IntType>(typ)) {
            MAYBE_VOID(ok, decode_int_type(io_desc, ast::cast_to<ast::IntType>(typ), base_ref));
        }
        else if (auto fty = ast::as<ast::FloatType>(typ)) {
            MAYBE_VOID(ok, decode_float_type(io_desc, ast::cast_to<ast::FloatType>(typ), base_ref));
        }
        else if (auto str_lit = ast::as<ast::StrLiteralType>(typ)) {
            MAYBE_VOID(ok, decode_str_literal_type(io_desc, ast::cast_to<ast::StrLiteralType>(typ), base_ref, field));
        }
        else if (auto ety = ast::as<ast::EnumType>(typ)) {
            MAYBE_VOID(ok, decode_enum_type(io_desc, ast::cast_to<ast::EnumType>(typ), base_ref, field));
        }
        else if (auto aty = ast::as<ast::ArrayType>(typ)) {
            MAYBE_VOID(ok, decode_array_type(io_desc, ast::cast_to<ast::ArrayType>(typ), base_ref, field, pre_statements));
        }
        else if (auto sty = ast::as<ast::StructType>(typ)) {
            MAYBE_VOID(ok, decode_struct_type(io_desc, ast::cast_to<ast::StructType>(typ), base_ref, field));
        }
        else {
            return unexpect_error("Unsupported type for decoding: {}", node_type_to_string(typ->node_type));
        }
        assert(io_desc.size.unit != ebm::SizeUnit::UNKNOWN);
        if (!pre_statements.empty()) {
            // The checks of the length come before the READ_DATA that uses it.
            EBM_READ_DATA(read_ref, std::move(io_desc));
            ebm::Block block;
            block.container.reserve(pre_statements.size() + 1);
            for (auto& stmt : pre_statements) {
                append(block, stmt);
            }
            append(block, read_ref);
            return make_block(std::move(block));
        }
        return make_read_data(std::move(io_desc));
    }

}  // namespace ebmgen
