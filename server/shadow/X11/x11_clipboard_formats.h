/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SERVER_SHADOW_X11_CLIPBOARD_FORMATS_H
#define FREERDP_SERVER_SHADOW_X11_CLIPBOARD_FORMATS_H

#include <winpr/wtypes.h>

typedef enum
{
	CLIP_UTF8,
	CLIP_HTML,
	CLIP_RTF,
	CLIP_PNG,
	CLIP_BMP,
	CLIP_UNICODE,
	CLIP_MS_HTML,
	CLIP_MS_RTF,
	CLIP_DIB
} ShadowClipFormat;

UINT32 x11_clipboard_limit(ShadowClipFormat format);

/* Copies into an independently owned buffer. NULL means invalid or unsupported. */
BYTE* x11_clipboard_convert(ShadowClipFormat from, ShadowClipFormat to, const BYTE* data,
                            UINT32 size, UINT32* length);

#endif
