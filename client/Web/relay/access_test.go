// SPDX-License-Identifier: Apache-2.0
package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"strings"
	"sync"
	"testing"
	"testing/synctest"
	"time"
)

func accessRequest(r *relay, path, candidate, sessionID, body string) *httptest.ResponseRecorder {
	req := httptest.NewRequest(http.MethodPost, r.origin.String()+"/api/"+path, strings.NewReader(body))
	req.Header.Set("Authorization", "Bearer "+candidate)
	req.Header.Set("X-RDP-Session", sessionID)
	w := httptest.NewRecorder()
	r.ServeHTTP(w, req)
	return w
}

func TestShareGuessLimit(t *testing.T) {
	for _, public := range []bool{false, true} {
		synctest.Test(t, func(t *testing.T) {
			r := &relay{ctx: t.Context(), origin: &url.URL{Scheme: "https", Host: "example.test"},
				token: "apple-tree-lake-cloud", public: public}
			// Valid requests do not deplete the budget.
			for range guessBurst + 1 {
				if w := accessRequest(r, "close", r.token, "", "{}"); w.Code != 204 {
					t.Fatalf("unexpected valid request status %d", w.Code)
				}
			}

			// One shared budget, even when attempts arrive at the same instant.
			paths := []string{"offer", "stats", "close", "diagnostic", "unknown"}
			var wg sync.WaitGroup
			results := make([]*httptest.ResponseRecorder, guessBurst*4)
			for i := range results {
				wg.Go(func() {
					results[i] = accessRequest(r, paths[i%len(paths)], "wrong-phrase", "invalid", "{}")
				})
			}
			wg.Wait()
			checked := 0
			for _, w := range results {
				switch w.Code {
				case 401:
					checked++
				case 429:
					if w.Header().Get("Retry-After") != "5" {
						t.Fatal("missing retry guidance")
					}
				default:
					t.Fatalf("unexpected rejection status %d", w.Code)
				}
				if strings.Contains(w.Body.String(), r.token) || strings.Contains(w.Body.String(), "wrong-phrase") {
					t.Fatal("credential echoed")
				}
			}
			if checked != guessBurst {
				t.Fatalf("checked %d guesses, want %d", checked, guessBurst)
			}

			r.current = &session{ctx: t.Context(), id: secret()}
			for _, p := range paths {
				if w := accessRequest(r, p, r.token, "invalid", "{}"); w.Code != 429 {
					t.Fatalf("valid phrase exposed during throttle on %s: %d", p, w.Code)
				}
			}
			if w := accessRequest(r, "offer", r.token, r.current.id, "{}"); w.Code != 429 {
				t.Fatal("session ID bypassed offer throttling")
			}
			if w := accessRequest(r, "close", "wrong", r.current.id, "{}"); w.Code != 401 {
				t.Fatal("active session allowed without correct phrase")
			}
			if w := accessRequest(r, "close", r.token, r.current.id, "{}"); w.Code != 204 {
				t.Fatalf("active session blocked: %d", w.Code)
			}

			// Throttled attempts cannot push the deadline back.
			time.Sleep(guessInterval - time.Nanosecond)
			if w := accessRequest(r, "offer", "wrong", "", "{}"); w.Code != 429 {
				t.Fatal("early refill")
			}
			time.Sleep(time.Nanosecond)
			if w := accessRequest(r, "close", r.token, "", "{}"); w.Code != 204 {
				t.Fatal("no refill")
			}
			if w := accessRequest(r, "offer", "wrong", "", "{}"); w.Code != 401 {
				t.Fatal("success consumed the budget")
			}
			if w := accessRequest(r, "offer", "wrong", "", "{}"); w.Code != 429 {
				t.Fatal("success reset the budget")
			}
		})
	}
}

func TestPrivateViewerWebRTCFallback(t *testing.T) {
	r := fixture(t)
	defer r.shutdown()
	exe, err := os.Executable()
	check(t, err)
	r.workerArgv = []string{exe}
	w := accessRequest(r, "offer", r.token, "", `{"type":"websocket","viewer":true,"tiles":true,"width":1280,"height":720}`)
	var out map[string]any
	check(t, json.Unmarshal(w.Body.Bytes(), &out))
	if w.Code != http.StatusOK || out["webrtc"] != true || out["session"] == nil {
		t.Fatal("missing private fallback hint")
	}
}
