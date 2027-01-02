/*license*/
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "ebm/extended_binary_module.hpp"
#include "../access.hpp"
#include "../converter.hpp"
#include "../visitor/visitor.hpp"
#include "ebmgen/converter.hpp"
#include "ebmgen/mapping.hpp"
#include "to_mapping_table.hpp"
#include "ebmcodegen/stub/make_visitor.hpp"
#include "../convert/helper.hpp"
#include "transform.hpp"

namespace ebmgen {

    // ADR 0039: bundle runtime-only state (stream offset, bit offset) into a
    // compiler-managed companion struct (`RuntimeState`) and thread it only
    // through the encode/decode functions that actually need it.
    //
    // This pass runs after propagate_io_input_desc, so the IOInputDesc flags
    // (has_absolute_offset / has_bit_offset) on coder input types are already
    // fixpoint-propagated across the whole io type graph. What this pass does:
    //   1. gate: collect ENCODE/DECODE functions whose io param type requires offset
    //   2. synthesize the RuntimeState struct (offset, optionally bit_offset)
    //   3. append an is_runtime_state parameter to each gated function
    //   4. create public wrappers for gated functions lacking one (signature keep)
    //   5. patch call sites: pass the companion down (INOUT), wrappers seed a local
    //   6. lower GET_STREAM_OFFSET: lowered_expr = MEMBER_ACCESS(runtime_state, offset|bit_offset)
    //   7. `input = data` (ADR 0070): the bytes of another field are an input of their own. The
    //      position starts at 0 in them, and is the one from before again after them. If the decode
    //      in them reads a subrange with an offset, it gets a RuntimeState of its own, like the one
    //      that a public decode makes: the offset counts from the first of those bytes (ADR 0088)
    //
    // If some subrange has an offset (ADR 0061), the struct also has `whole_input`: the input from
    // where the public decode was called. The wrapper sets it, and the generators read the
    // subrange from it.
    //
    // The offset *increment* (`+= size`) is intentionally NOT inserted here; per
    // ADR 0008 it stays in each backend's READ_DATA/WRITE_DATA visitors because
    // the actual stream advance timing depends on the backend's IO strategy.

    namespace {
        struct RuntimeStateGate {
            bool absolute = false;
            bool bit = false;

            bool gated() const {
                return absolute || bit;
            }
        };

        expected<RuntimeStateGate> gate_of_function(TransformContext& tctx, const ebm::FunctionDecl& func) {
            RuntimeStateGate gate;
            for (auto& param_ref : func.params.container) {
                if (auto desc = access_field<"param_decl.param_type.io_input_desc">(tctx.context().repository(), param_ref)) {
                    gate.absolute = gate.absolute || desc->has_absolute_offset();
                    gate.bit = gate.bit || desc->has_bit_offset();
                }
            }
            return gate;
        }
    }  // namespace

    expected<void> lower_runtime_state(TransformContext& tctx) {
        auto& ctx = tctx.context();

        // --- 1. collect gated encode/decode functions (wrappers excluded) ---
        std::vector<ebm::StatementRef> targets;
        RuntimeStateGate global_gate;
        {
            auto& all_stmts = tctx.statement_repository().get_all();
            size_t max_index = all_stmts.size();
            for (size_t i = 0; i < max_index; i++) {
                auto* func = all_stmts[i].body.func_decl();
                if (!func) {
                    continue;
                }
                if (func->kind != ebm::FunctionKind::ENCODE && func->kind != ebm::FunctionKind::DECODE) {
                    continue;
                }
                if (func->attribute.is_wrapper()) {
                    continue;
                }
                MAYBE(gate, gate_of_function(tctx, *func));
                if (!gate.gated()) {
                    continue;
                }
                global_gate.absolute = global_gate.absolute || gate.absolute;
                global_gate.bit = global_gate.bit || gate.bit;
                targets.push_back(all_stmts[i].id);
            }
        }
        if (targets.empty()) {
            return {};
        }

        // --- 1.5. a subrange with an offset needs the whole input (ADR 0061) ---
        ebm::TypeRef whole_input_type;
        for (auto& stmt : tctx.statement_repository().get_all()) {
            auto* range = stmt.body.sub_byte_range();
            if (range && range->range_type == ebm::SubByteRangeType::seek_bytes && range->stream_type == ebm::StreamType::INPUT) {
                MAYBE(io_type, access_field<"var_decl.var_type">(ctx.repository(), range->io_ref));
                whole_input_type = io_type;
                break;
            }
        }

        // --- 2. synthesize the RuntimeState struct ---
        EBMU_COUNTER_TYPE(counter_type);
        MAYBE(struct_id, ctx.repository().new_statement_id());
        ebm::StatementRef offset_field_ref;
        ebm::StatementRef bit_offset_field_ref;
        ebm::StatementRef whole_input_field_ref;
        {
            ebm::StructDecl runtime_state_decl;
            EBMA_ADD_IDENTIFIER(struct_name, std::string("RuntimeState"));
            runtime_state_decl.name = struct_name;
            auto make_field = [&](const char* name, ebm::TypeRef type) -> expected<ebm::StatementRef> {
                EBMA_ADD_IDENTIFIER(field_name, std::string(name));
                ebm::FieldDecl field;
                field.name = field_name;
                field.field_type = type;
                field.parent_struct = to_weak(struct_id);
                ebm::StatementBody field_body;
                field_body.kind = ebm::StatementKind::FIELD_DECL;
                field_body.field_decl(std::move(field));
                EBMA_ADD_STATEMENT(field_ref, std::move(field_body));
                return field_ref;
            };
            // byte offset is the base runtime state; bit_offset joins only when some
            // io in the module actually observes bit positions
            MAYBE(offset_ref, make_field("offset", counter_type));
            offset_field_ref = offset_ref;
            append(runtime_state_decl.fields, offset_field_ref);
            if (global_gate.bit) {
                MAYBE(bit_ref, make_field("bit_offset", counter_type));
                bit_offset_field_ref = bit_ref;
                append(runtime_state_decl.fields, bit_offset_field_ref);
            }
            if (!is_nil(whole_input_type)) {
                MAYBE(whole_ref, make_field("whole_input", whole_input_type));
                whole_input_field_ref = whole_ref;
                append(runtime_state_decl.fields, whole_input_field_ref);
            }
            ebm::StatementBody struct_body;
            struct_body.kind = ebm::StatementKind::STRUCT_DECL;
            struct_body.struct_decl(std::move(runtime_state_decl));
            EBMA_ADD_STATEMENT(struct_stmt, struct_id, std::move(struct_body));
            // attach to the program so backends emit the struct definition
            bool attached = false;
            for (auto& s : tctx.statement_repository().get_all()) {
                if (s.body.kind == ebm::StatementKind::PROGRAM_DECL) {
                    if (auto* block = s.body.block()) {
                        append(*block, struct_stmt);
                        attached = true;
                        break;
                    }
                }
            }
            if (!attached) {
                return unexpect_error("lower_runtime_state: PROGRAM_DECL not found; cannot place RuntimeState struct");
            }
        }
        ebm::TypeRef runtime_state_type;
        {
            ebm::TypeBody struct_type_body;
            struct_type_body.kind = ebm::TypeKind::STRUCT;
            struct_type_body.id(to_weak(struct_id));
            EBMA_ADD_TYPE(type_ref, std::move(struct_type_body));
            runtime_state_type = type_ref;
        }
        {
            auto& info = tctx.runtime_state_info();
            info.struct_id = struct_id;
            info.type = runtime_state_type;
            info.offset_field = offset_field_ref;
            info.bit_offset_field = bit_offset_field_ref;
        }

        // --- 3. append the companion parameter to each gated function ---
        std::unordered_map<std::uint64_t, ebm::StatementRef> fn_to_param;  // gated fn id -> param stmt
        for (auto& target : targets) {
            EBMA_ADD_IDENTIFIER(param_name, std::string("runtime_state"));
            auto param_body = make_parameter_decl(param_name, runtime_state_type, false, target);
            {
                auto* param_decl = param_body.param_decl();
                if (!param_decl) {
                    return unexpect_error("lower_runtime_state: make_parameter_decl returned non-parameter body");
                }
                param_decl->is_runtime_state(true);
                // backends increment offsets through the companion, so it is INOUT
                param_decl->is_mutated(true);
            }
            EBMA_ADD_STATEMENT(param_ref, std::move(param_body));
            MAYBE(func, access_field<"func_decl">(ctx.repository(), target));
            append(func.params, param_ref);
            fn_to_param[get_id(target)] = param_ref;
        }

        // --- 4. create wrappers for gated functions that lack one, so public
        //        signatures stay unchanged (mirrors derive_encode_decode_wrapper) ---
        for (auto& target : targets) {
            MAYBE(func, access_field<"func_decl">(ctx.repository(), target));
            if (func.attribute.has_wrapper()) {
                continue;  // existing (state-variable) wrapper is patched in step 5
            }
            bool is_encode = func.kind == ebm::FunctionKind::ENCODE;
            MAYBE(encdec, ctx.state().get_format_encode_decode(from_weak(func.parent_format)));

            auto orig_name = func.name;
            auto return_type = func.return_type;
            auto parent_format = func.parent_format;
            auto kind = func.kind;
            auto is_mutable = func.attribute.is_mutable();
            auto impl_expr = is_encode ? encdec.encode : encdec.decode;
            auto impl_type = is_encode ? encdec.encode_type : encdec.decode_type;
            auto stream_input = is_encode ? encdec.encoder_input : encdec.decoder_input;
            auto stream_param = is_encode ? encdec.encoder_input_def : encdec.decoder_input_def;

            MAYBE(orig_ident, tctx.identifier_repository().get(orig_name));
            auto impl_name_str = orig_ident.body.data + "_impl";
            MAYBE(impl_name_id, ctx.repository().add_identifier(impl_name_str));
            ctx.repository().get_statement(target)->body.func_decl()->name = impl_name_id;

            MAYBE(wrapper_id, ctx.repository().new_statement_id());

            ebm::Block wrapper_body_block;

            ebm::TypeBody struct_type_body;
            struct_type_body.kind = ebm::TypeKind::STRUCT;
            struct_type_body.id(parent_format);
            EBMA_ADD_TYPE(struct_type_ref, std::move(struct_type_body));
            EBM_SELF(self_expr, struct_type_ref);
            EBM_MEMBER_ACCESS(callee_expr, impl_type, self_expr, impl_expr);

            // the runtime_state argument itself is appended by the generic
            // call-site patching below (step 5), same as pre-existing wrappers
            ebm::CallDesc call_desc;
            call_desc.callee = callee_expr;
            MAYBE(stream_expr_body, ctx.repository().get_expression(stream_input));
            EBM_AS_ARG(stream_arg, stream_expr_body.body.type, stream_input);
            append(call_desc.arguments, stream_arg);

            EBM_CALL(call_expr, return_type, std::move(call_desc));
            EBM_RETURN(ret_stmt, call_expr, wrapper_id);
            append(wrapper_body_block, ret_stmt);
            EBM_BLOCK(body_ref, std::move(wrapper_body_block));

            ebm::FunctionDecl wrapper_func;
            wrapper_func.name = orig_name;
            wrapper_func.return_type = return_type;
            wrapper_func.kind = kind;
            wrapper_func.parent_format = parent_format;
            wrapper_func.attribute.is_mutable(is_mutable);
            wrapper_func.attribute.is_wrapper(true);
            append(wrapper_func.params, stream_param);
            wrapper_func.body = body_ref;

            ebm::StatementBody wrapper_stmt_body;
            wrapper_stmt_body.kind = ebm::StatementKind::FUNCTION_DECL;
            wrapper_stmt_body.func_decl(std::move(wrapper_func));
            EBMA_ADD_STATEMENT(wrapper_stmt, wrapper_id, std::move(wrapper_stmt_body));

            MAYBE(impl_func, access_field<"func_decl">(ctx.repository(), target));
            impl_func.attribute.has_wrapper(true);
            impl_func.wrapper_function(wrapper_stmt);
        }

        // --- 5+6. collect patch sites (calls into gated fns, GET_STREAM_OFFSET) ---
        struct CallPatch {
            ebm::ExpressionRef call;
            ebm::StatementRef callee_fn;
            ebm::StatementRef enclosing_fn;
            bool at_offset = false;  // in a subrange with an offset
            ebm::StatementRef own_input;  // the innermost `input = data` around it, or nil
        };
        struct OffsetPatch {
            ebm::ExpressionRef expr;
            ebm::SizeUnit unit;
            ebm::StatementRef enclosing_fn;
        };
        std::vector<CallPatch> call_patches;
        std::vector<OffsetPatch> offset_patches;
        struct OwnInputPatch {
            ebm::StatementRef range;
            ebm::StatementRef enclosing_fn;
        };
        std::vector<OwnInputPatch> own_input_patches;
        std::unordered_map<std::uint64_t, std::uint64_t> seen_exprs;  // expr id -> enclosing fn id

        visitor::BaseVisitor visitor{to_mapping_table(tctx)};
        visitor.module_.build_maps(mapping::BuildMapOption::NONE);
        visitor::InitialContext ictx{.visitor = visitor};
        ebm::StatementRef current_fn;
        size_t offset_depth = 0;
        ebm::StatementRef own_input;
        std::unordered_set<std::uint64_t> reads_at_offset;  // functions with a subrange with an offset, or that call one
        // The accessors of the fields in a branch evaluate its condition again after the decode, and
        // they have no position of the input.
        auto refuse_position_in_accessor = [&](ebm::ExpressionRef expr, ebm::StatementRef other_fn) -> expected<void> {
            MAYBE(body, ctx.repository().get_expression(expr));
            if (body.body.kind != ebm::ExpressionKind::GET_STREAM_OFFSET) {
                return {};
            }
            for (auto fn : {current_fn, other_fn}) {
                MAYBE(func, access_field<"func_decl">(ctx.repository(), fn));
                if (func.kind != ebm::FunctionKind::PROPERTY_GETTER && func.kind != ebm::FunctionKind::PROPERTY_SETTER) {
                    continue;
                }
                std::string at;
                for (auto& loc : tctx.debug_locations()) {
                    if (get_id(loc.ident) == get_id(expr)) {
                        at = std::format("{}:{}: ", ctx.state().get_source_file(loc.file_id.value()), loc.line.value());
                        break;
                    }
                }
                const auto unit = body.body.unit();
                return unexpect_error("{}{} in the condition of a branch that has fields is not supported: the condition also tells which fields exist after the decode, when there is no position; use the value of a field instead",
                                      at, unit && *unit == ebm::SizeUnit::BIT_FIXED ? "input.bit_offset" : "input.offset");
            }
            return {};
        };
        auto note_seen = [&](ebm::ExpressionRef expr) -> expected<bool> {
            auto [it, inserted] = seen_exprs.try_emplace(get_id(expr), get_id(current_fn));
            if (!inserted && it->second != get_id(current_fn)) {
                MAYBE_VOID(not_a_position, refuse_position_in_accessor(expr, ebm::StatementRef{*varint(it->second)}));
                // expressions live in a central table; the lowering below binds an
                // expression to the enclosing function's companion param, so a
                // shared expression across functions would be ambiguous
                return unexpect_error("lower_runtime_state: expression {} is shared across functions {} and {}", get_id(expr), it->second, get_id(current_fn));
            }
            return inserted;
        };
        auto collector =
            ebmcodegen::util::make_visitor<void>(visitor)
                .name("RuntimeStateCollector")
                .not_context("Type")
                .not_before_or_after()
                .on([&](auto&& self, visitor::Context_Expression_CALL& vctx) -> expected<void> {
                    if (auto callee_ref = vctx.get_field<"member.body.id">(vctx.call_desc.callee)) {
                        auto callee_fn = from_weak(*callee_ref);
                        if (fn_to_param.contains(get_id(callee_fn))) {
                            MAYBE(fresh, note_seen(vctx.item_id));
                            if (fresh) {
                                call_patches.push_back({vctx.item_id, callee_fn, current_fn, offset_depth != 0, own_input});
                            }
                        }
                    }
                    return traverse_children<void>(self, vctx);
                })
                .on([&](auto&& self, visitor::Context_Expression_GET_STREAM_OFFSET& vctx) -> expected<void> {
                    MAYBE(fresh, note_seen(vctx.item_id));
                    if (fresh) {
                        offset_patches.push_back({vctx.item_id, vctx.unit, current_fn});
                    }
                    return traverse_children<void>(self, vctx);
                })
                .on([&](auto&& self, visitor::Context_Statement_SUB_BYTE_RANGE& vctx) -> expected<void> {
                    if (vctx.sub_byte_range.range_type == ebm::SubByteRangeType::expression && fn_to_param.contains(get_id(current_fn))) {
                        own_input_patches.push_back({vctx.item_id, current_fn});
                    }
                    const bool at_offset = vctx.sub_byte_range.range_type == ebm::SubByteRangeType::seek_bytes;
                    if (at_offset && vctx.sub_byte_range.stream_type == ebm::StreamType::INPUT) {
                        reads_at_offset.insert(get_id(current_fn));
                    }
                    const auto outer_input = own_input;
                    if (vctx.sub_byte_range.range_type == ebm::SubByteRangeType::expression) {
                        own_input = vctx.item_id;
                    }
                    offset_depth += at_offset;
                    auto result = traverse_children<void>(self, vctx);
                    offset_depth -= at_offset;
                    own_input = outer_input;
                    return result;
                })
                // lowered paths hold LoweredStatementRef, which generic traversal
                // does not follow; visit them explicitly because backends emit them
                .on([&](auto&& self, visitor::Context_Statement_READ_DATA& vctx) -> expected<void> {
                    if (auto* lowered = vctx.read_data.lowered_statement()) {
                        MAYBE_VOID(visited, vctx.visit<void>(self, lowered->io_statement.id));
                    }
                    return traverse_children<void>(self, vctx);
                })
                .on([&](auto&& self, visitor::Context_Statement_WRITE_DATA& vctx) -> expected<void> {
                    if (auto* lowered = vctx.write_data.lowered_statement()) {
                        MAYBE_VOID(visited, vctx.visit<void>(self, lowered->io_statement.id));
                    }
                    return traverse_children<void>(self, vctx);
                })
                .on([&](auto&& self, visitor::Context_Statement_LOWERED_IO_STATEMENTS& vctx) -> expected<void> {
                    for (auto& lowered : vctx.lowered_io_statements.container) {
                        MAYBE_VOID(visited, vctx.visit<void>(self, lowered.io_statement.id));
                    }
                    return traverse_children<void>(self, vctx);
                })
                .on_default_traverse_children()
                .build();
        {
            auto& all_stmts = tctx.statement_repository().get_all();
            size_t max_index = all_stmts.size();
            for (size_t i = 0; i < max_index; i++) {
                auto* func = all_stmts[i].body.func_decl();
                if (!func) {
                    continue;
                }
                current_fn = all_stmts[i].id;
                MAYBE_VOID(visited, ictx.visit(collector, func->body));
            }
        }

        // A format that contains itself ends with the input, because each level reads some of it.
        // With an offset it can read the same bytes again and never ends (ADR 0061).
        {
            std::unordered_map<std::uint64_t, std::vector<ebm::StatementRef>> callees;
            for (auto& patch : call_patches) {
                callees[get_id(patch.enclosing_fn)].push_back(patch.callee_fn);
            }
            for (auto& patch : call_patches) {
                if (!patch.at_offset) {
                    continue;
                }
                std::vector<ebm::StatementRef> pending{patch.callee_fn};
                std::unordered_set<std::uint64_t> reached;
                while (!pending.empty()) {
                    auto fn = pending.back();
                    pending.pop_back();
                    if (get_id(fn) == get_id(patch.enclosing_fn)) {
                        MAYBE(func, access_field<"func_decl">(ctx.repository(), fn));
                        MAYBE(format, access_field<"struct_decl">(ctx.repository(), from_weak(func.parent_format)));
                        MAYBE(name, tctx.identifier_repository().get(format.name));
                        return unexpect_error("format {} contains itself through a subrange with an offset (`input.subrange(length, offset)`): it could read the same bytes again and never end, which is not supported",
                                              name.body.data);
                    }
                    if (!reached.insert(get_id(fn)).second) {
                        continue;
                    }
                    for (auto& next : callees[get_id(fn)]) {
                        pending.push_back(next);
                    }
                }
            }
        }

        // resolve the companion expression usable inside a function:
        // gated impl -> its own parameter; wrapper -> a zero-value local seeded
        // at block head (offset starts at 0 for a top-level stream)
        std::unordered_map<std::uint64_t, ebm::ExpressionRef> local_companion;  // wrapper fn id -> local var expr
        auto companion_expr_of = [&](ebm::StatementRef fn) -> expected<ebm::ExpressionRef> {
            if (auto it = fn_to_param.find(get_id(fn)); it != fn_to_param.end()) {
                EBM_IDENTIFIER(param_expr, it->second, runtime_state_type);
                return param_expr;
            }
            if (auto it = local_companion.find(get_id(fn)); it != local_companion.end()) {
                return it->second;
            }
            MAYBE(func, access_field<"func_decl">(ctx.repository(), fn));
            if (!func.attribute.is_wrapper()) {
                return unexpect_error("lower_runtime_state: function {} needs a RuntimeState companion but is neither gated nor a wrapper", get_id(fn));
            }
            auto body_ref = func.body;
            EBMA_ADD_IDENTIFIER(local_name, std::string("runtime_state"));
            EBM_DEFAULT_VALUE(init_expr, runtime_state_type);
            EBM_DEFINE_VARIABLE(local_var, local_name, runtime_state_type, init_expr, ebm::VariableDeclKind::MUTABLE, false);
            MAYBE(block, access_field<"block">(ctx.repository(), body_ref));
            block.container.insert(block.container.begin(), local_var_def);
            if (!is_nil(whole_input_field_ref) && func.kind == ebm::FunctionKind::DECODE) {
                if (func.params.container.empty()) {
                    return unexpect_error("lower_runtime_state: decode function {} has no input", get_id(fn));
                }
                auto input_ref = func.params.container[0];
                MAYBE(input_type, access_field<"param_decl.param_type">(ctx.repository(), input_ref));
                EBM_IDENTIFIER(input_expr, input_ref, input_type);
                EBM_IDENTIFIER(field_expr, whole_input_field_ref, whole_input_type);
                EBM_MEMBER_ACCESS(whole_input, whole_input_type, local_var, field_expr);
                EBM_ASSIGNMENT(set_whole_input, whole_input, input_expr);
                block.container.insert(block.container.begin() + 1, set_whole_input);
            }
            MAYBE(new_len, varint(block.container.size()));
            block.len = new_len;
            local_companion[get_id(fn)] = local_var;
            return local_var;
        };

        for (bool changed = true; changed;) {
            changed = false;
            for (auto& patch : call_patches) {
                if (reads_at_offset.contains(get_id(patch.callee_fn)) && reads_at_offset.insert(get_id(patch.enclosing_fn)).second) {
                    changed = true;
                }
            }
        }
        // The RuntimeState of a decode from the bytes of another field: its input is those bytes,
        // and its position starts at 0. It is made in the range, in front of the read.
        std::unordered_map<std::uint64_t, ebm::ExpressionRef> own_input_companion;  // range id -> local var expr
        auto companion_of_own_input = [&](ebm::StatementRef range_ref) -> expected<ebm::ExpressionRef> {
            if (auto it = own_input_companion.find(get_id(range_ref)); it != own_input_companion.end()) {
                return it->second;
            }
            MAYBE(range, access_field<"sub_byte_range">(ctx.repository(), range_ref));
            const auto io_ref = range.io_ref;
            const auto io_statement = range.io_statement;
            EBMA_ADD_IDENTIFIER(local_name, std::string("data_state"));
            EBM_DEFAULT_VALUE(init_expr, runtime_state_type);
            EBM_DEFINE_VARIABLE(local_var, local_name, runtime_state_type, init_expr, ebm::VariableDeclKind::MUTABLE, false);
            EBM_IDENTIFIER(input_expr, io_ref, whole_input_type);
            EBM_IDENTIFIER(field_expr, whole_input_field_ref, whole_input_type);
            EBM_MEMBER_ACCESS(whole_input, whole_input_type, local_var, field_expr);
            EBM_ASSIGNMENT(set_whole_input, whole_input, input_expr);
            // the range holds the read and the check that nothing is left, in this order
            MAYBE(block, access_field<"block">(ctx.repository(), io_statement));
            if (block.container.empty()) {
                return unexpect_error("lower_runtime_state: the range {} of `input = <bytes>` reads nothing", get_id(range_ref));
            }
            const auto read = block.container[0];
            ebm::Block own;
            append(own, local_var_def);
            append(own, set_whole_input);
            append(own, read);
            EBM_BLOCK(own_ref, std::move(own));
            MAYBE(block_again, access_field<"block">(ctx.repository(), io_statement));
            block_again.container[0] = own_ref;
            own_input_companion[get_id(range_ref)] = local_var;
            return local_var;
        };

        // --- 5. thread the companion through call sites ---
        for (auto& patch : call_patches) {
            if (!is_nil(patch.own_input) && reads_at_offset.contains(get_id(patch.callee_fn))) {
                MAYBE(own_state, companion_of_own_input(patch.own_input));
                EBMA_ADD_EXPR(arg_ref, make_as_arg(runtime_state_type, own_state, true, fn_to_param[get_id(patch.callee_fn)]));
                MAYBE(call_desc, access_field<"call_desc">(ctx.repository(), patch.call));
                append(call_desc.arguments, arg_ref);
                continue;
            }
            MAYBE(rs_expr, companion_expr_of(patch.enclosing_fn));
            auto callee_param = fn_to_param[get_id(patch.callee_fn)];
            // same convention as state variables (decode.cpp): forwarding the
            // enclosing function's own param is a plain arg (borrow-friendly
            // reborrow in rust etc.), only a wrapper's local companion is INOUT
            bool is_inout = !fn_to_param.contains(get_id(patch.enclosing_fn));
            EBMA_ADD_EXPR(arg_ref, make_as_arg(runtime_state_type, rs_expr, is_inout, callee_param));
            MAYBE(call_desc, access_field<"call_desc">(ctx.repository(), patch.call));
            append(call_desc.arguments, arg_ref);
        }

        // --- 6. lower GET_STREAM_OFFSET to a companion member access ---
        for (auto& patch : offset_patches) {
            ebm::StatementRef field_ref;
            if (patch.unit == ebm::SizeUnit::BYTE_FIXED) {
                field_ref = offset_field_ref;
            }
            else if (patch.unit == ebm::SizeUnit::BIT_FIXED) {
                if (is_nil(bit_offset_field_ref)) {
                    return unexpect_error("lower_runtime_state: GET_STREAM_OFFSET({}) wants bit offset but no io in the module was flagged has_bit_offset", get_id(patch.expr));
                }
                field_ref = bit_offset_field_ref;
            }
            else {
                return unexpect_error("lower_runtime_state: GET_STREAM_OFFSET({}) has unsupported unit", get_id(patch.expr));
            }
            MAYBE(rs_expr, companion_expr_of(patch.enclosing_fn));
            EBM_IDENTIFIER(field_expr, field_ref, counter_type);
            EBM_MEMBER_ACCESS(member_access, counter_type, rs_expr, field_expr);
            MAYBE(offset_expr, ctx.repository().get_expression(patch.expr));
            offset_expr.body.lowered_expr(ebm::LoweredExpressionRef{member_access});
        }

        // --- 7. the bytes of another field have positions of their own ---
        // around the range and not in it: what the range holds keeps its form
        // (find_whole_subrange_check)
        for (auto& patch : own_input_patches) {
            MAYBE(rs_expr, companion_expr_of(patch.enclosing_fn));
            EBMU_INT_LITERAL(zero, 0);
            MAYBE(zero_expr, ctx.repository().get_expression(zero));
            EBM_CAST(zero_count, counter_type, zero_expr.body.type, zero);
            std::vector<ebm::StatementRef> around;
            std::vector<ebm::StatementRef> restores;
            for (auto& field_ref : {offset_field_ref, bit_offset_field_ref}) {
                if (is_nil(field_ref)) {
                    continue;
                }
                EBM_IDENTIFIER(field_expr, field_ref, counter_type);
                EBM_MEMBER_ACCESS(position, counter_type, rs_expr, field_expr);
                EBM_DEFINE_ANONYMOUS_VARIABLE(outside, counter_type, position);
                around.push_back(outside_def);
                EBM_ASSIGNMENT(start, position, zero_count);
                around.push_back(start);
                EBM_ASSIGNMENT(restore, position, outside);
                restores.push_back(restore);
            }
            around.push_back(patch.range);
            around.insert(around.end(), restores.begin(), restores.end());
            bool placed = false;
            for (auto& stmt : tctx.statement_repository().get_all()) {
                auto* block = stmt.body.block();
                if (!block) {
                    continue;
                }
                auto& children = block->container;
                auto at = std::find_if(children.begin(), children.end(), [&](auto& child) { return get_id(child) == get_id(patch.range); });
                if (at == children.end()) {
                    continue;
                }
                at = children.erase(at);
                children.insert(at, around.begin(), around.end());
                MAYBE(new_len, varint(children.size()));
                block->len = new_len;
                placed = true;
            }
            if (!placed) {
                return unexpect_error("lower_runtime_state: the range {} of `input = <bytes>` is not in a block", get_id(patch.range));
            }
        }

        // --- 8. fail-loud invariant check over the flat expression table:
        //        every call to a gated function must carry the companion argument,
        //        and every GET_STREAM_OFFSET must have been lowered. This catches
        //        containers the structural traversal above failed to reach.
        {
            for (auto& expr : tctx.expression_repository().get_all()) {
                if (auto* call_desc = expr.body.call_desc()) {
                    // resolve the callee the same way the collector above does
                    auto callee_fn = access_field<"member.body.id">(ctx.repository(), call_desc->callee);
                    if (!callee_fn) {
                        continue;
                    }
                    auto it = fn_to_param.find(get_id(from_weak(*callee_fn)));
                    if (it == fn_to_param.end()) {
                        continue;
                    }
                    bool has_companion = false;
                    for (auto& arg_ref : call_desc->arguments.container) {
                        auto param = access_field<"as_arg.param">(ctx.repository(), arg_ref);
                        if (param && get_id(from_weak(*param)) == get_id(it->second)) {
                            has_companion = true;
                            break;
                        }
                    }
                    if (!has_companion) {
                        return unexpect_error("lower_runtime_state: call {} targets gated function {} but was not reached by the traversal (missing runtime_state argument)", get_id(expr.id), get_id(from_weak(*callee_fn)));
                    }
                }
                else if (expr.body.kind == ebm::ExpressionKind::GET_STREAM_OFFSET) {
                    auto lowered = expr.body.lowered_expr();
                    if (!lowered || is_nil(lowered->id)) {
                        return unexpect_error("lower_runtime_state: GET_STREAM_OFFSET {} was not reached by the traversal (lowered_expr not set)", get_id(expr.id));
                    }
                }
            }
        }

        return {};
    }

}  // namespace ebmgen
