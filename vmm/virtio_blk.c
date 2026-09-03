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
 * guest puts on them is the guest's business.  FLUSH is fdatasync(2),
 * so what a guest fsyncs is on the host's disk when the request comes
 * back, and a guest that is killed loses only what it had not synced,
 * exactly as on real hardware.
 *
 * Threading: none.  Every access is an MMIO exit on the vcpu thread,
 * and a request is served synchronously inside the QueueNotify exit
 * with preadv(2)/pwritev(2) straight into the guest's buffers.  The
 * guest waits on its own I/O, as it would on a disk; there is no io
 * thread, no mutex, and nothing for one to protect.  The console is
 * different because its peer is a socket that may not be ready.
 *
 * Trust boundary: as the console's, and this device is the newer and
 * larger guest-to-host surface, because a request names sectors and
 * lengths as well as buffers.  The ring is walked by virtqueue.c, so
 * every buffer is inside guest RAM before a byte moves.  A request
 * whose chain has no header or no status byte cannot be answered and
 * is a lie: the guest is halted as hostile.  A request that is
 * well-formed but wrong — a sector past the end, a length that is not
 * whole sectors or is larger than we ever offered to take, a buffer
 * pointing the wrong way — is answered with IOERR and touches
 * nothing, because a driver bug is not a compromise and the driver
 * deserves to hear about it.  A type we do not serve is UNSUPP.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/stat.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VBLK_VENDOR	0x006d7773	/* "swm" */
#define VBLK_NQUEUES	1
#define VBLK_ID		"swm-vblk"	/* what GET_ID answers */
#define VBLK_ID_LEN	20		/* the buffer the spec sizes for it */
#define VBLK_NSEGS	(VBLK_SEG_MAX + 2)	/* header, data, status */
#define VF_WORDS	2		/* 64 feature bits, two selectors */

#define VBLK_FEATURES	(VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_FLUSH)

static struct {
	int		enabled;
	int		fd;
	uint64_t	capacity;	/* sectors */

	uint32_t	status;
	uint32_t	dev_feat_sel;
	uint32_t	drv_feat_sel;
	uint32_t	drv_feat[VF_WORDS];
	uint32_t	queue_sel;
	uint32_t	isr;
	struct vq	q[VBLK_NQUEUES];

	/* The chain being served; one request at a time, by design. */
	struct vq_seg	segs[VBLK_NSEGS];
	struct iovec	iov[VBLK_SEG_MAX];
} vb = {
	.fd = -1,
};

/* The used-buffer interrupt: note it in the isr, then pulse the line. */
static void
pulse_irq(struct vm *vm)
{
	vb.isr |= INT_VRING;
	vq_pulse_irq(vm, VBLK_IRQ);
}

/* The ring lied; vq_wedge() says what that means.  Ours is the disk. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vb.status, "virtio-blk", what);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten.  The file and its capacity are not
 * the driver's: they stay.
 */
static void
vblk_reset(void)
{
	memset(vb.q, 0, sizeof(vb.q));
	memset(vb.drv_feat, 0, sizeof(vb.drv_feat));
	vb.status = 0;
	vb.isr = 0;
	vb.dev_feat_sel = 0;
	vb.drv_feat_sel = 0;
	vb.queue_sel = 0;
}

/*
 * Move the whole request between the file and the guest's buffers at
 * the sector offset.  -1 on any short or failed transfer: a regular
 * file inside its size has no honest reason for either, and a
 * partial answer would be a lie to the guest about its own data.
 */
static int
transfer(int write, struct iovec *iov, uint32_t n, uint64_t total,
    uint64_t sector)
{
	ssize_t	rv;
	off_t	off = (off_t)(sector * VBLK_SECTOR);

	for (;;) {
		rv = write ? pwritev(vb.fd, iov, (int)n, off) :
		    preadv(vb.fd, iov, (int)n, off);
		if (rv < 0 && errno == EINTR)
			continue;
		break;
	}
	return (rv >= 0 && (uint64_t)rv == total ? 0 : -1);
}

/*
 * Serve one well-formed request: hdr is the guest's header, the data
 * segments are segs[1..n-2], and the answer is the status byte, plus
 * how many bytes of device-writable buffer we filled for the used
 * element.
 */
static uint8_t
execute(const struct virtio_blk_req *hdr, uint32_t nd, uint32_t *filled)
{
	uint64_t	total, sectors;
	uint32_t	i, len, off;
	uint8_t		id[VBLK_ID_LEN];
	int		write;

	*filled = 0;
	switch (hdr->type) {
	case VIRTIO_BLK_T_IN:
	case VIRTIO_BLK_T_OUT:
		write = hdr->type == VIRTIO_BLK_T_OUT;
		total = 0;
		for (i = 0; i < nd; i++) {
			if (vb.segs[1 + i].write == write)
				return (VIRTIO_BLK_S_IOERR);
			vb.iov[i].iov_base = vb.segs[1 + i].p;
			vb.iov[i].iov_len = vb.segs[1 + i].len;
			total += vb.segs[1 + i].len;
		}
		if (total == 0 || total % VBLK_SECTOR != 0 ||
		    total > VBLK_REQ_MAX)
			return (VIRTIO_BLK_S_IOERR);
		sectors = total / VBLK_SECTOR;
		if (hdr->sector >= vb.capacity ||
		    sectors > vb.capacity - hdr->sector)
			return (VIRTIO_BLK_S_IOERR);
		if (transfer(write, vb.iov, nd, total, hdr->sector) != 0)
			return (VIRTIO_BLK_S_IOERR);
		if (!write)
			*filled = (uint32_t)total;
		return (VIRTIO_BLK_S_OK);
	case VIRTIO_BLK_T_FLUSH:
		/* No data, and the spec has the driver name sector 0. */
		if (nd != 0 || hdr->sector != 0)
			return (VIRTIO_BLK_S_IOERR);
		return (fdatasync(vb.fd) == 0 ? VIRTIO_BLK_S_OK :
		    VIRTIO_BLK_S_IOERR);
	case VIRTIO_BLK_T_GET_ID:
		/* The spec sizes the answer at twenty bytes, NUL-padded. */
		memset(id, 0, sizeof(id));
		memcpy(id, VBLK_ID, sizeof(VBLK_ID));
		off = 0;
		for (i = 0; i < nd && off < sizeof(id); i++) {
			if (!vb.segs[1 + i].write)
				return (VIRTIO_BLK_S_IOERR);
			len = vb.segs[1 + i].len;
			if (len > sizeof(id) - off)
				len = (uint32_t)(sizeof(id) - off);
			if (len > 0)
				memcpy(vb.segs[1 + i].p, id + off, len);
			off += len;
		}
		*filled = off;
		return (VIRTIO_BLK_S_OK);
	default:
		return (VIRTIO_BLK_S_UNSUPP);
	}
}

/*
 * A chain the driver posted.  Its shape is the contract: a 16-byte
 * device-readable header first, a 1-byte device-writable status last,
 * and the data between them.  Anything else cannot be answered and
 * is a lie (-1).  A chain of the right shape is always answered, in
 * the status byte, and *used says how much of the guest's writable
 * buffer we filled, the status byte included.
 */
static int
request(uint32_t n, uint32_t *used)
{
	struct virtio_blk_req	hdr;
	uint32_t		filled;

	if (n < 2 || vb.segs[0].write || vb.segs[0].len != sizeof(hdr) ||
	    !vb.segs[n - 1].write || vb.segs[n - 1].len != 1)
		return (-1);
	memcpy(&hdr, vb.segs[0].p, sizeof(hdr));
	*vb.segs[n - 1].p = execute(&hdr, n - 2, &filled);
	*used = filled + 1;
	return (0);
}

/*
 * The request queue, one ring's worth per pass: the driver spins on
 * the used ring for each chain, so everything is served inside the
 * notify exit that announced it.
 */
static void
vblk_drain(struct vm *vm)
{
	struct vq	*q = &vb.q[0];
	uint32_t	 k, n, used;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, vb.status); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vb.segs, VBLK_NSEGS, &n) != 0) {
			wedge(vm, "descriptor chain");
			break;
		}
		if (request(n, &used) != 0) {
			wedge(vm, "request shape");
			break;
		}
		rv = vq_used(vm, q, head, used);
		if (rv < 0) {
			wedge(vm, "used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		pulse_irq(vm);
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what we offered; and NEEDS_RESET, once we set it,
 * outlives every write but zero.
 */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		vblk_reset();
		return;
	}
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vb.drv_feat[0] != VBLK_FEATURES || vb.drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	vb.status = v | (vb.status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Register reads.  The config space holds the capacity as two 32-bit
 * halves and the two limits the driver reads for the features it
 * accepted; the driver reads nothing wider than 32 bits for any of
 * them, so 32-bit accesses are the whole interface.  Everything not
 * listed reads as zero.
 */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vb.queue_sel < VBLK_NQUEUES ?
	    &vb.q[vb.queue_sel] : NULL;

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
		if (vb.dev_feat_sel == 0)
			return (VBLK_FEATURES);
		return (vb.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VBLK_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vb.isr);
	case R_STATUS:
		return (vb.status);
	case R_CONFIG + VBLK_CFG_CAPACITY:
		return ((uint32_t)vb.capacity);
	case R_CONFIG + VBLK_CFG_CAPACITY + 4:
		return ((uint32_t)(vb.capacity >> 32));
	case R_CONFIG + VBLK_CFG_SIZE_MAX:
		return (VBLK_SIZE_MAX);
	case R_CONFIG + VBLK_CFG_SEG_MAX:
		return (VBLK_SEG_MAX);
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vb.queue_sel < VBLK_NQUEUES ?
	    &vb.q[vb.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vb.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vb.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vb.drv_feat_sel < VF_WORDS)
			vb.drv_feat[vb.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vb.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v == 0)
			vblk_drain(vm);
		break;
	case R_INT_ACK:
		vb.isr &= ~v;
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
			vq_queue_write(vm, q, off, v, VBLK_QUEUE_MAX,
			    &vb.status, "virtio-blk");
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
	uint32_t	v;

	if (!vb.enabled || addr < VBLK_MMIO_BASE ||
	    addr - VBLK_MMIO_BASE >= VBLK_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);

	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, addr - VBLK_MMIO_BASE, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(addr - VBLK_MMIO_BASE);
			memcpy(data, &v, sizeof(v));
		}
	}
	return (1);
}

/*
 * The disk is a regular file, open read-write, of whole sectors and
 * at least one.  Refused before the guest exists, like the bus fd;
 * a path never reaches us, so this is the only check there is.
 */
int
vblk_check_fd(int fd)
{
	struct stat	st;
	int		fl;

	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		warnx("disk fd %d is not a regular file", fd);
		return (-1);
	}
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || (fl & O_ACCMODE) != O_RDWR) {
		warnx("disk fd %d is not open read-write", fd);
		return (-1);
	}
	if (st.st_size <= 0 || st.st_size % VBLK_SECTOR != 0) {
		warnx("disk fd %d: %lld bytes is not whole sectors", fd,
		    (long long)st.st_size);
		return (-1);
	}
	return (0);
}

int
vblk_start(struct vm *vm, int fd)
{
	struct stat	st;

	if (vblk_check_fd(fd) != 0 || fstat(fd, &st) != 0)
		return (-1);
	vblk_reset();
	vb.fd = fd;
	vb.capacity = (uint64_t)st.st_size / VBLK_SECTOR;
	vb.enabled = 1;
	return (0);
}

void
vblk_stop(void)
{
	if (!vb.enabled)
		return;
	vb.enabled = 0;
	(void)close(vb.fd);
	vb.fd = -1;
}
