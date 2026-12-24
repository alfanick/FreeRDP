/* SPDX-License-Identifier: Apache-2.0 */
/* Pure CLIPRDR <-> X11 format conversion. This file never opens a clipboard. */
#include <freerdp/config.h>

#include <stdlib.h>
#include <string.h>
#include <winpr/clipboard.h>
#include <winpr/endian.h>
#include <winpr/image.h>
#include <winpr/string.h>

#include "x11_clipboard_formats.h"

#define MAX_TEXT (64U * 1024U)
#define MAX_MARKUP (1024U * 1024U)
#define MAX_PIXELS (12U * 1024U * 1024U)
#define BMP_PREFIX 14U
#define DIB_HEADER 40U

UINT32 x11_clipboard_limit(ShadowClipFormat format)
{
	switch (format)
	{
		case CLIP_UTF8:
			return MAX_TEXT;
		case CLIP_UNICODE:
			/* Allow CRLF expansion as well as UTF-16. */
			return (2 * MAX_TEXT + 1) * sizeof(WCHAR);
		case CLIP_HTML:
		case CLIP_RTF:
			return MAX_MARKUP;
		case CLIP_MS_HTML:
		case CLIP_MS_RTF:
			return MAX_MARKUP + 1024;
		case CLIP_PNG:
			return 32U * 1024U * 1024U;
		case CLIP_BMP:
		case CLIP_DIB:
			return MAX_PIXELS * 4 + DIB_HEADER + BMP_PREFIX;
	}
	return 0;
}

static BOOL dimensions(UINT32 width, UINT32 height)
{
	return width && height && width <= 8192 && height <= 8192 && width * height <= MAX_PIXELS;
}

/* Validate the packed DIB before handing any dimensions to a decoder. Only
 * accept ordinary 24/32-bit BI_RGB with no palette, masks or trailing data. */
static BOOL valid_bitmap(const BYTE* src, UINT32 size, BOOL bmp)
{
	if (bmp)
	{
		if (size < BMP_PREFIX || memcmp(src, "BM", 2) ||
		    winpr_Data_Get_UINT32(src + 10) != DIB_HEADER + BMP_PREFIX)
			return FALSE;
		src += BMP_PREFIX;
		size -= BMP_PREFIX;
	}
	if (size < DIB_HEADER || winpr_Data_Get_UINT32(src) != DIB_HEADER ||
	    winpr_Data_Get_UINT16(src + 12) != 1 || winpr_Data_Get_UINT32(src + 16) ||
	    winpr_Data_Get_UINT32(src + 32))
		return FALSE;
	const UINT32 width = winpr_Data_Get_UINT32(src + 4);
	const UINT32 height = (UINT32)llabs(winpr_Data_Get_INT32(src + 8));
	const UINT16 bits = winpr_Data_Get_UINT16(src + 14);
	if (!dimensions(width, height) || (bits != 24 && bits != 32))
		return FALSE;
	const UINT32 bytes = ((width * bits + 31U) / 32U) * 4U * height;
	const UINT32 declared = winpr_Data_Get_UINT32(src + 20);
	return bytes == size - DIB_HEADER && (!declared || declared == bytes);
}

static BYTE* image_convert(ShadowClipFormat from, ShadowClipFormat to, const BYTE* src, UINT32 size,
                           UINT32* length)
{
	if (from == CLIP_PNG)
	{
		if (size < 33 || memcmp(src, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) ||
		    !dimensions(winpr_Data_Get_UINT32_BE(src + 16), winpr_Data_Get_UINT32_BE(src + 20)))
			return nullptr;
	}
	else if (!valid_bitmap(src, size, from == CLIP_BMP))
		return nullptr;

	/* A CF_DIB is a BMP without its 14-byte file header. */
	BYTE* bmp = nullptr;
	if (from == CLIP_DIB)
	{
		bmp = calloc(1, size + BMP_PREFIX);
		if (!bmp)
			return nullptr;
		memcpy(bmp, "BM", 2);
		winpr_Data_Write_UINT32(bmp + 2, size + BMP_PREFIX);
		winpr_Data_Write_UINT32(bmp + 10, DIB_HEADER + BMP_PREFIX);
		memcpy(bmp + BMP_PREFIX, src, size);
		if (to == CLIP_BMP)
		{
			*length = size + BMP_PREFIX;
			return bmp;
		}
		src = bmp;
		size += BMP_PREFIX;
	}

	BYTE* result = nullptr;
	size_t n = 0;
	wImage* image = winpr_image_new();
	if (!image || winpr_image_read_buffer(image, src, size) <= 0)
		goto out;
	if (from == CLIP_PNG && to == CLIP_PNG)
	{
		/* Preserve metadata and transparency of validated PNGs exactly. */
		result = malloc(size);
		if (result)
			memcpy(result, src, size);
		n = size;
	}
	else if (to == CLIP_PNG)
	{
		/* BI_RGB reserves the high byte. Many producers leave it all zero,
		 * which would otherwise turn an opaque screenshot fully transparent. */
		if (image->bitsPerPixel == 32)
		{
			size_t i = 3;
			const size_t bytes = (size_t)image->scanline * image->height;
			for (; i < bytes && !image->data[i]; i += 4)
				;
			if (i >= bytes)
				for (i = 3; i < bytes; i += 4)
					image->data[i] = 255;
		}
		result = winpr_image_write_buffer(image, WINPR_IMAGE_PNG, &n);
	}
	else
	{
		result = winpr_image_write_buffer(image, WINPR_IMAGE_BITMAP, &n);
		if (result && (n > UINT32_MAX || !valid_bitmap(result, (UINT32)n, TRUE)))
		{
			free(result);
			result = nullptr;
		}
		if (result && to == CLIP_DIB)
		{
			n -= BMP_PREFIX;
			memmove(result, result + BMP_PREFIX, n);
		}
	}
out:
	free(bmp);
	winpr_image_free(image, TRUE);
	if (!result || n > x11_clipboard_limit(to))
	{
		free(result);
		return nullptr;
	}
	*length = (UINT32)n;
	return result;
}

static BYTE* html_convert(ShadowClipFormat from, const BYTE* src, UINT32 size, UINT32* length)
{
	/* WinPR adds a private terminator, validates the CF_HTML byte offsets,
	 * and handles the UTF-16 BOM emitted by some X11 HTML producers. */
	wClipboard* converter = ClipboardCreate();
	if (!converter)
		return nullptr;
	const UINT32 html = ClipboardRegisterFormat(converter, "text/html");
	const UINT32 ms = ClipboardRegisterFormat(converter, "HTML Format");
	BYTE* result = nullptr;
	if (html && ms && ClipboardSetData(converter, from == CLIP_HTML ? html : ms, src, size))
		result = ClipboardGetData(converter, from == CLIP_HTML ? ms : html, length);
	ClipboardDestroy(converter);
	return result;
}

BYTE* x11_clipboard_convert(ShadowClipFormat from, ShadowClipFormat to, const BYTE* data,
                            UINT32 size, UINT32* length)
{
	*length = 0;
	if (!data || !size || size > x11_clipboard_limit(from))
		return nullptr;
	BYTE* result = nullptr;
	if (from == CLIP_UTF8 && to == CLIP_UNICODE)
	{
		size_t n = size;
		char* crlf = ConvertLineEndingToCRLF((const char*)data, &n);
		if (crlf)
		{
			size_t chars = 0;
			result = (BYTE*)ConvertUtf8NToWCharAlloc(crlf, n, &chars);
			*length = (UINT32)((chars + 1) * sizeof(WCHAR));
			free(crlf);
		}
	}
	else if (from == CLIP_UNICODE && to == CLIP_UTF8 && !(size % sizeof(WCHAR)))
	{
		size_t n = 0;
		char* text = ConvertWCharNToUtf8Alloc((const WCHAR*)data, size / sizeof(WCHAR), &n);
		if (text)
		{
			if (n && !text[n - 1])
				n--;
			*length = (UINT32)ConvertLineEndingToLF(text, n);
			result = (BYTE*)text;
		}
	}
	else if ((from == CLIP_HTML && to == CLIP_MS_HTML) || (from == CLIP_MS_HTML && to == CLIP_HTML))
		result = html_convert(from, data, size, length);
	else if ((from == CLIP_RTF && to == CLIP_MS_RTF) || (from == CLIP_MS_RTF && to == CLIP_RTF))
	{
		if (size < 6 || memcmp(data, "{\\rtf", 5))
			return nullptr;
		while (size && !data[size - 1])
			size--;
		result = calloc(size + 1, 1);
		if (result)
			memcpy(result, data, size);
		*length = size + (to == CLIP_MS_RTF ? 1U : 0U);
	}
	else if ((from == CLIP_PNG || from == CLIP_BMP || from == CLIP_DIB) &&
	         (to == CLIP_PNG || to == CLIP_BMP || to == CLIP_DIB))
		result = image_convert(from, to, data, size, length);

	if (!result || !*length || *length > x11_clipboard_limit(to))
	{
		free(result);
		*length = 0;
		return nullptr;
	}
	return result;
}
