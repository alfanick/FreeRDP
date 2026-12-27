// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/json"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// Only compiled into the test binary. The harness creates a private veth
// pair between two empty network namespaces before starting this process.
func TestBrowserBridge(t *testing.T) {
	root := os.Getenv("CRDP_TEST_ASSETS")
	if root == "" {
		t.Skip("run via the browser benchmark")
	}
	ifaces, err := net.Interfaces()
	check(t, err)
	if len(ifaces) != 2 || os.Geteuid() != 0 {
		t.Fatal("requires an isolated test namespace")
	}
	if _, err := net.InterfaceByName("down0"); err != nil {
		t.Fatal(err)
	}
	addr := "100.64.0.1:17443"
	l, err := net.Listen("tcp4", addr)
	check(t, err)
	defer l.Close()
	dir := os.Getenv("XDG_RUNTIME_DIR")
	assets, err := os.OpenRoot(root)
	check(t, err)
	defer assets.Close()
	target, err := credentials(dir, 39382)
	check(t, err)
	target.runtime = dir
	r := &relay{ctx: context.Background(), origin: &url.URL{Scheme: "http", Host: addr},
		workerArgv: []string{workerPath}, token: secret(), backend: target, assets: assets, api: rtcAPI(false, net.ParseIP("100.64.0.1"))}
	defer r.shutdown()
	check(t, os.WriteFile(filepath.Join(dir, "access"), []byte(r.token), 0600))
	go func() {
		for range time.Tick(300 * time.Millisecond) {
			r.mu.Lock()
			s := r.current
			r.mu.Unlock()
			if s == nil || !s.opened.Load() {
				continue
			}
			b, _ := json.Marshal(map[string]any{"viewer": s.worker != nil, "transport": s.transport, "udpRx": s.udpRx.Load(), "tcpRx": s.tcpRx.Load()})
			temp := filepath.Join(dir, "wire.tmp")
			if os.WriteFile(temp, b, 0600) == nil {
				_ = os.Rename(temp, filepath.Join(dir, "wire"))
			}
		}
	}()
	t.Fatal(http.Serve(l, r))
}
