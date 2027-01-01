// node src/cli.ts [options] FILE
import { readFileSync } from "node:fs";
import { parseArgs } from "node:util";
import { format_names, open_file } from "./formats.ts";
import { find_byte } from "./tree.ts";
import type { TreeNode } from "./tree.ts";
import type { Range } from "./trace.ts";

const usage = `usage: node src/cli.ts [options] FILE
  --depth N   levels to show (default 4)
  --max N     rows to show under one row (default 20)
  --at BYTE   show only the way to the field that has the byte (0x.. is hexadecimal)
  --json      print the tree as JSON (all levels unless --depth is given)
exit status: 0 read to the end, 1 read with problems, 2 not read at all
formats: ${format_names.join(", ")}`;

const show_ranges = (ranges: Range[]) => ranges.length === 0 ? "-"
    : ranges.slice(0, 3).map((r) => `${r[0].toString(16)}..${r[1].toString(16)}`).join(",") + (ranges.length > 3 ? ",..." : "");

function show(node: TreeNode, indent: number): string {
    const type = node.type ? ` <${node.type}>` : "";
    const error = node.error ? `  !! ${node.error}` : "";
    return `${show_ranges(node.ranges()).padEnd(18)} ${"  ".repeat(indent)}${node.name}${type}${node.text ? ": " + node.text : ""}${error}`;
}

function print(node: TreeNode, indent: number, depth: number, max: number): void {
    console.log(show(node, indent));
    if (!node.children || indent >= depth) {
        return;
    }
    const rows = node.children();
    for (const child of rows.slice(0, max)) {
        print(child, indent + 1, depth, max);
    }
    if (rows.length > max) {
        console.log(`${"".padEnd(18)} ${"  ".repeat(indent + 1)}... ${rows.length - max} more`);
    }
}

function to_json(node: TreeNode, depth: number): object {
    return {
        name: node.name, type: node.type || undefined, text: node.text || undefined, error: node.error,
        ranges: node.ranges(),
        children: node.children && depth > 0 ? node.children().map((c) => to_json(c, depth - 1)) : undefined,
    };
}

function fail(message: string): void {
    console.error(message);
    process.exitCode = 2;
}

function main(): void {
    const { values, positionals } = parseArgs({
        allowPositionals: true,
        options: {
            depth: { type: "string" }, max: { type: "string" }, at: { type: "string" },
            json: { type: "boolean" }, help: { type: "boolean", short: "h" },
        },
    });
    if (values.help) {
        console.log(usage);
        return;
    }
    const depth = values.depth === undefined ? (values.json ? Infinity : 4) : Number(values.depth);
    const max = Number(values.max ?? 20);
    const at = values.at === undefined ? null : Number(values.at);
    if (positionals.length !== 1 || [depth, max, at ?? 0].some(Number.isNaN)) {
        fail(usage);
        return;
    }
    const opened = open_file(readFileSync(positionals[0]));
    if (!opened) {
        fail(`${positionals[0]}: not one of ${format_names.join(", ")}`);
        return;
    }
    if (at !== null) {
        let node = opened.root;
        console.log(show(node, 0));
        find_byte(opened.root, at).forEach((index, i) => {
            node = node.children!()[index];
            console.log(show(node, i + 1));
        });
    }
    else if (values.json) {
        console.log(JSON.stringify({ format: opened.format, tree: to_json(opened.root, depth), problems: opened.problems }, null, 1));
    }
    else {
        print(opened.root, 0, depth, max);
    }
    for (const problem of opened.problems) {
        console.error(`problem in ${problem.where} at byte ${problem.at} (0x${problem.at.toString(16)}): ${problem.message}`);
        process.exitCode = 1;
    }
}

try {
    main();
}
catch (e) {
    fail(`${(e as Error).message}`);
}
