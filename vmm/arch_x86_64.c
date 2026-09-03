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
 * the guest never owns a boot chain.  Devices: in-kernel irqchip, an
 * 8250 transmit path on COM1 for the console, all-ones PCI config
 * reads so probing finds an empty bus, the virtio-mmio console window
 * (virtio_console.c) when a wire is attached and the disk
 * (virtio_blk.c) when one is, and the sleep-control port a guest
 * powers itself off through.  The guest learns of COM1, the windows
 * and the port from the ACPI tables (acpi.c) that arch_load_kernel
 * writes under 1M.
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

/*
 * The ACPI tables, then the boot protocol and the guest physical
 * layout: vmm/bzimage.h.
 */
#include "vmm/acpi.h"
#include "vmm/bzimage.h"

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
static uint64_t
rd64(const uint8_t *p, uint64_t off) { uint64_t v; memcpy(&v, p + off, 8); return (v); }

int
arch_vm_init(struct vm *vm)
{
	if (ioctl(vm->vm_fd, KVM_SET_TSS_ADDR, 0xfffbd000) != 0) {
		warn("KVM_SET_TSS_ADDR");
		return (-1);
	}
	/*
	 * The irqchip brings the local APIC, the IOAPIC and the 8259s.
	 * No PIT: under a hardware-reduced FADT a kernel keeps time on
	 * the local APIC and never programs one, and an i8254 nobody
	 * drives is emulation in ring 0 for no one.
	 */
	if (ioctl(vm->vm_fd, KVM_CREATE_IRQCHIP, 0) != 0) {
		warn("KVM_CREATE_IRQCHIP");
		return (-1);
	}
	return (0);
}

/*
 * A whole file into memory, at least min bytes of it and at most max:
 * the caller reads fields at fixed offsets and a short file would be
 * heap past the end of the copy, and a file larger than the guest's
 * RAM could never be placed, so it is refused before it is read.
 * NULL, with the reason said, on any failure.
 */
static uint8_t *
slurp(const char *path, size_t min, size_t max, size_t *len)
{
	struct stat	 st;
	uint8_t		*buf;
	int		 fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd == -1) {
		warn("open %s", path);
		return (NULL);
	}
	if (fstat(fd, &st) != 0) {
		warn("fstat %s", path);
		(void)close(fd);
		return (NULL);
	}
	if (st.st_size < (off_t)min || (uint64_t)st.st_size > max) {
		warnx("%s: %lld bytes, wanted %zu to %zu", path,
		    (long long)st.st_size, min, max);
		(void)close(fd);
		return (NULL);
	}
	buf = malloc((size_t)st.st_size);
	if (buf == NULL) {
		warn("malloc %s", path);
		(void)close(fd);
		return (NULL);
	}
	if (read(fd, buf, (size_t)st.st_size) != st.st_size) {
		warn("read %s", path);
		(void)close(fd);
		free(buf);
		return (NULL);
	}
	(void)close(fd);
	*len = (size_t)st.st_size;
	return (buf);
}

/*
 * Where the kernel unpacks itself (Documentation/arch/x86/boot.rst,
 * init_size): from its run address, which is not its load address —
 * a relocatable kernel runs at the load address aligned up to
 * kernel_alignment, never below pref_address; one that is not runs
 * at pref_address.  What it needs ends init_size bytes past that.
 */
static uint64_t
unpack_end(const uint8_t *img)
{
	uint64_t	run, align;

	run = rd64(img, SH_PREF_ADDRESS);
	if (img[SH_RELOCATABLE] != 0) {
		align = rd32(img, SH_KERNEL_ALIGN);
		if (align == 0 || (align & (align - 1)) != 0)
			align = 1;
		if (((KERNEL_GPA + align - 1) & ~(align - 1)) > run)
			run = (KERNEL_GPA + align - 1) & ~(align - 1);
	}
	return (run + rd32(img, SH_INIT_SIZE));
}

/*
 * The initrd goes to the top of RAM: page-aligned, above everything
 * the kernel unpacks into and above the image as loaded, below where
 * the kernel says an initrd may end.  Returns its address, 0 when it
 * does not fit.
 */
static uint64_t
place_initrd(const struct vm *vm, const uint8_t *img, size_t plen,
    size_t rd_len)
{
	uint64_t	gpa, need;

	if (rd_len == 0 || rd_len >= vm->ram_size)
		return (0);
	gpa = (vm->ram_size - rd_len) & GPA_PAGE_MASK;
	need = unpack_end(img);
	if (need < KERNEL_GPA + plen)
		need = KERNEL_GPA + plen;
	if (gpa < need)
		return (0);
	if (gpa + rd_len - 1 > rd32(img, SH_INITRD_MAX))
		return (0);
	return (gpa);
}

int
arch_load_kernel(struct vm *vm, const char *path, const char *initrd,
    const char *cmdline, unsigned devs)
{
	uint8_t		*img, *rd, *bp;
	size_t		 img_len, rd_len, setup_len, plen;
	uint64_t	 rd_gpa;
	uint8_t		 sects;
	int		 n;

	/* The command line first: it depends on nothing in the image. */
	n = snprintf((char *)vm->ram + CMDLINE_GPA, CMDLINE_MAX, "%s", cmdline);
	if (n < 0 || n >= CMDLINE_MAX) {
		warnx("cmdline too long");
		return (-1);
	}

	/*
	 * Every header field below is read at a fixed offset inside
	 * SH_END; a file shorter than that has no header to read.
	 */
	img = slurp(path, SH_END, vm->ram_size, &img_len);
	if (img == NULL)
		return (-1);

	if (rd16(img, SH_BOOT_FLAG) != SH_BOOT_MAGIC ||
	    rd32(img, SH_HEADER) != SH_HEADER_MAGIC) {
		warnx("%s: not a bzImage (bad magic)", path);
		free(img);
		return (-1);
	}
	if (rd16(img, SH_VERSION) < SH_MIN_VERSION) {
		warnx("%s: boot protocol too old", path);
		free(img);
		return (-1);
	}

	sects = img[SH_SETUP_SECTS];
	if (sects == 0)
		sects = 4;
	setup_len = ((size_t)sects + 1) * 512;
	if (setup_len >= img_len) {
		warnx("%s: setup sectors run past the file", path);
		free(img);
		return (-1);
	}
	plen = img_len - setup_len;
	/*
	 * The header says how long the payload is; a file that ends
	 * before that is a truncated kernel, which boots to a triple
	 * fault or worse and is refused here instead.
	 */
	if (plen < (size_t)rd32(img, SH_SYSSIZE) * 16) {
		warnx("%s: payload shorter than its header says", path);
		free(img);
		return (-1);
	}
	if (KERNEL_GPA + plen > vm->ram_size) {
		warnx("%s: image does not fit", path);
		free(img);
		return (-1);
	}

	/* Protected-mode kernel to 1M. */
	memcpy(vm->ram + KERNEL_GPA, img + setup_len, plen);

	/* The initrd, when the kernel does not carry its own. */
	rd_gpa = 0;
	rd_len = 0;
	if (initrd != NULL) {
		rd = slurp(initrd, 1, vm->ram_size, &rd_len);
		if (rd == NULL) {
			free(img);
			return (-1);
		}
		rd_gpa = place_initrd(vm, img, plen, rd_len);
		if (rd_gpa == 0) {
			warnx("%s: initrd does not fit", initrd);
			free(rd);
			free(img);
			return (-1);
		}
		memcpy(vm->ram + rd_gpa, rd, rd_len);
		free(rd);
	}

	if (getenv("SWM_VMM_DEBUG") != NULL) {
		const uint8_t	*e = vm->ram + KERNEL_GPA;

		warnx("image: size=%zu setup_sects=%u setup_len=%zu "
		    "plen=%zu ver=0x%04x initrd=0x%llx+%zu",
		    img_len, sects, setup_len, plen, rd16(img, SH_VERSION),
		    (unsigned long long)rd_gpa, rd_len);
		warnx("hdr: xloadflags=0x%04x relocatable=%u "
		    "kernel_align=0x%x pref_address=0x%llx init_size=0x%x",
		    rd16(img, SH_XLOADFLAGS), img[SH_RELOCATABLE],
		    rd32(img, SH_KERNEL_ALIGN),
		    (unsigned long long)rd64(img, SH_PREF_ADDRESS),
		    rd32(img, SH_INIT_SIZE));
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
	wr32(bp, SH_RAMDISK, (uint32_t)rd_gpa);
	wr32(bp, SH_RAMDISK_SZ, (uint32_t)rd_len);

	/*
	 * The ACPI tables that name our devices, and where they are:
	 * the boot protocol carries the RSDP address, so no scan of the
	 * BIOS area is needed, and e820 says the block is ACPI data.
	 */
	if (acpi_build(vm->ram + ACPI_GPA, ACPI_SIZE, ACPI_GPA, devs) == 0) {
		warnx("acpi tables do not fit");
		free(img);
		return (-1);
	}
	wr64(bp, BP_ACPI_RSDP, ACPI_GPA);

	/*
	 * e820: low RAM below EBDA, the ACPI block in the hole under
	 * 1M, everything above 1M, then the pixel window declared
	 * reserved.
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
	wr64(bp, BP_E820_TABLE + 20, ACPI_GPA);
	wr64(bp, BP_E820_TABLE + 28, ACPI_SIZE);
	wr32(bp, BP_E820_TABLE + 36, E820_ACPI);
	wr64(bp, BP_E820_TABLE + 40, KERNEL_GPA);
	wr64(bp, BP_E820_TABLE + 48, vm->ram_size - KERNEL_GPA);
	wr32(bp, BP_E820_TABLE + 56, E820_USABLE);
	if (vm->fb != MAP_FAILED) {
		wr64(bp, BP_E820_TABLE + 60, VMM_FB_BASE);
		wr64(bp, BP_E820_TABLE + 68, vm->fb_size);
		wr32(bp, BP_E820_TABLE + 76, E820_RESERVED);
		wr8(bp, BP_E820_ENTRIES, 4);
	} else
		wr8(bp, BP_E820_ENTRIES, 3);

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
	/*
	 * The host's leaves carry the APIC id of whichever core
	 * answered; the guest's one vcpu is APIC id 0, as the MADT and
	 * the local APIC say, and a kernel that finds three answers
	 * calls it a firmware bug.
	 */
	{
		struct kvm_cpuid_entry2	*e;
		uint32_t		 i;

		for (i = 0; i < c->nent; i++) {
			e = &c->entries[i];
			if (e->function == 1)
				e->ebx &= 0x00ffffffU;
			else if (e->function == 0xb || e->function == 0x1f)
				e->edx = 0;
		}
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
	case ACPI_SLEEP_CTL_PORT:
		/*
		 * The sleep control register the FADT named: SLP_EN with
		 * the _S5_ type is the guest powering itself off, the one
		 * thing it may do to the VMM through its tables.
		 */
		if ((data[0] & ACPI_SLP_EN) != 0)
			vm_halt(vm, VMM_HALT_GUEST);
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
