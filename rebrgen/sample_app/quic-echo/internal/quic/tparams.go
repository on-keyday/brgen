package quic

import (
	"bytes"
	"fmt"

	"brgen.sample/quicecho/internal/gen/qtp"
)

// The transport parameters (RFC 9000 section 18) through the code generated from
// example/quic_transport_parameter.bgn: a parameter is an ID, a length and the bytes; an
// integer parameter is a variable-length integer in these bytes, read and written by hand.

type transportParams struct {
	originalDCID    []byte // server only
	initialSCID     []byte
	maxIdleTimeout  uint64 // milliseconds
	maxData         uint64
	maxStreamDataBL uint64 // initial_max_stream_data_bidi_local
	maxStreamDataBR uint64 // initial_max_stream_data_bidi_remote
	maxStreamsBidi  uint64
	has             map[qtp.TransportParameterID]bool
}

func qtpVarInt(x uint64) qtp.VarInt {
	var v qtp.VarInt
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

func (p *transportParams) marshal() []byte {
	var out []byte
	add := func(id qtp.TransportParameterID, value []byte) {
		t := qtp.TransportParameter{
			ParameterId: qtpVarInt(uint64(id)),
			Length:      qtpVarInt(uint64(len(value))),
			Value:       value,
		}
		out = mustAppend(t.Append(out))
	}
	integer := func(id qtp.TransportParameterID, x uint64) {
		v := qtpVarInt(x)
		add(id, mustAppend(v.Append(nil)))
	}
	if p.originalDCID != nil {
		add(qtp.TransportParameterID_OriginalDestinationConnectionId, p.originalDCID)
	}
	add(qtp.TransportParameterID_InitialSourceConnectionId, p.initialSCID)
	integer(qtp.TransportParameterID_MaxIdleTimeout, p.maxIdleTimeout)
	integer(qtp.TransportParameterID_InitialMaxData, p.maxData)
	integer(qtp.TransportParameterID_InitialMaxStreamDataBidiLocal, p.maxStreamDataBL)
	integer(qtp.TransportParameterID_InitialMaxStreamDataBidiRemote, p.maxStreamDataBR)
	integer(qtp.TransportParameterID_InitialMaxStreamsBidi, p.maxStreamsBidi)
	return out
}

func parseTransportParams(b []byte) (*transportParams, error) {
	p := &transportParams{has: map[qtp.TransportParameterID]bool{}}
	off := 0
	for off < len(b) {
		var t qtp.TransportParameter
		if err := t.DecodeSlice(b, &off); err != nil {
			return nil, protocolError(errTransportParameter, "transport parameters: %v", err)
		}
		id := qtp.TransportParameterID(t.ParameterId.U64())
		if p.has[id] {
			return nil, protocolError(errTransportParameter, "transport parameter %#x twice", uint64(id))
		}
		p.has[id] = true
		integer := func() (uint64, error) {
			var v qtp.VarInt
			o := 0
			if err := v.DecodeSlice(t.Value, &o); err != nil || o != len(t.Value) {
				return 0, protocolError(errTransportParameter, "transport parameter %#x: not one integer", uint64(id))
			}
			return v.U64(), nil
		}
		var err error
		switch id {
		case qtp.TransportParameterID_OriginalDestinationConnectionId:
			p.originalDCID = t.Value
		case qtp.TransportParameterID_InitialSourceConnectionId:
			p.initialSCID = t.Value
		case qtp.TransportParameterID_MaxIdleTimeout:
			p.maxIdleTimeout, err = integer()
		case qtp.TransportParameterID_InitialMaxData:
			p.maxData, err = integer()
		case qtp.TransportParameterID_InitialMaxStreamDataBidiLocal:
			p.maxStreamDataBL, err = integer()
		case qtp.TransportParameterID_InitialMaxStreamDataBidiRemote:
			p.maxStreamDataBR, err = integer()
		case qtp.TransportParameterID_InitialMaxStreamsBidi:
			p.maxStreamsBidi, err = integer()
		}
		if err != nil {
			return nil, err
		}
	}
	return p, nil
}

// checkConnectionIDs is RFC 9000 section 7.3: the connection IDs of the Initial packets are
// the ones that the peer says in its transport parameters.
func (p *transportParams) checkConnectionIDs(isClient bool, peerSCID, originalDCID []byte) error {
	if !p.has[qtp.TransportParameterID_InitialSourceConnectionId] {
		return protocolError(errTransportParameter, "no initial_source_connection_id")
	}
	if !bytes.Equal(p.initialSCID, peerSCID) {
		return protocolError(errTransportParameter, "initial_source_connection_id %x, the packets had %x", p.initialSCID, peerSCID)
	}
	if !isClient {
		if p.has[qtp.TransportParameterID_OriginalDestinationConnectionId] {
			return protocolError(errTransportParameter, "original_destination_connection_id from a client")
		}
		return nil
	}
	if !p.has[qtp.TransportParameterID_OriginalDestinationConnectionId] {
		return protocolError(errTransportParameter, "no original_destination_connection_id")
	}
	if !bytes.Equal(p.originalDCID, originalDCID) {
		return protocolError(errTransportParameter, "original_destination_connection_id %x, the client sent %x", p.originalDCID, originalDCID)
	}
	return nil
}

func (p *transportParams) String() string {
	return fmt.Sprintf("scid %x max_data %d stream_data %d/%d streams %d", p.initialSCID, p.maxData, p.maxStreamDataBL, p.maxStreamDataBR, p.maxStreamsBidi)
}
