// SPDX-License-Identifier: Apache-2.0

package main

import (
	"context"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"log"
	"math/big"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/crypto/md4"
)

const layout = "console-rdp-x11.layout"

// Do not share the installed SAM, certificate or configuration. As in setup,
// write the NT one-way function for this disposable, ASCII-only NLA secret.
func credentials(dir string, port int) (target, error) {
	t := target{Hostname: "localhost", Port: port, Username: "webdemo", Password: secret()}
	utf16 := make([]byte, len(t.Password)*2)
	for i := range t.Password {
		utf16[i*2] = t.Password[i]
	}
	nt := md4.New()
	nt.Write(utf16)
	record := fmt.Sprintf("%s:::%x:::\n", t.Username, nt.Sum(nil))
	if err := os.WriteFile(filepath.Join(dir, "SAM"), []byte(record), 0600); err != nil {
		return target{}, err
	}
	tls := filepath.Join(dir, "freerdp", "shadow")
	if err := os.MkdirAll(tls, 0700); err != nil {
		return target{}, err
	}
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return target{}, err
	}
	now := time.Now()
	cert := &x509.Certificate{
		SerialNumber: big.NewInt(now.UnixNano()),
		Subject:      pkix.Name{CommonName: "localhost"},
		DNSNames:     []string{"localhost"},
		IPAddresses:  []net.IP{net.IPv4(127, 0, 0, 1)},
		NotBefore:    now.Add(-time.Hour), NotAfter: now.Add(24 * time.Hour), BasicConstraintsValid: true,
		KeyUsage:    x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, cert, cert, &key.PublicKey, key)
	if err != nil {
		return target{}, err
	}
	t.SHA256 = fmt.Sprintf("%x", sha256.Sum256(der))
	for name, block := range map[string]pem.Block{
		"shadow.key": {Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(key)},
		"shadow.crt": {Type: "CERTIFICATE", Bytes: der},
	} {
		if err = os.WriteFile(filepath.Join(tls, name), pem.EncodeToMemory(&block), 0600); err != nil {
			return target{}, err
		}
	}
	return t, nil
}

func private(st os.FileInfo) bool {
	return st.Mode().Perm()&0077 == 0 && st.Sys().(*syscall.Stat_t).Uid == uint32(os.Getuid())
}

func loadTarget(name string) (target, error) {
	var t target
	f, err := os.OpenFile(name, os.O_RDONLY|syscall.O_NOFOLLOW|syscall.O_NONBLOCK, 0)
	if err != nil {
		return t, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil || !st.Mode().IsRegular() || !private(st) || st.Size() > 4096 {
		return t, errors.New("test credentials require a private regular file (chmod 600)")
	}
	if err = json.NewDecoder(f).Decode(&t); err != nil {
		return t, err
	}
	t.Hostname = "localhost"
	pin, err := hex.DecodeString(t.SHA256)
	if err != nil || len(pin) != sha256.Size || t.Port < 1024 || t.Port > 65535 || t.Password == "" || t.Username == "" {
		return t, errors.New("expected port, username, password and sha256 in the test JSON")
	}
	return t, nil
}

// The installed server and this launcher must never reconfigure XRandR at
// the same time. Keep its existing layout lock while shadow writes its own
// journal to a separate private runtime directory.
func claimLayout(runtime string) (*os.File, error) {
	st, err := os.Lstat(runtime)
	if err != nil || !filepath.IsAbs(runtime) || !st.IsDir() || !private(st) {
		return nil, errors.New("XDG_RUNTIME_DIR must be a private desktop runtime directory")
	}
	f, err := layoutLock(filepath.Join(runtime, layout+".lock"), true)
	if err != nil {
		return nil, err
	}
	if err := idleDesktop(runtime); err != nil {
		f.Close()
		return nil, err
	}
	return f, nil
}

func loopbackPort() (int, error) {
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return 0, err
	}
	defer l.Close()
	return l.Addr().(*net.TCPAddr).Port, nil
}

// Match rdpctl's private UNIX datagram protocol. Neither the request nor
// the control socket path can be supplied by a browser.
func shadowStatus(dir, name string, result any) bool {
	return shadowRequest(context.Background(), dir, name, "status", result)
}

func shadowBudget(ctx context.Context, dir string, kbps uint64, result any) bool {
	if kbps < minBudget || kbps > webCeiling {
		return false
	}
	return shadowRequest(ctx, dir, "freerdp-shadow-control.sock", "bandwidth "+strconv.FormatUint(kbps, 10), result)
}

func shadowRequest(ctx context.Context, dir, name, command string, result any) bool {
	if dir == "" {
		return false
	}
	endpoint := filepath.Join(dir, name)
	st, err := os.Lstat(endpoint)
	if err != nil || !private(st) || st.Mode()&os.ModeSocket == 0 {
		return false
	}
	path := filepath.Join(dir, "probe-"+secret()[:12])
	addr := func(name string) *net.UnixAddr { return &net.UnixAddr{Name: name, Net: "unixgram"} }
	c, err := net.DialUnix("unixgram", addr(path), addr(endpoint))
	defer os.Remove(path)
	if err != nil {
		return false
	}
	defer c.Close()
	if os.Chmod(path, 0600) != nil {
		return false
	}
	timeout := 350 * time.Millisecond
	if strings.HasPrefix(command, "yes ") {
		// The virtual display picker waits for an explicit local decision.
		timeout = 190 * time.Second
		stop := context.AfterFunc(ctx, func() { c.Close() })
		defer stop()
	}
	_ = c.SetDeadline(time.Now().Add(timeout))
	if ctx.Err() != nil {
		return false
	}
	if _, err = c.Write([]byte(command)); err != nil {
		return false
	}
	b := make([]byte, 8192)
	n, err := c.Read(b)
	return err == nil && json.Unmarshal(b[:n], result) == nil
}

func listenerReady(dir, bind string) bool {
	var st struct {
		Listening     bool
		Binding       string
		RestoreFailed bool `json:"restore_failed"`
	}
	return shadowStatus(dir, "console-rdp-dynamic.sock", &st) && st.Listening == (bind != "") && st.Binding == bind && !st.RestoreFailed
}

func shadowEnv(dir, display, bind string) []string {
	env := []string{"XDG_RUNTIME_DIR=" + dir, "XDG_CONFIG_HOME=" + dir, "DISPLAY=" + display}
	for _, item := range os.Environ() {
		key, _, _ := strings.Cut(item, "=")
		if strings.HasPrefix(key, "FREERDP_") || strings.HasPrefix(key, "WLOG_") ||
			strings.HasPrefix(key, "PULSE_") || strings.HasPrefix(key, "PIPEWIRE_") ||
			key == "WEB_TEST_RUNTIME" || key == "WAYLAND_SOCKET" || key == "DISPLAY" || key == "XDG_RUNTIME_DIR" || key == "XDG_CONFIG_HOME" {
			continue
		}
		env = append(env, item)
	}
	for _, v := range []string{
		"CLIPBOARD=rich", "LOCATION=1",
		"INTERFACE=lo", "DYNAMIC_CONTROL=1", "DYNAMIC_BIND=" + bind,
		"ADAPTIVE=1", "QUALITY=auto", "FPS=30", "MAX_FPS=60", "KBPS=" + strconv.Itoa(webCeiling),
		// Bound frames already committed to an ordered browser stream on a handoff.
		"GFX_FRAMES_IN_FLIGHT=4", "RELAY_FEEDBACK=1",
		"HWACCEL=auto", "EXPERIMENTAL_CODEC=auto", "UDP=1", "CONTROL=1", "CURSOR=1",
	} {
		env = append(env, "FREERDP_SHADOW_"+v)
	}
	return env
}

func withShadow(ctx context.Context, o options, run func(context.Context, target) error) error {
	if o.relayOnly != "" {
		t, err := loadTarget(o.relayOnly)
		if err != nil {
			return err
		}
		return run(ctx, t)
	}
	portal := o.packaged && !o.local && waylandSession()
	if !portal && !regexp.MustCompile(`^:[0-9]+(\.[0-9]+)?$`).MatchString(o.display) {
		return errors.New("a local X11 DISPLAY is required")
	}
	runtime := ""
	var locks []*os.File
	var info desktopInfo
	if !o.local {
		runtime = os.Getenv("XDG_RUNTIME_DIR")
		lock, err := claimLayout(runtime)
		if err != nil {
			return err
		}
		defer lock.Close()
		locks = append(locks, lock)
		if portal {
			lease, err := portalLease()
			if err != nil {
				return err
			}
			if lease != nil {
				defer lease.Close()
				locks = append(locks, lease)
			}
			windowDir := filepath.Join(runtime, windows)
			if err := os.Mkdir(windowDir, 0700); err != nil && !errors.Is(err, os.ErrExist) {
				return err
			}
			if !desktopRuntime(windowDir) {
				return errors.New("unsafe window management directory")
			}
			lease, err = layoutLock(filepath.Join(windowDir, "lock"), true)
			if err != nil {
				return err
			}
			defer lease.Close()
			locks = append(locks, lease)
		}
		if err := retryRecovery(o, runtime, portal); err != nil {
			return err
		}
		if portal {
			info, err = probeDesktop(ctx, o, "select")
			if err != nil {
				return err
			}
		}
	}
	dir, err := os.MkdirTemp(runtime, "crdp-web-")
	if err != nil {
		return err
	}
	defer cleanupDesktop(o, dir, portal)
	if !o.local {
		if err := os.WriteFile(filepath.Join(dir, ownerFile), []byte(desktopID(o, portal)), 0600); err != nil {
			return err
		}
	}
	dynamic, err := loopbackPort()
	if err != nil {
		return err
	}
	base, err := loopbackPort()
	if err != nil {
		return err
	}
	if base == dynamic {
		return errors.New("ephemeral port collision, retry")
	}
	bind := fmt.Sprintf("127.0.0.1 %d lo", dynamic)
	// Virtual output grants require the physical session first. A startup
	// binding would bypass the explicit "yes" approval transaction.
	startup := bind
	port := dynamic
	if portal || o.fixed {
		startup = ""
		port = base
	}
	t, err := credentials(dir, port)
	if err != nil {
		return err
	}
	t.runtime = dir
	binary := o.shadow
	args := []string{"/subsystem:X11", "/monitors:" + strconv.Itoa(o.monitor)}
	env := shadowEnv(dir, o.display, startup)
	if portal {
		unregister, err := portalIdentity(ctx, runtime, dir)
		if err != nil {
			return err
		}
		defer unregister()
		binary = o.portal
		args = []string{"/subsystem:portal"}
		env, err = info.portalEnv(env, o, runtime, dir)
		if err != nil {
			return err
		}
		log.Printf("Approve screen and remote control on %s. Select only %s.", info.Platform, info.Monitor)
	}
	args = append(args,
		"/bind-address:127.0.0.1", "/port:"+strconv.Itoa(base),
		"/sec:nla", "+auth", "/sam-file:"+filepath.Join(dir, "SAM"),
		"+may-view", "+may-interact", "/max-connections:1", "/log-level:WARN")
	cmd := exec.Command(binary, args...)
	cmd.Env = env
	desktop := runtime
	if o.local {
		// Headless tests must explicitly supply a private synthetic runtime.
		desktop = os.Getenv("WEB_TEST_RUNTIME")
		test, _ := os.Stat(desktop)
		host, _ := os.Stat(os.Getenv("XDG_RUNTIME_DIR"))
		if test == nil || (host != nil && os.SameFile(test, host)) {
			desktop = ""
		}
	}
	if desktopRuntime(desktop) {
		cmd.Env = append(cmd.Env, "PULSE_SERVER=unix:"+filepath.Join(desktop, "pulse/native"),
			"PIPEWIRE_RUNTIME_DIR="+desktop,
			"FREERDP_SHADOW_AUDIO=1", "FREERDP_SHADOW_MICROPHONE=1",
			"FREERDP_SHADOW_CAMERA=pipewire", "FREERDP_SHADOW_CAMERA_DEVICE=all",
			"FREERDP_SHADOW_CAMERA_SIZE=1920x1080")
		defer forwardLocation(ctx, desktop, dir)()
	}
	o.console.watch(cmd, "Shadow")
	cmd.ExtraFiles = locks
	child, err := startChild(cmd)
	if err != nil {
		return err
	}
	defer child.stop()
	timeout := 10 * time.Second
	if portal {
		timeout = 200 * time.Second
	}
	deadline := time.After(timeout)
	for !listenerReady(dir, startup) || (portal && !portalReady(dir, info.Monitor)) {
		select {
		case <-ctx.Done():
			return nil
		case <-child.done:
			return errors.New("shadow exited during startup, check the selected monitor and display permissions or retry with --log-level debug")
		case <-deadline:
			return errors.New("timed out waiting for the loopback listener and desktop approval")
		case <-time.After(80 * time.Millisecond):
		}
	}
	if portal && !o.fixed {
		ok, err := info.enableDynamic(ctx, o, dir, bind, cmd.Env)
		if err != nil {
			return err
		}
		if ok {
			t.Port = dynamic
		}
		if !portalReady(dir, info.Monitor) || (!ok && !listenerReady(dir, "")) {
			return errors.New("desktop changed during virtual monitor approval")
		}
	}
	if !o.local {
		if err := idleDesktop(runtime); err != nil {
			return err
		}
		if t.Port == base {
			log.Print("Sharing at the existing desktop size")
		} else {
			o.startup("Dynamic resizing available")
		}
	}
	childCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	go func() {
		// A previously idle installed service may gain a client after we start.
		tick := time.NewTicker(250 * time.Millisecond)
		defer tick.Stop()
		for {
			select {
			case <-child.done:
				cancel()
				return
			case <-childCtx.Done():
				return
			case <-tick.C:
				if !o.local && idleDesktop(runtime) != nil {
					log.Print("Another desktop session became active. Closing the web share.")
					cancel()
					return
				}
			}
		}
	}()
	err = run(childCtx, t)
	if ctx.Err() == nil && childCtx.Err() != nil {
		return errors.New("shadow stopped unexpectedly")
	}
	return err
}
