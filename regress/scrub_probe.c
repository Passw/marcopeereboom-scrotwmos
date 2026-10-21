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
 * scrub_probe -- the GPU scrub's first measure ("The
 * measure"): whether the CPU alone, with no GSP, can turn BAR1's
 * translation on and reach VRAM through it, and PRAMIN's rate.
 * Root, on the host, on a held Ada (driver_override pci-stub, power on);
 * regress/scrub_probe.sh holds it, runs this and gives it back.
 *
 * It reaches the card as swm-scrub does (bin/swm-scrub/io.c: the
 * function's enable, resource0 uncached, resource1_wc), with the
 * backend's registers (ada_regs.h).  -r resets the function first
 * (its sysfs reset), as the monitor's FLR comes before a scrub, and
 * waits for the card's devinit as the backend does.  In order: the
 * state as found; BAR1 at offset 0 with translation off;
 * region T's instance block and tables with 64 2 MiB pages, BAR1
 * offset n * 2 MiB to VRAM n * 2 MiB from n = 1; the bind, 0xb80f40
 * and 0xb80f50 read back; a word through PRAMIN read through BAR1, and
 * a line through BAR1 read through PRAMIN, each after the hub flush and
 * the L2's flush and invalidate, timed; BAR1's write and MOVNTDQA
 * read rate from the host over 128 MiB; BAR1 off; PRAMIN's write and
 * read rate over 64 MiB.  One "name value" line each; the exit is 0 when
 * BAR1 reached VRAM both ways, 1 when it did not, 2 on a fault of the
 * probe.
 */

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bin/swm-scrub/ada_regs.h"
#include "bin/swm-scrub/scrub.h"

#define DEV_DIR		"/sys/bus/pci/devices/0000:01:00.0"
#define RATE_LEN	(64 * MIB)	/* PRAMIN's rate, above region T */
#define RATE_AT		(4 * MIB)
#define MAP_PAGES	64		/* BAR1 2 MiB to 130 MiB: below the lock */
#define DEVINIT_PROBE_MS	10000		/* past ada.c's DEVINIT_MS, to see it */

static struct scrub_io	io;
static uint64_t		win = ~0ULL;

static uint32_t
rd(uint32_t r)
{
	return (io.rd(io.arg, r));
}

static void
wr(uint32_t r, uint32_t v)
{
	io.wr(io.arg, r, v);
}

static uint64_t
usec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

/* Wait for r's bits in mask to clear: the time in µs, or -1 at 2 s. */
static long
wait_clear(uint32_t r, uint32_t mask)
{
	uint64_t	t0 = usec();

	while ((rd(r) & mask) != 0)
		if (usec() - t0 > WAIT_MS * 1000ULL)
			return (-1);
	return ((long)(usec() - t0));
}

static void
pramin_wr32(uint64_t va, uint32_t v)
{
	uint64_t	base = va & ~(MIB - 1);

	if (win != base) {
		wr(R_WINDOW, (uint32_t)(base >> 16));
		win = base;
	}
	wr(R_PRAMIN + (uint32_t)(va & (MIB - 1)), v);
}

static uint32_t
pramin_rd32(uint64_t va)
{
	uint64_t	base = va & ~(MIB - 1);

	if (win != base) {
		wr(R_WINDOW, (uint32_t)(base >> 16));
		win = base;
	}
	return (rd(R_PRAMIN + (uint32_t)(va & (MIB - 1))));
}

static void
pramin_wr64(uint64_t va, uint64_t v)
{
	pramin_wr32(va, (uint32_t)v);
	pramin_wr32(va + 4, (uint32_t)(v >> 32));
}

static uint64_t
pramin_rd64(uint64_t va)
{
	uint64_t	lo = pramin_rd32(va);

	return (lo | (uint64_t)pramin_rd32(va + 4) << 32);
}

/* A 4 KiB table of region T zeroed. */
static void
table_zero(uint64_t off)
{
	uint64_t	i;

	for (i = 0; i < 0x1000; i += 4)
		pramin_wr32(off + i, 0);
}

/*
 * Region T as ada.c's tables() writes it, for MAP_PAGES 2 MiB pages:
 * BAR1 offset n * PAGE to VRAM n * PAGE, n from 1, above region T.  The
 * instance block's root and limit, the 64 subcontexts and the valid
 * mask, as gv100_vmm_join.
 */
static void
tables(uint64_t bar1)
{
	uint64_t	root = T_PD3 | ROOT_VER2 | ROOT_BIG64K, i;

	table_zero(T_INST);
	pramin_wr64(T_INST + 0x200, root);
	pramin_wr64(T_INST + 0x208, bar1 - 1);
	pramin_wr64(T_INST + 0x2a0, root);
	for (i = 1; i < 64; i++) {
		pramin_wr32(T_INST + 0x2a0 + i * 0x10, 1);
		pramin_wr32(T_INST + 0x2a4 + i * 0x10, 1);
	}
	pramin_wr32(T_INST + 0x298, 1);
	table_zero(T_PD3);
	pramin_wr64(T_PD3, (T_PD2 >> 4) | PDE_VRAM);
	table_zero(T_PD2);
	pramin_wr64(T_PD2, (T_PD1 >> 4) | PDE_VRAM);
	table_zero(T_PD1);
	pramin_wr64(T_PD1, (T_PD0 >> 4) | PDE_VRAM);
	table_zero(T_PD0);
	for (i = 1; i <= MAP_PAGES; i++)
		pramin_wr64(T_PD0 + i * 16, ((i * PAGE) >> 4) | PTE_VALID);
}

/* The hub flushed, the L2 flushed and dropped: each wait said, in µs. */
static int
flush(const char *at)
{
	long	h, f = -1, v = -1;

	wr(R_HUB_FLUSH, 1);
	h = wait_clear(R_HUB_FLUSH, 0x2);
	if (h >= 0) {
		wr(R_L2_FLUSH, 1);
		f = wait_clear(R_L2_FLUSH, 0x3);
	}
	if (f >= 0) {
		wr(R_L2_INVALIDATE, 1);
		v = wait_clear(R_L2_INVALIDATE, 0x3);
	}
	printf("%s_hub_flush_us %ld\n%s_l2_flush_us %ld\n"
	    "%s_l2_invalidate_us %ld\n", at, h, at, f, at, v);
	return (h < 0 || f < 0 || v < 0 ? -1 : 0);
}

/* dir/reset written: the function's reset, as sysfs picks it. */
static int
reset(const char *dir)
{
	char	path[600];
	int	fd, ok;

	(void)snprintf(path, sizeof(path), "%s/reset", dir);
	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	ok = write(fd, "1", 1) == 1;
	(void)close(fd);
	return (ok ? 0 : -1);
}

static double
gib_s(uint64_t bytes, uint64_t us)
{
	return (us == 0 ? 0.0 : (double)bytes / (double)(1ULL << 30) /
	    ((double)us / 1e6));
}

/* What the card says of itself, and of BAR1 with translation off. */
static void
as_found(void)
{
	printf("boot0 0x%08x\n", rd(0x000000));
	printf("bind 0x%08x\nbind_wait 0x%08x\nwindow 0x%08x\n",
	    rd(R_BAR1_BIND), rd(R_BAR1_WAIT), rd(R_WINDOW));
	printf("devinit 0x%08x\ndevinit_done 0x%08x\nvram_mb %u\n",
	    rd(R_DEVINIT), rd(R_DEVINIT_DONE), rd(R_VRAM_MB));
	printf("wpr2_hi 0x%08x\nvpr 0x%08x\nlock_plm 0x%08x\n"
	    "lock_lo 0x%08x\nlock_hi 0x%08x\n", rd(R_WPR2_HI), rd(R_VPR),
	    rd(R_LOCK_PLM), rd(R_LOCK_LO), rd(R_LOCK_HI));
	printf("bar1_off_at0 0x%016llx\nbar1_off_at_page 0x%016llx\n",
	    (unsigned long long)io.peek(io.arg, 0),
	    (unsigned long long)io.peek(io.arg, PAGE));
}

/* The bind and the TLB: 0, or -1 when the bind did not read back on. */
static int
bind(void)
{
	long	us;

	wr(R_BAR1_BIND, BIND_ON | (T_INST >> 12));
	us = wait_clear(R_BAR1_WAIT, 0x3);
	printf("bind_wait_us %ld\nbind_after 0x%08x\n"
	    "bind_wait_after 0x%08x\n", us, rd(R_BAR1_BIND), rd(R_BAR1_WAIT));
	wr(R_TLB_PDB, T_PD3 >> 8);
	wr(R_TLB_PDB_HI, 0);
	wr(R_TLB_CMD, TLB_ALL);
	printf("tlb_us %ld\n", wait_clear(R_TLB_CMD, BIND_ON));
	return (us < 0 || (rd(R_BAR1_BIND) & BIND_ON) == 0 ? -1 : 0);
}

/*
 * A word through PRAMIN read through BAR1, then a line through BAR1
 * read through PRAMIN, each past the flushes: 1 each that matched.
 */
static int
both_ways(const struct scrub_key *k)
{
	uint64_t	w, first = 0, i;
	int		to, from = 1;

	pramin_wr64(PAGE, scrub_word(k, PAGE));
	if (flush("to_bar1") != 0)
		return (0);
	w = io.peek(io.arg, PAGE);
	to = w == scrub_word(k, PAGE);
	printf("pramin_to_bar1 0x%016llx %s\n", (unsigned long long)w,
	    to ? "match" : "differs");

	io.fill(io.arg, 2 * PAGE, 64, 2 * PAGE, k);
	if (flush("to_pramin") != 0)
		return (0);
	for (i = 0; i < 64; i += 8)
		if ((w = pramin_rd64(2 * PAGE + i)) !=
		    scrub_word(k, 2 * PAGE + i) && from) {
			from = 0;
			first = w;
		}
	printf("bar1_to_pramin %s", from ? "match\n" : "differs");
	if (!from)
		printf(" 0x%016llx\n", (unsigned long long)first);
	return (to && from);
}

/*
 * BAR1's write and MOVNTDQA read over the mapped pages, from the host.
 * Each page's last word is read back through PRAMIN first: a write into
 * a locked range faults BAR1, which then returns 0xbad0ac.. for every
 * access, so the pages the writes reached are said before the read.
 */
static void
bar1_rate(const struct scrub_key *k)
{
	uint64_t	len = MAP_PAGES * PAGE, t0, tw, tr, bad, first = 0;
	uint64_t	n, va, missed = 0;

	t0 = usec();
	io.fill(io.arg, PAGE, len, PAGE, k);
	tw = usec() - t0;
	if (flush("rate") != 0)
		return;
	for (n = 1, bad = 0; n <= MAP_PAGES; n++) {
		va = n * PAGE + PAGE - 8;
		if (pramin_rd64(va) != scrub_word(k, va) && bad++ == 0)
			missed = n;
	}
	printf("host_bar1_pages_written %llu of %d, first missed %llu\n",
	    (unsigned long long)(MAP_PAGES - bad), MAP_PAGES,
	    (unsigned long long)missed);
	t0 = usec();
	bad = io.check(io.arg, PAGE, len, PAGE, k, &first);
	tr = usec() - t0;
	printf("host_bar1_bytes %llu\nhost_bar1_write_gib_s %.3f\n"
	    "host_bar1_read_gib_s %.3f\nhost_bar1_mismatched %llu\n",
	    (unsigned long long)len, gib_s(len, tw), gib_s(len, tr),
	    (unsigned long long)bad);
	if (bad != 0)
		printf("host_bar1_first 0x%llx bar1 0x%016llx pramin 0x%016llx "
		    "want 0x%016llx\n", (unsigned long long)first,
		    (unsigned long long)io.peek(io.arg, first),
		    (unsigned long long)pramin_rd64(first),
		    (unsigned long long)scrub_word(k, first));
}

/* PRAMIN's write and read over RATE_LEN, 32 bits a word, BAR1 off. */
static void
pramin_rate(const struct scrub_key *k)
{
	uint64_t	va, t0, tw, tr, bad = 0;

	t0 = usec();
	for (va = RATE_AT; va < RATE_AT + RATE_LEN; va += 8)
		pramin_wr64(va, scrub_word(k, va));
	tw = usec() - t0;
	if (flush("pramin") != 0)
		return;
	t0 = usec();
	for (va = RATE_AT; va < RATE_AT + RATE_LEN; va += 8)
		if (pramin_rd64(va) != scrub_word(k, va))
			bad++;
	tr = usec() - t0;
	printf("pramin_bytes %llu\npramin_write_mib_s %.3f\n"
	    "pramin_read_mib_s %.3f\npramin_mismatched %llu\n",
	    (unsigned long long)RATE_LEN, gib_s(RATE_LEN, tw) * 1024,
	    gib_s(RATE_LEN, tr) * 1024, (unsigned long long)bad);
}

/*
 * The card's own devinit after the reset, as ada.c's devinit() waits
 * for it: 0x118128 bit 0, 0x118234's low byte 0xff.  The time in ms, or
 * -1 past DEVINIT_PROBE_MS.
 */
static long
devinit(void)
{
	uint64_t	t0 = usec();

	while ((rd(R_DEVINIT) & 0x1) == 0 ||
	    (rd(R_DEVINIT_DONE) & 0xff) != 0xff) {
		if (usec() - t0 > DEVINIT_PROBE_MS * 1000ULL)
			return (-1);
		(void)usleep(1000);
	}
	return ((long)((usec() - t0) / 1000));
}

static void
usage(void)
{
	fprintf(stderr, "usage: scrub_probe [-r] [sysfs-dir]\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	const struct scrub_backend	*b = &scrub_backends[0];
	const char			*dir = DEV_DIR;
	struct scrub_key		 k;
	uint64_t			 t0;
	int				 ch, rflag = 0, ok = 0;

	while ((ch = getopt(argc, argv, "r")) != -1) {
		switch (ch) {
		case 'r':
			rflag = 1;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc > 1)
		usage();
	if (argc == 1)
		dir = argv[0];
	if (b->vendor != 0x10de || b->device != 0x28b8)
		errx(2, "the backend table's first is not the Ada");
	setvbuf(stdout, NULL, _IOLBF, 0);
	k.k0 = 0x0123456789abcdefULL;
	k.k1 = (uint64_t)time(NULL);
	if (rflag) {
		if (reset(dir) != 0)
			err(2, "%s/reset", dir);
		printf("reset 1\n");
	}
	if (scrub_io_open(b, dir, &io) != 0)
		err(2, "%s: enable, resource0, resource1_wc", dir);
	printf("bar1_len %llu\n", (unsigned long long)io.win_len);
	printf("devinit_ms %ld\n", devinit());
	as_found();
	if ((rd(R_BAR1_BIND) & BIND_ON) != 0) {
		printf("verdict bound before the probe\n");
		return (2);
	}
	t0 = usec();
	tables(io.win_len);
	printf("tables_us %llu\n", (unsigned long long)(usec() - t0));
	if (flush("tables") == 0 && bind() == 0 && (ok = both_ways(&k)))
		bar1_rate(&k);
	wr(R_BAR1_BIND, rd(R_BAR1_BIND) & ~BIND_ON);
	printf("unbind_wait_us %ld\nbind_end 0x%08x\n",
	    wait_clear(R_BAR1_WAIT, 0x3), rd(R_BAR1_BIND));
	pramin_rate(&k);
	wr(R_WINDOW, 0);
	printf("verdict %s\n", ok ? "BAR1 reaches VRAM both ways" :
	    "BAR1 did not reach VRAM");
	return (ok ? 0 : 1);
}
