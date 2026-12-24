/*license*/
#pragma once
#include <ebmcodegen/stub/util.hpp>
#include <vector>

namespace ebm2ts {
    // While alive, the getter read as `ref` may give null: directly, or through what
    // is rendered without computing with the value (optional wrappers, casts that keep it).
    struct NullableReadScope {
        std::vector<ebm::ExpressionRef>& reads;
        const std::size_t depth;

        explicit NullableReadScope(auto& ctx)
            : reads(ctx.config().nullable_reads), depth(reads.size()) {}
        NullableReadScope(const NullableReadScope&) = delete;
        ~NullableReadScope() {
            reads.erase(reads.begin() + depth, reads.end());
        }

        void allow(auto& ctx, ebm::ExpressionRef ref) {
            while (!is_nil(ref)) {
                reads.push_back(ref);
                auto expr = ctx.get(ref);
                if (!expr) {
                    return;  // reported when it is rendered
                }
                switch (expr->body.kind) {
                    case ebm::ExpressionKind::OPTIONAL_OF:
                    case ebm::ExpressionKind::ADDRESS_OF:
                        if (auto target = expr->body.target_expr()) {
                            ref = *target;
                            continue;
                        }
                        return;
                    case ebm::ExpressionKind::TYPE_CAST: {
                        auto desc = expr->body.type_cast_desc();
                        if (!desc || desc->cast_call()) {
                            return;
                        }
                        switch (desc->cast_kind) {
                            case ebm::CastType::SMALL_INT_TO_LARGE_INT:
                            case ebm::CastType::INT_TO_USIZE:
                            case ebm::CastType::ENUM_TO_INT:
                            case ebm::CastType::INT_TO_ENUM:
                            case ebm::CastType::OTHER:
                                ref = desc->source_expr;
                                continue;
                            default:
                                return;
                        }
                    }
                    default:
                        return;
                }
            }
        }
    };
}  // namespace ebm2ts
