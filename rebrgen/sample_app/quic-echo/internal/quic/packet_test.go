package quic

import (
	"bytes"
	"encoding/hex"
	"testing"

	"brgen.sample/quicecho/internal/rfcvectors"
)

func unhex(t *testing.T, s string) []byte {
	t.Helper()
	b, err := hex.DecodeString(s)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// The headers of RFC 9001 A.2 and A.3 written by the generated code, and the protected
// packets read by it.
func TestRFCHeaders(t *testing.T) {
	serverCID := unhex(t, "f067a5502a4262b5")
	for _, c := range []struct {
		name   string
		out    outPacket
		header string
		packet string
	}{
		{"client", outPacket{typ: typeInitial, dcid: rfcvectors.DCID, pn: 2, pnLen: 4, payload: make([]byte, 1162)},
			rfcvectors.ClientHeader, rfcvectors.ClientPacket},
		{"server", outPacket{typ: typeInitial, scid: serverCID, pn: 1, pnLen: 2, payload: make([]byte, 99)},
			rfcvectors.ServerHeader, rfcvectors.ServerPacket},
	} {
		got, err := headerOf(&c.out)
		if err != nil {
			t.Fatalf("%s: %v", c.name, err)
		}
		if want := unhex(t, c.header); !bytes.Equal(got, want) {
			t.Errorf("%s: header %x, want %x", c.name, got, want)
		}
		if n := headerLength(c.out.typ, c.out.dcid, c.out.scid, c.out.token, c.out.pnLen); n != len(got) {
			t.Errorf("%s: headerLength %d, want %d", c.name, n, len(got))
		}
		packet := unhex(t, c.packet)
		hs, err := parseDatagram(packet)
		if err != nil || len(hs) != 1 {
			t.Fatalf("%s: %d packets, %v", c.name, len(hs), err)
		}
		h := hs[0]
		if h.typ != typeInitial || !bytes.Equal(h.dcid, c.out.dcid) || !bytes.Equal(h.scid, c.out.scid) ||
			h.pnOffset != len(got)-c.out.pnLen || len(h.packet) != len(packet) {
			t.Errorf("%s: read %v dcid %x scid %x pn at %d, %d bytes", c.name, h.typ, h.dcid, h.scid, h.pnOffset, len(h.packet))
		}
	}
}
