/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <freerdp/log.h>
#include <winpr/sysinfo.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef __linux__
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#include "shadow.h"
#include "shadow_bandwidth.h"
#include "shadow_dynamic.h"
#include "shadow_encoder.h"
#include "shadow_detail.h"

#define TAG CLIENT_TAG("shadow.performance")
static const char* const modes[] = { "auto", "responsive", "sharp" };

static UINT32 number(const char* str, UINT32 min, UINT32 max, UINT32 fallback)
{
	if (!str || *str < '0' || *str > '9')
		return fallback;
	char* end = nullptr;
	unsigned long n = strtoul(str, &end, 10);
	return !*end && n >= min && n <= max ? (UINT32)n : fallback;
}

static BOOL enabled(const char* name)
{
	const char* s = getenv(name);
	return s && !strcmp(s, "1");
}

#if defined(__linux__) && defined(WITH_RDPEUDP) && defined(FREERDP_HAS_SERVER_MULTITRANSPORT)
/* Use the interface inherited from the TCP listener. Resolving the interface
 * again from its IP could accidentally route UDP elsewhere after a change. */
static BOOL shadow_enable_udp(rdpContext* ctx, int fd)
{
	struct sockaddr_storage addr = { 0 };
	socklen_t size = sizeof(addr);
	char device[IF_NAMESIZE] = { 0 };
	socklen_t length = sizeof(device);
	if (getsockname(fd, (struct sockaddr*)&addr, &size) != 0 ||
	    getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, &length) != 0 || !length || !device[0])
		return FALSE;

	const void* src = nullptr;
	if (addr.ss_family == AF_INET)
		src = &((const struct sockaddr_in*)&addr)->sin_addr;
	else if (addr.ss_family == AF_INET6)
		src = &((const struct sockaddr_in6*)&addr)->sin6_addr;
	else
		return FALSE;
	char ip[INET6_ADDRSTRLEN];
	return inet_ntop(addr.ss_family, src, ip, sizeof(ip)) &&
	       freerdp_multitransport_server_enable(ctx, ip, device, TRUE);
}
#endif

BOOL shadow_performance_transport(rdpShadowClient* client)
{
	rdpContext* ctx = &client->context;
	if (client->encoder->adaptive &&
	    !freerdp_settings_set_bool(ctx->settings, FreeRDP_NetworkAutoDetect, TRUE))
		return FALSE;
	client->encoder->perf.udpRequested =
	    client->server->authentication &&
	    (enabled("FREERDP_SHADOW_UDP") ||
	     (freerdp_settings_get_uint32(client->server->settings, FreeRDP_MultitransportFlags) &
	      SOFTSYNC_TCP_TO_UDP));
#if defined(__linux__) && defined(WITH_RDPEUDP) && defined(FREERDP_HAS_SERVER_MULTITRANSPORT)
	if (client->encoder->perf.udpRequested)
	{
		if (shadow_enable_udp(ctx, client->encoder->perf.tcpFd))
		{
			client->encoder->perf.udpEnabled = TRUE;
			return TRUE;
		}
		WLog_WARN(TAG, "Reliable UDP unavailable, continuing over TCP");
	}
#endif
	return freerdp_settings_set_bool(ctx->settings, FreeRDP_SupportMultitransport, FALSE) &&
	       freerdp_settings_set_uint32(ctx->settings, FreeRDP_MultitransportFlags, 0);
}

/* Choose once per peer. A local override lasts until logout or "rdpctl codec default".
 * Do not infer a capability from this preference. */
static const char* shadow_codec_preference(void)
{
	const char* value = getenv("FREERDP_SHADOW_EXPERIMENTAL_CODEC");
#ifdef __linux__
	char setting[8] = { 0 };
	const char* dir = getenv("XDG_RUNTIME_DIR");
	if (enabled("FREERDP_SHADOW_CONTROL") && dir && *dir == '/')
	{
		struct stat st = { 0 };
		int fd = open(dir, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
		if (fd >= 0)
		{
			if (!fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 077))
			{
				int file =
				    openat(fd, "console-rdp-codec", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
				if (file >= 0)
				{
					if (!fstat(file, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
					    !(st.st_mode & 077) && st.st_size > 0 &&
					    st.st_size < (off_t)sizeof(setting) &&
					    read(file, setting, sizeof(setting) - 1) == st.st_size)
						value = setting;
					close(file);
				}
			}
			close(fd);
		}
	}
#endif
	if (!value)
		return nullptr;
	if (strcmp(value, "auto") == 0)
		return "auto";
	if (value && strcmp(value, "hevc") == 0)
		return "hevc";
	if (value && strcmp(value, "av1") == 0)
		return "av1";
	return "off";
}

static void defaults(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	p->ceiling = e->server->h264BitRate;
	p->targetFps = number(getenv("FREERDP_SHADOW_FPS"), 1, 60, 30);
	p->maxFps = number(getenv("FREERDP_SHADOW_MAX_FPS"), p->targetFps, 60, 60);
	p->fps = p->targetFps;

	const char* q = getenv("FREERDP_SHADOW_QUALITY");
	p->quality = q && !strcmp(q, modes[1]) ? 1 : q && !strcmp(q, modes[2]) ? 2 : 0;
	e->targetBitrate = p->ceiling;
	e->tileLevel = 0;
}

void shadow_performance_init(rdpShadowEncoder* e)
{
	e->perf.fd = -1;
	e->perf.allowRelay = enabled("FREERDP_SHADOW_RELAY_FEEDBACK");
	e->perf.requested = shadow_codec_preference();
	if (!e->perf.requested)
	{
		BOOL hevc = FALSE;
		BOOL av1 = FALSE;
#if defined(WITH_GFX_AZURE)
		hevc = e->server->settings &&
		       freerdp_settings_get_bool(e->server->settings, FreeRDP_GfxCodecHEVC);
#endif
#if defined(WITH_GFX_AV1)
		av1 = e->server->settings &&
		      freerdp_settings_get_bool(e->server->settings, FreeRDP_GfxCodecAV1);
#endif
		e->perf.requested = (hevc && av1) ? "auto" : hevc ? "hevc" : av1 ? "av1" : "off";
	}
	defaults(e);
	const char* mode = getenv("FREERDP_SHADOW_PREDICTIVE");
#ifdef __linux__
	/* Read the private preference per connection. Changes made while idle
	 * take effect even when the user service has not been restarted. */
	const char* path = getenv("FREERDP_SHADOW_PREDICTIVE_FILE");
	char saved[16] = { 0 };
	if (path && *path == '/')
	{
		const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (fd >= 0)
		{
			struct stat st = { 0 };
			if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
			    !(st.st_mode & 077) && st.st_size > 0 && st.st_size < (off_t)sizeof(saved) &&
			    read(fd, saved, (size_t)st.st_size) == st.st_size)
			{
				saved[strcspn(saved, "\r\n")] = 0;
				mode = saved;
			}
			close(fd);
		}
	}
#endif
	shadow_predictive_init(&e->perf.predictive, e->adaptive ? mode : "off", GetTickCount64());
}

void shadow_performance_clear(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	shadow_activity_clear(&p->activity);
	shadow_detail_cancel(p);
	free(p->dirty);
	p->dirty = nullptr;
	p->dirtyCount = p->pending = 0;
	free(p->cache);
	p->cache = nullptr;
	p->deadline = p->nextFrame = p->scrollUntil = 0;
	p->byteDebt = p->frameBytes = 0;
	p->codec = nullptr;
	p->sentCodecId = 0;
	p->refining = FALSE;
	memset(p->ackTimes, 0, sizeof(p->ackTimes));
	memset(p->pen.ackStart, 0, sizeof(p->pen.ackStart));
	p->pen.nextFrame = p->pen.frameInput = p->pen.frameTiles = 0;
}

void shadow_performance_close(rdpShadowEncoder* e)
{
	shadow_scheduler_reset(e);
	shadow_performance_clear(e);
	free(e->perf.video);
#ifdef __linux__
	if (e->perf.fd >= 0)
	{
		unlink(e->perf.path);
		close(e->perf.fd);
		e->perf.fd = -1;
	}
#endif
}

static void set_rate(rdpShadowEncoder* e, UINT32 rate)
{
#if defined(WITH_GFX_AV1)
	if (e->av1 &&
	    freerdp_av1_context_get_option(e->av1, FREERDP_AV1_CONTEXT_OPTION_BITRATE) !=
	        rate / 1000u &&
	    !freerdp_av1_context_set_option(e->av1, FREERDP_AV1_CONTEXT_OPTION_BITRATE, rate / 1000u))
		WLog_DBG(TAG, "AV1 bitrate update unavailable");
#endif
#if defined(WITH_GFX_AZURE)
	if (e->hevc &&
	    freerdp_hevc_context_get_option(e->hevc, FREERDP_HEVC_CONTEXT_OPTION_BITRATE) != rate &&
	    !freerdp_hevc_context_set_option(e->hevc, FREERDP_HEVC_CONTEXT_OPTION_BITRATE, rate))
		WLog_DBG(TAG, "HEVC bitrate update unavailable");
#endif
	e->targetBitrate = rate;
	e->perf.byteDebt = MIN(e->perf.byteDebt, (UINT64)rate * 120 / 8000);
	if (e->h264 && !h264_context_set_option(e->h264, H264_CONTEXT_OPTION_BITRATE,
	                                        MIN(rate, (UINT32)INT32_MAX)))
		WLog_DBG(TAG, "Encoder cannot update bitrate live");
}

#ifdef __linux__
/* Per-connection, nonblocking, bounded work. Require a private runtime directory.
 * Never replace an endpoint owned by another active shadow process. */
static int control_open(ShadowPerformance* p)
{
	const char* dir = getenv("XDG_RUNTIME_DIR");
	struct stat st = { 0 };
	if (!enabled("FREERDP_SHADOW_CONTROL") || !dir || *dir != '/' || lstat(dir, &st) ||
	    !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
		return -1;
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	const int n = snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/freerdp-shadow-control.sock", dir);
	if (n <= 0 || (size_t)n >= sizeof(sa.sun_path))
		return -1;
	const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0)
	{
		if (errno != EADDRINUSE || lstat(sa.sun_path, &st) || !S_ISSOCK(st.st_mode) ||
		    st.st_uid != geteuid() || !connect(fd, (struct sockaddr*)&sa, sizeof(sa)) ||
		    errno != ECONNREFUSED || unlink(sa.sun_path) ||
		    bind(fd, (struct sockaddr*)&sa, sizeof(sa)))
			goto fail;
	}
	if (chmod(sa.sun_path, 0600))
	{
		unlink(sa.sun_path);
		goto fail;
	}
	memcpy(p->path, sa.sun_path, (size_t)n + 1);
	return fd;
fail:
	close(fd);
	return -1;
}

static BOOL command(rdpShadowEncoder* e, const char* cmd)
{
	ShadowPerformance* p = &e->perf;
	if (!strcmp(cmd, "status"))
		return TRUE;
	if (p->allowRelay && !strncmp(cmd, "link1 ", 6))
		return shadow_relay_parse(&p->relay, cmd + 6, GetTickCount64());
	if (!strcmp(cmd, "reset"))
		defaults(e);
	else if (!strncmp(cmd, "predictive ", 11))
	{
		if (!e->adaptive || !shadow_predictive_mode(&p->predictive, cmd + 11, GetTickCount64()))
			return FALSE;
		/* Retain outstanding damage on live switches. */
		p->activity.key = p->activity.lastKey = p->activity.nextBulk = 0;
		p->activity.videoUntil = p->activity.streamUntil = p->activity.scrollUntil = 0;
		p->activity.bypass = FALSE;
		if (!p->predictive.active)
		{
			if (p->activity.remaining)
				e->gfxHeld = TRUE;
			shadow_activity_pause(&p->activity);
		}
		p->activity.nextDetail = 0;
		shadow_device_set(&p->devices, SD_PRESSURE, 0);
	}
	else if (!strncmp(cmd, "quality ", 8))
	{
		size_t i = 0;
		for (; i < ARRAYSIZE(modes); i++)
			if (!strcmp(cmd + 8, modes[i]))
				break;
		if (i == ARRAYSIZE(modes))
			return FALSE;
		p->quality = (UINT32)i;
		if (i == 2 && e->gfxSnapshotValid && p->dirty)
		{
			for (size_t j = 0; j < p->dirtyCount; j++)
				if (!p->dirty[j])
				{
					p->dirty[j] = 3;
					p->pending++;
				}
		}
	}
	else if (!strncmp(cmd, "bandwidth ", 10))
	{
		const UINT32 kbps = shadow_bandwidth_kbps(cmd + 10);
		if (!kbps)
			return FALSE;
		p->ceiling = kbps * 1000;
		e->targetBitrate = p->ceiling;
	}
	else if (!strcmp(cmd, "fps auto"))
	{
		p->targetFps = number(getenv("FREERDP_SHADOW_FPS"), 1, 60, 30);
		p->maxFps = number(getenv("FREERDP_SHADOW_MAX_FPS"), p->targetFps, 60, 60);
		p->fps = p->targetFps;
	}
	else if (!strncmp(cmd, "fps ", 4))
	{
		const UINT32 fps = number(cmd + 4, 1, 60, 0);
		if (!fps)
			return FALSE;
		p->fps = p->maxFps = p->targetFps = fps;
	}
	else
		return FALSE;
	if (p->quality || p->predictive.mode != SHADOW_PREDICT_AUTO || !strcmp(cmd, "reset"))
		shadow_detail_cancel(p);
	/* Apply eligibility before returning status to the controller. Preserve
	 * pressure history when switching between enabled predictive levels. */
	if (e->adaptive)
		shadow_scheduler_tick(e, GetTickCount64());
	set_rate(e, e->targetBitrate);
	p->nextFrame = 0;
	return TRUE;
}

const char* shadow_performance_quality(const rdpShadowEncoder* e)
{
	return modes[e->perf.quality];
}

ShadowDimensions shadow_performance_dimensions(const rdpShadowEncoder* e)
{
	const rdpShadowSubsystem* desktop = e->client->subsystem;
	rdpShadowSurface* surface = e->server->surface;
	ShadowDimensions dimensions = { 0 };
	if (desktop && surface)
	{
		/* RandR refreshes all four values under the surface lock. */
		EnterCriticalSection(&surface->lock);
		dimensions.captureWidth = desktop->captureWidth;
		dimensions.captureHeight = desktop->captureHeight;
		dimensions.logicalWidth = desktop->logicalWidth;
		dimensions.logicalHeight = desktop->logicalHeight;
		LeaveCriticalSection(&surface->lock);
	}
	return dimensions;
}

const char* shadow_performance_backend(const rdpShadowEncoder* e, BOOL* hardware)
{
	const char* codec = e->perf.codec;
	*hardware = e->h264 && codec && !strncmp(codec, "AVC", 3) &&
	            h264_context_get_option(e->h264, H264_CONTEXT_OPTION_HW_ACCEL);
	if (codec && !strcmp(codec, "HEVC420"))
	{
#if defined(WITH_GFX_AZURE)
		*hardware = e->hevc && freerdp_hevc_context_get_option(
		                           e->hevc, FREERDP_HEVC_CONTEXT_OPTION_HW_ACCEL) != 0;
#endif
		return *hardware ? "hevc_vaapi" : "FFmpeg HEVC";
	}
	if (codec && !strcmp(codec, "AV1"))
		return "libaom";
	return *hardware ? "hardware" : "software";
}

static void control(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	for (unsigned x = 0; p->fd >= 0 && x < 4; x++)
	{
		char cmd[192], out[8192];
		struct sockaddr_un sa = { 0 };
		socklen_t len = sizeof(sa);
		const ssize_t n = recvfrom(p->fd, cmd, sizeof(cmd), MSG_TRUNC, (struct sockaddr*)&sa, &len);
		if (n < 0)
			break;
		if (!n || n >= (ssize_t)sizeof(cmd) || len <= sizeof(sa.sun_family) || len > sizeof(sa) ||
		    memchr(cmd, 0, (size_t)n))
			continue;
		cmd[n] = 0;
		const FreeRDP_MultitransportStats* u = &p->udp;
		BOOL hw = FALSE;
		const ShadowDynamicStats dyn = shadow_dynamic_stats(e->server);
		const rdpShadowSubsystem* desktop = e->client->subsystem;
		const ShadowDimensions dims = shadow_performance_dimensions(e);
		const char* backend = shadow_performance_backend(e, &hw);
		int count =
		    !command(e, cmd)
		        ? snprintf(out, sizeof(out), "{\"error\":\"invalid command\"}")
		        : snprintf(
		              out, sizeof(out),
		              "{\"requested_codec\":\"%s\",\"negotiated_codec\":\"%s\",\"encoder\":\"%s\","
		              "\"fallback_reason\":\"%s\",\"gfx_offers\":\"%s\",\"wire_codec_id\":%u,"
		              "\"gfx_version\":%u,\"gfx_flags\":%u,\"quality\":\"%s\",\"fps\":%u,\"target_"
		              "fps\":%u,\"limit_kbps\":%u,"
		              "\"base_fps\":%u,\"max_fps\":%u,\"target_kbps\":%u,\"sent_kbps\":%u,"
		              "\"measured_kbps\":%u,\"rtt_ms\":%u,"
		              "\"ack_ms\":%u,\"pending_frames\":%u,\"client_queue\":%u,\"queued_bytes\":%u,"
		              "\"codec\":\"%s\",\"hardware\":%s,\"tile_level\":%u,\"pending_tiles\":%u,"
		              "\"transport\":\"%s\",\"udp_ready\":%s,\"udp_version\":%u,\"udp_media\":%s,"
		              "\"udp_sent\":%" PRIu64 ",\"udp_received\":%" PRIu64
		              ",\"retransmits\":%" PRIu64 ","
		              "\"udp_cwnd\":%u,\"udp_inflight\":%u,\"tcp_sent\":%" PRIu64 ","
		              "\"frames\":%" PRIu64 ",\"fills\":%" PRIu64 ",\"moves\":%" PRIu64
		              ",\"cache_hits\":%" PRIu64 ","
		              "\"refined\":%" PRIu64 ",\"upgrades\":%" PRIu64 ",\"planar\":%" PRIu64
		              ",\"encode_ms\":%u,"
		              "\"camera_hw\":%d,\"speaker_format\":%d,\"mic_format\":%d,"
		              "\"speaker_bytes\":%" PRId64 ",\"mic_bytes\":%" PRId64
		              ",\"camera_bytes\":%" PRId64 ","
		              "\"udp_gfx\":%" PRIu64 ",\"udp_camera\":%" PRIu64 ",\"udp_speaker\":%" PRIu64
		              ",\"udp_mic\":%" PRIu64 ",\"desktop\":\"%s\",\"input\":\"%s\","
		              "\"capture_width\":%u,\"capture_height\":%u,"
		              "\"logical_width\":%u,\"logical_height\":%u,"
		              "\"dynamic_listener\":%s,\"dynamic_exact\":%s,\"dynamic_reason\":\"%s\","
		              "\"requested_width\":%u,\"requested_height\":%u,\"resize_ms\":%" PRIu64
		              ",\"resizes\":%" PRIu64 ",\"fallbacks\":%" PRIu64
		              ",\"restore_failures\":%" PRIu64 "}",
		              p->requested ? p->requested : "off",
		              p->negotiated ? p->negotiated : "pending", backend,
		              p->fallback ? p->fallback : "", p->offers, p->sentCodecId,
		              e->client->confirmedCaps.version, e->client->confirmedCaps.flags,
		              modes[p->quality], p->actualFps, p->fps, p->ceiling / 1000, p->targetFps,
		              p->maxFps, e->targetBitrate / 1000, p->throughput, p->estimated, p->rtt,
		              p->ackMs, shadow_encoder_inflight_frames(e), e->queueDepth, p->queued,
		              p->codec ? p->codec : "pending", hw ? "true" : "false", e->tileLevel,
		              p->pending, u->gfx ? "UDP" : "TCP", u->ready ? "true" : "false", u->version,
		              u->media ? "true" : "false", u->sentBytes, u->receivedBytes, u->retransmits,
		              u->cwnd, u->inFlight, p->tcpBytes, p->frames, p->fills, p->copies, p->hits,
		              p->refinements, p->upgrades, p->planar, p->encodeMs,
		              (int)(shadow_device_gauge(&p->devices, SD_CAMERA_FRONT_HW) +
		                    shadow_device_gauge(&p->devices, SD_CAMERA_REAR_HW) +
		                    shadow_device_gauge(&p->devices, SD_CAMERA_UNKNOWN_HW)),
		              (int)shadow_device_gauge(&p->devices, SD_SPEAKER_FORMAT),
		              (int)shadow_device_gauge(&p->devices, SD_MIC_FORMAT),
		              (INT64)shadow_device_counter(&p->devices, SD_SPEAKER_BYTES),
		              (INT64)shadow_device_counter(&p->devices, SD_MIC_BYTES),
		              (INT64)(shadow_device_counter(&p->devices, SD_CAMERA_FRONT_BYTES) +
		                      shadow_device_counter(&p->devices, SD_CAMERA_REAR_BYTES) +
		                      shadow_device_counter(&p->devices, SD_CAMERA_UNKNOWN_BYTES)),
		              u->gfxBytes, u->cameraBytes, u->audioBytes, u->microphoneBytes,
		              desktop && desktop->captureBackend ? desktop->captureBackend : "unknown",
		              desktop && desktop->inputBackend ? desktop->inputBackend : "unknown",
		              dims.captureWidth, dims.captureHeight, dims.logicalWidth, dims.logicalHeight,
		              e->client->dynamicPeer ? "true" : "false", dyn.exact ? "true" : "false",
		              dyn.reason, dyn.width, dyn.height, dyn.elapsed, dyn.changes, dyn.fallbacks,
		              dyn.failures);
		if (count > 0 && (size_t)count < sizeof(out) && !strstr(out, "\"error\""))
		{
			const ShadowPredictive* model = &p->predictive;
			const ShadowPredictiveLink* link = model->udpGfx ? &model->udp : &model->tcp;
			const ShadowActivity* a = &p->activity;
			const UINT64 now = GetTickCount64();
			const size_t left = sizeof(out) - (size_t)count + 1;
			const int n = snprintf(
			    out + count - 1, left,
			    ",\"relay_feedback\":%u,\"relay_live\":%u,\"relay_rtt_ms\":%u,"
			    "\"relay_delivery_kbps\":%u,\"relay_decode_bytes\":%u,"
			    "\"relay_gap_ms\":%u,\"relay_jitter_ms\":%u,\"relay_present_ms\":%u,"
			    "\"relay_http_ms\":%u,\"relay_ice_ms\":%u,\"relay_sctp_ms\":%u,"
			    "\"relay_cwnd\":%u,\"relay_rwnd\":%u,\"relay_buffered\":%u,"
			    "\"relay_limited\":%u,\"filter_rtt_ms\":%u,\"filter_kbps\":%u"
			    ",\"predictive\":\"%s\",\"effective\":\"%s\",\"activity\":\"%s\","
			    "\"pressure\":%u,\"safe_kbps\":%u,\"baseline_rtt_ms\":%u,"
			    "\"queue_delay_ms\":%u,\"forecast_ms\":%u,\"confidence_pct\":%u,"
			    "\"predictive_cpu_us\":%" PRIu64 ",\"budget_us\":%u,\"budget_exhaustions\":%" PRIu64
			    ","
			    "\"interactive_frames\":%" PRIu64 ",\"interactive_bytes\":%" PRIu64 ","
			    "\"pointer_frames\":%" PRIu64 ",\"pending_text\":%u,\"pending_image\":%u,"
			    "\"video_target_fps\":%u,\"video_"
			    "divisor\":%u,"
			    "\"speaker_bps\":%" PRIu64 ",\"speaker_payload_kbps\":%u,"
			    "\"speaker_queue_frames\":%" PRIu64 ",\"speaker_dropped_frames\":%" PRIu64 ","
			    "\"speaker_hole_frames\":%" PRIu64 ",\"speaker_errors\":%" PRIu64 ","
			    "\"speaker_gap_ms\":%" PRIu64 ",\"speaker_confirmation_ms\":%" PRIu64 ","
			    "\"speaker_confirmation_age_ms\":%" PRIu64 ","
			    "\"speaker_late\":%" PRIu64 ",\"speaker_changes\":%" PRIu64 ","
			    "\"speaker_normal_ms\":%" PRIu64 ",\"speaker_reduced_ms\":%" PRIu64 ","
			    "\"speaker_emergency_ms\":%" PRIu64 ",\"speaker_throttle_ms\":%" PRIu64 ","
			    "\"speaker_protected_ms\":%" PRIu64 ",\"speaker_recoveries\":%" PRIu64 ","
			    "\"speaker_protected\":%s,\"speaker_recovery\":%s,\"speaker_pressure\":%" PRIu64
			    "}",
			    p->allowRelay ? 1u : 0u, shadow_relay_fresh(&p->relay, now) ? 1u : 0u,
			    p->relay.rtt, shadow_relay_rate(&p->relay), p->relay.decode,
			    p->relay.gap, p->relay.jitter, p->relay.present, p->relay.http, p->relay.ice,
			    p->relay.sctp, p->relay.cwnd, p->relay.rwnd, p->relay.buffered, p->relay.limited,
			    link->relayed ? (UINT32)link->delay : 0u, link->relayed ? link->bandwidthKbps : 0u,
			    shadow_predictive_name(model->mode), shadow_predictive_name(model->effective),
			    shadow_activity_name(a, now), model->pressure, model->safeKbps, link->baseMs,
			    link->queueMs, link->forecastMs, (UINT32)(100 * link->confidence), model->cpuUs,
			    model->budgetUs, model->exhaustions, a->interactiveFrames, a->interactiveBytes,
			    a->pointerFrames, a->pendingText, a->pendingImage,
			    now < a->videoUntil ? a->videoFps : 0, now < a->videoUntil ? a->scale : 1,
			    shadow_device_gauge(&p->devices, SD_SPEAKER_BPS), p->playback.kbps,
			    shadow_device_gauge(&p->devices, SD_SPEAKER_QUEUE_FRAMES),
			    shadow_device_counter(&p->devices, SD_SPEAKER_DROP_FRAMES),
			    shadow_device_counter(&p->devices, SD_SPEAKER_HOLE_FRAMES),
			    shadow_device_counter(&p->devices, SD_SPEAKER_ERRORS),
			    shadow_device_gauge(&p->devices, SD_SPEAKER_GAP_MS),
			    shadow_device_gauge(&p->devices, SD_SPEAKER_CONFIRM_MS),
			    shadow_device_gauge(&p->devices, SD_SPEAKER_CONFIRM_AGE),
			    shadow_device_counter(&p->devices, SD_SPEAKER_LATE),
			    shadow_device_counter(&p->devices, SD_SPEAKER_CHANGES),
			    shadow_device_counter(&p->devices, SD_SPEAKER_NORMAL_MS),
			    shadow_device_counter(&p->devices, SD_SPEAKER_REDUCED_MS),
			    shadow_device_counter(&p->devices, SD_SPEAKER_EMERGENCY_MS),
			    shadow_device_counter(&p->devices, SD_SPEAKER_THROTTLE_MS),
			    shadow_device_counter(&p->devices, SD_SPEAKER_PROTECTED_MS),
			    shadow_device_counter(&p->devices, SD_SPEAKER_RECOVERIES),
			    p->playback.protectedAudio ? "true" : "false",
			    p->playback.recovering ? "true" : "false",
			    shadow_device_gauge(&p->devices, SD_SPEAKER_PRESSURE));
			count = (n > 0 && (size_t)n < left) ? count + n - 1 : 0;
			if (count > 0)
			{
				const int extra =
				    shadow_pen_status(out + count - 1, sizeof(out) - (size_t)count + 1, e);
				count = extra > 0 ? count + extra - 1 : 0;
			}
			if (count > 0)
			{
				const int extra = shadow_scheduler_status(
				    out + count - 1, sizeof(out) - (size_t)count + 1, &p->scheduler);
				count = extra > 0 ? count + extra - 1 : 0;
			}
		}
		if (count > 0 && (size_t)count < sizeof(out))
			(void)sendto(p->fd, out, (size_t)count, MSG_NOSIGNAL, (struct sockaddr*)&sa, len);
	}
}
#endif

static void probe(rdpContext* ctx, ShadowPerformance* p, UINT64 now)
{
	rdpAutoDetect* a = ctx->autodetect;
	if (!a || !freerdp_settings_get_bool(ctx->settings, FreeRDP_NetworkAutoDetect))
		return;
	if (p->measuring)
	{
		if (!a->BandwidthMeasureStop(a, RDP_TRANSPORT_TCP, p->sequence, 0))
			WLog_DBG(TAG, "Bandwidth measurement unavailable");
		p->measuring = FALSE;
		return;
	}
	if (now - p->lastProbe < 3000 || now - p->lastFrame > 500)
		return;
	p->lastProbe = now;
	/* Delimit actual desktop traffic. Never generate a test payload on a metered link. */
	if (!p->udp.gfx && a->BandwidthMeasureStart && a->BandwidthMeasureStop)
	{
		p->measuring = a->BandwidthMeasureStart(a, RDP_TRANSPORT_TCP, ++p->sequence);
	}
}

void shadow_performance_tick(rdpShadowEncoder* e)
{
	if ((!e->adaptive && !e->perf.sessionStarted) || !e->client->activated)
		return;
	ShadowPerformance* p = &e->perf;
	rdpContext* ctx = &e->client->context;
	const UINT64 now = GetTickCount64();
	if (!p->initialized)
	{
		p->initialized = TRUE;
		p->lastFps = p->lastSample = p->lastProbe = now;
#ifdef __linux__
		if (e->adaptive && e->server->authentication && e->client->mayView && !e->client->inLobby)
			p->fd = control_open(p);
#endif
	}
#ifdef __linux__
	control(e);
#endif
	const ShadowRelaySample* relay = shadow_relay_fresh(&p->relay, now) ? &p->relay : NULL;
	if (e->adaptive)
	{
		shadow_scheduler_tick(e, now);
		if (p->scheduler.pressure >= SS_BUSY)
			p->predictive.cpuHeldUntil = MAX(p->predictive.cpuHeldUntil, now + 500);
		const ShadowPredictiveInput sample = { .now = now,
			                                   .limit = p->ceiling / 1000,
			                                   .rtt = relay ? relay->rtt : p->rtt,
			                                   .queued = p->queued,
			                                   .ack = p->ackMs,
			                                   .depth = e->queueDepth,
			                                   .inflight = shadow_encoder_inflight_frames(e),
			                                   .lastAck = e->lastAckTick,
			                                   .estimate = p->estimated,
			                                   .measured = p->lastMeasurement,
			                                   .tcpBytes = p->tcpBytes,
			                                   .udp = &p->udp,
			                                   .relay = relay,
			                                   .manualQuality = p->quality != 0,
			                                   .cpuBusy = p->scheduler.pressure >= SS_BUSY,
			                                   .transportSample = p->lastSample,
			                                   .encode = p->encodeMs,
			                                   .fps = p->fps,
			                                   .frames = p->frames };
		const BOOL enabled = p->predictive.active;
		shadow_predictive_tick(&p->predictive, p->tcpFd, &sample);
		shadow_detail_transition(p, now);
		if (enabled && !p->predictive.active)
		{
			if (p->activity.remaining)
				e->gfxHeld = TRUE;
			shadow_activity_pause(&p->activity);
		}
		const UINT32 level = p->predictive.pressure;
		const BOOL interactive = now - p->activity.lastKey < 600 || now < p->activity.scrollUntil ||
		                         shadow_pen_active(e, now);
		const ShadowPredictiveLink* link =
		    p->predictive.udpGfx ? &p->predictive.udp : &p->predictive.tcp;
		shadow_playback_update(&p->playback, &p->devices, now, p->activity.lastKey,
		                       MIN(e->targetBitrate / 1000, p->predictive.safeKbps), level,
		                       link->queued, p->predictive.active && !p->predictive.cpuOnly,
		                       now < p->activity.videoUntil);
		if (!p->predictive.udpGfx)
			shadow_playback_feedback(&p->playback, &p->devices, now, link->baseMs);
		if (p->playback.fps && p->activity.videoFps > p->playback.fps)
			p->activity.videoFps = p->playback.fps;
		shadow_device_set(&p->devices, SD_PRESSURE,
		                  (level && interactive) || p->playback.riskSince ? 2 : level);
		/* CPU contention may defer camera and bulk I/O. Never change the
		 * microphone or music codec because a machine is busy. */
		shadow_device_set(&p->devices, SD_COMPUTE_PRESSURE,
		                  p->scheduler.pressure >= SS_CONTENDED ? p->scheduler.pressure - 1 : 0);
		if (p->activity.key && now - p->activity.key > 250)
			p->activity.key = 0;
	}
	const UINT64 elapsed = now - p->lastSample;
	if (elapsed < 250)
		return;
	p->lastSample = now;
	if (!freerdp_get_stats(ctx->rdp, nullptr, &p->tcpBytes, nullptr, nullptr))
		return;
	p->queued = 0;
#ifdef __linux__
	struct tcp_info info = { 0 };
	socklen_t len = sizeof(info);
	int queue = 0;
	if (!getsockopt(p->tcpFd, IPPROTO_TCP, TCP_INFO, &info, &len))
		p->rtt = (info.tcpi_rtt + 999) / 1000;
	if (!ioctl(p->tcpFd, SIOCOUTQNSD, &queue) && queue > 0)
		p->queued = (UINT32)queue;
#endif
#if defined(WITH_RDPEUDP) && defined(FREERDP_HAS_SERVER_MULTITRANSPORT)
	if (p->udpEnabled && freerdp_multitransport_server_get_stats(ctx, &p->udp) && p->udp.gfx)
	{
		p->queued = p->udp.queuedBytes;
		if (p->udp.rttMs)
			p->rtt = p->udp.rttMs;
	}
#endif
	if (relay)
	{
		p->rtt = relay->rtt;
		p->queued = MAX(p->queued, relay->queued);
	}
	if (e->adaptive && (!relay || p->measuring))
		probe(ctx, p, now);
	p->totalBytes = p->tcpBytes + p->udp.sentBytes;
	const UINT64 bytes = p->totalBytes - MIN(p->totalBytes, p->lastBytes);
	p->lastBytes = p->totalBytes;
	p->throughput = (UINT32)MIN(bytes * 8 / elapsed, UINT32_MAX);
	if (now - p->lastFps >= 1000)
	{
		const UINT32 oldFps = p->fps;
		p->actualFps = (UINT32)((1000 * (p->motionFrames - p->counted) + 500) / (now - p->lastFps));
		p->lastFps = now;
		p->counted = p->motionFrames;
		if (!e->adaptive)
			return;
		/* Raise the pacing ceiling only under sustained motion with spare capacity.
		 * Reduce excess frames before sacrificing detail at the target rate. */
		const BOOL busy = p->throughput * 1000ULL > e->targetBitrate * 9ULL / 10 || p->late ||
		                  p->byteDebt > e->targetBitrate / 100 ||
		                  p->queued > e->targetBitrate / 160 || p->encodeMs * p->fps > 850;
		if (busy || p->actualFps < p->targetFps / 2 || now - p->lastMotion > 500)
		{

			p->fps = MAX(p->targetFps, p->fps - MIN(10u, p->fps));
		}
		else if (p->actualFps * 5 >= p->fps * 4 && p->ackMs < MAX(p->rtt + 70u, 100u) &&
		         p->throughput * 1000ULL < e->targetBitrate * 3ULL / 4)
		{
			p->fps = MIN(p->maxFps, p->fps + 5);
		}
		if (p->fps != oldFps)
			p->nextFrame = 0;
	}
	if (!e->adaptive)
		return;
	const UINT32 inFlight = shadow_encoder_inflight_frames(e);
	const UINT32 depth =
	    (e->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT || !inFlight) ? 0 : e->queueDepth;
	const UINT32 backlog = MAX(p->queued, depth);
	const UINT32 rate = e->targetBitrate;
	const BOOL late = inFlight && now - e->lastAckTick > MAX(250u, 3u * p->rtt);
	const BOOL congested = late || (p->udp.retransmits > p->previousLoss + 3) ||
	                       backlog > rate / 64 ||
	                       (inFlight > 2 && p->ackMs > MAX(180u, p->rtt + 120u));
	p->previousLoss = p->udp.retransmits;
	p->late = congested ? MIN(p->late + 1, 10u) : 0;
	if (p->late >= 2 && now - p->lastReduction >= 1000 && rate > MIN(p->ceiling, 1000000u))
	{
		/* An application-limited bandwidth sample is a lower bound, never
		 * shrink merely because an idle desktop had little to transmit. */
		const UINT32 floor = MIN(p->ceiling, 1000000u);
		UINT32 next = rate - rate / 5;
		if (!relay && !p->udp.gfx && p->estimated && now - p->lastMeasurement < 5000)
			next = MAX(next, MIN(rate - rate / 16, p->estimated * 1000));
		set_rate(e, MAX(floor, next));
		p->lastReduction = now;
	}
	else if (!congested && rate < p->ceiling && p->throughput > rate / 2500)
		set_rate(e, rate + MIN(p->ceiling - rate, MAX(rate / 16, 125000u)));
	if (congested || p->throughput * 1000ULL > (UINT64)rate + rate / 12)
		e->tileLevel = MIN(e->tileLevel + 1, 4u);
	else if (e->tileLevel && p->throughput * 1000ULL < rate * 3ULL / 4)
		e->tileLevel--;
}

void shadow_performance_ack(rdpShadowEncoder* e, UINT32 id, UINT32 depth)
{
	const UINT64 now = GetTickCount64();
	ShadowPerformance* p = &e->perf;
	const UINT32 pending = e->frameId - e->lastAckframeId;
	const UINT32 delta = id - e->lastAckframeId;
	if (depth != SUSPEND_FRAME_ACKNOWLEDGEMENT && e->queueDepth != SUSPEND_FRAME_ACKNOWLEDGEMENT &&
	    (!delta || delta > pending))
		return;
	if (depth != SUSPEND_FRAME_ACKNOWLEDGEMENT && e->frameId - id >= 0x80000000u)
		return;
	if (depth != SUSPEND_FRAME_ACKNOWLEDGEMENT && e->frameId - id < ARRAYSIZE(p->ackTimes))
	{
		const UINT64 sent = p->ackTimes[id % ARRAYSIZE(p->ackTimes)];
		if (sent && now >= sent)
		{
			p->ackMs = (UINT32)((p->ackMs * 3ULL + MIN(now - sent, 10000ULL) + 2) / 4);
			shadow_latency_observe(&p->ackLatency, now - sent);
			shadow_pen_ack(e, id, now);
			const size_t slot = id % ARRAYSIZE(p->activity.ackId);
			if (p->activity.ackStart[slot] && p->activity.ackId[slot] == id)
			{
				shadow_latency_observe(&p->activity.responseLatency,
				                       now - p->activity.ackStart[slot]);
				p->activity.ackStart[slot] = 0;
			}
			p->ackTimes[id % ARRAYSIZE(p->ackTimes)] = 0;
		}
	}
	e->lastAckframeId = depth == SUSPEND_FRAME_ACKNOWLEDGEMENT ? e->frameId : id;
	e->lastAckTick = now;
	e->queueDepth = depth;
	e->everAcked = TRUE;
	e->warnedNoAck = FALSE;
}

void shadow_performance_sent(rdpShadowEncoder* e, UINT64 start)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 now = GetTickCount64();
	p->ackTimes[e->frameId % ARRAYSIZE(p->ackTimes)] = now;
	if (e->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT)
		e->lastAckframeId = e->frameId;
	if (e->frameId - e->lastAckframeId == 1)
		e->lastAckTick = now;
	p->encodeMs = (UINT32)((p->encodeMs * 3ULL + now - start) / 4);
	shadow_latency_observe(&p->encodeLatency, now - start);
	p->frames++;
	if (!p->refining)
	{
		p->motionFrames++;
		p->lastMotion = now;
	}
	ShadowActivity* a = &p->activity;
	const BOOL penFrame = p->pen.frameTiles != 0;
	if (!p->refining && p->predictive.active && !penFrame)
	{
		if (a->urgent)
		{
			a->interactiveFrames++;
			a->interactiveBytes += p->frameBytes;
			if (a->key && a->captured >= a->key)
			{
				shadow_latency_observe(&a->inputLatency, now - a->key);
				const size_t slot = e->frameId % ARRAYSIZE(a->ackId);
				a->ackId[slot] = e->frameId;
				a->ackStart[slot] = a->key;
				a->key = 0;
			}
		}
		shadow_activity_feedback(e, p->frameBytes, now);
	}
	/* The adaptive scheduler can hold a large background update for
	 * longer. An eligible key bypasses this debt, never transport limits. */
	const UINT32 budget = p->playback.graphics ? p->playback.graphics : p->predictive.safeKbps;
	const UINT32 pace =
	    p->predictive.active && budget ? MIN(e->targetBitrate, budget * 1000) : e->targetBitrate;
	const UINT64 drained = (now - p->debtTime) * pace / 8000;
	p->debtTime = now;
	p->byteDebt -= MIN(drained, p->byteDebt);
	p->byteDebt = MIN(
	    p->byteDebt + p->frameBytes,
	    (UINT64)pace *
	        (p->predictive.active && now >= a->videoUntil && now >= a->scrollUntil ? 320u : 120u) /
	        8000);
	shadow_pen_sent(e, now);
	p->frameBytes = 0;
	p->lastFrame = now;
	/* Recovery frames have their own timer. Account their actual bandwidth
	 * and ACKs above without reserving a slot on the motion clock. */
	if (p->refining && p->handoff.tiles)
		return;
	/* Accumulate deadlines in fps*ms to avoid rounding 30fps to 25fps. */
	const UINT64 base = start * p->fps;
	if (penFrame || p->nextFrame + 1000 < base || p->nextFrame > base + 1000)
		p->nextFrame = base;
	p->nextFrame += 1000;
	/* Bulk tiles must not consume the next pen slot. A whole-frame-only
	 * peer has no tile snapshot, so pace its fallback on the pen clock. */
	if (penFrame || (!p->refining && !e->gfxSnapshotValid && shadow_pen_active(e, now)))
		p->pen.nextFrame = start + 1000 / MAX(1u, p->maxFps);
	if (!p->refining)
		p->deadline = now + (p->quality == 2 ? 180 : p->quality == 1 ? 650 : 350);
}

/* A pen can bypass byte debt, video pacing and the normal motion clock.
 * Keep the queue guard shared. The caller also checks blocked output, VCM
 * and maximum outstanding frames. Bulk work never borrows this exception. */
static BOOL must_wait(rdpShadowEncoder* e, BOOL allowPen)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 now = GetTickCount64();
	const BOOL pen = allowPen && shadow_pen_active(e, now);
	if (!e->adaptive)
		return pen && now < p->pen.nextFrame;
	if (p->predictive.active)
	{
		const ShadowActivity* a = &p->activity;
		const ShadowPredictiveLink* link =
		    p->predictive.udpGfx ? &p->predictive.udp : &p->predictive.tcp;
		const UINT32 safe = p->playback.graphics
		                        ? p->playback.graphics
		                        : MAX(500u, MIN(e->targetBitrate / 1000u, p->predictive.safeKbps));
		const UINT64 age = now - p->lastFrame;
		const BOOL key = a->key && now - a->key < 250 && !a->bypass;
		if (link->queued * 8ULL > safe * 40ULL && age < 120)
			return TRUE;
		if (pen)
			return now < p->pen.nextFrame;
		if (key && age >= 5)
			return FALSE;
		/* A coalesced pointer may pass video pacing and background byte
		 * debt. Keep the send queue guard and leave room for a key. */
		if (a->sentGeneration && a->pointerInput > a->pointerSent &&
		    now - a->pointerInput < 100 && age >= 12 && now - a->pointerSent >= 16 &&
		    shadow_encoder_inflight_frames(e) < MIN(6u, e->maxInFlight))
			return FALSE;
		if (now < a->streamUntil && age >= 28 && shadow_encoder_inflight_frames(e) < 5)
			return FALSE;
		if (p->playback.protectedAudio && now >= a->scrollUntil)
		{
			/* Yield to the sound thread before admitting more bulk work.
			 * Never hold the channel lock while waiting. */
			if (age < 150 && (shadow_device_gauge(&p->devices, SD_SPEAKER_QUEUE_FRAMES) >= 960 ||
			                  link->queued * 8ULL > safe * 12ULL))
				return TRUE;
			if (p->playback.suspended && age < 1000)
				return TRUE;
		}
		if (!p->predictive.cpuOnly && now < a->videoUntil && now >= a->scrollUntil && a->videoFps &&
		    (now - p->lastMotion + MIN(14u, p->encodeMs + 5)) * MIN(a->videoFps, p->fps) < 915)
			return TRUE;
		const UINT32 pending = shadow_encoder_inflight_frames(e);
		if (e->maxInFlight > 1 && pending + 1 >= e->maxInFlight && age < 180)
			return TRUE;
		if (p->predictive.pressure >= 2 && pending >= 3 && age < MIN(100u, MAX(30u, p->rtt / 4)))
			return TRUE;
		const UINT64 grace = p->playback.graphics
		                         ? (now < a->videoUntil && !p->playback.riskSince &&
		                                    !link->queued && !p->predictive.pressure && p->rtt < 230
		                                ? 80u
		                                : 5u)
		                     : now < a->videoUntil  ? 85u
		                     : now < a->scrollUntil ? 60u
		                                            : 15u;
		return p->byteDebt > (age + grace) * safe / 8 || (now + 1) * p->fps < p->nextFrame;
	}
	const UINT32 grace = p->quality == 2 ? 180 : 100;
	if (p->queued > e->targetBitrate / 40 && now - p->lastFrame < grace)
		return TRUE;
	if (pen)
		return now < p->pen.nextFrame;
	const UINT64 credit = (now - p->debtTime + 50) * e->targetBitrate / 8000;
	return p->byteDebt > credit || (now + 1) * p->fps < p->nextFrame;
}

BOOL shadow_performance_wait(rdpShadowEncoder* e)
{
	return must_wait(e, TRUE);
}

BOOL shadow_performance_bulk_wait(rdpShadowEncoder* e)
{
	return must_wait(e, FALSE);
}

UINT32 shadow_performance_level(rdpShadowEncoder* e, UINT32 count)
{
	if (e->perf.pen.frameTiles)
		return 0;
	if (count <= 16 && (!e->perf.predictive.active || !e->perf.activity.remaining))
		return 0;
	const ShadowPerformance* p = &e->perf;
	if (p->predictive.active)
	{
		const UINT64 now = GetTickCount64();
		if (p->playback.graphics && count > 32)
			return count >= 90 || p->predictive.safeKbps < 4000 ? 4u : 3u;
		if (now < p->activity.streamUntil && !p->activity.urgent)
			return MAX(2u, e->tileLevel);
		if (now < p->activity.scrollUntil)
			return p->predictive.safeKbps < 4000 ? (count > 40 ? 4 : 2) : MIN(1u, e->tileLevel);
		if (now < p->activity.videoUntil)
			return MIN(4u, MAX(e->tileLevel, p->activity.scale > 1  ? 4u
			                                 : p->playback.graphics ? 3u
			                                                        : 1u));
		if (count > 24 && p->rtt >= 200 &&
		    (p->predictive.pressure || p->predictive.safeKbps < 4000))
			return 4;
		if (p->predictive.pressure)
			return MIN(4u, MAX(e->tileLevel, p->predictive.pressure + 1));
	}
	if (e->perf.quality == 2)
		return MIN(e->tileLevel, 2u);
	if (e->perf.quality == 1)
		return MIN(4u, e->tileLevel + 1);
	/* A large first pass at cellular RTT can fill the entire feedback window
	 * before we see the first queue sample. Send detail once motion stops. */
	const UINT32 base = e->perf.rtt > 70 || e->targetBitrate < 12000000u ? 1u : 0u;
	return MAX(e->tileLevel, base);
}
