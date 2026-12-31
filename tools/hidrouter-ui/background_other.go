//go:build !windows

package main

import (
	"errors"
	"os/exec"
	"runtime"
)

// Elsewhere, run "hidrouter-ui -background" from the desktop's own autostart.
const autostartOffered = false

func autostart() bool { return false }

func setAutostart(bool) error { return errors.New("not offered on this system") }

func hideConsole() {}

func openFolder(dir string) error {
	if runtime.GOOS == "darwin" {
		return exec.Command("open", dir).Start()
	}
	return exec.Command("xdg-open", dir).Start()
}
