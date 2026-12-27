// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

// Set by release builds. The developer launcher retains its isolated harness.
var productVersion string

func (o *options) packagedPaths() error {
	executable, err := os.Executable()
	if err != nil {
		return err
	}
	dir := filepath.Dir(executable)
	core := filepath.Join(dir, "..", "console-rdp")
	o.packaged = true
	o.assets = filepath.Join(dir, "dist")
	o.shadow = filepath.Join(core, "x11", "shadow")
	o.portal = filepath.Join(core, "portal", "shadow")
	o.helper = filepath.Join(core, "dynamic", "desktop.py")
	o.setup = filepath.Join(core, "console-rdp-setup.py")
	return nil
}

func (o options) worker() string {
	if o.packaged {
		return filepath.Join(filepath.Dir(o.assets), "web-native")
	}
	return workerPath
}

func preflight(ctx context.Context, o options) error {
	if os.Geteuid() == 0 {
		return errors.New("run as your regular desktop user")
	}
	log.Printf("Console RDP Web %s", productVersion)
	for _, tool := range []string{"tailscale", "python3"} {
		if _, err := exec.LookPath(tool); err != nil {
			return fmt.Errorf("%s is required. Install it and retry", tool)
		}
	}
	_, fallback := o.mapping()
	origin, _, err := tailnet(ctx, fallback)
	if err != nil {
		return err
	}
	log.Printf("✓ Tailscale connected · port %s available", httpsPort(origin))
	shadow, desktop := o.shadow, "X11"
	if waylandSession() {
		shadow, desktop = o.portal, "Wayland"
	}
	files := []string{shadow, o.worker(), o.setup, filepath.Join(o.assets, "index.html")}
	switch o.mode {
	case "wasm", "udp", "websocket":
		files = append(files, filepath.Join(o.assets, "freerdp.js"), filepath.Join(o.assets, "freerdp.wasm"))
	}
	for _, file := range files {
		if st, err := os.Stat(file); err != nil || !st.Mode().IsRegular() {
			return fmt.Errorf("missing %s runtime file %s, check the matching Console RDP backend and web package", desktop, file)
		}
	}
	if _, err := exec.LookPath("ldd"); err == nil {
		for _, file := range []string{shadow, o.worker()} {
			out, err := exec.CommandContext(ctx, "ldd", file).CombinedOutput()
			var missing []string
			for line := range strings.Lines(string(out)) {
				if strings.Contains(line, "not found") {
					missing = append(missing, strings.TrimSpace(line))
				}
			}
			if len(missing) > 0 {
				return fmt.Errorf("missing runtime libraries for %s. Install their distribution packages and retry\n%s", file, strings.Join(missing, "\n"))
			}
			if err != nil {
				return fmt.Errorf("cannot check libraries for %s: %w", file, err)
			}
		}
	}
	if err := exec.CommandContext(ctx, o.worker(), "--check").Run(); err != nil {
		return fmt.Errorf("native web worker failed its startup check: %w", err)
	}
	if err := desktopCheck(o); err != nil {
		return err
	}
	log.Printf("✓ %s desktop available", desktop)
	return nil
}
