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


def load(test_info_path):
    """The accessor list of the test-info file: {struct id: struct}, or None if there is none."""
    path = pl.Path(test_info_path)
    if not path.exists():
        return None
    with open(path, encoding="utf-8") as f:
        info = json.load(f)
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
    steps = []
    for it in struct["items"]:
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
                    return entry.get("calls")
    return None


def normalize_return(value):
    """A return value as text: true / false / an integer / none (Rust's Ok(x) is x)."""
    text = str(value).strip()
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
    """The UNICTEST_ACCESSOR line for the output of a run with --accessor."""
    call_results = [json.loads(line[len(CALL_PREFIX):]) for line in stdout.splitlines() if line.startswith(CALL_PREFIX)]
    for line in stdout.splitlines():
        if line.startswith(RESULT_PREFIX):
            data = json.loads(line[len(RESULT_PREFIX):])
            if "status" in data:
                return summary_line(data["status"], data["reason"], data)
            status, reason = judge(data, data["expected"], data["got"], data.get("encode_error"))
            calls_text = ""
            if calls:
                passed, failures = judge_calls(calls, call_results)
                calls_text = f" calls={passed}/{len(calls)}"
                if failures and status != "fail":
                    status, reason = "fail", failures[0]
            return summary_line(status, reason, data, calls_text)
    return None


def python_run_calls(a, calls, encode):
    """Runs the calls on a; prints a CALL_RESULT line for each. encode(a) -> bytes."""
    for call in calls:
        res = {}
        try:
            res["before"] = encode(a).hex()
            res["returned"] = getattr(a, call["call"])(*call.get("args", []))
            res["encoded"] = encode(a).hex()
        except Exception as e:
            res["error"] = f"{type(e).__name__}: {e}"
        print(CALL_PREFIX + json.dumps({k: (v if not isinstance(v, bool) else str(v).lower()) for k, v in res.items()}, default=str))


def write_calls_file(calls, path):
    """The calls as lines of `name arg...` (bool as 0 / 1), for a program that reads no JSON."""
    with open(path, "w", encoding="utf-8") as f:
        for call in calls:
            f.write(" ".join([call["call"], *(str(int(a)) for a in call.get("args", []))]) + "\n")


def rust_calls_code(struct, crate):
    """A dispatcher of the methods of the struct whose parameters are integers or bools."""
    ty = f"{crate}::{struct['name']}"
    lines = [f"    pub fn call(a: &mut {ty}, name: &str, args: &[i128]) -> Result<String, String> {{",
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
    for value in vars(arm).values():
        if value is None:
            continue  # an inner union that is not set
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
    """The module of the copy functions of all the structs (and the dispatcher of the calls on entry)."""
    lines = [RUST_PRELUDE]
    if entry is not None:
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
