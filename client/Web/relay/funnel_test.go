// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"
)

func TestFunnelMapping(t *testing.T) {
	private := options{}
	public := options{funnel: true}
	if mode, port := private.mapping(); mode != "serve" || port != "7443" {
		t.Fatal("private defaults changed")
	}
	if mode, port := public.mapping(); mode != "funnel" || port != "10000" {
		t.Fatal("wrong Funnel mode")
	}
	u := &url.URL{Scheme: "https", Host: "demo.test:10000"}
	if public.demoURL(u, "cap") != "https://demo.test:10000/#cap" {
		t.Fatal("public link should use automatic mode")
	}
	if private.demoURL(u, "cap") != "https://demo.test:10000/#cap" {
		t.Fatal("private link changed")
	}
	if funnelLifetime != 30*time.Minute {
		t.Fatal("unexpected maximum runtime")
	}
	const backend = "http://127.0.0.1:10500"
	const mapping = `{"TCP":{"10000":{"HTTPS":true}},"Web":{"demo.test:10000":{"Handlers":{"/":{"Proxy":"http://127.0.0.1:10500/"}}}},"AllowFunnel":{"demo.test:10000":true}}`
	const configured = `{"TCP":{"443":{"HTTPS":true},"8443":{"HTTPS":true}},"Foreground":{"id":` + mapping + `}}`
	for _, tc := range []struct {
		body             string
		public, expected bool
	}{
		{configured, true, true},
		{configured, false, false},
		{mapping, true, false},
		{strings.Replace(configured, `"HTTPS":true}}`, `"HTTPS":false}}`, 2), true, false},
		{strings.Replace(configured, `"demo.test:10000":true`, `"demo.test:10000":false`, 1), true, false},
		{strings.Replace(configured, `"demo.test:10000":true`, `"other.test:10000":true`, 1), true, false},
		{strings.Replace(configured, `"443"`, `"10000"`, 1), true, false},
	} {
		var c serveConfig
		check(t, json.Unmarshal([]byte(tc.body), &c))
		if !c.busy(funnelPort) || c.busy(servePort) || c.pointsTo(u.Host, backend, tc.public) != tc.expected {
			t.Errorf("mapping check failed for %s", tc.body)
		}
	}
}

func TestFunnelOnlyViewer(t *testing.T) {
	r := fixture(t)
	r.public = true
	r.api = nil
	exe, err := os.Executable()
	check(t, err)
	r.workerArgv = []string{exe, "-test.run=^TestWorkerProcess$", "--", "worker-test"}
	for _, offer := range []map[string]any{
		{"type": "offer", "sdp": "test"},
		{"type": "offer", "sdp": "test", "viewer": true},
		{"type": "websocket"},
		{"type": "websocket", "viewer": true, "sdp": "test"},
	} {
		post(t, r, "offer", offer, 403)
	}
	allowed := []string{"tiles.wasm", "tiles.js", "viewport.js", "color.js", "keys.css", "keys.js",
		"devices.js", "devices.css", "audio.js", "audio-worklet.js", "opus.wasm", "opus-LICENSE.txt",
		"camera.js", "clipboard.js", "clipboard.css"}
	for _, name := range append(allowed, "freerdp.js", "freerdp.wasm", "SAM") {
		check(t, os.WriteFile(filepath.Join(r.assets.Name(), name), []byte("asset"), 0600))
		req := httptest.NewRequest("GET", r.origin.String()+"/"+name, nil)
		w := httptest.NewRecorder()
		r.ServeHTTP(w, req)
		if (w.Code == 200) != slices.Contains(allowed, name) {
			t.Fatalf("unexpected %d for %s", w.Code, name)
		}
	}
	// The entire successful bootstrap must contain just an ephemeral session
	// key. No password, pin, target or SDP, even if zero-valued.
	offer := []byte(`{"type":"websocket","viewer":true,"tiles":true,"width":1280,"height":720}`)
	req := httptest.NewRequest("POST", r.origin.String()+"/api/offer", bytes.NewReader(offer))
	req.Header.Set("Authorization", "Bearer "+r.token)
	w := httptest.NewRecorder()
	r.ServeHTTP(w, req)
	var out map[string]any
	check(t, json.Unmarshal(w.Body.Bytes(), &out))
	if len(out) != 1 || out["session"] == nil || w.Code != http.StatusOK {
		t.Fatal("unexpected public bootstrap")
	}
	s := r.find(out["session"].(string))
	if s == nil || s.worker == nil || s.worker.init[1] != 4 {
		t.Fatal("missing viewer or Progressive mode")
	}
	post(t, r, "offer", json.RawMessage(offer), 409)
	post(t, r, "close", out, 204)
}

// PATH contains only this fixture. No installed CLI or node settings are used.
// Require foreground operation, the alternate public port and a loopback backend.
func TestMockForegroundFunnel(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	t.Setenv("PATH", dir)
	check(t, os.Mkdir("build-web", 0700))
	check(t, os.WriteFile(workerPath, nil, 0700))
	check(t, os.WriteFile("index.html", []byte("mock page"), 0600))
	check(t, os.WriteFile("tailscale", []byte(`#!/bin/sh
case "$*" in
 "status --self --peers=false --json")
   echo '{"BackendState":"Running","Self":{"DNSName":"demo.test.","TailscaleIPs":["100.64.1.1"]}}' ;;
 "serve status --json")
   if [ -f busy ]; then
     echo '{"TCP":{"443":{"HTTPS":true},"10000":{"HTTPS":true}}}'
   elif [ -s endpoint ]; then
     read -r url <endpoint
     printf '{"Foreground":{"mock":{"TCP":{"10000":{"HTTPS":true}},"Web":{"demo.test:10000":{"Handlers":{"/":{"Proxy":"%s"}}}},"AllowFunnel":{"demo.test:10000":true}}}}\n' "$url"
   else
     echo '{"TCP":{"443":{"HTTPS":true},"8443":{"HTTPS":true}}}'
   fi ;;
 "funnel --https=10000 http://127.0.0.1:"*)
   [ "$#" = 3 ] || exit 10
   trap 'echo stopped >stopped; exit 0' TERM
   echo "$3" >endpoint
   while :; do /bin/sleep 0.05; done ;;
 *) exit 11 ;;
esac
`), 0700))
	public := options{funnel: true, assets: dir}
	check(t, os.WriteFile("busy", nil, 0600))
	if err := serve(t.Context(), public, target{}, io.Discard); err == nil || !strings.Contains(err.Error(), "already configured") {
		t.Fatal("did not reject occupied ports")
	}
	if _, err := os.Stat("endpoint"); !os.IsNotExist(err) {
		t.Fatal("changed an occupied port")
	}
	check(t, os.Remove("busy"))
	ctx, cancel := context.WithTimeout(t.Context(), 5*time.Second)
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- serve(ctx, public, target{}, io.Discard) }()
	var backend string
	for backend == "" {
		select {
		case err := <-done:
			t.Fatalf("early exit: %v", err)
		case <-time.After(20 * time.Millisecond):
			b, _ := os.ReadFile("endpoint")
			backend = strings.TrimSpace(string(b))
		}
	}
	if !strings.HasPrefix(backend, "http://127.0.0.1:") {
		t.Fatal("invalid backend")
	}
	req, err := http.NewRequestWithContext(ctx, "GET", backend+"/", nil)
	check(t, err)
	req.Host = "demo.test:10000"
	res, err := http.DefaultClient.Do(req)
	check(t, err)
	res.Body.Close()
	if res.StatusCode != 200 || res.Header.Get("X-Robots-Tag") == "" {
		t.Fatal("not in public mode")
	}
	cancel()
	check(t, <-done)
	if _, err := os.Stat("stopped"); err != nil {
		t.Fatal("foreground child was left running")
	}
}
