#!/usr/bin/env python3
# Test logic for ebm2php
import sys
import os
import subprocess
import shutil

import unictest_names
import unictest_report


# The interpreter: php on PATH, else the path in the environment variable PHP
def find_php():
    found = shutil.which("php")
    if found:
        return found
    return os.environ.get("PHP")


# A warning or a notice (an undefined index, a deprecated conversion) is an error here
HARNESS = r"""<?php
declare(strict_types=1);
set_error_handler(function (int $no, string $msg, string $file, int $line) {
    throw new \ErrorException($msg, 0, $no, $file, $line);
});
[, $target_path, $input_path, $output_path, $format_name] = $argv;
$before = get_declared_classes();
require $target_path;
$class = null;
foreach (array_diff(get_declared_classes(), $before) as $c) {
    $parts = explode('\\', $c);
    if (end($parts) === $format_name) {
        $class = $c;
        break;
    }
}
if ($class === null) {
    fwrite(STDERR, "the file has no format $format_name\n");
    exit(1);
}
// the kind of a BgnError (ADR 0074), which is in the namespace of the file
function kind_of(\Throwable $e): string
{
    return $e instanceof \RuntimeException && method_exists($e, 'kind') ? $e->kind() . ': ' : '';
}
$data = file_get_contents($input_path);
try {
    $object = $class::decode($data);
} catch (\Throwable $e) {
    fwrite(STDERR, "Decode error: " . kind_of($e) . $e . "\n");
    exit(10);
}
try {
    $encoded = $object->encode();
} catch (\Throwable $e) {
    fwrite(STDERR, "Encode error: " . kind_of($e) . $e . "\n");
    exit(20);
}
file_put_contents($output_path, $encoded);
"""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    php_bin = find_php()
    if php_bin is None:
        unictest_report.fail("run", "no php on PATH and PHP is not set", code=1)
        sys.exit(1)

    lint = subprocess.run([php_bin, "-l", TEST_TARGET_FILE], capture_output=True, text=True)
    if lint.returncode != 0:
        print(lint.stdout)
        print(lint.stderr)
        unictest_report.fail("compile", lint.stdout + lint.stderr, code=lint.returncode)
        sys.exit(lint.returncode)

    test_script = "test_harness.php"
    with open(test_script, "w", encoding="utf-8") as f:
        f.write(HARNESS)

    # the name in the code may differ from the one of the .bgn (Int_ for Int)
    class_name = unictest_names.generated_name(TEST_TARGET_FILE, TEST_TARGET_FORMAT)
    args = [os.path.abspath(TEST_TARGET_FILE), INPUT_FILE, OUTPUT_FILE, class_name]
    print(f"\nRunning test harness: {php_bin} {test_script} {' '.join(args)}", flush=True)
    proc = subprocess.run(
        [php_bin, "-d", "error_reporting=E_ALL", "-d", "display_errors=stderr", "-d", "zend.assertions=1", test_script, *args],
        capture_output=True,
        text=True,
    )

    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    if proc.returncode != 0:
        print(f"Test script failed with exit code {proc.returncode}")
        # The harness prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
