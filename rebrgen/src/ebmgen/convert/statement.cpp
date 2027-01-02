#include "core/ast/node/statement.h"
#include "../converter.hpp"
#include "core/ast/ast.h"
#include "core/ast/node/ast_enum.h"
#include "core/ast/node/base.h"
#include "core/ast/node/expr.h"
#include "core/ast/node/literal.h"
#include "core/ast/node/translated.h"
#include "core/ast/node/type.h"
#include "ebm/extended_binary_module.hpp"
#include "ebmgen/common.hpp"
#include "ebmgen/convert/helper.hpp"
#include "helper.hpp"
#include "../guard_message.hpp"
#include "../access.hpp"
#include <core/ast/traverse.h>
#include <core/ast/tool/ident.h>
#include <core/ast/tool/source_text.h>
#include <algorithm>
#include <functional>
#include <format>
#include <memory>
#include <set>
#include <string_view>
#include <vector>
#include <wrap/cout.h>

namespace ebmgen {

    expected<std::pair<size_t, bool>> get_integral_size_and_sign(ConverterContext& ctx, ebm::TypeRef type) {
        for (;;) {
            auto type_ref = ctx.repository().get_type(type);
            if (!type_ref) {
                return unexpect_error("Invalid type reference for max value");
            }
            if (type_ref->body.kind == ebm::TypeKind::INT || type_ref->body.kind == ebm::TypeKind::UINT) {
                return std::make_pair(type_ref->body.size()->value(), type_ref->body.kind == ebm::TypeKind::INT);
            }
            else if (type_ref->body.kind == ebm::TypeKind::ENUM) {
                auto base_type = type_ref->body.base_type();
                if (!base_type || base_type->id.value() == 0) {
                    return unexpect_error("Enum type must have a base type");
                }
                type = *base_type;
            }
            else {
                return unexpect_error("Unsupported type for max value: {}", to_string(type_ref->body.kind));
            }
        }
    }

    expected<ebm::ExpressionRef> get_max_value_expr(ConverterContext& ctx, ebm::TypeRef type) {
        MAYBE(size_and_signed, get_integral_size_and_sign(ctx, type));
        auto [size, is_signed] = size_and_signed;
        if (size < 64) {
            std::uint64_t max_value = 0;
            if (is_signed) {
                max_value = (static_cast<std::uint64_t>(1) << (size - 1)) - 1;
            }
            else {
                max_value = (static_cast<std::uint64_t>(1) << size) - 1;
            }
            EBMU_INT_LITERAL(max_value_lowered, max_value);
            EBM_MAX_VALUE(max_value_expr, type, max_value_lowered);
            return max_value_expr;
        }
        else if (size == 64) {
            if (is_signed) {
                EBMU_INT_LITERAL(max_value_lowered, 0x7FFFFFFFFFFFFFFF);
                EBM_MAX_VALUE(max_value_expr, type, max_value_lowered);
                return max_value_expr;
            }
            else {
                EBMU_INT_LITERAL(max_value_lowered, 0xFFFFFFFFFFFFFFFF);
                EBM_MAX_VALUE(max_value_expr, type, max_value_lowered);
                return max_value_expr;
            }
        }
        else {
            EBMU_UINT_TYPE(value_type, size);
            EBM_DEFAULT_VALUE(zero, value_type);
            EBM_UNARY_OP(max_unsigned, ebm::UnaryOp::bit_not, value_type, zero);
            auto result = max_unsigned;
            if (is_signed) {
                EBMU_INT_LITERAL(one, 1);
                EBM_BINARY_OP(max_signed, ebm::BinaryOp::right_shift, value_type, max_unsigned, one);
                result = max_signed;
            }
            EBM_CAST(max_value_lowered, type, value_type, result);
            EBM_MAX_VALUE(max_value_expr, type, max_value_lowered);
            return max_value_expr;
        }
    }

    std::shared_ptr<ast::Expr> loop_index_range_base(const std::shared_ptr<ast::Expr>& range, const std::shared_ptr<ast::Node>& body);

    // `if !(cond) { error }` for each guard, in the order of evaluation. Decode, encode
    // and a function that can fail report an error. A function that is not marked yet is noted; elsewhere
    // (an accessor, or with --no-function-check) the guards are dropped.
    // What was moved out of the expression is always kept.
    static ebm::StatementRef field_named_by_check(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& cond);

    expected<void> append_guard_checks(ConverterContext& ctx, GuardScope& scope, ebm::Block& block) {
        EBMU_BOOL_TYPE(bool_type);
        for (auto& g : scope.guards) {
            if (g.is_hoisted()) {
                if (!is_nil(g.declaration)) {
                    append(block, g.declaration);
                }
                if (!is_nil(g.statement)) {
                    append(block, g.statement);
                }
                continue;
            }
            // the field the guard is about names the error (ADR 0074)
            auto about = g.available_target ? g.available_target : g.index_base ? g.index_base
                                                                                : g.divisor;
            if (ctx.state().get_current_generate_type() == GenerateType::Normal) {
                auto fn = ctx.state().get_current_function();
                if (!fn) {
                    continue;
                }
                if (!ctx.state().is_current_function_can_fail() || !ctx.state().is_check_functions()) {
                    // it is marked, and everything is converted again (convert_ast_to_ebm); without the
                    // checks of functions it is only reported
                    std::shared_ptr<ast::Node> at = fn;
                    if (g.at) {
                        at = g.at;
                    }
                    else if (about) {
                        at = about;
                    }
                    ctx.state().add_function_with_check(fn, std::format("{} at {}", g.message, position_of(ctx, at)));
                    continue;
                }
            }
            if (is_nil(g.cond)) {
                append(block, g.case_check);
                continue;
            }
            EBM_UNARY_OP(fails, ebm::UnaryOp::logical_not, bool_type, g.cond);
            MAYBE(cond, ctx.repository().get_expression(g.cond));
            if (auto uop = cond.body.uop(); g.float_value && uop && *uop == ebm::UnaryOp::logical_not) {
                fails = *cond.body.operand();
            }
            EBMA_ADD_STRING(message, g.message);
            EBM_ERROR_REPORT(report, message, {}, ctx.state().failed_check_kind(), field_named_by_check(ctx, about));
            // in a block: ebm2c takes the body of an `if` as a scope of its own
            ebm::Block report_block;
            append(report_block, report);
            EBM_BLOCK(report_ref, std::move(report_block));
            EBM_IF_STATEMENT(check, fails, report_ref, {});
            if (g.float_value) {
                EBM_LENGTH_CHECK(cast_check, ebm::LengthCheckType::FLOAT_CAST_RANGE, *g.float_value, {}, {}, ctx.state().get_current_function_id(), check);
                check = cast_check;
            }
            append(block, check);
            if (!is_nil(g.case_check)) {
                append(block, g.case_check);
            }
        }
        return {};
    }

    // Does the statement of an encode only check: an assert, error(...), or a call of a function that
    // changes nothing (what it returns is not used). encode_without_checks leaves it out with its guards (ADR 0087).
    static bool is_only_check(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        if (ctx.state().get_current_generate_type() != GenerateType::Encode) {
            return false;
        }
        if (auto scoped = ast::as<ast::ScopedStatement>(node)) {
            return is_only_check(ctx, scoped->statement);
        }
        if (ast::as<ast::Assert>(node) || ast::as<ast::ExplicitError>(node)) {
            return true;
        }
        auto call = ast::as<ast::Call>(node);
        return call && !has_changing_call(ctx, node);
    }

    // A statement that is not an element of a block (else, the body of a match branch), with
    // the checks of its own expressions in a block before it.
    expected<ebm::StatementRef> convert_guarded_statement(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        GuardScope scope;
        scope.hoist_all = must_hoist_all(ctx, node);
        ctx.state().set_pending_guard_scope(&scope);
        auto ref = ctx.convert_statement(node);
        ctx.state().set_pending_guard_scope(nullptr);
        if (!ref) {
            return ref;
        }
        ebm::Block block;
        MAYBE_VOID(ok, append_guard_checks(ctx, scope, block));
        const bool only_check = is_only_check(ctx, node);
        append(block, *ref);
        if (only_check) {
            ctx.state().mark_encode_checks(block);
        }
        if (block.container.size() == 1) {
            return *ref;
        }
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    expected<ebm::StatementBody> StatementConverter::convert_loop_body(const std::shared_ptr<ast::Loop>& node) {
        ebm::LoopStatement result_loop_stmt;
        std::optional<ebm::StatementRef> init_v, step_v;
        std::optional<ebm::ExpressionRef> cond_v;
        if (node->init) {
            auto make_init_visited = [&](ebm::StatementRef ident_def) {
                // const auto _scope = ctx.state().set_current_generate_type(GenerateType::Normal);
                ctx.state().add_visited_node(node->init, ident_def);
            };
            if (auto bop = ast::as<ast::Binary>(node->init);
                bop && bop->op == ast::BinaryOp::in_assign) {  // `for x in y`
                auto ident = ast::as<ast::Ident>(bop->left);
                if (!ident) {
                    return unexpect_error("Invalid loop init target :{}", node_type_to_string(bop->left->node_type));
                }
                EBMA_CONVERT_EXPRESSION(target, bop->right);
                EBMA_ADD_IDENTIFIER(ident_ref, ctx.state().get_local_name(ident));
                result_loop_stmt.collection(target);
                if (ast::as<ast::IntType>(bop->right->expr_type) || ast::as<ast::IntLiteralType>(bop->right->expr_type)) {
                    result_loop_stmt.loop_type = ebm::LoopType::FOR_INT;
                    EBMA_CONVERT_TYPE(expr_type, bop->left->expr_type);
                    EBM_COUNTER_LOOP_START_CUSTOM(i, expr_type);
                    EBM_DEFINE_VARIABLE(identifier, ident_ref, expr_type, i, ebm::VariableDeclKind::IMMUTABLE, false);
                    make_init_visited(identifier_def);
                    std::optional<decltype(ctx.state().push_index_range(nullptr, nullptr))> range;
                    if (auto base = loop_index_range_base(bop->right, node->body)) {
                        range.emplace(ctx.state().push_index_range(bop->left, base));
                    }
                    EBMA_CONVERT_STATEMENT(inner_block_ref, node->body);
                    range.reset();
                    ebm::Block block;
                    block.container.reserve(2);
                    append(block, identifier_def);
                    append(block, inner_block_ref);
                    EBM_BLOCK(outer_block_ref, std::move(block));
                    EBMU_BOOL_TYPE(bool_type);
                    EBM_COUNTER_LOOP_END_CUSTOM(lowered_loop, i, expr_type, target, outer_block_ref);
                    result_loop_stmt.item_var(identifier_def);
                    result_loop_stmt.lowered_statement = ebm::LoweredStatementRef{lowered_loop};
                    result_loop_stmt.body = inner_block_ref;
                    result_loop_stmt.next_lowered_loop = ebm::LoweredStatementRef{lowered_loop};
                }
                else if (auto range = ast::as<ast::RangeType>(bop->right->expr_type)) {
                    result_loop_stmt.loop_type = ebm::LoopType::FOR_RANGE;
                    auto l = range->range.lock();
                    ebm::ExpressionRef start, end;
                    EBMA_CONVERT_TYPE(base_type, range->base_type);
                    if (l->start) {
                        EBMA_CONVERT_EXPRESSION(s, l->start);
                        start = s;
                    }
                    else {
                        EBM_DEFAULT_VALUE(start_literal, base_type);
                        start = start_literal;
                    }
                    if (l->end) {
                        EBMA_CONVERT_EXPRESSION(e, l->end);
                        end = e;
                    }
                    else {
                        MAYBE(max_value_expr, get_max_value_expr(ctx, base_type));
                        end = max_value_expr;
                    }
                    MAYBE(size_and_signed, get_integral_size_and_sign(ctx, base_type));
                    auto [n, is_signed] = size_and_signed;
                    EBMU_COUNTER_TYPE(counter_type);
                    EBM_CAST(start_casted, counter_type, base_type, start);
                    EBM_CAST(end_casted, counter_type, base_type, end);

                    EBM_DEFINE_ANONYMOUS_VARIABLE(iter, counter_type, start_casted);
                    EBMU_BOOL_TYPE(bool_type);
                    EBM_BINARY_OP(cond, l->op == ast::BinaryOp::range_inclusive ? ebm::BinaryOp::less_or_eq : ebm::BinaryOp::less, bool_type, iter, end_casted);

                    EBM_CAST(iter_casted, base_type, counter_type, iter);
                    EBM_DEFINE_VARIABLE(identifier, ident_ref, base_type, iter_casted, ebm::VariableDeclKind::IMMUTABLE, false);
                    make_init_visited(identifier_def);
                    EBMA_CONVERT_STATEMENT(inner_body, node->body);
                    ebm::Block body;
                    body.container.reserve(2);
                    append(body, identifier_def);
                    append(body, inner_body);
                    EBM_BLOCK(outer_block_ref, std::move(body));

                    EBM_INCREMENT(inc, iter, counter_type);

                    EBM_FOR_LOOP(loop_stmt, iter_def, cond, inc, outer_block_ref);

                    result_loop_stmt.item_var(identifier_def);
                    result_loop_stmt.lowered_statement = ebm::LoweredStatementRef{loop_stmt};
                    result_loop_stmt.body = inner_body;
                    result_loop_stmt.next_lowered_loop = ebm::LoweredStatementRef{loop_stmt};
                }
                else if (ast::as<ast::ArrayType>(bop->right->expr_type)) {
                    result_loop_stmt.loop_type = ebm::LoopType::FOR_EACH;
                    EBM_ARRAY_SIZE(array_size, target);
                    EBMA_CONVERT_TYPE(element_type, bop->left->expr_type);
                    EBM_COUNTER_LOOP_START(i);
                    EBM_INDEX(indexed, element_type, target, i);
                    EBM_DEFINE_VARIABLE(element, ident_ref, element_type, indexed, ebm::VariableDeclKind::MUTABLE, true);
                    make_init_visited(element_def);
                    EBMA_CONVERT_STATEMENT(inner_block_ref, node->body);

                    ebm::Block outer_block;
                    outer_block.container.reserve(2);
                    append(outer_block, element_def);
                    append(outer_block, inner_block_ref);
                    EBM_BLOCK(outer_block_ref, std::move(outer_block));

                    EBM_COUNTER_LOOP_END(loop_stmt, i, array_size, outer_block_ref);
                    result_loop_stmt.item_var(element_def);
                    result_loop_stmt.lowered_statement = ebm::LoweredStatementRef{loop_stmt};
                    result_loop_stmt.body = inner_block_ref;
                    result_loop_stmt.next_lowered_loop = ebm::LoweredStatementRef{loop_stmt};
                }
                else if (auto lit = ast::as<ast::StrLiteral>(bop->right)) {
                    result_loop_stmt.loop_type = ebm::LoopType::FOR_STR;
                    // note: representation of string is encoded as base64 in bop->right->binary_value because
                    //       src2json generates AST as json
                    MAYBE(candidate, decode_base64(ast::cast_to<ast::StrLiteral>(bop->right)));
                    EBMU_UINT_TYPE(u8_t, 8);
                    EBMU_U8_N_ARRAY(u8_n_array, candidate.size(), ebm::ArrayAnnotation::none);
                    EBM_DEFAULT_VALUE(new_obj_ref, u8_n_array);
                    EBM_DEFINE_ANONYMOUS_VARIABLE(buffer, u8_n_array, new_obj_ref);
                    ebm::Block block;
                    block.container.reserve(2 + candidate.size());
                    append(block, buffer_def);
                    MAYBE_VOID(ok, construct_string_array(ctx, block, buffer, candidate));
                    EBM_COUNTER_LOOP_START(i);
                    EBM_INDEX(array_index, u8_t, buffer, i);
                    EBM_DEFINE_VARIABLE(element, ident_ref, u8_t, array_index, ebm::VariableDeclKind::MUTABLE, true);
                    make_init_visited(element_def);
                    EBMA_CONVERT_STATEMENT(inner_block_ref, node->body);

                    ebm::Block outer_block;
                    outer_block.container.reserve(2);
                    append(outer_block, element_def);
                    append(outer_block, inner_block_ref);
                    EBM_BLOCK(outer_block_ref, std::move(outer_block));

                    EBMU_INT_LITERAL(len, candidate.size());
                    EBM_COUNTER_LOOP_END(loop_stmt, i, len, outer_block_ref);
                    append(block, loop_stmt);
                    EBM_BLOCK(block_ref, std::move(block));
                    result_loop_stmt.item_var(element_def);
                    result_loop_stmt.lowered_statement = ebm::LoweredStatementRef{block_ref};
                    result_loop_stmt.body = inner_block_ref;
                    result_loop_stmt.next_lowered_loop = ebm::LoweredStatementRef{loop_stmt};
                }
                else {
                    return unexpect_error("Invalid loop init type : {}", node_type_to_string(bop->right->expr_type->node_type));
                }
                return make_loop(std::move(result_loop_stmt));
            }
            result_loop_stmt.loop_type = ebm::LoopType::FOR;  // C-like for loop (e.g., for (int i = 0; i < n; i++))
            if (ctx.state().should_hoist_all()) {
                // evaluated once, before the loop
                ctx.state().set_pending_guard_scope(ctx.state().get_guard_scope());
            }
            auto init_ref = ctx.convert_statement(node->init);
            ctx.state().set_pending_guard_scope(nullptr);
            if (!init_ref) {
                return unexpect_error(std::move(init_ref.error()));
            }
            init_v = *init_ref;
        }
        GuardScope cond_scope;
        if (node->cond) {
            cond_scope.hoist_all = must_hoist_all(ctx, node->cond);
            const auto _scope = ctx.state().enter_guard_scope(&cond_scope);
            EBMA_CONVERT_EXPRESSION(cond_ref, node->cond);
            cond_v = cond_ref;
        }
        EBMA_CONVERT_STATEMENT(converted_body, node->body);
        auto body = converted_body;
        if (cond_v && !cond_scope.guards.empty()) {
            // the condition is evaluated before each turn: `loop { checks; if !cond { break } body }`
            ebm::Block block;
            MAYBE_VOID(ok, append_guard_checks(ctx, cond_scope, block));
            if (!block.container.empty()) {
                EBMU_BOOL_TYPE(bool_type);
                EBM_UNARY_OP(not_cond, ebm::UnaryOp::logical_not, bool_type, *cond_v);
                MAYBE(loop_id, ctx.state().get_current_loop_id());
                EBM_BREAK(break_ref, loop_id);
                EBM_IF_STATEMENT(exit, not_cond, break_ref, {});
                append(block, exit);
                append(block, body);
                EBM_BLOCK(guarded_body, std::move(block));
                body = guarded_body;
                cond_v = std::nullopt;
            }
        }
        // a `for` has a condition in the EBM: without it, it becomes a loop without an end
        const bool can_split = ctx.state().can_hoist();
        const bool cond_moved = node->cond && !cond_v && can_split;
        const bool step_in_body = node->step && can_split && (cond_moved || has_failing_call(ctx, node->step));
        if (step_in_body) {
            // the increment is an expression of the loop statement in many languages, and `continue`
            // must come to it: `first = true; loop { if first { first = false } else { step } .. }`
            MAYBE(step_ref, convert_guarded_statement(ctx, node->step));
            if (cond_v) {
                EBMU_BOOL_TYPE(cond_type);
                EBM_UNARY_OP(not_cond, ebm::UnaryOp::logical_not, cond_type, *cond_v);
                MAYBE(loop_id, ctx.state().get_current_loop_id());
                EBM_BREAK(break_ref, loop_id);
                ebm::Block exit_block;
                append(exit_block, break_ref);
                EBM_BLOCK(exit_ref, std::move(exit_block));
                EBM_IF_STATEMENT(exit, not_cond, exit_ref, {});
                ebm::Block block;
                append(block, exit);
                append(block, body);
                EBM_BLOCK(checked_body, std::move(block));
                body = checked_body;
                cond_v = std::nullopt;
            }
            EBMU_BOOL_TYPE(bool_type);
            EBM_BOOL_LITERAL(true_, true);
            EBM_BOOL_LITERAL(false_, false);
            EBM_DEFINE_ANONYMOUS_VARIABLE(first, bool_type, true_);
            EBM_ASSIGNMENT(not_first, first, false_);
            ebm::Block first_block;
            append(first_block, not_first);
            EBM_BLOCK(first_ref, std::move(first_block));
            ebm::Block step_block;
            append(step_block, step_ref);
            EBM_BLOCK(step_block_ref, std::move(step_block));
            EBM_IF_STATEMENT(advance, first, first_ref, step_block_ref);
            ebm::Block block;
            append(block, advance);
            append(block, body);
            EBM_BLOCK(stepped_body, std::move(block));
            body = stepped_body;
            ctx.state().hoist(first_def, {});
        }
        else if (node->step) {
            EBMA_CONVERT_STATEMENT(step_ref, node->step);
            step_v = step_ref;
        }
        if (init_v && (cond_moved || step_in_body)) {
            ctx.state().hoist(*init_v, {});
            init_v = std::nullopt;
        }
        if (init_v || step_v) {
            result_loop_stmt.loop_type = ebm::LoopType::FOR;  // C-like for loop (e.g., for (int i = 0; i < n; i++))
            if (init_v) {
                result_loop_stmt.init(*init_v);
            }
            if (cond_v) {
                result_loop_stmt.condition(make_condition(*cond_v));
            }
            if (step_v) {
                result_loop_stmt.increment(*step_v);
            }
        }
        else if (cond_v) {
            result_loop_stmt.loop_type = ebm::LoopType::WHILE;  // While loop
            result_loop_stmt.condition(make_condition(*cond_v));
        }
        else {
            result_loop_stmt.loop_type = ebm::LoopType::INFINITE;  // Infinite loop
        }
        result_loop_stmt.body = body;
        return make_loop(std::move(result_loop_stmt));
    }

    // INVARIANT: a statement's id becomes visible before its body exists.
    //
    // The id is allocated and recorded in the visited map here, but the body is only
    // stored by EBMA_ADD_STATEMENT at the end of the overload below. That gap is
    // deliberate - it is what terminates conversion on a cyclic type graph
    // (`format A: c :C` / `format C: b :B` / `format B: a :A`): re-entry hits
    // is_visited and returns the id instead of recursing forever.
    //
    // The consequence is that during conversion, holding a StatementRef does NOT mean
    // repository().get_statement() on it will succeed. It fails for any statement still
    // on the conversion stack. Code that needs a statement's *contents* while conversion
    // is in flight must get them from somewhere that is populated up front - e.g.
    // ConverterState::format_encode_decode, whose PARAMETER_DECL refs are recorded
    // before the function bodies are converted (see convert_format below). By the time
    // the transform passes run, every statement is materialized and the restriction is
    // gone.
    expected<ebm::StatementRef> StatementConverter::convert_statement(const std::shared_ptr<ast::Node>& node) {
        if (auto it = ctx.state().is_visited(node)) {
            ctx.state().add_io_input_desc_of(*it);
            return *it;  // may still be in flight: id valid, body not yet stored
        }
        MAYBE(new_ref, ctx.repository().new_statement_id());
        ctx.state().add_visited_node(node, new_ref);
        auto binary = ast::as<ast::Binary>(node);
        if (!binary || (binary->op != ast::BinaryOp::define_assign && binary->op != ast::BinaryOp::const_assign)) {
            return convert_statement(new_ref, node);
        }
        // A variable is converted where it is used first, which can be a length in the type of a
        // field, before the encode or decode that contains it. That function has to know as well
        // that the value needs the position.
        {
            const auto _desc = ctx.state().enter_io_input_desc();
            MAYBE_VOID(converted, convert_statement(new_ref, node));
            ctx.state().keep_io_input_desc_of(new_ref);
        }
        ctx.state().add_io_input_desc_of(new_ref);
        return new_ref;
    }

    expected<ebm::StatementRef> StatementConverter::convert_statement(ebm::StatementRef new_id, const std::shared_ptr<ast::Node>& node) {
        // the guards of this statement's own expressions go to the scope its caller gave
        // (nullptr: nowhere, so that they do not move out of a statement converted on the way)
        const auto _guard_scope = ctx.state().enter_guard_scope(ctx.state().take_pending_guard_scope());
        const auto _order = ctx.state().set_in_order(false);
        ebm::StatementBody body;
        expected<void> result = unexpect_error("Unsupported statement type: {}", node_type_to_string(node->node_type));

        brgen::ast::visit(node, [&](auto&& n) {
            using T = typename futils::helper::template_instance_of_t<std::decay_t<decltype(node)>, std::shared_ptr>::template param_at<0>;
            result = convert_statement_impl(n, new_id, body);
        });

        if (!result) {
            return unexpect_error(std::move(result.error()));
        }

        EBMA_ADD_STATEMENT(ref, new_id, std::move(body));
        ctx.repository().add_debug_loc(node->loc, new_id);
        return ref;
    }

    // The text of a check's condition for its error message (ADR 0074), made from the AST and not
    // read from the file, so that it is the same when the input is a JSON AST (the web): one space
    // around each binary operator, no comment or line break. A part the AST tool cannot write back
    // is "...". A text longer than 80 bytes is cut to 77 with "..." after it.
    static std::string check_text_of(const std::shared_ptr<ast::Expr>& cond) {
        return cut_check_text(ast::tool::source_text(cond));
    }

    std::string cut_check_text(std::string out) {
        constexpr size_t limit = 80;
        if (out.size() > limit) {
            size_t cut = limit - 3;
            while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
                cut--;  // not in the middle of a UTF-8 character
            }
            out.resize(cut);
            out += "...";
        }
        return out;
    }

    // The field that names a check (ADR 0074): of the fields the condition uses, the one written
    // last in it (`bitmap[length - 1] != 0` is about `length`). Nil when it uses none.
    static ebm::StatementRef field_named_by_check(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& cond) {
        std::shared_ptr<ast::Field> last;
        size_t last_pos = 0;
        // only the expression: traverse also follows expr_type into the types and their fields
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (!n || !ast::as<ast::Expr>(n)) {
                return;
            }
            if (auto ident = ast::as<ast::Ident>(n)) {
                if (auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(n))) {
                    if (auto field = ast::as<ast::Field>(base->first->base.lock()); field && (!last || ident->loc.pos.begin >= last_pos)) {
                        last = ast::cast_to<ast::Field>(base->first->base.lock());
                        last_pos = ident->loc.pos.begin;
                    }
                }
            }
            ast::traverse(n, walk);
        };
        walk(cond);
        if (!last) {
            return {};
        }
        auto ref = ctx.state().is_visited(last, GenerateType::Normal);
        return ref ? *ref : ebm::StatementRef{};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Assert>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        EBMA_CONVERT_EXPRESSION(cond, node->cond);
        ebm::StringRef check_text;
        if (auto text = check_text_of(node->cond); !text.empty() && text != "...") {
            EBMA_ADD_STRING(text_ref, text);
            check_text = text_ref;
        }
        MAYBE(body_, assert_statement_body(ctx, cond, field_named_by_check(ctx, node->cond), check_text));
        body = std::move(body_);
        return {};
    }

    expected<ebm::TypeRef> get_coder_return(ConverterContext& ctx, bool enc) {
        ebm::TypeBody b;
        b.kind = enc ? ebm::TypeKind::ENCODER_RETURN : ebm::TypeKind::DECODER_RETURN;
        EBMA_ADD_TYPE(coder_return, std::move(b));
        return coder_return;
    }

    expected<ebm::TypeRef> get_coder_input(ConverterContext& ctx, bool enc) {
        ebm::TypeBody b;
        b.kind = enc ? ebm::TypeKind::ENCODER_INPUT : ebm::TypeKind::DECODER_INPUT;
        b.io_input_desc({});  // first, no need to set the actual desc
        auto c = b;
        EBMA_ADD_TYPE(actual_type, std::move(c));  // force add normal type
        MAYBE(alias_type, ctx.repository().new_type_id());
        EBMA_ADD_TYPE(coder_input, alias_type, std::move(b));
        return coder_input;
    }

    expected<void> rewrite_input_type_with_io_desc(ConverterContext& ctx, ebm::TypeRef id, bool enc, const ebm::IOInputDesc& desc) {
        ebm::TypeBody b;
        b.kind = enc ? ebm::TypeKind::ENCODER_INPUT : ebm::TypeKind::DECODER_INPUT;
        b.io_input_desc(desc);  // first, no need to set the actual desc
        EBMA_ADD_TYPE(actual_type, std::move(b));
        MAYBE_VOID(_, ctx.repository().rewrite_type_alias(id, actual_type));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Return>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::RETURN;
        body.related_function(to_weak(ctx.state().get_current_function_id()));
        if (node->expr) {
            EBMA_CONVERT_EXPRESSION(expr_ref, node->expr);
            MAYBE(expr, ctx.repository().get_expression(expr_ref));
            EBM_CAST(casted, ctx.state().get_current_function_return_type(), expr.body.type, expr_ref);
            body.value(casted);
        }
        else if (ctx.state().get_current_generate_type() != ebm::GenerateType::Normal) {
            MAYBE(coder_return, get_coder_return(ctx, ctx.state().get_current_generate_type() == ebm::GenerateType::Encode));
            EBM_DEFAULT_VALUE(nil_value, coder_return);
            body.value(nil_value);
        }
        else {
            body.value(ebm::ExpressionRef{});
        }
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Break>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        MAYBE(loop_id, ctx.state().get_current_loop_id());
        body = make_break(loop_id);
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Continue>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        MAYBE(loop_id, ctx.state().get_current_loop_id());
        body = make_continue(loop_id);
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::If>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::IF_STATEMENT;
        EBMA_CONVERT_EXPRESSION(cond_ref, node->cond->expr);

        // Convert then block
        EBMA_CONVERT_STATEMENT(then_block, node->then);

        // Convert else block
        ebm::StatementRef else_block;
        if (node->els) {
            // the condition of `elif` is evaluated only when this one is false
            MAYBE(else_block_, convert_guarded_statement(ctx, node->els));
            else_block = else_block_;
        }

        body = make_if_statement(cond_ref, then_block, else_block);
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Loop>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        auto loop_ = ctx.state().set_current_loop_id(id);
        MAYBE(loop_body, convert_loop_body(node));
        body = std::move(loop_body);
        return {};
    }

    // Whether the evaluation of the expression calls a function
    static bool has_call(ConverterContext& ctx, ebm::ExpressionRef ref) {
        auto expr = is_nil(ref) ? nullptr : ctx.repository().get_expression(ref);
        if (!expr) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::CALL) {
            return true;
        }
        bool found = false;
        expr->body.visit([&](auto&& visitor, std::string_view name, auto&& value) -> void {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, ebm::ExpressionRef>) {
                found = found || has_call(ctx, value);
            }
            else {
                VISITOR_RECURSE(visitor, name, value)
                else VISITOR_RECURSE_ARRAY(visitor, name, value)
            }
        });
        return found;
    }

    expected<void> StatementConverter::derive_match_lowered_if(ebm::MatchStatement& match_stmt, bool trial_match) {
        std::vector<std::pair<ebm::StatementRef, ebm::IfStatement>> lowered_if;
        for (auto& b : match_stmt.branches.container) {
            auto if_cond = ctx.repository().get_statement(b)->body.match_branch();
            auto cond_expr = ctx.repository().get_expression(if_cond->condition.cond);
            // any range -> else block
            if (cond_expr->body.kind == ebm::ExpressionKind::RANGE &&
                is_nil(*cond_expr->body.start()) &&
                is_nil(*cond_expr->body.end())) {
                if (lowered_if.size()) {
                    lowered_if.back().second.else_block = if_cond->body;
                    break;
                }
                if (trial_match) {
                    return unexpect_error("Trial match is not supported yet");
                }
                match_stmt.lowered_if_statement = ebm::LoweredStatementRef{if_cond->body};
                break;
            }
            ebm::IfStatement tmp_if;
            tmp_if.then_block = if_cond->body;
            if (is_nil(match_stmt.target)) {
                // Target-less match (e.g. lowered from `match: cond => ...`).
                MAYBE(cond, ctx.get_expression_converter().convert_condition_without_target(if_cond->condition.cond));
                tmp_if.condition = make_condition(cond);
            }
            else {
                EBMU_BOOL_TYPE(bool_type);
                MAYBE(equal, ctx.get_expression_converter().convert_equal(match_stmt.target, if_cond->condition.cond));
                tmp_if.condition = make_condition(equal);
            }
            MAYBE(if_id, ctx.repository().new_statement_id());
            if (lowered_if.size()) {
                lowered_if.back().second.else_block = if_id;
            }
            lowered_if.push_back({if_id, std::move(tmp_if)});
        }
        for (auto& [if_id, if_stmt] : lowered_if) {
            if (is_nil(match_stmt.lowered_if_statement.id)) {
                match_stmt.lowered_if_statement = ebm::LoweredStatementRef{if_id};
            }
            ebm::StatementBody if_body;
            if_body.kind = ebm::StatementKind::IF_STATEMENT;
            if_body.if_statement(std::move(if_stmt));
            EBMA_ADD_STATEMENT(new_stmt_id, if_id, std::move(if_body));
        }
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Match>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::MATCH_STATEMENT;
        ebm::MatchStatement match_stmt;
        if (node->cond) {
            EBMA_CONVERT_EXPRESSION(target_ref, node->cond->expr);
            // the condition of each branch reads the target: a function is called once, in front of the match.
            // The match that says how a format is made has no statement in front of it.
            if (ctx.state().can_hoist() && has_call(ctx, target_ref)) {
                MAYBE(target, ctx.repository().get_expression(target_ref));
                const auto type = target.body.type;
                EBM_DEFINE_ANONYMOUS_VARIABLE(once, type, target_ref);
                ctx.state().hoist(once_def, {});
                if (!has_changing_call(ctx, node->cond)) {
                    ctx.state().add_encode_call_for_value(once_def, {});
                }
                target_ref = once;
            }
            match_stmt.target = target_ref;
        }
        match_stmt.is_exhaustive(node->struct_union_type->exhaustive);

        for (auto& branch : node->branch) {
            EBMA_CONVERT_STATEMENT(branch_ref, branch);
            append(match_stmt.branches, branch_ref);
        }

        MAYBE_VOID(derived, derive_match_lowered_if(match_stmt, node->trial_match));

        body.match_statement(std::move(match_stmt));
        return {};
    }

    expected<ebm::StatementRef> make_union_init_check(ConverterContext& ctx, ebm::TypeRef alt_type, ebm::InitCheckType typ, ebm::StatementRef related_function, ebm::ExpressionRef self_ref);

    expected<std::optional<std::pair<ebm::StatementRef, ebm::ExpressionRef>>> handle_variant_alternative(ConverterContext& ctx, ebm::TypeRef alt_type, ebm::InitCheckType typ, ebm::StatementRef related_function) {
        MAYBE(struct_type, ctx.repository().get_type(alt_type));
        MAYBE(base_struct_id, struct_type.body.id());
        auto related_variant_ref = ctx.state().get_struct_variant_for_id(base_struct_id.id);
        if (!related_variant_ref) {
            return std::nullopt;
        }
        MAYBE(related_variant, ctx.repository().get_type(*related_variant_ref));
        MAYBE(desc, related_variant.body.struct_union_desc());
        MAYBE(self_ref, ctx.state().get_self_ref_for_id(from_weak(desc.related_field)));
        MAYBE(init_check_ref, make_union_init_check(ctx, alt_type, typ, related_function, self_ref));
        return std::pair{init_check_ref, self_ref};
    }

    expected<ebm::StatementRef> make_union_init_check(ConverterContext& ctx, ebm::TypeRef alt_type, ebm::InitCheckType typ, ebm::StatementRef related_function, ebm::ExpressionRef self_ref) {
        ebm::InitCheck check;
        check.init_check_type = typ;
        check.target_field = self_ref;
        check.related_function = to_weak(related_function);
        EBM_DEFAULT_VALUE(default_, alt_type);
        check.expect_value = default_;
        ebm::StatementBody init_check;
        init_check.kind = ebm::StatementKind::INIT_CHECK;
        init_check.init_check(std::move(check));
        EBMA_ADD_STATEMENT(init_check_ref, std::move(init_check));
        return init_check_ref;
    }

    // Whether a block has a field that holds a value, in it or in the blocks of its if and match
    // (not in the formats and functions it defines). A constant (:"\r\n") holds none: encode
    // writes it without a value of the block.
    static bool reads_or_writes_field(const std::shared_ptr<ast::Node>& block) {
        if (!block) {
            return true;
        }
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || found) {
                return;
            }
            if (auto field = ast::as<ast::Field>(node)) {
                // the union that an if or a match inside makes in the struct of a block is not a
                // field of its own: the fields of its blocks are found from the if or the match
                if (!field->is_state_variable && !ast::as<ast::StructUnionType>(field->field_type) &&
                    !ast::as<ast::StrLiteralType>(field->field_type)) {
                    found = true;
                }
                return;
            }
            if (ast::as<ast::Member>(node)) {
                return;
            }
            ast::traverse(node, walk);
        };
        walk(block);
        return found;
    }

    // The block of an alternative. The struct of a branch of a match has the branch as its base,
    // but the structs of the blocks of an if (then, elif, else) all have the if: the block is the
    // one whose struct is s.
    static std::shared_ptr<ast::Node> alternative_block(const std::shared_ptr<ast::StructType>& s) {
        auto base = s->base.lock();
        auto cur = ast::as<ast::If>(base);
        while (cur) {
            if (cur->then && cur->then->struct_type == s) {
                return cur->then;
            }
            if (auto els = ast::as<ast::IndentBlock>(cur->els)) {
                if (els->struct_type == s) {
                    return cur->els;
                }
                break;
            }
            cur = ast::as<ast::If>(cur->els);
        }
        return base;
    }

    // Whether the block of an alternative holds only an if or a match (and `..`): nothing in it
    // reads or writes the alternative but the blocks of those, which have checks of their own.
    static bool holds_only_conditionals(const std::shared_ptr<ast::Node>& block) {
        std::shared_ptr<ast::Node> node = block;
        if (auto branch = ast::as<ast::MatchBranch>(node)) {
            node = branch->then;
        }
        std::vector<std::shared_ptr<ast::Node>> elements;
        if (auto indent = ast::as<ast::IndentBlock>(node)) {
            elements = indent->elements;
        }
        else if (auto scoped = ast::as<ast::ScopedStatement>(node)) {
            elements.push_back(scoped->statement);
        }
        else {
            return false;
        }
        bool conditional = false;
        for (auto& element : elements) {
            if (ast::as<ast::If>(element) || ast::as<ast::Match>(element)) {
                conditional = true;
            }
            else if (auto range = ast::as<ast::Range>(element); !range || range->start || range->end) {
                return false;
            }
        }
        return conditional;
    }

    struct VariantAlternative {
        std::vector<ebm::StatementRef> checks;  // the checks of the outer arms deferred to here, then its own
        ebm::ExpressionRef self_ref;
        std::optional<ConverterState::DeferredArmCheck> deferred;  // its own check, deferred to the inner blocks
    };

    expected<std::optional<VariantAlternative>> handle_variant_alternative(ConverterContext& ctx, const std::shared_ptr<ast::StructType>& s) {
        if (ctx.state().get_current_generate_type() == ebm::GenerateType::Normal) {
            return std::nullopt;
        }
        auto alt_type = ctx.state().get_cached_type(s);
        if (is_nil(alt_type)) {
            return std::nullopt;
        }
        const bool encode = ctx.state().get_current_generate_type() == ebm::GenerateType::Encode;
        auto func = ctx.state().get_current_function_id();
        if (!encode) {
            MAYBE(alt, handle_variant_alternative(ctx, alt_type, ebm::InitCheckType::union_init_decode, func));
            if (!alt) {
                return std::nullopt;
            }
            return VariantAlternative{.checks = {alt->first}, .self_ref = alt->second};
        }
        // An alternative with no field writes nothing, so encode needs no value of it: the tag
        // alone selects it, and a new object whose union is not set yet encodes. A value of
        // another alternative left in the union is not written and is not seen through the
        // getters, which look at the tag first.
        // (the struct of the alternative may still be under conversion, so this looks at the .bgn)
        auto block = alternative_block(s);
        if (!reads_or_writes_field(block)) {
            return std::nullopt;
        }
        MAYBE(struct_type, ctx.repository().get_type(alt_type));
        MAYBE(base_struct_id, struct_type.body.id());
        auto related_variant_ref = ctx.state().get_struct_variant_for_id(base_struct_id.id);
        if (!related_variant_ref) {
            return std::nullopt;
        }
        MAYBE(related_variant, ctx.repository().get_type(*related_variant_ref));
        MAYBE(desc, related_variant.body.struct_union_desc());
        MAYBE(self_ref, ctx.state().get_self_ref_for_id(from_weak(desc.related_field)));
        VariantAlternative result{.self_ref = self_ref};
        if (holds_only_conditionals(block)) {
            // An alternative that holds only an if or a match writes a field only in their blocks;
            // with no block of them selected, it writes nothing, like an alternative with no field.
            // Its check goes to the head of each inner block that writes a field. Encode does not
            // make the alternative: it checks it where it is needed, and changes nothing.
            result.deferred = ConverterState::DeferredArmCheck{.alt_type = alt_type, .function = func, .self_ref = self_ref};
            return result;
        }
        for (auto& outer : ctx.state().get_deferred_arm_checks()) {
            if (get_id(outer.function) != get_id(func)) {
                continue;  // of a function that is converted around this one
            }
            MAYBE(outer_check, make_union_init_check(ctx, outer.alt_type, ebm::InitCheckType::union_init_encode, func, outer.self_ref));
            result.checks.push_back(outer_check);
        }
        MAYBE(own_check, make_union_init_check(ctx, alt_type, ebm::InitCheckType::union_init_encode, func, self_ref));
        result.checks.push_back(own_check);
        return result;
    }

    // `x :T(state.n = expr)`: the assignments go before the read or write of the field, as if
    // they were written as statements on the lines before it.
    expected<void> append_field_argument_assigns(ConverterContext& ctx, ebm::Block& block, const std::shared_ptr<ast::Node>& element) {
        if (ctx.state().get_current_generate_type() == ebm::GenerateType::Normal) {
            return {};
        }
        auto field = ast::as<ast::Field>(element);
        if (!field || !field->arguments) {
            return {};
        }
        auto& assigns = field->arguments->assigns;
        for (auto it = assigns.begin(); it != assigns.end(); it++) {
            // the typing pass adds the same node again each time it visits the field
            if (std::find(assigns.begin(), it, *it) != it) {
                continue;
            }
            EBMA_CONVERT_STATEMENT(assign_ref, *it);
            append(block, assign_ref);
        }
        return {};
    }

    expected<ebm::StatementRef> assert_field_arguments(ConverterContext& ctx, ast::Field& node, ebm::ExpressionRef field_ref);

    // `config.type = uN` at the head of a format: the format is one integer of N bits. The
    // integer is read in the byte order in effect (or the one of the type, as ul32), and its
    // bits are given to the fields from the top (input.bit_order = msb) or from the bottom
    // (lsb), the first field first. Without input.bit_order the bits follow the byte order, as
    // a group of bit fields does: big from the top, little from the bottom.
    struct MappedFormat {
        std::shared_ptr<ast::IntType> int_type;
        struct Field {
            std::shared_ptr<ast::Field> field;
            size_t bits = 0;
            std::shared_ptr<ast::IntType> int_type;  // of the field, or the base of its enum
            bool is_enum = false;
        };
        std::vector<Field> fields;
    };

    // The integer type of a field that is an integer of a fixed size, or the base of such an enum
    static std::optional<MappedFormat::Field> mapped_field_type(const std::shared_ptr<ast::Type>& type) {
        auto typ = type;
        if (auto ident = ast::as<ast::IdentType>(typ)) {
            typ = ident->base.lock();
        }
        auto field = [](const std::shared_ptr<ast::Type>& t, bool is_enum) -> std::optional<MappedFormat::Field> {
            auto ity = ast::as<ast::IntType>(t);
            if (!ity || !ity->bit_size || *ity->bit_size == 0) {
                return std::nullopt;
            }
            return MappedFormat::Field{.bits = *ity->bit_size, .int_type = ast::cast_to<ast::IntType>(t), .is_enum = is_enum};
        };
        if (ast::as<ast::IntType>(typ)) {
            return field(typ, false);
        }
        if (auto ety = ast::as<ast::EnumType>(typ)) {
            auto base = ety->base.lock();
            if (base && base->base_type) {
                return field(base->base_type, true);
            }
        }
        return std::nullopt;
    }

    // Why the format of `block` cannot be read as one integer, or an empty string if it can
    static std::string mapped_format_rejection(const std::shared_ptr<ast::IndentBlock>& block, MappedFormat& mapped) {
        auto type = block->struct_type->type_map->type_literal;
        if (auto ident = ast::as<ast::IdentType>(type)) {
            type = ident->base.lock();
        }
        auto ity = ast::as<ast::IntType>(type);
        if (!ity || !ity->bit_size) {
            return "config.type is not an integer of a fixed size";
        }
        if (*ity->bit_size > 64) {
            return std::format("config.type has {} bits; up to 64 are supported", *ity->bit_size);
        }
        mapped.int_type = ast::cast_to<ast::IntType>(type);
        for (auto& element : block->elements) {
            if (ast::as<ast::SpecifyOrder>(element) || ast::as<ast::Metadata>(element) || ast::as<ast::Assert>(element)) {
                continue;
            }
            auto field = ast::as<ast::Field>(element);
            if (!field) {
                if (ast::as<ast::Member>(element)) {  // a function, an enum, ... is not read
                    continue;
                }
                return std::format("it has a statement of the kind {}", node_type_to_string(element->node_type));
            }
            if (field->is_state_variable) {
                continue;
            }
            const auto name = field->ident ? field->ident->ident : std::string("(no name)");
            auto mapped_field = mapped_field_type(field->field_type);
            if (!mapped_field) {
                return std::format("field {} is not an integer of a fixed size", name);
            }
            if (auto args = field->arguments) {
                if (args->sub_byte_length || args->sub_byte_expr || args->peek || args->type_map || !args->metadata.empty()) {
                    return std::format("field {} has arguments other than its values", name);
                }
            }
            mapped_field->field = ast::cast_to<ast::Field>(element);
            mapped.fields.push_back(std::move(*mapped_field));
        }
        if (mapped.fields.empty()) {
            return "it has no field";
        }
        return {};
    }

    static std::string mapped_format_name(const std::shared_ptr<ast::IndentBlock>& block) {
        auto fmt = ast::as<ast::Format>(block->struct_type->base.lock());
        return fmt && fmt->ident ? fmt->ident->ident : std::string("(no name)");
    }

    // The order in which the bits of the integer are given to the fields: little is from the bottom
    static expected<ebm::IOAttribute> mapped_bit_order(ConverterContext& ctx, ebm::IOAttribute byte_order) {
        if (auto& bit_order = ctx.state().get_bit_order()) {
            ebm::IOAttribute attr;
            attr.endian(bit_order->first);
            if (bit_order->first == ebm::Endian::dynamic) {
                attr.dynamic_ref(bit_order->second);
            }
            return attr;
        }
        return byte_order;
    }

    // Whether reading the fields one by one gives the bits that the byte order and the bit order
    // ask for. A group of bit fields is read in the bit order alone, so the two must agree.
    static bool fields_follow_orders(ConverterContext& ctx, ebm::IOAttribute byte_order, size_t bits) {
        auto& bit_order = ctx.state().get_bit_order();
        if (!bit_order || bits <= 8) {
            return true;
        }
        if (bit_order->first != byte_order.endian()) {
            return false;
        }
        if (bit_order->first == ebm::Endian::dynamic) {
            auto ref = byte_order.dynamic_ref();
            return ref && get_id(*ref) == get_id(bit_order->second);
        }
        return true;
    }

    static std::string int_type_spelling(const ast::IntType& t, bool with_order = true) {
        const char* order = !with_order ? "" : t.endian == ast::Endian::little ? "l"
                                           : t.endian == ast::Endian::big      ? "b"
                                                                               : "";
        return std::format("{}{}{}", t.is_signed ? 'i' : 'u', order, t.bit_size ? *t.bit_size : 0);
    }

    static std::string_view byte_order_words(ebm::Endian e) {
        switch (e) {
            case ebm::Endian::big:
                return "big endian";
            case ebm::Endian::little:
                return "little endian";
            case ebm::Endian::native:
                return "the native byte order";
            case ebm::Endian::dynamic:
                return "the byte order chosen at run time";
            default:
                return "an unspecified byte order";
        }
    }

    // The fields in a format (and in the blocks of its if and match, not in the formats and
    // functions it defines) whose integer type spells a byte order, as ul16, and the
    // `input.endian = ...` in it
    struct SpelledOrders {
        std::vector<std::pair<std::shared_ptr<ast::Field>, std::shared_ptr<ast::IntType>>> fields;
        std::vector<std::shared_ptr<ast::SpecifyOrder>> byte_orders;
    };

    static SpelledOrders find_spelled_orders(const std::shared_ptr<ast::IndentBlock>& block) {
        SpelledOrders found;
        std::set<const ast::Node*> seen;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (auto field = ast::as<ast::Field>(node)) {
                if (field->is_state_variable) {
                    return;
                }
                auto type = field->field_type;
                while (type) {
                    if (auto ident = ast::as<ast::IdentType>(type)) {
                        type = ident->base.lock();
                    }
                    else if (auto array = ast::as<ast::ArrayType>(type)) {
                        type = array->element_type;
                    }
                    else {
                        break;
                    }
                }
                auto ity = ast::as<ast::IntType>(type);
                // a byte has no byte order
                if (ity && ity->endian != ast::Endian::unspec && ity->bit_size && *ity->bit_size > 8) {
                    found.fields.emplace_back(ast::cast_to<ast::Field>(node), ast::cast_to<ast::IntType>(type));
                }
                return;
            }
            if (auto order = ast::as<ast::SpecifyOrder>(node)) {
                if (order->order_type == ast::OrderType::byte) {
                    found.byte_orders.push_back(ast::cast_to<ast::SpecifyOrder>(node));
                }
                return;
            }
            if (ast::as<ast::Member>(node)) {  // a function, a format, an enum, ... defined in the format
                return;
            }
            ast::traverse(node, walk);
        };
        for (auto& element : block->elements) {
            walk(element);
        }
        return found;
    }

    // The byte order a format with config.type spelled as ul32 or ub32 is read in. A field that
    // spells another order, or input.endian in the format, would make the order of the format
    // unclear, so they are errors, whether the format is read as one integer or field by field.
    static expected<void> check_mapped_orders(ConverterContext& ctx, const std::shared_ptr<ast::IndentBlock>& block, const MappedFormat& mapped,
                                              ebm::IOAttribute byte_order, bool as_one_integer, const std::string& rejection,
                                              const std::string& at, const std::string& name) {
        const auto& type = *mapped.int_type;
        const bool spelled = type.endian != ast::Endian::unspec;
        if (!as_one_integer && !spelled) {
            return {};  // the fields are read one by one, each in its own order, as without config.type
        }
        auto spelled_orders = find_spelled_orders(block);
        const auto type_name = int_type_spelling(type);
        const auto how = as_one_integer ? std::format("config.type = {} reads format {} as one integer in {}", type_name, name, byte_order_words(byte_order.endian()))
                                        : std::format("config.type = {} of format {} is not applied ({}), and its fields are read one by one in {}, the byte order of {}",
                                                      type_name, name, rejection, byte_order_words(byte_order.endian()), type_name);
        for (auto& [field, ity] : spelled_orders.fields) {
            if (ebm::Endian(ity->endian) == byte_order.endian()) {
                continue;  // says the same as config.type
            }
            const auto field_name = field->ident ? field->ident->ident : std::string("(no name)");
            const auto at_field = std::format("{}:{}", ctx.state().get_source_file(field->loc.file), field->loc.line);
            if (as_one_integer) {
                return unexpect_error(
                    "{}: field {} is {}, but {}; a field of the integer is a range of its bits and has no byte order of its own. "
                    "Write the field as {}, or remove config.type to read the fields one by one, each in its own byte order",
                    at_field, field_name, int_type_spelling(*ity), how, int_type_spelling(*ity, false));
            }
            return unexpect_error(
                "{}: field {} is {}, but {}. Write the field as {} (or as {}), or remove config.type",
                at_field, field_name, int_type_spelling(*ity), how, int_type_spelling(*ity, false), int_type_spelling(ast::IntType({}, *ity->bit_size, type.endian, ity->is_signed)));
        }
        if (spelled) {
            const size_t value = type.endian == ast::Endian::big ? 0 : 1;
            for (auto& order : spelled_orders.byte_orders) {
                if (order->order_value && *order->order_value == value) {
                    continue;
                }
                const auto at_order = std::format("{}:{}", ctx.state().get_source_file(order->loc.file), order->loc.line);
                return unexpect_error(
                    "{}: input.endian is set in format {}, but {}. Remove input.endian from the format, or write config.type = {} to read in the order input.endian gives",
                    at_order, name, how, int_type_spelling(type, false));
            }
        }
        return {};
    }

    // nullopt: the fields of the format are read one by one, as without config.type
    static expected<std::optional<MappedFormat>> get_mapped_format(ConverterContext& ctx, const std::shared_ptr<ast::IndentBlock>& block) {
        MappedFormat mapped;
        auto rejection = mapped_format_rejection(block, mapped);
        const auto name = mapped_format_name(block);
        const auto& loc = block->struct_type->type_map->loc;
        const auto at = std::format("{}:{}", ctx.state().get_source_file(loc.file), loc.line);
        if (!rejection.empty()) {
            size_t bits = 0;
            std::string order_note;
            if (mapped.int_type && mapped.int_type->bit_size) {
                bits = *mapped.int_type->bit_size;
                MAYBE(byte_order, ctx.state().get_io_attribute(ebm::Endian(mapped.int_type->endian), false, bits));
                MAYBE_VOID(checked, check_mapped_orders(ctx, block, mapped, byte_order, false, rejection, at, name));
                if (!fields_follow_orders(ctx, byte_order, bits)) {
                    return unexpect_error("{}: config.type of format {} cannot be applied ({}), and its fields read one by one would not follow both input.endian and input.bit_order", at, name, rejection);
                }
                // ul32 says the format is little endian: the fields read one by one keep that order
                // (the block the format is converted in restores the order after it)
                if (mapped.int_type->endian != ast::Endian::unspec) {
                    ctx.state().set_endian(ebm::Endian(mapped.int_type->endian));
                    order_note = std::format(" in {}, the byte order of {}", byte_order_words(byte_order.endian()), int_type_spelling(*mapped.int_type));
                }
            }
            if (ctx.state().get_current_generate_type() == GenerateType::Decode) {  // once per format
                futils::wrap::cerr_wrap() << std::format("{}: warning: config.type of format {} is not applied, the fields are read one by one{}: {}\n", at, name, order_note, rejection);
            }
            return std::nullopt;
        }
        {
            MAYBE(byte_order, ctx.state().get_io_attribute(ebm::Endian(mapped.int_type->endian), false, *mapped.int_type->bit_size));
            MAYBE_VOID(checked, check_mapped_orders(ctx, block, mapped, byte_order, true, rejection, at, name));
        }
        size_t total = 0;
        for (auto& f : mapped.fields) {
            total += f.bits;
        }
        if (total != *mapped.int_type->bit_size) {
            return unexpect_error("{}: the fields of format {} have {} bits, but config.type has {}", at, name, total, *mapped.int_type->bit_size);
        }
        return mapped;
    }

    struct MappedFieldRefs {
        ebm::StatementRef def_ref;    // FIELD_DECL
        ebm::ExpressionRef target;    // self.field
        ebm::TypeRef type;
    };

    static expected<std::vector<MappedFieldRefs>> mapped_field_refs(ConverterContext& ctx, const MappedFormat& mapped) {
        std::vector<MappedFieldRefs> refs;
        for (auto& f : mapped.fields) {
            MAYBE(def_ref, ctx.state().is_visited(f.field, GenerateType::Normal));
            MAYBE(target, ctx.state().get_self_ref_for_id(def_ref));
            EBMA_CONVERT_TYPE(type, f.field->field_type, f.field);
            refs.push_back({def_ref, target, type});
        }
        return refs;
    }

    // The shift of each field in the integer, for bits given from the bottom (little) or the top
    static std::vector<size_t> mapped_shifts(const MappedFormat& mapped, bool little) {
        std::vector<size_t> shifts;
        size_t used = 0;
        const size_t total = *mapped.int_type->bit_size;
        for (auto& f : mapped.fields) {
            shifts.push_back(little ? used : total - used - f.bits);
            used += f.bits;
        }
        return shifts;
    }

    // holder = read uN; field = (holder >> shift) & mask, ...; then the values of the fields are checked
    static expected<ebm::StatementRef> decode_mapped_format(ConverterContext& ctx, const MappedFormat& mapped) {
        ctx.state().mark_function_has_modified_self();
        MAYBE(refs, mapped_field_refs(ctx, mapped));
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
        const size_t bits = *mapped.int_type->bit_size;
        EBMA_CONVERT_TYPE(holder_t, mapped.int_type);
        EBM_DEFAULT_VALUE(zero, holder_t);
        EBM_DEFINE_ANONYMOUS_VARIABLE(holder, holder_t, zero);
        MAYBE(byte_order, ctx.state().get_io_attribute(ebm::Endian(mapped.int_type->endian), false, bits));
        ebm::IOData io_desc = make_io_data(cur_encdec.decoder_input_def, refs.front().def_ref, holder, holder_t, byte_order, ebm::Size{});
        MAYBE_VOID(read, ctx.get_decoder_converter().decode_int_type(io_desc, mapped.int_type, holder));
        EBM_READ_DATA(read_ref, std::move(io_desc));
        auto assign_fields = [&](bool little) -> expected<ebm::StatementRef> {
            auto shifts = mapped_shifts(mapped, little);
            ebm::Block block;
            for (size_t i = 0; i < mapped.fields.size(); i++) {
                EBMU_UINT_TYPE(field_unsigned_t, mapped.fields[i].bits);
                EBMU_INT_LITERAL(shift, shifts[i]);
                MAYBE(mask, get_max_value_expr(ctx, field_unsigned_t));
                EBM_BINARY_OP(shifted, ebm::BinaryOp::right_shift, holder_t, holder, shift);
                EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, holder_t, shifted, mask);
                EBM_CAST(narrowed, field_unsigned_t, holder_t, masked);
                EBM_CAST(casted, refs[i].type, field_unsigned_t, narrowed);
                EBM_ASSIGNMENT(assign, refs[i].target, casted);
                append(block, assign);
            }
            EBM_BLOCK(block_ref, std::move(block));
            return block_ref;
        };
        MAYBE(bit_order, mapped_bit_order(ctx, byte_order));
        MAYBE(assigns, add_endian_specific(ctx, bit_order, [&] { return assign_fields(true); }, [&] { return assign_fields(false); }));
        ebm::Block block;
        append(block, holder_def);
        append(block, read_ref);
        append(block, assigns);
        for (size_t i = 0; i < mapped.fields.size(); i++) {
            auto& field = mapped.fields[i].field;
            if (field->arguments && field->arguments->arguments.size()) {
                MAYBE(check, assert_field_arguments(ctx, *field, refs[i].target));
                append(block, check);
            }
        }
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    // the values of the fields are checked; holder = (field & mask) << shift | ...; write uN
    static expected<ebm::StatementRef> encode_mapped_format(ConverterContext& ctx, const MappedFormat& mapped) {
        MAYBE(refs, mapped_field_refs(ctx, mapped));
        MAYBE(cur_encdec, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
        const size_t bits = *mapped.int_type->bit_size;
        EBMA_CONVERT_TYPE(holder_t, mapped.int_type);
        EBM_DEFAULT_VALUE(zero, holder_t);
        EBM_DEFINE_ANONYMOUS_VARIABLE(holder, holder_t, zero);
        ebm::Block block;
        for (size_t i = 0; i < mapped.fields.size(); i++) {
            auto& field = mapped.fields[i].field;
            if (field->arguments && field->arguments->arguments.size()) {
                MAYBE(check, assert_field_arguments(ctx, *field, refs[i].target));
                append(block, check);
            }
        }
        // ENCODE_INT_RANGE of each field, as encode_field_type does for a field written alone: all of
        // them before the integer is written, so that a value that does not fit fails instead of being cut
        for (size_t i = 0; i < mapped.fields.size(); i++) {
            auto& f = mapped.fields[i];
            const auto name = f.field->ident ? f.field->ident->ident : std::string("an unnamed field");
            if (f.bits > 64) {
                continue;
            }
            if (f.is_enum) {
                // the width of the base type only, on the value widened to 64 bits (see encode_field_type)
                ebm::TypeBody wide_body;
                wide_body.kind = f.int_type->is_signed ? ebm::TypeKind::INT : ebm::TypeKind::UINT;
                MAYBE(wide_size, varint(64));
                wide_body.size(wide_size);
                EBMA_ADD_TYPE(wide_type, std::move(wide_body));
                EBM_CAST(widened, wide_type, refs[i].type, refs[i].target);
                MAYBE(check, make_int_range_check(ctx, widened, wide_type, f.bits, f.int_type->is_signed, refs[i].def_ref, name, ctx.state().get_current_function_id()));
                append(block, check);
            }
            else {
                MAYBE(check, make_int_range_check(ctx, refs[i].target, refs[i].type, f.bits, f.int_type->is_signed, refs[i].def_ref, name, ctx.state().get_current_function_id()));
                append(block, check);
            }
        }
        append(block, holder_def);
        auto pack_fields = [&](bool little) -> expected<ebm::StatementRef> {
            auto shifts = mapped_shifts(mapped, little);
            std::optional<ebm::ExpressionRef> packed;
            for (size_t i = 0; i < mapped.fields.size(); i++) {
                EBMU_UINT_TYPE(field_unsigned_t, mapped.fields[i].bits);
                EBMU_INT_LITERAL(shift, shifts[i]);
                MAYBE(mask, get_max_value_expr(ctx, field_unsigned_t));
                EBM_CAST(as_unsigned, field_unsigned_t, refs[i].type, refs[i].target);
                EBM_CAST(widened, holder_t, field_unsigned_t, as_unsigned);
                // a value out of the range of the field must not reach the next one
                EBM_BINARY_OP(masked, ebm::BinaryOp::bit_and, holder_t, widened, mask);
                EBM_BINARY_OP(shifted, ebm::BinaryOp::left_shift, holder_t, masked, shift);
                if (packed) {
                    EBM_BINARY_OP(combined, ebm::BinaryOp::bit_or, holder_t, *packed, shifted);
                    packed = combined;
                }
                else {
                    packed = shifted;
                }
            }
            EBM_ASSIGNMENT(assign, holder, *packed);
            return assign;
        };
        MAYBE(byte_order, ctx.state().get_io_attribute(ebm::Endian(mapped.int_type->endian), false, bits));
        MAYBE(bit_order, mapped_bit_order(ctx, byte_order));
        MAYBE(pack, add_endian_specific(ctx, bit_order, [&] { return pack_fields(true); }, [&] { return pack_fields(false); }));
        append(block, pack);
        ebm::IOData io_desc = make_io_data(cur_encdec.encoder_input_def, refs.back().def_ref, holder, holder_t, byte_order, ebm::Size{});
        MAYBE_VOID(write, ctx.get_encoder_converter().encode_int_type(io_desc, mapped.int_type, holder));
        EBM_WRITE_DATA(write_ref, std::move(io_desc));
        append(block, write_ref);
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    // `x :T(input = data)` (ADR 0070): data is an earlier [n]u8 or [..]u8 field in the same list of
    // statements, and length is n when n is an integer field there too
    struct BytesSource {
        std::shared_ptr<ast::Field> data;
        std::shared_ptr<ast::Field> length;
    };

    // encode: x is written into new bytes before `at`, the first of data and its length
    struct FromBytesPlan {
        size_t at = 0;
        std::shared_ptr<ast::Field> field;
        BytesSource source;
    };

    expected<std::vector<FromBytesPlan>> plan_from_bytes(ConverterContext& ctx, const ast::IndentBlock& block);
    expected<void> encode_from_bytes(ConverterContext& ctx, ebm::Block& out, const FromBytesPlan& plan);

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::IndentBlock>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::BLOCK;
        ebm::Block block_body;
        const auto _scope = ctx.state().set_current_block(&block_body);
        // A block is the lexical scope of `input.endian = ...`; restore on the way out so
        // one format's endian does not carry over to whatever is converted next.
        const auto _endian = ctx.state().scoped_endian();
        MAYBE(variant_alt, handle_variant_alternative(ctx, node->struct_type));
        const auto struct_bits = ctx.state().enter_struct_bits(variant_alt.has_value());
        // config.type of a format: its fields are one integer, read at the first field and
        // written at the last one
        const auto generate_type = ctx.state().get_current_generate_type();
        const bool may_map = generate_type != GenerateType::Normal && node->struct_type && node->struct_type->type_map &&
                             ast::as<ast::Format>(node->struct_type->base.lock());
        std::optional<MappedFormat> mapped;
        bool mapping_decided = false;
        size_t mapped_index = 0;
        MAYBE(from_bytes, plan_from_bytes(ctx, *node));
        if (generate_type == GenerateType::Encode) {
            MAYBE(peek_checks, find_peek_checks(*node));
            for (auto& check : peek_checks) {
                ctx.state().add_peek_check(std::move(check));
            }
        }
        auto for_each_node = [&]() -> expected<void> {
            for (size_t index = 0; index < node->elements.size(); index++) {
                auto& element = node->elements[index];
                if (generate_type == GenerateType::Encode) {
                    for (auto& plan : from_bytes) {
                        if (plan.at == index) {
                            const auto begin = block_body.container.size();
                            MAYBE_VOID(written, encode_from_bytes(ctx, block_body, plan));
                            ctx.state().mark_encode_checks(block_body, begin);
                        }
                    }
                }
                // decided after the input.endian and input.bit_order at the head of the format, and
                // before anything is read: a format read field by field may change the byte order
                if (may_map && !mapping_decided && !ast::as<ast::SpecifyOrder>(element) && !ast::as<ast::Metadata>(element) &&
                    !(ast::as<ast::Member>(element) && !ast::as<ast::Field>(element))) {
                    mapping_decided = true;
                    MAYBE(m, get_mapped_format(ctx, node));
                    mapped = std::move(m);
                }
                if (auto field = ast::as<ast::Field>(element)) {
                    if (field->is_state_variable) {
                        continue;
                    }
                    if (may_map) {
                        if (mapped) {
                            mapped_index++;
                            if (generate_type == GenerateType::Decode && mapped_index == 1) {
                                MAYBE(read, decode_mapped_format(ctx, *mapped));
                                append(block_body, read);
                            }
                            else if (generate_type == GenerateType::Encode && mapped_index == mapped->fields.size()) {
                                MAYBE(write, encode_mapped_format(ctx, *mapped));
                                append(block_body, write);
                            }
                            continue;
                        }
                    }
                }
                else if (ast::as<ast::Member>(element)) {
                    continue;
                }
                // A terminator field stored inline by a preceding array's fused
                // single-byte-sentinel decode loop must not emit its own read.
                // Decode pass only; encode still writes the terminator constant.
                if (ctx.state().get_current_generate_type() == ebm::GenerateType::Decode &&
                    ctx.state().is_decode_read_skipped(element)) {
                    continue;
                }
                MAYBE_VOID(assigned, append_field_argument_assigns(ctx, block_body, element));
                GuardScope guards;
                guards.hoist_all = must_hoist_all(ctx, element);
                ctx.state().set_pending_guard_scope(&guards);
                auto converted = ctx.convert_statement(element);
                ctx.state().set_pending_guard_scope(nullptr);
                if (!converted) {
                    return unexpect_error(std::move(converted.error()));
                }
                // not in a block of their own: the statement may define a variable for the rest
                const auto begin = block_body.container.size();
                MAYBE_VOID(checked, append_guard_checks(ctx, guards, block_body));
                append(block_body, *converted);
                if (is_only_check(ctx, element)) {
                    ctx.state().mark_encode_checks(block_body, begin);
                }
            }
            return {};
        };
        if (variant_alt) {
            for (auto& check : variant_alt->checks) {
                append(block_body, check);
            }
            auto set_self = ctx.state().set_self_ref(variant_alt->self_ref);
            if (variant_alt->deferred) {
                auto deferred = ctx.state().defer_arm_check(*variant_alt->deferred);
                MAYBE_VOID(ok, for_each_node());
            }
            else {
                MAYBE_VOID(ok, for_each_node());
            }
        }
        else {
            MAYBE_VOID(ok, for_each_node());
        }
        body.block(std::move(block_body));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::MatchBranch>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::MATCH_BRANCH;
        ebm::MatchBranch ebm_branch;
        EBMA_CONVERT_EXPRESSION(cond_ref, node->cond->expr);
        ebm_branch.condition = make_condition(cond_ref);

        ebm::StatementRef branch_body_block;
        if (node->then) {
            MAYBE(stmt_ref, convert_guarded_statement(ctx, node->then));
            branch_body_block = stmt_ref;
        }
        ebm_branch.body = branch_body_block;
        body.match_branch(std::move(ebm_branch));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Program>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::PROGRAM_DECL;

        ebm::Block program_body_block;
        const auto _scope = ctx.state().set_current_block(&program_body_block);
        for (auto& p : node->elements) {
            // Skip raw generic format templates — they have been monomorphized
            // into concrete clones that appear separately in program->elements.
            if (auto fmt = ast::as<ast::Format>(p)) {
                if (!fmt->type_parameters.empty()) {
                    continue;
                }
            }
            // In-language tests are run by src/core/nast; src2json already said so.
            if (ast::as<ast::Test>(p)) {
                continue;
            }
            EBMA_CONVERT_STATEMENT(stmt_ref, p);
            append(program_body_block, stmt_ref);
        }
        body.block(std::move(program_body_block));
        return {};
    }

    expected<ebm::StatementRef> StatementConverter::convert_struct_decl(const std::shared_ptr<ast::StructType>& node, ebm::TypeRef related_variant) {
        const auto _mode = ctx.state().set_current_generate_type(GenerateType::Normal);
        if (auto v = ctx.state().is_visited(node)) {
            return *v;
        }
        if (auto locked_base = node->base.lock()) {
            if (auto fmt = ast::as<ast::Format>(locked_base); fmt && !fmt->type_parameters.empty()) {
                return unexpect_error("cannot convert raw generic format '{}'; use with type arguments",
                                      fmt->ident ? fmt->ident->ident : "<anonymous>");
            }
            if (ast::as<ast::Format>(locked_base) || ast::as<ast::State>(locked_base)) {
                EBMA_CONVERT_STATEMENT(name_ref, locked_base);  // Convert the struct declaration
                ctx.state().add_visited_node(node, name_ref);
                return name_ref;
            }
            else if (ast::as<ast::MatchBranch>(locked_base) || ast::as<ast::If>(locked_base) || ast::as<ast::Import>(locked_base)) {
                ebm::StatementBody stmt;
                stmt.kind = ebm::StatementKind::STRUCT_DECL;
                MAYBE(name_ref, ctx.repository().new_statement_id());
                ctx.state().add_visited_node(node, name_ref);
                if (!is_nil(related_variant)) {
                    ctx.state().set_struct_variant_for_id(name_ref, related_variant);
                }
                MAYBE(struct_decl, ctx.get_statement_converter().convert_struct_decl({}, node, related_variant));
                if (auto props = struct_decl.properties()) {
                    for (auto& prop_ref : props->container) {
                        MAYBE(prop_stmt, ctx.repository().get_statement(prop_ref));
                        MAYBE(prop_decl, prop_stmt.body.property_decl());
                        prop_decl.parent_struct = to_weak(name_ref);
                    }
                }
                stmt.struct_decl(std::move(struct_decl));
                EBMA_ADD_STATEMENT(_, name_ref, std::move(stmt));
                return name_ref;
            }
            else {
                return unexpect_error("StructType base must be a Format or State :{}", node_type_to_string(locked_base->node_type));
            }
        }
        else {
            return unexpect_error("StructType has no base");
        }
    }

    // The struct of a branch is the base of If or MatchBranch
    static bool is_branch_struct(const std::shared_ptr<ast::StructType>& type) {
        const auto base = type ? type->base.lock() : nullptr;
        return ast::as<ast::MatchBranch>(base) || ast::as<ast::If>(base);
    }

    // The first field of a branch that is used by its name in the function
    static std::shared_ptr<ast::Field> used_branch_field(const std::shared_ptr<ast::Node>& node) {
        std::shared_ptr<ast::Field> found;
        auto visit = [&](auto&& self, const std::shared_ptr<ast::Node>& n) -> void {
            if (!n || found) {
                return;
            }
            if (ast::as<ast::Ident>(n)) {
                auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(n));
                auto def = base ? base->first->base.lock() : nullptr;
                if (auto field = ast::as<ast::Field>(def); field && is_branch_struct(field->belong_struct.lock())) {
                    found = ast::cast_to<ast::Field>(def);
                }
                return;
            }
            ast::traverse(n, [&](auto&& child) {
                self(self, child);
            });
        };
        visit(visit, node);
        return found;
    }

    expected<ebm::StructDecl> StatementConverter::convert_struct_decl(ebm::IdentifierRef name, const std::shared_ptr<ast::StructType>& node, ebm::TypeRef related_variant) {
        ebm::StructDecl struct_decl;
        struct_decl.name = name;
        struct_decl.is_recursive(node->recursive);
        if (node->bit_size) {
            struct_decl.is_fixed_size(true);
            struct_decl.size(get_size(*node->bit_size));
        }
        if (!is_nil(related_variant)) {
            struct_decl.has_related_variant(true);
            struct_decl.related_variant(related_variant);
        }
        if (auto locked = node->base.lock()) {
            if (auto member = ast::as<ast::Member>(locked)) {
                if (auto belong = member->belong.lock()) {
                    EBMA_CONVERT_STATEMENT(stmt_ref, belong);
                    struct_decl.has_parent(true);
                    struct_decl.parent_struct(to_weak(stmt_ref));
                }
            }
        }
        ebm::Block methods_block;
        ebm::Block properties_block;
        ebm::Block nested_types;
        const auto add_method = [&](const std::shared_ptr<ast::Member>& element) -> expected<void> {
            if (element->ident->ident == "encode" || element->ident->ident == "decode") {
                return {};
            }
            // Route through the visited cache (keyed by {node, generate_type}, here Normal)
            // so the same function isn't re-converted when this struct is built more than
            // once (e.g. an imported module reached both as IMPORT_MODULE and as a struct).
            ebm::StatementRef func_id;
            if (auto v = ctx.state().is_visited(element)) {
                if (!ctx.state().take_postponed_method(element)) {
                    append(methods_block, *v);
                    return {};
                }
                func_id = *v;
            }
            else {
                MAYBE(new_id, ctx.repository().new_statement_id());
                func_id = new_id;
                ctx.state().add_visited_node(element, func_id);
            }
            MAYBE(func_decl, ctx.get_statement_converter().convert_function_decl(func_id, ast::cast_to<ast::Function>(element), GenerateType::Normal, ebm::StatementRef{}));
            func_decl.attribute.is_user_defined(true);
            ebm::StatementBody func_decl_body;
            func_decl_body.kind = ebm::StatementKind::FUNCTION_DECL;
            func_decl_body.func_decl(std::move(func_decl));
            EBMA_ADD_STATEMENT(func_decl_ref, func_id, std::move(func_decl_body));
            append(methods_block, func_decl_ref);
            return {};
        };
        // A function in a branch belongs to the format: self is the format in it. So it is a
        // method of the format and not of the struct that holds the fields of the branch.
        // The fields of the branch are not there in another branch. A function outside of the
        // branches reads them with their getters, but inside of one the names are the fields.
        const bool is_branch = is_branch_struct(node);
        const auto add_methods_of_branches = [&](auto&& self, const std::shared_ptr<ast::Member>& element) -> expected<void> {
            auto field = ast::as<ast::Field>(element);
            auto branches = field ? ast::as<ast::StructUnionType>(field->field_type) : nullptr;
            if (!branches) {
                return {};
            }
            for (auto& branch : branches->structs) {
                for (auto& member : branch->fields) {
                    if (auto fn = ast::as<ast::Function>(member)) {
                        if (auto used = used_branch_field(fn->body)) {
                            return unexpect_error("fn {} in a branch uses {}, a field of a branch, which is not supported; declare the fn outside of the branch", fn->ident->ident, used->ident ? used->ident->ident : "<anonymous>");
                        }
                        MAYBE_VOID(added, add_method(member));
                    }
                    else {
                        MAYBE_VOID(nested, self(self, member));
                    }
                }
            }
            return {};
        };
        {
            const auto _mode = ctx.state().set_current_generate_type(GenerateType::Normal);
            for (auto& element : node->fields) {
                if (ast::as<ast::Field>(element)) {
                    EBMA_CONVERT_STATEMENT(stmt_ref, element);
                    MAYBE(stmt, ctx.repository().get_statement(stmt_ref));
                    if (stmt.body.kind == ebm::StatementKind::PROPERTY_DECL) {
                        append(properties_block, stmt_ref);
                        continue;
                    }
                    append(struct_decl.fields, stmt_ref);
                }
                else if (ast::as<ast::Format>(element) || ast::as<ast::Enum>(element) || ast::as<ast::State>(element)) {
                    EBMA_CONVERT_STATEMENT(stmt_ref, element);
                    append(nested_types, stmt_ref);
                }
                else if (ast::as<ast::Function>(element)) {
                    if (is_branch) {
                        continue;
                    }
                    MAYBE_VOID(added, add_method(element));
                }
                else {
                    return unexpect_error("Unsupported struct element type: {}", node_type_to_string(element->node_type));
                }
            }
            if (!is_branch) {
                for (auto& element : node->fields) {
                    MAYBE_VOID(added, add_methods_of_branches(add_methods_of_branches, element));
                }
            }
        }
        if (!methods_block.container.empty()) {
            struct_decl.has_functions(true);
            struct_decl.methods(std::move(methods_block));
        }
        if (!properties_block.container.empty()) {
            struct_decl.has_properties(true);
            struct_decl.properties(std::move(properties_block));
        }
        if (!nested_types.container.empty()) {
            struct_decl.has_nested_types(true);
            struct_decl.nested_types(std::move(nested_types));
        }
        return struct_decl;
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Format>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        if (ctx.state().get_current_generate_type() != GenerateType::Normal) {
            return unexpect_error("unexpected node type: {}", to_string(ctx.state().get_current_generate_type()));
        }
        body.kind = ebm::StatementKind::STRUCT_DECL;
        ebm::IdentifierRef name_ref;
        if (node->ident) {
            EBMA_ADD_IDENTIFIER(name_ref_, ctx.state().get_local_name(node->ident.get()));
            name_ref = name_ref_;
        }
        MAYBE(encoder_input, get_coder_input(ctx, true));
        MAYBE(decoder_input, get_coder_input(ctx, false));

        ebm::TypeBody struct_type_body;
        struct_type_body.kind = node->body->struct_type->recursive ? ebm::TypeKind::RECURSIVE_STRUCT : ebm::TypeKind::STRUCT;
        struct_type_body.id(to_weak(id));
        EBMA_ADD_TYPE(struct_type, std::move(struct_type_body));
        ebm::ExpressionBody self_expr_body;
        self_expr_body.kind = ebm::ExpressionKind::SELF;
        self_expr_body.type = struct_type;
        EBMA_ADD_EXPR(self_expr, std::move(self_expr_body));

        if (node->body->struct_type->recursive) {
            ctx.state().set_recursive_io_input_desc(encoder_input);
            ctx.state().set_recursive_io_input_desc(decoder_input);
        }

        auto set_self = ctx.state().set_format_self_ref(self_expr);

        auto get_type = [&](const std::shared_ptr<ast::Function>& fn, GenerateType typ) -> expected<ebm::TypeRef> {
            ebm::TypeBody b;
            b.kind = typ == GenerateType::Encode ? ebm::TypeKind::ENCODER_RETURN : ebm::TypeKind::DECODER_RETURN;
            EBMA_ADD_TYPE(fn_return, std::move(b));
            ebm::FuncTypeDesc fn_type;
            b.kind = ebm::TypeKind::FUNCTION;
            b.func_desc(ebm::FuncTypeDesc{});
            if (fn) {
                MAYBE(fn_type_body, ctx.get_type_converter().convert_function_type(fn->func_type));
                fn_type_body.func_desc()->return_type = fn_return;
                b = std::move(fn_type_body);
            }
            else {
                b.kind = ebm::TypeKind::FUNCTION;
                b.func_desc()->return_type = fn_return;
            }
            b.func_desc()->annotation(ebm::FuncTypeAnnotation::METHOD);
            auto& param = b.func_desc()->params;
            param.len = varint(param.len.value() + 1).value();
            param.container.insert(param.container.begin(), typ == GenerateType::Encode ? encoder_input : decoder_input);
            EBMA_ADD_TYPE(fn_typ, std::move(b));
            return fn_typ;
        };
        MAYBE(enc_id, ctx.repository().new_statement_id());
        MAYBE(dec_id, ctx.repository().new_statement_id());
        MAYBE(enc_type, get_type(node->encode_fn.lock(), GenerateType::Encode));
        MAYBE(dec_type, get_type(node->decode_fn.lock(), GenerateType::Decode));
        EBM_IDENTIFIER(encode, enc_id, enc_type);
        EBM_IDENTIFIER(decode, dec_id, dec_type);
        EBM_DEFINE_PARAMETER(writer, {}, encoder_input, false, enc_id);
        EBM_DEFINE_PARAMETER(reader, {}, decoder_input, false, dec_id);
        // TODO: strictly analyze state variable usage in ast
        StateVariables state_vars;
        for (auto& v : node->state_variables) {
            auto locked = v.lock();
            EBMA_CONVERT_TYPE(var_type, locked->field_type);
            EBMA_ADD_IDENTIFIER(var_name, locked->ident->ident);
            EBM_DEFINE_PARAMETER(enc_var, var_name, var_type, true, enc_id);
            EBM_DEFINE_PARAMETER(dec_var, var_name, var_type, true, dec_id);
            // related_function will be set later
            EBM_DEFINE_PARAMETER(prop_getter, var_name, var_type, true, {});
            EBM_DEFINE_PARAMETER(prop_setter, var_name, var_type, true, {});
            state_vars.emplace_back(StateVariable{
                .enc_var_def = enc_var_def,
                .enc_var_expr = enc_var,
                .dec_var_def = dec_var_def,
                .dec_var_expr = dec_var,
                .prop_get_var_def = prop_getter_def,
                .prop_get_var_expr = prop_getter,
                .prop_set_var_def = prop_setter_def,
                .prop_set_var_expr = prop_setter,
                .ast_field = locked,
            });
        }

        // Recorded before the bodies below are converted, on purpose: this is the only
        // way a caller can learn the encode/decode PARAMETER_DECLs of a format that is
        // still on the conversion stack (see the INVARIANT note on convert_statement).
        // `writer_def` / `reader_def` and each state var's enc_var_def / dec_var_def are
        // the very refs appended to FunctionDecl::params below, in the same order.
        ctx.state().add_format_encode_decode(
            node, id,
            encode, enc_type, writer, writer_def, encoder_input,
            decode, dec_type, reader, reader_def, decoder_input,
            state_vars);
        const auto _node = ctx.state().set_current_node(node);
        MAYBE(struct_decl, ctx.get_statement_converter().convert_struct_decl(name_ref, node->body->struct_type));

        auto handle = [&](ebm::StatementRef fn_ref, const std::shared_ptr<ast::Function>& fn, ebm::StatementRef coder_input, ebm::TypeRef coder_input_type, GenerateType typ) -> expected<void> {
            const auto _mode = ctx.state().set_current_generate_type(typ);
            const auto _input = ctx.state().enter_io_input_desc();
            ebm::FunctionDecl derived_fn;
            if (fn) {
                MAYBE(decl, ctx.get_statement_converter().convert_function_decl(fn_ref, fn, typ, coder_input));
                for (auto& st : state_vars) {
                    append(decl.params, typ == GenerateType::Encode ? st.enc_var_def : st.dec_var_def);
                }
                decl.attribute.is_user_defined(true);
                derived_fn = std::move(decl);
            }
            else {
                derived_fn.parent_format = to_weak(id);
                EBMA_ADD_IDENTIFIER(enc_name, typ == GenerateType::Encode ? "encode" : "decode");
                MAYBE(coder_return, get_coder_return(ctx, typ == GenerateType::Encode));
                derived_fn.name = enc_name;
                derived_fn.return_type = coder_return;
                append(derived_fn.params, coder_input);
                for (auto& st : state_vars) {
                    append(derived_fn.params, typ == GenerateType::Encode ? st.enc_var_def : st.dec_var_def);
                }
                const auto _func = ctx.state().set_current_function_id(fn_ref, coder_return);
                const auto _mut = ctx.state().enter_function_has_modified_self();
                const auto _mut_decls = ctx.state().enter_mutated_decls();
                EBMA_CONVERT_STATEMENT(body, node->body);
                ebm::Block fn_body_block;
                fn_body_block.container.reserve(2);
                append(fn_body_block, body);
                // tail return
                EBM_DEFAULT_VALUE(nil_value, coder_return);
                EBM_RETURN(ret_stmt, nil_value, fn_ref);
                append(fn_body_block, ret_stmt);
                EBM_BLOCK(fn_body_ref, std::move(fn_body_block));
                derived_fn.body = fn_body_ref;
                derived_fn.attribute.is_mutable(ctx.state().has_modified_self());
            }
            derived_fn.kind = typ == GenerateType::Encode ? ebm::FunctionKind::ENCODE : ebm::FunctionKind::DECODE;
            ebm::StatementBody b;
            b.kind = ebm::StatementKind::FUNCTION_DECL;
            b.func_decl(std::move(derived_fn));
            EBMA_ADD_STATEMENT(stmt, fn_ref, std::move(b));
            assert(stmt == fn_ref);
            MAYBE_VOID(_, rewrite_input_type_with_io_desc(ctx, coder_input_type, typ == GenerateType::Encode, ctx.state().get_current_io_input_desc()));
            return {};
        };
        MAYBE_VOID(ok1, handle(enc_id, node->encode_fn.lock(), writer_def, encoder_input, GenerateType::Encode));
        MAYBE_VOID(ok2, handle(dec_id, node->decode_fn.lock(), reader_def, decoder_input, GenerateType::Decode));
        struct_decl.has_encode_decode(true);
        struct_decl.encode_fn(enc_id);
        struct_decl.decode_fn(dec_id);
        body.struct_decl(std::move(struct_decl));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Enum>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::ENUM_DECL;
        ebm::EnumDecl ebm_enum_decl;
        EBMA_ADD_IDENTIFIER(name_ref, ctx.state().get_local_name(node->ident.get()));
        ebm_enum_decl.name = name_ref;
        if (node->base_type) {
            EBMA_CONVERT_TYPE(base_type_ref, node->base_type);
            ebm_enum_decl.base_type = base_type_ref;
        }
        for (auto& member : node->members) {
            EBMA_CONVERT_STATEMENT(ebm_enum_member_ref, member);
            append(ebm_enum_decl.members, ebm_enum_member_ref);
        }
        body.enum_decl(std::move(ebm_enum_decl));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::EnumMember>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        ebm::EnumMemberDecl ebm_enum_member_decl;
        EBMA_CONVERT_STATEMENT(enum_decl_ref, node->belong.lock());
        ebm_enum_member_decl.enum_decl = to_weak(enum_decl_ref);
        EBMA_ADD_IDENTIFIER(member_name_ref, node->ident->ident);
        ebm_enum_member_decl.name = member_name_ref;
        if (node->value) {
            EBMA_CONVERT_EXPRESSION(value_expr_ref, node->value);
            ebm_enum_member_decl.value = value_expr_ref;
        }
        if (node->str_literal) {
            MAYBE(decoded_str, decode_base64(node->str_literal));
            EBMA_ADD_STRING(str_ref, decoded_str);
            ebm_enum_member_decl.string_repr = str_ref;
        }
        body.kind = ebm::StatementKind::ENUM_MEMBER_DECL;
        body.enum_member_decl(std::move(ebm_enum_member_decl));
        return {};
    }

    // The fields that `fn decode()` stores as a whole before it does anything else with them.
    // Their old values cannot be seen, so there is no need to put the value of a new object first.
    // Only the statements at the top of the body are looked at: a store in a branch or in a loop
    // may not happen.
    static std::set<const ast::Node*> fields_stored_first(const std::shared_ptr<ast::Function>& decode) {
        std::set<const ast::Node*> stored;
        std::set<const ast::Node*> used;
        const auto format = decode->belong.lock();
        bool use_all = false;
        std::set<const ast::Node*> seen;
        std::function<void(const std::shared_ptr<ast::Node>&)> look = [&](const std::shared_ptr<ast::Node>& n) {
            if (!n || use_all || !seen.insert(n.get()).second) {
                return;
            }
            if (ast::as<ast::Return>(n)) {
                use_all = true;  // what comes after it may not run
                return;
            }
            if (auto ident = ast::as<ast::Ident>(n)) {
                if (auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(n))) {
                    auto target = base->first->base.lock();
                    used.insert(target.get());
                    if (auto fn = ast::as<ast::Function>(target); fn && fn->belong.lock() == format) {
                        use_all = true;  // a method can use any field
                        return;
                    }
                }
            }
            ast::traverse(n, [&](auto&& child) { look(child); });
        };
        for (auto& statement : decode->body->elements) {
            auto assign = ast::as<ast::Binary>(statement);
            auto left = assign && assign->op == ast::BinaryOp::assign ? ast::as<ast::Ident>(assign->left) : nullptr;
            if (left) {
                look(assign->right);
                auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(assign->left));
                auto target = base ? base->first->base.lock() : nullptr;
                if (auto field = ast::as<ast::Field>(target); field && !use_all && !used.contains(target.get())) {
                    stored.insert(target.get());
                }
            }
            else {
                look(statement);
            }
            if (use_all) {
                break;
            }
        }
        return stored;
    }

    // A `fn decode()` of the user starts from the values of a new object, also when the object
    // was decoded before: it can read a field that it did not store yet (`value = value | x`),
    // add to a vector (`items[items.length] = x`), or store a field only in a branch.
    // (The decoder made from the fields stores each field where it reads it.)
    static expected<void> append_initial_values(ConverterContext& ctx, ebm::Block& block, const std::shared_ptr<ast::Function>& decode) {
        auto format = ast::as<ast::Format>(decode->belong.lock());
        if (!format) {
            return unexpect_error("decode function does not belong to a format");
        }
        const auto stored_first = fields_stored_first(decode);
        for (auto& member : format->body->struct_type->fields) {
            auto field = ast::as<ast::Field>(member);
            if (!field || field->is_state_variable || stored_first.contains(member.get())) {
                continue;
            }
            if (ast::as<ast::UnionType>(field->field_type)) {
                continue;  // a name for the members of the arms; the field of the union itself is another one
            }
            if (!field->ident && !ast::as<ast::StructUnionType>(field->field_type)) {
                continue;  // no statement can store it
            }
            MAYBE(field_id, ctx.state().is_visited(member, GenerateType::Normal));
            auto self_ref = ctx.state().get_self_ref_for_id(field_id);
            if (!self_ref) {
                return unexpect_error("no expression for the field {} of the format of a decode function", field->ident ? field->ident->ident : "(no name)");
            }
            MAYBE(field_expr, ctx.repository().get_expression(*self_ref));
            const auto field_type = field_expr.body.type;
            EBM_DEFAULT_VALUE(initial, field_type);
            EBM_ASSIGNMENT(store, *self_ref, initial);
            append(block, store);
        }
        return {};
    }

    expected<void> StatementConverter::declare_function_params(ebm::StatementRef func_id, const std::shared_ptr<ast::Function>& node) {
        if (ctx.state().get_function_params(func_id)) {
            return {};  // declared at a call that came before the body
        }
        std::vector<ebm::StatementRef> params;
        params.reserve(node->parameters.size());
        for (auto& param : node->parameters) {
            EBMA_ADD_IDENTIFIER(param_name_ref, param->ident->ident);
            EBMA_CONVERT_TYPE(param_type_ref, param->field_type);
            EBM_DEFINE_PARAMETER(param_ref, param_name_ref, param_type_ref, false, func_id);
            params.push_back(param_ref_def);
            ctx.state().add_visited_node(param, param_ref_def);
        }
        ctx.state().set_function_params(func_id, std::move(params));
        return {};
    }

    // Decides the id of a method at a call of it. The body is converted with its format, so that
    // the fields that it uses are there, whatever the order of the formats is.
    expected<void> StatementConverter::prepare_method_call(const std::shared_ptr<ast::Function>& node) {
        auto parent = node->belong.lock();
        if (!parent || node->ident->ident == "encode" || node->ident->ident == "decode" || ctx.state().is_visited(node)) {
            return {};
        }
        EBMA_CONVERT_STATEMENT(parent_ref, parent);
        if (ctx.state().is_visited(node)) {
            return {};
        }
        // the format is being converted, and has not come to this method
        MAYBE(func_id, ctx.repository().new_statement_id());
        ctx.state().add_visited_node(node, func_id);
        ctx.state().add_postponed_method(node);
        return declare_function_params(func_id, node);
    }

    expected<ebm::FunctionDecl> StatementConverter::convert_function_decl(ebm::StatementRef func_id, const std::shared_ptr<ast::Function>& node, GenerateType typ, ebm::StatementRef coder_input_ref) {
        ebm::FunctionDecl func_decl;
        if (auto parent = node->belong.lock()) {
            auto n = ctx.state().set_current_generate_type(GenerateType::Normal);
            EBMA_CONVERT_STATEMENT(parent_ref, parent);
            func_decl.parent_format = ebm::WeakStatementRef{parent_ref};
            func_decl.kind = node->is_cast ? ebm::FunctionKind::CAST : ebm::FunctionKind::METHOD;
        }
        else {
            func_decl.kind = ebm::FunctionKind::NORMAL;
        }
        EBMA_ADD_IDENTIFIER(name_ref, ctx.state().get_local_name(node->ident.get()));
        func_decl.name = name_ref;
        if (typ == GenerateType::Encode || typ == GenerateType::Decode) {
            MAYBE(coder_return, get_coder_return(ctx, typ == GenerateType::Encode));
            func_decl.return_type = coder_return;
            append(func_decl.params, coder_input_ref);
        }
        else {
            if (node->return_type) {
                EBMA_CONVERT_TYPE(return_type_ref, node->return_type);
                func_decl.return_type = return_type_ref;
            }
            else {
                EBMU_VOID_TYPE(void_);
                func_decl.return_type = void_;
            }
        }
        const auto _mode = ctx.state().set_current_generate_type(typ);
        const auto _func = ctx.state().set_current_function_id(func_id, func_decl.return_type);
        const auto _mut = ctx.state().enter_function_has_modified_self();
        const auto _mut_decls = ctx.state().enter_mutated_decls();
        if (typ == GenerateType::Normal) {
            ctx.state().set_function_of_id(func_id, node);
        }
        const auto* fail_reason = typ == GenerateType::Normal ? ctx.state().get_fail_reason(node.get()) : nullptr;
        const auto _can_fail = ctx.state().set_current_function_can_fail(fail_reason != nullptr);
        if (fail_reason) {
            EBMA_ADD_STRING(reason, *fail_reason);
            func_decl.attribute.can_fail(true);
            func_decl.fail_reason(reason);
        }
        MAYBE_VOID(declared, declare_function_params(func_id, node));
        for (auto& param_ref : *ctx.state().get_function_params(func_id)) {
            append(func_decl.params, param_ref);
        }
        EBMA_CONVERT_STATEMENT(fn_body, node->body);
        if (typ != GenerateType::Normal) {
            // tail return
            EBM_DEFAULT_VALUE(nil_value, func_decl.return_type);
            EBM_RETURN(ret_stmt, nil_value, func_id);
            ebm::Block fn_body_block;
            if (typ == GenerateType::Decode) {
                MAYBE_VOID(initialized, append_initial_values(ctx, fn_body_block, node));
            }
            append(fn_body_block, fn_body);
            append(fn_body_block, ret_stmt);
            EBM_BLOCK(fn_body_ref, std::move(fn_body_block));
            fn_body = fn_body_ref;
        }
        else if (fail_reason && (!node->return_type || ast::as<ast::VoidType>(node->return_type))) {
            // success is a value in some languages, so the end of the body returns too
            EBM_RETURN(ret_stmt, {}, func_id);
            ebm::Block fn_body_block;
            append(fn_body_block, fn_body);
            append(fn_body_block, ret_stmt);
            EBM_BLOCK(fn_body_ref, std::move(fn_body_block));
            fn_body = fn_body_ref;
        }
        func_decl.attribute.is_mutable(ctx.state().has_modified_self());
        // ADR 0034: record which parameters were mutated so codegen can borrow the rest.
        for (auto& param_ref : func_decl.params.container) {
            if (!ctx.state().is_decl_mutated(param_ref)) {
                continue;
            }
            MAYBE(pst, ctx.repository().get_statement(param_ref));
            MAYBE(pd, pst.body.param_decl());
            pd.is_mutated(1);
        }
        func_decl.body = fn_body;
        return func_decl;
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Function>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::FUNCTION_DECL;
        const auto _mode = ctx.state().set_current_generate_type(GenerateType::Normal);
        // The first call of the function can be in a branch
        const auto _self = ctx.state().set_self_ref(ctx.state().get_format_self_ref());
        if (auto self_ = ctx.state().get_self_ref()) {
            MAYBE(func_type, ctx.get_type_converter().convert_function_type(node->func_type));
            EBMA_ADD_TYPE(fn_type, std::move(func_type));
            EBM_IDENTIFIER(name_ref, id, fn_type);
            EBM_MEMBER_ACCESS(self_fn_access, fn_type, *self_, name_ref);
            ctx.state().set_self_ref_for_id(id, self_fn_access);
        }
        MAYBE(decl, convert_function_decl(id, node, GenerateType::Normal, {}));
        decl.attribute.is_user_defined(true);
        body.func_decl(std::move(decl));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Metadata>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::METADATA;
        ebm::Metadata ebm_metadata;
        EBMA_ADD_IDENTIFIER(name_ref, node->name);
        ebm_metadata.name = name_ref;
        for (auto& value : node->values) {
            EBMA_CONVERT_EXPRESSION(value_expr_ref, value);
            append(ebm_metadata.values, value_expr_ref);
        }
        body.metadata(std::move(ebm_metadata));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::ScopedStatement>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        MAYBE(variant_alt, handle_variant_alternative(ctx, node->struct_type));
        if (variant_alt) {
            const auto struct_bits = ctx.state().enter_struct_bits(true);
            ebm::Block block_body;
            for (auto& check : variant_alt->checks) {
                append(block_body, check);
            }
            auto set_self = ctx.state().set_self_ref(variant_alt->self_ref);
            MAYBE_VOID(assigned, append_field_argument_assigns(ctx, block_body, node->statement));
            // the checks of the statement's own expressions belong into this arm, after the checks above
            auto convert = [&]() -> expected<ebm::StatementRef> {
                return convert_guarded_statement(ctx, node->statement);
            };
            std::optional<ebm::StatementRef> converted;
            if (variant_alt->deferred) {
                auto deferred = ctx.state().defer_arm_check(*variant_alt->deferred);
                MAYBE(stmt_ref, convert());
                converted = stmt_ref;
            }
            else {
                MAYBE(stmt_ref, convert());
                converted = stmt_ref;
            }
            append(block_body, *converted);
            body.kind = ebm::StatementKind::BLOCK;
            body.block(std::move(block_body));
            return {};
        }
        else {
            expected<void> result;
            ast::visit(node->statement, [&](auto&& n) {
                using T = typename futils::helper::template_instance_of_t<std::decay_t<decltype(node->statement)>, std::shared_ptr>::template param_at<0>;
                result = convert_statement_impl(n, id, body);
            });
            return result;
        }
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::State>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::STRUCT_DECL;
        ebm::StructDecl state_decl;
        EBMA_ADD_IDENTIFIER(name_ref, ctx.state().get_local_name(node->ident.get()));
        state_decl.name = name_ref;
        ebm::Block state_body_block;
        for (auto& element : node->body->elements) {
            EBMA_CONVERT_STATEMENT(stmt_ref, element);
            append(state_body_block, stmt_ref);
        }
        state_decl.fields = std::move(state_body_block);
        body.struct_decl(std::move(state_decl));
        return {};
    }

    expected<ebm::StatementBody> with_io_changed(ConverterContext& ctx, ebm::WeakStatementRef* parent_io_def, ebm::ExpressionRef sub_byte_io, ebm::StatementRef sub_byte_io_def, ebm::TypeRef new_input_type, bool is_enc, auto&& do_io) {
        // this changed io_.[encoder|decoder]_input[def] are used in [encode|decode]_field_type
        MAYBE(io_, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
        auto& original = (is_enc ? io_.encoder_input : io_.decoder_input);
        auto& original_def = (is_enc ? io_.encoder_input_def : io_.decoder_input_def);
        auto& original_type = (is_enc ? io_.encoder_input_type : io_.decoder_input_type);
        auto io_changed = futils::helper::defer([&, original, original_def, original_type] {
            (is_enc ? io_.encoder_input : io_.decoder_input) = original;
            (is_enc ? io_.encoder_input_def : io_.decoder_input_def) = original_def;
            (is_enc ? io_.encoder_input_type : io_.decoder_input_type) = original_type;
        });
        *parent_io_def = to_weak(original_def);
        original = sub_byte_io;
        original_def = sub_byte_io_def;
        original_type = new_input_type;
        return do_io();
    }

    // `:"<"` in `fn decode()` or `fn encode()`: read and compare it, or write it. It is not a
    // field of the format, so the bytes that are read go to a local buffer.
    expected<ebm::StatementBody> convert_literal_in_function(ConverterContext& ctx, const std::shared_ptr<ast::Field>& node, bool is_enc) {
        auto literal = ast::as<ast::StrLiteralType>(node->field_type);
        if (!literal || node->ident || node->arguments) {
            return unexpect_error("field {}: a field in a function is not supported, except for a string literal without a name and arguments", node->ident ? node->ident->ident : "(no name)");
        }
        if (is_enc) {
            return ctx.get_encoder_converter().encode_field_type(node->field_type, {}, nullptr, ctx.state().get_current_function_id());
        }
        if (ctx.state().get_current_generate_type() != GenerateType::Decode) {
            return unexpect_error("a string literal is read or written only in a function for decode or encode");
        }
        EBMA_CONVERT_TYPE(buffer_type, node->field_type);
        EBM_DEFAULT_VALUE(empty, buffer_type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(buffer, buffer_type, empty);
        MAYBE(read, ctx.get_decoder_converter().decode_field_type(node->field_type, buffer, nullptr, ctx.state().get_current_function_id()));
        EBMA_ADD_STATEMENT(read_ref, std::move(read));
        ebm::Block block;
        append(block, buffer_def);
        append(block, read_ref);
        ebm::StatementBody body;
        body.kind = ebm::StatementKind::BLOCK;
        body.block(std::move(block));
        return body;
    }

    expected<ebm::ExpressionRef> is_one_of_arguments(ConverterContext& ctx, ast::Field& node, ebm::ExpressionRef target) {
        ebm::ExpressionRef eq;
        for (auto& argument : node.arguments->arguments) {
            EBMA_CONVERT_EXPRESSION(cond, argument);
            MAYBE(one, ctx.get_expression_converter().convert_equal(target, cond));
            if (is_nil(eq)) {
                eq = one;
            }
            else {
                EBMU_BOOL_TYPE(bool_type);
                EBM_BINARY_OP(ored, ebm::BinaryOp::logical_or, bool_type, eq, one);
                eq = ored;
            }
        }
        return eq;
    }

    // `x :T(a, b)`: x is one of them, as in a branch of a match.
    // `x :[n]T(a, b)`: every element of x is one of them if they are values for an element.
    // Arrays and strings are compared with the whole of x.
    expected<ebm::StatementRef> assert_field_arguments(ConverterContext& ctx, ast::Field& node, ebm::ExpressionRef field_ref) {
        auto one_of = [&](ebm::ExpressionRef target) -> expected<ebm::StatementRef> {
            MAYBE(eq, is_one_of_arguments(ctx, node, target));
            auto field_stmt = ctx.state().is_visited(std::shared_ptr<ast::Node>(std::shared_ptr<ast::Node>(), &node), GenerateType::Normal);  // keyed by the pointer
            return assert_statement(ctx, eq, field_stmt ? *field_stmt : ebm::StatementRef{});
        };
        auto array = ast::as<ast::ArrayType>(node.field_type);
        if (!array) {
            return one_of(field_ref);
        }
        size_t whole = 0;
        for (auto& argument : node.arguments->arguments) {
            auto type = argument->expr_type;
            if (auto range = ast::as<ast::RangeType>(type)) {
                type = range->base_type;
            }
            if (ast::as<ast::ArrayType>(type) || ast::as<ast::StrLiteralType>(type) || ast::as<ast::RegexLiteralType>(type)) {
                whole++;
            }
        }
        if (whole == node.arguments->arguments.size()) {
            return one_of(field_ref);
        }
        if (whole != 0) {
            return unexpect_error("field {}: values for an element and values for the whole array cannot be used together as arguments", node.ident ? node.ident->ident : "(no name)");
        }
        EBMA_CONVERT_TYPE(element_type, array->element_type);
        EBM_ARRAY_SIZE(array_size, field_ref);
        EBM_COUNTER_LOOP_START(i);
        EBM_INDEX(element, element_type, field_ref, i);
        MAYBE(check, one_of(element));
        EBM_COUNTER_LOOP_END(loop_stmt, i, array_size, check);
        return loop_stmt;
    }

    std::string name_with_format(const ast::Field& field) {
        std::string name = field.ident ? field.ident->ident : "(anonymous)";
        if (auto belong = field.belong.lock(); belong && belong->ident) {
            name = belong->ident->ident + "." + name;
        }
        return name;
    }

    ebm::StatementRef field_decl_of(ConverterContext& ctx, const ast::Field& field) {
        // keyed by the pointer: a shared_ptr that does not own it is enough
        auto ref = ctx.state().is_visited(std::shared_ptr<ast::Node>(std::shared_ptr<ast::Node>(), const_cast<ast::Field*>(&field)), GenerateType::Normal);
        return ref ? *ref : ebm::StatementRef{};
    }

    // `read`, and an error if it left a part of the subrange: a rest means that the .bgn lacks a
    // field, and an encode of what was read could not write it back. See ADR 0060.
    expected<ebm::StatementRef> require_whole_subrange_read(ConverterContext& ctx, const ast::Field& field, ebm::StatementRef io_ref, ebm::StatementRef read) {
        EBMU_COUNTER_TYPE(counter_type);
        EBMU_BOOL_TYPE(bool_type);
        EBMU_INT_LITERAL(zero, 0);
        EBM_GET_REMAINING_BYTES(remaining, ebm::StreamType::INPUT, io_ref);
        EBM_BINARY_OP(has_rest, ebm::BinaryOp::not_equal, bool_type, remaining, zero);
        EBMA_ADD_STRING(message, "the subrange has more data than was read");
        EBM_ERROR_REPORT(report, message, {}, ebm::ErrorKind::INVALID, field_decl_of(ctx, field));
        // in a block: ebm2c takes the body of an `if` as a scope of its own
        ebm::Block report_block;
        append(report_block, report);
        EBM_BLOCK(report_ref, std::move(report_block));
        EBM_IF_STATEMENT(check, has_rest, report_ref, {});
        ebm::Block block;
        append(block, read);
        append(block, check);
        EBM_BLOCK(block_ref, std::move(block));
        return block_ref;
    }

    // An encode function writes front to back and has no place for data at an offset. The write
    // stays behind the error: ebm2c makes the function that frees the field from it.
    expected<ebm::StatementRef> refuse_encode_at_offset(ConverterContext& ctx, const ast::Field& field) {
        const auto name = name_with_format(field);
        futils::wrap::cerr_wrap() << std::format("{}:{}: warning: encode of \"{}\" always fails: a subrange with an offset cannot be written yet\n",
                                                 ctx.state().get_source_file(field.loc.file), field.loc.line, name);
        EBMA_ADD_STRING(message, "a subrange with an offset cannot be written yet");
        EBM_ERROR_REPORT(report, message, {}, ebm::ErrorKind::UNSUPPORTED, field_decl_of(ctx, field));
        ebm::Block report_block;
        append(report_block, report);
        EBM_BLOCK(report_ref, std::move(report_block));
        // in an `if`: some languages refuse statements that are never reached
        EBM_BOOL_LITERAL(always, true);
        EBM_IF_STATEMENT(refusal, always, report_ref, {});
        return refusal;
    }

    // A format as a number of bytes is what its cast function gives, as for the length of an array
    static expected<ebm::ExpressionRef> format_as_byte_count(ConverterContext& ctx, ebm::ExpressionRef count) {
        MAYBE(expr, ctx.repository().get_expression(count));
        const auto count_type = expr.body.type;
        MAYBE(type, ctx.repository().get_type(count_type));
        if (type.body.kind != ebm::TypeKind::STRUCT && type.body.kind != ebm::TypeKind::RECURSIVE_STRUCT) {
            return count;
        }
        EBMU_COUNTER_TYPE(counter_type);
        EBM_CAST(casted, counter_type, count_type, count);
        return casted;
    }

    // input = input.map(f[, g]) (ADR 0068, A): the metadata "input.map" holds f and g
    static const ast::Metadata* find_input_map(const ast::Field& field) {
        if (!field.arguments) {
            return nullptr;
        }
        for (auto& meta : field.arguments->metadata) {
            if (meta->name == "input.map") {
                return meta.get();
            }
        }
        return nullptr;
    }

    static bool is_unsigned_int(const std::shared_ptr<ast::Type>& type, size_t bits) {
        auto i = ast::as<ast::IntType>(type);
        return i && !i->is_signed && i->bit_size && *i->bit_size == bits;
    }

    // The fn given to input.map. src2json has checked it (fn(b :u8, i :u64) -> u8 written before
    // the field, which uses only the fields before it and has no error()).
    static expected<void> check_map_function(ConverterContext& ctx, const ast::Field& field, const std::shared_ptr<ast::Expr>& given) {
        auto base = ast::as<ast::Ident>(given) ? ast::tool::lookup_base(ast::cast_to<ast::Ident>(given)) : std::nullopt;
        if (!base || !ast::as<ast::Function>(base->first->base.lock())) {
            return unexpect_error("{}:{}: field {}: input.map takes the name of a fn(b :u8, i :u64) -> u8",
                                  ctx.state().get_source_file(given->loc.file), given->loc.line, name_with_format(field));
        }
        return {};
    }

    // fn(byte, index) of input.map, index as u64
    static expected<ebm::ExpressionRef> call_map_function(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& fn_expr, ebm::ExpressionRef byte, ebm::ExpressionRef counter) {
        EBMU_U8(u8_type);
        EBMU_UINT_TYPE(u64_type, 64);
        EBMU_COUNTER_TYPE(counter_type);
        EBM_CAST(index, u64_type, counter_type, counter);
        EBMA_CONVERT_EXPRESSION(callee, fn_expr);
        MAYBE(params, resolve_callee_params(ctx, callee));
        ebm::CallDesc call;
        call.callee = callee;
        const ebm::ExpressionRef call_args[] = {byte, index};
        const ebm::TypeRef arg_types[] = {u8_type, u64_type};
        for (size_t k = 0; k < 2; k++) {
            ebm::StatementRef param{};
            if (params && k < params->size()) {
                param = (*params)[k];
            }
            EBM_AS_ARG_PARAM(as_arg, arg_types[k], call_args[k], param);
            append(call.arguments, as_arg);
        }
        EBM_CALL(called, u8_type, std::move(call));
        return called;
    }

    // decode: the bytes read into the field are replaced by a new array of f(byte, index), also
    // with the zero-copy options (ADR 0068).
    // encode: g(byte, index) is written for each byte; the field itself is not changed.
    static expected<ebm::StatementBody> map_field_bytes(ConverterContext& ctx, const std::shared_ptr<ast::Field>& field, const ast::Metadata& map, bool is_enc,
                                                         ebm::ExpressionRef field_ref, ebm::StatementRef def_ref,
                                                         std::function<expected<ebm::StatementBody>(ebm::ExpressionRef)> io) {
        const auto name = name_with_format(*field);
        auto array = ast::as<ast::ArrayType>(field->field_type) ? ast::cast_to<ast::ArrayType>(field->field_type) : nullptr;
        if (!array || !is_unsigned_int(array->element_type, 8)) {
            return unexpect_error("{}:{}: field {}: input.map is for [n]u8 and [..]u8; other types are not supported yet",
                                  ctx.state().get_source_file(field->loc.file), field->loc.line, name);
        }
        for (auto& v : map.values) {
            MAYBE_VOID(checked, check_map_function(ctx, *field, v));
        }
        ebm::Block block;
        if (is_enc) {
            if (map.values.size() < 2) {
                EBMA_ADD_STRING(message, "input.map has no function of encode");
                EBM_ERROR_REPORT(report, message, {}, ebm::ErrorKind::UNSUPPORTED, field_decl_of(ctx, *field));
                ebm::Block report_block;
                append(report_block, report);
                EBM_BLOCK(report_ref, std::move(report_block));
                // in an `if`: some languages refuse statements that are never reached
                EBM_BOOL_LITERAL(always, true);
                EBM_IF_STATEMENT(refusal, always, report_ref, {});
                append(block, refusal);
                MAYBE(write, io(field_ref));
                EBMA_ADD_STATEMENT(write_ref, std::move(write));
                append(block, write_ref);
            }
            else {
                auto g = map.values[1];
                MAYBE(write, ctx.get_encoder_converter().encode_mapped_bytes(array, field_ref, field, def_ref, [&](ebm::ExpressionRef byte, ebm::ExpressionRef index) {
                    return call_map_function(ctx, g, byte, index);
                }));
                EBMA_ADD_STATEMENT(write_ref, std::move(write));
                append(block, write_ref);
            }
        }
        else {
            MAYBE(read, io(field_ref));
            EBMA_ADD_STATEMENT(read_ref, std::move(read));
            append(block, read_ref);
            MAYBE(field_stmt, ctx.repository().get_statement(def_ref));
            MAYBE(field_decl, field_stmt.body.field_decl());
            const auto field_type = field_decl.field_type;
            MAYBE(type_body, ctx.repository().get_type(field_type));
            EBMU_U8(u8_type);
            EBM_DEFAULT_VALUE(init, field_type);
            EBM_DEFINE_ANONYMOUS_VARIABLE(mapped, field_type, init);
            append(block, mapped_def);
            EBM_ARRAY_SIZE(size, field_ref);
            EBM_COUNTER_LOOP_START(i);
            EBM_INDEX(byte, u8_type, field_ref, i);
            MAYBE(called, call_map_function(ctx, map.values[0], byte, i));
            ebm::StatementRef put;
            if (type_body.body.kind == ebm::TypeKind::VECTOR) {
                EBM_APPEND(appended, mapped, called);
                put = appended;
            }
            else {
                EBM_INDEX(slot, u8_type, mapped, i);
                EBM_ASSIGNMENT(assigned, slot, called);
                put = assigned;
            }
            ebm::Block loop_body;
            append(loop_body, put);
            EBM_BLOCK(loop_body_ref, std::move(loop_body));
            EBM_COUNTER_LOOP_END(loop, i, size, loop_body_ref);
            append(block, loop);
            EBM_ASSIGNMENT(store, field_ref, mapped);
            append(block, store);
        }
        ebm::StatementBody body;
        body.kind = ebm::StatementKind::BLOCK;
        body.block(std::move(block));
        return body;
    }

    static std::shared_ptr<ast::Field> field_named_by(const std::shared_ptr<ast::Expr>& expr) {
        auto ident = ast::as<ast::Ident>(expr) ? ast::cast_to<ast::Ident>(expr) : nullptr;
        if (!ident) {
            return nullptr;
        }
        auto base = ast::tool::lookup_base(ident);
        if (!base || base->second) {
            return nullptr;
        }
        auto field = ast::as<ast::Field>(base->first->base.lock()) ? ast::cast_to<ast::Field>(base->first->base.lock()) : nullptr;
        if (!field || field->is_state_variable) {
            return nullptr;
        }
        return field;
    }

    static expected<std::optional<BytesSource>> bytes_source_of(ConverterContext& ctx, const ast::Field& field) {
        if (!field.arguments || !field.arguments->sub_byte_expr) {
            return std::nullopt;
        }
        const auto& expr = field.arguments->sub_byte_expr;
        const auto at = std::format("{}:{}", ctx.state().get_source_file(expr->loc.file), expr->loc.line);
        const auto name = name_with_format(field);
        auto data = field_named_by(expr);
        auto array = data ? ast::as<ast::ArrayType>(data->field_type) : nullptr;
        if (!data || data->belong.lock() != field.belong.lock() || !array || !is_unsigned_int(array->element_type, 8)) {
            return unexpect_error("{}: field {}: `input = {}` is not supported: it takes the name of an earlier [n]u8 or [..]u8 field of the same format",
                                  at, name, ast::tool::source_text(expr));
        }
        if (data->belong_struct.lock() != field.belong_struct.lock()) {
            return unexpect_error("{}: field {}: `input = {}` is not supported yet: the field and {} are not in the same branch",
                                  at, name, ast::tool::source_text(expr), data->ident ? data->ident->ident : "(no name)");
        }
        BytesSource source{.data = data};
        if (auto length = field_named_by(array->length); length && ast::as<ast::IntType>(length->field_type)) {
            if (length->belong_struct.lock() != field.belong_struct.lock()) {
                return unexpect_error("{}: field {}: `input = {}` is not supported yet: the length of {} is a field in another branch",
                                      at, name, ast::tool::source_text(expr), data->ident ? data->ident->ident : "(no name)");
            }
            source.length = length;
        }
        return source;
    }

    // Whether the encode of a format changes its object: it has a field read from bytes, or a field
    // of a format that has one (ADR 0070)
    static bool encode_changes_format(const std::shared_ptr<ast::Format>& format, std::set<const ast::Format*>& visiting);

    static bool encode_changes_field(const ast::Field& field, std::set<const ast::Format*>& visiting) {
        if (field.arguments && field.arguments->sub_byte_expr) {
            return true;
        }
        auto type = field.field_type;
        while (auto array = ast::as<ast::ArrayType>(type)) {
            type = array->element_type;
        }
        if (auto ident = ast::as<ast::IdentType>(type)) {
            type = ident->base.lock();
        }
        if (auto st = ast::as<ast::StructType>(type)) {
            if (auto format = ast::as<ast::Format>(st->base.lock())) {
                return encode_changes_format(ast::cast_to<ast::Format>(st->base.lock()), visiting);
            }
        }
        return false;
    }

    static bool encode_changes_format(const std::shared_ptr<ast::Format>& format, std::set<const ast::Format*>& visiting) {
        if (!format || !visiting.insert(format.get()).second) {
            return false;
        }
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || found || ast::as<ast::Function>(node) || ast::as<ast::Format>(node) || ast::as<ast::Type>(node)) {
                return;
            }
            if (auto field = ast::as<ast::Field>(node)) {
                found = !field->is_state_variable && encode_changes_field(*field, visiting);
                return;
            }
            ast::traverse(node, walk);
        };
        ast::traverse(format->body, walk);
        return found;
    }

    // input.offset or input.bit_offset written in the type or the arguments of the field (not in a
    // format it reads, where the position is that of the bytes), or nullptr
    const char* direct_input_position(const ast::Field& field) {
        const char* found = nullptr;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (found || !node || ast::as<ast::Format>(node) || ast::as<ast::StructType>(node)) {
                return;
            }
            if (auto io = ast::as<ast::IOOperation>(node)) {
                if (io->method == ast::IOMethod::input_offset) {
                    found = "input.offset";
                }
                else if (io->method == ast::IOMethod::input_bit_offset) {
                    found = "input.bit_offset";
                }
            }
            ast::traverse(node, walk);
        };
        walk(field.field_type);
        walk(field.arguments);
        return found;
    }

    expected<std::vector<FromBytesPlan>> plan_from_bytes(ConverterContext& ctx, const ast::IndentBlock& block) {
        std::vector<FromBytesPlan> plans;
        std::map<const ast::Field*, const ast::Field*> taken;  // data -> the field read from it
        auto index_of = [&](const ast::Node* target) -> std::optional<size_t> {
            for (size_t i = 0; i < block.elements.size(); i++) {
                if (block.elements[i].get() == target) {
                    return i;
                }
            }
            return std::nullopt;
        };
        for (size_t i = 0; i < block.elements.size(); i++) {
            auto field = ast::as<ast::Field>(block.elements[i]) ? ast::cast_to<ast::Field>(block.elements[i]) : nullptr;
            if (!field || field->is_state_variable) {
                continue;
            }
            MAYBE(source, bytes_source_of(ctx, *field));
            if (!source) {
                continue;
            }
            const auto& expr = field->arguments->sub_byte_expr;
            const auto at_text = std::format("{}:{}", ctx.state().get_source_file(expr->loc.file), expr->loc.line);
            const auto name = name_with_format(*field);
            const auto data_name = source->data->ident ? source->data->ident->ident : std::string("(no name)");
            auto data_at = index_of(source->data.get());
            if (!data_at || *data_at > i) {
                return unexpect_error("{}: field {}: `input = {}` is not supported: {} is not before the field in the same statements",
                                      at_text, name, ast::tool::source_text(expr), data_name);
            }
            if (auto position = direct_input_position(*field)) {
                return unexpect_error("{}: field {}: `input = {}` is not supported with {} in the field itself: it is not decided which input it counts in",
                                      at_text, name, ast::tool::source_text(expr), position);
            }
            size_t at = *data_at;
            if (source->length) {
                auto length_at = index_of(source->length.get());
                if (!length_at) {
                    return unexpect_error("{}: field {}: `input = {}` is not supported yet: the length of {} is not in the same statements",
                                          at_text, name, ast::tool::source_text(expr), data_name);
                }
                at = std::min(at, *length_at);
            }
            if (auto [it, inserted] = taken.emplace(source->data.get(), field.get()); !inserted) {
                return unexpect_error("{}: field {}: `input = {}` is not supported: {} is already the input of {}, and an encode could not tell which of them makes it",
                                      at_text, name, ast::tool::source_text(expr), data_name, it->second->ident ? it->second->ident->ident : "(no name)");
            }
            for (size_t j = at; j < i; j++) {
                if (ast::as<ast::SpecifyOrder>(block.elements[j])) {
                    return unexpect_error("{}: field {}: `input = {}` is not supported yet: the byte order is changed between {} and the field",
                                          at_text, name, ast::tool::source_text(expr), data_name);
                }
            }
            plans.push_back(FromBytesPlan{.at = at, .field = field, .source = *source});
        }
        return plans;
    }

    // ADR 0070: x is written into new bytes, and only when that and the checks of the length have
    // passed are the length and data set; a failed encode leaves the object as it was.
    expected<void> encode_from_bytes(ConverterContext& ctx, ebm::Block& out, const FromBytesPlan& plan) {
        const auto& node = plan.field;
        const auto name = name_with_format(*node);
        MAYBE(def_ref, ctx.state().is_visited(node, GenerateType::Normal));
        MAYBE(def_id, ctx.state().get_self_ref_for_id(def_ref));
        MAYBE(data_ref, ctx.state().is_visited(plan.source.data, GenerateType::Normal));
        MAYBE(data_id, ctx.state().get_self_ref_for_id(data_ref));
        EBMU_U8(u8_type);
        EBMU_COUNTER_TYPE(counter_type);
        EBMU_BOOL_TYPE(bool_type);
        ebm::TypeBody vec_body;
        vec_body.kind = ebm::TypeKind::VECTOR;
        vec_body.element_type(u8_type);
        EBMA_ADD_TYPE(vec_type, std::move(vec_body));
        EBM_DEFAULT_VALUE(empty, vec_type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(bytes, vec_type, empty);
        append(out, bytes_def);
        {
            const bool decidable = node->bit_alignment != ast::BitAlignment::not_target &&
                                   node->bit_alignment != ast::BitAlignment::not_decidable;
            const auto field_bits = ctx.state().enter_field_bits(decidable ? size_t(node->bit_alignment) : 0);
            auto sr = ebm::SubByteRange{.range_type = ebm::SubByteRangeType::expression};
            sr.stream_type = ebm::StreamType::OUTPUT;
            sr.expression(bytes);
            MAYBE(sub_range_id, ctx.repository().new_statement_id());
            MAYBE(input_typ, get_coder_input(ctx, true));
            EBM_SUB_RANGE_INIT(init, input_typ, sub_range_id);
            EBM_DEFINE_ANONYMOUS_VARIABLE(sub_byte_io, input_typ, init);
            sr.io_ref = sub_byte_io_def;
            {
                MAYBE(io_, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
                ctx.state().add_propagated_io_input_desc_hierarchy(io_.encoder_input_type, input_typ);
            }
            const auto io_desc = ctx.state().enter_io_input_desc();
            MAYBE(write, with_io_changed(ctx, &sr.parent_io_ref, sub_byte_io, sub_byte_io_def, input_typ, true, [&]() -> expected<ebm::StatementBody> {
                ebm::Block w;
                if (node->arguments->arguments.size()) {
                    MAYBE(asserted, assert_field_arguments(ctx, *node, def_id));
                    append(w, asserted);
                }
                MAYBE(body, ctx.get_encoder_converter().encode_field_type(node->field_type, def_id, node, def_ref));
                EBMA_ADD_STATEMENT(body_ref, std::move(body));
                append(w, body_ref);
                ebm::StatementBody block;
                block.kind = ebm::StatementKind::BLOCK;
                block.block(std::move(w));
                return block;
            }));
            EBMA_ADD_STATEMENT(write_ref, std::move(write));
            sr.io_statement = write_ref;
            ebm::StatementBody range_body;
            range_body.kind = ebm::StatementKind::SUB_BYTE_RANGE;
            range_body.sub_byte_range(std::move(sr));
            EBMA_ADD_STATEMENT(range_ref, sub_range_id, std::move(range_body));
            MAYBE_VOID(rewritten, rewrite_input_type_with_io_desc(ctx, input_typ, true, ctx.state().get_current_io_input_desc()));
            append(out, range_ref);
        }
        auto refuse_if = [&](ebm::ExpressionRef cond, std::string message) -> expected<void> {
            EBMA_ADD_STRING(text, std::move(message));
            EBM_ERROR_REPORT(report, text, {}, ctx.state().failed_check_kind(), def_ref);
            ebm::Block report_block;
            append(report_block, report);
            EBM_BLOCK(report_ref, std::move(report_block));
            EBM_IF_STATEMENT(check, cond, report_ref, {});
            append(out, check);
            return {};
        };
        const auto data_name = plan.source.data->ident ? plan.source.data->ident->ident : std::string("(no name)");
        EBM_ARRAY_SIZE(size, bytes);
        MAYBE(data_stmt, ctx.repository().get_statement(data_ref));
        MAYBE(data_decl, data_stmt.body.field_decl());
        const auto data_type = data_decl.field_type;
        MAYBE(data_type_body, ctx.repository().get_type(data_type));
        const bool fixed = data_type_body.body.kind == ebm::TypeKind::ARRAY;
        if (fixed) {
            auto array = ast::as<ast::ArrayType>(plan.source.data->field_type);
            EBMA_CONVERT_EXPRESSION(fixed_len, array->length);
            MAYBE(fixed_expr, ctx.repository().get_expression(fixed_len));
            EBM_CAST(fixed_count, counter_type, fixed_expr.body.type, fixed_len);
            EBM_BINARY_OP(differs, ebm::BinaryOp::not_equal, bool_type, size, fixed_count);
            MAYBE_VOID(checked, refuse_if(differs, std::format("the bytes it is written to do not fit the length of {}", data_name)));
        }
        else if (auto array = ast::as<ast::ArrayType>(plan.source.data->field_type);
                 !plan.source.length && array->length && !ast::is_any_range(array->length)) {
            // a length this encode does not set ([n * 2]u8, a field of a union type): it is
            // checked here, before the object is changed, not at the write of data
            EBMA_CONVERT_EXPRESSION(length_now, array->length);
            MAYBE(length_expr, ctx.repository().get_expression(length_now));
            EBM_CAST(length_count, counter_type, length_expr.body.type, length_now);
            EBM_BINARY_OP(differs, ebm::BinaryOp::not_equal, bool_type, size, length_count);
            MAYBE_VOID(checked, refuse_if(differs, std::format("the bytes it is written to do not fit the length of {} ({}), which the encode does not set",
                                                               data_name, ast::tool::source_text(array->length))));
        }
        std::optional<ebm::StatementRef> set_length;
        if (plan.source.length) {
            MAYBE(length_ref, ctx.state().is_visited(plan.source.length, GenerateType::Normal));
            MAYBE(length_id, ctx.state().get_self_ref_for_id(length_ref));
            MAYBE(length_stmt, ctx.repository().get_statement(length_ref));
            MAYBE(length_decl, length_stmt.body.field_decl());
            const auto length_type = length_decl.field_type;
            MAYBE(max_value, get_max_value_expr(ctx, length_type));
            EBM_CAST(limit, counter_type, length_type, max_value);
            EBM_BINARY_OP(too_long, ebm::BinaryOp::greater, bool_type, size, limit);
            MAYBE_VOID(checked, refuse_if(too_long, std::format("the bytes it is written to are longer than {} can hold",
                                                                plan.source.length->ident ? plan.source.length->ident->ident : "the length")));
            EBM_CAST(casted, length_type, counter_type, size);
            EBM_ASSIGNMENT(assigned, length_id, casted);
            set_length = assigned;
        }
        // the length first: the bytes are moved into data in some languages
        if (set_length) {
            append(out, *set_length);
        }
        if (fixed) {
            // into an array of its own, then the whole: the array of data can be one that a
            // language does not change in place (the bytes of Python)
            EBM_DEFAULT_VALUE(array_init, data_type);
            EBM_DEFINE_ANONYMOUS_VARIABLE(copy, data_type, array_init);
            append(out, copy_def);
            EBM_COUNTER_LOOP_START(i);
            EBM_INDEX(from, u8_type, bytes, i);
            EBM_INDEX(to, u8_type, copy, i);
            EBM_ASSIGNMENT(copied, to, from);
            ebm::Block loop_body;
            append(loop_body, copied);
            EBM_BLOCK(loop_body_ref, std::move(loop_body));
            EBM_COUNTER_LOOP_END(loop, i, size, loop_body_ref);
            append(out, loop);
            EBM_ASSIGNMENT(stored, data_id, copy);
            append(out, stored);
        }
        else {
            EBM_ASSIGNMENT(stored, data_id, bytes);
            append(out, stored);
        }
        ctx.state().mark_function_has_modified_self();
        return {};
    }

    // `next == value.tag` in front of the field that is written next after `next :u8(input.peek = true)`
    // (ADR 0088). If one of the ways on which an earlier field was the next one was taken, it holds.
    static expected<ebm::StatementRef> check_peeked_value(ConverterContext& ctx, const PeekCheck& check) {
        EBMU_BOOL_TYPE(bool_type);
        // an enum as an integer that holds more than the width of the field
        auto as_int = [&](const ast::Field& field, ebm::ExpressionRef value, ebm::TypeRef type) -> expected<ebm::ExpressionRef> {
            MAYBE(type_body, ctx.repository().get_type(type));
            if (type_body.body.kind != ebm::TypeKind::ENUM) {
                return value;
            }
            MAYBE(int_type, peek_int_type(*check.peek));
            ebm::TypeBody wide_body;
            wide_body.kind = int_type->is_signed ? ebm::TypeKind::INT : ebm::TypeKind::UINT;
            MAYBE(wide_size, varint(64));
            wide_body.size(wide_size);
            EBMA_ADD_TYPE(wide_type, std::move(wide_body));
            EBM_CAST(widened, wide_type, type, value);
            return widened;
        };
        auto decl_of = [&](const std::shared_ptr<ast::Field>& field) -> expected<std::pair<ebm::StatementRef, ebm::TypeRef>> {
            MAYBE(def_ref, ctx.state().is_visited(field, GenerateType::Normal));
            MAYBE(def, ctx.repository().get_statement(def_ref));
            MAYBE(decl, def.body.field_decl());
            return std::pair{def_ref, decl.field_type};
        };
        MAYBE(peek_decl, decl_of(check.peek));
        MAYBE(peek_value, ctx.state().get_self_ref_for_id(peek_decl.first));
        MAYBE(next_decl, decl_of(check.next[0]));
        MAYBE(next_value, ctx.state().get_self_ref_for_id(next_decl.first));
        std::string text = (check.peek->ident ? check.peek->ident->ident : "(no name)") + " == " + (check.next[0]->ident ? check.next[0]->ident->ident : "(no name)");
        for (size_t i = 1; i < check.next.size(); i++) {
            MAYBE(inner_decl, decl_of(check.next[i]));
            EBM_IDENTIFIER(member, inner_decl.first, inner_decl.second);
            EBM_MEMBER_ACCESS(access, inner_decl.second, next_value, member);
            next_value = access;
            next_decl = inner_decl;
            text += "." + (check.next[i]->ident ? check.next[i]->ident->ident : std::string("(no name)"));
        }
        const auto* peek_order = ctx.state().get_written_order(peek_decl.first);
        const auto* next_order = ctx.state().get_written_order(next_decl.first);
        MAYBE(int_type, peek_int_type(*check.peek));
        if (*int_type->bit_size > 8 &&
            (!peek_order || !next_order || peek_order->endian() != next_order->endian() ||
             (peek_order->endian() == ebm::Endian::dynamic && get_id(*peek_order->dynamic_ref()) != get_id(*next_order->dynamic_ref())))) {
            return unexpect_error("field {}: (input.peek = ...) is not supported here: the next field {} may have another byte order; write the byte order in both types, like ub16",
                                  name_with_format(*check.peek), name_with_format(*check.next.back()));
        }
        ebm::ExpressionRef condition;
        for (auto& way : check.already_written) {
            ebm::ExpressionRef taken;
            for (auto& [cond, holds] : way) {
                EBMA_CONVERT_EXPRESSION(one, cond);
                if (!holds) {
                    EBM_UNARY_OP(negated, ebm::UnaryOp::logical_not, bool_type, one);
                    one = negated;
                }
                if (is_nil(taken)) {
                    taken = one;
                    continue;
                }
                EBM_BINARY_OP(both, ebm::BinaryOp::logical_and, bool_type, taken, one);
                taken = both;
            }
            if (is_nil(condition)) {
                condition = taken;
                continue;
            }
            EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, condition, taken);
            condition = either;
        }
        // no cast of two values of the same enum
        auto left = peek_value;
        auto right = next_value;
        if (get_id(peek_decl.second) != get_id(next_decl.second)) {
            MAYBE(left_int, as_int(*check.peek, peek_value, peek_decl.second));
            MAYBE(right_int, as_int(*check.next.back(), next_value, next_decl.second));
            left = left_int;
            right = right_int;
        }
        MAYBE(equal, ctx.get_expression_converter().convert_equal(left, right));
        if (is_nil(condition)) {
            condition = equal;
        }
        else {
            EBM_BINARY_OP(either, ebm::BinaryOp::logical_or, bool_type, condition, equal);
            condition = either;
        }
        EBMA_ADD_STRING(check_text, cut_check_text(std::move(text)));
        MAYBE(assertion, assert_statement(ctx, condition, peek_decl.first, check_text));
        EBM_LENGTH_CHECK(marked, ebm::LengthCheckType::PEEK_VALUE, left, right, peek_decl.first, ctx.state().get_current_function_id(), assertion);
        return marked;
    }

    expected<ebm::StatementBody> convert_field_serialize(ConverterContext& ctx, const std::shared_ptr<ast::Field>& node, ebm::StatementRef id) {
        std::shared_ptr<ast::IntType> peeked;
        if (is_peek_field(*node)) {
            MAYBE(type, peek_int_type(*node));
            peeked = type;
        }
        ebm::StatementBody body;
        const bool is_enc = ctx.state().get_current_generate_type() == GenerateType::Encode;
        if (!is_enc) {
            ctx.state().mark_function_has_modified_self();
        }
        else {
            // data and its length are made again from a field read from bytes (ADR 0070)
            std::set<const ast::Format*> visiting;
            if (encode_changes_field(*node, visiting)) {
                ctx.state().mark_function_has_modified_self();
            }
        }
        // bit_alignment is where the field ends. The end of whole bytes is also their start.
        const bool decidable = node->bit_alignment != ast::BitAlignment::not_target &&
                               node->bit_alignment != ast::BitAlignment::not_decidable;
        const auto field_bits = ctx.state().enter_field_bits(decidable ? size_t(node->bit_alignment) : 0);
        if (ast::as<ast::Function>(node->belong.lock())) {
            return convert_literal_in_function(ctx, node, is_enc);
        }
        MAYBE(def_ref, ctx.state().is_visited(node, GenerateType::Normal));
        MAYBE(def_id, ctx.state().get_self_ref_for_id(def_ref));
        std::optional<ebm::StatementRef> assert_stmt;
        std::optional<ebm::SubByteRange> sub_range;
        ebm::StatementRef sub_range_id = id;
        std::vector<ebm::StatementRef> sub_range_checks;
        auto field_io = [&](ebm::ExpressionRef target) -> expected<ebm::StatementBody> {
            if (peeked) {
                if (is_enc) {
                    // nothing is written: the next field has the check
                    MAYBE(order, ctx.state().get_io_attribute(ebm::Endian(peeked->endian), peeked->is_signed, *peeked->bit_size));
                    ctx.state().set_written_order(def_ref, order);
                    return make_block({});
                }
                return ctx.get_decoder_converter().decode_peeked_field(peeked, target, node, def_ref);
            }
            if (is_enc) {
                MAYBE(body, ctx.get_encoder_converter().encode_field_type(node->field_type, target, node, def_ref));
                return body;
            }
            else {
                MAYBE(body, ctx.get_decoder_converter().decode_field_type(node->field_type, target, node, def_ref));
                return body;
            }
        };
        const auto input_map = find_input_map(*node);
        auto do_io = [&] -> expected<ebm::StatementBody> {
            if (input_map) {
                return map_field_bytes(ctx, node, *input_map, is_enc, def_id, def_ref, field_io);
            }
            return field_io(def_id);
        };
        MAYBE(border, check_trailing_repeat_border(ctx, node, is_enc));
        if (node->arguments && node->arguments->arguments.size()) {
            MAYBE(assert_, assert_field_arguments(ctx, *node, def_id));
            assert_stmt = assert_;
            if (border) {
                ebm::Block both;
                append(both, *border);
                append(both, assert_);
                EBM_BLOCK(both_ref, std::move(both));
                assert_stmt = both_ref;
            }
        }
        if (node->arguments && (node->arguments->sub_byte_length || node->arguments->sub_byte_expr)) {
            auto sr = ebm::SubByteRange{.range_type = ebm::SubByteRangeType::bytes};
            sr.stream_type = is_enc ? ebm::StreamType::OUTPUT : ebm::StreamType::INPUT;
            if (node->arguments->sub_byte_length) {
                if (auto range = ast::as<ast::Range>(node->arguments->sub_byte_length); range && (range->start || range->end)) {
                    return unexpect_error("field {}: the length of a subrange is a number of bytes or `..`; a range with a bound has no meaning there", name_with_format(*node));
                }
                EBMA_CONVERT_EXPRESSION(written_len, node->arguments->sub_byte_length);
                MAYBE(len, format_as_byte_count(ctx, written_len));
                ebm::ExpressionRef written_offset;
                if (node->arguments->sub_byte_begin) {
                    sr.range_type = ebm::SubByteRangeType::seek_bytes;
                    EBMA_CONVERT_EXPRESSION(offset, node->arguments->sub_byte_begin);
                    written_offset = offset;
                    MAYBE(offset_count, format_as_byte_count(ctx, offset));
                    sr.offset(offset_count);
                }
                if (is_enc && ast::as<ast::Range>(node->arguments->sub_byte_length)) {
                    // `..` is no number; the encode fails before it comes to the write
                    EBMU_INT_LITERAL(zero, 0);
                    len = zero;
                }
                sr.length(len);
                if (!is_enc) {
                    MAYBE(length_check, reject_negative_length(ctx, written_len, field_decl_of(ctx, *node)));
                    if (length_check) {
                        sub_range_checks.push_back(*length_check);
                    }
                    if (sr.offset()) {
                        MAYBE(offset_check, reject_negative_length(ctx, written_offset, field_decl_of(ctx, *node)));
                        if (offset_check) {
                            sub_range_checks.push_back(*offset_check);
                        }
                    }
                }
            }
            else {
                // `input = data` (ADR 0070)
                MAYBE(source, bytes_source_of(ctx, *node));
                if (is_enc) {
                    // written before data, at the head of the statements (encode_from_bytes)
                    ebm::StatementBody empty;
                    empty.kind = ebm::StatementKind::BLOCK;
                    empty.block(ebm::Block{});
                    return empty;
                }
                sr.range_type = ebm::SubByteRangeType::expression;
                EBMA_CONVERT_EXPRESSION(data, node->arguments->sub_byte_expr);
                sr.expression(data);
            }
            if (is_enc && sr.range_type == ebm::SubByteRangeType::seek_bytes) {
                MAYBE(refusal, refuse_encode_at_offset(ctx, *node));
                sub_range_checks.push_back(refusal);
            }
            if (assert_stmt || !sub_range_checks.empty()) {  // outer statement exists, so use its own id instead
                MAYBE(own_id, ctx.repository().new_statement_id());
                sub_range_id = own_id;
            }
            MAYBE(input_typ, get_coder_input(ctx, is_enc));
            EBM_SUB_RANGE_INIT(init, input_typ, sub_range_id);
            if (is_enc) {
                MAYBE(field, ctx.repository().get_statement(def_ref));
                MAYBE(field_decl, field.body.field_decl());
                field_decl.has_range(true);
                field_decl.range_statement(to_weak(sub_range_id));
            }
            EBM_DEFINE_ANONYMOUS_VARIABLE(sub_byte_io, input_typ, init);
            sr.io_ref = sub_byte_io_def;
            sub_range = sr;
            {
                MAYBE(io_, ctx.state().get_format_encode_decode(ctx.state().get_current_node()));
                auto parent_input_type = is_enc ? io_.encoder_input_type : io_.decoder_input_type;
                ctx.state().add_propagated_io_input_desc_hierarchy(parent_input_type, input_typ);
            }
            const bool read_at_offset = !is_enc && sub_range->range_type == ebm::SubByteRangeType::seek_bytes;
            if (read_at_offset) {
                // the companion of the offset holds the whole input (ADR 0061)
                ctx.state().get_current_io_input_desc().has_absolute_offset(true);
                ctx.state().need_propagate_io_input_desc();
            }
            const auto io_desc = ctx.state().enter_io_input_desc();
            if (read_at_offset) {
                ctx.state().get_current_io_input_desc().has_absolute_offset(true);
            }
            MAYBE(subrange_body, with_io_changed(ctx, &sub_range->parent_io_ref, sub_byte_io, sub_byte_io_def, input_typ, is_enc, do_io));
            EBMA_ADD_STATEMENT(io_stmt, std::move(subrange_body));
            // `subrange(.., offset)` says where it starts, not where it ends
            if (!is_enc && !ast::as<ast::Range>(node->arguments->sub_byte_length)) {
                MAYBE(whole, require_whole_subrange_read(ctx, *node, sub_byte_io_def, io_stmt));
                io_stmt = whole;
            }
            sub_range->io_statement = io_stmt;
            body.kind = ebm::StatementKind::SUB_BYTE_RANGE;
            body.sub_byte_range(*sub_range);
            MAYBE_VOID(ok, rewrite_input_type_with_io_desc(ctx, input_typ, is_enc, ctx.state().get_current_io_input_desc()));
        }
        else {
            MAYBE(body_, do_io());
            body = std::move(body_);
        }
        if (assert_stmt || !sub_range_checks.empty()) {
            ebm::StatementRef inner;
            if (body.kind == ebm::StatementKind::SUB_BYTE_RANGE) {
                EBMA_ADD_STATEMENT(inner_, sub_range_id, std::move(body));
                inner = inner_;
            }
            else {
                EBMA_ADD_STATEMENT(inner_, std::move(body));
                inner = inner_;
            }
            ebm::Block with_assert;
            for (auto& check : sub_range_checks) {
                append(with_assert, check);
            }
            if (is_enc && assert_stmt) {
                append(with_assert, *assert_stmt);
                ctx.state().mark_encode_checks(with_assert, with_assert.container.size() - 1);
            }
            append(with_assert, inner);
            if (!is_enc && assert_stmt) {
                append(with_assert, *assert_stmt);
            }
            body.kind = ebm::StatementKind::BLOCK;
            body.block(std::move(with_assert));
        }
        if (is_enc) {
            ebm::Block with_peek;
            for (auto& check : ctx.state().get_peek_checks(node.get())) {
                MAYBE(checked, check_peeked_value(ctx, check));
                append(with_peek, checked);
            }
            if (!with_peek.container.empty()) {
                EBMA_ADD_STATEMENT(inner, std::move(body));
                append(with_peek, inner);
                return make_block(std::move(with_peek));
            }
        }
        return body;
    }

    // Whether the value of a definition refers to the defined name, directly or through
    // the values of other definitions. Such a name gets no type from the typing pass.
    bool refers_to_itself(const ast::Ident* defined, const std::shared_ptr<ast::Node>& value, std::set<const ast::Node*>& visited) {
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || found) {
                return;
            }
            if (auto ident = ast::as<ast::Ident>(node)) {
                auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(node));
                if (base && !base->second) {
                    auto definition = base->first;
                    if (definition.get() == defined) {
                        found = true;
                        return;
                    }
                    auto binary = ast::as<ast::Binary>(definition->base.lock());
                    if (binary && (binary->op == ast::BinaryOp::define_assign || binary->op == ast::BinaryOp::const_assign) &&
                        visited.insert(binary).second) {
                        walk(binary->right);
                    }
                }
                return;
            }
            ast::traverse(node, walk);
        };
        walk(value);
        return found;
    }

    // A named argument that changes nothing in the generated code must not pass in silence
    void warn_ignored_field_arguments(ConverterContext& ctx, const ast::Field& field) {
        if (!field.arguments) {
            return;
        }
        const auto name = name_with_format(field);
        const auto at = std::format("{}:{}", ctx.state().get_source_file(field.loc.file), field.loc.line);
        auto& cerr = futils::wrap::cerr_wrap();
        std::set<std::string_view> warned;  // the typing pass adds an argument each time it visits the field
        for (auto& meta : field.arguments->metadata) {
            if (meta->name == "input.map") {  // ADR 0068, read by convert_field_serialize
                continue;
            }
            if (warned.insert(meta->name).second) {
                cerr << std::format("{}: warning: unknown argument \"{}\" of field \"{}\" is ignored\n", at, meta->name, name);
            }
        }
        if (field.arguments->type_map) {
            cerr << std::format("{}: warning: argument \"config.type\" of field \"{}\" is known but not supported yet, the field keeps its own type\n", at, name);
        }
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Field>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        auto set_self_ref = [&](ebm::ExpressionRef self_ref, ebm::TypeRef type_ref) -> expected<void> {
            if (auto self = ctx.state().get_self_ref()) {
                EBM_IDENTIFIER(ident_expr, id, type_ref);
                ebm::ExpressionBody self_body;
                self_body.kind = ebm::ExpressionKind::MEMBER_ACCESS;
                self_body.type = type_ref;
                self_body.base(*self);
                self_body.member(ident_expr);
                EBMA_ADD_EXPR(self_expr, self_ref, std::move(self_body));
                ctx.state().set_self_ref_for_id(id, self_expr);
            }
            else {
                ebm::ExpressionBody ident;
                ident.kind = ebm::ExpressionKind::IDENTIFIER;
                ident.type = type_ref;
                ident.id(to_weak(id));
                EBMA_ADD_EXPR(self_expr, self_ref, std::move(ident));
                ctx.state().set_self_ref_for_id(id, self_expr);
            }
            return {};
        };
        if (auto union_type = ast::as<ast::UnionType>(node->field_type)) {
            if (ctx.state().get_current_generate_type() != GenerateType::Normal) {
                return unexpect_error("Property declaration is only allowed in normal generate type");
            }
            MAYBE(body_, convert_property_decl(node));
            body = std::move(body_);
            MAYBE(self_ref, ctx.repository().new_expression_id());
            MAYBE_VOID(ok, set_self_ref(self_ref, body_.property_decl()->property_type));
        }
        else if (!node->is_state_variable && ctx.state().get_current_generate_type() != GenerateType::Normal) {
            MAYBE(body_, convert_field_serialize(ctx, node, id));
            body = std::move(body_);
        }
        else {
            body.kind = ebm::StatementKind::FIELD_DECL;
            ebm::FieldDecl field_decl;
            if (node->ident) {
                EBMA_ADD_IDENTIFIER(field_name_ref, node->ident->ident);
                field_decl.name = field_name_ref;
            }
            // self_ref is maybe IDENTIFIER or MEMBER_ACCESS
            MAYBE(self_ref, ctx.repository().new_expression_id());
            auto temporary = ctx.state().set_self_ref(self_ref);
            EBMA_CONVERT_TYPE(type_ref, node->field_type, node);
            field_decl.field_type = type_ref;
            field_decl.is_state_variable(node->is_state_variable);
            if (auto locked = node->belong_struct.lock(); locked && node->belong.lock()) {
                // A field in a function other than encode/decode: its struct is the body of the
                // function, and nothing reads or writes it.
                if (auto fn = ast::as<ast::Function>(locked->base.lock())) {
                    return unexpect_error(
                        "{}: field {} in fn {} is not supported: only encode and decode read or write a field; "
                        "use `{} := <expression>` for a local value, or put the field in the format",
                        std::format("{}:{}", ctx.state().get_source_file(node->loc.file), node->loc.line),
                        node->ident ? node->ident->ident : std::string("(no name)"),
                        fn->ident ? fn->ident->ident : std::string("(no name)"),
                        node->ident ? node->ident->ident : std::string("x"));
                }
                MAYBE(parent_member_ref, ctx.get_statement_converter().convert_struct_decl(locked));
                field_decl.parent_struct = to_weak(parent_member_ref);
            }
            warn_ignored_field_arguments(ctx, *node);
            body.field_decl(std::move(field_decl));
            temporary.execute();
            MAYBE_VOID(ok, set_self_ref(self_ref, type_ref));
        }
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::ExplicitError>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::ERROR_REPORT;
        ebm::ErrorReport error_report;
        MAYBE(decoded, decode_base64(node->message));
        EBMA_ADD_STRING(message_str_ref, decoded);
        error_report.message = message_str_ref;
        for (auto& arg : node->base->arguments) {
            EBMA_CONVERT_EXPRESSION(arg_expr_ref, arg);
            append(error_report.arguments, arg_expr_ref);
        }
        error_report.kind = ctx.state().failed_check_kind();
        error_report.related_field = to_weak(ctx.state().get_current_function_id());
        body.error_report(std::move(error_report));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Import>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        // An import is generate-type-independent. Pin to Normal so the imported
        // program (and its functions) are converted/cached once, rather than once
        // per Normal/Encode/Decode context (the visited cache is keyed by generate_type).
        const auto _mode = ctx.state().set_current_generate_type(GenerateType::Normal);
        body.kind = ebm::StatementKind::IMPORT_MODULE;
        ebm::ImportDecl import_decl;
        EBMA_ADD_STRING(module_name_ref, node->path);
        import_decl.path = module_name_ref;
        EBMA_CONVERT_STATEMENT(program, node->import_desc);
        import_decl.program = program;
        body.import_decl(std::move(import_decl));
        return {};
    }

    // Whether the initializer of a `::=` is a constant once an if or a match of constants is the
    // value of its chosen arm (constant_arm_value): `LIMIT ::= if WIDE: 8 else: 4` is a constant,
    // and so is a constant that is another such constant. A `:=` stays a variable even when its
    // value is a constant (`total := u16(0)`).
    static bool folds_to_constant(const std::shared_ptr<ast::Expr>& e, size_t depth = 0) {
        if (!e || depth > 64) {
            return false;
        }
        if (auto value = constant_arm_value(e)) {
            return folds_to_constant(value, depth + 1);
        }
        if (e->constant_level == ast::ConstantLevel::constant) {
            return true;
        }
        if (ast::as<ast::Ident>(e)) {
            auto found = ast::tool::lookup_base(ast::cast_to<ast::Ident>(e));
            auto def = found ? ast::as<ast::Binary>(found->first->base.lock()) : nullptr;
            return def && def->op == ast::BinaryOp::const_assign && folds_to_constant(def->right, depth + 1);
        }
        return false;
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::ImplicitYield>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        MAYBE(yield_stmt, ctx.state().get_current_yield_statement());
        MAYBE(stmt, ctx.repository().get_statement(yield_stmt));
        MAYBE(var_decl, stmt.body.var_decl());
        body.kind = ebm::StatementKind::YIELD;
        EBM_IDENTIFIER(temp_var, yield_stmt, var_decl.var_type);
        body.target(temp_var);
        EBMA_CONVERT_EXPRESSION(expr_ref, node->expr);
        body.value(expr_ref);
        return {};
    }

    expected<bool> has_self(ConverterContext& ctx, ebm::ExpressionRef expr_ref) {
        MAYBE(got, ctx.repository().get_expression(expr_ref));
        if (got.body.kind == ebm::ExpressionKind::SELF) {
            return true;
        }
        else if (got.body.kind == ebm::ExpressionKind::MEMBER_ACCESS) {
            MAYBE(base, got.body.base());
            return has_self(ctx, base);
        }
        else if (got.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, got.body.base());
            return has_self(ctx, base);
        }
        return false;
    }

    // ADR 0034: follow a store target to the root decl it ultimately writes to
    // (parameter / local / field), generalizing has_self's self detection.
    expected<std::optional<ebm::StatementRef>> mutation_root_decl(ConverterContext& ctx, ebm::ExpressionRef expr_ref) {
        MAYBE(got, ctx.repository().get_expression(expr_ref));
        if (got.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(wid, got.body.id());
            return std::optional<ebm::StatementRef>(from_weak(wid));
        }
        if (got.body.kind == ebm::ExpressionKind::MEMBER_ACCESS || got.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
            MAYBE(base, got.body.base());
            return mutation_root_decl(ctx, base);
        }
        return std::optional<ebm::StatementRef>{};
    }

    expected<void> may_mark_self_modified(ConverterContext& ctx, ebm::ExpressionRef target_ref) {
        MAYBE(target_has_self, has_self(ctx, target_ref));
        if (target_has_self) {
            ctx.state().mark_function_has_modified_self();
        }
        // ADR 0034: also record the root decl (parameter/local/field) being written,
        // so unmutated parameters can later be passed by borrow instead of owned.
        MAYBE(root, mutation_root_decl(ctx, target_ref));
        if (root) {
            ctx.state().mark_decl_mutated(*root);
        }
        return {};
    }

    // If `body` (a just-built ASSIGNMENT/APPEND) stores into `this.<field>`, rewrap
    // it as a FIELD_STORE marker whose lowered_statement holds the original store.
    // DOM generators visit the lowered store (output unchanged); streaming
    // generators (ebm2wuffs) emit `value` to a sink instead. See ADR 0032.
    expected<void> maybe_wrap_field_store(ConverterContext& ctx, ebm::StatementBody& body, ebm::ExpressionRef target_ref, ebm::ExpressionRef value_ref) {
        // Restrict to direct `this.<field-decl>` stores: a MEMBER_ACCESS whose
        // member resolves to a FIELD_DECL. Index/local/temp targets are skipped.
        auto field_opt = access_field<"member.body.id.id">(ctx.repository(), target_ref);
        auto field_decl = access_field<"field_decl">(ctx.repository(), field_opt);
        if (!field_opt || !field_decl) {
            return {};
        }
        MAYBE(self, has_self(ctx, target_ref));
        if (!self) {
            return {};
        }
        ebm::StatementBody lowered = body;  // copy original store (DOM fallback)
        MAYBE(sp_id, ctx.repository().new_statement_id());
        EBMA_ADD_STATEMENT(sp_ref, sp_id, std::move(lowered));
        ebm::FieldStoreDesc desc;
        desc.field = to_weak(*field_opt);
        desc.target = target_ref;
        desc.source = value_ref;
        desc.lowered_statement = ebm::LoweredStatementRef{sp_ref};
        ebm::StatementBody marker;
        marker.kind = ebm::StatementKind::FIELD_STORE;
        marker.field_store(desc);
        body = std::move(marker);
        return {};
    }

    // `target = value` between integers of different types (`len = val` with len :u64
    // and val :u8): the front end accepts it, so make the conversion explicit as the
    // binary operators and compound assignments do. Other kinds are left as they are.
    expected<ebm::ExpressionRef> cast_assigned_integer(ConverterContext& ctx, ebm::ExpressionRef target, ebm::ExpressionRef value) {
        MAYBE(target_expr, ctx.repository().get_expression(target));
        MAYBE(value_expr, ctx.repository().get_expression(value));
        auto target_type = target_expr.body.type;
        const auto from_type = value_expr.body.type;
        MAYBE(common, cast_to_common_type(ctx, value, from_type));
        value = common.first;
        const auto value_type = common.second;
        if (get_id(target_type) == get_id(value_type)) {
            return value;
        }
        auto is_integer = [&](ebm::TypeRef ref) -> expected<bool> {
            MAYBE(type, ctx.repository().get_type(ref));
            return type.body.kind == ebm::TypeKind::INT || type.body.kind == ebm::TypeKind::UINT || type.body.kind == ebm::TypeKind::USIZE;
        };
        MAYBE(target_is_integer, is_integer(target_type));
        MAYBE(value_is_integer, is_integer(value_type));
        if (!target_is_integer || !value_is_integer) {
            return value;
        }
        EBM_CAST(casted, target_type, value_type, value);
        return casted;
    }

    std::shared_ptr<ast::Expr> strip_paren(std::shared_ptr<ast::Expr> e);

    // The member of a union that a store goes to or through: `x = v`, `x[i] = v`, `x.y = v`, ...
    static std::shared_ptr<ast::Expr> union_member_of_store(std::shared_ptr<ast::Expr> target) {
        while (target) {
            target = strip_paren(target);
            if (auto index = ast::as<ast::Index>(target)) {
                target = index->expr;
                continue;
            }
            if ((ast::as<ast::Ident>(target) || ast::as<ast::MemberAccess>(target)) && ast::as<ast::UnionType>(target->expr_type)) {
                return target;
            }
            auto member = ast::as<ast::MemberAccess>(target);
            if (!member) {
                return nullptr;
            }
            target = member->target;
        }
        return nullptr;
    }

    // Whether a value of type `value` can be assigned to a field of type `field`: the arms of a
    // union can have different types, and a store is an error where the arm has another one.
    static expected<bool> storable_in(ConverterContext& ctx, ebm::TypeRef field, ebm::TypeRef value) {
        if (get_id(field) == get_id(value)) {
            return true;
        }
        MAYBE(field_type, ctx.repository().get_type(field));
        MAYBE(value_type, ctx.repository().get_type(value));
        auto is_integer = [](const ebm::Type& t) {
            return t.body.kind == ebm::TypeKind::INT || t.body.kind == ebm::TypeKind::UINT || t.body.kind == ebm::TypeKind::USIZE;
        };
        return is_integer(field_type) && is_integer(value_type);
    }

    // A store to a member of a union (a field in an arm of `if` or `match`). The member has no
    // place of its own, only a getter: the store goes to the field of the arm that the conditions
    // select, which is made if the union does not hold it yet, as decode does. It is an error if
    // no arm with the member is selected.
    expected<void> convert_union_store(ConverterContext& ctx, const std::shared_ptr<ast::Binary>& node, const std::shared_ptr<ast::Expr>& member, ebm::StatementBody& body) {
        const auto at = std::format("{}:{}", ctx.state().get_source_file(node->loc.file), node->loc.line);
        auto ident = ast::as<ast::Ident>(member);
        if (!ident) {
            return unexpect_error("{}: a store to a field in an `if` or `match` of another value is not supported", at);
        }
        if (ctx.state().get_current_generate_type() == GenerateType::Normal) {
            return unexpect_error("{}: {} is a field in an `if` or `match`, and can be assigned only in fn decode and fn encode: the store is an error if the data does not have it", at, ident->ident);
        }
        const bool append_store = node->op == ast::BinaryOp::append_assign;
        const bool plain_store = node->op == ast::BinaryOp::assign || append_store;
        const bool direct = !append_store && strip_paren(node->left) == member;
        ebm::Block block;
        // the value is calculated once, before the arm is made: it can read the union
        ebm::ExpressionRef value;
        if (plain_store) {
            EBMA_CONVERT_EXPRESSION(value_, node->right);
            MAYBE(value_body, ctx.repository().get_expression(value_));
            MAYBE(common, cast_to_common_type(ctx, value_, value_body.body.type));
            value = common.first;
        }
        else {
            // `x += v`: the operation is on the current value, in the type that all arms fit in
            EBMA_CONVERT_EXPRESSION(current, node->left);
            MAYBE(current_expr, ctx.repository().get_expression(current));
            auto type = current_expr.body.type;
            MAYBE(current_type, ctx.repository().get_type(type));
            if (auto desc = current_type.body.variant_desc()) {
                if (is_nil(desc->common_type)) {
                    return unexpect_error("{}: {} has different types in the arms of the `if` or `match`, and none that all of them fit in", at, ident->ident);
                }
                MAYBE(common, cast_to_common_type(ctx, current, type));
                current = common.first;
                type = common.second;
            }
            const auto _current = ctx.state().set_union_store_field(node->left.get(), current);
            EBMA_CONVERT_EXPRESSION(calculated, ast::cast_to<ast::Expr>(node));
            MAYBE(calculated_expr, ctx.repository().get_expression(calculated));
            auto typed = calculated_expr.body;  // the type of an assignment is void
            typed.type = type;
            EBMA_ADD_EXPR(value_, std::move(typed));
            value = value_;
        }
        MAYBE(value_expr, ctx.repository().get_expression(value));
        auto value_type = value_expr.body.type;
        if (value_expr.body.kind != ebm::ExpressionKind::IDENTIFIER && value_expr.body.kind != ebm::ExpressionKind::LITERAL_INT) {
            EBM_DEFINE_ANONYMOUS_VARIABLE(stored, value_type, value);
            append(block, stored_def);
            value = stored;
        }
        auto not_present = [&]() -> expected<ebm::StatementRef> {
            EBMA_ADD_STRING(message, std::string(guard_message::not_present));
            EBM_ERROR_REPORT(report, message, {}, ebm::ErrorKind::VALUE, field_named_by_check(ctx, node->left));
            ebm::Block report_block;
            append(report_block, report);
            EBM_BLOCK(report_ref, std::move(report_block));
            return report_ref;
        };
        // the store to the field of one arm, with the checks of its own expressions
        auto store = [&](ebm::ExpressionRef field_ref, ebm::Block& arm) -> expected<void> {
            const auto _field = ctx.state().set_union_store_field(member.get(), field_ref);
            GuardScope guards;
            ebm::StatementBody store_body;
            {
                const auto _guards = ctx.state().enter_guard_scope(&guards);
                std::shared_ptr<ast::Expr> target_node = node->left;
                if (append_store) {
                    auto index = ast::as<ast::Index>(node->left);
                    if (!index) {
                        return unexpect_error("Left-hand side of append_assign must be an index expression");
                    }
                    target_node = index->expr;
                }
                EBMA_CONVERT_EXPRESSION(target, target_node);
                store_body.kind = append_store ? ebm::StatementKind::APPEND : ebm::StatementKind::ASSIGNMENT;
                store_body.target(target);
                auto stored_value = value;
                if (!append_store) {
                    MAYBE(casted, cast_assigned_integer(ctx, target, value));
                    stored_value = casted;
                }
                store_body.value(stored_value);
                MAYBE_VOID(modified, may_mark_self_modified(ctx, target));
                MAYBE_VOID(wrapped, maybe_wrap_field_store(ctx, store_body, target, stored_value));
            }
            MAYBE_VOID(checked, append_guard_checks(ctx, guards, arm));
            EBMA_ADD_STATEMENT(store_ref, std::move(store_body));
            append(arm, store_ref);
            return {};
        };
        struct Lowered {
            ebm::StatementRef statement;
            std::vector<ebm::WeakStatementRef> arms;  // the arms around a field of it, outermost first
        };
        std::optional<ebm::TypeRef> common_type;
        const auto func = ctx.state().get_current_function_id();
        // depth: the number of arms that are already made around this union
        std::function<expected<Lowered>(const std::shared_ptr<ast::UnionType>&, size_t)> lower = [&](const std::shared_ptr<ast::UnionType>& typ, size_t depth) -> expected<Lowered> {
            Lowered result;
            ebm::ExpressionRef base_cond;
            if (auto b = typ->cond.lock()) {
                EBMA_CONVERT_EXPRESSION(cond, b);
                base_cond = cond;
            }
            struct Arm {
                ebm::ExpressionRef cond;
                ebm::StatementRef then;
            };
            std::vector<Arm> arms;
            for (auto& c : typ->candidates) {
                EBMA_CONVERT_EXPRESSION(cond, c->cond.lock());
                if (!is_nil(base_cond)) {
                    MAYBE(eq, ctx.get_expression_converter().convert_equal(base_cond, cond));
                    cond = eq;
                }
                else {
                    MAYBE(joined, ctx.get_expression_converter().convert_condition_without_target(cond));
                    cond = joined;
                }
                ebm::Block arm;
                auto make_arms = [&](const std::vector<ebm::WeakStatementRef>& chain, size_t end) -> expected<void> {
                    for (size_t i = depth; i < end && i < chain.size(); i++) {
                        // union_set: only if the union holds another arm; union_init_decode may clear the arm
                        MAYBE(check, variant_check(ctx, chain[i], ebm::InitCheckType::union_set, func));
                        append(arm, check);
                    }
                    return {};
                };
                auto field = ast::as<ast::Field>(c->field.lock());
                if (!field) {
                    // the data does not have the member in this arm
                }
                else if (ast::as<ast::UnionType>(field->field_type)) {
                    MAYBE(nested, lower(ast::cast_to<ast::UnionType>(field->field_type), depth + 1));
                    if (!nested.arms.empty()) {
                        MAYBE_VOID(made, make_arms(nested.arms, depth + 1));
                        append(arm, nested.statement);
                        result.arms = nested.arms;
                    }
                }
                else {
                    MAYBE(field_id, ctx.state().is_visited(c->field.lock(), GenerateType::Normal));
                    MAYBE(field_ref, ctx.state().get_self_ref_for_id(field_id));
                    MAYBE(field_stmt, ctx.repository().get_statement(field_id));
                    MAYBE(field_decl, field_stmt.body.field_decl());
                    const auto field_type = field_decl.field_type;
                    const auto parent = field_decl.parent_struct;
                    bool storable = true;
                    if (direct) {
                        MAYBE(storable_, storable_in(ctx, field_type, value_type));
                        storable = storable_;
                    }
                    else if (common_type && get_id(*common_type) != get_id(field_type)) {
                        return unexpect_error("{}: {} has different types in the arms of the `if` or `match`: a store to a part of it is not supported", at, ident->ident);
                    }
                    if (storable) {
                        common_type = field_type;
                        MAYBE(chain, variant_chain(ctx, parent, {}));
                        std::reverse(chain.begin(), chain.end());
                        MAYBE_VOID(made, make_arms(chain, chain.size()));
                        MAYBE_VOID(stored_, store(field_ref, arm));
                        result.arms = std::move(chain);
                    }
                }
                ebm::StatementRef then;
                if (arm.container.empty()) {
                    MAYBE(report, not_present());
                    then = report;
                }
                else {
                    EBM_BLOCK(arm_ref, std::move(arm));
                    then = arm_ref;
                }
                arms.push_back(Arm{cond, then});
            }
            MAYBE(els, not_present());
            for (auto& arm : arms | std::views::reverse) {
                EBM_IF_STATEMENT(if_ref, arm.cond, arm.then, els);
                els = if_ref;
            }
            result.statement = els;
            return result;
        };
        MAYBE(lowered, lower(ast::cast_to<ast::UnionType>(member->expr_type), 0));
        if (!common_type) {
            return unexpect_error("{}: no arm of the `if` or `match` has {} with the type of the value", at, ident->ident);
        }
        append(block, lowered.statement);
        body.kind = ebm::StatementKind::BLOCK;
        body.block(std::move(block));
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Binary>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        auto assign_with_op = convert_assignment_binary_op(node->op);
        if (node->op == ast::BinaryOp::assign || node->op == ast::BinaryOp::append_assign || assign_with_op) {
            if (auto member = union_member_of_store(node->left)) {
                return convert_union_store(ctx, node, member, body);
            }
        }
        // An assignment goes from left to right, too: the indices of the target, and then the value
        const auto place = node->op == ast::BinaryOp::append_assign && ast::as<ast::Index>(node->left) ? ast::as<ast::Index>(node->left)->expr : node->left;
        const bool value_changes = node->op != ast::BinaryOp::define_assign && node->op != ast::BinaryOp::const_assign && has_changing_call(ctx, node->right);
        const bool target_changes = is_reassignment(node->op) && has_changing_call(ctx, node->left);
        const auto _order = ctx.state().set_in_order(target_changes || (value_changes && !ast::as<ast::Ident>(strip_paren(node->left))));
        SettledIndices settled(ctx.state());
        if (is_reassignment(node->op) && (value_changes || target_changes)) {
            MAYBE_VOID(ok, settle_place(ctx, place, settled));
        }
        if (node->op == ast::BinaryOp::assign) {
            body.kind = ebm::StatementKind::ASSIGNMENT;
            ebm::ExpressionRef target_ref;
            {
                const auto _target = ctx.state().set_assign_target(node->left.get());
                EBMA_CONVERT_EXPRESSION(target_ref_, node->left);
                target_ref = target_ref_;
            }
            body.target(target_ref);
            EBMA_CONVERT_EXPRESSION(converted_value, node->right);
            MAYBE(value_ref, cast_assigned_integer(ctx, target_ref, converted_value));
            body.value(value_ref);
            MAYBE_VOID(ok, may_mark_self_modified(ctx, target_ref));
            MAYBE_VOID(fs, maybe_wrap_field_store(ctx, body, target_ref, value_ref));
        }
        else if (node->op == ast::BinaryOp::append_assign) {
            body.kind = ebm::StatementKind::APPEND;
            auto index = ast::as<ast::Index>(node->left);
            if (!index) {
                return unexpect_error("Left-hand side of append_assign must be an index expression");
            }
            EBMA_CONVERT_EXPRESSION(target_ref, index->expr);
            EBMA_CONVERT_EXPRESSION(value_ref, node->right);
            body.target(target_ref);
            body.value(value_ref);
            MAYBE_VOID(ok, may_mark_self_modified(ctx, target_ref));
            MAYBE_VOID(fs, maybe_wrap_field_store(ctx, body, target_ref, value_ref));
            return {};
        }
        else if (node->op == ast::BinaryOp::define_assign || node->op == ast::BinaryOp::const_assign) {
            auto name_ident = ast::as<ast::Ident>(node->left);
            if (!name_ident) {
                return unexpect_error("Left-hand side of define_assign/const_assign must be an identifier");
            }
            EBMA_ADD_IDENTIFIER(name_ref, ctx.state().get_local_name(name_ident));
            if (auto import_ = ast::as<ast::Import>(node->right)) {
                // see convert_statement_impl(ast::Import): pin to Normal so the
                // imported program is converted/cached once, not per generate_type.
                const auto _mode = ctx.state().set_current_generate_type(GenerateType::Normal);
                body.kind = ebm::StatementKind::IMPORT_MODULE;
                EBMA_ADD_STRING(path_ref, import_->path);
                ebm::ImportDecl import_decl;
                import_decl.name = name_ref;
                import_decl.path = path_ref;
                ctx.state().add_visited_node(node->right, id);
                EBMA_CONVERT_STATEMENT(program, import_->import_desc);
                import_decl.program = program;
                body.import_decl(std::move(import_decl));
            }
            else {
                body.kind = ebm::StatementKind::VARIABLE_DECL;
                ebm::VariableDecl var_decl;
                var_decl.name = name_ref;
                if (!node->left->expr_type) {
                    const auto at = std::format("{}:{}", ctx.state().get_source_file(node->loc.file), node->loc.line);
                    std::set<const ast::Node*> visited;
                    if (refers_to_itself(name_ident, node->right, visited)) {
                        return unexpect_error("{}: the type of {} is not decided: its value refers to itself, directly or through other definitions", at, name_ident->ident);
                    }
                    return unexpect_error("{}: the type of {} is not decided", at, name_ident->ident);
                }
                EBMA_CONVERT_TYPE(type_ref, node->left->expr_type);
                var_decl.var_type = type_ref;

                if (node->right) {
                    EBMA_CONVERT_EXPRESSION(initial_value_ref, node->right);
                    MAYBE(init_expr, ctx.repository().get_expression(initial_value_ref));
                    EBM_CAST(casted_initial, type_ref, init_expr.body.type, initial_value_ref);
                    var_decl.initial_value = casted_initial;
                }
                node->left->constant_level == ast::ConstantLevel::constant || (node->op == ast::BinaryOp::const_assign && folds_to_constant(node->right)) ? var_decl.decl_kind(ebm::VariableDeclKind::CONSTANT)
                : node->left->constant_level == ast::ConstantLevel::immutable_variable ? var_decl.decl_kind(ebm::VariableDeclKind::IMMUTABLE)
                                                                                       : var_decl.decl_kind(ebm::VariableDeclKind::MUTABLE);
                body.var_decl(var_decl);
            }
        }
        else if (assign_with_op) {
            body.kind = ebm::StatementKind::ASSIGNMENT;
            EBMA_CONVERT_EXPRESSION(calc, ast::cast_to<ast::Expr>(node));
            EBMA_CONVERT_EXPRESSION(target_ref, node->left);
            // adjust result type
            MAYBE(got, ctx.repository().get_expression(calc));
            MAYBE(left_body, ctx.repository().get_expression(target_ref));
            got.body.type = left_body.body.type;
            body.target(target_ref);
            body.value(calc);
            MAYBE_VOID(ok, may_mark_self_modified(ctx, target_ref));
            MAYBE_VOID(fs, maybe_wrap_field_store(ctx, body, target_ref, calc));
        }
        else {
            body.kind = ebm::StatementKind::EXPRESSION;
            EBMA_CONVERT_EXPRESSION(expr_ref, ast::cast_to<ast::Expr>(node));
            body.expression(expr_ref);
        }
        return {};
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::Node>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        if (ast::as<ast::Expr>(node)) {
            MAYBE(failing, convert_failing_call_statement(ctx, ast::cast_to<ast::Expr>(node), body));
            if (failing) {
                return {};
            }
            body.kind = ebm::StatementKind::EXPRESSION;
            EBMA_CONVERT_EXPRESSION(expr_ref, ast::cast_to<ast::Expr>(node));
            body.expression(expr_ref);
            return {};
        }
        return unexpect_error("Statement conversion not implemented yet: {}", node_type_to_string(node->node_type));
    }

    expected<void> StatementConverter::convert_statement_impl(const std::shared_ptr<ast::SpecifyOrder>& node, ebm::StatementRef id, ebm::StatementBody& body) {
        body.kind = ebm::StatementKind::ENDIAN_VARIABLE;
        ebm::EndianVariable endian_var;
        auto set_order = [&](ebm::Endian e, ebm::StatementRef ref = {}) {
            if (node->order_type == ast::OrderType::byte) {
                ctx.state().set_endian(e, ref);
            }
            else {
                ctx.state().set_bit_order(e, ref);
            }
        };
        if (node->order_value) {
            if (node->order_value == 0) {
                set_order(ebm::Endian::big);
                endian_var.endian(ebm::Endian::big);
            }
            else if (node->order_value == 1) {
                set_order(ebm::Endian::little);
                endian_var.endian(ebm::Endian::little);
            }
            else if (node->order_value == 2) {
                set_order(ebm::Endian::native);
                endian_var.endian(ebm::Endian::native);
            }
            else {
                return unexpect_error("unexpected endian value: {}", *node->order_value);
            }
        }
        else {
            EBMA_CONVERT_EXPRESSION(order_expr, node->order);
            endian_var.endian(ebm::Endian::dynamic);
            endian_var.dynamic_expr(order_expr);
            set_order(ebm::Endian::dynamic, id);
        }
        body.endian_variable(std::move(endian_var));
        return {};
    }

}  // namespace ebmgen
