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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <freerdp/log.h>
#include <freerdp/server/rdpecam.h>
#include <freerdp/server/rdpecam-enumerator.h>

#include "x11_camera.h"
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
#include "x11_pipewire_camera.h"
#endif

#define TAG SERVER_TAG("shadow.x11.camera")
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

struct x11_shadow_camera
{
	HANDLE vcm;
	HANDLE stop;
	HANDLE ready;
	HANDLE changed;
	HANDLE thread;
	LONG channel;
	CamDevEnumServerContext* enumerator;
	CameraDeviceServerContext* device;
	enum camera_state state;
	BYTE version;
	BYTE stream;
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
	struct SwsContext* scaler;
	AVFrame* frame;
	BYTE* pixels;
	size_t size;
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

static BOOL camera_setup_output(x11ShadowCamera* camera)
{
	const CAM_MEDIA_TYPE_DESCRIPTION* m = &camera->media;
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	if (camera->fd < 0)
	{
		camera->pipewire = x11_pipewire_camera_new(m->Width, m->Height, m->FrameRateNumerator,
		                                           m->FrameRateDenominator, camera->changed);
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

static BOOL camera_prepare(x11ShadowCamera* camera)
{
	const CAM_MEDIA_TYPE_DESCRIPTION* m = &camera->media;
	if (!camera_setup_output(camera))
		return FALSE;
	camera->size = (size_t)m->Width * m->Height * 2;
	camera->pixels = av_mallocz(camera->size + AV_INPUT_BUFFER_PADDING_SIZE);
	camera->frame = av_frame_alloc();
	if (!camera->pixels || !camera->frame)
		return FALSE;
	if (m->Format != CAM_MEDIA_FORMAT_H264 && m->Format != CAM_MEDIA_FORMAT_MJPG)
		return TRUE;

	const AVCodec* codec = avcodec_find_decoder(
	    m->Format == CAM_MEDIA_FORMAT_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_MJPEG);
	if (!codec)
		return FALSE;
	camera->decoder = avcodec_alloc_context3(codec);
	if (!camera->decoder)
		return FALSE;
	camera->decoder->max_pixels = 1920 * 1088;
	camera->decoder->thread_count = 1;
	return avcodec_open2(camera->decoder, codec, nullptr) >= 0;
}

static BOOL camera_dimensions(int width, int height)
{
	return width >= 16 && height >= 16 && width <= 1920 && height <= 1920 &&
	       width * height <= 1920 * 1088;
}

static BOOL camera_output(x11ShadowCamera* camera)
{
	const AVFrame* frame = camera->frame;
	if (!camera_dimensions(frame->width, frame->height) || !sws_isSupportedInput(frame->format) ||
	    !frame->data[0])
	{
		WLog_WARN(TAG, "Unsupported decoded frame %dx%d, pixel format %d", frame->width,
		          frame->height, frame->format);
		return FALSE;
	}
	const int width = (int)camera->media.Width;
	const int height = (int)camera->media.Height;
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

static UINT camera_decode(x11ShadowCamera* camera, const CAM_SAMPLE_RESPONSE* sample)
{
	if (!sample->SampleSize)
		return ERROR_RETRY;
	if (!sample->Sample || sample->SampleSize > MAX_SAMPLE_SIZE)
		return ERROR_INVALID_DATA;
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
		int rc = avcodec_send_packet(camera->decoder, packet);
		if (rc >= 0)
		{
			while ((rc = avcodec_receive_frame(camera->decoder, camera->frame)) == 0)
			{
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

static UINT camera_request(x11ShadowCamera* camera)
{
	const CAM_SAMPLE_REQUEST request = { .StreamIndex = camera->stream };
	return camera->device->SampleRequest(camera->device, &request);
}

static UINT camera_sample(CameraDeviceServerContext* ctx, const CAM_SAMPLE_RESPONSE* response)
{
	x11ShadowCamera* camera = ctx->userdata;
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
		if (WaitForSingleObject(camera->stop, 33) != WAIT_TIMEOUT)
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
	return camera_request(camera);
}

static UINT camera_success(CameraDeviceServerContext* ctx,
                           WINPR_ATTR_UNUSED const CAM_SUCCESS_RESPONSE* response)
{
	x11ShadowCamera* camera = ctx->userdata;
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
	x11ShadowCamera* camera = ctx->userdata;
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

/* Favor compressed capture and 720p over high bandwidth raw formats. */
static unsigned camera_score(const CAM_MEDIA_TYPE_DESCRIPTION* m)
{
	if (m->Width < 16 || m->Height < 16 || m->Width > 1920 || m->Height > 1080 || (m->Width % 2) ||
	    (m->Height % 2) || !m->FrameRateNumerator || !m->FrameRateDenominator)
		return 0;
	unsigned score = 0;
	switch (m->Format)
	{
		case CAM_MEDIA_FORMAT_H264:
			score = 30000;
			break;
		case CAM_MEDIA_FORMAT_MJPG:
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
	return score + fps - (unsigned)abs((int)m->Width - 1280) - (unsigned)abs((int)m->Height - 720);
}

static UINT camera_formats(CameraDeviceServerContext* ctx,
                           const CAM_MEDIA_TYPE_LIST_RESPONSE* response)
{
	x11ShadowCamera* camera = ctx->userdata;
	if (camera->state != GET_FORMATS)
		return ERROR_INVALID_STATE;
	unsigned best = 0;
	for (size_t i = 0; i < response->N_Descriptions; i++)
	{
		const CAM_MEDIA_TYPE_DESCRIPTION* media = &response->MediaTypeDescriptions[i];
		const unsigned score = camera_score(media);
		if (score > best)
		{
			camera->media = *media;
			best = score;
		}
	}
	if (!best)
		return ERROR_NOT_SUPPORTED;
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
static UINT camera_update(x11ShadowCamera* camera)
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
			if (camera->fd >= 0 || GetTickCount64() - camera->lastFrame < CAMERA_FRAME_TIMEOUT_MS)
				return CHANNEL_RC_OK;
			camera->restarts++;
			WLog_WARN(TAG, "Camera stream stalled, %s",
			          camera->restarts > MAX_CAMERA_RESTARTS ? "waiting for the next consumer"
			                                                 : "restarting capture");
		}
		WLog_INFO(TAG, "Camera stream stopping");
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
	WLog_INFO(TAG, "Camera stream requested");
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

static UINT camera_added(CamDevEnumServerContext* ctx, const CAM_DEVICE_ADDED_NOTIFICATION* notice)
{
	x11ShadowCamera* camera = ctx->userdata;
	if (!camera->version)
		return ERROR_INVALID_STATE;
	if (camera->state != ENUMERATING || !camera_name_valid(notice->VirtualChannelName))
		return CHANNEL_RC_OK;
	camera->device->virtualChannelName = _strdup(notice->VirtualChannelName);
	if (!camera->device->virtualChannelName)
		return ERROR_NOT_ENOUGH_MEMORY;
	camera->device->protocolVersion = camera->version;
	camera->state = OPENING;
	return CHANNEL_RC_OK;
}

static UINT camera_removed(CamDevEnumServerContext* ctx,
                           const CAM_DEVICE_REMOVED_NOTIFICATION* notice)
{
	x11ShadowCamera* camera = ctx->userdata;
	if (camera->device->virtualChannelName &&
	    !strcmp(notice->VirtualChannelName, camera->device->virtualChannelName))
		(void)SetEvent(camera->stop);
	return CHANNEL_RC_OK;
}

static UINT camera_error(CameraDeviceServerContext* ctx, const CAM_ERROR_RESPONSE* pdu)
{
	x11ShadowCamera* camera = ctx->userdata;
	WLog_WARN(TAG, "Camera request failed (%u)", (unsigned)pdu->ErrorCode);
	(void)SetEvent(camera->stop);
	return CHANNEL_RC_OK;
}

static UINT camera_sample_error(CameraDeviceServerContext* ctx,
                                const CAM_SAMPLE_ERROR_RESPONSE* pdu)
{
	x11ShadowCamera* camera = ctx->userdata;
	if (camera->state == STOPPING)
		return CHANNEL_RC_OK;
	WLog_WARN(TAG, "Camera sample failed (%u)", (unsigned)pdu->ErrorCode);
	(void)SetEvent(camera->stop);
	return CHANNEL_RC_OK;
}

static BOOL camera_assigned(CameraDeviceServerContext* ctx, UINT32 id)
{
	x11ShadowCamera* camera = ctx->userdata;
	(void)InterlockedExchange(&camera->channel, (LONG)id);
	return TRUE;
}

/* Runs on the peer thread. The worker owns all media and channel state. */
static BOOL camera_created(void* userdata, UINT32 id, INT32 status)
{
	x11ShadowCamera* camera = userdata;
	if (id && id == (UINT32)InterlockedCompareExchange(&camera->channel, 0, 0))
		(void)SetEvent(status < 0 ? camera->stop : camera->ready);
	return TRUE;
}

static DWORD WINAPI camera_thread(LPVOID arg)
{
	x11ShadowCamera* camera = arg;
	CamDevEnumServerContext* enumerator = camera->enumerator;
	CameraDeviceServerContext* device = camera->device;
	HANDLE events[5] = { camera->stop, nullptr, camera->ready, nullptr, camera->changed };
	DWORD count = 2;
	UINT64 since = GetTickCount64();
	if (enumerator->Initialize(enumerator, TRUE) || enumerator->Open(enumerator) ||
	    enumerator->Poll(enumerator) || !enumerator->ChannelHandle(enumerator, &events[1]) ||
	    !events[1])
		goto end;
	for (;;)
	{
		const enum camera_state before = camera->state;
		const UINT64 now = GetTickCount64();
		DWORD wait = INFINITE;
		if (before == STREAMING)
		{
			if (camera->fd < 0)
				wait = (DWORD)(CAMERA_FRAME_TIMEOUT_MS -
				               MIN(now - camera->lastFrame, CAMERA_FRAME_TIMEOUT_MS));
		}
		else if (before != DORMANT && before != ENUMERATING)
		{
			if (now - since >= CAMERA_CONTROL_TIMEOUT_MS)
			{
				WLog_WARN(TAG, "Timed out waiting for camera control reply in state %u",
				          (unsigned)before);
				goto end;
			}
			wait = (DWORD)(CAMERA_CONTROL_TIMEOUT_MS - (now - since));
		}
		const DWORD result = WaitForMultipleObjects(count, events, FALSE, wait);
		switch (result)
		{
			case WAIT_OBJECT_0 + 1:
				if (enumerator->Poll(enumerator))
					goto end;
				if (count == 2 && camera->state == OPENING)
				{
					if (device->Initialize(device, TRUE) || device->Open(device) ||
					    device->Poll(device) || !device->ChannelHandle(device, &events[3]) ||
					    !events[3])
						goto end;
					count = ARRAYSIZE(events);
				}
				break;
			case WAIT_OBJECT_0 + 2:
				if (camera->state != OPENING || !ResetEvent(camera->ready))
					goto end;
				camera->state = DORMANT;
				break;
			case WAIT_OBJECT_0 + 3:
				if (device->Poll(device))
					goto end;
				break;
			case WAIT_OBJECT_0 + 4:
				if (!ResetEvent(camera->changed))
					goto end;
				break;
			case WAIT_TIMEOUT:
				break;
			default:
				goto end;
		}
		if (camera_update(camera))
			goto end;
		if (camera->state != before)
			since = GetTickCount64();
	}
end:
	if ((camera->state == STARTING || camera->state == STREAMING) &&
	    device->StopStreamsRequest(device, nullptr))
		WLog_WARN(TAG, "Could not stop camera stream");
	if (camera->state >= GET_STREAMS && camera->state != DEACTIVATING &&
	    device->DeactivateDeviceRequest(device, nullptr))
		WLog_WARN(TAG, "Could not deactivate camera");
	if (device->Close(device))
		WLog_WARN(TAG, "Could not close camera device");
	if (enumerator->Close(enumerator))
		WLog_WARN(TAG, "Could not close camera enumerator");
#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
	if (camera->pipewire)
		x11_pipewire_camera_free(camera->pipewire);
#endif
	if (camera->fd >= 0)
		close(camera->fd);
	camera->fd = -1;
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
	camera->vcm = client->vcm;
	camera->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	camera->ready = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	camera->changed = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	camera->enumerator = cam_dev_enum_server_context_new(camera->vcm);
	camera->device = camera_device_server_context_new(camera->vcm);
	if (!camera->stop || !camera->ready || !camera->changed || !camera->enumerator ||
	    !camera->device)
		goto fail;
	camera->enumerator->userdata = camera;
	camera->enumerator->SelectVersionRequest = camera_version;
	camera->enumerator->DeviceAddedNotification = camera_added;
	camera->enumerator->DeviceRemovedNotification = camera_removed;
	camera->device->userdata = camera;
	camera->device->ChannelIdAssigned = camera_assigned;
	camera->device->SuccessResponse = camera_success;
	camera->device->ErrorResponse = camera_error;
	camera->device->StreamListResponse = camera_streams;
	camera->device->MediaTypeListResponse = camera_formats;
	camera->device->SampleResponse = camera_sample;
	camera->device->SampleErrorResponse = camera_sample_error;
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
	if (camera->ready)
		(void)CloseHandle(camera->ready);
	if (camera->changed)
		(void)CloseHandle(camera->changed);
	if (camera->device)
		camera_device_server_context_free(camera->device);
	if (camera->enumerator)
		cam_dev_enum_server_context_free(camera->enumerator);
	if (camera->fd >= 0)
		close(camera->fd);
	av_frame_free(&camera->frame);
	avcodec_free_context(&camera->decoder);
	sws_freeContext(camera->scaler);
	av_free(camera->pixels);
	free(camera);
}

#endif /* WITH_SHADOW_CAMERA */
