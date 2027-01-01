/*license*/
#pragma once
#include "../ast.h"

namespace brgen::ast::tool {

    inline bool marking_builtin(const std::shared_ptr<ast::Expr>& node) {
        if (auto memb = ast::as<ast::MemberAccess>(node)) {
            auto bt = marking_builtin(memb->target);
            if (bt) {
                memb->member->usage = ast::IdentUsage::reference_builtin_fn;
                return true;
            }
        }
        if (auto spc = ast::as<ast::SpecialLiteral>(node)) {
            return true;
        }
        return false;
    }
    std::string extract_name(auto&& maybe_config, bool allow_ident = false) {
        if (!maybe_config) {
            return "";
        }
        if (auto c = ast::as<SpecialLiteral>(maybe_config)) {
            return to_string(c->kind);
        }
        if (auto d = ast::as<MemberAccess>(maybe_config)) {
            auto conf = extract_name(d->target);
            if (conf.size() == 0) {
                return "";
            }
            return conf + "." + d->member->ident;
        }
        if (allow_ident) {
            if (ast::Ident* c = ast::as<Ident>(maybe_config)) {
                return c->ident;
            }
        }
        return "";
    }

    struct ConfigDesc {
        std::string name;
        std::vector<std::shared_ptr<Expr>> arguments;
        bool assign_style = false;
        lexer::Loc loc;
    };

    enum class ExtractMode {
        both,
        assign,
        call,
    };

    std::optional<ConfigDesc> extract_config(auto&& node, ExtractMode mode = ExtractMode::both, bool allow_ident = false) {
        if (mode == ExtractMode::both || mode == ExtractMode::assign) {
            if (auto b = ast::as<Binary>(node); b && b->op == ast::BinaryOp::assign) {
                auto conf = extract_name(b->left, allow_ident);
                if (conf.size() == 0) {
                    return std::nullopt;
                }
                ConfigDesc desc;
                desc.name = conf;
                desc.assign_style = true;
                desc.arguments.push_back(b->right);
                desc.loc = b->loc;
                return desc;
            }
        }
        if (mode == ExtractMode::both || mode == ExtractMode::call) {
            if (auto c = ast::as<Call>(node)) {
                auto conf = extract_name(c->callee, allow_ident);
                if (conf.size() == 0) {
                    return std::nullopt;
                }
                ConfigDesc desc;
                desc.name = conf;
                desc.arguments = c->arguments;
                desc.loc = c->loc;
                return desc;
            }
        }
        return std::nullopt;
    }

    // input.map(...) and input.subrange(...).map(...)
    inline bool is_input_map(const std::shared_ptr<Expr>& expr) {
        auto call = ast::as<Call>(expr);
        auto callee = call ? ast::as<MemberAccess>(call->callee) : nullptr;
        return callee && callee->member->ident == "map";
    }

    // The expr of `input = expr` among the arguments of a field: the bytes that the field is read from
    // (FieldArgument::sub_byte_expr). nullptr for every other argument, and for input = input.subrange(...)
    // and input = input.map(...). The type analysis and the loader of the JSON AST, which does not have
    // sub_byte_expr, both ask here.
    inline std::shared_ptr<Expr> extract_input_source(const std::shared_ptr<Expr>& argument) {
        auto conf = extract_config(argument, ExtractMode::assign);
        if (!conf || conf->name != "input") {
            return nullptr;
        }
        auto& source = conf->arguments[0];
        if (is_input_map(source) || extract_config(source, ExtractMode::call)) {
            return nullptr;
        }
        return source;
    }

}  // namespace brgen::ast::tool
