package main

import (
	"bytes"
	"sync"
)

// consoleSize bounds what the tray's console window can show.
const consoleSize = 256 << 10

// Console keeps the newest output for the tray's console window, which can be
// opened long after it was written.
type Console struct {
	mu     sync.Mutex
	text   []byte
	start  int64  // offset of text[0] in everything written
	notify func() // called after each write
}

func (c *Console) Write(p []byte) (int, error) {
	c.mu.Lock()
	c.text = append(c.text, p...)
	if over := len(c.text) - consoleSize; over > 0 {
		// Drop whole lines.
		if end := bytes.IndexByte(c.text[over:], '\n'); end >= 0 {
			over += end + 1
		}
		c.text = append(c.text[:0], c.text[over:]...)
		c.start += int64(over)
	}
	notify := c.notify
	c.mu.Unlock()
	if notify != nil {
		notify()
	}
	return len(p), nil
}

// OnWrite calls f after each write.
func (c *Console) OnWrite(f func()) {
	c.mu.Lock()
	c.notify = f
	c.mu.Unlock()
}

// Since returns the text from offset on and the offset after it. All is true
// when that is everything kept: what the reader has is to be replaced.
func (c *Console) Since(offset int64) (text string, next int64, all bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	next = c.start + int64(len(c.text))
	if offset <= c.start || offset > next {
		return string(c.text), next, true
	}
	return string(c.text[offset-c.start:]), next, false
}
