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
 * vgpu_client -- the guest's half of test_vm_gpu.sh, run as /init in the
 * guest (doc/design-vm-gpu.md).  The guest's kernel drives swm-vmm's
 * GPU device with its own virtio-gpu driver; this program is a user of
 * that driver, as a compositor on a VM with no GPU will be.  It opens
 * /dev/dri/card0, makes a 640x480 dumb buffer, and sets the 640x480 mode
 * on the first connected connector with the buffer in a first color (the
 * modeset's plane update transfers and flushes the whole plane).  Then it
 * fills the buffer with a second color and flushes the whole of it as
 * damage (DIRTYFB): the second color in the window is that flush's alone.
 * It says what it did on the console as
 *
 *	vgpu_client: 640x480 0x00336699 crtc C connector N flushed
 *
 * Then, on the bus port, the console leg (console(), below), and it
 * powers the guest off; as PID 1 it may not exit.  Any step that
 * fails says "vgpu_client: FAIL <step>" and powers off the same way: the
 * host's verdict is the pixels, the line only says why there are none.
 *
 * On a 3D path (the device offers VIRGL, no scanout, one capset,
 * DRM) it draws nothing.  It asks its kernel for a context of the Venus
 * capset, which the kernel refuses itself, as the device did not list it
 * (EINVAL), then for one of DRM, which the kernel makes and sends to the
 * device as CTX_CREATE, and says
 *
 *	vgpu_client: 3d capset 4 EINVAL, capset 6 context made
 *
 * the host's verdict being the fake vmm-gfx's line for that CTX_CREATE.
 * Then native context's shared page, a blob, and requests on it fenced,
 * the page mapped and its responses read, its last word written, the
 * page closed, and a second blob mapped in its place (requests):
 *
 *	vgpu_client: nctx shared page made, 40 requests fenced, map made
 *	vgpu_client: nctx responses seqno S: contexts C made R refused, ...
 *	vgpu_client: second map made
 * Last, VC_FENCES fenced requests one at a time, each EXECBUFFER to its
 * fence signalled timed: the guest's whole round trip, its notify's MMIO
 * exit, the VMM, the fake vmm-gfx and the interrupt back (doc/design-gfx-
 * vm.md, decision 32, the client's measure):
 *	vgpu_client: nctx fence p50 A us p99 B us max C us over N
 *
 * On Venus's path (the device lists capset 4 alone) it is the other way
 * round: DRM refused, a Venus context made, and its ring blob, Venus's
 * first commands on it fenced, and the blob mapped:
 *
 *	vgpu_client: 3d capset 6 EINVAL, capset 4 context made
 *	vgpu_client: venus ring blob made, its commands fenced, map made
 *
 * and, the map made, the ring driven through the guest's own mappings,
 * its round trips timed (ring_map, below):
 *	vgpu_client: venus ring through the map: reply at P, version V
 *	vgpu_client: venus ring p50 A ns p99 B ns max C ns over N
 *
 * Bare ioctls, no libdrm: it is static and alone in its initramfs.
 */

#include "regress/vn_cs.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/i915_drm.h>
#include <drm/virtgpu_drm.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VC_W		640
#define VC_H		480
#define VC_MODESET	0x00112233u	/* XRGB8888, at the modeset */
#define VC_COLOR	0x00336699u	/* XRGB8888, at the flush */
#define VC_MAX		16		/* crtcs, connectors, encoders */
#define VC_MODES	64
#define VC_CONNECTED	1		/* connector_status_connected */
#define VC_WAIT_MS	10000		/* the driver's probe, at most */
#define VC_POLL_MS	10
#define VC_PORT_MS	1000		/* the bus port, once the card is up */
#define VC_CON_BYTES	(1024 * 1024)	/* past what the relay holds */
#define VC_CON_MS	30000		/* the console's writes, at most */
#define VC_TICK_MS	100
#define VC_CURSOR	64		/* the cursor plane's buffer, square */
#define VC_VENUS	4		/* capset ids */
#define VC_DRM		6

/*
 * Native context's requests, as virglrenderer 1.3.0's src/drm_hw.h and
 * src/drm/i915/i915_proto.h have them: a header, and IOCTL_SIMPLE of an
 * i915 request with its argument after; and its response, its length
 * and the ioctl's result, at the request's offset in the page's
 * response region.
 */
#define VC_CCMD_SIMPLE	1
#define VC_SHMEM	(64 * 1024)	/* the shared page's blob */
#define VC_REQS		20		/* contexts, VMs: past 16 */
#define VC_RSP		32		/* a response's room */
#define VC_PATTERN	0x00c0ffeeu	/* the page's last word */
#define VC_FENCES	5000		/* the fence measure's round trips */

struct vc_simple {
	uint32_t	cmd;	/* the header: ccmd, len, seqno, rsp_off */
	uint32_t	len;
	uint32_t	seqno;
	uint32_t	rsp_off;
	uint32_t	ioctl;
	uint32_t	pad;
	struct drm_i915_gem_context_create arg;
};

struct vc_vm {
	uint32_t	cmd;
	uint32_t	len;
	uint32_t	seqno;
	uint32_t	rsp_off;
	uint32_t	ioctl;
	uint32_t	pad;
	struct drm_i915_gem_vm_control arg;
};

struct vc_rsp {
	uint32_t	len;
	int32_t		ret;
};

struct vc_buf {
	uint32_t	 fb_id;
	uint32_t	 pitch;		/* in pixels */
	uint32_t	*px;
};

static void
fail(const char *step)
{
	printf("vgpu_client: FAIL %s: %s\n", step, strerror(errno));
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static int
xioctl(int fd, unsigned long req, void *arg)
{
	int	rv;

	do {
		rv = ioctl(fd, req, arg);
	} while (rv == -1 && (errno == EINTR || errno == EAGAIN));
	return (rv);
}

/* devtmpfs, and the console as stdout: an initramfs may give us none. */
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

/* The card, once the driver has probed; it probes after /init starts. */
static int
open_card(void)
{
	struct timespec	ts = { 0, VC_POLL_MS * 1000 * 1000 };
	int		fd, i;

	for (i = 0; i < VC_WAIT_MS / VC_POLL_MS; i++) {
		if ((fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC)) >= 0)
			return (fd);
		(void)nanosleep(&ts, NULL);
	}
	fail("open /dev/dri/card0");
	return (-1);
}

/* The card's first crtc, and its connectors in conns; their count. */
static uint32_t
get_resources(int fd, uint32_t *crtc, uint32_t *conns)
{
	struct drm_mode_card_res	res;
	uint32_t			crtcs[VC_MAX], encs[VC_MAX];
	uint32_t			fbs[VC_MAX];

	memset(&res, 0, sizeof(res));
	if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0)
		fail("GETRESOURCES");
	if (res.count_crtcs == 0 || res.count_connectors == 0 ||
	    res.count_crtcs > VC_MAX || res.count_connectors > VC_MAX ||
	    res.count_encoders > VC_MAX || res.count_fbs > VC_MAX) {
		errno = ERANGE;
		fail("GETRESOURCES counts");
	}
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.connector_id_ptr = (uintptr_t)conns;
	res.encoder_id_ptr = (uintptr_t)encs;
	res.fb_id_ptr = (uintptr_t)fbs;
	if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0)
		fail("GETRESOURCES ids");
	*crtc = crtcs[0];
	return (res.count_connectors);
}

/*
 * The first connected connector with a 640x480 mode; its mode in *m.
 * The kernel copies the modes only into room for all of them, so more
 * than VC_MODES is a failure, not a short list.
 */
static uint32_t
find_connector(int fd, const uint32_t *conn, uint32_t n,
    struct drm_mode_modeinfo *m)
{
	struct drm_mode_get_connector	gc;
	struct drm_mode_modeinfo	modes[VC_MODES];
	uint32_t			i, j, want;

	for (i = 0; i < n; i++) {
		memset(&gc, 0, sizeof(gc));
		gc.connector_id = conn[i];
		if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) != 0)
			fail("GETCONNECTOR");
		if (gc.connection != VC_CONNECTED || gc.count_modes == 0)
			continue;
		if ((want = gc.count_modes) > VC_MODES) {
			errno = ERANGE;
			fail("GETCONNECTOR: more modes than room");
		}
		gc.modes_ptr = (uintptr_t)modes;
		gc.count_props = gc.count_encoders = 0;
		if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) != 0)
			fail("GETCONNECTOR modes");
		if (gc.count_modes > want) {
			errno = ERANGE;
			fail("GETCONNECTOR: the modes grew");
		}
		for (j = 0; j < gc.count_modes; j++)
			if (modes[j].hdisplay == VC_W &&
			    modes[j].vdisplay == VC_H) {
				*m = modes[j];
				return (conn[i]);
			}
	}
	errno = ENOENT;
	fail("no connected connector with a 640x480 mode");
	return (0);
}

/* A 640x480 dumb buffer, a framebuffer on it, and its pixels mapped. */
static void
make_buffer(int fd, struct vc_buf *b)
{
	struct drm_mode_create_dumb	cd;
	struct drm_mode_map_dumb	md;
	struct drm_mode_fb_cmd		fb;

	memset(&cd, 0, sizeof(cd));
	cd.width = VC_W;
	cd.height = VC_H;
	cd.bpp = 32;
	if (xioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0)
		fail("CREATE_DUMB");
	memset(&fb, 0, sizeof(fb));
	fb.width = VC_W;
	fb.height = VC_H;
	fb.pitch = cd.pitch;
	fb.bpp = 32;
	fb.depth = 24;
	fb.handle = cd.handle;
	if (xioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb) != 0)
		fail("ADDFB");
	memset(&md, 0, sizeof(md));
	md.handle = cd.handle;
	if (xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0)
		fail("MAP_DUMB");
	b->px = mmap(NULL, (size_t)cd.size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, fd, (off_t)md.offset);
	if (b->px == MAP_FAILED)
		fail("mmap");
	b->fb_id = fb.fb_id;
	b->pitch = cd.pitch / 4;
}

static void
fill(const struct vc_buf *b, uint32_t color)
{
	uint32_t	x, y;

	for (y = 0; y < VC_H; y++)
		for (x = 0; x < VC_W; x++)
			b->px[y * b->pitch + x] = color;
}

static void
set_mode(int fd, uint32_t crtc, uint32_t *conn,
    const struct drm_mode_modeinfo *mode, const struct vc_buf *b)
{
	struct drm_mode_crtc	sc;

	memset(&sc, 0, sizeof(sc));
	sc.crtc_id = crtc;
	sc.fb_id = b->fb_id;
	sc.set_connectors_ptr = (uintptr_t)conn;
	sc.count_connectors = 1;
	sc.mode = *mode;
	sc.mode_valid = 1;
	if (xioctl(fd, DRM_IOCTL_MODE_SETCRTC, &sc) != 0)
		fail("SETCRTC");
}

/* The whole buffer as damage: the driver's transfer and flush of it. */
static void
flush(int fd, const struct vc_buf *b)
{
	struct drm_mode_fb_dirty_cmd	dirty;
	struct drm_clip_rect		clip;

	clip.x1 = clip.y1 = 0;
	clip.x2 = VC_W;
	clip.y2 = VC_H;
	memset(&dirty, 0, sizeof(dirty));
	dirty.fb_id = b->fb_id;
	dirty.num_clips = 1;
	dirty.clips_ptr = (uintptr_t)&clip;
	if (xioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) != 0)
		fail("DIRTYFB");
}

/*
 * The bus port the VMM relays to dom0: the lowest-numbered vport, or
 * -1.  The console, hvc0, is a port too, added after the bus, and it
 * opens as a plain port until it is made the console: the first a
 * directory lists may be it (the agent's open_wire).
 */
static int
open_port(void)
{
	struct timespec	 ts = { 0, VC_POLL_MS * 1000 * 1000 };
	char		 path[280];
	DIR		*d;
	struct dirent	*e;
	unsigned	 dev, port, bdev, bport;
	char		 tail;
	int		 fd = -1, i;

	for (i = 0; fd < 0 && i < VC_PORT_MS / VC_POLL_MS; i++) {
		if (i > 0)
			(void)nanosleep(&ts, NULL);
		if ((d = opendir("/dev")) == NULL)
			continue;
		path[0] = '\0';
		bdev = bport = UINT_MAX;
		while ((e = readdir(d)) != NULL)
			if (sscanf(e->d_name, "vport%up%u%c", &dev, &port,
			    &tail) == 2 && (dev < bdev ||
			    (dev == bdev && port < bport)) &&
			    snprintf(path, sizeof(path), "/dev/%s",
			    e->d_name) < (int)sizeof(path)) {
				bdev = dev;
				bport = port;
			}
		(void)closedir(d);
		if (path[0] != '\0')
			fd = open(path, O_WRONLY | O_CLOEXEC);
	}
	return (fd);
}

static uint64_t
now_ms(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/*
 * dom0 not reading the bus (doc/design-vm-frames.md: its bus paused while
 * a VM's EXPORT is out): a child writes VC_CON_BYTES of a pattern to the
 * port, more than the VMM's relay and dom0's socket hold, so its writes
 * wait while the host does not read; meanwhile this process wakes on its
 * timer every VC_TICK_MS and sets the cursor plane's buffer.  The
 * kernel sends that buffer to the device with a fence and waits for it
 * (virtio_gpu_cursor_plane_update), so the ioctl returns only once the
 * VMM's loop has answered; a DIRTYFB of the dumb primary is not fenced
 * and proves nothing.  It says how long the writes took, how many ticks
 * came and the longest gap between two, and the longest answer:
 *
 *	vgpu_client: console 1048576 bytes in W ms, T ticks, the longest
 *	gap G ms, the longest answer A ms
 *
 * No port (QEMU's microvm has none): said, and nothing else.
 */
static void
console(int card, uint32_t crtc)
{
	struct drm_mode_create_dumb	 cd;
	struct drm_mode_cursor		 cur;
	uint8_t				 buf[4096];
	struct timespec			 ts = { 0, VC_TICK_MS * 1000 * 1000 };
	uint64_t			 t0, t, last, gap = 0, ans = 0, ms;
	ssize_t				 n;
	size_t				 off, i;
	pid_t				 pid;
	int				 fd, p[2], ticks = 0, ws;

	if ((fd = open_port()) < 0) {
		printf("vgpu_client: no console port\n");
		return;
	}
	memset(&cd, 0, sizeof(cd));
	cd.width = cd.height = VC_CURSOR;
	cd.bpp = 32;
	if (xioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0)
		fail("CREATE_DUMB of the cursor");
	memset(&cur, 0, sizeof(cur));
	cur.flags = DRM_MODE_CURSOR_BO;
	cur.crtc_id = crtc;
	cur.width = cur.height = VC_CURSOR;
	cur.handle = cd.handle;
	if (pipe(p) != 0)
		fail("pipe");
	t0 = now_ms();
	if ((pid = fork()) == -1)
		fail("fork");
	if (pid == 0) {
		for (off = 0; off < VC_CON_BYTES; off += (size_t)n) {
			for (i = 0; i < sizeof(buf); i++)
				buf[i] = (uint8_t)((off + i) * 7 + 1);
			n = write(fd, buf, sizeof(buf) < VC_CON_BYTES - off ?
			    sizeof(buf) : VC_CON_BYTES - off);
			if (n <= 0)
				_exit(1);
		}
		ms = now_ms() - t0;
		_exit(write(p[1], &ms, sizeof(ms)) == sizeof(ms) ? 0 : 1);
	}
	(void)close(p[1]);
	last = t0;
	while (waitpid(pid, &ws, WNOHANG) == 0 &&
	    now_ms() - t0 < VC_CON_MS) {
		(void)nanosleep(&ts, NULL);
		t = now_ms();
		gap = t - last > gap ? t - last : gap;
		last = t;
		ticks++;
		/* A new framebuffer each time: the plane's update waits. */
		if (xioctl(card, DRM_IOCTL_MODE_CURSOR, &cur) != 0)
			fail("CURSOR");
		t = now_ms() - t;
		ans = t > ans ? t : ans;
	}
	if (now_ms() - t0 >= VC_CON_MS) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &ws, 0);
	}
	if (read(p[0], &ms, sizeof(ms)) != sizeof(ms))
		fail("the console's writes");
	(void)close(p[0]);
	(void)close(fd);
	printf("vgpu_client: console %d bytes in %llu ms, %d ticks, the "
	    "longest gap %llu ms, the longest answer %llu ms\n", VC_CON_BYTES,
	    (unsigned long long)ms, ticks, (unsigned long long)gap,
	    (unsigned long long)ans);
	fflush(stdout);
}

/* Does the device offer 3D (VIRGL)?  Only a 3D path does. */
static int
has_3d(int fd)
{
	struct drm_virtgpu_getparam	gp;
	uint64_t			v = 0;

	memset(&gp, 0, sizeof(gp));
	gp.param = VIRTGPU_PARAM_3D_FEATURES;
	gp.value = (uintptr_t)&v;
	return (xioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp) == 0 && v != 0);
}

/* This file's context, of capset id: 0, or -1 with errno. */
static int
ctx_init(int fd, uint64_t id)
{
	struct drm_virtgpu_context_set_param	p;
	struct drm_virtgpu_context_init		ci;

	memset(&p, 0, sizeof(p));
	p.param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
	p.value = id;
	memset(&ci, 0, sizeof(ci));
	ci.num_params = 1;
	ci.ctx_set_params = (uintptr_t)&p;
	return (xioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &ci));
}

/* A host blob of the shared page's size, only MAPPABLE: 0 or -1. */
static int
vc_blob(int fd, struct drm_virtgpu_resource_create_blob *cb)
{
	memset(cb, 0, sizeof(*cb));
	cb->blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	cb->blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	cb->size = VC_SHMEM;
	return (xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, cb));
}

/*
 * A blob mapped: DRM_IOCTL_VIRTGPU_MAP, then the mmap, whose first use
 * sends RESOURCE_MAP_BLOB and waits for the device's answer.  NULL when
 * the device refused the map.
 */
static uint32_t *
vc_map(int fd, const struct drm_virtgpu_resource_create_blob *cb,
    size_t size)
{
	struct drm_virtgpu_map	m;
	void			*p;

	memset(&m, 0, sizeof(m));
	m.handle = cb->bo_handle;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &m) != 0)
		fail("MAP of a blob");
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)m.offset);
	return (p == MAP_FAILED ? NULL : p);
}

static uint64_t
now_ns(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000 + (uint64_t)ts.tv_nsec);
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t	x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

/* VC_FENCES round trips of one fenced request each, timed and said. */
static void
fences(int fd)
{
	static uint64_t			t[VC_FENCES];
	struct drm_virtgpu_execbuffer	eb;
	struct vc_simple		r;
	struct pollfd			pfd;
	uint64_t			t0;
	int				i;

	for (i = 0; i < VC_FENCES; i++) {
		memset(&r, 0, sizeof(r));
		r.cmd = VC_CCMD_SIMPLE;
		r.len = sizeof(r);
		r.seqno = (uint32_t)(2 * VC_REQS + i) + 1;
		r.ioctl = DRM_IOCTL_I915_GEM_CONTEXT_CREATE;
		memset(&eb, 0, sizeof(eb));
		eb.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
		eb.size = sizeof(r);
		eb.command = (uintptr_t)&r;
		eb.fence_fd = -1;
		t0 = now_ns();
		if (xioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb) != 0)
			fail("EXECBUFFER of a timed request");
		pfd.fd = eb.fence_fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, VC_WAIT_MS) != 1)
			fail("a timed request's fence");
		t[i] = now_ns() - t0;
		(void)close(eb.fence_fd);
	}
	qsort(t, VC_FENCES, sizeof(t[0]), cmp_u64);
	printf("vgpu_client: nctx fence p50 %llu us p99 %llu us max %llu us "
	    "over %d\n", (unsigned long long)(t[VC_FENCES / 2] / 1000),
	    (unsigned long long)(t[VC_FENCES * 99 / 100] / 1000),
	    (unsigned long long)(t[VC_FENCES - 1] / 1000), VC_FENCES);
	fflush(stdout);
}

/*
 * Native context's shared page, a blob of the host's, and on it the
 * guest's requests: VC_REQS i915 contexts, then VC_REQS i915 VMs, on one
 * DRM file, in one SUBMIT_3D fenced on the device's timeline, the page
 * mapped before them (RESOURCE_MAP_BLOB).  vmm-gfx refuses those past 16
 * of each in all its files (virglrenderer.patch), the file's default
 * context among the 16 contexts, so 15 contexts are made here; each
 * request's response is read where the host wrote it: a page the fake
 * vmm-gfx made holds none.  The page's last word is written, the page
 * unmapped and closed, which unmaps and unrefs the blob: the fake says
 * the word it finds.  Last, a second blob the same size mapped: the
 * first's range free again, as the guest's kernel takes the lowest, it
 * lands at the same offset.
 * vmm-gfx, whose native context has one shared page, refuses that blob.
 */
static void
requests(int fd)
{
	static struct vc_simple			r[VC_REQS];
	static struct vc_vm			v[VC_REQS];
	static uint8_t				cmd[sizeof(r) + sizeof(v)];
	struct drm_virtgpu_resource_create_blob	cb;
	struct drm_virtgpu_execbuffer		eb;
	struct drm_gem_close			gc;
	struct pollfd				pfd;
	struct vc_rsp				rsp;
	uint32_t				*p, seqno, off;
	int					i, made[2], refused[2];

	if (vc_blob(fd, &cb) != 0)
		fail("RESOURCE_CREATE_BLOB of the shared page");
	/*
	 * Mapped first, as Mesa maps it: the host copies a response out no
	 * longer than the length the guest left in its place, so each
	 * place says VC_RSP, and the host's answer says less.
	 */
	p = vc_map(fd, &cb, VC_SHMEM);
	off = 0;
	if (p != NULL) {
		memcpy(&off, (uint8_t *)p + sizeof(seqno), sizeof(off));
		for (i = 0; i < 2 * VC_REQS && off <= VC_SHMEM -
		    2 * VC_REQS * VC_RSP; i++) {
			memset(&rsp, 0, sizeof(rsp));
			rsp.len = VC_RSP;
			memcpy((uint8_t *)p + off + (size_t)i * VC_RSP, &rsp,
			    sizeof(rsp));
		}
	}
	memset(r, 0, sizeof(r));
	memset(v, 0, sizeof(v));
	for (i = 0; i < VC_REQS; i++) {
		r[i].cmd = VC_CCMD_SIMPLE;
		r[i].len = sizeof(r[i]);
		r[i].seqno = (uint32_t)i + 1;
		r[i].rsp_off = (uint32_t)i * VC_RSP;
		r[i].ioctl = DRM_IOCTL_I915_GEM_CONTEXT_CREATE;
		v[i].cmd = VC_CCMD_SIMPLE;
		v[i].len = sizeof(v[i]);
		v[i].seqno = (uint32_t)(VC_REQS + i) + 1;
		v[i].rsp_off = (uint32_t)(VC_REQS + i) * VC_RSP;
		v[i].ioctl = DRM_IOCTL_I915_GEM_VM_CREATE;
	}
	memcpy(cmd, r, sizeof(r));
	memcpy(cmd + sizeof(r), v, sizeof(v));
	memset(&eb, 0, sizeof(eb));
	eb.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
	eb.size = sizeof(cmd);
	eb.command = (uintptr_t)cmd;
	eb.fence_fd = -1;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb) != 0)
		fail("EXECBUFFER of the requests");
	pfd.fd = eb.fence_fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, VC_WAIT_MS) != 1)
		fail("the requests' fence");
	printf("vgpu_client: nctx shared page made, %d requests fenced, "
	    "map %s\n", 2 * VC_REQS, p == NULL ? "refused" : "made");
	fflush(stdout);
	if (p == NULL)
		return;
	/* The page: its seqno; each response the host wrote. */
	memcpy(&seqno, p, sizeof(seqno));
	made[0] = made[1] = refused[0] = refused[1] = 0;
	for (i = 0; i < 2 * VC_REQS && off <= VC_SHMEM -
	    2 * VC_REQS * VC_RSP; i++) {
		memcpy(&rsp, (uint8_t *)p + off + (size_t)i * VC_RSP,
		    sizeof(rsp));
		if (rsp.len == 0 || rsp.len >= VC_RSP)
			continue;
		made[i >= VC_REQS] += rsp.ret == 0;
		refused[i >= VC_REQS] += rsp.ret == ENOSPC;
	}
	printf("vgpu_client: nctx responses seqno %u: contexts %d made %d "
	    "refused, VMs %d made %d refused\n", seqno, made[0], refused[0],
	    made[1], refused[1]);
	p[VC_SHMEM / sizeof(*p) - 1] = VC_PATTERN;
	(void)munmap(p, VC_SHMEM);
	memset(&gc, 0, sizeof(gc));
	gc.handle = cb.bo_handle;
	if (xioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) != 0)
		fail("GEM_CLOSE of the shared page");
	/* The first's range is free once the host has unref'd it. */
	(void)poll(NULL, 0, 200);
	if (vc_blob(fd, &cb) != 0)
		printf("vgpu_client: second map: blob refused\n");
	else
		printf("vgpu_client: second map %s\n",
		    vc_map(fd, &cb, VC_SHMEM) == NULL ? "refused" : "made");
	fences(fd);
}

/*
 * Venus's first commands (vn_cs.h): a reply stream and a ring on the
 * ring blob, as the driver's first; then the ring destroyed, and a reply
 * stream on a blob the context lacks, which vkr refuses: vmm-gfx counts
 * that one failed submit, which proves vkr took the ones before it.
 */
#define VC_RING		(64 * 1024)	/* the ring blob */

static struct vn_cs	vn;

/* What was encoded, one EXECBUFFER; its fence's descriptor, or -1. */
static int
vn_exec(int fd, int fenced)
{
	struct drm_virtgpu_execbuffer	eb;

	memset(&eb, 0, sizeof(eb));
	eb.flags = fenced ? VIRTGPU_EXECBUF_FENCE_FD_OUT : 0;
	eb.size = (uint32_t)vn.len;
	eb.command = (uintptr_t)vn.b;
	eb.fence_fd = -1;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb) != 0)
		fail("EXECBUFFER of Venus's commands");
	vn.len = 0;
	return (eb.fence_fd);
}

/*
 * VC_FENCES of Venus's commands one at a time, each a reply stream set
 * on the ring blob res and fenced, each EXECBUFFER to its fence timed:
 * the round trip through vkr, wherever vkr runs (doc/design-gfx-vm.md,
 * decision 46, Venus's baseline before the maps):
 *	vgpu_client: venus fence p50 A us p99 B us max C us over N
 */
static void
vfences(int fd, uint32_t res)
{
	static uint64_t	t[VC_FENCES];
	struct pollfd	pfd;
	uint64_t	t0;
	int		i;

	for (i = 0; i < VC_FENCES; i++) {
		vn_set_reply(&vn, res, VC_RING);
		t0 = now_ns();
		pfd.fd = vn_exec(fd, 1);
		pfd.events = POLLIN;
		if (poll(&pfd, 1, VC_WAIT_MS) != 1)
			fail("a timed Venus fence");
		t[i] = now_ns() - t0;
		(void)close(pfd.fd);
	}
	qsort(t, VC_FENCES, sizeof(t[0]), cmp_u64);
	printf("vgpu_client: venus fence p50 %llu us p99 %llu us max %llu us "
	    "over %d\n", (unsigned long long)(t[VC_FENCES / 2] / 1000),
	    (unsigned long long)(t[VC_FENCES * 99 / 100] / 1000),
	    (unsigned long long)(t[VC_FENCES - 1] / 1000), VC_FENCES);
	fflush(stdout);
}

/*
 * The ring through the guest's own mappings (doc/design-gfx-vm.md, PR
 * 3c-2), in a Venus context of its own (the first is fatal in vkr after
 * the command it refused): a ring blob and a reply stream, both mapped.
 * The guest writes Venus's commands into the ring's buffer through its
 * map -- the ring's reply stream set, then sought to a place of the
 * guest's choosing, and vkEnumerateInstanceVersion replied -- and moves
 * the tail, waking the ring's thread if it idles.  vkr, wherever it
 * runs, reads them from the same pages and answers through the other
 * map: the head at the tail, the reply at that place.  Then VC_RINGS
 * more replies one at a time, each at the next place, each tail to its
 * head timed: the ring's round trip, the guest's writes to vkr's reads
 * and back, with no exit (decision 52, against Venus in dom0):
 *	vgpu_client: venus ring through the map: reply at P, version V
 *	vgpu_client: venus ring p50 A ns p99 B ns max C ns over N
 */
#define VC_REPLY	(16 * 1024)	/* the reply stream's blob */
#define VC_PLACE	32		/* a reply's place, its 20 bytes */
#define VC_PLACES	(VC_REPLY / VC_PLACE)
#define VC_RINGS	2000		/* the ring measure's round trips */

static volatile uint32_t *
ring_word(uint32_t *p, size_t off)
{
	return ((volatile uint32_t *)((uint8_t *)p + off));
}

/* vn's bytes at the tail, wrapped in the buffer, the tail moved on. */
static uint32_t
ring_put(int fd, uint32_t *p, uint32_t tail)
{
	uint8_t	*buf = (uint8_t *)p + VN_RING_BUF;
	size_t	 i;

	for (i = 0; i < vn.len; i++)
		buf[(tail + i) & (VN_RING_BUF_SIZE - 1)] = vn.b[i];
	tail += (uint32_t)vn.len;
	vn.len = 0;
	/*
	 * seq_cst, as Mesa's vn_ring: the tail lands before the status is
	 * read, or a ring going idle meanwhile is never woken.
	 */
	__atomic_store_n(ring_word(p, 4), tail, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(ring_word(p, 8), __ATOMIC_SEQ_CST) &
	    VN_RING_IDLE) {
		vn_notify_ring(&vn, tail);
		(void)vn_exec(fd, 0);
	}
	return (tail);
}

/* The head at tail, within VC_WAIT_MS: 0, or -1. */
static int
ring_wait(uint32_t *p, uint32_t tail)
{
	uint64_t	t0 = now_ns();

	while (__atomic_load_n(ring_word(p, 0), __ATOMIC_ACQUIRE) != tail)
		if (now_ns() - t0 > (uint64_t)VC_WAIT_MS * 1000000)
			return (-1);
	return (0);
}

/*
 * One reply through the ring: the reply stream sought to place, where
 * vkEnumerateInstanceVersion's reply goes, the place cleared first; the
 * commands written at the tail through the map, the head waited for, and
 * the reply read at place through the stream's map.  Its version, or 0
 * when the reply is not there.
 */
static uint32_t
ring_reply(int fd, uint32_t *p, uint32_t *q, uint32_t place, uint32_t *tail)
{
	uint32_t	v[5];

	memset((uint8_t *)q + place, 0, sizeof(v));
	vn_seek_reply(&vn, place);
	vn_enum_version(&vn);
	*tail = ring_put(fd, p, *tail);
	if (ring_wait(p, *tail) != 0) {
		printf("vgpu_client: the ring's head 0x%x, its tail 0x%x, its "
		    "status 0x%x\n", *ring_word(p, 0), *tail, *ring_word(p, 8));
		fail("the ring's head at its tail");
	}
	memcpy(v, (uint8_t *)q + place, sizeof(v));
	/* The type, VK_SUCCESS, the pointer's u64 of 1, the version. */
	if (v[0] != VN_ENUM_VERSION || v[1] != 0 || v[2] != 1 || v[3] != 0)
		return (0);
	return (v[4]);
}

static void
ring_map(void)
{
	static uint64_t				 t[VC_RINGS];
	struct drm_virtgpu_resource_create_blob	 cb, rb;
	uint32_t				*p, *q, place, tail = 0, ver;
	int					 fd, i;

	fd = open_card();
	if (ctx_init(fd, VC_VENUS) != 0)
		fail("CONTEXT_INIT of the ring's Venus context");
	memset(&rb, 0, sizeof(rb));
	rb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	rb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	rb.size = VC_RING;
	cb = rb;
	cb.size = VC_REPLY;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &rb) != 0 ||
	    xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) != 0)
		fail("RESOURCE_CREATE_BLOB of the ring and the reply stream");
	if ((p = vc_map(fd, &rb, VC_RING)) == NULL ||
	    (q = vc_map(fd, &cb, VC_REPLY)) == NULL)
		fail("the ring's and the reply stream's maps");
	vn_create_ring(&vn, rb.res_handle, VC_RING);
	(void)vn_exec(fd, 0);
	/* The ring's own reply stream, set on the ring, then the place. */
	vn_set_reply(&vn, cb.res_handle, VC_REPLY);
	place = (uint32_t)(now_ns() % VC_PLACES) * VC_PLACE;
	if ((ver = ring_reply(fd, p, q, place, &tail)) < VN_API_1_1)
		fail("vkEnumerateInstanceVersion's reply at the place sought");
	printf("vgpu_client: venus ring through the map: reply at 0x%04x, "
	    "version 0x%x\n", place, ver);
	fflush(stdout);
	for (i = 0; i < VC_RINGS; i++) {
		place = (place + VC_PLACE) % (VC_PLACES * VC_PLACE);
		t[i] = now_ns();
		if (ring_reply(fd, p, q, place, &tail) != ver)
			fail("a timed reply through the ring");
		t[i] = now_ns() - t[i];
	}
	qsort(t, VC_RINGS, sizeof(t[0]), cmp_u64);
	printf("vgpu_client: venus ring p50 %llu ns p99 %llu ns max %llu ns "
	    "over %d\n", (unsigned long long)t[VC_RINGS / 2],
	    (unsigned long long)t[VC_RINGS * 99 / 100],
	    (unsigned long long)t[VC_RINGS - 1], VC_RINGS);
	fflush(stdout);
	vn_destroy_ring(&vn);
	(void)vn_exec(fd, 0);
}

/*
 * A frame buffer, as a guest's compositor makes one on Venus: a device,
 * VkDeviceMemory of the first host-visible type (vkr makes it a dma-buf
 * it can export), and a SHAREABLE host blob of it.  Then held for
 * VC_FRAME_HOLD_MS, so dom0, or a test as dom0, can EXPORT it on the
 * frame channel (doc/design-gfx-vm.md, "Frames to dom0"):
 *	vgpu_client: venus frame blob res R, memory type T
 */
#define VC_FRAME	(1024 * 1024)
#define VC_FRAME_HOLD_MS 3000
#define VC_HOST_VISIBLE	0x2		/* VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT */
static void
frame_blob(void)
{
	struct drm_virtgpu_resource_create_blob	 cb, fb;
	struct pollfd				 pfd;
	struct timespec				 ts;
	uint32_t				*q, n, flags, type;
	int					 fd;

	fd = open_card();
	if (ctx_init(fd, VC_VENUS) != 0)
		fail("CONTEXT_INIT of the frame's Venus context");
	memset(&cb, 0, sizeof(cb));
	cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	cb.size = VC_REPLY;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) != 0 ||
	    (q = vc_map(fd, &cb, VC_REPLY)) == NULL)
		fail("the frame's reply stream");
	vn_set_reply(&vn, cb.res_handle, VC_REPLY);
	vn_create_instance(&vn, 1);
	vn_enum_devices(&vn, 1, 2);
	vn_create_device(&vn, 2, 3);
	pfd.fd = vn_exec(fd, 1);
	pfd.events = POLLIN;
	if (poll(&pfd, 1, VC_WAIT_MS) != 1)
		fail("the frame's device");
	(void)close(pfd.fd);
	vn_set_reply(&vn, cb.res_handle, VC_REPLY);
	vn_memory_properties(&vn, 2);
	pfd.fd = vn_exec(fd, 1);
	if (poll(&pfd, 1, VC_WAIT_MS) != 1)
		fail("the memory properties");
	(void)close(pfd.fd);
	memcpy(&n, (uint8_t *)q + VN_MEMPROPS_COUNT, sizeof(n));
	for (type = 0; type < n && type < 32; type++) {
		memcpy(&flags, (uint8_t *)q + VN_MEMPROPS_TYPES + 8 * type,
		    sizeof(flags));
		if (flags & VC_HOST_VISIBLE)
			break;
	}
	if (type >= n || type >= 32)
		fail("no host-visible memory type");
	vn_alloc_memory(&vn, 3, VC_FRAME, type, 4);
	pfd.fd = vn_exec(fd, 1);
	if (poll(&pfd, 1, VC_WAIT_MS) != 1)
		fail("the frame's memory");
	(void)close(pfd.fd);
	memset(&fb, 0, sizeof(fb));
	fb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	fb.blob_flags = VIRTGPU_BLOB_FLAG_USE_SHAREABLE;
	fb.blob_id = 4;
	fb.size = VC_FRAME;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &fb) != 0)
		fail("RESOURCE_CREATE_BLOB of the frame");
	printf("vgpu_client: venus frame blob res %u, memory type %u\n",
	    fb.res_handle, type);
	fflush(stdout);
	ts.tv_sec = VC_FRAME_HOLD_MS / 1000;
	ts.tv_nsec = 0;
	(void)nanosleep(&ts, NULL);
}

/*
 * Venus: its ring blob (a blob of id 0, only MAPPABLE, which vkr makes a
 * memfd, or memory of its own device in the gfx VM), a reply stream and
 * a ring on it, the ring ended; the fences timed while vkr still takes
 * the context's commands; then a command vkr refuses, fenced, which
 * ends the context in vkr.  Then the blob mapped: RESOURCE_MAP_BLOB, the
 * ring vkr reads now in the guest's address space too; the ring through
 * the maps; and a frame buffer, a SHAREABLE blob of exportable memory,
 * held for an EXPORT (frame_blob).
 */
static void
venus(int fd)
{
	struct drm_virtgpu_resource_create_blob	cb;
	struct pollfd				pfd;
	uint32_t				*p;

	memset(&cb, 0, sizeof(cb));
	cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	cb.size = VC_RING;
	if (xioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) != 0)
		fail("RESOURCE_CREATE_BLOB of the ring");
	vn_set_reply(&vn, cb.res_handle, VC_RING);
	vn_create_ring(&vn, cb.res_handle, VC_RING);
	(void)vn_exec(fd, 0);
	vn_destroy_ring(&vn);
	(void)vn_exec(fd, 0);
	vfences(fd, cb.res_handle);
	vn_set_reply(&vn, cb.res_handle + 1000, VC_RING);
	pfd.fd = vn_exec(fd, 1);
	pfd.events = POLLIN;
	if (poll(&pfd, 1, VC_WAIT_MS) != 1)
		fail("the commands' fence");
	p = vc_map(fd, &cb, VC_RING);
	printf("vgpu_client: venus ring blob made, its commands fenced, map "
	    "%s\n", p == NULL ? "refused" : "made");
	fflush(stdout);
	if (p != NULL) {
		ring_map();
		frame_blob();
	}
}

/*
 * A 3D path: the capset the device does not list refused by the guest's
 * own kernel, the one it lists made a context, its CTX_CREATE sent to the
 * device before the ioctl returns, and its requests: native context's or
 * Venus's.
 */
static void
contexts(int fd)
{
	int	fd2;

	if (ctx_init(fd, VC_VENUS) == 0) {
		/* The device lists Venus: DRM, on a file of its own, not. */
		fd2 = open_card();
		if (ctx_init(fd2, VC_DRM) == 0) {
			errno = 0;
			fail("CONTEXT_INIT of DRM: made, not refused");
		}
		if (errno != EINVAL)
			fail("CONTEXT_INIT of DRM: not EINVAL");
		printf("vgpu_client: 3d capset %d EINVAL, capset %d context "
		    "made\n", VC_DRM, VC_VENUS);
		fflush(stdout);
		venus(fd);
	} else {
		if (errno != EINVAL)
			fail("CONTEXT_INIT of Venus: not EINVAL");
		if (ctx_init(fd, VC_DRM) != 0)
			fail("CONTEXT_INIT of DRM");
		printf("vgpu_client: 3d capset %d EINVAL, capset %d context "
		    "made\n", VC_VENUS, VC_DRM);
		fflush(stdout);
		requests(fd);
	}
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int
main(void)
{
	struct drm_mode_modeinfo	mode;
	struct vc_buf			b;
	uint32_t			conns[VC_MAX], crtc, conn, n;
	int				fd;

	setup_dev();
	fd = open_card();
	if (has_3d(fd))
		contexts(fd);
	n = get_resources(fd, &crtc, conns);
	conn = find_connector(fd, conns, n, &mode);
	make_buffer(fd, &b);
	fill(&b, VC_MODESET);
	set_mode(fd, crtc, &conn, &mode, &b);
	fill(&b, VC_COLOR);
	flush(fd, &b);

	printf("vgpu_client: %dx%d 0x%08x crtc %u connector %u flushed\n",
	    VC_W, VC_H, VC_COLOR, crtc, conn);
	fflush(stdout);
	console(fd, crtc);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}
