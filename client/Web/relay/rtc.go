// SPDX-License-Identifier: Apache-2.0

package main

import (
	"context"
	"net"
	"net/netip"
	"time"

	"github.com/pion/ice/v4"
	"github.com/pion/webrtc/v4"
)

// Never gather other interfaces or use external STUN/TURN services. In local
// tests even the ICE sockets are loopback-only.
func rtcAPI(local bool, self net.IP) *webrtc.API {
	var cfg webrtc.SettingEngine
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
	pc.OnConnectionStateChange(func(state webrtc.PeerConnectionState) {
		if state == webrtc.PeerConnectionStateFailed || state == webrtc.PeerConnectionStateClosed {
			s.cancel()
		}
	})
	pc.OnDataChannel(s.channel)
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
		dc.Close()
		if !udp {
			s.cancel()
		}
		return
	}
	dc.OnClose(func() {
		c.Close()
		if !udp {
			s.cancel()
		}
	})
	dc.OnMessage(func(m webrtc.DataChannelMessage) {
		if m.IsString || !s.write(c, m.Data, udp) {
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
		if !udp {
			s.opened.Store(true)
		}
		go s.pump(c, udp, func(b []byte) error {
			for dc.BufferedAmount() > 256<<10 {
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
