/* SPDX-License-Identifier: Apache-2.0 */
/* A single-user, read-only Prometheus endpoint. No desktop or control socket access. */
#include "exporter.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <time.h>
#include <unistd.h>

enum
{
	CLIENTS = 16,
	REQUEST_MAX = 8192,
	CLIENT_TIMEOUT_MS = 4000
};
static volatile sig_atomic_t done;

static void stop(int sig)
{
	(void)sig;
	done = 1;
}
static uint64_t micros(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* A missing heartbeat is unhealthy unless the manager confirms a stopped unit.
 * Only query on startup or while stale, never in the HTTP path. */
static bool server_stopped(void)
{
	sd_bus* bus = NULL;
	char* value = NULL;
	if (sd_bus_open_user(&bus) < 0)
		return false;
	sd_bus_set_method_call_timeout(bus, 300000);
	int rc = sd_bus_get_property_string(
	    bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1/unit/console_2drdp_2eservice",
	    "org.freedesktop.systemd1.Unit", "ActiveState", NULL, &value);
	bool stopped = rc >= 0 && !strcmp(value, "inactive");
	free(value);
	sd_bus_unref(bus);
	return stopped;
}

static int local_socket(struct sockaddr_un* addr)
{
	const char* base = getenv("XDG_RUNTIME_DIR");
	struct stat st;
	if (!base || *base != '/' || lstat(base, &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 077))
		return -1;
	addr->sun_family = AF_UNIX;
	int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/console-rdp-telemetry.sock", base);
	if (n <= 0 || (size_t)n >= sizeof(addr->sun_path))
		return -1;
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	int yes = 1;
	/* Enabling SO_PASSCRED before the stale-socket probe makes connect()
	 * autobind this fd to an anonymous address, preventing a subsequent bind. */
	if (bind(fd, (struct sockaddr*)addr, sizeof(*addr)))
	{
		if (errno != EADDRINUSE || lstat(addr->sun_path, &st) || !S_ISSOCK(st.st_mode) ||
		    st.st_uid != getuid() || !connect(fd, (struct sockaddr*)addr, sizeof(*addr)) ||
		    errno != ECONNREFUSED || unlink(addr->sun_path) ||
		    bind(fd, (struct sockaddr*)addr, sizeof(*addr)))
			goto fail;
	}
	if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &yes, sizeof(yes)) ||
	    chmod(addr->sun_path, 0600))
	{
		unlink(addr->sun_path);
		goto fail;
	}
	return fd;
fail:
	close(fd);
	return -1;
}

static void receive(int fd, struct exporter* e)
{
	char data[SAMPLE_MAX];
	struct iovec io = { .iov_base = data, .iov_len = sizeof(data) };
	union
	{
		struct cmsghdr align;
		char bytes[CMSG_SPACE(sizeof(struct ucred))];
	} control;
	struct msghdr msg = { .msg_iov = &io,
		                  .msg_iovlen = 1,
		                  .msg_control = control.bytes,
		                  .msg_controllen = sizeof(control) };
	ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
	if (n < 0)
		return;
	struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
	if (!(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) && c && c->cmsg_level == SOL_SOCKET &&
	    c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof(struct ucred)))
	{
		struct ucred cred;
		memcpy(&cred, CMSG_DATA(c), sizeof(cred));
		if (cred.uid == getuid())
		{
			accept_sample(e, data, (size_t)n, micros() / 1000);
			return;
		}
	}
	e->errors++;
}

struct client
{
	char request[REQUEST_MAX + 1];
	char* response;
	size_t used, length, sent;
	uint64_t deadline;
};

static bool build_response(struct client* c, struct exporter* e)
{
	char* end = strstr(c->request, "\r\n");
	if (!end)
		return false;
	*end = 0;
	char* target = strchr(c->request, ' ');
	if (!target)
		return false;
	*target++ = 0;
	char* version = strchr(target, ' ');
	if (!version)
		return false;
	*version++ = 0;
	if (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))
		return false;
	bool head = !strcmp(c->request, "HEAD");
	bool metrics = !strcmp(target, "/metrics");
	bool health = !strcmp(target, "/healthz");
	const char* status = !head && strcmp(c->request, "GET") ? "405 Method Not Allowed"
	                     : !metrics && !health              ? "404 Not Found"
	                                                        : "200 OK";
	e->requests++;
	FILE* f = open_memstream(&c->response, &c->length);
	if (!f)
		return false;
	fprintf(f,
	        "HTTP/1.0 %s\r\nContent-Type: text/plain%s; charset=utf-8\r\n"
	        "Connection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n",
	        status, metrics ? "; version=0.0.4" : "");
	if (status[0] == '4')
		fputs("Allow: GET, HEAD\r\n", f);
	fputs("\r\n", f);
	if (!head && status[0] == '2')
	{
		if (health)
			fputs("ok\n", f);
		else
		{
			uint64_t start = micros();
			expose(f, e, start / 1000);
			e->duration = (micros() - start) / 1000000.0;
		}
	}
	return fclose(f) == 0;
}

/* Cap both memory and wall time per peer. A slow reader must never block
 * receiving a sample, or prevent a second Prometheus server from scraping. */
static bool advance(struct pollfd* p, struct client* c, struct exporter* e)
{
	if (p->revents & (POLLHUP | POLLERR | POLLNVAL))
		return false;
	if (p->revents & POLLIN)
	{
		ssize_t n = recv(p->fd, c->request + c->used, REQUEST_MAX - c->used, 0);
		if (n < 0)
			return errno == EAGAIN || errno == EINTR;
		if (!n || memchr(c->request + c->used, 0, (size_t)n))
			return false;
		c->used += (size_t)n;
		c->request[c->used] = 0;
		if (!strstr(c->request, "\r\n\r\n"))
			return c->used < REQUEST_MAX;
		if (!build_response(c, e))
			return false;
		p->events = POLLOUT;
	}
	if (p->revents & POLLOUT)
	{
		ssize_t n = send(p->fd, c->response + c->sent, c->length - c->sent, MSG_NOSIGNAL);
		if (n < 0)
			return errno == EAGAIN || errno == EINTR;
		c->sent += (size_t)n;
		return c->sent < c->length;
	}
	return true;
}

static int run(int local, int http, const struct endpoint* bound)
{
	struct pollfd events[2 + CLIENTS] = { { local, POLLIN, 0 }, { http, POLLIN, 0 } };
	struct client clients[CLIENTS] = { 0 };
	struct exporter e = { .started = micros() / 1000 };
	uint64_t next = 0;
	for (int i = 0; i < CLIENTS; i++)
		events[i + 2].fd = -1;
	while (!done)
	{
		uint64_t now = micros() / 1000;
		if (now >= next)
		{
			next = now + 2000;
			struct endpoint expected;
			if (resolve_endpoint(&expected) || expected.index != bound->index ||
			    strcmp(expected.ip, bound->ip) || strcmp(expected.device, bound->device) ||
			    expected.port != bound->port)
			{
				fprintf(stderr,
				        "Telemetry address changed or unavailable. Closing listener for rebind.\n");
				break;
			}
			if (!e.sample || now - e.last >= STALE_MS)
				e.stopped = server_stopped();
		}
		uint64_t wake = next;
		for (int i = 0; i < CLIENTS; i++)
			if (events[i + 2].fd >= 0 && clients[i].deadline < wake)
				wake = clients[i].deadline;
		now = micros() / 1000;
		if (poll(events, 2 + CLIENTS, wake > now ? (int)(wake - now) : 0) < 0)
		{
			if (errno == EINTR)
				continue;
			break;
		}
		if ((events[0].revents | events[1].revents) & (POLLERR | POLLHUP | POLLNVAL))
			break;
		if (events[0].revents & POLLIN)
			receive(local, &e);
		now = micros() / 1000;
		int slot = -1;
		for (int i = 0; i < CLIENTS; i++)
		{
			struct pollfd* p = &events[i + 2];
			struct client* c = &clients[i];
			if (p->fd >= 0 && (now >= c->deadline || !advance(p, c, &e)))
			{
				close(p->fd);
				free(c->response);
				*c = (struct client){ 0 };
				p->fd = -1;
			}
			if (p->fd < 0)
				slot = i;
		}
		if (events[1].revents & POLLIN)
		{
			int fd = accept4(http, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
			if (fd < 0)
				continue;
			if (slot < 0)
				close(fd);
			else
			{
				events[slot + 2] = (struct pollfd){ fd, POLLIN, 0 };
				clients[slot].deadline = now + CLIENT_TIMEOUT_MS;
			}
		}
	}
	for (int i = 0; i < CLIENTS; i++)
		if (events[i + 2].fd >= 0)
		{
			close(events[i + 2].fd);
			free(clients[i].response);
		}
	json_object_put(e.sample);
	return done ? 0 : 1;
}

int main(void)
{
	umask(077);
	struct sigaction sa = { .sa_handler = stop };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	struct endpoint address;
	if (resolve_endpoint(&address))
	{
		fputs("Cannot resolve a unique telemetry address. Check telemetry.conf and the RDP "
		      "interface.\n",
		      stderr);
		return 1;
	}
	char url[128];
	int http = listen_http(&address, url, sizeof(url));
	if (http < 0)
		return 1;
	struct sockaddr_un addr = { 0 };
	int local = local_socket(&addr);
	if (local < 0)
	{
		fputs("Cannot open the private telemetry socket.\n", stderr);
		close(http);
		return 1;
	}
	fprintf(stderr, "Serving read-only metrics at %s\n", url);
	sd_notifyf(0, "READY=1\nSTATUS=%s", url);
	int rc = run(local, http, &address);
	sd_notify(0, "STOPPING=1");
	close(http);
	close(local);
	unlink(addr.sun_path);
	return rc;
}
