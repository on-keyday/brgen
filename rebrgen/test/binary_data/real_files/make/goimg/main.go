// Writes small images with the encoders of the Go standard library.
// usage: go run . <out dir>
package main

import (
	"bytes"
	"image"
	"image/color"
	"image/color/palette"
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
	// 4x4 paletted image, colors 0..3 by position
	pal := image.NewPaletted(image.Rect(0, 0, 4, 4), palette.Plan9) // 256 colors: a global table of 256
	for y := 0; y < 4; y++ {
		for x := 0; x < 4; x++ {
			pal.SetColorIndex(x, y, uint8(x+y*4))
		}
	}
	var b bytes.Buffer
	must(gif.Encode(&b, pal, nil))
	must(os.WriteFile(filepath.Join(dir, "plan9_4x4.gif"), b.Bytes(), 0o644))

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

	b.Reset()
	gray := image.NewGray(image.Rect(0, 0, 8, 8))
	for i := range gray.Pix {
		gray.Pix[i] = uint8(i * 4)
	}
	must(jpeg.Encode(&b, gray, &jpeg.Options{Quality: 50}))
	must(os.WriteFile(filepath.Join(dir, "gray_8x8.jpg"), b.Bytes(), 0o644))
}
