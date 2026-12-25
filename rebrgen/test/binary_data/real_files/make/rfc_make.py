# Writes packets and files made from the structures in the RFCs and Internet-Drafts
# (they have no bytes of an example). Each value is chosen, not captured; the checksums are computed.
# usage: python rfc_make.py <out dir>
import os, struct, sys

d = sys.argv[1]


def w(name, b):
    open(os.path.join(d, name), "wb").write(b)


def inet_checksum(b):
    # RFC 792: the 16-bit one's complement of the one's complement sum
    if len(b) % 2:
        b += b"\0"
    s = sum(struct.unpack(f"!{len(b) // 2}H", b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


# RFC 5905 §7.3: a client request (LI 0, VN 4, mode 3) with only the transmit timestamp,
# and the reply of a stratum 2 server (mode 4)
t_client = (3912345678, 0x80000000)
w("ntp_client.bin", struct.pack("!BBbbHHHH4s", (0 << 6) | (4 << 3) | 3, 0, 6, -20, 0, 0, 0, 0, b"\0\0\0\0")
  + struct.pack("!II", 0, 0) * 3 + struct.pack("!II", *t_client))
w("ntp_server.bin", struct.pack("!BBbbHHHH4s", (0 << 6) | (4 << 3) | 4, 2, 6, -23, 0, 0x0123, 0, 0x0456, bytes([192, 0, 2, 1]))
  + struct.pack("!II", 3912345000, 0x10000000) + struct.pack("!II", *t_client)
  + struct.pack("!II", 3912345679, 0x20000000) + struct.pack("!II", 3912345679, 0x30000000))

# RFC 5905 §7.5: an extension field of type 0x0002 with 9 octets of value, padded to 16
# octets (the length counts the padding), and its broken forms; §7.3: a MAC (key ID 1 and
# a 128-bit digest)
ext = struct.pack("!HH", 0x0002, 16) + b"brgen-ntp" + bytes(3)
w("ntp_extension.bin", ext)
w("ntp_extension_length_2.bin", struct.pack("!HH", 0x0002, 2))
w("ntp_extension_unaligned.bin", struct.pack("!HH", 0x0002, 13) + b"brgen-ntp")
w("ntp_mac.bin", struct.pack("!I", 1) + bytes(range(0xA0, 0xB0)))

# RFC 792 Echo: type 8 (request) / 0 (reply), code 0, identifier, sequence number, data
for name, typ in (("icmp_echo.bin", 8), ("icmp_echo_reply.bin", 0)):
    body = struct.pack("!HH", 0x1234, 1) + b"brgen"
    w(name, struct.pack("!BBH", typ, 0, inet_checksum(struct.pack("!BBH", typ, 0, 0) + body)) + body)
# RFC 792 Timestamp: type 13
body = struct.pack("!HHIII", 0x1234, 2, 3600000, 0, 0)
w("icmp_timestamp.bin", struct.pack("!BBH", 13, 0, inet_checksum(struct.pack("!BBH", 13, 0, 0) + body)) + body)

# RFC 4443 §4.1 Echo Request (128) and §3.2 Packet Too Big (2) with an MTU of 1280.
# The checksum of ICMPv6 covers a pseudo-header (RFC 4443 §2.3); without the addresses
# here it is left 0.
w("icmpv6_echo.bin", struct.pack("!BBHHH", 128, 0, 0, 0x1234, 1) + b"brgen")
w("icmpv6_packet_too_big.bin", struct.pack("!BBHI", 2, 0, 0, 1280) + bytes(range(8)))

# RFC 826: a request for 192.0.2.2 from 192.0.2.1 over Ethernet (hardware 1) for IPv4 (0x0800),
# and its reply
mac1, mac2 = bytes.fromhex("020000000001"), bytes.fromhex("020000000002")
ip1, ip2 = bytes([192, 0, 2, 1]), bytes([192, 0, 2, 2])
w("arp_request.bin", struct.pack("!HHBBH", 1, 0x0800, 6, 4, 1) + mac1 + ip1 + bytes(6) + ip2)
w("arp_reply.bin", struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2) + mac2 + ip2 + mac1 + ip1)

# draft-ietf-opsawg-pcap-09: big-endian pcap files (§3: the byte order is the writer's; §4.1:
# A1 B2 C3 D4 is big-endian with microseconds, A1 B2 3C 4D with nanoseconds) of LinkType 101
# (raw IPv4). The first Packet Record (§5) holds the ICMP echo request above in an IPv4 header;
# the second holds the reply, cut to 24 octets by a length limit of the capture mechanism
# (Captured Packet Length 24, Original Packet Length 33).
def ipv4(src, dst, payload):
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 1, 0, 64, 1, 0, src, dst)
    return h[:10] + struct.pack("!H", inet_checksum(h)) + h[12:] + payload


request = ipv4(ip1, ip2, open(os.path.join(d, "icmp_echo.bin"), "rb").read())
reply = ipv4(ip2, ip1, open(os.path.join(d, "icmp_echo_reply.bin"), "rb").read())
# The same files are written little-endian too (D4 C3 B2 A1 and 4D 3C B2 A1), as most files are.
for order, o in (("be", "!"), ("le", "<")):
    for unit, magic, frac in (("usec", 0xA1B2C3D4, 500000), ("nsec", 0xA1B23C4D, 500000000)):
        header = struct.pack(o + "IHHIIII", magic, 2, 4, 0, 0, 65535, 101)
        rec1 = struct.pack(o + "IIII", 1700000000, frac, len(request), len(request)) + request
        rec2 = struct.pack(o + "IIII", 1700000001, 0, 24, len(reply)) + reply[:24]
        w(f"pcap_{order}_{unit}.bin", header + rec1 + rec2)


# draft-ietf-opsawg-pcapng: a big-endian pcapng file (§3.6.1: the byte order of the writer).
# Each block is §3.1 (type, total length, body padded to 32 bits, total length again); options
# are §3.5 (code, length, value padded to 32 bits, ending with opt_endofopt).
def pad4(b):
    return b + bytes(-len(b) % 4)


def option(code, value):
    return struct.pack("!HH", code, len(value)) + pad4(value)


def block(typ, body):
    n = 12 + len(body)
    return struct.pack("!II", typ, n) + body + struct.pack("!I", n)


end_of_options = struct.pack("!HH", 0, 0)
# §4.1 SHB: Section Length -1 (not specified), option shb_userappl (4)
shb = block(0x0A0D0D0A, struct.pack("!IHHq", 0x1A2B3C4D, 1, 0, -1) + option(4, b"brgen") + end_of_options)
# §4.2 IDB: LinkType 101 (raw IPv4), SnapLen 65535, option if_name (2)
idb = block(1, struct.pack("!HHI", 101, 0, 65535) + option(2, b"lo") + end_of_options)
# §4.3 EPB: interface 0, the echo request (33 octets, padded to 36), no options
ts = 1700000000 * 1000000
epb = block(6, struct.pack("!IIIII", 0, ts >> 32, ts & 0xFFFFFFFF, len(request), len(request)) + pad4(request))
# §4.4 SPB: the reply (33 octets, padded to 36)
spb = block(3, struct.pack("!I", len(reply)) + pad4(reply))
# §4.5 NRB: an nrb_record_ipv4 (1) of 192.0.2.1 and "a.example\0" (14 octets, padded to 16), then
# nrb_record_end (type 0, length 0)
rec = ip1 + b"a.example\0"
nrb = block(4, struct.pack("!HH", 1, len(rec)) + pad4(rec) + struct.pack("!HH", 0, 0))
w("pcapng_be.bin", shb + idb + epb + spb + nrb)
