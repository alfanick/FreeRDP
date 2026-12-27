// SPDX-License-Identifier: Apache-2.0
package main

import (
	"cmp"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"mime"
	"net"
	"net/http"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// One summary, one recoverable warning and one final browser code per session.
// Never log raw errors, peer details, WebSocket close text, SDP or credentials.
type diagnostics struct {
	mu                         sync.Mutex
	source, udpSource, ice     string
	streamFault, udpFault      string
	udpOpened, browserReported bool
	browserWarned              bool
	announced, announcedUDP    bool
	pressure                   uint64
	loopbackDrops              *atomic.Uint32
	shadow                     string
	sampled, ended             time.Time
}

func (s *session) mode() string {
	if s.worker != nil {
		return "viewer"
	}
	return "wasm"
}

func failure(step string, err error) string {
	switch {
	case errors.Is(err, context.DeadlineExceeded), errors.Is(err, syscall.ETIMEDOUT):
		return step + "-timeout"
	case errors.Is(err, io.EOF):
		return step + "-eof"
	case errors.Is(err, syscall.ECONNRESET):
		return step + "-reset"
	case errors.Is(err, net.ErrClosed), errors.Is(err, io.ErrClosedPipe):
		return step + "-closed"
	default:
		var e net.Error
		if errors.As(err, &e) && e.Timeout() {
			return step + "-timeout"
		}
		return step + "-error"
	}
}

// Track the first cause before closing a connection wakes the other pump.
// Failure of the optional datagram path does not end the reliable stream.
func (s *session) note(udp bool, source string) {
	d := &s.diag
	d.mu.Lock()
	defer d.mu.Unlock()
	if s.ctx.Err() != nil {
		return
	}
	if udp {
		if d.udpSource == "" {
			d.udpSource = source
		}
	} else if d.source == "" {
		d.source = source
	}
}

func (s *session) stop(source string) {
	s.note(false, source)
	s.cancel()
}

// Reuse the normal /api/stats sample without extra probes or blocking an
// I/O pump. A working WebRTC datagram channel does not imply RDP uses it.
func (s *session) sample(status map[string]json.RawMessage) {
	if status["udp_ready"] == nil && status["udp_gfx"] == nil {
		return
	}
	summary := fmt.Sprintf("udp_ready=%t udp_version=%d udp_media=%t udp_sent=%d udp_received=%d udp_gfx=%d udp_camera=%d udp_speaker=%d udp_mic=%d retransmits=%d queued_bytes=%d pending_frames=%d",
		string(status["udp_ready"]) == "true", number(status, "udp_version"), string(status["udp_media"]) == "true",
		number(status, "udp_sent"), number(status, "udp_received"), number(status, "udp_gfx"), number(status, "udp_camera"),
		number(status, "udp_speaker"), number(status, "udp_mic"), number(status, "retransmits"), number(status, "queued_bytes"), number(status, "pending_frames"))
	s.diag.mu.Lock()
	s.diag.shadow, s.diag.sampled = summary, time.Now()
	s.diag.mu.Unlock()
}

func (s *session) summary() string {
	d := &s.diag
	d.mu.Lock()
	defer d.mu.Unlock()
	if !d.ended.IsZero() {
		return ""
	}
	d.ended = time.Now()
	shadow := "shadow=unavailable"
	if !d.sampled.IsZero() {
		shadow = fmt.Sprintf("shadow_age_ms=%d %s", d.ended.Sub(d.sampled).Milliseconds(), d.shadow)
	}
	drops := "unavailable"
	if d.loopbackDrops != nil {
		drops = fmt.Sprint(d.loopbackDrops.Load())
	}
	return fmt.Sprintf("Web session ended mode=%s transport=%s opened=%t duration_ms=%d source=%s ice=%s stream_fault=%s stream_rx=%d stream_tx=%d backpressure=%d datagrams=%t udp_fault=%s udp_end=%s udp_rx=%d udp_tx=%d udp_loopback_drops=%s %s",
		s.mode(), s.transport, s.opened.Load(), d.ended.Sub(s.started).Milliseconds(), cmp.Or(d.source, "relay-shutdown"),
		cmp.Or(d.ice, "none"), cmp.Or(d.streamFault, "none"), s.tcpRx.Load(), s.tcpTx.Load(), d.pressure,
		d.udpOpened, cmp.Or(d.udpFault, "none"), cmp.Or(d.udpSource, "none"), s.udpRx.Load(), s.udpTx.Load(), drops, shadow)
}

func (s *session) report() {
	line := s.summary()
	if line == "" || s.console.level == normal {
		return
	}
	if s.console.level >= logInfo {
		s.console.printf(logInfo, "%s", line)
		return
	}
	d := &s.diag
	d.mu.Lock()
	defer d.mu.Unlock()
	switch d.source {
	case "", "api-close", "relay-shutdown", "channel-closed", "rtc-closed":
	default:
		s.console.printf(logError, "Web session ended: %s", d.source)
	}
	if d.udpSource != "" && d.udpSource != "channel-closed" {
		s.console.printf(logWarn, "RDP datagram channel ended: %s", d.udpSource)
	}
}

// A closed channel can race a browser's keepalive POST. Accept the same
// session briefly, without reviving it or attributing a code to a new one.
func (r *relay) diagnostic(w http.ResponseWriter, req *http.Request) {
	r.mu.Lock()
	s := r.current
	r.mu.Unlock()
	if s == nil || !equal(req.Header.Get("X-RDP-Session"), s.id) {
		w.WriteHeader(http.StatusGone)
		return
	}
	media, _, err := mime.ParseMediaType(req.Header.Get("Content-Type"))
	if err != nil || media != "text/plain" {
		w.WriteHeader(http.StatusUnsupportedMediaType)
		return
	}
	body, err := io.ReadAll(http.MaxBytesReader(w, req.Body, 32))
	if err != nil {
		w.WriteHeader(http.StatusBadRequest)
		return
	}
	switch string(body) {
	case "wasm-error", "wasm-abort", "wasm-worker", "wasm-stream-full", "wasm-start",
		"rdp-udp-retries", "rdp-udp-silent", "rdp-udp-stall", "rdp-udp-failed", "rdp-tunnel-failed",
		"rdp-tunnel-channel", "rdp-wait", "rdp-client-state", "rdp-input", "rdp-channel", "rdp-events",
		"rdp-error", "rdp-eof", "bio-retry", "decoder-error", "decoder-timeout", "decoder-copy", "resize-rejected", "tile-error",
		"viewer-error", "startup-timeout", "ws-error", "ws-closed", "rtc-failed", "ice-failed",
		"stream-error", "stream-closed", "udp-error", "udp-closed", "queue-full", "send-failed",
		"pagehide", "page-error", "user-close":
	default:
		w.WriteHeader(http.StatusBadRequest)
		return
	}
	d := &s.diag
	d.mu.Lock()
	if !d.ended.IsZero() && time.Since(d.ended) > 5*time.Second {
		d.mu.Unlock()
		w.WriteHeader(http.StatusGone)
		return
	}
	logCode := !d.browserReported
	if string(body) == "resize-rejected" || string(body) == "page-error" {
		logCode = logCode && !d.browserWarned
		d.browserWarned = true
	} else {
		d.browserReported = true
	}
	d.mu.Unlock()
	if logCode {
		level := logError
		if string(body) == "pagehide" || string(body) == "user-close" {
			level = logInfo
		}
		s.console.printf(level, "Web browser diagnostic mode=%s transport=%s code=%s", s.mode(), s.transport, body)
	}
	w.WriteHeader(http.StatusNoContent)
}
