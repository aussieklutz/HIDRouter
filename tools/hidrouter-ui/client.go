package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// Transport carries the router's console line protocol (docs/serial-protocol.md):
// "[id] command args" lines out, "@{json}" lines back. Serial and Bluetooth both
// implement it.
type Transport interface {
	io.ReadWriteCloser
	// Describe names the link for the UI, e.g. "USB serial COM11".
	Describe() string
}

// Reply is a command response from the router.
type Reply struct {
	ID     uint32          `json:"id"`
	OK     bool            `json:"ok"`
	Result json.RawMessage `json:"result,omitempty"`
	Error  string          `json:"error,omitempty"`
}

var ErrClosed = errors.New("link closed")

// Client matches replies to requests by id and fans events out to listeners.
type Client struct {
	t       Transport
	nextID  atomic.Uint32
	writeMu sync.Mutex

	mu      sync.Mutex
	pending map[uint32]chan Reply
	subs    map[chan json.RawMessage]struct{}
	closed  bool
	done    chan struct{}
}

func NewClient(t Transport) *Client {
	c := &Client{
		t:       t,
		pending: map[uint32]chan Reply{},
		subs:    map[chan json.RawMessage]struct{}{},
		done:    make(chan struct{}),
	}
	c.nextID.Store(uint32(time.Now().UnixMilli()%100000) * 10)
	go c.readLoop()
	return c
}

func (c *Client) Describe() string { return c.t.Describe() }

// Done is closed when the transport fails or is closed.
func (c *Client) Done() <-chan struct{} { return c.done }

func (c *Client) readLoop() {
	scanner := bufio.NewScanner(c.t)
	scanner.Buffer(make([]byte, 64*1024), 64*1024)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if !strings.HasPrefix(line, "@") {
			continue // log output
		}
		payload := []byte(line[1:])
		var probe struct {
			ID  *uint32 `json:"id"`
			Evt string  `json:"evt"`
		}
		if json.Unmarshal(payload, &probe) != nil {
			continue
		}
		if probe.ID != nil {
			var r Reply
			if json.Unmarshal(payload, &r) != nil {
				continue
			}
			c.mu.Lock()
			ch := c.pending[r.ID]
			delete(c.pending, r.ID)
			c.mu.Unlock()
			if ch != nil {
				ch <- r
			}
			continue
		}
		if probe.Evt != "" {
			c.mu.Lock()
			for sub := range c.subs {
				select {
				case sub <- json.RawMessage(append([]byte(nil), payload...)):
				default: // a slow listener misses events rather than stalling the link
				}
			}
			c.mu.Unlock()
		}
	}
	c.Close()
}

// Do sends one command and waits for its reply.
func (c *Client) Do(command string, timeout time.Duration) (Reply, error) {
	id := c.nextID.Add(1)
	ch := make(chan Reply, 1)
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return Reply{}, ErrClosed
	}
	c.pending[id] = ch
	c.mu.Unlock()

	c.writeMu.Lock()
	_, err := fmt.Fprintf(c.t, "%d %s\n", id, command)
	c.writeMu.Unlock()
	if err != nil {
		c.forget(id)
		c.Close()
		return Reply{}, err
	}
	select {
	case r := <-ch:
		return r, nil
	case <-time.After(timeout):
		c.forget(id)
		return Reply{}, fmt.Errorf("no reply to %q within %s", command, timeout)
	case <-c.done:
		return Reply{}, ErrClosed
	}
}

func (c *Client) forget(id uint32) {
	c.mu.Lock()
	delete(c.pending, id)
	c.mu.Unlock()
}

// Subscribe returns a channel of router events; call the returned func to stop.
func (c *Client) Subscribe() (<-chan json.RawMessage, func()) {
	ch := make(chan json.RawMessage, 64)
	c.mu.Lock()
	c.subs[ch] = struct{}{}
	c.mu.Unlock()
	return ch, func() {
		c.mu.Lock()
		delete(c.subs, ch)
		c.mu.Unlock()
	}
}

func (c *Client) Close() {
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return
	}
	c.closed = true
	close(c.done)
	c.mu.Unlock()
	c.t.Close()
}

// Hello checks that the far end is a router and returns its hello reply.
func (c *Client) Hello(timeout time.Duration) (map[string]any, error) {
	r, err := c.Do("hello", timeout)
	if err != nil {
		return nil, err
	}
	if !r.OK {
		return nil, fmt.Errorf("hello: %s", r.Error)
	}
	var hello map[string]any
	if err := json.Unmarshal(r.Result, &hello); err != nil {
		return nil, err
	}
	if hello["role"] != "router" {
		return nil, fmt.Errorf("not a router (role %v)", hello["role"])
	}
	return hello, nil
}
