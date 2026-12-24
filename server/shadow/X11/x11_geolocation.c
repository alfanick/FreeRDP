/* SPDX-License-Identifier: Apache-2.0 */
/* Linux, one fresh location fix per local request. No TCP or discovery. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "x11_geolocation.h"

#define LOCATION_SOCKET "freerdp-location.sock"
#define LOCATION_LOCK ".freerdp-location.lock"
#define MAX_READERS 8
#define REQUEST_TIMEOUT_SEC 20

struct x11_geolocation
{
	int directory;
	int lock;
	int listener;
	BOOL locked;
	BOOL bound;
	int readers[MAX_READERS];
	size_t count;
	time_t deadline;
};

void x11_geolocation_unavailable(x11Geolocation* geo)
{
	if (!geo)
		return;
	while (geo->count)
		close(geo->readers[--geo->count]);
}

void x11_geolocation_free(x11Geolocation* geo)
{
	if (!geo)
		return;
	x11_geolocation_unavailable(geo);
	if (geo->listener >= 0)
		close(geo->listener);
	if (geo->bound)
		unlinkat(geo->directory, LOCATION_SOCKET, 0);
	if (geo->locked)
		unlinkat(geo->directory, LOCATION_LOCK, 0);
	if (geo->lock >= 0)
		close(geo->lock);
	if (geo->directory >= 0)
		close(geo->directory);
	free(geo);
}

x11Geolocation* x11_geolocation_new(void)
{
	const char* runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime || runtime[0] != '/')
		return NULL;
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	const int length =
	    snprintf(address.sun_path, sizeof(address.sun_path), "%s/" LOCATION_SOCKET, runtime);
	if (length < 0 || (size_t)length >= sizeof(address.sun_path))
		return NULL;
	x11Geolocation* geo = calloc(1, sizeof(*geo));
	if (!geo)
		return NULL;
	geo->listener = -1;
	geo->lock = -1;
	geo->directory = open(runtime, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	struct stat st = { 0 };
	if (geo->directory < 0 || fstat(geo->directory, &st) < 0 || st.st_uid != geteuid() ||
	    (st.st_mode & 0077))
		goto fail;

	/* A connection probe would request a location from a live session.
	 * Serialize ownership instead, so a new session can remove a stale
	 * socket after a crash without ever connecting to a previous one. */
	geo->lock =
	    openat(geo->directory, LOCATION_LOCK, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	/* Recheck the link count after acquiring the lock. A session shutting
	 * down concurrently may have already unlinked this particular inode. */
	if (geo->lock < 0 || flock(geo->lock, LOCK_EX | LOCK_NB) < 0 || fstat(geo->lock, &st) < 0 ||
	    !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) || st.st_nlink != 1 ||
	    st.st_size != 0)
		goto fail;
	geo->locked = TRUE;
	if (fstatat(geo->directory, LOCATION_SOCKET, &st, AT_SYMLINK_NOFOLLOW) == 0)
	{
		if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid() ||
		    unlinkat(geo->directory, LOCATION_SOCKET, 0) < 0)
			goto fail;
	}
	else if (errno != ENOENT)
		goto fail;

	geo->listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (geo->listener < 0 || bind(geo->listener, (struct sockaddr*)&address, sizeof(address)) < 0)
		goto fail;
	geo->bound = TRUE;
	if (fchmodat(geo->directory, LOCATION_SOCKET, 0600, 0) < 0 ||
	    listen(geo->listener, MAX_READERS) < 0)
		goto fail;
	return geo;

fail:
	x11_geolocation_free(geo);
	return NULL;
}

BOOL x11_geolocation_wanted(x11Geolocation* geo)
{
	if (!geo)
		return FALSE;
	struct timespec now = { 0 };
	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0 || (geo->count && now.tv_sec >= geo->deadline))
	{
		x11_geolocation_unavailable(geo);
		return FALSE;
	}

	/* Freeze the batch while a fix is in flight. A reader arriving later
	 * must trigger another request, even if all current readers disappear. */
	if (!geo->count)
	{
		geo->deadline = now.tv_sec + REQUEST_TIMEOUT_SEC;
		for (size_t i = 0; i < MAX_READERS; i++)
		{
			const int fd = accept4(geo->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (fd < 0)
				break;
			struct ucred peer = { 0 };
			socklen_t len = sizeof(peer);
			if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) < 0 || len != sizeof(peer) ||
			    peer.uid != geteuid())
				close(fd);
			else
				geo->readers[geo->count++] = fd;
		}
	}

	/* POLLHUP detects closed readers without rejecting a read-only peer
	 * that has used shutdown(SHUT_WR). No input is needed or consumed. */
	for (size_t i = 0; i < geo->count;)
	{
		struct pollfd pfd = { .fd = geo->readers[i] };
		if (poll(&pfd, 1, 0) != 0)
		{
			close(pfd.fd);
			geo->readers[i] = geo->readers[--geo->count];
		}
		else
			i++;
	}
	return geo->count > 0;
}

void x11_geolocation_publish(x11Geolocation* geo, double latitude, double longitude,
                             double accuracy)
{
	if (!geo || !geo->count)
		return;
	if (!isfinite(latitude) || !isfinite(longitude) || !isfinite(accuracy) || latitude < -90 ||
	    latitude > 90 || longitude < -180 || longitude > 180 ||
	    (accuracy < 0 && accuracy != -1.0) || accuracy > 40075017)
		goto out;

	/* JSON decimal points are independent of the user's numeric locale. */
	locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
	if (!numeric)
		goto out;
	locale_t previous = uselocale(numeric);
	if (!previous)
	{
		freelocale(numeric);
		goto out;
	}
	char line[128];
	const int length =
	    accuracy < 0 ? snprintf(line, sizeof(line),
	                            "{\"location\":{\"lat\":%.7f,\"lng\":%.7f},\"accuracy\":null}\n",
	                            latitude, longitude)
	                 : snprintf(line, sizeof(line),
	                            "{\"location\":{\"lat\":%.7f,\"lng\":%.7f},\"accuracy\":%.2f}\n",
	                            latitude, longitude, accuracy);
	uselocale(previous);
	freelocale(numeric);
	if (length > 0 && (size_t)length < sizeof(line))
	{
		for (size_t i = 0; i < geo->count; i++)
			(void)send(geo->readers[i], line, (size_t)length, MSG_NOSIGNAL | MSG_DONTWAIT);
	}
	explicit_bzero(line, sizeof(line));
out:
	x11_geolocation_unavailable(geo);
}
