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
 * a SEQPACKET socketpair, which keeps frame boundaries as a tap does but
 * takes frames a tap refuses.  The device's end is handed to
 * vnet_start() the way the monitor hands the VMM a tap it opened and
 * routed; our end is the wire.  One leg runs the device on a real tap,
 * in a user and network namespace of its own (real_tap), in a child
 * whose cases count as one in this run's tally.
 *
 * Guest RAM sits between two PROT_NONE guard pages, so a device bug
 * that reaches past it with its own hands faults the test instead of
 * passing quietly; a read or write the kernel makes for it returns
 * EFAULT instead, which reads as a dead link.
 * There is no vcpu: the interrupt line goes to fd -1 and vanishes, the
 * interrupt decision is observed through the InterruptStatus register,
 * and vm_halt() is a recorder.  Every frame on the wire is one record;
 * on the guest side every frame carries the 12-byte virtio_net_hdr the
 * device prepends on rx and strips on tx.
 *
 * Every wait is bounded; the run, and the real-tap child, each sit
 * under a watchdog, so a device that blocks fails instead of hanging
 * make check.  Positive cases are the driver's real sequence.  Negative
 * cases are the hostile guest: every ring that lies must halt the guest
 * and nothing else.  A dead tap is not hostile -- it is a pulled cable,
 * and the guest must run on.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "lib/libsession/net_switch.h"
#include "tally.h"

#include <sys/ioctl.h>

#include <linux/kvm.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sched.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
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
#define RESET_ROUNDS	200			/* resets raced against rx */
#define READV_HOLD_MS	50			/* a read held open, to race */
#define ETH_FRAME	1514			/* ETH_FRAME_LEN */
#define SPEC_RXBUF	(12 + 1514)		/* the virtio spec's minimum */
#define LINUX_RXBUF	(12 + 1518)		/* 12 + GOOD_PACKET_LEN */
#define SPIN_WINDOW_MS	200			/* an idle wait, measured */
#define SPIN_CPU_MS	20			/* a spin fills the window */
#define CANARY_LEN	16			/* GPA 0: a 0-size ring's */
#define DRAIN_QUIET_MS	100			/* a wire this quiet is empty */
#define TAP_NAME	"swmvnet0"		/* in a netns of its own */
#define TAP_ETYPE	0x88b5			/* local experimental */
#define TAP_MTU_BIG	2000			/* > a chain's room */
#define TAP_SKIP	77			/* no namespace, no tun */
#define TAP_WATCHDOG_S	(WATCHDOG_S / 2)	/* the real-tap child */

/*
 * Guest layout: a 16 KiB block of rings per queue, buffers above.  A
 * 256-entry descriptor table is 4 KiB, so the avail and used rings sit
 * well clear of it, unlike the console's tighter 64-entry layout.
 */
#define Q_STRIDE	0x4000ULL
#define Q_DESC(q)	(0x10000ULL + (uint64_t)((q) + q_off) * Q_STRIDE)
#define Q_AVAIL(q)	(Q_DESC(q) + 0x2000)
#define Q_USED(q)	(Q_DESC(q) + 0x3000)
#define RX_BUF(i)	(0x20000ULL + (uint64_t)(i) * RXBUF)	/* i < 64 */
#define TX_BUF(i)	(0x60000ULL + (uint64_t)(i) * RXBUF)	/* i < 64 */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)


static struct vm	vm;
/*
 * The device the driver drives: its window, and where its rings sit --
 * queue q's at Q_DESC(q), q_off queues up.  Device 0 at 0; the uplink
 * (device 1) two up, so both can be live at once (drv_swap).
 */
static uint64_t		dev_base = VNET_MMIO_BASE;
static int		q_off;
static int		peer_fd = -1;		/* our end of the tap */
static uint16_t		avail_idx[VNET_NQUEUES];
static uint16_t		next_used;		/* rx used elements consumed */
static uint16_t		next_post;		/* next rx buffer slot */

static int		halts;			/* vm_halt() calls */
static int		dev_fd = -1;		/* the device's end */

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

/*
 * readv(2) as the device calls it.  Armed, the next call says it has
 * begun, holds the read open READV_HOLD_MS, then reads: long enough for
 * a racing status write to land if the lock let it.  With readv_err
 * set to an errno, the next call fails with it instead.  This definition
 * binds the device's calls, linked into this program.
 */
static volatile int	readv_armed, readv_done, readv_err;
static sem_t		readv_begun;

ssize_t
readv(int fd, const struct iovec *iov, int cnt)
{
	ssize_t	n;

	if ((n = __atomic_exchange_n(&readv_err, 0, __ATOMIC_SEQ_CST)) != 0) {
		errno = (int)n;
		return (-1);
	}
	if (!__atomic_exchange_n(&readv_armed, 0, __ATOMIC_SEQ_CST))
		return (syscall(SYS_readv, fd, iov, cnt));
	(void)sem_post(&readv_begun);
	(void)poll(NULL, 0, READV_HOLD_MS);
	n = syscall(SYS_readv, fd, iov, cnt);
	__atomic_store_n(&readv_done, 1, __ATOMIC_SEQ_CST);
	return (n);
}

/*
 * writev(2) as the device calls it: with writev_err set to an errno, the
 * next call off stderr fails with it.  The log's writev passes.
 */
static volatile int	writev_err;

ssize_t
writev(int fd, const struct iovec *iov, int cnt)
{
	int	e;

	if (fd != STDERR_FILENO &&
	    (e = __atomic_exchange_n(&writev_err, 0, __ATOMIC_SEQ_CST)) != 0) {
		errno = e;
		return (-1);
	}
	return (syscall(SYS_writev, fd, iov, cnt));
}

/*
 * recvmsg(2) as the switch calls it, on the trunk.  Armed, the next
 * receive on a port (MSG_DONTWAIT alone; the control socket adds
 * MSG_CMSG_CLOEXEC) is held open as readv's is.
 */
static volatile int	recvmsg_armed;

ssize_t
recvmsg(int fd, struct msghdr *msg, int flags)
{
	ssize_t	n;

	if (flags != MSG_DONTWAIT ||
	    !__atomic_exchange_n(&recvmsg_armed, 0, __ATOMIC_SEQ_CST))
		return (syscall(SYS_recvmsg, fd, msg, flags));
	(void)sem_post(&readv_begun);
	(void)poll(NULL, 0, READV_HOLD_MS);
	n = syscall(SYS_recvmsg, fd, msg, flags);
	__atomic_store_n(&readv_done, 1, __ATOMIC_SEQ_CST);
	return (n);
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
	if (vnet_mmio(&vm, dev_base + off, 4, data, 0) != 1)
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
	if (vnet_mmio(&vm, dev_base + off, 4, data, 1) != 1)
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

/* After the features: both queues at the sane layout, DRIVER_OK. */
static void
queues_live(void)
{
	int	i;

	for (i = 0; i < VNET_NQUEUES; i++)
		(void)queue_setup(i, QNUM, Q_DESC(i), Q_AVAIL(i), Q_USED(i));
	reg_write(R_STATUS, STATUS_LIVE);
}

/* The probe: MAC taken, then the queues. */
static void
driver_up(void)
{
	negotiate(VNET_F_MAC, VF_VERSION_1);
	queues_live();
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

/*
 * Read the wire until it has been quiet for a while, or the device hung
 * up; the frames read, and in *marked (when not NULL) how many begin
 * with mark.
 */
static int
peer_drain(int fd, uint8_t mark, int *marked)
{
	static uint8_t	buf[FMAX + 64];
	struct pollfd	pfd;
	int		n = 0;

	if (marked != NULL)
		*marked = 0;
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
			break;
		}
		n++;
		if (marked != NULL && buf[0] == mark)
			(*marked)++;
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
	if (vnet_start(&vm, sv[1], 0, 0) != 0)
		errx(1, "vnet_start");
	vmm_halt = 0;
	dev_fd = sv[1];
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

	tally_check(vnet_start(&vm, -1, 0, 0) == -1,
	    "start: refuses a negative fd");
	tally_check(vnet_start(&vm, 999, 0, 0) == -1,
	    "start: refuses a closed fd");
	if (pipe(pfd) != 0)
		err(1, "pipe");
	tally_check(vnet_start(&vm, pfd[1], 0, 0) == -1,
	    "start: refuses a pipe, a tap has frame boundaries");
	(void)close(pfd[0]);
	(void)close(pfd[1]);

	/* A character device is a real tap; /dev/null stands for one. */
	nul = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (nul < 0)
		err(1, "open /dev/null");
	tally_check(vnet_check_fd(nul) == 0,
	    "start: a character device is a tap");
	(void)close(nul);

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vnet_start(&vm, sv[1], 0, 0) == 0,
	    "start: takes a socketpair end");
	tally_check((fcntl(sv[1], F_GETFL) & O_NONBLOCK) != 0 &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC) != 0,
	    "start: the tap is non-blocking and closed on exec");
	vnet_stop();
	tally_check(fcntl(sv[1], F_GETFD) == -1 && errno == EBADF,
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
	tally_check(reg_read(R_MAGIC) == VMMIO_MAGIC,
	    "probe: magic is \"virt\"");
	tally_check(reg_read(R_VERSION) == VMMIO_VERSION, "probe: version 2");
	tally_check(reg_read(R_DEVICE_ID) == VMMIO_ID_NET,
	    "probe: device id is net");
	tally_check(reg_read(R_VENDOR_ID) != 0, "probe: vendor id set");
	reg_write(R_DEV_FEAT_SEL, 0);
	tally_check(reg_read(R_DEV_FEAT) == VNET_F_MAC,
	    "probe: MAC is the only low feature offered");
	reg_write(R_DEV_FEAT_SEL, 1);
	tally_check(reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "probe: VERSION_1 is the only high feature offered");
	reg_write(R_DEV_FEAT_SEL, 7);
	tally_check(reg_read(R_DEV_FEAT) == 0,
	    "probe: feature words above 1 are 0");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "probe: rx queue size max");
	reg_write(R_QUEUE_SEL, 1);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM,
	    "probe: tx queue size max");
	reg_write(R_QUEUE_SEL, 2);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == 0, "probe: no third queue");

	/* The MAC config, byte by byte: locally administered and unicast. */
	memset(mac, 0, sizeof(mac));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC,
	    VNET_CFG_MAC_LEN, mac, 0) == 1 &&
	    (mac[0] & 0x03) == 0x02 &&
	    memcmp(mac, "\x02\x00\x00\x00\x00\x02", VNET_CFG_MAC_LEN) == 0,
	    "probe: config MAC is the exact locally-administered address");
	/* A read straddling the end of the MAC: last two bytes are MAC, the
	 * two past it read zero, in one access. */
	memset(mac, 0xaa, sizeof(mac));
	tally_check(vnet_mmio(&vm,
	    VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC_LEN - 2,
	    4, mac, 0) == 1 &&
	    mac[0] == 0x00 && mac[1] == 0x02 && mac[2] == 0x00 && mac[3] == 0x00,
	    "probe: a config read across the MAC's end is MAC then zero");
	tally_check(reg_read(R_CONFIG_GEN) == 0,
	    "probe: config generation is zero");
	dev_stop();
}

static void
test_negotiate(void)
{
	dev_start(0);
	negotiate(VNET_F_MAC, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: FEATURES_OK sticks for MAC + VERSION_1");
	negotiate(0, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: MAC is optional, VERSION_1 alone is accepted");
	negotiate(VNET_F_MAC | (1U << 2), VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: a low bit we did not offer is refused");
	negotiate(VNET_F_MAC, VF_VERSION_1 | (1U << 1));
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: a high bit we did not offer is refused");
	negotiate(VNET_F_MAC, 0);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "negotiate: FEATURES_OK refused without VERSION_1");

	/* Feature words beyond the two we have must land nowhere. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 2);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_DRV_FEAT_SEL, 0xffffffff);
	reg_write(R_DRV_FEAT, 0xdeadbeef);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "negotiate: a feature selector beyond the words writes nothing");

	driver_up();
	tally_check(reg_read(R_STATUS) == STATUS_LIVE,
	    "probe: DRIVER_OK reads back");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_READY) == 1, "probe: rx queue ready");
	reg_write(R_QUEUE_SEL, 1);
	tally_check(reg_read(R_QUEUE_READY) == 1, "probe: tx queue ready");

	/* DRIVER_OK without FEATURES_OK is not our driver: no service. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	(void)queue_setup(1, QNUM, Q_DESC(1), Q_AVAIL(1), Q_USED(1));
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_DRIVER_OK);
	tx_frame(0, (const uint8_t *)"negotiate-no-1", MINF);
	tally_check(used_idx(VNET_TXQ) == 0 && !WEDGED,
	    "negotiate: DRIVER_OK without FEATURES_OK serves nothing");
	/* And service starts the moment the full status is set. */
	reg_write(R_STATUS, STATUS_LIVE);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 1 && !WEDGED,
	    "negotiate: service starts with the full status");
	dev_stop();
}

/* --- cases: host to guest ------------------------------------------------ */

static void
test_rx(int peer)
{
	static uint8_t	frame[FMAX + 1];
	uint8_t		want[HDR];
	uint32_t	i, id, len;
	int		outq;

	driver_up();
	for (i = 0; i < FMAX + 1; i++)
		frame[i] = (uint8_t)(i * 5 + 1);

	/* A frame lands, headed, in a posted buffer; the interrupt fires. */
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 64);
	tally_check(wait_used(VNET_RXQ, 1),
	    "rx: used advances when a frame arrives");
	tally_check(rx_check(frame, 64),
	    "rx: the frame lands behind a 12-byte header, used len is the whole");
	tally_check(reg_read(R_INT_STATUS) == INT_VRING,
	    "rx: InterruptStatus reports a used buffer");
	reg_write(R_INT_ACK, INT_VRING);
	tally_check(reg_read(R_INT_STATUS) == 0, "rx: InterruptACK clears it");

	/* NO_INTERRUPT: the frame is delivered, the interrupt suppressed. */
	avail_flags(VNET_RXQ, AVAIL_F_NO_INTERRUPT);
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 100);
	tally_check(wait_used(VNET_RXQ, 2),
	    "rx: delivery with NO_INTERRUPT set");
	tally_check(rx_check(frame, 100) && reg_read(R_INT_STATUS) == 0,
	    "rx: NO_INTERRUPT suppresses the interrupt");
	avail_flags(VNET_RXQ, 0);

	/* A full-size frame, and one across a two-descriptor buffer. */
	(void)rx_post(RXBUF);
	peer_send(peer, frame, FMAX);
	tally_check(wait_used(VNET_RXQ, 3) && rx_check(frame, FMAX),
	    "rx: a full 1518-byte frame is delivered whole");

	desc_set(VNET_RXQ, 20, RX_BUF(20), 40, DESC_F_WRITE | DESC_F_NEXT, 21);
	desc_set(VNET_RXQ, 21, RX_BUF(21), RXBUF, DESC_F_WRITE, 0);
	avail_push(VNET_RXQ, 20);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, 100);
	tally_check(wait_used(VNET_RXQ, 4),
	    "rx: a frame spans a chained buffer");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(id == 20 && len == HDR + 100 &&
	    memcmp(gpa(RX_BUF(20)) + HDR, frame, 40 - HDR) == 0 &&
	    memcmp(gpa(RX_BUF(21)), frame + (40 - HDR), 100 - (40 - HDR)) == 0,
	    "rx: the chain walk fills descriptor after descriptor");

	/*
	 * Frames with no buffer wait in the tap, unread -- there is nowhere
	 * to put them -- and the io thread does not spin on them: it polls
	 * the tap only while a chain is posted.  Then they land in order
	 * once the driver posts and kicks.
	 */
	peer_send(peer, frame, 50);
	tally_check(cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS &&
	    ioctl(peer, SIOCOUTQ, &outq) == 0 && outq > 0 &&
	    used_idx(VNET_RXQ) == 4,
	    "rx: with no buffer a frame waits in the tap, no spin");
	peer_send(peer, frame, 51);
	(void)rx_post(RXBUF);
	tally_check(wait_used(VNET_RXQ, 5) && rx_check(frame, 50),
	    "rx: the first waiting frame lands on the driver's kick");
	(void)rx_post(RXBUF);
	tally_check(wait_used(VNET_RXQ, 6) && rx_check(frame, 51),
	    "rx: the second follows");

	/*
	 * More chains posted than frames, a Linux guest's steady state:
	 * each pass ends on EAGAIN, and the chains it did not fill stay
	 * posted for the frames that come later.
	 */
	for (i = 0; i < 4; i++)
		(void)rx_post(RXBUF);
	peer_send(peer, frame, 61);
	(void)wait_used(VNET_RXQ, 7);
	(void)poll(NULL, 0, 50);
	tally_check(used_idx(VNET_RXQ) == 7 && rx_check(frame, 61),
	    "rx: one frame fills one of four chains, three stay posted");
	peer_send(peer, frame, 62);
	peer_send(peer, frame, 63);
	peer_send(peer, frame, 64);
	tally_check(wait_used(VNET_RXQ, 10) && rx_check(frame, 62) &&
	    rx_check(frame, 63) && rx_check(frame, 64),
	    "rx: the three later frames land in the chains still posted");

	/*
	 * A buffer under the virtio spec's minimum, 12 + 1514, returns empty
	 * and unread: a read into it could cut a frame.  The frame waits,
	 * and lands whole in the next buffer, which is exactly the minimum.
	 */
	desc_set(VNET_RXQ, 30, RX_BUF(30), SPEC_RXBUF - 1, DESC_F_WRITE, 0);
	avail_push(VNET_RXQ, 30);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, ETH_FRAME);
	tally_check(wait_used(VNET_RXQ, 11),
	    "rx: a runt buffer is returned, not stuck");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(id == 30 && len == 0,
	    "rx: a 1525-byte buffer returns empty, unread");
	(void)rx_post(SPEC_RXBUF);
	tally_check(wait_used(VNET_RXQ, 12) && rx_check(frame, ETH_FRAME),
	    "rx: the frame waited, and fills a 12 + 1514 buffer exactly");

	/* A Linux buffer, 12 + GOOD_PACKET_LEN, takes the largest frame. */
	(void)rx_post(LINUX_RXBUF);
	peer_send(peer, frame, FMAX);
	tally_check(wait_used(VNET_RXQ, 13) && rx_check(frame, FMAX),
	    "rx: a 1518-byte frame fills a Linux buffer, 12 + 1518");

	/* A 1515-byte frame in a 12 + 1514 buffer: dropped, never cut. */
	(void)rx_post(SPEC_RXBUF);
	peer_send(peer, frame, ETH_FRAME + 1);
	tally_check(wait_used(VNET_RXQ, 14),
	    "rx: a frame past the buffer returns it");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(len == 0,
	    "rx: a frame larger than its buffer is dropped, not cut");

	/* A frame past 1518 is dropped whatever the buffer holds. */
	(void)rx_post(RXBUF);
	peer_send(peer, frame, FMAX + 1);
	tally_check(wait_used(VNET_RXQ, 15),
	    "rx: a 1519-byte frame returns the buffer");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(len == 0,
	    "rx: a frame past 1518 is dropped in a 2048 buffer");

	/* The header split 5 + 7 across descriptors, the frame in a third. */
	desc_set(VNET_RXQ, 40, RX_BUF(40), 5, DESC_F_WRITE | DESC_F_NEXT, 41);
	desc_set(VNET_RXQ, 41, RX_BUF(41), 7, DESC_F_WRITE | DESC_F_NEXT, 42);
	desc_set(VNET_RXQ, 42, RX_BUF(42), RXBUF, DESC_F_WRITE, 0);
	memset(gpa(RX_BUF(40)), 0xee, 5);
	memset(gpa(RX_BUF(41)), 0xee, 7);
	avail_push(VNET_RXQ, 40);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, 70);
	tally_check(wait_used(VNET_RXQ, 16),
	    "rx: a header split across descriptors");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	memset(want, 0, sizeof(want));
	want[VNET_HDR_NUM_BUFFERS] = 1;
	tally_check(id == 40 && len == HDR + 70 &&
	    memcmp(gpa(RX_BUF(40)), want, 5) == 0 &&
	    memcmp(gpa(RX_BUF(41)), want + 5, 7) == 0 &&
	    memcmp(gpa(RX_BUF(42)), frame, 70) == 0,
	    "rx: the header is written wherever the segments cut it");

	/* A buffer that ends exactly at the top of RAM. */
	desc_set(VNET_RXQ, 43, RAM_SIZE - SPEC_RXBUF, SPEC_RXBUF, DESC_F_WRITE,
	    0);
	avail_push(VNET_RXQ, 43);
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, frame, ETH_FRAME);
	tally_check(wait_used(VNET_RXQ, 17),
	    "rx: a buffer ending at RAM's end");
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(id == 43 && len == HDR + ETH_FRAME && !WEDGED &&
	    memcmp(gpa(RAM_SIZE - ETH_FRAME), frame, ETH_FRAME) == 0,
	    "rx: a frame fills a buffer ending at RAM's end, whole");
}

/*
 * A hang-up behind frames, with chains posted: POLLIN is armed, so the
 * frames ahead of the hang-up land, then EOF takes the link down and
 * fills no chain.  A barrier frame first, so the io thread is polling
 * with POLLIN armed when the peer closes.  (With no chain posted, a
 * hang-up drops what the tap still held; that is not this case.)
 */
static void
test_rx_hangup(void)
{
	static const uint8_t	bar[20] = "the barrier frame!!";
	static const uint8_t	a[40] = "the first frame ahead of the hang-up";
	static const uint8_t	b[41] = "the second frame ahead of the hang-up";
	int			i;

	peer_fd = session_open();
	for (i = 0; i < 4; i++)
		(void)rx_post(RXBUF);
	peer_send(peer_fd, bar, sizeof(bar));
	(void)wait_used(VNET_RXQ, 1);
	peer_send(peer_fd, a, sizeof(a));
	peer_send(peer_fd, b, sizeof(b));
	(void)close(peer_fd);
	peer_fd = -1;
	tally_check(wait_used(VNET_RXQ, 3) && rx_check(bar, sizeof(bar)) &&
	    rx_check(a, sizeof(a)) && rx_check(b, sizeof(b)),
	    "rx: frames ahead of a hang-up land before the link goes down");
	for (i = 0; i < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; i++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1 && used_idx(VNET_RXQ) == 3,
	    "rx: EOF takes the link down and fills no chain");
	dev_stop();
}

/*
 * An rx queue that is not live -- the driver cleared DRIVER_OK over a
 * posted chain -- is not polled: a frame waits, and the io thread does
 * not spin on a POLLIN it may not serve.  The status write that makes
 * the queue live again wakes it, with no kick, and the frame lands.
 */
static void
test_rx_not_live(void)
{
	static const uint8_t	f[30] = "a frame for a queue not live";
	int			peer;

	peer = session_open();
	(void)rx_post(RXBUF);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	peer_send(peer, f, sizeof(f));
	tally_check(cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS &&
	    used_idx(VNET_RXQ) == 0,
	    "rx: a chain on a queue not live is not served, no spin");
	reg_write(R_STATUS, STATUS_LIVE);
	tally_check(wait_used(VNET_RXQ, 1) && rx_check(f, sizeof(f)),
	    "rx: DRIVER_OK again wakes the io thread; the frame lands");
	dev_stop();
}

/*
 * A read that fails with an error but EAGAIN and EINTR is a dead link:
 * the tap closes, the chain stays posted, the guest runs on, and the io
 * thread does not spin on the error.
 */
static void
test_rx_error(void)
{
	static const uint8_t	f[22] = "a read that will fail";
	int			i;

	peer_fd = session_open();
	__atomic_store_n(&readv_err, EIO, __ATOMIC_SEQ_CST);
	(void)rx_post(RXBUF);
	peer_send(peer_fd, f, sizeof(f));
	for (i = 0; i < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; i++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1 && used_idx(VNET_RXQ) == 0 &&
	    vmm_halt == 0 && !WEDGED &&
	    cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS,
	    "rx: a read error is a dead link: the tap closes, no spin");
	dev_stop();
}

/*
 * A reset while a read is filling a chain: the io thread reads under the
 * lock, so the status-0 write that tears the ring down waits for the
 * read to finish, and no used element lands in a ring of size 0 -- on
 * aarch64 that is a silent write at GPA 0, not a trap, so a canary
 * there is the witness.  Deterministic: the read is held open while the
 * write is made.  Then resets raced against traffic, as a soak.
 */
static void
test_rx_reset(void)
{
	static uint8_t	frame[64];
	struct timespec	until;
	uint8_t		zero[CANARY_LEN];
	int		peer, i, done, begun;

	peer = session_open();
	memset(frame, 0x42, sizeof(frame));
	memset(zero, 0, sizeof(zero));
	memset(gpa(0), 0, CANARY_LEN);
	if (sem_init(&readv_begun, 0, 0) != 0)
		err(1, "sem_init");
	__atomic_store_n(&readv_done, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&readv_armed, 1, __ATOMIC_SEQ_CST);
	(void)rx_post(RXBUF);
	peer_send(peer, frame, sizeof(frame));
	(void)clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += WAIT_MS / 1000;
	begun = sem_timedwait(&readv_begun, &until) == 0;
	if (!begun)		/* no read came: disarm before the destroy */
		__atomic_store_n(&readv_armed, 0, __ATOMIC_SEQ_CST);
	reg_write(R_STATUS, 0);
	done = __atomic_load_n(&readv_done, __ATOMIC_SEQ_CST);
	tally_check(begun && done && memcmp(gpa(0), zero, CANARY_LEN) == 0,
	    "rx: a reset waits for the read filling a chain to finish");
	(void)poll(NULL, 0, DRAIN_QUIET_MS);
	tally_check(reg_read(R_INT_STATUS) == 0,
	    "rx: the pass the reset cut raises no interrupt on the new device");
	(void)sem_destroy(&readv_begun);

	for (i = 0; i < RESET_ROUNDS; i++) {
		driver_up();
		(void)rx_post(RXBUF);
		peer_send(peer, frame, sizeof(frame));
		reg_write(R_STATUS, 0);
	}
	driver_up();
	(void)rx_post(RXBUF);
	peer_send(peer, frame, 20);
	for (i = 0; i < WAIT_MS && used_idx(VNET_RXQ) == 0; i++)
		(void)poll(NULL, 0, 1);
	tally_check(!WEDGED && vmm_halt == 0 && used_idx(VNET_RXQ) >= 1 &&
	    memcmp(gpa(0), zero, CANARY_LEN) == 0,
	    "rx: resets under traffic touch no dead ring, and service resumes");
	dev_stop();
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
	tally_check(used_idx(VNET_TXQ) == 1,
	    "tx: the chain returns inside the notify");
	used_elem(VNET_TXQ, 0, &id, &len);
	tally_check(id == 0 && len == 0,
	    "tx: used len is 0 for a readable chain");
	n = peer_recv(peer, got, sizeof(got));
	tally_check(n == 200 && memcmp(got, frame, 200) == 0,
	    "tx: the frame reaches the tap without its header");
	tally_check(reg_read(R_INT_STATUS) == INT_VRING,
	    "tx: the interrupt fires");
	reg_write(R_INT_ACK, INT_VRING);

	/* The driver may opt out of the tx interrupt. */
	avail_flags(VNET_TXQ, AVAIL_F_NO_INTERRUPT);
	tx_frame(1, frame, 60);
	tally_check(used_idx(VNET_TXQ) == 2 && reg_read(R_INT_STATUS) == 0,
	    "tx: no interrupt when the driver opted out");
	n = peer_recv(peer, got, sizeof(got));
	tally_check(n == 60 && memcmp(got, frame, 60) == 0,
	    "tx: the opted-out frame arrives");
	avail_flags(VNET_TXQ, 0);

	/* Header in one descriptor, frame in the next. */
	memset(gpa(TX_BUF(2)), 0, HDR);
	memcpy(gpa(TX_BUF(2)) + HDR, frame, 80);
	desc_set(VNET_TXQ, 2, TX_BUF(2), HDR, DESC_F_NEXT, 3);
	desc_set(VNET_TXQ, 3, TX_BUF(2) + HDR, 80, 0, 0);
	avail_push(VNET_TXQ, 2);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 3,
	    "tx: a header-then-frame chain returns");
	n = peer_recv(peer, got, sizeof(got));
	tally_check(n == 80 && memcmp(got, frame, 80) == 0,
	    "tx: the split header is stripped, the frame whole");

	/* The header split across two descriptors, with an empty one between.
	 * The chain reads 4 + 0 + 204 = 208 bytes: 12 header, 196 frame. */
	memcpy(gpa(TX_BUF(4)), frame, 208);
	desc_set(VNET_TXQ, 4, TX_BUF(4), 4, DESC_F_NEXT, 5);
	desc_set(VNET_TXQ, 5, TX_BUF(4) + 4, 0, DESC_F_NEXT, 6);
	desc_set(VNET_TXQ, 6, TX_BUF(4) + 4, HDR - 4 + 196, 0, 0);
	avail_push(VNET_TXQ, 4);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 4,
	    "tx: a header split across descriptors returns");
	n = peer_recv(peer, got, sizeof(got));
	tally_check(n == 196 && memcmp(got, frame + HDR, 196) == 0,
	    "tx: the frame is what follows the 12th byte, wherever it falls");

	/* A frame that ends exactly at the top of RAM. */
	memset(gpa(RAM_SIZE - HDR - MINF), 0, HDR);
	memcpy(gpa(RAM_SIZE - MINF), "ends-at-the-to", MINF);
	desc_set(VNET_TXQ, 7, RAM_SIZE - HDR - MINF, HDR + MINF, 0, 0);
	avail_push(VNET_TXQ, 7);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 5 && !WEDGED,
	    "tx: a frame ending at RAM's end serves");
	n = peer_recv(peer, got, sizeof(got));
	tally_check(n == MINF && memcmp(got, "ends-at-the-to", MINF) == 0,
	    "tx: that frame reaches the tap");

	/* A chain shorter than the mandatory header: dropped, not hostile. */
	desc_set(VNET_TXQ, 8, TX_BUF(8), HDR - 1, 0, 0);
	avail_push(VNET_TXQ, 8);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 6 && !WEDGED,
	    "tx: a chain too short for the header drops, returns its buffer");

	/* The largest frame, 1518 bytes, is sent; one byte more is not. */
	tx_frame(12, frame, FMAX);
	tally_check(used_idx(VNET_TXQ) == 7 &&
	    peer_recv(peer, got, sizeof(got)) == FMAX &&
	    memcmp(got, frame, FMAX) == 0,
	    "tx: a 1518-byte frame is sent whole");

	/* A frame larger than the wire allows: dropped, not hostile. */
	desc_set(VNET_TXQ, 9, TX_BUF(9), HDR + FMAX + 1, 0, 0);
	avail_push(VNET_TXQ, 9);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == 8 && !WEDGED,
	    "tx: an oversize frame drops, returns its buffer");
	tx_frame(10, frame, MINF);
	tally_check(used_idx(VNET_TXQ) == 9 &&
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
	tally_check(used_idx(VNET_TXQ) == 11 && !WEDGED,
	    "tx: an empty and a 13-byte frame drop, their buffers return");
	tx_frame(13, frame + 1, MINF);
	n = peer_recv(peer, got, sizeof(got));
	tally_check(used_idx(VNET_TXQ) == 12 && n == MINF &&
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
	tally_check(used_idx(VNET_TXQ) == 1 && !WEDGED &&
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
	tally_check(used_idx(VNET_TXQ) == 0 && avail_idx[VNET_TXQ] == 0 &&
	    !WEDGED,
	    "tx: the used index wraps with the avail index");
	tx_frame(0, (const uint8_t *)"wrap-wrap-wrap", MINF);
	tally_check(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "tx: service continues past the wrap");

	/* The smallest ring. */
	negotiate(VNET_F_MAC, VF_VERSION_1);
	(void)queue_setup(0, QNUM, Q_DESC(0), Q_AVAIL(0), Q_USED(0));
	tally_check(queue_setup(1, 1, Q_DESC(1), Q_AVAIL(1), Q_USED(1)) == 1,
	    "tx: a ring of one is a valid size");
	reg_write(R_STATUS, STATUS_LIVE);
	tx_frame(0, (const uint8_t *)"ring-of-one-01", MINF);
	tally_check(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "tx: a ring of one serves");
	desc_set(VNET_TXQ, 0, TX_BUF(0), 1, DESC_F_NEXT, 0);
	avail_push(VNET_TXQ, 0);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "tx: a chain longer than a ring of one is hostile");
}

/*
 * A tx chain whose descriptor lengths sum past 4 GiB.  Each descriptor
 * is inside RAM, so vq_chain accepts it; only the total is enormous.  A
 * 32-bit total would wrap under the size guard and hand writev a
 * multi-gigabyte frame.  Summed in 64 bits the frame is refused as
 * oversize: the chain returns, nothing is sent, the guest is not
 * wedged.  It needs guest RAM large enough for one descriptor to be
 * multi-gigabyte, so it runs against its own oversized mapping,
 * restored afterwards.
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
	tally_check(used_idx(VNET_TXQ) == 1 && !WEDGED && vmm_halt == 0,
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
	int		peer, i, drained, stale;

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
	tally_check(used_idx(VNET_TXQ) != avail_idx[VNET_TXQ] && !WEDGED,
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
	tally_check(used_idx(VNET_TXQ) == avail_idx[VNET_TXQ] && !WEDGED,
	    "tx: the parked backlog drains as the tap is read");
	tally_check(drained > 0,
	    "tx: the parked frames actually crossed the wire");

	/*
	 * A tx queue READY drops the parked iovec.  The chains are still in
	 * the guest's avail ring, so on the guest's next kick they are
	 * taken again, afresh: each frame crosses once, and the backlog
	 * drains.
	 */
	dev_stop();
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, frame, PARK_FLEN);
	reg_write(R_QUEUE_SEL, VNET_TXQ);
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	for (drained = 0; drained < PARK_FRAMES &&
	    peer_recv(peer, got, sizeof(got)) > 0; drained++)
		continue;
	drained += peer_drain(peer, 0x5a, NULL);	/* anything extra */
	tally_check(!WEDGED && drained == PARK_FRAMES &&
	    used_idx(VNET_TXQ) == avail_idx[VNET_TXQ],
	    "tx: a READY over a parked chain: every frame crosses once");

	/*
	 * A reset over a parked chain drops its iovec with the ring.  The
	 * guest reuses its buffers after a reset; a stale iovec would send
	 * what they hold now, and return a head the new ring never posted.
	 */
	dev_stop();
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, frame, PARK_FLEN);
	reg_write(R_STATUS, 0);
	for (i = 0; i < PARK_FRAMES; i++)
		memset(gpa(TX_BUF(i)), 0xbb, HDR + PARK_FLEN);
	driver_up();
	(void)peer_drain(peer, 0xbb, &stale);
	tally_check(stale == 0 && used_idx(VNET_TXQ) == 0,
	    "tx: after a reset nothing stale is sent, no old head returns");
	tx_frame(0, (const uint8_t *)"after-a-reset!", MINF);
	tally_check(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF &&
	    memcmp(got, "after-a-reset!", MINF) == 0,
	    "tx: the new ring serves its own first frame");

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
	(void)peer_drain(peer, 0x5a, NULL);
	tally_check(cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS && !WEDGED,
	    "tx: a parked chain on a queue not live does not spin");
	/* DRIVER_OK again, no kick: the status write wakes the io thread. */
	reg_write(R_STATUS, STATUS_LIVE);
	for (i = 0; i < WAIT_MS && used_idx(VNET_TXQ) != avail_idx[VNET_TXQ];
	    i++) {
		while (recv(peer, got, sizeof(got), MSG_DONTWAIT) > 0)
			continue;
		(void)poll(NULL, 0, 1);
	}
	tally_check(used_idx(VNET_TXQ) == avail_idx[VNET_TXQ] && !WEDGED,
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
	for (i = 0; i < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; i++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1 && vmm_halt == 0 && !WEDGED &&
	    cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS,
	    "tap: a hang-up before the driver is up reaps the tap, no spin");
	dev_stop();

	/*
	 * The link drops under a parked chain: the chain and those behind
	 * it return, as frames to an unplugged NIC vanish, so the guest's
	 * tx never waits for a POLLOUT that will not come.
	 */
	peer = dev_start(2048);
	driver_up();
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)i, (const uint8_t *)big, PARK_FLEN);
	(void)close(peer);
	peer_fd = -1;
	tally_check(wait_used(VNET_TXQ, avail_idx[VNET_TXQ]) && !WEDGED,
	    "tap: a hang-up returns the parked chain and the backlog");
	dev_stop();

	/* EOF on the tap with the driver up: the io thread reaps it. */
	peer = session_open();
	(void)rx_post(RXBUF);
	(void)close(peer);
	peer_fd = -1;
	/* The io thread sees the hang-up and reaps the tap. */
	for (i = 0; i < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; i++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1 && vmm_halt == 0 && !WEDGED,
	    "tap: the tap's hang-up does not halt the guest");
	tx_frame(0, (const uint8_t *)"void-void-void", MINF);
	tally_check(used_idx(VNET_TXQ) == 1 && !WEDGED,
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
	tally_check(used_idx(VNET_TXQ) == 1 && !WEDGED && vmm_halt == 0,
	    "tap: a failed tx write drops the link, not the guest");
	/* The io thread wakes on the flag and reaps the tap. */
	for (i = 0; i < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; i++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1,
	    "tap: the io thread reaps a tap a failed write flagged");
	tx_frame(1, (const uint8_t *)"more-more-more", MINF);
	tally_check(wait_used(VNET_TXQ, 2) && !WEDGED,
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
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE - 4, 4, data, 0) == 0 &&
	    vnet_mmio(&vm, VNET_MMIO_BASE + VNET_MMIO_SIZE, 4, data, 0) == 0 &&
	    vnet_mmio(&vm, 0, 4, data, 1) == 0,
	    "window: addresses outside it are not ours");
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 1, data, 0) == 1 &&
	    data[0] == 0 && data[1] == 0xaa,
	    "window: a 1-byte control read is ours and reads zero, no more");
	memset(data, 0xaa, sizeof(data));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 8, data, 0) == 1 &&
	    data[7] == 0, "window: an 8-byte control read is ours and reads zero");
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_MAGIC, 4096, data,
	    0) == 1,
	    "window: an over-long access inside the window is ours, ignored");

	driver_up();
	memset(data, 0, sizeof(data));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_STATUS, 1, data,
	    1) == 1 &&
	    reg_read(R_STATUS) == STATUS_LIVE,
	    "window: a 1-byte control write is ours and changes nothing");

	/* The config space is read at its natural width, and read-only. */
	memset(data, 0xaa, sizeof(data));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 2, data,
	    0) == 1 &&
	    (data[0] & 0x03) == 0x02,
	    "window: a 2-byte config read returns MAC bytes");
	memset(data, 0xaa, sizeof(data));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC_LEN,
	    4,
	    data, 0) == 1 && data[0] == 0 && data[3] == 0,
	    "window: config past the MAC reads zero");
	data[0] = 0xff;
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 1, data, 1) == 1,
	    "window: a config write is accepted and ignored");
	memset(data, 0, sizeof(data));
	(void)vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG, 1, data, 0);
	tally_check((data[0] & 0x03) == 0x02,
	    "window: the config write changed nothing");

	/* Writes to a queue we lack, and a stray notify, do nothing. */
	reg_write(R_QUEUE_SEL, 9);
	reg_write(R_QUEUE_NUM, 3);
	reg_write(R_QUEUE_DESC_LO, 1);
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, 5);
	reg_write(R_CONFIG_GEN, 0x1);		/* an unhandled control register */
	tally_check(reg_read(R_QUEUE_READY) == 0 &&
	    reg_read(R_STATUS) == STATUS_LIVE,
	    "window: geometry on a queue we lack, and a stray notify, do nothing");

	memset(data, 0, sizeof(data));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_STATUS, 4, data,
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
	static uint8_t	got[FMAX];
	size_t		i;
	int		peer;

	peer = session_open();
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		reg_write(R_QUEUE_SEL, VNET_TXQ);
		reg_write((uint64_t)regs[i].reg, 0xdead0001);
		tx_frame((uint16_t)i, (const uint8_t *)"live-live-live", MINF);
		tally_check(used_idx(VNET_TXQ) == i + 1 && !WEDGED &&
		    peer_recv(peer, got, sizeof(got)) == MINF,
		    "%s", regs[i].name);
	}

	/* READY 0 stops service; READY 1 re-checks what is stored. */
	reg_write(R_QUEUE_SEL, VNET_TXQ);
	reg_write(R_QUEUE_READY, 0);
	tx_frame(10, (const uint8_t *)"off-off-off-of", MINF);
	tally_check(used_idx(VNET_TXQ) == i && !WEDGED,
	    "geometry: READY 0 on a live queue stops service");
	reg_write(R_QUEUE_READY, 1);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(used_idx(VNET_TXQ) == i + 1 &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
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
	const struct {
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
	tally_check((reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) == 0,
	    "hostile: the driver cannot set NEEDS_RESET on itself");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		negotiate(VNET_F_MAC, VF_VERSION_1);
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
	/* The recovery frame differs from f in both length and content, so
	 * the two cannot pass for each other. */
	static const uint8_t	r[20] = "recovery-20-bytes!!";
	size_t			i;
	int			peer, ok;

	peer = session_open();
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		driver_up();
		vmm_halt = 0;
		desc_set(VNET_RXQ, 0, bad[i].addr, bad[i].len, bad[i].flags,
		    bad[i].next);
		avail_push(VNET_RXQ, bad[i].head);
		reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
		peer_send(peer, f, sizeof(f));
		tally_check(wait_wedged() && vmm_halt == VMM_HALT_HOSTILE,
		    "%s", bad[i].name);
		/*
		 * The liar was wedged before a byte was read, so its frame
		 * is still on the wire: an honest ring after the reset
		 * receives that frame, whole, then its own.
		 */
		driver_up();
		(void)rx_post(RXBUF);
		ok = wait_used(VNET_RXQ, 1) && rx_check(f, sizeof(f));
		(void)rx_post(RXBUF);
		peer_send(peer, r, sizeof(r));
		tally_check(ok && wait_used(VNET_RXQ, 2) && rx_check(r,
		    sizeof(r)),
		    "hostile: after a reset the waiting frame, then its own");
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
	tally_check(WEDGED, "hostile: NEEDS_RESET survives a status rewrite");
	tx_frame(0, (const uint8_t *)"wedged-no-no-1", MINF);
	tally_check(used_idx(VNET_TXQ) == 0,
	    "hostile: a wedged device returns no chains");
	reg_write(R_STATUS, 0);
	tally_check(reg_read(R_STATUS) == 0, "hostile: only reset clears it");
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
		tally_check(WEDGED && used_idx(VNET_TXQ) == 0 &&
		    vmm_halt == VMM_HALT_HOSTILE, "%s", bad[i].name);
		driver_up();
		tx_frame(0, (const uint8_t *)"ok-ok-ok-ok-ok", MINF);
		tally_check(peer_recv(peer, got, sizeof(got)) == MINF &&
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
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE,
	    "hostile: a tx avail index jump wedges the device");

	driver_up();
	vmm_halt = 0;
	tx_frame(0, (const uint8_t *)"idx-frame-0001", MINF);
	tx_frame(1, (const uint8_t *)"idx-frame-0002", MINF);
	tx_frame(2, (const uint8_t *)"idx-frame-0003", MINF);
	tally_check(used_idx(VNET_TXQ) == 3 &&
	    peer_recv(peer, got, sizeof(got)) == MINF &&
	    peer_recv(peer, got, sizeof(got)) == MINF &&
	    peer_recv(peer, got, sizeof(got)) == MINF,
	    "hostile: three chains served before the index goes backwards");
	st16(Q_AVAIL(VNET_TXQ) + VRING_AVAIL_IDX, 1);
	reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE &&
	    used_idx(VNET_TXQ) == 3,
	    "hostile: a tx avail index behind the served chains wedges");

	/* The rx avail ring lies the same way, on its own queue. */
	driver_up();
	vmm_halt = 0;
	(void)rx_post(RXBUF);
	next_used = 0;
	st16(Q_AVAIL(VNET_RXQ) + VRING_AVAIL_IDX, (uint16_t)(QNUM + 2));
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	peer_send(peer, (const uint8_t *)"rx", 2);
	tally_check(wait_wedged() && vmm_halt == VMM_HALT_HOSTILE,
	    "hostile: an rx avail index jump wedges the device");
	dev_stop();
}

/* --- cases: a real tap ---------------------------------------------------- */

/* A frame of flen bytes: broadcast, our ethertype, then a pattern. */
static void
tap_frame(uint8_t *f, uint32_t flen, uint8_t seed)
{
	uint32_t	i;

	memset(f, 0xff, 6);
	memset(f + 6, 0x02, 6);
	f[12] = TAP_ETYPE >> 8;
	f[13] = TAP_ETYPE & 0xff;
	for (i = 14; i < flen; i++)
		f[i] = (uint8_t)(i * 7 + seed);
}

/* Receive, on the packet socket, the next frame of ours; its length. */
static ssize_t
tap_capture(int ps, uint8_t *buf, size_t n)
{
	struct pollfd	pfd;
	ssize_t		nr;

	pfd.fd = ps;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		if (poll(&pfd, 1, WAIT_MS) <= 0)
			return (0);
		nr = recv(ps, buf, n, 0);
		if (nr >= 14 && buf[12] == (TAP_ETYPE >> 8) &&
		    buf[13] == (TAP_ETYPE & 0xff))
			return (nr);
	}
}

/*
 * Wait for the next used rx element; the frame length it reports, and
 * UINT32_MAX when none comes, or it is not the chain slot posted for it,
 * or it holds a frame not ours -- IPv6 is off and the packet socket
 * ignores its own sends, so nothing else is on this wire.
 */
static uint32_t
tap_rx(uint16_t slot)
{
	uint32_t	id, len;
	uint8_t		*f;

	if (!wait_used(VNET_RXQ, (uint16_t)(next_used + 1)))
		return (UINT32_MAX);
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	f = gpa(RX_BUF(id)) + HDR;
	if (id != slot || (len != 0 && (len < HDR + 14 ||
	    f[12] != (TAP_ETYPE >> 8) || f[13] != (TAP_ETYPE & 0xff))))
		return (UINT32_MAX);
	return (len);
}

/* Host to guest: one frame of ours by the packet socket, then tap_rx. */
static uint32_t
tap_send_rx(int ps, uint16_t slot, const uint8_t *f, uint32_t flen)
{
	if (send(ps, f, flen, 0) != (ssize_t)flen)
		err(1, "tap: send %u", flen);
	return (tap_rx(slot));
}

/*
 * The device on a real tap, in a child in a user and network namespace
 * of its own, so no privilege is needed and the host is not touched.
 * The SEQPACKET wire the other cases use takes frames a tap refuses;
 * this leg is the tap.  A packet socket on the tap's interface is the
 * host side.  The child counts its own cases and runs under a watchdog
 * of its own (an alarm is not inherited).  Returns 0 when every case
 * passed, 1 when one failed, TAP_SKIP when the box gives no namespace,
 * no tun, or no way to turn IPv6 off on the tap.
 */
static int
real_tap(void)
{
	static uint8_t		f[TAP_MTU_BIG + 14], got[TAP_MTU_BIG + 14];
	struct sockaddr_ll	sll;
	struct ifreq		ifr;
	uint16_t		slot;
	int			fd, ps, ctl, v6, one = 1, fails0;

	fails0 = tally_failed();
	(void)alarm(TAP_WATCHDOG_S);
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
		return (TAP_SKIP);
	fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return (TAP_SKIP);
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", TAP_NAME);
	if (ioctl(fd, TUNSETIFF, &ifr) != 0)
		return (TAP_SKIP);
	/* IPv6 off before the link is up: no frames of the kernel's own. */
	v6 = open("/proc/sys/net/ipv6/conf/" TAP_NAME "/disable_ipv6",
	    O_WRONLY | O_CLOEXEC);
	/* IPv6 here, and no way to turn it off: skip.  No IPv6: go on. */
	if (v6 < 0 && access("/proc/sys/net/ipv6", F_OK) == 0)
		return (TAP_SKIP);
	if (v6 >= 0) {
		if (write(v6, "1", 1) != 1)
			return (TAP_SKIP);
		(void)close(v6);
	}
	ctl = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	ps = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
	if (ctl < 0 || ps < 0 || ioctl(ctl, SIOCGIFFLAGS, &ifr) != 0 ||
	    setsockopt(ps, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one,
	    sizeof(one)) != 0)
		err(1, "tap: sockets");
	ifr.ifr_flags |= IFF_UP;
	if (ioctl(ctl, SIOCSIFFLAGS, &ifr) != 0 ||
	    ioctl(ctl, SIOCGIFINDEX, &ifr) != 0)
		err(1, "tap: up");
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = ifr.ifr_ifindex;
	if (bind(ps, (struct sockaddr *)&sll, sizeof(sll)) != 0)
		err(1, "tap: bind");

	if (vnet_start(&vm, fd, 0, 0) != 0)
		errx(1, "tap: vnet_start");
	driver_up();

	/* Guest to host: a 1514- and a 1518-byte frame, by writev. */
	tap_frame(f, ETH_FRAME, 1);
	tx_frame(0, f, ETH_FRAME);
	tally_check(tap_capture(ps, got, sizeof(got)) == ETH_FRAME &&
	    memcmp(got, f, ETH_FRAME) == 0,
	    "tap: a 1514-byte frame crosses a real tap whole");
	tap_frame(f, FMAX, 6);
	tx_frame(1, f, FMAX);
	tally_check(tap_capture(ps, got, sizeof(got)) == FMAX &&
	    memcmp(got, f, FMAX) == 0,
	    "tap: a 1518-byte frame crosses a real tap whole");

	/*
	 * A runt the tap would refuse (EINVAL) drops; the link stays up.
	 * A frame from the host through the io thread is the barrier: the
	 * io thread reaps a flagged tap before it polls, so a link the
	 * runt took down would fail here, not later.
	 */
	tx_frame(2, f, MINF - 1);
	slot = rx_post(LINUX_RXBUF);
	tap_frame(f, 60, 2);
	tally_check(tap_send_rx(ps, slot, f, 60) == HDR + 60,
	    "tap: after a 13-byte frame the link is up, host to guest");
	tx_frame(3, f, 60);
	tally_check(tap_capture(ps, got, sizeof(got)) == 60 &&
	    memcmp(got, f, 60) == 0,
	    "tap: after a 13-byte frame the link is up, guest to host");

	/* Host to guest: 1514 bytes into exactly a Linux buffer. */
	slot = rx_post(LINUX_RXBUF);
	tap_frame(f, ETH_FRAME, 3);
	tally_check(tap_send_rx(ps, slot, f, ETH_FRAME) == HDR + ETH_FRAME &&
	    memcmp(gpa(RX_BUF(slot)) + HDR, f, ETH_FRAME) == 0,
	    "tap: a 1514-byte frame lands whole in a 12 + 1518 buffer");

	/*
	 * A tap whose MTU lets a frame larger than the chain through: the
	 * read reaches the sink byte, and the frame is dropped, never cut.
	 * Then a frame that fits still lands.
	 */
	ifr.ifr_mtu = TAP_MTU_BIG;
	if (ioctl(ctl, SIOCSIFMTU, &ifr) != 0)
		err(1, "tap: mtu");
	slot = rx_post(LINUX_RXBUF);
	tap_frame(f, 1600, 4);
	tally_check(tap_send_rx(ps, slot, f, 1600) == 0,
	    "tap: a frame larger than the chain is dropped, not cut");
	slot = rx_post(RXBUF);
	tap_frame(f, 100, 5);
	tally_check(tap_send_rx(ps, slot, f, 100) == HDR + 100 &&
	    memcmp(gpa(RX_BUF(slot)) + HDR, f, 100) == 0,
	    "tap: after the drop a frame that fits lands");

	/* The largest frame fills a Linux buffer; one byte more drops. */
	slot = rx_post(LINUX_RXBUF);
	tap_frame(f, FMAX, 7);
	tally_check(tap_send_rx(ps, slot, f, FMAX) == HDR + FMAX &&
	    memcmp(gpa(RX_BUF(slot)) + HDR, f, FMAX) == 0,
	    "tap: a 1518-byte frame lands whole in a 12 + 1518 buffer");
	slot = rx_post(RXBUF);		/* room: only the cap can drop it */
	tap_frame(f, FMAX + 1, 8);
	tally_check(tap_send_rx(ps, slot, f, FMAX + 1) == 0,
	    "tap: a 1519-byte frame is dropped, not cut");

	vnet_stop();
	(void)close(ps);
	(void)close(ctl);
	return (tally_failed() != fails0);
}

static void
test_real_tap(void)
{
	pid_t		 pid;
	int		 status = 0;

	(void)fflush(stderr);
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0)
		exit(real_tap());
	/* The child's watchdog fires first, so it ends with a named FAIL. */
	(void)alarm(TAP_WATCHDOG_S + 10);
	if (waitpid(pid, &status, 0) != pid)
		err(1, "waitpid");
	(void)alarm(WATCHDOG_S);
	if (WIFEXITED(status) && WEXITSTATUS(status) == TAP_SKIP) {
		tally_skip_note(1, "tap: the real tap leg: no user and network "
		    "namespace, no tun, or IPv6 not settable here");
		return;
	}
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "tap: every case on the real tap passed");
}

/* --- cases: the net VM's uplink (-L) -------------------------------------- */

/* The driver's view of one device, swapped in and out by drv_swap. */
struct drv_state {
	uint64_t	base;
	int		q_off;
	uint16_t	avail_idx[VNET_NQUEUES];
	uint16_t	next_used, next_post;
};

static void
drv_swap(struct drv_state *s)
{
	struct drv_state	t;

	t.base = dev_base;
	t.q_off = q_off;
	memcpy(t.avail_idx, avail_idx, sizeof(t.avail_idx));
	t.next_used = next_used;
	t.next_post = next_post;
	dev_base = s->base;
	q_off = s->q_off;
	memcpy(avail_idx, s->avail_idx, sizeof(avail_idx));
	next_used = s->next_used;
	next_post = s->next_post;
	*s = t;
}

#define UPL_NAME	"swmupl0"		/* the uplink's link: a tap */
#define UPL_MTU_SMALL	1000			/* a frame past it: EMSGSIZE */

static const uint8_t	upl_mac[6] = { 0x52, 0x54, 0x00, 0xab, 0xcd, 0xef };
/* A MAC of the plan's (02:00), which the uplink refuses. */
static const uint8_t	plan_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x05 };

/* A frame to the uplink's MAC, len bytes, seed after the header. */
static void
upl_frame(uint8_t *f, uint32_t flen, uint8_t seed)
{
	uint32_t	i;

	memcpy(f, upl_mac, 6);
	memcpy(f + 6, "\x52\x54\x00\x11\x22\x33", 6);
	f[12] = TAP_ETYPE >> 8;
	f[13] = TAP_ETYPE & 0xff;
	for (i = 14; i < flen; i++)
		f[i] = (uint8_t)(seed + i);
}

/* A frame out of the tap's fd within ms, of ethertype type: its length,
 * or 0. */
static ssize_t
upl_wire_type(int tap, uint16_t type, uint8_t *buf, size_t n, int ms)
{
	struct pollfd	pfd;
	ssize_t		nr;

	pfd.fd = tap;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		if (poll(&pfd, 1, ms) <= 0)
			return (0);
		nr = read(tap, buf, n);
		if (nr >= 14 && buf[12] == type >> 8 &&
		    buf[13] == (type & 0xff))
			return (nr);
		if (nr <= 0)
			return (0);
	}
}

/* The same, of ours (TAP_ETYPE). */
static ssize_t
upl_wire(int tap, uint8_t *buf, size_t n, int ms)
{
	return (upl_wire_type(tap, TAP_ETYPE, buf, n, ms));
}

/* The link up or down, by its flags. */
static int
upl_updown(int ctl, int up)
{
	struct ifreq	ifr;

	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", UPL_NAME);
	if (ioctl(ctl, SIOCGIFFLAGS, &ifr) != 0)
		return (-1);
	ifr.ifr_flags = up ? ifr.ifr_flags | IFF_UP : ifr.ifr_flags & ~IFF_UP;
	return (ioctl(ctl, SIOCSIFFLAGS, &ifr));
}

/*
 * A packet socket on the uplink's link, as net_uplink_open makes it but
 * for the filter and the netns: protocol 0, outgoing ignored, then the
 * bind.  type SOCK_DGRAM or bound 0 makes one the device must refuse.
 */
static int
upl_socket(int type, int bound)
{
	struct sockaddr_ll	sll;
	int			ps, one = 1;

	if ((ps = socket(AF_PACKET, type | SOCK_CLOEXEC, 0)) == -1)
		err(1, "uplink: packet socket");
	(void)setsockopt(ps, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one,
	    sizeof(one));
	if (!bound)
		return (ps);
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = (int)if_nametoindex(UPL_NAME);
	if (bind(ps, (struct sockaddr *)&sll, sizeof(sll)) != 0)
		err(1, "uplink: bind");
	return (ps);
}

/*
 * The flap under the trunk's own filter, in a child: the device on the
 * uplink, its driver up, a chain posted, then vmm_seccomp_install(1);
 * the parent takes the link down and up and sends a frame; the frame
 * must land.  The child says 'R' when ready and waits for 'G'.  0 when
 * it landed; a filter that kills the device's reading of the link's
 * error ends it SIGSYS.
 */
static void __attribute__((__noreturn__))
upl_flap_child(int ps, int rd, int wr)
{
	static uint8_t	f[256];
	uint16_t	slot;
	char		c = 'R';

	if (vnet_uplink(&vm, ps) != 0)
		_exit(2);
	dev_base = VUPL_MMIO_BASE;
	q_off = 2;
	driver_up();
	slot = rx_post(RXBUF);
	if (vmm_seccomp_install(1, -1, NULL, 0, 0, NULL, 0) != 0)
		_exit(3);
	if (write(wr, &c, 1) != 1 || read(rd, &c, 1) != 1 || c != 'G')
		_exit(4);
	upl_frame(f, 100, 9);
	if (!wait_used(VNET_RXQ, 1) || !rx_check(f, 100))
		_exit(5);
	(void)slot;
	_exit(0);
}

/*
 * The uplink's link in a user and network namespace of its own: a tap
 * named UPL_NAME with mac, IFF flags more, IPv6 off, up; *tap its descriptor, *ctl an
 * AF_INET socket for its ioctls, *ifr its name.  TAP_SKIP when the box
 * gives no namespace or tun.
 */
static int
upl_tap(int *tap, int *ctl, struct ifreq *ifr, const uint8_t *mac, int flags)
{
	int	v6;

	if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
		return (TAP_SKIP);
	if ((*tap = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) < 0)
		return (TAP_SKIP);
	memset(ifr, 0, sizeof(*ifr));
	ifr->ifr_flags = IFF_TAP | IFF_NO_PI | flags;
	(void)snprintf(ifr->ifr_name, sizeof(ifr->ifr_name), "%s", UPL_NAME);
	if (ioctl(*tap, TUNSETIFF, ifr) != 0)
		return (TAP_SKIP);
	v6 = open("/proc/sys/net/ipv6/conf/" UPL_NAME "/disable_ipv6",
	    O_WRONLY | O_CLOEXEC);
	if (v6 >= 0) {
		if (write(v6, "1", 1) != 1)
			return (TAP_SKIP);
		(void)close(v6);
	}
	if ((*ctl = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		err(1, "uplink: socket");
	ifr->ifr_hwaddr.sa_family = 1;		/* ARPHRD_ETHER */
	memcpy(ifr->ifr_hwaddr.sa_data, mac, 6);
	if (ioctl(*ctl, SIOCSIFHWADDR, ifr) != 0 || upl_updown(*ctl, 1) != 0)
		err(1, "uplink: the link");
	return (0);
}

static int
real_uplink(void)
{
	static uint8_t		f[2048], got[2048];
	struct drv_state	other;
	struct ifreq		ifr;
	uint8_t			mac[6];
	uint16_t		slot;
	pid_t			pid;
	int			tap, ctl, ps, sv[2], pr[2], pg[2], st, i;
	int			fails0;
	char			c;

	fails0 = tally_failed();
	(void)alarm(TAP_WATCHDOG_S);
	if (upl_tap(&tap, &ctl, &ifr, plan_mac, 0) != 0)
		return (TAP_SKIP);

	/* Refused: not a packet socket, not SOCK_RAW, bound to nothing, a
	 * link with a MAC of the plan's. */
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vnet_uplink(&vm, sv[1]) == -1,
	    "uplink: refuses a descriptor that is not a packet socket");
	(void)close(sv[0]);
	(void)close(sv[1]);
	ps = upl_socket(SOCK_DGRAM, 1);
	tally_check(vnet_uplink(&vm, ps) == -1, "uplink: refuses SOCK_DGRAM");
	(void)close(ps);
	ps = upl_socket(SOCK_RAW, 0);
	tally_check(vnet_uplink(&vm, ps) == -1,
	    "uplink: refuses a packet socket bound to no link");
	(void)close(ps);
	ps = upl_socket(SOCK_RAW, 1);
	tally_check(vnet_uplink(&vm, ps) == -1,
	    "uplink: refuses a link whose MAC is the plan's (02:00)");
	(void)close(ps);
	memcpy(ifr.ifr_hwaddr.sa_data, upl_mac, 6);
	if (upl_updown(ctl, 0) != 0 || ioctl(ctl, SIOCSIFHWADDR, &ifr) != 0 ||
	    upl_updown(ctl, 1) != 0)
		err(1, "uplink: the link's MAC");

	/* Device 0 live first, on a port; then the uplink, rings apart. */
	(void)session_open();
	memset(&other, 0, sizeof(other));
	other.base = VUPL_MMIO_BASE;
	other.q_off = 2;
	drv_swap(&other);
	ps = upl_socket(SOCK_RAW, 1);
	tally_check(vnet_uplink(&vm, ps) == 0,
	    "uplink: takes its packet socket");
	driver_up();
	for (i = 0; i < 6; i++) {
		uint8_t	d[8];

		memset(d, 0, sizeof(d));
		(void)vnet_mmio(&vm, VUPL_MMIO_BASE + R_CONFIG + i, 1, d, 0);
		mac[i] = d[0];
	}
	tally_check(memcmp(mac, upl_mac, 6) == 0,
	    "uplink: the guest reads its link's own MAC");

	/* Wire to guest, and guest to wire. */
	slot = rx_post(RXBUF);
	upl_frame(f, 200, 1);
	tally_check(write(tap, f, 200) == 200 && wait_used(VNET_RXQ, 1) &&
	    rx_check(f, 200), "uplink: a frame from the wire lands");
	upl_frame(f, 300, 2);
	tx_frame(0, f, 300);
	tally_check(upl_wire(tap, got, sizeof(got), WAIT_MS) == 300 &&
	    memcmp(got, f, 300) == 0, "uplink: a frame from the guest "
	    "goes out");

	/* Device 0 untouched: live, its frame on its own wire only. */
	drv_swap(&other);
	tally_check(reg_read(R_STATUS) == STATUS_LIVE,
	    "uplink: the other device is still live");
	tap_frame(f, 60, 3);
	tx_frame(0, f, 60);
	tally_check(peer_recv(peer_fd, got, sizeof(got)) == 60 &&
	    upl_wire(tap, got, sizeof(got), 200) == 0,
	    "uplink: the other device's frame on its own wire alone");

	/* A reset of the uplink leaves the other device alone. */
	drv_swap(&other);
	reg_write(R_STATUS, 0);
	drv_swap(&other);
	tap_frame(f, 60, 4);
	tx_frame(1, f, 60);
	tally_check(reg_read(R_STATUS) == STATUS_LIVE &&
	    peer_recv(peer_fd, got, sizeof(got)) == 60,
	    "uplink: its reset leaves the other device live");
	drv_swap(&other);
	driver_up();

	/* A frame past the link's MTU is lost alone; the link lives. */
	ifr.ifr_mtu = UPL_MTU_SMALL;
	if (ioctl(ctl, SIOCSIFMTU, &ifr) != 0)
		err(1, "uplink: mtu");
	upl_frame(f, 1200, 5);
	tx_frame(0, f, 1200);
	tally_check(wait_used(VNET_TXQ, 1) &&
	    upl_wire(tap, got, sizeof(got), 200) == 0,
	    "uplink: a frame past the MTU is dropped, its chain returned");
	upl_frame(f, 100, 6);
	tx_frame(1, f, 100);
	tally_check(upl_wire(tap, got, sizeof(got), WAIT_MS) == 100,
	    "uplink: after it the link lives");

	/* The link down and up: its error taken, the link lives. */
	if (upl_updown(ctl, 0) != 0 || upl_updown(ctl, 1) != 0)
		err(1, "uplink: flap");
	slot = rx_post(RXBUF);
	upl_frame(f, 100, 7);
	tally_check(write(tap, f, 100) == 100 && wait_used(VNET_RXQ, 1) &&
	    rx_check(f, 100), "uplink: after the link went down and up, "
	    "a frame lands");

	/* The link's error taken by a read with a chain posted: the same. */
	slot = rx_post(RXBUF);
	__atomic_store_n(&readv_err, ENETDOWN, __ATOMIC_SEQ_CST);
	upl_frame(f, 100, 8);
	tally_check(write(tap, f, 100) == 100 && wait_used(VNET_RXQ, 2) &&
	    rx_check(f, 100), "uplink: a read that says the link went down "
	    "keeps the link; the frame lands on the next");

	/* A read's other error, EIO: the uplink keeps its link as well. */
	slot = rx_post(RXBUF);
	__atomic_store_n(&readv_err, EIO, __ATOMIC_SEQ_CST);
	upl_frame(f, 100, 10);
	tally_check(write(tap, f, 100) == 100 && wait_used(VNET_RXQ, 3) &&
	    rx_check(f, 100), "uplink: a read's EIO keeps the link too; the "
	    "frame lands on the next");
	(void)slot;

	/* A tagged frame from the net VM stays in it. */
	upl_frame(f, 100, 11);
	f[12] = 0x81;
	f[13] = 0x00;
	tx_frame(2, f, 100);
	tally_check(wait_used(VNET_TXQ, 3) &&
	    upl_wire_type(tap, 0x8100, got, sizeof(got), 300) == 0,
	    "uplink: a tagged frame from the guest is dropped");

	/*
	 * A send the link refuses, errno by errno: that frame lost, the link
	 * alive.  Any other error is a dead link: the io thread closes it,
	 * and a frame after goes nowhere.
	 */
	{
		static const int	keep[] = {
			ENETDOWN, ENXIO, ENOBUFS, EMSGSIZE
		};
		uint16_t		ts = 3;
		int			ok = 1;

		for (i = 0; i < 4; i++) {
			__atomic_store_n(&writev_err, keep[i],
			    __ATOMIC_SEQ_CST);
			upl_frame(f, 100, (uint8_t)(20 + i));
			tx_frame(ts++, f, 100);
			ok &= wait_used(VNET_TXQ, ts) &&
			    upl_wire(tap, got, sizeof(got), 200) == 0;
			upl_frame(f, 100, (uint8_t)(30 + i));
			tx_frame(ts++, f, 100);
			ok &= upl_wire(tap, got, sizeof(got), WAIT_MS) == 100 &&
			    memcmp(got, f, 100) == 0;
		}
		tally_check(ok,
		    "uplink: ENETDOWN, ENXIO, ENOBUFS, EMSGSIZE lose "
		    "one frame each; the link lives");
		__atomic_store_n(&writev_err, EIO, __ATOMIC_SEQ_CST);
		upl_frame(f, 100, 40);
		tx_frame(ts++, f, 100);
		(void)wait_used(VNET_TXQ, ts);
		upl_frame(f, 100, 41);
		tx_frame(ts++, f, 100);
		tally_check(upl_wire(tap, got, sizeof(got), 500) == 0,
		    "uplink: a send's EIO is a dead link");
	}
	dev_stop();		/* both devices */

	/* The same flap under the trunk's filter, in a child of its own. */
	ps = upl_socket(SOCK_RAW, 1);	/* the stop closed the last */
	if (pipe(pr) != 0 || pipe(pg) != 0)
		err(1, "pipe");
	ifr.ifr_mtu = 1500;
	(void)ioctl(ctl, SIOCSIFMTU, &ifr);
	(void)fflush(stderr);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0)
		upl_flap_child(ps, pg[0], pr[1]);
	(void)close(pr[1]);
	(void)close(pg[0]);
	c = 'G';
	upl_frame(f, 100, 9);
	tally_check(read(pr[0], &c, 1) == 1 && c == 'R' && upl_updown(ctl,
	    0) == 0 &&
	    upl_updown(ctl, 1) == 0 && (c = 'G', write(tap, f, 100)) == 100 &&
	    write(pg[1], &c, 1) == 1 && waitpid(pid, &st, 0) == pid &&
	    WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "uplink: under the trunk's filter a flap is survived");

	/*
	 * Under the trunk's filter a send names no address: send(2) goes out
	 * on the link; sendto(2) with one -- which a packet socket would
	 * follow to another link -- kills.
	 */
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		struct sockaddr_ll	to;

		if (vmm_seccomp_install(1, -1, NULL, 0, 0, NULL, 0) != 0)
			_exit(3);
		/* The socket's header first (vnet_uplink): none to offload. */
		memset(f, 0, 10);
		upl_frame(f + 10, 60, 50);
		if (send(ps, f, 70, 0) != 70)
			_exit(4);
		memset(&to, 0, sizeof(to));
		to.sll_family = AF_PACKET;
		to.sll_ifindex = 1;
		to.sll_halen = 6;
		(void)sendto(ps, f, 70, 0, (struct sockaddr *)&to, sizeof(to));
		_exit(0);
	}
	tally_check(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS &&
	    upl_wire(tap, got, sizeof(got), WAIT_MS) == 60,
	    "uplink: under the trunk's filter send goes out, a sendto with an "
	    "address kills");
	(void)close(ps);
	(void)close(ctl);
	(void)close(tap);
	return (tally_failed() != fails0);
}

/*
 * An uplink leg, leg, in a child of its own: its namespace and devices
 * die with it.  what names it in the SKIP and the rows.
 */
static void
upl_leg(int (*leg)(void), const char *what)
{
	pid_t		 pid;
	int		 status = 0;
	char		 msg[128];

	(void)fflush(stderr);
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0)
		exit(leg());
	(void)alarm(TAP_WATCHDOG_S + 10);
	if (waitpid(pid, &status, 0) != pid)
		err(1, "waitpid");
	(void)alarm(WATCHDOG_S);
	if (WIFEXITED(status) && WEXITSTATUS(status) == TAP_SKIP) {
		tally_skip_note(1, "%s: the %s leg: no user and network "
		    "namespace, or no tun here", what, what);
		return;
	}
	(void)snprintf(msg, sizeof(msg), "%s: every case on the %s leg "
	    "passed", what, what);
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "%s", msg);
}

/*
 * A frame on the wire as a host bridge forwards one from a VM beside the
 * box: its checksum still to be filled, start and offset the kernel's,
 * the field the pseudo-header's sum.  The tap takes [hdr][frame].
 */
static int
upl_partial(int tap, const uint8_t *f, uint32_t flen, uint16_t start,
    uint16_t off)
{
	uint8_t	b[10 + 2048];
	struct {
		uint8_t		flags, gso;
		uint16_t	hdr_len, gso_size, csum_start, csum_offset;
	} __attribute__((packed)) h;

	memset(&h, 0, sizeof(h));
	h.flags = 1;	/* VIRTIO_NET_HDR_F_NEEDS_CSUM */
	h.csum_start = start;
	h.csum_offset = off;
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), f, flen);
	return (write(tap, b, sizeof(h) + flen) ==
	    (ssize_t)(sizeof(h) + flen) ? 0 : -1);
}

/* f as a NIC leaves it: RFC 1071 from start, stored at start + off. */
static void
upl_whole(uint8_t *f, uint32_t flen, uint32_t start, uint32_t off)
{
	uint32_t	i, sum = 0;

	for (i = start; i < flen; i += 2)
		sum += (uint32_t)f[i] << 8 | (i + 1 < flen ? f[i + 1] : 0);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	sum = ~sum;
	f[start + off] = (uint8_t)(sum >> 8);
	f[start + off + 1] = (uint8_t)sum;
}

/*
 * The uplink over a tap that takes a header: a frame whose checksum is
 * still to be filled reaches the guest whole, of even and of odd length,
 * as the guest fills none; a frame with none to fill, as it came.
 */
static int
real_csum(void)
{
	static uint8_t		f[2048], want[2048];
	struct drv_state	other;
	struct ifreq		ifr;
	uint8_t			h[10];
	int			tap, ctl, ps, i, fails0;
	static const uint32_t	lens[] = { 100, 101 };

	fails0 = tally_failed();
	(void)alarm(TAP_WATCHDOG_S);
	if (upl_tap(&tap, &ctl, &ifr, upl_mac, IFF_VNET_HDR) != 0)
		return (TAP_SKIP);
	(void)session_open();
	memset(&other, 0, sizeof(other));
	other.base = VUPL_MMIO_BASE;
	other.q_off = 2;
	drv_swap(&other);
	ps = upl_socket(SOCK_RAW, 1);
	if (vnet_uplink(&vm, ps) != 0)
		errx(1, "csum: vnet_uplink");
	driver_up();
	for (i = 0; i < 2; i++) {
		upl_frame(f, lens[i], (uint8_t)(i + 1));
		f[40] = 0x12;
		f[41] = 0x34;
		memcpy(want, f, lens[i]);
		upl_whole(want, lens[i], 34, 6);
		(void)rx_post(RXBUF);
		tally_check(upl_partial(tap, f, lens[i], 34, 6) == 0 &&
		    wait_used(VNET_RXQ, (uint16_t)(i + 1)) &&
		    rx_check(want, lens[i]),
		    "csum: a frame still to be filled reaches the guest whole");
	}
	upl_frame(f, 100, 3);
	memset(h, 0, sizeof(h));
	(void)rx_post(RXBUF);
	tally_check(writev(tap, (struct iovec[]){ { h, sizeof(h) }, { f, 100 } },
	    2) == 110 && wait_used(VNET_RXQ, 3) && rx_check(f, 100),
	    "csum: a frame with none to fill lands as it came");
	return (tally_failed() != fails0);
}

static void
test_real_uplink(void)
{
	static const struct {
		uint8_t		mac[6];
		int		ok;
	} macs[] = {
		{ { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, 1 },
		{ { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, 0 },
		{ { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x01 }, 0 },
		{ { 0x02, 0x00, 0x64, 0x40, 0x00, 0x06 }, 0 },
		{ { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 }, 0 },
		{ { 0x02, 0x01, 0x00, 0x00, 0x00, 0x01 }, 1 },
	};
	size_t		 i;
	int		 ok = 1;

	for (i = 0; i < sizeof(macs) / sizeof(macs[0]); i++)
		ok &= (vnet_uplink_mac_ok(macs[i].mac) == 0) == macs[i].ok;
	tally_check(ok,
	    "uplink: a NIC's MAC taken; zero, multicast, a plan's and "
	    "the trunk's refused");
	upl_leg(real_uplink, "uplink");
	upl_leg(real_csum, "uplink csum");
}

/* --- cases: the trunk (-T) ------------------------------------------------ */

static int	mon_fd = -1;		/* the monitor's control end */

/* The trunk as the monitor starts it: a control pair, one end the device's. */
static void
trunk_start(void)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (vnet_start(&vm, sv[1], 1, 0) != 0)
		errx(1, "vnet_start -T");
	vmm_halt = 0;
	dev_fd = sv[1];
	mon_fd = sv[0];
}

static void
trunk_stop(void)
{
	vnet_stop();
	if (mon_fd != -1)
		(void)close(mon_fd);
	mon_fd = -1;
}

static void
ctl_send(uint32_t op, uint32_t tag, uint64_t rate, uint64_t burst, int fd)
{
	struct net_switch_ctl	r;

	memset(&r, 0, sizeof(r));
	r.op = op;
	r.tag = tag;
	r.rate = rate;
	r.burst = burst;
	if (net_switch_ctl_send(mon_fd, &r, fd) != 0)
		err(1, "net_switch_ctl_send");
}

/*
 * A port for tag, as the monitor adds one: a pair, the switch end sent
 * in ADD and our copy of it closed, or kept in *keep; sndbuf, when not
 * 0, bounds what the switch can queue to the client.  The client's end
 * is returned.
 */
static int
trunk_port(uint16_t tag, uint64_t rate, uint64_t burst, int sndbuf, int *keep)
{
	int	sv[2];

	if (net_switch_pair(sv) != 0)
		err(1, "net_switch_pair");
	if (sndbuf > 0 && setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf,
	    sizeof(sndbuf)) != 0)
		err(1, "SO_SNDBUF");
	ctl_send(NET_SWITCH_CTL_ADD, tag, rate, burst, sv[0]);
	if (keep != NULL)
		*keep = sv[0];
	else
		(void)close(sv[0]);
	return (sv[1]);
}

/* A client's frame: to the trunk's MAC, from the client's, then seed. */
static void
client_frame(uint8_t *f, uint32_t flen, uint8_t seed)
{
	uint32_t	i;

	memcpy(f, "\x02\x00\x00\x00\x00\x01\x02\x00\x00\x00\x00\x02", 12);
	f[12] = 0x08;
	f[13] = 0x00;
	for (i = 14; i < flen; i++)
		f[i] = (uint8_t)(seed + i);
}

/* The frame f of flen bytes with tag in the 802.1Q gap after the MACs. */
static void
tagged(uint8_t *t, const uint8_t *f, uint32_t flen, uint16_t tag)
{
	memcpy(t, f, 12);
	t[12] = 0x81;
	t[13] = 0x00;
	t[14] = (uint8_t)(tag >> 8);
	t[15] = (uint8_t)tag;
	memcpy(t + 16, f + 12, flen - 12);
}

/* The peer is gone: a read of 0 (EOF) within the bound. */
static int
peer_eof(int fd)
{
	uint8_t	b[64];
	int	i;

	for (i = 0; i < WAIT_MS; i++) {
		if (recv(fd, b, sizeof(b), MSG_DONTWAIT) == 0)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

/*
 * The port for tag is in the switch: a frame from its client lands in
 * a posted chain.  The control socket is the io thread's to read, so
 * this is the one way the test learns an ADD was taken.
 */
static int
port_live(int client, uint16_t tag)
{
	uint8_t	f[64], t[68];

	client_frame(f, sizeof(f), 0x33);
	tagged(t, f, sizeof(f), tag);
	(void)rx_post(LINUX_RXBUF);
	peer_send(client, f, sizeof(f));
	return (wait_used(VNET_RXQ, (uint16_t)(next_used + 1)) &&
	    rx_check(t, sizeof(t)));
}

static int
wait_halt(int why)
{
	int	i;

	for (i = 0; i < WAIT_MS && vmm_halt != why; i++)
		(void)poll(NULL, 0, 1);
	return (vmm_halt == why);
}

static void
test_trunk_start(void)
{
	uint8_t	mac[VNET_CFG_MAC_LEN], b;
	int	st[2], sv[2], i;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, st) != 0)
		err(1, "socketpair");
	tally_check(vnet_start(&vm, st[1], 1, 0) == -1,
	    "trunk: refuses a stream control socket");
	(void)close(st[0]);
	(void)close(st[1]);
	if (net_switch_pair(sv) != 0)
		err(1, "net_switch_pair");
	tally_check(vnet_start(&vm, sv[1], 1, 0) == -1,
	    "trunk: refuses a control socket that takes no descriptors");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	i = 1;
	if (setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &i, sizeof(i)) != 0)
		err(1, "SO_PASSCRED");
	tally_check(vnet_start(&vm, sv[1], 1, 0) == -1,
	    "trunk: refuses a control socket that takes credentials");
	(void)close(sv[0]);
	(void)close(sv[1]);

	trunk_start();
	tally_check((fcntl(dev_fd, F_GETFL) & O_NONBLOCK) != 0 &&
	    (fcntl(dev_fd, F_GETFD) & FD_CLOEXEC) != 0,
	    "trunk: the control socket is non-blocking and closed on exec");
	errno = 0;
	tally_check(send(dev_fd, "x", 1, MSG_DONTWAIT | MSG_NOSIGNAL) == -1 &&
	    errno == EPIPE && recv(mon_fd, &b, 1, MSG_DONTWAIT) == 0,
	    "trunk: its end is shut for writing; the monitor's reads EOF");
	memset(mac, 0, sizeof(mac));
	tally_check(vnet_mmio(&vm, VNET_MMIO_BASE + R_CONFIG + VNET_CFG_MAC,
	    VNET_CFG_MAC_LEN, mac, 0) == 1 &&
	    memcmp(mac, "\x02\x00\x00\x00\x00\x01", VNET_CFG_MAC_LEN) == 0,
	    "trunk: its own MAC, not a client's");
	trunk_stop();
	tally_check(fcntl(dev_fd, F_GETFD) == -1 && errno == EBADF &&
	    vmm_halt == 0,
	    "trunk: stop closes the control socket and halts nothing");
}

/*
 * Port to guest: a client's frame lands tagged in a posted chain, one
 * port's then another's; a chain too small for a tagged frame goes back
 * empty and the frame waits; no port's descriptor turns non-blocking.
 */
static void
test_trunk_rx(void)
{
	uint8_t		f[64], t[68];
	uint32_t	id, len;
	int		a, b, keep, ok;

	trunk_start();
	driver_up();
	a = trunk_port(3, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, &keep);
	b = trunk_port(7, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	client_frame(f, sizeof(f), 1);
	(void)rx_post(LINUX_RXBUF);
	peer_send(a, f, sizeof(f));
	tagged(t, f, sizeof(f), 3);
	tally_check(wait_used(VNET_RXQ, 1) && rx_check(t, sizeof(t)),
	    "trunk rx: a client's frame lands in the chain, tag 3 in the gap");
	client_frame(f, sizeof(f), 2);
	(void)rx_post(LINUX_RXBUF);
	peer_send(b, f, sizeof(f));
	tagged(t, f, sizeof(f), 7);
	tally_check(wait_used(VNET_RXQ, 2) && rx_check(t, sizeof(t)),
	    "trunk rx: another port's frame carries its own tag, 7");
	tally_check((fcntl(keep, F_GETFL) & O_NONBLOCK) == 0,
	    "trunk rx: the port's description stays blocking (MSG_DONTWAIT)");

	/* A chain one byte short of a tagged frame: back empty, unread. */
	client_frame(f, sizeof(f), 3);
	peer_send(a, f, sizeof(f));
	(void)rx_post(HDR + NET_SWITCH_TRUNK_MAX - 1);
	ok = wait_used(VNET_RXQ, 3);
	used_elem(VNET_RXQ, 2, &id, &len);
	ok = ok && len == 0;
	next_used = 3;
	(void)rx_post(HDR + NET_SWITCH_TRUNK_MAX);
	tagged(t, f, sizeof(f), 3);
	tally_check(ok && wait_used(VNET_RXQ, 4) && rx_check(t, sizeof(t)),
	    "trunk rx: a chain under 12 + 1518: back empty; the frame waits");
	tally_check(!WEDGED && vmm_halt == 0, "trunk rx: no halt, no wedge");

	/* Idle: frames waiting, no chain posted; then a chain, no frames. */
	peer_send(a, f, sizeof(f));
	tally_check(cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS,
	    "trunk rx: a frame and no chain: the io thread sleeps");
	(void)rx_post(LINUX_RXBUF);
	tally_check(wait_used(VNET_RXQ, 5) && rx_check(t, sizeof(t)) &&
	    cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS,
	    "trunk rx: it lands on the next chain; then no frame: it sleeps");
	(void)close(keep);
	(void)close(a);
	(void)close(b);
	trunk_stop();
}

/* The rate: a port's second frame waits for tokens, and still comes. */
static void
test_trunk_rate(void)
{
	static uint8_t	f[1000], t[1004];
	struct timespec	a0, a1;
	long		ms;
	int		a;

	trunk_start();
	driver_up();
	/* 100 kB/s, a 200-byte bucket: 1000 bytes leave it 8 ms short. */
	a = trunk_port(4, 100000, 200, 0, NULL);
	client_frame(f, sizeof(f), 9);
	(void)rx_post(LINUX_RXBUF);
	(void)rx_post(LINUX_RXBUF);
	/*
	 * The clock starts before the first frame is sent, so the gap is
	 * the debt alone: 1000 - 200 bytes at 100 kB/s, 8 ms at least.
	 */
	(void)clock_gettime(CLOCK_MONOTONIC, &a0);
	peer_send(a, f, sizeof(f));
	peer_send(a, f, sizeof(f));
	tagged(t, f, sizeof(f), 4);
	(void)wait_used(VNET_RXQ, 2);
	(void)clock_gettime(CLOCK_MONOTONIC, &a1);
	ms = (a1.tv_sec - a0.tv_sec) * 1000 +
	    (a1.tv_nsec - a0.tv_nsec) / 1000000;
	tally_check(used_idx(VNET_RXQ) == 2 && rx_check(t, sizeof(t)) &&
	    rx_check(t, sizeof(t)) && ms >= 8,
	    "trunk rate: the second frame waits for its tokens, then lands");
	trunk_stop();
	tally_check(peer_eof(a),
	    "trunk: stop closes every port; its client reads EOF");
	(void)close(a);
}

/*
 * Guest to port: a tagged chain reaches its port untagged and returns
 * at once; a tag no port has, and a bad TPID, return it too; a full
 * port never parks a chain.
 */
static void
test_trunk_tx(void)
{
	static uint8_t	big[PARK_FLEN], raw[PARK_FLEN - 4];
	uint8_t		f[64], t[68], got[128];
	int		a, i, n;

	trunk_start();
	driver_up();
	a = trunk_port(9, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 4096,
	    NULL);
	tally_check(port_live(a, 9), "trunk tx: port 9 is live");
	client_frame(f, sizeof(f), 5);
	tagged(t, f, sizeof(f), 9);
	tx_frame(0, t, sizeof(t));
	tally_check(used_idx(VNET_TXQ) == 1 &&
	    peer_recv(a, got, sizeof(got)) == (ssize_t)sizeof(f) &&
	    memcmp(got, f, sizeof(f)) == 0,
	    "trunk tx: a tag-9 chain reaches port 9 untagged; returned at once");
	tagged(t, f, sizeof(f), 10);
	tx_frame(1, t, sizeof(t));
	t[12] = 0x88;			/* 802.1ad, not ours */
	t[15] = 9;
	tx_frame(2, t, sizeof(t));
	tally_check(used_idx(VNET_TXQ) == 3 && peer_drain(a, 0, NULL) == 0,
	    "trunk tx: no port for the tag, or a bad TPID: returned, dropped");

	memset(raw, 0x5a, sizeof(raw));
	tagged(big, raw, sizeof(raw), 9);
	for (i = 0; i < PARK_FRAMES; i++)
		tx_frame((uint16_t)(3 + i), big, sizeof(big));
	n = peer_drain(a, 0x5a, NULL);
	tally_check(used_idx(VNET_TXQ) == 3 + PARK_FRAMES && n > 0 &&
	    n < PARK_FRAMES && !WEDGED && vmm_halt == 0,
	    "trunk tx: a full port drops, never parks: every chain returns");
	(void)close(a);
	trunk_stop();
}

/*
 * The control socket: DEL closes the port; a port the switch refuses
 * (EEXIST, EINVAL, ENOSPC, ENOENT) is logged, its fd closed, and the
 * trunk runs on; every one of 32 slots serves; a record ahead of the
 * monitor's EOF is taken before it, and the EOF halts the trunk as a
 * peer's hang-up; a record the ends disagree on halts it as broken.
 * The control socket is the io thread's to read, so a client's EOF is
 * how the test learns a record was taken, in order.
 */
static void
test_trunk_ctl(void)
{
	uint8_t	f[64], t[68], got[128], junk[23];
	int	cl[NET_SWITCH_PORTS], a, c, i, n;

	trunk_start();
	driver_up();
	a = trunk_port(3, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	ctl_send(NET_SWITCH_CTL_DEL, 3, 0, 0, -1);
	tally_check(peer_eof(a) && vmm_halt == 0,
	    "trunk ctl: DEL closes the port; its client reads EOF");
	(void)close(a);
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		cl[i] = trunk_port((uint16_t)(10 + i), NET_SWITCH_RATE_MAX,
		    NET_SWITCH_RATE_MAX, 0, NULL);
	tally_check(port_live(cl[NET_SWITCH_PORTS - 1],
	    10 + NET_SWITCH_PORTS - 1),
	    "trunk ctl: the 32nd port, in the last slot, alone, serves");
	c = trunk_port(99, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	tally_check(peer_eof(c) && vmm_halt == 0,
	    "trunk ctl: a 33rd port (ENOSPC): its fd closed, no halt");
	(void)close(c);
	ctl_send(NET_SWITCH_CTL_DEL, 10, 0, 0, -1);
	tally_check(peer_eof(cl[0]), "trunk ctl: DEL frees a slot");
	c = trunk_port(11, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	tally_check(peer_eof(c) && vmm_halt == 0,
	    "trunk ctl: an ADD of a tag in use (EEXIST): its fd closed");
	(void)close(c);
	tally_check(port_live(cl[1], 11),
	    "trunk ctl: the first port for the tag still serves");
	c = trunk_port(60, 0, NET_SWITCH_RATE_MAX, 0, NULL);
	tally_check(peer_eof(c) && vmm_halt == 0,
	    "trunk ctl: an ADD of rate 0 (EINVAL): its fd closed");
	(void)close(c);
	ctl_send(NET_SWITCH_CTL_DEL, 98, 0, 0, -1);
	ctl_send(NET_SWITCH_CTL_DEL, 11, 0, 0, -1);
	tally_check(peer_eof(cl[1]) && vmm_halt == 0,
	    "trunk ctl: a DEL of a tag with no port (ENOENT): no halt");

	/* An ADD, then the monitor gone at once. */
	c = trunk_port(70, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	(void)close(mon_fd);
	mon_fd = -1;
	tally_check(wait_halt(VMM_HALT_PEER),
	    "trunk ctl: the monitor gone (EOF) halts the trunk as a peer");
	for (n = 0; n < WAIT_MS && fcntl(dev_fd, F_GETFD) != -1; n++)
		(void)poll(NULL, 0, 1);
	tally_check(fcntl(dev_fd, F_GETFD) == -1,
	    "trunk ctl: the io thread closed the control socket");
	client_frame(f, sizeof(f), 6);
	tagged(t, f, sizeof(f), 70);
	tx_frame(0, t, sizeof(t));
	tally_check(peer_recv(c, got, sizeof(got)) == (ssize_t)sizeof(f) &&
	    memcmp(got, f, sizeof(f)) == 0,
	    "trunk ctl: an ADD ahead of the EOF is taken before it");
	(void)close(c);
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		(void)close(cl[i]);
	trunk_stop();

	trunk_start();
	memset(junk, 0, sizeof(junk));
	peer_send(mon_fd, junk, sizeof(junk));
	tally_check(wait_halt(VMM_HALT_BROKEN),
	    "trunk ctl: a record of 23 bytes halts the trunk as broken");
	trunk_stop();
	trunk_start();
	if (send(mon_fd, "", 0, 0) != 0)
		err(1, "send");
	tally_check(wait_halt(VMM_HALT_BROKEN),
	    "trunk ctl: an empty record, the monitor there: broken, not EOF");
	trunk_stop();
}

/*
 * A chain the kernel cannot write (EFAULT from net_switch_up): the
 * frame is lost, the chain goes back empty, and nothing spins; the next
 * chain gets the next frame.
 */
static void
test_trunk_efault(void)
{
	static uint8_t	f[64];
	uint8_t		*pg;
	uint32_t	id, len;
	uint16_t	slot;
	long		page;
	int		a, ok;

	trunk_start();
	driver_up();
	a = trunk_port(6, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	ok = port_live(a, 6);
	page = sysconf(_SC_PAGESIZE);
	slot = next_post;
	pg = (uint8_t *)((uintptr_t)gpa(RX_BUF(slot)) & ~((uintptr_t)page - 1));
	if (mprotect(pg, (size_t)page * 2, PROT_READ) != 0)
		err(1, "mprotect");
	client_frame(f, sizeof(f), 7);
	(void)rx_post(LINUX_RXBUF);
	peer_send(a, f, sizeof(f));
	ok = ok && wait_used(VNET_RXQ, (uint16_t)(next_used + 1));
	used_elem(VNET_RXQ, next_used, &id, &len);
	next_used++;
	tally_check(ok && id == slot && len == 0 &&
	    cpu_ms_over(SPIN_WINDOW_MS) < SPIN_CPU_MS && !WEDGED &&
	    vmm_halt == 0,
	    "trunk: a chain the kernel cannot write goes back empty; no spin");
	if (mprotect(pg, (size_t)page * 2, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect");
	tally_check(port_live(a, 6),
	    "trunk: the next chain gets the next frame");
	(void)close(a);
	trunk_stop();
}

/*
 * A reset waits for the receive filling a chain, as on the tap: the
 * port's recvmsg is held open while the driver writes status 0.  The
 * ports outlive the reset; the next driver gets their frames.
 */
static void
test_trunk_reset(void)
{
	static uint8_t	f[64], t[68];
	struct timespec	until;
	uint8_t		zero[CANARY_LEN];
	int		a, begun, done;

	trunk_start();
	driver_up();
	a = trunk_port(2, NET_SWITCH_RATE_MAX, NET_SWITCH_RATE_MAX, 0, NULL);
	client_frame(f, sizeof(f), 7);
	memset(zero, 0, sizeof(zero));
	memset(gpa(0), 0, CANARY_LEN);
	if (sem_init(&readv_begun, 0, 0) != 0)
		err(1, "sem_init");
	__atomic_store_n(&readv_done, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&recvmsg_armed, 1, __ATOMIC_SEQ_CST);
	(void)rx_post(LINUX_RXBUF);
	peer_send(a, f, sizeof(f));
	(void)clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += WAIT_MS / 1000;
	begun = sem_timedwait(&readv_begun, &until) == 0;
	if (!begun)
		__atomic_store_n(&recvmsg_armed, 0, __ATOMIC_SEQ_CST);
	reg_write(R_STATUS, 0);
	done = __atomic_load_n(&readv_done, __ATOMIC_SEQ_CST);
	tally_check(begun && done && memcmp(gpa(0), zero, CANARY_LEN) == 0,
	    "trunk: a reset waits for the receive filling a chain to finish");
	(void)sem_destroy(&readv_begun);
	driver_up();
	client_frame(f, sizeof(f), 8);
	tagged(t, f, sizeof(f), 2);
	(void)rx_post(LINUX_RXBUF);
	peer_send(a, f, sizeof(f));
	tally_check(wait_used(VNET_RXQ, 1) && rx_check(t, sizeof(t)) && !WEDGED,
	    "trunk: the port outlives the reset; the next driver gets frames");
	(void)close(a);
	trunk_stop();
}

/* --- main ----------------------------------------------------------------- */

/*
 * The MAC a device gets (vnet_mac_plan): a planned address behind 02:00
 * -- tags 1 and 32, as the switch plans them, and a nat guest's uid
 * index -- each its own; with no plan, the one client MAC; the trunk its
 * own; no plan equal to either.  The plan is net_tap_plan's: the block
 * 100.64.0.0/10, a /30 an index, the guest its .2.
 */
static void
test_mac_plan(void)
{
	static const uint32_t	 idx[] = { 1, 32, 500001 };
	uint8_t			 mac[4][VNET_CFG_MAC_LEN], none[VNET_CFG_MAC_LEN];
	uint8_t			 trunk[VNET_CFG_MAC_LEN];
	uint32_t		 a;
	size_t			 i, j;
	int			 ok = 1;

	for (i = 0; i < 3; i++) {
		a = 0x64400000U + idx[i] * 4 + 2;
		vnet_mac_plan(a, 0, mac[i]);
		ok = ok && mac[i][0] == 0x02 && mac[i][1] == 0x00 &&
		    mac[i][2] == a >> 24 && mac[i][3] == (a >> 16 & 0xff) &&
		    mac[i][4] == (a >> 8 & 0xff) && mac[i][5] == (a & 0xff);
	}
	tally_check(ok, "mac: a planned address behind 02:00, octet for octet");
	vnet_mac_plan(0, 0, none);
	vnet_mac_plan(0x64400006U, 1, trunk);
	tally_check(memcmp(none, "\x02\x00\x00\x00\x00\x02", 6) == 0 &&
	    memcmp(trunk, "\x02\x00\x00\x00\x00\x01", 6) == 0,
	    "mac: no plan: the client MAC; the trunk: its own, plan or not");
	memcpy(mac[3], none, sizeof(none));
	for (i = 0; i < 4; i++) {
		ok = ok && memcmp(mac[i], trunk, sizeof(trunk)) != 0;
		for (j = i + 1; j < 4; j++)
			ok = ok && memcmp(mac[i], mac[j], sizeof(none)) != 0;
	}
	tally_check(ok, "mac: tags 1 and 32, a nat index, none: all distinct, "
	    "none the trunk's");
}

/*
 * The uplink's line as the VMM drives it (KVM_IRQ_LINE, ioctl wrapped
 * at the link): how often raised, and its level now.  Written on the
 * device's thread.
 */
static int	upl_raised, upl_level;

int	__real_ioctl(int, unsigned long, ...);
int	__wrap_ioctl(int, unsigned long, ...);

int
__wrap_ioctl(int fd, unsigned long req, ...)
{
	const struct kvm_irq_level	*il;
	va_list				 ap;
	void				*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (req == KVM_IRQ_LINE && (il = arg)->irq == VUPL_IRQ) {
		if (il->level)
			(void)__atomic_add_fetch(&upl_raised, 1,
			    __ATOMIC_SEQ_CST);
		__atomic_store_n(&upl_level, il->level, __ATOMIC_SEQ_CST);
	}
	return (__real_ioctl(fd, req, arg));
}

static int
upl_line(int *level)
{
	*level = __atomic_load_n(&upl_level, __ATOMIC_SEQ_CST);
	return (__atomic_load_n(&upl_raised, __ATOMIC_SEQ_CST));
}

/* The uplink's config interrupt within ms. */
static int
wait_config(int ms)
{
	int	i;

	for (i = 0; i < ms; i++) {
		if ((reg_read(R_INT_STATUS) & INT_CONFIG) != 0)
			return (1);
		(void)poll(NULL, 0, 1);
	}
	return (0);
}

/* The uplink's status, config bytes 6 and 7, little-endian. */
static uint16_t
link_status(void)
{
	uint8_t	d[8];

	memset(d, 0, sizeof(d));
	(void)vnet_mmio(&vm, dev_base + R_CONFIG + VNET_CFG_STATUS, 2, d, 0);
	return ((uint16_t)(d[0] | d[1] << 8));
}

/*
 * The uplink's carrier: device 0 the trunk, the uplink on a tap
 * of its own; the monitor's LINK is the uplink's status, and a change a
 * config interrupt and the next generation.
 */
static int
real_link(void)
{
	struct drv_state	other;
	struct ifreq		ifr;
	uint8_t			d[8];
	int			tap, ctl, ps, lv, fails0;

	fails0 = tally_failed();
	(void)alarm(TAP_WATCHDOG_S);
	if (upl_tap(&tap, &ctl, &ifr, upl_mac, 0) != 0)
		return (TAP_SKIP);
	trunk_start();
	driver_up();
	reg_write(R_DEV_FEAT_SEL, 0);
	tally_check(reg_read(R_DEV_FEAT) == VNET_F_MAC,
	    "link: the trunk offers no STATUS");
	negotiate(VNET_F_MAC | VNET_F_STATUS, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) == 0,
	    "link: the trunk refuses STATUS");
	driver_up();

	memset(&other, 0, sizeof(other));
	other.base = VUPL_MMIO_BASE;
	other.q_off = 2;
	drv_swap(&other);
	ps = upl_socket(SOCK_RAW, 1);
	if (vnet_uplink(&vm, ps) != 0)
		errx(1, "link: vnet_uplink");
	reg_write(R_DEV_FEAT_SEL, 0);
	tally_check(reg_read(R_DEV_FEAT) == (VNET_F_MAC | VNET_F_STATUS),
	    "link: the uplink offers MAC and STATUS");
	negotiate(VNET_F_MAC | VNET_F_STATUS, VF_VERSION_1);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_FEATURES_OK) != 0,
	    "link: the uplink takes STATUS");
	queues_live();
	tally_check(!wait_config(200) && link_status() == VNET_S_LINK_UP &&
	    reg_read(R_CONFIG_GEN) == 0 && upl_line(&lv) == 0,
	    "link: up at the start, generation 0, no interrupt");

	ctl_send(NET_SWITCH_CTL_LINK_DOWN, 0, 0, 0, -1);
	tally_check(wait_config(WAIT_MS) && link_status() == 0 &&
	    reg_read(R_CONFIG_GEN) == 1 && upl_line(&lv) == 1 && lv == 1,
	    "link: LINK down is status 0, the line raised once, generation 1");
	reg_write(R_INT_ACK, INT_CONFIG);
	tally_check((reg_read(R_INT_STATUS) & INT_CONFIG) == 0 &&
	    upl_line(&lv) == 1 && lv == 0,
	    "link: the ack clears the config interrupt, the line down");
	ctl_send(NET_SWITCH_CTL_LINK_DOWN, 0, 0, 0, -1);
	tally_check(!wait_config(200) && link_status() == 0 &&
	    reg_read(R_CONFIG_GEN) == 1 && upl_line(&lv) == 1,
	    "link: LINK down again is no change: no interrupt, generation 1");
	ctl_send(NET_SWITCH_CTL_LINK_UP, 0, 0, 0, -1);
	tally_check(wait_config(WAIT_MS) && link_status() == VNET_S_LINK_UP &&
	    reg_read(R_CONFIG_GEN) == 2 && upl_line(&lv) == 2 && lv == 1,
	    "link: LINK up is generation 2, the line raised again");
	memset(d, 0, sizeof(d));
	(void)vnet_mmio(&vm, dev_base + R_CONFIG + VNET_CFG_STATUS, 2, d, 1);
	tally_check(link_status() == VNET_S_LINK_UP &&
	    reg_read(R_CONFIG_GEN) == 2 &&
	    vmm_halt == 0, "link: a guest's write to the status changes "
	    "nothing");
	/* Down, not the start's up, so a reset back to up shows. */
	reg_write(R_INT_ACK, INT_CONFIG);
	ctl_send(NET_SWITCH_CTL_LINK_DOWN, 0, 0, 0, -1);
	tally_check(wait_config(WAIT_MS) && link_status() == 0 &&
	    reg_read(R_CONFIG_GEN) == 3 && upl_line(&lv) == 3 && lv == 1,
	    "link: LINK down again after up is generation 3");
	reg_write(R_STATUS, 0);
	tally_check(upl_line(&lv) == 3 && lv == 0 &&
	    (reg_read(R_INT_STATUS) & INT_CONFIG) == 0,
	    "link: a driver's reset lowers the line");
	negotiate(VNET_F_MAC | VNET_F_STATUS, VF_VERSION_1);
	queues_live();
	tally_check(link_status() == 0 && reg_read(R_CONFIG_GEN) == 3,
	    "link: the carrier and its generation outlive the reset");

	drv_swap(&other);
	tally_check(reg_read(R_STATUS) == STATUS_LIVE && link_status() == 0 &&
	    (reg_read(R_INT_STATUS) & INT_CONFIG) == 0,
	    "link: the trunk's config and interrupt untouched");
	(void)close(ps);
	(void)close(ctl);
	(void)close(tap);
	return (tally_failed() != fails0);
}

static void
test_real_link(void)
{
	upl_leg(real_link, "link");
}

int
main(void)
{
	struct sigaction	 sa;
	uint8_t			*base;
	long			 page;
	int			 peer;

	tally_plan(220);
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
	vm.kvm_fd = vm.vm_fd = -1;
	vm.ram = base + page;
	vm.ram_size = RAM_SIZE;

	test_mac_plan();
	test_start();
	test_probe();
	test_negotiate();

	peer = session_open();
	test_rx(peer);
	dev_stop();
	test_rx_reset();
	test_rx_hangup();
	test_rx_not_live();
	test_rx_error();

	peer = session_open();
	test_tx(peer);
	test_tx_limits(peer);
	dev_stop();

	test_tx_overflow();
	test_tx_parked();
	test_tap_gone();
	test_trunk_start();
	test_trunk_rx();
	test_trunk_rate();
	test_trunk_tx();
	test_trunk_ctl();
	test_trunk_efault();
	test_trunk_reset();
	test_window();
	test_live_geometry();
	test_hostile_geometry();
	test_hostile_rx();
	test_hostile_tx();
	test_hostile_idx();
	test_real_tap();
	test_real_uplink();
	test_real_link();

	tally_check(halts > 0 && vmm_halt != 0,
	    "halt: the recorder saw the halts");
	return (tally_done());
}
