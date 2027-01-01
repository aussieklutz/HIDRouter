package main

import (
	"fmt"
	"strings"
	"testing"
)

func TestConsoleSince(t *testing.T) {
	c := &Console{}
	writes := 0
	c.OnWrite(func() { writes++ })
	fmt.Fprintln(c, "one")
	text, next, all := c.Since(0)
	if text != "one\n" || !all {
		t.Fatalf("first read: %q all=%v", text, all)
	}
	fmt.Fprintln(c, "two")
	text, next, all = c.Since(next)
	if text != "two\n" || all {
		t.Fatalf("second read: %q all=%v", text, all)
	}
	if text, _, all = c.Since(next); text != "" || all {
		t.Fatalf("nothing new: %q all=%v", text, all)
	}
	if writes != 2 {
		t.Fatalf("notified %d times", writes)
	}
}

func TestConsoleKeepsNewestWholeLines(t *testing.T) {
	c := &Console{}
	_, early, _ := c.Since(0)
	for i := 0; i < 20000; i++ {
		fmt.Fprintf(c, "line %d of the output\n", i)
	}
	text, _, all := c.Since(early + 5) // long gone
	if !all || len(text) > consoleSize {
		t.Fatalf("all=%v, %d bytes", all, len(text))
	}
	if !strings.HasPrefix(text, "line ") || !strings.HasSuffix(text, "line 19999 of the output\n") {
		t.Fatalf("starts %q, ends %q", text[:20], text[len(text)-30:])
	}
}
