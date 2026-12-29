#!/usr/bin/env python3
"""Runs the examples of the Elixir output (web/doc/content/docs/rebrgen/elixir_output.md) as they are written.

The .bgn between `<!-- elixir_bgn begin -->` and its end is generated with the module name of the page, and the
code between `<!-- elixir_example begin -->` and its end reads a stream cut at every place. What the page says of
decode, encode, the errors, the memory of the input and --copy-bytes is checked, too.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/elixir_doc/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "elixir_output.md"

MAIN = r"""
import ExUnit.Assertions
alias MyApp.Frame.Message
alias MyApp.Reader

a = %{Message.new() | kind: :text, length: 5, body: "hello"}
b = %{Message.new() | kind: :number, length: 4, body: <<1, 2, 3, 4>>}
{:ok, x} = Message.encode(a)
{:ok, y} = Message.encode_to_iodata(b)
stream = IO.iodata_to_binary([x, y, x])
assert {:ok, ^a, "rest"} = Message.decode(x <> "rest")
assert {:error, %MyApp.Frame.Error{kind: :short_input, path: "Message.body", offset: 3, needed: 4, message: "Message.body: input ends: 5 bytes needed, 1 left"} = short} = Message.decode(<<1, 5::16, "h">>)
assert Exception.message(short) == short.message
assert {:error, %{kind: :invalid, path: "Message.length", offset: nil, needed: nil}} = Message.decode(<<2, 5::16, "hello">>)
assert {:error, %{kind: :value, offset: nil}} = Message.encode(%{a | length: 4})
assert {:error, %{kind: :value, path: "Message.length"}} = Message.encode(%{a | length: 0x10000})
assert {:ok, %{kind: 9}, ""} = Message.decode(<<9, 0::16>>)

for size <- 1..byte_size(stream) do
  parts = Enum.chunk_every(:binary.bin_to_list(stream), size) |> Enum.map(&:binary.list_to_bin/1)
  {messages, rest} = Enum.reduce(parts, {[], Reader.new()}, fn part, {messages, rest} ->
    {:ok, new, rest} = Reader.feed(rest, part)
    {messages ++ new, rest}
  end)
  assert {messages, rest} == {[a, b, a], {"", 1}}
end
assert {:error, "Message" <> _} = Reader.feed(Reader.new(), <<2, 5::16, "hello">>)

# how much memory a body keeps: that of the input, or its own
packet = fn size -> <<1, size::16, :binary.copy("x", size)::binary, :binary.copy("y", 65_536)::binary>> end
held = fn decode, size -> {:ok, m, _} = decode.(packet.(size)); :binary.referenced_byte_size(m.body) end
assert held.(&Message.decode/1, 65) > 65_536
assert held.(&Message.decode/1, 64) == 64
assert held.(&Copy.Message.decode/1, 65) == 65
IO.puts("all passed")
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("elixir_bgn", "elixir_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="elixir_doc_"))
    try:
        (work / "frame.bgn").write_text(parts["elixir_bgn"], encoding="utf-8")
        (work / "reader.ex").write_text(parts["elixir_example"], encoding="utf-8")
        (work / "main.exs").write_text(MAIN, encoding="utf-8")
        sp.run([TOOLS / "ebmgen", "-i", work / "frame.bgn", "-o", work / "frame.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2elixir", "-i", work / "frame.ebm", "--module-name=MyApp.Frame", "-o", work / "frame.ex"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2elixir", "-i", work / "frame.ebm", "--module-name=Copy", "--copy-bytes", "-o", work / "copy.ex"], check=True, capture_output=True)
        for command in (["elixirc", "--warnings-as-errors", "frame.ex", "copy.ex", "reader.ex"], ["elixir", "main.exs"]):
            r = sp.run(command, cwd=work, capture_output=True, text=True)
            if r.returncode != 0:
                print(f"{' '.join(command)} failed\n{(r.stdout + r.stderr)[-3000:]}")
                return 1
        print(r.stdout.strip())
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
