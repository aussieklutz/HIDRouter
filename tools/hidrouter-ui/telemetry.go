package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

// The recorder keeps a small log of the router's health on this computer:
// counters every sampleEvery, slow deliveries, and the events in loggedEvents.
// Entries wait in memory and reach the disk every flushEvery.
// It must never hold anything typed: events are logged by name, with only the
// fields listed, so a new firmware event cannot slip something in.
const (
	sampleEvery = 30 * time.Second
	flushEvery  = time.Minute // spare the disk
	keepDays    = 14
	keepBytes   = 50 << 20
	maxPending  = 4 << 20
)

var loggedEvents = map[string][]string{
	"boot":               {"fw", "active_slot", "radio_ok", "reset_reason"},
	"usb_attached":       {"source", "iface", "vid", "pid", "keyboard", "mouse", "consumer", "boot"},
	"usb_detached":       {"source"},
	"usb_error":          {"source"},
	"key_repeat":         {"source", "gap_ms"},
	"key_long_hold":      {"source", "ms"},
	"key_long_hold_end":  {"source", "ms"},
	"key_held_at_unplug": {"source", "keys", "ms", "quiet_ms"},
	"slot_selected":      {"slot", "receiver"},
	"receiver_online":    {"slot"},
	"receiver_offline":   {"slot"},
	"receiver_power":     {"slot", "power", "dbm"},
	"connected":          {"slot", "interval_us"},
	"disconnected":       {"slot", "reason", "hci", "drop"},
	"conn_params":        {"status", "interval_us", "latency", "timeout_ms"},
	"ble_reset":          {"reason"},
}

type routerLink interface {
	Status() LinkStatus
	Do(command string, timeout time.Duration) (Reply, error)
	Listen() (<-chan json.RawMessage, func())
}

type Recorder struct {
	link     routerLink
	dir      string
	settings string
	now      func() time.Time

	mu        sync.Mutex
	enabled   bool
	lastErr   string
	pending   []byte
	path      string // this launch's file for day
	day       string
	lastSeq   int64 // newest event logged since the router's boot
	seen      bool  // lastSeq is valid
	stalls    int64 // stall count at the last sample
	supported bool  // the firmware knows `telemetry`
}

func validLogMode(mode string) bool { return mode == "on" || mode == "off" || mode == "once" }

type RecorderStatus struct {
	Enabled   bool   `json:"enabled"`
	Supported bool   `json:"supported"`
	Dir       string `json:"dir"`
	Bytes     int64  `json:"bytes"`
	Error     string `json:"error,omitempty"`
	Autostart *bool  `json:"autostart,omitempty"` // absent where it is not offered
}

// NewRecorder logs under dir; settings is the file remembering whether it is on.
func NewRecorder(link routerLink, dir, settings string) *Recorder {
	r := &Recorder{link: link, dir: dir, settings: settings, now: time.Now, supported: true}
	var saved struct {
		Telemetry bool `json:"telemetry"`
	}
	if data, err := os.ReadFile(settings); err == nil && json.Unmarshal(data, &saved) == nil {
		r.enabled = saved.Telemetry
	}
	return r
}

// SetLog applies "on" or "off", remembered for later launches, or "once": on
// until this program ends.
func (r *Recorder) SetLog(mode string) error {
	if !validLogMode(mode) {
		return fmt.Errorf("log must be on, off or once, not %q", mode)
	}
	on := mode != "off"
	if mode != "once" {
		data, _ := json.Marshal(map[string]bool{"telemetry": on})
		if err := os.MkdirAll(filepath.Dir(r.settings), 0o700); err != nil {
			return err
		}
		if err := os.WriteFile(r.settings, data, 0o600); err != nil {
			return err
		}
	}
	r.mu.Lock()
	if !on {
		r.flush()
		r.pending = nil
	}
	r.enabled = on
	r.lastErr = ""
	r.mu.Unlock()
	if on {
		go r.catchUp()
		go r.sample()
	}
	return nil
}

func (r *Recorder) Status() RecorderStatus {
	r.mu.Lock()
	defer r.mu.Unlock()
	s := RecorderStatus{Enabled: r.enabled, Supported: r.supported, Dir: r.dir, Error: r.lastErr}
	for _, f := range r.files() {
		s.Bytes += f.size
	}
	return s
}

// Run follows the link until the program ends.
func (r *Recorder) Run() {
	events, stop := r.link.Listen()
	defer stop()
	if r.link.Status().Connected { // the link may be up before we listened
		go r.catchUp()
	}
	tick := time.NewTicker(sampleEvery)
	defer tick.Stop()
	flush := time.NewTicker(flushEvery)
	defer flush.Stop()
	for {
		select {
		case ev := <-events:
			r.onEvent(ev)
		case <-tick.C:
			r.sample()
		case <-flush.C:
			r.Flush()
		}
	}
}

func (r *Recorder) onEvent(raw json.RawMessage) {
	var head struct {
		Evt    string     `json:"evt"`
		Status LinkStatus `json:"status"`
	}
	if json.Unmarshal(raw, &head) != nil {
		return
	}
	if head.Evt == "link" {
		r.write("link", map[string]any{"connected": head.Status.Connected, "transport": head.Status.Transport, "fw": head.Status.Firmware})
		if head.Status.Connected {
			r.mu.Lock()
			r.supported = true
			r.mu.Unlock()
			go r.catchUp()
		}
		return
	}
	r.logEvent(raw)
}

// logEvent keeps the listed fields of a listed event, once.
func (r *Recorder) logEvent(raw json.RawMessage) {
	var ev map[string]any
	if json.Unmarshal(raw, &ev) != nil {
		return
	}
	name, _ := ev["evt"].(string)
	seq, _ := ev["seq"].(float64)
	r.mu.Lock()
	if name == "boot" {
		r.seen = false
		r.stalls = 0
	}
	if r.seen && int64(seq) <= r.lastSeq {
		r.mu.Unlock()
		return
	}
	r.lastSeq, r.seen = int64(seq), true
	r.mu.Unlock()
	fields, ok := loggedEvents[name]
	if !ok {
		return
	}
	out := map[string]any{"evt": name, "t": ev["t"]}
	for _, f := range fields {
		if v, ok := ev[f]; ok {
			out[f] = v
		}
	}
	r.write("event", out)
}

// catchUp logs what the router remembers from before this link came up.
func (r *Recorder) catchUp() {
	if !r.on() {
		return
	}
	reply, err := r.link.Do("events", 4*time.Second)
	if err != nil || !reply.OK {
		return
	}
	var ring struct {
		Next   int64             `json:"next"`
		Events []json.RawMessage `json:"events"`
	}
	if json.Unmarshal(reply.Result, &ring) != nil {
		return
	}
	r.mu.Lock()
	if ring.Next <= r.lastSeq { // it restarted while we were away
		r.seen = false
		r.stalls = 0
	}
	r.mu.Unlock()
	for _, ev := range ring.Events {
		r.logEvent(ev)
	}
}

func (r *Recorder) on() bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.enabled
}

// sample logs the router's counters. Not over Bluetooth: there the reply would
// compete with the active slot's own input.
func (r *Recorder) sample() {
	r.mu.Lock()
	skip := !r.enabled || !r.supported
	since := r.stalls
	r.mu.Unlock()
	if status := r.link.Status(); skip || !status.Connected || status.Transport == "ble" {
		return
	}
	data, err := r.fetch(since)
	if err != nil {
		return
	}
	r.write("sample", data)
}

func (r *Recorder) fetch(since int64) (json.RawMessage, error) {
	reply, err := r.link.Do(fmt.Sprintf("telemetry %d", since), 4*time.Second)
	if err != nil {
		return nil, err
	}
	if !reply.OK {
		r.mu.Lock()
		r.supported = !strings.Contains(reply.Error, "unknown command")
		r.mu.Unlock()
		return nil, errors.New(reply.Error)
	}
	var counts struct {
		Hub struct {
			Stalls int64 `json:"stalls"`
		} `json:"hub"`
	}
	if json.Unmarshal(reply.Result, &counts) == nil {
		r.mu.Lock()
		r.stalls = counts.Hub.Stalls
		r.mu.Unlock()
	}
	return reply.Result, nil
}

// Mark records that something just went wrong, with everything useful the
// router can say about it. note is the user's own words.
func (r *Recorder) Mark(note string) error {
	if len(note) > 500 {
		note = note[:500]
	}
	out := map[string]any{"note": note}
	r.catchUp()
	for _, command := range []string{"telemetry", "stalls", "usb", "stats"} {
		reply, err := r.link.Do(command, 4*time.Second)
		if err == nil && reply.OK {
			out[command] = reply.Result
		}
	}
	if err := r.write("mark", out); err != nil {
		return err
	}
	return r.Flush() // now, not in a minute: this is what it is all for
}

// write queues one JSON line for the next flush.
func (r *Recorder) write(kind string, data any) error {
	r.mu.Lock()
	defer r.mu.Unlock()
	if !r.enabled {
		return errors.New("recording is off")
	}
	now := r.now()
	line, err := json.Marshal(map[string]any{"at": now.Format("2006-01-02T15:04:05.000Z07:00"), "kind": kind, "data": data})
	if err != nil {
		return err
	}
	if r.day != "" && r.day != now.Format("2006-01-02") {
		r.flush() // yesterday's entries belong in yesterday's file
	}
	if len(r.pending) > maxPending {
		r.pending = nil // the disk has been failing for a long time
	}
	r.pending = append(append(r.pending, line...), '\n')
	return nil
}

// Flush writes what is queued. The file is open only meanwhile.
func (r *Recorder) Flush() error {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.flush()
}

func (r *Recorder) flush() error {
	if len(r.pending) == 0 {
		return nil
	}
	err := r.append(r.pending)
	if err != nil {
		if r.lastErr == "" {
			log.Printf("telemetry: %v", err)
		}
		r.lastErr = err.Error()
		return err // kept for the next try
	}
	r.pending = r.pending[:0]
	r.lastErr = ""
	return nil
}

func (r *Recorder) append(data []byte) error {
	now := r.now()
	if day := now.Format("2006-01-02"); r.path == "" || (r.day != day && !r.dayOpen(data, day)) {
		// A new file for each launch and each day.
		if err := os.MkdirAll(r.dir, 0o700); err != nil {
			return err
		}
		r.prune(now)
		r.path, r.day = filepath.Join(r.dir, "router-"+now.Format("2006-01-02_150405")+".jsonl"), day
	}
	f, err := os.OpenFile(r.path, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o600)
	if err != nil {
		return err
	}
	_, err = f.Write(data)
	return errors.Join(err, f.Close())
}

// dayOpen reports whether data, though flushed after midnight, was all queued
// before it.
func (r *Recorder) dayOpen(data []byte, day string) bool {
	return !strings.Contains(string(data), `{"at":"`+day)
}

type logFile struct {
	path string
	name string // "2026-12-31_142530"
	size int64
}

// files lists the logs, oldest first.
func (r *Recorder) files() []logFile {
	paths, _ := filepath.Glob(filepath.Join(r.dir, "router-*.jsonl"))
	sort.Strings(paths)
	var out []logFile
	for _, p := range paths {
		if info, err := os.Stat(p); err == nil {
			name := strings.TrimSuffix(strings.TrimPrefix(filepath.Base(p), "router-"), ".jsonl")
			out = append(out, logFile{p, name, info.Size()})
		}
	}
	return out
}

func (r *Recorder) prune(now time.Time) {
	oldest := now.AddDate(0, 0, -keepDays).Format("2006-01-02")
	files := r.files()
	var total int64
	for _, f := range files {
		total += f.size
	}
	for _, f := range files {
		if f.name >= oldest && total <= keepBytes {
			break
		}
		if os.Remove(f.path) == nil {
			total -= f.size
		}
	}
}

// summarize prints what the logs hold, newest last.
func (r *Recorder) summarize(out *bufio.Writer) {
	defer out.Flush()
	files := r.files()
	if len(files) == 0 {
		fmt.Fprintln(out, "no logs in", r.dir)
		return
	}
	for _, f := range files {
		counts := map[string]int{}
		data, err := os.Open(f.path)
		if err != nil {
			continue
		}
		lines := bufio.NewScanner(data)
		lines.Buffer(make([]byte, 256*1024), 256*1024)
		for lines.Scan() {
			var rec struct {
				Kind string `json:"kind"`
				Data struct {
					Evt string `json:"evt"`
					Hub struct {
						New []struct {
							Us int64 `json:"us"`
						} `json:"new_stalls"`
					} `json:"hub"`
				} `json:"data"`
			}
			if json.Unmarshal(lines.Bytes(), &rec) != nil {
				continue
			}
			switch rec.Kind {
			case "event":
				counts[rec.Data.Evt]++
			case "sample":
				counts["samples"]++
				counts["stalls"] += len(rec.Data.Hub.New)
			default:
				counts[rec.Kind]++
			}
		}
		data.Close()
		names := make([]string, 0, len(counts))
		for name := range counts {
			names = append(names, name)
		}
		sort.Strings(names)
		fmt.Fprintf(out, "%s", f.name)
		for _, name := range names {
			fmt.Fprintf(out, "  %s %d", name, counts[name])
		}
		fmt.Fprintln(out)
	}
}
