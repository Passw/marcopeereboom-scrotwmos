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
 * virtio_console — virtio-mmio (v2) console, the bus wire without qemu.
 *
 * One port, MULTIPORT, so the guest agent owns /dev/vport0p0 and its
 * open(2) tells us when the guest is listening: the driver discards
 * data that arrives before a port is connected, so nothing may be
 * delivered until the guest says PORT_OPEN.  Queue 0 is port data rx
 * (host to guest), queue 1 is port data tx, queues 2 and 3 are the
 * control ring the PORT_* dance rides on.  The host side is one
 * socket the launcher handed us — its end of a socketpair, the bus —
 * so there is one peer by construction, no path anyone else could
 * reach, and nothing to listen on.  The peer is the session's owner;
 * its hang-up ends the guest.
 *
 * Threading: the vcpu thread owns the register block and drives tx
 * from the QueueNotify exit, because the console driver spins on the
 * used ring until its chain comes back.  An io thread owns the socket
 * and the rx queue.  One mutex guards the device state, and nothing
 * blocks under it: the peer socket is non-blocking, a tx chain the
 * peer cannot take yet parks in the ring and the io thread finishes it
 * on POLLOUT, and a wake pipe tells the io thread when the vcpu thread
 * changed what it should wait for.  KVM_IRQ_LINE is safe from either
 * thread.
 *
 * The bus is spoken by the compositor first, seconds before the guest
 * has a driver up, so no byte the peer sends may ever be lost: the
 * socket is read only while the rx queue is live, so early bytes wait
 * in the kernel's socket buffer, and what was read stays pending
 * across a driver reset until the driver comes back for it.
 *
 * Trust boundary: we are the good guy.  The VMM owns the register
 * block, the socket, and the interrupt line; the guest owns only its
 * ring memory, and ring memory is therefore hostile.  Every descriptor
 * address and length is bounds-checked against guest RAM, every ring
 * index against the ring size, and every chain walk and every pass
 * over a ring is capped at the ring size.  A ring that lies is a
 * compromised guest kernel — the driver is ours, signed — so the
 * device stops serving and halts the guest with the hostile exit.  It
 * never reaches a byte outside guest RAM and never takes the VMM down
 * with it.
 */

#define _GNU_SOURCE	/* pipe2(2) */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Device parameters; the register map is virtio_mmio.h. */
#define VCON_VENDOR	0x006d7773	/* "swm" */
#define VCON_RXBUF	4096		/* one driver rx buffer */
#define VCON_NQUEUES	4
#define VCON_RXQ	0		/* port 0 data, host to guest */
#define VCON_TXQ	1		/* port 0 data, guest to host */
#define VCON_CRXQ	2		/* control, host to guest */
#define VCON_CTXQ	3		/* control, guest to host */
#define VCON_NPORTS	1
#define VCON_CTL_PENDING	8	/* control answers not yet taken */
#define VF_WORDS	2		/* 64 feature bits, two selectors */

struct vq {
	uint32_t	num;
	uint32_t	ready;
	uint64_t	desc;
	uint64_t	avail;
	uint64_t	used;
	uint16_t	last_avail;
	uint16_t	used_idx;
};

/* A tx chain the peer has not taken yet: where we are in it. */
struct txpend {
	uint32_t	off;		/* bytes of the descriptor sent */
	uint32_t	n;		/* descriptors walked: the chain cap */
	uint16_t	head;
	uint16_t	idx;		/* descriptor being sent */
	int		active;
};

static struct {
	pthread_mutex_t		mtx;
	pthread_t		thread;
	int			enabled;
	int			client_fd;	/* the bus; -1 once the peer left */
	int			wake[2];	/* vcpu -> io thread: look again */
	int			stop;

	uint32_t		status;
	uint32_t		dev_feat_sel;
	uint32_t		drv_feat_sel;
	uint32_t		drv_feat[VF_WORDS];
	uint32_t		queue_sel;
	uint32_t		isr;
	struct vq		q[VCON_NQUEUES];
	struct txpend		txp;

	/* The port dance: the gate, and answers awaiting ring room. */
	int			guest_open;
	uint32_t		ctl_npend;
	struct vcon_ctl		ctl_pend[VCON_CTL_PENDING];

	/* Host bytes the guest has not yet given us buffers for. */
	uint8_t			rx_buf[VCON_RXBUF];
	uint32_t		rx_off;
	uint32_t		rx_len;
} vc = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.client_fd = -1,
	.wake = { -1, -1 },
};

/*
 * Translate a guest physical range.  NULL means the guest lied.
 */
static uint8_t *
gpa_ptr(struct vm *vm, uint64_t addr, uint64_t len)
{
	if (len == 0 || len > vm->ram_size || addr > vm->ram_size - len)
		return (NULL);
	return (vm->ram + addr);
}

static void
pulse_irq(struct vm *vm)
{
	struct kvm_irq_level	irq;

	memset(&irq, 0, sizeof(irq));
	irq.irq = VCON_IRQ;
	irq.level = 1;
	(void)ioctl(vm->vm_fd, KVM_IRQ_LINE, &irq);
	irq.level = 0;
	(void)ioctl(vm->vm_fd, KVM_IRQ_LINE, &irq);
}

/* Tell the io thread to recompute what it waits for. */
static void
io_wake(void)
{
	uint8_t	b = 0;

	if (vc.wake[1] != -1)
		(void)write(vc.wake[1], &b, sizeof(b));
}

static void
close_fd(int *fd)
{
	if (*fd != -1)
		(void)close(*fd);
	*fd = -1;
}

/*
 * A queue is served only by a driver that finished the whole dance:
 * features accepted, DRIVER_OK set, and nothing hostile since.
 */
static int
vq_live(const struct vq *q)
{
	return (q->ready && (vc.status & VIRTIO_S_FEATURES_OK) &&
	    (vc.status & VIRTIO_S_DRIVER_OK) &&
	    !(vc.status & VIRTIO_S_NEEDS_RESET));
}

/*
 * The ring lied.  The driver is ours, so this is a compromised guest,
 * not a bug to retry: stop serving both queues and halt the guest with
 * the hostile exit.  The status bit keeps the device quiet until the
 * halt lands, and makes the log line once per wedge, so once per VMM.
 */
static void
vq_wedge(struct vm *vm, const char *what)
{
	if (!(vc.status & VIRTIO_S_NEEDS_RESET)) {
		warnx("virtio-console: hostile %s, halting guest", what);
		vm_halt(vm, VMM_HALT_HOSTILE);
	}
	vc.status |= VIRTIO_S_NEEDS_RESET;
}

/*
 * Fetch descriptor i from the table.  -1 means a hostile index or
 * address.  The copy is what gets used, so the guest cannot change a
 * descriptor between its check and its use.
 */
static int
vq_desc(struct vm *vm, const struct vq *q, uint16_t i, struct vring_desc *d)
{
	uint8_t	*p;

	if (i >= q->num)
		return (-1);
	p = gpa_ptr(vm, q->desc + VRING_DESC_SIZE(i), sizeof(*d));
	if (p == NULL)
		return (-1);
	memcpy(d, p, sizeof(*d));
	return (0);
}

/*
 * Peek the next available chain head without consuming it.  1 with
 * *head set, 0 when the driver has nothing queued, -1 when the avail
 * ring lies.  Nothing is consumed until vq_used(), so a hostile ring
 * never costs us a chain we did not serve.
 */
static int
vq_peek(struct vm *vm, const struct vq *q, uint16_t *head)
{
	uint8_t		*a;
	uint16_t	 idx;

	a = gpa_ptr(vm, q->avail, VRING_AVAIL_SIZE(q->num));
	if (a == NULL)
		return (-1);
	idx = __atomic_load_n((uint16_t *)(a + VRING_AVAIL_IDX),
	    __ATOMIC_ACQUIRE);
	if (idx == q->last_avail)
		return (0);
	if ((uint16_t)(idx - q->last_avail) > q->num)
		return (-1);
	*head = __atomic_load_n((uint16_t *)(a +
	    VRING_AVAIL_RING(q->last_avail % q->num)), __ATOMIC_RELAXED);
	if (*head >= q->num)
		return (-1);
	return (1);
}

/*
 * Hand the chain at the head of the avail ring back to the driver:
 * used element, then the index that publishes it, then the interrupt
 * unless the driver opted out in the avail flags.  1 = an interrupt
 * is owed (callers batch the pulse), 0 = not, -1 = the used ring
 * lies.  Mutex held.
 */
static int
vq_used(struct vm *vm, struct vq *q, uint16_t head, uint32_t len)
{
	uint8_t		*u, *a, *e;
	uint16_t	 flags;

	u = gpa_ptr(vm, q->used, VRING_USED_SIZE(q->num));
	a = gpa_ptr(vm, q->avail, VRING_AVAIL_SIZE(q->num));
	if (u == NULL || a == NULL)
		return (-1);
	e = u + VRING_USED_ELEM(q->used_idx % q->num);
	__atomic_store_n((uint32_t *)(e + offsetof(struct vring_used_elem, id)),
	    (uint32_t)head, __ATOMIC_RELAXED);
	__atomic_store_n((uint32_t *)(e + offsetof(struct vring_used_elem, len)),
	    len, __ATOMIC_RELAXED);
	q->used_idx++;
	q->last_avail++;
	__atomic_store_n((uint16_t *)(u + VRING_USED_IDX), q->used_idx,
	    __ATOMIC_RELEASE);

	/*
	 * Publish, then look.  The driver enables interrupts and then
	 * re-checks the used ring; a full fence on both sides is what
	 * keeps a notification from falling between the two.
	 */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	flags = __atomic_load_n((uint16_t *)(a + VRING_AVAIL_FLAGS),
	    __ATOMIC_RELAXED);
	if (flags & AVAIL_F_NO_INTERRUPT)
		return (0);
	vc.isr |= INT_VRING;
	return (1);
}

/*
 * A queue the driver just marked ready: a power-of-two size no larger
 * than we advertised, and three ring areas aligned as the spec demands
 * and lying entirely inside guest RAM.  The alignment is what makes
 * the atomic ring accesses above legal on every arch.
 */
static int
vq_valid(struct vm *vm, const struct vq *q)
{
	uint64_t	n = q->num;

	if (n == 0 || n > VCON_QUEUE_MAX || (n & (n - 1)) != 0)
		return (0);
	if (q->desc % VRING_DESC_ALIGN != 0 ||
	    q->avail % VRING_AVAIL_ALIGN != 0 ||
	    q->used % VRING_USED_ALIGN != 0)
		return (0);
	if (gpa_ptr(vm, q->desc, VRING_DESC_SIZE(n)) == NULL ||
	    gpa_ptr(vm, q->avail, VRING_AVAIL_SIZE(n)) == NULL ||
	    gpa_ptr(vm, q->used, VRING_USED_SIZE(n)) == NULL)
		return (0);
	return (1);
}

/*
 * Fill one rx chain from the pending buffer; *done is the byte count
 * placed.  -1 when a descriptor lies: every one must be device-
 * writable and inside guest RAM.  Zero-length ones are skipped.
 */
static int
rx_chain(struct vm *vm, const struct vq *q, uint16_t head, uint32_t *done)
{
	struct vring_desc	 d;
	uint8_t			*p;
	uint32_t		 len, n;
	uint16_t		 i;

	*done = 0;
	for (i = head, n = 0;; i = d.next, n++) {
		if (n >= q->num || vq_desc(vm, q, i, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) == 0)
			return (-1);
		len = vc.rx_len - *done;
		if (d.len < len)
			len = d.len;
		if (len > 0) {
			p = gpa_ptr(vm, d.addr, len);
			if (p == NULL)
				return (-1);
			memcpy(p, vc.rx_buf + vc.rx_off + *done, len);
			*done += len;
		}
		if (*done == vc.rx_len || (d.flags & DESC_F_NEXT) == 0)
			return (0);
	}
}

/*
 * Host to guest.  Serve rx chains from the pending buffer until one
 * side runs dry, at most one ring's worth per pass: a guest that feeds
 * chains as fast as we eat them does not keep this thread.  Gated on
 * the agent's PORT_OPEN: the driver discards what lands before that.
 * Mutex held; runs on whichever thread made it possible, bytes
 * arrived, buffers posted, or the gate opened.
 */
static void
rx_flush(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_RXQ];
	uint32_t	 done, k;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vc.rx_len > 0 && vc.guest_open &&
	    vq_live(q); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			vq_wedge(vm, "rx avail ring");
		if (rv <= 0)
			break;
		if (rx_chain(vm, q, head, &done) != 0) {
			vq_wedge(vm, "rx descriptor");
			break;
		}
		vc.rx_off += done;
		vc.rx_len -= done;
		if (vc.rx_len == 0) {
			vc.rx_off = 0;
			io_wake();	/* the io thread may read again */
		}
		rv = vq_used(vm, q, head, done);
		if (rv < 0) {
			vq_wedge(vm, "rx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		pulse_irq(vm);
}

/*
 * Push guest bytes at the peer without blocking.  Returns the count
 * taken; 0 means the peer is full and the chain parks until POLLOUT.
 * No peer, or a peer that died, takes everything: bytes to nowhere
 * vanish, as on any unplugged serial line, and the io thread reaps the
 * corpse on POLLHUP.  MSG_NOSIGNAL keeps it from SIGPIPE-ing the VMM.
 */
static size_t
tx_send(const uint8_t *p, size_t n)
{
	ssize_t	nw;

	if (vc.client_fd == -1)
		return (n);
	nw = send(vc.client_fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
	if (nw >= 0)
		return ((size_t)nw);
	if (errno == EAGAIN || errno == EINTR)
		return (0);
	return (n);
}

/*
 * Walk a tx chain once before any byte of it leaves: every descriptor
 * readable, inside RAM, the walk within the ring.  A chain that lies
 * sends nothing at all.  The checks in tx_chain() stay, for the guest
 * that rewrites a descriptor after this walk.
 */
static int
tx_check(struct vm *vm, const struct vq *q, uint16_t head)
{
	struct vring_desc	d;
	uint32_t		n;
	uint16_t		i;

	for (i = head, n = 0;; i = d.next, n++) {
		if (n >= q->num || vq_desc(vm, q, i, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) != 0 ||
		    (d.len > 0 && gpa_ptr(vm, d.addr, d.len) == NULL))
			return (-1);
		if ((d.flags & DESC_F_NEXT) == 0)
			return (0);
	}
}

/*
 * Continue the parked tx chain.  1 when all of it has left, 0 when the
 * peer is full (the state stays parked), -1 when a descriptor lies.
 * The descriptor is re-read on every resume and re-checked before
 * use, so a guest that rewrites it mid-chain changes only its own
 * bytes.
 */
static int
tx_chain(struct vm *vm, const struct vq *q)
{
	struct txpend		*t = &vc.txp;
	struct vring_desc	 d;
	uint8_t			*p;
	size_t			 sent;

	for (;;) {
		if (t->n >= q->num || vq_desc(vm, q, t->idx, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) != 0)
			return (-1);
		if (d.len > 0) {
			p = gpa_ptr(vm, d.addr, d.len);
			if (p == NULL)
				return (-1);
			while (t->off < d.len) {
				sent = tx_send(p + t->off, d.len - t->off);
				if (sent == 0)
					return (0);
				t->off += sent;
			}
		}
		if ((d.flags & DESC_F_NEXT) == 0)
			return (1);
		t->idx = d.next;
		t->off = 0;
		t->n++;
	}
}

/*
 * Guest to host.  Serve tx chains to the peer, at most one ring's
 * worth per pass.  The driver spins until its chain comes back, so the
 * vcpu thread runs this inside the notify exit; a chain the peer
 * cannot take yet stays parked, and the io thread finishes it.  Mutex
 * held.
 */
static void
tx_drain(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_TXQ];
	uint32_t	 k;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q); k++) {
		if (!vc.txp.active) {
			rv = vq_peek(vm, q, &vc.txp.head);
			if (rv < 0)
				vq_wedge(vm, "tx avail ring");
			if (rv <= 0)
				break;
			if (tx_check(vm, q, vc.txp.head) != 0) {
				vq_wedge(vm, "tx descriptor");
				break;
			}
			vc.txp.idx = vc.txp.head;
			vc.txp.off = 0;
			vc.txp.n = 0;
			vc.txp.active = 1;
		}
		rv = tx_chain(vm, q);
		if (rv < 0) {
			vq_wedge(vm, "tx descriptor");
			break;
		}
		if (rv == 0) {
			io_wake();	/* the io thread waits for POLLOUT */
			break;
		}
		vc.txp.active = 0;
		rv = vq_used(vm, q, vc.txp.head, 0);
		if (rv < 0) {
			vq_wedge(vm, "tx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		pulse_irq(vm);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten — the port dance included — and a tx
 * chain the peer had not taken goes with the ring it sat in.  Pending
 * host bytes are not the driver's to lose: they wait for the driver
 * to come back and open the port again.  Mutex held.
 */
static void
vcon_reset(void)
{
	memset(vc.q, 0, sizeof(vc.q));
	memset(&vc.txp, 0, sizeof(vc.txp));
	memset(vc.drv_feat, 0, sizeof(vc.drv_feat));
	vc.status = 0;
	vc.isr = 0;
	vc.dev_feat_sel = 0;
	vc.drv_feat_sel = 0;
	vc.queue_sel = 0;
	vc.guest_open = 0;
	vc.ctl_npend = 0;
	io_wake();
}

/* Queue a control answer; a full table means a flooding guest: drop. */
static void
ctl_queue(uint32_t id, uint16_t event, uint16_t value)
{
	struct vcon_ctl	*c;

	if (vc.ctl_npend >= VCON_CTL_PENDING)
		return;
	c = &vc.ctl_pend[vc.ctl_npend++];
	c->id = id;
	c->event = event;
	c->value = value;
}

/*
 * Put one control answer into a device-writable chain.  -1 when the
 * chain lies or cannot even hold the eight bytes.
 */
static int
ctl_put(struct vm *vm, const struct vq *q, uint16_t head,
    const struct vcon_ctl *c, uint32_t *done)
{
	struct vring_desc	 d;
	uint8_t			*p;
	uint32_t		 len, n, off;
	uint16_t		 i;

	off = 0;
	for (i = head, n = 0;; i = d.next, n++) {
		if (n >= q->num || vq_desc(vm, q, i, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) == 0)
			return (-1);
		len = (uint32_t)sizeof(*c) - off;
		if (d.len < len)
			len = d.len;
		if (len > 0) {
			p = gpa_ptr(vm, d.addr, len);
			if (p == NULL)
				return (-1);
			memcpy(p, (const uint8_t *)c + off, len);
			off += len;
		}
		if (off == sizeof(*c)) {
			*done = off;
			return (0);
		}
		if ((d.flags & DESC_F_NEXT) == 0)
			return (-1);
	}
}

/*
 * Read one control message out of a device-readable chain.  -1 when
 * the chain lies or holds less than a message.
 */
static int
ctl_get(struct vm *vm, const struct vq *q, uint16_t head,
    struct vcon_ctl *c)
{
	struct vring_desc	 d;
	uint8_t			*p;
	uint32_t		 len, n, off;
	uint16_t		 i;

	off = 0;
	for (i = head, n = 0;; i = d.next, n++) {
		if (n >= q->num || vq_desc(vm, q, i, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) != 0)
			return (-1);
		len = (uint32_t)sizeof(*c) - off;
		if (d.len < len)
			len = d.len;
		if (len > 0) {
			p = gpa_ptr(vm, d.addr, len);
			if (p == NULL)
				return (-1);
			memcpy((uint8_t *)c + off, p, len);
			off += len;
		}
		if (off == sizeof(*c))
			return (0);
		if ((d.flags & DESC_F_NEXT) == 0)
			return (-1);
	}
}

/*
 * Deliver pending control answers into the guest's control rx ring.
 * Mutex held.
 */
static void
ctl_flush(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_CRXQ];
	uint32_t	 done, k;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vc.ctl_npend > 0 && vq_live(q); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			vq_wedge(vm, "control rx ring");
		if (rv <= 0)
			break;
		if (ctl_put(vm, q, head, &vc.ctl_pend[0], &done) != 0) {
			vq_wedge(vm, "control rx chain");
			break;
		}
		vc.ctl_npend--;
		memmove(vc.ctl_pend, vc.ctl_pend + 1,
		    vc.ctl_npend * sizeof(vc.ctl_pend[0]));
		rv = vq_used(vm, q, head, done);
		if (rv < 0) {
			vq_wedge(vm, "control used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		pulse_irq(vm);
}

/*
 * A control message from the guest.  DEVICE_READY starts the dance,
 * PORT_READY asks for the host's side, PORT_OPEN is the agent opening
 * or closing the port: the gate on everything the peer sends.
 */
static void
ctl_input(struct vm *vm, const struct vcon_ctl *c)
{
	switch (c->event) {
	case VCON_CTL_DEVICE_READY:
		if (c->value == 1)
			ctl_queue(0, VCON_CTL_PORT_ADD, 1);
		break;
	case VCON_CTL_PORT_READY:
		if (c->id < VCON_NPORTS && c->value == 1)
			ctl_queue(c->id, VCON_CTL_PORT_OPEN, 1);
		break;
	case VCON_CTL_PORT_OPEN:
		if (c->id < VCON_NPORTS) {
			vc.guest_open = c->value != 0;
			/*
			 * Bytes parked in pending waited for exactly
			 * this gate; deliver them now, on this thread,
			 * under this mutex.  Leaving them for the io
			 * thread would wait on a queue-0 kick the
			 * driver has no reason to send — its buffers
			 * are already posted.
			 */
			if (vc.guest_open)
				rx_flush(vm);
			io_wake();	/* the gate moved either way */
		}
		break;
	default:
		break;
	}
}

/*
 * The guest's control queue, one ring's worth per pass.  A control
 * chain that lies is hostile like any other.  Mutex held.
 */
static void
ctl_drain(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_CTXQ];
	struct vcon_ctl	 c;
	uint32_t	 k;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			vq_wedge(vm, "control avail ring");
		if (rv <= 0)
			break;
		if (ctl_get(vm, q, head, &c) != 0) {
			vq_wedge(vm, "control message");
			break;
		}
		ctl_input(vm, &c);
		rv = vq_used(vm, q, head, 0);
		if (rv < 0) {
			vq_wedge(vm, "control used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		pulse_irq(vm);
	ctl_flush(vm);
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what we offered, VERSION_1 and nothing else; and
 * NEEDS_RESET, once we set it, outlives every write but zero.
 */
static void
status_write(uint32_t v)
{
	if (v == 0) {
		vcon_reset();
		return;
	}
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vc.drv_feat[0] != VCON_F_MULTIPORT ||
	    vc.drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	vc.status = v | (vc.status & VIRTIO_S_NEEDS_RESET);
}

static void
set_half(uint64_t *a, int hi, uint32_t v)
{
	if (hi)
		*a = (*a & 0xffffffffULL) | ((uint64_t)v << 32);
	else
		*a = (*a & ~0xffffffffULL) | v;
}

/*
 * Queue geometry lands in our shadow, never in guest memory, and is
 * checked once when the driver flips QueueReady; a queue that fails
 * the check stays dead and the guest is halted as hostile.  Geometry
 * writes to a live queue are ignored, so what was checked is what
 * gets used.  Any READY write drops a parked tx chain: the ring it sat
 * in is being torn down.
 */
static void
queue_write(struct vm *vm, struct vq *q, uint64_t off, uint32_t v)
{
	if (off == R_QUEUE_READY) {
		memset(&vc.txp, 0, sizeof(vc.txp));
		q->ready = 0;
		if ((v & 1) != 0) {
			if (vq_valid(vm, q))
				q->ready = 1;
			else
				vq_wedge(vm, "queue layout");
		}
		return;
	}
	if (q->ready)
		return;
	switch (off) {
	case R_QUEUE_NUM:
		q->num = v;
		break;
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
		set_half(&q->desc, off == R_QUEUE_DESC_HI, v);
		break;
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
		set_half(&q->avail, off == R_QUEUE_DRV_HI, v);
		break;
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		set_half(&q->used, off == R_QUEUE_DEV_HI, v);
		break;
	default:
		break;
	}
}

/*
 * Register reads.  Everything not listed — the legacy v1 registers,
 * shared memory, the config space at 0x100 (no size, no ports, no
 * emergency write) — reads as zero.
 */
static uint32_t
mmio_read(uint64_t off)
{
	const struct vq	*q = vc.queue_sel < VCON_NQUEUES ?
	    &vc.q[vc.queue_sel] : NULL;

	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_CONSOLE);
	case R_VENDOR_ID:
		return (VCON_VENDOR);
	case R_DEV_FEAT:
		if (vc.dev_feat_sel == 0)
			return (VCON_F_MULTIPORT);
		return (vc.dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VCON_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vc.isr);
	case R_STATUS:
		return (vc.status);
	case R_CONFIG + VCON_CFG_MAX_PORTS:
		return (VCON_NPORTS);
	case R_CONFIG_GEN:
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vc.queue_sel < VCON_NQUEUES ?
	    &vc.q[vc.queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vc.dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vc.drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vc.drv_feat_sel < VF_WORDS)
			vc.drv_feat[vc.drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vc.queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v == VCON_RXQ)
			rx_flush(vm);
		else if (v == VCON_TXQ)
			tx_drain(vm);
		else if (v == VCON_CRXQ)
			ctl_flush(vm);
		else if (v == VCON_CTXQ)
			ctl_drain(vm);
		break;
	case R_INT_ACK:
		vc.isr &= ~v;
		break;
	case R_STATUS:
		status_write(v);
		io_wake();	/* the rx queue may have come alive */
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
 * An MMIO exit.  1 = inside our window and handled, 0 = not ours.
 * virtio-mmio registers are 32-bit; any other width reads as zero and
 * writes to nowhere.  The offset is bounded before it selects
 * anything, so the guest cannot reach past the window.
 */
int
vcon_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	uint32_t	v;

	if (!vc.enabled || addr < VCON_MMIO_BASE ||
	    addr - VCON_MMIO_BASE >= VCON_MMIO_SIZE)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);

	pthread_mutex_lock(&vc.mtx);
	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, addr - VCON_MMIO_BASE, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(addr - VCON_MMIO_BASE);
			memcpy(data, &v, sizeof(v));
		}
	}
	pthread_mutex_unlock(&vc.mtx);
	return (1);
}

/* Drain the wake pipe; its only content is "look again". */
static void
io_drain_wake(void)
{
	uint8_t	b[64];

	while (read(vc.wake[0], b, sizeof(b)) > 0)
		continue;
}

/*
 * The peer is gone.  It was the session's owner, so the guest is
 * halted; a parked tx chain is released into the void first so the
 * driver does not spin on a corpse.  Mutex held.
 */
static void
io_peer_gone(struct vm *vm)
{
	close_fd(&vc.client_fd);
	tx_drain(vm);
	vm_halt(vm, VMM_HALT_PEER);
}

/*
 * One event on the peer: bytes to read, room to send, or a hang-up.
 * Reads happen only while the pending buffer is empty and the rx queue
 * is live, so a guest that is not up yet, or stops posting rx buffers,
 * stalls the socket: never our memory, never a lost byte.  Returns 1
 * when the peer is gone.
 */
static int
io_client(struct vm *vm, const struct pollfd *pfd)
{
	uint8_t	buf[VCON_RXBUF];
	ssize_t	n;
	int	gone = 0, got = 0;

	if (pfd->events & POLLIN) {
		n = read(pfd->fd, buf, sizeof(buf));
		if (n > 0)
			got = 1;
		else if (n == 0 || (errno != EAGAIN && errno != EINTR))
			gone = 1;
	} else if (pfd->revents & (POLLHUP | POLLERR))
		gone = 1;

	pthread_mutex_lock(&vc.mtx);
	if (got) {
		memcpy(vc.rx_buf, buf, (size_t)n);
		vc.rx_off = 0;
		vc.rx_len = (uint32_t)n;
		rx_flush(vm);
	}
	if (!gone && (pfd->revents & POLLOUT))
		tx_drain(vm);
	if (gone)
		io_peer_gone(vm);
	pthread_mutex_unlock(&vc.mtx);
	return (gone);
}

/*
 * The io thread: the one peer, whatever it sends, until it leaves.
 * The socket is this thread's alone: it closes the peer fd; the vcpu
 * thread only ever sends on it, under the mutex.  What it waits for is
 * recomputed from device state on every wake.
 */
static void *
io_thread(void *arg)
{
	struct vm	*vm = arg;
	struct pollfd	 pfd[2];

	pfd[0].fd = vc.wake[0];
	pfd[0].events = POLLIN;
	for (;;) {
		pthread_mutex_lock(&vc.mtx);
		if (vc.stop || vc.client_fd == -1) {
			pthread_mutex_unlock(&vc.mtx);
			break;
		}
		pfd[1].fd = vc.client_fd;
		pfd[1].events = 0;
		if (vc.rx_len == 0 && vc.guest_open &&
		    vq_live(&vc.q[VCON_RXQ]))
			pfd[1].events |= POLLIN;
		if (vc.txp.active)
			pfd[1].events |= POLLOUT;
		pthread_mutex_unlock(&vc.mtx);

		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, -1) <= 0)
			continue;
		if (pfd[0].revents & POLLIN)
			io_drain_wake();
		if (pfd[1].revents != 0 && io_client(vm, &pfd[1]))
			break;
	}
	return (NULL);
}

/*
 * Bring the wire up on the bus fd the launcher handed us: it must be a
 * socket — a pipe has no hang-up we can trust and no way to send — and
 * it becomes ours, non-blocking, closed on exec.  Then the device at
 * reset and the io thread.  Runs before the vcpu does, so the enabled
 * flag needs no lock.  The stop and kick signals belong to the vcpu
 * thread; they are blocked around the create so the io thread can
 * never swallow the one that has to interrupt KVM_RUN.
 */
/*
 * The bus must be a socket: the launcher's end of a socketpair.  Any
 * other descriptor is a launcher bug, and the message names the fd so
 * the bug is findable.  Called before the first byte is sent on it,
 * which is now the pixel-window prologue rather than the wire.
 */
int
vcon_check_fd(int fd)
{
	struct stat	st;

	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode)) {
		warnx("bus fd %d is not a socket", fd);
		return (-1);
	}
	return (0);
}

int
vcon_start(struct vm *vm, int fd)
{
	sigset_t	set, old;
	int		rv, flags;

	if (vcon_check_fd(fd) != 0)
		return (-1);
	flags = fcntl(fd, F_GETFL);
	if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
	    fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		warn("bus fd %d", fd);
		return (-1);
	}
	vc.stop = 0;
	vcon_reset();
	/*
	 * vcon_reset() preserves pending bytes across a driver reset
	 * by design; a fresh wire must not inherit a dead session's.
	 */
	vc.rx_off = 0;
	vc.rx_len = 0;
	if (pipe2(vc.wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		warn("pipe");
		vc.wake[0] = vc.wake[1] = -1;
		return (-1);
	}
	vc.client_fd = fd;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	rv = pthread_create(&vc.thread, NULL, io_thread, vm);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rv != 0) {
		warnx("pthread_create: %s", strerror(rv));
		vc.client_fd = -1;
		close_fd(&vc.wake[0]);
		close_fd(&vc.wake[1]);
		return (-1);
	}
	vc.enabled = 1;
	return (0);
}

/*
 * Tear the wire down once the guest is gone: stop the io thread and
 * drop the peer.
 */
void
vcon_stop(void)
{
	if (!vc.enabled)
		return;
	pthread_mutex_lock(&vc.mtx);
	vc.stop = 1;
	pthread_mutex_unlock(&vc.mtx);
	io_wake();
	(void)pthread_join(vc.thread, NULL);
	close_fd(&vc.client_fd);
	close_fd(&vc.wake[0]);
	close_fd(&vc.wake[1]);
	vc.enabled = 0;
}
