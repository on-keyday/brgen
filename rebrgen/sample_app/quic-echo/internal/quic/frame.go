package quic

import (
	"fmt"

	"brgen.sample/quicecho/internal/gen/qframe"
)

// The frames (RFC 9000 section 19) through the code generated from example/quic_frame.bgn.
// Each format of it starts with the frame type, so a frame is read from where its type
// starts, once the type tells which format it is. PADDING has no format: it is by hand.

// The error codes of RFC 9000 section 20.1 that this endpoint sends.
const (
	errNoError            = 0x00
	errInternal           = 0x01
	errFlowControl        = 0x03
	errStreamState        = 0x05
	errFrameEncoding      = 0x07
	errTransportParameter = 0x08
	errProtocolViolation  = 0x0a
	errCryptoBase         = 0x100 // + the TLS alert
)

// transportError closes the connection with an error code of RFC 9000 section 20.1.
type transportError struct {
	code   uint64
	frame  uint64
	reason string
}

func (e *transportError) Error() string {
	return fmt.Sprintf("transport error %#x: %s", e.code, e.reason)
}

func protocolError(code uint64, format string, a ...any) error {
	return &transportError{code: code, reason: fmt.Sprintf(format, a...)}
}

func varInt(x uint64) qframe.VarInt {
	var v qframe.VarInt
	switch {
	case x < 1<<6:
		v.SetPrefix(0)
	case x < 1<<14:
		v.SetPrefix(1)
	case x < 1<<30:
		v.SetPrefix(2)
	default:
		v.SetPrefix(3)
	}
	v.SetValue(x)
	return v
}

func frameHeader(t uint64) qframe.FrameHeader {
	return qframe.FrameHeader{Type: varInt(t)}
}

// frame is a frame that was read.
type frame struct {
	typ  uint64
	ack  *qframe.AckFrame
	data []byte // CRYPTO, STREAM
	// CRYPTO, STREAM: the offset; MAX_DATA, MAX_STREAM_DATA, MAX_STREAMS: the limit;
	// CONNECTION_CLOSE: the error code
	offset   uint64
	stream   uint64
	fin      bool
	reason   []byte
	ackOnly  bool // ACK, PADDING, CONNECTION_CLOSE: not ack-eliciting (RFC 9000 section 13.2)
	isStream bool
}

// decoder is what the formats have in common for reading.
type decoder interface {
	DecodeSlice(b []byte, off *int) error
}

// parseFrames reads the frames of a payload.
func parseFrames(payload []byte) ([]frame, error) {
	var out []frame
	off := 0
	for off < len(payload) {
		if payload[off] == 0 { // PADDING
			off++
			continue
		}
		var h qframe.FrameHeader
		start := off
		if err := h.DecodeSlice(payload, &off); err != nil {
			return nil, &transportError{code: errFrameEncoding, reason: err.Error()}
		}
		t := h.Type.U64()
		off = start
		f := frame{typ: t}
		var d decoder
		switch {
		case t == uint64(qframe.FrameType_PING):
			d = &qframe.PingFrame{}
		case t == uint64(qframe.FrameType_ACK) || t == uint64(qframe.FrameType_ACK_ECN):
			f.ack = &qframe.AckFrame{}
			f.ackOnly = true
			d = f.ack
		case t == uint64(qframe.FrameType_CRYPTO):
			var c qframe.CryptoFrame
			if err := c.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.offset, f.data = c.Offset.U64(), c.Data
		case t >= uint64(qframe.FrameType_STREAM) && t <= uint64(qframe.FrameType_STREAM)+7:
			var s qframe.StreamFrame
			if err := s.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.isStream = true
			f.stream = s.StreamId.U64()
			if o := s.Offset(); o != nil {
				f.offset = o.U64()
			}
			f.data = s.Data()
			f.fin = t&1 == 1
		case t == uint64(qframe.FrameType_MAX_DATA):
			var m qframe.MaxDataFrame
			if err := m.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.offset = m.MaxData.U64()
		case t == uint64(qframe.FrameType_MAX_STREAM_DATA):
			var m qframe.MaxStreamDataFrame
			if err := m.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.stream, f.offset = m.StreamId.U64(), m.MaxStreamData.U64()
		case t == uint64(qframe.FrameType_MAX_STREAMS_BIDI) || t == uint64(qframe.FrameType_MAX_STREAMS_UNI):
			var m qframe.MaxStreamsFrame
			if err := m.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.offset = m.MaxStreams.U64()
		case t == uint64(qframe.FrameType_CONNECTION_CLOSE) || t == uint64(qframe.FrameType_CONNECTION_CLOSE_APP):
			var c qframe.ConnectionCloseFrame
			if err := c.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
			f.offset, f.reason, f.ackOnly = c.Error.U64(), c.ReasonPhrase, true
		case t == uint64(qframe.FrameType_HANDSHAKE_DONE):
			d = &qframe.HandshakeDoneFrame{}
		// read and not used: this endpoint keeps one connection ID and one path, and does not
		// stop or reset streams
		case t == uint64(qframe.FrameType_NEW_CONNECTION_ID):
			d = &qframe.NewConnectionIdFrame{}
		case t == uint64(qframe.FrameType_RETIRE_CONNECTION_ID):
			d = &qframe.RetireConnectionIdFrame{}
		case t == uint64(qframe.FrameType_NEW_TOKEN):
			d = &qframe.NewTokenFrame{}
		case t == uint64(qframe.FrameType_RESET_STREAM):
			d = &qframe.ResetStreamFrame{}
		case t == uint64(qframe.FrameType_STOP_SENDING):
			d = &qframe.StopSendingFrame{}
		case t == uint64(qframe.FrameType_DATA_BLOCKED):
			d = &qframe.DataBlockedFrame{}
		case t == uint64(qframe.FrameType_STREAM_DATA_BLOCKED):
			d = &qframe.StreamDataBlockedFrame{}
		case t == uint64(qframe.FrameType_STREAMS_BLOCKED_BIDI) || t == uint64(qframe.FrameType_STREAMS_BLOCKED_UNI):
			d = &qframe.StreamsBlockedFrame{}
		case t == uint64(qframe.FrameType_PATH_CHALLENGE):
			d = &qframe.PathChallengeFrame{}
		case t == uint64(qframe.FrameType_PATH_RESPONSE):
			d = &qframe.PathResponseFrame{}
		default:
			return nil, &transportError{code: errFrameEncoding, frame: t, reason: fmt.Sprintf("unknown frame type %#x", t)}
		}
		if d != nil {
			if err := d.DecodeSlice(payload, &off); err != nil {
				return nil, &transportError{code: errFrameEncoding, frame: t, reason: err.Error()}
			}
		}
		out = append(out, f)
	}
	return out, nil
}

// ackedRanges gives the packet numbers that an ACK frame acknowledges (RFC 9000 section 19.3.1).
func ackedRanges(a *qframe.AckFrame) ([]pnRange, error) {
	largest := a.LargestAcked.U64()
	first := a.FirstAckBlock.U64()
	if first > largest {
		return nil, protocolError(errFrameEncoding, "first ACK range %d above the largest %d", first, largest)
	}
	out := []pnRange{{largest - first, largest}}
	smallest := largest - first
	for _, b := range a.AckBlocks {
		gap, length := b.Gap.U64(), b.Length.U64()
		if smallest < gap+2 {
			return nil, protocolError(errFrameEncoding, "ACK range below 0")
		}
		l := smallest - gap - 2
		if length > l {
			return nil, protocolError(errFrameEncoding, "ACK range below 0")
		}
		smallest = l - length
		out = append(out, pnRange{smallest, l})
	}
	return out, nil
}

// appendAck writes the ACK frame of the packets received.
func appendAck(b []byte, r rangeSet) []byte {
	a := qframe.AckFrame{
		Hdr:           frameHeader(uint64(qframe.FrameType_ACK)),
		LargestAcked:  varInt(r[0].last),
		AckDelay:      varInt(0),
		AckBlockCount: varInt(uint64(len(r) - 1)),
		FirstAckBlock: varInt(r[0].last - r[0].first),
	}
	for i := 1; i < len(r); i++ {
		a.AckBlocks = append(a.AckBlocks, qframe.AckBlock{
			Gap:    varInt(r[i-1].first - r[i].last - 2),
			Length: varInt(r[i].last - r[i].first),
		})
	}
	return mustAppend(a.Append(b))
}

func appendCrypto(b []byte, offset uint64, data []byte) []byte {
	c := qframe.CryptoFrame{
		Hdr:    frameHeader(uint64(qframe.FrameType_CRYPTO)),
		Offset: varInt(offset),
		Length: varInt(uint64(len(data))),
		Data:   data,
	}
	return mustAppend(c.Append(b))
}

// cryptoOverhead is the most that a CRYPTO frame adds to its data.
const cryptoOverhead = 1 + 8 + 2

// appendStream writes a STREAM frame with the offset and the length.
func appendStream(b []byte, id, offset uint64, data []byte, fin bool) []byte {
	t := uint64(qframe.FrameType_STREAM) | 0x04 | 0x02
	if fin {
		t |= 0x01
	}
	s := qframe.StreamFrame{Hdr: frameHeader(t), StreamId: varInt(id)}
	if !s.SetOffset(varInt(offset)) || !s.SetLength(varInt(uint64(len(data)))) || !s.SetData(data) {
		panic("STREAM frame: a setter refused a value")
	}
	return mustAppend(s.Append(b))
}

// streamOverhead is the most that a STREAM frame adds to its data.
const streamOverhead = 1 + 8 + 8 + 2

func appendMaxData(b []byte, limit uint64) []byte {
	m := qframe.MaxDataFrame{Hdr: frameHeader(uint64(qframe.FrameType_MAX_DATA)), MaxData: varInt(limit)}
	return mustAppend(m.Append(b))
}

func appendMaxStreamData(b []byte, id, limit uint64) []byte {
	m := qframe.MaxStreamDataFrame{Hdr: frameHeader(uint64(qframe.FrameType_MAX_STREAM_DATA)), StreamId: varInt(id), MaxStreamData: varInt(limit)}
	return mustAppend(m.Append(b))
}

func appendHandshakeDone(b []byte) []byte {
	h := qframe.HandshakeDoneFrame{Hdr: frameHeader(uint64(qframe.FrameType_HANDSHAKE_DONE))}
	return mustAppend(h.Append(b))
}

func appendPing(b []byte) []byte {
	p := qframe.PingFrame{Hdr: frameHeader(uint64(qframe.FrameType_PING))}
	return mustAppend(p.Append(b))
}

// appendClose writes CONNECTION_CLOSE: of the transport (0x1c) or of the application (0x1d).
func appendClose(b []byte, app bool, code, frameType uint64, reason string) []byte {
	t := uint64(qframe.FrameType_CONNECTION_CLOSE)
	if app {
		t = uint64(qframe.FrameType_CONNECTION_CLOSE_APP)
	}
	c := qframe.ConnectionCloseFrame{
		Hdr:             frameHeader(t),
		Error:           varInt(code),
		ReasonPhraseLen: varInt(uint64(len(reason))),
		ReasonPhrase:    []byte(reason),
	}
	if !app && !c.SetErrFrame(varInt(frameType)) {
		panic("CONNECTION_CLOSE: a setter refused a value")
	}
	return mustAppend(c.Append(b))
}

// mustAppend is for the frames this endpoint makes, which the generated code takes: an error
// is a mistake of this code.
func mustAppend(b []byte, err error) []byte {
	if err != nil {
		panic(fmt.Sprintf("a frame cannot be written: %v", err))
	}
	return b
}
