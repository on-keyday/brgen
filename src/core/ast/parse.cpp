/*license*/
#include "core/lexer/token.h"
#include "node/ast_enum.h"
#include "stream.h"
#include "node/scope.h"
#include "strutil/append.h"
#include "parse.h"
#include <fnet/util/base64.h>
#include <memory>

namespace brgen::ast {

    constexpr auto must_success = "THIS MUST BE SUCCESS; if shown, parser bug!!";

    struct ParserState {
        bool collect_comment = false;
        bool error_tolerant = false;
        LocationError& errors;  // for error tolerant mode

        ParserState(LocationError& errors)
            : errors(errors) {
        }

       private:
        size_t indent = 0;
        ScopeStack stack;
        std::shared_ptr<Member> current_fmt_;
        std::shared_ptr<StructType> current_struct_;

       public:
        auto cond_scope(scope_ptr& frame, const std::shared_ptr<Node>& scope_owner) {
            auto br = stack.enter_branch();
            frame = stack.current_scope();
            frame->owner = scope_owner;
            // initialize extent to owner's head loc; callers may widen begin/end later
            // (parse_indent_block sets begin to the first body indent and end to the
            // last body element).
            if (scope_owner) {
                frame->loc = scope_owner->loc;
            }
            return br;
        }

        auto new_indent(Stream& s, size_t new_, scope_ptr& frame, const std::shared_ptr<Node>& scope_owner) {
            if (indent >= new_) {
                s.report_error("expect larger indent but not");
            }
            auto old = std::exchange(indent, std::move(new_));
            return futils::helper::defer([this, old, sc = cond_scope(frame, scope_owner)] {
                indent = std::move(old);
            });
        }

        auto new_indent_no_scope(Stream& s, size_t new_) {
            if (indent >= new_) {
                s.report_error("expect larger indent but not");
            }
            auto old = std::exchange(indent, std::move(new_));
            return futils::helper::defer([=, this] {
                indent = std::move(old);
            });
        }

        auto enter_member(const std::shared_ptr<Member>& f) {
            f->belong = current_fmt_;
            current_fmt_ = f;
            return futils::helper::defer([this] {
                current_fmt_ = current_fmt_->belong.lock();
            });
        }

        auto enter_struct(const std::shared_ptr<StructType>& type) {
            auto tmp = current_struct_;
            current_struct_ = type;
            return futils::helper::defer([this, tmp] {
                current_struct_ = std::move(tmp);
            });
        }

        std::shared_ptr<Member> current_member() {
            return current_fmt_;
        }

        void add_to_struct(const std::shared_ptr<Member>& f) {
            f->belong_struct = current_struct_;
            if (auto field = ast::as<Field>(f)) {
                for (auto it = current_struct_->fields.rbegin(); it != current_struct_->fields.rend(); it++) {
                    if (auto p = ast::as<Field>(*it)) {
                        p->next = ast::cast_to<Field>(f);
                        break;
                    }
                }
            }
            current_struct_->fields.push_back(f);
        }

        size_t current_indent() {
            return indent;
        }

        scope_ptr reset_stack() {
            stack = {};
            return stack.current_scope();
        }

        scope_ptr current_scope() {
            return stack.current_scope();
        }
    };

    struct Parser {
        Stream& s;
        ParserState state;

        Parser(Stream& s, LocationError& errors)
            : s(s), state(errors) {
        }

        std::shared_ptr<Program> parse() {
            s.set_regex_mode(true);  // default regex mode is on
            auto prog = std::make_shared<Program>();
            prog->loc = s.loc();
            prog->global_scope = state.reset_stack();
            prog->global_scope->owner = prog;
            // global_scope spans the whole file; begin = 0, end is updated after
            // all top-level statements are parsed.
            prog->global_scope->loc = prog->loc;
            prog->global_scope->loc.pos.begin = 0;
            prog->struct_type = std::make_shared<StructType>(prog->loc);
            prog->struct_type->base = prog;
            auto st = state.enter_struct(prog->struct_type);
            s.skip_line();
            std::shared_ptr<Node> comment;
            auto collect_comments = [&] {
                // get comments and add to scope
                comment = s.get_comments();
            };
            while (!s.eos()) {
                collect_comments();
                std::shared_ptr<Node> expr = parse_test();
                if (!expr) {
                    expr = parse_statement();
                }
                if (auto member = ast::as<Member>(expr)) {
                    member->comment = std::move(comment);
                }
                else {
                    // if top level statement is not member, add comment to program
                    if (comment) {
                        prog->elements.push_back(std::move(comment));
                    }
                }
                prog->elements.push_back(std::move(expr));
                s.shrink();
                s.skip_white();
            }
            if (!prog->elements.empty()) {
                prog->global_scope->loc.pos.end = prog->elements.back()->loc.pos.end;
            }
            return prog;
        }

       private:
        friend struct ParserTest;

        // :\\r\\n
        std::shared_ptr<Node> must_consume_indent_sign(std::string_view hint) {
            s.skip_white();
            auto msg = futils::strutil::concat<std::string>(hint, ", only `:` is needed");
            if (state.error_tolerant) {
                auto indent = s.consume_token(":");
                if (!indent) {
                    auto token = s.token_error(":", msg);
                    state.errors.locations.insert(state.errors.locations.end(), token.locations.begin(), token.locations.end());
                    s.recover_to_prev_skip();
                }
            }
            else {
                s.must_consume_token(":", msg);
            }
            s.skip_space();
            s.consume_token(lexer::Tag::comment);  // optional comment after ':'
            auto follow_comment = s.get_comments();
            s.must_consume_token(lexer::Tag::line, "line expected after ':'");
            s.skip_line();
            return follow_comment;
        }

        /*
            <indent scope> ::= ":" <line> (<indent> <statement>)+
        */
        std::shared_ptr<IndentBlock> parse_indent_block(const std::shared_ptr<Node>& scope_owner, std::string_view hint, std::vector<std::shared_ptr<Ident>>* ident = nullptr) {
            // Consume the initial indent sign
            auto follow_comment = must_consume_indent_sign(hint);

            // Get the base indent token
            auto base = s.must_consume_token(lexer::Tag::indent, "indent expected after ':'");

            // Create a shared pointer for the IndentBlock
            auto block = std::make_shared<IndentBlock>(base.loc);

            block->follow_comment = std::move(follow_comment);
            block->struct_type = std::make_shared<StructType>(base.loc);

            assert(scope_owner != nullptr);
            block->struct_type->base = scope_owner;

            // Create a new context for the current indent level
            auto current_indent = base.token.size();
            auto c = state.new_indent(s, current_indent, block->scope, scope_owner);
            auto ss = state.enter_struct(block->struct_type);

            if (ident) {
                for (auto& i : *ident) {
                    i->scope = block->scope;
                    block->scope->push(i);
                    check_duplicated_def(i.get());
                }
            }

            std::shared_ptr<Node> comment;
            auto collect_comments = [&] {
                // get comments and add to scope
                comment = s.get_comments();
            };

            auto parse_a_line = [&] {
                collect_comments();
                bool line_skipped = false;
                while (!line_skipped) {
                    auto expr = parse_statement(&line_skipped);
                    if (auto member = ast::as<Member>(expr)) {
                        member->comment = std::move(comment);
                    }
                    else {
                        if (comment) {
                            block->elements.push_back(std::move(comment));
                        }
                    }
                    block->elements.push_back(std::move(expr));
                    if (s.peek_token(lexer::Tag::indent) || s.eos()) {
                        break;
                    }
                }
            };

            // Parse and add the first element
            parse_a_line();

            // Parse and add subsequent elements with the same indent level
            while (auto indent = s.peek_token(lexer::Tag::indent)) {
                if (indent->token.size() != current_indent) {
                    break;
                }
                s.must_consume_token(lexer::Tag::indent, "to start a new line in indent block");
                parse_a_line();
            }

            // Record the body extent on the scope so language servers can do
            // position->scope lookups. begin = first body indent, end = last
            // body element end (or base end for empty bodies — shouldn't happen
            // since indent blocks require at least one statement, but be safe).
            block->scope->loc.file = base.loc.file;
            block->scope->loc.line = base.loc.line;
            block->scope->loc.col = base.loc.col;
            block->scope->loc.pos.begin = base.loc.pos.begin;
            if (!block->elements.empty()) {
                block->scope->loc.pos.end = block->elements.back()->loc.pos.end;
            }
            else {
                block->scope->loc.pos.end = base.loc.pos.end;
            }

            return block;
        }

        void export_union_field(const std::shared_ptr<Identity>& cond0, std::vector<std::shared_ptr<Identity>>& cond, const std::shared_ptr<StructUnionType>& type) {
            assert(cond.size() == type->structs.size());
            type->cond = cond0;
            for (auto& c : cond) {
                type->conds.push_back(c);
            }
            std::map<std::string, std::vector<std::shared_ptr<UnionCandidate>>> m;
            for (size_t i = 0; i < type->conds.size(); i++) {
                auto& c = type->conds[i];
                auto& f = type->structs[i];
                for (auto& d : f->fields) {
                    if (!d->ident) {
                        continue;
                    }
                    if (!ast::as<Field>(d)) {
                        continue;
                    }
                    if (auto found = m.find(d->ident->ident); found != m.end()) {
                        for (auto& c1 : found->second) {
                            if (c1->cond.lock() == c) {
                                error(d->loc, "duplicate field name: ", d->ident->ident).error(c->loc, "previous definition is here").report();
                            }
                        }
                    }
                    auto cand = std::make_shared<UnionCandidate>(d->loc);
                    cand->cond = c;
                    cand->field = ast::cast_to<Field>(d);
                    m[d->ident->ident].push_back(std::move(cand));
                }
            }
            std::vector<std::shared_ptr<UnionCandidate>> null_cache;
            auto get_null_cache = [&](size_t i) {
                assert(i < type->conds.size());
                if (null_cache.size() <= i) {
                    null_cache.resize(i + 1);
                }
                if (!null_cache[i]) {
                    null_cache[i] = std::make_shared<UnionCandidate>(type->loc);
                    null_cache[i]->cond = type->conds[i];
                }
                return null_cache[i];
            };
            for (auto& [k, v] : m) {
                auto union_type = std::make_shared<UnionType>();
                union_type->cond = cond0;
                union_type->loc = v[0]->loc;
                auto ident = std::make_shared<Ident>(union_type->loc, k);
                ident->usage = IdentUsage::define_field;
                ident->scope = state.current_scope();
                ident->scope->push(ident);
                ident->expr_type = union_type;
                auto field = std::make_shared<Field>(union_type->loc);
                field->ident = ident;
                ident->base = field;
                field->field_type = union_type;
                field->belong = state.current_member();
                union_type->base_type = type;
                size_t cand_i = 0;
                for (auto& c : v) {
                    while (c->cond.lock() != type->conds[cand_i]) {
                        union_type->candidates.push_back(get_null_cache(cand_i));
                        cand_i++;
                    }
                    union_type->candidates.push_back(c);
                    cand_i++;
                }
                type->union_fields.push_back(field);
                state.add_to_struct(std::move(field));
            }
        }

        /*
            <match> ::= "match" <expr>? <match branch>*
            <match branch> ::= <expr> [":" <indent block> | "=>" <statement>]
        */
        std::shared_ptr<Match> parse_match(lexer::Token&& token) {
            // Create a shared pointer for the Match
            auto match = std::make_shared<Match>(token.loc);

            std::shared_ptr<StructUnionType> union_ = std::make_shared<StructUnionType>(match->loc);
            match->struct_union_type = union_;
            union_->base = match;

            std::vector<std::shared_ptr<Identity>> cond;

            auto cs = state.cond_scope(match->cond_scope, match);

            auto push_union_to_current_struct = [&] {
                auto f = std::make_shared<Field>(match->loc);
                f->field_type = union_;
                f->belong = state.current_member();
                state.add_to_struct(std::move(f));
                cs.execute();
                export_union_field(match->cond, cond, union_);
            };

            s.skip_white();

            if (!s.expect_token(":")) {
                match->cond = parse_expr_identity();
            }

            // Consume the initial indent sign
            must_consume_indent_sign("to start match branch");

            auto stmt_with_struct = [&](lexer::Loc loc, std::shared_ptr<ast::MatchBranch>& br) {
                auto scoped = std::make_shared<ScopedStatement>(loc);
                scoped->struct_type = std::make_shared<StructType>(loc);
                scoped->struct_type->base = br;
                auto s_scope = state.enter_struct(scoped->struct_type);
                auto c_scope = state.cond_scope(scoped->scope, br);
                scoped->statement = parse_statement();
                union_->structs.push_back(scoped->struct_type);
                br->then = std::move(scoped);
            };

            auto collect_comments = [&](std::shared_ptr<MatchBranch>& b) {
                b->comment = s.get_comments();
            };

            auto parse_match_branch = [&]() -> std::shared_ptr<MatchBranch> {
                auto br = std::make_shared<MatchBranch>();
                br->belong = match;
                br->cond = parse_expr_identity();
                collect_comments(br);
                if (auto b = ast::as<ast::Binary>(br->cond->expr); b && b->op == ast::BinaryOp::comma) {
                    auto c = std::make_shared<ast::OrCond>(b->loc, ast::cast_to<ast::Binary>(br->cond->expr));
                    collect_args(c->base, c->conds);
                    br->cond->expr = std::move(c);
                }
                cond.push_back(br->cond);
                br->loc = br->cond->loc;
                s.skip_white();
                auto sym = s.consume_token("=>");
                if (!sym) {
                    auto tok = s.peek_token(":");
                    auto block = parse_indent_block(br, "to start block style match branch");
                    union_->structs.push_back(block->struct_type);
                    br->then = std::move(block);
                    br->sym_loc = tok->loc;
                    return br;
                }
                br->sym_loc = sym->loc;
                s.skip_white();
                stmt_with_struct(sym->loc, br);
                return br;
            };

            // Get the base indent token
            auto base = s.must_consume_token(lexer::Tag::indent, "indent expected after `match`");

            // Create a new context for the current indent level
            auto current_indent = base.token.size();
            auto c = state.new_indent_no_scope(s, current_indent);

            // Parse and add the first element
            match->branch.push_back(parse_match_branch());

            // Parse and add subsequent elements with the same indent level
            while (auto indent = s.peek_token(lexer::Tag::indent)) {
                if (indent->token.size() < current_indent) {
                    break;
                }
                s.must_consume_token(lexer::Tag::indent, "to start a new line in match branch");
                match->branch.push_back(parse_match_branch());
            }

            push_union_to_current_struct();

            return match;
        }

        /*
            <if> ::= "if" <expr> <indent scope> ("elif" <expr> <block>)* ("else" <indent scope>)?
        */
        std::shared_ptr<If> parse_if(lexer::Token&& token) {
            s.skip_white();
            auto if_ = std::make_shared<If>(token.loc);

            auto cs = state.cond_scope(if_->cond_scope, if_);

            // 解析して if の条件式とブロックを設定
            if_->cond = parse_expr_identity();
            std::shared_ptr<StructUnionType> union_ = std::make_shared<StructUnionType>(if_->loc);
            if_->struct_union_type = union_;
            union_->base = if_;

            std::vector<std::shared_ptr<Identity>> cond;
            cond.push_back(if_->cond);

            auto push_union_to_current_struct = [&] {
                auto f = std::make_shared<Field>(if_->loc);
                f->field_type = union_;
                f->belong = state.current_member();
                state.add_to_struct(std::move(f));
                cs.execute();
                export_union_field(nullptr, cond, union_);
            };

            auto body_with_struct = [&](lexer::Loc loc, auto& block, const std::shared_ptr<If>& owner, std::string_view hint) {
                auto tmp = parse_indent_block(owner, hint);
                union_->structs.push_back(tmp->struct_type);
                block = std::move(tmp);
            };

            body_with_struct(if_->loc, if_->then, if_, "to start `if` body");

            auto cur_indent = state.current_indent();

            auto detect_end = [&] {
                if (cur_indent != 0) {
                    auto indent_token = s.peek_token(lexer::Tag::indent);
                    if (!indent_token || indent_token->token.size() != cur_indent) {
                        return true;  // 次のインデントが現在のインデントと異なれば終了
                    }
                }
                return false;
            };

            auto consume_indent = [&] {
                if (cur_indent != 0) {
                    s.must_consume_token(lexer::Tag::indent, "to start a new line in if block");
                }
            };

            if (detect_end()) {
                push_union_to_current_struct();
                return if_;
            }

            consume_indent();  // elif or else のため次のインデントを消費

            // elif ブロックの解析
            std::shared_ptr<If> current_if = if_;
            while (auto tok = s.consume_token("elif")) {
                auto elif = std::make_shared<If>(tok->loc);
                s.skip_white();
                elif->cond = parse_expr_identity();
                cond.push_back(elif->cond);
                body_with_struct(tok->loc, elif->then, elif, "to start `elif` body");
                current_if->els = elif;
                current_if = std::move(elif);
                if (detect_end()) {
                    push_union_to_current_struct();
                    return if_;
                }
                consume_indent();  // else or elif のため次のインデントを消費
            }

            // else ブロックの解析
            if (auto l = s.consume_token("else")) {
                // TODO(on-keyday):
                // because JSONConverter not accept nullptr for array element
                // use range_exclusive(in syntax, `..`) for else cond
                // `..` match to any condition
                auto range = std::make_shared<Range>();
                range->loc = l->loc;
                range->op = ast::BinaryOp::range_exclusive;
                auto identity = std::make_shared<Identity>();
                identity->loc = l->loc;
                identity->expr = range;
                cond.push_back(std::move(identity));
                if_->struct_union_type->exhaustive = true;
                body_with_struct(if_->loc, current_if->els, current_if, "to start `else` body");
            }
            else {
                if (cur_indent != 0) {
                    // 同じインデントだが elifでもelseでもなかったので読んだインデントを戻しておく
                    s.backward();
                }
            }

            push_union_to_current_struct();

            return if_;
        }

        std::shared_ptr<Ident> parse_ident_no_scope(std::string_view hint) {
            if (state.error_tolerant) {
                auto f = s.consume_token(lexer::Tag::ident);
                if (!f) {
                    auto errs = s.token_error(lexer::Tag::ident, hint);
                    state.errors.locations.insert(state.errors.locations.end(), errs.locations.begin(), errs.locations.end());
                    s.recover_to_prev_skip();
                    auto ident = std::make_shared<Ident>(s.loc(), "$dummy");  // error tolerant mode; return dummy ident
                    ident->usage = IdentUsage::bad_ident;
                    return ident;
                }
                return std::make_shared<Ident>(f->loc, std::move(f->token));
            }
            auto token = s.must_consume_token(lexer::Tag::ident, hint);
            return std::make_shared<Ident>(token.loc, std::move(token.token));
        }

        std::shared_ptr<Ident> parse_ident(std::string_view hint) {
            auto ident = parse_ident_no_scope(hint);
            auto scope = state.current_scope();
            scope->push(ident);
            ident->scope = std::move(scope);
            return ident;
        }

        std::shared_ptr<Paren> parse_paren(lexer::Token&& token) {
            auto paren = std::make_shared<Paren>(token.loc);
            s.skip_white();
            paren->expr = parse_expr();
            s.skip_white();
            token = s.must_consume_token(")", "to close parenthesis");
            paren->end_loc = token.loc;
            return paren;
        }

        std::shared_ptr<StrLiteral> parse_str_literal(lexer::Token&& lit) {
            auto literal = std::make_shared<StrLiteral>(lit.loc, std::move(lit.token));
            auto c = unescape(literal->value);
            if (!c) {
                s.report_error(lit.loc, "invalid string literal");
            }
            literal->length = c->size();
            if (!futils::base64::encode(*c, literal->binary_value)) {
                s.report_error(lit.loc, "failed to encode string to base64 (internal error)");
            }
            return literal;
        }

        std::shared_ptr<RegexLiteral> parse_regex_literal(lexer::Token&& lit) {
            auto literal = std::make_shared<RegexLiteral>(lit.loc, std::move(lit.token));
            return literal;
        }

        std::shared_ptr<TypeLiteral> parse_type_literal(lexer::Token&& lit) {
            s.skip_line();
            auto typ = parse_type(false);
            s.skip_line();
            auto end_tok = s.must_consume_token(">", "to close type literal");
            auto literal = std::make_shared<TypeLiteral>(lit.loc, std::move(typ), end_tok.loc);
            return literal;
        }

        std::shared_ptr<CharLiteral> parse_char_literal(lexer::Token&& lit) {
            auto literal = std::make_shared<CharLiteral>(lit.loc, std::move(lit.token));
            auto c = unescape(literal->value);
            if (!c) {
                s.report_error(lit.loc, "invalid char literal");
            }
            std::u32string str;
            char32_t code;
            if (futils::utf::convert(*c, str)) {
                if (str.size() != 1) {
                    s.report_error(lit.loc, "invalid char literal; expect 1 char but got ", nums(str.size()));
                }
                code = str[0];
            }
            else {
                if (c->size() != 1) {
                    s.report_error(lit.loc, "invalid char literal; expect 1 char but got ", nums(c->size()));
                }
                code = (*c)[0];
            }
            literal->code = code;
            return literal;
        }

        /*
            <prim> ::= <int-literal> | <bool-literal> | <str-literal> | <ident> | "(" <expr> ")" | <if>
        */
        std::shared_ptr<Expr> parse_prim(bool* line_skipped) {
            if (auto token = s.consume_token(lexer::Tag::int_literal)) {
                return std::make_shared<IntLiteral>(token->loc, std::move(token->token));
            }
            if (auto b = s.consume_token(lexer::Tag::bool_literal)) {
                return std::make_shared<BoolLiteral>(b->loc, b->token == "true");
            }
            if (auto t = s.consume_token(lexer::Tag::str_literal)) {
                return parse_str_literal(std::move(*t));
            }
            if (auto t = s.consume_token(lexer::Tag::regex_literal)) {
                return parse_regex_literal(std::move(*t));
            }
            if (auto t = s.consume_token(lexer::Tag::char_literal)) {
                return parse_char_literal(std::move(*t));
            }
            if (auto i = s.consume_token("input")) {
                return std::make_shared<SpecialLiteral>(i->loc, SpecialLiteralKind::input_);
            }
            if (auto o = s.consume_token("output")) {
                return std::make_shared<SpecialLiteral>(o->loc, SpecialLiteralKind::output_);
            }
            if (auto c = s.consume_token("config")) {
                return std::make_shared<SpecialLiteral>(c->loc, SpecialLiteralKind::config_);
            }
            if (auto paren = s.consume_token("(")) {
                return parse_paren(std::move(*paren));
            }
            if (auto if_ = s.consume_token("if")) {
                if (line_skipped) {
                    *line_skipped = true;
                }
                return parse_if(std::move(*if_));
            }
            if (auto match = s.consume_token("match")) {
                if (line_skipped) {
                    *line_skipped = true;
                }
                return parse_match(std::move(*match));
            }
            if (auto typ = s.consume_token("<")) {
                return parse_type_literal(std::move(*typ));
            }
            if (auto i = s.peek_token(lexer::Tag::ident)) {
                auto i_desc = ast::is_int_type(i->token);
                auto f_desc = ast::is_float_type(i->token);
                if (i_desc || f_desc || i->token == "void" || i->token == "bool") {
                    std::shared_ptr<ast::Type> type;
                    if (i_desc) {
                        type = std::make_shared<ast::IntType>(i->loc, i_desc->bit_size, i_desc->endian, i_desc->is_signed);
                    }
                    else if (f_desc) {
                        type = std::make_shared<ast::FloatType>(i->loc, f_desc->bit_size, f_desc->endian);
                    }
                    else if (i->token == "void") {
                        type = std::make_shared<ast::VoidType>(i->loc);
                    }
                    else if (i->token == "bool") {
                        type = std::make_shared<ast::BoolType>(i->loc);
                    }
                    else {
                        assert(false);
                    }
                    auto type_literal = std::make_shared<TypeLiteral>(i->loc, std::move(type), i->loc);
                    s.must_consume_token(lexer::Tag::ident, "THIS MUST BE SUCCESS; if shown, parser bug!!");
                    return type_literal;
                }
            }
            else if (state.error_tolerant) {  // not found ident
                s.recover_to_prev_skip();
                auto err = s.token_error(lexer::Tag::ident, "field, variable, type name for type literal or function name expected");
                state.errors.locations.insert(state.errors.locations.end(), err.locations.begin(), err.locations.end());
                return std::make_shared<BadExpr>(s.loc(), brgen::concat(state.errors.locations.back().msg));
            }
            return parse_ident("field, variable, type name for type literal or function name expected");
        }

        void collect_args(const std::shared_ptr<Expr>& args, auto& res) {
            if (auto a = ast::as<Binary>(args); a && a->op == ast::BinaryOp::comma) {
                collect_args(a->left, res);
                collect_args(a->right, res);
            }
            else {
                res.push_back(args);
            }
        }

        std::shared_ptr<Call> parse_call(lexer::Token&& token, std::shared_ptr<Expr>& p) {
            auto call = std::make_shared<Call>(token.loc, std::move(p));
            s.skip_white();
            if (!s.expect_token(")")) {
                call->raw_arguments = parse_expr();
                collect_args(call->raw_arguments, call->arguments);
                s.skip_white();
            }
            token = s.must_consume_token(")", "to close function call");
            call->end_loc = token.loc;
            return call;
        }

        std::shared_ptr<Expr> parse_call_or_cast(lexer::Token&& token, std::shared_ptr<Expr>& p) {
            auto call = parse_call(std::move(token), p);
            if (auto typ = ast::as<ast::TypeLiteral>(call->callee)) {
                auto copy = typ->type_literal;
                return std::make_shared<Cast>(std::move(call), std::move(copy), call->arguments);
            }
            return call;
        }

        std::shared_ptr<Index> parse_index(lexer::Token&& token, std::shared_ptr<Expr>& p) {
            auto call = std::make_shared<Index>(token.loc, std::move(p));
            s.skip_white();
            call->index = parse_expr();
            s.skip_white();
            token = s.must_consume_token("]", "to close index");
            call->end_loc = token.loc;
            return call;
        }

        std::shared_ptr<MemberAccess> parse_access(lexer::Token&& token, auto&& p) {
            s.skip_white();
            auto ident = parse_ident_no_scope("member ident expected after '.'");
            ident->usage = IdentUsage::reference_member;
            auto member = std::make_shared<MemberAccess>(token.loc, std::move(p), std::move(ident));
            member->member->base = member;
            return member;
        }

        /*
            <post> ::= <prim>  ("(" <expr> ")" | <post> "." <ident> | <post> "[" <expr> "]")*
        */
        std::shared_ptr<Expr> parse_post(bool* line_skipped) {
            auto p = parse_prim(line_skipped);
            for (;;) {
                // An expression inside of the brackets allows a regex literal again when it ends,
                // so this is set before each postfix: the `/` in `f(a) / f(b)` is a division.
                s.set_regex_mode(false);
                s.skip_space();
                if (auto c = s.consume_token("(")) {
                    p = parse_call_or_cast(std::move(*c), p);
                }
                else if (auto c = s.consume_token(".")) {
                    p = parse_access(std::move(*c), p);
                }
                else if (auto c = s.consume_token("[")) {
                    p = parse_index(std::move(*c), p);
                }
                else {
                    break;
                }
            }
            return p;
        }

        std::optional<lexer::Token> consume_op(size_t& i, auto& ops) {
            for (i = 0; i < ops.size(); i++) {
                if constexpr (futils::helper::is_template_instance_of<std::decay_t<decltype(ops[i])>, std::pair>) {
                    if (auto t = s.consume_token(ops[i].second)) {
                        return t;
                    }
                }
                else {
                    if (auto t = s.consume_token(ops[i])) {
                        return t;
                    }
                }
            }
            return std::nullopt;
        }

        /*
            <unary> ::= <post> | <unary-op> <unary>
            <unary-op> ::= <unary-op> | <unary-op> <unary-op> <unary>
        */
        std::shared_ptr<Expr> parse_unary(bool* line_skipped) {
            std::vector<std::shared_ptr<Unary>> stack;
            size_t i;
            s.skip_space();
            for (;;) {
                if (auto token = consume_op(i, ast::enum_array<UnaryOp>)) {
                    stack.push_back(std::make_shared<Unary>(token->loc, UnaryOp(i)));
                    s.skip_white();
                    continue;
                }
                break;
            }
            auto target = parse_post(line_skipped);  // return non-nullptr or throw error
            while (stack.size()) {
                auto ptr = std::move(stack.back());
                stack.pop_back();
                ptr->expr = std::move(target);
                target = std::move(ptr);
            }
            return target;
        }

        bool is_finally_ident(const std::shared_ptr<ast::Expr>& expr, std::shared_ptr<ast::Ident>* ident) {
            if (expr->node_type == ast::NodeType::ident) {
                if (ident) {
                    *ident = ast::cast_to<ast::Ident>(expr);
                }
                return true;
            }
            if (expr->node_type == ast::NodeType::index) {
                return is_finally_ident(static_cast<ast::Index*>(expr.get())->expr, ident);
            }
            if (expr->node_type == ast::NodeType::member_access) {
                return is_finally_ident(static_cast<ast::MemberAccess*>(expr.get())->target, ident);
            }
            if (expr->node_type == ast::NodeType::special_literal) {
                return true;
            }
            return false;
        }

        void check_duplicated_def(ast::Ident* ident) {
            auto found = ident->scope->lookup_current(
                [&](std::shared_ptr<ast::Ident>& i) {
                    if (i->usage != ast::IdentUsage::unknown && i->ident == ident->ident) {
                        return true;
                    }
                    return false;
                },
                ident);
            if (found) {
                error(ident->loc, "duplicate definition of ", ident->ident)
                    .error((*found)->loc, "previous definition is here")
                    .report();
            }
        }

        void rewrite_ident_scope(const std::shared_ptr<ast::Ident>& ident) {
            std::erase_if(ident->scope->objects, [&](auto& i) {
                return i.lock() == ident;
            });
            ident->scope = state.current_scope();
            ident->scope->push(ident);
        }

        void check_assignment(const std::shared_ptr<Binary>& assign) {
            if (assign->op == ast::BinaryOp::define_assign ||
                assign->op == ast::BinaryOp::const_assign ||
                assign->op == ast::BinaryOp::in_assign) {
                auto ident = ast::as<ast::Ident>(assign->left);
                if (!ident) {
                    if (state.error_tolerant) {
                        (void)state.errors.error(assign->left->loc, "left of `:=`, `::=`, or `in` must be ident");
                        return;
                    }
                    s.report_error(assign->left->loc, "left of `:=`, `::=`, or `in` must be ident");
                }
                ident->usage = assign->op == ast::BinaryOp::const_assign
                                   ? ast::IdentUsage::define_const
                                   : ast::IdentUsage::define_variable;
                ident->base = assign;
                // rewrite scope information for semantic analysis
                rewrite_ident_scope(ast::cast_to<ast::Ident>(assign->left));
                check_duplicated_def(ident);
            }
            else {  // otherwise, assign
                std::shared_ptr<ast::Ident> ident;
                if (!is_finally_ident(assign->left, &ident)) {
                    if (state.error_tolerant) {
                        (void)state.errors.error(assign->left->loc, "left of `=` must be ident, member access, indexed or input/output/config");
                        return;
                    }
                    s.report_error(assign->left->loc, "left of `=` must be ident, member access, indexed or input/output/config");
                }
                if (ident) {
                    rewrite_ident_scope(ident);
                }
            }
        }

        struct BinOpStack {
            size_t depth = 0;
            std::shared_ptr<Expr> expr;
        };

        bool appear_valid_range_end() {
            for (auto u : enum_array<ast::UnaryOp>) {
                if (s.expect_token(u.second)) {
                    return true;
                }
            }
            if (s.expect_token(lexer::Tag::ident) ||
                s.expect_token(lexer::Tag::bool_literal) ||
                s.expect_token(lexer::Tag::int_literal) ||
                s.expect_token(lexer::Tag::str_literal) ||
                s.expect_token(lexer::Tag::char_literal) ||
                s.expect_token("input") || s.expect_token("output") ||
                s.expect_token("if") || s.expect_token("match")) {
                return true;
            }
            return false;
        }

        std::shared_ptr<Identity> parse_expr_identity(bool* line_skipped = nullptr) {
            return std::make_shared<Identity>(parse_expr(line_skipped));
        }

        /*
            <expr> ::= <unary> | <unary> <bin-op> <expr>
            <bin-op> ::= <bin-op> | <bin-op> <bin-op> <expr>
        */
        std::shared_ptr<Expr> parse_expr(bool* line_skipped = nullptr) {
            std::shared_ptr<Expr> expr;
            size_t depth;
            std::vector<BinOpStack> stack;
            size_t i;
            auto parse_low = [&] {
                expr = parse_unary(line_skipped);  // return non-nullptr or throw error
                depth = 0;
            };

            auto stack_is_on_depth = [&] {
                return stack.size() && stack.back().depth == depth;
            };

            auto pop_stack = [&] {
                auto op = std::move(stack.back());
                stack.pop_back();
                return op;
            };

            auto update_stack = [&] {  // returns true if `continue` required
                if (stack_is_on_depth()) {
                    auto op = pop_stack();
                    if (op.expr->node_type == NodeType::binary) {
                        if (depth == ast::bin_assign_layer) {
                            stack.push_back(std::move(op));
                        }
                        else {
                            auto b = static_cast<Binary*>(op.expr.get());
                            b->right = std::move(expr);
                            expr = std::move(op.expr);
                        }
                    }
                    else if (op.expr->node_type == NodeType::range) {
                        auto b = static_cast<Range*>(op.expr.get());
                        b->end = std::move(expr);
                        expr = std::move(op.expr);
                    }
                    else if (op.expr->node_type == NodeType::cond) {
                        auto cop = static_cast<Cond*>(op.expr.get());
                        if (!cop->then) {
                            cop->then = std::move(expr);
                            s.skip_white();
                            auto token = s.must_consume_token(":", "to separate `then` and `else` part of conditional expression");
                            cop->els_loc = token.loc;
                            stack.push_back(std::move(op));
                            s.skip_white();
                            parse_low();
                            return true;
                        }
                        else {
                            stack.push_back(std::move(op));
                        }
                    }
                }
                return false;
            };

            auto post_update_stack = [&] {
                if (depth == ast::bin_cond_layer) {
                    while (stack_is_on_depth()) {
                        auto op = pop_stack();
                        auto cop = static_cast<Cond*>(op.expr.get());
                        if (!cop->then || !cop->cond) {
                            s.report_error("expect cond with `cond` and `then` but not; parser bug");
                        }
                        cop->els = std::move(expr);
                        expr = std::move(op.expr);
                    }
                }
                else if (depth == ast::bin_assign_layer) {
                    while (stack_is_on_depth()) {
                        auto op = pop_stack();
                        auto b = static_cast<Binary*>(op.expr.get());
                        if (!b->left) {
                            s.report_error("expect binary with `left` but not; parser bug");
                        }
                        b->right = std::move(expr);
                        check_assignment(ast::cast_to<Binary>(op.expr));
                        expr = std::move(op.expr);
                    }
                }
            };

            // treat range expression specially
            if (!s.expect_token("..") && !s.expect_token("..=")) {
                parse_low();  // first time
            }
            else {
                depth = 0;
            }
            s.set_regex_mode(false);  // from here, regex literal is not allowed

            while (depth < ast::bin_layer_len) {
                if (update_stack()) {
                    continue;
                }
                s.skip_space();
                if (depth == ast::bin_cond_layer) {
                    if (auto token = s.consume_token("?")) {
                        s.set_regex_mode(true);  // from here, regex literal is allowed
                        stack.push_back(BinOpStack{.depth = depth, .expr = std::make_shared<Cond>(token->loc, std::move(expr))});
                        s.skip_white();
                        parse_low();
                        continue;
                    }
                }
                else {
                    if (auto token = consume_op(i, ast::bin_layers[depth])) {
                        s.set_regex_mode(true);  // from here, regex literal is allowed
                        if (depth == ast::bin_compare_layer) {
                            if (auto bin = as<Binary>(expr); bin && is_compare_op(bin->op)) {
                                // this is like `a == b == c` but this language not support it
                                s.report_error(token->loc, "unexpected `", token->token, "`");
                            }
                        }
                        if (depth == ast::bin_range_layer) {
                            if (auto bin = as<Range>(expr); bin && is_range_op(bin->op)) {
                                // this is like `a .. b .. c` but this language not support it
                                s.report_error(token->loc, "unexpected `", token->token, "`");
                            }
                            s.skip_space();  // for safety, skip only space, not line
                            auto r = std::make_shared<Range>(token->loc, std::move(expr), *ast::from_string<ast::BinaryOp>(ast::bin_layers[depth][i]));
                            if (appear_valid_range_end()) {
                                s.skip_white();
                                stack.push_back(BinOpStack{.depth = depth, .expr = std::move(r)});
                                parse_low();
                                continue;
                            }
                            expr = std::move(r);
                            continue;
                        }
                        s.skip_white();
                        auto b = std::make_shared<Binary>(token->loc, std::move(expr), *ast::from_string<ast::BinaryOp>(ast::bin_layers[depth][i]));
                        if (depth == 0) {                          // special case, needless to use stack
                            b->right = parse_unary(line_skipped);  // return non-nullptr or throw error
                            expr = std::move(b);
                        }
                        else {
                            stack.push_back(BinOpStack{.depth = depth, .expr = std::move(b)});
                            parse_low();
                        }
                        continue;
                    }
                }
                post_update_stack();
                depth++;
            }
            s.set_regex_mode(true);
            return expr;
        }

        /*
            <loop> ::= "for" <expr>? (";" <expr>?)? (";" <expr>?)? <indent block>
        */
        std::shared_ptr<Loop> parse_for(lexer::Token&& token) {
            auto for_ = std::make_shared<Loop>(token.loc);
            auto cs = state.cond_scope(for_->cond_scope, for_);
            s.skip_white();
            constexpr auto hint = "to start `for` body";
            if (s.expect_token(":")) {
                for_->body = parse_indent_block(for_, hint);
                return for_;
            }
            if (!s.expect_token(";")) {
                for_->init = parse_expr();
                s.skip_white();
                // like `for x in 0..10`
                if (auto in_ = s.consume_token("in")) {
                    s.skip_white();
                    auto range = parse_expr();
                    auto bin = std::make_shared<ast::Binary>(in_->loc, std::move(for_->init), ast::BinaryOp::in_assign);
                    bin->right = std::move(range);
                    check_assignment(bin);
                    for_->init = std::move(bin);
                    s.skip_white();
                    for_->body = parse_indent_block(for_, hint);
                    return for_;
                }
            }
            if (s.expect_token(":")) {
                for_->cond = std::move(for_->init);
                for_->body = parse_indent_block(for_, hint);
                return for_;
            }
            s.must_consume_token(";", " to separate `init` and `cond` part of `for` loop");
            s.skip_white();
            if (!s.expect_token(";")) {
                for_->cond = parse_expr();
                s.skip_white();
            }
            if (s.expect_token(":")) {
                for_->body = parse_indent_block(for_, hint);
                return for_;
            }
            s.must_consume_token(";", " to separate `cond` and `step` part of `for` loop");
            s.skip_white();
            if (!s.expect_token(":")) {
                for_->step = parse_expr();
                s.skip_white();
            }
            for_->body = parse_indent_block(for_, hint);
            return for_;
        }

        /*
            <func type> ::= "fn" "(" (<type> ("," <type>)*)? ")" ("->" <type>)?
        */
        // fn (a :int,b :int) -> int
        std::shared_ptr<FunctionType> parse_func_type(lexer::Token&& tok) {
            auto func_type = std::make_shared<FunctionType>(tok.loc, true);
            s.skip_white();
            s.must_consume_token("(", "to open function type parameter list");
            s.skip_white();
            bool second = false;
            while (!s.expect_token(")")) {
                if (second) {
                    s.must_consume_token(",", "to separate function type parameters");
                }
                if (s.consume_token(lexer::Tag::ident)) {
                    s.skip_white();
                }
                s.must_consume_token(":", "to separate function type parameter name and type");
                s.skip_white();
                func_type->parameters.push_back(parse_type(true));
                s.skip_white();
                second = true;
            }
            s.must_consume_token(")", "to close function type parameter list");
            s.skip_space();  // for safety, skip only space, not line
            if (s.consume_token("->")) {
                s.skip_white();
                func_type->return_type = parse_type(true);
            }
            return func_type;
        }

        /*
            <type> ::= <array type> | <int type> | <str type> | <func type> | <ident type>
            <array type> ::= "[" <expr>? "]" <type>
            <int literal type> ::= <int literal>
            <str literal type> ::= <str literal>
            <ident type> ::= <ident> ("." <ident>)* ( "[" <type> "]" )?
        */
        std::shared_ptr<Type> parse_type(bool as_argument) {
            if (auto arr_begin = s.consume_token("[")) {
                s.skip_white();
                std::shared_ptr<Expr> expr;
                if (!s.expect_token("]")) {
                    expr = parse_expr();
                    s.skip_white();
                }
                auto end_tok = s.must_consume_token("]", "to close array type");
                s.skip_space();
                auto base_type = parse_type(as_argument);
                return std::make_shared<ArrayType>(arr_begin->loc, std::move(expr), end_tok.loc, std::move(base_type), true);
            }

            if (auto lit = s.consume_token(lexer::Tag::str_literal)) {
                return std::make_shared<StrLiteralType>(std::move(parse_str_literal(std::move(*lit))), true);
            }

            if (auto lit = s.consume_token(lexer::Tag::regex_literal)) {
                return std::make_shared<RegexLiteralType>(std::move(parse_regex_literal(std::move(*lit))), true);
            }

            if (auto fn = s.consume_token("fn")) {
                return parse_func_type(std::move(*fn));
            }

            if (auto void_ = s.consume_token("void")) {
                return std::make_shared<VoidType>(void_->loc, true);
            }

            if (auto bool_ = s.consume_token("bool")) {
                return std::make_shared<BoolType>(bool_->loc, true);
            }

            if (auto format = s.consume_token("format")) {
                auto fmt = parse_format(std::move(*format), true);
                return fmt->body->struct_type;
            }

            lexer::Token ident;

            constexpr auto type_hint = "to specify type name, types are like `T`, `[]T`, `[x][10]T`, `fn(p :T,:U) -> T`, `\"magic_number\"`, `/regex/`, `imported.T`";

            if (state.error_tolerant) {
                auto f = s.consume_token(lexer::Tag::ident);
                if (!f) {
                    auto errs = s.token_error(lexer::Tag::ident, type_hint);
                    state.errors.locations.insert(state.errors.locations.end(), errs.locations.begin(), errs.locations.end());
                    ident = lexer::Token{
                        .token = "$dummy",
                        .loc = s.loc(),
                    };
                    s.recover_to_prev_skip();
                }
                else {
                    ident = std::move(*f);
                }
            }
            else {
                ident = s.must_consume_token(lexer::Tag::ident, type_hint);
            }

            if (auto desc = is_int_type(ident.token)) {
                return std::make_shared<IntType>(ident.loc, desc->bit_size, desc->endian, desc->is_signed, true);
            }
            if (auto desc = is_float_type(ident.token)) {
                return std::make_shared<FloatType>(ident.loc, desc->bit_size, desc->endian, true);
            }

            auto base = std::make_shared<Ident>(ident.loc, std::move(ident.token));
            base->usage = IdentUsage::maybe_type;
            base->scope = state.current_scope();

            s.skip_space();
            std::shared_ptr<ast::MemberAccess> import_ref;

            // import type
            if (auto dot = s.consume_token(".")) {
                import_ref = parse_access(std::move(*dot), std::move(base));
                base = import_ref->member;
            }

            auto id = std::make_shared<IdentType>(ident.loc, std::move(base));
            id->import_ref = std::move(import_ref);
            if (!as_argument) {
                if (auto fmt = ast::as<ast::Format>(state.current_member())) {
                    fmt->depends.push_back(id);
                }
            }

            // generic type instantiation: `X[T, ...]`
            s.skip_space();
            if (auto lb = s.consume_token("[")) {
                auto generic = std::make_shared<GenericType>(id->loc, true);
                generic->base_type = std::move(id);
                for (;;) {
                    s.skip_white();
                    if (s.consume_token("]")) {
                        if (generic->type_arguments.empty()) {
                            if (state.error_tolerant) {
                                (void)state.errors.error(lb->loc, "empty type argument list");
                            }
                            else {
                                s.report_error(lb->loc, "empty type argument list");
                            }
                        }
                        break;
                    }
                    generic->type_arguments.push_back(parse_type(true));
                    s.skip_white();
                    if (s.expect_token("]")) {
                        continue;
                    }
                    s.must_consume_token(",", "to separate type arguments");
                }
                return generic;
            }

            return id;
        }

        /*
            <field type> ::= ":" <type> ("(" <expr> ")")?
        */
        // may returns expr if not field
        std::shared_ptr<Node> parse_field(const std::shared_ptr<Expr>& expr, bool as_parameter) {
            lexer::Token token;
            std::shared_ptr<Ident> ident;
            if (expr) {
                if (expr->node_type != NodeType::ident) {
                    return expr;
                }
                s.skip_space();
                auto tmp = s.consume_token(":");
                if (!tmp) {
                    return expr;
                }
                ident = cast_to<Ident>(expr);
                token = std::move(*tmp);
            }
            else {
                token = s.must_consume_token(":", "to specify field type");
            }

            auto field = std::make_shared<Field>(ident ? ident->loc : token.loc);
            field->colon_loc = token.loc;

            field->ident = std::move(ident);
            s.skip_space();

            field->field_type = parse_type(as_parameter);

            if (field->ident) {
                field->ident->expr_type = field->field_type;
                field->ident->base = field;
                field->ident->constant_level = ConstantLevel::variable;
                if (!as_parameter) {  // as parameter, duplication check is delayed until all parameters are parsed, because of this case: `fn foo(x :int, x :int)`
                    field->ident->usage = IdentUsage::define_field;
                    check_duplicated_def(field->ident.get());
                }
            }

            if (!as_parameter) {
                field->belong = state.current_member();
            }

            if (auto b = s.consume_token("(")) {
                s.skip_white();

                auto field_argument = std::make_shared<FieldArgument>(b->loc);

                if (!s.expect_token(")")) {
                    field_argument->raw_arguments = parse_expr();
                    collect_args(field_argument->raw_arguments, field_argument->collected_arguments);
                    s.skip_white();
                }

                auto e = s.must_consume_token(")", "to close field argument");
                field_argument->end_loc = e.loc;

                field->arguments = std::move(field_argument);
            }

            if (!as_parameter) {
                state.add_to_struct(field);
            }

            s.skip_space();
            s.consume_token(lexer::Tag::comment);  // enforce parser to recognize comment after field definition

            if (auto comment = s.get_comments()) {
                field->follow_comment = std::move(comment);
            }
            return field;
        }

        void set_enum_value(std::shared_ptr<EnumMember>& member, size_t& offset, ast::EnumMember*& prev_specified) {
            if (!prev_specified) {
                auto int_lit = std::make_shared<ast::IntLiteral>(member->loc, "0");
                member->value = int_lit;
                prev_specified = member.get();
            }
            else {
                // make (prev expr) + offset
                if (auto i_lit = ast::as<ast::IntLiteral>(prev_specified->value);
                    i_lit && i_lit->value == "0") {
                    member->value = std::make_shared<ast::IntLiteral>(member->loc, brgen::nums(offset));
                }
                else {
                    auto add = std::make_shared<ast::Binary>();
                    add->loc = member->loc;
                    add->op = ast::BinaryOp::add;
                    add->left = prev_specified->value;
                    add->right = std::make_shared<ast::IntLiteral>(member->loc, brgen::nums(offset));
                    member->value = add;
                }
            }
        }

        std::shared_ptr<EnumMember> parse_enum_member(const std::shared_ptr<ast::Enum>& enum_, size_t& offset, ast::EnumMember*& prev_specified) {
            auto ident = parse_ident("enum member ident expected");
            ident->usage = IdentUsage::define_enum_member;
            ident->expr_type = enum_->enum_type;
            ident->constant_level = ConstantLevel::constant;
            check_duplicated_def(ident.get());
            auto member = std::make_shared<EnumMember>(ident->loc);
            member->ident = ident;
            member->belong = enum_;
            ident->base = member;
            s.skip_space();
            if (s.consume_token("=")) {
                s.skip_white();
                member->raw_expr = parse_expr();
                std::vector<std::shared_ptr<ast::Expr>> commas;
                collect_args(member->raw_expr, commas);
                if (commas.size() > 2) {
                    s.report_error(member->raw_expr->loc, "enum member value must be 1 or 2 elements but got ", nums(commas.size()));
                }
                for (auto& expr : commas) {
                    if (ast::as<ast::StrLiteral>(expr)) {
                        if (member->str_literal) {
                            s.report_error(expr->loc, "enum member str literal already specified");
                        }
                        member->str_literal = cast_to<ast::StrLiteral>(expr);
                    }
                    else {
                        if (member->value) {
                            s.report_error(expr->loc, "enum member value already specified");
                        }
                        member->value = expr;
                        offset = 0;
                        prev_specified = member.get();
                    }
                }
                if (!member->value) {
                    set_enum_value(member, offset, prev_specified);
                }
            }
            else {
                set_enum_value(member, offset, prev_specified);
            }
            member->comment = s.get_comments();
            enum_->members.push_back(member);
            s.skip_line();
            offset++;
            return member;
        }

        void parse_enum_base_type(std::shared_ptr<ast::Enum>& enum_, lexer::Token& base) {
            s.skip_white();
            enum_->base_type = parse_type(false);
            enum_->enum_type->bit_size = enum_->base_type->bit_size;
            s.skip_space_comment();
            s.must_consume_token(lexer::Tag::line, "to separate enum base type");
            s.skip_line();
            auto indent = s.must_consume_token(lexer::Tag::indent, "to start enum member block");
            if (indent.token.size() != base.token.size()) {
                s.report_error(indent.loc, "indent size must be same as enum base");
            }
        }

        /*
            <enum> ::= "enum" <ident> ":\r\n" (":"<type>)? <enum member>+
            <enum member> ::= <indent> <ident> ("=" <expr>)?
         */
        std::shared_ptr<Enum> parse_enum(lexer::Token&& token) {
            // set enum type
            auto enum_ = std::make_shared<Enum>(token.loc);
            s.skip_white();
            enum_->ident = parse_ident("enum name expected");
            enum_->ident->usage = IdentUsage::define_enum;
            enum_->ident->base = enum_;
            check_duplicated_def(enum_->ident.get());
            enum_->enum_type = std::make_shared<EnumType>(enum_->loc);
            enum_->enum_type->base = enum_;
            must_consume_indent_sign("to start enum member block");  // :<CR><LF>

            auto base = s.must_consume_token(lexer::Tag::indent, "to start enum member block");
            auto m_scope = state.enter_member(enum_);
            auto s_scope = state.new_indent(s, base.token.size(), enum_->scope, enum_);
            if (auto tok = s.consume_token(":")) {
                parse_enum_base_type(enum_, base);
            }

            ast::EnumMember* prev_specified = nullptr;
            size_t offset = 0;
            parse_enum_member(enum_, offset, prev_specified);
            while (auto indent = s.peek_token(lexer::Tag::indent)) {
                if (indent->token.size() != base.token.size()) {
                    break;
                }
                s.must_consume_token(lexer::Tag::indent, "to continue enum member block");
                parse_enum_member(enum_, offset, prev_specified);
            }
            state.add_to_struct(enum_);
            return enum_;
        }

        /*
            <format> ::= "format" <ident> <indent block>
        */
        std::shared_ptr<Format> parse_format(lexer::Token&& token, bool allow_anonymous) {
            auto fmt = std::make_shared<Format>(token.loc);
            s.skip_white();
            auto ident_parse = [&] {
                fmt->ident = parse_ident("format name expected");
                fmt->ident->usage = IdentUsage::define_format;
                fmt->ident->base = fmt;
                check_duplicated_def(fmt->ident.get());
            };
            if (allow_anonymous) {
                if (!s.peek_token(":")) {
                    ident_parse();
                }
            }
            else {
                ident_parse();
            }
            // optional generic type parameter list: `format Foo[T, U]:`
            std::vector<std::shared_ptr<Ident>> type_param_idents;
            s.skip_space();
            if (s.consume_token("[")) {
                for (;;) {
                    s.skip_white();
                    if (auto t = s.consume_token("]")) {
                        break;
                    }
                    auto name = parse_ident_no_scope("type parameter name expected");
                    name->usage = IdentUsage::define_type_parameter;
                    auto tp = std::make_shared<TypeParameter>(name->loc);
                    tp->ident = name;
                    tp->belong = fmt;
                    name->base = tp;
                    type_param_idents.push_back(name);
                    fmt->type_parameters.push_back(std::move(tp));
                    s.skip_white();
                    if (s.expect_token("]")) {
                        continue;
                    }
                    s.must_consume_token(",", "to separate type parameters");
                }
                s.skip_space();
            }
            {
                auto m_scope = state.enter_member(fmt);
                fmt->body = parse_indent_block(fmt, "to start `format` body", &type_param_idents);
            }
            // because fmt->ident->expr_type = fmt->body->struct_type
            // makes circular reference, so not use it
            state.add_to_struct(fmt);

            // fetch encode_fn and decode_fn
            auto enc = fmt->body->struct_type->lookup("encode");
            if (auto fn = as<Function>(enc)) {
                fmt->encode_fn = cast_to<Function>(enc);
            }
            auto dec = fmt->body->struct_type->lookup("decode");
            if (auto fn = as<Function>(dec)) {
                fmt->decode_fn = cast_to<Function>(dec);
            }
            // lookup cast fn
            fmt->body->struct_type->lookup([&](std::shared_ptr<Member>& m) {
                if (auto fn = ast::as<ast::Function>(m); fn && fn->parameters.size() == 0) {
                    if (auto i_ty = ast::is_int_type(fn->ident->ident); i_ty) {
                        auto ok_ty = ast::as<ast::IntType>(fn->return_type);
                        if (ok_ty && ok_ty->is_signed == i_ty->is_signed && ok_ty->bit_size == i_ty->bit_size) {
                            fn->is_cast = true;
                            fn->ident->usage = IdentUsage::define_cast_fn;
                            fmt->cast_fns.push_back(ast::cast_to<ast::Function>(m));
                        }
                    }
                    if (auto f_ty = ast::is_float_type(fn->ident->ident); f_ty) {
                        auto ok_ty = ast::as<ast::FloatType>(fn->return_type);
                        if (ok_ty && ok_ty->bit_size == f_ty->bit_size) {
                            fn->is_cast = true;
                            fn->ident->usage = IdentUsage::define_cast_fn;
                            fmt->cast_fns.push_back(ast::cast_to<ast::Function>(m));
                        }
                    }
                    if (fn->ident->ident == "bool") {
                        auto ok_ty = ast::as<ast::BoolType>(fn->return_type);
                        if (ok_ty) {
                            fn->is_cast = true;
                            fn->ident->usage = IdentUsage::define_cast_fn;
                            fmt->cast_fns.push_back(ast::cast_to<ast::Function>(m));
                        }
                    }
                }
                return false;
            });

            return fmt;
        }

        /*
            <state> ::= "state" <ident> <indent block>
        */
        std::shared_ptr<State> parse_state(lexer::Token&& token) {
            auto state_ = std::make_shared<State>(token.loc);
            s.skip_white();

            state_->ident = parse_ident("state name expected");
            state_->ident->usage = IdentUsage::define_state;
            state_->ident->base = state_;
            check_duplicated_def(state_->ident.get());
            {
                auto m_scope = state.enter_member(state_);
                state_->body = parse_indent_block(state_, "to start `state` body");
            }
            // `state_->ident->expr_type = state_->body->struct_type`
            // makes circular reference, so not use it
            state.add_to_struct(state_);

            return state_;
        }

        /*
            <fn> ::= "fn" <ident> "(" (<ident> : <type> ("," <ident > <type>)*)? ")" ("->" <type>)? <indent block>
        */
        std::shared_ptr<Function> parse_fn(lexer::Token&& token) {
            auto fn = std::make_shared<Function>(token.loc);
            s.skip_white();
            fn->ident = parse_ident("function name expected");
            fn->ident->usage = IdentUsage::define_fn;
            fn->ident->base = fn;
            check_duplicated_def(fn->ident.get());
            fn->ident->constant_level = ConstantLevel::constant;
            fn->belong = state.current_member();
            fn->func_type = std::make_shared<FunctionType>(fn->loc);
            fn->ident->expr_type = fn->func_type;
            s.skip_white();
            lexer::Loc end_loc;
            std::vector<std::shared_ptr<Ident>> ident_param;
            auto b = s.must_consume_token("(", "to open function parameter list");
            for (;;) {
                s.skip_white();
                if (auto t = s.consume_token(")")) {
                    end_loc = t->loc;
                    break;
                }
                std::shared_ptr<Ident> ident;
                if (!s.expect_token(":")) {
                    ident = parse_ident_no_scope("to specify function parameter name");
                    ident->usage = IdentUsage::define_arg;
                    // ident->scope = state.current_scope();
                    ident_param.push_back(ident);
                    s.skip_white();
                }
                if (!s.expect_token(":")) {
                    s.must_consume_token(":", "to separate function parameter name and type");
                }

                auto f = parse_field(std::move(ident), true);
                auto field = cast_to<Field>(f);
                field->belong = fn;
                fn->parameters.push_back(field);
                fn->func_type->parameters.push_back(field->field_type);
                if (s.expect_token(")") || s.consume_token(",")) {
                    continue;
                }
                // this must fail
                s.must_consume_token(",", "to separate function parameters. maybe you forget `)` to close function parameter list");
            }
            s.skip_white();
            if (auto r = s.consume_token("->")) {
                s.skip_white();
                fn->return_type = parse_type(false);
            }
            else {
                fn->return_type = std::make_shared<VoidType>(end_loc);
            }

            fn->func_type->return_type = fn->return_type;

            state.add_to_struct(fn);

            {
                auto m_scope = state.enter_member(fn);
                // auto typ = state.enter_struct(fn->struct_type);
                fn->body = parse_indent_block(fn, "to start `fn` body", &ident_param);
            }

            return fn;
        }

        std::shared_ptr<Loop> lookup_loop_scope() {
            auto scope = state.current_scope();
            for (auto s = scope; s; s = s->prev.lock()) {
                if (auto loop = s->owner.lock(); ast::as<ast::Loop>(loop)) {
                    return ast::cast_to<ast::Loop>(loop);
                }
            }
            return nullptr;
        }

        // `test` is not a keyword: it starts a test only when a string literal follows
        // (`test :u8` is a field). Consumes nothing otherwise.
        // src/core/nast finds tests by the same rule.
        std::optional<lexer::Token> consume_test_head() {
            auto token = s.consume_token("test");
            if (!token) {
                return std::nullopt;
            }
            s.set_regex_mode(false);  // after an identifier, as in parse_post
            size_t consumed = 1;
            while (s.consume_token(lexer::Tag::space)) {
                consumed++;
            }
            if (s.expect_token(lexer::Tag::str_literal)) {
                return token;
            }
            for (; consumed > 0; consumed--) {
                s.backward();
            }
            s.set_regex_mode(true);
            return std::nullopt;
        }

        // Reads to the end of the body as tokens, without building expressions.
        // A line belongs to the body while it is indented at least as deep as the first one,
        // or while a bracket is open.
        lexer::Loc skip_test_body() {
            auto base = s.must_consume_token(lexer::Tag::indent, "indent expected after ':'");
            auto body = base.loc;
            std::vector<lexer::Token> open;
            while (!s.eos()) {
                if (s.consume_token(lexer::Tag::line)) {
                    s.set_regex_mode(true);
                    s.skip_line();
                    auto indent = s.peek_token(lexer::Tag::indent);
                    if (open.empty() && (!indent || indent->token.size() < base.token.size())) {
                        break;
                    }
                    continue;
                }
                auto token = s.peek_token();
                s.consume();
                if (token.tag == lexer::Tag::space || token.tag == lexer::Tag::indent || token.tag == lexer::Tag::comment) {
                    continue;
                }
                switch (token.tag) {
                    case lexer::Tag::partial_str_literal:
                    case lexer::Tag::partial_char_literal:
                    case lexer::Tag::partial_regex_literal:
                    case lexer::Tag::partial_int_literal:
                    case lexer::Tag::unknown:
                        if (!state.error_tolerant) {
                            s.report_error(token.loc, "incomplete token `", token.token, "` in `test` body");
                        }
                        break;
                    default:
                        break;
                }
                body.pos.end = token.loc.pos.end;
                bool closes = token.tag == lexer::Tag::punct && (token.token == ")" || token.token == "]" || token.token == "}");
                if (token.tag == lexer::Tag::punct && (token.token == "(" || token.token == "[" || token.token == "{")) {
                    open.push_back(token);
                }
                else if (closes) {
                    if (open.empty()) {
                        s.report_error(token.loc, "unexpected `", token.token, "` in `test` body");
                    }
                    open.pop_back();
                }
                // `/` after a value is a division, and starts a regex literal anywhere else
                s.set_regex_mode(!closes && (token.tag == lexer::Tag::punct || token.tag == lexer::Tag::keyword));
            }
            if (!open.empty()) {
                s.report_error(open.back().loc, "unclosed `", open.back().token, "` in `test` body");
            }
            s.set_regex_mode(true);
            return body;
        }

        /*
            <test> ::= "test" <string literal> <indent block>
        */
        std::shared_ptr<Test> parse_test() {
            auto token = consume_test_head();
            if (!token) {
                return nullptr;
            }
            auto test = std::make_shared<Test>(token->loc);
            test->name = parse_str_literal(s.must_consume_token(lexer::Tag::str_literal, "test name expected"));
            s.set_regex_mode(true);
            must_consume_indent_sign("to start `test` body");
            test->body = skip_test_body();
            return test;
        }

        std::shared_ptr<Function> lookup_function_scope() {
            auto scope = state.current_scope();
            for (auto s = scope; s; s = s->prev.lock()) {
                if (auto fn = s->owner.lock(); ast::as<ast::Function>(fn)) {
                    return ast::cast_to<ast::Function>(fn);
                }
            }
            return nullptr;
        }

        /*
            <statement> ::= <for> | <if> | <format> | <fn> | <return> | <break> | <continue> | <expr or field>
            <expr or field> ::= <expr>? <field type>
        */
        std::shared_ptr<Node> parse_statement(bool* prev_skip_line = nullptr) {
            auto set_skip = [&] {
                if (prev_skip_line) {
                    *prev_skip_line = true;
                }
            };
            auto skip_last = [&] {
                s.skip_space_comment();

                if (!s.eos() && s.expect_token(lexer::Tag::line)) {
                    s.must_consume_token(lexer::Tag::line, must_success);
                    s.skip_line();
                    set_skip();
                }
                else if (auto prev = s.prev_token(); prev && prev->tag == lexer::Tag::line) {
                    // The statement's terminating newline was already consumed by a
                    // nested indent block (e.g. a field whose type is an inline
                    // `format:` that is the last member of its struct). We are now at
                    // the start of a fresh physical line, so the logical line is
                    // complete. Without marking it skipped, parse_a_line would treat
                    // the following column-0 definition (which has no `indent` token)
                    // as a continuation of this line and misparse it as a nested
                    // member. See example/thrift_compact_protocol.bgn.
                    set_skip();
                }
            };

            if (auto loop = s.consume_token("for")) {
                set_skip();
                return parse_for(std::move(*loop));
            }

            if (auto format = s.consume_token("format")) {
                set_skip();
                return parse_format(std::move(*format), false);
            }

            if (auto state_ = s.consume_token("state")) {
                set_skip();
                return parse_state(std::move(*state_));
            }

            if (auto enum_ = s.consume_token("enum")) {
                set_skip();
                return parse_enum(std::move(*enum_));
            }

            if (auto fn = s.consume_token("fn")) {
                set_skip();
                return parse_fn(std::move(*fn));
            }

            if (auto ret = s.consume_token("return")) {
                auto ret_ = std::make_shared<Return>(ret->loc);
                s.skip_space();
                // a comment ends the statement as the end of the line does; skip_last reads both
                if (!s.eos() && !s.expect_token(lexer::Tag::line) && !s.expect_token(lexer::Tag::comment)) {
                    ret_->expr = parse_expr(prev_skip_line);
                }
                skip_last();
                ret_->related_function = lookup_function_scope();
                return ret_;
            }

            if (auto br = s.consume_token("break")) {
                skip_last();
                auto brk = std::make_shared<Break>(br->loc);
                brk->related_loop = lookup_loop_scope();
                return brk;
            }

            if (auto cont = s.consume_token("continue")) {
                skip_last();
                auto con = std::make_shared<Continue>(cont->loc);
                con->related_loop = lookup_loop_scope();
                return con;
            }

            std::shared_ptr<Node> node;
            if (s.expect_token(":")) {
                node = parse_field(nullptr, false);
            }
            else {
                auto expr = parse_expr(prev_skip_line);
                node = parse_field(expr, false);
            }

            skip_last();

            return node;
        }
    };

    std::shared_ptr<ast::Program> parse(Stream& stream, LocationError* err_or_warn, ParseOption option) {
        LocationError ignore;
        if (!err_or_warn) {
            err_or_warn = &ignore;
        }
        Parser p(stream, *err_or_warn);
        stream.set_collect_comments(option.collect_comments);
        p.state.error_tolerant = option.error_tolerant;
        return p.parse();
    }
}  // namespace brgen::ast
