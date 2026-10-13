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
 * check-gpu-ids: gpu.c's Intel id lists are the kernel's macros
 * (include/drm/intel/pciids.h), id for id.  Built against the pinned
 * kernel's source, so a new stepping in a later pin fails here.
 *
 * usage: check_gpu_ids
 */

#include "lib/libsession/gpu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* pciids.h by its path (PCIIDS): the kernel's include tree is not libc's. */
#include PCIIDS

#define ID(x)	x

static const uint16_t	tgl[] = { INTEL_TGL_IDS(ID) };
static const uint16_t	rkl[] = { INTEL_RKL_IDS(ID) };
static const uint16_t	mtl[] = { INTEL_MTL_IDS(ID) };
static const uint16_t	lnl[] = { INTEL_LNL_IDS(ID) };
static const uint16_t	bmg[] = { INTEL_BMG_IDS(ID) };

#define LIST(m, a)	{ m, a, sizeof(a) / sizeof((a)[0]) }
static const struct gpu_idlist	kernel[] = {
	LIST("INTEL_TGL_IDS", tgl),
	LIST("INTEL_RKL_IDS", rkl),
	LIST("INTEL_MTL_IDS", mtl),
	LIST("INTEL_LNL_IDS", lnl),
	LIST("INTEL_BMG_IDS", bmg),
};

/* Whether id is one of l's. */
static int
has(const struct gpu_idlist *l, uint16_t id)
{
	size_t	i;

	for (i = 0; i < l->nids; i++)
		if (l->ids[i] == id)
			return (1);
	return (0);
}

/* 0 when k and g hold the same ids; else each difference said. */
static int
same(const struct gpu_idlist *k, const struct gpu_idlist *g)
{
	size_t	i;
	int	bad = 0;

	for (i = 0; i < k->nids; i++)
		if (!has(g, k->ids[i])) {
			printf("    %s: 0x%04x is the kernel's, not gpu.c's\n",
			    k->macro, k->ids[i]);
			bad = 1;
		}
	for (i = 0; i < g->nids; i++)
		if (!has(k, g->ids[i])) {
			printf("    %s: 0x%04x is gpu.c's, not the kernel's\n",
			    k->macro, g->ids[i]);
			bad = 1;
		}
	return (bad);
}

int
main(void)
{
	size_t	i, j;
	int	bad = 0;

	for (i = 0; i < sizeof(kernel) / sizeof(kernel[0]); i++) {
		for (j = 0; j < gpu_nidlists &&
		    strcmp(gpu_idlists[j].macro, kernel[i].macro) != 0; j++)
			;
		if (j == gpu_nidlists) {
			printf("    %s: not in gpu.c\n", kernel[i].macro);
			bad = 1;
		} else
			bad |= same(&kernel[i], &gpu_idlists[j]);
	}
	if (gpu_nidlists != sizeof(kernel) / sizeof(kernel[0])) {
		printf("    gpu.c has %zu lists, this check %zu\n",
		    gpu_nidlists, sizeof(kernel) / sizeof(kernel[0]));
		bad = 1;
	}
	printf("%s: gpu.c's Intel ids are the kernel's\n",
	    bad ? "FAIL" : "PASS");
	return (bad);
}
