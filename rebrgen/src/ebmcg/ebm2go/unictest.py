#!/usr/bin/env python3
# Test logic for ebm2go
import sys
import os
import subprocess
import pathlib
import json

import unictest_accessor
import unictest_compile
import unictest_names
import unictest_report


# Create main.go test harness
#
# The generated Go code uses io.Reader/io.Writer for decoder and encoder IO:
#   func (s *Struct) Decode(r io.Reader) error
#   func (s *Struct) Encode(w io.Writer) error
#
# Decode: wraps input data in bytes.NewReader.
# Encode: writes to bytes.Buffer, then extracts bytes.
IO_PATTERN = {
    "std-io": {
        "decode": "reader := bytes.NewReader(inputData)\nerr = target.Read(reader)",
        "encode": "var buf bytes.Buffer\nerr = target.Write(&buf)\noutputData := buf.Bytes()",
    },
    "slice-io": {
        "decode": "_, err = target.Decode(inputData)",
        "encode": "outputData,err := target.Encode(make([]byte, len(inputData)))",
    },
    "append-io": {
        "decode": "_, err = target.Decode(inputData)",
        "encode": "outputData, err := target.Append(make([]byte, 0, len(inputData)))",
    },
}

EXECUTABLE_NAME = "test_runner.exe" if os.name == "nt" else "test_runner"


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .go file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The struct name (CamelCase)
    OPTION_SET_NAME = sys.argv[5]
    EXTRA_FLAGS = sys.argv[6:]
    assert OPTION_SET_NAME in (
        "std-io",
        "slice-io",
        "append-io",
        "bit-stream",
    ), "Expected OPTION_SET_NAME to be 'std-io', 'slice-io', 'append-io' or 'bit-stream'"
    # very_slow_bit_ops: fallback terminals present -> only the offset-0
    # differential is valid; shifted round-trips are skipped
    vslow_offset0_only = "--vslow-offset0-only" in EXTRA_FLAGS

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    # The accessor check (script/unictest_accessor.py), std-io only as in Rust: the same
    # program run again with --accessor copies the decoded object through its getters and
    # setters into a new one, and prints the result.
    accessor_off = os.environ.get("UNICTEST_ACCESSOR", "1") == "0"
    accessor_structs = unictest_accessor.load(pathlib.Path(TEST_TARGET_FILE).parent / "test_info.json")

    # the name of a format in the Go code (type_names of the test info: データ is Xデータ, ADR 0044);
    # the name of the .bgn chooses the test of a format in the program of all the formats
    def code_name(name):
        return unictest_names.generated_name(TEST_TARGET_FILE, name)

    def accessor_entry_of(name):
        return unictest_accessor.find_struct(accessor_structs, code_name(name)) if accessor_structs else None

    accessor_entry = accessor_entry_of(TEST_TARGET_FORMAT)
    accessor_skip = None
    if accessor_off:
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif OPTION_SET_NAME != "std-io":
        accessor_skip = f"option set {OPTION_SET_NAME} (std-io only)"
    elif accessor_structs is None and os.environ.get("UNICTEST_RUNNER_NAME", "").startswith("nast2"):
        accessor_skip = "a nast generator writes no accessor list"  # not a failure of the `calls`
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"

    # The program of all the formats of the source, built once for all its inputs
    # (unictest_compile): the first test builds it, and the others wait for it. Also for one
    # format: the project below is built for each input. When it does not compile (the code of
    # one format, or the accessor check of one), the format is built alone for each input, as
    # below, so that a format fails only its own inputs.
    target_file = pathlib.Path(TEST_TARGET_FILE).resolve()
    formats = unictest_compile.candidate_formats(target_file.parent, TEST_TARGET_FORMAT)
    if formats is not None:
        offset0 = "_offset0" if vslow_offset0_only else ""
        all_dir = target_file.parent / f"{target_file.stem}_all_formats{offset0}_go_proj"
        with_accessor = not accessor_off and OPTION_SET_NAME == "std-io" and accessor_structs is not None
        entries = [(f, accessor_entry_of(f) if with_accessor else None) for f in formats]

        def compile_all(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
            write_project(proj_dir, target_file)
            (proj_dir / "main.go").write_text(main_all_code(entries, OPTION_SET_NAME, vslow_offset0_only, unictest_names.generated_name(TEST_TARGET_FILE, "RuntimeState"), code_name), encoding="utf-8")
            accessor = accessor_all_code(accessor_structs, entries)
            if accessor is not None:
                (proj_dir / "accessor.go").write_text(accessor, encoding="utf-8")
            print("\nBuilding Go project of all the formats of the source...")
            return go_build(proj_dir)

        result = unictest_compile.compile_once(all_dir, compile_all)
        if result.returncode == 0:
            run(all_dir, [TEST_TARGET_FORMAT], TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE,
                all_dir / "accessor_compile_error.txt", accessor_skip)  # never written: the accessor code compiled
        print(f"UNICTEST_COMPILE_ONCE: the program of the {len(formats)} format(s) of the source does not compile; building {TEST_TARGET_FORMAT} alone", flush=True)

    proj_dir = pathlib.Path("go_proj")
    os.makedirs(proj_dir, exist_ok=True)
    write_project(proj_dir, target_file)

    accessor_code = None
    if accessor_skip is None:
        accessor_code = ACCESSOR_MAIN.replace("__FORMAT__", code_name(TEST_TARGET_FORMAT)).replace("__ENTRY__", str(accessor_entry["id"]))
        accessor_code += unictest_accessor.go_code(accessor_structs, accessor_entry)

    if OPTION_SET_NAME == "bit-stream":
        write_bit_stream_harness(
            proj_dir, code_name(TEST_TARGET_FORMAT), vslow_offset0_only,
            # the RuntimeState struct is named after the first format of the file (ADR 0083)
            unictest_names.generated_name(TEST_TARGET_FILE, "RuntimeState"),
        )
    else:
        write_default_harness(proj_dir, code_name(TEST_TARGET_FORMAT), OPTION_SET_NAME, IO_PATTERN, accessor_code is not None)

    build_and_run(proj_dir, TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, accessor_code, accessor_skip)


# The generated code and go.mod of a project
def write_project(proj_dir, target_file):
    # Copy generated Go code into the project directory
    with open(target_file, "r") as f_src:
        with open(proj_dir / "generated.go", "w") as f_dst:
            f_dst.write(f_src.read())

    # Create go.mod
    with open(proj_dir / "go.mod", "w") as f:
        f.write("module test_runner\n\n")
        f.write("go 1.21\n")


# The test of a format as a function of the program of all the formats: the main of the program
# of the format alone, with the arguments of that program in args. Gives (the package clause, the
# imports and the helpers before main; the function).
def as_function(code: str, index: int) -> tuple[str, str]:
    prelude, body = code.split("func main() {", 1)
    return prelude, f"func runTest{index}(args []string) {{" + body.replace("os.Args", "args")


# The program of all the formats of the source: its first argument names the format, and the
# others are those of the program of that format alone. entries: (format, its accessor or None);
# runtime_state: the name of the RuntimeState struct (after the first format of the file, ADR 0083)
def main_all_code(entries, option_set, offset0_only, runtime_state, code_name=lambda name: name) -> str:
    prelude = None
    functions = []
    for i, (format_name, entry) in enumerate(entries):
        if option_set == "bit-stream":
            code = bit_stream_harness_code(code_name(format_name), offset0_only, runtime_state)
        else:
            code = default_harness_code(code_name(format_name), option_set, IO_PATTERN, f"accessorMain{i}" if entry else None)
        prelude, function = as_function(code, i)
        functions.append(function)
    code = prelude + "\n".join(functions)
    code += """
func main() {
	if len(os.Args) < 2 {
		fmt.Fprintf(os.Stderr, "Usage: %s <format> <input_file> <output_file>\\n", os.Args[0])
		os.Exit(1)
	}
	args := append([]string{os.Args[0]}, os.Args[2:]...)
	switch os.Args[1] {
"""
    for i, (format_name, _) in enumerate(entries):
        code += f"\tcase {json.dumps(format_name)}:\n\t\trunTest{i}(args)\n"
    code += """	default:
		fmt.Fprintf(os.Stderr, "no test of the format %s\\n", os.Args[1])
		os.Exit(2)
	}
}
"""
    return code


# accessor.go of the program of all the formats: accessorMain<i> of each format that has an
# accessor list, and the copy functions. None if no format has one.
def accessor_all_code(structs, entries):
    with_entry = [(i, e) for i, (_, e) in enumerate(entries) if e]
    if not with_entry:
        return None
    head, body = ACCESSOR_MAIN.split("func accessorMain(", 1)
    code = head
    for i, e in with_entry:
        code += (f"func accessorMain{i}(" + body).replace("__FORMAT__", e["name"]).replace("accCopy__ENTRY__", f"accCopy{e['id']}").replace("accCall(", f"accCall{e['id']}(")
    return code + unictest_accessor.go_code(structs, [e for _, e in with_entry])


# The --accessor run of main.go (script/unictest_accessor.py), in accessor.go
ACCESSOR_MAIN = """package main

import (
	"bufio"
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"strings"
)

func accessorMain(inputData []byte, args []string) {
	var a __FORMAT__
	if err := a.Read(bytes.NewReader(inputData)); err != nil {
		accPrintStatus("skipped", "decode -> encode failed")
		return
	}
	var expected bytes.Buffer
	if err := a.Write(&expected); err != nil {
		accPrintStatus("skipped", "decode -> encode failed")
		return
	}
	r := &accR{Skipped: map[string]int{}, Failures: []string{}}
	b := accCopy__ENTRY__(&a, r)
	var got bytes.Buffer
	var encodeError *string
	if err := b.Write(&got); err != nil {
		text := err.Error()
		encodeError = &text
	}
	accPrint(r, hex.EncodeToString(expected.Bytes()), hex.EncodeToString(got.Bytes()), encodeError)
	// the calls of the input (unictest_accessor.write_calls_file): `name arg...` per line
	for i := 0; i+1 < len(args); i++ {
		if args[i] != "--calls" {
			continue
		}
		f, err := os.Open(args[i+1])
		if err != nil {
			return
		}
		defer f.Close()
		encode := func() (string, error) {
			var out bytes.Buffer
			if err := a.Write(&out); err != nil {
				return "", err
			}
			return hex.EncodeToString(out.Bytes()), nil
		}
		scanner := bufio.NewScanner(f)
		for scanner.Scan() {
			words := strings.Fields(scanner.Text())
			if len(words) == 0 {
				continue
			}
			callArgs := []int64{}
			for _, w := range words[1:] {
				n, err := strconv.ParseInt(w, 10, 64)
				if err != nil {
					u, _ := strconv.ParseUint(w, 10, 64)
					n = int64(u)
				}
				callArgs = append(callArgs, n)
			}
			res := map[string]string{}
			before, _ := encode()
			res["before"] = before
			returned, err := accCall(&a, words[0], callArgs)
			if err == nil {
				res["returned"] = returned
				if after, encodeErr := encode(); encodeErr != nil {
					res["encode_error"] = encodeErr.Error()
				} else {
					res["encoded"] = after
				}
			} else {
				res = map[string]string{"before": before, "error": err.Error()}
			}
			out, _ := json.Marshal(res)
			fmt.Println("CALL_RESULT " + string(out))
		}
	}
}
"""


VSLOW_SHIFTED_SECTION = """	// shifted round-trip: decode/encode each python-shifted input at bit offset k
	for k := uint8(1); k < 8; k++ {
		p := filepath.Join(filepath.Dir(inputPath), fmt.Sprintf("shifted_input_%d.bin", k))
		shifted, err := os.ReadFile(p)
		if err != nil {
			fmt.Fprintf(os.Stderr, "vslow: read %s: %v\\n", p, err)
			os.Exit(30)
		}
		var st __FORMAT__
		dOff := 1
		drs := __RUNTIME_STATE__{CurrentBit: k, CurrentByte: shifted[0]}
		if err := st.DecodeBitStream(shifted, &dOff, &drs); err != nil {
			fmt.Fprintf(os.Stderr, "vslow decode(k=%d) error: %v\\n", k, err)
			os.Exit(30)
		}
		if !sameValue(reflect.ValueOf(target), reflect.ValueOf(st)) {
			fmt.Fprintf(os.Stderr, "vslow decode(k=%d) struct mismatch\\n byte-IO: %+v\\n bit    : %+v\\n", k, target, st)
			os.Exit(30)
		}
		sbuf := make([]byte, len(shifted)+16)
		sOff := 0
		srs := __RUNTIME_STATE__{CurrentBit: k}
		if err := st.EncodeBitStream(sbuf, &sOff, &srs); err != nil {
			fmt.Fprintf(os.Stderr, "vslow encode(k=%d) error: %v\\n", k, err)
			os.Exit(30)
		}
		if srs.CurrentBit != 0 {
			sbuf[sOff] = srs.CurrentByte
			sOff++
		}
		op := filepath.Join(filepath.Dir(outputPath), fmt.Sprintf("output_shifted_%d.bin", k))
		if err := os.WriteFile(op, sbuf[:sOff], 0644); err != nil {
			fmt.Fprintf(os.Stderr, "vslow: write %s: %v\\n", op, err)
			os.Exit(1)
		}
	}
"""

VSLOW_HARNESS_TEMPLATE = """package main

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"path/filepath"
	"reflect"
)

var _ = filepath.Join // keep import used even without the shifted section

// noByteIO reports whether err says that the format has no byte IO form. ebmgen puts
// this error in the place of the byte IO code (transform/unsupported_byte_io.cpp); it is
// unsupported (ADR 0074), so it wraps errors.ErrUnsupported. Its text starts with the path.
func noByteIO(err error) bool {
	return errors.Is(err, errors.ErrUnsupported)
}

// sameValue is reflect.DeepEqual with floats compared by their bits: a NaN is equal to
// itself, and 0.0 is not equal to -0.0.
func sameValue(a, b reflect.Value) bool {
	if a.IsValid() != b.IsValid() {
		return false
	}
	if !a.IsValid() {
		return true
	}
	if a.Type() != b.Type() {
		return false
	}
	switch a.Kind() {
	case reflect.Float32, reflect.Float64:
		return math.Float64bits(a.Float()) == math.Float64bits(b.Float())
	case reflect.Pointer, reflect.Interface:
		if a.IsNil() || b.IsNil() {
			return a.IsNil() == b.IsNil()
		}
		return sameValue(a.Elem(), b.Elem())
	case reflect.Struct:
		for i := 0; i < a.NumField(); i++ {
			if !sameValue(a.Field(i), b.Field(i)) {
				return false
			}
		}
		return true
	case reflect.Slice, reflect.Array:
		if a.Kind() == reflect.Slice && a.IsNil() != b.IsNil() {
			return false
		}
		if a.Len() != b.Len() {
			return false
		}
		for i := 0; i < a.Len(); i++ {
			if !sameValue(a.Index(i), b.Index(i)) {
				return false
			}
		}
		return true
	case reflect.Bool:
		return a.Bool() == b.Bool()
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return a.Int() == b.Int()
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		return a.Uint() == b.Uint()
	case reflect.String:
		return a.String() == b.String()
	default:
		panic("sameValue: unsupported kind " + a.Kind().String())
	}
}

func main() {
	if len(os.Args) < 3 {
		fmt.Fprintf(os.Stderr, "Usage: %s <input_file> <output_file>\\n", os.Args[0])
		os.Exit(1)
	}
	inputPath := os.Args[1]
	outputPath := os.Args[2]

	inputData, err := os.ReadFile(inputPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "Failed to read input file '%s': %v\\n", inputPath, err)
		os.Exit(1)
	}

	// byte-IO decode (reference)
	var target __FORMAT__
	inOff := 0
	err = target.DecodeSlice(inputData, &inOff)
	bitOnly := noByteIO(err)
	if bitOnly {
		// nothing to compare with: the bit-stream variant gives the reference value,
		// and its bytes must be those of the input
		target = __FORMAT__{}
		inOff = 0
		rs := __RUNTIME_STATE__{}
		if err := target.DecodeBitStream(inputData, &inOff, &rs); err != nil {
			fmt.Fprintf(os.Stderr, "Decode error (bit-stream only): %v (more input can help: %v)\\n", err, errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF))
			os.Exit(10)
		}
	} else if err != nil {
		// byte-IO rejected the input; the bit-stream variant must reject it too
		var bt __FORMAT__
		bOff := 0
		brs := __RUNTIME_STATE__{}
		if berr := bt.DecodeBitStream(inputData, &bOff, &brs); berr == nil {
			fmt.Fprintf(os.Stderr, "vslow divergence: byte-IO decode failed (%v) but bit-stream decode succeeded\\n", err)
			os.Exit(30)
		}
		fmt.Fprintf(os.Stderr, "Decode error: %v (more input can help: %v)\\n", err, errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF))
		os.Exit(10)
	}

	// byte-IO encode (reference bytes; also the framework round-trip output)
	outBuf := make([]byte, len(inputData)+16)
	outOff := 0
	err = target.EncodeSlice(outBuf, &outOff)
	if bitOnly {
		if !noByteIO(err) {
			fmt.Fprintf(os.Stderr, "vslow divergence: byte-IO decode is not supported but encode gives: %v\\n", err)
			os.Exit(30)
		}
		outOff = copy(outBuf, inputData[:inOff])
	} else if err != nil {
		fmt.Fprintf(os.Stderr, "Encode error: %v\\n", err)
		os.Exit(20)
	}
	outputData := outBuf[:outOff]

	// offset-0 differential: bit-stream decode/encode must match byte-IO
	{
		var bitTarget __FORMAT__
		bOff := 0
		rs := __RUNTIME_STATE__{}
		if err := bitTarget.DecodeBitStream(inputData, &bOff, &rs); err != nil {
			fmt.Fprintf(os.Stderr, "vslow decode(k=0) error: %v\\n", err)
			os.Exit(30)
		}
		if !sameValue(reflect.ValueOf(target), reflect.ValueOf(bitTarget)) {
			fmt.Fprintf(os.Stderr, "vslow decode(k=0) struct mismatch\\n byte-IO: %+v\\n bit    : %+v\\n", target, bitTarget)
			os.Exit(30)
		}
		if bOff != inOff || rs.CurrentBit != 0 {
			fmt.Fprintf(os.Stderr, "vslow decode(k=0) cursor mismatch: byteOff=%d bitOff=%d currentBit=%d\\n", inOff, bOff, rs.CurrentBit)
			os.Exit(30)
		}
		ebuf := make([]byte, len(inputData)+16)
		eOff := 0
		ers := __RUNTIME_STATE__{}
		if err := target.EncodeBitStream(ebuf, &eOff, &ers); err != nil {
			fmt.Fprintf(os.Stderr, "vslow encode(k=0) error: %v\\n", err)
			os.Exit(30)
		}
		if ers.CurrentBit != 0 {
			ebuf[eOff] = ers.CurrentByte
			eOff++
		}
		if !bytes.Equal(ebuf[:eOff], outputData) {
			fmt.Fprintf(os.Stderr, "vslow encode(k=0) bytes mismatch\\n byte-IO: %x\\n bit    : %x\\n", outputData, ebuf[:eOff])
			os.Exit(30)
		}
	}

__SHIFTED__
	err = os.WriteFile(outputPath, outputData, 0644)
	if err != nil {
		fmt.Fprintf(os.Stderr, "Failed to write output file '%s': %v\\n", outputPath, err)
		os.Exit(1)
	}

	os.Exit(0)
}
"""


def bit_stream_harness_code(format_name, offset0_only, runtime_state):
    shifted = "" if offset0_only else VSLOW_SHIFTED_SECTION
    return VSLOW_HARNESS_TEMPLATE.replace("__FORMAT__", format_name).replace(
        "__SHIFTED__", shifted.replace("__FORMAT__", format_name)
    ).replace("__RUNTIME_STATE__", runtime_state)


def write_bit_stream_harness(proj_dir, format_name, offset0_only, runtime_state):
    with open(proj_dir / "main.go", "w") as f:
        f.write(bit_stream_harness_code(format_name, offset0_only, runtime_state))


# accessor_main: the function of the --accessor run (in accessor.go), or None for no such run
def default_harness_code(TEST_TARGET_FORMAT, OPTION_SET_NAME, io_pattern, accessor_main=None):
    accessor_branch = f"""
	if len(os.Args) > 3 && os.Args[3] == "--accessor" {{
		{accessor_main}(inputData, os.Args[4:])
		os.Exit(0)
	}}
""" if accessor_main else ""
    return f"""package main

import (
	{"\"bytes\"" if OPTION_SET_NAME == "std-io" else ""}
	"errors"
	"fmt"
	"io"
	"os"
)

func main() {{
	if len(os.Args) < 3 {{
		fmt.Fprintf(os.Stderr, "Usage: %s <input_file> <output_file>\\n", os.Args[0])
		os.Exit(1)
	}}

	inputPath := os.Args[1]
	outputPath := os.Args[2]

	// Read input file
	inputData, err := os.ReadFile(inputPath)
	if err != nil {{
		fmt.Fprintf(os.Stderr, "Failed to read input file '%s': %v\\n", inputPath, err)
		os.Exit(1)
	}}
{accessor_branch}
	// Decode
	var target {TEST_TARGET_FORMAT}
	{io_pattern[OPTION_SET_NAME]["decode"]}
	if err != nil {{
		fmt.Fprintf(os.Stderr, "Decode error: %v (more input can help: %v)\\n", err, errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF))
		os.Exit(10)
	}}

	// Encode
	{io_pattern[OPTION_SET_NAME]["encode"]}
	if err != nil {{
		fmt.Fprintf(os.Stderr, "Encode error: %v\\n", err)
		os.Exit(20)
	}}

	// EncodedSize (the Count pass) must count exactly what the encoder wrote
	if size, sizeErr := target.EncodedSize(); sizeErr != nil || size != len(outputData) {{
		fmt.Fprintf(os.Stderr, "EncodedSize mismatch: got %d (err %v), encoded %d bytes\\n", size, sizeErr, len(outputData))
		os.Exit(40)
	}}

	// Write output file
	err = os.WriteFile(outputPath, outputData, 0644)
	if err != nil {{
		fmt.Fprintf(os.Stderr, "Failed to write output file '%s': %v\\n", outputPath, err)
		os.Exit(1)
	}}

	os.Exit(0)
}}
"""


def write_default_harness(proj_dir, TEST_TARGET_FORMAT, OPTION_SET_NAME, io_pattern, accessor=False):
    # accessorMain is in accessor.go, which is left out (with this call) when it does not compile
    with open(proj_dir / "main.go", "w") as f:
        f.write(default_harness_code(TEST_TARGET_FORMAT, OPTION_SET_NAME, io_pattern, "accessorMain" if accessor else None))


def go_build(proj_dir):
    return subprocess.run(
        [
            "go",
            "build",
            "-o",
            EXECUTABLE_NAME,
            ".",
        ],
        cwd=proj_dir,
        capture_output=True,
        text=True,
    )


def build_and_run(proj_dir, TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, accessor_code=None, accessor_skip=None):
    # Build the Go project
    print("\nBuilding Go project...")

    def build():
        return go_build(proj_dir)

    compile_error = proj_dir / "accessor_compile_error.txt"
    if accessor_code is not None:
        (proj_dir / "accessor.go").write_text(accessor_code, encoding="utf-8")
    result = build()
    if result.returncode != 0 and accessor_code is not None:
        # the check does not compile: keep the decode -> encode check, built without it
        accessor_error = (result.stdout or "") + (result.stderr or "")
        (proj_dir / "accessor.go").unlink()
        main_go = proj_dir / "main.go"
        text = main_go.read_text(encoding="utf-8")
        start = text.index("\tif len(os.Args) > 3 && os.Args[3] == \"--accessor\" {")
        end = text.index("\t}\n", text.index("os.Exit(0)", start)) + 3
        main_go.write_text(text[:start] + text[end:], encoding="utf-8")
        result = build()
        if result.returncode == 0:
            compile_error.write_text(accessor_error, encoding="utf-8")
    if result.returncode != 0:
        if os.environ.get("UNICTEST_ACCESSOR", "1") != "0":
            print("UNICTEST_ACCESSOR: skipped: the generated code does not compile | copied=0 absent=0 skipped=-", flush=True)
        print("Go compilation failed!")
        print(result.stdout)
        print(result.stderr)
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    run(proj_dir, [], TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, compile_error, accessor_skip)


# Run the compiled test program of proj_dir; prefix: the arguments before the input and the output
def run(proj_dir, prefix, TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, compile_error, accessor_skip):
    print("Compilation successful.")

    # Run the compiled test executable
    executable_path = (proj_dir / EXECUTABLE_NAME).resolve()

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "go",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2go unictest ({TEST_TARGET_FORMAT})",
                "program": proj_dir.absolute().as_posix(),
                "args": prefix + [
                    INPUT_FILE,
                    OUTPUT_FILE,
                ],
                "stopOnEntry": True,
            },
            indent=4,
        )
    )

    command = [executable_path.as_posix()] + prefix + [INPUT_FILE, OUTPUT_FILE]
    print(f"\nRunning compiled test: {executable_path.as_posix()}")
    proc = subprocess.run(command, capture_output=True, text=True)

    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    unictest_accessor.run_check(proc.returncode, accessor_skip, compile_error, command, OUTPUT_FILE, r"\S+\.go:\d+:\d+: ")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # The harness (main.go) prints "Decode error: X" / "Encode error: X"
        # and exits 10 / 20; 30 is a very_slow_bit_ops differential divergence.
        phase = {10: "decode", 20: "encode", 30: "vslow-diff", 40: "encoded-size"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
