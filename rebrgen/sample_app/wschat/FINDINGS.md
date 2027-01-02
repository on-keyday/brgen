# FINDINGS: using the C code from ebm2c as a user (wschat)

What I wanted to do, what happened, how the app avoids it, and where a fix belongs.
The generated code was not changed by hand. Checked last on int-0102a (566a13162).

Round 1 was on the first glue; in round 2 (int-1229f) I rewrote the glue of `src/wsio.c` from
`web/doc/content/docs/rebrgen/c_output.md` and the comments of the generated header only. The numbers are those
of the round that found each point.

## Still open

### A3. The names of the public struct and of the setters

- Happened: `struct Frame` has `tmp31` (FIN, RSV1-3 and Opcode packed), `tmp160`, `tmp158`, `tmp157`
  (`Union46`, `Union90`, `Union121`). The setters take `tmp331`, `tmp288`, `tmp228`, ... These numbers change when
  the `.bgn` changes. New since round 1: `case_of_ExtendedPayloadLength` and `case_of_MaskingKey` are plain
  members, but the page does not say whether a user may set them. Which members a user may write directly and
  which only through setters is still not written anywhere.
- Now (ADR 0083): the packed byte is `bits_FIN_Opcode`, the union types are `Frame_Opcode`,
  `Frame_PayloadLength` and `Frame_Mask`. The members that hold them are still `tmp160`, `tmp158`, `tmp157`
  (decided: the holder of a union keeps its name), and the names of the parameters of the setters are numbers.
- Avoided: only `PayloadLength`, `Mask` and `Payload` are written directly; the rest goes through the setters.
- Fix: ebmgen / ebm2c (names from the fields, as ebm2rust now does for the branch enums: ADR 0044), and a line in
  c_output.md on the setters.

### A4. Building an encode: the length in 3 forms, and the order of the setters

- Happened: I still choose `PayloadLength` (the length, 126 or 127) myself, then call
  `Frame_set_ExtendedPayloadLength`. That setter returns `false` if `PayloadLength` is not 126 or 127 yet.
  `Frame_set_MaskingKey` needs `Mask = 1` first. A wrong order is found only at the encode, now with a clear text
  (`Frame.ExtendedPayloadLength: check failed: ExtendedPayloadLength >= 126`).
- Fix: the `.bgn` language (a way to say how a length field follows a vector), or a comment on the setters that
  says what they look at.

### A7. Warnings with `-Wall -Wextra`

- `unused variable 'len'` and `unused variable 'hardlimit_186'` in `Frame_free`; `hardlimit_222` twice in `Frame_decode`.
- Fix: ebm2c.

### A8. The text of an enum check

- Happened: an unknown opcode says `Frame.Opcode: check failed: Opcode.is_defined == true`. This is the `.bgn` text,
  correct but odd to read in a log.
- Fix: none needed (the `.bgn` could say `Opcode.is_defined`). Noted only.

## Fixed

### Round 2, fixed in int-0102a

| round 2 | what it was | now |
|---|---|---|
| A9 | a setter of a narrower arm dropped the high bits: with `PayloadLength = 126`, `Frame_set_ExtendedPayloadLength(&f, 70000)` returned `true` and stored 4464 | the setter returns `false` (040ba366a). `ws_write_frame` checks it and fails with a text |

### Round 1, fixed in int-1229f

| round 1 | what it was | now |
|---|---|---|
| 1 | `header` + `source` did not link (bit field accessors) | links. The app uses `header` + `source --include-header` (`build.sh`) |
| 2 | a failed decode of `input.map` leaked the local vector | the decode frees it via `free_input`. The app sets `free_input` and dropped its own "last pointer" workaround |
| 3 | `Frame_free` after a failed decode got a pointer into the input | documented (the free handler skips the input range). The app calls `Frame_free` after every failed decode |
| 4 | `input.map` appended byte by byte (decode 160 MB/s) | one `reserve` for the payload. `test/bench.c` -O2, 1 MiB: decode 500-940 MB/s, encode 350-660 MB/s (load 15+, noisy). The limit is now checked in `reserve` |
| 5 | `emit` cannot write this format | documented (`emit` is only for whole byte vectors). The app encodes into a buffer with `grow` |
| 6 | every check said `Assertion failed` | `Frame.PayloadLength: check failed: PayloadLength <= 125` and so on. The test log prints these |
| 7 | short input and a broken frame were both `-1` | `struct EbmError.kind` (`SHORT_INPUT`): waits for `offset + value` (C, A6) |
| 10 | `set_last_error` had no pointer to its input | `EbmError.input` (C, A2) |
| 12 | no user guide for the C output | `c_output.md` |

### Round 2, fixed in fix/c-from-wschat-2

| round 2 | what it was | now |
|---|---|---|
| A1 | no place for `EBM_EMIT_ERROR_INFO` with `--output-mode=source` | `-DEBM_C_CONFIG_HEADER='"ebm_config.h"'`: the app compiles `gen/websocket_impl.c` itself and has no `frame.c` |
| A2 | `input` of `EBM_EMIT_ERROR_INFO` is one of two types | `EbmError.input` and `is_encode`: one `ws_on_error`, no `_Generic` |
| A5 | who owns a decoded vector | c_output.md: `capacity` 0 is a view that nobody allocated. The free handler and `ws_read_frame` look only at `capacity`; the test of the input range is gone, and the encode gives the payload as a view (`capacity` 0) |
| A6 | streaming shown with `can_read` | c_output.md "届いた分だけで decode する" |
| A3, A4 | names, setters | c_output.md lists what may be written directly and shows an encode of `Frame` with the errors of a wrong order. The names are still open (above) |

## Good

- The frame layout, the bit fields, the 3 forms of the length, the checks of RFC 6455 and the mask in both directions
  are all in the generated code. The app has no frame parser of its own.
- The example handlers of c_output.md (free / reserve / append) could be adapted almost line by line. The free
  contract (skip the input range, `capacity == 0`) was clear.
- The error kinds made the reader simpler: `SHORT_INPUT` means wait, `UNSPECIFIED` means memory, and anything else
  means close 1002 with the text.
- The fields kept after a failed decode make a limit before the payload possible (no memory for an oversized frame).

### Bugs of the app itself

| what it was | now |
|---|---|
| a frame sent in the same packet as the handshake made it `400 Bad Request` when one of its bytes was 0 (the mask key is random: about 1 in 30 runs of `case_handshake_with_frame`, seen once on CI): the check for a 0 in the request covered the bytes after it | only the request is checked (`memmem` for its end first). The case sends the frame with a mask key that has a 0, one without, and a random one |
