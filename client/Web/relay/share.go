// SPDX-License-Identifier: Apache-2.0
package main

import (
	"fmt"
	"io"
	"log"
	"os"
	"strings"
	"unicode/utf8"

	qrcode "github.com/skip2/go-qrcode"
	"golang.org/x/sys/unix"
)

// stdin may be the pipe feeding share.sh or /dev/null. Measure the actual
// output terminal, including the pane size reported by tmux.
func terminalSize(out io.Writer) (int, int) {
	if f, ok := out.(*os.File); ok && os.Getenv("TERM") != "dumb" {
		if size, err := unix.IoctlGetWinsize(int(f.Fd()), unix.TIOCGWINSZ); err == nil {
			return int(size.Col), int(size.Row)
		}
	}
	return 0, 0
}

func (o options) startup(format string, args ...any) {
	if cols, _ := terminalSize(os.Stdout); cols == 0 || o.check || o.console.level != normal {
		log.Printf(format, args...)
	}
}

func (o options) printShare(out io.Writer, link string) error {
	scope := "Private tailnet"
	switch {
	case o.local:
		scope = "Local test"
	case o.direct != nil:
		scope = "Direct HTTPS (no Tailscale)"
	case o.funnel:
		scope = "Public Funnel (30 minutes)"
	}
	if cols, rows := terminalSize(out); cols > 0 {
		return terminalShare(out, scope, link, cols, rows, os.Getenv("NO_COLOR") == "")
	}

	// Redirected output is also consumed by scripts and the browser harness.
	if !o.local {
		fmt.Fprintln(out, "Access", scope)
	}
	log.Print("Anyone with the four words and address can control the desktop and use sound and clipboard. Ctrl+C to stop.")
	_, err := fmt.Fprintln(out, "URL", link)
	return err
}

func terminalShare(out io.Writer, scope, link string, cols, rows int, color bool) error {
	var b strings.Builder
	paint := func(style, text string) {
		if color {
			b.WriteString("\033[" + style + "m" + text + "\033[0m")
		} else {
			b.WriteString(text)
		}
	}
	pad := func(width int) { b.WriteString(strings.Repeat(" ", max(0, (cols-width)/2))) }
	paint("1;38;2;130;217;178", "✓ ")
	paint("38;2;245;245;232", scope)
	paint("38;2;154;182;176", "  ·  Ctrl+C to stop")
	b.WriteByte('\n')

	// Keep the quiet zone intact. Each block cell holds two vertical modules.
	// Prefer medium error correction, then a smaller code on short terminals.
	// The URL is ASCII and can wrap naturally. Reserve the final cursor row.
	space := rows - 2 - (len(link)+cols-1)/cols
	for _, level := range []qrcode.RecoveryLevel{qrcode.Medium, qrcode.Low} {
		qr, err := qrcode.New(link, level)
		if err != nil {
			return err
		}
		code := qr.ToSmallString(color)
		first, _, _ := strings.Cut(code, "\n")
		width, height := utf8.RuneCountInString(first), strings.Count(code, "\n")
		if width > cols || (rows > 0 && height > space-2 && level == qrcode.Medium) {
			continue
		}
		gap := rows == 0 || height+2 <= space
		if gap {
			b.WriteByte('\n')
		}
		// With explicit colors, draw dark modules on white on any theme.
		for line := range strings.Lines(code) {
			pad(width)
			paint("38;2;12;23;22;48;2;255;255;255", strings.TrimSuffix(line, "\n"))
			b.WriteByte('\n')
		}
		if gap {
			b.WriteByte('\n')
		}
		break
	}
	pad(len(link))
	paint("38;2;147;213;202", link)
	b.WriteByte('\n')
	_, err := io.WriteString(out, b.String())
	return err
}
