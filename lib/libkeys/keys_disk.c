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
 * keys_disk.c -- a disk of swmdata's tag (keys.h, "A disk of swmdata").  The boot blob's secretbox and per-blob key, but
 * nothing in clear: its length is fixed, so no version and no length is
 * laid down, and every byte of the sector reads as random to whoever does
 * not hold the disk key.  The sector, from byte 0:
 *
 *   [ random : TAG_SEALED_OFF ] [ salt ] [ nonce ] [ Poly1305 tag ]
 *   [ ciphertext : TAG_PT_LEN ] [ random to KEYS_MEMBER_TAG_LEN ]
 *
 * The first 512 bytes are random but for 510..511, never 0x55 0xaa, so no
 * partition parser takes the disk for an MBR one.
 */

#include <string.h>

#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"
#include "lib/libkeys/secretbox.h"
#include "lib/libcompat/le.h"

#define TAG_BLOB	"swm-member-tag"
#define TAG_MAGIC	"SWMDSK01"
#define TAG_MAGIC_LEN	8
#define TAG_DISK_LEN	(8 + KEYS_MEMBER_MODEL_LEN + KEYS_MEMBER_SERIAL_LEN)
#define TAG_PT_LEN	(TAG_MAGIC_LEN + 2 + KEYS_MEMBERS_MAX * TAG_DISK_LEN)
#define TAG_ZB		32		/* crypto_secretbox_ZEROBYTES */
#define TAG_BZB		16		/* crypto_secretbox_BOXZEROBYTES */
#define TAG_SEALED_OFF	512
#define TAG_OFF_NONCE	(TAG_SEALED_OFF + KEYS_SALT_LEN)
#define TAG_OFF_MAC	(TAG_OFF_NONCE + KEYS_NONCE_LEN)
#define TAG_OFF_CT	(TAG_OFF_MAC + KEYS_TAG_LEN)
_Static_assert(TAG_OFF_CT + TAG_PT_LEN <= KEYS_MEMBER_TAG_LEN,
    "the tag does not fit its sector");

/* A join of count disks, this one its index'th: neither the partition. */
static int
member_ok(unsigned int index, unsigned int count)
{
	return (count >= 2 && count <= KEYS_MEMBERS_MAX && index >= 1 &&
	    index < count);
}

int
keys_member_seal(const uint8_t disk[KEYS_DISK_KEY_LEN],
    const struct keys_member *m, uint8_t tag[KEYS_MEMBER_TAG_LEN])
{
	uint8_t	master[KEYS_MASTER_LEN], key[KEYS_KEK_LEN];
	uint8_t	work[TAG_ZB + TAG_PT_LEN], *pt = work + TAG_ZB;
	size_t	n = 0;
	int	i, rv = -1;

	if (!member_ok(m->index, m->count))
		return (-1);
	memset(work, 0, sizeof(work));
	memcpy(pt, TAG_MAGIC, TAG_MAGIC_LEN);
	n += TAG_MAGIC_LEN;
	pt[n++] = m->index;
	pt[n++] = m->count;
	for (i = 0; i < m->count; i++, n += TAG_DISK_LEN) {
		le_put64(pt + n, m->d[i].sectors);
		if (keys_put_str(pt + n + 8, KEYS_MEMBER_MODEL_LEN,
		    m->d[i].model) != 0 || keys_put_str(pt + n + 8 +
		    KEYS_MEMBER_MODEL_LEN, KEYS_MEMBER_SERIAL_LEN,
		    m->d[i].serial) != 0)
			goto out;
	}
	keys_member_master(disk, master);
	if (keys_random(tag, KEYS_MEMBER_TAG_LEN) != 0 ||
	    keys_blob_key(master, TAG_BLOB, tag + TAG_SEALED_OFF,
	    KEYS_SALT_LEN, key) != 0 ||
	    keys_secretbox(work, work, sizeof(work), tag + TAG_OFF_NONCE,
	    key) != 0)
		goto out;
	memcpy(tag + TAG_OFF_MAC, work + TAG_BZB, KEYS_TAG_LEN);
	memcpy(tag + TAG_OFF_CT, work + TAG_ZB, TAG_PT_LEN);
	if (tag[510] == 0x55 && tag[511] == 0xaa)
		tag[511] = 0;
	rv = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(key, sizeof(key));
	explicit_bzero(work, sizeof(work));
	if (rv != 0)
		explicit_bzero(tag, KEYS_MEMBER_TAG_LEN);
	return (rv);
}

int
keys_member_open(const uint8_t disk[KEYS_DISK_KEY_LEN],
    const uint8_t tag[KEYS_MEMBER_TAG_LEN], struct keys_member *m)
{
	uint8_t	master[KEYS_MASTER_LEN], key[KEYS_KEK_LEN];
	uint8_t	work[TAG_ZB + TAG_PT_LEN], *pt = work + TAG_ZB;
	size_t	n;
	int	i, rv = -1;

	memset(m, 0, sizeof(*m));
	memset(work, 0, TAG_BZB);
	memcpy(work + TAG_BZB, tag + TAG_OFF_MAC, KEYS_TAG_LEN);
	memcpy(work + TAG_ZB, tag + TAG_OFF_CT, TAG_PT_LEN);
	keys_member_master(disk, master);
	if (keys_blob_key(master, TAG_BLOB, tag + TAG_SEALED_OFF,
	    KEYS_SALT_LEN, key) != 0 || keys_secretbox_open(work, work,
	    sizeof(work), tag + TAG_OFF_NONCE, key) != 0 ||
	    memcmp(pt, TAG_MAGIC, TAG_MAGIC_LEN) != 0)
		goto out;
	n = TAG_MAGIC_LEN;
	m->index = pt[n++];
	m->count = pt[n++];
	if (!member_ok(m->index, m->count))
		goto out;
	for (i = 0; i < m->count; i++, n += TAG_DISK_LEN) {
		m->d[i].sectors = le_get64(pt + n);
		if (keys_get_str(pt + n + 8, KEYS_MEMBER_MODEL_LEN,
		    m->d[i].model) != 0 || keys_get_str(pt + n + 8 +
		    KEYS_MEMBER_MODEL_LEN, KEYS_MEMBER_SERIAL_LEN,
		    m->d[i].serial) != 0)
			goto out;
	}
	rv = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(key, sizeof(key));
	explicit_bzero(work, sizeof(work));
	if (rv != 0)
		explicit_bzero(m, sizeof(*m));
	return (rv);
}
