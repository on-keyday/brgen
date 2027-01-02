// The formats that the viewer knows. Everything that says how the parts of a
// file are laid out comes from the generated decoders; this file only tells the
// formats apart and joins the parts that the definitions leave as plain bytes.
import * as png from "../gen/png.ts";
import * as gif from "../gen/gif.ts";
import * as zip from "../gen/zip.ts";
import * as elf from "../gen/elf.ts";
import * as wasm from "../gen/wasm.ts";
import { decode_at, part_of } from "./trace.ts";
import type { Decoded, Reader } from "./trace.ts";
import { group, leaf, node_of } from "./tree.ts";
import type { Context, TreeNode } from "./tree.ts";

export interface Problem { where: string; message: string; at: number }
export interface Opened { format: string; root: TreeNode; problems: Problem[] }

const latin1 = (bytes: Uint8Array) => Array.from(bytes, (b) => String.fromCharCode(b)).join("");
const utf8 = (bytes: Uint8Array) => new TextDecoder().decode(bytes);

/** One open file: its bytes, and the problems that were met on the way. */
class File {
    problems: Problem[] = [];
    bytes: Uint8Array;
    size: number;
    constructor(bytes: Uint8Array) {
        this.bytes = bytes;
        this.size = bytes.length;
    }

    decode(where: string, start: number, end: number, decode: (reader: Reader) => any): Decoded {
        if (start < 0 || start > Math.min(end, this.size)) {
            const message = `the offset ${start} is outside of the file`;
            this.problem(where, message, Math.min(Math.max(start, 0), this.size));
            return { part: { name: "", type: "", value: null, range: null, parts: null, complete: false }, end: start, error: new Error(message), error_at: start };
        }
        const decoded = decode_at(this.bytes, start, Math.min(end, this.size), decode);
        if (decoded.error) {
            this.problem(where, decoded.error.message, decoded.error_at);
        }
        return decoded;
    }

    problem(where: string, message: string, at: number): void {
        if (!this.problems.some((p) => p.where === where && p.at === at && p.message === message)) {
            this.problems.push({ where, message, at });
        }
    }
}

function row(name: string, decoded: Decoded, context: Context): TreeNode {
    if (!decoded.part.parts) {
        return { ...leaf(name, "", "could not be read", []), error: decoded.error?.message };
    }
    const node = node_of(name, decoded.part, context);
    if (decoded.error) {
        node.error = `${decoded.error.message} (at byte ${decoded.error_at})`;
    }
    return node;
}

/** The place in the file of a field that holds bytes. */
function place(raw: any, key: string): [number, number] {
    return part_of(raw)?.parts?.find((p) => p.name === key)?.range ?? [0, 0];
}

// ---------------------------------------------------------------- PNG

const png_chunks: Record<string, (reader: Reader) => any> = {
    IHDR: png.IHDR_decode, PLTE: png.PLTE_decode, cHRM: png.cHRM_decode, gAMA: png.gAMA_decode,
    hIST: png.hIST_decode, pHYs: png.pHYs_decode, sBIT: png.sBIT_decode, tIME: png.tIME_decode,
    tRNS: png.tRNS_decode,
};

function open_png(file: File): TreeNode {
    const context: Context = {
        module: png,
        extend: {
            Chunk(raw, self) {
                const decode = png_chunks[latin1(raw.header?.chunk_type ?? [])];
                if (!decode || !raw.data) {
                    return [];
                }
                const [start, end] = place(raw, "data");
                const name = latin1(raw.header.chunk_type);
                return [row("content", file.decode(name, start, end, decode), self)];
            },
        },
    };
    return row("PNG", file.decode("PNG", 0, file.size, png.PNGFile_decode), context);
}

// ---------------------------------------------------------------- GIF

function open_gif(file: File): TreeNode {
    const context: Context = { module: gif, extend: {} };
    return row("GIF", file.decode("GIF", 0, file.size, gif.Gif_decode), context);
}

// ---------------------------------------------------------------- ZIP

function find_end_of_central_directory(file: File): number {
    const bytes = file.bytes;
    for (let at = file.size - 22; at >= 0 && at >= file.size - 22 - 0xffff; at--) {
        if (bytes[at] === 0x50 && bytes[at + 1] === 0x4b && bytes[at + 2] === 5 && bytes[at + 3] === 6) {
            return at;
        }
    }
    return -1;
}

function open_zip(file: File): TreeNode {
    const context: Context = {
        module: zip,
        extend: {
            DosDateTime: (raw) => {
                if (!raw.date || !raw.time) {
                    return [];
                }
                const two = (n: number) => String(n).padStart(2, "0");
                const { date, time } = raw;
                return [leaf("(as text)", "", `${zip.DosDate_year(date)}-${two(date.month)}-${two(date.day)} `
                    + `${two(time.hour)}:${two(time.minute)}:${two(zip.DosTime_second(time))}`, [])];
            },
        },
    };
    const end_at = find_end_of_central_directory(file);
    if (end_at < 0) {
        // no directory (the file is cut): read the sections from the start
        file.problem("ZIP", "there is no end of central directory record", file.size);
        return row("ZIP", file.decode("ZIP", 0, file.size, zip.Zip_decode), context);
    }
    const end = file.decode("end of central directory", end_at, file.size, zip.Section_decode);
    const rows: TreeNode[] = [];
    const info: any = end.error ? null : zip.Section_get_body(end.part.value);
    let at = info ? info.centralDirOffset : 0;
    for (let i = 0; info && i < info.numEntriesTotal; i++) {
        const entry = file.decode(`directory entry ${i}`, at, end_at, zip.Section_decode);
        if (entry.error) {
            rows.push(row(`entry ${i}`, entry, context));
            break;
        }
        const body = zip.Section_get_body(entry.part.value) as zip.CentralDirEntry;
        if (entry.part.value.sectionType !== 0x0201) {
            file.problem(`directory entry ${i}`, "is not a central directory entry", at);
            break;
        }
        at = entry.end;
        const name = utf8(body.fileName);
        const local = file.decode(`local file ${name}`, body.relativeOffsetOfLocalHeader, end_at, zip.Section_decode);
        const parts = [row("directory entry", entry, context), row("local file", local, context)];
        if (!local.error && (body.generalPurposeBitFlag & 8) && body.compressedSize > 0) {
            // the size is after the data, so the local header has 0
            const start = local.end;
            parts.push(leaf("data", `u8[${body.compressedSize}]`, "size from the directory entry",
                [[start, Math.min(start + body.compressedSize, file.size)]]));
        }
        rows.push(group(`entry ${i}`, name, parts));
    }
    rows.push(row("end of central directory", end, context));
    return group("ZIP", `${rows.length - 1} entries`, rows);
}

// ---------------------------------------------------------------- ELF

function open_elf(file: File): TreeNode {
    let names: Uint8Array | null = null;
    const context: Context = {
        module: elf,
        extend: {
            ProgramHeader: (raw) => {
                const name = Object.entries(elf.ProgramHeaderType).find((e) => e[1] === raw.type)?.[0];
                return name ? [leaf("(type)", "", `ProgramHeaderType.${name}`, [])] : [];
            },
            SectionHeader: (raw) => {
                const name = section_name(raw);
                return name === null ? [] : [leaf("(name)", "", JSON.stringify(name), [])];
            },
        },
    };
    const section_name = (raw: any): string | null => {
        if (!names || raw.name >= names.length) {
            return null;
        }
        const end = names.indexOf(0, raw.name);
        return utf8(names.subarray(raw.name, end < 0 ? names.length : end));
    };
    const decoded = file.decode("ELF", 0, file.size, elf.ELF_decode);
    if (!decoded.error) {
        const headers = elf.ELF_get_section_headers(decoded.part.value);
        const table = headers?.[decoded.part.value.elf_header.section_header_name_index];
        names = (table ? elf.SectionHeader_get_data(table) : null) ?? null;
    }
    return row("ELF", decoded, context);
}

// ---------------------------------------------------------------- WASM

/** a count and then that many entries: the definition has no format for it */
function wasm_vector(file: File, where: string, start: number, end: number, decode: (r: Reader) => any, context: Context): TreeNode[] {
    const count = file.decode(where, start, end, wasm.Uint32_decode);
    const rows = [row("count", count, context)];
    let at = count.end;
    for (let i = 0; !count.error && i < count.part.value.value; i++) {
        const entry = file.decode(`${where} ${i}`, at, end, decode);
        rows.push(row(`[${i}]`, entry, context));
        if (entry.error) {
            break;
        }
        at = entry.end;
    }
    return rows;
}

const wasm_sections: Record<number, [string, (reader: Reader) => any]> = {
    [wasm.WasmSectionId.Type]: ["type", wasm.WasmTypeEntry_decode],
    [wasm.WasmSectionId.Import]: ["import", wasm.WasmImportEntry_decode],
    [wasm.WasmSectionId.Function]: ["function", wasm.Uint32_decode],
    [wasm.WasmSectionId.Table]: ["table", wasm.TableType_decode],
    [wasm.WasmSectionId.Memory]: ["memory", wasm.MemoryType_decode],
    [wasm.WasmSectionId.Export]: ["export", wasm.WasmExportEntry_decode],
    [wasm.WasmSectionId.Code]: ["code", wasm.WasmCodeEntry_decode],
};

function open_wasm(file: File): TreeNode {
    const context: Context = {
        module: wasm,
        extend: {
            WasmSection(raw, self) {
                if (!raw.content) {
                    return [];
                }
                const [start, end] = place(raw, "content");
                if (raw.header.id === wasm.WasmSectionId.Custom) {
                    return [row("name", file.decode("custom section", start, end, wasm.WasmName_decode), self)];
                }
                const known = wasm_sections[raw.header.id];
                if (!known) {
                    return [];
                }
                const rows = wasm_vector(file, known[0], start, end, known[1], self);
                return [group("entries", `${rows.length - 1}`, rows)];
            },
        },
    };
    return row("WASM", file.decode("WASM", 0, file.size, wasm.WasmModule_decode), context);
}

// ----------------------------------------------------------------

const formats: [name: string, magic: string, open: (file: File) => TreeNode][] = [
    ["PNG", "\x89PNG", open_png],
    ["GIF", "GIF8", open_gif],
    ["ZIP", "PK\x03\x04", open_zip],
    ["ZIP", "PK\x05\x06", open_zip],
    ["ELF", "\x7fELF", open_elf],
    ["WASM", "\0asm", open_wasm],
];

export const format_names = [...new Set(formats.map((f) => f[0]))];

/** null: none of the formats begins like this file */
export function open_file(bytes: Uint8Array): Opened | null {
    const head = latin1(bytes.subarray(0, 8));
    for (const [format, magic, open] of formats) {
        if (head.startsWith(magic)) {
            const file = new File(bytes);
            return { format, root: open(file), problems: file.problems };
        }
    }
    return null;
}
