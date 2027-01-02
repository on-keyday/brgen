// Driver of the cross language test for ebm2ts. See ../README.md for the protocol.
import { existsSync, readFileSync, writeSync } from "node:fs";
import { dirname, join } from "node:path";
import { pathToFileURL } from "node:url";

const ANONYMOUS = /^field\d+$/;

// Generated code throws a BgnError (ADR 0074), of the generated file: anything else is a crash.
function isCrash(e: any): boolean {
    return !(e instanceof Error && e.name === "BgnError");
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
        // $kind is the tag of an arm of a union (docs/decisions/0089)
        if (x === null || x === undefined || name.startsWith("$")) {
            continue;
        }
        if (ANONYMOUS.test(name) && typeof x === "object" && !Array.isArray(x) && !ArrayBuffer.isView(x)) {
            out.push(...members(x));
        } else {
            out.push(`${JSON.stringify(name)}:${dump(x)}`);
        }
    }
    return out;
}

const writeBuffer = new ArrayBuffer(1 << 20);

function run(mod: any, fmt: string, data: Uint8Array): string {
    const reader = { view: new DataView(data.buffer, data.byteOffset, data.byteLength), offset: 0 };
    const failed = (s: string, e: any) =>
        `"s":"${s}","c":${isCrash(e)},"e":${JSON.stringify(`${e?.constructor?.name}: ${e?.message}`)}`;
    let obj: any;
    try {
        obj = mod[`${fmt}_decode`](reader);
    } catch (e) {
        return failed("decode", e);
    }
    const head = `"n":${reader.offset},"v":${dump(obj)}`;
    const writer = { view: new DataView(writeBuffer), offset: 0 };
    try {
        mod[`${fmt}_encode`](writer, obj);
    } catch (e) {
        return `${head},${failed("encode", e)}`;
    }
    return `${head},"s":"ok","o":"${Buffer.from(writeBuffer, 0, writer.offset).toString("hex")}"`;
}

const [generated, cases, start] = process.argv.slice(2);
const mod = await import(pathToFileURL(generated).href);
// a format has another name in the code when the .bgn name is not one of TypeScript (データ is
// u30c7u30fcu30bf, ADR 0044): test_info.json next to the generated file has the names
const info = join(dirname(generated), "test_info.json");
const names: Record<string, string> = existsSync(info) ? (JSON.parse(readFileSync(info, "utf8")).type_names ?? {}) : {};
const lines = readFileSync(cases, "utf8").split("\n");
for (let i = Number(start); i < lines.length; i++) {
    if (lines[i] === "") {
        continue;
    }
    const [fmt, hex] = lines[i].split("\t");
    // a copy: the pool that Buffer.from uses would let a wrong offset read other data
    const res = run(mod, names[fmt] ?? fmt, new Uint8Array(Buffer.from(hex, "hex")));
    writeSync(1, `{"i":${i},${res}}\n`);
}
