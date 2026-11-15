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
 * vm_seed -- test_vm_image's reader of a VM's seed, no mount: the FAT12
 * image's label, its root's names, a file's bytes; a bcrypt hash checked
 * against a password, crypt(3)'s; and a new bcrypt hash of a password
 * (crypt_gensalt, cost 5), for test_vm_image_void's seeds.
 *
 * usage: vm_seed label <img>
 *        vm_seed ls <img>
 *        vm_seed cat <img> <name>
 *        vm_seed crypt <password> <hash>
 *        vm_seed hash <password>
 */

#include <crypt.h>
#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define SEED_MAX	(4 * 1024 * 1024)

static unsigned char	img[SEED_MAX];
static size_t		len;

static unsigned
le16(size_t at)
{
	if (at + 2 > len)
		errx(1, "past the image's end");
	return (img[at] | img[at + 1] << 8);
}

static uint32_t
le32(size_t at)
{
	return (le16(at) | (uint32_t)le16(at + 2) << 16);
}

int
main(int argc, char **argv)
{
	const char	*r;
	FILE		*f;
	char		 lfn[256], name[256];
	size_t		 bps, spc, fat, root, nroot, data, at, i, k, size;
	unsigned	 cl, v;
	int		 nl = 0, seq;

	if (argc == 4 && strcmp(argv[1], "crypt") == 0) {
		r = crypt(argv[2], argv[3]);
		return (r != NULL && strcmp(r, argv[3]) == 0 ? 0 : 1);
	}
	if (argc == 3 && strcmp(argv[1], "hash") == 0) {
		if ((r = crypt_gensalt("$2b$", 5, NULL, 0)) == NULL ||
		    (r = crypt(argv[2], r)) == NULL || strncmp(r, "$2b$", 4) != 0)
			errx(1, "no bcrypt");
		printf("%s\n", r);
		return (0);
	}
	if (argc < 3 || (f = fopen(argv[2], "r")) == NULL)
		errx(2, "usage: vm_seed label | ls | cat <img> [name]");
	len = fread(img, 1, sizeof(img), f);
	(void)fclose(f);
	bps = le16(11);
	spc = img[13];
	fat = le16(14) * bps;
	root = fat + img[16] * le16(22) * bps;
	nroot = le16(17);
	data = root + nroot * 32;
	if (bps == 0 || spc == 0 || data > len)
		errx(1, "%s: not a FAT", argv[2]);
	if (strcmp(argv[1], "label") == 0) {
		printf("%.11s\n", (char *)img + 43);
		return (0);
	}
	memset(lfn, 0, sizeof(lfn));
	for (i = 0; i < nroot; i++) {
		at = root + i * 32;
		if (img[at] == 0)
			break;
		if (img[at] == 0xe5)
			continue;
		if (img[at + 11] == 0x0f) {
			seq = (img[at] & 0x1f) - 1;
			for (k = 0; k < 13; k++) {
				v = le16(at + (k < 5 ? 1 + k * 2 : k < 11 ?
				    14 + (k - 5) * 2 : 28 + (k - 11) * 2));
				if (seq * 13 + k < sizeof(lfn) - 1)
					lfn[seq * 13 + k] = v == 0xffff ? 0 :
					    (char)v;
			}
			nl = 1;
			continue;
		}
		if (img[at + 11] & 0x08) {
			nl = 0;
			continue;
		}
		if (nl)
			(void)snprintf(name, sizeof(name), "%s", lfn);
		else
			(void)snprintf(name, sizeof(name), "%.8s", img + at);
		name[strcspn(name, " ")] = '\0';
		nl = 0;
		memset(lfn, 0, sizeof(lfn));
		if (strcmp(argv[1], "ls") == 0) {
			printf("%s\n", name);
			continue;
		}
		if (argc != 4 || strcasecmp(name, argv[3]) != 0)
			continue;
		size = le32(at + 28);
		for (cl = le16(at + 26); size > 0 && cl >= 2 && cl < 0xff8;) {
			k = spc * bps < size ? spc * bps : size;
			if (data + (cl - 2) * spc * bps + k > len)
				errx(1, "past the image's end");
			(void)fwrite(img + data + (cl - 2) * spc * bps, 1, k,
			    stdout);
			size -= k;
			v = le16(fat + cl + cl / 2);
			cl = cl & 1 ? v >> 4 : v & 0xfff;
		}
		return (size == 0 ? 0 : 1);
	}
	return (strcmp(argv[1], "ls") == 0 ? 0 : 1);
}
