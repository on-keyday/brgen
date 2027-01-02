/*license*/
#include "../converter.hpp"
#include "float.hpp"
#include "helper.hpp"
#include <core/ast/tool/ident.h>
#include <core/ast/traverse.h>
#include <format>
#include <functional>
#include <map>
#include <set>

// Functions whose call can fail, see ADR 0057.
//
// A function can fail if its body has `error(...)`, an assert (except in a function that returns
// bool, where it is `return false`, ADR 0033), or a call of another function that can fail. The
// caller of such a function fails too, so the call is moved out of the expression into a
// FALLIBLE_CALL statement in front of the statement that has the expression.
namespace ebmgen {

    std::shared_ptr<ast::Function> called_function(const std::shared_ptr<ast::Expr>& callee) {
        std::shared_ptr<ast::Expr> expr = callee;
        while (auto paren = ast::as<ast::Paren>(expr)) {
            expr = paren->expr;
        }
        std::shared_ptr<ast::Ident> name;
        if (ast::as<ast::Ident>(expr)) {
            name = ast::cast_to<ast::Ident>(expr);
        }
        else if (auto member = ast::as<ast::MemberAccess>(expr)) {
            name = member->member;
        }
        auto base = ast::tool::lookup_base(name);
        if (!base) {
            return nullptr;
        }
        auto def = base->first->base.lock();
        return ast::as<ast::Function>(def) ? ast::cast_to<ast::Function>(def) : nullptr;
    }

    // where an error message is about
    static std::string location(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        return std::format("{}:{}", ctx.state().get_source_file(node->loc.file), node->loc.line);
    }

    // for the reason, which goes into the generated code: without the directories
    std::string position_of(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        auto file = ctx.state().get_source_file(node->loc.file);
        if (auto slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
            file = file.substr(slash + 1);
        }
        return std::format("{}:{}", file, node->loc.line);
    }

    // added to the error about a call that cannot fail, if the reason may be a check of --no-function-check
    static std::string_view how_to_avoid(std::string_view reason) {
        if (reason.starts_with("error at") || reason.starts_with("assert at")) {
            return "";
        }
        return "; a function that compares the length, or the divisor with 0, or tests available(...) before it cannot fail (or leave the checks out with --no-function-check)";
    }

    expected<void> find_failing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root, const FunctionsWithChecks& with_checks) {
        struct Info {
            std::shared_ptr<ast::Function> fn;
            std::string reason;
            // in the order of the source
            std::vector<std::pair<std::shared_ptr<ast::Function>, std::string>> calls;
        };
        std::vector<Info> functions;
        // `fn encode()` and `fn decode()` report an error themselves
        std::set<const ast::Node*> coders;
        std::set<const ast::Node*> seen;
        std::function<void(const std::shared_ptr<ast::Node>&)> collect = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (auto fmt = ast::as<ast::Format>(node)) {
                coders.insert(fmt->encode_fn.lock().get());
                coders.insert(fmt->decode_fn.lock().get());
            }
            if (ast::as<ast::Function>(node)) {
                functions.push_back(Info{.fn = ast::cast_to<ast::Function>(node)});
            }
            ast::traverse(node, collect);
        };
        collect(root);
        std::erase_if(functions, [&](auto& f) { return coders.contains(f.fn.get()) || !f.fn->body; });

        for (auto& f : functions) {
            const bool returns_bool = ast::as<ast::BoolType>(f.fn->return_type) != nullptr;
            std::set<const ast::Node*> visited;
            std::function<expected<void>(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) -> expected<void> {
                if (!node || ast::as<ast::Type>(node) || !visited.insert(node.get()).second) {
                    return {};
                }
                if (auto err = ast::as<ast::ExplicitError>(node); err && f.reason.empty()) {
                    MAYBE(message, decode_base64(err->message));
                    // it goes into a comment of one line
                    for (auto& c : message) {
                        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                            c = ' ';
                        }
                    }
                    f.reason = std::format("error at {}: {}", position_of(ctx, node), message);
                }
                else if (ast::as<ast::Assert>(node) && !returns_bool && f.reason.empty()) {
                    f.reason = std::format("assert at {}", position_of(ctx, node));
                }
                else if (auto call = ast::as<ast::Call>(node)) {
                    if (auto callee = called_function(call->callee)) {
                        f.calls.emplace_back(callee, position_of(ctx, node));
                    }
                }
                expected<void> result;
                ast::traverse(node, [&](auto&& child) {
                    if (result) {
                        result = walk(child);
                    }
                });
                return result;
            };
            MAYBE_VOID(ok, walk(f.fn->body));
            if (auto found = with_checks.find(f.fn); found != with_checks.end() && f.reason.empty()) {
                f.reason = found->second;
            }
            if (!f.reason.empty()) {
                ctx.state().set_failing_function(f.fn.get(), f.reason);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& f : functions) {
                if (!f.reason.empty()) {
                    continue;
                }
                for (auto& [callee, at] : f.calls) {
                    if (!ctx.state().get_fail_reason(callee.get())) {
                        continue;
                    }
                    f.reason = std::format("calls {} at {}", callee->ident->ident, at);
                    ctx.state().set_failing_function(f.fn.get(), f.reason);
                    changed = true;
                    break;
                }
            }
        }
        for (auto& f : functions) {
            if (f.reason.empty()) {
                continue;
            }
            if (f.fn->is_cast) {
                return unexpect_error("{}: the cast function {} can fail ({}), but a cast has no way to report it{}", location(ctx, f.fn), f.fn->ident->ident, f.reason, how_to_avoid(f.reason));
            }
        }
        return {};
    }

    void report_failing_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root) {
        std::set<const ast::Node*> seen;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            auto fn = ast::as<ast::Function>(node);
            if (auto reason = fn ? ctx.state().get_fail_reason(fn) : nullptr) {
                futils::wrap::cerr_wrap() << std::format("{}: note: fn {} can fail ({}); a caller of it fails too\n", location(ctx, node), fn->ident->ident, *reason);
            }
            ast::traverse(node, walk);
        };
        walk(root);
    }

    void report_unchecked_functions(ConverterContext& ctx, const std::shared_ptr<ast::Node>& root) {
        std::set<const ast::Node*> seen;
        const auto& unchecked = ctx.state().get_functions_with_checks();
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node || !seen.insert(node.get()).second) {
                return;
            }
            if (ast::as<ast::Function>(node)) {
                auto fn = ast::cast_to<ast::Function>(node);
                if (auto found = unchecked.find(fn); found != unchecked.end()) {
                    futils::wrap::cerr_wrap() << std::format("{}: warning: fn {} is not checked (--no-function-check): {}\n", location(ctx, node), fn->ident->ident, found->second);
                }
            }
            ast::traverse(node, walk);
        };
        walk(root);
    }

    // the first call of a function that can fail in `node`, or nullptr
    static std::shared_ptr<ast::Call> find_failing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        if (!node || !ctx.state().has_failing_functions()) {
            return nullptr;
        }
        std::set<const ast::Node*> visited;
        std::shared_ptr<ast::Call> found;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (found || !n || !visited.insert(n.get()).second) {
                return;
            }
            if (auto call = ast::as<ast::Call>(n)) {
                if (auto fn = called_function(call->callee); fn && ctx.state().get_fail_reason(fn.get())) {
                    found = ast::cast_to<ast::Call>(n);
                    return;
                }
            }
            ast::traverse(n, walk);
        };
        walk(node);
        return found;
    }

    bool has_failing_call(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        return find_failing_call(ctx, node) != nullptr;
    }

    bool must_hoist_all(ConverterContext& ctx, const std::shared_ptr<ast::Node>& node) {
        if (has_failing_call(ctx, node)) {
            return true;
        }
        std::set<const ast::Node*> visited;
        bool found = false;
        std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& n) {
            if (found || !n || ast::as<ast::Type>(n) || !visited.insert(n.get()).second) {
                return;
            }
            if (auto index = ast::as<ast::Index>(n); index && ast::as<ast::ArrayType>(index->expr->expr_type)) {
                found = may_read_stream(index->expr) || may_read_stream(index->index);
            }
            ast::traverse(n, walk);
        };
        walk(node);
        return found;
    }

    expected<void> check_branch_condition(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& cond) {
        auto call = find_failing_call(ctx, cond);
        if (!call) {
            return {};
        }
        auto fn = called_function(call->callee);
        return unexpect_error("{}: fn {} can fail ({}), and cannot be called in the condition of a branch that has fields: the accessors of the fields evaluate the condition too, and cannot report the failure{}",
                              location(ctx, call), fn->ident->ident, *ctx.state().get_fail_reason(fn.get()), how_to_avoid(*ctx.state().get_fail_reason(fn.get())));
    }

    // The place where a call of `fn` is converted has no statement in front of which it could go
    static expected<void> check_can_hoist(ConverterContext& ctx, const std::shared_ptr<ast::Call>& node, const std::shared_ptr<ast::Function>& fn) {
        if (ctx.state().can_hoist()) {
            return {};
        }
        return unexpect_error("{}: fn {} can fail ({}), and cannot be called here: only a call that is evaluated by a statement of a format or a function can report the failure{}",
                              location(ctx, node), fn->ident->ident, *ctx.state().get_fail_reason(fn.get()), how_to_avoid(*ctx.state().get_fail_reason(fn.get())));
    }

    expected<ebm::StatementRef> make_fallible_call(ConverterContext& ctx, ebm::ExpressionRef target, ebm::ExpressionRef call) {
        ebm::StatementBody body;
        body.kind = ebm::StatementKind::FALLIBLE_CALL;
        body.related_function(to_weak(ctx.state().get_current_function_id()));
        body.fallible_call(ebm::FallibleCall{.target = target, .call = call});
        EBMA_ADD_STATEMENT(stmt, std::move(body));
        return stmt;
    }

    expected<void> hoist_failing_call(ConverterContext& ctx, const std::shared_ptr<ast::Call>& node, const std::shared_ptr<ast::Function>& fn, ebm::ExpressionBody& body) {
        MAYBE_VOID(ok, check_can_hoist(ctx, node, fn));
        const auto type = body.type;
        EBMA_ADD_EXPR(call, std::move(body));
        EBM_DEFAULT_VALUE(default_, type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(result, type, default_);
        MAYBE(stmt, make_fallible_call(ctx, result, call));
        ctx.state().hoist(result_def, stmt);
        if (!has_changing_call(ctx, node)) {
            ctx.state().add_encode_call_for_value(result_def, stmt);
        }
        body = make_identifier_expr(result_def, type);
        return {};
    }

    expected<ebm::ExpressionRef> hoist_value(ConverterContext& ctx, ebm::ExpressionRef value) {
        MAYBE(expr, ctx.repository().get_expression(value));
        const auto type = expr.body.type;
        EBM_DEFAULT_VALUE(default_, type);
        EBM_DEFINE_ANONYMOUS_VARIABLE(result, type, default_);
        EBM_ASSIGNMENT(set, result, value);
        ctx.state().hoist(result_def, set);
        return result;
    }

    expected<bool> convert_failing_call_statement(ConverterContext& ctx, const std::shared_ptr<ast::Expr>& node, ebm::StatementBody& body) {
        auto call = ast::as<ast::Call>(node);
        auto fn = call ? called_function(call->callee) : nullptr;
        if (!fn || !ctx.state().get_fail_reason(fn.get())) {
            return false;
        }
        ebm::ExpressionRef ref;
        {
            const auto _whole = ctx.state().set_statement_call(call);
            EBMA_CONVERT_EXPRESSION(call_ref, node);
            ref = call_ref;
        }
        body.kind = ebm::StatementKind::FALLIBLE_CALL;
        body.related_function(to_weak(ctx.state().get_current_function_id()));
        body.fallible_call(ebm::FallibleCall{.target = {}, .call = ref});
        return true;
    }

}  // namespace ebmgen
