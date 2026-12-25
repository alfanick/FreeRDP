/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 shadow camera redirection via MS-RDPECAM, PipeWire and v4l2loopback
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>

#ifdef WITH_SHADOW_CAMERA

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <freerdp/log.h>
#include <freerdp/server/rdpecam.h>
#include <freerdp/server/rdpecam-enumerator.h>

#include "x11_camera.h"
#include "../shadow_encoder.h"
#include "../shadow_media.h"
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
#include "x11_pipewire_camera.h"
#endif

#define TAG SERVER_TAG("shadow.x11.camera")
#define MAX_CAMERAS 4
#define CAMERA_FRONT_GRACE_MS 650U
#define CAMERA_CHANNEL_FAILED -1
#define CAMERA_CHANNEL_READY -2
#define MAX_SAMPLE_SIZE (8U * 1024U * 1024U)
#define MAX_DROPPED_SAMPLES 60U
#define CAMERA_FRAME_TIMEOUT_MS 3000U
#define CAMERA_CONTROL_TIMEOUT_MS 15000U
#define MAX_CAMERA_RESTARTS 3U

enum camera_state
{
	ENUMERATING,
	OPENING,
	DORMANT,
	ACTIVATING,
	GET_STREAMS,
	GET_FORMATS,
	AVAILABLE,
	STARTING,
	STREAMING,
	STOPPING,
	DEACTIVATING
};

typedef struct
{
	HANDLE changed;
	HANDLE event;
	LONG* channel;
	CameraDeviceServerContext* device;
	enum camera_state state;
	enum camera_state timedState;
	UINT64 since;
	UINT64 retryAt;
	UINT64 requestedAt;
	UINT64 publishAt;
	BOOL removed;
	BOOL fullHD;
	/* Offsets into each of the camera groups in ShadowDeviceMetrics. */
	enum
	{
		LENS_FRONT,
		LENS_REAR,
		LENS_UNKNOWN
	} facing;
	char node[48];
	char description[48];
	BYTE stream;
	int outputWidth;
	int outputHeight;
	unsigned drops;
	unsigned restarts;
	UINT64 lastFrame;
	int sourceWidth;
	int sourceHeight;
	int fd;
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	x11PipewireCamera* pipewire;
#endif
	CAM_MEDIA_TYPE_DESCRIPTION media;
	AVCodecContext* decoder;
	AVFrame* download;
	ShadowPerformance* perf;
	BOOL hwActive;
	struct SwsContext* scaler;
	AVFrame* frame;
	BYTE* pixels;
	size_t size;
} ShadowCameraDevice;

/* The peer callback touches only the fixed channel IDs and shared wakeup.
 * All device storage and protocol transitions belong to the worker. */
struct x11_shadow_camera
{
	HANDLE vcm;
	ShadowPerformance* perf;
	HANDLE stop;
	HANDLE changed;
	HANDLE thread;
	CamDevEnumServerContext* enumerator;
	BYTE version;
	unsigned devices;
	BOOL all;
	BOOL fullHD;
	int fd;
	LONG channels[MAX_CAMERAS];
	ShadowCameraDevice cameras[MAX_CAMERAS];
};

/* An operator must explicitly select an output node owned by v4l2loopback. */
static int camera_open(const char* path)
{
	if (strncmp(path, "/dev/video", 10) || !path[10] ||
	    strspn(path + 10, "0123456789") != strlen(path + 10))
		return -1;
	const int fd = open(path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -1;
	struct v4l2_capability caps = { 0 };
	if (ioctl(fd, VIDIOC_QUERYCAP, &caps) < 0 ||
	    (strncmp((const char*)caps.driver, "v4l2 loopback", sizeof(caps.driver)) &&
	     strncmp((const char*)caps.driver, "v4l2loopback", sizeof(caps.driver))) ||
	    !(caps.capabilities & V4L2_CAP_VIDEO_OUTPUT))
	{
		close(fd);
		return -1;
	}
	return fd;
}

static BOOL camera_setup_output(ShadowCameraDevice* camera)
{
	const CAM_MEDIA_TYPE_DESCRIPTION* m = &camera->media;
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	if (camera->fd < 0)
	{
		if (!camera->pipewire)
			camera->pipewire = x11_pipewire_camera_new(
			    (uint32_t)camera->outputWidth, (uint32_t)camera->outputHeight,
			    m->FrameRateNumerator ? m->FrameRateNumerator : 30,
			    m->FrameRateDenominator ? m->FrameRateDenominator : 1, camera->changed,
			    camera->node, camera->description, camera->facing == LENS_FRONT);
		return camera->pipewire != nullptr;
	}
#endif
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	struct v4l2_pix_format* pix = &fmt.fmt.pix;
	pix->width = m->Width;
	pix->height = m->Height;
	pix->pixelformat = V4L2_PIX_FMT_YUYV;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = m->Width * 2;
	pix->sizeimage = m->Height * pix->bytesperline;
	if (ioctl(camera->fd, VIDIOC_S_FMT, &fmt) < 0 || pix->width != m->Width ||
	    pix->height != m->Height || pix->pixelformat != V4L2_PIX_FMT_YUYV ||
	    pix->bytesperline != m->Width * 2 || pix->sizeimage != m->Width * m->Height * 2)
		return FALSE;
	return TRUE;
}

static enum AVPixelFormat camera_format(AVCodecContext* ctx, const enum AVPixelFormat* formats)
{
	for (const enum AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; f++)
		if (*f == AV_PIX_FMT_VAAPI && ctx->hw_device_ctx)
			return *f;
	for (const enum AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; f++)
		if (sws_isSupportedInput(*f))
			return *f;
	return AV_PIX_FMT_NONE;
}

static void camera_streaming(ShadowCameraDevice* camera, BOOL active)
{
	shadow_device_adjust(&camera->perf->devices.gauges[SD_CAMERA_FRONT_ACTIVE + camera->facing],
	                     active ? 1 : -1);
}

static void camera_hardware(ShadowCameraDevice* camera, BOOL active)
{
	if (camera->hwActive == active)
		return;
	camera->hwActive = active;
	shadow_device_adjust(&camera->perf->devices.gauges[SD_CAMERA_FRONT_HW + camera->facing],
	                     active ? 1 : -1);
	if (active)
		WLog_INFO(TAG, "Using VAAPI for camera decoding");
}

static BOOL camera_decoder(ShadowCameraDevice* camera, BOOL hardware)
{
	const AVCodec* codec = avcodec_find_decoder(
	    camera->media.Format == CAM_MEDIA_FORMAT_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_MJPEG);
	AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
	if (!ctx)
		return FALSE;
	ctx->max_pixels = 1920 * 1088;
	ctx->thread_count = 1;
	if (hardware)
	{
		const char* device = getenv("FREERDP_VAAPI_DEVICE");
		if (!device || !*device)
			device = "/dev/dri/renderD128";
		if (av_hwdevice_ctx_create(&ctx->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, device, nullptr,
		                           0) < 0)
			goto fail;
		ctx->get_format = camera_format;
	}
	if (avcodec_open2(ctx, codec, nullptr) < 0)
		goto fail;
	avcodec_free_context(&camera->decoder);
	camera->decoder = ctx;
	return TRUE;
fail:
	avcodec_free_context(&ctx);
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL camera_prepare(ShadowCameraDevice* camera)
{
	const CAM_MEDIA_TYPE_DESCRIPTION* m = &camera->media;
	/* Keep the advertised source dimensions intact for RDPECAM and raw
	 * layouts. Some mobile clients negotiate 720p but send 1080p H.264. */
	if (!camera->outputWidth)
	{
		camera->outputWidth = camera->fullHD ? 1920 : (int)m->Width;
		camera->outputHeight = camera->fullHD ? 1080 : (int)m->Height;
	}
	if (!camera_setup_output(camera))
		return FALSE;
	camera->size = (size_t)camera->outputWidth * (size_t)camera->outputHeight * 2;
	camera->pixels = av_mallocz(camera->size + AV_INPUT_BUFFER_PADDING_SIZE);
	camera->frame = av_frame_alloc();
	if (!camera->pixels || !camera->frame)
		return FALSE;
	if (m->Format != CAM_MEDIA_FORMAT_H264 && m->Format != CAM_MEDIA_FORMAT_MJPG)
		return TRUE;

#ifdef WITH_FFMPEG_HWACCEL
	const char* hw = getenv("FREERDP_SHADOW_HWACCEL");
	if (hw && (!strcmp(hw, "auto") || !strcmp(hw, "1")))
	{
		camera->download = av_frame_alloc();
		if (camera->download && camera_decoder(camera, TRUE))
			return TRUE;
	}
#endif
	return camera_decoder(camera, FALSE);
}

static BOOL camera_dimensions(int width, int height)
{
	return width >= 16 && height >= 16 && width <= 1920 && height <= 1920 &&
	       width * height <= 1920 * 1088;
}

static BOOL camera_output(ShadowCameraDevice* camera)
{
	const AVFrame* frame = camera->frame;
	if (!camera_dimensions(frame->width, frame->height) || !sws_isSupportedInput(frame->format) ||
	    !frame->data[0])
	{
		WLog_WARN(TAG, "Unsupported decoded frame %dx%d, pixel format %d", frame->width,
		          frame->height, frame->format);
		return FALSE;
	}
	const int width = camera->outputWidth;
	const int height = camera->outputHeight;
	int w = width;
	int h = height;
	const int stride = width * 2;
	BYTE* dst[4] = { camera->pixels };
	/* A mobile encoder can switch orientation or resolution during capture. Keep the
	 * negotiated output size stable and center the image without stretching it. */
	if (width * frame->height != height * frame->width)
	{
		if (width * frame->height > height * frame->width)
			w = (height * frame->width / frame->height) & ~1;
		else
			h = width * frame->height / frame->width;
		const ptrdiff_t strides[4] = { stride };
		if (w < 2 || h < 1 ||
		    av_image_fill_black(dst, strides, AV_PIX_FMT_YUYV422, AVCOL_RANGE_MPEG, width, height) <
		        0)
			return FALSE;
		dst[0] += ((height - h) / 2) * stride + ((width - w) / 4) * 4;
	}
	if (camera->sourceWidth != frame->width || camera->sourceHeight != frame->height)
	{
		WLog_INFO(TAG, "Camera frame %dx%d, output %dx%d", frame->width, frame->height, width,
		          height);
		camera->sourceWidth = frame->width;
		camera->sourceHeight = frame->height;
	}
	camera->scaler =
	    sws_getCachedContext(camera->scaler, frame->width, frame->height, frame->format, w, h,
	                         AV_PIX_FMT_YUYV422, SWS_BILINEAR, nullptr, nullptr, nullptr);
	if (!camera->scaler)
		return FALSE;
	const BOOL flip = camera->media.Flags & CAM_MEDIA_TYPE_DESCRIPTION_FLAG_BottomUpImage;
	if (flip)
		dst[0] += (h - 1) * stride;
	const int lines[4] = { flip ? -stride : stride };
	if (sws_scale(camera->scaler, (const uint8_t* const*)frame->data, frame->linesize, 0,
	              frame->height, dst, lines) != h)
		return FALSE;
	shadow_device_add(&camera->perf->devices, SD_CAMERA_FRONT_FRAMES + camera->facing, 1);
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	if (camera->pipewire)
	{
		if (!x11_pipewire_camera_write(camera->pipewire, camera->pixels, camera->size))
			return FALSE;
		camera->lastFrame = GetTickCount64();
		camera->restarts = 0;
		return TRUE;
	}
#endif
	const ssize_t n = write(camera->fd, camera->pixels, camera->size);
	return (n == (ssize_t)camera->size) || (n < 0 && (errno == EAGAIN || errno == EINTR));
}

static UINT camera_decode(ShadowCameraDevice* camera, const CAM_SAMPLE_RESPONSE* sample)
{
	if (!sample->SampleSize)
		return ERROR_RETRY;
	if (!sample->Sample || sample->SampleSize > MAX_SAMPLE_SIZE)
		return ERROR_INVALID_DATA;
	shadow_device_add(&camera->perf->devices, SD_CAMERA_FRONT_BYTES + camera->facing,
	                  sample->SampleSize);
	/* FFmpeg needs padded storage independent of the DVC receive buffer. */
	AVPacket* packet = av_packet_alloc();
	if (!packet)
		return ERROR_NOT_ENOUGH_MEMORY;
	UINT status = ERROR_NOT_ENOUGH_MEMORY;
	if (av_new_packet(packet, (int)sample->SampleSize) < 0)
		goto out;
	memcpy(packet->data, sample->Sample, sample->SampleSize);
	if (camera->decoder)
	{
		int rc;
	retry:
		rc = avcodec_send_packet(camera->decoder, packet);
		if (rc >= 0)
		{
			while ((rc = avcodec_receive_frame(camera->decoder, camera->frame)) == 0)
			{
				const BOOL vaapi = camera->frame->format == AV_PIX_FMT_VAAPI;
				if (vaapi)
				{
					av_frame_unref(camera->download);
					rc = av_hwframe_transfer_data(camera->download, camera->frame, 0);
					if (rc < 0 || !sws_isSupportedInput(camera->download->format))
					{
						rc = AVERROR(EIO);
						av_frame_unref(camera->frame);
						break;
					}
					av_frame_unref(camera->frame);
					av_frame_move_ref(camera->frame, camera->download);
				}
				camera_hardware(camera, vaapi);
				const BOOL written = camera_output(camera);
				av_frame_unref(camera->frame);
				if (!written)
				{
					status = ERROR_WRITE_FAULT;
					goto out;
				}
			}
			if (rc == AVERROR(EAGAIN))
			{
				status = CHANNEL_RC_OK;
				goto out;
			}
		}
		if (camera->decoder->hw_device_ctx && camera_decoder(camera, FALSE))
		{
			WLog_WARN(TAG, "Camera hardware decoder unavailable, retrying in software");
			camera_hardware(camera, FALSE);
			if (camera->media.Format == CAM_MEDIA_FORMAT_H264)
			{
				/* A new decoder needs the client's parameter sets and IDR. */
				camera_streaming(camera, FALSE);
				camera->state = STOPPING;
				status = camera->device->StopStreamsRequest(camera->device, nullptr);
				goto out;
			}
			goto retry;
		}
		if (!camera->drops)
			WLog_WARN(TAG, "Camera decoder failed (%d)", rc);
		status = rc == AVERROR_INVALIDDATA ? ERROR_RETRY : ERROR_INVALID_DATA;
	}
	else
	{
		AVFrame* frame = camera->frame;
		frame->width = (int)camera->media.Width;
		frame->height = (int)camera->media.Height;
		status = ERROR_INVALID_DATA;
		switch (camera->media.Format)
		{
			case CAM_MEDIA_FORMAT_YUY2:
				frame->format = AV_PIX_FMT_YUYV422;
				break;
			case CAM_MEDIA_FORMAT_I420:
				frame->format = AV_PIX_FMT_YUV420P;
				break;
			case CAM_MEDIA_FORMAT_NV12:
				frame->format = AV_PIX_FMT_NV12;
				break;
			default:
				goto out;
		}
		/* Raw camera buffers may include aligned row strides. Only accept an
		 * exact size match for a complete, known plane layout. */
		status = ERROR_RETRY;
		for (int align = 1; align <= 256; align *= 2)
		{
			if (av_image_get_buffer_size(frame->format, frame->width, frame->height, align) !=
			    packet->size)
				continue;
			if (av_image_fill_arrays(frame->data, frame->linesize, packet->data, frame->format,
			                         frame->width, frame->height, align) == packet->size)
				status = camera_output(camera) ? CHANNEL_RC_OK : ERROR_WRITE_FAULT;
			break;
		}
		av_frame_unref(frame);
	}
out:
	av_packet_free(&packet);
	return status;
}

static UINT camera_request(ShadowCameraDevice* camera)
{
	const CAM_SAMPLE_REQUEST request = { .StreamIndex = camera->stream };
	camera->requestedAt = GetTickCount64();
	return camera->device->SampleRequest(camera->device, &request);
}

static UINT camera_sample(CameraDeviceServerContext* ctx, const CAM_SAMPLE_RESPONSE* response)
{
	ShadowCameraDevice* camera = ctx->userdata;
	/* An outstanding request can complete while StopStreams is in flight. */
	if (camera->state == STOPPING)
		return CHANNEL_RC_OK;
	if (camera->state != STREAMING || response->StreamIndex != camera->stream)
	{
		WLog_WARN(TAG, "Unexpected camera sample in state %u, stream %u (expected %u)",
		          (unsigned)camera->state, response->StreamIndex, camera->stream);
		return ERROR_INVALID_DATA;
	}
	const UINT rc = camera_decode(camera, response);
	if (camera->state == STOPPING)
		return rc;
	if (rc == ERROR_RETRY)
	{
		/* Skip empty startup samples or damaged frames until the next keyframe.
		 * Bound both the retry count and request rate for an unresponsive client. */
		if (++camera->drops == 1)
			WLog_WARN(TAG, "Skipping unavailable camera sample (%" PRIuz " bytes)",
			          response->SampleSize);
		if (camera->drops >= MAX_DROPPED_SAMPLES)
		{
			WLog_WARN(TAG, "Too many consecutive invalid camera samples");
			return ERROR_INVALID_DATA;
		}
		camera->retryAt = GetTickCount64() + 33;
		return CHANNEL_RC_OK;
	}
	else if (rc != CHANNEL_RC_OK)
	{
		WLog_WARN(TAG, "Camera %s failed (%" PRIuz " bytes, code %u)",
		          rc == ERROR_WRITE_FAULT ? "output" : "input", response->SampleSize, rc);
		return rc;
	}
	else
		camera->drops = 0;
	/* Pace the next pull on the existing camera worker timer. Preserve every
	 * H.264 reference and let reader close / device removal interrupt the wait. */
	camera->retryAt =
	    shadow_camera_deadline(&camera->perf->devices, camera->requestedAt, GetTickCount64());
	return camera->retryAt ? CHANNEL_RC_OK : camera_request(camera);
}

static UINT camera_success(CameraDeviceServerContext* ctx,
                           WINPR_ATTR_UNUSED const CAM_SUCCESS_RESPONSE* response)
{
	ShadowCameraDevice* camera = ctx->userdata;
	switch (camera->state)
	{
		case ACTIVATING:
			if (camera->pixels)
			{
				camera->state = AVAILABLE;
				return CHANNEL_RC_OK;
			}
			camera->state = GET_STREAMS;
			return ctx->StreamListRequest(ctx, nullptr);
		case STARTING:
			camera->state = STREAMING;
			camera_streaming(camera, TRUE);
			camera->lastFrame = GetTickCount64();
			return camera_request(camera);
		case STOPPING:
			camera->state = DEACTIVATING;
			return ctx->DeactivateDeviceRequest(ctx, nullptr);
		case DEACTIVATING:
			camera->state = DORMANT;
			return CHANNEL_RC_OK;
		default:
			return ERROR_INVALID_STATE;
	}
}

static UINT camera_streams(CameraDeviceServerContext* ctx, const CAM_STREAM_LIST_RESPONSE* response)
{
	ShadowCameraDevice* camera = ctx->userdata;
	if (camera->state != GET_STREAMS)
		return ERROR_INVALID_STATE;
	for (size_t i = 0; i < response->N_Descriptions; i++)
	{
		const CAM_STREAM_DESCRIPTION* s = &response->StreamDescriptions[i];
		if (!(s->FrameSourceTypes & CAM_STREAM_FRAME_SOURCE_TYPE_Color) ||
		    s->StreamCategory != CAM_STREAM_CATEGORY_Capture)
			continue;
		camera->stream = (BYTE)i;
		camera->state = GET_FORMATS;
		const CAM_MEDIA_TYPE_LIST_REQUEST req = { .StreamIndex = camera->stream };
		return ctx->MediaTypeListRequest(ctx, &req);
	}
	return ERROR_NOT_SUPPORTED;
}

/* Prefer compressed video. For 1080p output avoid sacrificing the frame rate
 * for a higher resolution when the client offers a 25-30 fps alternative. */
static unsigned camera_score(const CAM_MEDIA_TYPE_DESCRIPTION* m, BOOL fullHD)
{
	if (m->Width < 16 || m->Height < 16 || m->Width > 1920 || m->Height > 1080 || (m->Width % 2) ||
	    (m->Height % 2) || !m->FrameRateNumerator || !m->FrameRateDenominator)
		return 0;
	unsigned score = 0;
	switch (m->Format)
	{
		case CAM_MEDIA_FORMAT_H264:
			if (!avcodec_find_decoder(AV_CODEC_ID_H264))
				return 0;
			score = 30000;
			break;
		case CAM_MEDIA_FORMAT_MJPG:
			if (!avcodec_find_decoder(AV_CODEC_ID_MJPEG))
				return 0;
			score = 20000;
			break;
		case CAM_MEDIA_FORMAT_NV12:
		case CAM_MEDIA_FORMAT_I420:
		case CAM_MEDIA_FORMAT_YUY2:
			score = 10000;
			break;
		default:
			return 0;
	}
	const unsigned fps = m->FrameRateNumerator / m->FrameRateDenominator;
	if (m->FrameRateNumerator > 30ULL * m->FrameRateDenominator || fps < 1)
		return 0;
	if (fullHD && fps >= 25)
		score += 4000;
	return score + fps - (unsigned)abs((int)m->Width - (fullHD ? 1920 : 1280)) -
	       (unsigned)abs((int)m->Height - (fullHD ? 1080 : 720));
}

static UINT camera_formats(CameraDeviceServerContext* ctx,
                           const CAM_MEDIA_TYPE_LIST_RESPONSE* response)
{
	ShadowCameraDevice* camera = ctx->userdata;
	if (camera->state != GET_FORMATS)
		return ERROR_INVALID_STATE;
	unsigned best = 0;
	for (size_t i = 0; i < response->N_Descriptions; i++)
	{
		const CAM_MEDIA_TYPE_DESCRIPTION* media = &response->MediaTypeDescriptions[i];
		const unsigned score = camera_score(media, camera->fullHD);
		if (score > best)
		{
			camera->media = *media;
			best = score;
		}
	}
	if (!best)
	{
		WLog_WARN(TAG, "No client camera format supported by the installed decoders");
		return ERROR_NOT_SUPPORTED;
	}
	const CAM_MEDIA_TYPE_DESCRIPTION* media = &camera->media;
	WLog_INFO(TAG, "Camera stream %u, format %u, %ux%u at %u/%u fps", camera->stream,
	          (unsigned)media->Format, media->Width, media->Height, media->FrameRateNumerator,
	          media->FrameRateDenominator);
	if (!camera_prepare(camera))
	{
		WLog_WARN(TAG, "Failed to initialize camera decoder or output");
		return ERROR_NOT_SUPPORTED;
	}
	camera->state = AVAILABLE;
	return CHANNEL_RC_OK;
}

/* Query capabilities once. Keep the source discoverable while releasing the
 * client device between uses. Only the channel worker changes protocol state. */
static UINT camera_update(ShadowCameraDevice* camera)
{
	CameraDeviceServerContext* ctx = camera->device;
	BOOL wanted = TRUE;
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	if (camera->pipewire)
		wanted = x11_pipewire_camera_streaming(camera->pipewire);
#endif
	if (!wanted)
		camera->restarts = 0;
	if (camera->state == DORMANT && wanted && camera->restarts <= MAX_CAMERA_RESTARTS)
	{
		camera->state = ACTIVATING;
		return ctx->ActivateDeviceRequest(ctx, nullptr);
	}
	if (camera->state == STREAMING)
	{
		if (wanted)
		{
			if (camera->retryAt && GetTickCount64() >= camera->retryAt)
			{
				camera->retryAt = 0;
				return camera_request(camera);
			}
			if (camera->fd >= 0 || GetTickCount64() - camera->lastFrame < CAMERA_FRAME_TIMEOUT_MS)
				return CHANNEL_RC_OK;
			camera->restarts++;
			WLog_WARN(TAG, "Camera stream stalled, %s",
			          camera->restarts > MAX_CAMERA_RESTARTS ? "waiting for the next consumer"
			                                                 : "restarting capture");
		}
		camera->retryAt = 0;
		camera_hardware(camera, FALSE);
		camera_streaming(camera, FALSE);
		WLog_INFO(TAG, "Camera stream stopping");
		if (wanted)
		{
			/* A stalled client may have sent only part of a sample. A stop
			 * acknowledgement on that DVC could be mistaken for its tail.
			 * Retire this channel and let the next request get a fresh ID.
			 * Keep the PipeWire node, consumer links and decoder intact. */
			(void)InterlockedExchange(camera->channel, 0);
			camera->event = nullptr;
			camera->state = ENUMERATING;
			const UINT rc = ctx->Close(ctx);
			(void)SetEvent(camera->changed);
			return rc;
		}
		camera->state = STOPPING;
		return ctx->StopStreamsRequest(ctx, nullptr);
	}
	if (camera->state != AVAILABLE)
		return CHANNEL_RC_OK;
	if (!wanted)
	{
		camera->state = DEACTIVATING;
		return ctx->DeactivateDeviceRequest(ctx, nullptr);
	}
	if (camera->decoder)
		avcodec_flush_buffers(camera->decoder);
	camera->sourceWidth = 0;
	camera->drops = 0;
	CAM_START_STREAMS_REQUEST req = { .N_Infos = 1 };
	req.StartStreamsInfo[0].StreamIndex = camera->stream;
	req.StartStreamsInfo[0].MediaTypeDescription = camera->media;
	camera->state = STARTING;
	WLog_INFO(TAG, "Camera stream requested (%s)", camera->node);
	return ctx->StartStreamsRequest(ctx, &req);
}

static UINT camera_version(CamDevEnumServerContext* ctx, const CAM_SELECT_VERSION_REQUEST* request)
{
	x11ShadowCamera* camera = ctx->userdata;
	if (camera->version || !request->Header.Version)
		return ERROR_INVALID_DATA;
	camera->version = MIN(request->Header.Version, 2);
	const CAM_SELECT_VERSION_RESPONSE response = {
		.Header = { .Version = camera->version, .MessageId = CAM_MSG_ID_SelectVersionResponse }
	};
	return ctx->SelectVersionResponse(ctx, &response);
}

static BOOL camera_name_valid(const char* name)
{
	/* Accept device namespaces only. Never open an arbitrary DVC named by a peer. */
	static const char* prefixes[] = { "RDCamera_Device_", "avfoundation-", "android-camera-",
		                              "/dev/video", "usb-" };
	if (!name || !strcmp(name, RDPECAM_CONTROL_DVC_CHANNEL_NAME) || strlen(name) > 127)
		return FALSE;
	for (size_t i = 0; i < ARRAYSIZE(prefixes); i++)
	{
		const size_t n = strlen(prefixes[i]);
		if (!strncmp(name, prefixes[i], n) && name[n])
			return strspn(name + n,
			              "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_:{}") ==
			       strlen(name + n);
	}
	return FALSE;
}

/* Device notifications arrive separately and rear cameras often come first.
 * Keep waiting for the selected facing. Never switch to the opposite lens
 * just because the requested one is missing. Avoid logging device IDs. */
static const char* camera_facing(const WCHAR* name)
{
	char text[128] = { 0 };
	for (size_t i = 0; name && i + 1 < sizeof(text) && name[i]; i++)
	{
		const WCHAR c = name[i];
		text[i] = c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c < 128 ? (char)c : ' ';
	}
	if (strstr(text, "front") || strstr(text, "facetime") || strstr(text, "truedepth") ||
	    strstr(text, "selfie") || strstr(text, "przedni") || strstr(text, "vorne"))
		return "front";
	if (strstr(text, "rear") || strstr(text, "back") || strstr(text, "main camera") ||
	    strstr(text, "tyln") || strstr(text, "hinten"))
		return "rear";
	return "unknown";
}

static UINT camera_error(CameraDeviceServerContext* ctx, const CAM_ERROR_RESPONSE* pdu)
{
	ShadowCameraDevice* camera = ctx->userdata;
	WLog_WARN(TAG, "Camera request failed on %s (%u)", camera->node, (unsigned)pdu->ErrorCode);
	/* A mobile device may not allow both lenses to capture at once. Keep
	 * the source available for the next consumer in that case. */
	if (camera->fd < 0 && (camera->state == ACTIVATING || camera->state == STARTING))
	{
		camera->restarts = MAX_CAMERA_RESTARTS + 1;
		if (camera->state == STARTING)
		{
			camera->state = DEACTIVATING;
			return ctx->DeactivateDeviceRequest(ctx, nullptr);
		}
		camera->state = DORMANT;
		return CHANNEL_RC_OK;
	}
	camera->removed = TRUE;
	return CHANNEL_RC_OK;
}

static UINT camera_sample_error(CameraDeviceServerContext* ctx,
                                const CAM_SAMPLE_ERROR_RESPONSE* pdu)
{
	ShadowCameraDevice* camera = ctx->userdata;
	if (camera->state == STOPPING)
		return CHANNEL_RC_OK;
	WLog_WARN(TAG, "Camera sample failed (%u)", (unsigned)pdu->ErrorCode);
	camera->removed = TRUE;
	return CHANNEL_RC_OK;
}

static BOOL camera_assigned(CameraDeviceServerContext* ctx, UINT32 id)
{
	ShadowCameraDevice* camera = ctx->userdata;
	(void)InterlockedExchange(camera->channel, (LONG)id);
	return TRUE;
}

static void camera_release(ShadowCameraDevice* camera)
{
	CameraDeviceServerContext* device = camera->device;
	if (!device)
		return;
	(void)InterlockedExchange(camera->channel, 0);
	if (camera->state == STREAMING)
		camera_streaming(camera, FALSE);
	if ((camera->state == STARTING || camera->state == STREAMING) &&
	    device->StopStreamsRequest(device, nullptr))
		WLog_WARN(TAG, "Could not stop camera stream");
	if (camera->state >= GET_STREAMS && camera->state != DEACTIVATING &&
	    device->DeactivateDeviceRequest(device, nullptr))
		WLog_WARN(TAG, "Could not deactivate camera");
	camera_device_server_context_free(device);
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	x11_pipewire_camera_free(camera->pipewire);
#endif
	camera_hardware(camera, FALSE);
	av_frame_free(&camera->download);
	av_frame_free(&camera->frame);
	avcodec_free_context(&camera->decoder);
	sws_freeContext(camera->scaler);
	av_free(camera->pixels);
	*camera = (ShadowCameraDevice){ 0 };
}

/* Expose only local labels and stable facing names. The peer's device ID
 * stays private even when it contains a serial number or an OS path. */
static void camera_label(x11ShadowCamera* session, ShadowCameraDevice* camera, const char* facing)
{
	camera->facing = !strcmp(facing, "front")  ? LENS_FRONT
	                 : !strcmp(facing, "rear") ? LENS_REAR
	                                           : LENS_UNKNOWN;
	const char* label = camera->facing == LENS_FRONT  ? "Front Camera"
	                    : camera->facing == LENS_REAR ? "Rear Camera"
	                                                  : "Camera";
	for (unsigned i = 1; i <= MAX_CAMERAS; i++)
	{
		if (!session->all)
		{
			(void)snprintf(camera->node, sizeof(camera->node), "freerdp.camera");
			(void)snprintf(camera->description, sizeof(camera->description), "FreeRDP Camera");
			return;
		}
		if (i == 1)
		{
			(void)snprintf(camera->node, sizeof(camera->node), "freerdp.camera.%s", facing);
			(void)snprintf(camera->description, sizeof(camera->description), "FreeRDP %s", label);
		}
		else
		{
			(void)snprintf(camera->node, sizeof(camera->node), "freerdp.camera.%s.%u", facing, i);
			(void)snprintf(camera->description, sizeof(camera->description), "FreeRDP %s %u", label,
			               i);
		}
		BOOL taken = FALSE;
		for (size_t j = 0; j < MAX_CAMERAS; j++)
		{
			const ShadowCameraDevice* other = &session->cameras[j];
			if (other != camera && other->device && !strcmp(camera->node, other->node))
				taken = TRUE;
		}
		if (!taken)
			return;
	}
}

static UINT camera_added(CamDevEnumServerContext* ctx, const CAM_DEVICE_ADDED_NOTIFICATION* notice)
{
	x11ShadowCamera* session = ctx->userdata;
	if (!session->version)
		return ERROR_INVALID_STATE;
	if (!camera_name_valid(notice->VirtualChannelName))
		return CHANNEL_RC_OK;
	const char* facing = camera_facing(notice->DeviceName);
	const char* target = getenv("FREERDP_SHADOW_CAMERA_DEVICE");
	char number[16] = { 0 };
	(void)snprintf(number, sizeof(number), "%u", ++session->devices);
	const BOOL matches = session->all || !target || !*target || !strcmp(target, number) ||
	                     (strcmp(facing, "unknown") && !strcmp(target, facing));
	size_t slot = MAX_CAMERAS;
	for (size_t i = 0; i < (session->all ? MAX_CAMERAS : 1); i++)
	{
		CameraDeviceServerContext* device = session->cameras[i].device;
		if (device && !strcmp(device->virtualChannelName, notice->VirtualChannelName))
			return CHANNEL_RC_OK;
		if (!device && slot == MAX_CAMERAS)
			slot = i;
	}
	const BOOL selectDevice = matches && slot < MAX_CAMERAS;
	WLog_INFO(TAG, "Camera %u facing %s, %s", session->devices, facing,
	          selectDevice ? "selected" : "skipped");
	if (!selectDevice)
		return CHANNEL_RC_OK;
	ShadowCameraDevice* camera = &session->cameras[slot];
	CameraDeviceServerContext* device = camera_device_server_context_new(session->vcm);
	if (!device)
		return CHANNEL_RC_OK;
	camera->device = device;
	camera->channel = &session->channels[slot];
	camera->perf = session->perf;
	camera->changed = session->changed;
	camera->fd = session->fd;
	camera->fullHD = session->fullHD;
	camera_label(session, camera, facing);
	device->userdata = camera;
	device->ChannelIdAssigned = camera_assigned;
	device->SuccessResponse = camera_success;
	device->ErrorResponse = camera_error;
	device->StreamListResponse = camera_streams;
	device->MediaTypeListResponse = camera_formats;
	device->SampleResponse = camera_sample;
	device->SampleErrorResponse = camera_sample_error;
	device->protocolVersion = session->version;
	device->virtualChannelName = _strdup(notice->VirtualChannelName);
	if (!device->virtualChannelName)
	{
		camera_release(camera);
		return CHANNEL_RC_OK;
	}
	/* In multi-camera mode publish the output before opening a device DVC.
	 * Listing the sources must not acquire any physical camera. */
	if (session->all)
	{
		camera->outputWidth = session->fullHD ? 1920 : 1280;
		camera->outputHeight = session->fullHD ? 1080 : 720;
		/* Firefox may use enumeration order instead of PipeWire priority.
		 * Give a separately announced front lens a short head start without
		 * delaying other channel work or losing a rear-only camera. */
		camera->publishAt =
		    GetTickCount64() + (camera->facing == LENS_FRONT ? 0 : CAMERA_FRONT_GRACE_MS);
	}
	return CHANNEL_RC_OK;
}

static UINT camera_removed(CamDevEnumServerContext* ctx,
                           const CAM_DEVICE_REMOVED_NOTIFICATION* notice)
{
	x11ShadowCamera* session = ctx->userdata;
	for (size_t i = 0; i < MAX_CAMERAS; i++)
	{
		ShadowCameraDevice* camera = &session->cameras[i];
		if (camera->device &&
		    !strcmp(notice->VirtualChannelName, camera->device->virtualChannelName))
			camera->removed = TRUE;
	}
	return CHANNEL_RC_OK;
}

/* A callback can race removal, so match the ID and mark completion in one
 * operation. No allocations, channel I/O or locks on the peer thread. */
static BOOL camera_created(void* userdata, UINT32 id, INT32 status)
{
	x11ShadowCamera* session = userdata;
	if (!id || id > INT32_MAX)
		return TRUE;
	for (size_t i = 0; i < MAX_CAMERAS; i++)
	{
		if (InterlockedCompareExchange(&session->channels[i],
		                               status < 0 ? CAMERA_CHANNEL_FAILED : CAMERA_CHANNEL_READY,
		                               (LONG)id) == (LONG)id)
		{
			(void)SetEvent(session->changed);
			break;
		}
	}
	return TRUE;
}

static BOOL camera_step(ShadowCameraDevice* camera)
{
	CameraDeviceServerContext* device = camera->device;
	if (camera->removed)
		return FALSE;
	if (camera->state == ENUMERATING)
	{
		if (camera->publishAt)
		{
			if (GetTickCount64() < camera->publishAt)
				return TRUE;
			camera->publishAt = 0;
			if (!camera_setup_output(camera))
				return FALSE;
		}
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
		if (camera->pipewire && !x11_pipewire_camera_streaming(camera->pipewire))
		{
			camera->restarts = 0;
			return TRUE;
		}
#endif
		if (camera->restarts > MAX_CAMERA_RESTARTS)
			return TRUE;
		camera->state = OPENING;
		if (device->Initialize(device, TRUE) || device->Open(device) || device->Poll(device) ||
		    !device->ChannelHandle(device, &camera->event) || !camera->event)
			return FALSE;
	}
	if (camera->state == OPENING)
	{
		const LONG status = InterlockedCompareExchange(camera->channel, 0, 0);
		if (status == CAMERA_CHANNEL_FAILED)
			return FALSE;
		if (status == CAMERA_CHANNEL_READY)
			camera->state = DORMANT;
	}
	return camera_update(camera) == CHANNEL_RC_OK;
}

static DWORD camera_timeout(ShadowCameraDevice* camera)
{
	const UINT64 now = GetTickCount64();
	if (camera->state != camera->timedState)
	{
		camera->since = now;
		camera->timedState = camera->state;
	}
	if (camera->publishAt)
		return now < camera->publishAt ? (DWORD)(camera->publishAt - now) : 0;
	if (camera->state == DORMANT || camera->state == ENUMERATING)
		return INFINITE;
	UINT64 due = camera->since + CAMERA_CONTROL_TIMEOUT_MS;
	if (camera->state == STREAMING)
	{
		if (camera->retryAt)
			due = camera->retryAt;
		else if (camera->fd >= 0)
			return INFINITE;
		else
			due = camera->lastFrame + CAMERA_FRAME_TIMEOUT_MS;
	}
	return now < due ? (DWORD)(due - now) : 0;
}

static DWORD WINAPI camera_thread(LPVOID arg)
{
	x11ShadowCamera* session = arg;
	CamDevEnumServerContext* enumerator = session->enumerator;
	HANDLE events[MAX_CAMERAS + 3] = { session->stop, nullptr, session->changed };
	ShadowCameraDevice* owners[MAX_CAMERAS + 3] = { 0 };
	if (enumerator->Initialize(enumerator, TRUE) || enumerator->Open(enumerator) ||
	    enumerator->Poll(enumerator) || !enumerator->ChannelHandle(enumerator, &events[1]) ||
	    !events[1])
		goto end;
	for (;;)
	{
		DWORD count = 3;
		DWORD wait = INFINITE;
		for (size_t i = 0; i < MAX_CAMERAS; i++)
		{
			ShadowCameraDevice* camera = &session->cameras[i];
			if (!camera->device)
				continue;
			if (!camera_step(camera))
			{
				camera_release(camera);
				continue;
			}
			const DWORD timeout = camera_timeout(camera);
			if (!timeout && camera->state != STREAMING && !camera->publishAt)
			{
				WLog_WARN(TAG, "Camera control timeout on %s", camera->node);
				camera_release(camera);
				continue;
			}
			wait = MIN(wait, timeout);
			if (camera->event)
			{
				events[count] = camera->event;
				owners[count++] = camera;
			}
		}
		const DWORD result = WaitForMultipleObjects(count, events, FALSE, wait);
		switch (result)
		{
			case WAIT_OBJECT_0 + 1:
				if (enumerator->Poll(enumerator))
					goto end;
				break;
			case WAIT_OBJECT_0 + 2:
				if (!ResetEvent(session->changed))
					goto end;
				break;
			case WAIT_TIMEOUT:
				break;
			default:
			{
				const DWORD index = result - WAIT_OBJECT_0;
				if (index < 3 || index >= count)
					goto end;
				ShadowCameraDevice* camera = owners[index];
				if (camera->device->Poll(camera->device))
					camera_release(camera);
				break;
			}
		}
	}
end:
	for (size_t i = 0; i < MAX_CAMERAS; i++)
		camera_release(&session->cameras[i]);
	if (enumerator->Close(enumerator))
		WLog_WARN(TAG, "Could not close camera enumerator");
	return 0;
}

x11ShadowCamera* x11_camera_start(rdpShadowClient* client)
{
	const char* path = getenv("FREERDP_SHADOW_CAMERA");
	if (!path || !*path || !client || !client->activated || !client->mayView || !client->vcm)
		return nullptr;
	int fd = -1;
	if (strcmp(path, "pipewire") == 0)
	{
#ifndef WITH_SHADOW_PIPEWIRE_CAMERA
		WLog_WARN(TAG, "PipeWire camera support was disabled at build time");
		return nullptr;
#endif
	}
	else
	{
		fd = camera_open(path);
		if (fd < 0)
		{
			WLog_WARN(TAG, "FREERDP_SHADOW_CAMERA must name a writable v4l2loopback output");
			return nullptr;
		}
	}
	x11ShadowCamera* camera = calloc(1, sizeof(*camera));
	if (!camera)
	{
		if (fd >= 0)
			close(fd);
		return nullptr;
	}
	camera->fd = fd;
	const char* size = getenv("FREERDP_SHADOW_CAMERA_SIZE");
	camera->fullHD = fd < 0 && size && !strcmp(size, "1920x1080");
	const char* target = getenv("FREERDP_SHADOW_CAMERA_DEVICE");
	camera->all = fd < 0 && target && !strcmp(target, "all");
	camera->vcm = client->vcm;
	camera->perf = &client->encoder->perf;
	camera->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	camera->changed = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	camera->enumerator = cam_dev_enum_server_context_new(camera->vcm);
	if (!camera->stop || !camera->changed || !camera->enumerator)
		goto fail;
	camera->enumerator->userdata = camera;
	camera->enumerator->SelectVersionRequest = camera_version;
	camera->enumerator->DeviceAddedNotification = camera_added;
	camera->enumerator->DeviceRemovedNotification = camera_removed;
	WTSVirtualChannelManagerSetDVCCreationCallback(camera->vcm, camera_created, camera);
	camera->thread = CreateThread(nullptr, 0, camera_thread, camera, 0, nullptr);
	if (!camera->thread)
		goto fail;
	return camera;
fail:
	x11_camera_stop(camera);
	return nullptr;
}

void x11_camera_stop(x11ShadowCamera* camera)
{
	if (!camera)
		return;
	WTSVirtualChannelManagerSetDVCCreationCallback(camera->vcm, nullptr, nullptr);
	if (camera->thread)
	{
		(void)SetEvent(camera->stop);
		(void)WaitForSingleObject(camera->thread, INFINITE);
		(void)CloseHandle(camera->thread);
	}
	if (camera->stop)
		(void)CloseHandle(camera->stop);
	if (camera->changed)
		(void)CloseHandle(camera->changed);
	if (camera->enumerator)
		cam_dev_enum_server_context_free(camera->enumerator);
	if (camera->fd >= 0)
		close(camera->fd);
	free(camera);
}

#endif /* WITH_SHADOW_CAMERA */
