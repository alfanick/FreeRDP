/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_X11_CLIPBOARD_H
#define FREERDP_SHADOW_X11_CLIPBOARD_H

#include <freerdp/server/cliprdr.h>

/* Shadow owns the channel. The XCB bridge owns its worker and selection state. */
WINPR_ATTR_NODISCARD
BOOL x11_clipboard_start(CliprdrServerContext* channel, BOOL rich);
/* Returns FALSE for a clipboard managed by native subsystem hooks. */
WINPR_ATTR_NODISCARD
BOOL x11_clipboard_stop(CliprdrServerContext* channel);

#endif
