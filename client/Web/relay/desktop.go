// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"time"
)

//go:embed desktop_probe.py
var desktopProbe string

func waylandSession() bool {
	session := strings.ToLower(os.Getenv("XDG_SESSION_TYPE"))
	return session == "wayland" || (session != "x11" && os.Getenv("WAYLAND_DISPLAY") != "")
}

type desktopInfo struct {
	Platform, Monitor string
	Clipboard         bool
}

func probeDesktop(ctx context.Context, o options, operation string) (desktopInfo, error) {
	var info desktopInfo
	if waylandSession() {
		if o.monitor != 0 {
			return info, errors.New("use --connector to choose a Wayland output")
		}
	} else if o.connector != "" {
		return info, errors.New("use --monitor to choose an X11 output")
	} else if !regexp.MustCompile(`^:[0-9]+(\.[0-9]+)?$`).MatchString(o.display) {
		return info, errors.New("a local X11 DISPLAY is required")
	}
	cmd := exec.CommandContext(ctx, "python3", "-I", "-B", "-c", desktopProbe, o.setup, operation, o.connector)
	cmd.Stderr = os.Stderr
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = 2 * time.Second
	output, err := cmd.Output()
	if err != nil {
		return info, fmt.Errorf("desktop %s failed: %w", operation, err)
	}
	if err := json.Unmarshal(output, &info); err != nil || info.Platform == "" {
		return info, errors.New("invalid desktop probe response")
	}
	return info, nil
}

const windows = "console-rdp-windows"
const waylandJournal = windows + "/layout.json"

func idleDesktop(runtime string) error {
	for _, name := range []string{layout, waylandJournal, "freerdp-shadow-control.sock"} {
		if _, err := os.Lstat(filepath.Join(runtime, name)); !errors.Is(err, os.ErrNotExist) {
			return errors.New("installed Console RDP appears active or recovery is pending")
		}
	}
	return nil
}

// Portal Shadow holds this directory lock even while waiting for its first
// peer. Never try to use its grant or stop it to make room for a web share.
func portalLease() (*os.File, error) {
	home, err := os.UserHomeDir()
	if err != nil {
		return nil, err
	}
	path := filepath.Join(home, ".config/console-rdp/wayland")
	f, err := os.OpenFile(path, os.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW, 0)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil || !private(st) || syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		f.Close()
		return nil, errors.New("the installed Wayland service owns the desktop or its approval directory is unsafe")
	}
	return f, nil
}

func layoutLock(path string, create bool) (*os.File, error) {
	flags := os.O_RDWR | syscall.O_NOFOLLOW | syscall.O_NONBLOCK
	if create {
		flags |= os.O_CREATE
	}
	f, err := os.OpenFile(path, flags, 0600)
	if !create && errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil || !st.Mode().IsRegular() || !private(st) || st.Sys().(*syscall.Stat_t).Nlink != 1 || syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		f.Close()
		return nil, errors.New("desktop layout in use, disconnect the dynamic client first")
	}
	return f, nil
}

func desktopCheck(o options) error {
	runtime := os.Getenv("XDG_RUNTIME_DIR")
	if !desktopRuntime(runtime) {
		return errors.New("XDG_RUNTIME_DIR must be a private desktop runtime directory")
	}
	if err := idleDesktop(runtime); err != nil {
		return err
	}
	for _, name := range []string{layout + ".lock", windows + "/lock"} {
		lock, err := layoutLock(filepath.Join(runtime, name), false)
		if err != nil {
			return err
		}
		if lock != nil {
			lock.Close()
		}
	}
	if waylandSession() {
		lock, err := portalLease()
		if err != nil {
			return err
		}
		if lock != nil {
			lock.Close()
		}
	}
	if o.check {
		if err := retryRecovery(o, runtime, waylandSession()); err != nil {
			return err
		}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	info, err := probeDesktop(ctx, o, "check")
	if err == nil && o.check && info.Monitor != "" {
		log.Printf("%s outputs · %s", info.Platform, info.Monitor)
	}
	return err
}

// Keep compositor, user bus and PipeWire connections in the original login.
// All Shadow control sockets, credentials, portal grants and layout state
// belong to the launcher's new private runtime, even for an installed pair.
func (d desktopInfo) portalEnv(env []string, o options, runtime, dir string) ([]string, error) {
	wayland := os.Getenv("WAYLAND_DISPLAY")
	if !filepath.IsAbs(wayland) {
		wayland = filepath.Join(runtime, wayland)
	}
	bus := os.Getenv("DBUS_SESSION_BUS_ADDRESS")
	if bus == "" {
		bus = "unix:path=" + filepath.Join(runtime, "bus")
	}
	state := filepath.Join(dir, "portal")
	if err := os.Mkdir(state, 0700); err != nil {
		return nil, err
	}
	env = append(env,
		"WAYLAND_DISPLAY="+wayland, "XDG_SESSION_TYPE=wayland", "DBUS_SESSION_BUS_ADDRESS="+bus,
		"FREERDP_SHADOW_WEB_DESKTOP_RUNTIME="+runtime,
		"FREERDP_SHADOW_PORTAL_MONITOR="+d.Monitor,
		"FREERDP_SHADOW_PORTAL_STATE="+state,
		"FREERDP_SHADOW_PORTAL_STATUS="+filepath.Join(dir, "console-rdp-portal.status"),
		"FREERDP_SHADOW_DYNAMIC_HELPER="+o.helper)
	if d.Platform == "Hyprland" {
		env = append(env, "FREERDP_SHADOW_HYPRLAND_INPUT=1")
		if d.Clipboard {
			env = append(env, "FREERDP_SHADOW_HYPRLAND_CLIPBOARD=1", "FREERDP_SHADOW_CLIPBOARD=1")
		} else {
			env = append(env, "FREERDP_SHADOW_CLIPBOARD=0")
		}
	}
	return env, nil
}

func portalReady(dir, monitor string) bool {
	data, err := os.ReadFile(filepath.Join(dir, "console-rdp-portal.status"))
	if err != nil {
		return false
	}
	return strings.HasPrefix(string(data), "state=ready\nmonitor="+monitor+"\n")
}

// Always ask locally before falling back. A denied physical screen or input
// request never reaches this function, since Shadow exits before readiness.
func (d desktopInfo) fixedFallback(ctx context.Context, why string) error {
	if ctx.Err() != nil {
		return ctx.Err()
	}
	log.Print(why)
	var cmd *exec.Cmd
	message := "Dynamic resizing is unavailable. Share " + d.Monitor + " at its current size for this session?"
	if _, err := exec.LookPath("kdialog"); err == nil && d.Platform == "KDE Plasma" {
		cmd = exec.CommandContext(ctx, "kdialog", "--title", "Console RDP Web", "--yesno", message)
	} else {
		cmd = exec.CommandContext(ctx, "zenity", "--question", "--default-cancel", "--no-markup", "--title=Console RDP Web", "--text="+message)
	}
	cmd.Env = append(os.Environ(), "GDK_BACKEND=wayland", "QT_QPA_PLATFORM=wayland")
	if err := cmd.Run(); err != nil {
		return errors.New("fixed-size share not approved, use --fixed for a fixed-size session")
	}
	return nil
}

func (d desktopInfo) enableDynamic(ctx context.Context, o options, dir, bind string, env []string) (bool, error) {
	log.Printf("Approve window management for %s on the local desktop.", d.Monitor)
	approval := exec.CommandContext(ctx, o.helper, "approve", d.Monitor)
	approval.Env = env
	approval.Stderr = os.Stderr
	// End the local consent dialog together with its one-shot adapter.
	approval.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	approval.Cancel = func() error { return syscall.Kill(-approval.Process.Pid, syscall.SIGTERM) }
	approval.WaitDelay = 2 * time.Second
	if err := approval.Run(); err != nil {
		return false, d.fixedFallback(ctx, "Window management unavailable.")
	}
	log.Print("In the extra screen picker, choose the virtual output, allow remote control and remember it for this share.")
	var reply struct {
		Error, Binding string
		Listening      bool
		RestoreFailed  bool `json:"restore_failed"`
	}
	if !shadowRequest(ctx, dir, "console-rdp-dynamic.sock", "yes "+bind, &reply) {
		return false, errors.New("no response to virtual display approval")
	}
	if reply.Error != "" {
		if _, err := os.Lstat(filepath.Join(dir, waylandJournal)); !errors.Is(err, os.ErrNotExist) {
			return false, errors.New("virtual display cleanup pending")
		}
		return false, d.fixedFallback(ctx, reply.Error)
	}
	if !reply.Listening || reply.Binding != bind || reply.RestoreFailed {
		return false, errors.New("dynamic listener did not confirm the loopback binding")
	}
	return true, nil
}

// Both providers validate the original display or compositor identity before
// replaying a saved layout. Never pass a path or monitor from a browser.
func recoverDesktop(o options, dir string, portal bool) error {
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	var cmd *exec.Cmd
	env := shadowEnv(dir, o.display, "")
	if portal {
		data, err := os.ReadFile(filepath.Join(dir, waylandJournal))
		var state struct{ Source string }
		if err != nil || json.Unmarshal(data, &state) != nil || state.Source == "" {
			return errors.New("invalid Wayland recovery journal")
		}
		cmd = exec.CommandContext(ctx, o.helper, "recover", state.Source)
		env = append(env, "FREERDP_SHADOW_WEB_DESKTOP_RUNTIME="+filepath.Dir(dir))
	} else {
		cmd = exec.CommandContext(ctx, o.shadow, "/dynamic-recover")
	}
	cmd.Env = env
	o.console.watch(cmd, "Layout recovery")
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("cannot restore desktop layout: %w", err)
	}
	return nil
}

func journalExists(dir string, portal bool) bool {
	name := layout
	if portal {
		name = waylandJournal
	}
	_, err := os.Lstat(filepath.Join(dir, name))
	return !errors.Is(err, os.ErrNotExist)
}

func cleanupDesktop(o options, dir string, portal bool) {
	if journalExists(dir, portal) {
		// Remove all credentials regardless of compositor recovery success.
		for _, name := range []string{"SAM", "freerdp", "portal"} {
			os.RemoveAll(filepath.Join(dir, name))
		}
		if recoverDesktop(o, dir, portal) != nil || journalExists(dir, portal) {
			log.Printf("Layout recovery pending in %s. Retry the share after local unlock.", dir)
			return
		}
	}
	os.RemoveAll(dir)
}

const ownerFile = ".console-rdp-web"

func desktopID(o options, portal bool) string {
	if portal {
		return "wayland " + os.Getenv("WAYLAND_DISPLAY")
	}
	return "x11 " + o.display
}

func retryRecovery(o options, runtime string, portal bool) error {
	entries, err := os.ReadDir(runtime)
	if err != nil {
		return err
	}
	for _, e := range entries {
		if !e.IsDir() || !strings.HasPrefix(e.Name(), "crdp-web-") {
			continue
		}
		dir := filepath.Join(runtime, e.Name())
		if !desktopRuntime(dir) {
			continue
		}
		// Never clean an unrelated directory just because the prefix matches.
		path := filepath.Join(dir, ownerFile)
		st, err := os.Lstat(path)
		if err != nil || !private(st) || !st.Mode().IsRegular() || st.Size() > 4096 {
			continue
		}
		data, err := os.ReadFile(path)
		if err != nil || string(data) != desktopID(o, portal) {
			continue
		}
		if !o.check {
			if journalExists(dir, portal) {
				log.Print("Retrying recovery of a previous web share")
			}
			cleanupDesktop(o, dir, portal)
		}
		if journalExists(dir, portal) {
			return fmt.Errorf("unresolved layout recovery at %s", dir)
		}
	}
	return nil
}
