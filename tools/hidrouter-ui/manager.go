package main

import (
	"encoding/json"
	"errors"
	"log"
	"sync"
	"time"
)

// Manager keeps one link to the router up: USB serial when the router is
// plugged into this computer, otherwise Bluetooth through the slot this
// computer is paired with. It reconnects when the link drops.
type Manager struct {
	port    string // explicit serial port, or ""
	bleAddr string // explicit Bluetooth address, or ""
	mode    string // "auto", "serial" or "ble"

	mu        sync.Mutex
	client    *Client
	status    LinkStatus
	listeners map[chan json.RawMessage]struct{}
	kick      chan struct{}
	released  time.Time // leave the link alone until then
}

type LinkStatus struct {
	Connected bool   `json:"connected"`
	Transport string `json:"transport"`       // "serial" or "ble"
	Detail    string `json:"detail"`          // e.g. "USB serial COM11"
	Error     string `json:"error,omitempty"` // last connection failure
	Firmware  string `json:"firmware,omitempty"`
}

func NewManager(mode, port, bleAddr string) *Manager {
	m := &Manager{
		mode:      mode,
		port:      port,
		bleAddr:   bleAddr,
		listeners: map[chan json.RawMessage]struct{}{},
		kick:      make(chan struct{}, 1),
	}
	go m.run()
	return m
}

func (m *Manager) Status() LinkStatus {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.status
}

// Release lets go of the router for a while, so another program (flashing) can
// use its serial port. Reconnect ends it early.
func (m *Manager) Release(d time.Duration) {
	m.mu.Lock()
	m.released = time.Now().Add(d)
	c := m.client
	m.mu.Unlock()
	if c != nil {
		c.Close()
	}
}

func (m *Manager) releasedFor() time.Duration {
	m.mu.Lock()
	defer m.mu.Unlock()
	return time.Until(m.released)
}

// Reconnect drops the current link and searches again.
func (m *Manager) Reconnect() {
	m.mu.Lock()
	m.released = time.Time{}
	c := m.client
	m.mu.Unlock()
	if c != nil {
		c.Close()
	}
	select {
	case m.kick <- struct{}{}:
	default:
	}
}

var errNoLink = errors.New("not connected to the router")

func (m *Manager) Do(command string, timeout time.Duration) (Reply, error) {
	m.mu.Lock()
	c := m.client
	m.mu.Unlock()
	if c == nil {
		return Reply{}, errNoLink
	}
	return c.Do(command, timeout)
}

// Listen receives router events plus {"evt":"link"} when the link changes.
func (m *Manager) Listen() (<-chan json.RawMessage, func()) {
	ch := make(chan json.RawMessage, 64)
	m.mu.Lock()
	m.listeners[ch] = struct{}{}
	m.mu.Unlock()
	return ch, func() {
		m.mu.Lock()
		delete(m.listeners, ch)
		m.mu.Unlock()
	}
}

func (m *Manager) broadcast(msg json.RawMessage) {
	m.mu.Lock()
	defer m.mu.Unlock()
	for ch := range m.listeners {
		select {
		case ch <- msg:
		default:
		}
	}
}

func (m *Manager) setStatus(s LinkStatus) {
	m.mu.Lock()
	m.status = s
	m.mu.Unlock()
	payload, _ := json.Marshal(map[string]any{"evt": "link", "status": s})
	m.broadcast(payload)
}

func (m *Manager) connect() (*Client, string, error) {
	if m.mode == "demo" {
		return NewClient(newDemoTransport()), "demo", nil
	}
	var serialErr, bleErr error
	if m.mode != "ble" {
		c, err := connectSerial(m.port)
		if err == nil {
			return c, "serial", nil
		}
		serialErr = err
		if m.mode == "serial" {
			return nil, "", err
		}
	}
	c, err := connectBLE(m.bleAddr)
	if err == nil {
		return c, "ble", nil
	}
	bleErr = err
	if serialErr != nil {
		return nil, "", errors.New("USB: " + serialErr.Error() + "; Bluetooth: " + bleErr.Error())
	}
	return nil, "", bleErr
}

func (m *Manager) run() {
	for {
		if wait := m.releasedFor(); wait > 0 {
			m.setStatus(LinkStatus{Error: "released for another program; Reconnect takes it back"})
			select {
			case <-time.After(wait):
			case <-m.kick:
			}
			continue
		}
		c, kind, err := m.connect()
		if err != nil {
			m.setStatus(LinkStatus{Error: err.Error()})
			select {
			case <-time.After(3 * time.Second):
			case <-m.kick:
			}
			continue
		}
		hello, _ := c.Hello(2 * time.Second)
		fw, _ := hello["fw"].(string)
		m.mu.Lock()
		m.client = c
		release := time.Until(m.released) > 0 // asked for while connecting
		m.mu.Unlock()
		if release {
			c.Close()
		}
		events, stop := c.Subscribe() // before anyone hears of the link, or its first events are lost
		m.setStatus(LinkStatus{Connected: true, Transport: kind, Detail: c.Describe(), Firmware: fw})
		log.Printf("connected: %s", c.Describe())

		ping := time.NewTicker(5 * time.Second)
	link:
		for {
			select {
			case ev := <-events:
				m.broadcast(ev)
			case <-ping.C:
				// Writes alone do not notice a Bluetooth link that went away.
				if _, err := c.Do("hello", 4*time.Second); err != nil {
					c.Close()
				}
			case <-c.Done():
				break link
			}
		}
		ping.Stop()
		stop()
		m.mu.Lock()
		m.client = nil
		m.mu.Unlock()
		log.Printf("link lost: %s", c.Describe())
		m.setStatus(LinkStatus{Error: "link lost: " + c.Describe()})
		select {
		case <-time.After(time.Second):
		case <-m.kick:
		}
	}
}
