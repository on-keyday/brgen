#include "converter.hpp"
#include "transform/transform.hpp"
#include "convert.hpp"
#include <core/ast/traverse.h>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <number/char_range.h>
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

    // The functions, constants, formats and enums of every file are written side by side. One that has the same name
    // as one of another file gets the name of its file in front (f of lib.bgn: lib_f, and a number if
    // that is taken too); otherwise one of them would silently be used for the other.
    static void separate_module_names(ConverterContext& ctx, const std::shared_ptr<brgen::ast::Node>& root) {
        namespace ast = brgen::ast;
        struct Module {
            ast::Program* program = nullptr;
            std::string prefix;
        };
        std::vector<Module> modules;  // the root is the first
        std::set<ast::Program*> seen;
        std::set<std::string> taken;  // every name in every file
        std::function<void(const std::shared_ptr<ast::Node>&)> collect = [&](const std::shared_ptr<ast::Node>& node) {
            if (!node) {
                return;
            }
            if (auto ident = ast::as<ast::Ident>(node)) {
                taken.insert(ident->ident);
            }
            if (auto import_ = ast::as<ast::Import>(node)) {
                if (import_->import_desc && seen.insert(import_->import_desc.get()).second) {
                    auto prefix = import_->path.substr(import_->path.find_last_of("/\\") + 1);
                    prefix = prefix.substr(0, prefix.find('.'));
                    for (auto& c : prefix) {
                        if (!futils::number::is_alnum(c)) {
                            c = '_';
                        }
                    }
                    if (prefix.empty() || futils::number::is_digit(prefix[0])) {
                        prefix = "_" + prefix;
                    }
                    modules.push_back({import_->import_desc.get(), std::move(prefix)});
                    collect(import_->import_desc);
                }
                return;
            }
            ast::traverse(node, collect);
        };
        if (auto program = ast::as<ast::Program>(root)) {
            seen.insert(program);
            modules.push_back({program, ""});
        }
        collect(root);
        std::map<std::string, ast::Program*> owner;
        for (auto& module : modules) {
            for (auto& element : module.program->elements) {
                auto import_ = ast::as<ast::Import>(element);
                if (!import_ || !import_->import_desc) {
                    continue;
                }
                for (auto& imported : import_->import_desc->elements) {
                    auto format = ast::as<ast::Format>(imported);
                    auto enum_ = ast::as<ast::Enum>(imported);
                    if (auto ident = format ? format->ident : enum_ ? enum_->ident : nullptr) {
                        ctx.state().add_type_without_module_name(ident->ident, import_->path.substr(import_->path.find_last_of("/\\") + 1));
                    }
                }
            }
        }
        for (auto& module : modules) {
            for (auto& element : module.program->elements) {
                const ast::Ident* definition = nullptr;
                if (auto fn = ast::as<ast::Function>(element)) {
                    definition = fn->ident.get();
                }
                else if (auto format = ast::as<ast::Format>(element); format && format->type_parameters.empty()) {
                    definition = format->ident.get();
                }
                else if (auto enum_ = ast::as<ast::Enum>(element)) {
                    definition = enum_->ident.get();
                }
                else if (auto state = ast::as<ast::State>(element)) {
                    definition = state->ident.get();
                }
                else if (auto bin = ast::as<ast::Binary>(element);
                         bin && (bin->op == ast::BinaryOp::define_assign || bin->op == ast::BinaryOp::const_assign) && !ast::as<ast::Import>(bin->right)) {
                    definition = ast::as<ast::Ident>(bin->left);
                }
                if (!definition || owner.emplace(definition->ident, module.program).first->second == module.program) {
                    continue;
                }
                auto base = std::format("{}_{}", module.prefix, definition->ident);
                auto name = base;
                for (size_t n = 2; !taken.insert(name).second; n++) {
                    name = std::format("{}_{}", base, n);
                }
                ctx.state().set_local_name(definition, std::move(name));
            }
        }
    }

    expected<Output> convert_ast_to_ebm(std::shared_ptr<brgen::ast::Node>& ast_root, std::vector<std::string>&& file_names, ebm::ExtendedBinaryModule& ebm, Option opt) {
        // A function with a check can fail, and so can what calls it. Where the checks are is only known
        // after the conversion, so it is done again until no more functions are marked.
        // Without those checks, a first conversion only finds the functions to warn about.
        FunctionsWithChecks with_checks;
        bool only_warn = !opt.function_checks;
        std::unique_ptr<ConverterContext> converted;
        for (;;) {
            converted = std::make_unique<ConverterContext>();
            auto& converter = *converted;
            converter.state().set_source_files(file_names);
            converter.state().set_check_functions(opt.function_checks);
            name_local_variables(converter, ast_root);
            separate_module_names(converter, ast_root);
            MAYBE_VOID(marked, find_failing_functions(converter, ast_root, with_checks));
            find_changing_functions(converter, ast_root);
            if (opt.function_checks || only_warn) {
                find_known_conditions(converter, ast_root);
            }
            MAYBE(s, converter.convert_statement(ast_root));
            if (only_warn) {
                report_unchecked_functions(converter, ast_root);
                only_warn = false;
                continue;
            }
            if (!opt.function_checks || converter.state().get_functions_with_checks().empty()) {
                break;
            }
            with_checks.insert(converter.state().get_functions_with_checks().begin(), converter.state().get_functions_with_checks().end());
        }
        auto& converter = *converted;
        report_failing_functions(converter, ast_root);
        warn_unconditional_recursion(converter, ast_root);
        if (opt.timer_cb) {
            opt.timer_cb("convert");
        }
        MAYBE_VOID(file_names, converter.repository().add_files(std::move(file_names)));
        TransformContext transform_ctx(converter);
        MAYBE_VOID(t, transform(transform_ctx, opt.not_remove_unused, opt.timer_cb, opt.very_slow_bit_ops, opt.encode_without_checks));
        MAYBE_VOID(f, converter.repository().finalize(ebm, opt.verify_uniqueness));
        if (opt.timer_cb) {
            opt.timer_cb("finalize");
        }
        return {};
    }

}  // namespace ebmgen
