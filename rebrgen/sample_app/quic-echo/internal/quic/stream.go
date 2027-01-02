package quic

import (
	"context"
	"fmt"
	"io"
)

// Stream is a bidirectional stream (RFC 9000 section 2).
type Stream struct {
	c  *Conn
	id uint64

	// sending
	out               []byte // all the data written; kept until the connection ends
	sendNext          uint64 // the offset of the data not sent yet
	lost              []streamRange
	finWanted, finSet bool // Close was called; the FIN was sent
	peerMax           uint64

	// receiving
	in                reassembly
	readable          []byte
	highest           uint64 // the largest offset received
	finalSize         int64  // -1 before the FIN
	maxRecv           uint64 // the limit sent to the peer
	read              uint64
	sendMaxStreamData bool
}

type streamRange struct {
	byteRange
	fin bool
}

func (c *Conn) newStream(id uint64) *Stream {
	st := &Stream{c: c, id: id, finalSize: -1, maxRecv: streamWindow}
	if c.peerParams != nil {
		if c.isClient == (id&1 == 0) { // opened by this endpoint
			st.peerMax = c.peerParams.maxStreamDataBR
		} else {
			st.peerMax = c.peerParams.maxStreamDataBL
		}
	}
	c.streams[id] = st
	return st
}

// ID is the stream ID.
func (st *Stream) ID() uint64 { return st.id }

// OpenStream opens a bidirectional stream.
func (c *Conn) OpenStream() (*Stream, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closing || c.ended() {
		return nil, ErrClosed
	}
	if c.nextStreamID/4 >= c.peerMaxStreams {
		return nil, fmt.Errorf("quic: the peer allows %d streams", c.peerMaxStreams)
	}
	st := c.newStream(c.nextStreamID)
	c.nextStreamID += 4
	return st, nil
}

// AcceptStream waits for a stream that the peer opens.
func (c *Conn) AcceptStream(ctx context.Context) (*Stream, error) {
	select {
	case st := <-c.accept:
		return st, nil
	case <-c.done:
		return nil, c.Err()
	case <-ctx.Done():
		return nil, ctx.Err()
	}
}

// Write queues data; it is sent as flow control allows.
func (st *Stream) Write(p []byte) (int, error) {
	c := st.c
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closing || c.ended() {
		return 0, c.errLocked()
	}
	if st.finWanted {
		return 0, fmt.Errorf("quic: write to stream %d after Close", st.id)
	}
	st.out = append(st.out, p...)
	c.poke()
	return len(p), nil
}

// Close ends the sending side of the stream (FIN).
func (st *Stream) Close() error {
	c := st.c
	c.mu.Lock()
	defer c.mu.Unlock()
	st.finWanted = true
	c.poke()
	return nil
}

func (c *Conn) errLocked() error {
	if c.err != nil {
		return c.err
	}
	return ErrClosed
}

// Read reads data in order; it is io.EOF after the FIN.
func (st *Stream) Read(p []byte) (int, error) {
	c := st.c
	c.mu.Lock()
	defer c.mu.Unlock()
	for len(st.readable) == 0 {
		if st.finalSize >= 0 && st.read == uint64(st.finalSize) {
			return 0, io.EOF
		}
		if c.closing || c.ended() {
			return 0, c.errLocked()
		}
		c.cond.Wait()
	}
	n := copy(p, st.readable)
	st.readable = st.readable[n:]
	st.read += uint64(n)
	c.consumed += uint64(n)
	// give credit again when half of a window is used (RFC 9000 section 4.2)
	if st.finalSize < 0 && st.maxRecv-st.read < streamWindow/2 {
		st.maxRecv = st.read + streamWindow
		st.sendMaxStreamData = true
		c.poke()
	}
	if c.maxData-c.consumed < connWindow/2 {
		c.maxData = c.consumed + connWindow
		c.sendMaxData = true
		c.poke()
	}
	return n, nil
}

func (c *Conn) onStreamFrame(f frame) error {
	st := c.streams[f.stream]
	if st == nil {
		bidi := f.stream&2 == 0
		byPeer := (f.stream&1 == 0) != c.isClient
		if !bidi || !byPeer {
			return &transportError{code: errStreamState, frame: f.typ, reason: fmt.Sprintf("STREAM for stream %d, not open", f.stream)}
		}
		if f.stream/4 >= maxStreams {
			return &transportError{code: 0x04, frame: f.typ, reason: fmt.Sprintf("stream %d over the limit", f.stream)} // STREAM_LIMIT_ERROR
		}
		st = c.newStream(f.stream)
		select {
		case c.accept <- st:
		default:
		}
	}
	end := f.offset + uint64(len(f.data))
	if end > st.maxRecv {
		return &transportError{code: errFlowControl, frame: f.typ, reason: fmt.Sprintf("stream %d: %d bytes over the limit %d", st.id, end, st.maxRecv)}
	}
	if st.finalSize >= 0 && (end > uint64(st.finalSize) || f.fin && end != uint64(st.finalSize)) {
		return &transportError{code: 0x06, frame: f.typ, reason: "data after the final size"} // FINAL_SIZE_ERROR
	}
	if f.fin {
		if end < st.highest {
			return &transportError{code: 0x06, frame: f.typ, reason: "final size below the data"}
		}
		st.finalSize = int64(end)
	}
	if end > st.highest {
		c.recvData += end - st.highest
		st.highest = end
		if c.recvData > c.maxData {
			return &transportError{code: errFlowControl, frame: f.typ, reason: "connection over the limit"}
		}
	}
	if data := st.in.push(f.offset, f.data); len(data) > 0 {
		st.readable = append(st.readable, data...)
	}
	c.cond.Broadcast()
	return nil
}

// appendData writes STREAM frames of the stream to b, up to avail bytes.
func (st *Stream) appendData(b []byte, avail int) ([]byte, []retransmittable) {
	c := st.c
	var frames []retransmittable
	for len(st.lost) > 0 && avail-len(b) > streamOverhead {
		r := &st.lost[0]
		n := min(r.length, uint64(avail-len(b)-streamOverhead))
		fin := r.fin && n == r.length
		b = appendStream(b, st.id, r.offset, st.out[r.offset:r.offset+n], fin)
		frames = append(frames, retransmittable{kind: retransmitStream, stream: st.id, offset: r.offset, length: n, fin: fin})
		r.offset += n
		r.length -= n
		if r.length == 0 {
			st.lost = st.lost[1:]
		}
	}
	for avail-len(b) > streamOverhead {
		n := uint64(len(st.out)) - st.sendNext
		n = min(n, uint64(avail-len(b)-streamOverhead))
		n = min(n, st.peerMax-st.sendNext, c.peerMaxData-c.sentData)
		fin := st.finWanted && !st.finSet && st.sendNext+n == uint64(len(st.out))
		if n == 0 && !fin {
			break
		}
		b = appendStream(b, st.id, st.sendNext, st.out[st.sendNext:st.sendNext+n], fin)
		frames = append(frames, retransmittable{kind: retransmitStream, stream: st.id, offset: st.sendNext, length: n, fin: fin})
		st.sendNext += n
		c.sentData += n
		if fin {
			st.finSet = true
			break
		}
	}
	return b, frames
}
