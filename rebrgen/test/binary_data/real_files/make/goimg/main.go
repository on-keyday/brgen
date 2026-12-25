// Writes small images with the encoders of the Go standard library.
// usage: go run . <out dir>
package main

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"image"
	"image/color"
	"image/gif"
	"image/jpeg"
	"image/png"
	"os"
	"path/filepath"
)

func must(err error) {
	if err != nil {
		panic(err)
	}
}

func main() {
	dir := os.Args[1]
	var b bytes.Buffer
	// a 4x4 image with a global color table of 4 colors
	four := color.Palette{color.Black, color.White, color.RGBA{255, 0, 0, 255}, color.RGBA{0, 0, 255, 255}}
	img := image.NewPaletted(image.Rect(0, 0, 4, 4), four)
	for y := 0; y < 4; y++ {
		for x := 0; x < 4; x++ {
			img.SetColorIndex(x, y, uint8((x+y)%4))
		}
	}
	must(gif.Encode(&b, img, nil))
	must(os.WriteFile(filepath.Join(dir, "global_4x4.gif"), b.Bytes(), 0o644))

	// two frames: the first palette is the global table, the second frame has
	// another palette and gets a local table; EncodeAll writes a Graphic Control
	// Extension for each frame and a NETSCAPE2.0 Application Extension for the loop
	b.Reset()
	other := color.Palette{color.RGBA{0, 255, 0, 255}, color.RGBA{255, 255, 0, 255}}
	second := image.NewPaletted(image.Rect(0, 0, 2, 2), other)
	second.SetColorIndex(1, 1, 1)
	must(gif.EncodeAll(&b, &gif.GIF{
		Image:     []*image.Paletted{img, second},
		Delay:     []int{10, 20},
		LoopCount: 0,
	}))
	must(os.WriteFile(filepath.Join(dir, "two_frames.gif"), b.Bytes(), 0o644))

	b.Reset()
	small := image.NewPaletted(image.Rect(0, 0, 4, 4), color.Palette{color.Black, color.White, color.RGBA{255, 0, 0, 255}, color.RGBA{0, 0, 255, 255}})
	for y := 0; y < 4; y++ {
		for x := 0; x < 4; x++ {
			small.SetColorIndex(x, y, uint8((x+y)%4))
		}
	}
	must(png.Encode(&b, small))
	must(os.WriteFile(filepath.Join(dir, "palette_4x4.png"), b.Bytes(), 0o644))

	b.Reset()
	rgba := image.NewRGBA(image.Rect(0, 0, 3, 2))
	for i := range rgba.Pix {
		rgba.Pix[i] = uint8(i * 10)
	}
	must(png.Encode(&b, rgba))
	must(os.WriteFile(filepath.Join(dir, "rgba_3x2.png"), b.Bytes(), 0o644))

	must(os.WriteFile(filepath.Join(dir, "two_frames.png"), apng(), 0o644))

	b.Reset()
	gray := image.NewGray(image.Rect(0, 0, 8, 8))
	for i := range gray.Pix {
		gray.Pix[i] = uint8(i * 4)
	}
	must(jpeg.Encode(&b, gray, &jpeg.Options{Quality: 50}))
	must(os.WriteFile(filepath.Join(dir, "gray_8x8.jpg"), b.Bytes(), 0o644))
}

// the chunks of a PNG datastream after the signature, in order
type chunk struct {
	typ  string
	data []byte
}

func chunks(b []byte) []chunk {
	var cs []chunk
	for p := 8; p < len(b); {
		n := int(binary.BigEndian.Uint32(b[p:]))
		cs = append(cs, chunk{string(b[p+4 : p+8]), b[p+8 : p+8+n]})
		p += 12 + n
	}
	return cs
}

func writeChunk(b *bytes.Buffer, typ string, data []byte) {
	binary.Write(b, binary.BigEndian, uint32(len(data)))
	crc := crc32.NewIEEE()
	crc.Write([]byte(typ))
	crc.Write(data)
	b.WriteString(typ)
	b.Write(data)
	binary.Write(b, binary.BigEndian, crc.Sum32())
}

// fcTL (PNG 3rd ed. §11.3.6.2)
func fctl(seq, w, h, x, y uint32, delayNum, delayDen uint16, dispose, blend uint8) []byte {
	var b bytes.Buffer
	binary.Write(&b, binary.BigEndian, []uint32{seq, w, h, x, y})
	binary.Write(&b, binary.BigEndian, []uint16{delayNum, delayDen})
	b.Write([]byte{dispose, blend})
	return b.Bytes()
}

// An animated PNG of two frames (PNG 3rd ed. §11.3.6). image/png writes no
// animation chunks, so each frame is encoded by image/png and the chunks are put
// together here: the default image (IDAT) is the first frame of 4x4, and the
// second is a 2x2 frame at (1, 1) in an fdAT. acTL, fcTL and fdAT are made from
// the structure in §11.3.6.
func apng() []byte {
	first := image.NewRGBA(image.Rect(0, 0, 4, 4))
	for i := range first.Pix {
		first.Pix[i] = uint8(i * 3)
	}
	second := image.NewRGBA(image.Rect(0, 0, 2, 2))
	for i := range second.Pix {
		second.Pix[i] = 255 - uint8(i*5)
	}
	var f1, f2 bytes.Buffer
	must(png.Encode(&f1, first))
	must(png.Encode(&f2, second))
	var out bytes.Buffer
	out.Write(f1.Bytes()[:8])
	var actl bytes.Buffer
	binary.Write(&actl, binary.BigEndian, []uint32{2, 0}) // 2 frames, loop forever
	for _, c := range chunks(f1.Bytes()) {
		switch c.typ {
		case "IHDR":
			writeChunk(&out, c.typ, c.data)
			writeChunk(&out, "acTL", actl.Bytes())
			writeChunk(&out, "fcTL", fctl(0, 4, 4, 0, 0, 1, 10, 0, 0))
		case "IEND":
			writeChunk(&out, "fcTL", fctl(1, 2, 2, 1, 1, 20, 0, 1, 1))
			seq := uint32(2)
			for _, c2 := range chunks(f2.Bytes()) {
				if c2.typ == "IDAT" {
					var fdat bytes.Buffer
					binary.Write(&fdat, binary.BigEndian, seq)
					fdat.Write(c2.data)
					writeChunk(&out, "fdAT", fdat.Bytes())
					seq++
				}
			}
			writeChunk(&out, c.typ, c.data)
		default:
			writeChunk(&out, c.typ, c.data)
		}
	}
	return out.Bytes()
}
