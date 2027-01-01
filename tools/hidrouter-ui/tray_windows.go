package main

import (
	"log"
	"os"
	"runtime"
	"strings"
	"sync/atomic"
	"unsafe"

	"golang.org/x/sys/windows"

	"hidrouter-ui/icon"
)

// The icon and the manifest. The manifest stops Windows 11 24H2 and later from
// opening a console window for a double click; earlier versions show one until
// hideConsole.
//
//go:generate go run ./icon/gen winres/icon.ico
//go:generate go run github.com/tc-hib/go-winres@v0.3.3 make --in winres/winres.json --arch amd64

const trayOffered = true

var (
	kernel32 = windows.NewLazySystemDLL("kernel32.dll")
	user32   = windows.NewLazySystemDLL("user32.dll")
	gdi32    = windows.NewLazySystemDLL("gdi32.dll")
	shell32  = windows.NewLazySystemDLL("shell32.dll")

	procGetConsoleProcessList = kernel32.NewProc("GetConsoleProcessList")
	procGetModuleHandle       = kernel32.NewProc("GetModuleHandleW")

	procCreateIconIndirect    = user32.NewProc("CreateIconIndirect")
	procDestroyIcon           = user32.NewProc("DestroyIcon")
	procAppendMenu            = user32.NewProc("AppendMenuW")
	procCreatePopupMenu       = user32.NewProc("CreatePopupMenu")
	procCreateWindowEx        = user32.NewProc("CreateWindowExW")
	procDefWindowProc         = user32.NewProc("DefWindowProcW")
	procDestroyMenu           = user32.NewProc("DestroyMenu")
	procDispatchMessage       = user32.NewProc("DispatchMessageW")
	procGetClientRect         = user32.NewProc("GetClientRect")
	procGetCursorPos          = user32.NewProc("GetCursorPos")
	procGetDpiForWindow       = user32.NewProc("GetDpiForWindow")
	procGetMessage            = user32.NewProc("GetMessageW")
	procGetScrollInfo         = user32.NewProc("GetScrollInfo")
	procGetSystemMetrics      = user32.NewProc("GetSystemMetrics")
	procInvalidateRect        = user32.NewProc("InvalidateRect")
	procLoadCursor            = user32.NewProc("LoadCursorW")
	procLoadIcon              = user32.NewProc("LoadIconW")
	procLoadImage             = user32.NewProc("LoadImageW")
	procMessageBox            = user32.NewProc("MessageBoxW")
	procMoveWindow            = user32.NewProc("MoveWindow")
	procPostMessage           = user32.NewProc("PostMessageW")
	procRegisterClassEx       = user32.NewProc("RegisterClassExW")
	procRegisterWindowMessage = user32.NewProc("RegisterWindowMessageW")
	procSendMessage           = user32.NewProc("SendMessageW")
	procSetFocus              = user32.NewProc("SetFocus")
	procSetForegroundWindow   = user32.NewProc("SetForegroundWindow")
	procSetMenuDefaultItem    = user32.NewProc("SetMenuDefaultItem")
	procSetTimer              = user32.NewProc("SetTimer")
	procKillTimer             = user32.NewProc("KillTimer")
	procShowWindow            = user32.NewProc("ShowWindow")
	procTrackPopupMenu        = user32.NewProc("TrackPopupMenu")
	procTranslateMessage      = user32.NewProc("TranslateMessage")

	procCreateFont   = gdi32.NewProc("CreateFontW")
	procDeleteObject = gdi32.NewProc("DeleteObject")
	procCreateBitmap = gdi32.NewProc("CreateBitmap")

	procShellNotifyIcon = shell32.NewProc("Shell_NotifyIconW")
)

const (
	wmSize          = 0x0005
	wmSetFocus      = 0x0007
	wmSetRedraw     = 0x000B
	wmSetText       = 0x000C
	wmClose         = 0x0010
	wmEndSession    = 0x0016
	wmSetFont       = 0x0030
	wmContextMenu   = 0x007B
	wmTimer         = 0x0113
	wmLButtonDblClk = 0x0203
	wmDpiChanged    = 0x02E0
	wmUser          = 0x0400
	ninKeySelect    = wmUser + 1
	wmApp           = 0x8000
	wmIcon          = wmApp + 1 // from the icon
	wmLook          = wmApp + 2 // the active slot or the link changed
	wmOutput        = wmApp + 3 // the console has new text

	emGetSel              = 0x00B0
	emSetSel              = 0x00B1
	emLineScroll          = 0x00B6
	emReplaceSel          = 0x00C2
	emSetLimitText        = 0x00C5
	emGetFirstVisibleLine = 0x00CE

	nimAdd        = 0
	nimModify     = 1
	nimDelete     = 2
	nimSetVersion = 4
	nifMessage    = 0x01
	nifIcon       = 0x02
	nifTip        = 0x04
	nifInfo       = 0x10
	nifShowTip    = 0x80

	menuOpen    = 1
	menuConsole = 2
	menuQuit    = 3
)

type point struct{ x, y int32 }

type rect struct{ left, top, right, bottom int32 }

type message struct {
	hwnd    uintptr
	message uint32
	wParam  uintptr
	lParam  uintptr
	time    uint32
	pt      point
}

type windowClass struct {
	size       uint32
	style      uint32
	proc       uintptr
	clsExtra   int32
	wndExtra   int32
	instance   uintptr
	icon       uintptr
	cursor     uintptr
	background uintptr
	menuName   *uint16
	className  *uint16
	iconSmall  uintptr
}

type scrollInfo struct {
	size     uint32
	mask     uint32
	min, max int32
	page     uint32
	pos      int32
	trackPos int32
}

type iconInfo struct {
	isIcon   int32
	xHotspot uint32
	yHotspot uint32
	mask     uintptr
	color    uintptr
}

type notifyIconData struct {
	size        uint32
	hwnd        uintptr
	id          uint32
	flags       uint32
	callback    uint32
	icon        uintptr
	tip         [128]uint16
	state       uint32
	stateMask   uint32
	info        [256]uint16
	version     uint32
	infoTitle   [64]uint16
	infoFlags   uint32
	guid        windows.GUID
	balloonIcon uintptr
}

// startedAlone reports whether no terminal started this program: a double
// click, a shortcut or a login. Output sent to a file or a program counts as a
// terminal.
func startedAlone() bool {
	kind, _ := windows.GetFileType(windows.Handle(os.Stdout.Fd()))
	if kind == windows.FILE_TYPE_DISK || kind == windows.FILE_TYPE_PIPE {
		return false
	}
	// None: no console. One: a console opened just for this program.
	var pids [2]uint32
	n, _, _ := procGetConsoleProcessList.Call(uintptr(unsafe.Pointer(&pids[0])), uintptr(len(pids)))
	return n <= 1
}

// hideConsole lets go of the console window, which closes if it was ours alone.
func hideConsole() {
	kernel32.NewProc("FreeConsole").Call()
}

func showError(text string) {
	const mbIconError = 0x10
	procMessageBox.Call(0, uintptr(unsafe.Pointer(utf16(text))), uintptr(unsafe.Pointer(utf16("HID Router"))), mbIconError)
}

func utf16(s string) *uint16 {
	p, _ := windows.UTF16PtrFromString(strings.ReplaceAll(s, "\x00", ""))
	return p
}

type trayWindow struct {
	Tray
	icon           notifyIconData
	added          bool
	taskbarCreated uint32
	look           atomic.Pointer[trayLook]

	hwnd uintptr // hidden, owns the icon

	console uintptr // the console window and what fills it
	edit    uintptr
	font    uintptr
	offset  int64 // console text shown so far
	shown   int   // its size in the control
}

// runTray shows the icon and serves it until the program ends.
func runTray(tray Tray) {
	runtime.LockOSThread() // windows belong to the thread that made them
	t := &trayWindow{Tray: tray}
	module, _, _ := procGetModuleHandle.Call(0)
	smallIcon := loadIcon(module, 49, 50)         // SM_CXSMICON, SM_CYSMICON
	largeIcon := loadIcon(module, 11, 12)         // SM_CXICON, SM_CYICON
	cursor, _, _ := procLoadCursor.Call(0, 32512) // IDC_ARROW
	register := func(name string, proc any) {
		class := windowClass{
			proc: windows.NewCallback(proc), instance: module, icon: largeIcon, iconSmall: smallIcon,
			cursor: cursor, background: 6 /* COLOR_WINDOW + 1 */, className: utf16(name),
		}
		class.size = uint32(unsafe.Sizeof(class))
		procRegisterClassEx.Call(uintptr(unsafe.Pointer(&class)))
	}
	register("hidrouter-ui-tray", t.trayProc)
	register("hidrouter-ui-console", t.consoleProc)
	created, _, _ := procRegisterWindowMessage.Call(uintptr(unsafe.Pointer(utf16("TaskbarCreated"))))
	t.taskbarCreated = uint32(created)

	// Hidden, but an ordinary window: message-only ones miss broadcasts such as
	// TaskbarCreated and the end of the session.
	var err error
	t.hwnd, _, err = procCreateWindowEx.Call(0, uintptr(unsafe.Pointer(utf16("hidrouter-ui-tray"))),
		uintptr(unsafe.Pointer(utf16("HID Router"))), 0, 0, 0, 0, 0, 0, 0, module, 0)
	if t.hwnd == 0 {
		log.Printf("no tray icon: %v", err)
		return
	}
	t.icon = notifyIconData{hwnd: t.hwnd, id: 1, callback: wmIcon, version: 4}
	t.icon.size = uint32(unsafe.Sizeof(t.icon))
	t.setLook(trayLook{tip: "HID Router"})
	t.addIcon()
	if t.Hello {
		t.sayHello()
	}
	go t.watch(func(look trayLook) {
		t.look.Store(&look)
		procPostMessage.Call(t.hwnd, wmLook, 0, 0)
	})
	t.Console.OnWrite(func() { procPostMessage.Call(t.hwnd, wmOutput, 0, 0) })

	var msg message
	for {
		got, _, _ := procGetMessage.Call(uintptr(unsafe.Pointer(&msg)), 0, 0, 0)
		if int32(got) <= 0 {
			return
		}
		procTranslateMessage.Call(uintptr(unsafe.Pointer(&msg)))
		procDispatchMessage.Call(uintptr(unsafe.Pointer(&msg)))
	}
}

func loadIcon(module, widthMetric, heightMetric uintptr) uintptr {
	width, _, _ := procGetSystemMetrics.Call(widthMetric)
	height, _, _ := procGetSystemMetrics.Call(heightMetric)
	handle, _, _ := procLoadImage.Call(module, 1, 1 /* IMAGE_ICON */, width, height, 0)
	if handle == 0 { // built without the resources
		handle, _, _ = procLoadIcon.Call(0, 32512) // IDI_APPLICATION
	}
	return handle
}

// setLook draws the icon in the slot's colour; the caller passes it on.
func (t *trayWindow) setLook(look trayLook) {
	t.icon.tip = [128]uint16{}
	text, _ := windows.UTF16FromString(look.tip)
	copy(t.icon.tip[:len(t.icon.tip)-1], text)
	size, _, _ := procGetSystemMetrics.Call(49) // SM_CXSMICON
	old := t.icon.icon
	t.icon.icon = createIcon(int(size), look.color)
	if old != 0 {
		procDestroyIcon.Call(old)
	}
}

func createIcon(size int, slotColor string) uintptr {
	img := icon.Draw(size, slotColor)
	for i := 0; i < len(img.Pix); i += 4 { // Windows wants BGRA
		img.Pix[i], img.Pix[i+2] = img.Pix[i+2], img.Pix[i]
	}
	mask := make([]byte, (size+15)/16*2*size) // unused: the pixels carry alpha
	info := iconInfo{isIcon: 1}
	info.color, _, _ = procCreateBitmap.Call(uintptr(size), uintptr(size), 1, 32, uintptr(unsafe.Pointer(&img.Pix[0])))
	info.mask, _, _ = procCreateBitmap.Call(uintptr(size), uintptr(size), 1, 1, uintptr(unsafe.Pointer(&mask[0])))
	handle, _, _ := procCreateIconIndirect.Call(uintptr(unsafe.Pointer(&info)))
	procDeleteObject.Call(info.color)
	procDeleteObject.Call(info.mask)
	return handle
}

func (t *trayWindow) notifyIcon(action uintptr, flags uint32) bool {
	t.icon.flags = flags
	ok, _, _ := procShellNotifyIcon.Call(action, uintptr(unsafe.Pointer(&t.icon)))
	return ok != 0
}

// addIcon tries again later if the taskbar is not ready, as it may be at login.
func (t *trayWindow) addIcon() {
	t.added = t.notifyIcon(nimAdd, nifMessage|nifIcon|nifTip|nifShowTip)
	if !t.added {
		procSetTimer.Call(t.hwnd, 1, 5000, 0)
		return
	}
	procKillTimer.Call(t.hwnd, 1)
	t.notifyIcon(nimSetVersion, 0)
}

func (t *trayWindow) sayHello() {
	title, _ := windows.UTF16FromString("HID Router is running here")
	text, _ := windows.UTF16FromString("Double-click the icon to open it in your browser. Right-click for more.")
	copy(t.icon.infoTitle[:], title)
	copy(t.icon.info[:], text)
	t.icon.infoFlags = 1 // NIIF_INFO
	t.notifyIcon(nimModify, nifInfo)
}

func (t *trayWindow) trayProc(hwnd uintptr, msg uint32, wParam, lParam uintptr) uintptr {
	switch msg {
	case wmIcon:
		switch lParam & 0xFFFF {
		case wmLButtonDblClk:
			t.Open()
		case wmContextMenu, ninKeySelect:
			t.showMenu()
		}
		return 0
	case wmLook:
		t.setLook(*t.look.Load())
		if t.added {
			t.notifyIcon(nimModify, nifIcon|nifTip|nifShowTip)
		}
		return 0
	case wmOutput:
		t.fillConsole()
		return 0
	case wmTimer:
		if !t.added {
			t.addIcon()
		}
		return 0
	case wmEndSession:
		if wParam != 0 {
			t.quit()
		}
		return 0
	case wmClose:
		t.quit()
		return 0
	case t.taskbarCreated: // Explorer restarted
		t.addIcon()
		return 0
	}
	r, _, _ := procDefWindowProc.Call(hwnd, uintptr(msg), wParam, lParam)
	return r
}

func (t *trayWindow) quit() {
	t.notifyIcon(nimDelete, 0)
	t.Quit()
	os.Exit(0)
}

func (t *trayWindow) showMenu() {
	const (
		mfSeparator    = 0x800
		tpmRightButton = 0x002
		tpmNoNotify    = 0x080
		tpmReturnCmd   = 0x100
	)
	menu, _, _ := procCreatePopupMenu.Call()
	defer procDestroyMenu.Call(menu)
	add := func(id uintptr, text string) {
		procAppendMenu.Call(menu, 0, id, uintptr(unsafe.Pointer(utf16(text))))
	}
	add(menuOpen, "&Open")
	add(menuConsole, "&Console")
	procAppendMenu.Call(menu, mfSeparator, 0, 0)
	add(menuQuit, "&Quit")
	procSetMenuDefaultItem.Call(menu, menuOpen, 0)

	var at point
	procGetCursorPos.Call(uintptr(unsafe.Pointer(&at)))
	procSetForegroundWindow.Call(t.hwnd) // or the menu stays when clicking elsewhere
	choice, _, _ := procTrackPopupMenu.Call(menu, tpmRightButton|tpmNoNotify|tpmReturnCmd,
		uintptr(at.x), uintptr(at.y), 0, t.hwnd, 0)
	procPostMessage.Call(t.hwnd, 0, 0, 0)
	switch choice {
	case menuOpen:
		t.Open()
	case menuConsole:
		t.showConsole()
	case menuQuit:
		t.quit()
	}
}

// ---- console window ----

func (t *trayWindow) showConsole() {
	if t.console == 0 && !t.createConsole() {
		return
	}
	t.fillConsole()
	const swShow, swRestore = 5, 9
	if minimized, _, _ := user32.NewProc("IsIconic").Call(t.console); minimized != 0 {
		procShowWindow.Call(t.console, swRestore)
	} else {
		procShowWindow.Call(t.console, swShow)
	}
	procSetForegroundWindow.Call(t.console)
}

func (t *trayWindow) createConsole() bool {
	const (
		wsOverlappedWindow = 0x00CF0000
		cwUseDefault       = 0x80000000
		editStyle          = 0x50000000 | 0x00200000 | 0x00100000 | // child, visible, both scroll bars
			0x0004 | 0x0040 | 0x0080 | 0x0100 | 0x0800 // multi-line, scrolling, keeps its selection, read-only
	)
	module, _, _ := procGetModuleHandle.Call(0)
	var err error
	t.console, _, err = procCreateWindowEx.Call(0, uintptr(unsafe.Pointer(utf16("hidrouter-ui-console"))),
		uintptr(unsafe.Pointer(utf16("HID Router console"))), wsOverlappedWindow,
		cwUseDefault, cwUseDefault, cwUseDefault, cwUseDefault, 0, 0, module, 0)
	if t.console == 0 {
		log.Printf("no console window: %v", err)
		return false
	}
	t.edit, _, _ = procCreateWindowEx.Call(0, uintptr(unsafe.Pointer(utf16("EDIT"))), 0, editStyle,
		0, 0, 0, 0, t.console, 0, module, 0)
	procSendMessage.Call(t.edit, emSetLimitText, 4*consoleSize, 0)
	dpi, _, _ := procGetDpiForWindow.Call(t.console)
	procMoveWindow.Call(t.console, 80*dpi/96, 80*dpi/96, 900*dpi/96, 480*dpi/96, 0)
	t.setFont(dpi)
	return true
}

func (t *trayWindow) setFont(dpi uintptr) {
	old := t.font
	height := -int32(10 * dpi / 72)                                                        // 10 point
	t.font, _, _ = procCreateFont.Call(uintptr(height), 0, 0, 0, 400, 0, 0, 0, 1, 0, 0, 5, /* ClearType */
		1 /* fixed pitch */, uintptr(unsafe.Pointer(utf16("Consolas"))))
	procSendMessage.Call(t.edit, wmSetFont, t.font, 1)
	if old != 0 {
		procDeleteObject.Call(old)
	}
}

func (t *trayWindow) consoleProc(hwnd uintptr, msg uint32, wParam, lParam uintptr) uintptr {
	switch msg {
	case wmSize:
		var area rect
		procGetClientRect.Call(hwnd, uintptr(unsafe.Pointer(&area)))
		procMoveWindow.Call(t.edit, 0, 0, uintptr(area.right), uintptr(area.bottom), 1)
		return 0
	case wmSetFocus:
		procSetFocus.Call(t.edit)
		return 0
	case wmDpiChanged:
		t.setFont(wParam & 0xFFFF)
		to := *(**rect)(unsafe.Pointer(&lParam))
		procMoveWindow.Call(hwnd, uintptr(to.left), uintptr(to.top),
			uintptr(to.right-to.left), uintptr(to.bottom-to.top), 1)
		return 0
	case wmClose:
		procShowWindow.Call(hwnd, 0) // the program carries on
		return 0
	}
	r, _, _ := procDefWindowProc.Call(hwnd, uintptr(msg), wParam, lParam)
	return r
}

// fillConsole adds new output. It follows the end only if the end was in view,
// so reading or selecting older text is not disturbed.
func (t *trayWindow) fillConsole() {
	if t.console == 0 {
		return
	}
	text, next, all := t.Console.Since(t.offset)
	if !all && t.shown+len(text) > 2*consoleSize {
		text, next, all = t.Console.Since(0)
	}
	if text == "" {
		return
	}
	t.offset = next
	text = strings.ReplaceAll(text, "\n", "\r\n")

	info := scrollInfo{mask: 0x7} // range, page, position
	info.size = uint32(unsafe.Sizeof(info))
	procGetScrollInfo.Call(t.edit, 1 /* SB_VERT */, uintptr(unsafe.Pointer(&info)))
	follow := all || info.pos+int32(info.page) >= info.max
	var from, to uint32
	procSendMessage.Call(t.edit, emGetSel, uintptr(unsafe.Pointer(&from)), uintptr(unsafe.Pointer(&to)))
	top, _, _ := procSendMessage.Call(t.edit, emGetFirstVisibleLine, 0, 0)

	const end = 0x7FFFFFFF
	content := uintptr(unsafe.Pointer(utf16(text)))
	procSendMessage.Call(t.edit, wmSetRedraw, 0, 0)
	if all {
		t.shown = 0
		procSendMessage.Call(t.edit, wmSetText, 0, content)
	} else {
		procSendMessage.Call(t.edit, emSetSel, end, end)
		procSendMessage.Call(t.edit, emReplaceSel, 0, content)
	}
	t.shown += len(text)
	if follow {
		procSendMessage.Call(t.edit, emSetSel, end, end)
		procSendMessage.Call(t.edit, 0x00B7 /* EM_SCROLLCARET */, 0, 0)
	} else {
		procSendMessage.Call(t.edit, emSetSel, uintptr(from), uintptr(to))
		now, _, _ := procSendMessage.Call(t.edit, emGetFirstVisibleLine, 0, 0)
		procSendMessage.Call(t.edit, emLineScroll, 0, top-now)
	}
	procSendMessage.Call(t.edit, wmSetRedraw, 1, 0)
	procInvalidateRect.Call(t.edit, 0, 1)
}
