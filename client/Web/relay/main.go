// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"time"

	qrcode "github.com/skip2/go-qrcode"
)

type options struct {
	local                              bool
	port, monitor                      int
	display, shadow, relayOnly, assets string
}

func parseOptions() (options, error) {
	var o options
	flag.BoolVar(&o.local, "local", false, "isolated tests only, HTTP on 127.0.0.1, no Tailscale")
	flag.IntVar(&o.port, "port", 0, "local test HTTP port (default random)")
	flag.IntVar(&o.monitor, "monitor", 0, "X11 monitor index")
	flag.StringVar(&o.display, "display", "", "isolated local X11 test display, e.g. :91")
	flag.StringVar(&o.shadow, "shadow", "/usr/lib/console-rdp/x11/shadow", "path to Console RDP X11 shadow")
	flag.StringVar(&o.relayOnly, "relay-only", "", "private test credentials JSON for an existing isolated loopback shadow")
	flag.StringVar(&o.assets, "assets", "build-web/dist", "directory of built browser assets")
	flag.Bool("no-build", false, "reuse compiled browser assets")
	flag.Parse()
	if flag.NArg() != 0 || o.port < 0 || o.port > 65535 || o.monitor < 0 {
		return o, errors.New("invalid arguments, see ./run_web --help")
	}
	if !o.local {
		if o.display != "" || o.relayOnly != "" || o.port != 0 {
			return o, errors.New("--display, --port and --relay-only require --local")
		}
		if os.Getenv("XDG_SESSION_TYPE") == "wayland" {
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
	cmd.Stdout = os.Stderr
	cmd.Stderr = os.Stderr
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

const servePort = "7443"

type serveConfig struct {
	TCP map[string]json.RawMessage
	Web map[string]struct {
		Handlers map[string]struct{ Proxy string }
	}
	AllowFunnel map[string]bool
	Foreground  map[string]serveConfig
}

func (c serveConfig) busy() bool {
	if _, ok := c.TCP[servePort]; ok {
		return true
	}
	for k := range c.Web {
		if strings.HasSuffix(k, ":"+servePort) {
			return true
		}
	}
	for k, enabled := range c.AllowFunnel {
		if enabled && strings.HasSuffix(k, ":"+servePort) {
			return true
		}
	}
	for _, sub := range c.Foreground {
		if sub.busy() {
			return true
		}
	}
	return false
}

func (c serveConfig) pointsTo(host, backend string) bool {
	if strings.TrimSuffix(c.Web[host].Handlers["/"].Proxy, "/") == backend {
		return true
	}
	for _, sub := range c.Foreground {
		if sub.pointsTo(host, backend) {
			return true
		}
	}
	return false
}

// Keep Serve in the foreground. When the CLI exits tailscaled removes only
// that foreground binding. Never reset, edit or persist the node's config.
func tailnet(ctx context.Context) (*url.URL, net.IP, error) {
	var status struct {
		BackendState string
		Self         struct {
			DNSName      string
			TailscaleIPs []string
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
	var conf serveConfig
	if err := tailscaleJSON(ctx, &conf, "serve", "status", "--json"); err != nil {
		return nil, nil, err
	}
	if conf.busy() {
		return nil, nil, errors.New("Tailscale port 7443 is already configured, leaving it untouched")
	}
	return &url.URL{Scheme: "https", Host: net.JoinHostPort(dns, servePort)}, ip, nil
}

func serve(ctx context.Context, o options, t target) error {
	assets, err := os.OpenRoot(o.assets)
	if err != nil {
		return err
	}
	defer assets.Close()
	if _, err = assets.Stat("index.html"); err != nil {
		return fmt.Errorf("missing browser build: %w", err)
	}
	listener, err := net.Listen("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(o.port)))
	if err != nil {
		return err
	}
	defer listener.Close()
	origin := &url.URL{Scheme: "http", Host: listener.Addr().String()}
	self := net.IPv4(127, 0, 0, 1)
	var stopped <-chan struct{}
	if !o.local {
		origin, self, err = tailnet(ctx)
		if err != nil {
			return err
		}
		backend := "http://" + listener.Addr().String()
		cli, err := startChild(exec.Command("tailscale", "serve", "--https="+servePort, backend))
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
				return errors.New("Tailscale Serve failed, check HTTPS and operator permissions")
			case <-ctx.Done():
				return nil
			case <-deadline:
				return errors.New("Tailscale Serve did not become ready")
			case <-time.After(250 * time.Millisecond):
			}
			var conf serveConfig
			if err = tailscaleJSON(ctx, &conf, "serve", "status", "--json"); err != nil {
				return err
			}
			if conf.pointsTo(origin.Host, backend) {
				break
			}
		}
	}
	serverCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	r := &relay{
		ctx: serverCtx, origin: origin, token: secret(), backend: t,
		assets: assets, api: rtcAPI(o.local, self), workerArgv: []string{workerPath},
	}
	defer r.shutdown()
	httpd := &http.Server{
		Handler: r, ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second,
		WriteTimeout: 40 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 16 << 10,
	}
	defer httpd.Close()
	failed := make(chan error, 1)
	go func() { failed <- httpd.Serve(listener) }()
	link := origin.String() + "/#" + r.token
	log.Print("Keep this link private. It grants screen and input access while run_web is running. Ctrl+C to stop.")
	fmt.Println("URL", link)
	if info, _ := os.Stdout.Stat(); !o.local || (info != nil && info.Mode()&os.ModeCharDevice != 0) {
		qr, err := qrcode.New(link, qrcode.Medium)
		if err != nil {
			return err
		}
		fmt.Print(qr.ToSmallString(false))
	}
	select {
	case <-stopped:
		return errors.New("Tailscale Serve stopped")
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
	if err == nil {
		err = withShadow(ctx, o, func(ctx context.Context, t target) error { return serve(ctx, o, t) })
	}
	if err != nil {
		log.Fatal(err)
	}
}
