#include "converter.hpp"
#include "transform/transform.hpp"
#include "convert.hpp"
#include <core/ast/traverse.h>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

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

    // The generators write the first statement of a `for` in front of the loop, and many languages
    // have one scope for a function or refuse a name that hides another. So variables of a function
    // (or a format) with the same name get a name each: i, i_2, i_3 ..
    static void name_local_variables(ConverterContext& ctx, const std::shared_ptr<brgen::ast::Node>& root) {
        namespace ast = brgen::ast;
        std::function<void(const std::shared_ptr<ast::Node>&)> name_variables_of = [&](const std::shared_ptr<ast::Node>& owner) {
            std::vector<const ast::Ident*> definitions;
            std::vector<std::shared_ptr<ast::Node>> inner_owners;
            std::set<std::string> written;  // every name in owner
            std::function<void(const std::shared_ptr<ast::Node>&)> collect = [&](const std::shared_ptr<ast::Node>& node) {
                if (!node) {
                    return;
                }
                if (ast::as<ast::Format>(node) || ast::as<ast::Function>(node)) {
                    inner_owners.push_back(node);
                    return;
                }
                if (auto ident = ast::as<ast::Ident>(node)) {
                    written.insert(ident->ident);
                }
                if (auto bin = ast::as<ast::Binary>(node);
                    bin && (bin->op == ast::BinaryOp::define_assign || bin->op == ast::BinaryOp::const_assign || bin->op == ast::BinaryOp::in_assign)) {
                    if (auto ident = ast::as<ast::Ident>(bin->left)) {
                        definitions.push_back(ident);
                    }
                }
                ast::traverse(node, collect);
            };
            ast::traverse(owner, collect);
            if (ast::as<ast::Format>(owner) || ast::as<ast::Function>(owner)) {
                std::set<std::string> taken;
                if (auto fn = ast::as<ast::Function>(owner)) {
                    for (auto& param : fn->parameters) {
                        if (param->ident) {
                            taken.insert(param->ident->ident);
                        }
                    }
                }
                for (auto definition : definitions) {
                    if (taken.insert(definition->ident).second) {
                        continue;
                    }
                    std::string name;
                    for (size_t n = 2; name.empty() || written.contains(name) || !taken.insert(name).second; n++) {
                        name = std::format("{}_{}", definition->ident, n);
                    }
                    ctx.state().set_local_name(definition, std::move(name));
                }
            }
            for (auto& inner : inner_owners) {
                name_variables_of(inner);
            }
        };
        name_variables_of(root);
    }

    expected<Output> convert_ast_to_ebm(std::shared_ptr<brgen::ast::Node>& ast_root, std::vector<std::string>&& file_names, ebm::ExtendedBinaryModule& ebm, Option opt) {
        ConverterContext converter;
        converter.state().set_source_files(file_names);
        name_local_variables(converter, ast_root);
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
