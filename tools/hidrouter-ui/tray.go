package main

import (
	"encoding/json"
	"fmt"
	"strings"
	"time"
)

// Tray is what the notification-area icon shows and does.
type Tray struct {
	Console *Console
	Manager *Manager
	Hello   bool   // say where the program went
	Open    func() // open the page in a browser
	Quit    func() // tidy up; the program ends after it
}

// trayLook is the icon's tooltip and the active slot's colour ("" for none).
type trayLook struct {
	tip   string
	color string
}

// look asks the router which slot is active.
func (t Tray) look() trayLook {
	status := t.Manager.Status()
	if !status.Connected {
		if strings.HasPrefix(status.Error, "released") {
			return trayLook{tip: "HID Router: port released"}
		}
		return trayLook{tip: "HID Router: not connected"}
	}
	look := trayLook{tip: "HID Router\n" + status.Detail}
	reply, err := t.Manager.Do("state", 4*time.Second)
	if err != nil || !reply.OK {
		return look
	}
	var state struct {
		Link struct {
			Active int `json:"active_slot"`
		} `json:"link"`
		Slots []struct {
			Slot  int    `json:"slot"`
			Color string `json:"color"`
			Label string `json:"label"`
		} `json:"slots"`
	}
	if json.Unmarshal(reply.Result, &state) != nil {
		return look
	}
	for _, s := range state.Slots {
		if s.Slot == state.Link.Active {
			look.color = s.Color
			name := fmt.Sprintf("slot %d", s.Slot)
			if s.Label != "" {
				name += ", " + s.Label
			}
			look.tip = "HID Router: " + name + "\n" + status.Detail
		}
	}
	return look
}

// changesLook reports whether an event may change what the icon shows.
func changesLook(event json.RawMessage) bool {
	var e struct {
		Evt string `json:"evt"`
	}
	json.Unmarshal(event, &e)
	switch e.Evt {
	case "link", "boot", "slot_selected", "slot_color", "slot_labelled", "slots_swapped":
		return true
	}
	return false
}

// watch reports how the icon should look, now and after each change.
func (t Tray) watch(show func(trayLook)) {
	events, stop := t.Manager.Listen()
	defer stop()
	last := trayLook{}
	for {
		if look := t.look(); look != last {
			last = look
			show(look)
		}
		for !changesLook(<-events) {
		}
	}
}
