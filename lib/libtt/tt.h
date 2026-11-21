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
 * libtt -- time travel (doc/design-libtt.md): a home's points, their
 * copies to its backup place.  The host links it and gives it what only
 * the host has (struct tt_host); it calls nothing of the host's but
 * those.  Its state is the caller's struct tt.
 */

#ifndef LIBTT_TT_H
#define LIBTT_TT_H

#include "lib/libkeys/keys.h"		/* keys_place_rec */
#include "lib/libsession/dmcrypt.h"	/* struct dmcrypt */
#include "lib/libsession/helper.h"	/* helper_tm_status, helper_disk_place */
#include "lib/libsession/mon_points.h"	/* POINTS_SHARE */

#include <sys/types.h>

#include <poll.h>

#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct tt_host {
	void			*arg;
	/*
	 * 1: the host lives on the image it suspends, its memory locked
	 * (byol's ttd); its point and place children lock theirs, which a
	 * fork does not carry.
	 */
	int			locked;
	/*
	 * 1: no point on the hour and no copy unasked: the bare tt, whose
	 * run asks for them (tt take, tt copy); a daemon's 0.
	 */
	int			on_demand;
	uint64_t		(*now_ms)(void *);
	int			(*clock_synced)(void *);
	int			(*quitting)(void *);
	/*
	 * The store, its sessions' directories in its tt/: opened, an fd
	 * the caller closes, or -1 (not mounted).  libtt names no path.
	 */
	int			(*store_open)(void *);
	/* The store's one time: 0 and *t once taken; the stamp put back. */
	int			(*store_one)(void *, time_t *t);
	void			(*store_put)(void *);
	/*
	 * The world's keys (monitor_keys.h); a record is a session's, dfd
	 * its directory, dir its name in the store's tt/.
	 */
	int			(*keys_ready)(void *);
	int			(*record)(void *, int dfd, const char *dir,
				    struct keys_place_rec *);
	int			(*record_put)(void *, int dfd, const char *dir,
				    const struct keys_place_rec *);
	int			(*record_reseal)(void *, int dfd,
				    const char *dir);
	struct keys_place_rec	*(*record_scratch)(void *);
	/*
	 * Session's directory name in the store's tt/ (keys_tt_dir, under
	 * the world's master: libtt never holds it), into out
	 * (KEYS_TT_DIR_LEN hex and a NUL).  0, or -1.
	 */
	int			(*dir)(void *, const char *session, char *out);
	/*
	 * What the host's store held of label's home before it had a
	 * directory, moved into dfd, named dir: at its add, before libtt
	 * reads it.  0, or -1 (libtt goes on: what moved is there).
	 */
	int			(*adopt)(void *, int dfd, const char *dir,
				    const char *label);
	/*
	 * The key of an image whose key is its own, a VM's disk or a root:
	 * keys_data_key of its label under the world's master.
	 */
	int			(*image_key)(void *, const char *label,
				    uint8_t *out, size_t len);
	/* The key of image, a session's home's or TT_SHARE's. */
	int			(*home_key)(void *, const char *image,
				    uint8_t *, size_t);
	/*
	 * The world's file for a place's job (keys_world_seal under the
	 * master, which libtt never holds): rec's state, sealed under key,
	 * the one its header holds (KEYS_HOME_KEY_LEN), with gen, into out.
	 * KEYS_WORLD_LEN, or 0.
	 */
	size_t			(*world)(void *, const struct keys_place_rec *,
				    const uint8_t *key, uint64_t gen,
				    uint8_t *out, size_t cap);
	int			(*screen_hash)(void *, uint8_t *, size_t);
	int			(*screen_check)(void *, const char *pass,
				    int *throttled);
	/*
	 * Session's mount namespace, opened (setns CLONE_NEWNS): where a
	 * point mounts, at /points/<hour>.  An fd the caller closes, or -1.
	 */
	int			(*session_ns)(void *, const char *session);
	/*
	 * A test's, NULL in the monitor: called in the mount child at each
	 * step it takes in the session (tt_open_place), the step's name.
	 */
	void			(*open_step)(void *, const char *step);
	/*
	 * The store under 1% free, before its points go (monitor_points_room):
	 * what else the host's store holds freed, NULL nothing.  1 it freed
	 * some (the room read again before a point goes), or 0.
	 */
	int			(*store_full)(void *);
	/*
	 * Pinned session i's home label, mapped or not, its name in
	 * *session: "" none, NULL past the last.
	 */
	const char		*(*label)(void *, size_t i, const char **session);
	/*
	 * ttvm: its network for a place of kind (TM_NET_*), *busy
	 * while its last port is held, *wait while the path is not ready;
	 * started on dfd and pfd, a network place's kind (KEYS_PLACE_*) and
	 * address place (host order; 0, a disk's), its bus in *bus (a
	 * pid, or -1 said); its end: reaped (child the copy child's still
	 * there), or the job's.
	 */
	int			(*vm_net)(void *, uint32_t kind, int reach,
				    int *busy, int *wait);
	pid_t			(*vm_start)(void *, int dfd, int pfd, int reach,
				    uint32_t kind, uint32_t place, int *bus);
	void			(*vm_reaped)(void *, int child);
	void			(*vm_end)(void *);
	/*
	 * 1: the host holds the images (byol's FITRIM): no point and no
	 * mount starts, tt_set's refused busy.  NULL: never.
	 */
	int			(*hold)(void *);
	/*
	 * The host's one-writer lock (byol's /run/tt.lock), an fd every job
	 * child keeps open: no new host takes the lock while an orphan of
	 * this one still writes the store.  0: none (dom0's: its monitor
	 * dying ends the session, no second runs beside an orphan, and the
	 * next boot's sweep, monitor_store_time_init, comes before a point).
	 */
	int			lock_fd;
	/*
	 * 1: a place is a directory the user mounted, and only that
	 * (KEYS_PLACE_DIR: byol's, read on the box); 0: a disk or a share,
	 * read in ttvm (dom0's).
	 */
	int			dir_places;
};

/* A home the host mapped: its slot, session, label and device. */
struct tt_dev {
	int			 slot;	/* 0 to TT_HOMES - 1, the host's */
	const char		*session;
	const char		*label;
	const struct dmcrypt	*dc;
	int			 reach;	/* the session's, a network place's */
	/*
	 * The session's identity, which the monitor's children read a
	 * point's files as (setfsuid, setfsgid, the share's group), so the
	 * kernel says what the user may read: in the browse, the versions.
	 * share_gid 0: not in a share.
	 */
	uid_t			 uid;
	gid_t			 gid;
	gid_t			 share_gid;
	/*
	 * A VM session's disk, not a home (doc/design-points-later.md, A):
	 * mapped, never mounted in dom0, a file system the guest writes.
	 * Its points are taken while it is mapped, and never opened or
	 * looked in by dom0.
	 */
	int			 vm;
	/*
	 * A VM's quiesce socket, the monitor's end (the host's; libtt uses
	 * it, never closes it): -1 none, its points crash-consistent.
	 */
	int			 qz_fd;
	/*
	 * A container session's root, in TT_ROOT_SLOT: mounted read-only in
	 * the session, changed only in rescue, never opened or looked in.
	 */
	int			 root;
	/*
	 * The session's start held (session.h point_gate), the host's end:
	 * libtt's once added, one byte sent when the hour's point of the
	 * home (and of the share, the session in it) is taken or not owed
	 * (tt_point_awaited), or past TT_GATE_MS.  0 none.
	 */
	int			 gate;
};

#define TT_HOMES	32	/* MONITOR_MAX_SESSIONS */
/*
 * The world's share, an image libtt owns as a home, in the slot past the
 * sessions' and under the share's group's name, which no session has
 * (SESSION_SHARE_GROUP, refused as a session's name): its points are the
 * world's, asked for through any session in that group, share 1 in the
 * calls below, read as that session's user.
 */
#define TT_SHARE	POINTS_SHARE
#define TT_SHARE_SLOT	TT_HOMES
/*
 * A container session's root (doc/design-points-later.md, D), past the
 * share: slot TT_ROOT_SLOT(i) for the session in slot i.  Its points and
 * record are its label's ("root:" and the label, the directory's name,
 * which no session's can be), not a session's.  One session maps a root
 * at a time: dmcrypt_open's flock refuses a second.
 */
#define TT_ROOT_SLOT(i)	(TT_HOMES + 1 + (i))
#define TT_IMAGES	(2 * TT_HOMES + 1)

/*
 * libtt's state: every home and the box's one job slot; the caller's.
 * NULL is time travel off (tt_new had no memory): each call does nothing.
 */
struct tt;

/*
 * The host's rule (byol's: doc/design-byol-timetravel.md, decision 1): a
 * home whose switch is off holds no points.  Each goes at the first tick
 * no job holds the store; a mounted one keeps them, said once.  A dom0's
 * off keeps its points.
 */
void		 tt_off_none(struct tt *);
/* 1: no point, copy, mount or re-wrap runs: a host may hold the image. */
int		 tt_idle(const struct tt *);
/*
 * src in sdfd cloned to name in dfd, whole: name.part written, given the
 * xattr mark, synced, then renamed to name, which must not be there.  A
 * rollback's staging (byol's tt back).  0, or -1 and why.
 */
int		 tt_stage(int sdfd, const char *src, int dfd,
		    const char *name, const char *mark, const char **why);
/*
 * session's point of hour staged as name in dfd (tt_stage), when no
 * point or copy runs.  0, or -1 and why.
 */
/*
 * session's point of hour, mounted at /points/<hour> by an earlier host
 * (its map's removal deferred: gone with the mount), unmounted in the
 * session's namespace and its directory removed, /points read-only
 * again: what this host's libtt never mounted (the bare tt's umount).
 * 0, or -1.
 */
int		 tt_point_evict(struct tt *, const char *session, time_t hour);
int		 tt_point_stage(struct tt *, const char *session,
		    time_t hour, int dfd, const char *name, const char *mark,
		    const char **why);

/*
 * A host with no world's master (byol's ttd, the tests' host): its
 * callbacks for the record, its room and a session's directory.  The
 * record is a dom0's (place_rec_load, place_rec_store: versioned, written
 * beside and renamed over), sealed under a master of zeros: the store's
 * own encryption is what keeps it.  The directory is keys_tt_dir's name
 * under the same; the room a page wiped in each child forked.
 */
int		 tt_plain_record(void *, int dfd, const char *dir,
		    struct keys_place_rec *);
int		 tt_plain_record_put(void *, int dfd, const char *dir,
		    const struct keys_place_rec *);
struct keys_place_rec	*tt_plain_scratch(void *);
int		 tt_plain_dir(void *, const char *session, char *out);

struct tt	*tt_new(const struct tt_host *, int points);
void		 tt_free(struct tt *);
int		 tt_home_add(struct tt *, const struct tt_dev *);
int		 tt_home_gone(struct tt *, int slot);
/*
 * The box is going down, the end asked (the compositor's END: F10, the
 * power key), as the host's quitting says for SIGTERM: no new point or
 * copy, a copy running killed (power-off waits for none), and each image
 * that closes from now given its last point.
 */
void		 tt_ending(struct tt *);
/*
 * Each image that went while quitting, closed, given its last point
 * (doc/design-points-later.md, E): tt_tick's as each closes, so a slow
 * session's end costs no other its point; the host's once more at
 * power-down, the share's and the ones its end killed.
 */
void		 tt_last_points(struct tt *);

void		 tt_tick(struct tt *);
/* The 1% rule read at the next tick: the host freed room (byol's FITRIM). */
void		 tt_room_due(struct tt *);
/*
 * A host that waits for libtt's work, not on a fixed tick: the next tick
 * due (now_ms's clock; UINT64_MAX none; now after a command tt_set
 * took, whose work is the tick's), and the fds the tick reads,
 * into pfd (POLLIN; n of room, TT_FDS enough), how many: the hour's
 * timer, a look's records.  A child's end is the host's to wake on (its
 * SIGCHLD): what a running job holds is tried again then.
 */
#define TT_FDS		2
uint64_t	 tt_next_ms(struct tt *);
int		 tt_fds(const struct tt *, struct pollfd *pfd, int n);
int		 tt_reaped(struct tt *, pid_t, int status);
void		 tt_uevent(struct tt *, const char *buf, size_t len);
void		 tt_unlock(struct tt *, char *pass);
void		 tt_stop(struct tt *);

/* The clients' requests, each for one session's home. */
void		 tt_place_status(struct tt *, const char *session, int root,
		    struct helper_disk_place *);
/*
 * A stopped session's image's place, for DISK_STATUS and F11's disaster
 * recovery: its home's (a VM's disk's), or with root its root's, labelled
 * root: the place its record names, the newest copy and an old header,
 * state HELPER_PLACE_ABSENT (no job reaches it this boot); none when it
 * has no record, or the keys are not held yet; a record that does not
 * open, failed (PLACE_FAILED), said once.  Read once, kept until the
 * session runs again or the record is written.
 */
void		 tt_place_stopped(struct tt *, const char *session,
		    const char *root, struct helper_disk_place *);
/*
 * The world's share's place, as a session's (tt_place_status's): 1 the
 * world has a share, 0 none, and nothing filled.
 */
int		 tt_share_status(struct tt *, struct helper_disk_place *);
/*
 * The clients' requests, each for one session's home, or, share 1, for
 * the world's share through that session: its points and copies the
 * share's, the reads and the mounted points the session's.
 */
void		 tt_status(struct tt *, const char *session, int share,
		    struct helper_tm_status *);
/* A page of the point of hour, mounted: 0 in it, 1 being read, -1 why. */
int		 tt_list(struct tt *, const char *session, int share,
		    time_t hour, const char *path, uint32_t off,
		    struct helper_tm_rows *, const char **why);
/*
 * A place made (mode HELPER_TM_PLACE): on the USB disk dev, or with dev
 * 0 the network place path names (place_net_parse), cred its SMB
 * account's password (NULL none).  pass and cred are wiped.
 */
int		 tt_set(struct tt *, const char *session, int share,
		    uint32_t mode, uint32_t count, uint64_t dev, time_t hour,
		    const char *path, char *pass, char *cred,
		    const char **why);

#endif /* LIBTT_TT_H */
