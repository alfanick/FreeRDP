/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_DEVICE_METRICS_H
#define FREERDP_SHADOW_DEVICE_METRICS_H

#include <stddef.h>
#include <winpr/assert.h>
#include <winpr/interlocked.h>
#include <winpr/sysinfo.h>

/* Fourteen disjoint timing bins plus the sum in milliseconds. */
#define SHADOW_DEVICE_HIST_SIZE 15

/* Keep the private layout identical in Shadow and the subsystem libraries.
 * Feature defines are local to the Shadow build. They determine which fields
 * the publisher emits, never the size of the encoder. */
typedef enum
{
	SD_SPEAKER_BYTES,
	SD_MIC_BYTES,
	SD_CAMERA_FRONT_BYTES,
	SD_CAMERA_REAR_BYTES,
	SD_CAMERA_UNKNOWN_BYTES,
	SD_CAMERA_FRONT_FRAMES,
	SD_CAMERA_REAR_FRAMES,
	SD_CAMERA_UNKNOWN_FRAMES,
	SD_DRIVE_READ_BYTES,
	SD_DRIVE_WRITE_BYTES,
	SD_DRIVE_READ_OPS,
	SD_DRIVE_WRITE_OPS,
	SD_DRIVE_READ_ERRORS,
	SD_DRIVE_WRITE_ERRORS,
	SD_CLIPBOARD_TO_CLIENT,
	SD_CLIPBOARD_FROM_CLIENT,
	SD_INPUT_KEYBOARD,
	SD_INPUT_POINTER,
	SD_INPUT_TOUCH,
	SD_INPUT_PEN,
	SD_SPEAKER_DROP_FRAMES,
	SD_SPEAKER_HOLE_FRAMES,
	SD_SPEAKER_ERRORS,
	SD_SPEAKER_PROTECTED_MS,
	SD_SPEAKER_RECOVERIES,
	SD_SPEAKER_THROTTLE_MS,
	SD_SPEAKER_LATE,
	SD_SPEAKER_CHANGES,
	SD_SPEAKER_NORMAL_MS,
	SD_SPEAKER_REDUCED_MS,
	SD_SPEAKER_EMERGENCY_MS,
	SD_SPEAKER_WAIT,
	SD_SPEAKER_GAP = SD_SPEAKER_WAIT + SHADOW_DEVICE_HIST_SIZE,
	SD_SPEAKER_CONFIRM = SD_SPEAKER_GAP + SHADOW_DEVICE_HIST_SIZE,
	SD_PEN_CONTACTS = SD_SPEAKER_CONFIRM + SHADOW_DEVICE_HIST_SIZE,
	SD_PEN_STROKES,
	SD_PEN_PRESSURES,
	SD_PEN_CHANGES,
	SD_PEN_FRAMES,
	SD_PEN_TILES,
	SD_PEN_BYTES,
	SD_PEN_CAPTURE,
	SD_PEN_FRAME = SD_PEN_CAPTURE + SHADOW_DEVICE_HIST_SIZE,
	SD_PEN_ACK = SD_PEN_FRAME + SHADOW_DEVICE_HIST_SIZE,
	SHADOW_DEVICE_COUNTER_COUNT = SD_PEN_ACK + SHADOW_DEVICE_HIST_SIZE
} ShadowDeviceCounter;

typedef enum
{
	SD_SPEAKER_FORMAT,
	SD_SPEAKER_ACTIVE,
	SD_MIC_FORMAT,
	SD_MIC_ACTIVE,
	SD_CAMERA_FRONT_ACTIVE,
	SD_CAMERA_REAR_ACTIVE,
	SD_CAMERA_UNKNOWN_ACTIVE,
	SD_CAMERA_FRONT_HW,
	SD_CAMERA_REAR_HW,
	SD_CAMERA_UNKNOWN_HW,
	SD_DRIVES,
	SD_DRIVE_WRITABLE,
	SD_DRIVE_MOUNTED,
	SD_CLIPBOARD_AVAILABLE,
	SD_PRESSURE, /* Peer policy, 0 = unrestricted, 1 = moderate, 2 = heavy. */
	SD_DRIVE_LIMITED,
	SD_CAMERA_LIMITED,
	SD_SPEAKER_LIMITED,
	SD_MIC_LIMITED,
	SD_SPEAKER_BPS,
	SD_SPEAKER_QUEUE_FRAMES,
	SD_SPEAKER_PROTECTED,
	SD_SPEAKER_CONFIRM_AGE,
	SD_SPEAKER_RECOVERY,
	/* Private cross-thread signals, never transmitted. */
	SD_SPEAKER_PRESSURE,
	SD_SPEAKER_GAP_MS,
	SD_SPEAKER_GAP_AT,
	SD_SPEAKER_CONFIRM_MS,
	SD_SPEAKER_CONFIRM_AT,
	SD_SPEAKER_SILENCE,
	SD_SPEAKER_RESUME_AT,
	SD_SPEAKER_PREROLL,
	SD_COMPUTE_PRESSURE,
	SD_PEN_LAST,
	SHADOW_DEVICE_GAUGE_COUNT
} ShadowDeviceGauge;

typedef struct
{
	DECLSPEC_ALIGN(8) volatile LONG64 counters[SHADOW_DEVICE_COUNTER_COUNT];
	volatile LONG64 gauges[SHADOW_DEVICE_GAUGE_COUNT];
} ShadowDeviceMetrics;

static inline const char* shadow_device_counter_name(size_t index)
{
	/* Keep v1 device samples scalar so older exporters can ignore new counters. */
#define DEVICE_BINS(name)                                                                   \
	name "_0", name "_1", name "_2", name "_3", name "_4", name "_5", name "_6", name "_7", \
	    name "_8", name "_9", name "_10", name "_11", name "_12", name "_13", name "_sum_ms"
	static const char* const names[] = { "speaker_bytes",
		                                 "mic_bytes",
		                                 "camera_front_bytes",
		                                 "camera_rear_bytes",
		                                 "camera_unknown_bytes",
		                                 "camera_front_frames",
		                                 "camera_rear_frames",
		                                 "camera_unknown_frames",
		                                 "drive_read_bytes",
		                                 "drive_write_bytes",
		                                 "drive_read_ops",
		                                 "drive_write_ops",
		                                 "drive_read_errors",
		                                 "drive_write_errors",
		                                 "clipboard_to_client",
		                                 "clipboard_from_client",
		                                 "input_keyboard",
		                                 "input_pointer",
		                                 "input_touch",
		                                 "input_pen",
		                                 "speaker_drop_frames",
		                                 "speaker_hole_frames",
		                                 "speaker_errors",
		                                 "speaker_protected_ms",
		                                 "speaker_recoveries",
		                                 "speaker_throttle_ms",
		                                 "speaker_late",
		                                 "speaker_changes",
		                                 "speaker_normal_ms",
		                                 "speaker_reduced_ms",
		                                 "speaker_emergency_ms",
		                                 DEVICE_BINS("speaker_wait"),
		                                 DEVICE_BINS("speaker_gap"),
		                                 DEVICE_BINS("speaker_confirm"),
		                                 "pen_contacts",
		                                 "pen_strokes",
		                                 "pen_pressures",
		                                 "pen_changes",
		                                 "pen_frames",
		                                 "pen_tiles",
		                                 "pen_bytes",
		                                 DEVICE_BINS("pen_capture"),
		                                 DEVICE_BINS("pen_frame"),
		                                 DEVICE_BINS("pen_ack") };
#undef DEVICE_BINS
	WINPR_STATIC_ASSERT(sizeof(names) / sizeof(names[0]) == SHADOW_DEVICE_COUNTER_COUNT);
	return names[index];
}

static inline const char* shadow_device_gauge_name(size_t index)
{
	static const char* const names[] = { "speaker_format",
		                                 "speaker_active",
		                                 "mic_format",
		                                 "mic_active",
		                                 "camera_front_active",
		                                 "camera_rear_active",
		                                 "camera_unknown_active",
		                                 "camera_front_hw",
		                                 "camera_rear_hw",
		                                 "camera_unknown_hw",
		                                 "drives",
		                                 "drive_writable",
		                                 "drive_mounted",
		                                 "clipboard_available",
		                                 "pressure",
		                                 "drive_limited",
		                                 "camera_limited",
		                                 "speaker_limited",
		                                 "mic_limited",
		                                 "speaker_bps",
		                                 "speaker_queue_frames",
		                                 "speaker_protected",
		                                 "speaker_confirmation_age_ms",
		                                 "speaker_recovery" };
	WINPR_STATIC_ASSERT(sizeof(names) / sizeof(names[0]) == SD_SPEAKER_PRESSURE);
	return index < SD_SPEAKER_PRESSURE ? names[index] : NULL;
}

static inline BOOL shadow_device_counter_supported(size_t index)
{
#ifndef WITH_SHADOW_PULSE
	if (index == SD_SPEAKER_BYTES ||
	    (index >= SD_SPEAKER_DROP_FRAMES && index < SD_SPEAKER_CONFIRM + SHADOW_DEVICE_HIST_SIZE))
		return FALSE;
#endif
#ifndef WITH_SHADOW_MICROPHONE
	if (index == SD_MIC_BYTES)
		return FALSE;
#endif
#ifndef WITH_SHADOW_CAMERA
	if (index >= SD_CAMERA_FRONT_BYTES && index <= SD_CAMERA_UNKNOWN_FRAMES)
		return FALSE;
#endif
#ifndef WITH_SHADOW_X11_DRIVES
	if (index >= SD_DRIVE_READ_BYTES && index <= SD_DRIVE_WRITE_ERRORS)
		return FALSE;
#endif
#if !defined(WITH_SHADOW_X11_CLIPBOARD) && !defined(WITH_SHADOW_PORTAL_CLIPBOARD)
	if (index == SD_CLIPBOARD_TO_CLIENT || index == SD_CLIPBOARD_FROM_CLIENT)
		return FALSE;
#endif
#ifndef WITH_SHADOW_TOUCH
	if (index == SD_INPUT_TOUCH || index == SD_INPUT_PEN || index >= SD_PEN_CONTACTS)
		return FALSE;
#endif
	return index < SHADOW_DEVICE_COUNTER_COUNT;
}

static inline BOOL shadow_device_gauge_supported(size_t index)
{
	if (index <= SD_SPEAKER_ACTIVE)
		return shadow_device_counter_supported(SD_SPEAKER_BYTES);
	if (index <= SD_MIC_ACTIVE)
		return shadow_device_counter_supported(SD_MIC_BYTES);
	if (index <= SD_CAMERA_UNKNOWN_HW)
		return shadow_device_counter_supported(SD_CAMERA_FRONT_BYTES);
	if (index <= SD_DRIVE_MOUNTED)
		return shadow_device_counter_supported(SD_DRIVE_READ_BYTES);
	if (index == SD_DRIVE_LIMITED)
		return shadow_device_counter_supported(SD_DRIVE_READ_BYTES);
	if (index == SD_CAMERA_LIMITED)
		return shadow_device_counter_supported(SD_CAMERA_FRONT_BYTES);
	if (index == SD_SPEAKER_LIMITED || (index >= SD_SPEAKER_BPS && index <= SD_SPEAKER_RECOVERY))
		return shadow_device_counter_supported(SD_SPEAKER_BYTES);
	if (index == SD_MIC_LIMITED)
		return shadow_device_counter_supported(SD_MIC_BYTES);
	return index == SD_CLIPBOARD_AVAILABLE &&
	       shadow_device_counter_supported(SD_CLIPBOARD_TO_CLIENT);
}

static inline UINT64 shadow_device_counter(ShadowDeviceMetrics* devices, size_t index)
{
	return (UINT64)InterlockedCompareExchange64(&devices->counters[index], 0, 0);
}

static inline void shadow_device_adjust(volatile LONG64* value, LONG64 delta)
{
	LONG64 prior = 0;
	do
	{
		prior = InterlockedCompareExchange64(value, 0, 0);
	} while (InterlockedCompareExchange64(value, (LONG64)((UINT64)prior + (UINT64)delta), prior) !=
	         prior);
}

static inline void shadow_device_add(ShadowDeviceMetrics* devices, size_t index, UINT64 count)
{
	shadow_device_adjust(&devices->counters[index], (LONG64)count);
}

/* The sound and peer threads record independent observations. The exporter
 * accumulates bins in order, so a concurrent snapshot cannot invert buckets.
 * Keep the boundaries aligned with shadow_latency_observe(). */
static inline void shadow_device_observe(ShadowDeviceMetrics* devices, ShadowDeviceCounter series,
                                         UINT64 elapsed)
{
	static const UINT32 bounds[] = { 1, 2, 5, 10, 16, 25, 33, 50, 100, 200, 500, 1000, 2500 };
	WINPR_ASSERT(series == SD_SPEAKER_WAIT || series == SD_SPEAKER_GAP ||
	             series == SD_SPEAKER_CONFIRM || series == SD_PEN_CAPTURE ||
	             series == SD_PEN_FRAME || series == SD_PEN_ACK);
	const size_t count = sizeof(bounds) / sizeof(bounds[0]);
	WINPR_STATIC_ASSERT(sizeof(bounds) / sizeof(bounds[0]) + 2 == SHADOW_DEVICE_HIST_SIZE);
	size_t i = 0;
	while (i < count && elapsed > bounds[i])
		i++;
	shadow_device_add(devices, (size_t)series + i, 1);
	shadow_device_add(devices, (size_t)series + count + 1, elapsed);
}

static inline void shadow_device_set(ShadowDeviceMetrics* devices, size_t index, UINT64 value)
{
	volatile LONG64* target = &devices->gauges[index];
	LONG64 prior = 0;
	do
	{
		prior = InterlockedCompareExchange64(target, 0, 0);
	} while (InterlockedCompareExchange64(target, (LONG64)value, prior) != prior);
}

static inline UINT64 shadow_device_gauge(ShadowDeviceMetrics* devices, size_t index)
{
	const LONG64 value = InterlockedCompareExchange64(&devices->gauges[index], 0, 0);
	/* A negotiated audio format alone is not evidence of data flow. */
	if (index == SD_SPEAKER_ACTIVE || index == SD_MIC_ACTIVE || index == SD_DRIVE_LIMITED ||
	    index == SD_CAMERA_LIMITED)
		return value && (GetTickCount64() - (UINT64)value < 2000);
	return (value > 0) ? (UINT64)value : 0;
}

#endif
