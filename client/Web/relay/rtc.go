// SPDX-License-Identifier: Apache-2.0

package main

import (
	"context"
	"io"
	"net"
	"net/netip"
	"time"

	"github.com/pion/ice/v4"
	"github.com/pion/logging"
	"github.com/pion/webrtc/v4"
)

// Never gather other interfaces or use external STUN/TURN services. In local
// tests even the ICE sockets are loopback-only.
func rtcAPI(local bool, self net.IP) *webrtc.API {
	var cfg webrtc.SettingEngine
	// Pion can otherwise print unfiltered peer addresses even without an
	// explicit log level. The relay reports fixed transport states below.
	cfg.LoggerFactory = &logging.DefaultLoggerFactory{Writer: io.Discard}
	cfg.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
	cfg.SetICEMulticastDNSMode(ice.MulticastDNSModeDisabled)
	cfg.SetIncludeLoopbackCandidate(local)
	cfg.SetIPFilter(func(ip net.IP) bool { return ip.Equal(self) })
	tailnet := netip.MustParsePrefix("100.64.0.0/10")
	cfg.SetRemoteIPFilter(func(ip net.IP) bool {
		if local {
			return ip.IsLoopback()
		}
		addr, ok := netip.AddrFromSlice(ip)
		return ok && tailnet.Contains(addr.Unmap())
	})
	cfg.SetICETimeouts(5*time.Second, 12*time.Second, 2*time.Second)
	cfg.SetSCTPMaxMessageSize(64 << 10)
	return webrtc.NewAPI(webrtc.WithSettingEngine(cfg), webrtc.WithMediaEngine(&webrtc.MediaEngine{}))
}

func (r *relay) answer(req context.Context, s *session, sdp string) *webrtc.SessionDescription {
	pc, err := r.api.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		return nil
	}
	context.AfterFunc(s.ctx, func() { pc.Close() })
	pc.OnICEConnectionStateChange(func(state webrtc.ICEConnectionState) {
		s.diag.mu.Lock()
		if s.ctx.Err() == nil {
			s.diag.ice = state.String()
			s.console.printf(logTrace, "WebRTC ICE %s", state.String())
		}
		s.diag.mu.Unlock()
	})
	pc.OnConnectionStateChange(func(state webrtc.PeerConnectionState) {
		switch state {
		case webrtc.PeerConnectionStateFailed:
			s.stop("rtc-failed")
		case webrtc.PeerConnectionStateClosed:
			s.stop("rtc-closed")
		}
	})
	pc.OnDataChannel(func(dc *webrtc.DataChannel) {
		s.sctp.Store(pc.SCTP())
		s.channel(dc)
	})
	if pc.SetRemoteDescription(webrtc.SessionDescription{Type: webrtc.SDPTypeOffer, SDP: sdp}) != nil {
		return nil
	}
	answer, err := pc.CreateAnswer(nil)
	if err != nil {
		return nil
	}
	gathered := webrtc.GatheringCompletePromise(pc)
	if pc.SetLocalDescription(answer) != nil {
		return nil
	}
	select {
	case <-gathered:
		return pc.LocalDescription()
	case <-time.After(5 * time.Second):
	case <-req.Done():
	case <-s.ctx.Done():
	}
	return nil
}

func (s *session) channel(dc *webrtc.DataChannel) {
	label := "rdp"
	if s.worker != nil {
		label = viewerChannel
	}
	udp := s.worker == nil && dc.Label() == "rdp-udp"
	retry := dc.MaxRetransmits()
	network := "tcp4"
	if udp {
		if dc.Ordered() || retry == nil || *retry != 0 || !s.udp.CompareAndSwap(false, true) {
			dc.Close()
			return
		}
		network = "udp4"
	} else if dc.Label() != label || !dc.Ordered() || retry != nil || dc.MaxPacketLifeTime() != nil || !s.tcp.CompareAndSwap(false, true) {
		dc.Close()
		return
	}
	c, err := s.dial(network)
	if err != nil {
		s.note(udp, failure("backend-dial", err))
		dc.Close()
		if !udp {
			s.cancel()
		}
		return
	}
	dc.OnError(func(err error) {
		s.diag.mu.Lock()
		defer s.diag.mu.Unlock()
		if s.ctx.Err() == nil {
			if udp {
				s.diag.udpFault = failure("channel", err)
			} else {
				s.diag.streamFault = failure("channel", err)
			}
		}
	})
	dc.OnClose(func() {
		s.note(udp, "channel-closed")
		c.Close()
		if !udp {
			s.cancel()
		}
	})
	dc.OnMessage(func(m webrtc.DataChannelMessage) {
		if m.IsString || !s.write(c, m.Data, udp) {
			if m.IsString {
				s.note(udp, "channel-nonbinary")
			}
			c.Close()
			if !udp {
				s.cancel()
			}
		}
	})
	// Pause reads from shadow rather than growing the SCTP queue under loss.
	// Each UDP message is one datagram; no retransmission or concatenation.
	ready := make(chan struct{}, 1)
	dc.SetBufferedAmountLowThreshold(128 << 10)
	dc.OnBufferedAmountLow(func() {
		select {
		case ready <- struct{}{}:
		default:
		}
	})
	dc.OnOpen(func() {
		s.console.printf(logTrace, "WebRTC channel open, datagrams=%t", udp)
		if !udp {
			s.streamDC.Store(dc)
			s.opened.Store(true)
		} else {
			s.datagramDC.Store(dc)
			s.diag.mu.Lock()
			s.diag.udpOpened = true
			s.diag.mu.Unlock()
		}
		go s.pump(c, udp, func(b []byte) error {
			for dc.BufferedAmount() > 256<<10 {
				s.diag.mu.Lock()
				s.diag.pressure++
				s.diag.mu.Unlock()
				select {
				case <-ready:
				case <-s.ctx.Done():
					return s.ctx.Err()
				case <-time.After(10 * time.Second):
					return context.DeadlineExceeded
				}
			}
			return dc.Send(b)
		})
	})
}
