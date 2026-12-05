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
 * bench_vnet -- the net device's cost, tap and trunk, without KVM.
 *
 * Drives vmm/virtio_net.c as test_vnet does -- the register block
 * through vnet_mmio(), split rings in "guest" RAM -- and prints numbers;
 * it asserts nothing, so it is not in make check (make bench-vnet).
 * The tap is a SEQPACKET pair, as in test_vnet; the trunk has its ports
 * from the control socket, as the monitor sends them.
 *
 *   pingpong  one chain posted, the io thread let fall asleep, one
 *	       64-byte frame, spin for it: the latency and the io thread's
 *	       CPU a frame, one wakeup each -- where the poll set's cost a
 *	       port shows.
 *   stream    every chain posted, writers on the ports, the guest
 *	       reaping and reposting: frames a second, the io thread's CPU
 *	       a frame, and the vcpu's longest wait on the device's lock.
 *   tx	       a ring of tx chains, one notify: the vcpu's cost a frame,
 *	       each send buffer sized for the ring, so every frame is
 *	       sent, not dropped or parked; a frame lost fails the run.
 *
 * The io thread's CPU clock and its poll count come through a poll(2)
 * interposer: the device's io thread is the only caller that polls
 * more than one descriptor.  On the aarch64 box, rx on a real tap took
 * 1.0-1.7 us a frame, against 2.7-3.4 us before one poll a pass; tx stayed
 * flat.
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "lib/libsession/net_switch.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(8ULL << 20)
#define QNUM		VNET_QUEUE_MAX
#define HDR		VNET_HDR_LEN
#define Q_STRIDE	0x4000ULL
#define Q_DESC(q)	(0x10000ULL + (uint64_t)(q) * Q_STRIDE)
#define Q_AVAIL(q)	(Q_DESC(q) + 0x2000)
#define Q_USED(q)	(Q_DESC(q) + 0x3000)
#define RX_BUF(i)	(0x100000ULL + (uint64_t)(i) * 2048)
#define TX_BUF(i)	(0x300000ULL + (uint64_t)(i) * 2048)
#define LINUX_RXBUF	(12 + 1518)
#define FRAME		1514
#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define PP_ROUNDS	20000
#define PP_SLEEP_US	200
#define STREAM_FRAMES	400000
#define TX_ROUNDS	200
#define SNDBUF		(1 << 20)	/* a ring of frames, room to spare */

static struct vm	vm;
int			vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
}

/* The io thread: its CPU clock and its polls, through the interposer. */
static volatile long	npoll;
static clockid_t	io_clk;
static volatile int	io_clk_set;

int
poll(struct pollfd *fds, nfds_t n, int to)
{
	struct timespec	ts, *tp = NULL;

	if (n > 1) {
		if (!io_clk_set) {
			(void)pthread_getcpuclockid(pthread_self(), &io_clk);
			io_clk_set = 1;
		}
		__atomic_add_fetch(&npoll, 1, __ATOMIC_RELAXED);
	}
	if (to >= 0) {
		ts.tv_sec = to / 1000;
		ts.tv_nsec = (to % 1000) * 1000000L;
		tp = &ts;
	}
	return ((int)syscall(SYS_ppoll, fds, n, tp, NULL, 0));
}

static uint64_t
clk(clockid_t c)
{
	struct timespec	t;

	(void)clock_gettime(c, &t);
	return ((uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec);
}

static uint8_t *
gpa(uint64_t a)
{
	return (vm.ram + a);
}

static uint16_t
ld16(uint64_t a)
{
	return (__atomic_load_n((uint16_t *)gpa(a), __ATOMIC_ACQUIRE));
}

static uint32_t
ld32(uint64_t a)
{
	return (__atomic_load_n((uint32_t *)gpa(a), __ATOMIC_ACQUIRE));
}

/* Every register write timed: the vcpu's wait on the device's lock. */
static uint64_t	mmio_max, mmio_sum, mmio_n;

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t		d[8];
	uint64_t	t0, dt;

	memset(d, 0, sizeof(d));
	memcpy(d, &v, sizeof(v));
	t0 = clk(CLOCK_MONOTONIC);
	(void)vnet_mmio(&vm, VNET_MMIO_BASE + off, 4, d, 1);
	dt = clk(CLOCK_MONOTONIC) - t0;
	if (dt > mmio_max)
		mmio_max = dt;
	mmio_sum += dt;
	mmio_n++;
}

static uint16_t	avail_idx[VNET_NQUEUES];

static void
desc_set(int q, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags)
{
	struct vring_desc	d;

	memset(&d, 0, sizeof(d));
	d.addr = addr;
	d.len = len;
	d.flags = flags;
	memcpy(gpa(Q_DESC(q) + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static void
avail_push(int q, uint16_t head)
{
	__atomic_store_n((uint16_t *)gpa(Q_AVAIL(q) +
	    VRING_AVAIL_RING(avail_idx[q] % QNUM)), head, __ATOMIC_RELEASE);
	avail_idx[q]++;
	__atomic_store_n((uint16_t *)gpa(Q_AVAIL(q) + VRING_AVAIL_IDX),
	    avail_idx[q], __ATOMIC_RELEASE);
}

static void
driver_up(void)
{
	int	q;

	reg_write(R_STATUS, 0);
	memset(gpa(Q_DESC(0)), 0, VNET_NQUEUES * Q_STRIDE);
	memset(avail_idx, 0, sizeof(avail_idx));
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, VF_VERSION_1);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, VNET_F_MAC);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	for (q = 0; q < VNET_NQUEUES; q++) {
		reg_write(R_QUEUE_SEL, (uint32_t)q);
		reg_write(R_QUEUE_NUM, QNUM);
		reg_write(R_QUEUE_DESC_LO, (uint32_t)Q_DESC(q));
		reg_write(R_QUEUE_DESC_HI, 0);
		reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL(q));
		reg_write(R_QUEUE_DRV_HI, 0);
		reg_write(R_QUEUE_DEV_LO, (uint32_t)Q_USED(q));
		reg_write(R_QUEUE_DEV_HI, 0);
		reg_write(R_QUEUE_READY, 1);
	}
	reg_write(R_STATUS, STATUS_LIVE);
}

static int	mon_fd = -1;
static int	clients[NET_SWITCH_PORTS];
static int	nports;
static uint8_t	frame[FRAME];

/* The sender's queue: what a device end may hold toward its client. */
static void
sndbuf(int fd)
{
	int	n = SNDBUF;

	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &n, sizeof(n)) != 0)
		err(1, "SO_SNDBUF");
}

/* The device up: a tap (one client), or the trunk with ports ports. */
static void
start(int trunk, int ports)
{
	struct net_switch_ctl	r;
	int			sv[2], p[2], i;

	io_clk_set = 0;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (!trunk)
		sndbuf(sv[1]);
	if (vnet_start(&vm, sv[1], trunk, 0) != 0)
		errx(1, "vnet_start");
	driver_up();
	if (!trunk) {
		clients[0] = sv[0];
		nports = 1;
		mon_fd = -1;
		return;
	}
	mon_fd = sv[0];
	nports = ports;
	for (i = 0; i < ports; i++) {
		if (net_switch_pair(p) != 0)
			err(1, "net_switch_pair");
		sndbuf(p[0]);
		memset(&r, 0, sizeof(r));
		r.op = NET_SWITCH_CTL_ADD;
		r.tag = (uint32_t)i + 1;
		r.rate = NET_SWITCH_RATE_MAX;
		r.burst = NET_SWITCH_RATE_MAX;
		if (net_switch_ctl_send(mon_fd, &r, p[0]) != 0)
			err(1, "net_switch_ctl_send");
		(void)close(p[0]);
		clients[i] = p[1];
	}
	(void)usleep(50000);	/* the ADDs taken */
}

static void
stop(void)
{
	int	i;

	vnet_stop();
	for (i = 0; i < nports; i++)
		(void)close(clients[i]);
	if (mon_fd != -1)
		(void)close(mon_fd);
	mon_fd = -1;
}

static void
mkframe(void)
{
	int	i;

	memcpy(frame, "\x02\x00\x00\x00\x00\x01\x02\x00\x00\x00\x00\x02", 12);
	frame[12] = 0x08;
	frame[13] = 0x00;
	for (i = 14; i < FRAME; i++)
		frame[i] = (uint8_t)i;
}

/* A writer a port: frames as fast as the port takes them. */
static volatile int	wstop;

static void *
writer(void *a)
{
	struct pollfd	p;
	int		fd = (int)(intptr_t)a;

	while (!wstop) {
		if (send(fd, frame, FRAME, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
			continue;
		if (errno != EAGAIN)
			break;
		p.fd = fd;
		p.events = POLLOUT;
		p.revents = 0;
		(void)syscall(SYS_ppoll, &p, 1,
		    &(struct timespec){ 0, 10000000 }, NULL, 0);
	}
	return (NULL);
}

static void
pingpong(const char *name, int trunk, int ports)
{
	uint64_t	t0, dt, sum = 0, mx = 0, c0, c1;
	uint16_t	want, used = 0;
	long		np0;
	int		r;

	start(trunk, ports);
	while (!io_clk_set)
		(void)usleep(1000);
	np0 = npoll;
	c0 = clk(io_clk);
	for (r = 0; r < PP_ROUNDS; r++) {
		want = (uint16_t)(used + 1);
		desc_set(VNET_RXQ, (uint16_t)(r % QNUM), RX_BUF(r % QNUM),
		    LINUX_RXBUF, DESC_F_WRITE);
		avail_push(VNET_RXQ, (uint16_t)(r % QNUM));
		reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
		(void)usleep(PP_SLEEP_US);	/* the io thread asleep in poll */
		t0 = clk(CLOCK_MONOTONIC);
		if (send(clients[nports - 1], frame, 64, 0) != 64)
			err(1, "send");
		while (ld16(Q_USED(VNET_RXQ) + VRING_USED_IDX) != want)
			continue;
		dt = clk(CLOCK_MONOTONIC) - t0;
		sum += dt;
		if (dt > mx)
			mx = dt;
		used = want;
	}
	c1 = clk(io_clk);
	printf("%-26s rtt avg %6.0f ns max %6.0f us  io-cpu %5.0f ns/wakeup  "
	    "polls/f %4.2f\n", name, (double)sum / PP_ROUNDS, mx / 1000.0,
	    (double)(c1 - c0) / (double)(npoll - np0),
	    (double)(npoll - np0) / PP_ROUNDS);
	stop();
}

static void
stream(const char *name, int trunk, int ports, int active)
{
	pthread_t	w[NET_SWITCH_PORTS];
	uint64_t	t0, t1, c0, c1;
	uint32_t	id;
	uint16_t	u, used = 0;
	long		got = 0, np0, batches = 0, n;
	int		i;

	start(trunk, ports);
	for (i = 0; i < QNUM; i++) {
		desc_set(VNET_RXQ, (uint16_t)i, RX_BUF(i), LINUX_RXBUF,
		    DESC_F_WRITE);
		avail_push(VNET_RXQ, (uint16_t)i);
	}
	reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	wstop = 0;
	for (i = 0; i < active; i++)
		if (pthread_create(&w[i], NULL, writer,
		    (void *)(intptr_t)clients[i]) != 0)
			errx(1, "pthread_create");
	(void)usleep(20000);	/* warm */
	while (!io_clk_set)
		(void)usleep(1000);
	mmio_max = mmio_sum = mmio_n = 0;
	np0 = npoll;
	c0 = clk(io_clk);
	t0 = clk(CLOCK_MONOTONIC);
	while (got < STREAM_FRAMES) {
		u = ld16(Q_USED(VNET_RXQ) + VRING_USED_IDX);
		for (n = 0; used != u; used++, n++) {
			id = ld32(Q_USED(VNET_RXQ) +
			    VRING_USED_ELEM(used % QNUM));
			avail_push(VNET_RXQ, (uint16_t)id);
		}
		if (n == 0)
			continue;
		got += n;
		batches++;
		reg_write(R_INT_ACK, 1);	/* the driver's ack, timed */
		reg_write(R_QUEUE_NOTIFY, VNET_RXQ);
	}
	t1 = clk(CLOCK_MONOTONIC);
	c1 = clk(io_clk);
	wstop = 1;
	for (i = 0; i < active; i++)
		(void)pthread_join(w[i], NULL);
	printf("%-26s %6.0f kfps  io-cpu %5.0f ns/f  f/poll %5.1f  "
	    "f/batch %5.1f  vcpu wait avg %5.0f ns max %6.0f us\n", name,
	    got / ((t1 - t0) / 1e6), (double)(c1 - c0) / got,
	    (double)got / (npoll - np0), (double)got / batches,
	    (double)mmio_sum / mmio_n, mmio_max / 1000.0);
	stop();
}

/* A reader on the client end, counting what arrives. */
static volatile int	rstop;
static volatile long	delivered;

static void *
reader(void *a)
{
	struct pollfd	p;
	char		b[2048];
	int		fd = (int)(intptr_t)a;

	while (!rstop) {
		p.fd = fd;
		p.events = POLLIN;
		p.revents = 0;
		if (syscall(SYS_ppoll, &p, 1, &(struct timespec){ 0, 10000000 },
		    NULL, 0) > 0)
			while (recv(fd, b, sizeof(b), MSG_DONTWAIT) > 0)
				delivered++;
	}
	return (NULL);
}

static int	lost;		/* a tx row that dropped a frame */

static void
tx(const char *name, int trunk)
{
	pthread_t	rt;
	uint64_t	t0, dt, sum = 0, mx = 0;
	uint16_t	ui = 0;
	uint8_t		f[FRAME + 4];
	int		r, i, len;

	start(trunk, 1);
	len = FRAME;
	memcpy(f, frame, FRAME);
	if (trunk) {		/* tag 1, after the MACs */
		memcpy(f, frame, 12);
		memcpy(f + 12, "\x81\x00\x00\x01", 4);
		memcpy(f + 16, frame + 12, FRAME - 12);
		len = FRAME + 4;
	}
	for (i = 0; i < QNUM; i++) {
		memset(gpa(TX_BUF(i)), 0, HDR);
		memcpy(gpa(TX_BUF(i)) + HDR, f, (size_t)len);
		desc_set(VNET_TXQ, (uint16_t)i, TX_BUF(i),
		    (uint32_t)(HDR + len), 0);
	}
	rstop = 0;
	delivered = 0;
	if (pthread_create(&rt, NULL, reader, (void *)(intptr_t)clients[0]))
		errx(1, "pthread_create");
	for (r = 0; r < TX_ROUNDS; r++) {
		for (i = 0; i < QNUM; i++)
			avail_push(VNET_TXQ, (uint16_t)i);
		t0 = clk(CLOCK_MONOTONIC);
		reg_write(R_QUEUE_NOTIFY, VNET_TXQ);
		dt = clk(CLOCK_MONOTONIC) - t0;
		sum += dt;
		if (dt > mx)
			mx = dt;
		ui = (uint16_t)(ui + QNUM);
		while (ld16(Q_USED(VNET_TXQ) + VRING_USED_IDX) != ui)
			(void)usleep(100);
		(void)usleep(2000);	/* the reader drains */
	}
	(void)usleep(20000);	/* the last ring read */
	rstop = 1;
	(void)pthread_join(rt, NULL);
	printf("%-26s %5.0f ns/f on the vcpu, notify max %6.0f us "
	    "(a ring of %d), %ld of %d delivered\n", name,
	    (double)sum / TX_ROUNDS / QNUM, mx / 1000.0, QNUM, delivered,
	    TX_ROUNDS * QNUM);
	if (delivered != TX_ROUNDS * QNUM)
		lost = 1;
	stop();
}

int
main(void)
{
	uint8_t	*base;
	long	 page;

	(void)signal(SIGPIPE, SIG_IGN);
	page = sysconf(_SC_PAGESIZE);
	base = mmap(NULL, RAM_SIZE + 2 * (size_t)page, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED ||
	    mprotect(base + page, RAM_SIZE, PROT_READ | PROT_WRITE) != 0)
		err(1, "guest RAM");
	memset(&vm, 0, sizeof(vm));
	vm.kvm_fd = vm.vm_fd = -1;
	vm.ram = base + page;
	vm.ram_size = RAM_SIZE;
	mkframe();

	pingpong("pingpong tap", 0, 1);
	pingpong("pingpong trunk 1 port", 1, 1);
	pingpong("pingpong trunk, every port", 1, NET_SWITCH_PORTS);
	stream("stream tap", 0, 1, 1);
	stream("stream trunk 1/1 port", 1, 1, 1);
	stream("stream trunk 1/32 active", 1, NET_SWITCH_PORTS, 1);
	stream("stream trunk 32/32 active", 1, NET_SWITCH_PORTS,
	    NET_SWITCH_PORTS);
	tx("tx tap", 0);
	tx("tx trunk", 1);
	if (lost)
		errx(1, "a tx row lost frames: its cost is not a send's");
	return (0);
}
