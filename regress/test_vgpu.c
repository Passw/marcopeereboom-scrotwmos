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
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/ioctl.h>

#include <linux/kvm.h>

#include <err.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_SIZE	(4ULL << 20)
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

static int	tests_run, tests_passed;

#define CHECK(cond, name) do {						\
	tests_run++;							\
	if (cond) {							\
		tests_passed++;						\
		printf("  ok: %s\n", (name));				\
	} else {							\
		printf("  FAIL: %s\n", (name));				\
	}								\
} while (0)

static struct vm	vm;
static uint16_t		avail_idx;

int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
}

int
vm_stopping(void)
{
	return (0);
}

int
ioctl(int fd, unsigned long req, ...)
{
	(void)fd;
	(void)req;
	return (0);
}

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[4];
	uint32_t	v;

	if (vgpu_mmio(&vm, VGPU_MMIO_BASE + off, 4, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	memcpy(&v, data, 4);
	return (v);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[4];

	memcpy(data, &v, 4);
	if (vgpu_mmio(&vm, VGPU_MMIO_BASE + off, 4, data, 1) != 1)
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
	return (send_cmd(VGPU_CONTROL_VQ, buf, sizeof(*a) + 2 * sizeof(*e), 24));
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

int
main(void)
{
	struct vgpu_resp_display_info	*di;
	struct vgpu_ctrl_hdr		 h;
	uint32_t			 x, y, ok, half, t;
	uint8_t				 big[64];

	printf("=== test_vgpu ===\n");
	if ((vm.ram = calloc(1, RAM_SIZE)) == NULL ||
	    (vm.fb = calloc(1, FB_SIZE)) == NULL)
		err(1, "calloc");
	vm.ram_size = RAM_SIZE;
	vm.fb_size = FB_SIZE;
	vm.vm_fd = -1;

	CHECK(vgpu_start(&vm, "nctx") == -1 && vgpu_start(&vm, "venus") == -1,
	    "-G nctx and venus: refused by this build");
	CHECK(vgpu_start(&vm, "none") == 0, "-G none: the device starts");

	CHECK(reg_read(R_DEVICE_ID) == VMMIO_ID_GPU &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_SCANOUTS) == 1 &&
	    reg_read(R_CONFIG + VGPU_CFG_NUM_CAPSETS) == 0 &&
	    reg_read(R_CONFIG + VGPU_CFG_EVENTS_READ) == 0,
	    "device 16; config: one scanout, no capset, no event");
	reg_write(R_DEV_FEAT_SEL, 0);
	t = reg_read(R_DEV_FEAT);
	reg_write(R_DEV_FEAT_SEL, 1);
	CHECK(t == 0 && reg_read(R_DEV_FEAT) == VF_VERSION_1,
	    "features offered: VERSION_1 alone");
	reg_write(R_SHM_SEL, 0);
	CHECK(reg_read(R_SHM_LEN_LO) == 0xffffffffU &&
	    reg_read(R_SHM_LEN_HI) == 0xffffffffU,
	    "no shared memory region: its length reads ~0, as the spec says");
	CHECK(!(negotiate(VGPU_F_VIRGL, VF_VERSION_1) & VIRTIO_S_FEATURES_OK),
	    "a guest that accepts VIRGL: no FEATURES_OK");
	CHECK(negotiate(0, VF_VERSION_1) & VIRTIO_S_FEATURES_OK,
	    "VERSION_1 alone: FEATURES_OK");

	driver_up(VGPU_CONTROL_VQ);
	CHECK(hdr_only(VGPU_CMD_GET_DISPLAY_INFO) == VGPU_RESP_ERR_UNSPEC,
	    "a response too short for the display info: ERR_UNSPEC");
	memset(&h, 0, sizeof(h));
	h.type = VGPU_CMD_GET_DISPLAY_INFO;
	t = send_cmd(VGPU_CONTROL_VQ, &h, sizeof(h),
	    sizeof(struct vgpu_resp_display_info));
	di = (void *)gpa(RESP_BUF);
	CHECK(t == VGPU_RESP_OK_DISPLAY_INFO && di->pmodes[0].enabled == 1 &&
	    di->pmodes[0].r.width == 1920 && di->pmodes[0].r.height == 1080 &&
	    di->pmodes[1].enabled == 0,
	    "GET_DISPLAY_INFO: one scanout, enabled, 1920x1080");

	CHECK(create(1, VGPU_FORMAT_B8G8R8X8, IMG_W, IMG_H) ==
	    VGPU_RESP_OK_NODATA, "CREATE_2D 64x32 XRGB8888");
	CHECK(create(1, VGPU_FORMAT_B8G8R8X8, 8, 8) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID &&
	    create(0, VGPU_FORMAT_B8G8R8X8, 8, 8) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "CREATE_2D of a live id or of id 0: refused");
	CHECK(create(2, 67, 8, 8) == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 0, 8) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 8193, 8) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    create(2, VGPU_FORMAT_B8G8R8X8, 8192, 8192) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "CREATE_2D: another format, 0, 8193, past 64 MiB: refused");

	half = IMG_W * 4 * IMG_H / 2;
	CHECK(attach(1, IMG, half, IMG + 0x10000, half - 4) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "ATTACH_BACKING smaller than the image: refused");
	CHECK(attach(1, IMG, half, IMG + 0x10000, half) ==
	    VGPU_RESP_OK_NODATA, "ATTACH_BACKING, two entries");
	CHECK(attach(1, IMG, half, IMG + 0x10000, half) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "ATTACH_BACKING again on a resource with backing: refused");
	for (y = 0; y < IMG_H; y++)
		for (x = 0; x < IMG_W; x++) {
			uint64_t o = (uint64_t)(y * IMG_W + x) * 4;
			uint32_t p = pat(x, y);

			memcpy(gpa(o < half ? IMG + o : IMG + 0x10000 +
			    (o - half)), &p, 4);
		}

	CHECK(rect_cmd(VGPU_CMD_SET_SCANOUT, 1, 0, 0, IMG_W + 1, IMG_H) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "SET_SCANOUT, a rectangle past the image: refused");
	CHECK(rect_cmd(VGPU_CMD_SET_SCANOUT, 1, 0, 0, IMG_W, IMG_H) ==
	    VGPU_RESP_OK_NODATA, "SET_SCANOUT of the image");
	CHECK(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 3, 2, 10, 5) ==
	    VGPU_RESP_OK_NODATA, "RESOURCE_FLUSH of a 10x5 rectangle at 3,2");
	for (ok = 1, y = 0; y < IMG_H; y++)
		for (x = 0; x < IMG_W; x++) {
			uint32_t	p;
			int		in = x >= 3 && x < 13 && y >= 2 && y < 7;

			memcpy(&p, vm.fb + (uint64_t)(y * IMG_W + x) * 4, 4);
			if (in ? p != pat(x, y) : p != 0)
				ok = 0;
		}
	CHECK(ok, "the window holds the flushed rectangle at y*stride+x*4, "
	    "across the entries, and nothing else");
	CHECK(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 60, 0, 8, 1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "RESOURCE_FLUSH past the image: refused");

	CHECK(create(2, VGPU_FORMAT_B8G8R8A8, 64, 32) == VGPU_RESP_OK_NODATA &&
	    attach(2, IMG + 0x30000, 4096, IMG + 0x32000, 4096) ==
	    VGPU_RESP_OK_NODATA, "a second resource");
	memset(vm.fb, 0, FB_SIZE);
	CHECK(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 2, 0, 0, 64, 32) ==
	    VGPU_RESP_OK_NODATA && vm.fb[0] == 0,
	    "a flush of a resource not on the scanout: OK, nothing copied");

	memset(&h, 0, sizeof(h));
	h.type = VGPU_CMD_SUBMIT_3D;
	CHECK(send_cmd(VGPU_CONTROL_VQ, &h, sizeof(h), 24) ==
	    VGPU_RESP_ERR_UNSPEC &&
	    hdr_only(VGPU_CMD_CTX_CREATE) == VGPU_RESP_ERR_UNSPEC,
	    "3D commands on the no-GPU path: ERR_UNSPEC");
	CHECK(hdr_only(VGPU_CMD_GET_CAPSET) == VGPU_RESP_ERR_UNSPEC &&
	    hdr_only(0x0999) == VGPU_RESP_ERR_UNSPEC,
	    "GET_CAPSET and an unknown command: ERR_UNSPEC");

	memset(big, 0, sizeof(big));
	((struct vgpu_ctrl_hdr *)big)->type = VGPU_CMD_RESOURCE_UNREF;
	CHECK(send_cmd(VGPU_CONTROL_VQ, big, 40, 24) ==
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
	CHECK(t == VGPU_RESP_OK_NODATA && h.flags == VGPU_FLAG_FENCE &&
	    h.fence_id == 77, "UNREF with a fence: answered, the fence echoed");
	CHECK(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 1, 0, 0, 1, 1) ==
	    VGPU_RESP_ERR_INVALID_RESOURCE_ID,
	    "a flush of an unref'd resource: refused");

	for (ok = 1, x = 10; x < 10 + 63; x++)
		ok = ok && create(x, VGPU_FORMAT_B8G8R8X8, 1, 1) ==
		    VGPU_RESP_OK_NODATA;
	CHECK(ok && create(200, VGPU_FORMAT_B8G8R8X8, 1, 1) ==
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
	CHECK(*(uint16_t *)gpa(Q_USED + VRING_USED_IDX) == 1 && vmm_halt == 0,
	    "the cursor queue, no writable part as Linux sends it: taken, "
	    "the guest runs on");

	/* Sizes: one byte short of a command, and the entries' bounds. */
	driver_up(VGPU_CONTROL_VQ);
	memset(big, 0, sizeof(big));
	((struct vgpu_ctrl_hdr *)big)->type = VGPU_CMD_RESOURCE_CREATE_2D;
	CHECK(send_cmd(VGPU_CONTROL_VQ, big, 39, 24) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER, "a command one byte short: refused");
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	CHECK(attach(4, IMG, 0, IMG + 0x2000, 8192) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER && vmm_halt == 0,
	    "a scatter entry of length 0: refused, the guest runs on");
	driver_up(VGPU_CONTROL_VQ);
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	CHECK(attach(4, IMG, 4096, UINT64_MAX - 63, 4096) == 0 &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "a scatter entry wrapping 64 bits: the guest halts");
	driver_up(VGPU_CONTROL_VQ);
	(void)create(4, VGPU_FORMAT_B8G8R8X8, 64, 32);
	CHECK(attach(4, IMG, 4096, VMM_FB_BASE, 4096) == 0 &&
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
		CHECK(send_cmd(VGPU_CONTROL_VQ, &a, sizeof(a), 24) ==
		    VGPU_RESP_ERR_INVALID_PARAMETER && vmm_halt == 0,
		    "16385 entries: refused, the guest runs on");
	}
	(void)attach(4, IMG, 4096, IMG + 0x2000, 4096);
	(void)rect_cmd(VGPU_CMD_SET_SCANOUT, 4, 0, 0, 64, 32);
	CHECK(rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 4, 0xfffffff8U, 0, 16, 1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER &&
	    rect_cmd(VGPU_CMD_RESOURCE_FLUSH, 4, 0, 0, 65, 1) ==
	    VGPU_RESP_ERR_INVALID_PARAMETER,
	    "a flush with x + w wrapping 32 bits, or one pixel out: refused");
	CHECK(create(5, VGPU_FORMAT_B8G8R8X8, 4096, 4097) ==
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
				e.addr = 0x200000 + (uint64_t)(d * 4 + i) * 4096;
				e.length = 4096;
				memcpy(gpa(CMD_BUF + 0x1000 + d * 0x100 + i * 16), &e,
				    sizeof(e));
			}
			desc_set((uint16_t)(1 + d), CMD_BUF + 0x1000 + d * 0x100, 64,
			    DESC_F_NEXT, (uint16_t)(2 + d));
		}
		desc_set(17, RESP_BUF, 24, DESC_F_WRITE, 0);
		*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_RING(0)) = 0;
		avail_idx = 1;
		*(uint16_t *)gpa(Q_AVAIL + VRING_AVAIL_IDX) = 1;
		reg_write(R_QUEUE_NOTIFY, VGPU_CONTROL_VQ);
		memcpy(&h, gpa(RESP_BUF), sizeof(h));
		CHECK(vmm_halt == 0 && h.type == VGPU_RESP_OK_NODATA,
		    "an attach over 17 descriptors: taken whole");
	}
	(void)create(7, VGPU_FORMAT_B8G8R8X8, 64, 32);
	CHECK(attach(7, IMG, 4096, IMG + 0x2000, 4096) == VGPU_RESP_OK_NODATA,
	    "an attach of two pages for a two-page image");
	(void)create(8, VGPU_FORMAT_B8G8R8X8, 32, 32);
	CHECK(attach(8, IMG, 2048, IMG + 0x2000, 2048) ==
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
		CHECK(send_cmd(VGPU_CONTROL_VQ, &tr, sizeof(tr), 24) ==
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
	CHECK(vmm_halt == VMM_HALT_HOSTILE,
	    "a command with no room for its response: the guest halts");

	/* A scatter entry outside guest RAM: the guest lied. */
	driver_up(VGPU_CONTROL_VQ);
	(void)create(3, VGPU_FORMAT_B8G8R8X8, 64, 32);
	CHECK(attach(3, IMG, 4096, RAM_SIZE - 64, 4096) == 0 &&
	    vmm_halt == VMM_HALT_HOSTILE &&
	    (reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET),
	    "a scatter entry past guest RAM: the guest halts, no answer");

	vgpu_stop();
	printf("\n--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed != tests_run);
}
