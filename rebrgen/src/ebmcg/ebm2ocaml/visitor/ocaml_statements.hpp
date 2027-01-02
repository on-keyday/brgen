/*license*/
#pragma once
// The statements of ebm2ocaml (ADR 0077). Each statement ends with `;` or with `in`; a block is
// `begin ... () end`.
#include "../codegen.hpp"
#include "ocaml_helpers.hpp"
#include "ocaml_codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // The statements of a block, one after another. A variable that no statement after its
    // declaration changes is a `let` (state_flow.hpp); the others are refs. `last` is called with
    // whether a statement is the last one, before it is visited.
    template <typename Ctx, typename Last>
    expected<void> visit_statements(Ctx& ctx, const std::vector<ebm::StatementRef>& items, CodeWriter& w, Last&& last) {
        auto& c = ctx.config();
        // what the statements from i on change
        std::vector<ebmcodegen::util::StateRoots> after(items.size() + 1);
        for (size_t i = items.size(); i-- > 0;) {
            after[i] = after[i + 1];
            auto changed = c.flow->changed_by({items[i]});
            after[i].insert(changed.begin(), changed.end());
        }
        for (size_t i = 0; i < items.size(); i++) {
            c.next_variable_is_let = false;
            if (auto var = ctx.template get_field<"var_decl">(items[i]); var && !var->is_reference()) {
                auto root = c.flow->root_of_declaration(items[i]);
                // (a statement that two variables share stays a ref once one of them is)
                c.next_variable_is_let = root && *root == get_id(items[i]) && !after[i + 1].contains(*root) && !c.ref_variables.contains(get_id(items[i]));
            }
            last(i + 1 == items.size());
            auto item = ctx.visit(items[i]);
            c.next_variable_is_let = false;
            if (!item) {
                return unexpect_error(std::move(item.error()));
            }
            w.write(item->to_writer());
        }
        return {};
    }

    // `begin ... () end` of a block statement
    template <typename Ctx>
    expected<CodeWriter> block_of(Ctx& ctx, ebm::StatementRef ref) {
        if (is_nil(ref)) {
            return ocaml_block(CodeWriter{});
        }
        MAYBE(body, ctx.visit(ref));
        return ocaml_block(std::move(body.to_writer()));
    }

    inline std::string kind_of_error(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "`Short_input";
            case ebm::ErrorKind::VALUE:
                return "`Value";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "`Short_output";
            case ebm::ErrorKind::UNSUPPORTED:
                return "`Unsupported";
            default:
                // the public encode makes it `Value
                return "`Invalid";
        }
    }

    // The path of an error of a read or a write, as a string literal
    template <typename Ctx>
    expected<std::string> io_path(Ctx& ctx, ebm::WeakStatementRef field) {
        MAYBE(path, io_error_path(ctx, from_weak(field)));
        return ocaml_string_literal(path);
    }

    // `(Bgn.read_xx io ...)` of an integer or a float of whole bytes
    inline std::string scalar_read(const ScalarIO& io, Num num, std::string_view io_name, std::string_view path) {
        const std::string big = io.order("false", "true", "Stdlib.Sys.big_endian");
        switch (io.kind) {
            case ScalarIO::Kind::float_:
                if (io.bytes == 4) {
                    return std::format("(Stdlib.Int32.float_of_bits (Stdlib.Int32.of_int (Bgn.read_u32 {} {} {})))", io_name, big, path);
                }
                if (io.bytes == 2) {
                    return std::format("(Bgn.f16_of_bits (Bgn.read_u16 {} {} {}))", io_name, big, path);
                }
                return std::format("(Stdlib.Int64.float_of_bits (Bgn.read_u64 {} {} {}))", io_name, big, path);
            case ScalarIO::Kind::int_:
                if (io.bytes == 8) {
                    return convert_num(Num::int64, num, std::format("(Bgn.read_u64 {} {} {})", io_name, big, path));
                }
                return convert_num(Num::int_, num, std::format("(Bgn.read_int {} {} {} {})", io_name, io.bytes, big, path));
            default:
                if (io.bytes == 8) {
                    return convert_num(Num::int64, num, std::format("(Bgn.read_u64 {} {} {})", io_name, big, path));
                }
                if (io.bytes == 1) {
                    return convert_num(Num::int_, num, std::format("(Bgn.read_u8 {} {})", io_name, path));
                }
                if (io.bytes == 2) {
                    return convert_num(Num::int_, num, std::format("(Bgn.read_u16 {} {} {})", io_name, big, path));
                }
                if (io.bytes == 4) {
                    return convert_num(Num::int_, num, std::format("(Bgn.read_u32 {} {} {})", io_name, big, path));
                }
                return convert_num(Num::int_, num, std::format("(Bgn.read_uint {} {} {} {})", io_name, io.bytes, big, path));
        }
    }

    // `Bgn.write_xx io ... v;` of an integer or a float of whole bytes
    inline std::string scalar_write(const ScalarIO& io, Num num, std::string_view io_name, std::string value) {
        const std::string big = io.order("false", "true", "Stdlib.Sys.big_endian");
        switch (io.kind) {
            case ScalarIO::Kind::float_:
                if (io.bytes == 4) {
                    return std::format("Bgn.write_uint {} 4 {} (Bgn.f32_bits {});", io_name, big, value);
                }
                if (io.bytes == 2) {
                    return std::format("Bgn.write_uint {} 2 {} (Bgn.f16_bits {});", io_name, big, value);
                }
                return std::format("Bgn.write_u64 {} {} (Stdlib.Int64.bits_of_float {});", io_name, big, value);
            default:
                if (io.bytes == 8) {
                    return std::format("Bgn.write_u64 {} {} {};", io_name, big, convert_num(num, Num::int64, value));
                }
                if (io.bytes == 1) {
                    return std::format("Stdlib.Buffer.add_uint8 {} ({} land 0xff);", io_name, convert_num(num, Num::int_, value));
                }
                return std::format("Bgn.write_uint {} {} {} {};", io_name, io.bytes, big, convert_num(num, Num::int_, value));
        }
    }

    // ADR 0039: the bytes that are read or written move the offset of the RuntimeState, where it counts them
    template <typename Ctx>
    void count_offset(Ctx& ctx, ebm::StatementRef io, CodeWriter& w, std::string_view count) {
        if (has_absolute_offset(ctx, io)) {
            // the RuntimeState is named after the first format of the file (ADR 0083)
            const auto rs = "runtime_state.Bgn_t." + ebmcodegen::util::runtime_state_name(ctx);
            w.writeln(rs, ".offset <- ", rs, ".offset + ", atom(std::string(count)), ";");
        }
    }

    // A length or an offset as an int: an Int64 that int does not hold is the largest int (unsigned),
    // so that the input is too short for it
    template <typename Ctx>
    expected<std::string> size_of_expr(Ctx& ctx, ebm::ExpressionRef ref, std::string v) {
        MAYBE(num, num_of_expr(ctx, ref));
        if (num == Num::int64) {
            MAYBE(expr, ctx.get(ref));
            MAYBE(unsigned_, is_unsigned_type(ctx, expr.body.type));
            return std::format("({} {})", unsigned_ ? "Bgn.size_of_u64" : "Bgn.size_of_i64", atom(v));
        }
        return convert_num(num, Num::int_, atom(v));
    }

    // The path of the error of a range: that of the first read or write in it
    template <typename Ctx>
    expected<std::string> range_path(Ctx& ctx, const ebm::SubByteRange& range) {
        std::vector<ebm::StatementRef> pending{range.io_statement};
        while (!pending.empty()) {
            const auto ref = pending.back();
            pending.pop_back();
            MAYBE(stmt, ctx.get(ref));
            if (stmt.body.read_data() || stmt.body.write_data()) {
                return io_error_path(ctx, ref);
            }
            if (auto block = stmt.body.block()) {
                pending.insert(pending.end(), block->container.rbegin(), block->container.rend());
            }
        }
        // (a read in a loop or a branch) the read or the write of the range
        for (auto& stmt : ctx.module().module().statements) {
            const ebm::IOData* io = stmt.body.read_data() ? stmt.body.read_data() : stmt.body.write_data();
            if (io && get_id(io->io_ref) == get_id(range.io_ref)) {
                return io_error_path(ctx, stmt.id);
            }
        }
        return subrange_field_name(ctx, range);
    }

    // The path of an error of a union field (ADR 0074)
    template <typename Ctx>
    expected<std::string> union_path(Ctx& ctx, ebm::TypeRef union_ref) {
        MAYBE(type, ctx.get(union_ref));
        MAYBE(desc, type.body.struct_union_desc());
        return error_path(ctx, from_weak(desc.related_field));
    }

    template <class Config>
    void set_statements(Config& config) {
        config.param_visitor = [](Context_Statement_PARAMETER_DECL& ctx, Result type) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return CODE("(", ctx.identifier(), " : ", type.to_writer(), ")");
        };

        config.function_decl_custom = [](Context_Statement_FUNCTION_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto& c = ctx.config();
            if (!c.written_functions.insert(get_id(ctx.item_id)).second) {
                return Result{};
            }
            const auto name = function_value_name(ctx, ctx.item_id);
            std::string params;
            if (!is_nil(ctx.func_decl.parent_format)) {
                params += std::format(" (this : {}.t)", type_module(ctx, from_weak(ctx.func_decl.parent_format)));
            }
            for (const auto& param_ref : ctx.func_decl.params.container) {
                MAYBE(param, ctx.visit(param_ref));
                params += " " + param.to_string();
            }
            if (params.empty()) {
                params = " ()";
            }
            std::string ret = "unit";
            if (!is_nil(ctx.func_decl.return_type)) {
                MAYBE(ret_type, ctx.visit(ctx.func_decl.return_type));
                ret = ret_type.to_string();
                if (ret.empty()) {
                    ret = "unit";
                }
            }
            // the return at the end of the body is its value
            // (a statement is shared by every place that has the same one, so the tail return is
            // known by the visit of it, not by its id)
            c.tail_return = 0;
            c.return_raised = false;
            c.return_type = ret;
            // the input that the function reads: a report of a short input gives its offset by it
            std::string input_name;
            for (const auto& param_ref : ctx.func_decl.params.container) {
                if (auto param = ctx.template get_field<"param_decl">(param_ref); param && ctx.is(ebm::TypeKind::DECODER_INPUT, param->param_type)) {
                    input_name = ctx.identifier(param_ref);
                }
            }
            auto outer_input = std::exchange(c.function_input, input_name);
            CodeWriter inner;
            // a parameter that the function changes is a copy of the one given (ebmcodegen/stub/value_copy.hpp);
            // it is a ref, as a parameter cannot be stored into
            if (c.value_copies) {
                if (auto found = c.value_copies->parameters.find(get_id(ctx.func_decl.body)); found != c.value_copies->parameters.end()) {
                    for (auto& ref : found->second) {
                        MAYBE(param, ctx.template get_field<"param_decl">(ref));
                        std::string pname(ctx.identifier(ref));
                        std::string given = pname;
                        if (ebmcodegen::util::is_shared_type(ctx, *c.value_sharing, param.param_type)) {
                            const auto form = ebmcodegen::util::value_form(ctx, param.param_type);
                            MAYBE(copy, c.value_copy_wrapper(form, param.param_type, pname));
                            given = copy.to_string();
                        }
                        MAYBE(type_code, ctx.visit(param.param_type));
                        inner.writeln("let ", pname, " : (", type_code.to_writer(), ") ref = ref ", atom(given), " in");
                        c.ref_variables.insert(get_id(ref));
                    }
                }
            }
            bool has_tail = false;
            if (auto block = ctx.template get_field<"block">(ctx.func_decl.body); block && !block->container.empty()) {
                auto& items = block->container;
                MAYBE_VOID(visited, visit_statements(ctx, items, inner, [&](bool is_last) {
                    const bool last = is_last && ctx.get_kind(items.back()) == ebm::StatementKind::RETURN;
                    c.tail_return = last ? 1 : 0;
                    has_tail = last;
                }));
                c.tail_return = 0;
            }
            else if (!is_nil(ctx.func_decl.body)) {
                MAYBE(body, ctx.visit(ctx.func_decl.body));
                inner.write(body.to_writer());
            }
            c.function_input = std::move(outer_input);
            const bool unit = ret == "unit";
            if (unit) {
                inner.writeln("()");
            }
            else if (!has_tail) {
                MAYBE(path, error_path(ctx, ctx.item_id));
                inner.writeln("Bgn.fail `Unsupported ", ocaml_string_literal(path), " \"the function ends without a value\"");
            }
            CodeWriter w;
            w.writeln(name, params, " : ", ret, " =");
            {
                auto scope = w.indent_scope();
                if (c.return_raised) {
                    w.writeln(unit ? "let exception Return in" : std::format("let exception Return of {} in", ret));
                    w.writeln("try");
                    {
                        auto scope2 = w.indent_scope();
                        w.write(inner);
                    }
                    w.writeln(unit ? "with Return -> ()" : "with Return v -> v");
                }
                else {
                    w.write(inner);
                }
            }
            c.function_decls.push_back(trim_newline(w.to_string()));
            // the function that gives the state variables their first values and calls this one
            if (auto wrapper = ctx.func_decl.wrapper_function(); wrapper && !is_nil(*wrapper)) {
                MAYBE(_, ctx.visit(*wrapper));
            }
            return Result{};
        };

        config.return_visitor = [](Context_Statement_RETURN& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto& c = ctx.config();
            const bool tail = c.tail_return == 1;
            c.tail_return = 0;
            const bool unit = c.return_type == "unit";
            CodeWriter w;
            std::optional<std::string> value;
            if (!is_nil(ctx.value) && ctx.get_kind(ctx.value) != ebm::ExpressionKind::DEFAULT_VALUE) {
                auto add = ctx.add_writer();
                MAYBE(v, ctx.visit(ctx.value));
                MAYBE(got, ctx.get_writer());
                w.merge(std::move(got.get()));
                value = v.to_string();
            }
            else if (!is_nil(ctx.value) && !unit) {
                MAYBE(v, ctx.visit(ctx.value));
                value = v.to_string();
            }
            if (unit) {
                if (value) {
                    w.writeln("ignore (", *value, ");");
                }
                if (!tail) {
                    c.return_raised = true;
                    w.writeln("(raise_notrace Return : unit);");
                }
                return w;
            }
            if (!value) {
                return unexpect_error("ebm2ocaml: a return without a value in a function that has one");
            }
            if (tail) {
                w.writeln(*value);
                return w;
            }
            c.return_raised = true;
            w.writeln("(raise_notrace (Return ", atom(*value), ") : unit);");
            return w;
        };

        config.variable_decl_custom = [](Context_Statement_VARIABLE_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.var_decl.is_reference()) {
                return pass;
            }
            auto& c = ctx.config();
            // (taken first: the initial value can declare variables of its own)
            const bool let_ = c.next_variable_is_let;
            c.next_variable_is_let = false;
            auto name = ctx.identifier();
            MAYBE(type, ctx.get(ctx.var_decl.var_type));
            CodeWriter w;
            std::string init;
            if (!is_nil(ctx.var_decl.initial_value)) {
                auto add = ctx.add_writer();
                MAYBE(v, ctx.visit(ctx.var_decl.initial_value));
                MAYBE(got, ctx.get_writer());
                w.merge(std::move(got.get()));
                MAYBE(held, held_as(ctx, ctx.var_decl.initial_value, ctx.var_decl.var_type, v.to_string()));
                init = std::move(held);
            }
            else {
                MAYBE(d, as_DEFAULT_VALUE(ctx, ctx.var_decl.var_type));
                init = d.to_string();
            }
            // the result of an encode or a decode is nothing: the call is made
            if (type.body.kind == ebm::TypeKind::ENCODER_RETURN || type.body.kind == ebm::TypeKind::DECODER_RETURN) {
                w.writeln(init, ";");
                return w;
            }
            MAYBE(type_code, ctx.visit(ctx.var_decl.var_type));
            const bool mutable_ = ctx.var_decl.decl_kind() == ebm::VariableDeclKind::MUTABLE;
            if (c.global_variables.contains(get_id(ctx.item_id))) {
                // the statements that make the value (a value of an if) are in the value
                if (auto before = w.to_string(); !before.empty()) {
                    init = std::format("(\n{}{})", before, init);
                }
                if (mutable_) {
                    c.ref_variables.insert(get_id(ctx.item_id));
                    c.global_decls.push_back(std::format("let {} : ({}) ref = ref {}\n", name, type_code.to_string(), init));
                }
                else {
                    c.global_decls.push_back(std::format("let {} : {} = {}\n", name, type_code.to_string(), init));
                }
                return Result{};
            }
            if (mutable_ && !let_) {
                c.ref_variables.insert(get_id(ctx.item_id));
                w.writeln("let ", name, " : (", type_code.to_writer(), ") ref = ref (", init, ") in");
            }
            else {
                w.writeln("let ", name, " : ", type_code.to_writer(), " = ", init, " in");
            }
            return w;
        };

        // a call of a function that can fail: the exception goes through; the value is stored
        config.fallible_call_visitor = [](Context_Statement_FALLIBLE_CALL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            CodeWriter w;
            auto add = ctx.add_writer();
            MAYBE(call, ctx.visit(ctx.fallible_call.call));
            MAYBE(got, ctx.get_writer());
            w.write(std::move(got.get()));
            if (is_nil(ctx.fallible_call.target)) {
                w.writeln("ignore ", atom(call.to_string()), ";");
                return w;
            }
            MAYBE(target_expr, ctx.get(ctx.fallible_call.target));
            MAYBE(held, held_as(ctx, ctx.fallible_call.call, target_expr.body.type, call.to_string()));
            MAYBE(assign, ocaml_assign(ctx, ctx.fallible_call.target, std::move(held)));
            w.write(assign);
            return w;
        };

        config.assignment_custom = [](Context_Statement_ASSIGNMENT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            CodeWriter w;
            auto add = ctx.add_writer();
            MAYBE(value, ctx.visit(ctx.value));
            MAYBE(got, ctx.get_writer());
            w.write(std::move(got.get()));
            MAYBE(target_expr, ctx.get(ctx.target));
            MAYBE(held, held_as(ctx, ctx.value, target_expr.body.type, value.to_string()));
            MAYBE(assign, ocaml_assign(ctx, ctx.target, std::move(held)));
            w.write(assign);
            return w;
        };

        config.if_statement_custom = [](Context_Statement_IF_STATEMENT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(cond_taken, ctx.get(ctx.if_statement.condition.cond));
            if (cond_taken.body.kind == ebm::ExpressionKind::IS_ERROR) {
                return Result{};
            }
            CodeWriter w;
            auto eval_condition = [&](const ebm::ExpressionRef& cond_ref) -> expected<std::string> {
                auto add = ctx.add_writer();
                MAYBE(cond_res, ctx.visit(cond_ref));
                MAYBE(got, ctx.get_writer());
                w.write(std::move(got.get()));
                return cond_res.to_string();
            };
            MAYBE(cond, eval_condition(ctx.if_statement.condition.cond));
            MAYBE(then_block, block_of(ctx, ctx.if_statement.then_block));
            w.writeln("if ", cond, " then");
            w.write(then_block);
            auto els = ctx.if_statement.else_block;
            if (!is_nil(els)) {
                MAYBE(else_block, block_of(ctx, els));
                w.writeln("else");
                w.write(else_block);
            }
            // `;` after the last `end`
            auto code = trim_newline(w.to_string());
            CodeWriter out;
            out.write_unformatted(code);
            out.writeln(";");
            return out;
        };

        // a loop that appends to an array grows a buffer, and the array is made of it after the loop
        using AppendBuffer = typename std::remove_cvref_t<decltype(config)>::AppendBuffer;
        config.append_buffer_spelling = typename std::remove_cvref_t<decltype(config)>::AppendBufferSpelling{
            .is_needed = [](Context_Statement_LOOP_STATEMENT&, ebm::TypeRef) { return true; },
            .open = [](Context_Statement_LOOP_STATEMENT& ctx, const AppendBuffer& buffer) -> expected<Result> {
                MAYBE(target_expr, ctx.get(buffer.target));
                MAYBE(target, ctx.visit(buffer.target));
                if (is_bytes_type(ctx, target_expr.body.type)) {
                    return CODELINE("let ", buffer.name, " : Stdlib.Buffer.t = Stdlib.Buffer.create 16 in Stdlib.Buffer.add_bytes ", buffer.name, " ", atom(target.to_string()), ";");
                }
                return CODELINE("let ", buffer.name, " = Bgn.grow_of ", atom(target.to_string()), " in");
            },
            .append = [](Context_Statement_APPEND& ctx, const AppendBuffer& buffer) -> expected<Result> {
                MAYBE(target_expr, ctx.get(buffer.target));
                MAYBE(value, ctx.visit(ctx.value));
                if (is_bytes_type(ctx, target_expr.body.type)) {
                    return CODELINE("Bgn.add_byte ", buffer.name, " ", atom(value.to_string()), ";");
                }
                return CODELINE("Bgn.grow_add ", buffer.name, " ", atom(value.to_string()), ";");
            },
            .close = [](Context_Statement_LOOP_STATEMENT& ctx, const AppendBuffer& buffer) -> expected<Result> {
                MAYBE(target_expr, ctx.get(buffer.target));
                const bool bytes = is_bytes_type(ctx, target_expr.body.type).has_value();
                MAYBE(assign, ocaml_assign(ctx, buffer.target, std::string(bytes ? "(Bgn.bytes_of_buffer " : "(Bgn.grow_close ") + buffer.name + ")"));
                return Result(std::move(assign));
            },
        };
        // an append that is not in such a loop makes a new array
        config.append_visitor = [](Context_Statement_APPEND& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(target_expr, ctx.get(ctx.target));
            MAYBE(target, ctx.visit(ctx.target));
            MAYBE(value, ctx.visit(ctx.value));
            const char* fn = is_bytes_type(ctx, target_expr.body.type) ? "Bgn.append_byte " : "Bgn.append ";
            MAYBE(assign, ocaml_assign(ctx, ctx.target, std::string("(") + fn + atom(target.to_string()) + " " + atom(value.to_string()) + ")"));
            return Result(std::move(assign));
        };

        // a range of the input or the output that a field has: the input is a view of the bytes of
        // the parent, and an input that ends inside of it is invalid; the output is a buffer that
        // is added to the parent when it has the length
        config.sub_byte_range_wrapper = [](Context_Statement_SUB_BYTE_RANGE& ctx, std::string io_, std::string parent_io_, Result length_str, Result do_io, bool track_offset) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(length_ref, ctx.sub_byte_range.length());
            MAYBE(length, size_of_expr(ctx, length_ref, length_str.to_string()));
            MAYBE(range_path_, range_path(ctx, ctx.sub_byte_range));
            auto path = ocaml_string_literal(range_path_);
            const auto offset = "runtime_state.Bgn_t." + ebmcodegen::util::runtime_state_name(ctx) + ".offset";
            CodeWriter w;
            const auto len_name = io_ + "_len";
            w.writeln("let ", len_name, " : int = ", length, " in");
            if (ctx.sub_byte_range.stream_type == ebm::StreamType::INPUT) {
                w.writeln("let ", io_, " : Bgn.input = Bgn.sub_input ", parent_io_, " ", len_name, " ", path, " in");
                if (track_offset) {
                    w.writeln("let ", io_, "_start : int = ", offset, " in");
                }
                w.writeln("Bgn.within (fun () ->");
                {
                    auto scope = w.indent_scope();
                    w.write(do_io.to_writer());
                    w.writeln("());");
                }
                if (track_offset) {
                    w.writeln(offset, " <- ", io_, "_start + ", len_name, ";");
                }
                return w;
            }
            w.writeln("let ", io_, " : Bgn.output = Stdlib.Buffer.create 16 in");
            w.writeln("begin");
            {
                auto scope = w.indent_scope();
                w.write(do_io.to_writer());
                w.writeln("()");
            }
            w.writeln("end;");
            w.writeln("if Stdlib.Buffer.length ", io_, " <> ", len_name, " then Bgn.throw `Value ", path,
                      " (Stdlib.Printf.sprintf \"the length is %d, but %d bytes are written\" ", len_name, " (Stdlib.Buffer.length ", io_, "));");
            w.writeln("Stdlib.Buffer.add_buffer ", parent_io_, " ", io_, ";");
            return w;
        };
        // a subrange at an offset of the whole input (ADR 0061): a view of it; the offset of
        // RuntimeState counts from there inside, and is what it was after it
        config.subrange_offset_is_followed = true;
        config.whole_input_init_wrapper = [](Context_Statement_ASSIGNMENT& ctx, Result runtime_state, std::string io_) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return CODELINE(atom(runtime_state.to_string()), ".Bgn_t.", ebmcodegen::util::runtime_state_name(ctx), ".whole_input <- Bgn.whole_of ", io_, ";");
        };
        config.sub_byte_range_at_offset_wrapper = [](Context_Statement_SUB_BYTE_RANGE& ctx, std::string io_, Result offset, std::optional<Result> length, Result do_io) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(offset_ref, ctx.sub_byte_range.offset());
            MAYBE(off, size_of_expr(ctx, offset_ref, offset.to_string()));
            std::string len = "None";
            if (length) {
                MAYBE(length_ref, ctx.sub_byte_range.length());
                MAYBE(l, size_of_expr(ctx, length_ref, length->to_string()));
                len = "(Some " + l + ")";
            }
            MAYBE(range_path_, range_path(ctx, ctx.sub_byte_range));
            auto path = ocaml_string_literal(range_path_);
            const auto rs = "runtime_state.Bgn_t." + ebmcodegen::util::runtime_state_name(ctx);
            CodeWriter w;
            w.writeln("let ", io_, "_off : int = ", off, " in");
            w.writeln("let ", io_, " : Bgn.input = Bgn.input_at ", rs, ".whole_input ", io_, "_off ", len, " ", path, " in");
            w.writeln("let ", io_, "_start : int = ", rs, ".offset in");
            w.writeln(rs, ".offset <- ", io_, "_off;");
            w.writeln(length ? "Bgn.within (fun () ->" : "(fun () ->");
            {
                auto scope = w.indent_scope();
                w.write(do_io.to_writer());
                w.writeln("()");
            }
            w.writeln(length ? ");" : ") ();");
            w.writeln(rs, ".offset <- ", io_, "_start;");
            return w;
        };
        // `x :T(input = data)` (ADR 0070): a field read from the bytes of another one, or written into them
        config.sub_byte_range_bytes_wrapper = [](Context_Statement_SUB_BYTE_RANGE& ctx, std::string io_, Result bytes, Result do_io) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            CodeWriter w;
            if (ctx.sub_byte_range.stream_type == ebm::StreamType::INPUT) {
                w.writeln("let ", io_, " : Bgn.input = Bgn.input_of_bytes ", atom(bytes.to_string()), " in");
                w.writeln("Bgn.within (fun () ->");
                {
                    auto scope = w.indent_scope();
                    w.write(do_io.to_writer());
                    w.writeln("());");
                }
                return w;
            }
            MAYBE(bytes_ref, ctx.sub_byte_range.expression());
            w.writeln("let ", io_, " : Bgn.output = Stdlib.Buffer.create 16 in");
            w.writeln("begin");
            {
                auto scope = w.indent_scope();
                w.write(do_io.to_writer());
                w.writeln("()");
            }
            w.writeln("end;");
            MAYBE(assign, ocaml_assign(ctx, bytes_ref, "(Stdlib.Buffer.to_bytes " + io_ + ")"));
            w.write(assign);
            return w;
        };

        config.loop_statement_custom = [](Context_Statement_LOOP_STATEMENT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto& loop = ctx.loop;
            if (!is_nil(loop.lowered_statement.id)) {
                return ctx.visit(loop.lowered_statement.id);
            }
            const auto id = get_id(ctx.item_id);
            CodeWriter w;
            if (auto init = loop.init(); init && !is_nil(*init)) {
                MAYBE(init_s, ctx.visit(*init));
                w.write(init_s.to_writer());
            }
            std::string cond = "true";
            CodeWriter condition_related;
            if (auto c = loop.condition()) {
                auto added = ctx.add_writer();
                MAYBE(expr, ctx.visit(c->cond));
                cond = expr.to_string();
                MAYBE(got, ctx.get_writer());
                condition_related = std::move(got.get());
            }
            MAYBE(body, ctx.visit(loop.body));
            CodeWriter step;
            if (auto iter = loop.increment(); iter && !is_nil(*iter)) {
                MAYBE(step_s, ctx.visit(*iter));
                step.write(step_s.to_writer());
            }
            const bool has_break = ctx.config().loops_with_break.contains(id);
            const bool has_continue = ctx.config().loops_with_continue.contains(id);
            if (has_break) {
                w.writeln("(let exception Break_", std::to_string(id), " in");
                w.writeln("try");
            }
            if (has_continue) {
                w.writeln("(let exception Continue_", std::to_string(id), " in");
            }
            if (condition_related.empty()) {
                w.writeln("while ", cond, " do");
            }
            else {
                w.writeln("while begin");
                {
                    auto s = w.indent_scope();
                    w.write(condition_related);
                    w.writeln(cond);
                }
                w.writeln("end do");
            }
            {
                auto scope = w.indent_scope();
                if (has_continue) {
                    w.writeln("(try");
                    w.write(ocaml_block(std::move(body.to_writer())));
                    w.writeln("with Continue_", std::to_string(id), " -> ());");
                }
                else {
                    w.write(body.to_writer());
                }
                w.write(step);
            }
            w.writeln("done", has_continue ? ")" : "", has_break ? "" : ";");
            if (has_break) {
                w.writeln("with Break_", std::to_string(id), " -> ());");
            }
            return w;
        };

        config.error_report_visitor = [](Context_Statement_ERROR_REPORT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(text, error_text(ctx, ctx.error_report));  // ADR 0074: <path>: <what>
            MAYBE(path, error_path(ctx, from_weak(ctx.error_report.related_field)));
            std::string what = path.empty() ? text : text.substr(path.size() + 2);
            // a SHORT_INPUT can say how many bytes are missing (and how many are left)
            std::string needed;
            const auto& arguments = ctx.error_report.arguments.container;
            if (ctx.error_report.kind == ebm::ErrorKind::SHORT_INPUT && !arguments.empty()) {
                if (arguments.size() != 2) {
                    return unexpect_error("ebm2ocaml: a report of SHORT_INPUT has {} arguments, not the missing and the left bytes", arguments.size());
                }
                MAYBE(missing, ctx.visit(arguments[0]));
                MAYBE(missing_int, size_of_expr(ctx, arguments[0], missing.to_string()));
                needed = "~needed:" + atom(missing_int) + " ";
                // the offset is where the bytes that are left start (from the end of the input)
                if (auto& input = ctx.config().function_input; !input.empty()) {
                    MAYBE(left, ctx.visit(arguments[1]));
                    MAYBE(left_int, size_of_expr(ctx, arguments[1], left.to_string()));
                    needed += std::format("~offset:({}.Bgn.limit - {}) ", input, atom(left_int));
                }
            }
            return CODELINE("Bgn.throw ", needed, kind_of_error(ctx.error_report.kind), " ", ocaml_string_literal(path), " ", ocaml_string_literal(what), ";");
        };

        // HOLDS_ALTERNATIVE: whether the union holds the case, for a getter of a field whose case a state chooses (ADR 0089)
        config.holds_alternative_visitor = [](Context_Expression_HOLDS_ALTERNATIVE& hctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(target_expr, hctx.get(hctx.target_expr));
            if (!hctx.is(ebm::TypeKind::STRUCT_UNION, target_expr.body.type)) {
                return unexpect_error("ebm2ocaml: HOLDS_ALTERNATIVE of a field that is not a union of formats");
            }
            MAYBE(constructor, union_constructor(hctx, target_expr.body.type, hctx.alternative_type));
            MAYBE(field, hctx.visit(hctx.target_expr));
            return CODE("(match ", field.to_writer(), " with ", constructor, " _ -> true | _ -> false)");
        };
        config.init_check_visitor = [](Context_Statement_INIT_CHECK& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.init_check.init_check_type == ebm::InitCheckType::field_init_encode ||
                ctx.init_check.init_check_type == ebm::InitCheckType::field_init_decode) {
                return Result{};
            }
            // the member of a union field: the field holds the constructor of the member, or it is
            // given one (decode, a setter), or it fails (encode), or the getter gives None
            MAYBE(target_expr, ctx.get(ctx.init_check.target_field));
            MAYBE(expect_expr, ctx.get(ctx.init_check.expect_value));
            if (!ctx.is(ebm::TypeKind::STRUCT_UNION, target_expr.body.type)) {
                return unexpect_error("ebm2ocaml: INIT_CHECK of a field that is not a union of formats");
            }
            MAYBE(constructor, union_constructor(ctx, target_expr.body.type, expect_expr.body.type));
            MAYBE(field, ctx.visit(ctx.init_check.target_field));
            std::string otherwise;
            switch (ctx.init_check.init_check_type) {
                case ebm::InitCheckType::union_get:
                    if (ctx.config().return_type == "unit") {
                        return unexpect_error("ebm2ocaml: a getter that gives nothing");
                    }
                    ctx.config().return_raised = true;
                    otherwise = "raise_notrace (Return None)";
                    break;
                case ebm::InitCheckType::union_init_encode: {
                    MAYBE(path, union_path(ctx, target_expr.body.type));
                    otherwise = std::format("Bgn.throw `Value {} \"the union holds another case than its condition chooses\"", ocaml_string_literal(path));
                    break;
                }
                default: {
                    MAYBE(value, ctx.visit(ctx.init_check.expect_value));
                    MAYBE(assign, ocaml_assign(ctx, ctx.init_check.target_field, std::format("({} {})", constructor, atom(value.to_string()))));
                    otherwise = trim_newline(assign.to_string());
                    if (otherwise.ends_with(";")) {
                        otherwise.pop_back();
                    }
                    break;
                }
            }
            return CODELINE("(match ", field.to_writer(), " with ", constructor, " _ -> () | _ -> ", otherwise, ");");
        };

        // ENCODE_INT_RANGE (ADR 0051): an int of fewer than 63 bits holds values out of the range;
        // an Int64 holds exactly the values of u64 and i64
        config.int_range_storage = [](Context_Statement_LENGTH_CHECK& ctx) -> expected<ebmcodegen::util::IntRangeStorage> {
            using namespace CODEGEN_NAMESPACE;
            MAYBE(target, int_range_target(ctx, ctx.length_check.target));
            if (target.bits == 64) {
                return ebmcodegen::util::IntRangeStorage::exact;
            }
            return ebmcodegen::util::IntRangeStorage::other;
        };

        config.read_data_custom = [](Context_Statement_READ_DATA& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (is_bytes_type(ctx, ctx.read_data.data_type)) return pass;
            if (ctx.read_data.attribute.is_peek()) {
                return unexpect_error("ebm2ocaml: peek is supported only for a byte array");
            }
            if (!whole_bytes_lowering(ctx.read_data.lowered_statement())) return pass;
            MAYBE(io, scalar_io_of(ctx, ctx.read_data.data_type, ctx.read_data.attribute, ctx.read_data.size));
            if (!io) return pass;
            MAYBE(target_expr, ctx.get(ctx.read_data.target));
            MAYBE(num, num_of(ctx, target_expr.body.type));
            MAYBE(path, io_path(ctx, ctx.read_data.field));
            auto value = scalar_read(*io, num, ctx.identifier(ctx.read_data.io_ref), path);
            MAYBE(assign, ocaml_assign(ctx, ctx.read_data.target, value));
            MAYBE(count, get_size_str(ctx, ctx.read_data.size));
            count_offset(ctx, ctx.read_data.io_ref, assign, count.to_string());
            return Result(std::move(assign));
        };

        config.read_data_bytes_io_wrapper = [](Context_Statement_READ_DATA& ctx, BytesType, Result, std::string io_) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.read_data.lowered_statement()) return pass;
            MAYBE(path, io_path(ctx, ctx.read_data.field));
            std::string size;
            if (auto dyn = ctx.read_data.size.ref(); dyn && ctx.is(ebm::ExpressionKind::GET_REMAINING_BYTES, *dyn)) {
                size = std::format("(Bgn.remaining {})", io_);
            }
            else {
                MAYBE(size_str, get_size_str(ctx, ctx.read_data.size));
                size = "(" + size_str.to_string() + ")";
            }
            const char* fn = ctx.read_data.attribute.is_peek() ? "Bgn.peek_bytes" : "Bgn.read_bytes";
            CodeWriter w;
            const bool counted = has_absolute_offset(ctx, ctx.read_data.io_ref) && !ctx.read_data.attribute.is_peek();
            if (counted) {
                // (the size can depend on the offset)
                const auto name = io_ + "_count";
                w.writeln("let ", name, " : int = ", size, " in");
                size = name;
            }
            MAYBE(assign, ocaml_assign(ctx, ctx.read_data.target, std::format("({} {} {} {})", fn, io_, size, path)));
            w.write(assign);
            if (counted) {
                count_offset(ctx, ctx.read_data.io_ref, w, size);
            }
            return Result(std::move(w));
        };

        config.write_data_custom = [](Context_Statement_WRITE_DATA& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (is_bytes_type(ctx, ctx.write_data.data_type)) return pass;
            if (!whole_bytes_lowering(ctx.write_data.lowered_statement())) return pass;
            MAYBE(io, scalar_io_of(ctx, ctx.write_data.data_type, ctx.write_data.attribute, ctx.write_data.size));
            if (!io) return pass;
            MAYBE(target_expr, ctx.get(ctx.write_data.target));
            MAYBE(num, num_of(ctx, target_expr.body.type));
            MAYBE(target, ctx.visit(ctx.write_data.target));
            CodeWriter w;
            w.writeln(scalar_write(*io, num, ctx.identifier(ctx.write_data.io_ref), "(" + target.to_string() + ")"));
            MAYBE(count, get_size_str(ctx, ctx.write_data.size));
            count_offset(ctx, ctx.write_data.io_ref, w, count.to_string());
            return Result(std::move(w));
        };

        config.write_data_bytes_io_wrapper = [](Context_Statement_WRITE_DATA& ctx, BytesType, Result target, std::string io_) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.write_data.lowered_statement()) return pass;
            MAYBE(path, io_path(ctx, ctx.write_data.field));
            MAYBE(size_str, get_size_str(ctx, ctx.write_data.size));
            CodeWriter w;
            const auto name = io_ + "_count";
            w.writeln("let ", name, " : int = ", size_str, " in");
            w.writeln("Bgn.write_bytes ", io_, " ", atom(target.to_string()), " ", name, " ", path, ";");
            count_offset(ctx, ctx.write_data.io_ref, w, name);
            return Result(std::move(w));
        };
    }

}  // namespace CODEGEN_NAMESPACE
