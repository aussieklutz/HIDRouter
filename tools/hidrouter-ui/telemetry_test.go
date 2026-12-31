package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

type fakeLink struct {
	transport string
	replies   map[string]string
	asked     []string
}

func (f *fakeLink) Status() LinkStatus { return LinkStatus{Connected: true, Transport: f.transport} }
func (f *fakeLink) Listen() (<-chan json.RawMessage, func()) {
	return make(chan json.RawMessage), func() {}
}
func (f *fakeLink) Do(command string, _ time.Duration) (Reply, error) {
	f.asked = append(f.asked, command)
	verb, _, _ := strings.Cut(command, " ")
	if r, ok := f.replies[verb]; ok {
		return Reply{OK: true, Result: json.RawMessage(r)}, nil
	}
	return Reply{Error: "unknown command; try help"}, nil
}

func newTestRecorder(t *testing.T, link *fakeLink) *Recorder {
	t.Helper()
	dir := t.TempDir()
	r := NewRecorder(link, filepath.Join(dir, "log"), filepath.Join(dir, "settings.json"))
	r.now = func() time.Time { return time.Date(2026, 12, 31, 12, 0, 0, 0, time.UTC) }
	r.enabled = true
	return r
}

func logged(t *testing.T, r *Recorder) string {
	t.Helper()
	if err := r.Flush(); err != nil {
		t.Fatal(err)
	}
	var all strings.Builder
	for _, f := range r.files() {
		data, err := os.ReadFile(f.path)
		if err != nil {
			t.Fatal(err)
		}
		all.Write(data)
	}
	return all.String()
}

func TestOnlyListedEventsAndFieldsAreLogged(t *testing.T) {
	r := newTestRecorder(t, &fakeLink{transport: "serial"})
	r.onEvent(json.RawMessage(`{"evt":"key_repeat","seq":5,"t":100,"source":2,"gap_ms":18,"key":"SECRET"}`))
	r.onEvent(json.RawMessage(`{"evt":"passkey_display","seq":6,"t":101,"passkey":"SECRET"}`))
	r.onEvent(json.RawMessage(`{"evt":"connected","seq":7,"t":102,"slot":3,"peer":"SECRET"}`))
	got := logged(t, r)
	if strings.Contains(got, "SECRET") {
		t.Fatalf("leaked: %s", got)
	}
	if !strings.Contains(got, `"gap_ms":18`) || strings.Count(got, "\n") != 2 {
		t.Fatalf("got %s", got)
	}
}

func TestEventsAreLoggedOnceAcrossReconnectAndRestart(t *testing.T) {
	link := &fakeLink{transport: "serial", replies: map[string]string{
		"events": `{"next":8,"events":[{"evt":"usb_error","seq":6,"t":1,"source":1},{"evt":"usb_error","seq":7,"t":2,"source":2}]}`,
	}}
	r := newTestRecorder(t, link)
	r.onEvent(json.RawMessage(`{"evt":"usb_error","seq":6,"t":1,"source":1}`))
	r.catchUp()
	r.catchUp()
	if n := strings.Count(logged(t, r), "usb_error"); n != 2 {
		t.Fatalf("%d events", n)
	}
	// The router restarted: its numbering began again.
	link.replies["events"] = `{"next":3,"events":[{"evt":"usb_error","seq":2,"t":9,"source":3}]}`
	r.catchUp()
	if n := strings.Count(logged(t, r), "usb_error"); n != 3 {
		t.Fatalf("%d events after a restart", n)
	}
}

func TestSampleAsksOnlyForNewStallsAndNotOverBluetooth(t *testing.T) {
	link := &fakeLink{transport: "serial", replies: map[string]string{"telemetry": `{"hub":{"stalls":4,"new_stalls":[]}}`}}
	r := newTestRecorder(t, link)
	r.sample()
	r.sample()
	if fmt.Sprint(link.asked) != "[telemetry 0 telemetry 4]" {
		t.Fatalf("asked %v", link.asked)
	}
	link.transport = "ble"
	r.sample()
	if len(link.asked) != 2 {
		t.Fatal("sampled over Bluetooth")
	}
}

func TestOldFirmwareIsAskedOnce(t *testing.T) {
	link := &fakeLink{transport: "serial"}
	r := newTestRecorder(t, link)
	r.sample()
	r.sample()
	if len(link.asked) != 1 || r.Status().Supported {
		t.Fatalf("asked %v", link.asked)
	}
}

func TestOffWritesNothing(t *testing.T) {
	r := newTestRecorder(t, &fakeLink{transport: "serial", replies: map[string]string{"telemetry": `{}`}})
	r.enabled = false
	r.sample()
	r.onEvent(json.RawMessage(`{"evt":"usb_error","seq":1,"t":1,"source":1}`))
	if err := r.Mark("x"); err == nil {
		t.Fatal("a mark must say it was not saved")
	}
	r.Flush()
	if len(r.files()) != 0 {
		t.Fatal("wrote a file")
	}
}

func TestOffUntilAskedForAndRemembered(t *testing.T) {
	link := &fakeLink{transport: "serial"}
	dir := t.TempDir()
	settings := filepath.Join(dir, "conf", "settings.json")
	r := NewRecorder(link, filepath.Join(dir, "log"), settings)
	if r.on() {
		t.Fatal("on at first launch")
	}
	if err := r.SetLog("once"); err != nil || !r.on() {
		t.Fatal("once did not turn it on", err)
	}
	if NewRecorder(link, r.dir, settings).on() {
		t.Fatal("once was remembered")
	}
	if r.SetLog("maybe") == nil {
		t.Fatal("accepted nonsense")
	}
	for _, mode := range []string{"on", "off"} {
		if err := r.SetLog(mode); err != nil {
			t.Fatal(err)
		}
		if NewRecorder(link, r.dir, settings).on() != (mode == "on") {
			t.Fatalf("%s was not remembered", mode)
		}
	}
}

func TestDiskIsTouchedOnlyByAFlushOrAMark(t *testing.T) {
	r := newTestRecorder(t, &fakeLink{transport: "serial"})
	for i := 1; i <= 50; i++ {
		r.onEvent(json.RawMessage(fmt.Sprintf(`{"evt":"usb_error","seq":%d,"t":1,"source":1}`, i)))
	}
	if len(r.files()) != 0 {
		t.Fatal("wrote before a flush")
	}
	if err := r.Mark("stutter"); err != nil {
		t.Fatal(err)
	}
	if len(r.files()) != 1 || len(r.pending) != 0 {
		t.Fatal("a mark must be saved at once")
	}
	if n := strings.Count(logged(t, r), "\n"); n != 51 {
		t.Fatalf("%d lines", n)
	}
}

func TestEachLaunchAndEachDayGetsItsOwnFile(t *testing.T) {
	link := &fakeLink{transport: "serial"}
	r := newTestRecorder(t, link)
	at := time.Date(2026, 12, 31, 23, 59, 30, 0, time.UTC)
	r.now = func() time.Time { return at }
	r.write("link", 1)
	r.Flush()
	r.write("link", 2)
	at = at.Add(time.Minute) // past midnight before the next flush
	r.write("link", 3)
	r.Flush()
	again := NewRecorder(link, r.dir, r.settings)
	again.enabled = true
	at = at.Add(time.Hour)
	again.now = r.now
	again.write("link", 4)
	again.Flush()
	var got []string
	for _, f := range r.files() {
		data, _ := os.ReadFile(f.path)
		got = append(got, fmt.Sprintf("%s:%d", f.name, strings.Count(string(data), "\n")))
	}
	if want := "[2026-12-31_235930:2 2027-01-01_000030:1 2027-01-01_010030:1]"; fmt.Sprint(got) != want {
		t.Fatalf("got %v, want %s", got, want)
	}
}

func TestOldLogsArePruned(t *testing.T) {
	r := newTestRecorder(t, &fakeLink{transport: "serial"})
	os.MkdirAll(r.dir, 0o700)
	for _, name := range []string{"2026-12-16_090000", "2026-12-17_090000"} {
		os.WriteFile(filepath.Join(r.dir, "router-"+name+".jsonl"), []byte("{}\n"), 0o600)
	}
	r.write("link", nil)
	r.Flush()
	var names []string
	for _, f := range r.files() {
		names = append(names, f.name)
	}
	if fmt.Sprint(names) != "[2026-12-17_090000 2026-12-31_120000]" {
		t.Fatalf("kept %v", names)
	}
}
