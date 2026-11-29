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
 * wl_f6.h -- F6 disks (wl_panel.c): a block device's stat read into counts
 * and rates, a count as bytes, F6's rows' words and its keys, with no
 * compositor in them (regress/test_f6_io.c, regress/test_fscreen.c).
 */

#ifndef SWM_WL_F6_H
#define SWM_WL_F6_H

#include "bin/swm-wl/wl_answer.h"	/* ans_pass */
#include "bin/swm-wl/wl_fscreen.h"	/* panel_keys, panel_popup */
#include "lib/libsession/helper.h"	/* HELPER_DISK_* */
#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

#include <limits.h>		/* NAME_MAX */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define F2_NONE		(-1)	/* a counter that could not be read */

#define F6_IMG_ROOT	1	/* a container's root, a VM's disk */
#define F6_IMG_HOME	2

/*
 * rd and wr are the image's dm device's counts, made with the session
 * and gone with it: its reads and writes since the session started.
 */
struct f6_img {
	char		session[SESSION_NAME_MAX];
	uint32_t	kind;		/* HELPER_DISK_* */
	int		which;		/* F6_IMG_* */
	uint64_t	dev;
	long long	mib;		/* its du; F2_NONE */
	long long	rd, wr;		/* sectors; F2_NONE */
	int		kib[2];		/* read, written a second; F2_NONE */
	char		last[16];	/* its newest copy's hour, "" none */
	int		placed;		/* its session has a backup place */
};

void		 f6_io(const char *, long long *, long long *, uint64_t,
		    int [2]);
const char	*f6_bytes(char *, size_t, long long);
/* The images' header and an image's row; backup, its backup column. */
void		 f6_img_head(char *, size_t, bool);
void		 f6_img_line(char *, size_t, const struct f6_img *, time_t,
		    bool);
/* A mount on a listed disk: its partition, or the disk. */
struct f6_mount {
	char		part[NAME_MAX + 1];
	char		on[64];
	char		fs[16];
	long long	mib, used, avail;	/* F2_NONE: not read */
};

/*
 * F6's list: the disks' header; a disk's row, PANEL_DRILL first, its
 * reads and writes a second (F2_NONE "-"), its use last (f6_use); the
 * mounts' header and a mount's row.
 */
void		 f6_disk_head(char *, size_t);
void		 f6_disk_line(char *, size_t, const char *, long long, int, int,
		    bool, const char *);
void		 f6_mount_head(char *, size_t);
void		 f6_mount_line(char *, size_t, const struct f6_mount *);

/*
 * A disk opened: its name, size and removable; a rate's line, label
 * and KiB a second; the partitions' header and a partition's row, its
 * mount or NULL, not mounted.
 */
void		 f6_open_head(char *, size_t, const char *, long long, bool);
void		 f6_rate_line(char *, size_t, const char *, int);
void		 f6_part_head(char *, size_t);
void		 f6_part_line(char *, size_t, const char *, long long,
		    const struct f6_mount *);

/* "and n more". */
void		 f6_more_line(char *, size_t, int);

/*
 * F6's add, as the list's
 * first line shows it: st the add shown, NONE none; old while the
 * monitor's ended add (DISK_STATUS's add) is one from before this F6
 * opened, not shown.  An add asked shows as running until the monitor
 * answers; refused there, why.
 */
struct f6_add {
	struct helper_disk_add_state	st;
	bool				old;
	char				said[HELPER_ADD_WHY + 64]; /* a give's, an eject's */
};

void		 f6_add_open(struct f6_add *);
void		 f6_add_status(struct f6_add *,
		    const struct helper_disk_add_state *);
void		 f6_add_sent(struct f6_add *, const char *, uint32_t);
void		 f6_add_answer(struct f6_add *, int, const char *);
/*
 * The list's add line: running; done, the space it added, or, its space
 * to come, the monitor's words; a hot-plug disk made; refused, why; or
 * the last give's or eject's words (said), set by f6_said.
 */
void		 f6_add_line(char *, size_t, const struct f6_add *);
void		 f6_said(struct f6_add *, const char *);
/* Whether the list has that line now. */
bool		 f6_add_shown(const struct f6_add *);

/*
 * A disk's row in DISK_STATUS's devs, NULL none; the use word of disk
 * name on the list, from its row d (NULL: none): "adding" while its add
 * runs, "system"; hot-plug, the session that has it, "safe to remove"
 * or "yours" (this world's); else "new", "no" (may not be added), "".
 */
const struct helper_disk_dev *f6_dev_of(const struct helper_disk_status *,
		    const char *);
const char	*f6_use(const struct helper_disk_dev *, const struct f6_add *,
		    const char *);

/*
 * F6's question as the F screens' popup (wl_fscreen.h), F11's way: ADD
 * the erase and add of disk, its size mib and model, with the screen's
 * password; NOT why a disk may not be added, Esc's alone.  Its words in
 * pop, the password in pw until the request holds it (f6_ask_end).
 */
#define F6_ASK_ADD	1	/* erase, its space to this machine */
#define F6_ASK_NOT	2
#define F6_ASK_HOW	3	/* the pick: more space, or plug in and out */
#define F6_ASK_HOT	4	/* erase, a hot-plug disk of this world's */
#define F6_ASK_GIVE	5	/* the pick: to which VM session */
#define F6_GIVE_MAX	4	/* the picks a popup has */
#define F6_POP_W	112
#define F6_POP_ASK	0
#define F6_POP_BODY	1	/* the size; NOT's why */
#define F6_POP_MODEL	2
#define F6_POP_BREAKS	3
#define F6_POP_CAUTION	4
#define F6_POP_FIELD	5
#define F6_POP_LIST	6	/* GIVE's sessions, F6_GIVE_MAX lines */
#define F6_MODEL	64
struct f6_ask {
	int		ask;		/* F6_ASK_*, 0 none */
	bool		removable;	/* HOW's pick under Enter: p */
	char		disk[HELPER_DEV_NAME];
	char		model[F6_MODEL];
	uint64_t	seq;		/* its row's diskseq, as shown */
	long long	mib;
	char		who[F6_GIVE_MAX][SESSION_NAME_MAX]; /* GIVE's VMs */
	int		nwho;
	char		give[SESSION_NAME_MAX];	/* the one picked */
	char		pop[F6_POP_LIST + F6_GIVE_MAX][F6_POP_W];
	struct ans_pass	pw;
};

/* What a popup's answer leaves wl_panel.c to do. */
enum f6_do {
	F6_NONE,
	F6_DRAW,
	F6_ADD,		/* privsep_async_disk_add(disk, seq, kind, pw), f6_ask_end */
	F6_GIVE		/* privsep_async_disk_give(disk, seq, give), f6_ask_end */
};

/*
 * a on disk name, of size mib and model, removable or not, its row d
 * (DISK_STATUS's, NULL none), no add running: one that may be added and
 * is another's asked how (more space, or plug in and out: Enter the one
 * a removable disk is for), one of the two asked as itself, else why
 * not.  g on it: the VM sessions of ds it may go to asked, up to
 * F6_GIVE_MAX, or why not.  f6_not: the why box of disk name, its why the
 * caller's, lowercase, no stop.  f6_ask_end: no question, the password
 * wiped.
 */
void		 f6_ask_add(struct f6_ask *, const struct helper_disk_dev *,
		    const struct f6_add *, const char *, long long,
		    const char *, bool);
void		 f6_ask_give(struct f6_ask *, const struct helper_disk_dev *,
		    const struct helper_disk_status *, const char *);
void		 f6_not(struct f6_ask *, const char *, const char *);
void		 f6_ask_end(struct f6_ask *);
/* The question's popup, its answer and arg the caller's; false none. */
bool		 f6_popup(struct f6_ask *, struct panel_popup *);
enum f6_do	 f6_pop_answered(struct f6_ask *, enum panel_answer,
		    const char *, size_t);

/*
 * What F6's list holds now, and its groups by their first lines: the
 * add's line and a blank, the backup line and a blank (-1: none), the
 * disks, the mounts, the images, one blank line apart; n its lines,
 * line 0 the keys line.
 */
struct f6_have {
	bool	place;			/* a backup line */
	int	disks, disks_more;
	int	mounts, mounts_more;
	bool	images_ok;		/* the monitor answered */
	int	images, images_more;
	bool	add;			/* an add's line */
};

struct f6_at {
	int	add, place, disks, mounts, images, n;
};

void		 f6_layout(struct f6_at *, const struct f6_have *);

/*
 * The list's selection and scroll: sel the disk selected, top the lines
 * scrolled, follow set by Up or Down until a draw shows the selection.
 * Each on a layout at, body the rows the body has.
 */
struct f6_nav {
	int	sel, top;
	bool	follow;
};

/* The selected disk's line, -1 no disk. */
int		 f6_nav_line(const struct f6_nav *, const struct f6_at *, int);
/* The disks sampled anew: sel held to them. */
void		 f6_nav_disks(struct f6_nav *, int);
/* Up (-1) or Down (1): the next disk; no disk, a line scrolled. */
void		 f6_nav_move(struct f6_nav *, int, int, const struct f6_at *,
		    int);
/* PgUp (-1) or PgDn (1): a body's lines scrolled. */
void		 f6_nav_page(struct f6_nav *, int, const struct f6_at *, int);
/*
 * Before a draw: the selection Up or Down moved shown, the first disk
 * with the lines above it; then top held to the lines there are.
 */
void		 f6_nav_view(struct f6_nav *, int, const struct f6_at *, int);
/* Whether the selected disk's row is on the body: Enter opens only it. */
bool		 f6_nav_shown(const struct f6_nav *, int, const struct f6_at *,
		    int);

/*
 * F6's own keys (wl_fscreen.h): Enter opens a disk on the list, a adds
 * the selected one while it is new (F6_S_ADD), or says why it may not
 * be (F6_S_WHY), g gives one that may be plugged in and out to a VM
 * session (F6_S_GIVE), e ejects one a session has (F6_S_EJECT); a disk
 * opened, none but the common ones.
 */
#define F6_S_ADD	PANEL_S_OWN(0)
#define F6_S_WHY	PANEL_S_OWN(1)
#define F6_S_GIVE	PANEL_S_OWN(2)
#define F6_S_EJECT	PANEL_S_OWN(3)
extern const struct panel_keys	f6_keys_list, f6_keys_open;

#endif
