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
 * place_fixture.h -- a copy of an image built by hand, as the copy child
 * builds one for the place: its runs and its sealed manifest.  For the
 * tests that write a place without a monitor (test_place_tool,
 * test_appliance).
 */

#ifndef PLACE_FIXTURE_H
#define PLACE_FIXTURE_H

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/backup_vm.h"	/* struct backup_range */

#define RMAX		256

/* points_ranges' runs, in the wire's form. */
struct runs {
	size_t			n;
	struct backup_range	r[RMAX];
};

/* points_ranges' callback: a run into the struct runs at arg.  0, or -1. */
int	runs_add(void *arg, uint64_t off, uint64_t len, int data);

/*
 * A whole copy's manifest of the image hfd (size bytes), as the copy
 * child makes one: its runs from points_ranges into *ru, one hash a
 * chunk the runs touch (zeros for one they do not), the manifest for
 * hour and the copy's name sealed under the place's manifest key mkey,
 * malloc'd into *sealed, *slen long.  0, or -1 said.
 */
int	place_manifest_of(int hfd, uint64_t size, const char *hour,
	    const char *name, const uint8_t *mkey, struct runs *ru,
	    uint8_t **sealed, size_t *slen);

#endif
