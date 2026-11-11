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
 * A release's VM kernels for a test, as make release lays $(REL)/kernels
 * (installer/kernels.c reads it): n blobs of bytes bytes each, blob i all
 * seed + i, so no two are alike and seed + 1 shares all but one blob with
 * seed; each zstd-compressed (zstd(1)) as <sha256>.zst; the index, a line
 * "kf<i> 1 <sha256> <sha256>" each, then "netvm" naming kf0's blob (the
 * net VM's kernel a NIC's record binds); index.sig by KF_SEC (signify(1)), the
 * TEST kernel key swmtool-test and the in-process tests are built with.
 * dir is made afresh, and the test runs in regress/.  Each blob's digest
 * into sha (n of them; NULL: not wanted).  0, or -1 said on stderr.
 */
#ifndef KERNELS_FIXTURE_H
#define KERNELS_FIXTURE_H

#include <sys/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libdigest/sha256.h"

#define KF_SEC		"signify/test-kernel.sec"

static int
kernels_fixture(const char *dir, size_t n, size_t bytes, int seed,
    char (*sha)[SHA256_HEX])
{
	char		 cmd[2048], raw[1024], hex[SHA256_HEX];
	char		 first[SHA256_HEX];
	unsigned char	*b;
	FILE		*f, *ix;
	size_t		 i;
	int		 rc = -1;

	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", dir,
	    dir);
	if (system(cmd) != 0 || (b = malloc(bytes)) == NULL) {
		fprintf(stderr, "kernels_fixture: %s\n", dir);
		return (-1);
	}
	(void)snprintf(raw, sizeof(raw), "%s/index", dir);
	if ((ix = fopen(raw, "w")) == NULL)
		goto out;
	for (i = 0; i < n; i++) {
		memset(b, seed + (int)i, bytes);
		sha256_hex(b, bytes, hex);
		if (sha != NULL)
			memcpy(sha[i], hex, SHA256_HEX);
		(void)snprintf(raw, sizeof(raw), "%s/raw", dir);
		if ((f = fopen(raw, "w")) == NULL ||
		    fwrite(b, 1, bytes, f) != bytes || fclose(f) != 0)
			goto close;
		(void)snprintf(cmd, sizeof(cmd), "zstd -q --rm '%s' -o "
		    "'%s/%s.zst'", raw, dir, hex);
		if (system(cmd) != 0)
			goto close;
		fprintf(ix, "kf%zu 1 %s %s\n", i, hex, hex);
		if (i == 0)
			memcpy(first, hex, sizeof(first));
	}
	if (n > 0)
		fprintf(ix, "netvm 1 %s %s\n", first, first);
	if (fclose(ix) != 0) {
		ix = NULL;
		goto out;
	}
	ix = NULL;
	(void)snprintf(cmd, sizeof(cmd), "signify -S -s '%s' -m '%s/index' "
	    "-x '%s/index.sig'", KF_SEC, dir, dir);
	rc = system(cmd) == 0 ? 0 : -1;
close:
	if (ix != NULL)
		(void)fclose(ix);
out:
	if (rc != 0)
		fprintf(stderr, "kernels_fixture: %s not made\n", dir);
	free(b);
	return (rc);
}

#endif /* KERNELS_FIXTURE_H */
