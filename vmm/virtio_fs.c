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

#include <sys/resource.h>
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
#define VF_WORDS	2		/* 64 feature bits, two selectors */
#define VFS_TAG		"share"		/* what the guest mounts */

/*
 * The negotiated ceiling is 1 MiB (fuse_srv's FUSE_INIT max_write), so
 * a request is a header plus at most that, and a reply likewise.  One
 * page of slack covers the fixed headers.
 */
#define VFS_BUF_MAX	((1U << 20) + 4096)

static struct {
	pthread_mutex_t		mtx;		/* any vcpu's MMIO */
	int			enabled;
	int			root_fd;	/* the share dirfd; -1 = none */
	struct vfs_server	*srv;

	uint32_t		status;
	uint32_t		dev_feat_sel;
	uint32_t		drv_feat_sel;
	uint32_t		drv_feat[VF_WORDS];
	uint32_t		queue_sel;
	uint32_t		isr;
	struct vq		q[VFS_NQUEUES];

	struct vq_seg		segs[VFS_NSEGS];
} vf = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.root_fd = -1,
};

/* The mount tag and num_request_queues, as the driver reads config. */
static uint8_t	vfs_config[VFS_CFG_NUM_QUEUES + 4];
/* One request in, one reply out; single-threaded, so one of each. */
static uint8_t	vfs_req[VFS_BUF_MAX];
static uint8_t	vfs_rep[VFS_BUF_MAX];

/* The used-buffer interrupt: note it in the isr, then raise the line. */
static void
raise_irq(struct vm *vm)
{
	vf.isr |= INT_VRING;
	vq_irq(vm, VFS_IRQ, 1);
}

/* The ring lied; vq_wedge() halts the guest.  Ours is the share. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vf.status, "virtio-fs", what);
}

/*
 * Device reset: status 0 from the driver, or power-on.  What the driver
 * negotiated is forgotten; the server, its dirfd and its live inodes
 * are not the driver's and stay.
 */
static void
viofs_reset(void)
{
	memset(vf.q, 0, sizeof(vf.q));
	memset(vf.drv_feat, 0, sizeof(vf.drv_feat));
	vf.status = 0;
	vf.isr = 0;
	vf.dev_feat_sel = 0;
	vf.drv_feat_sel = 0;
	vf.queue_sel = 0;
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
	for (k = 0; k < q->num && vq_live(q, vf.status) && !vm_stopping();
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
		raise_irq(vm);
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what we offered -- VERSION_1 and nothing else;
 * NEEDS_RESET is the device's bit, never the driver's, and once set it
 * outlives every write but zero.
 */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		viofs_reset();
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vf.drv_feat[0] != 0 || vf.drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	vf.status = v | (vf.status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Register reads.  virtio-fs offers no device-specific feature bits,
 * only VERSION_1 in the high word; the config space (the tag and the
 * queue count) is read separately, byte-wise, in viofs_mmio.
 */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vf.queue_sel < VFS_NQUEUES ?
	    &vf.q[vf.queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_FS);
	case R_VENDOR_ID:
		return (VFS_VENDOR);
	case R_DEV_FEAT:
		return (vf.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VFS_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vf.isr);
	case R_STATUS:
		return (vf.status);
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vf.queue_sel < VFS_NQUEUES ?
	    &vf.q[vf.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vf.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vf.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vf.drv_feat_sel < VF_WORDS)
			vf.drv_feat[vf.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vf.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		viofs_drain(vm, v);
		break;
	case R_INT_ACK:
		vf.isr &= ~v;
		if (vf.isr == 0)
			vq_irq(vm, VFS_IRQ, 0);
		break;
	case R_STATUS:
		status_write(v);
		break;
	case R_QUEUE_NUM:
	case R_QUEUE_READY:
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		if (q != NULL)
			vq_queue_write(vm, q, off, v, VFS_QUEUE_MAX,
			    &vf.status, "virtio-fs");
		break;
	default:
		break;
	}
}

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.  The
 * register block takes 32-bit accesses only, as the others do; the
 * config space (the tag) is read by the driver byte at a time, so a
 * read there is answered at any width from the config image.  Config is
 * read-only.  The offset is bounded before it selects anything.
 */
int
viofs_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	uint64_t	off;
	uint32_t	v;

	if (!vf.enabled || addr < VFS_MMIO_BASE ||
	    addr - VFS_MMIO_BASE >= VFS_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	off = addr - VFS_MMIO_BASE;

	(void)pthread_mutex_lock(&vf.mtx);

	if (!is_write && off >= R_CONFIG &&
	    off - R_CONFIG < sizeof(vfs_config)) {
		size_t	base = (size_t)(off - R_CONFIG), i;

		memset(data, 0, len);
		for (i = 0; i < len && base + i < sizeof(vfs_config); i++)
			data[i] = vfs_config[base + i];
		(void)pthread_mutex_unlock(&vf.mtx);
		return (1);
	}
	if (is_write) {
		if (len == sizeof(v) && off < R_CONFIG) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, off, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v) && off < R_CONFIG) {
			v = mmio_read(off);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(&vf.mtx);
	return (1);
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

/*
 * Take the share: root the FUSE server on the dirfd and publish the
 * tag.  The server dup's what it needs from root_fd and never closes
 * it; we hold it for the device's life and close it in viofs_stop.
 */
/*
 * Fit the server's ceilings to the descriptor budget.  The server holds
 * one fd per live inode and one per open handle, so raise RLIMIT_NOFILE
 * to cover the built-in caps plus the VMM's own descriptors; where the
 * hard limit will not allow that, clamp the caps to what the soft limit
 * affords, two inodes to one handle as the defaults are.  Runs before
 * seccomp, which forbids setrlimit.
 */
#define VFS_FD_RESERVE	64		/* bus, kvm, fb, disk, stdio, blob... */

static void
viofs_fit_limits(struct vfs_server *s)
{
	struct rlimit	rl;
	rlim_t		want = VFS_MAX_INODES + VFS_MAX_HANDLES + VFS_FD_RESERVE;
	size_t		mi = VFS_MAX_INODES, mh = VFS_MAX_HANDLES, budget;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		return;			/* set_limits keeps the built-in caps */
	if (rl.rlim_cur < want) {
		rl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
		(void)setrlimit(RLIMIT_NOFILE, &rl);
		(void)getrlimit(RLIMIT_NOFILE, &rl);
	}
	if (rl.rlim_cur < want) {	/* still short: scale the caps down */
		budget = rl.rlim_cur > VFS_FD_RESERVE ?
		    (size_t)rl.rlim_cur - VFS_FD_RESERVE : 0;
		mi = budget * 2 / 3;
		mh = budget - mi;
		if (mi == 0)		/* 0 is set_limits' "keep default"; */
			mi = 1;		/* floor so the clamp is not defeated */
		if (mh == 0)
			mh = 1;
	}
	vfs_server_set_limits(s, mi, mh);
}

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
	viofs_fit_limits(vf.srv);
	vfs_server_set_share_gid(vf.srv, share_gid, (uint32_t)getegid());
	memset(vfs_config, 0, sizeof(vfs_config));
	memcpy(vfs_config, VFS_TAG, sizeof(VFS_TAG) - 1);	/* NUL-padded */
	memcpy(vfs_config + VFS_CFG_NUM_QUEUES, &nq, sizeof(nq));
	viofs_reset();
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
