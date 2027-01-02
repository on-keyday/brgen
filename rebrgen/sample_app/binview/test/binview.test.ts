// node --test   (after node build.mjs)
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { runInNewContext } from "node:vm";
import { open_file } from "../src/formats.ts";
import type { Opened } from "../src/formats.ts";
import { find_byte } from "../src/tree.ts";
import type { TreeNode } from "../src/tree.ts";
import * as samples from "./samples.ts";

const all: Record<string, Buffer> = {
    PNG: samples.png, GIF: samples.gif, ZIP: samples.zip(false), ELF: samples.elf(), WASM: samples.wasm,
};

function at(opened: Opened, path: string): TreeNode {
    let node = opened.root;
    for (const name of path.split("/")) {
        const found = node.children?.().find((c) => c.name === name);
        assert.ok(found, `${path}: no ${name} under ${node.name}`);
        node = found;
    }
    return node;
}

function check(opened: Opened, path: string, text: string, ranges: number[][]): void {
    const node = at(opened, path);
    assert.equal(node.text, text, path);
    assert.deepEqual(node.ranges(), ranges, path);
}

/** opens every row, as a user who clicks everything would */
function walk(node: TreeNode, size: number): number {
    for (const [start, end] of node.ranges()) {
        assert.ok(0 <= start && start < end && end <= size, `${node.name}: ${start}..${end} of ${size}`);
    }
    return 1 + (node.children?.() ?? []).reduce((n, c) => n + walk(c, size), 0);
}

test("png", () => {
    const o = open_file(samples.png)!;
    check(o, "chunks/[0]/content/width", "300 (0x12c)", [[16, 20]]);
    check(o, "chunks/[0]/content/color_type", "2 = ColorType.truecolor", [[25, 26]]);
    check(o, "chunks/[1]/content/year", "2026 (0x7ea)", [[41, 43]]);
    assert.deepEqual(o.root.ranges(), [[0, samples.png.length]]);
    assert.deepEqual(o.problems, []);
});

test("gif: fields of bits, unnamed fields, and bytes that are peeked", () => {
    const o = open_file(samples.gif)!;
    check(o, "logicalScreen/colorResolution", "2", [[10, 11]]);
    check(o, "globalColorTable/[1]/colors", "04 05 06", [[16, 19]]);
    check(o, "blocks/[0]/extension/data/blocks/[0]/size", "4", [[21, 22]]);
    check(o, "blocks/[0]/extension/data/(unnamed)", "00", [[26, 27]]);
    assert.deepEqual(at(o, "blocks/[0]/extension/data").children!().map((c) => c.name), ["blocks", "(unnamed)"]);
    assert.deepEqual(o.root.ranges(), [[0, samples.gif.length]]);
});

test("zip", () => {
    const o = open_file(samples.zip(false))!;
    check(o, "entry 0/local file/body/body", '"hello"', [[35, 40]]);
    check(o, "entry 0/local file/body/header/lastModFileTime/(as text)", "2026-12-29 13:45:30", []);
    const late = open_file(samples.zip(true))!;
    check(late, "entry 0/data", "size from the directory entry", [[35, 40]]);
    assert.deepEqual([...o.problems, ...late.problems], []);
});

test("elf: positions inside a subrange", () => {
    const o = open_file(samples.elf())!;
    check(o, "elf_header/entry", "4194304 (0x400000)", [[24, 32]]);
    check(o, "program_headers/[0]/align", "4096 (0x1000)", [[112, 120]]);
    check(o, "section_headers/[1]/(name)", '".names"', []);
    assert.deepEqual(at(o, "section_headers/[1]/data").ranges(), [[120, 128]]);
    assert.deepEqual(o.problems, []);
});

test("wasm: numbers of more than one byte", () => {
    const o = open_file(samples.wasm)!;
    check(o, "sections/[0]/entries/[0]/params/types/[1]/type", "127 (0x7f) = Type.i32", [[14, 15]]);
    check(o, "sections/[3]/header/size", "9", [[31, 33]]);
    check(o, "sections/[2]/entries/[0]/name/bytes", '"add"', [[25, 28]]);
});

test("a byte leads to its field", () => {
    const o = open_file(samples.png)!;
    let node = o.root;
    const names = find_byte(o.root, 18).map((i) => (node = node.children!()[i]).name);
    assert.deepEqual(names, ["chunks", "[0]", "content", "width"]);
});

test("what was read before a failure is kept, with its place", () => {
    const o = open_file(samples.png.subarray(0, 50))!;
    check(o, "chunks/[0]/content/width", "300 (0x12c)", [[16, 20]]);
    check(o, "chunks/[1]/header/length", "7", [[33, 37]]);
    assert.equal(o.problems.length, 1);
    assert.equal(o.problems[0].at, 48);
    assert.equal(o.problems[0].message, "Chunk.crc: input ends: 4 bytes needed, 2 left");
    const elf = samples.elf(3); // osabi 3 is Linux
    assert.deepEqual(open_file(elf)!.problems, []);
    elf[6] = 2;
    const e = open_file(elf)!;
    check(e, "elf_header/version", "2", [[6, 7]]);
    assert.equal(at(e, "elf_header").error, "not read to the end");
    assert.equal(e.problems[0].at, 6); // the byte of the version, not the one after it
});

for (const [name, bytes] of Object.entries(all)) {
    test(`${name}: cut at every byte`, () => {
        for (let n = 0; n < bytes.length; n++) {
            const o = open_file(bytes.subarray(0, n));
            if (o) {
                walk(o.root, n);
                assert.ok(o.problems.length > 0 || (name === "PNG" || name === "WASM"), `${n} bytes: no problem reported`);
            }
        }
    });
    test(`${name}: every byte broken`, () => {
        for (let n = 0; n < bytes.length; n++) {
            for (const value of [0, 0xff, bytes[n] ^ 1, bytes[n] ^ 0x80]) {
                const broken = Buffer.from(bytes);
                broken[n] = value;
                const o = open_file(broken);
                if (o) {
                    walk(o.root, broken.length);
                }
            }
        }
    });
}

test("not a known file", () => {
    for (const bytes of ["", "P", "hello world"]) {
        assert.equal(open_file(Buffer.from(bytes)), null);
    }
});

test("cli", () => {
    const dir = mkdtempSync(join(tmpdir(), "binview-"));
    try {
        const run = (bytes: Buffer, ...args: string[]) => {
            writeFileSync(join(dir, "f"), bytes);
            return spawnSync(process.execPath, ["--no-warnings", join(import.meta.dirname, "../src/cli.ts"), ...args, join(dir, "f")], { encoding: "utf8" });
        };
        const found = run(samples.png, "--at", "0x12");
        assert.equal(found.status, 0, found.stderr);
        assert.match(found.stdout, /10\.\.14 +width: 300 \(0x12c\)\n$/);
        const cut = run(samples.png.subarray(0, 50), "--json");
        assert.equal(cut.status, 1);
        assert.equal(JSON.parse(cut.stdout).problems[0].at, 48);
        assert.equal(run(Buffer.from("hello")).status, 2);
    }
    finally {
        rmSync(dir, { recursive: true });
    }
});

// ---- the page, with a stand-in for the DOM (this does not show how it looks)

class Element {
    children: (Element | string)[] = [];
    parent: Element | null = null;
    dataset: Record<string, string> = {};
    style: Record<string, string> = {};
    listeners: Record<string, ((e: any) => void)[]> = {};
    className = ""; own = ""; hidden = false; scrollTop = 0; clientHeight = 360;
    get classList() {
        const change = (f: (set: Set<string>) => void) => {
            const set = new Set(this.className.split(" ").filter(Boolean));
            f(set);
            this.className = [...set].join(" ");
        };
        return { add: (n: string) => change((s) => s.add(n)), remove: (n: string) => change((s) => s.delete(n)) };
    }
    set textContent(text: string) { this.children = []; this.own = text; }
    get textContent(): string { return this.own + this.children.map((c) => typeof c === "string" ? c : c.textContent).join(""); }
    append(...parts: (Element | string)[]) {
        for (const part of parts) {
            if (typeof part !== "string") {
                part.remove();
                part.parent = this;
            }
            this.children.push(part);
        }
    }
    remove() {
        if (this.parent) {
            this.parent.children = this.parent.children.filter((c) => c !== this);
            this.parent = null;
        }
    }
    replaceChildren() { this.children = []; }
    addEventListener(name: string, f: (e: any) => void) { (this.listeners[name] ??= []).push(f); }
    fire(name: string, event: object = {}) { this.listeners[name]?.forEach((f) => f({ target: this, preventDefault() {}, stopPropagation() {}, ...event })); }
    scrollIntoView() {}
    all(f: (e: Element) => boolean): Element[] {
        return this.children.flatMap((c) => typeof c === "string" ? [] : [...(f(c) ? [c] : []), ...c.all(f)]);
    }
}

test("the page: rows light bytes, bytes select rows", async () => {
    const html = readFileSync(join(import.meta.dirname, "../dist/binview.html"), "utf8");
    assert.doesNotMatch(html.replace(/<script>[^]*<\/script>/, ""), /(?:src|href)=/);
    const script = /<script>([^]*)<\/script>/.exec(html)![1];
    const ids: Record<string, Element> = {};
    for (const [, id] of html.slice(0, html.indexOf("<script>")).matchAll(/id="(\w+)"/g)) {
        ids[id] = new Element();
    }
    const body = new Element();
    const document = Object.assign(new Element(), { body, getElementById: (id: string) => ids[id], createElement: () => new Element() });
    runInNewContext(script, { document, window: new Element(), TextDecoder });

    const open = async (bytes: Buffer) => {
        const copy = new Uint8Array(bytes);
        ids.file.fire("change", { target: { files: [{ name: "f", arrayBuffer: async () => copy.buffer }] } });
        await new Promise((r) => setTimeout(r, 0));
    };
    const lit = () => [...new Set(ids.rows.all((e) => e.className === "on").map((e) => Number(e.dataset.at)))];
    const selected = () => ids.tree.all((e) => /\bselected\b/.test(e.className)).map((e) => e.textContent);

    await open(samples.png);
    assert.match(ids.status.textContent, /^f: PNG, \d+ bytes$/);
    ids.rows.fire("click", { target: ids.rows.all((e) => e.dataset.at === "18")[0] });
    assert.deepEqual(selected(), ["width: 300 (0x12c)"]);
    assert.deepEqual(lit(), [16, 17, 18, 19]);
    ids.tree.all((e) => e.className === "row" && e.textContent.startsWith("height"))[0].fire("click");
    assert.deepEqual(lit(), [20, 21, 22, 23]);

    await open(samples.png.subarray(0, 50));
    assert.match(ids.problems.textContent, /byte 48/);
    await open(Buffer.from("hello"));
    assert.match(ids.status.textContent, /not one of/);
});
