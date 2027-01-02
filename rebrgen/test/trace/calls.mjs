// node calls.mjs show MODULE FORMAT HEX : prints the calls of the trace, one on a line
// node calls.mjs same TRACED PLAIN : for each line "FORMAT HEX" of the input, decodes with both modules, and checks the calls
import { readFileSync } from "node:fs";
import { isDeepStrictEqual } from "node:util";

const text = (value) => JSON.stringify(value, (_, v) => typeof v === "bigint" ? Number(v) : ArrayBuffer.isView(v) ? `<${Buffer.from(v).toString("hex")}>` : v);
const reader = (bytes, trace) => ({ view: new DataView(bytes.buffer, bytes.byteOffset, bytes.length), offset: 0, trace });

async function show(file, format, hex) {
    const module = await import(file);
    let depth = 0;
    const print = (...parts) => console.log("  ".repeat(depth) + parts.filter((p) => p !== "").join(" "));
    const trace = {
        enter(type, _value, at) { print("enter", type, at); depth++; },
        begin(name, type, at, bit, lsb, source) { print("begin", text(name), type, `${at}.${bit}`, lsb ? "lsb" : "", source ? `in ${source}` : ""); depth++; },
        end(value, at, bit) { depth--; print("end", text(value), `${at}.${bit}`); },
        leave(at) { depth--; print("leave", at); },
    };
    try {
        module[`${format}_decode`](reader(Buffer.from(hex, "hex"), trace));
    }
    catch (e) {
        console.log(`error: ${e.message}`);
    }
}

async function same(traced, plain) {
    const [a, b] = [await import(traced), await import(plain)];
    for (const line of readFileSync(0, "utf8").split("\n").filter(Boolean)) {
        const [format, hex] = line.split(" ");
        check(a, b, format, Buffer.from(hex, "hex"));
    }
}

function check(a, b, format, bytes) {
    const open = [];
    const problems = [];
    let calls = 0;
    let last = -1;
    const close = (kind) => {
        const top = open.pop();
        if (top?.kind !== kind) {
            problems.push(`${kind} closes ${top?.kind}`);
        }
        return top ?? {};
    };
    const trace = {
        enter(type, value, at) { calls++; open.push({ kind: "enter", type, value, at }); },
        begin(name, type, at, bit, _lsb, source) {
            calls++;
            const elsewhere = source !== undefined || open.some((o) => o.elsewhere);
            open.push({ kind: "begin", name, type, at: at * 8 + bit, elsewhere, next: 0 });
            const parent = open[open.length - 2];
            if (typeof name === "number" && name !== parent.next++) {
                problems.push(`the element ${name} of ${parent.name} came as number ${parent.next - 1}`);
            }
        },
        end(_value, at, bit) {
            const { name, at: start, elsewhere } = close("begin");
            const end = at * 8 + bit;
            if (end < start || (!elsewhere && end > bytes.length * 8)) {
                problems.push(`${name}: ${start}..${end} bits`);
            }
        },
        leave(at) { close("enter"); last = at; },
    };
    const run = (module, r) => {
        try {
            return { value: module[`${format}_decode`](r), offset: r.offset };
        }
        catch (e) {
            return { error: e.message, offset: r.offset };
        }
    };
    const with_trace = run(a, reader(bytes, trace));
    const results = [with_trace, run(a, reader(bytes)), run(b, reader(bytes))];
    if (!isDeepStrictEqual(results[0], results[2]) || !isDeepStrictEqual(results[1], results[2])) {
        problems.push("the results differ");
    }
    if (!with_trace.error && (open.length !== 0 || last !== with_trace.offset)) {
        problems.push(`${open.length} calls are open, and the last leave is at ${last}, not ${with_trace.offset}`);
    }
    console.log(problems.length ? `FAIL ${problems.slice(0, 3).join("; ")}` : `ok ${calls} calls${with_trace.error ? ", decode failed" : ""}`);
}

await { show, same }[process.argv[2]](...process.argv.slice(3));
