// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func pathSample(ms, sent, received, limit uint64) linkSample {
	return linkSample{browserSample: browserSample{SampleMS: ms, Received: received, HTTPRTT: 90},
		at: time.UnixMilli(int64(ms)), sent: sent, limit: limit, target: limit, ack: 120, pending: 2}
}

func TestFeedbackHandoff(t *testing.T) {
	var m delivery
	// A fast initial burst and a very quiet desktop are both sender-limited.
	for _, p := range []linkSample{
		pathSample(500, 3000000, 2800000, webCeiling),
		pathSample(1000, 3010000, 3009000, webCeiling),
		pathSample(1500, 3010000, 3010000, webCeiling),
		pathSample(2000, 3400000, 3010000, webCeiling),
	} {
		if m.update(p) != 0 {
			t.Fatal("low demand or ordinary in-flight bytes lowered the rate")
		}
	}
	// At 1.2 Mbit/s only 75 kB arrive in the next half second. Bytes still
	// pending from the previous report show the consumer can't keep up.
	p := pathSample(2500, 3500000, 3085000, webCeiling)
	if next := m.update(p); next != 720 || m.backlog != 315000 || m.goodput != 1200 {
		t.Fatalf("budget=%d backlog=%d goodput=%d", next, m.backlog, m.goodput)
	}
	m.confirm(p.at, 720)
	if next := m.update(pathSample(2850, 3520000, 3085000, 720)); next != 0 {
		t.Fatal("churned encoder during hold")
	}
	p = pathSample(3750, 3520000, 3085000, 720)
	if next := m.update(p); next != minBudget {
		t.Fatalf("stall produced %d", next)
	}
	m.confirm(p.at, minBudget)
	for _, ms := range []uint64{4100, 4850, 5750, 6199} {
		s := pathSample(ms, 3550000, 3550000, minBudget)
		s.ack = 42
		s.ICERTT = 12
		next := m.update(s)
		if ms < 6100 && next != 0 || ms >= 6100 && next != webCeiling {
			t.Fatalf("unexpected recovery at %d: %d", ms, next)
		}
	}
}

func TestFeedbackHandoffStaleACK(t *testing.T) {
	// Shadow retains its moving ACK average across an idle interval. The
	// first new frames can still report the previous slow path's delay.
	for _, tc := range []struct {
		name                              string
		rtt, ack, buffered, decode, shown uint64
		want                              uint64
	}{
		{"stale", 15, 450, 0, 0, 16, 0},
		{"rising ACK", 15, 500, 0, 0, 16, 1692},
		{"cellular", 95, 450, 0, 0, 16, 1692},
		{"send queue", 15, 450, 64000, 0, 16, 1692},
		{"decode queue", 15, 450, 0, 64000, 16, 1692},
		{"slow presentation", 15, 450, 0, 0, 110, 1692},
	} {
		t.Run(tc.name, func(t *testing.T) {
			var m delivery
			m.update(pathSample(500, 0, 0, webCeiling))
			m.confirm(m.prev.at, minBudget)
			for ms := uint64(1000); ms <= 3000; ms += 500 {
				p := pathSample(ms, 0, 0, minBudget)
				p.HTTPRTT, p.pending, p.ack = 15, 0, 450
				next := m.update(p)
				if ms < 3000 && next != 0 || ms == 3000 && next != webCeiling {
					t.Fatalf("unexpected recovery at %d: %d", ms, next)
				}
			}
			m.confirm(m.prev.at, webCeiling)
			p := pathSample(4000, 264375, 264375, webCeiling) // 2115 kbps
			p.HTTPRTT, p.ack, p.buffered = tc.rtt, tc.ack, tc.buffered
			p.DecodeQueue, p.Presented, p.Present = tc.decode, 1, tc.shown
			if next := m.update(p); next != tc.want {
				t.Fatalf("first burst gave %d, want %d", next, tc.want)
			}
			if tc.want != 0 {
				return
			}
			if m.report != "link1 1000 264375 15 0 0 1 15 0 0 0 0 0 0 0 16" {
				t.Fatalf("first burst should be application-limited: %q", m.report)
			}
			p = pathSample(5000, 528750, 528750, webCeiling)
			p.HTTPRTT, p.ack = 15, 450
			if next := m.update(p); next != 1692 {
				t.Fatalf("sustained slow ACK gave %d", next)
			}
			m.confirm(p.at, 1692)
			for ms := uint64(5500); ms <= 7500; ms += 500 {
				p = pathSample(ms, 528750, 528750, 1692)
				p.HTTPRTT, p.pending, p.ack = 15, 0, 25
				if next := m.update(p); ms < 7500 && next != 0 || ms == 7500 && next != webCeiling {
					t.Fatalf("unexpected recovery at %d: %d", ms, next)
				}
			}
		})
	}
}

func TestFeedbackLullsLossAndStaleReports(t *testing.T) {
	var m delivery
	m.update(pathSample(500, 20000, 20000, 50000))
	for i := uint64(2); i <= 8; i++ {
		p := pathSample(i*500, 20000, 20000, 50000)
		p.udpSent = i * 32000
		p.Datagrams = i * 28000
		p.ack = 2400
		p.pending = 0
		if m.update(p) != 0 || m.backlog != 0 {
			t.Fatal("datagram loss or old ACK generated backlog")
		}
	}
	last := m.prev
	for _, invalid := range []linkSample{
		pathSample(500, 50000, 50000, 50000),
		pathSample(4400, 10000, 30000, 50000),
		pathSample(5000, 30000, 0, 50000),
	} {
		if m.update(invalid) != 0 || m.prev != last {
			t.Fatal("invalid counters advanced model")
		}
	}
	p := pathSample(18000, 500000, 20000, 50000)
	p.udpSent, p.Datagrams = last.udpSent, last.Datagrams
	p.ack = 4000
	if m.update(p) != 0 || m.goodput != 0 {
		t.Fatal("suspended tab drove rate decision")
	}
}

func TestFeedbackBoundsAndRecovery(t *testing.T) {
	var m delivery
	m.update(pathSample(500, 0, 0, 5000))
	p := pathSample(1000, 300000, 300000, 5000)
	p.DecodeQueue = 60000
	p.target = 1200
	if next := m.update(p); next != 1200 {
		t.Fatalf("raised server's existing target or ignored decode queue: %d", next)
	}
	m.confirm(p.at, 1200)
	for i := uint64(1); i <= 5; i++ {
		n := 300000 + 50000*i
		next := m.update(pathSample(1000+i*500, n, n, 1200))
		if i == 4 && next != 1600 {
			t.Fatalf("rate recovery on cellular link: %d", next)
		}
		if next != 0 {
			m.confirm(m.prev.at, next)
		}
	}
}

func TestPrivateShadowBandwidth(t *testing.T) {
	r := fixture(t)
	defer r.shutdown()
	sessionID := post(t, r, "offer", map[string]string{"type": "websocket"}, 200).Session
	s := r.find(sessionID)
	s.opened.Store(true)
	s.tcpRx.Store(515000)
	name := filepath.Join(r.backend.runtime, "freerdp-shadow-control.sock")
	c, err := net.ListenUnixgram("unixgram", &net.UnixAddr{Name: name, Net: "unixgram"})
	check(t, err)
	defer c.Close()
	check(t, os.Chmod(name, 0600))
	check(t, c.SetDeadline(time.Now().Add(4*time.Second)))
	requests := make(chan string, 2)
	go func() {
		buf := make([]byte, 512)
		for _, resp := range []string{
			`{"limit_kbps":250000,"target_kbps":220000,"pending_frames":4,"ack_ms":295}`,
			`{"limit_kbps":960,"target_kbps":960,"pending_frames":4,"ack_ms":298}`,
		} {
			n, from, err := c.ReadFromUnix(buf)
			if err != nil {
				return
			}
			requests <- string(buf[:n])
			c.WriteToUnix([]byte(resp), from)
		}
	}()
	s.delivery.mu.Lock()
	s.delivery.prev = pathSample(500, 500000, 100000, webCeiling)
	s.delivery.prev.at = time.Now().Add(-500 * time.Millisecond)
	s.delivery.mu.Unlock()
	post(t, r, "stats", map[string]any{"session": sessionID, "received": 200000, "sample_ms": 1000, "http_rtt_ms": 90, "bandwidth": 9876}, 200)
	for _, want := range []string{"status", "bandwidth 960"} {
		select {
		case got := <-requests:
			if got != want {
				t.Fatalf("got %q, expected %q", got, want)
			}
		case <-time.After(time.Second):
			t.Fatal("missing control datagram")
		}
	}
	s.delivery.mu.Lock()
	defer s.delivery.mu.Unlock()
	if s.delivery.applied != 960 {
		t.Fatal("did not confirm Shadow rate")
	}
	ctx, cancel := context.WithCancel(t.Context())
	cancel()
	var reply any
	if shadowBudget(ctx, r.backend.runtime, 10000, &reply) {
		t.Fatal("closed session sent command")
	}
}

func TestRelayReport(t *testing.T) {
	var m delivery
	m.update(pathSample(500, 400000, 100000, webCeiling))
	p := pathSample(1000, 510000, 225000, webCeiling)
	p.ICERTT, p.ICEAge = 90, 2600
	p.sctp, p.cwnd, p.rwnd, p.buffered = 154, 32000, 2000000, 62000
	p.Gap, p.Jitter, p.Arrivals = 81, 12, 9
	p.DecodeQueue, p.Presented, p.Present = 120, 3, 16
	m.update(p)
	// Count in-flight bytes once, separate the render queue and reject stale ICE.
	const want = "link1 500 125000 154 175000 120 0 90 0 154 32000 2000000 62000 81 12 16"
	if m.report != want || m.backlog != 175120 {
		t.Fatalf("unexpected feedback %q, backlog %d", m.report, m.backlog)
	}
	m.update(p)
	if m.report != "" {
		t.Fatal("replayed a stale sample")
	}
}

func TestSlowStartAndRecovery(t *testing.T) {
	var m delivery
	m.update(pathSample(500, 20000, 20000, webCeiling))
	for _, ms := range []uint64{1000, 1500, 2000} {
		p := pathSample(ms, 300000, 20000, webCeiling)
		p.cwnd, p.buffered, p.pending, p.ack = 6500, 260000, 4, 410
		next := m.update(p)
		if ms < 2000 && next != 0 || ms == 2000 && next != minBudget {
			t.Fatalf("SCTP slow start or prolonged stall at %d gave %d", ms, next)
		}
	}
	m.confirm(m.prev.at, minBudget)
	for ms := uint64(2500); ms <= 6000; ms += 500 {
		p := pathSample(ms, 300000, 300000, minBudget)
		p.pending = 0
		if ms == 6000 {
			p.HTTPRTT = 5
		}
		if m.update(p) != 0 {
			t.Fatal("single low RTT sample restored full budget")
		}
	}
	// Honour local budget changes even after previously applying a relay cap.
	m.update(pathSample(6500, 300000, 300000, 8000))
	if m.ceiling != 8000 || m.applied != 0 {
		t.Fatal("ignored new local ceiling")
	}
}

func TestLongPathHeadroom(t *testing.T) {
	var m delivery
	start := pathSample(500, 0, 0, webCeiling)
	start.pending = 3
	m.update(start)
	sample := pathSample(1000, 205000, 200000, webCeiling)
	if next := m.update(sample); next != 4000 {
		t.Fatalf("expected headroom above 3200 kbps delivery, got %d", next)
	}
}
