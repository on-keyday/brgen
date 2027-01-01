#!/usr/bin/env python3
"""Runs the examples of the OCaml output (web/doc/content/docs/rebrgen/ocaml_output.md) as they are written.

The .bgn between `<!-- ocaml_bgn begin -->` and its end is generated as frame.ml, and the code between
`<!-- ocaml_example begin -->` and its end (reader.ml) reads a stream cut at every place. What the page says of
decode, encode and the errors is checked, too.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/ocaml_doc/run.py [--keep]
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
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "ocaml_output.md"

MAIN = r"""
open Frame

let a = { (Message.create ()) with kind = Kind.text; length = 5; body = Bytes.of_string "hello" }
let b = { (Message.create ()) with kind = Kind.number; length = 4; body = Bytes.of_string "\001\002\003\004" }
let x = Message.encode_exn a
let y =
  let o = Buffer.create 16 in
  Buffer.add_string o "head";
  assert (Message.encode_to o b = Ok ());
  let s = Buffer.contents o in
  assert (String.sub s 0 4 = "head");
  String.sub s 4 (String.length s - 4)
let stream = x ^ y ^ x

let () =
  assert (Message.decode (x ^ "rest") = Ok (a, String.length x));
  assert (Message.decode ~pos:4 ("rest" ^ x) = Ok (a, 4 + String.length x));
  (match Message.decode "\001\000\005h" with
   | Error e ->
       assert (e = { Bgn.kind = `Short_input; path = "Message.body"; offset = 3; needed = 4; message = "Message.body: input ends: 5 bytes needed, 1 left" });
       assert (Bgn.to_string e = "Message.body: input ends: 5 bytes needed, 1 left (short-input, at offset 3)")
   | Ok _ -> assert false);
  (* the offset is from the start of the input, with ~pos too *)
  (match Message.decode ~pos:2 "xx\001\000\005h" with
   | Error e -> assert (e.offset = 5 && e.needed = 4)
   | Ok _ -> assert false);
  (match Message.decode "\002\000\005hello" with
   | Error e -> assert (e.kind = `Invalid && e.path = "Message.length" && e.offset = -1 && e.needed = 0)
   | Ok _ -> assert false);
  (match Message.encode { a with length = 4 } with
   | Error e -> assert (e.kind = `Value && e.offset = -1)
   | Ok _ -> assert false);
  (match Message.encode { a with length = 0x10000 } with
   | Error e -> assert (e.kind = `Value && e.path = "Message.length")
   | Ok _ -> assert false);
  (match Message.decode_exn "\002\000\005hello" with
   | exception Bgn.Failed e -> assert (e.kind = `Invalid)
   | _ -> assert false);
  (match Message.decode "\009\000\000" with
   | Ok (m, 3) -> assert (m.kind = 9)
   | _ -> assert false);
  (* the bytes that are decoded are not shared with other values *)
  (match Message.decode x with
   | Ok (m, _) -> Bytes.set m.body 0 'j'; assert (Bytes.to_string a.body = "hello")
   | Error _ -> assert false);
  for size = 1 to String.length stream do
    let r = Reader.create () in
    let got = ref [] in
    let pos = ref 0 in
    while !pos < String.length stream do
      let n = min size (String.length stream - !pos) in
      (match Reader.feed r (String.sub stream !pos n) with
       | Ok m -> got := !got @ m
       | Error e -> failwith e);
      pos := !pos + n
    done;
    assert (!got = [ a; b; a ]);
    assert (r.kept = "" && r.size = 1)
  done;
  (match Reader.feed (Reader.create ()) "\002\000\005hello" with
   | Error e -> assert (String.length e > 7 && String.sub e 0 7 = "Message")
   | Ok _ -> assert false);
  (* a message that is not all there is kept *)
  (match Reader.feed (Reader.create ()) "\001\255\255" with
   | Ok [] -> ()
   | _ -> assert false);
  print_endline "all passed"
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("ocaml_bgn", "ocaml_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="ocaml_doc_"))
    try:
        (work / "frame.bgn").write_text(parts["ocaml_bgn"], encoding="utf-8")
        (work / "reader.ml").write_text(parts["ocaml_example"], encoding="utf-8")
        (work / "main.ml").write_text(MAIN, encoding="utf-8")
        sp.run([TOOLS / "ebmgen", "-i", work / "frame.bgn", "-o", work / "frame.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2ocaml", "-i", work / "frame.ebm", "-o", work / "frame.ml"], check=True, capture_output=True)
        # the generated file and the example are compiled with the warnings of the dev profile of dune as errors;
        # the test itself is not
        dune_dev = ["-w", "@1..3@5..28@30..39@43@46..47@49..57@61..62@67@69@40-41-42-44-45-48-58-59-60-66-70", "-strict-sequence"]
        commands = [
            ["ocamlfind", "ocamlopt", *dune_dev, "-c", "frame.ml", "reader.ml"],
            ["ocamlfind", "ocamlopt", "-w", "-40-41-42", "-c", "main.ml"],
            ["ocamlfind", "ocamlopt", "frame.cmx", "reader.cmx", "main.cmx", "-o", "main"],
            ["./main"],
        ]
        for command in commands:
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
