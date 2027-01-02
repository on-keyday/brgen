/*license*/
#pragma once
#include <cmdline/template/help_option.h>
#include <cmdline/template/parse_and_err.h>
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/debug_printer.hpp>
#include <sstream>
#include <wrap/cout.h>
#include <file/file_view.h>
#include <file/file_stream.h>
#include <json/stringer.h>
#include <set>
#include <unordered_map>
#include "ebmgen/mapping.hpp"
#include "ebmgen/stdin.hpp"
#include "flags.hpp"
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#include <tool/common/em_main.h>
#endif
#include "output.hpp"
#include <wrap/argv.h>
#include <chrono>

namespace ebmcodegen {
    struct Timepoint {
        std::chrono::steady_clock::time_point point = std::chrono::steady_clock::now();
    };

    namespace internal {
        constexpr bool is_web_type_allowed(std::string_view type_name) {
            return type_name == "file";
        }
    }  // namespace internal

    struct Flags : futils::cmdline::templ::HelpOption {
        std::string_view input;
        std::string_view output;
        bool dump_code = false;
        bool show_flags = false;
        bool timing = false;
        bool source_map = false;
        Timepoint start{};
        Timepoint prev{};
        // std::vector<std::string_view> args;
        // static constexpr auto arg_desc = "[option] args...";
        const char* program_name;
        const char* lang_name = "";
        const char* ui_lang_name = "";
        const char* lsp_name = "";
        const char* webworker_name = "";
        // Set in Flags_bind.hpp of a generator that is not to be offered in the Web Playground (script/ebmwebgen.py)
        bool web_hidden = false;
        std::vector<std::string_view> file_extensions;

        bool debug_unimplemented = false;
        // leave out the ENCODE_INT_RANGE checks (see util::no_encode_range_check)
        bool no_encode_range_check = false;
        // leave out the PEEK_VALUE checks (see util::no_peek_check)
        bool no_peek_check = false;
        // leave out the UNION_READ checks (see util::no_union_read_check)
        bool no_union_read_check = false;
        // leave out the TERMINATOR_IN_DATA checks (see util::no_terminator_check)
        bool no_terminator_check = false;
        // leave out the LITERAL_VALUE checks (see util::no_literal_check)
        bool no_literal_check = false;
        // write the division of the language as it is (see util::native_division)
        bool native_division = false;
        // convert floats as the language does it (see util::native_float_cast)
        bool native_float_cast = false;
        // tell the caller of decode where each field is in the input (see trace_spelling in Visitor.hpp)
        bool trace = false;

        std::string_view dump_test_file;
        std::string_view dump_test_separator;

        std::set<std::string_view> web_filtered;
        std::unordered_map<std::string_view, std::string_view> web_type_map;

        std::unordered_map<std::string_view, std::string_view*> config_map;

        std::string_view get_config(std::string_view name) {
            auto it = config_map.find(name);
            if (it != config_map.end()) {
                return *(it->second);
            }
            return "";
        }

        void debug_timing(const char* phase) {
            if (timing) {
                auto now = Timepoint{};
                auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now.point - prev.point).count();
                auto from_start = std::chrono::duration_cast<std::chrono::milliseconds>(now.point - start.point).count();
                futils::wrap::cerr_wrap() << program_name << ": [timing] " << phase << " took " << diff << " ms (total " << from_start << " ms)\n";
                prev = now;
            }
        }

        void bind(futils::cmdline::option::Context& ctx) {
            bind_help(ctx);
            ctx.VarString<true>(&input, "input,i", "input EBM file", "FILE");
            ctx.VarString<true>(&output, "output,o", "output source code file (default: stdout; use - for stdout)", "FILE");
            ctx.VarBool(&show_flags, "show-flags", "show all flags (for debug and code generation)");
            ctx.VarBool(&dump_code, "dump-code", "dump code (for debug)");
            ctx.VarString<true>(&dump_test_file, "test-info", "dump test info file", "FILE");
            ctx.VarString<true>(&dump_test_separator, "test-separator", "dump test info separator when dumping test info to stdout", "SEP");
            ctx.VarBool(&debug_unimplemented, "debug-unimplemented", "debug unimplemented node (for debug)");
            ctx.VarBool(&timing, "timing", "show timing info (for debug)");
            ctx.VarBool(&no_encode_range_check, "no-encode-range-check", "do not check that an integer fits its field before encode writes it (faster; a value that does not fit loses its upper bits). config.<lang>.no_encode_range_check in the .bgn comes first");
            ctx.VarBool(&no_peek_check, "no-peek-check", "do not check that the value of a field with (input.peek = true) is the one that encode writes next (faster; such an object encodes into bytes that decode to another one). config.<lang>.no_peek_check in the .bgn comes first");
            ctx.VarBool(&no_union_read_check, "no-union-read-check", "do not check that a union holds the case that its condition chooses before encode reads a field of it (faster; if it holds another case, the read fails as the language does it: C and C++ may read a null pointer, Go, Rust and Zig panic). config.<lang>.no_union_read_check in the .bgn comes first");
            ctx.VarBool(&no_terminator_check, "no-terminator-check", "do not check that an array that ends at a string (data :[..]u8 and :\"\\0\" after it) does not have that string in it (faster; such an object encodes into bytes that decode to a shorter array). config.<lang>.no_terminator_check in the .bgn comes first");
            ctx.VarBool(&no_literal_check, "no-literal-check", "do not check that a field magic :\"PNG\" has the value of the .bgn (faster; encode writes the string of the .bgn and not the value of the field). config.<lang>.no_literal_check in the .bgn comes first");
            ctx.VarBool(&native_division, "native-division", "write / and % of signed integers as the ones of the language (faster in Python, Ruby and Lua, where they round down and not toward zero). config.<lang>.native_division in the .bgn comes first");
            ctx.VarBool(&native_float_cast, "native-float-cast", "write f32(x) and f16(x) as the conversion of the language (faster; a language that has only 64 bit floats does not round, and a number out of the range becomes infinite and not an error). config.<lang>.native_float_cast in the .bgn comes first");
            ctx.VarBool(&trace, "trace", "decode tells an object that the caller gives where in the input each field and each element is, in bytes and bits (slower). Not all generators support it");
            ctx.VarBoolFunc(&source_map, "source-map", "Generates WebPlayground/API Server compatible source-map output (same as --test-info - --test-separator \"############\")", [&](bool flag, auto) {
                if (flag) {
                    dump_test_file = "-";
                    dump_test_separator = "############";
                    source_map = true;
                }
                else {
                    dump_test_file = "";
                    dump_test_separator = "";
                    source_map = false;
                }
                return true;
            });
            web_filtered = {"help", "input", "output", "show-flags", "dump-code", "test-info", "test-separator", "timing", "trace"};
        }
    };
    namespace internal {
        int load_file(auto& flags, auto& output, futils::cmdline::option::Context& ctx, auto&& then) {
            if (flags.show_flags) {
                futils::wrap::cout_wrap() << flag_description_json(ctx, flags.lang_name, flags.ui_lang_name, flags.lsp_name, flags.webworker_name, flags.file_extensions, flags.web_filtered, flags.web_type_map, flags.web_hidden) << '\n';
                return 0;
            }
            if (flags.input.empty()) {
                futils::wrap::cerr_wrap() << flags.program_name << ": " << "no input file\n";
                return 1;
            }
            ebmgen::Stdin stdin_data;
            futils::file::View view;
            ebm::ExtendedBinaryModule ebm;
            auto& cout = futils::wrap::cout_wrap();
            auto& cerr = futils::wrap::cerr_wrap();
            flags.debug_timing("start loading file");
            futils::binary::reader r{futils::view::rvec{}};
            if (flags.input == "-") {
                auto stdin_result = stdin_data.try_read_stdin();
                if (!stdin_result) {
                    cerr << flags.program_name << ": " << "failed to read stdin: " << stdin_result.error().error<std::string>() << '\n';
                    return 1;
                }
                flags.debug_timing("stdin read");
                r.reset_buffer(*stdin_data.stdin_data);
            }
            else {
                if (auto res = view.open(flags.input); !res) {
                    cerr << flags.program_name << ": " << res.error().template error<std::string>() << '\n';
                    return 1;
                }
                if (!view.data()) {
                    cerr << flags.program_name << ": " << "Empty file\n";
                    return 1;
                }
                flags.debug_timing("file opened");
                r.reset_buffer(view);
            }
            if (auto version = ebmgen::check_ebm_version(r.remain()); !version) {
                cerr << flags.program_name << ": " << version.error().template error<std::string>() << '\n';
                return 1;
            }
            auto err = ebm.decode(r);
            flags.debug_timing("file decoded");
            if (err) {
                if (flags.dump_code) {
                    std::stringstream ss;
                    ebmgen::MappingTable table(ebm);
                    ebmgen::DebugPrinter printer(table, ss);
                    printer.print_module();
                    cout << ss.str();
                }
                cerr << flags.program_name << ": " << err.error<std::string>() << '\n';
                return 1;
            }
            if (!r.empty()) {
                if (flags.dump_code) {
                    std::stringstream ss;
                    ebmgen::MappingTable table(ebm);
                    ebmgen::DebugPrinter printer(table, ss);
                    printer.print_module();
                    cout << ss.str();
                }
                cerr << flags.program_name << ": " << "unexpected remaining data for input\n";
                return 1;
            }
            // Run codegen through `w`, then optionally dump test info. Factored
            // into a lambda so the code writer can target either stdout (default
            // / `-o -`) or an `-o FILE` output file without duplicating the tail.
            auto emit = [&](futils::binary::writer& w) -> int {
                flags.debug_timing("file loaded");
                int ret = then(w, ebm, output);
                if (flags.dump_test_file.size()) {
                    futils::json::Stringer str;
                    auto obj = str.object();
                    obj("line_map", output.line_maps);
                    obj("structs", output.struct_names);
                    if (!output.type_names.empty()) {
                        obj("type_names", [&](auto& s) {
                            auto names = s.object();
                            for (auto& [bgn_name, generated] : output.type_names) {
                                names(bgn_name, generated);
                            }
                        });
                    }
                    if (!output.accessors.empty()) {
                        obj("accessors", output.accessors);
                    }
                    if (!output.unnamed_fields.empty()) {
                        obj("unnamed_fields", output.unnamed_fields);
                    }
                    if (!output.union_types.empty()) {
                        obj("union_types", output.union_types);
                    }
                    obj.close();
                    if (flags.dump_test_file == "-") {
                        cout << flags.dump_test_separator;
                        cout << str.out() << "\n";
                        return ret;
                    }
                    auto file = futils::file::File::create(flags.dump_test_file);
                    if (!file) {
                        cerr << flags.program_name << ": " << file.error().template error<std::string>() << '\n';
                        return 1;
                    }
                    futils::file::FileStream<std::string> tfs{*file};
                    futils::binary::writer tw{tfs.get_direct_write_handler(), &tfs};
                    tw.write(str.out());
                }
                return ret;
            };
            // Default to stdout; `-o -` is also stdout. A non-empty, non-"-"
            // `-o FILE` writes the generated source to that file (mirrors ebmgen).
            if (flags.output.empty() || flags.output == "-") {
                futils::file::FileStream<std::string> fs{futils::file::File::stdout_file()};
                futils::binary::writer w{fs.get_direct_write_handler(), &fs};
                return emit(w);
            }
            auto out_file = futils::file::File::create(flags.output);
            if (!out_file) {
                cerr << flags.program_name << ": " << out_file.error().template error<std::string>() << '\n';
                return 1;
            }
            futils::file::FileStream<std::string> fs{*out_file};
            futils::binary::writer w{fs.get_direct_write_handler(), &fs};
            return emit(w);
        }
    }  // namespace internal
}  // namespace ebmcodegen

#define DEFINE_ENTRY(FlagType, OutputType)                                                                                                                                                                                    \
    int Main(FlagType& flags, futils::cmdline::option::Context& ctx, futils::binary::writer& w, ebm::ExtendedBinaryModule& ebm, OutputType& output);                                                                          \
    int ebmcodegen_main(int argc, char** argv) {                                                                                                                                                                              \
        FlagType flags;                                                                                                                                                                                                       \
        OutputType output;                                                                                                                                                                                                    \
        flags.program_name = argv[0];                                                                                                                                                                                         \
        auto ret = futils::cmdline::templ::parse_or_err<std::string>(                                                                                                                                                             \
            argc, argv, flags, [&](auto&& str, bool err) {  if(err){ futils::wrap::cerr_wrap()<< flags.program_name << ": " <<str; } else { futils::wrap::cout_wrap() << str;} },                                                                                                                                                                 \
            [&](FlagType& flags, futils::cmdline::option::Context& ctx) { return ebmcodegen::internal::load_file(flags, output, ctx, [&](auto& w, auto& ebm, auto& output) { return Main(flags, ctx, w, ebm, output); }); }); \
        /* --help shows the usage: a success, not the 1 that parse_or_err gives */                                                                                                                                            \
        return ret == 1 && flags.help ? 0 : ret;                                                                                                                                                                              \
    }                                                                                                                                                                                                                         \
    int Main(FlagType& flags, futils::cmdline::option::Context& ctx, futils::binary::writer& w, ebm::ExtendedBinaryModule& ebm, OutputType& output)

int ebmcodegen_main(int argc, char** argv);
#if defined(__EMSCRIPTEN__)
extern "C" int EMSCRIPTEN_KEEPALIVE emscripten_main(const char* cmdline) {
    return em_main(cmdline, ebmcodegen_main);
}
#else
int main(int argc, char** argv) {
    futils::wrap::U8Arg _(argc, argv);
    return ebmcodegen_main(argc, argv);
}
#endif
