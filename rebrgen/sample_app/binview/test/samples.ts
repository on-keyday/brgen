// Small files of each format, written byte by byte here and not with the
// generated encoders, so that a mistake in a definition is not in both.
import { crc32 } from "node:zlib";

const ascii = (s: string) => Buffer.from(s, "latin1");
const le16 = (...v: number[]) => Buffer.concat(v.map((n) => { const b = Buffer.alloc(2); b.writeUInt16LE(n); return b; }));
const le32 = (...v: number[]) => Buffer.concat(v.map((n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n); return b; }));
const be32 = (...v: number[]) => Buffer.concat(v.map((n) => { const b = Buffer.alloc(4); b.writeUInt32BE(n); return b; }));

function chunk(type: string, data: Buffer): Buffer {
    const body = Buffer.concat([ascii(type), data]);
    return Buffer.concat([be32(data.length), body, be32(crc32(body))]);
}

export const png = Buffer.concat([
    ascii("\x89PNG\r\n\x1a\n"),
    chunk("IHDR", Buffer.concat([be32(300, 2), Buffer.from([8, 2, 0, 0, 0])])),
    chunk("tIME", Buffer.from([0x07, 0xea, 12, 29, 1, 2, 3])),
    chunk("IEND", Buffer.alloc(0)),
]);

export const gif = Buffer.concat([
    ascii("GIF89a"), le16(3, 2), Buffer.from([0b1_010_0_000, 0, 0]),
    Buffer.from([1, 2, 3, 4, 5, 6]),
    Buffer.from([0x21, 0xf9, 4, 0, 0, 0, 0, 0]),
    Buffer.from([0x2c]), le16(0, 0, 3, 2), Buffer.from([0]),
    Buffer.from([2, 2, 0x44, 1, 0]), ascii(";"),
]);

/** `late_size`: the sizes are written after the data, as programs that write to a pipe do */
export function zip(late_size: boolean): Buffer {
    const data = ascii("hello");
    const crc = crc32(data);
    const time = (13 << 11) | (45 << 5) | 15; // 13:45:30
    const date = ((2026 - 1980) << 9) | (12 << 5) | 29;
    const head = (known: boolean) => Buffer.concat([
        le16(20, late_size ? 8 : 0, 0, time, date), known ? le32(crc, 5, 5) : le32(0, 0, 0), le16(5, 0),
    ]);
    const local = Buffer.concat([ascii("PK\x03\x04"), head(!late_size), ascii("a.txt"), data,
        late_size ? Buffer.concat([ascii("PK\x07\x08"), le32(crc, 5, 5)]) : Buffer.alloc(0)]);
    const entry = Buffer.concat([ascii("PK\x01\x02"), le16(20), head(true), le16(0, 0, 0), le32(0, 0), ascii("a.txt")]);
    return Buffer.concat([local, entry, ascii("PK\x05\x06"), le16(0, 0, 1, 1), le32(entry.length, local.length), le16(0)]);
}

export function elf(osabi = 0): Buffer {
    const names = ascii("\0.names\0");
    const q = (n: number) => { const b = Buffer.alloc(8); b.writeBigUInt64LE(BigInt(n)); return b; };
    const header = Buffer.concat([
        ascii("\x7fELF"), Buffer.from([2, 1, 1, osabi, 0, 0, 0, 0, 0, 0, 0, 0]), le16(2, 62), le32(1),
        q(0x400000), q(64), q(64 + 56 + names.length), le32(0), le16(64, 56, 1, 64, 2, 1),
    ]);
    const program = Buffer.concat([le32(1, 5), q(0), q(0x400000), q(0x400000), q(64), q(64), q(4096)]);
    const section = (name: number, type: number, offset: number, size: number) =>
        Buffer.concat([le32(name, type), q(0), q(0), q(offset), q(size), le32(0, 0), q(1), q(0)]);
    return Buffer.concat([header, program, names, section(0, 0, 0, 0), section(1, 3, 120, names.length)]);
}

export const wasm = Buffer.concat([
    ascii("\0asm"), le32(1),
    Buffer.from([1, 7, 1, 0x60, 2, 0x7f, 0x7f, 1, 0x7f]), // (i32, i32) -> i32
    Buffer.from([3, 2, 1, 0]),
    Buffer.from([7, 7, 1, 3]), ascii("add"), Buffer.from([0, 0]),
    Buffer.from([10, 0x89, 0, 1, 7, 0, 0x20, 0, 0x20, 1, 0x6a, 0x0b]), // the size in 2 bytes
]);
