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
 * the wire of vmm/vgpu_wire.h on one side; on the other, virglrenderer's
 * public API for native context, and vkr's, as the render server's state
 * code calls it, for Venus (decision 9).  The path is -G's, one for the
 * life of the process.  It never sees a virtqueue, a guest address or
 * guest RAM: what comes is ids, sizes and command bytes the VMM copied.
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
 * earlier message being done.  vkr's retire callback, from its queues'
 * sync threads and from the caller's for ring 0, is the same callback.
 *
 * Venus's blobs.  vkr gives the descriptor of each blob it makes, and
 * holds the blob itself in the context that made it.  That descriptor is
 * kept, with its kind, cache type and creating context: MAP sends a copy,
 * and an attach to another context imports it there.  The creating
 * context's own attach and detach make no call: a second import of the
 * id there would add a second record of it (decision 9).  A memfd vkr
 * makes is never sealed; it is sealed here, as the render server's proxy
 * seals it, before the BLOB_CREATE is answered.  The descriptors the
 * blobs hold, here and in vkr, are counted, and kept GFX_FD_SLACK short
 * of the table's limit (gfx.h).  In the gfx VM's build every one is a
 * dma-buf of the slot's device, its ring and streams too (vkr's own
 * memory there is anv's), and MAP sends no copy: it sends G, the
 * resource the blob is on that device, for dom0 to make the client's
 * descriptor from (doc/design-gfx-vm.md, decisions 37 and 52).
 *
 * The frame channel (vmm/vgpu_frame.h, doc/design-vm-frames.md), when
 * -F gives one: the compositor's EXPORT of a guest's buffer by its
 * resource id, answered with its dma-buf.  It is polled with the wire,
 * one message read at a time between the wire's, each run to its end.
 * The id is the guest's word, through the compositor: one that names no
 * live blob is answered, never the server's end.  A message that fails
 * vgf_check, or a hang-up, closes the channel alone; the wire is served
 * on.  Only a live SHAREABLE blob whose descriptor is a dma-buf is
 * exported, its pages faulted in first, as MAP's are, so they are
 * charged to vmm-gfx; no record of an export is kept.
 *
 * A gfx VM slot's vmm-gfx (-S, gfx_set_slot; doc/design-gfx-vm.md,
 * decision 40) takes MAPX on that channel instead, from the gfx VM's
 * VMM, and never EXPORT: a live MAPPABLE blob of exactly the size, its
 * dma-buf made as MAP makes it, its pages faulted in, with its cache
 * type, for a client of the gfx VM to map.  A channel that is not a
 * slot's closes at a MAPX, as a slot's does at an EXPORT.
 *
 * The screen's vmm-gfx (-I, gfx_set_screen; doc/design-gfx-all-vm.md,
 * decisions 5 and 11) has a third socket, the import channel, whose end
 * alone takes descriptors: swm-wl's IMPORT of a dma-buf it checked, by
 * an id of its own, and its DROP.  Each IMPORT is checked here again,
 * by itself: exactly one descriptor and no control data cut, a dma-buf
 * by fstatfs, its lseek size IMPORT's; its exporter is swm-wl's check
 * alone.  Anything else, or a DROP of an id not held, closes the import
 * channel alone, as the frame channel closes.  The table of
 * imports keeps the dma-buf's descriptor by id, at most VGF_IMPORTS_MAX.
 * virglrenderer takes one, once (imp_take), when the guest makes a blob
 * of blob id id | VGF_IMPORT_BLOB, and imports it into the context's
 * i915 file (virglrenderer.patch).  DROP unreferences that blob, so the
 * guest's resource id is dead to it and a later SUBMIT naming it is
 * refused, keeps it as a tombstone for the guest's own RES_UNREF, and
 * closes the descriptor.  EXPORT and MAP refuse an import.  The screen
 * serves one guest context: a second CTX_CREATE is refused.
 */

#include "bin/vmm-gfx/gfx.h"
#include "vmm/vgpu_frame.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"		/* VGPU_RESP_*, VGPU_BLOB_FLAG_* */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/vfs.h>

#include <linux/magic.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <virglrenderer.h>
#include <vulkan/vulkan_core.h>

#ifdef GFXVM
#include <drm/drm.h>
#include <drm/virtgpu_drm.h>
#endif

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
/* The physical devices the Venus probe looks at, at most. */
#define GFX_VK_DEVICES	8
/* The seals vkr's memfd gets, as the render server's proxy adds them. */
#define GFX_SEALS	(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW)
/*
 * anv's driconf option, set in the environment before vkr starts: memory
 * allocated for one image with COLOR_ATTACHMENT usage (a dedicated
 * allocation), exported and not WSI's, gets a write fence from each draw
 * (Mesa's src/intel/vulkan/anv_device.c:1795-1815;
 * doc/design-vm-frames.md, "Venus's write fences").  Other memory gets
 * none.  A constant, not a setting.
 */
#define GFX_IMPLICIT_SYNC	"anv_external_memory_implicit_sync"

/* An import's check (decision 5): a dma-buf. */

#define VENUS		(g.capset == VGPU_CAPSET_VENUS)

_Static_assert((GFX_BLOB_HASH & (GFX_BLOB_HASH - 1)) == 0,
    "the blob table is not a power of two");
_Static_assert(GFX_TOMB_MAX > VGW_HOLD_MAX,
    "a full tombstone table must hold some old enough to go");
_Static_assert(VGW_CTX_MAX % 64 == 0, "a blob's imports are 64-bit words");

/* What the server counted; said in its last line. */
struct gfx_stats {
	uint64_t	msgs;
	uint64_t	refused;	/* a CTX_CREATE or BLOB_CREATE not OK */
	uint64_t	dropped;	/* a message naming a tombstone */
	uint64_t	submit_dropped;	/* a SUBMIT not put together whole */
	uint64_t	submit_failed;	/* virglrenderer refused it */
	uint64_t	fence_failed;	/* no fence made: signaled at once */
	uint64_t	maps;		/* MAP_REPLY with a descriptor */
	uint64_t	imports_failed;	/* Venus: an attach vkr refused */
	uint64_t	exports;	/* EXPORT_REPLY with a descriptor */
	uint64_t	exports_refused;	/* EXPORT_REPLY not OK */
	uint64_t	mapxs;		/* MAPX_REPLY OK */
	uint64_t	mapxs_refused;	/* MAPX_REPLY not OK */
	uint64_t	imports;	/* IMPORT_REPLY OK */
	uint64_t	imports_refused;	/* IMPORT_REPLY not OK */
	uint64_t	drops;		/* DROP */
};

/* The screen's: one dma-buf swm-wl gave, by its id; 0 a free slot. */
struct gfx_imp {
	uint32_t	id;
	int		fd;
	int		taken;		/* virglrenderer took it (imp_take) */
	uint32_t	res;		/* the blob made of it; 0 none */
};

struct gfx_ctx {
	uint32_t	handle;		/* the VMM's; 0 a free slot */
	int		live;		/* else a tombstone */
	uint64_t	sent[VGW_RINGS];	/* each ring's last FENCE */
	uint64_t	signaled[VGW_RINGS];
	uint32_t	nimp;		/* Venus: blobs imported into it */
};

struct gfx_blob {
	uint32_t	id;		/* 0 a free slot */
	int		live;		/* else a tombstone */
	uint64_t	size;		/* live: BLOB_CREATE's */
	uint64_t	creates;	/* tombstone: g.creates when made */
	/*
	 * Venus, live: vkr's descriptor (else -1), its kind and cache
	 * type, and the context that made it.
	 */
	int		fd;
	uint32_t	ftype;
	uint32_t	cache;
	uint32_t	ctx;
	/* Live: BLOB_CREATE's flags; an EXPORT needs SHAREABLE. */
	uint32_t	flags;
	/* Venus, not a memfd: the context slots it is imported into. */
	uint64_t	imp[VGW_CTX_MAX / 64];
	/* The gfx VM's: G, its resource on the slot's device; 0 not yet. */
	uint32_t	gem;
	/* The screen's: the import it is made of; 0 none. */
	uint32_t	import;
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
	int		 ffd;		/* the frame channel; -1 none */
	int		 ifd;		/* the screen's import channel; -1 */
	int		 screen;	/* the screen's vmm-gfx (-I) */
	int		 node;		/* the gfx VM's: its slot's node; -1 */
	int		 wake[2];
	int		 ready;		/* HELLO done */
	uint32_t	 capset;
	const char	*name;
	struct gfx_stats st;

	struct gfx_ctx	 ctx[VGW_CTX_MAX];
	struct gfx_blob	 blob[GFX_BLOB_HASH];
	uint32_t	 nlive;
	uint32_t	 ntomb;
	/* Venus: descriptors its blobs hold, and the most they may. */
	uint32_t	 nfds;
	uint32_t	 fds_max;
	uint64_t	 creates;	/* every CTX_CREATE and BLOB_CREATE */

	/* The screen's imports. */
	struct gfx_imp	 imp[VGF_IMPORTS_MAX];
	uint32_t	 nimps;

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

/*
 * One message whole on sock with fd beside it, none when fd is -1; or
 * -1: the send failed, errno says why (a SEQPACKET send is whole or
 * fails).
 */
static int
send_fd(int sock, void *buf, size_t len, int fd)
{
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t			 n;

	iov.iov_base = buf;
	iov.iov_len = len;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd != -1) {
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	}
	do {
		n = sendmsg(sock, &mh, 0);
	} while (n == -1 && errno == EINTR);
	return (n == (ssize_t)len ? 0 : -1);
}

/* A MAP_REPLY, with fd beside it when the code is OK. */
static int
map_reply(uint64_t seq, uint32_t code, uint32_t cache, uint64_t size,
    int fd)
{
	struct vgw_map_reply	 r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	if (code != VGPU_RESP_OK_NODATA)
		return (send_msg(&r, sizeof(r)));
	r.cache = cache;
	r.size = size;
	return (send_fd(g.fd, &r, sizeof(r), fd));
}

static struct gfx_blob	*blob_find(uint32_t, uint32_t *);
static void		 blob_del(uint32_t);
static struct gfx_blob	*blob_add(uint32_t, int);

#ifndef GFXVM		/* the frame channel: dom0's vmm-gfx alone */
/* A slot's vmm-gfx: its channel takes MAPX, never EXPORT (-S). */
static int	gfx_slot_role;

void
gfx_set_slot(int on)
{
	gfx_slot_role = on;
}

/* A MAPX_REPLY on the frame channel, fd beside it when OK, else -1. */
static int
mapx_reply(uint64_t seq, uint32_t code, uint32_t res, uint32_t cache,
    uint64_t size, int fd)
{
	struct vgf_mapx_reply	r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_MAPX_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.res = res;
	if (code == VGF_OK) {
		r.cache = cache;
		r.size = size;
	}
	if (send_fd(g.ffd, &r, sizeof(r), code == VGF_OK ? fd : -1) != 0)
		return (-1);
	if (code == VGF_OK)
		g.st.mapxs++;
	else
		g.st.mapxs_refused++;
	return (0);
}

/*
 * An EXPORT_REPLY, or a slot's EXPORTX_REPLY (type), on the frame
 * channel, fd beside it when OK, else -1.  The two have one shape.
 */
static int
export_reply(uint32_t type, uint64_t seq, uint32_t code, uint32_t res,
    int fd)
{
	struct vgf_export_reply	r;

	memset(&r, 0, sizeof(r));
	r.hdr.type = type;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.res = res;
	if (send_fd(g.ffd, &r, sizeof(r), code == VGF_OK ? fd : -1) != 0)
		return (-1);
	if (code == VGF_OK)
		g.st.exports++;
	else
		g.st.exports_refused++;
	return (0);
}

/* The screen's import channel (-I), before gfx_serve; -1 none. */
static int	gfx_screen_ifd = -1;

void
gfx_set_screen(int ifd)
{
	gfx_screen_ifd = ifd;
}

/* The import held under id, or NULL. */
static struct gfx_imp *
imp_find(uint32_t id)
{
	uint32_t	i;

	for (i = 0; i < VGF_IMPORTS_MAX; i++)
		if (g.imp[i].id != 0 && g.imp[i].id == id)
			return (&g.imp[i]);
	return (NULL);
}

/*
 * virglrenderer's take (virgl_renderer_screen_role), from get_blob, on
 * the main thread inside BLOB_CREATE: a copy of id's dma-buf, the
 * caller's to close, once; -1 for an id not held or taken before.
 */
static int
imp_take(uint32_t id)
{
	struct gfx_imp	*e;

	if ((e = imp_find(id)) == NULL || e->taken) {
		errno = ENOENT;
		return (-1);
	}
	e->taken = 1;
	return (fcntl(e->fd, F_DUPFD_CLOEXEC, 0));
}

/* The import channel closed, why said: the wire is served on. */
static void
imp_close(const char *why)
{
	if (g.ifd == -1)
		return;
	gfx_log("the import channel closed: %s", why);
	(void)close(g.ifd);
	g.ifd = -1;
}

static int
import_reply(uint64_t seq, uint32_t code, uint32_t id)
{
	struct vgf_import_reply	r;
	ssize_t			n;

	memset(&r, 0, sizeof(r));
	r.hdr.type = VGF_IMPORT_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.id = id;
	do {
		n = write(g.ifd, &r, sizeof(r));
	} while (n == -1 && errno == EINTR);
	if (n != (ssize_t)sizeof(r))
		return (-1);
	if (code == VGF_OK)
		g.st.imports++;
	else
		g.st.imports_refused++;
	return (0);
}

/*
 * IMPORT's descriptor, checked by itself (decision 5): a dma-buf whose
 * lseek size is size.  Its exporter is swm-wl's check alone: its name is
 * in /proc, which this root has none of.  0, or -1.
 */
static int
imp_check(int fd, uint64_t size)
{
	struct statfs	sf;
	off_t		end;

	if (fstatfs(fd, &sf) != 0 || (uint64_t)sf.f_type != DMA_BUF_MAGIC)
		return (-1);
	if ((end = lseek(fd, 0, SEEK_END)) <= 0 || (uint64_t)end != size)
		return (-1);
	return (0);
}

/*
 * IMPORT, its descriptor fd checked: held under its id, IMPORT_REPLY OK;
 * an id held already INUSE, a full table FULL, the descriptor closed.
 * Only the reply's send can fail this: -1.
 */
static int
imp_import(const uint8_t *buf, int fd)
{
	struct vgf_import	m;
	uint32_t		i;

	memcpy(&m, buf, sizeof(m));
	if (imp_find(m.id) != NULL || g.nimps == VGF_IMPORTS_MAX) {
		(void)close(fd);
		return (import_reply(m.hdr.seq, g.nimps == VGF_IMPORTS_MAX &&
		    imp_find(m.id) == NULL ? VGF_FULL : VGF_INUSE, m.id));
	}
	for (i = 0; g.imp[i].id != 0; i++)
		;
	g.imp[i].id = m.id;
	g.imp[i].fd = fd;
	g.imp[i].taken = 0;
	g.imp[i].res = 0;
	g.nimps++;
	return (import_reply(m.hdr.seq, VGF_OK, m.id));
}

/*
 * DROP: the blob made of the import, if live, unreferenced -- its
 * object goes from the guest's context, so a SUBMIT that names it is
 * refused -- and kept as a tombstone for the guest's RES_UNREF; the
 * descriptor closed.  0, or -1 for an id not held.
 */
static int
imp_drop(const uint8_t *buf)
{
	struct vgf_drop	 m;
	struct gfx_imp	*e;
	struct gfx_blob	*b;
	uint32_t	 at;

	memcpy(&m, buf, sizeof(m));
	if ((e = imp_find(m.id)) == NULL)
		return (-1);
	if (e->res != 0 && (b = blob_find(e->res, &at)) != NULL &&
	    b->live && b->import == m.id) {
		virgl_renderer_resource_unref(e->res);
		blob_del(at);
		(void)blob_add(e->res, 0);
	}
	(void)close(e->fd);
	memset(e, 0, sizeof(*e));
	g.nimps--;
	g.st.drops++;
	return (0);
}

/*
 * One message on the import channel, read with what came beside it:
 * IMPORT with exactly one descriptor, which passes imp_check; DROP with
 * none, of an id held.  Anything else closes the channel: -1, as when
 * it is closed already; else 0.
 */
int
gfx_import(void)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	uint8_t		 buf[VGF_READ];
	int		 fds[2], nfd = 0, i, k;
	uint32_t	 type;
	ssize_t		 n;
	const char	*why = NULL;

	if (g.ifd == -1)
		return (-1);
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	do {
		n = recvmsg(g.ifd, &mh, MSG_CMSG_CLOEXEC);
	} while (n == -1 && errno == EINTR);
	if (n <= 0) {
		imp_close("swm-wl hung up");
		return (-1);
	}
	/* Every descriptor that came, kept to be closed or held. */
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level != SOL_SOCKET ||
		    cp->cmsg_type != SCM_RIGHTS) {
			why = "control data not a descriptor";
			continue;
		}
		k = (int)((cp->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		for (i = 0; i < k; i++) {
			if (nfd < 2)
				memcpy(&fds[nfd], CMSG_DATA(cp) + i *
				    sizeof(int), sizeof(int));
			nfd++;
		}
	}
	type = vgf_check(buf, (size_t)n);
	if (why == NULL && (mh.msg_flags & MSG_CTRUNC))
		why = "control data cut";
	else if (why == NULL && type != VGF_IMPORT && type != VGF_DROP)
		why = "a message not an IMPORT or DROP of its length";
	else if (why == NULL && nfd != (type == VGF_IMPORT ? 1 : 0))
		why = "not one descriptor with an IMPORT, or one with a DROP";
	if (why == NULL && type == VGF_IMPORT) {
		struct vgf_import	m;

		memcpy(&m, buf, sizeof(m));
		if (m.id == 0 || m.id > VGF_IMPORT_ID_MAX || m.pad != 0)
			why = "an IMPORT's id or pad";
		else if (imp_check(fds[0], m.size) != 0)
			why = "an IMPORT's descriptor not a dma-buf of its "
			    "size";
		else if (imp_import(buf, fds[0]) != 0) {
			imp_close("its reply not sent");
			return (-1);
		} else
			return (0);
	} else if (why == NULL) {
		struct vgf_drop	m;

		memcpy(&m, buf, sizeof(m));
		if (m.pad != 0 || imp_drop(buf) != 0)
			why = "a DROP of an id not held";
		else
			return (0);
	}
	for (i = 0; i < nfd && i < 2; i++)
		(void)close(fds[i]);
	imp_close(why);
	return (-1);
}
#endif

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
	g.blob[i].fd = -1;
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

/* vkr's fence callback: the same table, the same wake. */
static void
retire_cb(uint32_t ctx, uint32_t ring, uint64_t fence)
{
	fence_cb(NULL, ctx, ring, fence);
}

/* Venus: vkr's log to the same lines, its fences to the same table. */
static const struct vkr_renderer_callbacks gfx_vkr_cbs = {
	.debug_logger = virgl_log_cb,
	.retire_fence = retire_cb,
};

/*
 * Venus's probe: vkr's capset is a static table that proves nothing of
 * the driver (doc/design-vmm-gfx.md, "The probe").  So an anv instance
 * with no extension is made, and among its physical devices one must sit
 * on the render node of fd, by its DRM render major and minor
 * (VK_EXT_physical_device_drm).  The instance is destroyed again.  0, or
 * -1 said.
 */
static int
venus_probe(int fd)
{
	VkPhysicalDevice			 pd[GFX_VK_DEVICES];
	VkApplicationInfo			 app;
	VkInstanceCreateInfo			 ci;
	VkPhysicalDeviceDrmPropertiesEXT	 drm;
	VkPhysicalDeviceProperties2		 p2;
	VkInstance				 in;
	PFN_vkCreateInstance			 create;
	PFN_vkEnumeratePhysicalDevices		 enumerate;
	PFN_vkGetPhysicalDeviceProperties2	 props;
	PFN_vkDestroyInstance			 destroy;
	struct stat				 st;
	uint32_t				 n = GFX_VK_DEVICES, i;
	VkResult				 r;
	int					 found = 0;

	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		gfx_log("the render node is not a device");
		return (-1);
	}
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.apiVersion = VK_API_VERSION_1_1;
	memset(&ci, 0, sizeof(ci));
	ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ci.pApplicationInfo = &app;
	create = (PFN_vkCreateInstance)vkGetInstanceProcAddr(NULL,
	    "vkCreateInstance");
	if (create == NULL || (r = create(&ci, NULL, &in)) != VK_SUCCESS) {
		gfx_log("anv would not make an instance");
		return (-1);
	}
	enumerate = (PFN_vkEnumeratePhysicalDevices)vkGetInstanceProcAddr(in,
	    "vkEnumeratePhysicalDevices");
	props = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(in,
	    "vkGetPhysicalDeviceProperties2");
	destroy = (PFN_vkDestroyInstance)vkGetInstanceProcAddr(in,
	    "vkDestroyInstance");
	if (enumerate == NULL || props == NULL || destroy == NULL) {
		gfx_log("anv lacks a call of the probe's");
		if (destroy != NULL)
			destroy(in, NULL);
		return (-1);
	}
	r = enumerate(in, &n, pd);
	if (r != VK_SUCCESS && r != VK_INCOMPLETE)
		n = 0;
	for (i = 0; i < n && i < GFX_VK_DEVICES && !found; i++) {
		memset(&drm, 0, sizeof(drm));
		drm.sType =
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
		memset(&p2, 0, sizeof(p2));
		p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		p2.pNext = &drm;
		props(pd[i], &p2);
		found = drm.hasRender && makedev((unsigned int)drm.renderMajor,
		    (unsigned int)drm.renderMinor) == st.st_rdev;
	}
	destroy(in, NULL);
	if (!found) {
		gfx_log("anv found %u devices, none on the render node %u:%u",
		    n, major(st.st_rdev), minor(st.st_rdev));
		return (-1);
	}
	return (0);
}

/*
 * Venus: the descriptor table as large as the monitor allows, its soft
 * limit raised to the hard one, and what blobs may hold of it
 * (GFX_FD_SLACK).  0, or -1 said.
 */
static int
venus_fds(void)
{
	struct rlimit	rl;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
		gfx_log("RLIMIT_NOFILE: %s", strerror(errno));
		return (-1);
	}
	if (rl.rlim_cur < rl.rlim_max) {
		rl.rlim_cur = rl.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
			gfx_log("RLIMIT_NOFILE: %s", strerror(errno));
			return (-1);
		}
	}
	if (rl.rlim_cur <= GFX_FD_SLACK) {
		gfx_log("RLIMIT_NOFILE %llu: no descriptor left for a blob",
		    (unsigned long long)rl.rlim_cur);
		return (-1);
	}
	g.fds_max = rl.rlim_cur - GFX_FD_SLACK > UINT32_MAX ? UINT32_MAX :
	    (uint32_t)(rl.rlim_cur - GFX_FD_SLACK);
	return (0);
}

/*
 * HELLO: the path proved (no LMEM; on Venus, anv on the node), then
 * virglrenderer or vkr, then the list, and only then CAPSET: a CAPSET
 * at the VMM proves the list is in, and no thread vmm-gfx made runs
 * without it (TSYNC).  -1 ends the server, with no CAPSET: the VMM
 * falls through to the no-GPU device.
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
#ifdef GFXVM
	/* Its slot's native-context device; dom0's vmm-gfx checks i915. */
	if ((lmem = gfx_node_virtio(fd)) != 1) {
		gfx_log("the render node %s", lmem == 0 ? "is not "
		    "virtio-gpu's" : "has no version");
		(void)close(fd);
		return (-1);
	}
#else
	if ((lmem = gfx_node_lmem(fd)) != 0) {
		gfx_log("%s", lmem > 0 ? "the GPU has memory of its own "
		    "(LMEM): no 3D path on it" : "the GPU's memory regions "
		    "cannot be read");
		(void)close(fd);
		return (-1);
	}
#endif
	if (VENUS && venus_probe(fd) != 0) {
		(void)close(fd);
		return (-1);
	}
#ifdef GFXVM
	/* Kept: a MAP finds its blob's G on it (map). */
	g.node = fd;
#else
	(void)close(fd);
#endif
	memset(out, 0, sizeof(out));
	if (VENUS) {
		if (venus_fds() != 0)
			return (-1);
		/*
		 * Each instance vkr makes reads its driconf options from
		 * the environment (Mesa's xmlconfig.c), so this is set
		 * before vkr starts, and before any thread of its.
		 */
		if (setenv(GFX_IMPLICIT_SYNC, "true", 1) != 0) {
			gfx_log("%s: %s", GFX_IMPLICIT_SYNC, strerror(errno));
			return (-1);
		}
		/*
		 * As the render server starts it.  Its capset never asks
		 * for guest VRAM: no flag here sets use_guest_vram.
		 */
		if (!vkr_renderer_init(VKR_RENDERER_THREAD_SYNC |
		    VKR_RENDERER_ASYNC_FENCE_CB, &gfx_vkr_cbs)) {
			gfx_log("vkr would not start");
			return (-1);
		}
		size = (uint32_t)vkr_get_capset(NULL, 0);
		if (size != 0 && size <= VGW_CAPSET_MAX)
			(void)vkr_get_capset(out + sizeof(c), 0);
	} else {
		virgl_set_log_callback(virgl_log_cb, NULL, NULL);
#ifndef GFXVM
		/* The screen role, before the first context (decision 5). */
		if (g.screen)
			virgl_renderer_screen_role(imp_take);
#endif
		if (virgl_renderer_init(NULL, VIRGL_RENDERER_NO_VIRGL |
		    VIRGL_RENDERER_DRM | VIRGL_RENDERER_ASYNC_FENCE_CB,
		    &gfx_cbs) != 0) {
			gfx_log("virglrenderer would not start on the render "
			    "node");
			return (-1);
		}
		virgl_renderer_get_cap_set(g.capset, &ver, &size);
		if (size != 0 && size <= VGW_CAPSET_MAX)
			virgl_renderer_fill_caps(g.capset, ver,
			    out + sizeof(c));
	}
	if (size == 0 || size > VGW_CAPSET_MAX) {
		gfx_log("capset %u of %u bytes", g.capset, size);
		return (-1);
	}
	if (gfx_seccomp_install(g.capset, g.screen) != 0)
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

/* Live contexts. */
static uint32_t
ctx_live(void)
{
	uint32_t	i, n = 0;

	for (i = 0; i < VGW_CTX_MAX; i++)
		if (g.ctx[i].live)
			n++;
	return (n);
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
	/*
	 * The screen's context is i915's native context and no other: this
	 * vmm-gfx has Venus until Mesa leaves it (doc/design-gfx-all-vm.md),
	 * and the screen's role never reaches it (decision 19).
	 */
	if (g.screen && m.capset != VGPU_CAPSET_DRM) {
		g.st.refused++;
		gfx_log("the screen's CTX_CREATE of capset %u refused: native "
		    "context's alone", m.capset);
		return (reply(m.hdr.seq, VGPU_RESP_ERR_INVALID_PARAMETER));
	}
	if (m.capset != g.capset || m.nlen > VGW_NAME_MAX) {
		g.st.refused++;
		return (reply(m.hdr.seq, VGPU_RESP_ERR_INVALID_PARAMETER));
	}
	/* The screen serves one guest context (decision 3). */
	if (g.screen && ctx_live() != 0) {
		g.st.refused++;
		return (reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC));
	}
	if (VENUS)
		rv = vkr_renderer_create_context(m.ctx, m.capset, m.nlen,
		    m.name) ? 0 : EINVAL;
	else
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

/*
 * A Venus context gone: the copies vkr kept of the blobs imported into
 * it went with it.
 */
static void
venus_forget(struct gfx_ctx *c)
{
	uint32_t	s = c->handle % VGW_CTX_MAX, i;
	uint64_t	bit = 1ULL << (s % 64);

	for (i = 0; i < GFX_BLOB_HASH && c->nimp > 0; i++)
		if (g.blob[i].live && (g.blob[i].imp[s / 64] & bit)) {
			g.blob[i].imp[s / 64] &= ~bit;
			c->nimp--;
			g.nfds--;
		}
}

/* A context's end: every FENCE still waiting on it signaled. */
static int
ctx_end(struct gfx_ctx *c)
{
	uint32_t	r;

	if (VENUS) {
		vkr_renderer_destroy_context(c->handle);
		venus_forget(c);
	} else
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

/*
 * Venus's attach and detach.  In the blob's creating context vkr holds
 * it already: nothing.  In another, the kept descriptor imported, a copy
 * of it, which vkr keeps for a dma-buf or an opaque one and only maps for
 * a memfd; the detach destroys that context's record of it.  A copy vkr
 * keeps is counted against g.fds_max, by the context's slot in the
 * blob's imp; one that would pass it is refused.
 */
static void
venus_res(struct gfx_ctx *c, struct gfx_blob *b, uint32_t attach)
{
	uint32_t	s = c->handle % VGW_CTX_MAX;
	uint64_t	bit = 1ULL << (s % 64);
	int		fd, kept = b->ftype != VIRGL_RESOURCE_FD_SHM;

	if (c->handle == b->ctx)
		return;
	if (!attach) {
		vkr_renderer_destroy_resource(c->handle, b->id);
		if (b->imp[s / 64] & bit) {
			b->imp[s / 64] &= ~bit;
			c->nimp--;
			g.nfds--;
		}
		return;
	}
	if ((kept && g.nfds >= g.fds_max) ||
	    (fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0)) == -1) {
		g.st.imports_failed++;
		return;
	}
	if (!vkr_renderer_import_resource(c->handle, b->id,
	    (enum virgl_resource_fd_type)b->ftype, fd, b->size)) {
		g.st.imports_failed++;
		(void)close(fd);
	} else if (!kept)
		(void)close(fd);
	else {
		b->imp[s / 64] |= bit;
		c->nimp++;
		g.nfds++;
	}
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
	if (VENUS)
		venus_res(c, b, m.attach);
	else if (m.attach)
		virgl_renderer_ctx_attach_resource((int)m.ctx, (int)m.res);
	else
		virgl_renderer_ctx_detach_resource((int)m.ctx, (int)m.res);
	return (0);
}

/*
 * Venus's BLOB_CREATE: vkr makes the blob in its context and gives its
 * descriptor, its kind and cache type.  A memfd (a blob of id 0, only
 * MAPPABLE: Venus's ring and its streams) is sealed here, so the VMM may
 * map it knowing its size will hold; one that will not take the seals
 * is refused.  A kind vkr may not give is refused too: its own check of
 * it is an assert, gone in this build.  A refused blob is destroyed in
 * vkr again.
 */
static uint32_t
venus_blob(const struct vgw_blob_create *m, int *fd, uint32_t *ftype,
    uint32_t *info)
{
	struct virgl_resource_vulkan_info	vk;
	enum virgl_resource_fd_type		t = VIRGL_RESOURCE_FD_INVALID;

	*fd = -1;
	if (!vkr_renderer_create_resource(m->ctx, m->res, m->blob_id, m->size,
	    m->flags, &t, fd, info, &vk))
		return (VGPU_RESP_ERR_UNSPEC);
	if ((t != VIRGL_RESOURCE_FD_SHM && t != VIRGL_RESOURCE_FD_DMABUF &&
	    t != VIRGL_RESOURCE_FD_OPAQUE) || *fd < 0 ||
	    (t == VIRGL_RESOURCE_FD_SHM &&
	    fcntl(*fd, F_ADD_SEALS, GFX_SEALS) != 0)) {
		if (*fd >= 0)
			(void)close(*fd);
		*fd = -1;
		vkr_renderer_destroy_resource(m->ctx, m->res);
		return (VGPU_RESP_ERR_UNSPEC);
	}
	*ftype = (uint32_t)t;
	return (VGPU_RESP_OK_NODATA);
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
	uint32_t					 at, code, ftype = 0;
	uint32_t					 info = 0;
	int						 rv, fd = -1;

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
	if (!c->live || g.nlive == VGW_BLOBS_MAX ||
	    (VENUS && g.fds_max - g.nfds < 2))
		code = c->live ? VGPU_RESP_ERR_OUT_OF_MEMORY :
		    VGPU_RESP_ERR_UNSPEC;
	else if (m.size < GFX_PAGE || m.size > VGW_BLOB_MAX ||
	    m.size % GFX_PAGE != 0 || (m.flags & ~(VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE)) != 0)
		code = VGPU_RESP_ERR_INVALID_PARAMETER;
	else if (VENUS)
		code = venus_blob(&m, &fd, &ftype, &info);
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
	else {
		b->size = m.size;
		b->flags = m.flags;
		b->fd = fd;
		b->ftype = ftype;
		b->cache = info & VIRGL_RENDERER_MAP_CACHE_MASK;
		b->ctx = m.ctx;
		if (VENUS)
			g.nfds += ftype == VIRGL_RESOURCE_FD_SHM ? 1 : 2;
#ifndef GFXVM
		/* Made of an import (imp_take): DROP takes it back. */
		else if ((m.blob_id & VGF_IMPORT_BLOB) && imp_find((uint32_t)
		    m.blob_id & ~VGF_IMPORT_BLOB) != NULL) {
			b->import = (uint32_t)m.blob_id & ~VGF_IMPORT_BLOB;
			imp_find(b->import)->res = m.res;
		}
#endif
	}
	return (reply(m.hdr.seq, code));
}

/*
 * A Venus blob's end: destroyed in each live context, the ones that do
 * not hold it a lookup that finds nothing in vkr, and its descriptor
 * closed.  What it held is no longer counted.
 */
static void
venus_unref(struct gfx_blob *b)
{
	uint32_t	i;

	for (i = 0; i < VGW_CTX_MAX; i++)
		if (g.ctx[i].live) {
			vkr_renderer_destroy_resource(g.ctx[i].handle, b->id);
			if (b->imp[i / 64] & (1ULL << (i % 64)))
				g.ctx[i].nimp--;
		}
	for (i = 0; i < VGW_CTX_MAX / 64; i++)
		g.nfds -= (uint32_t)__builtin_popcountll(b->imp[i]);
	g.nfds -= b->ftype == VIRGL_RESOURCE_FD_SHM ? 1 : 2;
	if (b->fd >= 0)
		(void)close(b->fd);
	b->fd = -1;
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
	if (b->live && VENUS)
		venus_unref(b);
	else if (b->live) {
		virgl_renderer_resource_unref(m.res);
#ifndef GFXVM
		if (b->import != 0 && imp_find(b->import) != NULL)
			imp_find(b->import)->res = 0;
#endif
	} else
		g.st.dropped++;
	blob_del(at);
	return (0);
}

/*
 * SUBMIT: the pieces of one SUBMIT_3D, in order, put together; at the
 * last, the whole to virglrenderer, which takes 4-byte words, or vkr.  A piece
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
	if (VENUS)
		rv = vkr_renderer_submit_cmd(m.ctx, sbuf, m.total) ? 0 : -1;
	else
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
	int			 rv;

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
	if (VENUS)
		rv = vkr_renderer_submit_fence(m.ctx,
		    VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, m.ring, m.fence) ? 0 :
		    -1;
	else
		rv = virgl_renderer_context_create_fence(m.ctx,
		    VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, m.ring, m.fence);
	if (rv != 0) {
		g.st.fence_failed++;
		return (ctx_signal(c, m.ring, m.fence));
	}
	return (0);
}

#ifndef GFXVM		/* the gfx VM's MAP sends no descriptor */
/*
 * The first size bytes of fd mapped and every page of them faulted in,
 * so each is charged to vmm-gfx's cgroup, never the session's: the first
 * task to touch a page is charged for it.  A mapping whose pages cannot
 * be faulted in this way (one of PFNs, as a udmabuf's or a GPU's own
 * memory is) fails.  0, or -1 errno.
 */
static int
fault_in(int fd, uint64_t size)
{
	void	*p;
	int	 e;

	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return (-1);
	if (madvise(p, size, MADV_POPULATE_WRITE) != 0) {
		e = errno;
		(void)munmap(p, size);
		errno = e;
		return (-1);
	}
	(void)munmap(p, size);
	return (0);
}
#endif

/*
 * MAP: the blob's descriptor, a memfd or a dma-buf (on Venus, a copy of
 * the one vkr gave at BLOB_CREATE), and its cache type, its pages
 * faulted in first.  A blob of another kind (an opaque handle), one
 * refused, one whose pages cannot be faulted in, or a size not the one
 * kept is answered with an error and no descriptor.
 */
#ifdef GFXVM
/*
 * The gfx VM's (doc/design-gfx-vm.md, decision 52): G, the blob's
 * resource on the slot's device, found at its first MAP and kept.  vkr's
 * dma-buf of it is imported into the slot's node (PRIME: the GEM object
 * anv made, a handle of this file's), the handle's resource read
 * (RESOURCE_INFO), and the handle closed: vkr's dma-buf keeps the object
 * and its resource while the blob lives.  0, or -1: no G.
 */
static int
blob_gem(struct gfx_blob *b)
{
	struct drm_prime_handle			ph;
	struct drm_virtgpu_resource_info	ri;
	struct drm_gem_close			gc;

	if (b->gem != 0)
		return (0);
	memset(&ph, 0, sizeof(ph));
	ph.fd = b->fd;
	if (g.node == -1 ||
	    ioctl(g.node, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) != 0)
		return (-1);
	memset(&ri, 0, sizeof(ri));
	ri.bo_handle = ph.handle;
	if (ioctl(g.node, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri) == 0)
		b->gem = ri.res_handle;
	memset(&gc, 0, sizeof(gc));
	gc.handle = ph.handle;
	(void)ioctl(g.node, DRM_IOCTL_GEM_CLOSE, &gc);
	return (b->gem != 0 ? 0 : -1);
}

/*
 * The gfx VM's MAP: answered with MAP_GEM, G and the size, and no
 * descriptor (decisions 34 and 39); dom0 makes the client's from G
 * (decision 37).  Every blob vkr makes on this build is a dma-buf: one
 * that is not, or whose G cannot be read, is a MAP_REPLY not OK.
 */
static int
map(const uint8_t *buf)
{
	struct vgw_map		 m;
	struct vgw_map_gem	 r;
	struct gfx_blob		*b;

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
	if (b->ftype != VIRGL_RESOURCE_FD_DMABUF || blob_gem(b) != 0) {
		g.st.refused++;
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0, -1));
	}
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_GEM;
	r.hdr.len = sizeof(r);
	r.hdr.seq = m.hdr.seq;
	r.res = b->gem;
	r.size = b->size;
	if (send_msg(&r, sizeof(r)) != 0)
		return (-1);
	g.st.maps++;
	return (0);
}

/*
 * The gfx VM's EXPORT, its agent's (decision 54): a frame buffer the
 * compositor named, R, answered with EXPORT_GEM, its code and G, and no
 * descriptor, as MAP is with MAP_GEM; dom0 makes the compositor's
 * dma-buf from G (decision 55).  As dom0's EXPORT: an id never named,
 * a tombstone or a blob gone, UNKNOWN; not SHAREABLE, or not a dma-buf,
 * KIND; G not read, FAILED.  Only the reply's send can fail this.
 */
static int
export(const uint8_t *buf)
{
	struct vgw_export	 m;
	struct vgw_export_gem	 r;
	struct gfx_blob		*b;

	memcpy(&m, buf, sizeof(m));
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_EXPORT_GEM;
	r.hdr.len = sizeof(r);
	r.hdr.seq = m.hdr.seq;
	r.res = m.res;
	if ((b = blob_find(m.res, NULL)) == NULL || !b->live)
		r.code = VGF_UNKNOWN;
	else if (!(b->flags & VGPU_BLOB_FLAG_SHAREABLE) ||
	    b->ftype != VIRGL_RESOURCE_FD_DMABUF)
		r.code = VGF_KIND;
	else if (blob_gem(b) != 0)
		r.code = VGF_FAILED;
	else {
		r.code = VGF_OK;
		r.gem = b->gem;
	}
	if (send_msg(&r, sizeof(r)) != 0)
		return (-1);
	if (r.code == VGF_OK)
		g.st.exports++;
	else
		g.st.exports_refused++;
	return (0);
}

#ifdef VGFX_FUZZ
int
gfx_blob_dmabuf(uint32_t res)
{
	struct gfx_blob	*b;

	if ((b = blob_find(res, NULL)) == NULL || !b->live ||
	    b->ftype != VIRGL_RESOURCE_FD_DMABUF)
		return (-1);
	return (b->fd);
}
#endif
#else
static int
map(const uint8_t *buf)
{
	struct vgw_map	 m;
	struct gfx_blob	*b;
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
	/* An import is never mapped (decision 5). */
	if (b->import != 0)
		return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0, -1));
	if (VENUS) {
		/* The descriptor kept at BLOB_CREATE, a copy of it. */
		info = b->cache;
		if (info < VGW_CACHE_CACHED || info > VGW_CACHE_WC ||
		    (b->ftype != VIRGL_RESOURCE_FD_SHM &&
		    b->ftype != VIRGL_RESOURCE_FD_DMABUF) ||
		    (fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0)) == -1)
			return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0,
			    -1));
	} else {
		if (virgl_renderer_resource_get_map_info(m.res, &info) != 0 ||
		    (info & VIRGL_RENDERER_MAP_CACHE_MASK) < VGW_CACHE_CACHED ||
		    (info & VIRGL_RENDERER_MAP_CACHE_MASK) > VGW_CACHE_WC ||
		    virgl_renderer_resource_export_blob(m.res, &type, &fd) != 0)
			return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0,
			    -1));
		if (type != VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF &&
		    type != VIRGL_RENDERER_BLOB_FD_TYPE_SHM) {
			(void)close(fd);
			return (map_reply(m.hdr.seq, VGPU_RESP_ERR_UNSPEC, 0, 0,
			    -1));
		}
	}
	if (fault_in(fd, b->size) != 0) {
		code = errno == ENOMEM ? VGPU_RESP_ERR_OUT_OF_MEMORY :
		    VGPU_RESP_ERR_UNSPEC;
		(void)close(fd);
		return (map_reply(m.hdr.seq, code, 0, 0, -1));
	}
	if (!VENUS)
		b->cache = info & VIRGL_RENDERER_MAP_CACHE_MASK;
	rv = map_reply(m.hdr.seq, VGPU_RESP_OK_NODATA,
	    info & VIRGL_RENDERER_MAP_CACHE_MASK, b->size, fd);
	(void)close(fd);
	if (rv == 0)
		g.st.maps++;
	return (rv);
}
#endif

#ifndef GFXVM
/*
 * EXPORT, the compositor's: the dma-buf of a live SHAREABLE blob, made as
 * MAP makes its descriptor, every page of it faulted in over its lseek
 * size, the size the compositor will see.  An id never named, a
 * tombstone or a blob gone: UNKNOWN.  Not SHAREABLE, or a descriptor
 * not a dma-buf (a memfd, as native context's shared page is; a Venus
 * memfd or opaque descriptor): KIND.  An export or a fault-in that
 * fails: FAILED.  A gfx VM slot's EXPORTX the same (decision 55), its
 * reply EXPORTX_REPLY (type), the two of one shape.
 * Only the reply's send can fail this: -1, errno says why.
 */
static int
frame_export(const uint8_t *buf, uint32_t rtype)
{
	struct vgf_export	 m;
	struct gfx_blob		*b;
	off_t			 size;
	uint32_t		 type = 0;
	int			 fd = -1, rv;

	memcpy(&m, buf, sizeof(m));
	if ((b = blob_find(m.res, NULL)) == NULL || !b->live)
		return (export_reply(rtype, m.hdr.seq, VGF_UNKNOWN, m.res,
		    -1));
	/* An import never goes back to dom0 (decision 5). */
	if (!(b->flags & VGPU_BLOB_FLAG_SHAREABLE) || b->import != 0)
		return (export_reply(rtype, m.hdr.seq, VGF_KIND, m.res,
		    -1));
	if (VENUS) {
		if (b->ftype != VIRGL_RESOURCE_FD_DMABUF)
			return (export_reply(rtype, m.hdr.seq, VGF_KIND, m.res,
			    -1));
		if ((fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0)) == -1)
			return (export_reply(rtype, m.hdr.seq, VGF_FAILED,
			    m.res, -1));
	} else {
		if (virgl_renderer_resource_export_blob(m.res, &type, &fd) != 0)
			return (export_reply(rtype, m.hdr.seq, VGF_FAILED,
			    m.res, -1));
		if (type != VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF) {
			(void)close(fd);
			return (export_reply(rtype, m.hdr.seq, VGF_KIND, m.res,
			    -1));
		}
	}
	if ((size = lseek(fd, 0, SEEK_END)) <= 0 ||
	    fault_in(fd, (uint64_t)size) != 0) {
		(void)close(fd);
		return (export_reply(rtype, m.hdr.seq, VGF_FAILED, m.res,
		    -1));
	}
	rv = export_reply(rtype, m.hdr.seq, VGF_OK, m.res, fd);
	(void)close(fd);
	return (rv);
}

/*
 * MAPX, a gfx VM slot's VMM's (decision 40): the dma-buf of a live
 * MAPPABLE blob of exactly the size, with its cache type, made as MAP
 * makes its descriptor, its pages faulted in.  An id never named or a
 * blob gone: UNKNOWN; not MAPPABLE, another size, or no dma-buf: KIND;
 * the export or the fault-in failed: FAILED.
 */
static int
frame_mapx(const uint8_t *buf)
{
	struct vgf_mapx	 m;
	struct gfx_blob	*b;
	uint32_t	 type = 0, info = 0;
	int		 fd = -1, rv;

	memcpy(&m, buf, sizeof(m));
	if ((b = blob_find(m.res, NULL)) == NULL || !b->live)
		return (mapx_reply(m.hdr.seq, VGF_UNKNOWN, m.res, 0, 0, -1));
	if (!(b->flags & VGPU_BLOB_FLAG_MAPPABLE) || m.size != b->size ||
	    m.pad != 0)
		return (mapx_reply(m.hdr.seq, VGF_KIND, m.res, 0, 0, -1));
	if (VENUS) {
		info = b->cache;
		if (b->ftype != VIRGL_RESOURCE_FD_DMABUF)
			return (mapx_reply(m.hdr.seq, VGF_KIND, m.res, 0, 0,
			    -1));
		if ((fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0)) == -1)
			return (mapx_reply(m.hdr.seq, VGF_FAILED, m.res, 0, 0,
			    -1));
	} else {
		/*
		 * The type its VM's own MAP got, when it has one: the host
		 * keeps an object's type only once virglrenderer maps it,
		 * which this server never asks, so a mode the guest sets
		 * after its MAP (Mesa's GEM_SET_MMAP_MODE comes async) would
		 * give the client another type than the guest's own map has
		 * for it.
		 */
		if (b->cache != 0)
			info = b->cache;
		else if (virgl_renderer_resource_get_map_info(m.res,
		    &info) != 0)
			return (mapx_reply(m.hdr.seq, VGF_FAILED, m.res, 0, 0,
			    -1));
		if (virgl_renderer_resource_export_blob(m.res, &type, &fd) !=
		    0)
			return (mapx_reply(m.hdr.seq, VGF_FAILED, m.res, 0, 0,
			    -1));
		if (type != VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF) {
			(void)close(fd);
			return (mapx_reply(m.hdr.seq, VGF_KIND, m.res, 0, 0,
			    -1));
		}
	}
	info &= VIRGL_RENDERER_MAP_CACHE_MASK;
	if (info < VGW_CACHE_CACHED || info > VGW_CACHE_WC ||
	    fault_in(fd, b->size) != 0) {
		(void)close(fd);
		return (mapx_reply(m.hdr.seq, VGF_FAILED, m.res, 0, 0, -1));
	}
	rv = mapx_reply(m.hdr.seq, VGF_OK, m.res, info, b->size, fd);
	(void)close(fd);
	return (rv);
}
#endif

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
#ifdef GFXVM
		/*
		 * An EXPORT the compositor sent before the guest's first
		 * message: no blob is named yet, UNKNOWN, as dom0's frame
		 * channel answers it.
		 */
		if (type == VGW_EXPORT)
			return (export(buf));
#endif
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
#ifdef GFXVM
	case VGW_EXPORT:
		return (export(buf));
#endif
	default:
		gfx_log("a message the VMM does not send (type %u)", type);
		return (-1);
	}
}

/* The frame channel closed, why said: the wire is served on. */
static void
frame_close(const char *why)
{
	if (g.ffd == -1)
		return;
	gfx_log("the frame channel closed: %s", why);
	(void)close(g.ffd);
	g.ffd = -1;
}

int
gfx_frame(const uint8_t *buf, size_t n)
{
#ifndef GFXVM
	int	rv;

#endif
	if (g.ffd == -1)
		return (-1);
#ifdef GFXVM
	/* The gfx VM's vmm-gfx has no channel (vmm-gfx.c refuses -F). */
	(void)buf;
	(void)n;
	frame_close("the gfx VM's vmm-gfx takes none");
	return (-1);
#else
	if (gfx_slot_role) {
		switch (vgf_check(buf, n)) {
		case VGF_MAPX:
			rv = frame_mapx(buf);
			break;
		case VGF_EXPORTX:
			rv = frame_export(buf, VGF_EXPORTX_REPLY);
			break;
		default:
			frame_close("a message not a MAPX or EXPORTX of its "
			    "length");
			return (-1);
		}
		if (rv != 0) {
			gfx_log("a slot's reply not sent: %s", strerror(errno));
			frame_close("its reply not sent");
			return (-1);
		}
		return (0);
	}
	if (vgf_check(buf, n) != VGF_EXPORT) {
		frame_close("a message not an EXPORT of its length");
		return (-1);
	}
	if (frame_export(buf, VGF_EXPORT_REPLY) != 0) {
		gfx_log("an EXPORT_REPLY not sent: %s", strerror(errno));
		frame_close("its reply not sent");
		return (-1);
	}
	return (0);
#endif
}

int
gfx_start(int fd, int ffd, uint32_t capset, const char *name)
{
	struct sigaction	sa;
	uint32_t		i;

	g.fd = fd;
	g.ffd = ffd;
#ifndef GFXVM
	g.ifd = gfx_screen_ifd;
	g.screen = gfx_screen_ifd != -1;
#else
	g.ifd = -1;
	g.screen = 0;
#endif
	memset(g.imp, 0, sizeof(g.imp));
	g.nimps = 0;
	g.node = -1;
	g.capset = capset;
#ifndef GFXVM
	/* The screen's: native context alone, never Venus. */
	if (g.screen && capset != VGPU_CAPSET_DRM) {
		gfx_log("the screen's vmm-gfx serves native context alone, "
		    "not capset %u", capset);
		frame_close("the server did not start");
		imp_close("the server did not start");
		return (-1);
	}
#endif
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
		frame_close("the server did not start");
#ifndef GFXVM
		imp_close("the server did not start");
#endif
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
			if (VENUS)
				vkr_renderer_destroy_context(g.ctx[i].handle);
			else
				virgl_renderer_context_destroy(
				    g.ctx[i].handle);
			fence_forget(i);
		}
	memset(g.ctx, 0, sizeof(g.ctx));
	/*
	 * Entry by entry: a page of the table never used stays unmade.  A
	 * Venus blob went with its contexts in vkr; its descriptor is ours.
	 */
	for (i = 0; i < GFX_BLOB_HASH; i++) {
		if (g.blob[i].id == 0)
			continue;
		if (g.blob[i].live && VENUS)
			venus_unref(&g.blob[i]);
		else if (g.blob[i].live)
			virgl_renderer_resource_unref(g.blob[i].id);
		memset(&g.blob[i], 0, sizeof(g.blob[i]));
	}
	g.nlive = g.ntomb = 0;
	g.nfds = g.fds_max = 0;
	g.creates = 0;
	g.ready = 0;
	if (g.ffd != -1) {
		(void)close(g.ffd);
		g.ffd = -1;
	}
	/* The imports: their blobs went above, their descriptors here. */
	for (i = 0; i < VGF_IMPORTS_MAX; i++)
		if (g.imp[i].id != 0)
			(void)close(g.imp[i].fd);
	memset(g.imp, 0, sizeof(g.imp));
	g.nimps = 0;
	if (g.ifd != -1) {
		(void)close(g.ifd);
		g.ifd = -1;
	}
	if (g.node != -1) {
		(void)close(g.node);
		g.node = -1;
	}
	if (g.wake[0] != -1) {
		(void)close(g.wake[0]);
		(void)close(g.wake[1]);
		g.wake[0] = g.wake[1] = -1;
	}
}

int
gfx_serve(int fd, int ffd, uint32_t capset, const char *name)
{
	static uint8_t	 buf[VGW_READ_GFX];
	uint8_t		 fbuf[VGF_READ];
	struct pollfd	 pfd[4];
	const char	*why = NULL;
	ssize_t		 n;
	int		 rv = 1;

	if (gfx_start(fd, ffd, capset, name) != 0)
		return (1);
	for (;;) {
		pfd[0].fd = g.fd;
		pfd[0].events = POLLIN;
		pfd[1].fd = g.wake[0];
		pfd[1].events = POLLIN;
		/* None once closed: poll passes over a negative descriptor. */
		pfd[2].fd = g.ffd;
		pfd[2].events = POLLIN;
		pfd[3].fd = g.ifd;
		pfd[3].events = POLLIN;
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		pfd[3].revents = 0;
		if (poll(pfd, 4, -1) == -1) {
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
		/* The frame channel: one EXPORT, between the wire's. */
		if (pfd[2].revents & POLLIN) {
			do {
				n = read(g.ffd, fbuf, sizeof(fbuf));
			} while (n == -1 && errno == EINTR);
			if (n <= 0)
				frame_close("the compositor hung up");
			else
				(void)gfx_frame(fbuf, (size_t)n);
		} else if (pfd[2].revents & (POLLHUP | POLLERR))
			frame_close("the compositor hung up");
#ifndef GFXVM
		/* The import channel: one IMPORT or DROP, between the wire's. */
		if (pfd[3].revents & POLLIN)
			(void)gfx_import();
		else if (pfd[3].revents & (POLLHUP | POLLERR))
			imp_close("swm-wl hung up");
#endif
	}
	gfx_log("ended: %s; %llu messages, %llu refused, %llu dropped, %llu "
	    "submits dropped, %llu submits failed, %llu fences failed, %llu "
	    "maps, %llu imports failed, %llu exports, %llu exports refused, "
	    "%llu mapxs, %llu mapxs refused, %llu imports, %llu imports "
	    "refused, %llu drops",
	    why, (unsigned long long)g.st.msgs,
	    (unsigned long long)g.st.refused, (unsigned long long)g.st.dropped,
	    (unsigned long long)g.st.submit_dropped,
	    (unsigned long long)g.st.submit_failed,
	    (unsigned long long)g.st.fence_failed,
	    (unsigned long long)g.st.maps,
	    (unsigned long long)g.st.imports_failed,
	    (unsigned long long)g.st.exports,
	    (unsigned long long)g.st.exports_refused,
	    (unsigned long long)g.st.mapxs,
	    (unsigned long long)g.st.mapxs_refused,
	    (unsigned long long)g.st.imports,
	    (unsigned long long)g.st.imports_refused,
	    (unsigned long long)g.st.drops);
	gfx_stop();
	return (rv);
}
