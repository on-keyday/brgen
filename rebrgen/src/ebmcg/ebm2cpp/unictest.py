#!/usr/bin/env python3
# Test logic for ebm2cpp
import sys
import os
import subprocess
import pathlib
import json

import unictest_accessor
import unictest_report


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .cpp file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The struct name
    OPTION_SET_NAME = sys.argv[5]
    ADDITIONAL_ARGS = sys.argv[6:] if len(sys.argv) > 6 else []

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    proj_dir = pathlib.Path("cpp_proj")
    os.makedirs(proj_dir, exist_ok=True)

    # Copy generated C++ code as a header
    generated_cpp_file = pathlib.Path(TEST_TARGET_FILE)
    generated_h_name = "generated.hpp"
    with open(generated_cpp_file, "r") as f_src:
        with open(proj_dir / generated_h_name, "w") as f_dst:
            f_dst.write(f_src.read())

    # Find futils include path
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

    # Create CMakeLists.txt
    futils_include_escaped = futils_include.replace("\\", "/")
    with open(proj_dir / "CMakeLists.txt", "w") as f:
        f.write("cmake_minimum_required(VERSION 3.20)\n")
        f.write("project(test_runner CXX)\n\n")
        f.write("set(CMAKE_CXX_STANDARD 20)\n")
        f.write("set(CMAKE_CXX_STANDARD_REQUIRED ON)\n\n")
        f.write("add_executable(test_runner main.cpp)\n")
        f.write(f'target_include_directories(test_runner PRIVATE "${{CMAKE_CURRENT_SOURCE_DIR}}" "{futils_include_escaped}")\n')
        if os.name != "nt":
            f.write('target_compile_options(test_runner PRIVATE -Wall -Wextra -Wno-unused-variable -Wno-unused-function)\n')

    # The accessor check (script/unictest_accessor.py): the same program run again with
    # --accessor copies the decoded object through its getters and setters into a new one,
    # and prints the result. Its code is accessor.inc, which main.cpp includes if it is there.
    accessor_structs = unictest_accessor.load(generated_cpp_file.parent / "test_info.json")
    accessor_entry = unictest_accessor.find_struct(accessor_structs, TEST_TARGET_FORMAT) if accessor_structs else None
    accessor_skip = None
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"
    accessor_inc = proj_dir / "accessor.inc"
    if accessor_skip is None:
        accessor_inc.write_text(unictest_accessor.cpp_code(accessor_structs, accessor_entry), encoding="utf-8")

    # Create main.cpp test harness
    with open(proj_dir / "main.cpp", "w") as f:
        f.write(f"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>

#include "{generated_h_name}"
#if __has_include("accessor.inc")
#include "accessor.inc"
#endif

#ifdef HAVE_ACCESSOR_CHECK
static std::string encode_hex(const {TEST_TARGET_FORMAT}& obj, size_t size, std::string& error) {{
    std::vector<std::uint8_t> buffer(size);
    ::futils::binary::writer w{{::futils::view::wvec(buffer.data(), buffer.size())}};
    if (auto err = obj.encode(w)) {{
        error = err.error<std::string>();
        return "";
    }}
    return accessor_check::hex(buffer.data(), w.offset());
}}

static int accessor_main(const std::vector<std::uint8_t>& input, int argc, char* argv[]) {{
    const size_t size = input.size() * 2 > 1024 ? input.size() * 2 : 1024;
    {TEST_TARGET_FORMAT} a{{}};
    ::futils::binary::reader rd{{::futils::view::rvec(input.data(), input.size())}};
    std::string error;
    std::string expected;
    if (a.decode(rd)) {{
        accessor_check::print_status("skipped", "decode -> encode failed");
        return 0;
    }}
    expected = encode_hex(a, size, error);
    if (!error.empty()) {{
        accessor_check::print_status("skipped", "decode -> encode failed");
        return 0;
    }}
    accessor_check::R r;
    auto b = accessor_check::copy_{accessor_entry["id"] if accessor_entry else 0}(a, r);
    std::string got = encode_hex(b, size, error);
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
            std::string before = encode_hex(a, size, before_error);
            bool called = accessor_check::call(a, words[0], args, returned);
            std::string after = encode_hex(a, size, after_error);
            std::string fields = "\\"before\\":" + accessor_check::json_str(before);
            if (!called) {{
                fields += ",\\"error\\":" + accessor_check::json_str(returned);
            }}
            else if (!after_error.empty()) {{
                fields += ",\\"error\\":" + accessor_check::json_str(after_error);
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

int main(int argc, char* argv[]) {{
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
#ifdef HAVE_ACCESSOR_CHECK
    if (argc > 3 && strcmp(argv[3], "--accessor") == 0) {{
        return accessor_main(input_buffer, argc, argv);
    }}
#endif

    // Decode
    {TEST_TARGET_FORMAT} target_obj{{}};
    ::futils::binary::reader r{{::futils::view::rvec(input_buffer.data(), input_len)}};
    auto decode_err = target_obj.decode(r);
    if (decode_err) {{
        fprintf(stderr, "Decode failed: %s\\n", decode_err.error<std::string>().c_str());
        return 10;
    }}

    // Encode
    std::vector<std::uint8_t> output_buffer;
    output_buffer.resize(input_len * 2 > 1024 ? input_len * 2 : 1024);
    ::futils::binary::writer w{{::futils::view::wvec(output_buffer.data(), output_buffer.size())}};
    auto encode_err = target_obj.encode(w);
    if (encode_err) {{
        fprintf(stderr, "Encode failed: %s\\n", encode_err.error<std::string>().c_str());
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
""")

    # Configure and build
    print("\nConfiguring C++ project with CMake...")
    build_dir = proj_dir / "build"
    os.makedirs(build_dir, exist_ok=True)

    # Find clang++ path - on Windows, use full path for CMake/Ninja compatibility
    import shutil
    clangpp = shutil.which("clang++")
    if clangpp:
        clangpp = clangpp.replace("\\", "/")
    else:
        clangpp = "clang++"

    cmake_command = [
        "cmake",
        "-S", "..",
        "-B", ".",
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Debug",
        f"-DCMAKE_CXX_COMPILER={clangpp}",
    ]
    if os.name != "nt":
        cmake_command.append("-DCMAKE_CXX_FLAGS=-fsanitize=address")

    result = subprocess.run(
        cmake_command,
        cwd=build_dir,
        stderr=sys.stderr,
        stdout=sys.stdout,
        text=True,
    )
    if result.returncode != 0:
        print("CMake configuration failed!")
        sys.exit(1)

    print("Building C++ project...")
    build_command = ["cmake", "--build", ".", "--config", "Debug"]
    # Capture (rather than pass through) so we can surface the clang diagnostic
    # as the failure reason; the full log is still re-emitted for the artifact.
    result = subprocess.run(
        build_command,
        cwd=build_dir,
        capture_output=True,
        text=True,
    )
    compile_error = proj_dir / "accessor_compile_error.txt"
    if result.returncode != 0 and accessor_inc.exists():
        # the check does not compile: keep the decode -> encode check, built without it
        accessor_error = (result.stdout or "") + (result.stderr or "")
        accessor_inc.unlink()
        result = subprocess.run(build_command, cwd=build_dir, capture_output=True, text=True)
        if result.returncode == 0:
            compile_error.write_text(accessor_error, encoding="utf-8")
    sys.stdout.write(result.stdout or "")
    sys.stderr.write(result.stderr or "")
    if result.returncode != 0:
        if os.environ.get("UNICTEST_ACCESSOR", "1") != "0":
            print("UNICTEST_ACCESSOR: skipped: the generated code does not compile | copied=0 absent=0 skipped=-", flush=True)
        print("C++ compilation failed!")
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    print("Compilation successful.")

    # Run the compiled test executable
    executable_name = "test_runner.exe" if os.name == "nt" else "test_runner"
    executable_path = (build_dir / executable_name).resolve()

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "cppvsdbg" if os.name == "nt" else "cppdbg",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2cpp unictest ({TEST_TARGET_FORMAT})",
                "program": executable_path.as_posix(),
                "args": [INPUT_FILE, OUTPUT_FILE],
                "stopAtEntry": True,
            },
            indent=4,
        )
    )

    print(f"\nRunning compiled test: {executable_path.as_posix()}")
    proc = subprocess.run(
        [executable_path.as_posix(), INPUT_FILE, OUTPUT_FILE],
        capture_output=True,
        text=True,
    )
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")

    unictest_accessor.run_check(proc.returncode, accessor_skip, compile_error,
                                [executable_path.as_posix(), INPUT_FILE, OUTPUT_FILE], OUTPUT_FILE, r".*\berror:")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # The harness (main.cpp) prints "Decode failed: X" / "Encode failed: X"
        # and exits 10 / 20; map that to the phase, reason is that single line.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
