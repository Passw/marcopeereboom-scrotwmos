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
 * test_keys_place -- a backup place's keys (lib/libkeys/keys_place.c,
 * doc/design-timemachine-place.md, "Tests"): the header made, opened by
 * the password and by the record's place master, and refused for a
 * wrong password, a wrong master, a second slot, other rounds and a
 * byte changed; a new place master at a password change, the old header
 * still the old one's; the record in the store, none all zeros, and its
 * refusals; a manifest built, sealed under its copy's name, refused under
 * another, and its parse's refusals; the copies' names and the record's
 * blob name.  Links libkeys.
 */

#include "lib/libkeys/keys.h"
#include "tally.h"

#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	60
/* The record's current header: before the settings, its last block. */
#define REC_HDR		(KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN - \
			    KEYS_PLACE_HDR_LEN)


static uint8_t	home[KEYS_HOME_KEY_LEN];

static int
same_place(const struct keys_place *a, const struct keys_place *b)
{
	return (memcmp(a->master, b->master, KEYS_PLACE_KEY_LEN) == 0 &&
	    memcmp(a->manifest, b->manifest, KEYS_PLACE_KEY_LEN) == 0 &&
	    memcmp(a->names, b->names, KEYS_PLACE_KEY_LEN) == 0 &&
	    a->gen == b->gen && memcmp(a->home, b->home,
	    KEYS_HOME_KEY_LEN) == 0 && strcmp(a->label, b->label) == 0);
}

static int
is_zero(const void *p, size_t len)
{
	const uint8_t	*c = p;
	size_t		 i;

	for (i = 0; i < len; i++)
		if (c[i] != 0)
			return (0);
	return (1);
}

static void
test_header(void)
{
	static uint8_t		hdr[KEYS_PLACE_HDR_LEN];
	static uint8_t		old[KEYS_PLACE_HDR_LEN];
	static uint8_t		bad[KEYS_PLACE_HDR_LEN];
	struct keys_place	p, q;
	struct keys_wrap	kw;
	uint8_t			master[KEYS_PLACE_KEY_LEN];
	uint8_t			mkey[KEYS_PLACE_KEY_LEN];

	memset(home, 0x5a, sizeof(home));
	tally_check(keys_place_new(&p, home, "home-marco") == 0 && p.gen == 1,
	    "header: a new place, generation 1");
	tally_check(keys_place_header(&p, "pw", hdr, sizeof(hdr)) ==
	    KEYS_PLACE_HDR_LEN, "header: made");
	tally_check(keys_place_open(hdr, sizeof(hdr), "pw", NULL, &q) == 0 &&
	    same_place(&p, &q), "header: opened by the password, all of it");
	tally_check(keys_place_open(hdr, sizeof(hdr), "nope", NULL, &q) == -1 &&
	    is_zero(&q, sizeof(q)), "header: a wrong password, nothing out");
	tally_check(keys_place_open(hdr, sizeof(hdr), NULL, p.master,
	    &q) == 0 &&
	    same_place(&p, &q), "header: opened by the record's place master");
	memset(master, 1, sizeof(master));
	tally_check(keys_place_open(hdr, sizeof(hdr), NULL, master, &q) == -1,
	    "header: a wrong place master, refused");
	tally_check(keys_place_open(hdr, sizeof(hdr) - 1, "pw", NULL, &q) == -1,
	    "header: short, refused");

	/* A header the place shaped: a second slot, other rounds. */
	memcpy(bad, hdr, sizeof(bad));
	tally_check(keys_deserialize(&kw, bad + 16, KEYS_WRAP_WIRE_LEN) == 0 &&
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, p.master, "", "x", 8) == 1 &&
	    keys_serialize(&kw, bad + 16, KEYS_WRAP_WIRE_LEN) ==
	    KEYS_WRAP_WIRE_LEN && keys_place_open(bad, sizeof(bad), "pw", NULL,
	    &q) == -1, "header: two slots, refused");
	memcpy(bad, hdr, sizeof(bad));
	tally_check(keys_deserialize(&kw, bad + 16, KEYS_WRAP_WIRE_LEN) == 0 &&
	    keys_rewrap(&kw, 0, p.master, "", "pw", 8) == 0 &&
	    keys_serialize(&kw, bad + 16, KEYS_WRAP_WIRE_LEN) ==
	    KEYS_WRAP_WIRE_LEN && keys_place_open(bad, sizeof(bad), "pw", NULL,
	    &q) == -1, "header: 8 rounds, not the place's, refused");
	tally_check(keys_place_verify(bad, sizeof(bad), &p) == -1,
	    "verify: its sealed part whole, its container of 8 rounds: "
	    "refused");
	memcpy(bad, hdr, sizeof(bad));
	bad[sizeof(bad) - 20] ^= 1;
	tally_check(keys_place_open(bad, sizeof(bad), "pw", NULL, &q) == -1,
	    "header: a byte of its sealed part changed, refused");
	tally_check(keys_place_verify(bad, sizeof(bad), &p) == -1,
	    "verify: a byte of its sealed part changed, refused");

	/* The monitor's check, no password: the record's master and gen. */
	tally_check(keys_place_verify(hdr, sizeof(hdr), &p) == 0,
	    "verify: the header the record's, no password");
	tally_check(keys_place_verify(hdr, sizeof(hdr) - 1, &p) == -1,
	    "verify: short, refused");
	q = p;
	q.gen = 5;
	tally_check(keys_place_header(&q, "pw", bad, sizeof(bad)) ==
	    KEYS_PLACE_HDR_LEN && keys_place_verify(bad, sizeof(bad), &p) == -1,
	    "verify: the record's master, another generation: refused");
	q = p;
	q.names[0] ^= 1;
	tally_check(keys_place_verify(hdr, sizeof(hdr), &q) == -1,
	    "verify: a names key not the record's, refused");

	/*
	 * A header beside it, no password: the same password opens it to
	 * its own keys and label; another master is refused.
	 */
	{
		static uint8_t		side[KEYS_PLACE_HDR_LEN];
		struct keys_place	s;
		uint8_t			sk[KEYS_HOME_KEY_LEN];

		memset(sk, 0x5a, sizeof(sk));
		tally_check(keys_place_new(&s, sk, "share-label") == 0 &&
		    (memcpy(s.master, p.master, sizeof(s.master)), 1) &&
		    keys_place_header_beside(hdr, &s, side, sizeof(side)) ==
		    KEYS_PLACE_HDR_LEN && keys_place_open(side, sizeof(side),
		    "pw", NULL, &q) == 0 && same_place(&s, &q) &&
		    keys_place_verify(side, sizeof(side), &s) == 0,
		    "beside: the same password opens the share's own keys");
		tally_check(keys_place_open(hdr, sizeof(hdr), "pw", NULL,
		    &q) == 0 && same_place(&p, &q),
		    "beside: the session's header still its own");
		s.master[0] ^= 1;
		tally_check(keys_place_header_beside(hdr, &s, side,
		    sizeof(side)) == 0, "beside: another master refused");
		explicit_bzero(&s, sizeof(s));
	}

	/* A password change: a new place master, one more generation. */
	memcpy(old, hdr, sizeof(old));
	memcpy(master, p.master, sizeof(master));
	memcpy(mkey, p.manifest, sizeof(mkey));
	tally_check(keys_place_rekey(&p) == 0 && p.gen == 2 &&
	    memcmp(master, p.master, sizeof(master)) != 0 &&
	    memcmp(mkey, p.manifest, sizeof(mkey)) == 0 &&
	    keys_place_header(&p, "new", hdr, sizeof(hdr)) ==
	    KEYS_PLACE_HDR_LEN && keys_place_open(hdr, sizeof(hdr), "new",
	    NULL, &q) == 0 && same_place(&p, &q),
	    "rekey: a new master and generation, the manifest key kept, the "
	    "new header opens");
	tally_check(keys_place_open(old, sizeof(old), "pw", NULL, &q) == 0 &&
	    q.gen == 1 && keys_place_open(old, sizeof(old), NULL, p.master,
	    &q) == -1, "rekey: the old header the old one's, generation 1");
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(&q, sizeof(q));
}

/*
 * Pins (D19 overturned): sealed under a manifest key, opened by it alone;
 * a pinned copy's era key found by its name and manifest hash, never by
 * another hash or name; a rotation changes the manifest and names keys.
 */
static void
test_pins(void)
{
	static struct keys_pins	p, q;
	static uint8_t		buf[KEYS_PINS_PT_MAX + KEYS_BLOB_OVERHEAD];
	struct keys_place	pl, was;
	uint8_t			k1[KEYS_PLACE_KEY_LEN], k2[KEYS_PLACE_KEY_LEN];
	uint8_t			old[KEYS_PLACE_KEY_LEN], sha[64], bad[64];
	uint8_t			hk[KEYS_HOME_KEY_LEN];
	char			name[KEYS_COPY_NAME_LEN + 1];
	size_t			n;
	int			e;

	memset(k1, 0x11, sizeof(k1));
	memset(k2, 0x22, sizeof(k2));
	memset(old, 0x33, sizeof(old));
	memset(sha, 0x44, sizeof(sha));
	memset(bad, 0x45, sizeof(bad));
	memset(&p, 0, sizeof(p));
	(void)keys_copy_name(k1, "20261105T09Z", name);
	tally_check((e = keys_pins_era(&p, old, k2)) == 0 &&
	    keys_pins_era(&p, old, k2) == 0 && keys_pins_add(&p, name, sha,
	    (uint32_t)e) == 0 && keys_pins_add(&p, "nothex", sha, 0) == -1 &&
	    keys_pins_add(&p, name, sha, 5) == -1,
	    "pins: an era added once, a copy pinned to it, a bad name or era "
	    "refused");
	n = keys_pins_seal(k1, &p, buf, sizeof(buf));
	tally_check(n > 0 && keys_pins_open(k1, buf, n, &q) == 0 &&
	    q.neras == 1 && q.npins == 1 && memcmp(q.era[0].names, k2,
	    sizeof(k2)) == 0 && keys_pins_key(&q, name, sha) !=
	    NULL && memcmp(keys_pins_key(&q, name, sha)->manifest, old,
	    sizeof(old)) == 0 && keys_pins_key(&q, name, bad) == NULL,
	    "pins: sealed and opened, the era's key by name and hash alone");
	n = keys_pins_seal(k1, &p, buf, sizeof(buf));
	tally_check(n > 0 && keys_pins_open(k2, buf, n, &q) == -1,
	    "pins: another manifest key opens them not");
	memset(hk, 0x5a, sizeof(hk));
	tally_check(keys_place_new(&pl, hk, "label") == 0 &&
	    (was = pl, keys_place_rotate(&pl)) == 0 && pl.gen == was.gen + 1 &&
	    memcmp(pl.master, was.master, sizeof(pl.master)) != 0 &&
	    memcmp(pl.manifest, was.manifest, sizeof(pl.manifest)) != 0 &&
	    memcmp(pl.names, was.names, sizeof(pl.names)) != 0 &&
	    memcmp(pl.home, was.home, sizeof(pl.home)) == 0,
	    "rotate: a new master, manifest and names key, the home key kept");
	explicit_bzero(&pl, sizeof(pl));
	explicit_bzero(&was, sizeof(was));
}

static void
test_record(void)
{
	static uint8_t		buf[KEYS_PLACE_REC_LEN];
	static uint8_t		other[KEYS_PLACE_HDR_LEN];
	struct keys_place_rec	r, s;
	struct keys_place	q;

	memset(&r, 0, sizeof(r));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    is_zero(buf, sizeof(buf)) &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE, "record: none, all zeros");
	r.flags = KEYS_PLACE_TM_SET | KEYS_PLACE_TM_ON;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    !is_zero(buf, sizeof(buf)) &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE && s.flags == r.flags,
	    "record: none, the switch set on, back as it was");
	r.flags = KEYS_PLACE_TM_ON;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: none, the switch on but not set, refused");
	r.flags = KEYS_PLACE_UNCLEAN;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: none, a flag of a place's, refused");
	r.flags = KEYS_PLACE_TM_SET;
	(void)keys_place_rec_build(&r, buf);
	buf[100] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1 &&
	    s.flags == 0,
	    "record: none, a byte past its flags not zero, refused");
	memset(buf, 0, sizeof(buf));
	buf[0] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "record: none, a version and no flag, refused");
	r.flags = 0;
	r.kind = KEYS_PLACE_SMB;
	(void)snprintf(r.addr, sizeof(r.addr), "smb://nas/backup/marco");
	(void)snprintf(r.user, sizeof(r.user), "marco");
	(void)snprintf(r.pass, sizeof(r.pass), "secret");
	(void)keys_place_new(&r.place, home, "home-marco");
	memset(r.screen, 7, sizeof(r.screen));
	r.flags = KEYS_PLACE_PENDING | KEYS_PLACE_UNCLEAN;
	memset(r.old, 4, sizeof(r.old));
	memset(r.old_manifest, 5, sizeof(r.old_manifest));
	memset(r.old_names, 6, sizeof(r.old_names));
	(void)keys_place_header(&r.place, "pw", r.hdr, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == r.kind &&
	    strcmp(s.addr, r.addr) == 0 && strcmp(s.pass, r.pass) == 0 &&
	    memcmp(s.place.master, r.place.master, KEYS_PLACE_KEY_LEN) == 0 &&
	    memcmp(s.place.names, r.place.names, KEYS_PLACE_KEY_LEN) == 0 &&
	    s.place.gen == 1 && memcmp(s.screen, r.screen,
	    sizeof(r.screen)) == 0 &&
	    s.flags == (KEYS_PLACE_PENDING | KEYS_PLACE_UNCLEAN) &&
	    memcmp(s.old, r.old, sizeof(r.old)) == 0 &&
	    memcmp(s.old_manifest, r.old_manifest,
	    sizeof(r.old_manifest)) == 0 &&
	    memcmp(s.old_names, r.old_names, sizeof(r.old_names)) == 0 &&
	    memcmp(s.hdr, r.hdr, sizeof(r.hdr)) == 0,
	    "record: an SMB place, a change pending, unclean, the era before "
	    "it kept, back as it was");
	/* Version 3, written before the networks were kept: its era read. */
	buf[0] = 3;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V3_LEN, &s) == 0 &&
	    memcmp(s.old_manifest, r.old_manifest,
	    sizeof(r.old_manifest)) == 0 && s.kind == r.kind &&
	    keys_place_rec_parse(buf, KEYS_PLACE_REC_LEN, &s) == -1,
	    "record: version 3, its length, its era before read; its version "
	    "at version 4's length refused");
	buf[0] = KEYS_PLACE_REC_VERSION;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V3_LEN, &s) == -1,
	    "record: version 4 at version 3's length, refused");
	/* Version 2, written before the era was kept: read with none. */
	buf[0] = 2;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V2_LEN, &s) == 0 &&
	    is_zero(s.old_manifest, sizeof(s.old_manifest)) &&
	    s.kind == r.kind && keys_place_rec_parse(buf,
	    KEYS_PLACE_REC_V3_LEN, &s) == -1, "record: version 2, its length, "
	    "read with no era before; its version at version 3's length "
	    "refused");
	buf[0] = KEYS_PLACE_REC_VERSION;
	memcpy(other, r.hdr, sizeof(other));
	memset(r.hdr, 0, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: pending with no header, refused");
	r.flags = 0;
	memcpy(r.hdr, other, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 && s.flags == 0 &&
	    memcmp(s.hdr, r.hdr, sizeof(r.hdr)) == 0,
	    "record: no change pending, the current header kept, back as it "
	    "was");
	memset(r.hdr, 0x33, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: a header of no place, refused");
	q = r.place;
	(void)keys_place_rekey(&q);
	(void)keys_place_header(&q, "pw", r.hdr, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: a header of another generation, refused");
	memcpy(r.hdr, other, sizeof(r.hdr));
	r.flags = KEYS_PLACE_PENDING;
	(void)keys_place_rec_build(&r, buf);
	memset(buf + REC_HDR, 0, KEYS_PLACE_HDR_LEN);
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "record: pending, its header gone, refused");
	r.flags = 0;
	(void)keys_place_rec_build(&r, buf);
	memset(buf + REC_HDR, 0, KEYS_PLACE_HDR_LEN);
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    keys_place_hdr_none(s.hdr), "record: made before it kept the "
	    "header (none, not pending): read, its header none");
	memset(r.hdr, 0, sizeof(r.hdr));
	r.flags = 0x10;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: a flag not one, refused");
	r.flags = KEYS_PLACE_TM_ON;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: the switch on but not set, refused");
	r.flags = KEYS_PLACE_TM_SET;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.flags == KEYS_PLACE_TM_SET && s.kind == KEYS_PLACE_SMB,
	    "record: a place with the switch set off, back as it was");
	r.flags = 0;
	(void)keys_place_rec_build(&r, buf);
	buf[4] = 9;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1 &&
	    s.kind == 0,
	    "record: a kind not one, refused, nothing out");
	(void)keys_place_rec_build(&r, buf);
	buf[12] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1 &&
	    s.kind == 0,
	    "record: its zero word not zero, refused");
	/* The address at 16, the flags and the zero word before it intact. */
	(void)keys_place_rec_build(&r, buf);
	memset(buf + 16, 'a', KEYS_PLACE_ADDR_MAX);
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1 &&
	    s.kind == 0,
	    "record: an address with no NUL, refused");
	memset(r.addr, 'a', sizeof(r.addr) - 1);
	r.addr[sizeof(r.addr) - 1] = '\0';
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    strcmp(s.addr, r.addr) == 0,
	    "record: the longest address, back whole");

	/* The last scrub's time: kept, and never before the epoch. */
	r.scrubbed = 1792900000;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.scrubbed == r.scrubbed,
	    "record: the last scrub's time, back as it was");
	r.scrubbed = -1;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: a scrub before the epoch, refused");
	r.scrubbed = 0;
	(void)keys_place_rec_build(&r, buf);
	buf[REC_HDR -
	    KEYS_PLACE_ANCHOR_LEN - 1] = 0x80;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "record: a scrub time with its sign bit set, refused");

	/* The anchor's fields (D21). */
	(void)snprintf(r.addr, sizeof(r.addr), "usb:1234/backups");
	memset(r.anchor.copy, 'a', KEYS_COPY_NAME_LEN);
	r.anchor.copy[KEYS_COPY_NAME_LEN] = '\0';
	(void)snprintf(r.anchor.hour, sizeof(r.anchor.hour), "20261025T09Z");
	r.anchor.seq = 7;
	memset(r.anchor.man, 0x5a, sizeof(r.anchor.man));
	r.anchor.ino = 131;
	r.anchor.size = 1ULL << 34;
	r.anchor.btime = 1792900000;
	r.anchor.btime_ns = 999999999;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    memcmp(&s.anchor, &r.anchor, sizeof(r.anchor)) == 0,
	    "record: the anchor's fields, back as they were");
	r.anchor.copy[3] = 'G';
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: an anchor's copy name not hex, refused");
	r.anchor.copy[3] = 'a';
	r.anchor.seq = 0;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "record: an anchor of sequence 0, refused");
	r.anchor.seq = 7;
	(void)keys_place_rec_build(&r, buf);
	buf[REC_HDR - 1] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "record: the anchor's zero word not zero, refused");
	memset(&r.anchor, 0, sizeof(r.anchor));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.anchor.copy[0] == '\0',
	    "record: no anchor yet, back none");
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&s, sizeof(s));
}

/* The anchor's name: a point's length, no point's, no other home's. */
static void
test_anchor_name(void)
{
	uint8_t	m[KEYS_MASTER_LEN], o[KEYS_MASTER_LEN];
	char	a[KEYS_POINT_NAME_LEN + 1], b[KEYS_POINT_NAME_LEN + 1];
	char	c[KEYS_POINT_NAME_LEN + 1], d[KEYS_POINT_NAME_LEN + 1];

	memset(m, 1, sizeof(m));
	memset(o, 2, sizeof(o));
	tally_check(keys_anchor_name(m, "home-marco", a) == 0 &&
	    strlen(a) == KEYS_POINT_NAME_LEN &&
	    keys_anchor_name(m, "home-marco", b) == 0 && strcmp(a, b) == 0 &&
	    keys_anchor_name(m, "home-ab", c) == 0 && strcmp(a, c) != 0 &&
	    keys_anchor_name(o, "home-marco", d) == 0 && strcmp(a, d) != 0 &&
	    keys_point_name(m, "home-marco", "anchor", b) == 0 &&
	    strcmp(a, b) != 0,
	    "anchor name: a point's length, its own, per home and master");
	tally_check(keys_anchor_name(m, "", a) == -1 && a[0] == '\0' &&
	    keys_anchor_name(m, "a b", a) == -1,
	    "anchor name: no label, or one with a space, refused");
}

/*
 * The runs' one decoder and one walk: a chunk shared with the run before
 * walked once, a run inside a chunk walked already none, each chunk's
 * hash the next in the table.
 */
static void
test_walk(void)
{
	static const uint64_t	host[8] = {
		0, 4096, 8192, 1 << 20, (1 << 20) + 4096, 100, 3 << 20, 8192
	};
	struct keys_chunk_walk	w;
	uint8_t			le[sizeof(host)];
	uint64_t		c, k, got[8], off, len;
	size_t			i, n = 0;

	for (i = 0; i < 8; i++)
		for (k = 0; k < 8; k++)
			le[8 * i + k] = (uint8_t)(host[i] >> (8 * k));
	keys_manifest_run(le, 3, &off, &len);
	tally_check(off == 3 << 20 && len == 8192, "walk: a run decoded, le64");
	keys_chunk_walk_init(&w, le, 4, 20);
	while (n < 8 && keys_chunk_walk_next(&w, &c, &k)) {
		got[n++] = c;
		got[n++] = k;
	}
	tally_check(n == 6 && got[0] == 0 && got[1] == 0 && got[2] == 1 &&
	    got[3] == 1 && got[4] == 3 && got[5] == 2 &&
	    !keys_chunk_walk_next(&w, &c, &k), "walk: chunks 0, 1 and 3, "
	    "hashes 0, 1 and 2: the shared chunk and the one inside it once");
	tally_check(keys_manifest_touched(host, 4, 20) == 3,
	    "walk: the build's count, host order, the same");
}

static void
test_manifest(void)
{
	struct keys_manifest	 m, n;
	uint64_t		 runs[4] = { 0, 4096, 3 << 20, 8192 };
	uint8_t			*pt, *sealed, *open, *got;
	uint8_t			 chunks[4 * KEYS_CHUNK_HASH_LEN];
	uint8_t			 key[KEYS_PLACE_KEY_LEN];
	char			 cname[KEYS_COPY_NAME_LEN + 1];
	const uint8_t		*r, *c;
	size_t			 len, slen, olen;

	memset(&m, 0, sizeof(m));
	(void)snprintf(m.hour, sizeof(m.hour), "20261024T20Z");
	m.seq = 3;
	m.size = 3 * KEYS_CHUNK + 8192;		/* four chunks, one short */
	m.nruns = 2;
	m.shift = keys_manifest_shift(m.size);
	memset(chunks, 0, sizeof(chunks));
	keys_chunk_hash("abc", 3, chunks);
	keys_chunk_hash("def", 3, chunks + 3 * KEYS_CHUNK_HASH_LEN);
	len = keys_manifest_len(m.nruns, m.size, m.shift,
	    keys_manifest_touched(runs, m.nruns, m.shift));
	tally_check(m.shift == 20 &&
	    len == 64 + 2 * 16 + 2 * KEYS_CHUNK_HASH_LEN,
	    "manifest: its length, the runs and a hash a chunk they touch");
	pt = malloc(len);
	sealed = malloc(len + KEYS_BLOB_OVERHEAD);
	tally_check(pt != NULL && sealed != NULL &&
	    keys_manifest_build(&m, runs, chunks, pt, len) == len &&
	    keys_manifest_parse(pt, len, &n, &r, &c) == 0 && n.seq == 3 &&
	    n.size == m.size && n.nruns == 2 && n.shift == 20 &&
	    strcmp(n.hour, m.hour) == 0 && memcmp(c, chunks,
	    KEYS_CHUNK_HASH_LEN) == 0 && memcmp(c + KEYS_CHUNK_HASH_LEN,
	    chunks + 3 * KEYS_CHUNK_HASH_LEN, KEYS_CHUNK_HASH_LEN) == 0,
	    "manifest: built and parsed back, the hashes of chunks 0 and 3");
	{
		uint8_t	dense[4 * KEYS_CHUNK_HASH_LEN];

		tally_check(keys_manifest_expand(&n, r, c, dense) == 0 &&
		    memcmp(dense, chunks, sizeof(dense)) == 0,
		    "manifest: expanded, a hash a chunk, zeros for the holes");
	}
	/* Sealed for its copy's name, as keys_copy_name makes one. */
	memset(key, 3, sizeof(key));
	(void)keys_copy_name(key, "20261024T20Z", cname);
	slen = keys_blob_seal(key, cname, pt, len, sealed,
	    len + KEYS_BLOB_OVERHEAD);
	tally_check(slen == len + KEYS_BLOB_OVERHEAD,
	    "manifest: sealed for its copy");
	open = malloc(slen);
	memcpy(open, sealed, slen);
	tally_check(keys_blob_open(key, "beef", open, slen, &got, &olen) == -1,
	    "manifest: under another copy's name, refused");
	memcpy(open, sealed, slen);
	tally_check(keys_blob_open(key, cname, open, slen, &got, &olen) == 0 &&
	    olen == len, "manifest: under its own, opened");
	runs[2] = 2048;			/* the second before the first ends */
	{
		size_t	l2 = keys_manifest_build(&m, runs, chunks, pt, len);

		tally_check(l2 != 0 && keys_manifest_parse(pt, l2, &n, &r,
		    &c) == -1,
		    "manifest: runs out of order, refused");
	}
	runs[2] = 3 << 20;
	runs[3] = m.size;		/* past the size */
	tally_check(keys_manifest_build(&m, runs, chunks, pt, len) == 0,
	    "manifest: a run past the size, refused");
	runs[3] = 8192;
	(void)keys_manifest_build(&m, runs, chunks, pt, len);
	pt[48] = 19;			/* a chunk under 1 MiB */
	tally_check(keys_manifest_parse(pt, len, &n, &r, &c) == -1,
	    "manifest: a shift not one, refused");
	pt[48] = 21;			/* not the size's own chunk */
	tally_check(keys_manifest_parse(pt, len, &n, &r, &c) == -1,
	    "manifest: a shift not the size's, refused");
	tally_check(keys_manifest_build(&m, runs, chunks, pt, len) == len &&
	    keys_manifest_parse(pt, len - 1, &n, &r, &c) == -1,
	    "manifest: a length not its own, refused");
	free(pt);
	free(open);
	free(sealed);

	/*
	 * A 2 TiB image, three data runs: a 2 MiB chunk, three
	 * hashes, a manifest of bytes, not of 2 TiB's chunks.
	 */
	{
		uint64_t	big[6] = { 0, 4096, 1ULL << 40, 3 << 20,
				    (2ULL << 40) - 8192, 8192 };
		uint8_t		*dense, *bpt;
		size_t		 blen;
		uint64_t	 nch, i;
		int		 ok;

		memset(&m, 0, sizeof(m));
		(void)snprintf(m.hour, sizeof(m.hour), "20261024T21Z");
		m.seq = 4;
		m.size = 2ULL << 40;
		m.nruns = 3;
		m.shift = keys_manifest_shift(m.size);
		nch = keys_manifest_nchunks(m.size, m.shift);
		dense = calloc((size_t)nch, KEYS_CHUNK_HASH_LEN);
		blen = keys_manifest_len(m.nruns, m.size, m.shift,
		    keys_manifest_touched(big, m.nruns, m.shift));
		tally_check(m.shift == 21 && nch == 1ULL << 20 && blen == 64 +
		    3 * 16 + 4 * KEYS_CHUNK_HASH_LEN,
		    "manifest: 2 TiB, 2 MiB chunks, four touched, a small one");
		ok = dense != NULL && (bpt = malloc(blen)) != NULL;
		if (ok) {
			for (i = 0; i < nch; i++)
				if (i == 0 || i == (1ULL << 19) ||
				    i == (1ULL << 19) + 1 || i == nch - 1)
					keys_chunk_hash(&i, sizeof(i), dense +
					    i * KEYS_CHUNK_HASH_LEN);
			ok = keys_manifest_build(&m, big, dense, bpt, blen) ==
			    blen && keys_manifest_parse(bpt, blen, &n, &r,
			    &c) == 0 && n.shift == 21;
			memset(dense, 0xee, (size_t)nch * KEYS_CHUNK_HASH_LEN);
			ok = ok && keys_manifest_expand(&n, r, c, dense) == 0;
			for (i = 0; ok && i < nch; i++) {
				uint8_t	want[KEYS_CHUNK_HASH_LEN];

				memset(want, 0, sizeof(want));
				if (i == 0 || i == (1ULL << 19) ||
				    i == (1ULL << 19) + 1 || i == nch - 1)
					keys_chunk_hash(&i, sizeof(i), want);
				ok = memcmp(dense + i * KEYS_CHUNK_HASH_LEN,
				    want, sizeof(want)) == 0;
			}
			free(bpt);
		}
		tally_check(ok,
		    "manifest: 2 TiB built, parsed, expanded back whole");
		free(dense);
		tally_check(keys_manifest_shift(16ULL << 40) == 24 &&
		    keys_manifest_shift((16ULL << 40) + 1) == 0,
		    "manifest: 16 TiB the most, past it refused");
	}
}

static void
test_names(void)
{
	uint8_t	k1[KEYS_PLACE_KEY_LEN], k2[KEYS_PLACE_KEY_LEN];
	uint8_t	master[KEYS_MASTER_LEN];
	char	a[KEYS_COPY_NAME_LEN + 1], b[KEYS_COPY_NAME_LEN + 1];
	char	c[KEYS_COPY_NAME_LEN + 1], d[KEYS_BLOB_NAME_LEN + 1];
	char	e[KEYS_BLOB_NAME_LEN + 1];

	memset(k1, 1, sizeof(k1));
	memset(k2, 2, sizeof(k2));
	tally_check(keys_copy_name(k1, "20261024T20Z", a) == 0 &&
	    strlen(a) == KEYS_COPY_NAME_LEN && keys_copy_name(k1,
	    "20261024T20Z", b) == 0 && strcmp(a, b) == 0,
	    "names: a copy's name, the same each time");
	tally_check(keys_copy_name(k1, "20261024T21Z", b) == 0 && strcmp(a,
	    b) != 0 &&
	    keys_copy_name(k2, "20261024T20Z", c) == 0 && strcmp(a, c) != 0,
	    "names: another hour's, another key's, not it");
	tally_check(keys_copy_name(k1, "", b) == -1 && b[0] == '\0',
	    "names: no hour, refused");
	memset(master, 9, sizeof(master));
	tally_check(keys_blob_name(master, KEYS_BLOB_PLACE, NULL, d) == 0 &&
	    keys_blob_name(master, KEYS_BLOB_SHARE, NULL, e) == 0 &&
	    strcmp(d, e) != 0 && keys_blob_name(master, KEYS_BLOB_PLACE, "u",
	    e) == -1, "names: the record's blob, one per master, its own");
}

/*
 * The world's Wi-Fi networks (version 4): a network back as it went, the
 * rest of its slots empty, alone in a record with no place too; a
 * passphrase too short or not printable, a WPA2 one past 63, an SSID too
 * long, a flag not one, refused; an SAE password to the slot's most
 * kept; a slot's byte past its length, a record refused, nothing out; a
 * version 3 or 2 record reads with none.
 */
static void
test_wifi(void)
{
	static uint8_t			buf[KEYS_PLACE_REC_LEN];
	static struct keys_place_rec	r, s;
	struct keys_wifi		*w = &r.wifi[3];
	uint8_t				pmk[KEYS_WIFI_PMK_LEN];

	memset(&r, 0, sizeof(r));
	memcpy(w->ssid, "home\0net", 8);
	w->ssid_len = 8;
	w->flags = KEYS_WIFI_HIDDEN;
	(void)strlcpy(w->pass, "correct horse battery staple",
	    sizeof(w->pass));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE &&
	    memcmp(&s.wifi[3], w, sizeof(*w)) == 0 && s.wifi[0].ssid_len == 0 &&
	    s.wifi[15].ssid_len == 0,
	    "wifi: a hidden network, its SSID with a NUL, alone: back as it "
	    "went, the other slots empty");
	(void)strlcpy(w->pass, "short", sizeof(w->pass));
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "wifi: a passphrase under 8, refused");
	w->flags = 0;
	memset(w->pass, 'a', KEYS_WIFI_PSK_MAX);
	w->pass[KEYS_WIFI_PSK_MAX] = '\0';
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    strlen(s.wifi[3].pass) == KEYS_WIFI_PSK_MAX,
	    "wifi: a WPA2 passphrase of 63, back");
	w->pass[KEYS_WIFI_PSK_MAX] = 'a';
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "wifi: a WPA2 passphrase of 64, refused");
	w->flags = KEYS_WIFI_SAE;
	memset(w->pass, 'a', KEYS_WIFI_PASS_MAX);
	w->pass[KEYS_WIFI_PASS_MAX] = '\0';
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.wifi[3].flags == KEYS_WIFI_SAE &&
	    strlen(s.wifi[3].pass) == KEYS_WIFI_PASS_MAX,
	    "wifi: an SAE password of the slot's most, back, SAE");
	memset(w->pass, 0, sizeof(w->pass));
	(void)strlcpy(w->pass, "tab\there!", sizeof(w->pass));
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "wifi: a passphrase not printable, refused");
	memset(w->pass, 0, sizeof(w->pass));
	(void)strlcpy(w->pass, "12345678", sizeof(w->pass));
	w->ssid_len = KEYS_WIFI_SSID_MAX + 1;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "wifi: an SSID past 32 bytes, refused");
	w->ssid_len = 8;
	w->flags = 0x4;
	tally_check(keys_place_rec_build(&r, buf) == -1,
	    "wifi: a flag not one, refused");
	w->flags = 0;
	(void)keys_place_rec_build(&r, buf);
	buf[KEYS_PLACE_REC_V3_LEN + 4 * KEYS_WIFI_SLOT_LEN - 1] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1 &&
	    s.wifi[3].ssid_len == 0 && s.wifi[3].pass[0] == '\0',
	    "wifi: a byte past the passphrase, refused, nothing out");
	r.settings.speed = 1;
	(void)keys_place_rec_build(&r, buf);
	buf[0] = 3;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V3_LEN, &s) ==
	    0 && s.settings.speed == 1 && s.wifi[3].ssid_len == 0,
	    "wifi: a version 3 record reads with no network");
	buf[0] = 2;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V2_LEN, &s) ==
	    0 && s.settings.speed == 1 && s.wifi[3].ssid_len == 0,
	    "wifi: a version 2 record reads with no network");
	/* IEEE 802.11i, H.4: "password" on "IEEE". */
	memset(&r, 0, sizeof(r));
	memcpy(r.wifi[0].ssid, "IEEE", 4);
	r.wifi[0].ssid_len = 4;
	(void)strlcpy(r.wifi[0].pass, "password", sizeof(r.wifi[0].pass));
	tally_check(keys_wifi_pmk(&r.wifi[0], pmk) == 0 &&
	    memcmp(pmk, "\xf4\x2c\x6f\xc5\x2d\xf0\xeb\xef\x9e\xbb\x4b\x90"
	    "\xb3\x8a\x5f\x90\x2e\x83\xfe\x1b\x13\x5a\x70\xe2\x3a\xed\x76\x2e"
	    "\x97\x10\xa1\x2e", KEYS_WIFI_PMK_LEN) == 0,
	    "wifi: the PMK of IEEE 802.11i's vector");
	r.wifi[0].ssid_len = 0;
	tally_check(keys_wifi_pmk(&r.wifi[0], pmk) == -1,
	    "wifi: no PMK of an empty slot");
	explicit_bzero(pmk, sizeof(pmk));
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&s, sizeof(s));
}

/* F12's settings (doc/design-settings.md): the record's last block. */
static void
test_settings(void)
{
	static uint8_t		buf[KEYS_PLACE_REC_LEN];
	static const struct {
		size_t		 off;	/* in struct keys_settings */
		size_t		 len;
		unsigned	 bad;
		const char	*what;
	} bad[] = {
		{ offsetof(struct keys_settings, speed), 1, 22, "speed 22" },
		{ offsetof(struct keys_settings, profile), 1, 3, "profile 3" },
		{ offsetof(struct keys_settings, natural), 1, 3, "natural 3" },
		{ offsetof(struct keys_settings, tap), 1, 3, "tap 3" },
		{ offsetof(struct keys_settings, left), 1, 3, "left 3" },
		{ offsetof(struct keys_settings, rate), 1, 101, "rate 101" },
		{ offsetof(struct keys_settings, delay), 2, 99, "delay 99" },
		{ offsetof(struct keys_settings, delay), 2, 2001,
		    "delay 2001" },
		{ offsetof(struct keys_settings, cursor), 2, 15, "cursor 15" },
		{ offsetof(struct keys_settings, cursor), 2, 49, "cursor 49" },
		{ offsetof(struct keys_settings, uplink), 1, 5, "uplink 5" },
		{ offsetof(struct keys_settings, zero), 1, 1, "its zero 1" },
	};
	struct keys_place_rec	r, s;
	struct keys_settings	set;
	uint16_t		v16;
	uint8_t			v8;
	char			what[96];
	size_t			i;

	memset(&set, 0, sizeof(set));
	set.speed = 1;
	set.profile = KEYS_SET_FLAT;
	set.natural = KEYS_SET_ON;
	set.tap = KEYS_SET_OFF;
	set.left = KEYS_SET_ON;
	set.rate = KEYS_SET_RATE_MAX;
	set.delay = KEYS_SET_DELAY_MAX;
	set.cursor = KEYS_SET_CURSOR_MIN;
	set.uplink = KEYS_SET_UPLINK_WIFI_ONLY;
	memset(&r, 0, sizeof(r));
	r.settings = set;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    !is_zero(buf, sizeof(buf)) &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE && s.flags == 0 &&
	    memcmp(&s.settings, &set, sizeof(set)) == 0,
	    "settings: none, a setting set, back as it was");
	r.flags = KEYS_PLACE_TM_SET;
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.flags == r.flags &&
	    memcmp(&s.settings, &set, sizeof(set)) == 0,
	    "settings: none, the switch and a setting set, both back");
	r.flags = 0;
	(void)keys_place_rec_build(&r, buf);
	buf[100] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "settings: none, a byte before the settings not zero, refused");
	(void)keys_place_rec_build(&r, buf);
	buf[KEYS_PLACE_REC_V2_LEN] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "settings: none, an era before set, refused");
	(void)keys_place_rec_build(&r, buf);
	buf[KEYS_PLACE_REC_V2_LEN - 1] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE && is_zero(&s.settings,
	    sizeof(s.settings)), "settings: the block's last byte not zero, "
	    "none read, its settings the defaults");
	(void)keys_place_rec_build(&r, buf);
	buf[0] = 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == -1,
	    "settings: version 1 at version 2's length, refused");
	r.flags = KEYS_PLACE_TM_SET;
	(void)keys_place_rec_build(&r, buf);
	buf[KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN] = KEYS_SET_SPEED_MAX + 1;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.flags == KEYS_PLACE_TM_SET && is_zero(&s.settings,
	    sizeof(s.settings)), "settings: a speed past the most, the "
	    "settings the defaults, the switch kept");
	r.flags = 0;
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		r.settings = set;
		v8 = (uint8_t)bad[i].bad;
		v16 = (uint16_t)bad[i].bad;
		memcpy((uint8_t *)&r.settings + bad[i].off, bad[i].len == 1 ?
		    (void *)&v8 : (void *)&v16, bad[i].len);
		(void)snprintf(what, sizeof(what), "settings: %s, refused",
		    bad[i].what);
		tally_check(keys_settings_ok(&r.settings) == 0 &&
		    keys_place_rec_build(&r, buf) == -1, "%s", what);
	}
	r.settings = set;
	r.kind = KEYS_PLACE_USB;
	(void)snprintf(r.addr, sizeof(r.addr), "usb:1234/backups");
	(void)keys_place_new(&r.place, home, "home-marco");
	(void)keys_place_header(&r.place, "pw", r.hdr, sizeof(r.hdr));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_USB &&
	    memcmp(&s.settings, &set, sizeof(set)) == 0 &&
	    memcmp(s.hdr, r.hdr, sizeof(r.hdr)) == 0,
	    "settings: a place's, its header and settings both back");
	/* The delay. */
	buf[KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN + 7] = 0xff;
	tally_check(keys_place_rec_parse(buf, sizeof(buf), &s) == 0 &&
	    s.kind == KEYS_PLACE_USB && is_zero(&s.settings,
	    sizeof(s.settings)) && memcmp(s.hdr, r.hdr, sizeof(r.hdr)) == 0,
	    "settings: a place's that do not read, the defaults, the place "
	    "kept");
	(void)keys_place_rec_build(&r, buf);
	buf[0] = 1;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN, &s) == 0 &&
	    s.kind == KEYS_PLACE_USB && is_zero(&s.settings,
	    sizeof(s.settings)) && memcmp(s.hdr, r.hdr, sizeof(r.hdr)) == 0,
	    "settings: a version 1 place, read with the defaults");
	buf[0] = KEYS_PLACE_REC_VERSION;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN, &s) == -1,
	    "settings: version 2 at version 1's length, refused");
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN + 1,
	    &s) == -1,
	    "settings: a record of neither length, refused");
	memset(buf, 0, sizeof(buf));
	buf[0] = 1;
	buf[8] = KEYS_PLACE_TM_SET;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN, &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE && s.flags == KEYS_PLACE_TM_SET,
	    "settings: a version 1 none, the switch set, read");
	buf[8] = 0;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN, &s) == -1,
	    "settings: a version 1 none, a version and no flag, refused");
	buf[0] = 0;
	tally_check(keys_place_rec_parse(buf, KEYS_PLACE_REC_V1_LEN, &s) == 0 &&
	    s.kind == KEYS_PLACE_NONE, "settings: a version 1 none, all "
	    "zeros, read");
	memset(&r.settings, 0, sizeof(r.settings));
	tally_check(keys_place_rec_build(&r, buf) == 0 &&
	    is_zero(buf + KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN,
	    KEYS_SETTINGS_LEN), "settings: none set, the block zeros");
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&s, sizeof(s));
}

int
main(void)
{
	tally_plan(120);
	(void)signal(SIGALRM, SIG_DFL);
	(void)alarm(WATCHDOG_S);
	printf("a backup place's keys:\n");
	test_header();
	test_pins();
	test_record();
	test_settings();
	test_wifi();
	test_manifest();
	test_walk();
	test_names();
	test_anchor_name();
	return (tally_done());
}
