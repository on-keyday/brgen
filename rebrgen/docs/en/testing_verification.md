## 5. Testing and Verification

### 5.1 Automated Testing with `unictest.py`
The `script/unictest.py` script, in conjunction with `script/unictest_setup.py`, provides a comprehensive automated testing and development workflow. It orchestrates the following steps:
1.  **EBM Generation**: Converts source files (e.g., `.bgn` files) into EBM format using `ebmgen`.
2.  **Code Generator Execution**: Runs the target code generator (e.g., `ebm2rust`) with the generated EBM file.
3.  **Visitor Hook Debugging**: When `unictest.py` runs in a mode that involves checking for unimplemented hooks (e.g., during setup or when a code generator is first run), it automatically passes the `--debug-unimplemented` flag to the *code generator executable* (e.g., `ebm2python`, `ebm2rust`). This flag instructs the code generator to identify and report any unimplemented visitor hooks.
4.  **Test Execution**: In "test" mode, it executes language-specific test scripts to compare the generated output with expected results.
This framework simplifies the development process by automating repetitive tasks and providing clear feedback on the status of visitor hook implementation.

### 5.2 `ebmtest.py`
`ebmtest.py` validates that the EBM JSON (`.ebm`) output by `ebmgen` conforms to the schema definition (obtained via `ebmcodegen --mode spec-json`) and matches expected values defined in test cases, including deep equality checks for Ref resolution.

### 5.3 EBM Interactive Query Engine
The `ebmgen` executable includes a powerful query engine for inspecting EBM files, usable via an interactive debugger (`./tool/ebmgen -i <path/to/input.ebm> --interactive`) or direct command-line execution (`./tool/ebmgen -i <path/to/input.ebm> -q "Query"`).
The query syntax is `<ObjectType> { <conditions> }`, supporting `Identifier`, `String`, `Type`, `Statement`, `Expression`, and `Any` object types, with conditions using `==`, `!=`, `>`, `>=`, `<`, `<=`, `and`, `or`, `not`, `contains` for comparison, logical operations, and containment checks. Field access uses `->` for pointer-like dereference of `Ref` types, and `.` or `[]` for qualified name matching. Literals include numbers (decimal/hex) and double-quoted strings.

### 5.4 Adding a test case

A test case is three things: a format, its wire data, and an entry in `test/inputs.json`.

1. Write the format in `src/test/*.bgn` (or under `example/`). A comment at the top of the file describing the layout makes the bytes of the data easy to follow later.
2. Put the wire data in `test/binary_data/<format or feature name>/<case name>.dat`. A data file with `hex` set to `true` is text: pairs of hex digits separated by spaces (or newlines), with `#` to the end of the line being a comment. Both LF and CRLF line endings are read. With `hex` set to `false` the file is the raw bytes themselves, not text.
3. Add one element to the array in `test/inputs.json`:

```json
{
    "name": "record_stream_two",
    "binary": "$WORK_DIR/test/binary_data/record_stream/record_stream_two.dat",
    "format_name": "RecordStream",
    "source": "$WORK_DIR/src/test/record_stream.bgn",
    "failure_case": false,
    "hex": true
}
```

* `$WORK_DIR` is the `rebrgen` directory.
* `format_name` is the name of the `format` in the `.bgn`, and `source` is where that `.bgn` lives.
* A data file with `failure_case: true` is an input where **the decode must fail** (usually paired with a good case for the same format).
* For one format, a good case, a zero-count boundary case and a failure case are a readable set. Which other inputs find mistakes is in `../web/doc/content/docs/rebrgen/testing.md`.

To run only the inputs you added:

```
cd rebrgen
python script/unictest.py --target-runner ebm2go --target-input record_stream_two --print-stdout
```

`--target-input` and `--target-runner` can be given more than once. Always name a runner: without `--target-runner` the test runs for every language, which is very heavy. `unictest.py` needs `tool/unictest`, `tool/ebmgen` and the per-language `ebm2<lang>` built first (see `development_setup.md`).
