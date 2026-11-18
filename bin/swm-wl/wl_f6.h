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

#include "bin/swm-wl/wl_fscreen.h"	/* struct panel_keys */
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
 * reads and writes a second (F2_NONE "-"); the mounts' header and a
 * mount's row.
 */
void		 f6_disk_head(char *, size_t);
void		 f6_disk_line(char *, size_t, const char *, long long, int, int,
		    bool);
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

/* A status line, label and value (NULL: the label alone); "and n more". */
void		 f6_status(char *, size_t, const char *, const char *);
void		 f6_more_line(char *, size_t, int);

/*
 * What F6's list holds now, and its groups by their first lines: the
 * backup line and a blank (-1: none), the disks, the mounts, the
 * images, one blank line apart; n its lines, line 0 the keys line.
 */
struct f6_have {
	bool	place;			/* a backup line */
	int	disks, disks_more;
	int	mounts, mounts_more;
	bool	images_ok;		/* the monitor answered */
	int	images, images_more;
};

struct f6_at {
	int	place, disks, mounts, images, n;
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
 * F6's own keys (wl_fscreen.h): Enter opens a disk on the list; a disk
 * opened, none but the common ones.
 */
extern const struct panel_keys	f6_keys_list, f6_keys_open;

#endif
