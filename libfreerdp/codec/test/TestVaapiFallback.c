/* SPDX-License-Identifier: Apache-2.0 */
/* Test the real FFmpeg H.264 options and software encode without opening a GPU.
 * Only the VAAPI frames pool and its encoder open result are simulated. */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>

static int vbrError, cqpError;
static unsigned vbrOpens, cqpOpens, softwareOpens;

static AVBufferRef* frames_alloc(AVBufferRef* device)
{
	assert(device);
	return av_buffer_allocz(sizeof(AVHWFramesContext));
}

static int frames_init(AVBufferRef* frames)
{
	assert(frames);
	return 0;
}

static int open_encoder(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** options)
{
	if (strcmp(codec->name, "h264_vaapi") != 0)
	{
		softwareOpens++;
		assert(!strcmp(codec->name, "libx264") && ctx->bit_rate == 2000000 &&
		       ctx->rc_max_rate == ctx->bit_rate && ctx->rc_buffer_size == 1000000);
		return avcodec_open2(ctx, codec, options);
	}
	int64_t mode = 0;
	assert(av_opt_get_int(ctx, "rc_mode", AV_OPT_SEARCH_CHILDREN, &mode) >= 0);
	const AVOption* expected =
	    av_opt_find(ctx, ctx->bit_rate ? "VBR" : "CQP", "rc_mode", 0, AV_OPT_SEARCH_CHILDREN);
	assert(expected && expected->default_val.i64 == mode);
	assert(ctx->max_b_frames == 0 && (ctx->flags & AV_CODEC_FLAG_LOW_DELAY));
	if (ctx->bit_rate)
	{
		vbrOpens++;
		assert(ctx->rc_max_rate > ctx->bit_rate && ctx->rc_buffer_size > 0);
		return vbrError;
	}
	cqpOpens++;
	int64_t qp = 0;
	assert(av_opt_get_int(ctx, "qp", AV_OPT_SEARCH_CHILDREN, &qp) >= 0);
	assert(qp >= 19 && qp <= 40 && !ctx->rc_max_rate && !ctx->rc_buffer_size);
	return cqpError;
}

#define avcodec_open2 open_encoder
#define av_hwframe_ctx_alloc frames_alloc
#define av_hwframe_ctx_init frames_init
#include "../h264_ffmpeg.c"
#undef avcodec_open2
#undef av_hwframe_ctx_alloc
#undef av_hwframe_ctx_init

int main(void)
{
	static const H264_CONTEXT_SUBSYSTEM testSubsystem = { .name = "test" };
	H264_CONTEXT_LIBAVCODEC sys = { .codecEncoder = avcodec_find_encoder_by_name("h264_vaapi"),
		                            .useHwEncoder = TRUE,
		                            .type = AV_HWDEVICE_TYPE_VAAPI };
	if (!sys.codecEncoder || !avcodec_find_encoder_by_name("libx264"))
		return 77;
	H264_CONTEXT h264 = { .Compressor = TRUE,
		                  .width = 3840,
		                  .height = 2160,
		                  .FrameRate = 30,
		                  .BitRate = 26000000,
		                  .hwAccel = TRUE,
		                  .lowLatencyVbr = TRUE,
		                  .RateControlMode = H264_RATECONTROL_VBR,
		                  .log = WLog_Get("test.vaapi"),
		                  .subsystem = &testSubsystem,
		                  .pSystemData = &sys };
	sys.hwctx = av_buffer_allocz(1);
	assert(sys.hwctx && h264.log);

	/* Preserve working VBR and skip unrelated failures/other policies. */
	assert(setenv("FREERDP_SHADOW_HWACCEL", "auto", 1) == 0);
	assert(libavcodec_create_encoder_context(&h264));
	assert(vbrOpens == 1 && !cqpOpens && !sys.vaapiQp);
	libavcodec_destroy_encoder_context(&h264);
	vbrError = AVERROR(ENOMEM);
	assert(!libavcodec_create_encoder_context(&h264));
	vbrError = AVERROR(EINVAL);
	assert(setenv("FREERDP_SHADOW_HWACCEL", "1", 1) == 0);
	assert(!libavcodec_create_encoder_context(&h264));
	assert(setenv("FREERDP_SHADOW_HWACCEL", "auto", 1) == 0);
	h264.lowLatencyVbr = FALSE;
	assert(!libavcodec_create_encoder_context(&h264));
	h264.lowLatencyVbr = TRUE;
	h264.hevc = TRUE;
	assert(!libavcodec_create_encoder_context(&h264));
	h264.hevc = FALSE;
	assert(vbrOpens == 5 && !cqpOpens && !sys.vaapiQp);

	assert(libavcodec_create_encoder_context(&h264));
	assert(vbrOpens == 6 && cqpOpens == 1 && sys.vaapiQp == 25);
	sys.lastRateChange = 0;
	h264.BitRate = 25500000;
	assert(libavcodec_create_encoder_context(&h264));
	assert(vbrOpens == 6 && cqpOpens == 1 && sys.vaapiQp == 25);
	h264.BitRate = 6000000;
	assert(libavcodec_create_encoder_context(&h264));
	assert(vbrOpens == 6 && cqpOpens == 2 && sys.vaapiQp == 31);
	assert(h264.RateControlMode == H264_RATECONTROL_VBR && h264.hwAccel);
	libavcodec_destroy_encoder_context(&h264);

	/* An unsupported CQP retry must still send this frame via software VBR. */
	sys.vaapiQp = 0;
	cqpError = AVERROR(EINVAL);
	h264.width = h264.height = 64;
	h264.BitRate = 2000000;
	sys.videoFrame = av_frame_alloc();
	sys.hwVideoFrame = av_frame_alloc();
	sys.cpuVideoFrame = av_frame_alloc();
	assert(sys.videoFrame && sys.hwVideoFrame && sys.cpuVideoFrame);
	BYTE data[64 * 64 * 3 / 2] = { 0 };
	const BYTE* src[] = { data, data + 4096, data + 5120 };
	const UINT32 strides[] = { 64, 32, 32 };
	UINT32 size = 0;
	BYTE* output = NULL;
	assert(libavcodec_compress(&h264, src, strides, &output, &size) == 1);
	assert(size && output && softwareOpens == 1 && vbrOpens == 7 && cqpOpens == 3);
	assert(!sys.hwctx && !sys.vaapiQp && !h264.hwAccel);
	assert(h264.RateControlMode == H264_RATECONTROL_VBR && h264.BitRate == 2000000);
	av_frame_free(&sys.videoFrame);
	av_frame_free(&sys.hwVideoFrame);
	av_frame_free(&sys.cpuVideoFrame);
	av_packet_free(&sys.packet);
	libavcodec_destroy_encoder_context(&h264);
	puts("Adaptive VAAPI VBR, CQP and same-frame software VBR fallback passed");
	return 0;
}
