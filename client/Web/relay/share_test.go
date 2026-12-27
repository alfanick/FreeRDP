// SPDX-License-Identifier: Apache-2.0
package main

import (
	"regexp"
	"strings"
	"testing"
	"unicode/utf8"
)

func TestShareTerminal(t *testing.T) {
	const link = "https://desk.example/#snow-lake-quiet-pine"
	sgr := regexp.MustCompile("\033\\[[0-9;]+m")
	for _, tc := range []struct {
		cols, rows int
		color      bool
	}{
		{64, 24, true}, {80, 24, false}, {119, 36, true}, {24, 24, true},
	} {
		var buf strings.Builder
		check(t, terminalShare(&buf, "Private tailnet", link, tc.cols, tc.rows, tc.color))
		if sgr.MatchString(buf.String()) != tc.color {
			t.Fatal("unexpected ANSI styling")
		}
		lines := strings.Split(strings.TrimSuffix(sgr.ReplaceAllString(buf.String(), ""), "\n"), "\n")
		if lines[0] != "✓ Private tailnet  ·  Ctrl+C to stop" ||
			lines[len(lines)-1] != strings.Repeat(" ", max(0, (tc.cols-len(link))/2))+link {
			t.Fatalf("unexpected header or link at %d columns", tc.cols)
		}
		if tc.cols == 24 {
			if len(lines) != 2 {
				t.Fatal("QR would wrap")
			}
			continue
		}
		if len(lines) >= tc.rows || lines[1] != "" || lines[len(lines)-2] != "" {
			t.Fatalf("incorrect spacing at %d columns", tc.cols)
		}
		code := lines[2 : len(lines)-2]
		width := len(code)*2 - 1
		if width < 29 || !strings.ContainsAny(strings.Join(code, ""), "▀▄") {
			t.Fatal("missing QR")
		}
		for _, line := range code {
			left := (tc.cols - width) / 2
			if !strings.HasPrefix(line, strings.Repeat(" ", left)) || utf8.RuneCountInString(line) != left+width {
				t.Fatalf("QR not centered at %d columns", tc.cols)
			}
		}
	}
}

func TestSharePipe(t *testing.T) {
	const link = "https://desk.example/?mode=udp#snow-lake-quiet-pine"
	var buf strings.Builder
	check(t, (options{funnel: true}).printShare(&buf, link))
	if buf.String() != "Access Public Funnel (30 minutes)\nURL "+link+"\n" {
		t.Fatal("redirected output must have a plain URL line")
	}
}
