// SPDX-License-Identifier: Apache-2.0
package main

import (
	"encoding/json"
	"fmt"
	"math"
	"sync"
	"time"

	"github.com/pion/webrtc/v4"
)

// Browser receive counters are application payload bytes. They stop advancing
// when the downstream path stalls, even if Serve still accepts loopback writes.
// Never take a bitrate, command or destination from a browser.
type browserSample struct {
	Received    uint64 `json:"received"`
	Datagrams   uint64 `json:"datagrams"`
	SampleMS    uint64 `json:"sample_ms"`
	HTTPRTT     uint64 `json:"http_rtt_ms"`
	ICERTT      uint64 `json:"ice_rtt_ms"`
	ICEAge      uint64 `json:"ice_age_ms"`
	Gap         uint64 `json:"arrival_gap_ms"`
	Jitter      uint64 `json:"arrival_jitter_ms"`
	Arrivals    uint64 `json:"arrival_samples"`
	Present     uint64 `json:"present_ms"`
	Presented   uint64 `json:"present_samples"`
	DecodeQueue uint64 `json:"decode_queue"`
}

type linkSample struct {
	browserSample
	at                          time.Time
	sent, udpSent               uint64
	limit, target, ack, pending uint64
	sctp, cwnd, rwnd, buffered  uint64
}

func (s *session) transportStats(p *linkSample) {
	if t := s.sctp.Load(); t != nil {
		v := t.Stats()
		p.cwnd, p.rwnd = uint64(v.CongestionWindow), uint64(v.ReceiverWindow)
		if v.SmoothedRoundTripTime > 0 && v.SmoothedRoundTripTime <= 60 {
			p.sctp = uint64(math.Ceil(v.SmoothedRoundTripTime * 1000))
		}
	}
	for _, dc := range []*webrtc.DataChannel{s.streamDC.Load(), s.datagramDC.Load()} {
		if dc != nil {
			p.buffered += dc.BufferedAmount()
		}
	}
}

type delivery struct {
	mu                     sync.Mutex
	prev                   linkSample
	ceiling, applied       uint64
	backlog, goodput       uint64
	changed, healthy, fast time.Time
	started                time.Time
	report                 string
	suspect                int
}

const (
	minBudget  = 500 // Shadow live control units are decimal kbit/s.
	webCeiling = 250000
)

func (m *delivery) update(p linkSample) uint64 {
	m.report = ""
	if p.SampleMS == 0 || p.Received > p.sent || p.Datagrams > p.udpSent ||
		p.DecodeQueue > p.Received || p.Received > 1<<60 || p.Datagrams > 1<<60 ||
		p.HTTPRTT > 60000 || p.ICERTT > 60000 || p.DecodeQueue > 64<<20 ||
		p.limit < minBudget || p.limit > webCeiling {
		return 0
	}
	last := m.prev
	if last.SampleMS != 0 && (p.SampleMS <= last.SampleMS || p.Received < last.Received ||
		p.Datagrams < last.Datagrams || p.at.Sub(last.at) < 150*time.Millisecond) {
		return 0
	}
	m.prev = p
	if m.ceiling == 0 || (m.applied != 0 && p.limit != m.applied) || (m.applied == 0 && p.limit != m.ceiling) {
		m.ceiling = p.limit
		m.applied = 0
		m.healthy, m.fast = time.Time{}, time.Time{}
	}
	if last.SampleMS == 0 {
		m.started = p.at
		return 0
	}
	elapsed := p.SampleMS - last.SampleMS
	if elapsed < 120 || elapsed > 8000 || p.at.Sub(last.at) > 8*time.Second {
		// A hidden or suspended tab is not a slow link. Establish a new
		// baseline before using its counters again.
		m.healthy, m.fast, m.suspect = time.Time{}, time.Time{}, 0
		m.backlog, m.goodput = 0, 0
		return 0
	}
	bytes := p.Received - last.Received + p.Datagrams - last.Datagrams
	m.goodput = min(webCeiling, bytes*8/elapsed)
	// The previous poll's watermark excludes normal bytes still in flight.
	// Never infer backlog from missed or reordered unreliable datagrams.
	// SCTP can count outstanding bytes as buffered. Allow one in-flight
	// window, and don't count the same bytes twice at consecutive hops.
	netQueue := p.buffered - min(p.buffered, p.cwnd)
	if p.Received < last.sent {
		netQueue = max(netQueue, last.sent-p.Received)
	}
	m.backlog = netQueue + p.DecodeQueue
	ice := p.ICERTT
	if p.ICEAge > 2500 {
		ice = 0
	}
	rtt := ice
	if p.sctp > 0 && bytes > 0 {
		rtt = p.sctp
	}
	if rtt == 0 {
		rtt = p.HTTPRTT
	}
	// A feedback request can itself wait behind video. Don't let a large
	// HTTP sample normalize a multi-second frame acknowledgement.
	delay := min(rtt, 220)
	queued := m.backlog >= 16384 && m.backlog*8 > max(minBudget, m.goodput)*80
	late := p.pending >= 2 && p.ack >= max(185, delay+100)
	// After restoring the ceiling on a fast path, Shadow's ACK average can
	// still reflect the old path. If it hasn't risen since an idle poll,
	// wait one sample for confirmation before cutting the rate or estimate.
	staleACK := late && last.pending == 0 && p.ack <= last.ack && m.applied == 0 &&
		!m.changed.IsZero() && !m.fast.IsZero() && p.at.Sub(m.fast) >= 2*time.Second &&
		rtt > 0 && rtt <= 40 && m.backlog == 0 && p.Present < 80
	severe := queued || (!staleACK && p.pending >= 2 && p.ack >= max(400, delay+220))
	// SCTP slow start can show a full sender queue while its very first
	// message is still being assembled. Give it a short bounded grace.
	starting := p.cwnd > 0 && bytes < 32768 && p.at.Sub(m.started) < 1500*time.Millisecond
	if rtt > 0 && bytes <= 1<<30 {
		// A catch-up burst or idle UI is an application-limited sample.
		// Only sustained pressure can lower the Kalman link estimate.
		limited := 1
		if !starting && !staleACK && (netQueue >= 16384 || late && p.DecodeQueue == 0 && p.Present < 80) {
			limited = 0
		}
		if p.Arrivals < 2 {
			p.Gap = 0
		}
		if p.Arrivals < 8 {
			p.Jitter = 0
		}
		if p.Presented == 0 {
			p.Present = 0
		}
		m.report = fmt.Sprintf("link1 %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
			elapsed, bytes, rtt, min(netQueue, 64<<20), p.DecodeQueue, limited,
			p.HTTPRTT, ice, p.sctp, p.cwnd, p.rwnd, min(p.buffered, 64<<20),
			min(p.Gap, 60000), min(p.Jitter, 60000), min(p.Present, 60000))
	}
	if starting {
		return 0
	}
	if rtt == 0 || rtt > 40 || p.pending > 0 && p.ack >= 120 || m.backlog > 8192 {
		m.fast = time.Time{}
	} else if m.fast.IsZero() {
		m.fast = p.at
	}
	if severe || late {
		m.healthy = time.Time{}
		m.suspect++
		if (!severe && m.suspect < 2) || p.at.Sub(m.changed) < 900*time.Millisecond {
			return 0
		}
		// Count actual delivery only under pressure. Low throughput while
		// reading static text says nothing about the available capacity.
		// Leave room for input, control traffic and the queue to drain.
		rate := max(minBudget, m.goodput*4/5)
		if !queued && bytes < 8192 {
			// A stale ACK during a lull isn't a capacity measurement.
			return 0
		}
		if severe && m.backlog > 65536 {
			rate = max(minBudget, m.goodput*3/5)
		}
		// A bandwidth command resets Shadow's own target. During pressure
		// it must never raise a target the server already lowered.
		rate = min(rate, p.limit, max(minBudget, p.target))
		if rate*5 <= p.limit*4 {
			return rate
		}
		return 0
	}

	m.suspect = 0
	if m.applied == 0 {
		// A large gap between the loopback ceiling and delivery on a
		// continuously busy, long-RTT path can strand several large video
		// frames ahead of the next edit. Start with headroom for growth.
		busy := p.pending >= 3 && last.pending >= 2 ||
			bytes >= 131072 && (last.pending >= 3 || p.pending >= 3 || p.Presented >= 3)
		if rtt >= 55 && p.ack >= 100 && busy && bytes >= 32768 && p.at.Sub(m.changed) > 4*time.Second {
			start := max(3000, m.goodput*5/4)
			if start*4 < p.limit && start < p.target {
				return start
			}
		}
		return 0
	}
	if m.backlog > 8192 || (p.pending > 0 && p.ack > max(145, delay+65)) {
		m.healthy = time.Time{}
		return 0
	}
	if m.healthy.IsZero() {
		m.healthy = p.at
	}
	stable := p.at.Sub(m.healthy)
	if stable < 1200*time.Millisecond || p.at.Sub(m.changed) < 1500*time.Millisecond {
		return 0
	}
	// A sustained return to a low-latency path can restore the original
	// ceiling even on an idle desktop. Otherwise probe with normal content.
	if !m.fast.IsZero() && p.at.Sub(m.fast) >= 2*time.Second {
		return m.ceiling
	}
	if m.goodput >= p.limit/2 {
		return min(m.ceiling, p.limit+max(250, p.limit/3))
	}
	return 0
}

func (m *delivery) confirm(now time.Time, limit uint64) {
	m.changed = now
	m.applied = limit
	if limit == m.ceiling {
		m.applied = 0
	}
}

// Use the session's private Shadow socket, never the installed service.
// Bound the amount of work even if concurrent stats requests arrive.
func (s *session) measure(dir string, b browserSample, stats map[string]any) map[string]json.RawMessage {
	m := &s.delivery
	if !m.mu.TryLock() {
		return nil
	}
	defer m.mu.Unlock()
	now := time.Now()
	sent, udpSent := s.tcpRx.Load(), s.udpRx.Load()
	var state map[string]json.RawMessage
	if !shadowStatus(dir, "freerdp-shadow-control.sock", &state) {
		return nil
	}
	if s.ctx.Err() == nil && s.opened.Load() {
		p := linkSample{browserSample: b, at: now, sent: sent, udpSent: udpSent,
			limit: number(state, "limit_kbps"), target: number(state, "target_kbps"),
			pending: number(state, "pending_frames"), ack: number(state, "ack_ms")}
		s.transportStats(&p)
		limit := m.update(p)
		if m.report != "" && number(state, "relay_feedback") == 1 {
			var ack map[string]json.RawMessage
			if shadowRequest(s.ctx, dir, "freerdp-shadow-control.sock", m.report, &ack) && number(ack, "relay_live") == 1 {
				state = ack
			}
		}
		if limit != 0 {
			var reply map[string]json.RawMessage
			if shadowBudget(s.ctx, dir, limit, &reply) && number(reply, "limit_kbps") == limit {
				s.console.printf(logDebug, "Browser delivery %d kbps, backlog %d bytes, frame ACK %d ms, setting Shadow budget to %d kbps", m.goodput, m.backlog, p.ack, limit)
				state = reply
				m.confirm(now, limit)
			}
		}
	}
	stats["relay_queue_bytes"] = m.backlog
	stats["relay_limit_kbps"] = m.applied
	stats["delivery_kbps"] = m.goodput
	return state
}
