/*license*/
#pragma once
#include "../converter.hpp"
#include "control_flow_graph.hpp"
#include "ebmgen/common.hpp"

namespace ebmgen {

    expected<void> transform(TransformContext& ctx, bool debug, std::function<void(const char*)> timer, bool very_slow_bit_ops = false, bool encode_without_checks = false);

    ebm::Block* get_block(ebm::StatementBody& body);
    expected<void> vectorized_io(TransformContext& tctx, bool write);
    expected<void> remove_unused_object(TransformContext& ctx, std::function<void(const char*)> timer);
    expected<void> lowered_dynamic_bit_io(CFGContext& tctx, const CFGList& cfg, bool write, bool very_slow_bit_ops);
    expected<void> merge_bit_field(TransformContext& tctx);
    expected<void> derive_property_setter_getter(TransformContext& tctx);
    // Gives a setter the parameters of the states that its body reads.
    expected<void> add_state_params_of_setter(TransformContext& tctx, ebm::StatementRef setter);
    expected<void> flatten_io_expression(TransformContext& tctx);
    expected<void> check_format_casts(TransformContext& tctx);
    expected<void> add_cast_func(TransformContext& tctx);
    expected<void> propagate_mutable(TransformContext& tctx);
    expected<void> derive_array_setter(TransformContext& tctx);
    expected<void> derive_encode_decode_wrapper(TransformContext& tctx);
    expected<void> propagate_io_input_desc(TransformContext& tctx, std::function<void(const char*)> timer);
    expected<void> lower_runtime_state(TransformContext& tctx);
    expected<void> derive_very_slow_bit_ops(TransformContext& tctx);
    expected<void> derive_encode_without_checks(TransformContext& tctx);
    expected<void> replace_unsupported_byte_io(TransformContext& tctx);
}  // namespace ebmgen
