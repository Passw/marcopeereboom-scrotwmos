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
 * keys_open_disk: recover the swmdata disk key from an ESP the way the stub
 * does -- unwrap the world's master from keys.wrap with its credential, then
 * open that world's sealed disk-key blob -- and write the 64-byte key to a
 * new 0600 file.  TEST/DEBUG only: it lets a host open a test stick's
 * swmdata (read-boot-log.sh).  With <home.key> it also opens the world's
 * sealed home-key blob and writes that key, so the host can open the home
 * image too.  The password comes from SWM_WPASS (never argv); every secret
 * is wiped before exit.
 *
 * usage: SWM_WPASS=... keys_open_disk <espdir> <username> <out.key> [home.key]
 */

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libkeys/keys.h"

/* Read the whole of a small file into buf; its length, or -1. */
static ssize_t
slurp(const char *path, uint8_t *buf, size_t cap)
{
	ssize_t	n, off = 0;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	while ((size_t)off < cap && (n = read(fd, buf + off, cap - off)) > 0)
		off += n;
	(void)close(fd);
	return (off);
}

int
main(int argc, char *argv[])
{
	struct keys_wrap	 kw;
	uint8_t			 wbuf[KEYS_WRAP_WIRE_LEN];
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 blob[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			*key;
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	char			*pass;
	size_t			 klen;
	ssize_t			 n;
	int			 fd, rc = 1;

	if (argc != 4 && argc != 5)
		errx(2, "usage: SWM_WPASS=... %s <espdir> <username> <out.key> "
		    "[home.key]", argv[0]);
	if ((pass = getenv("SWM_WPASS")) == NULL || pass[0] == '\0')
		errx(2, "SWM_WPASS must be set");

	(void)snprintf(path, sizeof(path), "%s/keys.wrap", argv[1]);
	n = slurp(path, wbuf, sizeof(wbuf));
	if (n <= 0 || keys_deserialize(&kw, wbuf, (size_t)n) != 0)
		errx(1, "%s: not a keys.wrap", path);
	if (keys_unwrap(&kw, argv[2], pass, master) < 0) {
		warnx("unlock failed");
		goto out;
	}
	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0) {
		warnx("disk key blob name");
		goto out;
	}
	(void)snprintf(path, sizeof(path), "%s/%s", argv[1], name);
	n = slurp(path, blob, sizeof(blob));
	if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n, &key,
	    &klen) != 0 || klen != KEYS_DISK_KEY_LEN) {
		warnx("disk key blob failed");
		goto out;
	}
	fd = open(argv[3], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, key, klen) != (ssize_t)klen) {
		warn("%s", argv[3]);
		if (fd >= 0)
			(void)close(fd);
		goto out;
	}
	(void)close(fd);
	explicit_bzero(blob, sizeof(blob));
	if (argc == 5) {
		if (keys_blob_name(master, KEYS_BLOB_HOME, NULL, name) != 0) {
			warnx("home key blob name");
			goto out;
		}
		(void)snprintf(path, sizeof(path), "%s/%s", argv[1], name);
		n = slurp(path, blob, sizeof(blob));
		if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n,
		    &key, &klen) != 0 || klen != KEYS_HOME_KEY_LEN) {
			warnx("home key blob failed (no home for this world?)");
			goto out;
		}
		fd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
		    0600);
		if (fd < 0 || write(fd, key, klen) != (ssize_t)klen) {
			warn("%s", argv[4]);
			if (fd >= 0)
				(void)close(fd);
			goto out;
		}
		(void)close(fd);
	}
	rc = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(pass, strlen(pass));
	return (rc);
}
