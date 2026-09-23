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
 * keys_data_key_file -- derive the layer-2 session-image key the way the
 * installer and the compositor do, and write it to a file for cryptsetup's
 * --volume-key-file.  This is the exact production derivation
 * (keys_data_key(master, session-name) = 64-byte aes-256-xts / LUKS2 volume
 * key), exercised by verify-session-image-luks.sh so the whole chain --
 * master -> keys_data_key -> LUKS2 volume key -> dom0 ioctl-only open -- is
 * proven, not just a random raw key.
 *
 *   argv: <master-file(32 raw bytes)> <session-id> <out-key-file>
 *   The key is written 0600 and both the master and derived key are wiped.
 *   Test/provisioning tool: it is why the key is allowed to touch a file at
 *   all -- exactly as the installer feeds cryptsetup --volume-key-file.
 */

#include "lib/libkeys/keys.h"

#include <sys/stat.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	uint8_t	master[KEYS_MASTER_LEN], key[KEYS_DATA_KEY_LEN];
	int	mfd, ofd, rv = 2;

	if (argc != 4) {
		fprintf(stderr, "usage: %s <master-file> <id> <out-key-file>\n",
		    argv[0]);
		return (2);
	}

	mfd = open(argv[1], O_RDONLY);
	if (mfd < 0 ||
	    read(mfd, master, sizeof(master)) != (ssize_t)sizeof(master)) {
		fprintf(stderr, "cannot read %d-byte master from %s\n",
		    KEYS_MASTER_LEN, argv[1]);
		if (mfd >= 0)
			(void)close(mfd);
		goto out;	/* a short read may have left key bytes in master */
	}
	(void)close(mfd);

	if (keys_data_key(master, argv[2], key) != 0) {
		fprintf(stderr, "keys_data_key failed (bad id?)\n");
		goto out;
	}

	ofd = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (ofd < 0) {
		fprintf(stderr, "cannot create %s\n", argv[3]);
		goto out;
	}
	/* 0600 only applies on creation; force it in case the file pre-existed. */
	if (fchmod(ofd, 0600) != 0) {
		fprintf(stderr, "cannot chmod %s\n", argv[3]);
		(void)close(ofd);
		goto out;
	}
	if (write(ofd, key, sizeof(key)) != (ssize_t)sizeof(key)) {
		fprintf(stderr, "short write to %s\n", argv[3]);
		(void)close(ofd);
		goto out;
	}
	(void)close(ofd);
	rv = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(key, sizeof(key));
	return (rv);
}
