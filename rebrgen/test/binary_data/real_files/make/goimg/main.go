// Writes small images with the encoders of the Go standard library.
// usage: go run . <out dir>
package main

import (
	"bytes"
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

	b.Reset()
	gray := image.NewGray(image.Rect(0, 0, 8, 8))
	for i := range gray.Pix {
		gray.Pix[i] = uint8(i * 4)
	}
	must(jpeg.Encode(&b, gray, &jpeg.Options{Quality: 50}))
	must(os.WriteFile(filepath.Join(dir, "gray_8x8.jpg"), b.Bytes(), 0o644))
}
