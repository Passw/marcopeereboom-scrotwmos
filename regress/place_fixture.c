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

/* place_fixture.c -- see place_fixture.h. */

#include "place_fixture.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/mon_points.h"	/* points_ranges */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
runs_add(void *arg, uint64_t off, uint64_t len, int data)
{
	struct runs	*s = arg;

	if (s->n == RMAX)
		return (-1);
	memset(&s->r[s->n], 0, sizeof(s->r[s->n]));
	s->r[s->n].off = off;
	s->r[s->n].len = len;
	s->r[s->n++].data = (uint32_t)data;
	return (0);
}

int
place_manifest_of(int hfd, uint64_t size, const char *hour, const char *name,
    const uint8_t *mkey, struct runs *ru, uint8_t **sealed, size_t *slen)
{
	static uint8_t		 chunk[KEYS_CHUNK];
	struct keys_manifest	 m;
	uint64_t		*rw = NULL, nch, i, k, lo, hi, n;
	uint8_t			*hashes = NULL, *pt = NULL;
	size_t			 len;
	int			 rc = -1;

	*sealed = NULL;
	*slen = 0;
	memset(ru, 0, sizeof(*ru));
	if (points_ranges(-1, hfd, runs_add, ru) != 0) {
		printf("    the image's runs, %zu of %d\n", ru->n, RMAX);
		return (-1);
	}
	nch = (size + KEYS_CHUNK - 1) / KEYS_CHUNK;
	if ((hashes = calloc(nch, KEYS_CHUNK_HASH_LEN)) == NULL ||
	    (rw = calloc(2 * ru->n, sizeof(*rw))) == NULL)
		goto out;
	for (i = 0; i < ru->n; i++) {
		rw[2 * i] = ru->r[i].off;
		rw[2 * i + 1] = ru->r[i].len;
		lo = ru->r[i].off / KEYS_CHUNK;
		hi = (ru->r[i].off + ru->r[i].len - 1) / KEYS_CHUNK;
		for (k = lo; k <= hi; k++) {
			n = (k + 1) * KEYS_CHUNK <= size ? KEYS_CHUNK :
			    size - k * KEYS_CHUNK;
			if (pread(hfd, chunk, n, (off_t)(k * KEYS_CHUNK)) !=
			    (ssize_t)n)
				goto out;
			keys_chunk_hash(chunk, n, hashes + k *
			    KEYS_CHUNK_HASH_LEN);
		}
	}
	memset(&m, 0, sizeof(m));
	(void)snprintf(m.hour, sizeof(m.hour), "%s", hour);
	m.seq = 1;
	m.size = size;
	m.nruns = (uint32_t)ru->n;
	m.shift = keys_manifest_shift(m.size);
	len = keys_manifest_len(m.nruns, m.size, m.shift,
	    keys_manifest_touched(rw, m.nruns, m.shift));
	if ((pt = malloc(len)) == NULL || (*sealed = malloc(len +
	    KEYS_BLOB_OVERHEAD)) == NULL || keys_manifest_build(&m, rw, hashes,
	    pt, len) != len) {
		printf("    the manifest: %zu runs, %zu bytes\n", ru->n, len);
		goto out;
	}
	if ((*slen = keys_blob_seal(mkey, name, pt, len, *sealed, len +
	    KEYS_BLOB_OVERHEAD)) == 0) {
		printf("    the manifest's seal\n");
		goto out;
	}
	rc = 0;
out:
	if (rc != 0) {
		free(*sealed);
		*sealed = NULL;
	}
	free(hashes);
	free(rw);
	free(pt);
	return (rc);
}
