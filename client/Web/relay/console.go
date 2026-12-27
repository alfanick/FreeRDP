// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"log"
	"os/exec"
	"strconv"
	"strings"
	"time"
)

type logLevel uint8

const (
	normal logLevel = iota
	logError
	logWarn
	logInfo
	logDebug
	logTrace
)

var levels = [...]string{"", "error", "warn", "info", "debug", "trace"}

func (l *logLevel) set(s string) error {
	for n, name := range levels {
		if name == s && n != 0 {
			*l = logLevel(n)
			return nil
		}
	}
	return errors.New("choose error, warn, info, debug or trace")
}

type console struct {
	level  logLevel
	logger *log.Logger
}

func (c console) printf(minimum logLevel, format string, args ...any) {
	if c.level < minimum {
		return
	}
	logger := c.logger
	if logger == nil {
		logger = log.Default()
	}
	logger.Printf(format, args...)
}

// Return fixed labels only. An iPad requesting a desktop site can claim
// Macintosh in the UA, so prefer the browser's coarse platform hint.
func clientLabel(ua, browser, os string) string {
	name := map[string]string{"safari": "Safari", "chrome": "Chrome", "chromium": "Chromium",
		"firefox": "Firefox", "edge": "Edge", "opera": "Opera", "brave": "Brave"}[browser]
	platform := map[string]string{"ipados": "iPadOS", "ios": "iOS", "macos": "macOS",
		"android": "Android", "windows": "Windows", "linux": "Linux", "chromeos": "ChromeOS"}[os]
	has := func(token string) bool { return strings.Contains(ua, token) }
	if name == "" {
		switch {
		case has("Edg/"), has("EdgiOS/"), has("EdgA/"):
			name = "Edge"
		case has("OPR/"):
			name = "Opera"
		case has("Firefox/"), has("FxiOS/"):
			name = "Firefox"
		case has("Chromium/"):
			name = "Chromium"
		case has("Chrome/"), has("CriOS/"):
			name = "Chrome"
		case has("Safari/"):
			name = "Safari"
		default:
			name = "Web browser"
		}
	}
	if platform == "" {
		switch {
		case has("iPad"), has("Macintosh") && has("Mobile/"):
			platform = "iPadOS"
		case has("iPhone"), has("iPod"):
			platform = "iOS"
		case has("Android"):
			platform = "Android"
		case has("CrOS"):
			platform = "ChromeOS"
		case has("Windows"):
			platform = "Windows"
		case has("Macintosh"):
			platform = "macOS"
		case has("Linux"):
			platform = "Linux"
		default:
			platform = "unknown OS"
		}
	}
	return name + " on " + platform
}

func number(status map[string]json.RawMessage, key string) uint64 {
	value, err := strconv.ParseUint(string(status[key]), 10, 64)
	if err != nil {
		return 0
	}
	return value
}

func encodingLabel(status map[string]json.RawMessage) string {
	codec := string(status["codec"])
	if codec == "" {
		codec = string(status["negotiated_codec"])
	}
	var name string
	switch codec {
	case `"AVC"`, `"AVC420"`, `"AVC444"`, `"AVC444v2"`:
		name = "H.264"
	case `"HEVC420"`, `"HEVC"`:
		name = "HEVC"
	case `"AV1"`:
		name = "AV1"
	case `"Progressive"`, `"tiles"`:
		name = "Progressive tiles"
	case `"RemoteFX"`:
		name = "RemoteFX"
	case `"Planar"`:
		name = "Planar"
	default:
		return ""
	}
	switch string(status["encoder"]) {
	case `"hevc_vaapi"`:
		return name + " (VAAPI hardware encoder)"
	case `"FFmpeg HEVC"`:
		return name + " (FFmpeg software encoder)"
	case `"libaom"`:
		return name + " (libaom software encoder)"
	}
	if string(status["hardware"]) == "true" || string(status["encoder"]) == `"hardware"` {
		return name + " (hardware encoder)"
	}
	if string(status["hardware"]) == "false" || string(status["encoder"]) == `"software"` {
		return name + " (software encoder)"
	}
	return name
}

// Use the negotiated graphics codec and actual bytes on the graphics
// tunnel. ICE and RDP-UDP readiness alone do not establish UDP delivery.
func (s *session) announce(status map[string]json.RawMessage) {
	if !s.opened.Load() || s.ctx.Err() != nil {
		return
	}
	d := &s.diag
	d.mu.Lock()
	defer d.mu.Unlock()
	// The viewer worker and WebSocket-only clients cannot route RDP-UDP.
	// Ignore any stale shadow sample left by a previous desktop connection.
	udp := d.udpOpened && number(status, "udp_gfx") > 0
	if d.announced {
		if udp && !d.announcedUDP {
			d.announcedUDP = true
			s.console.printf(normal, "RDP graphics switched to UDP.")
		}
		return
	}
	codec := encodingLabel(status)
	if codec == "" {
		return
	}
	link, transport := "WebSocket", "TCP"
	if s.transport == "webrtc" {
		link = "WebRTC"
	}
	if udp {
		transport = "UDP"
	}
	d.announced, d.announcedUDP = true, udp
	s.console.printf(normal, "Connected · %s · %s · RDP over %s · %s", s.device, link, transport, codec)
}

// Do not pass through child output, even at trace. Libraries can include
// certificate data, usernames, network addresses and actual input events.
// Recognize only fixed FreeRDP errors, once per symbol per child.
type childErrors struct {
	console   console
	component string
	seen      map[string]bool
}

func (c console) watch(cmd *exec.Cmd, component string) {
	if c.level >= logDebug {
		sink := &childErrors{c, component, make(map[string]bool)}
		cmd.Stdout, cmd.Stderr = sink, sink
		cmd.WaitDelay = 3 * time.Second
	}
}

func (w *childErrors) Write(p []byte) (int, error) {
	for _, symbol := range []string{
		"ERRCONNECT_PRE_CONNECT_FAILED", "ERRCONNECT_POST_CONNECT_FAILED", "ERRCONNECT_CONNECT_FAILED",
		"ERRCONNECT_MCS_CONNECT_INITIAL_ERROR", "ERRCONNECT_TLS_CONNECT_FAILED", "ERRCONNECT_AUTHENTICATION_FAILED",
		"ERRCONNECT_SECURITY_NEGO_CONNECT_FAILED", "ERRCONNECT_CONNECT_TRANSPORT_FAILED",
		"ERRCONNECT_ACCESS_DENIED", "ERRCONNECT_ACTIVATION_TIMEOUT", "BIO_read", "BIO_wait_read", "BIO_write",
	} {
		if !w.seen[symbol] && bytes.Contains(p, []byte(symbol)) {
			w.seen[symbol] = true
			w.console.printf(logDebug, "%s reported %s", w.component, symbol)
		}
	}
	return len(p), nil
}
