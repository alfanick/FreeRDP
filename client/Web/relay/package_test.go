// SPDX-License-Identifier: Apache-2.0
package main

import (
	"encoding/json"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

func TestShareIdentity(t *testing.T) {
	origin, _ := url.Parse("https://example.test")
	words := regexp.MustCompile("^[a-z]+(-[a-z]+){3}$")
	for _, public := range []bool{true, false} {
		for _, mode := range []string{"", "auto", "viewer-ws"} {
			o := options{funnel: public, mode: mode}
			token := shareWords()
			u, err := url.Parse(o.demoURL(origin, token))
			check(t, err)
			want := ""
			if !public && mode == "viewer-ws" {
				want = "mode=viewer-ws"
			}
			if u.RawQuery != want || u.Host != "example.test" || u.Fragment != token ||
				!words.MatchString(u.Fragment) || strings.Contains(u.RequestURI(), token) {
				t.Fatal("expected four words in the fragment only")
			}
		}
	}
}

func TestHTTPSSelection(t *testing.T) {
	const dns = "node.test"
	for _, fallback := range []string{servePort, funnelPort} {
		for _, tc := range []struct{ config, want string }{
			{`{}`, dns},
			{`{"TCP":{"7443":{},"10000":{}}}`, dns},
			{`{"TCP":{"443":{}}}`, dns + ":" + fallback},
			{`{"Web":{"node.test:443":{"Handlers":{"/other":{}}}}}`, dns + ":" + fallback},
			{`{"AllowFunnel":{"node.test:443":true}}`, dns + ":" + fallback},
			{`{"Foreground":{"abc":{"TCP":{"443":{}}}}}`, dns + ":" + fallback},
			{`{"Services":{"app":{"TCP":{"443":{}}}}}`, dns + ":" + fallback},
			{`{"TCP":{"443":{},"7443":{},"10000":{}}}`, ""},
		} {
			var conf serveConfig
			check(t, json.Unmarshal([]byte(tc.config), &conf))
			origin, err := selectOrigin(dns, fallback, conf, nil, nil)
			if tc.want == "" {
				if err == nil || origin != nil {
					t.Fatal("allowed conflict")
				}
			} else if err != nil || origin.Host != tc.want || (httpsPort(origin) == "443") != (tc.want == dns) {
				t.Fatalf("wrong origin for %s: %v %v", tc.config, origin, err)
			}
		}
	}
	caps := map[string]json.RawMessage{"https://tailscale.com/cap/funnel-ports?ports=8443,10000": nil}
	origin, err := selectOrigin(dns, funnelPort, serveConfig{}, nil, caps)
	check(t, err)
	if origin.Port() != funnelPort {
		t.Fatal("ignored allowed Funnel ports")
	}
	origin, err = selectOrigin(dns, servePort, serveConfig{}, map[string]bool{"443": true}, caps)
	check(t, err)
	if origin.Port() != servePort {
		t.Fatal("ignored existing listener")
	}
}

func TestNodePreconditions(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("PATH", dir)
	fixture := filepath.Join(dir, "tailscale")
	check(t, os.WriteFile(fixture, []byte(`#!/bin/sh
if [ "$1" = status ]; then echo "$FIXTURE_NODE"; elif [ "$*" = 'serve status --json' ]; then echo '{}'; else exit 1; fi
`), 0700))
	for _, tc := range []struct{ node, port, want string }{
		{`{"BackendState":"NeedsLogin"}`, servePort, "connected"},
		{`{"BackendState":"Running","Self":{"DNSName":"demo.test.","TailscaleIPs":["100.64.0.1"]},"CertDomains":[]}`, servePort, "HTTPS"},
		{`{"BackendState":"Running","Self":{"DNSName":"demo.test.","TailscaleIPs":["100.64.0.1"],"CapMap":{"https":[]}}}`, funnelPort, "Funnel"},
	} {
		t.Setenv("FIXTURE_NODE", tc.node)
		if _, _, err := tailnet(t.Context(), tc.port); err == nil || !strings.Contains(err.Error(), tc.want) {
			t.Fatalf("expected %s failure, got %v", tc.want, err)
		}
	}
}
