// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/coder/websocket"
)

func TestDeviceSession(t *testing.T) {
	for _, public := range []bool{false, true} {
		r := fixture(t)
		r.public = public
		w, err := newWorker([]string{"test"}, target{}, viewerOffer{Width: 1280, Height: 720, Devices: true, CameraAVC: true})
		check(t, err)
		if w.init[1] != 24 {
			t.Fatal("device flags missing")
		}
		d := w.devices
		peer, err := d.pair(0)
		check(t, err)
		defer peer.Close()
		close(d.ready)
		s := r.reserve("websocket", w, "test")
		defer s.cancel()
		ctx, cancel := context.WithTimeout(t.Context(), 4*time.Second)
		defer cancel()
		dial := func(origin string) (*websocket.Conn, error) {
			c, _, err := websocket.Dial(ctx, "ws://"+r.origin.Host+"/api/devices/audio", &websocket.DialOptions{HTTPHeader: http.Header{"Origin": []string{origin}}})
			return c, err
		}
		if ws, err := dial("http://other.invalid"); err == nil {
			ws.CloseNow()
			t.Fatal("accepted foreign origin")
		}
		open := func(proof string) *websocket.Conn {
			ws, err := dial(r.origin.String())
			check(t, err)
			t.Cleanup(func() { ws.CloseNow() })
			check(t, ws.Write(ctx, websocket.MessageText, []byte(proof)))
			return ws
		}
		if _, _, err := open(secret()).Read(ctx); err == nil {
			t.Fatal("accepted wrong session")
		}
		ws := open(s.id)
		request := []byte{4, 2, 0, 0, 0}
		check(t, writePacket(peer, request))
		_, data, err := ws.Read(ctx)
		check(t, err)
		if !bytes.Equal(data, request) {
			t.Fatal("wrong demand")
		}
		if _, _, err := open(s.id).Read(ctx); err == nil {
			t.Fatal("reused channel")
		}
		packet := []byte{6, 2, 0, 0, 0, 7, 8}
		check(t, ws.Write(ctx, websocket.MessageBinary, packet))
		b := make([]byte, 4+len(packet))
		_, err = io.ReadFull(peer, b)
		check(t, err)
		if int(binary.LittleEndian.Uint32(b)) != len(packet) || !bytes.Equal(b[4:], packet) {
			t.Fatal("wrong audio packet")
		}
		check(t, ws.Write(ctx, websocket.MessageBinary, []byte{37, 0, 0, 0, 0}))
		if _, _, err := ws.Read(ctx); err == nil {
			t.Fatal("clipboard on audio socket")
		}
	}
}

func TestDeviceLimits(t *testing.T) {
	for _, v := range []struct {
		lane int
		op   byte
		size int
		ok   bool
	}{
		{0, 6, 1280, true}, {0, 6, 1281, false}, {0, 1, 5, true}, {0, 7, 6, false}, {0, 4, 5, false},
		{1, 18, 10, true}, {1, 18, 9, false}, {1, 18, maxDevicePacket[1] + 1, false}, {1, 19, 5, true},
		{2, 33, 16, false}, {2, 34, 10, true}, {2, 50, 25, true}, {2, 50, 24, false}, {2, 35, 16, false},
	} {
		b := make([]byte, v.size)
		b[0] = v.op
		if deviceInput(v.lane, b) != v.ok {
			t.Fatalf("lane %d op %d length %d", v.lane, v.op, v.size)
		}
	}
}

func TestLocationBridge(t *testing.T) {
	desktop, backend := t.TempDir(), t.TempDir()
	for _, dir := range []string{desktop, backend} {
		check(t, os.Chmod(dir, 0700))
	}
	socket := filepath.Join(desktop, geoSocket)
	upstream := filepath.Join(backend, geoSocket)
	ln, err := net.ListenUnix("unix", &net.UnixAddr{Net: "unix", Name: upstream})
	check(t, err)
	defer ln.Close()
	check(t, os.Chmod(upstream, 0600))
	closeBridge := forwardLocation(t.Context(), desktop, backend)
	// A second launch must leave the other listener alone, without even
	// connecting to it to check readiness.
	forwardLocation(t.Context(), desktop, backend)()
	check(t, ln.SetDeadline(time.Now().Add(75*time.Millisecond)))
	if c, err := ln.Accept(); err == nil {
		c.Close()
		t.Fatal("unsolicited request")
	}
	check(t, ln.SetDeadline(time.Now().Add(2*time.Second)))
	c, err := net.Dial("unix", socket)
	check(t, err)
	defer c.Close()
	u, err := ln.Accept()
	check(t, err)
	check(t, writeFull(u, []byte("synthetic\n")))
	u.Close()
	b, err := io.ReadAll(c)
	check(t, err)
	if string(b) != "synthetic\n" {
		t.Fatal("missing response")
	}
	c2, err := net.Dial("unix", socket)
	check(t, err)
	u2, err := ln.Accept()
	check(t, err)
	defer u2.Close()
	c2.Close()
	check(t, u2.SetDeadline(time.Now().Add(2*time.Second)))
	if n, err := u2.Read(make([]byte, 1)); n != 0 || err != io.EOF {
		t.Fatal("pending request was not cancelled")
	}
	closeBridge()
	if _, err := os.Lstat(socket); !os.IsNotExist(err) {
		t.Fatal("leaked socket")
	}
	check(t, os.WriteFile(socket, []byte("reserved"), 0600))
	forwardLocation(t.Context(), desktop, backend)()
	if b, _ := os.ReadFile(socket); string(b) != "reserved" {
		t.Fatal("replaced existing path")
	}
}
