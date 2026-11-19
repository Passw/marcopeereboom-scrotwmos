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

#ifndef _SESSION_GPU_ROM_H_
#define _SESSION_GPU_ROM_H_

/*
 * gpu_rom -- a held GPU's ROM record and note (doc/design-gpu-handoff.md,
 * "The record", "The note"): their plaintext built and parsed, the
 * kernel's walk of a ROM's images, the reader of a sealed file, and the
 * answer a probe's reading gets against them; a card's name from
 * pci.ids.  The one place of the format: step 24b's approval links it to
 * write a record, and adds no second parser.  Nothing here writes a file.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libkeys/keys.h"

/* The most of a ROM the probe reads: a bound of ours over the BAR's. */
#define GPU_ROM_MAX		(16U << 20)
#define GPU_ROM_SHA		32
#define GPU_ROM_REC_LEN		104	/* the record's plaintext */
#define GPU_ROM_NOTE_LEN	128	/* the note's */
#define GPU_ROM_SESSION		32	/* the note's session name, NUL'd */
/* The identity string, keys_blob_name's user: "addr vvvv:dddd ssss:ssss". */
#define GPU_ROM_ID_LEN		(KEYS_WORLD_USER_MAX + 1)

/* Where the ROM came from: each matches only itself. */
#define GPU_ROM_SRC_NONE	0	/* "no image" */
#define GPU_ROM_SRC_CARD	1	/* the card's ROM BAR */
#define GPU_ROM_SRC_BOOT	2	/* the firmware's boot copy */
/* resource's flags: IORESOURCE_ROM_SHADOW, the boot copy in RAM. */
#define GPU_ROM_SHADOW		0x2

/* A GPU, as the record names it. */
struct gpu_rom_id {
	char		addr[16];	/* dddd:bb:dd.f, NUL'd */
	uint32_t	vendor, device;
	uint32_t	subvendor, subdevice;
};

/*
 * Where a record was approved: on the running box (F9's ROM, F5's NIC),
 * or at install, the wizard's question (doc/design-nic-measure.md, "At
 * install"): only F9's words differ.
 */
#define GPU_ROM_HOW_HERE	0
#define GPU_ROM_HOW_INSTALL	1

/* What a record holds, or what a probe read. */
struct gpu_rom_rec {
	struct gpu_rom_id	id;
	uint32_t		src;		/* GPU_ROM_SRC_* */
	uint64_t		len;		/* bytes read */
	uint64_t		watched;	/* bytes the walk covers */
	uint8_t			sha[GPU_ROM_SHA];
	uint64_t		when;		/* the approval, s since 1970 */
	uint32_t		how;		/* GPU_ROM_HOW_* */
};

/* Who was last given the GPU, and whether its ROM changed after. */
struct gpu_rom_note {
	struct gpu_rom_id	id;
	char			session[GPU_ROM_SESSION];
	uint64_t		when;		/* the give */
	uint32_t		changed;	/* the ROM changed after it */
	uint8_t			sha[GPU_ROM_SHA];	/* the changed one */
};

/* id's identity string into buf: 0, or -1 (a bad address, no room). */
int	gpu_rom_ident(const struct gpu_rom_id *, char *buf, size_t len);

/* The plaintexts, little-endian, every pad byte 0. */
void	gpu_rom_rec_pack(const struct gpu_rom_rec *,
	    uint8_t out[GPU_ROM_REC_LEN]);
void	gpu_rom_note_pack(const struct gpu_rom_note *,
	    uint8_t out[GPU_ROM_NOTE_LEN]);
/* Parsed: 0, or -1 (a length, magic, version, source, pad or name). */
int	gpu_rom_rec_parse(const uint8_t *, size_t, struct gpu_rom_rec *);
int	gpu_rom_note_parse(const uint8_t *, size_t, struct gpu_rom_note *);

/*
 * The length of rom's images the kernel's walk covers (drivers/pci/rom.c,
 * pci_get_rom_size), n bytes read: 0x55 0xAA at each image, on a 512-byte
 * boundary, its PCIR within the bytes, until the image that says it is
 * the last or a length of 0; never past n.  0 when the first has no
 * header.
 */
uint64_t	gpu_rom_walk(const uint8_t *rom, size_t n);

/*
 * A record (kind KEYS_BLOB_GPU) or a note (KEYS_BLOB_GPU_NOTE) of GPU id
 * in the directory dirfd, sealed under master: opened with no link
 * followed and no block, one read, the seal opened, the length exact,
 * the plaintext parsed and its identity id's.  0 with *rec or *note
 * filled; 1, no file; -1, a file that does not open as one.
 */
int	gpu_rom_rec_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, struct gpu_rom_rec *rec);
int	gpu_rom_note_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, struct gpu_rom_note *note);

/*
 * A record sealed for its GPU and master into out (cap bytes), its name
 * into name: the envelope's length, or 0.  Step 24b's writer and the
 * tests' use it; no code of this step writes what it makes.
 */
size_t	gpu_rom_rec_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_rec *rec, char name[KEYS_BLOB_NAME_LEN + 1],
	    uint8_t *out, size_t cap);
size_t	gpu_rom_note_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_note *note,
	    char name[KEYS_BLOB_NAME_LEN + 1], uint8_t *out, size_t cap);
/* The note's and the record's file names for GPU id under master: 0, or -1. */
int	gpu_rom_note_name(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1]);
int	gpu_rom_rec_name(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1]);

/*
 * Every record in dirfd that opens under master, its name its own GPU's
 * (a note, another world's file, a temporary: passed over): at most max
 * into out by address, *n of them, *more past max.  0, or -1 when the
 * directory does not read.
 */
int	gpu_rom_rec_list(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    struct gpu_rom_rec *out, size_t max, size_t *n, size_t *more);

/*
 * A network card measured on its box and approved there
 * (doc/design-nic-measure.md): KEYS_BLOB_NIC, beside the ROM records in
 * the same directory, named by the card's identity as they are.  It binds
 * the card's ids and address (its name), the box (gpu_box_ident), its
 * IOMMU group and the net VM's kernel, the sha256 of its signed blob.
 */
#define GPU_NIC_REC_LEN		120	/* its plaintext */
struct gpu_nic_rec {
	struct gpu_rom_id	id;
	uint32_t		group;		/* its IOMMU group */
	uint8_t			kernel[GPU_ROM_SHA];	/* the net VM's */
	uint8_t			box[GPU_ROM_SHA];	/* gpu_box_ident's */
	uint64_t		when;		/* the approval, s since 1970 */
	uint32_t		how;		/* GPU_ROM_HOW_* */
};

/*
 * The box under sysroot (/sys), as a record binds it: sha256 of "uuid "
 * and the firmware's product_uuid (class/dmi/id, root's alone to read),
 * or with none, of "board ", board_serial, "|" and product_name.  A
 * placeholder is none: a UUID not 32 hex digits, all 0, all f or the
 * 03000200-0400-0500-0006-000700080009 of unset firmware; a serial
 * empty, one char over, or "Not Settable", "Not Specified", "Default
 * string", "To be filled by O.E.M.", "System Serial Number",
 * "0123456789", "None", any case.  0, or -1 with neither: no record is
 * written or used ("no box identity").
 */
int	gpu_box_ident(const char *sysroot, uint8_t out[GPU_ROM_SHA]);

void	gpu_nic_rec_pack(const struct gpu_nic_rec *,
	    uint8_t out[GPU_NIC_REC_LEN]);
/* Parsed: 0, or -1 (a length, magic, version, address or pad). */
int	gpu_nic_rec_parse(const uint8_t *, size_t, struct gpu_nic_rec *);
/* As gpu_rom_rec_seal, gpu_rom_rec_name and gpu_rom_rec_list. */
size_t	gpu_nic_rec_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_nic_rec *rec, char name[KEYS_BLOB_NAME_LEN + 1],
	    uint8_t *out, size_t cap);
int	gpu_nic_rec_name(const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1]);
int	gpu_nic_rec_list(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    struct gpu_nic_rec *out, size_t max, size_t *n, size_t *more);
/*
 * The record of card id in dirfd, as gpu_rom_rec_read: 0 with *rec, 1
 * none (another card, another address, another world), -1 one that does
 * not open as its own.
 */
int	gpu_nic_rec_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
	    const struct gpu_rom_id *id, struct gpu_nic_rec *rec);

/*
 * Whether rec holds for card id in group on box, under the net VM's
 * kernel: GPU_NIC_REC_HOLDS, or the first that differs.
 */
#define GPU_NIC_REC_HOLDS	0
#define GPU_NIC_REC_DEVICE	1	/* ids or address */
#define GPU_NIC_REC_GROUP	2
#define GPU_NIC_REC_KERNEL	3
#define GPU_NIC_REC_BOX		4	/* another box: a disk moved */
int	gpu_nic_rec_holds(const struct gpu_nic_rec *rec,
	    const struct gpu_rom_id *id, int group,
	    const uint8_t kernel[GPU_ROM_SHA], const uint8_t box[GPU_ROM_SHA]);

/*
 * A probe's reading against the record and the note.  0 is no answer,
 * never approved: a zeroed state holds the GPU.
 */
#define GPU_ROM_UNJUDGED	0
#define GPU_ROM_NO_RECORD	1	/* no file */
#define GPU_ROM_RECORD_BAD	2	/* a file that does not open */
#define GPU_ROM_CHANGED		3
#define GPU_ROM_CHANGED_VM	4	/* changed after the note's guest */
#define GPU_ROM_APPROVED	5

/*
 * The answer for seen, the probe's reading, given the record's read (rc
 * as gpu_rom_rec_read returned it, rec its record) and the note (NULL
 * for none): approved only when the source, the length, the watched
 * length and the digest are the record's, for the same GPU.
 */
int	gpu_rom_judge(int rc, const struct gpu_rom_rec *rec,
	    const struct gpu_rom_rec *seen, const struct gpu_rom_note *note);
/* An answer in F9's words. */
const char	*gpu_rom_words(int answer);
/* A source in F9's words: "card", "boot copy", "no image". */
const char	*gpu_rom_src_words(uint32_t src);

/*
 * The machine's network functions under sysroot (/sys) with no ROM image
 * (no rom file: VFIO's ROM region is empty too, so the probe reads "no
 * ROM image"), their identities into out, at most max: the records the
 * install, and the add of a world, seal (installer/provision.c).  How
 * many, or -1 when sysfs cannot be read.  GPU_ROM_NICS_MAX: the most a
 * box records.
 */
#define GPU_ROM_NICS_MAX	16
int	gpu_rom_nics(const char *sysroot, struct gpu_rom_id *out,
	    size_t max);

/*
 * The function at addr under sysroot (/sys): its identity into id, its
 * ids and its subsystem's.  0, or -1 when its vendor or device does not
 * read.
 */
int	gpu_rom_id_read(const char *sysroot, const char *addr,
	    struct gpu_rom_id *id);

/*
 * id's make and model from the pci.ids at path (hwids, lspci's): its
 * vendor's name and its device's, a space between, into buf, each byte
 * not printable ASCII a '?', cut at len and at GPU_ROM_NAME_LEN each;
 * a line over GPU_IDS_LINE, or with a NUL, passed over.  0; or -1, no
 * regular file or no vendor or device line, its ids "vvvv:dddd" in buf.
 */
#define GPU_PCI_IDS		"/usr/share/hwdata/pci.ids"
#define GPU_IDS_LINE		256
#define GPU_ROM_NAME_LEN	128
int	gpu_rom_id_name(const char *path, const struct gpu_rom_id *id,
	    char *buf, size_t len);

#endif /* _SESSION_GPU_ROM_H_ */
