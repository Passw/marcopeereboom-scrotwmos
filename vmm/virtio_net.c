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
 * virtio_net — virtio-mmio (v2) network device, the wire without qemu.
 *
 * Two queues: queue 0 is receive (host to guest), queue 1 is transmit
 * (guest to host).  The host side is one descriptor the launcher handed
 * us, so the VMM never touches the network stack: a tap the monitor
 * opened, addressed, and routed before it dropped privilege (nat; the
 * host kernel does L3, L4, and NAT), or the client end of a switch port,
 * an AF_UNIX SOCK_SEQPACKET socket (switch; the net VM routes).  We
 * shuttle opaque Ethernet frames across it.  The device offers one
 * feature of its own, MAC, plus the VERSION_1 high-word bit: no checksum
 * offload, no GSO, no mergeable rx buffers, no control queue.  Under
 * VERSION_1 every frame on both queues is prefixed by a 12-byte
 * virtio_net_hdr whose only live field is num_buffers, which is 1 -- one
 * frame is always one chain.
 *
 * No copy: a frame moves once, by the kernel, between the tap and the
 * guest's own buffers.  A posted rx chain, past its header and at most
 * VNET_FRAME_MAX long, is the iovec readv(2) fills; a tx chain, past its
 * header, is the iovec writev(2) sends.  An rx chain with room for less
 * than the virtio spec's minimum buffer (12 + VNET_RX_FRAME_MIN) goes
 * back empty and unread, and the frame waits for the next; a frame
 * larger than the room -- one the tap's MTU let through -- reaches a
 * sink byte past it and is dropped, never delivered cut.  Guest RAM is
 * mapped read-write for the VMM's life (vm_create), so no read or write
 * faults on it.
 *
 * Threading.  The vcpu thread owns the register block and drains tx from
 * the QueueNotify exit.  An io thread owns the tap and the rx queue: it
 * reads only while a chain is posted, and an rx notify wakes it.  One
 * mutex guards device state, and every call into the tap is made under
 * it: each is non-blocking, and a read into a chain must not outlive the
 * ring it came from, which a reset or a READY on the vcpu thread tears
 * down.  A tx frame the tap cannot take yet parks and the io thread
 * finishes it on POLLOUT, and a wake pipe tells the io thread when the
 * vcpu thread changed what it should wait for.  KVM_IRQ_LINE is safe
 * from either thread.  The tap is the io thread's alone to close; a tx
 * write that fails only raises a flag and wakes it, so there is one
 * closer and no race on the descriptor.  A pass holds the mutex for at
 * most a ring's worth of reads or writes; the vcpu waits for it only
 * when it touches this device.
 *
 * Unlike a console a dead tap does not end the guest: it is a cable
 * pulled, not a session owner leaving.  The link goes down, frames to
 * it vanish as on any unplugged NIC, and the guest runs on.  A port
 * whose switch end is held but not read is not a dead cable: a tx frame
 * parks once the socket's queue is full, and the guest's tx stops until
 * a switch reads.  On a port, a read of 0 is EOF or an empty message;
 * both take the link down, so the switch never sends an empty one.
 *
 * Trust boundary: we are the good guy.  The VMM owns the register block,
 * the tap, and the interrupt line; the guest owns only its ring memory,
 * and ring memory is therefore hostile.  A chain's addresses and lengths
 * are fixed the moment it is taken (vq_chain), so a guest that rewrites
 * a descriptor afterwards changes nothing the device uses; a guest that
 * rewrites a buffer while it is being sent changes only its own frame,
 * which the device never parses and the kernel copies once, inside the
 * call.  Every descriptor is bounds-checked against guest RAM through
 * vq_chain(), every ring index against the ring size, every walk capped
 * at the ring size.  A ring that lies is a compromised guest -- the
 * driver is ours, signed -- so the device stops serving and halts the
 * guest with the hostile exit.  It never reaches a byte outside guest
 * RAM and never takes the VMM down with it.  The ring machinery is
 * virtqueue.c, one copy for every device.  A merely malformed frame --
 * shorter than the header and an ethernet header, or larger than the
 * wire allows -- is not a lie: it is dropped, its buffer returned, and
 * the guest runs on.
 */

#define _GNU_SOURCE	/* pipe2(2) */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Device parameters; the register map is virtio_mmio.h. */
#define VNET_VENDOR	0x006d7773	/* "swm" */
#define VF_WORDS	2		/* 64 feature bits, two selectors */
/*
 * The most descriptors one frame may span.  Without GSO the guest never
 * builds a packet larger than the MTU -- a header, a linear skb, a few
 * page fragments -- so this is far more than a frame needs; sized to the
 * ring, as virtio_blk sizes its own, so a chain the length of the ring
 * is served rather than mistaken for a lie.  A chain longer than the
 * ring is a ring that lies, and vq_chain() refuses it.
 */
#define VNET_NSEGS	VNET_QUEUE_MAX
_Static_assert(VNET_NSEGS + 1 <= IOV_MAX, "a chain and the sink byte");

/*
 * A tx frame taken from the guest, waiting for the tap to take it: the
 * frame as an iovec over guest RAM, resolved once, when it was taken.
 */
struct txpend {
	struct iovec	iov[VNET_NSEGS];
	int		iovcnt;
	uint16_t	head;		/* the chain to return when it lands */
	int		active;
};

/*
 * The same MAC for every guest: each guest is alone on its own tap, a
 * point-to-point segment the host routes (host-as-router, NAT), so no
 * two of these ever share a link and the address never collides.  A day
 * that ever bridges taps together must give each guest its own MAC.
 */
static const uint8_t vnet_mac[VNET_CFG_MAC_LEN] = {
	0x02, 0x00, 0x00, 0x00, 0x00, 0x02	/* locally administered, unicast */
};

static struct {
	pthread_mutex_t		mtx;
	pthread_t		thread;
	int			enabled;
	int			tap_fd;		/* the tap; -1 once the link is down */
	int			tap_err;	/* a tx write failed: io thread reaps it */
	int			wake[2];	/* vcpu -> io thread: look again */
	int			stop;

	uint32_t		status;
	uint32_t		dev_feat_sel;
	uint32_t		drv_feat_sel;
	uint32_t		drv_feat[VF_WORDS];
	uint32_t		queue_sel;
	uint32_t		isr;
	struct vq		q[VNET_NQUEUES];
	struct txpend		txp;
	int			rx_armed;	/* the io thread polls POLLIN */
	int			rx_runt_said;	/* runt rx buffer: said */
} vn = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.tap_fd = -1,
	.wake = { -1, -1 },
};

/* The used-buffer interrupt: note it in the isr, then raise the line. */
static void
raise_irq(struct vm *vm)
{
	vn.isr |= INT_VRING;
	vq_irq(vm, VNET_IRQ, 1);
}

/* Tell the io thread to recompute what it waits for. */
static void
io_wake(void)
{
	uint8_t	b = 0;

	if (vn.wake[1] != -1)
		(void)write(vn.wake[1], &b, sizeof(b));
}

static void
close_fd(int *fd)
{
	if (*fd != -1)
		(void)close(*fd);
	*fd = -1;
}

/* The ring lied; vq_wedge() says what that means.  Ours is the net. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vn.status, "virtio-net", what);
}

static void	tx_drain(struct vm *);

/*
 * The link is down: the tap errored, hung up, or reached EOF.  Only the
 * io thread runs this, so it is the one closer.  Frames the tap still
 * held go with it; a parked tx chain and the chains behind it return, as
 * frames to an unplugged NIC vanish, so the guest's tx does not stall
 * waiting for a POLLOUT that never comes.  The guest keeps running with
 * a dead cable.  Mutex held.
 */
static void
tap_gone(struct vm *vm)
{
	close_fd(&vn.tap_fd);
	tx_drain(vm);		/* a parked chain and its followers return */
	io_wake();
}

/*
 * The 12-byte virtio_net_hdr at the head of an rx chain, wherever the
 * segments cut it: all zero but num_buffers, 1 -- one frame, one chain.
 * The caller checked the chain holds at least 12 + VNET_RX_FRAME_MIN.
 */
static void
hdr_put(const struct vq_seg *segs, uint32_t n)
{
	uint8_t		hdr[VNET_HDR_LEN];
	uint32_t	i, off, len;

	memset(hdr, 0, sizeof(hdr));
	hdr[VNET_HDR_NUM_BUFFERS] = 1;
	for (i = 0, off = 0; i < n && off < sizeof(hdr); i++) {
		len = sizeof(hdr) - off;
		if (segs[i].len < len)
			len = segs[i].len;
		if (len > 0)
			memcpy(segs[i].p, hdr + off, len);
		off += len;
	}
}

/*
 * Host to guest, on the io thread: read frames from the tap straight
 * into the posted rx chains, one a chain, while chains and frames last
 * -- at most a ring's worth a pass -- then raise one interrupt for them.
 * A chain whose descriptors lie wedges the device.  A runt chain returns
 * empty and unread: the frame waits for the next.  A frame the chain
 * cannot hold reaches the sink byte and is dropped, its chain returned
 * empty.  EOF or an error but EAGAIN and EINTR is a dead link.  Mutex
 * held.
 */
static void
rx_fill(struct vm *vm)
{
	struct vq	*q = &vn.q[VNET_RXQ];
	struct vq_seg	 segs[VNET_NSEGS];
	struct iovec	 iov[VNET_NSEGS + 1];
	uint64_t	 room;
	uint32_t	 i, n, cnt, k, len;
	uint16_t	 head;
	uint8_t		 sink;
	ssize_t		 nr;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vn.tap_fd != -1 && vq_live(q, vn.status);
	    k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "rx avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, segs, VNET_NSEGS, &n) != 0) {
			wedge(vm, "rx descriptor");
			break;
		}
		for (i = 0, room = 0; i < n && segs[i].write; i++)
			room += segs[i].len;
		if (i < n) {
			wedge(vm, "rx descriptor");
			break;
		}
		len = 0;
		if (room >= VNET_HDR_LEN + VNET_RX_FRAME_MIN) {
			cnt = vq_iov(segs, n, VNET_HDR_LEN, VNET_FRAME_MAX,
			    iov);
			iov[cnt].iov_base = &sink;
			iov[cnt].iov_len = sizeof(sink);
			nr = readv(vn.tap_fd, iov, (int)cnt + 1);
			/* Nothing to read: the chain stays posted. */
			if (nr < 0 && (errno == EAGAIN || errno == EINTR))
				break;
			if (nr <= 0) {
				tap_gone(vm);
				break;
			}
			if ((uint64_t)nr <= room - VNET_HDR_LEN &&
			    nr <= VNET_FRAME_MAX) {
				hdr_put(segs, n);
				len = VNET_HDR_LEN + (uint32_t)nr;
			}
		} else if (!vn.rx_runt_said) {
			vn.rx_runt_said = 1;
			warnx("virtio-net: rx buffers under %d bytes are "
			    "returned empty", VNET_HDR_LEN + VNET_RX_FRAME_MIN);
		}
		rv = vq_used(vm, q, head, len);
		if (rv < 0) {
			wedge(vm, "rx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		raise_irq(vm);
}

/*
 * Take one tx chain: validate every descriptor readable and in RAM, and
 * keep the frame past the 12-byte header as an iovec over guest RAM.
 * Returns 0 with the frame taken, 1 when the chain is malformed
 * (shorter than the header and an ethernet header, or a frame larger
 * than the wire allows) -- drop it, its buffer is still returned -- and
 * -1 when the chain lies.  A tap refuses a frame shorter than an
 * ethernet header with EINVAL; sent, it would read as a dead link and
 * pull the guest's own cable.
 */
static int
tx_take(struct vm *vm, const struct vq *q, uint16_t head)
{
	struct vq_seg	segs[VNET_NSEGS];
	uint64_t	total;
	uint32_t	n, i;

	if (vq_chain(vm, q, head, segs, VNET_NSEGS, &n) != 0)
		return (-1);
	/*
	 * Sum the chain in 64 bits: a descriptor may span all of guest
	 * RAM, so up to VNET_NSEGS of them overflow a 32-bit total, and a
	 * total that wraps would slip past the bound below and hand the tap
	 * gigabytes as one frame.  virtio_blk.c totals in 64 bits for the
	 * same reason.
	 */
	for (i = 0, total = 0; i < n; i++) {
		if (segs[i].write)
			return (-1);
		total += segs[i].len;
	}
	if (total < VNET_HDR_LEN + VNET_FRAME_MIN ||
	    total - VNET_HDR_LEN > VNET_FRAME_MAX)
		return (1);
	vn.txp.iovcnt = (int)vq_iov(segs, n, VNET_HDR_LEN,
	    total - VNET_HDR_LEN, vn.txp.iov);
	return (0);
}

/*
 * Push the taken tx frame at the tap without blocking.  1 when it left
 * (or the link is down, so it vanishes as on an unplugged NIC), 0 when
 * the tap is full and the frame stays parked for POLLOUT.  A write
 * error is a dead link: flag it and wake the io thread, the one closer,
 * and treat the frame as gone so its buffer is reclaimed.  A tap write
 * is one frame, all or nothing -- a non-negative return took it.
 */
static int
tx_write(void)
{
	ssize_t	nw;

	if (vn.tap_fd == -1)
		return (1);
	nw = writev(vn.tap_fd, vn.txp.iov, vn.txp.iovcnt);
	if (nw >= 0)
		return (1);
	if (errno == EAGAIN || errno == EINTR)
		return (0);
	vn.tap_err = 1;
	io_wake();
	return (1);
}

/*
 * Guest to host.  Serve tx chains to the tap, at most one ring's worth
 * per pass.  A frame the tap cannot take yet parks, its chain still the
 * guest's, and the io thread finishes it on POLLOUT.  Runs on the vcpu
 * thread from the notify exit, and on the io thread from POLLOUT and
 * when the link drops (tap_gone).  Mutex held.
 */
static void
tx_drain(struct vm *vm)
{
	struct vq	*q = &vn.q[VNET_TXQ];
	uint32_t	 k;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, vn.status); k++) {
		if (!vn.txp.active) {
			rv = vq_peek(vm, q, &vn.txp.head);
			if (rv < 0)
				wedge(vm, "tx avail ring");
			if (rv <= 0)
				break;
			rv = tx_take(vm, q, vn.txp.head);
			if (rv < 0) {
				wedge(vm, "tx descriptor");
				break;
			}
			if (rv > 0) {
				/* Malformed frame: drop it, return its buffer. */
				rv = vq_used(vm, q, vn.txp.head, 0);
				if (rv < 0) {
					wedge(vm, "tx used ring");
					break;
				}
				irq |= rv;
				continue;
			}
			vn.txp.active = 1;
		}
		if (tx_write() == 0) {
			io_wake();	/* the io thread waits for POLLOUT */
			break;
		}
		vn.txp.active = 0;
		rv = vq_used(vm, q, vn.txp.head, 0);
		if (rv < 0) {
			wedge(vm, "tx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		raise_irq(vm);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten, and a parked tx frame goes with the
 * ring that held it -- a reset is a full teardown, and a stale frame
 * across it is meaningless (the guest's stack will retransmit).  Mutex
 * held.
 */
static void
vnet_reset(void)
{
	memset(vn.q, 0, sizeof(vn.q));
	memset(&vn.txp, 0, sizeof(vn.txp));
	memset(vn.drv_feat, 0, sizeof(vn.drv_feat));
	vn.status = 0;
	vn.isr = 0;
	vn.dev_feat_sel = 0;
	vn.drv_feat_sel = 0;
	vn.queue_sel = 0;
	io_wake();
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted VERSION_1 -- non-negotiable for a v2 device -- and nothing
 * outside what we offered: MAC may be taken or left, no other bit may
 * be set.  NEEDS_RESET is the device's bit, never the driver's to set,
 * and once we set it, it outlives every write but zero.
 */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		vnet_reset();
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vn.drv_feat[1] != VF_VERSION_1 ||
	    (vn.drv_feat[0] & ~VNET_F_MAC) != 0))
		v &= ~VIRTIO_S_FEATURES_OK;
	vn.status = v | (vn.status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Queue geometry, checked once when the driver flips QueueReady; see
 * vq_queue_write().  A READY write to the tx queue drops a parked tx
 * frame: the ring it came from is being torn down.  Another queue's
 * READY leaves it alone, or the frame would go out twice.
 */
static void
queue_write(struct vm *vm, struct vq *q, uint64_t off, uint32_t v)
{
	if (off == R_QUEUE_READY && q == &vn.q[VNET_TXQ])
		memset(&vn.txp, 0, sizeof(vn.txp));
	vq_queue_write(vm, q, off, v, VNET_QUEUE_MAX, &vn.status, "virtio-net");
}

/*
 * Control-register reads (offsets below the config space), 32-bit only.
 * Everything not listed -- the legacy v1 registers, shared memory --
 * reads as zero.
 */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vn.queue_sel < VNET_NQUEUES ?
	    &vn.q[vn.queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_NET);
	case R_VENDOR_ID:
		return (VNET_VENDOR);
	case R_DEV_FEAT:
		if (vn.dev_feat_sel == 0)
			return (VNET_F_MAC);
		return (vn.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VNET_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vn.isr);
	case R_STATUS:
		return (vn.status);
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vn.queue_sel < VNET_NQUEUES ?
	    &vn.q[vn.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vn.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vn.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vn.drv_feat_sel < VF_WORDS)
			vn.drv_feat[vn.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vn.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v == VNET_RXQ && !vn.rx_armed)
			io_wake();	/* a chain to read into */
		else if (v == VNET_TXQ)
			tx_drain(vm);
		break;
	case R_INT_ACK:
		vn.isr &= ~v;
		if (vn.isr == 0)
			vq_irq(vm, VNET_IRQ, 0);
		break;
	case R_STATUS:
		status_write(v);
		io_wake();	/* a queue may have come alive */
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
			queue_write(vm, q, off, v);
		if (off == R_QUEUE_READY)
			io_wake();
		break;
	default:
		break;
	}
}

/*
 * Config space (offsets from R_CONFIG), read at natural width: the
 * driver reads mac[6] a byte at a time.  It is read-only -- the guest
 * does not set its own MAC here -- so writes vanish.  Bytes past the
 * MAC read as zero; a read wider than the field returns what overlaps
 * it and zero beyond, never a byte from outside the image.
 */
static void
cfg_access(uint64_t c, uint32_t len, uint8_t *data, int is_write)
{
	uint32_t	i;
	uint64_t	off;

	if (is_write)
		return;
	memset(data, 0, len);
	for (i = 0; i < len; i++) {
		off = c + i;		/* mac[6] is the whole config, at offset 0 */
		if (off < VNET_CFG_MAC_LEN)
			data[i] = vnet_mac[off];
	}
}

/*
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.  The
 * control registers are 32-bit; the config space is read at its natural
 * width.  The offset is bounded before it selects anything, so the
 * guest cannot reach past the window.
 */
int
vnet_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	uint64_t	off;
	uint32_t	v;

	if (!vn.enabled || addr < VNET_MMIO_BASE ||
	    addr - VNET_MMIO_BASE >= VNET_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	off = addr - VNET_MMIO_BASE;

	pthread_mutex_lock(&vn.mtx);
	if (off >= R_CONFIG) {
		cfg_access(off - R_CONFIG, len, data, is_write);
	} else if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, off, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(off);
			memcpy(data, &v, sizeof(v));
		}
	}
	pthread_mutex_unlock(&vn.mtx);
	return (1);
}

/* Drain the wake pipe; its only content is "look again". */
static void
io_drain_wake(void)
{
	uint8_t	b[64];

	while (read(vn.wake[0], b, sizeof(b)) > 0)
		continue;
}

/*
 * One event on the tap: a frame to receive, room to send, or a
 * hang-up.  Asked for POLLIN only while a chain is posted, so a guest
 * not up yet, or one that stops posting buffers, leaves the frames in
 * the tap: never our memory, never a torn frame.  While a chain was
 * posted when the io thread last looked, frames ahead of a hang-up are
 * read before it; otherwise a hang-up drops what the tap still held, as
 * the link goes down.
 */
static void
io_tap(struct vm *vm, const struct pollfd *pfd)
{
	pthread_mutex_lock(&vn.mtx);
	if (pfd->revents & POLLIN)
		rx_fill(vm);
	else if (pfd->revents & (POLLHUP | POLLERR | POLLNVAL))
		tap_gone(vm);
	if (vn.tap_fd != -1 && (pfd->revents & POLLOUT))
		tx_drain(vm);
	pthread_mutex_unlock(&vn.mtx);
}

/*
 * Whether the rx queue has a chain to read into.  An avail ring that
 * lies wedges the device.  Mutex held.
 */
static int
rx_ready(struct vm *vm)
{
	struct vq	*q = &vn.q[VNET_RXQ];
	uint16_t	 head;
	int		 rv;

	if (!vq_live(q, vn.status))
		return (0);
	rv = vq_peek(vm, q, &head);
	if (rv < 0)
		wedge(vm, "rx avail ring");
	return (rv > 0);
}

/*
 * The io thread: whatever the tap sends, until the link goes down or
 * the guest stops.  The tap is this thread's alone -- it is the one
 * that closes it, on its own read error or when a failed tx write
 * flagged it.  What it waits for is recomputed from device state on
 * every wake.
 */
static void *
io_thread(void *arg)
{
	struct vm	*vm = arg;
	struct pollfd	 pfd[2];

	pfd[0].fd = vn.wake[0];
	pfd[0].events = POLLIN;
	for (;;) {
		pthread_mutex_lock(&vn.mtx);
		if (vn.stop || vn.tap_fd == -1) {
			pthread_mutex_unlock(&vn.mtx);
			break;
		}
		if (vn.tap_err) {
			tap_gone(vm);
			pthread_mutex_unlock(&vn.mtx);
			continue;	/* tap_fd is -1 now: the next pass ends */
		}
		pfd[1].fd = vn.tap_fd;
		pfd[1].events = 0;
		/* Armed, an rx notify need not wake us: POLLIN is set. */
		vn.rx_armed = rx_ready(vm);
		if (vn.rx_armed)
			pfd[1].events |= POLLIN;
		/*
		 * A parked chain is served only on a live queue, or a guest
		 * that clears DRIVER_OK over one spins this thread.
		 */
		if (vn.txp.active && vq_live(&vn.q[VNET_TXQ], vn.status))
			pfd[1].events |= POLLOUT;
		pthread_mutex_unlock(&vn.mtx);

		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, -1) <= 0)
			continue;
		if (pfd[0].revents & POLLIN)
			io_drain_wake();
		if (pfd[1].revents != 0)
			io_tap(vm, &pfd[1]);
	}
	return (NULL);
}

/*
 * The tap the launcher handed us: it must be a character device (a real
 * tap) or a socket (a switch port), never a pipe or a file -- both lack
 * the frame boundaries the wire depends on.  Named so a launcher bug is
 * findable.  The fd's provenance is the monitor, which is trusted: the
 * device relies on it being a real tap or a SOCK_SEQPACKET port, which
 * keep frame boundaries and honour O_NONBLOCK, since a blocking read or
 * write under the mutex would stall the vcpu.  The VMM holds the file
 * description's only descriptor -- the monitor closes its own after the
 * launch -- so nothing else can clear O_NONBLOCK.  The check here is the
 * coarse gate, not that guarantee.
 */
int
vnet_check_fd(int fd)
{
	struct stat	st;

	if (fd < 0 || fstat(fd, &st) != 0 ||
	    (!S_ISCHR(st.st_mode) && !S_ISSOCK(st.st_mode))) {
		warnx("net fd %d is not a tap or a socket", fd);
		return (-1);
	}
	return (0);
}

/*
 * Bring the link up on the tap or port the launcher handed us: ours now,
 * non-blocking, closed on exec.  Then the device at reset and the io
 * thread.  Runs before the vcpu does, so the enabled flag needs no
 * lock.  The stop and kick signals belong to the vcpu thread; they are
 * blocked around the create so the io thread can never swallow the one
 * that has to interrupt KVM_RUN.
 */
int
vnet_start(struct vm *vm, int fd)
{
	sigset_t	set, old;
	int		rv, flags;

	if (vnet_check_fd(fd) != 0)
		return (-1);
	flags = fcntl(fd, F_GETFL);
	if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
	    fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		warn("tap fd %d", fd);
		return (-1);
	}
	vn.stop = 0;
	vn.tap_err = 0;
	vn.rx_armed = 0;
	vn.rx_runt_said = 0;
	vnet_reset();
	if (pipe2(vn.wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		warn("pipe");
		vn.wake[0] = vn.wake[1] = -1;
		return (-1);
	}
	vn.tap_fd = fd;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	rv = pthread_create(&vn.thread, NULL, io_thread, vm);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rv != 0) {
		warnx("pthread_create: %s", strerror(rv));
		vn.tap_fd = -1;
		close_fd(&vn.wake[0]);
		close_fd(&vn.wake[1]);
		return (-1);
	}
	vn.enabled = 1;
	return (0);
}

/*
 * Tear the link down once the guest is gone: stop the io thread and
 * drop the tap.
 */
void
vnet_stop(void)
{
	if (!vn.enabled)
		return;
	pthread_mutex_lock(&vn.mtx);
	vn.stop = 1;
	pthread_mutex_unlock(&vn.mtx);
	io_wake();
	(void)pthread_join(vn.thread, NULL);
	close_fd(&vn.tap_fd);
	close_fd(&vn.wake[0]);
	close_fd(&vn.wake[1]);
	vn.enabled = 0;
}
