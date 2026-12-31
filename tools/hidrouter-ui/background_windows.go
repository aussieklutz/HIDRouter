package main

import (
	"errors"
	"os"
	"os/exec"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
)

const (
	autostartOffered = true
	runKey           = `Software\Microsoft\Windows\CurrentVersion\Run`
	runName          = "hidrouter-ui"
)

// autostart reports whether this user's login starts the program.
func autostart() bool {
	key, err := registry.OpenKey(registry.CURRENT_USER, runKey, registry.QUERY_VALUE)
	if err != nil {
		return false
	}
	defer key.Close()
	_, _, err = key.GetStringValue(runName)
	return err == nil
}

func setAutostart(on bool) error {
	key, _, err := registry.CreateKey(registry.CURRENT_USER, runKey, registry.SET_VALUE)
	if err != nil {
		return err
	}
	defer key.Close()
	if !on {
		if err := key.DeleteValue(runName); err != nil && !errors.Is(err, registry.ErrNotExist) {
			return err
		}
		return nil
	}
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	return key.SetStringValue(runName, `"`+exe+`" -background`)
}

// hideConsole lets go of the console window, which closes if it was ours alone.
func hideConsole() {
	windows.NewLazySystemDLL("kernel32.dll").NewProc("FreeConsole").Call()
}

func openFolder(dir string) error {
	return exec.Command("explorer.exe", dir).Start()
}
