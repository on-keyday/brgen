#include "converter.hpp"
#include "transform/transform.hpp"
#include "convert.hpp"
#include <core/ast/traverse.h>
#include <functional>
#include <map>
#include <set>

namespace ebmgen {

    // A format that holds itself without a condition, a vector or an optional
    // can only end in an infinite decode, so it is reported (it is not an error:
    // such formats are written on purpose as tests of the recursive type).
    // Only the struct fields and the fixed arrays of length 1 or more that are
    // outside any condition hold their element for certain.
    void warn_unconditional_recursion(ConverterContext& ctx, const std::shared_ptr<brgen::ast::Node>& root) {
        namespace ast = brgen::ast;
        struct Edge {
            std::string field_name;
            ast::Format* to = nullptr;
        };
        std::vector<ast::Format*> formats;
        std::map<ast::Format*, std::vector<Edge>> edges;
        std::function<void(const std::shared_ptr<ast::Node>&)> collect = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node) {
                return;
            }
            if (auto fmt = ast::as<ast::Format>(node); fmt && fmt->body && fmt->body->struct_type && fmt->type_parameters.empty()) {
                formats.push_back(fmt);
            }
            ast::traverse(node, collect);
        };
        collect(root);
        auto held_format = [](std::shared_ptr<ast::Type> type) -> ast::Format* {
            while (type) {
                if (auto ident = ast::as<ast::IdentType>(type)) {
                    type = ident->base.lock();
                }
                else if (auto arr = ast::as<ast::ArrayType>(type)) {
                    if (!arr->length_value || *arr->length_value == 0) {
                        return nullptr;
                    }
                    type = arr->element_type;
                }
                else if (auto st = ast::as<ast::StructType>(type)) {
                    return ast::as<ast::Format>(st->base.lock());
                }
                else {
                    return nullptr;
                }
            }
            return nullptr;
        };
        for (auto fmt : formats) {
            for (auto& member : fmt->body->struct_type->fields) {
                auto field = ast::as<ast::Field>(member);
                if (!field || field->is_state_variable) {
                    continue;
                }
                if (auto to = held_format(field->field_type)) {
                    edges[fmt].push_back(Edge{field->ident ? field->ident->ident : "(anonymous)", to});
                }
            }
        }
        auto name_of = [](ast::Format* fmt) -> std::string {
            return fmt->ident ? fmt->ident->ident : "(anonymous)";
        };
        auto& cerr = futils::wrap::cerr_wrap();
        std::set<std::set<ast::Format*>> reported;
        std::set<ast::Format*> done;
        std::vector<std::pair<ast::Format*, const Edge*>> path;
        std::function<void(ast::Format*)> visit = [&](ast::Format* fmt) {
            for (auto& edge : edges[fmt]) {
                path.emplace_back(fmt, &edge);
                auto start = std::find_if(path.begin(), path.end(), [&](auto& p) { return p.first == edge.to; });
                if (start != path.end()) {
                    std::set<ast::Format*> members;
                    std::string chain;
                    for (auto it = start; it != path.end(); it++) {
                        members.insert(it->first);
                        chain += std::format("{}.{} -> ", name_of(it->first), it->second->field_name);
                    }
                    if (reported.insert(members).second) {
                        auto head = start->first;
                        cerr << std::format("{}:{}: warning: format {} contains itself unconditionally: {}{}\n",
                                            ctx.state().get_source_file(head->loc.file), head->loc.line, name_of(head), chain, name_of(head));
                    }
                }
                else if (!done.contains(edge.to)) {
                    visit(edge.to);
                }
                path.pop_back();
            }
            done.insert(fmt);
        };
        for (auto fmt : formats) {
            if (!done.contains(fmt)) {
                visit(fmt);
            }
        }
    }

    expected<Output> convert_ast_to_ebm(std::shared_ptr<brgen::ast::Node>& ast_root, std::vector<std::string>&& file_names, ebm::ExtendedBinaryModule& ebm, Option opt) {
        ConverterContext converter;
        converter.state().set_source_files(file_names);
        MAYBE(s, converter.convert_statement(ast_root));
        warn_unconditional_recursion(converter, ast_root);
        if (opt.timer_cb) {
            opt.timer_cb("convert");
        }
        MAYBE_VOID(file_names, converter.repository().add_files(std::move(file_names)));
        TransformContext transform_ctx(converter);
        MAYBE_VOID(t, transform(transform_ctx, opt.not_remove_unused, opt.timer_cb, opt.very_slow_bit_ops));
        MAYBE_VOID(f, converter.repository().finalize(ebm, opt.verify_uniqueness));
        if (opt.timer_cb) {
            opt.timer_cb("finalize");
        }
        return {};
    }

}  // namespace ebmgen
