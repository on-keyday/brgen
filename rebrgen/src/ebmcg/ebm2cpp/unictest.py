#!/usr/bin/env python3
# Test logic for ebm2cpp
import sys
import os
import re
import shutil
import subprocess
import pathlib
import json

import unictest_accessor
import unictest_names
import unictest_compile
import unictest_report

GENERATED_H_NAME = "generated.hpp"

# The includes of the test program
MAIN_HEAD = f"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>

#include "{GENERATED_H_NAME}"
// --namespace of unictest_runner.json: a .bgn may have a config.cpp.namespace of its own
using namespace unictest::generated;
#if __has_include("accessor.inc")
#include "accessor.inc"
#endif
"""


# The test of a format: run_test<suffix>(argc, argv), with the arguments that the main of the
# program of the format alone has. accessor_id: the id of the copy function of the format, or
# None when the program has no accessor check of the format.
def test_code(format_name: str, accessor_id, suffix: str = "") -> str:
    has_accessor = 0 if accessor_id is None else 1
    accessor_id = accessor_id or 0
    return f"""
#if defined(HAVE_ACCESSOR_CHECK) && {has_accessor}
#define HAVE_ACCESSOR_CHECK_OF_TEST{suffix} 1
static std::string encode_hex{suffix}({format_name}& obj, size_t size, std::string& error) {{
    std::vector<std::uint8_t> buffer(size);
    ::futils::binary::writer w{{::futils::view::wvec(buffer.data(), buffer.size())}};
    if (auto err = obj.encode(w)) {{
        error = err.error<std::string>();
        return "";
    }}
    return accessor_check::hex(buffer.data(), w.offset());
}}

static int accessor_main{suffix}(const std::vector<std::uint8_t>& input, int argc, char* argv[]) {{
    const size_t size = input.size() * 2 > 1024 ? input.size() * 2 : 1024;
    {format_name} a{{}};
    ::futils::binary::reader rd{{::futils::view::rvec(input.data(), input.size())}};
    std::string error;
    std::string expected;
    if (a.decode(rd)) {{
        accessor_check::print_status("skipped", "decode -> encode failed");
        return 0;
    }}
    expected = encode_hex{suffix}(a, size, error);
    if (!error.empty()) {{
        accessor_check::print_status("skipped", "decode -> encode failed");
        return 0;
    }}
    accessor_check::R r;
    auto b = accessor_check::copy_{accessor_id}(a, r);
    std::string got = encode_hex{suffix}(b, size, error);
    accessor_check::print(r, expected, got, error.empty() ? nullptr : &error);
    // the calls of the input (unictest_accessor.write_calls_file): `name arg...` per line
    for (int i = 3; i + 1 < argc; i++) {{
        if (std::string(argv[i]) != "--calls") {{
            continue;
        }}
        FILE* fp = fopen(argv[i + 1], "r");
        if (!fp) {{
            return 0;
        }}
        char line[4096];
        while (fgets(line, sizeof(line), fp)) {{
            std::vector<std::string> words;
            for (char* t = strtok(line, " \\t\\r\\n"); t; t = strtok(nullptr, " \\t\\r\\n")) {{
                words.push_back(t);
            }}
            if (words.empty()) {{
                continue;
            }}
            std::vector<long long> args;
            for (size_t k = 1; k < words.size(); k++) {{
                args.push_back((long long)strtoull(words[k].c_str(), nullptr, 10));
            }}
            std::string before_error, after_error, returned;
            std::string before = encode_hex{suffix}(a, size, before_error);
            bool called = accessor_check::call(a, words[0], args, returned);
            std::string after = encode_hex{suffix}(a, size, after_error);
            std::string fields = "\\"before\\":" + accessor_check::json_str(before);
            if (!called) {{
                fields += ",\\"error\\":" + accessor_check::json_str(returned);
            }}
            else if (!after_error.empty()) {{
                fields += ",\\"returned\\":" + accessor_check::json_str(returned) + ",\\"encode_error\\":" + accessor_check::json_str(after_error);
            }}
            else {{
                fields += ",\\"returned\\":" + accessor_check::json_str(returned) + ",\\"encoded\\":" + accessor_check::json_str(after);
            }}
            printf("CALL_RESULT {{%s}}\\n", fields.c_str());
        }}
        fclose(fp);
    }}
    return 0;
}}
#endif

static int run_test{suffix}(int argc, char* argv[]) {{
    if (argc < 3) {{
        fprintf(stderr, "Usage: %s <input_file> <output_file>\\n", argv[0]);
        return 1;
    }}

    const char* input_path = argv[1];
    const char* output_path = argv[2];

    // Read input file
    FILE* fp_in = fopen(input_path, "rb");
    if (!fp_in) {{
        fprintf(stderr, "Failed to open input file '%s'\\n", input_path);
        return 1;
    }}

    fseek(fp_in, 0, SEEK_END);
    long input_len = ftell(fp_in);
    fseek(fp_in, 0, SEEK_SET);

    std::vector<std::uint8_t> input_buffer(input_len);
    if (fread(input_buffer.data(), 1, input_len, fp_in) != (size_t)input_len) {{
        fprintf(stderr, "Failed to read input file\\n");
        fclose(fp_in);
        return 1;
    }}
    fclose(fp_in);
#ifdef HAVE_ACCESSOR_CHECK_OF_TEST{suffix}
    if (argc > 3 && strcmp(argv[3], "--accessor") == 0) {{
        return accessor_main{suffix}(input_buffer, argc, argv);
    }}
#endif

    // Decode
    {format_name} target_obj{{}};
    ::futils::binary::reader r{{::futils::view::rvec(input_buffer.data(), input_len)}};
    auto decode_err = target_obj.decode(r);
    if (decode_err) {{
        // the kind first (ADR 0074), as the harnesses of the other languages print it
        fprintf(stderr, "Decode failed: %s: %s\\n", ::brgen::rt::to_string(::brgen::rt::error_kind(decode_err)), decode_err.error<std::string>().c_str());
        return 10;
    }}

    // Encode
    std::vector<std::uint8_t> output_buffer;
    output_buffer.resize(input_len * 2 > 1024 ? input_len * 2 : 1024);
    ::futils::binary::writer w{{::futils::view::wvec(output_buffer.data(), output_buffer.size())}};
    auto encode_err = target_obj.encode(w);
    if (encode_err) {{
        fprintf(stderr, "Encode failed: %s: %s\\n", ::brgen::rt::to_string(::brgen::rt::error_kind(encode_err)), encode_err.error<std::string>().c_str());
        return 20;
    }}

    // Write output file
    FILE* fp_out = fopen(output_path, "wb");
    if (!fp_out) {{
        fprintf(stderr, "Failed to open output file '%s'\\n", output_path);
        return 1;
    }}
    fwrite(output_buffer.data(), 1, w.offset(), fp_out);
    fclose(fp_out);

    return 0;
}}
"""


# The program of a format alone
def main_code(format_name: str, accessor_id) -> str:
    return MAIN_HEAD + test_code(format_name, accessor_id) + """
int main(int argc, char* argv[]) {
    return run_test(argc, argv);
}
"""


# The program of all the formats of the source: its first argument names the format, and the
# others are those of the program of that format alone
def main_all_code(formats: list[tuple[str, object]], code_name=lambda name: name) -> str:
    code = MAIN_HEAD
    for i, (format_name, accessor_id) in enumerate(formats):
        code += test_code(code_name(format_name), accessor_id, f"_{i}")
    code += """
int main(int argc, char* argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <format> <input_file> <output_file>\\n", argv[0]);
        return 1;
    }
"""
    for i, (format_name, _) in enumerate(formats):
        code += f"""    if (strcmp(argv[1], {json.dumps(format_name)}) == 0) {{
        return run_test_{i}(argc - 1, argv + 1);
    }}
"""
    code += """    fprintf(stderr, "no test of the format %s\\n", argv[1]);
    return 2;
}
"""
    return code


def find_futils_include() -> str:
    original_work_dir = os.environ.get("UNICTEST_ORIGINAL_WORK_DIR", "")
    # Try build_config.json for FUTILS_DIR
    futils_dir = ""
    build_config_path = os.path.join(original_work_dir, "build_config.json")
    if os.path.exists(build_config_path):
        with open(build_config_path) as f:
            build_config = json.load(f)
            futils_dir = build_config.get("FUTILS_DIR", "")

    if not futils_dir:
        # Fallback: look for utils relative to brgen
        futils_dir = os.path.join(original_work_dir, "..", "..", "utils_backup")

    # Resolve against original_work_dir when relative, since this script runs in
    # a temp work dir where the relative path no longer points at futils.
    if not os.path.isabs(futils_dir) and original_work_dir:
        futils_dir = os.path.join(original_work_dir, futils_dir)
    futils_dir = os.path.abspath(futils_dir)

    futils_include = os.path.join(futils_dir, "src", "include")
    if not os.path.isdir(futils_include):
        futils_include = os.path.join(futils_dir, "include")
    return futils_include


# The flags that the CMake project of Debug had
def build_command(proj_dir: pathlib.Path, executable_path: pathlib.Path, futils_include: str) -> list[str]:
    command = [shutil.which("clang++") or "clang++", f"-I{proj_dir}", f"-I{futils_include}"]
    if os.name != "nt":
        command += ["-fsanitize=address"]
    command += ["-g", "-std=gnu++20"]
    if os.name != "nt":
        command += ["-Wall", "-Wextra", "-Wno-unused-variable", "-Wno-unused-function"]
    command += [(proj_dir / "main.cpp").as_posix(), "-o", executable_path.as_posix()]
    return command


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .cpp file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The struct name
    OPTION_SET_NAME = sys.argv[5]
    ADDITIONAL_ARGS = sys.argv[6:] if len(sys.argv) > 6 else []

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    generated_cpp_file = pathlib.Path(TEST_TARGET_FILE).resolve()
    futils_include = find_futils_include()
    executable_name = "test_runner.exe" if os.name == "nt" else "test_runner"

    # The accessor check (script/unictest_accessor.py): the same program run again with
    # --accessor copies the decoded object through its getters and setters into a new one,
    # and prints the result. Its code is accessor.inc, which main.cpp includes if it is there.
    accessor_off = os.environ.get("UNICTEST_ACCESSOR", "1") == "0"
    accessor_structs = unictest_accessor.load(generated_cpp_file.parent / "test_info.json")

    # the name of a format in the code (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044);
    # the name of the .bgn chooses the test of a format in the program of all the formats
    def code_name(format_name):
        return unictest_names.generated_name(TEST_TARGET_FILE, format_name)

    def accessor_entry_of(format_name):
        return unictest_accessor.find_struct(accessor_structs, code_name(format_name)) if accessor_structs else None

    accessor_entry = accessor_entry_of(TEST_TARGET_FORMAT)
    accessor_skip = None
    if accessor_off:
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"

    # The program of all the formats of the source, built once for all its inputs
    # (unictest_compile): the first test builds it, and the others wait for it. When it does not
    # compile (the code of one format, or the accessor check of one), each format is built alone,
    # as below, so that a format fails only its own inputs.
    result = None
    executable_path = None
    command_prefix = []
    compile_error = None
    formats = unictest_compile.candidate_formats(generated_cpp_file.parent, TEST_TARGET_FORMAT)
    if formats is not None and len(formats) > 1:
        all_dir = generated_cpp_file.parent / f"{generated_cpp_file.stem}_all_formats_cpp_proj"
        all_exe = all_dir / executable_name
        entries = [(f, None if accessor_off else accessor_entry_of(f)) for f in formats]

        def compile_all(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
            shutil.copyfile(generated_cpp_file, proj_dir / GENERATED_H_NAME)
            (proj_dir / "main.cpp").write_text(main_all_code([(f, e["id"] if e else None) for f, e in entries], code_name), encoding="utf-8")
            with_accessor = [e for _, e in entries if e]
            if with_accessor:
                (proj_dir / "accessor.inc").write_text(unictest_accessor.cpp_code(accessor_structs, with_accessor), encoding="utf-8")
            command = build_command(proj_dir, all_exe, futils_include)
            print(f"Building: {' '.join(command)}", flush=True)
            return subprocess.run(command, cwd=proj_dir, capture_output=True, text=True)

        print("\nBuilding the C++ test program of all the formats of the source...")
        all_result = unictest_compile.compile_once(all_dir, compile_all)
        if all_result.returncode == 0:
            result = all_result
            executable_path = all_exe
            command_prefix = [TEST_TARGET_FORMAT]
            compile_error = all_dir / "accessor_compile_error.txt"  # never written: the accessor code compiled
        else:
            print(f"UNICTEST_COMPILE_ONCE: the program of the {len(formats)} formats of the source does not compile; building {TEST_TARGET_FORMAT} alone", flush=True)

    if result is None:
        # The program of a format alone, built once for all of its inputs: the project is next to
        # the generated code, which the inputs of the format share.
        format_dir_name = re.sub(r"\W+", "_", TEST_TARGET_FORMAT)
        proj_dir = generated_cpp_file.parent / f"{generated_cpp_file.stem}_{format_dir_name}_cpp_proj"
        accessor_inc = proj_dir / "accessor.inc"
        executable_path = proj_dir / executable_name
        compile_error = proj_dir / "accessor_compile_error.txt"
        command = build_command(proj_dir, executable_path, futils_include)

        def compile_project(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
            shutil.copyfile(generated_cpp_file, proj_dir / GENERATED_H_NAME)
            (proj_dir / "main.cpp").write_text(main_code(code_name(TEST_TARGET_FORMAT), accessor_entry["id"] if accessor_entry else 0), encoding="utf-8")
            if accessor_skip is None:
                accessor_inc.write_text(unictest_accessor.cpp_code(accessor_structs, accessor_entry), encoding="utf-8")
            print(f"Building: {' '.join(command)}", flush=True)
            # Capture (rather than pass through) so we can surface the clang diagnostic
            # as the failure reason; the full log is still re-emitted for the artifact.
            result = subprocess.run(command, cwd=proj_dir, capture_output=True, text=True)
            if result.returncode != 0 and accessor_inc.exists():
                # the check does not compile: keep the decode -> encode check, built without it
                accessor_error = (result.stdout or "") + (result.stderr or "")
                accessor_inc.unlink()
                result = subprocess.run(command, cwd=proj_dir, capture_output=True, text=True)
                if result.returncode == 0:
                    compile_error.write_text(accessor_error, encoding="utf-8")
            return result

        print("\nBuilding the C++ test program...")
        result = unictest_compile.compile_once(proj_dir, compile_project)

    sys.stdout.write(result.stdout or "")
    sys.stderr.write(result.stderr or "")
    if result.returncode != 0:
        if not accessor_off:
            print("UNICTEST_ACCESSOR: skipped: the generated code does not compile | copied=0 absent=0 skipped=-", flush=True)
        print("C++ compilation failed!")
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    print("Compilation successful.")

    # Run the compiled test executable
    run_command = [executable_path.as_posix()] + command_prefix + [INPUT_FILE, OUTPUT_FILE]

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "cppvsdbg" if os.name == "nt" else "cppdbg",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2cpp unictest ({TEST_TARGET_FORMAT})",
                "program": executable_path.as_posix(),
                "args": run_command[1:],
                "stopAtEntry": True,
            },
            indent=4,
        )
    )

    print(f"\nRunning compiled test: {executable_path.as_posix()}")
    proc = subprocess.run(run_command, capture_output=True, text=True)
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")

    unictest_accessor.run_check(proc.returncode, accessor_skip, compile_error, run_command, OUTPUT_FILE, r".*\berror:")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # The harness (main.cpp) prints "Decode failed: X" / "Encode failed: X"
        # and exits 10 / 20; map that to the phase, reason is that single line.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
