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
 * virtio_console — virtio-mmio (v2) console: the bus wire without qemu,
 * and the guest kernel's console.
 *
 * Two ports, MULTIPORT.  Port 0 is the bus, there only when the
 * launcher gave us one: the guest agent owns /dev/vport0p0 and its
 * open(2) tells us when the guest is listening; the driver discards
 * data that arrives before a port is connected, so nothing may be
 * delivered until the guest says PORT_OPEN.  Port 1 is marked the
 * console port, so the guest kernel makes it hvc0 (console=hvc0,
 * main.c): its log, and what PID 1 writes to /dev/console.  Its bytes
 * go to serial_write(), the UART's path, under the same prefix, line
 * framing and budget (serial.c); nothing flows the other way.  The bus
 * is added first, so its node is made first and has the lower port
 * number: the agent takes the lowest, never the console port.  The
 * tree's kernels make port 1 the console before /init runs, their
 * probe waiting for our CONSOLE_PORT (kernel/patches/0006); a kernel
 * whose driver is a module makes it later, and until then it opens
 * as a plain port.  Queues 0 and 1 are port 0's data rx (host to
 * guest) and tx, 2 and 3 the control ring the PORT_* dance rides on,
 * 4 and 5 port 1's rx and tx.
 * The bus's host side is one socket the launcher handed us — its end
 * of a socketpair — so there is one peer by construction, no path
 * anyone else could reach, and nothing to listen on.  The peer is the
 * session's owner; its hang-up ends the guest.
 *
 * Why hvc0 and not the UART: Linux's 8250 console reads the line status
 * and writes the byte, two port exits a byte; hvc hands the driver 16
 * bytes a call (N_OUTBUF), one notify exit each.  Lines printed before
 * the driver probes wait in the kernel's log buffer, and hvc registers
 * its console with CON_PRINTBUFFER, so they are printed from the start
 * once port 1 is up (kernel/patches/0003: the driver lost them without
 * it); a panic before then prints nothing.  A panic prints on hvc0
 * even when another vcpu was stopped inside the driver's send
 * (kernel/patches/0004), and panic=-1 ends the VM.
 *
 * Threading: the vcpu thread owns the register block and drives tx
 * from the QueueNotify exit, because the console driver spins on the
 * used ring until its chain comes back.  An io thread, with a bus,
 * owns the socket and the rx queue.  One mutex guards the device
 * state, and nothing blocks under it: the peer socket is non-blocking,
 * a tx chain the peer cannot take yet parks in the ring and the io
 * thread finishes it on POLLOUT, and a wake pipe tells the io thread
 * when the vcpu thread changed what it should wait for.  Port 1's
 * chains never park: under the mutex their bytes are copied, a page a
 * notify at most, and the chains returned; the bytes are written to
 * our stdout, which can block, after it is released (cons_notify).
 * KVM_IRQ_LINE is safe from either thread.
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
 * with it.  The ring machinery those checks live in is virtqueue.c,
 * one copy for every device.
 */

#define _GNU_SOURCE	/* pipe2(2) */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/vgpu_trunk.h"
#include "vmm/fuse_srv.h"			/* VFS_MSG_MAX */
#include "lib/libsession/net_switch.h"	/* net_switch_ctl_ok */

#include <sys/socket.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/fuse.h>

/* Device parameters; the register map is virtio_mmio.h. */
#define VCON_VENDOR	0x006d7773	/* "swm" */
#define VCON_RXBUF	4096		/* one driver rx buffer */
#define VCON_NQUEUES	8
#define VCON_RXQ	0		/* port 0 data, host to guest */
#define VCON_TXQ	1		/* port 0 data, guest to host */
#define VCON_CRXQ	2		/* control, host to guest */
#define VCON_CTXQ	3		/* control, guest to host */
#define VCON_CONS_RXQ	4		/* port 1 data, host to guest: unused */
#define VCON_CONS_TXQ	5		/* port 1 data, guest to host */
#define VCON_TRK_RXQ	6		/* port 2 data, host to guest */
#define VCON_TRK_TXQ	7		/* port 2 data, guest to host */
#define VCON_BUS	0		/* port 0: the bus */
#define VCON_CONS	1		/* port 1: the console, hvc0 */
#define VCON_TRUNK	2		/* port 2: the gfx VM's trunk, -W */
#define VCON_QZ		2		/* or a session VM's quiesce, -Q */
#define VCON_NPORTS	3
#define VCON_NQUEUES_PLAIN	6	/* every guest's but the gfx VM's */
#define VCON_NPORTS_PLAIN	2
/* The trunk's rx chains held at once, and their segments. */
#define VCON_TRK_HELD	VCON_QUEUE_MAX
#define VCON_TRK_SEGS	(4 * VCON_QUEUE_MAX)
#define VCON_TRK_PASS	256		/* records a pass, at most */
#define VCON_CTL_PENDING	8	/* control answers not yet taken */

/*
 * Host bytes the guest has not yet given us buffers for, on one port: buf
 * holds cap, read in only while len is 0.
 */
struct vrx {
	uint8_t		*buf;
	uint32_t	cap;
	uint32_t	off;
	uint32_t	len;
};

/*
 * A disk VM's bus (-x) is /dev/fuse: a read is one request, whole, and
 * a reply must be written whole.  The guest's bytes are kept here until
 * its reply is.
 */
static uint8_t	bus_rx[VCON_RXBUF], qz_rx[VCON_RXBUF];
static uint8_t	fz_req[VFS_MSG_MAX], fz_rep[VFS_MSG_MAX];

/* A tx chain not all sent yet, one for each port: where we are in it. */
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
	int			bus;		/* a bus was given: port 0 is */
	int			fuse;		/* -x: the bus is /dev/fuse */
	uint32_t		fz_len;		/* of the reply in fz_rep */
	int			fz_bad;		/* a reply's length lied */
	int			client_fd;	/* the bus; -1 once the peer left */
	int			wake[2];	/* vcpu -> io thread: look again */
	int			stop;

	struct vmmio		t;		/* the transport */
	struct vq		q[VCON_NQUEUES];
	struct txpend		txp[VCON_NPORTS];

	/*
	 * The console port's bytes of one notify, taken under mtx and
	 * written to our stdout after it is released; cons_mtx, taken
	 * before mtx, holds the buffer from one to the other.
	 */
	pthread_mutex_t		cons_mtx;
	uint32_t		cons_len;
	uint8_t			cons_buf[VCON_CONS_MAX];

	/* The port dance: the gate, and answers awaiting ring room. */
	int			guest_open;
	uint32_t		ctl_npend;
	struct vcon_ctl		ctl_pend[VCON_CTL_PENDING];

	/* Host bytes the guest has not yet given us buffers for. */
	struct vrx		rx;

	/*
	 * A session VM's quiesce, port 2 (-Q): the monitor's socket and the
	 * guest PID 1's PORT_OPEN, its bytes relayed as the bus's are.
	 */
	int			qz;
	int			qz_fd;		/* -1 once the monitor left */
	int			qz_open;
	struct vrx		qz_rx;

	/*
	 * The gfx VM's trunk, port 2 (-W; vmm/vgfx_trunk.c): the monitor's
	 * control socket, the agent's PORT_OPEN, and the rx chains taken
	 * and not yet filled, a record written across them whole.
	 */
	int			trunk;
	int			trk_ctl;	/* -1 once the monitor left */
	int			trk_open;
	int			trk_halted;	/* its end said, the VM halted */
	/* -Y's: the slots' frame channels and devices (vcon_frames). */
	int			trk_ffd[GFXVM_SLOTS];
	const struct vgt_ops	*trk_ops;
	uint32_t		trk_nheld;
	uint32_t		trk_nseg;
	uint64_t		trk_room;	/* free past trk_off */
	uint32_t		trk_off;	/* written of the first held */
	struct {
		uint16_t	head;
		uint32_t	nseg;
		uint64_t	room;
	}			trk_held[VCON_TRK_HELD];
	struct vq_seg		trk_seg[VCON_TRK_SEGS];
} vc = {
	.mtx = PTHREAD_MUTEX_INITIALIZER,
	.cons_mtx = PTHREAD_MUTEX_INITIALIZER,
	.client_fd = -1,
	.rx = { .buf = bus_rx, .cap = sizeof(bus_rx) },
	.qz_rx = { .buf = qz_rx, .cap = sizeof(qz_rx) },
	.trk_ctl = -1,
	.qz_fd = -1,
	.wake = { -1, -1 },
};

/*
 * The trunk's state, vc.mtx's like the rest, apart: vc has an
 * initializer, which would put the ports' tables and queues into the
 * binary.  Zeroed here; vcon_start sets it up (vgt_init).
 */
static struct vgt_trunk	trk;

/* Tell the io thread to recompute what it waits for. */
static void
io_wake(void)
{
	uint8_t	b = 0;

	if (vc.wake[1] != -1)
		(void)write(vc.wake[1], &b, sizeof(b));
}

/* The ring lied; vq_wedge() says what that means.  Ours is the console. */
static void
wedge(struct vm *vm, const char *what)
{
	vq_wedge(vm, &vc.t.status, "virtio-console", what);
}

/*
 * Fill one rx chain from the pending buffer; *done is the byte count
 * placed.  -1 when a descriptor lies: every one must be device-
 * writable and inside guest RAM.  Zero-length ones are skipped.
 */
static int
rx_chain(struct vm *vm, const struct vq *q, uint16_t head,
    const struct vrx *r, uint32_t *done)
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
		len = r->len - *done;
		if (d.len < len)
			len = d.len;
		if (len > 0) {
			p = vm_gpa(vm, d.addr, len);
			if (p == NULL)
				return (-1);
			memcpy(p, r->buf + r->off + *done, len);
			*done += len;
		}
		if (*done == r->len || (d.flags & DESC_F_NEXT) == 0)
			return (0);
	}
}

/*
 * Host to guest on port 0, the bus (qz 0), or port 2, the quiesce (qz
 * 1).  Serve rx chains from the port's pending buffer until one side
 * runs dry, at most one ring's worth per pass: a guest that feeds
 * chains as fast as we eat them does not keep this thread.  Gated on
 * the guest's PORT_OPEN of the port: the driver discards what lands
 * before that.  Mutex held; runs on whichever thread made it possible,
 * bytes arrived, buffers posted, or the gate opened.
 */
static void
rx_flush(struct vm *vm, int qz)
{
	struct vq	*q = &vc.q[qz ? VCON_TRK_RXQ : VCON_RXQ];
	struct vrx	*r = qz ? &vc.qz_rx : &vc.rx;
	uint32_t	 done, k;
	uint16_t	 head;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && r->len > 0 && (qz ? vc.qz_open :
	    vc.guest_open) && vq_live(q, vc.t.status); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "rx avail ring");
		if (rv <= 0)
			break;
		if (rx_chain(vm, q, head, r, &done) != 0) {
			wedge(vm, "rx descriptor");
			break;
		}
		r->off += done;
		r->len -= done;
		if (r->len == 0) {
			r->off = 0;
			io_wake();	/* the io thread may read again */
		}
		rv = vq_used(vm, q, head, done);
		if (rv < 0) {
			wedge(vm, "rx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		vmmio_fire(vm, &vc.t, INT_VRING);
}

/* The tx queue of each port. */
static const uint32_t	tx_queue[VCON_NPORTS] = {
	VCON_TXQ, VCON_CONS_TXQ, VCON_TRK_TXQ
};

/* Each strike since the count was strikes, said: no gfx VM may. */
static void
trk_said(int strikes)
{
	while (strikes < trk.strikes)
		warnx("virtio-console: trunk: bad content, strike %d of %d",
		    ++strikes, GFXVM_STRIKES);
}

/*
 * A disk VM's guest's bytes on the bus, kept until they make a reply
 * whole, which is then written to /dev/fuse as one (vfs_msg_whole).  A
 * length that lies is a hostile guest: from then on its bytes go
 * nowhere and the drain halts it.  A notice (unique 0) the guest's
 * server never sends is dropped, as is a write the kernel refuses (a
 * request it gave up on); a connection gone is seen by the read.
 */
static size_t
fz_put(const uint8_t *p, size_t n)
{
	struct fuse_out_header	h;
	uint32_t		len;
	size_t			k;
	int			rv;

	if (vc.fz_bad)
		return (n);
	k = sizeof(fz_rep) - vc.fz_len;
	if (k > n)
		k = n;
	memcpy(fz_rep + vc.fz_len, p, k);
	vc.fz_len += (uint32_t)k;
	while ((rv = vfs_msg_whole(fz_rep, vc.fz_len, sizeof(h),
	    sizeof(fz_rep), &len)) == 1) {
		memcpy(&h, fz_rep, sizeof(h));
		if (h.unique != 0 && vc.client_fd != -1)
			(void)write(vc.client_fd, fz_rep, len);
		vc.fz_len -= len;
		memmove(fz_rep, fz_rep + len, vc.fz_len);
	}
	if (rv < 0)
		vc.fz_bad = 1;
	return (rv < 0 ? n : k);
}

/*
 * Push guest bytes out of a port without blocking.  Returns the count
 * taken; 0 means the peer is full and the chain parks until POLLOUT.
 * The console takes everything: into its buffer while there is room,
 * past that dropped (VCON_CONS_MAX).  The trunk takes everything too:
 * each record whole is checked and sent to its port, which never waits
 * (vgt_down); a record that ends the trunk marks it over, and the
 * notify halts the guest.  No peer, or a peer that died,
 * takes everything: bytes to nowhere vanish, as on any unplugged
 * serial line, and the io thread reaps the corpse on POLLHUP.
 * MSG_NOSIGNAL keeps it from SIGPIPE-ing the VMM.
 */
static size_t
tx_send(uint32_t port, const uint8_t *p, size_t n)
{
	ssize_t		nw;
	uint64_t	fseq;
	int		strikes;
	int		owed, i, fd;
	size_t	k;

	if (port == VCON_CONS) {
		k = sizeof(vc.cons_buf) - vc.cons_len;
		if (k > n)
			k = n;
		memcpy(vc.cons_buf + vc.cons_len, p, k);
		vc.cons_len += (uint32_t)k;
		return (n);
	}
	if (port == VCON_TRUNK && vc.trunk) {
		strikes = trk.strikes;
		fseq = trk.fseq;
		(void)vgt_down(&trk, p, n, vmm_now_ns());
		trk_said(strikes);
		/*
		 * A MAPX sent, or one owed till vmm-gfx has its G: its
		 * deadline, and the look again, are the io thread's.
		 */
		owed = 0;
		for (i = 0; i < GFXVM_SLOTS; i++)
			if (trk.fr[i].out && !trk.fr[i].sent)
				owed = 1;
		if (trk.fseq != fseq || owed)
			io_wake();
		return (n);
	}
	if (port == VCON_BUS && vc.fuse)
		return (fz_put(p, n));
	fd = port == VCON_QZ ? vc.qz_fd : vc.client_fd;
	if (fd == -1)
		return (n);
	nw = send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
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
		    (d.len > 0 && vm_gpa(vm, d.addr, d.len) == NULL))
			return (-1);
		if ((d.flags & DESC_F_NEXT) == 0)
			return (0);
	}
}

/*
 * Continue a port's parked tx chain.  1 when all of it has left, 0
 * when the peer is full (the state stays parked), -1 when a descriptor
 * lies.  The descriptor is re-read on every resume and re-checked
 * before use, so a guest that rewrites it mid-chain changes only its
 * own bytes.
 */
static int
tx_chain(struct vm *vm, const struct vq *q, uint32_t port)
{
	struct txpend		*t = &vc.txp[port];
	struct vring_desc	 d;
	uint8_t			*p;
	size_t			 sent;

	for (;;) {
		if (t->n >= q->num || vq_desc(vm, q, t->idx, &d) != 0 ||
		    (d.flags & DESC_F_WRITE) != 0)
			return (-1);
		if (d.len > 0) {
			p = vm_gpa(vm, d.addr, d.len);
			if (p == NULL)
				return (-1);
			while (t->off < d.len) {
				sent = tx_send(port, p + t->off,
				    d.len - t->off);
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
 * Guest to host, on one port.  Serve its tx chains, at most one ring's
 * worth per pass.  The driver spins until its chain comes back, so the
 * vcpu thread runs this inside the notify exit; a bus chain the peer
 * cannot take yet stays parked, and the io thread finishes it.  Mutex
 * held.
 */
static void
tx_drain(struct vm *vm, uint32_t port)
{
	struct vq	*q = &vc.q[tx_queue[port]];
	struct txpend	*t = &vc.txp[port];
	uint32_t	 k;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, vc.t.status); k++) {
		if (!t->active) {
			rv = vq_peek(vm, q, &t->head);
			if (rv < 0)
				wedge(vm, "tx avail ring");
			if (rv <= 0)
				break;
			if (tx_check(vm, q, t->head) != 0) {
				wedge(vm, "tx descriptor");
				break;
			}
			t->idx = t->head;
			t->off = 0;
			t->n = 0;
			t->active = 1;
		}
		rv = tx_chain(vm, q, port);
		if (rv < 0) {
			wedge(vm, "tx descriptor");
			break;
		}
		if (rv == 0) {
			io_wake();	/* the io thread waits for POLLOUT */
			break;
		}
		t->active = 0;
		rv = vq_used(vm, q, t->head, 0);
		if (rv < 0) {
			wedge(vm, "tx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		vmmio_fire(vm, &vc.t, INT_VRING);
	if (port == VCON_BUS && vc.fz_bad)
		vm_halt(vm, VMM_HALT_HOSTILE);
}

/*
 * Device reset: status 0 from the driver, or power-on.  What the driver
 * negotiated the transport forgets -- the port dance with it -- and a tx
 * chain the peer had not taken goes with the ring it sat in.  Pending
 * host bytes are not the driver's to lose: they wait for the driver
 * to come back and open the port again.  Mutex held.
 */
static void
reset(void *dev)
{
	(void)dev;
	memset(vc.txp, 0, sizeof(vc.txp));
	vc.guest_open = 0;
	vc.qz_open = 0;
	vc.ctl_npend = 0;
	vc.trk_open = 0;
	vc.trk_nheld = 0;
	vc.trk_nseg = 0;
	vc.trk_room = 0;
	vc.trk_off = 0;
	(void)vgt_down_reset(&trk);	/* a record cut: the trunk is over */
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
			p = vm_gpa(vm, d.addr, len);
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
			p = vm_gpa(vm, d.addr, len);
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

	for (k = 0; k < q->num && vc.ctl_npend > 0 &&
	    vq_live(q, vc.t.status); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "control rx ring");
		if (rv <= 0)
			break;
		if (ctl_put(vm, q, head, &vc.ctl_pend[0], &done) != 0) {
			wedge(vm, "control rx chain");
			break;
		}
		vc.ctl_npend--;
		memmove(vc.ctl_pend, vc.ctl_pend + 1,
		    vc.ctl_npend * sizeof(vc.ctl_pend[0]));
		rv = vq_used(vm, q, head, done);
		if (rv < 0) {
			wedge(vm, "control used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		vmmio_fire(vm, &vc.t, INT_VRING);
}

/*
 * A control message from the guest.  DEVICE_READY starts the dance:
 * each port is added, the bus first when there is one.  The driver
 * takes the answers in order, so the bus's node is made before the
 * console port's, and the agent, which takes the lowest port, never
 * sees the console port without it.  PORT_READY asks for the host's
 * side: the bus is opened, the console port marked the console, which
 * makes it hvc0.  PORT_OPEN on the bus is the agent opening or closing
 * it: the gate on everything the peer sends.  On the console port it
 * is hvc saying it is up, and gates nothing.  The gfx VM's trunk, port
 * 2, is added last, opened as the bus is and never the console; its
 * PORT_OPEN gates the records to the gfx VM.
 */
static void
ctl_input(struct vm *vm, const struct vcon_ctl *c)
{
	switch (c->event) {
	case VCON_CTL_DEVICE_READY:
		if (c->value != 1)
			break;
		if (vc.bus)
			ctl_queue(VCON_BUS, VCON_CTL_PORT_ADD, 1);
		ctl_queue(VCON_CONS, VCON_CTL_PORT_ADD, 1);
		if (vc.trunk || vc.qz)
			ctl_queue(VCON_TRUNK, VCON_CTL_PORT_ADD, 1);
		break;
	case VCON_CTL_PORT_READY:
		if (c->value != 1)
			break;
		if ((c->id == VCON_BUS && vc.bus) ||
		    (c->id == VCON_TRUNK && vc.trunk) ||
		    (c->id == VCON_QZ && vc.qz && vc.qz_fd != -1))
			ctl_queue(c->id, VCON_CTL_PORT_OPEN, 1);
		else if (c->id == VCON_CONS)
			ctl_queue(c->id, VCON_CTL_CONSOLE_PORT, 1);
		break;
	case VCON_CTL_PORT_OPEN:
		/* The agent opened the trunk, or closed it: the gate. */
		if (c->id == VCON_TRUNK && vc.trunk) {
			vc.trk_open = c->value != 0;
			io_wake();
			break;
		}
		/* PID 1 opened the quiesce, or closed it: its gate. */
		if (c->id == VCON_QZ && vc.qz) {
			vc.qz_open = c->value != 0;
			if (vc.qz_open)
				rx_flush(vm, 1);
			io_wake();
			break;
		}
		if (c->id == VCON_BUS) {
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
				rx_flush(vm, 0);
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

	for (k = 0; k < q->num && vq_live(q, vc.t.status); k++) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, "control avail ring");
		if (rv <= 0)
			break;
		if (ctl_get(vm, q, head, &c) != 0) {
			wedge(vm, "control message");
			break;
		}
		ctl_input(vm, &c);
		rv = vq_used(vm, q, head, 0);
		if (rv < 0) {
			wedge(vm, "control used ring");
			break;
		}
		irq |= rv;
	}
	if (irq)
		vmmio_fire(vm, &vc.t, INT_VRING);
	ctl_flush(vm);
}

/*
 * The trunk's tx queue, the gfx VM's records: served as any port's, in
 * the notify exit, and never parked -- each record whole is checked and
 * sent to its port, or dropped (vgt_down).  A record that ends the trunk
 * (a header it cannot trust, the last strike, or one a reset cut, at
 * the status write) halts the gfx VM as a guest that lied: the monitor
 * starts a new one.  Mutex held.
 */
static void
trk_halt(struct vm *vm)
{
	if (trk.ended && !vc.trk_halted) {
		vc.trk_halted = 1;
		warnx("virtio-console: trunk: the gfx VM broke it, ended");
		vm_halt(vm, VMM_HALT_HOSTILE);
	}
}

static void
trk_notify(struct vm *vm)
{
	unsigned	closed = trk.closed;

	tx_drain(vm, VCON_TRUNK);
	trk_halt(vm);
	/*
	 * A port vgt_down closed is still in the io thread's poll, which
	 * holds its file: the client sees its hang-up only once that poll
	 * is done.  So it is woken then, and only then.
	 */
	if (trk.closed != closed)
		io_wake();
}

/*
 * Take rx chains of the trunk until those held have room for the
 * longest record past what is written in the first: a record is written
 * across them whole, so none is read from a port before there is room
 * for it.  Each chain all device-writable, inside guest RAM, its walk
 * within the ring; one that lies wedges the device.  1 when there is
 * room.  Mutex held.
 */
static int
trk_take(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_TRK_RXQ];
	uint32_t	 i, n, k;
	uint16_t	 head;
	uint64_t	 room;
	int		 rv;

	for (k = 0; vc.trk_room < VGT_REC_MAX && vc.trk_nheld < VCON_TRK_HELD &&
	    vc.trk_open && vq_live(q, vc.t.status) && k < q->num; k++) {
		rv = vq_take(vm, q, &head);
		if (rv < 0)
			wedge(vm, "trunk rx avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vc.trk_seg + vc.trk_nseg,
		    VCON_TRK_SEGS - vc.trk_nseg, &n) != 0) {
			wedge(vm, "trunk rx descriptor");
			break;
		}
		for (i = 0, room = 0; i < n; i++) {
			if (!vc.trk_seg[vc.trk_nseg + i].write)
				break;
			room += vc.trk_seg[vc.trk_nseg + i].len;
		}
		if (i < n) {
			wedge(vm, "trunk rx descriptor");
			break;
		}
		vc.trk_held[vc.trk_nheld].head = head;
		vc.trk_held[vc.trk_nheld].nseg = n;
		vc.trk_held[vc.trk_nheld].room = room;
		vc.trk_nheld++;
		vc.trk_nseg += n;
		vc.trk_room += room;
	}
	return (vc.trk_room >= VGT_REC_MAX && vq_live(q, vc.t.status) &&
	    vc.trk_open);
}

/*
 * Whether the driver should kick the trunk's rx queue when it posts a
 * chain: not while the chains held have room for a record, so a reader
 * that gives back a page at a time costs no exit a page; again once
 * they have none, and then the avail ring looked at once more, for a
 * chain posted before the driver saw the flag.  1 when there is room.
 * Mutex held.
 */
static int
trk_ready(struct vm *vm)
{
	struct vq	*q = &vc.q[VCON_TRK_RXQ];

	if (trk_take(vm)) {
		vq_notify(vm, q, 0);
		return (1);
	}
	if (!vq_live(q, vc.t.status))
		return (0);
	vq_notify(vm, q, 1);
	return (trk_take(vm));
}

/* The first held chain handed back with len bytes in it.  Mutex held. */
static int
trk_put(struct vm *vm, uint32_t len)
{
	int	rv;

	vc.trk_room -= vc.trk_held[0].room - vc.trk_off;
	rv = vq_put(vm, &vc.q[VCON_TRK_RXQ], vc.trk_held[0].head, len);
	vc.trk_nseg -= vc.trk_held[0].nseg;
	memmove(vc.trk_seg, vc.trk_seg + vc.trk_held[0].nseg,
	    vc.trk_nseg * sizeof(vc.trk_seg[0]));
	vc.trk_nheld--;
	memmove(vc.trk_held, vc.trk_held + 1,
	    vc.trk_nheld * sizeof(vc.trk_held[0]));
	vc.trk_off = 0;
	if (rv < 0) {
		wedge(vm, "trunk rx used ring");
		return (0);
	}
	return (rv);
}

/*
 * A record of len bytes written from trk_off on: each chain it filled
 * handed back whole; the one it ends in kept, written to its new offset,
 * for the next record.  The stream is the agent's to cut into records,
 * so records follow each other with no gap.  Mutex held; returns whether
 * to raise the interrupt.
 */
static int
trk_wrote(struct vm *vm, uint64_t len)
{
	uint64_t	left;
	int		irq = 0;

	while (vc.trk_nheld > 0 && len > 0) {
		left = vc.trk_held[0].room - vc.trk_off;
		if (len < left) {
			vc.trk_off += len;
			vc.trk_room -= len;
			break;
		}
		len -= left;
		irq |= trk_put(vm, (uint32_t)vc.trk_held[0].room);
	}
	return (irq);
}

/*
 * Host to guest on the trunk, on the io thread: records straight into
 * the held chains, one after another, the trunk messages owed first,
 * then the ports poll marked (pfd, the poll vgt_poll asked for; NULL
 * when none was), while there is room -- at most VCON_TRK_PASS records
 * a pass, the mutex let go between them -- then the chain written in
 * part handed back too, and one interrupt for them all.  Mutex held.
 */
static void
trk_fill(struct vm *vm, struct pollfd *pfd)
{
	struct pollfd	 none[GFXVM_SLOTS];
	struct iovec	 iov[VCON_TRK_SEGS];
	uint64_t	 skip;
	uint32_t	 i, cnt, k;
	ssize_t		 n;
	int		 irq = 0;

	if (pfd == NULL) {
		memset(none, 0, sizeof(none));
		pfd = none;
	}
	for (k = 0; k < VCON_TRK_PASS && trk_take(vm); k++) {
		for (i = 0, cnt = 0, skip = vc.trk_off; i < vc.trk_nseg; i++) {
			if (vc.trk_seg[i].len <= skip) {
				skip -= vc.trk_seg[i].len;
				continue;
			}
			iov[cnt].iov_base = vc.trk_seg[i].p + skip;
			iov[cnt].iov_len = vc.trk_seg[i].len - skip;
			skip = 0;
			cnt++;
		}
		n = vgt_up(&trk, pfd, iov, (int)cnt, vmm_now_ns());
		if (n <= 0)
			break;
		irq |= trk_wrote(vm, (uint64_t)n);
		pthread_mutex_unlock(&vc.mtx);
		pthread_mutex_lock(&vc.mtx);
	}
	if (vc.trk_nheld > 0 && vc.trk_off > 0)
		irq |= trk_put(vm, vc.trk_off);
	if (irq && vq_live(&vc.q[VCON_TRK_RXQ], vc.t.status))
		vmmio_fire(vm, &vc.t, INT_VRING);
}

/*
 * One record on -W from the monitor (vgt_ctl): a client added or
 * deleted.  A slot the trunk refuses is logged, as there is no reply.
 * The monitor gone halts the gfx VM as a peer's hang-up; a record the
 * two binaries disagree on, or any other failure, halts it as a broken
 * peer, as the net VM's trunk does (virtio_net.c, ctl_take).  Mutex
 * held.
 */
static void
trk_ctl_take(struct vm *vm)
{
	uint32_t	slot;

	if (vgt_ctl(&trk, vc.trk_ctl, vmm_now_ns(), &slot) == 0)
		return;
	switch (errno) {
	case EAGAIN:
	case EINTR:
		return;
	case EINVAL:
	case EEXIST:
	case ENOENT:
	case EOPNOTSUPP:
	case EOVERFLOW:
		warn("virtio-console: trunk: slot %u refused", slot);
		return;
	case ENOTCONN:
		warnx("virtio-console: trunk: the monitor is gone");
		close_fd(&vc.trk_ctl);
		vm_halt(vm, VMM_HALT_PEER);
		return;
	default:
		warn("virtio-console: trunk: control socket");
		close_fd(&vc.trk_ctl);
		vm_halt(vm, VMM_HALT_BROKEN);
		return;
	}
}

/*
 * Config space: the ports (no size, no emergency write); the rest the
 * transport's.
 */
static uint32_t
mmio_read(void *dev, uint64_t off)
{
	(void)dev;
	if (off == R_CONFIG + VCON_CFG_MAX_PORTS)
		return (vc.trunk || vc.qz ? VCON_NPORTS : VCON_NPORTS_PLAIN);
	return (vmmio_read(&vc.t, off));
}

static void
mmio_write(struct vm *vm, void *dev, uint64_t off, uint32_t v)
{
	const struct vq	*q = vmmio_queue(&vc.t);
	uint32_t	 port;

	(void)dev;
	/*
	 * A READY write to a port's tx queue drops its parked tx chain: the
	 * ring it sat in is being torn down.  Another queue's READY leaves
	 * it alone, or the chain would go out twice.  The trunk's held rx
	 * chains go with their ring the same way.
	 */
	if (off == R_QUEUE_READY) {
		for (port = 0; port < VCON_NPORTS; port++)
			if (q == &vc.q[tx_queue[port]])
				memset(&vc.txp[port], 0, sizeof(vc.txp[port]));
		if (q == &vc.q[VCON_TRK_RXQ]) {
			vc.trk_nheld = 0;
			vc.trk_nseg = 0;
			vc.trk_room = 0;
			vc.trk_off = 0;
		}
	}
	vmmio_write(vm, &vc.t, off, v);
	if (off == R_STATUS)
		trk_halt(vm);	/* a reset that cut the trunk's record */
	if (off == R_STATUS || off == R_QUEUE_READY)
		io_wake();	/* the rx queue may have come alive */
}

static void
notify(struct vm *vm, void *dev, uint32_t q)
{
	(void)dev;
	if (q == VCON_RXQ)
		rx_flush(vm, 0);
	else if (q == VCON_TRK_RXQ && vc.qz)
		rx_flush(vm, 1);
	else if (q == VCON_TRK_TXQ && vc.qz)
		tx_drain(vm, VCON_QZ);
	else if (q == VCON_TXQ)
		tx_drain(vm, VCON_BUS);
	else if (q == VCON_CRXQ)
		ctl_flush(vm);
	else if (q == VCON_CTXQ)
		ctl_drain(vm);
	else if (q == VCON_TRK_RXQ && vc.trunk)
		io_wake();	/* rx chains for the io thread */
	else if (q == VCON_TRK_TXQ && vc.trunk)
		trk_notify(vm);
}

static const struct vmmio_ops mmio_ops = {
	.read = mmio_read,
	.write = mmio_write,
	.notify = notify,
	.reset = reset,
};

/*
 * The console port's notify.  Its chains are served under the mutex,
 * their bytes copied, at most VCON_CONS_MAX; they go to our stdout
 * once the mutex is released.  A stdout that stalls stalls this vcpu,
 * as the UART's would, and never the bus or the stop.  cons_mtx,
 * taken first, keeps the buffer ours until it is written and the runs
 * in the order the guest gave them: its next chunk, on any vcpu, waits
 * for this one to be written.
 */
static void
cons_notify(struct vm *vm)
{
	pthread_mutex_lock(&vc.cons_mtx);
	pthread_mutex_lock(&vc.mtx);
	vc.cons_len = 0;
	tx_drain(vm, VCON_CONS);
	pthread_mutex_unlock(&vc.mtx);
	serial_write(vc.cons_buf, vc.cons_len);
	pthread_mutex_unlock(&vc.cons_mtx);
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

	/* The console port's notify writes to stdout: not under the mutex. */
	if (is_write && len == sizeof(v) &&
	    addr - VCON_MMIO_BASE == R_QUEUE_NOTIFY) {
		memcpy(&v, data, sizeof(v));
		if (v == VCON_CONS_TXQ) {
			cons_notify(vm);
			return (1);
		}
	}
	return (vmmio_access(vm, &vc.t, addr - VCON_MMIO_BASE, len, data,
	    is_write));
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
	tx_drain(vm, VCON_BUS);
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
	ssize_t	n;
	int	gone = 0, got = 0;

	/* Into the pending buffer, which is empty: nothing else reads it. */
	if (pfd->events & POLLIN) {
		n = read(pfd->fd, vc.rx.buf, vc.rx.cap);
		if (n > 0)
			got = 1;
		else if (n == 0 || (errno != EAGAIN && errno != EINTR))
			gone = 1;
	} else if (pfd->revents & (POLLHUP | POLLERR))
		gone = 1;

	pthread_mutex_lock(&vc.mtx);
	if (got) {
		vc.rx.off = 0;
		vc.rx.len = (uint32_t)n;
		rx_flush(vm, 0);
	}
	if (!gone && (pfd->revents & POLLOUT))
		tx_drain(vm, VCON_BUS);
	if (gone)
		io_peer_gone(vm);
	pthread_mutex_unlock(&vc.mtx);
	return (gone);
}

/*
 * One event on the quiesce socket: the monitor's bytes, room to send, or
 * its hang-up.  Read as the bus is, only while the port's buffer is
 * empty and its rx queue live.  Gone: the socket closed, a parked chain
 * released, and the port closed to the guest (PORT_OPEN 0), so PID 1
 * reads its end and thaws; the guest runs on.
 */
static void
io_qz(struct vm *vm, const struct pollfd *pfd)
{
	ssize_t	n = 0;
	int	gone = 0;

	pthread_mutex_lock(&vc.mtx);
	if (pfd->events & POLLIN) {
		/* read: one message; the filter has no recvfrom. */
		n = read(pfd->fd, vc.qz_rx.buf, vc.qz_rx.cap);
		if (n > 0) {
			vc.qz_rx.off = 0;
			vc.qz_rx.len = (uint32_t)n;
			rx_flush(vm, 1);
		} else if (n == 0 || (errno != EAGAIN && errno != EINTR))
			gone = 1;
	} else if (pfd->revents & (POLLHUP | POLLERR))
		gone = 1;
	if (!gone && (pfd->revents & POLLOUT))
		tx_drain(vm, VCON_QZ);
	if (gone) {
		close_fd(&vc.qz_fd);
		tx_drain(vm, VCON_QZ);
		ctl_queue(VCON_QZ, VCON_CTL_PORT_OPEN, 0);
		ctl_flush(vm);
	}
	pthread_mutex_unlock(&vc.mtx);
}

/*
 * The io thread: the one peer, whatever it sends, until it leaves; and
 * on the gfx VM, the trunk's control socket and its ports.  The sockets
 * are this thread's alone: it closes the peer fd and the control
 * socket, and vgt_up closes a port; the vcpu thread only ever sends on
 * them, under the mutex, and closes a port vgt_down refused.  What it
 * waits for is recomputed from device state on every wake: on the
 * trunk, the trunk messages owed go out first, and the ports are asked
 * for POLLIN while the held chains have room for a record and the port
 * has tokens (vgt_poll), for no longer than the first starved port's
 * wait.
 */
static void *
io_thread(void *arg)
{
	struct vm	*vm = arg;
	struct pollfd	 pfd[3 + GFXVM_SLOTS + VGT_FRAME_FDS];
	nfds_t		 i;
	int		 to, fto, ready, strikes;

	pfd[0].fd = vc.wake[0];
	pfd[0].events = POLLIN;
	for (;;) {
		pthread_mutex_lock(&vc.mtx);
		if (vc.stop || (vc.bus && vc.client_fd == -1) ||
		    (vc.trunk && vc.trk_ctl == -1)) {
			pthread_mutex_unlock(&vc.mtx);
			break;
		}
		pfd[1].fd = vc.client_fd;
		pfd[1].events = 0;
		if (vc.rx.len == 0 && vc.guest_open &&
		    vq_live(&vc.q[VCON_RXQ], vc.t.status))
			pfd[1].events |= POLLIN;
		if (vc.txp[VCON_BUS].active)
			pfd[1].events |= POLLOUT;
		/* Port 2's socket: the trunk's control, or the quiesce's. */
		pfd[2].fd = vc.trunk ? vc.trk_ctl : vc.qz_fd;
		pfd[2].events = vc.trunk ? POLLIN : 0;
		if (vc.qz && vc.qz_rx.len == 0 && vc.qz_open &&
		    vq_live(&vc.q[VCON_TRK_RXQ], vc.t.status))
			pfd[2].events |= POLLIN;
		if (vc.qz && vc.txp[VCON_QZ].active)
			pfd[2].events |= POLLOUT;
		to = -1;
		for (i = 3; i < 3 + GFXVM_SLOTS + VGT_FRAME_FDS; i++)
			pfd[i].fd = -1;
		if (vc.trunk) {
			if (vgt_pending(&trk))
				trk_fill(vm, NULL);
			ready = trk_ready(vm);
			to = vgt_poll(&trk, pfd + 3, ready, vmm_now_ns());
			/* The frame channels; the first request's deadline. */
			fto = vgt_frame_poll(&trk, pfd + 3 + GFXVM_SLOTS,
			    vmm_now_ns());
			if (fto != -1 && (to == -1 || fto < to))
				to = fto;
		}
		pthread_mutex_unlock(&vc.mtx);

		for (i = 0; i < 3 + GFXVM_SLOTS + VGT_FRAME_FDS; i++)
			pfd[i].revents = 0;
		if (poll(pfd, 3 + GFXVM_SLOTS + VGT_FRAME_FDS, to) < 0)
			continue;
		if (vc.trunk) {
			/* Each reply and EXPORT; each request's deadline. */
			pthread_mutex_lock(&vc.mtx);
			strikes = trk.strikes;
			vgt_frame(&trk, pfd + 3 + GFXVM_SLOTS, vmm_now_ns());
			/* A strike here that ended the trunk: halted now. */
			trk_halt(vm);
			/* An EXPORT owed to the agent goes now. */
			if (vgt_pending(&trk))
				trk_fill(vm, NULL);
			trk_said(strikes);
			pthread_mutex_unlock(&vc.mtx);
		}
		if (pfd[0].revents & POLLIN)
			io_drain_wake();
		if (pfd[1].revents != 0 && io_client(vm, &pfd[1]))
			break;
		if (pfd[2].revents != 0 && vc.qz)
			io_qz(vm, &pfd[2]);
		else if (pfd[2].revents != 0) {
			pthread_mutex_lock(&vc.mtx);
			trk_ctl_take(vm);
			pthread_mutex_unlock(&vc.mtx);
		}
		for (i = 3; i < 3 + GFXVM_SLOTS; i++)
			if (pfd[i].revents != 0)
				break;
		if (i < 3 + GFXVM_SLOTS) {
			pthread_mutex_lock(&vc.mtx);
			trk_fill(vm, pfd + 3);
			pthread_mutex_unlock(&vc.mtx);
		}
	}
	return (NULL);
}

/*
 * The bus must be a socket: the launcher's end of a socketpair; or,
 * fuse, a disk VM's /dev/fuse, a character device.  Any other
 * descriptor is a launcher bug, and the message names the fd so the bug
 * is findable.  Called before the first byte is sent on it, which is
 * now the pixel-window prologue rather than the wire.
 */
int
vcon_check_fd(int fd, int fuse)
{
	struct stat	st;

	if (fd < 0 || fstat(fd, &st) != 0 ||
	    !(fuse ? S_ISCHR(st.st_mode) : S_ISSOCK(st.st_mode))) {
		warnx(fuse ? "-x %d is not /dev/fuse" : "bus fd %d is not a "
		    "socket", fd);
		return (-1);
	}
	return (0);
}

/*
 * Bring the device up: the console port always, and the wire when the
 * launcher handed us a bus fd (-1 for none).  The bus must be a socket
 * — a pipe has no hang-up we can trust and no way to send — and it
 * becomes ours, non-blocking, closed on exec.  With -W (trunk, -1 for
 * none) the gfx VM's trunk too, port 2: the monitor's control socket,
 * a connected SOCK_SEQPACKET that takes descriptors and no credential
 * (net_switch_ctl_ok), as the net VM's trunk's.  Then the device at
 * reset and, with a bus or a trunk, the io thread.  Runs before the
 * vcpu does, so the enabled flag needs no lock.  The stop and kick
 * signals belong to the vcpu thread; they are blocked around the create
 * so the io thread can never swallow the one that has to interrupt
 * KVM_RUN.  With -Q (qz, -1 for none; never with -W) a session VM's
 * quiesce, port 2: the monitor's socket, a SOCK_SEQPACKET, its bytes
 * relayed to the guest's PID 1 and back.  With fuse (-x) the bus is a
 * disk VM's /dev/fuse, not a socket: a request read whole, a reply
 * written whole (fz_put), its hang-up the mount gone.
 */
int
vcon_start(struct vm *vm, int fd, int trunk, int qz, int fuse)
{
	int		rv, flags;
	socklen_t	sl = sizeof(rv);

	if (trunk != -1 && net_switch_ctl_ok(trunk) != 0) {
		warnx("-W %d is not the monitor's control socket", trunk);
		return (-1);
	}
	if (qz != -1 && (trunk != -1 || getsockopt(qz, SOL_SOCKET, SO_TYPE,
	    &rv, &sl) != 0 || rv != SOCK_SEQPACKET ||
	    (flags = fcntl(qz, F_GETFL)) == -1 ||
	    fcntl(qz, F_SETFL, flags | O_NONBLOCK) != 0 ||
	    fcntl(qz, F_SETFD, FD_CLOEXEC) != 0)) {
		warnx("-Q %d is not the monitor's quiesce socket", qz);
		return (-1);
	}
	if (fd != -1) {
		if (vcon_check_fd(fd, fuse) != 0)
			return (-1);
		flags = fcntl(fd, F_GETFL);
		if (flags == -1 ||
		    fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
		    fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
			warn("bus fd %d", fd);
			return (-1);
		}
	}
	vc.stop = 0;
	vc.bus = fd != -1;
	vc.fuse = fuse;
	vc.fz_len = 0;
	vc.fz_bad = 0;
	if (fuse) {
		vc.rx.buf = fz_req;
		vc.rx.cap = sizeof(fz_req);
	}
	vc.trunk = trunk != -1;
	vc.qz = qz != -1;
	vc.trk_halted = 0;
	vgt_init(&trk, GFXVM_PORT_RATE, GFXVM_PORT_BURST);
	if (vc.trunk && vc.trk_ops != NULL)
		vgt_frames(&trk, vc.trk_ffd, vc.trk_ops);
	vc.t.ops = &mmio_ops;
	vc.t.dev = &vc;
	vc.t.name = "virtio-console";
	vc.t.id = VMMIO_ID_CONSOLE;
	vc.t.vendor = VCON_VENDOR;
	vc.t.features = vc.t.must = VCON_F_MULTIPORT;
	vc.t.queue_max = VCON_QUEUE_MAX;
	/* The queues and ports this guest sees: port 2's with -W or -Q. */
	vc.t.nq = vc.trunk || vc.qz ? VCON_NQUEUES : VCON_NQUEUES_PLAIN;
	vc.t.q = vc.q;
	vc.t.irq = VCON_IRQ;
	vc.t.mtx = &vc.mtx;
	vmmio_reset(&vc.t);
	/*
	 * The reset preserves pending bytes across a driver reset
	 * by design; a fresh wire must not inherit a dead session's.
	 */
	vc.rx.off = vc.rx.len = 0;
	vc.qz_rx.off = vc.qz_rx.len = 0;
	if (!vc.bus && !vc.trunk && !vc.qz) {
		vc.enabled = 1;
		return (0);
	}
	if (pipe2(vc.wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		warn("pipe");
		vc.wake[0] = vc.wake[1] = -1;
		vc.bus = vc.trunk = vc.qz = 0;
		return (-1);
	}
	vc.client_fd = fd;
	vc.trk_ctl = trunk;
	vc.qz_fd = qz;

	if ((rv = vm_io_thread(&vc.thread, io_thread, vm)) != 0) {
		warnx("pthread_create: %s", strerror(rv));
		vc.client_fd = -1;
		vc.trk_ctl = -1;
		vc.qz_fd = -1;
		vc.bus = vc.trunk = vc.qz = 0;
		close_fd(&vc.wake[0]);
		close_fd(&vc.wake[1]);
		return (-1);
	}
	vc.enabled = 1;
	return (0);
}

/*
 * -Y's, before vcon_start: each slot's frame channel, the trunk's from
 * then on, and the slots' devices (vmm/vgpu_trunk.h, vgt_ops).
 */
void
vcon_frames(const int *ffd, const struct vgt_ops *ops)
{
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++)
		vc.trk_ffd[i] = ffd[i];
	vc.trk_ops = ops;
}

/*
 * Tear the device down once the guest is gone: with a bus or a trunk,
 * stop the io thread and drop the peer, the control socket and the
 * ports.
 */
void
vcon_stop(void)
{
	if (!vc.enabled)
		return;
	if (vc.bus || vc.trunk || vc.qz) {
		pthread_mutex_lock(&vc.mtx);
		vc.stop = 1;
		pthread_mutex_unlock(&vc.mtx);
		io_wake();
		(void)pthread_join(vc.thread, NULL);
		close_fd(&vc.client_fd);
		close_fd(&vc.trk_ctl);
		close_fd(&vc.qz_fd);
		vgt_close(&trk);
		close_fd(&vc.wake[0]);
		close_fd(&vc.wake[1]);
	}
	vc.bus = vc.trunk = vc.qz = 0;
	vc.enabled = 0;
}
