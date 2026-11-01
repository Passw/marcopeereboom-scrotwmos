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
 * test_vmm_load — the bzImage loader, without KVM.
 *
 * The loader reads descriptors and writes guest RAM; neither needs a
 * hypervisor.  Guest RAM is an anonymous mapping, the images are
 * built here and handed over as fds, and what the loader says is
 * captured, since its words — which refusal, and the record of what
 * it loaded — are part of the contract.  Refused, each for its own
 * reason: no descriptor, a closed one, a device, a directory, a file
 * shorter than a setup sector, a kernel larger than RAM (by its size,
 * before a byte is read), wrong magic, a boot protocol too old, a
 * setup claiming more sectors than the file has, a payload shorter
 * than its header's count by 512 bytes or by one, a header no build
 * makes (an alignment of 0, of 3M, below the least the kernel names;
 * init_size 0; a kernel that unpacks past RAM or past the address
 * space), a digest that is not the index's (for that, before the
 * magic is read or an initrd placed), an initrd the kernel
 * would unpack over, one above where it allows, one larger than the
 * room above the kernel or than RAM (by size, unread), one that is a
 * device, and a command line longer than its slot.  Taken: the right
 * image, whose header, payload and command line land where the guest
 * kernel will look, even from a descriptor at end of file, and whose
 * record names its length and digest; a payload a paragraph longer
 * than its count (a signed distro kernel); the index's digest; an
 * initrd at the top of RAM, page-aligned and whole, above the area
 * the kernel unpacks into — measured from its run address, which for
 * a relocatable kernel is the load address aligned up — and the host
 * kernel's own header shape with a 40M initrd in the production RAM;
 * and a DSDT that declares the devices asked for.  The PCI bus: its
 * ECAM reserved in e820, the map in address order with no overlap and
 * nothing in a BAR window; the ECAM read all ones through the exit path,
 * bus 0 through the bus with no function on it and the room past it
 * unclaimed; and the 64-bit window's end for each address width KVM may
 * give.
 */

#include "vmm/vmm.h"
#include "vmm/acpi.h"
#include "vmm/bzimage.h"
#include "lib/libdigest/sha256.h"
#include "tally.h"

#include <sys/mman.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(64ULL << 20)
#define BIG_RAM		(512ULL << 20)	/* the production size */
#define IMAGE_SIZE	4096		/* one setup sector, then payload */
#define SETUP_SECTS	1
#define PAYLOAD		(IMAGE_SIZE - (SETUP_SECTS + 1) * 512)
#define WATCHDOG_S	60


/* The VMM core's side the loader's file links against, without KVM. */
volatile sig_atomic_t	vmm_stop;

static struct vm	vm;

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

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

static void
wr16(uint8_t *p, uint64_t off, uint16_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static void
wr32(uint8_t *p, uint64_t off, uint32_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static void
wr64(uint8_t *p, uint64_t off, uint64_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

/*
 * An unnamed temporary file, made and unlinked at once, handed back
 * as the descriptor the launcher would hand the VMM; nothing is left
 * on disk whatever happens.
 */
static int
tmpfd(void)
{
	char	path[64];
	int	fd;

	snprintf(path, sizeof(path), "/tmp/vmm-load-XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	(void)unlink(path);
	return (fd);
}

/* A file of the given bytes. */
static int
image(const uint8_t *img, size_t len)
{
	int	fd;

	fd = tmpfd();
	if (pwrite(fd, img, len, 0) != (ssize_t)len)
		err(1, "write image");
	return (fd);
}

/* A sparse file of the given length, holding nothing. */
static int
hole(off_t len)
{
	int	fd;

	fd = tmpfd();
	if (ftruncate(fd, len) != 0)
		err(1, "ftruncate");
	return (fd);
}

/*
 * What the loader says, captured around each call: stderr is sent to
 * an unnamed file for the duration and read back.
 */
static int	cap_fd = -1, cap_saved = -1;
static char	said[4096];

static void
capture(void)
{
	(void)fflush(stderr);
	cap_fd = tmpfd();
	cap_saved = dup(2);
	if (cap_saved < 0 || dup2(cap_fd, 2) < 0)
		err(1, "dup2");
}

static void
captured(void)
{
	ssize_t	n;

	(void)fflush(stderr);
	if (dup2(cap_saved, 2) < 0)
		err(1, "dup2 back");
	(void)close(cap_saved);
	n = pread(cap_fd, said, sizeof(said) - 1, 0);
	said[n > 0 ? n : 0] = '\0';
	(void)close(cap_fd);
}

static int
says(const char *s)
{
	return (strstr(said, s) != NULL);
}

/* The loader, its words captured. */
static int
load_fds(struct vm *v, int kfd, int rdfd, const char *cmdline, unsigned devs,
    const char *expect)
{
	int	rv;

	memset(v->ram, 0, 2 << 20);
	capture();
	rv = arch_load_kernel(v, kfd, rdfd, cmdline, devs, expect, NULL);
	captured();
	return (rv);
}

/* The loader with an initrd held to a digest, its words captured. */
static int
load_held(struct vm *v, int kfd, int rdfd, const char *rd_expect)
{
	int	rv;

	memset(v->ram, 0, 2 << 20);
	capture();
	rv = arch_load_kernel(v, kfd, rdfd, "x", ACPI_DEV_CONSOLE, NULL,
	    rd_expect);
	captured();
	return (rv);
}

/*
 * A minimal image the loader must take: header right, one setup
 * sector, the payload as long as the header says, an initrd allowed
 * anywhere below 2G, not relocatable and run where it is loaded, an
 * unpack size of 8M.
 */
static void
good(uint8_t *img)
{
	memset(img, 0, IMAGE_SIZE);
	img[SH_SETUP_SECTS] = SETUP_SECTS;
	wr32(img, SH_SYSSIZE, PAYLOAD / 16);
	wr16(img, SH_BOOT_FLAG, SH_BOOT_MAGIC);
	wr32(img, SH_HEADER, SH_HEADER_MAGIC);
	wr16(img, SH_VERSION, SH_MIN_VERSION);
	wr32(img, SH_INITRD_MAX, 0x7fffffff);
	wr64(img, SH_PREF_ADDRESS, KERNEL_GPA);
	wr32(img, SH_INIT_SIZE, 8 << 20);
	/* The payload: nops. */
	memset(img + (SETUP_SECTS + 1) * 512, 0x90, PAYLOAD);
}

static int
load(const uint8_t *img, size_t len, const char *cmdline, unsigned devs)
{
	int	fd, rv;

	fd = image(img, len);
	rv = load_fds(&vm, fd, -1, cmdline, devs, NULL);
	(void)close(fd);
	return (rv);
}

/* The same, with an initrd of rd_len bytes of 0xa5. */
static int
load_rd(const uint8_t *img, size_t len, size_t rd_len)
{
	uint8_t	*rd;
	int	fd, rdfd, rv;

	rd = malloc(rd_len);
	if (rd == NULL)
		err(1, "malloc");
	memset(rd, 0xa5, rd_len);
	fd = image(img, len);
	rdfd = image(rd, rd_len);
	free(rd);
	rv = load_fds(&vm, fd, rdfd, "x", ACPI_DEV_CONSOLE, NULL);
	(void)close(fd);
	(void)close(rdfd);
	return (rv);
}

/* The same, the initrd a sparse file of rd_len bytes. */
static int
load_hole(const uint8_t *img, size_t len, off_t rd_len)
{
	int	fd, rdfd, rv;

	fd = image(img, len);
	rdfd = hole(rd_len);
	rv = load_fds(&vm, fd, rdfd, "x", ACPI_DEV_CONSOLE, NULL);
	(void)close(fd);
	(void)close(rdfd);
	return (rv);
}

/* The four bytes somewhere in the ACPI block? */
static int
in_tables(const char *name)
{
	const uint8_t	*t = vm.ram + ACPI_GPA;
	size_t		 i;

	for (i = 0; i + 4 <= ACPI_SIZE; i++)
		if (memcmp(t + i, name, 4) == 0)
			return (1);
	return (0);
}

static void
ram_for(struct vm *v, size_t size)
{
	v->ram = mmap(NULL, size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (v->ram == MAP_FAILED)
		err(1, "mmap ram");
	v->ram_size = size;
	v->fb = MAP_FAILED;	/* no pixel window: three e820 entries */
	v->nvcpu = 1;		/* the MADT has one LAPIC a vCPU, none 0 */
}

int
main(void)
{
	static uint8_t	img[IMAGE_SIZE + 16];
	struct vm	big_vm;
	const uint8_t	*bp, *cmd, *payload;
	char		 hex[SHA256_HEX], line[128];
	int		 fd, big;

	tally_unplanned();
	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);
	ram_for(&vm, RAM_SIZE);

	fprintf(stderr, "--- test_vmm_load ---\n");

	tally_check(load_fds(&vm, -1, -1, "x", ACPI_DEV_CONSOLE, NULL) == -1,
	    "load: no descriptor is refused");
	tally_check(load_fds(&vm, 1000, -1, "x", ACPI_DEV_CONSOLE, NULL) == -1,
	    "load: a descriptor that is not open is refused");

	fd = open("/dev/null", O_RDONLY);
	tally_check(fd >= 0 &&
	    load_fds(&vm, fd, -1, "x", ACPI_DEV_CONSOLE, NULL) == -1 &&
	    says("kernel fd") && says("not a regular file"),
	    "load: a device is refused for being no regular file");
	(void)close(fd);
	fd = open("/", O_RDONLY);
	tally_check(fd >= 0 &&
	    load_fds(&vm, fd, -1, "x", ACPI_DEV_CONSOLE, NULL) == -1 &&
	    says("not a regular file"),
	    "load: a directory is refused for being no regular file");
	(void)close(fd);

	good(img);
	tally_check(load(img, SH_END - 1, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a file shorter than a setup sector is refused");

	big = hole((off_t)RAM_SIZE + 1);
	tally_check(load_fds(&vm, big, -1, "x", ACPI_DEV_CONSOLE, NULL) == -1 &&
	    says("kernel: ") && says("wanted") && !says("sha256="),
	    "load: a kernel larger than RAM is refused by its size, unread");
	(void)close(big);

	good(img);
	wr16(img, SH_BOOT_FLAG, 0x1234);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a wrong boot flag is refused");

	good(img);
	wr32(img, SH_HEADER, 0x11223344);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a wrong header magic is refused");

	good(img);
	wr16(img, SH_VERSION, SH_MIN_VERSION - 1);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a boot protocol older than we speak is refused");

	/* 102912 setup bytes in a 4096-byte file. */
	good(img);
	img[SH_SETUP_SECTS] = 200;
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a setup claiming more sectors than the file has is refused");

	/*
	 * The header says 3072 bytes of payload.  A real image has
	 * exactly that many, so one byte short is a truncated kernel;
	 * a paragraph longer is a distro kernel with its signature
	 * appended, and is taken.
	 */
	good(img);
	tally_check(load(img, IMAGE_SIZE - 512, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("shorter than its header says"),
	    "load: a payload 512 bytes short of its header's count is refused");
	good(img);
	tally_check(load(img, IMAGE_SIZE - 1, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("shorter than its header says"),
	    "load: a payload one byte short of its header's count is refused");
	good(img);
	memset(img + IMAGE_SIZE, 0x5a, 16);
	tally_check(load(img, IMAGE_SIZE + 16, "x", ACPI_DEV_CONSOLE) == 0,
	    "load: a payload a paragraph longer than its count is taken");

	/* Headers no build makes. */
	good(img);
	img[SH_RELOCATABLE] = 1;
	wr32(img, SH_KERNEL_ALIGN, 0);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("kernel_alignment"),
	    "load: a relocatable kernel with alignment 0 is refused");
	good(img);
	img[SH_RELOCATABLE] = 1;
	wr32(img, SH_KERNEL_ALIGN, 3 << 20);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("kernel_alignment"),
	    "load: an alignment that is not a power of two is refused");
	good(img);
	img[SH_RELOCATABLE] = 1;
	img[SH_MIN_ALIGN] = 21;
	wr32(img, SH_KERNEL_ALIGN, 1 << 20);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("kernel_alignment"),
	    "load: an alignment below the least the kernel names is refused");
	good(img);
	wr32(img, SH_INIT_SIZE, 0);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("init_size 0"),
	    "load: init_size 0 is refused");
	good(img);
	wr64(img, SH_PREF_ADDRESS, 1ULL << 30);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("unpacks past the end of RAM"),
	    "load: a kernel that would run past RAM is refused, initrd or not");
	good(img);
	wr32(img, SH_INIT_SIZE, 500 << 20);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("unpacks past the end of RAM"),
	    "load: a kernel that would unpack past RAM is refused, initrd or "
	    "not");
	good(img);
	wr64(img, SH_PREF_ADDRESS, UINT64_MAX - 100);
	wr32(img, SH_INIT_SIZE, 200);
	tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1 &&
	    says("unpacks past the end of RAM"),
	    "load: an unpack area past the end of the address space is "
	    "refused");

	good(img);
	tally_check(load(img, IMAGE_SIZE, "console=ttyS0 quiet",
	    ACPI_DEV_CONSOLE) == 0, "load: the minimal image is taken");
	sha256_hex(img, IMAGE_SIZE, hex);
	snprintf(line, sizeof(line), "kernel %d bytes sha256=%s", IMAGE_SIZE,
	    hex);
	tally_check(says(line),
	    "load: the record names the file's length and its digest");
	bp = vm.ram + BOOT_PARAMS_GPA;
	cmd = vm.ram + CMDLINE_GPA;
	payload = vm.ram + KERNEL_GPA;
	tally_check(rd16(bp, SH_BOOT_FLAG) == SH_BOOT_MAGIC &&
	    rd32(bp, SH_HEADER) == SH_HEADER_MAGIC &&
	    rd16(bp, SH_VERSION) == SH_MIN_VERSION,
	    "load: the setup header is copied into the zero page");
	tally_check(bp[SH_TYPE_LOADER] == 0xff &&
	    (bp[SH_LOADFLAGS] & 0x80) != 0 &&
	    rd32(bp, SH_CMDLINE_PTR) == (uint32_t)CMDLINE_GPA &&
	    rd32(bp, SH_RAMDISK) == 0 && rd32(bp, SH_RAMDISK_SZ) == 0,
	    "load: the loader's own header fields are set");
	tally_check(strcmp((const char *)cmd, "console=ttyS0 quiet") == 0,
	    "load: the command line is where the header points");
	tally_check(payload[0] == 0x90 && payload[PAYLOAD - 1] == 0x90 &&
	    payload[PAYLOAD] == 0,
	    "load: the payload lands at 1M, exactly as long as it is");
	tally_check(bp[BP_E820_ENTRIES] == 3,
	    "load: three e820 entries without a pixel window");
	tally_check(rd64(bp, BP_ACPI_RSDP) == ACPI_GPA &&
	    memcmp(vm.ram + ACPI_GPA, "RSD PTR ", 8) == 0 &&
	    rd64(bp, BP_E820_TABLE + 20) == ACPI_GPA &&
	    rd32(bp, BP_E820_TABLE + 36) == E820_ACPI,
	    "load: the RSDP is where the zero page says, in ACPI-typed memory");
	tally_check(in_tables("VR00") && !in_tables("VR01"),
	    "load: the DSDT declares the console and not the disk, as asked");
	good(img);
	tally_check(load(img, IMAGE_SIZE, "x",
	    ACPI_DEV_CONSOLE | ACPI_DEV_DISK) == 0
	    && in_tables("VR00") && in_tables("VR01"),
	    "load: asked for both, the DSDT declares both");

	/* The blob: its digest is held against the index's. */
	good(img);
	fd = image(img, IMAGE_SIZE);
	tally_check(load_fds(&vm, fd, -1, "x", ACPI_DEV_CONSOLE, hex) == 0 &&
	    says(line),
	    "load: a kernel whose digest is the index's is taken");
	tally_check(load_fds(&vm, fd, -1, "x", ACPI_DEV_CONSOLE,
	    "0000000000000000000000000000000000000000000000000000000000000000")
	    == -1 && says("is not the expected") && !says("sha256="),
	    "load: a kernel whose digest is not the index's is refused, "
	    "and gets no record");

	/*
	 * The digest is held before the header is read: a file that is
	 * neither the index's nor a bzImage is refused for its digest,
	 * and one that is the index's but no bzImage for its magic.
	 */
	{
		char	badhex[SHA256_HEX];
		int	bad;

		good(img);
		wr16(img, SH_BOOT_FLAG, 0x1234);
		sha256_hex(img, IMAGE_SIZE, badhex);
		bad = image(img, IMAGE_SIZE);
		tally_check(load_fds(&vm, bad, -1, "x", ACPI_DEV_CONSOLE,
		    hex) == -1 &&
		    says("kernel: sha256") && says("is not the expected") &&
		    !says("bad magic"),
		    "load: a kernel neither the index's nor a bzImage is "
		    "refused for its digest, before its magic is read");
		tally_check(load_fds(&vm, bad, -1, "x", ACPI_DEV_CONSOLE,
		    badhex) ==
		    -1 && says("bad magic") && !says("is not the expected") &&
		    !says("sha256="),
		    "load: a kernel that is the index's but no bzImage is "
		    "refused for its magic, and gets no record");
		(void)close(bad);
	}

	/*
	 * An initrd is held the same way, to the digest the launcher
	 * that opened and hashed it says: the kernel passes and is
	 * recorded, the initrd is not.
	 */
	{
		static uint8_t	rdbuf[4096];
		char		rdhex[SHA256_HEX];
		int		rdfd, low;

		memset(rdbuf, 0xa5, sizeof(rdbuf));
		sha256_hex(rdbuf, sizeof(rdbuf), rdhex);
		rdfd = image(rdbuf, sizeof(rdbuf));
		tally_check(load_held(&vm, fd, rdfd, rdhex) == 0 &&
		    says("initrd 4096 bytes sha256="),
		    "load: an initrd whose digest is the launcher's is taken");
		tally_check(load_held(&vm, fd, rdfd,
		    "0000000000000000000000000000000000000000000000000000000000000000")
		    == -1 && says("initrd: sha256") &&
		    says("is not the expected") && !says("initrd 4096 bytes"),
		    "load: an initrd whose digest is not the launcher's is "
		    "refused, and gets no record");
		/*
		 * Held before it is placed: under a kernel whose
		 * initrd_addr_max leaves it no place, an initrd that is
		 * not the launcher's is refused for its digest, and one
		 * that is for its place, without a record.
		 */
		good(img);
		wr32(img, SH_INITRD_MAX, (uint32_t)(4 << 20));
		low = image(img, IMAGE_SIZE);
		tally_check(load_held(&vm, low, rdfd,
		    "0000000000000000000000000000000000000000000000000000000000000000")
		    == -1 && says("initrd: sha256") && !says("does not fit"),
		    "load: an initrd neither the launcher's nor placeable is "
		    "refused for its digest");
		tally_check(load_held(&vm, low, rdfd, rdhex) == -1 &&
		    says("does not fit") && !says("initrd: sha256") &&
		    !says("initrd 4096 bytes"),
		    "load: an initrd that is the launcher's but not placeable "
		    "is refused for its place, and gets no record");
		(void)close(low);
		(void)close(rdfd);
	}
	(void)close(fd);

	/*
	 * A descriptor positioned at its end: the loader reads by
	 * offset, so the whole image still arrives.
	 */
	good(img);
	fd = image(img, IMAGE_SIZE);
	tally_check(lseek(fd, 0, SEEK_END) == IMAGE_SIZE &&
	    load_fds(&vm, fd, -1, "x", ACPI_DEV_CONSOLE, NULL) == 0 &&
	    payload[0] == 0x90,
	    "load: a descriptor at end of file still yields the whole image");
	(void)close(fd);

	/* An initrd lands at the top of RAM, page-aligned, and is named. */
	good(img);
	tally_check(load_rd(img, IMAGE_SIZE, 100000) == 0,
	    "load: the image with an initrd is taken");
	tally_check(rd32(bp, SH_RAMDISK_SZ) == 100000 &&
	    rd32(bp, SH_RAMDISK) == ((RAM_SIZE - 100000) & GPA_PAGE_MASK) &&
	    vm.ram[rd32(bp, SH_RAMDISK)] == 0xa5 &&
	    vm.ram[rd32(bp, SH_RAMDISK) + 99999] == 0xa5,
	    "load: the initrd is at the top of RAM, page-aligned, whole");
	{
		uint8_t	*a5 = malloc(100000);

		if (a5 == NULL)
			err(1, "malloc");
		memset(a5, 0xa5, 100000);
		sha256_hex(a5, 100000, hex);
		free(a5);
	}
	snprintf(line, sizeof(line), "initrd 100000 bytes sha256=%s", hex);
	tally_check(says(line),
	    "load: the record names the initrd's length and digest");

	/*
	 * A kernel that caps initrd_addr_max below the top of RAM: the
	 * initrd comes down to the cap, not to the top of RAM, and is taken
	 * there.  This is the placement a stock bzImage forces once RAM is
	 * gigabytes -- it caps the address at 2 GiB-1, so the initrd must
	 * use the low RAM below the cap rather than sit at the top and be
	 * refused.
	 */
	good(img);
	wr32(img, SH_INITRD_MAX, (uint32_t)(RAM_SIZE / 2));
	tally_check(load_rd(img, IMAGE_SIZE, 4096) == 0 &&
	    rd32(bp, SH_RAMDISK) ==
	    (((RAM_SIZE / 2) + 1 - 4096) & GPA_PAGE_MASK) &&
	    (uint64_t)rd32(bp, SH_RAMDISK) + 4096 - 1 <= RAM_SIZE / 2,
	    "load: an initrd is clamped down to initrd_addr_max, not the top "
	    "of RAM, and taken there");
	/*
	 * The collision boundary, bracketed.  A cap so low the clamped
	 * placement cannot clear the kernel's unpack area is refused -- and
	 * refused for THAT reason, not some earlier bound, so a regression
	 * that refused too early cannot pass here.  A cap just above the
	 * kernel's end takes the initrd, clamped down to sit under the cap.
	 */
	good(img);
	wr32(img, SH_INITRD_MAX, (uint32_t)(4 << 20));
	tally_check(load_rd(img, IMAGE_SIZE, 4096) == -1 &&
	    says("does not fit"),
	    "load: an initrd_addr_max below the kernel's own end is refused");
	good(img);
	wr32(img, SH_INITRD_MAX, (uint32_t)(12 << 20));
	tally_check(load_rd(img, IMAGE_SIZE, 4096) == 0 &&
	    rd32(bp, SH_RAMDISK) == (((12U << 20) + 1 - 4096) & GPA_PAGE_MASK),
	    "load: a cap just above the kernel's end takes the initrd, clamped "
	    "down to it");

	/*
	 * The unpack area is measured from the run address.  Not
	 * relocatable, preferring 48M, needing 8M: it ends at 56M, and an
	 * initrd of 9M lands at 55M, inside it — measured from the load
	 * address it would end at 9M and the initrd would be accepted.
	 */
	good(img);
	wr64(img, SH_PREF_ADDRESS, 48 << 20);
	tally_check(load_rd(img, IMAGE_SIZE, 9 << 20) == -1,
	    "load: an initrd inside the unpack area of a kernel run at its "
	    "preferred address is refused");
	tally_check(load_rd(img, IMAGE_SIZE, 7 << 20) == 0 &&
	    rd32(bp, SH_RAMDISK) == (57 << 20),
	    "load: one just above that area is taken");
	/*
	 * Relocatable, preferring the load address but aligned to 32M:
	 * it runs at 32M, needs 24M, ends at 56M; the same 9M initrd is
	 * refused, and nothing but the alignment says so.
	 */
	good(img);
	img[SH_RELOCATABLE] = 1;
	wr32(img, SH_KERNEL_ALIGN, 32 << 20);
	wr32(img, SH_INIT_SIZE, 24 << 20);
	tally_check(load_rd(img, IMAGE_SIZE, 9 << 20) == -1,
	    "load: a relocatable kernel unpacks from its aligned run address, "
	    "and an initrd there is refused");
	tally_check(load_rd(img, IMAGE_SIZE, 7 << 20) == 0,
	    "load: one above the aligned area is taken");

	/*
	 * The room above the kernel: 64M less the 9M the minimal image
	 * unpacks into, on page boundaries.  An initrd of one page more
	 * is refused by its size before a byte of it is read; so is one
	 * larger than RAM.
	 */
	good(img);
	tally_check(load_hole(img, IMAGE_SIZE,
	    (off_t)(RAM_SIZE - (9 << 20)) + 4096)
	    == -1 && says("initrd: ") && says("wanted 1 to") &&
	    !says("initrd "),
	    "load: an initrd larger than the room above the kernel is "
	    "refused by its size, unread");
	good(img);
	tally_check(load_hole(img, IMAGE_SIZE, (off_t)RAM_SIZE + 1) == -1 &&
	    says("wanted 1 to") && !says("initrd "),
	    "load: an initrd larger than RAM is refused by its size, unread");
	good(img);
	tally_check(load_hole(img, IMAGE_SIZE,
	    (off_t)(RAM_SIZE - (9 << 20))) == 0,
	    "load: one that exactly fills the room is taken");

	/* An initrd that is not a regular file. */
	good(img);
	fd = image(img, IMAGE_SIZE);
	big = open("/dev/null", O_RDONLY);
	tally_check(big >= 0 &&
	    load_fds(&vm, fd, big, "x", ACPI_DEV_CONSOLE, NULL) == -1 &&
	    says("initrd fd") && says("not a regular file"),
	    "load: an initrd that is a device is refused");
	(void)close(fd);
	(void)close(big);

	/*
	 * The host kernel's own shape, in the production RAM: relocatable,
	 * aligned to 16M with 2M the least it takes, preferring 16M,
	 * needing 0x39cc000 to unpack.  A 40M initrd goes at the top of
	 * 512M, above 0x4cc0000 where that unpacking ends.
	 */
	ram_for(&big_vm, BIG_RAM);
	good(img);
	img[SH_RELOCATABLE] = 1;
	img[SH_MIN_ALIGN] = 21;
	wr32(img, SH_KERNEL_ALIGN, 16 << 20);
	wr64(img, SH_PREF_ADDRESS, 16 << 20);
	wr32(img, SH_INIT_SIZE, 0x39cc000);
	fd = image(img, IMAGE_SIZE);
	big = hole(40 << 20);
	tally_check(load_fds(&big_vm, fd, big, "x", ACPI_DEV_CONSOLE,
	    NULL) == 0 &&
	    rd32(big_vm.ram + BOOT_PARAMS_GPA, SH_RAMDISK) ==
	    BIG_RAM - (40 << 20) &&
	    rd32(big_vm.ram + BOOT_PARAMS_GPA, SH_RAMDISK) >= 0x4cc0000,
	    "load: the host kernel's shape takes a 40M initrd at the top of "
	    "512M, above its unpack area");
	(void)close(fd);
	(void)close(big);
	(void)munmap(big_vm.ram, BIG_RAM);

	/*
	 * The PCI bus: its ECAM reserved in e820, between RAM and the
	 * pixel window, the map in address order with no two entries
	 * over each other, and the tables name the root bridge.
	 */
	{
		uint64_t	a, s, end;
		int		i, ok;

		good(img);
		vm.fb = vm.ram;		/* a pixel window, for its entry */
		vm.fb_size = BUS_SHM_REGION_SIZE;
		vm.mem64_end = PCI_MEM64_END;
		tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE |
		    ACPI_DEV_PCI) == 0 && bp[BP_E820_ENTRIES] == 5 &&
		    rd64(bp, BP_E820_TABLE + 60) == PCI_ECAM_BASE &&
		    rd64(bp, BP_E820_TABLE + 68) == PCI_ECAM_SIZE &&
		    rd32(bp, BP_E820_TABLE + 76) == E820_RESERVED &&
		    rd64(bp, BP_E820_TABLE + 80) == VMM_FB_BASE &&
		    rd32(bp, BP_E820_TABLE + 96) == E820_RESERVED,
		    "load: with the bus, the ECAM is reserved in e820, before "
		    "the pixel window");
		ok = bp[BP_E820_ENTRIES] == 5;
		for (i = 0, end = 0; ok && i < 5; i++) {
			a = rd64(bp, BP_E820_TABLE + i * 20);
			s = rd64(bp, BP_E820_TABLE + i * 20 + 8);
			ok = s != 0 && a >= end;
			end = a + s;
		}
		tally_check(ok,
		    "load: e820 is in address order, no two entries "
		    "overlapping");
		for (i = 0, ok = 1; i < 5; i++) {
			a = rd64(bp, BP_E820_TABLE + i * 20);
			s = rd64(bp, BP_E820_TABLE + i * 20 + 8);
			if (a < PCI_MEM32_BASE + PCI_MEM32_SIZE &&
			    PCI_MEM32_BASE < a + s)
				ok = 0;
			if (a < PCI_MEM64_END && PCI_MEM64_BASE < a + s)
				ok = 0;
		}
		tally_check(ok, "load: no e820 entry lies in a BAR window");
		tally_check(in_tables("PCI0") && in_tables("MRES") &&
		    in_tables("MCFG"),
		    "load: asked for the bus, the tables declare it");
		vm.fb = MAP_FAILED;
		vm.mem64_end = 0;
		good(img);
		tally_check(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE |
		    ACPI_DEV_PCI) == 0 && bp[BP_E820_ENTRIES] == 4 &&
		    rd64(bp, BP_E820_TABLE + 60) == PCI_ECAM_BASE,
		    "load: with the bus and no pixel window, four entries");
	}

	/*
	 * No function on the bus: a read of bus 0's slots, through the bus,
	 * and of bus 1, the room past the declared ECAM, through the
	 * unclaimed path, sees all ones, and a write there vanishes.
	 */
	{
		static const uint64_t	off[] = { 0, 1ULL << 15,
			    (31ULL << 15) | 0xffc, PCI_ECAM_SIZE,
			    PCI_ECAM_ROOM - 4 };
		static struct kvm_run	run;
		struct vcpu		v;
		size_t			k;
		int			ok = 1;

		memset(&v, 0, sizeof(v));
		v.vm = &vm;
		v.run = &run;
		for (k = 0; k < sizeof(off) / sizeof(off[0]); k++) {
			memset(&run, 0, sizeof(run));
			run.exit_reason = KVM_EXIT_MMIO;
			run.mmio.phys_addr = PCI_ECAM_BASE + off[k];
			run.mmio.len = 4;
			run.mmio.is_write = 1;
			memset(run.mmio.data, 0, 4);
			ok = ok && arch_handle_exit(&v) == 0;
			run.mmio.is_write = 0;
			ok = ok && arch_handle_exit(&v) == 0 &&
			    rd32(run.mmio.data, 0) == 0xffffffffU;
		}
		tally_check(ok, "ECAM: bus 0 and bus 1 read all ones, writes "
		    "vanish: an empty bus");
	}

	/*
	 * The 64-bit window's end from KVM's leaf 0x80000008: the lesser
	 * of bits 0 to 7 and 16 to 23, bits 0 to 7 alone when 16 to 23
	 * are 0, cut at 512 GiB; nothing at 64 GiB or less.
	 */
	tally_check(pci_mem64_end(36 | 36 << 16) == 0,
	    "64-bit window: a width of 36 bits leaves none");
	tally_check(pci_mem64_end(38 | 38 << 16) == 256ULL << 30,
	    "64-bit window: 38 bits end it at 256 GiB");
	tally_check(pci_mem64_end(39 | 39 << 16) == PCI_MEM64_END,
	    "64-bit window: 39 bits end it at 512 GiB");
	tally_check(pci_mem64_end(46 | 46 << 16) == PCI_MEM64_END,
	    "64-bit window: 46 bits keep it at 512 GiB");
	tally_check(pci_mem64_end(38) == 256ULL << 30 &&
	    pci_mem64_end(36) == 0 && pci_mem64_end(46) == PCI_MEM64_END,
	    "64-bit window: bits 16 to 23 of 0, bits 0 to 7 alone");
	tally_check(pci_mem64_end(38 | 48 << 16) == 256ULL << 30 &&
	    pci_mem64_end(52 | 38 << 16) == 256ULL << 30 &&
	    pci_mem64_end(52 | 48 << 16) == PCI_MEM64_END,
	    "64-bit window: bits 16 to 23 of 48, the lesser of the two");
	tally_check(pci_mem64_end(0) == 0 &&
	    pci_mem64_end(255) == PCI_MEM64_END,
	    "64-bit window: no leaf, none; a width past 63, 512 GiB");

	good(img);
	tally_check(load(img, IMAGE_SIZE,
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "0123456789012345678901234567890123456789012345678901234567890123"
	    "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a command line longer than its slot is refused");

	return (tally_done());
}
