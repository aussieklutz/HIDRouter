package main

import (
	"fmt"
	"strings"
	"time"

	"go.bug.st/serial"
	"go.bug.st/serial/enumerator"
)

// USB-UART bridges used on router boards (tools/hidrouter/discover.py).
var bridgeVIDs = map[string]bool{"1A86": true, "10C4": true, "0403": true}

type serialTransport struct {
	serial.Port
	name string
}

func (s *serialTransport) Describe() string { return "USB serial " + s.name }

func openSerial(name string) (*serialTransport, error) {
	// DTR and RTS stay inactive: toggling them resets the ESP32-S3.
	mode := &serial.Mode{
		BaudRate:          921600,
		InitialStatusBits: &serial.ModemOutputBits{DTR: false, RTS: false},
	}
	port, err := serial.Open(name, mode)
	if err != nil {
		return nil, err
	}
	return &serialTransport{Port: port, name: name}, nil
}

// serialCandidates lists ports behind a USB-UART bridge, most likely first.
func serialCandidates() []string {
	ports, err := enumerator.GetDetailedPortsList()
	if err != nil {
		return nil
	}
	var out []string
	for _, p := range ports {
		if p.IsUSB && bridgeVIDs[strings.ToUpper(p.VID)] {
			out = append(out, p.Name)
		}
	}
	return out
}

// connectSerial opens the given port, or finds the router among the bridges.
func connectSerial(port string) (*Client, error) {
	candidates := []string{port}
	if port == "" {
		candidates = serialCandidates()
	}
	var lastErr error = fmt.Errorf("no USB serial router found")
	for _, name := range candidates {
		t, err := openSerial(name)
		if err != nil {
			lastErr = fmt.Errorf("%s: %w", name, err)
			continue
		}
		c := NewClient(t)
		if _, err := c.Hello(1500 * time.Millisecond); err != nil {
			c.Close()
			lastErr = fmt.Errorf("%s: %w", name, err)
			continue
		}
		return c, nil
	}
	return nil, lastErr
}
