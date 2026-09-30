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
 * dmcrypt_luks_probe -- the interop half of the M7 crypto proof.  The dom0
 * opens a session image LUKS2-formatted by the installer/rescue (cryptsetup)
 * WITHOUT cryptsetup, purely by mapping the data area past the header with the
 * volume key at DMCRYPT_LUKS2_OFFSET_SECTORS (dmcrypt.c, ioctl-only).  This
 * harness is driven by verify-session-image-luks.sh: cryptsetup writes a known
 * pattern through its own LUKS2 mapping, then this opens the same image the
 * dom0 way and checks the pattern survives -- so our bare "aes-xts-plain64
 * <volkey> 0 <loop> <offset>" table agrees byte-for-byte with cryptsetup's
 * LUKS2 layout (cipher, IV, sector numbering).  A wrong key must NOT.
 *
 *   argv: <image> <volume-key-file(64 raw bytes)> <expect: "match"|"garbage">
 *   exit: 0 iff the observed head matches the expectation; non-zero otherwise.
 *
 * Root only (loop + device-mapper).
 */

#include "lib/libsession/dmcrypt.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PAT_LEN		4096
#define PAT_BYTE	0x5c	/* the pattern the shell wrote via cryptsetup */

int
main(int argc, char **argv)
{
	struct dmcrypt	dc;
	unsigned char	key[64], head[PAT_LEN];
	char		node[128];
	const char	*image, *keyfile, *expect;
	ssize_t		n;
	int		ifd, kfd, nfd, i, matched, want_match;

	if (argc != 4) {
		fprintf(stderr, "usage: %s <image> <keyfile> match|garbage\n",
		    argv[0]);
		return (2);
	}
	image = argv[1];
	keyfile = argv[2];
	expect = argv[3];
	want_match = strcmp(expect, "match") == 0;

	kfd = open(keyfile, O_RDONLY);
	if (kfd < 0 || read(kfd, key, sizeof(key)) != (ssize_t)sizeof(key)) {
		fprintf(stderr, "cannot read 64-byte key from %s\n", keyfile);
		return (2);
	}
	(void)close(kfd);

	ifd = open(image, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (ifd < 0) {
		perror("open image");
		return (2);
	}
	(void)snprintf(node, sizeof(node), "/dev/dmcrypt-luks-probe-%d",
	    (int)getpid());

	/* The production path: map the LUKS2 data area, ioctl-only, no cryptsetup. */
	if (dmcrypt_open(ifd, key, sizeof(key), DMCRYPT_LUKS2_OFFSET_SECTORS,
	    node, NULL, &dc) != 0) {
		fprintf(stderr, "dmcrypt_open at LUKS2 offset failed\n");
		return (2);
	}

	nfd = open(node, O_RDONLY | O_CLOEXEC);
	if (nfd < 0) {
		perror("open mapper node");
		(void)dmcrypt_close(&dc);
		return (2);
	}
	n = pread(nfd, head, sizeof(head), 0);
	(void)close(nfd);
	(void)dmcrypt_close(&dc);
	if (n != (ssize_t)sizeof(head)) {
		fprintf(stderr, "short read from mapper node\n");
		return (2);
	}

	matched = 1;
	for (i = 0; i < PAT_LEN; i++)
		if (head[i] != PAT_BYTE) {
			matched = 0;
			break;
		}

	if (want_match && matched) {
		printf("PASS: ioctl-only open read cryptsetup's plaintext\n");
		return (0);
	}
	if (!want_match && !matched) {
		printf("PASS: wrong key did not recover the plaintext\n");
		return (0);
	}
	fprintf(stderr, "FAIL: expected %s, %s\n", expect,
	    matched ? "matched" : "did not match");
	return (1);
}
