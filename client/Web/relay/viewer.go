// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"os"
	"os/exec"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const viewerChannel = "viewer-v1"
const workerPath = "build-web/web-native"

type viewerOffer struct {
	Devices   bool   `json:"devices"`
	CameraAVC bool   `json:"camera_avc"`
	Viewer    bool   `json:"viewer"`
	Width     uint16 `json:"width"`
	Height    uint16 `json:"height"`
	AVC       bool   `json:"avc"`
	HEVC      bool   `json:"hevc"`
	Tiles     bool   `json:"tiles"`
}

func validSize(w, h uint16) bool {
	return w >= 200 && h >= 200 && w <= 8192 && h <= 8192 && w%2 == 0 && uint32(w)*uint32(h) <= 16777216
}

// The local worker is the only RDP client in viewer mode. Only the private
// socketpair carries these credentials, never the command line or browser.
type worker struct {
	devices    *devicePipes
	console    console
	argv       []string
	runtime    string
	init       []byte
	mu         sync.Mutex
	done       chan struct{}
	keyPresses atomic.Uint64
}

func newWorker(argv []string, t target, v viewerOffer) (*worker, error) {
	if len(argv) == 0 {
		return nil, errors.New("worker not configured")
	}
	if !validSize(v.Width, v.Height) {
		return nil, errors.New("unsupported viewer dimensions")
	}
	hello := make([]byte, 8) // Init packet type 0, protocol v1.
	if v.AVC {
		hello[1] |= 1
	}
	if v.HEVC {
		hello[1] |= 2
	}
	if v.Tiles {
		hello[1] |= 4
	}
	var devices *devicePipes
	if v.Devices {
		devices = &devicePipes{ready: make(chan struct{})}
		hello[1] |= 8
		if v.CameraAVC {
			hello[1] |= 16
		}
	}
	binary.LittleEndian.PutUint16(hello[2:], v.Width)
	binary.LittleEndian.PutUint16(hello[4:], v.Height)
	binary.LittleEndian.PutUint16(hello[6:], uint16(t.Port))
	for _, field := range []string{"127.0.0.1", t.Username, t.Password, t.SHA256} {
		if strings.IndexByte(field, 0) >= 0 {
			return nil, errors.New("invalid worker configuration")
		}
		hello = append(hello, field...)
		hello = append(hello, 0)
	}
	return &worker{devices: devices, argv: argv, init: hello, runtime: t.runtime}, nil
}

func writeFull(w io.Writer, b []byte) error {
	for len(b) > 0 {
		n, err := w.Write(b)
		if err != nil {
			return err
		}
		if n == 0 {
			return io.ErrShortWrite
		}
		b = b[n:]
	}
	return nil
}

func writePacket(w io.Writer, b []byte) error {
	buf := binary.LittleEndian.AppendUint32(make([]byte, 0, len(b)+4), uint32(len(b)))
	return writeFull(w, append(buf, b...))
}

// Only these six input types travel on the graphics socket.
func viewerInput(b []byte) bool {
	if len(b) != 8 {
		return false
	}
	switch binary.LittleEndian.Uint16(b) {
	case 1, 6:
		return true
	case 5: // Presentation ACK. All uint16 depths fit in RDP after scaling by 64.
		return true
	case 2: // Set-1 scan, release and extended flags only.
		return binary.LittleEndian.Uint16(b[2:])&^0x8100 == 0 && binary.LittleEndian.Uint16(b[4:]) <= 255
	case 3: // UTF-16 code unit, release flag only.
		return binary.LittleEndian.Uint16(b[2:])&^0x8000 == 0
	case 4:
		return validSize(binary.LittleEndian.Uint16(b[4:]), binary.LittleEndian.Uint16(b[6:]))
	default:
		return false
	}
}

// The counter belongs to this viewer alone. Count only valid presses once
// their entire record reached the worker socket. No input contents are saved.
func (w *worker) writeInput(dst io.Writer, b []byte) bool {
	if !viewerInput(b) || writePacket(dst, b) != nil {
		return false
	}
	typ := binary.LittleEndian.Uint16(b)
	if (typ == 2 || typ == 3) && binary.LittleEndian.Uint16(b[2:])&0x8000 == 0 {
		w.keyPresses.Add(1)
	}
	return true
}

func (w *worker) start(ctx context.Context) (net.Conn, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if ctx.Err() != nil || w.done != nil {
		return nil, errors.New("worker no longer available")
	}
	pair, err := syscall.Socketpair(syscall.AF_UNIX, syscall.SOCK_STREAM|syscall.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	local := os.NewFile(uintptr(pair[0]), "relay")
	remote := os.NewFile(uintptr(pair[1]), "viewer")
	defer local.Close()
	defer remote.Close()
	c, err := net.FileConn(local)
	if err != nil {
		return nil, err
	}
	cmd := exec.CommandContext(ctx, w.argv[0], w.argv[1:]...)
	cmd.ExtraFiles = []*os.File{remote}
	if d := w.devices; d != nil {
		for i := range d.conns {
			socket, err := d.pair(i)
			if err != nil {
				d.close()
				c.Close()
				return nil, err
			}
			defer socket.Close()
			cmd.ExtraFiles = append(cmd.ExtraFiles, socket)
		}
	}
	if w.runtime != "" {
		// Keep any native client files out of the installed user's profile.
		cmd.Env = append(os.Environ(), "HOME="+w.runtime, "XDG_CONFIG_HOME="+w.runtime, "XDG_CACHE_HOME="+w.runtime, "XDG_RUNTIME_DIR="+w.runtime)
	}
	w.console.watch(cmd, "Viewer")
	// Give the worker EOF first, then bound the wait for native teardown.
	cmd.Cancel = func() error { c.Close(); return nil }
	cmd.WaitDelay = 3 * time.Second
	if err = cmd.Start(); err != nil {
		w.devices.close()
		c.Close()
		return nil, err
	}
	w.done = make(chan struct{})
	if w.devices != nil {
		close(w.devices.ready)
	}
	go func() { _ = cmd.Wait(); w.devices.close(); close(w.done) }()
	_ = c.SetWriteDeadline(time.Now().Add(3 * time.Second))
	if err = writePacket(c, w.init); err != nil {
		c.Close()
		return nil, err
	}
	_ = c.SetReadDeadline(time.Now().Add(25 * time.Second))
	return c, nil
}

func (w *worker) wait() {
	if w == nil {
		return
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.done != nil {
		<-w.done
	}
}

func (r *relay) shutdown() {
	r.mu.Lock()
	defer r.mu.Unlock()
	if s := r.current; s != nil {
		s.stop("relay-shutdown")
		s.report()
		s.worker.wait()
	}
}
