/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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

/* struct ucred, SO_PEERCRED's. */
#define _GNU_SOURCE

#include "lib/libbus/bus_ctl.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

int
bus_ctl_path(char *buf, size_t len)
{
	return (bus_ctl_path_of(BUS_CTL_SOCK_NAME, buf, len));
}

int
bus_ctl_path_of(const char *name, char *buf, size_t len)
{
	struct sockaddr_un	 sun;
	const char		*xdg = getenv("XDG_RUNTIME_DIR");
	int			 n;

	if (xdg == NULL || xdg[0] != '/')
		return (-1);
	n = snprintf(buf, len, "%s/%s", xdg, name);
	if (n < 0 || (size_t)n >= len || (size_t)n >= sizeof(sun.sun_path))
		return (-1);
	return (0);
}

/* path into sun: 0, or -1 for a path that is not absolute or too long. */
static int
ctl_sun(struct sockaddr_un *sun, const char *path)
{
	memset(sun, 0, sizeof(*sun));
	sun->sun_family = AF_UNIX;
	/* An abstract name begins with NUL; a relative one is anywhere. */
	if (path[0] != '/' || strlen(path) >= sizeof(sun->sun_path)) {
		errno = EINVAL;
		return (-1);
	}
	memcpy(sun->sun_path, path, strlen(path));
	return (0);
}

int
bus_ctl_connect(const char *path)
{
	struct sockaddr_un	sun;
	int			fd;

	if (ctl_sun(&sun, path) != 0)
		return (-1);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return (-1);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
bus_ctl_listen(const char *path)
{
	struct sockaddr_un	sun;
	mode_t			old;
	int			fd, probe, rc, e;

	if (ctl_sun(&sun, path) != 0)
		return (-1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return (-1);
	old = umask(0077);
	rc = bind(fd, (struct sockaddr *)&sun, sizeof(sun));
	if (rc != 0 && errno == EADDRINUSE) {
		/* One that answers is a compositor's; one that cannot, gone. */
		if ((probe = bus_ctl_connect(path)) >= 0) {
			(void)close(probe);
			errno = EADDRINUSE;
		} else if (errno == ECONNREFUSED && unlink(path) == 0)
			rc = bind(fd, (struct sockaddr *)&sun, sizeof(sun));
		else
			errno = EADDRINUSE;
	}
	(void)umask(old);
	if (rc != 0 || chmod(path, 0600) != 0 || listen(fd, 8) != 0) {
		e = errno;
		(void)close(fd);
		errno = e;
		return (-1);
	}
	return (fd);
}

int
bus_ctl_peer(int fd, uid_t uid, pid_t *pid)
{
	struct ucred	uc;
	socklen_t	len = sizeof(uc);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &len) != 0 ||
	    len != sizeof(uc) || uc.uid != uid)
		return (-1);
	if (pid != NULL)
		*pid = uc.pid;
	return (0);
}
