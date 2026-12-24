/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include "portal_input.h"
#include "portal_data_control.h"

static BOOL announced;
static UINT32 request;

BOOL portal_shadow_interactive(PortalShadow* p)
{
	return p->interactive && !p->locked;
}

void portal_shadow_wake(PortalShadow* p)
{
	assert(p);
}

BOOL shadow_clipboard_session_changed(rdpShadowServer* server, const char* const* types,
                                      size_t count)
{
	assert(server && count == 1 && !strcmp(types[0], "text/plain"));
	announced = TRUE;
	return TRUE;
}

BOOL shadow_clipboard_session_request(rdpShadowServer* server, UINT32 serial, const char* type)
{
	assert(server && !request && !strcmp(type, "text/plain"));
	request = serial;
	return TRUE;
}

void test_native(PortalSession* session)
{
	rdpShadowServer server = { .authentication = TRUE, .mayInteract = TRUE, .mayView = TRUE };
	PortalShadow p = { .common = { .server = &server },
		               .session = session,
		               .content = { 0, 90, 3840, 2250 } };
	rdpShadowClient client = {
		.server = &server, .activated = TRUE, .mayInteract = TRUE, .mayView = TRUE
	};
	struct wl_display* display = portal_session_native(session)->display;
	rdpShadowSubsystem* sub = &p.common;
	assert(portal_input_init(&p) && !p.eis && !sub->touchBackend);
	PortalDataControl* c = portal_data_control_new(&p);
	assert(c && portal_data_control_dispatch(c));
	assert(sub->KeyboardEvent(sub, &client, 0, 0x1e));
	assert(portal_input_dispatch(&p) && wl_display_roundtrip(display) >= 0 && !announced);
	p.interactive = 1;
	assert(sub->UnicodeKeyboardEvent(sub, &client, 0, 'A'));
	assert(sub->MouseEvent(sub, &client, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 0, 0));
	assert(sub->MouseEvent(sub, &client, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 3839, 2249));
	assert(sub->MouseEvent(sub, &client, PTR_FLAGS_WHEEL | 120, 0, 0));
	assert(portal_input_dispatch(&p) && portal_data_control_dispatch(c));
	assert(wl_display_roundtrip(display) >= 0 && announced);
	assert(portal_data_control_read(c, "image/png") == -1);
	int fd = portal_data_control_read(c, "text/plain");
	char buf[4];
	assert(fd >= 0 && wl_display_roundtrip(display) >= 0 && read(fd, buf, sizeof(buf)) == 4);
	assert(!memcmp(buf, "host", 4));
	close(fd);
	char* mimes[] = { "text/plain", NULL };
	portal_data_control_offer(c, mimes);
	assert(wl_display_roundtrip(display) >= 0 && request);
	assert(portal_data_control_write(c, request + 1) == -1);
	fd = portal_data_control_write(c, request);
	assert(fd >= 0 && write(fd, "peer", 4) == 4);
	close(fd);
	assert(portal_data_control_write(c, request) < 0);
	p.interactive = 0;
	portal_input_disconnect(&p);
	assert(portal_input_dispatch(&p) && portal_data_control_dispatch(c));
	assert(wl_display_roundtrip(display) >= 0);
	portal_data_control_free(c);
	portal_input_uninit(&p);
}
