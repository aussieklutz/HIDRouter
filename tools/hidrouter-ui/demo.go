package main

import (
	"bufio"
	"encoding/json"
	"fmt"
	"io"
	"strconv"
	"strings"
	"sync"
	"time"
)

// demoTransport is a simulated router for -demo: it speaks the console line
// protocol with invented slots, so the UI can be tried
// without hardware and without showing anyone's real hosts.
type demoTransport struct {
	mu     sync.Mutex
	in     *io.PipeWriter // commands written by the client
	out    *io.PipeWriter // replies and events read by the client
	reader *io.PipeReader
	start  time.Time
	seq    int

	active  int
	pairing int
	slots   [6]demoSlot
	config  map[string]string
}

type demoSlot struct {
	Color    string
	Label    string
	Kind     string // "bluetooth", "receiver", ""
	Peer     string
	Receiver string
	RSSI     int
	Online   bool
	Power    string
	Temp     int
}

var demoPalette = []string{"red", "green", "blue", "white", "cyan", "orange", "purple", "magenta"}

func newDemoTransport() *demoTransport {
	d := &demoTransport{start: time.Now(), active: 3, config: map[string]string{
		"extra_buttons": "consumer", "hotkey_tap": "previous", "hotkey_double_tap": "next",
		"hotkey_hold": "bypass", "hotkey_digits": "on", "hotkey_keys": "both",
	}}
	d.slots = [6]demoSlot{
		{Color: "red", Label: "Desk PC", Kind: "receiver", Receiver: "02:00:00:00:00:01", RSSI: -41, Online: true, Power: "default", Temp: 36},
		{Color: "green", Label: "Work laptop", Kind: "receiver", Receiver: "02:00:00:00:00:02", RSSI: -66, Online: true, Power: "high", Temp: 39},
		{Color: "blue", Label: "Phone", Kind: "bluetooth", Peer: "02:00:00:00:00:03"},
		{Color: "white"},
		{Color: "cyan", Label: "Tablet", Kind: "bluetooth", Peer: "02:00:00:00:00:05"},
		{Color: "purple"},
	}
	cmdReader, cmdWriter := io.Pipe()
	d.reader, d.out = io.Pipe()
	d.in = cmdWriter
	go d.serve(cmdReader)
	return d
}

func (d *demoTransport) Describe() string            { return "Demo router (simulated)" }
func (d *demoTransport) Read(p []byte) (int, error)  { return d.reader.Read(p) }
func (d *demoTransport) Write(p []byte) (int, error) { return d.in.Write(p) }
func (d *demoTransport) Close() error {
	d.in.Close()
	d.out.Close()
	return nil
}

func (d *demoTransport) emit(line string) {
	fmt.Fprintf(d.out, "@%s\n", line)
}

func (d *demoTransport) event(name string, fields map[string]any) {
	d.seq++
	fields["evt"] = name
	fields["seq"] = d.seq
	fields["t"] = time.Since(d.start).Milliseconds()
	b, _ := json.Marshal(fields)
	d.emit(string(b))
}

func (d *demoTransport) serve(r io.Reader) {
	scanner := bufio.NewScanner(r)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		id, rest, _ := strings.Cut(line, " ")
		d.mu.Lock()
		result, err := d.handle(rest)
		d.mu.Unlock()
		if err != nil {
			b, _ := json.Marshal(err.Error())
			d.emit(fmt.Sprintf(`{"id":%s,"ok":false,"error":%s}`, id, b))
			continue
		}
		b, _ := json.Marshal(result)
		d.emit(fmt.Sprintf(`{"id":%s,"ok":true,"result":%s}`, id, b))
	}
}

func parseSlot(s string) (int, error) {
	n, err := strconv.Atoi(s)
	if err != nil || n < 1 || n > 6 {
		return 0, fmt.Errorf("slot must be 1-6")
	}
	return n, nil
}

func (d *demoTransport) handle(command string) (any, error) {
	args := strings.Fields(command)
	if len(args) == 0 {
		return nil, fmt.Errorf("empty command")
	}
	switch args[0] {
	case "events":
		return map[string]any{"next": d.seq + 1, "events": []any{}}, nil
	case "telemetry":
		return map[string]any{"up_ms": time.Since(d.start).Milliseconds(), "fw": "demo", "slot": d.active,
			"hub": map[string]any{"stalls": 0, "new_stalls": []any{}}}, nil
	case "receiver":
		if len(args) < 4 || args[1] != "power" {
			return nil, fmt.Errorf("receiver power N low|default|high")
		}
		n, err := parseSlot(args[2])
		if err != nil {
			return nil, err
		}
		if d.slots[n-1].Kind != "receiver" {
			return nil, fmt.Errorf("no receiver on that slot")
		}
		dbm := map[string]int{"low": 9, "default": 12, "high": 15}[args[3]]
		if dbm == 0 {
			return nil, fmt.Errorf("receiver power N low|default|high")
		}
		d.slots[n-1].Power = args[3]
		d.event("receiver_power", map[string]any{"slot": n, "power": args[3], "dbm": dbm})
		return map[string]any{"slot": n, "power": args[3], "dbm": dbm}, nil
	case "config":
		if len(args) >= 3 {
			if _, ok := d.config[args[1]]; !ok {
				return nil, fmt.Errorf("unknown setting")
			}
			d.config[args[1]] = args[2]
		}
		out := map[string]any{"settle_ms": 500, "cooldown_ms": 250}
		for k, v := range d.config {
			out[k] = v
		}
		return out, nil
	case "hello":
		return map[string]any{"role": "router", "fw": "3.0.0-demo", "protocol": 1}, nil
	case "state":
		return d.state(), nil
	case "receivers":
		return d.receivers(), nil
	case "select":
		if len(args) < 2 {
			return nil, fmt.Errorf("select N")
		}
		n, err := parseSlot(args[1])
		if err != nil {
			return nil, err
		}
		d.active = n
		d.event("slot_selected", map[string]any{"slot": n})
	case "pair":
		d.pairing = d.active
		d.event("pairing_window_open", map[string]any{"slot": d.active, "seconds": 120})
	case "cancel":
		d.pairing = 0
		d.event("pairing_window_closed", map[string]any{})
	case "clear":
		n := d.active
		if len(args) >= 2 {
			var err error
			if n, err = parseSlot(args[1]); err != nil {
				return nil, err
			}
		}
		s := &d.slots[n-1]
		s.Kind, s.Peer, s.Receiver, s.Online = "", "", "", false
		d.event("slot_cleared", map[string]any{"slot": n})
	case "label":
		if len(args) < 2 {
			return nil, fmt.Errorf("label N [TEXT]")
		}
		n, err := parseSlot(args[1])
		if err != nil {
			return nil, err
		}
		label := strings.TrimSpace(strings.TrimPrefix(strings.TrimPrefix(command, "label"), " "+args[1]))
		if len(label) > 32 {
			label = label[:32]
		}
		d.slots[n-1].Label = label
		d.event("slot_labelled", map[string]any{"slot": n, "label": label})
		return map[string]any{"slot": n, "label": label}, nil
	case "swap":
		if len(args) < 3 {
			return nil, fmt.Errorf("swap A B")
		}
		a, err := parseSlot(args[1])
		if err != nil {
			return nil, err
		}
		b, err := parseSlot(args[2])
		if err != nil {
			return nil, err
		}
		// Colours stay with the slot numbers; everything else moves.
		sa, sb := d.slots[a-1], d.slots[b-1]
		sa.Color, sb.Color = sb.Color, sa.Color
		d.slots[a-1], d.slots[b-1] = sb, sa
		switch d.active {
		case a:
			d.active = b
		case b:
			d.active = a
		}
		d.event("slots_swapped", map[string]any{"a": a, "b": b, "active_slot": d.active})
	case "color":
		if len(args) < 3 {
			return nil, fmt.Errorf("color N NAME")
		}
		n, err := parseSlot(args[1])
		if err != nil {
			return nil, err
		}
		name := strings.ToLower(args[2])
		known := false
		for _, c := range demoPalette {
			known = known || c == name
		}
		if !known {
			return nil, fmt.Errorf("unknown colour")
		}
		for i, s := range d.slots {
			if i != n-1 && s.Color == name {
				return nil, fmt.Errorf("another slot has that colour")
			}
		}
		d.slots[n-1].Color = name
		d.event("slot_color", map[string]any{"slot": n, "color": name})
	default:
		return nil, fmt.Errorf("unknown command")
	}
	return map[string]any{}, nil
}

func (d *demoTransport) name(i int) string {
	return fmt.Sprintf("HIDRTR_%s_%d", strings.ToUpper(d.slots[i].Color), i+1)
}

func (d *demoTransport) state() map[string]any {
	slots := make([]map[string]any, 6)
	for i, s := range d.slots {
		m := map[string]any{
			"slot": i + 1, "name": d.name(i), "color": s.Color, "label": s.Label,
			"address": fmt.Sprintf("c%d:4e:91:2a:%02x:%02x", i, 16*i+3, 200-i), "paired": s.Kind == "bluetooth",
		}
		if s.Kind == "bluetooth" {
			m["peer"] = s.Peer
		}
		if s.Kind == "receiver" {
			m["receiver"] = true
			m["receiver_mac"] = s.Receiver
			m["receiver_power"] = s.Power
		}
		slots[i] = m
	}
	active := d.slots[d.active-1]
	conn := map[string]any{"up": false}
	if active.Kind == "bluetooth" {
		conn = map[string]any{"up": true, "slot": d.active, "peer": active.Peer, "encrypted": true}
	}
	remaining := 0
	if d.pairing > 0 {
		remaining = 96000
	}
	return map[string]any{
		"fw":    "3.0.0-demo",
		"input": map[string]any{"hotkeys_off_ms": 0, "previous_slot": 1},
		"link": map[string]any{
			"phase": "connected", "active_slot": d.active, "ui_slot": d.active,
			"pairing_slot": d.pairing, "pairing_remaining_ms": remaining,
			"active_receiver": active.Kind == "receiver",
		},
		"conn":  conn,
		"slots": slots,
	}
}

func (d *demoTransport) receivers() map[string]any {
	var list []map[string]any
	for i, s := range d.slots {
		if s.Kind != "receiver" {
			continue
		}
		list = append(list, map[string]any{
			"slot": i + 1, "mac": s.Receiver, "online": s.Online, "rssi": s.RSSI,
			"selected": d.active == i+1, "dozing": d.active != i+1, "usb_mounted": true,
			"temp_c": s.Temp, "tx_dbm": map[string]int{"low": 9, "default": 12, "high": 15}[s.Power],
		})
	}
	return map[string]any{"radio": true, "channel": 1, "slots": list}
}
