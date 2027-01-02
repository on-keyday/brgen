"""Reads a little-endian pcap of mkpcap with struct only, and checks the lengths and the checksums: the encoders and
the decoders of the application come from the same .bgn, so they cannot check each other."""
import struct
import sys

checked = 0  # the checksums of IPv4, ICMP, TCP and UDP


def u16(data, at):
    return struct.unpack(">H", data[at : at + 2])[0]


def has_sum(data, packet, what):
    """The sum of the bytes with their checksum is 0xffff."""
    global checked
    data += b"\0" * (len(data) % 2)
    s = sum(struct.unpack(f">{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    assert s == 0xFFFF, f"packet {packet}: checksum of {what}"
    checked += 1


def ethernet(frame, n):
    kind, body = u16(frame, 12), frame[14:]
    if kind == 0x8100:
        kind, body = u16(body, 2), body[4:]
    if kind == 0x0806:
        assert len(frame) == 60
    elif kind == 0x8847:
        while not body[2] & 1:  # the last label has the bit
            body = body[4:]
        ip(body[4:], n)
    else:
        assert kind == (0x0800 if body[0] >> 4 == 4 else 0x86DD)
        ip(body, n)


def ip(body, n):
    if body[0] >> 4 == 4:
        assert body[0] == 0x45 and u16(body, 2) == len(body)
        has_sum(body[:20], n, "IPv4")
        protocol, addresses, body = body[9], body[12:20], body[20:]
    else:
        assert body[0] >> 4 == 6 and u16(body, 4) == len(body) - 40
        protocol, addresses, body = body[6], body[8:40], body[40:]
        if protocol == 0:  # a hop-by-hop header of 8 bytes
            assert body[1] == 0
            protocol, body = body[0], body[8:]
    if protocol in (4, 41):
        assert body[0] >> 4 == (4 if protocol == 4 else 6)
        ip(body, n)
    elif protocol == 47:
        key = body[0] & 0x20
        assert body[0] & ~0x20 == 0 and body[1] == 0 and u16(body, 2) == 0x0800
        ip(body[8 if key else 4 :], n)
    elif protocol == 1:
        has_sum(body, n, "ICMP")
    else:
        assert protocol in (6, 17)
        has_sum(addresses + struct.pack(">II", len(body), protocol) + body, n, f"protocol {protocol}")
        if protocol == 17:
            assert u16(body, 4) == len(body)
            if u16(body, 2) == 4789:
                assert body[8:12] == bytes([8, 0, 0, 0]) and body[15] == 0
                ethernet(body[16:], n)
            elif u16(body, 2) == 6081:
                assert body[8] >> 6 == 0 and u16(body, 10) == 0x6558 and body[15] == 0
                ethernet(body[16 + (body[8] & 0x3F) * 4 :], n)


def main(path):
    raw = open(path, "rb").read()
    assert struct.unpack("<IHHiIII", raw[:24]) == (0xA1B2C3D4, 2, 4, 0, 0, 262144, 1)
    at, packets = 24, 0
    while at < len(raw):
        sec, usec, size, wire = struct.unpack("<IIII", raw[at : at + 16])
        frame = raw[at + 16 : at + 16 + size]
        at += 16 + size
        packets += 1
        assert size == wire == len(frame) and usec < 1000000
        ethernet(frame, packets)
    print(f"{packets} packets, {checked} checksums")


main(sys.argv[1])
