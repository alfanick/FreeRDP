/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2011-2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2017 Armin Novak <armin.novak@thincast.com>
 * Copyright 2017 Thincast Technologies GmbH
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

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/select.h>
#include <sys/signal.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>

#include <winpr/endian.h>
#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/path.h>
#include <winpr/synch.h>
#include <winpr/image.h>
#include <winpr/pool.h>
#include <winpr/sysinfo.h>

#include <freerdp/log.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>

#include "x11_shadow.h"
#include "x11_dynamic.h"
#include "../shadow_scheduler.h"
#include "../shadow_subsystem.h"

#define TAG SERVER_TAG("shadow.x11")

WINPR_ATTR_NODISCARD
static UINT32 x11_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors);
static int x11_shadow_subsystem_uninit(rdpShadowSubsystem* sub);

/* The X11 root window spans the virtual screen. Keep subsystem->width/height
 * as the root dimensions for capture and only maintain the monitor topology
 * here; the common shadow code derives the shared surface geometry from it. */
WINPR_ATTR_NODISCARD
static BOOL x11_shadow_update_virtual_screen(x11ShadowSubsystem* subsystem)
{
	WINPR_ASSERT(subsystem);

	rdpShadowSubsystem* common = &subsystem->common;
	common->useVirtualScreen = FALSE;
	if (!shadow_subsystem_update_virtual_screen(common))
		return FALSE;

	if (common->server && (common->server->selectedMonitor == UINT32_MAX))
		common->useVirtualScreen = TRUE;
	return TRUE;
}

static BOOL x11_changing(rdpShadowSubsystem* common)
{
	x11ShadowSubsystem* sub = (x11ShadowSubsystem*)common;
	return sub && InterlockedCompareExchange(&sub->changing, 0, 0);
}

#ifdef WITH_PAM

#include <security/pam_appl.h>

typedef struct
{
	const char* user;
	const char* domain;
	const char* password;
} SHADOW_PAM_AUTH_DATA;

typedef struct
{
	char* service_name;
	pam_handle_t* handle;
	struct pam_conv pamc;
	SHADOW_PAM_AUTH_DATA appdata;
} SHADOW_PAM_AUTH_INFO;

WINPR_ATTR_NODISCARD
static int x11_shadow_pam_conv(int num_msg, const struct pam_message** msg,
                               struct pam_response** resp, void* appdata_ptr)
{
	int pam_status = PAM_CONV_ERR;
	SHADOW_PAM_AUTH_DATA* appdata = nullptr;
	struct pam_response* response = nullptr;
	WINPR_ASSERT(num_msg >= 0);
	appdata = (SHADOW_PAM_AUTH_DATA*)appdata_ptr;
	WINPR_ASSERT(appdata);

	if (!(response = (struct pam_response*)calloc((size_t)num_msg, sizeof(struct pam_response))))
		return PAM_BUF_ERR;

	for (int index = 0; index < num_msg; index++)
	{
		switch (msg[index]->msg_style)
		{
			case PAM_PROMPT_ECHO_ON:
				response[index].resp = _strdup(appdata->user);

				if (!response[index].resp)
					goto out_fail;

				response[index].resp_retcode = PAM_SUCCESS;
				break;

			case PAM_PROMPT_ECHO_OFF:
				response[index].resp = _strdup(appdata->password);

				if (!response[index].resp)
					goto out_fail;

				response[index].resp_retcode = PAM_SUCCESS;
				break;

			default:
				pam_status = PAM_CONV_ERR;
				goto out_fail;
		}
	}

	*resp = response;
	return PAM_SUCCESS;
out_fail:

	for (int index = 0; index < num_msg; ++index)
	{
		if (response[index].resp)
		{
			memset(response[index].resp, 0, strlen(response[index].resp));
			free(response[index].resp);
		}
	}

	memset(response, 0, sizeof(struct pam_response) * (size_t)num_msg);
	free(response);
	*resp = nullptr;
	return pam_status;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_pam_get_service_name(SHADOW_PAM_AUTH_INFO* info)
{
	const char* base = "/etc/pam.d";
	const char* hints[] = { "lightdm", "gdm", "xdm", "login", "sshd" };

	for (size_t x = 0; x < ARRAYSIZE(hints); x++)
	{
		char path[MAX_PATH] = WINPR_C_ARRAY_INIT;
		const char* hint = hints[x];

		(void)_snprintf(path, sizeof(path), "%s/%s", base, hint);
		if (winpr_PathFileExists(path))
		{

			info->service_name = _strdup(hint);
			return info->service_name != nullptr;
		}
	}
	WLog_WARN(TAG, "Could not determine PAM service name");
	return FALSE;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pam_authenticate(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                       const char* user, const char* domain, const char* password)
{
	int rc = -1;
	int pam_status = 0;
	SHADOW_PAM_AUTH_INFO info = WINPR_C_ARRAY_INIT;
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);

	if (!x11_shadow_pam_get_service_name(&info))
		return -1;

	info.appdata.user = user;
	info.appdata.domain = domain;
	info.appdata.password = password;
	info.pamc.conv = &x11_shadow_pam_conv;
	info.pamc.appdata_ptr = &info.appdata;
	pam_status = pam_start(info.service_name, nullptr, &info.pamc, &info.handle);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_start failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	pam_status = pam_authenticate(info.handle, 0);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_authenticate failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	pam_status = pam_acct_mgmt(info.handle, 0);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_acct_mgmt failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	rc = 1;
fail:
	if (info.handle)
	{
		const int res = pam_end(info.handle, pam_status);
		if (res != PAM_SUCCESS)
			WLog_WARN(TAG, "pam_end failure: %s", pam_strerror(info.handle, pam_status));
	}
	free(info.service_name);
	return rc;
}

#endif

#ifdef WITH_XTEST
#include <X11/XKBlib.h>

/* A shadow client has its own input thread. Never join UTF-16 units from
 * different clients, or retain a partial sequence across reconnects. */
static WINPR_TLS UINT16 x11_high_surrogate;
#endif

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_synchronize_event(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                               WINPR_ATTR_UNUSED rdpShadowClient* client,
                                               WINPR_ATTR_UNUSED UINT32 flags)
{
	/* Keep the shared desktop's lock keys intact on client focus changes. */
#ifdef WITH_XTEST
	x11_high_surrogate = 0;
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_keyboard_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                            UINT16 flags, UINT8 code)
{
#ifdef WITH_XTEST
	if (x11_changing(subsystem) && !(flags & KBD_FLAGS_RELEASE))
		return TRUE;
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	DWORD vkcode = 0;
	DWORD keycode = 0;
	DWORD scancode = 0;
	BOOL extended = FALSE;

	if (!client || !subsystem)
		return FALSE;

	x11_high_surrogate = 0;
	if (flags & KBD_FLAGS_EXTENDED)
		extended = TRUE;

	scancode = code;
	if (extended)
		scancode |= KBDEXT;

	vkcode = GetVirtualKeyCodeFromVirtualScanCode(scancode, WINPR_KBD_TYPE_IBM_ENHANCED);

	if (extended)
		vkcode |= KBDEXT;

	keycode = GetKeycodeFromVirtualKeyCode(vkcode, WINPR_KEYCODE_TYPE_XKB);

	if (keycode != 0)
	{
		XLockDisplay(x11->display);
		XTestGrabControl(x11->display, True);

		if (flags & KBD_FLAGS_RELEASE)
			XTestFakeKeyEvent(x11->display, keycode, False, CurrentTime);
		else
			XTestFakeKeyEvent(x11->display, keycode, True, CurrentTime);

		XTestGrabControl(x11->display, False);
		XFlush(x11->display);
		XUnlockDisplay(x11->display);
	}
#else
	WLog_WARN(TAG, "KeyboardEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

#ifdef WITH_XTEST
static KeySym x11_shadow_unicode_keysym(UINT16 unit)
{
	const UINT16 high = x11_high_surrogate;
	x11_high_surrogate = 0;
	if (unit >= 0xd800 && unit <= 0xdbff)
	{
		x11_high_surrogate = unit;
		return NoSymbol;
	}
	if (unit >= 0xdc00 && unit <= 0xdfff)
	{
		if (!high)
			return NoSymbol;
		const UINT32 point = 0x10000 + ((high - 0xd800) << 10) + (unit - 0xdc00);
		return 0x01000000U | point;
	}
	switch (unit)
	{
		case 0x08:
			return XK_BackSpace;
		case 0x09:
			return XK_Tab;
		case 0x0a:
		case 0x0d:
			return XK_Return;
		case 0x1b:
			return XK_Escape;
		case 0x7f:
			return XK_Delete;
		case 0x20ac:
			return XK_EuroSign;
		default:
			if (unit < 0x20 || (unit >= 0x80 && unit < 0xa0))
				return NoSymbol;
			return unit <= 0xff ? unit : 0x01000000U | unit;
	}
}

static BOOL x11_key_pressed(const char keys[32], int code)
{
	return ((unsigned char)keys[code / 8] & (1U << (code % 8))) != 0;
}

/* Do not reuse a key with any mapping, modifier binding or held state. */
static KeyCode x11_unused_key(Display* display, int first, int last, const char keys[32])
{
	int columns = 0;
	KeyCode result = 0;
	KeySym* map = XGetKeyboardMapping(display, (KeyCode)first, last - first + 1, &columns);
	XModifierKeymap* modifiers = XGetModifierMapping(display);
	if (map && modifiers && columns > 0)
	{
		for (int code = last; code >= first; code--)
		{
			if (x11_key_pressed(keys, code) ||
			    (modifiers->max_keypermod > 0 &&
			     memchr(modifiers->modifiermap, code, (size_t)modifiers->max_keypermod * 8)))
				continue;
			const KeySym* row = &map[(code - first) * columns];
			int i = 0;
			while (i < columns && row[i] == NoSymbol)
				i++;
			if (i == columns)
			{
				result = (KeyCode)code;
				break;
			}
		}
	}
	if (map)
		XFree(map);
	if (modifiers)
		XFreeModifiermap(modifiers);
	return result;
}

static void x11_type_keysym(Display* display, KeySym sym)
{
	XkbStateRec state = { 0 };
	char keys[32] = { 0 };
	int first = 0;
	int last = 0;
	XDisplayKeycodes(display, &first, &last);
	if (first <= 0 || last > 255 || first > last ||
	    XkbGetState(display, XkbUseCoreKbd, &state) != Success || !XQueryKeymap(display, keys))
		return;

	/* Try the active layout first, then only add modifiers needed for this
	 * symbol. Never release any modifier already held by the user. */
	const unsigned current = XkbStateFieldFromRec(&state);
	const KeyCode shift = XKeysymToKeycode(display, XK_Shift_L);
	const KeyCode level3 = XKeysymToKeycode(display, XK_ISO_Level3_Shift);
	const unsigned altgr = XkbKeysymToModifiers(display, XK_ISO_Level3_Shift);
	const unsigned masks[] = { 0, ShiftMask, altgr, ShiftMask | altgr };
	for (size_t i = 0; i < ARRAYSIZE(masks); i++)
	{
		const unsigned add = masks[i];
		if ((current & add) || (i >= 2 && (!level3 || !altgr || x11_key_pressed(keys, level3))) ||
		    ((add & ShiftMask) && (!shift || x11_key_pressed(keys, shift))))
			continue;
		for (int key = first; key <= last; key++)
		{
			unsigned consumed = 0;
			KeySym candidate = NoSymbol;
			if (x11_key_pressed(keys, key) ||
			    !XkbLookupKeySym(display, (KeyCode)key, current | add, &consumed, &candidate) ||
			    candidate != sym)
				continue;
			if (add & ShiftMask)
				XTestFakeKeyEvent(display, shift, True, CurrentTime);
			if (add & altgr)
				XTestFakeKeyEvent(display, level3, True, CurrentTime);
			XTestFakeKeyEvent(display, (unsigned)key, True, CurrentTime);
			XTestFakeKeyEvent(display, (unsigned)key, False, CurrentTime);
			if (add & altgr)
				XTestFakeKeyEvent(display, level3, False, CurrentTime);
			if (add & ShiftMask)
				XTestFakeKeyEvent(display, shift, False, CurrentTime);
			return;
		}
	}

	/* Queue the mapping, both events and restoration together. The XTest
	 * delays allow clients to process MappingNotify before the key press
	 * and resolve it before the unused key is cleared again. */
	const KeyCode key = x11_unused_key(display, first, last, keys);
	if (key)
	{
		KeySym empty = NoSymbol;
		XChangeKeyboardMapping(display, key, 1, &sym, 1);
		XTestFakeKeyEvent(display, key, True, 8);
		XTestFakeKeyEvent(display, key, False, 16);
		XChangeKeyboardMapping(display, key, 1, &empty, 1);
		XSync(display, False);
	}
}
#endif

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_unicode_keyboard_event(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                                    WINPR_ATTR_UNUSED rdpShadowClient* client,
                                                    WINPR_ATTR_UNUSED UINT16 flags,
                                                    WINPR_ATTR_UNUSED UINT16 code)
{
#ifdef WITH_XTEST
	if (x11_changing(subsystem) && !(flags & KBD_FLAGS_RELEASE))
		return TRUE;
	if (!client || !subsystem)
		return FALSE;
	/* A Unicode press represents text. Send a complete stroke, including
	 * when a software keyboard omits the corresponding release. */
	if (flags & KBD_FLAGS_RELEASE)
		return TRUE;
	const KeySym sym = x11_shadow_unicode_keysym(code);
	if (sym == NoSymbol)
		return TRUE;
	Display* display = ((x11ShadowSubsystem*)subsystem)->display;
	XLockDisplay(display);
	XTestGrabControl(display, True);
	x11_type_keysym(display, sym);
	XTestGrabControl(display, False);
	XFlush(display);
	XUnlockDisplay(display);
#endif
	return TRUE;
}

#ifdef WITH_XTEST
/* Pick the source pixel at the centre of each remote pixel. Keep the first
 * and last pixels reachable even at half scale. */
static int x11_shadow_root_axis(const x11ShadowSubsystem* sub, UINT32 pos)
{
	if (!pos)
		return 0;
	return (int)(((2 * pos + 1) * sub->scaleDen) / (2 * sub->scaleNum));
}

static BOOL x11_shadow_root_point(const x11ShadowSubsystem* sub, const rdpShadowSurface* surface,
                                  UINT16 x, UINT16 y, int* rootX, int* rootY)
{
	const RECTANGLE_16* rect = &sub->content;
	if (x < rect->left || x >= rect->right || y < rect->top || y >= rect->bottom)
		return FALSE;
	*rootX = surface->x + x11_shadow_root_axis(sub, x - rect->left);
	*rootY = surface->y + x11_shadow_root_axis(sub, y - rect->top);
	return TRUE;
}

/* A drag may end in a black bar. Release the held button there without
 * moving the pointer or starting a new click on the desktop edge. */
static void x11_shadow_button(x11ShadowSubsystem* sub, UINT32 button, BOOL down, BOOL inside)
{
	const UINT32 bit = 1U << button;
	if (!button || (!inside && (down || !(sub->buttonsDown & bit))))
		return;
	if (down)
		sub->buttonsDown |= bit;
	else
		sub->buttonsDown &= ~bit;
	XTestFakeButtonEvent(sub->display, button, down, CurrentTime);
}

static int x11_shadow_root_delta(const x11ShadowSubsystem* sub, INT16 delta, int* remainder)
{
	const int scaled = delta * (int)sub->scaleDen + *remainder;
	*remainder = scaled % (int)sub->scaleNum;
	return scaled / (int)sub->scaleNum;
}
#endif

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                         UINT16 flags, UINT16 x, UINT16 y)
{
#ifdef WITH_XTEST
	if (x11_changing(subsystem) &&
	    (flags & (PTR_FLAGS_MOVE | PTR_FLAGS_DOWN | PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)))
		return TRUE;
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	unsigned int button = 0;
	BOOL down = FALSE;
	rdpShadowServer* server = nullptr;
	rdpShadowSurface* surface = nullptr;

	if (!subsystem || !client)
		return FALSE;

	server = subsystem->server;

	if (!server)
		return FALSE;

	surface = server->surface;

	if (!surface)
		return FALSE;

	int rootX = 0;
	int rootY = 0;
	XLockDisplay(x11->display);
	const BOOL inside = x11_shadow_root_point(x11, surface, x, y, &rootX, &rootY);
	if (inside)
		x11->lastMouseClient = client;
	XTestGrabControl(x11->display, True);

	/* Wheel coordinates are unused in the RDP mouse PDU. */
	if (flags & PTR_FLAGS_WHEEL)
	{
		BOOL negative = FALSE;

		if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
			negative = TRUE;

		button = (negative) ? 5 : 4;
		XTestFakeButtonEvent(x11->display, button, True, (unsigned long)CurrentTime);
		XTestFakeButtonEvent(x11->display, button, False, (unsigned long)CurrentTime);
	}
	else if (flags & PTR_FLAGS_HWHEEL)
	{
		BOOL negative = FALSE;

		if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
			negative = TRUE;

		button = (negative) ? 7 : 6;
		XTestFakeButtonEvent(x11->display, button, True, (unsigned long)CurrentTime);
		XTestFakeButtonEvent(x11->display, button, False, (unsigned long)CurrentTime);
	}
	else
	{
		/* A touch client may send button coordinates without a preceding move. */
		if (inside &&
		    (flags & (PTR_FLAGS_MOVE | PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3)))
			XTestFakeMotionEvent(x11->display, 0, rootX, rootY, CurrentTime);

		if (flags & PTR_FLAGS_BUTTON1)
			button = 1;
		else if (flags & PTR_FLAGS_BUTTON2)
			button = 3;
		else if (flags & PTR_FLAGS_BUTTON3)
			button = 2;

		if (flags & PTR_FLAGS_DOWN)
			down = TRUE;

		x11_shadow_button(x11, button, down, inside);
	}

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "MouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_rel_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                             UINT16 flags, INT16 xDelta, INT16 yDelta)
{
#ifdef WITH_XTEST
	if (x11_changing(subsystem) &&
	    (flags & (PTR_FLAGS_MOVE | PTR_FLAGS_DOWN | PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)))
		return TRUE;
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	WINPR_ASSERT(x11);

	unsigned int button = 0;
	BOOL down = FALSE;

	if (!subsystem || !client)
		return FALSE;

	rdpShadowServer* server = subsystem->server;

	if (!server)
		return FALSE;

	rdpShadowSurface* surface = server->surface;

	if (!surface)
		return FALSE;

	XLockDisplay(x11->display);
	x11->lastMouseClient = client;
	XTestGrabControl(x11->display, True);

	if (flags & PTR_FLAGS_MOVE)
	{
		const int dx = x11_shadow_root_delta(x11, xDelta, &x11->deltaRemainderX);
		const int dy = x11_shadow_root_delta(x11, yDelta, &x11->deltaRemainderY);
		XTestFakeRelativeMotionEvent(x11->display, dx, dy, 0);
	}

	if (flags & PTR_FLAGS_BUTTON1)
		button = 1;
	else if (flags & PTR_FLAGS_BUTTON2)
		button = 3;
	else if (flags & PTR_FLAGS_BUTTON3)
		button = 2;
	else if (flags & PTR_XFLAGS_BUTTON1)
		button = 4;
	else if (flags & PTR_XFLAGS_BUTTON2)
		button = 5;

	if (flags & PTR_FLAGS_DOWN)
		down = TRUE;

	x11_shadow_button(x11, button, down, TRUE);

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "RelMouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_extended_mouse_event(rdpShadowSubsystem* subsystem,
                                                  rdpShadowClient* client, UINT16 flags, UINT16 x,
                                                  UINT16 y)
{
#ifdef WITH_XTEST
	if (x11_changing(subsystem) &&
	    (flags & (PTR_FLAGS_MOVE | PTR_FLAGS_DOWN | PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)))
		return TRUE;
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	UINT button = 0;
	BOOL down = FALSE;
	rdpShadowServer* server = nullptr;
	rdpShadowSurface* surface = nullptr;

	if (!subsystem || !client)
		return FALSE;

	server = subsystem->server;

	if (!server)
		return FALSE;

	surface = server->surface;

	if (!surface)
		return FALSE;

	int rootX = 0;
	int rootY = 0;
	XLockDisplay(x11->display);
	const BOOL inside = x11_shadow_root_point(x11, surface, x, y, &rootX, &rootY);
	if (inside)
		x11->lastMouseClient = client;
	XTestGrabControl(x11->display, True);
	if (inside)
		XTestFakeMotionEvent(x11->display, 0, rootX, rootY, CurrentTime);

	if (flags & PTR_XFLAGS_BUTTON1)
		button = 8;
	else if (flags & PTR_XFLAGS_BUTTON2)
		button = 9;

	if (flags & PTR_XFLAGS_DOWN)
		down = TRUE;

	x11_shadow_button(x11, button, down, inside);

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "ExtendedMouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

static void x11_shadow_message_free(UINT32 id, SHADOW_MSG_OUT* msg)
{
	switch (id)
	{
		case SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID:
			free(msg);
			break;

		case SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID:
			free(((SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg)->xorMaskData);
			free(((SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg)->andMaskData);
			free(msg);
			break;

		default:
			WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", id);
			free(msg);
			break;
	}
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pointer_position_update(x11ShadowSubsystem* subsystem)
{
	UINT32 msgId = SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID;
	rdpShadowServer* server = nullptr;
	SHADOW_MSG_OUT_POINTER_POSITION_UPDATE templateMsg = WINPR_C_ARRAY_INIT;
	int count = 0;

	if (!subsystem || !subsystem->common.server || !subsystem->common.server->clients)
		return -1;

	templateMsg.xPos = subsystem->common.pointerX;
	templateMsg.yPos = subsystem->common.pointerY;
	templateMsg.common.Free = x11_shadow_message_free;
	server = subsystem->common.server;
	ArrayList_Lock(server->clients);

	for (size_t index = 0; index < ArrayList_Count(server->clients); index++)
	{
		SHADOW_MSG_OUT_POINTER_POSITION_UPDATE* msg = nullptr;
		rdpShadowClient* client = (rdpShadowClient*)ArrayList_GetItem(server->clients, index);

		/* Skip the client which send us the latest mouse event */
		if (client == subsystem->lastMouseClient)
			continue;

		msg = malloc(sizeof(templateMsg));

		if (!msg)
		{
			count = -1;
			break;
		}

		memcpy(msg, &templateMsg, sizeof(templateMsg));

		if (shadow_client_post_msg(client, nullptr, msgId, (SHADOW_MSG_OUT*)msg, nullptr))
			count++;
	}

	ArrayList_Unlock(server->clients);
	return count;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pointer_alpha_update(x11ShadowSubsystem* subsystem)
{
	UINT32 msgId = SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID;
	SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* msg = (SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)calloc(
	    1, sizeof(SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE));

	if (!msg)
		return -1;

	msg->xHot = subsystem->cursorHotX;
	msg->yHot = subsystem->cursorHotY;
	msg->width = subsystem->cursorWidth;
	msg->height = subsystem->cursorHeight;

	if (shadow_subsystem_pointer_convert_alpha_pointer_data_to_format(
	        subsystem->cursorPixels, subsystem->format, TRUE, msg->width, msg->height, msg) < 0)
	{
		free(msg);
		return -1;
	}

	msg->common.Free = x11_shadow_message_free;
	const int count = shadow_client_boardcast_msg(subsystem->common.server, nullptr, msgId,
	                                              (SHADOW_MSG_OUT*)msg, nullptr);
	if (count < 0)
		return -1;
	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_query_cursor(x11ShadowSubsystem* subsystem, BOOL getImage)
{
	int x = 0;
	int y = 0;
	const BOOL wasVisible = subsystem->cursorOnMonitor && subsystem->cursorInk.right;
	rdpShadowServer* server = nullptr;
	rdpShadowSurface* surface = nullptr;
	server = subsystem->common.server;
	surface = server->surface;

	if (getImage)
	{
#ifdef WITH_XFIXES
		UINT32* pDstPixel = nullptr;
		XFixesCursorImage* ci = nullptr;
		XLockDisplay(subsystem->display);
		ci = XFixesGetCursorImage(subsystem->display);
		XUnlockDisplay(subsystem->display);

		if (!ci)
			return -1;

		x = ci->x;
		y = ci->y;

		if (ci->width > subsystem->cursorMaxWidth || ci->height > subsystem->cursorMaxHeight)
		{
			XFree(ci);
			return 0;
		}

		subsystem->cursorHotX = ci->xhot;
		subsystem->cursorHotY = ci->yhot;
		subsystem->cursorWidth = ci->width;
		subsystem->cursorHeight = ci->height;
		subsystem->cursorId = ci->cursor_serial;
		pDstPixel = WINPR_PACKED_ALIGN_CAST(UINT32*, subsystem->cursorPixels);

		/* Measure once per shape. A theme can leave most of the sprite
		 * transparent or supply a completely invisible pointer. */
		RECTANGLE_16 ink = { ci->width, ci->height, 0, 0 };
		for (UINT16 row = 0; row < ci->height; row++)
		{
			for (UINT16 col = 0; col < ci->width; col++)
			{
				/* XFixesCursorImage.pixels is unsigned long, possibly 8 bytes. */
				const UINT32 pixel = (UINT32)ci->pixels[row * ci->width + col];
				*pDstPixel++ = pixel;
				if (subsystem->overlayCursor && (pixel >> 24))
				{
					ink.left = MIN(ink.left, col);
					ink.top = MIN(ink.top, row);
					ink.right = MAX(ink.right, (UINT16)(col + 1));
					ink.bottom = (UINT16)(row + 1);
				}
			}
		}
		subsystem->cursorInk = ink;

		XFree(ci);
		if (!subsystem->overlayCursor && x11_shadow_pointer_alpha_update(subsystem) < 0)
			return -1;
#endif
	}
	else
	{
		UINT32 mask = 0;
		int win_x = 0;
		int win_y = 0;
		int root_x = 0;
		int root_y = 0;
		Window root = 0;
		Window child = 0;
		XLockDisplay(subsystem->display);

		if (!XQueryPointer(subsystem->display, subsystem->root_window, &root, &child, &root_x,
		                   &root_y, &win_x, &win_y, &mask))
		{
			XUnlockDisplay(subsystem->display);
			return -1;
		}

		XUnlockDisplay(subsystem->display);
		x = root_x;
		y = root_y;
	}

	/* Convert to offset based on current surface */
	if (surface)
	{
		const RECTANGLE_16* rect = &subsystem->content;
		const int num = (int)subsystem->scaleNum;
		const int den = (int)subsystem->scaleDen;
		subsystem->cursorOnMonitor = x >= surface->x && y >= surface->y &&
		                             x - surface->x < (rect->right - rect->left) * den / num &&
		                             y - surface->y < (rect->bottom - rect->top) * den / num;
		x = rect->left + MAX(0, x - surface->x) * num / den;
		y = rect->top + MAX(0, y - surface->y) * num / den;
		x = MIN(x, rect->right - 1);
		y = MIN(y, rect->bottom - 1);
	}

	const BOOL moved =
	    (x != (INT64)subsystem->common.pointerX) || (y != (INT64)subsystem->common.pointerY);
	const BOOL visible = subsystem->cursorOnMonitor && subsystem->cursorInk.right;
	if (subsystem->overlayCursor && (wasVisible != visible || (visible && (moved || getImage))))
		subsystem->cursorGeneration++;
	if (moved)
	{
		subsystem->common.pointerX = (UINT32)MAX(0, x);
		subsystem->common.pointerY = (UINT32)MAX(0, y);
		return subsystem->overlayCursor ? 1 : x11_shadow_pointer_position_update(subsystem);
	}

	return 1;
}

/* Use the same scaled hotspot and clipping as x11_shadow_overlay_cursor.
 * A sprite overhanging a monitor edge must never wrap into the next row. */
static RECTANGLE_16 x11_cursor_bounds(const x11ShadowSubsystem* sub)
{
	if (!sub->overlayCursor || !sub->cursorOnMonitor || !sub->cursorInk.right)
		return (RECTANGLE_16){ 0 };
	const INT64 x = (INT64)sub->common.pointerX - sub->cursorHotX;
	const INT64 y = (INT64)sub->common.pointerY - sub->cursorHotY;
	const INT64 left = MAX(x + sub->cursorInk.left, sub->content.left);
	const INT64 top = MAX(y + sub->cursorInk.top, sub->content.top);
	const INT64 right = MIN(x + sub->cursorInk.right, sub->content.right);
	const INT64 bottom = MIN(y + sub->cursorInk.bottom, sub->content.bottom);
	if (right <= left || bottom <= top)
		return (RECTANGLE_16){ 0 };
	return (RECTANGLE_16){ (UINT16)left, (UINT16)top, (UINT16)right, (UINT16)bottom };
}

/* XQueryPointer and XSync can leave events in Xlib after draining the
 * socket. Check that queue before each capture, even without fd readiness.
 * Bound each batch so a busy root window cannot starve the capture loop. */
WINPR_ATTR_NODISCARD
static BOOL x11_shadow_drain_events(x11ShadowSubsystem* sub, BOOL readable)
{
	BOOL cursorChanged = FALSE;
	XLockDisplay(sub->display);
	for (unsigned i = 0; i < 128; i++)
	{
		if (XEventsQueued(sub->display, QueuedAlready) <= 0)
		{
			if (!readable || XEventsQueued(sub->display, QueuedAfterReading) <= 0)
				break;
			readable = FALSE;
		}
		/* Hold the display lock from the check through removal so that
		 * XNextEvent never waits for another event. */
		XEvent event;
		XNextEvent(sub->display, &event);
#ifdef WITH_SHADOW_XRANDR
		if (sub->randrEvents && (event.type == sub->randrEvents + RRNotify ||
		                         event.type == sub->randrEvents + RRScreenChangeNotify))
		{
			if (event.type == sub->randrEvents + RRScreenChangeNotify)
				XRRUpdateConfiguration(&event);
			sub->verifyAfter = 0;
		}
#endif
#ifdef WITH_XFIXES
		if (sub->use_xfixes && event.type == sub->xfixes_cursor_notify_event)
			cursorChanged = TRUE;
#endif
	}
	XUnlockDisplay(sub->display);

	/* Query the latest shape once, outside the event queue lock. */
	if (!cursorChanged)
		return TRUE;
#ifdef WITH_SHADOW_XRANDR
	EnterCriticalSection(&sub->layoutLock);
#endif
	const BOOL ok = x11_shadow_query_cursor(sub, TRUE) >= 0;
#ifdef WITH_SHADOW_XRANDR
	LeaveCriticalSection(&sub->layoutLock);
#endif
	return ok;
}

/* Blend into the converted, private capture before dirty detection. This
 * invalidates both the previous and new cursor locations on a static desktop.
 * XFixes returns premultiplied ARGB. The RGB30 path is little-endian BGRA. */
static void x11_shadow_overlay_cursor(const x11ShadowSubsystem* sub, BYTE* data, size_t stride,
                                      UINT32 width, UINT32 height, UINT32 padX, UINT32 padY)
{
	if (!sub->overlayCursor || !sub->cursorOnMonitor)
		return;
	const INT64 left = (INT64)sub->common.pointerX - padX - sub->cursorHotX;
	const INT64 top = (INT64)sub->common.pointerY - padY - sub->cursorHotY;
	if (top >= height || top + sub->cursorHeight <= 0)
		return;
	for (UINT32 y = 0; y < sub->cursorHeight; y++)
	{
		if (top + y < 0 || top + y >= height)
			continue;
		BYTE* row = data + (size_t)(top + y) * stride;
		for (UINT32 x = 0; x < sub->cursorWidth; x++)
		{
			if (left + x < 0 || left + x >= width)
				continue;
			const BYTE* src = sub->cursorPixels + ((size_t)y * sub->cursorWidth + x) * 4;
			if (!src[3])
				continue;
			BYTE* dst = row + (size_t)(left + x) * 4;
			for (size_t k = 0; k < 3; k++)
			{
				const int value = src[k] + (dst[k] * (255 - src[3]) + 127) / 255;
				dst[k] = (BYTE)MIN(255, value);
			}
			dst[3] = 255;
		}
	}
}

/* Add bars only. Round the total padding to a multiple of four so that a
 * centred picture also begins on a 4:2:0 chroma boundary. Limit the padded
 * desktop to 8192 pixels per axis and 16 megapixels overall. */
static BOOL x11_shadow_pad_aspect(const char* aspect, UINT32* width, UINT32* height)
{
	char* end = nullptr;
	const unsigned long w = strtoul(aspect, &end, 10);
	if (!w || w > UINT16_MAX || *end != 'x')
		return FALSE;
	const unsigned long h = strtoul(end + 1, &end, 10);
	if (!h || h > UINT16_MAX || *end)
		return FALSE;

	UINT64 paddedWidth = *width;
	UINT64 paddedHeight = *height;
	const UINT64 x = paddedWidth * h;
	const UINT64 y = paddedHeight * w;
	if (x > y)
		paddedHeight += 4 * ((x - y + 2 * w) / (4 * w));
	else
		paddedWidth += 4 * ((y - x + 2 * h) / (4 * h));

	if (paddedWidth > 8192 || paddedHeight > 8192 || paddedWidth * paddedHeight > 16777216)
		return FALSE;
	*width = (UINT32)paddedWidth;
	*height = (UINT32)paddedHeight;
	return TRUE;
}

/* Keep origins in root coordinates for XGetImage and XTest. Only the
 * selected surface dimensions are in remote pixels. */
static BOOL x11_shadow_set_geometry(x11ShadowSubsystem* subsystem)
{
	const UINT32 index = subsystem->common.selectedMonitor;
	if (index >= subsystem->common.numMonitors)
		return FALSE;
	MONITOR_DEF* monitor = &subsystem->common.monitors[index];
	const INT32 width = monitor->right - monitor->left + 1;
	const INT32 height = monitor->bottom - monitor->top + 1;
	if (width < 1 || height < 1 || width > UINT16_MAX || height > UINT16_MAX)
		return FALSE;

	UINT32 num = 1;
	UINT32 den = 1;
	const char* scale = getenv("FREERDP_SHADOW_SCALE");
	const char* half = getenv("FREERDP_SHADOW_HALF");
	const char* aspect = getenv("FREERDP_SHADOW_ASPECT");
	const BOOL dynamic = subsystem->canvasWidth != 0;
	if (!dynamic && subsystem->depth == 30)
	{
		if (scale && strcmp(scale, "2/3") == 0)
		{
			num = 2;
			den = 3;
		}
		else if (half && strcmp(half, "1") == 0)
			den = 2;
		if ((width % den) || (height % den))
		{
			WLog_WARN(TAG, "Monitor is not divisible by %" PRIu32 ", using native resolution", den);
			num = den = 1;
		}
	}

	const UINT32 contentWidth = (UINT32)width * num / den;
	const UINT32 contentHeight = (UINT32)height * num / den;
	UINT32 remoteWidth = contentWidth;
	UINT32 remoteHeight = contentHeight;
	if (dynamic)
	{
		/* Keep native pixels, damage, cursor and input on the same grid.
		 * Only the unused edge of an aligned RandR timing needs padding. */
		remoteWidth = subsystem->canvasWidth;
		remoteHeight = subsystem->canvasHeight;
		if (remoteWidth < contentWidth || remoteHeight < contentHeight ||
		    remoteWidth - contentWidth + (remoteHeight - contentHeight) >= 8 ||
		    (remoteWidth != contentWidth && remoteHeight != contentHeight))
			return FALSE;
	}
	else if (aspect && *aspect && !x11_shadow_pad_aspect(aspect, &remoteWidth, &remoteHeight))
		WLog_WARN(TAG, "Ignoring invalid or oversized FREERDP_SHADOW_ASPECT");

	RECTANGLE_16* rect = &subsystem->content;
	rect->left = (UINT16)((remoteWidth - contentWidth) / 2);
	rect->top = (UINT16)((remoteHeight - contentHeight) / 2);
	rect->right = (UINT16)(rect->left + contentWidth);
	rect->bottom = (UINT16)(rect->top + contentHeight);
	subsystem->common.captureContent = *rect;
	subsystem->scaleNum = num;
	subsystem->scaleDen = den;
	subsystem->deltaRemainderX = 0;
	subsystem->deltaRemainderY = 0;
	subsystem->refreshSurface = TRUE;
	subsystem->common.captureWidth = subsystem->common.logicalWidth = (UINT32)width;
	subsystem->common.captureHeight = subsystem->common.logicalHeight = (UINT32)height;
	monitor->right = monitor->left + (INT32)remoteWidth - 1;
	monitor->bottom = monitor->top + (INT32)remoteHeight - 1;
	WLog_INFO(TAG,
	          "Remote surface %" PRIu32 "x%" PRIu32 ", content %" PRIu32 "x%" PRIu32 " at %" PRIu16
	          ",%" PRIu16,
	          remoteWidth, remoteHeight, contentWidth, contentHeight, rect->left, rect->top);
	return TRUE;
}

/* Box-filter four 10-bit samples into one 8-bit channel. Pack the
 * components with guard bits so summing cannot carry across channels. */
static inline UINT64 x11_unpack_rgb30(UINT32 v)
{
	return ((UINT64)(v & 0x3ff00000U) << 12) | ((UINT64)(v & 0xffc00U) << 6) | (v & 1023U);
}

static void x11_half_rgb30(XImage* image)
{
	for (int y = 0; y < image->height / 2; y++)
	{
		const size_t stride = (size_t)image->bytes_per_line;
		const UINT32* a = (const UINT32*)(image->data + 2ULL * y * stride);
		const UINT32* b = (const UINT32*)(image->data + (2ULL * y + 1) * stride);
		UINT32* dst = (UINT32*)(image->data + (size_t)y * stride);
		for (int x = 0; x < image->width / 2; x++)
		{
			const UINT64 sum = x11_unpack_rgb30(a[2 * x]) + x11_unpack_rgb30(a[2 * x + 1]) +
			                   x11_unpack_rgb30(b[2 * x]) + x11_unpack_rgb30(b[2 * x + 1]);
			dst[x] = 0xff000000U | (UINT32)((sum >> 20) & 0xff0000U) |
			         (UINT32)((sum >> 12) & 0xff00U) | (UINT32)((sum >> 4) & 0xffU);
		}
	}
}

/* The overlap of a 3-to-2 area filter is 2:1 then 1:2 on each axis.
 * Each lane holds at most 9*1023. Divide by 9*4 for the weighted average
 * and 10-to-8-bit conversion in one step. */
static inline UINT32 x11_pack_rgb30_area(UINT64 sum)
{
	const UINT32 r = (UINT32)(sum >> 32) / 36;
	const UINT32 g = (UINT32)((sum >> 16) & 0xffffU) / 36;
	const UINT32 b = (UINT32)(sum & 0xffffU) / 36;
	return 0xff000000U | (r << 16) | (g << 8) | b;
}

static void x11_two_thirds_rgb30(XImage* image)
{
	const size_t stride = (size_t)image->bytes_per_line;
	for (int y = 0; y < image->height / 3; y++)
	{
		const UINT32* a = (const UINT32*)(image->data + 3ULL * y * stride);
		const UINT32* b = (const UINT32*)(image->data + (3ULL * y + 1) * stride);
		const UINT32* c = (const UINT32*)(image->data + (3ULL * y + 2) * stride);
		UINT32* top = (UINT32*)(image->data + 2ULL * y * stride);
		UINT32* bottom = (UINT32*)(image->data + (2ULL * y + 1) * stride);
		for (int x = 0; x < image->width / 3; x++)
		{
			/* Load all nine pixels before writing: the first rows overlap. */
			const UINT64 am = x11_unpack_rgb30(a[3 * x + 1]);
			const UINT64 bm = x11_unpack_rgb30(b[3 * x + 1]);
			const UINT64 cm = x11_unpack_rgb30(c[3 * x + 1]);
			const UINT64 al = 2 * x11_unpack_rgb30(a[3 * x]) + am;
			const UINT64 ar = 2 * x11_unpack_rgb30(a[3 * x + 2]) + am;
			const UINT64 bl = 2 * x11_unpack_rgb30(b[3 * x]) + bm;
			const UINT64 br = 2 * x11_unpack_rgb30(b[3 * x + 2]) + bm;
			const UINT64 cl = 2 * x11_unpack_rgb30(c[3 * x]) + cm;
			const UINT64 cr = 2 * x11_unpack_rgb30(c[3 * x + 2]) + cm;
			top[2 * x] = x11_pack_rgb30_area(2 * al + bl);
			top[2 * x + 1] = x11_pack_rgb30_area(2 * ar + br);
			bottom[2 * x] = x11_pack_rgb30_area(2 * cl + bl);
			bottom[2 * x + 1] = x11_pack_rgb30_area(2 * cr + br);
		}
	}
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_check_resize(x11ShadowSubsystem* subsystem)
{
	XWindowAttributes attr;
	XLockDisplay(subsystem->display);
	const Status queried = XGetWindowAttributes(subsystem->display, subsystem->root_window, &attr);
	XUnlockDisplay(subsystem->display);
	if (!queried || attr.width < 1 || attr.height < 1)
		return FALSE;

	if (attr.width != (INT64)subsystem->width || attr.height != (INT64)subsystem->height)
	{
		MONITOR_DEF* virtualScreen = &(subsystem->common.virtualScreen);

		/* Screen size changed. Refresh monitor definitions and trigger screen resize */
		subsystem->common.numMonitors = x11_shadow_enum_monitors(subsystem->common.monitors, 16);
#ifdef WITH_SHADOW_XRANDR
		/* Xinerama enumeration order can change when the primary is
		 * resized. Match the selected, verified RandR rectangle. */
		if (subsystem->pinned.w)
		{
			const X11Box p = subsystem->pinned;
			UINT32 match = UINT32_MAX;
			for (UINT32 i = 0; i < subsystem->common.numMonitors; i++)
			{
				const MONITOR_DEF* m = &subsystem->common.monitors[i];
				if (m->left == p.x && m->top == p.y && m->right + 1 == p.x + p.w &&
				    m->bottom + 1 == p.y + p.h)
				{
					if (match != UINT32_MAX)
						return FALSE;
					match = i;
				}
			}
			if (match == UINT32_MAX)
				return FALSE;
			subsystem->common.selectedMonitor = match;
		}
#endif
		rdpShadowServer* server = subsystem->common.server;
		EnterCriticalSection(&server->lock);
		subsystem->inputGeometry = (ShadowTouchGeometry){ 0 };
		LeaveCriticalSection(&server->lock);
		XLockDisplay(subsystem->display);
		EnterCriticalSection(&server->surface->lock);
		EnterCriticalSection(&server->lobby->lock);
		const BOOL resized = x11_shadow_set_geometry(subsystem) &&
		                     x11_shadow_update_virtual_screen(subsystem) &&
		                     shadow_screen_resize(server->screen);
		if (resized)
		{
			/* realloc can leave the old picture in the new black bars. */
			rdpShadowSurface* surface = server->surface;
			memset(surface->data, 0, (size_t)surface->scanline * surface->height);
			region16_clear(&surface->invalidRegion);
		}
		LeaveCriticalSection(&server->lobby->lock);
		LeaveCriticalSection(&server->surface->lock);
		XUnlockDisplay(subsystem->display);
		if (!resized)
		{
			/* Retry even if X switches back to the previous size. */
			subsystem->width = 0;
			subsystem->height = 0;
			return FALSE;
		}

		WINPR_ASSERT(attr.width > 0);
		WINPR_ASSERT(attr.height > 0);

		subsystem->width = (UINT32)attr.width;
		subsystem->height = (UINT32)attr.height;
		x11_publish_input_geometry(subsystem);

		virtualScreen->left = 0;
		virtualScreen->top = 0;
		virtualScreen->right = attr.width - 1;
		virtualScreen->bottom = attr.height - 1;
		virtualScreen->flags = 1;
	}

	return TRUE;
}

#ifdef WITH_SHADOW_XRANDR
/* Only one dynamic client may own a desktop. The capture thread must not
 * publish any intermediate RandR dimensions or half-reflowed windows. */
static void x11_set_changing(x11ShadowSubsystem* sub, LONG value)
{
	const LONG previous = InterlockedExchange(&sub->changing, value);
	WINPR_UNUSED(previous);
}

static BOOL x11_transition(rdpShadowSubsystem* common, UINT32 width, UINT32 height, BOOL restore)
{
	x11ShadowSubsystem* sub = (x11ShadowSubsystem*)common;
	if (!restore && (common->useVirtualScreen || common->selectedMonitor >= common->numMonitors ||
	                 width > 8192 || height > 8192))
		return FALSE;
	x11_set_changing(sub, 1);
	EnterCriticalSection(&sub->layoutLock);
	XLockDisplay(sub->display);
	X11Box verified = { 0 };
	BOOL ok = FALSE;
	if (restore)
		ok = x11_layout_restore(sub->display, &sub->lease, &verified);
	else
	{
		const MONITOR_DEF* m = &common->monitors[common->selectedMonitor];
		const X11Box selected = { m->left, m->top, (int)common->captureWidth,
			                      (int)common->captureHeight };
		ok = x11_layout_resize(sub->display, &sub->lease, selected, (int)width, (int)height,
		                       &verified);
	}
	if (!ok)
		WLog_WARN(TAG, "Dynamic display %s failed: %s", restore ? "restoration" : "resize",
		          x11_layout_error());
	if (ok && verified.w)
	{
		sub->canvasWidth = restore ? 0 : width;
		sub->canvasHeight = restore ? 0 : height;
		sub->pinned = verified;
		sub->width = 0; /* A resize can leave the root dimensions unchanged. */
		ok = x11_shadow_check_resize(sub);
		if (!ok)
			WLog_WARN(TAG, "Cannot prepare the verified %dx%d X11 surface at %d,%d", verified.w,
			          verified.h, verified.x, verified.y);
		if (restore)
			sub->pinned = (X11Box){ 0 };
		sub->verifyAfter = 0;
		sub->cursorId = 0;
	}
	sub->layoutBlocked = !ok;
	XUnlockDisplay(sub->display);
	LeaveCriticalSection(&sub->layoutLock);
	if (ok)
		x11_set_changing(sub, 0);
	return ok;
}

static BOOL x11_resize(rdpShadowSubsystem* sub, UINT32 width, UINT32 height)
{
	return x11_transition(sub, width, height, FALSE);
}

static BOOL x11_restore(rdpShadowSubsystem* sub)
{
	return x11_transition(sub, 0, 0, TRUE);
}

static BOOL x11_validate_head(x11ShadowSubsystem* sub)
{
	if (sub->layoutBlocked)
		return FALSE;
	if (!sub->lease)
		return TRUE;
	/* Other Xlib calls can drain the socket into the event queue. Check
	 * those RandR notifications before capturing the next frame too. */
	XEvent event;
	while (XCheckTypedEvent(sub->display, sub->randrEvents + RRScreenChangeNotify, &event))
	{
		XRRUpdateConfiguration(&event);
		sub->verifyAfter = 0;
	}
	while (XCheckTypedEvent(sub->display, sub->randrEvents + RRNotify, &event))
		sub->verifyAfter = 0;
	const UINT64 now = GetTickCount64();
	if (now < sub->verifyAfter)
		return TRUE;
	sub->verifyAfter = now + 1000;
	if (x11_layout_matches(sub->display, sub->lease))
		return TRUE;
	sub->layoutBlocked = TRUE;
	x11_set_changing(sub, 1);
	WLog_ERR(TAG, "Dynamic monitor layout changed outside Console RDP, stopping capture");
	if (!shadow_client_boardcast_quit(sub->common.server, 0))
		WLog_WARN(TAG, "Failed to stop the disconnected monitor subscription");
	return FALSE;
}
#endif

BOOL x11_dynamic_recover(void)
{
#ifdef WITH_SHADOW_XRANDR
	return x11_layout_recover();
#else
	return TRUE;
#endif
}

WINPR_ATTR_NODISCARD
static int x11_shadow_error_handler_for_capture(Display* display, XErrorEvent* event)
{
	char msg[256];
	XGetErrorText(display, event->error_code, (char*)&msg, sizeof(msg));
	WLog_ERR(TAG, "X11 error: %s Error code: %x, request code: %x, minor code: %x", msg,
	         event->error_code, event->request_code, event->minor_code);

	/* A display resize or rejected MIT-SHM request can occur mid-frame. */

	return 0;
}

/* Use a private, synchronously filled MIT-SHM image. Unlike a shared
 * pixmap, the X server cannot race the in-place RGB30 conversion. */
static void x11_shadow_release_image(x11ShadowSubsystem* sub)
{
	if (!sub->fb_image)
		return;
	XShmDetach(sub->display, &sub->fb_shm_info);
	XSync(sub->display, False);
	shmdt(sub->fb_shm_info.shmaddr);
	sub->fb_image->data = nullptr;
	XDestroyImage(sub->fb_image);
	sub->fb_image = nullptr;
}

static BOOL x11_shadow_alloc_image(x11ShadowSubsystem* sub, UINT32 width, UINT32 height)
{
	XShmSegmentInfo* info = &sub->fb_shm_info;
	XImage* image = XShmCreateImage(sub->display, sub->visual, sub->depth, ZPixmap, nullptr, info,
	                                width, height);
	if (!image)
		return FALSE;
	info->readOnly = False;
	info->shmid = shmget(IPC_PRIVATE, (size_t)image->bytes_per_line * height, IPC_CREAT | 0600);
	if (info->shmid < 0)
		goto fail;
	info->shmaddr = shmat(info->shmid, nullptr, 0);
	if (info->shmaddr == (char*)-1)
	{
		shmctl(info->shmid, IPC_RMID, nullptr);
		goto fail;
	}
	image->data = info->shmaddr;
	const Bool attached = XShmAttach(sub->display, info);
	XSync(sub->display, False);
	shmctl(info->shmid, IPC_RMID, nullptr);
	if (!attached)
	{
		shmdt(info->shmaddr);
		image->data = nullptr;
		goto fail;
	}
	sub->fb_image = image;
	return TRUE;
fail:
	XDestroyImage(image);
	return FALSE;
}

static XImage* x11_shadow_read_image(x11ShadowSubsystem* sub, const rdpShadowSurface* surface)
{
	const UINT32 width = (sub->content.right - sub->content.left) * sub->scaleDen / sub->scaleNum;
	const UINT32 height = (sub->content.bottom - sub->content.top) * sub->scaleDen / sub->scaleNum;
	if (sub->use_xshm)
	{
		if (sub->fb_image &&
		    ((UINT32)sub->fb_image->width != width || (UINT32)sub->fb_image->height != height))
			x11_shadow_release_image(sub);
		if ((sub->fb_image || x11_shadow_alloc_image(sub, width, height)) &&
		    XShmGetImage(sub->display, sub->root_window, sub->fb_image, surface->x, surface->y,
		                 AllPlanes))
			return sub->fb_image;
		x11_shadow_release_image(sub);
		sub->use_xshm = FALSE;
		WLog_WARN(TAG, "MIT-SHM unavailable, falling back to XGetImage");
	}
	return XGetImage(sub->display, sub->root_window, surface->x, surface->y, width, height,
	                 AllPlanes, ZPixmap);
}

typedef struct
{
	x11ShadowSubsystem* sub;
	rdpShadowSurface* surface;
	const XImage* image;
	UINT32 start;
	UINT32 end;
	RECTANGLE_16 changed;
	UINT64 queueNs;
} x11CaptureBand;

/* Convert, compare and commit in cache-sized rows. The capture thread
 * holds the surface lock and joins every disjoint band before publishing. */
static void CALLBACK x11_shadow_convert_band(WINPR_ATTR_UNUSED PTP_CALLBACK_INSTANCE instance,
                                             void* context, WINPR_ATTR_UNUSED PTP_WORK work)
{
	x11CaptureBand* band = context;
	if (band->queueNs)
	{
		const UINT64 now = winpr_GetTickCount64NS();
		band->queueNs = now > band->queueNs ? now - band->queueNs : 0;
	}
	x11ShadowSubsystem* sub = band->sub;
	rdpShadowSurface* surface = band->surface;
	const XImage* image = band->image;
	const RECTANGLE_16* r = &sub->content;
	const UINT32 width = r->right - r->left;
	UINT32 row[4096];
	UINT32 x0 = width;
	UINT32 x1 = 0;
	UINT32 y0 = band->end;
	UINT32 y1 = 0;
	for (UINT32 y = band->start; y < band->end; y++)
	{
		const UINT32* src = (const UINT32*)(image->data + (size_t)y * image->bytes_per_line);
		UINT32* dst = (UINT32*)(surface->data + (size_t)(y + r->top) * surface->scanline) + r->left;
		for (UINT32 x = 0; x < width; x++)
		{
			const UINT32 v = src[x];
			row[x] =
			    0xff000000u | ((v >> 6) & 0xff0000u) | ((v >> 4) & 0xff00u) | ((v >> 2) & 0xffu);
		}
		x11_shadow_overlay_cursor(sub, (BYTE*)row, sizeof(row), width, 1, r->left, r->top + y);
		if (memcmp(row, dst, width * sizeof(UINT32)) == 0)
			continue;

		/* Only search outside the bounds already known to have changed. */
		UINT32 left = 0;
		UINT32 right = width;
		while (left + 16 <= x0 && !memcmp(row + left, dst + left, 64))
			left += 16;
		while (right >= MAX(x1, left) + 16 && !memcmp(row + right - 16, dst + right - 16, 64))
			right -= 16;
		memcpy(dst + left, row + left, (right - left) * sizeof(UINT32));
		x0 = MIN(x0, left);
		x1 = MAX(x1, right);
		y0 = MIN(y0, y);
		y1 = y + 1;
	}
	if (y1)
		band->changed = (RECTANGLE_16){ (UINT16)(x0 + r->left), (UINT16)(y0 + r->top),
			                            (UINT16)(x1 + r->left), (UINT16)(y1 + r->top) };
}

static int x11_shadow_update_native(x11ShadowSubsystem* sub, rdpShadowSurface* surface,
                                    const XImage* image, RECTANGLE_16* damage)
{
	const RECTANGLE_16* r = &sub->content;
	const UINT32 width = r->right - r->left;
	const UINT32 height = r->bottom - r->top;
	if (width != (UINT32)image->width || height != (UINT32)image->height || width > 4096 ||
	    r->right > surface->width || r->bottom > surface->height)
		return -1;

	x11CaptureBand bands[4] = WINPR_C_ARRAY_INIT;
	PTP_WORK work[ARRAYSIZE(bands)] = WINPR_C_ARRAY_INIT;
	/* The last band runs on this thread and counts towards the limit. */
	const UINT32 limit =
	    (height >= 1440 && width >= 2560) ? shadow_capture_workers(sub->common.server) : 1;
	const UINT32 count = limit ? MIN(limit, ARRAYSIZE(bands)) : ARRAYSIZE(bands);
	for (UINT32 i = 0; i < count; i++)
	{
		bands[i].sub = sub;
		bands[i].surface = surface;
		bands[i].image = image;
		bands[i].start = height * i / count;
		bands[i].end = height * (i + 1) / count;
		if (i + 1 < count)
			work[i] = CreateThreadpoolWork(x11_shadow_convert_band, &bands[i], nullptr);
		if (work[i])
		{
			if (limit)
				bands[i].queueNs = winpr_GetTickCount64NS();
			SubmitThreadpoolWork(work[i]);
		}
		else
			x11_shadow_convert_band(nullptr, &bands[i], nullptr);
	}
	for (UINT32 i = 0; i < count; i++)
	{
		if (work[i])
		{
			WaitForThreadpoolWorkCallbacks(work[i], FALSE);
			CloseThreadpoolWork(work[i]);
			if (limit)
				shadow_capture_worker_observed(sub->common.server, bands[i].queueNs);
		}
		const RECTANGLE_16* rect = &bands[i].changed;
		if (rect->bottom)
		{
			if (!damage->bottom)
				*damage = *rect;
			damage->bottom = rect->bottom;
			damage->left = MIN(damage->left, rect->left);
			damage->right = MAX(damage->right, rect->right);
		}
	}
	if (sub->refreshSurface)
		*damage = (RECTANGLE_16){ 0, 0, (UINT16)surface->width, (UINT16)surface->height };
	return damage->bottom ? 1 : 0;
}

/* Publish cursor and capture timestamp under the same lock as the pixels.
 * Deferred sends may sample the surface between capture and notification. */
static void x11_capture_metadata(const x11ShadowSubsystem* sub, rdpShadowSurface* surface,
                                 UINT64 captured)
{
	surface->capturedAt = captured;
	surface->cursorBounds = x11_cursor_bounds(sub);
	surface->cursorGeneration = sub->cursorGeneration;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_screen_grab_disp_locked(x11ShadowSubsystem* subsystem, XImage** ppimage,
                                              RECTANGLE_16* invalidRect, UINT64 captured)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(ppimage);
	WINPR_ASSERT(invalidRect);

	rdpShadowServer* server = subsystem->common.server;
	WINPR_ASSERT(server);

	rdpShadowSurface* surface = server->surface;
	WINPR_ASSERT(surface);

	int status = -1;

	{
		EnterCriticalSection(&surface->lock);
		XImage* image = x11_shadow_read_image(subsystem, surface);
		if (image && image->depth == 30)
		{
			/* Convert the private XImage before both comparison and encoding.
			 * Keep the most significant eight bits of each ten-bit component. */
			if (image->bits_per_pixel != 32)
			{
				if (image != subsystem->fb_image)
					XDestroyImage(image);
				image = nullptr;
			}
			else if (subsystem->scaleDen == 1 && image->width <= 4096)
			{
				*ppimage = image;
				status = x11_shadow_update_native(subsystem, surface, image, invalidRect);
				if (status > 0)
					x11_capture_metadata(subsystem, surface, captured);
				LeaveCriticalSection(&surface->lock);
				return status;
			}
			else if (subsystem->scaleDen == 2)
				x11_half_rgb30(image);
			else if (subsystem->scaleDen == 3)
				x11_two_thirds_rgb30(image);
			else
			{
				for (int y = 0; y < image->height; y++)
				{
					UINT32* row = (UINT32*)(image->data + (size_t)y * image->bytes_per_line);
					for (int x = 0; x < image->width; x++)
					{
						const UINT32 pixel = row[x];
						row[x] = 0xff000000u | ((pixel >> 6) & 0xff0000u) |
						         ((pixel >> 4) & 0xff00u) | ((pixel >> 2) & 0xffu);
					}
				}
			}
		}

		if (image)
		{
			const RECTANGLE_16* rect = &subsystem->content;
			const UINT32 contentWidth = rect->right - rect->left;
			const UINT32 contentHeight = rect->bottom - rect->top;
			x11_shadow_overlay_cursor(subsystem, (BYTE*)image->data, (size_t)image->bytes_per_line,
			                          contentWidth, contentHeight, rect->left, rect->top);
			if (subsystem->refreshSurface)
			{
				invalidRect->right = (UINT16)surface->width;
				invalidRect->bottom = (UINT16)surface->height;
				status = 1;
			}
			else
			{
				/* Compare only the picture. Converted RGB30 has a constant
				 * opaque X byte, so the fast BGRX memcmp is exact. */
				const BYTE* data =
				    surface->data + (size_t)rect->top * surface->scanline + (size_t)rect->left * 4;
				const UINT32 format = image->depth == 30 ? surface->format : subsystem->format;
				status = shadow_capture_compare_with_format(
				    data, surface->format, surface->scanline, contentWidth, contentHeight,
				    (BYTE*)image->data, format, (UINT32)image->bytes_per_line, invalidRect);
				if (status > 0)
				{
					invalidRect->left += rect->left;
					invalidRect->right += rect->left;
					invalidRect->top += rect->top;
					invalidRect->bottom += rect->top;
				}
			}
		}
		*ppimage = image;
		LeaveCriticalSection(&surface->lock);
	}

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_surface_update_invalid(rdpShadowSurface* surface,
                                              const RECTANGLE_16* invalidRect,
                                              const RECTANGLE_16* surfaceRect)
{
	WINPR_ASSERT(surface);
	WINPR_ASSERT(invalidRect);
	WINPR_ASSERT(surfaceRect);

	EnterCriticalSection(&surface->lock);
	const BOOL rc1 =
	    region16_union_rect(&(surface->invalidRegion), &(surface->invalidRegion), invalidRect);
	const BOOL rc2 =
	    region16_intersect_rect(&(surface->invalidRegion), &(surface->invalidRegion), surfaceRect);
	const BOOL empty = region16_is_empty(&(surface->invalidRegion));
	LeaveCriticalSection(&surface->lock);
	return !rc1 || !rc2 || empty;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_surface_update_contents(const x11ShadowSubsystem* sub,
                                               rdpShadowSurface* surface, const XImage* image,
                                               UINT64 captured)
{
	WINPR_ASSERT(surface);
	WINPR_ASSERT(image);

	EnterCriticalSection(&surface->lock);
	const RECTANGLE_16* content = &sub->content;
	const RECTANGLE_16* extents = region16_extents(&surface->invalidRegion);
	RECTANGLE_16 rect = WINPR_C_ARRAY_INIT;
	BOOL success = TRUE;
	if (rectangles_intersection(extents, content, &rect))
	{
		success = freerdp_image_copy_no_overlap(
		    surface->data, surface->format, surface->scanline, rect.left, rect.top,
		    rect.right - rect.left, rect.bottom - rect.top, (BYTE*)image->data,
		    image->depth == 30 ? surface->format : sub->format, (UINT32)image->bytes_per_line,
		    rect.left - content->left, rect.top - content->top, nullptr, FREERDP_FLIP_NONE);
		if (success)
			x11_capture_metadata(sub, surface, captured);
	}
	LeaveCriticalSection(&surface->lock);
	return success;
}

WINPR_ATTR_NODISCARD
static RECTANGLE_16 x11_focus_bounds(x11ShadowSubsystem* s, rdpShadowSurface* surface)
{
	/* Run in the capture thread under the existing X error trap. Windows
	 * can disappear between the queries. Never fetch titles or text. */
	Window focus = None, child = None;
	int revert = 0, x = 0, y = 0;
	XWindowAttributes attr = { 0 };
	RECTANGLE_16 empty = { 0 };
	if (!XGetInputFocus(s->display, &focus, &revert) || focus == None || focus == PointerRoot ||
	    !XGetWindowAttributes(s->display, focus, &attr) || attr.width < 64 || attr.height < 32 ||
	    !XTranslateCoordinates(s->display, focus, s->root_window, 0, 0, &x, &y, &child))
		return empty;
	const int num = (int)s->scaleNum, den = (int)s->scaleDen;
	const int left = s->content.left + (x - surface->x) * num / den;
	const int top = s->content.top + (y - surface->y) * num / den;
	const int right = MIN((int)s->content.right, left + attr.width * num / den);
	const int bottom = MIN((int)s->content.bottom, top + attr.height * num / den);
	if (right <= MAX(left, 0) || bottom <= MAX(top, 0))
		return empty;
	return (RECTANGLE_16){ (UINT16)MAX(0, left), (UINT16)MAX(0, top), (UINT16)right,
		                   (UINT16)bottom };
}

static int x11_shadow_screen_grab(x11ShadowSubsystem* subsystem)
{
	int rc = 0;

	WINPR_ASSERT(subsystem);

	RECTANGLE_16 surfaceRect = WINPR_C_ARRAY_INIT;
	rdpShadowServer* server = subsystem->common.server;
	WINPR_ASSERT(server);

	rdpShadowSurface* surface = server->surface;
	WINPR_ASSERT(surface);

	size_t count = ArrayList_Count(server->clients);

	if (count < 1)
		return 1;
	BOOL visible = FALSE;
	ArrayList_Lock(server->clients);
	for (size_t i = 0; i < ArrayList_Count(server->clients); i++)
	{
		const rdpShadowClient* client = ArrayList_GetItem(server->clients, i);
		if (client && client->activated && !client->suppressOutput)
		{
			visible = TRUE;
			break;
		}
	}
	ArrayList_Unlock(server->clients);
	if (!visible)
	{
		subsystem->refreshSurface = TRUE;
		return 1;
	}

	{
		EnterCriticalSection(&surface->lock);
		surfaceRect.right = WINPR_ASSERTING_INT_CAST(UINT16, surface->width);
		surfaceRect.bottom = WINPR_ASSERTING_INT_CAST(UINT16, surface->height);
		LeaveCriticalSection(&surface->lock);
	}

	XImage* image = nullptr;
	RECTANGLE_16 invalidRect = WINPR_C_ARRAY_INIT;
	UINT64 captured = 0;
	int status = -1;
	{
		XLockDisplay(subsystem->display);
		/*
		 * Ignore BadMatch error during image capture. The screen size may be
		 * changed outside. We will resize to correct resolution at next frame
		 */
		XErrorHandler previous = XSetErrorHandler(x11_shadow_error_handler_for_capture);

		captured = GetTickCount64();
		const BOOL query = subsystem->queryFocus;
		const RECTANGLE_16 focus =
		    query ? x11_focus_bounds(subsystem, surface) : (RECTANGLE_16){ 0 };
		subsystem->queryFocus = FALSE;
		status = x11_shadow_screen_grab_disp_locked(subsystem, &image, &invalidRect, captured);
		/* Restore the default error handler even on a failed capture. */
		XSync(subsystem->display, False);
		XSetErrorHandler(previous);
		XUnlockDisplay(subsystem->display);
		if (status < 0)
			goto fail_capture;
		if (query)
		{
			EnterCriticalSection(&surface->lock);
			surface->focusBounds = focus;
			LeaveCriticalSection(&surface->lock);
		}
	}

	if (status)
	{
		const BOOL empty = x11_shadow_surface_update_invalid(surface, &invalidRect, &surfaceRect);

		if (!empty)
		{
			const BOOL alreadyCopied =
			    image->depth == 30 && subsystem->scaleDen == 1 && image->width <= 4096;
			const BOOL success = alreadyCopied || x11_shadow_surface_update_contents(
			                                          subsystem, surface, image, captured);
			if (!success)
				goto fail_capture;
			subsystem->refreshSurface = FALSE;

			count = ArrayList_Count(server->clients);
			shadow_subsystem_frame_update(&subsystem->common);

			if (count == 1)
			{
				ArrayList_Lock(server->clients);
				rdpShadowClient* client = ArrayList_GetItem(server->clients, 0);
				if (client && client->encoder)
					subsystem->common.captureFrameRate =
					    shadow_encoder_preferred_fps(client->encoder);
				ArrayList_Unlock(server->clients);
			}

			{
				EnterCriticalSection(&surface->lock);
				region16_clear(&(surface->invalidRegion));
				LeaveCriticalSection(&surface->lock);
			}
		}
	}

	rc = 1;
fail_capture:
	if (image && image != subsystem->fb_image)
		XDestroyImage(image);

	return rc;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_process_message(x11ShadowSubsystem* subsystem, wMessage* message)
{
	switch (message->id)
	{
		case SHADOW_MSG_IN_REFRESH_REQUEST_ID:
#ifdef WITH_SHADOW_XRANDR
			/* A queued refresh can predate a live resize. Force a fresh grab
			 * instead of sending a cleared surface or the previous desktop. */
			EnterCriticalSection(&subsystem->layoutLock);
			if (subsystem->lease || x11_changing(&subsystem->common))
				subsystem->refreshSurface = TRUE;
			else
				shadow_subsystem_frame_update(&subsystem->common);
			LeaveCriticalSection(&subsystem->layoutLock);
#else
			shadow_subsystem_frame_update(&subsystem->common);
#endif
			break;

		default:
			WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", message->id);
			break;
	}

	if (message->Free)
		message->Free(message);

	return 1;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI x11_shadow_subsystem_thread(LPVOID arg)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)arg;
	DWORD status = 0;
	DWORD nCount = 0;
	DWORD dwInterval = 0;
	UINT64 frameTime = 0;
	UINT64 nextPointerCapture = 0;
	UINT64 nextPenCapture = 0, penUntil = 0;
	HANDLE events[32];
	wMessage message;
	wMessagePipe* MsgPipe = nullptr;
	MsgPipe = subsystem->common.MsgPipe;
	nCount = 0;
	events[nCount++] = subsystem->stopEvent;
	events[nCount++] = subsystem->common.event;
	events[nCount++] = MessageQueue_Event(MsgPipe->In);
	shadow_capture_thread(subsystem->common.server, TRUE);
	subsystem->common.captureFrameRate = 16;
	dwInterval = 1000 / subsystem->common.captureFrameRate;
	frameTime = GetTickCount64() + dwInterval;

	while (1)
	{
		const UINT64 cTime = GetTickCount64();
		const DWORD dwTimeout =
		    (DWORD)((cTime > frameTime) ? 0 : MIN(UINT32_MAX, frameTime - cTime));
		status = WaitForMultipleObjects(nCount, events, FALSE, dwTimeout);

		if (WaitForSingleObject(subsystem->stopEvent, 0) == WAIT_OBJECT_0)
			break;

		if (WaitForSingleObject(MessageQueue_Event(MsgPipe->In), 0) == WAIT_OBJECT_0)
		{
			if (MessageQueue_Peek(MsgPipe->In, &message, TRUE))
			{
				if (message.id == WMQ_QUIT)
					break;

				if (message.id == SHADOW_MSG_IN_KEY_WAKE_ID)
				{
					frameTime = MIN(frameTime, GetTickCount64() + 6);
					subsystem->queryFocus = TRUE;
					continue;
				}
				if (message.id == SHADOW_MSG_IN_PEN_WAKE_ID)
				{
					/* A native pointer can move locally, but brush pixels always
					 * need capture. Allow a second chance for delayed application paint. */
					const UINT64 now = GetTickCount64();
					penUntil = now + 36;
					frameTime = MIN(frameTime, MAX(nextPenCapture, now + 2));
				}
				else if (message.id == SHADOW_MSG_IN_POINTER_WAKE_ID)
				{
					/* Coalesce moves at the latest server position. Native RDP
					 * pointers do not need an extra desktop capture. */
					if (subsystem->overlayCursor)
					{
						const UINT64 due = MAX(nextPointerCapture, GetTickCount64() + 1);
						frameTime = MIN(frameTime, due);
					}
					continue;
				}
				else if (x11_shadow_subsystem_process_message(subsystem, &message) < 0)
					break;
			}
		}

		const BOOL readable = WaitForSingleObject(subsystem->common.event, 0) == WAIT_OBJECT_0;
		if (!x11_shadow_drain_events(subsystem, readable))
			break;

		if ((status == WAIT_TIMEOUT) || (GetTickCount64() >= frameTime))
		{
			BOOL failed = FALSE;
			nextPointerCapture = GetTickCount64() + 16;
			if (GetTickCount64() < penUntil)
				nextPenCapture = nextPointerCapture;
#ifdef WITH_SHADOW_XRANDR
			EnterCriticalSection(&subsystem->layoutLock);
			if (x11_validate_head(subsystem) && x11_shadow_check_resize(subsystem))
#else
			if (x11_shadow_check_resize(subsystem))
#endif
				failed = x11_shadow_query_cursor(subsystem, FALSE) < 0 ||
				         x11_shadow_screen_grab(subsystem) < 0;
#ifdef WITH_SHADOW_XRANDR
			LeaveCriticalSection(&subsystem->layoutLock);
#endif
			if (failed)
				break;
			dwInterval = 1000 / subsystem->common.captureFrameRate;
			/* Drop missed deadlines instead of repeatedly capturing stale frames. */
			frameTime = MAX(frameTime + dwInterval, GetTickCount64());
			if (nextPenCapture < penUntil && GetTickCount64() < penUntil)
				frameTime = MIN(frameTime, nextPenCapture);
		}
	}

	shadow_capture_thread(subsystem->common.server, FALSE);
	ExitThread(0);
	return 0;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_base_init(x11ShadowSubsystem* subsystem)
{
	if (subsystem->display)
		return 1; /* initialize once */

	// NOLINTNEXTLINE(concurrency-mt-unsafe)
	if (!getenv("DISPLAY"))
	{
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		setenv("DISPLAY", ":0", 1);
	}

	if (!XInitThreads())
		return -1;

	subsystem->display = XOpenDisplay(nullptr);

	if (!subsystem->display)
	{
		WLog_ERR(TAG, "failed to open display: %s", XDisplayName(nullptr));
		return -1;
	}

	subsystem->xfds = ConnectionNumber(subsystem->display);
	subsystem->number = DefaultScreen(subsystem->display);
	subsystem->screen = ScreenOfDisplay(subsystem->display, subsystem->number);
	subsystem->depth = WINPR_ASSERTING_INT_CAST(UINT32, DefaultDepthOfScreen(subsystem->screen));
	subsystem->width = WINPR_ASSERTING_INT_CAST(UINT32, WidthOfScreen(subsystem->screen));
	subsystem->height = WINPR_ASSERTING_INT_CAST(UINT32, HeightOfScreen(subsystem->screen));
	subsystem->root_window = RootWindow(subsystem->display, subsystem->number);
	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_xfixes_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XFIXES
	int xfixes_event = 0;
	int xfixes_error = 0;
	int major = 0;
	int minor = 0;

	if (!XFixesQueryExtension(subsystem->display, &xfixes_event, &xfixes_error))
		return -1;

	if (!XFixesQueryVersion(subsystem->display, &major, &minor))
		return -1;

	subsystem->xfixes_cursor_notify_event = xfixes_event + XFixesCursorNotify;
	XFixesSelectCursorInput(subsystem->display, subsystem->root_window,
	                        XFixesDisplayCursorNotifyMask);
	return 1;
#else
	return -1;
#endif
}

WINPR_ATTR_NODISCARD
static int x11_shadow_xinerama_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XINERAMA
	int xinerama_event = 0;
	int xinerama_error = 0;

	const int rc = x11_shadow_subsystem_base_init(subsystem);
	if (rc < 0)
		return rc;

	if (!XineramaQueryExtension(subsystem->display, &xinerama_event, &xinerama_error))
		return -1;

#if defined(WITH_XDAMAGE)
	int major = 0;
	int minor = 0;
	if (!XDamageQueryVersion(subsystem->display, &major, &minor))
		return -1;
#endif

	if (!XineramaIsActive(subsystem->display))
		return -1;

	return 1;
#else
	return -1;
#endif
}

#ifdef WITH_XDAMAGE
static void x11_shadow_xdamage_uninit(x11ShadowSubsystem* subsystem)
{
	if (!subsystem || !subsystem->display)
		return;

#ifdef WITH_XFIXES
	if (subsystem->xdamage_region)
	{
		XFixesDestroyRegion(subsystem->display, subsystem->xdamage_region);
		subsystem->xdamage_region = None;
	}
#endif

	if (subsystem->xdamage)
	{
		XDamageDestroy(subsystem->display, subsystem->xdamage);
		subsystem->xdamage = None;
	}
}
#endif

WINPR_ATTR_NODISCARD
static int x11_shadow_xdamage_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XDAMAGE
	int major = 0;
	int minor = 0;
	int damage_event = 0;
	int damage_error = 0;

	if (!subsystem->use_xfixes)
		return -1;

	if (!XDamageQueryExtension(subsystem->display, &damage_event, &damage_error))
		return -1;

	if (!XDamageQueryVersion(subsystem->display, &major, &minor))
		return -1;

	if (major < 1)
		return -1;

	subsystem->xdamage_notify_event = damage_event + XDamageNotify;
	subsystem->xdamage =
	    XDamageCreate(subsystem->display, subsystem->root_window, XDamageReportDeltaRectangles);

	if (!subsystem->xdamage)
		return -1;

#ifdef WITH_XFIXES
	subsystem->xdamage_region = XFixesCreateRegion(subsystem->display, nullptr, 0);

	if (!subsystem->xdamage_region)
	{
		x11_shadow_xdamage_uninit(subsystem);
		return -1;
	}

#endif
	return 1;
#else
	return -1;
#endif
}

UINT32 x11_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors)
{
	Display* display = nullptr;
	int displayWidth = 0;
	int displayHeight = 0;
	int numMonitors = 0;

	// NOLINTNEXTLINE(concurrency-mt-unsafe)
	if (!getenv("DISPLAY"))
	{
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		setenv("DISPLAY", ":0", 1);
	}

	display = XOpenDisplay(nullptr);

	if (!display)
	{
		WLog_ERR(TAG, "failed to open display: %s", XDisplayName(nullptr));
		return 0;
	}

	displayWidth = WidthOfScreen(DefaultScreenOfDisplay(display));
	displayHeight = HeightOfScreen(DefaultScreenOfDisplay(display));
#ifdef WITH_XINERAMA
	{
#if defined(WITH_XDAMAGE)
		int major = 0;
		int minor = 0;
#endif
		int xinerama_event = 0;
		int xinerama_error = 0;
		XineramaScreenInfo* screens = nullptr;

		const Bool xinerama = XineramaQueryExtension(display, &xinerama_event, &xinerama_error);
		const Bool damage =
#if defined(WITH_XDAMAGE)
		    XDamageQueryVersion(display, &major, &minor);
#else
		    False;
#endif

		if (xinerama && damage && XineramaIsActive(display))
		{
			screens = XineramaQueryScreens(display, &numMonitors);

			if (numMonitors > (INT64)maxMonitors)
				numMonitors = (int)maxMonitors;

			if (screens && (numMonitors > 0))
			{
				for (int index = 0; index < numMonitors; index++)
				{
					MONITOR_DEF* monitor = &monitors[index];
					const XineramaScreenInfo* screen = &screens[index];

					monitor->left = screen->x_org;
					monitor->top = screen->y_org;
					monitor->right = monitor->left + screen->width - 1;
					monitor->bottom = monitor->top + screen->height - 1;
					monitor->flags = (index == 0) ? 1 : 0;
				}
			}

			XFree(screens);
		}
	}
#endif
	XCloseDisplay(display);

	if (numMonitors < 1)
	{
		MONITOR_DEF* monitor = &monitors[0];
		numMonitors = 1;

		monitor->left = 0;
		monitor->top = 0;
		monitor->right = displayWidth - 1;
		monitor->bottom = displayHeight - 1;
		monitor->flags = 1;
	}

	errno = 0;
	return WINPR_ASSERTING_INT_CAST(uint32_t, numMonitors);
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_init(rdpShadowSubsystem* sub)
{
	int pf_count = 0;
	int vi_count = 0;
	int nextensions = 0;
	int status = -1;
	XVisualInfo xtemplate = WINPR_C_ARRAY_INIT;
	XPixmapFormatValues* pf = nullptr;

	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	subsystem->common.numMonitors = x11_shadow_enum_monitors(subsystem->common.monitors, 16);
	const int rc = x11_shadow_subsystem_base_init(subsystem);
	if (rc < 0)
	{
		status = rc;
		goto fail;
	}

	if (!x11_shadow_set_geometry(subsystem))
		goto fail;
	x11_publish_input_geometry(subsystem);
	subsystem->format = (ImageByteOrder(subsystem->display) == LSBFirst) ? PIXEL_FORMAT_BGRA32
	                                                                     : PIXEL_FORMAT_ARGB32;

	if (subsystem->depth == 30)
	{
		const Visual* vis = DefaultVisualOfScreen(subsystem->screen);
		if (ImageByteOrder(subsystem->display) != LSBFirst || vis->red_mask != 0x3ff00000 ||
		    vis->green_mask != 0x000ffc00 || vis->blue_mask != 0x000003ff)
			goto fail;
		subsystem->use_xshm =
		    XShmQueryExtension(subsystem->display) && !getenv("FREERDP_SHADOW_NO_SHM");
		WLog_INFO(TAG, "Converting XRGB2101010 to BGRA8 for RDP");
	}
	else if ((subsystem->depth != 24) && (subsystem->depth != 32))
	{
		WLog_ERR(TAG, "unsupported X11 server color depth: %" PRIu32, subsystem->depth);
		goto fail;
	}

	{
		char** extensions = XListExtensions(subsystem->display, &nextensions);

		if (!extensions || (nextensions < 0))
			goto fail;

		for (int i = 0; i < nextensions; i++)
		{
			if (strcmp(extensions[i], "Composite") == 0)
				subsystem->composite = TRUE;
		}

		XFreeExtensionList(extensions);
	}

	if (subsystem->composite)
		subsystem->use_xdamage = FALSE;

	{
		XPixmapFormatValues* pfs = XListPixmapFormats(subsystem->display, &pf_count);

		if (!pfs)
		{
			WLog_ERR(TAG, "XListPixmapFormats failed");
			goto fail;
		}

		for (int i = 0; i < pf_count; i++)
		{
			pf = pfs + i;

			if (pf->depth == (INT64)subsystem->depth)
			{
				subsystem->bpp = WINPR_ASSERTING_INT_CAST(uint32_t, pf->bits_per_pixel);
				subsystem->scanline_pad = WINPR_ASSERTING_INT_CAST(uint32_t, pf->scanline_pad);
				break;
			}
		}

		XFree(pfs);
	}

	xtemplate.class = TrueColor;
	xtemplate.screen = subsystem->number;

	{
		XVisualInfo* vis = XGetVisualInfo(subsystem->display, VisualClassMask | VisualScreenMask,
		                                  &xtemplate, &vi_count);

		if (!vis)
		{
			WLog_ERR(TAG, "XGetVisualInfo failed");
			goto fail;
		}

		for (int i = 0; i < vi_count; i++)
		{
			XVisualInfo* vi = vis + i;

			if (vi->depth == (INT64)subsystem->depth)
			{
				subsystem->visual = vi->visual;
				break;
			}
		}

		XFree(vis);
	}

	XSelectInput(subsystem->display, subsystem->root_window, SubstructureNotifyMask);
#ifdef WITH_SHADOW_XRANDR
	int randrError = 0;
	if (XRRQueryExtension(subsystem->display, &subsystem->randrEvents, &randrError))
	{
		XRRSelectInput(subsystem->display, subsystem->root_window,
		               RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask |
		                   RROutputChangeNotifyMask);
		subsystem->common.DynamicResize = x11_resize;
		subsystem->common.DynamicRestore = x11_restore;
	}
#endif
	subsystem->cursorMaxWidth = 256;
	subsystem->cursorMaxHeight = 256;
	subsystem->cursorPixels =
	    winpr_aligned_calloc(4ULL * subsystem->cursorMaxWidth, subsystem->cursorMaxHeight, 16);

	if (!subsystem->cursorPixels)
		goto fail;

#ifdef WITH_XFIXES
	const char* cursor = getenv("FREERDP_SHADOW_CURSOR");
	subsystem->overlayCursor = subsystem->depth == 30 && cursor && strcmp(cursor, "1") == 0;
#endif
	/* an X server can have no cursor image for now, the next cursor change brings one */
	if (x11_shadow_query_cursor(subsystem, TRUE) < 0)
		WLog_WARN(TAG, "the X server has no cursor image, starting without one");

	if (subsystem->use_xfixes)
	{
		if (x11_shadow_xfixes_init(subsystem) < 0)
			subsystem->use_xfixes = FALSE;
	}

	if (subsystem->use_xinerama)
	{
		if (x11_shadow_xinerama_init(subsystem) < 0)
			subsystem->use_xinerama = FALSE;
	}

	if (subsystem->use_xdamage)
	{
		if (x11_shadow_xdamage_init(subsystem) < 0)
			subsystem->use_xdamage = FALSE;
	}

	if (!(subsystem->common.event =
	          CreateFileDescriptorEvent(nullptr, FALSE, FALSE, subsystem->xfds, WINPR_FD_READ)))
		goto fail;

	if (!x11_shadow_update_virtual_screen(subsystem))
		goto fail;

	WLog_INFO(TAG,
	          "X11 Extensions: XFixes: %" PRId32 " Xinerama: %" PRId32 " XDamage: %" PRId32
	          " XShm: %" PRId32 "",
	          subsystem->use_xfixes, subsystem->use_xinerama, subsystem->use_xdamage,
	          subsystem->use_xshm);

	return 1;

fail:
	/* The subsystem entry points have no partial-init state. Reuse the
	 * idempotent teardown so a failure here cannot depend on the caller
	 * remembering to destroy half-initialized X11 resources. */
	(void)x11_shadow_subsystem_uninit(sub);
	return status;
}

static void x11_shadow_capture_thread_stop(x11ShadowSubsystem* subsystem)
{
	WINPR_ASSERT(subsystem);
	if (subsystem->stopEvent)
		(void)SetEvent(subsystem->stopEvent);

	if (subsystem->thread)
	{
		(void)WaitForSingleObject(subsystem->thread, INFINITE);
		(void)CloseHandle(subsystem->thread);
		subsystem->thread = nullptr;
	}

	if (subsystem->stopEvent)
	{
		(void)CloseHandle(subsystem->stopEvent);
		subsystem->stopEvent = nullptr;
	}
}

static int x11_shadow_subsystem_uninit(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	/* Normally the capture thread is joined in Stop, before the server core
	 * releases screen and capture state. Keep this idempotent fallback for
	 * partial init/error lifetimes that never reached Stop. */
	x11_shadow_capture_thread_stop(subsystem);

	if (subsystem->common.event)
	{
		(void)CloseHandle(subsystem->common.event);
		subsystem->common.event = nullptr;
	}

	if (subsystem->display)
	{
#if defined(WITH_XDAMAGE)
		x11_shadow_xdamage_uninit(subsystem);
#endif
#ifdef WITH_SHADOW_XRANDR
		if (subsystem->lease)
		{
			X11Box box = { 0 };
			if (!x11_layout_restore(subsystem->display, &subsystem->lease, &box))
				WLog_ERR(TAG,
				         "Could not restore the original desktop, keeping the recovery journal");
			x11_layout_close(subsystem->lease);
			subsystem->lease = nullptr;
		}
#endif
		x11_shadow_release_image(subsystem);
		XCloseDisplay(subsystem->display);
		subsystem->display = nullptr;
	}

	if (subsystem->cursorPixels)
	{
		winpr_aligned_free(subsystem->cursorPixels);
		subsystem->cursorPixels = nullptr;
	}

	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_start(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	if (subsystem->thread)
		return 1; /* already started */

	subsystem->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!subsystem->stopEvent)
		return -1;

	subsystem->thread =
	    CreateThread(nullptr, 0, x11_shadow_subsystem_thread, (void*)subsystem, 0, nullptr);
	if (!subsystem->thread)
	{
		WLog_ERR(TAG, "Failed to create thread");
		(void)CloseHandle(subsystem->stopEvent);
		subsystem->stopEvent = nullptr;
		return -1;
	}

	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_stop(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	x11_shadow_capture_thread_stop(subsystem);
	return 1;
}

WINPR_ATTR_NODISCARD
static rdpShadowSubsystem* x11_shadow_subsystem_new(void)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)calloc(1, sizeof(x11ShadowSubsystem));

	if (!subsystem)
		return nullptr;

#ifdef WITH_PAM
	subsystem->common.Authenticate = x11_shadow_pam_authenticate;
#endif
#ifdef WITH_SHADOW_XRANDR
	InitializeCriticalSection(&subsystem->layoutLock);
#endif
	subsystem->common.captureBackend = "X11";
	subsystem->common.inputBackend = "XTest";
	subsystem->common.SynchronizeEvent = x11_shadow_input_synchronize_event;
	static const ShadowTouchBackend touch = { .geometry = x11_touch_geometry };
	subsystem->common.touchBackend = &touch;
	subsystem->common.KeyboardEvent = x11_shadow_input_keyboard_event;
	subsystem->common.UnicodeKeyboardEvent = x11_shadow_input_unicode_keyboard_event;
	subsystem->common.MouseEvent = x11_shadow_input_mouse_event;
	subsystem->common.RelMouseEvent = x11_shadow_input_rel_mouse_event;
	subsystem->common.ExtendedMouseEvent = x11_shadow_input_extended_mouse_event;
	subsystem->composite = FALSE;
	subsystem->fb_shm_info.shmid = -1;
	subsystem->fb_shm_info.shmaddr = (char*)-1;
	subsystem->use_xshm = FALSE; /* temporarily disabled */
	subsystem->use_xfixes = TRUE;
	subsystem->use_xdamage = FALSE;
	subsystem->use_xinerama = TRUE;
	return &subsystem->common;
}

static void x11_shadow_subsystem_free(rdpShadowSubsystem* subsystem)
{
	if (!subsystem)
		return;

	x11_shadow_subsystem_uninit(subsystem);
#ifdef WITH_SHADOW_XRANDR
	DeleteCriticalSection(&((x11ShadowSubsystem*)subsystem)->layoutLock);
#endif
	free(subsystem);
}

FREERDP_ENTRY_POINT(FREERDP_API WINPR_ATTR_NODISCARD const char* ShadowSubsystemName(void))
{
	return "X11";
}

FREERDP_ENTRY_POINT(FREERDP_API WINPR_ATTR_NODISCARD int ShadowSubsystemEntry(
    RDP_SHADOW_ENTRY_POINTS* pEntryPoints))
{
	if (!pEntryPoints)
		return -1;

	pEntryPoints->New = x11_shadow_subsystem_new;
	pEntryPoints->Free = x11_shadow_subsystem_free;
	pEntryPoints->Init = x11_shadow_subsystem_init;
	pEntryPoints->Uninit = x11_shadow_subsystem_uninit;
	pEntryPoints->Start = x11_shadow_subsystem_start;
	pEntryPoints->Stop = x11_shadow_subsystem_stop;
	pEntryPoints->EnumMonitors = x11_shadow_enum_monitors;
	return 1;
}
