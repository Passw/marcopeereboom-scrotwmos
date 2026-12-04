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
 * test_vcon — the virtio-mmio console device model, without KVM.
 *
 * The test plays the Linux driver: it lays split virtqueues out in
 * "guest" RAM, drives the register block through vcon_mmio() with the
 * same 32-bit accesses the driver makes, and talks to the host end
 * over a socketpair, the way the launcher hands the VMM its bus.
 * Guest RAM sits between two PROT_NONE guard pages, so a device bug
 * that reaches past it faults the test instead of passing quietly.
 * There is no vcpu: the interrupt line goes to fd -1 and vanishes, the
 * interrupt decision is observed through the InterruptStatus register,
 * and vm_halt() is a recorder.
 *
 * Every wait is bounded; the whole run sits under a watchdog, so a
 * device that blocks fails instead of hanging make check.  Positive
 * cases are the driver's real sequence.  Negative cases are the
 * hostile guest: every one must halt the guest and nothing else.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/vgpu_trunk.h"
#include "lib/libsession/net_switch.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <linux/sockios.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <termios.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/fuse.h>

#define RAM_SIZE	(1ULL << 20)
#define QNUM		VCON_QUEUE_MAX
#define RXBUF		4096		/* what the driver posts: a page */
#define WAIT_MS		5000		/* io thread latency bound */
#define WATCHDOG_S	120		/* the whole run, or it is a hang */
#define BULK		(3 * RXBUF + 100)
#define BIGTX		(300 * 1024)	/* two of these outgrow a socket */
#define WRAP_CHAINS	65536		/* one trip around a uint16 index */

/* Guest layout: one page of rings per queue, buffers above. */
#define Q_DESC(q)	(0x10000ULL + (uint64_t)(q) * 0x1000)
#define Q_AVAIL(q)	(Q_DESC(q) + 0x400)
#define Q_USED(q)	(Q_DESC(q) + 0x800)
#define RX_BUF(i)	(0x20000ULL + (uint64_t)(i) * RXBUF)
#define TX_BUF		0x60000ULL	/* up to the top of RAM */
#define CTL_RXBUF(i)	(0x1e000ULL + (uint64_t)(i) * 64)
#define CTL_TXBUF(i)	(0x1f000ULL + (uint64_t)(i) * 16)

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define VCON_NQUEUES_TEST	6	/* two ports' data, control */
#define VCON_NQUEUES_TRUNK	8	/* and the trunk's, port 2 */
#define CONS_TXQ	5		/* port 1, the console: guest to host */
#define CONS_BUF	0x18000ULL	/* the console's tx buffers */
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)


static struct vm	vm;
static int		peer_fd = -1;	/* our end of the session's bus */
static uint16_t		avail_idx[VCON_NQUEUES_TRUNK];
static uint16_t		next_used;	/* rx used elements consumed */
static uint16_t		next_post;	/* next rx buffer to post */
static uint16_t		ctl_slot;	/* next control rx buffer */
static uint16_t		ctl_used;	/* control used elements consumed */
static int		halts;		/* vm_halt() calls */

/* The VMM core's side of vm_halt(), without KVM: record and count. */
int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
	halts++;
}

/*
 * serial.c's side of the console port, without a stdout: every byte
 * the device hands it, in order, so a case sees exactly what would be
 * framed into the log; and how many, and in how many writes.  With
 * cons_stall open it is a stdout that stalls: each write waits for a
 * byte on the pipe first.
 */
static char	cons_out[4096];
static size_t	cons_len, cons_total;
static int	cons_calls;
static int	cons_stall[2] = { -1, -1 };

void
serial_write(const uint8_t *p, size_t n)
{
	uint8_t	b;
	size_t	k;

	if (cons_stall[0] != -1)
		(void)read(cons_stall[0], &b, 1);
	cons_calls++;
	cons_total += n;
	k = sizeof(cons_out) - cons_len;
	if (k > n)
		k = n;
	memcpy(cons_out + cons_len, p, k);
	cons_len += k;
}

/* --- harness -------------------------------------------------------------- */

/* A guard-page hit or the watchdog: die the normal way, loudly. */
static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* --- register block, as the driver touches it --------------------------- */

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0, sizeof(data));
	if (vcon_mmio(&vm, VCON_MMIO_BASE + off, 4, data, 0) != 1)
		errx(1, "read 0x%llx: not our window", (unsigned long long)off);
	memcpy(&v, data, sizeof(v));
	return (v);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (vcon_mmio(&vm, VCON_MMIO_BASE + off, 4, data, 1) != 1)
		errx(1, "write 0x%llx: not our window", (unsigned long long)off);
}

/* --- guest memory, as the driver touches it ----------------------------- */

#include "guest_mem.h"

static void
desc_set(int q, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags,
    uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(Q_DESC(q) + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static void
avail_push(int q, uint16_t head)
{
	st16(Q_AVAIL(q) + VRING_AVAIL_RING(avail_idx[q] % QNUM), head);
	avail_idx[q]++;
	st16(Q_AVAIL(q) + VRING_AVAIL_IDX, avail_idx[q]);
}

static void
avail_flags(int q, uint16_t flags)
{
	st16(Q_AVAIL(q) + VRING_AVAIL_FLAGS, flags);
}

static uint16_t
used_idx(int q)
{
	return (ld16(Q_USED(q) + VRING_USED_IDX));
}

static void
used_elem(int q, uint16_t i, uint32_t *id, uint32_t *len)
{
	*id = ld32(Q_USED(q) + VRING_USED_ELEM(i % QNUM) +
	    offsetof(struct vring_used_elem, id));
	*len = ld32(Q_USED(q) + VRING_USED_ELEM(i % QNUM) +
	    offsetof(struct vring_used_elem, len));
}

/* The io thread is asynchronous; bound the wait, never the outcome. */
static int
wait_used(int q, uint16_t want)
{
	int	i;

	for (i = 0; i < WAIT_MS; i++) {
		if (used_idx(q) == want)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

static int
wait_wedged(void)
{
	int	i;

	for (i = 0; i < WAIT_MS; i++) {
		if (WEDGED)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

static int
wait_halt(int why)
{
	int	i;

	for (i = 0; i < WAIT_MS; i++) {
		if (vmm_halt == why)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

/* --- the driver's setup sequence ----------------------------------------- */

static uint32_t
queue_setup(int q, uint32_t num, uint64_t desc, uint64_t avail,
    uint64_t used)
{
	reg_write(R_QUEUE_SEL, (uint32_t)q);
	reg_write(R_QUEUE_NUM, num);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)desc);
	reg_write(R_QUEUE_DESC_HI, (uint32_t)(desc >> 32));
	reg_write(R_QUEUE_DRV_LO, (uint32_t)avail);
	reg_write(R_QUEUE_DRV_HI, (uint32_t)(avail >> 32));
	reg_write(R_QUEUE_DEV_LO, (uint32_t)used);
	reg_write(R_QUEUE_DEV_HI, (uint32_t)(used >> 32));
	reg_write(R_QUEUE_READY, 1);
	return (reg_read(R_QUEUE_READY));
}

/* Reset, then negotiate: the driver accepts the given feature words. */
static void
negotiate(uint32_t feat_lo, uint32_t feat_hi)
{
	int	i;

	reg_write(R_STATUS, 0);
	memset(gpa(Q_DESC(0)), 0, VCON_NQUEUES_TRUNK * 0x1000);
	for (i = 0; i < VCON_NQUEUES_TRUNK; i++)
		avail_idx[i] = 0;
	next_used = next_post = 0;
	ctl_slot = ctl_used = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, feat_hi);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, feat_lo);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
}

/* The probe: all four queues at the sane layout, DRIVER_OK. */
static void
driver_up(void)
{
	int	i;

	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	for (i = 0; i < VCON_NQUEUES_TEST; i++)
		(void)queue_setup(i, QNUM, Q_DESC(i), Q_AVAIL(i), Q_USED(i));
	reg_write(R_STATUS, STATUS_LIVE);
}

/* Post one control rx buffer; the next answer lands there. */
static void
ctl_rx_post(void)
{
	desc_set(2, ctl_slot, CTL_RXBUF(ctl_slot), 64, DESC_F_WRITE, 0);
	avail_push(2, ctl_slot);
	ctl_slot = (uint16_t)((ctl_slot + 1) % QNUM);
	reg_write(R_QUEUE_NOTIFY, 2);
}

/* Send one control message the way the driver does. */
static void
ctl_tx(uint32_t id, uint16_t event, uint16_t value)
{
	struct vcon_ctl	c;
	uint16_t	slot = (uint16_t)(avail_idx[3] % QNUM);

	c.id = id;
	c.event = event;
	c.value = value;
	memcpy(gpa(CTL_TXBUF(slot)), &c, sizeof(c));
	desc_set(3, slot, CTL_TXBUF(slot), (uint32_t)sizeof(c), 0, 0);
	avail_push(3, slot);
	reg_write(R_QUEUE_NOTIFY, 3);
}

/* Control answers are synchronous: the next used element, parsed. */
static int
ctl_expect(uint32_t id, uint16_t event, uint16_t value)
{
	struct vcon_ctl	c;
	uint32_t	eid, elen;

	if (used_idx(2) == ctl_used)
		return (0);
	used_elem(2, ctl_used, &eid, &elen);
	ctl_used++;
	if (eid >= QNUM || elen != sizeof(c))
		return (0);
	memcpy(&c, gpa(CTL_RXBUF(eid)), sizeof(c));
	return (c.id == id && c.event == event && c.value == value);
}

/* The whole probe and the port dance; the gate is open at return. */
static void
driver_init(void)
{
	driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	if (!ctl_expect(0, VCON_CTL_PORT_ADD, 1))
		errx(1, "no PORT_ADD for DEVICE_READY");
	ctl_rx_post();
	if (!ctl_expect(1, VCON_CTL_PORT_ADD, 1))
		errx(1, "no console port's PORT_ADD for DEVICE_READY");
	ctl_rx_post();
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	if (!ctl_expect(0, VCON_CTL_PORT_OPEN, 1))
		errx(1, "no PORT_OPEN for PORT_READY");
	ctl_tx(0, VCON_CTL_PORT_OPEN, 1);
	reg_write(R_INT_ACK, INT_VRING);	/* the dance's interrupts */
}

/* --- the host peer ------------------------------------------------------- */

static void
peer_send(int fd, const void *buf, size_t n)
{
	const uint8_t	*p = buf;
	ssize_t		 nw;

	while (n > 0) {
		nw = write(fd, p, n);
		if (nw <= 0)
			err(1, "peer write");
		p += nw;
		n -= (size_t)nw;
	}
}

static int
peer_recv(int fd, void *buf, size_t n)
{
	struct pollfd	 pfd;
	uint8_t		*p = buf;
	ssize_t		 nr;

	while (n > 0) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, WAIT_MS) <= 0)
			return (0);
		nr = read(fd, p, n);
		if (nr <= 0)
			return (0);
		p += nr;
		n -= (size_t)nr;
	}
	return (1);
}

/* Has the device read everything the peer sent?  SIOCOUTQ says. */
static int
peer_drained(int fd)
{
	int	i, n;

	for (i = 0; i < WAIT_MS; i++) {
		if (ioctl(fd, SIOCOUTQ, &n) == 0 && n == 0)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

/* Post count rx buffers and kick, the way the driver refills in_vq. */
static void
rx_post(uint16_t count)
{
	uint16_t	i;

	for (i = 0; i < count; i++) {
		desc_set(0, next_post, RX_BUF(next_post), RXBUF, DESC_F_WRITE,
		    0);
		avail_push(0, next_post);
		next_post = (uint16_t)((next_post + 1) % QNUM);
	}
	reg_write(R_QUEUE_NOTIFY, 0);
}

/*
 * Collect want bytes out of the used ring into out, refilling buffers
 * as the driver would.  How many chains the io thread needs is its
 * business: reads fragment.  Returns 1 with out filled, 0 on timeout.
 */
static int
rx_collect(uint8_t *out, size_t want)
{
	size_t		got = 0;
	uint32_t	id, len;
	int		i;

	for (i = 0; got < want && i < WAIT_MS; i++) {
		if (used_idx(0) == next_used) {
			(void)poll(NULL, 0, 1);
			continue;
		}
		used_elem(0, next_used, &id, &len);
		if (id >= QNUM || len > RXBUF || got + len > want)
			return (0);
		memcpy(out + got, gpa(RX_BUF(id)), len);
		got += len;
		next_used++;
		rx_post(1);
	}
	return (got == want);
}

/* --- sessions ------------------------------------------------------------ */

/*
 * A session the way the launcher makes one: a socketpair, the VMM's
 * end handed to the device, ours kept as the bus.  The peer is there
 * from the first byte; there is no attach window.
 */
static int
dev_start(void)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (vcon_start(&vm, sv[1], -1, -1, 0) != 0)
		errx(1, "vcon_start");
	vmm_halt = 0;
	peer_fd = sv[0];
	return (sv[0]);
}

static void
dev_stop(void)
{
	vcon_stop();
	if (peer_fd != -1)
		(void)close(peer_fd);
	peer_fd = -1;
}

/* The driver's whole probe on a fresh session; returns the bus. */
static int
session_open(void)
{
	int	peer;

	peer = dev_start();
	driver_init();
	return (peer);
}

/* One tx chain of one descriptor; the peer must see exactly these. */
static void
tx_one(uint16_t i, const char *s)
{
	memcpy(gpa(TX_BUF + 64 * i), s, strlen(s));
	desc_set(1, i, TX_BUF + 64 * i, (uint32_t)strlen(s), 0, 0);
	avail_push(1, i);
	reg_write(R_QUEUE_NOTIFY, 1);
}

/* --- cases: bringing the wire up ----------------------------------------- */

static void
test_start(void)
{
	int	pfd[2], sv[2];

	tally_check(vcon_start(&vm, -2, -1, -1, 0) == -1,
	    "start: refuses a negative fd");
	tally_check(vcon_start(&vm, 999, -1, -1, 0) == -1,
	    "start: refuses a closed fd");
	if (pipe(pfd) != 0)
		err(1, "pipe");
	tally_check(vcon_start(&vm, pfd[1], -1, -1, 0) == -1,
	    "start: refuses a pipe, the bus must be a socket");
	(void)close(pfd[0]);
	(void)close(pfd[1]);

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vcon_start(&vm, sv[1], -1, -1, 0) == 0,
	    "start: takes a socketpair end");
	tally_check((fcntl(sv[1], F_GETFL) & O_NONBLOCK) != 0 &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC) != 0,
	    "start: the bus is non-blocking and closed on exec");
	vcon_stop();
	tally_check(fcntl(sv[1], F_GETFD) == -1 && errno == EBADF,
	    "stop: the bus fd is closed");
	(void)close(sv[0]);
}

/* --- cases: a disk VM's bus, /dev/fuse ---------------------------------- */

/*
 * -x: the bus is a character device, a pty here as /dev/fuse's
 * stand-in.  A reply leaves only whole, in one write, its header's
 * length saying where it ends; a request reaches the guest as it came;
 * a length that lies halts the guest.
 */
static void
test_fuse(void)
{
	struct fuse_out_header	h;
	struct termios		t;
	struct pollfd		pfd;
	uint8_t			msg[24], got[24];
	int			m, s, sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vcon_start(&vm, sv[1], -1, -1, 1) == -1,
	    "fuse: refuses a socket, the bus must be /dev/fuse");
	(void)close(sv[0]);
	(void)close(sv[1]);

	if ((m = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0 ||
	    ioctl(m, TIOCSPTLCK, &(int){ 0 }) != 0 ||
	    (s = ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY)) < 0)
		err(1, "pty");
	if (tcgetattr(s, &t) != 0)
		err(1, "tcgetattr");
	cfmakeraw(&t);
	if (tcsetattr(s, TCSANOW, &t) != 0)
		err(1, "tcsetattr");
	tally_check(vcon_start(&vm, s, -1, -1, 1) == 0,
	    "fuse: takes a character device");
	vmm_halt = 0;
	peer_fd = m;
	driver_init();

	memset(&h, 0, sizeof(h));
	h.len = sizeof(msg);
	h.unique = 7;
	memcpy(msg, &h, sizeof(h));
	memset(msg + sizeof(h), 'x', sizeof(msg) - sizeof(h));
	memcpy(gpa(TX_BUF), msg, 10);
	desc_set(1, 0, TX_BUF, 10, 0, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	pfd.fd = m;
	pfd.events = POLLIN;
	pfd.revents = 0;
	tally_check(poll(&pfd, 1, 50) == 0,
	    "fuse: half a reply is kept, nothing written");
	memcpy(gpa(TX_BUF + 64), msg + 10, sizeof(msg) - 10);
	desc_set(1, 1, TX_BUF + 64, sizeof(msg) - 10, 0, 0);
	avail_push(1, 1);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(peer_recv(m, got, sizeof(got)) &&
	    memcmp(got, msg, sizeof(msg)) == 0,
	    "fuse: the reply goes out whole once its length is in");

	h.len = sizeof(h);
	h.unique = 0;
	memcpy(gpa(TX_BUF + 192), &h, sizeof(h));
	desc_set(1, 3, TX_BUF + 192, sizeof(h), 0, 0);
	avail_push(1, 3);
	reg_write(R_QUEUE_NOTIFY, 1);
	pfd.revents = 0;
	tally_check(poll(&pfd, 1, 50) == 0,
	    "fuse: a notice from the guest is dropped");

	rx_post(1);
	peer_send(m, "a request", 9);
	tally_check(wait_used(0, 1) &&
	    memcmp(gpa(RX_BUF(0)), "a request", 9) == 0,
	    "fuse: a request reaches the guest");

	h.len = sizeof(h) - 1;
	memcpy(gpa(TX_BUF + 128), &h, sizeof(h));
	desc_set(1, 4, TX_BUF + 128, sizeof(h), 0, 0);
	avail_push(1, 4);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(wait_halt(VMM_HALT_HOSTILE),
	    "fuse: a reply shorter than its header halts the guest");
	dev_stop();
}

/* --- cases: the register block ------------------------------------------- */

static void
test_probe(void)
{
	dev_start();
	tally_check(reg_read(R_MAGIC) == VMMIO_MAGIC,
	    "probe: magic is \"virt\"");
	tally_check(reg_read(R_VERSION) == VMMIO_VERSION, "probe: version 2");
	tally_check(reg_read(R_DEVICE_ID) == VMMIO_ID_CONSOLE,
	    "probe: device id is console");
	tally_check(reg_read(R_VENDOR_ID) != 0, "probe: vendor id set");
	reg_write(R_DEV_FEAT_SEL, 0);
	tally_check(reg_read(R_DEV_FEAT) == VCON_F_MULTIPORT,
	    "probe: MULTIPORT is the only low feature offered");
	reg_write(R_DEV_FEAT_SEL, 1);
	tally_check(reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "probe: VERSION_1 is the only high feature offered");
	reg_write(R_DEV_FEAT_SEL, 7);
	tally_check(reg_read(R_DEV_FEAT) == 0,
	    "probe: feature words above 1 are 0");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "probe: rx queue size max");
	reg_write(R_QUEUE_SEL, 3);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "probe: control queues exist");
	reg_write(R_QUEUE_SEL, CONS_TXQ);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "probe: the console port's queues exist");
	reg_write(R_QUEUE_SEL, 6);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == 0, "probe: no seventh queue");
	tally_check(reg_read(R_CONFIG + VCON_CFG_MAX_PORTS) == 2,
	    "probe: config says two ports, the bus and the console");
	tally_check(reg_read(R_CONFIG_GEN) == 0 && reg_read(R_CONFIG) == 0 &&
	    reg_read(R_CONFIG + 8) == 0,
	    "probe: the rest of the config space reads zero");
	dev_stop();
}

static void
test_negotiate(void)
{
	dev_start();
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: FEATURES_OK sticks for MULTIPORT + VERSION_1");
	negotiate(0, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused without MULTIPORT");
	negotiate(VCON_F_MULTIPORT | (1U << 2), VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused with a low bit we did not offer");
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1 | (1U << 1));
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused with a high bit we did not offer");
	negotiate(VCON_F_MULTIPORT, 0);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused without VERSION_1");

	/* Feature words beyond the two we have must land nowhere. */
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	reg_write(R_QUEUE_SEL, 0);
	reg_write(R_DRV_FEAT_SEL, 2);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_DRV_FEAT_SEL, 0xffffffff);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM &&
	    (reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: feature selector beyond the words writes nothing");

	driver_init();
	tally_check(reg_read(R_STATUS) == STATUS_LIVE,
	    "probe: DRIVER_OK reads back");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_READY) == 1, "probe: rx queue ready");
	reg_write(R_QUEUE_SEL, 1);
	tally_check(reg_read(R_QUEUE_READY) == 1, "probe: tx queue ready");

	/* DRIVER_OK without FEATURES_OK is not our driver: no service. */
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	(void)queue_setup(1, QNUM, Q_DESC(1), Q_AVAIL(1), Q_USED(1));
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_DRIVER_OK);
	tx_one(0, "no");
	tally_check(used_idx(1) == 0 && !WEDGED,
	    "negotiate: DRIVER_OK without FEATURES_OK serves nothing");
	reg_write(R_STATUS, STATUS_LIVE);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 1,
	    "negotiate: service starts with the full status");
	dev_stop();
}

/* --- cases: host to guest ------------------------------------------------ */

/* Each rx case starts from a fresh probe: no buffer outstanding. */
static void
test_rx_basic(int peer)
{
	uint32_t	id, len;

	driver_init();
	rx_post(1);
	peer_send(peer, "hello wire", 10);
	tally_check(wait_used(0, 1),
	    "rx: used ring advances when the peer sends");
	used_elem(0, 0, &id, &len);
	tally_check(id == 0 && len == 10 &&
	    memcmp(gpa(RX_BUF(0)), "hello wire", 10) == 0,
	    "rx: bytes land in the posted buffer, used len is the count");
	tally_check(reg_read(R_INT_STATUS) == INT_VRING,
	    "rx: InterruptStatus reports a used buffer");
	reg_write(R_INT_ACK, INT_VRING);
	tally_check(reg_read(R_INT_STATUS) == 0, "rx: InterruptACK clears it");

	avail_flags(0, AVAIL_F_NO_INTERRUPT);
	rx_post(1);
	peer_send(peer, "quiet", 5);
	tally_check(wait_used(0, 2) && memcmp(gpa(RX_BUF(1)), "quiet", 5) == 0,
	    "rx: delivery with NO_INTERRUPT set");
	tally_check(reg_read(R_INT_STATUS) == 0,
	    "rx: NO_INTERRUPT suppresses the interrupt");
	avail_flags(0, 0);
}

/* Small and chained rx descriptors: the pending-buffer walk. */
static void
test_rx_layout(int peer)
{
	uint32_t	id, len;
	uint16_t	base = 0;

	driver_init();

	/* Two 16-byte buffers, 20 bytes: (id, 16) then (id, 4). */
	desc_set(0, 10, RX_BUF(10), 16, DESC_F_WRITE, 0);
	desc_set(0, 11, RX_BUF(11), 16, DESC_F_WRITE, 0);
	avail_push(0, 10);
	avail_push(0, 11);
	reg_write(R_QUEUE_NOTIFY, 0);
	peer_send(peer, "twenty bytes exactly", 20);
	tally_check(wait_used(0, (uint16_t)(base + 2)),
	    "rx: a read larger than a buffer spans two chains");
	used_elem(0, base, &id, &len);
	tally_check(id == 10 && len == 16 &&
	    memcmp(gpa(RX_BUF(10)), "twenty bytes exactly", 16) == 0,
	    "rx: first chain holds the first 16 bytes");
	used_elem(0, (uint16_t)(base + 1), &id, &len);
	tally_check(id == 11 && len == 4 && memcmp(gpa(RX_BUF(11)), "ctly",
	    4) == 0,
	    "rx: second chain holds the rest, offset kept");
	next_used = (uint16_t)(base + 2);

	/* One chain of two 8-byte descriptors, 12 bytes. */
	desc_set(0, 12, RX_BUF(12), 8, DESC_F_WRITE | DESC_F_NEXT, 13);
	desc_set(0, 13, RX_BUF(13), 8, DESC_F_WRITE, 0);
	avail_push(0, 12);
	reg_write(R_QUEUE_NOTIFY, 0);
	peer_send(peer, "twelve chars", 12);
	tally_check(wait_used(0, (uint16_t)(next_used + 1)),
	    "rx: a chained buffer takes one used entry");
	used_elem(0, next_used, &id, &len);
	tally_check(id == 12 && len == 12 &&
	    memcmp(gpa(RX_BUF(12)), "twelve c", 8) == 0 &&
	    memcmp(gpa(RX_BUF(13)), "hars", 4) == 0,
	    "rx: the chain walk fills descriptor after descriptor");
}

static void
test_rx_flow(int peer)
{
	static uint8_t	bulk[BULK], got[BULK];
	int		i;

	for (i = 0; i < BULK; i++)
		bulk[i] = (uint8_t)(i * 7 + 3);
	driver_init();
	rx_post(4);
	peer_send(peer, bulk, sizeof(bulk));
	tally_check(rx_collect(got, sizeof(got)) && memcmp(got, bulk,
	    BULK) == 0,
	    "rx: bulk spans buffers and reads, arrives complete and in order");

	/* Nothing posted: the bytes wait in the device for a buffer. */
	driver_init();
	peer_send(peer, "late", 4);
	tally_check(peer_drained(peer),
	    "rx: the io thread takes bytes into pending");
	rx_post(1);
	tally_check(rx_collect(got, 4) && memcmp(got, "late", 4) == 0,
	    "rx: pending bytes leave on the driver's kick");

	/* More than one read's worth with nothing posted: reads stop. */
	driver_init();
	peer_send(peer, bulk, RXBUF + 1);
	rx_post(2);
	tally_check(rx_collect(got, RXBUF + 1) && memcmp(got, bulk,
	    RXBUF + 1) == 0,
	    "rx: the socket is read only while pending is empty");

	/* What the driver never took survives its reset, and comes first. */
	driver_init();
	peer_send(peer, "old", 3);
	tally_check(peer_drained(peer), "rx: pending bytes before a reset");
	driver_init();
	rx_post(1);
	peer_send(peer, "new", 3);
	tally_check(rx_collect(got, 6) && memcmp(got, "oldnew", 6) == 0,
	    "rx: reset keeps pending bytes, they are delivered first");

}

/*
 * The compositor speaks first, seconds before the guest has a driver:
 * bytes sent to a device nobody has probed wait in the socket, unread,
 * and arrive only when the agent's PORT_OPEN says somebody listens.
 * This is the bus HELLO landing during boot; the guest driver discards
 * what comes earlier, so delivering earlier would lose it forever.
 */
static void
test_rx_early(void)
{
	uint8_t	got[8];
	int	i, peer;

	peer = dev_start();
	peer_send(peer, "early", 5);
	tally_check(!peer_drained(peer),
	    "rx: with no driver up the socket is left unread");
	driver_up();
	rx_post(1);
	tally_check(!peer_drained(peer),
	    "rx: a live driver without PORT_OPEN still gates the socket");
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	ctl_rx_post();
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	ctl_tx(0, VCON_CTL_PORT_OPEN, 1);
	tally_check(rx_collect(got, 5) && memcmp(got, "early", 5) == 0,
	    "rx: bytes sent before the agent opened arrive once it does");

	/*
	 * The agent closing the port closes the gate.  Bytes sent while
	 * closed may sit in either buffer — the socket, or the pending
	 * byte the io thread was already poised to read — but none may
	 * be delivered until the port reopens, and none may be lost.
	 */
	ctl_tx(0, VCON_CTL_PORT_OPEN, 0);
	peer_send(peer, "shut", 4);
	rx_post(1);
	/*
	 * Delivery is the io thread's; an instant sample would pass
	 * even with a broken gate.  Give a broken gate real time to
	 * prove itself, then hold that nothing moved.
	 */
	for (i = 0; i < 50; i++) {
		if (used_idx(0) != next_used)
			break;
		(void)poll(NULL, 0, 1);
	}
	tally_check(used_idx(0) == next_used,
	    "rx: PORT_OPEN 0 closes the gate, nothing is delivered");
	ctl_tx(0, VCON_CTL_PORT_OPEN, 1);
	tally_check(rx_collect(got, 4) && memcmp(got, "shut", 4) == 0,
	    "rx: reopening the port delivers what waited");

	/*
	 * Pending bytes survive the driver's reset — and stay gated by
	 * rx_flush() itself.  The bytes are already inside the device,
	 * so only that check stands between them and a reset driver
	 * that posts buffers without dancing.  Two buffers are still
	 * outstanding here; sacrifice a byte to each so "keep" finds
	 * none and must park.  The dance's PORT_OPEN then flushes it
	 * synchronously on this thread: no waits, no races — these are
	 * the asserts that die if the gate in rx_flush() goes.
	 */
	peer_send(peer, "x", 1);
	tally_check(wait_used(0, (uint16_t)(next_used + 1)),
	    "rx: first sacrificial byte takes a buffer");
	peer_send(peer, "y", 1);
	tally_check(wait_used(0, (uint16_t)(next_used + 2)),
	    "rx: second sacrificial byte takes the last buffer");
	next_used = (uint16_t)(next_used + 2);
	peer_send(peer, "keep", 4);
	tally_check(peer_drained(peer),
	    "rx: bytes park in pending with no buffer to land in");
	reg_write(R_STATUS, 0);
	driver_up();
	rx_post(1);
	tally_check(used_idx(0) == next_used,
	    "rx: after a reset, pending bytes wait for the new dance");
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	ctl_rx_post();
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	ctl_tx(0, VCON_CTL_PORT_OPEN, 1);
	tally_check(rx_collect(got, 4) && memcmp(got, "keep", 4) == 0,
	    "rx: the dance's PORT_OPEN flushes what parked");
	reg_write(R_INT_ACK, INT_VRING);

	/*
	 * A fresh wire starts clean: bytes parked in pending belong to
	 * the session that parked them, and vcon_start() must not let
	 * a new session inherit a dead one's.  Ghost delivery would be
	 * synchronous on the NOTIFY below — no waits.
	 */
	peer_send(peer, "zz", 2);
	tally_check(peer_drained(peer),
	    "rx: bytes parked before the wire dies");
	dev_stop();
	peer = dev_start();
	driver_init();
	rx_post(1);
	tally_check(used_idx(0) == next_used,
	    "rx: a fresh wire does not inherit a dead session's bytes");
	peer_send(peer, "new", 3);
	tally_check(rx_collect(got, 3) && memcmp(got, "new", 3) == 0,
	    "rx: the fresh wire carries only its own bytes");
	dev_stop();
}

/* The port dance itself, and the control queue under a hostile guest. */
static void
test_ctl(void)
{
	int	i;

	(void)dev_start();
	driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	tally_check(ctl_expect(0, VCON_CTL_PORT_ADD, 1),
	    "ctl: DEVICE_READY is answered with PORT_ADD");
	ctl_rx_post();
	tally_check(ctl_expect(1, VCON_CTL_PORT_ADD, 1),
	    "ctl: ... and the console port's, after the bus's");
	ctl_rx_post();
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(0, VCON_CTL_PORT_OPEN, 1),
	    "ctl: PORT_READY is answered with the host's PORT_OPEN");
	ctl_rx_post();
	ctl_tx(0, 99, 1);
	tally_check(used_idx(2) == ctl_used && !WEDGED,
	    "ctl: an unknown event is ignored, not answered, not hostile");
	/*
	 * Three control messages went in — DEVICE_READY, PORT_READY,
	 * and the unknown — and the driver must get all three chains
	 * back, or the real Linux driver hangs waiting for its control
	 * buffer.  NOTIFY is synchronous: no wait.
	 */
	tally_check(used_idx(3) == 3,
	    "ctl: every consumed control message is returned");

	/* Answers wait for ring room; a flood is dropped, never fatal. */
	driver_up();
	for (i = 0; i < 12; i++)
		ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	tally_check(!WEDGED, "ctl: a DEVICE_READY flood does not wedge");
	for (i = 0; i < 12; i++)
		ctl_rx_post();
	tally_check(used_idx(2) == 8 && !WEDGED,
	    "ctl: pending answers cap at the table, the flood is dropped");

	/* Hostile control chains wedge like any other liar. */
	driver_up();
	vmm_halt = 0;
	desc_set(3, 0, CTL_TXBUF(0), 4, 0, 0);
	avail_push(3, 0);
	reg_write(R_QUEUE_NOTIFY, 3);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "ctl: a short control message is hostile");
	driver_up();
	vmm_halt = 0;
	desc_set(3, 0, RAM_SIZE + 0x1000, 8, 0, 0);
	avail_push(3, 0);
	reg_write(R_QUEUE_NOTIFY, 3);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "ctl: a control message past RAM is hostile");
	driver_up();
	vmm_halt = 0;
	desc_set(3, 0, CTL_TXBUF(0), 8, DESC_F_WRITE, 0);
	avail_push(3, 0);
	reg_write(R_QUEUE_NOTIFY, 3);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "ctl: a writable descriptor on the control tx ring is hostile");
	driver_up();
	vmm_halt = 0;
	desc_set(2, 0, CTL_RXBUF(0), 4, DESC_F_WRITE, 0);
	avail_push(2, 0);
	reg_write(R_QUEUE_NOTIFY, 2);
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "ctl: an answer chain too small for a message is hostile");
	dev_stop();
}

static void
test_rx(void)
{
	int	peer;

	peer = session_open();
	test_rx_basic(peer);
	test_rx_layout(peer);
	test_rx_flow(peer);
	dev_stop();
	test_rx_early();
	test_ctl();
}

/* --- cases: guest to host ------------------------------------------------ */

static void
test_tx_basic(int peer)
{
	uint8_t		buf[4];
	uint32_t	id, len;

	/* A chain of two; the driver may opt out of the interrupt. */
	avail_flags(1, AVAIL_F_NO_INTERRUPT);
	memcpy(gpa(TX_BUF), "ab", 2);
	memcpy(gpa(TX_BUF + 16), "cd", 2);
	desc_set(1, 0, TX_BUF, 2, DESC_F_NEXT, 1);
	desc_set(1, 1, TX_BUF + 16, 2, 0, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 1, "tx: chain returned inside the notify");
	used_elem(1, 0, &id, &len);
	tally_check(id == 0 && len == 0,
	    "tx: used len is 0 for a readable chain");
	tally_check(peer_recv(peer, buf, 4) && memcmp(buf, "abcd", 4) == 0,
	    "tx: both descriptors reach the peer, in order");
	tally_check(reg_read(R_INT_STATUS) == 0,
	    "tx: no interrupt when the driver opted out");

	avail_flags(1, 0);
	tx_one(2, "a");
	tally_check(reg_read(R_INT_STATUS) == INT_VRING,
	    "tx: interrupt when the driver wants one");
	reg_write(R_INT_ACK, INT_VRING);
	tally_check(peer_recv(peer, buf, 1) && buf[0] == 'a',
	    "tx: single descriptor reaches the peer");

	/* Legal oddities: empty, and flush against the end of RAM. */
	desc_set(1, 3, TX_BUF, 0, 0, 0);
	avail_push(1, 3);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 3 && !WEDGED,
	    "tx: a zero-length descriptor is served, not hostile");
	memcpy(gpa(RAM_SIZE - 2), "ok", 2);
	desc_set(1, 4, RAM_SIZE - 2, 2, 0, 0);
	avail_push(1, 4);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 4 && !WEDGED && peer_recv(peer, buf, 2) &&
	    memcmp(buf, "ok", 2) == 0,
	    "tx: a buffer ending exactly at the end of RAM is served");
}

/* Ring limits: a chain as long as the ring, and an index that wraps. */
static void
test_tx_limits(int peer)
{
	static uint8_t	got[QNUM];
	uint16_t	i;

	driver_init();
	for (i = 0; i < QNUM; i++) {
		*gpa(TX_BUF + i) = (uint8_t)('A' + i % 26);
		desc_set(1, i, TX_BUF + i, 1, i + 1 < QNUM ? DESC_F_NEXT : 0,
		    (uint16_t)(i + 1));
	}
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 1 && !WEDGED && peer_recv(peer, got, QNUM) &&
	    got[0] == 'A' && got[QNUM - 1] == (uint8_t)('A' + (QNUM - 1) % 26),
	    "tx: a chain exactly one ring long is legal");

	driver_init();
	for (i = 0; ; i++) {
		desc_set(1, i % QNUM, TX_BUF, 0, 0, 0);
		avail_push(1, i % QNUM);
		if (i % QNUM == QNUM - 1)
			reg_write(R_QUEUE_NOTIFY, 1);
		if (i == WRAP_CHAINS - 1)
			break;
	}
	tally_check(used_idx(1) == 0 && avail_idx[1] == 0 && !WEDGED,
	    "tx: the used index wraps with the avail index");
	tx_one(0, "wrap");
	tally_check(used_idx(1) == 1 && peer_recv(peer, got, 4) &&
	    memcmp(got, "wrap", 4) == 0, "tx: service continues past the wrap");

	/* The smallest ring. */
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	tally_check(queue_setup(1, 1, Q_DESC(1), Q_AVAIL(1), Q_USED(1)) == 1,
	    "tx: a ring of one is a valid size");
	reg_write(R_STATUS, STATUS_LIVE);
	tx_one(0, "1");
	tally_check(used_idx(1) == 1 && peer_recv(peer, got, 1) &&
	    got[0] == '1',
	    "tx: a ring of one serves");
	desc_set(1, 0, TX_BUF, 1, DESC_F_NEXT, 1);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "tx: a chain longer than a ring of one is hostile");
}

static void
test_tx(void)
{
	int	peer;

	peer = session_open();
	test_tx_basic(peer);
	test_tx_limits(peer);
	dev_stop();
}

/* A peer that stops reading: the chain parks, the vcpu returns. */
static void
test_tx_parked(void)
{
	static uint8_t	got[2 * BIGTX];
	int		peer, i;

	peer = session_open();
	for (i = 0; i < 2 * BIGTX; i++)
		*gpa(TX_BUF + i) = (uint8_t)(i * 3 + 1);
	desc_set(1, 0, TX_BUF, BIGTX, DESC_F_NEXT, 1);
	desc_set(1, 1, TX_BUF + BIGTX, BIGTX, 0, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 0 && !WEDGED,
	    "tx: a full peer parks the chain and the notify returns");
	/*
	 * Another queue's READY write, while the chain is parked, is
	 * that queue's business: the parked send must not restart.
	 */
	reg_write(R_QUEUE_SEL, 0);
	reg_write(R_QUEUE_READY, 1);
	tally_check(peer_recv(peer, got, sizeof(got)) &&
	    memcmp(got, gpa(TX_BUF), sizeof(got)) == 0,
	    "tx: the parked chain drains as the peer reads");
	tally_check(wait_used(1, 1),
	    "tx: the io thread returns the parked chain");
	tally_check(recv(peer, got, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN,
	    "tx: the rx queue's READY did not send the parked chain twice");

	/* Park again, then hang up: the chain is released, the VM halts. */
	desc_set(1, 2, TX_BUF, BIGTX, DESC_F_NEXT, 3);
	desc_set(1, 3, TX_BUF + BIGTX, BIGTX, 0, 0);
	avail_push(1, 2);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == 1, "tx: parked again");
	(void)close(peer);
	peer_fd = -1;
	tally_check(wait_used(1, 2) && !WEDGED,
	    "tx: hang-up releases the parked chain into the void");
	tally_check(wait_halt(VMM_HALT_PEER),
	    "wire: the peer's hang-up halts the guest, clean");
	dev_stop();
}

/* --- cases: the console port, hvc0 --------------------------------------- */

/*
 * One console chain, as hvc's put_chars() sends it: one descriptor of
 * at most 16 bytes (N_OUTBUF), then the notify; the driver spins until
 * it comes back.
 */
static void
cons_one(uint16_t i, const char *s)
{
	memcpy(gpa(CONS_BUF + 64 * i), s, strlen(s));
	desc_set(CONS_TXQ, i, CONS_BUF + 64 * i, (uint32_t)strlen(s), 0, 0);
	avail_push(CONS_TXQ, i);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
}

/* The probe and the console's half of the dance, on a VM with no bus. */
static void
cons_init(void)
{
	driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	if (!ctl_expect(1, VCON_CTL_PORT_ADD, 1))
		errx(1, "no console port's PORT_ADD for DEVICE_READY");
	ctl_rx_post();
	ctl_tx(1, VCON_CTL_PORT_READY, 1);
	if (!ctl_expect(1, VCON_CTL_CONSOLE_PORT, 1))
		errx(1, "no CONSOLE_PORT for the console's PORT_READY");
	ctl_tx(1, VCON_CTL_PORT_OPEN, 1);	/* hvc's, once it is up */
	reg_write(R_INT_ACK, INT_VRING);
	cons_len = 0;
}

static void
test_console(void)
{
	char		buf[8];
	uint32_t	id, len;
	int		peer;

	/* A VM with no bus: the console port alone. */
	tally_check(vcon_start(&vm, -1, -1, -1, 0) == 0,
	    "console: -1 is a VM with no bus");
	vmm_halt = 0;
	driver_up();
	ctl_rx_post();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	tally_check(ctl_expect(1, VCON_CTL_PORT_ADD, 1) && used_idx(2) == 1,
	    "console: with no bus, DEVICE_READY adds the console port alone");
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	tally_check(used_idx(2) == 1 && !WEDGED,
	    "console: with no bus, port 0's PORT_READY gets no answer");
	ctl_tx(1, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(1, VCON_CTL_CONSOLE_PORT, 1),
	    "console: its PORT_READY is answered with CONSOLE_PORT, hvc0");
	ctl_rx_post();
	ctl_tx(1, VCON_CTL_PORT_OPEN, 1);
	tally_check(used_idx(2) == 2 && !WEDGED,
	    "console: hvc's PORT_OPEN is taken and needs no answer");
	reg_write(R_INT_ACK, INT_VRING);

	cons_len = 0;
	cons_one(0, "[    0.000000] L");
	tally_check(used_idx(CONS_TXQ) == 1 && cons_len == 16 &&
	    memcmp(cons_out, "[    0.000000] L", 16) == 0,
	    "console: a 16-byte chain goes to serial_write whole, in the exit");
	used_elem(CONS_TXQ, 0, &id, &len);
	tally_check(id == 0 && len == 0 && (reg_read(R_INT_STATUS) & INT_VRING),
	    "console: the chain comes back, nothing written, interrupt raised");
	cons_one(1, "inux\r\n");
	tally_check(used_idx(CONS_TXQ) == 2 && cons_len == 22 &&
	    memcmp(cons_out + 16, "inux\r\n", 6) == 0,
	    "console: the next chain follows, CR and all (serial.c drops it)");
	memcpy(gpa(CONS_BUF + 128), "ab", 2);
	memcpy(gpa(CONS_BUF + 192), "cd", 2);
	desc_set(CONS_TXQ, 2, CONS_BUF + 128, 2, DESC_F_NEXT, 3);
	desc_set(CONS_TXQ, 3, CONS_BUF + 192, 2, 0, 0);
	avail_push(CONS_TXQ, 2);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(used_idx(CONS_TXQ) == 3 && cons_len == 26 &&
	    memcmp(cons_out + 22, "abcd", 4) == 0,
	    "console: a chain of two descriptors goes out in order");
	reg_write(R_QUEUE_NOTIFY, 4);
	tally_check(!WEDGED && used_idx(4) == 0,
	    "console: its rx queue is never served, a kick there is ignored");
	tally_check(vmm_halt == 0 && !WEDGED, "console: nothing halted");

	/* The ring is hostile: a liar sends nothing and halts the guest. */
	cons_init();
	vmm_halt = 0;
	memcpy(gpa(CONS_BUF), "no", 2);
	desc_set(CONS_TXQ, 0, CONS_BUF, 2, DESC_F_WRITE, 0);
	avail_push(CONS_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && cons_len == 0,
	    "console: a writable descriptor is hostile, nothing printed");
	cons_init();
	vmm_halt = 0;
	desc_set(CONS_TXQ, 0, RAM_SIZE - 1, 2, 0, 0);
	avail_push(CONS_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && cons_len == 0,
	    "console: a descriptor across RAM's end is hostile, no byte");
	cons_init();
	vmm_halt = 0;
	memcpy(gpa(CONS_BUF), "xy", 2);
	desc_set(CONS_TXQ, 0, CONS_BUF, 1, DESC_F_NEXT, 1);
	desc_set(CONS_TXQ, 1, RAM_SIZE + 0x1000, 1, 0, 0);
	avail_push(CONS_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && cons_len == 0,
	    "console: a chain whose second descriptor lies prints no byte");
	cons_init();
	vmm_halt = 0;
	desc_set(CONS_TXQ, 0, CONS_BUF, 1, DESC_F_NEXT, 0);
	avail_push(CONS_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && cons_len == 0,
	    "console: a chain that loops is hostile");
	cons_init();
	vmm_halt = 0;
	st16(Q_AVAIL(CONS_TXQ) + VRING_AVAIL_IDX, (uint16_t)(QNUM + 1));
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && cons_len == 0,
	    "console: an avail index jump is hostile");
	dev_stop();

	/*
	 * With a bus, the two ports apart: the console's bytes never reach
	 * the peer, the bus's never the log, and hvc's PORT_OPEN on port 1
	 * moves no gate of port 0's.
	 */
	peer = session_open();
	ctl_rx_post();
	ctl_tx(1, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(1, VCON_CTL_CONSOLE_PORT, 1),
	    "console: with a bus, port 1 is still the console");
	ctl_tx(1, VCON_CTL_PORT_OPEN, 0);
	cons_len = 0;
	cons_one(0, "log");
	tx_one(0, "bus");
	tally_check(cons_len == 3 && memcmp(cons_out, "log", 3) == 0 &&
	    peer_recv(peer, buf, 3) && memcmp(buf, "bus", 3) == 0,
	    "console: the log goes to serial_write, the bus to the peer");
	peer_send(peer, "in", 2);
	rx_post(1);
	tally_check(rx_collect((uint8_t *)buf, 2) && memcmp(buf, "in", 2) == 0,
	    "console: port 1's PORT_OPEN 0 leaves the bus's gate open");
	tally_check(!WEDGED, "console: the bus and the console share a device");
	dev_stop();
}

/*
 * What one console notify may cost is bounded by the device, not by
 * the guest: a page of bytes framed, however long its descriptors and
 * however many chains it posts, and bytes the log filters out (NULs)
 * count the same.
 */
static void
test_console_bounds(void)
{
	struct timespec	t0, t1;
	uint16_t	i;
	long		ms;

	tally_check(vcon_start(&vm, -1, -1, -1, 0) == 0,
	    "console bounds: a VM with no bus");
	cons_init();
	vmm_halt = 0;
	memset(gpa(RAM_SIZE / 2), 0, RAM_SIZE / 2);
	desc_set(CONS_TXQ, 0, RAM_SIZE / 2, RAM_SIZE / 2, 0, 0);
	cons_total = 0;
	cons_calls = 0;
	avail_push(CONS_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	tally_check(used_idx(CONS_TXQ) == 1 && cons_calls == 1 &&
	    cons_total == VCON_CONS_MAX && !WEDGED,
	    "console bounds: half of RAM of NULs in one descriptor: taken "
	    "whole, a page of it written");

	/* Every slot of the ring the same chain of QNUM such descriptors. */
	cons_init();
	vmm_halt = 0;
	for (i = 0; i < QNUM; i++)
		desc_set(CONS_TXQ, i, RAM_SIZE / 2, RAM_SIZE / 2,
		    i + 1 < QNUM ? DESC_F_NEXT : 0, (uint16_t)(i + 1));
	cons_total = 0;
	cons_calls = 0;
	for (i = 0; i < QNUM; i++)
		avail_push(CONS_TXQ, 0);
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	tally_check(used_idx(CONS_TXQ) == QNUM && cons_calls == 1 &&
	    cons_total == VCON_CONS_MAX && !WEDGED && ms < 1000,
	    "console bounds: a full ring of the longest chains is one notify, "
	    "a page written, under a second");
	tally_check(vmm_halt == 0, "console bounds: nothing halted");
	dev_stop();
}

/* The vcpu's console notify, on a thread of its own. */
static void *
cons_kick(void *arg)
{
	(void)arg;
	reg_write(R_QUEUE_NOTIFY, CONS_TXQ);
	return (NULL);
}

/*
 * A stdout that stalls stalls the vcpu that wrote to the console, as
 * the UART's would, and nothing else: the bus still moves both ways
 * and the peer's hang-up still ends the guest.  The chain is back
 * before its bytes are written; they are written once stdout moves.
 */
static void
test_console_stall(void)
{
	pthread_t	t;
	char		buf[8];
	int		peer;

	peer = session_open();
	if (pipe(cons_stall) != 0)
		err(1, "pipe");
	cons_len = 0;
	memcpy(gpa(CONS_BUF), "stall\n", 6);
	desc_set(CONS_TXQ, 0, CONS_BUF, 6, 0, 0);
	avail_push(CONS_TXQ, 0);
	if (pthread_create(&t, NULL, cons_kick, NULL) != 0)
		errx(1, "pthread_create");
	tally_check(wait_used(CONS_TXQ, 1) && cons_len == 0,
	    "console stalled: the chain is back, its bytes not yet written");
	peer_send(peer, "in", 2);
	rx_post(1);
	tally_check(rx_collect((uint8_t *)buf, 2) && memcmp(buf, "in", 2) == 0,
	    "console stalled: the bus still delivers to the guest");
	tx_one(0, "out");
	tally_check(peer_recv(peer, buf, 3) && memcmp(buf, "out", 3) == 0,
	    "console stalled: the bus still delivers to the peer");
	(void)close(peer);
	peer_fd = -1;
	tally_check(wait_halt(VMM_HALT_PEER),
	    "console stalled: the peer's hang-up still ends the guest");
	if (write(cons_stall[1], "x", 1) != 1)
		err(1, "write");
	(void)pthread_join(t, NULL);
	(void)close(cons_stall[0]);
	(void)close(cons_stall[1]);
	cons_stall[0] = cons_stall[1] = -1;
	tally_check(cons_len == 6 && memcmp(cons_out, "stall\n", 6) == 0,
	    "console stalled: its bytes are written once stdout moves");
	dev_stop();
}

/* The unplugged serial line: the peer left, bytes vanish, chains return. */
static void
test_unplugged(void)
{
	int	peer;

	peer = session_open();
	(void)close(peer);
	peer_fd = -1;
	tx_one(0, "gone");
	tally_check(used_idx(1) == 1 && !WEDGED,
	    "tx: a dead peer takes the bytes, the chain returns");
	tally_check(wait_halt(VMM_HALT_PEER),
	    "wire: the dead peer halts the guest");
	tx_one(1, "void");
	tally_check(wait_used(1, 2) && !WEDGED,
	    "tx: after the peer is gone chains return and bytes vanish");
	dev_stop();
}

/* --- cases: the window and the geometry ---------------------------------- */

static void
test_window(void)
{
	uint8_t	data[8];

	dev_start();
	memset(data, 0xaa, sizeof(data));
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE - 4, 4, data, 0) == 0 &&
	    vcon_mmio(&vm, VCON_MMIO_BASE + VCON_MMIO_SIZE, 4, data, 0) == 0 &&
	    vcon_mmio(&vm, 0, 4, data, 1) == 0,
	    "window: addresses outside it are not ours");
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE + R_MAGIC, 1, data, 0) == 1 &&
	    data[0] == 0 && data[1] == 0xaa,
	    "window: a 1-byte read is ours and reads zero, no more");
	memset(data, 0xaa, sizeof(data));
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE + R_MAGIC, 2, data, 0) == 1 &&
	    data[0] == 0 && data[1] == 0 && data[2] == 0xaa,
	    "window: a 2-byte read is ours and reads zero");
	memset(data, 0xaa, sizeof(data));
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE + R_MAGIC, 8, data, 0) == 1 &&
	    data[7] == 0, "window: an 8-byte read is ours and reads zero");
	driver_init();
	memset(data, 0, sizeof(data));
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE + R_STATUS, 1, data,
	    1) == 1 &&
	    reg_read(R_STATUS) == STATUS_LIVE,
	    "window: a 1-byte write is ours and changes nothing");
	reg_write(R_CONFIG, 0xffffffff);
	reg_write(R_QUEUE_NOTIFY, 5);
	reg_write(R_QUEUE_SEL, 9);
	reg_write(R_QUEUE_NUM, 3);
	reg_write(R_QUEUE_DESC_LO, 1);
	reg_write(R_QUEUE_READY, 1);
	tally_check(reg_read(R_CONFIG) == 0 && reg_read(R_QUEUE_READY) == 0 &&
	    reg_read(R_STATUS) == STATUS_LIVE,
	    "window: config writes, a notify and geometry on a queue we lack "
	    "do nothing");
	tally_check(vcon_mmio(&vm, VCON_MMIO_BASE + R_STATUS, 4, data,
	    1) == 1 &&
	    reg_read(R_STATUS) == 0, "window: a 4-byte write of 0 resets");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_READY) == 0 && reg_read(R_INT_STATUS) == 0,
	    "reset: queues not ready, no interrupt pending");
	dev_stop();
}

/* Every geometry register, poked while the queue is live: ignored. */
static void
test_live_geometry(void)
{
	static const struct {
		uint64_t	 reg;
		const char	*name;
	} regs[] = {
		{ R_QUEUE_NUM, "geometry: NUM on a live queue is ignored" },
		{ R_QUEUE_DESC_LO, "geometry: DESC low on a live queue" },
		{ R_QUEUE_DESC_HI, "geometry: DESC high on a live queue" },
		{ R_QUEUE_DRV_LO, "geometry: AVAIL low on a live queue" },
		{ R_QUEUE_DRV_HI, "geometry: AVAIL high on a live queue" },
		{ R_QUEUE_DEV_LO, "geometry: USED low on a live queue" },
		{ R_QUEUE_DEV_HI, "geometry: USED high on a live queue" },
	};
	uint8_t	buf[4];
	size_t	i;
	int	peer;

	peer = session_open();
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		reg_write(R_QUEUE_SEL, 1);
		reg_write((uint64_t)regs[i].reg, 0xdead0001);
		tx_one((uint16_t)i, "live");
		tally_check(used_idx(1) == i + 1 && !WEDGED &&
		    peer_recv(peer, buf, 4) && memcmp(buf, "live", 4) == 0,
		    "%s", regs[i].name);
	}

	/* READY 0 stops service; READY 1 re-checks what is stored. */
	reg_write(R_QUEUE_SEL, 1);
	reg_write(R_QUEUE_READY, 0);
	tx_one(10, "off");
	tally_check(used_idx(1) == i && !WEDGED,
	    "geometry: READY 0 on a live queue stops service");
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx(1) == i + 1 && peer_recv(peer, buf, 3) &&
	    memcmp(buf, "off", 3) == 0,
	    "geometry: READY 1 again re-validates and serves the backlog");
	reg_write(R_QUEUE_READY, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL(1) + 1);
	reg_write(R_QUEUE_READY, 1);
	tally_check(reg_read(R_QUEUE_READY) == 0 && WEDGED &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "geometry: READY 1 with bad geometry stored is hostile");
	dev_stop();
}

/* --- cases: the hostile guest ------------------------------------------- */

static void
test_hostile_geometry(void)
{
	static const struct {
		uint32_t	 num;
		uint64_t	 desc, avail, used;
		const char	*name;
	} bad[] = {
		{ 0, Q_DESC(0), Q_AVAIL(0), Q_USED(0),
		    "hostile: queue size 0" },
		{ 48, Q_DESC(0), Q_AVAIL(0), Q_USED(0),
		    "hostile: queue size not a power of two" },
		{ 128, Q_DESC(0), Q_AVAIL(0), Q_USED(0),
		    "hostile: queue size above the maximum" },
		{ QNUM, Q_DESC(0) + 8, Q_AVAIL(0), Q_USED(0),
		    "hostile: descriptor table misaligned" },
		{ QNUM, Q_DESC(0), Q_AVAIL(0) + 1, Q_USED(0),
		    "hostile: avail ring misaligned" },
		{ QNUM, Q_DESC(0), Q_AVAIL(0), Q_USED(0) + 2,
		    "hostile: used ring misaligned" },
		{ QNUM, RAM_SIZE - 16, Q_AVAIL(0), Q_USED(0),
		    "hostile: descriptor table runs past RAM" },
		{ QNUM, Q_DESC(0), RAM_SIZE - 2, Q_USED(0),
		    "hostile: avail ring runs past RAM" },
		{ QNUM, Q_DESC(0), Q_AVAIL(0), RAM_SIZE - 4,
		    "hostile: used ring runs past RAM" },
		{ QNUM, 1ULL << 40, Q_AVAIL(0), Q_USED(0),
		    "hostile: descriptor table beyond the address space" },
		{ QNUM, ~0ULL << 4, Q_AVAIL(0), Q_USED(0),
		    "hostile: descriptor table wrapping the address space" },
		{ QNUM, Q_DESC(0), ~0ULL - 5, Q_USED(0),
		    "hostile: avail ring wrapping the address space" },
		{ QNUM, Q_DESC(0), Q_AVAIL(0), ~0ULL - 3,
		    "hostile: used ring wrapping the address space" },
	};
	size_t	i;

	dev_start();
	/* NEEDS_RESET is the device's bit: the driver cannot set it. */
	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK | VIRTIO_S_NEEDS_RESET);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) == 0,
	    "hostile: the driver cannot set NEEDS_RESET on itself");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
		vmm_halt = 0;
		tally_check(queue_setup(0, bad[i].num, bad[i].desc,
		    bad[i].avail,
		    bad[i].used) == 0 && WEDGED &&
		    vmm_halt == VMM_HALT_HOSTILE, "%s", bad[i].name);
	}
	dev_stop();
}

static void
test_hostile_rx(void)
{
	static const struct {
		uint64_t	 addr;
		uint32_t	 len;
		uint16_t	 flags, next, head;
		size_t		 nsend;
		const char	*name;
	} bad[] = {
		{ RAM_SIZE + 0x1000, RXBUF, DESC_F_WRITE, 0, 0, 1,
		    "hostile: rx buffer past RAM" },
		{ RAM_SIZE - 4, RXBUF, DESC_F_WRITE, 0, 0, 8,
		    "hostile: rx buffer straddling the end of RAM, no write" },
		{ UINT64_MAX - 1, RXBUF, DESC_F_WRITE, 0, 0, 8,
		    "hostile: rx buffer wrapping the address space" },
		{ RX_BUF(0), 0, DESC_F_WRITE | DESC_F_NEXT, 0, 0, 1,
		    "hostile: looping rx chain" },
		{ RX_BUF(0), RXBUF, 0, 0, 0, 1,
		    "hostile: read-only rx descriptor" },
		{ RX_BUF(0), RXBUF, DESC_F_WRITE, 0, QNUM, 1,
		    "hostile: rx chain head beyond the table" },
		{ RX_BUF(0), 1, DESC_F_WRITE | DESC_F_NEXT, QNUM, 0, 2,
		    "hostile: rx chain running off the table" },
	};
	static const uint8_t	eight[8] = "eightbyt";
	uint8_t			got[8];
	size_t			i;
	int			peer;

	peer = session_open();
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		driver_init();
		vmm_halt = 0;
		desc_set(0, 0, bad[i].addr, bad[i].len, bad[i].flags,
		    bad[i].next);
		avail_push(0, bad[i].head);
		reg_write(R_QUEUE_NOTIFY, 0);
		peer_send(peer, eight, bad[i].nsend);
		tally_check(wait_wedged() && vmm_halt == VMM_HALT_HOSTILE,
		    "%s", bad[i].name);
		/*
		 * Nothing was delivered to the liar, and nothing was
		 * lost either: after a reset an honest ring gets it all.
		 */
		driver_init();
		rx_post(1);
		tally_check(rx_collect(got, bad[i].nsend) &&
		    memcmp(got, eight, bad[i].nsend) == 0,
		    "hostile: the bytes the liar never got survive its reset");
	}

	/* Wedged means wedged: DRIVER_OK again does not revive it. */
	driver_init();
	desc_set(0, 0, RX_BUF(0), RXBUF, 0, 0);
	avail_push(0, 0);
	reg_write(R_QUEUE_NOTIFY, 0);
	peer_send(peer, eight, 1);
	if (!wait_wedged())
		errx(1, "could not wedge for the persistence checks");
	reg_write(R_STATUS, STATUS_LIVE);
	tally_check(WEDGED, "hostile: NEEDS_RESET survives a status rewrite");
	tx_one(0, "no");
	tally_check(used_idx(1) == 0,
	    "hostile: a wedged device returns no chains");
	reg_write(R_STATUS, 0);
	tally_check(reg_read(R_STATUS) == 0, "hostile: only reset clears it");
	dev_stop();
}

/* Each hostile tx chain wedges, and sends nothing: "ok" comes next. */
static void
test_hostile_tx(void)
{
	static const struct {
		uint64_t	 addr;
		uint32_t	 len;
		uint16_t	 flags, next;
		const char	*name;
	} bad[] = {
		{ TX_BUF, 2, DESC_F_WRITE, 0,
		    "hostile: writable tx descriptor" },
		{ RAM_SIZE - 1, 2, 0, 0,
		    "hostile: tx buffer past RAM" },
		{ UINT64_MAX - 1, 4, 0, 0,
		    "hostile: tx buffer wrapping the address space" },
		{ TX_BUF, 1, DESC_F_NEXT, QNUM,
		    "hostile: tx chain running off the table" },
		{ TX_BUF, UINT32_MAX, 0, 0,
		    "hostile: tx length overflowing RAM" },
		{ TX_BUF, 0, DESC_F_NEXT, 0,
		    "hostile: looping tx chain" },
	};
	uint8_t	buf[2];
	size_t	i;
	int	peer;

	peer = session_open();
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		driver_init();
		vmm_halt = 0;
		desc_set(1, 0, bad[i].addr, bad[i].len, bad[i].flags,
		    bad[i].next);
		avail_push(1, 0);
		reg_write(R_QUEUE_NOTIFY, 1);
		tally_check(WEDGED && used_idx(1) == 0 &&
		    vmm_halt == VMM_HALT_HOSTILE, "%s", bad[i].name);
		driver_init();
		tx_one(0, "ok");
		tally_check(peer_recv(peer, buf, 2) && memcmp(buf, "ok",
		    2) == 0,
		    "hostile: nothing of the hostile chain reached the peer");
	}
	dev_stop();
}

/* The avail index: too far ahead, or behind what was served. */
static void
test_hostile_tx_idx(void)
{
	uint8_t	buf[2];
	int	peer;

	peer = session_open();
	vmm_halt = 0;
	st16(Q_AVAIL(1) + VRING_AVAIL_IDX, (uint16_t)(QNUM + 1));
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "hostile: avail index jump wedges the device");
	driver_init();
	vmm_halt = 0;
	tx_one(0, "1");
	tx_one(1, "2");
	tx_one(2, "3");
	tally_check(used_idx(1) == 3 && peer_recv(peer, buf, 1) &&
	    peer_recv(peer, buf, 1) && peer_recv(peer, buf, 1),
	    "hostile: three chains served before the index goes backwards");
	st16(Q_AVAIL(1) + VRING_AVAIL_IDX, 1);
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx(1) == 3,
	    "hostile: avail index behind the served chains wedges");
	dev_stop();
}

/* A FENCE or FENCE_SIGNALED of the device's timeline. */
static void
fence_msg_vcon(struct vgw_fence *f, uint32_t type)
{
	memset(f, 0, sizeof(*f));
	f->hdr.type = type;
	f->hdr.len = sizeof(*f);
	f->hdr.seq = 1;
	f->ctx = 1;
	f->fence = 1;
}

/* --- cases: the gfx VM's trunk, port 2 (-W) ---------------------------- */

#define TRK_RXQ		6		/* port 2: host to guest */
#define TRK_TXQ		7		/* port 2: guest to host */
#define TRK_RXBUF(i)	(0xb0000ULL + (uint64_t)(i) * RXBUF)
#define TRK_NBUF	16		/* rx buffers posted: four records */
#define TRK_TXBUF	0xc0000ULL

static uint16_t		trk_post;	/* next trunk rx buffer to post */
static uint16_t		trk_used;	/* trunk rx used elements consumed */
static uint16_t		trk_tx;		/* trunk tx chains sent */

/*
 * A gfx VM's device: the control socket a SEQPACKET pair, the monitor's
 * end returned; the bus as given, -1 for none.
 */
static int
trunk_start(int bus)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (vcon_start(&vm, bus, sv[1], -1, 0) != 0)
		errx(1, "vcon_start -W");
	vmm_halt = 0;
	trk_post = trk_used = trk_tx = 0;
	return (sv[0]);
}

/* The driver's probe with port 2's queues too. */
static void
trunk_driver_up(void)
{
	int	i;

	negotiate(VCON_F_MULTIPORT, VF_VERSION_1);
	for (i = 0; i < VCON_NQUEUES_TRUNK; i++)
		(void)queue_setup(i, QNUM, Q_DESC(i), Q_AVAIL(i), Q_USED(i));
	reg_write(R_STATUS, STATUS_LIVE);
}

static void
trk_rx_post(uint16_t count)
{
	uint16_t	i;

	for (i = 0; i < count; i++) {
		desc_set(TRK_RXQ, trk_post, TRK_RXBUF(trk_post % TRK_NBUF),
		    RXBUF, DESC_F_WRITE, 0);
		avail_push(TRK_RXQ, trk_post);
		trk_post = (uint16_t)((trk_post + 1) % QNUM);
	}
	reg_write(R_QUEUE_NOTIFY, TRK_RXQ);
}

/* want bytes of the trunk's stream into out, buffers given back. */
static int
trk_collect(uint8_t *out, size_t want)
{
	size_t		got = 0;
	uint32_t	id, len;
	int		i;

	for (i = 0; got < want && i < WAIT_MS; i++) {
		if (used_idx(TRK_RXQ) == trk_used) {
			(void)poll(NULL, 0, 1);
			continue;
		}
		used_elem(TRK_RXQ, trk_used, &id, &len);
		if (id >= QNUM || len > RXBUF || got + len > want)
			return (0);
		memcpy(out + got, gpa(TRK_RXBUF(id % TRK_NBUF)), len);
		got += len;
		trk_used++;
		trk_rx_post(1);
	}
	return (got == want);
}

/* The gfx VM writes bytes on the trunk, one chain. */
static void
trk_write(const void *p, uint32_t len)
{
	uint16_t	i = (uint16_t)(trk_tx % QNUM);

	memcpy(gpa(TRK_TXBUF), p, len);
	desc_set(TRK_TXQ, i, TRK_TXBUF, len, 0, 0);
	avail_push(TRK_TXQ, i);
	trk_tx++;
	reg_write(R_QUEUE_NOTIFY, TRK_TXQ);
}

/* The monitor's ADD of slot with the VMM's end of a port pair. */
static int
trk_add(int mon, uint32_t slot)
{
	struct vgt_ctl	rec;
	int		sv[2];

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH, sv) != 0)
		err(1, "net_rights_pair");
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = slot;
	rec.ram = 1ULL << 30;
	if (vgt_ctl_send(mon, &rec, sv[0], -1) != 0)
		err(1, "vgt_ctl_send");
	(void)close(sv[0]);
	return (sv[1]);
}

static void
test_trunk(void)
{
	uint8_t			buf[sizeof(struct vgt_hdr) + VGT_MSG_MAX];
	uint8_t			piece[sizeof(struct vgw_submit) +
				    VGW_PIECE_MAX];
	struct vgw_submit	s;
	struct vgw_fence	f, g;
	struct vgt_hdr		h;
	struct vgt_add		a;
	int			sv[2], mon, c, peer;
	size_t			i;

	/* -W must be the monitor's control socket. */
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vcon_start(&vm, -1, sv[1], -1, 0) == -1,
	    "trunk: a stream socket is no control socket for -W");
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* No bus: the console and the trunk, port 2 last. */
	mon = trunk_start(-1);
	tally_check(reg_read(R_CONFIG + VCON_CFG_MAX_PORTS) == 3,
	    "trunk: config says three ports");
	reg_write(R_QUEUE_SEL, TRK_TXQ);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "trunk: port 2's queues exist");
	reg_write(R_QUEUE_SEL, TRK_TXQ + 1);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == 0, "trunk: no ninth queue");
	trunk_driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	ctl_rx_post();
	tally_check(ctl_expect(1, VCON_CTL_PORT_ADD, 1) &&
	    ctl_expect(2, VCON_CTL_PORT_ADD, 1),
	    "trunk: DEVICE_READY adds the console, then port 2");
	ctl_rx_post();
	ctl_tx(1, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(1, VCON_CTL_CONSOLE_PORT, 1),
	    "trunk: the console is still the console");
	ctl_rx_post();
	ctl_tx(2, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(2, VCON_CTL_PORT_OPEN, 1),
	    "trunk: port 2 opened by the host, never made a console");

	/* Until the agent's PORT_OPEN, nothing reaches the gfx VM. */
	trk_rx_post(TRK_NBUF);
	c = trk_add(mon, 1);
	(void)poll(NULL, 0, 100);
	tally_check(used_idx(TRK_RXQ) == 0,
	    "trunk: before the agent's PORT_OPEN for port 2 nothing goes");
	ctl_tx(2, VCON_CTL_PORT_OPEN, 1);
	tally_check(trk_collect(buf, sizeof(h) + sizeof(a)),
	    "trunk: the agent's PORT_OPEN lets the ADD through");
	memcpy(&h, buf, sizeof(h));
	memcpy(&a, buf + sizeof(h), sizeof(a));
	tally_check(h.word == VGT_WORD(VGT_CHAN_TRUNK, 0) &&
	    vgt_check((uint8_t *)&a, sizeof(a)) == VGT_ADD && a.slot == 1,
	    "trunk: the ADD of slot 1, tag 0");

	/* A client's FENCE, and a whole SUBMIT piece across the chains. */
	fence_msg_vcon(&f, VGW_FENCE);
	if (send(c, &f, sizeof(f), 0) != sizeof(f))
		err(1, "send");
	tally_check(trk_collect(buf, sizeof(h) + sizeof(f)) &&
	    memcmp(buf + sizeof(h), &f, sizeof(f)) == 0,
	    "trunk: a client's FENCE reaches the gfx VM");
	memset(&s, 0, sizeof(s));
	s.hdr.type = VGW_SUBMIT;
	s.hdr.len = sizeof(piece);
	s.ctx = 1;
	s.total = VGW_PIECE_MAX;
	s.size = VGW_PIECE_MAX;
	memcpy(piece, &s, sizeof(s));
	for (i = sizeof(s); i < sizeof(piece); i++)
		piece[i] = (uint8_t)(i * 13);
	if (send(c, piece, sizeof(piece), 0) != sizeof(piece))
		err(1, "send");
	tally_check(trk_collect(buf, sizeof(h) + sizeof(piece)) &&
	    memcmp(buf + sizeof(h), piece, sizeof(piece)) == 0,
	    "trunk: a 32 KiB piece reaches the gfx VM whole, over nine "
	    "chains");

	/* The gfx VM's answer, to the client. */
	fence_msg_vcon(&f, VGW_FENCE_SIGNALED);
	h.word = VGT_WORD(VGT_CHAN_WIRE, 0);
	h.len = sizeof(f);
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), &f, sizeof(f));
	trk_write(buf, sizeof(h) + sizeof(f));
	tally_check(peer_recv(c, &g, sizeof(g)) && memcmp(&f, &g,
	    sizeof(f)) == 0,
	    "trunk: the gfx VM's FENCE_SIGNALED reaches the client");

	/*
	 * END on an idle trunk, its port in the io thread's poll: the
	 * client sees its hang-up at once, not at the next event.
	 */
	{
		struct pollfd	p = { c, POLLIN, 0 };
		struct vgt_end	e;

		memset(&e, 0, sizeof(e));
		e.hdr.type = VGT_END;
		e.hdr.len = sizeof(e);
		h.word = VGT_WORD(VGT_CHAN_TRUNK, 0);
		h.len = sizeof(e);
		memcpy(buf, &h, sizeof(h));
		memcpy(buf + sizeof(h), &e, sizeof(e));
		(void)poll(NULL, 0, 50);	/* the io thread asleep */
		trk_write(buf, sizeof(h) + sizeof(e));
		tally_check(poll(&p, 1, 1000) == 1 &&
		    (p.revents & POLLHUP) != 0 && vmm_halt == 0,
		    "trunk: the agent's END on an idle trunk hangs its "
		    "client up at once");
	}

	/* A header it cannot trust halts the gfx VM. */
	h.len = 0;
	trk_write(&h, sizeof(h));
	tally_check(vmm_halt == VMM_HALT_HOSTILE,
	    "trunk: a length of 0 halts the gfx VM as hostile");
	dev_stop();
	(void)close(c);
	(void)close(mon);

	/* A reset that cuts a record halts it too. */
	mon = trunk_start(-1);
	trunk_driver_up();
	h.len = sizeof(f);
	trk_write(&h, 4);
	reg_write(R_STATUS, 0);
	tally_check(vmm_halt == VMM_HALT_HOSTILE,
	    "trunk: a reset that cuts a record halts the gfx VM");
	dev_stop();
	(void)close(mon);

	/* With a bus: ports 0 and 1 as before, port 2 after. */
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	mon = trunk_start(sv[1]);
	peer = sv[0];
	trunk_driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	ctl_rx_post();
	ctl_rx_post();
	tally_check(ctl_expect(0, VCON_CTL_PORT_ADD, 1) &&
	    ctl_expect(1, VCON_CTL_PORT_ADD, 1) &&
	    ctl_expect(2, VCON_CTL_PORT_ADD, 1),
	    "trunk: with a bus, ports 0, 1 and 2 in order");
	ctl_rx_post();
	ctl_tx(0, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(0, VCON_CTL_PORT_OPEN, 1),
	    "trunk: the bus opened as before");
	ctl_tx(0, VCON_CTL_PORT_OPEN, 1);
	rx_post(4);
	peer_send(peer, "bus", 3);
	tally_check(rx_collect(buf, 3) && memcmp(buf, "bus", 3) == 0,
	    "trunk: the bus carries its bytes beside the trunk");
	dev_stop();
	(void)close(peer);
	(void)close(mon);
}

/*
 * A session VM's quiesce, port 2 (-Q): a SEQPACKET pair, never beside
 * -W; the port added after the console, opened by the host only while
 * the monitor's end is there; the monitor's message reaches the guest
 * and the guest's the monitor, each whole; the monitor gone, the port
 * closed to the guest.
 */
static void
test_quiesce(void)
{
	uint8_t	m[16], g[16], got[16];
	int	sv[2], tv[2], mon, i;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vcon_start(&vm, -1, -1, sv[1], 0) == -1,
	    "quiesce: a stream socket is no quiesce socket for -Q");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, tv) != 0)
		err(1, "socketpair");
	tally_check(vcon_start(&vm, -1, tv[1], sv[1], 0) == -1,
	    "quiesce: -Q never beside -W");
	(void)close(tv[0]);
	(void)close(tv[1]);

	if (vcon_start(&vm, -1, -1, sv[1], 0) != 0)
		errx(1, "vcon_start -Q");
	mon = sv[0];
	vmm_halt = 0;
	trk_post = trk_used = trk_tx = 0;
	tally_check(reg_read(R_CONFIG + VCON_CFG_MAX_PORTS) == 3,
	    "quiesce: config says three ports");
	trunk_driver_up();
	ctl_rx_post();
	ctl_tx(VCON_CTL_BAD_ID, VCON_CTL_DEVICE_READY, 1);
	ctl_rx_post();
	tally_check(ctl_expect(1, VCON_CTL_PORT_ADD, 1) &&
	    ctl_expect(2, VCON_CTL_PORT_ADD, 1),
	    "quiesce: DEVICE_READY adds the console, then port 2");
	ctl_rx_post();
	ctl_tx(2, VCON_CTL_PORT_READY, 1);
	tally_check(ctl_expect(2, VCON_CTL_PORT_OPEN, 1),
	    "quiesce: port 2 opened by the host");
	ctl_tx(2, VCON_CTL_PORT_OPEN, 1);
	reg_write(R_INT_ACK, INT_VRING);

	for (i = 0; i < 16; i++) {
		m[i] = (uint8_t)(0xa0 + i);
		g[i] = (uint8_t)(0x30 + i);
	}
	trk_rx_post(4);
	tally_check(send(mon, m, sizeof(m), 0) == (ssize_t)sizeof(m) &&
	    trk_collect(got, sizeof(got)) && memcmp(got, m, sizeof(m)) == 0,
	    "quiesce: the monitor's message reaches the guest whole");
	trk_write(g, sizeof(g));
	tally_check(peer_recv(mon, got, sizeof(got)) &&
	    memcmp(got, g, sizeof(g)) == 0,
	    "quiesce: the guest's answer reaches the monitor whole");

	ctl_rx_post();
	(void)close(mon);
	for (i = 0; i < WAIT_MS && used_idx(2) == ctl_used; i++)
		(void)poll(NULL, 0, 1);
	tally_check(ctl_expect(2, VCON_CTL_PORT_OPEN, 0) && vmm_halt == 0,
	    "quiesce: the monitor gone, port 2 closed to the guest, the "
	    "guest running");
	vcon_stop();
}

/* --- main ----------------------------------------------------------------- */

int
main(void)
{
	struct sigaction	 sa;
	uint8_t			*base;
	long			 page;

	tally_plan(223);
	(void)alarm(WATCHDOG_S);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	if (sigaction(SIGSEGV, &sa, NULL) != 0 ||
	    sigaction(SIGBUS, &sa, NULL) != 0 ||
	    sigaction(SIGALRM, &sa, NULL) != 0)
		err(1, "sigaction");

	page = sysconf(_SC_PAGESIZE);
	if (page <= 0)
		err(1, "sysconf");
	base = mmap(NULL, RAM_SIZE + 2 * (size_t)page, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED)
		err(1, "mmap");
	if (mprotect(base + page, RAM_SIZE, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect");
	memset(&vm, 0, sizeof(vm));
	vm.kvm_fd = vm.vm_fd = -1;
	vm.ram = base + page;
	vm.ram_size = RAM_SIZE;

	test_start();
	test_fuse();
	test_probe();
	test_negotiate();
	test_rx();
	test_tx();
	test_tx_parked();
	test_unplugged();
	test_console();
	test_console_bounds();
	test_console_stall();
	test_window();
	test_trunk();
	test_quiesce();
	test_live_geometry();
	test_hostile_geometry();
	test_hostile_rx();
	test_hostile_tx();
	test_hostile_tx_idx();

	tally_check(halts > 0 && vmm_halt != 0,
	    "halt: the recorder saw the halts");
	return (tally_done());
}
