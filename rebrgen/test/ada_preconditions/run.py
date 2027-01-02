#!/usr/bin/env python3
"""The preconditions that ebm2ada writes for the functions of a format: what has to be there for the
fields that a function reads for sure. Each is compared with its text, and called with a value that
has the field and with one that does not. This is done with --no-function-check, where every function
is a function of Ada, and without it, where a function that reads what may not be there fails instead.

And what has no precondition does not raise an exception when what it reads is not there: Has_X is False,
Set_X is not done, an encode or a decode that needs a state fails (EMPTY).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/ada_preconditions/run.py [--keep]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", ROOT / "tool"))

# function -> its precondition with --no-function-check
EXPECTED = {
    "Read_X": "Has_X (Self)",
    "Always": "Has_V (Self)",
    "In_Branch": "(if Self.Flag = 1 then Has_V (Self))",
    "After_Return": "(if not (Self.Flag /= 1) then Has_V (Self))",
    "In_Match": "(if Self.Flag = 1 then Has_V (Self))",
    "Right_Of_And": "(if Self.Flag = 1 then Has_V (Self))",
    "In_Choice": "(if Self.Flag = 1 then Has_V (Self))",
    "Sum": "Has_List (Self)",
    "By_Parameter": "(if Read then Has_V (Self))",
    "By_Variable": None,  # the condition is a local variable: the precondition of Get_V fails in it
    "Calls": "(if Self.Flag = 1 then Has_V (Self)) and then Has_V (Self)",
    "Of_Inner": "Has_X (Self.Inner)",
    "Nothing": None,
}
# The functions that read a field where its branch may not be the one in use (ADR 0057): a procedure
# that gives the failure to its caller. What is left to need is that the value has the branch that its
# Flag says. The others are as with --no-function-check.
FLAG = "(if not (not (if Self.{} = 1 then True else False)) then {} (Self))"
CAN_FAIL = {
    "Read_X": FLAG.format("Kind", "Has_X"),
    "Always": FLAG.format("Flag", "Has_V"),
    "Sum": FLAG.format("Flag", "Has_List"),
    "By_Parameter": "(if Read and then (not (not (if Self.Flag = 1 then True else False))) then Has_V (Self))",
    "By_Variable": None,
    "Calls": "(if Self.Flag = 1 then Has_V (Self))",
    "Of_Inner": None,
}
# (call, result with the fields, with Flag = 0, with Flag = 1 but without the branch), with --no-function-check
CALLS = [
    ("Always (N)", "5", "precondition", "precondition"),
    ("In_Branch (N)", "5", "0", "precondition"),
    ("After_Return (N)", "5", "0", "precondition"),
    ("In_Match (N)", "5", "7", "precondition"),
    ("In_Choice (N)", "5", "9", "precondition"),
    ("Sum (N)", "6", "precondition", "precondition"),
    ("By_Parameter (N, True)", "5", "precondition", "precondition"),
    ("By_Parameter (N, False)", "0", "0", "0"),
    ("By_Variable (N, 1)", "5", "precondition", "precondition"),
    ("By_Variable (N, 2)", "0", "0", "0"),
    ("Calls (N)", "5", "precondition", "precondition"),
    ("Of_Inner (N)", "8", "precondition", "precondition"),
    ("Nothing (N)", "1", "0", "1"),
]
# the calls that fail, without an exception, instead of the precondition above: with Flag = 0, with Flag = 1
# (Inner.Kind is 0 in both)
FAILURES = {
    "Always (N)": ("Needs.v", None),
    "Sum (N)": ("Needs.list", None),
    "By_Parameter (N, True)": ("Needs.v", None),
    "By_Variable (N, 1)": ("Needs.v", None),
    "Calls (N)": ("Needs.v", None),
    "Of_Inner (N)": ("Inner.x", "Inner.x"),
}

# example -> variables, and calls with a value that nothing was put into
EMPTY = {
    "quic_frame": (
        "S : StreamFrame; V : VarInt;",
        {
            "Has_Offset (S)": "FALSE",
            "Has_Data (S)": "FALSE",
            "Set_Offset (S, V, Done)": "FALSE",
        },
    ),
    "elf": (
        "E : ELF;",
        {"Has_Program_Headers (E)": "FALSE"},
    ),
    "http3": (
        "D : DataFrame; F : FrameBody; Output : Bgn.Byte_Vector;",
        {
            "Encode (D, Output, St)": "BAD_VALUE DataFrame: a value of the state that it needs is not there",
            "Decode (D, Data, Input, St)": "INVALID DataFrame: a value of the state that it needs is not there",
            "Encode (F, Output, St)": "BAD_VALUE FrameBody: a value of the state that it needs is not there",
            "Decode (F, Data, Input, St)": "INVALID FrameBody: a value of the state that it needs is not there",
            "Has_Data (F)": "FALSE",
        },
    ),
}


def generate(work: pl.Path, source: pl.Path, package: str, *options: str) -> None:
    sp.run([TOOLS / "ebmgen", *options, "-i", source, "-o", work / "x.ebm"], check=True, capture_output=True, cwd=ROOT)
    sp.run([TOOLS / "ebm2ada", "-i", work / "x.ebm", f"--package-name={package}", "-o", work / "x.ada"], check=True, capture_output=True, cwd=ROOT)
    sp.run(["gnatchop", "-gnat2022", "-q", "-w", "x.ada"], check=True, cwd=work)


def run_ada(work: pl.Path) -> list[str]:
    sp.run(["gnatmake", "-q", "-gnat2022", "-gnata", "main.adb"], check=True, cwd=work)
    out = sp.run([work / "main"], check=True, capture_output=True, text=True, timeout=60).stdout
    return [line.strip() for line in out.splitlines()]


def compare(lines: list[str], expected: list[tuple[str, str]]) -> int:
    failed = 0
    if len(lines) != len(expected):
        failed += 1
        print(f"{len(lines)} results for {len(expected)} calls")
    for got, (name, result) in zip(lines, expected):
        if got != result:
            failed += 1
            print(f"{name}: {got}\n    expected: {result}")
    return failed


def empty_values(work: pl.Path, source: str) -> int:
    here = work / source
    here.mkdir()
    generate(here, ROOT.parent / "example" / f"{source}.bgn", "Example")
    variables, calls = EMPTY[source]
    blocks = ""
    for call in calls:
        if call.startswith("Has_"):
            shown = f"Put_Line (Boolean'Image ({call}));"
        elif "Done" in call:
            shown = f"{call}; Put_Line (Done'Image);"
        else:
            shown = f"{call}; Put_Line (St.Kind'Image & ' ' & Bgn.Image (St));"
        blocks += f"""
   begin
      {shown}
   exception
      when E : others => Put_Line (Ada.Exceptions.Exception_Name (E) & ": " & Ada.Exceptions.Exception_Message (E));
   end;
"""
    (here / "main.adb").write_text(f"""pragma Warnings (Off);
with Ada.Text_IO; use Ada.Text_IO;
with Ada.Exceptions;
with Bgn;
with Example; use Example;
procedure Main is
   Data  : constant Bgn.Bytes := [0 => 1, 1 => 5];
   Input : Bgn.Cursor := Bgn.Start (Data);
   St    : Bgn.Status;
   Done  : Boolean;
   {variables}
begin
{blocks}
end Main;
""")
    return compare(run_ada(here), [(f"{source}: {call}", result) for call, result in calls.items()])


def functions(work: pl.Path, checked: bool) -> tuple[int, int]:
    """how many checks failed, and how many calls there were"""
    here = work / ("checked" if checked else "unchecked")
    here.mkdir()
    generate(here, HERE / "needs.bgn", "Needs_Of", *([] if checked else ["--no-function-check"]))
    spec = " ".join((here / "needs_of.ads").read_text().split())
    failed = 0
    for name, expected in EXPECTED.items():
        declaration = rf"function {name} \([^)]*\) return [\w.]+"
        if checked and name in CAN_FAIL:
            declaration = rf"procedure {name} \([^)]*; Result : out [\w.]+; St : out Bgn\.Status\)"
            expected = CAN_FAIL[name]
        found = re.search(rf"{declaration}( with Pre => ([^;]*))?;", spec)
        got = found[2] if found else "no such declaration"
        if got != expected:
            failed += 1
            print(f"{here.name}: {name}: {got}\n    expected: {expected}")

    def shown(call: str) -> str:
        if checked and call.split()[0] in CAN_FAIL:
            return f"{call[:-1]}, Result, St); Put_Line (if St.Ok then Result'Image else St.Kind'Image & ' ' & Bgn.Image (St));"
        return f"Put_Line (Bgn.U8'Image ({call}));"

    block = "".join(
        f"""
   begin
      {shown(call)}
   exception
      when E : others => Put_Line (Why (E));
   end;
"""
        for call, *_ in CALLS
    )
    (here / "main.adb").write_text(f"""with Ada.Text_IO; use Ada.Text_IO;
with Ada.Exceptions; use Ada.Exceptions;
with System.Assertions;
with Bgn;
with Needs_Of; use Needs_Of;
procedure Main is
   Data   : constant Bgn.Bytes := [0 => 1, 1 => 5, 2 => 3, 3 => 1, 4 => 2, 5 => 3, 6 => 1, 7 => 8];
   Input  : Bgn.Cursor := Bgn.Start (Data);
   St     : Bgn.Status;
   Result : Bgn.U8;
   N      : Needs;
   Empty  : Needs;
   function Why (E : Exception_Occurrence) return String is
     (if Exception_Identity (E) = System.Assertions.Assert_Failure'Identity then "precondition"
      else Exception_Information (E));
begin
   Decode (N, Data, Input, St);
   if not St.Ok then
      Put_Line (Bgn.Image (St));
   end if;
{block}
   N := Empty;
{block}
   N.Flag := 1;
{block}
end Main;
""")
    expected = []
    for i, what in enumerate(("with the fields", "Flag = 0", "Flag = 1 without the branch")):
        for call, *results in CALLS:
            failure = FAILURES[call][i - 1] if checked and i and call in FAILURES else None
            expected.append((f"{here.name}: {call}, {what}", f"INVALID {failure}: not present" if failure else results[i]))
    return failed + compare(run_ada(here), expected), len(expected)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="ada_preconditions_"))
    try:
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            results = list(pool.map(lambda checked: functions(work, checked), (False, True)))
            failed = sum(wrong for wrong, _ in results)
            failed += sum(pool.map(lambda source: empty_values(work, source), EMPTY))
        print("failed" if failed else f"{len(EXPECTED)} functions and {sum(calls for _, calls in results)} calls, {sum(len(calls) for _, calls in EMPTY.values())} with nothing in the value: all passed")
        return 1 if failed else 0
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
