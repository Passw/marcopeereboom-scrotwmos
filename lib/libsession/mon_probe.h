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

#ifndef _SESSION_MON_PROBE_H_
#define _SESSION_MON_PROBE_H_

/*
 * mon_probe -- the hand-off's probe of a held GPU, the work of a child the
 * monitor forks on the take's container and group: the group's members; the
 * attach in an empty container (check 3); each function's device and its
 * reset flag, and the hot-reset probe (check 5); ATS Control, for the log;
 * where the ROM comes from; the ROM read through VFIO in 256-byte reads into
 * its digest, and the kernel's walk of it; the detach.  Its answer is a fixed
 * record.  VFIO's calls go through ops, a test's fakes or the kernel's.
 */

#include <sys/types.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/gpu_rom.h"

/* A function's address, as mon_scrub_job's: "dddd:bb:dd.f" and a NUL. */
#define MON_PROBE_ADDR		16

/* The text the answer carries: each step and its time. */
#define MON_PROBE_TEXT		480
/* The most functions a card's probe opens (mon_scrub.h MON_SCRUB_FNS). */
#define MON_PROBE_FNS		8
/* A ROM read, a pread at a time: a SIGKILL lands between them. */
#define MON_PROBE_READ		256

/* code: what the probe did. */
#define MON_PROBE_DONE		0	/* read: see the bits and the ROM */
#define MON_PROBE_FAIL		1	/* a step failed: setup */

/* rom: what the ROM gave. */
#define MON_ROM_OK		0
#define MON_ROM_NONE		1	/* no ROM image: size 0, no read */
#define MON_ROM_UNREAD		2	/* past GPU_ROM_MAX, or short */

struct mon_probe_ans {
	int32_t		code;		/* MON_PROBE_* */
	uint16_t	proven;		/* bit N: check N proven (3, 5) */
	uint16_t	refused;	/* bit N: check N refused (3, 5, 7) */
	uint8_t		alone;		/* the hot reset: the card alone */
	uint8_t		ats;		/* bit i: function i's ATS on */
	uint8_t		pad[2];
	uint32_t	rom;		/* MON_ROM_* */
	struct gpu_rom_rec read;	/* src, len, watched, sha; no id */
	uint64_t	bar;		/* the ROM region's size */
	char		text[MON_PROBE_TEXT];
};

/* VFIO's calls: NULL is the kernel's. */
struct mon_vfio_ops {
	int		(*ioctl)(int, unsigned long, void *);
	ssize_t		(*pread)(int, void *, size_t, off_t);
	ssize_t		(*pwrite)(int, const void *, size_t, off_t);
};

/*
 * The probe of the card whose functions are fn (nfn, the GPU first), in
 * IOMMU group group, on the take's container and group descriptors;
 * reset how check 5 passed (GPU_RESET_*): FLR, the bus, or HCRST, the
 * VMM's at its start, which needs neither VFIO's reset flag nor a hot
 * reset.
 * Its answer into *a.  Root's, in the child; no sysfs write.
 */
void	mon_probe_run(const char *sysroot, const char (*fn)[MON_PROBE_ADDR],
	    size_t nfn, int group, int reset, int container, int grp,
	    const struct mon_vfio_ops *ops, struct mon_probe_ans *a);

/*
 * fmt appended to text (len bytes), "; " between, cut at its end: the
 * probe's answer, the scrub's record of its writes.
 */
void	mon_text_add(char *text, size_t len, const char *fmt, ...)
	    __attribute__((__format__(__printf__, 3, 4)));
void	mon_text_addv(char *text, size_t len, const char *fmt, va_list ap);

#endif /* _SESSION_MON_PROBE_H_ */
