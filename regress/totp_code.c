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
 * totp_code -- test_byol_totp's phone: totp_code <base32 secret> prints
 * the secret's TOTP code now (keys_totp), as "ddd ddd".
 */

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "lib/libkeys/keys.h"

int
main(int argc, char **argv)
{
	uint8_t		sec[KEYS_TOTP_LEN];
	uint32_t	code;

	if (argc != 2) {
		fprintf(stderr, "usage: totp_code <32 base32 letters>\n");
		return (2);
	}
	if (keys_totp_b32_decode(argv[1], sec) == -1) {
		fprintf(stderr, "totp_code: not 32 base32 letters: %s\n",
		    argv[1]);
		return (2);
	}
	code = keys_totp(sec, (uint64_t)time(NULL));
	printf("%03u %03u\n", code / 1000, code % 1000);
	return (0);
}
