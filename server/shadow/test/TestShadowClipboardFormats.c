/* SPDX-License-Identifier: Apache-2.0 */
/* Unit checks for formats not offered by every RDP client. */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <winpr/endian.h>
#include "../X11/x11_clipboard_formats.h"

int main(void)
{
	UINT32 length = 0, size = 0;
	const BYTE rich[] = "{\\rtf1\\ansi This is {\\b bold}.}";
	BYTE* wire = x11_clipboard_convert(CLIP_RTF, CLIP_MS_RTF, rich, sizeof(rich) - 1, &length);
	assert(wire && length == sizeof(rich) && !memcmp(wire, rich, sizeof(rich)));
	BYTE* local = x11_clipboard_convert(CLIP_MS_RTF, CLIP_RTF, wire, length, &size);
	assert(local && size == sizeof(rich) - 1 && !memcmp(local, rich, size));
	free(wire);
	free(local);

	const BYTE bad[] = "Version:0.9\r\nStartHTML:0000000001\r\nEndHTML:0009999999\r\n";
	assert(!x11_clipboard_convert(CLIP_MS_HTML, CLIP_HTML, bad, sizeof(bad) - 1, &length));
	assert(!x11_clipboard_convert(CLIP_MS_RTF, CLIP_RTF, bad, sizeof(bad), &length));
	assert(!x11_clipboard_convert(CLIP_UNICODE, CLIP_UTF8, bad, 1, &length));
	assert(!x11_clipboard_convert(CLIP_UTF8, CLIP_UNICODE, bad, UINT32_MAX, &length));

	BYTE dib[44] = { 40, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 32 };
	dib[40] = 11;
	dib[41] = 22;
	dib[42] = 33;
	wire = x11_clipboard_convert(CLIP_DIB, CLIP_PNG, dib, sizeof(dib), &length);
	assert(wire && length > 33);
	BYTE* png = x11_clipboard_convert(CLIP_PNG, CLIP_PNG, wire, length, &size);
	assert(png && size == length && !memcmp(wire, png, length));
	free(png);
	local = x11_clipboard_convert(CLIP_PNG, CLIP_DIB, wire, length, &size);
	assert(local && size == sizeof(dib) && !memcmp(local + 40, dib + 40, 3));
	assert(local[43] == 255);
	free(local);
	winpr_Data_Write_UINT32_BE(wire + 16, 65535);
	assert(!x11_clipboard_convert(CLIP_PNG, CLIP_DIB, wire, length, &size));
	free(wire);
	assert(!x11_clipboard_convert(CLIP_DIB, CLIP_PNG, dib, sizeof(dib) - 1, &length));
	dib[16] = 1; /* compressed */
	assert(!x11_clipboard_convert(CLIP_DIB, CLIP_PNG, dib, sizeof(dib), &length));
	dib[16] = 0;
	winpr_Data_Write_UINT32(dib + 4, 8192);
	winpr_Data_Write_UINT32(dib + 8, 8192);
	assert(!x11_clipboard_convert(CLIP_DIB, CLIP_BMP, dib, sizeof(dib), &length));
	puts("PASS RTF, DIB/PNG, reserved alpha, malformed headers, oversized data");
	return 0;
}
