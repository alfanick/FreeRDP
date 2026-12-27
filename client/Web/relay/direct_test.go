// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/pem"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestDirectAddress(t *testing.T) {
	addr := "127.0.0.1:8443"
	for _, bad := range []string{":443", "http://localhost:80", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536", "user@example.org:443", "a/b:1000", "[::1%zone]:4000", "localhost:443/path", "255.255.255.255:443", "[::ffff:127.0.0.1]:443"} {
		if _, err := directAddress(t.Context(), bad); err == nil {
			t.Errorf("accepted %q", bad)
		}
	}
	for _, o := range []options{{local: true, mode: "auto"}, {funnel: true, mode: "auto"}, {mode: "udp"}, {mode: "wasm"}, {mode: "viewer"}} {
		if o.configureNetwork(t.Context(), addr, "", "") == nil {
			t.Errorf("accepted conflicting options for %q", o.mode)
		}
	}
	for _, test := range []struct{ addr, cert, key string }{{addr, "a", ""}, {addr, "", "b"}, {"", "a", "b"}} {
		var o = options{mode: "auto"}
		if o.configureNetwork(t.Context(), test.addr, test.cert, test.key) == nil {
			t.Error("invalid certificate options accepted")
		}
	}
	for _, h := range []string{"127.0.0.1:443", "localhost:8443", "0.0.0.0:8443"} {
		o := options{mode: "auto"}
		check(t, o.configureNetwork(t.Context(), h, "", ""))
		ep := o.direct
		leaf, err := x509.ParseCertificate(ep.cert.Certificate[0])
		check(t, err)
		for _, u := range ep.origins {
			if u.Scheme != "https" || u.Hostname() == "0.0.0.0" || u.Port() == "443" {
				t.Fatalf("invalid direct origin for %q", h)
			}
			check(t, leaf.VerifyHostname(u.Hostname()))
		}
		r := relay{direct: ep}
		if r.requestOrigin("unlisted.invalid:8443") != nil || r.requestOrigin(ep.origins[0].Host) == nil {
			t.Fatal("host allowlist incorrect")
		}
		if h == "127.0.0.1:443" && r.requestOrigin(h) == nil {
			t.Fatal("explicit default HTTPS port rejected")
		}
	}
	if v6, err := directAddress(t.Context(), "[::1]:443"); err != nil || v6.network != "tcp6" || v6.origins[0].Host != "[::1]" {
		t.Fatal("IPv6 canonicalization failed")
	}
}

// Exercise the real listener without a Tailscale daemon, desktop, or external sockets.
func TestDirectHTTPS(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("PATH", dir)
	ctx, cancel := context.WithTimeout(t.Context(), 8*time.Second)
	defer cancel()
	o := options{mode: "auto", assets: dir}
	check(t, o.configureNetwork(ctx, "127.0.0.1:8443", "", ""))
	ep := o.direct
	cert, key := filepath.Join(dir, "cert.pem"), filepath.Join(dir, "key.pem")
	der := ep.cert.Certificate[0]
	check(t, os.WriteFile(cert, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0600))
	pk, err := x509.MarshalPKCS8PrivateKey(ep.cert.PrivateKey)
	check(t, err)
	check(t, os.WriteFile(key, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: pk}), 0600))
	if o.configureNetwork(ctx, "127.0.0.2:8443", cert, key) == nil {
		t.Fatal("accepted certificate for a different host")
	}
	check(t, o.configureNetwork(ctx, "127.0.0.1:8443", cert, key))
	ep = o.direct
	if ep.temporary {
		t.Fatal("explicit certificate ignored")
	}
	// Use kernel port allocation for this test only.
	ep.bind = "127.0.0.1:0"
	l, err := ep.listen()
	check(t, err)
	defer l.Close()
	origin := &url.URL{Scheme: "https", Host: l.Addr().String()}
	ep.origins = []*url.URL{origin}
	check(t, os.WriteFile(filepath.Join(dir, "index.html"), []byte("ok"), 0600))
	assets, err := os.OpenRoot(dir)
	check(t, err)
	defer assets.Close()
	r := &relay{ctx: ctx, assets: assets, direct: ep, origin: origin, public: true, token: secret()}
	server := &http.Server{Handler: r, ReadHeaderTimeout: time.Second}
	go server.Serve(l)
	defer server.Close()
	roots := x509.NewCertPool()
	leaf, err := x509.ParseCertificate(der)
	check(t, err)
	roots.AddCert(leaf)
	client := &http.Client{Transport: &http.Transport{TLSClientConfig: &tls.Config{RootCAs: roots}}}
	defer client.CloseIdleConnections()
	for _, tc := range []struct {
		path, host, from string
		want             int
	}{
		{"/", "", "", 200}, {"/", "other.invalid", "", 403}, {"/", "", "https://bad.invalid", 403},
		{"/freerdp.wasm", "", "", 404}, {"/api/offer", "", "", 401},
	} {
		req, err := http.NewRequestWithContext(ctx, "GET", origin.String()+tc.path, nil)
		check(t, err)
		if tc.host != "" {
			req.Host = tc.host
		}
		if tc.from != "" {
			req.Header.Set("Origin", tc.from)
		}
		res, err := client.Do(req)
		check(t, err)
		_, _ = io.Copy(io.Discard, res.Body)
		res.Body.Close()
		if res.StatusCode != tc.want || res.TLS == nil {
			t.Errorf("%s got %d want %d", tc.path, res.StatusCode, tc.want)
		}
		if tc.want == 200 && !strings.Contains(res.Header.Get("Content-Security-Policy"), "wss://"+origin.Host) {
			t.Fatal("missing matching WebSocket origin")
		}
	}
}
