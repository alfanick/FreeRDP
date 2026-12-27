// SPDX-License-Identifier: Apache-2.0
package main

import (
	"crypto/rand"
	_ "embed"
	"math/big"
	"strings"
)

// Adapted from EFF's Long Wordlist. See eff-words-NOTICE.txt for licensing.
//
//go:embed eff-words.txt
var wordList string

var shareDictionary = strings.Fields(wordList)

// shareWords draws four independent words with replacement. The 7,772
// distinct entries give each temporary share about 51.7 bits of entropy.
func shareWords() string {
	var words [4]string
	limit := big.NewInt(int64(len(shareDictionary)))
	for i := range words {
		index, err := rand.Int(rand.Reader, limit)
		if err != nil {
			panic(err)
		}
		words[i] = shareDictionary[index.Int64()]
	}
	return strings.Join(words[:], "-")
}
