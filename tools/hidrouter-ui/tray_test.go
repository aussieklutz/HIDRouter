package main

import (
	"strings"
	"testing"
	"time"
)

func TestTrayFollowsActiveSlot(t *testing.T) {
	m := NewManager("demo", "", "")
	looks := make(chan trayLook, 16)
	go Tray{Manager: m}.watch(func(l trayLook) { looks <- l })
	expect := func(color, tip string) {
		t.Helper()
		deadline := time.After(5 * time.Second)
		for {
			select {
			case l := <-looks:
				if l.color == color && strings.Contains(l.tip, tip) {
					return
				}
			case <-deadline:
				t.Fatalf("never showed %s, %q", color, tip)
			}
		}
	}
	do := func(command string) {
		t.Helper()
		if r, err := m.Do(command, time.Second); err != nil || !r.OK {
			t.Fatalf("%s: %v %s", command, err, r.Error)
		}
	}
	expect("blue", "slot 3, Phone")
	do("select 2")
	expect("green", "slot 2, Work laptop")
	do("color 2 magenta")
	expect("magenta", "slot 2")
	do("swap 2 5") // the active slot follows its device
	expect("cyan", "slot 5, Work laptop")
	m.Release(time.Minute)
	expect("", "released")
}
