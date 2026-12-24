/* SPDX-License-Identifier: Apache-2.0 */
/* Publish a per-session RDPECAM stream as a user-scoped PipeWire camera. */
#include <freerdp/config.h>

#ifdef WITH_SHADOW_PIPEWIRE_CAMERA
#include "x11_pipewire_camera.h"

#include <stdlib.h>
#include <string.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <freerdp/log.h>

#define TAG SERVER_TAG("shadow.x11.camera")

struct x11_pipewire_camera
{
	struct pw_thread_loop* loop;
	struct pw_stream* stream;
	HANDLE changed;
	bool started;
	bool haveFrame;
	uint32_t stride;
	uint32_t size;
	uint64_t sequence;
	uint64_t first;
	uint8_t pixels[];
};

static void camera_format(void* data, uint32_t id, const struct spa_pod* param)
{
	x11PipewireCamera* camera = data;
	if (id != SPA_PARAM_Format || !param)
		return;

	uint8_t memory[512];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(memory, sizeof(memory));
	const struct spa_pod* params[] = {
		spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		                           SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
		                           SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size,
		                           SPA_POD_Int(camera->size), SPA_PARAM_BUFFERS_stride,
		                           SPA_POD_Int(camera->stride)),
		spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		                           SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		                           SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)))
	};
	pw_stream_update_params(camera->stream, params, 2);
}

/* The non-RT callback and write() are serialized by the thread loop lock.
 * At most one frame is retained, regardless of consumer speed. */
static void camera_process(void* data)
{
	x11PipewireCamera* camera = data;
	if (!camera->haveFrame)
		return;
	struct pw_buffer* buffer = pw_stream_dequeue_buffer(camera->stream);
	if (!buffer)
		return;
	struct spa_buffer* buf = buffer->buffer;
	struct spa_data* plane = buf->n_datas ? &buf->datas[0] : NULL;
	if (!plane || !plane->data || !plane->chunk || plane->maxsize < camera->size)
	{
		/* Older PipeWire versions have no pw_stream_return_buffer(). */
		if (plane && plane->chunk)
			plane->chunk->size = 0;
		buffer->size = 0;
		pw_stream_queue_buffer(camera->stream, buffer);
		return;
	}
	memcpy(plane->data, camera->pixels, camera->size);
	camera->haveFrame = false;
	*plane->chunk =
	    (struct spa_chunk){ .offset = 0, .size = camera->size, .stride = (int32_t)camera->stride };
	struct spa_meta_header* header =
	    spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*header));
	if (header)
		*header = (struct spa_meta_header){ .pts = SPA_TIME_INVALID, .seq = camera->sequence };
	buffer->size = 1;
	if (pw_stream_queue_buffer(camera->stream, buffer) >= 0)
	{
		camera->sequence++;
		if (camera->sequence - camera->first == 30)
			WLog_INFO(TAG, "Queued 30 camera frames for PipeWire");
	}
}

/* Let the RDPECAM worker handle all channel I/O, including start and stop.
 * A new consumer must never receive the previous consumer's last frame. */
static void camera_state_changed(void* data, enum pw_stream_state old, enum pw_stream_state state,
                                 const char* error)
{
	x11PipewireCamera* camera = data;
	(void)old;
	(void)error;
	if (state != PW_STREAM_STATE_STREAMING)
	{
		camera->haveFrame = false;
		camera->first = camera->sequence;
	}
	(void)SetEvent(camera->changed);
}

static const struct pw_stream_events camera_events = { .version = PW_VERSION_STREAM_EVENTS,
	                                                   .state_changed = camera_state_changed,
	                                                   .param_changed = camera_format,
	                                                   .process = camera_process };

x11PipewireCamera* x11_pipewire_camera_new(uint32_t width, uint32_t height, uint32_t fpsNumerator,
                                           uint32_t fpsDenominator, HANDLE changed,
                                           const char* name, const char* description, bool prefer)
{
	if (!width || !height || (width & 1) || width > 1920 || height > 1080 || !fpsNumerator ||
	    !fpsDenominator)
		return NULL;
	const uint32_t size = width * height * 2;
	x11PipewireCamera* camera = calloc(1, sizeof(*camera) + size);
	if (!camera)
		return NULL;
	camera->size = size;
	camera->changed = changed;
	camera->stride = width * 2;
	pw_init(NULL, NULL);
	camera->loop = pw_thread_loop_new("rdp-camera", NULL);
	if (!camera->loop)
		goto fail;
	struct pw_properties* props = pw_properties_new(
	    PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_ROLE, "Camera",
	    PW_KEY_NODE_NAME, name, PW_KEY_NODE_DESCRIPTION, description, PW_KEY_PRIORITY_SESSION,
	    prefer ? "1100" : "1000", PW_KEY_NODE_VIRTUAL, "true", NULL);
	if (!props)
		goto fail;
	camera->stream = pw_stream_new_simple(pw_thread_loop_get_loop(camera->loop), description, props,
	                                      &camera_events, camera);
	if (!camera->stream)
		goto fail;
	uint8_t memory[512];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(memory, sizeof(memory));
	const struct spa_video_info_raw info = { .format = SPA_VIDEO_FORMAT_YUY2,
		                                     .size = SPA_RECTANGLE(width, height),
		                                     .framerate =
		                                         SPA_FRACTION(fpsNumerator, fpsDenominator) };
	const struct spa_pod* format =
	    spa_format_video_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
	if (!format ||
	    pw_stream_connect(camera->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
	                      PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS, &format, 1) < 0)
		goto fail;
	if (pw_thread_loop_start(camera->loop) < 0)
		goto fail;
	camera->started = true;
	return camera;
fail:
	x11_pipewire_camera_free(camera);
	return NULL;
}

bool x11_pipewire_camera_streaming(x11PipewireCamera* camera)
{
	pw_thread_loop_lock(camera->loop);
	const bool streaming = pw_stream_get_state(camera->stream, NULL) == PW_STREAM_STATE_STREAMING;
	pw_thread_loop_unlock(camera->loop);
	return streaming;
}

bool x11_pipewire_camera_write(x11PipewireCamera* camera, const uint8_t* pixels, size_t size)
{
	if (!camera || !pixels || size != camera->size)
		return false;
	pw_thread_loop_lock(camera->loop);
	const enum pw_stream_state state = pw_stream_get_state(camera->stream, NULL);
	bool ok = state != PW_STREAM_STATE_ERROR && state != PW_STREAM_STATE_UNCONNECTED;
	if (state == PW_STREAM_STATE_STREAMING)
	{
		memcpy(camera->pixels, pixels, size);
		camera->haveFrame = true;
		ok = pw_stream_trigger_process(camera->stream) >= 0;
	}
	pw_thread_loop_unlock(camera->loop);
	return ok;
}

void x11_pipewire_camera_free(x11PipewireCamera* camera)
{
	if (!camera)
		return;
	if (camera->started)
		pw_thread_loop_stop(camera->loop);
	if (camera->stream)
		pw_stream_destroy(camera->stream);
	if (camera->loop)
		pw_thread_loop_destroy(camera->loop);
	pw_deinit();
	free(camera);
}
#endif
