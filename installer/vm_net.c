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

/*
 * swmtool vm top's reads: a file's bytes, and a qemu's taps and their
 * counters.  A tap is the kernel's: each of qemu's fds that is
 * /dev/net/tun names its interface in its fdinfo ("iff:"), whoever
 * opened it (qemu-bridge-helper's tapN, a tap netdev's ifname); its
 * ifindex, rx_bytes and tx_bytes are in sysfs.  The roots are the
 * caller's, so regress reads a fake tree the same (test_vm_top).  These
 * reads may wait: vm_top.c's reader child calls them, never its loop.
 */

#include "installer/vm.h"
#include "lib/libsession/sysfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VT_FDINFO_MAX	4096		/* an fdinfo's bytes */

ssize_t
vt_slurp(const char *path, char *b, size_t n)
{
	ssize_t	r;
	size_t	at = 0;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	while (at + 1 < n && (r = read(fd, b + at, n - 1 - at)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			(void)close(fd);
			return (-1);
		}
		at += (size_t)r;
	}
	(void)close(fd);
	b[at] = '\0';
	return ((ssize_t)at);
}

int
vt_net(const char *proc, const char *sys, pid_t pid, struct vt_taps *t,
    uint64_t *rx, uint64_t *tx)
{
	char			 p[PATH_MAX], l[32], b[VT_FDINFO_MAX];
	char			 ifn[VT_IFNAME_MAX];
	unsigned long long	 hr, ht, ix;
	struct dirent		*de;
	DIR			*d;
	ssize_t			 r;
	int			 i;

	t->n = 0;
	*rx = *tx = 0;
	(void)snprintf(p, sizeof(p), "%s/%d/fd", proc, (int)pid);
	if ((d = opendir(p)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL && t->n < VT_TAP_MAX) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		(void)snprintf(p, sizeof(p), "%s/%d/fd/%s", proc, (int)pid,
		    de->d_name);
		if ((r = readlink(p, l, sizeof(l) - 1)) < 0)
			continue;
		l[r] = '\0';
		if (strcmp(l, "/dev/net/tun") != 0)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%d/fdinfo/%s", proc,
		    (int)pid, de->d_name);
		if ((r = vt_slurp(p, b, sizeof(b))) <= 0 ||
		    vt_fdinfo_iff(b, (size_t)r, ifn, sizeof(ifn)) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "%s/class/net/%s", sys, ifn);
		if ((ix = sys_num(p, "ifindex", ULLONG_MAX)) == 0 ||
		    ix > INT32_MAX)
			continue;	/* gone */
		/* A multiqueue tap: an fd a queue, the one tap. */
		for (i = 0; i < t->n && t->ifx[i] < (int32_t)ix; i++)
			;
		if (i < t->n && t->ifx[i] == (int32_t)ix)
			continue;
		(void)snprintf(p, sizeof(p), "%s/class/net/%s/statistics",
		    sys, ifn);
		hr = sys_num(p, "rx_bytes", ULLONG_MAX);
		ht = sys_num(p, "tx_bytes", ULLONG_MAX);
		if (hr == ULLONG_MAX || ht == ULLONG_MAX)
			continue;	/* gone, or no counters */
		/* The host's tx is the guest's rx. */
		*rx += ht;
		*tx += hr;
		/* Its ifindex in order: a set compared whole. */
		memmove(&t->ifx[i + 1], &t->ifx[i],
		    (size_t)(t->n - i) * sizeof(t->ifx[0]));
		t->ifx[i] = (int32_t)ix;
		t->n++;
	}
	(void)closedir(d);
	return (t->n);
}

int
vt_taps_same(const struct vt_taps *a, const struct vt_taps *b)
{
	return (a->n > 0 && a->n == b->n && memcmp(a->ifx, b->ifx,
	    (size_t)a->n * sizeof(a->ifx[0])) == 0);
}
