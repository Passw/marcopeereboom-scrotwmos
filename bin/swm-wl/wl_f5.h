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
 * wl_f5.h -- F5 network's words (wl_fscreen.h): its keys, its head's
 * status lines, its networks' rows and its popups, from what the net VM
 * and the monitor said (struct f5_view).  No compositor in it
 * (regress/test_fscreen.c renders it as text); wl_panel.c lays it out.
 */

#ifndef SWM_WL_F5_H
#define SWM_WL_F5_H

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libbus/bus_msg.h"		/* struct bus_wifi_net */
#include "lib/libsession/helper.h"	/* struct helper_net_status */
#include "lib/libsession/net_relay.h"	/* struct net_relay */

#include <stdbool.h>
#include <stddef.h>

/* F5's own keys (wl_fscreen.h), by its state: PANEL_S_ROWS, Enter join. */
extern const struct panel_keys	f5_keys;
#define F5_S_SAVED	PANEL_S_OWN(0)	/* the selection saved: d delete */
#define F5_S_CARD	PANEL_S_OWN(1)	/* a Wi-Fi card: u uplink */
#define F5_S_ON		PANEL_S_OWN(2)	/* its radio on: w Wi-Fi off */
#define F5_S_OFF	PANEL_S_OWN(3)	/* its radio asked off: w Wi-Fi on */
#define F5_S_JOIN	PANEL_S_OWN(4)	/* Enter joins the selection */
#define F5_S_DVFIRST	PANEL_S_OWN(5)	/* dev.vm's link first: v last */
#define F5_S_DVLAST	PANEL_S_OWN(6)	/* dev.vm's link last: v first */

/* A WPA2 or WPA3 passphrase's characters, at least. */
#define F5_PASS_MIN	8

/* What F5 shows, as it was said: every line's words come from it. */
struct f5_view {
	const struct net_relay		*r;	/* the net VM's */
	const struct helper_net_status	*s;	/* NET_STATUS's */
	bool				 ok;	/* s answered */
	bool				 wifi_off;	/* asked off */
	int				 mode;	/* the world's BUS_NET_MODE */
	int				 devvm;	/* dev.vm's link: -1 no consent,
						 * else 1 first, 0 last */
	const char			*run;	/* the host's, privsep_run */
};

/* The head's status lines, a label and a value each. */
enum f5_head {
	F5_INTERNET,
	F5_ADDRESS,
	F5_ROUTE,
	F5_DNS,
	F5_WIFI,
	F5_UPLINK,
	F5_DEVVM,
	F5_STANDBY,
	F5_SESSIONS,
	F5_OFFLINE,
	F5_HEADS
};

/*
 * F5's state for its keys (wl_fscreen.h): rows, a network list with a
 * row; join, Enter joins the selected row; saved, the selected row's;
 * card, a Wi-Fi card; off, its radio asked off; scrolls, the top more
 * than the body holds; devvm, dev.vm's link: -1 no consent, 1 first,
 * 0 last.
 */
int	f5_keys_state(bool rows, bool join, bool saved, bool card,
	    bool off, bool scrolls, int devvm);

/*
 * F5's lines, as panel_words numbers them: the head's from 1, a line
 * apart the networks' header and its rows (list), a line apart the last
 * act's result, a line apart the network top's header; 0 for none.
 */
struct f5_layout {
	int	list;
	int	result;
	int	top;
};
/* The lines of nhead head lines; with a list of nnet rows; a result. */
void	f5_layout(struct f5_layout *l, int nhead, bool list, size_t nnet,
	    bool result);
/* The last act's result, msg, as its line. */
void	f5_result(char *raw, size_t len, const char *msg);

/*
 * The head's lines in v, their kinds into kind (F5_HEADS of them): with
 * no answer the Internet alone; Address, Route and DNS with a lease
 * alone; Uplink with a Wi-Fi link or a card held; Standby in the mode
 * both alone; Offline with a session without a network.  How many.
 */
int	f5_heads(const struct f5_view *v, enum f5_head *kind);
/* The head's line of kind into raw. */
void	f5_head_line(char *raw, size_t len, const struct f5_view *v,
	    enum f5_head kind);

/* A network's row: one scanned, one saved, or the last, by name. */
struct f5_net {
	struct bus_wifi_net	net;
	bool			known;	/* saved */
	bool			seen;	/* in a recent scan */
	bool			other;	/* the last row: one named by hand */
};

/* An SSID as F5 shows it: printable ASCII, "?" for any other byte. */
void	f5_ssid(char *s, size_t len, const struct bus_wifi_net *n);
/*
 * The networks' header into raw, its columns' names: with no row,
 * "none" and why; "" with no Wi-Fi card.
 */
void	f5_net_head(char *raw, size_t len, const struct f5_view *v,
	    size_t nnet);
/* Network n's row into raw, under f5_net_head's columns. */
void	f5_net_row(char *raw, size_t len, const struct f5_view *v,
	    const struct f5_net *n);
/* Why a saved network is not seen: its row's signal column. */
const char	*f5_unseen(const struct f5_view *v);
/*
 * What Enter on network n does, its result into msg ("" none): OTHER,
 * the hidden network's name asked; PICK, a saved one in range joined
 * (trunk_wifi_pick), "joining: <name>"; TYPE, another's passphrase
 * asked, a hidden row's name first; NONE, why not: not in range, not
 * WPA2 or WPA3, or "joined: <name>", the link's own.
 */
enum f5_enter { F5_ENTER_NONE, F5_ENTER_OTHER, F5_ENTER_PICK,
	F5_ENTER_TYPE };
enum f5_enter	f5_enter(char *msg, size_t len, const struct f5_view *v,
		    const struct f5_net *n);

/*
 * F5's popups (wl_fscreen.h), their words in their own buffers; each
 * answer the caller's.
 */
struct f5_pop {
	char			ask[96];
	char			body[4][112];
	char			field[160];
	struct panel_popup	p;
};

/* Enter on "Other network": a hidden network's name, typed in clear. */
void	f5_name_box(struct f5_pop *e, const char *typed);
/* A passphrase for network name, ntyped stars of it; WPA3's when sae. */
void	f5_pass_box(struct f5_pop *e, const char *name, bool sae,
	    size_t ntyped);
/* d on saved network name. */
void	f5_delete_box(struct f5_pop *e, const char *name);
/*
 * Whether mode, a BUS_NET_MODE_*, or F5_RADIO_OFF stops the link that
 * carries the Internet now; f5_stop_box asks first when it does.
 */
#define F5_RADIO_OFF	(-1)
bool	f5_stops(const struct f5_view *v, int mode);
void	f5_stop_box(struct f5_pop *e, const struct f5_view *v, int mode);

#endif
