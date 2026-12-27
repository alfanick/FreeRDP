// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestBrowserDiagnostic(t *testing.T) {
	r := fixture(t)
	s := r.reserve("websocket", nil, "Test browser")
	request := func(token, session, origin, contentType, body string, expected int) {
		t.Helper()
		req := httptest.NewRequest("POST", r.origin.String()+"/api/diagnostic", strings.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+token)
		req.Header.Set("X-RDP-Session", session)
		req.Header.Set("Origin", origin)
		req.Header.Set("Content-Type", contentType)
		w := httptest.NewRecorder()
		r.ServeHTTP(w, req)
		if w.Code != expected || strings.Contains(w.Body.String(), r.token) {
			t.Fatalf("unexpected diagnostic response %d, want %d", w.Code, expected)
		}
	}
	postCode := func(body string, expected int) {
		t.Helper()
		request(r.token, s.id, r.origin.String(), "text/plain;charset=UTF-8", body, expected)
	}
	request("bad", s.id, "", "text/plain", "rdp-error", 401)
	request(r.token, "bad", "", "text/plain", "rdp-error", 410)
	request(r.token, s.id, "https://other.invalid", "text/plain", "rdp-error", 403)
	request(r.token, s.id, "", "application/json", "rdp-error", 415)
	for _, bad := range []string{"", "rdp-error\n", "rdp-error\x00", "é", "unknown", r.token, strings.Repeat("x", 1024)} {
		postCode(bad, 400)
	}
	if s.diag.browserReported || s.diag.browserWarned {
		t.Fatal("invalid report consumed the session slot")
	}
	postCode("resize-rejected", 204)
	postCode("page-error", 204)
	if !s.diag.browserWarned || s.diag.browserReported {
		t.Fatal("warning masked a later failure")
	}
	for _, code := range []string{"bio-retry", "wasm-worker", "wasm-stream-full", "wasm-start", "ice-failed",
		"rdp-udp-retries", "rdp-udp-silent", "rdp-udp-stall", "rdp-udp-failed", "rdp-tunnel-failed",
		"rdp-tunnel-channel", "rdp-wait", "rdp-client-state", "rdp-input", "rdp-channel", "rdp-events",
		"decoder-timeout", "decoder-copy", "resize-rejected", "page-error", "user-close", "stream-error", "udp-closed", "pagehide"} {
		postCode(code, 204)
	}
	if !s.diag.browserReported || s.ctx.Err() != nil {
		t.Fatal("report must leave the active session usable")
	}
	s.stop("api-close")
	s.report()
	postCode("udp-error", 204)
	if r.find(s.id) != nil {
		t.Fatal("late report revived a session")
	}
	s.diag.mu.Lock()
	s.diag.ended = time.Now().Add(-time.Minute)
	s.diag.mu.Unlock()
	postCode("udp-error", 410)
}

func TestTransportSummary(t *testing.T) {
	s := &session{ctx: t.Context(), transport: "webrtc", started: time.Now(), id: "private-session", addr: "192.0.2.1:3389"}
	s.opened.Store(true)
	s.diag.udpOpened = true
	s.tcpRx.Store(8192)
	s.udpRx.Store(123456)
	s.udpTx.Store(9876)
	s.note(true, failure("backend-read", io.EOF))
	s.note(false, failure("browser-send", fmt.Errorf("private-error: %w", context.DeadlineExceeded)))
	s.note(false, "channel-closed")
	var status map[string]json.RawMessage
	check(t, json.Unmarshal([]byte(`{"udp_ready":true,"udp_media":true,"udp_gfx":4981237654,"udp_speaker":123,"udp_camera":45,"udp_mic":67,"udp_sent":"private-invalid","ignored":"private-value"}`), &status))
	s.sample(status)
	line := s.summary()
	for _, expected := range []string{"mode=wasm", "transport=webrtc", "duration_ms=", "source=browser-send-timeout",
		"stream_rx=8192", "datagrams=true", "udp_end=backend-read-eof", "udp_rx=123456", "udp_tx=9876",
		"udp_ready=true", "udp_media=true", "udp_gfx=4981237654", "udp_speaker=123", "udp_camera=45", "udp_mic=67"} {
		if !strings.Contains(line, expected) {
			t.Errorf("missing %s", expected)
		}
	}
	if strings.Contains(line, "private") || strings.Contains(line, s.addr) || s.summary() != "" {
		t.Fatal("unsafe or duplicate summary")
	}
}

func TestPumpEndSource(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	s := &session{ctx: ctx, cancel: cancel, worker: &worker{}, transport: "websocket", started: time.Now()}
	for _, udp := range []bool{true, false} {
		local, peer := net.Pipe()
		peer.Close()
		s.pump(local, udp, func([]byte) error { t.Fatal("unexpected payload"); return nil })
		if (ctx.Err() == nil) != udp {
			t.Fatal("only the reliable pump may end the session")
		}
	}
	line := s.summary()
	for _, expected := range []string{"mode=viewer transport=websocket", "source=backend-read-eof", "udp_end=backend-read-eof", "shadow=unavailable"} {
		if !strings.Contains(line, expected) {
			t.Fatal("missing " + expected)
		}
	}
}
