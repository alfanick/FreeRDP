// SPDX-License-Identifier: Apache-2.0

// One authorized browser and one preselected loopback shadow. The browser
// runs FreeRDP in WASM, or delegates RDP to a local worker in viewer mode.
package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/user"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/coder/websocket"
	"github.com/pion/webrtc/v4"
)

const chunk = 16 << 10

type target struct {
	runtime  string
	Hostname string `json:"hostname"`
	Port     int    `json:"port"`
	Username string `json:"username"`
	Password string `json:"password"`
	SHA256   string `json:"sha256"`
}

func (t target) addr() string { return net.JoinHostPort("127.0.0.1", strconv.Itoa(t.Port)) }

func secret() string {
	b := make([]byte, 32)
	rand.Read(b)
	return base64.RawURLEncoding.EncodeToString(b)
}

func equal(a, b string) bool {
	return b != "" && subtle.ConstantTimeCompare([]byte(a), []byte(b)) == 1
}

// A single budget covers all origins and endpoints of this share. Serve and
// Funnel proxy requests over loopback, so a per-address limit is unreliable.
// Each failure delays a full refill by five seconds. Success neither consumes
// the budget nor resets it. No client data is stored.
const (
	guessBurst    = 8
	guessInterval = 5 * time.Second
)

type guessBudget struct {
	mu     sync.Mutex
	fullAt time.Time
}

type relay struct {
	direct     *directEndpoint
	console    console
	public     bool
	pendingWS  atomic.Int32
	ctx        context.Context
	origin     *url.URL
	token      string
	guesses    guessBudget
	backend    target
	workerArgv []string
	assets     *os.Root
	api        *webrtc.API
	mu         sync.Mutex
	current    *session
}

type session struct {
	console                    console
	device                     string
	ctx                        context.Context
	cancel                     context.CancelFunc
	id, transport              string
	started                    time.Time
	addr                       string
	worker                     *worker
	opened, tcp, udp           atomic.Bool
	tcpRx, tcpTx, udpRx, udpTx atomic.Uint64
	lastLayout                 atomic.Value
	diag                       diagnostics
	delivery                   delivery
	sctp                       atomic.Pointer[webrtc.SCTPTransport]
	streamDC, datagramDC       atomic.Pointer[webrtc.DataChannel]
}

func (r *relay) reserve(kind string, native *worker, device string) *session {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.ctx.Err() != nil || r.current != nil && r.current.ctx.Err() == nil {
		return nil
	}
	if r.current != nil {
		r.current.worker.wait()
	}
	ctx, cancel := context.WithCancel(r.ctx)
	s := &session{ctx: ctx, cancel: cancel, id: secret(), transport: kind, started: time.Now(),
		addr: r.backend.addr(), worker: native, device: device, console: r.console}
	if native != nil {
		native.console = r.console
	}
	s.console.printf(logTrace, "Opening %s session over %s", s.mode(), kind)
	r.current = s
	timer := time.AfterFunc(30*time.Second, func() {
		if !s.opened.Load() {
			s.stop("open-timeout")
		}
	})
	context.AfterFunc(ctx, func() { timer.Stop(); s.report() })
	return s
}

func (r *relay) find(id string) *session {
	r.mu.Lock()
	defer r.mu.Unlock()
	if s := r.current; s != nil && equal(id, s.id) && s.ctx.Err() == nil {
		return s
	}
	return nil
}

func (r *relay) authorize(req *http.Request) int {
	candidate, ok := strings.CutPrefix(req.Header.Get("Authorization"), "Bearer ")
	if req.Method != http.MethodPost || !ok || candidate == "" || len(candidate) > 128 || r.token == "" {
		return http.StatusUnauthorized
	}

	// A connected viewer proves possession of a separate 256-bit session ID.
	// Keep its stats, close and diagnostics available through a flood.
	active := false
	switch req.URL.Path {
	case "/api/stats", "/api/close", "/api/diagnostic":
		if id := req.Header.Get("X-RDP-Session"); id != "" {
			active = r.find(id) != nil
		}
	}

	// Check budget before comparing the phrase and charge any failure under
	// the same lock. A rejected request never advances the refill deadline.
	b := &r.guesses
	b.mu.Lock()
	defer b.mu.Unlock()
	now := time.Now()
	if !active && b.fullAt.Sub(now) > (guessBurst-1)*guessInterval {
		return http.StatusTooManyRequests
	}
	got, want := sha256.Sum256([]byte(candidate)), sha256.Sum256([]byte(r.token))
	if subtle.ConstantTimeCompare(got[:], want[:]) == 1 {
		return http.StatusOK
	}
	if !active {
		if b.fullAt.Before(now) {
			b.fullAt = now
		}
		b.fullAt = b.fullAt.Add(guessInterval)
	}
	return http.StatusUnauthorized
}

func (r *relay) ServeHTTP(w http.ResponseWriter, req *http.Request) {
	h := w.Header()
	h.Set("Cache-Control", "no-store")
	if r.public {
		h.Set("X-Robots-Tag", "noindex, nofollow")
	}
	if r.ctx.Err() != nil {
		http.Error(w, "link expired", http.StatusGone)
		return
	}
	h.Set("Referrer-Policy", "no-referrer")
	h.Set("Cross-Origin-Opener-Policy", "same-origin")
	h.Set("Cross-Origin-Embedder-Policy", "require-corp")
	h.Set("Cross-Origin-Resource-Policy", "same-origin")
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("Permissions-Policy", "microphone=(self), camera=(self), geolocation=(self), clipboard-read=(self), clipboard-write=(self)")
	origin := r.requestOrigin(req.Host)
	if origin == nil {
		http.Error(w, "wrong host", http.StatusForbidden)
		return
	}
	h.Set("Content-Security-Policy", "default-src 'none'; base-uri 'none'; frame-ancestors 'none'; script-src 'self' 'wasm-unsafe-eval'; worker-src 'self' blob:; style-src 'self' 'unsafe-inline'; media-src 'self' blob:; img-src 'self' data: blob:; connect-src 'self' "+strings.Replace(origin.String(), "http", "ws", 1))
	if got := req.Header.Get("Origin"); got != "" && got != origin.String() {
		http.Error(w, "wrong origin", http.StatusForbidden)
		return
	}
	path := req.URL.Path
	if !strings.HasPrefix(path, "/api/") {
		if req.Method != http.MethodGet && req.Method != http.MethodHead {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		name := strings.TrimPrefix(path, "/")
		if name == "" {
			name = "index.html"
		}
		if strings.HasPrefix(name, ".") || strings.Contains(name, "/") {
			http.NotFound(w, req)
			return
		}
		if r.public {
			switch name {
			case "devices.js", "devices.css", "audio.js", "audio-worklet.js", "camera.js", "clipboard.js", "clipboard.css", "opus.wasm", "opus-LICENSE.txt", "index.html", "client.js", "viewer.js", "input.js", "keys.js", "keys.css", "relay.js", "viewport.js", "color.js", "style.css", "tiles.js", "tiles.wasm":
			default:
				http.NotFound(w, req)
				return
			}
		}
		f, err := r.assets.Open(name)
		if err != nil {
			http.NotFound(w, req)
			return
		}
		defer f.Close()
		st, err := f.Stat()
		if err != nil || !st.Mode().IsRegular() {
			http.NotFound(w, req)
			return
		}
		if strings.HasSuffix(name, ".wasm") {
			h.Set("Content-Type", "application/wasm")
		}
		h.Set("Vary", "Accept-Encoding")
		for _, encoding := range encodings(req.Header.Get("Accept-Encoding")) {
			suffix := ".br"
			if encoding == "gzip" {
				suffix = ".gz"
			}
			packed, err := r.assets.Open(name + suffix)
			if err != nil {
				continue
			}
			defer packed.Close()
			info, err := packed.Stat()
			if err != nil || !info.Mode().IsRegular() || info.ModTime().Before(st.ModTime()) {
				continue
			}
			h.Set("Content-Encoding", encoding)
			f = packed
			break
		}
		http.ServeContent(w, req, name, st.ModTime(), f)
		return
	}
	if name, ok := strings.CutPrefix(path, "/api/devices/"); ok {
		r.deviceSocket(w, req, name)
		return
	}
	if path == "/api/ws" {
		if req.Header.Get("Origin") != origin.String() {
			w.WriteHeader(http.StatusForbidden)
			return
		}
		if r.public {
			// Upgrade only after a protected viewer offer and bound the number
			// of simultaneous first-message challenges.
			r.mu.Lock()
			s := r.current
			r.mu.Unlock()
			if s == nil || s.ctx.Err() != nil || s.worker == nil || s.transport != "websocket" || s.tcp.Load() {
				w.WriteHeader(http.StatusForbidden)
				return
			}
			defer r.pendingWS.Add(-1)
			if r.pendingWS.Add(1) > 4 {
				w.WriteHeader(http.StatusTooManyRequests)
				return
			}
		}
		r.websocket(w, req)
		return
	}
	if code := r.authorize(req); code != http.StatusOK {
		message := "missing or expired access link"
		if code == http.StatusTooManyRequests {
			h.Set("Retry-After", strconv.Itoa(int(guessInterval/time.Second)))
			message = "too many attempts, retry later"
		}
		http.Error(w, message, code)
		return
	}
	if path == "/api/desktop" {
		// This identifies the shared desktop, not Shadow's temporary
		// loopback account. Return it only after the access check above.
		login, err := user.Current()
		host, hostErr := os.Hostname()
		if err != nil || hostErr != nil {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		h.Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]string{"user": login.Username, "host": host})
		return
	}
	if path == "/api/diagnostic" {
		r.diagnostic(w, req)
		return
	}
	var msg struct {
		viewerOffer
		browserSample
		Type    string `json:"type"`
		SDP     string `json:"sdp"`
		Session string `json:"session"`
		Browser string `json:"browser"`
		OS      string `json:"os"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, req.Body, 64<<10)).Decode(&msg); err != nil {
		http.Error(w, "invalid request", http.StatusBadRequest)
		return
	}
	if path == "/api/offer" {
		if r.public && (!msg.Viewer || msg.Type != "websocket" || msg.SDP != "") {
			http.Error(w, "This link requires the native WebSocket viewer", http.StatusForbidden)
			return
		}
		kind := "websocket"
		if msg.Type == "offer" && msg.SDP != "" {
			kind = "webrtc"
		} else if msg.Type != "websocket" {
			http.Error(w, "expected offer or websocket", http.StatusBadRequest)
			return
		}
		var native *worker
		var credentials *target
		if msg.Viewer {
			var err error
			native, err = newWorker(r.workerArgv, r.backend, msg.viewerOffer)
			if err != nil {
				http.Error(w, err.Error(), http.StatusBadRequest)
				return
			}
			if st, err := os.Stat(native.argv[0]); err != nil || !st.Mode().IsRegular() || st.Mode().Perm()&0111 == 0 {
				http.Error(w, "native viewer worker unavailable", http.StatusServiceUnavailable)
				return
			}
		} else {
			credentials = &r.backend
		}
		s := r.reserve(kind, native, clientLabel(req.UserAgent(), msg.Browser, msg.OS))
		if s == nil {
			http.Error(w, "session already in use", http.StatusConflict)
			return
		}
		var answer *webrtc.SessionDescription
		if kind == "webrtc" {
			answer = r.answer(req.Context(), s, msg.SDP)
			if answer == nil {
				s.stop("rtc-offer")
				http.Error(w, "unable to establish WebRTC", http.StatusBadGateway)
				return
			}
		}
		h.Set("Content-Type", "application/json")
		if err := json.NewEncoder(w).Encode(struct {
			*target
			Session  string                     `json:"session"`
			Answer   *webrtc.SessionDescription `json:"answer,omitempty"`
			Devices  bool                       `json:"devices,omitempty"`
			LogLevel string                     `json:"log_level,omitempty"`
			WebRTC   bool                       `json:"webrtc,omitempty"`
		}{
			target: credentials, Session: s.id, Answer: answer,
			Devices: msg.Devices, LogLevel: levels[r.console.level],
			WebRTC: !r.public && r.api != nil && msg.Viewer && kind == "websocket",
		}); err != nil {
			s.stop("offer-response")
		}
		return
	}
	s := r.find(msg.Session)
	switch path {
	case "/api/close":
		if s != nil {
			s.stop("api-close")
		}
		w.WriteHeader(http.StatusNoContent)
	case "/api/stats":
		if s == nil {
			http.Error(w, "session closed", http.StatusGone)
			return
		}
		h.Set("Content-Type", "application/json")
		start := time.Now()
		stats := map[string]any{
			"viewer": s.worker != nil, "transport": s.transport, "uptime": int(time.Since(s.started).Seconds()),
			"tcpRx": s.tcpRx.Load(), "tcpTx": s.tcpTx.Load(), "udpRx": s.udpRx.Load(), "udpTx": s.udpTx.Load(),
		}
		if s.worker != nil {
			stats["key_presses"] = s.worker.keyPresses.Load()
			if d := s.worker.devices; d != nil {
				stats["camera_upload_bytes"] = d.cameraBytes.Load()
			}
		}
		if status := s.measure(r.backend.runtime, msg.browserSample, stats); status != nil {
			s.announce(status)
			if s.console.level >= logInfo {
				s.sample(status)
			}
			// A perfectly sized GFX canvas can still be showing a scaled
			// fallback. Report the source and target once per layout change.
			// Shadow publishes the request before changing the capture area.
			// Don't attribute the previous exact result to the new dimensions.
			if string(status["dynamic_exact"]) == "true" &&
				(string(status["requested_width"]) != string(status["capture_width"]) ||
					string(status["requested_height"]) != string(status["capture_height"])) {
				status["dynamic_exact"] = json.RawMessage("false")
				status["dynamic_reason"] = json.RawMessage(`"resizing"`)
			}
			if s.console.level >= logDebug && len(status["requested_width"]) != 0 && len(status["capture_width"]) != 0 {
				layout := fmt.Sprintf("%dx%d, capture %dx%d, exact=%t",
					number(status, "requested_width"), number(status, "requested_height"),
					number(status, "capture_width"), number(status, "capture_height"), string(status["dynamic_exact"]) == "true")
				if s.lastLayout.Swap(layout) != layout {
					s.console.printf(logDebug, "Display request %s", layout)
				}
			}
			// Count real RDP graphics bytes only. A browser-side datagram or
			// a successful UDP handshake doesn't establish graphics routing.
			for _, key := range []string{"transport", "udp_gfx", "udp_ready", "udp_media", "udp_camera", "udp_mic", "udp_speaker",
				"negotiated_codec", "codec", "hardware", "encoder", "fps", "rtt_ms", "target_kbps", "ack_ms",
				"relay_live", "relay_rtt_ms", "filter_rtt_ms", "filter_kbps", "safe_kbps", "forecast_ms", "confidence_pct", "pressure",
				"relay_sctp_ms", "relay_cwnd", "relay_rwnd", "relay_buffered", "relay_limited",
				"capture_width", "capture_height", "requested_width", "requested_height", "dynamic_exact", "dynamic_reason", "resize_ms"} {
				if v, ok := status[key]; ok {
					if key == "transport" {
						key = "rdp_transport"
					}
					stats[key] = v
				}
			}
		}
		stats["probe_ms"] = time.Since(start).Milliseconds()
		_ = json.NewEncoder(w).Encode(stats)
	default:
		http.NotFound(w, req)
	}
}

// A WebSocket API cannot set Authorization. The first text message proves
// possession of the one-use session key without writing it to access logs.
func (r *relay) websocket(w http.ResponseWriter, req *http.Request) {
	ws, err := websocket.Accept(w, req, nil)
	if err != nil {
		return
	}
	defer ws.CloseNow()
	ws.SetReadLimit(128)
	ctx, cancel := context.WithTimeout(req.Context(), 5*time.Second)
	typ, data, err := ws.Read(ctx)
	cancel()
	if err != nil || typ != websocket.MessageText {
		return
	}
	s := r.find(string(data))
	if s == nil || s.transport != "websocket" || !s.tcp.CompareAndSwap(false, true) {
		return
	}
	defer s.cancel()
	if s.worker != nil {
		ws.SetReadLimit(8)
	} else {
		ws.SetReadLimit(64 << 10)
	}
	c, err := s.dial("tcp4")
	if err != nil {
		s.note(false, failure("backend-dial", err))
		return
	}
	s.opened.Store(true)
	s.console.printf(logTrace, "WebSocket stream open")
	go s.pump(c, false, func(b []byte) error {
		deadline, cancel := context.WithTimeout(s.ctx, 10*time.Second)
		defer cancel()
		return ws.Write(deadline, websocket.MessageBinary, b)
	})
	for {
		typ, b, err := ws.Read(s.ctx)
		if err != nil {
			s.note(false, failure("ws-read", err))
			return
		}
		if typ != websocket.MessageBinary {
			s.note(false, "ws-nonbinary")
			return
		}
		if !s.write(c, b, false) {
			return
		}
	}
}

func (s *session) dial(network string) (net.Conn, error) {
	if s.worker != nil {
		return s.worker.start(s.ctx)
	}
	dialer := net.Dialer{Timeout: 3 * time.Second}
	c, err := dialer.DialContext(s.ctx, network, s.addr)
	if err == nil {
		if udp, ok := c.(*net.UDPConn); ok {
			// Match native FreeRDP's receive buffer for redraw bursts while
			// SCTP drains. Linux may clamp the request to rmem_max.
			_ = udp.SetReadBuffer(2 << 20)
			if s.console.level >= logInfo {
				c = s.monitorLoopback(udp)
			}
		}
		context.AfterFunc(s.ctx, func() { c.Close() })
	}
	return c, err
}

type monitoredUDP struct {
	*net.UDPConn
	drops *atomic.Uint32
}

func (s *session) monitorLoopback(c *net.UDPConn) net.Conn {
	raw, err := c.SyscallConn()
	if err != nil {
		return c
	}
	enabled := false
	if raw.Control(func(fd uintptr) {
		enabled = syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RXQ_OVFL, 1) == nil
	}) != nil || !enabled {
		return c
	}
	drops := new(atomic.Uint32)
	s.diag.mu.Lock()
	s.diag.loopbackDrops = drops
	s.diag.mu.Unlock()
	return &monitoredUDP{c, drops}
}

// Linux reports the cumulative socket drop count on a subsequent datagram.
// This measures only Shadow → relay queue loss, not losses on the browser link.
func (c *monitoredUDP) Read(b []byte) (int, error) {
	var oob [syscall.SizeofCmsghdr + 8]byte // one uint32 plus alignment
	n, size, flags, _, err := c.ReadMsgUDPAddrPort(b, oob[:])
	if size > 0 && flags&syscall.MSG_CTRUNC == 0 {
		messages, _ := syscall.ParseSocketControlMessage(oob[:size])
		for _, msg := range messages {
			if msg.Header.Level == syscall.SOL_SOCKET && msg.Header.Type == syscall.SO_RXQ_OVFL && len(msg.Data) == 4 {
				c.drops.Store(binary.NativeEndian.Uint32(msg.Data))
			}
		}
	}
	return n, err
}

func (s *session) write(c net.Conn, b []byte, udp bool) bool {
	if len(b) == 0 || udp && len(b) > 2048 {
		s.note(udp, "message-size")
		return false
	}
	_ = c.SetWriteDeadline(time.Now().Add(10 * time.Second))
	if udp {
		n, err := c.Write(b)
		if err != nil || n != len(b) {
			s.note(true, failure("backend-write", err))
			return false
		}
		s.udpTx.Add(uint64(n))
	} else {
		if s.worker != nil {
			if !s.worker.writeInput(c, b) {
				s.note(false, "viewer-input")
				return false
			}
		} else if err := writeFull(c, b); err != nil {
			s.note(false, failure("backend-write", err))
			return false
		}
		s.tcpTx.Add(uint64(len(b)))
	}
	return true
}

func (s *session) pump(c net.Conn, udp bool, send func([]byte) error) {
	if !udp {
		defer s.cancel()
	}
	defer c.Close()
	first := s.worker != nil
	b := make([]byte, chunk)
	for {
		n, err := c.Read(b)
		if n > 0 {
			if first {
				_ = c.SetReadDeadline(time.Time{})
				first = false
			}
			if udp && n > 2048 {
				continue
			}
			if err := send(b[:n]); err != nil {
				s.note(udp, failure("browser-send", err))
				return
			}
			if udp {
				s.udpRx.Add(uint64(n))
			} else {
				s.tcpRx.Add(uint64(n))
			}
		}
		if err != nil {
			s.note(udp, failure("backend-read", err))
			return
		}
	}
}

// Prefer Brotli at equal weights. Respect explicit q=0 exclusions.
func encodings(accept string) []string {
	q := map[string]float64{}
	for item := range strings.SplitSeq(strings.ToLower(accept), ",") {
		name, opt, has := strings.Cut(item, ";")
		weight := 1.0
		if has {
			var err error
			weight, err = strconv.ParseFloat(strings.TrimPrefix(strings.TrimSpace(opt), "q="), 64)
			if err != nil || weight > 1 || weight < 0 {
				continue
			}
		}
		q[strings.TrimSpace(name)] = weight
	}
	for _, k := range []string{"br", "gzip"} {
		if _, ok := q[k]; !ok {
			q[k] = q["*"]
		}
	}
	order := []string{"br", "gzip"}
	if q["br"] < q["gzip"] {
		order[0], order[1] = order[1], order[0]
	}
	allowed := order[:0]
	for _, k := range order {
		if q[k] > 0 {
			allowed = append(allowed, k)
		}
	}
	return allowed
}
