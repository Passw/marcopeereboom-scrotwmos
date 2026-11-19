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
 * test_gpu_rom -- a held GPU's ROM record and note
 * (doc/design-gpu-handoff.md, "The record", "The note"):
 * lib/libsession/gpu_rom.c.  The plaintexts built and parsed, and each
 * field that breaks them; sealed and opened with a test master in a
 * scratch directory: no file, a file that does not open, a short file,
 * another GPU's identity, another world's master, a FIFO at the name;
 * the answer for a digest a bit off, a length one off, a source changed,
 * each source against each, with a note and without; the kernel's walk
 * of the images; and no write in gpu_rom.c.
 *
 * usage: test_gpu_rom [path/to/gpu_rom.c]
 */

#define _GNU_SOURCE	/* mkdtemp */

#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/helper.h"
#include "tally.h"

#include <sys/stat.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const struct gpu_rom_id	ada = {
	"0000:01:00.0", 0x10de, 0x28b8, 0x1458, 0x4108
};
static const struct gpu_rom_id	other_gpu = {
	"0000:02:00.0", 0x10de, 0x28b8, 0x1458, 0x4108
};

static void
rec_of(struct gpu_rom_rec *r, uint32_t src)
{
	size_t	i;

	memset(r, 0, sizeof(*r));
	r->id = ada;
	r->src = src;
	if (src != GPU_ROM_SRC_NONE) {
		r->len = 1 << 20;
		r->watched = 62 * 1024;
		for (i = 0; i < GPU_ROM_SHA; i++)
			r->sha[i] = (uint8_t)(i * 7 + 1);
	}
	r->when = 1792000000;
}

static void
test_format(void)
{
	struct gpu_rom_rec	r, p;
	struct gpu_rom_note	n, q;
	uint8_t			b[GPU_ROM_NOTE_LEN];
	char			id[GPU_ROM_ID_LEN];

	printf("the plaintexts:\n");
	tally_check(gpu_rom_ident(&ada, id, sizeof(id)) == 0 &&
	    strcmp(id, "0000:01:00.0 10de:28b8 1458:4108") == 0,
	    "the identity string");
	r.id = ada;
	(void)strlcpy(r.id.addr, "::::::::::::", sizeof(r.id.addr));
	tally_check(gpu_rom_ident(&r.id, id, sizeof(id)) == -1,
	    "an address that is not one: no identity");
	rec_of(&r, GPU_ROM_SRC_CARD);
	gpu_rom_rec_pack(&r, b);
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == 0 &&
	    memcmp(&p.id, &r.id, sizeof(r.id)) == 0 && p.src == r.src &&
	    p.len == r.len && p.watched == r.watched &&
	    memcmp(p.sha, r.sha, GPU_ROM_SHA) == 0 && p.when == r.when,
	    "a record: 104 bytes, built and parsed back");
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN - 1, &p) == -1,
	    "a record one byte short: refused");
	b[0] ^= 1;
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "another magic: refused");
	b[0] ^= 1;
	b[4] = 2;
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "another version: refused");
	b[4] = 1;
	b[103] = 1;
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "a pad byte set: refused");
	b[103] = 0;
	b[40] = 3;
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "an unknown source: refused");
	r.watched = r.len + 1;
	gpu_rom_rec_pack(&r, b);
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "a watched length past the length: refused");
	rec_of(&r, GPU_ROM_SRC_CARD);
	gpu_rom_rec_pack(&r, b);
	memset(b + 8, 'x', 16);
	tally_check(gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "an address with no NUL: refused");

	memset(&n, 0, sizeof(n));
	n.id = ada;
	(void)strlcpy(n.session, "work", sizeof(n.session));
	n.when = 1792000100;
	n.changed = 1;
	memset(n.sha, 0xab, sizeof(n.sha));
	gpu_rom_note_pack(&n, b);
	tally_check(gpu_rom_note_parse(b, GPU_ROM_NOTE_LEN, &q) == 0 &&
	    strcmp(q.session, "work") == 0 && q.changed == 1 &&
	    q.when == n.when && q.sha[31] == 0xab,
	    "a note: 128 bytes, built and parsed back");
	b[40] = '\0';
	tally_check(gpu_rom_note_parse(b, GPU_ROM_NOTE_LEN, &q) == -1,
	    "a note with no session: refused");
	gpu_rom_note_pack(&n, b);
	b[127] = 1;
	tally_check(gpu_rom_note_parse(b, GPU_ROM_NOTE_LEN, &q) == -1,
	    "a note's pad byte set: refused");
}

/* A scratch directory for the sealed files. */
static char	dir[] = "/tmp/test_gpu_rom.XXXXXX";

static int
put_file(int dfd, const char *name, const uint8_t *b, size_t n)
{
	int	fd, ok;

	if ((fd = openat(dfd, name, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0)
		return (-1);
	ok = write(fd, b, n) == (ssize_t)n;
	return (close(fd) == 0 && ok ? 0 : -1);
}

static void
test_reader(void)
{
	uint8_t			master[KEYS_MASTER_LEN], world2[KEYS_MASTER_LEN];
	uint8_t			env[GPU_ROM_NOTE_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			pt[GPU_ROM_REC_LEN];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	char			oname[KEYS_BLOB_NAME_LEN + 1];
	char			id[GPU_ROM_ID_LEN];
	struct gpu_rom_rec	r, got;
	struct gpu_rom_note	n, ngot;
	size_t			len;
	int			dfd;

	printf("the reader:\n");
	if (mkdtemp(dir) == NULL || (dfd = open(dir, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_check(0, "a scratch directory");
		return;
	}
	memset(master, 0x5a, sizeof(master));
	memset(world2, 0x5b, sizeof(world2));
	rec_of(&r, GPU_ROM_SRC_CARD);
	tally_check(gpu_rom_rec_read(dfd, master, &ada, &got) == 1,
	    "no file: \"no recorded ROM\"");
	len = gpu_rom_rec_seal(master, &r, name, env, sizeof(env));
	tally_check(len == GPU_ROM_REC_LEN + KEYS_BLOB_OVERHEAD &&
	    put_file(dfd, name, env, len) == 0, "a record sealed with a test "
	    "master");
	tally_check(gpu_rom_rec_read(dfd, master, &ada, &got) == 0 &&
	    got.watched == r.watched && memcmp(got.sha, r.sha,
	    GPU_ROM_SHA) == 0, "it opens, its fields back");
	tally_check(gpu_rom_rec_read(dfd, world2, &ada, &got) == 1,
	    "another world: its own name, no record");
	(void)keys_blob_name(world2, KEYS_BLOB_GPU, "0000:01:00.0 10de:28b8 "
	    "1458:4108", oname);
	tally_check(put_file(dfd, oname, env, len) == 0 &&
	    gpu_rom_rec_read(dfd, world2, &ada, &got) == -1,
	    "this world's record under another world's name: does not open");
	tally_check(put_file(dfd, name, env, len - 1) == 0 &&
	    gpu_rom_rec_read(dfd, master, &ada, &got) == -1,
	    "a short file: does not open");
	env[len - 1] ^= 1;
	tally_check(put_file(dfd, name, env, len) == 0 &&
	    gpu_rom_rec_read(dfd, master, &ada, &got) == -1,
	    "a changed byte: does not open");
	/* Another GPU's plaintext sealed under this GPU's name. */
	r.id = other_gpu;
	gpu_rom_rec_pack(&r, pt);
	len = keys_blob_seal(master, name, pt, sizeof(pt), env, sizeof(env));
	tally_check(len != 0 && put_file(dfd, name, env, len) == 0 &&
	    gpu_rom_rec_read(dfd, master, &ada, &got) == -1,
	    "another GPU's identity inside: does not open");
	(void)unlinkat(dfd, name, 0);
	tally_check(mkfifoat(dfd, name, 0600) == 0 &&
	    gpu_rom_rec_read(dfd, master, &ada, &got) == -1,
	    "a FIFO at the name: no block, does not open");
	(void)unlinkat(dfd, name, 0);
	tally_check(symlinkat("/etc/passwd", dfd, name) == 0 &&
	    gpu_rom_rec_read(dfd, master, &ada, &got) == -1,
	    "a link at the name: not followed");
	(void)unlinkat(dfd, name, 0);

	memset(&n, 0, sizeof(n));
	n.id = ada;
	(void)strlcpy(n.session, "work", sizeof(n.session));
	tally_check(gpu_rom_note_read(dfd, master, &ada, &ngot) == 1,
	    "no note: none");
	len = gpu_rom_note_seal(master, &n, name, env, sizeof(env));
	tally_check(len == GPU_ROM_NOTE_LEN + KEYS_BLOB_OVERHEAD &&
	    put_file(dfd, name, env, len) == 0 &&
	    gpu_rom_note_read(dfd, master, &ada, &ngot) == 0 &&
	    strcmp(ngot.session, "work") == 0, "a note sealed and read back");
	tally_check(gpu_rom_rec_read(dfd, master, &ada, &got) == 1,
	    "a note is no record");
	(void)unlinkat(dfd, name, 0);
	(void)gpu_rom_ident(&ada, id, sizeof(id));
	(void)close(dfd);
	(void)rmdir(dir);
}

/*
 * F9's list: every record of this world's, by address, and nothing
 * else in the directory -- a note, another world's record, a
 * temporary, a name that is no seal.
 */
static char	ldir[] = "/tmp/test_gpu_rom_list.XXXXXX";

static void
test_list(void)
{
	uint8_t			master[KEYS_MASTER_LEN], world2[KEYS_MASTER_LEN];
	uint8_t			env[GPU_ROM_NOTE_LEN + KEYS_BLOB_OVERHEAD];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	char			want[KEYS_BLOB_NAME_LEN + 1];
	struct gpu_rom_rec	r, out[4];
	struct gpu_rom_note	nt;
	size_t			len, n, more;
	int			dfd, ok;

	printf("the list:\n");
	if (mkdtemp(ldir) == NULL || (dfd = open(ldir, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_check(0, "a scratch directory");
		return;
	}
	memset(master, 0x5a, sizeof(master));
	memset(world2, 0x5b, sizeof(world2));
	tally_check(gpu_rom_rec_list(dfd, master, out, 4, &n, &more) == 0 &&
	    n == 0 && more == 0, "an empty directory: none");
	/* The second GPU first: the list is by address, not by name. */
	rec_of(&r, GPU_ROM_SRC_CARD);
	r.id = other_gpu;
	len = gpu_rom_rec_seal(master, &r, name, env, sizeof(env));
	ok = len != 0 && put_file(dfd, name, env, len) == 0;
	rec_of(&r, GPU_ROM_SRC_BOOT);
	len = gpu_rom_rec_seal(master, &r, name, env, sizeof(env));
	ok = ok && len != 0 && put_file(dfd, name, env, len) == 0 &&
	    gpu_rom_rec_name(master, &ada, want) == 0 &&
	    strcmp(want, name) == 0;
	tally_check(ok, "two records written; the record's name is the "
	    "seal's");
	/* What the list passes over. */
	memset(&nt, 0, sizeof(nt));
	nt.id = ada;
	(void)strlcpy(nt.session, "work", sizeof(nt.session));
	len = gpu_rom_note_seal(master, &nt, name, env, sizeof(env));
	ok = len != 0 && put_file(dfd, name, env, len) == 0;
	len = gpu_rom_rec_seal(world2, &r, name, env, sizeof(env));
	ok = ok && len != 0 && put_file(dfd, name, env, len) == 0 &&
	    put_file(dfd, "0123456789abcdef", env, len) == 0 &&
	    put_file(dfd, "0123456789abcdef.new", env, len) == 0;
	tally_check(ok && gpu_rom_rec_list(dfd, master, out, 4, &n,
	    &more) == 0 && n == 2 && more == 0 &&
	    strcmp(out[0].id.addr, ada.addr) == 0 &&
	    out[0].src == GPU_ROM_SRC_BOOT &&
	    strcmp(out[1].id.addr, other_gpu.addr) == 0 &&
	    out[1].src == GPU_ROM_SRC_CARD, "this world's two, by address; "
	    "a note, another world's, a temporary and a stray passed over");
	tally_check(gpu_rom_rec_list(dfd, master, out, 1, &n, &more) == 0 &&
	    n == 1 && more == 1, "past max: counted, not kept");
	tally_check(gpu_rom_rec_list(dfd, world2, out, 4, &n, &more) == 0 &&
	    n == 1 && more == 0 && strcmp(out[0].id.addr, ada.addr) == 0,
	    "the other world sees its one alone");
	(void)close(dfd);
	(void)snprintf((char *)env, sizeof(env), "rm -rf '%s'", ldir);
	(void)system((char *)env);
}

/*
 * A NIC measured here: its plaintext and each field that breaks it; its
 * seal read back; another card, another address and another world find
 * none; a record of another group or kernel does not hold; F9's list
 * holds the NIC records alone, the ROM records theirs alone.
 */
static char	ndir[] = "/tmp/test_gpu_rom_nic.XXXXXX";

static const struct gpu_rom_id	i225 = {
	"0000:59:00.0", 0x8086, 0x15f3, 0x8086, 0x0000
};

/* dfd's file rel holding v, its directories made: 0, or -1. */
static int
put_rel(int dfd, const char *rel, const char *v)
{
	(void)mkdirat(dfd, "sys", 0700);
	(void)mkdirat(dfd, "sys/class", 0700);
	(void)mkdirat(dfd, "sys/class/dmi", 0700);
	(void)mkdirat(dfd, "sys/class/dmi/id", 0700);
	return (put_file(dfd, rel, (const uint8_t *)v, strlen(v)));
}

/* The box's identity with its DMI files as given, NULL none: 0 or -1. */
static int
box_with(int dfd, const char *uuid, const char *serial, const char *name,
    uint8_t out[GPU_ROM_SHA])
{
	static const char *const	 f[] = { "product_uuid", "board_serial",
					    "product_name" };
	const char			*v[] = { uuid, serial, name };
	char				 rel[64], sys[64];
	size_t				 i;

	for (i = 0; i < 3; i++) {
		(void)snprintf(rel, sizeof(rel), "sys/class/dmi/id/%s", f[i]);
		(void)unlinkat(dfd, rel, 0);
		if (v[i] != NULL && put_rel(dfd, rel, v[i]) != 0)
			return (-2);
	}
	(void)snprintf(sys, sizeof(sys), "%s/sys", ndir);
	return (gpu_box_ident(sys, out));
}

/*
 * The box a record binds: a good product_uuid; each placeholder UUID
 * none, then board_serial and product_name, each placeholder serial
 * none; neither: none.
 */
static void
box_ident_cases(int dfd)
{
	static const char *const	 baduuid[] = {
		"00000000-0000-0000-0000-000000000000",
		"FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF",
		"03000200-0400-0500-0006-000700080009",
		"12345678-90ab",
		"12345678-90ab-4cde-8f01-23456789abcg",
		"",
	};
	static const char *const	 badser[] = {
		"Not Settable", "not specified", "Default string",
		"To be filled by O.E.M.", "SYSTEM SERIAL NUMBER", "0123456789",
		"None", "   ", "", "00000000", "XXXXXXXX",
	};
	static const char		 good[] =
					    "12345678-90AB-4CDE-8F01-23456789ABCD";
	uint8_t				 a[GPU_ROM_SHA], b[GPU_ROM_SHA];
	size_t				 i;

	tally_check(box_with(dfd, good, NULL, NULL, a) == 0 &&
	    box_with(dfd, good, "B1", "NUC", b) == 0 &&
	    memcmp(a, b, sizeof(a)) == 0, "the box: a good uuid, the serial "
	    "then not counted");
	for (i = 0; i < sizeof(baduuid) / sizeof(baduuid[0]); i++)
		tally_check(box_with(dfd, baduuid[i], NULL, "NUC", a) == -1 &&
		    box_with(dfd, baduuid[i], "SERIAL000042", "NUC", b) == 0,
		    "the box: uuid \"%s\" a placeholder: none; the serial "
		    "then", baduuid[i]);
	for (i = 0; i < sizeof(badser) / sizeof(badser[0]); i++)
		tally_check(box_with(dfd, NULL, badser[i], "NUC", a) == -1,
		    "the box: serial \"%s\" a placeholder: none", badser[i]);
	tally_check(box_with(dfd, NULL, "B1", "NUC", a) == 0 &&
	    box_with(dfd, NULL, "B2", "NUC", b) == 0 &&
	    memcmp(a, b, sizeof(a)) != 0 &&
	    box_with(dfd, NULL, "B1", NULL, a) == -1 &&
	    box_with(dfd, NULL, NULL, NULL, a) == -1, "the box: two serials "
	    "two boxes; a serial with no product, or nothing: none");
	(void)box_with(dfd, NULL, NULL, NULL, a);
	(void)unlinkat(dfd, "sys/class/dmi/id", AT_REMOVEDIR);
	(void)unlinkat(dfd, "sys/class/dmi", AT_REMOVEDIR);
	(void)unlinkat(dfd, "sys/class", AT_REMOVEDIR);
	(void)unlinkat(dfd, "sys", AT_REMOVEDIR);
}

static void
test_nic(void)
{
	uint8_t			master[KEYS_MASTER_LEN];
	uint8_t			world2[KEYS_MASTER_LEN];
	uint8_t			env[GPU_ROM_NOTE_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			b[GPU_NIC_REC_LEN], k[GPU_ROM_SHA];
	uint8_t			bx[GPU_ROM_SHA];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	char			rname[KEYS_BLOB_NAME_LEN + 1];
	struct gpu_nic_rec	r, got, out[4];
	struct gpu_rom_rec	rr, rout[4];
	struct gpu_rom_id	id;
	size_t			len, n, more;
	int			dfd, ok;

	printf("a NIC measured here:\n");
	memset(&r, 0, sizeof(r));
	r.id = i225;
	r.group = 17;
	memset(r.kernel, 0xc3, sizeof(r.kernel));
	memset(r.box, 0x5e, sizeof(r.box));
	r.when = 1794355200;	/* 2026-11-11 */
	memcpy(k, r.kernel, sizeof(k));
	memcpy(bx, r.box, sizeof(bx));
	gpu_nic_rec_pack(&r, b);
	tally_check(memcmp(b, "SGNM", 4) == 0 &&
	    gpu_nic_rec_parse(b, sizeof(b), &got) == 0 && got.group == 17 &&
	    got.when == r.when && memcmp(got.kernel, k, sizeof(k)) == 0 &&
	    memcmp(got.box, bx, sizeof(bx)) == 0 &&
	    strcmp(got.id.addr, i225.addr) == 0, "packed and parsed back");
	ok = gpu_nic_rec_parse(b, sizeof(b) - 1, &got) == -1;
	b[44] = 2;
	ok = ok && gpu_nic_rec_parse(b, sizeof(b), &got) == -1;
	gpu_nic_rec_pack(&r, b);
	b[0] = 'X';
	ok = ok && gpu_nic_rec_parse(b, sizeof(b), &got) == -1;
	gpu_nic_rec_pack(&r, b);
	b[4] = 2;
	ok = ok && gpu_nic_rec_parse(b, sizeof(b), &got) == -1;
	gpu_nic_rec_pack(&r, b);
	memset(b + 8, 'x', 16);
	tally_check(ok && gpu_nic_rec_parse(b, sizeof(b), &got) == -1,
	    "a length, a pad, the magic, the version, an address: refused");
	gpu_rom_rec_pack(&(struct gpu_rom_rec){ .id = i225 }, env);
	tally_check(gpu_nic_rec_parse(env, GPU_NIC_REC_LEN, &got) == -1,
	    "a ROM record is no NIC record");

	tally_check(gpu_nic_rec_holds(&r, &i225, 17, k, bx) ==
	    GPU_NIC_REC_HOLDS,
	    "holds: its card, address, group and kernel");
	id = i225;
	id.device = 0x125c;
	ok = gpu_nic_rec_holds(&r, &id, 17, k, bx) == GPU_NIC_REC_DEVICE;
	id = i225;
	id.subdevice = 1;
	ok = ok && gpu_nic_rec_holds(&r, &id, 17, k, bx) == GPU_NIC_REC_DEVICE;
	id = i225;
	(void)strlcpy(id.addr, "0000:5a:00.0", sizeof(id.addr));
	tally_check(ok && gpu_nic_rec_holds(&r, &id, 17, k, bx) ==
	    GPU_NIC_REC_DEVICE, "another device, subsystem or address: "
	    "refused");
	tally_check(gpu_nic_rec_holds(&r, &i225, 18, k, bx) ==
	    GPU_NIC_REC_GROUP &&
	    gpu_nic_rec_holds(&r, &i225, -1, k, bx) == GPU_NIC_REC_GROUP,
	    "another IOMMU group, or none: refused");
	bx[0] ^= 1;
	tally_check(gpu_nic_rec_holds(&r, &i225, 17, k, bx) == GPU_NIC_REC_BOX,
	    "another box (its disk moved): refused");
	bx[0] ^= 1;
	k[31] ^= 1;
	tally_check(gpu_nic_rec_holds(&r, &i225, 17, k, bx) ==
	    GPU_NIC_REC_KERNEL, "another release's kernel: refused");

	if (mkdtemp(ndir) == NULL || (dfd = open(ndir, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_check(0, "a scratch directory");
		return;
	}
	box_ident_cases(dfd);
	memset(master, 0x5a, sizeof(master));
	memset(world2, 0x5b, sizeof(world2));
	tally_check(gpu_nic_rec_read(dfd, master, &i225, &got) == 1,
	    "no file: none");
	len = gpu_nic_rec_seal(master, &r, name, env, sizeof(env));
	tally_check(len == GPU_NIC_REC_LEN + KEYS_BLOB_OVERHEAD &&
	    put_file(dfd, name, env, len) == 0 &&
	    gpu_nic_rec_name(master, &i225, rname) == 0 &&
	    strcmp(name, rname) == 0 &&
	    gpu_nic_rec_read(dfd, master, &i225, &got) == 0 &&
	    got.group == 17, "sealed, named, read back");
	tally_check(gpu_rom_rec_name(master, &i225, rname) == 0 &&
	    strcmp(name, rname) != 0 &&
	    gpu_rom_rec_read(dfd, master, &i225, &rr) == 1,
	    "not the card's ROM record's name; no ROM record");
	id = i225;
	(void)strlcpy(id.addr, "0000:5a:00.0", sizeof(id.addr));
	ok = gpu_nic_rec_read(dfd, master, &id, &got) == 1;
	id = i225;
	id.device = 0x125c;
	tally_check(ok && gpu_nic_rec_read(dfd, master, &id, &got) == 1 &&
	    gpu_nic_rec_read(dfd, world2, &i225, &got) == 1,
	    "another address, card or world: none");
	env[len - 1] ^= 1;
	tally_check(put_file(dfd, name, env, len) == 0 &&
	    gpu_nic_rec_read(dfd, master, &i225, &got) == -1,
	    "a changed byte: does not open");
	len = gpu_nic_rec_seal(master, &r, name, env, sizeof(env));
	ok = len != 0 && put_file(dfd, name, env, len) == 0;
	memset(&rr, 0, sizeof(rr));
	rr.id = ada;
	rr.src = GPU_ROM_SRC_NONE;
	rr.len = rr.watched = 0;
	rr.when = 1;
	len = gpu_rom_rec_seal(master, &rr, name, env, sizeof(env));
	ok = ok && len != 0 && put_file(dfd, name, env, len) == 0;
	tally_check(ok && gpu_nic_rec_list(dfd, master, out, 4, &n,
	    &more) == 0 && n == 1 && more == 0 &&
	    strcmp(out[0].id.addr, i225.addr) == 0 &&
	    gpu_rom_rec_list(dfd, master, rout, 4, &n, &more) == 0 &&
	    n == 1 && strcmp(rout[0].id.addr, ada.addr) == 0,
	    "each list its own kind alone");
	(void)close(dfd);
	(void)snprintf((char *)env, sizeof(env), "rm -rf '%s'", ndir);
	(void)system((char *)env);
}

static void
test_judge(void)
{
	struct gpu_rom_rec	r, s;
	struct gpu_rom_note	n;
	uint32_t		a, b;
	int			ok;

	printf("the answer:\n");
	rec_of(&r, GPU_ROM_SRC_CARD);
	s = r;
	memset(&n, 0, sizeof(n));
	tally_check(GPU_ROM_UNJUDGED == 0 && GPU_ROM_APPROVED != 0,
	    "0 is no answer, never approved");
	s.id = other_gpu;
	tally_check(gpu_rom_judge(0, &r, &s, NULL) == GPU_ROM_RECORD_BAD,
	    "another GPU's reading against this record: not approved");
	s = r;
	tally_check(gpu_rom_judge(1, &r, &s, NULL) == GPU_ROM_NO_RECORD &&
	    gpu_rom_judge(-1, &r, &s, NULL) == GPU_ROM_RECORD_BAD,
	    "no record; a record that does not open, apart");
	tally_check(gpu_rom_judge(0, &r, &s, NULL) == GPU_ROM_APPROVED,
	    "all equal: approved");
	s.sha[17] ^= 0x10;
	tally_check(gpu_rom_judge(0, &r, &s, NULL) == GPU_ROM_CHANGED,
	    "a digest one bit off: \"ROM changed\"");
	tally_check(gpu_rom_judge(0, &r, &s, &n) == GPU_ROM_CHANGED_VM,
	    "with a note: \"ROM changed after\" its guest");
	s = r;
	s.len++;
	tally_check(gpu_rom_judge(0, &r, &s, NULL) == GPU_ROM_CHANGED,
	    "a length one off: changed");
	s = r;
	s.watched--;
	tally_check(gpu_rom_judge(0, &r, &s, NULL) == GPU_ROM_CHANGED,
	    "a watched length one off: changed");
	for (ok = 1, a = 0; a <= GPU_ROM_SRC_BOOT; a++)
		for (b = 0; b <= GPU_ROM_SRC_BOOT; b++) {
			rec_of(&r, a);
			rec_of(&s, b);
			if ((gpu_rom_judge(0, &r, &s, NULL) ==
			    GPU_ROM_APPROVED) != (a == b))
				ok = 0;
		}
	tally_check(ok, "each source matches only itself");
	tally_check(strcmp(gpu_rom_words(GPU_ROM_NO_RECORD),
	    "no recorded ROM") ==
	    0 && strcmp(gpu_rom_words(GPU_ROM_RECORD_BAD),
	    "record does not open") == 0 && strcmp(gpu_rom_src_words(
	    GPU_ROM_SRC_BOOT), "boot copy") == 0, "their words");
}

/*
 * Approved at install (doc/design-nic-measure.md, "At install"): each
 * record keeps its how, F9 says it, GPU_ROMS carries it; another how,
 * or the wire's pad set, refused.
 */
static void
test_install(void)
{
	struct gpu_rom_rec	r, p;
	struct gpu_nic_rec	n, q;
	struct helper_gpu_roms	w;
	uint8_t			b[GPU_ROM_NOTE_LEN];
	char			dir2[] = "/tmp/test_gpu_rom_id.XXXXXX";
	char			path[300];
	struct gpu_rom_id	id;
	FILE			*f;
	int			ok;

	printf("approved at install:\n");
	rec_of(&r, GPU_ROM_SRC_CARD);
	r.how = GPU_ROM_HOW_INSTALL;
	gpu_rom_rec_pack(&r, b);
	ok = gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == 0 &&
	    p.how == GPU_ROM_HOW_INSTALL;
	r.how = GPU_ROM_HOW_HERE;
	gpu_rom_rec_pack(&r, b);
	ok = ok && gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == 0 &&
	    p.how == GPU_ROM_HOW_HERE;
	b[100] = 2;
	tally_check(ok && gpu_rom_rec_parse(b, GPU_ROM_REC_LEN, &p) == -1,
	    "a ROM record's how kept; another refused");
	memset(&n, 0, sizeof(n));
	n.id = i225;
	n.group = 17;
	n.how = GPU_ROM_HOW_INSTALL;
	gpu_nic_rec_pack(&n, b);
	ok = gpu_nic_rec_parse(b, GPU_NIC_REC_LEN, &q) == 0 &&
	    q.how == GPU_ROM_HOW_INSTALL && q.group == 17;
	b[44] = 2;
	tally_check(ok && gpu_nic_rec_parse(b, GPU_NIC_REC_LEN, &q) == -1,
	    "a NIC record's how kept; another refused");

	memset(&w, 0, sizeof(w));
	w.n = 2;
	(void)strlcpy(w.r[0].addr, "0000:59:00.0", sizeof(w.r[0].addr));
	w.r[0].vendor = 0x8086;
	w.r[0].device = 0x15f3;
	w.r[0].subvendor = 0x8086;
	w.r[0].kind = HELPER_ROM_KIND_NIC;
	w.r[0].how = GPU_ROM_HOW_INSTALL;
	w.r[0].when = 1794355200;
	(void)strlcpy(w.r[1].addr, "0000:01:00.0", sizeof(w.r[1].addr));
	w.r[1].vendor = 0x10de;
	w.r[1].device = 0x28b8;
	w.r[1].src = GPU_ROM_SRC_CARD;
	w.r[1].len = 1 << 20;
	w.r[1].watched = 62 * 1024;
	w.r[1].sha[0] = 0xab;
	w.r[1].how = GPU_ROM_HOW_INSTALL;
	w.r[1].when = 1794355200;
	tally_check(gpu_roms_check(&w) == 0, "GPU_ROMS: approved at install, "
	    "a NIC's and a ROM's");
	w.r[1].how = 2;
	ok = gpu_roms_check(&w) == -1;
	w.r[1].how = GPU_ROM_HOW_INSTALL;
	w.r[1].pad = 1;
	tally_check(ok && gpu_roms_check(&w) == -1,
	    "GPU_ROMS: another how, or its pad set, refused");

	/* The identity read from sysfs: its ids and its subsystem's. */
	ok = mkdtemp(dir2) != NULL;
	(void)snprintf(path, sizeof(path), "mkdir -p "
	    "%s/bus/pci/devices/0000:59:00.0", dir2);
	ok = ok && system(path) == 0;
	(void)snprintf(path, sizeof(path), "%s/bus/pci/devices/0000:59:00.0/"
	    "vendor", dir2);
	ok = ok && (f = fopen(path, "w")) != NULL &&
	    fputs("0x8086\n", f) >= 0 && fclose(f) == 0;
	(void)snprintf(path, sizeof(path), "%s/bus/pci/devices/0000:59:00.0/"
	    "device", dir2);
	ok = ok && (f = fopen(path, "w")) != NULL &&
	    fputs("0x15f3\n", f) >= 0 && fclose(f) == 0;
	(void)snprintf(path, sizeof(path), "%s/bus/pci/devices/0000:59:00.0/"
	    "subsystem_vendor", dir2);
	ok = ok && (f = fopen(path, "w")) != NULL &&
	    fputs("0x1458\n", f) >= 0 && fclose(f) == 0;
	tally_check(ok && gpu_rom_id_read(dir2, "0000:59:00.0", &id) == 0 &&
	    id.vendor == 0x8086 && id.device == 0x15f3 &&
	    id.subvendor == 0x1458 && id.subdevice == 0 &&
	    strcmp(id.addr, "0000:59:00.0") == 0 &&
	    gpu_rom_id_read(dir2, "0000:5a:00.0", &id) == -1 &&
	    gpu_rom_id_read(dir2, "nonsense", &id) == -1,
	    "an identity read from sysfs; none of a device not there");
	(void)snprintf(path, sizeof(path), "rm -rf '%s'", dir2);
	(void)system(path);
}

/* An image at rom + at: n sectors, last or not, its PCIR at 0x1c. */
static void
image(uint8_t *rom, size_t at, uint16_t n, int last)
{
	uint8_t	*p = rom + at;

	p[0] = 0x55;
	p[1] = 0xaa;
	p[0x18] = 0x1c;
	p[0x19] = 0;
	memcpy(p + 0x1c, "PCIR", 4);
	p[0x1c + 0x0a] = 0x18;			/* its length */
	p[0x1c + 0x0b] = 0;
	p[0x1c + 0x10] = (uint8_t)n;
	p[0x1c + 0x11] = (uint8_t)(n >> 8);
	p[0x1c + 0x15] = last ? 0x80 : 0;
}

static void
test_walk(void)
{
	static uint8_t	rom[64 * 1024];

	printf("the walk:\n");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 4, 1);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 2048,
	    "one image, the last: its 4 sectors");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 4, 1);
	image(rom, 2048, 2, 0);
	image(rom, 3072, 2, 1);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 2048,
	    "three, the first saying last: the first alone (NVIDIA's)");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 4, 0);
	image(rom, 2048, 2, 0);
	image(rom, 3072, 2, 1);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 4096,
	    "three, chained: all");
	memset(rom, 0xff, sizeof(rom));
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 0,
	    "no 0x55 0xAA at 0: none");
	memcpy(rom, "NVGI", 4);
	image(rom, 512, 4, 1);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 0,
	    "an IFR header first: none, as the kernel finds");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 200, 1);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == sizeof(rom),
	    "a length past the bytes: the bytes read");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 0, 0);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 0, "a zero length: none");
	memset(rom, 0xff, sizeof(rom));
	image(rom, 0, 4, 0);
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 2048,
	    "a next image with no header: the walk ends after the first");
	image(rom, 0, 4, 1);
	tally_check(gpu_rom_walk(rom, 20) == 0,
	    "fewer bytes than a header: none");
	rom[0x18] = 0xf8;
	rom[0x19] = 0xff;
	tally_check(gpu_rom_walk(rom, sizeof(rom)) == 0,
	    "a PCIR with too few bytes left: none");
	image(rom, 0, 4, 1);
	rom[0x1c + 0x0b] = 0x10;		/* 4120: past 4096 read */
	tally_check(gpu_rom_walk(rom, 4096) == 0,
	    "a PCIR length past the bytes: none");
}

/* gpu_rom.c opens nothing for writing and writes nothing. */
static void
test_no_write(const char *src)
{
	char	 line[512];
	FILE	*f;
	int	 hits = 0;

	printf("no record written:\n");
	if ((f = fopen(src, "r")) == NULL) {
		tally_check(0, "gpu_rom.c opens");
		return;
	}
	while (fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, "O_WRONLY") != NULL ||
		    strstr(line, "O_RDWR") != NULL ||
		    strstr(line, "O_CREAT") != NULL ||
		    strstr(line, "write(") != NULL ||
		    strstr(line, "rename") != NULL)
			hits++;
	(void)fclose(f);
	tally_check(hits == 0, "gpu_rom.c has no open for writing, no write");
}

/*
 * A card's make and model from pci.ids (gpu_rom_id_name): found under
 * its own vendor alone; a vendor or device not there; a line too long,
 * its rest no line; a NUL in a line, the next still read; control bytes
 * shown as '?'; the classes end the last vendor; a short buf; a link,
 * a FIFO, no file; the ids when there is no name.
 */
static char	idsdir[] = "/tmp/test_gpu_rom_ids.XXXXXX";

static void
test_name(void)
{
	static const char	head[] =
	    "# pci.ids\n"
	    "10ec  Realtek Semiconductor Co., Ltd.\n"
	    "\t15f3  Not Intel's\n"
	    "8086  Intel Corporation\n"
	    "\t125c  Ethernet Controller I226-V\n"
	    "\t\t8086 0000  A subsystem\n"
	    "\t15f3  Ethernet Controller I225-V\n";
	static const char	tail[] =
	    "\t6666  After the NUL\n"
	    "\t5555  Bad\033[2Jname\177\200\n"
	    "fffe  Last vendor\n"
	    "C 02  Network controller\n"
	    "\t0200  Not a device\n";
	struct gpu_rom_id	id = { "0000:59:00.0", 0x8086, 0x15f3, 0x8086,
				    0 };
	char			path[sizeof(idsdir) + 16], buf[GPU_ROM_NAME_LEN];
	char			other[sizeof(idsdir) + 16];
	char			lng[GPU_IDS_LINE + 64];
	FILE			*f;
	size_t			n;

	printf("the make and model:\n");
	if (mkdtemp(idsdir) == NULL) {
		tally_check(0, "a scratch directory");
		return;
	}
	(void)snprintf(path, sizeof(path), "%s/pci.ids", idsdir);
	if ((f = fopen(path, "w")) == NULL) {
		tally_check(0, "the ids file");
		return;
	}
	fputs(head, f);
	/* A device line one byte over, its rest a device line as fgets cuts. */
	n = (size_t)snprintf(lng, sizeof(lng), "\t1234  ");
	memset(lng + n, 'x', GPU_IDS_LINE - 1 - n);
	(void)snprintf(lng + GPU_IDS_LINE - 1, sizeof(lng) - GPU_IDS_LINE + 1,
	    "\t9999  Evil\n");
	fputs(lng, f);
	fwrite("\t7777  Nul\0x\n", 1, 13, f);
	fputs(tail, f);
	(void)fclose(f);

	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "Intel Corporation Ethernet Controller I225-V") == 0,
	    "8086:15f3: its vendor's and device's names, not 10ec's 15f3");
	id.vendor = 0x10ec, id.device = 0x8168;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1 &&
	    strcmp(buf, "10ec:8168") == 0,
	    "a device not under its vendor: its ids");
	id.vendor = 0x1d6a, id.device = 0x07b1;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "a vendor not there: none");
	id.vendor = 0x8086, id.device = 0x8086;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "a subsystem line is no device");
	id.device = 0x9999;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "a line too long: its rest is no line");
	id.device = 0x1234;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "a line too long: passed over");
	id.device = 0x7777;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "a line with a NUL: passed over");
	id.device = 0x6666;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "Intel Corporation After the NUL") == 0,
	    "the line after a NUL's read");
	id.device = 0x5555;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "Intel Corporation Bad?[2Jname??") == 0,
	    "an escape, a DEL, a high byte: each a '?'");
	tally_check(gpu_rom_id_name(path, &id, buf, 10) == 0 &&
	    strcmp(buf, "Intel Cor") == 0, "cut at the caller's length");
	id.vendor = 0xfffe, id.device = 0x0200;
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1,
	    "the classes end the last vendor");
	id.vendor = 0x8086, id.device = 0x15f3;
	tally_check(gpu_rom_id_name(idsdir, &id, buf, sizeof(buf)) == -1,
	    "a directory: none");
	(void)snprintf(other, sizeof(other), "%s/link", idsdir);
	tally_check(symlink(path, other) == 0 &&
	    gpu_rom_id_name(other, &id, buf, sizeof(buf)) == -1,
	    "a link: not followed");
	(void)unlink(other);
	tally_check(mkfifo(other, 0600) == 0 &&
	    gpu_rom_id_name(other, &id, buf, sizeof(buf)) == -1,
	    "a FIFO: no block, none");
	(void)unlink(other);
	(void)unlink(path);
	tally_check(gpu_rom_id_name(path, &id, buf, sizeof(buf)) == -1 &&
	    strcmp(buf, "8086:15f3") == 0, "no file: its ids");
	(void)rmdir(idsdir);
}

int
main(int argc, char *argv[])
{
	tally_plan(106);
	printf("a held GPU's ROM record:\n");
	test_format();
	test_reader();
	test_list();
	test_nic();
	test_judge();
	test_install();
	test_walk();
	test_name();
	test_no_write(argc > 1 ? argv[1] : "../lib/libsession/gpu_rom.c");
	return (tally_done());
}
