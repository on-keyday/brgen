// Writes DER encodings with encoding/asn1 of the Go standard library.
// usage: go run . <out dir>
package main

import (
	"bytes"
	"encoding/asn1"
	"os"
	"path/filepath"
)

func write(dir, name string, v any) {
	b, err := asn1.Marshal(v)
	if err != nil {
		panic(err)
	}
	if err := os.WriteFile(filepath.Join(dir, name), b, 0o644); err != nil {
		panic(err)
	}
}

type pair struct {
	Number int
	Name   string `asn1:"utf8"`
}

type tagged100 struct {
	X int `asn1:"tag:100,explicit"`
}

type tagged200 struct {
	X int `asn1:"tag:200,explicit"`
}

func main() {
	dir := os.Args[1]
	write(dir, "integer_300.der", 300)                           // 02 02 01 2c
	write(dir, "octets_100.der", bytes.Repeat([]byte("b"), 100)) // short form length
	write(dir, "octets_200.der", bytes.Repeat([]byte("b"), 200)) // long form, 1 length octet
	write(dir, "octets_300.der", bytes.Repeat([]byte("b"), 300)) // long form, 2 length octets
	write(dir, "sequence.der", pair{Number: 5, Name: "brgen"})   // SEQUENCE { INTEGER, UTF8String }
	write(dir, "tag_100.der", tagged100{X: 5})                   // [100] EXPLICIT: tag number in 1 subsequent octet
	write(dir, "tag_200.der", tagged200{X: 5})                   // [200] EXPLICIT: tag number in 2 subsequent octets
}
