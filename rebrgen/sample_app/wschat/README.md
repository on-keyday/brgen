# wschat: a WebSocket chat server in C, over code generated from `example/websocket.bgn`

- `wschat-server`: listens on 127.0.0.1 only, one thread, `poll`. It does the HTTP upgrade (RFC 6455 4.2), several
  connections, fragmented messages, ping / pong, the close handshake and unmasking. A text message from one client
  goes to all of them as `<id>: <text>`. `GET /` gives `web/index.html`.
- `wschat-client`: a CLI that uses the same generated code. Each line of stdin is a message, each message is a
  line of stdout. `/ping` sends a ping. At the end of stdin it closes with 1000 and waits for the reply.
- `web/index.html`: the page for a browser (served by the server at `/`).

The frames are read and written only by the generated `Frame_decode` and `Frame_encode`
(`src/wsio.c`). The generated code is not committed: `build.sh` makes it from the `.bgn`.

## Build and run

```sh
cd rebrgen && python script/build.py          # tool/ebmgen and tool/ebm2c
cd sample_app/wschat
sh build.sh                                   # ASan + UBSan (+ LeakSanitizer); SAN= sh build.sh for -O2 without them
out/wschat-server -p 8080 -w web/index.html   # then open http://127.0.0.1:8080/ in a browser
out/wschat-client -p 8080                     # in another terminal
python3 test/test.py                          # the tests (starts its own server on a free port)
sh ci.sh                                      # build.sh + test/test.py: the check, no network (127.0.0.1), under a minute
```

Options:

| | |
|---|---|
| `wschat-server -p PORT` | port (0: any; the port is printed) |
| `wschat-server -m BYTES` | the largest message and frame payload (default 1 MiB; more: close 1009) |
| `wschat-server -w FILE` | the page for `GET /` |
| `wschat-server -v` | log the connections and the closes to stderr |
| `wschat-client -f N` | send each message in fragments of N bytes |
| `wschat-client -s` | write the frames one byte at a time (to test a decode of partial input) |
| `wschat-client -q` | print only the messages |

SIGINT or SIGTERM stops the server: it sends close 1001 to every client, waits up to 2 seconds for the replies,
and frees everything.

## Files

| file | |
|---|---|
| `src/ebm_config.h` | the macros for the generated code (`EBM_C_ENCODER_GROW`, `EBM_EMIT_ERROR_INFO`), given to every file with `-DEBM_C_CONFIG_HEADER`. The generated functions are `gen/websocket_impl.c` (`--output-mode=source`), compiled once |
| `src/wsio.c`, `src/wsio.h` | the frames over `Frame_decode` / `Frame_encode`; buffers; SHA-1 and base64 of the handshake; UTF-8 check |
| `src/server.c`, `src/client.c` | the programs |
| `test/test.py` | the tests: normal, broken and cut input, limits, the C client; the server must stop with no sanitizer report |
| `test/bench.c` | the speed of the generated encode and decode for a payload |
| `ci.sh` | the check: build.sh, then the tests; exit 0 if all passed |
| `FINDINGS.md` | what was hard as a user of the generated code, still open and fixed (started from `web/doc/content/docs/rebrgen/c_output.md`) |

## Memory of a connection

`-m` (M) bounds every buffer: the input that is not decoded yet (M + 14 + 64 KiB), the payload of one frame
(at most M: the length is checked as soon as the header is read, before the payload comes), the fragments of a
message (M) and the frames waiting to be sent (8 MiB; a client that does not read is dropped).
