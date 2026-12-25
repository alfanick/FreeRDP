/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_DEVICE_METRICS_H
#define FREERDP_SHADOW_DEVICE_METRICS_H

#include <stddef.h>
#include <winpr/assert.h>
#include <winpr/interlocked.h>
#include <winpr/sysinfo.h>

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
	SHADOW_DEVICE_COUNTER_COUNT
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
	SHADOW_DEVICE_GAUGE_COUNT
} ShadowDeviceGauge;

typedef struct
{
	DECLSPEC_ALIGN(8) volatile LONG64 counters[SHADOW_DEVICE_COUNTER_COUNT];
	volatile LONG64 gauges[SHADOW_DEVICE_GAUGE_COUNT];
} ShadowDeviceMetrics;

static inline const char* shadow_device_counter_name(size_t index)
{
	static const char* const names[] = { "speaker_bytes",        "mic_bytes",
		                                 "camera_front_bytes",   "camera_rear_bytes",
		                                 "camera_unknown_bytes", "camera_front_frames",
		                                 "camera_rear_frames",   "camera_unknown_frames",
		                                 "drive_read_bytes",     "drive_write_bytes",
		                                 "drive_read_ops",       "drive_write_ops",
		                                 "drive_read_errors",    "drive_write_errors",
		                                 "clipboard_to_client",  "clipboard_from_client",
		                                 "input_keyboard",       "input_pointer",
		                                 "input_touch",          "input_pen" };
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
		                                 "mic_limited" };
	WINPR_STATIC_ASSERT(sizeof(names) / sizeof(names[0]) == SHADOW_DEVICE_GAUGE_COUNT);
	return names[index];
}

static inline BOOL shadow_device_counter_supported(size_t index)
{
#ifndef WITH_SHADOW_PULSE
	if (index == SD_SPEAKER_BYTES)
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
	if (index == SD_INPUT_TOUCH || index == SD_INPUT_PEN)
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
	if (index == SD_SPEAKER_LIMITED)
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
