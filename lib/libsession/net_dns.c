/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* O_PATH, memrchr */
#endif

#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_tap.h"

#include <sys/stat.h>
#include <sys/syscall.h>

#include <arpa/inet.h>

#include <linux/openat2.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
net_dns_ok(uint32_t a, const struct net_dhcp_lease *l)
{
	uint32_t	addr, mask;

	if ((a >> 24) == 0 || (a >> 24) == 127 || a >= 0xE0000000U ||
	    (a & 0xFFFF0000U) == 0xA9FE0000U ||
	    (a & NET_TAP_BLOCK_MASK) == NET_TAP_BASE)
		return (0);
	if (l == NULL)
		return (1);
	addr = ntohl(l->addr);
	mask = ntohl(l->mask);
	if (a == addr || a == (addr & mask) || a == (addr | ~mask))
		return (0);
	return (1);
}

int
net_dns_conf(int found, const char *v, const struct stat *st, int uplink,
    const struct stat *upst, uint32_t *a)
{
	struct in_addr	in;
	int		rc;

	if ((rc = net_conf_with_uplink(found, st, uplink, upst)) != 1)
		return (rc);
	if (inet_pton(AF_INET, v, &in) != 1 ||
	    !net_dns_ok(ntohl(in.s_addr), NULL))
		return (-1);
	*a = ntohl(in.s_addr);
	return (1);
}

int
net_conf_with_uplink(int found, const struct stat *st, int uplink,
    const struct stat *upst)
{
	if (found == 0 || !uplink)
		return (0);
	if (found != 1 || st->st_dev != upst->st_dev ||
	    st->st_ino != upst->st_ino)
		return (-1);
	return (1);
}

uint32_t
net_dns_want(uint32_t conf, const struct net_dhcp *nd, uint32_t *refused)
{
	return (net_dns_pick(conf, nd->bound ? &nd->lease : NULL, refused));
}

uint32_t
net_dns_pick(uint32_t conf, const struct net_dhcp_lease *l,
    uint32_t *refused)
{
	uint32_t	i, a;

	*refused = 0;
	if (conf != 0) {
		if (net_dns_ok(conf, l))
			return (conf);
		*refused = conf;
		return (0);
	}
	for (i = 0; l != NULL && i < l->ndns && i < NET_DHCP_DNS_MAX; i++) {
		a = ntohl(l->dns[i]);
		if (net_dns_ok(a, l))
			return (a);
		if (*refused == 0)
			*refused = a;
	}
	return (0);
}

int
net_dns_serve(uint32_t want, uint32_t *in_force,
    int (*apply)(uint32_t, void *), void *arg)
{
	if (want == *in_force)
		return (0);
	if (apply(want, arg) != 0)
		return (-1);
	*in_force = want;
	return (1);
}

int
net_dns_host_open(int root, int flags)
{
	struct open_how	how;
	struct stat	st;
	char		fdp[32];
	int		fd, rfd;

	/* O_PATH first: a FIFO or a device is judged, never opened. */
	memset(&how, 0, sizeof(how));
	how.flags = O_PATH | O_CLOEXEC;
	how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS;
	if ((fd = (int)syscall(SYS_openat2, root, "etc/resolv.conf", &how,
	    sizeof(how))) == -1)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		errno = EINVAL;
		return (-1);
	}
	if (flags == O_PATH)
		return (fd);
	/* The same inode again, by its descriptor, never by its name. */
	(void)snprintf(fdp, sizeof(fdp), "/proc/self/fd/%d", fd);
	rfd = open(fdp, flags | O_CLOEXEC | O_NOCTTY);
	(void)close(fd);
	return (rfd);
}

void
net_dns_host_parse(const char *buf, size_t n, struct net_dhcp_lease *l)
{
	struct in_addr	in;
	const char	*p, *e, *end = buf + n;
	char		a[INET_ADDRSTRLEN];
	size_t		c;

	memset(l, 0, sizeof(*l));
	for (p = buf; p < end && l->ndns < NET_DHCP_DNS_MAX;
	    p = e < end ? e + 1 : end) {
		if ((e = memchr(p, '\n', (size_t)(end - p))) == NULL)
			e = end;
		if ((size_t)(e - p) <= sizeof("nameserver") ||
		    memcmp(p, "nameserver", sizeof("nameserver") - 1) != 0 ||
		    (p[sizeof("nameserver") - 1] != ' ' &&
		    p[sizeof("nameserver") - 1] != '\t'))
			continue;
		for (p += sizeof("nameserver"); p < e && (*p == ' ' ||
		    *p == '\t'); p++)
			continue;
		for (c = 0; p + c < e && !isspace((unsigned char)p[c]); c++)
			continue;
		if (c == 0 || c >= sizeof(a))
			continue;
		memcpy(a, p, c);
		a[c] = '\0';
		if (inet_pton(AF_INET, a, &in) == 1)
			l->dns[l->ndns++] = in.s_addr;
	}
}

int
net_dns_host(int root, struct net_dhcp_lease *l)
{
	char		 buf[NET_DNS_HOST_MAX];
	const char	*nl;
	size_t		 n = 0;
	ssize_t		 r = 0;
	int		 fd, e;

	if ((fd = net_dns_host_open(root, O_RDONLY)) == -1)
		return (-1);
	while (n < sizeof(buf) && ((r = read(fd, buf + n,
	    sizeof(buf) - n)) > 0 || (r == -1 && errno == EINTR)))
		if (r > 0)
			n += (size_t)r;
	e = errno;
	(void)close(fd);
	if (r == -1) {
		errno = e;
		return (-1);
	}
	/* Cut at the brim: its last line, maybe cut short, is dropped. */
	if (n == sizeof(buf))
		n = (nl = memrchr(buf, '\n', n)) != NULL ?
		    (size_t)(nl - buf) + 1 : 0;
	net_dns_host_parse(buf, n, l);
	return (0);
}

int
net_dns_host_watch(const char *link, char *dir, size_t dlen, char *name,
    size_t nlen)
{
	const char	*s;
	size_t		 d;
	int		 r;

	if (link == NULL)
		link = "resolv.conf";
	if ((s = strrchr(link, '/')) == NULL) {
		d = 0;
		s = link;
	} else {
		d = (size_t)(s - link);
		s++;
	}
	if (*s == '\0' || strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
		return (-1);
	if (link[0] == '/')
		r = snprintf(dir, dlen, "%.*s", d == 0 ? 1 : (int)d, link);
	else
		r = snprintf(dir, dlen, "/etc%s%.*s", d == 0 ? "" : "/",
		    (int)d, link);
	if (r < 0 || (size_t)r >= dlen ||
	    (size_t)snprintf(name, nlen, "%s", s) >= nlen)
		return (-1);
	return (0);
}
