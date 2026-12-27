// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"regexp"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"
)

type options struct {
	direct                                   *directEndpoint
	console                                  console
	portal, helper, setup, connector         string
	packaged, check, fixed                   bool
	local, funnel, buildOnly                 bool
	port, monitor                            int
	display, shadow, relayOnly, assets, mode string
}

func parseOptions() (options, error) {
	var o options
	var version bool
	var address, cert, key string
	flag.Func("no-tailscale", "listen directly on IP:PORT or DOMAIN:PORT with HTTPS and a native WebSocket viewer", func(value string) error {
		if value == "" || address != "" {
			return errors.New("specify one direct HTTPS address")
		}
		address = value
		return nil
	})
	flag.StringVar(&cert, "tls-cert", "", "PEM certificate chain for --no-tailscale (default temporary self-signed)")
	flag.StringVar(&key, "tls-key", "", "PEM private key for --tls-cert")
	flag.Func("log-level", "enable diagnostics: error, warn, info, debug or trace", o.console.level.set)
	flag.BoolVar(&o.funnel, "public", false, "public HTTPS for up to 30 minutes via Tailscale Funnel, native viewer over WSS only")
	flag.StringVar(&o.mode, "mode", "auto", "link mode: auto, viewer-ws, viewer, wasm, udp, websocket")
	flag.IntVar(&o.monitor, "monitor", 0, "X11 monitor index")
	if productVersion != "" {
		if err := o.packagedPaths(); err != nil {
			return o, err
		}
		flag.BoolVar(&version, "version", false, "print the installed product version")
		flag.BoolVar(&o.check, "check", false, "check runtime and connection settings without sharing")
		flag.BoolVar(&o.fixed, "fixed", false, "share at the existing desktop size")
		flag.StringVar(&o.connector, "connector", "", "Wayland monitor connector")
	} else {
		flag.BoolVar(&o.local, "local", false, "isolated tests only, HTTP on 127.0.0.1, no Tailscale")
		flag.IntVar(&o.port, "port", 0, "local test HTTP port (default random)")
		flag.BoolVar(&o.buildOnly, "build-only", false, "compile the demo without starting a server")
		flag.StringVar(&o.display, "display", "", "isolated local X11 test display, e.g. :91")
		flag.StringVar(&o.shadow, "shadow", "build-web/shadow/server/shadow/cli/freerdp-shadow-cli", "path to Console RDP X11 shadow")
		flag.StringVar(&o.relayOnly, "relay-only", "", "private test credentials JSON for an existing isolated loopback shadow")
		flag.StringVar(&o.assets, "assets", "build-web/dist", "directory of built browser assets")
		flag.Bool("no-build", false, "reuse compiled browser assets")
	}
	flag.Parse()
	if version {
		fmt.Println(productVersion)
		o.buildOnly = true
	}
	if o.buildOnly {
		return o, nil
	}
	if flag.NArg() != 0 || o.port < 0 || o.port > 65535 || o.monitor < 0 {
		return o, errors.New("invalid arguments, see --help")
	}
	switch o.mode {
	case "auto", "viewer-ws", "viewer", "wasm", "udp", "websocket":
	default:
		return o, errors.New("unknown --mode, see --help")
	}
	if err := o.configureNetwork(context.Background(), address, cert, key); err != nil {
		return o, err
	}
	if !o.local {
		if o.display != "" || o.relayOnly != "" || o.port != 0 {
			return o, errors.New("--display, --port and --relay-only require --local")
		}
		if !o.packaged && os.Getenv("XDG_SESSION_TYPE") == "wayland" {
			return o, errors.New("the demo shadow requires an X11 session")
		}
		o.display = os.Getenv("DISPLAY")
	} else if o.relayOnly == "" && !regexp.MustCompile(`^:[1-9][0-9]+(\.[0-9]+)?$`).MatchString(o.display) {
		return o, errors.New("--local requires an explicit isolated --display :NN (10 or higher) or --relay-only FILE")
	}
	return o, nil
}

type child struct {
	cmd  *exec.Cmd
	done chan struct{}
}

func startChild(cmd *exec.Cmd) (*child, error) {
	c := &child{cmd: cmd, done: make(chan struct{})}
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true, Pdeathsig: syscall.SIGTERM}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	go func() { _ = cmd.Wait(); close(c.done) }()
	return c, nil
}

func (c *child) stop() {
	_ = c.cmd.Process.Signal(syscall.SIGTERM)
	select {
	case <-c.done:
	case <-time.After(15 * time.Second):
		_ = c.cmd.Process.Kill()
		<-c.done
	}
}

func tailscaleJSON(ctx context.Context, out any, args ...string) error {
	deadline, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	b, err := exec.CommandContext(deadline, "tailscale", args...).Output()
	if err != nil {
		return fmt.Errorf("tailscale %s: %w", args[0], err)
	}
	return json.Unmarshal(b, out)
}

const (
	servePort      = "7443"
	funnelPort     = "10000"
	funnelLifetime = 30 * time.Minute
)

type serveConfig struct {
	TCP map[string]struct{ HTTPS bool }
	Web map[string]struct {
		Handlers map[string]struct{ Proxy string }
	}
	AllowFunnel map[string]bool
	Foreground  map[string]serveConfig
	Services    map[string]serveConfig
}

func (c serveConfig) occupied(port string) bool {
	if _, ok := c.TCP[port]; ok {
		return true
	}
	for k := range c.Web {
		if strings.HasSuffix(k, ":"+port) {
			return true
		}
	}
	for k := range c.AllowFunnel {
		if strings.HasSuffix(k, ":"+port) {
			return true
		}
	}
	for _, svc := range c.Services {
		if svc.busy(port) {
			return true
		}
	}
	return false
}

func (c serveConfig) busy(port string) bool {
	if c.occupied(port) {
		return true
	}
	for _, sub := range c.Foreground {
		if sub.busy(port) {
			return true
		}
	}
	return false
}

// A port alone doesn't identify our mapping. Require the expected HTTPS
// handler and visibility on a single foreground session, with no conflict.
func (c serveConfig) pointsTo(host, backend string, public bool) bool {
	_, port, err := net.SplitHostPort(host)
	if err != nil || c.occupied(port) {
		return false
	}
	found := false
	for _, fg := range c.Foreground {
		if !fg.busy(port) {
			continue
		}
		if found || !fg.TCP[port].HTTPS || fg.AllowFunnel[host] != public ||
			strings.TrimSuffix(fg.Web[host].Handlers["/"].Proxy, "/") != backend {
			return false
		}
		for other := range fg.Web {
			if other != host && strings.HasSuffix(other, ":"+port) {
				return false
			}
		}
		for other := range fg.AllowFunnel {
			if other != host && strings.HasSuffix(other, ":"+port) {
				return false
			}
		}
		found = true
	}
	return found
}

func (o options) mapping() (string, string) {
	if o.funnel {
		return "funnel", funnelPort
	}
	return "serve", servePort
}

func (o options) demoURL(origin *url.URL, words string) string {
	link := *origin
	link.Path = "/"
	link.RawQuery = ""
	if !o.funnel && o.mode != "" && o.mode != "auto" {
		link.RawQuery = url.Values{"mode": {o.mode}}.Encode()
	}
	// Fragments stay out of HTTP request paths and proxy access logs.
	link.Fragment = words
	return link.String()
}

// The daemon keys its mappings by explicit host:port, but browsers omit
// the default HTTPS port in both the Host and Origin headers.
func httpsPort(origin *url.URL) string {
	if port := origin.Port(); port != "" {
		return port
	}
	return "443"
}

// A listener on the node address (or a wildcard) may exist independently
// of Tailscale Serve. Check it without binding ports or connecting to apps.
func hostListeners(ctx context.Context, addresses []string) map[string]bool {
	ports := make(map[string]bool)
	deadline, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()
	out, err := exec.CommandContext(deadline, "ss", "-Hltn").Output()
	if err != nil {
		return ports
	}
	for line := range strings.Lines(string(out)) {
		fields := strings.Fields(line)
		if len(fields) < 4 {
			continue
		}
		addr, port, err := net.SplitHostPort(fields[3])
		if err != nil {
			continue
		}
		addr, _, _ = strings.Cut(addr, "%")
		if addr == "*" || net.ParseIP(addr).IsUnspecified() || slices.Contains(addresses, addr) {
			ports[port] = true
		}
	}
	return ports
}

func selectOrigin(dns, fallback string, conf serveConfig, listeners map[string]bool, caps map[string]json.RawMessage) (*url.URL, error) {
	// A Funnel rule applies to the entire HTTPS port, including other
	// paths. Never share a port with an existing foreground or saved app.
	for _, port := range []string{"443", fallback} {
		if conf.busy(port) || listeners[port] {
			continue
		}
		if fallback == funnelPort && !funnelAllowed(caps, port) {
			continue
		}
		host := dns
		if port != "443" {
			host = net.JoinHostPort(dns, port)
		}
		return &url.URL{Scheme: "https", Host: host}, nil
	}
	return nil, fmt.Errorf("HTTPS ports 443 and %s are already configured or unavailable. Existing mappings are unchanged", fallback)
}

func funnelAllowed(caps map[string]json.RawMessage, port string) bool {
	restricted := false
	for capability := range caps {
		if !strings.HasPrefix(capability, "https://tailscale.com/cap/funnel-ports?") {
			continue
		}
		restricted = true
		if u, err := url.Parse(capability); err == nil {
			for _, ports := range u.Query()["ports"] {
				if slices.Contains(strings.Split(ports, ","), port) {
					return true
				}
			}
		}
	}
	return !restricted
}

// Keep Serve and Funnel in the foreground. When the CLI exits tailscaled
// removes just that binding. Never reset, edit or persist the node's config.
func tailnet(ctx context.Context, fallback string) (*url.URL, net.IP, error) {
	var status struct {
		BackendState string
		CertDomains  []string
		Self         struct {
			DNSName      string
			TailscaleIPs []string
			CapMap       map[string]json.RawMessage
		}
	}
	if err := tailscaleJSON(ctx, &status, "status", "--self", "--peers=false", "--json"); err != nil {
		return nil, nil, err
	}
	dns := strings.TrimSuffix(status.Self.DNSName, ".")
	var ip net.IP
	for _, addr := range status.Self.TailscaleIPs {
		if a := net.ParseIP(addr).To4(); a != nil {
			ip = a
			break
		}
	}
	if status.BackendState != "Running" || dns == "" || ip == nil {
		return nil, nil, errors.New("a connected Tailscale node with a DNS name and IPv4 address is required")
	}
	if status.CertDomains != nil && !slices.Contains(status.CertDomains, dns) {
		return nil, nil, errors.New("Tailscale HTTPS is unavailable for this device. Check MagicDNS and HTTPS certificates")
	}
	if fallback == funnelPort && status.Self.CapMap != nil {
		if _, ok := status.Self.CapMap["funnel"]; !ok {
			return nil, nil, errors.New("this device lacks Tailscale Funnel permission. Check the tailnet policy or use a private share")
		}
	}
	var conf serveConfig
	if err := tailscaleJSON(ctx, &conf, "serve", "status", "--json"); err != nil {
		return nil, nil, err
	}
	origin, err := selectOrigin(dns, fallback, conf, hostListeners(ctx, status.Self.TailscaleIPs), status.Self.CapMap)
	return origin, ip, err
}

func serve(ctx context.Context, o options, t target, out io.Writer) error {
	assets, err := os.OpenRoot(o.assets)
	if err != nil {
		return err
	}
	defer assets.Close()
	if _, err = assets.Stat("index.html"); err != nil {
		return fmt.Errorf("missing browser build: %w", err)
	}
	var listener net.Listener
	if o.direct != nil {
		listener, err = o.direct.listen()
	} else {
		listener, err = net.Listen("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(o.port)))
	}
	if err != nil {
		return err
	}
	defer listener.Close()
	origin := &url.URL{Scheme: "http", Host: listener.Addr().String()}
	self := net.IPv4(127, 0, 0, 1)
	var stopped <-chan struct{}
	if o.direct != nil {
		origin = o.direct.origins[0]
	} else if !o.local {
		mode, fallback := o.mapping()
		if o.funnel {
			var cancel context.CancelFunc
			ctx, cancel = context.WithTimeout(ctx, funnelLifetime)
			defer cancel()
			if st, err := os.Stat(o.worker()); err != nil || !st.Mode().IsRegular() || st.Mode().Perm()&0111 == 0 {
				return errors.New("Funnel requires the native viewer build")
			}
			log.Print("PUBLIC Funnel selected. Anyone with the full URL can control the desktop. Automatic shutdown in 30 minutes.")
		}
		origin, self, err = tailnet(ctx, fallback)
		if err != nil {
			return err
		}
		port := httpsPort(origin)
		mappingHost := net.JoinHostPort(origin.Hostname(), port)
		backend := "http://" + listener.Addr().String()
		cli, err := startChild(exec.Command("tailscale", mode, "--https="+port, backend))
		if err != nil {
			return err
		}
		defer cli.stop()
		stopped = cli.done
		// Wait for an actual foreground mapping before showing a link.
		deadline := time.After(20 * time.Second)
		for {
			select {
			case <-stopped:
				return fmt.Errorf("tailscale %s failed, check HTTPS and operator permissions", mode)
			case <-ctx.Done():
				return nil
			case <-deadline:
				return fmt.Errorf("tailscale %s did not become ready. Check tailnet HTTPS and operator permissions", mode)
			case <-time.After(250 * time.Millisecond):
			}
			var conf serveConfig
			if err = tailscaleJSON(ctx, &conf, "serve", "status", "--json"); err != nil {
				return err
			}
			if conf.pointsTo(mappingHost, backend, o.funnel) {
				break
			}
			if conf.busy(port) {
				return fmt.Errorf("unexpected Tailscale binding on %s, stopping", port)
			}
		}
	}
	serverCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	r := &relay{
		ctx: serverCtx, origin: origin, token: shareWords(), backend: t, console: o.console,
		assets: assets, direct: o.direct, public: o.funnel || o.direct != nil, workerArgv: []string{o.worker()},
	}
	if !r.public {
		r.api = rtcAPI(o.local, self)
	}
	defer r.shutdown()
	httpd := &http.Server{
		Handler: r, ErrorLog: log.New(io.Discard, "", 0), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second,
		WriteTimeout: 40 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 16 << 10,
	}
	defer httpd.Close()
	failed := make(chan error, 1)
	go func() { failed <- httpd.Serve(listener) }()
	if err := o.printShare(out, o.demoURL(origin, r.token)); err != nil {
		return err
	}
	select {
	case <-stopped:
		return errors.New("Tailscale foreground mapping stopped")
	case <-ctx.Done():
		return nil
	case err := <-failed:
		return err
	}
}

func main() {
	// Pdeathsig follows the creating Linux thread. Keep that thread alive
	// until both children have been reaped on every normal exit path.
	runtime.LockOSThread()
	syscall.Umask(0077)
	log.SetFlags(0)
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer cancel()
	o, err := parseOptions()
	if err == nil && o.buildOnly {
		return
	}
	if err == nil && o.packaged {
		err = preflight(ctx, o)
		if err == nil && o.check {
			log.Print("Checks passed. Desktop approval and listener availability are verified when you share.")
			return
		}
	}
	if err == nil {
		err = withShadow(ctx, o, func(ctx context.Context, t target) error { return serve(ctx, o, t, os.Stdout) })
	}
	if err != nil {
		log.Fatal(err)
	}
}
