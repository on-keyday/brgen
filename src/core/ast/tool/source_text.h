/*license*/
#pragma once
#include <memory>
#include <string>
#include "../ast.h"

namespace brgen::ast::tool {
    // An expression as it is written in the source, for a message that shows how to write it.
    // Parts that need no more than their place in it are "...".
    inline std::string source_text(const std::shared_ptr<ast::Node>& node) {
        auto arguments = [](const std::vector<std::shared_ptr<ast::Expr>>& list) {
            std::string text;
            for (auto& arg : list) {
                text += (text.empty() ? "" : ", ") + source_text(arg);
            }
            return text;
        };
        auto number_type = [](std::string kind, ast::Endian endian, size_t bits) {
            return kind + (endian == ast::Endian::little ? "l" : endian == ast::Endian::big ? "b" : "") + nums(bits);
        };
        if (auto ident = ast::as<ast::Ident>(node)) {
            return ident->ident;
        }
        if (auto lit = ast::as<ast::IntLiteral>(node)) {
            return lit->value;
        }
        if (auto lit = ast::as<ast::BoolLiteral>(node)) {
            return lit->value ? "true" : "false";
        }
        if (auto paren = ast::as<ast::Paren>(node)) {
            return "(" + source_text(paren->expr) + ")";
        }
        if (auto identity = ast::as<ast::Identity>(node)) {
            return source_text(identity->expr);
        }
        if (auto unary = ast::as<ast::Unary>(node)) {
            return std::string(ast::to_string(unary->op)) + source_text(unary->expr);
        }
        if (auto binary = ast::as<ast::Binary>(node)) {
            return concat(source_text(binary->left), " ", ast::to_string(binary->op), " ", source_text(binary->right));
        }
        if (auto access = ast::as<ast::MemberAccess>(node)) {
            return source_text(access->target) + "." + access->member->ident;
        }
        if (auto index = ast::as<ast::Index>(node)) {
            return source_text(index->expr) + "[" + source_text(index->index) + "]";
        }
        if (auto call = ast::as<ast::Call>(node)) {
            return source_text(call->callee) + "(" + arguments(call->arguments) + ")";
        }
        if (auto cast = ast::as<ast::Cast>(node)) {
            return source_text(cast->base) == "..." ? source_text(cast->expr_type) + "(" + arguments(cast->arguments) + ")" : source_text(cast->base);
        }
        if (auto cast = ast::as<ast::BitCast>(node)) {
            return source_text(cast->base);
        }
        if (auto lit = ast::as<ast::TypeLiteral>(node)) {
            return source_text(lit->type_literal);
        }
        if (auto type = ast::as<ast::IntType>(node); type && type->bit_size) {
            return number_type(type->is_signed ? "i" : "u", type->endian, *type->bit_size);
        }
        if (auto type = ast::as<ast::FloatType>(node); type && type->bit_size) {
            return number_type("f", type->endian, *type->bit_size);
        }
        if (auto type = ast::as<ast::IdentType>(node)) {
            return source_text(type->ident);
        }
        return "...";
    }
}  // namespace brgen::ast::tool
