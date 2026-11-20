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
 * mon_place.c -- the copy child's work (mon_place.h).  The steps are the
 * design's ("Copying"): the anchor's pair checked; the place mounted;
 * its copies listed by their manifests; the base the record names, its
 * sealed manifest held to the record's hash; the runs a copy writes;
 * the new manifest, its chunks hashed off the point; COPY; every chunk
 * the copy wrote read back off the place and checked; PUBLISH; the
 * copies thinned by the keep set.  The anchor moves after, in the
 * caller (place_anchor_move): the copy child has no store, and its
 * filter (place_cage) no open.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <arpa/inet.h>

#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/seccomp.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libcompat/timingsafe.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/helper.h"	/* helper_disk_place */
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/seccomp.h"

_Static_assert(BACKUP_COPY_NAME == KEYS_COPY_NAME_LEN,
    "the wire's copy name is keys_copy_name's");
_Static_assert(BACKUP_READ_MAX >= (1U << KEYS_CHUNK_SHIFT_MAX) &&
    BACKUP_READ_MAX % KEYS_CHUNK == 0,
    "a READ holds whole chunks");

/* The most copies one place lists: a points' keep set's worth, and room. */
#define PLACE_COPIES_MAX	POINTS_MAX

/* A copy on the place, as its manifest says. */
struct copy {
	char		name[KEYS_COPY_NAME_LEN + 1];
	char		hour[16];
	time_t		t;
	uint64_t	seq;
};

/* A job's working state. */
struct work {
	struct backup_vm	*vm;
	const struct place_job	*j;
	struct place_out	*o;
	uint8_t			*man;		/* a GET's, BACKUP_PAYLOAD_MAX */
	struct copy		 c[PLACE_COPIES_MAX];
	size_t			 nc;
	/* The base: its manifest's plaintext, kept (in base_buf). */
	uint8_t			*base_buf;
	struct keys_manifest	 bm;
	const uint8_t		*bruns, *bchunks;	/* bchunks: bdense */
	uint8_t			*bdense;	/* its hashes, one a chunk */
	int			 have_base;
	/* What the copy writes, and the new manifest. */
	struct backup_range	*r;
	size_t			 nr, rcap, rmax;
	uint64_t		*runs;		/* off, len pairs */
	size_t			 nruns, runcap;
	int			 coarse;	/* the runs at chunk grain */
	uint8_t			*chunks;	/* the new hashes, dense */
	uint8_t			*touched;	/* a chunk to read back */
	uint8_t			*carried;	/* its hash the base's (hash_chunks) */
	/* The new manifest: its plaintext, parsed back, and sealed. */
	uint8_t			*pt, *sealed;
	size_t			 ptlen, slen;
	struct keys_manifest	 nm;
	const uint8_t		*nruns_le, *nhashes;
	uint64_t		 size, nchunks;
	uint32_t		 shift;		/* the chunk's, 1 << shift */
	uint64_t		 chunk;
	uint8_t			*buf;		/* BACKUP_READ_MAX */
	const char		*stage;		/* the command a reply is for */
	const char		*hdr_fixed;	/* a header written again */
	/* The place's pins under the record's manifest key; NULL none. */
	const struct keys_pins	*pins;
};

static const char *const	code_names[PLACE_CODES] = {
	"copied", "scrubbed", "today's copy is there (no reflink)",
	"absent", "refused", "locked by another box", "full",
	"another writer", "the clock is behind the last copy",
	"this hour's copy is there", "a copy damaged", "unreachable",
	"failed", "made", "adopted, its copies kept", "took too long"
};

const char *
place_code_name(int code)
{
	return (code >= 0 && code < PLACE_CODES ? code_names[code] : "?");
}

void
place_out_take(struct place_out *o)
{
	if (o->code < 0 || o->code >= PLACE_CODES)
		o->code = PLACE_FAILED;
	o->why[sizeof(o->why) - 1] = '\0';
	o->last[sizeof(o->last) - 1] = '\0';
	o->bad[sizeof(o->bad) - 1] = '\0';
	o->uuid[sizeof(o->uuid) - 1] = '\0';
	o->anchor.copy[sizeof(o->anchor.copy) - 1] = '\0';
	o->anchor.hour[sizeof(o->anchor.hour) - 1] = '\0';
}

const char *
place_probe_lack(uint32_t flags)
{
	return (!(flags & BACKUP_P_SPARSE) ? "holes" :
	    !(flags & BACKUP_P_PUNCH) ? "punched holes" :
	    !(flags & BACKUP_P_SEEK) ? "SEEK_DATA" : "hard links");
}

const char *
place_unfit_why(uint32_t flags)
{
	switch (flags) {
	case BACKUP_U_OWNER:
		return ("a directory on its way is not root's alone");
	case BACKUP_U_LINK:
		return ("a symlink on its way");
	case BACKUP_U_NOTDIR:
		return ("a name on its way is no directory");
	case BACKUP_U_FS:
		return ("not a disk's or a network's file system");
	case BACKUP_U_DISK:
		return ("on the disk the store is on");
	case BACKUP_U_NODISK:
		return ("its disk not found");
	case BACKUP_U_SQUASH:
		return ("not root's, root squashed: export it "
		    "no_root_squash");
	case BACKUP_U_OPEN:
		return ("others may read it: mount it so root alone reads it "
		    "(cifs: dir_mode=0700,file_mode=0600)");
	default:
		return ("refused");
	}
}

const char *
place_kind_name(uint32_t kind)
{
	switch (kind) {
	case KEYS_PLACE_USB:
		return ("usb");
	case KEYS_PLACE_NFS:
		return ("nfs");
	case KEYS_PLACE_SMB:
		return ("smb");
	case KEYS_PLACE_DIR:
		return ("dir");
	default:
		return ("?");
	}
}

int
place_backup_kind(uint32_t kind)
{
	switch (kind) {
	case KEYS_PLACE_USB:
		return (BACKUP_USB);
	case KEYS_PLACE_NFS:
		return (BACKUP_NFS);
	case KEYS_PLACE_SMB:
		return (BACKUP_SMB);
	case KEYS_PLACE_DIR:
		return (BACKUP_DIR);
	default:
		return (0);	/* the agent refuses it */
	}
}

int
place_rec_addr(char *out, size_t cap, uint32_t kind, const char *uuid,
    const char *addr, const char *path)
{
	size_t	al;

	if (kind == KEYS_PLACE_USB)
		return (snprintf(out, cap, "usb:%s/%s", uuid, path) < (int)cap ?
		    0 : -1);
	for (al = strlen(addr); al > 0 && addr[al - 1] == '/'; al--)
		;
	return (snprintf(out, cap, "%.*s/%s", (int)al, addr, path) < (int)cap ?
	    0 : -1);
}

int
place_net_host(const struct keys_place_rec *rec, uint32_t *ip)
{
	struct in_addr	 a;
	const char	*h;
	char		 host[INET_ADDRSTRLEN];
	size_t		 n;

	if (rec->kind == KEYS_PLACE_NFS && strncmp(rec->addr, "nfs:", 4) == 0)
		n = strcspn(h = rec->addr + 4, ":");
	else if (rec->kind == KEYS_PLACE_SMB &&
	    strncmp(rec->addr, "smb://", 6) == 0)
		n = strcspn(h = rec->addr + 6, "/");
	else
		return (-1);
	if (n == 0 || n >= sizeof(host))
		return (-1);
	memcpy(host, h, n);
	host[n] = '\0';
	if (inet_pton(AF_INET, host, &a) != 1)
		return (-1);
	*ip = ntohl(a.s_addr);
	return (0);
}

int
place_dir_parse(const char *where, const char *path, char *addr,
    size_t alen, const char **why)
{
	const char	*c;
	size_t		 n;
	int		 r;

	*why = PLACE_DIR_ONLY;
	if (where[0] != '/' || strchr(where, '\n') != NULL)
		return (-1);
	/* Each name on the way a name: none empty, no ".", no "..". */
	for (c = where + 1; *c != '\0'; c += n + (c[n] == '/')) {
		n = strcspn(c, "/");
		if (n == 0 || (n == 1 && c[0] == '.') ||
		    (n == 2 && c[0] == '.' && c[1] == '.'))
			return (-1);
	}
	r = snprintf(addr, alen, "dir:%s%s%s", where, *path != '\0' &&
	    where[strlen(where) - 1] != '/' ? "/" : "", path);
	if (r < 0 || (size_t)r >= alen) {
		*why = "the directory's path is too long";
		return (-1);
	}
	*why = NULL;
	return (0);
}

int
place_net_parse(const char *where, const char *path, uint32_t *kind,
    char *addr, size_t alen, char *user, size_t ulen, const char **why)
{
	struct in_addr	 a;
	const char	*h, *e, *at;
	char		 host[INET_ADDRSTRLEN];
	int		 n;

	*why = "not nfs:<IP>:/<export> or smb://<account>@<IP>/<share>";
	user[0] = '\0';
	if (strncmp(where, "nfs:", 4) == 0) {
		*kind = KEYS_PLACE_NFS;
		h = where + 4;
		e = strchr(h, ':');
	} else if (strncmp(where, "smb://", 6) == 0) {
		*kind = KEYS_PLACE_SMB;
		h = where + 6;
		if ((at = strchr(h, '@')) != NULL && at < h + strcspn(h, "/")) {
			if (at == h || (size_t)(at - h) >= ulen ||
			    (size_t)(at - h) >= KEYS_PLACE_USER_MAX) {
				*why = "not account's name";
				return (-1);
			}
			memcpy(user, h, (size_t)(at - h));
			user[at - h] = '\0';
			h = at + 1;
		}
		e = strchr(h, '/');
	} else
		return (1);
	/* An SMB share by its account alone (dom0's swmtool place rule). */
	if (*kind == KEYS_PLACE_SMB && user[0] == '\0') {
		*why = "no account: smb://<account>@...";
		return (-1);
	}
	/* By its address alone: no name to resolve. */
	if (e != NULL && (size_t)(e - h) < sizeof(host)) {
		memcpy(host, h, (size_t)(e - h));
		host[e - h] = '\0';
	} else
		host[0] = '\0';
	if (inet_pton(AF_INET, host, &a) != 1 || (*kind == KEYS_PLACE_NFS ?
	    e[1] != '/' : e[1] == '\0' || e[1] == '/'))
		return (-1);
	n = snprintf(addr, alen, "%s%s%s%s", *kind == KEYS_PLACE_NFS ?
	    "nfs:" : "smb://", h, *path != '\0' && h[strlen(h) - 1] !=
	    '/' ? "/" : "", path);
	if (n < 0 || (size_t)n >= alen) {
		*why = "too long";
		return (-1);
	}
	*why = NULL;
	return (0);
}

/* The last job's end, when it is a failure: its words, or NULL. */
static const char *
place_failed(const struct helper_disk_place *p)
{
	switch (p->code) {
	case PLACE_ABSENT:
		return (p->kind == KEYS_PLACE_USB ? "not plugged in" :
		    p->kind == KEYS_PLACE_DIR ? "not mounted" :
		    "not reachable");
	case PLACE_UNREACHABLE:
		return ("not reachable");
	case PLACE_LOCKED:
		return ("locked by another box");
	case PLACE_FULL:
		return ("full");
	case PLACE_WRITER:
		return ("used by another box");
	case PLACE_BEHIND:
		return ("clock behind");
	case PLACE_DAMAGED:
		return ("damaged");
	case PLACE_LATE:
		return ("timing out");
	case PLACE_REFUSED:
	case PLACE_FAILED:
		return ("failed");
	default:
		return (NULL);
	}
}

/*
 * One value, the most pressing first: a backup running, no network for
 * one, the last one failed, the header under the old password, backups
 * timing out, none tried yet this boot, then ok.
 */
const char *
place_state_word(const struct helper_disk_place *p)
{
	const char	*w;

	if (p->kind == 0)
		return ("");
	if (p->state == HELPER_PLACE_RUNNING)
		return ("backing up");
	if (p->flags & HELPER_PLACE_F_NONET)
		return ("no network");
	if (p->state == HELPER_PLACE_DONE && (w = place_failed(p)) != NULL)
		return (w);
	if (p->flags & HELPER_PLACE_F_OLDHDR)
		return ("old password");
	if (p->flags & HELPER_PLACE_F_LATE)
		return ("timing out");
	if (p->state != HELPER_PLACE_DONE)
		return ("not tried yet");
	return (p->flags & HELPER_PLACE_F_NOREFLINK ? "daily full backups" :
	    "ok");
}

/* The job's end: code, and its words. */
static int
end(struct work *w, int code, const char *why)
{
	/* No reply because the job's end passed: that, not the VM's. */
	if (code == PLACE_UNREACHABLE && w->vm != NULL && w->vm->late)
		code = PLACE_LATE;
	w->o->code = code;
	if (why == NULL && code == PLACE_LATE && w->stage != NULL)
		(void)snprintf(w->o->why, sizeof(w->o->why),
		    "took too long: past its end at %s", w->stage);
	else if (why == NULL && code == PLACE_UNREACHABLE && w->stage != NULL)
		(void)snprintf(w->o->why, sizeof(w->o->why),
		    "unreachable: no reply to %s", w->stage);
	else if (why != NULL)
		(void)snprintf(w->o->why, sizeof(w->o->why), "%s", why);
	else
		(void)snprintf(w->o->why, sizeof(w->o->why), "%s",
		    place_code_name(code));
	return (code);
}

/* A VM reply's code as the job's. */
static int
code_of(int rc)
{
	switch (rc) {
	case BACKUP_OK:
		return (PLACE_COPIED);
	case BACKUP_EXISTS:
		return (PLACE_EXISTS);
	case BACKUP_FULL:
		return (PLACE_FULL);
	case BACKUP_REFUSED:
	case BACKUP_UNFIT:
		return (PLACE_REFUSED);
	case BACKUP_ABSENT:
		return (PLACE_ABSENT);
	case BACKUP_LOCKED:
		return (PLACE_LOCKED);
	case BACKUP_OTHER:
		return (PLACE_WRITER);
	case -1:
		return (PLACE_UNREACHABLE);
	default:
		return (PLACE_FAILED);
	}
}

/*
 * The anchor's inode, size and birth, by its fd: the path NULL, so
 * nothing is resolved (Linux 6.11), the one statx place_cage allows.
 * 0, or -1 (no birth time among them).
 */
static int
fd_statx(int fd, struct statx *sx)
{
	if (syscall(SYS_statx, fd, NULL, AT_EMPTY_PATH, STATX_INO |
	    STATX_SIZE | STATX_BTIME, sx) != 0 ||
	    (sx->stx_mask & STATX_BTIME) == 0)
		return (-1);
	return (0);
}

/*
 * MOUNT the place the record names: "usb:<UUID>/<path>".  The probe's
 * flags say whether it can reflink.
 */
static int
mount_place(struct work *w)
{
	struct backup_reply	 r;
	const char		*a = w->j->rec.addr, *slash;
	char			 uuid[BACKUP_UUID_TEXT], got[BACKUP_UUID_TEXT];
	char			 path[sizeof(w->j->rec.addr)];
	char			 dir[sizeof(w->j->rec.addr)];
	unsigned		 fl = w->j->leaf[0] != '\0' ? BACKUP_MOUNT_LEAF : 0;
	int			 rc;

	/*
	 * A directory the user mounted, "dir:/<dir>/<session>": the child
	 * walks to <dir>, the mount's root, and opens the session's below.
	 */
	if (w->j->rec.kind == KEYS_PLACE_DIR && strncmp(a, "dir:/", 5) == 0) {
		if ((slash = strrchr(a + 4, '/')) == a + 4 ||
		    (size_t)(slash - (a + 4)) >= sizeof(dir) ||
		    snprintf(path, sizeof(path), "%s%s%s", slash + 1,
		    w->j->leaf[0] != '\0' ? "/" : "", w->j->leaf) >=
		    (int)sizeof(path))
			return (end(w, PLACE_FAILED, "the record's address is "
			    "not a place's"));
		memcpy(dir, a + 4, (size_t)(slash - (a + 4)));
		dir[slash - (a + 4)] = '\0';
		w->stage = "MOUNT";
		rc = backup_vm_mount_net_flags(w->vm, fl, BACKUP_DIR, dir, path,
		    "", "", &r);
		if (rc != BACKUP_OK)
			return (end(w, code_of(rc), rc == BACKUP_UNFIT ?
			    place_unfit_why(r.flags) : NULL));
		w->o->noreflink = (r.flags & BACKUP_P_CLONE) == 0;
		w->o->free = r.a;
		return (PLACE_COPIED);
	}
	/* A network one: "nfs:<IP>:/<export>..." or "smb://<IP>/<share>...". */
	if ((w->j->rec.kind == KEYS_PLACE_NFS && strncmp(a, "nfs:", 4) == 0) ||
	    (w->j->rec.kind == KEYS_PLACE_SMB && strncmp(a, "smb://", 6) ==
	    0)) {
		w->stage = "MOUNT";
		rc = backup_vm_mount_net_flags(w->vm, fl,
		    place_backup_kind(w->j->rec.kind), a + 4,
		    w->j->leaf, w->j->rec.user,
		    w->j->rec.pass, &r);
		if (rc != BACKUP_OK)
			return (end(w, code_of(rc), rc == BACKUP_UNFIT ?
			    place_unfit_why(r.flags) : NULL));
		w->o->noreflink = (r.flags & BACKUP_P_CLONE) == 0;
		w->o->free = r.a;
		return (PLACE_COPIED);
	}
	if (w->j->rec.kind != KEYS_PLACE_USB || strncmp(a, "usb:", 4) != 0 ||
	    (slash = strchr(a + 4, '/')) == NULL ||
	    (size_t)(slash - (a + 4)) >= sizeof(uuid) || slash == a + 4)
		return (end(w, PLACE_FAILED, "the record's address is not a "
		    "place's"));
	memcpy(uuid, a + 4, (size_t)(slash - (a + 4)));
	uuid[slash - (a + 4)] = '\0';
	if (snprintf(path, sizeof(path), "%s%s%s", slash + 1,
	    w->j->leaf[0] != '\0' ? "/" : "", w->j->leaf) >= (int)sizeof(path))
		return (end(w, PLACE_FAILED, "the record's address is too "
		    "long for its directory"));
	w->stage = "MOUNT";
	rc = backup_vm_mount_usb_flags(w->vm, fl, uuid, path, &r, got);
	if (rc != BACKUP_OK)
		return (end(w, code_of(rc), NULL));
	w->o->noreflink = (r.flags & BACKUP_P_CLONE) == 0;
	w->o->free = r.a;
	return (PLACE_COPIED);
}

int
place_manifest_get(struct backup_vm *vm, const uint8_t key[KEYS_PLACE_KEY_LEN],
    const struct keys_pins *pins, const char *name, uint8_t *into, size_t cap,
    struct keys_manifest *m, const uint8_t **runs, const uint8_t **chunks,
    uint8_t sha[KEYS_PLACE_MAN_HASH_LEN])
{
	const struct keys_pins_era	*e;
	char				 mn[BACKUP_NAME_MAX];
	uint8_t				*pt, h[KEYS_PLACE_MAN_HASH_LEN];
	size_t				 len, ptlen;
	int				 rc;

	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	if ((rc = backup_vm_get(vm, mn, into, cap, &len)) != BACKUP_OK)
		return (rc == BACKUP_ENOENT ? -1 : -2);
	keys_place_man_hash(into, len, h);
	if (sha != NULL)
		memcpy(sha, h, sizeof(h));
	/* A copy of an era before: its manifest pinned, by name and hash. */
	e = pins != NULL ? keys_pins_key(pins, name, h) : NULL;
	if (keys_blob_open(e != NULL ? e->manifest : key, name, into, len, &pt,
	    &ptlen) != 0 ||
	    keys_manifest_parse(pt, ptlen, m, runs, chunks) != 0)
		return (-1);
	return (0);
}

/* place_manifest_get under the record's manifest key, its stage GET. */
static int
manifest_get(struct work *w, const char *name, uint8_t *into, size_t cap,
    struct keys_manifest *m, const uint8_t **runs, const uint8_t **chunks,
    uint8_t sha[KEYS_PLACE_MAN_HASH_LEN])
{
	w->stage = "GET";
	return (place_manifest_get(w->vm, w->j->rec.place.manifest, w->pins,
	    name, into, cap, m, runs, chunks, sha));
}

/*
 * The place's copies: each name LIST gives whose manifest opens, by its
 * manifest's hour and sequence.  The newest's hour into o->last.
 */
static int
list_copies(struct work *w)
{
	struct keys_manifest	 m;
	const uint8_t		*runs, *chunks;
	char			*names;
	size_t			 len, i, n;
	uint64_t		 best = 0;
	int			 rc;

	w->stage = "LIST";
	if ((rc = backup_vm_list(w->vm, &len)) != BACKUP_OK)
		return (end(w, code_of(rc), NULL));
	if ((names = malloc(len + 1)) == NULL)
		return (end(w, PLACE_FAILED, "no memory"));
	memcpy(names, w->vm->buf, len);
	names[len] = '\0';
	w->nc = 0;
	for (i = 0; i < len; i += n + 1) {
		n = strnlen(names + i, len - i);
		if (!backup_copy_name_ok(names + i) ||
		    w->nc == PLACE_COPIES_MAX)
			continue;
		/* No answer, or one not "no such file": no list at all. */
		if ((rc = manifest_get(w, names + i, w->man,
		    BACKUP_PAYLOAD_MAX, &m, &runs, &chunks, NULL)) == -2) {
			free(names);
			return (end(w, PLACE_UNREACHABLE, "a copy's manifest "
			    "not read"));
		}
		if (rc != 0 || points_hour_parse(m.hour, &w->c[w->nc].t) !=
		    0 || m.seq == 0)
			continue;	/* not a copy: never a base, never kept */
		memcpy(w->c[w->nc].name, names + i, KEYS_COPY_NAME_LEN + 1);
		memcpy(w->c[w->nc].hour, m.hour, sizeof(m.hour));
		w->c[w->nc].seq = m.seq;
		if (m.seq > best) {
			best = m.seq;
			memcpy(w->o->last, m.hour, sizeof(w->o->last));
		}
		w->nc++;
	}
	free(names);
	return (PLACE_COPIED);
}

/* The highest sequence of the place's copies, 0 for none. */
static uint64_t
seq_max(const struct work *w)
{
	uint64_t	s = 0;
	size_t		i;

	for (i = 0; i < w->nc; i++)
		if (w->c[i].seq > s)
			s = w->c[i].seq;
	return (s);
}

/*
 * Read every chunk of copy name that m's runs touch back off the place,
 * nothing cached, each against its hash in the manifest's table (with
 * only, the chunks it marks alone): 0, or the first bad chunk's index
 * plus one: its hash not the manifest's, its file ended short of it, or
 * gone.  No verdict: CHUNKS_NONE, the VM did not answer; CHUNKS_ERROR,
 * the place answered an error (an NFS timeout, a USB disk's I/O error),
 * which says nothing of the bytes.
 */
#define CHUNKS_NONE	(-1)
#define CHUNKS_ERROR	(-2)
#define CHUNKS_ERROR_WHY "the place failed a READ: no verdict, tried again"
static long long
check_chunks(struct work *w, const char *name, const struct keys_manifest *m,
    const uint8_t *runs, const uint8_t *hashes, const uint8_t *only)
{
	struct keys_chunk_walk	cw;
	uint8_t			h[KEYS_CHUNK_HASH_LEN];
	uint64_t		c, k, cs, ce, ch = 1ULL << m->shift;
	uint32_t		got;
	int			rc;

	keys_chunk_walk_init(&cw, runs, m->nruns, m->shift);
	while (keys_chunk_walk_next(&cw, &c, &k)) {
		if (only != NULL && !only[c])
			continue;
		w->stage = "READ";
		cs = c * ch;
		ce = cs + ch < m->size ? cs + ch : m->size;
		rc = backup_vm_read(w->vm, name, cs, (uint32_t)(ce - cs),
		    w->buf, &got);
		if (rc == -1)
			return (CHUNKS_NONE);
		if (rc != BACKUP_OK && rc != BACKUP_ENOENT)
			return (CHUNKS_ERROR);
		if (rc != BACKUP_OK || got != ce - cs)
			return ((long long)c + 1);
		keys_chunk_hash(w->buf, (size_t)(ce - cs), h);
		if (memcmp(h, hashes + k * KEYS_CHUNK_HASH_LEN, sizeof(h)) != 0)
			return ((long long)c + 1);
	}
	return (0);
}

/*
 * The record's copy, the anchor's, as the copy's base and the scrub hold
 * it: listed; its sealed manifest the record's by hash, sequence and
 * hour; its hashes laid out one a chunk (w->bm, bruns, bdense, and
 * bchunks on bdense); with read, every chunk read back off the place
 * against them (*bad the first bad chunk's index plus one).
 */
#define BASE_OK		0
#define BASE_GONE	1
#define BASE_DIFFERS	2
#define BASE_LAYOUT	3
#define BASE_BAD	4
#define BASE_NONE	CHUNKS_NONE	/* no verdict */
#define BASE_ERROR	CHUNKS_ERROR
static int
base_check(struct work *w, int read, long long *bad)
{
	const struct keys_place_anchor	*a = &w->j->rec.anchor;
	uint8_t				 sha[KEYS_PLACE_MAN_HASH_LEN];
	const uint8_t			*packed;
	size_t				 i;
	int				 rc;

	*bad = 0;
	for (i = 0; i < w->nc; i++)
		if (strcmp(w->c[i].name, a->copy) == 0)
			break;
	if (i == w->nc)
		return (BASE_GONE);
	if ((rc = manifest_get(w, a->copy, w->base_buf, BACKUP_PAYLOAD_MAX,
	    &w->bm, &w->bruns, &packed, sha)) == -2)
		return (BASE_NONE);
	if (rc != 0 || memcmp(sha, a->man, sizeof(sha)) != 0 ||
	    w->bm.seq != a->seq || strcmp(w->bm.hour, a->hour) != 0)
		return (BASE_DIFFERS);
	free(w->bdense);
	if ((w->bdense = calloc((size_t)keys_manifest_nchunks(w->bm.size,
	    w->bm.shift), KEYS_CHUNK_HASH_LEN)) == NULL ||
	    keys_manifest_expand(&w->bm, w->bruns, packed, w->bdense) != 0)
		return (BASE_LAYOUT);
	w->bchunks = w->bdense;
	if (read && (*bad = check_chunks(w, a->copy, &w->bm, w->bruns, packed,
	    NULL)) != 0)
		return (*bad < 0 ? (int)*bad : BASE_BAD);
	return (BASE_OK);
}

/*
 * The base: the copy the record's anchor names, there, its sealed
 * manifest the record's.  0 with w's base set; 1, none (a whole copy,
 * said in o->why); BASE_NONE or BASE_ERROR, no verdict.
 */
static int
find_base(struct work *w, const char **whole)
{
	static const char *const	 why[] = {
		[BASE_GONE] = "the last copy is gone",
		[BASE_DIFFERS] = "the last copy differs",
		[BASE_LAYOUT] = "the last copy's hashes do not lay out",
		[BASE_BAD] = "the last copy is damaged",
	};
	const struct keys_place_anchor	*a = &w->j->rec.anchor;
	struct statx			 sx;
	long long			 bad;
	int				 unclean, rc;

	*whole = NULL;
	if (a->copy[0] == '\0') {
		*whole = "the first copy";
		return (1);
	}
	if (w->j->anchor_fd < 0 || fd_statx(w->j->anchor_fd, &sx) != 0 ||
	    sx.stx_ino != a->ino ||
	    sx.stx_size != a->size || sx.stx_btime.tv_sec != a->btime ||
	    sx.stx_btime.tv_nsec != a->btime_ns) {
		*whole = "the anchor is not the record's";
		return (1);
	}
	/* Cut short last time: the base read back whole before it is used. */
	unclean = (w->j->rec.flags & KEYS_PLACE_UNCLEAN) != 0;
	if ((rc = base_check(w, unclean, &bad)) < 0)
		return (rc);
	if (rc == BASE_BAD)
		memcpy(w->o->bad, a->hour, sizeof(w->o->bad));
	if (rc != BASE_OK) {
		*whole = why[rc];
		return (1);
	}
	/* Its chunk the new copy's (the image's size the same). */
	if (w->bm.shift != w->shift) {
		*whole = "the last copy's chunk is not this one's";
		return (1);
	}
	w->o->checked = unclean;
	w->have_base = 1;
	return (0);
}

/*
 * What one COPY holds (its payload, BACKUP_PAYLOAD_MAX): the record,
 * the ranges, and the sealed manifest (its header, 16 bytes a run, 32 a
 * touched chunk).  A whole copy's ranges are its runs, so runs at most
 * runs_cap, every chunk counted touched, always fit; the test's
 * runs_max lowers both.
 */
#define COPY_FIXED	(sizeof(struct backup_copy) + 64 + KEYS_BLOB_OVERHEAD)
static size_t
runs_cap(const struct work *w)
{
	uint64_t	n = (BACKUP_PAYLOAD_MAX - COPY_FIXED -
			    w->nchunks * KEYS_CHUNK_HASH_LEN) /
			    (sizeof(struct backup_range) + 16);

	if (n > KEYS_MANIFEST_RUNS_MAX)
		n = KEYS_MANIFEST_RUNS_MAX;
	if (w->j->runs_max != 0 && n > w->j->runs_max)
		n = w->j->runs_max;
	return ((size_t)n);
}

_Static_assert((BACKUP_PAYLOAD_MAX - COPY_FIXED - (uint64_t)
    KEYS_MANIFEST_CHUNKS_MAX * KEYS_CHUNK_HASH_LEN) /
    (sizeof(struct backup_range) + 16) > KEYS_MANIFEST_CHUNKS_MAX / 2,
    "a whole copy's runs at chunk grain fit one COPY");

/* points_ranges' callback: a run a delta writes, up to w->rmax. */
static int
range_add(void *arg, uint64_t off, uint64_t len, int data)
{
	struct work		*w = arg;
	struct backup_range	*n;

	if (w->nr >= w->rmax)
		return (-1);
	if (w->nr == w->rcap) {
		if ((n = reallocarray(w->r, w->rcap ? w->rcap * 2 : 1024,
		    sizeof(*n))) == NULL)
			return (-1);
		w->r = n;
		w->rcap = w->rcap ? w->rcap * 2 : 1024;
	}
	memset(&w->r[w->nr], 0, sizeof(w->r[w->nr]));
	w->r[w->nr].off = off;
	w->r[w->nr].len = len;
	w->r[w->nr].data = data ? 1 : 0;
	w->nr++;
	return (0);
}

/*
 * A data run, d to e, kept; once coarse, widened to whole chunks and
 * merged into the run before when they meet.  0, or -1.
 */
static int
run_push(struct work *w, uint64_t d, uint64_t e)
{
	uint64_t	*n, *last;

	if (w->coarse) {
		d &= ~(w->chunk - 1);
		e = (e + w->chunk - 1) & ~(w->chunk - 1);
		if (e > w->size)
			e = w->size;
	}
	if (w->coarse && w->nruns > 0) {
		last = w->runs + 2 * (w->nruns - 1);
		if (d <= last[0] + last[1]) {
			if (e > last[0] + last[1])
				last[1] = e - last[0];
			return (0);
		}
	}
	if (w->nruns == w->runcap) {
		if ((n = reallocarray(w->runs, w->runcap ? w->runcap * 2 :
		    1024, 2 * sizeof(*n))) == NULL)
			return (-1);
		w->runs = n;
		w->runcap = w->runcap ? w->runcap * 2 : 1024;
	}
	w->runs[2 * w->nruns] = d;
	w->runs[2 * w->nruns + 1] = e - d;
	w->nruns++;
	return (0);
}

/*
 * The runs at chunk grain from here on, those kept so far too (in place:
 * a run never moves past where it was): the same chunks touched, a hole
 * inside a chunk read as the zeros it is.  Runs a chunk's hole apart
 * number half the chunks at most.
 */
static void
runs_coarsen(struct work *w)
{
	size_t	i, n = w->nruns;

	w->coarse = 1;
	w->nruns = 0;
	for (i = 0; i < n; i++)
		(void)run_push(w, w->runs[2 * i], w->runs[2 * i] +
		    w->runs[2 * i + 1]);
}

/*
 * The point's data runs (where it is not a hole), the manifest's; past
 * runs_cap, at chunk grain (runs_coarsen), so a whole copy of any home
 * fits one COPY.
 */
static int
data_runs(struct work *w)
{
	off_t		d, h = 0;
	size_t		cap = runs_cap(w);
	int		fd = w->j->point_fd;

	w->nruns = 0;
	w->coarse = 0;
	while ((uint64_t)h < w->size) {
		if ((d = lseek(fd, h, SEEK_DATA)) < 0) {
			if (errno == ENXIO)
				break;
			return (-1);
		}
		if ((h = lseek(fd, d, SEEK_HOLE)) < 0)
			return (-1);
		if (!w->coarse && w->nruns == cap)
			runs_coarsen(w);
		if (run_push(w, (uint64_t)d, (uint64_t)h) != 0 ||
		    w->nruns > cap)
			return (-1);
	}
	return (0);
}

/* A whole copy's ranges: its runs, each written. */
static int
ranges_whole(struct work *w)
{
	size_t	i;

	w->nr = 0;
	w->rmax = w->nruns;
	for (i = 0; i < w->nruns; i++)
		if (range_add(w, w->runs[2 * i], w->runs[2 * i + 1], 1) != 0)
			return (-1);
	return (0);
}

/*
 * A delta's carried chunks drawn at random into w->touched, so the read
 * back before publish holds some to the manifest too: the rest of the
 * file is what the agent reflinked as the base, and a VM that reflinked
 * something else would otherwise publish a copy the manifest does not
 * describe.  It cannot tell which it will be asked for.  All of them when
 * there are PLACE_CARRIED_READ or fewer.  0, or -1: no randomness.
 */
#define PLACE_CARRIED_READ	16
static int
carried_draw(struct work *w)
{
	uint64_t	c, n = 0, left, r;
	int		i;

	if (!w->have_base)
		return (0);
	for (c = 0; c < w->nchunks; c++)
		if (w->carried[c])
			n++;
	for (i = 0; i < PLACE_CARRIED_READ && n > 0; i++, n--) {
		if (getentropy(&r, sizeof(r)) != 0)
			return (-1);
		left = r % n;
		for (c = 0; c < w->nchunks; c++)
			if (w->carried[c] && left-- == 0)
				break;
		w->touched[c] = 1;
		w->carried[c] = 0;
	}
	return (0);
}

/*
 * The new manifest's hashes: a chunk the point's data does not touch is
 * a hole, all zeros; one the copy rewrote (any run, or the size moved
 * under it), or with no base, hashed off the point; any other carried
 * from the base's manifest, which the record's hash held.
 */
static int
hash_chunks(struct work *w)
{
	static const uint8_t	 hole[KEYS_CHUNK_HASH_LEN];
	uint8_t		*data;
	uint64_t	 c, off, end_, bsize = w->have_base ? w->bm.size : 0;
	size_t		 i;
	ssize_t		 n;

	if ((data = calloc((size_t)w->nchunks + 1, 1)) == NULL)
		return (-1);
	for (i = 0; i < w->nruns; i++) {
		off = w->runs[2 * i];
		end_ = off + w->runs[2 * i + 1];
		for (c = off / w->chunk; c * w->chunk < end_; c++)
			data[c] = 1;
	}
	for (i = 0; i < w->nr; i++) {
		off = w->r[i].off;
		end_ = off + w->r[i].len;
		for (c = off / w->chunk; c * w->chunk < end_; c++)
			w->touched[c] = 1;
	}
	if (bsize != w->size) {		/* the chunks at either end moved */
		for (c = (bsize < w->size ? bsize : w->size) / w->chunk;
		    c < w->nchunks; c++)
			w->touched[c] = 1;
	}
	for (c = 0; c < w->nchunks; c++) {
		uint8_t	*h = w->chunks + c * KEYS_CHUNK_HASH_LEN;
		size_t	 len = (size_t)((c + 1) * w->chunk < w->size ?
			    w->chunk : w->size - c * w->chunk);

		if (!data[c]) {
			memset(h, 0, KEYS_CHUNK_HASH_LEN);
			w->touched[c] = 0;	/* nothing on the place to read */
			continue;
		}
		if (w->have_base && !w->touched[c] &&
		    c * w->chunk < bsize) {
			memcpy(h, w->bchunks + c * KEYS_CHUNK_HASH_LEN,
			    KEYS_CHUNK_HASH_LEN);
			/* The base's, unless the base's is a hole too. */
			w->carried[c] = memcmp(h, hole, sizeof(hole)) != 0;
			continue;
		}
		w->touched[c] = 1;
		n = pread(w->j->point_fd, w->buf, len,
		    (off_t)(c * w->chunk));
		if (n != (ssize_t)len) {
			free(data);
			return (-1);
		}
		keys_chunk_hash(w->buf, len, h);
	}
	free(data);
	return (0);
}

int
place_anchor_move(int store_fd, const char *anchor, int point_fd,
    struct keys_place_anchor *a)
{
	char		tmp[KEYS_POINT_NAME_LEN + sizeof(".new")];
	struct statx	sx;
	int		fd, rv = -1;

	if (snprintf(tmp, sizeof(tmp), "%s.new", anchor) >= (int)sizeof(tmp))
		return (-1);
	(void)unlinkat(store_fd, tmp, 0);
	if ((fd = openat(store_fd, tmp, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		return (-1);
	if (ioctl(fd, FICLONE, point_fd) == 0 && fsync(fd) == 0 &&
	    fd_statx(fd, &sx) == 0)
		rv = 0;
	if (close(fd) != 0)
		rv = -1;
	if (rv == 0 && (renameat(store_fd, tmp, store_fd, anchor) != 0 ||
	    fsync(store_fd) != 0))
		rv = -1;
	if (rv != 0) {
		(void)unlinkat(store_fd, tmp, 0);
		return (-1);
	}
	a->ino = sx.stx_ino;
	a->size = sx.stx_size;
	a->btime = sx.stx_btime.tv_sec;
	a->btime_ns = sx.stx_btime.tv_nsec;
	return (0);
}

int
place_cage(void)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_read),
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_readv),
		SECCOMP_ALLOW(SYS_writev),
		SECCOMP_ALLOW(SYS_pread64),
		SECCOMP_ALLOW(SYS_preadv),
		SECCOMP_ALLOW(SYS_lseek),
		SECCOMP_ALLOW(SYS_close),
		SECCOMP_ALLOW(SYS_sendto),	/* send(2) on the bus */
#ifdef SYS_poll
		SECCOMP_ALLOW(SYS_poll),
#endif
		SECCOMP_ALLOW(SYS_ppoll),
		/*
		 * A stat of an fd alone: AT_EMPTY_PATH with a path still
		 * resolves the path, so statx's must be NULL (fd_statx).
		 */
#ifdef SYS_fstat
		SECCOMP_ALLOW(SYS_fstat),
#endif
		SECCOMP_ALLOW_ARG2(SYS_statx, 1, 0, 2, AT_EMPTY_PATH),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, FS_IOC_FIEMAP),
		SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_NONE),
		SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ),
		SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ | PROT_WRITE),
		SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_NONE),
		SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ),
		SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ | PROT_WRITE),
		SECCOMP_ALLOW(SYS_munmap),
		SECCOMP_ALLOW(SYS_mremap),
		SECCOMP_ALLOW(SYS_brk),
		SECCOMP_ALLOW(SYS_madvise),
		SECCOMP_ALLOW(SYS_clock_gettime),
		SECCOMP_ALLOW(SYS_getrandom),
		SECCOMP_ALLOW(SYS_getpid),
		SECCOMP_ALLOW(SYS_rt_sigprocmask),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW(SYS_restart_syscall),
		SECCOMP_ALLOW(SYS_exit),
		SECCOMP_ALLOW(SYS_exit_group),
	};

	/* The zone read now: glibc's first gmtime_r opens /etc/localtime. */
	tzset();
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return (-1);
	return (seccomp_install_rules(rules, (int)(sizeof(rules) /
	    sizeof(rules[0])), SECCOMP_RET_KILL_PROCESS));
}

void
place_anchor_end(struct place_out *o, int moved)
{
	if (o->code != PLACE_COPIED || moved)
		return;
	o->code = PLACE_FAILED;
	o->clean = 0;
	memset(&o->anchor, 0, sizeof(o->anchor));
	(void)snprintf(o->why, sizeof(o->why), "copied; the anchor did not "
	    "move: the next copy whole");
}

/* The copies the keep set lets go, the new one counted: unlinked. */
static void
thin(struct work *w, const char *keep_name, time_t keep_t)
{
	time_t		t[PLACE_COPIES_MAX + 1];
	int		keep[PLACE_COPIES_MAX + 1];
	char		mn[BACKUP_NAME_MAX];
	size_t		i;

	uint64_t	top = seq_max(w);

	/* The clock not confirmed: every copy stays. */
	if (w->j->thin_wait)
		return;
	for (i = 0; i < w->nc; i++)
		t[i] = w->c[i].t;
	t[w->nc] = keep_t;
	(void)points_keep(t, w->nc + 1, w->j->now, keep);
	for (i = 0; i < w->nc; i++) {
		/* Never the base, the newest, nor one already gone. */
		if (keep[i] || strcmp(w->c[i].name, keep_name) == 0 ||
		    strcmp(w->c[i].name, w->j->rec.anchor.copy) == 0 ||
		    w->c[i].seq == top || w->c[i].name[0] == '\0')
			continue;
		/* The manifest first: the data alone is an orphan, swept. */
		(void)snprintf(mn, sizeof(mn), "%s.m", w->c[i].name);
		if (backup_vm_unlink(w->vm, mn) == BACKUP_OK &&
		    backup_vm_unlink(w->vm, w->c[i].name) == BACKUP_OK) {
			w->o->thinned++;
			w->c[i].name[0] = '\0';	/* gone: never again */
		}
	}
}

/*
 * name's bytes read back off the place, nothing cached (READ: O_DIRECT,
 * whole 4 KiB blocks, a 4Kn disk's, one past the end so a longer file
 * shows), against want's len bytes: 0 the same; 1 not, or no such file;
 * CHUNKS_NONE or CHUNKS_ERROR, no verdict.  buf holds what one READ
 * asks, BACKUP_READ_MAX at most.
 */
#define READ_BLOCK	4096
#define HDR_READ	((KEYS_PLACE_HDR_LEN / READ_BLOCK + 1) * READ_BLOCK)
static int
read_back(struct backup_vm *vm, const char *name, const uint8_t *want,
    size_t len, uint8_t *buf)
{
	uint64_t	off = 0, left;
	uint32_t	n, got;
	int		rc;

	for (;;) {
		left = len - off;
		n = left >= BACKUP_READ_MAX ? BACKUP_READ_MAX :
		    (uint32_t)((left / READ_BLOCK + 1) * READ_BLOCK);
		if ((rc = backup_vm_read(vm, name, off, n, buf, &got)) == -1)
			return (CHUNKS_NONE);
		if (rc == BACKUP_ENOENT)
			return (1);
		if (rc != BACKUP_OK)
			return (CHUNKS_ERROR);
		if (got > left || memcmp(buf, want + off, got) != 0)
			return (1);
		off += got;
		if (got < n)
			return (off == len ? 0 : 1);
	}
}

/*
 * p's len bytes put as name and read back off the place, buf read_back's:
 * BACKUP_*, -1 no answer, or PUT_LOST (put, but not what reads back).
 */
#define PUT_LOST	(-2)
static int
file_put(struct backup_vm *vm, const char *name, const uint8_t *p,
    size_t len, uint8_t *buf)
{
	int	rc;

	if ((rc = backup_vm_put(vm, name, p, len)) != BACKUP_OK)
		return (rc);
	if ((rc = read_back(vm, name, p, len, buf)) == CHUNKS_NONE)
		return (-1);
	return (rc == 0 ? BACKUP_OK : rc == 1 ? PUT_LOST : BACKUP_IO);
}

/* A header put as name and read back off the place: BACKUP_*, or -1. */
static int
hdr_write(struct backup_vm *vm, const char *name,
    const uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	uint8_t	back[HDR_READ];
	int	rc;

	/* place_hdr_put's word for one not read back: BACKUP_IO. */
	rc = file_put(vm, name, hdr, KEYS_PLACE_HDR_LEN, back);
	return (rc == PUT_LOST ? BACKUP_IO : rc);
}

int
place_hdr_put(struct backup_vm *vm, const uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	int	rc;

	if ((rc = hdr_write(vm, "h1", hdr)) != BACKUP_OK)
		return (rc);
	return (hdr_write(vm, "h0", hdr));
}

/*
 * The place's headers, read back off the place at each job (the VM's
 * READ, O_DIRECT: the medium, not a cache), each held to the record's,
 * the place's current header (keys.h): the copies on the place restore
 * only through one.  Each not the record's (gone, rotted, another's) is
 * written again from it, h1 before h0 (D19), and read back, both too; a
 * password change pending puts its new header so, and is done.  A record
 * made before it kept the header holds them to nothing: the next
 * unlock's re-wrap gives it one.
 */
/*
 * The place's pins under key into p: 0; 1 none there; -1 they do not
 * open (another key's, or rotted); -2 no answer.
 */
static int
pins_get(struct work *w, const uint8_t key[KEYS_PLACE_KEY_LEN],
    struct keys_pins *p)
{
	size_t	len;
	int	rc;

	w->stage = "GET";
	if ((rc = backup_vm_get(w->vm, KEYS_PINS_NAME, w->man,
	    BACKUP_PAYLOAD_MAX, &len)) == BACKUP_ENOENT)
		return (1);
	if (rc != BACKUP_OK)
		return (-2);
	return (keys_pins_open(key, w->man, len, p) == 0 ? 0 : -1);
}

/*
 * A password change that rotated the manifest and names keys (D19
 * overturned), pending: old the era before it, the record's (the job has
 * no master: it opens no header).  Every copy there pinned under the new
 * key: its name and its sealed manifest's hash, to the era of the key
 * that opens it (old, or one the old pins held), into "pins", put and
 * read back, before the new headers.  A crash at any step is redone
 * whole until the record says the change is done: the pins made again
 * are the same copies' (a copy of the new era is not the old key's).
 */
static int
pins_make(struct work *w, const struct keys_pins_era *old)
{
	static struct keys_pins	 prev, np;
	static uint8_t		 sealed[KEYS_PINS_PT_MAX + KEYS_BLOB_OVERHEAD];
	uint8_t			 h[KEYS_PLACE_MAN_HASH_LEN], *pt;
	const struct keys_pins_era *k;
	char			*names, mn[BACKUP_NAME_MAX];
	size_t			 len, i, n, ptlen, slen;
	int			 rc, e;

	memset(&np, 0, sizeof(np));
	if ((rc = pins_get(w, old->manifest, &prev)) == -2)
		return (end(w, PLACE_UNREACHABLE, NULL));
	if (rc != 0)
		memset(&prev, 0, sizeof(prev));
	w->stage = "LIST";
	if ((rc = backup_vm_list(w->vm, &len)) != BACKUP_OK)
		return (end(w, code_of(rc), NULL));
	if ((names = malloc(len + 1)) == NULL)
		return (end(w, PLACE_FAILED, "no memory"));
	memcpy(names, w->vm->buf, len);
	names[len] = '\0';
	rc = PLACE_COPIED;
	for (i = 0; i < len && rc == PLACE_COPIED; i += n + 1) {
		n = strnlen(names + i, len - i);
		if (!backup_copy_name_ok(names + i))
			continue;
		(void)snprintf(mn, sizeof(mn), "%s.m", names + i);
		w->stage = "GET";
		if ((e = backup_vm_get(w->vm, mn, w->man, BACKUP_PAYLOAD_MAX,
		    &slen)) == BACKUP_ENOENT)
			continue;
		if (e != BACKUP_OK) {
			rc = end(w, PLACE_UNREACHABLE, NULL);
			break;
		}
		keys_place_man_hash(w->man, slen, h);
		if ((k = keys_pins_key(&prev, names + i, h)) == NULL)
			k = old;
		/* Opened under the key it is pinned to: a copy, pinned. */
		if (keys_blob_open(k->manifest, names + i, w->man, slen, &pt,
		    &ptlen) != 0)
			continue;
		if ((e = keys_pins_era(&np, k->manifest, k->names)) < 0 ||
		    keys_pins_add(&np, names + i, h, (uint32_t)e) != 0)
			rc = end(w, PLACE_FAILED, "too many copies to pin");
	}
	free(names);
	if (rc != PLACE_COPIED)
		goto out;
	w->stage = "PUT";
	if ((slen = keys_pins_seal(w->j->rec.place.manifest, &np, sealed,
	    sizeof(sealed))) == 0)
		rc = end(w, PLACE_FAILED, "the pins do not seal");
	else if ((e = file_put(w->vm, KEYS_PINS_NAME, sealed, slen,
	    w->buf)) != BACKUP_OK)
		rc = end(w, e == PUT_LOST ? PLACE_FAILED : code_of(e),
		    e == PUT_LOST ? "the pins did not read back" : NULL);
out:
	explicit_bzero(&prev, sizeof(prev));
	explicit_bzero(&np, sizeof(np));
	return (rc);
}

/*
 * The place's pins under the record's manifest key, for the job's every
 * manifest: none there, or none that open (a copy of an era before then
 * is no copy to this job, never thinned, never a base: its halves stay),
 * the job goes on without.
 */
static int
pins_load(struct work *w)
{
	static struct keys_pins	jp;
	int			rc;

	w->pins = NULL;
	if ((rc = pins_get(w, w->j->rec.place.manifest, &jp)) == -2)
		return (end(w, PLACE_UNREACHABLE, NULL));
	if (rc == 0)
		w->pins = &jp;
	return (PLACE_COPIED);
}

/*
 * A pair of files, name[1] then name[0], each its bad[] one alone, put
 * and read back: so one of the two is whole whatever stops the job.
 */
static int
pair_put(struct work *w, const char *const name[2], const uint8_t *p,
    size_t len, const int bad[2], const char *why)
{
	int	k, rc;

	w->stage = "PUT";
	for (k = 1; k >= 0; k--)
		if (bad[k] && (rc = file_put(w->vm, name[k], p, len,
		    w->buf)) != BACKUP_OK)
			return (end(w, rc == PUT_LOST ? PLACE_FAILED :
			    code_of(rc), rc == PUT_LOST ? why : NULL));
	return (PLACE_COPIED);
}

static int
hdr_check(struct work *w)
{
	static const char *const	 hn[2] = { "h0", "h1" };
	const uint8_t			*want = w->j->rec.hdr;
	static const uint8_t		 zero[KEYS_PLACE_KEY_LEN];
	struct keys_pins_era		 old;
	uint32_t			 got;
	int				 bad[2], other[2], k, rc, rotated = 0;

	if (keys_place_hdr_none(want))
		return (PLACE_COPIED);
	for (k = 0; k < 2; k++) {
		w->stage = "READ";
		if ((rc = backup_vm_read(w->vm, hn[k], 0, HDR_READ, w->buf,
		    &got)) == -1)
			return (end(w, PLACE_UNREACHABLE, NULL));
		if (rc != BACKUP_OK && rc != BACKUP_ENOENT)
			return (end(w, PLACE_UNREACHABLE, CHUNKS_ERROR_WHY));
		bad[k] = rc != BACKUP_OK || got != KEYS_PLACE_HDR_LEN ||
		    memcmp(w->buf, want, KEYS_PLACE_HDR_LEN) != 0;
		/* A whole header, a place's, not the record's. */
		other[k] = bad[k] && rc == BACKUP_OK &&
		    got == KEYS_PLACE_HDR_LEN &&
		    memcmp(w->buf, KEYS_PLACE_MAGIC, 8) == 0;
	}
	/* A rotation pending: the era before it, the record's (no master). */
	if ((w->j->rec.flags & KEYS_PLACE_PENDING) &&
	    memcmp(w->j->rec.old_manifest, zero, sizeof(zero)) != 0 &&
	    memcmp(w->j->rec.old_manifest, w->j->rec.place.manifest,
	    sizeof(zero)) != 0) {
		memcpy(old.manifest, w->j->rec.old_manifest,
		    sizeof(old.manifest));
		memcpy(old.names, w->j->rec.old_names, sizeof(old.names));
		rotated = 1;
	}
	/* The keys rotated: every copy pinned first (pins_make). */
	if (rotated && (rc = pins_make(w, &old)) != PLACE_COPIED) {
		explicit_bzero(&old, sizeof(old));
		return (rc);
	}
	explicit_bzero(&old, sizeof(old));
	/*
	 * The world's share's directory holding another share's copies (a
	 * box before this one, its share's record made anew here): both
	 * headers whole and another's.  Written over, those copies would
	 * open for no one: refused, until place restore --share takes them
	 * or a person moves them.  A home's record is the place's own and
	 * writes them again (decision 33).
	 */
	if (w->j->share && other[0] && other[1] &&
	    (w->j->rec.flags & KEYS_PLACE_PENDING) == 0)
		return (end(w, PLACE_REFUSED, "its directory share/ holds "
		    "another share's copies: swmtool place restore --share "
		    "takes them, or move them away"));
	if ((rc = pair_put(w, hn, want, KEYS_PLACE_HDR_LEN, bad,
	    "a header written did not read back")) != PLACE_COPIED)
		return (rc);
	if (w->j->rec.flags & KEYS_PLACE_PENDING)
		w->o->rewrapped = w->j->rec.place.gen;
	else if (bad[0] || bad[1])
		w->hdr_fixed = bad[0] && bad[1] ? "headers h1 and h0" :
		    bad[0] ? "header h0" : "header h1";
	return (PLACE_COPIED);
}

/*
 * The world's file (doc/design-points-later.md, F), sealed in the
 * monitor, beside the headers: a new one each copy, w1 then w0, once the
 * copy is said to be written (a pull before that finds the place as it
 * was), and each scrub.  None given (no magic), none put.
 */
static int
world_put(struct work *w)
{
	static const char *const	name[2] = { "w0", "w1" };
	static const int		both[2] = { 1, 1 };

	if (memcmp(w->j->world, KEYS_WORLD_MAGIC, KEYS_WORLD_MAGIC_LEN) != 0)
		return (PLACE_COPIED);
	return (pair_put(w, name, w->j->world, KEYS_WORLD_LEN, both,
	    "the world's file written did not read back"));
}

/*
 * A pair of files, name[0] and name[1], as GET gives them into buf[k]
 * (len bytes each), untrusted: there[k] the file there, got[k] len when
 * it came whole, else 0.  0, or -1 no answer.
 */
static int
pair_get(struct backup_vm *vm, const char *const name[2], uint8_t *buf[2],
    size_t len, uint32_t there[2], uint32_t got[2])
{
	size_t	n;
	int	k, rc;

	for (k = 0; k < 2; k++) {
		there[k] = got[k] = 0;
		if ((rc = backup_vm_get(vm, name[k], buf[k], len, &n)) ==
		    BACKUP_ENOENT)
			continue;
		if (rc < 0)
			return (-1);
		there[k] = 1;
		if (rc == BACKUP_OK && n == len)
			got[k] = (uint32_t)len;
	}
	return (0);
}

int
place_hdr_fetch(struct backup_vm *vm, struct place_seen *s)
{
	static const char *const	hn[2] = { "h0", "h1" };
	uint8_t				*b[2];

	memset(s, 0, sizeof(*s));
	b[0] = s->h[0];
	b[1] = s->h[1];
	return (pair_get(vm, hn, b, KEYS_PLACE_HDR_LEN, s->there, s->len));
}

int
place_hdr_pick(const struct place_seen *s, const char *pass,
    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	struct keys_place	q;
	int			k, there = 0, got = 0;

	memset(p, 0, sizeof(*p));
	for (k = 0; k < 2; k++) {
		there |= s->there[k] != 0;
		if (s->len[k] == KEYS_PLACE_HDR_LEN && keys_place_open(s->h[k],
		    KEYS_PLACE_HDR_LEN, pass, NULL, &q) == 0 &&
		    (!got || q.gen > p->gen)) {
			*p = q;
			if (hdr != NULL)
				memcpy(hdr, s->h[k], KEYS_PLACE_HDR_LEN);
			got = 1;
		}
		explicit_bzero(&q, sizeof(q));
	}
	return (got ? 1 : there ? -1 : 0);
}

int
place_hdr_open(struct backup_vm *vm, const char *pass, struct keys_place *p,
    uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	static struct place_seen	s;
	int				h;

	memset(p, 0, sizeof(*p));
	h = place_hdr_fetch(vm, &s) != 0 ? -2 : place_hdr_pick(&s, pass, p,
	    hdr);
	explicit_bzero(&s, sizeof(s));
	return (h);
}

int
place_world_fetch(struct backup_vm *vm, struct place_world_seen *s)
{
	static const char *const	wn[2] = { "w0", "w1" };
	uint8_t				*b[2];

	memset(s, 0, sizeof(*s));
	b[0] = s->w[0];
	b[1] = s->w[1];
	return (pair_get(vm, wn, b, KEYS_WORLD_LEN, s->there, s->len));
}

int
place_world_pick(const struct place_world_seen *s,
    const uint8_t home[KEYS_HOME_KEY_LEN],
    const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
    uint8_t master[KEYS_MASTER_LEN], struct keys_world_state *st,
    uint8_t body[KEYS_WORLD_BODY_LEN])
{
	uint64_t	gen[2];
	size_t		n;
	int		ok[2], k, i, there = 0, got = 0, other = 0;

	/* Which open, and the newer first; then the first whose body parses. */
	for (k = 0; k < 2; k++) {
		there |= s->there[k] != 0;
		ok[k] = s->len[k] == KEYS_WORLD_LEN ? keys_world_open(s->w[k],
		    KEYS_WORLD_LEN, home, phrase, master, &gen[k], body,
		    KEYS_WORLD_BODY_LEN, &n) : -1;
		other |= ok[k] == -2;
		ok[k] = ok[k] == 0;
	}
	k = ok[1] && (!ok[0] || gen[1] > gen[0]) ? 1 : 0;
	for (i = 0; i < 2 && !got; i++, k = 1 - k)
		got = ok[k] && keys_world_open(s->w[k], KEYS_WORLD_LEN, home,
		    phrase, master, &gen[k], body, KEYS_WORLD_BODY_LEN,
		    &n) == 0 && keys_world_state_parse(body, n, st) == 0;
	explicit_bzero(body, KEYS_WORLD_BODY_LEN);
	if (!got) {
		explicit_bzero(master, KEYS_MASTER_LEN);
		explicit_bzero(st, sizeof(*st));
	}
	return (got ? 1 : other ? -2 : there ? -1 : 0);
}

int
place_make_keys(const struct place_seen *s, const char *pass,
    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
    struct place_made *m)
{
	struct keys_place	*p = &m->place;
	int			 h;

	memset(m, 0, sizeof(*m));
	m->verdict = -1;
	if ((h = place_hdr_pick(s, pass, p, m->hdr)) < 0)
		(void)snprintf(m->why, sizeof(m->why), "its header does not "
		    "open with this password: another world's place, or this "
		    "world's under an older password");
	else if (h > 0 && strcmp(p->label, label) != 0)
		(void)snprintf(m->why, sizeof(m->why), "the place is another "
		    "home's");
	else if (h > 0 && timingsafe_bcmp(p->home, home, KEYS_HOME_KEY_LEN) !=
	    0)
		(void)snprintf(m->why, sizeof(m->why), "the place is of a home "
		    "of this name under another home key (this home made "
		    "again): use another disk");
	else if (h > 0)
		m->verdict = 1;		/* adopted: its copies kept */
	else if (keys_place_new(p, home, label) != 0 ||
	    keys_place_header(p, pass, m->hdr, sizeof(m->hdr)) !=
	    sizeof(m->hdr))
		(void)snprintf(m->why, sizeof(m->why), "the place's keys are "
		    "not made");
	else
		m->verdict = 0;
	if (m->verdict < 0) {
		explicit_bzero(p, sizeof(*p));
		explicit_bzero(m->hdr, sizeof(m->hdr));
	}
	return (m->verdict);
}

int
place_make(struct backup_vm *vm, const char *pass,
    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN], char *why,
    size_t whylen)
{
	static struct place_seen	s;
	static struct place_made	m;
	int				rc;

	why[0] = '\0';
	if (place_hdr_fetch(vm, &s) != 0) {
		(void)snprintf(why, whylen, "ttvm did not answer");
		return (-1);
	}
	if ((rc = place_make_keys(&s, pass, home, label, &m)) == 0 &&
	    place_hdr_put(vm, m.hdr) != BACKUP_OK) {
		rc = -1;
		(void)snprintf(m.why, sizeof(m.why), "the place's header is "
		    "not written");
	}
	if (rc >= 0) {
		*p = m.place;
		memcpy(hdr, m.hdr, KEYS_PLACE_HDR_LEN);
	} else
		(void)snprintf(why, whylen, "%s", m.why);
	explicit_bzero(&s, sizeof(s));
	explicit_bzero(&m, sizeof(m));
	return (rc);
}

int
place_make_child(int fd, int out, const char *pass,
    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
    struct place_made *m)
{
	static struct place_seen	s;
	static struct place_made	b;

	memset(m, 0, sizeof(*m));
	m->verdict = -1;
	if (read(fd, &s, sizeof(s)) != (ssize_t)sizeof(s))
		(void)snprintf(m->why, sizeof(m->why), "no headers from the "
		    "ttvm's child");
	else
		(void)place_make_keys(&s, pass, home, label, m);
	explicit_bzero(&s, sizeof(s));
	/* The monitor's first: it reads it once the bus child is done. */
	if (write(out, m, sizeof(*m)) != (ssize_t)sizeof(*m))
		m->verdict = -1;
	b = *m;
	explicit_bzero(&b.place, sizeof(b.place));
	if (b.verdict != 0)		/* the bus child puts a new one only */
		explicit_bzero(b.hdr, sizeof(b.hdr));
	(void)send(fd, &b, sizeof(b), MSG_NOSIGNAL);
	explicit_bzero(&b, sizeof(b));
	return (m->verdict);
}

/*
 * A make (F11): the disk's one file system, or a network place's share;
 * its headers to the key child, and its verdict back: a new header put,
 * an adoption, or a refusal.  This child holds no place password, home
 * key nor place key; an SMB share's account password, which its MOUNT
 * carries, as a copy's child does (mount_place).
 */
static int
make(struct work *w)
{
	static struct place_seen	s;
	static struct place_made	m;
	struct backup_reply		r;
	int				rc, net, dir;

	w->stage = "MOUNT";
	/* A place by address: the session's path made in it. */
	dir = w->j->rec.kind == KEYS_PLACE_DIR;
	net = w->j->rec.kind == KEYS_PLACE_NFS ||
	    w->j->rec.kind == KEYS_PLACE_SMB;
	if (net || dir)
		rc = backup_vm_mount_net_flags(w->vm, BACKUP_MOUNT_MAKE,
		    place_backup_kind(w->j->rec.kind), w->j->rec.addr + 4,
		    w->j->path, w->j->rec.user, w->j->rec.pass, &r);
	else
		rc = backup_vm_mount_usb_flags(w->vm, BACKUP_MOUNT_MAKE, "",
		    w->j->path, &r, w->o->uuid);
	if (rc == BACKUP_UNFIT) {
		(void)snprintf(w->o->why, sizeof(w->o->why), "%s",
		    place_unfit_why(r.flags));
		w->o->code = PLACE_REFUSED;
		return (PLACE_REFUSED);
	}
	if (rc == BACKUP_REFUSED) {
		(void)snprintf(w->o->why, sizeof(w->o->why), "%s keeps no "
		    "%s: %s", net ? "the share" : "its file system",
		    place_probe_lack(r.flags), net ? "use a server whose share "
		    "does" : "use XFS, btrfs or ext4");
		w->o->code = PLACE_REFUSED;
		return (PLACE_REFUSED);
	}
	if (rc != BACKUP_OK)
		return (end(w, code_of(rc), rc != BACKUP_ABSENT ? NULL : dir ?
		    "not mounted: mount it first" : "no one file system on "
		    "this disk: make one in rescue"));
	w->o->noreflink = (r.flags & BACKUP_P_CLONE) == 0;
	w->o->free = r.a;
	w->stage = "GET";
	if (place_hdr_fetch(w->vm, &s) != 0)
		return (end(w, PLACE_UNREACHABLE, NULL));
	w->stage = "the header";
	rc = send(w->j->keys_fd, &s, sizeof(s), MSG_NOSIGNAL) ==
	    (ssize_t)sizeof(s) &&
	    read(w->j->keys_fd, &m, sizeof(m)) == (ssize_t)sizeof(m);
	explicit_bzero(&s, sizeof(s));
	if (!rc)
		return (end(w, PLACE_FAILED, "the key child did not answer"));
	if (m.verdict == 0 && (rc = place_hdr_put(w->vm, m.hdr)) !=
	    BACKUP_OK) {
		explicit_bzero(&m, sizeof(m));
		return (end(w, rc == BACKUP_IO ? PLACE_REFUSED : code_of(rc),
		    "the place's header is not written"));
	}
	rc = m.verdict == 0 ? PLACE_MADE : m.verdict == 1 ? PLACE_ADOPTED :
	    PLACE_REFUSED;
	m.why[sizeof(m.why) - 1] = '\0';
	rc = end(w, rc, rc == PLACE_REFUSED ? m.why : NULL);
	explicit_bzero(&m, sizeof(m));
	return (rc);
}

/*
 * The new manifest of copy name, off w's runs and hashes: built, parsed
 * back (the runs and hashes the read-back checks against are the ones
 * the place gets), and sealed under the manifest key.  0, or -1.
 */
static int
manifest_make(struct work *w, const char *name)
{
	struct keys_manifest	m;

	memset(&m, 0, sizeof(m));
	memcpy(m.hour, w->j->hour, sizeof(m.hour));
	m.seq = seq_max(w) + 1;
	m.size = w->size;
	m.nruns = (uint32_t)w->nruns;
	m.shift = w->shift;
	if ((w->ptlen = keys_manifest_len(m.nruns, m.size, m.shift,
	    keys_manifest_touched(w->runs, m.nruns, m.shift))) == 0 ||
	    (w->pt = malloc(w->ptlen)) == NULL ||
	    (w->sealed = malloc(w->ptlen + KEYS_BLOB_OVERHEAD)) == NULL ||
	    keys_manifest_build(&m, w->runs, w->chunks, w->pt, w->ptlen) !=
	    w->ptlen || keys_manifest_parse(w->pt, w->ptlen, &w->nm,
	    &w->nruns_le, &w->nhashes) != 0 ||
	    (w->slen = keys_blob_seal(w->j->rec.place.manifest, name, w->pt,
	    w->ptlen, w->sealed, w->ptlen + KEYS_BLOB_OVERHEAD)) == 0)
		return (-1);
	return (0);
}

/* One copy (mon_place.h): the steps of "Copying". */
static int
copy(struct work *w)
{
	const struct place_job	*j = w->j;
	struct backup_copy	 bc;
	struct keys_place_anchor na;
	char			 name[KEYS_COPY_NAME_LEN + 1];
	char			 part[BACKUP_PART_LEN], pn[BACKUP_NAME_MAX];
	const char		*why;
	int			 ahead = 0;
	size_t			 i;
	time_t			 pt_t, day;
	long long		 bad;
	off_t			 size;
	int			 rc;

	if (points_hour_parse(j->hour, &pt_t) != 0 ||
	    (size = lseek(j->point_fd, 0, SEEK_END)) <= 0 ||
	    size % 512 != 0)
		return (end(w, PLACE_FAILED, "the point is not one"));
	w->size = (uint64_t)size;
	/* The chunk the image's size gives: 1 MiB to 16 MiB. */
	if ((w->shift = keys_manifest_shift(w->size)) == 0)
		return (end(w, PLACE_FAILED, "the home is past 16 TiB"));
	w->chunk = 1ULL << w->shift;
	w->nchunks = keys_manifest_nchunks(w->size, w->shift);
	if (keys_copy_name(j->rec.place.names, j->hour, name) != 0)
		return (end(w, PLACE_FAILED, "the copy's name"));
	if ((rc = list_copies(w)) != PLACE_COPIED)
		return (rc);
	/*
	 * Behind is the base's alone: another copy at an hour
	 * past this one blocks nothing, and its sequence is passed
	 * (seq_max + 1).  Nor does the base, once the clock is confirmed
	 * (thin_wait 0) and the base more than a day ahead of it: a clock
	 * that ran ahead named it, and real time is now.
	 */
	for (i = 0; i < w->nc; i++) {
		if (strcmp(w->c[i].name, name) == 0)
			return (end(w, PLACE_EXISTS, NULL));
		if (w->c[i].t < pt_t || strcmp(w->c[i].name,
		    j->rec.anchor.copy) != 0)
			continue;
		if (j->thin_wait || w->c[i].t <= j->now + POINTS_HOURLY)
			return (end(w, PLACE_BEHIND, NULL));
		ahead = 1;
	}
	/* No reflink: whole copies, one a day, the first point of it. */
	if (w->o->noreflink) {
		day = pt_t - pt_t % 86400;
		for (i = 0; i < w->nc; i++)
			if (w->c[i].t >= day)
				return (end(w, PLACE_SKIPPED, NULL));
		why = "no reflink: a whole copy a day";
	} else if ((rc = find_base(w, &why)) < 0)
		return (end(w, PLACE_UNREACHABLE, rc == BASE_ERROR ?
		    CHUNKS_ERROR_WHY : NULL));
	if (ahead && why == NULL)
		why = "the last copy is ahead of the clock";
	/*
	 * Room first: what the keep set lets go, the new copy
	 * counted, before COPY's fit, so a place full of copies the keep
	 * set no longer holds is a mode with an exit; never the base nor
	 * the newest.  Then, still not fitting, FULL as ever.
	 */
	thin(w, name, pt_t);
	if (data_runs(w) != 0)
		return (end(w, PLACE_FAILED, "the point's runs"));
	/*
	 * The ranges: a delta's off the anchor, as many as fit beside the
	 * manifest; too many (a week's random writes off the anchor) or an
	 * extent not known, a whole copy, whose ranges are its runs: never
	 * a failure that leaves the anchor where it is.
	 */
	w->nr = 0;
	w->rmax = (BACKUP_PAYLOAD_MAX - COPY_FIXED - 16 * w->nruns -
	    KEYS_CHUNK_HASH_LEN * keys_manifest_touched(w->runs,
	    (uint32_t)w->nruns, w->shift)) / sizeof(*w->r);
	if (j->runs_max != 0 && w->rmax > j->runs_max)
		w->rmax = j->runs_max;
	if (w->have_base &&
	    (rc = points_ranges(j->anchor_fd, j->point_fd, range_add, w)) != 0) {
		w->have_base = 0;
		why = rc < 0 ? "too many changes since the last copy: a whole "
		    "copy" : "an extent not known: a whole copy";
	}
	if (!w->have_base && ranges_whole(w) != 0)
		return (end(w, PLACE_FAILED, "the point's ranges"));
	w->o->whole = !w->have_base;
	if ((w->chunks = calloc((size_t)w->nchunks, KEYS_CHUNK_HASH_LEN)) ==
	    NULL || (w->touched = calloc((size_t)w->nchunks + 1, 1)) == NULL ||
	    (w->carried = calloc((size_t)w->nchunks + 1, 1)) == NULL ||
	    hash_chunks(w) != 0)
		return (end(w, PLACE_FAILED, "the point's chunks"));
	if (carried_draw(w) != 0)
		return (end(w, PLACE_FAILED, "the point's chunks"));
	if (manifest_make(w, name) != 0 || (uint64_t)w->nr * sizeof(*w->r) +
	    w->slen + sizeof(bc) > BACKUP_PAYLOAD_MAX)
		return (end(w, PLACE_FAILED, "the manifest"));
	memset(&bc, 0, sizeof(bc));
	memcpy(bc.name, name, sizeof(name));
	if (w->have_base)
		memcpy(bc.base, j->rec.anchor.copy, KEYS_COPY_NAME_LEN + 1);
	bc.size = w->size;
	bc.nranges = (uint32_t)w->nr;
	bc.manlen = (uint32_t)w->slen;
	/*
	 * Said before the place is first written to: a cut after it leaves
	 * the record unclean, one before it wrote nothing (a pull then is
	 * "absent", the record as it was).  The share's and a root's said
	 * apart, by their directory.
	 */
	warnx("monitor: place%s%s%s: the copy is being written",
	    w->j->leaf[0] != '\0' ? " (" : "", w->j->leaf,
	    w->j->leaf[0] != '\0' ? ")" : "");
	if ((rc = world_put(w)) != PLACE_COPIED)
		return (rc);
	w->stage = "COPY";
	rc = backup_vm_copy(w->vm, &bc, w->r, w->sealed, part,
	    &w->o->written);
	if (rc != BACKUP_OK)
		return (end(w, code_of(rc), NULL));
	/*
	 * What it wrote, off the place, nothing cached: each chunk it
	 * rewrote and the carried ones drawn, against the new manifest;
	 * then the sealed manifest, byte for byte, which every later copy
	 * and restore opens.
	 */
	(void)snprintf(pn, sizeof(pn), "%s.%s.part", name, part);
	if ((bad = check_chunks(w, pn, &w->nm, w->nruns_le, w->nhashes,
	    w->touched)) == 0) {
		(void)snprintf(pn, sizeof(pn), "%s.%s.m.part", name, part);
		bad = read_back(w->vm, pn, w->sealed, w->slen, w->buf);
	}
	if (bad != 0)
		return (end(w, bad < 0 ? PLACE_UNREACHABLE : PLACE_DAMAGED,
		    bad == CHUNKS_ERROR ? CHUNKS_ERROR_WHY : bad < 0 ? NULL :
		    "the copy did not read back as written"));
	w->stage = "PUBLISH";
	if ((rc = backup_vm_publish(w->vm, name, part)) != BACKUP_OK)
		return (end(w, code_of(rc), NULL));
	/* Published: the anchor moves, its fields the record's next. */
	memset(&na, 0, sizeof(na));
	memcpy(na.copy, name, sizeof(name));
	memcpy(na.hour, j->hour, sizeof(na.hour));
	na.seq = w->nm.seq;
	keys_place_man_hash(w->sealed, w->slen, na.man);
	memcpy(w->o->last, j->hour, sizeof(w->o->last));
	w->o->anchor = na;		/* its file's fields: the caller's move */
	w->o->clean = 1;
	thin(w, name, pt_t);
	(void)snprintf(w->o->why, sizeof(w->o->why), "copied%s%s%s",
	    w->o->whole ? ", whole" : "", why != NULL ? ": " : "",
	    why != NULL ? why : "");
	w->o->code = PLACE_COPIED;
	return (PLACE_COPIED);
}

/*
 * The scrub's bad chunk c of the anchor's copy: every other copy whose
 * manifest has the same hash at c, which on a reflink place most likely
 * shares the block that rotted, its hour added to the log line, so the
 * owner knows which copies to check (swmtool place list --check).  Only
 * the manifests are read, never the copies.  A manifest that does not
 * come is passed over.
 */
static void
shared_say(struct work *w, uint64_t c)
{
	struct keys_chunk_walk	 cw;
	struct keys_manifest	 m;
	const uint8_t		*runs, *hashes, *want;
	uint8_t			*buf, sha[KEYS_PLACE_MAN_HASH_LEN];
	uint64_t		 cc, k;
	size_t			 i, len, more = 0;
	char			 hours[96] = "";

	want = w->bdense + c * KEYS_CHUNK_HASH_LEN;
	if ((buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return;
	for (i = 0; i < w->nc; i++) {
		if (strcmp(w->c[i].name, w->j->rec.anchor.copy) == 0 ||
		    manifest_get(w, w->c[i].name, buf, BACKUP_PAYLOAD_MAX, &m,
		    &runs, &hashes, sha) != 0 || m.shift != w->bm.shift)
			continue;
		keys_chunk_walk_init(&cw, runs, m.nruns, m.shift);
		while (keys_chunk_walk_next(&cw, &cc, &k) && cc < c)
			;
		if (cc != c || memcmp(hashes + k * KEYS_CHUNK_HASH_LEN, want,
		    KEYS_CHUNK_HASH_LEN) != 0)
			continue;
		if (more++ < 4 && (len = strlen(hours)) + 18 < sizeof(hours))
			(void)snprintf(hours + len, sizeof(hours) - len, " %s",
			    w->c[i].hour);
	}
	free(buf);
	if (more > 0 && (len = strlen(w->o->why)) < sizeof(w->o->why))
		(void)snprintf(w->o->why + len, sizeof(w->o->why) - len,
		    "; the same chunk in %zu more:%s%s", more, hours,
		    more > 4 ? " ..." : "");
}

/*
 * The record's newest copy, the anchor's, every chunk off the place
 * (D18): the copy a delta builds on next, never one the place picks.
 * Gone, a manifest not the record's, or a chunk not its hash: damaged,
 * so the monitor drops the anchor and the next copy is whole.  No anchor
 * yet: nothing a delta builds on, "no copy to scrub".  The world's file
 * put first, rot in it mended as the headers' are: a scrub's record is
 * unclean from its start.
 */
static int
scrub(struct work *w)
{
	static const char *const	 why[] = {
		[BASE_GONE] = "gone from the place",
		[BASE_DIFFERS] = "its manifest not the record's",
		[BASE_LAYOUT] = "its hashes do not lay out",
	};
	const struct keys_place_anchor	*a = &w->j->rec.anchor;
	long long			 bad;
	int				 rc;

	if ((rc = world_put(w)) != PLACE_COPIED ||
	    (rc = list_copies(w)) != PLACE_COPIED)
		return (rc);
	thin(w, "", w->j->now);		/* as a copy's, first */
	if (a->copy[0] == '\0')
		return (end(w, PLACE_SCRUBBED, "no copy to scrub"));
	if ((rc = base_check(w, 1, &bad)) < 0)
		return (end(w, PLACE_UNREACHABLE, rc == BASE_ERROR ?
		    CHUNKS_ERROR_WHY : NULL));
	if (rc == BASE_OK) {
		w->o->clean = 1;
		return (end(w, PLACE_SCRUBBED, NULL));
	}
	memcpy(w->o->bad, a->hour, sizeof(w->o->bad));
	if (rc != BASE_BAD)
		(void)snprintf(w->o->why, sizeof(w->o->why), "copy %s damaged: "
		    "%s", a->hour, why[rc]);
	else {
		(void)snprintf(w->o->why, sizeof(w->o->why), "copy %s damaged: "
		    "chunk %lld", a->hour, bad - 1);
		shared_say(w, (uint64_t)(bad - 1));
	}
	w->o->code = PLACE_DAMAGED;
	return (PLACE_DAMAGED);
}

int
place_run(struct backup_vm *vm, const struct place_job *j,
    struct place_out *o)
{
	struct work	*w;
	int		 rc;

	memset(o, 0, sizeof(*o));
	if ((w = calloc(1, sizeof(*w))) == NULL)
		return (o->code = PLACE_FAILED);
	w->vm = vm;
	w->j = j;
	w->o = o;
	if (j->by_ms != 0)
		vm->by_ms = j->by_ms;
	if ((w->man = malloc(BACKUP_PAYLOAD_MAX)) == NULL ||
	    (w->base_buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL ||
	    (w->buf = malloc(BACKUP_READ_MAX)) == NULL)
		rc = end(w, PLACE_FAILED, "no memory");
	else if (j->mode == PLACE_JOB_MAKE)
		rc = make(w);
	else if ((rc = mount_place(w)) == PLACE_COPIED &&
	    (rc = hdr_check(w)) == PLACE_COPIED &&
	    (rc = pins_load(w)) == PLACE_COPIED)
		rc = j->mode == PLACE_JOB_SCRUB ? scrub(w) : copy(w);
	if (w->hdr_fixed != NULL) {
		(void)strlcat(o->why, "; ", sizeof(o->why));
		(void)strlcat(o->why, w->hdr_fixed, sizeof(o->why));
		(void)strlcat(o->why, " written again", sizeof(o->why));
	}
	/* The VM syncs, unmounts and powers off; a copy is already whole. */
	if (rc != PLACE_UNREACHABLE && rc != PLACE_LATE)
		(void)backup_vm_done(vm);
	free(w->man);
	free(w->base_buf);
	free(w->buf);
	free(w->r);
	free(w->runs);
	free(w->chunks);
	free(w->touched);
	free(w->carried);
	free(w->pt);
	free(w->sealed);
	free(w->bdense);
	free(w);
	return (o->code);
}

int
place_rec_load(int dirfd, const char *name, const uint8_t *master,
    struct keys_place_rec *r)
{
	uint8_t	 blob[KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_LEN + 1], *pt;
	size_t	 ptlen;
	ssize_t	 n;
	int	 fd, rv = -1;

	memset(r, 0, sizeof(*r));
	/* O_NONBLOCK: a FIFO planted at the name cannot stall the open. */
	if ((fd = openat_beneath(dirfd, name, O_RDONLY | O_NONBLOCK, 0,
	    0)) < 0)
		return (errno == ENOENT ? 1 : -1);	/* a link planted: refused */
	n = read(fd, blob, sizeof(blob));
	(void)close(fd);
	if (n < 0) {
		explicit_bzero(r, sizeof(*r));
		return (-2);
	}
	/*
	 * A version 3 record reads with no networks, a version 2 with no
	 * pending era too, a version 1 with the default settings too: each
	 * the shorter.
	 */
	if ((n == (ssize_t)(KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_LEN) ||
	    n == (ssize_t)(KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_V3_LEN) ||
	    n == (ssize_t)(KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_V2_LEN) ||
	    n == (ssize_t)(KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_V1_LEN)) &&
	    keys_blob_open(master, name, blob, (size_t)n, &pt, &ptlen) ==
	    0 && keys_place_rec_parse(pt, ptlen, r) == 0)
		rv = r->kind == KEYS_PLACE_NONE ? 1 : 0;
	explicit_bzero(blob, sizeof(blob));	/* held the place's keys */
	if (rv < 0)
		explicit_bzero(r, sizeof(*r));
	return (rv);
}

int
place_rec_store(int dirfd, const char *name, const uint8_t *master,
    const struct keys_place_rec *r)
{
	struct keys_place_rec	 old;
	uint8_t	 pt[KEYS_PLACE_REC_LEN];
	uint8_t	 env[KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_LEN];
	char	 tmp[KEYS_BLOB_NAME_LEN + sizeof(".new")];
	char	 bad[KEYS_BLOB_NAME_LEN + sizeof(".bad")];
	size_t	 len = 0;
	int	 fd = -1, rv = -1;

	if (snprintf(tmp, sizeof(tmp), "%s.new", name) >= (int)sizeof(tmp) ||
	    snprintf(bad, sizeof(bad), "%s.bad", name) >= (int)sizeof(bad))
		return (-1);
	if (keys_place_rec_build(r, pt) == 0)
		len = keys_blob_seal(master, name, pt, sizeof(pt), env,
		    sizeof(env));
	explicit_bzero(pt, sizeof(pt));
	if (len != sizeof(env))
		goto out;
	(void)unlinkat(dirfd, tmp, 0);
	if ((fd = openat_beneath(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL,
	    0600, 0)) < 0 || write(fd, env, len) != (ssize_t)len ||
	    fsync(fd) != 0)
		goto out;
	if (close(fd) != 0) {
		fd = -1;
		goto out;
	}
	fd = -1;
	/*
	 * One there that read and does not open is kept aside, the last as
	 * name.bad; one that does not read (-2) is written over.
	 */
	if (place_rec_load(dirfd, name, master, &old) == -1 &&
	    renameat(dirfd, name, dirfd, bad) != 0)
		goto out;
	if (renameat(dirfd, tmp, dirfd, name) != 0 || fsync(dirfd) != 0)
		goto out;
	rv = 0;
out:
	if (fd >= 0)
		(void)close(fd);
	if (rv != 0)
		(void)unlinkat(dirfd, tmp, 0);
	explicit_bzero(env, sizeof(env));
	explicit_bzero(&old, sizeof(old));
	return (rv);
}

int
place_rec_move(int storefd, const char *name, const uint8_t *master,
    int dirfd, const uint8_t *tt_master)
{
	static const struct keys_place_rec	zero;
	struct keys_place_rec			r, s;
	int					rc;

	if (faccessat(storefd, name, F_OK, AT_SYMLINK_NOFOLLOW) != 0)
		return (1);
	if (place_rec_load(storefd, name, master, &r) < 0)
		return (-1);
	/* The settings, the networks and the phrase's time stay the world's. */
	memset(&s, 0, sizeof(s));
	s.settings = r.settings;
	memcpy(s.wifi, r.wifi, sizeof(s.wifi));
	s.phrase = r.phrase;
	memset(&r.settings, 0, sizeof(r.settings));
	explicit_bzero(r.wifi, sizeof(r.wifi));
	r.phrase = 0;
	if (memcmp(&r, &zero, sizeof(r)) == 0)
		rc = 1;		/* the world's alone: moved before */
	/* Written before a cut that left the old one: it is kept. */
	else if (faccessat(dirfd, PLACE_REC, F_OK, AT_SYMLINK_NOFOLLOW) ==
	    0 || (rc = place_rec_store(dirfd, PLACE_REC, tt_master, &r)) == 0)
		rc = place_rec_store(storefd, name, master, &s);
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&s, sizeof(s));
	return (rc);
}

int
place_sess_path(const char *path, const char *sess, char *out, size_t len)
{
	size_t	n = strlen(path);

	while (n > 0 && path[n - 1] == '/')
		n--;
	if (!session_name_valid(sess) || snprintf(out, len, "%.*s%s%s",
	    (int)n, path, n > 0 ? "/" : "", sess) >= (int)len)
		return (-1);
	return (0);
}
