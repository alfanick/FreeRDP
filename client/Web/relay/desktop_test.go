// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func syntheticLogin(t *testing.T) string {
	t.Helper()
	// AF_UNIX paths must fit in 108 bytes including the ephemeral subdirectory.
	dir, err := os.MkdirTemp("", "web-test-")
	check(t, err)
	t.Cleanup(func() { os.RemoveAll(dir) })
	t.Setenv("XDG_RUNTIME_DIR", dir)
	t.Setenv("HOME", dir)
	t.Setenv("XDG_DATA_HOME", filepath.Join(dir, "data"))
	t.Setenv("XDG_DATA_DIRS", filepath.Join(dir, "system"))
	t.Setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path="+filepath.Join(dir, "bus"))
	t.Setenv("WAYLAND_DISPLAY", "wayland-test")
	t.Setenv("XDG_SESSION_TYPE", "wayland")
	t.Setenv("PATH", dir+":"+os.Getenv("PATH"))
	return dir
}

func TestWebOwnership(t *testing.T) {
	dir := syntheticLogin(t)
	state := filepath.Join(dir, ".config/console-rdp/wayland")
	check(t, os.MkdirAll(state, 0700))
	f, err := portalLease()
	check(t, err)
	if _, err = portalLease(); err == nil {
		t.Fatal("ignored active portal lease")
	}
	check(t, f.Close())
	check(t, os.Mkdir(filepath.Join(dir, windows), 0700))
	check(t, os.WriteFile(filepath.Join(dir, waylandJournal), nil, 0600))
	if _, err = claimLayout(dir); err == nil {
		t.Fatal("ignored installed Wayland recovery")
	}
}

func TestTemporaryWebRecovery(t *testing.T) {
	dir := syntheticLogin(t)
	o := options{display: ":92", shadow: filepath.Join(dir, "recover"), check: true}
	session := filepath.Join(dir, "crdp-web-1")
	check(t, os.Mkdir(session, 0700))
	check(t, os.WriteFile(filepath.Join(session, layout), nil, 0600))
	check(t, os.WriteFile(filepath.Join(session, "SAM"), nil, 0600))
	check(t, os.WriteFile(filepath.Join(session, ownerFile), []byte(desktopID(o, false)), 0600))
	if retryRecovery(o, dir, false) == nil {
		t.Fatal("missing diagnostic")
	}
	if _, err := os.Stat(filepath.Join(session, "SAM")); err != nil {
		t.Fatal("check mutated state")
	}
	o.check = false
	if retryRecovery(o, dir, false) == nil {
		t.Fatal("ignored recover error")
	}
	if _, err := os.Stat(filepath.Join(session, "SAM")); !os.IsNotExist(err) {
		t.Fatal("credentials retained")
	}
	check(t, os.WriteFile(o.shadow, []byte("#!/bin/sh\ntest \"$1\" = /dynamic-recover && rm \"$XDG_RUNTIME_DIR/console-rdp-x11.layout\"\n"), 0700))
	check(t, retryRecovery(o, dir, false))
	if _, err := os.Stat(session); !os.IsNotExist(err) {
		t.Fatal("temporary runtime retained")
	}
}

// Emulate only the two server-side status interfaces. Exercise the actual
// packaged launcher, monitor selection, local consent and shutdown paths.
const testPortal = `#!/usr/bin/env python3
import json, os, socket, sys
from pathlib import Path
if sys.argv[1:] == ["/portal-monitors"]:
    print("DP-1\t1920x1080")
    sys.exit(0)
e = os.environ
runtime = Path(e["XDG_RUNTIME_DIR"])
login = Path(e["FREERDP_SHADOW_WEB_DESKTOP_RUNTIME"])
assert runtime.parent == login
assert e["WAYLAND_DISPLAY"] == str(login / "wayland-test")
assert e["PIPEWIRE_RUNTIME_DIR"] == str(login)
assert Path(e["FREERDP_SHADOW_PORTAL_STATE"]).parent == runtime
assert e["FREERDP_SHADOW_PORTAL_MONITOR"] == "DP-1"
assert e["FREERDP_SHADOW_DYNAMIC_BIND"] == ""
assert "/subsystem:portal" in sys.argv and "/bind-address:127.0.0.1" in sys.argv
assert e["FREERDP_SHADOW_INTERFACE"] == "lo"
if e["XDG_CURRENT_DESKTOP"]=="Hyprland":
    assert e["FREERDP_SHADOW_HYPRLAND_INPUT"]=="1"
    assert "FREERDP_SHADOW_HYPRLAND_CLIPBOARD" not in e
    assert e["FREERDP_SHADOW_CLIPBOARD"]=="0"
(login/"base").write_text(next(x[6:] for x in sys.argv if x.startswith("/port:")))
if "DENY_SCREEN" in e:
    sys.exit(77)
Path(e["FREERDP_SHADOW_PORTAL_STATUS"]).write_text("state=ready\nmonitor=DP-1\n")
sock = socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
path = runtime/"console-rdp-dynamic.sock"
sock.bind(str(path))
path.chmod(0o600)
binding=""
while True:
    msg, addr = sock.recvfrom(256)
    if msg.startswith(b"yes "):
        assert (login/"approved").is_file()
        binding=msg.decode()[4:]
        host,port,iface=binding.split()
        assert host=="127.0.0.1" and iface=="lo"
        (login/"dynamic").write_text(port)
    else:
        assert msg==b"status"
    sock.sendto(json.dumps(dict(listening=bool(binding),binding=binding,restore_failed=False)).encode(),addr)
`

func TestTemporaryPortal(t *testing.T) {
	for _, test := range []struct{ desktop, mode string }{
		{"KDE", "dynamic"}, {"GNOME", "fallback"}, {"Hyprland", "dynamic"},
		{"GNOME", "fixed"}, {"KDE", "denied"},
	} {
		t.Run(test.desktop+"-"+test.mode, func(t *testing.T) {
			dir := syntheticLogin(t)
			t.Setenv("XDG_CURRENT_DESKTOP", test.desktop)
			s, err := net.Listen("unix", filepath.Join(dir, "wayland-test"))
			check(t, err)
			defer s.Close()
			setup, err := filepath.Abs("../../../packaging/console-rdp/runtime/console-rdp-setup.py")
			check(t, err)
			o := options{packaged: true, check: true, portal: filepath.Join(dir, "portal/shadow"), helper: filepath.Join(dir, "desktop.py"), setup: filepath.Join(dir, "setup.py"), fixed: test.mode == "fixed"}
			check(t, os.Symlink(setup, o.setup))
			check(t, os.Mkdir(filepath.Dir(o.portal), 0700))
			check(t, os.WriteFile(o.portal, []byte(testPortal), 0700))
			// Only the local test approval helpers are placed on PATH.
			helper := "#!/bin/sh\ntest \"$1\" = approve && test \"$2\" = DP-1 && touch \"$HOME/approved\"\n"
			if test.mode == "fallback" {
				helper = "#!/bin/sh\nexit 1\n"
			}
			if test.mode == "denied" {
				t.Setenv("DENY_SCREEN", "1")
			}
			check(t, os.WriteFile(o.helper, []byte(helper), 0700))
			dialog := "#!/bin/sh\necho x >>\"$HOME/dialog\"\ncase \"$*\" in *clipboard*) exit 1;; esac\n"
			for _, cmd := range []string{"zenity", "kdialog"} {
				check(t, os.WriteFile(filepath.Join(dir, cmd), []byte(dialog), 0700))
			}
			check(t, desktopCheck(o))
			if _, err := os.Stat(filepath.Join(dir, "dialog")); !os.IsNotExist(err) {
				t.Fatal("preflight requested approval")
			}
			o.check = false
			ctx, cancel := context.WithTimeout(t.Context(), 6*time.Second)
			defer cancel()
			connected := false
			err = withShadow(ctx, o, func(_ context.Context, s target) error {
				connected = true
				file := "base"
				if test.mode == "dynamic" {
					file = "dynamic"
				}
				port, err := os.ReadFile(filepath.Join(dir, file))
				check(t, err)
				if string(port) != fmt.Sprint(s.Port) || s.Hostname != "localhost" {
					t.Fatal("wrong endpoint")
				}
				return nil
			})
			if test.mode == "denied" {
				if connected || err == nil {
					t.Fatal("screen denial ignored")
				}
			} else {
				check(t, err)
				if !connected {
					t.Fatal("no share")
				}
			}
			dialogs, _ := os.ReadFile(filepath.Join(dir, "dialog"))
			n := 0
			if test.mode == "fallback" {
				n = 1
			}
			if test.desktop == "Hyprland" {
				n = 2
			}
			if strings.Count(string(dialogs), "x") != n {
				t.Fatalf("unexpected dialogs %d", n)
			}
			if entries, _ := filepath.Glob(filepath.Join(dir, "crdp-web-*")); len(entries) > 0 {
				t.Fatal("unclean exit")
			}
			if _, err := os.Stat(filepath.Join(dir, ".config")); !os.IsNotExist(err) {
				t.Fatal("wrote installed settings")
			}
		})
	}
}

func TestPortalEntryOwnership(t *testing.T) {
	dir := syntheticLogin(t)
	temp, err := os.MkdirTemp(dir, "crdp-web-")
	check(t, err)
	link := filepath.Join(os.Getenv("XDG_DATA_HOME"), "applications", entryName)
	cleanup, err := portalIdentity(t.Context(), dir, temp)
	check(t, err)
	data, err := os.ReadFile(link)
	check(t, err)
	if string(data) != entryText {
		t.Fatal("incorrect transient desktop entry")
	}
	check(t, os.Remove(link))
	check(t, os.WriteFile(link, []byte("owned by desktop"), 0600))
	cleanup()
	skip, err := portalIdentity(t.Context(), dir, temp)
	check(t, err)
	skip()
	if content, err := os.ReadFile(link); err != nil || string(content) != "owned by desktop" {
		t.Fatal("modified a replacement desktop entry")
	}
	check(t, os.Remove(link))
	check(t, os.Symlink(filepath.Join(dir, "crdp-web-159", entryName), link))
	cleanup, err = portalIdentity(t.Context(), dir, temp)
	check(t, err)
	if dst, err := os.Readlink(link); err != nil || dst != filepath.Join(temp, entryName) {
		t.Fatal("stale link not repaired")
	}
	cleanup()
	if _, err = os.Lstat(link); !os.IsNotExist(err) {
		t.Fatal("temporary desktop entry retained")
	}
	system := filepath.Join(os.Getenv("XDG_DATA_DIRS"), "applications")
	check(t, os.MkdirAll(system, 0755))
	check(t, os.WriteFile(filepath.Join(system, entryName), []byte("installed"), 0644))
	skip, err = portalIdentity(t.Context(), dir, temp)
	check(t, err)
	if _, err = os.Lstat(link); !os.IsNotExist(err) {
		t.Fatal("overrode system desktop entry")
	}
	skip()
}
