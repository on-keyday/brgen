package quic

import (
	"crypto/tls"
	"sort"
	"time"

	"brgen.sample/quicecho/internal/protect"
)

// space is a packet number space (RFC 9000 section 12.3), one for each encryption level
// but 0-RTT, which this endpoint does not use.
type space int

const (
	spaceInitial space = iota
	spaceHandshake
	spaceApp
	spaceCount
)

func (s space) String() string {
	return [...]string{"Initial", "Handshake", "Application"}[s]
}

func (s space) level() tls.QUICEncryptionLevel {
	return [...]tls.QUICEncryptionLevel{tls.QUICEncryptionLevelInitial, tls.QUICEncryptionLevelHandshake, tls.QUICEncryptionLevelApplication}[s]
}

func (s space) packetType() packetType {
	return [...]packetType{typeInitial, typeHandshake, typeOneRTT}[s]
}

func spaceOf(l tls.QUICEncryptionLevel) (space, bool) {
	switch l {
	case tls.QUICEncryptionLevelInitial:
		return spaceInitial, true
	case tls.QUICEncryptionLevelHandshake:
		return spaceHandshake, true
	case tls.QUICEncryptionLevelApplication:
		return spaceApp, true
	}
	return 0, false
}

// pnRange is the packet numbers first..last.
type pnRange struct{ first, last uint64 }

// rangeSet is a set of packet numbers, as ranges from the largest down.
type rangeSet []pnRange

// add puts pn in the set; it is false if pn was there.
func (r *rangeSet) add(pn uint64) bool {
	s := *r
	i := sort.Search(len(s), func(i int) bool { return s[i].first <= pn }) // the first range at or below pn
	if i < len(s) && s[i].last >= pn {
		return false
	}
	switch {
	case i > 0 && s[i-1].first == pn+1 && i < len(s) && s[i].last+1 == pn: // joins two ranges
		s[i-1].first = s[i].first
		s = append(s[:i], s[i+1:]...)
	case i > 0 && s[i-1].first == pn+1:
		s[i-1].first = pn
	case i < len(s) && s[i].last+1 == pn:
		s[i].last = pn
	default:
		s = append(s, pnRange{})
		copy(s[i+1:], s[i:])
		s[i] = pnRange{pn, pn}
	}
	const keep = 32 // an ACK frame tells no more than these
	if len(s) > keep {
		s = s[:keep]
	}
	*r = s
	return true
}

func (r rangeSet) contains(pn uint64) bool {
	for _, x := range r {
		if x.first <= pn && pn <= x.last {
			return true
		}
	}
	return false
}

// below tells whether pn is under the smallest range that the set still holds: a packet so old
// is taken for one received already.
func (r rangeSet) below(pn uint64) bool {
	return len(r) == 32 && pn < r[len(r)-1].first
}

// sentPacket is an ack-eliciting packet not acknowledged yet.
type sentPacket struct {
	pn     uint64
	time   time.Time
	size   int
	frames []retransmittable
}

// retransmittable is a frame that is sent again when the packet that had it is lost.
type retransmittable struct {
	kind   retransmitKind
	offset uint64 // crypto, stream
	length uint64
	stream uint64
	fin    bool
}

type retransmitKind int

const (
	retransmitCrypto retransmitKind = iota
	retransmitStream
	retransmitHandshakeDone
	retransmitMaxData
	retransmitMaxStreamData
	retransmitPing
)

// pnSpace is the state of one packet number space.
type pnSpace struct {
	send, recv *protect.Keys
	discarded  bool

	nextPN       uint64
	largestAcked int64 // of the packets sent, -1 before any
	sent         []*sentPacket

	largestRecv int64 // -1 before any
	received    rangeSet
	ackNeeded   bool // an ack-eliciting packet came and is not acknowledged yet

	// the CRYPTO stream (RFC 9000 section 19.6)
	cryptoOut     []byte      // all the data of TLS at this level
	cryptoNext    uint64      // the offset of the data not sent yet
	cryptoLost    []byteRange // data sent in packets that were lost
	cryptoIn      reassembly
	sendPing      bool // a probe with nothing to send again
	handshakeDone bool // HANDSHAKE_DONE to send (server, application space)
}

type byteRange struct{ offset, length uint64 }

func newPNSpace() *pnSpace {
	return &pnSpace{largestAcked: -1, largestRecv: -1}
}

// reassembly puts received data in order (the CRYPTO stream, and the streams).
type reassembly struct {
	offset  uint64            // the data before it was given out
	pending map[uint64][]byte // data at an offset after it
}

// push takes data at offset and gives what is now in order.
func (r *reassembly) push(offset uint64, data []byte) []byte {
	end := offset + uint64(len(data))
	if end <= r.offset {
		return nil
	}
	if offset < r.offset {
		data = data[r.offset-offset:]
		offset = r.offset
	}
	if offset > r.offset {
		if r.pending == nil {
			r.pending = map[uint64][]byte{}
		}
		if old, ok := r.pending[offset]; !ok || len(old) < len(data) {
			r.pending[offset] = append([]byte(nil), data...)
		}
		return nil
	}
	out := append([]byte(nil), data...)
	r.offset = end
	for {
		progressed := false
		for off, d := range r.pending {
			if off > r.offset {
				continue
			}
			delete(r.pending, off)
			if e := off + uint64(len(d)); e > r.offset {
				out = append(out, d[r.offset-off:]...)
				r.offset = e
			}
			progressed = true
		}
		if !progressed {
			return out
		}
	}
}
