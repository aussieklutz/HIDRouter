// gen writes the program file's icon (see the go:generate lines in
// tray_windows.go).
package main

import (
	"bytes"
	"encoding/binary"
	"image/png"
	"log"
	"os"

	"hidrouter-ui/icon"
)

func main() {
	if len(os.Args) != 2 {
		log.Fatal("usage: gen FILE.ico")
	}
	sizes := []int{16, 20, 24, 32, 40, 48, 64, 256}
	var head, images bytes.Buffer
	put := func(v any) { binary.Write(&head, binary.LittleEndian, v) }
	put([3]uint16{0, 1, uint16(len(sizes))})
	for _, size := range sizes {
		start := images.Len()
		if err := png.Encode(&images, icon.Draw(size, "blue")); err != nil {
			log.Fatal(err)
		}
		put([4]uint8{uint8(size), uint8(size), 0, 0}) // 256 is written as 0
		put([2]uint16{1, 32})
		put([2]uint32{uint32(images.Len() - start), uint32(6 + 16*len(sizes) + start)})
	}
	if err := os.WriteFile(os.Args[1], append(head.Bytes(), images.Bytes()...), 0o644); err != nil {
		log.Fatal(err)
	}
}
