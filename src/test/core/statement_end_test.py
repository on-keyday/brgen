#!/usr/bin/env python3
"""What may come after a statement that ends with its keyword: `return`, `break`, `continue`, and a
range without an end.

Usage: statement_end_test.py <src2json or nast_dump>

Each statement is parsed with every ending (the end of the line, a comment, spaces, blank lines, the
end of the file), and the tree has to be the same as with the plain end of the line. What neither parser
takes has to be an error.
"""
import os
import re
import subprocess
import sys
import tempfile

HEAD = "format A:\n    a :u8\n"
# name -> (the source to the statement, the source after its line)
STATEMENTS = {
    "return in an if": (HEAD + "    if a == 0:\n        return", "    b :u8\n"),
    "return at the end of a fn": (HEAD + "    fn f():\n        return", "    b :u8\n"),
    "return at the end of a format": (HEAD + "    fn f():\n        return", "format B:\n    b :u8\n"),
    "return with a statement after it": (HEAD + "    fn f():\n        return", "        x := 1\n"),
    "return in an arm": (HEAD + "    match a:\n        0 => return", "        .. => b :u8\n"),
    "return in the last arm": (HEAD + "    match a:\n        0 => b :u8\n        .. => return", "    c :u8\n"),
    "return with a value": (HEAD + "    fn f() -> u8:\n        return a", "    b :u8\n"),
    "break": (HEAD + "    fn f():\n        for:\n            break", "    b :u8\n"),
    "break with a statement after it": (HEAD + "    fn f():\n        for:\n            break", "            x := 1\n"),
    "continue": (HEAD + "    fn f():\n        for:\n            continue", "    b :u8\n"),
    "a range without an end": (HEAD + "    fn f():\n        x := 1..", "    b :u8\n"),
    "error": (HEAD + '    if a == 0:\n        error("x")', "    b :u8\n"),
    "a field": (HEAD + "    c :u8", "    b :u8\n"),
}
# a range without a start is not the operand of another operator
REFUSED = {
    "x := ..": HEAD + "    x := ..\n",
    "x := ..5": HEAD + "    x := ..5\n",
    "a == ..": HEAD + "    a == ..\n",
    "1 + ..": HEAD + "    x := 1 + ..\n",
}
ENDINGS = {
    "a line": "\n", "a comment": " # c\n", "a comment without a space": "# c\n", "a comment on the next line": "\n        # c\n",
    "a comment at the first column": "\n# c\n", "blank lines": "\n\n\n", "spaces": "   \n", "a CRLF line": "\r\n", "a comment and CRLF": " # c\r\n",
}
AT_END = {"the end of the file": "", "spaces at the end of the file": "   ", "a comment at the end of the file": " # c"}


def main():
    tool = sys.argv[1]
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "end.bgn")

        def tree(source):
            """The kinds and the names of the nodes in order, or None for an error."""
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(source)
            r = subprocess.run([tool, path], capture_output=True, timeout=60)
            out = r.stdout.decode("utf-8", errors="replace")
            # nast_dump gives a tree with the errors in "diagnostics"
            if r.returncode != 0 or re.search(r'"(?:success|ok|warn)": ?false', out):
                return None
            return re.findall(r'"(?:node_type|type|kind|ident|identifier)": ?"([^"]*)"', out)

        for name, (before, after) in STATEMENTS.items():
            for endings, rest in ((ENDINGS, after), (AT_END, "")):
                want = tree(before + "\n" + rest)
                if not want:
                    failures.append(f"{name}: not parsed with a plain end of the line")
                    continue
                for ending, text in endings.items():
                    got = tree(before + text + rest)
                    if got != want:
                        failures.append(f"{name}, {ending}: {'error' if got is None else 'another tree'}")
        for name, source in REFUSED.items():
            if tree(source) is not None:
                failures.append(f"{name}: not refused")
    for f in failures:
        print("FAIL:", f)
    print(f"{len(STATEMENTS)} statements, {len(ENDINGS) + len(AT_END)} endings, {len(REFUSED)} refused: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
