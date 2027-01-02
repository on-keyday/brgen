/*license*/

#include "peek.hpp"
#include <core/ast/traverse.h>
#include <core/ast/tool/ident.h>
#include <core/ast/tool/source_text.h>
#include <functional>
#include <format>
#include <optional>
#include <set>

namespace ebmgen {

    bool is_peek_field(const ast::Field& field) {
        return field.arguments && field.arguments->peek && field.arguments->peek_value != 0;
    }

    namespace {
        std::string peek_name(const ast::Field& field) {
            std::string name = field.ident ? field.ident->ident : "(no name)";
            if (auto belong = field.belong.lock(); belong && belong->ident) {
                name = belong->ident->ident + "." + name;
            }
            return name;
        }

        auto refuse_peek(const ast::Field& peek, std::string_view why) {
            return unexpect_error("field {}: (input.peek = ...) is not supported here: {}", peek_name(peek), why);
        }

        // the integer that a field of this type is written as; null if it is not one
        std::shared_ptr<ast::IntType> as_int_type(const std::shared_ptr<ast::Type>& type) {
            if (ast::as<ast::IntType>(type)) {
                return ast::cast_to<ast::IntType>(type);
            }
            if (auto ident = ast::as<ast::IdentType>(type)) {
                return as_int_type(ident->base.lock());
            }
            if (auto enum_ = ast::as<ast::EnumType>(type)) {
                auto base = enum_->base.lock();
                return base ? as_int_type(base->base_type) : nullptr;
            }
            return nullptr;
        }

        std::shared_ptr<ast::Format> as_format(const std::shared_ptr<ast::Type>& type) {
            if (auto ident = ast::as<ast::IdentType>(type)) {
                return as_format(ident->base.lock());
            }
            if (auto struct_ = ast::as<ast::StructType>(type)) {
                if (auto base = struct_->base.lock(); ast::as<ast::Format>(base)) {
                    return ast::cast_to<ast::Format>(base);
                }
            }
            return nullptr;
        }

        // Whether a condition can be evaluated again later in the same encode, with the same
        // result and without a check of its own: fields and constants, compared.
        bool can_repeat(const std::shared_ptr<ast::Expr>& expr) {
            if (!expr) {
                return false;
            }
            if (ast::as<ast::IntLiteral>(expr) || ast::as<ast::BoolLiteral>(expr)) {
                return true;
            }
            if (auto paren = ast::as<ast::Paren>(expr)) {
                return can_repeat(paren->expr);
            }
            if (auto identity = ast::as<ast::Identity>(expr)) {
                return can_repeat(identity->expr);
            }
            if (auto unary = ast::as<ast::Unary>(expr)) {
                return can_repeat(unary->expr);
            }
            if (auto binary = ast::as<ast::Binary>(expr)) {
                switch (binary->op) {
                    case ast::BinaryOp::equal:
                    case ast::BinaryOp::not_equal:
                    case ast::BinaryOp::less:
                    case ast::BinaryOp::less_or_eq:
                    case ast::BinaryOp::grater:
                    case ast::BinaryOp::grater_or_eq:
                    case ast::BinaryOp::logical_and:
                    case ast::BinaryOp::logical_or:
                    case ast::BinaryOp::bit_and:
                    case ast::BinaryOp::bit_or:
                    case ast::BinaryOp::bit_xor:
                        return can_repeat(binary->left) && can_repeat(binary->right);
                    default:
                        return false;
                }
            }
            if (auto member = ast::as<ast::MemberAccess>(expr)) {
                auto type = ast::as<ast::TypeLiteral>(member->target) ? ast::as<ast::TypeLiteral>(member->target)->type_literal : nullptr;
                auto ident = ast::as<ast::IdentType>(type);
                if (ident && ast::as<ast::EnumType>(ident->base.lock())) {
                    return true;  // Tag.boolean
                }
                return member->member && member->member->usage != ast::IdentUsage::reference_builtin_fn &&
                       can_repeat(member->target) && can_repeat(member->member);
            }
            if (ast::as<ast::Ident>(expr)) {
                auto base = ast::tool::lookup_base(ast::cast_to<ast::Ident>(expr));
                auto defined = base ? base->first->base.lock() : nullptr;
                if (auto field = ast::as<ast::Field>(defined)) {
                    return !field->is_state_variable && !ast::as<ast::UnionType>(field->field_type);
                }
                return ast::as<ast::EnumMember>(defined) || expr->constant_level == ast::ConstantLevel::constant;
            }
            return false;
        }

        // Calls nothing and reads nothing from the input; its position can be used.
        bool has_no_effect(const std::shared_ptr<ast::Node>& node) {
            if (!node || ast::as<ast::Type>(node)) {
                return true;
            }
            if (ast::as<ast::Call>(node)) {
                return false;
            }
            if (auto io = ast::as<ast::IOOperation>(node)) {
                return io->method == ast::IOMethod::input_offset || io->method == ast::IOMethod::input_bit_offset;
            }
            if (auto binary = ast::as<ast::Binary>(node); binary && ast::is_assign_op(binary->op)) {
                return false;
            }
            bool ok = true;
            ast::traverse(node, [&](auto&& child) {
                ok = ok && has_no_effect(child);
            });
            return ok;
        }

        // `a == 1` and the like: neither reads, writes nor changes anything
        bool is_plain_check(const std::shared_ptr<ast::Node>& node) {
            std::shared_ptr<ast::Expr> cond;
            if (auto assertion = ast::as<ast::Assert>(node)) {
                cond = assertion->cond;
            }
            else if (auto binary = ast::as<ast::Binary>(node)) {
                if (ast::is_assign_op(binary->op)) {
                    return false;
                }
                cond = ast::cast_to<ast::Expr>(node);
            }
            return cond && has_no_effect(cond);
        }

        // `..`: nothing
        bool is_empty_statement(const std::shared_ptr<ast::Node>& node) {
            auto range = ast::as<ast::Range>(node);
            return range && !range->start && !range->end;
        }

        // a declaration that is not in the stream
        bool is_declaration(const std::shared_ptr<ast::Node>& node) {
            if (auto field = ast::as<ast::Field>(node)) {
                return field->is_state_variable || ast::as<ast::UnionType>(field->field_type);
            }
            return ast::as<ast::Member>(node) || ast::as<ast::Metadata>(node);
        }

        struct PeekWalk {
            const std::shared_ptr<ast::Field>& peek;
            const std::shared_ptr<ast::IntType>& type;
            std::vector<PeekCheck>& checks;
            std::vector<PeekPath> written;

            // field: what comes next. Goes into formats down to the integer that is written first.
            expected<void> find_next(const std::shared_ptr<ast::Field>& field, PeekCheck& check, std::set<const ast::Node*>& entered) {
                const auto name = peek_name(*field);
                if (auto& args = field->arguments; args && (args->alignment || args->sub_byte_expr || args->sub_byte_length || args->sub_byte_begin ||
                                                            args->peek || args->type_map || !args->metadata.empty())) {
                    return refuse_peek(*peek, std::format("the next field {} has an argument that changes how it is read", name));
                }
                check.next.push_back(field);
                if (auto next_type = as_int_type(field->field_type)) {
                    if (next_type->bit_size != type->bit_size || next_type->is_signed != type->is_signed) {
                        return refuse_peek(*peek, std::format("the next field {} is not an integer of the same width and sign", name));
                    }
                    // the byte order can come from input.endian: check_peeked_value compares it
                    return {};
                }
                auto format = as_format(field->field_type);
                if (!format) {
                    return refuse_peek(*peek, std::format("the next field {} is not an integer", name));
                }
                if (!entered.insert(format.get()).second) {
                    return refuse_peek(*peek, std::format("the next field {} contains itself", name));
                }
                if (format->encode_fn.lock() || format->decode_fn.lock() || (format->body->struct_type && format->body->struct_type->type_map)) {
                    return refuse_peek(*peek, std::format("format {} of the next field does not write its fields one by one", format->ident->ident));
                }
                for (auto& element : format->body->elements) {
                    if (is_declaration(element) || is_plain_check(element)) {
                        continue;
                    }
                    if (ast::as<ast::Field>(element)) {
                        return find_next(ast::cast_to<ast::Field>(element), check, entered);
                    }
                    if (ast::as<ast::SpecifyOrder>(element) && *type->bit_size == 8) {
                        continue;
                    }
                    break;
                }
                return refuse_peek(*peek, std::format("format {} of the next field does not start with a field", format->ident->ident));
            }

            // Whether a way through these statements writes no field, so that what comes after
            // them can be the next one. path: how this place was reached.
            expected<bool> walk(const std::vector<std::shared_ptr<ast::Node>>& elements, size_t from, const PeekPath& path) {
                for (size_t i = from; i < elements.size(); i++) {
                    auto& element = elements[i];
                    if (is_declaration(element) || is_plain_check(element) || is_empty_statement(element)) {
                        continue;
                    }
                    if (ast::as<ast::ExplicitError>(element)) {
                        return false;
                    }
                    if (ast::as<ast::Field>(element)) {
                        PeekCheck check{.peek = peek, .already_written = written};
                        std::set<const ast::Node*> entered;
                        MAYBE_VOID(found, find_next(ast::cast_to<ast::Field>(element), check, entered));
                        for (auto& before : check.already_written) {
                            for (auto& [cond, _] : before) {
                                if (!can_repeat(cond)) {
                                    return refuse_peek(*peek, std::format("whether {} is the next field depends on `{}`, which is not only fields and constants",
                                                                          peek_name(*check.next[0]), ast::tool::source_text(cond)));
                                }
                            }
                        }
                        checks.push_back(std::move(check));
                        return false;
                    }
                    if (ast::as<ast::If>(element)) {
                        MAYBE(open, walk_if(ast::cast_to<ast::If>(element), path));
                        if (!open) {
                            return false;
                        }
                        continue;
                    }
                    if (ast::as<ast::Match>(element)) {
                        MAYBE(open, walk_match(ast::cast_to<ast::Match>(element)));
                        if (!open) {
                            return false;
                        }
                        continue;
                    }
                    return refuse_peek(*peek, "only checks, `if` and `match` can be between it and the next field");
                }
                return true;
            }

            expected<bool> walk_node(const std::shared_ptr<ast::Node>& node, const PeekPath& path) {
                if (auto block = ast::as<ast::IndentBlock>(node)) {
                    return walk(block->elements, 0, path);
                }
                if (auto scoped = ast::as<ast::ScopedStatement>(node)) {
                    return walk({scoped->statement}, 0, path);
                }
                return walk({node}, 0, path);
            }

            expected<bool> walk_if(std::shared_ptr<ast::If> node, const PeekPath& path) {
                PeekPath before = path;  // and no earlier condition of the chain holds
                bool any_open = false;
                while (true) {
                    PeekPath here = before;
                    const auto known_checks = checks.size();
                    here.emplace_back(node->cond->expr, true);
                    MAYBE(open, walk_node(node->then, here));
                    if (!open && checks.size() != known_checks) {  // not for an error(...)
                        written.push_back(here);
                    }
                    any_open = any_open || open;
                    before.emplace_back(node->cond->expr, false);
                    if (!node->els) {
                        return true;
                    }
                    if (ast::as<ast::If>(node->els)) {
                        node = ast::cast_to<ast::If>(node->els);
                        continue;
                    }
                    const auto before_else = checks.size();
                    MAYBE(else_open, walk_node(node->els, before));
                    if (!else_open && checks.size() != before_else) {
                        written.push_back(before);
                    }
                    return any_open || else_open;
                }
            }

            expected<bool> walk_match(const std::shared_ptr<ast::Match>& node) {
                const auto known = written;
                const auto known_checks = checks.size();
                bool any_open = false;
                bool has_default = false;
                for (auto& branch : node->branch) {
                    has_default = has_default || is_empty_statement(branch->cond->expr);
                    written = known;
                    // inside of the branch its own condition needs no mention
                    MAYBE(open, walk_node(branch->then, {}));
                    any_open = any_open || open;
                    if (open && written.size() != known.size()) {
                        return refuse_peek(*peek, "a branch of the `match` after it writes a field only sometimes");
                    }
                }
                written = known;
                if (!any_open && has_default) {
                    return false;
                }
                if (checks.size() == known_checks) {
                    return true;  // no branch writes a field
                }
                return refuse_peek(*peek, has_default ? "only some branches of the `match` after it write a field"
                                                      : "the `match` after it has no branch `..`, so nothing may be written; add one, for example `.. => error(\"...\")`");
            }
        };
    }  // namespace

    expected<std::shared_ptr<ast::IntType>> peek_int_type(const ast::Field& field) {
        auto type = as_int_type(field.field_type);
        if (!type || !type->bit_size || *type->bit_size == 0 || *type->bit_size % 8 != 0 || *type->bit_size > 64) {
            return refuse_peek(field, "its type is not an integer of whole bytes");
        }
        if (field.bit_alignment != ast::BitAlignment::byte_aligned) {
            return refuse_peek(field, "it does not start at a byte");
        }
        if (!field.arguments->peek_value) {
            return refuse_peek(field, "the value of input.peek is not a constant");
        }
        if (auto& args = field.arguments; args->alignment || args->sub_byte_expr || args->sub_byte_length || args->sub_byte_begin || args->type_map || !args->metadata.empty()) {
            return refuse_peek(field, "it has another argument that changes how it is read");
        }
        if (ast::as<ast::Function>(field.belong.lock())) {
            return refuse_peek(field, "it is in a function; use input.peek() there");
        }
        return type;
    }

    expected<std::vector<PeekCheck>> find_peek_checks(const ast::IndentBlock& block) {
        std::vector<PeekCheck> checks;
        for (size_t i = 0; i < block.elements.size(); i++) {
            auto field = ast::as<ast::Field>(block.elements[i]);
            if (!field || field->is_state_variable || !is_peek_field(*field)) {
                continue;
            }
            auto peek = ast::cast_to<ast::Field>(block.elements[i]);
            MAYBE(type, peek_int_type(*peek));
            if (block.struct_type && block.struct_type->type_map) {
                return refuse_peek(*peek, "its format is read as one integer (config.type)");
            }
            PeekWalk walk{.peek = peek, .type = type, .checks = checks};
            MAYBE(open, walk.walk(block.elements, i + 1, {}));
            if (open) {
                return refuse_peek(*peek, "nothing may follow it in the same statements, and encode could not tell what the next value is");
            }
        }
        return checks;
    }
}  // namespace ebmgen
