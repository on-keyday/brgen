#!/usr/bin/env python3
# Test logic for ebm2wuffs.
#
# Scope: drive the generated .wuffs through `wuffs gen` (parse + type check +
# bounds/overflow prover + C codegen), then run a decode round-trip on the
# emitted C. The streaming decode writes a token_writer; the harness rebuilds
# the source bytes from the emitted tokens' lengths and writes them to
# OUTPUT_FILE for the framework to compare against INPUT_FILE.
#
# For a byte-vector-only format (e.g. until_eof) this reproduces INPUT exactly.
# Formats with scalar fields do not yet match: scalar values are stored in the
# struct, not carried in tokens, so they are absent from the rebuilt bytes. That
# is a known gap, tracked separately. Encode is stubbed in the streaming model,
# so there is no encode round-trip.
import contextlib
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time

import unictest_compile
import unictest_names
import unictest_report

HERE = pathlib.Path(__file__).parent

# Stale-file cleanup threshold (seconds). At startup we sweep gen/c/ of any
# wuffs-std-ebm2wuffsprobe*.c files older than this -- they are leftovers
# from prior unictest runs (we deliberately do not unlink our own at the
# end; see the comment in main()).
_STALE_PROBE_SECONDS = 3600


@contextlib.contextmanager
def wuffs_gen_lock(wuffs_root):
    """Hold an exclusive lock on <wuffs_root>/.ebm2wuffs-gen.lock.

    `wuffs gen` ends with genrelease, which reads every gen/c/wuffs-std-*.c.
    Run in parallel, one test's genrelease could read the .c another test's
    `wuffs gen` was still writing (or one the stale sweep was removing) and
    fail although the generated Wuffs is fine. The lock serializes `wuffs gen`
    and the sweep across the tests of a run. Where the lock cannot be taken
    (no fcntl, or the file cannot be created) the test goes on without it,
    with a warning: that only brings the race back.
    """
    try:
        import fcntl
    except ImportError:
        print("warning: no fcntl; `wuffs gen` runs without the lock")
        yield
        return
    try:
        lock_file = open(wuffs_root / ".ebm2wuffs-gen.lock", "a")
    except OSError as e:
        print(f"warning: cannot open the `wuffs gen` lock ({e}); running without it")
        yield
        return
    with lock_file:
        try:
            fcntl.flock(lock_file, fcntl.LOCK_EX)
        except OSError as e:
            print(f"warning: cannot take the `wuffs gen` lock ({e}); running without it")
            yield
            return
        try:
            yield
        finally:
            fcntl.flock(lock_file, fcntl.LOCK_UN)


def cleanup_stale_probes(wuffs_root):
    """Remove wuffs-std-ebm2wuffsprobe*.c files older than _STALE_PROBE_SECONDS.

    The per-test cleanup that unlinks the current .c was the source of a
    flaky-test race: another parallel test's `wuffs gen` enumerates gen/c/
    via genreleaseLang() (wuffs/cmd/wuffs/release.go:41) and then opens each
    listed file via the wuffs-c genrelease subprocess. If our unlink runs
    between the two steps, the subprocess fails with "system cannot find
    the file specified" -- causing a green wuffs gen to be reported as a
    failure. We therefore keep our .c around for the duration of the run and
    only collect stale files at startup, scoped to our own probe prefix so
    we never touch unrelated wuffs std libraries.
    """
    gen_c = wuffs_root / "gen" / "c"
    if not gen_c.exists():
        return
    now = time.time()
    for f in gen_c.glob("wuffs-std-ebm2wuffsprobe*.c"):
        try:
            if now - f.stat().st_mtime > _STALE_PROBE_SECONDS:
                f.unlink()
        except OSError:
            pass

# Decode round-trip harness, parameterized by the throwaway package name and the
# format (struct) name. Placeholders are substituted (not %-formatted) so the C
# printf "%s" specifiers are left intact. The package C #includes ./wuffs-base.c
# itself; in NONMONOLITHIC mode each module's implementation must be enabled
# explicitly, hence the BASE + package MODULE defines.
MAIN_C_HEAD = r'''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BASE
#define WUFFS_CONFIG__MODULE__%PKG_UPPER%
#include "%PKG_C_PATH%"
'''

# the decode of one format: run_<FORMAT>(input, output, chunked)
RUN_C_TEMPLATE = r'''
static int run_%FORMAT%(int argc, char* argv[]) {
    typedef wuffs_%PKG%__%FORMAT% PkgStruct;
    if (argc < 3) {
        fprintf(stderr, "usage: %s <input> <output> [chunked]\n", argv[0]);
        return 1;
    }
    FILE* fin = fopen(argv[1], "rb");
    if (!fin) { fprintf(stderr, "open input failed\n"); return 1; }
    fseek(fin, 0, SEEK_END);
    long in_len = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    uint8_t* in_buf = (uint8_t*)malloc(in_len ? (size_t)in_len : 1);
    if (fread(in_buf, 1, (size_t)in_len, fin) != (size_t)in_len) {
        fprintf(stderr, "read input failed\n"); fclose(fin); return 1;
    }
    fclose(fin);

    // src: by default the whole input, closed (no more bytes will arrive).
    // With "chunked" the input arrives one byte at each `$short read`, and the
    // buffer is compacted before each byte, as a caller that streams the input
    // would do: what the decoder read is dropped, and positions taken from the
    // buffer (not position()) move. The decoder must give the same tokens.
    int chunked = argc >= 4 && strcmp(argv[3], "chunked") == 0;
    uint8_t* src_buf = (uint8_t*)malloc(in_len ? (size_t)in_len : 1);
    size_t fed = 0;
    wuffs_base__io_buffer src;
    if (chunked) {
        src = wuffs_base__make_io_buffer(
            wuffs_base__make_slice_u8(src_buf, (size_t)in_len),
            wuffs_base__make_io_buffer_meta(0, 0, 0, in_len == 0));
    } else {
        memcpy(src_buf, in_buf, (size_t)in_len);
        fed = (size_t)in_len;
        src = wuffs_base__make_io_buffer(
            wuffs_base__make_slice_u8(src_buf, (size_t)in_len),
            wuffs_base__make_io_buffer_meta((size_t)in_len, 0, 0, true));
    }

    wuffs_base__token tok_array[4096];
    wuffs_base__token_buffer dst = wuffs_base__make_token_buffer(
        wuffs_base__make_slice_token(tok_array, 4096),
        wuffs_base__make_token_buffer_meta(0, 0, 0, false));

    PkgStruct* self = (PkgStruct*)malloc(sizeof__wuffs_%PKG%__%FORMAT%());
    wuffs_base__status ist = wuffs_%PKG%__%FORMAT%__initialize(
        self, sizeof__wuffs_%PKG%__%FORMAT%(), WUFFS_VERSION, 0);
    if (!wuffs_base__status__is_ok(&ist)) {
        fprintf(stderr, "initialize failed: %s\n", wuffs_base__status__message(&ist));
        return 1;
    }

    // Rebuild the source bytes from the emitted tokens: each token's length is
    // the number of src bytes it represents, in order.
    uint8_t* out_buf = (uint8_t*)malloc(in_len ? (size_t)in_len : 1);
    size_t out_len = 0;
    size_t src_token_pos = 0;

    while (1) {
        wuffs_base__status st = wuffs_%PKG%__%FORMAT%__decode(self, &dst, &src);
        while (dst.meta.ri < dst.meta.wi) {
            wuffs_base__token* t = &dst.data.ptr[dst.meta.ri++];
            uint64_t len = wuffs_base__token__length(t);
            if (src_token_pos + (size_t)len > (size_t)in_len) {
                fprintf(stderr, "token length overruns input\n");
                return 30;
            }
            memcpy(out_buf + out_len, in_buf + src_token_pos, (size_t)len);
            src_token_pos += (size_t)len;
            out_len += (size_t)len;
        }
        wuffs_base__token_buffer__compact(&dst);
        if (wuffs_base__status__is_ok(&st)) { break; }
        if (st.repr == wuffs_base__suspension__short_write) { continue; }
        if (st.repr == wuffs_base__suspension__short_read && fed < (size_t)in_len) {
            wuffs_base__io_buffer__compact(&src);
            src.data.ptr[src.meta.wi++] = in_buf[fed++];
            src.meta.closed = fed == (size_t)in_len;
            continue;
        }
        if (st.repr == wuffs_base__suspension__short_read) {
            fprintf(stderr, "unexpected short read (src closed)\n");
            return 10;
        }
        fprintf(stderr, "decode error: %s\n", wuffs_base__status__message(&st));
        return 10;
    }

    FILE* fout = fopen(argv[2], "wb");
    if (!fout) { fprintf(stderr, "open output failed\n"); return 1; }
    fwrite(out_buf, 1, out_len, fout);
    fclose(fout);
    return 0;
}
'''


def resolve_wuffs_root():
    candidates = []
    env_root = os.environ.get("WUFFS_ROOT")
    if env_root:
        candidates.append(pathlib.Path(env_root))
    candidates.append(HERE / ".wuffs")  # created by dependency_setup.py
    for c in candidates:
        if (c / "wuffs-root-directory.txt").exists():
            return c.resolve()
    return None


def main():
    TEST_TARGET_FILE = sys.argv[1]  # the generated .wuffs file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # the name in the .bgn; compile_program takes the name in the code
    # sys.argv[5] is the option set; "--chunked" hands the input to the decoder
    # one byte at a time, compacting the buffer before each (see MAIN_C_TEMPLATE).
    CHUNKED = "--chunked" in sys.argv[6:]

    print(f"Testing {TEST_TARGET_FILE} (format={TEST_TARGET_FORMAT})")

    wuffs_root = resolve_wuffs_root()
    if wuffs_root is None:
        print("Wuffs toolchain not found. Run this runner's dependency_setup.py "
              "or set WUFFS_ROOT to a wuffs checkout.")
        unictest_report.fail(
            "setup",
            "Wuffs toolchain not found. Run this runner's dependency_setup.py "
            "or set WUFFS_ROOT to a wuffs checkout.",
            code=1,
        )

    # Sweep stale probe .c files from prior runs before doing anything else.
    # See cleanup_stale_probes() docstring for the race this works around.
    with wuffs_gen_lock(wuffs_root):
        cleanup_stale_probes(wuffs_root)

    env = os.environ.copy()
    gopath = subprocess.check_output(["go", "env", "GOPATH"], text=True).strip()
    env["PATH"] = env.get("PATH", "") + os.pathsep + str(pathlib.Path(gopath) / "bin")

    # `wuffs gen` and the compile are done once for all the inputs of the generated file
    # (unictest_compile): the first test does them, the others wait for their result.
    target = pathlib.Path(TEST_TARGET_FILE).resolve()
    gen_result, pkg, pkg_c = wuffs_gen_once(target, wuffs_root, env)
    if gen_result.returncode != 0:
        print(gen_result.stdout)
        print("wuffs gen failed: generated Wuffs did not pass the type "
              "checker / bounds prover.")
        # NOT exit 10: gen failure is a codegen-pipeline internal error,
        # not the decoder rejecting bad input. Exit 10 (decoder failure)
        # would let failure-case inputs PASS spuriously on the same broken
        # .wuffs that makes valid inputs FAIL.
        unictest_report.fail("codegen", gen_result.stdout + gen_result.stderr, code=1)
    print("wuffs gen succeeded: generated Wuffs compiles to C.")

    # --- decode round-trip on the emitted C ---
    # The program of all the formats of the source (the format is its first argument); if it does
    # not compile, the program of this format alone, so that a format fails only its own inputs.
    exe = None
    formats = unictest_compile.candidate_formats(target.parent, TEST_TARGET_FORMAT)
    if formats is not None and len(formats) > 1:
        result, all_exe = compile_program(target.parent / f"{target.stem}_all_formats_wuffs_proj", target, pkg, pkg_c, formats, wuffs_root)
        if result.returncode == 0:
            exe = all_exe
        else:
            print(f"UNICTEST_COMPILE_ONCE: the program of the {len(formats)} formats of the source does not compile; building {TEST_TARGET_FORMAT} alone", flush=True)
    if exe is None:
        result, exe = compile_program(target.parent / f"{target.stem}_{TEST_TARGET_FORMAT}_wuffs_proj", target, pkg, pkg_c, [TEST_TARGET_FORMAT], wuffs_root)
        if result.returncode != 0:
            print(result.stdout)
            print(result.stderr)
            print("decode harness compile failed.")
            unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""), code=1)

    print(f"Running decode round-trip: {exe}")
    # Capture (rather than pass through) so the decode error line can be the
    # failure reason; the full output is still re-emitted for the artifact.
    rproc = subprocess.run([str(exe), TEST_TARGET_FORMAT, INPUT_FILE, OUTPUT_FILE] + (["chunked"] if CHUNKED else []),
                           capture_output=True, text=True)
    sys.stdout.write(rproc.stdout or "")
    sys.stderr.write(rproc.stderr or "")
    # Exit code contract matches the other runners: 0 = decode ok (framework
    # then compares OUTPUT_FILE to INPUT_FILE), 10 = decode failed.
    if rproc.returncode != 0:
        print(f"decode round-trip failed with exit code {rproc.returncode}")
        phase = {10: "decode", 20: "encode"}.get(rproc.returncode, "run")
        unictest_report.fail(phase, rproc.stderr, code=rproc.returncode)
    sys.exit(rproc.returncode)


def wuffs_gen_once(target, wuffs_root, env):
    """`wuffs gen` of the generated file, once for all of its inputs.

    The package C is moved out of gen/c into the directory of the result: genrelease reads every
    gen/c/wuffs-std-*.c, so that the .c of all the sources of a run would make each `wuffs gen`
    slower and larger. It is moved under the lock, which every `wuffs gen` and the sweep hold, so
    that no genrelease sees it go. Returns (result, package name, path of the package C).
    """
    gen_dir = target.parent / f"{target.stem}_wuffs_gen"
    # Wuffs package names must match [a-z0-9]+ (no underscores); one for each generated file
    pkg = "ebm2wuffsprobe" + hashlib.sha1(str(gen_dir).encode()).hexdigest()[:12]
    pkg_c = gen_dir / f"wuffs-std-{pkg}.c"

    def gen(gen_dir):
        wuffs_exe = "wuffs.exe" if os.name == "nt" else "wuffs"
        # `wuffs gen` operates on a package directory under <root>/std
        pkgdir = wuffs_root / "std" / pkg
        try:
            if pkgdir.exists():
                shutil.rmtree(pkgdir)
            pkgdir.mkdir(parents=True)
            shutil.copy2(target, pkgdir / f"{pkg}.wuffs")
            print(f"\nRunning `wuffs gen` on std/{pkg} ...", flush=True)
            with wuffs_gen_lock(wuffs_root):
                proc = subprocess.run([wuffs_exe, "gen", "-langs", "c", f"std/{pkg}"],
                                      cwd=str(wuffs_root), env=env, capture_output=True, text=True)
                emitted = wuffs_root / "gen" / "c" / f"wuffs-std-{pkg}.c"
                if proc.returncode == 0:
                    if not emitted.exists():
                        # `wuffs gen` returned 0 but did not emit the expected package C
                        return subprocess.CompletedProcess(proc.args, 1, proc.stdout, f"expected generated package C not found: {emitted}")
                    shutil.move(str(emitted), str(pkg_c))
            return proc
        finally:
            if pkgdir.exists():
                shutil.rmtree(pkgdir, ignore_errors=True)

    result = unictest_compile.compile_once(gen_dir, gen)
    for name, text in (("wuffs gen stdout", result.stdout), ("wuffs gen stderr", result.stderr)):
        if text:
            print(f"--- {name} ---")
            print(text)
    return result, pkg, pkg_c


def compile_program(proj_dir, target_file, pkg, pkg_c, formats, wuffs_root):
    """The decode round-trip program of the formats, compiled once for all of their inputs."""
    exe = proj_dir / ("wuffs_rt.exe" if os.name == "nt" else "wuffs_rt")

    def build(proj_dir):
        main_c = proj_dir / "wuffs_rt_main.c"
        code = [MAIN_C_HEAD.replace("%PKG_C_PATH%", pkg_c.as_posix()).replace("%PKG_UPPER%", pkg.upper())]
        # the format argument is the name in the .bgn; the C names use the name in the code
        # (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044)
        names = [(f, unictest_names.generated_name(target_file, f)) for f in formats]
        code += [RUN_C_TEMPLATE.replace("%PKG%", pkg).replace("%FORMAT%", g) for _, g in names]
        code.append("\nint main(int argc, char* argv[]) {\n")
        code += [f'    if (argc > 1 && strcmp(argv[1], "{f}") == 0) return run_{g}(argc - 1, argv + 1);\n' for f, g in names]
        code.append('    fprintf(stderr, "no decode of the format %s\\n", argc > 1 ? argv[1] : "");\n    return 2;\n}\n')
        main_c.write_text("".join(code))
        print(f"\nCompiling the decode round-trip program of {len(formats)} format(s) ...", flush=True)
        # the package C includes ./wuffs-base.c, which is in gen/c
        return subprocess.run(["clang", "-O0", "-D_CRT_SECURE_NO_WARNINGS", f"-I{(wuffs_root / 'gen' / 'c').as_posix()}",
                               str(main_c), "-o", str(exe)], capture_output=True, text=True)

    return unictest_compile.compile_once(proj_dir, build), exe

if __name__ == "__main__":
    main()
