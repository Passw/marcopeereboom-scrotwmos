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
 * io.c -- the card through its function's sysfs files (Linux,
 * drivers/pci/pci-sysfs.c): 1 into enable turns its memory decode on and
 * never Bus Master Enable; resource0 maps BAR0 uncached, resourceN_wc a
 * prefetchable BAR write-combined.  A map is the file's whole length,
 * which is the BAR's.
 */

#include <sys/mman.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "scrub.h"

struct rio {
	volatile uint8_t	*bar0;
	size_t			 bar0_len;
	volatile uint8_t	*win;
};

static struct rio	rio;

static uint32_t
rio_rd(void *arg, uint32_t off)
{
	struct rio	*r = arg;

	if ((size_t)off + 4 > r->bar0_len)
		return (~0U);
	return (*(volatile uint32_t *)(r->bar0 + off));
}

static void
rio_wr(void *arg, uint32_t off, uint32_t v)
{
	struct rio	*r = arg;

	if ((size_t)off + 4 <= r->bar0_len)
		*(volatile uint32_t *)(r->bar0 + off) = v;
}

static void
rio_fill(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k)
{
	struct rio	*r = arg;

	scrub_fill(r->win + off, len, va, k);
}

static uint64_t
rio_check(void *arg, uint64_t off, uint64_t len, uint64_t va,
    const struct scrub_key *k, uint64_t *first)
{
	struct rio	*r = arg;

	return (scrub_check(r->win + off, len, va, k, first));
}

static uint64_t
rio_peek(void *arg, uint64_t off)
{
	struct rio	*r = arg;

	return (*(volatile uint64_t *)(r->win + off));
}

static uint64_t
rio_ms(void *arg)
{
	struct timespec	ts;

	(void)arg;
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void
rio_nap(void *arg, unsigned int ms)
{
	struct timespec	ts;

	(void)arg;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

/* dir/name mapped shared, read and write, its whole length. */
static volatile uint8_t *
map(const char *dir, const char *name, size_t *len)
{
	char		 path[600];
	struct stat	 st;
	void		*p;
	int		 fd;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >=
	    (int)sizeof(path) || (fd = open(path, O_RDWR | O_CLOEXEC)) < 0)
		return (NULL);
	if (fstat(fd, &st) != 0 || st.st_size <= 0) {
		(void)close(fd);
		return (NULL);
	}
	p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0);
	(void)close(fd);
	if (p == MAP_FAILED)
		return (NULL);
	*len = (size_t)st.st_size;
	return (p);
}

/*
 * The function's decode on, BAR0 when the backend needs it, its window
 * write-combined: 0, or -1.
 */
int
scrub_io_open(const struct scrub_backend *b, const char *dir,
    struct scrub_io *io)
{
	char	path[600], name[32];
	size_t	len;
	int	fd, ok;

	if (snprintf(path, sizeof(path), "%s/enable", dir) >=
	    (int)sizeof(path) || (fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	ok = write(fd, "1", 1) == 1;
	(void)close(fd);
	if (!ok)
		return (-1);
	memset(&rio, 0, sizeof(rio));
	if (b->bar0 && (rio.bar0 = map(dir, "resource0", &rio.bar0_len)) ==
	    NULL)
		return (-1);
	(void)snprintf(name, sizeof(name), "resource%d_wc", b->win_bar);
	if ((rio.win = map(dir, name, &len)) == NULL)
		return (-1);
	io->arg = &rio;
	io->win_len = len;
	io->rd = rio_rd;
	io->wr = rio_wr;
	io->fill = rio_fill;
	io->check = rio_check;
	io->peek = rio_peek;
	io->ms = rio_ms;
	io->nap = rio_nap;
	return (0);
}
