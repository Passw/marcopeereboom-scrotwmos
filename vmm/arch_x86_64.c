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
 * arch_x86_64 — bzImage direct load via the 32-bit boot protocol.
 *
 * The kernel is entered at its protected-mode entry (0x100000) with
 * flat segments, paging off, and %esi pointing at boot_params — the
 * kvmtool/firecracker path.  No real-mode setup code ever runs, so
 * the guest never owns a boot chain.  Devices: in-kernel irqchip and
 * PIT, an 8250 transmit path on COM1 for the console, all-ones PCI
 * config reads so probing finds an empty bus, and the virtio-mmio
 * console window (virtio_console.c) when a wire is attached.
 */

#include "vmm/vmm.h"

#include <sys/mman.h>

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Guest physical layout. */
#define BOOT_PARAMS_GPA	0x10000ULL
#define CMDLINE_GPA	0x20000ULL
#define KERNEL_GPA	0x100000ULL

/* boot_params (zero page) offsets — Documentation/x86/boot. */
#define BP_E820_ENTRIES	0x1e8
#define BP_HDR		0x1f1
#define BP_E820_TABLE	0x2d0

/* e820 entry types, from the boot protocol. */
#define E820_USABLE	1
#define E820_RESERVED	2
#define BP_SIZE		4096

/* setup_header offsets within the bzImage file. */
#define SH_SETUP_SECTS	0x1f1
#define SH_BOOT_FLAG	0x1fe	/* 0xaa55 */
#define SH_HEADER	0x202	/* "HdrS" */
#define SH_VERSION	0x206
#define SH_TYPE_LOADER	0x210
#define SH_LOADFLAGS	0x211
#define SH_RAMDISK	0x218
#define SH_RAMDISK_SZ	0x21c
#define SH_HEAP_END	0x224
#define SH_CMDLINE_PTR	0x228
#define SH_END		0x290	/* copy header up to here */

static void
wr8(uint8_t *p, uint64_t off, uint8_t v) { p[off] = v; }
static void
wr16(uint8_t *p, uint64_t off, uint16_t v) { memcpy(p + off, &v, 2); }
static void
wr32(uint8_t *p, uint64_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static void
wr64(uint8_t *p, uint64_t off, uint64_t v) { memcpy(p + off, &v, 8); }
static uint16_t
rd16(const uint8_t *p, uint64_t off) { uint16_t v; memcpy(&v, p + off, 2); return (v); }
static uint32_t
rd32(const uint8_t *p, uint64_t off) { uint32_t v; memcpy(&v, p + off, 4); return (v); }

int
arch_vm_init(struct vm *vm)
{
	struct kvm_pit_config	pit;

	if (ioctl(vm->vm_fd, KVM_SET_TSS_ADDR, 0xfffbd000) != 0) {
		warn("KVM_SET_TSS_ADDR");
		return (-1);
	}
	if (ioctl(vm->vm_fd, KVM_CREATE_IRQCHIP, 0) != 0) {
		warn("KVM_CREATE_IRQCHIP");
		return (-1);
	}
	memset(&pit, 0, sizeof(pit));
	if (ioctl(vm->vm_fd, KVM_CREATE_PIT2, &pit) != 0) {
		warn("KVM_CREATE_PIT2");
		return (-1);
	}
	return (0);
}

int
arch_load_kernel(struct vm *vm, const char *path, const char *cmdline)
{
	struct stat	 st;
	uint8_t		*img, *bp;
	size_t		 setup_len, plen;
	uint8_t		 sects;
	int		 fd, n;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd == -1 || fstat(fd, &st) != 0) {
		warn("open %s", path);
		return (-1);
	}
	img = malloc((size_t)st.st_size);
	if (img == NULL) {
		warn("malloc kernel image");
		return (-1);
	}
	if (read(fd, img, (size_t)st.st_size) != st.st_size) {
		warn("read %s", path);
		return (-1);
	}
	(void)close(fd);

	if (rd16(img, SH_BOOT_FLAG) != 0xaa55 ||
	    rd32(img, SH_HEADER) != 0x53726448) {
		warnx("%s: not a bzImage (bad magic)", path);
		return (-1);
	}
	if (rd16(img, SH_VERSION) < 0x020c) {
		warnx("%s: boot protocol too old", path);
		return (-1);
	}

	sects = img[SH_SETUP_SECTS];
	if (sects == 0)
		sects = 4;
	setup_len = ((size_t)sects + 1) * 512;
	plen = (size_t)st.st_size - setup_len;
	if (setup_len >= (size_t)st.st_size ||
	    KERNEL_GPA + plen > vm->ram_size) {
		warnx("%s: image does not fit", path);
		return (-1);
	}

	/* Protected-mode kernel to 1M. */
	memcpy(vm->ram + KERNEL_GPA, img + setup_len, plen);

	if (getenv("SWM_VMM_DEBUG") != NULL) {
		const uint8_t	*e = vm->ram + KERNEL_GPA;

		warnx("image: size=%lld setup_sects=%u setup_len=%zu "
		    "plen=%zu ver=0x%04x",
		    (long long)st.st_size, sects, setup_len, plen,
		    rd16(img, SH_VERSION));
		warnx("hdr: xloadflags=0x%04x relocatable=%u "
		    "kernel_align=0x%x pref_address=0x%llx init_size=0x%x",
		    rd16(img, 0x236), img[0x234], rd32(img, 0x230),
		    (unsigned long long)((uint64_t)rd32(img, 0x25c) << 32 |
		    rd32(img, 0x258)), rd32(img, 0x260));
		warnx("entry bytes: %02x %02x %02x %02x %02x %02x %02x %02x",
		    e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]);
	}

	/* boot_params: zero page + the image's own setup header. */
	bp = vm->ram + BOOT_PARAMS_GPA;
	memset(bp, 0, BP_SIZE);
	memcpy(bp + BP_HDR, img + BP_HDR, SH_END - BP_HDR);
	wr8(bp, SH_TYPE_LOADER, 0xff);
	wr8(bp, SH_LOADFLAGS, (uint8_t)(bp[SH_LOADFLAGS] | 0x80));
	wr16(bp, SH_HEAP_END, 0xde00);
	wr32(bp, SH_CMDLINE_PTR, (uint32_t)CMDLINE_GPA);
	wr32(bp, SH_RAMDISK, 0);
	wr32(bp, SH_RAMDISK_SZ, 0);

	/* Command line. */
	n = snprintf((char *)vm->ram + CMDLINE_GPA, 512, "%s", cmdline);
	if (n < 0 || n >= 512) {
		warnx("cmdline too long");
		return (-1);
	}

	/*
	 * e820: low RAM below EBDA, then everything above 1M, then the
	 * pixel window declared reserved.
	 *
	 * The window would be a hole in the map otherwise, and a hole
	 * is an absence of a statement rather than a statement.  Saying
	 * reserved says it: this is memory, it is not yours, do not
	 * allocate it and do not assume nothing is there.  It also
	 * gives the guest a name for the region it was handed on the
	 * command line, so the two agree.
	 */
	wr64(bp, BP_E820_TABLE + 0, 0);
	wr64(bp, BP_E820_TABLE + 8, 0x9fc00);
	wr32(bp, BP_E820_TABLE + 16, E820_USABLE);
	wr64(bp, BP_E820_TABLE + 20, KERNEL_GPA);
	wr64(bp, BP_E820_TABLE + 28, vm->ram_size - KERNEL_GPA);
	wr32(bp, BP_E820_TABLE + 36, E820_USABLE);
	if (vm->fb != MAP_FAILED) {
		wr64(bp, BP_E820_TABLE + 40, VMM_FB_BASE);
		wr64(bp, BP_E820_TABLE + 48, vm->fb_size);
		wr32(bp, BP_E820_TABLE + 56, E820_RESERVED);
		wr8(bp, BP_E820_ENTRIES, 3);
	} else
		wr8(bp, BP_E820_ENTRIES, 2);

	free(img);
	return (0);
}

static void
flat_seg(struct kvm_segment *s, uint8_t type)
{
	memset(s, 0, sizeof(*s));
	s->base = 0;
	/*
	 * kvm_segment.limit is the EFFECTIVE byte limit, not the
	 * 20-bit descriptor field: KVM scales for the G bit itself.
	 * 0xfffff here yields a 1MB segment, and the kernel entry at
	 * exactly 1MB then faults on its first instruction fetch.
	 */
	s->limit = 0xffffffff;
	s->selector = (type & 0x8) ? 0x10 : 0x18;
	s->type = type;
	s->present = 1;
	s->dpl = 0;
	s->db = 1;
	s->s = 1;
	s->g = 1;
}

static int
setup_cpuid(struct vm *vm)
{
	struct kvm_cpuid2	*c;
	size_t			 sz;
	int			 rv;

	sz = sizeof(*c) + 128 * sizeof(struct kvm_cpuid_entry2);
	c = calloc(1, sz);
	if (c == NULL) {
		warn("calloc cpuid");
		return (-1);
	}
	c->nent = 128;
	if (ioctl(vm->kvm_fd, KVM_GET_SUPPORTED_CPUID, c) != 0) {
		warn("KVM_GET_SUPPORTED_CPUID");
		free(c);
		return (-1);
	}
	rv = ioctl(vm->vcpu_fd, KVM_SET_CPUID2, c);
	free(c);
	if (rv != 0) {
		warn("KVM_SET_CPUID2");
		return (-1);
	}
	return (0);
}

int
arch_vcpu_init(struct vm *vm)
{
	struct kvm_sregs	sregs;
	struct kvm_regs		regs;

	if (setup_cpuid(vm) != 0)
		return (-1);

	if (ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sregs) != 0) {
		warn("KVM_GET_SREGS");
		return (-1);
	}
	flat_seg(&sregs.cs, 0xb);	/* exec/read, accessed */
	flat_seg(&sregs.ds, 0x3);	/* read/write, accessed */
	sregs.es = sregs.fs = sregs.gs = sregs.ss = sregs.ds;
	sregs.cr0 |= 0x1;		/* PE, paging off */
	sregs.cr4 = 0;
	if (ioctl(vm->vcpu_fd, KVM_SET_SREGS, &sregs) != 0) {
		warn("KVM_SET_SREGS");
		return (-1);
	}

	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rip = KERNEL_GPA;		/* startup_32 */
	regs.rsi = BOOT_PARAMS_GPA;
	regs.rsp = 0x8000;
	if (ioctl(vm->vcpu_fd, KVM_SET_REGS, &regs) != 0) {
		warn("KVM_SET_REGS");
		return (-1);
	}
	return (0);
}

/*
 * Port IO.  COM1 transmit feeds the console log; LSR always reports
 * the transmitter empty so the polled 8250 path never stalls.  PCI
 * config reads return all-ones: an empty bus, probed and forgotten.
 */
/* COM1 interrupt-enable shadow; the transmitter is always ready. */
static uint8_t	com1_ier;

/*
 * Pulse IRQ4.  printk writes the console with polled IO, but the tty
 * layer — everything a guest program writes — waits for the transmit
 * interrupt.  Without it, init's output hangs forever.
 */
static void
com1_tx_irq(struct vm *vm)
{
	struct kvm_irq_level	irq;

	memset(&irq, 0, sizeof(irq));
	irq.irq = 4;
	irq.level = 1;
	(void)ioctl(vm->vm_fd, KVM_IRQ_LINE, &irq);
	irq.level = 0;
	(void)ioctl(vm->vm_fd, KVM_IRQ_LINE, &irq);
}

static void
io_out(struct vm *vm, uint16_t port, const uint8_t *data, uint32_t size)
{
	(void)size;
	switch (port) {
	case 0x3f8:
		(void)fputc(data[0], stdout);
		(void)fflush(stdout);
		if (com1_ier & 0x02)
			com1_tx_irq(vm);
		break;
	case 0x3f9:
		com1_ier = data[0];
		if (com1_ier & 0x02)
			com1_tx_irq(vm);
		break;
	default:
		break;
	}
}

static void
io_in(struct vm *vm, uint16_t port, uint8_t *data, uint32_t size)
{
	uint32_t	i;

	(void)vm;
	for (i = 0; i < size; i++)
		data[i] = 0xff;
	switch (port) {
	case 0x3fd:			/* LSR: THR+TSR empty */
		data[0] = 0x60;
		break;
	case 0x3fa:			/* IIR */
		data[0] = (com1_ier & 0x02) ? 0x02 : 0x01;
		break;
	case 0x3f9:
		data[0] = com1_ier;
		break;
	case 0x3fb:
	case 0x3fc:
		data[0] = 0x00;
		break;
	case 0x3fe:			/* MSR */
		data[0] = 0xb0;
		break;
	default:
		break;
	}
}

int
arch_handle_exit(struct vm *vm)
{
	struct kvm_run	*run = vm->run;
	uint8_t		*p;
	uint32_t	 i;

	switch (run->exit_reason) {
	case KVM_EXIT_IO:
		p = (uint8_t *)run + run->io.data_offset;
		for (i = 0; i < run->io.count; i++) {
			if (run->io.direction == KVM_EXIT_IO_OUT)
				io_out(vm, run->io.port, p, run->io.size);
			else
				io_in(vm, run->io.port, p, run->io.size);
			p += run->io.size;
		}
		return (0);
	case KVM_EXIT_MMIO:
		if (vcon_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (vblk_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		/* Reads see all-ones, writes vanish. */
		if (!run->mmio.is_write)
			memset(run->mmio.data, 0xff, run->mmio.len);
		return (0);
	default:
		return (-1);
	}
}
