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

#define _GNU_SOURCE	/* closefrom on glibc */

#include "lib/libsession/mon_warm.h"
#include "lib/libcompat/closefrom.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The launch's order; what the index has besides comes after, as listed. */
static const char *const warm_first[] = {
	"guest-std", "gpu-fw-ga10x", "gpu-fw-tu10x", "netvm", "nctx-mesa",
	"backup",
};

/* An index is this at most (kernel_blob.c's INDEX_MAX). */
#define WARM_INDEX_MAX	65536

static int
warm_named(char names[][MON_WARM_NAME], int n, const char *name)
{
	int	i;

	for (i = 0; i < n; i++)
		if (strcmp(names[i], name) == 0)
			return (1);
	return (0);
}

int
mon_warm_plan(const char *index, char names[][MON_WARM_NAME], int max)
{
	const char	*line, *nl;
	char		 one[512], f[64], v[64], h[128], b[MON_WARM_NAME];
	size_t		 pass, len;
	int		 n = 0;

	/* Pass 0 to 4: each of warm_first in turn; the last pass: the rest. */
	for (pass = 0; pass <= sizeof(warm_first) / sizeof(warm_first[0]);
	    pass++) {
		for (line = index; *line != '\0'; line = nl) {
			/* The line alone: sscanf's %s would read past its end. */
			nl = strchr(line, '\n');
			len = nl == NULL ? strlen(line) : (size_t)(nl - line);
			nl = line + len + (nl != NULL);
			if (n >= max || len >= sizeof(one))
				continue;
			memcpy(one, line, len);
			one[len] = '\0';
			if (sscanf(one, "%63s %63s %127s %255s", f, v, h, b) != 4)
				continue;
			if (pass < sizeof(warm_first) / sizeof(warm_first[0]) ?
			    strcmp(f, warm_first[pass]) != 0 :
			    warm_named(names, n, b))
				continue;
			(void)snprintf(names[n++], MON_WARM_NAME, "%s", b);
		}
	}
	return (n);
}

int64_t
mon_warm_read(int dirfd, const char *name)
{
	static char	buf[MON_WARM_CHUNK];
	struct stat	st;
	int64_t		total = 0;
	ssize_t		n;
	int		fd;

	if ((fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) ==
	    -1)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		total += n;
	(void)close(fd);
	return (n < 0 ? -1 : total);
}

static uint64_t
warm_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void
warm_child(const char *dir)
{
	static char	index[WARM_INDEX_MAX];
	static char	names[MON_WARM_MAX][MON_WARM_NAME];
	uint64_t	began = warm_ms(), bytes = 0;
	int64_t		got;
	ssize_t		n;
	int		dfd, fd, i, count, read_ok = 0;

	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1 || (fd = openat(dfd, "index", O_RDONLY |
	    O_NOFOLLOW | O_CLOEXEC)) == -1) {
		warnx("monitor: the VMs' blobs: no %s/index to warm", dir);
		_exit(1);
	}
	n = read(fd, index, sizeof(index) - 1);
	(void)close(fd);
	if (n <= 0) {
		warnx("monitor: the VMs' blobs: %s/index unread", dir);
		_exit(1);
	}
	index[n] = '\0';
	count = mon_warm_plan(index, names, MON_WARM_MAX);
	for (i = 0; i < count; i++) {
		if ((got = mon_warm_read(dfd, names[i])) < 0)
			continue;
		bytes += (uint64_t)got;
		read_ok++;
	}
	warnx("monitor: the VMs' blobs warm: %d of %d read, %llu MiB in "
	    "%llu ms", read_ok, count, (unsigned long long)(bytes >> 20),
	    (unsigned long long)(warm_ms() - began));
	_exit(0);
}

pid_t
mon_warm_start(const char *dir)
{
	pid_t	pid;

	if ((pid = fork()) == -1) {
		warn("monitor: the VMs' blobs: no warm");
		return (-1);
	}
	if (pid == 0) {
		closefrom(3);
		warm_child(dir);
		/* NOTREACHED */
	}
	return (pid);
}
