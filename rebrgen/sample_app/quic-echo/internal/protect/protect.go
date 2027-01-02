// Package protect is the packet protection of QUIC v1 (RFC 9001 section 5): the keys of a secret,
// the AEAD of the payload, and the header protection. It is written by hand with crypto/*: the
// .bgn describes the bytes, not the cryptography.
package protect

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/hkdf"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/tls"
	"encoding/binary"
	"errors"
	"fmt"
	"hash"
)

// InitialSalt is the salt of the Initial secrets of QUIC v1 (RFC 9001 section 5.2).
var InitialSalt = []byte{
	0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
	0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a,
}

// SampleLength is the number of bytes of the ciphertext that header protection samples (AES).
const SampleLength = 16

// Overhead is the length of the authentication tag that the AEAD adds.
const Overhead = 16

// ExpandLabel is HKDF-Expand-Label of TLS 1.3 (RFC 8446 section 7.1) with an empty context.
func ExpandLabel(h func() hash.Hash, secret []byte, label string, length int) []byte {
	full := "tls13 " + label
	info := make([]byte, 0, 4+len(full))
	info = binary.BigEndian.AppendUint16(info, uint16(length))
	info = append(info, byte(len(full)))
	info = append(info, full...)
	info = append(info, 0) // context
	out, err := hkdf.Expand(h, secret, string(info), length)
	if err != nil {
		panic(fmt.Sprintf("HKDF-Expand-Label %q: %v", label, err)) // only for a length that no caller asks
	}
	return out
}

// InitialSecrets gives the secrets of the client and of the server for the Initial packets, from
// the Destination Connection ID of the first packet of the client (RFC 9001 section 5.2).
func InitialSecrets(dcid []byte) (client, server []byte) {
	initial, err := hkdf.Extract(sha256.New, dcid, InitialSalt)
	if err != nil {
		panic(fmt.Sprintf("HKDF-Extract: %v", err))
	}
	return ExpandLabel(sha256.New, initial, "client in", 32), ExpandLabel(sha256.New, initial, "server in", 32)
}

// Keys protect the packets of one direction at one encryption level.
type Keys struct {
	Key, IV, HP []byte // as derived, for the tests
	aead        cipher.AEAD
	hp          cipher.Block
}

// NewKeys derives the keys of a secret for a TLS 1.3 cipher suite (RFC 9001 section 5.1).
// ChaCha20-Poly1305 is not in the standard library and is refused.
func NewKeys(suite uint16, secret []byte) (*Keys, error) {
	var h func() hash.Hash
	var keyLength int
	switch suite {
	case tls.TLS_AES_128_GCM_SHA256:
		h, keyLength = sha256.New, 16
	case tls.TLS_AES_256_GCM_SHA384:
		h, keyLength = sha512.New384, 32
	default:
		return nil, fmt.Errorf("cipher suite %s is not supported", tls.CipherSuiteName(suite))
	}
	k := &Keys{
		Key: ExpandLabel(h, secret, "quic key", keyLength),
		IV:  ExpandLabel(h, secret, "quic iv", 12),
		HP:  ExpandLabel(h, secret, "quic hp", keyLength),
	}
	block, err := aes.NewCipher(k.Key)
	if err != nil {
		return nil, err
	}
	if k.aead, err = cipher.NewGCM(block); err != nil {
		return nil, err
	}
	if k.hp, err = aes.NewCipher(k.HP); err != nil {
		return nil, err
	}
	return k, nil
}

// InitialKeys gives the keys of the Initial packets of a client and of a server.
func InitialKeys(dcid []byte) (client, server *Keys) {
	c, s := InitialSecrets(dcid)
	var err error
	if client, err = NewKeys(tls.TLS_AES_128_GCM_SHA256, c); err != nil {
		panic(err)
	}
	if server, err = NewKeys(tls.TLS_AES_128_GCM_SHA256, s); err != nil {
		panic(err)
	}
	return client, server
}

func (k *Keys) nonce(pn uint64) []byte {
	n := make([]byte, len(k.IV))
	copy(n, k.IV)
	for i := 0; i < 8; i++ {
		n[len(n)-1-i] ^= byte(pn >> (8 * i))
	}
	return n
}

// Mask is the header protection mask of a sample of the ciphertext (AES-ECB, section 5.4.3).
func (k *Keys) Mask(sample []byte) [5]byte {
	var out [aes.BlockSize]byte
	k.hp.Encrypt(out[:], sample[:SampleLength])
	return [5]byte(out[:5])
}

// ErrShort is the error of a packet too short to hold a sample of its ciphertext.
var ErrShort = errors.New("packet too short for the header protection sample")

// Protect encrypts the payload of a packet and protects its header. header is the unprotected
// header up to and including the packet number, whose length is pnLength and whose value (the
// full packet number) is pn. The packet is header + ciphertext.
func (k *Keys) Protect(header []byte, pnLength int, pn uint64, payload []byte) ([]byte, error) {
	pnOffset := len(header) - pnLength
	packet := k.aead.Seal(append([]byte(nil), header...), k.nonce(pn), payload, header)
	sampleOffset := pnOffset + 4
	if len(packet) < sampleOffset+SampleLength {
		return nil, ErrShort
	}
	mask := k.Mask(packet[sampleOffset:])
	if packet[0]&0x80 != 0 {
		packet[0] ^= mask[0] & 0x0f
	} else {
		packet[0] ^= mask[0] & 0x1f
	}
	for i := 0; i < pnLength; i++ {
		packet[pnOffset+i] ^= mask[1+i]
	}
	return packet, nil
}

// Unprotected is a packet without its protection.
type Unprotected struct {
	Header   []byte // the header up to and including the packet number, without protection
	PNLength int
	PN       uint64 // the full packet number
	Payload  []byte
}

// Unprotect removes the header protection of a packet, whose packet number starts at pnOffset,
// decodes the packet number next to largest (the largest one received in its space, or -1), and
// decrypts the payload. The packet is not changed.
func (k *Keys) Unprotect(packet []byte, pnOffset int, largest int64) (*Unprotected, error) {
	sampleOffset := pnOffset + 4
	if len(packet) < sampleOffset+SampleLength {
		return nil, ErrShort
	}
	mask := k.Mask(packet[sampleOffset:])
	first := packet[0]
	if first&0x80 != 0 {
		first ^= mask[0] & 0x0f
	} else {
		first ^= mask[0] & 0x1f
	}
	pnLength := int(first&0x03) + 1
	header := append([]byte(nil), packet[:pnOffset+pnLength]...)
	header[0] = first
	var truncated uint64
	for i := 0; i < pnLength; i++ {
		header[pnOffset+i] ^= mask[1+i]
		truncated = truncated<<8 | uint64(header[pnOffset+i])
	}
	pn := DecodePacketNumber(largest, truncated, pnLength*8)
	payload, err := k.aead.Open(nil, k.nonce(pn), packet[len(header):], header)
	if err != nil {
		return nil, fmt.Errorf("packet %d: %w", pn, err)
	}
	return &Unprotected{Header: header, PNLength: pnLength, PN: pn, Payload: payload}, nil
}

// DecodePacketNumber is the algorithm of RFC 9000 appendix A.3.
func DecodePacketNumber(largest int64, truncated uint64, bits int) uint64 {
	expected := uint64(largest + 1)
	win := uint64(1) << bits
	hwin := win / 2
	mask := win - 1
	candidate := (expected &^ mask) | truncated
	if candidate+hwin <= expected && candidate < (1<<62)-win {
		return candidate + win
	}
	if candidate > expected+hwin && candidate >= win {
		return candidate - win
	}
	return candidate
}

// PacketNumberLength is the number of bytes to send pn with, when largestAcked (or -1) is the
// largest one that the peer acknowledged (RFC 9000 appendix A.2).
func PacketNumberLength(pn uint64, largestAcked int64) int {
	var unacked uint64
	if largestAcked < 0 {
		unacked = pn + 1
	} else {
		unacked = pn - uint64(largestAcked)
	}
	// log2(unacked) + 1 bits: unacked <= 2^(8n-1) fits in n bytes
	for n := 1; n < 4; n++ {
		if unacked <= 1<<(8*n-1) {
			return n
		}
	}
	return 4
}
