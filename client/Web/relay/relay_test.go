// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"cmp"
	"context"
	"encoding/json"
	"io"
	"log"
	"net"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"os/user"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/pion/webrtc/v4"
)

func check(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

// A real peer talks to a loopback TCP/UDP echo backend. No desktop, tailnet,
// systemd service, RDP credentials or Internet access is needed.
func fixture(t *testing.T) *relay {
	t.Helper()
	// The ephemeral TCP port can already be occupied by a UDP socket.
	var l net.Listener
	var u net.PacketConn
	var err error
	for range 16 {
		l, err = net.Listen("tcp4", "127.0.0.1:0")
		check(t, err)
		u, err = net.ListenPacket("udp4", l.Addr().String())
		if err == nil {
			break
		}
		l.Close()
	}
	check(t, err)
	t.Cleanup(func() { l.Close(); u.Close() })
	go func() {
		for {
			c, err := l.Accept()
			if err != nil {
				return
			}
			go func() { defer c.Close(); io.Copy(c, c) }()
		}
	}()
	go func() {
		buf := make([]byte, 4096)
		for {
			n, addr, err := u.ReadFrom(buf)
			if err != nil {
				return
			}
			_, _ = u.WriteTo(buf[:n], addr)
		}
	}()
	dir := t.TempDir()
	check(t, os.WriteFile(filepath.Join(dir, "index.html"), []byte("page"), 0600))
	root, err := os.OpenRoot(dir)
	check(t, err)
	t.Cleanup(func() { root.Close() })
	r := &relay{ctx: t.Context(), token: secret(), api: rtcAPI(true, net.IPv4(127, 0, 0, 1)), assets: root, backend: target{runtime: dir, Hostname: "localhost", Port: l.Addr().(*net.TCPAddr).Port, Password: secret()}}
	server := httptest.NewUnstartedServer(r)
	r.origin = &url.URL{Scheme: "http", Host: server.Listener.Addr().String()}
	server.Start()
	t.Cleanup(server.Close)
	return r
}

type response struct {
	target
	Session                    string
	Answer                     *webrtc.SessionDescription
	TCPRx, TCPTx, UDPRx, UDPTx uint64
	KeyPresses                 *uint64 `json:"key_presses"`
	UDPCamera                  *uint64 `json:"udp_camera"`
	UDPGfx                     *uint64 `json:"udp_gfx"`
	RDPTransport               string  `json:"rdp_transport"`
	CaptureWidth               uint32  `json:"capture_width"`
	RequestedWidth             uint32  `json:"requested_width"`
	DynamicReason              string  `json:"dynamic_reason"`
}

func post(t *testing.T, r *relay, path string, body any, want int) response {
	t.Helper()
	b, err := json.Marshal(body)
	check(t, err)
	req, err := http.NewRequestWithContext(t.Context(), "POST", r.origin.String()+"/api/"+path, bytes.NewReader(b))
	check(t, err)
	req.Header.Set("Authorization", "Bearer "+r.token)
	req.Header.Set("Origin", r.origin.String())
	res, err := http.DefaultClient.Do(req)
	check(t, err)
	defer res.Body.Close()
	if res.StatusCode != want {
		t.Fatalf("POST %s got %d, want %d", path, res.StatusCode, want)
	}
	var out response
	if want == 200 {
		check(t, json.NewDecoder(res.Body).Decode(&out))
	}
	return out
}

func TestPrivateSession(t *testing.T) {
	r := fixture(t)
	for _, tc := range []struct {
		origin, token, path string
		code                int
	}{
		{"", "", "/", 200}, {"", "", "/api/offer", 401}, {"https://other.invalid", r.token, "/api/offer", 403},
		{"", "", "/api/ws", 403}, {"", "", "/not-a-file", 404},
	} {
		req := httptest.NewRequest("GET", r.origin.String()+tc.path, nil)
		if tc.path == "/api/offer" {
			req.Method = "POST"
		}
		req.Header.Set("Origin", tc.origin)
		req.Header.Set("Authorization", "Bearer "+tc.token)
		w := httptest.NewRecorder()
		r.ServeHTTP(w, req)
		if w.Code != tc.code || w.Header().Get("Cross-Origin-Embedder-Policy") != "require-corp" || w.Header().Get("Cross-Origin-Opener-Policy") != "same-origin" || strings.Contains(w.Body.String(), r.backend.Password) {
			t.Errorf("unprotected %s: %d", tc.path, w.Code)
		}
	}
	offer := map[string]string{"type": "websocket"}
	first := post(t, r, "offer", offer, 200)
	if first.Password != r.backend.Password || first.Session == "" {
		t.Fatal("missing bootstrap")
	}
	post(t, r, "offer", offer, 409)
	post(t, r, "close", map[string]string{"session": "wrong"}, 204)
	post(t, r, "offer", offer, 409)
	post(t, r, "close", map[string]string{"session": first.Session}, 204)
	post(t, r, "offer", map[string]string{"type": "offer", "sdp": "invalid"}, 502)
	next := post(t, r, "offer", offer, 200)
	if next.Session == first.Session {
		t.Fatal("session was reused")
	}
}

func TestWebSocket(t *testing.T) {
	r := fixture(t)
	o := post(t, r, "offer", map[string]string{"type": "websocket"}, 200)
	ctx, cancel := context.WithTimeout(t.Context(), 6*time.Second)
	defer cancel()
	ws, _, err := websocket.Dial(ctx, "ws://"+r.origin.Host+"/api/ws", &websocket.DialOptions{HTTPHeader: http.Header{"Origin": []string{r.origin.String()}}})
	check(t, err)
	defer ws.CloseNow()
	check(t, ws.Write(ctx, websocket.MessageText, []byte(o.Session)))
	payload := bytes.Repeat([]byte{0, 1, 2, 3}, chunk)
	check(t, ws.Write(ctx, websocket.MessageBinary, payload))
	var output []byte
	for len(output) < len(payload) {
		typ, data, err := ws.Read(ctx)
		check(t, err)
		if typ != websocket.MessageBinary {
			t.Fatal("nonbinary data")
		}
		output = append(output, data...)
	}
	if !bytes.Equal(payload, output) {
		t.Fatal("stream corrupted")
	}
	post(t, r, "close", map[string]string{"session": o.Session}, 204)
	if _, _, err = ws.Read(ctx); err == nil || ctx.Err() != nil {
		t.Fatal("websocket was not closed")
	}
}

func TestWebRTC(t *testing.T) {
	r := fixture(t)
	pc, err := rtcAPI(true, net.IPv4(127, 0, 0, 1)).NewPeerConnection(webrtc.Configuration{})
	check(t, err)
	defer pc.Close()
	zero, ordered := uint16(0), false
	tcp, err := pc.CreateDataChannel("rdp", nil)
	check(t, err)
	udp, err := pc.CreateDataChannel("rdp-udp", &webrtc.DataChannelInit{Ordered: &ordered, MaxRetransmits: &zero})
	check(t, err)
	opened := make(chan bool, 2)
	recvTCP := make(chan []byte, 128)
	recvUDP := make(chan []byte, 2)
	tcp.OnOpen(func() { opened <- true })
	udp.OnOpen(func() { opened <- true })
	tcp.OnMessage(func(m webrtc.DataChannelMessage) { recvTCP <- m.Data })
	udp.OnMessage(func(m webrtc.DataChannelMessage) { recvUDP <- m.Data })
	desc, err := pc.CreateOffer(nil)
	check(t, err)
	ready := webrtc.GatheringCompletePromise(pc)
	check(t, pc.SetLocalDescription(desc))
	deadline := time.After(12 * time.Second)
	select {
	case <-deadline:
		t.Fatal("ICE timeout")
	case <-ready:
	}
	o := post(t, r, "offer", pc.LocalDescription(), 200)
	check(t, pc.SetRemoteDescription(*o.Answer))
	for range 2 {
		select {
		case <-deadline:
			t.Fatal("open timeout")
		case <-opened:
		}
	}
	datagram := bytes.Repeat([]byte{7}, 1200)
	check(t, udp.Send(datagram))
	select {
	case <-deadline:
		t.Fatal("no UDP")
	case b := <-recvUDP:
		if !bytes.Equal(b, datagram) {
			t.Fatal("UDP corrupted")
		}
	}
	var tx, rx []byte
	for i := range 28 {
		buf := bytes.Repeat([]byte{byte(i)}, chunk)
		tx = append(tx, buf...)
		check(t, tcp.Send(buf))
	}
	for len(rx) < len(tx) {
		select {
		case <-deadline:
			t.Fatalf("stream timeout after %d bytes", len(rx))
		case b := <-recvTCP:
			rx = append(rx, b...)
		}
	}
	if !bytes.Equal(tx, rx) {
		t.Fatal("stream corrupted")
	}
	body := map[string]string{"session": o.Session}
	stats := post(t, r, "stats", body, 200)
	if stats.KeyPresses != nil || int(stats.TCPRx) != len(tx) || stats.TCPTx != stats.TCPRx || int(stats.UDPTx) != len(datagram) || stats.UDPRx != stats.UDPTx {
		t.Fatal("invalid counters")
	}
	post(t, r, "close", body, 204)
	post(t, r, "stats", body, 410)
}

func TestLoopbackUDP(t *testing.T) {
	server, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	check(t, err)
	defer server.Close()
	receiveBuffer := func(c *net.UDPConn) int {
		t.Helper()
		raw, err := c.SyscallConn()
		check(t, err)
		var size int
		check(t, raw.Control(func(fd uintptr) {
			size, err = syscall.GetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RCVBUF)
		}))
		check(t, err)
		return size
	}
	// Compare with the same request on this kernel, including any sysctl cap.
	check(t, server.SetReadBuffer(2<<20))
	want := receiveBuffer(server)
	raw, err := server.SyscallConn()
	check(t, err)
	check(t, raw.Control(func(fd uintptr) {
		err = syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RXQ_OVFL, 1)
	}))
	supported := err == nil
	for _, level := range []logLevel{normal, logWarn, logInfo, logDebug} {
		t.Run(cmp.Or(levels[level], "normal"), func(t *testing.T) {
			s := &session{ctx: t.Context(), console: console{level: level}, addr: server.LocalAddr().String(), started: time.Now()}
			conn, err := s.dial("udp4")
			check(t, err)
			defer conn.Close()
			if level < logInfo || !supported {
				udp, ok := conn.(*net.UDPConn)
				if !ok || receiveBuffer(udp) != want || !strings.Contains(s.summary(), "udp_loopback_drops=unavailable") {
					t.Fatal("expected plain UDP with the native receive buffer")
				}
				return
			}
			udp, ok := conn.(*monitoredUDP)
			if !ok || receiveBuffer(udp.UDPConn) != want || udp.drops.Load() != 0 {
				t.Fatal("expected UDP drop monitoring with the native receive buffer")
			}
			// Force a real overflow before reading. A later datagram must
			// carry the cumulative drop count, with its payload unchanged.
			check(t, udp.SetReadBuffer(1024))
			check(t, udp.SetReadDeadline(time.Now().Add(3*time.Second)))
			remote := udp.LocalAddr().(*net.UDPAddr)
			data := bytes.Repeat([]byte{7}, 1132)
			for range 128 {
				_, err = server.WriteToUDP(data, remote)
				check(t, err)
			}
			buf := make([]byte, 2048)
			for range 129 {
				n, err := conn.Read(buf)
				check(t, err)
				if n == 1 && buf[0] == 42 {
					drops := udp.drops.Load()
					if drops == 0 || !strings.Contains(s.summary(), "udp_loopback_drops="+strconv.Itoa(int(drops))+" ") {
						t.Fatal("missing loopback drop count")
					}
					return
				}
				if !bytes.Equal(buf[:n], data) {
					t.Fatal("corrupt datagram")
				}
				_, err = server.WriteToUDP([]byte{42}, remote)
				check(t, err)
			}
			t.Fatal("no post-overflow datagram")
		})
	}
}

func TestLockAndServeConflicts(t *testing.T) {
	dir := t.TempDir()
	check(t, os.Chmod(dir, 0700))
	f, err := claimLayout(dir)
	check(t, err)
	if _, err = claimLayout(dir); err == nil {
		t.Fatal("second layout lock succeeded")
	}
	check(t, f.Close())
	check(t, os.WriteFile(filepath.Join(dir, layout), nil, 0600))
	if _, err = claimLayout(dir); err == nil {
		t.Fatal("pending recovery ignored")
	}
	for _, sample := range []string{`{"TCP":{"7443":{}}}`, `{"Foreground":{"abc":{"Web":{"host:7443":{}}}}}`, `{"AllowFunnel":{"host:7443":true}}`} {
		var c serveConfig
		check(t, json.Unmarshal([]byte(sample), &c))
		if !c.busy(servePort) {
			t.Fatal("missed Serve conflict")
		}
	}
}

func TestShadowUDPStats(t *testing.T) {
	r := fixture(t)
	var output bytes.Buffer
	r.console.logger = log.New(&output, "", 0)
	o := post(t, r, "offer", map[string]string{"type": "websocket", "browser": "safari", "os": "ipados"}, 200)
	r.find(o.Session).opened.Store(true)
	request := map[string]string{"session": o.Session}
	if post(t, r, "stats", request, 200).UDPGfx != nil {
		t.Fatal("absence of data reported as UDP")
	}
	name := filepath.Join(r.backend.runtime, "freerdp-shadow-control.sock")
	c, err := net.ListenUnixgram("unixgram", &net.UnixAddr{Name: name, Net: "unixgram"})
	check(t, err)
	defer c.Close()
	check(t, os.Chmod(name, 0600))
	go func() {
		buf := make([]byte, 64)
		n, from, err := c.ReadFromUnix(buf)
		if err == nil && string(buf[:n]) == "status" {
			c.WriteToUnix([]byte(`{"transport":"UDP","udp_ready":true,"udp_sent":9876543210,"udp_gfx":4981237654,"udp_camera":108,"hardware":true,"codec":"HEVC420","requested_width":2752,"requested_height":1792,"capture_width":3840,"capture_height":2160,"dynamic_exact":false,"dynamic_reason":"provider_rejected"}`), from)
		}
	}()
	stats := post(t, r, "stats", request, 200)
	if output.String() != "Connected · Safari on iPadOS · WebSocket · RDP over TCP · HEVC (hardware encoder)\n" {
		t.Fatalf("unexpected connection message %q", output.String())
	}
	if stats.CaptureWidth != 3840 || stats.RequestedWidth != 2752 || stats.DynamicReason != "provider_rejected" {
		t.Fatal("lost actual capture geometry on fallback")
	}
	if stats.RDPTransport != "UDP" || stats.UDPGfx == nil || *stats.UDPGfx != 4981237654 || stats.UDPRx != 0 || stats.UDPCamera == nil || *stats.UDPCamera != 108 {
		t.Fatal("RDP graphics bytes must come from the shadow control socket")
	}
}

func TestPrecompressedWASM(t *testing.T) {
	r := fixture(t)
	for _, suffix := range []string{"", ".br", ".gz"} {
		check(t, os.WriteFile(filepath.Join(r.assets.Name(), "client.wasm"+suffix), []byte("wasm"+suffix), 0600))
	}
	for _, tc := range []struct{ accept, encoding, suffix string }{
		{"gzip, deflate, br", "br", ".br"}, {"gzip;q=0.8, br;q=0.3", "gzip", ".gz"}, {"gzip;q=0, br;q=0", "", ""}, {"gzip, br;q=0", "gzip", ".gz"}, {"identity", "", ""},
	} {
		req := httptest.NewRequest("GET", r.origin.String()+"/client.wasm", nil)
		req.Header.Set("Accept-Encoding", tc.accept)
		w := httptest.NewRecorder()
		r.ServeHTTP(w, req)
		if w.Code != 200 || w.Header().Get("Content-Encoding") != tc.encoding || w.Header().Get("Content-Type") != "application/wasm" || w.Header().Get("Vary") != "Accept-Encoding" || w.Body.String() != "wasm"+tc.suffix {
			t.Fatalf("bad representation for %q: %d %v", tc.accept, w.Code, w.Header())
		}
	}
}

func TestServeMapping(t *testing.T) {
	var c serveConfig
	check(t, json.Unmarshal([]byte(`{"Foreground":{"id":{"TCP":{"7443":{"HTTPS":true}},"Web":{"host:7443":{"Handlers":{"/":{"Proxy":"http://127.0.0.1:10500/"}}}}}}}`), &c))
	if !c.pointsTo("host:7443", "http://127.0.0.1:10500", false) || c.pointsTo("host:7443", "http://127.0.0.1:11000", false) {
		t.Fatal("wrong foreground target")
	}
}

func TestDesktopIdentity(t *testing.T) {
	r := fixture(t)
	account, err := user.Current()
	check(t, err)
	host, err := os.Hostname()
	check(t, err)
	for _, public := range []bool{false, true} {
		r.public = public
		for _, tc := range []struct {
			method, token, origin string
			want                  int
		}{
			{"GET", r.token, r.origin.String(), 401}, {"POST", "", r.origin.String(), 401},
			{"POST", "wrong", r.origin.String(), 401}, {"POST", r.token, "https://wrong.invalid", 403},
			{"POST", r.token, r.origin.String(), 200},
		} {
			req := httptest.NewRequest(tc.method, r.origin.String()+"/api/desktop", nil)
			req.Header.Set("Authorization", "Bearer "+tc.token)
			req.Header.Set("Origin", tc.origin)
			w := httptest.NewRecorder()
			r.ServeHTTP(w, req)
			if w.Code != tc.want || w.Header().Get("Cache-Control") != "no-store" || r.current != nil {
				t.Fatalf("unexpected identity response %d or session side effect", w.Code)
			}
			var got map[string]string
			err := json.Unmarshal(w.Body.Bytes(), &got)
			if tc.want == 200 {
				check(t, err)
				if len(got) != 2 || got["host"] != host || got["user"] != account.Username {
					t.Error("wrong identity or extra fields")
				}
			} else if got != nil {
				t.Error("disclosed identity without an authorized request")
			}
		}
	}
}
