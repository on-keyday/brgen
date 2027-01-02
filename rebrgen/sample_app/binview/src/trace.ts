// Keeps what the generated decoders tell about positions (`DecodeTrace`, made by ebm2ts --trace).
import type { DecodeTrace } from "../gen/png.ts"; // the same in every generated file

export type Range = [start: number, end: number];
export interface Reader { view: DataView; offset: number; trace?: DecodeTrace }

/** A field of a format or an element of an array: a node of the tree of what was read. */
export interface Part {
    name: string | number; // "": a field without a name
    type: string;
    value: any; // of a format that was not read to the end: the fields so far
    range: Range | null; // null: not bytes of the file
    parts: Part[] | null; // the fields or the elements; null if the decoder told of none
    complete: boolean;
}

const MAX_ELEMENTS = 4096; // that are kept of an array of numbers
const parts_of_value = new WeakMap<object, Part>();

const new_part = (name: string | number, type: string, range: Range | null): Part =>
    ({ name, type, value: undefined, range, parts: null, complete: false });

const is_object = (value: unknown): value is object => typeof value === "object" && value !== null;

class Recorder implements DecodeTrace {
    root: Part = new_part("", "", null);
    open: Part[] = [this.root];
    base: number; // where the view of the reader is in the file
    constructor(base: number) {
        this.base = base;
    }

    enter(type: string, value: object, at: number): void {
        const part = this.open[this.open.length - 1];
        if (part === this.root) {
            part.range = [this.base + at, this.base + at];
        }
        part.type = type;
        part.value = value;
        part.parts = [];
        parts_of_value.set(value, part);
    }

    begin(name: string | number, type: string, at: number, _bit: number, _lsb: boolean, source?: string): void {
        const parent = this.open[this.open.length - 1];
        // the positions in the bytes of another field (`source`) are not positions in the file
        const elsewhere = source !== undefined || parent.range === null;
        const part = new_part(name, type, elsewhere ? null : [this.base + at, this.base + at]);
        (parent.parts ??= []).push(part);
        this.open.push(part);
    }

    end(value: unknown, at: number, bit: number): void {
        const part = this.open.pop()!;
        part.value = value;
        part.complete = true;
        if (part.range) {
            part.range[1] = this.base + at + (bit > 0 ? 1 : 0);
        }
        if (is_object(value)) {
            parts_of_value.set(value, part);
        }
        else if (typeof part.name === "number" && part.name >= MAX_ELEMENTS) {
            this.open[this.open.length - 1].parts!.pop();
        }
    }

    leave(at: number): void {
        const part = this.open[this.open.length - 1];
        if (part === this.root) {
            part.range![1] = this.base + at;
        }
    }
}

export interface Decoded { part: Part; end: number; error: Error | null; error_at: number }

/** The text of an error and its byte in the file. A BgnError has its place, counted from the start of the view:
 * the text is made without it. Each generated file has its own class. */
function describe(e: any, start: number, reached: number): { error: Error; error_at: number } {
    if (e.name !== "BgnError") {
        return { error: e, error_at: reached };
    }
    const error = new Error(e.path ? `${e.path}: ${e.what}` : e.what);
    return { error, error_at: e.offset >= 0 ? start + e.offset : reached };
}

/** Runs a decoder on [start, end) of the file. What was read before a failure is kept. */
export function decode_at(bytes: Uint8Array, start: number, end: number, decode: (reader: Reader) => any): Decoded {
    const trace = new Recorder(start);
    const reader = { view: new DataView(bytes.buffer, bytes.byteOffset + start, end - start), offset: 0, trace };
    let error: unknown = null;
    try {
        decode(reader);
        trace.root.complete = true;
    }
    catch (e) {
        error = e;
    }
    const at = start + reader.offset;
    return { part: trace.root, end: at, ...(error ? describe(error, start, at) : { error: null, error_at: at }) };
}

/** What was told about an object or an array that a decoder made. */
export function part_of(value: object): Part | undefined {
    return parts_of_value.get(value);
}

/** The bytes of a part and of everything in it (which can be somewhere else), in the order of the file. */
export function ranges_of(part: Part): Range[] {
    const all: Range[] = [];
    const visit = (p: Part) => {
        if (p.range) {
            all.push(p.range);
        }
        p.parts?.forEach(visit);
    };
    visit(part);
    return merge(all);
}

export function merge(all: Range[]): Range[] {
    const sorted = all.filter((r) => r[0] < r[1]).sort((a, b) => a[0] - b[0]);
    const merged: Range[] = [];
    for (const range of sorted) {
        const last = merged[merged.length - 1];
        if (last && range[0] <= last[1]) {
            last[1] = Math.max(last[1], range[1]);
        }
        else {
            merged.push([range[0], range[1]]);
        }
    }
    return merged;
}
