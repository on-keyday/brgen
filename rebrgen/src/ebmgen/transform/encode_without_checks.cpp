/*license*/
#include <set>
#include <tuple>
#include <unordered_set>
#include "function_cloner.hpp"

// --encode-without-checks (ADR 0087): a second function for each encode, `encode_without_checks`, that writes
// what is in the object though a decode would refuse it: for the tests of the one that reads it.
//
// The copy leaves out what the .bgn says about the values: its checks and its error(...), the comparison of the
// length of an array with its length in the .bgn, and that `input = data` makes data and its length again. An
// array is written with the elements that it has. What protects the memory and what has no bytes to write stays:
// the end of the output, an index, a member of a union that is not there, a number that does not fit its width.

namespace ebmgen {
    namespace {
        struct WithoutChecks : FunctionCloner {
            WithoutChecks(TransformContext& tctx)
                : FunctionCloner(tctx, "encode_without_checks") {}

            // The arrays of the function that is copied now whose write can have another length
            std::unordered_set<std::uint64_t> resizable;

            // The array that the loops of the WRITE_DATA that is copied now go over
            struct LoopLength {
                std::uint64_t length;      // the length in the .bgn
                ebm::ExpressionRef array;  // the copy of the array
            };
            std::optional<LoopLength> loop_length;
            // array -> the length in the .bgn
            std::unordered_map<std::uint64_t, std::uint64_t> length_of;

            std::uint64_t canonical(ebm::ExpressionRef ref) {
                auto* expr = ctx.repository().get_expression(ref);
                return get_id(expr ? expr->id : ref);
            }

            // the expression without the casts to usize that the lowering of a loop puts around a length
            const ebm::Expression* length_source(std::uint64_t id) {
                ebm::ExpressionRef ref;
                ref.id = *varint(id);
                auto* expr = ctx.repository().get_expression(ref);
                while (expr) {
                    auto* cast = expr->body.type_cast_desc();
                    if (!cast || cast->cast_kind != ebm::CastType::INT_TO_USIZE) {
                        break;
                    }
                    expr = ctx.repository().get_expression(cast->source_expr);
                }
                return expr;
            }

            // the same expression, or the same number: the literal of the check and the one of the loop can have
            // other types
            bool same_length(ebm::ExpressionRef a, std::uint64_t b) {
                auto* x = length_source(get_id(a));
                auto* y = length_source(b);
                if (!x || !y) {
                    return false;
                }
                return get_id(x->id) == get_id(y->id) ||
                       (x->body.kind == ebm::ExpressionKind::LITERAL_INT && y->body.kind == ebm::ExpressionKind::LITERAL_INT &&
                        x->body.int_value()->value() == y->body.int_value()->value());
            }

            expected<ebm::StatementRef> clone_stmt(ebm::StatementRef ref) override;
            expected<ebm::ExpressionRef> clone_expr(ebm::ExpressionRef ref) override;

            expected<ebm::StatementRef> add_copy(ebm::StatementRef id, ebm::StatementBody&& body) {
                // unique: see VerySlowDeriver::clone_stmt
                MAYBE(added, ctx.repository().add_statement_unique(id, std::move(body)));
                cloned_stmts.push_back(added);
                return added;
            }

            void scan(ebm::StatementRef root) {
                resizable.clear();
                length_of.clear();
                std::unordered_set<std::uint64_t> checked, seen;
                std::vector<ebm::StatementRef> rest{root};
                while (!rest.empty()) {
                    auto ref = rest.back();
                    rest.pop_back();
                    auto* stmt = ctx.repository().get_statement(ref);
                    if (!stmt || is_decl_boundary(stmt->body.kind) || !seen.insert(get_id(stmt->id)).second) {
                        continue;
                    }
                    if (auto* io = stmt->body.write_data(); io && !is_nil(io->target)) {
                        auto* lowered = io->lowered_statement();
                        if (!lowered || lowered->lowering_type == ebm::LoweringIOType::ARRAY_FOR_EACH) {
                            resizable.insert(canonical(io->target));
                        }
                    }
                    if (auto* loop = stmt->body.loop(); loop && loop->collection()) {
                        // the bytes of a field with input.map: the loop has the length of the array already
                        if (auto* size = ctx.repository().get_expression(*loop->collection()); size && size->body.array_expr()) {
                            resizable.insert(canonical(*size->body.array_expr()));
                        }
                    }
                    if (auto* check = stmt->body.length_check(); check && check->length_check_type == ebm::LengthCheckType::ENCODE_VECTOR_LENGTH) {
                        if (auto* size = ctx.repository().get_expression(check->target); size && size->body.array_expr()) {
                            length_of[canonical(*size->body.array_expr())] = canonical(check->expected_length);
                        }
                    }
                    stmt->body.visit([&](auto&& visitor, const char* name, auto&& val) -> void {
                        using U = std::decay_t<decltype(val)>;
                        if constexpr (std::is_same_v<U, ebm::StatementRef>) {
                            if (!is_nil(val)) {
                                rest.push_back(val);
                            }
                        }
                        else if constexpr (std::is_same_v<U, ebm::LoweredStatementRef>) {
                            if (!is_nil(val.id)) {
                                rest.push_back(val.id);
                            }
                        }
                        else if constexpr (std::is_same_v<U, ebm::WeakStatementRef> || std::is_same_v<U, ebm::ExpressionRef> ||
                                           std::is_same_v<U, ebm::LoweredExpressionRef> || std::is_same_v<U, ebm::TypeRef> ||
                                           std::is_same_v<U, ebm::IdentifierRef> || std::is_same_v<U, ebm::StringRef> || std::is_same_v<U, ebm::AnyRef>) {
                        }
                        else
                            VISITOR_RECURSE_CONTAINER(visitor, name, val)
                        else VISITOR_RECURSE(visitor, name, val)
                    });
                }
            }

            // is the statement only a check of the .bgn
            bool is_check(const ebm::Statement& stmt, ebm::StatementRef ref) {
                if (stmt.body.kind == ebm::StatementKind::ASSERT || ctx.state().is_encode_check(ref) || ctx.state().is_encode_check(stmt.id)) {
                    return true;
                }
                auto* check = stmt.body.length_check();
                if (!check || check->length_check_type != ebm::LengthCheckType::ENCODE_VECTOR_LENGTH) {
                    return false;
                }
                // the elements of an array in a bit group are written one by one: another length has no meaning there
                auto* size = ctx.repository().get_expression(check->target);
                return size && size->body.array_expr() && resizable.contains(canonical(*size->body.array_expr()));
            }

            // `magic :"PNG"`: the encode writes the literal, this one what is in the field
            bool is_named_literal(const ebm::IOData& io) {
                auto* lowered = io.lowered_statement();
                if (!lowered || lowered->lowering_type != ebm::LoweringIOType::STRING_FOR_EACH || is_nil(io.target)) {
                    return false;
                }
                auto* field = ctx.repository().get_statement(from_weak(io.field));
                auto* decl = field ? field->body.field_decl() : nullptr;
                return decl && !is_nil(decl->name);
            }

            expected<void> write_all_elements(ebm::IOData& io) {
                EBM_ARRAY_SIZE(size, io.target);
                const bool elements = io.size.unit == ebm::SizeUnit::ELEMENT_FIXED || io.size.unit == ebm::SizeUnit::ELEMENT_DYNAMIC;
                MAYBE(dynamic, make_dynamic_size(size, elements ? ebm::SizeUnit::ELEMENT_DYNAMIC : ebm::SizeUnit::BYTE_DYNAMIC));
                io.size = dynamic;
                return {};
            }

            // the calls of the functions before the one that is copied now
            std::unordered_set<std::uint64_t> calls_seen;

            bool has_call(ebm::ExpressionRef ref) {
                auto* expr = is_nil(ref) ? nullptr : ctx.repository().get_expression(ref);
                if (!expr) {
                    return false;
                }
                if (expr->body.kind == ebm::ExpressionKind::CALL) {
                    return true;
                }
                bool found = false;
                expr->body.visit([&](auto&& visitor, const char* name, auto&& val) -> void {
                    using U = std::decay_t<decltype(val)>;
                    if constexpr (std::is_same_v<U, ebm::ExpressionRef>) {
                        found = found || has_call(val);
                    }
                    else {
                        VISITOR_RECURSE(visitor, name, val)
                        else VISITOR_RECURSE_ARRAY(visitor, name, val)
                    }
                });
                return found;
            }

            // Is nothing left of it: an `if` or a `match` that had only checks inside. A call in the condition
            // stays: it can change something.
            bool does_nothing(const ebm::StatementBody& body) {
                auto nothing = [&](ebm::StatementRef ref) {
                    auto* stmt = is_nil(ref) ? nullptr : ctx.repository().get_statement(ref);
                    return !stmt || does_nothing(stmt->body);
                };
                if (auto* block = body.block()) {
                    return std::ranges::all_of(block->container, nothing);
                }
                if (auto* branch = body.if_statement()) {
                    return !has_call(branch->condition.cond) && nothing(branch->then_block) && nothing(branch->else_block);
                }
                if (auto* branch = body.match_branch()) {
                    return !has_call(branch->condition.cond) && nothing(branch->body);
                }
                if (auto* match = body.match_statement()) {
                    return !has_call(match->target) && std::ranges::all_of(match->branches.container, nothing);
                }
                return false;
            }

            // `data :[half(n)]u8`: half(n) is called in front of the write of data, and the write of the copy does
            // not have the length. A call for a value that nothing in the copy reads is left out.
            void remove_unused_calls(ebm::StatementRef body) {
                struct Call {
                    std::uint64_t variable;  // of the original: the references to it are bound to the copy later
                    ebm::StatementRef declaration, statement;
                };
                std::vector<Call> calls;
                for (auto& [variable, call] : ctx.state().get_encode_calls_for_value()) {
                    auto declaration = stmt_map.find(get_id(variable)), statement = stmt_map.find(get_id(call));
                    if (declaration == stmt_map.end() || (!is_nil(call) && statement == stmt_map.end()) ||
                        !calls_seen.insert(get_id(variable)).second) {
                        continue;  // not of this function
                    }
                    calls.push_back({get_id(variable), declaration->second, is_nil(call) ? call : statement->second});
                }
                // one call can be for the argument of another one
                for (bool removed = !calls.empty(); removed;) {
                    std::unordered_map<std::uint64_t, std::uint64_t> call_of;
                    for (auto& c : calls) {
                        if (!is_nil(c.statement)) {
                            call_of[get_id(c.statement)] = c.variable;
                        }
                    }
                    const auto used = variables_used(body, call_of);
                    removed = std::erase_if(calls, [&](const Call& c) {
                                  if (used.contains(c.variable)) {
                                      return false;
                                  }
                                  for (auto& ref : {c.declaration, c.statement}) {
                                      if (auto* stmt = is_nil(ref) ? nullptr : ctx.repository().get_statement(ref)) {
                                          stmt->body = make_block(ebm::Block{});
                                      }
                                  }
                                  return true;
                              }) != 0;
                }
            }

            // The declarations that the identifiers under root name; not the one that a statement of call_of sets
            std::unordered_set<std::uint64_t> variables_used(ebm::StatementRef root, const std::unordered_map<std::uint64_t, std::uint64_t>& call_of) {
                struct Item {
                    bool is_expr;
                    std::uint64_t id;
                    std::uint64_t set;  // the variable that the call around it is for, or 0
                };
                std::unordered_set<std::uint64_t> used;
                std::set<std::tuple<bool, std::uint64_t, std::uint64_t>> seen;
                std::vector<Item> rest{{false, get_id(root), 0}};
                while (!rest.empty()) {
                    auto item = rest.back();
                    rest.pop_back();
                    if (!seen.emplace(item.is_expr, item.id, item.set).second) {
                        continue;
                    }
                    auto visit = [&](auto& body) {
                        body.visit([&](auto&& visitor, const char* name, auto&& val) -> void {
                            using U = std::decay_t<decltype(val)>;
                            if constexpr (std::is_same_v<U, ebm::StatementRef> || std::is_same_v<U, ebm::ExpressionRef>) {
                                if (!is_nil(val)) {
                                    rest.push_back({std::is_same_v<U, ebm::ExpressionRef>, get_id(val), item.set});
                                }
                            }
                            else if constexpr (std::is_same_v<U, ebm::LoweredStatementRef> || std::is_same_v<U, ebm::LoweredExpressionRef>) {
                                if (!is_nil(val.id)) {
                                    rest.push_back({std::is_same_v<U, ebm::LoweredExpressionRef>, get_id(val.id), item.set});
                                }
                            }
                            else if constexpr (std::is_same_v<U, ebm::WeakStatementRef> || std::is_same_v<U, ebm::TypeRef> ||
                                               std::is_same_v<U, ebm::IdentifierRef> || std::is_same_v<U, ebm::StringRef> || std::is_same_v<U, ebm::AnyRef>) {
                            }
                            else
                                VISITOR_RECURSE_CONTAINER(visitor, name, val)
                            else VISITOR_RECURSE(visitor, name, val)
                        });
                    };
                    if (item.is_expr) {
                        ebm::ExpressionRef ref;
                        ref.id = *varint(item.id);
                        auto* expr = ctx.repository().get_expression(ref);
                        if (!expr) {
                            continue;
                        }
                        if (expr->body.kind == ebm::ExpressionKind::IDENTIFIER) {
                            if (auto id = get_id(from_weak(*expr->body.id())); id != item.set) {
                                used.insert(id);
                            }
                        }
                        visit(expr->body);
                        continue;
                    }
                    ebm::StatementRef ref;
                    ref.id = *varint(item.id);
                    auto* stmt = ctx.repository().get_statement(ref);
                    if (!stmt || is_decl_boundary(stmt->body.kind)) {
                        continue;
                    }
                    if (auto it = call_of.find(item.id); it != call_of.end()) {
                        item.set = it->second;
                    }
                    visit(stmt->body);
                }
                return used;
            }

            expected<void> derive_one(ebm::StatementRef orig_ref, ebm::StatementRef copy_ref) {
                MAYBE(orig_stmt, ctx.repository().get_statement(orig_ref));
                ebm::FunctionDecl func = *orig_stmt.body.func_decl();
                MAYBE(name, tctx.identifier_repository().get(func.name));
                // encode, or encode_impl next to a wrapper
                auto text = name.body.data;
                constexpr std::string_view encode = "encode";
                if (!text.starts_with(encode)) {
                    return unexpect_error("encode_without_checks: unexpected name of an encode: {}", text);
                }
                text.insert(encode.size(), "_without_checks");
                EBMA_ADD_IDENTIFIER(name_ref, text);
                ebm::Block params;
                for (auto& param : func.params.container) {
                    MAYBE(copied, clone_stmt(param));
                    append(params, copied);
                }
                scan(func.body);
                MAYBE(body, clone_stmt(func.body));
                remove_unused_calls(body);
                func.name = name_ref;
                func.params = std::move(params);
                func.body = body;
                if (auto* wrapper = func.wrapper_function()) {
                    auto it = stmt_map.find(get_id(*wrapper));
                    if (it == stmt_map.end()) {
                        return unexpect_error("encode_without_checks: the wrapper of {} has no copy", name.body.data);
                    }
                    func.wrapper_function(it->second);
                }
                const auto parent = func.parent_format;
                const bool is_wrapper = func.attribute.is_wrapper();
                ebm::StatementBody stmt_body;
                stmt_body.kind = ebm::StatementKind::FUNCTION_DECL;
                stmt_body.func_decl(std::move(func));
                EBMA_ADD_STATEMENT(added, copy_ref, std::move(stmt_body));
                // a wrapper is written with the function that it is of
                if (!is_wrapper) {
                    MAYBE_VOID(registered, register_method(parent, added));
                }
                return {};
            }
        };

        expected<ebm::StatementRef> WithoutChecks::clone_stmt(ebm::StatementRef ref) {
            if (is_nil(ref)) {
                return ref;
            }
            if (auto it = stmt_map.find(get_id(ref)); it != stmt_map.end()) {
                return it->second;
            }
            MAYBE(stmt, ctx.repository().get_statement(ref));
            if (is_decl_boundary(stmt.body.kind)) {
                return ref;
            }
            if (auto* var = stmt.body.var_decl(); var && var->decl_kind() == ebm::VariableDeclKind::CONSTANT) {
                // encode and decode have the same one; some languages write it outside of them
                return ref;
            }
            MAYBE(new_id, ctx.repository().new_statement_id());
            stmt_map.emplace(get_id(ref), new_id);
            if (is_check(stmt, ref)) {
                return add_copy(new_id, make_block(ebm::Block{}));
            }
            ebm::StatementBody body = stmt.body;  // a copy: what is added moves the repository
            if (auto* range = body.sub_byte_range(); range && range->stream_type == ebm::StreamType::OUTPUT && range->range_type == ebm::SubByteRangeType::bytes) {
                // `x :T(input = input.subrange(n))`: x is written to the output itself, of any length
                MAYBE(parent, clone_stmt(from_weak(range->parent_io_ref)));
                stmt_map[get_id(range->io_ref)] = parent;
                MAYBE(written, clone_stmt(range->io_statement));
                ebm::Block block;
                append(block, written);
                return add_copy(new_id, make_block(std::move(block)));
            }
            const auto outer = loop_length;
            auto* io = body.write_data();
            std::optional<std::uint64_t> array;
            if (io) {
                loop_length.reset();
                if (is_named_literal(*io)) {
                    io->attribute.has_lowered_statement(false);
                    array = canonical(io->target);
                }
                else if (!is_nil(io->target)) {
                    const auto target = canonical(io->target);
                    if (auto it = length_of.find(target); it != length_of.end() && resizable.contains(target)) {
                        array = target;
                        MAYBE(copied, clone_expr(io->target));
                        loop_length = LoopLength{it->second, copied};
                    }
                }
            }
            ebm::ExpressionRef loop_size;
            if (auto* loop = body.loop(); loop && loop_length) {
                // the condition of the loop over the elements (the counter is its own, so no other copy has it)
                EBM_ARRAY_SIZE(size, loop_length->array);
                loop_size = size;
                std::vector<ebm::ExpressionRef> bounds;
                if (auto* condition = loop->condition()) {
                    bounds.push_back(condition->cond);
                }
                for (auto& bound : bounds) {
                    MAYBE(compare, ctx.repository().get_expression(bound));
                    auto compare_body = compare.body;
                    if (!compare_body.right() || !same_length(*compare_body.right(), loop_length->length)) {
                        return unexpect_error("encode_without_checks: the loop over the elements of an array has another bound");
                    }
                    MAYBE(left, clone_expr(*compare_body.left()));
                    compare_body.left(left);
                    compare_body.right(size);
                    MAYBE(compare_id, ctx.repository().new_expression_id());
                    MAYBE(added, ctx.repository().add_expr_unique(compare_id, std::move(compare_body)));
                    cloned_exprs.push_back(added);
                    expr_map[get_id(bound)] = added;
                }
                if (!is_nil(loop->lowered_statement.id)) {
                    // the same loop with a condition; the other references to it find this copy
                    MAYBE(copied, clone_stmt(loop->lowered_statement.id));
                    (void)copied;
                }
                loop_length.reset();  // a loop inside of it has a length of its own
            }
            MAYBE_VOID(rewritten, rewrite_refs(body));
            if (auto* loop = body.loop(); loop && !is_nil(loop_size)) {
                if (loop->collection()) {
                    loop->collection(loop_size);
                }
            }
            loop_length = outer;
            if (io && array) {
                MAYBE_VOID(all, write_all_elements(*io));
            }
            if ((body.kind == ebm::StatementKind::IF_STATEMENT || body.kind == ebm::StatementKind::MATCH_STATEMENT) && does_nothing(body)) {
                return add_copy(new_id, make_block(ebm::Block{}));
            }
            return add_copy(new_id, std::move(body));
        }

        expected<ebm::ExpressionRef> WithoutChecks::clone_expr(ebm::ExpressionRef ref) {
            if (is_nil(ref)) {
                return ref;
            }
            if (auto it = expr_map.find(get_id(ref)); it != expr_map.end()) {
                return it->second;
            }
            MAYBE(expr, ctx.repository().get_expression(ref));
            ebm::ExpressionBody body = expr.body;
            MAYBE(new_id, ctx.repository().new_expression_id());
            expr_map.emplace(get_id(ref), new_id);
            MAYBE_VOID(rewritten, rewrite_refs(body));
            MAYBE(added, ctx.repository().add_expr_unique(new_id, std::move(body)));
            cloned_exprs.push_back(added);
            return added;
        }
    }  // namespace

    expected<void> derive_encode_without_checks(TransformContext& tctx) {
        for (auto& identifier : tctx.identifier_repository().get_all()) {
            // encodeWithoutChecks and the like: how some languages write it
            std::string name;
            for (auto c : identifier.body.data) {
                if (c != '_') {
                    name += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
                }
            }
            if (name == "encodewithoutchecks" || name == "appendwithoutchecks") {
                return unexpect_error("--encode-without-checks adds a function encode_without_checks to each format, but the .bgn has the name {} already", identifier.body.data);
            }
        }
        WithoutChecks deriver{tctx};
        std::vector<std::pair<ebm::StatementRef, ebm::StatementRef>> functions;
        std::vector<ebm::StatementRef> encodes;
        for (auto& stmt : tctx.statement_repository().get_all()) {
            if (auto* func = stmt.body.func_decl(); func && func->kind == ebm::FunctionKind::ENCODE) {
                encodes.push_back(stmt.id);
            }
        }
        for (auto& encode : encodes) {
            MAYBE(id, tctx.context().repository().new_statement_id());
            functions.emplace_back(encode, id);
            // a call in a copy goes to the copy
            deriver.stmt_map.emplace(get_id(encode), id);
        }
        for (auto& [encode, copy] : functions) {
            MAYBE_VOID(derived, deriver.derive_one(encode, copy));
        }
        return deriver.rebind_weak_refs();
    }
}  // namespace ebmgen
