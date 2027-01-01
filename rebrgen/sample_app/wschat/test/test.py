#!/usr/bin/env python3
"""Tests of wschat-server (and wschat-client) over 127.0.0.1. Run after build.sh:

    python3 test/test.py

The server runs with -m 70000 (the largest message), under the sanitizers that build.sh adds;
at the end it gets SIGINT and must stop with 0 and print no sanitizer report.
"""

import base64
import hashlib
import os
import pathlib as pl
import signal
import socket
import struct
import subprocess as sp
import sys
import time

HERE = pl.Path(__file__).resolve().parent.parent
OUT = HERE / "out"
MAX = 70000
GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def frame(opcode, payload=b"", fin=True, mask=True, rsv=0, length=None, key=None):
    b0 = (0x80 if fin else 0) | (rsv << 4) | opcode
    n = len(payload) if length is None else length
    if n < 126:
        head = bytes([b0, (0x80 if mask else 0) | n])
    elif n < 0x10000:
        head = bytes([b0, (0x80 if mask else 0) | 126]) + struct.pack(">H", n)
    else:
        head = bytes([b0, (0x80 if mask else 0) | 127]) + struct.pack(">Q", n)
    if not mask:
        return head + payload
    key = os.urandom(4) if key is None else key
    return head + key + bytes(b ^ key[i % 4] for i, b in enumerate(payload))


class Client:
    def __init__(self, port, handshake=True):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.buf = b""
        if handshake:
            key = base64.b64encode(os.urandom(16))
            self.s.sendall(b"GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           b"Sec-WebSocket-Key: " + key + b"\r\nSec-WebSocket-Version: 13\r\n\r\n")
            head = self.read_until(b"\r\n\r\n")
            assert head.startswith(b"HTTP/1.1 101"), head
            want = base64.b64encode(hashlib.sha1(key + GUID).digest())
            assert b"Sec-WebSocket-Accept: " + want in head, head
            self.recv_frame()  # "* N joined"

    def read_until(self, end):
        while end not in self.buf:
            d = self.s.recv(65536)
            if not d:
                raise EOFError(self.buf)
            self.buf += d
        i = self.buf.index(end) + len(end)
        r, self.buf = self.buf[:i], self.buf[i:]
        return r

    def read(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError(self.buf)
            self.buf += d
        r, self.buf = self.buf[:n], self.buf[n:]
        return r

    def recv_frame(self):
        b0, b1 = self.read(2)
        assert not b1 & 0x80, "a masked frame from the server"
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self.read(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self.read(8))[0]
        return b0 & 0x0F, bool(b0 & 0x80), self.read(n)

    def expect_close(self, code):
        op, _, p = self.recv_frame()
        while op == 1:  # messages broadcast before it
            op, _, p = self.recv_frame()
        assert op == 8, (op, p)
        got = struct.unpack(">H", p[:2])[0] if len(p) >= 2 else None
        assert got == code, (got, p)
        return p[2:].decode()

    def expect_eof(self):
        self.s.settimeout(5)
        d = self.s.recv(65536)
        assert d == b"", d

    def send(self, data):
        self.s.sendall(data)

    def close(self):
        self.s.close()


def case_broadcast(port):
    a, b = Client(port), Client(port)
    a.recv_frame()  # b joined
    a.send(frame(1, "héllo".encode()))
    for c in (a, b):
        op, fin, p = c.recv_frame()
        assert (op, fin) == (1, True) and p.endswith(": héllo".encode()), (op, p)
    a.send(frame(8, struct.pack(">H", 1000)))
    assert a.expect_close(1000) == ""
    a.expect_eof()
    b.close()


def case_one_byte_at_a_time(port):
    a = Client(port)
    data = frame(1, b"x" * 300) + frame(9, b"p")  # a 16 bit length, then a ping
    for i in range(len(data)):
        a.send(data[i:i + 1])
        time.sleep(0.001)
    op, _, p = a.recv_frame()
    assert op == 1 and p.endswith(b"x" * 300), (op, len(p))
    got = a.recv_frame()
    assert got == (10, True, b"p"), got
    a.close()


def case_fragments_and_ping(port):
    a = Client(port)
    a.send(frame(1, b"ab", fin=False) + frame(9, b"between") + frame(0, b"cd", fin=False) + frame(0, b"ef"))
    got = a.recv_frame()
    assert got == (10, True, b"between"), got
    op, _, p = a.recv_frame()
    assert op == 1 and p.endswith(b": abcdef"), p
    a.close()


def case_large(port):
    a = Client(port)
    big = bytes(range(32, 127)) * 700  # 66500 bytes: the 64 bit length
    a.send(frame(1, big))
    op, _, p = a.recv_frame()
    assert op == 1 and p.endswith(big), len(p)
    a.close()


def case_too_large_before_payload(port):
    a = Client(port)
    a.send(frame(1, length=MAX + 1)[:14])  # the header only: the server must not wait for the payload
    assert a.expect_close(1009)
    a.expect_eof()


def case_too_large_fragments(port):
    a = Client(port)
    a.send(frame(1, b"a" * 40000, fin=False) + frame(0, b"b" * 40000))
    assert a.expect_close(1009)
    a.expect_eof()


def case_huge_length(port):
    a = Client(port)
    a.send(bytes([0x81, 0xFF]) + struct.pack(">Q", 0x7FFFFFFFFFFFFFFF) + b"\0\0\0\0")
    assert a.expect_close(1009)
    a.expect_eof()


def broken(port, data, code=1002):
    a = Client(port)
    a.send(data)
    reason = a.expect_close(code)
    a.expect_eof()
    return reason


def case_unmasked(port):
    broken(port, frame(1, b"hi", mask=False))


def case_bad_opcode(port):
    print("    reason:", broken(port, bytes([0x83, 0x80, 1, 2, 3, 4])))


def case_rsv(port):
    broken(port, frame(1, b"hi", rsv=4))


def case_long_ping(port):
    print("    reason:", broken(port, frame(9, b"p" * 126)))


def case_fragmented_ping(port):
    print("    reason:", broken(port, frame(9, b"p", fin=False)))


def case_non_minimal_length(port):
    print("    reason:", broken(port, bytes([0x81, 0xFE, 0, 5, 1, 2, 3, 4]) + b"hello"))


def case_continuation_first(port):
    broken(port, frame(0, b"x"))


def case_bad_utf8(port):
    broken(port, frame(1, b"\xc0\xaf"), 1007)


def case_binary(port):
    broken(port, frame(2, b"\0"), 1003)


def case_close_codes(port):
    broken(port, frame(8, b"\x03"))  # 1 byte
    broken(port, frame(8, struct.pack(">H", 1005)))
    a = Client(port)
    a.send(frame(8, struct.pack(">H", 4000) + b"ok"))
    a.expect_close(4000)
    a.expect_eof()


def case_cut_and_gone(port):
    a = Client(port)
    a.send(frame(1, b"x" * 1000)[:500])
    a.close()
    b = Client(port)  # the server is still there
    b.close()


def case_http(port):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    d = b""
    while True:
        r = s.recv(65536)
        if not r:
            break
        d += r
    assert d.startswith(b"HTTP/1.1 200") and b"new WebSocket" in d, d[:100]
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(b"GET /chat HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: short\r\n\r\n")
    assert s.recv(100).startswith(b"HTTP/1.1 400")
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(b"G" * 9000)
    assert s.recv(100).startswith(b"HTTP/1.1 431")


def case_handshake_with_frame(port):
    """a frame in the same packet as the request; its bytes may be 0 (the mask key here): only the request
    must have no 0 (CI failed once: a random mask key with a 0 got 400 Bad Request)"""
    for key in (b"\x01\x02\x03\x04", b"\x00\x02\x03\x04", b"early"[:4], None):
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
        ws_key = base64.b64encode(os.urandom(16))
        s.sendall(b"GET /chat HTTP/1.1\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Key: " + ws_key +
                  b"\r\nSec-WebSocket-Version: 13\r\n\r\n" + frame(9, b"early", key=key))
        c = Client.__new__(Client)
        c.s, c.buf = s, b""
        head = c.read_until(b"\r\n\r\n")
        assert head.startswith(b"HTTP/1.1 101"), (key, head)
        got = c.recv_frame()
        assert got[0] == 1 and got[2].endswith(b" joined"), (key, got)
        got = c.recv_frame()
        assert got == (10, True, b"early"), (key, got)
        s.close()


def case_c_client(port):
    a = Client(port)
    r = sp.run([OUT / "wschat-client", "-p", str(port), "-f", "3", "-s", "-q"], input=b"from c\n/ping\n", capture_output=True, timeout=20)
    assert r.returncode == 0, r
    assert b": from c" in r.stdout, r.stdout
    op, _, p = a.recv_frame()  # joined
    op, _, p = a.recv_frame()
    assert p.endswith(b": from c"), p
    a.close()


def case_browser_api(port):
    """the WebSocket API of a browser, through Node 22 (skipped without node)"""
    import shutil
    if not shutil.which("node"):
        print("    skipped: no node")
        return
    r = sp.run(["node", HERE / "test" / "browser_api.mjs", str(port)], capture_output=True, timeout=30)
    assert r.returncode == 0 and b"ok" in r.stdout, r


def case_partial_decode(port):
    """test/partial.c: a frame one byte at a time is decoded at most 6 times"""
    del port
    exe = OUT / "partial"
    san = ["-fsanitize=address,undefined"]
    sp.run(["clang", "-std=c11", "-D_GNU_SOURCE", "-O1", "-g", *san, f"-I{HERE / 'gen'}", f"-I{HERE / 'src'}", HERE / "test" / "partial.c",
            OUT / "wsio.o", OUT / "frame.o", "-o", exe], check=True)
    r = sp.run([exe], capture_output=True, timeout=60)
    assert r.returncode == 0 and b"Sanitizer" not in r.stderr, (r.stdout, r.stderr[-2000:])


def case_many(port):
    cs = [Client(port) for _ in range(40)]
    cs[0].send(frame(1, b"to all"))
    for c in cs:
        while True:
            op, _, p = c.recv_frame()
            if p.endswith(b": to all"):
                break
    for c in cs:
        c.close()


def main():
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
    srv = sp.Popen([OUT / "wschat-server", "-p", "0", "-m", str(MAX), "-w", HERE / "web" / "index.html"], stdout=sp.PIPE, stderr=sp.PIPE, env=env)
    port = int(srv.stdout.readline().split(b":")[-1])
    failed = []
    for name, f in list(globals().items()):
        if not name.startswith("case_"):
            continue
        try:
            f(port)
            print("PASS", name)
        except Exception as e:
            failed.append(name)
            print("FAIL", name, repr(e)[:300])
    srv.send_signal(signal.SIGINT)
    out, err = srv.communicate(timeout=20)
    if srv.returncode != 0 or b"Sanitizer" in err or b"runtime error" in err:
        failed.append("server exit")
        print("FAIL server exit", srv.returncode, err.decode()[-3000:])
    else:
        print("PASS server exit (no sanitizer report)")
    print("failed:", failed if failed else "none")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
