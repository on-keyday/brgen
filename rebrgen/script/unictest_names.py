"""The name that the generated code has for a format.

A generator may write a format under another name than the one of the .bgn: a name that is a
type of the language (Int, String, Option, Set, ...) gets a mark (Int_). The generator lists the
names in test_info.json as "type_names" (the name in the .bgn -> the name in the code), and a
harness that writes code calling the format takes the name from there.
"""

import json
import pathlib as pl
import re


def generated_name(target_file, format_name: str) -> str:
    """The name of format_name in the code of target_file, or format_name if the list has none."""
    info = pl.Path(target_file).parent / "test_info.json"
    try:
        names = json.loads(info.read_text(encoding="utf-8")).get("type_names", {})
    except (OSError, ValueError):
        return format_name
    return names.get(format_name, format_name)


def names_in_code(code: str, formats) -> dict:
    """type_names for a generator that writes no test_info.json (nast2go, nast2ts): the name in the
    code of each format, found in the code. A letter that is not ASCII is u<hex> there (データ is
    u30c7u30fcu30bf, U30c7u30fcu30bf in Go; ADR 0044)."""
    words = set(re.findall(r"\w+", code))
    names = {}
    for f in formats:
        letters = "".join(c if c.isascii() else f"u{ord(c):x}" for c in f)
        for name in (letters, letters[:1].upper() + letters[1:]):
            if name != f and name in words:
                names[f] = name
                break
    return names
