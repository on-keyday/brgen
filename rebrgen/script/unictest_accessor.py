"""The accessor check of unictest: copy a decoded object into a new one through its
getters and setters, and see that both encode to the same bytes.

The generator lists the getters and setters it wrote in the --test-info file
("accessors", see src/ebmcodegen/stub/accessor_info.hpp). A harness runs its test
program a second time with --accessor, after the decode -> encode check:

    a = decode(input); expected = a.encode()
    b = a new object; for each item of the struct, in order: b.<set>(a.<get>)
    b.encode() must be expected

The result is one line, separate from the result of the decode -> encode check:

    UNICTEST_ACCESSOR: ok|fail|unsupported|skipped: <reason> | copied=N absent=M skipped=<reason>:<count>,...

See docs/unictest_accessor.md.
"""

import json
import pathlib as pl
import re

RESULT_PREFIX = "ACCESSOR_RESULT "


# the fields that the .bgn does not name, by their name in the generated code (test_info.json)
UNNAMED = set()


def load(test_info_path):
    """The accessor list of the test-info file: {struct id: struct}, or None if there is none."""
    path = pl.Path(test_info_path)
    if not path.exists():
        return None
    with open(path, encoding="utf-8") as f:
        info = json.load(f)
    UNNAMED.clear()
    UNNAMED.update(info.get("unnamed_fields", []))
    accessors = info.get("accessors")
    if not accessors:
        return None
    return {s["id"]: s for s in accessors}


def find_struct(structs, name):
    """The struct named name (the format under test)."""
    for s in structs.values():
        if s["name"] == name:
            return s
    return None


def struct_ref(type_):
    """The struct id of a type descriptor of a struct (struct#<id>), or None."""
    m = re.fullmatch(r"struct#(\d+)", type_)
    return int(m.group(1)) if m else None


def recursive_ref(type_):
    """The struct id of a type descriptor of a recursive struct (recursive#<id>), or None."""
    m = re.fullmatch(r"recursive#(\d+)", type_)
    return int(m.group(1)) if m else None


def element_type(type_):
    """The element of array<N>:<e>, vector:<e> or optional:<e>, or None."""
    m = re.fullmatch(r"(?:array\d+|vector|optional):(.*)", type_)
    return m.group(1) if m else None


def holds_struct(type_):
    return "struct#" in type_ or "recursive#" in type_


def plan(struct):
    """What to do with each item: (item, action, reason).

    action: copy (read and write it), set_vector (write the array through the setter that
    sets its length too), derived (a length field set by that setter), skip (with the reason).
    """
    # a vector setter that takes a state variable is not used: the array and its length are copied as fields
    vector_setters = {it["vector_field"]: it for it in struct["items"]
                      if it["kind"] == "vector_setter" and it["vector_field"] and it["set_style"] != "none" and not it["skip"]}
    derived = {it["length_field"] for it in vector_setters.values() if it["length_field"]}
    # the length of these arrays is not a field of the struct but in a value that it holds, which
    # has to be there first
    length_elsewhere = {it["vector_field"] for it in vector_setters.values() if not it["length_field"]}
    steps = []
    for it in sorted(struct["items"], key=lambda it: it["kind"] == "field" and it["name"] in length_elsewhere):
        if it["kind"] == "vector_setter":
            continue
        if it["skip"]:
            steps.append((it, "skip", it["skip"]))
        elif it["name"] in derived:
            steps.append((it, "derived", "length field set by the setter of its array"))
        elif it["get_style"] == "none":
            steps.append((it, "skip", "no getter"))
        elif it["name"] in vector_setters and it["kind"] == "field":
            steps.append((vector_setters[it["name"]] | {"get_style": it["get_style"], "get_name": it["get_name"], "type": it["type"]},
                          "set_vector", ""))
        elif it["set_style"] == "none":
            steps.append((it, "skip", "no setter"))
        else:
            steps.append((it, "copy", ""))
    return steps


class Result:
    def __init__(self):
        self.copied = 0
        self.absent = 0  # properties whose getter said the arm is not the current one
        self.skipped = {}
        self.failures = []

    def skip(self, reason):
        self.skipped[reason] = self.skipped.get(reason, 0) + 1

    def fail(self, text):
        self.failures.append(text)

    def to_json(self):
        return {"copied": self.copied, "absent": self.absent, "skipped": self.skipped, "failures": self.failures}


def summary_line(status, reason, counts, calls=""):
    skipped = ",".join(f"{k}:{v}" for k, v in sorted(counts.get("skipped", {}).items()))
    return (f"UNICTEST_ACCESSOR: {status}: {reason} | copied={counts.get('copied', 0)} "
            f"absent={counts.get('absent', 0)} skipped={skipped or '-'}{calls}")


# ---------------------------------------------------------------- calls

def find_calls(work_dir, input_name):
    """The "calls" of the input of unictest named input_name (None: it has none).

    An input may list calls of the functions of the .bgn on the decoded object, each run in
    order on it:  {"call": "set_ordinal", "args": [291], "returns": true, "expect_hex": "..."}
    "expect": "unchanged" instead of expect_hex: the encode is the same as before the call.
    "expect": "not encodable": the encode fails after the call (a tag that selects a member nobody set).

    {"set_array": "data", "bytes": "0a0b", "returns": true, ...} calls the setter that writes the
    byte array `data` and its length. It becomes the call SET_ARRAY + "data" with one argument per byte.
    """
    config_path = pl.Path(work_dir) / "test" / "unictest.json"
    if not config_path.exists():
        return None
    with open(config_path, encoding="utf-8") as f:
        config = json.load(f)
    for ref in config.get("inputs", []):
        path = pl.Path(ref["file"].replace("$WORK_DIR", str(work_dir)))
        if not path.exists():
            continue
        with open(path, encoding="utf-8") as f:
            for entry in json.load(f):
                if entry.get("name") == input_name:
                    calls = entry.get("calls")
                    return calls and [set_array_call(c) if "set_array" in c else c for c in calls]
    return None


SET_ARRAY = "set_array:"


def array_key(name):
    """The name of an array in the .bgn and in a language (RawData for raw_data) as one key."""
    return SET_ARRAY + name.replace("_", "").lower()


def set_array_call(call):
    rest = {k: v for k, v in call.items() if k not in ("set_array", "bytes")}
    return {"call": array_key(call["set_array"]), "args": list(bytes.fromhex(call["bytes"])), **rest}


def byte_array_setters(struct):
    """(key, item) of the items whose setter stores a byte array and writes its length: the setter
    of a field, or that of a property (an array in an arm of a union)."""
    properties = [it for it in struct["items"] if it["kind"] == "property"]
    names = {it["name"] for it in properties}
    setters = [(it["vector_field"], it) for it in struct["items"] if it["kind"] == "vector_setter" and it["vector_field"] not in names]
    setters += [(it["name"], it) for it in properties]
    found = {}
    for name, it in setters:
        if it["type"] == "vector:u8" and it["set_style"] in ("method", "function") and not it["skip"]:
            found.setdefault(array_key(name), it)  # a property of an inner arm may have the same name: the outer one is first
    return list(found.items())


# what a call of a function of the .bgn that failed (ADR 0057) returns
FAILED = "error"


def normalize_return(value):
    """A return value as text: true / false / an integer / none / error (Rust's Ok(x) is x)."""
    text = str(value).strip()
    if re.fullmatch(r"Err\(.*\)", text, re.S):
        return FAILED
    m = re.fullmatch(r"Ok\((.*)\)", text)
    if m:
        text = m.group(1)
    if text in ("()", "None", "null", ""):
        return "none"
    return text.lower()


def judge_calls(calls, results):
    """(passed, failures) of the results of the calls (one per call, in order)."""
    failures = []
    for call, res in zip(calls, results):
        name = f"{call['call']}({', '.join(map(str, call.get('args', [])))})"
        if res.get("error"):
            failures.append(f"call {name}: {res['error']}")
            continue
        if "returns" in call and normalize_return(res.get("returned")) != normalize_return(call["returns"]):
            failures.append(f"call {name}: returned {normalize_return(res.get('returned'))}, expected {normalize_return(call['returns'])}")
            continue
        if call.get("expect") == "not encodable":
            if "encode_error" not in res:
                failures.append(f"call {name}: encodes {res.get('encoded')}, expected an error")
            continue
        if res.get("encode_error"):
            failures.append(f"call {name}: {res['encode_error']}")
            continue
        if "expect_hex" in call and res.get("encoded") != call["expect_hex"].replace(" ", "").lower():
            failures.append(f"call {name}: encodes {res.get('encoded')}, expected {call['expect_hex']}")
            continue
        if call.get("expect") == "unchanged" and res.get("encoded") != res.get("before"):
            failures.append(f"call {name}: changed the encode ({res.get('before')} -> {res.get('encoded')})")
            continue
    if len(results) < len(calls):
        failures.append(f"call {calls[len(results)]['call']}: not run")
    return len(calls) - len(failures), failures


def judge(counts, expected_hex, got_hex, encode_error):
    """(status, reason) of a run that copied and encoded."""
    status, reason = judge_copy(counts, expected_hex, got_hex, encode_error)
    # a copy that could not set the items that take a state variable is not a broken accessor
    state = counts.get("skipped", {}).get("takes a state variable", 0)
    if status == "fail" and state:
        return "unsupported", f"{state} items take a state variable; {reason}"
    return status, reason


def judge_copy(counts, expected_hex, got_hex, encode_error):
    failures = counts.get("failures", [])
    if failures:
        return "fail", failures[0]
    if encode_error is not None:
        return "fail", "encode of the copy: " + encode_error
    if counts.get("copied", 0) == 0:
        return "skipped", "nothing copied"
    if expected_hex != got_hex:
        exp, got = bytes.fromhex(expected_hex), bytes.fromhex(got_hex)
        first = next((i for i, (x, y) in enumerate(zip(exp, got)) if x != y), min(len(exp), len(got)))
        cause = " (not copied: " + ",".join(sorted(counts["skipped"])) + ")" if counts.get("skipped") else ""
        return "fail", f"the copy encodes differently ({len(exp)}B vs {len(got)}B, first diff @ 0x{first:x}){cause}"
    return "ok", "the copy encodes the same"


CALL_PREFIX = "CALL_RESULT "


def report_from_output(stdout, calls=None):
    """(line, call_failure) for the output of a run with --accessor: the UNICTEST_ACCESSOR line, or
    None when the run gave no result, and the first of the calls that failed, or None."""
    call_results = [json.loads(line[len(CALL_PREFIX):]) for line in stdout.splitlines() if line.startswith(CALL_PREFIX)]
    for line in stdout.splitlines():
        if line.startswith(RESULT_PREFIX):
            data = json.loads(line[len(RESULT_PREFIX):])
            if "status" in data:
                return summary_line(data["status"], data["reason"], data), calls_not_run(calls, data["reason"])
            status, reason = judge(data, data["expected"], data["got"], data.get("encode_error"))
            calls_text = ""
            call_failure = None
            if calls:
                passed, failures = judge_calls(calls, call_results)
                calls_text = f" calls={passed}/{len(calls)}"
                if failures:
                    call_failure = failures[0]
                    if status != "fail":
                        status, reason = "fail", failures[0]
            return summary_line(status, reason, data, calls_text), call_failure
    return None, calls_not_run(calls, "the accessor run stopped")


def calls_not_run(calls, reason):
    """The failure of calls that could not be run: what the input is for was not checked."""
    return f"the calls were not run: {reason}" if calls else None


# the exit code of a harness whose decode -> encode passed and whose calls did not (10 and 20 are
# the decode and the encode, see src/tool/unictest)
CALLS_EXIT_CODE = 50


def finish_run(proc, calls, seconds):
    """Prints the UNICTEST_ACCESSOR line of a finished run with --accessor. Does not return when a
    call of the input failed: the input fails."""
    import unictest_report

    line, call_failure = report_from_output(proc.stdout or "", calls)
    if line is None:
        reason = unictest_report.pick_line(proc.stderr or proc.stdout) or "no result"
        line = f"UNICTEST_ACCESSOR: fail: the accessor run stopped (exit {proc.returncode}): {reason} | copied=0 absent=0 skipped=-"
        if call_failure:
            call_failure = f"{call_failure} (exit {proc.returncode}): {reason}"
    print(f"{line} | seconds={seconds:.2f}", flush=True)
    fail_calls(call_failure)


def fail_calls(call_failure):
    import unictest_report

    if call_failure:
        unictest_report.fail("accessor-calls", call_failure, code=CALLS_EXIT_CODE)


def calls_of_input():
    import os

    return find_calls(os.environ["UNICTEST_ORIGINAL_WORK_DIR"], os.environ["UNICTEST_INPUT_NAME"])


def python_run_calls(a, calls, encode):
    """Runs the calls on a; prints a CALL_RESULT line for each. encode(a) -> bytes."""
    for call in calls:
        res = {}
        try:
            res["before"] = encode(a).hex()
        except Exception:
            res["before"] = ""  # a call before this one left an object that cannot be encoded
        try:
            if call["call"].startswith(SET_ARRAY):
                setter = next((n for n in dir(a) if n.startswith("set_") and array_key(n[len("set_"):]) == call["call"]), None)
                if setter:
                    res["returned"] = getattr(a, setter)(bytearray(call["args"]))
                else:  # an array in an arm of a union is a property
                    name = next(n for n in dir(a) if array_key(n) == call["call"])
                    try:
                        setattr(a, name, bytearray(call["args"]))
                        res["returned"] = True
                    except ValueError:  # how a property refuses a value: it cannot return one
                        res["returned"] = False
            else:
                try:
                    res["returned"] = getattr(a, call["call"])(*call.get("args", []))
                except Exception as e:
                    # the generated code raises Exception or its own BgnError; anything else is a bug
                    if type(e) is not Exception and not any(c.__name__ == "BgnError" for c in type(e).__mro__):
                        raise
                    res["returned"] = FAILED
            try:
                res["encoded"] = encode(a).hex()
            except Exception as e:
                res["encode_error"] = f"{type(e).__name__}: {e}"
        except Exception as e:
            res["error"] = f"{type(e).__name__}: {e}"
        print(CALL_PREFIX + json.dumps({k: (v if not isinstance(v, bool) else str(v).lower()) for k, v in res.items()}, default=str))


def write_calls_file(calls, path):
    """The calls as lines of `name arg...` (bool as 0 / 1), for a program that reads no JSON."""
    with open(path, "w", encoding="utf-8") as f:
        for call in calls:
            f.write(" ".join([call["call"], *(str(int(a)) for a in call.get("args", []))]) + "\n")


def rust_calls_code(struct, crate, name="call"):
    """A dispatcher of the methods of the struct whose parameters are integers or bools."""
    ty = f"{crate}::{struct['name']}"
    lines = [f"    pub fn {name}(a: &mut {ty}, name: &str, args: &[i128]) -> Result<String, String> {{",
             "        match name {"]
    for m in struct.get("methods", []):
        args = []
        for i, p in enumerate(m["params"]):
            if p == "bool":
                args.append(f"args[{i}] != 0")
            elif re.fullmatch(r"[ui]\d+", p):
                bits = int(p[1:])
                rust_bits = next(b for b in (8, 16, 32, 64, 128) if b >= bits)
                args.append(f"args[{i}] as {p[0]}{rust_bits}")
            else:
                args = None
                break
        if args is None:
            continue
        lines.append(f"            {json.dumps(m['name'])} => {{")
        lines.append(f"                if args.len() != {len(m['params'])} {{ return Err(\"{len(m['params'])} arguments\".to_string()); }}")
        lines.append(f"                Ok(format!(\"{{:?}}\", a.{m['name']}({', '.join(args)})))")
        lines.append("            }")
    for key, it in byte_array_setters(struct):
        lines.append(f"            {json.dumps(key)} => Ok(a.{it['set_name']}(args.iter().map(|b| *b as u8).collect()).is_ok().to_string()),")
    lines += ["            _ => Err(format!(\"no function {} (or its parameters are not integers)\", name)),", "        }", "    }"]
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- python

def python_copy(structs, a, sid, result):
    """A new object of the type of a, with each item copied from a through its getter and setter."""
    struct = structs[sid]
    b = type(a)()
    properties = present = 0
    for it, action, reason in plan(struct):
        if action in ("skip", "derived"):
            result.skip(reason)
            continue
        try:
            if it["get_style"] == "method":
                value = getattr(a, it["get_name"])()
            else:
                value = getattr(a, it["get_name"])
        except Exception as e:
            result.fail(f"getter {it['get_name']}: {type(e).__name__}: {e}")
            continue
        if it["kind"] == "property":
            properties += 1
            if value is None:
                result.absent += 1
                continue
            present += 1
        value = python_convert(structs, value, it["type"], result)
        try:
            if it["set_style"] == "method":
                ret = getattr(b, it["set_name"])(value)
                if it["set_returns"] == "bool" and ret is False:
                    result.fail(f"setter {it['set_name']} returned false")
                    continue
            else:
                setattr(b, it["set_name"], value)
        except Exception as e:
            result.fail(f"setter {it['set_name']}: {type(e).__name__}: {e}")
            continue
        result.copied += 1
    if properties and not present:
        result.skip("union with no property present")
    # an arm that the copy did not select: no setter makes it. An arm that holds no value needs
    # none, as encode writes nothing of it and the tag alone selects it (or checks it only in
    # its inner arms).
    for it in struct["items"]:
        if it["type"] == "union" and it["kind"] != "property" and it["get_style"] == "field":
            held = getattr(a, it["get_name"], None)
            if held is not None and python_arm_holds_value(held) and getattr(b, it["get_name"], None) is None:
                result.fail(f"the copy has no arm {type(held).__name__} of {it['get_name']}: no setter made it")
    return b


def python_arm_holds_value(arm):
    """Whether an arm of a union holds a value: a field, or an inner arm that holds one."""
    prefix = type(arm).__qualname__ + "."
    for name, value in vars(arm).items():
        if value is None:
            continue  # an inner union that is not set
        if name in UNNAMED and isinstance(value, (bytes, bytearray)):
            continue  # no name in the .bgn: a constant that the format writes, not a value of the user
        if type(value).__qualname__.startswith(prefix) and not python_arm_holds_value(value):
            continue  # an inner arm without a value
        return True
    return False


def python_convert(structs, value, type_, result):
    sid = struct_ref(type_) or recursive_ref(type_)
    if value is None:
        return None
    if sid is not None:
        return python_copy(structs, value, sid, result)
    inner = element_type(type_)
    if inner is not None and value is not None:
        if isinstance(value, (bytes, bytearray)):
            return bytearray(value)
        if isinstance(value, (list, tuple)):
            return [python_convert(structs, e, inner, result) for e in value]
        if type_.startswith("optional:"):
            return python_convert(structs, value, inner, result)
    if isinstance(value, bytearray):
        return bytearray(value)
    if isinstance(value, list):
        return list(value)
    return value


# ---------------------------------------------------------------- rust

RUST_PRELUDE = r"""
// the accessor check of unictest (script/unictest_accessor.py)
#[allow(dead_code)]
mod accessor_check {
    use std::collections::BTreeMap;
    pub trait AsRefOf<T> { fn as_ref_of(&self) -> &T; }
    impl<T> AsRefOf<T> for T { fn as_ref_of(&self) -> &T { self } }
    impl<T> AsRefOf<T> for &T { fn as_ref_of(&self) -> &T { *self } }
    #[derive(Default)]
    pub struct R { pub copied: usize, pub absent: usize, pub skipped: BTreeMap<String, usize>, pub failures: Vec<String> }
    impl R {
        pub fn skip(&mut self, reason: &str) { *self.skipped.entry(reason.to_string()).or_insert(0) += 1; }
        pub fn fail(&mut self, text: String) { self.failures.push(text); }
    }
    pub fn json_str(s: &str) -> String {
        let mut o = String::from("\"");
        for c in s.chars() {
            match c { '"' => o.push_str("\\\""), '\\' => o.push_str("\\\\"), '\n' => o.push_str("\\n"),
                      c if (c as u32) < 0x20 => o.push_str(&format!("\\u{:04x}", c as u32)), c => o.push(c) }
        }
        o.push('"');
        o
    }
    pub fn hex(b: &[u8]) -> String { b.iter().map(|x| format!("{:02x}", x)).collect() }
    pub fn print(r: &R, expected: &str, got: &str, encode_error: Option<String>) {
        let skipped: Vec<String> = r.skipped.iter().map(|(k, v)| format!("{}:{}", json_str(k), v)).collect();
        let failures: Vec<String> = r.failures.iter().map(|f| json_str(f)).collect();
        println!("ACCESSOR_RESULT {{\"copied\":{},\"absent\":{},\"skipped\":{{{}}},\"failures\":[{}],\"expected\":{},\"got\":{},\"encode_error\":{}}}",
            r.copied, r.absent, skipped.join(","), failures.join(","), json_str(expected), json_str(got),
            encode_error.map(|e| json_str(&e)).unwrap_or("null".to_string()));
    }
    pub fn print_status(status: &str, reason: &str) {
        println!("ACCESSOR_RESULT {{\"status\":{},\"reason\":{}}}", json_str(status), json_str(reason));
    }
"""


def rust_string(s):
    return json.dumps(s)


def rust_convert(structs, expr, type_, depth=0):
    """A Rust expression of an owned copy of `expr` (an expression of a reference to the value).
    depth names the variables of the closures of arrays in arrays apart."""
    sid = struct_ref(type_)
    if sid is not None:
        return f"copy_{sid}({expr}, r)"
    rid = recursive_ref(type_)
    if rid is not None:
        # a struct inside itself is an Option<Box<T>>
        return f"({expr}).as_ref().map(|b{depth}| Box::new(copy_{rid}(b{depth}, r)))"
    inner = element_type(type_)
    if inner is not None and holds_struct(inner):
        i, e = f"i{depth}", f"e{depth}"
        if type_.startswith("array"):
            return f"std::array::from_fn(|{i}| {rust_convert(structs, f'&({expr})[{i}]', inner, depth + 1)})"
        if type_.startswith("vector:"):
            return f"({expr}).iter().map(|{e}| {rust_convert(structs, e, inner, depth + 1)}).collect()"
        if type_.startswith("optional:"):
            return f"({expr}).as_ref().map(|{e}| {rust_convert(structs, e, inner, depth + 1)})"
    return f"Clone::clone({expr})"


def rust_code(structs, crate, entry=None):
    """The module of the copy functions of all the structs (and the dispatcher of the calls on entry).

    entry may be a list of structs: a program that tests several formats has a dispatcher for
    each of them, call_<id of the struct>.
    """
    lines = [RUST_PRELUDE]
    if isinstance(entry, list):
        for e in entry:
            lines.append(rust_calls_code(e, crate, f"call_{e['id']}"))
    elif entry is not None:
        lines.append(rust_calls_code(entry, crate))
    for sid, struct in structs.items():
        ty = f"{crate}::{struct['name']}"
        lines.append(f"    pub fn copy_{sid}(a: &{ty}, r: &mut R) -> {ty} {{")
        lines.append(f"        let mut b = {ty}::default();")
        has_properties = any(it["kind"] == "property" for it, action, _ in plan(struct) if action != "skip")
        if has_properties:
            lines.append("        let (mut properties, mut present) = (0usize, 0usize);")
        for it, action, reason in plan(struct):
            if action in ("skip", "derived"):
                lines.append(f"        r.skip({rust_string(reason)});")
                continue
            if it["get_style"] == "method":
                get = f"a.{it['get_name']}()"
            else:
                get = f"a.{it['get_name']}"
            setter = it["set_name"]
            if it["kind"] == "property":
                # the getter returns Option<&T> or Option<T>: the type of a reference to it, when the
                # use below does not fix it (an array or a vector)
                array = re.match(r"array(\d+):", it["type"])
                ref_type = ("&Vec<_>" if it["type"].startswith("vector:") else f"&[_; {array.group(1)}]" if array else
                            "&Option<Box<_>>" if recursive_ref(it["type"]) is not None else None)
                source = f"{{ let v: {ref_type} = AsRefOf::as_ref_of(&v); v }}" if ref_type else "AsRefOf::as_ref_of(&v)"
                value = rust_convert(structs, source, it["type"])
                lines.append("        properties += 1;")
                lines.append(f"        match {get} {{")
                lines.append("            None => r.absent += 1,")
                lines.append("            Some(v) => {")
                lines.append("                present += 1;")
                lines.append(f"                match b.{setter}({value}) {{")
                lines.append("                    Ok(_) => r.copied += 1,")
                lines.append(f"                    Err(e) => r.fail(format!(\"setter {setter}: {{:?}}\", e)),")
                lines.append("                }")
                lines.append("            }")
                lines.append("        }")
            elif it["set_style"] == "method":
                value = rust_convert(structs, f"&{get}", it["type"])
                lines.append(f"        match b.{setter}({value}) {{")
                lines.append("            Ok(_) => r.copied += 1,")
                lines.append(f"            Err(e) => r.fail(format!(\"setter {setter}: {{:?}}\", e)),")
                lines.append("        }")
            else:
                value = rust_convert(structs, f"&{get}", it["type"])
                lines.append(f"        b.{setter} = {value};")
                lines.append("        r.copied += 1;")
        if has_properties:
            lines.append("        if properties > 0 && present == 0 { r.skip(\"union with no property present\"); }")
        lines.append("        b")
        lines.append("    }")
    lines.append("}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- the second process

def run_check(first_returncode, skip, compile_error, command, output_file, error_line=r"\s*error\b"):
    """Runs the accessor check of a compiled program in a second process and prints its line.

    command: the program and its arguments before `--accessor`. compile_error: the file in which
    the harness saved the errors of the program with the accessor code, when it did not compile
    (it was built again without that code). error_line: a regular expression of the first line
    of an error of the compiler. The result of the copy does not change the exit code; a call of
    the input (`calls`) that fails or cannot be run makes the input fail.
    """
    import os
    import subprocess
    import time
    import unictest_report

    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        return
    if first_returncode != 0:
        print("UNICTEST_ACCESSOR: skipped: the decode -> encode check failed | copied=0 absent=0 skipped=-", flush=True)
        return
    if skip is not None:
        print(f"UNICTEST_ACCESSOR: skipped: {skip} | copied=0 absent=0 skipped=-", flush=True)
        if skip.startswith("no accessor list"):  # the other reasons are choices: the option set, the compiler
            fail_calls(calls_not_run(calls_of_input(), skip))
        return
    compile_error = pl.Path(compile_error)
    if compile_error.exists():
        text = compile_error.read_text(encoding="utf-8")
        errors = [ln.strip() for ln in text.splitlines() if re.match(error_line, ln)]
        reason = errors[0] if errors else unictest_report.pick_line(text)
        print(f"UNICTEST_ACCESSOR: fail: compile: {reason} | copied=0 absent=0 skipped=-", flush=True)
        fail_calls(calls_not_run(calls_of_input(), f"compile: {reason}"))
        return
    start = time.monotonic()
    command = list(command) + ["--accessor"]
    calls = calls_of_input()
    if calls:
        calls_file = output_file + ".calls"
        write_calls_file(calls, calls_file)
        command += ["--calls", calls_file]
    proc = subprocess.run(command, capture_output=True, text=True)
    finish_run(proc, calls, time.monotonic() - start)


# ---------------------------------------------------------------- go

GO_PRELUDE = r"""
// the accessor check of unictest (script/unictest_accessor.py)

type accR struct {
	Copied   int            `json:"copied"`
	Absent   int            `json:"absent"`
	Skipped  map[string]int `json:"skipped"`
	Failures []string       `json:"failures"`
}

func (r *accR) skip(reason string) { r.Skipped[reason]++ }
func (r *accR) fail(text string)   { r.Failures = append(r.Failures, text) }

func accCloneSlice[E any](s []E) []E {
	if s == nil {
		return nil
	}
	return append([]E{}, s...)
}

func accMapSlice[E any](s []E, f func(*E) E) []E {
	if s == nil {
		return nil
	}
	o := make([]E, len(s))
	for i := range s {
		o[i] = f(&s[i])
	}
	return o
}

func accPrint(r *accR, expected, got string, encodeError *string) {
	out, _ := json.Marshal(struct {
		*accR
		Expected    string  `json:"expected"`
		Got         string  `json:"got"`
		EncodeError *string `json:"encode_error"`
	}{r, expected, got, encodeError})
	fmt.Println("ACCESSOR_RESULT " + string(out))
}

func accPrintStatus(status, reason string) {
	out, _ := json.Marshal(map[string]string{"status": status, "reason": reason})
	fmt.Println("ACCESSOR_RESULT " + string(out))
}
"""

GO_INTS = {8: "8", 16: "16", 32: "32", 64: "64"}


def go_type(structs, type_):
    """The Go type of a type descriptor (only what a closure over the elements of an array needs)."""
    sid = struct_ref(type_)
    if sid is not None:
        return structs[sid]["name"]
    rid = recursive_ref(type_)
    if rid is not None:
        return structs[rid]["name"]
    m = re.fullmatch(r"array(\d+):(.*)", type_)
    if m:
        return f"[{m.group(1)}]{go_type(structs, m.group(2))}"
    if type_.startswith("vector:"):
        return "[]" + go_type(structs, type_[len("vector:"):])
    if type_.startswith("optional:"):
        return "*" + go_type(structs, type_[len("optional:"):])
    m = re.fullmatch(r"([uif])(\d+)", type_)
    if m:
        bits = next(b for b in (8, 16, 32, 64) if b >= int(m.group(2)))
        return {"u": "uint", "i": "int", "f": "float"}[m.group(1)] + str(bits if m.group(1) != "f" else max(bits, 32))
    if type_ == "bool":
        return "bool"
    raise ValueError(f"no Go type for {type_}")


def go_convert(structs, var, type_, depth=0):
    """A Go expression of a copy of the value in the variable var (addressable)."""
    sid = struct_ref(type_)
    if sid is not None:
        return f"accCopy{sid}(&{var}, r)"
    rid = recursive_ref(type_)
    if rid is not None:
        # Go holds a struct in itself behind a pointer in the arm, but its getter and setter
        # take the value
        return f"accCopy{rid}(&{var}, r)"
    inner = element_type(type_)
    if inner is not None and holds_struct(inner):
        e = f"e{depth}"
        elem_type = go_type(structs, inner)
        if type_.startswith("vector:"):
            return f"accMapSlice({var}, func({e} *{elem_type}) {elem_type} {{ return {go_convert(structs, '(*' + e + ')', inner, depth + 1)} }})"
        if type_.startswith("array"):
            i = f"i{depth}"
            return (f"func() (o {go_type(structs, type_)}) {{ for {i} := range {var} {{ o[{i}] = "
                    f"{go_convert(structs, var + '[' + i + ']', inner, depth + 1)} }}; return }}()")
        if type_.startswith("optional:"):
            return f"func() *{elem_type} {{ if {var} == nil {{ return nil }}; c := {go_convert(structs, '(*' + var + ')', inner, depth + 1)}; return &c }}()"
    if type_.startswith("vector:"):
        return f"accCloneSlice({var})"
    return var


def go_calls_code(struct, name="accCall"):
    """A dispatcher of the methods of the struct whose parameters are integers or bools."""
    ty = struct["name"]
    lines = [f"func {name}(a *{ty}, name string, args []int64) (string, error) {{", "\tswitch name {"]
    for m in struct.get("methods", []):
        args = []
        for i, p in enumerate(m["params"]):
            if p == "bool":
                args.append(f"args[{i}] != 0")
            elif re.fullmatch(r"[ui]\d+", p) and int(p[1:]) <= 64:
                args.append(f"{go_type({}, p)}(args[{i}])")
            else:
                args = None
                break
        if args is None:
            continue
        names = [m["name"]] + ([m["bgn_name"]] if m.get("bgn_name") and m["bgn_name"] != m["name"] else [])
        lines.append(f"\tcase {', '.join(json.dumps(n) for n in names)}:")
        lines.append(f"\t\tif len(args) != {len(m['params'])} {{ return \"\", fmt.Errorf(\"{len(m['params'])} arguments\") }}")
        call = f"a.{m['name']}({', '.join(args)})"
        if m.get("can_fail"):
            void = m["returns"] == "other:VOID"
            lines.append(f"\t\t{'err' if void else 'result, err'} := {call}")
            lines.append(f"\t\tif err != nil {{ return \"{FAILED}\", nil }}")
            lines.append("\t\treturn \"()\", nil" if void else "\t\treturn fmt.Sprint(result), nil")
        elif m["returns"] == "other:VOID":
            lines.append(f"\t\t{call}")
            lines.append("\t\treturn \"()\", nil")
        else:
            lines.append(f"\t\treturn fmt.Sprint({call}), nil")
    for key, it in byte_array_setters(struct):
        lines.append(f"\tcase {json.dumps(key)}:")
        lines.append("\t\tdata := make([]uint8, len(args))")
        lines.append("\t\tfor i, b := range args { data[i] = uint8(b) }")
        lines.append(f"\t\treturn fmt.Sprint(a.{it['set_name']}(data)), nil")
    lines += ["\t}", "\treturn \"\", fmt.Errorf(\"no function %s (or its parameters are not integers)\", name)", "}"]
    return "\n".join(lines) + "\n"


def go_code(structs, entry):
    """The copy functions of all the structs, and the dispatcher of the calls on entry.

    entry may be a list of structs: a program that tests several formats has a dispatcher for
    each of them, accCall<id of the struct>.
    """
    if isinstance(entry, list):
        lines = [GO_PRELUDE] + [go_calls_code(e, f"accCall{e['id']}") for e in entry]
    else:
        lines = [GO_PRELUDE, go_calls_code(entry)]
    for sid, struct in structs.items():
        ty = struct["name"]
        lines.append(f"func accCopy{sid}(a *{ty}, r *accR) {ty} {{")
        lines.append(f"\tvar b {ty}")
        has_properties = any(it["kind"] == "property" for it, action, _ in plan(struct) if action != "skip")
        if has_properties:
            lines.append("\tproperties, present := 0, 0")
        for it, action, reason in plan(struct):
            if action in ("copy", "set_vector") and any(n[:1].islower() for n in (it["get_name"], it["set_name"])):
                # not the API of the package: the accessors of an inner arm that Go writes on the
                # outer struct for its own use, whose properties the outer accessors also reach
                action, reason = "skip", "not exported"
            if action in ("skip", "derived"):
                lines.append(f"\tr.skip({json.dumps(reason)})")
                continue
            get = f"a.{it['get_name']}()" if it["get_style"] == "method" else f"a.{it['get_name']}"
            setter = it["set_name"]
            lines.append("\t{")
            lines.append(f"\t\tv := {get}")
            pointer = it["kind"] == "property" and it.get("get_returns") != "value"
            if pointer:
                # the getter returns a pointer: nil when the arm is not the current one
                lines.append("\t\tproperties++")
                lines.append("\t\tif v == nil {")
                lines.append("\t\t\tr.Absent++")
                lines.append("\t\t} else {")
                lines.append("\t\t\tpresent++")
                lines.append("\t\t\tw := *v")
                value = go_convert(structs, "w", it["type"])
                indent = "\t\t\t"
            else:
                value = go_convert(structs, "v", it["type"])
                indent = "\t\t"
            if it["set_style"] == "method" and it["kind"] == "property" and not pointer:
                # a getter of a value (one type in all the arms) gives the zero value also when its
                # arm is not the current one: the setter, which looks at the tag, tells which. A
                # setter that refuses an arm that `a` holds leaves it out of `b`, and the encode
                # of `b` then fails or differs.
                lines.append(f"{indent}if {setter}Ok := b.{setter}({value}); !{setter}Ok {{")
                lines.append(f"{indent}\tr.Absent++")
                lines.append(f"{indent}}} else {{")
                lines.append(f"{indent}\tr.Copied++")
                lines.append(f"{indent}}}")
            elif it["set_style"] == "method":
                lines.append(f"{indent}if {setter}Ok := b.{setter}({value}); !{setter}Ok {{")
                lines.append(f"{indent}\tr.fail({json.dumps('setter ' + setter + ' returned false')})")
                lines.append(f"{indent}}} else {{")
                lines.append(f"{indent}\tr.Copied++")
                lines.append(f"{indent}}}")
            else:
                lines.append(f"{indent}b.{setter} = {value}")
                lines.append(f"{indent}r.Copied++")
            if pointer:
                lines.append("\t\t}")
            lines.append("\t}")
        if has_properties:
            lines.append("\tif properties > 0 && present == 0 {")
            lines.append("\t\tr.skip(\"union with no property present\")")
            lines.append("\t}")
        lines.append("\treturn b")
        lines.append("}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- c++

CPP_PRELUDE = r"""
// the accessor check of unictest (script/unictest_accessor.py), included by main.cpp
#include <map>
#include <string>
#include <vector>
#define HAVE_ACCESSOR_CHECK 1
namespace accessor_check {
struct R {
    size_t copied = 0, absent = 0;
    std::map<std::string, size_t> skipped;
    std::vector<std::string> failures;
    void skip(const char* reason) { skipped[reason]++; }
    void fail(std::string text) { failures.push_back(std::move(text)); }
};
inline std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); o += buf; }
        else o += (char)c;
    }
    return o + "\"";
}
inline std::string hex(const std::uint8_t* p, size_t n) {
    std::string o;
    char buf[3];
    for (size_t i = 0; i < n; i++) { snprintf(buf, sizeof(buf), "%02x", p[i]); o += buf; }
    return o;
}
inline void print(const R& r, const std::string& expected, const std::string& got, const std::string* encode_error) {
    std::string skipped, failures;
    for (auto& [k, v] : r.skipped) skipped += (skipped.empty() ? "" : ",") + json_str(k) + ":" + std::to_string(v);
    for (auto& f : r.failures) failures += (failures.empty() ? "" : ",") + json_str(f);
    printf("ACCESSOR_RESULT {\"copied\":%zu,\"absent\":%zu,\"skipped\":{%s},\"failures\":[%s],\"expected\":%s,\"got\":%s,\"encode_error\":%s}\n",
           r.copied, r.absent, skipped.c_str(), failures.c_str(), json_str(expected).c_str(), json_str(got).c_str(),
           encode_error ? json_str(*encode_error).c_str() : "null");
}
inline void print_status(const char* status, const char* reason) {
    printf("ACCESSOR_RESULT {\"status\":%s,\"reason\":%s}\n", json_str(status).c_str(), json_str(reason).c_str());
}
inline std::string text_of(bool v) { return v ? "true" : "false"; }
template <class T> std::string text_of(const T& v) { return std::to_string(v); }
"""


def cpp_convert(structs, var, type_, depth=0):
    """A C++ expression of a copy of the value var (a const reference)."""
    sid = struct_ref(type_) or recursive_ref(type_)
    if sid is not None and struct_ref(type_) is not None:
        return f"copy_{sid}({var}, r)"
    inner = element_type(type_)
    if inner is not None and holds_struct(inner) and struct_ref(inner) is not None:
        e = f"e{depth}"
        if type_.startswith("vector:") or type_.startswith("array"):
            return (f"[&] {{ auto o = {var}; size_t i{depth} = 0; for (auto& {e} : {var}) {{ o[i{depth}++] = "
                    f"{cpp_convert(structs, e, inner, depth + 1)}; }} return o; }}()")
    return var


def cpp_calls_code(struct):
    """A dispatcher of the methods of the struct whose parameters are integers or bools."""
    lines = [f"inline bool call({struct['name']}& a, const std::string& name, const std::vector<long long>& args, std::string& out) {{"]
    for m in struct.get("methods", []):
        args = []
        for i, p in enumerate(m["params"]):
            if p == "bool":
                args.append(f"args[{i}] != 0")
            elif re.fullmatch(r"[ui]\d+", p) and int(p[1:]) <= 64:
                bits = next(b for b in (8, 16, 32, 64) if b >= int(p[1:]))
                args.append(f"(std::{'u' if p[0] == 'u' else ''}int{bits}_t)args[{i}]")
            else:
                args = None
                break
        if args is None:
            continue
        ret = m["returns"]
        if m.get("can_fail") and not (ret in ("other:VOID", "bool") or re.fullmatch(r"[ui]\d+", ret) and int(ret[1:]) <= 64):
            continue
        if ret != "other:VOID" and m.get("can_fail"):
            result_type = "bool" if ret == "bool" else f"std::{'u' if ret[0] == 'u' else ''}int{next(b for b in (8, 16, 32, 64) if b >= int(ret[1:]))}_t"
        lines.append(f"    if (name == {json.dumps(m['name'])}) {{")
        lines.append(f"        if (args.size() != {len(m['params'])}) {{ out = \"{len(m['params'])} arguments\"; return false; }}")
        call = f"a.{m['name']}({', '.join(args)})"
        if m.get("can_fail") and m["returns"] != "other:VOID":  # gives its value through the last parameter
            call = f"a.{m['name']}({', '.join(args + ['result'])})"
        if m.get("can_fail"):  # returns the error
            if m["returns"] != "other:VOID":
                lines.append(f"        {result_type} result{{}};")
            value = 'std::string("()")' if m["returns"] == "other:VOID" else "text_of(result)"
            lines.append(f"        out = {call} ? std::string(\"{FAILED}\") : {value};")
        elif m["returns"] == "other:VOID":
            lines.append(f"        {call};")
            lines.append("        out = \"()\";")
        else:
            lines.append(f"        out = text_of({call});")
        lines.append("        return true;")
        lines.append("    }")
    for key, it in byte_array_setters(struct):
        lines.append(f"    if (name == {json.dumps(key)}) {{")
        lines.append(f"        out = text_of(a.{it['set_name']}(std::vector<std::uint8_t>(args.begin(), args.end())));")
        lines.append("        return true;")
        lines.append("    }")
    lines += ["    out = \"no function \" + name + \" (or its parameters are not integers)\";", "    return false;", "}"]
    return "\n".join(lines) + "\n"


def cpp_code(structs, entry):
    """The copy functions of all the structs, and the dispatcher of the calls on entry.

    entry may be a list of structs: a program that tests several formats has a dispatcher
    (an overload of call) for each of them.
    """
    lines = [CPP_PRELUDE]
    for sid, struct in structs.items():
        lines.append(f"{struct['name']} copy_{sid}(const {struct['name']}& a, R& r);")
    for e in entry if isinstance(entry, list) else [entry]:
        lines.append(cpp_calls_code(e))
    for sid, struct in structs.items():
        ty = struct["name"]
        lines.append(f"{ty} copy_{sid}(const {ty}& a, R& r) {{")
        lines.append(f"    {ty} b{{}};")
        has_properties = any(it["kind"] == "property" for it, action, _ in plan(struct) if action != "skip")
        if has_properties:
            lines.append("    size_t properties = 0, present = 0;")
        for it, action, reason in plan(struct):
            if action in ("skip", "derived"):
                lines.append(f"    r.skip({json.dumps(reason)});")
                continue
            get = f"a.{it['get_name']}()" if it["get_style"] == "method" else f"a.{it['get_name']}"
            setter = it["set_name"]
            lines.append("    {")
            pointer = it["kind"] == "property" and it.get("get_returns") in ("pointer", "optional")
            if pointer:
                lines.append(f"        auto p = {get};")
                lines.append("        properties++;")
                lines.append("        if (!p) {")
                lines.append("            r.absent++;")
                lines.append("        } else {")
                lines.append("            present++;")
                lines.append("            const auto& v = *p;")
                indent = "            "
            else:
                lines.append(f"        const auto& v = {get};")
                indent = "        "
            value = cpp_convert(structs, "v", it["type"])
            if it["set_style"] == "method":
                lines.append(f"{indent}if (!b.{setter}({value})) {{")
                lines.append(f"{indent}    r.fail({json.dumps('setter ' + setter + ' returned false')});")
                lines.append(f"{indent}}} else {{")
                lines.append(f"{indent}    r.copied++;")
                lines.append(f"{indent}}}")
            else:
                lines.append(f"{indent}b.{setter} = {value};")
                lines.append(f"{indent}r.copied++;")
            if pointer:
                lines.append("        }")
            lines.append("    }")
        if has_properties:
            lines.append("    if (properties > 0 && present == 0) r.skip(\"union with no property present\");")
        lines.append("    return b;")
        lines.append("}")
    lines.append("}  // namespace accessor_check")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- c

# The accessor check of C is accessor.inc, which main.c includes after its callbacks: the copy
# functions, the dispatcher of the calls, and accessor_main. A getter and a setter are functions
# that take the struct (Struct_get_x(&a), Struct_set_x(&b, v)). The copy shares what the decoded
# object holds (vectors, recursive structs): only the vectors and boxes the copy makes for itself
# are freed by the check, and the decoded object is freed by the generated free function.
C_PRELUDE = r"""
/* the accessor check of unictest (script/unictest_accessor.py), included by main.c */
#define HAVE_ACCESSOR_CHECK 1
#define ACCESSOR_MAX_SKIPS 32
#define ACCESSOR_MAX_FAILURES 64
typedef struct {
    size_t copied, absent;
    const char* skip_reasons[ACCESSOR_MAX_SKIPS];
    size_t skip_counts[ACCESSOR_MAX_SKIPS];
    size_t skips;
    const char* failures[ACCESSOR_MAX_FAILURES];
    size_t failure_count;
} AccessorR;
static void** accessor_allocs = NULL;
static size_t accessor_alloc_count = 0;
__attribute__((unused)) static void* accessor_alloc(size_t size) {
    void* p = calloc(1, size ? size : 1);
    accessor_allocs = (void**)realloc(accessor_allocs, sizeof(void*) * (accessor_alloc_count + 1));
    accessor_allocs[accessor_alloc_count++] = p;
    return p;
}
static void accessor_free_all(void) {
    for (size_t i = 0; i < accessor_alloc_count; i++) free(accessor_allocs[i]);
    free(accessor_allocs);
    accessor_allocs = NULL;
    accessor_alloc_count = 0;
}
__attribute__((unused)) static void accessor_skip(AccessorR* r, const char* reason) {
    for (size_t i = 0; i < r->skips; i++) {
        if (strcmp(r->skip_reasons[i], reason) == 0) { r->skip_counts[i]++; return; }
    }
    if (r->skips < ACCESSOR_MAX_SKIPS) { r->skip_reasons[r->skips] = reason; r->skip_counts[r->skips++] = 1; }
}
__attribute__((unused)) static void accessor_fail(AccessorR* r, const char* text) {
    if (r->failure_count < ACCESSOR_MAX_FAILURES) r->failures[r->failure_count++] = text;
}
static void accessor_json_str(const char* s) {
    putchar('"');
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p == '"') printf("\\\"");
        else if (*p == '\\') printf("\\\\");
        else if (*p < 0x20) printf("\\u%04x", *p);
        else putchar(*p);
    }
    putchar('"');
}
static void accessor_print(const AccessorR* r, const char* expected, const char* got, const char* encode_error) {
    printf("ACCESSOR_RESULT {\"copied\":%zu,\"absent\":%zu,\"skipped\":{", r->copied, r->absent);
    for (size_t i = 0; i < r->skips; i++) {
        if (i) putchar(',');
        accessor_json_str(r->skip_reasons[i]);
        printf(":%zu", r->skip_counts[i]);
    }
    printf("},\"failures\":[");
    for (size_t i = 0; i < r->failure_count; i++) {
        if (i) putchar(',');
        accessor_json_str(r->failures[i]);
    }
    printf("],\"expected\":");
    accessor_json_str(expected);
    printf(",\"got\":");
    accessor_json_str(got);
    printf(",\"encode_error\":");
    if (encode_error) accessor_json_str(encode_error);
    else printf("null");
    printf("}\n");
}
static void accessor_print_status(const char* status, const char* reason) {
    printf("ACCESSOR_RESULT {\"status\":");
    accessor_json_str(status);
    printf(",\"reason\":");
    accessor_json_str(reason);
    printf("}\n");
}
#ifdef EBM_SCRATCH_ENCODER
/* An encode that makes a field again (`input = <bytes>`) frees the bytes the field had. The copy
   made through the accessors shares them, so the encodes here free nothing: the bytes they make
   are kept in a list and freed at the end, and the free of the decoded object leaves them alone. */
static void** accessor_encoded = NULL;
static size_t accessor_encoded_count = 0;
static int accessor_is_encoded(const void* p) {
    for (size_t i = 0; p && i < accessor_encoded_count; i++) {
        if (accessor_encoded[i] == p) return 1;
    }
    return 0;
}
static int accessor_encode_reserve(EncoderInput* self, VECTOR_OF(void)* vector_void, size_t size, size_t elem_size) {
    (void)self;
    GenericVector* vector = (GenericVector*)vector_void;
    if (vector->capacity >= size) return 0;
    void* data = malloc(size * elem_size);
    if (!data) return -1;
    if (vector->size) memcpy(data, vector->data, vector->size * elem_size);
    accessor_encoded = (void**)realloc(accessor_encoded, sizeof(void*) * (accessor_encoded_count + 1));
    accessor_encoded[accessor_encoded_count++] = data;
    vector->data = data;
    vector->capacity = size;
    return 0;
}
static void accessor_encode_keep(FreeFunctionInput* self, VECTOR_OF(void)* vector, size_t elem_size) {
    (void)self; (void)vector; (void)elem_size;
}
static void accessor_free_vector(FreeFunctionInput* self, VECTOR_OF(void)* vector, size_t elem_size) {
    if (accessor_is_encoded(((GenericVector*)vector)->data)) return;
    default_free(self, vector, elem_size);
}
static void accessor_free_encoded(void) {
    for (size_t i = 0; i < accessor_encoded_count; i++) free(accessor_encoded[i]);
    free(accessor_encoded);
    accessor_encoded = NULL;
    accessor_encoded_count = 0;
}
#else
#define accessor_free_encoded() ((void)0)
#endif
/* the hex of what encode writes (a string from malloc), or NULL with the code in *code */
#define ACCESSOR_ENCODE_HEX(T, obj, cap, code) accessor_encode_hex_impl((void*)(obj), (cap), (code), (int (*)(void*, EncoderInput*))T##_encode)
static char* accessor_encode_hex_impl(void* obj, size_t cap, int* code, int (*encode)(void*, EncoderInput*)) {
    uint8_t* buf = (uint8_t*)calloc(1, cap);
    EncoderInput e;
    memset(&e, 0, sizeof(e));
    e.data = buf;
    e.data_end = buf + cap;
    e.offset = 0;
#ifdef LAST_ERROR_HANDLER
    e.set_last_error = default_set_last_error;
#endif
#ifdef EBM_SCRATCH_ENCODER
    static FreeFunctionInput encode_free_input;
    encode_free_input.free = accessor_encode_keep;
    e.reserve = accessor_encode_reserve;
    e.free_input = &encode_free_input;
#endif
    *code = encode(obj, &e);
    if (*code != 0) { free(buf); return NULL; }
    char* hex = (char*)malloc(e.offset * 2 + 1);
    for (size_t i = 0; i < e.offset; i++) snprintf(hex + i * 2, 3, "%02x", buf[i]);
    hex[e.offset * 2] = 0;
    free(buf);
    return hex;
}
"""


def c_convert(structs, dst, src, type_, depth=0):
    """C statements that copy the value src into dst (both lvalues of the type)."""
    sid = struct_ref(type_)
    if sid is not None:
        return [f"{dst} = copy_{sid}(&({src}), r);"]
    sid = recursive_ref(type_)
    if sid is not None:
        ty = structs[sid]["name"] if sid in structs else None
        if ty is None:
            return [f"{dst} = {src};"]
        return [f"if ({src}) {{ {ty}* box{depth} = ({ty}*)accessor_alloc(sizeof({ty})); *box{depth} = copy_{sid}({src}, r); {dst} = box{depth}; }}",
                f"else {{ {dst} = NULL; }}"]
    inner = element_type(type_)
    if inner is not None and holds_struct(inner):
        i = f"i{depth}"
        if type_.startswith("array"):
            n = int(re.match(r"array(\d+)", type_).group(1))
            body = c_convert(structs, f"({dst})[{i}]", f"({src})[{i}]", inner, depth + 1)
            return [f"for (size_t {i} = 0; {i} < {n}; {i}++) {{", *body, "}"]
        if type_.startswith("vector:"):
            body = c_convert(structs, f"({dst}).data[{i}]", f"({src}).data[{i}]", inner, depth + 1)
            return [f"({dst}).size = ({src}).size;",
                    f"({dst}).capacity = ({src}).size;",
                    f"({dst}).data = ({src}).size ? accessor_alloc(sizeof(*({src}).data) * ({src}).size) : NULL;",
                    f"for (size_t {i} = 0; {i} < ({src}).size; {i}++) {{", *body, "}"]
        if type_.startswith("optional:"):
            body = c_convert(structs, f"({dst}).value", f"({src}).value", inner, depth + 1)
            return [f"({dst}).has_value = ({src}).has_value;", f"if (({src}).has_value) {{", *body, "}"]
    return [f"memcpy(&({dst}), &({src}), sizeof({dst}));"]


def c_calls_code(struct):
    """A dispatcher of the functions of the .bgn on the struct whose parameters are integers or bools."""
    ty = struct["name"]
    lines = [f"static bool accessor_call({ty}* a, const char* name, const long long* args, size_t nargs, char* out, size_t out_size) {{"]
    lines.append("    (void)a; (void)args; (void)nargs;  /* a format without such functions uses none (-Wextra) */")
    for m in struct.get("methods", []):
        args = []
        for i, p in enumerate(m["params"]):
            if p == "bool":
                args.append(f"args[{i}] != 0")
            elif re.fullmatch(r"[ui]\d+", p) and int(p[1:]) <= 64:
                bits = next(b for b in (8, 16, 32, 64) if b >= int(p[1:]))
                args.append(f"({'u' if p[0] == 'u' else ''}int{bits}_t)args[{i}]")
            else:
                args = None
                break
        ret = m["returns"]
        if args is None or not (ret in ("other:VOID", "bool") or re.fullmatch(r"[ui]\d+", ret)):
            continue
        lines.append(f"    if (strcmp(name, {json.dumps(m['bgn_name'] or m['name'])}) == 0 || strcmp(name, {json.dumps(m['name'])}) == 0) {{")
        lines.append(f"        if (nargs != {len(m['params'])}) {{ snprintf(out, out_size, \"{len(m['params'])} arguments\"); return false; }}")
        call = f"{ty}_{m['name']}({', '.join(['a'] + args)})"
        if m.get("can_fail"):  # returns 0 or -1, and gives its value through the last parameter
            result = [] if ret == "other:VOID" else ["&result"]
            if result:
                bits = 8 if ret == "bool" else next(b for b in (8, 16, 32, 64) if b >= int(ret[1:]))
                lines.append(f"        {'bool' if ret == 'bool' else ('u' if ret[0] == 'u' else '') + f'int{bits}_t'} result = 0;")
            lines.append(f"        if ({ty}_{m['name']}({', '.join(['a'] + args + result)}) != 0) {{ snprintf(out, out_size, \"{FAILED}\"); return true; }}")
            call = "result"
        if ret == "other:VOID" and m.get("can_fail"):
            lines.append("        snprintf(out, out_size, \"()\");")
        elif ret == "other:VOID":
            lines.append(f"        {call};")
            lines.append("        snprintf(out, out_size, \"()\");")
        elif ret == "bool":
            lines.append(f"        snprintf(out, out_size, \"%s\", {call} ? \"true\" : \"false\");")
        elif ret[0] == "u":
            lines.append(f"        snprintf(out, out_size, \"%llu\", (unsigned long long)({call}));")
        else:
            lines.append(f"        snprintf(out, out_size, \"%lld\", (long long)({call}));")
        lines.append("        return true;")
        lines.append("    }")
    for key, it in byte_array_setters(struct):
        lines.append(f"    if (strcmp(name, {json.dumps(key)}) == 0) {{")
        lines.append("        VECTOR_OF(uint8_t) data;")
        lines.append("        memset(&data, 0, sizeof(data));")
        lines.append("        data.data = (uint8_t*)malloc(nargs + 1);")
        lines.append("        for (size_t i = 0; i < nargs; i++) data.data[i] = (uint8_t)args[i];")
        lines.append("        data.size = nargs;")
        # the struct owns the array that it takes, and its free function releases it; one that the
        # next call replaces is released here
        lines.append("        static uint8_t* taken = NULL;")
        lines.append(f"        bool ok = {it['set_name']}(a, data);")
        lines.append("        free(ok ? taken : data.data);")
        lines.append("        if (ok) taken = data.data;")
        lines.append("        snprintf(out, out_size, \"%s\", ok ? \"true\" : \"false\");")
        lines.append("        return true;")
        lines.append("    }")
    lines += ["    snprintf(out, out_size, \"no function %s (or its parameters are not integers)\", name);", "    return false;", "}"]
    return "\n".join(lines) + "\n"


C_MAIN = r"""
/* decodes the input, copies it through the getters and setters, and encodes both; then runs
   the calls of the input (`name arg...` per line of the file after --calls) */
static int accessor_main(const uint8_t* input, size_t input_len, DecoderInput* decoder_input, int argc, char* argv[]) {
    (void)input;
    size_t cap = input_len * 2 > 1024 ? input_len * 2 : 1024;
    ENTRY a;
    memset(&a, 0, sizeof(a));
    int code = 0;
    AccessorR rr;
    memset(&rr, 0, sizeof(rr));
    AccessorR* r = &rr;
#if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
    FreeFunctionInput free_input;
    memset(&free_input, 0, sizeof(free_input));
#ifdef VECTOR_OF
    free_input.free = default_free;
#endif
#ifdef EBM_SCRATCH_ENCODER
    free_input.free = accessor_free_vector;
#endif
#ifdef EBM_DEALLOCATE
    free_input.deallocate = default_deallocate;
#endif
#define ACCESSOR_FREE() (ENTRY_free(&a, &free_input), accessor_free_encoded())
#else
#define ACCESSOR_FREE() accessor_free_encoded()
#endif
    if (ENTRY_decode(&a, decoder_input) != 0) {
        accessor_print_status("skipped", "decode -> encode failed");
        ACCESSOR_FREE();
        return 0;
    }
    char* expected = ACCESSOR_ENCODE_HEX(ENTRY, &a, cap, &code);
    if (!expected) {
        accessor_print_status("skipped", "decode -> encode failed");
        ACCESSOR_FREE();
        return 0;
    }
    ENTRY b = copy_ENTRY_ID(&a, r);
    char* got = ACCESSOR_ENCODE_HEX(ENTRY, &b, cap, &code);
    char error[64];
    snprintf(error, sizeof(error), "encode failed with code %d", code);
    accessor_print(r, expected, got ? got : "", got ? NULL : error);
    free(expected);
    free(got);
    for (int i = 3; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--calls") != 0) continue;
        FILE* fp = fopen(argv[i + 1], "r");
        if (!fp) break;
        char line[4096];
        while (fgets(line, sizeof(line), fp)) {
            char* words[17];
            size_t n = 0;
            for (char* t = strtok(line, " \t\r\n"); t && n < 17; t = strtok(NULL, " \t\r\n")) words[n++] = t;
            if (n == 0) continue;
            long long args[16];
            for (size_t k = 1; k < n; k++) args[k - 1] = strtoll(words[k], NULL, 0);
            char returned[256] = "";
            int before_code = 0, after_code = 0;
            char* before = ACCESSOR_ENCODE_HEX(ENTRY, &a, cap, &before_code);
            bool called = accessor_call(&a, words[0], args, n - 1, returned, sizeof(returned));
            char* after = ACCESSOR_ENCODE_HEX(ENTRY, &a, cap, &after_code);
            printf("CALL_RESULT {\"before\":");
            accessor_json_str(before ? before : "");
            if (!called) {
                printf(",\"error\":");
                accessor_json_str(returned);
            }
            else if (!after) {
                char e[64];
                snprintf(e, sizeof(e), "encode failed with code %d", after_code);
                printf(",\"returned\":");
                accessor_json_str(returned);
                printf(",\"encode_error\":");
                accessor_json_str(e);
            }
            else {
                printf(",\"returned\":");
                accessor_json_str(returned);
                printf(",\"encoded\":");
                accessor_json_str(after);
            }
            printf("}\n");
            free(before);
            free(after);
        }
        fclose(fp);
        break;
    }
    ACCESSOR_FREE();
    accessor_free_all();
    return 0;
}
"""


def c_code(structs, entry):
    """The copy functions of all the structs, the dispatcher of the calls on entry, and accessor_main."""
    lines = [C_PRELUDE]
    for sid, struct in structs.items():
        # unused: a struct that no copy reaches (-Wall of the C unictest)
        lines.append(f"__attribute__((unused)) static {struct['name']} copy_{sid}({struct['name']}* a, AccessorR* r);")
    lines.append(c_calls_code(entry))
    for sid, struct in structs.items():
        ty = struct["name"]
        lines.append(f"static {ty} copy_{sid}({ty}* a, AccessorR* r) {{")
        lines.append("    (void)a; (void)r;")
        lines.append(f"    {ty} b;")
        lines.append("    memset(&b, 0, sizeof(b));")
        has_properties = any(it["kind"] == "property" for it, action, _ in plan(struct) if action != "skip")
        if has_properties:
            lines.append("    size_t properties = 0, present = 0;")
        for it, action, reason in plan(struct):
            if action in ("skip", "derived"):
                lines.append(f"    accessor_skip(r, {json.dumps(reason)});")
                continue
            lines.append("    {")
            indent = "        "
            returns = it.get("get_returns") if it["kind"] == "property" else ""
            if it["get_style"] == "function":
                lines.append(f"        __typeof__({it['get_name']}(a)) g = {it['get_name']}(a);")
                src = "g"
            else:
                src = f"a->{it['get_name']}"
            if returns in ("pointer", "optional"):
                lines.append("        properties++;")
                lines.append("        if (!g) {" if returns == "pointer" else "        if (!g.has_value) {")
                lines.append("            r->absent++;")
                lines.append("        } else {")
                lines.append("            present++;")
                src = "(*g)" if returns == "pointer" else "g.value"
                indent = "            "
            if it["set_style"] == "function":
                lines.append(f"{indent}__typeof__({src}) v;")
                lines += [indent + ln for ln in c_convert(structs, "v", src, it["type"])]
                lines.append(f"{indent}if (!{it['set_name']}(&b, v)) {{")
                lines.append(f"{indent}    accessor_fail(r, {json.dumps('setter ' + it['set_name'] + ' returned false')});")
                lines.append(f"{indent}}} else {{")
                lines.append(f"{indent}    r->copied++;")
                lines.append(f"{indent}}}")
            else:
                lines += [indent + ln for ln in c_convert(structs, f"b.{it['set_name']}", src, it["type"])]
                lines.append(f"{indent}r->copied++;")
            if returns in ("pointer", "optional"):
                lines.append("        }")
            lines.append("    }")
        if has_properties:
            lines.append("    if (properties > 0 && present == 0) accessor_skip(r, \"union with no property present\");")
        lines.append("    return b;")
        lines.append("}")
    lines.append(C_MAIN.replace("ENTRY_ID", str(entry["id"])).replace("ENTRY", entry["name"]))
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- ada

# The accessor check of Ada is the package Accessor_Check: a copy function for each struct, the
# dispatcher of the calls, and Run. The types of the copies are read from the generated package.
ADA_SPEC = """with Bgn;

package Accessor_Check is
   procedure Run (Format : String; Data : Bgn.Bytes; Calls_File : String);
end Accessor_Check;
"""

ADA_PRELUDE = r"""with Ada.Strings.Fixed;
with Ada.Strings.Unbounded;
with Ada.Text_IO;
with @PACKAGE@;

--  the accessor check of unictest (script/unictest_accessor.py)
package body Accessor_Check is
   use Ada.Strings.Unbounded;
   use type Bgn.U8, Bgn.U64;

   Copied, Absent : Natural := 0;
   Skipped, Failures : Unbounded_String;

   type Skip_Count is record
      Reason : Unbounded_String;
      Count  : Natural := 0;
   end record;
   Skips      : array (1 .. 32) of Skip_Count;
   Skip_Kinds : Natural := 0;

   subtype Number is Long_Long_Long_Integer;
   type Numbers is array (Positive range <>) of Number;

   function Image (N : Natural) return String is (Ada.Strings.Fixed.Trim (N'Image, Ada.Strings.Both));

   function Text_Of (N : Number) return String is (Ada.Strings.Fixed.Trim (N'Image, Ada.Strings.Both));

   function Text_Of (B : Boolean) return String is (if B then "true" else "false");

   function Hex_Of (Data : Bgn.Bytes) return String is
      Digit : constant String := "0123456789abcdef";
      R     : String (1 .. Data'Length * 2);
      I     : Natural := 0;
   begin
      for B of Data loop
         R (I + 1) := Digit (Natural (B / 16) + 1);
         R (I + 2) := Digit (Natural (B mod 16) + 1);
         I := I + 2;
      end loop;
      return R;
   end Hex_Of;

   function Quote (S : String) return String is
      R : Unbounded_String;
   begin
      for C of S loop
         if C in '"' | '\' then
            Append (R, '\' & C);
         elsif C in ' ' .. '~' then
            Append (R, C);
         else
            Append (R, "\u00" & Hex_Of ([Bgn.U8 (Character'Pos (C))]));
         end if;
      end loop;
      return '"' & To_String (R) & '"';
   end Quote;

   procedure Skip (Reason : String) is
   begin
      for S of Skips (1 .. Skip_Kinds) loop
         if S.Reason = Reason then
            S.Count := S.Count + 1;
            return;
         end if;
      end loop;
      Skip_Kinds := Skip_Kinds + 1;
      Skips (Skip_Kinds) := (To_Unbounded_String (Reason), 1);
   end Skip;

   procedure Fail (Reason : String) is
   begin
      if Length (Failures) > 0 then
         Append (Failures, ",");
      end if;
      Append (Failures, Quote (Reason));
   end Fail;

"""


def ada_copy_statement(spec, structs_by_name, variable, type_, depth=0):
    """The statement that replaces each struct in the variable by a copy of it, or None if there is none."""
    if type_ in structs_by_name:
        return f"{variable} := Copy_{structs_by_name[type_]} ({variable});"
    element = f"E{depth}"
    if type_ in spec.arrays:
        inner = ada_copy_statement(spec, structs_by_name, element, spec.bare(spec.arrays[type_]), depth + 1)
        return inner and f"for {element} of {variable} loop {inner} end loop;"
    if type_ in spec.vectors:
        of = spec.bare(spec.vectors[type_])
        package = spec.vector_package(type_)
        inner = ada_copy_statement(spec, structs_by_name, element, of, depth + 1)
        return inner and (f"for I{depth} in 1 .. {package}.Length ({variable}) loop declare {element} : {spec.qualified(of)} := "
                          f"{package}.Element ({variable}, I{depth} - 1); begin {inner} {package}.Replace ({variable}, I{depth} - 1, {element}); end; end loop;")
    return None


def ada_copy_code(structs, spec, sid, struct):
    names = {s["name"]: i for i, s in structs.items()}
    components = {n: spec.bare(t) for n, t in spec.records.get(struct["name"], [])}
    ty = spec.qualified(struct["name"])
    lines = [f"   function Copy_{sid} (A : {ty}) return {ty} is", f"      B : {ty};", "      Done : Boolean := True;",
             "      Properties, Present : Natural := 0;", "   begin"]
    for it, action, reason in plan(struct):
        if action in ("skip", "derived"):
            lines.append(f"      Skip ({ada_string(reason)});")
            continue
        optional = it["get_style"] == "function" and it["get_returns"] == "optional"
        if it["get_style"] == "function":
            type_ = spec.functions[struct["name"], it["get_name"]][1]
            get = f"{spec.name}.{it['get_name']} (A)"
        else:
            type_ = components[it["get_name"]]
            get = f"A.{it['get_name']}"
        copy = [f"declare V : {spec.qualified(type_)} := {get}; begin"]
        inner = ada_copy_statement(spec, names, "V", type_)
        if inner:
            copy.append("   " + inner)
        if it["set_style"] == "function":
            copy.append(f"   {spec.name}.{it['set_name']} (B, V, Done);")
            copy.append(f"   if Done then Copied := Copied + 1; else Fail ({ada_string('setter ' + it['set_name'] + ' returned false')}); end if;")
        else:
            copy.append(f"   B.{it['set_name']} := V;")
            copy.append("   Copied := Copied + 1;")
        copy.append("end;")
        if optional:
            lines.append("      Properties := Properties + 1;")
            lines.append(f"      if {spec.name}.Has_{it['get_name'].removeprefix('Get_')} (A) then")
            lines.append("         Present := Present + 1;")
            lines += ["         " + x for x in copy]
            lines += ["      else", "         Absent := Absent + 1;", "      end if;"]
        else:
            lines += ["      " + x for x in copy]
    lines += ["      if Properties > 0 and then Present = 0 then", '         Skip ("union with no property present");', "      end if;",
              "      return B;", f"   end Copy_{sid};", ""]
    return lines


def ada_string(text):
    return '"' + text.replace('"', '""') + '"'


def ada_calls_code(spec, struct):
    """A dispatcher of the methods of the struct whose parameters are integers or bools. Result is
    the text of what it returns, or the reason why it was not called."""
    ty = spec.qualified(struct["name"])
    lines = [f"   procedure Call (A : in out {ty}; Name : String; Args : Numbers; Called : out Boolean; Result : out Unbounded_String) is", "   begin",
             "      Called := True;", '      Result := To_Unbounded_String ("()");']

    def text_of(expr, type_):
        return f"Text_Of ({expr})" if type_ == "Boolean" else f"Text_Of (Number ({expr}))"

    def is_simple(type_):
        return type_ == "Boolean" or type_ in spec.enums or re.fullmatch(r"Bgn\.[UI]\d+", type_)

    def branch(key, count, body):
        lines.append(f"      if Name = {ada_string(key)} then")
        if count is not None:
            lines.append(f"         if Args'Length /= {count} then")
            lines.append(f'            Called := False; Result := To_Unbounded_String ("{count} arguments"); return;')
            lines.append("         end if;")
        lines.extend("         " + x for x in body)
        lines.append("         return;")
        lines.append("      end if;")

    for m in struct.get("methods", []):
        params, result = spec.functions.get((struct["name"], m["name"]), (None, None))
        if params is None:
            continue
        out = {n: t for n, mode, t in params if mode == "out"}
        given = [(n, t) for n, mode, t in params if mode != "out"]
        if any(mode == "in out" for _, mode, _ in params) or not all(is_simple(t) for _, t in given):
            continue
        if (result and not is_simple(result)) or ("Result" in out and not is_simple(out["Result"])):
            continue
        args = ["A"] + [f"{n} => " + (f"Args ({i}) /= 0" if t == "Boolean" else f"{spec.qualified(t)} (Args ({i}))") for i, (n, t) in enumerate(given, 1)]
        name = f"{spec.name}.{m['name']}"
        if out:
            args += [f"{n} => Out_{n}" for n in out]
            body = ["declare", *(f"   Out_{n} : {spec.qualified(t)};" for n, t in out.items()), "begin", f"   {name} ({', '.join(args)});"]
            if "St" in out:
                body.append(f"   if not Out_St.Ok then Result := To_Unbounded_String ({ada_string(FAILED)}); return; end if;")
            if "Result" in out:
                body.append(f"   Result := To_Unbounded_String ({text_of('Out_Result', out['Result'])});")
            body.append("end;")
        elif result:
            body = [f"Result := To_Unbounded_String ({text_of(f'{name} (' + ', '.join(args) + ')', result)});"]
        else:
            body = [f"{name} ({', '.join(args)});"]
        branch(m["bgn_name"], len(given), body)
    for key, it in byte_array_setters(struct):
        branch(key, None, ["declare", "   V : Bgn.Byte_Vector;", "   Done : Boolean;", "begin",
                           "   for X of Args loop Bgn.Byte_Vectors.Append (V, Bgn.U8 (X)); end loop;",
                           f"   {spec.name}.{it['set_name']} (A, V, Done);", "   Result := To_Unbounded_String (Text_Of (Done));", "end;"])
    lines += ["      Called := False;", '      Result := To_Unbounded_String ("no function " & Name & " (or its parameters are not integers)");', "   end Call;", ""]
    return lines


ADA_RUN = r"""   procedure Run_@NAME@ (Data : Bgn.Bytes; Calls_File : String) is
      A     : @TYPE@;
      Input : Bgn.Cursor := Bgn.Start (Data);
      St    : Bgn.Status;

      function Encoded (Object : in out @TYPE@; St : out Bgn.Status) return String is
         Output : Bgn.Byte_Vector;
      begin
         @PACKAGE@.Encode (Object, Output, St);
         return (if St.Ok then Hex_Of (Bgn.Byte_Vectors.To_Bytes (Output)) else "");
      end Encoded;

      procedure Run_Call (Line : String) is
         Words : array (1 .. 300) of Unbounded_String;
         Count : Natural := 0;
         First : Natural := Line'First;
      begin
         for I in Line'First .. Line'Last + 1 loop
            if I > Line'Last or else Line (I) = ' ' then
               if I > First then
                  Count := Count + 1;
                  Words (Count) := To_Unbounded_String (Line (First .. I - 1));
               end if;
               First := I + 1;
            end if;
         end loop;
         if Count = 0 then
            return;
         end if;
         declare
            Args   : Numbers (1 .. Count - 1);
            Called : Boolean;
            Result : Unbounded_String;
            Before : constant String := Encoded (A, St);
         begin
            for I in Args'Range loop
               Args (I) := Number'Value (To_String (Words (I + 1)));
            end loop;
            Call (A, To_String (Words (1)), Args, Called, Result);
            declare
               After : constant String := Encoded (A, St);
            begin
               Ada.Text_IO.Put_Line
                 ("CALL_RESULT {""before"":" & Quote (Before)
                  & (if not Called then ",""error"":" & Quote (To_String (Result))
                     else ",""returned"":" & Quote (To_String (Result))
                          & (if St.Ok then ",""encoded"":" & Quote (After) else ",""encode_error"":" & Quote (Bgn.Image (St))))
                  & "}");
            end;
         end;
      end Run_Call;

      Calls : Ada.Text_IO.File_Type;
   begin
      @PACKAGE@.Decode (A, Data, Input, St);
      if St.Ok then
         declare
            Expected : constant String := Encoded (A, St);
         begin
            if St.Ok then
               declare
                  B   : @TYPE@ := Copy_@ID@ (A);
                  Got : constant String := Encoded (B, St);
               begin
                  Print (Expected, Got, St);
               end;
               if Calls_File /= "" then
                  Ada.Text_IO.Open (Calls, Ada.Text_IO.In_File, Calls_File);
                  while not Ada.Text_IO.End_Of_File (Calls) loop
                     Run_Call (Ada.Text_IO.Get_Line (Calls));
                  end loop;
                  Ada.Text_IO.Close (Calls);
               end if;
               return;
            end if;
         end;
      end if;
      Ada.Text_IO.Put_Line ("ACCESSOR_RESULT {""status"":""skipped"",""reason"":""decode -> encode failed""}");
   end Run_@NAME@;

"""

ADA_PRINT = r"""   procedure Print (Expected, Got : String; St : Bgn.Status) is
   begin
      for S of Skips (1 .. Skip_Kinds) loop
         Append (Skipped, (if Length (Skipped) > 0 then "," else "") & Quote (To_String (S.Reason)) & ":" & Image (S.Count));
      end loop;
      Ada.Text_IO.Put_Line
        ("ACCESSOR_RESULT {""copied"":" & Image (Copied) & ",""absent"":" & Image (Absent) & ",""skipped"":{" & To_String (Skipped)
         & "},""failures"":[" & To_String (Failures) & "],""expected"":" & Quote (Expected) & ",""got"":" & Quote (Got)
         & ",""encode_error"":" & (if St.Ok then "null" else Quote (Bgn.Image (St))) & "}");
   end Print;

"""


def ada_code(structs, entries, text, package):
    """{file: content} of the check. entries: {name of the format in the .bgn: its struct}; text: the generated file."""
    import ada_spec
    spec = ada_spec.Spec(text, package)
    lines = []
    for sid, struct in structs.items():
        ty = spec.qualified(struct["name"])
        lines.append(f"   function Copy_{sid} (A : {ty}) return {ty};")
    lines.append("")
    for sid, struct in structs.items():
        lines += ada_copy_code(structs, spec, sid, struct)
    body = ADA_PRELUDE.replace("@PACKAGE@", package) + ADA_PRINT + "\n".join(lines) + "\n"
    for entry in {s["id"]: s for s in entries.values()}.values():
        body += "\n".join(ada_calls_code(spec, entry)) + "\n"
        body += ADA_RUN.replace("@NAME@", entry["name"]).replace("@TYPE@", spec.qualified(entry["name"])).replace("@ID@", str(entry["id"])).replace("@PACKAGE@", package)
    body += "   procedure Run (Format : String; Data : Bgn.Bytes; Calls_File : String) is\n   begin\n"
    for name, entry in entries.items():
        body += f"      if Format = \"{name}\" then\n         Run_{entry['name']} (Data, Calls_File);\n      end if;\n"
    body += "   end Run;\nend Accessor_Check;\n"
    return {"accessor_check.ads": ADA_SPEC, "accessor_check.adb": body}
