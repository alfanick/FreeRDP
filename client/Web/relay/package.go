// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"crypto/rand"
	"errors"
	"fmt"
	"log"
	"math/big"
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

// A public mnemonic. Authorization always requires the independent 256-bit secret.
func shareName() string {
	const adjectives = "amber azure bright calm clear cool coral crisp deep early fair fast fresh gentle golden green happy hidden indigo ivory jade kind late light little lunar mellow misty narrow olive orange pale peach pink quiet red round royal ruby sandy silver snowy soft solar still sunny swift tall tiny warm wild windy winter yellow young"
	const nouns = "apple bay beach birch brook canyon cedar cloud coast comet crane delta dolphin eagle elm fern field finch forest fox frog grove hawk heron hill island lagoon lake leaf maple marsh meadow moon oak ocean otter owl panda park pine plum pond quartz rabbit rain reef ridge river rock rose sail sea seal sky snow sparrow star stone sun tiger trail tree valley wave willow wolf"
	words := make([]string, 4)
	for i, list := range []string{adjectives, nouns, adjectives, nouns} {
		choices := strings.Fields(list)
		n, err := rand.Int(rand.Reader, big.NewInt(int64(len(choices))))
		if err != nil {
			panic(err)
		}
		words[i] = choices[n.Int64()]
	}
	return strings.Join(words, "-")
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
	_, port := o.mapping()
	if _, _, err := tailnet(ctx, port); err != nil {
		return err
	}
	log.Printf("✓ Tailscale connected · port %s available", port)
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
