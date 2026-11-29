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
 * same file is refused before its guest exists.  The hot-plug slot (-H)
 * is a third device, empty until the monitor gives it a disk on its own
 * socket (hot_wire.h), and empty again at its word or its hang-up: the
 * guest sees its size change.
 *
 * Threading: QEMU's shape, its iothread and its pool (hw/block/virtio-blk.c,
 * util/thread-pool.c; GPL2, the design taken and no
 * line), with one rule it lacks.  One dispatcher a disk owns the ring:
 * on a QueueNotify it takes every posted chain (vq_take) into a slot,
 * framed once, and on a worker's word it puts the answers (vq_put) and
 * raises the interrupt.  VBLK_THREADS workers claim slots by one CAS on
 * the slot's state, QUEUED to RUNNING, reads before writes before the
 * rest and the oldest first within a kind, and serve them with no lock
 * held, preadv(2)/pwritev(2) straight into the guest's buffers, then
 * store DONE and wake the dispatcher.  So a read waits for one write at
 * most, a FLUSH drains while the rest go on, and several reads in
 * flight give the file's readahead and the medium's own queue something
 * to do.  The guest's block layer is written for that, as every disk
 * completes out of order: it never posts a read that depends on a write
 * in flight, and it posts a FLUSH only after the writes it covers have
 * completed (its blk-flush.c).  Every register access is an MMIO exit
 * on whichever vcpu thread took it, under the device's mutex, as the
 * console's and the net's are; the dispatcher holds that mutex for its
 * ring touches alone, never across a syscall, and the workers hold it
 * only to sleep: a vcpu reading InterruptStatus or acking never waits
 * for the host's disk.  The ring's layout changes only after a
 * QueueReady write, and a reset clears it: both wait for the slots in
 * flight, and a chain not yet taken stays unconsumed.
 *
 * Write-through: the disk is opened O_DSYNC by the launcher, so a write
 * is on the medium when the guest hears it is, and no FLUSH is offered
 * (the guest, told of no write cache, sends none).  A FLUSH that comes
 * anyway syncs what had returned when it began: writes that returned
 * are counted (written), a flush takes the count it sees, syncs, and
 * records it (synced); the file is dirty while they differ.  A bit
 * would let a flush that ran beside a write clear what the write set,
 * and the next flush skip it: a write the guest was told is on the
 * disk, and is not.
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
#include "vmm/hot_wire.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>


#define VBLK_VENDOR	0x006d7773	/* "swm" */
#define VBLK_NQUEUES	1
#define VBLK_NDEVS	3		/* -b, -r, -H */
#define VB_DISK		0
#define VB_RO		1
#define VB_HOT		2
#define VBLK_ID		"swm-vblk"	/* what GET_ID answers; the slot's, */
#define VBLK_ID_LEN	20		/* HOT_SLOT_ID; the spec sizes it */
_Static_assert(sizeof(VBLK_ID) <= VBLK_ID_LEN &&
    sizeof(HOT_SLOT_ID) <= VBLK_ID_LEN, "GET_ID's answer fits");
#define VBLK_NSEGS	VBLK_QUEUE_MAX	/* a chain fills the ring at most */

/*
 * No FLUSH: write-through, the disk has no cache the guest need drain.
 * Indirect descriptors: a request is one ring slot whatever its size,
 * so a read beside a ring of writes needs one free, not its whole chain.
 * Offered, never a must.
 */
#define VBLK_FEATURES	(VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VF_INDIRECT_DESC)
/* Read-only: no flush, as there is nothing to sync. */
#define VBRO_FEATURES	(VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_RO)

struct vblk;

/* A slot's state, the pool's one word: QEMU's ThreadPoolElement. */
#define SLOT_FREE	0
#define SLOT_QUEUED	1	/* framed, a worker's to claim */
#define SLOT_RUNNING	2	/* a worker's */
#define SLOT_DONE	3	/* answered, the dispatcher's to put */

/* The order served: a kind's rank, the oldest first within it. */
#define KIND_READ	0
#define KIND_WRITE	1
#define KIND_OTHER	2

/*
 * A chain taken from the ring: the descriptors as walked, then the data
 * as an iovec with the header and status byte carved out, however the
 * driver framed them; framed once by the dispatcher, served by one
 * worker, put by the dispatcher.  The state is the only word two
 * threads write; everything else is written before the state says it
 * is the next thread's (release) and read after (acquire).
 */
struct vblk_slot {
	atomic_int	state;
	/*
	 * The take's order, the oldest first, and the kind.  Atomic: a
	 * worker's scan reads them of a slot it does not own, which the
	 * dispatcher may take and refill meanwhile (claim).
	 */
	_Atomic uint64_t seq;
	uint16_t	head;
	_Atomic uint8_t	kind;
	uint32_t	n;		/* descriptors */
	uint32_t	used;		/* the answer's used length */
	struct virtio_blk_req	hdr;
	uint8_t		*status;	/* the status byte, the guest's */
	struct vq_seg	segs[VBLK_NSEGS];
	struct iovec	iov[VBLK_NSEGS];
	uint32_t	niov;
	uint64_t	total;		/* data bytes */
	uint64_t	readable;	/* of which device-readable */
	uint64_t	writable;	/* of which device-writable */
	int		oversize;	/* a data segment over SIZE_MAX */
};

/*
 * One worker of a disk.  O_DIRECT (ttvm's place disk): every
 * request through the worker's bounce buffer of VBLK_REQ_MAX,
 * page-aligned, its offset and length whole blocks of blk bytes (the
 * disk's own alignment).
 */
struct vblk_worker {
	struct vblk	*vb;
	pthread_t	t;
	uint8_t		*bounce;
};

struct vblk {
	pthread_mutex_t	mtx;		/* any vcpu's MMIO access */
	pthread_cond_t	cv;		/* the dispatcher's and the vcpus': kick, a DONE, inflight, quit */
	pthread_cond_t	wcv;		/* the workers': a QUEUED, quit */
	pthread_t	dispatcher;
	int		have_dispatcher;
	struct vblk_worker	worker[VBLK_THREADS];
	int		nworkers;	/* the workers made */
	struct vblk_slot	*slot;		/* VBLK_QUEUE_MAX of them, vblk_slots' */
	uint64_t	seq;		/* the next take's */
	atomic_int	queued;		/* slots QUEUED, for the workers' sleep */
	atomic_int	writing;	/* workers in a write or a flush, VBLK_WRITERS at most */
	int		inflight;	/* slots not FREE; the dispatcher's, under mtx */
	struct vm	*vm;
	int		kick;		/* a QueueNotify not yet served */
	int		hold;		/* a reset or QueueReady waits */
	int		quit;
	uint64_t	base;		/* its window */
	int		ro;		/* -r: no write reaches the file */
	int		hot;		/* -H: the slot, its fd -1 when empty */
	int		ctl;		/* -H: the monitor's socket */
	int		hot_wake[2];	/* -H: vblk_stop -> its thread */
	pthread_t	hot_t;
	int		have_hot_t;
	int		enabled;
	int		fd;
	uint64_t	capacity;	/* sectors */
	atomic_uint_fast64_t	written;	/* writes returned, landed or not */
	atomic_uint_fast64_t	synced;		/* of which the last flush covered */
	atomic_int	refused;	/* the first refusal was logged */
	/*
	 * A flush failed: the kernel told this fd of a lost write once,
	 * and its next fdatasync says 0 over it.  So the disk's for good:
	 * every later flush and write IOERR, never an OK over the loss.
	 */
	atomic_int	lost;
	/* O_DIRECT (ttvm's place disk): see vblk_worker's bounce. */
	int		direct;
	uint32_t	blk;

	struct vmmio	t;		/* the transport */
	struct vq	q[VBLK_NQUEUES];
};

_Static_assert(VBLK_QUEUE_MAX <= VQ_TAKE_MAX, "the ring's chains, all taken");

/*
 * The slots, apart from the devices: a megabyte of descriptors and
 * iovecs, zero until used, in .bss and not in the image's .data with
 * the devices' initialised mutexes (test_vmm_args bounds .data).
 */
static struct vblk_slot	vblk_slots[VBLK_NDEVS][VBLK_QUEUE_MAX];

/* The disk (-b), the read-only one (-r) and the hot-plug slot (-H). */
static struct vblk vbs[VBLK_NDEVS] = {
	{ .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
	  .wcv = PTHREAD_COND_INITIALIZER, .fd = -1, .base = VBLK_MMIO_BASE,
	  .t.irq = VBLK_IRQ },
	{ .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
	  .wcv = PTHREAD_COND_INITIALIZER, .fd = -1, .base = VBRO_MMIO_BASE,
	  .t.irq = VBRO_IRQ, .ro = 1 },
	{ .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
	  .wcv = PTHREAD_COND_INITIALIZER, .fd = -1, .base = VBHP_MMIO_BASE,
	  .t.irq = VBHP_IRQ, .hot = 1, .ctl = -1, .hot_wake = { -1, -1 } },
};

/* The ring lied; vq_wedge() says what that means.  Ours is the disk. */
static void
wedge(struct vblk *vb, struct vm *vm, const char *what)
{
	vq_wedge(vm, &vb->t.status, "virtio-blk", what);
}

/*
 * transfer's O_DIRECT path: the guest's buffers gathered into the bounce
 * buffer and written, or the bounce read and scattered to them.  The
 * offset and length are whole blocks (execute refused any other).
 */
static int
transfer_direct(const struct vblk *vb, struct vblk_slot *r, uint8_t *bounce,
    int to_file, off_t off)
{
	ssize_t	rv;
	size_t	at, n;
	uint32_t i;

	if (to_file)
		for (i = 0, at = 0; i < r->niov; at += r->iov[i++].iov_len)
			memcpy(bounce + at, r->iov[i].iov_base,
			    r->iov[i].iov_len);
	for (;;) {
		rv = to_file ? pwrite(vb->fd, bounce, (size_t)r->total, off) :
		    pread(vb->fd, bounce, (size_t)r->total, off);
		if (rv < 0 && errno == EINTR)
			continue;
		break;
	}
	if (rv < 0 || (uint64_t)rv != r->total)
		return (-1);
	if (!to_file)
		for (i = 0, at = 0; i < r->niov; at += n, i++) {
			n = r->iov[i].iov_len;
			memcpy(r->iov[i].iov_base, bounce + at, n);
		}
	return (0);
}

/*
 * Move the whole request between the file and the guest's buffers at
 * the sector offset.  -1 on any short or failed transfer: a regular
 * file inside its size has no honest reason for either, and a
 * partial answer would be a lie to the guest about its own data.
 * A write that returned is counted, landed or not, because a failed
 * write may still have landed in part; counted after it returned, so
 * a flush that took the count has it on the file.
 */
static int
transfer(struct vblk *vb, struct vblk_slot *r, uint8_t *bounce, int to_file,
    uint64_t sector)
{
	ssize_t	rv;
	off_t	off;

	/* Inside capacity, so inside the file's size, so inside off_t. */
	off = sector * VBLK_SECTOR;
	if (vb->direct)
		rv = transfer_direct(vb, r, bounce, to_file, off) == 0 ?
		    (ssize_t)r->total : -1;
	else
		for (;;) {
			rv = to_file ? pwritev(vb->fd, r->iov, (int)r->niov,
			    off) : preadv(vb->fd, r->iov, (int)r->niov, off);
			if (rv < 0 && errno == EINTR)
				continue;
			break;
		}
	if (to_file)
		atomic_fetch_add(&vb->written, 1);
	return (rv >= 0 && (uint64_t)rv == r->total ? 0 : -1);
}

/*
 * Serve one framed request: the header, and the data laid out in
 * vb->iov.  The answer is the status byte, plus how many bytes of
 * device-writable buffer we filled for the used element.  Every
 * refusal is decided before a byte moves.
 */
static uint8_t
execute(struct vblk *vb, struct vblk_slot *r, uint8_t *bounce,
    const struct virtio_blk_req *hdr, uint32_t *filled)
{
	uint_fast64_t	w, s;
	uint64_t	sectors;
	uint32_t	i, len, off;
	uint8_t		id[VBLK_ID_LEN];
	int		to_file, rv;

	*filled = 0;
	switch (hdr->type) {
	case VIRTIO_BLK_T_IN:
	case VIRTIO_BLK_T_OUT:
		to_file = hdr->type == VIRTIO_BLK_T_OUT;
		/* Read-only: refused before a syscall; the fd refuses too. */
		if (to_file && (vb->ro || atomic_load(&vb->lost)))
			return (VIRTIO_BLK_S_IOERR);
		if ((to_file ? r->writable : r->readable) != 0 || r->oversize)
			return (VIRTIO_BLK_S_IOERR);
		if (r->total == 0 || r->total % VBLK_SECTOR != 0 ||
		    r->total > VBLK_REQ_MAX)
			return (VIRTIO_BLK_S_IOERR);
		sectors = r->total / VBLK_SECTOR;
		if (hdr->sector >= vb->capacity ||
		    sectors > vb->capacity - hdr->sector)
			return (VIRTIO_BLK_S_IOERR);
		/* O_DIRECT: whole blocks or nothing, before a syscall. */
		if (vb->direct && ((hdr->sector * VBLK_SECTOR) % vb->blk != 0 ||
		    r->total % vb->blk != 0))
			return (VIRTIO_BLK_S_IOERR);
		if (transfer(vb, r, bounce, to_file, hdr->sector) != 0)
			return (VIRTIO_BLK_S_IOERR);
		if (!to_file)
			*filled = (uint32_t)r->total;
		return (VIRTIO_BLK_S_OK);
	case VIRTIO_BLK_T_FLUSH:
		/* No data, and the spec has the driver name sector 0. */
		if (vb->ro || r->total != 0 || hdr->sector != 0)
			return (VIRTIO_BLK_S_IOERR);
		/*
		 * The writes that had returned: the ones the guest's FLUSH
		 * covers are among them, and the sync covers them all.  A
		 * write beside it is the next flush's.  synced only grows,
		 * and only to a count a sync did cover.
		 */
		if (atomic_load(&vb->lost))
			return (VIRTIO_BLK_S_IOERR);
		w = atomic_load(&vb->written);
		if (w == atomic_load(&vb->synced))
			return (VIRTIO_BLK_S_OK);
		rv = fdatasync(vb->fd);
		if (rv != 0) {
			atomic_store(&vb->lost, 1);
			return (VIRTIO_BLK_S_IOERR);
		}
		s = atomic_load(&vb->synced);
		while (s < w && !atomic_compare_exchange_weak(&vb->synced,
		    &s, w))
			;
		return (VIRTIO_BLK_S_OK);
	case VIRTIO_BLK_T_GET_ID:
		/* The spec sizes the answer at twenty bytes, NUL-padded. */
		if (r->readable != 0)
			return (VIRTIO_BLK_S_IOERR);
		memset(id, 0, sizeof(id));
		if (vb->hot)
			memcpy(id, HOT_SLOT_ID, sizeof(HOT_SLOT_ID));
		else
			memcpy(id, VBLK_ID, sizeof(VBLK_ID));
		off = 0;
		for (i = 0; i < r->niov && off < sizeof(id); i++) {
			len = (uint32_t)r->iov[i].iov_len;
			if (len > sizeof(id) - off)
				len = (uint32_t)(sizeof(id) - off);
			memcpy(r->iov[i].iov_base, id + off, len);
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
frame(struct vblk_slot *r, uint32_t n, struct virtio_blk_req *hdr,
    uint8_t **status)
{
	const struct vq_seg	*s;
	uint32_t		 si, so, off, take, len;

	si = so = off = 0;
	while (off < sizeof(*hdr)) {
		if (si >= n || r->segs[si].write)
			return (-1);
		s = &r->segs[si];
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
	s = &r->segs[n - 1];
	if (!s->write || s->len == 0)
		return (-1);
	*status = s->p + s->len - 1;

	r->niov = 0;
	r->total = r->readable = r->writable = 0;
	r->oversize = 0;
	for (; si < n; si++, so = 0) {
		s = &r->segs[si];
		len = s->len - so;
		if (si == n - 1)
			len--;		/* the status byte */
		if (len == 0)
			continue;
		if (len > VBLK_SIZE_MAX)
			r->oversize = 1;
		r->iov[r->niov].iov_base = s->p + so;
		r->iov[r->niov].iov_len = len;
		r->niov++;
		r->total += len;
		if (s->write)
			r->writable += len;
		else
			r->readable += len;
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
/*
 * A worker's turn at a slot: the request served, the status byte and
 * the used length written, with no lock held.  A refusal is the
 * driver's to see, in the status byte; the first one is also said here,
 * once per VMM, because a driver bug is otherwise invisible from the
 * host and a hostile guest must not get a log line per request.
 */
static void
serve(struct vblk *vb, struct vblk_slot *r, uint8_t *bounce)
{
	uint32_t	filled;
	uint8_t		st;

	st = execute(vb, r, bounce, &r->hdr, &filled);
	if (st != VIRTIO_BLK_S_OK && atomic_exchange(&vb->refused, 1) == 0)
		warnx("virtio-blk: refused a request: type %u sector %llu, "
		    "status %u", r->hdr.type, (unsigned long long)r->hdr.sector,
		    st);
	*r->status = st;
	r->used = filled + 1;
}

/*
 * The slot a worker takes next: QUEUED, the lowest kind first (reads,
 * then writes, then the rest), the oldest within it; claimed by one
 * CAS, which fails only to another worker, and then the scan goes
 * again.  NULL when nothing is QUEUED, or when the best is a write and
 * no writer's place is free.
 *
 * The scan reads each slot's kind and order once, of a slot it does
 * not own: between the scan and the CAS another worker may serve it and
 * the dispatcher put it and take a new chain into it.  So the writer's
 * place is taken after the CAS, by the kind of the chain now owned,
 * which nothing changes until the slot is FREE again; none free, the
 * slot goes back to QUEUED.  Taken before, by the kind the scan saw, a
 * recycled slot counted a read as a write or a write as a read, and the
 * worker's release, by the real kind, left the count one off for good:
 * three of those and no write was ever claimed again.
 */
static struct vblk_slot *
claim(struct vblk *vb)
{
	struct vblk_slot	*best, *s;
	uint64_t		 bseq, sq;
	int			 i, want, bk, k;

	for (;;) {
		best = NULL;
		bk = 0;
		bseq = 0;
		for (i = 0; i < VBLK_QUEUE_MAX; i++) {
			s = &vb->slot[i];
			if (atomic_load_explicit(&s->state,
			    memory_order_acquire) != SLOT_QUEUED)
				continue;
			k = atomic_load_explicit(&s->kind,
			    memory_order_relaxed);
			sq = atomic_load_explicit(&s->seq, memory_order_relaxed);
			if (best == NULL || k < bk || (k == bk && sq < bseq)) {
				best = s;
				bk = k;
				bseq = sq;
			}
		}
		if (best == NULL)
			return (NULL);
		want = SLOT_QUEUED;
		if (!atomic_compare_exchange_strong_explicit(&best->state,
		    &want, SLOT_RUNNING, memory_order_acq_rel,
		    memory_order_relaxed))
			continue;
		if (atomic_load_explicit(&best->kind, memory_order_relaxed) !=
		    KIND_READ && atomic_fetch_add(&vb->writing, 1) >=
		    VBLK_WRITERS) {
			atomic_fetch_sub(&vb->writing, 1);
			atomic_store_explicit(&best->state, SLOT_QUEUED,
			    memory_order_release);
			return (NULL);
		}
		atomic_fetch_sub(&vb->queued, 1);
		return (best);
	}
}

/*
 * Whether a worker has something to claim: a QUEUED read, or a QUEUED
 * write with a writer's place free.  Read under the mutex before a
 * worker sleeps, as the dispatcher's queueing and a writer's leaving are
 * each followed by a broadcast under it.
 */
static int
claimable(const struct vblk *vb)
{
	const struct vblk_slot	*s;
	int			 i, writes = 0;

	for (i = 0; i < VBLK_QUEUE_MAX; i++) {
		s = &vb->slot[i];
		if (atomic_load(&s->state) != SLOT_QUEUED)
			continue;
		if (s->kind == KIND_READ)
			return (1);
		writes = 1;
	}
	return (writes && atomic_load(&vb->writing) < VBLK_WRITERS);
}

/*
 * A worker: slots claimed and served until quit, and on quit until
 * nothing is QUEUED, so a chain taken is always answered.  It holds the
 * mutex only to sleep when nothing is QUEUED; the dispatcher raises
 * queued and broadcasts under that mutex, so a worker that saw zero
 * under it is on the condition before the broadcast.  DONE is stored
 * with release: the dispatcher reads the answer after it.
 */
static void *
vblk_worker(void *arg)
{
	struct vblk_worker	*w = arg;
	struct vblk		*vb = w->vb;
	struct vblk_slot	*s;
	int			 wr;

	for (;;) {
		s = claim(vb);
		if (s != NULL) {
			/* Read while ours: once DONE, the slot is the put's. */
			wr = atomic_load_explicit(&s->kind,
			    memory_order_relaxed) != KIND_READ;
			serve(vb, s, w->bounce);
			atomic_store_explicit(&s->state, SLOT_DONE,
			    memory_order_release);
			if (wr)
				atomic_fetch_sub(&vb->writing, 1);
			(void)pthread_mutex_lock(&vb->mtx);
			(void)pthread_cond_broadcast(&vb->cv);
			if (wr)		/* a writer's place free */
				(void)pthread_cond_broadcast(&vb->wcv);
			(void)pthread_mutex_unlock(&vb->mtx);
			continue;
		}
		(void)pthread_mutex_lock(&vb->mtx);
		if (vb->quit && atomic_load(&vb->queued) == 0) {
			(void)pthread_mutex_unlock(&vb->mtx);
			break;
		}
		if (!claimable(vb))
			(void)pthread_cond_wait(&vb->wcv, &vb->mtx);
		(void)pthread_mutex_unlock(&vb->mtx);
	}
	return (NULL);
}

/*
 * The answers put: every DONE slot's used element, in whatever order
 * they finished, and one interrupt for the pass.  The mutex held.  1
 * when a slot was put.
 */
static int
put_done(struct vblk *vb)
{
	struct vblk_slot	*s;
	struct vm		*vm = vb->vm;
	int			 i, rv, irq = 0, any = 0;

	for (i = 0; i < VBLK_QUEUE_MAX; i++) {
		s = &vb->slot[i];
		if (atomic_load_explicit(&s->state, memory_order_acquire) !=
		    SLOT_DONE)
			continue;
		rv = vq_put(vm, &vb->q[0], s->head, s->used);
		if (rv < 0)
			wedge(vb, vm, "used ring");
		else
			irq |= rv;
		atomic_store_explicit(&s->state, SLOT_FREE,
		    memory_order_release);
		vb->inflight--;
		any = 1;
	}
	if (irq)
		vmmio_fire(vm, &vb->t, INT_VRING);
	return (any);
}

/*
 * The chains posted, taken into FREE slots and framed, QUEUED for the
 * workers, until the ring is empty, the slots are, or a stop or a hold
 * says to leave the rest where it is.  The mutex held.  A ring that
 * lies is the one verdict, here.  1 when a slot was queued.
 */
static int
take_posted(struct vblk *vb)
{
	struct vblk_slot	*s;
	struct vm		*vm = vb->vm;
	struct vq		*q = &vb->q[0];
	int			 i, rv, any = 0;

	for (i = 0; vb->kick && !vb->hold && !vm_stopping() &&
	    vq_live(q, vb->t.status); ) {
		for (; i < VBLK_QUEUE_MAX && atomic_load(&vb->slot[i].state) !=
		    SLOT_FREE; i++)
			;
		if (i == VBLK_QUEUE_MAX)
			break;			/* every slot in flight */
		s = &vb->slot[i];
		rv = vq_take(vm, q, &s->head);
		if (rv < 0) {
			wedge(vb, vm, "avail ring");
			break;
		}
		if (rv == 0) {
			vb->kick = 0;		/* the ring is empty */
			break;
		}
		if (vq_chain(vm, q, s->head, s->segs, VBLK_NSEGS, &s->n) != 0) {
			wedge(vb, vm, "descriptor chain");
			break;
		}
		if (frame(s, s->n, &s->hdr, &s->status) != 0) {
			wedge(vb, vm, "request framing");
			break;
		}
		s->kind = s->hdr.type == VIRTIO_BLK_T_IN ? KIND_READ :
		    s->hdr.type == VIRTIO_BLK_T_OUT ? KIND_WRITE : KIND_OTHER;
		s->seq = vb->seq++;
		vb->inflight++;
		atomic_fetch_add(&vb->queued, 1);
		atomic_store_explicit(&s->state, SLOT_QUEUED,
		    memory_order_release);
		any = 1;
	}
	return (any);
}

/*
 * The disk's dispatcher, the ring's one owner: the answers put, the
 * posted chains taken, a pass each time something changed, asleep on
 * the condition otherwise, until quit and nothing in flight.  A stop
 * that arrived -- TERM, the deadline, a halt -- or a reset that waits
 * is honoured between chains: a chain not yet taken stays unconsumed,
 * so nothing is lost by leaving.  The mutex is held throughout except
 * on the condition; nothing here is a syscall on the disk.
 */
static void *
vblk_dispatcher(void *arg)
{
	struct vblk	*vb = arg;
	int		 put, took, kicked;

	(void)pthread_mutex_lock(&vb->mtx);
	for (;;) {
		put = put_done(vb);
		kicked = vb->kick;
		took = take_posted(vb);
		if (vb->kick && (vm_stopping() || !vq_live(&vb->q[0],
		    vb->t.status)))
			vb->kick = 0;
		/* A kick spent, on an empty ring too: a settle waits for that. */
		if (kicked && !vb->kick)
			put = 1;
		/* The workers for what was queued; the vcpus for what changed. */
		if (took)
			(void)pthread_cond_broadcast(&vb->wcv);
		if (put)
			(void)pthread_cond_broadcast(&vb->cv);
		if (vb->quit && vb->inflight == 0)
			break;
		if (!took && !put)
			(void)pthread_cond_wait(&vb->cv, &vb->mtx);
	}
	(void)pthread_mutex_unlock(&vb->mtx);
	return (NULL);
}

/*
 * The slots in flight answered before a reset or QueueReady changes
 * the ring under them; the mutex held, as the caller's.  The dispatcher
 * takes nothing while hold is up, and puts what the workers finish.
 */
static void
vblk_idle(struct vblk *vb)
{
	vb->hold++;
	while (vb->inflight > 0)
		(void)pthread_cond_wait(&vb->cv, &vb->mtx);
	vb->hold--;
}

/*
 * The disk's threads ended and joined; the mutex not held.  The workers
 * drain what is QUEUED and end; the dispatcher puts what they finished
 * and ends; a chain never taken stays in the ring.
 */
static void
vblk_threads_end(struct vblk *vb)
{
	int	i;

	(void)pthread_mutex_lock(&vb->mtx);
	vb->quit = 1;
	(void)pthread_cond_broadcast(&vb->cv);
	(void)pthread_cond_broadcast(&vb->wcv);
	(void)pthread_mutex_unlock(&vb->mtx);
	for (i = 0; i < vb->nworkers; i++)
		(void)pthread_join(vb->worker[i].t, NULL);
	vb->nworkers = 0;
	if (vb->have_dispatcher) {
		(void)pthread_join(vb->dispatcher, NULL);
		vb->have_dispatcher = 0;
	}
}

/*
 * Config space: the capacity as two 32-bit halves, and the two limits
 * the driver reads for the features it accepted; the driver reads
 * nothing wider than 32 bits for any of them.  The rest is the
 * transport's.
 */
static uint32_t
mmio_read(void *dev, uint64_t off)
{
	const struct vblk	*vb = dev;

	switch (off) {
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
	default:
		return (vmmio_read(&vb->t, off));
	}
}

static void
mmio_write(struct vm *vm, void *dev, uint64_t off, uint32_t v)
{
	struct vblk	*vb = dev;

	/* The request in flight served before the ring changes under it. */
	if (off == R_QUEUE_READY || (off == R_STATUS && v == 0))
		vblk_idle(vb);
	vmmio_write(vm, &vb->t, off, v);
}

static void
notify(struct vm *vm, void *dev, uint32_t q)
{
	struct vblk	*vb = dev;

	(void)vm;
	if (q == 0) {
		vb->kick = 1;
		(void)pthread_cond_broadcast(&vb->cv);
	}
}

static const struct vmmio_ops mmio_ops = {
	.read = mmio_read,
	.write = mmio_write,
	.notify = notify,
};

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.  The
 * offset is bounded before it selects anything, so the guest cannot
 * reach past the window.
 */
int
vblk_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	size_t	k;

	for (k = 0; k < VBLK_NDEVS; k++)
		if (vbs[k].enabled && addr >= vbs[k].base &&
		    addr - vbs[k].base < VBLK_MMIO_SIZE)
			break;
	if (k == VBLK_NDEVS)
		return (0);
	return (vmmio_access(vm, &vbs[k].t, addr - vbs[k].base, len, data,
	    is_write));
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
 * Take the disk fd into vb, and lease it: an open-file-description lock
 * over the whole file, so the launcher's own descriptor for it does not
 * conflict and any other VMM's does.  Two guests on one image would
 * each corrupt the other's filesystem and nothing on the host would
 * notice; this is what notices.  The read-only disk takes a read lease:
 * a write lease needs a descriptor open for writing, and readers do not
 * corrupt one another.  Before the threads, or with none in flight.
 */
static int
take(struct vblk *vb, int fd, int direct)
{
	struct flock	 fl;
	off_t		 size;
	uint32_t	 blk = VBLK_SECTOR;
	int		 i;
	int		 f;

	if (disk_check(fd, vb->ro, &size) != 0)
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
		for (i = 0; i < VBLK_THREADS; i++) {
			vb->worker[i].bounce = mmap(NULL, (size_t)VBLK_REQ_MAX,
			    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
			    -1, 0);
			if (vb->worker[i].bounce == MAP_FAILED) {
				vb->worker[i].bounce = NULL;
				warn("disk fd %d: the bounce buffer", fd);
				return (-1);
			}
		}
		while (blk <= 4096 && pread(fd, vb->worker[0].bounce, blk,
		    0) != (ssize_t)blk)
			blk *= 2;
		if (blk > 4096 || size % blk != 0) {
			warnx("disk fd %d: no direct read of 512 or 4096 bytes",
			    fd);
			return (-1);
		}
	}
	memset(&fl, 0, sizeof(fl));
	fl.l_type = vb->ro ? F_RDLCK : F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl(fd, F_OFD_SETLK, &fl) != 0) {
		warnx("disk fd %d is in use by another VMM", fd);
		return (-1);
	}
	vb->fd = fd;
	vb->capacity = (uint64_t)size / VBLK_SECTOR;
	/* What the launcher wrote and did not sync, a FLUSH, if any, does. */
	atomic_store(&vb->written, 1);
	atomic_store(&vb->synced, 0);
	atomic_store(&vb->refused, 0);
	atomic_store(&vb->lost, 0);
	vb->direct = direct;
	vb->blk = blk;
	return (0);
}

/* vb's transport and threads, its disk taken or its slot empty. */
static int
dev_start(struct vm *vm, struct vblk *vb, size_t k)
{
	int	rv, i;

	vb->t.ops = &mmio_ops;
	vb->t.dev = vb;
	vb->t.name = "virtio-blk";
	vb->t.id = VMMIO_ID_BLOCK;
	vb->t.vendor = VBLK_VENDOR;
	vb->t.queue_max = VBLK_QUEUE_MAX;
	vb->t.nq = VBLK_NQUEUES;
	vb->t.q = vb->q;
	vb->t.mtx = &vb->mtx;
	vmmio_reset(&vb->t);
	vb->t.features = vb->ro ? VBRO_FEATURES : VBLK_FEATURES |
	    (vb->direct ? VBLK_F_BLK_SIZE : 0);
	vb->t.must = vb->t.features & ~VF_INDIRECT_DESC;
	vb->vm = vm;
	vb->kick = vb->hold = vb->quit = 0;
	vb->inflight = 0;
	vb->seq = 0;
	atomic_store(&vb->queued, 0);
	atomic_store(&vb->writing, 0);
	vb->slot = vblk_slots[k];
	for (i = 0; i < VBLK_QUEUE_MAX; i++)
		atomic_store(&vb->slot[i].state, SLOT_FREE);
	/* Before the filter, which the threads then share (TSYNC). */
	if ((rv = vm_io_thread(&vb->dispatcher, vblk_dispatcher, vb)) != 0) {
		warnx("virtio-blk: pthread_create: %s", strerror(rv));
		return (-1);
	}
	vb->have_dispatcher = 1;
	for (i = 0; i < VBLK_THREADS; i++) {
		vb->worker[i].vb = vb;
		if ((rv = vm_io_thread(&vb->worker[i].t, vblk_worker,
		    &vb->worker[i])) != 0) {
			warnx("virtio-blk: pthread_create: %s", strerror(rv));
			vblk_threads_end(vb);
			return (-1);
		}
		vb->nworkers = i + 1;
	}
	vb->enabled = 1;
	return (0);
}

int
vblk_start(struct vm *vm, int fd, int ro, int direct)
{
	size_t	k = ro ? VB_RO : VB_DISK;

	if (take(&vbs[k], fd, direct) != 0)
		return (-1);
	return (dev_start(vm, &vbs[k], k));
}

/*
 * The slot's disk changed (vblk_idle: nothing in flight, the mutex held
 * throughout, so no worker reads vb->fd or vb->capacity meanwhile): a new
 * generation, the guest told once its driver is up, the dispatcher woken
 * for what was posted.  The mutex held.
 */
static void
hot_changed(struct vblk *vb)
{
	vmmio_config_changed(vb->vm, &vb->t);
	(void)pthread_cond_broadcast(&vb->cv);
}

/*
 * HOT_GIVE: fd into the empty slot, open read-write and O_DSYNC, so a
 * write is on the disk when the guest hears it is (write-through, no
 * FLUSH offered) and a pull loses nothing the guest was told is written.
 * 0, or an errno.
 */
static int
hot_give(struct vblk *vb, int fd)
{
	int	fl, rc = 0;

	if ((fl = fcntl(fd, F_GETFL)) == -1 || (fl & O_DSYNC) != O_DSYNC)
		return (EINVAL);
	(void)pthread_mutex_lock(&vb->mtx);
	if (vb->quit)
		rc = ESHUTDOWN;
	else if (vb->fd >= 0)
		rc = EBUSY;
	else {
		vblk_idle(vb);
		if (take(vb, fd, 0) != 0)
			rc = EINVAL;
		else
			hot_changed(vb);
	}
	(void)pthread_mutex_unlock(&vb->mtx);
	return (rc);
}

/*
 * HOT_EMPTY, and the peer gone or the stop: the slot's disk out, then
 * synced and closed with the mutex free, so a disk that stalls stalls no
 * vcpu.  A request after reads a disk of no size, and a FLUSH has nothing
 * to sync.  0, or the sync's errno (writes not on the disk).
 */
static int
hot_empty(struct vblk *vb)
{
	int	fd, rc = 0;

	(void)pthread_mutex_lock(&vb->mtx);
	if ((fd = vb->fd) >= 0) {
		vblk_idle(vb);
		vb->fd = -1;
		vb->capacity = 0;
		atomic_store(&vb->written, 0);
		atomic_store(&vb->synced, 0);
		hot_changed(vb);
	}
	(void)pthread_mutex_unlock(&vb->mtx);
	if (fd >= 0) {
		if (fdatasync(fd) != 0)
			rc = errno;
		(void)close(fd);
	}
	return (rc);
}

/*
 * One record off the monitor's socket, and its descriptor: 1 (*fd -1
 * when none came), 0 at the hang-up, -1 on a record not HOT_*'s size or
 * more than one descriptor, every one taken closed.
 */
static int
hot_recv(int s, struct hot_msg *m, int *fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	}		 c;
	struct msghdr	 mh;
	struct cmsghdr	*cm;
	struct iovec	 iov;
	ssize_t		 n;
	size_t		 i, nfd = 0;
	int		 got[2];

	*fd = -1;
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = m;
	iov.iov_len = sizeof(*m);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = c.b;
	mh.msg_controllen = sizeof(c.b);
	while ((n = recvmsg(s, &mh, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR)
		;
	if (n <= 0)
		return (n == 0 ? 0 : -1);
	for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
		if (cm->cmsg_level != SOL_SOCKET ||
		    cm->cmsg_type != SCM_RIGHTS || cm->cmsg_len < CMSG_LEN(0))
			continue;
		for (i = 0; i < (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int) &&
		    nfd < 2; i++)
			memcpy(&got[nfd++], CMSG_DATA(cm) + i * sizeof(int),
			    sizeof(int));
	}
	if ((size_t)n != sizeof(*m) || nfd > 1 || (mh.msg_flags &
	    (MSG_TRUNC | MSG_CTRUNC)) != 0) {
		for (i = 0; i < nfd; i++)
			(void)close(got[i]);
		return (-1);
	}
	if (nfd == 1)
		*fd = got[0];
	return (1);
}

/*
 * The slot's thread: the monitor's records served and answered until it
 * hangs up or vblk_stop wakes it, then the slot emptied.
 */
static void *
hot_ctl(void *arg)
{
	struct vblk	*vb = arg;
	struct pollfd	 p[2];
	struct hot_msg	 m, r;
	int		 fd, rv;

	p[0].fd = vb->ctl;
	p[1].fd = vb->hot_wake[0];
	p[0].events = p[1].events = POLLIN;
	for (;;) {
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents != 0 || (rv = hot_recv(vb->ctl, &m,
		    &fd)) == 0)
			break;
		memset(&r, 0, sizeof(r));
		r.op = HOT_DONE;
		r.nonce = rv > 0 ? m.nonce : 0;
		if (rv < 0)
			r.rc = EPROTO;
		else if (m.op == HOT_GIVE && fd >= 0)
			r.rc = (uint32_t)hot_give(vb, fd);
		else if (m.op == HOT_EMPTY && fd < 0)
			r.rc = (uint32_t)hot_empty(vb);
		else
			r.rc = EPROTO;
		if (fd >= 0 && r.rc != 0)
			(void)close(fd);
		if (send(vb->ctl, &r, sizeof(r), 0) != (ssize_t)sizeof(r))
			break;
	}
	(void)hot_empty(vb);
	return (NULL);
}

int
vblk_hot_start(struct vm *vm, int ctl)
{
	struct vblk	*vb = &vbs[VB_HOT];
	int		 rv;

	vb->fd = -1;
	vb->capacity = 0;
	if (pipe2(vb->hot_wake, O_CLOEXEC) != 0) {
		warn("virtio-blk: the slot's wake pipe");
		return (-1);
	}
	if (dev_start(vm, vb, VB_HOT) != 0)
		return (-1);
	vb->ctl = ctl;
	if ((rv = vm_io_thread(&vb->hot_t, hot_ctl, vb)) != 0) {
		warnx("virtio-blk: the slot's thread: %s", strerror(rv));
		return (-1);
	}
	vb->have_hot_t = 1;
	return (0);
}

void
vblk_settle(void)
{
	size_t	k;

	for (k = 0; k < VBLK_NDEVS; k++) {
		(void)pthread_mutex_lock(&vbs[k].mtx);
		while (vbs[k].have_dispatcher && !vbs[k].quit &&
		    (vbs[k].kick || vbs[k].inflight > 0))
			(void)pthread_cond_wait(&vbs[k].cv, &vbs[k].mtx);
		(void)pthread_mutex_unlock(&vbs[k].mtx);
	}
}

/*
 * Every disk.  Closing a descriptor releases its lease with it.  The
 * slot's thread first, woken and joined: it empties the slot, synced,
 * while the workers still serve what is in flight.
 */
void
vblk_stop(void)
{
	struct vblk	*hv = &vbs[VB_HOT];
	size_t		 k;
	char		 b = 1;

	if (hv->have_hot_t) {
		(void)write(hv->hot_wake[1], &b, sizeof(b));
		(void)pthread_join(hv->hot_t, NULL);
		hv->have_hot_t = 0;
	}
	for (k = 0; k < 2; k++)
		if (hv->hot_wake[k] >= 0) {
			(void)close(hv->hot_wake[k]);
			hv->hot_wake[k] = -1;
		}
	for (k = 0; k < VBLK_NDEVS; k++) {
		if (!vbs[k].enabled)
			continue;
		/* The requests in flight end, the rest stays unconsumed. */
		vblk_threads_end(&vbs[k]);
		vbs[k].enabled = 0;
		if (vbs[k].fd >= 0)
			(void)close(vbs[k].fd);
		vbs[k].fd = -1;
	}
}
