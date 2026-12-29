/*license*/
#pragma once
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/access.hpp>
#include <ebmgen/common.hpp>
#include <ebmgen/mapping.hpp>
#include <cstdint>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "context.hpp"

namespace ebmcodegen::util {
    // Where a decode function needs to know how much input is left (`input.remain`, and
    // `xs :[..]P  t :u8`), which a stream that cannot seek does not tell. The visitor's
    // config holds the cache: unordered_map<uint64_t, RemainingLengthUses> remaining_length_uses.

    struct RemainingLengthUses {
        struct Use {
            ebm::StatementRef range;   // the subrange whose length is needed; nil for the function's input
            ebm::StatementRef anchor;  // the statement of a block to prepare the input in front of
            ebm::StatementRef callee;  // needed only if this decode function needs it; nil if needed here
        };
        std::vector<Use> uses;
        std::vector<ebm::StatementRef> all_ranges;
    };

    // The `if remaining != 0 { error }` that ebmgen puts after the read of a subrange (ADR 0060), or nil
    inline ebm::StatementRef find_whole_subrange_check(const ebmgen::MappingTable& mapping, const ebm::SubByteRange& range) {
        auto io = mapping.get_statement(range.io_statement);
        auto block = io ? io->body.block() : nullptr;
        if (!block || block->container.size() != 2) {
            return {};
        }
        auto check = mapping.get_statement(block->container[1]);
        auto if_ = check ? check->body.if_statement() : nullptr;
        auto cond = if_ ? mapping.get_expression(if_->condition.cond) : nullptr;
        if (!cond || cond->body.bop() == nullptr || *cond->body.bop() != ebm::BinaryOp::not_equal) {
            return {};
        }
        auto remaining = mapping.get_expression(*cond->body.left());
        if (!remaining || remaining->body.kind != ebm::ExpressionKind::GET_REMAINING_BYTES ||
            get_id(*remaining->body.io_ref()) != get_id(range.io_ref)) {
            return {};
        }
        return block->container[1];
    }

    // Collects the uses in one decode function. Both a statement and its lowered form are
    // walked: a use too many costs a check at run time, one missed would be a wrong length.
    struct RemainingLengthCollector {
        ebmgen::MappingTable& mapping;
        RemainingLengthUses& result;

       private:
        struct Range {
            ebm::StatementRef io;
            ebm::StatementRef statement;
        };
        std::vector<Range> ranges;
        ebm::StatementRef anchor;
        // the reader of a loop must not change from one round to the next (an until-EOF
        // loop gives the element a reader of its own)
        bool in_loop = false;
        std::unordered_set<std::uint64_t> active;
        // Equal expressions and statements are one in the EBM, so the number of ways to one grows
        // exponentially in nested conditions. Those that have nothing to add are walked once.
        std::unordered_set<std::uint64_t> expressions_without_use;
        std::unordered_set<std::uint64_t> statements_without_use;
        size_t cuts = 0;  // how often the walk stopped at a statement that it is in

        // how much was found so far; nothing was found in between if it is the same
        auto progress() const {
            return std::tuple(result.uses.size(), result.all_ranges.size(), cuts);
        }

        ebmgen::expected<void> add_use(std::optional<ebm::StatementRef> io, ebm::StatementRef callee) {
            RemainingLengthUses::Use use{.anchor = anchor, .callee = callee};
            if (!ranges.empty()) {
                if (io && get_id(*io) != get_id(ranges.back().io)) {
                    return ebmgen::unexpect_error("the remaining length of an input is used inside a subrange of it");
                }
                use.range = ranges.back().statement;
            }
            else if (is_nil(anchor)) {
                return ebmgen::unexpect_error("the remaining length is used outside of a block");
            }
            result.uses.push_back(use);
            return {};
        }

        ebmgen::expected<void> visit_refs(const auto& body) {
            ebmgen::expected<void> status{};
            auto walk = [&](auto&& self, const char*, const auto& value) -> void {
                using T = std::decay_t<decltype(value)>;
                if (!status) {
                    return;
                }
                if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                    status = visit_expression(value);
                }
                else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                    status = visit(value);
                }
                else if constexpr (std::is_pointer_v<T>) {
                    if (value) {
                        self(self, "", *value);
                    }
                }
                else if constexpr (requires { value.begin(); value.end(); typename T::value_type; }) {
                    if constexpr (std::is_class_v<typename T::value_type>) {
                        for (auto& elem : value) {
                            self(self, "", elem);
                        }
                    }
                }
                else if constexpr (requires { value.visit(self); }) {
                    value.visit(self);
                }
            };
            body.visit(walk);
            return status;
        }

        ebmgen::expected<void> visit_expression(ebm::ExpressionRef ref) {
            if (is_nil(ref)) {
                return {};
            }
            if (expressions_without_use.contains(get_id(ref))) {
                return {};
            }
            auto expr = mapping.get_expression(ref);
            if (!expr) {
                return ebmgen::unexpect_error("expression {} not found", get_id(ref));
            }
            const auto before = progress();
            if (expr->body.kind == ebm::ExpressionKind::GET_REMAINING_BYTES) {
                return add_use(*expr->body.io_ref(), {});
            }
            if (expr->body.kind == ebm::ExpressionKind::CALL) {
                auto callee = ebmgen::access_field<"call_desc.callee.member.body.id">(mapping, ref);
                auto func = ebmgen::access_field<"func_decl">(mapping, callee);
                if (func && func->kind == ebm::FunctionKind::DECODE) {
                    MAYBE_VOID(added, add_use(std::nullopt, from_weak(*callee)));
                }
            }
            MAYBE_VOID(ok, visit_refs(expr->body));
            if (progress() == before) {
                expressions_without_use.insert(get_id(ref));
            }
            return {};
        }

        ebmgen::expected<void> visit_body(ebm::StatementRef ref, const ebm::StatementBody& body) {
            switch (body.kind) {
                case ebm::StatementKind::BLOCK: {
                    auto outer = anchor;
                    for (auto& child : body.block()->container) {
                        if (!in_loop) {
                            anchor = child;
                        }
                        MAYBE_VOID(ok, visit(child));
                    }
                    anchor = outer;
                    return {};
                }
                case ebm::StatementKind::LOOP_STATEMENT: {
                    auto outer = std::exchange(in_loop, true);
                    MAYBE_VOID(ok, visit_refs(body));
                    in_loop = outer;
                    return {};
                }
                case ebm::StatementKind::SUB_BYTE_RANGE: {
                    auto range = body.sub_byte_range();
                    if (auto length = range->length()) {
                        MAYBE_VOID(ok, visit_expression(*length));
                    }
                    result.all_ranges.push_back(ref);
                    ranges.push_back({range->io_ref, ref});
                    // a subrange knows whether it was read to its end without knowing its length
                    auto check = find_whole_subrange_check(mapping, *range);
                    if (!is_nil(check)) {
                        active.insert(get_id(check));
                    }
                    MAYBE_VOID(ok, visit(range->io_statement));
                    ranges.pop_back();
                    return {};
                }
                case ebm::StatementKind::READ_DATA: {
                    auto io = body.read_data();
                    auto size = io->size.ref();
                    if (!size) {
                        return visit_refs(body);
                    }
                    auto expr = mapping.get_expression(*size);
                    if (!expr || expr->body.kind != ebm::ExpressionKind::GET_REMAINING_BYTES) {
                        return visit_refs(body);
                    }
                    // `[..]u8` reads until the end, which needs no length
                    MAYBE_VOID(target, visit_expression(io->target));
                    if (auto low = io->lowered_statement()) {
                        return visit(low->io_statement.id);
                    }
                    return {};
                }
                case ebm::StatementKind::FUNCTION_DECL:
                case ebm::StatementKind::STRUCT_DECL:
                case ebm::StatementKind::ENUM_DECL:
                case ebm::StatementKind::ENUM_MEMBER_DECL:
                case ebm::StatementKind::PROPERTY_DECL:
                case ebm::StatementKind::FIELD_DECL:
                case ebm::StatementKind::COMPOSITE_FIELD_DECL:
                case ebm::StatementKind::PARAMETER_DECL:
                case ebm::StatementKind::PROGRAM_DECL:
                    return {};  // named by a statement, not run by it
                default:
                    return visit_refs(body);
            }
        }

        ebmgen::expected<void> visit(ebm::StatementRef ref) {
            if (is_nil(ref)) {
                return {};
            }
            if (statements_without_use.contains(get_id(ref))) {
                return {};
            }
            auto stmt = mapping.get_statement(ref);
            if (!stmt) {
                return ebmgen::unexpect_error("statement {} not found", get_id(ref));
            }
            if (!active.insert(get_id(ref)).second) {
                cuts++;
                return {};
            }
            const auto before = progress();
            MAYBE_VOID(ok, visit_body(ref, stmt->body));
            active.erase(get_id(ref));
            if (progress() == before) {
                statements_without_use.insert(get_id(ref));
            }
            return {};
        }

       public:
        RemainingLengthCollector(ebmgen::MappingTable& mapping, RemainingLengthUses& result)
            : mapping(mapping), result(result) {}

        ebmgen::expected<void> collect(const ebm::FunctionDecl& func) {
            return visit(func.body);
        }
    };

    // `cache` holds what is known of the functions seen so far
    ebmgen::expected<const RemainingLengthUses*> get_remaining_length_uses(auto&& ctx, ebm::StatementRef func_ref) {
        auto& cache = ctx.config().remaining_length_uses;
        if (auto found = cache.find(get_id(func_ref)); found != cache.end()) {
            return &found->second;
        }
        ebmgen::MappingTable& mapping = get_visitor(ctx).module_;
        MAYBE(func, ctx.template get_field<"func_decl">(func_ref));
        RemainingLengthUses uses;
        RemainingLengthCollector collector{mapping, uses};
        MAYBE_VOID(ok, collector.collect(func));
        return &cache.emplace(get_id(func_ref), std::move(uses)).first->second;
    }

    // Whether the function, or one it hands its input to, needs the length of that input.
    ebmgen::expected<bool> needs_remaining_length(auto&& ctx, ebm::StatementRef func_ref) {
        std::vector<ebm::StatementRef> todo{func_ref};
        std::unordered_set<std::uint64_t> seen;
        while (!todo.empty()) {
            auto current = todo.back();
            todo.pop_back();
            if (!seen.insert(get_id(current)).second) {
                continue;
            }
            MAYBE(uses, get_remaining_length_uses(ctx, current));
            for (auto& use : uses->uses) {
                if (!is_nil(use.range)) {
                    continue;
                }
                if (is_nil(use.callee)) {
                    return true;
                }
                todo.push_back(use.callee);
            }
        }
        return false;
    }
}  // namespace ebmcodegen::util
