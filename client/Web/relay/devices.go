// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/binary"
	"io"
	"net"
	"net/http"
	"os"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/coder/websocket"
)

// The native RDP endpoint gets three independent pipes (fds 4..6). A big
// clipboard payload must never hold up a microphone packet or a keystroke.
// The wasm endpoint uses the same records in memory, without extra sockets.
type devicePipes struct {
	ready       chan struct{}
	conns       [3]net.Conn
	taken       [3]atomic.Bool
	cameraBytes atomic.Uint64
}

func (d *devicePipes) pair(i int) (*os.File, error) {
	p, err := syscall.Socketpair(syscall.AF_UNIX, syscall.SOCK_STREAM|syscall.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	f := os.NewFile(uintptr(p[0]), "relay-device")
	defer f.Close()
	peer := os.NewFile(uintptr(p[1]), "viewer-device")
	c, err := net.FileConn(f)
	if err != nil {
		peer.Close()
		return nil, err
	}
	d.conns[i] = c
	return peer, nil
}

func (d *devicePipes) close() {
	if d != nil {
		for _, c := range d.conns {
			if c != nil {
				c.Close()
			}
		}
	}
}

var maxDevicePacket = [...]int{2053, (2 << 20) + 9, (10 << 20) + 5}

func deviceInput(i int, b []byte) bool {
	if len(b) < 5 || len(b) > maxDevicePacket[i] {
		return false
	}
	switch i {
	case 0:
		return (b[0] == 6 && len(b) > 5 && len(b) <= 1280) || ((b[0] == 1 || b[0] == 2 || b[0] == 7) && len(b) == 5)
	case 1:
		return (b[0] == 18 && len(b) > 9) || (b[0] == 19 && len(b) == 5)
	case 2:
		return (b[0] == 33 && len(b) >= 17) || (b[0] == 34 && len(b) == 10) ||
			(b[0] == 37 && len(b) == 5) || (b[0] == 50 && len(b) == 25)
	}
	return false
}

func (r *relay) deviceSocket(w http.ResponseWriter, req *http.Request, name string) {
	i, ok := map[string]int{"audio": 0, "camera": 1, "transfer": 2}[name]
	r.mu.Lock()
	s := r.current
	r.mu.Unlock()
	origin := r.requestOrigin(req.Host)
	if !ok || origin == nil || req.Header.Get("Origin") != origin.String() || s == nil || s.ctx.Err() != nil ||
		s.worker == nil || s.worker.devices == nil {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	d := s.worker.devices
	defer r.pendingWS.Add(-1)
	if r.pendingWS.Add(1) > 7 {
		w.WriteHeader(http.StatusTooManyRequests)
		return
	}
	ws, err := websocket.Accept(w, req, nil)
	if err != nil {
		return
	}
	defer ws.CloseNow()
	ws.SetReadLimit(128)
	auth, cancel := context.WithTimeout(s.ctx, 5*time.Second)
	t, proof, err := ws.Read(auth)
	cancel()
	if err != nil || t != websocket.MessageText || r.find(string(proof)) != s || !d.taken[i].CompareAndSwap(false, true) {
		return
	}
	select {
	case <-d.ready:
	case <-s.ctx.Done():
		return
	case <-time.After(20 * time.Second):
		return
	}
	c := d.conns[i]
	defer c.Close()
	ctx, stop := context.WithCancel(s.ctx)
	defer stop()
	ws.SetReadLimit(int64(maxDevicePacket[i]))
	go func() {
		defer stop()
		var size [4]byte
		for {
			if _, err := io.ReadFull(c, size[:]); err != nil {
				return
			}
			n := binary.LittleEndian.Uint32(size[:])
			if n < 5 || n > uint32(maxDevicePacket[i]) {
				return
			}
			data := make([]byte, n)
			if _, err := io.ReadFull(c, data); err != nil {
				return
			}
			deadline, done := context.WithTimeout(ctx, 20*time.Second)
			err := ws.Write(deadline, websocket.MessageBinary, data)
			done()
			if err != nil {
				return
			}
		}
	}()
	for {
		typ, b, err := ws.Read(ctx)
		if err != nil || typ != websocket.MessageBinary || !deviceInput(i, b) {
			return
		}
		_ = c.SetWriteDeadline(time.Now().Add(10 * time.Second))
		if err := writePacket(c, b); err != nil {
			return
		}
		if i == 1 {
			d.cameraBytes.Add(uint64(len(b)))
		}
	}
}
