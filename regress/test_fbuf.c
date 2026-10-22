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
 * test_fbuf -- dom0's side of a session's frame buffers (wl_fbuf.c):
 * the checks at BUF_ADD on real descriptors (a memfd, a pipe, a
 * udmabuf's dma-buf when /dev/udmabuf opens, a forged fdinfo), the rate
 * bucket, and every transition of the state table with each buffer's
 * locks counted: never below 0, never above 1, none on a freed buffer.
 */

#include "bin/swm-wl/wl_fbuf.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures, tests, skipped;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

/* --- the checks ------------------------------------------------------ */

#define PAGE	4096
#define W	64
#define H	32

/* A dma-buf of pages pages from /dev/udmabuf, or -1. */
static int
udmabuf(size_t pages)
{
	struct udmabuf_create	c;
	int			dev, mfd, fd;

	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	mfd = memfd_create("test_fbuf", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, (off_t)(pages * PAGE)) != 0 ||
	    fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
		(void)close(dev);
		if (mfd >= 0)
			(void)close(mfd);
		return (-1);
	}
	memset(&c, 0, sizeof(c));
	c.memfd = (uint32_t)mfd;
	c.flags = UDMABUF_FLAGS_CLOEXEC;
	c.size = pages * PAGE;
	fd = ioctl(dev, UDMABUF_CREATE, &c);
	(void)close(mfd);
	(void)close(dev);
	return (fd);
}

static void
epoch_new(struct fbuf_epoch *ep)
{
	memset(ep, 0, sizeof(*ep));
	ep->epoch = 3;
	ep->width = W;
	ep->height = H;
	ep->n = 2;
	ep->l[0].modifier = 0;			/* linear */
	ep->l[0].planes = 1;
	ep->l[0].stride[0] = W * 4;
	ep->l[0].size = 2 * PAGE;		/* W * 4 * H */
	ep->l[1].modifier = 0x0100000000000001ULL;	/* X-tiled */
	ep->l[1].planes = 1;
	ep->l[1].stride[0] = 512;
	ep->l[1].size = 4 * PAGE;
}

static void
add_new(struct bus_buf_add *ba)
{
	memset(ba, 0, sizeof(*ba));
	ba->epoch = 3;
	ba->serial = 1;
	ba->width = W;
	ba->height = H;
	ba->format = BUS_BUF_XRGB8888;
	ba->modifier = 0;
	ba->planes = 1;
	ba->stride[0] = W * 4;
}

static const char	*fdinfo = "/proc/self/fdinfo";

static int
try(int fd, const struct bus_buf_add *ba, const struct fbuf_epoch *ep,
    const char *driver, const char *want)
{
	const char	*why = NULL;
	int		 rv;

	rv = fbuf_check(fd, ba, ep, driver, fdinfo, &why);
	if (want == NULL)
		return (rv == 0);
	return (rv == -1 && why != NULL && strcmp(why, want) == 0);
}

static void
checks(void)
{
	struct fbuf_epoch	ep;
	struct bus_buf_add	ba;
	char			dir[] = "/tmp/test_fbuf.XXXXXX", path[64];
	FILE			*f;
	int			mfd, p[2], fd, small, big;

	epoch_new(&ep);
	add_new(&ba);

	check(try(-1, &ba, &ep, "udmabuf", "not a dma-buf"),
	    "no descriptor: not a dma-buf");
	mfd = memfd_create("not-a-dma-buf", MFD_CLOEXEC);
	(void)ftruncate(mfd, 2 * PAGE);
	check(mfd >= 0 && try(mfd, &ba, &ep, "udmabuf", "not a dma-buf"),
	    "a memfd: not a dma-buf");
	check(pipe(p) == 0 && try(p[0], &ba, &ep, "udmabuf", "not a dma-buf"),
	    "a pipe: not a dma-buf");
	(void)close(p[0]);
	(void)close(p[1]);

	if ((fd = udmabuf(2)) < 0) {
		printf("  SKIP: /dev/udmabuf does not open (%s): the dma-buf "
		    "cases (14 checks)\n", strerror(errno));
		skipped += 14;
		(void)close(mfd);
		return;
	}
	check(try(fd, &ba, &ep, "udmabuf", NULL),
	    "a udmabuf of the layout, its exporter the driver: taken");
	check(try(fd, &ba, &ep, "i915", "not the display GPU's buffer"),
	    "exported by udmabuf, the display GPU's driver i915: refused");
	check(try(fd, &ba, &ep, "udmabu", "not the display GPU's buffer"),
	    "a driver name one byte short: refused, the whole field");

	ba.modifier = 0x0100000000000002ULL;
	check(try(fd, &ba, &ep, "udmabuf", "a format or modifier not offered"),
	    "a modifier not offered");
	ba.modifier = 0;
	ba.format = 0x34325241;			/* AR24 */
	check(try(fd, &ba, &ep, "udmabuf", "a format or modifier not offered"),
	    "ARGB8888: refused");
	ba.format = BUS_BUF_XRGB8888;
	ba.width = W - 1;
	check(try(fd, &ba, &ep, "udmabuf", "not the epoch's size"),
	    "a size of an old epoch");
	ba.width = W;
	ba.stride[0] = W * 4 + 1;
	check(try(fd, &ba, &ep, "udmabuf", "not dom0's layout"),
	    "a stride off by one");
	ba.stride[0] = W * 4;
	ba.offset[0] = 1;
	check(try(fd, &ba, &ep, "udmabuf", "not dom0's layout"),
	    "an offset off by one");
	ba.offset[0] = 0;
	ep.l[0].size = 0;
	check(try(fd, &ba, &ep, "udmabuf", "smaller than its layout"),
	    "a layout with no size (its probe failed): refused");
	ep.l[0].size = 2 * PAGE + 1;
	check(try(fd, &ba, &ep, "udmabuf", "smaller than its layout"),
	    "a buffer one byte short of dom0's");
	ep.l[0].size = 2 * PAGE;
	small = udmabuf(1);
	check(small >= 0 && try(small, &ba, &ep, "udmabuf",
	    "smaller than its layout"), "a buffer one page short, its layout "
	    "valid: refused");
	if (small >= 0)
		(void)close(small);
	/*
	 * The bound above: the layout and a third, rounded up to 2 MiB; for
	 * the layout of 8 KiB, 2 MiB.  A container's and a VM's alike.
	 */
	big = udmabuf(512);
	check(big >= 0 && try(big, &ba, &ep, "udmabuf", NULL),
	    "a buffer at its bound, the layout and a third rounded up to "
	    "2 MiB: taken");
	if (big >= 0)
		(void)close(big);
	big = udmabuf(513);
	check(big >= 0 && try(big, &ba, &ep, "udmabuf",
	    "larger than its layout"), "a buffer a page past its bound: "
	    "refused, larger than its layout");
	if (big >= 0)
		(void)close(big);

	/*
	 * A forged name: a holder may name its buffer with newlines and an
	 * exp_name line of its own; the kernel prints exp_name first, and
	 * only the first counts.
	 */
	if (mkdtemp(dir) != NULL) {
		(void)snprintf(path, sizeof(path), "%s/%d", dir, fd);
		if ((f = fopen(path, "w")) != NULL) {
			fputs("pos:\t0\nflags:\t02\nsize:\t8192\ncount:\t1\n"
			    "exp_name:\tudmabuf\nname:\tx\nexp_name:\ti915\n",
			    f);
			(void)fclose(f);
		}
		fdinfo = dir;
		check(try(fd, &ba, &ep, "i915", "not the display GPU's buffer"),
		    "a name holding a forged exp_name line: the first counts");
		fdinfo = "/proc/self/fdinfo";
		(void)unlink(path);
		(void)rmdir(dir);
	} else
		check(0, "a forged fdinfo's directory");
	(void)close(fd);
	(void)close(mfd);
}

static void
rate(void)
{
	struct fbuf_bucket	b;
	int			i, n;

	memset(&b, 0, sizeof(b));
	for (i = n = 0; i < 20; i++)
		n += fbuf_rate(&b, 1000);
	check(n == FBUF_RATE, "a burst of 8 BUF_ADDs, the 9th to 20th past "
	    "the rate");
	check(fbuf_rate(&b, 1100) == 0, "100 ms later: not one yet");
	check(fbuf_rate(&b, 1125) == 1, "125 ms later: one more");
	for (i = n = 0; i < 20; i++)
		n += fbuf_rate(&b, 10000);
	check(n == FBUF_RATE, "9 s idle: a burst of 8 again, not more");
}

/* --- the state table ------------------------------------------------- */

struct buf {
	int	locks, watched, freed, shown;
	int	held;		/* by another holder: a plane */
	size_t	ndmg;
	int	whole;
	struct bus_buf_rect dmg[BUS_BUF_DAMAGE];
};

static int	bad;	/* a lock below 0 or above 1, a use after free */

static void
op_lock(void *h)
{
	struct buf	*b = h;

	if (b->freed || ++b->locks > 1)
		bad++;
}

static void
op_unlock(void *h)
{
	struct buf	*b = h;

	if (b->freed || --b->locks < 0)
		bad++;
}

static void
op_watch(void *h)
{
	struct buf	*b = h;

	if (b->freed || ++b->watched > 1)
		bad++;
}

static void
op_unwatch(void *h)
{
	struct buf	*b = h;

	if (b->freed || --b->watched < 0)
		bad++;
}

static void
op_show(void *h, const struct bus_buf_rect *r, size_t n)
{
	struct buf	*b = h;

	if (b->freed || b->locks != 1)
		bad++;
	b->shown++;
	b->whole = n == 0;
	b->ndmg = n;
	if (n > 0)
		memcpy(b->dmg, r, n * sizeof(*r));
}

static void
op_freed(void *h)
{
	struct buf	*b = h;

	if (b->freed || b->locks != 0 || b->watched != 0)
		bad++;
	b->freed = 1;
}

static int
op_busy(void *h)
{
	struct buf	*b = h;

	if (b->freed)
		bad++;
	return (b->held);
}

static const struct fbuf_ops	ops = {
	op_lock, op_unlock, op_watch, op_unwatch, op_show, op_freed, op_busy
};

static int
owed(struct fbuf_sess *fs, uint64_t a, uint64_t b)
{
	struct bus_buf_release	rl;

	if (!fbuf_take_owed(fs, &rl))
		return (a == 0);
	return (rl.n == (b != 0 ? 2 : 1) && rl.serial[0] == a &&
	    (b == 0 || rl.serial[1] == b));
}

/* fbuf_admit, then fbuf_add, as dom0 does around its checks. */
static int
addb(struct fbuf_sess *fs, uint64_t serial, uint64_t w, uint64_t h,
    void *b)
{
	if (fbuf_admit(fs, serial) != 0)
		return (-1);
	return (fbuf_add(fs, serial, w, h, b));
}

static struct bus_buf_rect
rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h)
{
	struct bus_buf_rect	r = { x, y, w, h };

	return (r);
}

static void
states(void)
{
	struct fbuf_sess	fs;
	struct buf		b[8];
	struct bus_buf_rect	r1 = rect(0, 0, 4, 4), r2 = rect(10, 10, 2, 2);
	struct bus_buf_rect	many[BUS_BUF_DAMAGE];
	int			i;

	memset(b, 0, sizeof(b));
	bad = 0;
	fbuf_init(&fs, &ops, 1);
	check(addb(&fs, 1, W, H, &b[1]) == 0 &&
	    addb(&fs, 2, W, H, &b[2]) == 0 &&
	    addb(&fs, 3, W, H, &b[3]) == 0 &&
	    addb(&fs, 4, W, H, &b[4]) == 0, "four buffers added");
	check(addb(&fs, 5, W, H, &b[5]) == -1, "a fifth live buffer: "
	    "refused");
	check(addb(&fs, 4, W, H, &b[5]) == -1 &&
	    addb(&fs, 2, W, H, &b[5]) == -1, "a serial not above every "
	    "one before: refused");

	/* A ready frame shows at once; the next replaces it, a release owed. */
	check(fbuf_frame(&fs, 1, NULL, 0, 1) == 0 && b[1].shown == 1 &&
	    b[1].whole && b[1].locks == 1, "frame 1 ready: shown, whole, one "
	    "lock");
	check(fbuf_frame(&fs, 2, &r1, 1, 1) == 0 && b[2].shown == 1 &&
	    b[1].locks == 0 && owed(&fs, 1, 0), "frame 2 shown: 1's lock "
	    "dropped, its release owed");

	/* The damage union: B pending with R1, C replaces it with R2. */
	check(fbuf_frame(&fs, 3, &r1, 1, 0) == 0 && b[3].watched == 1 &&
	    b[3].locks == 1 && b[3].shown == 0, "frame 3 not ready: pending, "
	    "watched, locked");
	check(fbuf_frame(&fs, 4, &r2, 1, 0) == 0 && b[3].locks == 0 &&
	    b[3].watched == 0 && b[4].watched == 1 && owed(&fs, 3, 0),
	    "frame 4 replaces pending 3: 3 released unshown, unwatched");
	fbuf_ready(&fs, &b[4]);
	check(b[4].shown == 1 && b[4].ndmg == 2 && b[4].dmg[0].x == 0 &&
	    b[4].dmg[1].x == 10 && b[4].watched == 0 && b[2].locks == 0 &&
	    owed(&fs, 2, 0), "4 shown with R1 and R2, 3's damage kept; 2 "
	    "released");
	fbuf_ready(&fs, &b[3]);
	check(b[3].shown == 0, "a late readable on a released buffer: "
	    "nothing");

	/* One serial framed 1000 times: one lock. */
	check(fbuf_frame(&fs, 1, &r1, 1, 0) == 0, "frame 1 pending again");
	for (i = 0; i < 1000; i++)
		(void)fbuf_frame(&fs, 1, &r2, 1, 0);
	check(b[1].locks == 1 && b[1].watched == 1 && bad == 0,
	    "1 framed 1000 times while pending: one lock, one watch");

	/* BUF_FRAME of the shown serial while another is pending. */
	check(fbuf_frame(&fs, 4, &r1, 1, 0) == 0 && b[1].locks == 0 &&
	    b[1].watched == 0 && b[4].shown == 2 && b[4].locks == 1 &&
	    owed(&fs, 1, 0), "the shown 4 framed again: pending 1 released, "
	    "4 damaged again, no new lock");

	/* A renderer change: the shown one set again, whole. */
	(void)fbuf_frame(&fs, 2, NULL, 0, 0);
	fbuf_renderer(&fs);
	check(b[4].shown == 3 && b[4].whole && b[2].watched == 1 &&
	    b[2].shown == 1, "a renderer change: 4 set again whole, pending "
	    "2 stays pending");

	/* BUF_REMOVE: pending freed, no release; shown kept until replaced. */
	check(fbuf_remove(&fs, 2) == 0 && b[2].freed && owed(&fs, 0, 0),
	    "pending 2 removed: freed, no release owed");
	check(fbuf_remove(&fs, 4) == 0 && !b[4].freed && b[4].locks == 1,
	    "shown 4 removed: kept while shown");
	check(fbuf_frame(&fs, 4, &r1, 1, 1) == -1, "a frame of removed 4: "
	    "dropped");
	check(addb(&fs, 6, W, H, &b[6]) == 0 &&
	    fbuf_frame(&fs, 6, NULL, 0, 1) == 0 && b[4].freed &&
	    owed(&fs, 0, 0), "6 added and shown: removed 4 freed, no release");
	check(fbuf_frame(&fs, 2, NULL, 0, 1) == -1, "a frame of a freed "
	    "serial: dropped");

	/* A new epoch, n > 0: the shown one stays to the first new frame. */
	(void)fbuf_frame(&fs, 3, NULL, 0, 0);
	fbuf_epoch(&fs, 2, 2);
	check(b[3].freed && b[1].freed && !b[6].freed && b[6].locks == 1,
	    "a new epoch: added and pending freed, shown 6 kept");
	check(fbuf_frame(&fs, 6, NULL, 0, 1) == -1, "a frame of the old "
	    "epoch's 6: dropped");
	check(addb(&fs, 7, W, H, &b[7]) == 0 &&
	    fbuf_frame(&fs, 7, NULL, 0, 1) == 0 && b[6].freed &&
	    owed(&fs, 0, 0), "the new epoch's first frame shown: 6 freed, "
	    "no release");

	/* n 0 with a pending frame; the session gone. */
	memset(&b[0], 0, sizeof(b[0]));
	check(addb(&fs, 8, W, H, &b[0]) == 0 &&
	    fbuf_frame(&fs, 8, NULL, 0, 0) == 0, "8 pending");
	fbuf_epoch(&fs, 3, 0);
	check(b[0].freed && b[7].freed && bad == 0, "BUF_FORMATS n 0: the "
	    "pending and the shown freed, every lock dropped");
	memset(b, 0, sizeof(b));
	fbuf_init(&fs, &ops, 1);
	(void)addb(&fs, 1, W, H, &b[1]);
	(void)addb(&fs, 2, W, H, &b[2]);
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	(void)fbuf_frame(&fs, 2, NULL, 0, 0);
	fbuf_gone(&fs);
	check(b[1].freed && b[2].freed && owed(&fs, 0, 0) && bad == 0,
	    "the session gone, a frame shown and one pending: all freed");

	/* Past 16 rects: the extents. */
	memset(b, 0, sizeof(b));
	fbuf_init(&fs, &ops, 1);
	(void)addb(&fs, 1, W, H, &b[1]);
	(void)addb(&fs, 2, W, H, &b[2]);
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	for (i = 0; i < BUS_BUF_DAMAGE; i++)
		many[i] = rect((uint64_t)i, (uint64_t)i, 1, 1);
	(void)fbuf_frame(&fs, 2, many, BUS_BUF_DAMAGE, 0);
	(void)fbuf_frame(&fs, 2, &r2, 1, 0);
	fbuf_ready(&fs, &b[2]);
	check(b[2].ndmg == 1 && b[2].dmg[0].x == 0 && b[2].dmg[0].y == 0 &&
	    b[2].dmg[0].w == 16 && b[2].dmg[0].h == 16, "17 rects: one, "
	    "their extents, (0, 0) to (16, 16)");
	check(bad == 0, "no lock below 0 or above 1, no use after free");
}


/* The cases the first review named. */
static void
more(void)
{
	struct fbuf_sess	fs;
	struct fbuf_bucket	bk;
	struct buf		b[8];
	struct bus_buf_rect	r1 = rect(0, 0, 4, 4);
	struct bus_buf_release	rl;
	int			i, n;

	memset(b, 0, sizeof(b));
	bad = 0;
	fbuf_init(&fs, &ops, 1);
	(void)addb(&fs, 1, W, H, &b[1]);
	(void)addb(&fs, 2, W, H, &b[2]);
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	(void)fbuf_frame(&fs, 2, NULL, 0, 1);
	check(fbuf_remove(&fs, 1) == 0 && !fbuf_take_owed(&fs, &rl),
	    "a serial owed, then removed: no longer owed");

	check(fbuf_admit(&fs, 10) == 0 && fbuf_admit(&fs, 10) == -1,
	    "a serial admitted and then refused by a check is spent");
	check(fbuf_add(&fs, 11, W, H, &b[3]) == -1, "fbuf_add without "
	    "fbuf_admit: not taken");

	/* A new epoch: the old shown one is not live; the first frame whole. */
	fbuf_epoch(&fs, 2, 2);
	for (i = 3, n = 0; i < 7; i++)
		n += addb(&fs, (uint64_t)(20 + i), W, H, &b[i]) == 0;
	check(n == 4 && !b[2].freed, "four added in the new epoch beside the "
	    "old epoch's shown one");
	check(fbuf_frame(&fs, 23, &r1, 1, 1) == 0 && b[3].whole &&
	    b[2].freed, "the new epoch's first frame shown whole, its own "
	    "damage partial; the old one freed");
	fbuf_gone(&fs);
	check(bad == 0, "no lock below 0 or above 1, no use after free");

	memset(&bk, 0, sizeof(bk));
	for (i = n = 0; i < 20; i++)
		n += fbuf_rate(&bk, 0);
	check(n == FBUF_RATE, "a first call at 0 ms: a burst of 8, and no "
	    "refill at 0 after it");
	(void)fbuf_rate(&bk, 1000);
	for (i = 0; i < 7; i++)
		(void)fbuf_rate(&bk, 1000);
	(void)fbuf_rate(&bk, 1000);
	check(fbuf_rate(&bk, 500) == 0 && fbuf_rate(&bk, 1000) == 0,
	    "a clock that goes back credits nothing");
}

/* A copied frame in dma-buf mode; a serial looked up. */
static void
copied(void)
{
	struct fbuf_sess	fs;
	struct buf		b[4];
	struct bus_buf_rect	r1 = rect(0, 0, 4, 4);

	memset(b, 0, sizeof(b));
	bad = 0;
	fbuf_init(&fs, &ops, 1);
	(void)addb(&fs, 1, W, H, &b[1]);
	(void)addb(&fs, 2, W, H, &b[2]);
	(void)addb(&fs, 3, W, H, &b[3]);
	check(fbuf_get(&fs, 2) == &b[2] && fbuf_get(&fs, 9) == NULL,
	    "fbuf_get: a held serial's buffer, NULL for one not held");
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	(void)fbuf_frame(&fs, 2, &r1, 1, 0);
	fbuf_copied(&fs);
	check(b[1].locks == 0 && b[2].locks == 0 && b[2].watched == 0 &&
	    !b[1].freed && !b[2].freed && owed(&fs, 1, 2),
	    "a copied frame: the shown and the pending leave, both owed, "
	    "kept");
	check(fbuf_frame(&fs, 3, &r1, 1, 1) == 0 && b[3].whole,
	    "the next frame from a buffer after a copied one is whole");
	(void)fbuf_remove(&fs, 2);
	check(fbuf_get(&fs, 2) == NULL, "fbuf_get: a removed serial, NULL");
	fbuf_epoch(&fs, 2, 1);
	check(fbuf_get(&fs, 3) == NULL, "fbuf_get: an old epoch's, NULL");
	fbuf_gone(&fs);
	check(bad == 0, "copied: no lock below 0 or above 1, no use after "
	    "free");
}

/* fd's info in dir, as the kernel prints a dma-buf's: count c, or none. */
static void
info(const char *dir, int fd, const char *count)
{
	char	 path[256];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/%d", dir, fd);
	if ((f = fopen(path, "w")) == NULL)
		return;
	/* A name holding a count line of its own, after the kernel's. */
	fprintf(f, "pos:\t0\nflags:\t02\nsize:\t8192\n%sexp_name:\ti915\n"
	    "name:\tx\n%s", count, count[0] != '\0' ? "count:\t1\n" : "");
	(void)fclose(f);
}

static void
unfile(const char *dir, int fd)
{
	char	path[256];

	(void)snprintf(path, sizeof(path), "%s/%d", dir, fd);
	(void)unlink(path);
}

/*
 * The buffers dom0 gave (minor 7, bound 3): the file count read from a
 * dma-buf's info, the first count line only, a name's never; a buffer
 * live while dom0 holds its serial or another holds the dma-buf, a count
 * not read counting live; the rest closed and forgotten; at most
 * FBUF_GIVEN kept; every one closed when the session goes.
 */
static void
given(void)
{
	struct fbuf_sess	fs;
	struct buf		b[8];
	char			dir[] = "/tmp/test_fbuf.XXXXXX";
	int			p[FBUF_GIVEN + 4][2], i, ok;

	printf("\n--- the buffers dom0 gave ---\n");
	if (mkdtemp(dir) == NULL) {
		check(0, "a forged fdinfo's directory");
		return;
	}
	for (i = 0; i < FBUF_GIVEN + 4; i++)
		if (pipe(p[i]) != 0 ||
		    fcntl(p[i][0], F_SETFL, O_NONBLOCK) != 0) {
			check(0, "pipes");
			return;
		}
	info(dir, p[0][1], "count:\t3\n");
	info(dir, p[1][1], "");
	info(dir, p[2][1], "count:\tx\n");
	info(dir, p[3][1], "count:\t0\n");
	check(fbuf_count(p[0][1], dir) == 3, "count: 3 read, the name's 1 "
	    "not");
	check(fbuf_count(p[1][1], dir) == -1 &&
	    fbuf_count(p[2][1], dir) == -1 &&
	    fbuf_count(p[3][1], dir) == -1 &&
	    fbuf_count(p[4][1], dir) == -1,
	    "no count, a word, 0, no info: none read");
	check(fbuf_count(p[0][1], "/proc/self/fdinfo") == -1,
	    "a pipe's own info has no count");

	memset(b, 0, sizeof(b));
	bad = 0;
	fbuf_init(&fs, &ops, 1);
	ok = addb(&fs, 1, W, H, &b[1]) == 0 && addb(&fs, 2, W, H, &b[2]) == 0;
	for (i = 0; i < 5; i++)
		ok &= fbuf_give(&fs, (uint64_t)i + 1, p[i][1]) == 0;
	/* 1, 2: dom0's; 3: the session too; 4: dom0's fd alone; 5: no info. */
	info(dir, p[0][1], "count:\t9\n");
	info(dir, p[2][1], "count:\t2\n");
	info(dir, p[3][1], "count:\t1\n");
	unfile(dir, p[4][1]);
	info(dir, p[1][1], "count:\t1\n");
	check(ok && fbuf_live(&fs, dir) == 4 && fs.ngiven == 4,
	    "held by dom0, by the session, or unread: live; dom0's fd "
	    "alone: forgotten");
	check(read(p[3][0], b, 1) == 0, "the forgotten one's fd closed");
	check(read(p[0][0], b, 1) == -1 && errno == EAGAIN,
	    "the live ones' fds open");

	/* dom0 lets go of 1 and 2: their counts decide. */
	info(dir, p[0][1], "count:\t1\n");
	fbuf_epoch(&fs, 2, 0);
	check(fbuf_live(&fs, dir) == 2 && fs.ngiven == 2,
	    "out of dom0's hands, 1 and 2 by their counts: 2 forgotten");
	for (i = 5, ok = 1; i < 11; i++)
		ok &= fbuf_give(&fs, (uint64_t)i + 1, p[i][1]) == 0;
	check(ok && fs.ngiven == FBUF_GIVEN, "eight kept");
	check(fbuf_give(&fs, 99, p[11][1]) == -1,
	    "a ninth: not taken");
	fbuf_gone(&fs);
	check(fs.ngiven == 0 && read(p[2][0], b, 1) == 0 &&
	    read(p[10][0], b, 1) == 0, "the session gone: "
	    "every one closed");
	check(bad == 0, "no lock below 0 or above 1, none on a freed buffer");
	for (i = 0; i < FBUF_GIVEN + 4; i++) {
		unfile(dir, p[i][1]);
		(void)close(p[i][0]);
	}
	(void)close(p[11][1]);
	(void)rmdir(dir);
}

/*
 * A release waits for the plane (doc/design-dom0-scanout.md): a buffer
 * something still holds once dom0 has left it stays owed, the others
 * go; let go, it goes at the next take; freed while owed, owed nothing;
 * the session gone, nothing owed, and no busy asked of a freed buffer.
 */
static void
plane(void)
{
	struct fbuf_sess	fs;
	struct bus_buf_release	rl;
	struct buf		b[8];

	printf("\n--- a release waits for the plane ---\n");
	memset(b, 0, sizeof(b));
	bad = 0;
	fbuf_init(&fs, &ops, 1);
	check(addb(&fs, 1, W, H, &b[1]) == 0 && addb(&fs, 2, W, H, &b[2]) == 0 &&
	    addb(&fs, 3, W, H, &b[3]) == 0, "three added");
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	b[1].held = 1;		/* on the plane */
	(void)fbuf_frame(&fs, 2, NULL, 0, 1);
	check(fs.nowed == 1 && fbuf_owed_ready(&fs) == 0 &&
	    !fbuf_take_owed(&fs, &rl) && fs.nowed == 1,
	    "1 left, but on the plane: owed, not taken");
	b[2].held = 1;
	(void)fbuf_frame(&fs, 3, NULL, 0, 1);
	b[1].held = 0;		/* the flip past it */
	check(fbuf_owed_ready(&fs) == 1 && fbuf_take_owed(&fs, &rl) &&
	    rl.n == 1 && rl.serial[0] == 1 && fs.nowed == 1,
	    "1 let go: taken; 2, on the plane, still owed");
	check(fbuf_remove(&fs, 2) == 0 && fs.nowed == 0 && b[2].freed,
	    "2 removed while owed: freed, owed nothing");
	(void)fbuf_frame(&fs, 1, NULL, 0, 1);
	b[3].held = 1;
	fbuf_gone(&fs);
	check(fs.nowed == 0 && !fbuf_take_owed(&fs, &rl) && b[1].freed &&
	    b[3].freed, "the session gone: every buffer freed, nothing owed");
	check(bad == 0, "no lock below 0 or above 1, no busy of a freed "
	    "buffer");
}

int
main(void)
{
	printf("=== test_fbuf ===\n");
	checks();
	rate();
	states();
	more();
	copied();
	given();
	plane();
	printf("\n--- %d/%d passed, %d failed, %d skipped ---\n",
	    tests - failures, tests, failures, skipped);
	return (failures > 0);
}
