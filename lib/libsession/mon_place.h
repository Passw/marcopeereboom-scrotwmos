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

#ifndef _MON_PLACE_H_
#define _MON_PLACE_H_

/*
 * mon_place -- the copy child's work (doc/design-timemachine-place.md,
 * "Copying", "The scrub"): one copy of a home's newest point to its
 * backup place, or one scrub of the place's newest copy, over ttvm's
 * bus the caller started.  No master: the place's keys and the
 * anchor's fields come in the job, the new anchor's go back in the
 * result, which the monitor merges into the world's record after the
 * child is reaped (D21).  Every byte from the VM is untrusted: a copy
 * counts only when its manifest opens; a base only when its sealed
 * manifest is the one the record names.
 */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

/* What a job came to: the child's exit code, and the result's code. */
#define PLACE_COPIED		0	/* a copy published, the anchor moved */
#define PLACE_SCRUBBED		1	/* the newest copy read back whole */
#define PLACE_SKIPPED		2	/* no reflink: today's copy is there */
#define PLACE_ABSENT		3	/* the place's file system not there */
#define PLACE_REFUSED		4	/* the probe failed */
#define PLACE_LOCKED		5	/* another box holds the lock */
#define PLACE_FULL		6	/* the fit rule, ENOSPC or EDQUOT */
#define PLACE_WRITER		7	/* a copy appeared mid-copy */
#define PLACE_BEHIND		8	/* the clock is behind the last copy */
#define PLACE_EXISTS		9	/* this hour's copy is there */
#define PLACE_DAMAGED		10	/* a chunk not its manifest's */
#define PLACE_UNREACHABLE	11	/* no reply, or one out of shape */
#define PLACE_FAILED		12	/* any other end */
#define PLACE_MADE		13	/* a place made, its header put */
#define PLACE_ADOPTED		14	/* this home's header there */
#define PLACE_LATE		15	/* past the job's end */
#define PLACE_CODES		16

#define PLACE_JOB_COPY		0
#define PLACE_JOB_SCRUB		1
#define PLACE_JOB_MAKE		2	/* F11: a disk made the place */

/* The world's share's directory in its session's on the place. */
#define PLACE_SHARE_DIR		"share"
/* A container session's root's, beside it (design-points-later.md, D). */
#define PLACE_ROOT_DIR		"root"

struct place_job {
	int			mode;	/* PLACE_JOB_COPY, _SCRUB */
	struct keys_place_rec	rec;	/* the place's keys, the anchor */
	/*
	 * The world's share's job (share 1), or a session's root's: its
	 * copies in leaf (PLACE_SHARE_DIR, PLACE_ROOT_DIR) beneath the
	 * directory rec's address names, the session's, made at its first
	 * job (BACKUP_MOUNT_LEAF).  leaf "": the address's directory.
	 */
	int			share;
	char			leaf[8];
	/*
	 * A copy's: the newest point, read-only, and its hour; the anchor,
	 * read-only (-1: none).  A scrub's are -1.  The job has no store:
	 * its caller moves the anchor after (place_anchor_move).
	 */
	int			point_fd;
	char			hour[16];
	int			anchor_fd;
	time_t			now;	/* the keep set's */
	size_t			runs_max;	/* 0: the payload's; a test's */
	int			thin_wait;	/* the clock unconfirmed: none */
	uint64_t		by_ms;	/* the job's end, CLOCK_MONOTONIC; 0 */
	/*
	 * A make's: the key child's socket (place_make_child), which holds
	 * the password and the home key this child never sees; and the
	 * session's directory on the disk (place_sess_path), made.
	 */
	int			keys_fd;
	char			path[SESSION_NAME_MAX];
	/*
	 * The world's file (doc/design-points-later.md, F), sealed in the
	 * monitor, which holds the master: put as w1 then w0 beside the
	 * headers, each read back.  All zeros: none, nothing put.
	 */
	uint8_t			world[KEYS_WORLD_LEN];
};

struct place_out {
	int			code;
	int			whole;		/* the copy written whole */
	int			noreflink;	/* the place cannot reflink */
	int			clean;		/* clear KEYS_PLACE_UNCLEAN */
	int			checked;	/* the base read back first */
	struct keys_place_anchor anchor;	/* PLACE_COPIED's: the new one */
	char			last[16];	/* the newest copy's hour, "" */
	char			bad[16];	/* PLACE_DAMAGED's copy's hour */
	uint64_t		free;		/* the place's free bytes */
	uint64_t		written;	/* bytes written to the place */
	unsigned		thinned;
	uint64_t		rewrapped;	/* the gen whose h1, h0 went */
	char			why[160];	/* a log line's words */
	char			uuid[BACKUP_UUID_TEXT];	/* a make's disk's */
};

/*
 * One job, over vm (attached, its place's disk and the point its own):
 * MOUNT; h0 and h1 read back and held to the record's header, each not
 * it written again from it, h1 before h0, and read back (a password
 * change pending: its new header so, D19); then the copy or the scrub;
 * DONE.  A
 * make's (F11): the disk's one file system mounted at its root, its
 * headers fetched and sent to the key child on keys_fd, and its verdict
 * done: a new header put (PLACE_MADE), adopted, or refused.  The result
 * in *o; returns o->code.  The VM is the caller's to reap or kill after.
 */
int	place_run(struct backup_vm *vm, const struct place_job *j,
	    struct place_out *o);

/*
 * A place's header, on a place vm has mounted: put as h1 then h0, each
 * read back off the place, nothing cached (BACKUP_OK; a reply's code; -1
 * no answer; BACKUP_IO one did not read back, or the READ failed);
 * opened, h0 or h1, the higher generation pass opens
 * (1 into p, its bytes into hdr when not NULL; 0 none there; -1 there,
 * not opened; -2 no answer).
 */
int	place_hdr_put(struct backup_vm *vm,
	    const uint8_t hdr[KEYS_PLACE_HDR_LEN]);
int	place_hdr_open(struct backup_vm *vm, const char *pass,
	    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN]);
/*
 * A place's h0 and h1 as GET gives them, untrusted: there[k] the file
 * there, len[k] KEYS_PLACE_HDR_LEN when it came whole, else 0.
 * place_hdr_fetch: 0, or -1 no answer.  place_hdr_pick: place_hdr_open's
 * opening of them, with no VM.
 */
struct place_seen {
	uint32_t	there[2];
	uint32_t	len[2];
	uint8_t		h[2][KEYS_PLACE_HDR_LEN];
};
int	place_hdr_fetch(struct backup_vm *vm, struct place_seen *s);
int	place_hdr_pick(const struct place_seen *s, const char *pass,
	    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN]);

/*
 * A place directory's world files, w0 and w1 (doc/design-points-later.md,
 * F), as GET gives them, untrusted, as place_seen holds h0 and h1.
 * place_world_fetch: 0, or -1 no answer.  place_world_pick: the newer
 * of the two that opens under home (the header's key) or, home NULL,
 * phrase (keys_phrase_key), its body a world's state: the master into
 * master, the state into st, body the caller's scratch for the plaintext
 * (so it is where the caller keeps secrets); 1, 0 none there, -1 there,
 * none opens, -2 none opens and one is of another version (another
 * release's).
 */
struct place_world_seen {
	uint32_t	there[2];
	uint32_t	len[2];
	uint8_t		w[2][KEYS_WORLD_LEN];
};
int	place_world_fetch(struct backup_vm *vm, struct place_world_seen *s);
int	place_world_pick(const struct place_world_seen *s,
	    const uint8_t home[KEYS_HOME_KEY_LEN],
	    const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
	    uint8_t master[KEYS_MASTER_LEN], struct keys_world_state *st,
	    uint8_t body[KEYS_WORLD_BODY_LEN]);

/*
 * A make's verdict on a place's headers s (place_make_keys, no VM): a
 * header pass opens is adopted (1) when its label is label and its home
 * key home, refused (-1) when another home's or one of this name under
 * another home key; one pass does not open is refused, never written
 * over; none, a new place under the home key (0), hdr its header to
 * put.  place the place and hdr its header as the place will hold it,
 * the record's; on a refusal zeros, and why says it.
 */
struct place_made {
	int32_t			verdict;
	char			why[160];
	uint8_t			hdr[KEYS_PLACE_HDR_LEN];
	struct keys_place	place;
};
int	place_make_keys(const struct place_seen *s, const char *pass,
	    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
	    struct place_made *m);
/*
 * The make's key child (F11), no bus, no VM: the bus child's place_seen
 * read off fd (a SOCK_SEQPACKET socket), place_make_keys, m the whole
 * written to out (the monitor's) and then the verdict sent back on fd
 * with no place key (hdr only for a new place, to put).  Its verdict.
 */
int	place_make_child(int fd, int out, const char *pass,
	    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
	    struct place_made *m);
/*
 * A place made on a place vm has mounted, in one process (swmtool place
 * init's): place_hdr_fetch, place_make_keys, a new header put.  0 made,
 * 1 adopted (p the place and hdr its header as the place holds it,
 * either way: the record's), -1 refused, the reason in why.
 */
int	place_make(struct backup_vm *vm, const char *pass,
	    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
	    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN], char *why,
	    size_t whylen);

/*
 * A place_out as the monitor reads it off the copy child, which faces
 * the VM: its code one of PLACE_*, else PLACE_FAILED; each string ended
 * inside its field.
 */
void	place_out_take(struct place_out *o);

/*
 * Copy name's manifest GET off a place vm has mounted, into into (cap
 * bytes), opened in place under the manifest key key, bound to its name:
 * m, and its runs and chunks' hashes pointing into into.  sha, when not
 * NULL, the sealed bytes' SHA-512 as the place holds them (the record's
 * anchor's man).  A copy pinned in pins (not NULL: the place's, under
 * key) opens under its era's key instead, its name and hash those pinned
 * (keys_pins).  0; -1, not a copy (no such file, or it does not open);
 * -2, no answer or an error answered: no verdict.
 */
int	place_manifest_get(struct backup_vm *vm,
	    const uint8_t key[KEYS_PLACE_KEY_LEN],
	    const struct keys_pins *pins, const char *name,
	    uint8_t *into, size_t cap, struct keys_manifest *m,
	    const uint8_t **runs, const uint8_t **chunks,
	    uint8_t sha[KEYS_PLACE_MAN_HASH_LEN]);

/* A code's words for the log and F6: "copied", "full", ... */
const char	*place_code_name(int code);
/* What a refused probe's flags (BACKUP_P_*) lack, as words: "holes"... */
const char	*place_probe_lack(uint32_t flags);
/* Why a directory place is unfit, a BACKUP_UNFIT reply's flags. */
const char	*place_unfit_why(uint32_t flags);
/* A record's KEYS_PLACE_* as a word: usb, nfs, smb; "?" any other. */
const char	*place_kind_name(uint32_t kind);
/*
 * A made place's record address, the next mount's, into out (cap): a
 * USB place's file system by uuid, "usb:<uuid>/<path>"; a network place's
 * addr (no trailing slash) and path, the session's directory.  dom0's
 * swmtool place init and libtt's make.  0, or -1 (too long).
 */
int		 place_rec_addr(char *out, size_t cap, uint32_t kind,
		    const char *uuid, const char *addr, const char *path);
/*
 * A place's state in one value, the most pressing first, as dom0's F11
 * and F6 say it and byol's tt status: "" none.
 */
struct helper_disk_place;
const char	*place_state_word(const struct helper_disk_place *p);
/*
 * A network place a user names, "nfs:<IP>:/<export>" or
 * "smb://<user>@<IP>/<share>", by its address alone, with path in it:
 * its kind, its address with no user in it (the record's, a copy's
 * MOUNT's), and the SMB account's user, which SMB must have.  dom0's
 * swmtool place and libtt's run-time make.  0; 1, where is no network
 * place (a disk); -1, not one, why said in *why.
 */
int		 place_net_parse(const char *where, const char *path,
		    uint32_t *kind, char *addr, size_t alen, char *user,
		    size_t ulen, const char **why);
/*
 * byol's place, a directory the user mounted: where, a path from "/"
 * with no "." or ".." in it, path below it, as a record's address,
 * "dir:<where>[/<path>]", into addr.  tt place's, ttd's and the
 * restore's.  0, or -1 with why (PLACE_DIR_ONLY, or its length).
 */
#define PLACE_DIR_ONLY	"a place is a directory you mounted: tt place /<dir>"
int		 place_dir_parse(const char *where, const char *path,
		    char *addr, size_t alen, const char **why);
/*
 * rec's network place's address (its record's, place_net_parse's) into
 * *ip, host order: 0; -1, a disk's, or no address in it.
 */
int		 place_net_host(const struct keys_place_rec *rec,
		    uint32_t *ip);
/* A record's kind (KEYS_PLACE_*) as the wire's (BACKUP_*), or 0. */
int		 place_backup_kind(uint32_t kind);

/*
 * The copy child's filter, after its fds are set and before
 * backup_vm_attach: the bus and the two read-only disks' fds it holds,
 * memory, the clock and randomness; FIEMAP the one ioctl; a stat of an
 * fd it holds, never of a path; no open, no other file.  Any other call
 * kills it.  0, or -1.
 */
int	place_cage(void);

/*
 * A copy's anchor moved, by the job's caller once it is reaped (the
 * copy child holds no store): the point (point_fd, the one the
 * copy took) cloned to <anchor>.new in store_fd, fsynced, renamed over
 * anchor, the store fsynced; a's inode, birth and size the new anchor's.
 * Then the record (D21).  0, or -1.
 */
int	place_anchor_move(int store_fd, const char *anchor, int point_fd,
	    struct keys_place_anchor *a);
/*
 * o, a PLACE_COPIED copy's, after its anchor's move: moved, as it is; not,
 * failed, the record left unclean and the next copy whole.
 */
void	place_anchor_end(struct place_out *o, int moved);

/*
 * A place record (keys.h, KEYS_PLACE_REC_LEN) in the file name beneath
 * dirfd, sealed under master with name bound: a session's, name
 * PLACE_REC under keys_tt_master (doc/design-libtt.md), or the flat
 * store's one, its blob name under the world's.  The load: 0 with r's
 * kind not KEYS_PLACE_NONE, 1 for "none" or no file, -1 for one that
 * read and does not open, -2 for one that does not read; r zeroed but
 * for a none's flags.  A version 1 record reads with the default
 * settings.  The store: a new file, fsynced, renamed over name, dirfd
 * fsynced; one there that read and does not open renamed to name and
 * ".bad" first (the last one kept).  0, or -1.
 */
#define PLACE_REC	"record"
int	place_rec_load(int dirfd, const char *name, const uint8_t *master,
	    struct keys_place_rec *r);
int	place_rec_store(int dirfd, const char *name, const uint8_t *master,
	    const struct keys_place_rec *r);
/*
 * The world's record of parts 1 and 2, name in storefd under master: its
 * place and F11's switch moved into a session's directory dirfd as
 * PLACE_REC under tt_master, then the world's written again with its
 * settings (F12) and its Wi-Fi networks (F5) alone.  Written there and
 * not yet here (a cut), the one there is kept.  0 moved; 1 none to move
 * (no record, or the world's alone); -1.
 */
int	place_rec_move(int storefd, const char *name, const uint8_t *master,
	    int dirfd, const uint8_t *tt_master);
/*
 * A session's directory on a place (doc/design-libtt.md): the session's
 * name beneath path ("ab" under "", "backups/ab" under "backups/"), into
 * out, in plain words a person reads in a crisis.  F11's make and
 * swmtool place init make it; the record's address names it.  0, or -1
 * on a name session_name_valid refuses or no room.
 */
int	place_sess_path(const char *path, const char *sess, char *out,
	    size_t len);

#endif /* _MON_PLACE_H_ */
