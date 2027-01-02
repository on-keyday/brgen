# Two formats in one program

`run.py` generates the code of two `.bgn` files with one generator, puts both in one program
and compiles it (it does not run it). A name that a generator makes up must then not be the
same in the two files.

```bash
ninja -C built/native/Debug install       # the generators in tool/ are used
python test/two_formats/run.py            # all languages and pairs, about 2 minutes
python test/two_formats/run.py -l go,cpp -p same_ids
```

| language | how the two files meet |
|---|---|
| go | two files of `package main` |
| cpp | two headers in one translation unit |
| cpp-link | each header in its own translation unit, linked together; a type of one name with other members in the two units breaks the one definition rule without an error of the linker, so the script lists such names from the headers |
| cpp-namespace | two headers in one translation unit, each with its own `--namespace`: also two files that import the same format (dns and dnssec), which do not compile without it |
| c | two headers in one translation unit; the helper types (EncoderInput, DecoderInput, FreeFunctionInput) and the typedefs of arrays, vectors and optionals are defined once |
| c-versions | as c, with the second header standing for one of another version of ebm2c (another hash in `EBM_C_HELPERS`): it must stop with the `#error` of the helper types, which `known.json` says |
| swift | two files of one module (the second with `--no-runtime`) |
| dart | two libraries that one file imports, which names `BgnException` (the second is made with `--runtime-import`) |
| kotlin | two files of one package (the second with `--no-runtime`) |
| elixir | two files, each with its own root module (`Bgn.<name of the .bgn>`) |
| java, csharp | one outer class for each file (`--class-name`): the names inside them do not meet |

Zig, Rust, TypeScript and Python are not in the list: a file is a module of its own.

## The pairs

The names made up for the structs of the arms of a union are `tmp<id>` (Swift and Kotlin:
`_Struct<id>`), where the id is that of the statement in the EBM. Whether two files meet
depends on the ids: `same_ids` and `bson_msgpack` met when they were chosen, `unions` did not.
A change of ebmgen that moves the ids may move them apart; `known.json` then says that a known
failure is gone.

`runtime_states` has a subrange with an offset in both files: ebmgen adds a struct
`RuntimeState`, which holds the whole input, under that one name in each file.

### Names from the conditions of the arms (planned)

When the structs of the arms get names from the conditions that choose them instead of the
ids, a last pass over one file makes the names unique in that file: a name that is the same as
another one (a name of the `.bgn`, or one made from another arm) gets `_2`, `_3`, ... in the
order of the decode. That pass sees one file only. A made-up name of one file can still be the
same as a name of another file by chance; this test is where that shows.

## known.json

`"<language> <pair>": a part of the first error` for each failure that is known. The exit code
is 1 when a result is not the known one: a new failure, another error, or a known failure that
is gone (remove it).
