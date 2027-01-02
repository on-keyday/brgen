# Cross language test

`run.py` gives the same bytes to the code that several generators make from one `.bgn`
and reports where they do not agree. A round trip (`script/unictest.py`) does not see a
decoder and an encoder that are wrong in the same way; this does, if another language is right.

```bash
ninja -C built/native/Debug install             # the generators in tool/ are used
python test/cross_language/run.py               # all formats of test/inputs.json, 1 to 2 minutes
python test/cross_language/run.py -f websocket  # regular expression for <file.bgn>:<format>
python test/cross_language/run.py -l go,cpp -j 2
python test/cross_language/run.py -l go,java,ruby,lua,php,csharp,c,swift,kotlin,dart,elixir,ada,nim,odin,d  # languages that are not run by default
python test/cross_language/run.py -l go,python,ts,nast-go,nast-ts --nast-dir <directory>  # with nast2go and nast2ts, 3 to 4 minutes
python test/cross_language/run.py --source a.bgn:Format --input 01ff --input 80
```

Without `-l`, runs go, python, ts and cpp. Needs clang++, go and node (22.18 or later, which
runs `.ts` files); `-l java` also needs javac and java, `-l ruby` ruby, `-l lua` Lua 5.3 or later (`lua5.4` or `lua` on PATH, or the path in `LUA`), `-l php` PHP 8.1 or later (`php` on PATH, or the path in `PHP`), `-l csharp` the .NET 8
SDK, `-l c` clang, `-l swift` swiftc (on PATH, or the path in `SWIFTC`), `-l kotlin` kotlinc (on PATH, or the path in `KOTLINC`) and java, `-l dart` the Dart SDK (`dart` on PATH, or the path in `DART`), `-l elixir` Elixir 1.20 (`elixir` and `elixirc` on PATH), `-l nim` Nim 2 (`nim` on PATH, or the path in `NIM`), `-l odin` Odin (`odin` on PATH, or the path in `ODIN`), `-l d` LDC (`ldc2` on PATH, or the path in `LDC2`), `-l ada` gnatmake and gnatchop (GNAT with Ada 2022). The exit code is 1 when there is a new difference or a problem (no code, or code that does
not compile or load).

`nast-go` and `nast-ts` are nast2go and nast2ts of `src/core/nast`, which read the `.bgn` and not
the EBM: a difference between them and all others can also be an error of ebmgen. A format that they
refuse is in a `not supported` line. `NAST_BIN_DIR` can be given in place of `--nast-dir`.
`EBM_TOOL_DIR` gives another directory than `tool/` for ebmgen
and the ebm2* generators.

## Inputs

`test/inputs.json`, and the small formats of `cases/` (`cases/cases.json`), each of which shows one
known or past difference. They are only for this test: some do not compile in every language.

For each input: the input, cuts, changes of one byte, insertions,
removals, and bytes added at the end. For each format: small random inputs. `--seed`,
`--mutations` and `--random` control them; the same arguments give the same inputs.

## What is compared

| kind | |
|---|---|
| decode result | accepted or rejected (the messages are not compared) |
| consumed bytes | the position after decode |
| field values | names without case and `_`; the members of an unnamed union belong to the parent |
| encode result, encoded bytes | of the decoded object |
| crash | a panic, a sanitizer report, a hang, or an exception that is not from a check |

A difference says that at least one language is wrong, not which one. Agreement does not say
that the result is right.

Go runs twice (`go-std`: `io.Reader` / `io.Writer`; `go-slice`: slices, which also checks
`EncodedSize` and `Append`), and so does TypeScript (with and without `--use-bigint`). The same for
`nast-go` (its slice variant encodes with `Append`) and `nast-ts`. nast gives no value for an unnamed
field, so one that only the others have is not a difference.

`known.json` has the differences that are known. They are counted in one line each. A rule
applies only if the variants that do not give its message agree with each other, and, with
`variants`, if those that are not in the list agree with each other. `source` and `kinds` limit
it to a file and to kinds of difference.

`problems` has the sources whose generated code is known not to compile in a language, with a
part of the message of the compiler.
A run of all formats with all languages (every name of `-l`, no `-f` and no `--source`) also fails
when an item of `known.json` applied to no input: the difference is gone, so remove the item.
Differences whose rule is not decided yet: the width of integers.

For C and Odin, memory that `<format>_free` / `destroy_<format>` did not release, also after a decode that failed, is a problem.

## An object that is decoded into again

`--reuse` runs each language a second time with one object for all inputs of a format, and compares
that with the first run of the same language: what an earlier input left in the object, also one
that failed, must not be seen after the next decode. The languages are not compared with each
other. The decoders of TypeScript, Odin and D return a new object, so there is nothing to see for them.

```bash
python test/cross_language/run.py --reuse -l go,python,cpp,java,ruby,csharp,c
```

## Adding a language

1. A driver in `drivers/`. Arguments: `<file of cases> <index of the first case>`. A line of the
   file is `<format>\t<hex>`. For each case, print one line of JSON and flush it:
   `i` index, `s` one of `ok` `decode` `encode` (where it failed), `n` consumed bytes and
   `v` field values (both only if decode succeeded), `o` encoded hex (only for `ok`),
   `e` message, `c` true for a crash. With `EBM_CROSS_REUSE` in the environment, decode into
   one object for all cases of a format. A float is `"f:<hex of the f64 bits>"` or `"f:nan"`;
   a string is an array of bytes; absent members are left out. A language without u64 gives a
   negative 64 bit integer as `"i64:<value>"`; it is equal to `<value>` and to `<value>` + 2^64,
   and the last line counts the inputs where the second was used (`i64 taken as u64`). An object
   with the key `"#unread"` has members that the driver could not read (C, and Go in an array: a union whose getters
   need a state argument); a member that only the other side has is then not a difference, and
   the last line counts these inputs (`members a driver could not read`).
2. A subclass of `Language` in `run.py`, added to `LANGUAGES` (and to `DEFAULT_LANGUAGES` if
   it runs without `-l`).

After a death or a hang, `run.py` starts the driver again from the next case. The work
directory is removed at the end (`--keep` keeps it), and a source is not run when less than
4 GB are free (`--min-free-gb`).
