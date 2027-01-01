package icon

import (
	"image/color"
	"testing"
)

func count(size int, slot string, want color.NRGBA) int {
	img, n := Draw(size, slot), 0
	for y := 0; y < size; y++ {
		for x := 0; x < size; x++ {
			if img.NRGBAAt(x, y) == want {
				n++
			}
		}
	}
	return n
}

func TestLettersAtEverySize(t *testing.T) {
	for size := 16; size <= 256; size++ {
		if n := count(size, "green", slotColors["green"]); n < size*size/20 {
			t.Errorf("%d px: only %d pixels of RTR", size, n)
		}
		if count(size, "green", top) == 0 {
			t.Errorf("%d px: no HID", size)
		}
	}
}

func TestGreyWithoutRouter(t *testing.T) {
	if count(16, "", idle) == 0 || count(16, "blue", idle) != 0 {
		t.Error("grey only when there is no slot colour")
	}
}
