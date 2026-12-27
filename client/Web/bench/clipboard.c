// SPDX-License-Identifier: Apache-2.0
/* Exercise the real CLIPRDR callbacks, using neither X11 nor a system clipboard.
 * From the repository root after build-host.sh (Clang ThinLTO):
 *
 * b=build-web/host
 * cc -flto=thin -std=gnu11 -ffunction-sections -Wl,--gc-sections -Iwinpr/include \
 *    -I$b/winpr/include -I$b -I$b/include -Iinclude client/Web/bench/clipboard.c \
 *    server/shadow/X11/x11_clipboard_formats.c $b/winpr/libwinpr/libwinpr3.a \
 *    -pthread -lrt -lsystemd -ldl -lssl -lcrypto -lm -lz -o "$b/test-web-clipboard"
 * "$b/test-web-clipboard"
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include "../devices.h"
#include <winpr/sysinfo.h>

static UINT64 clock_ms = 1;
#undef GetTickCount64
#define GetTickCount64() clock_ms
#include "../clipboard.c"

static UINT32 op, serial, request, offered, replies;
static BYTE packet[4096];
static size_t length;
static Part wire[FORMATS];

BOOL web_device_send(BYTE code, UINT32 id, const void* data, size_t size)
{
	assert(size <= sizeof(packet));
	if (size)
		memcpy(packet, data, size);
	op = code;
	serial = id;
	length = size;
	replies++;
	return TRUE;
}

static UINT caps(CliprdrClientContext* ctx, const CLIPRDR_CAPABILITIES* msg)
{
	assert(ctx && msg->cCapabilitiesSets == 1);
	const CLIPRDR_GENERAL_CAPABILITY_SET* set = (void*)msg->capabilitySets;
	assert(set->generalFlags == CB_USE_LONG_FORMAT_NAMES);
	return CHANNEL_RC_OK;
}

static UINT list(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_LIST* msg)
{
	assert(ctx && msg->numFormats <= FORMATS);
	offered = msg->numFormats;
	return CHANNEL_RC_OK;
}

static UINT ack(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_LIST_RESPONSE* msg)
{
	assert(ctx && msg->common.msgFlags == CB_RESPONSE_OK);
	return CHANNEL_RC_OK;
}

static UINT ask(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_DATA_REQUEST* msg)
{
	assert(ctx);
	request = msg->requestedFormatId;
	return CHANNEL_RC_OK;
}

static UINT receive(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_DATA_RESPONSE* msg)
{
	assert(ctx);
	if (!request)
	{
		assert(msg->common.msgFlags == CB_RESPONSE_FAIL && msg->common.dataLen == 0);
		return CHANNEL_RC_OK;
	}
	assert(msg->common.msgFlags == CB_RESPONSE_OK && request <= FORMATS);
	Part* p = &wire[request - 1];
	p->size = msg->common.dataLen;
	p->data = malloc(p->size);
	assert(p->data);
	memcpy(p->data, msg->requestedFormatData, p->size);
	return CHANNEL_RC_OK;
}

static void remote_data(CliprdrClientContext* ctx, int i)
{
	const CLIPRDR_FORMAT_DATA_RESPONSE data = { .common = { .msgFlags = CB_RESPONSE_OK,
		                                                    .dataLen = wire[i].size },
		                                        .requestedFormatData = wire[i].data };
	assert(!ctx->ServerFormatDataResponse(ctx, &data));
}

int main(void)
{
	CliprdrClientContext ctx = { .ClientCapabilities = caps,
		                         .ClientFormatList = list,
		                         .ClientFormatListResponse = ack,
		                         .ClientFormatDataRequest = ask,
		                         .ClientFormatDataResponse = receive };
	const CLIPRDR_FORMAT_LIST_RESPONSE ok = { .common.msgFlags = CB_RESPONSE_OK };
	web_clipboard_channel(&ctx);
	assert(!ctx.MonitorReady(&ctx, NULL) && !offered && !replies);
	assert(!ctx.ServerFormatListResponse(&ctx, &ok));
	assert(op == CLIP_OFFER && serial && length == 1 && !packet[0]);
	assert(!safe_html((const BYTE*)"<script>", 8) && !safe_html((const BYTE*)"<b onclick=x>", 13));
	assert(!safe_html((const BYTE*)"<", 1));
	BYTE invalid[13] = { 2 };
	web_clipboard_receive(CLIP_PUT, 1, invalid, sizeof(invalid));
	assert(op == CLIP_FAILED && !offered);

	const char text[] = "Zażółć 😀\nline";
	const char html[] = "<b>bold</b>";
	const BYTE png[] = "\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\1\0\0\0\1\x08\x04\0\0\0\xb5\x1c\x0c\x02"
	                   "\0\0\0\x0bIDAT\x78\xda\x63\x64\xf8\x0f\0\1\5\1\1\x27\x18\xe3\x66"
	                   "\0\0\0\0IEND\xae\x42\x60\x82";
	BYTE bundle[12 + sizeof(text) + sizeof(html) + sizeof(png) - 3] = { 0 };
	winpr_Data_Write_UINT32(bundle, sizeof(text) - 1);
	winpr_Data_Write_UINT32(bundle + 4, sizeof(html) - 1);
	winpr_Data_Write_UINT32(bundle + 8, sizeof(png) - 1);
	memcpy(bundle + 12, text, sizeof(text) - 1);
	memcpy(bundle + 11 + sizeof(text), html, sizeof(html) - 1);
	memcpy(bundle + sizeof(bundle) - sizeof(png) + 1, png, sizeof(png) - 1);
	web_clipboard_receive(CLIP_PUT, 2, bundle, sizeof(bundle));
	assert(offered == FORMATS && !ctx.ServerFormatListResponse(&ctx, &ok));
	assert(op == CLIP_SENT && serial == 2);
	for (int i = 0; i < FORMATS; ++i)
	{
		request = i + 1;
		const CLIPRDR_FORMAT_DATA_REQUEST req = { .requestedFormatId = formats[i].formatId };
		assert(!ctx.ServerFormatDataRequest(&ctx, &req));
	}
	clock_ms += IDLE_MS;
	web_clipboard_tick();
	assert(!offered && !ctx.ServerFormatListResponse(&ctx, &ok));
	request = 0;
	const CLIPRDR_FORMAT_DATA_REQUEST expired = { .requestedFormatId = CF_UNICODETEXT };
	assert(!ctx.ServerFormatDataRequest(&ctx, &expired));

	CLIPRDR_FORMAT remote[] = { { CF_UNICODETEXT, NULL },
		                        { 60005, "HTML Format" },
		                        { 60006, "PNG" } };
	const CLIPRDR_FORMAT_LIST next = { .numFormats = FORMATS, .formats = remote };
	assert(!ctx.ServerFormatList(&ctx, &next));
	assert(op == CLIP_OFFER && packet[0] == 7 && !request);
	BYTE query[5] = { 0, 0, 0, 0, 7 };
	winpr_Data_Write_UINT32(query, serial);
	web_clipboard_receive(CLIP_GET, 3, query, sizeof(query));
	for (int i = 0; i < FORMATS; ++i)
	{
		assert(request == remote[i].formatId);
		remote_data(&ctx, i);
	}
	assert(op == CLIP_RESULT && serial == 3 && length > sizeof(bundle));
	assert(winpr_Data_Get_UINT32(packet) == sizeof(text) - 1);
	assert(!memcmp(packet + 12, text, sizeof(text) - 1));
	assert(memmem(packet, length, html, sizeof(html) - 1));
	assert(!memcmp(packet + length - sizeof(png) + 1, png, sizeof(png) - 1));

	// A delayed reply must not satisfy a new request after a new owner,
	// cancellation or timeout. CLIPRDR responses have no transaction ID.
	web_clipboard_receive(CLIP_GET, 4, query, sizeof(query));
	assert(!ctx.ServerFormatList(&ctx, &next) && op == CLIP_OFFER);
	const UINT32 generation = serial;
	web_clipboard_receive(CLIP_GET, 5, query, sizeof(query));
	assert(op == CLIP_FAILED && serial == 5);
	winpr_Data_Write_UINT32(query, generation);
	web_clipboard_receive(CLIP_GET, 6, query, sizeof(query));
	assert(op == CLIP_FAILED && serial == 6);
	remote_data(&ctx, 0);
	web_clipboard_receive(CLIP_GET, 7, query, sizeof(query));
	clock_ms += REQUEST_MS;
	web_clipboard_tick();
	assert(op == CLIP_FAILED && serial == 7);
	const UINT32 before = replies;
	remote_data(&ctx, 0);
	assert(before == replies);
	web_clipboard_receive(CLIP_GET, 8, query, sizeof(query));
	web_clipboard_receive(CLIP_CANCEL, 0, NULL, 0);
	assert(op == CLIP_FAILED && serial == 8);
	web_clipboard_stop();
	clear_parts(wire);
	puts("PASS on-demand Web clipboard, formats, malformed input, idle expiry, stale replies");
}
