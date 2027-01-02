#!/usr/bin/env python3
# Test logic for ebm2java: compile the generated module with javac and run a
# decode -> re-encode round trip against the input file.
import fcntl
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys

import unictest_compile
import unictest_names
import unictest_report


# One program for the formats: the third argument is the place of the format in the list. A name
# would go through the encoding of the locale.
def driver(classes: list[str]) -> str:
    cases = "".join(
        f"""            case "{i}" -> {{
                var obj = new BgnGenerated.{name}();
                roundTrip(args, obj::decode, obj::encode);
            }}
"""
        for i, name in enumerate(classes)
    )
    return f"""public class Main {{
    interface Codec<T> {{
        void run(T stream) throws Exception;
    }}
    // the kind is not in the text of a BgnError
    static String kind(Throwable e) {{
        return e instanceof BgnGenerated.BgnError b ? b.kind() + ": " : "";
    }}
    static void roundTrip(String[] args, Codec<java.io.InputStream> decode, Codec<java.io.OutputStream> encode) throws Exception {{
        byte[] input = java.nio.file.Files.readAllBytes(java.nio.file.Paths.get(args[0]));
        // Round-trip through the java.io stream overloads so both the stream
        // boundary and the underlying BgnInput/BgnOutput codec are exercised.
        try {{
            decode.run(new java.io.ByteArrayInputStream(input));
        }} catch (Throwable e) {{
            System.err.println("Decode error: " + kind(e) + e);
            e.printStackTrace();
            System.exit(10);
        }}
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        try {{
            encode.run(out);
        }} catch (Throwable e) {{
            System.err.println("Encode error: " + kind(e) + e);
            e.printStackTrace();
            System.exit(20);
        }}
        java.nio.file.Files.write(java.nio.file.Paths.get(args[1]), out.toByteArray());
        System.out.println("Round-trip succeeded, wrote " + out.size() + " bytes");
    }}
    public static void main(String[] args) throws Exception {{
        switch (args[2]) {{
{cases}            default -> throw new IllegalArgumentException("no test of the format " + args[2]);
        }}
    }}
}}
"""


# The classes are compiled once for all the inputs that use them: the first test compiles them,
# and the others wait for it.
def build(proj_dir: pl.Path, target_file: pl.Path, formats: list[str]) -> str | None:
    """None when proj_dir has the classes, or what javac says"""
    done = proj_dir / "done"
    log = proj_dir / "build.log"
    proj_dir.mkdir(exist_ok=True)
    with open(proj_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if done.exists():
            return None
        if log.exists():
            return log.read_text(encoding="utf-8")
        # The generator emits `public class BgnGenerated` (--class-name default);
        # javac requires the file name to match the public class.
        shutil.copyfile(target_file, proj_dir / "BgnGenerated.java")
        # the names in the code (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044)
        classes = [unictest_names.generated_name(target_file, f) for f in formats]
        (proj_dir / "Main.java").write_text(driver(classes), encoding="utf-8")
        cmd = ["javac", "BgnGenerated.java", "Main.java"]
        print(f"Running: {' '.join(cmd)}", flush=True)
        result = sp.run(cmd, cwd=proj_dir, capture_output=True, text=True, errors="replace")
        if result.returncode != 0:
            errors = (result.stdout or "") + (result.stderr or "")
            log.write_text(errors, encoding="utf-8")
            return errors
        done.touch()
        return None


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .java file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The format
    OPTION_SET_NAME = sys.argv[5]

    print(f"Testing ebm2java ({OPTION_SET_NAME}): format={TEST_TARGET_FORMAT}", flush=True)

    target_file = pl.Path(TEST_TARGET_FILE).resolve()
    # All the formats of the source in one program. When it does not compile, each format is
    # compiled alone, so that a format that does not compile fails only its own inputs.
    formats = unictest_compile.candidate_formats(target_file.parent, TEST_TARGET_FORMAT)
    proj_dir = target_file.parent / "java_proj"
    if formats is None or build(proj_dir, target_file, formats) is not None:
        formats = [TEST_TARGET_FORMAT]
        proj_dir = target_file.parent / f"java_proj_{TEST_TARGET_FORMAT}"
        errors = build(proj_dir, target_file, formats)
        if errors is not None:
            print("javac compilation failed!")
            print(errors)
            unictest_report.fail("compile", errors)

    print("Compilation successful.")

    args = [INPUT_FILE, OUTPUT_FILE, str(formats.index(TEST_TARGET_FORMAT))]
    cmd = ["java", "-cp", str(proj_dir), "Main", *args]
    print(f"Running: {' '.join(cmd)}", flush=True)
    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "java",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2java unictest ({TEST_TARGET_FORMAT})",
                "mainClass": "Main",
                "classPaths": [str(proj_dir)],
                "args": args,
            },
            indent=4,
        )
    )

    try:
        # A miscompiled decoder can spin forever; don't wedge the whole batch.
        proc = sp.run(cmd, capture_output=True, text=True, timeout=60)
    except sp.TimeoutExpired as e:
        sys.stdout.write(e.stdout or "")
        unictest_report.fail("run", "driver timed out after 60s (likely infinite decode loop)", code=1)
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")
    if proc.returncode != 0:
        # The driver exits 10 on decode error, 20 on encode error (stderr
        # carries "Decode error: ..." etc.); anything else is 'run'.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr or proc.stdout, code=proc.returncode)


if __name__ == "__main__":
    main()
