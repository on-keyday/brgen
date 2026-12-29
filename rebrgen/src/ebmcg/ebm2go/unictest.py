#!/usr/bin/env python3
# Test logic for ebm2go
import sys
import os
import subprocess
import pathlib
import json

import unictest_accessor
import unictest_report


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

    proj_dir = pathlib.Path("go_proj")
    os.makedirs(proj_dir, exist_ok=True)

    # Copy generated Go code into the project directory
    with open(TEST_TARGET_FILE, "r") as f_src:
        with open(proj_dir / "generated.go", "w") as f_dst:
            f_dst.write(f_src.read())

    # Create go.mod
    with open(proj_dir / "go.mod", "w") as f:
        f.write("module test_runner\n\n")
        f.write("go 1.21\n")

    # Create main.go test harness
    #
    # The generated Go code uses io.Reader/io.Writer for decoder and encoder IO:
    #   func (s *Struct) Decode(r io.Reader) error
    #   func (s *Struct) Encode(w io.Writer) error
    #
    # Decode: wraps input data in bytes.NewReader.
    # Encode: writes to bytes.Buffer, then extracts bytes.
    io_pattern = {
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

    # The accessor check (script/unictest_accessor.py), std-io only as in Rust: the same
    # program run again with --accessor copies the decoded object through its getters and
    # setters into a new one, and prints the result.
    accessor_structs = unictest_accessor.load(pathlib.Path(TEST_TARGET_FILE).parent / "test_info.json")
    accessor_entry = unictest_accessor.find_struct(accessor_structs, TEST_TARGET_FORMAT) if accessor_structs else None
    accessor_skip = None
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif OPTION_SET_NAME != "std-io":
        accessor_skip = f"option set {OPTION_SET_NAME} (std-io only)"
    elif accessor_structs is None and os.environ.get("UNICTEST_RUNNER_NAME", "").startswith("nast2"):
        accessor_skip = "a nast generator writes no accessor list"  # not a failure of the `calls`
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"
    accessor_code = None
    if accessor_skip is None:
        accessor_code = ACCESSOR_MAIN.replace("__FORMAT__", TEST_TARGET_FORMAT).replace("__ENTRY__", str(accessor_entry["id"]))
        accessor_code += unictest_accessor.go_code(accessor_structs, accessor_entry)

    if OPTION_SET_NAME == "bit-stream":
        write_bit_stream_harness(
            proj_dir, TEST_TARGET_FORMAT, vslow_offset0_only
        )
    else:
        write_default_harness(proj_dir, TEST_TARGET_FORMAT, OPTION_SET_NAME, io_pattern, accessor_code is not None)

    build_and_run(proj_dir, TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, accessor_code, accessor_skip)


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
		drs := RuntimeState{CurrentBit: k, CurrentByte: shifted[0]}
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
		srs := RuntimeState{CurrentBit: k}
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
		rs := RuntimeState{}
		if err := target.DecodeBitStream(inputData, &inOff, &rs); err != nil {
			fmt.Fprintf(os.Stderr, "Decode error (bit-stream only): %v\\n", err)
			os.Exit(10)
		}
	} else if err != nil {
		// byte-IO rejected the input; the bit-stream variant must reject it too
		var bt __FORMAT__
		bOff := 0
		brs := RuntimeState{}
		if berr := bt.DecodeBitStream(inputData, &bOff, &brs); berr == nil {
			fmt.Fprintf(os.Stderr, "vslow divergence: byte-IO decode failed (%v) but bit-stream decode succeeded\\n", err)
			os.Exit(30)
		}
		fmt.Fprintf(os.Stderr, "Decode error: %v\\n", err)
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
		rs := RuntimeState{}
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
		ers := RuntimeState{}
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


def write_bit_stream_harness(proj_dir, format_name, offset0_only):
    shifted = "" if offset0_only else VSLOW_SHIFTED_SECTION
    code = VSLOW_HARNESS_TEMPLATE.replace("__FORMAT__", format_name).replace(
        "__SHIFTED__", shifted.replace("__FORMAT__", format_name)
    )
    with open(proj_dir / "main.go", "w") as f:
        f.write(code)


def write_default_harness(proj_dir, TEST_TARGET_FORMAT, OPTION_SET_NAME, io_pattern, accessor=False):
    # accessorMain is in accessor.go, which is left out (with this call) when it does not compile
    accessor_branch = """
	if len(os.Args) > 3 && os.Args[3] == "--accessor" {
		accessorMain(inputData, os.Args[4:])
		os.Exit(0)
	}
""" if accessor else ""
    with open(proj_dir / "main.go", "w") as f:
        f.write(
            f"""package main

import (
	{"\"bytes\"" if OPTION_SET_NAME == "std-io" else ""}
	"fmt"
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
		fmt.Fprintf(os.Stderr, "Decode error: %v\\n", err)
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
        )


def build_and_run(proj_dir, TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE, accessor_code=None, accessor_skip=None):
    # Build the Go project
    print("\nBuilding Go project...")

    def build():
        return subprocess.run(
            [
                "go",
                "build",
                "-o",
                "test_runner.exe" if os.name == "nt" else "test_runner",
                ".",
            ],
            cwd=proj_dir,
            capture_output=True,
            text=True,
        )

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

    print("Compilation successful.")

    # Run the compiled test executable
    executable_name = "test_runner.exe" if os.name == "nt" else "test_runner"
    executable_path = (proj_dir / executable_name).resolve()

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "go",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2go unictest ({TEST_TARGET_FORMAT})",
                "program": proj_dir.absolute().as_posix(),
                "args": [
                    INPUT_FILE,
                    OUTPUT_FILE,
                ],
                "stopOnEntry": True,
            },
            indent=4,
        )
    )

    print(f"\nRunning compiled test: {executable_path.as_posix()}")
    proc = subprocess.run(
        [
            executable_path.as_posix(),
            INPUT_FILE,
            OUTPUT_FILE,
        ],
        capture_output=True,
        text=True,
    )

    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    unictest_accessor.run_check(proc.returncode, accessor_skip, compile_error,
                                [executable_path.as_posix(), INPUT_FILE, OUTPUT_FILE], OUTPUT_FILE, r"\S+\.go:\d+:\d+: ")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # The harness (main.go) prints "Decode error: X" / "Encode error: X"
        # and exits 10 / 20; 30 is a very_slow_bit_ops differential divergence.
        phase = {10: "decode", 20: "encode", 30: "vslow-diff", 40: "encoded-size"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
