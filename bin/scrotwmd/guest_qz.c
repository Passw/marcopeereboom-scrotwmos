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
 * The guest's quiesce (doc/design-points-later.md, A1; lib/libsession/
 * qz.h): PID 1 opens port 2 of the console before it forks, the one
 * port that is the monitor's, and a thread of its own serves it: hello,
 * then each freeze (syncfs, then FIFREEZE of the root) and thaw.  While
 * the root is frozen the thread touches only memory, the port and the
 * clock: a write to the root would wait for the thaw that only it
 * makes.
 */

#include "bin/scrotwmd/guest.h"
#include "lib/libsession/qz.h"

#include <linux/fs.h>
#include <sys/ioctl.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QZ_PORT		"/dev/vport0p2"

static int	qz_fd = -1;
static int	qz_root = -1;

static int64_t
qz_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int
qz_freeze(void *arg)
{
	(void)arg;
	/* The slow flush first, writers running; the freeze then quick. */
	(void)syncfs(qz_root);
	return (ioctl(qz_root, FIFREEZE, 0) == 0 ? 0 : -1);
}

static int
qz_thaw(void *arg)
{
	(void)arg;
	return (ioctl(qz_root, FITHAW, 0) == 0 ? 0 : -1);
}

static int
qz_send(const struct qz_msg *m)
{
	return (write(qz_fd, m, sizeof(*m)) == (ssize_t)sizeof(*m) ? 0 : -1);
}

static void *
qz_thread(void *arg)
{
	struct qz_guest	g;
	struct qz_msg	in, out;
	struct pollfd	pfd;
	uint8_t		buf[QZ_MSG_LEN];
	size_t		have = 0;
	ssize_t		n;
	int		to;

	(void)arg;
	memset(&g, 0, sizeof(g));
	g.freeze = qz_freeze;
	g.thaw = qz_thaw;
	memset(&out, 0, sizeof(out));
	out.op = QZ_HELLO;
	if (qz_send(&out) != 0)
		return (NULL);
	for (;;) {
		to = qz_guest_tick(&g, qz_now_ms());
		pfd.fd = qz_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, to) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd.revents == 0)
			continue;	/* the hold's end: the tick thaws */
		if ((n = read(qz_fd, buf + have, sizeof(buf) - have)) <= 0) {
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			break;		/* the monitor is gone */
		}
		if ((have += (size_t)n) < sizeof(buf))
			continue;
		have = 0;
		memcpy(&in, buf, sizeof(in));
		if (qz_guest_take(&g, &in, qz_now_ms(), &out) &&
		    qz_send(&out) != 0)
			break;
	}
	qz_guest_gone(&g);
	return (NULL);
}

int
guest_qz_open(void)
{
	/* Only a VMM given -Q has the port: none, no quiesce, said. */
	if ((qz_fd = open(QZ_PORT, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0)
		return (-1);
	if ((qz_root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		(void)close(qz_fd);
		qz_fd = -1;
		return (-1);
	}
	return (0);
}

void
guest_qz_start(void)
{
	pthread_t	t;

	if (qz_fd >= 0 && pthread_create(&t, NULL, qz_thread, NULL) == 0)
		(void)pthread_detach(t);
}
