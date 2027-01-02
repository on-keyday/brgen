package quic

import (
	"bytes"
	"reflect"
	"testing"

	"brgen.sample/quicecho/internal/rfcvectors"
)

func TestFramesRoundTrip(t *testing.T) {
	var rs rangeSet
	for _, pn := range []uint64{0, 1, 2, 5, 6, 9, 20, 3, 4} {
		rs.add(pn)
	}
	want := rangeSet{{20, 20}, {9, 9}, {0, 6}}
	if !reflect.DeepEqual(rs, want) {
		t.Fatalf("ranges %v, want %v", rs, want)
	}
	if rs.add(5) {
		t.Errorf("5 added twice")
	}
	var b []byte
	b = appendAck(b, rs)
	b = appendCrypto(b, 7, []byte("hello"))
	b = appendStream(b, 4, 1000, []byte("data"), true)
	b = appendMaxData(b, 1<<20)
	b = appendMaxStreamData(b, 4, 1<<30)
	b = appendHandshakeDone(b)
	b = appendPing(b)
	b = append(b, 0, 0, 0) // PADDING
	b = appendClose(b, false, errProtocolViolation, 6, "bye")
	fs, err := parseFrames(b)
	if err != nil {
		t.Fatal(err)
	}
	if len(fs) != 8 {
		t.Fatalf("%d frames", len(fs))
	}
	got, err := ackedRanges(fs[0].ack)
	if err != nil || !reflect.DeepEqual(got, []pnRange(want)) {
		t.Errorf("ACK ranges %v %v, want %v", got, err, want)
	}
	if fs[1].offset != 7 || string(fs[1].data) != "hello" {
		t.Errorf("CRYPTO %+v", fs[1])
	}
	if !fs[2].isStream || fs[2].stream != 4 || fs[2].offset != 1000 || string(fs[2].data) != "data" || !fs[2].fin {
		t.Errorf("STREAM %+v", fs[2])
	}
	if fs[3].offset != 1<<20 || fs[4].stream != 4 || fs[4].offset != 1<<30 {
		t.Errorf("MAX_DATA %+v MAX_STREAM_DATA %+v", fs[3], fs[4])
	}
	if fs[7].offset != errProtocolViolation || string(fs[7].reason) != "bye" || !fs[7].ackOnly {
		t.Errorf("CONNECTION_CLOSE %+v", fs[7])
	}
}

// the CRYPTO frame of RFC 9001 A.2 and the ACK and CRYPTO frames of A.3
func TestRFCFrames(t *testing.T) {
	client := append(unhex(t, rfcvectors.ClientCrypto), make([]byte, 20)...)
	fs, err := parseFrames(client)
	if err != nil || len(fs) != 1 || fs[0].typ != 6 || fs[0].offset != 0 || len(fs[0].data) != 241 {
		t.Fatalf("client: %+v %v", fs, err)
	}
	if again := appendCrypto(nil, 0, fs[0].data); !bytes.Equal(again, client[:len(again)]) {
		t.Errorf("client CRYPTO written again: %x", again)
	}
	fs, err = parseFrames(unhex(t, rfcvectors.ServerPayload))
	if err != nil || len(fs) != 2 || fs[0].ack == nil || fs[1].typ != 6 {
		t.Fatalf("server: %+v %v", fs, err)
	}
	if r, err := ackedRanges(fs[0].ack); err != nil || !reflect.DeepEqual(r, []pnRange{{0, 0}}) {
		t.Errorf("server ACK: %v %v", r, err)
	}
}
