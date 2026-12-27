/* SPDX-License-Identifier: Apache-2.0 */
/* Deterministic feedback traces. These never read traffic from a live desktop. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../shadow_predictive.c"

static void check_cpu(void)
{
	ShadowPredictive p;
	shadow_predictive_init(&p, "auto", 1000);
	ShadowPredictiveInput s = {
		.now = 1000, .limit = 100000, .rtt = 5, .fps = 30, .cpuBusy = TRUE
	};
	shadow_predictive_tick(&p, -1, &s);
	assert(p.active && p.cpuOnly && p.effective == SHADOW_PREDICT_LOW);
	assert(!p.pressure && p.safeKbps == s.limit && !p.reductions);
	s.now += 250;
	s.cpuBusy = FALSE;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.active && !p.cpuOnly && p.safeKbps == s.limit);
	s.now += 250;
	s.manualQuality = s.cpuBusy = TRUE;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.active && !p.cpuOnly);
	assert(shadow_predictive_mode(&p, "off", s.now));
	s.manualQuality = FALSE;
	s.now += 250;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.active && !p.cpuOnly);
}

static void check_model(BOOL ewma)
{
	ShadowPredictive p;
	shadow_predictive_init(&p, "auto", 1000);
	p.ewma = ewma;
	ShadowPredictiveInput s = { .now = 1000, .limit = 100000, .rtt = 9, .fps = 30 };
	for (unsigned i = 0; i < 20; i++)
	{
		s.now += 250;
		s.tcpBytes += 250000;
		s.frames += 7;
		shadow_predictive_tick(&p, -1, &s);
		assert(!p.active && p.effective == 0 && p.safeKbps == s.limit);
	}
	assert(p.tcp.bandwidthKbps == 8000 && p.tcp.samples == 20);
	const UINT64 before = p.tcp.rateSamples;
	/* A tiny background heart-beat cannot lower the capacity estimate. */
	s.now += 250;
	s.tcpBytes++;
	s.rtt = 950;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.rejected == 1 && !p.active && p.tcp.rateSamples == before);
	s.rtt = 150;
	s.queued = 400000;
	for (unsigned i = 0; i < 8; i++)
	{
		s.now += 50;
		s.frames++;
		s.tcpBytes += 10000;
		shadow_predictive_tick(&p, -1, &s);
	}
	assert(p.active && p.pressure == 2 && p.safeKbps < 4000);
	assert(p.tcp.confidence > 0 && p.tcp.confidence <= 1);
	assert(p.tcp.p00 >= 0 && p.tcp.p11 >= 0 && p.tcp.p00 * p.tcp.p11 >= p.tcp.p01 * p.tcp.p01);
	assert(p.tcp.horizonMs >= 100 && p.tcp.horizonMs <= 250);
	const UINT64 oldRate = p.tcp.rateSamples;
	s.queued = 0;
	s.now += 4000;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.rateSamples == oldRate && p.tcp.confidence < 0.5);
	s.rtt = 5;
	for (unsigned i = 0; i < 30; i++)
	{
		s.now += 250;
		s.frames++;
		s.tcpBytes += 512000;
		shadow_predictive_tick(&p, -1, &s);
	}
	assert(!p.active && !p.pressure);
	FreeRDP_MultitransportStats udp = { .ready = TRUE, .gfx = TRUE, .rttMs = 115 };
	s.udp = &udp;
	for (unsigned i = 0; i < 24; i++)
	{
		s.now += 250;
		udp.sentBytes += 131072;
		s.tcpBytes += 1024;
		s.frames++;
		shadow_predictive_tick(&p, -1, &s);
	}
	assert(p.udp.samples > 0 && p.active && p.udpGfx && p.udp.baseMs == 115 && p.tcp.baseMs == 5);
	assert(p.udp.bandwidthKbps == 4194);
	udp.ready = FALSE;
	s.now += 250;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.udpGfx && p.tcp.resets > 0);
}

static void check_udp_delivery(void)
{
	ShadowPredictive p;
	shadow_predictive_init(&p, "auto", 1000);
	FreeRDP_MultitransportStats udp = {
		.ready = TRUE, .gfx = TRUE, .rttMs = 100, .queuedBytes = 65536
	};
	ShadowPredictiveInput s = {
		.now = 1000, .limit = 100000, .udp = &udp, .transportSample = 1000, .fps = 30
	};
	shadow_predictive_tick(&p, -1, &s);
	for (unsigned i = 0; i < 4; i++)
	{
		s.now += 50;
		s.frames++;
		shadow_predictive_tick(&p, -1, &s);
	}
	assert(p.active && !p.udp.rateSamples && p.udp.lastTick == 1000);
	s.now = s.transportSample = 1250;
	udp.sentBytes = 250000;
	udp.retransmits = 10;
	udp.inFlight = 15;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.udp.rateSamples == 1 && p.udp.bandwidthKbps == 7014);
	s.manualQuality = TRUE;
	s.now++;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.active && !p.pressure && p.effective == SHADOW_PREDICT_OFF);
	assert(shadow_predictive_mode(&p, "medium", s.now));
	s.now = s.transportSample = 1500;
	udp.sentBytes += 250000;
	udp.cwnd = 20;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.active && p.effective == SHADOW_PREDICT_MEDIUM);
	assert(p.udp.bandwidthKbps < 3000 && p.udp.rateSamples == 2);
	s.now = s.transportSample = 1750;
	udp.sentBytes += 6160;
	udp.retransmits += 5;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.udp.rateSamples == 2 && p.pressure);
}

static void check_limits(void)
{
	ShadowPredictive p;
	shadow_predictive_init(&p, NULL, 100);
	assert(p.mode == SHADOW_PREDICT_AUTO && !p.active);
	assert(!shadow_predictive_mode(&p, "high\n", 100) && p.mode == SHADOW_PREDICT_AUTO);
	for (UINT32 i = 0; i < 4; i++)
	{
		assert(shadow_predictive_mode(&p, shadow_predictive_name(i), 1000));
		assert(p.effective == i && p.active == (i > 0));
		assert(p.budgetUs == budgets[i]);
		p.creditUs = -(INT64)(budgets[i] / 10);
		assert(!shadow_predictive_begin(&p, 1001));
		if (i)
		{
			const UINT64 start = shadow_predictive_begin(&p, 11000);
			assert(start && p.creditUs == (INT64)budgets[i] / 10);
			p.creditUs = 0;
			assert(shadow_predictive_expired(&p, start));
			shadow_predictive_end(&p, start);
			assert(p.cpuUs == p.costs[SHADOW_COST_ANALYSIS]);
		}
	}
	ShadowPredictiveInput s = { .now = 11100, .limit = 500, .fps = 30, .encode = 40 };
	for (unsigned i = 0; i < 3; i++)
	{
		s.now += 250;
		s.frames++;
		shadow_predictive_tick(&p, -1, &s);
	}
	assert(p.effective == SHADOW_PREDICT_LOW && p.backoffs && p.safeKbps == 500);
	assert(shadow_predictive_mode(&p, "off", 12000));
	UINT64 cpu = p.cpuUs;
	s.now += 5000;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.cpuUs == cpu && !p.active && !p.pressure);
}

static void check_relay(void)
{
	ShadowRelaySample r = { 0 };
	const char* data = "500 125000 110 60000 2048 0 154 100 110 65536 400000 2048 70 24 12";
	assert(shadow_relay_parse(&r, data, 1000));
	assert(r.cwnd == 65536 && r.buffered == 2048 && r.jitter == 24 && r.present == 12);
	assert(!shadow_relay_parse(&r, "-1", 1001));
	assert(!shadow_relay_parse(&r, "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0", 1001));
	assert(!shadow_relay_parse(&r, "500 123 86 0 0 1 86 0 0 0 0 0 0 0 0 x", 1001));
	assert(!shadow_relay_parse(&r, "500 123 86 0 0 1 86 0 0 0 0 0 0 0 4294967296", 1001));
	assert(r.updated == 1000 && shadow_relay_rate(&r) == 2000);
	ShadowPredictive p;
	shadow_predictive_init(&p, "auto", 1000);
	ShadowPredictiveInput s = { .now = 1000, .limit = 250000, .rtt = 1, .estimate = 250000,
	                            .measured = 990, .fps = 30, .relay = &r };
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.relayed && p.tcp.baseMs == 110 && p.tcp.rateSamples == 1);
	assert(p.tcp.bandwidthKbps == 2000 && p.tcp.queued == 60000);
	s.now += 250;
	s.tcpBytes += 100000000;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.samples == 1 && p.tcp.rateSamples == 1 && p.pressure == 2);
	s.now = r.updated = 1500;
	r.limited = 1;
	r.bytes = 5000;
	r.queued = 0;
	r.decode = 20000;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.samples == 2 && p.tcp.rateSamples == 1 && p.tcp.queued == 0);
	FreeRDP_MultitransportStats u = { .ready = TRUE, .gfx = TRUE, .queuedBytes = 1234 };
	s.udp = &u;
	s.now = r.updated = 2000;
	r.bytes = 125000;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.udpGfx && p.udp.relayed && p.udp.bandwidthKbps == 2000 && p.udp.queued == 1234);
	assert(p.tcp.samples == 2);
	s.now += 3000;
	u.ready = FALSE;
	shadow_predictive_tick(&p, -1, &s);
	assert(!p.udpGfx && !p.tcp.relayed && p.tcp.baseMs == 1);
	s.now = r.updated = 5500;
	r.bytes = 6500;
	shadow_predictive_tick(&p, -1, &s);
	assert(p.tcp.relayed && p.tcp.baseMs == 110 && !p.tcp.rateSamples);
}

int main(void)
{
	check_relay();
	check_cpu();
	check_model(FALSE);
	check_model(TRUE);
	check_udp_delivery();
	check_limits();
	puts("Predictive filters and CPU budget tests passed");
	return 0;
}
