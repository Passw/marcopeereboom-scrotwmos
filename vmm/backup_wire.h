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
 * backup_wire -- the records between dom0 and swm-tt, ttvm's
 * /init (doc/design-timemachine-place.md, "ttvm"), one
 * header both sides include, as scrub_wire.h is for the scrub.
 *
 * The bus of ttvm, a SOCK_STREAM socket pair whose other end
 * dom0 keeps.  A record is a backup_hdr, then len bytes of payload, at
 * most BACKUP_PAYLOAD_MAX; little-endian, every field naturally aligned,
 * the offsets asserted below.  dom0 sends one command and reads one
 * REPLY before the next; the guest sends nothing else but PROGRESS while
 * a command runs, one each BACKUP_PROGRESS_S from a thread of its own,
 * a header with no payload, so dom0's reply limit times the agent's
 * silence, not the place's disk's (a whole home takes half an hour, a
 * slow disk's fsync long).  dom0's end for the job caps the whole.  dom0
 * trusts no byte of a REPLY: backup_reply_ok holds its length to what
 * the command allows before a field is read.
 *
 * The commands: MOUNT the place (and run the probe, take the lock file,
 * sweep the .part files and the orphans; with BACKUP_MOUNT_RO none of
 * these, the file system mounted read-only, and no command that writes
 * taken: rescue's list and open; with BACKUP_MOUNT_MAKE the path's
 * directories made first: place init's), GET or PUT a small file, LIST
 * the place, UNLINK names, COPY a point from the read-only disk into a
 * copy and its manifest as .part files, READ a range of a file back
 * (nothing cached), PUBLISH a copy COPY wrote, DONE (sync, unmount,
 * power off).  A name is the place's own: BACKUP_NAME_MAX bytes at most
 * of [0-9a-z.], no leading dot, NUL-padded.  A copy's name is
 * BACKUP_COPY_NAME hex digits (keys_copy_name's), its manifest the same
 * and ".m"; a copy is one only with its manifest, and either alone is an
 * orphan, which MOUNT's sweep removes.
 */

#ifndef _BACKUP_WIRE_H_
#define _BACKUP_WIRE_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BACKUP_MAGIC		0x50554b42U	/* "BKUP" */
#define BACKUP_VERSION		1
/* A 1 TiB home's manifest is 32 MiB (1 MiB chunks, 32 bytes each). */
#define BACKUP_PAYLOAD_MAX	(64U << 20)
#define BACKUP_NAME_MAX		80
#define BACKUP_COPY_NAME	32	/* hex digits: keys_copy_name's */
#define BACKUP_PART_LEN		16	/* a .part's random suffix, padded */
#define BACKUP_READ_MAX		(16U << 20)
#define BACKUP_UUID_TEXT	40	/* MOUNT's reply: the UUID, NUL-padded */
#define BACKUP_READ_DIRECT	0x1	/* O_DIRECT, IO where the place has none */
#define BACKUP_MOUNT_RO		0x1	/* MOUNT's flags: read the place only */
#define BACKUP_MOUNT_MAKE	0x2	/* place init's: path made, not there */
/* The share's: the path's last directory made, its parent there. */
#define BACKUP_MOUNT_LEAF	0x4

/* dom0's. */
#define BACKUP_MOUNT		1
#define BACKUP_GET		2
#define BACKUP_PUT		3
#define BACKUP_LIST		4
#define BACKUP_UNLINK		5
#define BACKUP_COPY		6
#define BACKUP_DONE		7
#define BACKUP_READ		8
#define BACKUP_PUBLISH		9
/* The guest's. */
#define BACKUP_REPLY		16
#define BACKUP_PROGRESS		17
#define BACKUP_PROGRESS_S	1	/* the most often one is sent */

/* A REPLY's code. */
#define BACKUP_OK		0
#define BACKUP_ENOENT		1	/* no such name */
#define BACKUP_EXISTS		2	/* the copy's name is taken */
#define BACKUP_FULL		3	/* ENOSPC, EDQUOT, or the fit rule */
#define BACKUP_REFUSED		4	/* the probe failed */
#define BACKUP_ABSENT		5	/* the filesystem is not there */
#define BACKUP_LOCKED		6	/* another writer holds the lock */
#define BACKUP_IO		7	/* any other failure */
#define BACKUP_BAD		8	/* a command the guest cannot take */
#define BACKUP_OTHER		9	/* another writer: a copy appeared */
/* byol's directory place, refused by the host's rule: flags say why. */
#define BACKUP_UNFIT		10
#define BACKUP_U_OWNER		1	/* a directory on its way not root's */
#define BACKUP_U_LINK		2	/* a symlink on its way */
#define BACKUP_U_NOTDIR		3	/* a name on its way not a dir */
#define BACKUP_U_FS		4	/* not a disk's or a network's */
#define BACKUP_U_DISK		5	/* on the store's disk */
#define BACKUP_U_NODISK		6	/* its disk not found */
#define BACKUP_U_OPEN		7	/* others may read it */
#define BACKUP_U_SQUASH		8	/* not root's: root squashed */

/* A place's kind. */
#define BACKUP_USB		1
#define BACKUP_NFS		2
#define BACKUP_SMB		3
/* byol's: a directory the user mounted, its path in addr (no VM). */
#define BACKUP_DIR		4

/* The probe's results, a REPLY's flags to MOUNT. */
#define BACKUP_P_SPARSE		0x01
#define BACKUP_P_PUNCH		0x02
#define BACKUP_P_SEEK		0x04
#define BACKUP_P_LINK		0x08
#define BACKUP_P_CLONE		0x10
#define BACKUP_P_NEED		(BACKUP_P_SPARSE | BACKUP_P_PUNCH | \
				    BACKUP_P_SEEK | BACKUP_P_LINK)

struct backup_hdr {
	uint32_t	magic;
	uint16_t	type;
	uint16_t	version;
	uint32_t	len;		/* payload bytes */
	uint32_t	zero;
};

/*
 * MOUNT's payload.  usb: the filesystem's UUID as text on the place disk
 * ("" the one file system the disk holds; none, or two, refused), path
 * below its root (a leading "/" that root; no "..", no link).  nfs: addr the export, "<IP>:/<export>" (an address,
 * not a name: the agent has no resolver), NFS 4.2.  smb: addr the share,
 * "//<IP>/<share>", user and pass its account's, SMB 3.1.1.  Either way
 * path below the target's root, the VM's network the one it was given.
 */
struct backup_mount {
	uint32_t	kind;
	uint32_t	flags;		/* one BACKUP_MOUNT_*, or 0 */
	char		uuid[40];
	char		path[256];
	char		addr[256];
	char		user[64];
	char		pass[128];
};

/* A copy's run: off and len on the point; data 1 written, 0 punched. */
struct backup_range {
	uint64_t	off;
	uint64_t	len;
	uint32_t	data;
	uint32_t	zero;
};

/*
 * COPY's payload: this, nranges backup_range, then manlen bytes of
 * manifest.  base "" for a whole copy, else the copy the runs differ
 * from, reflinked first.
 */
struct backup_copy {
	char		name[BACKUP_NAME_MAX];
	char		base[BACKUP_NAME_MAX];
	uint64_t	size;
	uint32_t	nranges;
	uint32_t	manlen;
};

/*
 * READ's payload: len bytes of name from off, at most BACKUP_READ_MAX;
 * with BACKUP_READ_DIRECT, off and len multiples of 512.
 */
struct backup_read {
	char		name[BACKUP_NAME_MAX];
	uint64_t	off;
	uint32_t	len;
	uint32_t	flags;
};

/* PUBLISH's payload: the copy COPY wrote, and its .part's suffix. */
struct backup_publish {
	char		name[BACKUP_NAME_MAX];
	char		part[BACKUP_PART_LEN];
};

/*
 * A REPLY's fixed part; GET's file, LIST's names (each NUL-ended), READ's
 * bytes and COPY's .part suffix (BACKUP_PART_LEN) follow it.  MOUNT:
 * flags the probe's, a the place's free bytes, b its size, then the
 * file system's UUID (BACKUP_UUID_TEXT).  COPY: a the bytes written.
 * READ: a the bytes.
 */
struct backup_reply {
	uint32_t	code;
	uint32_t	flags;
	uint64_t	a;
	uint64_t	b;
};

_Static_assert(sizeof(struct backup_hdr) == 16 &&
    sizeof(struct backup_mount) == 752 &&
    sizeof(struct backup_range) == 24 &&
    sizeof(struct backup_copy) == 176 &&
    sizeof(struct backup_reply) == 24 &&
    sizeof(struct backup_read) == 96 &&
    sizeof(struct backup_publish) == 96,
    "a backup_wire record is not its documented length");
_Static_assert(offsetof(struct backup_hdr, len) == 8 &&
    offsetof(struct backup_mount, uuid) == 8 &&
    offsetof(struct backup_mount, path) == 48 &&
    offsetof(struct backup_mount, addr) == 304 &&
    offsetof(struct backup_copy, size) == 160 &&
    offsetof(struct backup_copy, nranges) == 168 &&
    offsetof(struct backup_reply, a) == 8,
    "a backup_wire field is not at its documented offset");

/* A record's header: 1 when it is type t of this version, len its own. */
static inline int
backup_hdr_ok(const struct backup_hdr *h, uint16_t t)
{
	return (h->magic == BACKUP_MAGIC && h->type == t &&
	    h->version == BACKUP_VERSION && h->zero == 0 &&
	    h->len <= BACKUP_PAYLOAD_MAX);
}

static inline void
backup_hdr_set(struct backup_hdr *h, uint16_t t, uint32_t len)
{
	memset(h, 0, sizeof(*h));
	h->magic = BACKUP_MAGIC;
	h->type = t;
	h->version = BACKUP_VERSION;
	h->len = len;
}

/*
 * A name the place may hold: NUL-ended inside BACKUP_NAME_MAX, not
 * empty, [0-9a-z.] only, no leading dot (no ".", "..", or hidden file).
 * 1 when it is one.
 */
static inline int
backup_name_ok(const char *n)
{
	size_t	i;

	if (n[0] == '\0' || n[0] == '.')
		return (0);
	for (i = 0; i < BACKUP_NAME_MAX && n[i] != '\0'; i++)
		if (!((n[i] >= '0' && n[i] <= '9') ||
		    (n[i] >= 'a' && n[i] <= 'z') || n[i] == '.'))
			return (0);
	return (i < BACKUP_NAME_MAX);
}

/* A copy's name: BACKUP_COPY_NAME lower-case hex digits.  1 when it is. */
static inline int
backup_copy_name_ok(const char *n)
{
	size_t	i;

	for (i = 0; i < BACKUP_COPY_NAME; i++)
		if (!((n[i] >= '0' && n[i] <= '9') ||
		    (n[i] >= 'a' && n[i] <= 'f')))
			return (0);
	return (n[i] == '\0');
}

/*
 * A file system's UUID as MOUNT's reply gives it: 1 to 36 of
 * [0-9A-Fa-f-], NUL-ended inside BACKUP_UUID_TEXT (it goes into the
 * record's address, "usb:<UUID>/<path>", and onto rescue's screen).
 * 1 when it is.
 */
static inline int
backup_uuid_ok(const char *u)
{
	size_t	i;

	for (i = 0; i < BACKUP_UUID_TEXT && u[i] != '\0'; i++)
		if (!((u[i] >= '0' && u[i] <= '9') ||
		    (u[i] >= 'a' && u[i] <= 'f') ||
		    (u[i] >= 'A' && u[i] <= 'F') || u[i] == '-'))
			return (0);
	return (i > 0 && i <= 36);
}

/*
 * A REPLY as dom0 reads it: the header a REPLY's, its payload at least
 * the fixed part and at most max beyond it.  1 when it is.
 */
static inline int
backup_reply_ok(const struct backup_hdr *h, uint32_t max)
{
	return (backup_hdr_ok(h, BACKUP_REPLY) &&
	    h->len >= sizeof(struct backup_reply) &&
	    h->len - sizeof(struct backup_reply) <= max);
}

#endif /* _BACKUP_WIRE_H_ */
