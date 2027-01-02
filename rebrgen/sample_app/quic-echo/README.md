# quic-echo: an echo server and client over QUIC v1, on code generated from example/quic_*.bgn

`quic-echo server` accepts QUIC v1 connections (RFC 9000, RFC 9001) on 127.0.0.1 and echoes
every stream back; `quic-echo client` opens streams, sends a message or random bytes on each,
and checks what comes back.

- The packets, frames and transport parameters are read and written by the code that `ebmgen`
  and `ebm2go` generate from `example/quic_packet.bgn`, `example/quic_frame.bgn` and
  `example/quic_transport_parameter.bgn` (`internal/gen/*/*.gen.go`; not in git).
- The TLS 1.3 handshake is `crypto/tls` (`QUICClient` / `QUICServer`).
- Packet protection (HKDF-Expand-Label, AES-GCM, AES header protection) is written by hand with
  `crypto/*` in `internal/protect`; it gives the bytes of RFC 9001 appendix A.
- Everything is the Go standard library.

## What it does, and what it does not

| | |
| --- | --- |
| packets | Initial, Handshake, 1-RTT, several in a datagram; 1200-byte datagrams (padded when they carry an Initial) |
| frames | PADDING, PING, ACK, CRYPTO, STREAM, MAX_DATA, MAX_STREAM_DATA, MAX_STREAMS, CONNECTION_CLOSE, HANDSHAKE_DONE; the others are read and not used |
| streams | bidirectional, opened by the client; flow control of the stream and of the connection |
| loss | a packet is lost when one 3 later is acknowledged, or when no ACK came within a probe timeout (100 ms, doubled each time up to 6.4 s); its frames are sent again. There is no RTT estimate |
| handshake | connection IDs of 8 bytes, authenticated by the transport parameters (RFC 9000 section 7.3); the anti-amplification limit of the server; the Initial and Handshake keys are dropped as RFC 9001 section 4.9 says |
| not done | 0-RTT, Retry, version negotiation, key update, connection migration and new connection IDs, congestion control (a fixed 76800 bytes in flight in its place), ACK delay, stateless reset, ChaCha20-Poly1305 (not in the standard library; Go chooses AES-GCM when both ends have AES in hardware) |

## Build and run

The rebrgen tools must be built first (`rebrgen/tool/ebmgen`, `rebrgen/tool/ebm2go`, see the
setup page of the docs). Then:

```sh
./build.sh                                          # generates internal/gen/*/*.gen.go, go vet, builds bin/
./bin/quic-echo server -addr 127.0.0.1:4433 -cert server.pem &
./bin/quic-echo client -addr 127.0.0.1:4433 -ca server.pem hello over QUIC
./bin/quic-echo client -addr 127.0.0.1:4433 -ca server.pem -streams 4 -size 1000000
```

The server writes a self-signed certificate to `-cert` when it starts; the client trusts the
one in `-ca`. The server listens on 127.0.0.1 only. `-v` logs what a connection does.
`-drop`, `-reorder`, `-corrupt` (shares of the datagrams sent) and `-seed` make the path bad,
on either side. `EBMGEN` and `EBM2GO` choose other tools.

## Tests

```sh
go test ./...   # RFC 9001 appendix A, RFC 9000 appendix A, frames, and echo over 127.0.0.1 with a bad path
./e2e.sh        # the programs: a message, 4 streams, a bad path both ways, an untrusted server
./ci.sh         # all of the above from a clean tree (CI apps), about 10 s
```

The bad path (`internal/lossy`) drops 10% of the datagrams, holds 10% back after the next one,
and flips a bit in 5%, in each direction.

## Layout

| path | what |
| --- | --- |
| `internal/gen/qpacket`, `qframe`, `qtp` | generated from the three .bgn |
| `internal/protect` | keys, AEAD, header protection, packet numbers (RFC 9001 section 5, RFC 9000 appendix A) |
| `internal/quic` | the connection: `packet.go` and `frame.go` and `tparams.go` over the generated code; `conn.go`, `space.go`, `stream.go`, `listener.go` the protocol |
| `internal/rfcvectors` | the values of RFC 9001 appendix A for the tests |
| `internal/certs`, `internal/lossy` | the self-signed certificate; the bad path |
| `cmd/quic-echo` | the program |

What was hard with the generated code, and how much is written by hand: [FINDINGS.md](FINDINGS.md).
