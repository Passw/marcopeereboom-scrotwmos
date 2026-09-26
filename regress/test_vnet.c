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
 * test_vnet — the virtio-mmio network device model, without KVM.
 *
 * The test plays the Linux driver: it lays split virtqueues out in
 * "guest" RAM, drives the register block through vnet_mmio() with the
 * accesses the driver makes -- 32-bit for the control registers, the
 * natural width for the config space -- and stands in for the tap with
 * a SEQPACKET socketpair, which keeps the frame boundaries a real tap
 * has.  The device's end is handed to vnet_start() the way the monitor
 * hands the VMM a tap it opened and routed; our end is the wire.
 *
 * Guest RAM sits between two PROT_NONE guard pages, so a device bug
 * that reaches past it faults the test instead of passing quietly.
 * There is no vcpu: the interrupt line goes to fd -1 and vanishes, the
 * interrupt decision is observed through the InterruptStatus register,
 * and vm_halt() is a recorder.  Every frame on the wire is one record;
 * on the guest side every frame carries the 12-byte virtio_net_hdr the
 * device prepends on rx and strips on tx.
 *
 * Every wait is bounded; the whole run sits under a watchdog, so a
 * device that blocks fails instead of hanging make check.  Positive
 * cases are the driver's real sequence.  Negative cases are the
 * hostile guest: every ring that lies must halt the guest and nothing
 * else.  A dead tap is not hostile -- it is a pulled cable, and the
 * guest must run on.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <linux/sockios.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(1ULL << 20)
#define QNUM		VNET_QUEUE_MAX
#define HDR		VNET_HDR_LEN		/* the virtio_net_hdr */
#define FMAX		VNET_FRAME_MAX
#define MINF		VNET_FRAME_MIN		/* an ethernet header's worth */
#define RXBUF		2048			/* one posted rx buffer, > HDR+FMAX */
#define WAIT_MS		5000			/* io thread latency bound */
#define WATCHDOG_S	120			/* the whole run, or it is a hang */
#define WRAP_CHAINS	65536			/* one trip around a uint16 index */
#define PARK_FRAMES	128			/* <= QNUM: avail cannot overrun the ring */
#define PARK_FLEN	1024			/* big enough that a few fill the tap */
#define SPIN_WINDOW_MS	200			/* an idle wait, measured */
#define SPIN_CPU_MS	20			/* a spin fills the window */
#define DRAIN_QUIET_MS	100			/* a wire this quiet is empty */

/*
 * Guest layout: a 16 KiB block of rings per queue, buffers above.  A
 * 256-entry descriptor table is 4 KiB, so the avail and used rings sit
 * well clear of it, unlike the console's tighter 64-entry layout.
 */
#define Q_STRIDE	0x4000ULL
#define Q_DESC(q)	(0x10000ULL + (uint64_t)(q) * Q_STRIDE)
#define Q_AVAIL(q)	(Q_DESC(q) + 0x2000)
#define Q_USED(q)	(Q_DESC(q) + 0x3000)
#define RX_BUF(i)	(0x20000ULL + (uint64_t)(i) * RXBUF)	/* i < 64 */
#define TX_BUF(i)	(0x60000ULL + (uint64_t)(i) * RXBUF)	/* i < 64 */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static struct vm	vm;
static int		peer_fd = -1;		/* our end of the tap */
static uint16_t		avail_idx[VNET_NQUEUES];
static uint16_t		next_used;		/* rx used elements consumed */
static uint16_t		next_post;		/* next rx buffer slot */

static int		halts;			/* vm_halt() calls */
int			vmm_halt;

/* The VMM core's side of vm_halt(), without KVM: record and count. */
void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
	halts++;
}

/* --- harness -------------------------------------------------------------- */

/* A guard-page hit or the watchdog: die the normal way, loudly. */
static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* The process's CPU time, io thread included, over an idle ms wait. */
static long
cpu_ms_over(int ms)
{
	struct timespec	a, b;

	(void)clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
	(void)poll(NULL, 0, ms);
	(void)clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
	return ((b.tv_sec - a.tv_sec) * 1000 +
	    (b.tv_nsec - a.tv_nsec) / 1000000);
}

/* --- register block, as the driver touches it --------------------------- */

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0, sizeof(data));
	if (vnet_mmio(&vm, VNET_MMIO_BASE + off, 4, data, 0) != 1)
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
	if (vnet_mmio(&vm, VNET_MMIO_BASE + off, 4, data, 1) != 1)
		errx(1, "write 0x%llx: not our window", (unsigned long long)off);
}

/* --- guest memory, as the driver touches it ----------------------------- */

static uint8_t *
gpa(uint64_t addr)
{
	return (vm.ram + addr);
}

static void
st16(uint64_t addr, uint16_t v)
{
	__atomic_store_n((uint16_t *)gpa(addr), v, __ATOMIC_RELEASE);
}

static uint16_t
ld16(uint64_t addr)
{
	return (__atomic_load_n((uint16_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static uint32_t
ld32(uint64_t addr)
{
	return (__atomic_load_n((uint32_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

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

/* --- the driver's setup sequence ----------------------------------------- */

static uint32_t
queue_setup(int q, uint32_t num, uint64_t desc, uint64_t avail, uint64_t used)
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
	memset(gpa(Q_DESC(0)), 0, VNET_NQUEUES * Q_STRIDE);
	for (i = 0; i < VNET_NQUEUES; i++)
		avail_idx[i] = 0;
	next_used = next_post = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, feat_hi);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, feat_lo);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
}

/* The probe: both queues at the sane layout, DRIVER_OK. */
static void
driver_up(void)
{
	int	i;

	negotiate(VNET_F_MAC, VF_VERSION_1);
	for (i = 0; i < VNET_NQUEUES; i++)
		(void)queue_setup(i, QNUM, Q_DESC(i), Q_AVAIL(i), Q_USED(i));
	reg_write(R_STATUS, STATUS_LIVE);
}

/* --- the host peer (the far side of the tap) ----------------------------- */

/* Send one frame; a SEQPACKET write is one record, as a tap is. */
static void
peer_send(int fd, const void *buf, size_t n)
{
	if (write(fd, buf, n) != (ssize_t)n)
		err(1, "peer write");
}

/* Receive one frame; returns its length, 0 on timeout. */
static ssize_t
peer_recv(int fd, void *buf, size_t n)
{
	struct pollfd	pfd;
	ssize_t		nr;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, WAIT_MS) <= 0)
		return (0);
	nr = read(fd, buf, n);
	return (nr > 0 ? nr : 0);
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

/*
 * Read the wire until it has been quiet for a while, or the device hung
 * up; the frames read.
 */
static int
peer_drain(int fd)
{
	static uint8_t	buf[FMAX + 64];
	struct pollfd	pfd;
	int		n = 0;

	pfd.fd = fd;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		if (poll(&pfd, 1, DRAIN_QUIET_MS) <= 0)
			return (n);
		switch (recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) {
		case -1:
			if (errno == EAGAIN)
				continue;
			return (n);
		case 0:
			return (n);	/* the device hung up */
		default:
			n++;
			break;
		}
	}
}

/* --- rx and tx as the driver drives them --------------------------------- */

/* Post one rx buffer of buflen bytes at a fresh slot and kick. */
static uint16_t
rx_post(uint32_t buflen)
{
	uint16_t	slot = next_post;

	desc_set(VNET_RXQ, slot, RX_BUF(slot), buflen, DESC_F_WRITE, 0);
	avail_push(VNET_RXQ, slot);
	next_post = (uint16_t)((next_post + 1) % QNUM);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	return (slot);
}

/*
 * Check that the used rx element next_used holds a frame: the 12-byte
 * header the device built (all zero but num_buffers == 1) followed by
 * the expected bytes.  Advances next_used.
 */
static int
rx_check(const uint8_t *frame, uint32_t flen)
{
	uint8_t		want[HDR];
	uint32_t	id, len;

	if (used_idx(VNET_RXQ) == next_used)
		return (0);
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	if (id >= QNUM || len != HDR + flen)
		return (0);
	memset(want, 0, HDR);
	want[VNET_HDR_NUM_BUFFERS] = 1;
	return (memcmp(gpa(RX_BUF(id)), want, HDR) == 0 &&
	    memcmp(gpa(RX_BUF(id)) + HDR, frame, flen) == 0);
}

/* Send one tx frame the way the driver does: [header][frame] in one chain. */
static void
tx_frame(uint16_t slot, const uint8_t *frame, uint32_t flen)
{
	memset(gpa(TX_BUF(slot)), 0, HDR);
	memcpy(gpa(TX_BUF(slot)) + HDR, frame, flen);
	desc_set(VNET_TXQ, slot, TX_BUF(slot), HDR + flen, 0, 0);
	avail_push(VNET_TXQ, slot);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
}

/* --- sessions ------------------------------------------------------------ */

/*
 * A session the way the launcher makes one: a SEQPACKET socketpair, the
 * device's end handed to vnet_start(), ours kept as the wire.  rcvbuf
 * bounds our end so the park path can be provoked; 0 leaves the default.
 */
static int
dev_start(int rcvbuf)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (rcvbuf > 0 &&
	    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) != 0)
		err(1, "SO_RCVBUF");
	if (vnet_start(&vm, sv[1]) != 0)
		errx(1, "vnet_start");
	vmm_halt = 0;
	peer_fd = sv[0];
	return (sv[0]);
}

static void
dev_stop(void)
{
	vnet_stop();
	if (peer_fd != -1)
		(void)close(peer_fd);
	peer_fd = -1;
}

/* A fresh session with the driver fully up; returns the wire. */
static int
session_open(void)
{
	int	peer;

	peer = dev_start(0);
	driver_up();
	return (peer);
}

/* --- cases: bringing the link up ----------------------------------------- */

static void
test_start(void)
{
	int	pfd[2], sv[2], nul;

	CHECK(vnet_start(&vm, -1) == -1, "start: refuses a negative fd");
	CHECK(vnet_start(&vm, 999) == -1, "start: refuses a closed fd");
	if (pipe(pfd) != 0)
		err(1, "pipe");
	CHECK(vnet_start(&vm, pfd[1]) == -1,
	    "start: refuses a pipe, a tap has frame boundaries");
	(void)close(pfd[0]);
	(void)close(pfd[1]);

	/* A character device is a real tap; /dev/null stands for one. */
	nul = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (nul < 0)
		err(1, "open /dev/null");
	CHECK(vnet_check_fd(nul) == 0, "start: a character device is a tap");
	(void)close(nul);

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	CHECK(vnet_start(&vm, sv[1]) == 0, "start: takes a socketpair end");
	CHECK((fcntl(sv[1], F_GETFL) & O_NONBLOCK) != 0 &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC) != 0,
	    "start: the tap is non-blocking and closed on exec");
	vnet_stop();
	CHECK(fcntl(sv[1], F_GETFD) == -1 && errno == EBADF,
	    "stop: the tap fd is closed");
	vnet_stop();		/* idempotent: a second stop does nothing */
	(void)close(sv[0]);
}

/* --- cases: the register block ------------------------------------------- */

static void
test_probe(void)
{
	uint8_t	mac[8];

	dev_start(0);
	CHECK(reg_read(R_MAGIC) == VMMIO_MAGIC, "probe: magic is \"virt\"");
	CHECK(reg_read(R_VERSION) == VMMIO_VERSION, "probe: version 2");
	CHECK(reg_read(R_DEVICE_ID) == VMMIO_ID_NET, "probe: device id is net");
	CHECK(reg_read(R_VENDOR_ID) != 0, "probe: vendor id set");
	reg_write(R_DEV_FEAT_SEL, 0);
	CHECK(reg_read(R_DEV_FEAT) == VNET_F_MAC,
	    "probe: MAC is the only low feature offered");
	reg_write(R_DEV_FEAT_SEL, 1);
	CHECK(reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "probe: VERSION_1 is the only high feature offered");
	reg_write(R_DEV_FEAT_SEL, 7);
	CHECK(reg_read(R_DEV_FEAT) == 0, "probe: feature words above 1 are 0");
	reg_write(R_QUEUE_SEL, 0);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: rx queue size max");
	reg_write(R_QUEUE_SEL, 1);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: tx queue size max");
	reg_write(R_QUEUE_SEL, 2);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == 0, "probe: no third queue");

	/* The MAC config, byte by byte: locally administered and unicast. */
	memset(mac, 0, sizeof(mac));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC,
	    VNET_CFG_MAC_LEN, mac, 0) == 1 &&
	    (mac[0] & 0x03) == 0x02 &&
	    memcmp(mac, "\x02\x00\x00\x00\x00\x02", VNET_CFG_MAC_LEN) == 0,
	    "probe: config MAC is the exact locally-administered address");
	/* A read straddling the end of the MAC: last two bytes are MAC, the
	 * two past it read zero, in one access. */
	memset(mac, 0xaa, sizeof(mac));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC_LEN - 2,
	    4, mac, 0) == 1 &&
	    mac[0] == 0x00 && mac[1] == 0x02 && mac[2] == 0x00 && mac[3] == 0x00,
	    "probe: a config read across the MAC's end is MAC then zero");
	CHECK(reg_read(R_CONFIG_GEN) == 0, "probe: config generation is zero");
	dev_stop();
}

static void
test_negotiate(void)
{
	dev_start(0);
	negotiate(VNET_F_MAC, VF_VERSION_1);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: FEATURES_OK sticks for MAC + VERSION_1");
	negotiate(0, VF_VERSION_1);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: MAC is optional, VERSION_1 alone is accepted");
	negotiate(VNET_F_MAC | (1U << 2), VF_VERSION_1);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: a low bit we did not offer is refused");
	negotiate(VNET_F_MAC, VF_VERSION_1 | (1U << 1));
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: a high bit we did not offer is refused");
	negotiate(VNET_F_MAC, 0);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused without VERSION_1");

	/* Feature words beyond the two we have must land nowhere. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 2);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_DRV_FEAT_SEL, 0xffffffff);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: a feature selector beyond the words writes nothing");

	driver_up();
	CHECK(reg_read(R_STATUS) == STATUS_LIVE, "probe: DRIVER_OK reads back");
	reg_write(R_QUEUE_SEL, 0);
	CHECK(reg_read(R_QUEUE_READY) == 1, "probe: rx queue ready");
	reg_write(R_QUEUE_SEL, 1);
	CHECK(reg_read(R_QUEUE_READY) == 1, "probe: tx queue ready");

	/* DRIVER_OK without FEATURES_OK is not our driver: no service. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	(void)queue_setup(1, QNUM, Q_DESC(1), Q_AVAIL(1), Q_USED(1));
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_DRIVER_OK);
	tx_frame(0, (const uint8_t *)"negotiate-no-1", MINF);
	CHECK(used_idx(VNET_TXQ) == 0 && !WEDGED,
	    "negotiate: DRIVER_OK without FEATURES_OK serves nothing");
	/* And service starts the moment the full status is set. */
	reg_write(R_STATUS, STATUS_LIVE);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 1 && !WEDGED,
	    "negotiate: service starts with the full status");
	dev_stop();
}

/* --- cases: host to guest ------------------------------------------------ */

static void
test_rx(int peer)
{
	static uint8_t	frame[FMAX];
	uint32_t	i, id, len;

	driver_up();
	for (i = 0; i < FMAX; i++)
		frame[i] = (uint8_t)(i * 5 + 1);

	/* A frame lands, headed, in a posted buffer; the interrupt fires. */
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 64);
	CHECK(wait_used(VNET_RXQ, 1), "rx: used advances when a frame arrives");
	CHECK(rx_check(frame, 64),
	    "rx: the frame lands behind a 12-byte header, used len is the whole");
	CHECK(reg_read(R_INT_STATUS) == INT_VRING,
	    "rx: InterruptStatus reports a used buffer");
	reg_write(R_INT_ACK, INT_VRING);
	CHECK(reg_read(R_INT_STATUS) == 0, "rx: InterruptACK clears it");

	/* NO_INTERRUPT: the frame is delivered, the interrupt suppressed. */
	avail_flags(VNET_RXQ, AVAIL_F_NO_INTERRUPT);
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 100);
	CHECK(wait_used(VNET_RXQ, 2), "rx: delivery with NO_INTERRUPT set");
	CHECK(rx_check(frame, 100) && reg_read(R_INT_STATUS) == 0,
	    "rx: NO_INTERRUPT suppresses the interrupt");
	avail_flags(VNET_RXQ, 0);

	/* A full-size frame, and one across a two-descriptor buffer. */
	(void)rx_post(RXBUF);
	peer_send(peer, frame, FMAX);
	CHECK(wait_used(VNET_RXQ, 3) && rx_check(frame, FMAX),
	    "rx: a full 1526-byte frame is delivered whole");

	desc_set(VNET_RXQ, 20, RX_BUF(20), 40, DESC_F_WRITE | DESC_F_NEXT, 21);
	desc_set(VNET_RXQ, 21, RX_BUF(21), RXBUF, DESC_F_WRITE, 0);
	avail_push(VNET_RXQ, 20);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, 100);
	CHECK(wait_used(VNET_RXQ, 4), "rx: a frame spans a chained buffer");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	CHECK(id == 20 && len == HDR + 100 &&
	    memcmp(gpa(RX_BUF(20)) + HDR, frame, 40 - HDR) == 0 &&
	    memcmp(gpa(RX_BUF(21)), frame + (40 - HDR), 100 - (40 - HDR)) == 0,
	    "rx: the chain walk fills descriptor after descriptor");

	/* A frame with no buffer waits in the device, then leaves on a kick. */
	peer_send(peer, frame, 50);
	CHECK(peer_drained(peer), "rx: with no buffer the frame stages, unread");
	peer_send(peer, frame, 51);		/* stays in the socket */
	(void)rx_post(RXBUF);
	CHECK(wait_used(VNET_RXQ, 5) && rx_check(frame, 50),
	    "rx: the staged frame leaves on the driver's kick");
	(void)rx_post(RXBUF);
	CHECK(wait_used(VNET_RXQ, 6) && rx_check(frame, 51),
	    "rx: the frame that waited in the socket follows");

	/* A buffer too small for the frame: the frame drops, the buffer
	 * returns empty, and the device serves the next frame. */
	desc_set(VNET_RXQ, 30, RX_BUF(30), HDR + 10 - 1, DESC_F_WRITE, 0);
	avail_push(VNET_RXQ, 30);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, 10);
	CHECK(wait_used(VNET_RXQ, 7), "rx: a runt buffer is returned, not stuck");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	CHECK(id == 30 && len == 0, "rx: the dropped frame's buffer returns empty");
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 60);
	CHECK(wait_used(VNET_RXQ, 8) && rx_check(frame, 60),
	    "rx: the device serves the next frame after a drop");
}

/* --- cases: guest to host ------------------------------------------------ */

static void
test_tx(int peer)
{
	static uint8_t	frame[FMAX], got[FMAX];
	uint32_t	i, id, len;
	ssize_t		n;

	driver_up();
	for (i = 0; i < FMAX; i++)
		frame[i] = (uint8_t)(i * 3 + 7);

	/* One chain, one descriptor: the header is stripped, the frame sent. */
	tx_frame(0, frame, 200);
	CHECK(used_idx(VNET_TXQ) == 1, "tx: the chain returns inside the notify");
	used_elem(VNET_TXQ, 0, &id, &len);
	CHECK(id == 0 && len == 0, "tx: used len is 0 for a readable chain");
	n = peer_recv(peer, got, sizeof(got));
	CHECK(n == 200 && memcmp(got, frame, 200) == 0,
	    "tx: the frame reaches the tap without its header");
	CHECK(reg_read(R_INT_STATUS) == INT_VRING, "tx: the interrupt fires");
	reg_write(R_INT_ACK, INT_VRING);

	/* The driver may opt out of the tx interrupt. */
	avail_flags(VNET_TXQ, AVAIL_F_NO_INTERRUPT);
	tx_frame(1, frame, 60);
	CHECK(used_idx(VNET_TXQ) == 2 && reg_read(R_INT_STATUS) == 0,
	    "tx: no interrupt when the driver opted out");
	n = peer_recv(peer, got, sizeof(got));
	CHECK(n == 60 && memcmp(got, frame, 60) == 0,
	    "tx: the opted-out frame arrives");
	avail_flags(VNET_TXQ, 0);

	/* Header in one descriptor, frame in the next. */
	memset(gpa(TX_BUF(2)), 0, HDR);
	memcpy(gpa(TX_BUF(2)) + HDR, frame, 80);
	desc_set(VNET_TXQ, 2, TX_BUF(2), HDR, DESC_F_NEXT, 3);
	desc_set(VNET_TXQ, 3, TX_BUF(2) + HDR, 80, 0, 0);
	avail_push(VNET_TXQ, 2);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 3, "tx: a header-then-frame chain returns");
	n = peer_recv(peer, got, sizeof(got));
	CHECK(n == 80 && memcmp(got, frame, 80) == 0,
	    "tx: the split header is stripped, the frame whole");

	/* The header split across two descriptors, with an empty one between.
	 * The chain reads 4 + 0 + 204 = 208 bytes: 12 header, 196 frame. */
	memcpy(gpa(TX_BUF(4)), frame, 208);
	desc_set(VNET_TXQ, 4, TX_BUF(4), 4, DESC_F_NEXT, 5);
	desc_set(VNET_TXQ, 5, TX_BUF(4) + 4, 0, DESC_F_NEXT, 6);
	desc_set(VNET_TXQ, 6, TX_BUF(4) + 4, HDR - 4 + 196, 0, 0);
	avail_push(VNET_TXQ, 4);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 4,
	    "tx: a header split across descriptors returns");
	n = peer_recv(peer, got, sizeof(got));
	CHECK(n == 196 && memcmp(got, frame + HDR, 196) == 0,
	    "tx: the frame is what follows the 12th byte, wherever it falls");

	/* A frame that ends exactly at the top of RAM. */
	memset(gpa(RAM_SIZE - HDR - MINF), 0, HDR);
	memcpy(gpa(RAM_SIZE - MINF), "ends-at-the-to", MINF);
	desc_set(VNET_TXQ, 7, RAM_SIZE - HDR - MINF, HDR + MINF, 0, 0);
	avail_push(VNET_TXQ, 7);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 5 && !WEDGED,
	    "tx: a frame ending at RAM's end serves");
	n = peer_recv(peer, got, sizeof(got));
	CHECK(n == MINF && memcmp(got, "ends-at-the-to", MINF) == 0,
	    "tx: that frame reaches the tap");

	/* A chain shorter than the mandatory header: dropped, not hostile. */
	desc_set(VNET_TXQ, 8, TX_BUF(8), HDR - 1, 0, 0);
	avail_push(VNET_TXQ, 8);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 6 && !WEDGED,
	    "tx: a chain too short for the header drops, returns its buffer");

	/* A frame larger than the wire allows: dropped, not hostile. */
	desc_set(VNET_TXQ, 9, TX_BUF(9), HDR + FMAX + 1, 0, 0);
	avail_push(VNET_TXQ, 9);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 7 && !WEDGED,
	    "tx: an oversize frame drops, returns its buffer");
	tx_frame(10, frame, MINF);
	CHECK(used_idx(VNET_TXQ) == 8 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "tx: the device serves the next frame after a drop");

	/*
	 * A runt: a chain of exactly the header, or a frame one byte short
	 * of an ethernet header.  A tap refuses it (EINVAL), which read as a
	 * dead link would pull the guest's own cable; it is malformed, so
	 * it drops and its buffer returns.  Nothing reaches the wire: the
	 * next frame received is the one after.
	 */
	memset(gpa(TX_BUF(11)), 0, HDR);
	desc_set(VNET_TXQ, 11, TX_BUF(11), HDR, 0, 0);
	avail_push(VNET_TXQ, 11);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tx_frame(12, frame, MINF - 1);
	CHECK(used_idx(VNET_TXQ) == 10 && !WEDGED,
	    "tx: an empty and a 13-byte frame drop, their buffers return");
	tx_frame(13, frame + 1, MINF);
	n = peer_recv(peer, got, sizeof(got));
	CHECK(used_idx(VNET_TXQ) == 11 && n == MINF &&
	    memcmp(got, frame + 1, MINF) == 0,
	    "tx: no runt reached the wire, the next frame did");
}

/* Ring limits: a chain one ring long, and an index that wraps. */
static void
test_tx_limits(int peer)
{
	static uint8_t	got[FMAX];
	uint16_t	i;

	/* A chain exactly one ring long: header plus (QNUM-1) one-byte descs. */
	driver_up();
	memset(gpa(TX_BUF(0)), 0, HDR);
	desc_set(VNET_TXQ, 0, TX_BUF(0), HDR, DESC_F_NEXT, 1);
	for (i = 1; i < QNUM; i++) {
		*gpa(TX_BUF(0) + HDR + i) = (uint8_t)('A' + i % 26);
		desc_set(VNET_TXQ, i, TX_BUF(0) + HDR + i, 1,
		    i + 1 < QNUM ? DESC_F_NEXT : 0, (uint16_t)(i + 1));
	}
	avail_push(VNET_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 1 && !WEDGED &&
	    peer_recv(peer, got, sizeof(got)) == QNUM - 1,
	    "tx: a chain exactly one ring long is legal");

	/*
	 * The used index wraps with the avail index.  Sub-header chains
	 * are dropped but still returned, so the index turns over without
	 * a byte on the wire -- a full trip in a tight loop.
	 */
	driver_up();
	for (i = 0; ; i++) {
		desc_set(VNET_TXQ, (uint16_t)(i % QNUM), TX_BUF(0), 4, 0, 0);
		avail_push(VNET_TXQ, (uint16_t)(i % QNUM));
		if (i % QNUM == QNUM - 1)
			reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
		if (i == WRAP_CHAINS - 1)
			break;
	}
	CHECK(used_idx(VNET_TXQ) == 0 && avail_idx[VNET_TXQ] == 0 && !WEDGED,
	    "tx: the used index wraps with the avail index");
	tx_frame(0, (const uint8_t *)"wrap-wrap-wrap", MINF);
	CHECK(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "tx: service continues past the wrap");

	/* The smallest ring. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	(void)queue_setup(0, QNUM, Q_DESC(0), Q_AVAIL(0), Q_USED(0));
	CHECK(queue_setup(1, 1, Q_DESC(1), Q_AVAIL(1), Q_USED(1)) == 1,
	    "tx: a ring of one is a valid size");
	reg_write(R_STATUS, STATUS_LIVE);
	tx_frame(0, (const uint8_t *)"ring-of-one-01", MINF);
	CHECK(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "tx: a ring of one serves");
	desc_set(VNET_TXQ, 0, TX_BUF(0), 1, DESC_F_NEXT, 0);
	avail_push(VNET_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "tx: a chain longer than a ring of one is hostile");
}

/*
 * A tx chain whose descriptor lengths sum past 4 GiB.  Each descriptor
 * is inside RAM, so vq_chain accepts it; only the total is enormous.  A
 * 32-bit total would wrap under the size guard and let the copy run off
 * the fixed tx_buf -- a guest-driven host overflow.  Summed in 64 bits
 * the frame is refused as oversize: the chain returns, nothing is
 * copied, the guest is not wedged.  It needs guest RAM large enough for
 * one descriptor to be multi-gigabyte, so it runs against its own
 * oversized mapping, restored afterwards.
 */
static void
test_tx_overflow(void)
{
	uint8_t		*save_ram, *big;
	uint64_t	 save_size;
	size_t		 bigsz = 0xC0000000ULL + 0x1000;	/* 3 GiB + a guard */
	int		 peer;

	big = mmap(NULL, bigsz, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (big == MAP_FAILED) {
		fprintf(stderr, "  note: tx overflow skipped, no 3 GiB mapping\n");
		return;
	}
	save_ram = vm.ram;
	save_size = vm.ram_size;
	vm.ram = big;
	vm.ram_size = 0xC0000000ULL;		/* 3 GiB, like the default guest */

	peer = dev_start(0);
	driver_up();
	/*
	 * Two readable descriptors, each wholly inside RAM, whose lengths
	 * sum to 0x100000200 -- which truncates to 0x200 in 32 bits and
	 * would pass the guard as a 500-byte frame.
	 */
	desc_set(VNET_TXQ, 0, 0, 0xC0000000U, DESC_F_NEXT, 1);
	desc_set(VNET_TXQ, 1, 0, 0x40000200U, 0, 0);
	avail_push(VNET_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == 1 && !WEDGED && vmm_halt == 0,
	    "tx: a chain whose lengths overflow 32 bits is dropped, not copied");
	dev_stop();

	vm.ram = save_ram;
	vm.ram_size = save_size;
	(void)munmap(big, bigsz);
	(void)peer;
}

/*
 * A tap that cannot take the frame: the chain parks, the vcpu returns,
 * and the io thread drains it as the tap empties.  A small rcvbuf on the
 * wire is what makes the tap fill after a few frames.
 */
static void
test_tx_parked(void)
{
	static uint8_t	frame[PARK_FLEN], got[FMAX];
	int		peer, i, drained;

	peer = dev_start(2048);
	driver_up();
	memset(frame, 0x5a, sizeof(frame));

	/*
	 * Post PARK_FRAMES big frames.  PARK_FRAMES stays <= the ring, so
	 * the avail window never overruns the ring while a chain is parked
	 * (that would be a false hostile wedge); each frame is large enough
	 * that the small tap fills after a handful, forcing a real park
	 * regardless of exact socket-buffer accounting.
	 */
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, frame, PARK_FLEN);
	CHECK(used_idx(VNET_TXQ) != avail_idx[VNET_TXQ] && !WEDGED,
	    "tx: a full tap parks the chain and the notify returns");

	/*
	 * Another queue's READY, while a chain is parked, is that queue's
	 * business: it must not restart or double-send the parked chain.
	 */
	reg_write(R_QUEUE_SEL, VNET_RXQ);
	reg_write(R_QUEUE_READY, 1);

	/* Read the wire; the io thread drains the backlog on POLLOUT. */
	drained = 0;
	for (i = 0; i < WAIT_MS && used_idx(VNET_TXQ) != avail_idx[VNET_TXQ]; i++) {
		if (peer_recv(peer, got, sizeof(got)) > 0)
			drained++;
		else
			(void)poll(NULL, 0, 1);
	}
	CHECK(used_idx(VNET_TXQ) == avail_idx[VNET_TXQ] && !WEDGED,
	    "tx: the parked backlog drains as the tap is read");
	CHECK(drained > 0, "tx: the parked frames actually crossed the wire");

	/* A tx queue READY drops any parked chain: the ring is torn down. */
	dev_stop();
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, frame, PARK_FLEN);
	reg_write(R_QUEUE_SEL, VNET_TXQ);
	reg_write(R_QUEUE_READY, 1);
	while (peer_recv(peer, got, sizeof(got)) > 0)
		continue;
	CHECK(!WEDGED, "tx: a tx-queue READY over a parked chain is clean");

	/*
	 * A guest that clears DRIVER_OK over a parked chain: the chain
	 * waits for the queue to be live again, and the io thread does not
	 * spin on a POLLOUT it may not serve.
	 */
	dev_stop();
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, frame, PARK_FLEN);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	(void)peer_drain(peer);
	CHECK(cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS && !WEDGED,
	    "tx: a parked chain on a queue not live does not spin");
	/* DRIVER_OK again, no kick: the status write wakes the io thread. */
	reg_write(R_STATUS, STATUS_LIVE);
	for (i = 0; i < WAIT_MS && used_idx(VNET_TXQ) != avail_idx[VNET_TXQ];
	    i++) {
		while (recv(peer, got, sizeof(got), MSG_DONTWAIT) > 0)
			continue;
		(void)poll(NULL, 0, 1);
	}
	CHECK(used_idx(VNET_TXQ) == avail_idx[VNET_TXQ] && !WEDGED,
	    "tx: DRIVER_OK again resumes the parked backlog, no kick");
	dev_stop();
}

/* --- cases: a dead tap is a pulled cable, not a dead guest --------------- */

static void
test_tap_gone(void)
{
	static const uint8_t	big[PARK_FLEN];
	int			peer, i;

	/*
	 * A hang-up before the driver is up: the rx queue is not live, so
	 * the io thread asked for no POLLIN and the bare hang-up reaps the
	 * tap.  Clean, and no guest to halt.
	 */
	peer = dev_start(0);
	(void)close(peer);
	peer_fd = -1;
	for (i = 0; i < 200; i++)
		(void)poll(NULL, 0, 1);
	CHECK(vmm_halt == 0 && !WEDGED,
	    "tap: a hang-up before the driver is up is clean");
	dev_stop();

	/*
	 * The link drops under a parked chain: the chain and those behind
	 * it return, as frames to an unplugged NIC vanish, so the guest's
	 * tx never waits for a POLLOUT that will not come.
	 */
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, big, PARK_FLEN);
	(void)close(peer);
	peer_fd = -1;
	CHECK(wait_used(VNET_TXQ, avail_idx[VNET_TXQ]) && !WEDGED,
	    "tap: a hang-up returns the parked chain and the backlog");
	dev_stop();

	/* EOF on the tap with the driver up: the io thread reaps it. */
	peer = session_open();
	(void)rx_post(RXBUF);
	(void)close(peer);
	peer_fd = -1;
	/* Give the io thread time to see the hang-up. */
	for (i = 0; i < 200; i++)
		(void)poll(NULL, 0, 1);
	CHECK(vmm_halt == 0 && !WEDGED,
	    "tap: the tap's hang-up does not halt the guest");
	tx_frame(0, (const uint8_t *)"void-void-void", MINF);
	CHECK(used_idx(VNET_TXQ) == 1 && !WEDGED,
	    "tap: with the tap gone a tx frame vanishes, the chain returns");
	dev_stop();

	/*
	 * A tx write that errors: the wire shuts its read side, so the io
	 * thread sees no hang-up and stays in poll; the vcpu's write hits
	 * the error, flags the tap, and returns the chain.  The link goes
	 * down without halting the guest.
	 */
	peer = dev_start(0);
	driver_up();
	if (shutdown(peer, SHUT_RD) != 0)
		err(1, "shutdown");
	tx_frame(0, (const uint8_t *)"lost-lost-lost", MINF);
	CHECK(used_idx(VNET_TXQ) == 1 && !WEDGED && vmm_halt == 0,
	    "tap: a failed tx write drops the link, not the guest");
	/* Let the io thread wake on the flag and reap the tap. */
	for (i = 0; i < 200; i++)
		(void)poll(NULL, 0, 1);
	tx_frame(1, (const uint8_t *)"more-more-more", MINF);
	CHECK(wait_used(VNET_TXQ, 2) && !WEDGED,
	    "tap: after the link is down chains still return and frames vanish");
	dev_stop();
}

/* --- cases: the window and the config space ------------------------------ */

static void
test_window(void)
{
	uint8_t	data[8];

	dev_start(0);
	memset(data, 0xaa, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE - 4, 4, data, 0) == 0 &&
	    vnet_mmio(&vm, VNET_MMIO_BASE + VNET_MMIO_SIZE, 4, data, 0) == 0 &&
	    vnet_mmio(&vm, 0, 4, data, 1) == 0,
	    "window: addresses outside it are not ours");
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 1, data, 0) == 1 &&
	    data[0] == 0 && data[1] == 0xaa,
	    "window: a 1-byte control read is ours and reads zero, no more");
	memset(data, 0xaa, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 8, data, 0) == 1 &&
	    data[7] == 0, "window: an 8-byte control read is ours and reads zero");
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 4096, data, 0) == 1,
	    "window: an over-long access inside the window is ours, ignored");

	driver_up();
	memset(data, 0, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_STATUS, 1, data, 1) == 1 &&
	    reg_read(R_STATUS) == STATUS_LIVE,
	    "window: a 1-byte control write is ours and changes nothing");

	/* The config space is read at its natural width, and read-only. */
	memset(data, 0xaa, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 2, data, 0) == 1 &&
	    (data[0] & 0x03) == 0x02,
	    "window: a 2-byte config read returns MAC bytes");
	memset(data, 0xaa, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC_LEN, 4,
	    data, 0) == 1 && data[0] == 0 && data[3] == 0,
	    "window: config past the MAC reads zero");
	data[0] = 0xff;
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 1, data, 1) == 1,
	    "window: a config write is accepted and ignored");
	memset(data, 0, sizeof(data));
	(void)vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 1, data, 0);
	CHECK((data[0] & 0x03) == 0x02, "window: the config write changed nothing");

	/* Writes to a queue we lack, and a stray notify, do nothing. */
	reg_write(R_QUEUE_SEL, 9);
	reg_write(R_QUEUE_NUM, 3);
	reg_write(R_QUEUE_DESC_LO, 1);
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, 5);
	reg_write(R_CONFIG_GEN, 0x1);		/* an unhandled control register */
	CHECK(reg_read(R_QUEUE_READY) == 0 && reg_read(R_STATUS) == STATUS_LIVE,
	    "window: geometry on a queue we lack, and a stray notify, do nothing");

	memset(data, 0, sizeof(data));
	CHECK(vnet_mmio(&vm, VNET_MMIO_BASE + R_STATUS, 4, data, 1) == 1 &&
	    reg_read(R_STATUS) == 0, "window: a 4-byte write of 0 resets");
	reg_write(R_QUEUE_SEL, 0);
	CHECK(reg_read(R_QUEUE_READY) == 0 && reg_read(R_INT_STATUS) == 0,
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
	static uint8_t	got[FMAX];
	size_t		i;
	int		peer;

	peer = session_open();
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		reg_write(R_QUEUE_SEL, VNET_TXQ);
		reg_write((uint64_t)regs[i].reg, 0xdead0001);
		tx_frame((uint16_t)i, (const uint8_t *)"live-live-live", MINF);
		CHECK(used_idx(VNET_TXQ) == i + 1 && !WEDGED &&
		    peer_recv(peer, got, sizeof(got)) == MINF, regs[i].name);
	}

	/* READY 0 stops service; READY 1 re-checks what is stored. */
	reg_write(R_QUEUE_SEL, VNET_TXQ);
	reg_write(R_QUEUE_READY, 0);
	tx_frame(10, (const uint8_t *)"off-off-off-of", MINF);
	CHECK(used_idx(VNET_TXQ) == i && !WEDGED,
	    "geometry: READY 0 on a live queue stops service");
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(used_idx(VNET_TXQ) == i + 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "geometry: READY 1 again re-validates and serves the backlog");
	reg_write(R_QUEUE_READY, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL(1) + 1);
	reg_write(R_QUEUE_READY, 1);
	CHECK(reg_read(R_QUEUE_READY) == 0 && WEDGED &&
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
		{ 0, Q_DESC(0), Q_AVAIL(0), Q_USED(0), "hostile: queue size 0" },
		{ 48, Q_DESC(0), Q_AVAIL(0), Q_USED(0),
		    "hostile: queue size not a power of two" },
		{ QNUM * 2, Q_DESC(0), Q_AVAIL(0), Q_USED(0),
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

	dev_start(0);
	/* NEEDS_RESET is the device's bit: the driver cannot set it. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK | VIRTIO_S_NEEDS_RESET);
	CHECK((reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) == 0,
	    "hostile: the driver cannot set NEEDS_RESET on itself");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		negotiate(VNET_F_MAC, VF_VERSION_1);
		vmm_halt = 0;
		CHECK(queue_setup(0, bad[i].num, bad[i].desc, bad[i].avail,
		    bad[i].used) == 0 && WEDGED &&
		    vmm_halt == VMM_HALT_HOSTILE, bad[i].name);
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
		const char	*name;
	} bad[] = {
		{ RAM_SIZE + 0x1000, RXBUF, DESC_F_WRITE, 0, 0,
		    "hostile: rx buffer past RAM" },
		{ RAM_SIZE - 4, RXBUF, DESC_F_WRITE, 0, 0,
		    "hostile: rx buffer straddling the end of RAM" },
		{ UINT64_MAX - 1, RXBUF, DESC_F_WRITE, 0, 0,
		    "hostile: rx buffer wrapping the address space" },
		{ RX_BUF(0), 0, DESC_F_WRITE | DESC_F_NEXT, 0, 0,
		    "hostile: looping rx chain" },
		{ RX_BUF(0), RXBUF, 0, 0, 0,
		    "hostile: read-only rx descriptor" },
		{ RX_BUF(0), RXBUF, DESC_F_WRITE, 0, QNUM,
		    "hostile: rx chain head beyond the table" },
		{ RX_BUF(0), 1, DESC_F_WRITE | DESC_F_NEXT, QNUM, 0,
		    "hostile: rx chain running off the table" },
	};
	static const uint8_t	f[8] = "eightbyt";
	/* The recovery frame differs from f in both length and content, so a
	 * stale frame staged before the wedge and wrongly kept across the
	 * reset would fail the check rather than masquerade as recovery. */
	static const uint8_t	r[20] = "recovery-20-bytes!!";
	size_t			i;
	int			peer;

	peer = session_open();
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		driver_up();
		vmm_halt = 0;
		desc_set(VNET_RXQ, 0, bad[i].addr, bad[i].len, bad[i].flags,
		    bad[i].next);
		avail_push(VNET_RXQ, bad[i].head);
		reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
		peer_send(peer, f, sizeof(f));
		CHECK(wait_wedged() && vmm_halt == VMM_HALT_HOSTILE, bad[i].name);
		/* Drain the frame the liar never received, for the next case. */
		while (peer_drained(peer) == 0)
			continue;
		driver_up();
		(void)rx_post(RXBUF);
		peer_send(peer, r, sizeof(r));
		CHECK(wait_used(VNET_RXQ, 1) && rx_check(r, sizeof(r)),
		    "hostile: an honest ring after the reset receives only its own frame");
	}

	/* Wedged means wedged: DRIVER_OK again does not revive it. */
	driver_up();
	desc_set(VNET_RXQ, 0, RX_BUF(0), RXBUF, 0, 0);	/* read-only */
	avail_push(VNET_RXQ, 0);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, f, sizeof(f));
	if (!wait_wedged())
		errx(1, "could not wedge for the persistence checks");
	reg_write(R_STATUS, STATUS_LIVE);
	CHECK(WEDGED, "hostile: NEEDS_RESET survives a status rewrite");
	tx_frame(0, (const uint8_t *)"wedged-no-no-1", MINF);
	CHECK(used_idx(VNET_TXQ) == 0, "hostile: a wedged device returns no chains");
	reg_write(R_STATUS, 0);
	CHECK(reg_read(R_STATUS) == 0, "hostile: only reset clears it");
	dev_stop();
}

static void
test_hostile_tx(void)
{
	static const struct {
		uint64_t	 addr;
		uint32_t	 len;
		uint16_t	 flags, next;
		const char	*name;
	} bad[] = {
		{ TX_BUF(0), HDR + 2, DESC_F_WRITE, 0,
		    "hostile: writable tx descriptor" },
		{ RAM_SIZE - 1, HDR + 2, 0, 0, "hostile: tx buffer past RAM" },
		{ UINT64_MAX - 1, HDR + 4, 0, 0,
		    "hostile: tx buffer wrapping the address space" },
		{ TX_BUF(0), 1, DESC_F_NEXT, QNUM,
		    "hostile: tx chain running off the table" },
		{ TX_BUF(0), UINT32_MAX, 0, 0, "hostile: tx length overflowing RAM" },
		{ TX_BUF(0), HDR, DESC_F_NEXT, 0, "hostile: looping tx chain" },
	};
	static uint8_t	got[FMAX];
	size_t		i;
	int		peer;

	peer = session_open();
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		driver_up();
		vmm_halt = 0;
		desc_set(VNET_TXQ, 0, bad[i].addr, bad[i].len, bad[i].flags,
		    bad[i].next);
		avail_push(VNET_TXQ, 0);
		reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
		CHECK(WEDGED && used_idx(VNET_TXQ) == 0 &&
		    vmm_halt == VMM_HALT_HOSTILE, bad[i].name);
		driver_up();
		tx_frame(0, (const uint8_t *)"ok-ok-ok-ok-ok", MINF);
		CHECK(peer_recv(peer, got, sizeof(got)) == MINF &&
		    memcmp(got, "ok-ok-ok-ok-ok", MINF) == 0,
		    "hostile: nothing of the hostile chain reached the tap");
	}
	dev_stop();
}

/* The avail index: too far ahead, or behind what was served. */
static void
test_hostile_idx(void)
{
	static uint8_t	got[FMAX];
	int		peer;

	peer = session_open();
	vmm_halt = 0;
	st16(Q_AVAIL(VNET_TXQ) + VRING_AVAIL_IDX, (uint16_t)(QNUM + 1));
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "hostile: a tx avail index jump wedges the device");

	driver_up();
	vmm_halt = 0;
	tx_frame(0, (const uint8_t *)"idx-frame-0001", MINF);
	tx_frame(1, (const uint8_t *)"idx-frame-0002", MINF);
	tx_frame(2, (const uint8_t *)"idx-frame-0003", MINF);
	CHECK(used_idx(VNET_TXQ) == 3 &&
	    peer_recv(peer, got, sizeof(got)) == MINF &&
	    peer_recv(peer, got, sizeof(got)) == MINF &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "hostile: three chains served before the index goes backwards");
	st16(Q_AVAIL(VNET_TXQ) + VRING_AVAIL_IDX, 1);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	CHECK(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx(VNET_TXQ) == 3,
	    "hostile: a tx avail index behind the served chains wedges");

	/* The rx avail ring lies the same way, on its own queue. */
	driver_up();
	vmm_halt = 0;
	(void)rx_post(RXBUF);
	next_used = 0;
	st16(Q_AVAIL(VNET_RXQ) + VRING_AVAIL_IDX, (uint16_t)(QNUM + 2));
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, (const uint8_t *)"rx", 2);
	CHECK(wait_wedged() && vmm_halt == VMM_HALT_HOSTILE,
	    "hostile: an rx avail index jump wedges the device");
	dev_stop();
}

/* --- main ----------------------------------------------------------------- */

int
main(void)
{
	struct sigaction	 sa;
	uint8_t			*base;
	long			 page;
	int			 peer;

	(void)alarm(WATCHDOG_S);
	/* The device writes to the tap raw; a real VMM ignores SIGPIPE, and
	 * so must this test, or a tx to a dead tap kills it. */
	(void)signal(SIGPIPE, SIG_IGN);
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
	vm.kvm_fd = vm.vm_fd = vm.vcpu_fd = -1;
	vm.ram = base + page;
	vm.ram_size = RAM_SIZE;

	test_start();
	test_probe();
	test_negotiate();

	peer = session_open();
	test_rx(peer);
	dev_stop();

	peer = session_open();
	test_tx(peer);
	test_tx_limits(peer);
	dev_stop();

	test_tx_overflow();
	test_tx_parked();
	test_tap_gone();
	test_window();
	test_live_geometry();
	test_hostile_geometry();
	test_hostile_rx();
	test_hostile_tx();
	test_hostile_idx();

	CHECK(halts > 0 && vmm_halt != 0, "halt: the recorder saw the halts");
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
