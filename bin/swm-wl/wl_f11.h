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
 * wl_f11.h -- F11, the time travel panel (doc/design-timemachine.md,
 * "The screen"): its state, its lines and its keys, with no compositor in
 * them.  wl_panel.c draws the lines, asks the monitor and gates the keys.
 */

#ifndef SWM_WL_F11_H
#define SWM_WL_F11_H

#include "bin/swm-wl/wl_answer.h"	/* ans_pass */
#include "bin/swm-wl/wl_fscreen.h"	/* panel_keys, panel_popup */
#include "lib/libsession/helper.h"	/* helper_tm_status, HELPER_TM_* */
#include "lib/libsession/net_relay.h"	/* struct net_rate */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <xkbcommon/xkbcommon.h>	/* xkb_keysym_t, XKB_KEY_* */

#define F11_LINES	29	/* the body's, line 0 the keys */
#define F11_DR		3	/* the Disaster recovery row, selectable */
#define F11_FIELD	4	/* the first field, a label and one value */
#define F11_FIELD_END	12	/* the last */
#define F11_ANSWER	13	/* the answer line, under the fields */
#define F11_HEADER	15	/* the list's header, a blank line over it */
#define F11_ROWS	13	/* the list's rows, from F11_LIST */
#define F11_LIST	16
/* The disaster recovery page: its header, its rows to the body's end. */
#define F11_DR_ROWS	(F11_LINES - F11_DR - 1)
#define F11_WIDTH	106	/* PANEL_COLS less the frame */

#define F11_TOP		0
#define F11_PLACE	1	/* the USB disks, to set one up as the place */
#define F11_POINT	2	/* a point's details, Enter's */
#define F11_DRPAGE	3	/* disaster recovery: each image, the phrase */
#define F11_BROWSE	4	/* a mounted point's directories, b's */
#define F11_SEL_DR	(-1)	/* sel on the Disaster recovery row */
/* d's question, F11's own, never sent: o the old points, a all. */
#define F11_ASK_DELETE	100

/* F11's own states (PANEL_S_OWN): the keys that act now. */
#define F11_S_DETAILS	PANEL_S_OWN(0)	/* Enter: a point, DR page */
#define F11_S_MOUNT	PANEL_S_OWN(1)
#define F11_S_UNMOUNT	PANEL_S_OWN(2)
#define F11_S_BROWSE	PANEL_S_OWN(3)
#define F11_S_PLACE	PANEL_S_OWN(4)	/* p: no backup place */
#define F11_S_STOP	PANEL_S_OWN(5)
#define F11_S_START	PANEL_S_OWN(6)
#define F11_S_SHARE	PANEL_S_OWN(7)	/* s to the shared folder */
#define F11_S_HOME	PANEL_S_OWN(8)	/* s back to the home */
#define F11_S_DELETE	PANEL_S_OWN(9)
#define F11_S_TAKE	PANEL_S_OWN(10)
#define F11_S_DIR	PANEL_S_OWN(11)	/* Enter: a folder, browsing */
#define F11_S_UP	PANEL_S_OWN(12)	/* Backspace: up a folder */
#define F11_S_DISK	PANEL_S_OWN(13)	/* Enter: a disk the place */

#define F11_ROWS_NEED	0	/* the browse page is to be asked for */
#define F11_ROWS_OK	1
#define F11_ROWS_BAD	2

struct f11 {
	char			 session[SESSION_NAME_MAX];	/* "" none */
	bool			 share;	/* the share's points, by s */
	struct helper_tm_status	 st;	/* the home's, or the share's */
	/* The world's sessions and images, for disaster recovery. */
	struct helper_disk_status ds;
	bool			 ds_ok;	/* ds is the monitor's answer */
	bool			 ds_bad; /* the monitor did not answer it */
	bool			 ok;	/* st is the monitor's answer */
	bool			 reading; /* st asked anew, not here yet */
	int			 level;	/* F11_TOP, _PLACE, _POINT, ... */
	int			 sel, top;
	uint32_t		 ask;	/* HELPER_TM_*, 0 none */
	uint32_t		 count;	/* DELETE's, as asked */
	uint64_t		 dev;	/* PLACE's, as asked */
	char			 disk[16];	/* its name, as asked */
	time_t			 hour;	/* F11_POINT's, m's and u's point */
	uint32_t		 mount;	/* F11_MOUNT's: OPEN or CLOSE */
	uint32_t		 mounting; /* that, its child not ended */
	uint32_t		 now;	/* F11_NOW's: TAKE or CONSOLIDATE */
	uint32_t		 nowing; /* that, its end not here yet */
	/*
	 * F11_BROWSE's: the point of hour, its path beneath it, its page
	 * from top; the level b came from, Esc's; b on a point not mounted
	 * mounts it first: browse_hour that point until the mount ends, 0
	 * none; F11 left meanwhile (another level, another point's
	 * details), no browse.
	 */
	char			 path[PATH_MAX];
	struct helper_tm_rows	 rows;
	int			 rows_state;	/* F11_ROWS_* */
	int			 rows_off;	/* the page's first row */
	char			 rows_why[HELPER_ERR_MAX + 1];
	int			 browse_from;	/* F11_TOP or F11_POINT */
	time_t			 browse_hour;
	char			 msg[HELPER_ERR_MAX + 32];
	/*
	 * The popup's words, f11_popup's, while a question is up: the
	 * question with a number in it, the body's lines, the caution with
	 * one, the password's field.
	 */
#define F11_POP_ASK	0
#define F11_POP_CAUTION	(PANEL_POPUP_BODY + 1)
#define F11_POP_FIELD	(PANEL_POPUP_BODY + 2)
	char			 pop[F11_POP_FIELD + 1][F11_WIDTH];
	struct ans_pass		 pw;	/* HELPER_TM_ASKS's */
};

/* What a key leaves wl_panel.c to do. */
enum f11_do {
	F11_NONE,	/* nothing: the key is not F11's now */
	F11_DRAW,
	F11_SAMPLE,	/* the other image's state asked for, then drawn */
	F11_SET,	/* privsep_tm_set(session, ask, count, pw), answer */
	F11_MAKE,	/* privsep_tm_place(session, dev, pw), f11_answer */
	F11_MOUNT,	/* privsep_tm_point(session, mount, hour), f11_answer */
	F11_NOW		/* privsep_tm_point(session, now, 0), f11_answer */
};

/* Whether the keyboard may ask or do mode; on no, it may set f->msg. */
typedef bool	f11_gate(struct f11 *, uint32_t mode, void *arg);

void		f11_reset(struct f11 *);
void		f11_sampled(struct f11 *);
void		f11_line(const struct f11 *, time_t now, int idx, char *raw,
		    size_t len);
enum f11_do	f11_press(struct f11 *, xkb_keysym_t sym, const char *utf8,
		    size_t utf8_len, f11_gate *may, void *arg);
bool		f11_back(struct f11 *);
/*
 * F11 on the F screens' helper (wl_fscreen.h): its keys and *state now;
 * the line its selected row is on, -1 none; its question as a popup,
 * false when none is up (p's answer left to the caller).
 */
const struct panel_keys *f11_keys_now(const struct f11 *, int *state);
int		f11_sel_line(const struct f11 *);
bool		f11_popup(struct f11 *, struct panel_popup *);
/* The act's request sent: the password wiped, its last use. */
void		f11_sent(struct f11 *);
/* The popup's answer, F11's key: what the caller does then. */
enum f11_do	f11_pop_answered(struct f11 *, enum panel_answer, const char *,
		    size_t, f11_gate *, void *);
/* The browse page wanted now, and TM_LIST's answer to it. */
bool		f11_wants_list(const struct f11 *);
void		f11_listed(struct f11 *, int rc, const char *err);
/* DISK_STATUS's answer, ok or not: the world's sessions, for DR. */
void		f11_disks(struct f11 *, const struct helper_disk_status *,
		    bool ok);
/*
 * The world can come back on a new box (doc/design-timemachine.md, "F11:
 * disaster recovery"): every image of every session, running or
 * stopped, and the share has a copy on its backup place, and the phrase
 * was shown; *when the oldest of those copies.  false: N/A.
 */
bool		f11_dr_when(const struct helper_disk_status *, time_t *when);
void		f11_answer(struct f11 *, uint32_t mode, int rc,
		    const char *err);

/*
 * F6's words too: MiB as GiB, as MiB under 1 GiB ("-" for none), the
 * backup place's state.
 */
const char	*panel_gib(char *buf, size_t len, long long mib);
/*
 * An image's last backup for F6's column: its age ("3 h ago"), "never"
 * (its session has a place, the image no backup yet), or "NOT enabled".
 */
const char	*panel_copied(char *buf, size_t len, const char *last,
		    int placed, time_t now);
/* KiB a second as words, KiB/s, MiB/s or GiB/s; "-" below 0. */
const char	*panel_rate(char *buf, size_t len, int kib);
/*
 * F5's network top, F6's columns: its header, "last minute" over the
 * graphs; a row, name's role and rates (net_relay_rate), "-" each not
 * known.
 */
#define PANEL_NET_GRAPH_COL	80	/* col 3, 75 of words, 2 */
/*
 * What line idx of F5 is, its top's header at line first and the body's
 * last line last, for nrow rows (each NIC's, then each port's), the
 * table scrolled to row top (panel_net_top): NONE, HEAD, or a ROW (*row
 * its index).  Every row is reached by scrolling, none cut.
 */
#define PANEL_NET_NONE		0
#define PANEL_NET_HEAD		1
#define PANEL_NET_ROW		2
int		 panel_net_at(int idx, int first, int last, int nrow, int top,
		    int *row);
/* top held to the rows: 0 to the last that leaves the body full. */
int		 panel_net_top(int first, int last, int nrow, int top);
void		 panel_net_head(char *raw, size_t len);
void		 panel_net_row(char *raw, size_t len, const char *name,
		    const char *role, const struct net_rate *rt);
/*
 * NIC i of the trunk's n, nic[], its role: the net VM's uplink takes the
 * first wired NIC and the first radio (guest.c, net_links), so another
 * of a kind is NONE.  With a lease (u), the uplink's kind is UPLINK and
 * its standby's (multihome) STANDBY; before one, the NIC the monitor
 * names the uplink, up ("" none), is UPLINK.
 */
#define PANEL_NIC_NONE		0
#define PANEL_NIC_UPLINK	1
#define PANEL_NIC_STANDBY	2
int		 panel_nic_role(const struct helper_net_card *nic, uint32_t n,
		    uint32_t i, const struct bus_net_uplink *u, const char *up);
const char	*panel_nic_role_name(int role);
/* A size in bytes as a person reads it: B, KiB, MiB, GiB or TiB. */
const char	*panel_bytes(char *buf, size_t len, uint64_t b);
/* The backup place's kind, or "Backups NOT enabled"; its state, "" none. */
const char	*panel_place_kind(const struct helper_disk_place *p);
const char	*panel_place_state(const struct helper_disk_place *p);

#endif /* SWM_WL_F11_H */
