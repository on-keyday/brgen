/*license*/
#include "element_width.hpp"
#include <core/ast/traverse.h>
#include <functional>
#include <map>

namespace ebmgen {
    namespace ast = brgen::ast;

    namespace {
        constexpr ElementWidth takes_nothing{.none = true};
        constexpr ElementWidth takes_some{.some = true};
        constexpr ElementWidth unknown{.none = true, .some = true};

        struct WidthAnalysis {
            // What is known so far of the formats that were met. A format that contains itself
            // needs several rounds: every round only adds what is possible.
            std::map<const ast::StructType*, ElementWidth> known;
            std::map<const ast::StructType*, bool> visited;
            bool changed = false;

            ElementWidth of_type(const std::shared_ptr<ast::Type>& type) {
                if (!type) {
                    return unknown;
                }
                if (auto ident = ast::as<ast::IdentType>(type)) {
                    return of_type(ident->base.lock());
                }
                if (auto enum_ = ast::as<ast::EnumType>(type)) {
                    auto base = enum_->base.lock();
                    return base && base->base_type ? of_type(base->base_type) : unknown;
                }
                if (auto array = ast::as<ast::ArrayType>(type)) {
                    if (array->length_value) {
                        return *array->length_value == 0 ? takes_nothing : of_type(array->element_type);
                    }
                    return {.none = true, .some = of_type(array->element_type).some};
                }
                if (auto struct_ = ast::as<ast::StructType>(type)) {
                    return of_struct(*struct_);
                }
                if (auto branches = ast::as<ast::StructUnionType>(type)) {
                    ElementWidth width{.none = !branches->exhaustive};
                    for (auto& branch : branches->structs) {
                        const auto w = of_struct(*branch);
                        width.none = width.none || w.none;
                        width.some = width.some || w.some;
                    }
                    return width;
                }
                if (ast::as<ast::UnionType>(type)) {
                    return takes_nothing;  // another name for fields inside of the branches
                }
                if (ast::as<ast::IntType>(type) || ast::as<ast::FloatType>(type) || ast::as<ast::StrLiteralType>(type)) {
                    if (type->bit_size) {
                        return *type->bit_size == 0 ? takes_nothing : takes_some;
                    }
                }
                return unknown;
            }

            ElementWidth of_field(const ast::Field& field) {
                if (field.is_state_variable) {
                    return takes_nothing;
                }
                if (auto args = field.arguments) {
                    if (args->sub_byte_begin || args->sub_byte_expr) {
                        return takes_nothing;  // read at its offset, or from other data
                    }
                    if (args->peek) {
                        if (!args->peek_value) {
                            return unknown;
                        }
                        if (*args->peek_value) {
                            return takes_nothing;
                        }
                    }
                    if (args->alignment) {
                        return unknown;
                    }
                    if (args->sub_byte_length && !ast::as<ast::Range>(args->sub_byte_length)) {
                        auto literal = ast::as<ast::IntLiteral>(args->sub_byte_length);
                        auto length = literal ? literal->parse_as<std::uint64_t>() : std::nullopt;
                        if (!length) {
                            return unknown;
                        }
                        return *length == 0 ? takes_nothing : takes_some;
                    }
                }
                return of_type(field.field_type);
            }

            // Reads that are not a field: input.get(), and input.backward(), which goes back
            void add_operations(const std::shared_ptr<ast::Node>& root, ElementWidth& width) {
                std::function<void(const std::shared_ptr<ast::Node>&)> walk = [&](const std::shared_ptr<ast::Node>& node) {
                    if (!node) {
                        return;
                    }
                    if (auto io = ast::as<ast::IOOperation>(node)) {
                        if (io->method == ast::IOMethod::input_get || io->method == ast::IOMethod::input_backward) {
                            width.some = true;
                        }
                        if (io->method == ast::IOMethod::input_backward) {
                            width.none = true;
                        }
                    }
                    ast::traverse(node, walk);
                };
                walk(root);
            }

            ElementWidth of_struct(const ast::StructType& type) {
                if (visited[&type]) {
                    return known[&type];
                }
                visited[&type] = true;
                ElementWidth width = takes_nothing;
                auto base = type.base.lock();
                auto format = ast::as<ast::Format>(base);
                if (format && format->decode_fn.lock()) {
                    width = unknown;
                }
                else {
                    bool ends = true;
                    for (auto& member : type.fields) {
                        auto field = ast::as<ast::Field>(member);
                        if (!field) {
                            continue;
                        }
                        const auto w = of_field(*field);
                        ends = ends && (w.none || w.some);
                        width.none = width.none && w.none;
                        width.some = width.some || w.some;
                    }
                    if (!ends) {
                        width = {};
                    }
                    else if (base) {
                        add_operations(base, width);
                    }
                }
                auto& stored = known[&type];
                if (stored != width) {
                    stored = {.none = stored.none || width.none, .some = stored.some || width.some};
                    changed = true;
                }
                return stored;
            }
        };
    }  // namespace

    ElementWidth decoded_width(const std::shared_ptr<ast::Type>& type) {
        WidthAnalysis analysis;
        ElementWidth width;
        do {
            analysis.changed = false;
            analysis.visited.clear();
            width = analysis.of_type(type);
        } while (analysis.changed);
        return width;
    }
}  // namespace ebmgen
