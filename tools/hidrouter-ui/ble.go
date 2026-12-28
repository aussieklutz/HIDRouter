package main

import (
	"fmt"
	"io"
	"strings"
	"sync"
	"time"

	"tinygo.org/x/bluetooth"
)

// The router's serial service, laid out like the Nordic UART Service
// (firmware/router/main/ble_hid.cpp). It only accepts writes from a bonded,
// encrypted host, so this works from a computer paired to the active slot.
var (
	serialService = mustUUID("6e400001-b5a3-f393-e0a9-e50e24dcca9e")
	serialRx      = mustUUID("6e400002-b5a3-f393-e0a9-e50e24dcca9e") // we write
	serialTx      = mustUUID("6e400003-b5a3-f393-e0a9-e50e24dcca9e") // router notifies
)

func mustUUID(s string) bluetooth.UUID {
	u, err := bluetooth.ParseUUID(s)
	if err != nil {
		panic(err)
	}
	return u
}

var (
	adapterOnce sync.Once
	adapterErr  error
)

func adapter() (*bluetooth.Adapter, error) {
	adapterOnce.Do(func() { adapterErr = bluetooth.DefaultAdapter.Enable() })
	return bluetooth.DefaultAdapter, adapterErr
}

type bleTransport struct {
	device bluetooth.Device
	rx     bluetooth.DeviceCharacteristic
	chunk  int
	name   string

	reader *io.PipeReader
	writer *io.PipeWriter
	once   sync.Once
}

func (b *bleTransport) Describe() string { return "Bluetooth " + b.name }

func (b *bleTransport) Read(p []byte) (int, error) { return b.reader.Read(p) }

func (b *bleTransport) Write(p []byte) (int, error) {
	for sent := 0; sent < len(p); {
		end := sent + b.chunk
		if end > len(p) {
			end = len(p)
		}
		// GATT keeps writes in order; a dead link is caught by the manager's ping.
		if _, err := b.rx.WriteWithoutResponse(p[sent:end]); err != nil {
			b.Close()
			return sent, err
		}
		sent = end
	}
	return len(p), nil
}

func (b *bleTransport) Close() error {
	b.once.Do(func() {
		b.writer.CloseWithError(ErrClosed)
		b.device.Disconnect()
	})
	return nil
}

// PairedRouter is a router slot this computer has paired with.
type PairedRouter struct {
	Name    string `json:"name"`
	Address string `json:"address"`
}

func openBLE(r PairedRouter) (*bleTransport, error) {
	a, err := adapter()
	if err != nil {
		return nil, fmt.Errorf("bluetooth adapter: %w", err)
	}
	mac, err := bluetooth.ParseMAC(r.Address)
	if err != nil {
		return nil, err
	}
	device, err := a.Connect(bluetooth.Address{MACAddress: bluetooth.MACAddress{MAC: mac}}, bluetooth.ConnectionParams{})
	if err != nil {
		return nil, err
	}
	fail := func(err error) (*bleTransport, error) {
		device.Disconnect()
		return nil, err
	}
	services, err := device.DiscoverServices([]bluetooth.UUID{serialService})
	if err != nil || len(services) == 0 {
		return fail(fmt.Errorf("no serial service (router firmware too old, or not connected): %v", err))
	}
	chars, err := services[0].DiscoverCharacteristics([]bluetooth.UUID{serialRx, serialTx})
	if err != nil {
		return fail(err)
	}
	t := &bleTransport{device: device, chunk: 20, name: r.Name}
	var tx *bluetooth.DeviceCharacteristic
	for i := range chars {
		switch chars[i].UUID() {
		case serialRx:
			t.rx = chars[i]
		case serialTx:
			tx = &chars[i]
		}
	}
	if tx == nil || t.rx.UUID() != serialRx {
		return fail(fmt.Errorf("serial characteristics missing"))
	}
	if mtu, err := t.rx.GetMTU(); err == nil && mtu > 23 {
		t.chunk = int(mtu) - 3
	}
	t.reader, t.writer = io.Pipe()
	if err := tx.EnableNotifications(func(buf []byte) {
		t.writer.Write(append([]byte(nil), buf...))
	}); err != nil {
		return fail(fmt.Errorf("enable notifications: %w", err))
	}
	return t, nil
}

// connectBLE tries each paired router slot (or just the given address) and
// returns the first that answers: only the active slot is connected.
func connectBLE(address string) (*Client, error) {
	var routers []PairedRouter
	if address != "" {
		routers = []PairedRouter{{Name: address, Address: address}}
	} else {
		routers = pairedRouters()
	}
	if len(routers) == 0 {
		return nil, fmt.Errorf("this computer is not paired with any HIDRTR_ slot")
	}
	var lastErr error
	for _, r := range routers {
		t, err := openBLE(r)
		if err != nil {
			lastErr = fmt.Errorf("%s: %w", r.Name, err)
			continue
		}
		c := NewClient(t)
		if _, err := c.Hello(4 * time.Second); err != nil {
			c.Close()
			lastErr = fmt.Errorf("%s: %w", r.Name, err)
			continue
		}
		return c, nil
	}
	return nil, lastErr
}

func isRouterName(name string) bool {
	return strings.HasPrefix(strings.ToUpper(name), "HIDRTR_")
}
