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
 * mkrom -- check-handoff's ROM for an emulated card (QEMU's romfile=):
 * 64 KiB, one image of 32 KiB with its PCI data structure for vendor and
 * device, which says it is the last, its entry a far return and its
 * bytes summing to 0 (a valid option ROM a BIOS may run, harmless), then
 * a fixed pattern the kernel's walk does not cover.
 *
 * usage: mkrom file vendor device
 */

#include <err.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROM_LEN		(64 * 1024)
#define IMAGE_LEN	(32 * 1024)

static unsigned long
id(const char *s)
{
	char		*e;
	unsigned long	 v;

	errno = 0;
	v = strtoul(s, &e, 0);
	if (errno != 0 || *s == '\0' || *e != '\0' || v > 0xffff)
		errx(2, "not a PCI id: %s", s);
	return (v);
}

int
main(int argc, char *argv[])
{
	static uint8_t	 rom[ROM_LEN];
	unsigned long	 ven, dev;
	FILE		*f;
	size_t		 i;
	uint8_t		 sum;

	if (argc != 4)
		errx(2, "usage: mkrom file vendor device");
	ven = id(argv[2]);
	dev = id(argv[3]);
	for (i = 0; i < sizeof(rom); i++)
		rom[i] = (uint8_t)(i * 131 + 7);
	rom[0] = 0x55;
	rom[1] = 0xaa;
	rom[2] = IMAGE_LEN / 512;
	rom[0x18] = 0x1c;			/* the PCIR's offset */
	rom[0x19] = 0;
	memset(rom + 0x1c, 0, 0x18);
	memcpy(rom + 0x1c, "PCIR", 4);
	rom[0x1c + 4] = (uint8_t)ven;
	rom[0x1c + 5] = (uint8_t)(ven >> 8);
	rom[0x1c + 6] = (uint8_t)dev;
	rom[0x1c + 7] = (uint8_t)(dev >> 8);
	rom[0x1c + 0x0a] = 0x18;		/* its length */
	rom[0x1c + 0x0d + 2] = 0x03;		/* class: display */
	rom[0x1c + 0x10] = (uint8_t)(IMAGE_LEN / 512);
	rom[0x1c + 0x11] = 0;
	rom[0x1c + 0x15] = 0x80;		/* the last image */
	rom[3] = 0xcb;				/* its entry: retf */
	rom[IMAGE_LEN - 1] = 0;
	for (sum = 0, i = 0; i < IMAGE_LEN; i++)
		sum += rom[i];
	rom[IMAGE_LEN - 1] = (uint8_t)-sum;	/* the image sums to 0 */
	if ((f = fopen(argv[1], "wb")) == NULL)
		err(1, "%s", argv[1]);
	if (fwrite(rom, 1, sizeof(rom), f) != sizeof(rom)) {
		(void)fclose(f);
		errx(1, "%s: short write", argv[1]);
	}
	if (fclose(f) != 0)
		err(1, "%s", argv[1]);
	return (0);
}
