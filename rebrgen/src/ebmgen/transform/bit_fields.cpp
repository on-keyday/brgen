/*license*/
#include "ebm/extended_binary_module.hpp"
#include "../convert/float.hpp"
#include "ebmgen/convert/helper.hpp"
#include "transform.hpp"
#include <testutil/timer.h>
#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <queue>
#include "../convert/helper.hpp"
#include "bit_manipulator.hpp"
#include <set>
#include <unordered_set>

namespace ebmgen {

    struct Route {
        std::vector<std::shared_ptr<CFG>> route;
        std::vector<size_t> bit_size_at;  // bits up to and including each node of route
        size_t bit_size = 0;
    };

    auto get_io(ebm::Statement& stmt, bool write) {
        return write ? stmt.body.write_data() : stmt.body.read_data();
    }

    // Whether a route that has no statement after `last` is known to fail. ERROR_REPORT
    // and ERROR_RETURN lead to the end of the function and nothing is read or written
    // after them. A RETURN, the last statement of the function, and the end of a lowered
    // statement (a graph of its own) say nothing of the kind.
    bool ends_in_error(CFGContext& tctx, const std::shared_ptr<CFG>& last) {
        auto stmt = tctx.tctx.statement_repository().get(last->original_node);
        return stmt && (stmt->body.kind == ebm::StatementKind::ERROR_RETURN ||
                        stmt->body.kind == ebm::StatementKind::ERROR_REPORT);
    }

    // Nothing if the size is not fixed.
    std::optional<size_t> fixed_type_bits(TransformContext& tctx, ebm::TypeRef ref) {
        auto type = tctx.type_repository().get(ref);
        if (!type) {
            return std::nullopt;
        }
        switch (type->body.kind) {
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::INT:
            case ebm::TypeKind::FLOAT:
                return type->body.size()->value();
            case ebm::TypeKind::ENUM:
                return fixed_type_bits(tctx, *type->body.base_type());
            case ebm::TypeKind::ARRAY: {
                auto element = fixed_type_bits(tctx, *type->body.element_type());
                if (!element) {
                    return std::nullopt;
                }
                return *element * type->body.length()->value();
            }
            case ebm::TypeKind::STRUCT: {
                auto stmt = tctx.statement_repository().get(from_weak(*type->body.id()));
                auto decl = stmt ? stmt->body.struct_decl() : nullptr;
                auto size = decl ? decl->size() : nullptr;
                if (!size || !size->size()) {
                    return std::nullopt;
                }
                if (size->unit == ebm::SizeUnit::BIT_FIXED) {
                    return size->size()->value();
                }
                if (size->unit == ebm::SizeUnit::BYTE_FIXED) {
                    return size->size()->value() * 8;
                }
                return std::nullopt;
            }
            default:
                return std::nullopt;
        }
    }

    // The bits of an IO inside a group. Nothing if the size is not fixed.
    std::optional<size_t> fixed_io_bits(TransformContext& tctx, const ebm::IOData& io_) {
        switch (io_.size.unit) {
            case ebm::SizeUnit::BIT_FIXED:
                return io_.size.size()->value();
            case ebm::SizeUnit::BYTE_FIXED:
                return io_.size.size()->value() * 8;
            case ebm::SizeUnit::ELEMENT_FIXED:
                return fixed_type_bits(tctx, io_.data_type);
            default:
                return std::nullopt;
        }
    }

    // The routes from `root` to the statements where the bits read or written add up to
    // whole bytes. Empty, that is no group, unless every route gets there or ends in an
    // error: a group is formed for all routes or for none, because the IO before a
    // branch is the same statement for all of its arms. If the group left a route out,
    // the bits on that route would be lost without an error.
    // `unknown_size` is set to an IO that a route reaches in the middle of a byte and whose
    // size is not fixed.
    std::vector<Route> search_byte_aligned_route(CFGContext& tctx, const std::shared_ptr<CFG>& root, size_t root_size, bool write, ebm::StatementRef& unknown_size) {
        Route first{
            .route = {root},
            .bit_size_at = {root_size},
            .bit_size = root_size,
        };
        if (root_size % 8 == 0) {
            return {std::move(first)};  // `[4]u4`
        }
        std::vector<Route> finalized_routes;
        std::queue<Route> candidates;
        candidates.push(std::move(first));
        while (!candidates.empty()) {
            auto r = candidates.front();
            candidates.pop();
            if (r.route.back()->next.empty() && !ends_in_error(tctx, r.route.back())) {
                return {};
            }
            for (auto& n : r.route.back()->next) {
                if (auto found = std::ranges::find(r.route, n); found != r.route.end()) {
                    // Back at a statement of this route: the route goes round a loop.
                    // A group has each statement once. If the round has no IO, leaving
                    // the loop is the only way on; otherwise the number of bits depends
                    // on the number of rounds.
                    if (r.bit_size_at[found - r.route.begin()] == r.bit_size) {
                        continue;
                    }
                    return {};
                }
                auto copy = r;
                copy.route.push_back(n);
                auto stmt = tctx.tctx.statement_repository().get(n->original_node);
                if (!stmt) {  // end of the function
                    if (ends_in_error(tctx, r.route.back())) {
                        continue;
                    }
                    return {};
                }
                if (auto io_ = get_io(*stmt, write)) {
                    if (auto add_bit = fixed_io_bits(tctx.tctx, *io_)) {
                        copy.bit_size += *add_bit;
                        if (copy.bit_size % 8 == 0) {
                            finalized_routes.push_back(std::move(copy));
                            continue;
                        }
                    }
                    else {
                        unknown_size = n->original_node;
                        return {};  // the size is not known here
                    }
                }
                copy.bit_size_at.push_back(copy.bit_size);
                candidates.push(std::move(copy));
            }
        }
        return finalized_routes;
    }

    // Whether every way to the fields of the group leads through its first field `root`.
    // The first field sets up the buffer and the position in it for the others. If the
    // group starts in the arm of a branch and goes on after the branch, a field after the
    // branch is also reached without the first one, and would use a buffer that is not there.
    bool entered_only_at_root(CFGContext& tctx, const DominatorTree& dom_tree, const std::shared_ptr<CFG>& root, const std::vector<Route>& routes, bool write) {
        for (auto& r : routes) {
            for (auto& node : r.route) {
                auto stmt = tctx.tctx.statement_repository().get(node->original_node);
                if (!stmt || !get_io(*stmt, write)) {
                    continue;
                }
                auto dominator = node;
                while (dominator != root) {
                    auto found = dom_tree.parent.find(dominator);
                    if (found == dom_tree.parent.end()) {
                        return false;
                    }
                    dominator = found->second;
                }
            }
        }
        return true;
    }

    expected<void> add_lowered_statements(CFGContext& tctx, ebm::IOData& io_copy, ebm::StatementRef node_id, ebm::StatementRef lowered_bit_operation, bool write) {
        auto& ctx = tctx.tctx.context();
        auto low = io_copy.lowered_statement();
        auto bit_shift_to_bit_op = make_lowered_statement(ebm::LoweringIOType::BIT_FIELD_TO_BIT_SHIFT, lowered_bit_operation);
        MAYBE(stmt, tctx.tctx.statement_repository().get_reloc_ptr(node_id));  // refetch because memory is relocated
        if (low) {
            MAYBE(io_, get_io(*stmt, write));
            if (auto low = io_.lowered_statement()) {
                if (low->lowering_type == ebm::LoweringIOType::MULTI_REPRESENTATION) {
                    MAYBE(block, stmt->body.lowered_io_statements());
                    append(block, bit_shift_to_bit_op);
                }
                else {
                    ebm::LoweredIOStatements lows;
                    append(lows, *low);
                    append(lows, bit_shift_to_bit_op);
                    EBM_LOWERED_IO_STATEMENTS(l, std::move(lows));
                    MAYBE(io_, get_io(*stmt, write));  // refetch because memory is relocated
                    io_.attribute.has_lowered_statement(true);
                    io_.lowered_statement(make_lowered_statement(ebm::LoweringIOType::MULTI_REPRESENTATION, l));
                }
            }
            else {
                io_.attribute.has_lowered_statement(true);
                io_.lowered_statement(bit_shift_to_bit_op);
            }
        }
        else {
            MAYBE(io_, get_io(*stmt, write));
            io_.attribute.has_lowered_statement(true);
            io_.lowered_statement(bit_shift_to_bit_op);
        }
        return {};
    }

    // A part of a struct that is read or written inside a bit group.
    struct PackedField {
        ebm::ExpressionRef target;  // the field, reached through the struct
        ebm::TypeRef type;
        size_t bit_offset = 0;  // from the first bit of the struct
        size_t bit_size = 0;
        // the ENCODE_INT_RANGE or ENCODE_FLOAT_RANGE check that the struct's own encode does before writing
        // the field; the group repeats it on `target` before it writes anything
        std::optional<ebm::StatementRef> range_check;
    };

    // "file:line: " of a field, or nothing
    std::string location_of(TransformContext& tctx, ebm::StatementRef field) {
        for (auto& loc : tctx.debug_locations()) {
            if (get_id(loc.ident) == get_id(field)) {
                return std::format("{}:{}: ", tctx.context().state().get_source_file(loc.file_id.value()), loc.line.value());
            }
        }
        return "";
    }

    std::string packed_field_name(TransformContext& tctx, ebm::StatementRef field) {
        auto stmt = tctx.statement_repository().get(field);
        if (stmt) {
            if (auto decl = stmt->body.field_decl()) {
                if (auto name = tctx.identifier_repository().get(decl->name)) {
                    return name->body.data;
                }
            }
        }
        return "(no name)";
    }

    // The integers a struct consists of, in the order its own encode or decode function
    // handles them. A bit group handles the struct as one integer, which is right only
    // if that function does nothing else than read or write its fields one after another,
    // with the same order of the bits as the group.
    expected<void> collect_packed_fields(TransformContext& tctx, const ebm::IOData& io_, ebm::ExpressionRef base, bool write, const std::string& name, size_t& bit_offset, std::vector<PackedField>& fields) {
        auto& ctx = tctx.context();
        auto unsupported = [&](auto&& reason) {
            return unexpect_error("field '{}' is a format inside a group of bits that does not start or end at a byte boundary, and {}", name, reason);
        };
        const auto endian = io_.attribute.endian();
        if (endian != ebm::Endian::little && endian != ebm::Endian::big) {
            return unsupported("the byte order is known only at run time");
        }
        MAYBE(type, tctx.type_repository().get(io_.data_type));
        auto struct_id = type.body.id();
        if (!struct_id) {
            return unsupported("its type has no declaration");
        }
        MAYBE(struct_stmt, tctx.statement_repository().get(from_weak(*struct_id)));
        MAYBE(struct_decl, struct_stmt.body.struct_decl());
        auto function = write ? struct_decl.encode_fn() : struct_decl.decode_fn();
        if (!function || is_nil(*function)) {
            return unsupported("the format has no function to encode or decode it");
        }
        MAYBE(function_stmt, tctx.statement_repository().get(*function));
        MAYBE(func_decl, function_stmt.body.func_decl());
        if (func_decl.attribute.is_user_defined()) {
            return unsupported("the format has its own encode or decode function");
        }
        // the range check of the field written next (see PackedField::range_check)
        std::optional<ebm::StatementRef> pending_range_check;
        auto walk = [&](auto&& self, ebm::StatementRef ref) -> expected<void> {
            MAYBE(stmt_, tctx.statement_repository().get(ref));
            auto stmt = stmt_;  // copy to avoid memory relocation
            if (auto block = stmt.body.block()) {
                for (auto& child : block->container) {
                    MAYBE_VOID(ok, self(self, child));
                }
                return {};
            }
            // The order set by an ENDIAN_VARIABLE is an attribute of the fields after it
            if (stmt.body.kind == ebm::StatementKind::RETURN || stmt.body.kind == ebm::StatementKind::ENDIAN_VARIABLE) {
                return {};
            }
            // The check that a number fits its width, made just before the field is written.
            // It is not dropped: the group makes it again on the field reached through the
            // struct (load_group_bits). Any other length check is refused as before.
            if (auto check = stmt.body.length_check(); check && write && !pending_range_check &&
                                                       (check->length_check_type == ebm::LengthCheckType::ENCODE_INT_RANGE || check->length_check_type == ebm::LengthCheckType::ENCODE_FLOAT_RANGE)) {
                pending_range_check = ref;
                return {};
            }
            auto field_io = get_io(stmt, write);
            if (!field_io) {
                return unsupported(std::format("the format does more than reading and writing fields of a fixed size ({})", to_string(stmt.body.kind)));
            }
            auto field_name = packed_field_name(tctx, from_weak(field_io->field));
            auto range_check = std::exchange(pending_range_check, std::nullopt);
            if (range_check) {
                MAYBE(check_stmt, tctx.statement_repository().get(*range_check));
                MAYBE(check, check_stmt.body.length_check());
                if (get_id(check.related_field) != get_id(field_io->field)) {
                    return unsupported(std::format("its check of the width of a field is not followed by the field ('{}')", field_name));
                }
            }
            MAYBE(target, tctx.expression_repository().get(field_io->target));
            auto target_base = target.body.base();
            auto target_member = target.body.member();
            if (target.body.kind != ebm::ExpressionKind::MEMBER_ACCESS || !target_base || !target_member) {
                return unsupported(std::format("its field '{}' is not stored as it is read", field_name));
            }
            MAYBE(self_expr, tctx.expression_repository().get(*target_base));
            if (self_expr.body.kind != ebm::ExpressionKind::SELF) {
                return unsupported(std::format("its field '{}' is part of a union", field_name));
            }
            if (field_io->attribute.is_peek()) {
                return unsupported(std::format("its field '{}' is only peeked", field_name));
            }
            auto size = field_io->size.size();
            if (!size || (field_io->size.unit != ebm::SizeUnit::BIT_FIXED && field_io->size.unit != ebm::SizeUnit::BYTE_FIXED)) {
                return unsupported(std::format("the size of its field '{}' is not fixed", field_name));
            }
            const auto bit_size = static_cast<size_t>(field_io->size.unit == ebm::SizeUnit::BYTE_FIXED ? size->value() * 8 : size->value());
            if (field_io->attribute.endian() != endian) {
                return unsupported(std::format("its field '{}' has another order of the bits than the group", field_name));
            }
            auto field_type = field_io->data_type;
            auto member = *target_member;
            EBM_MEMBER_ACCESS(access, field_type, base, member);
            MAYBE(field_type_body, tctx.type_repository().get(field_type));
            switch (field_type_body.body.kind) {
                case ebm::TypeKind::UINT:
                case ebm::TypeKind::INT:
                case ebm::TypeKind::ENUM:
                case ebm::TypeKind::BOOL:
                    fields.push_back({.target = access, .type = field_type, .bit_offset = bit_offset, .bit_size = bit_size, .range_check = range_check});
                    bit_offset += bit_size;
                    return {};
                case ebm::TypeKind::STRUCT: {
                    if (range_check) {
                        return unsupported(std::format("its field '{}' is a format with a check of its width", field_name));
                    }
                    const auto end = bit_offset + bit_size;
                    MAYBE_VOID(ok, collect_packed_fields(tctx, *field_io, access, write, name + "." + field_name, bit_offset, fields));
                    if (bit_offset != end) {
                        return unsupported(std::format("the fields of '{}' do not add up to its size", field_name));
                    }
                    return {};
                }
                default:
                    return unsupported(std::format("its field '{}' is not an integer ({})", field_name, to_string(field_type_body.body.kind)));
            }
        };
        auto body = func_decl.body;
        MAYBE_VOID(walked, walk(walk, body));
        if (pending_range_check) {
            return unsupported("its last check of the width of a field is not followed by the field");
        }
        return {};
    }

    // The function whose parameter is the stream `io_ref`, or nil.
    ebm::StatementRef function_of_stream(TransformContext& tctx, ebm::StatementRef io_ref) {
        for (auto& stmt : tctx.statement_repository().get_all()) {
            auto func = stmt.body.func_decl();
            if (!func) {
                continue;
            }
            for (auto& param : func->params.container) {
                if (get_id(param) == get_id(io_ref)) {
                    return stmt.id;
                }
            }
        }
        return {};
    }

    // The check of the width of `field` made again on the field reached through the
    // group's struct: the target of the struct's own check is `self.member`, or a cast of
    // it (an enum is widened to 64 bits), and `self.member` becomes `field.target`.
    expected<ebm::StatementRef> rebase_range_check(TransformContext& tctx, const PackedField& field, ebm::StatementRef function) {
        auto& ctx = tctx.context();
        MAYBE(check_stmt, tctx.statement_repository().get(*field.range_check));
        auto check = *check_stmt.body.length_check();
        MAYBE(target, tctx.expression_repository().get(check.target));
        auto value = field.target;
        auto value_type = field.type;
        if (target.body.kind == ebm::ExpressionKind::TYPE_CAST) {
            auto desc = target.body.type_cast_desc();
            if (!desc) {
                return unexpect_error("the check of the width of a field has a cast without its source");
            }
            MAYBE(source_expr, tctx.expression_repository().get(desc->source_expr));
            if (source_expr.body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
                return unexpect_error("the check of the width of a field is not on the field");
            }
            EBM_CAST(casted, target.body.type, desc->from_type, field.target);
            value = casted;
            value_type = target.body.type;
        }
        else if (target.body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
            return unexpect_error("the check of the width of a field is not on the field");
        }
        MAYBE(value_type_body, tctx.type_repository().get(value_type));
        const bool is_signed = value_type_body.body.kind == ebm::TypeKind::INT;
        auto name = packed_field_name(tctx, from_weak(check.related_field));
        if (value_type_body.body.kind == ebm::TypeKind::FLOAT) {
            return make_float_range_check(ctx, value, value_type, field.bit_size, from_weak(check.related_field), name, function);
        }
        return make_int_range_check(ctx, value, value_type, field.bit_size, is_signed, from_weak(check.related_field), name, function);
    }

    // The packed fields of the target if it is a struct, nothing otherwise.
    expected<std::vector<PackedField>> packed_fields(CFGContext& tctx, const ebm::IOData& io_, size_t bit_size, bool write) {
        std::vector<PackedField> fields;
        MAYBE(type, tctx.tctx.type_repository().get(io_.data_type));
        if (type.body.kind != ebm::TypeKind::STRUCT && type.body.kind != ebm::TypeKind::RECURSIVE_STRUCT) {
            return fields;
        }
        const auto name = packed_field_name(tctx.tctx, from_weak(io_.field));
        if (bit_size > 64) {
            return unexpect_error("field '{}' is a format of {} bits inside a group of bits that does not start or end at a byte boundary; up to 64 bits are supported", name, bit_size);
        }
        size_t bit_offset = 0;
        MAYBE_VOID(ok, collect_packed_fields(tctx.tctx, io_, io_.target, write, name, bit_offset, fields));
        if (bit_offset != bit_size) {
            return unexpect_error("the fields of '{}' have {} bits, but its size is {}", name, bit_offset, bit_size);
        }
        return fields;
    }

    size_t packed_shift(const PackedField& field, const ebm::IOData& io_, size_t bit_size) {
        return io_.attribute.endian() == ebm::Endian::little ? field.bit_offset : bit_size - field.bit_offset - field.bit_size;
    }

    // Store the bits read for one IO of a group: `value` is an integer of bit_size bits.
    expected<ebm::StatementRef> store_group_bits(CFGContext& tctx, const ebm::IOData& io_, ebm::ExpressionRef value, ebm::TypeRef unsigned_t, size_t bit_size) {
        auto& ctx = tctx.tctx.context();
        MAYBE(fields, packed_fields(tctx, io_, bit_size, false));
        if (fields.empty()) {
            EBM_BITS_CAST(casted, io_.data_type, unsigned_t, value);
            EBM_ASSIGNMENT(assign, io_.target, casted);
            return assign;
        }
        ebm::Block block;
        for (auto& field : fields) {
            EBMU_UINT_TYPE(field_unsigned_t, field.bit_size);
            EBMU_INT_LITERAL(shift, packed_shift(field, io_, bit_size));
            MAYBE(mask, get_max_value_expr(ctx, field_unsigned_t));
            EBM_BINARY_OP(shifted, ebm::BinaryOp::right_shift, unsigned_t, value, shift);
            EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, unsigned_t, shifted, mask);
            EBM_CAST(narrowed, field_unsigned_t, unsigned_t, masked);
            EBM_BITS_CAST(casted, field.type, field_unsigned_t, narrowed);
            EBM_ASSIGNMENT(assign, field.target, casted);
            append(block, assign);
        }
        EBM_BLOCK(assigns, std::move(block));
        return assigns;
    }

    // The integer of bit_size bits to write for one IO of a group. The fields of a struct
    // are put together in a variable, defined in `block`.
    expected<ebm::ExpressionRef> load_group_bits(CFGContext& tctx, ebm::Block& block, const ebm::IOData& io_, ebm::TypeRef unsigned_t, size_t bit_size) {
        auto& ctx = tctx.tctx.context();
        MAYBE(fields, packed_fields(tctx, io_, bit_size, true));
        if (fields.empty()) {
            EBM_BITS_CAST(casted, unsigned_t, io_.data_type, io_.target);
            return casted;
        }
        // every field is checked before any bit of the struct is put together
        auto function = function_of_stream(tctx.tctx, io_.io_ref);
        for (auto& field : fields) {
            if (field.range_check) {
                MAYBE(check, rebase_range_check(tctx.tctx, field, function));
                append(block, check);
            }
        }
        std::optional<ebm::ExpressionRef> packed;
        for (auto& field : fields) {
            EBMU_UINT_TYPE(field_unsigned_t, field.bit_size);
            EBMU_INT_LITERAL(shift, packed_shift(field, io_, bit_size));
            MAYBE(mask, get_max_value_expr(ctx, field_unsigned_t));
            EBM_BITS_CAST(as_unsigned, field_unsigned_t, field.type, field.target);
            EBM_CAST(widened, unsigned_t, field_unsigned_t, as_unsigned);
            // a value out of the range of the field must not reach the next one
            EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, unsigned_t, widened, mask);
            EBM_BINARY_OP(shifted, ebm::BinaryOp::left_shift, unsigned_t, masked, shift);
            if (packed) {
                EBM_BINARY_OP(combined, ebm::BinaryOp::bit_or, unsigned_t, *packed, shifted);
                packed = combined;
            }
            else {
                packed = shifted;
            }
        }
        EBM_DEFINE_ANONYMOUS_VARIABLE(packed_bits, unsigned_t, *packed);
        append(block, packed_bits_def);
        return packed_bits;
    }

    // One IO of a group, divided into the parts that are each read or written as one integer:
    // the elements of an array, or the IO as it is.
    struct GroupParts {
        std::vector<ebm::StatementRef> length_checks;  // of the arrays, before any part is written
        struct Part {
            ebm::IOData io;
            size_t bit_size = 0;
            std::optional<ebm::StatementRef> range_check;
        };
        std::vector<Part> parts;
    };

    constexpr size_t max_array_elements_in_group = 256;

    expected<void> divide_into_parts(CFGContext& tctx, const ebm::IOData& io_, bool write, GroupParts& result, bool is_element) {
        auto& ctx = tctx.tctx.context();
        const auto name = packed_field_name(tctx.tctx, from_weak(io_.field));
        MAYBE(type_, tctx.tctx.type_repository().get(io_.data_type));
        auto type = type_;  // copy to avoid memory relocation
        if (type.body.kind != ebm::TypeKind::ARRAY) {
            auto bits = is_element ? fixed_type_bits(tctx.tctx, io_.data_type) : fixed_io_bits(tctx.tctx, io_);
            if (!bits) {
                return unexpect_error("field '{}' starts in the middle of a byte, and its size is not fixed", name);
            }
            GroupParts::Part part{.io = io_, .bit_size = *bits};
            // An array of bytes has no check of its elements. That of a format is in packed_fields.
            const auto kind = type.body.kind;
            if (is_element && write && *bits <= 64) {
                auto function = function_of_stream(tctx.tctx, io_.io_ref);
                if ((kind == ebm::TypeKind::UINT && *bits != 8) || kind == ebm::TypeKind::INT) {
                    MAYBE(check, make_int_range_check(ctx, io_.target, io_.data_type, *bits, kind == ebm::TypeKind::INT, from_weak(io_.field), name, function));
                    part.range_check = check;
                }
                else if (kind == ebm::TypeKind::FLOAT && *bits != 64) {
                    MAYBE(check, make_float_range_check(ctx, io_.target, io_.data_type, *bits, from_weak(io_.field), name, function));
                    part.range_check = check;
                }
                else if (kind == ebm::TypeKind::ENUM) {
                    MAYBE(base, tctx.tctx.type_repository().get(*type.body.base_type()));
                    ebm::TypeBody wide_body;
                    wide_body.kind = base.body.kind;
                    MAYBE(wide_size, varint(64));
                    wide_body.size(wide_size);
                    EBMA_ADD_TYPE(wide_type, std::move(wide_body));
                    EBM_CAST(widened, wide_type, io_.data_type, io_.target);
                    MAYBE(check, make_int_range_check(ctx, widened, wide_type, *bits, wide_body.kind == ebm::TypeKind::INT, from_weak(io_.field), name, function));
                    part.range_check = check;
                }
            }
            result.parts.push_back(std::move(part));
            return {};
        }
        const auto length = type.body.length()->value();
        const auto element_type = *type.body.element_type();
        if (length > max_array_elements_in_group || result.parts.size() + length > max_array_elements_in_group) {
            return unexpect_error("{}field '{}' is an array that starts in the middle of a byte; up to {} elements are supported there",
                                  location_of(tctx.tctx, from_weak(io_.field)), name, max_array_elements_in_group);
        }
        // The check of the array itself is before its IO if the elements are bytes, and otherwise in
        // the loop over the elements, which the group does not use.
        const bool is_bytes = !is_element && io_.size.unit == ebm::SizeUnit::BYTE_FIXED;
        if (write && !is_bytes) {
            EBM_ARRAY_SIZE(array_size, io_.target);
            EBMU_INT_LITERAL(expected_length, length);
            EBMU_BOOL_TYPE(bool_type);
            EBM_BINARY_OP(mismatch, ebm::BinaryOp::not_equal, bool_type, array_size, expected_length);
            EBMA_ADD_STRING(error_msg, std::format("must have {} elements", length));
            EBM_ERROR_REPORT(error_report, error_msg, {}, ebm::ErrorKind::VALUE, from_weak(io_.field));
            EBM_IF_STATEMENT(if_mismatch, mismatch, error_report, {});
            EBM_LENGTH_CHECK(check, ebm::LengthCheckType::ENCODE_VECTOR_LENGTH, array_size, expected_length, from_weak(io_.field), function_of_stream(tctx.tctx, io_.io_ref), if_mismatch);
            result.length_checks.push_back(check);
        }
        for (size_t i = 0; i < length; i++) {
            EBMU_INT_LITERAL(index, i);
            EBM_INDEX(element, element_type, io_.target, index);
            auto element_io = make_io_data(io_.io_ref, from_weak(io_.field), element, element_type, io_.attribute, io_.size);
            element_io.attribute.has_lowered_statement(false);
            MAYBE_VOID(ok, divide_into_parts(tctx, element_io, write, result, true));
        }
        return {};
    }

    expected<GroupParts> group_parts(CFGContext& tctx, const ebm::IOData& io_, bool write) {
        GroupParts result;
        MAYBE_VOID(ok, divide_into_parts(tctx, io_, write, result, false));
        return result;
    }

    // multiple routes merged finally
    // like this:
    //     - b -
    // a -<      >- d
    //     - c -
    expected<void> multi_route_merged(CFGContext& tctx, ebm::StatementRef io_ref, std::vector<Route>& finalized_routes, size_t max_bit_size, bool write) {
        auto& ctx = tctx.tctx.context();
        ebm::Block block;
        EBMU_U8_N_ARRAY(max_buffer_t, max_bit_size / 8, write ? ebm::ArrayAnnotation::write_temporary : ebm::ArrayAnnotation::read_temporary);
        EBMU_COUNTER_TYPE(count_t);
        EBM_DEFAULT_VALUE(default_buf_v, max_buffer_t);
        EBMU_BOOL_TYPE(bool_t);
        EBMU_U8(u8_t);
        EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_buffer, max_buffer_t, default_buf_v);
        EBMU_INT_LITERAL(zero, 0);
        EBM_DEFINE_ANONYMOUS_VARIABLE(current_bit_offset, count_t, zero);
        EBM_DEFINE_ANONYMOUS_VARIABLE(read_offset, count_t, zero);

        ebm::StatementRef flush_buffer_statement;
        if (write) {  // incremental reserving
            MAYBE(new_id, ctx.repository().new_statement_id());
            flush_buffer_statement = new_id;
        }

        // added_bit = current_bit_offset + add_bit
        // new_size = (added_bit + 7) / 8
        // for read_offset < new_size:
        //    tmp_buffer[read_offset] = read u8
        //    read_offset++
        auto do_incremental = [&](ebm::StatementRef field, ebm::ExpressionRef added_bit) -> expected<ebm::StatementRef> {
            EBMU_INT_LITERAL(seven, 7);
            EBMU_INT_LITERAL(eight, 8);
            EBM_BINARY_OP(new_size_bit, ebm::BinaryOp::add, count_t, added_bit, seven);
            EBM_BINARY_OP(new_size, ebm::BinaryOp::div, count_t, new_size_bit, eight);
            EBM_BINARY_OP(condition, ebm::BinaryOp::less, bool_t, read_offset, new_size);
            if (write) {  // incremental reserving
                ebm::ReserveData reserve_data;
                reserve_data.write_data = to_weak(flush_buffer_statement);
                MAYBE(reserve_size, make_dynamic_size(new_size, ebm::SizeUnit::BYTE_DYNAMIC));
                reserve_data.size = reserve_size;
                EBM_RESERVE_DATA(reserve_stmt, std::move(reserve_data));
                return reserve_stmt;
            }
            ebm::Block block;
            {
                EBM_INDEX(indexed, u8_t, tmp_buffer, read_offset);
                auto data = make_io_data(io_ref, field, indexed, u8_t, {}, get_size(8));
                MAYBE(lowered, ctx.get_decoder_converter().decode_multi_byte_int_with_fixed_array(io_ref, field, 1, {}, indexed, u8_t));
                data.attribute.has_lowered_statement(true);
                data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, lowered));
                EBM_READ_DATA(read_to_temporary, std::move(data));
                append(block, read_to_temporary);
                EBM_INCREMENT(inc, read_offset, count_t);
                append(block, inc);
            }
            EBM_BLOCK(read, std::move(block));
            EBM_WHILE_LOOP(loop, condition, read);
            EBM_BINARY_OP(len, ebm::BinaryOp::sub, count_t, new_size, read_offset);
            auto data = make_io_data(io_ref, field, tmp_buffer, max_buffer_t, {}, *make_dynamic_size(len, ebm::SizeUnit::BYTE_DYNAMIC));
            MAYBE(offset, make_dynamic_size(read_offset, ebm::SizeUnit::BYTE_DYNAMIC));
            data.attribute.has_offset(true);
            data.offset(offset);
            data.attribute.has_lowered_statement(true);
            data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ARRAY_FOR_EACH, loop));
            EBM_READ_DATA(read_data, std::move(data));
            // The loop above is only one way to render the read: a backend that reads the
            // bytes at once never runs its increment. Advance read_offset here too, or the
            // next field reads the same bytes again. After the loop this changes nothing.
            EBM_ASSIGNMENT(advance, read_offset, new_size);
            ebm::Block read_and_advance;
            append(read_and_advance, read_data);
            append(read_and_advance, advance);
            EBM_BLOCK(read_and_advance_ref, std::move(read_and_advance));
            return read_and_advance_ref;
        };
        auto flush_buffer = [&](ebm::StatementRef field) -> expected<ebm::StatementRef> {
            EBMU_INT_LITERAL(eight, 8);
            EBM_BINARY_OP(div, ebm::BinaryOp::div, count_t, current_bit_offset, eight);
            MAYBE(cur_offset, make_dynamic_size(div, ebm::SizeUnit::BYTE_DYNAMIC));
            auto write_buffer = make_io_data(io_ref, field, tmp_buffer, max_buffer_t, {}, cur_offset);
            auto write_data = make_write_data(std::move(write_buffer));
            EBMA_ADD_STATEMENT(flush_stmt, flush_buffer_statement, std::move(write_data));
            return flush_stmt;
        };
        std::set<std::shared_ptr<CFG>> reached_route;
        for (auto& r : finalized_routes) {
            BitManipulator extractor(ctx, tmp_buffer, u8_t);
            for (size_t i = 0; i < r.route.size(); i++) {
                auto& c = r.route[i];
                if (reached_route.contains(c)) {
                    continue;
                }
                reached_route.insert(c);
                MAYBE(stmt, tctx.tctx.statement_repository().get(c->original_node));
                auto io_ = get_io(stmt, write);
                if (io_) {
                    auto io_copy = *io_;  // to avoid memory location movement
                    MAYBE(divided, group_parts(tctx, io_copy, write));
                    ebm::Block block;
                    for (auto& check : divided.length_checks) {
                        append(block, check);
                    }
                    for (size_t p = 0; p < divided.parts.size(); p++) {
                        auto& part_io = divided.parts[p].io;
                        if (divided.parts[p].range_check) {
                            append(block, *divided.parts[p].range_check);
                        }
                        const auto add_bit = divided.parts[p].bit_size;
                        EBMU_INT_LITERAL(bit_size, add_bit);
                        EBM_BINARY_OP(new_size_bit, ebm::BinaryOp::add, count_t, current_bit_offset, bit_size);
                        EBM_ASSIGNMENT(update_current_bit_offset, current_bit_offset, new_size_bit);

                        EBMU_UINT_TYPE(unsigned_t, add_bit);
                        if (i == 0 && p == 0) {
                            append(block, tmp_buffer_def);
                            append(block, current_bit_offset_def);
                            if (!write) {
                                append(block, read_offset_def);
                            }
                        }
                        if (!write) {
                            MAYBE(io_cond, do_incremental(from_weak(io_copy.field), new_size_bit));
                            EBM_DEFAULT_VALUE(zero, unsigned_t);
                            EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_holder, unsigned_t, zero);
                            auto assign = add_endian_specific(
                                ctx, io_copy.attribute,
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.read_bits_dynamic(current_bit_offset, bit_size, ebm::Endian::little, unsigned_t, tmp_holder);
                                },
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.read_bits_dynamic(current_bit_offset, bit_size, ebm::Endian::big, unsigned_t, tmp_holder);
                                });
                            if (!assign) {
                                return unexpect_error(std::move(assign.error()));
                            }
                            MAYBE(fin, store_group_bits(tctx, part_io, tmp_holder, unsigned_t, add_bit));
                            append(block, tmp_holder_def);
                            append(block, io_cond);
                            append(block, *assign);
                            append(block, fin);
                        }
                        else {
                            MAYBE(incremental_reserve, do_incremental(from_weak(io_copy.field), new_size_bit));
                            MAYBE(casted, load_group_bits(tctx, block, part_io, unsigned_t, add_bit));
                            auto assign = add_endian_specific(
                                ctx, io_copy.attribute,
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.write_bits_dynamic(current_bit_offset, bit_size, ebm::Endian::little, unsigned_t, casted);
                                },
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.write_bits_dynamic(current_bit_offset, bit_size, ebm::Endian::big, unsigned_t, casted);
                                });
                            if (!assign) {
                                return unexpect_error(std::move(assign.error()));
                            }
                            append(block, incremental_reserve);
                            append(block, *assign);
                        }
                        append(block, update_current_bit_offset);
                        if (write && i == r.route.size() - 1 && p == divided.parts.size() - 1) {
                            MAYBE(flush, flush_buffer(from_weak(io_copy.field)));
                            append(block, flush);
                        }
                    }
                    EBM_BLOCK(lowered_bit_operation, std::move(block));
                    MAYBE_VOID(add, add_lowered_statements(tctx, io_copy, c->original_node, lowered_bit_operation, write));
                }
            }
        }
        return {};
    }

    // single route
    // a - b - c - d
    // or
    // a - b - c
    //   \ - d (not merged finally)
    expected<void> single_route(CFGContext& tctx, ebm::StatementRef io_ref, std::vector<Route>& finalized_routes, size_t max_bit_size, bool write) {
        auto& ctx = tctx.tctx.context();
        ebm::Block block;
        EBMU_U8_N_ARRAY(max_buffer_t, max_bit_size / 8, write ? ebm::ArrayAnnotation::write_temporary : ebm::ArrayAnnotation::read_temporary);
        // EBMU_COUNTER_TYPE(count_t);
        EBM_DEFAULT_VALUE(default_buf_v, max_buffer_t);
        // EBMU_BOOL_TYPE(bool_t);
        EBMU_U8(u8_t);
        EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_buffer, max_buffer_t, default_buf_v);
        // EBMU_INT_LITERAL(zero, 0);
        //  EBM_DEFINE_ANONYMOUS_VARIABLE(current_bit_offset, count_t, zero);
        //  EBM_DEFINE_ANONYMOUS_VARIABLE(read_offset, count_t, zero);

        auto do_read = [&](ebm::StatementRef field, size_t& read_offset, size_t new_size) -> expected<ebm::StatementRef> {
            ebm::Block block;
            size_t original_read_offset = read_offset;
            while (read_offset < new_size) {
                EBMU_INT_LITERAL(read_offset_expr, read_offset);
                EBM_INDEX(indexed, u8_t, tmp_buffer, read_offset_expr);
                auto data = make_io_data(io_ref, field, indexed, u8_t, {}, get_size(8));
                MAYBE(lowered, ctx.get_decoder_converter().decode_multi_byte_int_with_fixed_array(io_ref, field, 1, {}, indexed, u8_t));
                data.attribute.has_lowered_statement(true);
                data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, lowered));
                EBM_READ_DATA(read_to_temporary, std::move(data));
                append(block, read_to_temporary);
                read_offset++;
            }
            EBM_BLOCK(read, std::move(block));
            auto data = make_io_data(io_ref, field, tmp_buffer, max_buffer_t, {}, get_size((new_size - original_read_offset) * 8));
            MAYBE(offset_lit, make_fixed_size(original_read_offset, ebm::SizeUnit::BYTE_FIXED));
            data.attribute.has_offset(true);
            data.offset(offset_lit);
            data.attribute.has_lowered_statement(true);
            data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ARRAY_FOR_EACH, read));
            EBM_READ_DATA(read_data, std::move(data));
            return read_data;
        };

        ebm::StatementRef flush_buffer_statement;
        bool is_single_route = finalized_routes.size() == 1;
        ebm::StatementRef initial_reserve_stmt;
        if (write) {  // incremental reserving
            MAYBE(new_id, ctx.repository().new_statement_id());
            flush_buffer_statement = new_id;
            if (is_single_route) {
                // reserve upfront for single route
                ebm::ReserveData reserve_data;
                reserve_data.write_data = to_weak(flush_buffer_statement);
                MAYBE(reserve_size, make_fixed_size(max_bit_size / 8, ebm::SizeUnit::BYTE_FIXED));
                reserve_data.size = reserve_size;
                EBM_RESERVE_DATA(reserve_stmt, std::move(reserve_data));
                initial_reserve_stmt = reserve_stmt;
            }
        }
        else {
            if (is_single_route) {
                // read upfront for single route
                size_t read_offset = 0;
                MAYBE(read_data, do_read(finalized_routes[0].route[0]->original_node, read_offset, max_bit_size / 8));
                initial_reserve_stmt = read_data;
            }
        }

        // added_bit = current_bit_offset + add_bit
        // new_size = (added_bit + 7) / 8
        // for read_offset < new_size:
        //    tmp_buffer[read_offset] = read u8
        //    read_offset++
        auto do_incremental = [&](ebm::StatementRef field, size_t& read_offset, size_t added_bit) -> expected<ebm::StatementRef> {
            // EBMU_INT_LITERAL(seven, 7);
            // EBMU_INT_LITERAL(eight, 8);
            // EBM_BINARY_OP(new_size_bit, ebm::BinaryOp::add, count_t, added_bit, seven);
            // EBM_BINARY_OP(new_size, ebm::BinaryOp::div, count_t, new_size_bit, eight);
            // EBM_BINARY_OP(condition, ebm::BinaryOp::less, bool_t, read_offset, new_size);
            auto new_size = (added_bit + 7) / 8;
            if (read_offset >= new_size) {
                return ebm::StatementRef{};
            }
            if (is_single_route) {
                return ebm::StatementRef{};  // already reserved upfront
            }
            if (write) {  // incremental reserving
                ebm::ReserveData reserve_data;
                reserve_data.write_data = ebm::WeakStatementRef{flush_buffer_statement};
                MAYBE(reserve_size, make_fixed_size(new_size, ebm::SizeUnit::BYTE_FIXED));
                reserve_data.size = reserve_size;
                EBM_RESERVE_DATA(reserve_stmt, std::move(reserve_data));
                return reserve_stmt;
            }
            /*
            ebm::Block block;
            size_t original_read_offset = read_offset;
            while (read_offset < new_size) {
                EBMU_INT_LITERAL(read_offset_expr, read_offset);
                EBM_INDEX(indexed, u8_t, tmp_buffer, read_offset_expr);
                auto data = make_io_data(io_ref, field, indexed, u8_t, {}, get_size(8));
                MAYBE(lowered, ctx.get_decoder_converter().decode_multi_byte_int_with_fixed_array(io_ref, field, 1, {}, indexed, u8_t));
                data.attribute.has_lowered_statement(true);
                data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::INT_TO_BYTE_ARRAY, lowered));
                EBM_READ_DATA(read_to_temporary, std::move(data));
                append(block, read_to_temporary);
                read_offset++;
            }
            EBM_BLOCK(read, std::move(block));
            auto data = make_io_data(io_ref, field, tmp_buffer, max_buffer_t, {}, get_size((new_size - original_read_offset) * 8));
            EBMU_INT_LITERAL(offset_lit, original_read_offset);
            data.attribute.has_offset(true);
            data.offset(offset_lit);
            data.attribute.has_lowered_statement(true);
            data.lowered_statement(make_lowered_statement(ebm::LoweringIOType::ARRAY_FOR_EACH, read));
            EBM_READ_DATA(read_data, std::move(data));
            return read_data;
            */
            return do_read(field, read_offset, new_size);
        };
        auto flush_buffer = [&](ebm::StatementRef field, size_t new_size_bit) -> expected<ebm::StatementRef> {
            // EBMU_INT_LITERAL(eight, 8);
            // EBM_BINARY_OP(div, ebm::BinaryOp::div, count_t, new_size_bit, eight);
            MAYBE(cur_offset, make_fixed_size(new_size_bit / 8, ebm::SizeUnit::BYTE_FIXED));
            auto write_buffer = make_io_data(io_ref, field, tmp_buffer, max_buffer_t, {}, cur_offset);
            auto write_data = make_write_data(std::move(write_buffer));
            EBMA_ADD_STATEMENT(flush_stmt, flush_buffer_statement, std::move(write_data));
            return flush_stmt;
        };
        std::set<std::shared_ptr<CFG>> reached_route;
        for (auto& r : finalized_routes) {
            BitManipulator extractor(ctx, tmp_buffer, u8_t);
            size_t current_bit_offset = 0;
            size_t read_offset = 0;
            for (size_t i = 0; i < r.route.size(); i++) {
                auto& c = r.route[i];

                MAYBE(stmt, tctx.tctx.statement_repository().get(c->original_node));
                auto io_ = get_io(stmt, write);
                if (io_) {
                    auto io_copy = *io_;  // to avoid memory location movement
                    if (reached_route.contains(c)) {
                        current_bit_offset += *fixed_io_bits(tctx.tctx, io_copy);
                        read_offset = (current_bit_offset + 7) / 8;
                        continue;
                    }
                    reached_route.insert(c);
                    MAYBE(divided, group_parts(tctx, io_copy, write));
                    ebm::Block block;
                    for (auto& check : divided.length_checks) {
                        append(block, check);
                    }
                    for (size_t p = 0; p < divided.parts.size(); p++) {
                        auto& part_io = divided.parts[p].io;
                        if (divided.parts[p].range_check) {
                            append(block, *divided.parts[p].range_check);
                        }
                        const auto add_bit = divided.parts[p].bit_size;
                        // EBMU_INT_LITERAL(bit_size, add_bit);
                        const auto bit_size = add_bit;
                        // EBM_BINARY_OP(new_size_bit, ebm::BinaryOp::add, count_t, current_bit_offset, bit_size);
                        // EBM_ASSIGNMENT(update_current_bit_offset, current_bit_offset, new_size_bit);
                        auto new_size_bit = current_bit_offset + bit_size;
                        EBMU_UINT_TYPE(unsigned_t, add_bit);
                        if (i == 0 && p == 0) {
                            append(block, tmp_buffer_def);
                            if (!is_nil(initial_reserve_stmt)) {
                                append(block, initial_reserve_stmt);
                            }
                            // append(block, current_bit_offset_def);
                            // if (!write) {
                            //    append(block, read_offset_def);
                            //}
                        }
                        if (!write) {
                            MAYBE(io_cond, do_incremental(from_weak(io_copy.field), read_offset, new_size_bit));
                            EBM_DEFAULT_VALUE(zero, unsigned_t);
                            EBM_DEFINE_ANONYMOUS_VARIABLE(tmp_holder, unsigned_t, zero);
                            auto assign = add_endian_specific(
                                ctx, io_copy.attribute,
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.read_bits(current_bit_offset, bit_size, ebm::Endian::little, unsigned_t, tmp_holder);
                                },
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.read_bits(current_bit_offset, bit_size, ebm::Endian::big, unsigned_t, tmp_holder);
                                });
                            if (!assign) {
                                return unexpect_error(std::move(assign.error()));
                            }
                            MAYBE(fin, store_group_bits(tctx, part_io, tmp_holder, unsigned_t, add_bit));
                            append(block, tmp_holder_def);
                            if (!is_nil(io_cond)) {
                                append(block, io_cond);
                            }
                            append(block, *assign);
                            append(block, fin);
                        }
                        else {
                            MAYBE(incremental_reserve, do_incremental(from_weak(io_copy.field), read_offset, new_size_bit));
                            MAYBE(casted, load_group_bits(tctx, block, part_io, unsigned_t, add_bit));
                            auto assign = add_endian_specific(
                                ctx, io_copy.attribute,
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.write_bits(current_bit_offset, bit_size, ebm::Endian::little, unsigned_t, casted);
                                },
                                [&] -> expected<ebm::StatementRef> {
                                    return extractor.write_bits(current_bit_offset, bit_size, ebm::Endian::big, unsigned_t, casted);
                                });
                            if (!assign) {
                                return unexpect_error(std::move(assign.error()));
                            }
                            if (!is_nil(incremental_reserve)) {
                                append(block, incremental_reserve);
                            }
                            append(block, *assign);
                            if (i == r.route.size() - 1 && p == divided.parts.size() - 1) {
                                MAYBE(flush, flush_buffer(from_weak(io_copy.field), new_size_bit));
                                append(block, flush);
                                // if other routes exist and this one is not last one,
                                // need new flush buffer statement id
                                if (finalized_routes.size() > 1 && &r != &finalized_routes.back()) {
                                    MAYBE(new_id, ctx.repository().new_statement_id());
                                    flush_buffer_statement = new_id;
                                }
                            }
                        }
                        // append(block, update_current_bit_offset);
                        current_bit_offset = new_size_bit;
                    }
                    EBM_BLOCK(lowered_bit_operation, std::move(block));
                    MAYBE_VOID(add, add_lowered_statements(tctx, io_copy, c->original_node, lowered_bit_operation, write));
                }
            }
        }
        return {};
    }

    // true if:
    // a - b - c - d
    //   \- e - f - g
    // false if:
    // a - b - c  - d
    //   \- e - f -/
    bool is_finally_unmerged(const std::vector<Route>& finalized_routes) {
        size_t i = 0;
        // detect first divergence
        while (true) {
            bool break_outer = false;
            std::shared_ptr<CFG> node;
            for (auto& r : finalized_routes) {
                if (i >= r.route.size()) {
                    return false;  // unexpected end
                }
                if (!node) {
                    node = r.route[i];
                }
                else if (node != r.route[i]) {
                    break_outer = true;
                    break;
                }
            }
            if (break_outer) {
                break;
            }
            if (!node) {
                return false;
            }
            i++;
        }
        // check routes after divergence are not merged again
        std::unordered_set<std::shared_ptr<CFG>> visited;
        for (auto& r : finalized_routes) {
            for (size_t j = i; j < r.route.size(); j++) {
                auto& c = r.route[j];
                if (visited.contains(c)) {
                    return false;
                }
                visited.insert(c);
            }
        }
        return true;
    }

    expected<void> add_lowered_bit_io(CFGContext& tctx, ebm::StatementRef io_ref, std::vector<Route>& finalized_routes, bool write) {
        print_if_verbose("Found ", finalized_routes.size(), " routes for ", write ? "write" : "read", "\n");
        size_t max_bit_size = 0;
        for (auto& r : finalized_routes) {
            print_if_verbose("  - ", r.route.size(), " node with ", r.bit_size, " bit\n");
            max_bit_size = (std::max)(max_bit_size, r.bit_size);
        }
        if (finalized_routes.size() == 1 || is_finally_unmerged(finalized_routes)) {
            MAYBE_VOID(ok, single_route(tctx, io_ref, finalized_routes, max_bit_size, write));
            return {};
        }
        MAYBE_VOID(ok, multi_route_merged(tctx, io_ref, finalized_routes, max_bit_size, write));
        return {};
    }

    // Every node of the control flow graph, each one after all nodes that lead to it
    // (loop back edges aside).
    std::vector<std::shared_ptr<CFG>> nodes_in_control_flow_order(const CFGStack& stack) {
        std::vector<std::shared_ptr<CFG>> order;
        std::vector<std::shared_ptr<CFG>> post_order;
        std::set<std::shared_ptr<CFG>> visited;
        auto visit = [&](auto&& self, const std::shared_ptr<CFG>& node) -> void {
            if (!visited.insert(node).second) {
                return;
            }
            for (auto& next : node->next) {
                self(self, next);
            }
            post_order.push_back(node);
        };
        auto visit_from = [&](const std::shared_ptr<CFG>& entry) {
            visit(visit, entry);
            order.insert(order.end(), post_order.rbegin(), post_order.rend());
            post_order.clear();
        };
        // A lowered statement is a graph of its own. If it is a loop, its entry has the
        // back edge as a predecessor.
        std::set<std::shared_ptr<CFG>> lowered_entries;
        for (auto& [id, node] : stack.cfg_map) {
            for (auto& lowered : node->lowered) {
                lowered_entries.insert(lowered.start);
            }
        }
        for (auto& [id, node] : stack.cfg_map) {
            if (lowered_entries.contains(node) || std::ranges::all_of(node->prev, [](auto& prev) { return prev.expired(); })) {
                visit_from(node);
            }
        }
        for (auto& [id, node] : stack.cfg_map) {
            visit_from(node);  // whatever no entry leads to
        }
        return order;
    }

    // `[3]u4` at the start of a byte: the bits of an array of a fixed number of elements that do not
    // each end at the end of a byte. Nothing for every other type.
    std::optional<size_t> bits_of_array_of_bits(TransformContext& tctx, const ebm::IOData& io_) {
        if (io_.size.unit != ebm::SizeUnit::ELEMENT_FIXED) {
            return std::nullopt;
        }
        auto element = tctx.type_repository().get(io_.data_type);
        while (element && element->body.kind == ebm::TypeKind::ARRAY) {
            element = tctx.type_repository().get(*element->body.element_type());
        }
        auto element_bits = element ? fixed_type_bits(tctx, element->id) : std::nullopt;
        if (!element_bits || *element_bits % 8 == 0) {
            return std::nullopt;
        }
        return fixed_io_bits(tctx, io_);
    }

    size_t elements_of_array(TransformContext& tctx, ebm::TypeRef ref) {
        size_t count = 1;
        auto type = tctx.type_repository().get(ref);
        while (type && type->body.kind == ebm::TypeKind::ARRAY) {
            count *= type->body.length()->value();
            type = tctx.type_repository().get(*type->body.element_type());
        }
        return count;
    }

    bool has_too_long_array(CFGContext& tctx, const std::vector<Route>& routes, bool write) {
        return std::ranges::any_of(routes, [&](const Route& r) {
            return std::ranges::any_of(r.route, [&](auto& node) {
                auto stmt = tctx.tctx.statement_repository().get(node->original_node);
                auto io_ = stmt ? get_io(*stmt, write) : nullptr;
                return io_ && elements_of_array(tctx.tctx, io_->data_type) > max_array_elements_in_group;
            });
        });
    }

    expected<void> lowered_dynamic_bit_io(CFGContext& tctx, const CFGList& cfg, bool write, bool very_slow_bit_ops) {
        // A bit field belongs to the group that the fields before it have opened, so a
        // group must be found from its first field, and its fields must not open another
        // one. The first field may be in a nested block (a field with a constant is
        // wrapped together with its assertion) and later ones in the arms of a branch:
        // going through the statements block by block gets both the order and the
        // extent of the groups wrong.
        //
        // Only a statement of a block opens a group. A field that is the whole body of a
        // loop, the element of `[n]u1`, is not: its group would consist of the same
        // statement several times over.
        std::unordered_set<std::uint64_t> in_block;
        for (auto& stmt : tctx.tctx.statement_repository().get_all()) {
            if (auto block = get_block(stmt.body)) {
                for (auto& ref : block->container) {
                    in_block.insert(get_id(ref));
                }
            }
        }
        DominatorTree dom_tree;  // of all functions
        for (auto& [id, result] : cfg.list) {
            dom_tree.parent.insert(result.dom_tree.parent.begin(), result.dom_tree.parent.end());
        }
        std::set<std::shared_ptr<CFG>> handled;
        for (auto& node : nodes_in_control_flow_order(tctx.stack)) {
            if (!in_block.contains(get_id(node->original_node)) || handled.contains(node)) {
                continue;
            }
            MAYBE(stmt, tctx.tctx.statement_repository().get(node->original_node));
            auto r = get_io(stmt, write);
            if (!r) {
                continue;
            }
            const auto array_bits = bits_of_array_of_bits(tctx.tctx, *r);
            if (r->size.unit != ebm::SizeUnit::BIT_FIXED && !array_bits) {
                continue;
            }
            ebm::StatementRef unknown_size;
            auto finalized_routes = search_byte_aligned_route(tctx, node, array_bits ? *array_bits : r->size.size()->value(), write, unknown_size);
            // A group that begins with an array is made if it can be. The generators that need one
            // refuse the elements of the array, and the others do not use it.
            if (array_bits && has_too_long_array(tctx, finalized_routes, write)) {
                continue;
            }
            // The bit stream variant (--very-slow-bit-ops) can read and write it.
            if (!array_bits && !is_nil(unknown_size) && !very_slow_bit_ops) {
                MAYBE(unknown_stmt, tctx.tctx.statement_repository().get(unknown_size));
                auto unknown_io = get_io(unknown_stmt, write);
                MAYBE(type, tctx.tctx.type_repository().get(unknown_io->data_type));
                if (type.body.kind == ebm::TypeKind::ARRAY || type.body.kind == ebm::TypeKind::VECTOR) {
                    auto field = from_weak(unknown_io->field);
                    return unexpect_error("{}field '{}' is an array that starts in the middle of a byte, and the size of it is not fixed; fill the byte before it, or give it a fixed number of elements of a fixed size (`ebmgen --very-slow-bit-ops` allows it for the generators that support bit-stream variants)",
                                          location_of(tctx.tctx, field), packed_field_name(tctx.tctx, field));
                }
            }
            if (finalized_routes.empty() || !entered_only_at_root(tctx, dom_tree, node, finalized_routes, write)) {
                continue;
            }
            MAYBE_VOID(added, add_lowered_bit_io(tctx, r->io_ref, finalized_routes, write));
            for (auto& fin : finalized_routes) {
                handled.insert(fin.route.begin(), fin.route.end());
            }
        }
        return {};
    }

}  // namespace ebmgen