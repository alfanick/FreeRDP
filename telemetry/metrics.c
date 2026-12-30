/* SPDX-License-Identifier: Apache-2.0 */
/* Prometheus text exposition for local Shadow v1 datagrams. */
#include "exporter.h"

#include <inttypes.h>
#include <string.h>

#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define PREFIX "console_rdp_"

struct field
{
	const char *key, *name, *help;
	double scale;
};

static const struct field counters[] = {
	{ "process_us", "process_cpu_seconds_total", "Server CPU time across all threads", 1e-6 },
	{ "predictive_us", "predictive_cpu_seconds_total", "Additional scheduler and filter CPU time",
	  1e-6 },
	{ "scheduler_cpu_us", "scheduler_cpu_seconds_total", "CPU time spent measuring CPU pressure",
	  1e-6 },
	{ "scheduler_worker_queue_us", "scheduler_worker_queue_seconds_total",
	  "Sum of submission to start delays for measured graphics jobs", 1e-6 },
	{ "scheduler_worker_jobs", "scheduler_worker_jobs_total", "Measured graphics jobs", 1 },
	{ "scheduler_graphics_us", "scheduler_graphics_seconds_total",
	  "Wall time in graphics passes excluding event waits", 1e-6 },
	{ "scheduler_graphics_passes", "scheduler_graphics_passes_total", "Measured graphics passes",
	  1 },
	{ "scheduler_throttled_us", "scheduler_throttled_seconds_total",
	  "CPU throttling time reported by the service cgroup while sampling", 1e-6 },
	{ "scheduler_throttles", "scheduler_throttles_total",
	  "Throttled periods reported by the service cgroup while sampling", 1 },
	{ "exhaustions", "predictive_budget_exhaustions_total",
	  "Optional work batches denied by CPU budget", 1 },
	{ "analysis_tiles", "predictive_analysis_tiles_total", "Tiles inspected for scheduling", 1 },
	{ "interactive_bytes", "predictive_interactive_bytes_total",
	  "Encoded interactive payload bytes", 1 },
	{ "interactive_frames", "predictive_interactive_frames_total", "Interactive frames sent", 1 },
	{ "copied_pixels", "predictive_scroll_pixels_total", "Pixels reused during scrolling", 1 },
	{ "pointer_frames", "predictive_pointer_frames_total",
	  "Frames prioritizing the embedded pointer", 1 },
	{ "media_frames", "predictive_media_frames_total", "Frames scheduled as media", 1 },
	{ "dynamic_resizes", "dynamic_resizes_total", "Exact desktop sizes applied", 1 },
	{ "dynamic_fallbacks", "dynamic_fallbacks_total", "Rejected dynamic layouts", 1 },
	{ "dynamic_restore_failures", "dynamic_restore_failures_total", "Incomplete desktop restores",
	  1 },
	{ "sessions", "sessions_total", "Authenticated desktop sessions started", 1 },
	{ "disconnects", "disconnects_total", "Authenticated desktop sessions ended", 1 },
	{ "frames", "frames_total", "Graphics frames sent including refinements", 1 },
	{ "fills", "fills_total", "Graphics fill operations", 1 },
	{ "moves", "moves_total", "Graphics copy operations", 1 },
	{ "cache_hits", "cache_hits_total", "Graphics cache hits", 1 },
	{ "refined", "refinements_total", "Progressive refinements", 1 },
	{ "upgrades", "upgrades_total", "Graphics quality upgrades", 1 },
	{ "planar", "planar_total", "Planar graphics updates", 1 },
	{ "retransmits", "udp_retransmissions_total", "UDP datagrams retransmitted", 1 },
	{ "udp_offers", "udp_offers_total", "Reliable UDP tunnel offers", 1 },
	{ "udp_ready_total", "udp_tunnels_ready_total", "Reliable UDP tunnels established", 1 },
	{ "udp_fallbacks", "udp_fallbacks_total", "UDP fallbacks including incompatible clients", 1 },
};
static const struct field gauges[] = {
	{ "scheduler_enabled", "scheduler_enabled", "CPU scheduling controller enabled", 1 },
	{ "scheduler_pressure", "scheduler_pressure",
	  "CPU scheduling pressure from zero (healthy) to three (saturated)", 1 },
	{ "scheduler_recovering", "scheduler_recovering", "Restoring graphics parallelism", 1 },
	{ "scheduler_worker_limit", "scheduler_worker_limit",
	  "Graphics worker limit, zero leaves the existing pool unrestricted", 1 },
	{ "scheduler_eligible_cpus", "scheduler_eligible_cpus", "Logical CPUs allowed by affinity", 1 },
	{ "scheduler_physical_cores", "scheduler_physical_cores", "Distinct eligible physical cores",
	  1 },
	{ "scheduler_quota_milli", "scheduler_quota_cores", "Tightest visible finite CPU quota",
	  0.001 },
	{ "scheduler_cpu_weight", "scheduler_cpu_weight", "Service cgroup CPU weight", 1 },
	{ "scheduler_psi_ppm", "scheduler_cpu_pressure_ratio",
	  "Fraction of the last interval with CPU PSI some in the service cgroup", 1e-6 },
	{ "predictive_active", "predictive_active", "Adaptive scheduler enabled on this path", 1 },
	{ "predictive_pressure", "predictive_pressure", "Link pressure level from zero to two", 1 },
	{ "predictive_budget_us", "predictive_cpu_budget_ratio",
	  "Optional CPU budget relative to one core", 1e-6 },
	{ "predictive_interval_ms", "predictive_interval_seconds", "Target estimator sampling interval",
	  0.001 },
	{ "video_fps", "predictive_video_target_fps", "Video frame rate goal", 1 },
	{ "session_ms", "session_duration_seconds", "Current authenticated session duration", 0.001 },
	{ "fps", "frames_per_second", "Motion frame rate excluding refinements", 1 },
	{ "target_fps", "target_frames_per_second", "Current adaptive frame rate target", 1 },
	{ "base_fps", "base_frames_per_second", "Configured motion frame rate target", 1 },
	{ "max_fps", "max_frames_per_second", "Maximum frame rate", 1 },
	{ "sent_kbps", "transmit_bytes_per_second", "Recent combined transmit rate", 125 },
	{ "target_kbps", "bandwidth_target_bytes_per_second", "Adaptive bitrate target", 125 },
	{ "limit_kbps", "bandwidth_limit_bytes_per_second", "Configured bitrate ceiling", 125 },
	{ "measured_kbps", "bandwidth_estimate_bytes_per_second", "Last bandwidth estimate", 125 },
	{ "rtt_ms", "round_trip_time_seconds", "Smoothed transport round trip time", 0.001 },
	{ "ack_ms", "frame_ack_smoothed_seconds", "Smoothed frame acknowledgement time", 0.001 },
	{ "encode_ms", "frame_processing_smoothed_seconds", "Smoothed frame processing time", 0.001 },
	{ "pending_frames", "frames_in_flight", "Frames awaiting acknowledgement", 1 },
	{ "queued_bytes", "queued_bytes", "Bytes waiting to be sent", 1 },
	{ "client_queue", "client_queue", "Client reported queue depth", 1 },
	{ "pending_tiles", "pending_tiles", "Tiles waiting for refinement", 1 },
	{ "tile_level", "tile_level", "Adaptive tile compression level", 1 },
	{ "hardware", "hardware_encoding", "Whether graphics hardware encoding is active", 1 },
	{ "udp_ready", "udp_ready", "Whether the reliable UDP tunnel is ready", 1 },
	{ "udp_media", "udp_media", "Whether media has used UDP in this session", 1 },
	{ "udp_version", "udp_version", "Negotiated RDP UDP protocol version code", 1 },
	{ "udp_cwnd", "udp_congestion_window_datagrams", "UDP congestion window", 1 },
	{ "udp_inflight", "udp_in_flight_datagrams", "UDP datagrams awaiting acknowledgement", 1 },
	{ "gfx_version", "graphics_version", "Negotiated RDPGFX version code", 1 },
	{ "gfx_flags", "graphics_flags", "Negotiated RDPGFX flags", 1 },
	{ "wire_codec_id", "graphics_codec_id", "Last graphics wire codec ID", 1 },
};
static const char* const bounds[] = { "0.001", "0.002", "0.005", "0.01", "0.016", "0.025", "0.033",
	                                  "0.05",  "0.1",   "0.2",   "0.5",  "1",     "2.5",   "+Inf" };

static json_object* field(json_object* s, const char* key)
{
	json_object* obj = NULL;
	json_object_object_get_ex(s, key, &obj);
	return obj;
}

static bool unsigned_value(json_object* value)
{
	return json_object_is_type(value, json_type_int) && json_object_get_int64(value) >= 0;
}

static uint64_t num(json_object* s, const char* key)
{
	json_object* v = field(s, key);
	return json_object_is_type(v, json_type_boolean) ? (uint64_t)json_object_get_boolean(v)
	                                                 : json_object_get_uint64(v);
}

static bool valid_hist(json_object* s, const char* key, const char* sum)
{
	json_object* values = field(s, key);
	if (!json_object_is_type(values, json_type_array) ||
	    json_object_array_length(values) != LEN(bounds) || !unsigned_value(field(s, sum)))
		return false;
	uint64_t last = 0;
	for (size_t i = 0; i < LEN(bounds); i++)
	{
		json_object* v = json_object_array_get_idx(values, i);
		if (!unsigned_value(v) || json_object_get_uint64(v) < last)
			return false;
		last = json_object_get_uint64(v);
	}
	return true;
}

static const struct
{
	const char *buckets, *sum, *name, *help;
} histograms[] = {
	{ "ack_hist", "ack_sum_ms", "frame_ack_seconds", "Frame acknowledgement delay" },
	{ "encode_hist", "encode_sum_ms", "frame_processing_seconds",
	  "Graphics processing and send time" },
	{ "input_hist", "input_sum_ms", "predictive_input_to_frame_seconds",
	  "Server input to interactive frame time" },
	{ "response_hist", "response_sum_ms", "predictive_interactive_ack_seconds",
	  "Server input to interactive frame acknowledgement" },
	{ "detail_hist", "detail_sum_ms", "predictive_refinement_seconds", "Delay before refinement" },
	{ "analysis_hist", "analysis_sum_ms", "predictive_analysis_seconds",
	  "Wall time for a batch of tile analysis" },
};

/* Channel and peer threads increment independent scalar bins. A v1 exporter
 * predating this feature ignores extra numbers in devices, but would reject
 * unknown top-level arrays and discard the rest of the server snapshot. */
static const struct
{
	const char *key, *name, *help;
} device_histograms[] = {
	{ "pen_capture", "pen_input_to_capture_seconds", "Pen report to matching desktop capture" },
	{ "pen_frame", "pen_input_to_frame_seconds",
	  "Pen report to matching priority frame submission" },
	{ "pen_ack", "pen_input_to_ack_seconds",
	  "Pen report to matching priority frame acknowledgement" },
	{ "speaker_wait", "speaker_queue_wait_seconds",
	  "Time from speaker enqueue to processing with the channel lock" },
	{ "speaker_gap", "speaker_submission_gap_seconds",
	  "Gap between RDPSND payload submissions during playback" },
	{ "speaker_confirm", "speaker_confirmation_seconds",
	  "Time to receive a matching speaker block confirmation" },
};

static bool valid_device_hist(json_object* devices, const char* prefix)
{
	char key[64];
	snprintf(key, sizeof(key), "%s_sum_ms", prefix);
	json_object* sum = field(devices, key);
	if (sum && !unsigned_value(sum))
		return false;
	uint64_t count = 0;
	for (size_t i = 0; i < LEN(bounds); i++)
	{
		snprintf(key, sizeof(key), "%s_%zu", prefix, i);
		json_object* bin = field(devices, key);
		if (!sum && !bin)
			continue;
		if (!sum || !unsigned_value(bin) || json_object_get_uint64(bin) > UINT64_MAX - count)
			return false;
		count += json_object_get_uint64(bin);
	}
	return true;
}

static bool valid_link(json_object* obj)
{
	if (!json_object_is_type(obj, json_type_object))
		return false;
	json_object_object_foreach(obj, key, value)
	{
		if (!json_object_is_type(value, json_type_int))
			return false;
		if (json_object_get_int64(value) < 0 && strcmp(key, "residual") &&
		    strcmp(key, "rate_residual") && strcmp(key, "trend"))
			return false;
	}
	return true;
}

static bool valid(json_object* s)
{
	if (!json_object_is_type(s, json_type_object) || num(s, "v") != 1 ||
	    !unsigned_value(field(s, "uptime_ms")) || !unsigned_value(field(s, "sample_ms")) ||
	    !unsigned_value(field(s, "sessions")) || !field(s, "active") || num(s, "active") > 1)
		return false;
	/* v1 requires frame timing. New histograms are optional but atomic. */
	for (size_t i = 0; i < LEN(histograms); i++)
	{
		if (i >= 2 && !field(s, histograms[i].buckets) && !field(s, histograms[i].sum))
			continue;
		if (!valid_hist(s, histograms[i].buckets, histograms[i].sum))
			return false;
	}
	json_object* d = field(s, "devices");
	if (!json_object_is_type(d, json_type_object))
		return false;
	for (size_t i = 0; i < LEN(device_histograms); i++)
		if (!valid_device_hist(d, device_histograms[i].key))
			return false;
	json_object_object_foreach(d, name, value)
	{
		(void)name;
		if (!unsigned_value(value) && !json_object_is_type(value, json_type_boolean))
			return false;
	}
	static const char* const enums[] = { "desktop",
		                                 "input",
		                                 "transport",
		                                 "codec",
		                                 "requested_codec",
		                                 "negotiated_codec",
		                                 "encoder",
		                                 "quality",
		                                 "fallback_reason",
		                                 "udp_state",
		                                 "predictive_mode",
		                                 "predictive_effective",
		                                 "predictive_activity",
		                                 "predictive_filter" };
	json_object_object_foreach(s, key, item)
	{
		if (item == d)
			continue;
		if (!strncmp(key, "scheduler_", 10))
		{
			if (!strcmp(key, "scheduler_enabled") || !strcmp(key, "scheduler_recovering"))
			{
				if (!json_object_is_type(item, json_type_boolean))
					return false;
			}
			else if (!unsigned_value(item) ||
			         (!strcmp(key, "scheduler_pressure") && num(s, key) > 3) ||
			         (!strcmp(key, "scheduler_psi_ppm") && num(s, key) > 1000000))
				return false;
			continue;
		}
		if (!strcmp(key, "predictive_tcp") || !strcmp(key, "predictive_udp"))
		{
			if (!valid_link(item))
				return false;
			continue;
		}
		if (json_object_is_type(item, json_type_array))
		{
			size_t i = 0;
			while (i < LEN(histograms) && strcmp(key, histograms[i].buckets))
				i++;
			if (i == LEN(histograms))
				return false;
			continue;
		}
		if (unsigned_value(item) || json_object_is_type(item, json_type_boolean))
			continue;
		if (!json_object_is_type(item, json_type_string) || json_object_get_string_len(item) > 64)
			return false;
		size_t i = 0;
		while (i < LEN(enums) && strcmp(key, enums[i]))
			i++;
		if (i == LEN(enums))
			return false;
	}
	return true;
}

bool accept_sample(struct exporter* e, const char* data, size_t size, uint64_t now)
{
	json_tokener* tok = json_tokener_new_ex(5);
	if (!tok || size > SAMPLE_MAX)
	{
		if (tok)
			json_tokener_free(tok);
		e->errors++;
		return false;
	}
	json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
	json_object* s = json_tokener_parse_ex(tok, data, (int)size);
	bool ok = json_tokener_get_error(tok) == json_tokener_success &&
	          json_tokener_get_parse_end(tok) == size && valid(s) && num(s, "sample_ms") <= now &&
	          num(s, "sample_ms") >= e->last;
	json_tokener_free(tok);
	if (!ok)
	{
		json_object_put(s);
		e->errors++;
		return false;
	}
	json_object_put(e->sample);
	e->sample = s;
	e->last = num(s, "sample_ms");
	e->stopped = false;
	return true;
}

static void header(FILE* f, const char* name, const char* type, const char* help)
{
	fprintf(f, "# HELP " PREFIX "%s %s.\n# TYPE " PREFIX "%s %s\n", name, help, name, type);
}
static void gauge(FILE* f, const char* key, const char* help, double value)
{
	header(f, key, "gauge", help);
	fprintf(f, PREFIX "%s %.12g\n", key, value);
}
static void counter(FILE* f, const char* key, const char* help, uint64_t value)
{
	header(f, key, "counter", help);
	fprintf(f, PREFIX "%s %" PRIu64 "\n", key, value);
}

static void emit_fields(FILE* f, json_object* s, const struct field* fields, size_t count,
                        bool totals)
{
	for (size_t i = 0; i < count; i++)
	{
		const struct field* c = &fields[i];
		if (!field(s, c->key))
			continue;
		if (!totals)
			gauge(f, c->name, c->help, num(s, c->key) * c->scale);
		else if (c->scale == 1)
			counter(f, c->name, c->help, num(s, c->key));
		else
		{
			header(f, c->name, "counter", c->help);
			fprintf(f, PREFIX "%s %.6f\n", c->name, num(s, c->key) * c->scale);
		}
	}
}

static void histogram(FILE* f, const char* name, const char* help, const uint64_t bins[LEN(bounds)],
                      uint64_t sum)
{
	header(f, name, "histogram", help);
	for (size_t i = 0; i < LEN(bounds); i++)
		fprintf(f, PREFIX "%s_bucket{le=\"%s\"} %" PRIu64 "\n", name, bounds[i], bins[i]);
	fprintf(f, PREFIX "%s_sum %.3f\n" PREFIX "%s_count %" PRIu64 "\n", name, sum / 1000.0, name,
	        bins[LEN(bounds) - 1]);
}

/* Never copy client-controlled strings, even when a future producer adds new values. */
static const char* label(json_object* s, const char* key, const char* const* choices)
{
	const char* raw = json_object_get_string(field(s, key));
	for (size_t i = 0; raw && choices[i]; i++)
		if (!strcasecmp(raw, choices[i]))
			return choices[i];
	return "unknown";
}
#define ENUM(key, ...) label(s, key, (const char* const[]){ __VA_ARGS__, NULL })

static void session(FILE* f, json_object* s)
{
	emit_fields(f, s, gauges, LEN(gauges), false);
	const char* desktop =
	    ENUM("desktop", "x11", "Wayland (GNOME)", "Wayland (KDE)", "Wayland (Hyprland)");
	if (!strcmp(desktop, "Wayland (GNOME)"))
		desktop = "wayland_gnome";
	if (!strcmp(desktop, "Wayland (KDE)"))
		desktop = "wayland_kde";
	if (!strcmp(desktop, "Wayland (Hyprland)"))
		desktop = "wayland_hyprland";
	header(f, "session_info", "gauge", "Desktop, input backend and active graphics transport");
	fprintf(f, PREFIX "session_info{desktop=\"%s\",input=\"%s\",transport=\"%s\"} 1\n", desktop,
	        ENUM("input", "xtest", "portal", "eis", "virtual"), ENUM("transport", "udp", "tcp"));
	const char* encoder =
	    ENUM("encoder", "hardware", "software", "hevc_vaapi", "FFmpeg HEVC", "libaom");
	header(f, "graphics_info", "gauge", "Active graphics pipeline");
	fprintf(f, PREFIX "graphics_info{codec=\"%s\",encoder=\"%s\",quality=\"%s\"} 1\n",
	        ENUM("codec", "progressive", "remotefx", "avc420", "avc444", "avc444v2", "hevc420",
	             "av1", "pending"),
	        !strcmp(encoder, "FFmpeg HEVC") ? "ffmpeg_hevc" : encoder,
	        ENUM("quality", "auto", "responsive", "sharp"));
	header(f, "codec_negotiation_info", "gauge", "Codec negotiation and fallback");
	fprintf(f,
	        PREFIX "codec_negotiation_info{requested=\"%s\",negotiated=\"%s\",reason=\"%s\"} 1\n",
	        ENUM("requested_codec", "auto", "off", "hevc", "av1"),
	        ENUM("negotiated_codec", "avc", "tiles", "hevc420", "av1", "pending"),
	        ENUM("fallback_reason", "none", "client_unsupported", "encoder_unavailable",
	             "encoder_error"));
	header(f, "udp_info", "gauge", "UDP negotiation stage or fallback reason");
	fprintf(f, PREFIX "udp_info{state=\"%s\"} 1\n",
	        ENUM("udp_state", "disabled", "cooldown", "unavailable", "client_omitted",
	             "client_zero_flags", "incompatible", "setup_failed", "offered", "syn_received",
	             "verified", "ready", "rejected", "timeout", "closed"));
	const char* sources[] = { "server", "client", "common" };
	header(f, "udp_flags", "gauge", "Multitransport bit mask");
	char key[48];
	for (size_t i = 0; i < LEN(sources); i++)
	{
		snprintf(key, sizeof(key), "udp_%s_flags", sources[i]);
		if (field(s, key))
			fprintf(f, PREFIX "udp_flags{source=\"%s\"} %" PRIu64 "\n", sources[i], num(s, key));
	}
	const char* surfaces[] = { "capture", "logical", "surface" };
	const char* axes[] = { "width", "height" };
	for (size_t i = 0; i < LEN(axes); i++)
	{
		char metric[48];
		snprintf(metric, sizeof(metric), "display_%s_pixels", axes[i]);
		header(f, metric, "gauge", i ? "Desktop height" : "Desktop width");
		for (size_t j = 0; j < LEN(surfaces); j++)
		{
			snprintf(key, sizeof(key), "%s_%s", surfaces[j], axes[i]);
			if (num(s, key))
				fprintf(f, PREFIX "%s{surface=\"%s\"} %" PRIu64 "\n", metric, surfaces[j],
				        num(s, key));
		}
	}
}

/* One sample per stable logical role, never per client-supplied device identifier. */
struct component
{
	const char *component, *name, *active, *bytes, *direction;
};
static const struct component components[] = {
	{ "audio", "speaker", "speaker_active", "speaker_bytes", "to_client" },
	{ "audio", "microphone", "mic_active", "mic_bytes", "from_client" },
	{ "camera", "front", "camera_front_active", "camera_front_bytes", "from_client" },
	{ "camera", "rear", "camera_rear_active", "camera_rear_bytes", "from_client" },
	{ "camera", "unknown", "camera_unknown_active", "camera_unknown_bytes", "from_client" },
	{ "drive", "redirected", "drive_mounted", "drive_read_bytes", "from_client" },
	{ "drive", "redirected", NULL, "drive_write_bytes", "to_client" },
};

static const char* audio(uint64_t format)
{
	switch (format)
	{
		case 0:
			return "idle";
		case 1:
			return "pcm";
		case 0xa106:
			return "aac";
		case 0x704f:
			return "opus";
		default:
			return "other";
	}
}
struct series
{
	const char *key, *value;
};
static void group(FILE* f, json_object* s, const char* metric, const char* type, const char* help,
                  const char* label_name, const struct series* rows)
{
	bool first = true;
	for (size_t i = 0; rows[i].key; i++)
	{
		if (!field(s, rows[i].key))
			continue;
		if (first)
			header(f, metric, type, help);
		first = false;
		fprintf(f, PREFIX "%s{%s=\"%s\"} %" PRIu64 "\n", metric, label_name, rows[i].value,
		        num(s, rows[i].key));
	}
}

/* The link objects share a schema. Only these fixed keys and labels reach Prometheus. */
static void predictive_links(FILE* f, json_object* s, bool active)
{
	static const struct field fields[] = {
		{ "bandwidth_kbps", "bandwidth_bytes_per_second", "Delivery rate estimate", 125 },
		{ "safe_kbps", "safe_bandwidth_bytes_per_second", "Delivery budget after headroom", 125 },
		{ "base_ms", "base_rtt_seconds", "Baseline round trip time", 0.001 },
		{ "delay", "rtt_seconds", "Filtered round trip time", 1e-9 },
		{ "queue_ms", "queue_delay_seconds", "Estimated queue delay", 0.001 },
		{ "forecast_ms", "forecast_delay_seconds", "Predicted queue delay", 0.001 },
		{ "trend", "delay_trend", "Round trip delay change in seconds per second", 1e-9 },
		{ "jitter", "jitter_seconds", "Smoothed delay residual magnitude", 1e-9 },
		{ "confidence", "confidence_ratio", "Delivery confidence discounted for sample age", 1e-6 },
		{ "horizon_ms", "horizon_seconds", "Delay prediction horizon", 0.001 },
		{ "residual", "filter_residual_seconds", "Delay measurement minus prediction", 1e-9 },
		{ "uncertainty", "filter_uncertainty_seconds", "Posterior delay standard deviation", 1e-9 },
		{ "variance", "filter_variance_seconds_squared", "Posterior delay variance", 1e-12 },
		{ "process", "filter_process_noise_seconds_squared", "Delay process noise per step",
		  1e-12 },
		{ "noise", "filter_measurement_noise_seconds_squared", "Delay measurement noise", 1e-12 },
		{ "rate_residual", "log_rate_residual", "Log delivery rate measurement minus prediction",
		  1e-6 },
		{ "rate_uncertainty", "log_rate_uncertainty", "Posterior log rate standard deviation",
		  1e-6 },
		{ "rate_variance", "log_rate_variance", "Posterior log rate variance", 1e-6 },
		{ "rate_process", "log_rate_process_noise", "Log rate process noise per step", 1e-6 },
		{ "rate_noise", "log_rate_measurement_noise", "Log rate measurement noise", 1e-6 },
	};
	json_object* links[] = { field(s, "predictive_tcp"), field(s, "predictive_udp") };
	const char* const transports[] = { "tcp", "udp" };
	for (size_t i = 0; active && i < LEN(fields); i++)
	{
		const struct field* g = &fields[i];
		bool first = true;
		for (size_t k = 0; k < LEN(links); k++)
		{
			if (!links[k] || !field(links[k], g->key))
				continue;
			char name[96];
			snprintf(name, sizeof(name), "predictive_%s", g->name);
			if (first)
				header(f, name, "gauge", g->help);
			first = false;
			fprintf(f, PREFIX "%s{transport=\"%s\"} %.12g\n", name, transports[k],
			        json_object_get_int64(field(links[k], g->key)) * g->scale);
		}
	}

	static const struct
	{
		const char *name, *help, *keys[2], *reason;
		double scale;
	} multi[] = {
		{ "predictive_filter_samples_total",
		  "Accepted filter updates",
		  { "samples", "rate_samples" },
		  NULL,
		  0 },
		{ "predictive_filter_rejected_total",
		  "Rejected isolated delay samples",
		  { "rejected" },
		  "outlier",
		  0 },
		{ "predictive_filter_resets_total",
		  "Delay or rate model resets",
		  { "resets" },
		  "path_change",
		  0 },
		{ "predictive_filter_gain",
		  "Weight of the latest observation",
		  { "gain", "rate_gain" },
		  NULL,
		  1e-6 },
		{ "predictive_filter_sample_age_seconds",
		  "Time since the latest observation",
		  { "age_ms", "rate_age_ms" },
		  NULL,
		  0.001 },
	};
	for (size_t i = 0; i < LEN(multi); i++)
	{
		const double scale = multi[i].scale;
		if (scale && !active)
			continue;
		bool first = true;
		for (size_t k = 0; k < LEN(links); k++)
		{
			for (size_t j = 0; j < LEN(multi[i].keys); j++)
			{
				const char* key = multi[i].keys[j];
				if (!key || !links[k] || !field(links[k], key))
					continue;
				if (first)
					header(f, multi[i].name, scale ? "gauge" : "counter", multi[i].help);
				first = false;
				const char* reason = multi[i].reason;
				fprintf(f, PREFIX "%s{transport=\"%s\",%s=\"%s\"} ", multi[i].name, transports[k],
				        reason ? "reason" : "filter",
				        reason ? reason : (j ? "bandwidth" : "delay"));
				const uint64_t value = num(links[k], key);
				if (scale)
					fprintf(f, "%.12g\n", value * scale);
				else
					fprintf(f, "%" PRIu64 "\n", value);
			}
		}
	}
}

static void time_group(FILE* f, json_object* s, const char* metric, const char* help,
                       const char* label_name, const struct series* rows)
{
	bool first = true;
	for (size_t i = 0; rows[i].key; i++)
	{
		if (!field(s, rows[i].key))
			continue;
		if (first)
			header(f, metric, "counter", help);
		first = false;
		fprintf(f, PREFIX "%s{%s=\"%s\"} %.6f\n", metric, label_name, rows[i].value,
		        num(s, rows[i].key) / 1e6);
	}
}

static void scheduler(FILE* f, json_object* s, bool active)
{
	time_group(f, s, "scheduler_pressure_seconds_total", "Time at each CPU pressure level", "state",
	           (struct series[]){ { "scheduler_healthy_us", "healthy" },
	                              { "scheduler_busy_us", "busy" },
	                              { "scheduler_contended_us", "contended" },
	                              { "scheduler_saturated_us", "saturated" },
	                              { 0 } });
	group(f, s, "scheduler_actions_total", "counter", "CPU pressure transitions by cause", "reason",
	      (struct series[]){ { "scheduler_runqueue_actions", "runqueue" },
	                         { "scheduler_quota_actions", "quota" },
	                         { "scheduler_stall_actions", "stall" },
	                         { "scheduler_recover_actions", "recover" },
	                         { 0 } });
	time_group(f, s, "scheduler_thread_cpu_seconds_total", "Sampled thread CPU time", "role",
	           (struct series[]){ { "scheduler_peer_cpu_us", "peer" },
	                              { "scheduler_audio_cpu_us", "audio" },
	                              { "scheduler_capture_cpu_us", "capture" },
	                              { 0 } });
	time_group(f, s, "scheduler_runnable_wait_seconds_total",
	           "Time runnable threads waited for CPU service", "role",
	           (struct series[]){ { "scheduler_peer_runnable_us", "peer" },
	                              { "scheduler_audio_runnable_us", "audio" },
	                              { "scheduler_capture_runnable_us", "capture" },
	                              { 0 } });
	group(f, s, "scheduler_dispatches_total", "counter", "Sampled thread dispatches", "role",
	      (struct series[]){ { "scheduler_peer_dispatches", "peer" },
	                         { "scheduler_audio_dispatches", "audio" },
	                         { "scheduler_capture_dispatches", "capture" },
	                         { 0 } });
	time_group(f, s, "scheduler_channel_lock_wait_seconds_total",
	           "Wall time waiting to acquire the channel lock", "role",
	           (struct series[]){ { "scheduler_peer_lock_us", "peer" },
	                              { "scheduler_audio_lock_us", "audio" },
	                              { 0 } });
	time_group(f, s, "scheduler_channel_drain_seconds_total",
	           "Wall time draining channels with the lock held", "role",
	           (struct series[]){ { "scheduler_peer_drain_us", "peer" },
	                              { "scheduler_audio_drain_us", "audio" },
	                              { 0 } });
	if (active && field(s, "scheduler_role_mask"))
	{
		static const char* const roles[] = { "peer", "audio", "capture" };
		const uint64_t mask = num(s, "scheduler_role_mask");
		header(f, "scheduler_schedstat_available", "gauge", "Readable schedstat by thread role");
		for (size_t i = 0; i < LEN(roles); i++)
			fprintf(f, PREFIX "scheduler_schedstat_available{role=\"%s\"} %u\n", roles[i],
			        (unsigned)((mask >> i) & 1u));
	}
}

static void predictive(FILE* f, json_object* s, bool active)
{
	predictive_links(f, s, active);
	static const struct series costs[] = {
		{ "filter_us", "filter" },           { "motion_us", "motion" },
		{ "analysis_us", "classification" }, { "resample_us", "resampling" },
		{ "refine_us", "refinement" },       { 0 }
	};
	time_group(f, s, "predictive_component_cpu_seconds_total", "Additional CPU time per stage",
	           "component", costs);
	group(f, s, "predictive_backoffs_total", "counter", "CPU or network pressure transitions",
	      "reason",
	      (struct series[]){
	          { "cpu_backoffs", "cpu" }, { "congestion_backoffs", "congestion" }, { 0 } });
	if (!active || !field(s, "predictive_mode"))
		return;
	header(f, "predictive_info", "gauge", "Configured and effective optimization levels");
	fprintf(f, PREFIX "predictive_info{configured=\"%s\",effective=\"%s\"} 1\n",
	        ENUM("predictive_mode", "off", "auto", "low", "medium", "high"),
	        ENUM("predictive_effective", "off", "low", "medium", "high"));
	header(f, "predictive_filter_info", "gauge", "Network estimator algorithm");
	fprintf(f, PREFIX "predictive_filter_info{algorithm=\"%s\"} 1\n",
	        ENUM("predictive_filter", "kalman", "ewma"));
	header(f, "predictive_activity", "gauge", "Current scheduler activity");
	fprintf(f, PREFIX "predictive_activity{activity=\"%s\"} 1\n",
	        ENUM("predictive_activity", "idle", "typing", "scroll", "stream", "video"));
	if (num(s, "video_scale"))
		gauge(f, "predictive_video_detail_ratio", "Linear video detail relative to native size",
		      1.0 / num(s, "video_scale"));
	group(f, s, "predictive_pending_tiles", "gauge", "Tiles awaiting cleanup", "component",
	      (struct series[]){ { "pending_text", "text" }, { "pending_image", "image" }, { 0 } });
	group(f, field(s, "devices"), "predictive_throttled", "gauge", "Active device throttling",
	      "component",
	      (struct series[]){ { "drive_limited", "drive" },
	                         { "camera_limited", "camera" },
	                         { "speaker_limited", "speaker" },
	                         { "mic_limited", "microphone" },
	                         { 0 } });
}

static void device_timings(FILE* f, json_object* d)
{
	for (size_t i = 0; i < LEN(device_histograms); i++)
	{
		const char* key = device_histograms[i].key;
		const char* name = device_histograms[i].name;
		char field_name[64];
		snprintf(field_name, sizeof(field_name), "%s_sum_ms", key);
		if (!field(d, field_name))
			continue;
		const uint64_t sum = num(d, field_name);
		uint64_t bins[LEN(bounds)] = { 0 };
		uint64_t count = 0;
		for (size_t j = 0; j < LEN(bounds); j++)
		{
			snprintf(field_name, sizeof(field_name), "%s_%zu", key, j);
			count += num(d, field_name);
			bins[j] = count;
		}
		histogram(f, name, device_histograms[i].help, bins, sum);
	}
}

static void speaker(FILE* f, json_object* d, bool active)
{
	/* Capture and queue lengths use 48 kHz source frames, even when the
	 * negotiated wire format resamples stereo audio to another rate. */
	static const struct field totals[] = {
		{ "speaker_drop_frames", "speaker_dropped_seconds_total",
		  "Source audio discarded by the server", 1.0 / 48000 },
		{ "speaker_hole_frames", "speaker_capture_hole_seconds_total",
		  "Missing audio in the capture stream", 1.0 / 48000 },
		{ "speaker_errors", "speaker_errors_total",
		  "Speaker queue, submission or channel drain errors", 1 },
		{ "speaker_protected_ms", "speaker_protected_seconds_total",
		  "Time spent protecting speaker audio", 0.001 },
		{ "speaker_recoveries", "speaker_recoveries_total", "Speaker recovery transitions", 1 },
		{ "speaker_throttle_ms", "speaker_video_throttle_seconds_total",
		  "Time video was throttled for speaker audio", 0.001 },
		{ "speaker_late", "speaker_late_total",
		  "Speaker submissions more than 10 ms beyond codec cadence", 1 },
		{ "speaker_changes", "speaker_bitrate_changes_total", "Successful speaker bitrate changes",
		  1 },
	};
	emit_fields(f, d, totals, LEN(totals), true);
	static const struct series tiers[] = { { "speaker_normal_ms", "normal" },
		                                   { "speaker_reduced_ms", "reduced" },
		                                   { "speaker_emergency_ms", "emergency" } };
	bool first = true;
	for (size_t i = 0; i < LEN(tiers); i++)
	{
		if (!field(d, tiers[i].key))
			continue;
		if (first)
			header(f, "speaker_quality_seconds_total", "counter",
			       "Active playback time by speaker quality tier");
		first = false;
		fprintf(f, PREFIX "speaker_quality_seconds_total{tier=\"%s\"} %.3f\n", tiers[i].value,
		        num(d, tiers[i].key) / 1000.0);
	}
	if (!active)
		return;
	static const struct field current[] = {
		{ "speaker_bps", "speaker_target_bytes_per_second",
		  "Selected speaker target in bytes per second", 0.125 },
		{ "speaker_queue_frames", "speaker_queue_seconds", "Duration of audio awaiting submission",
		  1.0 / 48000 },
		{ "speaker_confirmation_age_ms", "speaker_confirmation_age_seconds",
		  "Time since last confirmed block during playback, zero until the first reply", 0.001 },
		{ "speaker_protected", "speaker_protected", "Speaker protection currently active", 1 },
		{ "speaker_recovery", "speaker_recovery", "Speaker recovery currently active", 1 },
	};
	emit_fields(f, d, current, LEN(current), false);
}

static void devices(FILE* f, json_object* d, bool active)
{
	static const struct field pen[] = {
		{ "pen_contacts", "pen_contact_samples_total", "Injected pen samples in contact", 1 },
		{ "pen_strokes", "pen_strokes_total", "Pen contacts starting a stroke", 1 },
		{ "pen_pressures", "pen_pressure_samples_total", "Contact samples with reported pressure",
		  1 },
		{ "pen_changes", "pen_pressure_changes_total",
		  "Changes between successive reported contact pressures within a session", 1 },
		{ "pen_frames", "pen_priority_frames_total", "Submitted pen priority frames", 1 },
		{ "pen_tiles", "pen_priority_tiles_total", "Changed tiles selected along the pen path", 1 },
		{ "pen_bytes", "pen_priority_bytes_total", "Encoded payload bytes in pen priority frames",
		  1 },
	};
	emit_fields(f, d, pen, LEN(pen), true);
	device_timings(f, d);
	speaker(f, d, active);
	bool first = true;
	for (size_t i = 0; i < LEN(components); i++)
	{
		const struct component* c = &components[i];
		if (!field(d, c->bytes))
			continue;
		if (first)
			header(f, "component_bytes_total", "counter",
			       "Redirected payload bytes included in transport traffic");
		first = false;
		fprintf(f,
		        PREFIX
		        "component_bytes_total{component=\"%s\",name=\"%s\",direction=\"%s\"} %" PRIu64
		        "\n",
		        c->component, c->name, c->direction, num(d, c->bytes));
	}
	group(f, d, "camera_frames_total", "counter", "Incoming camera frames", "name",
	      (struct series[]){ { "camera_front_frames", "front" },
	                         { "camera_rear_frames", "rear" },
	                         { "camera_unknown_frames", "unknown" },
	                         { 0 } });
	group(f, d, "drive_operations_total", "counter", "Redirected drive operations", "operation",
	      (struct series[]){ { "drive_read_ops", "read" }, { "drive_write_ops", "write" }, { 0 } });
	group(f, d, "drive_errors_total", "counter", "Redirected drive I/O errors", "operation",
	      (struct series[]){
	          { "drive_read_errors", "read" }, { "drive_write_errors", "write" }, { 0 } });
	group(f, d, "clipboard_transfers_total", "counter", "Successful clipboard transfers",
	      "direction",
	      (struct series[]){ { "clipboard_to_client", "to_client" },
	                         { "clipboard_from_client", "from_client" },
	                         { 0 } });
	group(f, d, "input_events_total", "counter", "Input events by device type", "name",
	      (struct series[]){ { "input_keyboard", "keyboard" },
	                         { "input_pointer", "pointer" },
	                         { "input_touch", "touch" },
	                         { "input_pen", "pen" },
	                         { 0 } });
	if (!active)
		return;
	first = true;
	for (size_t i = 0; i < LEN(components); i++)
	{
		const struct component* c = &components[i];
		if (!c->active || !field(d, c->active))
			continue;
		if (first)
			header(f, "component_active", "gauge", "Active streams or mounts");
		first = false;
		fprintf(f, PREFIX "component_active{component=\"%s\",name=\"%s\"} %" PRIu64 "\n",
		        c->component, c->name, num(d, c->active));
	}
	if (field(d, "speaker_format") || field(d, "mic_format"))
	{
		header(f, "audio_info", "gauge", "Negotiated audio format");
		if (field(d, "speaker_format"))
			fprintf(f, PREFIX "audio_info{name=\"speaker\",format=\"%s\"} 1\n",
			        audio(num(d, "speaker_format")));
		if (field(d, "mic_format"))
			fprintf(f, PREFIX "audio_info{name=\"microphone\",format=\"%s\"} 1\n",
			        audio(num(d, "mic_format")));
	}
	group(f, d, "camera_hardware_streams", "gauge", "Hardware decoded camera streams", "name",
	      (struct series[]){ { "camera_front_hw", "front" },
	                         { "camera_rear_hw", "rear" },
	                         { "camera_unknown_hw", "unknown" },
	                         { 0 } });
	if (field(d, "drives"))
		gauge(f, "drives", "Announced client drives", num(d, "drives"));
	if (field(d, "drive_writable"))
		gauge(f, "drive_writable", "Read-write drive mount", num(d, "drive_writable"));
	if (field(d, "clipboard_available"))
		gauge(f, "clipboard_available", "Clipboard channel available",
		      num(d, "clipboard_available"));
}

void expose(FILE* f, const struct exporter* e, uint64_t now)
{
	json_object* s = e->sample;
	bool fresh = s && now - e->last < STALE_MS;
	bool active = fresh && num(s, "active");
	const char* state =
	    fresh ? (active ? "connected" : "idle") : (e->stopped ? "stopped" : "unhealthy");
	header(f, "build_info", "gauge", "Console RDP release");
	fprintf(f, PREFIX "build_info{version=\"%s\"} 1\n", CONSOLE_RDP_VERSION);
	header(f, "server_state_info", "gauge", "RDP server state");
	fprintf(f, PREFIX "server_state_info{state=\"%s\"} 1\n", state);
	gauge(f, "server_up", "Recent heartbeat from the RDP server", fresh);
	if (fresh || e->stopped)
		gauge(f, "sessions_active", "Authenticated sessions currently active", active);
	gauge(f, "exporter_uptime_seconds", "Exporter uptime", (now - e->started) / 1000.0);
	counter(f, "exporter_collection_errors_total", "Rejected local samples", e->errors);
	counter(f, "exporter_http_requests_total", "HTTP requests received", e->requests);
	gauge(f, "exporter_scrape_duration_seconds", "Time to generate the previous metrics response",
	      e->duration);
	if (s)
		gauge(f, "exporter_sample_age_seconds", "Age of last valid server sample",
		      (now - e->last) / 1000.0);
	if (!fresh)
		return;
	gauge(f, "server_uptime_seconds", "Shadow process uptime at last sample",
	      num(s, "uptime_ms") / 1000.0);
	if (field(s, "dynamic_listening"))
	{
		gauge(f, "dynamic_listening", "Dynamic listener is bound", num(s, "dynamic_listening"));
		gauge(f, "dynamic_session", "Current peer uses the dynamic listener",
		      num(s, "dynamic_session"));
		gauge(f, "dynamic_exact", "Exact client layout is applied", num(s, "dynamic_exact"));
		gauge(f, "dynamic_grace", "Layout retained for reconnect", num(s, "dynamic_grace"));
		gauge(f, "dynamic_requested_width_pixels", "Last requested width in pixels",
		      num(s, "dynamic_requested_width"));
		gauge(f, "dynamic_requested_height_pixels", "Last requested height in pixels",
		      num(s, "dynamic_requested_height"));
		gauge(f, "dynamic_resize_duration_seconds", "Last resize operation duration",
		      num(s, "dynamic_resize_ms") / 1000.0);
	}
	emit_fields(f, s, counters, LEN(counters), true);
	group(f, s, "transmitted_bytes_total", "counter",
	      "RDP stream or UDP datagram bytes transmitted", "transport",
	      (struct series[]){ { "tcp_sent", "tcp" }, { "udp_sent", "udp" }, { 0 } });
	group(f, s, "received_bytes_total", "counter", "RDP stream or UDP datagram bytes received",
	      "transport",
	      (struct series[]){ { "tcp_received", "tcp" }, { "udp_received", "udp" }, { 0 } });
	group(f, s, "udp_channel_bytes_total", "counter", "Channel payload bytes over UDP", "name",
	      (struct series[]){ { "udp_gfx", "graphics" },
	                         { "udp_camera", "camera" },
	                         { "udp_speaker", "speaker" },
	                         { "udp_mic", "microphone" },
	                         { 0 } });
	for (size_t i = 0; i < LEN(histograms); i++)
	{
		json_object* a = field(s, histograms[i].buckets);
		if (!a)
			continue;
		uint64_t bins[LEN(bounds)] = { 0 };
		for (size_t j = 0; j < LEN(bounds); j++)
			bins[j] = json_object_get_uint64(json_object_array_get_idx(a, j));
		histogram(f, histograms[i].name, histograms[i].help, bins, num(s, histograms[i].sum));
	}
	predictive(f, s, active);
	scheduler(f, s, active);
	if (active)
		session(f, s);
	devices(f, field(s, "devices"), active);
}
