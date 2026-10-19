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
 * swm-scrub -- the GPU scrub VM's /init (doc/design-gpu-scrub.md,
 * "Inside the guest"): it takes the monitor's seed, finds the one GPU
 * function, writes every byte of the memory the card reports and reads
 * it back, reports, answers the monitor's challenge and powers off.
 *
 * A backend knows one card: its registers, its window onto VRAM.  It
 * reaches the card only through scrub_io, which main.c's io.c makes from
 * the function's sysfs BAR maps and regress/test_scrub.c makes from a
 * fake card, so the backend that ships is the one the fake drives.
 */

#ifndef _SCRUB_H_
#define _SCRUB_H_

#include <stddef.h>
#include <stdint.h>

#include "vmm/scrub_wire.h"

/*
 * The test build (SCRUB_TEST, doc/design-gpu-scrub.md, "check-scrub"):
 * a backend for ivshmem's memory BAR, and one mode.  REPORT is the
 * program as it ships; SILENT never reports after SIZE; PANIC ends PID 1
 * after SIZE; STALE answers the challenge with words of another seed;
 * SEARCH writes nothing and counts the words that do not hold the
 * pattern of the seed it is given (but region T and the bind check's
 * word, which its tables and its bind check write).
 */
#define SCRUB_MODE_REPORT	1
#define SCRUB_MODE_SILENT	2
#define SCRUB_MODE_PANIC	3
#define SCRUB_MODE_STALE	4
#define SCRUB_MODE_SEARCH	5
#if defined(SCRUB_TEST) && SCRUB_TEST == SCRUB_MODE_SEARCH
#define SCRUB_WRITES		0
#else
#define SCRUB_WRITES		1
#endif

/* The rest of a SEED once its first byte came, ms. */
#define SCRUB_SEED_REST_MS	1000

/*
 * The card as a backend reaches it.  rd and wr are BAR0's registers, 32
 * bits.  The window is the BAR the backend reaches VRAM through, win_len
 * bytes: fill writes its bytes [off, off + len) with the pattern of the
 * VRAM addresses [va, va + len), in 64-byte lines, then fences; check
 * reads them back and counts the words that are not the pattern, the
 * VRAM address of the first in *first; peek reads one word.  ms is a
 * monotonic clock; nap sleeps.
 */
struct scrub_io {
	void		*arg;
	uint64_t	 win_len;
	uint32_t	(*rd)(void *, uint32_t);
	void		(*wr)(void *, uint32_t, uint32_t);
	void		(*fill)(void *, uint64_t, uint64_t, uint64_t,
			    const struct scrub_key *);
	uint64_t	(*check)(void *, uint64_t, uint64_t, uint64_t,
			    const struct scrub_key *, uint64_t *);
	uint64_t	(*peek)(void *, uint64_t);
	uint64_t	(*ms)(void *);
	void		(*nap)(void *, unsigned int);
};

/* A scratch register a backend puts back to its cold value. */
struct scrub_reg {
	uint32_t	off;
	uint32_t	cold;
};

/*
 * One run: the card, the keys, the REPORT it fills, the scratch
 * registers, and said_size, which sends the SIZE record once the size is
 * known (0, or -1 when the bus is gone).
 */
struct scrub_run {
	const struct scrub_io	*io;
	struct scrub_key	 key;
	struct scrub_report	*rep;
	const struct scrub_reg	*regs;
	size_t			 nregs;
	int			(*said_size)(struct scrub_run *);
	int			 fd;
	int			 sized;		/* SIZE sent */
};

/*
 * A backend: the ids it takes, the BAR its window is, whether it needs
 * BAR0, its scratch registers, its run and its answer to the challenge
 * (each word read fresh; 0 for an address it does not read).
 */
struct scrub_backend {
	uint16_t		 vendor;
	uint16_t		 device;
	const char		*name;
	int			 win_bar;
	int			 bar0;
	const struct scrub_reg	*regs;
	size_t			 nregs;
	void			(*run)(struct scrub_run *);
	void			(*answer)(struct scrub_run *, const uint64_t *,
				    uint64_t *);
};

extern const struct scrub_backend	scrub_backends[];
extern const size_t			scrub_nbackends;

/* scrub.c: the program, apart from PID 1's own setup (main.c). */
typedef int	(*scrub_open_fn)(const struct scrub_backend *, const char *,
		    struct scrub_io *);
int	scrub_seed_read(int, int, uint8_t *);
const struct scrub_backend *
	scrub_find(const char *, char *, size_t);
int	scrub_send(int, const void *);
void	scrub_serve(int, const char *, scrub_open_fn, int);

/* ada.c: the RTX 2000 Ada's backend. */
void	ada_run(struct scrub_run *);
void	ada_answer(struct scrub_run *, const uint64_t *, uint64_t *);

/* ivshmem.c: the test build's backend, ivshmem's BAR2 as VRAM. */
#define IVSHMEM_VENDOR	0x1af4
#define IVSHMEM_DEVICE	0x1110
void	ivshmem_run(struct scrub_run *);
void	ivshmem_answer(struct scrub_run *, const uint64_t *, uint64_t *);

/* pattern.c: the pattern through a write-combined map. */
void	scrub_fill(volatile void *, uint64_t, uint64_t,
	    const struct scrub_key *);
uint64_t
	scrub_check(const volatile void *, uint64_t, uint64_t,
	    const struct scrub_key *, uint64_t *);

/* io.c: the card through its sysfs maps. */
int	scrub_io_open(const struct scrub_backend *, const char *,
	    struct scrub_io *);

#endif
