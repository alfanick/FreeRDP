// SPDX-License-Identifier: Apache-2.0
package main

import (
	"regexp"
	"strings"
	"testing"
)

func TestShareWords(t *testing.T) {
	if got := len(shareDictionary); got != 7772 {
		t.Fatalf("unexpected dictionary size %d", got)
	}
	valid := regexp.MustCompile("^[a-z]{3,9}$")
	known := make(map[string]bool, len(shareDictionary))
	for _, word := range shareDictionary {
		if !valid.MatchString(word) || known[word] {
			t.Fatalf("invalid or duplicate dictionary entry %q", word)
		}
		known[word] = true
	}
	for range 64 {
		words := strings.Split(shareWords(), "-")
		if len(words) != 4 {
			t.Fatal("expected exactly four hyphen-separated words")
		}
		for _, word := range words {
			if !known[word] {
				t.Fatal("unexpected word in generated share link")
			}
		}
	}
}
