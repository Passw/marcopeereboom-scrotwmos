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
 * scrub_pattern -- check-scrub's read of the ivshmem file on L0
 * (doc/design-gpu-scrub.md, the boot leg): how many 8-byte words of
 * file hold scrub_word() of the run's seed at their address, and how many
 * still hold L0's marker.  Prints "words W pattern P marker M"; exit 0
 * when every word is the pattern, 1 when not, 2 on a bad command line.
 * With -f, the file made of bytes bytes of the marker instead, before
 * the boot.
 *
 * usage: scrub_pattern file seed-hex marker-hex
 *        scrub_pattern -f file marker-hex bytes
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm/scrub_wire.h"

/* s as a number in base: *v, 0; -1 when it is not all one. */
static int
num(const char *s, int base, uint64_t *v)
{
	char	*e;

	errno = 0;
	*v = strtoull(s, &e, base);
	return (errno != 0 || *s == '\0' || *e != '\0' ? -1 : 0);
}

int
main(int argc, char *argv[])
{
	struct scrub_key	k;
	uint8_t			seed[SCRUB_SEED_LEN];
	uint64_t		w, a = 0, pat = 0, mark = 0, marker, size;
	unsigned int		b;
	FILE			*f;
	size_t			i;

	if (argc == 5 && strcmp(argv[1], "-f") == 0) {
		if (num(argv[3], 16, &marker) != 0 ||
		    num(argv[4], 0, &size) != 0 || size % sizeof(w) != 0)
			return (2);
		if ((f = fopen(argv[2], "wb")) == NULL) {
			perror(argv[2]);
			return (2);
		}
		for (a = 0; a < size; a += sizeof(w))
			if (fwrite(&marker, sizeof(marker), 1, f) != 1) {
				(void)fclose(f);
				return (2);
			}
		return (fclose(f) == 0 ? 0 : 2);
	}
	if (argc != 4 || strlen(argv[2]) != 2 * SCRUB_SEED_LEN) {
		fprintf(stderr, "usage: scrub_pattern file seed-hex "
		    "marker-hex\n");
		return (2);
	}
	for (i = 0; i < SCRUB_SEED_LEN; i++) {
		if (sscanf(argv[2] + 2 * i, "%2x", &b) != 1)
			return (2);
		seed[i] = (uint8_t)b;
	}
	if (num(argv[3], 16, &marker) != 0)
		return (2);
	scrub_keys(seed, &k);
	if ((f = fopen(argv[1], "rb")) == NULL) {
		perror(argv[1]);
		return (2);
	}
	while (fread(&w, sizeof(w), 1, f) == 1) {
		if (w == scrub_word(&k, a))
			pat++;
		if (w == marker)
			mark++;
		a += sizeof(w);
	}
	(void)fclose(f);
	printf("words %llu pattern %llu marker %llu\n",
	    (unsigned long long)(a / 8), (unsigned long long)pat,
	    (unsigned long long)mark);
	return (a != 0 && pat == a / 8 ? 0 : 1);
}
