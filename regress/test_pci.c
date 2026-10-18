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
 * test_pci — the PCI bus's config space and BARs, on fake functions, with
 * no KVM.  The test plays the guest through pci_mmio, as an MMIO exit
 * would: the ECAM's decode of device, function and register; every
 * header offset read 1, 2 and 4 bytes wide against a model built here;
 * 3 and 8 bytes and misaligned accesses all ones, their writes dropped,
 * counted, one line said; an empty slot; function 1 hidden while
 * function 0 says it is alone; read-only ids; the command register's
 * writable bits; Interrupt Pin 0, Line kept; the ROM BAR 0; sizing of a
 * 4 KiB and a 1 MiB 32-bit BAR and of an 8 GiB 64-bit BAR through both
 * registers.  Decode: a BAR the VMM placed reaches its function once
 * decode is on; a moved BAR at its new place and not its old; a BAR
 * outside its window, across its end, between the windows, in a 64-bit
 * window the VM does not have: not decoded, counted, one line a
 * function a kind; decode off: not decoded and not counted, as the
 * guest's sizing does it; two BARs over each other, in either order of
 * writes: neither decoded, and the other decoded again once one moves
 * away or stops decoding; a BAR access of 3 or 5 bytes, or across its
 * end; the table full at 96.  And pci_add's bounds, a BAR with no
 * handler among them.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "vmm/pci.h"

#include <sys/mman.h>

#include <linux/pci_regs.h>

#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	60
#define ONES		0xffffffffU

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

/* The last BAR access a fake function served. */
static struct {
	int		n;
	void		*arg;
	int		bar;
	uint64_t	off;
	uint32_t	len;
	int		is_write;
} last;

static void
fake_io(struct vm *v, void *arg, int bar, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	(void)v;
	last.n++;
	last.arg = arg;
	last.bar = bar;
	last.off = off;
	last.len = len;
	last.is_write = is_write;
	if (!is_write)
		memset(data, 0xa5, len);
}

/* The fakes' arguments: which function a BAR access reached. */
static int	tag[PCI_FN_MAX + 1];

/* --- what the bus says, caught off stderr --- */

static int	said_fd = -1, saved_fd = -1;

static void
said_begin(void)
{
	(void)fflush(stderr);
	if ((said_fd = memfd_create("said", 0)) == -1)
		err(1, "memfd_create");
	if ((saved_fd = dup(STDERR_FILENO)) == -1 ||
	    dup2(said_fd, STDERR_FILENO) == -1)
		err(1, "dup");
}

/* The lines said since said_begin; the text into buf. */
static int
said_end(char *buf, size_t n)
{
	ssize_t	r;
	int	lines = 0;
	char	*p;

	(void)fflush(stderr);
	if (dup2(saved_fd, STDERR_FILENO) == -1)
		err(1, "dup2");
	(void)close(saved_fd);
	r = pread(said_fd, buf, n - 1, 0);
	(void)close(said_fd);
	buf[r < 0 ? 0 : r] = '\0';
	for (p = buf; (p = strchr(p, '\n')) != NULL; p++)
		lines++;
	return (lines);
}

/* --- the guest's side --- */

static uint64_t
ecam(int dev, int fn, uint32_t reg)
{
	return (PCI_ECAM_BASE | (uint64_t)dev << 15 | (uint64_t)fn << 12 |
	    reg);
}

static uint32_t
cfg_rd(int dev, int fn, uint32_t reg, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v = 0;

	memset(data, 0x5a, sizeof(data));
	if (pci_mmio(&vm, ecam(dev, fn, reg), len, data, 0) != 1)
		errx(1, "config read 0x%x not the bus's", reg);
	memcpy(&v, data, len > 4 ? 4 : len);
	return (v);
}

static void
cfg_wr(int dev, int fn, uint32_t reg, uint32_t len, uint64_t v)
{
	uint8_t	data[8];

	memcpy(data, &v, sizeof(data));
	if (pci_mmio(&vm, ecam(dev, fn, reg), len, data, 1) != 1)
		errx(1, "config write 0x%x not the bus's", reg);
}

/* A BAR access: 1 when the bus took it; the fake's answer in *v. */
static int
bar_rd(uint64_t addr, uint32_t len, uint64_t *v)
{
	uint8_t	data[8];
	int	r;

	memset(data, 0, sizeof(data));
	r = pci_mmio(&vm, addr, len, data, 0);
	*v = 0;
	memcpy(v, data, len);
	return (r);
}

/* The bus took the access at addr and the fake at arg, BAR bar, served it. */
static int
reaches(uint64_t addr, void *arg, int bar, uint64_t off)
{
	uint64_t	v;
	int		n = last.n;

	return (bar_rd(addr, 4, &v) == 1 && last.n == n + 1 &&
	    last.arg == arg && last.bar == bar && last.off == off &&
	    last.len == 4 && v == 0xa5a5a5a5U);
}

static void
setbar(int dev, int fn, int bar, uint64_t a)
{
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * bar, 4, (uint32_t)a);
}

static void
setbar64(int dev, int fn, int bar, uint64_t a)
{
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * bar, 4, (uint32_t)a);
	cfg_wr(dev, fn, PCI_BASE_ADDRESS_0 + 4 * (bar + 1), 4, a >> 32);
}

static void
decode_on(int dev, int fn, int on)
{
	cfg_wr(dev, fn, PCI_COMMAND, 2, on ? PCI_COMMAND_MEMORY : 0);
}

/* --- the fakes --- */

/*
 * A: 00:03.0, with more functions; a 4 KiB, a 1 MiB, an 8 GiB 64-bit
 * prefetchable and a 32 MiB BAR.  B: 00:03.1.  C: 00:04.0, alone.  D:
 * 00:04.1, which C hides.
 */
static struct pci_func
fake(int dev, int fn, uint16_t device, int multi, int *arg)
{
	struct pci_func	f;

	memset(&f, 0, sizeof(f));
	f.dev = (uint8_t)dev;
	f.fn = (uint8_t)fn;
	f.vendor = 0x1af4;
	f.device = device;
	f.subvendor = 0x1af4;
	f.subdevice = 0x0001;
	f.revision = 2;
	f.class = 0xff0000;
	f.multi = multi;
	f.bar[0].size = 0x1000;
	f.io = fake_io;
	f.arg = arg;
	return (f);
}

static struct pci_func
fake_a(void)
{
	struct pci_func	f;

	f = fake(3, 0, 0x10f0, 1, &tag[0]);
	f.bar[1].size = 1ULL << 20;
	f.bar[2].size = 8ULL << 30;
	f.bar[2].is64 = 1;
	f.bar[2].prefetch = 1;
	f.bar[4].size = 32ULL << 20;
	return (f);
}

/* Where pci_add puts A's BARs, in order, from each window's base. */
#define A_BAR0		PCI_MEM32_BASE
#define A_BAR1		(PCI_MEM32_BASE + (1ULL << 20))
#define A_BAR2		PCI_MEM64_BASE
#define A_BAR4		(PCI_MEM32_BASE + (16ULL << 20))
#define B_BAR0		(A_BAR4 + (32ULL << 20))
#define C_BAR0		(B_BAR0 + 0x1000)

static void
put(uint8_t *h, uint32_t off, uint32_t v, uint32_t len)
{
	memcpy(h + off, &v, len);
}

/* A's header as the spec and the design say it reads. */
static void
model_a(uint8_t *h)
{
	memset(h, 0, PCI_STD_HEADER_SIZEOF);
	put(h, PCI_VENDOR_ID, 0x1af4, 2);
	put(h, PCI_DEVICE_ID, 0x10f0, 2);
	put(h, PCI_CLASS_REVISION, 0xff000002, 4);
	h[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_MFD;
	put(h, PCI_BASE_ADDRESS_0, (uint32_t)A_BAR0, 4);
	put(h, PCI_BASE_ADDRESS_1, (uint32_t)A_BAR1, 4);
	put(h, PCI_BASE_ADDRESS_2, (uint32_t)A_BAR2 |
	    PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH, 4);
	put(h, PCI_BASE_ADDRESS_3, (uint32_t)(A_BAR2 >> 32), 4);
	put(h, PCI_BASE_ADDRESS_4, (uint32_t)A_BAR4, 4);
	put(h, PCI_SUBSYSTEM_VENDOR_ID, 0x1af4, 2);
	put(h, PCI_SUBSYSTEM_ID, 0x0001, 2);
}

static int
add4(void)
{
	struct pci_func	f;

	f = fake_a();
	if (pci_add(&vm, &f) != 0)
		return (0);
	f = fake(3, 1, 0x10f1, 0, &tag[1]);
	if (pci_add(&vm, &f) != 0)
		return (0);
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	if (pci_add(&vm, &f) != 0)
		return (0);
	f = fake(4, 1, 0x10f3, 0, &tag[3]);
	return (pci_add(&vm, &f) == 0);
}

static void
test_add(void)
{
	struct pci_func	f;
	char		buf[4096];
	int		ok = 1;

	printf("pci_add's bounds\n");
	said_begin();
	f = fake(0, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == -1;		/* 00:00.0 */
	f = fake(32, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == -1;
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	f.bar[0].size = 0x1800;
	ok = ok && pci_add(&vm, &f) == -1;		/* not a power of 2 */
	f.bar[0].size = 0x800;
	ok = ok && pci_add(&vm, &f) == -1;		/* under a page */
	f.bar[0].size = 4ULL << 30;
	ok = ok && pci_add(&vm, &f) == -1;		/* 4 GiB, 32-bit */
	f.bar[0].size = 512ULL << 30;
	f.bar[0].is64 = 1;
	ok = ok && pci_add(&vm, &f) == -1;		/* past 256 GiB */
	f.bar[0].size = 0x1000;
	f.bar[1].size = 0x1000;
	ok = ok && pci_add(&vm, &f) == -1;		/* high half taken */
	f.bar[0].size = 0;
	f.bar[1].size = 0;
	f.bar[5].size = 0x1000;
	f.bar[5].is64 = 1;
	ok = ok && pci_add(&vm, &f) == -1;		/* no high half */
	f.bar[5].is64 = 0;
	f.bar[0].size = 256ULL << 20;
	f.bar[0].is64 = 0;
	ok = ok && pci_add(&vm, &f) == -1;		/* no room, 32-bit */
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	ok = ok && pci_add(&vm, &f) == 0;
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == -1;		/* out of slot order */
	f = fake(4, 0, 0x10f0, 0, &tag[0]);
	ok = ok && pci_add(&vm, &f) == -1;		/* taken */
	f = fake(5, 0, 0x10f0, 0, &tag[0]);
	f.io = NULL;
	ok = ok && pci_add(&vm, &f) == -1;		/* a BAR, no handler */
	pci_stop();
	CHECK(ok && said_end(buf, sizeof(buf)) == 12,
	    "add: 00:00.0, a bad BAR, no handler, no room, slot order: said");

	/* A 256 MiB 64-bit BAR has no room below 4 GiB: the 64-bit window. */
	f = fake(1, 0, 0x10f0, 0, &tag[0]);
	f.bar[0].size = 256ULL << 20;
	f.bar[0].is64 = 1;
	CHECK(pci_add(&vm, &f) == 0 &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_1, 4) == PCI_MEM64_BASE >> 32 &&
	    cfg_rd(1, 0, PCI_BASE_ADDRESS_0, 4) == 0x4,
	    "add: a 64-bit BAR with no room below 4 GiB goes above 64 GiB");
	pci_stop();
	vm.mem64_end = 0;
	said_begin();
	CHECK(pci_add(&vm, &f) == -1 && said_end(buf, sizeof(buf)) == 1,
	    "add: and with no 64-bit window, no room, refused");
	vm.mem64_end = PCI_MEM64_END;
	pci_stop();
}

static void
test_config(void)
{
	static const uint32_t	bad[][2] = {
		{ 0, 3 }, { 0, 8 }, { 1, 2 }, { 2, 4 }, { 3, 2 }, { 5, 4 },
		{ 0xfff, 2 }, { 0xffe, 4 }, { PCI_COMMAND, 3 },
		{ PCI_COMMAND + 1, 2 }, { PCI_LATENCY_TIMER, 4 },
		{ PCI_INTERRUPT_LINE, 8 } };
	uint8_t		h[PCI_STD_HEADER_SIZEOF];
	uint32_t	reg, len, v;
	char		buf[4096];
	size_t		k;
	int		ok;

	printf("config space\n");
	CHECK(add4(), "config: four fakes added");
	model_a(h);

	CHECK(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 1, PCI_VENDOR_ID, 4) == 0x10f11af4 &&
	    cfg_rd(4, 0, PCI_VENDOR_ID, 4) == 0x10f21af4 &&
	    cfg_rd(3, 0, PCI_DEVICE_ID, 2) == 0x10f0 &&
	    cfg_rd(3, 0, PCI_CLASS_DEVICE + 1, 1) == 0xff,
	    "ECAM: device, function and register decoded");
	{
		uint8_t	data[4];

		CHECK(pci_mmio(&vm, PCI_ECAM_BASE + PCI_ECAM_SIZE, 4, data,
		    0) == 0 && pci_mmio(&vm, PCI_ECAM_BASE - 4, 4, data,
		    0) == 0, "ECAM: bus 1 and below it are not the bus's");
	}

	ok = 1;
	for (len = 1; len <= 4; len *= 2)
		for (reg = 0; reg < PCI_STD_HEADER_SIZEOF; reg += len) {
			v = 0;
			memcpy(&v, h + reg, len);
			if (cfg_rd(3, 0, reg, len) != v) {
				printf("    0x%02x/%u: 0x%x, not 0x%x\n", reg,
				    len, cfg_rd(3, 0, reg, len), v);
				ok = 0;
			}
		}
	CHECK(ok, "header: every offset at 1, 2 and 4 bytes as the model");
	CHECK(cfg_rd(3, 0, PCI_STD_HEADER_SIZEOF, 4) == 0 &&
	    cfg_rd(3, 0, 0x100, 4) == 0 && cfg_rd(3, 0, 0xffc, 4) == 0,
	    "config: past the header, and the extended space, read 0");

	said_begin();
	ok = 1;
	for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
		uint8_t	data[8];

		memset(data, 0xff, sizeof(data));
		ok = ok && pci_mmio(&vm, ecam(3, 0, bad[k][0]), bad[k][1],
		    data, 1) == 1;
		memset(data, 0, sizeof(data));
		ok = ok && pci_mmio(&vm, ecam(3, 0, bad[k][0]), bad[k][1],
		    data, 0) == 1;
		for (len = 0; len < bad[k][1]; len++)
			ok = ok && data[len] == 0xff;
	}
	CHECK(ok && said_end(buf, sizeof(buf)) == 1,
	    "config: 3 and 8 bytes and misaligned read all ones, one line");
	CHECK(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 0, PCI_COMMAND, 2) == 0 &&
	    cfg_rd(3, 0, PCI_LATENCY_TIMER, 1) == 0 &&
	    cfg_rd(3, 0, PCI_INTERRUPT_LINE, 1) == 0,
	    "config: and their writes dropped");

	cfg_wr(5, 0, PCI_COMMAND, 2, 0xffff);
	CHECK(cfg_rd(5, 0, PCI_VENDOR_ID, 4) == ONES &&
	    cfg_rd(5, 0, PCI_COMMAND, 2) == 0xffff &&
	    cfg_rd(31, 7, 0xffc, 4) == ONES,
	    "config: an empty slot reads all ones, its writes vanish");
	CHECK(cfg_rd(4, 1, PCI_VENDOR_ID, 4) == ONES &&
	    cfg_rd(4, 0, PCI_HEADER_TYPE, 1) == 0 &&
	    cfg_rd(3, 0, PCI_HEADER_TYPE, 1) == PCI_HEADER_TYPE_MFD,
	    "config: function 1 hidden while function 0 is alone");
	cfg_wr(3, 0, PCI_HEADER_TYPE, 1, 0);
	cfg_wr(4, 0, PCI_HEADER_TYPE, 1, PCI_HEADER_TYPE_MFD);
	CHECK(cfg_rd(3, 1, PCI_VENDOR_ID, 2) == 0x1af4 &&
	    cfg_rd(4, 1, PCI_VENDOR_ID, 4) == ONES,
	    "config: the multifunction bit is not the guest's");

	cfg_wr(3, 0, PCI_VENDOR_ID, 4, ONES);
	cfg_wr(3, 0, PCI_CLASS_REVISION, 4, ONES);
	cfg_wr(3, 0, PCI_SUBSYSTEM_VENDOR_ID, 4, ONES);
	cfg_wr(3, 0, PCI_STATUS, 2, 0xffff);
	CHECK(cfg_rd(3, 0, PCI_VENDOR_ID, 4) == 0x10f01af4 &&
	    cfg_rd(3, 0, PCI_CLASS_REVISION, 4) == 0xff000002 &&
	    cfg_rd(3, 0, PCI_SUBSYSTEM_VENDOR_ID, 4) == 0x00011af4 &&
	    cfg_rd(3, 0, PCI_STATUS, 2) == 0,
	    "config: ids, class, revision, subsystem and status read-only");

	cfg_wr(3, 0, PCI_COMMAND, 2, 0xffff);
	CHECK(cfg_rd(3, 0, PCI_COMMAND, 2) == (PCI_COMMAND_MEMORY |
	    PCI_COMMAND_MASTER | PCI_COMMAND_INTX_DISABLE),
	    "config: command: memory, bus master and INTx disable alone");
	cfg_wr(3, 0, PCI_COMMAND, 2, 0);
	CHECK(cfg_rd(3, 0, PCI_COMMAND, 2) == 0, "config: and cleared again");

	cfg_wr(3, 0, PCI_INTERRUPT_LINE, 2, 0xffff);
	CHECK(cfg_rd(3, 0, PCI_INTERRUPT_LINE, 2) == 0x00ff,
	    "config: Interrupt Line kept, Interrupt Pin 0");
	cfg_wr(3, 0, PCI_CACHE_LINE_SIZE, 2, 0x4010);
	CHECK(cfg_rd(3, 0, PCI_CACHE_LINE_SIZE, 2) == 0x4010,
	    "config: cache line size and latency timer kept");
	cfg_wr(3, 0, PCI_ROM_ADDRESS, 4, ONES);
	cfg_wr(3, 0, PCI_CAPABILITY_LIST, 1, 0xff);
	CHECK(cfg_rd(3, 0, PCI_ROM_ADDRESS, 4) == 0 &&
	    cfg_rd(3, 0, PCI_CAPABILITY_LIST, 1) == 0,
	    "config: the ROM BAR and the capability pointer read 0");

	cfg_wr(3, 0, PCI_BASE_ADDRESS_0, 4, ONES);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_1, 4, ONES);
	CHECK(cfg_rd(3, 0, PCI_BASE_ADDRESS_0, 4) == 0xfffff000 &&
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_1, 4) == 0xfff00000,
	    "sizing: a 4 KiB and a 1 MiB 32-bit BAR");
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2, 4, ONES);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_3, 4, ONES);
	CHECK(cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4) ==
	    (PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) &&
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_3, 4) == 0xfffffffe,
	    "sizing: an 8 GiB 64-bit BAR through both registers");
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2, 2, 0x5678);
	cfg_wr(3, 0, PCI_BASE_ADDRESS_2 + 2, 1, 0x34);
	CHECK(cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4) ==
	    (PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH),
	    "sizing: its low register's address bits stay 0, any width");
	setbar(3, 0, 0, A_BAR0);
	setbar(3, 0, 1, A_BAR1);
	setbar64(3, 0, 2, A_BAR2);
	model_a(h);
	CHECK(memcmp(h + PCI_BASE_ADDRESS_0, (uint32_t[]){
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_0, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_1, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_2, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_3, 4),
	    cfg_rd(3, 0, PCI_BASE_ADDRESS_4, 4) }, 20) == 0,
	    "sizing: the placement written back reads as placed");

	said_begin();
	pci_stop();
	CHECK(said_end(buf, sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 24 config accesses refused in all") != NULL,
	    "config: the refused accesses counted, said at the end");
}

static void
test_decode(void)
{
	struct pci_func	f;
	uint64_t	v;
	char		buf[4096];
	int		n;

	printf("decode\n");
	f = fake_a();
	CHECK(pci_add(&vm, &f) == 0, "decode: A added");
	CHECK(bar_rd(A_BAR0, 4, &v) == 0 && bar_rd(A_BAR2, 4, &v) == 0,
	    "decode: placed, decode off: not the bus's");
	decode_on(3, 0, 1);
	CHECK(reaches(A_BAR0 + 0x10, &tag[0], 0, 0x10) &&
	    reaches(A_BAR1 + 0xffffc, &tag[0], 1, 0xffffc) &&
	    reaches(A_BAR2 + (8ULL << 30) - 4, &tag[0], 2,
	    (8ULL << 30) - 4) && reaches(A_BAR4, &tag[0], 4, 0),
	    "decode: on, each placed BAR reaches A at its offset");
	{
		uint8_t	data[8];

		n = last.n;
		memset(data, 0x11, sizeof(data));
		CHECK(pci_mmio(&vm, A_BAR0 + 8, 8, data, 1) == 1 &&
		    last.n == n + 1 && last.is_write && last.len == 8 &&
		    last.off == 8, "decode: an 8-byte write reaches it whole");
	}

	setbar(3, 0, 0, 0xe5000000);
	CHECK(bar_rd(A_BAR0, 4, &v) == 0 &&
	    reaches(0xe5000000 + 4, &tag[0], 0, 4),
	    "decode: moved, at its new place and not its old");
	setbar(3, 0, 0, A_BAR0);

	said_begin();
	n = last.n;
	CHECK(bar_rd(A_BAR0 + 0xffc, 8, &v) == 1 && v == ~0ULL &&
	    last.n == n, "decode: an access across a BAR's end, all ones");
	{
		uint8_t	data[8];

		memset(data, 0x11, sizeof(data));
		CHECK(bar_rd(A_BAR0 + 0x10, 3, &v) == 1 && v == 0xffffff &&
		    pci_mmio(&vm, A_BAR0 + 0x20, 5, data, 1) == 1 &&
		    last.n == n, "decode: 3 and 5 bytes inside it, all ones, "
		    "the function not reached");
	}
	CHECK(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xe1000000 accessed at a bad width or "
	    "across its end") != NULL, "decode: one line for both");

	said_begin();
	setbar(3, 0, 0, VCON_MMIO_BASE);
	CHECK(bar_rd(VCON_MMIO_BASE, 4, &v) == 0,
	    "window: a BAR below the 32-bit window not decoded");
	setbar(3, 0, 4, 0xfe000000);
	CHECK(bar_rd(0xfe000000, 4, &v) == 0 && bar_rd(A_BAR4, 4, &v) == 0,
	    "window: a BAR across the 32-bit window's end not decoded");
	setbar64(3, 0, 2, VGPU_HV_BASE);
	CHECK(bar_rd(VGPU_HV_BASE, 4, &v) == 0,
	    "window: a 64-bit BAR between the windows not decoded");
	setbar64(3, 0, 2, PCI_MEM64_END);
	CHECK(bar_rd(PCI_MEM64_END, 4, &v) == 0,
	    "window: a 64-bit BAR past the 64-bit window not decoded");
	CHECK(said_end(buf, sizeof(buf)) == 1 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xd0000000 not decoded: outside its "
	    "window") != NULL, "window: one line for the function");

	setbar(3, 0, 0, A_BAR0);
	setbar(3, 0, 4, A_BAR4);
	setbar64(3, 0, 2, A_BAR2);
	CHECK(reaches(A_BAR0, &tag[0], 0, 0) && reaches(A_BAR4, &tag[0], 4,
	    0) && reaches(A_BAR2, &tag[0], 2, 0),
	    "window: put back, decoded again");
	vm.mem64_end = 0;
	setbar64(3, 0, 2, A_BAR2);
	CHECK(bar_rd(A_BAR2, 4, &v) == 0 && reaches(A_BAR0, &tag[0], 0, 0),
	    "window: a VM with no 64-bit window decodes no BAR there");
	vm.mem64_end = PCI_MEM64_END;
	setbar64(3, 0, 2, A_BAR2);
	CHECK(reaches(A_BAR2, &tag[0], 2, 0), "window: and with it, again");

	decode_on(3, 0, 0);
	setbar(3, 0, 0, VCON_MMIO_BASE);
	setbar(3, 0, 0, ONES);
	CHECK(bar_rd(A_BAR0, 4, &v) == 0 && bar_rd(A_BAR1, 4, &v) == 0,
	    "decode off: nothing decoded");

	/*
	 * Seven: the access across the end, the two of a bad width, BAR 0,
	 * BAR 4, BAR 2 between the windows and in none; past the window it
	 * was refused already.
	 */
	said_begin();
	pci_stop();
	CHECK(said_end(buf, sizeof(buf)) == 1 &&
	    strstr(buf, "pci: 00:03.0: 7 refused in all") != NULL,
	    "decode: each refusal counted once, none with decode off");
}

static void
test_overlap(void)
{
	struct pci_func	f;
	uint64_t	v;
	char		buf[4096];

	printf("overlap\n");
	f = fake(3, 0, 0x10f0, 0, &tag[0]);
	CHECK(pci_add(&vm, &f) == 0, "overlap: A added");
	f = fake(4, 0, 0x10f2, 0, &tag[2]);
	CHECK(pci_add(&vm, &f) == 0, "overlap: C added");
	decode_on(3, 0, 1);
	decode_on(4, 0, 1);
	CHECK(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: apart, both decoded");

	said_begin();
	setbar(3, 0, 0, PCI_MEM32_BASE + 0x1000);
	CHECK(bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0 &&
	    bar_rd(PCI_MEM32_BASE, 4, &v) == 0,
	    "overlap: A moved over C: neither decoded");
	setbar(3, 0, 0, PCI_MEM32_BASE);
	CHECK(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: A moved away: both decoded again");
	setbar(4, 0, 0, PCI_MEM32_BASE);
	CHECK(bar_rd(PCI_MEM32_BASE, 4, &v) == 0 &&
	    bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0,
	    "overlap: C moved over A, the other order: neither decoded");
	setbar(4, 0, 0, PCI_MEM32_BASE + 0x1000);
	CHECK(reaches(PCI_MEM32_BASE, &tag[0], 0, 0) &&
	    reaches(PCI_MEM32_BASE + 0x1000, &tag[2], 0, 0),
	    "overlap: C moved away: both decoded again");
	setbar(3, 0, 0, PCI_MEM32_BASE + 0x1000);
	CHECK(bar_rd(PCI_MEM32_BASE + 0x1000, 4, &v) == 0,
	    "overlap: over each other again: neither");
	decode_on(4, 0, 0);
	CHECK(reaches(PCI_MEM32_BASE + 0x1000, &tag[0], 0, 0),
	    "overlap: C stops decoding: A decoded where C was");
	CHECK(said_end(buf, sizeof(buf)) == 2 && strstr(buf,
	    "pci: 00:03.0: BAR 0 at 0xe1001000 not decoded: over another") !=
	    NULL && strstr(buf, "pci: 00:04.0: BAR 0 at 0xe1001000 not "
	    "decoded: over another") != NULL,
	    "overlap: one line a function");

	said_begin();
	pci_stop();
	CHECK(said_end(buf, sizeof(buf)) == 2 &&
	    strstr(buf, "pci: 00:03.0: 3 refused in all") != NULL &&
	    strstr(buf, "pci: 00:04.0: 3 refused in all") != NULL,
	    "overlap: each counted");
}

static void
test_full(void)
{
	struct pci_func	f;
	char		buf[4096];
	int		i, j, ok = 1;

	printf("the table full\n");
	for (i = 0; i < PCI_FN_MAX; i++) {
		f = fake(i + 1, 0, 0x10f0, 0, &tag[i]);
		for (j = 0; j < PCI_BAR_MAX; j++)
			f.bar[j].size = 0x1000;
		ok = ok && pci_add(&vm, &f) == 0;
	}
	CHECK(ok, "full: 16 functions of 6 BARs added");
	said_begin();
	f = fake(PCI_FN_MAX + 1, 0, 0x10f0, 0, &tag[PCI_FN_MAX]);
	CHECK(pci_add(&vm, &f) == -1 && said_end(buf, sizeof(buf)) == 1,
	    "full: a 17th refused");
	for (i = 0; i < PCI_FN_MAX; i++)
		decode_on(i + 1, 0, 1);
	for (i = 0; i < PCI_FN_MAX; i++)
		for (j = 0; j < PCI_BAR_MAX; j++)
			ok = ok && reaches(PCI_MEM32_BASE +
			    (uint64_t)(i * PCI_BAR_MAX + j) * 0x1000 + 0x40,
			    &tag[i], j, 0x40);
	CHECK(ok, "full: all 96 BARs decoded, each reaching its own");
	pci_stop();
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

int
main(void)
{
	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);
	vm.mem64_end = PCI_MEM64_END;

	test_add();
	test_config();
	test_decode();
	test_overlap();
	test_full();

	printf("--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed == tests_run ? 0 : 1);
}
