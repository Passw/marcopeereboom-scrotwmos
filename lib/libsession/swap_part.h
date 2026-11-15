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
 * swap_part -- the appliance's swap: the partition of swmdata's disk the
 * installer named "swap" (its GPT name), mapped by the monitor under a
 * random key of SWAP_KEY_LEN made each boot and never stored.  No
 * system call but reads of sysfs is made here: the header is built in a
 * caller's buffer, so a table proves it.
 */

#ifndef _SWAP_PART_H_
#define _SWAP_PART_H_

#include <stddef.h>
#include <stdint.h>

/* The partition's GPT name, as the installer's part_script writes it. */
#define SWAP_PART_NAME		"swap"
/* Its key, raw aes-xts-plain64 of 512 bits, plain dm-crypt. */
#define SWAP_KEY_LEN		64
/* mkswap's version 1 header: its magic ends page 0. */
#define SWAP_HDR_MAGIC		"SWAPSPACE2"
#define SWAP_HDR_MAGIC_LEN	10
/* The fewest pages a swap area takes (the kernel's own floor is 10). */
#define SWAP_HDR_PAGES_MIN	10
/* The header's uuid. */
#define SWAP_HDR_UUID_LEN	16

/*
 * The swap partition on the disk of part (a /dev path, swmdata's), found
 * under sysroot (/sys/class/block): a partition of the same disk whose
 * uevent says PARTNAME=swap.  Its /dev path into out.  0, -1 none (or
 * two: none taken).
 */
int	swap_part_find(const char *sysroot, const char *part, char *out,
	    size_t outlen);
/*
 * Page 0 of a swap area of bytes, version 1, uuid, no bad pages, named
 * "swmswap", built into page (pagesz, zeroed first).  0, or -1: fewer
 * than SWAP_HDR_PAGES_MIN pages, or more than a 32-bit last page.
 */
int	swap_hdr_make(uint8_t *page, size_t pagesz, uint64_t bytes,
	    const uint8_t uuid[SWAP_HDR_UUID_LEN]);

#endif /* _SWAP_PART_H_ */
