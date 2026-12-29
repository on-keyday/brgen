/*license*/
#include <format>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "../convert/helper.hpp"
#include "../converter.hpp"
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"
#include "transform.hpp"

// Byte IO forms that cannot be generated, next to bit stream variants (ADR 0046).
//
// An integer whose bits do not fill a byte aligned group has no byte IO form, and the
// backends refuse to generate it. With --very-slow-bit-ops the bit stream variant of the
// same function can express it, so the byte IO form reports an error at run time instead
// of keeping the whole module from being generated.

namespace ebmgen {

    namespace {
        // The first bit sized IO below `root` that has no byte IO form, or nil. Follows only
        // what the backends render: the lowered statement of an IO, and among alternative
        // lowerings the bit field one. Other alternatives may keep a bit sized IO that is
        // never rendered.
        expected<ebm::StatementRef> find_unsupported_byte_io(TransformContext& tctx, ebm::StatementRef root) {
            auto& ctx = tctx.context();
            std::unordered_set<std::uint64_t> visited;
            std::vector<ebm::StatementRef> stack{root};
            while (!stack.empty()) {
                auto ref = stack.back();
                stack.pop_back();
                if (is_nil(ref) || !visited.insert(get_id(ref)).second) {
                    continue;
                }
                auto* stmt = ctx.repository().get_statement(ref);
                if (!stmt) {
                    continue;
                }
                switch (stmt->body.kind) {
                    case ebm::StatementKind::READ_DATA:
                    case ebm::StatementKind::WRITE_DATA: {
                        auto* io = stmt->body.kind == ebm::StatementKind::READ_DATA ? stmt->body.read_data() : stmt->body.write_data();
                        if (auto low = io->lowered_statement()) {
                            stack.push_back(low->io_statement.id);
                        }
                        else if (auto bits = io->size.size(); bits && io->size.unit == ebm::SizeUnit::BIT_FIXED && bits->value() % 8 != 0) {
                            return ref;
                        }
                        continue;
                    }
                    case ebm::StatementKind::LOWERED_IO_STATEMENTS: {
                        auto* lows = stmt->body.lowered_io_statements();
                        bool found = false;
                        for (auto& low : lows->container) {
                            if (low.lowering_type == ebm::LoweringIOType::BIT_FIELD_TO_BIT_SHIFT) {
                                stack.push_back(low.io_statement.id);
                                found = true;
                            }
                        }
                        if (!found) {
                            for (auto& low : lows->container) {
                                stack.push_back(low.io_statement.id);
                            }
                        }
                        continue;
                    }
                    case ebm::StatementKind::STRUCT_DECL:
                    case ebm::StatementKind::FIELD_DECL:
                    case ebm::StatementKind::PROPERTY_DECL:
                    case ebm::StatementKind::FUNCTION_DECL:
                        continue;
                    default:
                        break;
                }
                stmt->body.visit([&](auto&& visitor, const char*, auto&& val) -> void {
                    using T = std::decay_t<decltype(val)>;
                    if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                        stack.push_back(val);
                    }
                    else VISITOR_RECURSE_CONTAINER(visitor, "", val)
                    else VISITOR_RECURSE(visitor, "", val)
                });
            }
            return ebm::StatementRef{};
        }

        struct Unsupported {
            const char* side;  // "encode" or "decode"
            const char* verb;
            std::uint64_t bits;
        };
    }  // namespace

    expected<void> replace_unsupported_byte_io(TransformContext& tctx) {
        auto& ctx = tctx.context();
        struct Target {
            ebm::StatementRef func;
            std::uint64_t format;
            bool is_encode;
        };
        std::vector<std::pair<Target, ebm::StatementRef>> targets;
        for (auto& s : tctx.statement_repository().get_all()) {
            auto func = s.body.func_decl();
            if (!func || func->attribute.is_very_slow()) {
                continue;
            }
            if (func->kind != ebm::FunctionKind::ENCODE && func->kind != ebm::FunctionKind::DECODE) {
                continue;
            }
            // a wrapper only calls its impl, whose error it passes on
            if (func->attribute.is_wrapper()) {
                continue;
            }
            targets.push_back({{s.id, get_id(func->parent_format), func->kind == ebm::FunctionKind::ENCODE}, func->body});
        }
        // Per format: encode and decode are replaced together, so that no format is left
        // with one working half.
        std::unordered_map<std::uint64_t, Unsupported> unsupported;
        for (auto& [target, body] : targets) {
            MAYBE(found, find_unsupported_byte_io(tctx, body));
            if (is_nil(found)) {
                continue;
            }
            MAYBE(stmt, tctx.statement_repository().get(found));
            const bool writes = stmt.body.kind == ebm::StatementKind::WRITE_DATA;
            auto* io = writes ? stmt.body.write_data() : stmt.body.read_data();
            unsupported.emplace(target.format, Unsupported{target.is_encode ? "encode" : "decode", writes ? "writes" : "reads", io->size.size()->value()});
        }
        for (auto& [target, body] : targets) {
            auto it = unsupported.find(target.format);
            if (it == unsupported.end()) {
                continue;
            }
            auto& reason = it->second;
            EBMA_ADD_STRING(message, std::format("byte aligned {} is not supported ({} {} {} bit(s) off a byte boundary); use the *_bit_stream variant",
                                                 target.is_encode ? "encode" : "decode", reason.side, reason.verb, reason.bits));
            // no field: the whole function is replaced, so the path is that of the function
            EBM_ERROR_REPORT(report, message, {}, ebm::ErrorKind::UNSUPPORTED, target.func);
            ebm::Block block;
            append(block, report);
            EBM_BLOCK(new_body, std::move(block));
            ctx.repository().get_statement(target.func)->body.func_decl()->body = new_body;
        }
        return {};
    }

}  // namespace ebmgen
