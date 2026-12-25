/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_SESSION_H
#define FREERDP_SHADOW_PORTAL_SESSION_H

#include <winpr/wtypes.h>
#include <systemd/sd-bus.h>

typedef struct portal_session PortalSession;

typedef struct
{
	BOOL kde, hyprland, nativeInput, nativeClipboard, touch, clipboard, useEis, embedCursor;
	const char* monitor;
	const char* stateDir;
	int cancelFd;
	/* Dynamic sessions use a separate restore token and one virtual source.
	 * Only the explicit local approval path may request a new grant. */
	BOOL dynamic, authorize;
	UINT32 width, height;
} PortalSessionOptions;

typedef struct
{
	UINT32 node, devices, cursorMode;
	UINT64 serial;
	int x, y, width, height;
	BOOL clipboard, singleOutput, kde, hyprland, dynamic;
	char mapping[256], connector[256];
} PortalStream;

/* Only the owner thread may use these borrowed protocol objects. */
typedef struct
{
	struct wl_display* display;
	struct wl_seat* seat;
	struct wl_output* output;
	struct zwp_virtual_keyboard_manager_v1* keyboard;
	struct zwlr_virtual_pointer_manager_v1* pointer;
	struct zwlr_data_control_manager_v1* clipboard;
} PortalNative;

const PortalNative* portal_session_native(PortalSession* session);

/* The subsystem thread owns the session and both event sources. Descriptors
 * returned by take_* transfer ownership to the caller. All others are borrowed. */
PortalSession* portal_session_open(const PortalSessionOptions* options);
void portal_session_close(PortalSession* session);
BOOL portal_session_denied(void);
BOOL portal_session_revoked(PortalSession* session);
BOOL portal_session_suspended(PortalSession* session);
BOOL portal_session_locked(PortalSession* session);
sd_bus* portal_session_bus(PortalSession* session);
const char* portal_session_path(PortalSession* session);
const PortalStream* portal_session_stream(PortalSession* session);
int portal_session_take_pipewire_fd(PortalSession* session);
int portal_session_take_eis_fd(PortalSession* session);
int portal_session_wayland_fd(PortalSession* session);
BOOL portal_session_dispatch(PortalSession* session, BOOL waylandReadable);
int portal_session_list_monitors(void);
BOOL portal_session_expect_head(PortalSession* session);
BOOL portal_session_commit_head(PortalSession* physical, PortalSession* child, UINT32 w, UINT32 h);
BOOL portal_session_retire_head(PortalSession* session);
struct wl_display* portal_session_display(PortalSession* session);
struct wl_output* portal_session_output(PortalSession* session);

#endif /* FREERDP_SHADOW_PORTAL_SESSION_H */
