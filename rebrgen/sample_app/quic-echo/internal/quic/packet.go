package quic

import (
	"errors"
	"fmt"

	"brgen.sample/quicecho/internal/gen/qpacket"
	"brgen.sample/quicecho/internal/protect"
)

// The packets of QUIC v1 (RFC 9000 section 17) through the code generated from
// example/quic_packet.bgn. The generated code reads the header up to the protected part
// (Encrypted: true), which is what splits a datagram into its packets and gives the offset
// of the packet number; header protection and the packet number are by hand (protect).

const (
	version1  = 1
	cidLength = 8 // the length of every connection ID this endpoint chooses
	// the size of every datagram: the smallest maximum datagram size (RFC 9000 section 14)
	maxDatagram = 1200
)

type packetType int

const (
	typeInitial packetType = iota
	typeZeroRTT
	typeHandshake
	typeRetry
	typeOneRTT
)

func (t packetType) String() string {
	return [...]string{"Initial", "0-RTT", "Handshake", "Retry", "1-RTT"}[t]
}

func (t packetType) space() space {
	switch t {
	case typeInitial:
		return spaceInitial
	case typeHandshake:
		return spaceHandshake
	}
	return spaceApp
}

// header is what the generated code reads from a packet before its protection is removed.
type header struct {
	typ      packetType
	version  uint32
	dcid     []byte
	scid     []byte // long header only
	token    []byte // Initial only
	packet   []byte // the whole packet, from its first byte
	pnOffset int
}

var errVersion = errors.New("not QUIC v1")

// setVarInt gives v the shortest encoding of x (RFC 9000 section 16). The generated setter
// takes the value for the prefix v already has.
func setVarInt(v *qpacket.VarInt, x uint64) {
	var prefix uint8
	switch {
	case x < 1<<6:
		prefix = 0
	case x < 1<<14:
		prefix = 1
	case x < 1<<30:
		prefix = 2
	default:
		prefix = 3
	}
	v.SetPrefix(prefix)
	v.SetValue(x)
}

// parseDatagram splits a datagram into its packets. A short header packet takes the rest of
// the datagram; its connection ID is cidLength bytes (the reader knows it, the packet does not
// say it). A packet that cannot be read ends the datagram.
func parseDatagram(d []byte) ([]header, error) {
	var out []header
	off := 0
	for off < len(d) {
		start := off
		st := qpacket.QUICState{Encrypted: true, Length: cidLength}
		var p qpacket.QUICPacket
		if err := p.DecodeSlice_impl(d, &off, &st); err != nil {
			return out, fmt.Errorf("packet at %d: %w", start, err)
		}
		h := header{packet: d[start:off]}
		switch hdr := p.Hdr().(type) {
		case qpacket.LongPacketHeader:
			h.version = hdr.Version
			if h.version != version1 {
				return out, errVersion
			}
			ids := qpacket.QUICState{} // the connection IDs of a long header have their length
			h.dcid = hdr.DstConnId.Id(&ids)
			h.scid = hdr.SrcConnId.Id(&ids)
			var protected *[]uint8
			switch *p.LongPacketType() {
			case 0:
				h.typ = typeInitial
				ih := hdr.Initial(&st)
				h.token = ih.Token
				protected = ih.EncryptedPayload(&st)
			case 1:
				h.typ = typeZeroRTT
				protected = hdr.ZeroRtt(&st).EncryptedPayload(&st)
			case 2:
				h.typ = typeHandshake
				protected = hdr.Handshake(&st).EncryptedPayload(&st)
			case 3:
				h.typ = typeRetry
			}
			if protected != nil {
				h.pnOffset = len(h.packet) - len(*protected)
			}
		case qpacket.OneRTTPacketHeader:
			h.typ = typeOneRTT
			ids := qpacket.QUICState{EnableLength: true, Length: cidLength}
			h.dcid = hdr.DstConnId.Id(&ids)
			h.pnOffset = len(h.packet) - len(*hdr.EncryptedPayload(&st))
		default:
			return out, fmt.Errorf("packet at %d: no header", start)
		}
		out = append(out, h)
	}
	return out, nil
}

// outPacket is a packet to send, before protection.
type outPacket struct {
	typ     packetType
	dcid    []byte
	scid    []byte
	token   []byte
	pn      uint64
	pnLen   int
	payload []byte // the frames
}

func pnBytes(pn uint64, n int) []byte {
	b := make([]byte, n)
	for i := 0; i < n; i++ {
		b[n-1-i] = byte(pn >> (8 * i))
	}
	return b
}

// headerOf gives the header of a packet without protection, up to and including the packet
// number, by encoding the packet with a payload of the size that protection makes.
func headerOf(o *outPacket) ([]byte, error) {
	var p qpacket.QUICPacket
	st := qpacket.QUICState{}
	protected := make([]byte, len(o.payload)+protect.Overhead)
	ok := true
	if o.typ == typeOneRTT {
		ok = ok && p.SetForm(false) && p.SetFixed(true)
		ok = ok && p.SetSpin(false) && p.SetReserved(0) && p.SetKeyPhase(false)
		ok = ok && p.SetPacketNumberLength(uint8(o.pnLen-1))
		var h qpacket.OneRTTPacketHeader
		ids := qpacket.QUICState{EnableLength: true, Length: uint8(len(o.dcid))}
		ok = ok && h.DstConnId.SetId(o.dcid, &ids)
		ok = ok && h.SetPacketNumber(pnBytes(o.pn, o.pnLen), &st) && h.SetPayload(protected, &st)
		ok = ok && p.SetHdr(h)
		st = qpacket.QUICState{EnableLength: true, Length: uint8(len(o.dcid))}
	} else {
		ok = ok && p.SetForm(true) && p.SetFixed(true)
		ok = ok && p.SetLongPacketType(uint8(o.typ)) && p.SetReserved(0)
		ok = ok && p.SetPacketNumberLength(uint8(o.pnLen-1))
		h := qpacket.LongPacketHeader{Version: version1}
		ids := qpacket.QUICState{}
		ok = ok && h.DstConnId.SetLength(uint8(len(o.dcid)), &ids) && h.DstConnId.SetId(o.dcid, &ids)
		ok = ok && h.SrcConnId.SetLength(uint8(len(o.scid)), &ids) && h.SrcConnId.SetId(o.scid, &ids)
		ok = ok && st.SetLongPacketType(uint8(o.typ))
		var length qpacket.VarInt
		length.SetPrefix(1) // always 2 bytes: the size of a packet is known before its payload
		ok = ok && length.SetValue(uint64(o.pnLen+len(protected)))
		switch o.typ {
		case typeInitial:
			var ih qpacket.InitialPacketHeader
			setVarInt(&ih.TokenLength, uint64(len(o.token)))
			ih.Token = o.token
			ih.Length = length
			ok = ok && ih.SetPacketNumber(pnBytes(o.pn, o.pnLen), &st) && ih.SetPayload(protected, &st)
			ok = ok && h.SetInitial(ih, &st)
		case typeHandshake:
			var hh qpacket.HandshakePacketHeader
			hh.Length = length
			ok = ok && hh.SetPacketNumber(pnBytes(o.pn, o.pnLen), &st) && hh.SetPayload(protected, &st)
			ok = ok && h.SetHandshake(hh, &st)
		default:
			return nil, fmt.Errorf("cannot send a %v packet", o.typ)
		}
		ok = ok && p.SetHdr(h)
	}
	if !ok {
		return nil, fmt.Errorf("%v packet %d: a setter refused a value", o.typ, o.pn)
	}
	out, err := p.Append_impl(nil, &st)
	if err != nil {
		return nil, fmt.Errorf("%v packet %d: %w", o.typ, o.pn, err)
	}
	return out[:len(out)-len(protected)], nil
}

// headerLength is the length of the header of a packet, with a packet number of pnLen bytes.
func headerLength(typ packetType, dcid, scid, token []byte, pnLen int) int {
	if typ == typeOneRTT {
		return 1 + len(dcid) + pnLen
	}
	n := 1 + 4 + 1 + len(dcid) + 1 + len(scid) + 2 + pnLen
	if typ == typeInitial {
		n += varIntLength(uint64(len(token))) + len(token)
	}
	return n
}

func varIntLength(x uint64) int {
	switch {
	case x < 1<<6:
		return 1
	case x < 1<<14:
		return 2
	case x < 1<<30:
		return 4
	}
	return 8
}
