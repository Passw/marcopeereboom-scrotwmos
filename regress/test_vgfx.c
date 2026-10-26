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
 * test_vgfx -- vmm-gfx's server (bin/vmm-gfx/gfx.c) on a fake
 * virglrenderer (regress/vgfx_virgl.c, every call recorded), and its
 * seccomp list (bin/vmm-gfx/seccomp_gfx.c) on this kernel
 * (doc/design-vmm-gfx.md, the Tests table's row 2).
 *
 * Each case runs the server in a child of its own, as vmm-gfx runs, its
 * list installed at HELLO; this process is the VMM on the other end of
 * the pair, which it makes as the monitor will: the server's end takes no
 * descriptor, this one does.  The fake's record is shared memory, read
 * here once a device FENCE has come back: every message before it is
 * done (the server runs each to its end, in order).
 *
 * Built with -DSWM_GFX_CENSUS under check-tsan, as the list's census
 * build is: there the list logs instead of killing (the sanitizer's own
 * calls are not on it), and the cases that need the kill say so and
 * skip.
 */

#include "bin/vmm-gfx/gfx.h"
#include "lib/libsession/seccomp.h"
#include "regress/vgfx_virgl.h"
#include "vmm/vgpu_frame.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/i915_drm.h>
#include <linux/magic.h>
#include <linux/seccomp.h>
#include <linux/udmabuf.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <virglrenderer.h>
#include <vulkan/vulkan_core.h>

#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS	83
#endif
#ifndef SECCOMP_RET_ERRNO
#define SECCOMP_RET_ERRNO	0x00050000U
#endif

/* An ioctl request as musl hands it to the kernel (seccomp_gfx.c). */
#define GFX_IOC(r)	((uint64_t)(int64_t)(int32_t)(uint32_t)(r))

#define H0		256	/* the VMM's first handles, slot 0 up */
#define H1		257
#define H2		258
#define STORM_CTX	4
#define STORM_FENCES	2000
#define STORM_SENT	1000000

/* The census build says so in a line of its own, before the list. */
#ifdef SWM_GFX_CENSUS
#define CENSUS_LINES	1
#else
#define CENSUS_LINES	0
#endif

static int	tests_run, tests_passed;

#define CHECK(cond, name) do {						\
	tests_run++;							\
	if (cond) {							\
		tests_passed++;						\
		printf("  ok: %s\n", (name));				\
	} else {							\
		printf("  FAIL: %s\n", (name));				\
	}								\
} while (0)

static struct vfake	*vf;		/* shared with the server's child */
static int		 vmm = -1;	/* the VMM's end */
static int		 logfd = -1;	/* the server's stderr */
static pid_t		 srv;
static uint64_t		 seq;
static uint32_t		 gpath = VGPU_CAPSET_DRM;	/* -G, as a capset */
static int		 frames;	/* start gives the server -F too */
static int		 chan = -1;	/* the compositor's end of it */
static uint64_t		 fseq;
static int		 imports;	/* start gives the server -I too */
static int		 ichan = -1;	/* swm-wl's end of it */
static uint64_t		 iseq;

/* The fake as each case starts it. */
static void
fake_reset(void)
{
	memset(vf, 0, sizeof(*vf));
	vf->export_fd = -1;
	vf->map_info = VIRGL_RENDERER_MAP_CACHE_CACHED;
}

/*
 * The server in a child, on a pair made as the monitor makes it, and
 * with frames set a frame channel made the same way; pre, if any, runs
 * in the child first.  0 or -1.
 */
static int
start(void (*pre)(void), int sndbuf)
{
	int	sv[2], fv[2] = { -1, -1 }, iv[2] = { -1, -1 }, off = 0, rv;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    setsockopt(sv[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)) != 0)
		return (-1);
	if (frames && (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    fv) != 0 || setsockopt(fv[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)) != 0))
		return (-1);
	/* The import channel: the server's end takes descriptors. */
	if (imports && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    iv) != 0)
		return (-1);
	if (sndbuf != 0)
		(void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &sndbuf,
		    sizeof(sndbuf));
	if ((logfd = memfd_create("vgfx.log", MFD_CLOEXEC)) == -1)
		return (-1);
	fflush(stdout);
	if ((srv = fork()) == -1)
		return (-1);
	if (srv == 0) {
		(void)close(sv[0]);
		if (fv[0] != -1)
			(void)close(fv[0]);
		if (iv[0] != -1)
			(void)close(iv[0]);
		gfx_set_screen(iv[1]);
		vfake = vf;
		if (dup2(logfd, STDERR_FILENO) == -1)
			_exit(126);
		if (pre != NULL)
			pre();
		rv = gfx_serve(sv[1], fv[1], gpath, "t");
		_exit(rv);
	}
	(void)close(sv[1]);
	if (fv[1] != -1)
		(void)close(fv[1]);
	if (iv[1] != -1)
		(void)close(iv[1]);
	vmm = sv[0];
	chan = fv[0];
	ichan = iv[0];
	seq = fseq = iseq = 0;
	return (0);
}

/* The VMM hangs up; the server's exit status, -1 if it would not end. */
static int
stop(void)
{
	struct timespec	ts = { 0, 10 * 1000 * 1000 };
	int		ws, i;

	if (vmm != -1)
		(void)close(vmm);
	vmm = -1;
	if (chan != -1)
		(void)close(chan);
	chan = -1;
	if (ichan != -1)
		(void)close(ichan);
	ichan = -1;
	for (i = 0; i < 500; i++) {
		if (waitpid(srv, &ws, WNOHANG) == srv)
			return (ws);
		(void)nanosleep(&ts, NULL);
	}
	(void)kill(srv, SIGKILL);
	(void)waitpid(srv, &ws, 0);
	return (-1);
}

static const char *
log_text(void)
{
	static char	b[16384];
	ssize_t		n;

	n = pread(logfd, b, sizeof(b) - 1, 0);
	b[n > 0 ? n : 0] = '\0';
	return (b);
}

static int
log_lines(void)
{
	const char	*p;
	int		 n = 0;

	for (p = log_text(); *p != '\0'; p++)
		n += *p == '\n';
	return (n);
}

static int
send_msg(uint32_t type, void *m, size_t len)
{
	struct vgw_hdr	*h = m;

	h->type = type;
	h->len = (uint32_t)len;
	h->seq = ++seq;
	return (write(vmm, m, len) == (ssize_t)len ? 0 : -1);
}

/*
 * One message on sock within ms: its length, 0 at a hang-up, -1 none;
 * the one descriptor beside it in *fd, -1 none, -2 more than one.
 */
static ssize_t
recv_on(int sock, void *buf, size_t size, int ms, int *fd)
{
	struct pollfd	 pfd;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	ssize_t		 n;

	*fd = -1;
	pfd.fd = sock;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, ms) <= 0)
		return (-1);
	iov.iov_base = buf;
	iov.iov_len = size;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	if ((n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC)) < 0)
		return (0);
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp))
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS) {
			if (cp->cmsg_len != CMSG_LEN(sizeof(int)))
				*fd = -2;
			else
				memcpy(fd, CMSG_DATA(cp), sizeof(int));
		}
	return (n);
}

/* The same on the VMM's end. */
static ssize_t
recv_msg(void *buf, size_t size, int ms, int *fd)
{
	return (recv_on(vmm, buf, size, ms, fd));
}

/* The next message is of type, whole, with no descriptor: its length. */
static ssize_t
expect(uint32_t type, void *buf, size_t size)
{
	struct vgw_hdr	h;
	ssize_t		n;
	int		fd;

	if ((n = recv_msg(buf, size, 2000, &fd)) < (ssize_t)sizeof(h))
		return (-1);
	if (fd != -1) {
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	memcpy(&h, buf, sizeof(h));
	return (h.type == type && vgw_check(buf, (size_t)n) == type ? n : -1);
}

/* The REPLY to the last request: its code, 0 none. */
static uint32_t
reply(void)
{
	struct vgw_reply	r;

	if (expect(VGW_REPLY, &r, sizeof(r)) != sizeof(r) || r.hdr.seq != seq)
		return (0);
	return (r.code);
}

static uint32_t
seccomp_mode(void)
{
	char		 path[64], line[128];
	FILE		*f;
	unsigned int	 m = 0;

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)srv);
	if ((f = fopen(path, "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "Seccomp: %u", &m) == 1)
			break;
	(void)fclose(f);
	return (m);
}

/* HELLO and its CAPSET; the list's mode at the moment it came in *mode. */
static int
hello(uint32_t capset, uint32_t *mode)
{
	struct {
		struct vgw_capset	c;
		uint8_t			b[VGW_CAPSET_MAX];
	} cap;
	struct vgw_hello	h;
	ssize_t			n;
	int			fd;

	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = capset;
	if (send_msg(VGW_HELLO, &h, sizeof(h)) != 0)
		return (0);
	n = recv_msg(&cap, sizeof(cap), 5000, &fd);
	if (mode != NULL)
		*mode = seccomp_mode();
	return (n > 0 && fd == -1 && vgw_check((uint8_t *)&cap, (size_t)n) ==
	    VGW_CAPSET && cap.c.id == capset && cap.c.size == 160 &&
	    (capset == VGPU_CAPSET_DRM ? ((uint32_t *)cap.b)[4] == 3 :
	    ((uint32_t *)cap.b)[0] == 1));
}

static uint32_t
ctx_create(uint32_t handle, uint32_t capset, const char *name)
{
	struct vgw_ctx_create	m;

	memset(&m, 0, sizeof(m));
	m.ctx = handle;
	m.capset = capset;
	m.nlen = (uint32_t)strlen(name);
	memcpy(m.name, name, m.nlen);
	(void)send_msg(VGW_CTX_CREATE, &m, sizeof(m));
	return (reply());
}

static void
ctx_destroy(uint32_t handle)
{
	struct vgw_ctx_destroy	m;

	memset(&m, 0, sizeof(m));
	m.ctx = handle;
	(void)send_msg(VGW_CTX_DESTROY, &m, sizeof(m));
}

static uint32_t
blob_create(uint32_t handle, uint32_t res, uint64_t id, uint64_t size,
    uint32_t flags)
{
	struct vgw_blob_create	m;

	memset(&m, 0, sizeof(m));
	m.ctx = handle;
	m.res = res;
	m.blob_id = id;
	m.size = size;
	m.flags = flags;
	(void)send_msg(VGW_BLOB_CREATE, &m, sizeof(m));
	return (reply());
}

static void
ctx_res(uint32_t handle, uint32_t res, uint32_t attach)
{
	struct vgw_ctx_res	m;

	memset(&m, 0, sizeof(m));
	m.ctx = handle;
	m.res = res;
	m.attach = attach;
	(void)send_msg(VGW_CTX_RES, &m, sizeof(m));
}

static void
res_unref(uint32_t res)
{
	struct vgw_res_unref	m;

	memset(&m, 0, sizeof(m));
	m.res = res;
	(void)send_msg(VGW_RES_UNREF, &m, sizeof(m));
}

/* One piece of a SUBMIT. */
static void
piece(uint32_t handle, uint32_t total, uint32_t off, const void *b,
    uint32_t size)
{
	struct {
		struct vgw_submit	s;
		uint8_t			b[VGW_PIECE_MAX];
	} m;

	memset(&m.s, 0, sizeof(m.s));
	m.s.ctx = handle;
	m.s.total = total;
	m.s.off = off;
	m.s.size = size;
	memcpy(m.b, b, size);
	(void)send_msg(VGW_SUBMIT, &m, sizeof(m.s) + size);
}

static void
fence(uint32_t handle, uint32_t ring, uint64_t id)
{
	struct vgw_fence	m;

	memset(&m, 0, sizeof(m));
	m.ctx = handle;
	m.ring = ring;
	m.fence = id;
	(void)send_msg(VGW_FENCE, &m, sizeof(m));
}

/* A FENCE_SIGNALED of (ctx, ring, id) is the next message. */
static int
signaled(uint32_t handle, uint32_t ring, uint64_t id)
{
	struct vgw_fence	f;

	return (expect(VGW_FENCE_SIGNALED, &f, sizeof(f)) == sizeof(f) &&
	    f.ctx == handle && f.ring == ring && f.fence == id);
}

/* The device's fence, sent and back: every message before it is done. */
static int
sync_point(void)
{
	static uint64_t	id;

	fence(0, VGW_RING_DEVICE, ++id);
	return (signaled(0, VGW_RING_DEVICE, id));
}

static uint64_t
fnv(const uint8_t *p, size_t n)
{
	uint64_t	h = 0xcbf29ce484222325ULL;

	while (n-- > 0)
		h = (h ^ *p++) * 0x100000001b3ULL;
	return (h);
}

/* The fake's record holds call what with a, b at index i. */
static int
call_is(uint32_t i, uint32_t what, uint32_t a, uint32_t b)
{
	return (i < vf->ncalls && vf->call[i].what == what &&
	    vf->call[i].a == a && vf->call[i].b == b);
}

/* How many of the calls since from are what. */
static uint32_t
calls_of(uint32_t from, uint32_t what)
{
	uint32_t	i, n = 0;

	for (i = from; i < vf->ncalls; i++)
		n += vf->call[i].what == what;
	return (n);
}

static int
ended(int ws, int code)
{
	return (ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == code);
}

/* Every message to its call, in order. */
static void
test_order(void)
{
	uint8_t		cmd[16] = "0123456789abcde";
	uint32_t	mode = 0, i;

	printf("--- every message to its call, in order ---\n");
	fake_reset();
	if (start(NULL, 0) != 0) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	CHECK(hello(VGPU_CAPSET_DRM, &mode),
	    "HELLO: CAPSET of native context, i915's");
	CHECK(mode == 2,
	    "the list is in when CAPSET comes (no CAPSET leaves without it)");
	CHECK(call_is(0, VF_INIT, VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_DRM |
	    VIRGL_RENDERER_ASYNC_FENCE_CB, 3) &&
	    call_is(1, VF_CAPSET, VGPU_CAPSET_DRM, 0) &&
	    call_is(2, VF_FILL, VGPU_CAPSET_DRM, 0),
	    "HELLO: init with NO_VIRGL, DRM, ASYNC_FENCE_CB, then the capset");
	CHECK(ctx_create(H0, VGPU_CAPSET_DRM, "abc") == VGPU_RESP_OK_NODATA,
	    "CTX_CREATE: OK");
	CHECK(blob_create(H0, 7, 9, 8192, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA, "BLOB_CREATE: OK");
	ctx_res(H0, 7, 1);
	piece(H0, sizeof(cmd), 0, cmd, sizeof(cmd));
	fence(H0, 3, 5);
	CHECK(signaled(H0, 3, 5), "FENCE on ring 3: signaled");
	ctx_res(H0, 7, 0);
	res_unref(7);
	ctx_destroy(H0);
	CHECK(sync_point(), "the device's FENCE: signaled after them");
	i = 3;
	CHECK(call_is(i, VF_CTX_CREATE, H0, VGPU_CAPSET_DRM) &&
	    vf->call[i].c == 3 && memcmp(&vf->call[i].d, "abc", 3) == 0,
	    "CTX_CREATE: the handle as virglrenderer's id, the capset, name");
	i++;
	CHECK(call_is(i, VF_BLOB, 7, H0) && vf->call[i].c ==
	    (VIRGL_RENDERER_BLOB_MEM_HOST3D | VGPU_BLOB_FLAG_MAPPABLE << 16) &&
	    vf->call[i].d == 9 && vf->call[i].e == 8192,
	    "BLOB_CREATE: HOST3D, its flags, id and size, no entries");
	i++;
	CHECK(call_is(i, VF_ATTACH, H0, 7), "CTX_RES attach");
	i++;
	CHECK(call_is(i, VF_SUBMIT, H0, sizeof(cmd) / 4) &&
	    vf->call[i].c == 0 && vf->call[i].sum == fnv(cmd, sizeof(cmd)),
	    "SUBMIT: its words, whole, 8-byte aligned");
	i++;
	CHECK(call_is(i, VF_FENCE, H0, VIRGL_RENDERER_FENCE_FLAG_MERGEABLE) &&
	    vf->call[i].c == 3 && vf->call[i].d == 5,
	    "FENCE: MERGEABLE, its ring and id");
	i++;
	CHECK(call_is(i, VF_DETACH, H0, 7) && call_is(i + 1, VF_UNREF, 7, 0) &&
	    call_is(i + 2, VF_CTX_DESTROY, H0, 0) && vf->ncalls == i + 3,
	    "CTX_RES detach, RES_UNREF, CTX_DESTROY; nothing else");
	CHECK(calls_of(0, VF_VK_INSTANCE) == 0 && calls_of(0, VKR_INIT) == 0 &&
	    calls_of(0, VKR_CTX_CREATE) == 0,
	    "native context never starts vkr nor makes an anv instance");
	CHECK(ended(stop(), 0) && strstr(log_text(),
	    "ended: the VMM hung up") != NULL,
	    "the VMM hangs up: it ends 0, and says so");
	(void)close(logfd);
}

/* What ends the server: a message never named, out of turn or not whole. */
static void
test_never(void)
{
	struct vgw_fence	f;
	uint8_t			junk[40];

	printf("--- what ends the server ---\n");
	fake_reset();
	if (start(NULL, 0) == 0 && hello(VGPU_CAPSET_DRM, NULL)) {
		ctx_res(999, 1, 1);
		CHECK(ended(stop(), 1) && log_lines() == 2 + CENSUS_LINES &&
		    strstr(log_text(), "never named") != NULL,
		    "an id never named: it ends 1, with one line");
		(void)close(logfd);
	}
	fake_reset();
	if (start(NULL, 0) == 0) {
		memset(&f, 0, sizeof(f));
		f.ring = VGW_RING_DEVICE;
		(void)send_msg(VGW_FENCE, &f, sizeof(f));
		CHECK(ended(stop(), 1) && strstr(log_text(), "before HELLO") !=
		    NULL, "a message before HELLO: it ends 1");
		(void)close(logfd);
	}
	fake_reset();
	if (start(NULL, 0) == 0 && hello(VGPU_CAPSET_DRM, NULL)) {
		memset(junk, 0, sizeof(junk));
		(void)send_msg(VGW_FENCE, junk, sizeof(junk));
		CHECK(ended(stop(), 1) && strstr(log_text(), "not its type") !=
		    NULL, "a message not its type's length: it ends 1");
		(void)close(logfd);
	}
	fake_reset();
	if (start(NULL, 0) == 0 && hello(VGPU_CAPSET_DRM, NULL)) {
		memset(&f, 0, sizeof(f));
		(void)send_msg(VGW_FENCE_SIGNALED, &f, sizeof(f));
		CHECK(ended(stop(), 1),
		    "a message the VMM does not send: it ends 1");
		(void)close(logfd);
	}
}

/* Tombstones: a refused context, a refused blob. */
static void
test_tombstones(void)
{
	uint8_t		cmd[8] = "abcdefg";
	uint32_t	n;

	printf("--- a refused context or blob: a tombstone ---\n");
	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	CHECK(ctx_create(H2, VGPU_CAPSET_DRM, "live") == VGPU_RESP_OK_NODATA &&
	    blob_create(H2, 5, 1, 4096, 0) == VGPU_RESP_OK_NODATA,
	    "a live context and blob");
	vf->ctx_err = EINVAL;
	CHECK(ctx_create(H1, VGPU_CAPSET_DRM, "no") == VGPU_RESP_ERR_UNSPEC,
	    "CTX_CREATE refused by virglrenderer: ERR_UNSPEC");
	n = vf->ncalls;
	ctx_res(H1, 5, 1);
	piece(H1, sizeof(cmd), 0, cmd, sizeof(cmd));
	fence(H1, 0, 1);
	CHECK(signaled(H1, 0, 1), "a FENCE on it: signaled at once");
	CHECK(blob_create(H1, 6, 2, 4096, 0) == VGPU_RESP_ERR_UNSPEC,
	    "a BLOB_CREATE in it: refused, ERR_UNSPEC");
	ctx_destroy(H1);
	CHECK(sync_point() && vf->ncalls == n,
	    "a CTX_RES, SUBMIT, FENCE, BLOB_CREATE and CTX_DESTROY on it: "
	    "dropped, no call");
	vf->ctx_err = ENOMEM;
	CHECK(ctx_create(H1 + 256, VGPU_CAPSET_DRM, "x") ==
	    VGPU_RESP_ERR_OUT_OF_MEMORY,
	    "its slot made again, refused ENOMEM: ERR_OUT_OF_MEMORY");
	CHECK(ctx_create(H1 + 512, VGPU_CAPSET_DRM, "x") ==
	    VGPU_RESP_OK_NODATA, "and again: OK, the tombstone gone");
	CHECK(ctx_create(H0, VGPU_CAPSET_VENUS, "venus") ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    calls_of(n, VF_CTX_CREATE) == 2,
	    "CTX_CREATE of another capset: refused, no call");

	vf->blob_err = -EINVAL;
	CHECK(blob_create(H2, 8, 3, 4096, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_ERR_UNSPEC, "BLOB_CREATE refused by virglrenderer");
	n = vf->ncalls;
	ctx_res(H2, 8, 1);
	CHECK(sync_point() && vf->ncalls == n,
	    "then an attach to it: dropped, no call");
	CHECK(blob_create(H2, 9, 4, VGW_BLOB_MAX + 4096, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && blob_create(H2, 10, 5, 100, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    blob_create(H2, 11, 5, 4096, 4) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vf->ncalls == n,
	    "a blob past VGW_BLOB_MAX, not whole pages, or of other flags: "
	    "refused here");
	res_unref(8);
	CHECK(sync_point() && vf->ncalls == n,
	    "RES_UNREF of a refused blob: no call");
	CHECK(blob_create(H2, 8, 3, 4096, 0) == VGPU_RESP_OK_NODATA,
	    "its id made again: OK");
	CHECK(blob_create(H2, 8, 3, 4096, 0) == 0 && ended(stop(), 1),
	    "a BLOB_CREATE of a live blob's id: a broken VMM, it ends");
	(void)close(logfd);
}

/* SUBMIT's pieces. */
static void
test_submit(void)
{
	static uint8_t	big[VGW_SUBMIT_MAX];
	uint32_t	i, n;

	printf("--- SUBMIT's pieces ---\n");
	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "s") != VGPU_RESP_OK_NODATA) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	for (i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 7 + (i >> 9));
	n = vf->ncalls;
	for (i = 0; i < 32; i++)
		piece(H0, sizeof(big), i * VGW_PIECE_MAX, big + i *
		    VGW_PIECE_MAX, VGW_PIECE_MAX);
	CHECK(sync_point() && call_is(n, VF_SUBMIT, H0, sizeof(big) / 4) &&
	    vf->call[n].sum == fnv(big, sizeof(big)) && vf->call[n].c == 0,
	    "1 MiB in 32 pieces: put together whole, one call");
	n = vf->ncalls;
	piece(H0, 3 * 64, 0, big, 64);
	piece(H0, 3 * 64, 128, big, 64);
	piece(H0, 3 * 64, 64, big, 64);
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 0,
	    "pieces out of order: dropped");
	piece(H0, 64, 0, big, 32);
	piece(H0, 64, 32, big, 40);
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 0,
	    "a piece past its total: dropped");
	piece(H0, 6, 0, big, 6);
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 0,
	    "a total not whole words: dropped");
	piece(H0, 8, 0, big, 8);
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 1,
	    "then a SUBMIT whole: served");
	vf->submit_err = 22;
	piece(H0, 8, 0, big, 8);
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 2,
	    "one virglrenderer refuses: the server goes on");
	CHECK(ended(stop(), 0) && strstr(log_text(), "3 submits dropped, "
	    "1 submits failed") != NULL, "each drop counted, said at the end");
	(void)close(logfd);
}

/* The device's fence after every earlier message, and fence failures. */
static void
test_device_fence(void)
{
	uint8_t		cmd[4] = "abc";
	uint32_t	n;

	printf("--- the device's FENCE, and a fence not made ---\n");
	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	n = vf->ncalls;
	{
		struct vgw_ctx_create	c;
		struct vgw_blob_create	b;
		struct vgw_reply	r1, r2;

		memset(&c, 0, sizeof(c));
		c.ctx = H0;
		c.capset = VGPU_CAPSET_DRM;
		(void)send_msg(VGW_CTX_CREATE, &c, sizeof(c));
		memset(&b, 0, sizeof(b));
		b.ctx = H0;
		b.res = 3;
		b.size = 4096;
		(void)send_msg(VGW_BLOB_CREATE, &b, sizeof(b));
		piece(H0, sizeof(cmd), 0, cmd, sizeof(cmd));
		fence(0, VGW_RING_DEVICE, 77);
		CHECK(expect(VGW_REPLY, &r1, sizeof(r1)) == sizeof(r1) &&
		    expect(VGW_REPLY, &r2, sizeof(r2)) == sizeof(r2) &&
		    signaled(0, VGW_RING_DEVICE, 77) &&
		    calls_of(n, VF_CTX_CREATE) == 1 &&
		    calls_of(n, VF_BLOB) == 1 &&
		    calls_of(n, VF_SUBMIT) == 1,
		    "REPLY, REPLY, then the device's FENCE_SIGNALED: each "
		    "earlier message done");
	}
	vf->fence_err = -EINVAL;
	fence(H0, 63, 4);
	CHECK(signaled(H0, 63, 4),
	    "a fence virglrenderer would not make: signaled at once");
	vf->fence_err = 0;
	fence(H0, 63, 5);
	CHECK(signaled(H0, 63, 5), "and the next made and signaled");
	fence(H0, 64, 1);
	CHECK(ended(stop(), 1), "a FENCE past the 64 rings: it ends");
	(void)close(logfd);
}

/* A context's end: every FENCE still waiting on it signaled, once. */
static void
test_ctx_end(void)
{
	uint32_t	n;

	printf("--- a context's end signals its fences ---\n");
	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "e") != VGPU_RESP_OK_NODATA) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	/* Fences made, none signaled by virglrenderer (no storm thread). */
	vf->storm = 1;
	fence(H0, 2, 6);
	fence(H0, 2, 7);
	fence(H0, 5, 3);
	CHECK(sync_point(), "three FENCEs on two rings: none signaled yet");
	n = vf->ncalls;
	ctx_destroy(H0);
	CHECK(signaled(H0, 2, 7) && signaled(H0, 5, 3) && sync_point() &&
	    calls_of(n, VF_CTX_DESTROY) == 1,
	    "CTX_DESTROY: each ring's last FENCE signaled, then nothing more");
	n = vf->ncalls;
	ctx_destroy(H0);
	CHECK(sync_point() && vf->ncalls == n,
	    "a second CTX_DESTROY of it: nothing sent, no call");
	fence(H0, 2, 8);
	CHECK(signaled(H0, 2, 8), "a FENCE on it after: signaled at once");
	CHECK(ended(stop(), 0), "the server ends clean");
	(void)close(logfd);
}

/*
 * The blob bounds: the tombstones of 65536 refusals, then one more,
 * which purges each made more than VGW_HOLD_MAX creates before it; and
 * 65536 live blobs, past which a BLOB_CREATE is refused for memory.
 */
static void
test_bounds(void)
{
	uint32_t	id, bad = 0, n;

	printf("--- the tombstones' bound, the live blobs' ---\n");
	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "b") != VGPU_RESP_OK_NODATA) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	n = vf->ncalls;
	/* Not whole pages: refused here, each a tombstone. */
	for (id = 1; id <= VGW_BLOBS_MAX; id++)
		if (blob_create(H0, id, id, 100, 0) !=
		    VGPU_RESP_ERR_INVALID_PARAMETER)
			bad++;
	CHECK(bad == 0 && vf->ncalls == n,
	    "65536 BLOB_CREATEs refused: the tombstones' table full");
	CHECK(blob_create(H0, id, id, 100, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && sync_point(),
	    "one more refused: the server goes on");
	/*
	 * Id k was made at create k + 1 (the context's the first), and the
	 * last at 65538: the purge kept each of age VGW_HOLD_MAX or less.
	 */
	ctx_res(H0, VGW_BLOBS_MAX + 1 - VGW_HOLD_MAX, 1);
	ctx_res(H0, VGW_BLOBS_MAX, 1);
	ctx_res(H0, id, 1);
	CHECK(sync_point() && vf->ncalls == n,
	    "a CTX_RES of a tombstone VGW_HOLD_MAX creates old: dropped");
	ctx_res(H0, VGW_BLOBS_MAX - VGW_HOLD_MAX, 1);
	CHECK(ended(stop(), 1) && strstr(log_text(), "never named") != NULL,
	    "a CTX_RES of one older, purged: never named, it ends 1");
	(void)close(logfd);

	fake_reset();
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "b") != VGPU_RESP_OK_NODATA) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	for (id = 1, bad = 0; id <= VGW_BLOBS_MAX; id++)
		if (blob_create(H0, id, id, 4096, 0) != VGPU_RESP_OK_NODATA)
			bad++;
	CHECK(bad == 0, "65536 live blobs");
	n = vf->ncalls;
	CHECK(blob_create(H0, id, id, 4096, 0) ==
	    VGPU_RESP_ERR_OUT_OF_MEMORY && vf->ncalls == n,
	    "the next BLOB_CREATE: ERR_OUT_OF_MEMORY, no call");
	res_unref(1);
	CHECK(blob_create(H0, id + 1, id + 1, 4096, 0) == VGPU_RESP_OK_NODATA,
	    "one unreferenced: the next made");
	CHECK(ended(stop(), 0), "the server ends clean");
	(void)close(logfd);
}

/*
 * Fences from many threads while the main thread is blocked on a full
 * socket: no callback waits on the socket, and each timeline's latest
 * fence comes, each fence once.
 */
static void
test_storm(void)
{
	static uint64_t		last[STORM_CTX][64];
	struct timespec		ts = { 0, 10 * 1000 * 1000 };
	struct vgw_fence	f;
	uint32_t		c, r, i, bad = 0, msgs = 0, left;
	int			fd, ws;

	printf("--- fences from many threads, the socket full ---\n");
	fake_reset();
	vf->storm = 1;
	vf->storm_fences = STORM_FENCES;
	for (c = 0; c < STORM_CTX; c++)
		for (r = 0; r < 64; r++) {
			vf->storm_ctx[vf->storm_n] = H0 + c;
			vf->storm_ring[vf->storm_n++] = r;
		}
	/* The server's send buffer at its least: it blocks at once. */
	if (start(NULL, 1) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	for (c = 0; c < STORM_CTX; c++)
		if (ctx_create(H0 + c, VGPU_CAPSET_DRM, "st") !=
		    VGPU_RESP_OK_NODATA)
			bad++;
	for (c = 0; c < STORM_CTX; c++)
		for (r = 0; r < 64; r++)
			fence(H0 + c, r, STORM_SENT);
	CHECK(bad == 0 && sync_point(), "256 timelines, a fence on each");
	piece(H0, 4, 0, "STRM", 4);
	for (i = 0; i < 3000 && __atomic_load_n(&vf->storm_done,
	    __ATOMIC_ACQUIRE) < VFAKE_STORM; i++)
		(void)nanosleep(&ts, NULL);
	CHECK(vf->storm_done == VFAKE_STORM && vf->storm_calls ==
	    (uint64_t)STORM_FENCES * vf->storm_n,
	    "8 threads made every callback, the socket unread");
	printf("  (%llu callbacks, the longest %llu us)\n",
	    (unsigned long long)vf->storm_calls,
	    (unsigned long long)vf->storm_max_ns / 1000);
	CHECK(vf->storm_max_ns < 100ULL * 1000 * 1000,
	    "no callback waited on the socket (each under 100 ms)");
	memset(last, 0, sizeof(last));
	for (left = vf->storm_n; left > 0; ) {
		if (recv_msg(&f, sizeof(f), 5000, &fd) != sizeof(f) ||
		    f.hdr.type != VGW_FENCE_SIGNALED) {
			bad++;
			break;
		}
		msgs++;
		c = f.ctx - H0;
		if (c >= STORM_CTX || f.ring >= 64 ||
		    f.fence <= last[c][f.ring] || f.fence > STORM_FENCES) {
			bad++;
			continue;
		}
		last[c][f.ring] = f.fence;
		if (f.fence == STORM_FENCES)
			left--;
	}
	printf("  (%u FENCE_SIGNALED for %u timelines)\n", msgs, vf->storm_n);
	CHECK(bad == 0 && left == 0,
	    "each timeline's fences rise to its latest, each once");
	ws = stop();
	CHECK(ended(ws, 0), "the server ends clean");
	if (!ended(ws, 0))
		printf("%s", log_text());
	(void)close(logfd);
}

static int
map(uint32_t res, uint64_t size, struct vgw_map_reply *mr, int *fd)
{
	struct vgw_map	m;

	memset(&m, 0, sizeof(m));
	m.res = res;
	m.size = size;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	return (recv_msg(mr, sizeof(*mr), 2000, fd) == sizeof(*mr) &&
	    mr->hdr.type == VGW_MAP_REPLY && mr->hdr.seq == seq);
}

/* MAP: a memfd's and a dma-buf's descriptor, their pages faulted in. */
static void
test_map(void)
{
	struct udmabuf_create	uc;
	struct vgw_map_reply	mr;
	struct statfs		sfs;
	struct stat		st;
	uint64_t		big = 32ULL << 20;
	int			mfd, dfd, ufd, fd, ok;

	printf("--- MAP: the blob's descriptor ---\n");
	fake_reset();
	if ((mfd = memfd_create("blob", MFD_ALLOW_SEALING)) == -1 ||
	    ftruncate(mfd, (off_t)big) != 0 || fcntl(mfd, F_ADD_SEALS,
	    F_SEAL_SHRINK | F_SEAL_GROW) != 0 || start(NULL, 0) != 0 ||
	    !hello(VGPU_CAPSET_DRM, NULL) || ctx_create(H0, VGPU_CAPSET_DRM,
	    "m") != VGPU_RESP_OK_NODATA || blob_create(H0, 1, 1, big,
	    VGPU_BLOB_FLAG_MAPPABLE) != VGPU_RESP_OK_NODATA) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	vf->export_fd = mfd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
	ok = map(1, big, &mr, &fd);
	CHECK(ok && mr.code == VGPU_RESP_OK_NODATA && mr.cache ==
	    VGW_CACHE_CACHED && mr.size == big && fd >= 0,
	    "MAP of a memfd blob: OK, its cache type and size, one descriptor");
	CHECK(fd >= 0 && fstatfs(fd, &sfs) == 0 && sfs.f_type == TMPFS_MAGIC &&
	    fstat(fd, &st) == 0 && st.st_size == (off_t)big &&
	    (uint64_t)st.st_blocks * 512 == big,
	    "the memfd, every page of it faulted in before the reply");
	if (fd >= 0)
		(void)close(fd);

	CHECK(map(1, big - 4096, &mr, &fd) && mr.code ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && fd == -1,
	    "MAP of a size not the one kept: refused, no descriptor");
	vf->map_info = 0;
	CHECK(map(1, big, &mr, &fd) && mr.code == VGPU_RESP_ERR_UNSPEC &&
	    fd == -1, "MAP of a blob with no cache type: refused");
	vf->map_info = VIRGL_RENDERER_MAP_CACHE_CACHED;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_OPAQUE;
	CHECK(map(1, big, &mr, &fd) && mr.code == VGPU_RESP_ERR_UNSPEC &&
	    fd == -1, "MAP of an opaque blob: ERR_UNSPEC, no descriptor");

	/*
	 * A dma-buf: a udmabuf here.  Its mapping is of PFNs, which
	 * MADV_POPULATE_WRITE refuses, so it is refused; i915's, of shmem
	 * pages on these GPUs, is mapped in test_vgfx_hw.
	 */
	ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
	dfd = -1;
	if (ufd != -1) {
		memset(&uc, 0, sizeof(uc));
		uc.memfd = (uint32_t)mfd;
		uc.size = 1 << 20;
		uc.flags = UDMABUF_FLAGS_CLOEXEC;
		dfd = ioctl(ufd, UDMABUF_CREATE, &uc);
		(void)close(ufd);
	}
	if (dfd >= 0) {
		CHECK(blob_create(H0, 2, 2, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE |
		    VGPU_BLOB_FLAG_SHAREABLE) == VGPU_RESP_OK_NODATA,
		    "a second blob");
		vf->export_fd = dfd;
		vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
		vf->map_info = VIRGL_RENDERER_MAP_CACHE_WC;
		CHECK(map(2, 1 << 20, &mr, &fd) && mr.code ==
		    VGPU_RESP_ERR_UNSPEC && fd == -1,
		    "MAP of a dma-buf whose pages cannot be faulted in (a "
		    "udmabuf's, PFN-mapped): refused, no descriptor");
		if (fd >= 0)
			(void)close(fd);
		(void)close(dfd);
	} else
		printf("SKIP: no /dev/udmabuf here: the dma-buf leg\n");
	CHECK(ended(stop(), 0) && strstr(log_text(), "maps") != NULL,
	    "the server ends clean");
	(void)close(logfd);
	(void)close(mfd);
}

/* The descriptors the server holds now: /proc's count of them. */
static int
srv_fds(void)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[64];
	int		 n = 0;

	(void)snprintf(p, sizeof(p), "/proc/%d/fd", (int)srv);
	if ((d = opendir(p)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		n += de->d_name[0] != '.';
	(void)closedir(d);
	return (n);
}

/* The calls since from of what, with a and b. */
static uint32_t
calls_with(uint32_t from, uint32_t what, uint32_t a, uint32_t b)
{
	uint32_t	i, n = 0;

	for (i = from; i < vf->ncalls; i++)
		n += call_is(i, what, a, b);
	return (n);
}

/*
 * Venus on the fake vkr (the Tests table's row 3): every message to its
 * vkr call; vkr's memfd sealed by vmm-gfx before the reply, one that will
 * take no seal refused; the creating context's attach and detach make no
 * call, another's do; a second import of an id there refused by vkr,
 * its copy of the descriptor closed.
 */
static void
test_venus(void)
{
	struct vgw_map_reply	mr;
	uint8_t			cmd[16] = "venus-commands!";
	uint32_t		mode = 0, i;
	int			fd, seals, before;

	printf("--- Venus: every message to its vkr call ---\n");
	fake_reset();
	gpath = VGPU_CAPSET_VENUS;
	if (start(NULL, 0) != 0) {
		gpath = VGPU_CAPSET_DRM;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	gpath = VGPU_CAPSET_DRM;
	CHECK(hello(VGPU_CAPSET_VENUS, &mode) && mode == 2,
	    "HELLO: vkr's capset, the list in when it comes");
	CHECK(call_is(0, VF_VK_INSTANCE, VK_API_VERSION_1_1, 0) &&
	    call_is(1, VKR_INIT, VKR_RENDERER_THREAD_SYNC |
	    VKR_RENDERER_ASYNC_FENCE_CB, 0) && calls_of(0, VF_INIT) == 0,
	    "HELLO: anv probed, then vkr started as the render server starts "
	    "it; no virglrenderer");
	CHECK(ctx_create(H0, VGPU_CAPSET_VENUS, "vn") == VGPU_RESP_OK_NODATA &&
	    ctx_create(H1, VGPU_CAPSET_VENUS, "v2") == VGPU_RESP_OK_NODATA &&
	    call_is(2, VKR_CTX_CREATE, H0, VGPU_CAPSET_VENUS) &&
	    call_is(3, VKR_CTX_CREATE, H1, VGPU_CAPSET_VENUS),
	    "CTX_CREATE: vkr's context, the handle its id");
	CHECK(ctx_create(H2, VGPU_CAPSET_DRM, "x") ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vf->ncalls == 4,
	    "CTX_CREATE of native context's capset: refused, no call");

	CHECK(blob_create(H0, 7, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA && call_is(4, VKR_CREATE, 7, H0) &&
	    vf->call[4].d == 0 && vf->call[4].e == 8192,
	    "BLOB_CREATE: vkr makes it in its context");
	CHECK(map(7, 8192, &mr, &fd) && mr.code == VGPU_RESP_OK_NODATA &&
	    mr.cache == VGW_CACHE_CACHED && mr.size == 8192 && fd >= 0,
	    "MAP: a copy of vkr's descriptor, cached");
	seals = fd >= 0 ? fcntl(fd, F_GET_SEALS) : 0;
	CHECK(fd >= 0 && (seals & (F_SEAL_SEAL | F_SEAL_SHRINK |
	    F_SEAL_GROW)) == (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW),
	    "vkr's memfd: sealed by vmm-gfx (F_GET_SEALS: seal, shrink, grow)");
	if (fd >= 0)
		(void)close(fd);
	vf->vk_unsealable = 1;
	i = vf->ncalls;
	CHECK(blob_create(H0, 8, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_ERR_UNSPEC && call_is(i, VKR_CREATE, 8, H0) &&
	    call_is(i + 1, VKR_DESTROY, H0, 8),
	    "a memfd that takes no seal: BLOB_CREATE refused, vkr's blob "
	    "destroyed again");

	i = vf->ncalls;
	before = srv_fds();
	ctx_res(H0, 7, 1);
	ctx_res(H1, 7, 1);
	CHECK(sync_point() && vf->ncalls == i + 1 && call_is(i, VKR_IMPORT,
	    H1, 7) && vf->call[i].c == VIRGL_RESOURCE_FD_SHM &&
	    vf->call[i].e == 8192 && srv_fds() == before,
	    "attach: none in the creating context, an import of the memfd "
	    "in another, which vkr only maps: its copy closed");
	ctx_res(H1, 7, 1);
	CHECK(sync_point() && call_is(i + 1, VKR_IMPORT, H1, 7) &&
	    srv_fds() == before,
	    "a second import of the id there: refused by vkr, its copy "
	    "closed");
	i = vf->ncalls;
	ctx_res(H0, 7, 0);
	ctx_res(H1, 7, 0);
	CHECK(sync_point() && vf->ncalls == i + 1 &&
	    call_is(i, VKR_DESTROY, H1, 7),
	    "detach: none in the creating context, vkr's record gone in the "
	    "other");

	i = vf->ncalls;
	piece(H0, sizeof(cmd), 0, cmd, sizeof(cmd));
	fence(H0, 0, 5);
	CHECK(signaled(H0, 0, 5), "FENCE on the CPU ring: retired by vkr");
	CHECK(call_is(i, VKR_SUBMIT, H0, sizeof(cmd)) &&
	    vf->call[i].c == 0 && vf->call[i].sum == fnv(cmd, sizeof(cmd)) &&
	    call_is(i + 1, VKR_FENCE, H0,
	    VIRGL_RENDERER_FENCE_FLAG_MERGEABLE) && vf->call[i + 1].c == 0 &&
	    vf->call[i + 1].d == 5,
	    "SUBMIT: its bytes whole to vkr; FENCE: MERGEABLE, its ring");

	i = vf->ncalls;
	before = srv_fds();
	res_unref(7);
	ctx_destroy(H1);
	ctx_destroy(H0);
	CHECK(sync_point() && calls_with(i, VKR_DESTROY, H0, 7) == 1 &&
	    calls_with(i, VKR_DESTROY, H1, 7) == 1 &&
	    calls_with(i, VKR_CTX_DESTROY, H1, 0) == 1 &&
	    calls_with(i, VKR_CTX_DESTROY, H0, 0) == 1 &&
	    srv_fds() == before - 1,
	    "RES_UNREF: destroyed in each live context, the descriptor "
	    "closed; CTX_DESTROY: vkr's");
	CHECK(ended(stop(), 0) && strstr(log_text(), "1 imports failed") !=
	    NULL, "it ends 0; the refused import counted");
	(void)close(logfd);
}

/* The descriptor limit the server's child starts with: low, raised. */
static void
low_nofile(void)
{
	struct rlimit	rl;

	rl.rlim_cur = 64;
	rl.rlim_max = GFX_FD_SLACK + 40;
	if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
		_exit(125);
}

/*
 * Venus's descriptors: a hard limit 40 past GFX_FD_SLACK, the soft one
 * below it.  vmm-gfx raises the soft one; 20 dma-buf blobs fill the 40,
 * one vmm-gfx keeps and the copy vkr keeps of each; the next
 * BLOB_CREATE is ERR_OUT_OF_MEMORY with no call, and a MAP still gets
 * its descriptor.  An import into another context is one more; past the
 * 40 it is refused with no call, a detach or the context's end gives
 * its room back.
 */
static void
test_venus_fds(void)
{
	struct vgw_map_reply	mr;
	uint32_t		id, bad = 0, i;
	int			fd, base;

	printf("--- Venus: the descriptors its blobs hold ---\n");
	fake_reset();
	vf->vk_dmabuf = 1;
	gpath = VGPU_CAPSET_VENUS;
	if (start(low_nofile, 0) != 0) {
		gpath = VGPU_CAPSET_DRM;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	gpath = VGPU_CAPSET_DRM;
	CHECK(hello(VGPU_CAPSET_VENUS, NULL) &&
	    ctx_create(H0, VGPU_CAPSET_VENUS, "a") == VGPU_RESP_OK_NODATA &&
	    ctx_create(H1, VGPU_CAPSET_VENUS, "b") == VGPU_RESP_OK_NODATA,
	    "a soft limit at 64: raised to the hard one, HELLO answered");
	base = srv_fds();
	for (id = 1; id <= 20; id++)
		if (blob_create(H0, id, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE) !=
		    VGPU_RESP_OK_NODATA)
			bad++;
	CHECK(bad == 0 && srv_fds() == base + 40,
	    "20 dma-buf blobs: 40 descriptors, one kept and vkr's copy each");
	i = vf->ncalls;
	CHECK(blob_create(H0, id, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_ERR_OUT_OF_MEMORY && vf->ncalls == i,
	    "the next BLOB_CREATE: ERR_OUT_OF_MEMORY, no call to vkr");
	CHECK(map(1, 8192, &mr, &fd) && mr.code == VGPU_RESP_OK_NODATA &&
	    fd >= 0, "MAP at the bound: its descriptor sent");
	if (fd >= 0)
		(void)close(fd);
	res_unref(1);
	(void)sync_point();
	i = vf->ncalls;
	ctx_res(H1, 2, 1);
	ctx_res(H1, 3, 1);
	ctx_res(H1, 4, 1);
	CHECK(sync_point() && calls_of(i, VKR_IMPORT) == 2 &&
	    call_is(i, VKR_IMPORT, H1, 2) &&
	    call_is(i + 1, VKR_IMPORT, H1, 3) &&
	    srv_fds() == base + 40,
	    "one blob gone: two imports kept by vkr, the third refused, no "
	    "call");
	ctx_res(H1, 2, 0);
	ctx_res(H1, 4, 1);
	CHECK(sync_point() && call_is(vf->ncalls - 1, VKR_IMPORT, H1, 4) &&
	    srv_fds() == base + 40, "a detach: its room for the next import");
	ctx_destroy(H1);
	i = vf->ncalls;
	CHECK(blob_create(H0, id, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA && blob_create(H0, id + 1, 0, 8192,
	    VGPU_BLOB_FLAG_MAPPABLE) == VGPU_RESP_ERR_OUT_OF_MEMORY &&
	    srv_fds() == base + 40,
	    "the importing context ended: room for one blob, not two");
	CHECK(ended(stop(), 0) && strstr(log_text(), "1 imports failed") !=
	    NULL, "it ends 0; the refused import counted");
	(void)close(logfd);
}

/* Venus's probe: no anv device, or one on another node, ends it. */
static void
test_venus_probe(void)
{
	printf("--- Venus's probe ---\n");
	gpath = VGPU_CAPSET_VENUS;
	fake_reset();
	vf->vk_nodev = 1;
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_VENUS, NULL) && ended(stop(), 1) &&
		    strstr(log_text(), "anv found 0 devices") != NULL &&
		    calls_of(0, VKR_INIT) == 0,
		    "anv finds no device: no CAPSET, vkr never started");
		(void)close(logfd);
	}
	fake_reset();
	vf->vk_other = 1;
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_VENUS, NULL) && ended(stop(), 1) &&
		    strstr(log_text(), "none on the render node 1:3") !=
		    NULL && calls_of(0, VKR_INIT) == 0,
		    "anv's one device on another node: no CAPSET");
		(void)close(logfd);
	}
	fake_reset();
	vf->lmem = 1;
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_VENUS, NULL) && ended(stop(), 1) &&
		    vf->ncalls == 0,
		    "a GPU with LMEM: refused before anv is asked");
		(void)close(logfd);
	}
	gpath = VGPU_CAPSET_DRM;
}

/*
 * The frame channel (doc/design-vm-frames.md, the Tests table's row 1):
 * this process the compositor on the other end of -F too.
 */

/* An EXPORT of res sent, its reply's code; 0 not one of res, whole. */
static uint32_t
export(uint32_t res, int *fd)
{
	struct vgf_export	m;
	uint8_t			b[VGF_READ];
	struct vgf_export_reply	r;
	ssize_t			n;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_EXPORT;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++fseq;
	m.res = res;
	*fd = -1;
	if (write(chan, &m, sizeof(m)) != (ssize_t)sizeof(m))
		return (0);
	n = recv_on(chan, b, sizeof(b), 2000, fd);
	if (n != (ssize_t)sizeof(r) || vgf_check(b, (size_t)n) !=
	    VGF_EXPORT_REPLY) {
		if (*fd >= 0)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	memcpy(&r, b, sizeof(r));
	if (r.hdr.seq != fseq || r.res != res || (r.code == VGF_OK) !=
	    (*fd >= 0)) {
		if (*fd >= 0)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	return (r.code);
}

/* An EXPORT of res is answered code, and no descriptor. */
static int
export_is(uint32_t res, uint32_t code)
{
	int	fd;

	return (export(res, &fd) == code && fd == -1);
}

/* The server closed the channel: its end reads a hang-up. */
static int
chan_closed(void)
{
	uint8_t	b[VGF_READ];
	int	fd;

	return (recv_on(chan, b, sizeof(b), 2000, &fd) == 0 && fd == -1);
}

/* The bytes of fd's pages that are in memory. */
static uint64_t
resident(int fd)
{
	struct stat	st;

	if (fstat(fd, &st) != 0)
		return (0);
	return ((uint64_t)st.st_blocks * 512);
}

/* A memfd of size bytes, none of its pages made; seals as given. */
static int
memfd_of(uint64_t size, int seals)
{
	int	fd;

	if ((fd = memfd_create("dmabuf", MFD_CLOEXEC | MFD_ALLOW_SEALING)) ==
	    -1)
		return (-1);
	if (ftruncate(fd, (off_t)size) != 0 || (seals != 0 &&
	    fcntl(fd, F_ADD_SEALS, seals) != 0)) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * Native context: the fake's export a memfd it calls a dma-buf, twice
 * the blob's size, so the fault-in is seen to cover its lseek size; then
 * a memfd as the shared page is, and one sealed against writes, whose
 * fault-in fails.  Each made before the server's fork, which it shares.
 */
static void
test_export(void)
{
	uint32_t	n;
	int		fd = -1, efd, sfd, wfd;

	printf("--- the frame channel: EXPORT on native context ---\n");
	fake_reset();
	efd = memfd_of(2 << 20, 0);
	sfd = memfd_of(1 << 20, 0);
	wfd = memfd_of(1 << 20, F_SEAL_WRITE);
	frames = 1;
	if (efd == -1 || sfd == -1 || wfd == -1 || start(NULL, 0) != 0 ||
	    !hello(VGPU_CAPSET_DRM, NULL) || ctx_create(H0, VGPU_CAPSET_DRM,
	    "f") != VGPU_RESP_OK_NODATA) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	CHECK(export_is(7, VGF_UNKNOWN) && sync_point(),
	    "an id whose BLOB_CREATE has not come: UNKNOWN, the wire served "
	    "on");
	CHECK(blob_create(H0, 7, 7, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE) == VGPU_RESP_OK_NODATA &&
	    blob_create(H0, 8, 8, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA, "a SHAREABLE blob and one not");
	vf->export_fd = efd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	n = vf->ncalls;
	CHECK(resident(efd) == 0 && export(7, &fd) == VGF_OK && fd >= 0,
	    "EXPORT of a live SHAREABLE dma-buf blob: OK, its sequence "
	    "number and res, one descriptor");
	CHECK(fd >= 0 && resident(fd) == 2 << 20 && call_is(n, VF_EXPORT, 7,
	    0), "its pages faulted in over the dma-buf's lseek size before "
	    "the reply, virglrenderer's export of it");
	if (fd >= 0)
		(void)close(fd);
	n = vf->ncalls;
	CHECK(export_is(8, VGF_KIND) && vf->ncalls == n,
	    "of a blob not SHAREABLE: KIND, no descriptor, no export");
	vf->export_fd = sfd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
	CHECK(export_is(7, VGF_KIND),
	    "of native context's shared page, a memfd: KIND, no descriptor");
	vf->export_fd = wfd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	CHECK(export_is(7, VGF_FAILED),
	    "a fault-in that fails (the pages cannot be written): FAILED, "
	    "no descriptor");
	vf->export_fd = -1;
	CHECK(export_is(7, VGF_FAILED), "an export that fails: FAILED");
	CHECK(export_is(99, VGF_UNKNOWN) && export_is(0, VGF_UNKNOWN),
	    "of an id never named, and of 0: UNKNOWN");
	vf->blob_err = -EINVAL;
	CHECK(blob_create(H0, 9, 9, 4096, VGPU_BLOB_FLAG_SHAREABLE) ==
	    VGPU_RESP_ERR_UNSPEC && export_is(9, VGF_UNKNOWN),
	    "of a tombstone: UNKNOWN");
	res_unref(7);
	CHECK(sync_point() && export_is(7, VGF_UNKNOWN),
	    "of a blob unreffed: UNKNOWN");
	CHECK(sync_point(), "vmm-gfx runs on: the wire still answered");
	CHECK(ended(stop(), 0) && strstr(log_text(), "1 exports, 9 exports "
	    "refused") != NULL, "it ends 0; the exports counted, said at the "
	    "end");
	(void)close(logfd);
	(void)close(efd);
	(void)close(sfd);
	(void)close(wfd);
}

/* A MAPX of res and size sent, its reply into r; 0 none whole, of res. */
static uint32_t
mapx(uint32_t res, uint64_t size, struct vgf_mapx_reply *r, int *fd)
{
	struct vgf_mapx	m;
	uint8_t		b[VGF_READ];
	ssize_t		n;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_MAPX;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++fseq;
	m.res = res;
	m.size = size;
	*fd = -1;
	if (write(chan, &m, sizeof(m)) != (ssize_t)sizeof(m))
		return (0);
	n = recv_on(chan, b, sizeof(b), 2000, fd);
	if (n != (ssize_t)sizeof(*r) || vgf_check(b, (size_t)n) !=
	    VGF_MAPX_REPLY) {
		if (*fd >= 0)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	memcpy(r, b, sizeof(*r));
	if (r->hdr.seq != fseq || r->res != res || (r->code == VGF_OK) !=
	    (*fd >= 0)) {
		if (*fd >= 0)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	return (r->code);
}

/* An EXPORTX of res sent (decision 55): its reply's code, 0 none whole. */
static uint32_t
exportx(uint32_t res, int *fd)
{
	struct vgf_exportx		m;
	struct vgf_exportx_reply	r;
	uint8_t				b[VGF_READ];
	ssize_t				n;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_EXPORTX;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++fseq;
	m.res = res;
	*fd = -1;
	if (write(chan, &m, sizeof(m)) != (ssize_t)sizeof(m))
		return (0);
	n = recv_on(chan, b, sizeof(b), 2000, fd);
	if (n == (ssize_t)sizeof(r) && vgf_check(b, (size_t)n) ==
	    VGF_EXPORTX_REPLY) {
		memcpy(&r, b, sizeof(r));
		if (r.hdr.seq == fseq && r.res == res &&
		    (r.code == VGF_OK) == (*fd >= 0))
			return (r.code);
	}
	if (*fd >= 0)
		(void)close(*fd);
	*fd = -1;
	return (0);
}

static int
mapx_is(uint32_t res, uint64_t size, uint32_t code)
{
	struct vgf_mapx_reply	r;
	int			fd;

	return (mapx(res, size, &r, &fd) == code && fd == -1);
}

static void
slot_on(void)
{
	gfx_set_slot(1);
}

/*
 * A gfx VM slot's vmm-gfx (-S; doc/design-gfx-vm.md, decision 40), on
 * native context: MAPX answered with a MAPPABLE blob's dma-buf of exactly
 * the size, its pages faulted in, and its cache type; every other blob
 * refused; EXPORTX answered with a SHAREABLE blob's dma-buf, as EXPORT
 * is (decision 55); an EXPORT on its channel closes it.  And MAPX or
 * EXPORTX on a channel that is not a slot's closes it too.
 */
static void
test_mapx(void)
{
	struct vgf_mapx_reply	r;
	struct vgw_map_reply	mr;
	uint32_t		n;
	int			fd = -1, efd, sfd, wfd;

	printf("--- the frame channel: a slot's MAPX ---\n");
	fake_reset();
	efd = memfd_of(1 << 20, 0);
	sfd = memfd_of(1 << 20, 0);
	wfd = memfd_of(1 << 20, F_SEAL_WRITE);
	frames = 1;
	if (efd == -1 || sfd == -1 || wfd == -1 || start(slot_on, 0) != 0 ||
	    !hello(VGPU_CAPSET_DRM, NULL) || ctx_create(H0, VGPU_CAPSET_DRM,
	    "s") != VGPU_RESP_OK_NODATA) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	CHECK(mapx_is(7, 1 << 20, VGF_UNKNOWN) && sync_point(),
	    "MAPX of an id whose BLOB_CREATE has not come: UNKNOWN");
	CHECK(blob_create(H0, 7, 7, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA && blob_create(H0, 8, 8, 1 << 20,
	    VGPU_BLOB_FLAG_SHAREABLE) == VGPU_RESP_OK_NODATA,
	    "a MAPPABLE blob and one not");
	vf->export_fd = efd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	vf->map_info = VIRGL_RENDERER_MAP_CACHE_WC;
	n = vf->ncalls;
	CHECK(resident(efd) == 0 && mapx(7, 1 << 20, &r, &fd) == VGF_OK &&
	    fd >= 0 && r.cache == VGW_CACHE_WC && r.size == 1 << 20 &&
	    calls_of(n, VF_EXPORT) == 1,
	    "MAPX of a live MAPPABLE dma-buf blob of its size: OK, its "
	    "cache type and size, one descriptor");
	CHECK(fd >= 0 && resident(fd) == 1 << 20,
	    "its pages faulted in before the reply");
	if (fd >= 0)
		(void)close(fd);
	fd = -1;
	/*
	 * Its VM's own MAP of it got cached; the guest's mode set after,
	 * write-combined: MAPX still says the MAP's (decision 52).
	 */
	vf->map_info = VIRGL_RENDERER_MAP_CACHE_CACHED;
	CHECK(map(7, 1 << 20, &mr, &fd) && mr.code == VGPU_RESP_OK_NODATA &&
	    mr.cache == VGW_CACHE_CACHED && fd >= 0,
	    "its VM's own MAP of it: cached");
	if (fd >= 0)
		(void)close(fd);
	fd = -1;
	vf->map_info = VIRGL_RENDERER_MAP_CACHE_WC;
	CHECK(mapx(7, 1 << 20, &r, &fd) == VGF_OK && r.cache == VGW_CACHE_CACHED,
	    "the guest's mode changed after: MAPX says its own MAP's type");
	if (fd >= 0)
		(void)close(fd);
	CHECK(mapx_is(7, 2 << 20, VGF_KIND),
	    "of another size than the blob's: KIND");
	CHECK(mapx_is(8, 1 << 20, VGF_KIND), "of a blob not MAPPABLE: KIND");
	vf->export_fd = sfd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
	CHECK(mapx_is(7, 1 << 20, VGF_KIND),
	    "of native context's shared page, a memfd: KIND");
	vf->export_fd = wfd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	CHECK(mapx_is(7, 1 << 20, VGF_FAILED),
	    "a fault-in that fails: FAILED");
	vf->export_fd = -1;
	CHECK(mapx_is(7, 1 << 20, VGF_FAILED), "an export that fails: FAILED");
	/* EXPORTX, a slot's EXPORT (decision 55): a SHAREABLE blob's. */
	vf->export_fd = efd;
	CHECK(exportx(8, &fd) == VGF_OK && fd >= 0 && resident(fd) == 1 << 20,
	    "EXPORTX of a live SHAREABLE dma-buf blob: OK, its pages faulted "
	    "in, one descriptor");
	if (fd >= 0)
		(void)close(fd);
	CHECK(exportx(7, &fd) == VGF_KIND && fd == -1 &&
	    exportx(9, &fd) == VGF_UNKNOWN && fd == -1,
	    "EXPORTX of a blob not SHAREABLE: KIND; of an id never named: "
	    "UNKNOWN");
	vf->export_fd = -1;
	CHECK(export_is(7, 0) && chan_closed() && sync_point(),
	    "an EXPORT on a slot's channel: closed, the wire served on");
	CHECK(ended(stop(), 0) && strstr(log_text(), "2 mapxs, 6 mapxs "
	    "refused") != NULL, "it ends 0; the MAPXs counted, said");
	(void)close(logfd);

	fake_reset();
	frames = 1;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	CHECK(mapx_is(7, 1 << 20, 0) && chan_closed() && sync_point(),
	    "a MAPX on a channel not a slot's: closed, the wire served on");
	CHECK(ended(stop(), 0), "it ends 0");
	(void)close(logfd);
	fake_reset();
	frames = 1;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	CHECK(exportx(7, &fd) == 0 && chan_closed() && sync_point(),
	    "an EXPORTX on a channel not a slot's: closed, the wire served "
	    "on");
	CHECK(ended(stop(), 0), "it ends 0");
	(void)close(logfd);
	(void)close(efd);
	(void)close(sfd);
	(void)close(wfd);
}

/*
 * Venus: vkr's kept descriptor, a copy of it, only of its dma-buf kind;
 * anv's driconf option in the environment before vkr starts.
 */
static void
test_export_venus(void)
{
	int	fd = -1;

	printf("--- the frame channel: EXPORT on Venus ---\n");
	fake_reset();
	frames = 1;
	gpath = VGPU_CAPSET_VENUS;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_VENUS, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_VENUS, "f") != VGPU_RESP_OK_NODATA) {
		frames = 0;
		gpath = VGPU_CAPSET_DRM;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	gpath = VGPU_CAPSET_DRM;
	CHECK(strcmp(vf->vk_isync, "true") == 0,
	    "anv_external_memory_implicit_sync is \"true\" in vmm-gfx's "
	    "environment when vkr starts");
	vf->vk_dmabuf = 1;
	CHECK(blob_create(H0, 1, 0, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE) == VGPU_RESP_OK_NODATA &&
	    blob_create(H0, 2, 0, 1 << 20, VGPU_BLOB_FLAG_MAPPABLE) ==
	    VGPU_RESP_OK_NODATA, "two dma-buf blobs, one SHAREABLE");
	CHECK(export(1, &fd) == VGF_OK && fd >= 0 && resident(fd) == 1 << 20,
	    "EXPORT of the SHAREABLE one: OK, a copy of vkr's descriptor, "
	    "every page faulted in");
	if (fd >= 0)
		(void)close(fd);
	CHECK(export_is(2, VGF_KIND), "of the one not SHAREABLE: KIND");
	vf->vk_dmabuf = 0;
	CHECK(blob_create(H0, 3, 0, 8192, VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE) == VGPU_RESP_OK_NODATA &&
	    export_is(3, VGF_KIND), "of a SHM blob, SHAREABLE: KIND");
	vf->vk_opaque = 1;
	CHECK(blob_create(H0, 4, 0, 8192, VGPU_BLOB_FLAG_SHAREABLE) ==
	    VGPU_RESP_OK_NODATA && export_is(4, VGF_KIND),
	    "of an OPAQUE blob, SHAREABLE: KIND");
	vf->vk_opaque = 0;
	CHECK(export_is(5, VGF_UNKNOWN), "of an id never named: UNKNOWN");
	CHECK(ended(stop(), 0) && strstr(log_text(), "1 exports, 4 exports "
	    "refused") != NULL, "it ends 0; the exports counted");
	(void)close(logfd);
}

/*
 * A message the channel does not take: the channel closed, the wire
 * served on, a later SUBMIT and FENCE still answered.  Each case a
 * server of its own: the channel goes with the first.
 */
static void
test_export_bad(void)
{
	static const struct {
		uint32_t	 type;
		uint32_t	 len;		/* the length field */
		size_t		 n;		/* the bytes written */
		const char	*what;
	} bad[] = {
		{ VGF_EXPORT, 23, 23, "one byte short" },
		{ VGF_EXPORT, 25, 25, "one byte long" },
		{ VGF_EXPORT, 4096, 4096, "of 4096 bytes" },
		{ VGF_EXPORT, 24, 23, "short of its length field" },
		{ 9, 24, 24, "of an unknown type" },
		{ VGF_EXPORT_REPLY, 24, 24, "an EXPORT_REPLY, not the "
		    "compositor's" },
	};
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgf_export	 m;
	static uint8_t		 big[4096];
	uint8_t			 cmd[8] = "1234567";
	char			 name[160];
	struct vgw_hdr		 h;
	size_t			 i;
	uint32_t		 n;
	int			 fd = 0;

	printf("--- the frame channel: what closes it ---\n");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		fake_reset();
		frames = 1;
		if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
		    ctx_create(H0, VGPU_CAPSET_DRM, "b") !=
		    VGPU_RESP_OK_NODATA) {
			frames = 0;
			printf("  FAIL: the server would not start\n");
			tests_run++;
			return;
		}
		frames = 0;
		memset(big, 0, sizeof(big));
		h.type = bad[i].type;
		h.len = bad[i].len;
		h.seq = 1;
		memcpy(big, &h, sizeof(h));
		(void)write(chan, big, bad[i].n);
		n = vf->ncalls;
		piece(H0, sizeof(cmd), 0, cmd, sizeof(cmd));
		fence(H0, 1, 3);
		(void)snprintf(name, sizeof(name), "a message %s: the channel "
		    "closed, a later SUBMIT and FENCE answered", bad[i].what);
		CHECK(chan_closed() && signaled(H0, 1, 3) &&
		    calls_of(n, VF_SUBMIT) == 1 && strstr(log_text(),
		    "the frame channel closed: a message not an EXPORT") !=
		    NULL, name);
		CHECK(ended(stop(), 0), "and the server ends clean");
		(void)close(logfd);
	}

	/* A descriptor: refused at the sender, the channel still open. */
	fake_reset();
	frames = 1;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_EXPORT;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++fseq;
	m.res = 1;
	iov.iov_base = &m;
	iov.iov_len = sizeof(m);
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	CHECK(sendmsg(chan, &mh, MSG_DONTWAIT) == -1,
	    "an EXPORT with a descriptor: refused at the sender, vmm-gfx's "
	    "end takes none");
	CHECK(export_is(1, VGF_UNKNOWN) && sync_point(),
	    "the channel still served, and the wire");
	CHECK(ended(stop(), 0), "the server ends clean");
	(void)close(logfd);
}

/*
 * The channel between the wire's messages: 100 EXPORTs between the
 * pieces of one SUBMIT, each answered in order, the SUBMIT whole; 1000
 * EXPORTs leave the server's descriptors as they were; a hang-up on the
 * channel closes it alone.
 */
static void
test_export_order(void)
{
	static uint8_t	cmd[2 * VGW_PIECE_MAX];
	uint32_t	i, bad = 0, n;
	int		fd, efd, before;

	printf("--- the frame channel between the wire's messages ---\n");
	fake_reset();
	efd = memfd_of(65536, 0);
	frames = 1;
	if (efd == -1 || start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "o") != VGPU_RESP_OK_NODATA ||
	    blob_create(H0, 1, 1, 65536, VGPU_BLOB_FLAG_SHAREABLE) !=
	    VGPU_RESP_OK_NODATA) {
		frames = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = 0;
	vf->export_fd = efd;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	for (i = 0; i < sizeof(cmd); i++)
		cmd[i] = (uint8_t)(i * 13 + (i >> 8));
	n = vf->ncalls;
	piece(H0, sizeof(cmd), 0, cmd, VGW_PIECE_MAX);
	for (i = 0; i < 100; i++) {
		if (export(1, &fd) != VGF_OK)
			bad++;
		if (fd >= 0)
			(void)close(fd);
	}
	piece(H0, sizeof(cmd), VGW_PIECE_MAX, cmd + VGW_PIECE_MAX,
	    VGW_PIECE_MAX);
	CHECK(bad == 0, "100 EXPORTs between two pieces of a SUBMIT: each "
	    "answered, in order");
	CHECK(sync_point() && calls_of(n, VF_SUBMIT) == 1 &&
	    call_is(vf->ncalls - 1, VF_SUBMIT, H0, sizeof(cmd) / 4) &&
	    vf->call[vf->ncalls - 1].sum == fnv(cmd, sizeof(cmd)),
	    "the SUBMIT put together whole");
	before = srv_fds();
	for (i = 0, bad = 0; i < 1000; i++) {
		if (export(1, &fd) != VGF_OK)
			bad++;
		if (fd >= 0)
			(void)close(fd);
	}
	CHECK(bad == 0 && sync_point() && srv_fds() == before,
	    "1000 EXPORTs: vmm-gfx's descriptor count as it was");
	(void)close(chan);
	chan = -1;
	/*
	 * The hang-up is there before the FENCE is sent, so one turn of the
	 * loop takes both, the wire's first: the second FENCE comes after.
	 */
	CHECK(sync_point() && sync_point() && srv_fds() == before - 1 &&
	    strstr(log_text(),
	    "the frame channel closed: the compositor hung up") != NULL,
	    "a hang-up on the channel: closed, the wire served on");
	CHECK(ended(stop(), 0), "the server ends clean");
	(void)close(logfd);
	(void)close(efd);
}

/*
 * One message on the import channel, with the n descriptors of fds
 * beside it (none for 0): 0 sent, -1 not.
 */
static int
imp_send(void *m, size_t len, const int *fds, int n)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;

	iov.iov_base = m;
	iov.iov_len = len;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (n > 0) {
		mh.msg_control = cm.b;
		mh.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
		memcpy(CMSG_DATA(cp), fds, (size_t)n * sizeof(int));
	}
	return (sendmsg(ichan, &mh, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1);
}

/* An IMPORT of id and size with fds beside it: its reply's code, 0 none. */
static uint32_t
import_n(uint32_t id, uint64_t size, const int *fds, int n)
{
	struct vgf_import	m;
	struct vgf_import_reply	r;
	uint8_t			b[VGF_READ];
	ssize_t			k;
	int			fd;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_IMPORT;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++iseq;
	m.id = id;
	m.size = size;
	if (imp_send(&m, sizeof(m), fds, n) != 0)
		return (0);
	k = recv_on(ichan, b, sizeof(b), 2000, &fd);
	if (fd >= 0)
		(void)close(fd);
	if (k != (ssize_t)sizeof(r) || fd != -1 ||
	    vgf_check(b, (size_t)k) != VGF_IMPORT_REPLY)
		return (0);
	memcpy(&r, b, sizeof(r));
	return (r.hdr.seq == iseq && r.id == id ? r.code : 0);
}

static uint32_t
import(uint32_t id, uint64_t size, int fd)
{
	return (import_n(id, size, &fd, 1));
}

static void
drop(uint32_t id)
{
	struct vgf_drop	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_DROP;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++iseq;
	m.id = id;
	(void)imp_send(&m, sizeof(m), NULL, 0);
}

/* The server closed the import channel: its end reads a hang-up. */
static int
ichan_closed(void)
{
	uint8_t	b[VGF_READ];
	int	fd;

	return (recv_on(ichan, b, sizeof(b), 2000, &fd) == 0 && fd == -1);
}

/* A udmabuf of size over a memfd of its own, -1 none. */
static int
udmabuf_of(uint64_t size)
{
	struct udmabuf_create	uc;
	int			mfd, ufd, dfd = -1;

	if ((mfd = memfd_of(size, F_SEAL_SHRINK)) == -1)
		return (-1);
	if ((ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) != -1) {
		memset(&uc, 0, sizeof(uc));
		uc.memfd = (uint32_t)mfd;
		uc.size = size;
		uc.flags = UDMABUF_FLAGS_CLOEXEC;
		dfd = ioctl(ufd, UDMABUF_CREATE, &uc);
		(void)close(ufd);
	}
	(void)close(mfd);
	return (dfd);
}

/* A server with the import channel, HELLO and one context done; 0 or -1. */
static int
start_screen(void)
{
	fake_reset();
	frames = imports = 1;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL) ||
	    ctx_create(H0, VGPU_CAPSET_DRM, "screen") != VGPU_RESP_OK_NODATA) {
		frames = imports = 0;
		return (-1);
	}
	frames = imports = 0;
	return (0);
}

/*
 * The screen's vmm-gfx (-I; doc/design-gfx-all-vm.md, decision 5): an
 * IMPORT of a dma-buf held by id and taken by the guest's blob of that
 * id's half once; DROP takes it back; EXPORT and MAP refuse it; every
 * malformed IMPORT closes the import channel alone; the screen serves
 * one context; the bound.
 */
static void
test_import(void)
{
	struct vgw_map_reply	mr;
	uint32_t		n, i, code;
	int			d, d2, mfd, two[2], before, fd;
	const uint32_t		B = VGF_IMPORT_BLOB;

	printf("--- the screen's import channel ---\n");
	if ((d = udmabuf_of(1 << 20)) == -1) {
		printf("SKIP: no /dev/udmabuf here: the import tests\n");
		return;
	}
	if (start_screen() != 0) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		(void)close(d);
		return;
	}
	CHECK(call_is(1, VF_SCREEN, 0, 0) || calls_of(0, VF_SCREEN) == 1,
	    "the screen role set in virglrenderer before its init");
	CHECK(seccomp_mode() == 2, "its list installed, the screen's more "
	    "in it");
	before = srv_fds();
	CHECK(import(5, 1 << 20, d) == VGF_OK && srv_fds() == before + 1,
	    "IMPORT of a udmabuf of its size: OK, its descriptor held");
	CHECK(import(5, 1 << 20, d) == VGF_INUSE && srv_fds() == before + 1,
	    "the same id again: INUSE, the second descriptor closed");
	CHECK(ctx_create(H1, VGPU_CAPSET_DRM, "second") ==
	    VGPU_RESP_ERR_UNSPEC, "a second guest context: refused");
	n = vf->ncalls;
	CHECK(blob_create(H0, 40, B | 5, 1 << 20, 0) == VGPU_RESP_OK_NODATA &&
	    vf->takes == 1 && vf->take_size == 1 << 20,
	    "a blob of id 5's half: made, the dma-buf taken once, its size "
	    "the blob's");
	CHECK(blob_create(H0, 41, B | 5, 1 << 20, 0) == VGPU_RESP_ERR_UNSPEC &&
	    vf->takes == 1, "a second blob of the same id: refused, nothing "
	    "taken");
	CHECK(blob_create(H0, 42, B | 6, 1 << 20, 0) == VGPU_RESP_ERR_UNSPEC,
	    "a blob of an id not imported: refused (ENOENT)");
	vf->export_fd = d;
	vf->fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
	frames = 0;
	CHECK(export_is(40, VGF_KIND), "EXPORT of the import: KIND, no "
	    "descriptor");
	CHECK(map(40, 1 << 20, &mr, &fd) && mr.code == VGPU_RESP_ERR_UNSPEC &&
	    fd == -1, "MAP of the import: refused, no descriptor");
	vf->export_fd = -1;
	n = vf->ncalls;
	before = srv_fds();
	drop(5);
	CHECK(sync_point() && calls_of(n, VF_UNREF) == 1 &&
	    call_is(n, VF_UNREF, 40, 0) && srv_fds() == before - 1,
	    "DROP: the blob unreferenced, its object gone from the guest's "
	    "context, the descriptor closed");
	n = vf->ncalls;
	res_unref(40);
	CHECK(sync_point() && calls_of(n, VF_UNREF) == 0,
	    "the guest's RES_UNREF after DROP: a tombstone's, no call");
	CHECK(import(5, 1 << 20, d) == VGF_OK, "the id free again after DROP");
	drop(5);
	CHECK(sync_point(), "a DROP of an import no blob took");

	/* The bound: VGF_IMPORTS_MAX, then FULL. */
	for (i = 1, code = VGF_OK; i <= VGF_IMPORTS_MAX && code == VGF_OK; i++)
		code = import(100 + i, 1 << 20, d);
	CHECK(code == VGF_OK && import(99, 1 << 20, d) == VGF_FULL,
	    "VGF_IMPORTS_MAX imports held, one more: FULL");
	for (i = 1; i <= VGF_IMPORTS_MAX; i++)
		drop(100 + i);
	CHECK(sync_point() && import(99, 1 << 20, d) == VGF_OK,
	    "all dropped: room again");

	/* Each malformed IMPORT closes the channel alone. */
	CHECK(import(7, 4096, d) == 0 && ichan_closed() && sync_point(),
	    "a size other than lseek's: the import channel closed, the wire "
	    "served on");
	CHECK(ended(stop(), 0) && strstr(log_text(), "the import channel "
	    "closed") != NULL, "it ends 0, the close said");
	(void)close(logfd);

	mfd = memfd_of(1 << 20, 0);
	d2 = udmabuf_of(1 << 20);
	two[0] = d;
	two[1] = d2;
	if (start_screen() == 0) {
		CHECK(import_n(7, 1 << 20, two, 2) == 0 && ichan_closed() &&
		    sync_point(), "two descriptors: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		CHECK(import_n(7, 1 << 20, NULL, 0) == 0 && ichan_closed(),
		    "no descriptor: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		CHECK(import(7, 1 << 20, mfd) == 0 && ichan_closed(),
		    "a memfd: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		int	p[2];

		if (pipe2(p, O_CLOEXEC) == 0) {
			CHECK(import(7, 1 << 20, p[0]) == 0 && ichan_closed(),
			    "a pipe: closed");
			(void)close(p[0]);
			(void)close(p[1]);
		}
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		CHECK(import(0, 1 << 20, d) == 0 && ichan_closed(),
		    "id 0: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		CHECK(import(B, 1 << 20, d) == 0 && ichan_closed(),
		    "an id with bit 31: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		drop(9);
		CHECK(ichan_closed() && sync_point(),
		    "a DROP of an id not held: closed");
		(void)stop();
		(void)close(logfd);
	}
	if (start_screen() == 0) {
		struct vgf_export	m;

		memset(&m, 0, sizeof(m));
		m.hdr.type = VGF_EXPORT;
		m.hdr.len = sizeof(m);
		CHECK(imp_send(&m, sizeof(m), NULL, 0) == 0 &&
		    ichan_closed(), "an EXPORT on it: closed");
		(void)stop();
		(void)close(logfd);
	}
	/*
	 * MSG_CTRUNC: a descriptor the server's buffer has no room for.
	 * Its control buffer holds two; three are sent.
	 */
	if (start_screen() == 0) {
		struct vgf_import	m;
		struct msghdr		mh;
		struct iovec		iov;
		struct cmsghdr		*cp;
		union {
			struct cmsghdr	align;
			uint8_t		b[CMSG_SPACE(8 * sizeof(int))];
		} cm;
		int			many[8] = { d, d, d, d, d, d, d, d };

		memset(&m, 0, sizeof(m));
		m.hdr.type = VGF_IMPORT;
		m.hdr.len = sizeof(m);
		m.id = 7;
		m.size = 1 << 20;
		iov.iov_base = &m;
		iov.iov_len = sizeof(m);
		memset(&mh, 0, sizeof(mh));
		memset(&cm, 0, sizeof(cm));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN(sizeof(many));
		memcpy(CMSG_DATA(cp), many, sizeof(many));
		before = srv_fds();
		CHECK(sendmsg(ichan, &mh, 0) == (ssize_t)sizeof(m) &&
		    ichan_closed() && sync_point() && srv_fds() == before - 1,
		    "control data cut (MSG_CTRUNC): closed, nothing held");
		(void)stop();
		(void)close(logfd);
	}
	/* A server with no -I: a blob of the half refused, no take. */
	fake_reset();
	if (start(NULL, 0) == 0 && hello(VGPU_CAPSET_DRM, NULL) &&
	    ctx_create(H0, VGPU_CAPSET_DRM, "x") == VGPU_RESP_OK_NODATA) {
		CHECK(calls_of(0, VF_SCREEN) == 0 && blob_create(H0, 1, B | 1,
		    1 << 20, 0) == VGPU_RESP_ERR_UNSPEC && vf->takes == 0,
		    "no -I: no screen role, a blob of the half refused");
		CHECK(ctx_create(H1, VGPU_CAPSET_DRM, "y") ==
		    VGPU_RESP_OK_NODATA, "no -I: a second context taken");
		(void)stop();
		(void)close(logfd);
	}
	if (mfd != -1)
		(void)close(mfd);
	if (d2 != -1)
		(void)close(d2);
	(void)close(d);
}

/*
 * The screen's role takes i915's native context alone (decision 19):
 * this vmm-gfx carries Venus until Mesa leaves it, and the screen never
 * reaches it.  A Venus context, as its first or after the native one,
 * is refused with nothing called; a screen's vmm-gfx started on Venus
 * does not start at all.
 */
static void
test_screen_venus(void)
{
	uint32_t	n;
	int		ws;

	printf("--- the screen's role: native context alone ---\n");
	fake_reset();
	frames = imports = 1;
	if (start(NULL, 0) != 0 || !hello(VGPU_CAPSET_DRM, NULL)) {
		frames = imports = 0;
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	frames = imports = 0;
	n = vf->ncalls;
	CHECK(ctx_create(H0, VGPU_CAPSET_VENUS, "venus") ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vf->ncalls == n &&
	    strstr(log_text(), "native context's alone") != NULL,
	    "a Venus context as the screen's first: refused, no call, said");
	CHECK(ctx_create(H1, VGPU_CAPSET_DRM, "screen") ==
	    VGPU_RESP_OK_NODATA, "then i915's native context: taken");
	n = vf->ncalls;
	CHECK(ctx_create(H2, VGPU_CAPSET_VENUS, "venus") ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vf->ncalls == n,
	    "a Venus context beside it: refused, no call");
	CHECK(ended(stop(), 0), "it ends 0 when the VMM hangs up");
	(void)close(logfd);

	fake_reset();
	frames = imports = 1;
	gpath = VGPU_CAPSET_VENUS;
	ws = start(NULL, 0) == 0 ? stop() : -1;
	frames = imports = 0;
	gpath = VGPU_CAPSET_DRM;
	CHECK(ended(ws, 1) && vf->ncalls == 0 &&
	    strstr(log_text(), "serves native context alone") != NULL,
	    "a screen's vmm-gfx on Venus: it does not start, nothing "
	    "called, said");
	(void)close(logfd);
}

/* A descriptor sent to vmm-gfx's end fails at the sender. */
static void
test_rights(void)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	uint8_t		 b = 0;
	int		 sv[2], off = 0, fd = 0;
	ssize_t		 n;

	printf("--- vmm-gfx's end takes no descriptor ---\n");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    setsockopt(sv[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)) != 0) {
		printf("SKIP: no SO_PASSRIGHTS on this kernel (6.16)\n");
		return;
	}
	iov.iov_base = &b;
	iov.iov_len = 1;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	n = sendmsg(sv[0], &mh, MSG_DONTWAIT);
	CHECK(n == -1, "a descriptor to its end: refused at the sender");
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* The probe: LMEM, or no one render node, ends it before CAPSET. */
static void
test_probe(void)
{
	uint8_t	b[64];
	int	fd;

	printf("--- the probe ---\n");
	fake_reset();
	vf->lmem = 1;
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_DRM, NULL) && recv_msg(b, sizeof(b),
		    1000, &fd) <= 0 && ended(stop(), 1) &&
		    strstr(log_text(), "LMEM") != NULL && vf->ncalls == 0,
		    "a GPU with LMEM: refused before virglrenderer, no CAPSET");
		(void)close(logfd);
	}
	fake_reset();
	vf->node = -1;
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_DRM, NULL) && ended(stop(), 1),
		    "a root without its one render node: no CAPSET");
		(void)close(logfd);
	}
	fake_reset();
	if (start(NULL, 0) == 0) {
		CHECK(!hello(VGPU_CAPSET_VENUS, NULL) && ended(stop(), 1),
		    "HELLO of another capset than -G's: no CAPSET");
		(void)close(logfd);
	}
}

/* seccomp(2) refused to the server: it cannot install its list. */
static void
no_seccomp(void)
{
	static const int	deny[] = { SYS_seccomp };

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_install_deny(deny, 1, SECCOMP_RET_ERRNO | EPERM) != 0)
		_exit(125);
}

static void
test_list_first(void)
{
	printf("--- no CAPSET without the list ---\n");
	fake_reset();
	if (start(no_seccomp, 0) != 0) {
		printf("  FAIL: the server would not start\n");
		tests_run++;
		return;
	}
	CHECK(!hello(VGPU_CAPSET_DRM, NULL) && ended(stop(), 1) &&
	    strstr(log_text(), "seccomp") != NULL,
	    "a list that cannot go in: no CAPSET, it ends 1");
	(void)close(logfd);
}

#ifndef SWM_GFX_CENSUS
static int	waker[2];

static void *
off_list_thread(void *arg)
{
	uint8_t	b;

	(void)arg;
	if (read(waker[0], &b, 1) == 1)
		(void)syscall(SYS_getppid);
	return (NULL);
}

/* A child under the list makes one call: how it ended. */
static int
under_list(uint64_t ioc, int thread, uint32_t capset)
{
	pthread_t	t;
	pid_t		pid;
	int		ws;
	uint8_t		b = 1;

	fflush(stdout);
	if (pipe(waker) != 0 || (pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if (thread && pthread_create(&t, NULL, off_list_thread,
		    NULL) != 0)
			_exit(124);
		if (gfx_seccomp_install(capset, 0) != 0)
			_exit(125);
		if (thread) {
			(void)write(waker[1], &b, 1);
			(void)pthread_join(t, NULL);
		} else if (ioc != 0)
			(void)syscall(SYS_ioctl, -1, ioc, 0);
		else
			(void)syscall(SYS_getppid);
		_exit(0);
	}
	(void)close(waker[0]);
	(void)close(waker[1]);
	if (waitpid(pid, &ws, 0) != pid)
		return (-1);
	return (ws);
}

static int
killed(int ws)
{
	return (ws != -1 && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGSYS);
}

/*
 * A child under the screen's list (screen 1) or a VM's makes one call,
 * nr with arguments a and b: 0 when it failed EPERM and the child lives
 * on to say so, 1 when it did not, or how it ended.
 */
static int
under_screen(long nr, long a, long b, int screen)
{
	pid_t	pid;
	int	ws;

	fflush(stdout);
	if ((pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if (gfx_seccomp_install(VGPU_CAPSET_DRM, screen) != 0)
			_exit(125);
		errno = 0;
		_exit(syscall(nr, a, b, 0, 0, 0, 0) == -1 && errno == EPERM ?
		    0 : 1);
	}
	if (waitpid(pid, &ws, 0) != pid)
		return (-1);
	return (ws);
}
#endif

/* The list: a call off it kills the process, from any thread. */
static void
test_list(void)
{
	static const struct {
		uint64_t	 req;
		const char	*name;
	} never[] = {
		{ DRM_IOCTL_I915_PERF_OPEN, "i915's perf open" },
		{ DRM_IOCTL_GEM_OPEN, "GEM open" },
		{ DRM_IOCTL_GEM_FLINK, "flink" },
		{ DRM_IOCTL_SET_MASTER, "set master" },
		{ DRM_IOCTL_MODE_GETRESOURCES, "a mode-setting request" },
		{ DRM_IOCTL_MODE_SETCRTC, "a modeset" },
	};
	char	name[128];
	size_t	i;

	printf("--- the list ---\n");
#ifdef SWM_GFX_CENSUS
	printf("SKIP: the census build logs, it does not kill\n");
	(void)never;
	(void)name;
	(void)i;
#else
	CHECK(killed(under_list(0, 0, VGPU_CAPSET_DRM)),
	    "a call off the list kills the process");
	CHECK(killed(under_list(0, 1, VGPU_CAPSET_DRM)),
	    "a call off the list from another thread kills the process");
	CHECK(killed(under_list(0, 0, VGPU_CAPSET_VENUS)),
	    "Venus's list: a call off it kills the process");
	for (i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
		(void)snprintf(name, sizeof(name), "%s: kills, never listed "
		    "on either path", never[i].name);
		CHECK(killed(under_list(GFX_IOC(never[i].req), 0,
		    VGPU_CAPSET_DRM)) &&
		    killed(under_list(GFX_IOC(never[i].req), 0,
		    VGPU_CAPSET_VENUS)), name);
	}
	CHECK(ended(under_list(GFX_IOC(DRM_IOCTL_GEM_CLOSE), 0,
	    VGPU_CAPSET_DRM), 0),
	    "a listed ioctl, as musl passes it: let through (EBADF)");
#endif
}

/*
 * The screen's refusals (doc/design-gfx-all-vm.md, decision 11): its
 * vmm-gfx keeps CAP_SYS_NICE, so every call outside the GPU drivers that
 * tests it fails EPERM under its list, aimed at itself or at another
 * process, and the process lives; a VM's vmm-gfx is killed for the same.
 */
static void
test_screen_refused(void)
{
	static const struct {
		long		 nr;
		long		 a, b;
		const char	*name;
	} calls[] = {
		{ SYS_setpriority, PRIO_PROCESS, 0, "setpriority, itself" },
		{ SYS_setpriority, PRIO_PROCESS, 1, "setpriority, another" },
		{ SYS_sched_setscheduler, 0, SCHED_FIFO, "SCHED_FIFO" },
		{ SYS_sched_setparam, 1, 0, "sched_setparam" },
		{ SYS_sched_setattr, 0, 0, "sched_setattr" },
		{ SYS_sched_setaffinity, 1, 8, "sched_setaffinity" },
		{ SYS_ioprio_set, 1, 0, "ioprio_set" },
		{ SYS_mbind, 0, 0, "mbind" },
		{ SYS_set_mempolicy, 0, 0, "set_mempolicy" },
		{ 450, 0, 0, "set_mempolicy_home_node" },
		{ SYS_migrate_pages, 1, 0, "migrate_pages" },
		{ SYS_move_pages, 1, 0, "move_pages" },
		{ SYS_process_madvise, 0, 0, "process_madvise" },
		{ SYS_io_setup, 1, 0, "io_setup" },
		{ SYS_io_uring_setup, 1, 0, "io_uring_setup" },
		{ SYS_pidfd_open, 1, 0, "pidfd_open" },
	};
	char	name[128];
	size_t	i;

	printf("--- the screen's refusals ---\n");
#ifdef SWM_GFX_CENSUS
	printf("SKIP: the census build logs, it does not refuse\n");
	(void)calls;
	(void)name;
	(void)i;
#else
	for (i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
		(void)snprintf(name, sizeof(name), "%s: EPERM, the screen's "
		    "vmm-gfx alive", calls[i].name);
		CHECK(ended(under_screen(calls[i].nr, calls[i].a, calls[i].b,
		    1), 0), name);
	}
	CHECK(killed(under_screen(SYS_setpriority, PRIO_PROCESS, 0, 0)) &&
	    killed(under_screen(SYS_pidfd_open, 1, 0, 0)),
	    "a VM's vmm-gfx: the same calls kill it");
	CHECK(killed(under_screen(SYS_getppid, 0, 0, 1)),
	    "the screen's list: a call off it still kills");
#endif
}

int
main(void)
{
	unsetenv("LD_PRELOAD");
	setvbuf(stdout, NULL, _IOLBF, 0);
	(void)signal(SIGPIPE, SIG_IGN);
	vf = mmap(NULL, sizeof(*vf), PROT_READ | PROT_WRITE, MAP_SHARED |
	    MAP_ANONYMOUS, -1, 0);
	if (vf == MAP_FAILED) {
		perror("mmap");
		return (1);
	}
	printf("=== test_vgfx ===\n");
	test_order();
	test_never();
	test_tombstones();
	test_submit();
	test_device_fence();
	test_ctx_end();
	test_bounds();
	test_storm();
	test_map();
	test_venus();
	test_venus_fds();
	test_venus_probe();
	test_export();
	test_mapx();
	test_export_venus();
	test_export_bad();
	test_export_order();
	test_import();
	test_screen_venus();
	test_rights();
	test_probe();
	test_list_first();
	test_list();
	test_screen_refused();
	printf("\n--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed != tests_run);
}
