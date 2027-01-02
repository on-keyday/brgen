#pragma once

#include <memory>
#include <core/ast/ast.h>
#include <ebm/extended_binary_module.hpp>
#include "common.hpp"
namespace ebmgen {
    // Function to convert brgen AST to ExtendedBinaryModule
    // This will be the main entry point for the conversion logic
    struct Option {
        bool not_remove_unused = false;  // for debug transformation
        bool verify_uniqueness = false;  // verify uniqueness of identifiers
        bool very_slow_bit_ops = false;  // derive bit-stream (very slow bit ops) encode/decode variants (ADR 0046)
        bool encode_without_checks = false;  // a second encode that writes values that a decode refuses (ADR 0087)
        bool function_checks = true;  // a function that reads outside of an array, or divides by 0, can fail (ADR 0057)
        std::function<void(const char*)> timer_cb;
    };

    struct Output {
    };

    expected<Output> convert_ast_to_ebm(std::shared_ptr<brgen::ast::Node>& ast_root, std::vector<std::string>&& files, ebm::ExtendedBinaryModule& ebm, Option opt);

}  // namespace ebmgen
