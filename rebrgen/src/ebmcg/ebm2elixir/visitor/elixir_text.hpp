/*license*/
#pragma once
#include <algorithm>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

// The code of a function while it is made: a list of statements, each with the names that it binds,
// and the value at the end. The passes at the end of a body work on that list, not on the text.
// Nothing here knows the EBM.
namespace ebm2elixir::code {

    // The words that cannot be the name of a variable or of a function
    inline bool is_reserved_word(std::string_view name) {
        static const std::unordered_set<std::string_view> words = {
            "true", "false", "nil", "when", "and", "or", "not", "in", "fn", "do", "end", "catch", "rescue", "after", "else"};
        return words.contains(name);
    }

    // The name without the letters that Elixir does not take, written as `u1f385`: the name of a module
    // is ASCII. A variable, a field and an atom keep kana and kanji; of the other letters (an emoji is
    // none, and some scripts cannot be mixed) nothing is assumed.
    inline std::string elixir_letters(std::string_view name, bool ascii_only) {
        std::string result;
        for (size_t i = 0; i < name.size();) {
            const auto first = static_cast<unsigned char>(name[i]);
            const size_t size = first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
            std::uint32_t code = size == 1 ? first : first & (0xffu >> (size + 1));
            for (size_t k = 1; k < size && i + k < name.size(); k++) {
                code = code << 6 | (static_cast<unsigned char>(name[i + k]) & 0x3fu);
            }
            const auto in = [&](std::uint32_t from, std::uint32_t to) { return from <= code && code <= to; };
            const bool japanese = in(0x3041, 0x3096) || in(0x30a1, 0x30fa) || code == 0x30fc || in(0x4e00, 0x9fff);
            if (code < 0x80 || (japanese && !ascii_only)) {
                result += name.substr(i, size);
            }
            else {
                result += std::format("u{:x}", code);
            }
            i += size;
        }
        return result;
    }

    // A variable and a function start with a small letter: PayloadLength is payload_length, FIN is
    // fin and nextHeader stays as it is
    inline std::string elixir_variable(std::string_view written) {
        const auto name = elixir_letters(written, false);
        std::string result;
        const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
        const auto start = name.find_first_not_of('_');
        if (start == std::string::npos || !upper(name[start])) {
            result = name;
        }
        else {
            for (size_t i = 0; i < name.size(); i++) {
                const char c = name[i];
                if (!upper(c)) {
                    result += c;
                    continue;
                }
                const bool after_small = i > 0 && !upper(name[i - 1]) && name[i - 1] != '_';
                const bool before_small = i > 0 && upper(name[i - 1]) && i + 1 < name.size() && name[i + 1] >= 'a' && name[i + 1] <= 'z';
                if (after_small || before_small) {
                    result += '_';
                }
                result += char(c - 'A' + 'a');
            }
        }
        if (is_reserved_word(result)) {
            result += "_";
        }
        return result;
    }

    // The name of a module starts with a capital letter
    inline std::string elixir_module(std::string_view written) {
        const auto letters = elixir_letters(written, true);
        const std::string_view name = letters;
        const auto start = name.find_first_not_of('_');
        std::string result(start == std::string_view::npos ? "" : name.substr(start));
        if (result.empty() || (result[0] >= '0' && result[0] <= '9')) {
            return "M" + result;
        }
        if (result[0] >= 'a' && result[0] <= 'z') {
            result[0] = char(result[0] - 'a' + 'A');
        }
        return result;
    }

    // The bytes as a binary: a string if they are printable
    inline std::string elixir_string(std::string_view bytes) {
        const bool printable = std::ranges::all_of(bytes, [](unsigned char c) { return (c >= 0x20 && c < 0x7f) || c == '\n' || c == '\r' || c == '\t'; });
        std::string result;
        if (!printable) {
            for (unsigned char c : bytes) {
                result += std::format("{}{}", result.empty() ? "<<" : ", ", int(c));
            }
            return result + ">>";
        }
        result = "\"";
        for (char c : bytes) {
            switch (c) {
                case '\n':
                    result += "\\n";
                    break;
                case '\r':
                    result += "\\r";
                    break;
                case '\t':
                    result += "\\t";
                    break;
                case '"':
                case '\\':
                case '#':
                    result += '\\';
                    [[fallthrough]];
                default:
                    result += c;
            }
        }
        return result + "\"";
    }

    struct Chain;
    struct Rendered;

    struct Expr {
        std::string text;
        std::shared_ptr<Chain> chain;  // an `if`: the text is made at the end
        std::shared_ptr<Rendered> code;  // the code of the `if`, or the text if it has variables of its own

        Expr() = default;
        Expr(std::string text)
            : text(std::move(text)) {}
        Expr(const char* text)
            : text(text) {}
        Expr(std::shared_ptr<Chain> chain)
            : chain(std::move(chain)) {}
    };

    // A part of a binary: `value::spec`
    struct Segment {
        std::string value;
        std::string spec;
        std::uint64_t bytes = 0;
        // read: the path of an error (ADR 0074), as a string of Elixir. Nothing: a further part of what
        // the segment before it reads
        std::string path = "";
    };

    struct Stmt {
        enum class Kind {
            other,
            read,    // {values.., io} = the next bytes of io
            update,  // var = %{var | key: value, ..}
            write,   // io = [io, ..]
        };
        Kind kind = Kind::other;
        std::vector<std::string> defs;  // the names it binds, in the order of the tuple
        bool defs_are_names = false;    // an `if` whose bodies have these names as their value
        Expr rhs;
        std::string io;                                             // read and write
        std::vector<Segment> segments;                              // read
        std::string var;                                            // update
        std::vector<std::pair<std::string, std::string>> updates;   // update
        std::vector<std::variant<Segment, std::string>> pieces;     // write: a part of a binary, or an iodata
    };

    struct Body {
        std::vector<Stmt> stmts;
        std::optional<Expr> value;  // nothing: nobody takes the value
        // the value is the tuple of these variables: an `if` gives those that are needed after it
        std::optional<std::vector<std::string>> names;
    };

    // `if c1 do .. else if c2 do ..`
    struct Chain {
        std::vector<std::pair<std::string, Body>> cases;
        std::optional<Body> last;  // the else
    };

    // The code of a body or of an `if`; the cases, if it is an `if` and nothing else
    struct Rendered {
        std::string text;
        std::vector<std::pair<std::string, std::string>> cases;
        std::optional<std::string> last;
        std::set<std::string> uses;  // the variables from outside
    };

    inline bool is_name_char(char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
    }

    // Calls f(name, next) for the names in the code that can be variables: not `.name`, `name:` or `:name`, and nothing in a string
    inline void for_each_name(std::string_view text, auto&& f) {
        for (size_t i = 0; i < text.size();) {
            if (text[i] == '"') {
                // a string: the text of an error has the names of the .bgn (elixir_string leaves no `#{`)
                for (i++; i < text.size() && text[i] != '"'; i++) {
                    i += text[i] == '\\';
                }
                i++;
                continue;
            }
            if (!is_name_char(text[i])) {
                i++;
                continue;
            }
            const auto start = i;
            while (i < text.size() && is_name_char(text[i])) {
                i++;
            }
            const auto at = [&](std::ptrdiff_t pos) { return pos >= 0 && size_t(pos) < text.size() ? text[pos] : '\0'; };
            const auto p = std::ptrdiff_t(start);
            const bool field = at(p - 1) == '.' && at(p - 2) != '.';
            const bool atom = at(p - 1) == ':' && at(p - 2) != ':';
            const bool key = at(i) == ':' && at(i + 1) != ':';
            if (!field && !atom && !key) {
                f(text.substr(start, i - start), at(i));
            }
        }
    }

    inline bool mentions(std::string_view text, std::string_view name) {
        bool found = false;
        for_each_name(text, [&](std::string_view n, char) { found = found || n == name; });
        return found;
    }

    // The code only computes a value: it does not fail and changes nothing
    inline bool is_pure(std::string_view text) {
        static const std::set<std::string_view> functions = {
            "band", "bor", "bxor", "bsl", "bsr", "bnot", "shl", "shr", "signed", "f16", "f32", "f64", "from_int", "int", "init_arm", "new"};
        for (size_t i = 1; i < text.size(); i++) {
            if (text[i] != '(' || !is_name_char(text[i - 1])) {
                continue;
            }
            auto start = i;
            while (start > 0 && is_name_char(text[start - 1])) {
                start--;
            }
            if (!functions.contains(text.substr(start, i - start))) {
                return false;
            }
        }
        // a multiline value is a loop or a branch; `/` can divide by zero
        return text.find('\n') == std::string_view::npos && text.find(" / ") == std::string_view::npos && text.find("fn ") == std::string_view::npos;
    }

    // The code as an operand: in parentheses if an operator of it is not inside of some already
    inline std::string operand(std::string text) {
        int depth = 0;
        bool in_string = false;
        for (size_t i = 0; i < text.size(); i++) {
            const char c = text[i];
            if (in_string) {
                i += c == '\\';
                in_string = c != '"';
            }
            else if (c == '"') {
                in_string = true;
            }
            else if (c == '(' || c == '[' || c == '{' || c == '<') {
                depth += c != '<' || text.substr(i, 2) == "<<";
                i += c == '<' && text.substr(i, 2) == "<<";
            }
            else if (c == ')' || c == ']' || c == '}' || (c == '>' && text.substr(i, 2) == ">>")) {
                depth--;
                i += c == '>';
            }
            else if (c == ' ' && depth == 0) {
                return "(" + text + ")";
            }
        }
        return text.starts_with('-') ? "(" + text + ")" : text;
    }

    inline std::string indent(std::string_view text, size_t width = 2) {
        std::string result;
        const std::string space(width, ' ');
        while (!text.empty()) {
            const auto end = text.find('\n');
            const auto line = text.substr(0, end);
            if (!line.empty()) {
                result += space;
                result += line;
            }
            if (end == std::string_view::npos) {
                break;
            }
            result += '\n';
            text.remove_prefix(end + 1);
        }
        return result;
    }

    inline std::string join(const auto& items, std::string_view joint) {
        std::string result;
        for (auto& item : items) {
            if (!result.empty()) {
                result += joint;
            }
            result += item;
        }
        return result;
    }

    // One value is itself, more are a tuple
    inline std::string tuple(const std::vector<std::string>& values, std::string_view none = "") {
        if (values.empty()) {
            return std::string(none);
        }
        return values.size() == 1 ? values[0] : "{" + join(values, ", ") + "}";
    }

    inline Rendered render(Body body);

    inline Rendered render(Chain chain) {
        Rendered result;
        for (auto& [condition, body] : chain.cases) {
            for_each_name(condition, [&](std::string_view name, char) { result.uses.insert(std::string(name)); });
            auto code = render(std::move(body));
            result.uses.merge(code.uses);
            result.cases.emplace_back(std::move(condition), std::move(code.text));
        }
        if (chain.last) {
            auto last = render(std::move(*chain.last));
            result.uses.merge(last.uses);
            if (!last.cases.empty()) {
                // an `if` that is all of the else is one more case
                result.cases.insert(result.cases.end(), last.cases.begin(), last.cases.end());
                result.last = std::move(last.last);
            }
            else if (!last.text.empty()) {
                result.last = std::move(last.text);
            }
        }
        auto block = [](const std::string& code) {
            return indent(code.empty() ? ":ok" : code) + "\n";
        };
        if (result.cases.size() == 1) {
            result.text = "if " + result.cases[0].first + " do\n" + block(result.cases[0].second);
            if (result.last) {
                result.text += "else\n" + block(*result.last);
            }
            result.text += "end";
        }
        else {
            result.text = "cond do\n";
            for (auto& [condition, code] : result.cases) {
                result.text += "  " + condition + " ->\n" + indent(block(code)) + "\n";
            }
            result.text += "  true ->\n" + indent(block(result.last.value_or(""))) + "end";
        }
        return result;
    }

    inline std::string segment_text(const Segment& s) {
        const bool plain = std::ranges::all_of(s.value, is_name_char);
        return (plain ? s.value : "(" + s.value + ")") + "::" + s.spec;
    }

    inline std::string render_rhs(const Stmt& stmt) {
        switch (stmt.kind) {
            case Stmt::Kind::read: {
                std::vector<std::string> values, segments;
                std::vector<std::pair<std::string, std::uint64_t>> reads;
                for (auto& s : stmt.segments) {
                    values.push_back(s.value);
                    segments.push_back(segment_text(s));
                    if (!s.path.empty() || reads.empty()) {
                        reads.emplace_back(s.path.empty() ? "\"\"" : s.path, 0);
                    }
                    reads.back().second += s.bytes;
                }
                values.push_back(stmt.io);
                segments.push_back(stmt.io + "::binary");
                // more than one read: the runtime finds the one that the input ends in
                std::vector<std::string> parts;
                for (auto& [path, bytes] : reads) {
                    parts.push_back(std::format("{{{}, {}}}", path, bytes));
                }
                const auto ends = reads.size() == 1 ? std::format("{}, {}, {}", stmt.io, reads[0].second, reads[0].first) : std::format("{}, [{}]", stmt.io, join(parts, ", "));
                return std::format("case {0} do\n  <<{1}>> -> {2}\n  _ -> Runtime.input_ends({3})\nend", stmt.io, join(segments, ", "), tuple(values), ends);
            }
            case Stmt::Kind::update: {
                std::vector<std::string> updates;
                for (auto& [key, value] : stmt.updates) {
                    updates.push_back(key + ": " + value);
                }
                return std::format("%{{{} | {}}}", stmt.var, join(updates, ", "));
            }
            case Stmt::Kind::write: {
                std::vector<std::string> pieces{stmt.io}, segments;
                auto flush = [&] {
                    if (!segments.empty()) {
                        pieces.push_back("<<" + join(segments, ", ") + ">>");
                        segments.clear();
                    }
                };
                for (auto& piece : stmt.pieces) {
                    if (auto segment = std::get_if<Segment>(&piece)) {
                        segments.push_back(segment_text(*segment));
                        continue;
                    }
                    flush();
                    pieces.push_back(std::get<std::string>(piece));
                }
                flush();
                return "[" + join(pieces, ", ") + "]";
            }
            default:
                return stmt.rhs.text;
        }
    }

    // the statements after the one at `from`, up to the one at `to`, can be done before or after one
    // that binds `defs` and uses `used`
    inline bool independent(const std::vector<Stmt>& stmts, size_t from, size_t to, const std::set<std::string>& defs, const std::set<std::string>& used, bool must_be_pure) {
        for (size_t i = from + 1; i < to; i++) {
            const auto text = render_rhs(stmts[i]);
            if (must_be_pure && !is_pure(text)) {
                return false;
            }
            bool clash = false;
            for_each_name(text, [&](std::string_view name, char) { clash = clash || defs.contains(std::string(name)); });
            for (auto& def : stmts[i].defs) {
                clash = clash || defs.contains(def) || used.contains(def);
            }
            if (clash) {
                return false;
            }
        }
        return true;
    }

    inline std::set<std::string> names_in(const Stmt& stmt) {
        std::set<std::string> names;
        for_each_name(render_rhs(stmt), [&](std::string_view name, char) { names.insert(std::string(name)); });
        return names;
    }

    // Consecutive reads become one pattern, consecutive writes one binary, and consecutive changes
    // of a map one change
    inline void merge_statements(std::vector<Stmt>& stmts) {
        constexpr size_t reach = 64;  // how far to look back
        for (size_t i = 0; i < stmts.size(); i++) {
            const auto kind = stmts[i].kind;
            if (kind == Stmt::Kind::other) {
                continue;
            }
            for (size_t j = i; j > 0 && i - j < reach; j--) {
                auto& earlier = stmts[j - 1];
                if (earlier.kind != kind || earlier.io != stmts[i].io || earlier.var != stmts[i].var) {
                    continue;
                }
                auto& later = stmts[i];
                if (kind == Stmt::Kind::read) {
                    // the later one moves up
                    std::set<std::string> defs(later.defs.begin(), later.defs.end());
                    std::set<std::string> values;
                    for (auto& s : earlier.segments) {
                        values.insert(s.value);
                    }
                    const bool same_name = std::ranges::any_of(later.segments, [&](auto& s) { return values.contains(s.value); });
                    if (same_name || !independent(stmts, j - 1, i, defs, {}, true)) {
                        break;
                    }
                    earlier.segments.insert(earlier.segments.end(), later.segments.begin(), later.segments.end());
                    earlier.defs.insert(earlier.defs.end() - 1, later.defs.begin(), later.defs.end() - 1);
                    stmts.erase(stmts.begin() + i);
                }
                else {
                    // the earlier one moves down
                    auto used = names_in(earlier);
                    if (!independent(stmts, j - 1, i, {earlier.defs[0]}, used, false)) {
                        break;
                    }
                    if (kind == Stmt::Kind::update) {
                        const bool depends = std::ranges::any_of(later.updates, [&](auto& u) {
                            return mentions(u.second, later.var) ||
                                   std::ranges::any_of(earlier.updates, [&](auto& e) { return e.first == u.first; });
                        });
                        if (depends) {
                            break;
                        }
                        later.updates.insert(later.updates.begin(), earlier.updates.begin(), earlier.updates.end());
                    }
                    else {
                        later.pieces.insert(later.pieces.begin(), earlier.pieces.begin(), earlier.pieces.end());
                    }
                    stmts.erase(stmts.begin() + (j - 1));
                }
                i--;
                break;
            }
        }
    }

    // Leaves the variables out of the value of an `if` that are not needed after it
    inline void keep_names(Chain& chain, const std::vector<std::string>& kept) {
        auto keep = [&](Body& body) {
            if (body.names) {
                body.names = kept;
                body.value = kept.empty() ? std::nullopt : std::optional(Expr(tuple(kept)));
            }
        };
        for (auto& [_, body] : chain.cases) {
            keep(body);
        }
        if (chain.last) {
            keep(*chain.last);
        }
    }

    // A name that nobody reads after it is `_` (if rename), and a statement that only makes such
    // names is left out. The code of the `if`s is made here, when it is known what is read after them.
    inline std::set<std::string> remove_unused(Body& body, bool rename) {
        std::set<std::string> live;
        auto make_text = [](Expr& expr) {
            if (expr.chain && !expr.code) {
                expr.code = std::make_shared<Rendered>(render(std::move(*expr.chain)));
                expr.text = expr.code->text;
            }
        };
        auto use = [&](const Expr& expr, std::string_view text) {
            if (expr.code) {
                live.insert(expr.code->uses.begin(), expr.code->uses.end());
                return;
            }
            for_each_name(text, [&](std::string_view name, char) { live.insert(std::string(name)); });
        };
        if (body.value) {
            make_text(*body.value);
            use(*body.value, body.value->text);
        }
        for (size_t i = body.stmts.size(); i > 0; i--) {
            auto& stmt = body.stmts[i - 1];
            const auto is_live = [&](const std::string& def) { return live.contains(def); };
            if (stmt.rhs.chain && !stmt.rhs.code) {
                if (stmt.defs_are_names && !std::ranges::all_of(stmt.defs, is_live)) {
                    std::erase_if(stmt.defs, [&](auto& def) { return !is_live(def); });
                    keep_names(*stmt.rhs.chain, stmt.defs);
                }
                make_text(stmt.rhs);
            }
            const auto rhs = render_rhs(stmt);
            if (std::ranges::none_of(stmt.defs, is_live) && is_pure(rhs)) {
                body.stmts.erase(body.stmts.begin() + (i - 1));
                continue;
            }
            if (rename) {
                // the pattern of a read binds other names than the ones in the case of it
                for (auto& def : stmt.defs) {
                    if (!is_live(def)) {
                        def = "_";
                    }
                }
            }
            for (auto& def : stmt.defs) {
                live.erase(def);
            }
            if (stmt.kind == Stmt::Kind::read) {
                live.insert(stmt.io);
                for (auto& segment : stmt.segments) {
                    use({}, segment.spec);
                }
                continue;
            }
            use(stmt.rhs, rhs);
        }
        return live;
    }

    // The text of a body, and the cases of the `if` that it is, if it is nothing else
    inline Rendered render(Body body) {
        remove_unused(body, false);
        merge_statements(body.stmts);
        const auto uses = remove_unused(body, true);
        // `x = v` and then `x` as the value is v
        if (body.value && !body.stmts.empty()) {
            auto& last = body.stmts.back();
            if (!last.defs.empty() && last.kind != Stmt::Kind::read && tuple(last.defs) == body.value->text) {
                auto rhs = last.rhs;
                rhs.text = render_rhs(last);
                body.value = std::move(rhs);
                body.stmts.pop_back();
            }
        }
        if (body.stmts.empty() && body.value) {
            return body.value->code ? *body.value->code : Rendered{.text = body.value->text, .uses = uses};
        }
        if (body.stmts.size() == 1 && !body.value && body.stmts[0].defs.empty()) {
            auto& only = body.stmts[0];
            return only.rhs.code ? *only.rhs.code : Rendered{.text = render_rhs(only), .uses = uses};
        }
        std::string text;
        for (auto& stmt : body.stmts) {
            auto rhs = render_rhs(stmt);
            if (stmt.defs.empty()) {
                text += rhs + "\n";
                continue;
            }
            const bool block = rhs.find('\n') != std::string::npos && !rhs.starts_with("Runtime.");
            text += tuple(stmt.defs) + (block ? " =\n" + indent(rhs) + "\n" : " = " + rhs + "\n");
        }
        if (body.value) {
            text += body.value->text;
        }
        else if (!text.empty()) {
            text.pop_back();
        }
        return {.text = std::move(text), .uses = uses};
    }

    // Code around the code of a body: it needs `needs` and what the body needs, without the names
    // in `bound`, which it gives to the body
    inline Expr around(std::string before, Rendered body, std::string after, const std::vector<std::string>& bound, const std::vector<std::string>& needs, size_t width = 2) {
        for (auto& name : bound) {
            body.uses.erase(name);
        }
        body.uses.insert(needs.begin(), needs.end());
        Expr result(before + indent(body.text.empty() ? ":ok" : body.text, width) + after);
        result.code = std::make_shared<Rendered>(Rendered{.text = result.text, .uses = std::move(body.uses)});
        return result;
    }

    // Names that the code after does not use are `_` in a pattern
    inline std::string pattern(const std::vector<std::string>& names, const Rendered& after) {
        std::vector<std::string> result;
        for (auto& name : names) {
            result.push_back(after.uses.contains(name) ? name : "_");
        }
        return tuple(result, "_");
    }

    // What `{:next, names}` or `{:done, value}` in the variable `step` leads to
    inline Expr after_step(const std::string& step, const std::vector<std::string>& names, Body rest) {
        auto code = render(std::move(rest));
        auto before = std::format("case {} do\n  {{:next, {}}} ->\n", step, pattern(names, code));
        return around(std::move(before), std::move(code), "\n\n  {:done, value} ->\n    value\nend", names, {step}, 4);
    }

    inline Expr make_if(std::string condition, Body then, std::optional<Body> last) {
        auto chain = std::make_shared<Chain>();
        chain->cases.emplace_back(std::move(condition), std::move(then));
        chain->last = std::move(last);
        return Expr(std::move(chain));
    }

}  // namespace ebm2elixir::code
