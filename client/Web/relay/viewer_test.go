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
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/pion/webrtc/v4"
)

// Synthetic pointer, ordinary and extended key pairs, UTF-16 pair and frame ACKs.
var viewerEvents = [][]byte{
	{1, 0, 0, 0, 5, 0, 6, 0},
	{2, 0, 0, 0, 30, 0, 0, 0},
	{2, 0, 0, 128, 30, 0, 0, 0},
	{2, 0, 0, 1, 75, 0, 0, 0},
	{2, 0, 0, 129, 75, 0, 0, 0},
	{3, 0, 0, 0, 196, 1, 0, 0},
	{3, 0, 0, 128, 196, 1, 0, 0},
	{5, 0, 0, 0, 12, 0, 0, 0},     // Original viewer, no depth estimate.
	{5, 0, 1, 2, 13, 0, 0, 0},     // 513 blocks.
	{5, 0, 255, 255, 14, 0, 0, 0}, // Saturated depth.
}

// Exercise the real inherited FD and process lifetime with an isolated worker.
func TestWorkerProcess(t *testing.T) {
	if os.Args[len(os.Args)-1] != "worker-test" {
		t.Skip("subprocess only")
	}
	fd := os.NewFile(3, "worker-test")
	defer fd.Close()
	read := func() []byte {
		var length uint32
		check(t, binary.Read(fd, binary.LittleEndian, &length))
		if length > 4096 {
			t.Fatal("bad packet length")
		}
		b := make([]byte, length)
		_, err := io.ReadFull(fd, b)
		check(t, err)
		return b
	}
	init := read()
	if len(init) < 8 || !bytes.Equal(init[:6], []byte{0, 7, 0, 5, 208, 2}) || binary.LittleEndian.Uint16(init[6:]) < 1024 {
		t.Fatal("invalid init header")
	}
	fields := bytes.Split(init[8:], []byte{0})
	if len(fields) != 5 || string(fields[0]) != "127.0.0.1" || len(fields[2]) != 43 {
		t.Fatal("invalid credentials")
	}
	for _, want := range viewerEvents {
		if !bytes.Equal(read(), want) {
			t.Fatal("bad input packet")
		}
	}
	check(t, writePacket(fd, bytes.Repeat([]byte{0x25}, chunk*3+1)))
	// A cancelled browser session must close FD 3.
	var b [1]byte
	if _, err := fd.Read(b[:]); err != io.EOF {
		t.Fatal("expected EOF")
	}
}

func viewerBridge(t *testing.T, rtc, public bool) {
	r := fixture(t)
	r.public = public
	if public {
		r.api = nil
	}
	exe, err := os.Executable()
	check(t, err)
	r.workerArgv = []string{exe, "-test.run=^TestWorkerProcess$", "--", "worker-test"}
	defer r.shutdown()
	params := map[string]any{"type": "websocket", "viewer": true, "width": 1279, "height": 720, "hevc": true, "avc": true, "tiles": true}
	post(t, r, "offer", params, 400)
	params["width"] = 1280
	ctx, cancel := context.WithTimeout(t.Context(), 8*time.Second)
	defer cancel()
	var pc *webrtc.PeerConnection
	var dc *webrtc.DataChannel
	open := make(chan struct{})
	incoming := make(chan []byte, 64)
	if rtc {
		pc, err = rtcAPI(true, net.IPv4(127, 0, 0, 1)).NewPeerConnection(webrtc.Configuration{})
		check(t, err)
		defer pc.Close()
		dc, err = pc.CreateDataChannel(viewerChannel, nil)
		check(t, err)
		dc.OnOpen(func() { close(open) })
		dc.OnMessage(func(m webrtc.DataChannelMessage) { incoming <- m.Data })
		desc, err := pc.CreateOffer(nil)
		check(t, err)
		ready := webrtc.GatheringCompletePromise(pc)
		check(t, pc.SetLocalDescription(desc))
		select {
		case <-ready:
		case <-ctx.Done():
			t.Fatal("ICE timeout")
		}
		params["type"] = "offer"
		params["sdp"] = pc.LocalDescription().SDP
	}
	o := post(t, r, "offer", params, 200)
	if o.Session == "" || o.Password != "" || o.Hostname != "" || o.Port != 0 {
		t.Fatal("unexpected viewer bootstrap")
	}
	post(t, r, "offer", params, 409)
	body := map[string]string{"session": o.Session}
	if count := post(t, r, "stats", body, 200).KeyPresses; count == nil || *count != 0 {
		t.Fatal("expected a fresh key counter")
	}
	if rtc {
		check(t, pc.SetRemoteDescription(*o.Answer))
		select {
		case <-open:
		case <-ctx.Done():
			t.Fatal("open timeout")
		}
		for _, evt := range viewerEvents {
			check(t, dc.Send(evt))
		}
	} else {
		ws, _, err := websocket.Dial(ctx, "ws://"+r.origin.Host+"/api/ws", &websocket.DialOptions{HTTPHeader: http.Header{"Origin": []string{r.origin.String()}}})
		check(t, err)
		defer ws.CloseNow()
		check(t, ws.Write(ctx, websocket.MessageText, []byte(o.Session)))
		for _, evt := range viewerEvents {
			check(t, ws.Write(ctx, websocket.MessageBinary, evt))
		}
		go func() {
			for {
				_, data, err := ws.Read(ctx)
				if err != nil {
					return
				}
				incoming <- data
			}
		}()
	}
	var result []byte
	for len(result) < chunk*3+5 {
		select {
		case <-ctx.Done():
			t.Fatal("timeout reading worker stream")
		case data := <-incoming:
			if len(data) > chunk {
				t.Fatal("frame not split")
			}
			result = append(result, data...)
		}
	}
	if binary.LittleEndian.Uint32(result) != chunk*3+1 || !bytes.Equal(result[4:], bytes.Repeat([]byte{0x25}, chunk*3+1)) {
		t.Fatal("bad fragmented stream")
	}
	stats := post(t, r, "stats", body, 200)
	if stats.KeyPresses == nil || *stats.KeyPresses != 3 || stats.TCPTx != uint64(8*len(viewerEvents)) || stats.TCPRx != uint64(len(result)) || stats.UDPRx != 0 {
		t.Fatal("incorrect viewer stats")
	}
	if rtc {
		check(t, dc.Close())
		for r.find(o.Session) != nil {
			select {
			case <-ctx.Done():
				t.Fatal("failed to detect early close")
			case <-time.After(10 * time.Millisecond):
			}
		}
	} else {
		post(t, r, "close", body, 204)
	}
	if public {
		post(t, r, "offer", map[string]string{"type": "websocket"}, 403)
		post(t, r, "offer", params, 200)
	} else {
		post(t, r, "offer", map[string]string{"type": "websocket"}, 200)
	}
}

func TestViewerWebRTC(t *testing.T)    { viewerBridge(t, true, false) }
func TestViewerWebSocket(t *testing.T) { viewerBridge(t, false, false) }

func TestFunnelWebSocket(t *testing.T) { viewerBridge(t, false, true) }

func TestViewerInput(t *testing.T) {
	for _, b := range [][]byte{{}, make([]byte, 8), {7, 0, 0, 0, 0, 0, 0, 0}, {4, 0, 0, 0, 1, 0, 1, 0}} {
		if viewerInput(b) {
			t.Fatal("unsupported input accepted")
		}
	}
	if !viewerInput([]byte{4, 0, 0, 0, 0, 5, 208, 2}) {
		t.Fatal("valid resize rejected")
	}
}

func TestViewerRejectKey(t *testing.T) {
	w := &worker{}
	for _, bad := range [][]byte{
		{2, 0, 0, 2, 30, 0, 0, 0}, // Invalid scan flags.
		{2, 0, 0, 0, 30, 1, 0, 0}, // Scan code outside the permitted range.
		{3, 0, 0, 1, 42, 0, 0, 0}, // Invalid Unicode flags.
	} {
		if w.writeInput(io.Discard, bad) {
			t.Fatal("invalid key event accepted")
		}
	}
	// A short write must not count a delivered press.
	if w.writeInput(shortWriter{}, viewerEvents[1]) || w.keyPresses.Load() != 0 {
		t.Fatal("counted an undelivered key")
	}
}

type shortWriter struct{}

func (shortWriter) Write([]byte) (int, error) { return 0, nil }
