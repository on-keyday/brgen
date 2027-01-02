package protect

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

// RFC 9001 A.1
func TestInitialKeys(t *testing.T) {
	client, server := InitialKeys(rfcvectors.DCID)
	for _, c := range []struct {
		name      string
		got, want []byte
	}{
		{"client key", client.Key, unhex(t, rfcvectors.ClientKey)},
		{"client iv", client.IV, unhex(t, rfcvectors.ClientIV)},
		{"client hp", client.HP, unhex(t, rfcvectors.ClientHP)},
		{"server key", server.Key, unhex(t, rfcvectors.ServerKey)},
		{"server iv", server.IV, unhex(t, rfcvectors.ServerIV)},
		{"server hp", server.HP, unhex(t, rfcvectors.ServerHP)},
	} {
		if !bytes.Equal(c.got, c.want) {
			t.Errorf("%s: %x, want %x", c.name, c.got, c.want)
		}
	}
}

// RFC 9001 A.2 and A.3: protect the packet, then take the protection off again
func TestRFCPackets(t *testing.T) {
	client, server := InitialKeys(rfcvectors.DCID)
	clientPayload := make([]byte, 1162) // the CRYPTO frame and PADDING frames
	copy(clientPayload, unhex(t, rfcvectors.ClientCrypto))
	for _, c := range []struct {
		name     string
		keys     *Keys
		header   []byte
		pnLength int
		pn       uint64
		payload  []byte
		packet   []byte
	}{
		{"client (A.2)", client, unhex(t, rfcvectors.ClientHeader), 4, 2, clientPayload, unhex(t, rfcvectors.ClientPacket)},
		{"server (A.3)", server, unhex(t, rfcvectors.ServerHeader), 2, 1, unhex(t, rfcvectors.ServerPayload), unhex(t, rfcvectors.ServerPacket)},
	} {
		got, err := c.keys.Protect(c.header, c.pnLength, c.pn, c.payload)
		if err != nil {
			t.Fatalf("%s: %v", c.name, err)
		}
		if !bytes.Equal(got, c.packet) {
			t.Errorf("%s: protected packet differs\n got %x\nwant %x", c.name, got, c.packet)
		}
		u, err := c.keys.Unprotect(c.packet, len(c.header)-c.pnLength, -1)
		if err != nil {
			t.Fatalf("%s: %v", c.name, err)
		}
		if !bytes.Equal(u.Header, c.header) || u.PN != c.pn || u.PNLength != c.pnLength || !bytes.Equal(u.Payload, c.payload) {
			t.Errorf("%s: unprotected: header %x pn %d (%d bytes)", c.name, u.Header, u.PN, u.PNLength)
		}
		broken := append([]byte(nil), c.packet...)
		broken[len(broken)-1] ^= 1
		if _, err := c.keys.Unprotect(broken, len(c.header)-c.pnLength, -1); err == nil {
			t.Errorf("%s: a broken tag is accepted", c.name)
		}
	}
}

// the examples of RFC 9000 appendix A.2 and A.3
func TestPacketNumber(t *testing.T) {
	if n := PacketNumberLength(0xac5c02, 0xabe8b3); n != 2 {
		t.Errorf("0xac5c02 after 0xabe8b3: %d bytes, want 2", n)
	}
	if n := PacketNumberLength(0xace8fe, 0xabe8b3); n != 3 {
		t.Errorf("0xace8fe after 0xabe8b3: %d bytes, want 3", n)
	}
	if n := PacketNumberLength(0, -1); n != 1 {
		t.Errorf("0 with nothing acknowledged: %d bytes, want 1", n)
	}
	if pn := DecodePacketNumber(0xa82f30ea, 0x9b32, 16); pn != 0xa82f9b32 {
		t.Errorf("0x9b32 after 0xa82f30ea: %#x, want 0xa82f9b32", pn)
	}
	if pn := DecodePacketNumber(-1, 0, 8); pn != 0 {
		t.Errorf("the first packet: %d", pn)
	}
}
