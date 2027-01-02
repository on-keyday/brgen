/*license*/
#pragma once

#include <optional>
#include <string>
#include <vector>
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"

namespace ebmcodegen::util {
    // The parts of a TERMINATOR_IN_DATA check (ADR 0093) for a language that looks for the string with a
    // search of its own: `if <mark is in the array> { error }`, then the statements `rest`.
    struct TerminatorCheck {
        std::string mark;
        ebm::StatementRef error;               // the ERROR_REPORT
        std::vector<ebm::StatementRef> rest;  // the last bytes and the first ones of the string make it earlier
    };

    inline ebm::StatementRef first_error_report(auto&& ctx, ebm::StatementRef ref) {
        auto stmt = ctx.get(ref);
        if (!stmt) {
            return {};
        }
        auto& body = stmt->body;
        if (body.kind == ebm::StatementKind::ERROR_REPORT) {
            return ref;
        }
        if (auto* block = body.block()) {
            for (auto& child : block->container) {
                if (auto found = first_error_report(ctx, child); !is_nil(found)) {
                    return found;
                }
            }
        }
        if (auto* if_stmt = body.if_statement()) {
            return first_error_report(ctx, if_stmt->then_block);
        }
        if (auto* loop = body.loop()) {
            return first_error_report(ctx, loop->body);
        }
        return {};
    }

    // nullopt: not an array of bytes, or the bytes that are written are not those of the array (input.map).
    // Use the lowered statement then.
    ebmgen::expected<std::optional<TerminatorCheck>> terminator_check(auto&& ctx) {
        auto& check = ctx.length_check;
        if (is_nil(check.expected_length)) {
            return std::nullopt;
        }
        MAYBE(target, ctx.get(check.target));
        MAYBE(type, ctx.get(target.body.type));
        auto* element = type.body.element_type();
        if (!element) {
            return std::nullopt;
        }
        MAYBE(element_type, ctx.get(*element));
        if (element_type.body.kind != ebm::TypeKind::UINT || !element_type.body.size() || element_type.body.size()->value() != 8) {
            return std::nullopt;
        }
        MAYBE(literal, ctx.get(check.expected_length));
        MAYBE(string_ref, literal.body.string_value());
        MAYBE(string, ctx.get(string_ref));
        MAYBE(lowered, ctx.get(check.lowered_statement.id));
        MAYBE(block, lowered.body.block());
        if (block.container.empty()) {
            return std::nullopt;
        }
        TerminatorCheck out{.mark = string.body.data, .error = first_error_report(ctx, block.container[0])};
        if (out.mark.empty() || is_nil(out.error)) {
            return std::nullopt;
        }
        out.rest.assign(block.container.begin() + 1, block.container.end());
        return out;
    }

    // `if (cond) { error }` of the language, and the rest of the check
    template <class Result>
    ebmgen::expected<Result> write_terminator_check(auto&& ctx, auto& w, const TerminatorCheck& check, std::string_view open, std::string_view close) {
        MAYBE(error, ctx.visit(check.error));
        w.writeln(open);
        {
            auto scope = w.indent_scope();
            w.write(error.to_writer());
        }
        if (!close.empty()) {
            w.writeln(close);
        }
        for (auto& ref : check.rest) {
            MAYBE(rest, ctx.visit(ref));
            w.write(rest.to_writer());
        }
        return std::move(w);
    }
}  // namespace ebmcodegen::util
