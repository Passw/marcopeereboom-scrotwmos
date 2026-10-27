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
 * The in-process signify verifier (lib/libsignify), against the tree's
 * real signed index -- the same trust chain the VMM boots on, without a
 * fork.  The positive proves the vendored Ed25519 + SHA-512 agree with
 * the key that signed the index; the negatives prove a flipped byte, a
 * short message, a wrong key and a missing file are each refused.
 *
 * usage: test_signify <repo-root>   (needs build/kernel; run from
 * test_kernel.sh, which only runs where the blob is present).
 */

#include <sys/types.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsignify/verify.h"

static int	tests;
static int	failures;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/* Read a whole file; caller frees.  NULL on failure. */
static uint8_t *
slurp(const char *path, size_t *len)
{
	uint8_t	*b;
	ssize_t	 n;
	size_t	 got = 0, cap = 1 << 20;
	int	 fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (NULL);
	if ((b = malloc(cap)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	while (got < cap) {
		n = read(fd, b + got, cap - got);
		if (n < 0) {
			free(b);
			(void)close(fd);
			return (NULL);
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	(void)close(fd);
	*len = got;
	return (b);
}

int
main(int argc, char **argv)
{
	char		 pub[1024], sig[1024], idxpath[1024], err[256];
	const char	*root;
	uint8_t		*idx;
	size_t		 idxlen;
	int		 sfd;

	fprintf(stderr, "--- test_signify ---\n");
	root = argc > 1 ? argv[1] : ".";
	(void)snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", root);
	(void)snprintf(sig, sizeof(sig), "%s/build/kernel/index.sig", root);
	(void)snprintf(idxpath, sizeof(idxpath), "%s/build/kernel/index", root);

	idx = slurp(idxpath, &idxlen);
	if (idx == NULL || idxlen == 0)
		errx(2, "no signed index at %s (build: make kernel)", idxpath);
	if ((sfd = open(sig, O_RDONLY | O_CLOEXEC)) < 0)
		errx(2, "cannot open %s", sig);

	/* positive: the real key, signature and index verify. */
	CHECK(signify_verify(pub, sfd, sig, idx, idxlen, err, sizeof(err)) == 0,
	    "the real signed index verifies in process");

	/* negative: one flipped index byte is refused. */
	idx[idxlen / 2] ^= 0x40;
	CHECK(signify_verify(pub, sfd, sig, idx, idxlen, err, sizeof(err)) != 0,
	    "a flipped index byte is refused");
	idx[idxlen / 2] ^= 0x40;			/* restore */

	/* negative: a shorter message under the same signature is refused. */
	CHECK(signify_verify(pub, sfd, sig, idx, idxlen - 1, err,
	    sizeof(err)) != 0,
	    "a truncated index is refused");

	/* negative: a file that is not a signify pubkey (the index stands in)
	 * is refused at the parse/size check, not misread as a key.  A
	 * valid-but-wrong key would be caught by the keynum check and then the
	 * Ed25519 gate; exercising that branch would need a second keypair. */
	CHECK(signify_verify(idxpath, sfd, sig, idx, idxlen, err,
	    sizeof(err)) != 0,
	    "a pubkey file that is not one is refused");

	/* negative: a missing key file and an unreadable signature. */
	CHECK(signify_verify("/nonexistent/kernel.pub", sfd, sig, idx, idxlen,
	    err, sizeof(err)) != 0, "a missing pubkey file is refused");
	CHECK(signify_verify(pub, -1, sig, idx, idxlen, err, sizeof(err)) != 0,
	    "a signature that cannot be read is refused");

	(void)close(sfd);
	free(idx);
	fprintf(stderr, "--- test_signify: %d tests, %d failed ---\n",
	    tests, failures);
	return (failures != 0);
}
