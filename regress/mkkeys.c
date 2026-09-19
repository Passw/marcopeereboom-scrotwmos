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
 * mkkeys: write a keys.wrap container with one username+password slot,
 * for the swmstub boot test.  It uses the same libkeys the stub does, so
 * a container this writes is exactly what the freestanding stub reads and
 * unwraps -- the round-trip is the point.  (This is a test fixture, not
 * the installer; the real installer will lay keys.wrap for a fleet.)
 *
 * TEST-ONLY: the password is taken on argv, so it is visible in ps /
 * /proc/<pid>/cmdline while this runs.  Acceptable for a throwaway fixture;
 * the real installer must NOT inherit this -- it reads the password from a
 * no-echo prompt or an fd, never argv or the environment.
 *
 * usage: mkkeys <outfile> <username> <password> [payload]
 *
 * With [payload], mkkeys also derives this world's boot-blob filename from
 * the master (keys_blob_name -- exactly what the stub does) and writes the
 * payload bytes there, in the same directory as <outfile>.  This slice's
 * blob is plaintext (a stand-in boot image); XXX encrypt it.
 */

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/libkeys/keys.h"

/* Read a whole file into a malloc'd buffer; caller frees. */
static uint8_t *
slurp(const char *path, size_t *len_out)
{
	FILE	*f;
	uint8_t	*buf;
	long	 sz;

	if ((f = fopen(path, "rb")) == NULL)
		err(1, "%s", path);
	if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET) != 0)
		err(1, "%s: seek", path);
	if ((buf = malloc(sz == 0 ? 1 : (size_t)sz)) == NULL)
		err(1, "malloc");
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz)
		err(1, "%s: read", path);
	(void)fclose(f);
	*len_out = (size_t)sz;
	return (buf);
}

/*
 * Encrypt <payload> into a boot-blob envelope (keys_blob_seal -- exactly
 * what the stub opens) and write it to <dir-of-outfile>/<blobname>.
 */
static void
write_blob(const char *outfile, const char *blobname,
    const uint8_t master[KEYS_MASTER_LEN], const char *payload)
{
	char		 path[4096];
	const char	*slash;
	FILE		*out;
	uint8_t		*pt, *env;
	size_t		 ptlen, envcap, envlen;
	int		 len;

	slash = strrchr(outfile, '/');
	if (slash != NULL)
		len = snprintf(path, sizeof(path), "%.*s/%s",
		    (int)(slash - outfile), outfile, blobname);
	else
		len = snprintf(path, sizeof(path), "%s", blobname);
	if (len < 0 || (size_t)len >= sizeof(path))
		errx(1, "blob path too long");

	pt = slurp(payload, &ptlen);
	envcap = ptlen + KEYS_BLOB_OVERHEAD;
	if ((env = malloc(envcap)) == NULL)
		err(1, "malloc");
	envlen = keys_blob_seal(master, blobname, pt, ptlen, env, envcap);
	if (envlen == 0)
		errx(1, "keys_blob_seal");

	if ((out = fopen(path, "wb")) == NULL)
		err(1, "%s", path);
	if (fwrite(env, 1, envlen, out) != envlen)
		err(1, "%s: write", path);
	if (fclose(out) != 0)
		err(1, "%s: close", path);
	free(pt);
	free(env);
	printf("mkkeys: boot blob -> %s (%zu bytes, %zu plaintext)\n",
	    path, envlen, ptlen);
}

int
main(int argc, char *argv[])
{
	FILE			*f;
	struct keys_wrap	 kw;
	size_t			 n;
	uint8_t			 id[KEYS_ID_LEN];
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 buf[KEYS_WRAP_WIRE_LEN];
	char			 blobname[KEYS_BLOB_NAME_LEN + 1];

	if (argc != 4 && argc != 5)
		errx(2, "usage: %s <outfile> <username> <password> [payload]",
		    argv[0]);

	keys_init(&kw);
	if (keys_random(id, sizeof(id)) != 0)
		errx(1, "keys_random");
	if (keys_set_id(&kw, id, sizeof(id)) != 0)
		errx(1, "keys_set_id");
	if (keys_gen_master(master) != 0)
		errx(1, "keys_gen_master");
	if (keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, argv[2], argv[3],
	    0) < 0)
		errx(1, "keys_slot_add");
	/* Derive the blob filename and seal the payload before wiping master. */
	keys_blob_name(master, blobname);
	if (argc == 5)
		write_blob(argv[1], blobname, master, argv[4]);
	explicit_bzero(master, sizeof(master));

	n = keys_serialize(&kw, buf, sizeof(buf));
	if (n == 0)
		errx(1, "keys_serialize");

	if ((f = fopen(argv[1], "wb")) == NULL)
		err(1, "%s", argv[1]);
	if (fwrite(buf, 1, n, f) != n)
		err(1, "%s: write", argv[1]);
	if (fclose(f) != 0)
		err(1, "%s: close", argv[1]);

	return (0);
}
