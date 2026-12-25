/*license*/
// 言語内テスト (`test "名前":`) を、test を知らない経路 (src2json / ebmgen / unictest) でも
// 流せる形へ直す。docs/in_language_testing.md の「全言語で流す」。
//
//   nast_wrap_tests --out-dir <dir> <file.bgn>...
//
// 検査 1 つを format 1 つにする:
//
//   test "2 bytes":                        format WrappedL23:
//       v := VarInt.decode("\x7b\xbd")         wrapped :VarInt
//       v.value == 15293                       u64(wrapped.value) == 15293
//                                              rest :[..]u8
//                                              rest.length == 0
//
// 入力は decode に渡した byte 列。is_error(x) は、検査の行を除いた形と failure_case: true になる。
//
// 書き出すもの (dir の下):
//   <stem>.bgn      元の file から test を除き、包んだ format を足したもの
//   <stem>/*.dat    入力の byte 列
//   inputs.json     unictest の inputs (全 file ぶん)
//   wrapped.json    検査ごとの結果 (包めた / 包めない理由 / 足した cast)
//
// 包めない検査は数と理由を stderr に出す。黙って減らさない。
#include "../node/console.h"
#include "../node/build.h"
#include "../node/access.h"
#include "../node/traverse.h"
#include "../parse/unparse.h"
#include "../bind/pipeline.h"

#include <core/common/file.h>
#include <json/stringer.h>
#include <fnet/util/base64.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace brgen::nast;
using brgen::nast::print_line;
namespace fs = std::filesystem;

namespace {

    struct Input {
        std::string name, binary, format_name, source;
        bool failure_case = false;
        void as_json(auto&& s) const {
            auto o = s.object();
            o("name", name);
            o("binary", binary);
            o("format_name", format_name);
            o("source", source);
            o("failure_case", failure_case);
            o("hex", false);
        }
    };

    struct Check {
        std::string file, test, text, input, reason;
        std::uint64_t line = 0;
        std::vector<std::string> casts;
        void as_json(auto&& s) const {
            auto o = s.object();
            o("file", file);
            o("line", line);
            o("test", test);
            o("check", text);
            o("input", input);  // 包めなければ空
            o("reason", reason);
            o("casts", casts);
        }
    };

    std::string flat(std::string s) {
        std::replace(s.begin(), s.end(), '\n', ' ');
        return s;
    }

    struct Wrapper {
        Arena& a;
        SideTables& tables;
        Node<Test> test;
        std::string reason;  // 最初に見つかった、包めない理由
        std::vector<std::string> casts;
        std::map<std::uint32_t, Node<Expr>> done;  // 書き換えた式 (同じ local を 2 回使う時)

        void refuse(std::string why) {
            if (reason.empty()) {
                reason = std::move(why);
            }
        }

        // test の中の local の値。それ以外の参照なら空。
        Node<Expr> local_value(Node<Expr> e) {
            auto ref = strip_paren(a, e).as_any<Reference>();
            auto* res = ref ? tables.table<Resolution>().get(ref.ref(a)->name) : nullptr;
            auto def = res ? res->target.as_any<VariableDefinition>() : Node<VariableDefinition>{};
            if (!def) {
                return nullref;
            }
            for (auto& s : test.ref(a)->body.ref(a)->statements) {
                if (s == def) {
                    return def.ref(a)->value;
                }
            }
            return nullref;
        }

        // 失敗しうる値の元の K.decode(..)。
        Node<Call> decode_of(Node<Expr> e) {
            while (auto v = local_value(e)) {
                e = v;
            }
            return strip_paren(a, e).as_any<Call>();
        }

        bool fallible(Node<Expr> e) {
            return e && e.ref(a)->type.as_any<FallibleType>();
        }

        // 式が使う decode。local の先も見る。
        void collect(Node<Expr> e, std::vector<Node<Call>>& decodes, bool& has_is_error) {
            visit_all(a, e, [&](NodeAny n) {
                auto x = n.as_any<Expr>();
                if (n.as_any<IsError>()) {
                    has_is_error = true;
                }
                if (fallible(x)) {
                    auto call = decode_of(x);
                    if (!call) {
                        refuse("cannot find the decode of a value");
                    }
                    else if (std::find(decodes.begin(), decodes.end(), call) == decodes.end()) {
                        decodes.push_back(call);
                    }
                    return false;
                }
                if (auto v = x ? local_value(x) : Node<Expr>{}) {
                    collect(v, decodes, has_is_error);
                    return false;
                }
                return true;
            });
        }

        std::optional<std::string> bytes_of(Node<Expr> e) {
            while (auto v = local_value(e)) {
                e = v;
            }
            e = strip_paren(a, e);
            auto lit = e.as_any<StrLiteral>();
            auto* v = tables.table<ConstantValue>().get(e);
            std::string out;
            if (lit ? futils::base64::decode(lit.ref(a)->binary_value, out)
                    : v && v->kind == EvalKind::string && futils::base64::decode(v->string, out)) {
                return out;
            }
            return std::nullopt;
        }

        // 値の型になりうる整数。分岐を跨ぐ field は腕ごと (入れ子の分岐も)。整数でない物があれば空。
        std::vector<Node<IntType>> int_cases(Node<Type> t) {
            t = strip_wrappers(a, t);
            if (auto it = t.as_any<IntType>()) {
                return {it};
            }
            auto u = t.as_any<UnionType>();
            std::vector<Node<IntType>> out;
            if (!u) {
                return out;
            }
            for (auto& c : u.ref(a)->candidates) {
                if (auto f = c.ref(a)->field) {
                    auto cases = int_cases(f.ref(a)->type);
                    if (cases.empty()) {
                        return {};
                    }
                    out.insert(out.end(), cases.begin(), cases.end());
                }
            }
            return out;
        }

        // どの値も to にそのまま入るか。
        bool fits(const std::vector<Node<IntType>>& cases, std::size_t bits, bool is_signed) {
            return std::ranges::all_of(cases, [&](Node<IntType> c) {
                auto d = c.ref(a);
                return d->is_signed == is_signed ? d->bit_size <= bits : is_signed && d->bit_size < bits;
            });
        }

        // e に足す cast。元の parser は、幅の違う腕を持つ field と整数の比較と、幅の違う引数を断る。
        // 値がそのまま保たれる型にだけ変換し、無ければ断る。要らなければ空。
        Node<Type> cast_for(Node<Expr> e, Node<Expr> parent) {
            auto cases = int_cases(e.ref(a)->type);
            if (cases.empty() || parent.as_any<Available>()) {
                return nullref;
            }
            auto same = [&](std::size_t bits, bool is_signed) {
                return std::ranges::all_of(cases, [&](Node<IntType> c) { return c.ref(a)->bit_size == bits && c.ref(a)->is_signed == is_signed; });
            };
            Builder b{a, e.ref(a).loc()};
            if (auto it = arg_types.find(e.id()); it != arg_types.end()) {
                auto to = strip_wrappers(a, it->second).as_any<IntType>();
                if (!to || same(to.ref(a)->bit_size, to.ref(a)->is_signed)) {
                    return nullref;
                }
                if (!fits(cases, to.ref(a)->bit_size, to.ref(a)->is_signed)) {
                    refuse("an argument does not always fit in the type of the parameter");
                }
                return b.int_type(to.ref(a)->bit_size, to.ref(a)->is_signed);
            }
            if (same(cases[0].ref(a)->bit_size, cases[0].ref(a)->is_signed)) {
                return nullref;
            }
            bool is_signed = !fits(cases, 64, false);
            if (is_signed && !fits(cases, 64, true)) {
                refuse("no 64 bit integer type holds every case of the field");
            }
            // cast は計算の幅を変える。比較と、明示の変換の中なら値は変わらない。
            auto bin = parent.as_any<Binary>();
            auto call = parent.as_any<Call>();
            bool conversion = parent.as_any<Cast>() || (call && strip_paren(a, call.ref(a)->callee).as_any<TypeLiteral>());
            if (parent && !conversion && !(bin && is_compare_op(bin.ref(a)->op))) {
                refuse("the field has cases of different widths and is used in a calculation, so a cast would change its width");
            }
            return b.int_type(64, is_signed);
        }

        std::map<std::uint32_t, Node<Type>> arg_types;  // fn の引数の式から、仮引数の型

        void note_args(Node<Call> call) {
            auto ref = strip_paren(a, call.ref(a)->callee).as_any<Reference>();
            auto* res = ref ? tables.table<Resolution>().get(ref.ref(a)->name) : nullptr;
            auto fn = res ? res->target.as_any<Function>() : Node<Function>{};
            auto args = call.ref(a)->arguments.ref(a);
            if (!fn || !args) {
                return;
            }
            auto& params = fn.ref(a)->parameters;
            for (std::size_t i = 0; i < params.size() && i < args->arguments.size(); i++) {
                if (auto v = args->arguments[i].ref(a)->value; v && !const_int(a, tables, v)) {
                    arg_types[v.id()] = params[i].ref(a)->type;
                }
            }
        }

        // parent の中にある e を書き換えて返す。
        Node<Expr> rewrite(Node<Expr> e, Node<Expr> parent) {
            if (!e) {
                return e;
            }
            Builder b{a, e.ref(a).loc()};
            if (fallible(e)) {
                return b.ref("wrapped");
            }
            if (auto it = done.find(e.id()); it != done.end()) {
                return it->second;
            }
            if (auto v = local_value(e)) {
                if (auto it = arg_types.find(e.id()); it != arg_types.end()) {
                    arg_types[v.id()] = it->second;
                }
                return done[e.id()] = b.paren(rewrite(v, parent));
            }
            if (auto call = e.as_any<Call>()) {
                note_args(call);
            }
            auto cast = e.as_any<MemberAccess>() || arg_types.contains(e.id()) ? cast_for(e, parent) : Node<Type>{};
            descend(e, e.as_any<Paren>() ? parent : e);  // 括弧は親を変えない (`(v.x) + 1`)
            if (!cast) {
                return done[e.id()] = e;
            }
            casts.push_back(std::format("{} -> {}", flat(unparse_node(a, e)), flat(unparse_node(a, cast))));
            auto out = b.cast(cast, e);
            done[out.id()] = out;  // 同じ引数を 2 か所から持つ木 (Cast) で、もう 1 回包まない
            return done[e.id()] = out;
        }

        std::set<std::uint32_t> descended;

        void descend(NodeAny n, Node<Expr> parent) {
            if (!descended.insert(n.id()).second) {
                return;
            }
            auto* h = a.header_at(n.id());
            auto index = h->data_index;
            visit_node_type(h->type, [&](auto tag) {
                using U = typename decltype(tag)::type;
                // 書き換えの途中でノードが増えて置き場所が動きうるので、子は先に写す。
                std::vector<NodeAny> from;
                auto children = [&](auto&& fn) {
                    a.template data_at<U>(index)->for_each_field([&](const char* name, auto& v, bool weak) {
                        each(v, weak || std::string_view(name) == "type", fn);
                    });
                };
                children([&](auto& slot) { from.push_back(slot); });
                std::vector<NodeAny> to;
                for (auto& x : from) {
                    if (auto e = x.template as_any<Expr>()) {
                        to.push_back(rewrite(e, parent));
                        continue;
                    }
                    if (x) {
                        descend(x, parent);  // Arguments など、式を抱える物
                    }
                    to.push_back(x);
                }
                std::size_t i = 0;
                children([&](auto& slot) {
                    using S = typename node_of<std::decay_t<decltype(slot)>>::type;
                    auto x = to[i];
                    if (x == from[i++]) {
                        return;
                    }
                    if (auto y = x.template as_any<S>()) {
                        slot = y;
                    }
                    else {
                        refuse("a value cannot be replaced here");
                    }
                });
            });
        }

        static void each(auto& v, bool skip, auto&& fn) {
            using M = std::decay_t<decltype(v)>;
            if (skip) {
                return;
            }
            if constexpr (node_of<M>::is_node) {
                fn(v);
            }
            else if constexpr (vector_of<M>::is_vector) {
                for (auto& x : v) {
                    fn(x);
                }
            }
        }
    };

    struct FileJob {
        fs::path out_dir;
        std::vector<Input> inputs;
        std::vector<Check> checks;

        bool write(const fs::path& p, std::string_view data) {
            std::ofstream f(p, std::ios::binary);
            f.write(data.data(), std::streamsize(data.size()));
            f.close();
            if (!f) {
                print_line(stderr, "nast_wrap_tests: cannot write {}", p.generic_string());
                return false;
            }
            return true;
        }

        bool run(const std::string& path) {
            Program program;
            auto loaded = program.files.add_file(path);
            if (!loaded) {
                print_line(stderr, "nast_wrap_tests: cannot open {}", path);
                return false;
            }
            auto result = analyze_loaded(program, *loaded);
            if (result != AnalyzeResult::ok || program.stats.check_errors) {
                for (auto& e : program.err.locations) {
                    if (!e.warn) {
                        print_line(stderr, "nast_wrap_tests: {}:{}: {}", path, e.loc.line, e.msg);
                    }
                }
                return false;
            }
            auto& a = program.arena;
            auto stem = fs::path(path).stem().string();
            if (fs::exists(out_dir / (stem + ".bgn"))) {
                print_line(stderr, "nast_wrap_tests: {}: another input has the same file name", path);
                return false;
            }
            fs::create_directories(out_dir / stem);
            std::ifstream f(path, std::ios::binary);
            std::stringstream ss;
            ss << f.rdbuf();
            const auto src = ss.str();
            auto source = fs::absolute(out_dir / (stem + ".bgn")).generic_string();

            // test を除いた元の綴り。
            std::string body;
            std::size_t kept_to = 0;
            auto line_start = [&](std::size_t p) {
                auto n = p == 0 ? std::string::npos : src.rfind('\n', p - 1);
                return n == std::string::npos ? std::size_t(0) : n + 1;
            };
            auto& stmts = program.root.ref(a)->statements;
            std::vector<Node<Statement>> list(stmts.begin(), stmts.end());
            for (std::size_t i = 0; i < list.size(); i++) {
                if (!list[i].as_any<Test>()) {
                    continue;
                }
                body += src.substr(kept_to, line_start(list[i].ref(a).loc().pos.begin) - kept_to);
                kept_to = i + 1 < list.size() ? line_start(list[i + 1].ref(a).loc().pos.begin) : src.size();
            }
            body += src.substr(kept_to);

            std::set<std::string> names;
            auto add = [&](Check& c, const std::string& format, const std::string& bytes, bool failure) {
                auto name = std::format("{}_L{}", stem, c.line);
                for (int n = 2; !names.insert(name).second; n++) {
                    name = std::format("{}_L{}_{}", stem, c.line, n);
                }
                auto dat = out_dir / stem / (name + ".dat");
                if (!write(dat, bytes)) {
                    return false;
                }
                c.input = name;
                inputs.push_back(Input{name, fs::absolute(dat).generic_string(), format, source, failure});
                return true;
            };
            bool ok = true;
            for (auto& s : list) {
                auto test = s.as_any<Test>();
                if (!test) {
                    continue;
                }
                auto one = [&](auto&& one, Node<Expr> e) -> void {
                    e = strip_paren(a, e);
                    if (auto b = e.as_any<Binary>(); b && b.ref(a)->op == BinaryOp::logical_and) {
                        auto l = b.ref(a)->left;  // && はどちらも成り立つ、なので分けてよい
                        auto r = b.ref(a)->right;
                        one(one, l);
                        one(one, r);
                        return;
                    }
                    Wrapper w{.a = a, .tables = program.tables, .test = test};
                    Check c{.file = path, .test = test.ref(a)->name.ref(a)->value, .text = flat(unparse_node(a, e)), .line = e.ref(a).loc().line};
                    auto finish = [&] {
                        c.reason = w.reason;
                        c.casts = w.casts;
                        checks.push_back(c);
                    };
                    auto inner = e;
                    bool negated = false;
                    while (auto u = inner.as_any<Unary>()) {
                        if (u.ref(a)->op != UnaryOp::not_) {
                            break;
                        }
                        negated = !negated;
                        inner = strip_paren(a, u.ref(a)->target);
                    }
                    auto is_error = inner.as_any<IsError>();
                    std::vector<Node<Call>> decodes;
                    bool nested_is_error = false;
                    w.collect(is_error ? is_error.ref(a)->target : e, decodes, nested_is_error);
                    if (decodes.empty()) {
                        w.refuse("no decoded value is used");
                    }
                    else if (decodes.size() > 1) {
                        w.refuse("values of more than one decode are used together");
                    }
                    else if (nested_is_error) {
                        w.refuse("is_error() inside another expression");
                    }
                    if (!w.reason.empty()) {
                        finish();
                        return;
                    }
                    auto call = decodes[0];
                    auto fmt = strip_wrappers(a, call.ref(a)->type).as_any<StructType>().ref(a)->base.as_any<Format>();
                    std::string format(name_of(a, fmt));
                    auto bytes = w.bytes_of(call.ref(a)->arguments.ref(a)->arguments[0].ref(a)->value);
                    if (!bytes) {
                        w.refuse("the bytes to decode are not a constant");
                        finish();
                        return;
                    }
                    std::string text;
                    if (!is_error) {
                        auto checked = w.rewrite(e, {});
                        text = flat(unparse_node(a, checked));
                        // 元の parser が検査として扱うのは比較だけ。他の式 (`available(x)` など) は黙って捨てる。
                        if (auto bin = checked.as_any<Binary>(); !bin || !is_compare_op(bin.ref(a)->op)) {
                            text = std::format("({}) == true", text);
                        }
                        text = "    " + text + "\n";
                    }
                    if (w.reason.empty()) {
                        auto wrapper = std::format("WrappedL{}", c.line);
                        for (int n = 2; body.find("format " + wrapper + ":") != std::string::npos; n++) {
                            wrapper = std::format("WrappedL{}N{}", c.line, n);
                        }
                        if (!body.empty() && body.back() != '\n') {
                            body += '\n';
                        }
                        // decode は入力を全部読まなければ失敗、という test の決まりを rest で表す。
                        body += std::format("\nformat {}:\n    wrapped :{}\n{}    rest :[..]u8\n    rest.length == 0\n", wrapper, format, text);
                        ok = add(c, wrapper, *bytes, is_error && !negated) && ok;
                    }
                    finish();
                };
                for (auto& st : test.ref(a)->body.ref(a)->statements) {
                    if (auto as = st.as_any<Assert>()) {
                        one(one, as.ref(a)->expr);
                    }
                    else if (auto e = st.as_any<Expr>()) {
                        one(one, e);
                    }
                }
            }
            return write(source, body) && ok;
        }
    };

    std::string to_json(const auto& v) {
        futils::json::Stringer<> s;
        s.set_indent("  ");
        s.value(v);
        return std::string(s.out()) + "\n";
    }

}  // namespace

int main(int argc, char** argv) {
    FileJob job;
    std::vector<std::string> files;
    for (int i = 1; i < argc; i++) {
        std::string v = argv[i];
        if (v == "--out-dir" && i + 1 < argc) {
            job.out_dir = argv[++i];
        }
        else if (v.starts_with("-")) {
            print_line(stderr, "nast_wrap_tests: unknown option {}", v);
            return 2;
        }
        else {
            files.push_back(v);
        }
    }
    if (job.out_dir.empty() || files.empty()) {
        print_line(stderr, "usage: nast_wrap_tests --out-dir <dir> <file.bgn>...");
        return 2;
    }
    if (fs::exists(job.out_dir) && !fs::is_empty(job.out_dir)) {
        print_line(stderr, "nast_wrap_tests: {} is not empty", job.out_dir.generic_string());
        return 2;
    }
    fs::create_directories(job.out_dir);
    bool ok = true;
    for (auto& f : files) {
        ok = job.run(f) && ok;
    }
    ok = job.write(job.out_dir / "inputs.json", to_json(job.inputs)) && ok;
    ok = job.write(job.out_dir / "wrapped.json", to_json(job.checks)) && ok;
    std::size_t refused = 0;
    for (auto& c : job.checks) {
        if (!c.reason.empty()) {
            refused++;
            print_line(stderr, "nast_wrap_tests: {}:{}: not wrapped: {}: {}", c.file, c.line, c.reason, c.text);
        }
    }
    print_line("checks {} / wrapped {} / not wrapped {}", job.checks.size(), job.checks.size() - refused, refused);
    return ok ? 0 : 1;
}
