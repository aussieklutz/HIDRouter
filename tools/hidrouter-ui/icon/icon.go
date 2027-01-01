// Package icon draws the program's icon: HID over RTR, pixel by pixel so it
// stays sharp in the tray, with RTR in the active slot's colour.
package icon

import (
	"image"
	"image/color"
)

var (
	tile = color.NRGBA{0x12, 0x14, 0x19, 0xFF}
	top  = color.NRGBA{0xF2, 0xF3, 0xF5, 0xFF}
	idle = color.NRGBA{0x7A, 0x82, 0x90, 0xFF}
)

// The slot colours, brighter than on the page: thin letters on a dark tile.
var slotColors = map[string]color.NRGBA{
	"red":     {0xFF, 0x5C, 0x5C, 0xFF},
	"green":   {0x3E, 0xCF, 0x74, 0xFF},
	"blue":    {0x5B, 0x9B, 0xFF, 0xFF},
	"white":   {0xFF, 0xFF, 0xFF, 0xFF},
	"cyan":    {0x2F, 0xD0, 0xE0, 0xFF},
	"orange":  {0xFF, 0x9A, 0x3C, 0xFF},
	"purple":  {0xA8, 0x84, 0xFF, 0xFF},
	"magenta": {0xF0, 0x6B, 0xE0, 0xFF},
}

type font struct {
	rows, gap int // letter height, and between the two lines
	letters   map[rune][]string
}

var fonts = []font{
	{6, 2, map[rune][]string{
		'H': {"1001", "1001", "1111", "1001", "1001", "1001"},
		'I': {"111", "010", "010", "010", "010", "111"},
		'D': {"1110", "1001", "1001", "1001", "1001", "1110"},
		'R': {"1110", "1001", "1001", "1110", "1010", "1001"},
		'T': {"111", "010", "010", "010", "010", "010"},
	}},
	{7, 2, map[rune][]string{
		'H': {"10001", "10001", "10001", "11111", "10001", "10001", "10001"},
		'I': {"111", "010", "010", "010", "010", "010", "111"},
		'D': {"11110", "10001", "10001", "10001", "10001", "10001", "11110"},
		'R': {"11110", "10001", "10001", "11110", "10100", "10010", "10001"},
		'T': {"11111", "00100", "00100", "00100", "00100", "00100", "00100"},
	}},
}

func (f font) width(text string) int {
	w := len(text) - 1
	for _, c := range text {
		w += len(f.letters[c][0])
	}
	return w
}

func (f font) height() int { return 2*f.rows + f.gap }

// Draw returns the icon at size x size pixels. An unknown slot colour, or "",
// gives grey: no router.
func Draw(size int, slotColor string) *image.NRGBA {
	img := image.NewNRGBA(image.Rect(0, 0, size, size))
	radius := size / 8
	for y := 0; y < size; y++ {
		for x := 0; x < size; x++ {
			if insideRounded(x, y, size, radius) {
				img.SetNRGBA(x, y, tile)
			}
		}
	}

	// The font and whole-number scale that fill the tile best.
	room := size - 2*max(size/16, 1)
	var f font
	scale := 0
	for _, candidate := range fonts {
		s := room / max(candidate.height(), candidate.width("HID"), candidate.width("RTR"))
		if s > 0 && s*candidate.height() > scale*f.height() {
			f, scale = candidate, s
		}
	}
	if scale == 0 {
		return img // too small for letters
	}
	lower, ok := slotColors[slotColor]
	if !ok {
		lower = idle
	}
	y := (size - scale*f.height()) / 2
	f.write(img, "HID", y, scale, top)
	f.write(img, "RTR", y+scale*(f.rows+f.gap), scale, lower)
	return img
}

func (f font) write(img *image.NRGBA, text string, y, scale int, c color.NRGBA) {
	x := (img.Rect.Dx() - scale*f.width(text)) / 2
	for _, letter := range text {
		rows := f.letters[letter]
		for dy := 0; dy < f.rows*scale; dy++ {
			for dx := 0; dx < len(rows[0])*scale; dx++ {
				if rows[dy/scale][dx/scale] == '1' {
					img.SetNRGBA(x+dx, y+dy, c)
				}
			}
		}
		x += (len(rows[0]) + 1) * scale
	}
}

func insideRounded(x, y, size, radius int) bool {
	// Distance into a corner, in half pixels.
	corner := func(v int) int { return max(2*radius-2*v-1, 2*v+1-2*(size-radius), 0) }
	dx, dy := corner(x), corner(y)
	return dx*dx+dy*dy <= 4*radius*radius
}
