// SPDX-License-Identifier: Apache-2.0
package main

import (
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

func TestShareIdentity(t *testing.T) {
	origin, _ := url.Parse("https://example.test:7443")
	words := regexp.MustCompile("^[a-z]+(-[a-z]+){3}$")
	for _, public := range []bool{true, false} {
		o := options{share: shareName(), funnel: public, mode: "viewer-ws"}
		token := secret()
		u, err := url.Parse(o.demoURL(origin, token))
		check(t, err)
		if !words.MatchString(o.share) || u.Query().Get("share") != o.share || u.Fragment != token ||
			len(token) != 43 || strings.Contains(u.RequestURI(), token) || equal(o.share, token) {
			t.Fatal("incorrect share name or capability handling")
		}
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
