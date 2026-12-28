//go:build !windows

package main

import (
	"time"

	"tinygo.org/x/bluetooth"
)

// pairedRouters scans briefly for advertising HIDRTR_ slots. (A router that is
// connected to this computer does not advertise; pass -ble ADDRESS then.)
func pairedRouters() []PairedRouter {
	a, err := adapter()
	if err != nil {
		return nil
	}
	var routers []PairedRouter
	seen := map[string]bool{}
	time.AfterFunc(4*time.Second, func() { a.StopScan() })
	a.Scan(func(_ *bluetooth.Adapter, r bluetooth.ScanResult) {
		name := r.LocalName()
		addr := r.Address.String()
		if isRouterName(name) && !seen[addr] {
			seen[addr] = true
			routers = append(routers, PairedRouter{Name: name, Address: addr})
		}
	})
	return routers
}
