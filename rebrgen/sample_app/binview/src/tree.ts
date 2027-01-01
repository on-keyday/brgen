// Turns a decoded value into the rows that the CLI and the page show.
import { merge, ranges_of } from "./trace.ts";
import type { Part, Range } from "./trace.ts";

export interface TreeNode {
    name: string;
    type: string;
    text: string;
    ranges: () => Range[];
    children: (() => TreeNode[]) | null;
    error?: string;
}

export interface Context {
    module: any;
    /** rows that the application adds under an object, by its type */
    extend: Record<string, (raw: any, context: Context) => TreeNode[]>;
}

const text_decoder = new TextDecoder("utf-8", { fatal: true });

export function describe_bytes(bytes: Uint8Array): string {
    if (bytes.length === 0) {
        return "(empty)";
    }
    const head = bytes.subarray(0, 48);
    const more = bytes.length > head.length ? " ..." : "";
    let text = "";
    try {
        text = text_decoder.decode(head);
    }
    catch {
        text = "";
    }
    if (text !== "" && !/[\x00-\x1f\x7f]/.test(text)) {
        return JSON.stringify(text) + more;
    }
    return Array.from(head.subarray(0, 16), (b) => b.toString(16).padStart(2, "0")).join(" ")
        + (bytes.length > 16 ? ` ... (${bytes.length} bytes)` : "");
}

/** `= Name.member` if the type of the field is an enum of the format */
function enum_name(context: Context, type: string, value: unknown): string {
    const members = context.module[type] as Record<string, unknown> | undefined;
    if (typeof members !== "object") {
        return "";
    }
    const member = Object.keys(members).find((m) => Number(members[m]) === Number(value));
    return member === undefined ? ` = not in ${type}` : ` = ${type}.${member}`;
}

export function describe_scalar(value: unknown): string {
    if (typeof value === "number" || typeof value === "bigint") {
        return value > 9 && Number.isInteger(Number(value)) ? `${value} (0x${value.toString(16)})` : `${value}`;
    }
    return String(value);
}

export function leaf(name: string, type: string, text: string, ranges: Range[]): TreeNode {
    return { name, type, text, ranges: () => ranges, children: null };
}

function row_name(part: Part): string {
    return typeof part.name === "number" ? `[${part.name}]` : part.name || "(unnamed)";
}

/**
 * The rows of an object of which the decoder does not tell the fields: it made them from one group of bits,
 * or the definition of the format has its own `fn decode`.
 */
function rows_of_value(value: object, ranges: Range[]): TreeNode[] {
    return Object.entries(value).map(([key, v]) => {
        const name = Array.isArray(value) ? `[${key}]` : key;
        if (typeof v !== "object" || v === null) {
            return leaf(name, "", describe_scalar(v), ranges);
        }
        return { ...leaf(name, "", "", ranges), children: () => rows_of_value(v, ranges) };
    });
}

export function node_of(name: string, part: Part, context: Context): TreeNode {
    const { value, parts } = part;
    const node = { ...leaf(name, "", "", []), ranges: () => ranges_of(part) };
    if (!part.complete) {
        node.error = "not read to the end";
    }
    if (ArrayBuffer.isView(value)) {
        const bytes = value as Uint8Array;
        return { ...node, type: `u8[${bytes.length}]`, text: describe_bytes(bytes) };
    }
    if (!parts && value === undefined) {
        return { ...node, type: part.type };
    }
    if (!parts && (typeof value !== "object" || value === null)) {
        return { ...node, text: describe_scalar(value) + enum_name(context, part.type, value) };
    }
    const is_array = part.type.startsWith("[]");
    const extend = is_array ? undefined : context.extend[part.type];
    return {
        ...node,
        type: is_array ? `[${value?.length ?? parts!.length}]` : part.type,
        text: summary(value),
        children: () => {
            const rows = parts?.length ? parts.map((p) => node_of(row_name(p), p, context)) : rows_of_value(value ?? {}, ranges_of(part));
            if (extend) {
                rows.push(...extend(value, context));
            }
            return rows;
        },
    };
}

/** An object with one number (a varint, for example) shows it on its own row. */
function summary(value: any): string {
    const keys = Object.keys(value ?? {});
    if (!Array.isArray(value) && keys.length === 1 && ["number", "bigint"].includes(typeof value[keys[0]])) {
        return describe_scalar(value[keys[0]]);
    }
    return "";
}

export function group(name: string, text: string, children: TreeNode[]): TreeNode {
    return { name, type: "", text, ranges: () => merge(children.flatMap((c) => c.ranges())), children: () => children };
}

/** The path from the root to the smallest row that has the byte. */
export function find_byte(root: TreeNode, offset: number): number[] {
    const path: number[] = [];
    let node = root;
    while (node.children) {
        let best = -1;
        let best_size = Infinity;
        const rows = node.children();
        for (let i = 0; i < rows.length; i++) {
            const ranges = rows[i].ranges();
            if (ranges.some((r) => r[0] <= offset && offset < r[1])) {
                const size = ranges.reduce((n, r) => n + r[1] - r[0], 0);
                // of two rows with the same bytes, the one that explains them
                if (size < best_size || (size === best_size && rows[i].children && !rows[best].children)) {
                    best = i;
                    best_size = size;
                }
            }
        }
        if (best < 0) {
            break;
        }
        path.push(best);
        node = rows[best];
    }
    return path;
}
