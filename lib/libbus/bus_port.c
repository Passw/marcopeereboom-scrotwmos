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

/* bus_port -- a guest's end of its bus (bus_port.h). */

#include "lib/libbus/bus_port.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

int
bus_port_open(const char *dir, int tries, int pace_ms)
{
	char		 path[300];
	struct dirent	*e;
	DIR		*d;
	unsigned int	 dev, port, bdev, bport;
	char		 tail;
	int		 t, fd = -1;

	for (t = 0; fd < 0 && t < tries; t++) {
		if (t > 0)
			(void)poll(NULL, 0, pace_ms);
		if ((d = opendir(dir)) == NULL)
			continue;
		path[0] = '\0';
		bdev = bport = UINT_MAX;
		while ((e = readdir(d)) != NULL)
			if (sscanf(e->d_name, "vport%up%u%c", &dev, &port,
			    &tail) == 2 && (dev < bdev ||
			    (dev == bdev && port < bport)) &&
			    snprintf(path, sizeof(path), "%s/%s", dir,
			    e->d_name) < (int)sizeof(path)) {
				bdev = dev;
				bport = port;
			}
		(void)closedir(d);
		if (path[0] != '\0')
			fd = open(path, O_RDWR | O_CLOEXEC);
	}
	return (fd);
}

void
bus_port_wait(int fd, int tries, int pace_ms)
{
	struct pollfd	pfd;
	int		i;

	for (i = 0; i < tries; i++) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, pace_ms) >= 0 &&
		    (pfd.revents & POLLHUP) == 0)
			break;
		/* A hang-up is answered at once, not after the wait: pace. */
		(void)poll(NULL, 0, pace_ms);
	}
}
