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
 * 8250 transmit path on COM1 for the console, all-ones reads from
 * port 0xCF8 so the guest never reaches PCI config space by ports, the
 * PCI bus (pci.c) behind the ECAM the ACPI tables declare, the
 * virtio-mmio console window (virtio_console.c) when a wire is
 * attached and the disk (virtio_blk.c) when one is, and the
 * sleep-control port a guest powers itself off through.  The guest
 * learns of COM1, the windows and the port from the ACPI tables
 * (acpi.c) that arch_load_kernel writes under 1M.
 */

#include "vmm/vmm.h"
#include "vmm/pci.h"

#include <sys/mman.h>

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * The ACPI tables, the boot protocol and the guest physical layout
 * (vmm/bzimage.h), and the digest of what gets loaded.
 */
#include "vmm/acpi.h"
#include "vmm/bzimage.h"
#include "lib/libdigest/sha256.h"

static void
wr8(uint8_t *p, uint64_t off, uint8_t v) { p[off] = v; }
static void
wr16(uint8_t *p, uint64_t off, uint16_t v) { memcpy(p + off, &v, 2); }
static void
wr32(uint8_t *p, uint64_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static void
wr64(uint8_t *p, uint64_t off, uint64_t v) { memcpy(p + off, &v, 8); }
static uint16_t
rd16(const uint8_t *p, uint64_t off)
{
	uint16_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static uint32_t
rd32(const uint8_t *p, uint64_t off)
{
	uint32_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

static uint64_t
rd64(const uint8_t *p, uint64_t off)
{
	uint64_t	v;

	memcpy(&v, p + off, sizeof(v));
	return (v);
}

/*
 * A 3D GPU path maps host blobs into the guest (virtio_gpu.c), and two
 * of KVM's default behaviours go against it, so they are turned off
 * before any vcpu (doc/design-vmm-gfx.md, "KVM's quirks").
 * IGNORE_GUEST_PAT: EPT maps guest memory write-back whatever the guest's
 * PAT asks, and a blob the guest maps write-combined for a GPU that does
 * not snoop the CPU's caches would leave data there; KVM offers to turn
 * it off only on a CPU with self-snoop and a kernel that knows it, and
 * when it does not offer it, it stays, said as found: the VMM does not
 * tell the two causes apart.
 * SLOT_ZAP_ALL: deleting one memslot, an UNMAP_BLOB's, would drop every
 * mapping of the VM, guest RAM's too.  The mask KVM took is said: the
 * record of what this VM runs with.  A kernel that offers neither has
 * nothing to turn off.
 */
/* Older headers: arch/x86/include/uapi/asm/kvm.h, 6.12 and 6.14. */
#ifndef KVM_X86_QUIRK_SLOT_ZAP_ALL
#define KVM_X86_QUIRK_SLOT_ZAP_ALL	(1 << 7)
#endif
#ifndef KVM_X86_QUIRK_IGNORE_GUEST_PAT
#define KVM_X86_QUIRK_IGNORE_GUEST_PAT	(1 << 9)
#endif

static int
quirks_off(struct vm *vm)
{
	struct kvm_enable_cap	cap;
	int			can;
	uint64_t		off;

	can = ioctl(vm->vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_DISABLE_QUIRKS2);
	if (can < 0)
		can = 0;
	off = (uint64_t)can & (KVM_X86_QUIRK_IGNORE_GUEST_PAT |
	    KVM_X86_QUIRK_SLOT_ZAP_ALL);
	if (!(off & KVM_X86_QUIRK_IGNORE_GUEST_PAT))
		warnx("vm: KVM offers no IGNORE_GUEST_PAT off (no self-snoop, "
		    "or a kernel without the quirk); guest memory stays "
		    "write-back whatever the guest's PAT says");
	if (off != 0) {
		memset(&cap, 0, sizeof(cap));
		cap.cap = KVM_CAP_DISABLE_QUIRKS2;
		cap.args[0] = off;
		if (ioctl(vm->vm_fd, KVM_ENABLE_CAP, &cap) != 0) {
			warn("KVM_CAP_DISABLE_QUIRKS2");
			return (-1);
		}
	}
	warnx("vm: KVM quirks off 0x%llx", (unsigned long long)off);
	return (0);
}

/* Room for the host's leaves and the six topology subleaves added. */
#define CPUID_ROOM	134

/*
 * KVM's supported cpuid, with room for cpuid_vcpu's subleaves; NULL
 * with the reason said.
 */
static struct kvm_cpuid2 *
supported_cpuid(struct vm *vm)
{
	struct kvm_cpuid2	*c;

	c = calloc(1, sizeof(*c) + CPUID_ROOM *
	    sizeof(struct kvm_cpuid_entry2));
	if (c == NULL) {
		warn("calloc cpuid");
		return (NULL);
	}
	c->nent = CPUID_ROOM - 6;
	if (ioctl(vm->kvm_fd, KVM_GET_SUPPORTED_CPUID, c) != 0) {
		warn("KVM_GET_SUPPORTED_CPUID");
		free(c);
		return (NULL);
	}
	return (c);
}

/*
 * The 64-bit PCI window's end, cut at the address width KVM's leaf
 * 0x80000008 gives the guest (pci_mem64_end); not /proc/cpuinfo's,
 * which memory encryption may have cut on the host.  A width that cuts
 * the window short is said once, and one that leaves nothing above
 * PCI_MEM64_BASE, which gives the VM no 64-bit window, likewise.
 */
static int
mem64_window(struct vm *vm)
{
	struct kvm_cpuid2	*c;
	uint32_t		 eax = 0, i;

	if ((c = supported_cpuid(vm)) == NULL)
		return (-1);
	for (i = 0; i < c->nent; i++)
		if (c->entries[i].function == 0x80000008)
			eax = c->entries[i].eax;
	free(c);
	vm->mem64_end = pci_mem64_end(eax);
	if (vm->mem64_end == 0)
		warnx("vm: the guest's address width (cpuid 0x80000008 eax "
		    "0x%x) leaves no room above %llu GiB: no 64-bit PCI "
		    "window", eax, (unsigned long long)(PCI_MEM64_BASE >> 30));
	else if (vm->mem64_end < PCI_MEM64_END)
		warnx("vm: the guest's address width (cpuid 0x80000008 eax "
		    "0x%x) cuts the 64-bit PCI window to end at %llu GiB",
		    eax, (unsigned long long)(vm->mem64_end >> 30));
	return (0);
}

int
arch_vm_init(struct vm *vm)
{
	if (ioctl(vm->vm_fd, KVM_SET_TSS_ADDR, VMM_TSS_ADDR) != 0) {
		warn("KVM_SET_TSS_ADDR");
		return (-1);
	}
	/*
	 * The irqchip brings the local APIC, the IOAPIC and the 8259s.
	 * No PIT: under a hardware-reduced FADT a kernel keeps time on
	 * the local APIC and never programs one, and an i8254 nobody
	 * drives is emulation in ring 0 for no one.  This full irqchip is
	 * the one a whole GPU's INTx needs, its resample irqfd
	 * (arch/x86/kvm/irq.c, kvm_arch_irqfd_allowed): a split one would
	 * have to come with -V refused.
	 */
	if (ioctl(vm->vm_fd, KVM_CREATE_IRQCHIP, 0) != 0) {
		warn("KVM_CREATE_IRQCHIP");
		return (-1);
	}
	if (mem64_window(vm) != 0)
		return (-1);
	return (vm->gfx ? quirks_off(vm) : 0);
}

/*
 * A whole file into memory from an fd the launcher opened, at least
 * min bytes of it and at most max: the caller reads fields at fixed
 * offsets and a short file would be heap past the end of the copy,
 * and a file larger than the guest's RAM could never be placed, so
 * it is refused before it is read.  A regular file only, read from
 * offset 0 whatever the fd's own offset is, so a descriptor another
 * process positioned still yields the whole file.  The VMM opens
 * nothing by name here.  NULL, with the reason said, on any failure.
 */
static uint8_t *
slurp(int fd, const char *what, size_t min, size_t max, size_t *len)
{
	struct stat	 st;
	uint8_t		*buf;
	size_t		 got;
	ssize_t		 n;

	if (fstat(fd, &st) != 0) {
		warn("%s fd %d", what, fd);
		return (NULL);
	}
	if (!S_ISREG(st.st_mode)) {
		warnx("%s fd %d: not a regular file", what, fd);
		return (NULL);
	}
	if (st.st_size < (off_t)min || (uint64_t)st.st_size > max) {
		warnx("%s: %lld bytes, wanted %zu to %zu", what,
		    (long long)st.st_size, min, max);
		return (NULL);
	}
	buf = malloc((size_t)st.st_size);
	if (buf == NULL) {
		warn("malloc %s", what);
		return (NULL);
	}
	for (got = 0; got < (size_t)st.st_size; got += (size_t)n) {
		n = pread(fd, buf + got, (size_t)st.st_size - got, (off_t)got);
		if (n < 0 && errno == EINTR) {
			/*
			 * A signal cut a read a FUSE filesystem lets be
			 * interrupted; the kick handler is installed before
			 * the load.  Resume where it stopped.
			 */
			n = 0;
			continue;
		}
		if (n <= 0) {
			if (n < 0)
				warn("read %s", what);
			else
				warnx("%s: shorter than its size", what);
			free(buf);
			return (NULL);
		}
	}
	*len = (size_t)st.st_size;
	return (buf);
}

/*
 * A file's digest, held against the one expected of it when there is
 * one: the signed index's for the blob, the launcher's for a file it
 * opened and hashed itself.  Held as soon as the file is read, before
 * a byte of it is parsed, so a file that is not the one expected
 * never reaches the header code.  hex gets the digest, for the record.
 * A 27.5 MB kernel reads and hashes in 0.095 s (an i5-11400, -O2,
 * 0.37 s unoptimised); past 0.1 s, SHA-NI does it in 0.02.
 */
static int
vouched(const char *what, const uint8_t *buf, size_t len, const char *expect,
    char hex[SHA256_HEX])
{
	sha256_hex(buf, len, hex);
	if (expect != NULL && strcmp(hex, expect) != 0) {
		warnx("%s: sha256 %s is not the expected %s", what, hex, expect);
		return (-1);
	}
	return (0);
}

/*
 * The record of what was loaded, the file's length and digest, said
 * once it has passed every check.  A refused file gets no line, so
 * the record is complete with the exit code.
 */
static void
loaded(const char *what, size_t len, const char *hex)
{
	warnx("%s %zu bytes sha256=%s", what, len, hex);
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
	uint64_t	run, align, up;

	run = rd64(img, SH_PREF_ADDRESS);
	if (img[SH_RELOCATABLE] != 0) {
		/* A power of two, checked by the caller before this. */
		align = rd32(img, SH_KERNEL_ALIGN);
		up = (KERNEL_GPA + align - 1) & ~(align - 1);
		if (up > run)
			run = up;
	}
	/* Past the end of the address space is past the end of RAM. */
	if (rd32(img, SH_INIT_SIZE) > UINT64_MAX - run)
		return (UINT64_MAX);
	return (run + rd32(img, SH_INIT_SIZE));
}

/*
 * The initrd goes as high as it may: page-aligned, above everything
 * the kernel unpacks into and above the image as loaded, below where
 * the kernel says an initrd may end.  The top is the smaller of RAM and
 * the kernel's initrd_addr_max: a stock bzImage caps that at 2 GiB-1,
 * so with RAM now gigabytes the placement must come down to the cap and
 * use the low RAM below it, not sit at the top of RAM and be refused.
 * Returns its address, 0 when it does not fit.
 */
static uint64_t
place_initrd(const struct vm *vm, const uint8_t *img, size_t plen,
    size_t rd_len)
{
	uint64_t	gpa, need, top;

	if (rd_len == 0 || rd_len >= vm->ram_size)
		return (0);
	top = vm->ram_size;
	if ((uint64_t)rd32(img, SH_INITRD_MAX) + 1 < top)
		top = (uint64_t)rd32(img, SH_INITRD_MAX) + 1;
	if (rd_len > top)
		return (0);
	gpa = (top - rd_len) & GPA_PAGE_MASK;
	need = unpack_end(img);
	if (need < KERNEL_GPA + plen)
		need = KERNEL_GPA + plen;
	if (gpa < need)
		return (0);
	if (gpa + rd_len - 1 > rd32(img, SH_INITRD_MAX))
		return (0);
	return (gpa);
}

/* The zero page's e820 entry i: address, size, type, 20 bytes. */
static void
e820(uint8_t *bp, int i, uint64_t addr, uint64_t size, uint32_t type)
{
	wr64(bp, BP_E820_TABLE + i * 20, addr);
	wr64(bp, BP_E820_TABLE + i * 20 + 8, size);
	wr32(bp, BP_E820_TABLE + i * 20 + 16, type);
}

int
arch_load_kernel(struct vm *vm, int kernel, int initrd, const char *cmdline,
    unsigned devs, const char *expect, const char *rd_expect)
{
	uint8_t		*img, *rd, *bp;
	struct acpi_prt	 prt[ACPI_PRT_MAX];
	size_t		 img_len, rd_len, setup_len, plen;
	uint64_t	 rd_gpa, need, room;
	uint32_t	 align;
	uint8_t		 sects;
	int		 n, nprt;
	char		 hex[SHA256_HEX];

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
	img = slurp(kernel, "kernel", SH_END, vm->ram_size, &img_len);
	if (img == NULL)
		return (-1);
	if (vouched("kernel", img, img_len, expect, hex) != 0) {
		free(img);
		return (-1);
	}

	if (rd16(img, SH_BOOT_FLAG) != SH_BOOT_MAGIC ||
	    rd32(img, SH_HEADER) != SH_HEADER_MAGIC) {
		warnx("kernel: not a bzImage (bad magic)");
		free(img);
		return (-1);
	}
	if (rd16(img, SH_VERSION) < SH_MIN_VERSION) {
		warnx("kernel: boot protocol too old");
		free(img);
		return (-1);
	}
	/*
	 * The fields the placement below trusts, as the kernel's own
	 * build constrains them (arch/x86/include/asm/boot.h, header.S):
	 * a relocatable kernel's alignment is a power of two no smaller
	 * than the least it names, init_size is never zero, and the area
	 * it unpacks into lies in RAM whether or not an initrd follows.
	 * A header outside that is corrupt, not a shape to model.
	 */
	if (img[SH_RELOCATABLE] != 0) {
		align = rd32(img, SH_KERNEL_ALIGN);
		if (align == 0 || (align & (align - 1)) != 0 ||
		    img[SH_MIN_ALIGN] >= 32 ||
		    align < (1U << img[SH_MIN_ALIGN])) {
			warnx("kernel: kernel_alignment 0x%x is not one a "
			    "build makes", align);
			free(img);
			return (-1);
		}
	}
	if (rd32(img, SH_INIT_SIZE) == 0) {
		warnx("kernel: init_size 0 is not one a build makes");
		free(img);
		return (-1);
	}
	need = unpack_end(img);
	if (need > vm->ram_size) {
		warnx("kernel: unpacks past the end of RAM");
		free(img);
		return (-1);
	}

	sects = img[SH_SETUP_SECTS];
	if (sects == 0)
		sects = 4;
	setup_len = ((size_t)sects + 1) * 512;
	if (setup_len >= img_len) {
		warnx("kernel: setup sectors run past the file");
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
		warnx("kernel: payload shorter than its header says");
		free(img);
		return (-1);
	}
	if (KERNEL_GPA + plen > vm->ram_size) {
		warnx("kernel: image does not fit");
		free(img);
		return (-1);
	}
	if (KERNEL_GPA + plen > need)
		need = KERNEL_GPA + plen;

	loaded("kernel", img_len, hex);

	/* Protected-mode kernel to 1M. */
	memcpy(vm->ram + KERNEL_GPA, img + setup_len, plen);

	/* The initrd, when the kernel does not carry its own. */
	rd_gpa = 0;
	rd_len = 0;
	if (initrd >= 0) {
		/*
		 * The room for it: from the end of the image or of the
		 * area the kernel unpacks into, whichever is higher, to the
		 * top of RAM, on page boundaries, since it goes in at the
		 * top on one.  An archive larger than that cannot be
		 * placed and is refused by its size alone, before a byte of
		 * it is read.
		 */
		room = need < vm->ram_size ?
		    (vm->ram_size - need) & GPA_PAGE_MASK : 0;
		if (room == 0) {
			warnx("no room for an initrd above the kernel");
			free(img);
			return (-1);
		}
		rd = slurp(initrd, "initrd", 1, room, &rd_len);
		if (rd == NULL) {
			free(img);
			return (-1);
		}
		if (vouched("initrd", rd, rd_len, rd_expect, hex) != 0) {
			free(rd);
			free(img);
			return (-1);
		}
		rd_gpa = place_initrd(vm, img, plen, rd_len);
		if (rd_gpa == 0) {
			warnx("initrd does not fit");
			free(rd);
			free(img);
			return (-1);
		}
		loaded("initrd", rd_len, hex);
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
	 * BIOS area is needed, and e820 says the block is ACPI data.  The
	 * bus's INTx lines go in its _PRT.
	 */
	nprt = pci_prt(prt, ACPI_PRT_MAX);
	if (acpi_build(vm->ram + ACPI_GPA, ACPI_SIZE, ACPI_GPA, devs,
	    vm->nvcpu, vm->mem64_end, prt, nprt) == 0) {
		warnx("acpi tables do not fit");
		free(img);
		return (-1);
	}
	wr64(bp, BP_ACPI_RSDP, ACPI_GPA);

	/*
	 * e820, in address order: low RAM below EBDA, the ACPI block in
	 * the hole under 1M, everything above 1M, then, with the PCI bus,
	 * the ECAM the MCFG declares, and the pixel window, both declared
	 * reserved.
	 *
	 * The window would be a hole in the map otherwise, and a hole
	 * is an absence of a statement rather than a statement.  Saying
	 * reserved says it: this is memory, it is not yours, do not
	 * allocate it and do not assume nothing is there.  It also
	 * gives the guest a name for the region it was handed on the
	 * command line, so the two agree.  The ECAM's entry says the
	 * same of config space; the BAR windows have none, since Linux
	 * places no BAR over an e820 range of any type.
	 */
	n = 0;
	e820(bp, n++, 0, 0x9fc00, E820_USABLE);
	e820(bp, n++, ACPI_GPA, ACPI_SIZE, E820_ACPI);
	e820(bp, n++, KERNEL_GPA, vm->ram_size - KERNEL_GPA, E820_USABLE);
	if (devs & ACPI_DEV_PCI)
		e820(bp, n++, PCI_ECAM_BASE, PCI_ECAM_SIZE, E820_RESERVED);
	if (vm->fb != MAP_FAILED)
		e820(bp, n++, VMM_FB_BASE, vm->fb_size, E820_RESERVED);
	wr8(bp, BP_E820_ENTRIES, (uint8_t)n);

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

/*
 * The cpuid one vcpu of n sees.  The host's leaves carry the APIC id of
 * whichever core answered KVM_GET_SUPPORTED_CPUID and the host's own
 * topology (on a hybrid part, module and die levels too); the in-kernel
 * LAPIC makes vcpu i APIC id i, and the MADT says so, so the leaves must
 * agree or a kernel calls it a firmware bug.  Leaf 1: the APIC id, the
 * logical count, HTT; leaf 4: n cores, the L3 shared by all; leaves 0xb
 * and 0x1f rewritten whole -- KVM hands subleaf 0 zeroed -- as n cores of
 * one thread: subleaf 0 SMT (shift 0, one), subleaf 1 core (the shift
 * that holds n, n), subleaf 2 the end.  c has room for the new entries
 * (setup_cpuid); c->nent grows.
 */
#define CPUID_SIGNIFICANT	KVM_CPUID_FLAG_SIGNIFCANT_INDEX

void
cpuid_vcpu(struct kvm_cpuid2 *c, uint32_t room, int id, int n)
{
	struct kvm_cpuid_entry2	*e;
	uint32_t		 i, j, shift;

	for (shift = 0; (1U << shift) < (uint32_t)n; shift++)
		;
	for (i = j = 0; i < c->nent; i++) {
		e = &c->entries[i];
		if (e->function == 0xb || e->function == 0x1f)
			continue;	/* dropped; written below */
		if (e->function == 1) {
			e->ebx = (e->ebx & 0x0000ffffU) | (uint32_t)id << 24 |
			    (uint32_t)(n > 255 ? 255 : n) << 16;
			if (n > 1)
				e->edx |= 1U << 28;	/* HTT */
			else
				e->edx &= ~(1U << 28);
		} else if (e->function == 4 && (e->eax & 0x1f) != 0) {
			/* n cores; the L3 shared by all, the rest own */
			e->eax &= 0x00003fffU;
			e->eax |= (uint32_t)(n - 1) << 26;
			if (((e->eax >> 5) & 0x7) == 3)
				e->eax |= (uint32_t)(n - 1) << 14;
		}
		c->entries[j++] = *e;
	}
	c->nent = j;
	for (i = 0; i < 2; i++) {
		uint32_t	func = i == 0 ? 0xb : 0x1f;

		if (c->nent + 3 > room)
			break;
		e = &c->entries[c->nent++];
		memset(e, 0, sizeof(*e));
		e->function = func;
		e->index = 0;
		e->flags = CPUID_SIGNIFICANT;
		e->eax = 0;
		e->ebx = 1;
		e->ecx = 0 | 1U << 8;			/* SMT */
		e->edx = (uint32_t)id;
		e = &c->entries[c->nent++];
		memset(e, 0, sizeof(*e));
		e->function = func;
		e->index = 1;
		e->flags = CPUID_SIGNIFICANT;
		e->eax = shift;
		e->ebx = (uint32_t)n;
		e->ecx = 1 | 2U << 8;			/* core */
		e->edx = (uint32_t)id;
		e = &c->entries[c->nent++];
		memset(e, 0, sizeof(*e));
		e->function = func;
		e->index = 2;
		e->flags = CPUID_SIGNIFICANT;
		e->ecx = 2;				/* invalid: the end */
		e->edx = (uint32_t)id;
	}
}

static int
setup_cpuid(struct vcpu *v)
{
	struct kvm_cpuid2	*c;
	int			 rv;

	if ((c = supported_cpuid(v->vm)) == NULL)
		return (-1);
	cpuid_vcpu(c, CPUID_ROOM, v->id, v->vm->nvcpu);
	rv = ioctl(v->fd, KVM_SET_CPUID2, c);
	free(c);
	if (rv != 0) {
		warn("KVM_SET_CPUID2 vcpu %d", v->id);
		return (-1);
	}
	return (0);
}

/*
 * The guest's own memory types.  KVM starts a vcpu with the MTRRs
 * zeroed, which a Linux guest reads as "MTRRs present but disabled"
 * and answers with uncacheable for every range; its /dev/mem mapping
 * of our window is then UC_MINUS whatever flags opened it and
 * wherever the window sits.  On Intel that costs nothing today — VMX
 * sets IPAT and the hardware ignores the guest's type — but on AMD
 * there is no IPAT and the guest's word is final, so a frame copy
 * would run at uncached speed.  Say write-back by default, once, and
 * the guest's view matches the host's on both.
 */
#define MSR_MTRRdefType		0x000002ffU
#define MTRR_DEF_ENABLE		0x00000800U	/* E: the MTRRs are in use */
#define MTRR_TYPE_WB		0x06U

static int
setup_mtrr(struct vcpu *v)
{
	struct {
		struct kvm_msrs		hdr;
		struct kvm_msr_entry	e[1];
	} msrs;
	int				rv;

	memset(&msrs, 0, sizeof(msrs));
	msrs.hdr.nmsrs = 1;
	msrs.e[0].index = MSR_MTRRdefType;
	msrs.e[0].data = MTRR_DEF_ENABLE | MTRR_TYPE_WB;
	/*
	 * KVM_SET_MSRS answers with the number it set, so there are
	 * three outcomes and not two: 1 is done, a negative is the
	 * ioctl failing and sets errno, and 0 is the MSR refused with
	 * errno untouched.  Reporting that last one with warn(3)
	 * prints whatever errno happened to hold.
	 */
	rv = ioctl(v->fd, KVM_SET_MSRS, &msrs);
	if (rv < 0) {
		warn("KVM_SET_MSRS: the guest's default memory type");
		return (-1);
	}
	if (rv != 1) {
		warnx("KVM_SET_MSRS: MTRRdefType refused by kvm");
		return (-1);
	}
	return (0);
}

/*
 * Every vcpu's cpuid and memory types (Linux complains when CPUs
 * disagree), before any runs; the registers for vcpu 0 alone, the boot
 * CPU -- the others wait for the guest's INIT/SIPI, which the in-kernel
 * LAPIC carries out, and start where the guest sends them.
 */
int
arch_vcpu_init(struct vm *vm)
{
	struct kvm_sregs	sregs;
	struct kvm_regs		regs;
	int			i;

	for (i = 0; i < vm->nvcpu; i++)
		if (setup_cpuid(&vm->vcpu[i]) != 0 ||
		    setup_mtrr(&vm->vcpu[i]) != 0)
			return (-1);

	if (ioctl(vm->vcpu[0].fd, KVM_GET_SREGS, &sregs) != 0) {
		warn("KVM_GET_SREGS");
		return (-1);
	}
	flat_seg(&sregs.cs, 0xb);	/* exec/read, accessed */
	flat_seg(&sregs.ds, 0x3);	/* read/write, accessed */
	sregs.es = sregs.fs = sregs.gs = sregs.ss = sregs.ds;
	sregs.cr0 |= 0x1;		/* PE, paging off */
	sregs.cr4 = 0;
	if (ioctl(vm->vcpu[0].fd, KVM_SET_SREGS, &sregs) != 0) {
		warn("KVM_SET_SREGS");
		return (-1);
	}

	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rip = KERNEL_GPA;		/* startup_32 */
	regs.rsi = BOOT_PARAMS_GPA;
	regs.rsp = 0x8000;
	if (ioctl(vm->vcpu[0].fd, KVM_SET_REGS, &regs) != 0) {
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
/*
 * COM1 interrupt-enable shadow; the transmitter is always ready.  Any
 * vcpu may take a port exit, so every port -- COM1's shadow and the
 * pulse, the sleep and reset ports -- is served under one lock
 * (arch_handle_exit).  The line serial.c holds has its own.
 */
static uint8_t		com1_ier;
static pthread_mutex_t	port_lock = PTHREAD_MUTEX_INITIALIZER;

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
		/*
		 * A byte the guest wrote to its UART, to whatever our
		 * stdout is: a log, or under the launcher script a
		 * terminal, framed in lines under our prefix and filtered
		 * (serial.c).  The kernel's console is hvc0 (main.c);
		 * the UART is there for what a guest writes to ttyS0.
		 */
		serial_write(data, 1);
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
	case ACPI_RESET_PORT:
		/*
		 * The reset register the FADT named: the reset value is
		 * the guest asking to reboot — a distinct end, since what
		 * a rebooting guest gets is the launcher's decision, not
		 * a clean stop it could pass for.
		 */
		if (data[0] == ACPI_RESET_VALUE)
			vm_halt(vm, VMM_HALT_REBOOT);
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
arch_handle_exit(struct vcpu *v)
{
	struct vm	*vm = v->vm;
	struct kvm_run	*run = v->run;
	uint8_t		*p;
	uint32_t	 i;

	switch (run->exit_reason) {
	case KVM_EXIT_IO:
		p = (uint8_t *)run + run->io.data_offset;
		(void)pthread_mutex_lock(&port_lock);
		for (i = 0; i < run->io.count; i++) {
			if (run->io.direction == KVM_EXIT_IO_OUT)
				io_out(vm, run->io.port, p, run->io.size);
			else
				io_in(vm, run->io.port, p, run->io.size);
			p += run->io.size;
		}
		(void)pthread_mutex_unlock(&port_lock);
		return (0);
	case KVM_EXIT_MMIO:
		if (vcon_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (vblk_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (viofs_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (vbal_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (vnet_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (vgpu_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		if (pci_mmio(vm, run->mmio.phys_addr, run->mmio.len,
		    run->mmio.data, run->mmio.is_write))
			return (0);
		/*
		 * Reads see all-ones, writes vanish: the ECAM room past
		 * bus 0 too, and a BAR the bus does not decode.
		 */
		if (!run->mmio.is_write)
			memset(run->mmio.data, 0xff, run->mmio.len);
		return (0);
	default:
		return (-1);
	}
}
