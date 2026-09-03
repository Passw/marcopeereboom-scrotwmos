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
 * has, and one that is right, whose header, payload and command line
 * must land where the guest kernel will look for them.  The day the
 * loader takes the host's own vmlinuz these are the checks between
 * a file and the guest's memory.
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

/* A file of the given bytes; the path is the caller's to unlink. */
static void
image(char *path, const uint8_t *img, size_t len)
{
	int	fd;

	strcpy(path, "/tmp/vmm-load-XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	if (write(fd, img, len) != (ssize_t)len)
		err(1, "write image");
	(void)close(fd);
}

/*
 * A minimal image the loader must take: header right, one setup
 * sector, an initrd allowed anywhere below 2G, an unpack size of 8M.
 */
static void
good(uint8_t *img)
{
	memset(img, 0, IMAGE_SIZE);
	img[SH_SETUP_SECTS] = SETUP_SECTS;
	wr16(img, SH_BOOT_FLAG, SH_BOOT_MAGIC);
	wr32(img, SH_HEADER, SH_HEADER_MAGIC);
	wr16(img, SH_VERSION, SH_MIN_VERSION);
	wr32(img, SH_INITRD_MAX, 0x7fffffff);
	wr32(img, SH_INIT_SIZE, 8 << 20);
	memset(img + (SETUP_SECTS + 1) * 512, 0x90,
	    IMAGE_SIZE - (SETUP_SECTS + 1) * 512);	/* the payload: nops */
}

static int
load(const uint8_t *img, size_t len, const char *cmdline)
{
	char	path[64];
	int	rv;

	image(path, img, len);
	memset(vm.ram, 0, 2 << 20);
	rv = arch_load_kernel(&vm, path, NULL, cmdline, ACPI_DEV_CONSOLE);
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

int
main(void)
{
	static uint8_t	img[IMAGE_SIZE];
	const uint8_t	*bp, *cmd, *payload;

	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);

	vm.ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (vm.ram == MAP_FAILED)
		err(1, "mmap ram");
	vm.ram_size = RAM_SIZE;
	vm.fb = MAP_FAILED;	/* no pixel window: two e820 entries */

	fprintf(stderr, "--- test_vmm_load ---\n");

	CHECK(arch_load_kernel(&vm, "/nonexistent/bzImage", NULL, "x",
	    ACPI_DEV_CONSOLE) == -1,
	    "load: a file that does not exist is refused");

	good(img);
	CHECK(load(img, SH_END - 1, "x") == -1,
	    "load: a file too short to hold the setup header is refused");

	good(img);
	wr16(img, SH_BOOT_FLAG, 0x1234);
	CHECK(load(img, IMAGE_SIZE, "x") == -1,
	    "load: a wrong boot flag is refused");

	good(img);
	wr32(img, SH_HEADER, 0x11223344);
	CHECK(load(img, IMAGE_SIZE, "x") == -1,
	    "load: a wrong header magic is refused");

	good(img);
	wr16(img, SH_VERSION, SH_MIN_VERSION - 1);
	CHECK(load(img, IMAGE_SIZE, "x") == -1,
	    "load: a boot protocol older than we speak is refused");

	good(img);
	img[SH_SETUP_SECTS] = 200;	/* 102912 setup bytes in a 4096-byte file */
	CHECK(load(img, IMAGE_SIZE, "x") == -1,
	    "load: a setup that claims more sectors than the file has is refused");

	good(img);
	CHECK(load(img, IMAGE_SIZE, "console=ttyS0 quiet") == 0,
	    "load: the minimal image is taken");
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

	/* An initrd lands at the top of RAM, page-aligned, and is named. */
	good(img);
	CHECK(load_rd(img, IMAGE_SIZE, 100000) == 0,
	    "load: the image with an initrd is taken");
	CHECK(rd32(bp, SH_RAMDISK_SZ) == 100000 &&
	    rd32(bp, SH_RAMDISK) == ((RAM_SIZE - 100000) & ~0xfffULL) &&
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
	    "x") == -1,
	    "load: a command line longer than its slot is refused");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
