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
 * wl_f9.h -- F9's device table: one row a PCI function, bridges last,
 * from gpu_scan, GPU_STATUS and NET_STATUS's measurement; the records'
 * table (GPU_ROMS); the scrolled lines they share with the IOMMU's units
 * and the ME's note above them, the table straight under them, its
 * selection and its lines; a row's detail, Enter's: all F9 says of that
 * device, its GPU lines too, and its approvals: a ROM, a NIC's measure,
 * a NIC's approval; with no compositor in them (regress/test_f9_table.c).
 * wl_panel.c reads the box and draws.
 */

#ifndef SWM_WL_F9_H
#define SWM_WL_F9_H

#include "bin/swm-wl/wl_answer.h"	/* ans_pass */
#include "bin/swm-wl/wl_f7.h"		/* F7_SEEN */
#include "bin/swm-wl/wl_fscreen.h"	/* struct panel_keys */
#include "lib/libsession/gpu.h"		/* struct gpu_fn */
#include "lib/libsession/helper.h"	/* struct helper_gpu_status */
#include "lib/libsession/sysfs.h"	/* SYS_USB_PORT */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define F9_DEVS		192	/* rows, bridges among them */
#define F9_GIVEN	12	/* given to's column, as F2's session */

/* A network function's measure. */
#define F9_MEAS_NONE	0
#define F9_MEAS_CAN	1	/* waits for its measure: m starts it */
#define F9_MEAS_RUN	2	/* measuring */
#define F9_MEAS_OK	3	/* measured: its approval waits */

struct f9_dev {
	char		addr[16];
	uint16_t	vendor, device;
	unsigned int	cls;
	int		group;			/* -1: none */
	bool		shared;			/* its group has another row */
	bool		wifi;			/* F5's Wi-Fi card */
	char		drv[24];		/* "" none */
	char		given[HELPER_GPU_USER];	/* "dom0", a VM, "" none */
	char		state[32];
	bool		bridge;		/* a bridge's row: last */
	bool		waits;		/* Enter asks: a row first */
	int		meas;		/* F9_MEAS_* */
	char		meas_w[64];	/* its measure's step, "" none */
	uint32_t	ends;		/* F9_MEAS_OK: sessions it ends */
};

struct f9_table {
	struct f9_dev	d[F9_DEVS];
	int		n, more;	/* rows; functions past F9_DEVS */
	bool		measuring;	/* a NIC's measure runs */
	int		nrec;		/* the records' table's rows */
	int		rlines;		/* its lines (f9_rom_lines) */
};

/*
 * Where F9's scrolled lines are: the first shown, the row selected, one
 * list: the records' rows, then the devices'.  Past the device table's
 * header, the header stays on the first line.
 */
struct f9_view {
	int		top, sel;
	bool		opened;		/* F9 opened: f9_view_filled */
};

/*
 * A row's detail (Enter): its lines, each a status line's label and
 * text (panel_status_in), wrapped to the panel, scrolled from top.
 */
#define F9_DLINES	64
#define F9_DCOLS	256
#define F9_WRAP_INDENT	PANEL_STATUS_IN	/* a line's first cell */
#define F9_WRAP_MIN	8	/* the columns a line has at least */
#define F9_WRAP_MAX	16	/* a line's wrapped lines; ~ past them */
#define F9_DHANG	PANEL_STATUS_COL	/* its text */
#define F9_DMORE	16	/* room for ", and NN more" */

struct f9_detail {
	char		addr[16];	/* the row open; "" the table */
	uint16_t	vendor, device;
	bool		rec;		/* a record's: addr, ids and kind its */
	uint32_t	kind;		/* HELPER_ROM_KIND_*, a record's */
	char		l[F9_DLINES][F9_DCOLS];
	int		n;
	int		top;		/* first screen line shown */
	int		act;		/* F9_ACT_*: what Enter asks */
	bool		ask;		/* asked: y or pw does it */
	int		ask_act;	/* the act asked */
	uint16_t	ask_vendor, ask_device;	/* the card asked */
	struct bus_dev_usb up_dev;	/* the uplink's adapter shown */
	struct bus_dev_usb ask_dev;	/* and asked about */
	struct ans_pass	pw;		/* a ROM approval's */
};

/* What Enter asks on a row's detail, y does. */
#define F9_ACT_NONE	0
#define F9_ACT_ROM	1	/* its ROM waits: GPU_APPROVE */
#define F9_ACT_MEASURE	2	/* not measured: NIC_MEASURE START */
#define F9_ACT_NIC	3	/* measured: NIC_MEASURE APPROVE */
#define F9_ACT_UPLINK	4	/* dev.vm's adapter alone: the consent */
#define F9_ACT_UPLINK_OFF 5	/* the consent stands: taken back */

#define F9_UP		1
#define F9_DOWN		2
#define F9_PGUP		3
#define F9_PGDN		4
#define F9_ENTER	5
#define F9_YES		6	/* y */
#define F9_OTHER	7	/* any other key */
#define F9_BACK		8	/* Backspace */

/* What a key on a row's detail asks of the panel (f9_detail_press). */
#define F9_DK_NONE	0
#define F9_DK_DRAW	1	/* drawn again */
#define F9_DK_REFUSED	2	/* a program's key: approves nothing */
#define F9_DK_APPROVE	3	/* y: sample, confirm, do ask_act */
#define F9_DK_NO	4	/* asked, not y: not approved */

/*
 * The table of gpu_scan's nfn functions by address, and any of GPU_STATUS
 * gs (NULL: not read) the scan missed, each its state from gs: a network
 * function's dev_net_state words, or its measure's in NET_STATUS ns
 * (NULL: not read), a GPU's gpu_hand_label, the others' by driver.  Its
 * group's share and who has it from every function.  Each row its record
 * in GPU_ROMS roms (NULL: not read), the records' table's rows counted;
 * the rows that wait first, the bridges last, kind "bridge".  Past
 * F9_DEVS counted.
 */
void	f9_table_fill(struct f9_table *, const struct gpu_fn *, size_t,
	    const struct helper_gpu_status *, const struct helper_gpu_roms *,
	    const struct helper_net_status *);
/*
 * The records' table of roms (NULL: not read) in t: its lines, a header
 * and a line each record, or why none; line k into raw, each record
 * PANEL_DRILL first.  A record's state its card's row's, or "not in
 * box".
 */
int	f9_rom_lines(const struct helper_gpu_roms *);
void	f9_rom_line(const struct helper_gpu_roms *, const struct f9_table *,
	    int, char *, size_t);
/*
 * The scrolled lines, rows of them shown, part lines above the table:
 * the part's, the records' table its last t->rlines but the line under
 * it, the table's header, its rows, "and N more".  v within the records
 * and the rows, and the lines.
 */
void	f9_view_fix(struct f9_view *, const struct f9_table *, int, int);
/*
 * An F9_* key on v: Up and Down select a row, the lines scrolled to it;
 * Page Up and Down scroll a page, the selection kept in what shows.  1
 * when it moved.
 */
int	f9_view_key(struct f9_view *, const struct f9_table *, int, int,
	    int);
/*
 * t filled: v just opened selects t's first row that waits, as F9 opens
 * on it; any key before it keeps the selection.
 */
void	f9_view_filled(struct f9_view *, const struct f9_table *);
/*
 * Screen line i: the part's line, its index returned, or -1 and
 * the table's line in raw ("" none).
 */
int	f9_view_line(const struct f9_view *, const struct f9_table *, int,
	    int, int, char *, size_t);
/* v's record selected, or -1; its device row selected, or -1. */
int	f9_view_rec(const struct f9_view *, const struct f9_table *);
int	f9_view_dev(const struct f9_view *, const struct f9_table *);
/* Whether lines are past the view, above and below. */
void	f9_view_more(const struct f9_view *, const struct f9_table *, int,
	    int, bool *, bool *);

/* A path set in words: "native context, gfx VM (Venus)", "no path". */
void	f9_paths(char *, size_t, uint8_t);
/*
 * The header's gpus line of GPU_STATUS gs (NULL: not read): the paths a
 * VM can get, or why none; the GPUs past its answer counted.
 */
void	f9_gpus_line(const struct helper_gpu_status *, char *, size_t);
/*
 * Line k of s wrapped at w columns, at spaces (a word longer than w is
 * cut), the first indented two, the rest hang; "" past its last line.
 * At most F9_WRAP_MAX lines, the last ending in ~ when text is left.
 */
void	f9_wrap(const char *, int, int, int, char *, size_t);
/* The lines s takes wrapped at w, as f9_wrap wraps it; F9_WRAP_MAX. */
int	f9_wrap_n(const char *, int, int);

/* Opens t's row sel in d, scrolled to its top; -1 for no row. */
int	f9_detail_open(struct f9_detail *, const struct f9_table *, int);
/* Opens roms's record k in d, scrolled to its top; -1 for none. */
int	f9_detail_rec(struct f9_detail *, const struct helper_gpu_roms *,
	    int);
/*
 * The USB devices on an xHCI the dom0 keeps for its boot keyboard: each
 * one's port, its classes in words and as bits (f7_classes), whether it is
 * let in (authorized); past F9_USBS counted; unread: one may be missed.
 */
#define F9_USBS		16
struct f9_usbs {
	struct {
		char		port[SYS_USB_PORT];
		char		what[F7_CLASSES];
		unsigned char	seen[F7_SEEN];
		bool		in;
	}		u[F9_USBS];
	int		n, more;
	bool		unread;
};
/*
 * Into u, from sysroot, the USB devices under the PCI function addr when
 * GPU_STATUS gs (NULL: not read) has it an xHCI the dom0 keeps; else
 * none, unread.
 */
void	f9_usb_read(struct f9_usbs *, const char *, const char *,
	    const struct helper_gpu_status *);

/*
 * dev.vm's uplink: the monitor's word, m (DEVVM_UPLINK GET), read or not,
 * whether the owner's consent stands and for which adapter, and whether
 * its port is the switch's; and the devices dev.vm has let in, with the
 * one when it is the one (devvm_let_in), the adapter a consent names.
 */
struct f9_uplink {
	bool				read;
	struct helper_devvm_uplink	m;
	size_t				let_in;
	struct bus_dev_usb		one;
};

/*
 * d's lines for its row in t: what it is, its group's functions, who has
 * it; a network function's state and measure, any's in GPU_STATUS gs its
 * role, ATS, row, paths, gate and cycle (F9's GPU part's, moved), its
 * record in roms (NULL: not read); an xHCI's place, and when the dom0's,
 * each device on it in usb (NULL: not read) with what dom0 does with it;
 * when dev.vm's, its uplink up (NULL: not read), Enter its consent or its
 * end; the display GPU's preempt (the panel's, "" none) and gs's hangs.
 * answer: the last answer of this row, or NULL.  "<addr> gone" for a row
 * no longer in t.  A record's: each of its fields, its state and the
 * device it binds in t.
 */
void	f9_detail_fill(struct f9_detail *, const struct f9_table *,
	    const struct helper_gpu_status *, const struct helper_gpu_roms *,
	    const struct f9_usbs *, const struct f9_uplink *, const char *,
	    const char *);
/* d's lines wrapped at the body's w columns. */
int	f9_detail_lines(const struct f9_detail *, int);
/* d's screen line i of rows at w columns. */
void	f9_detail_line(const struct f9_detail *, int, int, int, char *,
	    size_t);
/* An F9_* key on d, rows lines at w columns; 1 when it moved. */
int	f9_detail_key(struct f9_detail *, int, int, int);
/*
 * An F9_* key on d, rows lines at w columns; real: a real keyboard's on
 * an F9 a real keyboard opened and drew.  Enter on a row with an act
 * (F9_ACT_*) asks, a real keyboard's alone; asked, y does it and any
 * other key does not, the question gone either way.  A ROM's approval
 * asks the screen's password instead: each key utf8's into its box (pw),
 * Enter with one typed does it, with none does not; a program's key
 * closes it.  An F9_DK_*.
 */
int	f9_detail_press(struct f9_detail *, int, const char *, size_t, bool,
	    int, int);
/*
 * After F9_DK_APPROVE and a sample of now: whether d's row still has the
 * act asked, the card asked about at its address, and of the uplink the
 * adapter asked about.  Only then does F9 do it.
 */
bool	f9_detail_confirm(const struct f9_detail *);
/*
 * Answer a to d's popup (wl_fscreen.h), may the gate's verdict on its
 * key (panel_may_act): as f9_detail_press's keys, a ROM's password box
 * closed by Esc; a key the gate refuses does nothing.  An F9_DK_*.
 */
int	f9_ask_key(struct f9_detail *, enum panel_answer, const char *,
	    size_t, bool, int, int);
/*
 * NIC_MEASURE's answer rc (privsep_nic_measure: HELPER_NICM_*, -1 none)
 * to act (HELPER_NICM_START or APPROVE) on the card at addr, in F9's
 * words into buf; a refusal by the gate names its first check (gs).
 */
void	f9_meas_answer(char *, size_t, uint32_t, int,
	    const struct helper_gpu_status *, const char *);
/* Whether d's lines are past its view, above and below. */
void	f9_detail_more(const struct f9_detail *, int, int, bool *, bool *);

/*
 * F9's own keys (wl_fscreen.h): on the table, Enter on any row, m on a
 * network card that waits for its measure, d on a record's row; on a
 * device opened, Enter on its act.  The help page's notes: the group types.
 */
extern const struct panel_keys	f9_keys_list, f9_keys_open;
#define F9_S_MEASURE	PANEL_S_OWN(0)	/* the row's act: measure it */
#define F9_S_RECORD	PANEL_S_OWN(1)	/* a record's row: d deletes it */
#define F9_S_APPROVE	PANEL_S_OWN(2)	/* the device's act: approve it */
#define F9_S_UPLINK	PANEL_S_OWN(3)	/* dev.vm's uplink: consent */
#define F9_S_UPLINK_OFF	PANEL_S_OWN(4)	/* and its consent taken back */
/*
 * The keys' state (PANEL_*) of v on t, rows of its lines shown, part
 * lines above the table; of row d opened, rows of its lines at w.
 */
int	f9_view_state(const struct f9_view *, const struct f9_table *, int,
	    int);
int	f9_detail_state(const struct f9_detail *, int, int);
/*
 * Act act's words: the word y confirms it with (ans_f9_ready), and its
 * name, its popup's label and in the log.
 */
const char	*f9_act_confirm(int act);
const char	*f9_act_name(int act);

/* A popup of F9's (wl_fscreen.h), its words in its own buffers. */
#define F9_POP_BODY	5
struct f9_pop {
	char			ask[96];
	char			body[F9_POP_BODY][128];
	char			field[sizeof("World ") + ANS_PASS_LINE];
	struct panel_popup	p;
};

/*
 * p's words for d's question (d->ask_act) on its row in t, gs its ROM's
 * size and source (NULL: not read); its answer the caller's.
 */
void	f9_pop_ask(struct f9_pop *, const struct f9_detail *,
	    const struct f9_table *, const struct helper_gpu_status *);
/* p's words to delete record r; its answer the caller's. */
void	f9_pop_delete(struct f9_pop *, const struct helper_gpu_rom *);
/*
 * Screen line i of the scrolled lines, rows of them, part lines above
 * the table, that has v's selection, or -1 when it does not show.
 */
int	f9_view_sel(const struct f9_view *, const struct f9_table *, int, int);
/* s with every "(...)" and the space before it dropped, into buf. */
void	f9_unparen(char *, size_t, const char *);

/* F9's fixed lines, each a status line (panel_status). */
#define F9_GTYPES	5	/* DMA, DMA-FQ, identity, blocked, other */
/* The cpu's virtualization: "VT-x", "AMD-V", "" none. */
void	f9_cpu_line(char *, size_t, const char *);
/* The IOMMU's kind, "VT-d" or "AMD-Vi" ("" none), and its units. */
void	f9_iommu_line(char *, size_t, const char *, int);
/* n groups, of them those not strict by type (F9_GTYPES, DMA's first). */
void	f9_groups_line(char *, size_t, int, const int [F9_GTYPES]);
/*
 * A unit's line by name (NULL: the header): an AMD-Vi unit's its name, a
 * VT-d unit's its features from cap and ecap.
 */
void	f9_unit_line(char *, size_t, const char *, bool, uint64_t,
	    uint64_t);
/*
 * The ME's or the PSP's note, wrapped between the units and the records:
 * FW_STATUS not read; what answered ("Intel ME", "AMD PSP", NULL none)
 * and its firmware ver.
 */
#define F9_ME_NOTE	256	/* f9_me_note's words, whole */
void	f9_me_note(char *, size_t, bool, const char *, const char *);
/*
 * The approval line, the body's first: answer of tag ("" none), and the
 * first of t that waits, a GPU in gs or a NIC measured, or nothing.
 */
void	f9_appr_line(char *, size_t, const struct f9_table *,
	    const struct helper_gpu_status *, const char *, const char *);

#endif
