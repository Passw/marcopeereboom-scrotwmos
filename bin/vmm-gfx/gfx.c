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
 * gfx -- vmm-gfx's server (doc/design-vmm-gfx.md, "Serving the wire"):
 * the wire of vmm/vgpu_wire.h on one side, virglrenderer's public API on
 * the other.  It never sees a virtqueue, a guest address or guest RAM:
 * what comes is ids, sizes and command bytes the VMM copied.
 *
 * One message is read at a time, checked with vgw_check, and run to its
 * end before the next is read, so every message is done in the order
 * sent.  The VMM's handle is virglrenderer's context id, and the guest's
 * resource id is virglrenderer's: one vmm-gfx serves one VM.
 *
 * Ids it does not know.  A REPLY that is not OK leaves what the VMM sent
 * of that context or blob before it read the REPLY on the socket.  So a
 * context or blob refused, or a context destroyed, is kept as a
 * tombstone: a message naming one is dropped, and a FENCE on one is
 * signaled at once.  A CTX_CREATE of the same slot, or a BLOB_CREATE or
 * RES_UNREF of the same id, clears it.  Only a message that fails
 * vgw_check, or names an id never named, ends the server: that is a
 * broken VMM (decision 7).  Blob tombstones are bounded as the wire says:
 * one older than VGW_HOLD_MAX creates can no longer be named, and those
 * go when the table of them fills.
 *
 * Fences.  virglrenderer calls fence_cb from its own threads, one for
 * each native-context timeline.  It never blocks: under the mutex it
 * keeps the latest fence of its (context, ring), and writes a byte to a
 * non-blocking pipe, whose being full already means a wake.  The main
 * loop takes the changed entries under the mutex and sends one
 * FENCE_SIGNALED for each; only it writes the socket.  Every fence is
 * MERGEABLE, so one FENCE_SIGNALED stands for its timeline up to it, as
 * the wire's own rule is.  The device's timeline is not virglrenderer's
 * (without OpenGL it has none): its FENCE is signaled when read, every
 * earlier message being done.
 */

#include "bin/vmm-gfx/gfx.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"		/* VGPU_RESP_*, VGPU_BLOB_FLAG_* */

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <virglrenderer.h>

#ifndef MADV_POPULATE_WRITE
/* Linux 5.14, asm-generic/mman-common.h. */
#define MADV_POPULATE_WRITE	23
#endif

#define GFX_BLOB_HASH	(4 * VGW_BLOBS_MAX)	/* live and tombstones, half */
#define GFX_TOMB_MAX	VGW_BLOBS_MAX
#define GFX_PAGE	4096ULL
/* virglrenderer's own log lines said, at most: a guest steers them. */
#define GFX_VIRGL_LINES	64
/*
 * The callbacks' version: 3 has write_context_fence.  4 adds only
 * get_egl_display, of OpenGL, which vmm-gfx never starts.
 */
#define GFX_VIRGL_CBS	3

_Static_assert((GFX_BLOB_HASH & (GFX_BLOB_HASH - 1)) == 0,
    "the blob table is not a power of two");
_Static_assert(GFX_TOMB_MAX > VGW_HOLD_MAX,
    "a full tombstone table must hold some old enough to go");

/* What the server counted; said in its last line. */
struct gfx_stats {
	uint64_t	msgs;
	uint64_t	refused;	/* a CTX_CREATE or BLOB_CREATE not OK */
	uint64_t	dropped;	/* a message naming a tombstone */
	uint64_t	submit_dropped;	/* a SUBMIT not put together whole */
	uint64_t	submit_failed;	/* virglrenderer refused it */
	uint64_t	fence_failed;	/* no fence made: signaled at once */
	uint64_t	maps;		/* MAP_REPLY with a descriptor */
};

struct gfx_ctx {
	uint32_t	handle;		/* the VMM's; 0 a free slot */
	int		live;		/* else a tombstone */
	uint64_t	sent[VGW_RINGS];	/* each ring's last FENCE */
	uint64_t	signaled[VGW_RINGS];
};

struct gfx_blob {
	uint32_t	id;		/* 0 a free slot */
	int		live;		/* else a tombstone */
	uint64_t	size;		/* live: BLOB_CREATE's */
	uint64_t	creates;	/* tombstone: g.creates when made */
};

/* One changed entry of the fence table, as the main loop takes it. */
struct gfx_fence {
	uint32_t	slot;
	uint32_t	ring;
	uint32_t	handle;
	uint64_t	fence;
};

static struct {
	int		 fd;
	int		 wake[2];
	int		 ready;		/* HELLO done */
	uint32_t	 capset;
	const char	*name;
	struct gfx_stats st;

	struct gfx_ctx	 ctx[VGW_CTX_MAX];
	struct gfx_blob	 blob[GFX_BLOB_HASH];
	uint32_t	 nlive;
	uint32_t	 ntomb;
	uint64_t	 creates;	/* every CTX_CREATE and BLOB_CREATE */

	/* SUBMIT's pieces: one put together at a time. */
	uint32_t	 s_ctx;
	uint32_t	 s_total;
	uint32_t	 s_next;	/* 0: none begun */
	int		 s_bad;		/* begun with a total not served */

	/* The fence table, written by virglrenderer's threads, under fmtx. */
	uint32_t	 fhandle[VGW_CTX_MAX][VGW_RINGS];
	uint64_t	 flatest[VGW_CTX_MAX][VGW_RINGS];
	uint64_t	 fchanged[VGW_CTX_MAX];	/* a bit a ring */
} g;

static pthread_mutex_t	fmtx = PTHREAD_MUTEX_INITIALIZER;

/* SUBMIT_3D's bytes, 8-byte aligned, as some renderers ask. */
static uint64_t		sbuf[VGW_SUBMIT_MAX / sizeof(uint64_t)];
static struct gfx_fence	fpend[VGW_CTX_MAX * VGW_RINGS];

void
gfx_log(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	/* One line whole: virglrenderer's threads log too (virgl_log_cb). */
	flockfile(stderr);
	(void)fprintf(stderr, "vmm-gfx %s: ", g.name != NULL ? g.name : "-");
	(void)vfprintf(stderr, fmt, ap);
	(void)fputc('\n', stderr);
	funlockfile(stderr);
	va_end(ap);
}

/* One message whole, or -1: the VMM hung up. */
static int
send_msg(const void *buf, size_t len)
{
	ssize_t	n;

	do {
		n = write(g.fd, buf, len);
	} while (n == -1 && errno == EINTR);
	return (n == (ssize_t)len ? 0 : -1);
}

static int
reply(uint64_t seq, uint32_t code)
{
	struct vgw_reply	r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	return (send_msg(&r, sizeof(r)));
}

static int
signal_fence(uint32_t ctx, uint32_t ring, uint64_t fence)
{
	struct vgw_fence	f;

	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE_SIGNALED;
	f.hdr.len = sizeof(f);
	f.ctx = ctx;
	f.ring = ring;
	f.fence = fence;
	return (send_msg(&f, sizeof(f)));
}

/* A MAP_REPLY, with fd beside it when the code is OK. */
static int
map_reply(uint64_t seq, uint32_t code, uint32_t cache, uint64_t size,
    int fd)
{
	struct vgw_map_reply	 r;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t			 n;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	if (code != VGPU_RESP_OK_NODATA)
		return (send_msg(&r, sizeof(r)));
	r.cache = cache;
	r.size = size;
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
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
	do {
		n = sendmsg(g.fd, &mh, 0);
	} while (n == -1 && errno == EINTR);
	return (n == (ssize_t)sizeof(r) ? 0 : -1);
}

/* The slot of a context named by handle, live or a tombstone; NULL none. */
static struct gfx_ctx *
ctx_find(uint32_t handle)
{
	struct gfx_ctx	*c = &g.ctx[handle % VGW_CTX_MAX];

	if (handle == 0 || c->handle != handle)
		return (NULL);
	return (c);
}

static uint32_t
blob_hash(uint32_t id)
{
	return (vgw_bidx_home(id, GFX_BLOB_HASH - 1));
}

/* id's blob, live or a tombstone, and its slot in *at; NULL none. */
static struct gfx_blob *
blob_find(uint32_t id, uint32_t *at)
{
	uint64_t	i;

	if (id == 0)
		return (NULL);
	for (i = blob_hash(id); g.blob[i].id != 0;
	    i = (i + 1) & (GFX_BLOB_HASH - 1))
		if (g.blob[i].id == id) {
			if (at != NULL)
				*at = i;
			return (&g.blob[i]);
		}
	return (NULL);
}

/*
 * The blob at slot at goes; the table closes the gap behind it, no
 * marker left (vmm/vgpu_wire.h, vgw_bidx_fills).
 */
static void
blob_del(uint32_t at)
{
	uint32_t	i, j, h;

	if (g.blob[at].live)
		g.nlive--;
	else
		g.ntomb--;
	for (i = at, j = at;;) {
		j = (j + 1) & (GFX_BLOB_HASH - 1);
		if (g.blob[j].id == 0)
			break;
		h = blob_hash(g.blob[j].id);
		if (vgw_bidx_fills(i, j, h)) {
			g.blob[i] = g.blob[j];
			i = j;
		}
	}
	memset(&g.blob[i], 0, sizeof(g.blob[i]));
}

/*
 * Tombstones the VMM can no longer name go: each made more than
 * VGW_HOLD_MAX creates ago.  A slot is looked at again after a gap
 * closes into it, so none is passed over.
 */
static void
tomb_purge(void)
{
	uint64_t	i;

	for (i = 0; i < GFX_BLOB_HASH; ) {
		if (g.blob[i].id != 0 && !g.blob[i].live &&
		    g.creates - g.blob[i].creates > VGW_HOLD_MAX)
			blob_del(i);
		else
			i++;
	}
}

/* A new entry for id, which is in no slot. */
static struct gfx_blob *
blob_add(uint32_t id, int live)
{
	uint64_t	i;

	if (!live && g.ntomb == GFX_TOMB_MAX)
		tomb_purge();
	for (i = blob_hash(id); g.blob[i].id != 0;
	    i = (i + 1) & (GFX_BLOB_HASH - 1))
		;
	memset(&g.blob[i], 0, sizeof(g.blob[i]));
	g.blob[i].id = id;
	g.blob[i].live = live;
	g.blob[i].creates = g.creates;
	if (live)
		g.nlive++;
	else
		g.ntomb++;
	return (&g.blob[i]);
}

/*
 * The fence callback, on virglrenderer's threads (and on the main one,
 * inside a call of its own).  The latest fence of the timeline kept, a
 * wake written; nothing here waits but for the mutex.
 */
static void
fence_cb(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
	uint32_t	s = ctx % VGW_CTX_MAX;
	uint8_t		b = 0;
	int		changed = 0;

	(void)cookie;
	if (ring >= VGW_RINGS)
		return;
	pthread_mutex_lock(&fmtx);
	if (g.fhandle[s][ring] != ctx || g.flatest[s][ring] < fence) {
		g.fhandle[s][ring] = ctx;
		g.flatest[s][ring] = fence;
		g.fchanged[s] |= 1ULL << ring;
		changed = 1;
	}
	pthread_mutex_unlock(&fmtx);
	if (changed)
		(void)write(g.wake[1], &b, 1);
}

/* A context's slot leaves the fence table: its timelines are gone. */
static void
fence_forget(uint32_t slot)
{
	pthread_mutex_lock(&fmtx);
	memset(g.fhandle[slot], 0, sizeof(g.fhandle[slot]));
	memset(g.flatest[slot], 0, sizeof(g.flatest[slot]));
	g.fchanged[slot] = 0;
	pthread_mutex_unlock(&fmtx);
}

/* Each timeline's fence, up to fence; its last FENCE when fence is 0. */
static int
ctx_signal(struct gfx_ctx *c, uint32_t ring, uint64_t fence)
{
	if (fence == 0)
		fence = c->sent[ring];
	if (fence <= c->signaled[ring] || fence > c->sent[ring])
		return (0);
	c->signaled[ring] = fence;
	return (signal_fence(c->handle, ring, fence));
}

int
gfx_wake(void)
{
	struct gfx_ctx	*c;
	uint8_t		 b[64];
	uint64_t	 m;
	size_t		 n = 0, i;
	uint32_t	 s, r;

	while (read(g.wake[0], b, sizeof(b)) > 0)
		;
	pthread_mutex_lock(&fmtx);
	for (s = 0; s < VGW_CTX_MAX; s++) {
		for (m = g.fchanged[s]; m != 0; m &= m - 1) {
			r = (uint32_t)__builtin_ctzll(m);
			fpend[n].slot = s;
			fpend[n].ring = r;
			fpend[n].handle = g.fhandle[s][r];
			fpend[n].fence = g.flatest[s][r];
			n++;
		}
		g.fchanged[s] = 0;
	}
	pthread_mutex_unlock(&fmtx);
	for (i = 0; i < n; i++) {
		c = &g.ctx[fpend[i].slot];
		if (!c->live || c->handle != fpend[i].handle)
			continue;
		if (ctx_signal(c, fpend[i].ring, fpend[i].fence) != 0)
			return (-1);
	}
	return (0);
}

/*
 * virglrenderer's log, each line under vmm-gfx's own prefix, its errors
 * alone, as its own logger has them in a release build (virgl_util.c).
 * They are mostly of the guest's requests, as many as the guest likes:
 * the first GFX_VIRGL_LINES are said, and then that no more will be.
 */
static void
virgl_log_cb(enum virgl_log_level_flags level, const char *msg, void *arg)
{
	static uint64_t	said;
	size_t		n = strlen(msg);
	uint64_t	i;

	(void)arg;
	if (level < VIRGL_LOG_LEVEL_ERROR)
		return;
	/* Its threads log too. */
	if ((i = __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED)) >
	    GFX_VIRGL_LINES)
		return;
	if (i == GFX_VIRGL_LINES) {
		gfx_log("virglrenderer: no more of its lines are said");
		return;
	}
	while (n > 0 && msg[n - 1] == '\n')
		n--;
	gfx_log("virglrenderer: %.*s", (int)n, msg);
}

/* The render node for each DRM file virglrenderer opens. */
static int
drm_fd_cb(void *cookie)
{
	(void)cookie;
	return (gfx_node_open());
}

static struct virgl_renderer_callbacks gfx_cbs = {
	.version = GFX_VIRGL_CBS,
	.get_drm_fd = drm_fd_cb,
	.write_context_fence = fence_cb,
};

/*
 * HELLO: the path proved, then virglrenderer, then the list, and only
 * then CAPSET: a CAPSET at the VMM proves the list is in, and no thread
 * vmm-gfx made runs without it (TSYNC).  -1 ends the server, with no
 * CAPSET: the VMM falls through to the no-GPU device.
 */
static int
hello(const uint8_t *buf)
{
	struct vgw_hello	h;
	struct vgw_capset	c;
	uint8_t			out[sizeof(c) + VGW_CAPSET_MAX];
	uint32_t		ver = 0, size = 0;
	int			fd, lmem;

	memcpy(&h, buf, sizeof(h));
	if (h.version != VGW_VERSION || h.capset != g.capset) {
		gfx_log("HELLO of wire %u capset %u, not %u and %u",
		    h.version, h.capset, VGW_VERSION, g.capset);
		return (-1);
	}
	if (gfx_node_find() != 0)
		return (-1);
	if ((fd = gfx_node_open()) == -1) {
		gfx_log("the render node: %s", strerror(errno));
		return (-1);
	}
	lmem = gfx_node_lmem(fd);
	(void)close(fd);
	if (lmem != 0) {
		gfx_log("%s", lmem > 0 ? "the GPU has memory of its own "
		    "(LMEM): no 3D path on it" : "the GPU's memory regions "
		    "cannot be read");
		return (-1);
	}
	virgl_set_log_callback(virgl_log_cb, NULL, NULL);
	if (virgl_renderer_init(NULL, VIRGL_RENDERER_NO_VIRGL |
	    VIRGL_RENDERER_DRM | VIRGL_RENDERER_ASYNC_FENCE_CB,
	    &gfx_cbs) != 0) {
		gfx_log("virglrenderer would not start on the render node");
		return (-1);
	}
	virgl_renderer_get_cap_set(g.capset, &ver, &size);
	if (size == 0 || size > VGW_CAPSET_MAX) {
		gfx_log("capset %u of %u bytes", g.capset, size);
		return (-1);
	}
	memset(out, 0, sizeof(out));
	virgl_renderer_fill_caps(g.capset, ver, out + sizeof(c));
	if (gfx_seccomp_install(g.capset) != 0)
		return (-1);
	memset(&c, 0, sizeof(c));
	c.hdr.type = VGW_CAPSET;
	c.hdr.len = sizeof(c) + size;
	c.id = g.capset;
	c.version = ver;
	c.size = size;
	memcpy(out, &c, sizeof(c));
	g.ready = 1;
	return (send_msg(out, sizeof(c) + size));
}

static int
ctx_create(const uint8_t *buf)
{
	struct vgw_ctx_create	 m;
	struct gfx_ctx		*c;
	int			 rv;

	memcpy(&m, buf, sizeof(m));
	c = &g.ctx[m.ctx % VGW_CTX_MAX];
	if (m.ctx == 0 || c->handle == m.ctx || (c->handle != 0 && c->live)) {
		gfx_log("CTX_CREATE of a handle named before, or of a live "
		    "context's slot");
		return (-1);
	}
	g.creates++;
	fence_forget(m.ctx % VGW_CTX_MAX);
	memset(c, 0, sizeof(*c));
	c->handle = m.ctx;
	if (m.capset != g.capset || m.nlen > VGW_NAME_MAX) {
		g.st.refused++;
		return (reply(m.hdr.seq, VGPU_RESP_ERR_INVALID_PARAMETER));
	}
	rv = virgl_renderer_context_create_with_flags(m.ctx, m.capset,
	    m.nlen, m.name);
	if (rv != 0) {
		g.st.refused++;
		return (reply(m.hdr.seq, rv == ENOMEM ?
		    VGPU_RESP_ERR_OUT_OF_MEMORY : VGPU_RESP_ERR_UNSPEC));
	}
	c->live = 1;
	return (reply(m.hdr.seq, VGPU_RESP_OK_NODATA));
}

/* A context's end: every FENCE still waiting on it signaled. */
static int
ctx_end(struct gfx_ctx *c)
{
	uint32_t	r;

	virgl_renderer_context_destroy(c->handle);
	fence_forget(c->handle % VGW_CTX_MAX);
	c->live = 0;
	for (r = 0; r < VGW_RINGS; r++)
		if (ctx_signal(c, r, 0) != 0)
			return (-1);
	return (0);
}

static int
ctx_destroy(const uint8_t *buf)
{
	struct vgw_ctx_destroy	 m;
	struct gfx_ctx		*c;

	memcpy(&m, buf, sizeof(m));
	if ((c = ctx_find(m.ctx)) == NULL) {
		gfx_log("CTX_DESTROY of a context never named");
		return (-1);
	}
	if (!c->live) {
		g.st.dropped++;
		return (0);
	}
	return (ctx_end(c));
}

static int
ctx_res(const uint8_t *buf)
{
	struct vgw_ctx_res	 m;
	struct gfx_ctx		*c;
	struct gfx_blob		*b;

	memcpy(&m, buf, sizeof(m));
	if ((c = ctx_find(m.ctx)) == NULL || (b = blob_find(m.res, NULL)) ==
	    NULL) {
		gfx_log("CTX_RES of a context or blob never named");
		return (-1);
	}
	if (!c->live || !b->live) {
		g.st.dropped++;
		return (0);
	}
	if (m.attach)
		virgl_renderer_ctx_attach_resource((int)m.ctx, (int)m.res);
	else
		virgl_renderer_ctx_detach_resource((int)m.ctx, (int)m.res);
	return (0);
}

/*
 * BLOB_CREATE: memory the host's GPU code makes (HOST3D), no entries:
 * vmm-gfx never gets guest RAM (Rule 1).  The size is checked here too,
 * against the wire's bound.  A refusal leaves a tombstone of the id.
 */
static int
blob_create(const uint8_t *buf)
{
	struct virgl_renderer_resource_create_blob_args	 a;
	struct vgw_blob_create				 m;
	struct gfx_ctx					*c;
	struct gfx_blob					*b;
	uint32_t					 at, code;
	int						 rv;

	memcpy(&m, buf, sizeof(m));
	if ((c = ctx_find(m.ctx)) == NULL || m.res == 0) {
		gfx_log("BLOB_CREATE in a context never named, or of id 0");
		return (-1);
	}
	if ((b = blob_find(m.res, &at)) != NULL) {
		if (b->live) {
			gfx_log("BLOB_CREATE of a live blob's id");
			return (-1);
		}
		blob_del(at);
	}
	g.creates++;
	code = VGPU_RESP_OK_NODATA;
	if (!c->live || g.nlive == VGW_BLOBS_MAX)
		code = c->live ? VGPU_RESP_ERR_OUT_OF_MEMORY :
		    VGPU_RESP_ERR_UNSPEC;
	else if (m.size < GFX_PAGE || m.size > VGW_BLOB_MAX ||
	    m.size % GFX_PAGE != 0 || (m.flags & ~(VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE)) != 0)
		code = VGPU_RESP_ERR_INVALID_PARAMETER;
	else {
		memset(&a, 0, sizeof(a));
		a.res_handle = m.res;
		a.ctx_id = m.ctx;
		a.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
		a.blob_flags = m.flags;
		a.blob_id = m.blob_id;
		a.size = m.size;
		if ((rv = virgl_renderer_resource_create_blob(&a)) != 0)
			code = rv == -ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
			    VGPU_RESP_ERR_UNSPEC;
	}
	b = blob_add(m.res, code == VGPU_RESP_OK_NODATA);
	if (code != VGPU_RESP_OK_NODATA)
		g.st.refused++;
	else
		b->size = m.size;
	return (reply(m.hdr.seq, code));
}

static int
res_unref(const uint8_t *buf)
{
	struct vgw_res_unref	 m;
	struct gfx_blob		*b;
	uint32_t		 at;

	memcpy(&m, buf, sizeof(m));
	if ((b = blob_find(m.res, &at)) == NULL) {
		gfx_log("RES_UNREF of a blob never named");
		return (-1);
	}
	if (b->live)
		virgl_renderer_resource_unref(m.res);
	else
		g.st.dropped++;
	blob_del(at);
	return (0);
}

/*
 * SUBMIT: the pieces of one SUBMIT_3D, in order, put together; at the
 * last, the whole to virglrenderer, which takes 4-byte words.  A piece
 * out of order, past its total, or of another context drops what was
 * begun; a total that is not whole words, or past the bound, is dropped
 * at its last piece.  Each drop is counted; the guest's fence, a message
 * of its own, still signals.
 */
static int
submit(const uint8_t *buf)
{
	struct vgw_submit	 m;
	struct gfx_ctx		*c;
	int			 rv;

	memcpy(&m, buf, sizeof(m));
	if ((c = ctx_find(m.ctx)) == NULL) {
		gfx_log("SUBMIT in a context never named");
		return (-1);
	}
	if (!c->live) {
		g.st.dropped++;
		return (0);
	}
	if (g.s_next != 0 && (m.off != g.s_next || m.ctx != g.s_ctx ||
	    m.total != g.s_total)) {
		g.st.submit_dropped++;
		g.s_next = 0;
	}
	if (g.s_next == 0) {
		/* The rest of one dropped: counted with it. */
		if (m.off != 0)
			return (0);
		g.s_ctx = m.ctx;
		g.s_total = m.total;
		g.s_bad = m.total == 0 || m.total > VGW_SUBMIT_MAX ||
		    m.total % sizeof(uint32_t) != 0;
	}
	if (m.off > m.total || m.size > m.total - m.off) {
		g.st.submit_dropped++;
		g.s_next = 0;
		return (0);
	}
	if (!g.s_bad)
		memcpy((uint8_t *)sbuf + m.off, buf + sizeof(m), m.size);
	g.s_next = m.off + m.size;
	if (g.s_next != m.total)
		return (0);
	g.s_next = 0;
	if (g.s_bad) {
		g.st.submit_dropped++;
		return (0);
	}
	rv = virgl_renderer_submit_cmd(sbuf, (int)m.ctx,
	    (int)(m.total / sizeof(uint32_t)));
	if (rv != 0)
		g.st.submit_failed++;
	return (0);
}

/*
 * FENCE: on the device's timeline, signaled now; on a context's ring, a
 * MERGEABLE fence of virglrenderer's, signaled by fence_cb.  One it
 * would not make, or one on a tombstone, is signaled at once.
 */
static int
fence(const uint8_t *buf)
{
	struct vgw_fence	 m;
	struct gfx_ctx		*c;

	memcpy(&m, buf, sizeof(m));
	if (m.ctx == 0 && m.ring == VGW_RING_DEVICE)
		return (signal_fence(0, VGW_RING_DEVICE, m.fence));
	if ((c = ctx_find(m.ctx)) == NULL || m.ring >= VGW_RINGS) {
		gfx_log("FENCE on a context never named, or past its rings");
		return (-1);
	}
	if (!c->live) {
		g.st.dropped++;
		return (signal_fence(m.ctx, m.ring, m.fence));
	}
	if (m.fence > c->sent[m.ring])
		c->sent[m.ring] = m.fence;
	if (virgl_renderer_context_create_fence(m.ctx,
	    VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, m.ring, m.fence) != 0) {
		g.st.fence_failed++;
		return (ctx_signal(c, m.ring, m.fence));
	}
	return (0);
}

/*
 * MAP: the blob's descriptor, a memfd or a dma-buf, and its cache type.
 * Its pages are faulted in here first, so each is charged to vmm-gfx's
 * cgroup, never the session's: the first task to touch a page is charged
 * for it.  A blob of another kind (an opaque handle), one refused, or a
 * size not the one kept is answered with an error and no descriptor.
 */
static int
map(const uint8_t *buf)
{
	struct vgw_map	 m;
	struct gfx_blob	*b;
	void		*p;
	uint32_t	 type = 0, info = 0, code;
	int		 fd = -1, rv;

	memcpy(&m, buf, sizeof(m));
	if ((b = blob_find(m.res, NULL)) == NULL) {
		gfx_log("MAP of a blob never named");
		return (-1);
	}
	if (!b->live) {
		g.st.dropped++;
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0, -1));
	}
	if (m.size != b->size)
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_INVALID_PARAMETER,
		    0, 0, -1));
	if (virgl_renderer_resource_get_map_info(m.res, &info) != 0 ||
	    (info & VIRGL_RENDERER_MAP_CACHE_MASK) < VGW_CACHE_CACHED ||
	    (info & VIRGL_RENDERER_MAP_CACHE_MASK) > VGW_CACHE_WC ||
	    virgl_renderer_resource_export_blob(m.res, &type, &fd) != 0)
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0, -1));
	if (type != VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF &&
	    type != VIRGL_RENDERER_BLOB_FD_TYPE_SHM) {
		(void)close(fd);
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0, -1));
	}
	/*
	 * A mapping whose pages cannot be faulted in this way (one of PFNs,
	 * as a udmabuf's or a GPU's own memory is) is refused with them.
	 */
	p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED || madvise(p, b->size, MADV_POPULATE_WRITE) != 0) {
		code = errno == ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
		    VGPU_RESP_ERR_UNSPEC;
		if (p != MAP_FAILED)
			(void)munmap(p, b->size);
		(void)close(fd);
		return (map_reply(m.hdr.seq, code, 0, 0, -1));
	}
	(void)munmap(p, b->size);
	rv = map_reply(m.hdr.seq, VGPU_RESP_OK_NODATA,
	    info & VIRGL_RENDERER_MAP_CACHE_MASK, b->size, fd);
	(void)close(fd);
	if (rv == 0)
		g.st.maps++;
	return (rv);
}

int
gfx_msg(const uint8_t *buf, size_t n)
{
	uint32_t	type;

	if (n >= VGW_READ_GFX || (type = vgw_check(buf, n)) == 0) {
		gfx_log("a message not its type's length");
		return (-1);
	}
	g.st.msgs++;
	if (!g.ready) {
		if (type == VGW_HELLO)
			return (hello(buf));
		gfx_log("a message before HELLO");
		return (-1);
	}
	switch (type) {
	case VGW_CTX_CREATE:
		return (ctx_create(buf));
	case VGW_CTX_DESTROY:
		return (ctx_destroy(buf));
	case VGW_CTX_RES:
		return (ctx_res(buf));
	case VGW_BLOB_CREATE:
		return (blob_create(buf));
	case VGW_RES_UNREF:
		return (res_unref(buf));
	case VGW_SUBMIT:
		return (submit(buf));
	case VGW_FENCE:
		return (fence(buf));
	case VGW_MAP:
		return (map(buf));
	default:
		gfx_log("a message the VMM does not send (type %u)", type);
		return (-1);
	}
}

int
gfx_start(int fd, uint32_t capset, const char *name)
{
	struct sigaction	sa;
	uint32_t		i;

	g.fd = fd;
	g.capset = capset;
	g.wake[0] = g.wake[1] = -1;
	g.name = name;
	g.ready = 0;
	memset(&g.st, 0, sizeof(g.st));
	memset(g.ctx, 0, sizeof(g.ctx));
	for (i = 0; i < VGW_CTX_MAX; i++)
		fence_forget(i);
	g.s_next = 0;
	/* A VMM gone is a write that fails, not a signal. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	if (sigaction(SIGPIPE, &sa, NULL) != 0 ||
	    pipe2(g.wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		gfx_log("the wake pipe: %s", strerror(errno));
		return (-1);
	}
	return (0);
}

/* Every live context destroyed, every live blob unreferenced. */
void
gfx_stop(void)
{
	uint64_t	i;

	for (i = 0; i < VGW_CTX_MAX; i++)
		if (g.ctx[i].live) {
			virgl_renderer_context_destroy(g.ctx[i].handle);
			fence_forget(i);
		}
	memset(g.ctx, 0, sizeof(g.ctx));
	/* Entry by entry: a page of the table never used stays unmade. */
	for (i = 0; i < GFX_BLOB_HASH; i++) {
		if (g.blob[i].id == 0)
			continue;
		if (g.blob[i].live)
			virgl_renderer_resource_unref(g.blob[i].id);
		memset(&g.blob[i], 0, sizeof(g.blob[i]));
	}
	g.nlive = g.ntomb = 0;
	g.creates = 0;
	g.ready = 0;
	if (g.wake[0] != -1) {
		(void)close(g.wake[0]);
		(void)close(g.wake[1]);
		g.wake[0] = g.wake[1] = -1;
	}
}

int
gfx_serve(int fd, uint32_t capset, const char *name)
{
	static uint8_t	 buf[VGW_READ_GFX];
	struct pollfd	 pfd[2];
	const char	*why = NULL;
	ssize_t		 n;
	int		 rv = 1;

	if (gfx_start(fd, capset, name) != 0)
		return (1);
	for (;;) {
		pfd[0].fd = g.fd;
		pfd[0].events = POLLIN;
		pfd[1].fd = g.wake[0];
		pfd[1].events = POLLIN;
		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, -1) == -1) {
			if (errno == EINTR)
				continue;
			why = "poll";
			break;
		}
		if ((pfd[1].revents & POLLIN) && gfx_wake() != 0) {
			why = "the VMM hung up";
			rv = 0;
			break;
		}
		if (pfd[0].revents & POLLIN) {
			do {
				n = read(g.fd, buf, sizeof(buf));
			} while (n == -1 && errno == EINTR);
			if (n <= 0) {
				why = "the VMM hung up";
				rv = n == 0 ? 0 : 1;
				break;
			}
			if (gfx_msg(buf, (size_t)n) != 0) {
				why = "the protocol";
				break;
			}
		} else if (pfd[0].revents & (POLLHUP | POLLERR)) {
			why = "the VMM hung up";
			rv = 0;
			break;
		}
	}
	gfx_log("ended: %s; %llu messages, %llu refused, %llu dropped, %llu "
	    "submits dropped, %llu submits failed, %llu fences failed, %llu "
	    "maps", why, (unsigned long long)g.st.msgs,
	    (unsigned long long)g.st.refused, (unsigned long long)g.st.dropped,
	    (unsigned long long)g.st.submit_dropped,
	    (unsigned long long)g.st.submit_failed,
	    (unsigned long long)g.st.fence_failed,
	    (unsigned long long)g.st.maps);
	gfx_stop();
	return (rv);
}
