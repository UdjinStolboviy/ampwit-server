package server

import (
	"image"
	_ "image/gif"
	"image/jpeg"
	_ "image/png"
	"os"
	"path/filepath"

	"golang.org/x/image/draw"
	_ "golang.org/x/image/webp"
)

const (
	smallSide = 800      // enough for a phone's player screen
	maxPixels = 60 << 20 // a "decompression bomb" must not eat a Raspberry Pi's memory
)

// smallCover returns a copy of the picture that suits a phone, or the original when it is small already or cannot be read.
// Copies live next to the originals: pictures are named by their content, so a copy never goes stale.
func (s *Server) smallCover(name string) string {
	small := filepath.Join(s.covers, "small-"+filepath.Base(name))
	if _, err := os.Stat(small); err == nil {
		return small
	}
	s.coverMu.Lock()
	defer s.coverMu.Unlock()
	if _, err := os.Stat(small); err == nil {
		return small
	}
	f, err := os.Open(name)
	if err != nil {
		return name
	}
	defer f.Close()
	c, _, err := image.DecodeConfig(f)
	if err != nil || max(c.Width, c.Height) <= smallSide || c.Width*c.Height > maxPixels {
		return name
	}
	f.Seek(0, 0)
	src, _, err := image.Decode(f)
	if err != nil {
		return name
	}
	k := float64(smallSide) / float64(max(c.Width, c.Height))
	dst := image.NewRGBA(image.Rect(0, 0, max(1, int(float64(c.Width)*k+.5)), max(1, int(float64(c.Height)*k+.5))))
	draw.Draw(dst, dst.Bounds(), image.White, image.Point{}, draw.Src)
	draw.CatmullRom.Scale(dst, dst.Bounds(), src, src.Bounds(), draw.Over, nil)
	tmp, err := os.CreateTemp(s.covers, ".new-")
	if err != nil {
		return name
	}
	err = jpeg.Encode(tmp, dst, &jpeg.Options{Quality: 88})
	if e := tmp.Close(); err == nil {
		err = e
	}
	if err == nil {
		err = os.Rename(tmp.Name(), small)
	}
	if err != nil {
		os.Remove(tmp.Name())
		return name
	}
	return small
}
