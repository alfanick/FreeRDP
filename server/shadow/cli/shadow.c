/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/ssl.h>
#include <winpr/path.h>
#include <winpr/cmdline.h>
#include <winpr/winsock.h>

#include <winpr/tools/makecert.h>

#include <freerdp/server/shadow.h>
#include <freerdp/settings.h>

#include <freerdp/log.h>
#include "../shadow_bandwidth.h"
#define TAG SERVER_TAG("shadow")

WINPR_ATTR_NODISCARD
static const char* boolstr(BOOL val)
{
	return val ? "TRUE" : "FALSE";
}

static void dump_security_settings(const rdpSettings* settings)
{
	WINPR_ASSERT(settings);
	const BOOL nla = freerdp_settings_get_bool(settings, FreeRDP_NlaSecurity);
	const BOOL ext = freerdp_settings_get_bool(settings, FreeRDP_ExtSecurity);
	const BOOL tls = freerdp_settings_get_bool(settings, FreeRDP_TlsSecurity);
	const BOOL rdp = freerdp_settings_get_bool(settings, FreeRDP_RdpSecurity);
	const BOOL aad = freerdp_settings_get_bool(settings, FreeRDP_AadSecurity);
	const BOOL rdstls = freerdp_settings_get_bool(settings, FreeRDP_RdstlsSecurity);

	WLog_INFO(TAG, "security: RDP:%s, TLS:%s, NLA:%s, EXT:%s, AAD:%s, RDSTLS:%s", boolstr(rdp),
	          boolstr(tls), boolstr(nla), boolstr(ext), boolstr(aad), boolstr(rdstls));
}

#ifdef __linux__
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <signal.h>
#ifdef WITH_DYNAMIC_RECOVERY
#include "../X11/x11_dynamic.h"
#endif
static volatile sig_atomic_t terminating;

static void request_shutdown(int sig)
{
	(void)sig;
	terminating = 1;
}

#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

/* Resolve an explicit local address, never a wildcard or a DNS name. The
 * launcher pins an interface. Direct CLI use can omit it only when the address
 * belongs to exactly one interface. */
static BOOL console_endpoint(const char* address, UINT16 port, struct sockaddr_storage* endpoint,
                             socklen_t* size, char device[IF_NAMESIZE], const char* requested)
{
	struct sockaddr_in* v4 = (struct sockaddr_in*)endpoint;
	struct sockaddr_in6* v6 = (struct sockaddr_in6*)endpoint;
	if (!address || !port)
		return FALSE;

	if (inet_pton(AF_INET, address, &v4->sin_addr) == 1)
	{
		const UINT32 ip = ntohl(v4->sin_addr.s_addr);
		if ((ip >> 24) == 0 || (ip >> 24) >= 224)
			return FALSE;
		v4->sin_family = AF_INET;
		v4->sin_port = htons(port);
		*size = sizeof(*v4);
	}
	else if (inet_pton(AF_INET6, address, &v6->sin6_addr) == 1)
	{
		if (IN6_IS_ADDR_UNSPECIFIED(&v6->sin6_addr) || IN6_IS_ADDR_MULTICAST(&v6->sin6_addr) ||
		    IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr))
			return FALSE;
		v6->sin6_family = AF_INET6;
		v6->sin6_port = htons(port);
		*size = sizeof(*v6);
	}
	else
		return FALSE;

	struct ifaddrs* interfaces = nullptr;
	if (getifaddrs(&interfaces) != 0)
		return FALSE;
	BOOL matched = FALSE;
	for (const struct ifaddrs* entry = interfaces; entry; entry = entry->ifa_next)
	{
		if (!entry->ifa_addr || entry->ifa_addr->sa_family != endpoint->ss_family ||
		    !(entry->ifa_flags & IFF_UP) || !entry->ifa_name ||
		    (requested && strcmp(requested, entry->ifa_name) != 0))
			continue;

		if (endpoint->ss_family == AF_INET)
		{
			const struct sockaddr_in* local = (const struct sockaddr_in*)entry->ifa_addr;
			if (local->sin_addr.s_addr != v4->sin_addr.s_addr)
				continue;
		}
		else
		{
			const struct sockaddr_in6* local = (const struct sockaddr_in6*)entry->ifa_addr;
			if (!IN6_ARE_ADDR_EQUAL(&local->sin6_addr, &v6->sin6_addr))
				continue;
			v6->sin6_scope_id = local->sin6_scope_id;
		}

		const size_t length = strlen(entry->ifa_name);
		if (!length || length >= IF_NAMESIZE || (matched && strcmp(device, entry->ifa_name) != 0))
		{
			matched = FALSE;
			break;
		}
		memcpy(device, entry->ifa_name, length + 1);
		matched = TRUE;
	}
	freeifaddrs(interfaces);
	return matched;
}

static BOOL open_pinned(freerdp_listener* listener, const char* address, UINT16 port, const char* interface)
{
	struct sockaddr_storage addr = { 0 };
	socklen_t size = 0;
	char device[IF_NAMESIZE] = { 0 };
	if (!console_endpoint(address, port, &addr, &size, device, interface))
	{
		WLog_ERR(TAG, "Specify a local unicast /bind-address on the selected interface "
		              "(FREERDP_SHADOW_INTERFACE)");
		return FALSE;
	}
	const int fd = socket(addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return FALSE;
	const int on = 1;
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, strlen(device) + 1) ||
	    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) ||
	    (addr.ss_family == AF_INET6 &&
	     setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on))) ||
	    bind(fd, (struct sockaddr*)&addr, size) || listen(fd, 8) ||
	    !listener->OpenFromSocket(listener, fd))
	{
		perror("console RDP listener");
		close(fd);
		return FALSE;
	}
	WLog_INFO(TAG, "Listening on %s%%%s:%u", address, device, port);
	return TRUE;
}

static BOOL console_open(freerdp_listener* listener, const char* address, UINT16 port)
{
	return open_pinned(listener, address, port, getenv("FREERDP_SHADOW_INTERFACE"));
}
#endif

int main(int argc, char** argv)
{
#ifdef WITH_DYNAMIC_RECOVERY
	if (argc == 2 && !strcmp(argv[1], "/dynamic-recover"))
		return x11_dynamic_recover() ? 0 : 1;
#endif
	int status = 0;
	DWORD dwExitCode = 0;
	COMMAND_LINE_ARGUMENT_A shadow_args[] = {
		{ "log-filters", COMMAND_LINE_VALUE_REQUIRED, "<tag>:<level>[,<tag>:<level>[,...]]",
		  nullptr, nullptr, -1, nullptr, "Set logger filters, see wLog(7) for details" },
		{ "log-level", COMMAND_LINE_VALUE_REQUIRED, "[OFF|FATAL|ERROR|WARN|INFO|DEBUG|TRACE]",
		  nullptr, nullptr, -1, nullptr, "Set the default log level, see wLog(7) for details" },
		{ "port", COMMAND_LINE_VALUE_REQUIRED, "<number>", nullptr, nullptr, -1, nullptr,
		  "Server port" },
		{ "ipc-socket", COMMAND_LINE_VALUE_REQUIRED, "<ipc-socket>", nullptr, nullptr, -1, nullptr,
		  "Server IPC socket" },
		{ "bind-address", COMMAND_LINE_VALUE_REQUIRED, "<bind-address>[,<another address>, ...]",
		  nullptr, nullptr, -1, nullptr,
#ifdef __linux__
		  "Required local IPv4 or [IPv6] address. Set FREERDP_SHADOW_INTERFACE to pin the "
		  "device." },
#else
		  "An address to bind to. Use '[<ipv6>]' for IPv6 addresses, e.g. '[::1]' for "
		  "localhost" },
#endif
		{ "server-side-cursor", COMMAND_LINE_VALUE_BOOL, nullptr, nullptr, nullptr, -1, nullptr,
		  "hide mouse cursor in RDP client." },
		{ "monitors", COMMAND_LINE_VALUE_OPTIONAL, "<0,1,2...>", nullptr, nullptr, -1, nullptr,
		  "Select or list monitors" },
		{ "subsystem", COMMAND_LINE_VALUE_OPTIONAL, "<name>[,<name>...]", nullptr, nullptr, -1,
		  nullptr, "Subsystems to try, in this order, or list them" },
		{ "max-connections", COMMAND_LINE_VALUE_REQUIRED, "<number>", nullptr, nullptr, -1, nullptr,
		  "maximum connections allowed to server, 0 to deactivate" },
		{ "max-frame-rate", COMMAND_LINE_VALUE_REQUIRED, "<1-240>", nullptr, nullptr, -1, nullptr,
		  "maximum frame rate each encoder aims for (default: 32)" },
		{ "mouse-relative", COMMAND_LINE_VALUE_BOOL, nullptr, nullptr, nullptr, -1, nullptr,
		  "enable support for relative mouse events" },
		{ "rect", COMMAND_LINE_VALUE_REQUIRED, "<x,y,w,h>", nullptr, nullptr, -1, nullptr,
		  "Select rectangle within monitor to share" },
		{ "auth", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Clients must authenticate" },
		{ "remote-guard", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1, nullptr,
		  "Remote credential guard" },
		{ "restricted-admin", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Restricted Admin" },
		{ "vmconnect", COMMAND_LINE_VALUE_FLAG | COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse,
		  nullptr, -1, nullptr, "Hyper-V console server (bind on vsock://1)" },
		{ "may-view", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Clients may view without prompt" },
		{ "may-interact", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Clients may interact without prompt" },
		{ "sec", COMMAND_LINE_VALUE_REQUIRED, "<rdp|tls|nla|ext>", nullptr, nullptr, -1, nullptr,
		  "force specific protocol security" },
		{ "sec-rdp", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "rdp protocol security" },
		{ "sec-tls", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "tls protocol security" },
		{ "sec-nla", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "nla protocol security" },
		{ "sec-ext", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "nla extended protocol security" },
		{ "sam-file", COMMAND_LINE_VALUE_REQUIRED, "<file>", nullptr, nullptr, -1, nullptr,
		  "NTLM SAM file for NLA authentication" },
		{ "keytab", COMMAND_LINE_VALUE_REQUIRED, "<file>", nullptr, nullptr, -1, nullptr,
		  "Kerberos keytab file for NLA authentication" },
		{ "ccache", COMMAND_LINE_VALUE_REQUIRED, "<file>", nullptr, nullptr, -1, nullptr,
		  "Kerberos host ccache file for NLA authentication" },
		{ "tls-secrets-file", COMMAND_LINE_VALUE_REQUIRED, "<file>", nullptr, nullptr, -1, nullptr,
		  "file where tls secrets shall be stored" },
		{ "nsc", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow NSC codec" },
		{ "rfx", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow RFX surface bits" },
		{ "gfx", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX pipeline" },
#if defined(WITH_RDPEUDP_SERVER)
		{ "multitransport", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1, nullptr,
		  "[experimental] Offer clients the UDP multitransport tunnel" },
#endif
#if defined(WITH_GFX_AV1)
		{ "gfx-av1", COMMAND_LINE_VALUE_OPTIONAL, "[:profile:[low|high|0|1]|off]", BoolValueTrue,
		  nullptr, -1, nullptr, "Allow GFX pipeline AV1 codec extension" },
#endif
#if defined(WITH_GFX_AV2)
		{ "gfx-av2", COMMAND_LINE_VALUE_OPTIONAL, "[:profile:[low|high|0|1]|off]", BoolValueTrue,
		  nullptr, -1, nullptr, "Allow GFX pipeline AV2 codec extension" },
#endif
		{ "gfx-progressive", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX progressive codec" },
		{ "gfx-rfx", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX RFX codec" },
		{ "gfx-planar", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX planar codec" },
		{ "gfx-avc420", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX AVC420 codec" },
		{ "gfx-avc444", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue, nullptr, -1, nullptr,
		  "Allow GFX AVC444 codec" },
		{ "codec", COMMAND_LINE_VALUE_REQUIRED, "<codec>:<key>:<value>[,<codec>:<key>:<value>...]",
		  nullptr, nullptr, -1, nullptr,
		  "Encoder settings, bit rates in kbit/s: h264:rate-control:vbr|cqp, h264:bitrate, "
		  "h264:qp:<0-51>; av1 and av2: rate-control:vbr|cbr|cq|q, bitrate; hevc: "
		  "rate-control:vbr, bitrate (a codec not built in is refused)" },
#if defined(WITH_GFX_AZURE)
		{ "gfx-hevc", COMMAND_LINE_VALUE_OPTIONAL, "[on|off|i420|i444]", BoolValueTrue, nullptr, -1,
		  nullptr, "Allow GFX pipeline HEVC codec extension" },
#endif
		{ "bitmap-compat", COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1, nullptr,
		  "Limit BitmapUpdate to 1 rectangle (fixes broken windows 11 24H2 clients)" },
		{ "version", COMMAND_LINE_VALUE_FLAG | COMMAND_LINE_PRINT_VERSION, nullptr, nullptr,
		  nullptr, -1, nullptr, "Print version" },
		{ "buildconfig", COMMAND_LINE_VALUE_FLAG | COMMAND_LINE_PRINT_BUILDCONFIG, nullptr, nullptr,
		  nullptr, -1, nullptr, "Print the build configuration" },
		{ "help", COMMAND_LINE_VALUE_FLAG | COMMAND_LINE_PRINT_HELP, nullptr, nullptr, nullptr, -1,
		  "?", "Print help" },
		{ nullptr, 0, nullptr, nullptr, nullptr, -1, nullptr, nullptr }
	};

#if defined(WITH_SHADOW_PORTAL)
	extern int shadow_portal_monitors(void);
	extern int shadow_portal_exit_status(int status);
	if (argc == 2 && strcmp(argv[1], "/portal-monitors") == 0)
		return shadow_portal_monitors();
#endif
	shadow_subsystem_set_entry_builtin(nullptr);

	rdpShadowServer* server = shadow_server_new();

	if (!server)
	{
		status = -1;
		WLog_ERR(TAG, "Server new failed");
		goto fail;
	}

	{
		rdpSettings* settings = server->settings;
		WINPR_ASSERT(settings);

		if (!freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, TRUE))
			goto fail;

		/* The experimental extensions require explicit opt-in. */
#if defined(WITH_GFX_AV1)
		if (!freerdp_settings_set_bool(settings, FreeRDP_GfxCodecAV1, FALSE))
			goto fail;
#endif
#if defined(WITH_GFX_AZURE)
		if (!freerdp_settings_set_bool(settings, FreeRDP_GfxCodecHEVC, FALSE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxCodecHEVC444, FALSE))
			goto fail;
#endif
		/* By default allow standard GFX modes.
		 * This can be changed with command line flags [+|-]gfx-CODEC
		 */
		if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_NSCodec, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_RemoteFxImageCodec, TRUE) ||
		    !freerdp_settings_set_uint32(settings, FreeRDP_RemoteFxRlgrMode, RLGR3) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressive, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressiveV2, TRUE))
			goto fail;

		if (!freerdp_settings_set_bool(settings, FreeRDP_MouseUseRelativeMove, FALSE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_HasRelativeMouseEvent, FALSE))
			goto fail;
	}

	const char* adaptive = getenv("FREERDP_SHADOW_ADAPTIVE");
	if (adaptive && strcmp(adaptive, "1") == 0)
	{
		/* Reserve a little capture headroom for 30 fps on the client. */
		server->h264FrameRate = 40;
		const char* hw = getenv("FREERDP_SHADOW_HWACCEL");
		const char* color = getenv("FREERDP_SHADOW_AVC444");
		const BOOL full = color && !strcmp(color, "1");
		server->h264HwAccel = hw && (!strcmp(hw, "auto") || !strcmp(hw, "1")) && !full;
		if (!freerdp_settings_set_bool(server->settings, FreeRDP_GfxAVC444, full) ||
		    !freerdp_settings_set_bool(server->settings, FreeRDP_GfxAVC444v2, full))
			goto fail;
		const char* limit = getenv("FREERDP_SHADOW_KBPS");
		const UINT32 kbps = limit ? shadow_bandwidth_kbps(limit) : SHADOW_DEFAULT_KBPS;
		if (!kbps)
		{
			WLog_ERR(TAG, "FREERDP_SHADOW_KBPS must be between %u and %u", SHADOW_MIN_KBPS,
			         SHADOW_MAX_KBPS);
			status = -1;
			goto fail;
		}
		server->h264BitRate = kbps * 1000u;
	}
	if ((status = shadow_server_parse_command_line(server, argc, argv, shadow_args)) < 0)
	{
		status = shadow_server_command_line_status_print(server, argc, argv, status, shadow_args);
		goto fail;
	}

	if (server->authentication)
		dump_security_settings(server->settings);
	else
		WLog_INFO(TAG, "authentication: disabled");

	if ((status = shadow_server_init(server)) < 0)
	{
		WLog_ERR(TAG, "Server initialization failed.");
		goto fail;
	}

#ifdef __linux__
	server->listener->Open = console_open;
	server->OpenDynamic = open_pinned;
	/* Direct CLI sessions also need time to unmount redirected drives. */
	const char* drives = getenv("FREERDP_SHADOW_DRIVES");
	const BOOL graceful = getenv("FREERDP_SHADOW_DYNAMIC_CONTROL") ||
	                      (drives && (!strcmp(drives, "1") || !strcmp(drives, "rw")));
	if (graceful)
	{
		struct sigaction action = { 0 };
		action.sa_handler = request_shutdown;
		sigemptyset(&action.sa_mask);
		sigaction(SIGTERM, &action, nullptr);
		sigaction(SIGINT, &action, nullptr);
	}
#endif
	if ((status = shadow_server_start(server)) < 0)
	{
		WLog_ERR(TAG, "Failed to start server.");
		goto fail;
	}

#ifdef _WIN32
	{
		MSG msg = WINPR_C_ARRAY_INIT;
		while (GetMessage(&msg, 0, 0, 0))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}
#endif

#ifdef __linux__
	if (graceful)
	{
		while (WaitForSingleObject(server->thread, 200) == WAIT_TIMEOUT)
		{
			if (terminating)
			{
				(void)SetEvent(server->StopEvent);
				break;
			}
		}
	}
#endif
	(void)WaitForSingleObject(server->thread, INFINITE);

	if (!GetExitCodeThread(server->thread, &dwExitCode))
		status = -1;
	else
		status = (int)dwExitCode;

fail:
	shadow_server_uninit(server);
	shadow_server_free(server);
#if defined(WITH_SHADOW_PORTAL)
	status = shadow_portal_exit_status(status);
#endif
	return status;
}
