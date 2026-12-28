package main

import (
	"os/exec"
	"strings"
	"syscall"
)

// pairedRouters lists HIDRTR_ slots this computer has paired with. Windows
// names paired LE devices BTHLE\DEV_<address>; a connected router does not
// advertise, so scanning would not find it.
func pairedRouters() []PairedRouter {
	const script = `Get-PnpDevice -Class Bluetooth -ErrorAction SilentlyContinue | ` +
		`Where-Object { $_.InstanceId -like 'BTHLE\DEV_*' } | ` +
		`ForEach-Object { $_.FriendlyName + '|' + $_.InstanceId }`
	cmd := exec.Command("powershell", "-NoProfile", "-NonInteractive", "-Command", script)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	out, err := cmd.Output()
	if err != nil {
		return nil
	}
	var routers []PairedRouter
	seen := map[string]bool{}
	for _, line := range strings.Split(string(out), "\n") {
		name, id, ok := strings.Cut(strings.TrimSpace(line), "|")
		if !ok || !isRouterName(name) {
			continue
		}
		rest, ok := strings.CutPrefix(strings.ToUpper(id), `BTHLE\DEV_`)
		if !ok || len(rest) < 12 {
			continue
		}
		hex := rest[:12]
		addr := hex[0:2] + ":" + hex[2:4] + ":" + hex[4:6] + ":" + hex[6:8] + ":" + hex[8:10] + ":" + hex[10:12]
		if seen[addr] {
			continue
		}
		seen[addr] = true
		routers = append(routers, PairedRouter{Name: name, Address: addr})
	}
	return routers
}
