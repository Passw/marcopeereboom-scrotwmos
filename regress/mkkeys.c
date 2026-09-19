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
 * usage: mkkeys <outfile> <username> <password>
 */

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/libkeys/keys.h"

int
main(int argc, char *argv[])
{
	FILE			*f;
	struct keys_wrap	 kw;
	size_t			 n;
	uint8_t			 id[KEYS_ID_LEN];
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 buf[KEYS_WRAP_WIRE_LEN];

	if (argc != 4)
		errx(2, "usage: %s <outfile> <username> <password>", argv[0]);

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
