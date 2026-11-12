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
 * test_vgpu -- the GPU device's no-GPU path (vmm/virtio_gpu.c,
 * doc/design-vm-gpu.md), driven through its registers as the guest's
 * kernel drives it, on fake guest RAM and a fake pixel window: the
 * features and config space; every 2D command and its bounds; the flush
 * copied into the window at y * stride + x * 4, and nothing else; a
 * scatter entry outside guest RAM halting the guest; 3D refused, said
 * once; the fence echoed; the cursor queue answered.
 *
 * Then the 3D paths, against the fake vmm-gfx (vgfx_fake.c) on a socket
 * pair: the setup exchange and what it refuses; the features, the
 * capset and the host-visible region; every 3D command's bounds; a
 * blob of guest memory refused, each kind, fenced or not; SUBMIT_3D in
 * pieces, from the copy of the take; a full socket and a full send
 * buffer; fences held and answered in order on each timeline; contexts
 * named on the wire by the VMM's handle, so an id comes back while its
 * old context dies; what vmm-gfx refused forgotten; a broken vmm-gfx, or
 * one that holds a chain past the timer or takes no more, ending the
 * device and not the VM, which then answers every chain at once; no
 * descriptor ever sent, and the reader that proves it shown to catch one.
 * Last, four vcpus and the io thread at once, which check-tsan builds
 * under ThreadSanitizer, and vmm-gfx draining the socket as a pass ends.
 *
 * Mapped host blobs (doc/design-vmm-gfx.md): MAP_REPLY with a
 * descriptor of each kind the VMM must take or refuse -- a memfd sealed
 * or not, short, a dma-buf (a udmabuf's, where /dev/udmabuf opens) of
 * the size and short, a pipe, a socket, a device file, two at once, one
 * beside another message, a size not the kept one: each wrong one ends
 * the device and is closed; the cache types; an overlap refused; the
 * heap's brk stopped by the region's guard, the region placed above it
 * here (mmap, below); each way a mapping goes, its memslot deleted.  KVM
 * is this file's ioctl, which records each memslot, each at a host
 * address that matches its guest address modulo 2 MiB.  A vmm-gfx that
 * fails at setup leaves the no-GPU device, -R and -E closed, and its
 * filter no tail, as -G none's has none, and as one that ends the device
 * before the filter leaves none, where a served 3D path's has it.
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/vgpu_trunk.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/vgpu_wire.h"
#include "vmm/pci.h"
#include "regress/vgfx_fake.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <dirent.h>

#include <linux/kvm.h>
#include <linux/udmabuf.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(8ULL << 20)
#define FB_SIZE		(1ULL << 20)
#define QNUM		16

#define Q_DESC		0x10000ULL
#define Q_AVAIL		0x11000ULL
#define Q_USED		0x12000ULL
#define CMD_BUF		0x20000ULL	/* the command, readable */
#define RESP_BUF	0x30000ULL	/* the response, writable */
#define IMG		0x100000ULL	/* a resource's backing, two entries */
#define IMG_W		64
#define IMG_H		32

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			 VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)


static struct vm	vm;
static uint16_t		avail_idx;

int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	__atomic_store_n(&vmm_halt, why, __ATOMIC_RELEASE);
}

int
vm_stopping(void)
{
	return (0);
}

/*
 * KVM, as far as the device reaches it: each memslot it makes or deletes
 * recorded by its slot, and taken.  Any other request is the kernel's.
 */
#define NSLOTS		(VGPU_N_SLOT(VGPU_DEVS - 1) + VGPU_MAPS_MAX)
static struct kvm_userspace_memory_region	memslot[NSLOTS];
static uint32_t					irq_up;	/* lines raised */

/*
 * The instance under test: 0, a client's device, on its own; 1 to 3, a
 * gfx VM slot's, all four started (-Y), the others on fakes that gave
 * their CAPSETs and are never read.  Its memslot k, its region's base.
 */
static int	inst;
static int	slots;
#define MSL(k)		memslot[VGPU_N_SLOT(inst) + (k)]
#define HVB		VGPU_N_HV(inst)

int
ioctl(int fd, unsigned long req, ...)
{
	struct kvm_userspace_memory_region	r;
	va_list					ap;
	void					*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (_IOC_TYPE(req) != KVMIO)
		return ((int)syscall(SYS_ioctl, fd, req, arg));
	if (req == KVM_IRQ_LINE && ((struct kvm_irq_level *)arg)->level &&
	    ((struct kvm_irq_level *)arg)->irq < 32)
		__atomic_or_fetch(&irq_up,
		    1U << ((struct kvm_irq_level *)arg)->irq, __ATOMIC_RELAXED);
	if (req != KVM_SET_USER_MEMORY_REGION)
		return (0);
	memcpy(&r, arg, sizeof(r));
	if (r.slot < NSLOTS)
		memslot[r.slot] = r;
	return (0);
}

/*
 * The host-visible region's address space, put 64 MiB above the heap's
 * brk so a test can push brk up to it (test_map_brk): the region's carve,
 * an mmap of its size and PROT_NONE, given that hint.  Every other mmap
 * is the kernel's as asked.  Not under ThreadSanitizer, whose runtime
 * keeps its own map of the address space; and there no filter is
 * installed either (test_map_filter), as its runtime's own calls are on
 * no list.
 */
#if defined(__SANITIZE_THREAD__)
#define VGPU_TSAN	1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VGPU_TSAN	1
#endif
#endif

#ifndef VGPU_TSAN
void *
mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	uintptr_t	pg = (uintptr_t)sysconf(_SC_PAGESIZE), b;

	if (addr == NULL && prot == PROT_NONE &&
	    len == VGPU_HV_SIZE + 2 * pg + VGPU_HV_ALIGN) {
		b = ((uintptr_t)sbrk(0) + pg - 1) & ~(pg - 1);
		addr = (void *)(b + (64UL << 20));
	}
	return ((void *)syscall(SYS_mmap, addr, len, prot, flags, fd, off));
}
#endif

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[4];
	uint32_t	v;

	if (vgpu_mmio(&vm, VGPU_N_MMIO(inst) + off, 4, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	memcpy(&v, data, 4);
	return (v);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[4];

	memcpy(data, &v, 4);
	if (vgpu_mmio(&vm, VGPU_N_MMIO(inst) + off, 4, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
}

static uint8_t *
gpa(uint64_t a)
{
	return (vm.ram + a);
}

static void
desc_set(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags,
    uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(Q_DESC + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static uint32_t
negotiate(uint32_t lo, uint32_t hi)
{
	reg_write(R_STATUS, 0);
	memset(gpa(Q_DESC), 0, 0x3000);
	avail_idx = 0;
	vmm_halt = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, hi);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, lo);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	return (reg_read(R_STATUS));
}

static void
queue_up(uint32_t qi)
{
	reg_write(R_QUEUE_SEL, qi);
	reg_write(R_QUEUE_NUM, QNUM);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)Q_DESC);
	reg_write(R_QUEUE_DESC_HI, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)Q_AVAIL);
	reg_write(R_QUEUE_DRV_HI, 0);
	reg_write(R_QUEUE_DEV_LO, (uint32_t)Q_USED);
	reg_write(R_QUEUE_DEV_HI, 0);
	reg_write(R_QUEUE_READY, 1);
}

/* Fresh device, the control queue live (the cursor queue too, on qi 1). */
static void
driver_up(uint32_t qi)
{
	(void)negotiate(0, VF_VERSION_1);
	queue_up(qi);
	reg_write(R_STATUS, STATUS_LIVE);
}

/*
 * One command: clen bytes at CMD_BUF, the response at RESP_BUF; the
 * response's type, 0 when nothing was answered.
 */
static uint32_t
send_cmd(uint32_t qi, const void *cmd, uint32_t clen, uint32_t rlen)
{
	struct vgpu_ctrl_hdr	r;
	uint16_t		before;

	memcpy(gpa(CMD_BUF), cmd, clen);
	memset(gpa(RESP_BUF), 0, 4096);
	desc_set(0, CMD_BUF, clen, DESC_F_NEXT, 1);
	desc_set(1, RESP_BUF, rlen, DESC_F_WRITE, 0);
	before = *(uint16_t *)gpa(Q_USED + VRING_USED_IDX);
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM)) = 0;
	avail_idx++;
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX) = avail_idx;
	reg_write(R_QUEUE_NOTIFY, qi);
	if (*(uint16_t *)gpa(Q_USED + VRING_USED_IDX) == before)
		return (0);
	memcpy(&r, gpa(RESP_BUF), sizeof(r));
	return (r.type);
}

static uint32_t
hdr_only(uint32_t type)
{
	struct vgpu_ctrl_hdr	h;

	memset(&h, 0, sizeof(h));
	h.type = type;
	return (send_cmd(VGPU_CONTROL_VQ, &h, sizeof(h), sizeof(h)));
}

static uint32_t
create(uint32_t id, uint32_t fmt, uint32_t w, uint32_t h)
{
	struct vgpu_resource_create_2d	c;

	memset(&c, 0, sizeof(c));
	c.hdr.type = VGPU_CMD_RESOURCE_CREATE_2D;
	c.resource_id = id;
	c.format = fmt;
	c.width = w;
	c.height = h;
	return (send_cmd(VGPU_CONTROL_VQ, &c, sizeof(c), 24));
}

/* Two entries: the image split at half its bytes. */
static uint32_t
attach(uint32_t id, uint64_t a0, uint32_t l0, uint64_t a1, uint32_t l1)
{
	uint8_t					 buf[64];
	struct vgpu_resource_attach_backing	*a = (void *)buf;
	struct vgpu_mem_entry			*e = (void *)(buf + sizeof(*a));

	memset(buf, 0, sizeof(buf));
	a->hdr.type = VGPU_CMD_RESOURCE_ATTACH_BACKING;
	a->resource_id = id;
	a->nr_entries = 2;
	e[0].addr = a0;
	e[0].length = l0;
	e[1].addr = a1;
	e[1].length = l1;
	return (send_cmd(VGPU_CONTROL_VQ, buf, sizeof(*a) + 2 * sizeof(*e),
	    24));
}

static uint32_t
rect_cmd(uint32_t type, uint32_t id, uint32_t x, uint32_t y, uint32_t w,
    uint32_t h)
{
	struct vgpu_set_scanout		s;
	struct vgpu_resource_flush	f;

	if (type == VGPU_CMD_SET_SCANOUT) {
		memset(&s, 0, sizeof(s));
		s.hdr.type = type;
		s.r.x = x; s.r.y = y; s.r.width = w; s.r.height = h;
		s.resource_id = id;
		return (send_cmd(VGPU_CONTROL_VQ, &s, sizeof(s), 24));
	}
	memset(&f, 0, sizeof(f));
	f.hdr.type = type;
	f.r.x = x; f.r.y = y; f.r.width = w; f.r.height = h;
	f.resource_id = id;
	return (send_cmd(VGPU_CONTROL_VQ, &f, sizeof(f), 24));
}

/* The image's pixel at x, y: a pattern the window must show. */
static uint32_t
pat(uint32_t x, uint32_t y)
{
	return (0xff000000U | (y << 8) | x);
}

/*
 * The 3D paths.  Each chain is a slot: two descriptors, its command and
 * its response, so up to NSLOT are held at once, each its own head.
 */
#define F3D		(VGPU_F_VIRGL | VGPU_F_RESOURCE_BLOB | \
			 VGPU_F_CONTEXT_INIT)
#define NSLOT		8
#define SLOT_CMD(s)	(0x40000ULL + (uint64_t)(s) * 0x1000)
#define SLOT_RESP(s)	(0x50000ULL + (uint64_t)(s) * 0x2000)
#define BIG_CMD(i)	(0x200000ULL + (uint64_t)(i) * 0x200000)
#define SUB_MAX		(1U << 20)
#define DRM_CAP		6
#define VENUS_CAP	4
#define OK		VGPU_RESP_OK_NODATA

static int		gfx = -1;	/* the fake vmm-gfx's end */
static uint16_t		used_seen;
static uint32_t		got[NSLOT];	/* answers a slot had */
static uint8_t		order[256];	/* slots, as answered */
static uint32_t		norder;
static uint8_t		rbuf[VGW_READ_GFX];	/* the last message */
static uint64_t		nmsgs;		/* read, none with a descriptor */
static uint64_t		nbad;		/* read with one, or cut short */

static int
halted(void)
{
	return (__atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE));
}

static void
ms_sleep(int ms)
{
	struct timespec	ts = { 0, ms * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
}

/* Monotonic milliseconds. */
static uint64_t
now(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/* New used elements: each slot's answers counted, in the order they came. */
static void
reap(void)
{
	struct vring_used_elem	e;
	uint16_t		idx;

	idx = __atomic_load_n((uint16_t *)gpa(Q_USED + VRING_USED_IDX),
	    __ATOMIC_ACQUIRE);
	while (used_seen != idx) {
		memcpy(&e, gpa(Q_USED + VRING_USED_ELEM(used_seen % QNUM)),
		    sizeof(e));
		if (e.id / 2 < NSLOT) {
			got[e.id / 2]++;
			if (norder < sizeof(order))
				order[norder++] = (uint8_t)(e.id / 2);
		}
		used_seen++;
	}
}

/* Slot s answered within ms: the io thread answers held chains. */
static int
wait_got(uint32_t s, int ms)
{
	int	i;

	for (i = 0; i < ms && (reap(), got[s] == 0); i++)
		ms_sleep(1);
	return (got[s] != 0);
}

static struct vgpu_ctrl_hdr
resp_of(uint32_t s)
{
	struct vgpu_ctrl_hdr	r;

	memcpy(&r, gpa(SLOT_RESP(s)), sizeof(r));
	return (r);
}

/* Slot s: clen bytes of command at addr, its response rlen, posted. */
static void
post_at(uint32_t s, uint64_t addr, const void *cmd, uint32_t clen,
    uint32_t rlen)
{
	if (cmd != NULL)
		memcpy(gpa(addr), cmd, clen);
	memset(gpa(SLOT_RESP(s)), 0, 0x2000);
	got[s] = 0;
	desc_set((uint16_t)(2 * s), addr, clen, DESC_F_NEXT,
	    (uint16_t)(2 * s + 1));
	desc_set((uint16_t)(2 * s + 1), SLOT_RESP(s), rlen, DESC_F_WRITE, 0);
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM)) =
	    (uint16_t)(2 * s);
	avail_idx++;
	__atomic_store_n((uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX),
	    avail_idx, __ATOMIC_RELEASE);
}

static void
post(uint32_t s, const void *cmd, uint32_t clen, uint32_t rlen)
{
	post_at(s, SLOT_CMD(s), cmd, clen, rlen);
}

static void
notify(void)
{
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
}

/* One command in slot 0, answered at once: its type; 0 when held. */
static uint32_t
cmd3(const void *cmd, uint32_t clen, uint32_t rlen)
{
	post(0, cmd, clen, rlen);
	notify();
	reap();
	return (got[0] ? resp_of(0).type : 0);
}

/* The next message from the VMM within ms: its type, 0 none, ~0 bad. */
static uint32_t
next_msg(int ms)
{
	struct vgw_hdr	h;
	ssize_t		n;

	if ((n = vgfx_recv(gfx, rbuf, ms)) == -2) {
		nbad++;
		return (~0U);
	}
	if (n <= 0)
		return (0);
	nmsgs++;
	memcpy(&h, rbuf, sizeof(h));
	return (h.type);
}

/* Nothing from the VMM for a while: what a refusal sends. */
static int
none_sent(void)
{
	return (next_msg(50) == 0);
}

/* The device's lines: stderr into a file from log_on until log_off. */
static FILE	*log_f;
static int	 log_olderr = -1;

static void
log_on(void)
{
	(void)fflush(stderr);
	if ((log_f = tmpfile()) == NULL || (log_olderr = dup(2)) == -1 ||
	    dup2(fileno(log_f), 2) == -1)
		err(1, "stderr");
}

static void
log_off(void)
{
	(void)fflush(stderr);
	(void)dup2(log_olderr, 2);
	(void)close(log_olderr);
	log_olderr = -1;
}

/* The lines said between log_on and log_off that hold s. */
static uint32_t
log_has(const char *s)
{
	char		line[256];
	uint32_t	n = 0;

	rewind(log_f);
	while (fgets(line, sizeof(line), log_f) != NULL)
		n += strstr(line, s) != NULL;
	return (n);
}

/* A drm capset's head, as the fake gives it. */
static const uint32_t	drm_cap[8] = { 1, 1, 6, 0, VGFX_DRM_CONTEXT_I915,
			    0, 0, 0 };

/*
 * The slots' other ends, the tests': the other slots' fakes, which gave
 * their CAPSETs and are never read, and every frame channel's far end.
 */
static int	others[2 * VGPU_DEVS];
static int	nothers;

static void
others_close(void)
{
	while (nothers > 0)
		(void)close(others[--nothers]);
}

/* A socket pair, its far end kept with the others: the near end. */
static int
other_pair(void)
{
	int	p[2];

	if (vgfx_pair(p) != 0)
		err(1, "socketpair");
	others[nothers++] = p[1];
	return (p[0]);
}

/*
 * The device on fd and efd: a client's, or with slots every slot's, fd
 * and efd instance inst's, the others on fresh fakes that gave a drm
 * CAPSET, or none when slow (never answered).
 */
static int
dev_start_cap(const char *path, int fd, int efd, int slow)
{
	int	rfd[VGPU_DEVS], ffd[VGPU_DEVS], efds[VGPU_DEVS], n;

	if (!slots)
		return (vgpu_start(&vm, path, fd, efd));
	if (strcmp(path, "nctx") != 0)
		return (-1);
	for (n = 0; n < VGPU_DEVS; n++) {
		efds[n] = n == inst ? efd : -1;
		ffd[n] = other_pair();
		if (n == inst) {
			rfd[n] = fd;
			continue;
		}
		rfd[n] = other_pair();
		if (!slow && vgfx_capset(others[nothers - 1], DRM_CAP, 0,
		    drm_cap, sizeof(drm_cap)) != 0)
			err(1, "capset");
	}
	return (vgpu_slots_start(&vm, rfd, ffd, efds));
}

static int
dev_start(const char *path, int fd, int efd)
{
	return (dev_start_cap(path, fd, efd, 0));
}

/*
 * The instance's -R, from the regions' call: -1, not served; -2, an
 * address space not had.  A slot's in instance order, all four served.
 */
static int
region(void)
{
	int	g[VGPU_DEVS], n;

	if ((n = vgpu_region(g)) < 0)
		return (-2);
	if (!slots)
		return (n == 1 ? g[0] : -1);
	return (n == VGPU_DEVS ? g[inst] : -1);
}

/*
 * A device on a fresh pair, path, the fake's CAPSET (id, cap, size)
 * queued ahead of the setup's read, or nothing (cap NULL) with the fake's
 * end closed; the VMM's end's send buffer sndbuf when not 0; start_efd
 * its -E, once.  0, the path served and its region had; 1, fallen
 * through to the no-GPU path; -1, refused.
 */
static int	start_efd = -1;

static int
start3d(const char *path, uint32_t id, const void *cap, uint32_t size,
    int sndbuf)
{
	int	sv[2], rv;

	vgpu_stop();
	others_close();
	if (gfx != -1)
		(void)close(gfx);
	if (vgfx_pair(sv) != 0)
		err(1, "socketpair");
	gfx = sv[1];
	if (sndbuf != 0 && setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf,
	    sizeof(sndbuf)) != 0)
		err(1, "SO_SNDBUF");
	if (cap != NULL && vgfx_capset(gfx, id, 0, cap, size) != 0)
		err(1, "capset");
	if (cap == NULL) {
		(void)close(gfx);
		gfx = -1;
	}
	rv = dev_start(path, sv[0], start_efd);
	start_efd = -1;
	if (rv != 0) {
		(void)close(sv[0]);
		return (-1);
	}
	/* Fallen through: the device closed sv[0], and offers no GPU. */
	return (region() < 0 ? 1 : 0);
}

/* The 3D driver: exactly the 3D features, the control queue live. */
static void
driver_up3d(void)
{
	(void)negotiate(F3D, VF_VERSION_1);
	queue_up(VGPU_CONTROL_VQ);
	reg_write(R_STATUS, STATUS_LIVE);
	used_seen = 0;
	norder = 0;
	memset(got, 0, sizeof(got));
}

/* nctx on a fresh pair, HELLO read, the driver up: 1 when all went. */
static int
nctx_up(int sndbuf)
{
	if (start3d("nctx", DRM_CAP, drm_cap, sizeof(drm_cap), sndbuf) != 0 ||
	    next_msg(1000) != VGW_HELLO)
		return (0);
	driver_up3d();
	return (1);
}

static void
hdr3(struct vgpu_ctrl_hdr *h, uint32_t type, uint32_t ctx)
{
	memset(h, 0, sizeof(*h));
	h->type = type;
	h->ctx_id = ctx;
}

/* A fenced header: on ctx's ring when ring is not ~0, else the device's. */
static void
fence3(struct vgpu_ctrl_hdr *h, uint64_t fence, uint32_t ring)
{
	h->flags = VGPU_FLAG_FENCE;
	h->fence_id = fence;
	if (ring != ~0U) {
		h->flags |= VGPU_FLAG_INFO_RING_IDX;
		h->ring_idx = (uint8_t)ring;
	}
}

/* CTX_CREATE of id naming capset, in slot s, not notified. */
static void
ctx_post(uint32_t s, uint32_t id, uint32_t capset)
{
	struct vgpu_ctx_create	c;

	memset(&c, 0, sizeof(c));
	hdr3(&c.hdr, VGPU_CMD_CTX_CREATE, id);
	c.nlen = 4;
	memcpy(c.debug_name, "test", 4);
	c.context_init = capset;
	post(s, &c, sizeof(c), 24);
}

/*
 * The handle the wire names each context by, by the guest's id: the last
 * CTX_CREATE of that id.  Ids here are below NHND.
 */
#define NHND		16
static uint32_t		hnd[NHND];

static uint32_t
hd(uint32_t id)
{
	return (id < NHND ? hnd[id] : 0);
}

/*
 * Context id made in slot s, its REPLY given: 1 when it was answered OK.
 * Its CTX_CREATE names a handle, not 0.
 */
static int
ctx_make(uint32_t s, uint32_t id)
{
	struct vgw_ctx_create	m;

	ctx_post(s, id, DRM_CAP);
	notify();
	if (next_msg(1000) != VGW_CTX_CREATE)
		return (0);
	memcpy(&m, rbuf, sizeof(m));
	if (m.ctx == 0 || id >= NHND ||
	    m.capset != DRM_CAP || m.nlen != 4 ||
	    memcmp(m.name, "test", 4) != 0 ||
	    vgfx_reply(gfx, m.hdr.seq, OK) != 0)
		return (0);
	hnd[id] = m.ctx;
	return (wait_got(s, 1000) && resp_of(s).type == OK);
}

/*
 * RESOURCE_CREATE_BLOB in slot s, nent entries after it: its type.  A
 * BLOB_CREATE it sent is checked and replied to with OK.
 */
static uint32_t
blob3(uint32_t s, uint32_t ctx, uint32_t id, uint32_t mem, uint32_t flags,
    uint64_t size, uint32_t nent)
{
	uint8_t				 buf[56 + 2 * 16];
	struct vgpu_resource_create_blob b;
	struct vgw_blob_create		 m;

	memset(buf, 0, sizeof(buf));
	memset(&b, 0, sizeof(b));
	hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, ctx);
	b.resource_id = id;
	b.blob_mem = mem;
	b.blob_flags = flags;
	b.nr_entries = nent;
	b.blob_id = 77;
	b.size = size;
	memcpy(buf, &b, sizeof(b));
	post(s, buf, sizeof(b) + 16 * (nent > 2 ? 2 : nent), 24);
	notify();
	reap();
	if (got[s])
		return (resp_of(s).type);
	if (next_msg(1000) != VGW_BLOB_CREATE)
		return (0);
	memcpy(&m, rbuf, sizeof(m));
	if (m.ctx != hd(ctx) || m.res != id || m.blob_id != 77 ||
	    m.size != size || m.flags != flags ||
	    vgfx_reply(gfx, m.hdr.seq, OK) != 0 || !wait_got(s, 1000))
		return (0);
	return (resp_of(s).type);
}

/* SUBMIT_3D of size bytes of pattern pat at addr, slot s, not notified. */
static void
submit_post(uint32_t s, uint64_t addr, uint32_t ctx, uint32_t size,
    uint8_t pat, uint64_t fence, uint32_t ring)
{
	struct vgpu_cmd_submit	c;

	memset(&c, 0, sizeof(c));
	hdr3(&c.hdr, VGPU_CMD_SUBMIT_3D, ctx);
	if (fence != 0)
		fence3(&c.hdr, fence, ring);
	c.size = size;
	memcpy(gpa(addr), &c, sizeof(c));
	memset(gpa(addr + sizeof(c)), pat, size);
	post_at(s, addr, NULL, sizeof(c) + size, 24);
}

/*
 * A SUBMIT's pieces read: total bytes, each piece where the last ended,
 * every byte pat.  1 when they all came.
 */
static int
read_submit(uint32_t total, uint8_t pat)
{
	struct vgw_submit	m;
	uint32_t		off = 0, i;

	while (off < total) {
		if (next_msg(2000) != VGW_SUBMIT)
			return (0);
		memcpy(&m, rbuf, sizeof(m));
		if (m.off != off || m.total != total || m.size == 0)
			return (0);
		for (i = 0; i < m.size; i++)
			if (rbuf[sizeof(m) + i] != pat)
				return (0);
		off += m.size;
	}
	return (1);
}

/* A FENCE read: of ctx (a handle, 0 the device), ring, fence. */
static int
read_fence(uint32_t ctx, uint32_t ring, uint64_t fence)
{
	struct vgw_fence	f;

	if (next_msg(1000) != VGW_FENCE)
		return (0);
	memcpy(&f, rbuf, sizeof(f));
	return (f.ctx == ctx && f.ring == ring && f.fence == fence);
}

/*
 * The device ended (decision 7): NEEDS_RESET, each slot in held answered
 * ERR_UNSPEC with its fence echoed, the socket closed by the VMM, and
 * the guest running.
 */
static int
ended(const uint32_t *held, int n)
{
	uint32_t	t;
	int		i, ok = 1;

	for (i = 0; i < n; i++)
		if (!wait_got(held[i], 2000) ||
		    resp_of(held[i]).type != VGPU_RESP_ERR_UNSPEC)
			ok = 0;
	if (!(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET))
		ok = 0;
	if (gfx != -1) {
		/* What it sent before it ended, then its hang-up. */
		while ((t = next_msg(2000)) != 0 && t != ~0U)
			;
		if (vgfx_recv(gfx, rbuf, 0) != 0)
			ok = 0;
	}
	return (ok && halted() == 0);
}

/*
 * A device with chains held: context 1 made; slot 1, CTX_CREATE of 2
 * waiting for its REPLY; slot 2, a SUBMIT fenced 1 on the device's
 * timeline; slot 3, a SUBMIT fenced 2 on context 1's ring 0.  The
 * pending CTX_CREATE's sequence number.
 */
static uint64_t
arm(void)
{
	struct vgw_hdr	h;
	uint64_t	seq;

	if (!nctx_up(0) || !ctx_make(0, 1))
		errx(1, "arm: no context");
	ctx_post(1, 2, DRM_CAP);
	notify();
	if (next_msg(1000) != VGW_CTX_CREATE)
		errx(1, "arm: no CTX_CREATE");
	memcpy(&h, rbuf, sizeof(h));
	seq = h.seq;
	submit_post(2, SLOT_CMD(2), 1, 64, 0x11, 1, ~0U);
	submit_post(3, SLOT_CMD(3), 1, 64, 0x22, 2, 0);
	notify();
	if (!read_submit(64, 0x11) || !read_fence(0, VGW_RING_DEVICE, 1) ||
	    !read_submit(64, 0x22) || !read_fence(hd(1), 0, 2))
		errx(1, "arm: no SUBMIT and FENCE");
	reap();
	if (got[1] || got[2] || got[3])
		errx(1, "arm: a chain answered before its time");
	return (seq);
}

static int
send_raw(const void *buf, size_t len)
{
	return (write(gfx, buf, len) == (ssize_t)len);
}

/*
 * A message from the fake's end with descriptors beside it: nfd of fds,
 * in one control message, or each in its own when apart.  1 when sent.
 */
static int
send_fds(const void *buf, size_t len, const int *fds, int nfd, int apart)
{
	struct msghdr	 mh;
	struct cmsghdr	*cp;
	struct iovec	 iov;
	union {
		struct cmsghdr	align;
		uint8_t		b[4 * CMSG_SPACE(sizeof(int))];
	} cm;
	int		 i;

	iov.iov_base = (void *)(uintptr_t)buf;
	iov.iov_len = len;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = apart ? nfd * CMSG_SPACE(sizeof(int)) :
	    CMSG_SPACE(nfd * sizeof(int));
	cp = CMSG_FIRSTHDR(&mh);
	for (i = 0; i < nfd; i++) {
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		if (!apart) {
			cp->cmsg_len = CMSG_LEN(nfd * sizeof(int));
			memcpy(CMSG_DATA(cp), fds, nfd * sizeof(int));
			break;
		}
		cp->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cp), &fds[i], sizeof(int));
		cp = CMSG_NXTHDR(&mh, cp);
	}
	return (sendmsg(gfx, &mh, 0) == (ssize_t)len);
}

/*
 * How many descriptors of this process name what fd names: a memfd, a
 * pipe, a socket, a device file.  A descriptor the VMM took and closed
 * leaves the count as it was before it was sent.
 */
static int
copies(int fd)
{
	DIR		*d;
	struct dirent	*e;
	char		 p[300], want[256], lnk[256];
	ssize_t		 n;
	int		 k = 0;

	(void)snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
	if ((n = readlink(p, want, sizeof(want) - 1)) <= 0)
		return (-1);
	want[n] = '\0';
	if ((d = opendir("/proc/self/fd")) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || atoi(e->d_name) == dirfd(d))
			continue;
		(void)snprintf(p, sizeof(p), "/proc/self/fd/%s", e->d_name);
		if ((n = readlink(p, lnk, sizeof(lnk) - 1)) <= 0)
			continue;
		lnk[n] = '\0';
		k += strcmp(lnk, want) == 0;
	}
	(void)closedir(d);
	return (k);
}

/* A memfd of size bytes, sealed against resizing when sealed. */
static int
mfd_of(uint64_t size, int sealed)
{
	int	fd;

	if ((fd = vgfx_memfd(size, sealed)) == -1)
		err(1, "memfd");
	return (fd);
}

/* A fake vmm-gfx that breaks the protocol, each way, on armed devices. */
static void
test_broken(void)
{
	static const uint32_t	all[] = { 1, 2, 3 }, two[] = { 1, 3 };
	struct vgw_reply	r;
	struct vgw_fence	f;
	struct pollfd		pfd;
	uint8_t			junk[64];
	uint64_t		seq;
	uint32_t		i;
	int			ok, t, mfd, k;

	(void)arm();
	tally_check(vgfx_reply(gfx, 9999, OK) == 0 && ended(all, 3),
	    "vmm-gfx: a REPLY never asked: the device ends, every held chain "
	    "ERR_UNSPEC, the socket closed, the VM runs");
	(void)arm();
	tally_check(vgfx_map_gem(gfx, 1, 23, 8192) == 0 && ended(all, 3),
	    "vmm-gfx: a MAP_GEM, the gfx VM's alone (decision 39): the device "
	    "ends");
	seq = arm();
	tally_check(vgfx_reply(gfx, seq, VGPU_RESP_OK_DISPLAY_INFO) == 0 &&
	    ended(all, 3), "vmm-gfx: a REPLY with a code it may not give: "
	    "the device ends");
	(void)arm();
	tally_check(vgfx_signal(gfx, 0, VGW_RING_DEVICE, 2) == 0 && ended(all,
	    3),
	    "vmm-gfx: a FENCE_SIGNALED above the highest sent: the device "
	    "ends");
	(void)arm();
	tally_check(vgfx_signal(gfx, 0, VGW_RING_DEVICE, 1) == 0 &&
	    wait_got(2, 1000) && resp_of(2).type == OK &&
	    vgfx_signal(gfx, 0, VGW_RING_DEVICE, 0) == 0 && ended(two, 2),
	    "vmm-gfx: a FENCE_SIGNALED below the last signaled: the device "
	    "ends");
	(void)arm();
	tally_check(vgfx_signal(gfx, hd(1), 5, 1) == 0 && ended(all, 3),
	    "vmm-gfx: a FENCE_SIGNALED on a timeline never sent one: the "
	    "device ends");
	(void)arm();
	tally_check(vgfx_signal(gfx, 9, 0, 1) == 0 && ended(all, 3),
	    "vmm-gfx: a FENCE_SIGNALED of a context never made: the device "
	    "ends");
	(void)arm();
	memset(junk, 0, sizeof(junk));
	tally_check(send_raw(junk, 1) && ended(all, 3),
	    "vmm-gfx: a message one byte long: the device ends");
	(void)arm();
	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE_SIGNALED;
	f.hdr.len = sizeof(f) - 1;
	f.ring = VGW_RING_DEVICE;
	f.fence = 1;
	tally_check(send_raw(&f, sizeof(f) - 1) && ended(all, 3),
	    "vmm-gfx: a FENCE_SIGNALED one byte short: the device ends");
	seq = arm();
	memset(junk, 0, sizeof(junk));
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_REPLY;
	r.hdr.len = sizeof(r) + 1;
	r.hdr.seq = seq;
	memcpy(junk, &r, sizeof(r));
	tally_check(send_raw(junk, sizeof(r) + 1) && ended(all, 3),
	    "vmm-gfx: a REPLY one byte long: the device ends");
	(void)arm();
	memset(junk, 0, sizeof(junk));
	f.hdr.len = VGW_READ_VMM;
	memcpy(junk, &f, sizeof(f));
	tally_check(send_raw(junk, VGW_READ_VMM) && ended(all, 3),
	    "vmm-gfx: a message of 33 bytes, past the longest it may send: "
	    "the device ends");
	(void)arm();
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_CTX_DESTROY;
	r.hdr.len = sizeof(r);
	tally_check(send_raw(&r, sizeof(r)) && ended(all, 3),
	    "vmm-gfx: a message the VMM does not take: the device ends");

	/*
	 * A descriptor beside a message not an OK MAP_REPLY: the VMM's end
	 * takes descriptors, so it comes, ends the device, and is closed.
	 */
	(void)arm();
	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE_SIGNALED;
	f.hdr.len = sizeof(f);
	f.ring = VGW_RING_DEVICE;
	f.fence = 1;
	mfd = mfd_of(4096, 1);
	k = copies(mfd);
	tally_check(send_fds(&f, sizeof(f), &mfd, 1, 0) && ended(all, 3) &&
	    copies(mfd) == k, "vmm-gfx: a descriptor with a FENCE_SIGNALED: "
	    "the device ends, the descriptor closed");
	seq = arm();
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	tally_check(send_fds(&r, sizeof(r), &mfd, 1, 0) && ended(all, 3) &&
	    copies(mfd) == k, "vmm-gfx: a descriptor with a REPLY: the "
	    "device ends, the descriptor closed");
	(void)close(mfd);
	(void)arm();
	(void)close(gfx);
	gfx = -1;
	tally_check(ended(all, 3),
	    "vmm-gfx hangs up: the device ends, every held "
	    "chain ERR_UNSPEC, the VM runs");

	/*
	 * The guest's kernel never resets the device: each chain after the
	 * end is taken and answered ERR_UNSPEC at once, its fence echoed --
	 * else the ring fills, and every guest thread that touches the GPU
	 * waits for ever.  Three rings' worth.
	 */
	for (ok = 1, i = 0; i < 3 * QNUM; i++) {
		submit_post(4, SLOT_CMD(4), 1, 64, 1, i % 2 ? 0 : 900 + i, 0);
		notify();
		reap();
		ok = ok && got[4] && resp_of(4).type == VGPU_RESP_ERR_UNSPEC &&
		    resp_of(4).flags == (i % 2 ? 0 : VGPU_FLAG_FENCE) &&
		    resp_of(4).fence_id == (i % 2 ? 0 : 900 + i);
	}
	tally_check(ok && (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) &&
	    halted() == 0, "an ended device answers each chain ERR_UNSPEC at "
	    "once, a fence echoed, NEEDS_RESET still read");

	/* A chain held past the timer: 1 second in this test, 10 in swm-vmm. */
	(void)arm();
	log_on();
	t = ended(all, 3);
	log_off();
	tally_check(t && log_has("vmm-gfx broke protocol: a chain held") == 1,
	    "vmm-gfx holds a chain past the timer: the device ends, every held "
	    "chain ERR_UNSPEC, said once");
	(void)fclose(log_f);

	/* vmm-gfx shut its end for reading: the VMM's next send fails. */
	(void)arm();
	log_on();
	t = shutdown(gfx, SHUT_RD) == 0;
	submit_post(4, SLOT_CMD(4), 1, 64, 1, 0, 0);
	notify();
	t = t && ended(all, 3);
	log_off();
	tally_check(t && log_has("vmm-gfx broke protocol: a send failed") == 1,
	    "vmm-gfx takes no more (EPIPE): the device ends, every held chain "
	    "ERR_UNSPEC, said once");
	(void)fclose(log_f);

	/* vmm-gfx gone with the VMM's SUBMIT unread: ECONNRESET, a hang-up. */
	(void)arm();
	log_on();
	submit_post(4, SLOT_CMD(4), 1, 64, 1, 0, 0);
	notify();
	pfd.fd = gfx;
	pfd.events = POLLIN;
	t = poll(&pfd, 1, 1000) == 1;
	(void)close(gfx);
	gfx = -1;
	t = t && ended(all, 3);
	log_off();
	tally_check(t && log_has("vmm-gfx broke protocol: hung up") == 1,
	    "vmm-gfx hangs up with the VMM's messages unread: the device "
	    "ends, said a hang-up, not a failed read");
	(void)fclose(log_f);
}

/*
 * The device fell through to the no-GPU path (decision 11): no region, no
 * 3D offered, one scanout, and -R closed: the fake reads what was sent
 * before it, HELLO, then the hang-up.
 */
static int
fell(void)
{
	ssize_t		n;
	uint32_t	f;

	reg_write(R_DEV_FEAT_SEL, 0);
	f = reg_read(R_DEV_FEAT);
	if (region() != -1 || f != 0 ||
	    reg_read(R_CONFIG + VGPU_CFG_NUM_SCANOUTS) != 1)
		return (0);
	if (gfx == -1)
		return (1);
	while ((n = vgfx_recv(gfx, rbuf, 1000)) > 0)
		;
	return (n == 0);
}

/* A fresh pair, raw bytes queued on the fake's end, the device started. */
static int
start_raw(const void *buf, size_t len)
{
	int	sv[2];

	vgpu_stop();
	if (gfx != -1)
		(void)close(gfx);
	if (vgfx_pair(sv) != 0)
		err(1, "socketpair");
	gfx = sv[1];
	if (!send_raw(buf, len) || vgpu_start(&vm, "nctx", sv[0], -1) != 0)
		return (-1);
	return (0);
}

/*
 * The setup exchange: what it refuses, a socket the monitor never makes,
 * and a vmm-gfx that fails there, which costs the guest its GPU and not
 * its boot: the device falls through to the no-GPU path.
 */
static void
test_setup(void)
{
	struct vgw_hello	 hl;
	uint8_t			 big[VGW_CAPSET_MAX + 64], venus[160];
	struct vgw_capset	 c;
	struct pollfd		 pfd;
	uint64_t		 t0;
	int			 sv[2], ep[2], off = 0;

	/* 4097 bytes: vgfx_capset refuses to make it; written by hand. */
	memset(big, 0, sizeof(big));
	memset(&c, 0, sizeof(c));
	c.hdr.type = VGW_CAPSET;
	c.hdr.len = sizeof(c) + VGW_CAPSET_MAX + 1;
	c.id = DRM_CAP;
	c.size = VGW_CAPSET_MAX + 1;
	memcpy(big, &c, sizeof(c));
	tally_check(start_raw(big, sizeof(c) + VGW_CAPSET_MAX + 1) == 0 &&
	    fell(),
	    "setup: a CAPSET of 4097 bytes: the no-GPU path, -R closed");
	tally_check(start3d("nctx", VENUS_CAP, drm_cap, sizeof(drm_cap),
	    0) == 1 &&
	    fell(), "setup: a CAPSET of another id: the no-GPU path");
	c.hdr.len = sizeof(c) + sizeof(drm_cap) + 1;
	c.size = sizeof(drm_cap);
	memcpy(big, &c, sizeof(c));
	memcpy(big + sizeof(c), drm_cap, sizeof(drm_cap));
	tally_check(start_raw(big, sizeof(c) + sizeof(drm_cap)) == 0 && fell(),
	    "setup: a CAPSET whose length field is one more than its bytes: "
	    "the no-GPU path");
	c.hdr.len = sizeof(c) + sizeof(drm_cap) - 1;
	memcpy(big, &c, sizeof(c));
	tally_check(start_raw(big, sizeof(c) + sizeof(drm_cap)) == 0 && fell(),
	    "setup: a CAPSET whose length field is one less: the no-GPU path");

	/* A hang-up, -E given: both closed before the guest runs. */
	if (pipe(ep) != 0)
		err(1, "pipe");
	start_efd = ep[1];
	tally_check(start3d("nctx", DRM_CAP, NULL, 0, 0) == 1 && fell(),
	    "setup: a vmm-gfx that hangs up before its CAPSET: the no-GPU "
	    "path");
	pfd.fd = ep[0];
	pfd.events = POLLIN;
	tally_check(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP),
	    "setup: the end pipe closed with -R");
	(void)close(ep[0]);
	/* No CAPSET in time: 5 seconds, then the same. */
	vgpu_stop();
	(void)close(gfx);
	if (vgfx_pair(sv) != 0)
		err(1, "socketpair");
	gfx = sv[1];
	t0 = now();
	tally_check(vgpu_start(&vm, "nctx", sv[0], -1) == 0 &&
	    now() - t0 >= 4900 &&
	    fell(), "setup: no CAPSET in 5 seconds: the no-GPU path, -R "
	    "closed");

	/*
	 * Venus: a capset that asks for guest VRAM is refused (decision 5).
	 * The guest's kernel copies a short capset into Mesa's zeroed
	 * struct, so any byte of use_guest_vram (156 to 159) the capset
	 * holds asks for it.
	 */
	memset(venus, 0, sizeof(venus));
	venus[156] = 1;
	tally_check(start3d("venus", VENUS_CAP, venus, sizeof(venus), 0) == 1 &&
	    fell(), "setup: a Venus capset with use_guest_vram set: the "
	    "no-GPU path");
	tally_check(start3d("venus", VENUS_CAP, venus, 157, 0) == 1 &&
	    start3d("venus", VENUS_CAP, venus, 159, 0) == 1,
	    "setup: a Venus capset of 157 or 159 bytes, use_guest_vram's "
	    "first byte set: the no-GPU path");
	venus[156] = 0;
	venus[158] = 1;
	tally_check(start3d("venus", VENUS_CAP, venus, 159, 0) == 1,
	    "setup: a Venus capset of 159 bytes, its third byte set: the "
	    "no-GPU path");
	tally_check(start3d("venus", VENUS_CAP, venus, 158, 0) == 0 &&
	    next_msg(1000) == VGW_HELLO, "setup: a Venus capset of 158 bytes, "
	    "the byte past it set: taken");
	venus[156] = 1;
	tally_check(start3d("venus", VENUS_CAP, venus, 156, 0) == 0 &&
	    next_msg(1000) == VGW_HELLO,
	    "setup: a Venus capset of 156 bytes, too short to hold it, taken");
	venus[156] = venus[158] = 0;
	tally_check(start3d("venus", VENUS_CAP, venus, sizeof(venus), 0) == 0 &&
	    next_msg(1000) == VGW_HELLO,
	    "setup: a Venus capset with use_guest_vram 0 taken");

	/*
	 * The socket: SEQPACKET, connected, one that takes descriptors --
	 * the one end of the VMM's that does.  Anything else is a monitor's
	 * bug, and the boot is refused.
	 */
	vgpu_stop();
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vgpu_start(&vm, "nctx", sv[0], -1) == -1,
	    "setup: a stream socket refused");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(setsockopt(sv[0], SOL_SOCKET, SO_PASSRIGHTS, &off,
	    sizeof(off)) == 0 && vgpu_start(&vm, "nctx", sv[0], -1) == -1,
	    "setup: a socket that takes no descriptor refused");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if ((sv[0] = socket(AF_UNIX, SOCK_SEQPACKET, 0)) == -1)
		err(1, "socket");
	tally_check(vgpu_start(&vm, "nctx", sv[0], -1) == -1,
	    "setup: a socket connected to nothing refused");
	(void)close(sv[0]);
	if (pipe(ep) != 0)
		err(1, "pipe");
	tally_check(vgpu_start(&vm, "none", -1, ep[1]) == -1,
	    "-G none with -E refused");
	(void)close(ep[0]);
	(void)close(ep[1]);

	tally_check(start3d("nctx", DRM_CAP, drm_cap, sizeof(drm_cap),
	    0) == 0 &&
	    next_msg(1000) == VGW_HELLO, "setup: HELLO, CAPSET: the device "
	    "starts");
	memcpy(&hl, rbuf, sizeof(hl));
	tally_check(hl.hdr.len == sizeof(hl) && hl.version == VGW_VERSION &&
	    hl.capset == DRM_CAP, "HELLO: version 2, the path's capset");
}

/* Features, config space, the capset from the cache, the region. */
static void
test_offer(void)
{
	struct vgpu_get_capset_info	 gi;
	struct vgpu_get_capset		 gc;
	struct vgpu_resp_capset_info	 ri;
	uint32_t			 t;

	reg_write(R_DEV_FEAT_SEL, 0);
	t = reg_read(R_DEV_FEAT);
	reg_write(R_DEV_FEAT_SEL, 1);
	tally_check(t == F3D && reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "nctx: VIRGL, RESOURCE_BLOB, CONTEXT_INIT and VERSION_1 offered");
	tally_check(reg_read(R_CONFIG + VGPU_CFG_NUM_SCANOUTS) == 0 &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_CAPSETS) == 1,
	    "nctx: no scanout, one capset");
	reg_write(R_SHM_SEL, VGPU_SHM_HOST_VISIBLE);
	tally_check(reg_read(R_SHM_LEN_LO) == 0 &&
	    reg_read(R_SHM_LEN_HI) == 2 &&
	    reg_read(R_SHM_BASE_LO) == (uint32_t)HVB &&
	    reg_read(R_SHM_BASE_HI) == (uint32_t)(HVB >> 32),
	    "nctx: the host-visible region, 8 GiB at 32 GiB, the instance's 8 "
	    "GiB after");
	reg_write(R_SHM_SEL, 0);
	tally_check(reg_read(R_SHM_LEN_LO) == 0xffffffffU &&
	    reg_read(R_SHM_LEN_HI) == 0xffffffffU, "nctx: no region 0");
	tally_check(!(negotiate(VGPU_F_VIRGL | VGPU_F_CONTEXT_INIT,
	    VF_VERSION_1) &
	    VIRTIO_S_FEATURES_OK) && !(negotiate(F3D | VGPU_F_EDID,
	    VF_VERSION_1) & VIRTIO_S_FEATURES_OK) &&
	    (negotiate(F3D, VF_VERSION_1) & VIRTIO_S_FEATURES_OK),
	    "nctx: FEATURES_OK for exactly the offered set");

	driver_up3d();
	memset(&gi, 0, sizeof(gi));
	hdr3(&gi.hdr, VGPU_CMD_GET_CAPSET_INFO, 0);
	t = cmd3(&gi, sizeof(gi), sizeof(ri));
	memcpy(&ri, gpa(SLOT_RESP(0)), sizeof(ri));
	tally_check(t == VGPU_RESP_OK_CAPSET_INFO && ri.capset_id == DRM_CAP &&
	    ri.capset_max_size == sizeof(drm_cap) && none_sent(),
	    "GET_CAPSET_INFO: index 0, from the cache, nothing sent");
	gi.capset_index = 1;
	tally_check(cmd3(&gi, sizeof(gi), sizeof(ri)) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "GET_CAPSET_INFO: index 1 refused");
	memset(&gc, 0, sizeof(gc));
	hdr3(&gc.hdr, VGPU_CMD_GET_CAPSET, 0);
	gc.capset_id = DRM_CAP;
	t = cmd3(&gc, sizeof(gc), 24 + sizeof(drm_cap));
	tally_check(t == VGPU_RESP_OK_CAPSET && memcmp(gpa(SLOT_RESP(0) + 24),
	    drm_cap, sizeof(drm_cap)) == 0 && none_sent(),
	    "GET_CAPSET: the cached block, nothing sent");
	gc.capset_id = VENUS_CAP;
	tally_check(cmd3(&gc, sizeof(gc), 24 + sizeof(drm_cap)) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "GET_CAPSET of another id refused");
	gc.capset_id = DRM_CAP;
	gc.capset_version = 1;
	tally_check(cmd3(&gc, sizeof(gc), 24 + sizeof(drm_cap)) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "GET_CAPSET of a version above the capset's refused");
	gc.capset_version = 0;
	tally_check(cmd3(&gc, sizeof(gc), 24) == VGPU_RESP_ERR_UNSPEC,
	    "GET_CAPSET with no room for the capset: ERR_UNSPEC");
}

/*
 * A blob of guest memory, each kind, on a device of its own: refused
 * ERR_INVALID_PARAMETER, nothing sent, the guest running; fenced, its
 * FENCE alone sent, ids only, so the fence signals in order; counted and
 * said once, as the device's stop says (decision 5, condition 1).
 */
static void
test_blob_mem(void)
{
	static const struct {
		uint32_t	 mem, nent;
		const char	*what;
	} kind[] = {
		{ 0, 0, "memory type 0" },
		{ VGPU_BLOB_MEM_GUEST, 0, "GUEST" },
		{ VGPU_BLOB_MEM_HOST3D_GUEST, 0, "HOST3D_GUEST" },
		{ VGPU_BLOB_MEM_GUEST_VRAM, 0, "GUEST_VRAM" },
		{ 5, 0, "memory type 5" },
		{ 0xffffffffU, 0, "memory type 0xffffffff" },
		{ VGPU_BLOB_MEM_HOST3D, 1, "HOST3D with one entry" },
		{ VGPU_BLOB_MEM_GUEST, 2, "GUEST with its two entries" },
	};
	struct vgpu_resource_create_blob b;
	uint8_t				 buf[sizeof(b) + 2 * 16];
	char				 what[160], all[64];
	uint32_t			 i, n = sizeof(kind) / sizeof(kind[0]);
	uint64_t			 f;

	tally_check(nctx_up(0) && ctx_make(0, 5),
	    "a context for blobs of guest "
	    "memory");
	log_on();
	for (i = 0; i < n; i++) {
		(void)snprintf(what, sizeof(what), "a blob of %s: "
		    "ERR_INVALID_PARAMETER, nothing sent, not hostile",
		    kind[i].what);
		tally_check(blob3(0, 5, 10, kind[i].mem, 0, 4096,
		    kind[i].nent) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER && none_sent() &&
		    halted() == 0 &&
		    !(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET), "%s", what);
	}
	/*
	 * Fenced, on the device's timeline: held behind its FENCE, which
	 * carries ids alone, and nothing else of it sent; answered when the
	 * fence signals, in order with the fences before it.
	 */
	for (i = 0; i < n; i++) {
		f = 100 + i;
		memset(buf, 0, sizeof(buf));
		memset(&b, 0, sizeof(b));
		hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, 5);
		fence3(&b.hdr, f, ~0U);
		b.resource_id = 10;
		b.blob_mem = kind[i].mem;
		b.nr_entries = kind[i].nent;
		b.size = 4096;
		memcpy(buf, &b, sizeof(b));
		post(1, buf, sizeof(b) + 16 * kind[i].nent, 24);
		notify();
		(void)snprintf(what, sizeof(what), "a fenced blob of %s: "
		    "its FENCE alone sent, then ERR_INVALID_PARAMETER, the "
		    "fence echoed", kind[i].what);
		tally_check(read_fence(0, VGW_RING_DEVICE, f) && none_sent() &&
		    (reap(), !got[1]) &&
		    vgfx_signal(gfx, 0, VGW_RING_DEVICE, f) == 0 &&
		    wait_got(1, 1000) &&
		    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
		    resp_of(1).fence_id == f && halted() == 0, "%s", what);
	}
	vgpu_stop();
	log_off();
	if (slots)
		(void)snprintf(all, sizeof(all), "vgpu: slot %d: %u refused "
		    "in all", inst + 1, 2 * n);
	else
		(void)snprintf(all, sizeof(all), "vgpu: %u refused in all",
		    2 * n);
	tally_check(log_has("refused a blob of guest memory") == 1,
	    "the blobs of guest memory said once");
	tally_check(log_has(all) == 1,
	    "each counted: the device's stop says how "
	    "many");
	(void)fclose(log_f);
}

/* Contexts, every capset but the named one, attach and detach, blobs. */
static void
test_ctx_blob(void)
{
	struct vgpu_ctx_resource	 a;
	struct vgpu_resource_map_blob	 mb;
	struct vgw_map			 mm;
	struct vgpu_ctrl_hdr		 h;
	char				 line[256];
	uint32_t			 i, ok;

	/* The GET_CAPSET refused before has a line of its own. */
	log_on();
	for (ok = 1, i = 0; i < 256 && ok; i++) {
		if (i == DRM_CAP)
			continue;
		ctx_post(0, 5, i);
		notify();
		reap();
		ok = got[0] && resp_of(0).type ==
		    VGPU_RESP_ERR_INVALID_PARAMETER;
	}
	log_off();
	tally_check(ok && none_sent(),
	    "CTX_CREATE naming any capset 0 to 255 but "
	    "DRM: refused, nothing sent");
	tally_check(log_has("refused a context of a capset not the path's") == 1,
	    "said once, after a GET_CAPSET of another id was");
	(void)fclose(log_f);
	ctx_post(1, 5, VENUS_CAP);
	memcpy(&h, gpa(SLOT_CMD(1)), sizeof(h));
	fence3(&h, 1, ~0U);
	memcpy(gpa(SLOT_CMD(1)), &h, sizeof(h));
	notify();
	tally_check(read_fence(0, VGW_RING_DEVICE, 1) && none_sent() &&
	    (reap(), !got[1]) && vgfx_signal(gfx, 0, VGW_RING_DEVICE, 1) == 0 &&
	    wait_got(1, 1000) &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    resp_of(1).fence_id == 1, "a fenced CTX_CREATE of Venus: its FENCE "
	    "alone sent, then refused, the fence echoed");
	ctx_post(0, 5, 0x100 | DRM_CAP);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "CTX_CREATE with bits above the capset id: refused");
	tally_check(ctx_make(0, 5),
	    "CTX_CREATE of DRM: sent, held, answered with "
	    "vmm-gfx's REPLY");
	ctx_post(0, 5, DRM_CAP);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    none_sent(), "CTX_CREATE of a live id: refused");
	ctx_post(0, 0, DRM_CAP);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID,
	    "CTX_CREATE of id 0: refused");

	tally_check(blob3(0, 5, 10, VGPU_BLOB_MEM_HOST3D,
	    VGPU_BLOB_FLAG_CROSS_DEVICE, 4096, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && blob3(0, 5, 10,
	    VGPU_BLOB_MEM_HOST3D, 0, 4095, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && blob3(0, 5, 10,
	    VGPU_BLOB_MEM_HOST3D, 0, (1ULL << 30) + 4096, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && blob3(0, 5, 10,
	    VGPU_BLOB_MEM_HOST3D, 0, 4096 + 1, 0) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && none_sent(),
	    "a host blob CROSS_DEVICE, of 4095 bytes, past 1 GiB, not whole "
	    "pages: refused");
	tally_check(blob3(0, 6, 10, VGPU_BLOB_MEM_HOST3D, 0, 4096, 0) ==
	    VGPU_RESP_ERR_INVALID_CONTEXT_ID && none_sent(),
	    "a host blob of a context not live refused");
	tally_check(blob3(0, 5, 10, VGPU_BLOB_MEM_HOST3D,
	    VGPU_BLOB_FLAG_SHAREABLE,
	    4096, 0) == OK, "a host blob: BLOB_CREATE sent, held for its "
	    "REPLY, answered");
	tally_check(blob3(0, 5, 10, VGPU_BLOB_MEM_HOST3D, 0, 4096, 0) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID && none_sent(),
	    "a host blob of a live id refused");
	tally_check(blob3(0, 5, 11, VGPU_BLOB_MEM_HOST3D,
	    VGPU_BLOB_FLAG_MAPPABLE,
	    1ULL << 30, 0) == OK, "a mappable host blob of 1 GiB");

	memset(&a, 0, sizeof(a));
	hdr3(&a.hdr, VGPU_CMD_CTX_ATTACH_RESOURCE, 5);
	a.resource_id = 10;
	tally_check(cmd3(&a, sizeof(a), 24) == OK &&
	    next_msg(1000) == VGW_CTX_RES,
	    "CTX_ATTACH_RESOURCE: sent");
	tally_check(cmd3(&a, sizeof(a),
	    24) == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "CTX_ATTACH_RESOURCE again: refused");
	a.resource_id = 99;
	tally_check(cmd3(&a, sizeof(a),
	    24) == VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "CTX_ATTACH_RESOURCE of a resource not live: refused");
	a.hdr.ctx_id = 6;
	a.resource_id = 10;
	tally_check(cmd3(&a, sizeof(a), 24) == VGPU_RESP_ERR_INVALID_CONTEXT_ID,
	    "CTX_ATTACH_RESOURCE to a context not live: refused");
	a.hdr.type = VGPU_CMD_CTX_DETACH_RESOURCE;
	a.hdr.ctx_id = 5;
	tally_check(cmd3(&a, sizeof(a), 24) == OK &&
	    next_msg(1000) == VGW_CTX_RES &&
	    cmd3(&a, sizeof(a), 24) == VGPU_RESP_ERR_INVALID_PARAMETER,
	    "CTX_DETACH_RESOURCE once, then refused");

	/* MAP_BLOB's checks; the rest of mapping is test_map's. */
	memset(&mb, 0, sizeof(mb));
	hdr3(&mb.hdr, VGPU_CMD_RESOURCE_MAP_BLOB, 5);
	mb.resource_id = 10;
	tally_check(cmd3(&mb, sizeof(mb),
	    32) == VGPU_RESP_ERR_INVALID_PARAMETER,
	    "MAP_BLOB of a blob not MAPPABLE: refused");
	mb.resource_id = 11;
	mb.offset = 4095;
	tally_check(cmd3(&mb, sizeof(mb),
	    32) == VGPU_RESP_ERR_INVALID_PARAMETER,
	    "MAP_BLOB at an offset not whole pages: refused");
	mb.offset = (8ULL << 30) - (1ULL << 30) + 4096;
	tally_check(cmd3(&mb, sizeof(mb),
	    32) == VGPU_RESP_ERR_INVALID_PARAMETER,
	    "MAP_BLOB past the host-visible region: refused");
	mb.offset = (8ULL << 30) - (1ULL << 30);
	tally_check(cmd3(&mb, sizeof(mb), 24) == VGPU_RESP_ERR_UNSPEC &&
	    none_sent(),
	    "MAP_BLOB with no room for the map info: ERR_UNSPEC, nothing sent");
	tally_check(cmd3(&mb, sizeof(mb), 32) == 0 &&
	    next_msg(1000) == VGW_MAP &&
	    (memcpy(&mm, rbuf, sizeof(mm)), mm.res == 11) &&
	    mm.size == 1ULL << 30 && vgfx_map_reply(gfx, mm.hdr.seq,
	    VGPU_RESP_ERR_OUT_OF_MEMORY, 0, 0, -1) == 0 && wait_got(0, 1000) &&
	    resp_of(0).type == VGPU_RESP_ERR_OUT_OF_MEMORY,
	    "MAP_BLOB that passes every check: MAP of the blob's id and size "
	    "sent, held, vmm-gfx's code to the guest");
	mb.resource_id = 12;
	tally_check(cmd3(&mb, sizeof(mb),
	    32) == VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "MAP_BLOB of a resource not live: refused");
	mb.hdr.type = VGPU_CMD_RESOURCE_UNMAP_BLOB;
	mb.resource_id = 11;
	tally_check(cmd3(&mb, 32, 24) == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "UNMAP_BLOB of a blob not mapped: refused, nothing "
	    "sent");

	/* What no 3D path takes. */
	hdr3(&h, VGPU_CMD_RESOURCE_CREATE_2D, 0);
	memset(line, 0, sizeof(line));
	memcpy(line, &h, sizeof(h));
	tally_check(cmd3(line, 40, 24) == VGPU_RESP_ERR_UNSPEC &&
	    cmd3(line, 24, 24) == VGPU_RESP_ERR_UNSPEC && none_sent(),
	    "a 2D command on a 3D path: ERR_UNSPEC, nothing sent");
	hdr3(&h, VGPU_CMD_RESOURCE_CREATE_3D, 5);
	memcpy(line, &h, sizeof(h));
	tally_check(cmd3(line, 72, 24) == VGPU_RESP_ERR_UNSPEC && none_sent(),
	    "virgl's RESOURCE_CREATE_3D: ERR_UNSPEC, nothing sent");

	hdr3(&h, VGPU_CMD_RESOURCE_UNREF, 0);
	memcpy(line, &h, sizeof(h));
	memcpy(line + 24, &(uint32_t){ 10 }, 4);
	tally_check(cmd3(line, 32, 24) == OK &&
	    next_msg(1000) == VGW_RES_UNREF &&
	    cmd3(line, 32, 24) == VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
	    none_sent(), "RESOURCE_UNREF of a blob: sent once, then refused");
	hdr3(&h, VGPU_CMD_CTX_DESTROY, 5);
	tally_check(cmd3(&h, sizeof(h), 24) == OK &&
	    next_msg(1000) == VGW_CTX_DESTROY &&
	    cmd3(&h, sizeof(h), 24) == VGPU_RESP_ERR_INVALID_CONTEXT_ID,
	    "CTX_DESTROY: sent once, then refused");
	tally_check(halted() == 0, "no refusal above halted the guest");
}

/* SUBMIT_3D: pieces, its bound, the copy of the take, full buffers. */
static void
test_submit(void)
{
	uint32_t	i, ok;

	tally_check(nctx_up(64 << 10) && ctx_make(0, 1),
	    "a context for SUBMIT_3D");
	submit_post(0, BIG_CMD(0), 1, SUB_MAX, 0x5a, 0, 0);
	notify();
	reap();
	tally_check(got[0] && resp_of(0).type == OK,
	    "a SUBMIT_3D of 1 MiB answered at once, the socket full: the "
	    "vcpu returns");
	tally_check(read_submit(SUB_MAX, 0x5a),
	    "its 1 MiB in pieces of 32 KiB at "
	    "most, in order, sent on POLLOUT as the socket drains");
	tally_check(none_sent(), "nothing more sent");
	submit_post(0, BIG_CMD(0), 1, SUB_MAX + 1, 0x5a, 0, 0);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "a SUBMIT_3D of 1 MiB and one byte refused, nothing "
	    "sent");
	submit_post(0, BIG_CMD(0), 1, 0, 0x5a, 0, 0);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a SUBMIT_3D of no bytes refused");
	submit_post(0, BIG_CMD(0), 2, 64, 0x5a, 0, 0);
	notify();
	reap();
	tally_check(got[0] &&
	    resp_of(0).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    none_sent(), "a SUBMIT_3D of a context not live refused");

	/*
	 * The socket full of a first SUBMIT, a second's chain taken into
	 * the send buffer; the guest then rewrites the second's bytes and
	 * its descriptors.  vmm-gfx gets the bytes of the take.
	 */
	submit_post(0, BIG_CMD(0), 1, SUB_MAX, 0x11, 0, 0);
	submit_post(1, BIG_CMD(1), 1, 4096, 0x22, 0, 0);
	notify();
	memset(gpa(BIG_CMD(1) + 32), 0x33, 4096);
	desc_set(2, BIG_CMD(0), 4096 + 32, DESC_F_NEXT, 3);
	(void)reg_read(R_STATUS);	/* the mutex: before the io thread */
	reap();
	tally_check(got[0] && got[1], "two SUBMIT_3D taken, the socket full");
	tally_check(read_submit(SUB_MAX, 0x11) && read_submit(4096, 0x22) &&
	    none_sent(), "a guest that rewrites a taken chain's bytes and "
	    "descriptors: vmm-gfx gets the bytes of the take, in order, "
	    "nothing between");

	/* The send buffer full: the third chain waits on the ring, unread. */
	submit_post(0, BIG_CMD(0), 1, SUB_MAX, 0x41, 0, 0);
	submit_post(1, BIG_CMD(1), 1, SUB_MAX, 0x42, 0, 0);
	submit_post(2, BIG_CMD(2), 1, SUB_MAX, 0x43, 0, 0);
	notify();
	reap();
	tally_check(got[0] && got[1] && !got[2],
	    "the send buffer full: the third "
	    "SUBMIT_3D left on the ring, untaken");
	memset(gpa(BIG_CMD(2) + 32), 0x44, SUB_MAX);
	(void)reg_read(R_STATUS);
	tally_check(read_submit(SUB_MAX, 0x41) && read_submit(SUB_MAX, 0x42) &&
	    read_submit(SUB_MAX, 0x44) && wait_got(2, 1000) &&
	    resp_of(2).type == OK, "taken when the socket drained, read then: "
	    "the bytes as they were at its take");
	for (ok = 1, i = 0; i < 3; i++)
		ok = ok && got[i] == 1;
	tally_check(ok && halted() == 0,
	    "each answered once, the guest running");
}

/* Fences: per timeline, in id order, held behind earlier ones. */
static void
test_fences(void)
{
	struct vgpu_get_capset_info	gi;
	uint32_t			i;

	tally_check(nctx_up(0) && ctx_make(0, 1), "a context for the fences");
	submit_post(1, SLOT_CMD(1), 1, 64, 1, 20, 0);
	submit_post(2, SLOT_CMD(2), 1, 64, 2, 21, 0);
	submit_post(3, SLOT_CMD(3), 1, 64, 3, 22, 0);
	submit_post(4, SLOT_CMD(4), 1, 64, 4, 23, 1);
	submit_post(5, SLOT_CMD(5), 1, 64, 5, 24, ~0U);
	notify();
	tally_check(read_submit(64, 1) && read_fence(hd(1), 0, 20) &&
	    read_submit(64, 2) && read_fence(hd(1), 0, 21) &&
	    read_submit(64, 3) && read_fence(hd(1), 0, 22) &&
	    read_submit(64, 4) && read_fence(hd(1), 1, 23) &&
	    read_submit(64, 5) && read_fence(0, VGW_RING_DEVICE, 24),
	    "fenced SUBMIT_3D on three timelines: each sent, then its FENCE");
	reap();
	tally_check(!got[1] && !got[2] && !got[3] && !got[4] && !got[5],
	    "every fenced chain held");
	norder = 0;
	tally_check(vgfx_signal(gfx, 0, VGW_RING_DEVICE, 24) == 0 &&
	    wait_got(5, 1000) && !got[4] && !got[1], "the device's fence 24 "
	    "signaled: its chain answered, the rings' still held");
	tally_check(vgfx_signal(gfx, hd(1), 1, 23) == 0 && wait_got(4, 1000) &&
	    !got[1], "ring 1's fence 23: answered, out of order across "
	    "timelines");
	tally_check(vgfx_signal(gfx, hd(1), 0, 22) == 0 && wait_got(3, 1000) &&
	    got[1] && got[2] && norder == 5 && order[2] == 1 &&
	    order[3] == 2 && order[4] == 3, "ring 0's fence 22: 20, 21 and 22 "
	    "answered, in id order");
	tally_check(resp_of(1).flags == VGPU_FLAG_FENCE &&
	    resp_of(1).fence_id ==
	    20 && resp_of(3).fence_id == 22, "each answer echoes its fence");

	submit_post(1, SLOT_CMD(1), 1, 64, 1, 22, 0);
	notify();
	reap();
	tally_check(got[1] &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    resp_of(1).flags == 0 && none_sent(), "a fence equal to its "
	    "timeline's last: refused at once, its fence clear, nothing sent");
	submit_post(1, SLOT_CMD(1), 1, 64, 1, 5, 0);
	notify();
	reap();
	tally_check(got[1] &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "a fence below its timeline's last: refused");
	submit_post(1, SLOT_CMD(1), 1, 64, 1, 30, 64);
	notify();
	reap();
	tally_check(got[1] &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    none_sent(), "a fence on ring 64: refused");
	submit_post(1, SLOT_CMD(1), 7, 64, 1, 30, 0);
	notify();
	reap();
	tally_check(got[1] &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    resp_of(1).flags == VGPU_FLAG_FENCE && resp_of(1).fence_id == 30 &&
	    none_sent(), "a fence on a ring of a context not live: "
	    "ERR_INVALID_CONTEXT_ID at once, the fence echoed for the guest's "
	    "waiter, nothing sent");

	/* A fenced capset query, held behind a SUBMIT of its timeline. */
	submit_post(1, SLOT_CMD(1), 1, 64, 9, 30, ~0U);
	memset(&gi, 0, sizeof(gi));
	hdr3(&gi.hdr, VGPU_CMD_GET_CAPSET_INFO, 0);
	fence3(&gi.hdr, 31, ~0U);
	post(2, &gi, sizeof(gi), 40);
	notify();
	tally_check(read_submit(64, 9) && read_fence(0, VGW_RING_DEVICE, 30) &&
	    read_fence(0, VGW_RING_DEVICE, 31), "a fenced capset query: held "
	    "behind a FENCE of its own");
	reap();
	tally_check(!got[1] && !got[2], "both held");
	tally_check(vgfx_signal(gfx, 0, VGW_RING_DEVICE, 30) == 0 &&
	    wait_got(1, 1000) && (ms_sleep(20), reap(), !got[2]),
	    "the SUBMIT's fence: it answered, the query still held");
	tally_check(vgfx_signal(gfx, 0, VGW_RING_DEVICE, 31) == 0 &&
	    wait_got(2, 1000) && resp_of(2).type == VGPU_RESP_OK_CAPSET_INFO &&
	    ((struct vgpu_resp_capset_info *)gpa(SLOT_RESP(2)))->capset_id ==
	    DRM_CAP, "the query's fence: answered, from the cache");

	/* A fenced CTX_CREATE waits for both its fence and its REPLY. */
	ctx_post(3, 2, DRM_CAP);
	{
		struct vgpu_ctrl_hdr	h;

		memcpy(&h, gpa(SLOT_CMD(3)), sizeof(h));
		fence3(&h, 40, ~0U);
		memcpy(gpa(SLOT_CMD(3)), &h, sizeof(h));
	}
	notify();
	i = next_msg(1000);
	{
		struct vgw_hdr	h;

		memcpy(&h, rbuf, sizeof(h));
		tally_check(i == VGW_CTX_CREATE && read_fence(0,
		    VGW_RING_DEVICE,
		    40) && vgfx_signal(gfx, 0, VGW_RING_DEVICE, 40) == 0 &&
		    (ms_sleep(20), reap(), !got[3]) &&
		    vgfx_reply(gfx, h.seq, VGPU_RESP_ERR_OUT_OF_MEMORY) == 0 &&
		    wait_got(3, 1000) &&
		    resp_of(3).type == VGPU_RESP_ERR_OUT_OF_MEMORY &&
		    resp_of(3).fence_id == 40, "a fenced CTX_CREATE: answered "
		    "once its fence and its REPLY came, with the REPLY's code");
	}
	/*
	 * vmm-gfx refused context 2, and the guest's kernel never reads that
	 * answer: what it sends on 2 is refused by the VMM, nothing sent.
	 */
	submit_post(5, SLOT_CMD(5), 2, 64, 1, 0, 0);
	notify();
	reap();
	tally_check(got[5] &&
	    resp_of(5).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    none_sent(), "a SUBMIT_3D on a context vmm-gfx refused: "
	    "ERR_INVALID_CONTEXT_ID, nothing sent");
	submit_post(5, SLOT_CMD(5), 2, 64, 1, 41, 0);
	notify();
	reap();
	tally_check(got[5] &&
	    resp_of(5).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    resp_of(5).fence_id == 41 && none_sent(), "a fenced one on its "
	    "ring: the same at once, the fence echoed");
	{
		struct vgpu_resource_create_blob	b;
		struct vgpu_ctx_resource		a;
		struct vgw_hdr				m;

		memset(&b, 0, sizeof(b));
		hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, 1);
		b.resource_id = 20;
		b.blob_mem = VGPU_BLOB_MEM_HOST3D;
		b.blob_flags = VGPU_BLOB_FLAG_MAPPABLE;
		b.size = 4096;
		post(6, &b, sizeof(b), 24);
		notify();
		i = next_msg(1000);
		memcpy(&m, rbuf, sizeof(m));
		tally_check(i == VGW_BLOB_CREATE && vgfx_reply(gfx, m.seq,
		    VGPU_RESP_ERR_OUT_OF_MEMORY) == 0 && wait_got(6, 1000) &&
		    resp_of(6).type == VGPU_RESP_ERR_OUT_OF_MEMORY,
		    "a blob vmm-gfx refused: its code to the guest");
		memset(&a, 0, sizeof(a));
		hdr3(&a.hdr, VGPU_CMD_CTX_ATTACH_RESOURCE, 1);
		a.resource_id = 20;
		hdr3(&b.hdr, VGPU_CMD_RESOURCE_UNREF, 0);
		memcpy(gpa(SLOT_CMD(7)), &b.hdr, sizeof(b.hdr));
		memcpy(gpa(SLOT_CMD(7)) + sizeof(b.hdr), &b.resource_id, 4);
		post(7, NULL, 32, 24);
		notify();
		reap();
		tally_check(cmd3(&a, sizeof(a), 24) ==
		    VGPU_RESP_ERR_INVALID_RESOURCE_ID && got[7] &&
		    resp_of(7).type == VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
		    none_sent(), "then its ATTACH and UNREF: "
		    "ERR_INVALID_RESOURCE_ID, nothing sent");
		tally_check(blob3(6, 1, 20, VGPU_BLOB_MEM_HOST3D, 0, 4096,
		    0) == OK,
		    "and its id may be made again");
	}
	tally_check(ctx_make(3, 2),
	    "context 2 made again: the refused one's id "
	    "free");
	/*
	 * A CTX_DESTROY fenced on its own context's ring: the context stays,
	 * dying, until that fence signals, so the FENCE names it and its
	 * signal finds it -- vmm-gfx signals a FENCE on a context it has
	 * destroyed (vgpu_wire.h); then its id is free again.
	 */
	tally_check(ctx_make(4, 3), "context 3");
	{
		struct vgpu_ctrl_hdr	h;

		hdr3(&h, VGPU_CMD_CTX_DESTROY, 3);
		fence3(&h, 50, 2);
		post(4, &h, sizeof(h), 24);
	}
	notify();
	tally_check(next_msg(1000) == VGW_CTX_DESTROY && read_fence(hd(3), 2,
	    50) &&
	    (reap(), !got[4]), "a CTX_DESTROY fenced on its own ring: sent, "
	    "its FENCE naming the context, held");
	tally_check(vgfx_signal(gfx, hd(3), 2, 50) == 0 && wait_got(4, 1000) &&
	    resp_of(4).type == OK && ctx_make(4, 3), "its fence: answered; "
	    "the context gone, its id free again");
	/*
	 * A program killed with work in flight: context 3 destroyed with a
	 * fence held on its ring 0, and the guest's kernel gives the next
	 * program's context the same id at once.
	 */
	{
		struct vgpu_ctrl_hdr	h;
		uint32_t		old = hd(3);

		submit_post(5, SLOT_CMD(5), 3, 64, 7, 60, 0);
		hdr3(&h, VGPU_CMD_CTX_DESTROY, 3);
		post(6, &h, sizeof(h), 24);
		notify();
		tally_check(read_submit(64, 7) && read_fence(old, 0, 60) &&
		    next_msg(1000) == VGW_CTX_DESTROY && wait_got(6, 1000) &&
		    resp_of(6).type == OK && (reap(), !got[5]),
		    "context 3 destroyed, a fence still held on its ring");
		tally_check(ctx_make(7, 3) && hd(3) != old,
		    "context 3 made again "
		    "while the old one dies: OK, a new handle");
		submit_post(1, SLOT_CMD(1), 3, 64, 8, 1, 0);
		notify();
		tally_check(read_submit(64, 8) && read_fence(hd(3), 0, 1) &&
		    vgfx_signal(gfx, hd(3), 0, 1) == 0 && wait_got(1, 1000) &&
		    (reap(), !got[5]), "the new one's fence 1: its chain "
		    "answered, the old one's fence 60 still held");
		tally_check(vgfx_signal(gfx, old, 0, 60) == 0 && wait_got(5,
		    1000) &&
		    resp_of(5).type == OK && resp_of(5).fence_id == 60,
		    "the old one's fence: answered, each timeline its own");
	}
	tally_check(halted() == 0 &&
	    !(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET), "the device runs");
}

/*
 * What vmm-gfx refused, undone in the VMM.  The guest's ring does not
 * wait for a REPLY: a SUBMIT fenced on a context's ring and an ATTACH of
 * a blob are sent before vmm-gfx refuses either.  Then the context is not
 * live -- dying, until the fence vmm-gfx signals as for one it destroyed
 * -- nor the blob, and nothing more of either is sent; each id is made
 * again, and works.  Last, everything gone, a reset the device runs on:
 * the VMM keeps no context, blob or chain of what was refused.
 */
static void
test_refused(void)
{
	struct vgpu_ctx_resource	a;
	struct vgpu_resource_unref	u;
	struct vgpu_ctrl_hdr		h;
	struct vgw_ctx_create		c;
	struct vgw_hdr			m;

	tally_check(nctx_up(0) && ctx_make(0, 1), "a context, for a blob");
	memset(&c, 0, sizeof(c));
	ctx_post(1, 2, DRM_CAP);
	submit_post(2, SLOT_CMD(2), 2, 64, 0x33, 1, 0);
	notify();
	tally_check(next_msg(1000) == VGW_CTX_CREATE &&
	    (memcpy(&c, rbuf, sizeof(c)), read_submit(64, 0x33)) &&
	    read_fence(c.ctx, 0, 1) && (reap(), !got[1] && !got[2]),
	    "CTX_CREATE of 2, a SUBMIT fenced on its ring behind it: both "
	    "sent, both held");
	tally_check(vgfx_reply(gfx, c.hdr.seq,
	    VGPU_RESP_ERR_OUT_OF_MEMORY) == 0 &&
	    wait_got(1, 1000) &&
	    resp_of(1).type == VGPU_RESP_ERR_OUT_OF_MEMORY &&
	    (ms_sleep(20), reap(), !got[2]), "vmm-gfx refuses context 2: "
	    "its code to the guest, the SUBMIT still held on its fence");
	submit_post(3, SLOT_CMD(3), 2, 64, 0x44, 0, 0);
	notify();
	reap();
	tally_check(got[3] &&
	    resp_of(3).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    none_sent(), "a SUBMIT_3D on it: ERR_INVALID_CONTEXT_ID, "
	    "nothing sent");
	submit_post(3, SLOT_CMD(3), 2, 64, 0x44, 2, 0);
	notify();
	reap();
	tally_check(got[3] &&
	    resp_of(3).type == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    resp_of(3).flags == VGPU_FLAG_FENCE && resp_of(3).fence_id == 2 &&
	    none_sent(), "a fenced one on its ring: the same, the fence "
	    "echoed");
	hdr3(&h, VGPU_CMD_CTX_DESTROY, 2);
	tally_check(cmd3(&h, sizeof(h),
	    24) == VGPU_RESP_ERR_INVALID_CONTEXT_ID &&
	    none_sent(), "its CTX_DESTROY: ERR_INVALID_CONTEXT_ID, nothing "
	    "sent");
	tally_check(ctx_make(4, 2) && hd(2) != c.ctx,
	    "context 2 made again while "
	    "the refused one dies: OK, a new handle");
	submit_post(5, SLOT_CMD(5), 2, 64, 0x55, 1, 0);
	notify();
	tally_check(read_submit(64, 0x55) && read_fence(hd(2), 0, 1) &&
	    vgfx_signal(gfx, hd(2), 0, 1) == 0 && wait_got(5, 1000) &&
	    resp_of(5).type == OK && (reap(), !got[2]), "it works: its "
	    "SUBMIT sent by its own handle, its fence answered");
	tally_check(vgfx_signal(gfx, c.ctx, 0, 1) == 0 && wait_got(2, 1000) &&
	    resp_of(2).fence_id == 1, "the refused one's fence, signaled by "
	    "its handle: its chain answered, the context gone");

	{
		struct vgpu_resource_create_blob	b;

		memset(&b, 0, sizeof(b));
		hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, 1);
		b.resource_id = 20;
		b.blob_mem = VGPU_BLOB_MEM_HOST3D;
		b.size = 4096;
		post(6, &b, sizeof(b), 24);
	}
	notify();
	memset(&a, 0, sizeof(a));
	hdr3(&a.hdr, VGPU_CMD_CTX_ATTACH_RESOURCE, 1);
	a.resource_id = 20;
	tally_check(next_msg(1000) == VGW_BLOB_CREATE &&
	    (memcpy(&m, rbuf, sizeof(m)), cmd3(&a, sizeof(a), 24) == OK) &&
	    next_msg(1000) == VGW_CTX_RES && (reap(), !got[6]),
	    "BLOB_CREATE of 20 held, its ATTACH behind it: both sent");
	tally_check(vgfx_reply(gfx, m.seq, VGPU_RESP_ERR_OUT_OF_MEMORY) == 0 &&
	    wait_got(6, 1000) &&
	    resp_of(6).type == VGPU_RESP_ERR_OUT_OF_MEMORY,
	    "vmm-gfx refuses blob 20: its code to the guest");
	memset(&u, 0, sizeof(u));
	hdr3(&u.hdr, VGPU_CMD_RESOURCE_UNREF, 0);
	u.resource_id = 20;
	hdr3(&a.hdr, VGPU_CMD_CTX_DETACH_RESOURCE, 1);
	tally_check(cmd3(&a, sizeof(a),
	    24) == VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
	    (hdr3(&a.hdr, VGPU_CMD_CTX_ATTACH_RESOURCE, 1),
	    cmd3(&a, sizeof(a), 24) == VGPU_RESP_ERR_INVALID_RESOURCE_ID) &&
	    cmd3(&u, sizeof(u), 24) == VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
	    none_sent(), "then its DETACH, ATTACH and UNREF: "
	    "ERR_INVALID_RESOURCE_ID, nothing sent");
	tally_check(blob3(6, 1, 20, VGPU_BLOB_MEM_HOST3D, 0, 4096, 0) == OK &&
	    cmd3(&a, sizeof(a), 24) == OK && next_msg(1000) == VGW_CTX_RES &&
	    cmd3(&u, sizeof(u), 24) == OK && next_msg(1000) == VGW_RES_UNREF,
	    "blob 20 made again: attached and unref'd, each sent");

	hdr3(&h, VGPU_CMD_CTX_DESTROY, 1);
	tally_check(cmd3(&h, sizeof(h), 24) == OK &&
	    next_msg(1000) == VGW_CTX_DESTROY &&
	    (hdr3(&h, VGPU_CMD_CTX_DESTROY, 2), cmd3(&h, sizeof(h), 24)) ==
	    OK && next_msg(1000) == VGW_CTX_DESTROY, "contexts 1 and 2 "
	    "destroyed");
	reg_write(R_STATUS, 0);
	driver_up3d();
	tally_check(reg_read(R_STATUS) == STATUS_LIVE && halted() == 0,
	    "then a reset the device runs on: no context, blob or held chain "
	    "left of what vmm-gfx refused");
}

/*
 * The proof test_3d's check stands on: vgfx_recv catches a descriptor.
 * A message sent with one from an end like the VMM's, as a VMM that broke
 * the rule would send it, is -2, and the descriptor closed; the same
 * message alone is taken.
 */
static void
test_recv_rights(void)
{
	struct vgw_fence	 f;
	struct msghdr		 mh;
	struct cmsghdr		*cp;
	struct iovec		 iov;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	int			 sv[2], fd, low;

	if (vgfx_pair(sv) != 0)
		err(1, "socketpair");
	if ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1)
		err(1, "/dev/null");
	memset(&f, 0, sizeof(f));
	f.hdr.type = VGW_FENCE;
	f.hdr.len = sizeof(f);
	f.ring = VGW_RING_DEVICE;
	f.fence = 1;
	tally_check(write(sv[0], &f, sizeof(f)) == (ssize_t)sizeof(f) &&
	    vgfx_recv(sv[1], rbuf, 1000) == (ssize_t)sizeof(f),
	    "vgfx_recv: a FENCE alone: taken");
	iov.iov_base = &f;
	iov.iov_len = sizeof(f);
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	/* The lowest free number: where the kernel puts what it passes. */
	if ((low = dup(fd)) == -1)
		err(1, "dup");
	(void)close(low);
	tally_check(sendmsg(sv[0], &mh, 0) == (ssize_t)sizeof(f) &&
	    vgfx_recv(sv[1], rbuf, 1000) == -2 &&
	    fcntl(low, F_GETFD) == -1 && errno == EBADF,
	    "vgfx_recv: the same FENCE with a descriptor: caught, and the "
	    "descriptor closed");
	(void)close(fd);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * Mapped host blobs (doc/design-vmm-gfx.md, "MAP_BLOB").  A MAP_BLOB in
 * slot s, of blob res at offset off, notified; the MAP it sends read, of
 * that id and size: its sequence number, 0 when none came.
 */
static uint64_t
map_post(uint32_t s, uint32_t res, uint64_t off, uint64_t size)
{
	struct vgpu_resource_map_blob	mb;
	struct vgw_map			m;

	memset(&mb, 0, sizeof(mb));
	hdr3(&mb.hdr, VGPU_CMD_RESOURCE_MAP_BLOB, 1);
	mb.resource_id = res;
	mb.offset = off;
	post(s, &mb, sizeof(mb), sizeof(struct vgpu_resp_map_info));
	notify();
	if (next_msg(1000) != VGW_MAP)
		return (0);
	memcpy(&m, rbuf, sizeof(m));
	return (m.res == res && m.size == size ? m.hdr.seq : 0);
}

/* Slot s answered OK_MAP_INFO with cache, its memslot k of size at off. */
static int
mapped(uint32_t s, uint32_t cache, uint32_t k, uint64_t off, uint64_t size)
{
	struct vgpu_resp_map_info	r;

	if (!wait_got(s, 1000))
		return (0);
	memcpy(&r, gpa(SLOT_RESP(s)), sizeof(r));
	return (r.hdr.type == VGPU_RESP_OK_MAP_INFO && r.map_info == cache &&
	    MSL(k).slot == VGPU_N_SLOT(inst) + k &&
	    MSL(k).guest_phys_addr == HVB + off &&
	    MSL(k).memory_size == size &&
	    MSL(k).userspace_addr != 0);
}

/* Memslot k deleted, and the range it mapped no longer mapped. */
static int
unmapped(uint32_t k, uint64_t uaddr)
{
	unsigned char	v;

	return (MSL(k).memory_size == 0 &&
	    mincore((void *)(uintptr_t)uaddr, 4096, &v) == -1 &&
	    errno == ENOMEM);
}

static void
blob_unref(uint32_t res)
{
	struct vgpu_resource_unref	u;

	memset(&u, 0, sizeof(u));
	hdr3(&u.hdr, VGPU_CMD_RESOURCE_UNREF, 0);
	u.resource_id = res;
	post(2, &u, sizeof(u), 24);
	notify();
	reap();
}

/*
 * A dma-buf of size bytes: a udmabuf of a memfd, as no GPU is needed for
 * one; -1 where /dev/udmabuf does not open (it is the kvm group's).
 */
static int
udmabuf_of(uint64_t size)
{
	struct udmabuf_create	c;
	int			dev, mfd, fd;

	if ((dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) == -1)
		return (-1);
	mfd = mfd_of(size, 1);
	memset(&c, 0, sizeof(c));
	c.memfd = (uint32_t)mfd;
	c.flags = UDMABUF_FLAGS_CLOEXEC;
	c.size = size;
	fd = ioctl(dev, UDMABUF_CREATE, &c);
	(void)close(mfd);
	(void)close(dev);
	return (fd);
}

/*
 * A device with blob 23, two pages, its MAP held in slot 1: the MAP's
 * sequence number.
 */
static uint64_t
map_armed(void)
{
	uint64_t	seq;

	if (!nctx_up(0) || !ctx_make(0, 1) ||
	    blob3(0, 1, 23, VGPU_BLOB_MEM_HOST3D, VGPU_BLOB_FLAG_MAPPABLE, 8192,
	    0) != OK || (seq = map_post(1, 23, 0, 8192)) == 0)
		errx(1, "map_armed");
	return (seq);
}

/*
 * One MAP_REPLY the VMM must refuse, with nfd of fds beside it: the
 * device ends, the held MAP answered ERR_UNSPEC, nothing mapped, and
 * each descriptor that came closed.
 */
static int
map_refused(uint32_t code, uint32_t cache, uint64_t size, const int *fds,
    int nfd, int apart)
{
	static const uint32_t	held[] = { 1 };
	struct vgw_map_reply	r;
	uint64_t		seq;
	int			k[4], i, ok;

	seq = map_armed();
	for (i = 0; i < nfd; i++)
		k[i] = copies(fds[i]);
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_MAP_REPLY;
	r.hdr.len = sizeof(r);
	r.hdr.seq = seq;
	r.code = code;
	r.cache = cache;
	r.size = size;
	ok = (nfd == 0 ? send_raw(&r, sizeof(r)) :
	    send_fds(&r, sizeof(r), fds, nfd, apart)) && ended(held, 1) &&
	    MSL(0).memory_size == 0;
	for (i = 0; i < nfd; i++)
		ok = ok && copies(fds[i]) == k[i];
	return (ok);
}

/* The mappings themselves, then each MAP_REPLY the VMM refuses. */
static void
test_map(void)
{
	static const uint32_t	held[] = { 1 }, held2[] = { 2 };
	struct pollfd		pfd;
	uint64_t		seq, hv;
	uint32_t		ok;
	int			mfd, fd2, k, ep[2], two[2];

	memset(memslot, 0, sizeof(memslot));
	tally_check(nctx_up(0) && ctx_make(0, 1) &&
	    blob3(0, 1, 20, VGPU_BLOB_MEM_HOST3D, VGPU_BLOB_FLAG_MAPPABLE,
	    8192, 0) == OK && blob3(0, 1, 21, VGPU_BLOB_MEM_HOST3D,
	    VGPU_BLOB_FLAG_MAPPABLE, 4096, 0) == OK &&
	    blob3(0, 1, 22, VGPU_BLOB_MEM_HOST3D, VGPU_BLOB_FLAG_MAPPABLE,
	    4096, 0) == OK, "three mappable blobs");
	seq = map_post(1, 20, 0, 8192);
	tally_check(seq != 0 && (reap(), !got[1]),
	    "MAP_BLOB: MAP of its id and "
	    "size sent, the chain held");
	mfd = mfd_of(8192, 1);
	k = copies(mfd);
	tally_check(vgfx_map_reply(gfx, seq, OK, VGW_CACHE_WC, 8192,
	    mfd) == 0 &&
	    mapped(1, VGW_CACHE_WC, 0, 0, 8192) && copies(mfd) == k,
	    "a sealed memfd of the blob's size: mapped, memslot 2 at the "
	    "region's base, WC to the guest, the VMM's descriptor closed");
	hv = MSL(0).userspace_addr;
	tally_check(pwrite(mfd, "swm!", 4, 4096) == 4 &&
	    memcmp((void *)(uintptr_t)(hv + 4096), "swm!", 4) == 0,
	    "the mapping is the memfd's pages");
	tally_check(((hv ^ MSL(0).guest_phys_addr) & (VGPU_HV_ALIGN - 1)) == 0,
	    "the memslot's host and guest addresses agree modulo 2 MiB: KVM "
	    "may map it with large pages");
	(void)close(mfd);
	reap();
	got[1] = 0;
	{
		struct vgpu_resource_map_blob	mb;

		memset(&mb, 0, sizeof(mb));
		hdr3(&mb.hdr, VGPU_CMD_RESOURCE_MAP_BLOB, 1);
		mb.resource_id = 21;
		mb.offset = 4096;
		tally_check(cmd3(&mb, sizeof(mb), 32) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER && none_sent(),
		    "a MAP_BLOB overlapping the guest's own mapping: "
		    "ERR_INVALID_PARAMETER, nothing sent");
		mb.resource_id = 20;
		mb.offset = 1ULL << 30;
		tally_check(cmd3(&mb, sizeof(mb), 32) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER && none_sent(),
		    "a MAP_BLOB of a blob mapped already: refused, nothing "
		    "sent");
	}
	seq = map_post(1, 21, 8192, 4096);
	mfd = mfd_of(4096, 1);
	tally_check(seq != 0 && vgfx_map_reply(gfx, seq, OK, VGW_CACHE_CACHED,
	    4096,
	    mfd) == 0 && mapped(1, VGW_CACHE_CACHED, 1, 8192, 4096),
	    "a second blob next to it: memslot 3, CACHED to the guest");
	(void)close(mfd);
	if ((fd2 = udmabuf_of(4096)) == -1) {
		seq = map_post(1, 22, 12288, 4096);
		mfd = mfd_of(4096, 1);
		ok = seq != 0 && vgfx_map_reply(gfx, seq, OK,
		    VGW_CACHE_UNCACHED, 4096, mfd) == 0 &&
		    mapped(1, VGW_CACHE_UNCACHED, 2, 12288, 4096);
		(void)close(mfd);
		printf("  skip: a dma-buf: /dev/udmabuf does not open here "
		    "(%s)\n", strerror(errno));
	} else {
		seq = map_post(1, 22, 12288, 4096);
		ok = seq != 0 && vgfx_map_reply(gfx, seq, OK,
		    VGW_CACHE_UNCACHED, 4096, fd2) == 0 &&
		    mapped(1, VGW_CACHE_UNCACHED, 2, 12288, 4096);
		(void)close(fd2);
	}
	tally_check(ok, "a third, a dma-buf where one can be made: memslot 4, "
	    "UNCACHED to the guest");

	{
		struct vgpu_resource_unmap_blob	ub;

		memset(&ub, 0, sizeof(ub));
		hdr3(&ub.hdr, VGPU_CMD_RESOURCE_UNMAP_BLOB, 1);
		ub.resource_id = 21;
		tally_check(cmd3(&ub, sizeof(ub), 24) == OK && none_sent() &&
		    unmapped(1, hv + 8192), "UNMAP_BLOB: memslot 3 deleted, "
		    "its range unmapped, nothing sent");
		tally_check(cmd3(&ub, sizeof(ub), 24) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER, "UNMAP_BLOB again: "
		    "refused");
	}
	seq = map_post(1, 21, 8192, 4096);
	mfd = mfd_of(4096, 1);
	tally_check(seq != 0 && vgfx_map_reply(gfx, seq, OK, VGW_CACHE_CACHED,
	    4096,
	    mfd) == 0 && mapped(1, VGW_CACHE_CACHED, 1, 8192, 4096) &&
	    MSL(1).userspace_addr == hv + 8192,
	    "the same blob mapped again at the same offset: it lands");
	(void)close(mfd);
	blob_unref(22);
	tally_check(got[2] && resp_of(2).type == OK &&
	    next_msg(1000) == VGW_RES_UNREF && unmapped(2, hv + 12288),
	    "RESOURCE_UNREF of a mapped blob: memslot 4 deleted, its range "
	    "unmapped, then RES_UNREF sent");
	reg_write(R_STATUS, 0);
	tally_check((reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) &&
	    unmapped(0, hv) && unmapped(1, hv + 8192),
	    "a reset with mappings live: the device ends, every memslot "
	    "deleted, every range unmapped");

	/* vmm-gfx gone: the guest's programs still write what they mapped. */
	seq = map_armed();
	mfd = mfd_of(8192, 1);
	tally_check(vgfx_map_reply(gfx, seq, OK, VGW_CACHE_WC, 8192,
	    mfd) == 0 &&
	    mapped(1, VGW_CACHE_WC, 0, 0, 8192) &&
	    blob3(0, 1, 24, VGPU_BLOB_MEM_HOST3D, VGPU_BLOB_FLAG_MAPPABLE,
	    4096, 0) == OK && map_post(2, 24, 8192, 4096) != 0,
	    "a mapping live, a second's MAP held");
	hv = MSL(0).userspace_addr;
	(void)close(gfx);
	gfx = -1;
	tally_check(ended(held2, 1) && MSL(0).memory_size == 8192 &&
	    pwrite(mfd, "swm!", 4, 4096) == 4 &&
	    memcmp((void *)(uintptr_t)(hv + 4096), "swm!", 4) == 0,
	    "vmm-gfx hangs up with a mapping live: the device ends, the "
	    "memslot kept, the memfd's pages still mapped");
	(void)close(mfd);
	reg_write(R_STATUS, 0);
	tally_check(unmapped(0, hv), "then a reset: the memslot deleted, the "
	    "range unmapped");

	/* Each MAP_REPLY the VMM refuses: the device ends, closed. */
	mfd = mfd_of(8192, 0);
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &mfd, 1, 0),
	    "a memfd not sealed: the device ends, the descriptor closed");
	(void)close(mfd);
	mfd = mfd_of(4096, 1);
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &mfd, 1, 0),
	    "a sealed memfd a page short: the device ends, closed");
	(void)close(mfd);
	if ((fd2 = udmabuf_of(4096)) == -1)
		tally_skip_note(1, "a dma-buf a page short: /dev/udmabuf "
		    "does not open here");
	else {
		tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &fd2, 1, 0),
		    "a dma-buf a page short: the device ends, closed");
		(void)close(fd2);
	}
	if (pipe(two) != 0)
		err(1, "pipe");
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &two[0], 1, 0),
	    "a pipe: the device ends, closed");
	(void)close(two[0]);
	(void)close(two[1]);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, two) != 0)
		err(1, "socketpair");
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &two[0], 1, 0),
	    "a socket: the device ends, closed");
	(void)close(two[0]);
	(void)close(two[1]);
	if ((fd2 = open("/dev/zero", O_RDWR | O_CLOEXEC)) == -1)
		err(1, "/dev/zero");
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, &fd2, 1, 0),
	    "a device file on devtmpfs, which reads as tmpfs: the device "
	    "ends, closed");
	(void)close(fd2);
	two[0] = mfd_of(8192, 1);
	two[1] = mfd_of(8192, 1);
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, two, 2, 0),
	    "two descriptors in one control message, cut short: the device "
	    "ends, each closed");
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, two, 2, 1),
	    "two descriptors in two control messages: the device ends, each "
	    "closed");
	tally_check(map_refused(OK, VGW_CACHE_WC, 4096, two, 1, 0),
	    "a MAP_REPLY whose size is not the kept one: the device ends, "
	    "closed");
	tally_check(map_refused(OK, 0, 8192, two, 1, 0) &&
	    map_refused(OK, 4, 8192, two, 1, 0),
	    "cache types 0 and 4: the device ends, closed");
	tally_check(map_refused(OK, VGW_CACHE_WC, 8192, NULL, 0, 0),
	    "an OK MAP_REPLY with no descriptor: the device ends");
	tally_check(map_refused(VGPU_RESP_ERR_UNSPEC, 0, 0, two, 1, 0),
	    "a descriptor with a MAP_REPLY not OK: the device ends, closed");
	(void)close(two[0]);
	(void)close(two[1]);
	seq = map_armed();
	tally_check(vgfx_reply(gfx, seq, OK) == 0 && ended(held, 1),
	    "a REPLY to a MAP: the device ends");
	seq = map_armed();
	tally_check(vgfx_map_reply(gfx, seq, VGPU_RESP_ERR_INVALID_PARAMETER, 0,
	    0,
	    -1) == 0 && wait_got(1, 1000) &&
	    resp_of(1).type == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    !(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET),
	    "a MAP_REPLY with an error: its code to the guest, the device "
	    "runs on");
	seq = map_post(1, 23, 0, 8192);
	mfd = mfd_of(8192, 1);
	tally_check(seq != 0 && vgfx_map_reply(gfx, seq, OK, VGW_CACHE_WC, 8192,
	    mfd) == 0 && mapped(1, VGW_CACHE_WC, 0, 0, 8192),
	    "and the range free again: the next MAP of it lands");
	(void)close(mfd);

	/* The end pipe: closed as the device ends. */
	if (pipe(ep) != 0)
		err(1, "pipe");
	start_efd = ep[1];
	tally_check(nctx_up(0) && ctx_make(0, 1), "a device with -E");
	pfd.fd = ep[0];
	pfd.events = POLLIN;
	tally_check(poll(&pfd, 1, 0) == 0, "the end pipe open while the device "
	    "runs");
	(void)close(gfx);
	gfx = -1;
	tally_check(poll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLHUP) &&
	    ended(NULL, 0), "vmm-gfx hangs up: the device ends, "
	    "the end pipe closed");
	(void)close(ep[0]);
}

/*
 * The heap's brk pushed up to the region: it grows to one page below the
 * low guard and no further, and the next MAP still lands at the region's
 * base.  The region is put 64 MiB above brk here (mmap, above), as brk
 * and a kernel-placed region are terabytes apart.
 */
static void
test_map_brk(void)
{
#ifdef VGPU_TSAN
	tally_skip_note(4, "brk pushed to the region: not under "
	    "ThreadSanitizer");
#else
	struct vgpu_resource_unmap_blob	 ub;
	uintptr_t			 pg, hv, cur, grow;
	uint64_t			 seq;
	int				 mfd, ok;

	pg = (uintptr_t)sysconf(_SC_PAGESIZE);
	seq = map_armed();
	mfd = mfd_of(8192, 1);
	ok = vgfx_map_reply(gfx, seq, OK, VGW_CACHE_WC, 8192, mfd) == 0 &&
	    mapped(1, VGW_CACHE_WC, 0, 0, 8192);
	hv = (uintptr_t)MSL(0).userspace_addr;
	memset(&ub, 0, sizeof(ub));
	hdr3(&ub.hdr, VGPU_CMD_RESOURCE_UNMAP_BLOB, 1);
	ub.resource_id = 23;
	ok = ok && cmd3(&ub, sizeof(ub), 24) == OK;
	cur = (uintptr_t)sbrk(0);
	tally_check(ok && hv > cur && hv - cur < (128UL << 20),
	    "the region, mapped once, 64 MiB above brk");
	grow = hv - pg - pg - cur;
	tally_check(sbrk((intptr_t)grow) != (void *)-1 &&
	    (uintptr_t)sbrk(0) == hv - 2 * pg,
	    "brk grows to a page below the region's low guard");
	tally_check(sbrk((intptr_t)pg) == (void *)-1 && errno == ENOMEM,
	    "brk pushed into the guard: refused, the guard stops it");
	seq = map_post(1, 23, 0, 8192);
	tally_check(seq != 0 && vgfx_map_reply(gfx, seq, OK, VGW_CACHE_WC, 8192,
	    mfd) == 0 && mapped(1, VGW_CACHE_WC, 0, 0, 8192) &&
	    MSL(0).userspace_addr == hv,
	    "and the next MAP lands at the region's base");
	(void)sbrk(-(intptr_t)grow);
	(void)close(mfd);
#endif
}

#ifndef VGPU_TSAN
/*
 * The VMM's filter in a child, the device made there first (its io
 * thread with it), probed, then a call the filter must kill.  The child
 * writes a '1' for each probe that went as it should.
 */
#define FLT_3D		0	/* a served 3D path: the tail */
#define FLT_FELL	1	/* fallen through: no tail */
#define FLT_NONE	2	/* -G none: no tail */
#define FLT_DEAD	3	/* served, ended before the filter: no tail */

static void
filter_child(int how, int out)
{
	struct msghdr	mh;
	struct iovec	iov;
	struct pollfd	pfd;
	uint8_t		b[64];
	void		*p, *at;
	int		g, gs[VGPU_DEVS], i, ng, mfd, other, rfd = -1, served;
	int		ok;

	mfd = mfd_of(4096, 1);
	if ((other = dup(mfd)) == -1)
		_exit(2);
	/* A page of free address space for the map's mmap to land on. */
	if ((at = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
	    0)) == MAP_FAILED || munmap(at, 4096) != 0)
		_exit(2);
	if (how == FLT_NONE) {
		if (vgpu_start(&vm, "none", -1, -1) != 0)
			_exit(2);
	} else {
		served = how == FLT_3D || how == FLT_DEAD;
		if (start3d("nctx", DRM_CAP, served ? drm_cap : NULL,
		    sizeof(drm_cap), 0) != (served ? 0 : 1))
			_exit(2);
	}
	/*
	 * A REPLY never asked ends the device: the io thread closes -R, and
	 * the fake reads the hang-up.
	 */
	if (how == FLT_DEAD) {
		if ((rfd = region()) < 0 ||
		    vgfx_reply(gfx, 9999, VGPU_RESP_OK_NODATA) != 0)
			_exit(2);
		do {
			pfd.fd = gfx;
			pfd.events = POLLIN;
			if (poll(&pfd, 1, 2000) != 1)
				_exit(2);
		} while (read(gfx, b, sizeof(b)) > 0);
	}
	g = region();
	if ((ng = vgpu_region(gs)) < 0 ||
	    vmm_seccomp_install(0, -1, gs, ng, 0, NULL, 0) != 0)
		_exit(2);
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = b;
	iov.iov_len = sizeof(b);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (how == FLT_3D) {
		/* Each -R, the io thread's flags: the kernel answers. */
		for (ok = g >= 0, i = 0; i < ng; i++)
			ok &= recvmsg(gs[i], &mh, MSG_DONTWAIT |
			    MSG_CMSG_CLOEXEC) == -1 && errno == EAGAIN;
		if (ok)
			(void)write(out, "1", 1);
		/* The map's own mmap. */
		p = mmap(at, 4096, PROT_READ | PROT_WRITE, MAP_SHARED |
		    MAP_FIXED_NOREPLACE, mfd, 0);
		if (p == at)
			(void)write(out, "1", 1);
		/* recvmsg on another descriptor: killed. */
		(void)recvmsg(other, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	} else {
		if (g == -1)
			(void)write(out, "1", 1);
		if (how == FLT_FELL)
			(void)recvmsg(other, &mh, MSG_DONTWAIT |
			    MSG_CMSG_CLOEXEC);
		else if (how == FLT_DEAD)
			(void)recvmsg(rfd, &mh, MSG_DONTWAIT |
			    MSG_CMSG_CLOEXEC);
		else
			(void)mmap(at, 4096, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_FIXED_NOREPLACE, mfd, 0);
	}
	(void)write(out, "x", 1);
	_exit(0);
}

/* A child's probes, and whether the filter killed it (SIGSYS). */
static int
filter_run(int how, char *r, size_t len)
{
	ssize_t	n;
	size_t	off;
	pid_t	pid;
	int	p[2], st;

	vgpu_stop();
	others_close();
	if (gfx != -1)
		(void)close(gfx);
	gfx = -1;
	if (pipe(p) != 0)
		err(1, "pipe");
	(void)fflush(stdout);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		(void)close(p[0]);
		filter_child(how, p[1]);
	}
	(void)close(p[1]);
	/* Each probe is its own write: read them all, to the child's end. */
	off = 0;
	while (off < len - 1 && (n = read(p[0], r + off, len - 1 - off)) > 0)
		off += n;
	r[off] = '\0';
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid)
		err(1, "waitpid");
	return (WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);
}
#endif

/*
 * The VMM's filter (seccomp_vmm.c) as the device leaves it: its tail on
 * a served 3D path, recvmsg on -R and the map's mmap through, recvmsg on
 * another descriptor killed; none when vmm-gfx failed at setup, when it
 * ended the device after setup and before the filter, or on -G none,
 * where recvmsg and that mmap kill, as the first list did.
 */
static void
test_map_filter(void)
{
#ifdef VGPU_TSAN
	tally_skip_note(slots ? 2 : 4,
	    "the VMM's filter: not under ThreadSanitizer");
#else
	char	r[8];
	int	killed;

	killed = filter_run(FLT_3D, r, sizeof(r));
	tally_check(strcmp(r, "11") == 0 && killed,
	    "a served 3D path's filter: "
	    "recvmsg on -R and the map's mmap taken, recvmsg on another "
	    "descriptor kills");
	killed = filter_run(FLT_FELL, r, sizeof(r));
	tally_check(strcmp(r, "1") == 0 && killed,
	    "fallen through at setup: no "
	    "tail, a recvmsg kills");
	if (slots)
		return;
	killed = filter_run(FLT_NONE, r, sizeof(r));
	tally_check(strcmp(r, "1") == 0 && killed, "-G none: the first list "
	    "unchanged, the map's mmap kills");
	killed = filter_run(FLT_DEAD, r, sizeof(r));
	tally_check(strcmp(r, "1") == 0 && killed,
	    "ended by vmm-gfx after setup, "
	    "before the filter: no -R number, no tail, a recvmsg on -R's old "
	    "number kills");
#endif
}

/* A reset with GPU state live ends the device. */
static void
test_reset(void)
{
	tally_check(nctx_up(0) && ctx_make(0, 1), "a context, then a reset");
	reg_write(R_STATUS, 0);
	tally_check(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET,
	    "a reset with a context live: the device ends");
	tally_check(next_msg(1000) == 0 && vgfx_recv(gfx, rbuf, 0) == 0,
	    "its socket closed");
	tally_check(nctx_up(0), "a fresh device");
	reg_write(R_STATUS, 0);
	driver_up3d();
	tally_check(reg_read(R_STATUS) == STATUS_LIVE && ctx_make(0, 1),
	    "a reset with nothing live: the device runs on");
}

/*
 * Four vcpus and the io thread at once: each vcpu thread posts fenced
 * SUBMIT_3D on its own two slots -- a fence from one counter, taken under
 * the driver's lock with its place on the ring, so ids increase in ring
 * order as the guest's kernel makes them -- and notifies outside it; the
 * fake vmm-gfx, on a thread of its own, signals every fence; the io
 * thread answers.  Under ThreadSanitizer an access outside the device's
 * mutex is a race reported.
 */
#define FOUR_N		500
#define FOUR_T		4

static pthread_mutex_t	driver_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t		four_fence;
static int		four_busy[NSLOT];
static int		four_stop;
static struct vgfx_stats four_st;

static void *
four_one(void *arg)
{
	uint32_t	t = (uint32_t)(uintptr_t)arg, s, i;
	int		found;

	for (i = 0; i < FOUR_N;) {
		(void)pthread_mutex_lock(&driver_mtx);
		reap();
		for (s = 2 * t, found = 0; s < 2 * t + 2 && !found; s++) {
			if (four_busy[s] && got[s] == 0)
				continue;
			four_busy[s] = 1;
			submit_post(s, SLOT_CMD(s), 1, 64, (uint8_t)s,
			    ++four_fence, s % 2 ? s % 4 : ~0U);
			found = 1;
		}
		(void)pthread_mutex_unlock(&driver_mtx);
		if (!found) {
			(void)sched_yield();
			continue;
		}
		i++;
		notify();
		reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	}
	return (NULL);
}

static void *
four_gfx(void *arg)
{
	(void)arg;
	vgfx_serve(gfx, &four_st, &four_stop, 0, 0);
	return (NULL);
}

static void
test_four(void)
{
	pthread_t	t[FOUR_T], g;
	uint64_t	total;
	uint32_t	i, s;
	int		n, k;

	tally_check(nctx_up(0) && ctx_make(0, 1), "a context for four vcpus");
	memset(four_busy, 0, sizeof(four_busy));
	memset(&four_st, 0, sizeof(four_st));
	four_fence = 0;
	four_stop = 0;
	if (pthread_create(&g, NULL, four_gfx, NULL) != 0)
		err(1, "pthread_create");
	for (i = 0, n = 0; i < FOUR_T; i++)
		if (pthread_create(&t[i], NULL, four_one,
		    (void *)(uintptr_t)i) == 0)
			n++;
	for (k = 0; k < n; k++)
		(void)pthread_join(t[k], NULL);
	for (k = 0; k < 5000; k++) {
		(void)pthread_mutex_lock(&driver_mtx);
		reap();
		for (s = 0, total = 0; s < NSLOT; s++)
			total += got[s] != 0 || !four_busy[s];
		(void)pthread_mutex_unlock(&driver_mtx);
		if (total == NSLOT)
			break;
		ms_sleep(1);
	}
	__atomic_store_n(&four_stop, 1, __ATOMIC_RELEASE);
	(void)pthread_join(g, NULL);
	tally_check(n == FOUR_T && total == NSLOT && norder > 0,
	    "four vcpus, the io thread and vmm-gfx at once: every chain "
	    "answered");
	tally_check(four_st.bad == 0 && four_st.fence == FOUR_T * FOUR_N &&
	    four_st.submit == FOUR_T * FOUR_N, "vmm-gfx got every SUBMIT and "
	    "FENCE, each in order, none with a descriptor");
	tally_check(halted() == 0 &&
	    !(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET),
	    "the device and the guest run on");
}

/*
 * vmm-gfx reads as it pleases: a pass that found no room for a chain may
 * see the socket take every unsent byte before it ends, and then no
 * POLLOUT is coming for the chain left on the ring.  vmm-gfx reads on a
 * thread of its own as fast as it can, behind a small socket; each round
 * is three SUBMIT_3D of 1 MiB, the third of which waits for room.  Every
 * chain must be answered; the third is fenced on the device's timeline,
 * so its answer says vmm-gfx has read the round whole.
 */
#define RACE_N		40

static void
test_drain_race(void)
{
	pthread_t	g;
	uint32_t	r, s, lost = 0;

	tally_check(nctx_up(64 << 10) && ctx_make(0, 1),
	    "a context, the socket "
	    "small");
	memset(&four_st, 0, sizeof(four_st));
	four_stop = 0;
	if (pthread_create(&g, NULL, four_gfx, NULL) != 0)
		err(1, "pthread_create");
	for (r = 0; r < RACE_N; r++) {
		for (s = 0; s < 3; s++)
			submit_post(s, BIG_CMD(s), 1, SUB_MAX, (uint8_t)s,
			    s == 2 ? r + 1 : 0, ~0U);
		notify();
		for (s = 0; s < 3; s++)
			lost += !wait_got(s, 2000);
	}
	__atomic_store_n(&four_stop, 1, __ATOMIC_RELEASE);
	(void)pthread_join(g, NULL);
	tally_check(lost == 0 && four_st.bad == 0 &&
	    four_st.submit_bytes == 3ULL * RACE_N * SUB_MAX &&
	    four_st.fence == RACE_N,
	    "vmm-gfx draining as a pass ends: every chain taken and answered, "
	    "every byte sent, none lost to a POLLOUT that never came");
}

static void
test_3d(void)
{
	(void)signal(SIGPIPE, SIG_IGN);
	test_setup();
	test_offer();
	test_ctx_blob();
	test_blob_mem();
	test_submit();
	test_fences();
	test_refused();
	test_reset();
	test_broken();
	test_recv_rights();
	test_map();
	test_map_brk();
	test_map_filter();
	tally_check(nmsgs > 0 && nbad == 0,
	    "every message the VMM sent read with "
	    "recvmsg and room for a descriptor: none carried control data, "
	    "none was cut short");
	test_four();
	test_drain_race();
	vgpu_stop();
	if (gfx != -1)
		(void)close(gfx);
}

/*
 * What only the gfx VM's slots' devices have (doc/design-gfx-vm.md,
 * decisions 33, 35 and 36): with a client's device alone, the slots'
 * windows are not its; a slot whose vmm-gfx gives no CAPSET is dead,
 * not on the no-GPU path, and the others go on; four that give none
 * cost one 5-second deadline, not four; a frame channel that is not a
 * socket that takes descriptors refused.
 */
static void
test_slot_setup(void)
{
	uint8_t		data[4];
	uint64_t	t0, dt;
	int		ffd[VGPU_DEVS], rfd[VGPU_DEVS], efd[VGPU_DEVS];
	int		p[2], n, ok, g[VGPU_DEVS];

	slots = 0;
	inst = 0;
	tally_check(nctx_up(0) && vgpu_mmio(&vm, VGPU_N_MMIO(1), 4, data,
	    0) == 0 &&
	    vgpu_mmio(&vm, VGPU_N_MMIO(VGPU_DEVS) - 4, 4, data, 0) == 0,
	    "a client's device alone: the slots' windows are not its");

	slots = 1;
	inst = 2;
	tally_check(start3d("nctx", DRM_CAP, NULL, 0, 0) == 1 &&
	    (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_SCANOUTS) == 0 &&
	    vgpu_region(g) == VGPU_DEVS - 1,
	    "-Y: slot 3's vmm-gfx hangs up at setup: its device dead, no "
	    "scanout, never the no-GPU path; the other three served");
	inst = 1;
	tally_check(reg_read(R_DEVICE_ID) == VMMIO_ID_GPU &&
	    !(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET) &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_CAPSETS) == 1,
	    "and slot 2's device, beside it, on the native context path");

	vgpu_stop();
	others_close();
	inst = 0;
	for (n = 0; n < VGPU_DEVS; n++) {
		rfd[n] = other_pair();
		ffd[n] = other_pair();
		efd[n] = -1;
	}
	t0 = now();
	ok = vgpu_slots_start(&vm, rfd, ffd, efd) == 0;
	dt = now() - t0;
	for (n = 0; n < VGPU_DEVS; n++) {
		inst = n;
		ok = ok && (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET);
	}
	tally_check(ok && dt >= 4900 && dt < 7000 && vgpu_region(g) == 0,
	    "-Y: four vmm-gfx that give no CAPSET: one 5-second deadline for "
	    "all four, every device dead, no region");
	vgpu_stop();
	others_close();

	for (n = 0; n < VGPU_DEVS; n++) {
		rfd[n] = other_pair();
		if (vgfx_capset(others[nothers - 1], DRM_CAP, 0, drm_cap,
		    sizeof(drm_cap)) != 0)
			err(1, "capset");
		ffd[n] = other_pair();
	}
	if (pipe(p) != 0)
		err(1, "pipe");
	(void)close(ffd[3]);
	ffd[3] = p[0];
	tally_check(vgpu_slots_start(&vm, rfd, ffd, efd) == -1,
	    "-Y: a frame channel that is a pipe: refused");
	(void)close(p[0]);
	(void)close(p[1]);
	for (n = 0; n < VGPU_DEVS; n++) {
		(void)close(rfd[n]);
		if (n < VGPU_DEVS - 1)
			(void)close(ffd[n]);
	}
	vgpu_stop();
	others_close();
}

/*
 * A slot's blob, for the trunk (vgpu_slot_ops): known to the VMM at its
 * BLOB_CREATE, but made (gem and exp 0) only once vmm-gfx's REPLY to it
 * came OK; before that 1, so its MAPX or EXPORTX waits -- one sent then
 * could reach vmm-gfx before the BLOB_CREATE.
 */
static void
test_slot_made(void)
{
	const struct vgt_ops		*ops = vgpu_slot_ops();
	struct vgpu_resource_create_blob b;
	struct vgw_blob_create		 m;
	uint64_t			 mark;
	uint32_t			 cache, s = (uint32_t)inst + 1;
	int				 before, beforex, after, afterx;

	mark = ops->mark(s);
	if (!ctx_make(1, 14))
		errx(1, "slot made: no context");
	memset(&b, 0, sizeof(b));
	hdr3(&b.hdr, VGPU_CMD_RESOURCE_CREATE_BLOB, 14);
	b.resource_id = 901;
	b.blob_mem = VGPU_BLOB_MEM_HOST3D;
	b.blob_flags = VGPU_BLOB_FLAG_MAPPABLE | VGPU_BLOB_FLAG_SHAREABLE;
	b.blob_id = 77;
	b.size = 8192;
	post(2, &b, sizeof(b), 24);
	notify();
	reap();
	if (next_msg(1000) != VGW_BLOB_CREATE)
		errx(1, "slot made: no BLOB_CREATE");
	memcpy(&m, rbuf, sizeof(m));
	before = ops->gem(s, 901, 8192, mark, &cache);
	beforex = ops->exp(s, 901, mark);
	if (vgfx_reply(gfx, m.hdr.seq, OK) != 0 || !wait_got(2, 1000))
		errx(1, "slot made: no answer");
	after = ops->gem(s, 901, 8192, mark, &cache);
	afterx = ops->exp(s, 901, mark);
	tally_check(before == 1 && beforex == 1 && after == 0 && afterx == 0,
	    "a slot's blob: 1 to the trunk while its BLOB_CREATE waits for "
	    "vmm-gfx's REPLY, 0 once it came OK");
	tally_check(ops->gem(s, 901, 4096, mark, &cache) == 0 &&
	    ops->gem(s, 901, 12288, mark, &cache) == -1,
	    "a MAP smaller than its G, anv's compression data behind the "
	    "memory: 0; one larger: -1");
	blob_unref(901);
	tally_check(next_msg(1000) == VGW_RES_UNREF &&
	    ops->gem(s, 901, 8192, mark, &cache) == -1,
	    "and gone at its unref");
}

/*
 * The 3D tests again on each gfx VM slot's device, all four started
 * together (decision 35): its own window, line, region and memslots;
 * the setup and the region's brk test are instance 0's, above.
 */
static void
test_slots(void)
{
	char	name[96];

	test_slot_setup();
	slots = 1;
	for (inst = 0; inst < VGPU_DEVS; inst++) {
		printf("-- slot %d's device --\n", inst + 1);
		tally_check(start3d("nctx", DRM_CAP, drm_cap, sizeof(drm_cap),
		    0) ==
		    0 && next_msg(1000) == VGW_HELLO, "-Y: the four devices "
		    "start, HELLO on this one's socket");
		irq_up = 0;
		test_offer();
		(void)snprintf(name, sizeof(name), "its interrupts on line "
		    "%d alone", VGPU_N_IRQ(inst));
		tally_check(irq_up == 1U << VGPU_N_IRQ(inst), "%s", name);
		test_ctx_blob();
		test_blob_mem();
		test_submit();
		test_fences();
		test_refused();
		test_reset();
		test_broken();
		test_recv_rights();
		test_map();
		test_map_filter();
		test_four();
		test_drain_race();
		test_slot_made();
	}
	vgpu_stop();
	others_close();
	slots = 0;
	inst = 0;
	if (gfx != -1)
		(void)close(gfx);
	gfx = -1;
}

int
main(void)
{
	struct vgpu_resp_display_info	*di;
	struct vgpu_ctrl_hdr		 h;
	uint32_t			 x, y, ok, half, t;
	uint8_t				 big[64];

	tally_plan(1019);
	printf("=== test_vgpu ===\n");
	if ((vm.ram = calloc(1, RAM_SIZE)) == NULL ||
	    (vm.fb = calloc(1, FB_SIZE)) == NULL)
		err(1, "calloc");
	vm.ram_size = RAM_SIZE;
	vm.fb_size = FB_SIZE;
	vm.vm_fd = -1;

	tally_check(vgpu_start(&vm, "nctx", -1, -1) == -1 &&
	    vgpu_start(&vm, "venus", -1, -1) == -1,
	    "-G nctx and venus with no -R: refused");
	tally_check(vgpu_start(&vm, "none", 3, -1) == -1 &&
	    vgpu_start(&vm, "x", -1, -1) == -1,
	    "-G none with -R, and a path not known: refused");
	tally_check(vgpu_start(&vm, "none", -1, -1) == 0,
	    "-G none: the device starts");

	tally_check(reg_read(R_DEVICE_ID) == VMMIO_ID_GPU &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_SCANOUTS) == 1 &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_CAPSETS) == 0 &&
	    reg_read(R_CONFIG + VGPU_CFG_EVENTS_READ) == 0,
	    "device 16; config: one scanout, no capset, no event");
	reg_write(R_DEV_FEAT_SEL, 0);
	t = reg_read(R_DEV_FEAT);
	reg_write(R_DEV_FEAT_SEL, 1);
	tally_check(t == 0 && reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "features offered: VERSION_1 alone");
	reg_write(R_SHM_SEL, 0);
	tally_check(reg_read(R_SHM_LEN_LO) == 0xffffffffU &&
	    reg_read(R_SHM_LEN_HI) == 0xffffffffU,
	    "no shared memory region: its length reads ~0, as the spec says");
	tally_check(!(negotiate(VGPU_F_VIRGL,
	    VF_VERSION_1) & VIRTIO_S_FEATURES_OK),
	    "a guest that accepts VIRGL: no FEATURES_OK");
	tally_check(negotiate(0, VF_VERSION_1) & VIRTIO_S_FEATURES_OK,
	    "VERSION_1 alone: FEATURES_OK");

	driver_up(VGPU_CONTROL_VQ);
	tally_check(hdr_only(VGPU_CMD_GET_DISPLAY_INFO) == VGPU_RESP_ERR_UNSPEC,
	    "a response too short for the display info: ERR_UNSPEC");
	memset(&h, 0, sizeof(h));
	h.type = VGPU_CMD_GET_DISPLAY_INFO;
	t = send_cmd(VGPU_CONTROL_VQ, &h, sizeof(h),
	    sizeof(struct vgpu_resp_display_info));
	di = (void *)gpa(RESP_BUF);
	tally_check(t == VGPU_RESP_OK_DISPLAY_INFO &&
	    di->pmodes[0].enabled == 1 &&
	    di->pmodes[0].r.width == 1920 && di->pmodes[0].r.height == 1080 &&
	    di->pmodes[1].enabled == 0,
	    "GET_DISPLAY_INFO: one scanout, enabled, 1920x1080");

	tally_check(create(1, VGPU_FORMAT_B8G8R8X8, IMG_W, IMG_H) ==
	    VGPU_RESP_OK_NODATA, "CREATE_2D 64x32 XRGB8888");
	tally_check(create(1, VGPU_FORMAT_B8G8R8X8, 8, 8) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
	    create(0, VGPU_FORMAT_B8G8R8X8, 8, 8) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "CREATE_2D of a live id or of id 0: refused");
	tally_check(create(2, 67, 8, 8) == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 0, 8) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 8193, 8) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 8192, 8192) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "CREATE_2D: another format, 0, 8193, past 64 MiB: refused");

	half = IMG_W * 4 * IMG_H / 2;
	tally_check(attach(1, IMG, half, IMG + 0x10000, half - 4) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "ATTACH_BACKING smaller than the image: refused");
	tally_check(attach(1, IMG, half, IMG + 0x10000, half) ==
	    VGPU_RESP_OK_NODATA, "ATTACH_BACKING, two entries");
	tally_check(attach(1, IMG, half, IMG + 0x10000, half) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "ATTACH_BACKING again on a resource with backing: refused");
	for (y = 0; y < IMG_H; y++)
		for (x = 0; x < IMG_W; x++) {
			uint64_t o = (uint64_t)(y * IMG_W + x) * 4;
			uint32_t p = pat(x, y);

			memcpy(gpa(o < half ? IMG + o : IMG + 0x10000 +
			    (o - half)), &p, 4);
		}

	tally_check(rect_cmd(VGPU_CMD_SET_SCANOUT, 1, 0, 0, IMG_W + 1, IMG_H) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "SET_SCANOUT, a rectangle past the image: refused");
	tally_check(rect_cmd(VGPU_CMD_SET_SCANOUT, 1, 0, 0, IMG_W, IMG_H) ==
	    VGPU_RESP_OK_NODATA, "SET_SCANOUT of the image");
	tally_check(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 3, 2, 10, 5) ==
	    VGPU_RESP_OK_NODATA, "RESOURCE_FLUSH of a 10x5 rectangle at 3,2");
	for (ok = 1, y = 0; y < IMG_H; y++)
		for (x = 0; x < IMG_W; x++) {
			uint32_t	p;
			int		in;

			in = x >= 3 && x < 13 && y >= 2 && y < 7;
			memcpy(&p, vm.fb + (uint64_t)(y * IMG_W + x) * 4, 4);
			if (in ? p != pat(x, y) : p != 0)
				ok = 0;
		}
	tally_check(ok,
	    "the window holds the flushed rectangle at y*stride+x*4, "
	    "across the entries, and nothing else");
	tally_check(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 60, 0, 8, 1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "RESOURCE_FLUSH past the image: refused");

	tally_check(create(2, VGPU_FORMAT_B8G8R8A8, 64,
	    32) == VGPU_RESP_OK_NODATA &&
	    attach(2, IMG + 0x30000, 4096, IMG + 0x32000, 4096) ==
	    VGPU_RESP_OK_NODATA, "a second resource");
	memset(vm.fb, 0, FB_SIZE);
	tally_check(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 2, 0, 0, 64, 32) ==
	    VGPU_RESP_OK_NODATA && vm.fb[0] == 0,
	    "a flush of a resource not on the scanout: OK, nothing copied");

	memset(&h, 0, sizeof(h));
	h.type = VGPU_CMD_SUBMIT_3D;
	tally_check(send_cmd(VGPU_CONTROL_VQ, &h, sizeof(h), 24) ==
	    VGPU_RESP_ERR_UNSPEC &&
	    hdr_only(VGPU_CMD_CTX_CREATE) == VGPU_RESP_ERR_UNSPEC,
	    "3D commands on the no-GPU path: ERR_UNSPEC");
	tally_check(hdr_only(VGPU_CMD_GET_CAPSET) == VGPU_RESP_ERR_UNSPEC &&
	    hdr_only(0x0999) == VGPU_RESP_ERR_UNSPEC,
	    "GET_CAPSET and an unknown command: ERR_UNSPEC");

	memset(big, 0, sizeof(big));
	((struct vgpu_ctrl_hdr *)big)->type = VGPU_CMD_RESOURCE_UNREF;
	tally_check(send_cmd(VGPU_CONTROL_VQ, big, 40, 24) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a command longer than its type: refused");

	memset(big, 0, sizeof(big));
	((struct vgpu_resource_unref *)big)->hdr.type =
	    VGPU_CMD_RESOURCE_UNREF;
	((struct vgpu_resource_unref *)big)->hdr.flags = VGPU_FLAG_FENCE;
	((struct vgpu_resource_unref *)big)->hdr.fence_id = 77;
	((struct vgpu_resource_unref *)big)->resource_id = 1;
	t = send_cmd(VGPU_CONTROL_VQ, big, 32, 24);
	memcpy(&h, gpa(RESP_BUF), sizeof(h));
	tally_check(t == VGPU_RESP_OK_NODATA && h.flags == VGPU_FLAG_FENCE &&
	    h.fence_id == 77, "UNREF with a fence: answered, the fence echoed");
	tally_check(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 0, 0, 1, 1) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "a flush of an unref'd resource: refused");

	for (ok = 1, x = 10; x < 10 + 63; x++)
		ok = ok && create(x, VGPU_FORMAT_B8G8R8X8, 1, 1) ==
		    VGPU_RESP_OK_NODATA;
	tally_check(ok && create(200, VGPU_FORMAT_B8G8R8X8, 1, 1) ==
	    VGPU_RESP_ERR_OUT_OF_MEMORY, "64 resources, the 65th refused");

	/* The cursor queue, on a fresh device: answered, nothing done. */
	driver_up(VGPU_CURSOR_VQ);
	memset(big, 0, sizeof(big));
	((struct vgpu_ctrl_hdr *)big)->type = VGPU_CMD_UPDATE_CURSOR;
	memcpy(gpa(CMD_BUF), big, 56);
	desc_set(0, CMD_BUF, 56, 0, 0);
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(0)) = 0;
	avail_idx = 1;
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX) = 1;
	reg_write(R_QUEUE_NOTIFY, VGPU_CURSOR_VQ);
	tally_check(*(uint16_t *)gpa(Q_USED + VRING_USED_IDX) == 1 &&
	    vmm_halt == 0,
	    "the cursor queue, no writable part as Linux sends it: taken, "
	    "the guest runs on");

	/* Sizes: one byte short of a command, and the entries' bounds. */
	driver_up(VGPU_CONTROL_VQ);
	memset(big, 0, sizeof(big));
	((struct vgpu_ctrl_hdr *)big)->type = VGPU_CMD_RESOURCE_CREATE_2D;
	tally_check(send_cmd(VGPU_CONTROL_VQ, big, 39, 24) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a command one byte short: refused");
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	tally_check(attach(4, IMG, 0, IMG + 0x2000, 8192) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vmm_halt == 0,
	    "a scatter entry of length 0: refused, the guest runs on");
	driver_up(VGPU_CONTROL_VQ);
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	tally_check(attach(4, IMG, 4096, UINT64_MAX - 63, 4096) == 0 &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "a scatter entry wrapping 64 bits: the guest halts");
	driver_up(VGPU_CONTROL_VQ);
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	tally_check(attach(4, IMG, 4096, VMM_FB_BASE, 4096) == 0 &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "a scatter entry on the window's address: the guest halts");
	driver_up(VGPU_CONTROL_VQ);
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	{
		struct vgpu_resource_attach_backing	a;

		memset(&a, 0, sizeof(a));
		a.hdr.type = VGPU_CMD_RESOURCE_ATTACH_BACKING;
		a.resource_id = 4;
		a.nr_entries = 16385;
		tally_check(send_cmd(VGPU_CONTROL_VQ, &a, sizeof(a), 24) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER && vmm_halt == 0,
		    "16385 entries: refused, the guest runs on");
	}
	(void)attach(4, IMG, 4096, IMG + 0x2000, 4096);
	(void)rect_cmd(VGPU_CMD_SET_SCANOUT, 4, 0, 0, 64, 32);
	tally_check(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 4, 0xfffffff8U, 0, 16,
	    1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 4, 0, 0, 65, 1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a flush with x + w wrapping 32 bits, or one pixel out: refused");
	tally_check(create(5, VGPU_FORMAT_B8G8R8X8, 4096, 4097) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a resource one row past 64 MiB: refused");

	/* An attach spread one descriptor a page, as a vmalloc'd table. */
	driver_up(VGPU_CONTROL_VQ);
	(void)create(6, VGPU_FORMAT_B8G8R8X8, 1024, 64);
	{
		struct vgpu_resource_attach_backing	a;
		struct vgpu_mem_entry			e;
		uint32_t				i, d;

		memset(&a, 0, sizeof(a));
		a.hdr.type = VGPU_CMD_RESOURCE_ATTACH_BACKING;
		a.resource_id = 6;
		a.nr_entries = 64;
		memcpy(gpa(CMD_BUF), &a, sizeof(a));
		desc_set(0, CMD_BUF, sizeof(a), DESC_F_NEXT, 1);
		/* 64 entries of 4 KiB, four to a descriptor: 16 more. */
		for (d = 0; d < 16; d++) {
			for (i = 0; i < 4; i++) {
				memset(&e, 0, sizeof(e));
				e.addr = 0x200000 +
				    (uint64_t)(d * 4 + i) * 4096;
				e.length = 4096;
				memcpy(gpa(CMD_BUF + 0x1000 + d * 0x100 +
				    i * 16), &e, sizeof(e));
			}
			desc_set((uint16_t)(1 + d),
			    CMD_BUF + 0x1000 + d * 0x100, 64, DESC_F_NEXT,
			    (uint16_t)(2 + d));
		}
		desc_set(17, RESP_BUF, 24, DESC_F_WRITE, 0);
		*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(0)) = 0;
		avail_idx = 1;
		*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX) = 1;
		reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
		memcpy(&h, gpa(RESP_BUF), sizeof(h));
		tally_check(vmm_halt == 0 && h.type == VGPU_RESP_OK_NODATA,
		    "an attach over 17 descriptors: taken whole");
	}
	(void)create(7, VGPU_FORMAT_B8G8R8X8, 64, 32);
	tally_check(attach(7, IMG, 4096, IMG + 0x2000,
	    4096) == VGPU_RESP_OK_NODATA,
	    "an attach of two pages for a two-page image");
	(void)create(8, VGPU_FORMAT_B8G8R8X8, 32, 32);
	tally_check(attach(8, IMG, 2048, IMG + 0x2000, 2048) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "two entries for a one-page image: refused");
	{
		struct vgpu_transfer_to_host_2d	tr;

		memset(&tr, 0, sizeof(tr));
		tr.hdr.type = VGPU_CMD_TRANSFER_TO_HOST_2D;
		tr.resource_id = 7;
		tr.r.width = 64;
		tr.r.height = 1;
		tr.offset = UINT64_MAX - 3;
		tally_check(send_cmd(VGPU_CONTROL_VQ, &tr, sizeof(tr), 24) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER,
		    "a transfer whose offset wraps 64 bits: refused");
	}

	/* A chain with no writable part: the guest lied. */
	driver_up(VGPU_CONTROL_VQ);
	memset(&h, 0, sizeof(h));
	h.type = VGPU_CMD_GET_DISPLAY_INFO;
	memcpy(gpa(CMD_BUF), &h, sizeof(h));
	desc_set(0, CMD_BUF, sizeof(h), 0, 0);
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(0)) = 0;
	avail_idx = 1;
	*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX) = 1;
	reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
	tally_check(vmm_halt == VMM_HALT_HOSTILE,
	    "a command with no room for its response: the guest halts");

	/* A scatter entry outside guest RAM: the guest lied. */
	driver_up(VGPU_CONTROL_VQ);
	(void)create(3, VGPU_FORMAT_B8G8R8X8, 64, 32);
	tally_check(attach(3, IMG, 4096, RAM_SIZE - 64, 4096) == 0 &&
	    vmm_halt == VMM_HALT_HOSTILE &&
	    (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET),
	    "a scatter entry past guest RAM: the guest halts, no answer");

	test_3d();
	test_slots();
	return (tally_done());
}
