#!/usr/bin/env python3
"""What the Ada code of ebm2ada reports when a decode or an encode fails (ADR 0074): the kind, and
the text of Bgn.Image. The first cases are those of test/c_error_info, with its probe.bgn; those
of ranges.bgn are inputs that end in a range, or before it. The example of the web document
(ada_output.md) is run, too.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/ada_errors/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
DOC = ROOT.parent / "web/doc/content/docs/rebrgen/ada_output.md"
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", ROOT / "tool"))

# (format, input, result)
PROBE = [
    ("Item", "00", "Short_Input Item.length: input ends: 1 byte needed at offset 1, 0 left"),
    ("Item", "0046", "Invalid Item.length: check failed: length <= 63"),
    ("Item", "000261", "Short_Input Item.data: input ends: 2 bytes needed at offset 2, 1 left"),
    ("Msg", "0100", "Short_Input Item.length: input ends: 1 byte needed at offset 2, 0 left"),
    ("Label", "40", "Invalid Label.decode: unexpected label"),
    ("Item", "00026162", "ok"),
]
RANGES = [
    ("InRange", "0400010002", "ok"),
    ("InRange", "04000100", "Short_Input InRange.p: input ends: 4 bytes needed at offset 1, 3 left"),
    ("InRange", "03000100", "Invalid Pair.b: input ends: 2 bytes needed at offset 3, 1 left"),
    ("InRangeOfRange", "050400010002", "ok"),
    ("InRangeOfRange", "0504000100", "Short_Input "),
    ("InRangeOfRange", "0404000100", "Invalid "),
    ("InRangeOfRange", "0403000100", "Invalid Pair.b: "),
    ("OfBytes", "03000100", "Invalid Pair.b: "),
    ("OfBytes", "04000100", "Short_Input OfBytes.data: input ends: 4 bytes needed at offset 1, 3 left"),
    ("OfRest", "000100", "Short_Input Pair.b: "),
    ("OfRestInRange", "03000100", "Invalid Pair.b: "),
    ("AtOffset", "040200010002", "ok"),
    ("AtOffset", "0402000100", "Short_Input "),
    ("AtOffset", "0302000100", "Invalid Pair.b: "),
    ("AtOffsetToEnd", "01000100", "Short_Input Pair.b: "),
    # an offset counts from the start of the whole input, also in a range
    ("AtOffsetInRange", "02040300010002", "ok"),
    ("AtOffsetInRange", "020403000100", "Short_Input "),
    ("AtOffsetInRange", "020303000100", "Invalid Pair.b: "),
    ("AtOffsetToEndInRange", "010200010002", "ok"),
    ("AtOffsetToEndInRange", "0102000100", "Short_Input Pair.b: "),
    ("Tail", "01", "Short_Input Tail.body: Input is too short for the fields after the array: 2 bytes needed at offset 0, 1 left"),
    ("Tail", "0102", "ok"),
    ("TailInRange", "0207", "Short_Input TailInRange.t: input ends: 2 bytes needed at offset 1, 1 left"),
    ("TailInRange", "010707", "Invalid Tail.body: Input is too short for the fields after the array: 2 bytes needed at offset 1, 1 left"),
    ("TailCount", "000000000000000301", "Short_Input TailCount.body: Input is too short for the fields after the array: 3 bytes needed at offset 8, 1 left"),
    # more than a U64 has
    ("TailCount", "ffffffffffffffff01", "Short_Input TailCount.body: Input is too short for the fields after the array: 18446744073709551615 bytes needed at offset 8, 1 left"),
]
ENCODE = """
      declare
         Item : Probe.Item;
      begin
         Item.Length := 70;
         Probe.Encode (Item, Output, St);
         Report ("length > 63");
         Item.Length := 2;
         Item.Data := Bgn.Byte_Vectors.To_Vector ([1, 2, 3]);
         Probe.Encode (Item, Output, St);
         Report ("a vector that is longer than its length");
      end;
      declare
         Self : Casts.UnionOfOther;
         Done : Boolean;
      begin
         Casts.Set_A (Self, (Kind => 2, Arm_2 => <>), Done);
         St := Bgn.Success;
         Report ("a setter with the value of another arm " & Done'Image);
         Casts.Set_A (Self, (Kind => 1, Arm_1 => <>), Done);
         Report ("a setter with the value of the arm " & Done'Image);
      end;
"""
ENCODED = [
    ("length > 63", "Bad_Value Item.length: check failed: length <= 63"),
    ("a vector that is longer than its length", "Bad_Value Item.data: check failed: data.length == length"),
    ("a setter with the value of another arm FALSE", "ok"),
    ("a setter with the value of the arm TRUE", "ok"),
]


def doc_example(work: pl.Path) -> bool:
    """The example of the web document: it is built and run, and prints what the document says."""
    text = DOC.read_text()
    part = {}
    for name in ("bgn", "adb", "out"):
        block = text.split(f"<!-- ada_example.{name} begin -->")[1].split(f"<!-- ada_example.{name} end -->")[0]
        part[name] = block.split("```", 1)[1].split("\n", 1)[1].rsplit("```", 1)[0]
    work.mkdir()
    (work / "packet.bgn").write_text(part["bgn"])
    (work / "main.adb").write_text(part["adb"])
    sp.run([TOOLS / "ebmgen", "-i", work / "packet.bgn", "-o", work / "packet.ebm"], check=True, capture_output=True, cwd=ROOT)
    sp.run([TOOLS / "ebm2ada", "-i", work / "packet.ebm", "--package-name=Packets", "-o", work / "packets.ada"], check=True, capture_output=True, cwd=ROOT)
    sp.run(["gnatchop", "-gnat2022", "-q", "-w", "packets.ada"], check=True, cwd=work)
    sp.run(["gnatmake", "-q", "-gnat2022", "-gnata", "main.adb"], check=True, cwd=work)
    got = sp.run([work / "main"], check=True, capture_output=True, text=True, timeout=60).stdout
    if got != part["out"]:
        print(f"the example of {DOC.name} prints:\n{got}    expected:\n{part['out']}")
    return got == part["out"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="ada_errors_"))
    try:
        for source, package, flags in ((ROOT / "test/c_error_info/probe.bgn", "Probe", []), (HERE / "ranges.bgn", "Ranges", ["--no-runtime"]), (ROOT / "src/test/union_property_cast.bgn", "Casts", ["--no-runtime"])):
            ebm = work / f"{package}.ebm"
            sp.run([TOOLS / "ebmgen", "-i", source, "-o", ebm], check=True, capture_output=True, cwd=ROOT)
            code = sp.run([TOOLS / "ebm2ada", "-i", ebm, f"--package-name={package}", *flags], check=True, capture_output=True, cwd=ROOT).stdout
            (work / f"{package}.ada").write_bytes(code)
            sp.run(["gnatchop", "-gnat2022", "-q", "-w", f"{package}.ada"], check=True, cwd=work)
        decodes = "".join(
            f"""
      declare
         Object : {package}.{name};
         Data   : constant Bgn.Bytes := [{", ".join(f"{i} => 16#{b:02x}#" for i, b in enumerate(bytes.fromhex(data)))}];
         Input  : Bgn.Cursor := Bgn.Start (Data);
      begin
         {package}.Decode (Object, Data, Input, St);
         Report ("{name} {data}");
      end;
"""
            for package, cases in (("Probe", PROBE), ("Ranges", RANGES))
            for name, data, _ in cases
        )
        (work / "main.adb").write_text(f"""with Ada.Text_IO;
with Bgn;
with Probe;
with Ranges;
with Casts;
procedure Main is
   use type Bgn.Error_Kind;
   St     : Bgn.Status;
   Output : Bgn.Byte_Vector;

   procedure Report (Name : String) is
      Kind : constant String := St.Kind'Image;
   begin
      if St.Ok /= (St.Kind = Bgn.None) then
         Ada.Text_IO.Put_Line (Name & "|Ok and Kind do not agree");
      else
         Ada.Text_IO.Put_Line (Name & "|" & (if St.Ok then "" else Kind & " ") & Bgn.Image (St));
      end if;
   end Report;
begin
{decodes}{ENCODE}end Main;
""")
        sp.run(["gnatmake", "-q", "-gnat2022", "-gnata", "main.adb"], check=True, cwd=work)
        lines = sp.run([work / "main"], check=True, capture_output=True, text=True, timeout=60).stdout.splitlines()
        expected = [(f"{name} {data}", result) for name, data, result in PROBE + RANGES] + ENCODED
        failed = len(lines) != len(expected)
        for line, (name, result) in zip(lines, expected):
            got_name, _, got = line.partition("|")
            # a result that ends with a space is the start of one
            if result.endswith(" "):
                same = got.lower().startswith(result.lower())
            else:
                kind, _, text = result.partition(" ")
                same = got == result or got == f"{kind.upper()} {text}"
            if got_name != name or not same:
                failed = True
                print(f"{name}: {got}\n    expected: {result}")
        failed |= not doc_example(work / "doc")
        print("failed" if failed else f"{len(expected)} cases and the example of the document: all passed")
        return 1 if failed else 0
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
