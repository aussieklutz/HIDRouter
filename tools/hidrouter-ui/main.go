// hidrouter-ui: a small local web UI for managing the HID Router's slots.
//
// It talks to the router over USB serial (the CH343 console) when the router is
// plugged into this computer, or over Bluetooth through the slot this computer
// is paired with. Run it and a browser tab opens; nothing listens beyond
// 127.0.0.1, and every API call carries a per-run token.
package main

import (
	"crypto/rand"
	"embed"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io/fs"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"time"
)

// version is set by release builds: -ldflags "-X main.version=x.y.z".
var version = "dev"

// defaultListen is fixed so a second launch can find the running backend.
const defaultListen = "127.0.0.1:47812"

//go:embed web
var webFiles embed.FS

// Commands the UI may send. Everything else (factory_reset, inject, ...) stays
// on the developer console.
var allowedCommands = map[string]bool{
	"state": true, "select": true, "next": true, "pair": true, "cancel": true,
	"clear": true, "label": true, "swap": true, "receivers": true, "color": true, "config": true,
}

func main() {
	mode := flag.String("mode", "auto", "link to use: auto (USB first, then Bluetooth), serial or ble")
	port := flag.String("port", "", "serial port of the router (default: find it)")
	bleAddr := flag.String("ble", "", "Bluetooth address of the router slot (default: paired HIDRTR_ slots)")
	listen := flag.String("listen", defaultListen, "address for the local web UI")
	noBrowser := flag.Bool("no-browser", false, "do not open a browser tab")
	demo := flag.Bool("demo", false, "run against a simulated router (no hardware; for trying the UI)")
	showVersion := flag.Bool("version", false, "print the version and exit")
	flag.Parse()
	if *showVersion {
		fmt.Println("hidrouter-ui", version)
		return
	}
	if *demo {
		*mode = "demo"
	}

	if host, _, err := net.SplitHostPort(*listen); err != nil || (host != "127.0.0.1" && host != "localhost") {
		log.Fatal("-listen must be on 127.0.0.1 or localhost")
	}

	// One backend at a time: if the recorded one answers, open its page and
	// stop. A record nothing answers for is stale: remove it and start clean.
	// A demo is separate from the real backend: it neither finds nor replaces it.
	if url, ok := runningInstance(); ok && !*demo {
		log.Printf("already running; opening %s", url)
		if !*noBrowser {
			openBrowser(url)
		}
		return
	}
	if !*demo {
		removeInstance()
	}
	listener, err := net.Listen("tcp", *listen)
	if err != nil {
		// Something else holds the port; the record says where we went instead.
		log.Printf("cannot listen on %s (%v); using a free port", *listen, err)
		if listener, err = net.Listen("tcp", "127.0.0.1:0"); err != nil {
			log.Fatal(err)
		}
	}

	tokenBytes := make([]byte, 16)
	if _, err := rand.Read(tokenBytes); err != nil {
		log.Fatal(err)
	}
	token := hex.EncodeToString(tokenBytes)

	manager := NewManager(*mode, *port, *bleAddr)

	static, _ := fs.Sub(webFiles, "web")
	mux := http.NewServeMux()
	mux.Handle("/", http.FileServer(http.FS(static)))
	api := func(path string, h http.HandlerFunc) {
		mux.HandleFunc(path, func(w http.ResponseWriter, r *http.Request) {
			if r.Header.Get("X-Token") != token && r.URL.Query().Get("t") != token {
				http.Error(w, "forbidden", http.StatusForbidden)
				return
			}
			h(w, r)
		})
	}
	api("/api/status", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, manager.Status())
	})
	api("/api/reconnect", func(w http.ResponseWriter, r *http.Request) {
		manager.Reconnect()
		writeJSON(w, map[string]bool{"ok": true})
	})
	api("/api/cmd", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "POST only", http.StatusMethodNotAllowed)
			return
		}
		var req struct {
			Cmd string `json:"cmd"`
		}
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		command := strings.TrimSpace(req.Cmd)
		verb, rest, _ := strings.Cut(command, " ")
		// "receiver" only for its power level: "receiver issue" hands out a link key.
		allowed := allowedCommands[verb] || (verb == "receiver" && strings.HasPrefix(rest, "power "))
		if !allowed || strings.ContainsAny(command, "\r\n") {
			http.Error(w, "command not allowed", http.StatusBadRequest)
			return
		}
		reply, err := manager.Do(command, 8*time.Second)
		if err != nil {
			writeJSON(w, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		writeJSON(w, reply)
	})
	api("/api/events", func(w http.ResponseWriter, r *http.Request) {
		flusher, ok := w.(http.Flusher)
		if !ok {
			http.Error(w, "streaming unsupported", http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		w.Header().Set("Cache-Control", "no-cache")
		events, stop := manager.Listen()
		defer stop()
		status, _ := json.Marshal(map[string]any{"evt": "link", "status": manager.Status()})
		fmt.Fprintf(w, "data: %s\n\n", status)
		flusher.Flush()
		keepalive := time.NewTicker(15 * time.Second)
		defer keepalive.Stop()
		for {
			select {
			case ev := <-events:
				fmt.Fprintf(w, "data: %s\n\n", ev)
				flusher.Flush()
			case <-keepalive.C:
				fmt.Fprint(w, ": keepalive\n\n")
				flusher.Flush()
			case <-r.Context().Done():
				return
			}
		}
	})

	url := fmt.Sprintf("http://%s/#t=%s", listener.Addr().String(), token)
	log.Printf("HID Router UI at %s", url)
	if *demo {
		// not recorded
	} else if err := saveInstance(listener.Addr().String(), url); err != nil {
		log.Printf("could not record the running instance (%v); a second launch will not find it", err)
	}
	if !*noBrowser {
		openBrowser(url)
	}
	log.Fatal(http.Serve(listener, mux))
}

// instanceFile records the running backend's URL (it carries the token), in
// the user's own config directory.
func instanceFile() (string, error) {
	dir, err := os.UserConfigDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, "hidrouter-ui", "instance.json"), nil
}

type instance struct {
	Addr string `json:"addr"`
	URL  string `json:"url"`
}

func saveInstance(addr, url string) error {
	path, err := instanceFile()
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return err
	}
	data, _ := json.Marshal(instance{Addr: addr, URL: url})
	return os.WriteFile(path, data, 0o600)
}

func removeInstance() {
	if path, err := instanceFile(); err == nil {
		os.Remove(path)
	}
}

// runningInstance returns the recorded backend's page if that backend is
// alive (it answers at its address and accepts its token).
func runningInstance() (string, bool) {
	path, err := instanceFile()
	if err != nil {
		return "", false
	}
	data, err := os.ReadFile(path)
	if err != nil {
		return "", false
	}
	var inst instance
	if json.Unmarshal(data, &inst) != nil || inst.Addr == "" {
		return "", false
	}
	_, token, ok := strings.Cut(inst.URL, "#t=")
	if !ok {
		return "", false
	}
	req, _ := http.NewRequest(http.MethodGet, "http://"+inst.Addr+"/api/status", nil)
	req.Header.Set("X-Token", token)
	client := http.Client{Timeout: 2 * time.Second}
	res, err := client.Do(req)
	if err != nil {
		return "", false
	}
	res.Body.Close()
	return inst.URL, res.StatusCode == http.StatusOK
}

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(v)
}

func openBrowser(url string) {
	var cmd *exec.Cmd
	switch runtime.GOOS {
	case "windows":
		cmd = exec.Command("rundll32", "url.dll,FileProtocolHandler", url)
	case "darwin":
		cmd = exec.Command("open", url)
	default:
		cmd = exec.Command("xdg-open", url)
	}
	if err := cmd.Start(); err != nil {
		log.Printf("open %s in a browser (%v)", url, err)
	}
}
