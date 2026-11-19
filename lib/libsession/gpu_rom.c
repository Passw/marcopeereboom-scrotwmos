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

/* A held GPU's ROM record and note.  See gpu_rom.h. */

#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/sysfs.h"
#include "lib/libdigest/sha256.h"
#include "lib/libcompat/le.h"

#include <sys/stat.h>

#include <dirent.h>

#include <ctype.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define REC_MAGIC	"SGRR"		/* the record's */
#define NOTE_MAGIC	"SGRN"		/* the note's */
#define NIC_MAGIC	"SGNM"		/* a NIC measured here */
#define ROM_VERSION	1
_Static_assert(GPU_NIC_REC_LEN <= GPU_ROM_NOTE_LEN &&
    GPU_ROM_REC_LEN <= GPU_ROM_NOTE_LEN,
    "blob_open_named reads the note's length");

/* The ROM's walk (drivers/pci/rom.c). */
#define ROM_SECTOR		512
#define ROM_HEADER_SIZE		0x1a
#define ROM_PTR_TO_PCIR		0x18
#define ROM_PCIR_LEN_MIN	0x18	/* PCI_ROM_DATA_STRUCT_MIN_LEN */
#define PCIR_DATA_LEN		0x0a	/* its own length's offset */
#define PCIR_IMAGE_LEN		0x10
#define PCIR_LAST		0x15
#define PCIR_LAST_BIT		0x80

/* Whether a is a PCI address, NUL'd within 16 (gpu_addr_ok). */
static int
addr_ok(const char *a)
{
	return (strnlen(a, 16) < 16 && gpu_addr_ok(a));
}

int
gpu_rom_ident(const struct gpu_rom_id *id, char *buf, size_t len)
{
	int	n;

	if (!addr_ok(id->addr) || id->vendor > 0xffff ||
	    id->device > 0xffff || id->subvendor > 0xffff ||
	    id->subdevice > 0xffff)
		return (-1);
	n = snprintf(buf, len, "%s %04x:%04x %04x:%04x", id->addr,
	    id->vendor, id->device, id->subvendor, id->subdevice);
	return (n > 0 && (size_t)n < len && n <= KEYS_WORLD_USER_MAX ? 0 :
	    -1);
}

static void
id_pack(const struct gpu_rom_id *id, uint8_t *p)
{
	memset(p, 0, 16);
	memcpy(p, id->addr, strnlen(id->addr, 15));
	le_put32(p + 16, id->vendor);
	le_put32(p + 20, id->device);
	le_put32(p + 24, id->subvendor);
	le_put32(p + 28, id->subdevice);
}

static int
id_parse(const uint8_t *p, struct gpu_rom_id *id)
{
	memset(id, 0, sizeof(*id));
	if (memchr(p, '\0', 16) == NULL)
		return (-1);
	memcpy(id->addr, p, 16);
	id->vendor = le_get32(p + 16);
	id->device = le_get32(p + 20);
	id->subvendor = le_get32(p + 24);
	id->subdevice = le_get32(p + 28);
	return (addr_ok(id->addr) ? 0 : -1);
}

static int
id_same(const struct gpu_rom_id *a, const struct gpu_rom_id *b)
{
	return (strncmp(a->addr, b->addr, sizeof(a->addr)) == 0 &&
	    a->vendor == b->vendor && a->device == b->device &&
	    a->subvendor == b->subvendor && a->subdevice == b->subdevice);
}

/* Whether n bytes at p are all 0. */
static int
zero(const uint8_t *p, size_t n)
{
	while (n-- > 0)
		if (*p++ != 0)
			return (0);
	return (1);
}

void
gpu_rom_rec_pack(const struct gpu_rom_rec *r, uint8_t out[GPU_ROM_REC_LEN])
{
	memset(out, 0, GPU_ROM_REC_LEN);
	memcpy(out, REC_MAGIC, 4);
	le_put32(out + 4, ROM_VERSION);
	id_pack(&r->id, out + 8);
	le_put32(out + 40, r->src);
	le_put64(out + 44, r->len);
	le_put64(out + 52, r->watched);
	memcpy(out + 60, r->sha, GPU_ROM_SHA);
	le_put64(out + 92, r->when);
	le_put32(out + 100, r->how);
}

int
gpu_rom_rec_parse(const uint8_t *in, size_t len, struct gpu_rom_rec *r)
{
	memset(r, 0, sizeof(*r));
	if (len != GPU_ROM_REC_LEN || memcmp(in, REC_MAGIC, 4) != 0 ||
	    le_get32(in + 4) != ROM_VERSION || id_parse(in + 8, &r->id) != 0 ||
	    le_get32(in + 100) > GPU_ROM_HOW_INSTALL)
		return (-1);
	r->how = le_get32(in + 100);
	r->src = le_get32(in + 40);
	r->len = le_get64(in + 44);
	r->watched = le_get64(in + 52);
	memcpy(r->sha, in + 60, GPU_ROM_SHA);
	r->when = le_get64(in + 92);
	if (r->src > GPU_ROM_SRC_BOOT || r->len > GPU_ROM_MAX ||
	    r->watched > r->len)
		return (-1);
	return (0);
}

void
gpu_rom_note_pack(const struct gpu_rom_note *n, uint8_t out[GPU_ROM_NOTE_LEN])
{
	memset(out, 0, GPU_ROM_NOTE_LEN);
	memcpy(out, NOTE_MAGIC, 4);
	le_put32(out + 4, ROM_VERSION);
	id_pack(&n->id, out + 8);
	memcpy(out + 40, n->session, strnlen(n->session, GPU_ROM_SESSION - 1));
	le_put64(out + 72, n->when);
	le_put32(out + 80, n->changed ? 1 : 0);
	memcpy(out + 84, n->sha, GPU_ROM_SHA);
}

int
gpu_rom_note_parse(const uint8_t *in, size_t len, struct gpu_rom_note *n)
{
	memset(n, 0, sizeof(*n));
	if (len != GPU_ROM_NOTE_LEN || memcmp(in, NOTE_MAGIC, 4) != 0 ||
	    le_get32(in + 4) != ROM_VERSION || id_parse(in + 8, &n->id) != 0 ||
	    memchr(in + 40, '\0', GPU_ROM_SESSION) == NULL ||
	    in[40] == '\0' || le_get32(in + 80) > 1 || !zero(in + 116, 12))
		return (-1);
	memcpy(n->session, in + 40, GPU_ROM_SESSION);
	n->when = le_get64(in + 72);
	n->changed = le_get32(in + 80);
	memcpy(n->sha, in + 84, GPU_ROM_SHA);
	return (0);
}

void
gpu_nic_rec_pack(const struct gpu_nic_rec *r, uint8_t out[GPU_NIC_REC_LEN])
{
	memset(out, 0, GPU_NIC_REC_LEN);
	memcpy(out, NIC_MAGIC, 4);
	le_put32(out + 4, ROM_VERSION);
	id_pack(&r->id, out + 8);
	le_put32(out + 40, r->group);
	le_put32(out + 44, r->how);
	memcpy(out + 48, r->kernel, GPU_ROM_SHA);
	memcpy(out + 80, r->box, GPU_ROM_SHA);
	le_put64(out + 112, r->when);
}

int
gpu_nic_rec_parse(const uint8_t *in, size_t len, struct gpu_nic_rec *r)
{
	memset(r, 0, sizeof(*r));
	if (len != GPU_NIC_REC_LEN || memcmp(in, NIC_MAGIC, 4) != 0 ||
	    le_get32(in + 4) != ROM_VERSION || id_parse(in + 8, &r->id) != 0 ||
	    le_get32(in + 44) > GPU_ROM_HOW_INSTALL)
		return (-1);
	r->group = le_get32(in + 40);
	r->how = le_get32(in + 44);
	memcpy(r->kernel, in + 48, GPU_ROM_SHA);
	memcpy(r->box, in + 80, GPU_ROM_SHA);
	r->when = le_get64(in + 112);
	return (0);
}

int
gpu_nic_rec_holds(const struct gpu_nic_rec *rec, const struct gpu_rom_id *id,
    int group, const uint8_t kernel[GPU_ROM_SHA],
    const uint8_t box[GPU_ROM_SHA])
{
	if (!id_same(&rec->id, id))
		return (GPU_NIC_REC_DEVICE);
	if (memcmp(rec->box, box, GPU_ROM_SHA) != 0)
		return (GPU_NIC_REC_BOX);
	if (group < 0 || rec->group != (uint32_t)group)
		return (GPU_NIC_REC_GROUP);
	if (memcmp(rec->kernel, kernel, GPU_ROM_SHA) != 0)
		return (GPU_NIC_REC_KERNEL);
	return (GPU_NIC_REC_HOLDS);
}

/* Whether a UUID is one: 32 hex digits, dashes between, not a placeholder. */
static int
box_uuid_ok(const char *v)
{
	static const char *const	bad[] = {
		"00000000000000000000000000000000",
		"ffffffffffffffffffffffffffffffff",
		"03000200040005000006000700080009",
	};
	char	hex[33];
	size_t	i, n = 0;

	for (; *v != '\0'; v++) {
		if (*v == '-')
			continue;
		if (!isxdigit((unsigned char)*v) || n == 32)
			return (0);
		hex[n++] = (char)tolower((unsigned char)*v);
	}
	hex[n] = '\0';
	if (n != 32)
		return (0);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		if (strcmp(hex, bad[i]) == 0)
			return (0);
	return (1);
}

/* Whether a serial is one: no firmware placeholder, not one char over. */
static int
box_serial_ok(const char *v)
{
	static const char *const	bad[] = {
		"Not Settable", "Not Specified", "Default string",
		"To be filled by O.E.M.", "System Serial Number",
		"0123456789", "None",
	};
	size_t	i;
	int	same = 1;

	while (isspace((unsigned char)*v))
		v++;
	if (*v == '\0')
		return (0);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		if (strcasecmp(v, bad[i]) == 0)
			return (0);
	for (i = 1; v[i] != '\0'; i++)
		if (v[i] != v[0])
			same = 0;
	return (!same);
}

int
gpu_box_ident(const char *sysroot, uint8_t out[GPU_ROM_SHA])
{
	char	dir[PATH_MAX], v[128], serial[128], line[300];

	memset(out, 0, GPU_ROM_SHA);
	if (snprintf(dir, sizeof(dir), "%s/class/dmi/id", sysroot) >=
	    (int)sizeof(dir))
		return (-1);
	if (sys_line(dir, "product_uuid", v, sizeof(v)) == 0 &&
	    box_uuid_ok(v))
		(void)snprintf(line, sizeof(line), "uuid %s", v);
	else if (sys_line(dir, "board_serial", serial, sizeof(serial)) == 0 &&
	    box_serial_ok(serial) && sys_line(dir, "product_name", v,
	    sizeof(v)) == 0 && v[0] != '\0')
		(void)snprintf(line, sizeof(line), "board %s|%s", serial, v);
	else
		return (-1);
	sha256(line, strlen(line), out);
	return (0);
}

uint64_t
gpu_rom_walk(const uint8_t *rom, size_t n)
{
	size_t		image = 0, pds;
	uint16_t	length, dlen;
	int		last;

	do {
		/* The header: on a sector, whole, 55 AA. */
		if (image % ROM_SECTOR != 0 || image > n ||
		    n - image < ROM_HEADER_SIZE ||
		    le_get16(rom + image) != 0xaa55)
			break;
		/* Its PCIR: aligned, within the bytes, its length sane. */
		pds = image + le_get16(rom + image + ROM_PTR_TO_PCIR);
		if (pds % 4 != 0 || pds > n || n - pds < PCIR_DATA_LEN + 2 ||
		    memcmp(rom + pds, "PCIR", 4) != 0)
			break;
		dlen = le_get16(rom + pds + PCIR_DATA_LEN);
		if (dlen < ROM_PCIR_LEN_MIN || dlen == 0xffff ||
		    n - pds < dlen)
			break;
		last = rom[pds + PCIR_LAST] & PCIR_LAST_BIT;
		length = le_get16(rom + pds + PCIR_IMAGE_LEN);
		image += (size_t)length * ROM_SECTOR;
		/* The next must hold a header too, or the walk ends here. */
		if (!last && (image > n || n - image < ROM_HEADER_SIZE ||
		    le_get16(rom + image) != 0xaa55))
			break;
	} while (length != 0 && !last);
	return (image < n ? image : n);
}

/* The file name of kind for id under master: 0, or -1 with name "". */
static int
blob_name(const uint8_t master[KEYS_MASTER_LEN], int kind,
    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1])
{
	char	ident[GPU_ROM_ID_LEN];

	name[0] = '\0';
	if (gpu_rom_ident(id, ident, sizeof(ident)) != 0 ||
	    keys_blob_name(master, kind, ident, name) != 0)
		return (-1);
	return (0);
}

/*
 * The sealed file name under dirfd into pt (len bytes exactly): 0, 1 no
 * file, -1 one that does not open.
 */
static int
blob_open_named(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    const char *name, uint8_t *pt, size_t len)
{
	uint8_t		 blob[KEYS_BLOB_OVERHEAD + GPU_ROM_NOTE_LEN + 1], *p;
	struct stat	 st;
	size_t		 plen;
	ssize_t		 r;
	int		 fd, rv = -1;

	/* O_NONBLOCK: a FIFO planted at the name cannot stall the open. */
	if ((fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
	r = read(fd, blob, sizeof(blob));
	(void)close(fd);
	if (r > 0 && keys_blob_open(master, name, blob, (size_t)r, &p,
	    &plen) == 0 && plen == len) {
		memcpy(pt, p, len);
		rv = 0;
	}
	explicit_bzero(blob, sizeof(blob));
	return (rv);
}

/* The sealed file of kind for id under dirfd: as blob_open_named. */
static int
blob_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const struct gpu_rom_id *id, uint8_t *pt, size_t len)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (blob_name(master, kind, id, name) != 0)
		return (-1);
	return (blob_open_named(dirfd, master, name, pt, len));
}

int
gpu_rom_rec_list(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    struct gpu_rom_rec *out, size_t max, size_t *n, size_t *more)
{
	uint8_t			 pt[GPU_ROM_REC_LEN];
	char			 name[KEYS_BLOB_NAME_LEN + 1];
	struct gpu_rom_rec	 rec;
	struct dirent		*de;
	DIR			*d;
	size_t			 i;
	int			 fd;

	*n = *more = 0;
	/* Its own descriptor: the directory's offset is not dirfd's. */
	if ((fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	if ((d = fdopendir(fd)) == NULL) {
		(void)close(fd);
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (strlen(de->d_name) != KEYS_BLOB_NAME_LEN ||
		    blob_open_named(dirfd, master, de->d_name, pt,
		    sizeof(pt)) != 0 ||
		    gpu_rom_rec_parse(pt, sizeof(pt), &rec) != 0 ||
		    blob_name(master, KEYS_BLOB_GPU, &rec.id, name) != 0 ||
		    strcmp(name, de->d_name) != 0)
			continue;
		if (*n == max) {
			(*more)++;
			continue;
		}
		/* By address, then the ids: F9's order, not the names'. */
		for (i = *n; i > 0 && (strcmp(out[i - 1].id.addr,
		    rec.id.addr) > 0 || (strcmp(out[i - 1].id.addr,
		    rec.id.addr) == 0 && memcmp(&out[i - 1].id.vendor,
		    &rec.id.vendor, 4 * sizeof(uint32_t)) > 0)); i--)
			out[i] = out[i - 1];
		out[i] = rec;
		(*n)++;
	}
	(void)closedir(d);
	explicit_bzero(pt, sizeof(pt));
	return (0);
}

int
gpu_nic_rec_list(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    struct gpu_nic_rec *out, size_t max, size_t *n, size_t *more)
{
	uint8_t			 pt[GPU_NIC_REC_LEN];
	char			 name[KEYS_BLOB_NAME_LEN + 1];
	struct gpu_nic_rec	 rec;
	struct dirent		*de;
	DIR			*d;
	size_t			 i;
	int			 fd;

	*n = *more = 0;
	if ((fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	if ((d = fdopendir(fd)) == NULL) {
		(void)close(fd);
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (strlen(de->d_name) != KEYS_BLOB_NAME_LEN ||
		    blob_open_named(dirfd, master, de->d_name, pt,
		    sizeof(pt)) != 0 ||
		    gpu_nic_rec_parse(pt, sizeof(pt), &rec) != 0 ||
		    blob_name(master, KEYS_BLOB_NIC, &rec.id, name) != 0 ||
		    strcmp(name, de->d_name) != 0)
			continue;
		if (*n == max) {
			(*more)++;
			continue;
		}
		for (i = *n; i > 0 && strcmp(out[i - 1].id.addr,
		    rec.id.addr) > 0; i--)
			out[i] = out[i - 1];
		out[i] = rec;
		(*n)++;
	}
	(void)closedir(d);
	explicit_bzero(pt, sizeof(pt));
	return (0);
}

int
gpu_nic_rec_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, struct gpu_nic_rec *rec)
{
	uint8_t	pt[GPU_NIC_REC_LEN];
	int	rc;

	if ((rc = blob_read(dirfd, master, KEYS_BLOB_NIC, id, pt,
	    sizeof(pt))) != 0)
		return (rc);
	if (gpu_nic_rec_parse(pt, sizeof(pt), rec) != 0 ||
	    !id_same(&rec->id, id))
		return (-1);
	return (0);
}

int
gpu_rom_rec_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, struct gpu_rom_rec *rec)
{
	uint8_t	pt[GPU_ROM_REC_LEN];
	int	rc;

	if ((rc = blob_read(dirfd, master, KEYS_BLOB_GPU, id, pt,
	    sizeof(pt))) != 0)
		return (rc);
	if (gpu_rom_rec_parse(pt, sizeof(pt), rec) != 0 ||
	    !id_same(&rec->id, id))
		return (-1);
	return (0);
}

int
gpu_rom_note_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, struct gpu_rom_note *note)
{
	uint8_t	pt[GPU_ROM_NOTE_LEN];
	int	rc;

	if ((rc = blob_read(dirfd, master, KEYS_BLOB_GPU_NOTE, id, pt,
	    sizeof(pt))) != 0)
		return (rc);
	if (gpu_rom_note_parse(pt, sizeof(pt), note) != 0 ||
	    !id_same(&note->id, id))
		return (-1);
	return (0);
}

static size_t
seal(const uint8_t master[KEYS_MASTER_LEN], int kind,
    const struct gpu_rom_id *id, const uint8_t *pt, size_t len,
    char name[KEYS_BLOB_NAME_LEN + 1], uint8_t *out, size_t cap)
{
	char	ident[GPU_ROM_ID_LEN];

	name[0] = '\0';
	if (gpu_rom_ident(id, ident, sizeof(ident)) != 0 ||
	    keys_blob_name(master, kind, ident, name) != 0 ||
	    cap < len + KEYS_BLOB_OVERHEAD)
		return (0);
	return (keys_blob_seal(master, name, pt, len, out, cap));
}

size_t
gpu_rom_rec_seal(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_rec *rec, char name[KEYS_BLOB_NAME_LEN + 1],
    uint8_t *out, size_t cap)
{
	uint8_t	pt[GPU_ROM_REC_LEN];

	gpu_rom_rec_pack(rec, pt);
	return (seal(master, KEYS_BLOB_GPU, &rec->id, pt, sizeof(pt), name,
	    out, cap));
}

int
gpu_rom_note_name(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1])
{
	return (blob_name(master, KEYS_BLOB_GPU_NOTE, id, name));
}

int
gpu_rom_rec_name(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1])
{
	return (blob_name(master, KEYS_BLOB_GPU, id, name));
}

size_t
gpu_rom_note_seal(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_note *note, char name[KEYS_BLOB_NAME_LEN + 1],
    uint8_t *out, size_t cap)
{
	uint8_t	pt[GPU_ROM_NOTE_LEN];

	gpu_rom_note_pack(note, pt);
	return (seal(master, KEYS_BLOB_GPU_NOTE, &note->id, pt, sizeof(pt),
	    name, out, cap));
}

size_t
gpu_nic_rec_seal(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_nic_rec *rec, char name[KEYS_BLOB_NAME_LEN + 1],
    uint8_t *out, size_t cap)
{
	uint8_t	pt[GPU_NIC_REC_LEN];

	gpu_nic_rec_pack(rec, pt);
	return (seal(master, KEYS_BLOB_NIC, &rec->id, pt, sizeof(pt), name,
	    out, cap));
}

int
gpu_nic_rec_name(const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *id, char name[KEYS_BLOB_NAME_LEN + 1])
{
	return (blob_name(master, KEYS_BLOB_NIC, id, name));
}

int
gpu_rom_judge(int rc, const struct gpu_rom_rec *rec,
    const struct gpu_rom_rec *seen, const struct gpu_rom_note *note)
{
	if (rc == 1)
		return (GPU_ROM_NO_RECORD);
	if (rc != 0 || !id_same(&rec->id, &seen->id))
		return (GPU_ROM_RECORD_BAD);
	if (rec->src == seen->src && rec->len == seen->len &&
	    rec->watched == seen->watched &&
	    memcmp(rec->sha, seen->sha, GPU_ROM_SHA) == 0)
		return (GPU_ROM_APPROVED);
	return (note != NULL ? GPU_ROM_CHANGED_VM : GPU_ROM_CHANGED);
}

const char *
gpu_rom_words(int answer)
{
	static const char *const	words[] = {
		[GPU_ROM_UNJUDGED] = "not read",
		[GPU_ROM_APPROVED] = "approved",
		[GPU_ROM_NO_RECORD] = "no recorded ROM",
		[GPU_ROM_RECORD_BAD] = "record does not open",
		[GPU_ROM_CHANGED] = "ROM changed",
		[GPU_ROM_CHANGED_VM] = "ROM changed after its last guest",
	};

	if (answer < 0 || (size_t)answer >= sizeof(words) / sizeof(words[0]))
		return ("?");
	return (words[answer]);
}

const char *
gpu_rom_src_words(uint32_t src)
{
	switch (src) {
	case GPU_ROM_SRC_CARD:
		return ("card");
	case GPU_ROM_SRC_BOOT:
		return ("boot copy");
	case GPU_ROM_SRC_NONE:
		return ("no image");
	default:
		return ("?");
	}
}

int
gpu_rom_id_read(const char *sysroot, const char *addr, struct gpu_rom_id *id)
{
	char	dir[PATH_MAX], v[32];

	memset(id, 0, sizeof(*id));
	if (!addr_ok(addr) || snprintf(dir, sizeof(dir),
	    "%s/bus/pci/devices/%s", sysroot, addr) >= (int)sizeof(dir) ||
	    sys_line(dir, "vendor", v, sizeof(v)) != 0)
		return (-1);
	id->vendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "device", v, sizeof(v)) != 0)
		return (-1);
	id->device = (uint32_t)strtoul(v, NULL, 16);
	(void)strlcpy(id->addr, addr, sizeof(id->addr));
	if (sys_line(dir, "subsystem_vendor", v, sizeof(v)) == 0)
		id->subvendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "subsystem_device", v, sizeof(v)) == 0)
		id->subdevice = (uint32_t)strtoul(v, NULL, 16);
	return (0);
}

int
gpu_rom_nics(const char *sysroot, struct gpu_rom_id *out, size_t max)
{
	struct gpu_fn	*fn;
	char		 rom[PATH_MAX];
	size_t		 n, i;
	int		 k = 0;

	if ((fn = gpu_scan(sysroot, &n)) == NULL)
		return (-1);
	for (i = 0; i < n && (size_t)k < max; i++) {
		if (!fn[i].cls_ok || !gpu_is_net(&fn[i]) ||
		    snprintf(rom, sizeof(rom), "%s/bus/pci/devices/%s/rom",
		    sysroot, fn[i].addr) >= (int)sizeof(rom))
			continue;
		/* A ROM: the wizard's question, or F9 at its first use. */
		if (access(rom, F_OK) == 0 || errno != ENOENT)
			continue;
		if (gpu_rom_id_read(sysroot, fn[i].addr, &out[k]) == 0)
			k++;
	}
	free(fn);
	return (k);
}

/*
 * A pci.ids line into line (len bytes), its newline gone: 1, a line
 * whole; 0, one too long or with a NUL (read to its end, no line); -1,
 * the end of the file.
 */
static int
ids_line(FILE *f, char *line, size_t len)
{
	size_t	n = 0;
	int	c, whole = 1;

	while ((c = getc(f)) != EOF && c != '\n') {
		if (c == '\0' || n + 1 >= len)
			whole = 0;
		else
			line[n++] = (char)c;
	}
	line[n] = '\0';
	if (c == EOF && n == 0 && whole)
		return (-1);
	return (whole);
}

/* A pci.ids line's id: 4 hex digits and two spaces, its name after. */
#define IDS_ID		6

/* The id at the start of s: 0, or -1 when it is no id. */
static int
ids_hex(const char *s, uint32_t *v)
{
	int	i;

	for (i = 0; i < 4; i++)
		if (!isxdigit((unsigned char)s[i]))
			return (-1);
	if (s[4] != ' ' || s[5] != ' ' || s[IDS_ID] == '\0')
		return (-1);
	*v = (uint32_t)strtoul(s, NULL, 16);	/* ends at the space */
	return (0);
}

/* A name from the file into out, each byte not printable ASCII a '?'. */
static void
ids_text(const char *s, char *out, size_t len)
{
	size_t	i;

	for (i = 0; s[i] != '\0' && i + 1 < len; i++)
		out[i] = s[i] >= ' ' && s[i] <= '~' ? s[i] : '?';
	out[i] = '\0';
}

/* id's vendor and device line in f: the names into buf, 0; or -1. */
static int
ids_find(FILE *f, const struct gpu_rom_id *id, char *buf, size_t len)
{
	char		 line[GPU_IDS_LINE], ven[GPU_ROM_NAME_LEN];
	char		 dev[GPU_ROM_NAME_LEN];
	uint32_t	 v;
	int		 in = 0, whole;

	while ((whole = ids_line(f, line, sizeof(line))) != -1) {
		if (line[0] == '#' || line[0] == '\0' || !whole) {
			/* A vendor's line too long ends id's vendor too. */
			if (in && line[0] != '\t' && line[0] != '#')
				return (-1);
			continue;
		}
		if (line[0] != '\t') {
			/* The next vendor, or the classes: id's are done. */
			if (in)
				return (-1);
			if (ids_hex(line, &v) == 0 && v == id->vendor) {
				ids_text(line + IDS_ID, ven, sizeof(ven));
				in = 1;
			}
		} else if (in && ids_hex(line + 1, &v) == 0 &&
		    v == id->device) {
			ids_text(line + 1 + IDS_ID, dev, sizeof(dev));
			(void)snprintf(buf, len, "%s %s", ven, dev);
			return (0);
		}
	}
	return (-1);
}

int
gpu_rom_id_name(const char *path, const struct gpu_rom_id *id, char *buf,
    size_t len)
{
	struct stat	 sb;
	FILE		*f = NULL;
	int		 fd, rc = -1;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
	    O_NONBLOCK)) != -1 && fstat(fd, &sb) == 0 &&
	    S_ISREG(sb.st_mode) && (f = fdopen(fd, "r")) != NULL)
		rc = ids_find(f, id, buf, len);
	if (f != NULL)
		(void)fclose(f);
	else if (fd != -1)
		(void)close(fd);
	if (rc != 0)
		(void)snprintf(buf, len, "%04x:%04x", id->vendor, id->device);
	return (rc);
}
