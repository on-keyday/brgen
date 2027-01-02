// Driver of the cross language test for nast2ts. See ../README.md for the protocol.
import { existsSync, readFileSync, writeSync } from "node:fs";
import { dirname, join } from "node:path";
import { pathToFileURL } from "node:url";

// DecodeError and EncodeError are the errors of a check. An integer that a number cannot
// hold, and an absent member that a fn reads, are a RangeError with the name of the place.
function isCrash(e: any): boolean {
    return !(e instanceof mod.DecodeError || e instanceof mod.EncodeError || (e instanceof RangeError && /^\w+(::\w+)*: /.test(e.message)));
}

function floatText(v: number): string {
    if (v !== v) {
        return '"f:nan"';
    }
    const b = Buffer.alloc(8);
    b.writeDoubleBE(v);
    return `"f:${b.toString("hex")}"`;
}

function dump(v: any): string {
    switch (typeof v) {
        case "number":
            return Number.isInteger(v) && !Object.is(v, -0) ? BigInt(v).toString() : floatText(v);
        case "bigint":
            return v.toString();
        case "boolean":
            return v ? "1" : "0";
        case "string":
            return `[${Array.from(new TextEncoder().encode(v)).join(",")}]`;
        case "object":
            if (ArrayBuffer.isView(v) || Array.isArray(v)) {
                return `[${Array.from(v as any, dump).join(",")}]`;
            }
            return `{${members(v).join(",")}}`;
    }
    return `"unknown:${typeof v}"`;
}

function members(v: any): string[] {
    const out: string[] = [];
    for (const [name, x] of Object.entries(v)) {
        if (x === null || x === undefined || name.startsWith("$")) {
            continue;
        }
        out.push(`${JSON.stringify(name)}:${dump(x)}`);
    }
    return out;
}

function run(fmt: string, data: Uint8Array): string {
    const failed = (s: string, e: any) =>
        `"s":"${s}","c":${isCrash(e)},"e":${JSON.stringify(`${e?.constructor?.name}: ${e?.message}`)}`;
    if (typeof mod[`decode${fmt}`] !== "function") {
        return `"s":"refused"`;
    }
    let got: any;
    try {
        got = mod[`decode${fmt}`](data);
    } catch (e) {
        return failed("decode", e);
    }
    const head = `"n":${got.offset},"v":${dump(got.value)}`;
    try {
        const out = mod[`encode${fmt}`](got.value);
        return `${head},"s":"ok","o":"${Buffer.from(out).toString("hex")}"`;
    } catch (e) {
        return `${head},${failed("encode", e)}`;
    }
}

const [generated, cases, start] = process.argv.slice(2);
const mod = await import(pathToFileURL(generated).href);
// the names that nast2ts gave to the formats (u30c7u30fcu30bf for データ, ADR 0044): test_info.json
// next to the generated file
const info = join(dirname(generated), "test_info.json");
const names: Record<string, string> = existsSync(info) ? (JSON.parse(readFileSync(info, "utf8")).type_names ?? {}) : {};
const lines = readFileSync(cases, "utf8").split("\n");
for (let i = Number(start); i < lines.length; i++) {
    if (lines[i] === "") {
        continue;
    }
    const [fmt, hex] = lines[i].split("\t");
    // a copy: the pool that Buffer.from uses would let a wrong offset read other data
    const res = run(names[fmt] ?? fmt, new Uint8Array(Buffer.from(hex, "hex")));
    writeSync(1, `{"i":${i},${res}}\n`);
}
