/*license*/

#include "terminator.hpp"
#include <core/ast/tool/source_text.h>
#include <wrap/cout.h>
#include <format>
#include <functional>
#include <set>
#include "helper.hpp"

namespace ebmgen {
    expected<std::string> decode_base64(const std::shared_ptr<ast::StrLiteral>& lit);
    expected<ebm::StatementRef> make_fixed_length_check(ConverterContext& ctx, ebm::ExpressionRef array, std::uint64_t length, ebm::StatementRef field_ref, const std::shared_ptr<ast::Field>& field);

    namespace {
        // When do the next bytes look like the string?
        struct Match {
            bool possible = false;      // false: never
            ebm::ExpressionRef cond{};  // nil: always
            bool complete = true;       // false: there are values for which this cannot tell
        };

        struct Matcher {
            ConverterContext& ctx;
            const std::string& mark;
            std::set<const ast::Format*> visiting;

            size_t bits() const {
                return mark.size() * 8;
            }

            static Match unknown() {
                return Match{.complete = false};
            }

            static Match always() {
                return Match{.possible = true};
            }

            expected<ebm::ExpressionRef> join(ebm::BinaryOp op, ebm::ExpressionRef a, ebm::ExpressionRef b) {
                EBMU_BOOL_TYPE(bool_type);
                EBM_BINARY_OP(joined, op, bool_type, a, b);
                return joined;
            }

            expected<Match> both(Match a, const Match& b) {
                a.complete = a.complete && b.complete;
                a.possible = a.possible && b.possible;
                if (!a.possible || is_nil(b.cond)) {
                    return a;
                }
                if (is_nil(a.cond)) {
                    a.cond = b.cond;
                    return a;
                }
                MAYBE(joined, join(ebm::BinaryOp::logical_and, a.cond, b.cond));
                a.cond = joined;
                return a;
            }

            expected<Match> either(Match a, const Match& b) {
                const bool complete = a.complete && b.complete;
                if (!a.possible) {
                    a = b;
                }
                else if (b.possible) {
                    if (is_nil(a.cond) || is_nil(b.cond)) {
                        a.cond = {};
                    }
                    else {
                        MAYBE(joined, join(ebm::BinaryOp::logical_or, a.cond, b.cond));
                        a.cond = joined;
                    }
                }
                a.complete = complete;
                return a;
            }

            // the bits [pos, pos + count) of the string, the first one at the top
            std::uint64_t mark_bits(size_t pos, size_t count) const {
                std::uint64_t value = 0;
                for (size_t i = pos; i < pos + count; i++) {
                    value = value << 1 | ((static_cast<unsigned char>(mark[i / 8]) >> (7 - i % 8)) & 1);
                }
                return value;
            }

            // an integer that is written from the bit `pos` of the string on
            expected<Match> match_int(const ast::IntType& type, ebm::ExpressionRef value, size_t pos, bool big_known) {
                if (!type.bit_size || *type.bit_size == 0 || *type.bit_size > 64) {
                    return unknown();
                }
                const size_t width = *type.bit_size;
                const size_t count = std::min(width, bits() - pos);
                const bool whole = width % 8 == 0 && pos % 8 == 0;
                std::uint64_t expect = mark_bits(pos, count);
                size_t shift = width - count;  // big: the first bytes are the upper ones
                if (!(whole && width == 8)) {
                    auto reversed = [&] {
                        std::uint64_t value = 0;
                        for (size_t i = 0; i < count / 8; i++) {
                            value |= std::uint64_t(static_cast<unsigned char>(mark[pos / 8 + i])) << (8 * i);
                        }
                        return value;
                    };
                    const bool big = type.endian == ast::Endian::big || (type.endian == ast::Endian::unspec && big_known);
                    if (whole && type.endian == ast::Endian::little) {
                        expect = reversed();
                        shift = 0;
                    }
                    else if (!big && !(whole && count == width && reversed() == expect)) {
                        return unknown();
                    }
                }
                EBMU_BOOL_TYPE(bool_type);
                EBMU_UINT_TYPE(unsigned_type, width);
                MAYBE(value_expr, ctx.repository().get_expression(value));
                const auto value_type = value_expr.body.type;
                EBM_CAST(number, unsigned_type, value_type, value);
                if (count != width) {
                    if (shift != 0) {
                        EBMU_INT_LITERAL(shift_by, shift);
                        EBM_CAST(typed_shift, unsigned_type, shift_by_type(shift_by), shift_by);
                        EBM_BINARY_OP(upper, ebm::BinaryOp::right_shift, unsigned_type, number, typed_shift);
                        number = upper;
                    }
                    else {
                        EBMU_INT_LITERAL(mask, (std::uint64_t(1) << count) - 1);
                        EBM_CAST(typed_mask, unsigned_type, shift_by_type(mask), mask);
                        EBM_BINARY_OP(lower, ebm::BinaryOp::bit_and, unsigned_type, number, typed_mask);
                        number = lower;
                    }
                }
                EBMU_INT_LITERAL(literal, expect);
                EBM_BINARY_OP(same, ebm::BinaryOp::equal, bool_type, number, literal);
                return Match{.possible = true, .cond = same};
            }

            ebm::TypeRef shift_by_type(ebm::ExpressionRef literal) {
                return ctx.repository().get_expression(literal)->body.type;
            }

            // what comes after it, from a bit of the string on
            using Rest = std::function<expected<Match>(size_t pos)>;

            expected<Match> match(std::shared_ptr<ast::Type> type, ebm::ExpressionRef value, size_t pos, bool big_known, const Rest& rest) {
                while (auto ident = ast::as<ast::IdentType>(type)) {
                    type = ident->base.lock();
                }
                if (pos >= bits()) {
                    return always();
                }
                if (auto e = ast::as<ast::EnumType>(type)) {
                    auto base = e->base.lock();
                    type = base ? base->base_type : nullptr;
                }
                if (auto i = ast::as<ast::IntType>(type)) {
                    MAYBE(here, match_int(*i, value, pos, big_known));
                    if (!here.possible || pos + *i->bit_size >= bits()) {
                        return here;
                    }
                    MAYBE(after, rest(pos + *i->bit_size));
                    return both(here, after);
                }
                if (auto s = ast::as<ast::StrLiteralType>(type)) {
                    return match_string(ast::cast_to<ast::StrLiteralType>(type), pos, rest);
                }
                if (auto a = ast::as<ast::ArrayType>(type)) {
                    return match_array(*a, value, pos, rest);
                }
                if (auto s = ast::as<ast::StructType>(type)) {
                    return match_format(ast::as<ast::Format>(s->base.lock()), value, pos, rest);
                }
                return unknown();
            }

            expected<Match> match_string(const std::shared_ptr<ast::StrLiteralType>& type, size_t pos, const Rest& rest) {
                if (pos % 8 != 0 || !type->strong_ref) {
                    return unknown();
                }
                MAYBE(text, decode_base64(type->strong_ref));
                const auto count = std::min(text.size(), mark.size() - pos / 8);
                if (mark.compare(pos / 8, count, text, 0, count) != 0) {
                    return Match{};
                }
                return pos + count * 8 >= bits() ? expected<Match>(always()) : rest(pos + count * 8);
            }

            expected<Match> match_array(const ast::ArrayType& type, ebm::ExpressionRef value, size_t pos, const Rest& rest) {
                auto element = type.element_type;
                while (auto ident = ast::as<ast::IdentType>(element)) {
                    element = ident->base.lock();
                }
                auto integer = ast::as<ast::IntType>(element);
                if (!integer || integer->bit_size != 8 || pos % 8 != 0) {
                    return unknown();
                }
                const auto wanted = mark.size() - pos / 8;
                EBMU_BOOL_TYPE(bool_type);
                EBMU_U8(u8_t);
                // the first n bytes of the array are the next ones of the string
                auto first_bytes = [&](size_t n, Match so_far) -> expected<Match> {
                    for (size_t i = 0; i < n; i++) {
                        EBMU_INT_LITERAL(index, i);
                        EBM_INDEX(byte, u8_t, value, index);
                        EBMU_INT_LITERAL(literal, static_cast<unsigned char>(mark[pos / 8 + i]));
                        EBM_BINARY_OP(same, ebm::BinaryOp::equal, bool_type, byte, literal);
                        MAYBE(joined, both(so_far, Match{.possible = true, .cond = same}));
                        so_far = joined;
                    }
                    return so_far;
                };
                if (type.length_value) {
                    const auto n = std::min<size_t>(wanted, *type.length_value);
                    MAYBE(here, first_bytes(n, always()));
                    if (n == wanted) {
                        return here;
                    }
                    MAYBE(after, rest(pos + n * 8));
                    return both(here, after);
                }
                EBM_ARRAY_SIZE(size, value);
                EBMU_INT_LITERAL(wanted_ref, wanted);
                EBM_BINARY_OP(long_enough, ebm::BinaryOp::greater_or_eq, bool_type, size, wanted_ref);
                MAYBE(result, first_bytes(wanted, Match{.possible = true, .cond = long_enough}));
                for (size_t n = 0; n < wanted; n++) {
                    MAYBE(after, rest(pos + n * 8));
                    if (!after.possible) {
                        result.complete = result.complete && after.complete;
                        continue;
                    }
                    EBMU_INT_LITERAL(n_ref, n);
                    EBM_BINARY_OP(exact, ebm::BinaryOp::equal, bool_type, size, n_ref);
                    MAYBE(here, first_bytes(n, Match{.possible = true, .cond = exact}));
                    MAYBE(all, both(here, after));
                    MAYBE(joined, either(result, all));
                    result = joined;
                }
                return result;
            }

            expected<Match> match_format(const ast::Format* format, ebm::ExpressionRef value, size_t pos, const Rest& rest) {
                if (!format || !format->body || format->encode_fn.lock() || !visiting.insert(format).second) {
                    return unknown();
                }
                auto leave = futils::helper::defer([&] { visiting.erase(format); });
                return match_elements(format->body->elements, 0, value, pos, rest);
            }

            expected<Match> match_elements(const ast::node_list& elements, size_t at, ebm::ExpressionRef object, size_t pos, const Rest& rest) {
                for (; at < elements.size(); at++) {
                    auto& element = elements[at];
                    if (auto binary = ast::as<ast::Binary>(element); binary && !ast::is_assign_op(binary->op)) {
                        continue;  // an assertion
                    }
                    if (ast::as<ast::Assert>(element) || ast::as<ast::Function>(element)) {
                        continue;
                    }
                    auto field = ast::as<ast::Field>(element);
                    if (!field) {
                        return unknown();
                    }
                    if (field->is_state_variable) {
                        continue;
                    }
                    if (auto& args = field->arguments; args && (args->peek || args->alignment_value || !args->metadata.empty() || !args->assigns.empty())) {
                        return unknown();
                    }
                    auto next = [&, at](size_t pos) {
                        return match_elements(elements, at + 1, object, pos, rest);
                    };
                    auto id = ctx.state().is_visited(element, GenerateType::Normal);
                    if (!id) {
                        return unknown();  // the format is not converted yet: it has itself in it
                    }
                    auto decl = ctx.repository().get_statement(*id);
                    if (!decl || !decl->body.field_decl()) {
                        return unknown();
                    }
                    const auto type = decl->body.field_decl()->field_type;
                    EBM_IDENTIFIER(name, *id, type);
                    EBM_MEMBER_ACCESS(member, type, object, name);
                    return match(field->field_type, member, pos, ctx.state().is_only_big_endian(), next);
                }
                return rest(pos);
            }
        };
    }  // namespace

    expected<std::optional<ebm::StatementRef>> make_terminator_check(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, const std::shared_ptr<ast::ArrayType>& array,
                                                                     ebm::ExpressionRef data, ebm::StatementRef field_ref, const ByteMap& map) {
        if (!field || array->length_value || !ast::is_any_range(array->length) || field->follow != ast::Follow::constant ||
            (field->arguments && (field->arguments->alignment_value || field->arguments->sub_byte_length))) {
            return std::nullopt;
        }
        auto next = field->next.lock();
        auto literal = next ? ast::as<ast::StrLiteralType>(next->field_type) : nullptr;
        if (!literal || !literal->strong_ref) {
            return std::nullopt;
        }
        MAYBE(mark, decode_base64(literal->strong_ref));
        if (mark.empty()) {
            return std::nullopt;
        }
        auto element = array->element_type;
        while (auto ident = ast::as<ast::IdentType>(element)) {
            element = ident->base.lock();
        }
        EBMA_CONVERT_TYPE(element_type, array->element_type);
        // integers of whole bytes: where each byte of the array is, is known
        size_t width = 0;
        auto sized = element;
        if (auto e = ast::as<ast::EnumType>(sized)) {
            auto base = e->base.lock();
            sized = base ? base->base_type : nullptr;
        }
        if (auto integer = ast::as<ast::IntType>(sized); integer && integer->bit_size && *integer->bit_size % 8 == 0) {
            width = *integer->bit_size / 8;
        }
        bool big_known = false;
        if (width > 1) {
            MAYBE(attribute, ctx.state().get_io_attribute(ebm::Endian::unspec, false, width * 8));
            big_known = attribute.endian() == ebm::Endian::big;
        }
        EBMU_BOOL_TYPE(bool_type);
        EBM_ARRAY_SIZE(size, data);
        EBMA_ADD_STRING(message, "the array has the string that ends it");
        EBM_ERROR_REPORT(report, message, {}, ctx.state().failed_check_kind(), field_ref);
        auto refuse_if = [&](ebm::ExpressionRef cond) -> expected<ebm::StatementRef> {
            ebm::Block block;
            append(block, report);
            EBM_BLOCK(block_ref, std::move(block));
            EBM_IF_STATEMENT(refuse, cond, block_ref, {});
            return refuse;
        };
        auto element_at = [&](ebm::ExpressionRef place) -> expected<ebm::ExpressionRef> {
            EBM_INDEX(value, element_type, data, place);
            return map ? map(value, place) : expected<ebm::ExpressionRef>(value);
        };
        ebm::Block checks;
        Matcher matcher{ctx, mark};
        bool complete = true;
        {
            // an element, and for integers also the ones after it, at which the string begins
            EBM_COUNTER_LOOP_START(counter);
            EBM_ARRAY_SIZE(length, data);
            EBMU_COUNTER_TYPE(counter_type);
            std::function<expected<Match>(size_t, size_t)> from = [&](size_t index, size_t pos) -> expected<Match> {
                if (pos >= mark.size() * 8) {
                    return Matcher::always();
                }
                auto place = counter;
                Match there = Matcher::always();
                if (index != 0) {
                    if (width == 0) {
                        return Matcher::unknown();  // an element that is shorter than the string
                    }
                    EBMU_INT_LITERAL(offset, index);
                    EBM_BINARY_OP(moved, ebm::BinaryOp::add, counter_type, counter, offset);
                    place = moved;
                    EBM_BINARY_OP(left, ebm::BinaryOp::sub, counter_type, length, counter);
                    EBM_BINARY_OP(enough, ebm::BinaryOp::greater, bool_type, left, offset);
                    there.cond = enough;
                }
                MAYBE(value, element_at(place));
                MAYBE(here, matcher.match(element, value, pos, big_known, [&](size_t pos) { return from(index + 1, pos); }));
                // `i + 1 < n` before the element i + 1 is read
                return matcher.both(there, here);
            };
            MAYBE(found, from(0, 0));
            complete = found.complete;
            if (found.possible && is_nil(found.cond)) {
                return unexpect_error("field {}: each element begins with the string that ends the array ({}), so only an empty array could be read",
                                      field->ident ? field->ident->ident : "(no name)", literal->strong_ref->value);
            }
            if (found.possible) {
                MAYBE(refuse, refuse_if(found.cond));
                ebm::Block body;
                append(body, refuse);
                EBM_BLOCK(body_ref, std::move(body));
                EBM_COUNTER_LOOP_END(loop, counter, length, body_ref);
                append(checks, loop);
            }
        }
        // the last elements, when they and the first bytes of the string make it earlier: "ab" before "abab"
        for (size_t tail = 1; width != 0 && tail * width < mark.size(); tail++) {
            const size_t bytes = tail * width;
            if (mark.compare(bytes, mark.size() - bytes, mark, 0, mark.size() - bytes) != 0) {
                continue;
            }
            EBMU_COUNTER_TYPE(counter_type);
            EBMU_INT_LITERAL(tail_ref, tail);
            EBM_BINARY_OP(enough, ebm::BinaryOp::greater_or_eq, bool_type, size, tail_ref);
            const auto prefix = mark.substr(0, bytes);
            Matcher part{ctx, prefix};
            Match all{.possible = true, .cond = enough};
            for (size_t i = 0; i < tail; i++) {
                EBMU_INT_LITERAL(back, tail - i);
                EBM_BINARY_OP(place, ebm::BinaryOp::sub, counter_type, size, back);
                MAYBE(value, element_at(place));
                MAYBE(here, part.match(element, value, i * width * 8, big_known, [](size_t) -> expected<Match> { return Matcher::always(); }));
                MAYBE(joined, part.both(all, here));
                all = joined;
            }
            complete = complete && all.complete;
            if (all.possible) {
                MAYBE(refuse, refuse_if(all.cond));
                append(checks, refuse);
            }
        }
        if (!complete) {
            futils::wrap::cerr_wrap() << std::format("{}:{}: warning: field {}: encode does not notice the string that ends the array ({}) when an element of the array begins with it, and decode then ends there: which bytes an element begins with is not known here\n",
                                                     ctx.state().get_source_file(field->loc.file), field->loc.line, field->ident ? field->ident->ident : "(no name)", literal->strong_ref->value);
        }
        if (checks.container.empty()) {
            return std::nullopt;
        }
        EBM_BLOCK(checks_ref, std::move(checks));
        // without the string (expected_length) for a mapped field: what a search would have to look at is not an array
        ebm::ExpressionRef text;
        if (!map) {
            EBMA_CONVERT_EXPRESSION(mark_text, literal->strong_ref);
            text = mark_text;
        }
        EBM_LENGTH_CHECK(check, ebm::LengthCheckType::TERMINATOR_IN_DATA, data, text, field_ref, ctx.state().get_current_function_id(), checks_ref);
        return check;
    }

    expected<ebm::StatementRef> make_literal_check(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, const std::shared_ptr<ast::StrLiteralType>& literal,
                                                   ebm::ExpressionRef value, ebm::StatementRef field_ref) {
        MAYBE(mark, decode_base64(literal->strong_ref));
        EBMU_BOOL_TYPE(bool_type);
        EBMU_U8(u8_t);
        auto each_byte_is = [&](auto&& byte_of) -> expected<ebm::ExpressionRef> {
            ebm::ExpressionRef all;
            for (size_t i = 0; i < mark.size(); i++) {
                EBMU_INT_LITERAL(index, i);
                EBM_INDEX(byte, u8_t, value, index);
                EBMU_INT_LITERAL(expect, static_cast<std::uint64_t>(byte_of(i)));
                EBM_BINARY_OP(same, ebm::BinaryOp::equal, bool_type, byte, expect);
                if (is_nil(all)) {
                    all = same;
                    continue;
                }
                EBM_BINARY_OP(joined, ebm::BinaryOp::logical_and, bool_type, all, same);
                all = joined;
            }
            return all;
        };
        MAYBE(cond, each_byte_is([&](size_t i) { return static_cast<unsigned char>(mark[i]); }));
        if (mark.find_first_not_of('\0') != std::string::npos) {
            // a new object has zeros: the string of the .bgn is written for it
            MAYBE(unset, each_byte_is([](size_t) { return 0; }));
            EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, cond, unset);
            cond = either;
        }
        // the value of another length, where the type of the language does not have it
        MAYBE(length, make_fixed_length_check(ctx, value, mark.size(), field_ref, field));
        EBMA_ADD_STRING(check_text, cut_check_text(field->ident->ident + " == " + literal->strong_ref->value));
        MAYBE(same, assert_statement(ctx, cond, field_ref, check_text));
        ebm::Block block;
        append(block, length);
        append(block, same);
        EBM_BLOCK(block_ref, std::move(block));
        EBMA_CONVERT_EXPRESSION(text, literal->strong_ref);
        EBM_LENGTH_CHECK(check, ebm::LengthCheckType::LITERAL_VALUE, value, text, field_ref, ctx.state().get_current_function_id(), block_ref);
        return check;
    }
}  // namespace ebmgen
