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

/* The appliance's swap partition and its header: see swap_part.h. */

#include "lib/libsession/swap_part.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* mkswap's version 1 header, after the 1024 boot bytes (linux/swap.h). */
#define HDR_BOOT	1024
#define HDR_VERSION	(HDR_BOOT + 0)
#define HDR_LAST	(HDR_BOOT + 4)
#define HDR_NBAD	(HDR_BOOT + 8)
#define HDR_UUID	(HDR_BOOT + 12)
#define HDR_VOLUME	(HDR_BOOT + 28)
#define HDR_VOLUME_LEN	16
#define HDR_NAME	"swmswap"

/* Does sysroot/name's uevent say PARTNAME=swap?  1 or 0. */
static int
named_swap(const char *sysroot, const char *name)
{
	char	p[PATH_MAX], buf[4096];
	ssize_t	n;
	int	fd;

	if ((size_t)snprintf(p, sizeof(p), "%s/%s/uevent", sysroot, name) >=
	    sizeof(p) || (fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, buf + 1, sizeof(buf) - 2);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[0] = '\n';			/* the first line is a line too */
	buf[n + 1] = '\0';
	return (strstr(buf, "\nPARTNAME=" SWAP_PART_NAME "\n") != NULL);
}

/* sysroot/name's disk, resolved, into out.  0, or -1. */
static int
disk_of(const char *sysroot, const char *name, char *out)
{
	char	p[PATH_MAX];

	return ((size_t)snprintf(p, sizeof(p), "%s/%s/..", sysroot, name) <
	    sizeof(p) && realpath(p, out) != NULL ? 0 : -1);
}

int
swap_part_find(const char *sysroot, const char *part, char *out,
    size_t outlen)
{
	char		 disk[PATH_MAX], d2[PATH_MAX], p[PATH_MAX];
	char		 found[NAME_MAX + 1];
	const char	*base;
	struct dirent	*e;
	DIR		*d;
	int		 n = 0;

	if ((base = strrchr(part, '/')) != NULL)
		base++;
	else
		base = part;
	if (*base == '\0' || base[0] == '.' || disk_of(sysroot, base,
	    disk) != 0 || (d = opendir(sysroot)) == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || strcmp(e->d_name, base) == 0 ||
		    disk_of(sysroot, e->d_name, d2) != 0 ||
		    strcmp(d2, disk) != 0 ||
		    (size_t)snprintf(p, sizeof(p), "%s/%s/partition", sysroot,
		    e->d_name) >= sizeof(p) || access(p, F_OK) != 0 ||
		    !named_swap(sysroot, e->d_name))
			continue;
		if (n++ == 0)
			(void)snprintf(found, sizeof(found), "%s", e->d_name);
	}
	(void)closedir(d);
	if (n != 1 || (size_t)snprintf(out, outlen, "/dev/%s", found) >=
	    outlen)
		return (-1);
	return (0);
}

/* A little-endian u32 at p: the header's, as x86_64's and aarch64's. */
static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

int
swap_hdr_make(uint8_t *page, size_t pagesz, uint64_t bytes,
    const uint8_t uuid[SWAP_HDR_UUID_LEN])
{
	uint64_t	pages;

	if (pagesz < HDR_VOLUME + HDR_VOLUME_LEN + SWAP_HDR_MAGIC_LEN)
		return (-1);
	pages = bytes / pagesz;
	if (pages < SWAP_HDR_PAGES_MIN || pages - 1 > UINT32_MAX)
		return (-1);
	memset(page, 0, pagesz);
	put32(page + HDR_VERSION, 1);
	put32(page + HDR_LAST, (uint32_t)(pages - 1));
	memcpy(page + HDR_UUID, uuid, SWAP_HDR_UUID_LEN);
	memcpy(page + HDR_VOLUME, HDR_NAME, sizeof(HDR_NAME) - 1);
	memcpy(page + pagesz - SWAP_HDR_MAGIC_LEN, SWAP_HDR_MAGIC,
	    SWAP_HDR_MAGIC_LEN);
	return (0);
}
