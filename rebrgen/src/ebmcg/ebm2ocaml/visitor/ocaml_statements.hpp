/*license*/
#pragma once
// The statements of ebm2ocaml (ADR 0077). Each statement ends with `;` or with `in`; a block is
// `begin ... () end`.
#include "../codegen.hpp"
#include "ocaml_helpers.hpp"
#include "ocaml_codegen.hpp"

namespace CODEGEN_NAMESPACE {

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
                    return std::format("Bgn.write_uint {} 4 {} (Stdlib.Int32.to_int (Stdlib.Int32.bits_of_float {}));", io_name, big, value);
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

    template <class Config>
    void set_statements(Config& config) {
        config.param_visitor = [](Context_Statement_PARAMETER_DECL& ctx, Result type) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            return CODE("(", ctx.identifier(), " : ", type.to_writer(), ")");
        };

        config.function_decl_custom = [](Context_Statement_FUNCTION_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto& c = ctx.config();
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
            c.tail_return = 0;
            if (auto block = ctx.template get_field<"block">(ctx.func_decl.body); block && !block->container.empty()) {
                auto last = block->container.back();
                if (ctx.get_kind(last) == ebm::StatementKind::RETURN) {
                    c.tail_return = get_id(last);
                }
            }
            c.return_raised = false;
            c.return_type = ret;
            MAYBE(body, ctx.visit(ctx.func_decl.body));
            CodeWriter inner;
            inner.write(body.to_writer());
            const bool unit = ret == "unit";
            if (unit) {
                inner.writeln("()");
            }
            else if (c.tail_return == 0) {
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
            return Result{};
        };

        config.return_visitor = [](Context_Statement_RETURN& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            auto& c = ctx.config();
            const bool tail = get_id(ctx.item_id) == c.tail_return;
            const bool unit = c.return_type == "unit";
            CodeWriter w;
            std::optional<std::string> value;
            if (!is_nil(ctx.value) && ctx.get_kind(ctx.value) != ebm::ExpressionKind::DEFAULT_VALUE) {
                auto add = ctx.add_writer();
                MAYBE(v, ctx.visit(ctx.value));
                MAYBE(got, ctx.get_writer());
                w.merge(std::move(got.get()));
                value = tidy_condition_brace(v.to_string());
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
                    w.writeln("raise_notrace Return;");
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
            w.writeln("raise_notrace (Return ", *value, ");");
            return w;
        };

        config.variable_decl_custom = [](Context_Statement_VARIABLE_DECL& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.var_decl.is_reference()) {
                return pass;
            }
            auto& c = ctx.config();
            auto name = ctx.identifier();
            MAYBE(type, ctx.get(ctx.var_decl.var_type));
            CodeWriter w;
            std::string init;
            if (!is_nil(ctx.var_decl.initial_value)) {
                auto add = ctx.add_writer();
                MAYBE(v, ctx.visit(ctx.var_decl.initial_value));
                MAYBE(got, ctx.get_writer());
                w.merge(std::move(got.get()));
                init = tidy_condition_brace(v.to_string());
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
                if (mutable_) {
                    c.ref_variables.insert(get_id(ctx.item_id));
                    c.global_decls.push_back(std::format("let {} : ({}) ref = ref {}\n", name, type_code.to_string(), init));
                }
                else {
                    c.global_decls.push_back(std::format("let {} : {} = {}\n", name, type_code.to_string(), init));
                }
                return Result{};
            }
            if (mutable_) {
                c.ref_variables.insert(get_id(ctx.item_id));
                w.writeln("let ", name, " : (", type_code.to_writer(), ") ref = ref (", init, ") in");
            }
            else {
                w.writeln("let ", name, " : ", type_code.to_writer(), " = ", init, " in");
            }
            return w;
        };

        config.assignment_custom = [](Context_Statement_ASSIGNMENT& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            CodeWriter w;
            auto add = ctx.add_writer();
            MAYBE(value, ctx.visit(ctx.value));
            MAYBE(got, ctx.get_writer());
            w.write(std::move(got.get()));
            MAYBE(assign, ocaml_assign(ctx, ctx.target, tidy_condition_brace(value.to_string())));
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
                return tidy_condition_brace(cond_res.to_string());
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
                cond = tidy_condition_brace(expr.to_string());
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
            return CODELINE("Bgn.throw ", kind_of_error(ctx.error_report.kind), " ", ocaml_string_literal(path), " ", ocaml_string_literal(what), ";");
        };

        config.init_check_visitor = [](Context_Statement_INIT_CHECK& ctx) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.init_check.init_check_type == ebm::InitCheckType::field_init_encode ||
                ctx.init_check.init_check_type == ebm::InitCheckType::field_init_decode) {
                return Result{};
            }
            return unexpect_error("ebm2ocaml: INIT_CHECK {} is not supported yet", to_string(ctx.init_check.init_check_type));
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
            MAYBE(assign, ocaml_assign(ctx, ctx.read_data.target, std::format("({} {} {} {})", fn, io_, size, path)));
            return Result(std::move(assign));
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
            return CODELINE(scalar_write(*io, num, ctx.identifier(ctx.write_data.io_ref), "(" + target.to_string() + ")"));
        };

        config.write_data_bytes_io_wrapper = [](Context_Statement_WRITE_DATA& ctx, BytesType, Result target, std::string io_) -> expected<Result> {
            using namespace CODEGEN_NAMESPACE;
            if (ctx.write_data.lowered_statement()) return pass;
            MAYBE(path, io_path(ctx, ctx.write_data.field));
            MAYBE(size_str, get_size_str(ctx, ctx.write_data.size));
            return CODELINE("Bgn.write_bytes ", io_, " ", atom(target.to_string()), " (", size_str, ") ", path, ";");
        };
    }

}  // namespace CODEGEN_NAMESPACE
