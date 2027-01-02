/*license*/
#include "transform.hpp"
#include "../common.hpp"
#include "control_flow_graph.hpp"
#include "ebmgen/common.hpp"
#include "ebmgen/converter.hpp"
#include <testutil/timer.h>

namespace ebmgen {

    // input.remain and input.get written in a format are converted for encoding too, and
    // there they refer to the decoder's input, which the encoder does not have. What they
    // mean while encoding is not decided, so refuse them when an encode function still
    // reaches one after the transforms.
    expected<void> refuse_decoder_input_in_encoder(TransformContext& tctx) {
        std::unordered_set<std::uint64_t> decoder_inputs;
        std::vector<std::pair<ebm::StatementRef, ebm::StatementRef>> encoders;  // function, parent format
        for (auto& stmt : tctx.statement_repository().get_all()) {
            auto fn = stmt.body.func_decl();
            if (!fn) {
                continue;
            }
            if (fn->kind == ebm::FunctionKind::DECODE) {
                for (auto& param : fn->params.container) {
                    decoder_inputs.insert(get_id(param));
                }
            }
            else if (fn->kind == ebm::FunctionKind::ENCODE) {
                encoders.emplace_back(stmt.id, fn->parent_format.id);
            }
        }
        for (auto& [func, format] : encoders) {
            std::unordered_set<std::uint64_t> seen;
            std::optional<std::string_view> found;
            auto check_io = [&](ebm::StatementRef io_ref, std::string_view what) {
                if (!found && decoder_inputs.contains(get_id(io_ref))) {
                    found = what;
                }
            };
            std::function<void(ebm::StatementRef)> walk_stmt;
            std::function<void(ebm::ExpressionRef)> walk_expr;
            auto walk_refs = [&](auto& body) {
                body.visit([&](auto&& visitor, std::string_view name, auto&& value) -> void {
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, ebm::WeakStatementRef>) {
                        // declarations referred to, not code of this function
                    }
                    else if constexpr (std::is_same_v<T, ebm::StatementRef>) {
                        walk_stmt(value);
                    }
                    else if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                        walk_expr(value);
                    }
                    else {
                        VISITOR_RECURSE(visitor, name, value)
                        else VISITOR_RECURSE_ARRAY(visitor, name, value)
                    }
                });
            };
            walk_stmt = [&](ebm::StatementRef ref) {
                if (is_nil(ref) || !seen.insert(get_id(ref)).second) {
                    return;
                }
                auto stmt = tctx.statement_repository().get(ref);
                if (!stmt) {
                    return;
                }
                if (stmt->body.kind == ebm::StatementKind::FUNCTION_DECL && get_id(ref) != get_id(func)) {
                    return;
                }
                if (auto read = stmt->body.read_data()) {
                    check_io(read->io_ref, "input.get");
                }
                auto body = stmt->body;  // copy: walking may not add, but keep the reference stable
                walk_refs(body);
            };
            walk_expr = [&](ebm::ExpressionRef ref) {
                if (is_nil(ref) || !seen.insert(get_id(ref)).second) {
                    return;
                }
                auto expr = tctx.expression_repository().get(ref);
                if (!expr) {
                    return;
                }
                if (expr->body.kind == ebm::ExpressionKind::GET_REMAINING_BYTES) {
                    if (auto io = expr->body.io_ref()) {
                        check_io(*io, "input.remain");
                    }
                }
                auto body = expr->body;
                walk_refs(body);
            };
            walk_stmt(func);
            if (found) {
                std::string format_name = "(unknown)";
                if (auto fmt = tctx.statement_repository().get(format)) {
                    if (auto decl = fmt->body.struct_decl()) {
                        if (auto id = tctx.identifier_repository().get(decl->name)) {
                            format_name = id->body.data;
                        }
                    }
                }
                return unexpect_error("{} in format {} is not supported while encoding: it reads the decoder's input, which the encoder does not have", *found, format_name);
            }
        }
        return {};
    }

    expected<void> transform(TransformContext& ctx, bool debug, std::function<void(const char*)> timer, bool very_slow_bit_ops, bool encode_without_checks) {
        MAYBE_VOID(format_casts, check_format_casts(ctx));
        // before the transforms that copy the flag to the functions they make
        MAYBE_VOID(mutable_functions, propagate_mutable(ctx));
        MAYBE_VOID(flatten_io_expression, flatten_io_expression(ctx));
        if (timer) {
            timer("flatten io expression");
        }
        // internal CFG used optimization
        {
            CFGContext cfg_ctx{ctx};
            MAYBE(cfg, analyze_control_flow_graph(cfg_ctx.stack, {&ctx.context().repository(), &ctx.statement_repository().get_all()}));
            if (timer) {
                timer("initial cfg");
            }
            MAYBE_VOID(bit_io_read, lowered_dynamic_bit_io(cfg_ctx, cfg, false, very_slow_bit_ops));
            if (timer) {
                timer("bit io read");
            }
            MAYBE_VOID(bit_io_write, lowered_dynamic_bit_io(cfg_ctx, cfg, true, very_slow_bit_ops));
            if (timer) {
                timer("bit io write");
            }
        }
        MAYBE_VOID(merge_bit_field, merge_bit_field(ctx));
        if (timer) {
            timer("merge bit field");
        }
        MAYBE_VOID(vio_read, vectorized_io(ctx, false));
        if (timer) {
            timer("vectorized io read");
        }
        MAYBE_VOID(vio_write, vectorized_io(ctx, true));
        if (timer) {
            timer("vectorized io write");
        }
        MAYBE_VOID(prop_setter_getter, derive_property_setter_getter(ctx));
        if (timer) {
            timer("derive property setter/getter");
        }
        MAYBE_VOID(add_cast, add_cast_func(ctx));
        if (timer) {
            timer("add cast function");
        }
        MAYBE_VOID(array_setter, derive_array_setter(ctx));
        if (timer) {
            timer("derive array setter");
        }
        MAYBE_VOID(encode_decode_wrapper, derive_encode_decode_wrapper(ctx));
        if (timer) {
            timer("derive encode/decode wrapper");
        }
        MAYBE_VOID(propagate_io, propagate_io_input_desc(ctx, timer));
        if (timer) {
            timer("propagate io input desc");
        }
        MAYBE_VOID(runtime_state, lower_runtime_state(ctx));
        if (timer) {
            timer("lower runtime state");
        }
        if (encode_without_checks) {
            MAYBE_VOID(without_checks, derive_encode_without_checks(ctx));
            if (timer) {
                timer("derive encode without checks");
            }
        }
        if (very_slow_bit_ops) {
            MAYBE_VOID(very_slow, derive_very_slow_bit_ops(ctx));
            if (timer) {
                timer("derive very slow bit ops");
            }
            MAYBE_VOID(unsupported, replace_unsupported_byte_io(ctx));
            if (timer) {
                timer("replace unsupported byte io");
            }
        }
        if (!debug) {
            MAYBE_VOID(remove_unused, remove_unused_object(ctx, timer));
        }
        ctx.recalculate_id_index_map();
        MAYBE_VOID(decoder_input, refuse_decoder_input_in_encoder(ctx));
        return {};
    }
}  // namespace ebmgen
