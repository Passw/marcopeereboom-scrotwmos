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
 * test_guest_frame -- a VM's scrotwmd sending its frames as dma-bufs
 * (bin/scrotwmd/guest_frame.c, doc/design-vm-frames.md), on fakes of the
 * guest's DRM: libdrm's PRIME import, VIRTGPU_GET_CAPS,
 * VIRTGPU_RESOURCE_INFO and handle close are played here, and a fence is
 * a pipe, readable once it signals, as a sync file is.  dma-buf mode on
 * rdev 0; native context told by the DRM capset's context type; the
 * resource id of a buffer, every handle closed; a frame named only once
 * its fence is readable, never before, and in build order when two
 * signal at once; a fence that never signals holds every frame behind
 * it, and the queue takes none past GFR_FRAMES; native context with no
 * native fence waits on its dma-buf; Venus with none copies.
 */

#include "bin/scrotwmd/guest_frame.h"

#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <virtgpu_drm.h>

static int	failures, tests;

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

/* The descriptors this process holds. */
static int
nfds(void)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	(void)closedir(d);
	return (n);
}

/* --- the guest's DRM, faked ---------------------------------------------- */

#define FAKE_DRM	77		/* the render node file gfr_res gets */
#define FAKE_HANDLES	8

static struct {
	int		 prime_fails;
	int		 info_fails;
	uint32_t	 res;		/* RESOURCE_INFO's answer */
	int		 dmabuf;	/* the descriptor PRIME took */
	uint32_t	 next;		/* the last handle given */
	int		 open[FAKE_HANDLES];	/* by handle */
	int		 infos;		/* RESOURCE_INFOs on an open one */
	int		 bad;		/* a call on another file, handle */
	int		 caps_fails;	/* no DRM capset */
	uint32_t	 caps_size;	/* the host's capset size */
	uint32_t	 ctx;		/* its context type */
} drm;

static int
fake_open(void)
{
	int	i, n = 0;

	for (i = 0; i < FAKE_HANDLES; i++)
		n += drm.open[i];
	return (n);
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	if (fd != FAKE_DRM)
		drm.bad++;
	drm.dmabuf = prime_fd;
	if (drm.prime_fails) {
		errno = EINVAL;
		return (-1);
	}
	*handle = ++drm.next % FAKE_HANDLES;
	drm.open[*handle] = 1;
	return (0);
}

/* The kernel copies the shorter of the two (virtgpu_ioctl.c:452). */
static int
fake_caps(struct drm_virtgpu_get_caps *gc)
{
	uint32_t	cap[8];
	size_t		n = drm.caps_size;

	if (gc->cap_set_id != VIRTGPU_DRM_CAPSET_DRM || gc->size == 0 ||
	    drm.caps_fails) {
		errno = EINVAL;
		return (-1);
	}
	memset(cap, 0xa5, sizeof(cap));
	cap[4] = drm.ctx;		/* context_type */
	if (n > gc->size)
		n = gc->size;
	if (n > sizeof(cap))
		n = sizeof(cap);
	memcpy((void *)(uintptr_t)gc->addr, cap, n);
	return (0);
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	struct drm_virtgpu_resource_info	*ri = arg;

	if (fd == FAKE_DRM && request == DRM_IOCTL_VIRTGPU_GET_CAPS)
		return (fake_caps(arg));
	if (fd != FAKE_DRM || request != DRM_IOCTL_VIRTGPU_RESOURCE_INFO ||
	    ri->bo_handle >= FAKE_HANDLES || !drm.open[ri->bo_handle]) {
		drm.bad++;
		errno = EINVAL;
		return (-1);
	}
	drm.infos++;
	if (drm.info_fails) {
		errno = ENOENT;
		return (-1);
	}
	ri->res_handle = drm.res;
	ri->size = 4096;
	return (0);
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	if (fd != FAKE_DRM || handle >= FAKE_HANDLES || !drm.open[handle]) {
		drm.bad++;
		return (-1);
	}
	drm.open[handle] = 0;
	return (0);
}

/* --- the tests ----------------------------------------------------------- */

static const struct gfr_dev	nctx = { 0, 1 }, nctx_fenced = { 1, 1 };
static const struct gfr_dev	venus = { 0, 0 }, venus_fenced = { 1, 0 };

static void
why(void)
{
	printf("\n-- dma-buf mode --\n");
	check(gfr_why(&nctx_fenced, 0) == NULL,
	    "native context with native fences, rdev 0: dma-buf mode");
	check(gfr_why(&nctx, 0) == NULL,
	    "native context with no native fence, rdev 0: dma-buf mode");
	check(gfr_why(&venus_fenced, 0) == NULL,
	    "Venus with native fences, rdev 0: dma-buf mode");
	check(gfr_why(&venus, 0) != NULL,
	    "Venus with no native fence: copies");
	check(gfr_why(&nctx_fenced, 0xe280) != NULL &&
	    gfr_why(&venus_fenced, 1) != NULL,
	    "a render node named (rdev not 0): copies");
}

static void
nctx_caps(void)
{
	printf("\n-- native context, told by the device --\n");
	memset(&drm, 0, sizeof(drm));
	drm.caps_size = 32;
	drm.ctx = 3;
	check(gfr_nctx(FAKE_DRM) == 1 && drm.bad == 0,
	    "the DRM capset's context type i915: native context");
	drm.ctx = 1;
	check(gfr_nctx(FAKE_DRM) == 0, "another context type (msm): not");
	drm.ctx = 3;
	drm.caps_fails = 1;
	check(gfr_nctx(FAKE_DRM) == 0,
	    "no DRM capset: not");
	drm.caps_fails = 0;
	drm.caps_size = 16;
	check(gfr_nctx(FAKE_DRM) == 0,
	    "a capset short of its context type: not");
}

static void
res(void)
{
	uint32_t	r;
	int		p[2];

	printf("\n-- the resource id --\n");
	if (pipe2(p, O_CLOEXEC) != 0) {
		check(0, "pipe");
		return;
	}
	memset(&drm, 0, sizeof(drm));
	drm.res = 0xfffffffe;
	r = 0;
	check(gfr_res(FAKE_DRM, p[0], &r) == 0 && r == 0xfffffffe &&
	    drm.dmabuf == p[0] && drm.infos == 1,
	    "VIRTGPU_RESOURCE_INFO on the dma-buf's handle gives its id");
	check(fake_open() == 0 && drm.bad == 0,
	    "the handle imported for it closed, every call on that file");
	drm.res = 0;
	r = 7;
	check(gfr_res(FAKE_DRM, p[0], &r) == -1 && r == 7 &&
	    fake_open() == 0, "id 0, no resource: none, the handle closed");
	drm.res = 5;
	drm.info_fails = 1;
	check(gfr_res(FAKE_DRM, p[0], &r) == -1 && r == 7 &&
	    fake_open() == 0, "RESOURCE_INFO refused: none, the handle closed");
	drm.info_fails = 0;
	drm.prime_fails = 1;
	check(gfr_res(FAKE_DRM, p[0], &r) == -1 && r == 7 &&
	    fake_open() == 0 && drm.bad == 0,
	    "no handle for the dma-buf: none, nothing to close");
	(void)close(p[0]);
	(void)close(p[1]);
}

static void
wait_fd(void)
{
	struct stat	a, b;
	int		p[2], fd, start = nfds();

	printf("\n-- what a frame waits on --\n");
	if (pipe2(p, O_CLOEXEC) != 0) {
		check(0, "pipe");
		return;
	}
	check(gfr_wait_fd(&nctx_fenced, p[1], p[0]) == p[1] &&
	    gfr_wait_fd(&venus_fenced, p[1], p[0]) == p[1],
	    "a native fence: the frame waits on it");
	fd = gfr_wait_fd(&nctx, -1, p[0]);
	check(fd >= 0 && fd != p[0] && fstat(fd, &a) == 0 &&
	    fstat(p[0], &b) == 0 && a.st_ino == b.st_ino &&
	    a.st_dev == b.st_dev && (fcntl(fd, F_GETFD) & FD_CLOEXEC),
	    "native context, no native fence: a copy of its dma-buf, "
	    "close-on-exec");
	if (fd >= 0)
		(void)close(fd);
	check(gfr_wait_fd(&venus, -1, p[0]) == -1,
	    "Venus, no native fence: nothing to wait on");
	(void)close(p[0]);
	(void)close(p[1]);
	check(nfds() == start, "descriptors back to the start");
}

/* A fence: [0] waited on, [1] written when it signals. */
static int
fence(int f[2])
{
	return (pipe2(f, O_CLOEXEC | O_NONBLOCK));
}

static void
signal_fence(int f[2])
{
	(void)write(f[1], "s", 1);
}

static int	dropped[GFR_FRAMES + 1], ndropped;

static void
drop(void *b)
{
	if (ndropped <= GFR_FRAMES)
		dropped[ndropped++] = *(int *)b;
}

static struct gfr_frame
frame(int *b, int fd, uint64_t n)
{
	struct gfr_frame	f;

	memset(&f, 0, sizeof(f));
	f.b = b;
	f.fd = fd;
	f.bf.n = n;
	return (f);
}

static void
order(void)
{
	struct gfr_queue	q;
	struct gfr_frame	f, got;
	int			fa[2], fb[2], a = 1, b = 2, start = nfds();
	int			r1, r2, r3;

	printf("\n-- frames named once their fences signal --\n");
	memset(&q, 0, sizeof(q));
	check(gfr_head(&q) == -1 && gfr_ready(&q, &got) == 0,
	    "nothing waits: nothing to watch, nothing ready");
	if (fence(fa) != 0 || fence(fb) != 0) {
		check(0, "pipe");
		return;
	}
	f = frame(&a, fa[0], 1);
	check(gfr_push(&q, &f) == 0, "the first frame waits on its fence");
	f = frame(&b, fb[0], 2);
	check(gfr_push(&q, &f) == 0, "the second waits behind it");
	check(gfr_head(&q) == fa[0], "the oldest frame's fence is watched");
	check(gfr_ready(&q, &got) == 0, "no fence signaled: none named");
	signal_fence(fb);
	check(gfr_ready(&q, &got) == 0 && gfr_head(&q) == fa[0],
	    "the second's fence first: still none, it never passes the "
	    "first");
	signal_fence(fa);
	r1 = gfr_ready(&q, &got);
	check(r1 == 1 && got.b == &a && got.bf.n == 1 && got.fd == -1,
	    "both signaled: the first named first, its damage kept");
	check(gfr_head(&q) == fb[0], "then the second's fence watched");
	r2 = gfr_ready(&q, &got);
	check(r2 == 1 && got.b == &b && got.bf.n == 2,
	    "then the second");
	r3 = gfr_ready(&q, &got);
	check(r3 == 0 && gfr_head(&q) == -1 && q.n == 0,
	    "then none waits");
	(void)close(fa[1]);
	(void)close(fb[1]);
	check(nfds() == start,
	    "each fence closed once its frame is named");
}

static void
never(void)
{
	struct gfr_queue	q;
	struct gfr_frame	f, got;
	struct timespec		t0, t1;
	int			fs[GFR_FRAMES + 1][2], bufs[GFR_FRAMES + 1];
	int			i, ok = 1, none = 1, start = nfds();
	long			ms;

	printf("\n-- a fence that never signals --\n");
	memset(&q, 0, sizeof(q));
	for (i = 0; i <= GFR_FRAMES; i++) {
		bufs[i] = i + 10;
		if (fence(fs[i]) != 0) {
			check(0, "pipe");
			return;
		}
	}
	for (i = 0; i < GFR_FRAMES; i++) {
		f = frame(&bufs[i], fs[i][0], 0);
		ok &= gfr_push(&q, &f) == 0;
		if (i > 0)
			signal_fence(fs[i]);
	}
	check(ok, "a frame waits on each of the swapchain's buffers");
	f = frame(&bufs[GFR_FRAMES], fs[GFR_FRAMES][0], 0);
	check(gfr_push(&q, &f) == -1 && q.n == GFR_FRAMES,
	    "none past them: the queue takes no more than GFR_FRAMES");
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < 1000; i++)
		none &= gfr_ready(&q, &got) == 0;
	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	printf("    1000 looks in %ld ms\n", ms);
	check(none, "the first's fence never signals: no frame named, "
	    "the later ones' signaled behind it");
	check(ms < 500, "1000 looks, none waiting");
	ndropped = 0;
	gfr_clear(&q, drop);
	check(ndropped == GFR_FRAMES && dropped[0] == 10 &&
	    dropped[GFR_FRAMES - 1] == 10 + GFR_FRAMES - 1 &&
	    q.n == 0 && gfr_head(&q) == -1,
	    "dropped (a new epoch), oldest first, each buffer let go");
	for (i = 0; i <= GFR_FRAMES; i++)
		(void)close(fs[i][1]);
	(void)close(fs[GFR_FRAMES][0]);
	check(nfds() == start, "every fence closed");
}

static void
dmabuf_poll(void)
{
	struct gfr_queue	q;
	struct gfr_frame	f, got;
	int			buf[2], fd, b = 3, start = nfds();

	printf("\n-- native context with no native fence --\n");
	memset(&q, 0, sizeof(q));
	/* The dma-buf: readable once the guest kernel's fence on it is. */
	if (fence(buf) != 0) {
		check(0, "pipe");
		return;
	}
	fd = gfr_wait_fd(&nctx, -1, buf[0]);
	f = frame(&b, fd, 0);
	check(fd >= 0 && gfr_push(&q, &f) == 0,
	    "the frame waits on its dma-buf");
	check(gfr_ready(&q, &got) == 0,
	    "the submit's fence on it not signaled: not named");
	signal_fence(buf);
	check(gfr_ready(&q, &got) == 1 && got.b == &b,
	    "signaled: named");
	(void)close(buf[0]);
	(void)close(buf[1]);
	check(nfds() == start, "the copy closed, the dma-buf the caller's");
}

int
main(void)
{
	printf("=== test_guest_frame ===\n");
	why();
	nctx_caps();
	res();
	wait_fd();
	order();
	never();
	dmabuf_poll();
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures > 0);
}
