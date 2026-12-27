// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"encoding/json"
	"io"
	"log"
	"net/http/httptest"
	"os"
	"os/exec"
	"strings"
	"testing"
	"time"
)

func TestClientLabel(t *testing.T) {
	for _, tc := range []struct{ ua, browser, os, want string }{
		{"Macintosh Safari/605.1", "firefox", "ipados", "Firefox on iPadOS"},
		{"Macintosh Mobile/15E148 Safari/605.1", "", "", "Safari on iPadOS"},
		{"iPhone FxiOS/1 Safari/605.1", "", "", "Firefox on iOS"},
		{"Windows NT Chrome/120 Safari/535 Edg/120", "", "", "Edge on Windows"},
		{"Linux Android Chrome/121 Safari/535", "", "", "Chrome on Android"},
		{"unknown private data", "arbitrary\nvalue", "private", "Web browser on unknown OS"},
	} {
		if got := clientLabel(tc.ua, tc.browser, tc.os); got != tc.want {
			t.Errorf("got %q, want %q", got, tc.want)
		}
	}
}

func TestQuietConnection(t *testing.T) {
	var out bytes.Buffer
	s := &session{ctx: t.Context(), console: console{logger: log.New(&out, "", 0)}, device: "Firefox on iPadOS",
		transport: "webrtc", started: time.Now()}
	s.opened.Store(true)
	s.diag.udpOpened = true
	var status map[string]json.RawMessage
	check(t, json.Unmarshal([]byte(`{"negotiated_codec":"AVC","codec":"pending","udp_ready":true,"udp_gfx":0,"encoder":"hardware"}`), &status))
	s.announce(status)
	if out.Len() != 0 {
		t.Fatal("announced before codec negotiation")
	}
	status["codec"] = json.RawMessage(`"AVC420"`)
	s.announce(status)
	s.announce(status)
	const connected = "Connected · Firefox on iPadOS · WebRTC · RDP over TCP · H.264 (hardware encoder)\n"
	if out.String() != connected {
		t.Fatal(out.String())
	}
	status["udp_gfx"] = json.RawMessage("312")
	s.announce(status)
	s.announce(status)
	s.note(false, "browser-send-timeout")
	s.report()
	if out.String() != connected+"RDP graphics switched to UDP.\n" {
		t.Fatal(out.String())
	}
}

func TestOfferLogLevel(t *testing.T) {
	for _, level := range []logLevel{normal, logError, logWarn, logInfo, logDebug, logTrace} {
		var parsed logLevel
		if level != normal {
			check(t, parsed.set(levels[level]))
			if parsed != level {
				t.Fatal("log level mismatch")
			}
		}
		r := fixture(t)
		r.console = console{level, log.New(io.Discard, "", 0)}
		r.public = true
		exe, err := os.Executable()
		check(t, err)
		r.workerArgv = []string{exe}
		req := httptest.NewRequest("POST", r.origin.String()+"/api/offer", strings.NewReader(`{"type":"websocket","viewer":true,"width":1280,"height":720,"browser":"firefox","os":"ipados"}`))
		req.Header.Set("Authorization", "Bearer "+r.token)
		w := httptest.NewRecorder()
		r.ServeHTTP(w, req)
		var data map[string]any
		check(t, json.Unmarshal(w.Body.Bytes(), &data))
		if w.Code != 200 || data["session"] == nil || data["password"] != nil {
			t.Fatal("viewer offer failed")
		}
		if level == normal && data["log_level"] != nil || level != normal && data["log_level"] != levels[level] {
			t.Fatal("wrong log_level")
		}
		if r.current.device != "Firefox on iPadOS" || r.current.worker.console.level != level {
			t.Fatal("lost device or log level")
		}
	}
	for _, invalid := range []string{"", "all", "debug\n", "warning", "foo"} {
		var level logLevel
		if level.set(invalid) == nil {
			t.Fatal("accepted invalid level")
		}
	}
}

func TestLogPrivacy(t *testing.T) {
	for _, level := range []logLevel{normal, logError, logWarn, logInfo, logDebug, logTrace} {
		var out bytes.Buffer
		c := console{level, log.New(&out, "", 0)}
		s := &session{ctx: t.Context(), console: c, transport: "websocket", started: time.Now(), id: "private-session"}
		s.note(false, "backend-read-timeout")
		s.report()
		cmd := exec.Command("sh", "-c", `echo "private-key ERRCONNECT_TLS_CONNECT_FAILED"; echo "private-address ERRCONNECT_TLS_CONNECT_FAILED" >&2`)
		c.watch(cmd, "Shadow")
		if level < logDebug && (cmd.Stdout != nil || cmd.Stderr != nil) {
			t.Fatal("child output should be discarded")
		}
		check(t, cmd.Run())
		if level == normal && out.Len() != 0 || strings.Contains(out.String(), "private") {
			t.Fatal("unexpected log data")
		}
		if strings.Contains(out.String(), "backend-read-timeout") != (level >= logError) ||
			strings.Contains(out.String(), "duration_ms=") != (level >= logInfo) ||
			(strings.Count(out.String(), "ERRCONNECT_TLS_CONNECT_FAILED") == 1) != (level >= logDebug) {
			t.Fatalf("log level %d, output %q", level, out.String())
		}
	}
}

func TestBrowserDiagnosticLevel(t *testing.T) {
	for _, tc := range []struct {
		level   logLevel
		code    string
		visible bool
	}{
		{normal, "decoder-error", false}, {logError, "decoder-error", true},
		{logWarn, "bio-retry", true}, {logWarn, "user-close", false}, {logInfo, "user-close", true},
	} {
		var out bytes.Buffer
		r := fixture(t)
		r.console = console{tc.level, log.New(&out, "", 0)}
		s := r.reserve("websocket", nil, "Test client")
		for range 2 {
			req := httptest.NewRequest("POST", r.origin.String()+"/api/diagnostic", strings.NewReader(tc.code))
			req.Header.Set("Authorization", "Bearer "+r.token)
			req.Header.Set("X-RDP-Session", s.id)
			req.Header.Set("Content-Type", "text/plain")
			w := httptest.NewRecorder()
			r.ServeHTTP(w, req)
			if w.Code != 204 {
				t.Fatalf("report returned %d", w.Code)
			}
		}
		if (strings.Count(out.String(), "code="+tc.code) == 1) != tc.visible || (!tc.visible && out.Len() != 0) {
			t.Fatalf("unexpected level %d output %q", tc.level, out.String())
		}
	}
}
