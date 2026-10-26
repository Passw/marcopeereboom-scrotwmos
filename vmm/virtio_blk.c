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
 * virtio_blk — virtio-mmio (v2) block device over one host file.
 *
 * The launcher opens the file and hands us the descriptor; we never
 * see a path.  The guest sees /dev/vda, capacity is the file's size
 * in 512-byte sectors, and the host maps bytes: what filesystem the
 * guest puts on them is the guest's business.  FLUSH is fdatasync(2)
 * when there is something to sync, so what a guest fsyncs is on the
 * host's disk when the request comes back, and a guest that is killed
 * loses only what it had not synced, exactly as on real hardware.
 * The file is leased for the VMM's lifetime: a second VMM handed the
 * same file is refused before its guest exists.
 *
 * Threading: an io thread for each disk.  Every register
 * access is an MMIO exit on whichever vcpu thread took it, under the
 * device's mutex, as the console's and the net's are.  QueueNotify only
 * wakes the disk's thread, which serves the ring in order, one request at
 * a time, with preadv(2)/pwritev(2) straight into the guest's buffers,
 * and raises the interrupt after each pass.  The mutex is held while the
 * thread reads and writes the ring, never across the disk's syscalls, so
 * a vcpu reading InterruptStatus or acking never waits for the host's
 * disk: a place whose flush takes minutes stalls the guest's I/O, not
 * its vcpus.  The ring's layout changes only after a QueueReady write,
 * and a reset clears it: both wait for the request in flight, and a
 * chain not yet served stays unconsumed.
 *
 * Trust boundary: as the console's, and this device is the newer and
 * larger guest-to-host surface, because a request names sectors and
 * lengths as well as buffers.  The ring is walked by virtqueue.c, so
 * every buffer is inside guest RAM before a byte moves.  A request is
 * read the way the spec insists a device reads one (2.7.4): the
 * header is the first sixteen device-readable bytes wherever the
 * descriptors put them, the status byte is the last byte of the last
 * descriptor, which must be device-writable, and the data is what
 * lies between.  A chain that has no such header or no such status
 * byte cannot be answered and is a lie: the guest is halted as
 * hostile.  A request that is well-formed but wrong — a sector past
 * the end, a length that is not whole sectors or larger than we ever
 * offered to take, a buffer pointing the wrong way — is answered with
 * IOERR and touches nothing, because a driver bug is not a compromise
 * and the driver deserves to hear about it.  A type we do not serve
 * is UNSUPP.
 */

#define _GNU_SOURCE	/* F_OFD_SETLK */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>


#define VBLK_VENDOR	0x006d7773	/* "swm" */
#define VBLK_NQUEUES	1
#define VBLK_NDEVS	2		/* -b, -r */
#define VBLK_ID		"swm-vblk"	/* what GET_ID answers */
#define VBLK_ID_LEN	20		/* the buffer the spec sizes for it */
#define VBLK_NSEGS	VBLK_QUEUE_MAX	/* a chain fills the ring at most */
#define VF_WORDS	2		/* 64 feature bits, two selectors */

#define VBLK_FEATURES	(VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_FLUSH)
/* Read-only: no flush, as there is nothing to sync. */
#define VBRO_FEATURES	(VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_RO)

struct vblk {
	pthread_mutex_t	mtx;		/* any vcpu's MMIO access */
	pthread_cond_t	cv;		/* kick, busy and quit changed */
	pthread_t	thr;		/* the io thread, when have_thr */
	int		have_thr;
	struct vm	*vm;
	int		kick;		/* a QueueNotify not yet served */
	int		busy;		/* a pass under way, the mutex out */
	int		hold;		/* a reset or QueueReady waits */
	int		quit;
	uint64_t	base;		/* its window */
	uint32_t	irq;
	uint32_t	features;	/* what it offers, word 0 */
	int		ro;		/* -r: no write reaches the file */
	int		enabled;
	int		fd;
	uint64_t	capacity;	/* sectors */
	int		dirty;		/* written since the last fdatasync */
	int		refused;	/* the first refusal was logged */
	/*
	 * A flush failed: the kernel told this fd of a lost write once,
	 * and its next fdatasync says 0 over it.  So the disk's for good:
	 * every later flush and write IOERR, never an OK over the loss.
	 */
	int		lost;
	/*
	 * O_DIRECT (the backup VM's place disk): every request through
	 * one bounce buffer of VBLK_REQ_MAX, page-aligned, its offset and
	 * length whole blocks of blk bytes (the disk's own alignment).
	 */
	int		direct;
	uint32_t	blk;
	uint8_t		*bounce;

	uint32_t	status;
	uint32_t	dev_feat_sel;
	uint32_t	drv_feat_sel;
	uint32_t	drv_feat[VF_WORDS];
	uint32_t	queue_sel;
	uint32_t	isr;
	struct vq	q[VBLK_NQUEUES];

	/*
	 * The chain being served, one request at a time by design: the
	 * descriptors as walked, then the data as an iovec with the
	 * header and status byte carved out, however the driver framed
	 * them.
	 */
	struct vq_seg	segs[VBLK_NSEGS];
	struct iovec	iov[VBLK_NSEGS];
	uint32_t	niov;
	uint64_t	total;		/* data bytes */
	uint64_t	readable;	/* of which device-readable */
	uint64_t	writable;	/* of which device-writable */
	int		oversize;	/* a data segment over SIZE_MAX */
};

/* The disk (-b), and the read-only one (-r) beside it. */
static struct vblk vbs[VBLK_NDEVS] = {
	{ .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
	  .fd = -1, .base = VBLK_MMIO_BASE, .irq = VBLK_IRQ,
	  .features = VBLK_FEATURES },
	{ .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
	  .fd = -1, .base = VBRO_MMIO_BASE, .irq = VBRO_IRQ,
	  .features = VBRO_FEATURES, .ro = 1 },
};

/* The used-buffer interrupt: note it in the isr, then raise the line. */
static void
raise_irq(struct vblk *vb, struct vm *vm)
{
	vb->isr |= INT_VRING;
	vq_irq(vm, vb->irq, 1);
}

/* The ring lied; vq_wedge() says what that means.  Ours is the disk. */
static void
wedge(struct vblk *vb, struct vm *vm, const char *what)
{
	vq_wedge(vm, &vb->status, "virtio-blk", what);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten.  The file, its capacity, its lease
 * and what is unsynced in it are not the driver's: they stay.
 */
static void
vblk_reset(struct vblk *vb)
{
	memset(vb->q, 0, sizeof(vb->q));
	memset(vb->drv_feat, 0, sizeof(vb->drv_feat));
	vb->status = 0;
	vb->isr = 0;
	vb->dev_feat_sel = 0;
	vb->drv_feat_sel = 0;
	vb->queue_sel = 0;
}

/*
 * transfer's O_DIRECT path: the guest's buffers gathered into the bounce
 * buffer and written, or the bounce read and scattered to them.  The
 * offset and length are whole blocks (execute refused any other).
 */
static int
transfer_direct(struct vblk *vb, int to_file, off_t off)
{
	ssize_t	rv;
	size_t	at, n;
	uint32_t i;

	if (to_file)
		for (i = 0, at = 0; i < vb->niov; at += vb->iov[i++].iov_len)
			memcpy(vb->bounce + at, vb->iov[i].iov_base,
			    vb->iov[i].iov_len);
	for (;;) {
		rv = to_file ? pwrite(vb->fd, vb->bounce, (size_t)vb->total,
		    off) : pread(vb->fd, vb->bounce, (size_t)vb->total, off);
		if (rv < 0 && errno == EINTR)
			continue;
		break;
	}
	if (rv < 0 || (uint64_t)rv != vb->total)
		return (-1);
	if (!to_file)
		for (i = 0, at = 0; i < vb->niov; at += n, i++) {
			n = vb->iov[i].iov_len;
			memcpy(vb->iov[i].iov_base, vb->bounce + at, n);
		}
	return (0);
}

/*
 * Move the whole request between the file and the guest's buffers at
 * the sector offset.  -1 on any short or failed transfer: a regular
 * file inside its size has no honest reason for either, and a
 * partial answer would be a lie to the guest about its own data.
 * A write marks the file dirty before it is attempted, because a
 * failed write may still have landed in part.
 */
static int
transfer(struct vblk *vb, int to_file, uint64_t sector)
{
	ssize_t	rv;
	off_t	off;

	/* Inside capacity, so inside the file's size, so inside off_t. */
	off = sector * VBLK_SECTOR;
	if (to_file)
		vb->dirty = 1;
	if (vb->direct)
		return (transfer_direct(vb, to_file, off));
	for (;;) {
		rv = to_file ? pwritev(vb->fd, vb->iov, (int)vb->niov, off) :
		    preadv(vb->fd, vb->iov, (int)vb->niov, off);
		if (rv < 0 && errno == EINTR)
			continue;
		break;
	}
	return (rv >= 0 && (uint64_t)rv == vb->total ? 0 : -1);
}

/*
 * Serve one framed request: the header, and the data laid out in
 * vb->iov.  The answer is the status byte, plus how many bytes of
 * device-writable buffer we filled for the used element.  Every
 * refusal is decided before a byte moves.
 */
static uint8_t
execute(struct vblk *vb, const struct virtio_blk_req *hdr,
    uint32_t *filled)
{
	uint64_t	sectors;
	uint32_t	i, len, off;
	uint8_t		id[VBLK_ID_LEN];
	int		to_file;

	*filled = 0;
	switch (hdr->type) {
	case VIRTIO_BLK_T_IN:
	case VIRTIO_BLK_T_OUT:
		to_file = hdr->type == VIRTIO_BLK_T_OUT;
		/* Read-only: refused before a syscall; the fd refuses too. */
		if (to_file && (vb->ro || vb->lost))
			return (VIRTIO_BLK_S_IOERR);
		if ((to_file ? vb->writable : vb->readable) != 0 ||
		    vb->oversize)
			return (VIRTIO_BLK_S_IOERR);
		if (vb->total == 0 || vb->total % VBLK_SECTOR != 0 ||
		    vb->total > VBLK_REQ_MAX)
			return (VIRTIO_BLK_S_IOERR);
		sectors = vb->total / VBLK_SECTOR;
		if (hdr->sector >= vb->capacity ||
		    sectors > vb->capacity - hdr->sector)
			return (VIRTIO_BLK_S_IOERR);
		/* O_DIRECT: whole blocks or nothing, before a syscall. */
		if (vb->direct && ((hdr->sector * VBLK_SECTOR) % vb->blk != 0 ||
		    vb->total % vb->blk != 0))
			return (VIRTIO_BLK_S_IOERR);
		if (transfer(vb, to_file, hdr->sector) != 0)
			return (VIRTIO_BLK_S_IOERR);
		if (!to_file)
			*filled = (uint32_t)vb->total;
		return (VIRTIO_BLK_S_OK);
	case VIRTIO_BLK_T_FLUSH:
		/* No data, and the spec has the driver name sector 0. */
		if (vb->ro || vb->total != 0 || hdr->sector != 0 || vb->lost)
			return (VIRTIO_BLK_S_IOERR);
		if (!vb->dirty)
			return (VIRTIO_BLK_S_OK);
		if (fdatasync(vb->fd) != 0) {
			vb->lost = 1;
			return (VIRTIO_BLK_S_IOERR);
		}
		vb->dirty = 0;
		return (VIRTIO_BLK_S_OK);
	case VIRTIO_BLK_T_GET_ID:
		/* The spec sizes the answer at twenty bytes, NUL-padded. */
		if (vb->readable != 0)
			return (VIRTIO_BLK_S_IOERR);
		memset(id, 0, sizeof(id));
		memcpy(id, VBLK_ID, sizeof(VBLK_ID));
		off = 0;
		for (i = 0; i < vb->niov && off < sizeof(id); i++) {
			len = (uint32_t)vb->iov[i].iov_len;
			if (len > sizeof(id) - off)
				len = (uint32_t)(sizeof(id) - off);
			memcpy(vb->iov[i].iov_base, id + off, len);
			off += len;
		}
		*filled = off;
		return (VIRTIO_BLK_S_OK);
	default:
		return (VIRTIO_BLK_S_UNSUPP);
	}
}

/*
 * Frame the chain the driver posted (spec 2.7.4): copy the header
 * out of the first sixteen device-readable bytes, take the status
 * byte as the last byte of the last descriptor, and lay the rest out
 * as data in vb->iov with its direction and size accounted.  -1 when
 * the chain cannot be answered: fewer than sixteen readable bytes in
 * front, or a last descriptor the device may not write.
 */
static int
frame(struct vblk *vb, uint32_t n, struct virtio_blk_req *hdr,
    uint8_t **status)
{
	const struct vq_seg	*s;
	uint32_t		 si, so, off, take, len;

	si = so = off = 0;
	while (off < sizeof(*hdr)) {
		if (si >= n || vb->segs[si].write)
			return (-1);
		s = &vb->segs[si];
		take = (uint32_t)sizeof(*hdr) - off;
		if (take > s->len - so)
			take = s->len - so;
		if (take > 0)
			memcpy((uint8_t *)hdr + off, s->p + so, take);
		off += take;
		so += take;
		if (so == s->len) {
			si++;
			so = 0;
		}
	}
	s = &vb->segs[n - 1];
	if (!s->write || s->len == 0)
		return (-1);
	*status = s->p + s->len - 1;

	vb->niov = 0;
	vb->total = vb->readable = vb->writable = 0;
	vb->oversize = 0;
	for (; si < n; si++, so = 0) {
		s = &vb->segs[si];
		len = s->len - so;
		if (si == n - 1)
			len--;		/* the status byte */
		if (len == 0)
			continue;
		if (len > VBLK_SIZE_MAX)
			vb->oversize = 1;
		vb->iov[vb->niov].iov_base = s->p + so;
		vb->iov[vb->niov].iov_len = len;
		vb->niov++;
		vb->total += len;
		if (s->write)
			vb->writable += len;
		else
			vb->readable += len;
	}
	return (0);
}

/*
 * A chain the driver posted: frame it, serve it, answer in the
 * status byte, and say how much of the guest's writable buffer we
 * filled, the status byte included.  A refusal is the driver's to
 * see, in the status byte; the first one is also said here, once per
 * VMM, because a driver bug is otherwise invisible from the host and
 * a hostile guest must not get a log line per request.
 */
static int
request(struct vblk *vb, uint32_t n, uint32_t *used)
{
	struct virtio_blk_req	hdr;
	uint8_t			*status;
	uint32_t		filled;
	uint8_t			st;

	if (frame(vb, n, &hdr, &status) != 0)
		return (-1);
	st = execute(vb, &hdr, &filled);
	if (st != VIRTIO_BLK_S_OK && !vb->refused) {
		vb->refused = 1;
		warnx("virtio-blk: refused a request: type %u sector %llu, "
		    "status %u", hdr.type, (unsigned long long)hdr.sector, st);
	}
	*status = st;
	*used = filled + 1;
	return (0);
}

/*
 * The request queue, one ring's worth per pass, on the io thread with
 * the mutex held, let go only while a request is served.  A pass can be
 * a ring's worth of megabytes of I/O, so a stop that arrived — TERM, the
 * deadline, a halt — or a reset that waits is honoured between chains
 * rather than after the whole pass; a chain not yet served is not
 * consumed, so nothing is lost by leaving.
 */
static void
vblk_drain(struct vblk *vb, struct vm *vm)
{
	struct vq	*q = &vb->q[0];
	uint32_t	 k, n, used;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, vb->status) && !vm_stopping() &&
	    !vb->hold && !vb->quit; k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vb, vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vb->segs, VBLK_NSEGS, &n) != 0) {
			wedge(vb, vm, "descriptor chain");
			break;
		}
		/* The ring's layout holds: QueueReady and reset wait (busy). */
		(void)pthread_mutex_unlock(&vb->mtx);
		rv = request(vb, n, &used);
		(void)pthread_mutex_lock(&vb->mtx);
		if (rv != 0) {
			wedge(vb, vm, "request framing");
			break;
		}
		rv = vq_used(vm, q, head, used);
		if (rv < 0) {
			wedge(vb, vm, "used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		raise_irq(vb, vm);
}

/* The disk's io thread: each kick a pass, until quit. */
static void *
vblk_thread(void *arg)
{
	struct vblk	*vb = arg;

	(void)pthread_mutex_lock(&vb->mtx);
	while (!vb->quit) {
		if (!vb->kick || vb->hold) {
			(void)pthread_cond_wait(&vb->cv, &vb->mtx);
			continue;
		}
		vb->kick = 0;
		vb->busy = 1;
		vblk_drain(vb, vb->vm);
		vb->busy = 0;
		(void)pthread_cond_broadcast(&vb->cv);
	}
	(void)pthread_mutex_unlock(&vb->mtx);
	return (NULL);
}

/*
 * The request in flight served before a reset or QueueReady changes the
 * ring under it; the mutex held, as the caller's.  The thread stops
 * between chains for it (hold).
 */
static void
vblk_idle(struct vblk *vb)
{
	vb->hold++;
	while (vb->busy)
		(void)pthread_cond_wait(&vb->cv, &vb->mtx);
	vb->hold--;
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what we offered; NEEDS_RESET is the device's bit,
 * never the driver's to set, and once we set it, it outlives every
 * write but zero.
 */
static void
status_write(struct vblk *vb, uint32_t v)
{
	if (v == 0) {
		vblk_idle(vb);
		vblk_reset(vb);
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vb->drv_feat[0] != vb->features ||
	    vb->drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	vb->status = v | (vb->status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Register reads.  The config space holds the capacity as two 32-bit
 * halves and the two limits the driver reads for the features it
 * accepted; the driver reads nothing wider than 32 bits for any of
 * them, so 32-bit accesses are the whole interface.  Everything not
 * listed reads as zero.
 */
static uint32_t
mmio_read(struct vblk *vb, uint64_t off)
{
	const struct vq	*q = vb->queue_sel < VBLK_NQUEUES ?
	    &vb->q[vb->queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_BLOCK);
	case R_VENDOR_ID:
		return (VBLK_VENDOR);
	case R_DEV_FEAT:
		if (vb->dev_feat_sel == 0)
			return (vb->features);
		return (vb->dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VBLK_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vb->isr);
	case R_STATUS:
		return (vb->status);
	case R_CONFIG + VBLK_CFG_CAPACITY:
		return ((uint32_t)vb->capacity);
	case R_CONFIG + VBLK_CFG_CAPACITY + 4:
		return ((uint32_t)(vb->capacity >> 32));
	case R_CONFIG + VBLK_CFG_SIZE_MAX:
		return (VBLK_SIZE_MAX);
	case R_CONFIG + VBLK_CFG_SEG_MAX:
		return (VBLK_SEG_MAX);
	case R_CONFIG + VBLK_CFG_BLK_SIZE:
		return (vb->direct ? vb->blk : VBLK_SECTOR);
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vblk *vb, struct vm *vm, uint64_t off,
    uint32_t v)
{
	struct vq	*q = vb->queue_sel < VBLK_NQUEUES ?
	    &vb->q[vb->queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vb->dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vb->drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vb->drv_feat_sel < VF_WORDS)
			vb->drv_feat[vb->drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vb->queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v == 0) {
			vb->kick = 1;
			(void)pthread_cond_broadcast(&vb->cv);
		}
		break;
	case R_INT_ACK:
		vb->isr &= ~v;
		if (vb->isr == 0)
			vq_irq(vm, vb->irq, 0);
		break;
	case R_STATUS:
		status_write(vb, v);
		break;
	case R_QUEUE_READY:
		vblk_idle(vb);
		/* FALLTHROUGH */
	case R_QUEUE_NUM:
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		if (q != NULL)
			vq_queue_write(vm, q, off, v, VBLK_QUEUE_MAX,
			    &vb->status, "virtio-blk");
		break;
	default:
		break;
	}
}

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.
 * virtio-mmio registers are 32-bit; any other width reads as zero and
 * writes to nowhere.  The offset is bounded before it selects
 * anything, so the guest cannot reach past the window.
 */
int
vblk_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	struct vblk	*vb;
	uint32_t	 v;
	size_t		 k;

	for (k = 0; k < VBLK_NDEVS; k++)
		if (vbs[k].enabled && addr >= vbs[k].base &&
		    addr - vbs[k].base < VBLK_MMIO_SIZE)
			break;
	if (k == VBLK_NDEVS)
		return (0);
	vb = &vbs[k];
	if (len > VMM_MMIO_DATA_MAX)
		return (1);

	(void)pthread_mutex_lock(&vb->mtx);
	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vb, vm, addr - vb->base, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(vb, addr - vb->base);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(&vb->mtx);
	return (1);
}

/*
 * The disk is a regular file OR a block device, open read-write and plain
 * — no O_APPEND, which makes the kernel ignore every offset we pass, no
 * O_DIRECT, which makes every unaligned guest buffer an error, no O_PATH,
 * which is not open at all — of whole sectors and at least one.  A block
 * device is the layer-2 dm-crypt mapper node an encrypted-image session
 * boots from: the monitor opened it and handed us the descriptor, so
 * a path never reaches us either way and this fd check is the only one
 * there is.  A block device reports st_size 0, so its size comes from
 * lseek(SEEK_END) — no ioctl, which the VMM's seccomp filter would refuse;
 * the seek does not disturb the pread/pwrite the data path uses (they carry
 * their own offsets).  The read-only disk (-r) is the same but open
 * read-only, so the kernel refuses a write whatever this file does.
 * *size is the disk's, for the caller.
 */
static int
disk_check(int fd, int ro, off_t *size)
{
	struct stat	st;
	off_t		sz;
	int		fl;

	if (fd < 0 || fstat(fd, &st) != 0 ||
	    (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode))) {
		warnx("disk fd %d is not a regular file or block device", fd);
		return (-1);
	}
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || (fl & O_ACCMODE) != (ro ? O_RDONLY : O_RDWR)) {
		warnx("disk fd %d is not open %s", fd,
		    ro ? "read-only" : "read-write");
		return (-1);
	}
	if ((fl & (O_APPEND | O_DIRECT | O_PATH)) != 0) {
		warnx("disk fd %d is open with O_APPEND, O_DIRECT or O_PATH",
		    fd);
		return (-1);
	}
	if (S_ISBLK(st.st_mode)) {
		sz = lseek(fd, 0, SEEK_END);
		if (sz < 0) {
			warnx("disk fd %d: cannot size block device", fd);
			return (-1);
		}
	} else {
		sz = st.st_size;
	}
	if (sz <= 0 || sz % VBLK_SECTOR != 0) {
		warnx("disk fd %d: %lld bytes is not whole sectors", fd,
		    (long long)sz);
		return (-1);
	}
	*size = sz;
	return (0);
}

int
vblk_check_fd(int fd, int ro)
{
	off_t	size;

	return (disk_check(fd, ro, &size));
}

/*
 * Take the disk, and lease it: an open-file-description lock over the
 * whole file, so the launcher's own descriptor for it does not
 * conflict and any other VMM's does.  Two guests on one image would
 * each corrupt the other's filesystem and nothing on the host would
 * notice; this is what notices.  The read-only disk takes a read lease:
 * a write lease needs a descriptor open for writing, and readers do not
 * corrupt one another.
 */
int
vblk_start(struct vm *vm, int fd, int ro, int direct)
{
	struct vblk	*vb = &vbs[ro ? 1 : 0];
	struct flock	 fl;
	off_t		 size;
	uint32_t	 blk = VBLK_SECTOR;
	int		 rv;
	int		 f;

	if (disk_check(fd, ro, &size) != 0)
		return (-1);
	/*
	 * direct: O_DIRECT set here, or the disk refused -- never a
	 * silent buffered fallback; its alignment the least of 512 and
	 * 4096 a direct read of block 0 takes, the block size the guest is
	 * told; the bounce mapped before seccomp.
	 */
	if (direct) {
		if ((f = fcntl(fd, F_GETFL)) == -1 ||
		    fcntl(fd, F_SETFL, f | O_DIRECT) != 0) {
			warn("disk fd %d: O_DIRECT", fd);
			return (-1);
		}
		vb->bounce = mmap(NULL, (size_t)VBLK_REQ_MAX, PROT_READ |
		    PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (vb->bounce == MAP_FAILED) {
			vb->bounce = NULL;
			warn("disk fd %d: the bounce buffer", fd);
			return (-1);
		}
		while (blk <= 4096 && pread(fd, vb->bounce, blk, 0) !=
		    (ssize_t)blk)
			blk *= 2;
		if (blk > 4096 || size % blk != 0) {
			warnx("disk fd %d: no direct read of 512 or 4096 bytes",
			    fd);
			return (-1);
		}
	}
	memset(&fl, 0, sizeof(fl));
	fl.l_type = ro ? F_RDLCK : F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl(fd, F_OFD_SETLK, &fl) != 0) {
		warnx("disk fd %d is in use by another VMM", fd);
		return (-1);
	}
	vblk_reset(vb);
	vb->fd = fd;
	vb->capacity = (uint64_t)size / VBLK_SECTOR;
	/* What the launcher wrote and did not sync, the first FLUSH does. */
	vb->dirty = 1;
	vb->refused = 0;
	vb->lost = 0;
	vb->direct = direct;
	vb->blk = blk;
	vb->features = ro ? VBRO_FEATURES : VBLK_FEATURES |
	    (direct ? VBLK_F_BLK_SIZE : 0);
	vb->vm = vm;
	vb->kick = vb->busy = vb->hold = vb->quit = 0;
	/* Before the filter, which the thread then shares (TSYNC). */
	if ((rv = vm_io_thread(&vb->thr, vblk_thread, vb)) != 0) {
		warnx("virtio-blk: pthread_create: %s", strerror(rv));
		return (-1);
	}
	vb->have_thr = 1;
	vb->enabled = 1;
	return (0);
}

void
vblk_settle(void)
{
	size_t	k;

	for (k = 0; k < VBLK_NDEVS; k++) {
		(void)pthread_mutex_lock(&vbs[k].mtx);
		while (vbs[k].have_thr && !vbs[k].quit && (vbs[k].kick ||
		    vbs[k].busy))
			(void)pthread_cond_wait(&vbs[k].cv, &vbs[k].mtx);
		(void)pthread_mutex_unlock(&vbs[k].mtx);
	}
}

/* Both disks.  Closing a descriptor releases its lease with it. */
void
vblk_stop(void)
{
	size_t	k;

	for (k = 0; k < VBLK_NDEVS; k++) {
		if (!vbs[k].enabled)
			continue;
		/* The request in flight ends, the rest stays unconsumed. */
		if (vbs[k].have_thr) {
			(void)pthread_mutex_lock(&vbs[k].mtx);
			vbs[k].quit = 1;
			(void)pthread_cond_broadcast(&vbs[k].cv);
			(void)pthread_mutex_unlock(&vbs[k].mtx);
			(void)pthread_join(vbs[k].thr, NULL);
			vbs[k].have_thr = 0;
		}
		vbs[k].enabled = 0;
		(void)close(vbs[k].fd);
		vbs[k].fd = -1;
	}
}
