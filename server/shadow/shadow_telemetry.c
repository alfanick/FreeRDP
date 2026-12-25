/* SPDX-License-Identifier: Apache-2.0 */
/* The authenticated single-client service has one source of current samples:
 * the listener while idle, the desktop client's event loop while connected.
 * Publishing from the listener throughout would hide a stalled desktop client.
 * Delivery is best effort. Each datagram contains all process totals, even
 * with no active client or after a telemetry service restart. */
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
#include "shadow.h"
#include "shadow_dynamic.h"
#include "shadow_telemetry.h"

void shadow_latency_observe(ShadowLatency* h, UINT64 elapsed)
{
	static const UINT32 bounds[] = { 1, 2, 5, 10, 16, 25, 33, 50, 100, 200, 500, 1000, 2500 };
	WINPR_STATIC_ASSERT(ARRAYSIZE(bounds) + 1 == ARRAYSIZE(h->bins));
	size_t i = 0;
	while (i < ARRAYSIZE(bounds) && elapsed > bounds[i])
		i++;
	h->bins[i]++;
	h->sum += elapsed;
}

#ifdef __linux__
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* An egress-only socket, never an RDP control interface. Don't even assemble
 * the snapshot unless this user has started the exporter. */
static BOOL destination(struct sockaddr_un* addr)
{
	const char* dir = getenv("XDG_RUNTIME_DIR");
	struct stat st = { 0 };
	if (!dir || *dir != '/' || lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 077))
		return FALSE;
	const int n =
	    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/console-rdp-telemetry.sock", dir);
	return n > 0 && (size_t)n < sizeof(addr->sun_path) && lstat(addr->sun_path, &st) == 0 &&
	       S_ISSOCK(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0600;
}

typedef struct
{
	char data[8192];
	size_t used;
} Snapshot;

/* On overflow drop the entire datagram, never a partial JSON object. */
static void append(Snapshot* out, const char* format, ...)
{
	if (out->used >= sizeof(out->data))
		return;
	const size_t left = sizeof(out->data) - out->used;
	va_list args;
	va_start(args, format);
	const int n = vsnprintf(out->data + out->used, left, format, args);
	va_end(args);
	out->used += (n >= 0 && (size_t)n < left) ? (size_t)n : left;
}

static void number(Snapshot* out, const char* key, UINT64 value)
{
	append(out, ",\"%s\":%" PRIu64, key, value);
}

/* Only local, bounded tokens are sent. No peer data, identifying strings, or
 * application-provided messages belong in a diagnostic snapshot. */
static void token(Snapshot* out, const char* key, const char* value)
{
	static const char allowed[] =
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_ ()";
	if (!value || !*value || strnlen(value, 65) > 64 || value[strspn(value, allowed)])
		value = "unknown";
	append(out, ",\"%s\":\"%s\"", key, value);
}

static void histogram(Snapshot* out, const char* name, const ShadowLatency* h)
{
	append(out, ",\"%s_sum_ms\":%" PRIu64 ",\"%s_hist\":[", name, h->sum, name);
	UINT64 cumulative = 0;
	for (size_t i = 0; i < ARRAYSIZE(h->bins); i++)
	{
		cumulative += h->bins[i];
		append(out, "%s%" PRIu64, i ? "," : "", cumulative);
	}
	append(out, "]");
}

static void merge(ShadowLatency* total, const ShadowLatency* current)
{
	total->sum += current->sum;
	for (size_t i = 0; i < ARRAYSIZE(total->bins); i++)
		total->bins[i] += current->bins[i];
}

typedef struct
{
	const char* state;
	UINT32 server, client, common;
	BOOL offered, ready;
} Negotiation;

static Negotiation negotiation(const rdpShadowEncoder* e)
{
	const ShadowPerformance* p = &e->perf;
	Negotiation udp = { .state = p->udpRequested ? "unavailable" : "disabled" };
#if defined(WITH_RDPEUDP) && defined(FREERDP_HAS_SERVER_MULTITRANSPORT)
	const rdpContext* ctx = &e->client->context;
	FreeRDP_MultitransportNegotiation mt = WINPR_C_ARRAY_INIT;
	if (!freerdp_multitransport_server_get_negotiation(ctx, &mt))
		return udp;
	udp.server = mt.serverFlags;
	udp.client = mt.clientFlags;
	udp.common = freerdp_settings_get_uint32(ctx->settings, FreeRDP_MultitransportFlags);
	udp.offered = mt.offered;
	udp.ready = mt.reachedReady;
	if (mt.state)
		udp.state = mt.state;
	else if (p->udpEnabled)
	{
		if (!mt.clientBlock)
			udp.state = "client_omitted";
		else if (!mt.clientFlags)
			udp.state = "client_zero_flags";
		else if (udp.common != mt.serverFlags)
			udp.state = "incompatible";
		else
			udp.state = "setup_failed";
	}
#endif
	return udp;
}

/* Called once at teardown to fold a completed session into the process
 * totals. While connected we only add this session to a disposable copy. */
static void collect(ShadowTotals* total, rdpShadowEncoder* e, const Negotiation* mt, BOOL ending)
{
	ShadowPerformance* p = &e->perf;
	UINT64 sent = 0;
	UINT64 received = 0;
	if (freerdp_get_stats(e->client->context.rdp, &received, &sent, nullptr, nullptr))
	{
		total->received += received;
		total->sent += sent;
	}
	FreeRDP_MultitransportStats u = p->udp;
#if defined(WITH_RDPEUDP) && defined(FREERDP_HAS_SERVER_MULTITRANSPORT)
	if (ending && p->udpEnabled &&
	    !freerdp_multitransport_server_get_stats(&e->client->context, &u))
		u = p->udp;
#endif
	total->udpSent += u.sentBytes;
	total->udpReceived += u.receivedBytes;
	total->retransmits += u.retransmits;
	total->udpGfx += u.gfxBytes;
	total->udpCamera += u.cameraBytes;
	total->udpSpeaker += u.audioBytes;
	total->udpMic += u.microphoneBytes;
	total->udpOffers += mt->offered ? 1u : 0u;
	total->udpReady += mt->ready ? 1u : 0u;
	if (p->udpRequested && !mt->ready &&
	    (ending || !mt->offered || !strcmp(mt->state, "closed") || !strcmp(mt->state, "rejected") ||
	     !strcmp(mt->state, "timeout")))
		total->udpFallbacks++;
	total->frames += p->frames;
	total->fills += p->fills;
	total->moves += p->copies;
	total->cacheHits += p->hits;
	total->refined += p->refinements;
	total->upgrades += p->upgrades;
	total->planar += p->planar;
	merge(&total->ack, &p->ackLatency);
	merge(&total->encode, &p->encodeLatency);
	for (size_t i = 0; i < ARRAYSIZE(total->devices); i++)
		total->devices[i] += shadow_device_counter(&p->devices, i);
}

static void counters(Snapshot* out, const ShadowTotals* t, rdpShadowEncoder* e)
{
	number(out, "tcp_sent", t->sent);
	number(out, "tcp_received", t->received);
	number(out, "udp_sent", t->udpSent);
	number(out, "udp_received", t->udpReceived);
	number(out, "udp_offers", t->udpOffers);
	number(out, "udp_ready_total", t->udpReady);
	number(out, "udp_fallbacks", t->udpFallbacks);
	number(out, "retransmits", t->retransmits);
	number(out, "udp_gfx", t->udpGfx);
	number(out, "udp_camera", t->udpCamera);
	number(out, "udp_speaker", t->udpSpeaker);
	number(out, "udp_mic", t->udpMic);
	number(out, "frames", t->frames);
	number(out, "fills", t->fills);
	number(out, "moves", t->moves);
	number(out, "cache_hits", t->cacheHits);
	number(out, "refined", t->refined);
	number(out, "upgrades", t->upgrades);
	number(out, "planar", t->planar);
	histogram(out, "ack", &t->ack);
	histogram(out, "encode", &t->encode);
	append(out, ",\"devices\":{");
	BOOL first = TRUE;
	for (size_t i = 0; i < ARRAYSIZE(t->devices); i++)
	{
		if (shadow_device_counter_supported(i))
		{
			append(out, "%s\"%s\":%" PRIu64, first ? "" : ",", shadow_device_counter_name(i),
			       t->devices[i]);
			first = FALSE;
		}
	}
	if (e)
	{
		for (size_t i = 0; i < SHADOW_DEVICE_GAUGE_COUNT; i++)
		{
			if (shadow_device_gauge_supported(i))
				number(out, shadow_device_gauge_name(i), shadow_device_gauge(&e->perf.devices, i));
		}
	}
	append(out, "}");
}

static const char* fallback(const ShadowPerformance* p)
{
	if (!p->fallback || !*p->fallback)
		return "none";
	if (!strcmp(p->fallback, "client did not offer requested codec"))
		return "client_unsupported";
	if (!strcmp(p->fallback, "encoder unavailable") ||
	    !strcmp(p->fallback, "video encoder unavailable, switched to tiles"))
		return "encoder_unavailable";
	return "encoder_error";
}

static void session(Snapshot* out, rdpShadowEncoder* e, const Negotiation* mt)
{
	const ShadowPerformance* p = &e->perf;
	const FreeRDP_MultitransportStats* udp = &p->udp;
	const rdpShadowSubsystem* desktop = e->client->subsystem;
	if (desktop)
	{
		const ShadowDimensions dims = shadow_performance_dimensions(e);
		token(out, "desktop", desktop->captureBackend);
		token(out, "input", desktop->inputBackend);
		number(out, "capture_width", dims.captureWidth);
		number(out, "capture_height", dims.captureHeight);
		number(out, "logical_width", dims.logicalWidth);
		number(out, "logical_height", dims.logicalHeight);
	}
	number(out, "surface_width", e->width);
	number(out, "surface_height", e->height);
	BOOL hardware = FALSE;
	token(out, "encoder", shadow_performance_backend(e, &hardware));
	token(out, "requested_codec", p->requested ? p->requested : "off");
	token(out, "negotiated_codec", p->negotiated ? p->negotiated : "pending");
	token(out, "codec", p->codec ? p->codec : "pending");
	token(out, "fallback_reason", fallback(p));
	token(out, "quality", shadow_performance_quality(e));
	token(out, "transport", udp->gfx ? "UDP" : "TCP");
	token(out, "udp_state", mt->state);
	number(out, "udp_client_flags", mt->client);
	number(out, "udp_server_flags", mt->server);
	number(out, "udp_common_flags", mt->common);
	number(out, "udp_version", udp->version);
	number(out, "udp_inflight", udp->inFlight);
	number(out, "udp_cwnd", udp->cwnd);
	append(out, ",\"hardware\":%s,\"udp_ready\":%s,\"udp_media\":%s", hardware ? "true" : "false",
	       udp->ready ? "true" : "false", udp->media ? "true" : "false");
	number(out, "wire_codec_id", p->sentCodecId);
	number(out, "gfx_version", e->client->confirmedCaps.version);
	number(out, "gfx_flags", e->client->confirmedCaps.flags);
	number(out, "fps", p->actualFps);
	number(out, "target_fps", p->fps);
	number(out, "base_fps", p->targetFps);
	number(out, "max_fps", p->maxFps);
	number(out, "sent_kbps", p->throughput);
	number(out, "target_kbps", e->targetBitrate / 1000);
	number(out, "limit_kbps", p->ceiling / 1000);
	number(out, "measured_kbps", p->estimated);
	number(out, "rtt_ms", p->rtt);
	number(out, "ack_ms", p->ackMs);
	number(out, "encode_ms", p->encodeMs);
	number(out, "queued_bytes", p->queued);
	if (e->queueDepth != QUEUE_DEPTH_UNAVAILABLE && e->queueDepth != SUSPEND_FRAME_ACKNOWLEDGEMENT)
		number(out, "client_queue", e->queueDepth);
	number(out, "pending_frames", shadow_encoder_inflight_frames(e));
	number(out, "pending_tiles", p->pending);
	number(out, "tile_level", e->tileLevel);
}

static void publish(const rdpShadowServer* server, const ShadowTelemetry* state,
                    rdpShadowEncoder* e, UINT64 now)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (!destination(&addr))
		return;
	/* Use the exporter's clock here. WinPR ticks may use CLOCK_MONOTONIC_RAW. */
	struct timespec sample = { 0 };
	if (clock_gettime(CLOCK_MONOTONIC, &sample) != 0)
		return;
	Snapshot out = { 0 };
	ShadowTotals totals = state->completed;
	append(&out, "{\"v\":1");
	number(&out, "sample_ms", (UINT64)sample.tv_sec * 1000 + (UINT64)sample.tv_nsec / 1000000);
	number(&out, "active", e ? 1u : 0u);
	const ShadowDynamicStats dyn = shadow_dynamic_stats(server);
	number(&out, "dynamic_listening", dyn.listening ? 1u : 0u);
	number(&out, "dynamic_session", e && e->client->dynamicPeer ? 1u : 0u);
	number(&out, "dynamic_exact", dyn.exact ? 1u : 0u);
	number(&out, "dynamic_grace", dyn.grace ? 1u : 0u);
	number(&out, "dynamic_requested_width", dyn.width);
	number(&out, "dynamic_requested_height", dyn.height);
	number(&out, "dynamic_resize_ms", dyn.elapsed);
	number(&out, "dynamic_resizes", dyn.changes);
	number(&out, "dynamic_fallbacks", dyn.fallbacks);
	number(&out, "dynamic_restore_failures", dyn.failures);
	number(&out, "uptime_ms", now - state->started);
	number(&out, "sessions", state->sessions);
	number(&out, "disconnects", state->sessions - (e ? 1u : 0u));
	number(&out, "session_ms", e ? now - e->perf.sessionStarted : 0);
	if (e)
	{
		const Negotiation mt = negotiation(e);
		collect(&totals, e, &mt, FALSE);
		session(&out, e, &mt);
	}
	counters(&out, &totals, e);
	append(&out, "}");
	if (out.used >= sizeof(out.data))
		return;
	const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	(void)sendto(fd, out.data, out.used, MSG_NOSIGNAL, (struct sockaddr*)&addr, sizeof(addr));
	close(fd);
}
#endif

void shadow_telemetry_start(rdpShadowServer* server)
{
#ifdef __linux__
	if (server->authentication && server->maxClientsConnected == 1)
		server->capture->telemetry.started = GetTickCount64();
#else
	(void)server;
#endif
}

DWORD shadow_telemetry_idle(rdpShadowServer* server)
{
#ifdef __linux__
	rdpShadowCapture* owner = server->capture;
	ShadowTelemetry* state = &owner->telemetry;
	if (state->started)
	{
		const UINT64 now = GetTickCount64();
		if (state->nextIdle <= now)
		{
			state->nextIdle = now + 1000;
			EnterCriticalSection(&owner->lock);
			if (!state->active)
				publish(server, state, nullptr, now);
			LeaveCriticalSection(&owner->lock);
		}
		return (DWORD)(state->nextIdle - now);
	}
#else
	(void)server;
#endif
	return INFINITE;
}

void shadow_telemetry_connected(rdpShadowEncoder* e)
{
#ifdef __linux__
	rdpShadowCapture* owner = e->server->capture;
	ShadowTelemetry* state = &owner->telemetry;
	if (!state->started)
		return;
	EnterCriticalSection(&owner->lock);
	state->active = TRUE;
	state->sessions++;
	e->perf.sessionStarted = GetTickCount64();
	LeaveCriticalSection(&owner->lock);
#else
	(void)e;
#endif
}

DWORD shadow_telemetry_tick(rdpShadowEncoder* e)
{
#ifdef __linux__
	if (e->perf.sessionStarted)
	{
		const UINT64 now = GetTickCount64();
		if (e->perf.nextPublish <= now)
		{
			e->perf.nextPublish = now + 1000;
			publish(e->server, &e->server->capture->telemetry, e, now);
		}
		return (DWORD)(e->perf.nextPublish - now);
	}
#else
	(void)e;
#endif
	return INFINITE;
}

void shadow_telemetry_disconnected(rdpShadowEncoder* e)
{
#ifdef __linux__
	if (!e->perf.sessionStarted)
		return;
	rdpShadowCapture* owner = e->server->capture;
	ShadowTelemetry* state = &owner->telemetry;
	const Negotiation mt = negotiation(e);
	EnterCriticalSection(&owner->lock);
	collect(&state->completed, e, &mt, TRUE);
	state->active = FALSE;
	e->perf.sessionStarted = 0;
	publish(e->server, state, nullptr, GetTickCount64());
	LeaveCriticalSection(&owner->lock);
#else
	(void)e;
#endif
}
