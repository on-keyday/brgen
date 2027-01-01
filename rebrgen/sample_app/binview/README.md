# binview

Opens a PNG, GIF, ZIP, ELF or WASM file, shows what is in it as a tree, and
lights the bytes of the row that you select. A byte that you click selects its
row. All reading of the formats is done by the TypeScript that `ebm2ts` makes
from `example/{png,gif,zip,elf,wasm}.bgn`.

## Build

Needs Node.js 22.18 or later, and `ebmgen` and `ebm2ts` in `rebrgen/tool`
(or in the directory of `EBM_TOOL_DIR`). There are no packages to install.

```sh
node build.mjs     # makes gen/*.ts and dist/binview.html
node --test        # after the build
```

## Use

- Page: open `dist/binview.html` in a browser. It is one file and loads
  nothing else; the file that you open stays in the browser.
- Command line:

```sh
node src/cli.ts FILE                 # the tree
node src/cli.ts --depth 8 --max 100 FILE
node src/cli.ts --at 0x1c FILE       # which field has this byte
node src/cli.ts --json FILE
```

A damaged or cut file shows what could be read, and the place where it stopped.
The exit status is then 1. It is 2 when the file could not be read at all.

## Files

| File | What it does |
|---|---|
| `build.mjs` | runs the generators, joins everything into the page |
| `src/trace.ts` | keeps where each field was (see below) |
| `src/tree.ts` | decoded values to rows |
| `src/formats.ts` | tells the formats apart, and reads the parts that a definition leaves as bytes |
| `src/cli.ts`, `src/web.ts`, `src/page.html` | the two faces |

The decoders are made with `ebm2ts --trace`: they call the `trace` of the reader
at the start and at the end of each field, and `src/trace.ts` makes a tree of
these calls. The generated code is used as it is.

## Limits

- Fields of bits light the bytes that have one of their bits, not the bits.
- An array of numbers with more than 4096 elements has the bytes of the whole array only.
- A format whose definition has its own `fn decode` (the numbers of WASM) lights all of its bytes for each field.
- The whole file is in memory, and byte fields are copies of it (F7).
- ZIP64 and the component model of WASM are not read.
