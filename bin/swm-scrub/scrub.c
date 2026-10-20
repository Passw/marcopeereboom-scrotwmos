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
 * scrub.c -- the program over the bus (doc/design-gpu-scrub.md, "Inside
 * the guest" and "The channel and the report"): the SEED, the one GPU
 * function and its backend, the run, SIZE and REPORT, the CHALLENGE and
 * its ANSWER.  Every record goes out in the same order, SIZE then
 * REPORT, whatever stopped the run, so the monitor reads the guest's own
 * reason; a REPORT not clean in the program's own eyes waits for no
 * CHALLENGE.  Nothing here allocates: a directory is read with getdents64
 * into a buffer of its own, and a file with read(2).
 */

#include <sys/types.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "scrub.h"

/* Their ids: the Ada's are its row's (lib/libsession/gpu.c, ids_ada). */
const struct scrub_backend	scrub_backends[] = {
	{ 0x10de, 0x28b8, "RTX 2000 Ada (AD107)", 1, 1, NULL, 0,
	    ada_run, ada_answer },
#ifdef SCRUB_TEST
	{ IVSHMEM_VENDOR, IVSHMEM_DEVICE, "test: ivshmem", 2, 0, NULL, 0,
	    ivshmem_run, ivshmem_answer },
	/* check-handoff's card: its framebuffer, BAR0, the "VRAM". */
	{ 0x1234, 0x1111, "test: bochs-display", 0, 0, NULL, 0,
	    ivshmem_run, ivshmem_answer },
#endif
};
const size_t	scrub_nbackends = sizeof(scrub_backends) /
		    sizeof(scrub_backends[0]);

/* A host end not yet there reads EOF: tried again this far apart. */
#define PACE_MS		100

/*
 * Exactly n bytes into buf.  The first byte is waited for as long as it
 * takes when first_ms is -1 (the monitor's deadline bounds the wait),
 * the rest for rest_ms; a port whose host end is not yet there reads
 * EOF before the first byte, and is read again.  0, or -1.
 */
static int
read_rec(int fd, void *buf, size_t n, int first_ms, int rest_ms)
{
	struct pollfd	pfd;
	size_t		got = 0;
	ssize_t		r;
	int		p;

	while (got < n) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		p = poll(&pfd, 1, got == 0 ? first_ms : rest_ms);
		if (p < 0 && errno == EINTR)
			continue;
		if (p <= 0)
			return (-1);
		r = read(fd, (char *)buf + got, n - got);
		if (r < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (r < 0)
			return (-1);
		if (r == 0) {
			if (got != 0)
				return (-1);
			(void)poll(NULL, 0, PACE_MS);
			continue;
		}
		got += (size_t)r;
	}
	return (0);
}

/* Whether the n bytes at p are all 0. */
static int
zero(const uint8_t *p, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (p[i] != 0)
			return (0);
	return (1);
}

/*
 * The SEED: exactly one record, its header and its zeroes right, the
 * rest within rest_ms of its first byte.  0, or SCRUB_R_SEED.
 */
int
scrub_seed_read(int fd, int rest_ms, uint8_t *seed)
{
	struct scrub_seed	s;

	if (read_rec(fd, &s, sizeof(s), -1, rest_ms) != 0 ||
	    !scrub_hdr_ok(&s, SCRUB_SEED) || !zero(s.zero, sizeof(s.zero)))
		return (SCRUB_R_SEED);
	memcpy(seed, s.seed, sizeof(s.seed));
	return (0);
}

int
scrub_send(int fd, const void *rec)
{
	const char	*p = rec;
	size_t		 done = 0;
	ssize_t		 w;

	while (done < SCRUB_REC) {
		w = write(fd, p + done, SCRUB_REC - done);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return (-1);
		done += (size_t)w;
	}
	return (0);
}

/* The small file dir/name, as one hex number: 0, or -1. */
static int
read_hex(const char *dir, const char *name, unsigned long *v)
{
	char	path[512], buf[32], *end;
	ssize_t	n;
	int	fd;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >=
	    (int)sizeof(path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';
	errno = 0;
	*v = strtoul(buf, &end, 16);
	if (errno != 0 || end == buf || (*end != '\n' && *end != '\0'))
		return (-1);
	return (0);
}

static const struct scrub_backend *
backend(unsigned long vendor, unsigned long device)
{
	size_t	i;

	for (i = 0; i < scrub_nbackends; i++)
		if (scrub_backends[i].vendor == vendor &&
		    scrub_backends[i].device == device)
			return (&scrub_backends[i]);
	return (NULL);
}

/*
 * The one function under sys's /sys/bus/pci/devices whose class is
 * display (0x03) or accelerator (0x12), or that a backend names, and its
 * backend; its directory into dir.  None, two, or no backend: NULL.
 */
const struct scrub_backend *
scrub_find(const char *sys, char *dir, size_t dlen)
{
	char			 top[512], d[512], buf[4096];
	struct dirent64		*e;
	unsigned long		 cls, ven, dev, ven0 = 0, dev0 = 0;
	ssize_t			 n, i;
	int			 fd, found = 0;

	if (snprintf(top, sizeof(top), "%s/sys/bus/pci/devices", sys) >=
	    (int)sizeof(top) ||
	    (fd = open(top, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (NULL);
	while ((n = getdents64(fd, buf, sizeof(buf))) > 0)
		for (i = 0; i < n; i += e->d_reclen) {
			e = (struct dirent64 *)(void *)(buf + i);
			if (e->d_name[0] == '.' || snprintf(d, sizeof(d),
			    "%s/%s", top, e->d_name) >= (int)sizeof(d))
				continue;
			if (read_hex(d, "class", &cls) != 0 ||
			    read_hex(d, "vendor", &ven) != 0 ||
			    read_hex(d, "device", &dev) != 0)
				continue;
			if ((cls >> 16) != 0x03 && (cls >> 16) != 0x12 &&
			    backend(ven, dev) == NULL)
				continue;
			if (found++ == 0) {
				ven0 = ven;
				dev0 = dev;
				if (strlcpy(dir, d, dlen) >= dlen)
					found++;
			}
		}
	(void)close(fd);
	if (n < 0 || found != 1)
		return (NULL);
	return (backend(ven0, dev0));
}

/* The SIZE record, with the size the run knows: once. */
static int
said_size(struct scrub_run *run)
{
	struct scrub_size	s;

	if (run->sized)
		return (0);
	run->sized = 1;
	memset(&s, 0, sizeof(s));
	scrub_hdr_set(&s, SCRUB_SIZE);
	memcpy(s.seed, run->rep->seed, sizeof(s.seed));
	s.size = run->rep->size;
	if (scrub_send(run->fd, &s) != 0)
		return (-1);
#if defined(SCRUB_TEST) && SCRUB_TEST == SCRUB_MODE_SILENT
	for (;;)
		(void)poll(NULL, 0, -1);
#elif defined(SCRUB_TEST) && SCRUB_TEST == SCRUB_MODE_PANIC
	_exit(1);
#endif
	return (0);
}

#if defined(SCRUB_TEST) && SCRUB_TEST == SCRUB_MODE_STALE
/* The words of another seed, not the ones read. */
static void
stale(struct scrub_run *run, const uint64_t *addr, uint64_t *word)
{
	struct scrub_key	k = run->key;
	size_t			i;

	k.k0++;
	for (i = 0; i < SCRUB_WORDS; i++)
		word[i] = scrub_word(&k, addr[i]);
}
#endif

/*
 * The program on the bus fd: sys is the root sysfs is under, open makes
 * the backend's io from the function's directory, rest_ms bounds a
 * SEED's rest.
 */
void
scrub_serve(int fd, const char *sys, scrub_open_fn open_io, int rest_ms)
{
	static struct scrub_io		io;
	static struct scrub_report	rep;
	struct scrub_challenge		ch;
	struct scrub_answer		ans;
	struct scrub_run		run;
	const struct scrub_backend	*b = NULL;
	char				dir[512];

	memset(&rep, 0, sizeof(rep));
	memset(&run, 0, sizeof(run));
	scrub_hdr_set(&rep, SCRUB_REPORT);
	rep.first = ~0ULL;
	run.rep = &rep;
	run.fd = fd;
	run.said_size = said_size;
	run.io = &io;
	if ((rep.reason = scrub_seed_read(fd, rest_ms, rep.seed)) != 0)
		goto report;
	scrub_keys(rep.seed, &run.key);
	if ((b = scrub_find(sys, dir, sizeof(dir))) == NULL) {
		rep.reason = SCRUB_R_NO_BACKEND;
		goto report;
	}
	memset(&io, 0, sizeof(io));
	if (open_io(b, dir, &io) != 0) {
		rep.reason = SCRUB_R_MAP;
		goto report;
	}
	run.regs = b->regs;
	run.nregs = b->nregs;
	b->run(&run);
report:
	if (said_size(&run) != 0 || scrub_send(fd, &rep) != 0 ||
	    rep.reason != SCRUB_R_OK || rep.mismatched != 0)
		return;
	if (read_rec(fd, &ch, sizeof(ch), -1, rest_ms) != 0 ||
	    !scrub_hdr_ok(&ch, SCRUB_CHALLENGE) ||
	    memcmp(ch.seed, rep.seed, sizeof(ch.seed)) != 0 ||
	    !zero(ch.zero, sizeof(ch.zero)))
		return;
	memset(&ans, 0, sizeof(ans));
	scrub_hdr_set(&ans, SCRUB_ANSWER);
	memcpy(ans.seed, rep.seed, sizeof(ans.seed));
	b->answer(&run, ch.addr, ans.word);
#if defined(SCRUB_TEST) && SCRUB_TEST == SCRUB_MODE_STALE
	stale(&run, ch.addr, ans.word);
#endif
	(void)scrub_send(fd, &ans);
}
