/* SPDX-License-Identifier: Apache-2.0 */
/* Resolve a single local address. Automatic mode never widens the RDP bind. */
#include "exporter.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/rtnetlink.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <unistd.h>

static bool owned(int fd, bool directory)
{
	struct stat st;
	return fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == getuid() && !(st.st_mode & 077) &&
	       (directory ? S_ISDIR(st.st_mode)
	                  : S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_size <= 65536);
}

/* Only the two network selectors are read. Reject duplicate/ambiguous keys. */
static int config(int dir, const char* file, const char* first, char* a, size_t asize,
                  const char* second, char* b, size_t bsize)
{
	int fd = openat(dir, file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	FILE* in = NULL;
	if (!owned(fd, false) || !(in = fdopen(fd, "r")))
	{
		if (fd >= 0)
			close(fd);
		return -1;
	}
	int result = -1;
	char line[512];
	while (fgets(line, sizeof(line), in))
	{
		size_t n = strcspn(line, "\n");
		if (n == sizeof(line) - 1)
			goto done;
		line[n] = 0;
		if (!n || line[0] == '#')
			continue;
		char* val = strchr(line, '=');
		if (!val || !val[1])
			goto done;
		*val++ = 0;
		if (!strcmp(line, first))
		{
			if (*a || strlen(val) >= asize)
				goto done;
			strcpy(a, val);
		}
		else if (second && !strcmp(line, second))
		{
			if (*b || strlen(val) >= bsize)
				goto done;
			strcpy(b, val);
		}
		else if (second && !strcmp(line, "PORT"))
		{
			/* Leave the desktop listener its port even if it starts second. */
			if (strspn(val, "0123456789") != strlen(val) ||
			    strtoul(val, NULL, 10) == DEFAULT_PORT)
				goto done;
		}
		else if (!second || strcmp(line, "MONITOR"))
			goto done;
	}
	if (!ferror(in) && *a && (!second || *b))
		result = 0;
done:
	fclose(in);
	return result;
}

static int explicit_bind(struct endpoint* ep, char* bind)
{
	char* port = strrchr(bind, ':');
	if (!port)
		return -1;
	*port++ = 0;
	if (!*port || strspn(port, "0123456789") != strlen(port))
		return -1;
	unsigned long value = strtoul(port, NULL, 10);
	if (value == 0 || value > 65535)
		return -1;
	ep->port = (uint16_t)value;
	int family = AF_INET;
	if (*bind == '[')
	{
		size_t n = strlen(bind);
		if (n < 4 || bind[n - 1] != ']')
			return -1;
		bind[n - 1] = 0;
		bind++;
		family = AF_INET6;
	}
	unsigned char raw[16];
	return inet_pton(family, bind, raw) == 1 && inet_ntop(family, raw, ep->ip, sizeof(ep->ip)) ? 0
	                                                                                           : -1;
}

static bool local_auto(int family, const unsigned char* p)
{
	if (family == AF_INET)
		return p[0] == 10 || p[0] == 127 || (p[0] == 172 && (p[1] & 240) == 16) ||
		       (p[0] == 192 && p[1] == 168) || (p[0] == 100 && (p[1] & 192) == 64);
	return (p[0] & 254) == 252 || !memcmp(p, &in6addr_loopback, 16);
}

/* Match the selected device and exclude tentative, deprecated and temporary
 * IPv6 addresses. getifaddrs alone cannot expose these per-address flags. */
static int find_address(struct endpoint* ep, const char* selector)
{
	const unsigned index = if_nametoindex(ep->device);
	if (!index)
		return -1;
	ep->index = index;
	int check = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (check < 0)
		return -1;
	struct ifreq ifr = { 0 };
	memcpy(ifr.ifr_name, ep->device, sizeof(ifr.ifr_name));
	bool up = ioctl(check, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP);
	close(check);
	if (!up)
		return -1;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	struct timeval limit = { .tv_sec = 1 };
	struct
	{
		struct nlmsghdr hdr;
		struct ifaddrmsg msg;
	} q = { .hdr = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)),
		             .nlmsg_type = RTM_GETADDR,
		             .nlmsg_flags = NLM_F_DUMP | NLM_F_REQUEST,
		             .nlmsg_seq = 1 },
		    .msg = { .ifa_family = AF_UNSPEC } };
	int result = -1;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) ||
	    send(fd, &q, q.hdr.nlmsg_len, 0) != (ssize_t)q.hdr.nlmsg_len)
		goto done;
	for (;;)
	{
		union
		{
			struct nlmsghdr alignment;
			unsigned char data[32768];
		} buf;
		ssize_t got = recv(fd, buf.data, sizeof(buf.data), MSG_TRUNC);
		if (got <= 0 || (size_t)got > sizeof(buf.data))
			break;
		unsigned left = (unsigned)got;
		for (struct nlmsghdr* h = &buf.alignment; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left))
		{
			if (h->nlmsg_flags & NLM_F_DUMP_INTR)
				goto done;
			if (h->nlmsg_type == NLMSG_DONE)
			{
				result = *ep->ip ? 0 : -1;
				goto done;
			}
			if (h->nlmsg_type != RTM_NEWADDR ||
			    h->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifaddrmsg)))
				goto done;
			const struct ifaddrmsg* msg = NLMSG_DATA(h);
			int family = msg->ifa_family;
			if (msg->ifa_index != index || (family != AF_INET && family != AF_INET6))
				continue;
			unsigned flags = msg->ifa_flags, len = IFA_PAYLOAD(h);
			const unsigned char* ip = NULL;
			for (struct rtattr* a = IFA_RTA(msg); RTA_OK(a, len); a = RTA_NEXT(a, len))
			{
				if (a->rta_type == IFA_FLAGS && RTA_PAYLOAD(a) == sizeof(flags))
					memcpy(&flags, RTA_DATA(a), sizeof(flags));
				if ((a->rta_type == IFA_LOCAL || (!ip && a->rta_type == IFA_ADDRESS)) &&
				    RTA_PAYLOAD(a) == (family == AF_INET ? 4u : 16u))
					ip = RTA_DATA(a);
			}
			if (!ip || (flags & (IFA_F_TENTATIVE | IFA_F_DEPRECATED | IFA_F_DADFAILED)) ||
			    (family == AF_INET6 && (flags & IFA_F_TEMPORARY)))
				continue;
			char addr[INET6_ADDRSTRLEN];
			if (!inet_ntop(family, ip, addr, sizeof(addr)))
				continue;
			bool automatic = !strcmp(selector, family == AF_INET ? "auto4" : "auto6");
			if (!automatic && strcmp(addr, selector))
				continue;
			if (family == AF_INET6 && (ip[0] == 0xfe && (ip[1] & 192) == 128))
				continue;
			if (family == AF_INET && ip[0] == 169 && ip[1] == 254)
				continue;
			if (*ep->ip || (automatic && !local_auto(family, ip)))
				goto done;
			strcpy(ep->ip, addr);
		}
	}
done:
	close(fd);
	return result;
}

int resolve_endpoint(struct endpoint* ep)
{
	*ep = (struct endpoint){ .port = DEFAULT_PORT };
	char path[4096], bind[96] = { 0 }, selector[INET6_ADDRSTRLEN] = { 0 };
	const char* home = getenv("HOME");
	if (!home || *home != '/' ||
	    snprintf(path, sizeof(path), "%s/.config/console-rdp", home) >= (int)sizeof(path))
		return -1;
	int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	int rc = -1;
	if (owned(dir, true) &&
	    !config(dir, "telemetry.conf", "BIND", bind, sizeof(bind), NULL, NULL, 0))
	{
		if (strcmp(bind, "auto"))
			rc = explicit_bind(ep, bind);
		else if (!config(dir, "network.conf", "INTERFACE", ep->device, sizeof(ep->device),
		                 "ADDRESS", selector, sizeof(selector)))
			rc = find_address(ep, selector);
	}
	if (dir >= 0)
		close(dir);
	return rc;
}

int listen_http(const struct endpoint* ep, char* url, size_t size)
{
	struct sockaddr_storage addr = { 0 };
	bool v6 = strchr(ep->ip, ':') != NULL;
	struct sockaddr_in* a = (struct sockaddr_in*)&addr;
	struct sockaddr_in6* b = (struct sockaddr_in6*)&addr;
	addr.ss_family = v6 ? AF_INET6 : AF_INET;
	if (v6)
		b->sin6_port = htons(ep->port);
	else
		a->sin_port = htons(ep->port);
	if (inet_pton(addr.ss_family, ep->ip, v6 ? (void*)&b->sin6_addr : (void*)&a->sin_addr) != 1)
		return -1;
	int fd = socket(addr.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	int yes = 1;
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
	    (v6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes))) ||
	    (*ep->device &&
	     setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ep->device, strlen(ep->device) + 1)) ||
	    bind(fd, (struct sockaddr*)&addr, v6 ? sizeof(*b) : sizeof(*a)) || listen(fd, 32))
	{
		perror("Cannot open metrics endpoint");
		close(fd);
		return -1;
	}
	snprintf(url, size, v6 ? "http://[%s]:%u/metrics" : "http://%s:%u/metrics", ep->ip,
	         (unsigned)ep->port);
	return fd;
}
