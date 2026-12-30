/* SPDX-License-Identifier: Apache-2.0 */
/* Console RDP: RemoteDesktop portal input. Neither the RDP peer thread nor
 * the RDPEI worker may use the session bus or the EIS connection directly. */
#include <freerdp/config.h>

#include <libei.h>
#include <errno.h>
#include <poll.h>
#include <linux/input-event-codes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <freerdp/input.h>
#include <freerdp/log.h>
#include <winpr/input.h>
#include <winpr/sysinfo.h>
#include "portal_input.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "../X11/x11_touch.h"

#define TAG SERVER_TAG("shadow.portal.input")
#define PORTAL_KEYBOARD 1U
#define PORTAL_POINTER 2U
#define PORTAL_TOUCH 4U
#define CONTACTS 16
#define QUEUE_SIZE 1024

typedef enum
{
	INPUT_KEY,
	INPUT_UNICODE,
	INPUT_SYNC,
	INPUT_MOUSE,
	INPUT_EXTENDED,
	INPUT_RELATIVE,
	INPUT_TOUCH
} InputKind;

typedef struct
{
	InputKind kind;
	UINT32 flags;
	UINT32 code;
	int x, y;
} InputAction;

struct portal_input
{
	PortalShadow* shadow;
	PortalStream stream;
	pthread_mutex_t mutex;
	InputAction queue[QUEUE_SIZE];
	size_t head, count;
	BOOL reset;
	RECTANGLE_16 touchContent;
	UINT32 desktopWidth, desktopHeight;
	BOOL allowPen, allowTouch;

	/* Only accessed on the session owner thread. */
	struct ei* ei;
	UINT32 sequence;
	struct ei_device *keyboard, *absolute, *relative, *button, *scroll, *touch;
	struct ei_region *pointerRegion, *touchRegion;
	struct ei_touch* contacts[CONTACTS];
	BOOL touching[CONTACTS];
	BOOL pressed[KEY_CNT];
	int wheel[2];
	struct xkb_keymap* keymap;
	struct xkb_state* xkb;
	const PortalNative* native;
	struct zwp_virtual_keyboard_v1* virtualKeyboard;
	struct zwlr_virtual_pointer_v1* virtualPointer;
	UINT32 locked, group;
	BOOL modifiersKnown;
	UINT16 surrogate;
};

/* The virtual keyboard owns its XKB state. Keep the exact keymap sent to
 * the compositor for Unicode lookup. XKB_DEFAULT_* may override the layout. */
static BOOL prepare_native(PortalInput* input)
{
	input->native = portal_session_native(input->shadow->session);
	if (!input->native)
		return FALSE;
	struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!context)
		return FALSE;
	input->keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	xkb_context_unref(context);
	return input->keymap != NULL;
}

/* No virtual devices exist until an authenticated controller activates.
 * All requests, including the keymap fd, use the lock observer's connection. */
static BOOL start_native(PortalInput* input)
{
	const PortalNative* n = input->native;
	char* map = xkb_keymap_get_as_string(input->keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
	if (!map)
		return FALSE;
	const size_t size = strlen(map) + 1;
	const int fd = memfd_create("console-rdp-xkb", MFD_CLOEXEC);
	const BOOL ok = fd >= 0 && size <= UINT32_MAX && write(fd, map, size) == (ssize_t)size &&
	                lseek(fd, 0, SEEK_SET) == 0;
	free(map);
	if (ok)
	{
		input->xkb = xkb_state_new(input->keymap);
		input->virtualKeyboard =
		    zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(n->keyboard, n->seat);
		input->virtualPointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
		    n->pointer, n->seat, n->output);
	}
	if (!ok || !input->xkb || !input->virtualKeyboard || !input->virtualPointer)
	{
		if (fd >= 0)
			close(fd);
		return FALSE;
	}
	zwp_virtual_keyboard_v1_keymap(input->virtualKeyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
	                               (uint32_t)size);
	close(fd);
	input->modifiersKnown = TRUE;
	return TRUE;
}

static void stop_native(PortalInput* input)
{
	if (input->virtualKeyboard)
		zwp_virtual_keyboard_v1_destroy(input->virtualKeyboard);
	if (input->virtualPointer)
		zwlr_virtual_pointer_v1_destroy(input->virtualPointer);
	input->virtualKeyboard = NULL;
	input->virtualPointer = NULL;
	xkb_state_unref(input->xkb);
	input->xkb = NULL;
	input->modifiersKnown = FALSE;
	input->locked = input->group = 0;
}

static void native_key(PortalInput* input, UINT32 code, BOOL down, BOOL button)
{
	if (button)
	{
		zwlr_virtual_pointer_v1_button(input->virtualPointer, GetTickCount(), code, down);
		zwlr_virtual_pointer_v1_frame(input->virtualPointer);
		return;
	}
	zwp_virtual_keyboard_v1_key(input->virtualKeyboard, GetTickCount(), code, down);
	if (xkb_state_update_key(input->xkb, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP))
	{
		input->locked = xkb_state_serialize_mods(input->xkb, XKB_STATE_MODS_LOCKED);
		input->group = xkb_state_serialize_layout(input->xkb, XKB_STATE_LAYOUT_EFFECTIVE);
		zwp_virtual_keyboard_v1_modifiers(
		    input->virtualKeyboard, xkb_state_serialize_mods(input->xkb, XKB_STATE_MODS_DEPRESSED),
		    xkb_state_serialize_mods(input->xkb, XKB_STATE_MODS_LATCHED), input->locked,
		    input->group);
	}
}

static BOOL queue_action(PortalShadow* shadow, const InputAction action)
{
	PortalInput* input = shadow->input;
	if (!input)
		return TRUE;

	pthread_mutex_lock(&input->mutex);
	if (!portal_shadow_interactive(shadow))
	{
		pthread_mutex_unlock(&input->mutex);
		return TRUE;
	}
	if (input->count && action.kind == INPUT_MOUSE && action.flags == PTR_FLAGS_MOVE)
	{
		InputAction* last = &input->queue[(input->head + input->count - 1) % QUEUE_SIZE];
		if (last->kind == INPUT_MOUSE && last->flags == PTR_FLAGS_MOVE)
		{
			*last = action;
			pthread_mutex_unlock(&input->mutex);
			return TRUE;
		}
	}

	const BOOL wake = !input->count;
	if (input->count == QUEUE_SIZE)
	{
		/* A dropped release must not leave a modifier or contact held. */
		input->reset = TRUE;
		input->count = 0;
	}
	else
		input->queue[(input->head + input->count++) % QUEUE_SIZE] = action;
	pthread_mutex_unlock(&input->mutex);
	if (wake)
		portal_shadow_wake(shadow);
	return TRUE;
}

void portal_input_disconnect(PortalShadow* shadow)
{
	PortalInput* input = shadow->input;
	if (!input)
		return;
	pthread_mutex_lock(&input->mutex);
	input->count = 0;
	input->reset = TRUE;
	pthread_mutex_unlock(&input->mutex);
	portal_shadow_wake(shadow);
}

static BOOL submit(rdpShadowSubsystem* sub, rdpShadowClient* client, InputAction action)
{
	if (!client || !client->activated || !client->mayInteract || !client->mayView ||
	    client->inLobby || !sub->server || !sub->server->authentication)
		return TRUE;
	return queue_action((PortalShadow*)sub, action);
}

static BOOL keyboard(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT16 flags, UINT8 code)
{
	return submit(sub, client, (InputAction){ INPUT_KEY, flags, code, 0, 0 });
}

static BOOL unicode_key(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT16 flags, UINT16 code)
{
	return submit(sub, client, (InputAction){ INPUT_UNICODE, flags, code, 0, 0 });
}

static BOOL synchronize(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT32 flags)
{
	return submit(sub, client, (InputAction){ INPUT_SYNC, flags, 0, 0, 0 });
}

static BOOL mouse(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT16 flags, UINT16 x,
                  UINT16 y)
{
	return submit(sub, client, (InputAction){ INPUT_MOUSE, flags, 0, x, y });
}

static BOOL extended_mouse(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT16 flags, UINT16 x,
                           UINT16 y)
{
	return submit(sub, client, (InputAction){ INPUT_EXTENDED, flags, 0, x, y });
}

static BOOL relative_mouse(rdpShadowSubsystem* sub, rdpShadowClient* client, UINT16 flags, INT16 x,
                           INT16 y)
{
	return submit(sub, client, (InputAction){ INPUT_RELATIVE, flags, 0, x, y });
}

static BOOL touch_geometry(rdpShadowSubsystem* sub, ShadowTouchGeometry* g)
{
	PortalShadow* shadow = (PortalShadow*)sub;
	PortalInput* input = shadow->input;
	if (!input || !portal_shadow_interactive(shadow))
		return FALSE;
	const char* pen = getenv("FREERDP_SHADOW_PEN");
	/* Unlike EIS, uinput has no connection to a particular monitor. */
	pthread_mutex_lock(&input->mutex);
	g->pen = input->allowPen && pen && strcmp(pen, "1") == 0;
	g->content = input->touchContent;
	g->desktopWidth = input->desktopWidth;
	g->desktopHeight = input->desktopHeight;
	const BOOL touch = input->allowTouch;
	pthread_mutex_unlock(&input->mutex);
	g->width = g->content.right - g->content.left;
	g->height = g->content.bottom - g->content.top;
	g->num = g->den = 1;
	return g->pen || touch;
}

static BOOL touch_contact(rdpShadowSubsystem* sub, ShadowTouchAction action, UINT32 slot, int x,
                          int y)
{
	return queue_action((PortalShadow*)sub, (InputAction){ INPUT_TOUCH, action, slot, x, y });
}

static const ShadowTouchBackend portalTouch = { .geometry = touch_geometry,
	                                            .contact = touch_contact };

/* The legacy RemoteDesktop methods are only valid for sessions that have
 * never used ConnectToEIS. Send without waiting for a round trip per event. */
static BOOL notify(PortalInput* input, const char* method, const char* signature, ...)
{
	PortalSession* session = input->shadow->session;
	sd_bus* bus = portal_session_bus(session);
	sd_bus_message* msg = NULL;
	int rc = sd_bus_message_new_method_call(bus, &msg, "org.freedesktop.portal.Desktop",
	                                        "/org/freedesktop/portal/desktop",
	                                        "org.freedesktop.portal.RemoteDesktop", method);
	if (rc >= 0)
		rc = sd_bus_message_append(msg, "oa{sv}", portal_session_path(session), 0);
	if (rc >= 0)
	{
		va_list args;
		va_start(args, signature);
		rc = sd_bus_message_appendv(msg, signature, args);
		va_end(args);
	}
	if (rc >= 0)
		rc = sd_bus_message_set_expect_reply(msg, 0);
	if (rc >= 0)
		rc = sd_bus_send(bus, msg, NULL);
	sd_bus_message_unref(msg);
	return rc >= 0;
}

/* EIS pauses retain logical state. Don't record releases the server
 * would discard. Resume will release all outstanding input before use. */
static BOOL paused(struct ei_device* device)
{
	return device && ei_device_get_user_data(device) != NULL;
}

static void frame(PortalInput* input, struct ei_device* device)
{
	if (!paused(device))
		ei_device_frame(device, ei_now(input->ei));
}

/* Prefer the compositor's mapping ID. KWin also exposes monitor coordinates
 * via xdg-output. Never choose the first of several unrelated outputs. */
static struct ei_region* match_region(struct ei_device* device, const PortalStream* stream)
{
	for (size_t i = 0;; i++)
	{
		struct ei_region* region = ei_device_get_region(device, i);
		if (!region)
			return NULL;
		const char* id = ei_region_get_mapping_id(region);
		if (!ei_region_get_width(region) || !ei_region_get_height(region))
			continue;
		if (stream->mapping[0] && id)
		{
			if (strcmp(id, stream->mapping) == 0 &&
			    (!stream->dynamic || (ei_region_get_width(region) == (UINT32)stream->width &&
			                          ei_region_get_height(region) == (UINT32)stream->height)))
				return region;
			continue;
		}
		if (stream->kde && (int)ei_region_get_x(region) == stream->x &&
		    (int)ei_region_get_y(region) == stream->y &&
		    (int)ei_region_get_width(region) == stream->width &&
		    (int)ei_region_get_height(region) == stream->height)
			return region;
		if (stream->singleOutput && !i && !ei_device_get_region(device, 1))
			return region;
	}
}

/* RDP absolute mouse coordinates have already passed shadow_input_map_point.
 * RDPEI contacts arrive normalized to 0..65535 by the shared touch worker. */
static BOOL normalize_pointer(const RECTANGLE_16* r, const InputAction* action, double* x,
                              double* y)
{
	if (action->x < r->left || action->x >= r->right || action->y < r->top ||
	    action->y >= r->bottom)
		return FALSE;
	*x = (action->x - r->left) / (double)MAX(1, r->right - r->left - 1);
	*y = (action->y - r->top) / (double)MAX(1, r->bottom - r->top - 1);
	return TRUE;
}

static void to_logical(PortalInput* input, struct ei_region* region, BOOL touch, double* x,
                       double* y)
{
	const PortalStream* s = &input->stream;
	if (region)
	{
		*x = ei_region_get_x(region) + *x * (ei_region_get_width(region) - 1);
		*y = ei_region_get_y(region) + *y * (ei_region_get_height(region) - 1);
	}
	else
	{
		/* KWin's legacy touch interface consumes global logical coordinates.
		 * NotifyPointerMotionAbsolute is stream-relative on both desktops. */
		*x = *x * (s->width - 1) + ((touch && s->kde) ? s->x : 0);
		*y = *y * (s->height - 1) + ((touch && s->kde) ? s->y : 0);
	}
}

static BOOL set_down(PortalInput* input, UINT32 code, BOOL down)
{
	if (!code || code >= KEY_CNT || input->pressed[code] == down)
		return TRUE;
	const BOOL button = code >= BTN_MOUSE && code < BTN_JOYSTICK;
	if (input->native)
		native_key(input, code, down, button);
	else if (input->ei)
	{
		struct ei_device* device = button ? input->button : input->keyboard;
		if (!device || paused(device))
			return TRUE;
		if (button)
			ei_device_button_button(device, code, down);
		else
			ei_device_keyboard_key(device, code, down);
		frame(input, device);
	}
	else if (!notify(input, button ? "NotifyPointerButton" : "NotifyKeyboardKeycode", "iu",
	                 (int)code, (UINT32)down))
		return FALSE;
	input->pressed[code] = down;
	return TRUE;
}

static UINT32 evdev_key(UINT32 flags, UINT32 code)
{
	const DWORD extended = (flags & KBD_FLAGS_EXTENDED) ? KBDEXT : 0;
	const DWORD vk =
	    GetVirtualKeyCodeFromVirtualScanCode(code | extended, WINPR_KBD_TYPE_IBM_ENHANCED);
	return vk ? GetKeycodeFromVirtualKeyCode(vk | extended, WINPR_KEYCODE_TYPE_EVDEV) : 0;
}

static void read_keymap(PortalInput* input)
{
	struct ei_keymap* map = ei_device_keyboard_get_keymap(input->keyboard);
	if (!map || ei_keymap_get_type(map) != EI_KEYMAP_TYPE_XKB)
		return;
	const size_t size = ei_keymap_get_size(map);
	if (!size || size > 8 * 1024 * 1024)
		return;
	char* data = calloc(size + 1, 1);
	if (!data)
		return;
	if (pread(ei_keymap_get_fd(map), data, size, 0) == (ssize_t)size)
	{
		struct xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
		if (ctx)
		{
			input->keymap = xkb_keymap_new_from_string(ctx, data, XKB_KEYMAP_FORMAT_TEXT_V1,
			                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
			xkb_context_unref(ctx);
		}
	}
	free(data);
}

static BOOL sync_lock(PortalInput* input, const char* name, UINT32 code, BOOL requested)
{
	const xkb_mod_index_t index = xkb_keymap_mod_get_index(input->keymap, name);
	if (index >= 32 || ((input->locked >> index) & 1) == (UINT32)requested)
		return TRUE;
	if (!set_down(input, code, TRUE) || !set_down(input, code, FALSE))
		return FALSE;
	if (!input->native)
		input->locked ^= 1U << index;
	return TRUE;
}

typedef struct
{
	UINT32 code;
	BOOL shift, level3;
} KeyStroke;

/* EIS has no keysym injection. Resolve Unicode on the compositor's actual
 * keymap, using Shift and the ISO_Level3_Shift key when required. */
static KeyStroke lookup_char(PortalInput* input, UINT32 ch)
{
	KeyStroke stroke = { 0 };
	if (!input->keymap)
		return stroke;
	const xkb_keycode_t low = MAX(xkb_keymap_min_keycode(input->keymap), 9U);
	const xkb_keycode_t high = MIN(xkb_keymap_max_keycode(input->keymap), 255U + 8U);
	for (UINT32 m = 0; m < 4 && !stroke.code; m++)
	{
		struct xkb_state* state = xkb_state_new(input->keymap);
		if (!state)
			break;
		xkb_state_update_mask(state, 0, 0, input->locked, 0, 0, input->group);
		if (m & 2)
		{
			if (xkb_state_key_get_one_sym(state, KEY_RIGHTALT + 8) != XKB_KEY_ISO_Level3_Shift)
			{
				xkb_state_unref(state);
				continue;
			}
			xkb_state_update_key(state, KEY_RIGHTALT + 8, XKB_KEY_DOWN);
		}
		if (m & 1)
			xkb_state_update_key(state, KEY_LEFTSHIFT + 8, XKB_KEY_DOWN);
		for (xkb_keycode_t k = low; k <= high; k++)
		{
			if (xkb_state_key_get_utf32(state, k) == ch)
			{
				stroke = (KeyStroke){ k - 8, (m & 1) != 0, (m & 2) != 0 };
				break;
			}
		}
		xkb_state_unref(state);
	}
	return stroke;
}

static BOOL type_char(PortalInput* input, UINT32 ch)
{
	if (!ch)
		return TRUE;
	if (ch == '\n')
		ch = '\r';
	if (!input->ei && !input->native)
	{
		const xkb_keysym_t sym = xkb_utf32_to_keysym(ch);
		if (sym == XKB_KEY_NoSymbol)
			return TRUE;
		return notify(input, "NotifyKeyboardKeysym", "iu", (int)sym, 1U) &&
		       notify(input, "NotifyKeyboardKeysym", "iu", (int)sym, 0U);
	}
	const KeyStroke key = lookup_char(input, ch);
	if (!key.code || input->pressed[key.code])
		return TRUE;
	const BOOL left = input->pressed[KEY_LEFTSHIFT];
	const BOOL right = input->pressed[KEY_RIGHTSHIFT];
	const BOOL level3 = input->pressed[KEY_RIGHTALT];
	return set_down(input, KEY_RIGHTSHIFT, key.shift && right) &&
	       set_down(input, KEY_LEFTSHIFT, key.shift && !right) &&
	       set_down(input, KEY_RIGHTALT, key.level3) && set_down(input, key.code, TRUE) &&
	       set_down(input, key.code, FALSE) && set_down(input, KEY_RIGHTALT, level3) &&
	       set_down(input, KEY_LEFTSHIFT, left) && set_down(input, KEY_RIGHTSHIFT, right);
}

static BOOL process_key(PortalInput* input, const InputAction* action)
{
	if (!(input->stream.devices & PORTAL_KEYBOARD) || paused(input->keyboard))
		return TRUE;
	const BOOL down = !(action->flags & KBD_FLAGS_RELEASE);
	if (action->kind == INPUT_SYNC)
	{
		input->surrogate = 0;
		return !input->keymap || !input->modifiersKnown ||
		       (sync_lock(input, XKB_MOD_NAME_CAPS, KEY_CAPSLOCK,
		                  (action->flags & KBD_SYNC_CAPS_LOCK) != 0) &&
		        sync_lock(input, XKB_MOD_NAME_NUM, KEY_NUMLOCK,
		                  (action->flags & KBD_SYNC_NUM_LOCK) != 0));
	}
	if (action->kind == INPUT_KEY)
		return set_down(input, evdev_key(action->flags, action->code), down);
	if (!down)
		return TRUE;

	UINT32 ch = action->code;
	const UINT32 high = input->surrogate;
	input->surrogate = 0;
	if (ch >= 0xD800 && ch <= 0xDBFF)
	{
		input->surrogate = (UINT16)ch;
		return TRUE;
	}
	if (ch >= 0xDC00 && ch <= 0xDFFF)
	{
		if (!high)
			return TRUE;
		ch = 0x10000 + ((high - 0xD800) << 10) + ch - 0xDC00;
	}
	return type_char(input, ch);
}

static BOOL wheel(PortalInput* input, UINT32 flags)
{
	const UINT32 axis = (flags & PTR_FLAGS_HWHEEL) ? 1 : 0;
	int delta = (int)(flags & 0xFF) - ((flags & PTR_FLAGS_WHEEL_NEGATIVE) ? 256 : 0);
	if (!axis)
		delta = -delta;
	if (input->ei)
	{
		if (input->scroll && !paused(input->scroll))
		{
			ei_device_scroll_discrete(input->scroll, axis ? delta : 0, axis ? 0 : delta);
			frame(input, input->scroll);
		}
		return TRUE;
	}
	input->wheel[axis] += delta;
	const int steps = input->wheel[axis] / 120;
	input->wheel[axis] %= 120;
	if (input->native && steps)
	{
		zwlr_virtual_pointer_v1_axis_discrete(input->virtualPointer, GetTickCount(), axis,
		                                      wl_fixed_from_int(steps * 15), steps);
		zwlr_virtual_pointer_v1_axis_source(input->virtualPointer, WL_POINTER_AXIS_SOURCE_WHEEL);
		zwlr_virtual_pointer_v1_frame(input->virtualPointer);
		return TRUE;
	}
	return !steps || notify(input, "NotifyPointerAxisDiscrete", "ui", axis, steps);
}

static BOOL process_pointer(PortalInput* input, const InputAction* action)
{
	if (!(input->stream.devices & PORTAL_POINTER))
		return TRUE;
	const UINT32 flags = action->flags;
	const BOOL extended = action->kind == INPUT_EXTENDED;
	const BOOL down = (flags & (extended ? PTR_XFLAGS_DOWN : PTR_FLAGS_DOWN)) != 0;
	if (!extended && (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)))
		return wheel(input, flags);

	if (action->kind == INPUT_RELATIVE)
	{
		__atomic_store_n(&input->shadow->pointerInput, (LONG64)GetTickCount64(), __ATOMIC_RELAXED);
		if (input->native)
		{
			zwlr_virtual_pointer_v1_motion(input->virtualPointer, GetTickCount(),
			                               wl_fixed_from_int(action->x),
			                               wl_fixed_from_int(action->y));
			zwlr_virtual_pointer_v1_frame(input->virtualPointer);
		}
		else if (input->ei)
		{
			if (input->relative && !paused(input->relative))
			{
				ei_device_pointer_motion(input->relative, action->x, action->y);
				frame(input, input->relative);
			}
		}
		else if (!notify(input, "NotifyPointerMotion", "dd", (double)action->x, (double)action->y))
			return FALSE;
	}
	else
	{
		double x = 0, y = 0;
		if (normalize_pointer(&input->shadow->content, action, &x, &y) &&
		    (!input->ei || (input->absolute && !paused(input->absolute))))
		{
			__atomic_store_n(&input->shadow->pointerInput, (LONG64)GetTickCount64(),
			                 __ATOMIC_RELAXED);
			to_logical(input, input->pointerRegion, FALSE, &x, &y);
			if (input->native)
			{
				zwlr_virtual_pointer_v1_motion_absolute(
				    input->virtualPointer, GetTickCount(), (uint32_t)(x + 0.5), (uint32_t)(y + 0.5),
				    (uint32_t)input->stream.width, (uint32_t)input->stream.height);
				zwlr_virtual_pointer_v1_frame(input->virtualPointer);
			}
			else if (input->ei)
			{
				ei_device_pointer_motion_absolute(input->absolute, x, y);
				frame(input, input->absolute);
			}
			else if (!notify(input, "NotifyPointerMotionAbsolute", "udd", input->stream.node, x, y))
				return FALSE;
		}
		else if (down)
			return TRUE; /* Ignore padding, but never strand an existing drag. */
	}
	if (extended)
		return (!(flags & PTR_XFLAGS_BUTTON1) || set_down(input, BTN_SIDE, down)) &&
		       (!(flags & PTR_XFLAGS_BUTTON2) || set_down(input, BTN_EXTRA, down));
	return (!(flags & PTR_FLAGS_BUTTON1) || set_down(input, BTN_LEFT, down)) &&
	       (!(flags & PTR_FLAGS_BUTTON2) || set_down(input, BTN_RIGHT, down)) &&
	       (!(flags & PTR_FLAGS_BUTTON3) || set_down(input, BTN_MIDDLE, down));
}

static BOOL process_touch(PortalInput* input, const InputAction* action)
{
	const UINT32 slot = action->code;
	if (!(input->stream.devices & PORTAL_TOUCH) || slot >= CONTACTS ||
	    (input->ei && (!input->touch || paused(input->touch))))
		return TRUE;
	if (action->flags == SHADOW_TOUCH_FRAME)
	{
		if (input->touch)
			frame(input, input->touch);
		return TRUE;
	}
	const BOOL down = action->flags == SHADOW_TOUCH_DOWN;
	if (input->touching[slot] == down)
		return TRUE;
	if (action->flags == SHADOW_TOUCH_UP)
	{
		if (input->ei)
		{
			ei_touch_up(input->contacts[slot]);
			input->contacts[slot] = ei_touch_unref(input->contacts[slot]);
		}
		else if (!notify(input, "NotifyTouchUp", "u", slot))
			return FALSE;
		input->touching[slot] = FALSE;
		return TRUE;
	}

	double x = action->x / 65535.0;
	double y = action->y / 65535.0;
	to_logical(input, input->touchRegion, TRUE, &x, &y);
	if (input->ei)
	{
		if (down)
		{
			input->contacts[slot] = ei_device_touch_new(input->touch);
			if (!input->contacts[slot])
				return FALSE;
			ei_touch_down(input->contacts[slot], x, y);
		}
		else
			ei_touch_motion(input->contacts[slot], x, y);
	}
	else if (!notify(input, down ? "NotifyTouchDown" : "NotifyTouchMotion", "uudd",
	                 input->stream.node, slot, x, y))
		return FALSE;
	input->touching[slot] = TRUE;
	return TRUE;
}

static BOOL release_all(PortalInput* input)
{
	input->surrogate = 0;
	input->wheel[0] = input->wheel[1] = 0;
	BOOL success = TRUE;
	for (UINT32 i = 0; i < KEY_CNT; i++)
	{
		if (input->pressed[i] && !set_down(input, i, FALSE))
			success = FALSE;
	}
	BOOL flush = FALSE;
	for (UINT32 i = 0; i < CONTACTS; i++)
	{
		if (!input->touching[i])
			continue;
		flush = TRUE;
		if (!process_touch(input, &(InputAction){ INPUT_TOUCH, SHADOW_TOUCH_UP, i, 0, 0 }))
			success = FALSE;
	}
	if (flush && input->touch)
		frame(input, input->touch);
	return success;
}

static void bind_seat(PortalInput* input, struct ei_seat* seat)
{
	if (input->stream.devices & PORTAL_KEYBOARD)
		ei_seat_bind_capabilities(seat, EI_DEVICE_CAP_KEYBOARD, NULL);
	if (input->stream.devices & PORTAL_POINTER)
		ei_seat_bind_capabilities(seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
		                          EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, NULL);
	if (input->stream.devices & PORTAL_TOUCH)
		ei_seat_bind_capabilities(seat, EI_DEVICE_CAP_TOUCH, NULL);
}

static BOOL claim(struct ei_device** target, struct ei_device* device,
                  enum ei_device_capability cap)
{
	if (*target || !ei_device_has_capability(device, cap))
		return FALSE;
	*target = ei_device_ref(device);
	return TRUE;
}

static void pause_device(PortalInput* input, struct ei_device* device)
{
	if (device == input->keyboard || device == input->touch || device == input->absolute ||
	    device == input->relative || device == input->scroll || device == input->button)
		ei_device_set_user_data(device, input);
}

static void resume_device(PortalInput* input, struct ei_device* device)
{
	if (paused(device))
	{
		ei_device_set_user_data(device, NULL);
		portal_input_disconnect(input->shadow);
		return;
	}
	BOOL used = FALSE;
	if ((input->stream.devices & PORTAL_KEYBOARD) &&
	    claim(&input->keyboard, device, EI_DEVICE_CAP_KEYBOARD))
	{
		read_keymap(input);
		used = TRUE;
	}
	struct ei_region* region = match_region(device, &input->stream);
	if (input->stream.devices & PORTAL_POINTER)
	{
		if (region && claim(&input->absolute, device, EI_DEVICE_CAP_POINTER_ABSOLUTE))
		{
			input->pointerRegion = region;
			used = TRUE;
		}
		used |= claim(&input->relative, device, EI_DEVICE_CAP_POINTER);
		used |= claim(&input->button, device, EI_DEVICE_CAP_BUTTON);
		used |= claim(&input->scroll, device, EI_DEVICE_CAP_SCROLL);
	}
	if ((input->stream.devices & PORTAL_TOUCH) && region &&
	    claim(&input->touch, device, EI_DEVICE_CAP_TOUCH))
	{
		input->touchRegion = region;
		used = TRUE;
	}
	if (used)
		ei_device_start_emulating(device, ++input->sequence);
}

/* Removal discards the old device's state. Never inject releases into a
 * replacement with the same capabilities. */
static void drop_device(PortalInput* input, struct ei_device* device)
{
	if (input->keyboard == device)
	{
		xkb_keymap_unref(input->keymap);
		input->keymap = NULL;
		input->modifiersKnown = FALSE;
		input->locked = input->group = 0;
		input->surrogate = 0;
		memset(input->pressed, 0, BTN_MOUSE * sizeof(input->pressed[0]));
		input->keyboard = ei_device_unref(device);
	}
	if (input->absolute == device)
	{
		input->pointerRegion = NULL;
		input->absolute = ei_device_unref(device);
	}
	if (input->button == device)
	{
		memset(&input->pressed[BTN_MOUSE], 0,
		       (BTN_JOYSTICK - BTN_MOUSE) * sizeof(input->pressed[0]));
		input->button = ei_device_unref(device);
	}
	if (input->scroll == device)
		input->scroll = ei_device_unref(device);
	if (input->relative == device)
		input->relative = ei_device_unref(device);
	if (input->touch == device)
	{
		for (size_t i = 0; i < CONTACTS; i++)
		{
			if (input->contacts[i])
				input->contacts[i] = ei_touch_unref(input->contacts[i]);
			input->touching[i] = FALSE;
		}
		input->touchRegion = NULL;
		input->touch = ei_device_unref(device);
	}
}

static BOOL dispatch_ei(PortalInput* input)
{
	ei_dispatch(input->ei);
	struct ei_event* event = NULL;
	while ((event = ei_get_event(input->ei)))
	{
		switch (ei_event_get_type(event))
		{
			case EI_EVENT_DISCONNECT:
				ei_event_unref(event);
				WLog_WARN(TAG, "RemoteDesktop EIS connection closed");
				return FALSE;
			case EI_EVENT_SEAT_ADDED:
				bind_seat(input, ei_event_get_seat(event));
				break;
			case EI_EVENT_DEVICE_RESUMED:
				resume_device(input, ei_event_get_device(event));
				break;
			case EI_EVENT_DEVICE_PAUSED:
				pause_device(input, ei_event_get_device(event));
				break;
			case EI_EVENT_DEVICE_REMOVED:
				drop_device(input, ei_event_get_device(event));
				break;
			case EI_EVENT_KEYBOARD_MODIFIERS:
				if (!input->keyboard || ei_event_get_device(event) == input->keyboard)
				{
					input->locked = ei_event_keyboard_get_xkb_mods_locked(event);
					input->group = ei_event_keyboard_get_xkb_group(event);
					input->modifiersKnown = TRUE;
				}
				break;
			default:
				break;
		}
		ei_event_unref(event);
	}
	return TRUE;
}

static BOOL apply_action(PortalInput* input, const InputAction* action)
{
	switch (action->kind)
	{
		case INPUT_KEY:
		case INPUT_UNICODE:
		case INPUT_SYNC:
			return process_key(input, action);
		case INPUT_MOUSE:
		case INPUT_EXTENDED:
		case INPUT_RELATIVE:
			return process_pointer(input, action);
		case INPUT_TOUCH:
			return process_touch(input, action);
		default:
			return FALSE;
	}
}

static BOOL dispatch_input(PortalShadow* shadow)
{
	PortalInput* queue = shadow->input;
	if (!queue)
		return TRUE;
	PortalInput* input = shadow->virtualOutput ? shadow->virtualOutput->input : queue;
	if (input != queue && queue->ei && !dispatch_ei(queue))
		return FALSE;
	if (input->ei && !dispatch_ei(input))
		return FALSE;

	/* Bound work per wake so a busy peer cannot starve lock and revocation
	 * notifications. Never hold the queue lock while sending IPC. */
	for (size_t i = 0; i < 128; i++)
	{
		pthread_mutex_lock(&queue->mutex);
		const BOOL reset = queue->reset;
		queue->reset = FALSE;
		if (!portal_shadow_interactive(shadow))
		{
			queue->count = 0;
			pthread_mutex_unlock(&queue->mutex);
			const BOOL ok = release_all(input);
			if (input->native)
				stop_native(input);
			return ok;
		}
		const BOOL pending = queue->count > 0;
		InputAction action = { 0 };
		if (pending)
		{
			action = queue->queue[queue->head];
			queue->head = (queue->head + 1) % QUEUE_SIZE;
			queue->count--;
		}
		pthread_mutex_unlock(&queue->mutex);
		if (reset && !release_all(input))
			return FALSE;
		if (input->native)
		{
			if (reset)
				stop_native(input);
			if (!input->virtualKeyboard && !start_native(input))
				return FALSE;
		}
		if (!pending)
			return TRUE;
		if (!apply_action(input, &action))
			return FALSE;
	}
	portal_shadow_wake(shadow);
	return TRUE;
}

BOOL portal_input_dispatch(PortalShadow* shadow)
{
	if (!dispatch_input(shadow))
		return FALSE;
	const PortalInput* input = shadow->virtualOutput ? shadow->virtualOutput->input : shadow->input;
	/* Never leave input buffered for the next poll timeout. Backpressure
	 * means a stalled compositor, so terminate instead of replaying later. */
	return !input || !input->native || wl_display_flush(input->native->display) >= 0;
}

int portal_input_fd(PortalShadow* shadow)
{
	return shadow->input && shadow->input->ei ? ei_get_fd(shadow->input->ei) : -1;
}

/* The peer may query touch geometry from a different thread. Publish a
 * coherent copy without exposing a borrowed pointer to a transient head. */
void portal_input_set_layout(PortalShadow* shadow, const PortalShadow* head)
{
	PortalInput* input = shadow->input;
	const PortalStream* stream = portal_session_stream(head->session);
	pthread_mutex_lock(&input->mutex);
	input->touchContent = head->content;
	input->desktopWidth = head->paddedWidth;
	input->desktopHeight = head->paddedHeight;
	input->allowPen = stream->singleOutput;
	input->allowTouch = (stream->devices & PORTAL_TOUCH) != 0;
	pthread_mutex_unlock(&input->mutex);
}

BOOL portal_input_init(PortalShadow* shadow)
{
	const PortalStream* stream = portal_session_stream(shadow->session);
	if (!stream || stream->width < 1 || stream->height < 1)
		return FALSE;
	PortalInput* input = calloc(1, sizeof(*input));
	if (!input)
		return FALSE;
	if (pthread_mutex_init(&input->mutex, NULL))
	{
		free(input);
		return FALSE;
	}
	input->shadow = shadow;
	input->stream = *stream;
	if (stream->hyprland && !prepare_native(input))
		goto fail;
	const int fd = portal_session_take_eis_fd(shadow->session);
	if (fd >= 0)
	{
		input->ei = ei_new_sender(input);
		if (!input->ei)
		{
			close(fd);
			goto fail;
		}
		ei_configure_name(input->ei, "Console RDP");
		if (ei_setup_backend_fd(input->ei, fd) < 0)
			goto fail;
	}
	shadow->eis = input->ei != NULL;
	shadow->input = input;
	portal_input_set_layout(shadow, shadow);
	shadow->common.KeyboardEvent = keyboard;
	shadow->common.UnicodeKeyboardEvent = unicode_key;
	shadow->common.SynchronizeEvent = synchronize;
	shadow->common.MouseEvent = mouse;
	shadow->common.ExtendedMouseEvent = extended_mouse;
	shadow->common.RelMouseEvent = relative_mouse;
	shadow->common.touchBackend = input->native ? NULL : &portalTouch;
	WLog_INFO(TAG, "Input via %s, devices 0x%" PRIx32,
	          input->native ? "virtual"
	          : shadow->eis ? "EIS"
	                        : "RemoteDesktop Notify",
	          stream->devices);
	return TRUE;
fail:
	xkb_keymap_unref(input->keymap);
	if (input->ei)
		ei_unref(input->ei);
	pthread_mutex_destroy(&input->mutex);
	free(input);
	return FALSE;
}

void portal_input_uninit(PortalShadow* shadow)
{
	PortalInput* input = shadow->input;
	if (!input)
		return;
	shadow->input = NULL;
	(void)release_all(input);
	if (input->native)
	{
		stop_native(input);
		xkb_keymap_unref(input->keymap);
		(void)wl_display_flush(input->native->display);
	}
	if (input->ei)
	{
		struct ei_device** devices[] = { &input->keyboard, &input->button,   &input->scroll,
			                             &input->relative, &input->absolute, &input->touch };
		for (size_t i = 0; i < ARRAYSIZE(devices); i++)
		{
			if (*devices[i])
			{
				if (!paused(*devices[i]))
					ei_device_stop_emulating(*devices[i]);
				drop_device(input, *devices[i]);
			}
		}
		ei_unref(input->ei);
	}
	pthread_mutex_destroy(&input->mutex);
	free(input);
}

/* Drain replacement EIS devices only after output identity and dimensions have
 * been confirmed. Do not admit input while libei still maps to the old head. */
BOOL portal_input_rebind(PortalShadow* head)
{
	PortalInput* input = head->input;
	const PortalStream* stream = portal_session_stream(head->session);
	if (!input || !stream || !stream->dynamic)
		return FALSE;
	input->stream = *stream;
	if (!input->ei)
		return TRUE;
	const UINT64 end = GetTickCount64() + 1600;
	do
	{
		if (!dispatch_ei(input) || !portal_session_dispatch(head->session, FALSE) ||
		    portal_session_locked(head->session))
			return FALSE;
		if (input->absolute && !paused(input->absolute) && input->button &&
		    !paused(input->button) && input->keyboard && !paused(input->keyboard) &&
		    input->pointerRegion && match_region(input->absolute, stream) == input->pointerRegion &&
		    (!(stream->devices & PORTAL_TOUCH) ||
		     (input->touch && !paused(input->touch) && input->touchRegion &&
		      match_region(input->touch, stream) == input->touchRegion)))
			return TRUE;
		struct pollfd fd = { ei_get_fd(input->ei), POLLIN, 0 };
		if (poll(&fd, 1, 20) < 0 && errno != EINTR)
			return FALSE;
	} while (GetTickCount64() < end);
	WLog_WARN(TAG,
	          "Virtual EIS not ready after resize: keyboard %d, absolute %d, "
	          "pointer region %d, touch %d",
	          !!input->keyboard, !!input->absolute, !!input->pointerRegion, !!input->touch);
	return FALSE;
}

/* On a new virtual desktop the pointer can still be over the physical
 * mirror. Move it to the approved head once, so a client that has not yet
 * sent a motion event can open applications on the remote screen. */
BOOL portal_input_center(PortalShadow* head)
{
	PortalInput* input = head->input;
	if (!input || !input->stream.dynamic || !head->physical ||
	    portal_session_locked(head->session) || portal_session_locked(head->physical->session))
		return FALSE;
	if (input->native && !input->virtualPointer && !start_native(input))
		return FALSE;
	const InputAction center = { INPUT_MOUSE, PTR_FLAGS_MOVE, 0, (int)head->width / 2,
		                         (int)head->height / 2 };
	return process_pointer(input, &center) &&
	       (!input->native || wl_display_flush(input->native->display) >= 0);
}
