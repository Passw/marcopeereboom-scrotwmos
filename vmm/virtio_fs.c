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
 * virtio_fs — virtio-mmio (v2) shared filesystem (virtio-fs, spec 5.11).
 *
 * The transport, and only the transport: a FUSE request is FUSE over a
 * virtqueue.  The launcher opens the share directory, validates it, and
 * hands us the descriptor; we never see a path.  The guest mounts the
 * tag "share" and its kernel FUSE client posts requests; we gather each
 * chain's device-readable bytes into one buffer, hand them to the
 * confined FUSE server (vmm/fuse_srv.c) rooted on the share dirfd, and
 * scatter the reply into the chain's device-writable bytes.  Every
 * decision about what the request may reach is the server's; this file
 * only moves bytes and answers the ring.
 *
 * Threading: no io thread (virtio-blk has one).  Every access is an MMIO exit
 * on whichever vcpu thread took it, under the device's mutex, and a
 * request is served synchronously inside the QueueNotify exit -- the
 * FUSE server's scratch (vfs_req, vfs_rep) with it.
 *
 * Trust boundary: the ring is the guest's and hostile, walked by
 * virtqueue.c so every buffer is inside guest RAM before a byte moves;
 * the request bytes are the guest's and hostile, parsed by the FUSE
 * server, which bounds every length and confines every path.  A chain
 * with no reply buffer, or a request larger than the negotiated
 * maximum, is consumed with a zero-length used element -- the guest
 * gets its descriptor back and no reply, which is what a FORGET (no
 * reply by design) and a malformed request both deserve.  The class's
 * two queues, hiprio (FORGET/INTERRUPT) and the one request queue, are
 * drained the same way; the server answers what it implements and
 * ENOSYS for the rest.
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/fuse_srv.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>


#define VFS_VENDOR	0x006d7773	/* "swm" */
#define VFS_NQUEUES	2		/* hiprio (0) and one request queue (1) */
#define VFS_NSEGS	VFS_QUEUE_MAX	/* a chain fills the ring at most */
#define VFS_TAG		"share"		/* what the guest mounts */

static struct {
	pthread_mutex_t		mtx;		/* any vcpu's MMIO */
	int			enabled;
	int			root_fd;	/* the share dirfd; -1 = none */
	struct vfs_server	*srv;

	struct vmmio		t;		/* the transport */
	struct vq		q[VFS_NQUEUES];

	struct vq_seg		segs[VFS_NSEGS];
} vf = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.root_fd = -1,
};

/* The mount tag and num_request_queues, as the driver reads config. */
static uint8_t	vfs_config[VFS_CFG_NUM_QUEUES + 4];
/* One request in, one reply out; single-threaded, so one of each. */
static uint8_t	vfs_req[VFS_MSG_MAX];
static uint8_t	vfs_rep[VFS_MSG_MAX];

/* The ring lied; vq_wedge() halts the guest.  Ours is the share. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vf.t.status, "virtio-fs", what);
}

/*
 * Serve one framed chain: gather the device-readable segments into the
 * request buffer, ask the server, and scatter its reply across the
 * device-writable segments.  *used is how many bytes of writable buffer
 * the reply filled -- zero when there is no reply (a FORGET, or a
 * request too large or too malformed to frame), which still returns the
 * chain to the guest.
 */
static void
serve_chain(uint32_t n, uint32_t *used)
{
	size_t		rlen = 0, outcap = 0, outlen = 0, off;
	uint32_t	i;

	*used = 0;
	for (i = 0; i < n; i++) {			/* the request */
		if (vf.segs[i].write)
			continue;
		if (vf.segs[i].len > sizeof(vfs_req) - rlen)
			return;			/* larger than we accept: drop */
		memcpy(vfs_req + rlen, vf.segs[i].p, vf.segs[i].len);
		rlen += vf.segs[i].len;
	}
	for (i = 0; i < n; i++)				/* the reply capacity */
		if (vf.segs[i].write)
			outcap += vf.segs[i].len;
	if (outcap > sizeof(vfs_rep))
		outcap = sizeof(vfs_rep);
	if (vfs_serve(vf.srv, vfs_req, rlen, vfs_rep, outcap, &outlen) != 0)
		return;				/* no reply to frame; drop */
	if (outlen > outcap)			/* the server must not; do not trust it */
		outlen = outcap;
	off = 0;
	for (i = 0; i < n && off < outlen; i++) {	/* scatter the reply */
		size_t	take;

		if (!vf.segs[i].write)
			continue;
		take = outlen - off;
		if (take > vf.segs[i].len)
			take = vf.segs[i].len;
		memcpy(vf.segs[i].p, vfs_rep + off, take);
		off += take;
	}
	*used = (uint32_t)off;
}

/*
 * A queue, one ring's worth per pass.  Both the hiprio and the request
 * queue are drained the same way; a stop that arrived is honoured
 * between chains, and a chain not yet served is not consumed.
 */
static void
viofs_drain(struct vm *vm, uint32_t qi)
{
	struct vq	*q;
	uint32_t	 k, n, used;
	uint16_t	 head;
	int		 rv, irq = 0;

	if (qi >= VFS_NQUEUES)
		return;
	q = &vf.q[qi];
	for (k = 0; k < q->num && vq_live(q, vf.t.status) && !vm_stopping();
	    k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vf.segs, VFS_NSEGS, &n) != 0) {
			wedge(vm, "descriptor chain");
			break;
		}
		serve_chain(n, &used);
		rv = vq_used(vm, q, head, used);
		if (rv < 0) {
			wedge(vm, "used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		vmmio_fire(vm, &vf.t, INT_VRING);
}

static void
notify(struct vm *vm, void *dev, uint32_t q)
{
	(void)dev;
	viofs_drain(vm, q);
}

/*
 * Config space, the tag and the queue count: the driver reads it byte
 * at a time, so a read is answered at any width from the image, zero
 * past it.  Read-only.
 */
static void
config(void *dev, uint64_t off, uint32_t len, uint8_t *data, int is_write)
{
	uint32_t	i;

	(void)dev;
	if (is_write)
		return;
	memset(data, 0, len);
	for (i = 0; i < len && off + i < sizeof(vfs_config); i++)
		data[i] = vfs_config[off + i];
}

static const struct vmmio_ops mmio_ops = {
	.config = config,
	.notify = notify,
};

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.  The
 * offset is bounded before it selects anything.
 */
int
viofs_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	if (!vf.enabled || addr < VFS_MMIO_BASE ||
	    addr - VFS_MMIO_BASE >= VFS_MMIO_SIZE)
		return (0);
	return (vmmio_access(vm, &vf.t, addr - VFS_MMIO_BASE, len, data,
	    is_write));
}

/*
 * The share is a directory the launcher opened and validated; a path
 * never reaches us.  Refused before the guest exists if it is not a
 * directory -- the only check there is, since the monitor did the rest.
 */
static int
share_check(int fd)
{
	struct stat	st;

	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
		warnx("share fd %d is not a directory", fd);
		return (-1);
	}
	return (0);
}

int
viofs_check_fd(int fd)
{
	return (share_check(fd));
}

#define VFS_FD_RESERVE	64		/* bus, kvm, fb, disk, stdio, blob... */

/*
 * Take the share: root the FUSE server on the dirfd and publish the
 * tag.  The server dup's what it needs from root_fd and never closes
 * it; we hold it for the device's life and close it in viofs_stop.
 * Its ceilings fit the VMM's descriptors before seccomp, which forbids
 * setrlimit.
 */
int
viofs_start(struct vm *vm, int root_fd, uint32_t share_gid)
{
	uint32_t	nq = 1;			/* one request queue */

	(void)vm;
	if (share_check(root_fd) != 0)
		return (-1);
	/*
	 * The server allocates as it serves -- the inode and handle tables
	 * grow and fdopendir takes a buffer -- and the VMM's seccomp filter
	 * allows brk but not mmap, so pin malloc to the heap before the
	 * first such allocation.  M_MMAP_MAX stops the large-chunk mmap;
	 * M_ARENA_MAX pins every thread to the brk main arena, so the pin
	 * holds even if serving ever moves off the main thread.
	 */
	(void)mallopt(M_MMAP_MAX, 0);
	(void)mallopt(M_ARENA_MAX, 1);
	vf.srv = vfs_server_new(root_fd);
	if (vf.srv == NULL) {
		warnx("virtio-fs: cannot root the share server on fd %d",
		    root_fd);
		return (-1);
	}
	vfs_server_fit_limits(vf.srv, VFS_FD_RESERVE);
	vfs_server_set_share_gid(vf.srv, share_gid, (uint32_t)getegid());
	memset(vfs_config, 0, sizeof(vfs_config));
	memcpy(vfs_config, VFS_TAG, sizeof(VFS_TAG) - 1);	/* NUL-padded */
	memcpy(vfs_config + VFS_CFG_NUM_QUEUES, &nq, sizeof(nq));
	vf.t.ops = &mmio_ops;
	vf.t.dev = &vf;
	vf.t.name = "virtio-fs";
	vf.t.id = VMMIO_ID_FS;
	vf.t.vendor = VFS_VENDOR;
	vf.t.features = vf.t.must = 0;	/* VERSION_1 and nothing else */
	vf.t.queue_max = VFS_QUEUE_MAX;
	vf.t.nq = VFS_NQUEUES;
	vf.t.q = vf.q;
	vf.t.irq = VFS_IRQ;
	vf.t.mtx = &vf.mtx;
	vmmio_reset(&vf.t);
	vf.root_fd = root_fd;
	vf.enabled = 1;
	return (0);
}

void
viofs_stop(void)
{
	if (!vf.enabled)
		return;
	vf.enabled = 0;
	vfs_server_free(vf.srv);
	vf.srv = NULL;
	if (vf.root_fd >= 0)
		(void)close(vf.root_fd);
	vf.root_fd = -1;
}
