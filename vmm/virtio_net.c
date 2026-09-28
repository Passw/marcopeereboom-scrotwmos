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
 * an AF_UNIX SOCK_SEQPACKET socket (switch; the net VM routes).  Or the
 * device is the trunk (swm-vmm -T, the net VM's own): the backend is the
 * switch (lib/libsession/net_switch.c), every port's switch end, and the
 * descriptor is the control socket the monitor sends ports on.  The net
 * VM has a second device, its uplink (vnet_uplink): a raw packet socket
 * on a link the monitor moved into a netns of its own.  We shuttle
 * opaque Ethernet frames across each.  The device offers one
 * feature of its own, MAC -- and the uplink a second, STATUS, its
 * carrier -- plus the VERSION_1 high-word bit: no checksum
 * offload, no GSO, no mergeable rx buffers, no control queue.  Under
 * VERSION_1 every frame on both queues is prefixed by a 12-byte
 * virtio_net_hdr whose only live field is num_buffers, which is 1 -- one
 * frame is always one chain.
 *
 * No copy: a frame moves once, by the kernel, between the tap and the
 * guest's own buffers.  A posted rx chain, past its header and at most
 * VNET_FRAME_MAX long, is the iovec readv(2) fills; a tx chain, past its
 * header, is the iovec writev(2) sends.  On the trunk the same iovecs go
 * to net_switch_up and net_switch_down, which move a frame between a
 * port and the chain, tag inserted or removed, and an rx chain must hold
 * a tagged frame, 12 + NET_SWITCH_TRUNK_MAX.  An rx chain with room for less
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
 * closer and no race on the descriptor.  A pass serves at most a ring's
 * worth of chains and holds the mutex for one chain at a time -- the
 * peek, the read or write, and the return -- letting it go between two
 * (lock_yield).  An unlock hands nothing over, so the io thread often
 * takes it again before a waiting vcpu runs: the vcpu, which waits only
 * when it touches this device, waits for some ten chains, not a ring
 * (make -C regress bench-vnet: about 10 us on average under a stream,
 * against 44 us for a ring's hold; the longest wait, 0.2-3 ms, is the
 * scheduler's).
 *
 * Unlike a console a dead tap does not end the guest: it is a cable
 * pulled, not a session owner leaving.  The link goes down, frames to
 * it vanish as on any unplugged NIC, and the guest runs on.  The trunk's
 * control socket is the exception: its end is the monitor's, and a trunk
 * that outlives its monitor cannot be reaped by the next one
 * (net_switch.h), so its EOF halts the guest as the bus peer's does.  A port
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
#include "lib/libsession/net_switch.h"

#include <sys/socket.h>
#include <sys/stat.h>

#include <linux/if_packet.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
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
_Static_assert(VNET_NSEGS <= NET_SWITCH_SEGS, "a chain, to the switch");
/* A tagged frame is the most a chain carries, both ways, on the trunk. */
_Static_assert(VNET_FRAME_MAX == NET_SWITCH_TRUNK_MAX, "the trunk's frame");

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
 * A client guest's MAC is its planned address behind 02:00 (locally
 * administered, unicast): one per tap or port, as the address is, and a
 * function of it, so the net VM, which plans the same address from the
 * port's tag, knows it too.  It names the slot, not the session: a
 * slot's next session gets the same MAC and address, which is why a
 * DEL must flush every state keyed on them (doc/open-questions.html
 * #open-netvm).  A guest with no planned address gets mac_client;
 * the trunk, at the other end of every port, has its own.  No plan maps
 * to either: a plan is inside 100.64.0.0/10.
 */
static const uint8_t mac_client[VNET_CFG_MAC_LEN] = {
	0x02, 0x00, 0x00, 0x00, 0x00, 0x02
};
static const uint8_t mac_trunk[VNET_CFG_MAC_LEN] = NET_TRUNK_MAC;

void
vnet_mac_plan(uint32_t addr, int trunk, uint8_t *mac)
{
	if (trunk) {
		memcpy(mac, mac_trunk, VNET_CFG_MAC_LEN);
	} else if (addr == 0) {
		memcpy(mac, mac_client, VNET_CFG_MAC_LEN);
	} else {
		mac[0] = 0x02;
		mac[1] = 0x00;
		mac[2] = addr >> 24 & 0xff;
		mac[3] = addr >> 16 & 0xff;
		mac[4] = addr >> 8 & 0xff;
		mac[5] = addr & 0xff;
	}
}

/*
 * What a device's descriptor is: a tap or a switch port's client end; the
 * trunk's control socket, the switch its backend; or the net VM's uplink,
 * a packet socket on a link of its own netns.
 */
#define VNET_TAP	0
#define VNET_TRUNK	1
#define VNET_UPLINK	2

/*
 * One device: device 0 is every guest's, a tap, a port or the trunk;
 * device 1 is the net VM's uplink.  Each has its own window, line, io
 * thread and mutex.  One thing crosses: device 0's thread, taking the
 * monitor's LINK, stores device 1's link_want and writes its wake pipe
 * (ctl_take) -- so vnet_stop joins device 0 before it closes device 1's.
 */
struct vnet {
	struct vm		*vm;
	const char		*name;		/* the log's */
	const char		*say;		/* its MAC line's */
	uint64_t		 base;		/* the MMIO window */
	uint32_t		 irq;
	pthread_mutex_t		mtx;
	pthread_t		thread;
	int			enabled;
	int			tap_fd;		/* tap, port, -T ctl; -1: down */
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
	int			kind;		/* VNET_TAP, _TRUNK, _UPLINK */
	struct net_switch	sw;		/* the trunk's ports */
	uint8_t			 mac[VNET_CFG_MAC_LEN];
	/*
	 * The uplink's carrier: link its status byte, 0 or
	 * VNET_S_LINK_UP; the config generation cfg_gen; and link_want
	 * what device 0's thread took from the monitor, -1 for none,
	 * applied on this device's thread.
	 */
	uint8_t			 link;
	uint32_t		 cfg_gen;
	int			 link_want;
};

static struct vnet vnets[2] = {
	{
		.name = "virtio-net",
		.say = "net",
		.base = VNET_MMIO_BASE,
		.irq = VNET_IRQ,
		.mtx = PTHREAD_MUTEX_INITIALIZER,
		.tap_fd = -1,
		.wake = { -1, -1 },
	},
	{
		.name = "virtio-net uplink",
		.say = "net: uplink",
		.base = VUPL_MMIO_BASE,
		.irq = VUPL_IRQ,
		.mtx = PTHREAD_MUTEX_INITIALIZER,
		.tap_fd = -1,
		.wake = { -1, -1 },
	},
};

/* The features a device offers in word 0: the MAC; the uplink's STATUS. */
static uint32_t
vnet_feat(const struct vnet *d)
{
	return (VNET_F_MAC | (d->kind == VNET_UPLINK ? VNET_F_STATUS : 0));
}

/*
 * The uplink's carrier as device 0's thread took it (link_want), on the
 * uplink's own thread under its mutex: a change is its status, the next
 * config generation and a config interrupt.
 */
static void
link_apply(struct vm *vm, struct vnet *d)
{
	int	w;

	if ((w = __atomic_exchange_n(&d->link_want, -1, __ATOMIC_SEQ_CST)) ==
	    -1 || w == d->link)
		return;
	d->link = w;
	d->cfg_gen++;
	d->isr |= INT_CONFIG;
	vq_irq(vm, d->irq, 1);
}

/* The used-buffer interrupt: note it in the isr, then raise the line. */
static void
raise_irq(struct vm *vm, struct vnet *d)
{
	d->isr |= INT_VRING;
	vq_irq(vm, d->irq, 1);
}

/* Tell the io thread to recompute what it waits for. */
static void
io_wake(struct vnet *d)
{
	uint8_t	b = 0;

	if (d->wake[1] != -1)
		(void)write(d->wake[1], &b, sizeof(b));
}

static void
close_fd(int *fd)
{
	if (*fd != -1)
		(void)close(*fd);
	*fd = -1;
}

/* The switch's clock: CLOCK_MONOTONIC, nanoseconds. */
static uint64_t
now_ns(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

/* The ring lied; vq_wedge() says what that means.  Ours is the net. */
static void
wedge(struct vm *vm, struct vnet *d, const char *what)
{
	vq_wedge(vm, &d->status, d->name, what);
}

static void	tx_drain(struct vm *, struct vnet *);

/*
 * Between two chains, let the other thread have the mutex: a pass holds
 * it for one chain, not a ring's worth.  Every loop that calls this
 * tests the device state again after it, and raises its interrupt only
 * on a queue still live: a reset the yield let in took the ring whose
 * chains it returned.  Mutex held, and held again on return.
 */
static void
lock_yield(struct vnet *d)
{
	pthread_mutex_unlock(&d->mtx);
	pthread_mutex_lock(&d->mtx);
}

/*
 * The link is down: the tap errored, hung up, or reached EOF.  Only the
 * io thread runs this, so it is the one closer.  Frames the tap still
 * held go with it; a parked tx chain and the chains behind it return, as
 * frames to an unplugged NIC vanish, so the guest's tx does not stall
 * waiting for a POLLOUT that never comes.  The guest keeps running with
 * a dead cable -- but the trunk, whose "tap" is the monitor's control
 * socket, halts, for why: VMM_HALT_PEER when the monitor left,
 * VMM_HALT_BROKEN when it broke the protocol.  Mutex held.
 */
static void
tap_gone(struct vm *vm, struct vnet *d, int why)
{
	close_fd(&d->tap_fd);
	tx_drain(vm, d);	/* a parked chain and its followers return */
	io_wake(d);
	if (d->kind == VNET_TRUNK)
		vm_halt(vm, why);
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
 * empty.  EOF or an error but EAGAIN and EINTR is a dead link -- on the
 * uplink, a packet socket, only EBADF is: its error (a link down) comes
 * back once from a read and is cleared, and the chain stays posted.
 * On the trunk, ports is the poll the switch asked for, and
 * net_switch_up reads the frames: 0 is none left, and -1 (the kernel
 * could not write the chain) returns the chain empty.  Mutex held.
 */
static void
rx_fill(struct vm *vm, struct vnet *d, struct pollfd *ports)
{
	struct vq	*q = &d->q[VNET_RXQ];
	struct vq_seg	 segs[VNET_NSEGS];
	struct iovec	 iov[VNET_NSEGS + 1];
	uint64_t	 room;
	uint32_t	 i, n, cnt, k, len, min;
	uint16_t	 head;
	uint8_t		 sink;
	ssize_t		 nr;
	int		 rv, irq = 0;

	min = d->kind == VNET_TRUNK ? NET_SWITCH_TRUNK_MAX : VNET_RX_FRAME_MIN;

	for (k = 0; k < q->num && d->tap_fd != -1 && vq_live(q, d->status);
	    k++, lock_yield(d)) {
		rv = vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vm, d, "rx avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, segs, VNET_NSEGS, &n) != 0) {
			wedge(vm, d, "rx descriptor");
			break;
		}
		for (i = 0, room = 0; i < n && segs[i].write; i++)
			room += segs[i].len;
		if (i < n) {
			wedge(vm, d, "rx descriptor");
			break;
		}
		len = 0;
		if (room >= VNET_HDR_LEN + min) {
			cnt = vq_iov(segs, n, VNET_HDR_LEN, VNET_FRAME_MAX,
			    iov);
			if (d->kind == VNET_TRUNK) {
				nr = net_switch_up(&d->sw, ports, iov,
				    (int)cnt, now_ns());
				if (nr == 0)
					break;	/* the chain stays posted */
			} else {
				iov[cnt].iov_base = &sink;
				iov[cnt].iov_len = sizeof(sink);
				nr = readv(d->tap_fd, iov, (int)cnt + 1);
				/* Nothing to read: the chain stays posted. */
				if (nr < 0 &&
				    (errno == EAGAIN || errno == EINTR))
					break;
				/* The uplink's error, taken: the same. */
				if (nr < 0 && d->kind == VNET_UPLINK &&
				    errno != EBADF)
					break;
				if (nr <= 0) {
					tap_gone(vm, d, VMM_HALT_PEER);
					break;
				}
			}
			if (nr > 0 && (uint64_t)nr <= room - VNET_HDR_LEN &&
			    nr <= VNET_FRAME_MAX) {
				hdr_put(segs, n);
				len = VNET_HDR_LEN + (uint32_t)nr;
			}
		} else if (!d->rx_runt_said) {
			d->rx_runt_said = 1;
			warnx("%s: rx buffers under %u bytes are returned "
			    "empty", d->name, VNET_HDR_LEN + min);
		}
		rv = vq_used(vm, q, head, len);
		if (rv < 0) {
			wedge(vm, d, "rx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq && vq_live(q, d->status))
		raise_irq(vm, d);
}

/*
 * Take one tx chain: validate every descriptor readable and in RAM, and
 * keep the frame past the 12-byte header as an iovec over guest RAM.
 * Returns 0 with the frame taken, 1 when the chain is malformed
 * (shorter than the header and an ethernet header, or a frame larger
 * than the wire allows; on the uplink, tagged) -- drop it, its buffer is
 * still returned -- and -1 when the chain lies.  A tap refuses a frame
 * shorter than an ethernet header with EINVAL; sent, it would read as a
 * dead link and pull the guest's own cable.
 */
static int
tx_take(struct vm *vm, struct vnet *d, const struct vq *q, uint16_t head)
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
	d->txp.iovcnt = (int)vq_iov(segs, n, VNET_HDR_LEN,
	    total - VNET_HDR_LEN, d->txp.iov);
	/*
	 * The uplink is an untagged LAN: a tagged frame from the net VM
	 * would reach VLANs a switch port past it carries, the machine's
	 * LAN or not.  Dropped, as a malformed one.
	 */
	if (d->kind == VNET_UPLINK &&
	    net_frame_tagged(d->txp.iov, d->txp.iovcnt, NET_SWITCH_MACS))
		return (1);
	return (0);
}

/*
 * Push the taken tx frame at the tap without blocking.  1 when it left
 * (or the link is down, so it vanishes as on an unplugged NIC), 0 when
 * the tap is full and the frame stays parked for POLLOUT.  A write
 * error is a dead link: flag it and wake the io thread, the one closer,
 * and treat the frame as gone so its buffer is reclaimed.  A tap write
 * is one frame, all or nothing -- a non-negative return took it.  The
 * trunk's frame goes to the switch, which never blocks and never fails
 * (net_switch_down), so it never parks.  On the uplink a frame the link
 * cannot take -- a link down or gone, a queue full, a frame past its MTU
 * -- is lost alone, as on a wire; the link lives.
 */
static int
tx_write(struct vnet *d)
{
	ssize_t	nw;

	if (d->kind == VNET_TRUNK) {
		net_switch_down(&d->sw, d->txp.iov, d->txp.iovcnt);
		return (1);
	}
	/* Down, or judged dead and not yet closed: the frame vanishes. */
	if (d->tap_fd == -1 || d->tap_err)
		return (1);
	nw = writev(d->tap_fd, d->txp.iov, d->txp.iovcnt);
	if (nw >= 0)
		return (1);
	if (errno == EAGAIN || errno == EINTR)
		return (0);
	if (d->kind == VNET_UPLINK && (errno == ENETDOWN || errno == ENXIO ||
	    errno == ENOBUFS || errno == EMSGSIZE))
		return (1);
	d->tap_err = 1;
	io_wake(d);
	return (1);
}

/*
 * Guest to host.  Serve tx chains to the tap, at most one ring's worth
 * per pass, one chain a hold of the mutex.  A frame the tap cannot take
 * yet parks, its chain still the guest's, and the io thread finishes it
 * on POLLOUT.  Runs on the vcpu
 * thread from the notify exit, and on the io thread from POLLOUT and
 * when the link drops (tap_gone).  Mutex held.
 */
static void
tx_drain(struct vm *vm, struct vnet *d)
{
	struct vq	*q = &d->q[VNET_TXQ];
	uint32_t	 k;
	int		 rv, irq = 0;

	for (k = 0; k < q->num && vq_live(q, d->status); k++, lock_yield(d)) {
		if (!d->txp.active) {
			rv = vq_peek(vm, q, &d->txp.head);
			if (rv < 0)
				wedge(vm, d, "tx avail ring");
			if (rv <= 0)
				break;
			rv = tx_take(vm, d, q, d->txp.head);
			if (rv < 0) {
				wedge(vm, d, "tx descriptor");
				break;
			}
			if (rv > 0) {
				/* Malformed frame: drop it, return its buffer. */
				rv = vq_used(vm, q, d->txp.head, 0);
				if (rv < 0) {
					wedge(vm, d, "tx used ring");
					break;
				}
				irq |= rv;
				continue;
			}
			d->txp.active = 1;
		}
		if (tx_write(d) == 0) {
			io_wake(d);	/* the io thread waits for POLLOUT */
			break;
		}
		d->txp.active = 0;
		rv = vq_used(vm, q, d->txp.head, 0);
		if (rv < 0) {
			wedge(vm, d, "tx used ring");
			break;
		}
		irq |= rv;
	}
	if (irq && vq_live(q, d->status))
		raise_irq(vm, d);
}

/*
 * Device reset: status 0 from the driver, or power-on.  Everything the
 * driver negotiated is forgotten, and a parked tx frame goes with the
 * ring that held it -- a reset is a full teardown, and a stale frame
 * across it is meaningless (the guest's stack will retransmit).  The
 * line goes down with the isr; the uplink's carrier and its config
 * generation are the device's, and stay.  Mutex held.
 */
static void
vnet_reset(struct vnet *d)
{
	memset(d->q, 0, sizeof(d->q));
	memset(&d->txp, 0, sizeof(d->txp));
	memset(d->drv_feat, 0, sizeof(d->drv_feat));
	d->status = 0;
	d->isr = 0;
	if (d->vm != NULL)
		vq_irq(d->vm, d->irq, 0);
	d->dev_feat_sel = 0;
	d->drv_feat_sel = 0;
	d->queue_sel = 0;
	io_wake(d);
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted VERSION_1 -- non-negotiable for a v2 device -- and nothing
 * outside what we offered (vnet_feat): MAC, and on the uplink STATUS,
 * may be taken or left, no other bit may be set.  NEEDS_RESET is the
 * device's bit, never the driver's to set, and once we set it, it
 * outlives every write but zero.
 */
static void
status_write(struct vnet *d, uint32_t v)
{
	if (v == 0) {
		vnet_reset(d);
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (d->drv_feat[1] != VF_VERSION_1 ||
	    (d->drv_feat[0] & ~vnet_feat(d)) != 0))
		v &= ~VIRTIO_S_FEATURES_OK;
	d->status = v | (d->status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Queue geometry, checked once when the driver flips QueueReady; see
 * vq_queue_write().  A READY write to the tx queue drops a parked tx
 * frame: the ring it came from is being torn down.  Another queue's
 * READY leaves it alone, or the frame would go out twice.
 */
static void
queue_write(struct vm *vm, struct vnet *d, struct vq *q, uint64_t off,
    uint32_t v)
{
	if (off == R_QUEUE_READY && q == &d->q[VNET_TXQ])
		memset(&d->txp, 0, sizeof(d->txp));
	vq_queue_write(vm, q, off, v, VNET_QUEUE_MAX, &d->status, d->name);
}

/*
 * Control-register reads (offsets below the config space), 32-bit only.
 * Everything not listed -- the legacy v1 registers, shared memory --
 * reads as zero.
 */
static uint32_t
mmio_read(struct vnet *d, uint64_t off)
{
	const struct vq	*q = d->queue_sel < VNET_NQUEUES ?
	    &d->q[d->queue_sel] : NULL;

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
		if (d->dev_feat_sel == 0)
			return (vnet_feat(d));
		return (d->dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VNET_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (d->isr);
	case R_STATUS:
		return (d->status);
	case R_CONFIG_GEN:
		return (d->cfg_gen);
	default:
		return (0);
	}
}

static void
mmio_write(struct vm *vm, struct vnet *d, uint64_t off, uint32_t v)
{
	struct vq	*q = d->queue_sel < VNET_NQUEUES ?
	    &d->q[d->queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		d->dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		d->drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (d->drv_feat_sel < VF_WORDS)
			d->drv_feat[d->drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		d->queue_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v == VNET_RXQ && !d->rx_armed)
			io_wake(d);	/* a chain to read into */
		else if (v == VNET_TXQ)
			tx_drain(vm, d);
		break;
	case R_INT_ACK:
		d->isr &= ~v;
		if (d->isr == 0)
			vq_irq(vm, d->irq, 0);
		break;
	case R_STATUS:
		status_write(d, v);
		io_wake(d);	/* a queue may have come alive */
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
			queue_write(vm, d, q, off, v);
		if (off == R_QUEUE_READY)
			io_wake(d);
		break;
	default:
		break;
	}
}

/*
 * Config space (offsets from R_CONFIG), read at natural width: the
 * driver reads mac[6] a byte at a time.  It is read-only -- the guest
 * does not set its own MAC here -- so writes vanish.  The uplink's
 * status is the u16 at 6, its high byte zero; other bytes past the MAC
 * read as zero; a read wider than the field returns what overlaps
 * it and zero beyond, never a byte from outside the image.
 */
static void
cfg_access(struct vnet *d, uint64_t c, uint32_t len, uint8_t *data,
    int is_write)
{
	uint32_t	i;
	uint64_t	off;

	if (is_write)
		return;
	memset(data, 0, len);
	for (i = 0; i < len; i++) {
		off = c + i;
		if (off < VNET_CFG_MAC_LEN)
			data[i] = d->mac[off];
		else if (d->kind == VNET_UPLINK && off == VNET_CFG_STATUS)
			data[i] = d->link;
	}
}

/*
 * An MMIO exit.  1 = inside a device's window and handled, 0 = not ours.
 * The control registers are 32-bit; the config space is read at its
 * natural width.  The offset is bounded before it selects anything, so
 * the guest cannot reach past the window.
 */
int
vnet_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	struct vnet	*d = NULL;
	uint64_t	 off;
	uint32_t	 v;
	size_t		 i;

	for (i = 0; i < sizeof(vnets) / sizeof(vnets[0]) && d == NULL; i++)
		if (vnets[i].enabled && addr >= vnets[i].base &&
		    addr - vnets[i].base < VNET_MMIO_SIZE)
			d = &vnets[i];
	if (d == NULL)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	off = addr - d->base;

	pthread_mutex_lock(&d->mtx);
	if (off >= R_CONFIG) {
		cfg_access(d, off - R_CONFIG, len, data, is_write);
	} else if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vm, d, off, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(d, off);
			memcpy(data, &v, sizeof(v));
		}
	}
	pthread_mutex_unlock(&d->mtx);
	return (1);
}

/* Drain the wake pipe; its only content is "look again". */
static void
io_drain_wake(struct vnet *d)
{
	uint8_t	b[64];

	while (read(d->wake[0], b, sizeof(b)) > 0)
		continue;
}

/*
 * One record on the trunk's control socket, from the monitor
 * (net_switch_ctl): a port added or deleted, or the uplink's carrier.
 * A port the switch refuses is logged, as there is no reply.  The
 * monitor gone ends the link, and tap_gone halts the trunk as a peer's
 * hang-up; a record the two binaries disagree on, or any other failure,
 * halts it as a failure, so the monitor, which learns the trunk's end
 * from its pid, can tell a broken release from its own close.  Mutex
 * held.
 */
static void
ctl_take(struct vm *vm, struct vnet *d)
{
	uint32_t	tag;
	int		link;

	if (net_switch_ctl(&d->sw, d->tap_fd, now_ns(), &link, &tag) == 0) {
		/* The uplink's carrier: to its own thread, which applies it. */
		if (link != -1 && vnets[1].enabled) {
			__atomic_store_n(&vnets[1].link_want,
			    link ? VNET_S_LINK_UP : 0, __ATOMIC_SEQ_CST);
			io_wake(&vnets[1]);
		}
		return;
	}
	switch (errno) {
	case EAGAIN:
		return;
	case EINVAL:
	case EEXIST:
	case ENOSPC:
	case ENOENT:
		warn("virtio-net: trunk: port %u refused", tag);
		return;
	case ENOTCONN:
		warnx("virtio-net: trunk: the monitor is gone");
		tap_gone(vm, d, VMM_HALT_PEER);
		return;
	default:
		warn("virtio-net: trunk: control socket");
		tap_gone(vm, d, VMM_HALT_BROKEN);
		return;
	}
}

/*
 * One event on the tap: a frame to receive, room to send, or a
 * hang-up.  Asked for POLLIN only while a chain is posted, so a guest
 * not up yet, or one that stops posting buffers, leaves the frames in
 * the tap: never our memory, never a torn frame.  While a chain was
 * posted when the io thread last looked, frames ahead of a hang-up are
 * read before it; otherwise a hang-up drops what the tap still held, as
 * the link goes down.  The trunk's control socket is always asked for
 * POLLIN, and a record ahead of the EOF is read before it.  The uplink's
 * POLLERR is its link gone down: a read takes the error, which comes
 * before any frame, and clears it -- were a frame there instead, it is
 * lost -- and the link lives.
 */
static void
io_tap(struct vm *vm, struct vnet *d, const struct pollfd *pfd)
{
	uint8_t	b;

	pthread_mutex_lock(&d->mtx);
	if ((pfd->revents & POLLIN) && d->kind == VNET_TRUNK)
		ctl_take(vm, d);
	else if (pfd->revents & POLLIN)
		rx_fill(vm, d, NULL);
	else if ((pfd->revents & POLLERR) && d->kind == VNET_UPLINK)
		(void)read(d->tap_fd, &b, sizeof(b));
	else if (pfd->revents & (POLLHUP | POLLERR | POLLNVAL))
		tap_gone(vm, d, VMM_HALT_PEER);
	if (d->tap_fd != -1 && (pfd->revents & POLLOUT))
		tx_drain(vm, d);
	pthread_mutex_unlock(&d->mtx);
}

/*
 * Whether the rx queue has a chain to read into.  An avail ring that
 * lies wedges the device.  Mutex held.
 */
static int
rx_ready(struct vm *vm, struct vnet *d)
{
	struct vq	*q = &d->q[VNET_RXQ];
	uint16_t	 head;
	int		 rv;

	if (!vq_live(q, d->status))
		return (0);
	rv = vq_peek(vm, q, &head);
	if (rv < 0)
		wedge(vm, d, "rx avail ring");
	return (rv > 0);
}

/*
 * The io thread: whatever the tap sends, until the link goes down or
 * the guest stops.  The tap is this thread's alone -- it is the one
 * that closes it, on its own read error or when a failed tx write
 * flagged it.  What it waits for is recomputed from device state on
 * every wake.  On the trunk it waits on the ports too, as the switch
 * asks (net_switch_poll): each while a chain is posted and the port has
 * tokens, and no longer than the first starved port's wait.
 */
static void *
io_thread(void *arg)
{
	struct vnet	*d = arg;
	struct vm	*vm = d->vm;
	struct pollfd	 pfd[2 + NET_SWITCH_PORTS];
	nfds_t		 nfd, i;
	int		 to;

	nfd = d->kind == VNET_TRUNK ? 2 + NET_SWITCH_PORTS : 2;
	pfd[0].fd = d->wake[0];
	pfd[0].events = POLLIN;
	for (;;) {
		pthread_mutex_lock(&d->mtx);
		if (d->stop || d->tap_fd == -1) {
			pthread_mutex_unlock(&d->mtx);
			break;
		}
		if (d->tap_err) {
			tap_gone(vm, d, VMM_HALT_PEER);
			pthread_mutex_unlock(&d->mtx);
			continue;	/* tap_fd is -1 now: the next pass ends */
		}
		if (d->kind == VNET_UPLINK)
			link_apply(vm, d);
		pfd[1].fd = d->tap_fd;
		pfd[1].events = 0;
		/* Armed, an rx notify need not wake us: POLLIN is set. */
		d->rx_armed = rx_ready(vm, d);
		if (d->rx_armed || d->kind == VNET_TRUNK)
			pfd[1].events |= POLLIN;
		/*
		 * A parked chain is served only on a live queue, or a guest
		 * that clears DRIVER_OK over one spins this thread.
		 */
		if (d->txp.active && vq_live(&d->q[VNET_TXQ], d->status))
			pfd[1].events |= POLLOUT;
		to = -1;
		if (d->kind == VNET_TRUNK)
			to = net_switch_poll(&d->sw, pfd + 2, d->rx_armed,
			    now_ns());
		pthread_mutex_unlock(&d->mtx);

		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, nfd, to) <= 0)
			continue;
		if (pfd[0].revents & POLLIN)
			io_drain_wake(d);
		if (pfd[1].revents != 0)
			io_tap(vm, d, &pfd[1]);
		for (i = 2; i < nfd && pfd[i].revents == 0; i++)
			continue;
		if (i < nfd) {
			pthread_mutex_lock(&d->mtx);
			rx_fill(vm, d, pfd + 2);
			pthread_mutex_unlock(&d->mtx);
		}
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
 * coarse gate, not that guarantee.  (The uplink is the exception: the
 * monitor keeps a copy of it for the next trunk, and never reads or
 * changes it; vnet_uplink.)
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
 * The rest of a start, any device: fd ours, non-blocking, closed on exec;
 * the MAC said; the device at reset and its io thread.  Runs before the
 * vcpu does, so the enabled flag needs no lock.  The stop and kick
 * signals belong to the vcpu thread; they are blocked around the create
 * so the io thread can never swallow the one that has to interrupt
 * KVM_RUN.
 */
static int
dev_start(struct vm *vm, struct vnet *d, int fd)
{
	sigset_t	set, old;
	int		rv, flags;

	flags = fcntl(fd, F_GETFL);
	if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
	    fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		warn("%s fd %d", d->name, fd);
		return (-1);
	}
	/* Part of the record: the MAC the guest reads, on our stream. */
	warnx("%s: mac %02x:%02x:%02x:%02x:%02x:%02x", d->say, d->mac[0],
	    d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
	d->vm = vm;
	net_switch_init(&d->sw);
	d->stop = 0;
	d->tap_err = 0;
	d->rx_armed = 0;
	d->rx_runt_said = 0;
	vnet_reset(d);
	if (pipe2(d->wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		warn("pipe");
		d->wake[0] = d->wake[1] = -1;
		return (-1);
	}
	d->tap_fd = fd;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	rv = pthread_create(&d->thread, NULL, io_thread, d);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rv != 0) {
		warnx("pthread_create: %s", strerror(rv));
		d->tap_fd = -1;
		close_fd(&d->wake[0]);
		close_fd(&d->wake[1]);
		return (-1);
	}
	d->enabled = 1;
	return (0);
}

/*
 * Bring the link up on the tap or port the launcher handed us.  With
 * trunk, fd is the control socket: checked (net_switch_ctl_ok) and shut
 * for writing, before the filter, as the trunk sends the monitor nothing.
 */
int
vnet_start(struct vm *vm, int fd, int trunk, uint32_t addr)
{
	struct vnet	*d = &vnets[0];

	if (trunk && net_switch_ctl_ok(fd) != 0) {
		warnx("net control fd %d is not a SEQPACKET socket that "
		    "takes descriptors alone", fd);
		return (-1);
	}
	if (!trunk && vnet_check_fd(fd) != 0)
		return (-1);
	if (trunk && shutdown(fd, SHUT_WR) != 0) {
		warn("net control fd %d", fd);
		return (-1);
	}
	d->kind = trunk ? VNET_TRUNK : VNET_TAP;
	vnet_mac_plan(addr, trunk, d->mac);
	return (dev_start(vm, d, fd));
}

/*
 * The net VM's uplink (-L), before the filter: a raw packet socket the
 * monitor bound to a link of a netns of its own (doc/open-questions.html
 * #open-netvm).  Its MAC is the link's, read from the socket, so no
 * argument can disagree with it; a MAC no NIC has -- zero, multicast --
 * or one of the plan's (02:00, the trunk's and every client's) is
 * refused.
 */
int
vnet_uplink(struct vm *vm, int fd)
{
	struct vnet		*d = &vnets[1];
	struct sockaddr_ll	 sll;
	socklen_t		 len;
	int			 dom = -1, type = -1;

	len = sizeof(dom);
	if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &dom, &len) != 0 ||
	    dom != AF_PACKET) {
		warnx("uplink fd %d is not a packet socket", fd);
		return (-1);
	}
	len = sizeof(type);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 ||
	    type != SOCK_RAW) {
		warnx("uplink fd %d is not SOCK_RAW", fd);
		return (-1);
	}
	memset(&sll, 0, sizeof(sll));
	len = sizeof(sll);
	if (getsockname(fd, (struct sockaddr *)&sll, &len) != 0 ||
	    sll.sll_family != AF_PACKET || sll.sll_ifindex <= 0 ||
	    sll.sll_halen != VNET_CFG_MAC_LEN) {
		warnx("uplink fd %d is not bound to an Ethernet link", fd);
		return (-1);
	}
	if (vnet_uplink_mac_ok(sll.sll_addr) != 0) {
		warnx("uplink fd %d: its link's MAC "
		    "%02x:%02x:%02x:%02x:%02x:%02x is refused", fd,
		    sll.sll_addr[0], sll.sll_addr[1], sll.sll_addr[2],
		    sll.sll_addr[3], sll.sll_addr[4], sll.sll_addr[5]);
		return (-1);
	}
	memcpy(d->mac, sll.sll_addr, VNET_CFG_MAC_LEN);
	d->kind = VNET_UPLINK;
	/* Up before the probe, which reads it: the monitor says otherwise. */
	d->link = VNET_S_LINK_UP;
	d->link_want = -1;
	return (dev_start(vm, d, fd));
}

int
vnet_uplink_mac_ok(const uint8_t *mac)
{
	static const uint8_t	zero[VNET_CFG_MAC_LEN];

	if (memcmp(mac, zero, sizeof(zero)) == 0 || (mac[0] & 1) != 0 ||
	    (mac[0] == 0x02 && mac[1] == 0x00))
		return (-1);
	return (0);
}

/*
 * Tear the links down once the guest is gone: stop each io thread and
 * drop each tap, and the trunk's ports.
 */
void
vnet_stop(void)
{
	struct vnet	*d;
	size_t		 i;

	/* In order: device 0's thread writes device 1's wake pipe. */
	for (i = 0; i < sizeof(vnets) / sizeof(vnets[0]); i++) {
		d = &vnets[i];
		if (!d->enabled)
			continue;
		pthread_mutex_lock(&d->mtx);
		d->stop = 1;
		pthread_mutex_unlock(&d->mtx);
		io_wake(d);
		(void)pthread_join(d->thread, NULL);
		close_fd(&d->tap_fd);
		net_switch_close(&d->sw);
		close_fd(&d->wake[0]);
		close_fd(&d->wake[1]);
		d->enabled = 0;
	}
}
