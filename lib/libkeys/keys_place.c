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
 * keys_place.c -- a backup place's keys (keys.h, "A backup place"): its
 * header, the record a world keeps of it in the store, a copy's manifest,
 * and the world's file that brings the master to a new box.  Built on the
 * container and the sealed blob as they are: a header is a container of
 * one slot, the username empty, over the place master, and a blob sealed
 * under it; a manifest is a blob sealed under the manifest key, named for
 * its copy; the world's file is three sealed blobs, the master twice and
 * the body once.  Every buffer that held a key is wiped before it is let
 * go.
 */

#include <string.h>

#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"
#include "lib/libcompat/le.h"
#include "lib/libkeys/VENDOR/tweetnacl.h"
#include "lib/libkeys/VENDOR/util.h"	/* pkcs5_pbkdf2, OpenBSD's */

/* The header's sealed part: the blob's name, and its plaintext's layout. */
#define HDR_BLOB	"swm-place-header"
#define HDR_PT_LEN	(2 * KEYS_PLACE_KEY_LEN + 8 + KEYS_HOME_KEY_LEN + \
			    KEYS_DATA_ID_MAX + 1)
#define HDR_SEALED	(HDR_PT_LEN + KEYS_BLOB_OVERHEAD)
#define HDR_OFF_WRAP	16
#define HDR_OFF_SEALED	(HDR_OFF_WRAP + KEYS_WRAP_BASE_LEN)
_Static_assert(HDR_OFF_SEALED + HDR_SEALED == KEYS_PLACE_HDR_LEN,
    "the header is not its documented length");

#define MAN_HDR_LEN	64

static int	hdr_seal(const struct keys_place *, uint8_t *);
static int	copy_name_ok(const char *, size_t);

/* A string field: s, NUL-padded to len; -1 when it does not fit. */
int
keys_put_str(uint8_t *p, size_t len, const char *s)
{
	size_t	n = strlen(s);

	if (n >= len)
		return (-1);
	memset(p, 0, len);
	memcpy(p, s, n);
	return (0);
}

/*
 * A file's first 16 bytes, the header's and the world file's: its
 * FILE_MAGIC_LEN-byte magic, its version u32, a zero u32.  1 when they
 * are these.
 */
#define FILE_MAGIC_LEN	8
_Static_assert(sizeof(KEYS_PLACE_MAGIC) - 1 == FILE_MAGIC_LEN &&
    KEYS_WORLD_MAGIC_LEN == FILE_MAGIC_LEN, "each file's magic is 8 bytes");
static int
file_head_ok(const uint8_t *p, const char *magic, uint32_t version)
{
	return (memcmp(p, magic, FILE_MAGIC_LEN) == 0 &&
	    le_get32(p + 8) == version && le_get32(p + 12) == 0);
}

/* A string field back: NUL inside its len, or -1. */
int
keys_get_str(const uint8_t *p, size_t len, char *out)
{
	if (memchr(p, '\0', len) == NULL)
		return (-1);
	memcpy(out, p, len);
	return (0);
}

int
keys_place_new(struct keys_place *p, const uint8_t home[KEYS_HOME_KEY_LEN],
    const char *label)
{
	memset(p, 0, sizeof(*p));
	if (label == NULL || label[0] == '\0' ||
	    strlen(label) > KEYS_DATA_ID_MAX ||
	    keys_random(p->master, sizeof(p->master)) != 0 ||
	    keys_random(p->manifest, sizeof(p->manifest)) != 0 ||
	    keys_random(p->names, sizeof(p->names)) != 0) {
		explicit_bzero(p, sizeof(*p));
		return (-1);
	}
	p->gen = 1;
	memcpy(p->home, home, KEYS_HOME_KEY_LEN);
	memcpy(p->label, label, strlen(label) + 1);
	return (0);
}

int
keys_place_rekey(struct keys_place *p)
{
	if (keys_random(p->master, sizeof(p->master)) != 0)
		return (-1);
	p->gen++;
	return (0);
}

int
keys_place_rotate(struct keys_place *p)
{
	if (keys_random(p->manifest, sizeof(p->manifest)) != 0 ||
	    keys_random(p->names, sizeof(p->names)) != 0)
		return (-1);
	return (keys_place_rekey(p));
}

size_t
keys_pins_seal(const uint8_t key[KEYS_PLACE_KEY_LEN],
    const struct keys_pins *p, uint8_t *out, size_t cap)
{
	static uint8_t	pt[KEYS_PINS_PT_MAX];
	size_t		n, rv = 0;
	uint32_t	i;

	if (p->neras > KEYS_PINS_ERAS || p->npins > KEYS_PINS_MAX)
		return (0);
	memcpy(pt, KEYS_PINS_MAGIC, 8);
	le_put32(pt + 8, p->neras);
	le_put32(pt + 12, p->npins);
	n = 16;
	for (i = 0; i < p->neras; i++, n += KEYS_PINS_ERA_LEN) {
		memcpy(pt + n, p->era[i].manifest, KEYS_PLACE_KEY_LEN);
		memcpy(pt + n + KEYS_PLACE_KEY_LEN, p->era[i].names,
		    KEYS_PLACE_KEY_LEN);
	}
	for (i = 0; i < p->npins; i++, n += KEYS_PIN_LEN) {
		if (p->pin[i].era >= p->neras ||
		    !copy_name_ok(p->pin[i].name, KEYS_COPY_NAME_LEN) ||
		    p->pin[i].name[KEYS_COPY_NAME_LEN] != '\0')
			goto out;
		memcpy(pt + n, p->pin[i].name, KEYS_COPY_NAME_LEN);
		memcpy(pt + n + KEYS_COPY_NAME_LEN, p->pin[i].sha,
		    KEYS_PLACE_MAN_HASH_LEN);
		le_put32(pt + n + KEYS_COPY_NAME_LEN + KEYS_PLACE_MAN_HASH_LEN,
		    p->pin[i].era);
	}
	if (cap >= n + KEYS_BLOB_OVERHEAD)
		rv = keys_blob_seal(key, KEYS_PINS_NAME, pt, n, out, cap);
out:
	explicit_bzero(pt, sizeof(pt));
	return (rv);
}

int
keys_pins_open(const uint8_t key[KEYS_PLACE_KEY_LEN], uint8_t *in,
    size_t len, struct keys_pins *p)
{
	uint8_t		*pt;
	size_t		 ptlen, n;
	uint32_t	 i;
	int		 rv = -1;

	memset(p, 0, sizeof(*p));
	if (keys_blob_open(key, KEYS_PINS_NAME, in, len, &pt, &ptlen) != 0)
		return (-1);
	if (ptlen < 16 || memcmp(pt, KEYS_PINS_MAGIC, 8) != 0 ||
	    (p->neras = le_get32(pt + 8)) > KEYS_PINS_ERAS ||
	    (p->npins = le_get32(pt + 12)) > KEYS_PINS_MAX ||
	    ptlen != 16 + (size_t)p->neras * KEYS_PINS_ERA_LEN +
	    (size_t)p->npins * KEYS_PIN_LEN)
		goto out;
	n = 16;
	for (i = 0; i < p->neras; i++, n += KEYS_PINS_ERA_LEN) {
		memcpy(p->era[i].manifest, pt + n, KEYS_PLACE_KEY_LEN);
		memcpy(p->era[i].names, pt + n + KEYS_PLACE_KEY_LEN,
		    KEYS_PLACE_KEY_LEN);
	}
	for (i = 0; i < p->npins; i++, n += KEYS_PIN_LEN) {
		memcpy(p->pin[i].name, pt + n, KEYS_COPY_NAME_LEN);
		p->pin[i].name[KEYS_COPY_NAME_LEN] = '\0';
		memcpy(p->pin[i].sha, pt + n + KEYS_COPY_NAME_LEN,
		    KEYS_PLACE_MAN_HASH_LEN);
		p->pin[i].era = le_get32(pt + n + KEYS_COPY_NAME_LEN +
		    KEYS_PLACE_MAN_HASH_LEN);
		if (p->pin[i].era >= p->neras ||
		    !copy_name_ok(p->pin[i].name, KEYS_COPY_NAME_LEN))
			goto out;
	}
	rv = 0;
out:
	explicit_bzero(pt, ptlen);
	if (rv != 0)
		explicit_bzero(p, sizeof(*p));
	return (rv);
}

const struct keys_pins_era *
keys_pins_key(const struct keys_pins *p, const char *name,
    const uint8_t sha[KEYS_PLACE_MAN_HASH_LEN])
{
	uint32_t	i;

	for (i = 0; i < p->npins; i++)
		if (strcmp(p->pin[i].name, name) == 0 &&
		    memcmp(p->pin[i].sha, sha, KEYS_PLACE_MAN_HASH_LEN) == 0)
			return (&p->era[p->pin[i].era]);
	return (NULL);
}

int
keys_pins_era(struct keys_pins *p, const uint8_t manifest[KEYS_PLACE_KEY_LEN],
    const uint8_t names[KEYS_PLACE_KEY_LEN])
{
	uint32_t	i;

	for (i = 0; i < p->neras; i++)
		if (memcmp(p->era[i].manifest, manifest,
		    KEYS_PLACE_KEY_LEN) == 0)
			return ((int)i);
	if (p->neras == KEYS_PINS_ERAS)
		return (-1);
	memcpy(p->era[p->neras].manifest, manifest, KEYS_PLACE_KEY_LEN);
	memcpy(p->era[p->neras].names, names, KEYS_PLACE_KEY_LEN);
	return ((int)p->neras++);
}

int
keys_pins_add(struct keys_pins *p, const char *name,
    const uint8_t sha[KEYS_PLACE_MAN_HASH_LEN], uint32_t era)
{
	struct keys_pin	*q;

	if (p->npins == KEYS_PINS_MAX || era >= p->neras ||
	    strlen(name) != KEYS_COPY_NAME_LEN ||
	    !copy_name_ok(name, KEYS_COPY_NAME_LEN))
		return (-1);
	q = &p->pin[p->npins++];
	memcpy(q->name, name, KEYS_COPY_NAME_LEN + 1);
	memcpy(q->sha, sha, KEYS_PLACE_MAN_HASH_LEN);
	q->era = era;
	return (0);
}

size_t
keys_place_header(const struct keys_place *p, const char *pass,
    uint8_t *out, size_t cap)
{
	struct keys_wrap	kw;
	uint8_t			id[KEYS_ID_LEN];
	size_t			rv = 0;

	if (cap < KEYS_PLACE_HDR_LEN || pass == NULL || pass[0] == '\0')
		return (0);
	memset(out, 0, KEYS_PLACE_HDR_LEN);
	memcpy(out, KEYS_PLACE_MAGIC, 8);
	le_put32(out + 8, KEYS_PLACE_VERSION);
	/* One slot, the username empty: A and B share one place. */
	keys_init(&kw);
	if (keys_random(id, sizeof(id)) != 0 ||
	    keys_set_id(&kw, id, sizeof(id)) != 0 ||
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, p->master, "", pass,
	    KEYS_PLACE_ROUNDS) != 0)
		goto out;
	/* A place's container is not a keys.wrap: the slots alone. */
	keys_wrap_put(&kw, out + HDR_OFF_WRAP);
	if (hdr_seal(p, out) != 0)
		goto out;
	rv = KEYS_PLACE_HDR_LEN;
out:
	explicit_bzero(&kw, sizeof(kw));
	if (rv == 0)
		explicit_bzero(out, KEYS_PLACE_HDR_LEN);
	return (rv);
}

/* The header's sealed part, p's, under p's master, at out. */
static int
hdr_seal(const struct keys_place *p, uint8_t *out)
{
	uint8_t	pt[HDR_PT_LEN];
	size_t	n = 0;
	int	rv = -1;

	memcpy(pt + n, p->manifest, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(pt + n, p->names, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	le_put64(pt + n, p->gen);
	n += 8;
	memcpy(pt + n, p->home, KEYS_HOME_KEY_LEN);
	n += KEYS_HOME_KEY_LEN;
	if (keys_put_str(pt + n, KEYS_DATA_ID_MAX + 1, p->label) == 0 &&
	    keys_blob_seal(p->master, HDR_BLOB, pt, sizeof(pt),
	    out + HDR_OFF_SEALED, HDR_SEALED) == HDR_SEALED)
		rv = 0;
	explicit_bzero(pt, sizeof(pt));
	return (rv);
}

size_t
keys_place_header_beside(const uint8_t *hdr, const struct keys_place *p,
    uint8_t *out, size_t cap)
{
	struct keys_place	q;
	int			ok;

	if (cap < KEYS_PLACE_HDR_LEN)
		return (0);
	/* hdr's container holds p's master: its sealed part opens under it. */
	ok = keys_place_open(hdr, KEYS_PLACE_HDR_LEN, NULL, p->master,
	    &q) == 0;
	explicit_bzero(&q, sizeof(q));
	if (!ok)
		return (0);
	memcpy(out, hdr, HDR_OFF_SEALED);
	if (hdr_seal(p, out) != 0) {
		explicit_bzero(out, KEYS_PLACE_HDR_LEN);
		return (0);
	}
	return (KEYS_PLACE_HDR_LEN);
}

/*
 * The header's container, the place's own: one slot at the place's
 * rounds, refused before any bcrypt_pbkdf otherwise, so a header the place
 * shaped cannot make the box hash eight times or at 8 rounds.  0, or -1.
 */
static int
hdr_wrap(const uint8_t *hdr, struct keys_wrap *kw)
{
	if (keys_wrap_get(kw, hdr + HDR_OFF_WRAP) != 0 || kw->nslots != 1 ||
	    kw->slot[0].type != KEYS_SLOT_PASSWORD ||
	    kw->slot[0].rounds != KEYS_PLACE_ROUNDS)
		return (-1);
	return (0);
}

int
keys_place_open(const uint8_t *hdr, size_t len, const char *pass,
    const uint8_t master[KEYS_PLACE_KEY_LEN], struct keys_place *p)
{
	struct keys_wrap	 kw;
	uint8_t			 sealed[HDR_SEALED], *pt;
	size_t			 ptlen, n;
	int			 rv = -1;

	memset(p, 0, sizeof(*p));
	memset(&kw, 0, sizeof(kw));
	if (len != KEYS_PLACE_HDR_LEN ||
	    !file_head_ok(hdr, KEYS_PLACE_MAGIC, KEYS_PLACE_VERSION))
		return (-1);
	if (pass != NULL) {
		if (hdr_wrap(hdr, &kw) != 0 ||
		    keys_unwrap(&kw, "", pass, p->master) != 0)
			goto out;
	} else
		memcpy(p->master, master, KEYS_PLACE_KEY_LEN);
	memcpy(sealed, hdr + HDR_OFF_SEALED, sizeof(sealed));
	if (keys_blob_open(p->master, HDR_BLOB, sealed, sizeof(sealed), &pt,
	    &ptlen) != 0 || ptlen != HDR_PT_LEN)
		goto out;
	n = 0;
	memcpy(p->manifest, pt + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(p->names, pt + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	p->gen = le_get64(pt + n);
	n += 8;
	memcpy(p->home, pt + n, KEYS_HOME_KEY_LEN);
	n += KEYS_HOME_KEY_LEN;
	if (keys_get_str(pt + n, KEYS_DATA_ID_MAX + 1, p->label) != 0 ||
	    p->label[0] == '\0' || p->gen == 0)
		goto out;
	rv = 0;
out:
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(sealed, sizeof(sealed));
	if (rv != 0)
		explicit_bzero(p, sizeof(*p));
	return (rv);
}

int
keys_place_verify(const uint8_t *hdr, size_t len, const struct keys_place *p)
{
	struct keys_wrap	kw;
	struct keys_place	q;
	int			rv = -1;

	memset(&kw, 0, sizeof(kw));
	if (keys_place_open(hdr, len, NULL, p->master, &q) == 0 &&
	    hdr_wrap(hdr, &kw) == 0 && q.gen == p->gen &&
	    memcmp(q.manifest, p->manifest, sizeof(q.manifest)) == 0 &&
	    memcmp(q.names, p->names, sizeof(q.names)) == 0)
		rv = 0;
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(&q, sizeof(q));
	return (rv);
}

/* A copy's name: KEYS_COPY_NAME_LEN lowercase hex digits. */
static int
copy_name_ok(const char *s, size_t len)
{
	size_t	i;

	for (i = 0; i < len; i++)
		if (!((s[i] >= '0' && s[i] <= '9') ||
		    (s[i] >= 'a' && s[i] <= 'f')))
			return (0);
	return (1);
}

int
keys_place_hdr_none(const uint8_t h[KEYS_PLACE_HDR_LEN])
{
	size_t	i;
	uint8_t	o = 0;

	for (i = 0; i < KEYS_PLACE_HDR_LEN; i++)
		o |= h[i];
	return (o == 0);
}

/* The record's anchor, KEYS_PLACE_ANCHOR_LEN bytes at out; none: zeros. */
static int
anchor_build(const struct keys_place_anchor *a, uint8_t *out)
{
	uint8_t	*p = out;

	memset(out, 0, KEYS_PLACE_ANCHOR_LEN);
	if (a->copy[0] == '\0')
		return (0);
	if (strlen(a->copy) != KEYS_COPY_NAME_LEN ||
	    !copy_name_ok(a->copy, KEYS_COPY_NAME_LEN) || a->seq == 0 ||
	    a->btime_ns >= 1000000000U)
		return (-1);
	memcpy(p, a->copy, KEYS_COPY_NAME_LEN);
	p += KEYS_COPY_NAME_LEN;
	if (keys_put_str(p, 16, a->hour) != 0 || a->hour[0] == '\0')
		return (-1);
	p += 16;
	le_put64(p, a->seq);
	p += 8;
	memcpy(p, a->man, KEYS_PLACE_MAN_HASH_LEN);
	p += KEYS_PLACE_MAN_HASH_LEN;
	le_put64(p, a->ino);
	le_put64(p + 8, a->size);
	le_put64(p + 16, (uint64_t)a->btime);
	le_put32(p + 24, a->btime_ns);
	return (0);
}

static int
anchor_parse(const uint8_t *in, struct keys_place_anchor *a)
{
	static const uint8_t	zero[KEYS_PLACE_ANCHOR_LEN];
	const uint8_t		*p = in;

	memset(a, 0, sizeof(*a));
	if (memcmp(in, zero, sizeof(zero)) == 0)
		return (0);
	if (!copy_name_ok((const char *)p, KEYS_COPY_NAME_LEN))
		return (-1);
	memcpy(a->copy, p, KEYS_COPY_NAME_LEN);
	p += KEYS_COPY_NAME_LEN;
	if (keys_get_str(p, 16, a->hour) != 0 || a->hour[0] == '\0')
		return (-1);
	p += 16;
	if ((a->seq = le_get64(p)) == 0)
		return (-1);
	p += 8;
	memcpy(a->man, p, KEYS_PLACE_MAN_HASH_LEN);
	p += KEYS_PLACE_MAN_HASH_LEN;
	a->ino = le_get64(p);
	a->size = le_get64(p + 8);
	a->btime = (int64_t)le_get64(p + 16);
	a->btime_ns = le_get32(p + 24);
	if (a->btime_ns >= 1000000000U || le_get32(p + 28) != 0)
		return (-1);
	return (0);
}

/*
 * The record, KEYS_PLACE_REC_LEN bytes:
 *   0 version u32   4 kind u32   8 flags u32   12 zero u32
 *  16 addr[KEYS_PLACE_ADDR_MAX]  user[KEYS_PLACE_USER_MAX]
 *     pass[KEYS_PLACE_PASS_MAX]
 *     master, old, manifest, names [KEYS_PLACE_KEY_LEN each]  gen u64
 *     screen[KEYS_SCREEN_HASH_LEN]  scrubbed s64
 *     the anchor: copy[KEYS_COPY_NAME_LEN] (hex, or zeros)  hour[16]
 *     seq u64  man[KEYS_PLACE_MAN_HASH_LEN]  ino u64  size u64
 *     btime s64  btime_ns u32  zero u32
 *     hdr[KEYS_PLACE_HDR_LEN]: the current header, zeros in a record
 *     made before it was kept
 *     the settings, KEYS_SETTINGS_LEN: speed, profile, natural, tap,
 *     left, rate u8  delay u16  cursor u16  uplink u8  devvm u8, zeros
 *     to 16,
 *     the phrase's time s64 (SET_PHRASE), then zeros
 *     old_manifest, old_names [KEYS_PLACE_KEY_LEN each] (version 3)
 *     the Wi-Fi networks, KEYS_WIFI_LEN (WIFI_OFF, version 4)
 * All zeros: none.  None with F11's switch, a setting, the phrase's time
 * or a network set: version, kind 0, the TM flags, the settings block,
 * the networks, the rest zeros.
 */
#define SET_OFF		(KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN)
#define OLD_OFF		KEYS_PLACE_REC_V2_LEN
#define SET_USED	12
#define SET_PHRASE	16	/* the block's room: the phrase's time */
#define SET_PHRASE_LEN	8
/*
 * Then the Wi-Fi networks, KEYS_WIFI_SLOTS slots: ssid_len u8,
 * ssid[KEYS_WIFI_SSID_MAX], flags u8, pass_len u8,
 * pass[KEYS_WIFI_PASS_MAX], each past its length zeros.
 */
#define WIFI_OFF	KEYS_PLACE_REC_V3_LEN

/* Whether w is a slot a record holds: empty, all zeros, or a network. */
static int
wifi_ok(const struct keys_wifi *w)
{
	static const struct keys_wifi	zero;
	size_t				i, n = strnlen(w->pass,
					    sizeof(w->pass));

	if (w->ssid_len == 0)
		return (memcmp(w, &zero, sizeof(zero)) == 0);
	if (w->ssid_len > KEYS_WIFI_SSID_MAX ||
	    (w->flags & ~(KEYS_WIFI_HIDDEN | KEYS_WIFI_SAE)) != 0 ||
	    n < KEYS_WIFI_PASS_MIN || n > ((w->flags & KEYS_WIFI_SAE) != 0 ?
	    KEYS_WIFI_PASS_MAX : KEYS_WIFI_PSK_MAX))
		return (0);
	for (i = w->ssid_len; i < KEYS_WIFI_SSID_MAX; i++)
		if (w->ssid[i] != 0)
			return (0);
	for (i = 0; i < n; i++)
		if (w->pass[i] < 0x20 || w->pass[i] > 0x7e)
			return (0);
	for (; i < sizeof(w->pass); i++)
		if (w->pass[i] != '\0')
			return (0);
	return (1);
}

/* The networks into their block, zeroed first; 1 when one is set. */
static int
wifi_build(const struct keys_wifi *w, uint8_t *p)
{
	size_t	i, n;
	int	any = 0;

	memset(p, 0, KEYS_WIFI_LEN);
	for (i = 0; i < KEYS_WIFI_SLOTS; i++, p += KEYS_WIFI_SLOT_LEN) {
		if (w[i].ssid_len == 0)
			continue;
		n = strlen(w[i].pass);
		p[0] = w[i].ssid_len;
		memcpy(p + 1, w[i].ssid, KEYS_WIFI_SSID_MAX);
		p[1 + KEYS_WIFI_SSID_MAX] = w[i].flags;
		p[2 + KEYS_WIFI_SSID_MAX] = (uint8_t)n;
		memcpy(p + 3 + KEYS_WIFI_SSID_MAX, w[i].pass, n);
		any = 1;
	}
	return (any);
}

/* The block into w: 0, or -1 for a slot no record holds. */
static int
wifi_parse(const uint8_t *p, struct keys_wifi *w)
{
	size_t	i, k;

	for (i = 0; i < KEYS_WIFI_SLOTS; i++, p += KEYS_WIFI_SLOT_LEN) {
		w[i].ssid_len = p[0];
		memcpy(w[i].ssid, p + 1, KEYS_WIFI_SSID_MAX);
		w[i].flags = p[1 + KEYS_WIFI_SSID_MAX];
		if (p[2 + KEYS_WIFI_SSID_MAX] > KEYS_WIFI_PASS_MAX)
			return (-1);
		memcpy(w[i].pass, p + 3 + KEYS_WIFI_SSID_MAX,
		    p[2 + KEYS_WIFI_SSID_MAX]);
		/* A byte past its length is no slot of ours. */
		if (strnlen(w[i].pass, KEYS_WIFI_PASS_MAX) !=
		    p[2 + KEYS_WIFI_SSID_MAX] || !wifi_ok(&w[i]))
			return (-1);
		for (k = 3 + KEYS_WIFI_SSID_MAX + p[2 + KEYS_WIFI_SSID_MAX];
		    k < KEYS_WIFI_SLOT_LEN; k++)
			if (p[k] != 0)
				return (-1);
	}
	return (0);
}

int
keys_settings_ok(const struct keys_settings *s)
{
	return (s->speed <= KEYS_SET_SPEED_MAX &&
	    s->profile <= KEYS_SET_ADAPTIVE && s->natural <= KEYS_SET_ON &&
	    s->tap <= KEYS_SET_ON && s->left <= KEYS_SET_ON &&
	    s->rate <= KEYS_SET_RATE_MAX && (s->delay == 0 ||
	    (s->delay >= KEYS_SET_DELAY_MIN &&
	    s->delay <= KEYS_SET_DELAY_MAX)) && (s->cursor == 0 ||
	    (s->cursor >= KEYS_SET_CURSOR_MIN &&
	    s->cursor <= KEYS_SET_CURSOR_MAX)) &&
	    s->uplink <= KEYS_SET_UPLINK_MAX && s->devvm <= KEYS_SET_ON);
}

/* The settings into their block, zeroed first; 1 when one is set. */
static int
settings_build(const struct keys_settings *s, uint8_t *p)
{
	static const uint8_t	zero[SET_USED];

	memset(p, 0, KEYS_SETTINGS_LEN);
	p[0] = s->speed;
	p[1] = s->profile;
	p[2] = s->natural;
	p[3] = s->tap;
	p[4] = s->left;
	p[5] = s->rate;
	p[6] = (uint8_t)s->delay;
	p[7] = (uint8_t)(s->delay >> 8);
	p[8] = (uint8_t)s->cursor;
	p[9] = (uint8_t)(s->cursor >> 8);
	p[10] = s->uplink;
	p[11] = s->devvm;
	return (memcmp(p, zero, sizeof(zero)) != 0);
}

static int
settings_parse(const uint8_t *p, struct keys_settings *s)
{
	static const uint8_t	zero[KEYS_SETTINGS_LEN - SET_PHRASE -
				    SET_PHRASE_LEN];

	s->speed = p[0];
	s->profile = p[1];
	s->natural = p[2];
	s->tap = p[3];
	s->left = p[4];
	s->rate = p[5];
	s->delay = (uint16_t)(p[6] | p[7] << 8);
	s->cursor = (uint16_t)(p[8] | p[9] << 8);
	s->uplink = p[10];
	s->devvm = p[11];
	if (memcmp(p + SET_USED, zero, SET_PHRASE - SET_USED) != 0 ||
	    memcmp(p + SET_PHRASE + SET_PHRASE_LEN, zero, sizeof(zero)) != 0 ||
	    !keys_settings_ok(s))
		return (-1);
	return (0);
}

/* The TM flags as a record holds them: TM_ON only with TM_SET. */
static int
tm_ok(uint32_t flags)
{
	return ((flags & KEYS_PLACE_TM) != KEYS_PLACE_TM_ON);
}

int
keys_place_rec_build(const struct keys_place_rec *r, uint8_t *out)
{
	size_t	n = 0;

	memset(out, 0, KEYS_PLACE_REC_LEN);
	if ((r->flags & ~KEYS_PLACE_FLAGS) != 0 || !tm_ok(r->flags) ||
	    !keys_settings_ok(&r->settings) || r->phrase < 0)
		return (-1);
	for (n = 0; n < KEYS_WIFI_SLOTS; n++)
		if (!wifi_ok(&r->wifi[n]))
			return (-1);
	n = 0;
	if (r->kind == KEYS_PLACE_NONE) {
		if ((r->flags & ~KEYS_PLACE_TM) != 0)
			return (-1);
		if ((settings_build(&r->settings, out + SET_OFF) |
		    wifi_build(r->wifi, out + WIFI_OFF)) || r->flags != 0 ||
		    r->phrase != 0) {
			le_put64(out + SET_OFF + SET_PHRASE,
			    (uint64_t)r->phrase);
			le_put32(out, KEYS_PLACE_REC_VERSION);
			le_put32(out + 8, r->flags);
		}
		return (0);
	}
	if (r->kind > KEYS_PLACE_DIR)
		return (-1);
	le_put32(out, KEYS_PLACE_REC_VERSION);
	le_put32(out + 4, r->kind);
	le_put32(out + 8, r->flags);
	n = 16;
	if (keys_put_str(out + n, KEYS_PLACE_ADDR_MAX, r->addr) != 0 ||
	    keys_put_str(out + n + KEYS_PLACE_ADDR_MAX, KEYS_PLACE_USER_MAX,
	    r->user) != 0 || keys_put_str(out + n + KEYS_PLACE_ADDR_MAX +
	    KEYS_PLACE_USER_MAX, KEYS_PLACE_PASS_MAX, r->pass) != 0) {
		explicit_bzero(out, KEYS_PLACE_REC_LEN);
		return (-1);
	}
	n += KEYS_PLACE_ADDR_MAX + KEYS_PLACE_USER_MAX + KEYS_PLACE_PASS_MAX;
	memcpy(out + n, r->place.master, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(out + n, r->old, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(out + n, r->place.manifest, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(out + n, r->place.names, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	le_put64(out + n, r->place.gen);
	n += 8;
	memcpy(out + n, r->screen, KEYS_SCREEN_HASH_LEN);
	n += KEYS_SCREEN_HASH_LEN;
	if (r->scrubbed < 0) {
		explicit_bzero(out, KEYS_PLACE_REC_LEN);
		return (-1);
	}
	le_put64(out + n, (uint64_t)r->scrubbed);
	n += 8;
	if (anchor_build(&r->anchor, out + n) != 0 || (keys_place_hdr_none(
	    r->hdr) ? (r->flags & KEYS_PLACE_PENDING) != 0 :
	    keys_place_verify(r->hdr, KEYS_PLACE_HDR_LEN, &r->place) != 0)) {
		explicit_bzero(out, KEYS_PLACE_REC_LEN);
		return (-1);
	}
	n += KEYS_PLACE_ANCHOR_LEN;
	memcpy(out + n, r->hdr, KEYS_PLACE_HDR_LEN);
	(void)settings_build(&r->settings, out + SET_OFF);
	le_put64(out + SET_OFF + SET_PHRASE, (uint64_t)r->phrase);
	memcpy(out + OLD_OFF, r->old_manifest, KEYS_PLACE_KEY_LEN);
	memcpy(out + OLD_OFF + KEYS_PLACE_KEY_LEN, r->old_names,
	    KEYS_PLACE_KEY_LEN);
	(void)wifi_build(r->wifi, out + WIFI_OFF);
	return (0);
}

int
keys_place_rec_parse(const uint8_t *in, size_t len, struct keys_place_rec *r)
{
	static const uint8_t	zero[KEYS_PLACE_REC_LEN];
	size_t			n;
	uint32_t		v = len == KEYS_PLACE_REC_LEN ? 4 :
				    len == KEYS_PLACE_REC_V3_LEN ? 3 :
				    len == KEYS_PLACE_REC_V2_LEN ? 2 :
				    len == KEYS_PLACE_REC_V1_LEN ? 1 : 0;
	int			v2 = v >= 2;

	memset(r, 0, sizeof(*r));
	if (v == 0)
		return (-1);
	if (memcmp(in, zero, len) == 0)
		return (0);		/* none */
	/* A slot that does not read is no record: the passwords in it. */
	if (le_get32(in) != v || (v == 4 && wifi_parse(in + WIFI_OFF,
	    r->wifi) != 0) ||
	    (r->kind = le_get32(in + 4)) > KEYS_PLACE_DIR ||
	    ((r->flags = le_get32(in + 8)) & ~KEYS_PLACE_FLAGS) != 0 ||
	    !tm_ok(r->flags) || le_get32(in + 12) != 0)
		goto bad;
	/*
	 * Settings that do not read are the defaults, the rest kept; a
	 * phrase's time that does not read, never shown.
	 */
	if (v2 && settings_parse(in + SET_OFF, &r->settings) != 0)
		memset(&r->settings, 0, sizeof(r->settings));
	if (v2 && (r->phrase = (int64_t)le_get64(in + SET_OFF +
	    SET_PHRASE)) < 0)
		r->phrase = 0;
	/*
	 * None, F11's switch, a setting, the phrase's time or a network set:
	 * those and nothing else.
	 */
	if (r->kind == KEYS_PLACE_NONE) {
		if ((r->flags & ~KEYS_PLACE_TM) != 0 ||
		    memcmp(in + 16, zero, SET_OFF - 16) != 0 || (v >= 3 &&
		    memcmp(in + OLD_OFF, zero, 2 * KEYS_PLACE_KEY_LEN) != 0) ||
		    (r->flags == 0 &&
		    (!v2 || memcmp(in + SET_OFF, zero, KEYS_SETTINGS_LEN) == 0) &&
		    (v < 4 || memcmp(in + WIFI_OFF, zero, KEYS_WIFI_LEN) == 0)))
			goto bad;
		return (0);
	}
	n = 16;
	if (keys_get_str(in + n, KEYS_PLACE_ADDR_MAX, r->addr) != 0 ||
	    keys_get_str(in + n + KEYS_PLACE_ADDR_MAX, KEYS_PLACE_USER_MAX,
	    r->user) != 0 || keys_get_str(in + n + KEYS_PLACE_ADDR_MAX +
	    KEYS_PLACE_USER_MAX, KEYS_PLACE_PASS_MAX, r->pass) != 0 ||
	    r->addr[0] == '\0')
		goto bad;
	n += KEYS_PLACE_ADDR_MAX + KEYS_PLACE_USER_MAX + KEYS_PLACE_PASS_MAX;
	memcpy(r->place.master, in + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(r->old, in + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(r->place.manifest, in + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	memcpy(r->place.names, in + n, KEYS_PLACE_KEY_LEN);
	n += KEYS_PLACE_KEY_LEN;
	if ((r->place.gen = le_get64(in + n)) == 0)
		goto bad;
	n += 8;
	memcpy(r->screen, in + n, KEYS_SCREEN_HASH_LEN);
	n += KEYS_SCREEN_HASH_LEN;
	if ((r->scrubbed = (int64_t)le_get64(in + n)) < 0)
		goto bad;
	n += 8;
	if (anchor_parse(in + n, &r->anchor) != 0)
		goto bad;
	n += KEYS_PLACE_ANCHOR_LEN;
	memcpy(r->hdr, in + n, KEYS_PLACE_HDR_LEN);
	if (v >= 3) {
		memcpy(r->old_manifest, in + OLD_OFF, KEYS_PLACE_KEY_LEN);
		memcpy(r->old_names, in + OLD_OFF + KEYS_PLACE_KEY_LEN,
		    KEYS_PLACE_KEY_LEN);
	}
	/* Always a header while pending. */
	if (keys_place_hdr_none(r->hdr) && (r->flags & KEYS_PLACE_PENDING))
		goto bad;
	return (0);
bad:
	explicit_bzero(r, sizeof(*r));
	return (-1);
}

void
keys_chunk_hash(const void *buf, size_t len, uint8_t out[KEYS_CHUNK_HASH_LEN])
{
	uint8_t	dg[KEYS_HASH_LEN];

	keys_hash(dg, buf, len);
	memcpy(out, dg, KEYS_CHUNK_HASH_LEN);
}

void
keys_place_man_hash(const void *sealed, size_t len,
    uint8_t out[KEYS_PLACE_MAN_HASH_LEN])
{
	keys_hash(out, sealed, len);
}

uint32_t
keys_manifest_shift(uint64_t size)
{
	uint32_t	sh;

	for (sh = KEYS_CHUNK_SHIFT_MIN; sh <= KEYS_CHUNK_SHIFT_MAX; sh++)
		if (keys_manifest_nchunks(size, sh) <= KEYS_MANIFEST_CHUNKS_MAX)
			return (sh);
	return (0);
}

uint64_t
keys_manifest_nchunks(uint64_t size, uint32_t shift)
{
	return ((size >> shift) + ((size & ((1ULL << shift) - 1)) != 0));
}

void
keys_manifest_run(const uint8_t *runs, uint32_t i, uint64_t *off,
    uint64_t *len)
{
	*off = le_get64(runs + 16 * (size_t)i);
	*len = le_get64(runs + 16 * (size_t)i + 8);
}

static void
walk_init(struct keys_chunk_walk *w, const void *runs, int host,
    uint32_t nruns, uint32_t shift)
{
	memset(w, 0, sizeof(*w));
	w->runs = runs;
	w->host = host;
	w->nruns = nruns;
	w->shift = shift;
	w->c = 1;		/* past b: no run begun */
	w->last = UINT64_MAX;
}

void
keys_chunk_walk_init(struct keys_chunk_walk *w, const uint8_t *runs,
    uint32_t nruns, uint32_t shift)
{
	walk_init(w, runs, 0, nruns, shift);
}

int
keys_chunk_walk_next(struct keys_chunk_walk *w, uint64_t *c, uint64_t *k)
{
	const uint64_t	*hr = w->runs;
	uint64_t	 off, len, a;

	while (w->c > w->b) {
		if (w->i == w->nruns)
			return (0);
		if (w->host) {
			off = hr[2 * (size_t)w->i];
			len = hr[2 * (size_t)w->i + 1];
		} else
			keys_manifest_run(w->runs, w->i, &off, &len);
		w->i++;
		if (len == 0)
			continue;
		a = off >> w->shift;
		w->b = (off + len - 1) >> w->shift;
		/* The chunk the run before ended in: walked already. */
		w->c = a == w->last ? a + 1 : a;
	}
	*c = w->c++;
	*k = w->k++;
	w->last = *c;
	return (1);
}

/* The chunks touched, the hashes a manifest of these runs holds. */
static uint64_t
touched_of(const void *runs, int host, uint32_t nruns, uint32_t shift)
{
	struct keys_chunk_walk	w;
	uint64_t		c, k, n = 0;

	walk_init(&w, runs, host, nruns, shift);
	while (keys_chunk_walk_next(&w, &c, &k))
		n++;
	return (n);
}

uint64_t
keys_manifest_touched(const uint64_t *runs, uint32_t nruns, uint32_t shift)
{
	return (touched_of(runs, 1, nruns, shift));
}

size_t
keys_manifest_len(uint32_t nruns, uint64_t size, uint32_t shift,
    uint64_t touched)
{
	if (nruns > KEYS_MANIFEST_RUNS_MAX || shift < KEYS_CHUNK_SHIFT_MIN ||
	    shift > KEYS_CHUNK_SHIFT_MAX ||
	    keys_manifest_nchunks(size, shift) > KEYS_MANIFEST_CHUNKS_MAX ||
	    touched > keys_manifest_nchunks(size, shift))
		return (0);
	return (MAN_HDR_LEN + (size_t)nruns * 16 +
	    (size_t)touched * KEYS_CHUNK_HASH_LEN);
}

/*
 * The manifest's plaintext:
 *   0 magic "SWMMANI1"  8 version u32  12 nruns u32  16 hour[16]
 *  32 seq u64  40 size u64  48 shift u32  52 zero[12]
 *  64 runs (off u64, len u64) ...  then one hash for each chunk a run
 *  touches, in chunk order, 1 << shift bytes each, the last one short.
 */
size_t
keys_manifest_build(const struct keys_manifest *m, const uint64_t *runs,
    const uint8_t *chunks, uint8_t *out, size_t cap)
{
	struct keys_chunk_walk	w;
	uint64_t		c, k;
	size_t			len, i, at;

	if ((len = keys_manifest_len(m->nruns, m->size, m->shift,
	    keys_manifest_touched(runs, m->nruns, m->shift))) == 0 ||
	    cap < len || strlen(m->hour) >= sizeof(m->hour))
		return (0);
	memset(out, 0, MAN_HDR_LEN);
	memcpy(out, KEYS_MANIFEST_MAGIC, 8);
	le_put32(out + 8, KEYS_PLACE_VERSION);
	le_put32(out + 12, m->nruns);
	memcpy(out + 16, m->hour, strlen(m->hour));
	le_put64(out + 32, m->seq);
	le_put64(out + 40, m->size);
	le_put32(out + 48, m->shift);
	for (i = 0; i < 2 * (size_t)m->nruns; i++)
		le_put64(out + MAN_HDR_LEN + 8 * i, runs[i]);
	/* Inside the size: no hash read past the table given. */
	for (i = 0; i < m->nruns; i++)
		if (runs[2 * i] > m->size || runs[2 * i + 1] > m->size -
		    runs[2 * i]) {
			explicit_bzero(out, len);
			return (0);
		}
	at = MAN_HDR_LEN + 16 * (size_t)m->nruns;
	walk_init(&w, runs, 1, m->nruns, m->shift);
	while (keys_chunk_walk_next(&w, &c, &k))
		memcpy(out + at + k * KEYS_CHUNK_HASH_LEN,
		    chunks + c * KEYS_CHUNK_HASH_LEN, KEYS_CHUNK_HASH_LEN);
	return (len);
}

int
keys_manifest_parse(const uint8_t *pt, size_t len, struct keys_manifest *m,
    const uint8_t **runs, const uint8_t **chunks)
{
	static const uint8_t	zero[12];
	uint64_t		end = 0, off, rl;
	uint32_t		i;

	memset(m, 0, sizeof(*m));
	if (len < MAN_HDR_LEN || memcmp(pt, KEYS_MANIFEST_MAGIC, 8) != 0 ||
	    le_get32(pt + 8) != KEYS_PLACE_VERSION ||
	    memcmp(pt + 52, zero, sizeof(zero)) != 0 ||
	    memchr(pt + 16, '\0', sizeof(m->hour)) == NULL)
		return (-1);
	m->nruns = le_get32(pt + 12);
	memcpy(m->hour, pt + 16, sizeof(m->hour));
	m->seq = le_get64(pt + 32);
	m->size = le_get64(pt + 40);
	m->shift = le_get32(pt + 48);
	/* The one chunk the size gives: never another, nor one past 16 TiB. */
	if (m->shift == 0 || m->shift != keys_manifest_shift(m->size))
		return (-1);
	/* The runs' bytes there before they are read. */
	if (m->nruns > KEYS_MANIFEST_RUNS_MAX ||
	    len < MAN_HDR_LEN + 16 * (size_t)m->nruns)
		return (-1);
	/* The runs in order, apart, inside the size. */
	for (i = 0; i < m->nruns; i++) {
		keys_manifest_run(pt + MAN_HDR_LEN, i, &off, &rl);
		if (rl == 0 || off < end || off > m->size ||
		    rl > m->size - off)
			return (-1);
		end = off + rl;
	}
	/* One hash for each chunk the runs touch, no more, no fewer. */
	if (keys_manifest_len(m->nruns, m->size, m->shift,
	    touched_of(pt + MAN_HDR_LEN, 0, m->nruns, m->shift)) != len)
		return (-1);
	*runs = pt + MAN_HDR_LEN;
	*chunks = pt + MAN_HDR_LEN + 16 * (size_t)m->nruns;
	return (0);
}

int
keys_manifest_expand(const struct keys_manifest *m, const uint8_t *runs,
    const uint8_t *chunks, uint8_t *dense)
{
	struct keys_chunk_walk	w;
	uint64_t		c, k, n;

	n = keys_manifest_nchunks(m->size, m->shift);
	memset(dense, 0, (size_t)n * KEYS_CHUNK_HASH_LEN);
	keys_chunk_walk_init(&w, runs, m->nruns, m->shift);
	while (keys_chunk_walk_next(&w, &c, &k)) {
		if (c >= n)
			return (-1);
		memcpy(dense + c * KEYS_CHUNK_HASH_LEN,
		    chunks + k * KEYS_CHUNK_HASH_LEN, KEYS_CHUNK_HASH_LEN);
	}
	return (0);
}

int
keys_wifi_pmk(const struct keys_wifi *w, uint8_t out[KEYS_WIFI_PMK_LEN])
{
	if (w->ssid_len == 0 || !wifi_ok(w))
		return (-1);
	return (pkcs5_pbkdf2(w->pass, strlen(w->pass), w->ssid, w->ssid_len,
	    out, KEYS_WIFI_PMK_LEN, 4096) == 0 ? 0 : -1);
}

/*
 * A world's file: its parts' names, each 7 letters, so with the id in
 * hex inside a blob key's name, and where each part sits.
 */
#define WORLD_HOME	"world-h"
#define WORLD_PHRASE	"world-p"
#define WORLD_BODY	"world-b"
#define WORLD_NAME_MAX	(sizeof(WORLD_HOME) + 2 * KEYS_WORLD_ID_LEN)
_Static_assert(sizeof(WORLD_PHRASE) == sizeof(WORLD_HOME) &&
    sizeof(WORLD_BODY) == sizeof(WORLD_HOME),
    "every world part's name is WORLD_NAME_MAX long");
_Static_assert(WORLD_NAME_MAX - 1 <= KEYS_COPY_NAME_LEN,
    "a world part's name fits keys_blob_key");
#define WORLD_OFF_ID	16
#define WORLD_SEALED_M	(KEYS_MASTER_LEN + KEYS_BLOB_OVERHEAD)
#define WORLD_OFF_HOME	KEYS_WORLD_HEAD_LEN
#define WORLD_OFF_PHR	(WORLD_OFF_HOME + WORLD_SEALED_M)
#define WORLD_OFF_BODY	(WORLD_OFF_PHR + WORLD_SEALED_M)
#define WORLD_BODY_PT	KEYS_WORLD_PT_LEN
#define WORLD_PT_GEN	0
#define WORLD_PT_LEN	8
_Static_assert(WORLD_OFF_ID + KEYS_WORLD_ID_LEN == KEYS_WORLD_HEAD_LEN &&
    WORLD_PT_LEN + 4 == KEYS_WORLD_BODY_HDR,
    "the world's file's fields are not its documented layout");
_Static_assert(WORLD_OFF_BODY + WORLD_BODY_PT + KEYS_BLOB_OVERHEAD ==
    KEYS_WORLD_LEN, "the world's file is not its documented length");

/* A part's name: its own, then the file's id in hex. */
static void
world_name(char out[WORLD_NAME_MAX], const char *part, const uint8_t *id)
{
	static const char	hex[] = "0123456789abcdef";
	size_t			n = strlen(part), i;

	memcpy(out, part, n);
	for (i = 0; i < KEYS_WORLD_ID_LEN; i++) {
		out[n++] = hex[id[i] >> 4];
		out[n++] = hex[id[i] & 0xf];
	}
	out[n] = '\0';
}

size_t
keys_world_seal(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t home[KEYS_HOME_KEY_LEN], uint64_t gen,
    uint8_t pt[KEYS_WORLD_PT_LEN], size_t bodylen, uint8_t *out, size_t cap)
{
	uint8_t		hkey[KEYS_MASTER_LEN], pkey[KEYS_MASTER_LEN];
	uint8_t		phrase[KEYS_PHRASE_KEY_LEN];
	uint8_t		*id = out + WORLD_OFF_ID;
	char		nh[WORLD_NAME_MAX], np[WORLD_NAME_MAX];
	char		nb[WORLD_NAME_MAX];
	size_t		rv = 0, i;
	uint8_t		any = 0;

	/* A home key of zeros is no key: anyone would open the master. */
	for (i = 0; i < KEYS_HOME_KEY_LEN; i++)
		any |= home[i];
	if (cap < KEYS_WORLD_LEN || bodylen > KEYS_WORLD_BODY_LEN || any == 0)
		return (0);
	memset(out, 0, KEYS_WORLD_LEN);
	if (keys_random(id, KEYS_WORLD_ID_LEN) != 0) {
		explicit_bzero(out, KEYS_WORLD_LEN);
		return (0);
	}
	memcpy(out, KEYS_WORLD_MAGIC, KEYS_WORLD_MAGIC_LEN);
	le_put32(out + 8, KEYS_WORLD_VERSION);
	world_name(nh, WORLD_HOME, id);
	world_name(np, WORLD_PHRASE, id);
	world_name(nb, WORLD_BODY, id);
	le_put64(pt + WORLD_PT_GEN, gen);
	le_put32(pt + WORLD_PT_LEN, (uint32_t)bodylen);
	keys_world_home_key(home, hkey);
	keys_phrase_key(master, phrase);
	keys_world_phrase_key(phrase, pkey);
	explicit_bzero(phrase, sizeof(phrase));
	if (keys_blob_seal(hkey, nh, master, KEYS_MASTER_LEN,
	    out + WORLD_OFF_HOME, WORLD_SEALED_M) == WORLD_SEALED_M &&
	    keys_blob_seal(pkey, np, master, KEYS_MASTER_LEN,
	    out + WORLD_OFF_PHR, WORLD_SEALED_M) == WORLD_SEALED_M &&
	    keys_blob_seal(master, nb, pt, KEYS_WORLD_PT_LEN,
	    out + WORLD_OFF_BODY, KEYS_WORLD_LEN - WORLD_OFF_BODY) ==
	    KEYS_WORLD_LEN - WORLD_OFF_BODY)
		rv = KEYS_WORLD_LEN;
	explicit_bzero(hkey, sizeof(hkey));
	explicit_bzero(pkey, sizeof(pkey));
	if (rv == 0)
		explicit_bzero(out, KEYS_WORLD_LEN);
	return (rv);
}

int
keys_world_open(const uint8_t *in, size_t len,
    const uint8_t home[KEYS_HOME_KEY_LEN],
    const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
    uint8_t master[KEYS_MASTER_LEN], uint64_t *gen, uint8_t *body,
    size_t cap, size_t *bodylen)
{
	static uint8_t	buf[KEYS_WORLD_LEN];
	uint8_t		key[KEYS_MASTER_LEN], *pt;
	char		name[WORLD_NAME_MAX];
	size_t		ptlen, off, n;
	int		rv = -1;

	explicit_bzero(master, KEYS_MASTER_LEN);
	explicit_bzero(body, cap);
	*gen = 0;
	*bodylen = 0;
	if ((home == NULL && phrase == NULL) || len != KEYS_WORLD_LEN ||
	    cap < KEYS_WORLD_BODY_LEN)
		return (-1);
	if (!file_head_ok(in, KEYS_WORLD_MAGIC, KEYS_WORLD_VERSION))
		return (memcmp(in, KEYS_WORLD_MAGIC, KEYS_WORLD_MAGIC_LEN) ==
		    0 && le_get32(in + 8) != KEYS_WORLD_VERSION ? -2 : -1);
	memcpy(buf, in, KEYS_WORLD_LEN);
	if (home != NULL) {
		keys_world_home_key(home, key);
		world_name(name, WORLD_HOME, buf + WORLD_OFF_ID);
		off = WORLD_OFF_HOME;
	} else {
		keys_world_phrase_key(phrase, key);
		world_name(name, WORLD_PHRASE, buf + WORLD_OFF_ID);
		off = WORLD_OFF_PHR;
	}
	if (keys_blob_open(key, name, buf + off, WORLD_SEALED_M, &pt,
	    &ptlen) != 0 || ptlen != KEYS_MASTER_LEN)
		goto out;
	memcpy(master, pt, KEYS_MASTER_LEN);
	world_name(name, WORLD_BODY, buf + WORLD_OFF_ID);
	if (keys_blob_open(master, name, buf + WORLD_OFF_BODY,
	    KEYS_WORLD_LEN - WORLD_OFF_BODY, &pt, &ptlen) != 0 ||
	    ptlen != WORLD_BODY_PT ||
	    (n = le_get32(pt + WORLD_PT_LEN)) > KEYS_WORLD_BODY_LEN)
		goto out;
	*gen = le_get64(pt + WORLD_PT_GEN);
	memcpy(body, pt + KEYS_WORLD_BODY_HDR, n);
	*bodylen = n;
	rv = 0;
out:
	explicit_bzero(buf, sizeof(buf));
	explicit_bzero(key, sizeof(key));
	if (rv != 0) {
		explicit_bzero(master, KEYS_MASTER_LEN);
		explicit_bzero(body, KEYS_WORLD_BODY_LEN);
	}
	return (rv);
}

/* The body's parts, where each starts. */
#define STATE_OFF_REC	4
#define STATE_OFF_CONF	(STATE_OFF_REC + KEYS_PLACE_REC_LEN)
_Static_assert(KEYS_WORLD_STATE_MAX <= KEYS_WORLD_BODY_LEN,
    "a world's state fits its file's body");

/* A config as the body carries it: no fstab, no firmware, boot zeros. */
static void
state_config(const struct keys_world_state *s, struct keys_config *c)
{
	static const uint8_t	boot[KEYS_CONFIG_BOOT_LEN];

	memset(c, 0, sizeof(*c));
	c->f[KEYS_CONFIG_CONF] = s->conf;
	c->len[KEYS_CONFIG_CONF] = s->conflen;
	c->f[KEYS_CONFIG_HOST] = s->host;
	c->len[KEYS_CONFIG_HOST] = s->hostlen;
	c->f[KEYS_CONFIG_BOOT] = boot;
	c->len[KEYS_CONFIG_BOOT] = sizeof(boot);
}

size_t
keys_world_state_build(struct keys_world_state *s, uint8_t *out,
    size_t cap)
{
	struct keys_config	c;
	struct keys_place_rec	*r = &s->rec;
	size_t			n;

	if (cap < KEYS_WORLD_STATE_MAX || s->conflen > sizeof(s->conf) ||
	    s->hostlen > sizeof(s->host))
		return (0);
	/* What is this box's or this moment's stays behind. */
	r->flags &= KEYS_PLACE_TM;
	explicit_bzero(r->old, sizeof(r->old));
	explicit_bzero(r->old_manifest, sizeof(r->old_manifest));
	explicit_bzero(r->old_names, sizeof(r->old_names));
	explicit_bzero(r->screen, sizeof(r->screen));
	r->scrubbed = 0;
	memset(&r->anchor, 0, sizeof(r->anchor));
	state_config(s, &c);
	le_put32(out, KEYS_WORLD_STATE_VERSION);
	if (keys_place_rec_build(r, out + STATE_OFF_REC) != 0 ||
	    (n = keys_config_build(&c, out + STATE_OFF_CONF + 4,
	    cap - STATE_OFF_CONF - 4)) == 0) {
		explicit_bzero(out, KEYS_WORLD_STATE_MAX);
		return (0);
	}
	le_put32(out + STATE_OFF_CONF, (uint32_t)n);
	return (STATE_OFF_CONF + 4 + n);
}

int
keys_world_state_parse(const uint8_t *in, size_t len,
    struct keys_world_state *s)
{
	static const uint8_t	zero_boot[KEYS_CONFIG_BOOT_LEN];
	struct keys_config	c;
	size_t			n;

	memset(s, 0, sizeof(*s));
	if (len < STATE_OFF_CONF + 4 ||
	    le_get32(in) != KEYS_WORLD_STATE_VERSION ||
	    keys_place_rec_parse(in + STATE_OFF_REC, KEYS_PLACE_REC_LEN,
	    &s->rec) != 0 || (n = le_get32(in + STATE_OFF_CONF)) !=
	    len - STATE_OFF_CONF - 4 ||
	    keys_config_parse(in + STATE_OFF_CONF + 4, n, &c) != 0 ||
	    c.len[KEYS_CONFIG_FSTAB] != 0 || c.len[KEYS_CONFIG_FW] != 0 ||
	    memcmp(c.f[KEYS_CONFIG_BOOT], zero_boot, sizeof(zero_boot)) != 0) {
		explicit_bzero(s, sizeof(*s));
		return (-1);
	}
	s->conflen = c.len[KEYS_CONFIG_CONF];
	memcpy(s->conf, c.f[KEYS_CONFIG_CONF], s->conflen);
	s->hostlen = c.len[KEYS_CONFIG_HOST];
	memcpy(s->host, c.f[KEYS_CONFIG_HOST], s->hostlen);
	return (0);
}
