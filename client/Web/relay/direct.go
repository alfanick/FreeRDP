// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"errors"
	"fmt"
	"log"
	"net"
	"net/netip"
	"net/url"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

// Only the HTTPS listener can be direct. Shadow and the gateway continue
// to communicate over loopback with disposable credentials.
type directEndpoint struct {
	network, bind string
	origins       []*url.URL
	cert          tls.Certificate
	temporary     bool
}

func (o *options) configureNetwork(ctx context.Context, address, cert, key string) error {
	if (o.local && o.funnel) || (address != "" && (o.local || o.funnel)) {
		return errors.New("choose one of --local, --public or --no-tailscale")
	}
	if (o.funnel || address != "") && o.mode != "auto" && o.mode != "viewer-ws" {
		return errors.New("--public and --no-tailscale support auto and viewer-ws only")
	}
	if (cert == "") != (key == "") || (cert != "" && address == "") {
		return errors.New("use --tls-cert and --tls-key together with --no-tailscale")
	}
	if address == "" {
		return nil
	}
	ep, err := directAddress(ctx, address)
	if err != nil {
		return err
	}
	if cert != "" {
		ep.cert, err = tls.LoadX509KeyPair(cert, key)
		if err != nil {
			return fmt.Errorf("direct HTTPS certificate: %w", err)
		}
		leaf, err := x509.ParseCertificate(ep.cert.Certificate[0])
		if err != nil {
			return err
		}
		now := time.Now()
		if now.Before(leaf.NotBefore) || now.After(leaf.NotAfter) {
			return errors.New("direct HTTPS certificate is not currently valid")
		}
		ep.origins = slices.DeleteFunc(ep.origins, func(u *url.URL) bool { return leaf.VerifyHostname(u.Hostname()) != nil })
		if len(ep.origins) == 0 {
			return errors.New("direct HTTPS certificate does not match the requested name or local address")
		}
	} else {
		ep.temporary = true
		ep.cert, err = ep.selfSigned()
		if err != nil {
			return err
		}
	}
	o.direct = ep
	return nil
}

// Resolve once. Never turn a misspelled name or a DNS reply of 0.0.0.0
// into a wildcard listener. Wildcard links use actual interface addresses.
func directAddress(ctx context.Context, address string) (*directEndpoint, error) {
	host, port, err := net.SplitHostPort(address)
	n, parseErr := strconv.ParseUint(port, 10, 16)
	if err != nil || parseErr != nil || n == 0 || host == "" {
		return nil, errors.New("--no-tailscale requires IP:PORT, [IPv6]:PORT or NAME:PORT (1–65535)")
	}
	port = strconv.Itoa(int(n))
	host = strings.ToLower(strings.TrimSuffix(host, "."))
	local, err := net.InterfaceAddrs()
	if err != nil {
		return nil, err
	}
	var ips []netip.Addr
	for _, a := range local {
		if p, e := netip.ParsePrefix(a.String()); e == nil {
			ip := p.Addr().Unmap()
			if ip.IsGlobalUnicast() || ip.IsLoopback() {
				ips = append(ips, ip)
			}
		}
	}
	ip, err := netip.ParseAddr(host)
	if err != nil {
		label := regexp.MustCompile("^[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?$")
		if len(host) > 253 || strings.Trim(host, "0123456789.") == "" {
			return nil, errors.New("invalid direct host")
		}
		for _, s := range strings.Split(host, ".") {
			if !label.MatchString(s) {
				return nil, errors.New("invalid direct host")
			}
		}
		deadline, cancel := context.WithTimeout(ctx, 5*time.Second)
		defer cancel()
		resolved, err := net.DefaultResolver.LookupNetIP(deadline, "ip", host)
		if err != nil {
			return nil, err
		}
		for _, a := range resolved {
			if slices.Contains(ips, a.Unmap()) {
				ip = a.Unmap()
				break
			}
		}
	} else {
		if ip.Zone() != "" || ip.Is4In6() {
			return nil, errors.New("use an unscoped IPv6 address or a plain IPv4 address")
		}
		host = ip.String()
	}
	if !ip.IsValid() || (!ip.IsUnspecified() && !ip.IsLoopback() && !slices.Contains(ips, ip)) {
		return nil, errors.New("--no-tailscale must name an address on this computer")
	}
	ep := &directEndpoint{network: "tcp4", bind: net.JoinHostPort(ip.String(), port)}
	if ip.Is6() {
		ep.network = "tcp6"
	}
	add := func(name string) {
		authority := net.JoinHostPort(name, port)
		if port == "443" {
			authority = strings.TrimSuffix(authority, ":443")
		}
		ep.origins = append(ep.origins, &url.URL{Scheme: "https", Host: authority})
	}
	if !ip.IsUnspecified() {
		add(host)
	} else {
		// Prefer a usable LAN address over localhost in the printed QR.
		for _, loop := range []bool{false, true} {
			for _, a := range ips {
				if a.Is4() == ip.Is4() && a.IsLoopback() == loop {
					add(a.String())
				}
			}
		}
	}
	if len(ep.origins) == 0 {
		return nil, errors.New("no local addresses for the requested IP family")
	}
	return ep, nil
}

func (ep *directEndpoint) selfSigned() (tls.Certificate, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, err
	}
	now := time.Now()
	template := &x509.Certificate{
		Subject:   pkix.Name{CommonName: "Console RDP Web"},
		NotBefore: now.Add(-5 * time.Minute), NotAfter: now.Add(24 * time.Hour),
		KeyUsage: x509.KeyUsageDigitalSignature, ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	for _, u := range ep.origins {
		if ip := net.ParseIP(u.Hostname()); ip != nil {
			template.IPAddresses = append(template.IPAddresses, ip)
		} else {
			template.DNSNames = append(template.DNSNames, u.Hostname())
		}
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		return tls.Certificate{}, err
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}, nil
}

func (ep *directEndpoint) listen() (net.Listener, error) {
	log.Printf("WARNING — direct HTTPS on %s without Tailscale. Use this only if you understand the network exposure. Check your firewall. Anyone who can reach this listener and knows the four words can control your desktop.", ep.bind)
	if ep.temporary {
		log.Printf("Temporary self-signed certificate. Verify SHA-256 %X before connecting.", sha256.Sum256(ep.cert.Certificate[0]))
	}
	return tls.Listen(ep.network, ep.bind, &tls.Config{MinVersion: tls.VersionTLS12, Certificates: []tls.Certificate{ep.cert}})
}

// A wildcard bind still authorizes only local, certificate-covered names.
// Use the selected canonical origin for both CSP and WebSocket upgrades.
func (r *relay) requestOrigin(host string) *url.URL {
	origins := []*url.URL{r.origin}
	if r.direct != nil {
		origins = r.direct.origins
	}
	for _, u := range origins {
		if strings.EqualFold(host, u.Host) || (u.Scheme == "https" && u.Port() == "" && strings.EqualFold(host, u.Host+":443")) {
			return u
		}
	}
	return nil
}
