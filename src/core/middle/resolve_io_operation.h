/*license*/
#pragma once
#include <core/ast/traverse.h>
#include <core/common/error.h>
#include "replacer.h"
#include <core/ast/tool/extract_config.h>

namespace brgen::middle {

    // A member of `input` outside a field argument (`(input.align = 8)` and the others are looked
    // at by the typing of the field): a name that is not one of these is an error, not ignored.
    // input.get, input.peek, input.backward and input.subrange come here as the callee of a call
    // before the call is resolved.
    inline void check_input_member(std::string_view name, const std::shared_ptr<ast::Node>& n) {
        if (!name.starts_with("input.")) {
            return;
        }
        constexpr std::string_view known[] = {
            "input.offset", "input.remain", "input.scope_length", "input.bit_offset",  // values
            "input.endian", "input.bit_order",                                         // assigned
            "input.bit_order.stream", "input.bit_order.mapping",
            "input.get", "input.peek", "input.backward", "input.subrange",             // called
        };
        for (auto k : known) {
            if (name == k) {
                return;
            }
        }
        auto ac = ast::as<ast::MemberAccess>(n);
        error(ac ? ac->member->loc : n->loc, "unknown ", name, "; input has offset, remain, scope_length, bit_offset, endian, bit_order (.stream, .mapping), get, peek, backward and subrange (align, peek and the others of a field are written in the arguments of the field)").report();
    }

    result<void> resolve_io_operation(auto& node) {
        auto f = [](auto&& f, NodeReplacer node) -> void {
            auto n = node.to_node();
            if (ast::as<ast::FieldArgument>(n)) {
                return;  // special case
            }
            if (ast::as<ast::IOOperation>(n)) {
                return;  // already resolved
            }
            // traverse child first
            ast::traverse(n, [&](NodeReplacer r) {
                f(f, r);
            });
            auto name = ast::tool::extract_name(n);
            ast::IOMethod method = ast::IOMethod::unspec;
            if (name.size()) {
                if (name == "input.offset") {
                    method = ast::IOMethod::input_offset;
                }
                else if (name == "input.remain") {
                    method = ast::IOMethod::input_remain;
                }
                else if (name == "input.scope_length") {
                    method = ast::IOMethod::input_scope_length;
                }
                else if (name == "input.bit_offset") {
                    method = ast::IOMethod::input_bit_offset;
                }
                else if (name == "config.endian.big") {
                    method = ast::IOMethod::config_endian_big;
                }
                else if (name == "config.endian.little") {
                    method = ast::IOMethod::config_endian_little;
                }
                else if (name == "config.endian.native") {
                    method = ast::IOMethod::config_endian_native;
                }
                else if (name == "config.bit_order.msb") {
                    method = ast::IOMethod::config_bit_order_msb;
                }
                else if (name == "config.bit_order.lsb") {
                    method = ast::IOMethod::config_bit_order_lsb;
                }
                else {
                    check_input_member(name, n);
                    return;
                }
                auto ac = ast::as<ast::MemberAccess>(n);
                ac->member->usage = ast::IdentUsage::reference_builtin_fn;
                if (method == ast::IOMethod::config_endian_big || method == ast::IOMethod::config_endian_little || method == ast::IOMethod::config_endian_native ||
                    method == ast::IOMethod::config_bit_order_msb || method == ast::IOMethod::config_bit_order_lsb) {
                    ast::as<ast::MemberAccess>(ac->target)->member->usage = ast::IdentUsage::reference_builtin_fn;
                }
                auto a = std::make_shared<ast::IOOperation>(ast::cast_to<ast::Expr>(std::move(n)), method);
                node.replace(std::move(a));
                return;
            }
            auto conf = ast::tool::extract_config(n, ast::tool::ExtractMode::call);
            if (!conf) {
                return;
            }
            if (conf->name == "input.get") {
                method = ast::IOMethod::input_get;
            }
            else if (conf->name == "input.peek") {
                method = ast::IOMethod::input_peek;
            }
            else if (conf->name == "input.backward") {
                method = ast::IOMethod::input_backward;
            }
            else if (conf->name == "output.put") {
                method = ast::IOMethod::output_put;
            }
            else if (conf->name == "input.subrange") {
                method = ast::IOMethod::input_subrange;
            }
            else {
                return;
            }
            ast::tool::marking_builtin(ast::as<ast::Call>(n)->callee);
            auto a = std::make_shared<ast::IOOperation>(ast::cast_to<ast::Expr>(std::move(n)), method);
            node.replace(std::move(a));
        };
        try {
            f(f, node);
        } catch (LocationError& e) {
            return unexpect(e);
        }
        return {};
    }
}  // namespace brgen::middle
