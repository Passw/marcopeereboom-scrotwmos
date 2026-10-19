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
 * trunk_echo -- a test gfx VM's /init (doc/design-gfx-vm.md, decision
 * 19): static, alone in its initramfs, never in a signed image.  It
 * reads the trunk, /dev/vport0p2, record by record, and answers each
 * wire message as a fake vmm-gfx does (trunk_answer.h), under the
 * record's tag.  The answers to what one wake reads go back in one
 * write, BATCH reads at most: a write is an exit, and one a record would
 * cost the trunk more than the records; an answer held longer would cost
 * a client its latency under another's flood.  It says on the console
 *
 *	trunk_echo: ready
 *	trunk_echo: ADD tag T slot S
 *	trunk_echo: DEL tag T msgs M bytes B (reads R writes W)
 *
 * M and B what that tag sent, R and W the trunk's reads and writes so
 * far; and a trunk it cannot read, with trunk_echo: FAIL, and powers
 * off.  The VMM ends it when its monitor, trunk_bench, leaves.
 */

#include "vmm/vgpu_trunk.h"
#include "regress/trunk_answer.h"

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PORT		"/dev/vport0p2"
#define OPEN_MS		20000
#define BUF		(8 * VGT_REC_MAX)
#define BATCH		8	/* reads an answer waits at most */

static uint8_t	in[BUF];
static uint8_t	out[BUF];
static uint64_t	nreads, nwrites;	/* the trunk's, said at each DEL */

/* What each slot's tag sent. */
static struct {
	uint32_t	tag;
	uint64_t	msgs;
	uint64_t	bytes;
} slot[GFXVM_SLOTS];

static void
fail(const char *why)
{
	printf("trunk_echo: FAIL %s: %s\n", why, strerror(errno));
	fflush(stdout);
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static void
setup_dev(void)
{
	int	fd;

	(void)mkdir("/dev", 0755);
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) != 0 &&
	    errno != EBUSY)
		fail("mount devtmpfs");
	if ((fd = open("/dev/console", O_WRONLY)) >= 0) {
		(void)dup2(fd, STDOUT_FILENO);
		if (fd != STDOUT_FILENO)
			(void)close(fd);
	}
}

/* The trunk, by its port's number: the node comes once the port does. */
static int
open_trunk(void)
{
	struct timespec	ts = { 0, 10 * 1000 * 1000 };
	int		fd, i;

	for (i = 0; i < OPEN_MS / 10; i++) {
		if ((fd = open(PORT, O_RDWR | O_NONBLOCK | O_CLOEXEC)) >= 0)
			return (fd);
		(void)nanosleep(&ts, NULL);
	}
	fail("open " PORT);
	return (-1);
}

static void
put_all(int fd, const uint8_t *p, size_t n)
{
	struct pollfd	q;
	ssize_t		w;

	while (n > 0) {
		w = write(fd, p, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && errno == EAGAIN) {
			q.fd = fd;
			q.events = POLLOUT;
			(void)poll(&q, 1, -1);
			continue;
		}
		if (w <= 0)
			fail("write the trunk");
		nwrites++;
		p += w;
		n -= (size_t)w;
	}
}

/* A trunk message: ADD and DEL said. */
static void
trunk_msg(uint32_t tag, const uint8_t *m, uint32_t len)
{
	struct vgt_add	a;
	uint32_t	s = tag % GFXVM_SLOTS;

	switch (vgt_check(m, len)) {
	case VGT_ADD:
		memcpy(&a, m, sizeof(a));
		slot[s].tag = tag;
		slot[s].msgs = slot[s].bytes = 0;
		printf("trunk_echo: ADD tag %u slot %u\n", tag, a.slot);
		break;
	case VGT_DEL:
		printf("trunk_echo: DEL tag %u msgs %llu bytes %llu "
		    "(reads %llu writes %llu)\n", tag,
		    (unsigned long long)slot[s].msgs,
		    (unsigned long long)slot[s].bytes,
		    (unsigned long long)nreads, (unsigned long long)nwrites);
		break;
	default:
		errno = EPROTO;
		fail("a trunk message unknown");
	}
	fflush(stdout);
}

int
main(void)
{
	struct vgt_hdr	h;
	size_t		have = 0, off, nout;
	int		pend = 0;	/* reads since the first answer held */
	uint32_t	n, tag, len;
	struct pollfd	p;
	ssize_t		r;
	int		fd;

	setup_dev();
	fd = open_trunk();
	printf("trunk_echo: ready\n");
	fflush(stdout);
	nout = 0;
	for (;;) {
		r = read(fd, in + have, sizeof(in) - have);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno == EAGAIN) {
			/* All that one wake brought is read: answer it. */
			if (nout > 0)
				put_all(fd, out, nout);
			nout = pend = 0;
			p.fd = fd;
			p.events = POLLIN;
			(void)poll(&p, 1, -1);
			continue;
		}
		if (r <= 0)
			fail("read the trunk");
		nreads++;
		have += (size_t)r;
		off = 0;
		while (have - off >= sizeof(h)) {
			memcpy(&h, in + off, sizeof(h));
			if (h.len == 0 || h.len > VGT_MSG_MAX) {
				errno = EPROTO;
				fail("a record's length");
			}
			if (have - off < sizeof(h) + h.len)
				break;
			len = h.len;
			tag = h.word & VGT_TAG_MASK;
			if (h.word >> VGT_CHAN_SHIFT == VGT_CHAN_TRUNK)
				trunk_msg(tag, in + off + sizeof(h), h.len);
			else {
				slot[tag % GFXVM_SLOTS].msgs++;
				slot[tag % GFXVM_SLOTS].bytes += h.len;
				if (nout + sizeof(h) + TRUNK_ANSWER_MAX >
				    sizeof(out)) {
					put_all(fd, out, nout);
					nout = 0;
				}
				n = trunk_answer(in + off + sizeof(h), h.len,
				    out + nout + sizeof(h));
				if (n > 0) {
					h.len = n;
					memcpy(out + nout, &h, sizeof(h));
					nout += sizeof(h) + n;
				}
			}
			off += sizeof(h) + len;
		}
		/* A wake that goes on: its answers, every BATCH reads. */
		if (nout > 0 && ++pend >= BATCH) {
			put_all(fd, out, nout);
			nout = pend = 0;
		}
		memmove(in, in + off, have - off);
		have -= off;
	}
}
