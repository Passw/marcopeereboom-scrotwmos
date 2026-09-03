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
 * The loader parses a file and writes guest RAM; neither needs a
 * hypervisor.  Guest RAM is an anonymous mapping, the images are
 * built here: too short to hold a header, wrong magic, a boot
 * protocol too old, a setup that claims more sectors than the file
 * has, a payload shorter than the header says, a file larger than
 * the guest's RAM, and one that is right, whose header, payload and
 * command line must land where the guest kernel will look for them,
 * whose initrd must sit above where the kernel unpacks — measured
 * from its run address, not its load address — and whose DSDT
 * declares the devices asked for.  The loader takes the host's own
 * vmlinuz; these are the checks between a file and the guest's
 * memory.
 */

#include "vmm/vmm.h"
#include "vmm/acpi.h"
#include "vmm/bzimage.h"

#include <sys/mman.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(64ULL << 20)
#define IMAGE_SIZE	4096		/* one setup sector, then payload */
#define SETUP_SECTS	1
#define WATCHDOG_S	20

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

/* A file of the given bytes; the path is the caller's to unlink. */
static void
image(char *path, const uint8_t *img, size_t len)
{
	int	fd;

	snprintf(path, 64, "/tmp/vmm-load-XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	if (write(fd, img, len) != (ssize_t)len)
		err(1, "write image");
	(void)close(fd);
}

/* A sparse file of the given length, holding nothing. */
static void
hole(char *path, off_t len)
{
	int	fd;

	snprintf(path, 64, "/tmp/vmm-hole-XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	if (ftruncate(fd, len) != 0)
		err(1, "ftruncate");
	(void)close(fd);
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
	wr32(img, SH_SYSSIZE, (IMAGE_SIZE - (SETUP_SECTS + 1) * 512) / 16);
	wr16(img, SH_BOOT_FLAG, SH_BOOT_MAGIC);
	wr32(img, SH_HEADER, SH_HEADER_MAGIC);
	wr16(img, SH_VERSION, SH_MIN_VERSION);
	wr32(img, SH_INITRD_MAX, 0x7fffffff);
	wr64(img, SH_PREF_ADDRESS, KERNEL_GPA);
	wr32(img, SH_INIT_SIZE, 8 << 20);
	/* The payload: nops. */
	memset(img + (SETUP_SECTS + 1) * 512, 0x90,
	    IMAGE_SIZE - (SETUP_SECTS + 1) * 512);
}

static int
load(const uint8_t *img, size_t len, const char *cmdline, unsigned devs)
{
	char	path[64];
	int	rv;

	image(path, img, len);
	memset(vm.ram, 0, 2 << 20);
	rv = arch_load_kernel(&vm, path, NULL, cmdline, devs);
	unlink(path);
	return (rv);
}

/* The same, with an initrd of rd_len bytes of 0xa5. */
static int
load_rd(const uint8_t *img, size_t len, size_t rd_len)
{
	char	path[64], rdpath[64];
	uint8_t	*rd;
	int	rv;

	rd = malloc(rd_len);
	if (rd == NULL)
		err(1, "malloc");
	memset(rd, 0xa5, rd_len);
	image(path, img, len);
	image(rdpath, rd, rd_len);
	free(rd);
	memset(vm.ram, 0, 2 << 20);
	rv = arch_load_kernel(&vm, path, rdpath, "x", ACPI_DEV_CONSOLE);
	unlink(path);
	unlink(rdpath);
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

int
main(void)
{
	static uint8_t	img[IMAGE_SIZE];
	const uint8_t	*bp, *cmd, *payload;
	char		 big[64], path[64];

	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);

	vm.ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (vm.ram == MAP_FAILED)
		err(1, "mmap ram");
	vm.ram_size = RAM_SIZE;
	vm.fb = MAP_FAILED;	/* no pixel window: three e820 entries */

	fprintf(stderr, "--- test_vmm_load ---\n");

	CHECK(arch_load_kernel(&vm, "/nonexistent/bzImage", NULL, "x",
	    ACPI_DEV_CONSOLE) == -1,
	    "load: a file that does not exist is refused");

	good(img);
	CHECK(load(img, SH_END - 1, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a file too short to hold the setup header is refused");

	hole(big, (off_t)RAM_SIZE + 1);
	CHECK(arch_load_kernel(&vm, big, NULL, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a kernel file larger than RAM is refused before it is read");

	good(img);
	wr16(img, SH_BOOT_FLAG, 0x1234);
	CHECK(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a wrong boot flag is refused");

	good(img);
	wr32(img, SH_HEADER, 0x11223344);
	CHECK(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a wrong header magic is refused");

	good(img);
	wr16(img, SH_VERSION, SH_MIN_VERSION - 1);
	CHECK(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a boot protocol older than we speak is refused");

	/* 102912 setup bytes in a 4096-byte file. */
	good(img);
	img[SH_SETUP_SECTS] = 200;
	CHECK(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a setup claiming more sectors than the file has is refused");

	/* The header says 3072 bytes of payload; the file has 2560. */
	good(img);
	CHECK(load(img, IMAGE_SIZE - 512, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: a payload shorter than its header says is refused");

	good(img);
	CHECK(load(img, IMAGE_SIZE, "console=ttyS0 quiet",
	    ACPI_DEV_CONSOLE) == 0, "load: the minimal image is taken");
	bp = vm.ram + BOOT_PARAMS_GPA;
	cmd = vm.ram + CMDLINE_GPA;
	payload = vm.ram + KERNEL_GPA;
	CHECK(rd16(bp, SH_BOOT_FLAG) == SH_BOOT_MAGIC &&
	    rd32(bp, SH_HEADER) == SH_HEADER_MAGIC &&
	    rd16(bp, SH_VERSION) == SH_MIN_VERSION,
	    "load: the setup header is copied into the zero page");
	CHECK(bp[SH_TYPE_LOADER] == 0xff && (bp[SH_LOADFLAGS] & 0x80) != 0 &&
	    rd32(bp, SH_CMDLINE_PTR) == (uint32_t)CMDLINE_GPA &&
	    rd32(bp, SH_RAMDISK) == 0 && rd32(bp, SH_RAMDISK_SZ) == 0,
	    "load: the loader's own header fields are set");
	CHECK(strcmp((const char *)cmd, "console=ttyS0 quiet") == 0,
	    "load: the command line is where the header points");
	CHECK(payload[0] == 0x90 &&
	    payload[IMAGE_SIZE - (SETUP_SECTS + 1) * 512 - 1] == 0x90 &&
	    payload[IMAGE_SIZE - (SETUP_SECTS + 1) * 512] == 0,
	    "load: the payload lands at 1M, exactly as long as it is");
	CHECK(bp[BP_E820_ENTRIES] == 3,
	    "load: three e820 entries without a pixel window");
	CHECK(rd64(bp, BP_ACPI_RSDP) == ACPI_GPA &&
	    memcmp(vm.ram + ACPI_GPA, "RSD PTR ", 8) == 0 &&
	    rd64(bp, BP_E820_TABLE + 20) == ACPI_GPA &&
	    rd32(bp, BP_E820_TABLE + 36) == E820_ACPI,
	    "load: the RSDP is where the zero page says, in ACPI-typed memory");
	CHECK(rd32(bp, SH_RAMDISK) == 0 && rd32(bp, SH_RAMDISK_SZ) == 0,
	    "load: no initrd means none");
	CHECK(in_tables("VR00") && !in_tables("VR01"),
	    "load: the DSDT declares the console and not the disk, as asked");
	good(img);
	CHECK(load(img, IMAGE_SIZE, "x", ACPI_DEV_CONSOLE | ACPI_DEV_DISK) == 0
	    && in_tables("VR00") && in_tables("VR01"),
	    "load: asked for both, the DSDT declares both");

	/* An initrd lands at the top of RAM, page-aligned, and is named. */
	good(img);
	CHECK(load_rd(img, IMAGE_SIZE, 100000) == 0,
	    "load: the image with an initrd is taken");
	CHECK(rd32(bp, SH_RAMDISK_SZ) == 100000 &&
	    rd32(bp, SH_RAMDISK) == ((RAM_SIZE - 100000) & GPA_PAGE_MASK) &&
	    vm.ram[rd32(bp, SH_RAMDISK)] == 0xa5 &&
	    vm.ram[rd32(bp, SH_RAMDISK) + 99999] == 0xa5,
	    "load: the initrd is at the top of RAM, page-aligned, whole");

	/* One that does not fit: the kernel's init_size reaches it. */
	good(img);
	wr32(img, SH_INIT_SIZE, (uint32_t)RAM_SIZE);
	CHECK(load_rd(img, IMAGE_SIZE, 4096) == -1,
	    "load: an initrd the kernel would unpack over is refused");
	good(img);
	wr32(img, SH_INITRD_MAX, (uint32_t)(RAM_SIZE / 2));
	CHECK(load_rd(img, IMAGE_SIZE, 4096) == -1,
	    "load: an initrd above where the kernel allows is refused");

	/*
	 * The unpack area is measured from the run address.  Not
	 * relocatable, preferring 48M, needing 8M: it ends at 56M, and an
	 * initrd of 9M lands at 55M, inside it — measured from the load
	 * address it would end at 9M and the initrd would be accepted.
	 */
	good(img);
	wr64(img, SH_PREF_ADDRESS, 48 << 20);
	CHECK(load_rd(img, IMAGE_SIZE, 9 << 20) == -1,
	    "load: an initrd inside the unpack area of a kernel run at its "
	    "preferred address is refused");
	CHECK(load_rd(img, IMAGE_SIZE, 7 << 20) == 0 &&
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
	CHECK(load_rd(img, IMAGE_SIZE, 9 << 20) == -1,
	    "load: a relocatable kernel unpacks from its aligned run address, "
	    "and an initrd there is refused");
	CHECK(load_rd(img, IMAGE_SIZE, 7 << 20) == 0,
	    "load: one above the aligned area is taken");

	/* An initrd larger than RAM: refused before a byte is read. */
	good(img);
	hole(big, (off_t)RAM_SIZE + 1);
	image(path, img, IMAGE_SIZE);
	CHECK(arch_load_kernel(&vm, path, big, "x", ACPI_DEV_CONSOLE) == -1,
	    "load: an initrd larger than RAM is refused before it is read");
	unlink(path);
	unlink(big);

	good(img);
	CHECK(load(img, IMAGE_SIZE,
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

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
