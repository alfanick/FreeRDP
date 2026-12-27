// SPDX-License-Identifier: Apache-2.0
// The camera lives in the browser. Enumeration must never probe host devices.
#include <pthread.h>
#include <winpr/sysinfo.h>

#include "../camera.h"
#include "camera_web.h"

typedef struct
{
	ICamHal hal;
	CAM_MEDIA_FORMAT codec;
} BrowserCamera;

/* The drdynvc thread owns device lifetime. Polling from the RDP worker
 * avoids both blocking a channel callback on JS and starting another WASM
 * thread. StopStream takes the same lock before the channel can free dev. */
static struct
{
	pthread_mutex_t lock;
	UINT32 generation;
	CameraDevice* device;
	ICamHalSampleCapturedCallback captured;
} active = { .lock = PTHREAD_MUTEX_INITIALIZER };

UINT32 rdpecam_web_demand(void)
{
	pthread_mutex_lock(&active.lock);
	if (active.device)
	{
		CameraDeviceStream* stream = &active.device->streams[0];
		EnterCriticalSection(&stream->lock);
		if (!stream->samplesRequested &&
		    GetTickCount64() - stream->lastSampleRequestTime >= ECAM_CAPTURE_IDLE_TIMEOUT_MS)
		{
			/* A fresh SampleRequest restarts the HAL even without a new DVC. */
			stream->captureRunning = FALSE;
			active.device = NULL;
		}
		LeaveCriticalSection(&stream->lock);
	}
	const UINT32 id = active.device ? active.generation : 0;
	pthread_mutex_unlock(&active.lock);
	return id;
}

BOOL rdpecam_web_submit(UINT32 generation, const BYTE* sample, size_t size)
{
	BOOL accepted = FALSE;
	pthread_mutex_lock(&active.lock);
	if (active.device && generation == active.generation)
	{
		CameraDeviceStream* stream = &active.device->streams[0];
		EnterCriticalSection(&stream->lock);
		/* Only deliver against a real server credit. In particular, never
		 * enter the H.264 wait for a preceding unconsumed sample. */
		if (stream->samplesRequested > 0 && !stream->haveSample)
			accepted = active.captured(active.device, 0, sample, size) == CHANNEL_RC_OK;
		LeaveCriticalSection(&stream->lock);
	}
	pthread_mutex_unlock(&active.lock);
	return accepted;
}

static UINT enumerate(WINPR_ATTR_UNUSED ICamHal* hal, ICamHalEnumCallback callback,
                      CameraPlugin* ecam, GENERIC_CHANNEL_CALLBACK* channel)
{
	return callback(ecam, channel, "RDCamera_Device_web0", "Browser Camera") == CHANNEL_RC_OK ? 1
	                                                                                          : 0;
}

static BOOL activate(WINPR_ATTR_UNUSED ICamHal* hal, WINPR_ATTR_UNUSED const char* id,
                     CAM_ERROR_CODE* error)
{
	*error = CAM_ERROR_CODE_None;
	return TRUE;
}

static INT16 formats(ICamHal* hal, WINPR_ATTR_UNUSED const char* id, size_t index,
                     const CAM_MEDIA_FORMAT_INFO* supported, size_t count,
                     CAM_MEDIA_TYPE_DESCRIPTION* media, size_t* length)
{
	const CAM_MEDIA_FORMAT codec = ((BrowserCamera*)hal)->codec;
	if (index || !*length)
		return -1;
	for (size_t i = 0; i < count && i <= INT16_MAX; i++)
	{
		if (supported[i].inputFormat != codec || supported[i].outputFormat != codec)
			continue;
		*media = (CAM_MEDIA_TYPE_DESCRIPTION){ .Format = codec,
			                                   .Width = 1920,
			                                   .Height = 1080,
			                                   .FrameRateNumerator = 30,
			                                   .FrameRateDenominator = 1,
			                                   .PixelAspectRatioNumerator = 1,
			                                   .PixelAspectRatioDenominator = 1 };
		*length = 1;
		return (INT16)i;
	}
	return -1;
}

static CAM_ERROR_CODE start(ICamHal* hal, CameraDevice* dev, size_t index,
                            const CAM_MEDIA_TYPE_DESCRIPTION* media,
                            ICamHalSampleCapturedCallback captured)
{
	if (index || media->Format != ((BrowserCamera*)hal)->codec || !captured)
		return CAM_ERROR_CODE_InvalidMediaType;
	pthread_mutex_lock(&active.lock);
	if (!++active.generation)
		++active.generation;
	active.device = dev;
	active.captured = captured;
	pthread_mutex_unlock(&active.lock);
	return CAM_ERROR_CODE_None;
}

static CAM_ERROR_CODE stop(WINPR_ATTR_UNUSED ICamHal* hal, WINPR_ATTR_UNUSED const char* id,
                           WINPR_ATTR_UNUSED size_t index)
{
	pthread_mutex_lock(&active.lock);
	active.device = NULL;
	active.captured = NULL;
	pthread_mutex_unlock(&active.lock);
	return CAM_ERROR_CODE_None;
}

static CAM_ERROR_CODE release(ICamHal* hal)
{
	stop(hal, NULL, 0);
	free(hal);
	return CAM_ERROR_CODE_None;
}

FREERDP_ENTRY_POINT(UINT VCAPITYPE web_freerdp_rdpecam_client_subsystem_entry(
    PFREERDP_CAMERA_HAL_ENTRY_POINTS entry))
{
	BrowserCamera* browser = calloc(1, sizeof(*browser));
	if (!browser)
		return CHANNEL_RC_NO_MEMORY;
	browser->hal = (ICamHal){ .RequestDrivenCapture = TRUE,
		                      .Enumerate = enumerate,
		                      .Activate = activate,
		                      .Deactivate = activate,
		                      .GetMediaTypeDescriptions = formats,
		                      .StartStream = start,
		                      .StopStream = stop,
		                      .Free = release };
	const ADDIN_ARGV* args = entry->args;
	browser->codec = args && args->argc == 3 && strcmp(args->argv[2], "format:avc") == 0
	                     ? CAM_MEDIA_FORMAT_H264
	                     : CAM_MEDIA_FORMAT_MJPG;
	const UINT rc = entry->pRegisterCameraHal(entry->plugin, &browser->hal);
	if (rc != CHANNEL_RC_OK)
		free(browser);
	return rc;
}
