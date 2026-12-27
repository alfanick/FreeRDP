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
	path := filepath.Join(runtime, layout)
	f, err := os.OpenFile(path+".lock", os.O_RDWR|os.O_CREATE|syscall.O_NOFOLLOW|syscall.O_NONBLOCK, 0600)
	if err != nil {
		return nil, err
	}
	st, err = f.Stat()
	if err != nil || !st.Mode().IsRegular() || !private(st) || st.Sys().(*syscall.Stat_t).Nlink != 1 || syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		f.Close()
		return nil, errors.New("desktop layout in use, disconnect the dynamic client first")
	}
	for _, name := range []string{layout, "freerdp-shadow-control.sock"} {
		if _, err = os.Lstat(filepath.Join(runtime, name)); !errors.Is(err, os.ErrNotExist) {
			f.Close()
			return nil, errors.New("installed Console RDP appears active or recovery is pending")
		}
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
	_ = c.SetDeadline(time.Now().Add(350 * time.Millisecond))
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
	return shadowStatus(dir, "console-rdp-dynamic.sock", &st) && st.Listening && st.Binding == bind && !st.RestoreFailed
}

func shadowEnv(dir, display, bind string) []string {
	env := []string{"XDG_RUNTIME_DIR=" + dir, "XDG_CONFIG_HOME=" + dir, "DISPLAY=" + display}
	for _, item := range os.Environ() {
		key, _, _ := strings.Cut(item, "=")
		if strings.HasPrefix(key, "FREERDP_") || strings.HasPrefix(key, "WLOG_") ||
			strings.HasPrefix(key, "PULSE_") || strings.HasPrefix(key, "PIPEWIRE_") ||
			key == "WEB_TEST_RUNTIME" || key == "DISPLAY" || key == "XDG_RUNTIME_DIR" || key == "XDG_CONFIG_HOME" {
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
	if !regexp.MustCompile(`^:[0-9]+(\.[0-9]+)?$`).MatchString(o.display) {
		return errors.New("a local X11 DISPLAY is required")
	}
	runtime := ""
	var lock *os.File
	if !o.local {
		runtime = os.Getenv("XDG_RUNTIME_DIR")
		var err error
		lock, err = claimLayout(runtime)
		if err != nil {
			return err
		}
		defer lock.Close()
	}
	dir, err := os.MkdirTemp(runtime, "crdp-web-")
	if err != nil {
		return err
	}
	defer func() {
		if _, err := os.Lstat(filepath.Join(dir, layout)); !errors.Is(err, os.ErrNotExist) {
			os.Remove(filepath.Join(dir, "SAM"))
			os.RemoveAll(filepath.Join(dir, "freerdp"))
			log.Printf("Layout recovery still pending. Preserved private journal in %s", dir)
			return
		}
		os.RemoveAll(dir)
	}()
	o.console.printf(logDebug, "Starting private X11 shadow")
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
	t, err := credentials(dir, dynamic)
	if err != nil {
		return err
	}
	t.runtime = dir
	bind := fmt.Sprintf("127.0.0.1 %d lo", dynamic)
	cmd := exec.Command(o.shadow,
		"/bind-address:127.0.0.1", "/port:"+strconv.Itoa(base),
		"/subsystem:X11", "/monitors:"+strconv.Itoa(o.monitor),
		"/sec:nla", "+auth", "/sam-file:"+filepath.Join(dir, "SAM"),
		"+may-view", "+may-interact", "/max-connections:1", "/log-level:WARN")
	cmd.Env = shadowEnv(dir, o.display, bind)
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
	if lock != nil {
		cmd.ExtraFiles = []*os.File{lock}
	}
	child, err := startChild(cmd)
	if err != nil {
		return err
	}
	defer func() {
		child.stop()
		if _, err := os.Lstat(filepath.Join(dir, layout)); err == nil {
			recovery, cancel := context.WithTimeout(context.Background(), 15*time.Second)
			defer cancel()
			recoverCmd := exec.CommandContext(recovery, o.shadow, "/dynamic-recover")
			recoverCmd.Env = cmd.Env
			o.console.watch(recoverCmd, "Layout recovery")
			if err = recoverCmd.Run(); err != nil {
				o.console.printf(logError, "Layout recovery failed")
			}
		}
	}()
	deadline := time.After(10 * time.Second)
	for !listenerReady(dir, bind) {
		select {
		case <-ctx.Done():
			return nil
		case <-child.done:
			return errors.New("shadow exited during startup, check the selected X11 monitor and display permissions or retry with --log-level debug")
		case <-deadline:
			return errors.New("dynamic loopback listener unavailable")
		case <-time.After(80 * time.Millisecond):
		}
	}
	childCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	go func() {
		select {
		case <-child.done:
			cancel()
		case <-childCtx.Done():
		}
	}()
	err = run(childCtx, t)
	if ctx.Err() == nil && childCtx.Err() != nil {
		return errors.New("shadow stopped unexpectedly")
	}
	return err
}
