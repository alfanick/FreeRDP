/* SPDX-License-Identifier: Apache-2.0 */
/* No desktop or input devices. Test an in-process EIS compositor and
 * inspect the D-Bus fallback on a private socket pair. */
#undef NDEBUG
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/socket.h>
#include <libeis.h>
#include <systemd/sd-bus.h>

static int capture(sd_bus* bus, sd_bus_message* msg, uint64_t* cookie);
#define sd_bus_send capture
#include "../Portal/portal_input.c"
#undef sd_bus_send

struct portal_session
{
	PortalStream stream;
	sd_bus* bus;
	int fd;
};

/* Only EIS and Notify input are under test. No compositor event source. */
BOOL portal_session_dispatch(PortalSession* session, BOOL waylandReadable)
{
	assert(session && !waylandReadable);
	return TRUE;
}
BOOL portal_session_locked(PortalSession* session)
{
	assert(session);
	return FALSE;
}
BOOL portal_shadow_interactive(PortalShadow* p)
{
	return p->interactive && !p->locked;
}
void portal_shadow_wake(PortalShadow* p)
{
	assert(p);
}
const PortalStream* portal_session_stream(PortalSession* s)
{
	return &s->stream;
}
const PortalNative* portal_session_native(PortalSession* s)
{
	(void)s;
	return NULL;
}
const char* portal_session_path(PortalSession* s)
{
	assert(s);
	return "/test/session";
}
sd_bus* portal_session_bus(PortalSession* s)
{
	return s->bus;
}
int portal_session_take_eis_fd(PortalSession* s)
{
	const int fd = s->fd;
	s->fd = -1;
	return fd;
}

static const char* methods[] = { "NotifyPointerMotionAbsolute", "NotifyPointerButton",
	                             "NotifyPointerAxisDiscrete",   "NotifyTouchDown",
	                             "NotifyKeyboardKeysym",        "NotifyKeyboardKeysym",
	                             "NotifyPointerButton",         "NotifyTouchUp" };
static size_t calls;

static int capture(sd_bus* bus, sd_bus_message* msg, uint64_t* cookie)
{
	assert(bus && !cookie && calls < ARRAYSIZE(methods));
	assert(sd_bus_message_seal(msg, calls + 1, 0) >= 0);
	assert(sd_bus_message_rewind(msg, TRUE) >= 0);
	assert(!sd_bus_message_get_expect_reply(msg));
	assert(
	    sd_bus_message_is_method_call(msg, "org.freedesktop.portal.RemoteDesktop", methods[calls]));
	const char* path = NULL;
	assert(sd_bus_message_read(msg, "o", &path) > 0 && !strcmp(path, "/test/session"));
	assert(sd_bus_message_skip(msg, "a{sv}") > 0);
	double x = 0, y = 0;
	UINT32 node = 0, slot = 0;
	int i = 0;
	switch (calls)
	{
		case 0:
			assert(sd_bus_message_read(msg, "udd", &node, &x, &y) > 0);
			assert(node == 42 && x == 1919 && y == 1079);
			break;
		case 1:
		case 6:
			assert(sd_bus_message_read(msg, "iu", &i, &slot) > 0);
			assert(i == BTN_LEFT && slot == (calls == 1));
			break;
		case 2:
			assert(sd_bus_message_read(msg, "ui", &slot, &i) > 0 && slot == 0 && i == -1);
			break;
		case 3:
			assert(sd_bus_message_read(msg, "uudd", &node, &slot, &x, &y) > 0);
			assert(node == 42 && slot == 1 && x == 3839 && y == 1079);
			break;
		case 4:
		case 5:
			assert(sd_bus_message_read(msg, "iu", &i, &slot) > 0);
			assert((UINT32)i == xkb_utf32_to_keysym(0x1F60A) && slot == (calls == 4));
			break;
		case 7:
			assert(sd_bus_message_read(msg, "u", &slot) > 0 && slot == 1);
			break;
	}
	assert(sd_bus_message_at_end(msg, TRUE) > 0);
	calls++;
	return 1;
}

static void test_legacy(PortalShadow* p, rdpShadowClient* client)
{
	int sockets[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
	sd_bus* bus = NULL;
	assert(sd_bus_new(&bus) >= 0);
	assert(sd_bus_set_fd(bus, sockets[0], sockets[0]) >= 0);
	assert(sd_bus_start(bus) >= 0);
	p->session->bus = bus;
	assert(portal_input_init(p) && !p->eis);
	rdpShadowSubsystem* sub = &p->common;
	assert(sub->MouseEvent(sub, client, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 0, 0));
	assert(sub->MouseEvent(sub, client, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 3839, 2249));
	assert(sub->MouseEvent(sub, client, PTR_FLAGS_WHEEL | 60, 0, 0));
	assert(sub->MouseEvent(sub, client, PTR_FLAGS_WHEEL | 60, 0, 0));
	assert(sub->touchBackend->contact(sub, SHADOW_TOUCH_DOWN, 1, 65535, 65535));
	assert(sub->UnicodeKeyboardEvent(sub, client, 0, 0xD83D));
	assert(sub->UnicodeKeyboardEvent(sub, client, KBD_FLAGS_RELEASE, 0xD83D));
	assert(sub->UnicodeKeyboardEvent(sub, client, 0, 0xDE0A));
	assert(portal_input_dispatch(p) && calls == 6);
	assert(sub->KeyboardEvent(sub, client, 0, 0x1E));
	portal_input_disconnect(p);
	assert(portal_input_dispatch(p) && calls == ARRAYSIZE(methods));
	portal_input_uninit(p);
	p->session->bus = sd_bus_close_unref(bus);
	close(sockets[1]);
}

static void add_keymap(struct eis_device* device)
{
	struct xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	assert(ctx);
	struct xkb_keymap* map = xkb_keymap_new_from_names(
	    ctx, &(struct xkb_rule_names){ .layout = "us,pl" }, XKB_KEYMAP_COMPILE_NO_FLAGS);
	assert(map);
	char* data = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
	FILE* file = tmpfile();
	assert(file && data);
	const size_t size = strlen(data) + 1;
	assert(fwrite(data, 1, size, file) == size && !fflush(file));
	struct eis_keymap* keymap =
	    eis_device_new_keymap(device, EIS_KEYMAP_TYPE_XKB, fileno(file), size);
	assert(keymap);
	eis_keymap_add(keymap);
	eis_keymap_unref(keymap);
	fclose(file);
	free(data);
	xkb_keymap_unref(map);
	xkb_context_unref(ctx);
}

static struct eis_device* pointerDevice;
static BOOL multiOutput;
static void add_device(struct eis_seat* seat, BOOL keys)
{
	struct eis_device* device = eis_seat_new_device(seat);
	assert(device);
	eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
	eis_device_configure_name(device, keys ? "Test keyboard" : "Test pointer");
	if (keys)
	{
		eis_device_configure_capability(device, EIS_DEVICE_CAP_KEYBOARD);
		add_keymap(device);
	}
	else
	{
		pointerDevice = eis_device_ref(device);
		eis_device_configure_capability(device, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
		eis_device_configure_capability(device, EIS_DEVICE_CAP_TOUCH);
		eis_device_configure_capability(device, EIS_DEVICE_CAP_BUTTON);
		for (int i = multiOutput ? 0 : 1; i < 2; i++)
		{
			struct eis_region* region = eis_device_new_region(device);
			assert(region);
			eis_region_set_size(region, 1920, 1080);
			eis_region_set_offset(region, i * 1920, 0);
			eis_region_set_mapping_id(region, i ? "selected" : "other");
			eis_region_add(region);
			eis_region_unref(region);
		}
	}
	eis_device_add(device);
	eis_device_resume(device);
	eis_device_unref(device);
}

static int keys, buttons, motion, downs, ups;

static void dispatch_test_server(struct eis* server)
{
	eis_dispatch(server);
	struct eis_event* event = NULL;
	while ((event = eis_get_event(server)))
	{
		switch (eis_event_get_type(event))
		{
			case EIS_EVENT_CLIENT_CONNECT:
			{
				struct eis_client* client = eis_event_get_client(event);
				assert(eis_client_is_sender(client));
				eis_client_connect(client);
				struct eis_seat* seat = eis_client_new_seat(client, "test");
				assert(seat);
				eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
				eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON);
				eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
				eis_seat_configure_capability(seat, EIS_DEVICE_CAP_TOUCH);
				eis_seat_add(seat);
				eis_seat_unref(seat);
				break;
			}
			case EIS_EVENT_SEAT_BIND:
				if (eis_event_seat_has_capability(event, EIS_DEVICE_CAP_TOUCH))
				{
					assert(eis_event_seat_has_capability(event, EIS_DEVICE_CAP_KEYBOARD));
					assert(eis_event_seat_has_capability(event, EIS_DEVICE_CAP_POINTER_ABSOLUTE));
					add_device(eis_event_get_seat(event), TRUE);
					add_device(eis_event_get_seat(event), FALSE);
				}
				break;
			case EIS_EVENT_KEYBOARD_KEY:
			{
				static const UINT32 sequence[] = { KEY_LEFTSHIFT, KEY_A,         KEY_A,
					                               KEY_LEFTSHIFT, KEY_RIGHTCTRL, KEY_RIGHTCTRL };
				assert(keys < (int)ARRAYSIZE(sequence));
				assert(eis_event_keyboard_get_key(event) == sequence[keys]);
				assert(eis_event_keyboard_get_key_is_press(event) == (keys < 2 || keys == 4));
				keys++;
				break;
			}
			case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
				assert(eis_event_pointer_get_absolute_x(event) == 3839);
				assert(eis_event_pointer_get_absolute_y(event) == 1079);
				motion++;
				break;
			case EIS_EVENT_BUTTON_BUTTON:
				assert(eis_event_button_get_button(event) == BTN_LEFT);
				assert(eis_event_button_get_is_press(event) == (buttons == 0));
				buttons++;
				break;
			case EIS_EVENT_TOUCH_DOWN:
				assert(eis_event_touch_get_x(event) == (downs ? 3839 : 1920));
				assert(eis_event_touch_get_y(event) == (downs ? 1079 : 0));
				downs++;
				break;
			case EIS_EVENT_TOUCH_UP:
				ups++;
				break;
			default:
				break;
		}
		eis_event_unref(event);
	}
}

static void test_eis(PortalShadow* p, rdpShadowClient* client)
{
	/* Match the session's runtime compatibility check. Older libei uses
	 * Notify for multi-output touch (covered in test_legacy). */
	multiOutput = dlsym(RTLD_DEFAULT, "ei_disconnect") != NULL;
	p->session->stream.singleOutput = !multiOutput;
	struct eis* server = eis_new(NULL);
	assert(server && eis_setup_backend_fd(server) == 0);
	p->session->fd = eis_backend_fd_add_client(server);
	assert(p->session->fd >= 0);
	assert(portal_input_init(p) && p->eis && portal_input_fd(p) >= 0);
	for (int i = 0; i < 32; i++)
	{
		dispatch_test_server(server);
		assert(portal_input_dispatch(p));
	}
	assert(p->input->keymap && p->input->absolute && p->input->touch);
	/* Monitor changes can replace the EIS device without a new session. */
	struct eis_seat* seat = eis_seat_ref(eis_device_get_seat(pointerDevice));
	eis_device_remove(pointerDevice);
	eis_device_unref(pointerDevice);
	for (int i = 0; i < 32; i++)
	{
		dispatch_test_server(server);
		assert(portal_input_dispatch(p));
	}
	assert(!p->input->absolute && !p->input->touch && !p->input->button);
	add_device(seat, FALSE);
	eis_seat_unref(seat);
	for (int i = 0; i < 32; i++)
	{
		dispatch_test_server(server);
		assert(portal_input_dispatch(p));
	}
	assert(p->input->absolute && p->input->touch && p->input->button);
	eis_device_unref(pointerDevice);
	p->input->group = 1;
	const KeyStroke lower = lookup_char(p->input, 0x0105);
	const KeyStroke upper = lookup_char(p->input, 0x0104);
	assert(lower.code == KEY_A && lower.level3 && !lower.shift);
	assert(upper.code == KEY_A && upper.level3 && upper.shift);
	p->input->group = 0;
	assert(!lookup_char(p->input, 0x0105).code);
	PortalStream wrong = p->session->stream;
	strcpy(wrong.mapping, "missing");
	assert(!match_region(p->input->absolute, &wrong));
	wrong.mapping[0] = 0;
	assert(match_region(p->input->absolute, &wrong) == p->input->pointerRegion);
	rdpShadowSubsystem* sub = &p->common;
	client->inLobby = TRUE;
	assert(sub->KeyboardEvent(sub, client, 0, 0x1E));
	client->inLobby = FALSE;
	assert(sub->UnicodeKeyboardEvent(sub, client, 0, 'A'));
	assert(sub->KeyboardEvent(sub, client, KBD_FLAGS_EXTENDED, 0x1D));
	for (int i = 0; i < 10000; i++)
		assert(sub->MouseEvent(sub, client, PTR_FLAGS_MOVE, 3839, 2249));
	assert(sub->MouseEvent(sub, client, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 3839, 2249));
	assert(sub->touchBackend->contact(sub, SHADOW_TOUCH_DOWN, 0, 0, 0));
	assert(sub->touchBackend->contact(sub, SHADOW_TOUCH_DOWN, 1, 65535, 65535));
	assert(sub->touchBackend->contact(sub, SHADOW_TOUCH_FRAME, 0, 0, 0));
	assert(portal_input_dispatch(p));
	dispatch_test_server(server);
	assert(keys == 5 && buttons == 1 && motion == 2 && downs == 2);
	/* A paused keyboard must retain its pending release over a lock. */
	pause_device(p->input, p->input->keyboard);
	p->locked = TRUE;
	assert(sub->KeyboardEvent(sub, client, 0, 0x1E));
	assert(portal_input_dispatch(p));
	dispatch_test_server(server);
	assert(keys == 5 && buttons == 2 && ups == 2);
	p->locked = FALSE;
	resume_device(p->input, p->input->keyboard);
	assert(portal_input_dispatch(p));
	dispatch_test_server(server);
	assert(keys == 6);
	portal_input_uninit(p);
	dispatch_test_server(server);
	eis_unref(server);
}

int main(void)
{
	PortalSession session = { .stream = { .node = 42,
		                                  .devices = 7,
		                                  .x = 1920,
		                                  .width = 1920,
		                                  .height = 1080,
		                                  .kde = TRUE,
		                                  .mapping = "selected" },
		                      .fd = -1 };
	rdpShadowServer server = { .authentication = TRUE, .mayInteract = TRUE, .mayView = TRUE };
	PortalShadow p = { .common = { .server = &server },
		               .session = &session,
		               .interactive = 1,
		               .content = { 0, 90, 3840, 2250 } };
	rdpShadowClient client = {
		.server = &server, .activated = TRUE, .mayInteract = TRUE, .mayView = TRUE
	};
	test_legacy(&p, &client);
	test_eis(&p, &client);
	puts("Portal EIS and Notify input passed");
	return 0;
}
