#!/usr/bin/env python3
"""Two files of ebm2php in one namespace.

Every file that ebm2php writes has the runtime classes (Bgn, BgnReader, BgnWriter); the first file
of a namespace that is loaded declares them, and the next ones use them. This generates two
formats into the same namespace, loads both files in one PHP process and decodes and encodes with
each. It also loads one of them into another namespace next to them.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/php_two_files/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

# (source, format, hex of an input that the format decodes and encodes again)
SOURCES = [
    ("src/test/simple_vector.bgn", "SimpleVector", "02" + "0001" + "0002"),
    ("src/test/websocket.bgn", "WebSocketFrame", "8105" + "48656c6c6f"),
]

MAIN = r"""<?php
declare(strict_types=1);
set_error_handler(function (int $no, string $msg, string $file, int $line) {
    throw new \ErrorException($msg, 0, $no, $file, $line);
});
require __DIR__ . '/a.php';
require __DIR__ . '/b.php';
require __DIR__ . '/c.php';
$failed = 0;
foreach ([['Brgen\\%s', '%s'], ['Brgen\\%s', '%s'], ['Other\\%s', '%s']] as [$class, $hex]) {
    $data = hex2bin($hex);
    $object = $class::decode($data);
    $encoded = $object->encode();
    $ok = $encoded === $data;
    echo ($ok ? 'ok   ' : 'FAIL '), $class, ' ', $hex, ' -> ', bin2hex($encoded), "\n";
    $failed += $ok ? 0 : 1;
}
echo 'BgnReader is declared by ', (new \ReflectionClass('Brgen\\BgnReader'))->getFileName(), "\n";
exit($failed === 0 ? 0 : 1);
"""


def tool(name: str) -> str:
    return str(WORK_DIR / "tool" / (name + (".exe" if sys.platform == "win32" else "")))


def generate(source: str, out: pl.Path, extra: list) -> None:
    ebm = out.with_suffix(".ebm")
    sp.check_call([tool("ebmgen"), "-i", str(WORK_DIR / source), "-o", str(ebm)], stdout=sp.DEVNULL)
    with open(out, "wb") as f:
        sp.check_call([tool("ebm2php"), "-i", str(ebm), *extra], stdout=f)
    ebm.unlink()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    php = shutil.which("php") or os.environ.get("PHP")
    if php is None:
        print("no php on PATH and PHP is not set")
        return 1
    work = pl.Path(tempfile.mkdtemp(prefix="php_two_files_"))
    try:
        (a_src, a_fmt, a_hex), (b_src, b_fmt, b_hex) = SOURCES
        generate(a_src, work / "a.php", [])
        generate(b_src, work / "b.php", [])
        generate(b_src, work / "c.php", ["--namespace", "Other"])
        (work / "main.php").write_text(MAIN % (a_fmt, a_hex, b_fmt, b_hex, b_fmt, b_hex))
        proc = sp.run([php, str(work / "main.php")], capture_output=True, text=True)
        print(proc.stdout, end="")
        print(proc.stderr, end="", file=sys.stderr)
        return proc.returncode
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
