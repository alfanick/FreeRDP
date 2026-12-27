// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"errors"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"time"
)

const entryName = "io.github.alfanick.ConsoleRDP.desktop"
const entryText = "[Desktop Entry]\nType=Application\nName=Console RDP Web\nNoDisplay=true\nExec=false\n"

// The host portal resolves an app ID in its own desktop database. Setting
// XDG_DATA_DIRS on Shadow alone cannot register an unpacked share. Temporarily
// expose a non-launching descriptor, leaving installed entries untouched.
func portalIdentity(ctx context.Context, runtime, dir string) (func(), error) {
	noop := func() {}
	home := os.Getenv("XDG_DATA_HOME")
	if !filepath.IsAbs(home) {
		user, err := os.UserHomeDir()
		if err != nil {
			return nil, err
		}
		home = filepath.Join(user, ".local/share")
	}
	apps := filepath.Join(home, "applications")
	link := filepath.Join(apps, entryName)
	target := filepath.Join(dir, entryName)
	if st, err := os.Lstat(link); err == nil {
		// The global layout lock means there cannot be a second active
		// launcher. Repair only our own dangling symlink after a crash.
		to, _ := os.Readlink(link)
		_, missing := os.Stat(link)
		if !errors.Is(missing, os.ErrNotExist) || !ourEntry(st, to, runtime) {
			if missing != nil {
				return nil, errors.New("existing Console RDP desktop entry is unavailable")
			}
			return noop, nil
		}
		if err := os.Remove(link); err != nil {
			return nil, err
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	dirs := os.Getenv("XDG_DATA_DIRS")
	if dirs == "" {
		dirs = "/usr/local/share:/usr/share"
	}
	for _, d := range filepath.SplitList(dirs) {
		if filepath.IsAbs(d) {
			if st, err := os.Stat(filepath.Join(d, "applications", entryName)); err == nil && st.Mode().IsRegular() {
				return noop, nil
			}
		}
	}
	if err := os.WriteFile(target, []byte(entryText), 0600); err != nil {
		return nil, err
	}
	_, err := os.Stat(apps)
	create := errors.Is(err, os.ErrNotExist)
	if err := os.MkdirAll(apps, 0700); err != nil {
		return nil, err
	}
	st, err := os.Stat(apps)
	if err != nil || !st.IsDir() || st.Mode().Perm()&0002 != 0 || st.Sys().(*syscall.Stat_t).Uid != uint32(os.Getuid()) {
		return nil, errors.New("unsafe user applications directory")
	}
	if err := os.Symlink(target, link); err != nil {
		return nil, err
	}
	created, err := os.Lstat(link)
	if err != nil {
		return nil, err
	}
	log.Printf("Using a temporary desktop portal entry at %s", link)
	cleanup := func() {
		to, _ := os.Readlink(link)
		st, err := os.Lstat(link)
		if err == nil && os.SameFile(created, st) && to == target && ourEntry(st, to, runtime) {
			if err := os.Remove(link); err != nil {
				log.Printf("Could not clean up the temporary desktop entry %s", link)
			} else if create {
				os.Remove(apps) // Only if still empty.
			}
		}
	}
	if err := waitForRegistry(ctx); err != nil {
		cleanup()
		return nil, err
	}
	return cleanup, nil
}

// Desktop databases are refreshed asynchronously. A short-lived bus caller
// checks visibility before Shadow tries to open a session. Its registration
// expires with the connection and never requests capture or input.
func waitForRegistry(ctx context.Context) error {
	if _, err := exec.LookPath("busctl"); err != nil {
		return nil
	}
	ctx, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	for {
		cmd := exec.CommandContext(ctx, "busctl", "--user", "call", "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.host.portal.Registry", "Register", "sa{sv}", strings.TrimSuffix(entryName, ".desktop"), "0")
		cmd.Env = append(os.Environ(), "LC_ALL=C")
		reply, err := cmd.CombinedOutput()
		// Older portals do not implement Registry. Shadow handles them
		// through its existing interactive approval path.
		if err == nil || !strings.Contains(string(reply), "App info not found") {
			return nil
		}
		select {
		case <-ctx.Done():
			return errors.New("the desktop portal could not locate the temporary application entry")
		case <-time.After(120 * time.Millisecond):
		}
	}
}

func ourEntry(st os.FileInfo, to, runtime string) bool {
	dir := filepath.Dir(to)
	return st.Mode()&os.ModeSymlink != 0 && st.Sys().(*syscall.Stat_t).Uid == uint32(os.Getuid()) &&
		filepath.Dir(dir) == runtime && filepath.Base(to) == entryName && regexp.MustCompile(`^crdp-web-[0-9]+$`).MatchString(filepath.Base(dir))
}
