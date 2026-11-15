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
 * test_gpu_cfg: the gate's config-space reader (gpu_cfg_bridge) on fake
 * config files, and check 8's command line word; GPU_STATUS's ATS, a GPU
 * a reset may hold not read.  Built with UBSan trapping, so a read past
 * the reader's buffer stops the test.
 */

#include "lib/libsession/gpu.h"
#include "lib/libsession/helper.h"
#include "tally.h"

#include <sys/stat.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The reader's preads, counted at the read (-Wl,--wrap=pread). */
static size_t	preads;
static int	short_at = -1;	/* the offset a pread comes back short */
static char	dir[] = "/tmp/test_gpu_cfg.XXXXXX";

ssize_t	__real_pread(int, void *, size_t, off_t);
ssize_t	__wrap_pread(int, void *, size_t, off_t);

ssize_t
__wrap_pread(int fd, void *buf, size_t len, off_t off)
{
	preads++;
	if (off == short_at)
		return ((ssize_t)len - 1);
	return (__real_pread(fd, buf, len, off));
}

/* A config space being built, little-endian as the device's. */
static uint8_t	cfg[4096];

static void
put8(size_t off, uint8_t v)
{
	cfg[off] = v;
}

static void
put16(size_t off, uint16_t v)
{
	cfg[off] = v & 0xff;
	cfg[off + 1] = v >> 8;
}

static void
put32(size_t off, uint32_t v)
{
	put16(off, v & 0xffff);
	put16(off + 2, v >> 16);
}

/* A bridge with a capability list at ptr: status bit and pointer. */
static void
cfg_new(uint8_t ptr)
{
	memset(cfg, 0, sizeof(cfg));
	put16(0x00, 0x8086);
	if (ptr != 0) {
		put16(0x06, 0x0010);
		put8(0x34, ptr);
	}
}

/* A PCIe capability at off, next next, its slot and hot-plug bits. */
static void
cfg_pcie(size_t off, uint8_t next, int slot, int hpc)
{
	put8(off, 0x10);
	put8(off + 1, next);
	put16(off + 2, slot ? 0x0100 : 0);
	if (off + 0x14 + 4 <= sizeof(cfg))
		put32(off + 0x14, hpc ? 0x40 : 0);
}

/* cfg's first size bytes as a file; gpu_cfg_bridge on it. */
static uint8_t
cfg_run(size_t size, size_t *reads)
{
	char	path[64];
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/config", dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    write(fd, cfg, size) != (ssize_t)size || close(fd) != 0)
		return (0xff);
	return (gpu_cfg_bridge(path, reads));
}

static void
reader_legs(void)
{
	size_t	reads;

	/* A root port: PCIe, no slot; no extended capability. */
	cfg_new(0x40);
	cfg_pcie(0x40, 0, 0, 1);
	preads = 0;
	tally_check(cfg_run(4096, &reads) == 0,
	    "a root port, no slot: nothing");
	tally_check(reads == 5 && preads == 5,
	    "each dword read once: status, pointer, the "
	    "capability, Slot Capabilities, the extended header");
	cfg_pcie(0x40, 0, 1, 1);
	tally_check(cfg_run(4096, NULL) == GPU_CFG_HOTPLUG,
	    "a slot, hot-plug capable: hot-plug");
	cfg_pcie(0x40, 0, 1, 0);
	tally_check(cfg_run(4096, NULL) == 0, "a slot, not hot-plug capable: "
	    "nothing");
	cfg_pcie(0x40, 0x48, 0, 1);
	put8(0x48, 0x0c);
	preads = 0;
	tally_check(cfg_run(4096, NULL) == GPU_CFG_SHPC, "the SHPC capability");
	tally_check(preads == 6,
	    "status, pointer, PCIe (id, next, flags), Slot "
	    "Capabilities, SHPC (id, next), the extended header: six preads");
	tally_check(cfg_run(256, NULL) == GPU_CFG_SHPC,
	    "the same in 256 bytes");

	/* The Thunderbolt VSEC, and another. */
	cfg_new(0);
	put32(0x100, 0x000b | 1U << 16 | 0x140U << 20);
	put32(0x104, 0x0010U << 20 | 1U << 16 | 0x1235);
	put32(0x140, 0x000b | 1U << 16);
	put32(0x144, 0x0010U << 20 | 1U << 16 | 0x1234);
	tally_check(cfg_run(4096, NULL) == GPU_CFG_TBT,
	    "VSEC 0x1234 behind VSEC 0x1235: Thunderbolt");
	put32(0x144, 0x0010U << 20 | 1U << 16 | 0x1236);
	tally_check(cfg_run(4096, NULL) == 0, "no VSEC 0x1234: nothing");
	tally_check(cfg_run(256, NULL) == 0,
	    "256 bytes: no extended list read");

	/* ATS: the capability, enabled or not, first or behind a VSEC. */
	cfg_new(0);
	put32(0x100, 0x000f | 1U << 16);
	tally_check(cfg_run(4096, NULL) == GPU_CFG_ATS, "ATS, not enabled");
	put16(0x106, 0x8000);
	tally_check(cfg_run(4096, NULL) == (GPU_CFG_ATS | GPU_CFG_ATS_ON),
	    "ATS, enabled (ATS Control bit 15)");
	put16(0x106, 0x7fff);
	tally_check(cfg_run(4096, NULL) == GPU_CFG_ATS,
	    "ATS Control without bit 15: not enabled");
	cfg_new(0);
	put32(0x100, 0x000b | 1U << 16 | 0x140U << 20);
	put32(0x104, 0x0010U << 20 | 1U << 16 | 0x1234);
	put32(0x140, 0x000f | 1U << 16);
	put16(0x146, 0x8000);
	tally_check(cfg_run(4096, NULL) == (GPU_CFG_TBT | GPU_CFG_ATS |
	    GPU_CFG_ATS_ON), "ATS enabled behind the Thunderbolt VSEC");
	tally_check(cfg_run(256, NULL) == 0, "256 bytes: no ATS read");

	/* Each bad list fails, and fails closed. */
	cfg_new(0x40);
	cfg_pcie(0x40, 0x40, 0, 0);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD, "a capability cycle");
	cfg_new(0);
	put32(0x100, 0x000b | 0x100U << 20);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD, "an extended cycle");
	cfg_new(0x41);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD, "an unaligned pointer");
	cfg_new(0x30);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD, "a pointer below 0x40");
	cfg_new(0);
	put32(0x100, 0x0001 | 0x0f0U << 20);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD, "a pointer below 0x100");
	cfg_new(0);
	put32(0x100, 0x0001 | 0x102U << 20);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD,
	    "an unaligned extended pointer");
	cfg_new(0xfc);
	cfg_pcie(0xfc, 0, 1, 1);
	tally_check(cfg_run(256, NULL) & GPU_CFG_BAD,
	    "PCIe at 0xFC in 256 bytes: Slot Capabilities past the end");
	cfg_new(0);
	put32(0x100, 0x0001 | 0xffcU << 20);
	put32(0xffc, 0x000b);
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD,
	    "a VSEC at 0xFFC: its header past the end");
	cfg_new(0x40);
	cfg_pcie(0x40, 0, 0, 0);
	tally_check(cfg_run(200, NULL) & GPU_CFG_BAD, "a config of 200 bytes");
	short_at = 0x40;
	tally_check(cfg_run(4096, NULL) & GPU_CFG_BAD,
	    "a short read of a capability");
	short_at = -1;
	tally_check(cfg_run(64, NULL) & GPU_CFG_BAD, "a 64-byte config");
	tally_check(gpu_cfg_bridge("/nonexistent/config", NULL) == GPU_CFG_BAD,
	    "no config: bad");
}

/* gpu_cmdline_noats on a line written to a file. */
static int
noats(const char *line)
{
	char	 path[64];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/cmdline", dir);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fprintf(f, "%s\n", line);
	(void)fclose(f);
	return (gpu_cmdline_noats(path));
}

static void
cmdline_legs(void)
{
	tally_check(noats("ro pci=realloc,noats quiet") == 1,
	    "pci=realloc,noats");
	tally_check(noats("pci=noats") == 1, "pci=noats");
	tally_check(noats("nopci=noats") == 0, "nopci=noats: not a pci= word");
	tally_check(noats("pci=realloc noats") == 0, "noats as its own word");
	tally_check(noats("ro quiet") == 0, "no pci= word");
	tally_check(noats("x=\"a pci=noats\"") == 0 &&
	    noats("pci=\"noats\"") == 0,
	    "a quoted word: never a pass");
	tally_check(noats("ro\tpci=noats") == 1, "a tab between words");
	tally_check(gpu_cmdline_noats(NULL) == 0, "no command line");
}

/*
 * GPU_STATUS's ATS (gpu_status_ats) under a fake sysroot: read at each
 * request; a GPU a reset may hold not read at all, its last reading
 * kept (on a Meteor Lake laptop, F9's read of the Ada in its reset held swm-wl 20 s).
 */
static void
status_legs(void)
{
	static struct dev_box		box;
	static struct helper_gpu_status	s;
	static const char		*sub[] = { "bus", "bus/pci",
					    "bus/pci/devices",
					    "bus/pci/devices/0000:01:00.0" };
	char				path[128];
	size_t				i;
	int				fd;

	for (i = 0; i < sizeof(sub) / sizeof(sub[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", dir, sub[i]);
		(void)mkdir(path, 0700);
	}
	(void)snprintf(path, sizeof(path), "%s/%s/config", dir, sub[3]);
	cfg_new(0);
	put32(0x100, 0x000f | 1U << 16);
	put16(0x106, 0x8000);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    write(fd, cfg, sizeof(cfg)) != (ssize_t)sizeof(cfg) ||
	    close(fd) != 0)
		tally_check(0, "the fake config written");
	box.ng = 1;
	box.g[0].ats = GPU_CFG_BAD;
	s.n = 1;
	(void)strlcpy(s.g[0].addr, "0000:01:00.0", sizeof(s.g[0].addr));
	gpu_status_ats(dir, &box, 0, &s);
	tally_check(s.g[0].ats == (HELPER_ATS_CAP | HELPER_ATS_ON),
	    "GPU_STATUS: ATS read, capable and on");
	cfg_new(0);
	if ((fd = open(path, O_WRONLY | O_TRUNC)) < 0 ||
	    write(fd, cfg, sizeof(cfg)) != (ssize_t)sizeof(cfg) ||
	    close(fd) != 0)
		tally_check(0, "the fake config written again, no ATS");
	preads = 0;
	s.g[0].ats = 0;
	gpu_status_ats(dir, &box, 1u << 0, &s);
	tally_check(preads == 0 &&
	    s.g[0].ats == (HELPER_ATS_CAP | HELPER_ATS_ON),
	    "a GPU a reset may hold: its config not read, its last ATS");
	gpu_status_ats(dir, &box, 0, &s);
	tally_check(preads > 0 && s.g[0].ats == 0,
	    "out of the reset: read again, its ATS as it is now");
	(void)unlink(path);
	for (i = sizeof(sub) / sizeof(sub[0]); i > 0; i--) {
		(void)snprintf(path, sizeof(path), "%s/%s", dir, sub[i - 1]);
		(void)rmdir(path);
	}
}

int
main(void)
{
	char	path[64];

	tally_plan(38);
	/* Unbuffered: a trap stops the test after its last line. */
	(void)setvbuf(stdout, NULL, _IONBF, 0);
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	printf("the gate's config reader and check 8's word:\n");
	reader_legs();
	cmdline_legs();
	status_legs();
	(void)snprintf(path, sizeof(path), "%s/config", dir);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/cmdline", dir);
	(void)unlink(path);
	(void)rmdir(dir);
	return (tally_done());
}
