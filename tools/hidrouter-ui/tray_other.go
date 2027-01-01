//go:build !windows

package main

// Elsewhere it always runs in the terminal, or without one.
const trayOffered = false

func startedAlone() bool { return false }

func hideConsole() {}

func runTray(Tray) {}

func showError(string) {}
