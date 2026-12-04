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
 * test_f9_table -- F9's device table (bin/swm-wl/wl_f9.c) on a NUC's
 * functions and its GPU_STATUS, made up here:
 *
 *   rows     one a function by address, those that wait first, bridges
 *            last, kind bridge; F9 opened on the first that waits;
 *            kind by class (wifi the card F5 names), ids, driver, group
 *            ("shared" with another row), given to (cut with ~)
 *   state    a network function's dev_net_state words (in net VM, IOMMU
 *            group shared, measuring); a GPU's label (display, held: not
 *            in table, held: no ROM, ready: graphics); the others' by
 *            driver; no GPU_STATUS, by driver alone
 *   view     the table straight under the part above it; Up and Down
 *            reach every row, the lines scrolled to it, the header
 *            pinned past it; Page Up and Down a page, the selection kept
 *            in the rows shown; clamped to a table and lines that shrank
 *   more     "and N more" only past F9_DEVS, bridges cut first; shared
 *            and given to from every function, not the rows kept
 *   words    labels only, every line within F9's width
 *   detail   Enter's, a row each kind: the display GPU (role, row,
 *            paths, preempt, hangs), a held GPU whose ROM waits (gate,
 *            cycle, record, Enter asks), a NIC in the net VM (its state,
 *            its record), the Wi-Fi card in a shared group (each
 *            function of it), an accel not in the table, any other
 *            (class, driver, given to); a row gone
 *   nav      records then devices one list: Down past a record to
 *            the rows; Enter opens the row selected, Esc leaves the
 *            table's view as it was; Up back to the record, marked; the
 *            detail scrolls, every line reachable
 *   records  a record of a card here on its row; none a device row;
 *            Enter on a record: each field, the device it binds and
 *            its state, or not in box; other ids at an address said; a
 *            row with no GPU_STATUS keeps its record; a GPU the scan missed
 *            a row; the GPUs past GPU_STATUS counted; a group past its
 *            line's room, "and N more"; a line past its wraps, a ~;
 *            the records' table: a header, each record, its ids,
 *            source, day, its card's state or not in box, each a
 *            '>'; no count line
 *   measure  a NIC that waits for its measure: Enter asks, y confirms;
 *            the measure VM given to by its name; each step on its row;
 *            OK: its approval asked, the sessions it ends; FAILED: again
 *   labels   every word F9 says of a GPU that waits or of an answer:
 *            each held reason, each cycle, approve and delete answer,
 *            hang state, gpus line, the question and the keys: no
 *            "the", no "a", no parenthesis, no sentence
 *   gate     a program's y or Enter in a popup does nothing
 */

#include "bin/swm-wl/wl_f9.h"
#include "bin/swm-wl/wl_gate.h"	/* panel_may_act */
#include "lib/libsession/gpu_rom.h"	/* GPU_ROM_* */
#include "lib/libsession/mon_nicm.h"	/* mon_nicm_words */
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */
#include "regress/tally.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIDTH	106	/* PANEL_COLS less the frame */
#define RAW	256

/* A NUC: Wi-Fi in group 7 with the USB controller, a NIC plugged in. */
static const struct {
	const char	*addr;
	unsigned int	 vendor, device, cls;
	int		 group;
	const char	*drv;
} nuc[] = {
	{ "0000:59:00.0", 0x8086, 0x15f3, 0x020000, 14, "vfio-pci" },
	{ "0000:00:00.0", 0x8086, 0x7d14, 0x060000, 1, "" },
	{ "0000:00:02.0", 0x8086, 0x7d55, 0x030000, 0, "i915" },
	{ "0000:00:07.0", 0x8086, 0x7ec4, 0x060400, 3, "pcieport" },
	{ "0000:00:0b.0", 0x8086, 0x7d1d, 0x120000, 2, "pci-stub" },
	{ "0000:00:0d.2", 0x8086, 0x7ec2, 0x0c0340, 4, "thunderbolt" },
	{ "0000:00:14.0", 0x8086, 0x7e7d, 0x0c0330, 7, "xhci_hcd" },
	{ "0000:00:14.2", 0x8086, 0x7e7f, 0x050000, 7, "" },
	{ "0000:00:14.3", 0x8086, 0x7e40, 0x028000, 7, "" },
	{ "0000:00:15.0", 0x8086, 0x7e78, 0x0c8000, 10, "intel-lpss" },
	{ "0000:00:16.0", 0x8086, 0x7e70, 0x078000, 11, "mei_me" },
	{ "0000:00:1c.0", 0x8086, 0x7e38, 0x060400, 8, "pcieport" },
	{ "0000:00:1f.0", 0x8086, 0x7e02, 0x060100, 9, "" },
	{ "0000:00:1f.3", 0x8086, 0x7e28, 0x040300, 12, "" },
	{ "0000:01:00.0", 0x144d, 0xa80a, 0x010802, 15, "nvme" },
	{ "0000:58:00.0", 0x8086, 0x125c, 0x020000, 13, "pci-stub" },
};
#define NUC	(sizeof(nuc) / sizeof(nuc[0]))
#define ROWS	12	/* the NUC's functions not bridges; 4 bridges */

static struct gpu_fn		fn[F9_DEVS + 8];
static struct helper_gpu_status	gs;
static struct f9_table		t;

static void
nuc_fill(void)
{
	size_t	i;

	memset(fn, 0, sizeof(fn));
	for (i = 0; i < NUC; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr), "%s",
		    nuc[i].addr);
		fn[i].vendor = nuc[i].vendor;
		fn[i].device = nuc[i].device;
		fn[i].cls = nuc[i].cls;
		fn[i].cls_ok = 1;
		fn[i].group = nuc[i].group;
		(void)snprintf(fn[i].drv, sizeof(fn[i].drv), "%s", nuc[i].drv);
	}
}

static struct helper_gpu *
gs_add(const char *addr, uint8_t cls, uint8_t where, uint8_t net)
{
	struct helper_gpu	*h = &gs.g[gs.n++];
	size_t			 p;

	memset(h, 0, sizeof(*h));
	(void)snprintf(h->addr, sizeof(h->addr), "%s", addr);
	h->cls = cls;
	h->where = where;
	h->net = net;
	h->first = GPU_GATE_NOT_RUN;
	for (p = 0; p < HELPER_GPU_PATHS; p++)
		h->row[p] = GPU_ROW_NONE;
	return (h);
}

/*
 * The NUC's GPU_STATUS: its GPUs, the NIC in the trunk, the Wi-Fi card
 * F5 names, the plugged NIC measured now.
 */
static void
nuc_status(void)
{
	struct helper_gpu	*h;

	memset(&gs, 0, sizeof(gs));
	gs.box = GPU_BOX_READ;
	(void)gs_add("0000:00:02.0", GPU_CLASS_DISPLAY, GPU_DISPLAY, 0);
	h = gs_add("0000:00:0b.0", GPU_CLASS_ACCEL, GPU_ONBOARD, 0);
	h->held = 1;
	h = gs_add("0000:00:14.3", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_GROUP);
	h->wifi = 1;
	h = gs_add("0000:58:00.0", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_MEASURING);
	h->held = 1;
	h = gs_add("0000:59:00.0", GPU_CLASS_NETWORK, GPU_NET,
	    HELPER_NET_UPLINK_HELD);
	h->held = 1;
	h->hand = GPU_HAND_IN_USE;
	(void)snprintf(h->user, sizeof(h->user), "%s", NET_TRUNK_NAME);
}

/* The row at addr, or NULL. */
static const struct f9_dev *
row(const char *addr)
{
	int	i;

	for (i = 0; i < t.n; i++)
		if (strcmp(t.d[i].addr, addr) == 0)
			return (&t.d[i]);
	return (NULL);
}

/*
 * A tower: an NVIDIA card, its audio, held; a bridge in its group; the
 * GPU held for its ROM, no record.
 */
static const struct {
	const char	*addr;
	unsigned int	 vendor, device, cls;
	int		 group;
	const char	*drv;
} tower[] = {
	{ "0000:00:01.0", 0x8086, 0x7e4d, 0x060400, 1, "pcieport" },
	{ "0000:01:00.0", 0x10de, 0x2684, 0x030000, 1, "vfio-pci" },
	{ "0000:01:00.1", 0x10de, 0x22ba, 0x040300, 1, "vfio-pci" },
};
#define TOWER	(sizeof(tower) / sizeof(tower[0]))

static struct f9_detail		d;
static struct helper_gpu_roms	roms;

/* The first row of gpu_rows of vendor at where, allowed, with path. */
static uint16_t
row_of(uint16_t vendor, uint8_t where, uint8_t path)
{
	size_t	i;

	for (i = 0; i < gpu_nrows; i++)
		if (gpu_rows[i].vendor == vendor &&
		    gpu_rows[i].where == where &&
		    gpu_rows[i].state == GPU_ALLOWED &&
		    (gpu_rows[i].paths & path))
			return ((uint16_t)i);
	return (GPU_ROW_NONE);
}

static void
tower_fill(void)
{
	struct helper_gpu	*h;
	size_t			 i;

	memset(fn, 0, sizeof(fn));
	for (i = 0; i < TOWER; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr), "%s",
		    tower[i].addr);
		fn[i].vendor = tower[i].vendor;
		fn[i].device = tower[i].device;
		fn[i].cls = tower[i].cls;
		fn[i].cls_ok = 1;
		fn[i].group = tower[i].group;
		(void)snprintf(fn[i].drv, sizeof(fn[i].drv), "%s",
		    tower[i].drv);
	}
	memset(&gs, 0, sizeof(gs));
	gs.box = GPU_BOX_READ;
	h = gs_add("0000:01:00.0", GPU_CLASS_DISPLAY, GPU_SECOND, 0);
	h->vendor = 0x10de;
	h->device = 0x2684;
	(void)snprintf(h->drv, sizeof(h->drv), "vfio-pci");
	h->held = 1;
	h->first = 0;
	h->paths = GPU_VFIO;
	h->row[2] = row_of(PCI_VENDOR_NVIDIA, GPU_SECOND, GPU_VFIO);
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	h->rom_src = GPU_ROM_SRC_CARD;
	h->rom_kib = 62;
	h->bar_kib = 1024;
	(void)snprintf(h->user, sizeof(h->user), "gpu-vm");
	f9_table_fill(&t, fn, TOWER, &gs, &roms, NULL);
}

static void	dfoot(int, char *, size_t);

/* A GPU's model line, as its detail says its row's words. */
static void
model_line(char *raw, size_t len, const char *gpu)
{
	char	w[RAW - 16];

	f9_unparen(w, sizeof(w), gpu);
	(void)panel_status(raw, len, "model", w);
}

/* d opened on addr in t, filled; its lines told. */
static bool
open_at(const char *addr, const char *preempt, const char *answer)
{
	char	raw[RAW];
	int	i, n;

	for (i = 0; i < t.n && strcmp(t.d[i].addr, addr) != 0; i++)
		;
	if (f9_detail_open(&d, &t, i) != 0)
		return (false);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, preempt, answer);
	n = f9_detail_lines(&d, WIDTH);
	tally_detail("%s, %d lines:", addr, n);
	for (i = -1; i < n; i++) {
		if (i == -1)
			dfoot(n, raw, sizeof(raw));
		else
			f9_detail_line(&d, WIDTH, n, i, raw, sizeof(raw));
		tally_detail("%s", raw);
	}
	return (true);
}

/* Record k of roms opened in d, filled and said. */
static bool
rec_open(int k)
{
	char	raw[RAW];
	int	i, n;

	if (f9_detail_rec(&d, &roms, k) != 0)
		return (false);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	n = f9_detail_lines(&d, WIDTH);
	tally_detail("record %d, %d lines:", k, n);
	for (i = -1; i < n; i++) {
		if (i == -1)
			dfoot(n, raw, sizeof(raw));
		else
			f9_detail_line(&d, WIDTH, n, i, raw, sizeof(raw));
		tally_detail("%s", raw);
	}
	return (true);
}

/*
 * p's body is want, NULL ended, nothing after it, and no CAUTION: the
 * facts as "Label: value", no prose.
 */
static bool
pop_is(const struct f9_pop *p, const char *const *want)
{
	int	i;

	for (i = 0; want[i] != NULL; i++)
		if (i >= PANEL_POPUP_BODY || p->p.body[i] == NULL ||
		    strcmp(p->p.body[i], want[i]) != 0)
			return (false);
	return ((i >= PANEL_POPUP_BODY || p->p.body[i] == NULL) &&
	    p->p.caution == NULL);
}

/* d's question's popup (d.ask_act) is ask, its body want. */
static bool
ask_pop_is(const char *ask, const char *const *want)
{
	struct f9_pop	p;

	f9_pop_ask(&p, &d, &t, &gs);
	return (strcmp(p.p.ask, ask) == 0 && pop_is(&p, want));
}

/*
 * d's popups on a NIC record and a ROM record: the NIC's says the net
 * VM restarts, the ROM's the question alone.
 */
static bool
delete_pops_ok(void)
{
	struct helper_gpu_rom	r;
	struct f9_pop		p;
	bool			ok;

	memset(&r, 0, sizeof(r));
	(void)snprintf(r.addr, sizeof(r.addr), "0000:00:14.3");
	r.kind = HELPER_ROM_KIND_NIC;
	f9_pop_delete(&p, &r);
	ok = strcmp(p.p.ask, "Delete the NIC record of 0000:00:14.3?") == 0 &&
	    strcmp(p.p.label, "delete") == 0 &&
	    pop_is(&p, (const char *[]){ "Net VM: restarts", NULL });
	r.kind = HELPER_ROM_KIND_ROM;
	f9_pop_delete(&p, &r);
	return (ok &&
	    strcmp(p.p.ask, "Delete the ROM record of 0000:00:14.3?") == 0 &&
	    pop_is(&p, (const char *[]){ NULL }));
}

/*
 * d's foot at rows: its question while one is asked, the popup's words
 * (its field after them), else the keys line F9 draws under it.
 */
static void
dfoot(int rows, char *raw, size_t len)
{
	struct f9_pop	p;
	int		first = 0;

	if (d.ask) {
		f9_pop_ask(&p, &d, &t, &gs);
		(void)snprintf(raw, len, "%s%s%s", p.p.ask, p.p.field != NULL ?
		    "   " : "", p.p.field != NULL ? p.p.field : "");
	} else
		(void)panel_keys_line(raw, len, &f9_keys_open,
		    f9_detail_state(&d, WIDTH, rows), WIDTH, &first);
}

/* d's screen line i of rows is want; its foot at -1. */
static bool
dline_is(int rows, int i, const char *want)
{
	char	raw[RAW];

	if (i == -1)
		dfoot(rows, raw, sizeof(raw));
	else
		f9_detail_line(&d, WIDTH, rows, i, raw, sizeof(raw));
	if (strcmp(raw, want) == 0 && strlen(raw) <= WIDTH)
		return (true);
	tally_detail("detail %d: \"%s\"", i, raw);
	tally_detail("    want: \"%s\"", want);
	return (false);
}

/* d's lines, all of them shown, are want, NULL ended; its foot foot. */
static bool
detail_is(const char *foot, const char *const *want)
{
	bool	ok;
	int	i, n = f9_detail_lines(&d, WIDTH);

	ok = dline_is(n, -1, foot);
	for (i = 0; want[i] != NULL; i++)
		ok = dline_is(n, i, want[i]) && ok;
	if (i != n) {
		tally_detail("%d lines, want %d", n, i);
		ok = false;
	}
	return (ok);
}

/* Scrolled line i of rows, part lines above, is the table's want. */
static bool
line_is(const struct f9_view *v, int rows, int part, int i,
    const char *want)
{
	char	raw[RAW];

	if (f9_view_line(v, &t, rows, part, i, raw, sizeof(raw)) == -1 &&
	    strcmp(raw, want) == 0 && strlen(raw) <= WIDTH)
		return (true);
	tally_detail("line %d: \"%s\"", i, raw);
	tally_detail("   want: \"%s\"", want);
	return (false);
}

/* Screen line i of rows, part lines above, that has the selection. */
static int
sel_line(const struct f9_view *v, int rows, int part)
{
	return (f9_view_sel(v, &t, rows, part));
}

static void	detail_tests(void);
static void	record_tests(void);
static void	rom_add(const char *, uint16_t, uint16_t, uint32_t);
static void	measure_tests(void);
static void	words_tests(void);
static void	gate_tests(void);
static void	usb_tests(void);

int
main(void)
{
	struct f9_view	 v;
	const char	*hd = "  device        kind         ids        driver"
			    "         group       given to      state";
	char		 raw[RAW];
	bool		 ok, above, below;
	int		 i, k, rows;

	tally_plan(41);
	nuc_fill();
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	memset(&v, 0, sizeof(v));
	f9_view_fix(&v, &t, 40, 0);
	for (i = 0; i < 40; i++) {
		(void)f9_view_line(&v, &t, 40, 0, i, raw, sizeof(raw));
		if (raw[0] != '\0')
			tally_detail("%s", raw);
	}

	ok = t.n == ROWS + 4 && t.more == 0 &&
	    line_is(&v, 40, 0, 0, hd) &&
	    line_is(&v, 40, 0, 1, "> 0000:00:02.0  gpu          "
	    "8086:7d55  i915           0           dom0          display") &&
	    line_is(&v, 40, 0, ROWS + 1, "> 0000:00:00.0  bridge       "
	    "8086:7d14  -              1           -             no driver") &&
	    line_is(&v, 40, 0, ROWS + 2, "> 0000:00:07.0  bridge       "
	    "8086:7ec4  pcieport       3           dom0          in use") &&
	    line_is(&v, 40, 0, ROWS + 4, "> 0000:00:1f.0  bridge       "
	    "8086:7e02  -              9           -             no driver") &&
	    line_is(&v, 40, 0, ROWS + 5, "");
	tally_check(ok, "rows: by address, bridges rows last, kind bridge");

	ok = line_is(&v, 40, 0, 3, "> 0000:00:0d.2  thunderbolt  "
	    "8086:7ec2  thunderbolt    4           dom0          in use") &&
	    line_is(&v, 40, 0, 7, "> 0000:00:15.0  serial       "
	    "8086:7e78  intel-lpss     10          dom0          in use") &&
	    line_is(&v, 40, 0, 8, "> 0000:00:16.0  mei          "
	    "8086:7e70  mei_me         11          dom0          in use") &&
	    line_is(&v, 40, 0, 9, "> 0000:00:1f.3  audio        "
	    "8086:7e28  -              12          -             no driver") &&
	    line_is(&v, 40, 0, 10, "> 0000:01:00.0  nvme         "
	    "144d:a80a  nvme           15          dom0          in use");
	tally_check(ok, "kind by class: thunderbolt, serial, mei, audio, nvme");

	ok = line_is(&v, 40, 0, 4, "> 0000:00:14.0  usb          "
	    "8086:7e7d  xhci_hcd       7 shared    dom0          in use") &&
	    line_is(&v, 40, 0, 5, "> 0000:00:14.2  ram          "
	    "8086:7e7f  -              7 shared    -             no driver") &&
	    line_is(&v, 40, 0, 6, "> 0000:00:14.3  wifi         "
	    "8086:7e40  -              7 shared    -             "
	    "IOMMU group shared");
	tally_check(ok, "group 7: Wi-Fi shares with USB, each row says "
	    "shared; Wi-Fi's kind F5's card, its reason dev_net_why's");

	ok = line_is(&v, 40, 0, 11, "> 0000:58:00.0  wired        "
	    "8086:125c  pci-stub       13          measure VM    measuring") &&
	    line_is(&v, 40, 0, 12, "> 0000:59:00.0  wired        "
	    "8086:15f3  vfio-pci       14          net VM        in net VM") &&
	    t.measuring;
	tally_check(ok, "NICs: approved one in net VM, plugged one measuring "
	    "in its scratch VM");

	/* A GPU's labels, gpu_hand_label's, short. */
	ok = line_is(&v, 40, 0, 2, "> 0000:00:0b.0  accel        "
	    "8086:7d1d  pci-stub       2           -             "
	    "held: not in table");
	gs.g[1].row[2] = 0;	/* a VFIO row: gpu_rows[0] */
	gs.g[1].first = 0;
	gs.g[1].hand = GPU_HAND_HELD;
	gs.g[1].hand_why = GPU_HELD_NO_RECORD;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	(void)snprintf(raw, sizeof(raw), "%s", row("0000:00:0b.0")->state);
	tally_detail("held for its ROM: %s", raw);
	ok = ok && (strcmp(raw, "held: no ROM record") == 0 ||
	    strncmp(raw, "held: row ", 10) == 0);
	gs.g[1].hand = GPU_HAND_READY;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	tally_detail("ready: %s", row("0000:00:0b.0")->state);
	ok = ok && (strcmp(row("0000:00:0b.0")->state, "ready: graphics") ==
	    0 || strncmp(row("0000:00:0b.0")->state, "held: row ", 10) == 0);
	gs.g[1].held = 0;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	ok = ok && strcmp(row("0000:00:0b.0")->state, "released") == 0;
	gs.g[1].held = 1;
	gs.g[1].hand = GPU_HAND_IN_USE;
	(void)snprintf(gs.g[1].user, sizeof(gs.g[1].user),
	    "accel-batch-long");
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	(void)f9_view_line(&v, &t, 40, 0, 2, raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = ok && strstr(raw, "  accel-batch~  ") != NULL;
	f9_table_fill(&t, fn, NUC, NULL, &roms, NULL);
	ok = ok && strcmp(row("0000:00:02.0")->state, "in use") == 0 &&
	    strcmp(row("0000:00:0b.0")->state, "held") == 0 &&
	    strcmp(row("0000:00:14.3")->state, "no driver") == 0 &&
	    strcmp(row("0000:59:00.0")->state, "held") == 0 &&
	    row("0000:59:00.0")->given[0] == '\0' && !t.measuring;
	tally_check(ok, "state: a GPU's labels, given to cut with ~; no "
	    "GPU_STATUS, by driver alone");

	/*
	 * 20 lines, a part of 30 above: the table straight under it, no
	 * gap; Down reaches every row, the lines scrolled to it.
	 */
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	memset(&v, 0, sizeof(v));
	rows = 20;
	f9_view_fix(&v, &t, rows, 30);
	ok = f9_view_line(&v, &t, rows, 30, 0, raw, sizeof(raw)) == 0 &&
	    f9_view_line(&v, &t, rows, 30, 19, raw, sizeof(raw)) == 19;
	v.top = 25;
	ok = ok && f9_view_line(&v, &t, rows, 30, 4, raw, sizeof(raw)) ==
	    29 && line_is(&v, rows, 30, 5, hd) &&
	    line_is(&v, rows, 30, 6, "> 0000:00:02.0  gpu          "
	    "8086:7d55  i915           0           dom0          display");
	v.top = 0;
	for (k = 0; k < ROWS + 6; k++)
		(void)f9_view_key(&v, &t, rows, 30, F9_DOWN);
	ok = ok && v.sel == ROWS + 3 && v.top == 30 + 1 + ROWS + 4 - rows &&
	    line_is(&v, rows, 30, 19, "> 0000:00:1f.0  bridge       "
	    "8086:7e02  -              9           -             no driver") &&
	    line_is(&v, rows, 30, 3, hd);
	for (k = 0; k < ROWS + 6; k++)
		(void)f9_view_key(&v, &t, rows, 30, F9_UP);
	ok = ok && v.sel == 0 && v.top == 27 && sel_line(&v, rows, 30) == 4 &&
	    f9_view_key(&v, &t, rows, 30, F9_UP) == 0;
	tally_check(ok, "view: table straight under part, Up and Down reach "
	    "every row, bridges too");

	/* 10 lines: past the header, it stays on the first line. */
	memset(&v, 0, sizeof(v));
	for (k = 0; k < ROWS + 6; k++)
		(void)f9_view_key(&v, &t, 10, 30, F9_DOWN);
	ok = v.top == 30 + 1 + ROWS + 4 - 10 && line_is(&v, 10, 30, 0, hd) &&
	    sel_line(&v, 10, 30) == 9;
	for (k = 0; k < 9; k++)
		(void)f9_view_key(&v, &t, 10, 30, F9_UP);
	ok = ok && v.sel == ROWS + 3 - 9 && line_is(&v, 10, 30, 0, hd) &&
	    sel_line(&v, 10, 30) == 1;
	f9_view_more(&v, &t, 10, 30, &above, &below);
	ok = ok && above && below;
	tally_check(ok, "view: header pinned past it, selection under it");

	/* Page Up and Down: a page, the selection kept in what shows. */
	memset(&v, 0, sizeof(v));
	ok = f9_view_key(&v, &t, rows, 30, F9_PGDN) == 1 && v.top == 18 &&
	    v.sel == 0;
	(void)f9_view_key(&v, &t, rows, 30, F9_PGDN);
	ok = ok && v.top == 30 + 1 + ROWS + 4 - rows && v.sel == 0;
	(void)f9_view_key(&v, &t, rows, 30, F9_DOWN);
	ok = ok && v.sel == 1;
	(void)f9_view_key(&v, &t, rows, 30, F9_PGUP);
	(void)f9_view_key(&v, &t, rows, 30, F9_PGUP);
	ok = ok && v.top == 0 && v.sel == 1;
	v.top = 30 + 1 + ROWS + 4 - 10;
	v.sel = 0;
	(void)f9_view_key(&v, &t, 10, 30, F9_PGDN);
	ok = ok && v.sel == ROWS + 4 - 9 && sel_line(&v, 10, 30) == 1;
	tally_check(ok, "view: Page Up and Down scroll a page, selection "
	    "kept in rows shown");

	/* A table that shrank, lines that shrank: the selection kept in. */
	v.sel = ROWS - 1;
	f9_table_fill(&t, fn, 5, NULL, &roms, NULL);
	f9_view_fix(&v, &t, rows, 30);
	ok = t.n == 5 && v.sel == 4 && v.top <= 30 + 1 + 5 - rows + 20;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	v.top = 40;
	f9_view_fix(&v, &t, 40, 0);
	ok = ok && v.top == 0;
	tally_check(ok, "view: the selection clamped to a table and to lines "
	    "that shrank");

	/* Every row reachable whatever the lines; the marks of more. */
	for (ok = true, rows = 4; rows < 40; rows++) {
		memset(&v, 0, sizeof(v));
		for (k = 0; k < t.n; k++)
			(void)f9_view_key(&v, &t, rows, 12, F9_DOWN);
		f9_view_more(&v, &t, rows, 12, &above, &below);
		/* 29 lines: the part's 12, the header, 16 rows. */
		ok = ok && v.sel == t.n - 1 && above == (rows < 29) &&
		    !below && sel_line(&v, rows, 12) ==
		    (rows < 29 ? rows : 29) - 1;
		for (k = 0; k < t.n; k++)
			(void)f9_view_key(&v, &t, rows, 12, F9_UP);
		ok = ok && v.sel == 0 && sel_line(&v, rows, 12) >= 0;
	}
	tally_check(ok, "view: first and last row selected and drawn from 4 "
	    "lines to 39");

	/*
	 * Past F9_DEVS: the bridges last, cut first; 0000:01:00.0, kept,
	 * shares group 7 with 0000:c6:00.0, cut, which a VM has.
	 */
	memset(fn, 0, sizeof(fn));
	for (i = 0; i < F9_DEVS + 8; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr),
		    "0000:%02x:00.0", F9_DEVS + 8 - i);
		fn[i].cls = i < 2 ? 0x060400 : 0x0c0330;
		fn[i].group = 300 + i;
		(void)snprintf(fn[i].drv, sizeof(fn[i].drv), "xhci_hcd");
	}
	fn[2].group = fn[F9_DEVS + 7].group = 7;
	memset(&gs, 0, sizeof(gs));
	gs_add(fn[2].addr, GPU_CLASS_DISPLAY, GPU_SECOND, 0)->hand =
	    GPU_HAND_IN_USE;
	(void)snprintf(gs.g[0].user, sizeof(gs.g[0].user), "vm1");
	f9_table_fill(&t, fn, F9_DEVS + 8, &gs, &roms, NULL);
	memset(&v, 0, sizeof(v));
	for (k = 0; k < F9_DEVS; k++)
		(void)f9_view_key(&v, &t, 20, 0, F9_DOWN);
	ok = t.n == F9_DEVS && t.more == 8 &&
	    strcmp(t.d[0].addr, "0000:01:00.0") == 0 && t.d[0].shared &&
	    strcmp(t.d[0].given, "vm1") == 0 && !t.d[1].shared &&
	    !t.d[F9_DEVS - 1].bridge && line_is(&v, 20, 0, 19, "  and 8 more");
	f9_table_fill(&t, fn, 0, NULL, &roms, NULL);
	f9_view_fix(&v, &t, 20, 0);
	ok = ok && line_is(&v, 20, 0, 1, "  no devices") && v.sel == 0;
	tally_check(ok, "more only past F9_DEVS, bridges cut first; shared, "
	    "given to from every function; none: no devices");

	nuc_fill();
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	memset(&v, 0, sizeof(v));
	for (ok = true, i = 0; i < 40; i++) {
		(void)f9_view_line(&v, &t, 40, 0, i, raw, sizeof(raw));
		ok = ok && strstr(raw, " the ") == NULL &&
		    strstr(raw, " a ") == NULL && strlen(raw) <= WIDTH;
	}
	tally_check(ok, "words: labels only, within %d columns", WIDTH);

	detail_tests();
	record_tests();
	measure_tests();
	words_tests();
	gate_tests();
	usb_tests();
	return (tally_done());
}

/* Whether a line of d, all its lines shown, is want. */
static bool
detail_has(const char *want)
{
	char	raw[RAW];
	int	i, n = f9_detail_lines(&d, WIDTH);

	for (i = 0; i < n; i++) {
		f9_detail_line(&d, WIDTH, n, i, raw, sizeof(raw));
		if (strcmp(raw, want) == 0)
			return (true);
	}
	tally_detail("no line \"%s\" in:", want);
	for (i = 0; i < n; i++) {
		f9_detail_line(&d, WIDTH, n, i, raw, sizeof(raw));
		tally_detail("%s", raw);
	}
	return (false);
}

/* u's next device: port, classes as words, its class codes, let in. */
static void
usb_add(struct f9_usbs *u, const char *port, const char *what,
    unsigned int c0, unsigned int c1, bool in)
{
	(void)snprintf(u->u[u->n].port, sizeof(u->u[u->n].port), "%s", port);
	(void)snprintf(u->u[u->n].what, sizeof(u->u[u->n].what), "%s", what);
	memset(u->u[u->n].seen, 0, sizeof(u->u[u->n].seen));
	F7_SET(u->u[u->n].seen, c0);
	F7_SET(u->u[u->n].seen, c1);
	u->u[u->n].in = in;
	u->n++;
}

static char	root[200];	/* usb_tree's sysfs root */

/*
 * A sysfs root with the NUC's xHCI at 0000:00:14.0 and a keyboard on it,
 * let in (bus/pci and bus/usb links into devices, as sysfs has them).
 * 0, or -1.
 */
static int
usb_tree(void)
{
	const char	*tmp = getenv("TMPDIR");
	char		 cmd[1024];

	(void)snprintf(root, sizeof(root), "%s/test_f9_table.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(root) == NULL)
		return (-1);
	(void)snprintf(cmd, sizeof(cmd), "cd '%s' && "
	    "d=devices/pci0000:00/0000:00:14.0 && "
	    "mkdir -p $d/usb1/1-2 bus/pci/devices bus/usb/devices && "
	    "echo 1 > $d/usb1/1-2/authorized && "
	    "echo 03 > $d/usb1/1-2/bDeviceClass && "
	    "ln -s ../../../$d bus/pci/devices/0000:00:14.0 && "
	    "ln -s ../../../$d/usb1 bus/usb/devices/usb1 && "
	    "ln -s ../../../$d/usb1/1-2 bus/usb/devices/1-2", root);
	return (system(cmd) == 0 ? 0 : -1);
}

static void
usb_tree_rm(void)
{
	char	cmd[sizeof(root) + 16];

	(void)snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", root);
	(void)system(cmd);
}

/*
 * A dev.vm xHCI's uplink (h dev.vm's, u its devices): not read; off, the
 * one device let in its adapter, Enter its consent under the password;
 * more than one, none to give; on, Enter its end; waiting for its adapter.
 */
static void
uplink_tests(struct helper_gpu *h, const struct f9_usbs *u)
{
	struct f9_uplink	up;
	struct f9_pop		p;
	bool			ok;

	h->usb = HELPER_USB_DEVVM;
	f9_detail_fill(&d, &t, &gs, &roms, u, NULL, NULL, NULL);
	ok = detail_has("  uplink          not read") && d.act == F9_ACT_NONE;
	memset(&up, 0, sizeof(up));
	up.read = true;
	up.let_in = 1;
	(void)strlcpy(up.one.attr[BUS_DEV_VENDOR], "0bda",
	    sizeof(up.one.attr[0]));
	(void)strlcpy(up.one.attr[BUS_DEV_PRODUCT], "8153",
	    sizeof(up.one.attr[0]));
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  uplink          off") &&
	    detail_has("  adapter         0bda:8153") &&
	    d.act == F9_ACT_UPLINK &&
	    (f9_detail_state(&d, 80, 40) & F9_S_UPLINK) != 0;
	ok = ok && f9_detail_press(&d, F9_ENTER, NULL, 0, true, 80, 40) ==
	    F9_DK_DRAW && d.ask && f9_detail_press(&d, F9_OTHER, "x", 1, true,
	    80, 40) == F9_DK_DRAW && f9_detail_press(&d, F9_ENTER, NULL, 0,
	    true, 80, 40) == F9_DK_APPROVE && f9_detail_confirm(&d);
	d.ask = true;
	f9_pop_ask(&p, &d, &t, &gs);
	ok = ok && strcmp(p.ask, "Use adapter 0bda:8153 in dev.vm as the "
	    "uplink?") == 0 &&
	    p.p.field != NULL && strncmp(p.field, "World password:", 15) == 0;
	d.ask = false;
	ok = ok && f9_detail_press(&d, F9_ENTER, NULL, 0, true, 80, 40) ==
	    F9_DK_DRAW && d.ask;
	(void)strlcpy(up.one.attr[BUS_DEV_PRODUCT], "8152",
	    sizeof(up.one.attr[0]));
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && !d.ask && !f9_detail_confirm(&d);
	(void)strlcpy(up.one.attr[BUS_DEV_PRODUCT], "8153",
	    sizeof(up.one.attr[0]));
	up.let_in = 2;
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  adapter         2 devices let in") &&
	    d.act == F9_ACT_NONE;
	up.let_in = 0;
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  adapter         not let in");
	up.let_in = 1;
	up.m.consent = up.m.open = 1;
	up.m.dev = up.one;
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  uplink          on") &&
	    detail_has("  adapter         0bda:8153") &&
	    d.act == F9_ACT_UPLINK_OFF &&
	    (f9_detail_state(&d, 80, 40) & F9_S_UPLINK_OFF) != 0;
	up.m.open = 0;
	up.let_in = 0;
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  uplink          waits: adapter not let in");
	up.let_in = 2;
	f9_detail_fill(&d, &t, &gs, &roms, u, &up, NULL, NULL);
	ok = ok && detail_has("  uplink          waits: other devices let in");
	tally_check(ok, "dev.vm's xHCI: its uplink not read, off with its "
	    "adapter the one let in and Enter its consent under a password, "
	    "the question gone when another adapter shows, none with two or "
	    "none, on and Enter its end, waiting and why");
}

/*
 * The NUC's xHCI: kept by a device at boot, each device on it with what the
 * dom0 does with it; once dev.vm's, its uplink.
 */
static void
usb_tests(void)
{
	struct f9_usbs		 u;
	struct helper_gpu	*h;
	bool			 ok;
	int			 i;

	nuc_fill();
	nuc_status();
	h = gs_add("0000:00:14.0", GPU_CLASS_SERIAL, GPU_USB, 0);
	h->usb = HELPER_USB_BOOT;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	memset(&u, 0, sizeof(u));
	usb_add(&u, "1-2", "human interface", 0x03, 0xff, true);
	usb_add(&u, "1-3", "wireless", 0xe0, 0xe0, false);
	usb_add(&u, "1-4", "video, audio", 0x0e, 0x01, false);
	usb_add(&u, "1-5", "mass storage", 0x08, 0x08, true);
	usb_add(&u, "1-6", "human interface", 0x03, 0x03, false);
	usb_add(&u, "1-7", "printer", 0x07, 0x07, false);
	usb_add(&u, "1-8", "hub", 0x09, 0x09, true);
	usb_add(&u, "1-9", "hub", 0x09, 0x09, false);
	usb_add(&u, "1-10", "audio, human interface", 0x01, 0x03, true);
	usb_add(&u, "1-11", "unknown", 0x00, 0x00, false);
	u.more = 2;
	for (i = 0; i < t.n && strcmp(t.d[i].addr, "0000:00:14.0") != 0; i++)
		;
	ok = f9_detail_open(&d, &t, i) == 0;
	f9_detail_fill(&d, &t, &gs, &roms, &u, NULL, NULL, NULL);
	ok = ok && detail_has("  not in dev.vm   USB device at boot") &&
	    detail_has("  devices         1-2  human interface  must be in "
	    "dom0") &&
	    detail_has("                  1-3  wireless  needs a second USB "
	    "controller") &&
	    detail_has("                  1-4  video, audio  no driver in "
	    "dom0") &&
	    detail_has("                  1-5  mass storage") &&
	    detail_has("                  1-6  human interface  waits for F7") &&
	    detail_has("                  1-7  printer  no driver in dom0") &&
	    detail_has("                  1-8  hub") &&
	    detail_has("                  1-9  hub  waits for F7") &&
	    detail_has("                  1-10  audio, human interface  no "
	    "driver in dom0") &&
	    detail_has("                  1-11  unknown") &&
	    detail_has("                  and 2 more");
	tally_check(ok, "an xHCI kept by a device at boot: why, each device "
	    "on it with its rule: must, a second controller, no driver, F7; "
	    "none for classes unknown");

	/* A tree with a keyboard under 14.0: read for the dom0's alone. */
	ok = usb_tree() == 0;
	f9_usb_read(&u, root, "0000:00:14.0", &gs);
	ok = ok && u.n == 1 && !u.unread && u.more == 0 &&
	    strcmp(u.u[0].port, "1-2") == 0 && u.u[0].in &&
	    F7_HAS(u.u[0].seen, 0x03);
	h->usb = HELPER_USB_DEVVM;
	f9_detail_fill(&d, &t, &gs, &roms, &u, NULL, NULL, NULL);
	for (i = 0; i < d.n; i++)
		ok = ok && strstr(d.l[i], "dev.vm") == NULL &&
		    strstr(d.l[i], "devices") == NULL;
	f9_usb_read(&u, root, "0000:00:14.0", &gs);
	ok = ok && u.n == 0 && u.unread;
	usb_tree_rm();
	u.unread = true;
	h->usb = HELPER_USB_NO_GROUP;
	f9_detail_fill(&d, &t, &gs, &roms, &u, NULL, NULL, NULL);
	ok = ok && detail_has("  not in dev.vm   no IOMMU group") &&
	    detail_has("  devices         not read");
	h->usb = HELPER_USB_OFF;
	f9_detail_fill(&d, &t, &gs, &roms, &u, NULL, NULL, NULL);
	ok = ok && detail_has("  dev.vm          off");
	tally_check(ok, "dev.vm's xHCI: no devices of its own, none read; the "
	    "dom0's: why, its devices unread; dev_vm=0: off");
	uplink_tests(h, &u);
}

static void
detail_tests(void)
{
	struct f9_view	 v;
	struct helper_gpu *h;
	char		 raw[RAW];
	bool		 ok, above, below;
	int		 i, k, n;

	/* The display GPU: its row, paths, the preempt and the hangs. */
	nuc_fill();
	nuc_status();
	memset(&roms, 0, sizeof(roms));
	h = &gs.g[0];
	h->vendor = 0x8086;
	h->device = 0x7d55;
	(void)snprintf(h->drv, sizeof(h->drv), "i915");
	h->paths = GPU_NCTX | GPU_GFXVM;
	h->row[0] = row_of(PCI_VENDOR_INTEL, GPU_DISPLAY, GPU_NCTX);
	gs.hangs.count[HELPER_HANG_VM] = 2;
	gs.hangs.nlast = 2;
	gs.hangs.last[0].usec = 812345678;
	gs.hangs.last[0].kind = HELPER_HANG_VM;
	(void)snprintf(gs.hangs.last[0].name, sizeof(gs.hangs.last[0].name),
	    "dev-a");
	gs.hangs.last[1].usec = 512000000;
	gs.hangs.last[1].kind = HELPER_HANG_DOM0;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	model_line(raw, sizeof(raw),
	    gpu_rows[h->row[0]].gpu);
	ok = open_at("0000:00:02.0", "bcs0 100ms, rcs0 100ms", NULL) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:00:02.0  gpu  8086:7d55  i915",
	    "  group           0: 0000:00:02.0",
	    "  given to        dom0",
	    "  role            display",
	    "  ATS             none",
	    raw,
	    "  paths           native context, gfx VM",
	    "  record          none",
	    "  preempt         bcs0 100ms, rcs0 100ms",
	    "  hangs           shared paths: on",
	    "                  VM 2, container 0, dom0 0, no one 0",
	    "                  records lost 0, full resets 0",
	    "                  812.345 s  VM dev-a",
	    "                  512.000 s  dom0",
	    NULL }) && d.act == F9_ACT_NONE;
	tally_check(ok, "detail: display GPU, GPU part's lines, preempt and "
	    "hangs");

	/* A held GPU whose ROM waits: the gate, its cycle, Enter asks. */
	tower_fill();
	model_line(raw, sizeof(raw),
	    gpu_rows[gs.g[0].row[2]].gpu);
	ok = gs.g[0].row[2] != GPU_ROW_NONE &&
	    open_at("0000:01:00.0", NULL, NULL) &&
	    detail_is("Esc back    Enter approve    h help",
	    (const char *const[]){
	    "  waits           ROM approval",
	    "  device          0000:01:00.0  gpu  10de:2684  vfio-pci",
	    "  group           1 shared: 0000:01:00.0, 0000:01:00.1 audio "
	    "vfio-pci, 0000:00:01.0 bridge pcieport dom0",
	    "  given to        -",
	    "  role            held",
	    "  ATS             none",
	    raw,
	    "  paths           VFIO",
	    "  gate            passed",
	    "  cycle           held: no ROM record",
	    "                  ROM watched: 62 of 1024 KiB",
	    "                  last guest: gpu-vm",
	    "  record          none",
	    "  hangs           none this boot",
	    "                  shared paths: on",
	    NULL }) && d.act == F9_ACT_ROM;
	d.ask = true;
	d.ask_act = F9_ACT_ROM;
	ok = ok && dline_is(20, -1, "Trust the ROM of GPU 0000:01:00.0?   "
	    "World password: _") &&
	    ask_pop_is("Trust the ROM of GPU 0000:01:00.0?",
	    (const char *[]){ "ROM record: 62 KiB, from card", NULL });
	/* Approved: the answer under the device, its ask gone. */
	gs.g[0].hand = GPU_HAND_READY;
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, gpu_approve_words(
	    HELPER_APPROVE_OK));
	ok = ok && d.act == F9_ACT_NONE && !d.ask &&
	    dline_is(20, -1, "Esc back    h help") &&
	    dline_is(20, 1, "  answer          approved: ROM recorded, checked "
	    "again");
	tally_check(ok, "detail: held GPU, ROM waits: gate, cycle, Enter "
	    "asks, answer under device");

	/*
	 * The panel's keys (f9_detail_press): a program's Enter approves
	 * nothing; a real Enter asks the screen's password, each character
	 * a * in its box, Backspace one back; Enter with one typed approves
	 * once a sample of now still has the card waiting; Enter with none
	 * does not; a program's key closes the box, the password wiped.
	 */
	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	ok = f9_detail_press(&d, F9_ENTER, NULL, 0, false, WIDTH, 20) ==
	    F9_DK_REFUSED && !d.ask &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_DRAW && d.ask &&
	    f9_detail_press(&d, F9_DOWN, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_NONE && d.ask &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_NO && !d.ask;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	(void)f9_detail_press(&d, F9_OTHER, "x", 1, true, WIDTH, 20);
	ok = ok && f9_detail_press(&d, F9_YES, "y", 1, false, WIDTH, 20) ==
	    F9_DK_REFUSED && !d.ask && d.pw.len == 0 && d.pw.pass[0] == '\0';
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	ok = ok && f9_detail_press(&d, F9_YES, "y", 1, true, WIDTH, 20) ==
	    F9_DK_DRAW && f9_detail_press(&d, F9_OTHER, "z", 1, true, WIDTH,
	    20) == F9_DK_DRAW && f9_detail_press(&d, F9_BACK, NULL, 0, true,
	    WIDTH, 20) == F9_DK_DRAW && strcmp(d.pw.pass, "y") == 0 &&
	    dline_is(20, -1, "Trust the ROM of GPU 0000:01:00.0?   "
	    "World password: *_") &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_APPROVE && !d.ask && strcmp(d.pw.pass, "y") == 0;
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && f9_detail_confirm(&d);
	/* Ready in the sample after y: it waits no more, not approved. */
	gs.g[0].hand = GPU_HAND_READY;
	f9_table_fill(&t, fn, TOWER, &gs, &roms, NULL);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && !f9_detail_confirm(&d);
	/* Another card at its address while asked: the question gone. */
	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	fn[1].device = 0x2704;
	gs.g[0].device = 0x2704;
	f9_table_fill(&t, fn, TOWER, &gs, &roms, NULL);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && d.act == F9_ACT_ROM && !d.ask && !f9_detail_confirm(&d);
	/* Gone while asked: the question gone, nothing confirmed. */
	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	gs.n = 0;
	f9_table_fill(&t, fn, 1, &gs, &roms, NULL);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && !d.ask && d.act == F9_ACT_NONE &&
	    !f9_detail_confirm(&d);
	tally_check(ok, "keys: program's Enter refused; Enter, password, Enter "
	    "approves only card still waiting; none typed, program's key, "
	    "swapped or gone: not");

	/* The NIC in the net VM, its record approved at install. */
	nuc_fill();
	nuc_status();
	gs.g[4].vendor = 0x8086;
	gs.g[4].device = 0x15f3;
	memset(&roms, 0, sizeof(roms));
	roms.n = 1;
	(void)snprintf(roms.r[0].addr, sizeof(roms.r[0].addr),
	    "0000:59:00.0");
	roms.r[0].vendor = 0x8086;
	roms.r[0].device = 0x15f3;
	roms.r[0].kind = HELPER_ROM_KIND_NIC;
	roms.r[0].how = GPU_ROM_HOW_INSTALL;
	roms.r[0].when = 1790000000;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	ok = open_at("0000:59:00.0", NULL, NULL) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:59:00.0  wired  8086:15f3  vfio-pci",
	    "  group           14: 0000:59:00.0",
	    "  given to        net VM",
	    "  state           in net VM",
	    "  role            held",
	    "  ATS             none",
	    "  model           not in table",
	    "  paths           no path",
	    "  gate            not run",
	    "  record          NIC approved at install 2026-09-21",
	    "  subsystem       0000:0000",
	    NULL });
	tally_check(ok, "detail: NIC in net VM, its state and record");

	/* The Wi-Fi card: its group's every function, its reason. */
	ok = open_at("0000:00:14.3", NULL, NULL) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:00:14.3  wifi  8086:7e40  no driver",
	    "  group           7 shared: 0000:00:14.3, 0000:00:14.0 usb "
	    "xhci_hcd dom0, 0000:00:14.2 ram",
	    "  given to        -",
	    "  state           IOMMU group shared",
	    "  role            released",
	    "  ATS             none",
	    "  model           not in table",
	    "  record          none",
	    NULL });
	tally_check(ok, "detail: Wi-Fi, shared group's functions, reason");

	/* An accel held, not in the table; any other; a row gone. */
	ok = open_at("0000:00:0b.0", NULL, NULL) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:00:0b.0  accel  8086:7d1d  pci-stub",
	    "  group           2: 0000:00:0b.0",
	    "  given to        -",
	    "  role            held",
	    "  ATS             none",
	    "  model           not in table",
	    "  paths           no path",
	    "  gate            not run",
	    "  record          none",
	    NULL }) && d.act == F9_ACT_NONE;
	ok = ok && open_at("0000:00:1f.3", NULL, NULL) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:00:1f.3  audio  8086:7e28  no driver",
	    "  group           12: 0000:00:1f.3",
	    "  given to        -",
	    "  state           no driver",
	    NULL });
	f9_table_fill(&t, fn, 5, &gs, &roms, NULL);
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && detail_is("Esc back    h help", (const char *const[]){
	    "  device          0000:00:1f.3 gone", NULL });
	tally_check(ok, "detail: accel not in table; audio: class, driver, "
	    "given to; row gone");

	/*
	 * One list, a record first: Down past it to the devices; Enter
	 * opens the row selected; Esc leaves the table as it was; Up back
	 * to the record, marked in its table's line.
	 */
	memset(&roms, 0, sizeof(roms));
	rom_add("0000:02:00.0", 0x1002, 0x73bf, HELPER_ROM_KIND_ROM);
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	memset(&v, 0, sizeof(v));
	f9_rom_line(&roms, &t, 1, raw, sizeof(raw));
	ok = t.nrec == 1 && f9_view_rec(&v, &t) == 0 &&
	    f9_view_dev(&v, &t) == -1 && raw[0] == '>';
	for (k = 0; k < 6; k++)
		(void)f9_view_key(&v, &t, 20, 12, F9_DOWN);
	ok = ok && f9_view_rec(&v, &t) == -1 &&
	    f9_detail_open(&d, &t, f9_view_dev(&v, &t)) == 0 &&
	    strcmp(d.addr, "0000:00:14.3") == 0 && d.top == 0 && !d.ask;
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	d.addr[0] = '\0';	/* Esc, as wl_panel.c's */
	f9_view_fix(&v, &t, 20, 12);
	ok = ok && f9_view_dev(&v, &t) == 5 && line_is(&v, 20, 12,
	    sel_line(&v, 20, 12),
	    "> 0000:00:14.3  wifi         8086:7e40  -     "
	    "         7 shared    -             IOMMU group shared");
	for (k = 0; k < 6; k++)
		(void)f9_view_key(&v, &t, 20, 12, F9_UP);
	f9_rom_line(&roms, &t, 1, raw, sizeof(raw));
	ok = ok && f9_view_rec(&v, &t) == 0 && v.top <= 10 &&
	    strncmp(raw, "> 0000:02:00.0  ROM", 19) == 0 &&
	    f9_detail_rec(&d, &roms, f9_view_rec(&v, &t)) == 0 && d.rec;
	memset(&roms, 0, sizeof(roms));
	f9_table_fill(&t, fn, 0, NULL, &roms, NULL);
	ok = ok && f9_detail_open(&d, &t, 0) == -1;
	tally_check(ok, "nav: records then devices one list; Enter opens "
	    "row selected, Esc back to it; no row, none opened");

	/* Scrolled in 6 lines: every line reached, the marks of more. */
	nuc_fill();
	nuc_status();
	gs.hangs.nlast = 8;
	for (k = 0; k < 8; k++)
		gs.hangs.last[k].kind = HELPER_HANG_DOM0;
	gs.hangs.count[HELPER_HANG_DOM0] = 8;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	(void)open_at("0000:00:02.0", "rcs0 100ms", NULL);
	n = f9_detail_lines(&d, WIDTH);
	f9_detail_more(&d, WIDTH, 6, &above, &below);
	ok = n == 19 && !above && below && dline_is(6, -1,
	    "Esc back    Up/Down scroll    PgUp/PgDn scroll    h help") &&
	    dline_is(6, 0, "  device          0000:00:02.0  gpu  8086:7d55  "
	    "i915") &&
	    f9_detail_key(&d, WIDTH, 6, F9_UP) == 0;
	for (k = 0; k < n; k++)
		(void)f9_detail_key(&d, WIDTH, 6, F9_DOWN);
	f9_detail_more(&d, WIDTH, 6, &above, &below);
	ok = ok && d.top == n - 6 && above && !below &&
	    f9_detail_key(&d, WIDTH, 6, F9_DOWN) == 0 &&
	    dline_is(6, 5, "                  0.000 s  dom0");
	(void)f9_detail_key(&d, WIDTH, 6, F9_PGUP);
	ok = ok && d.top == n - 6 - 5;
	(void)f9_detail_key(&d, WIDTH, 6, F9_PGUP);
	(void)f9_detail_key(&d, WIDTH, 6, F9_PGUP);
	(void)f9_detail_key(&d, WIDTH, 6, F9_PGUP);
	ok = ok && d.top == 0;
	(void)f9_detail_key(&d, WIDTH, 6, F9_PGDN);
	ok = ok && d.top == 5;
	/* Lines that grew: the top kept in them. */
	ok = ok && dline_is(n, 0, "  device          0000:00:02.0  gpu  "
	    "8086:7d55  i915");
	tally_check(ok, "nav: detail scrolls, every line reached, top kept "
	    "in lines");

	/* A group past the width wraps under its text. */
	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	ok = dline_is(40, 2, "  group           1 shared: 0000:01:00.0, "
	    "0000:01:00.1 audio vfio-pci, 0000:00:01.0 bridge pcieport dom0");
	n = f9_detail_lines(&d, 60);
	f9_detail_line(&d, 60, n, 3, raw, sizeof(raw));
	tally_detail("at 60: \"%s\"", raw);
	ok = ok && strncmp(raw, "                  ", F9_DHANG) == 0 &&
	    raw[F9_DHANG] != ' ' &&
	    n > f9_detail_lines(&d, WIDTH);
	tally_check(ok, "detail: long line wraps under its text");

	/* Words: labels, within the width, every kind. */
	nuc_fill();
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	for (ok = true, i = 0; i < t.n; i++) {
		(void)f9_detail_open(&d, &t, i);
		f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
		n = f9_detail_lines(&d, WIDTH);
		for (k = -1; k < n; k++) {
			f9_detail_line(&d, WIDTH, n, k, raw, sizeof(raw));
			ok = ok && strstr(raw, " the ") == NULL &&
			    strstr(raw, " a ") == NULL &&
			    strlen(raw) <= WIDTH;
		}
	}
	tally_check(ok, "detail words: labels only, within %d columns",
	    WIDTH);
}

/* Record i of roms: a ROM of the card at addr, vendor:device. */
static void
rom_add(const char *addr, uint16_t vendor, uint16_t device, uint32_t kind)
{
	struct helper_gpu_rom	*r = &roms.r[roms.n++];

	memset(r, 0, sizeof(*r));
	(void)snprintf(r->addr, sizeof(r->addr), "%s", addr);
	r->vendor = vendor;
	r->device = device;
	r->kind = kind;
	r->src = kind == HELPER_ROM_KIND_NIC ? GPU_ROM_SRC_NONE :
	    GPU_ROM_SRC_CARD;
	r->len = kind == HELPER_ROM_KIND_NIC ? 0 : 1 << 20;
	r->watched = kind == HELPER_ROM_KIND_NIC ? 0 : 62 * 1024;
	r->sha[0] = 0xab;
	r->sha[31] = 0xcd;
	r->subvendor = 0x1458;
	r->subdevice = 0x4108;
	r->when = 1793000000;	/* 2026-10-26 */
}

static void
record_tests(void)
{
	static const char	 group[] = "group           3 shared: "
				    "0000:01:00.0, ";
	struct helper_gpu	*h;
	char			 raw[RAW], big[4 * F9_DCOLS];
	bool			 ok;
	int			 i, n;

	/*
	 * The tower: its GPU's record; one of a card not in the box; one
	 * of other ids at its audio's address.
	 */
	memset(&roms, 0, sizeof(roms));
	rom_add("0000:01:00.0", 0x10de, 0x2684, HELPER_ROM_KIND_ROM);
	rom_add("0000:02:00.0", 0x1002, 0x73bf, HELPER_ROM_KIND_ROM);
	rom_add("0000:01:00.1", 0x10de, 0x1111, HELPER_ROM_KIND_ROM);
	tower_fill();
	ok = t.n == 3 &&
	    t.d[2].bridge && t.nrec == 3 && t.rlines == 4;
	for (i = 0; i < t.n; i++)
		ok = ok && strcmp(t.d[i].addr, "0000:02:00.0") != 0;
	ok = ok && rec_open(1) &&
	    detail_is("Esc back    h help", (const char *const[]){
	    "  record          0000:02:00.0  ROM  1002:73bf",
	    "  subsystem       1458:4108",
	    "  approved        here 2026-10-26",
	    "  source          card",
	    "  watched         62 of 1024 KiB",
	    "  sha256          ab0000000000000000000000000000000000000000"
	    "00000000000000000000cd",
	    "  device          not in box",
	    "  state           not in box",
	    NULL });
	ok = ok && rec_open(0) &&
	    dline_is(20, 6, "  device          0000:01:00.0  gpu  10de:2684  "
	    "vfio-pci") && dline_is(20, 7, "  state           held: no ROM "
	    "record");
	tally_check(ok, "records: no device rows; Enter on a record: each "
	    "field, its device and state");

	/* Its audio, no GPU_STATUS: the other ids said; the GPU's kept. */
	ok = open_at("0000:01:00.1", NULL, NULL) &&
	    dline_is(20, 3, "  state           held") &&
	    dline_is(20, 4, "  record          other ids 10de:1111");
	gs.n = 0;
	f9_table_fill(&t, fn, TOWER, &gs, &roms, NULL);
	ok = ok && open_at("0000:01:00.0", NULL, NULL) &&
	    dline_is(20, 3, "  state           held") &&
	    dline_is(20, 4, "  record          ROM approved 2026-10-26") &&
	    dline_is(20, 5, "  source          card") &&
	    f9_detail_lines(&d, WIDTH) == 9;
	/* Opened on its record: its own, not its address's card. */
	tower_fill();
	ok = ok && rec_open(2) && dline_is(20, 0, "  record          "
	    "0000:01:00.1  ROM  10de:1111") &&
	    dline_is(20, 6, "  device          not in box");
	tally_check(ok, "records: other ids at address said; no GPU_STATUS, "
	    "record kept; record opens its own");

	/* A GPU the monitor has, the scan not: a row of its own. */
	memset(&roms, 0, sizeof(roms));
	tower_fill();
	h = gs_add("0000:03:00.0", GPU_CLASS_ACCEL, GPU_SECOND, 0);
	h->vendor = 0x8086;
	h->device = 0x0bd5;
	f9_table_fill(&t, fn, TOWER, &gs, &roms, NULL);
	ok = t.n == 4 && strcmp(t.d[2].addr, "0000:03:00.0") == 0 &&
	    t.d[2].group == -1 && open_at("0000:03:00.0", NULL, NULL) &&
	    dline_is(20, 0, "  device          0000:03:00.0  accel  8086:0bd5  "
	    "no driver") && dline_is(20, 1, "  group           none");
	tally_check(ok, "GPU_STATUS's GPU the scan missed: a row");

	/* The gpus line: not read; the GPUs past GPU_STATUS counted. */
	f9_gpus_line(NULL, raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = strcmp(raw, "not read: no monitor") == 0;
	gs.more = 3;
	f9_gpus_line(&gs, raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = ok && strcmp(raw, "VFIO, and 3 more GPUs") == 0;
	gs.more = 0;
	tally_check(ok, "gpus line: not read; GPUs past answer counted");

	/* 40 functions in one group: the line's room, then "and N more". */
	memset(fn, 0, sizeof(fn));
	for (i = 0; i < 40; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr),
		    "0000:%02x:00.0", i + 1);
		fn[i].cls = 0x0c0330;
		fn[i].group = 3;
		(void)snprintf(fn[i].drv, sizeof(fn[i].drv), "xhci_hcd");
	}
	gs.n = 0;
	f9_table_fill(&t, fn, 40, NULL, &roms, NULL);
	(void)open_at("0000:01:00.0", NULL, NULL);
	n = (int)strlen(d.l[1]);
	tally_detail("group: %d, its end \"%s\"", n, d.l[1] + n - 16);
	ok = strncmp(d.l[1], group, sizeof(group) - 1) ==
	    0 && n < F9_DCOLS - 1 && strstr(d.l[1], " more") != NULL &&
	    strcmp(d.l[1] + n - 13, ", and 33 more") == 0;
	tally_check(ok, "group: past its room, and N more");

	/* A line past F9_WRAP_MAX wraps: the last kept ends in ~. */
	for (i = 0; i < (int)sizeof(big) - 1; i++)
		big[i] = i % 6 == 5 ? ' ' : 'x';
	big[sizeof(big) - 1] = '\0';
	f9_wrap(big, 30, F9_DHANG, F9_WRAP_MAX - 1, raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = f9_wrap_n(big, 30, F9_DHANG) == F9_WRAP_MAX &&
	    raw[strlen(raw) - 1] == '~';
	f9_wrap(big, 30, F9_DHANG, F9_WRAP_MAX, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	f9_wrap("short words", 30, F9_DHANG, 0, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  short words") == 0;
	tally_check(ok, "wrap: at most F9_WRAP_MAX lines, ~ when cut");
}

/*
 * The records' table, as F9 lists it above the devices: the tower's GPU
 * record, a card not in the box, a NIC approved at install.
 */
static bool
rom_table_ok(void)
{
	static const char *const	want[] = {
		"  record        kind  ids        source     approved"
		    "            state",
		"> 0000:01:00.0  ROM   10de:2684  card       here 2026-10-26"
		    "     held: no ROM record",
		"> 0000:02:00.0  ROM   1002:73bf  card       here 2026-10-26"
		    "     not in box",
		"> 0000:59:00.0  NIC   8086:15f3  -          install "
		    "2026-10-26  not in box",
	};
	char	raw[RAW];
	bool	ok;
	int	k, n;

	memset(&roms, 0, sizeof(roms));
	roms.status = HELPER_ROMS_OK;
	rom_add("0000:01:00.0", 0x10de, 0x2684, HELPER_ROM_KIND_ROM);
	rom_add("0000:02:00.0", 0x1002, 0x73bf, HELPER_ROM_KIND_ROM);
	rom_add("0000:59:00.0", 0x8086, 0x15f3, HELPER_ROM_KIND_NIC);
	roms.r[2].how = GPU_ROM_HOW_INSTALL;
	tower_fill();
	n = f9_rom_lines(&roms);
	ok = n == 4;
	for (k = 0; k < n && k < 4; k++) {
		f9_rom_line(&roms, &t, k, raw, sizeof(raw));
		tally_detail("%s", raw);
		if (strcmp(raw, want[k]) != 0 || strlen(raw) > WIDTH) {
			tally_detail("    want: \"%s\"", want[k]);
			ok = false;
		}
	}
	f9_rom_line(&roms, &t, n, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	f9_rom_line(&roms, &t, 1, raw, sizeof(raw));
	ok = ok && raw[0] == PANEL_DRILL;
	roms.more = 2;
	ok = ok && f9_rom_lines(&roms) == 5;
	f9_rom_line(&roms, &t, 4, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  and 2 more") == 0;
	f9_rom_line(NULL, &t, 0, raw, sizeof(raw));
	ok = ok && f9_rom_lines(NULL) == 1 &&
	    strcmp(raw, "  records         not read: no monitor") == 0;
	f9_rom_line(NULL, &t, 1, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	roms.status = HELPER_ROMS_NO_WORLD;
	f9_rom_line(&roms, &t, 0, raw, sizeof(raw));
	ok = ok && f9_rom_lines(&roms) == 1 &&
	    strcmp(raw, "  records         none: no world open") == 0;
	memset(&roms, 0, sizeof(roms));
	f9_rom_line(&roms, &t, 0, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  records         none") == 0;
	return (ok);
}


/*
 * A NIC with two records, its ROM's ("no image") and its own, both made
 * at install, held as the net VM did not take it: each record finds the
 * one row, its state; its detail has both.
 */
static bool
nic_recs_ok(void)
{
	static const char *const	want[] = {
		"> 0000:59:00.0  ROM   8086:15f3  no image   install "
		    "2026-10-26  held, not given",
		"> 0000:59:00.0  NIC   8086:15f3  -          install "
		    "2026-10-26  held, not given",
	};
	char	raw[RAW];
	bool	ok = true;
	int	k;

	nuc_fill();
	nuc_status();
	gs.g[4].hand = GPU_HAND_HELD;
	gs.g[4].net = HELPER_NET_UPLINK_NOT;
	gs.g[4].user[0] = '\0';
	memset(&roms, 0, sizeof(roms));
	roms.status = HELPER_ROMS_OK;
	rom_add("0000:59:00.0", 0x8086, 0x15f3, HELPER_ROM_KIND_ROM);
	roms.r[0].src = GPU_ROM_SRC_NONE;
	roms.r[0].len = roms.r[0].watched = 0;
	roms.r[0].how = GPU_ROM_HOW_INSTALL;
	rom_add("0000:59:00.0", 0x8086, 0x15f3, HELPER_ROM_KIND_NIC);
	roms.r[1].how = GPU_ROM_HOW_INSTALL;
	f9_table_fill(&t, fn, NUC, &gs, &roms, NULL);
	for (k = 0; k < 2; k++) {
		f9_rom_line(&roms, &t, k + 1, raw, sizeof(raw));
		tally_detail("%s", raw);
		if (strcmp(raw, want[k]) != 0) {
			tally_detail("    want: \"%s\"", want[k]);
			ok = false;
		}
	}
	ok = ok && rec_open(1) &&
	    dline_is(20, 4, "  device          0000:59:00.0  wired  "
	    "8086:15f3  vfio-pci") &&
	    dline_is(20, 5, "  state           held, not given");
	ok = ok && open_at("0000:59:00.0", NULL, NULL) &&
	    dline_is(20, 9, "  record          ROM approved at install "
	    "2026-10-26") && dline_is(20, 10, "  source          no image") &&
	    dline_is(20, 12, "  record          NIC approved at install "
	    "2026-10-26") && f9_detail_lines(&d, WIDTH) == 14;
	return (ok);
}
/*
 * The open row's NIC approval in its popup: the net VM restarts, the 3
 * sessions it stops; no CAUTION.
 */
static bool
nic_pop_ok(void)
{
	struct f9_pop	p;

	f9_pop_ask(&p, &d, &t, &gs);
	return (strcmp(p.p.key, "y") == 0 &&
	    strcmp(p.p.label, "approve") == 0 && p.p.field == NULL &&
	    pop_is(&p, (const char *[]){ "Net VM: restarts",
	    "Stops: 3 sessions", NULL }));
}

/*
 * A NIC's measure on its row: a Wi-Fi card that waits for its measure
 * while the wired trunk runs; each step; OK, its approval; FAILED,
 * again; another card's measure.
 */
static void
measure_tests(void)
{
	static struct helper_net_status	ns;
	struct f9_view			v;
	char				ans[96];
	bool				ok;

	tally_check(rom_table_ok(), "records: table of each record, ids, "
	    "source, watched, digest, day, state or not in box");
	tally_check(nic_recs_ok(), "records: a NIC's ROM and NIC record, "
	    "each its row's state; its detail both");

	nuc_fill();
	nuc_status();
	memset(&roms, 0, sizeof(roms));
	gs.g[3].net = HELPER_NET_UPLINK_NOT;	/* 0000:58:00.0 measured */
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	gs.g[2].vendor = 0x8086;
	gs.g[2].device = 0x7e40;
	memset(&ns, 0, sizeof(ns));
	ns.uplink = HELPER_NET_UPLINK_HELD;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = row("0000:00:14.3")->meas == F9_MEAS_CAN &&
	    strcmp(row("0000:00:14.3")->state, "waits: measure") == 0 &&
	    row("0000:59:00.0")->meas == F9_MEAS_NONE &&
	    open_at("0000:00:14.3", NULL, NULL) &&
	    detail_is("Esc back    Enter measure    h help",
	    (const char *const[]){
	    "  device          0000:00:14.3  wifi  8086:7e40  no driver",
	    "  group           7 shared: 0000:00:14.3, 0000:00:14.0 usb "
	    "xhci_hcd dom0, 0000:00:14.2 ram",
	    "  given to        -",
	    "  state           waits: measure",
	    "  role            released",
	    "  ATS             none",
	    "  model           not in table",
	    "  record          none",
	    NULL }) && d.act == F9_ACT_MEASURE &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_DRAW &&
	    d.ask && dline_is(20, -1, "Measure network card 0000:00:14.3?") &&
	    f9_detail_press(&d, F9_YES, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_APPROVE;
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && f9_detail_confirm(&d) && d.ask_act == F9_ACT_MEASURE &&
	    ask_pop_is("Measure network card 0000:00:14.3?",
	    (const char *[]){ "Time: up to 120 s", "Sleep: blocked until done",
	    NULL });
	tally_check(ok, "measure: Wi-Fi waits beside a running net "
	    "VM, Enter asks, y confirms");

	/* The row that waits first: F9 opened selects it; a key before, not. */
	memset(&v, 0, sizeof(v));
	v.opened = true;
	f9_view_filled(&v, &t);
	ok = strcmp(t.d[0].addr, "0000:00:14.3") == 0 && t.d[0].waits &&
	    !t.d[1].waits && f9_view_dev(&v, &t) == 0 && !v.opened;
	memset(&v, 0, sizeof(v));
	v.opened = true;
	(void)f9_view_key(&v, &t, 20, 0, F9_DOWN);
	f9_view_filled(&v, &t);
	ok = ok && f9_view_dev(&v, &t) == 1;
	tally_check(ok, "measure: the row that waits first, selected as F9 "
	    "opens");

	/* Measuring: its step on its row, no key; then OK. */
	(void)snprintf(ns.measure_addr, sizeof(ns.measure_addr),
	    "0000:00:14.3");
	ns.measure_vendor = 0x8086;
	ns.measure_device = 0x7e40;
	ns.measure_step = HELPER_NICM_STEP_AGAIN;
	gs.g[2].net = HELPER_NET_UPLINK_MEASURING;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = row("0000:00:14.3")->meas == F9_MEAS_RUN && t.measuring &&
	    strcmp(row("0000:00:14.3")->state, "measuring: given again") ==
	    0 && strcmp(row("0000:00:14.3")->given, "measure VM") == 0;
	/* Its group wraps under it: its measure on line 5. */
	f9_detail_fill(&d, &t, &gs, &roms, NULL, NULL, NULL, NULL);
	ok = ok && d.act == F9_ACT_NONE && !d.ask &&
	    !f9_detail_confirm(&d) && dline_is(20, -1, "Esc back    h help") &&
	    dline_is(20, 5, "  measure         given again");
	ns.measure_step = HELPER_NICM_STEP_OK;
	ns.measure_ends = 3;
	gs.g[2].net = HELPER_NET_UPLINK_NOT;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && !t.measuring && open_at("0000:00:14.3", NULL, NULL) &&
	    strcmp(row("0000:00:14.3")->state, "waits: approve") == 0 &&
	    d.act == F9_ACT_NIC &&
	    dline_is(20, 0, "  waits           NIC approval") &&
	    dline_is(20, 5, "  measure         OK") &&
	    dline_is(20, -1, "Esc back    Enter approve    h help") &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_DRAW &&
	    dline_is(20, -1, "Approve network card 0000:00:14.3?") &&
	    nic_pop_ok() &&
	    delete_pops_ok() &&
	    f9_detail_press(&d, F9_OTHER, NULL, 0, true, WIDTH, 20) == F9_DK_NO;

	/* The scratch VM by its own name: the measure VM, not the net VM. */
	gs.g[2].hand = GPU_HAND_IN_USE;
	(void)snprintf(gs.g[2].user, sizeof(gs.g[2].user), "%s",
	    NET_NICM_NAME);
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && strcmp(row("0000:00:14.3")->given, "measure VM") == 0 &&
	    strcmp(row("0000:59:00.0")->given, "net VM") == 0;
	gs.g[2].hand = 0;
	gs.g[2].user[0] = '\0';
	tally_check(ok, "measure: each step on its row, no key; OK: "
	    "approval asked, sessions it ends; scratch VM its own name");

	/* FAILED, the card still not measured: again. */
	ns.measure_step = HELPER_NICM_STEP_FAILED;
	ns.measure_fail = HELPER_NICM_STEP_RESET;
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = row("0000:00:14.3")->meas == F9_MEAS_CAN &&
	    strcmp(row("0000:00:14.3")->state, "measure FAILED: reset") == 0 &&
	    open_at("0000:00:14.3", NULL, NULL) && d.act == F9_ACT_MEASURE &&
	    dline_is(20, 4, "  measure         FAILED: reset");
	/* Another card's measure: this row's own. */
	(void)snprintf(ns.measure_addr, sizeof(ns.measure_addr),
	    "0000:58:00.0");
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && strcmp(row("0000:00:14.3")->state, "waits: measure") == 0 &&
	    row("0000:00:14.3")->meas_w[0] == '\0';
	/* Approved: its reason the monitor's again. */
	ns.measure_step = HELPER_NICM_STEP_APPROVED;
	(void)snprintf(ns.measure_addr, sizeof(ns.measure_addr),
	    "0000:00:14.3");
	gs.g[2].net = HELPER_NET_UPLINK_HELD;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && row("0000:00:14.3")->meas == F9_MEAS_NONE &&
	    strcmp(row("0000:00:14.3")->state, "in net VM") == 0 &&
	    strcmp(row("0000:00:14.3")->meas_w, "approved") == 0;
	tally_check(ok, "measure: FAILED, again; another card's; approved");

	/*
	 * m, y on the Wi-Fi: the monitor's answer, then its row.  Its gate
	 * failed: refused, the check named on the row and in the answer.
	 */
	memset(&ns, 0, sizeof(ns));
	ns.uplink = HELPER_NET_UPLINK_HELD;
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	gs.g[2].first = GPU_GATE_GROUP;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = row("0000:00:14.3")->meas == F9_MEAS_CAN &&
	    strcmp(row("0000:00:14.3")->state, "measure FAILED: check 7") ==
	    0 && open_at("0000:00:14.3", NULL, NULL) &&
	    dline_is(20, 4, "  measure         FAILED: check 7: IOMMU group or "
	    "slot: shared") &&
	    f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_DRAW &&
	    f9_detail_press(&d, F9_YES, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_APPROVE;
	f9_meas_answer(ans, sizeof(ans), HELPER_NICM_START, HELPER_NICM_GATE,
	    &gs, "0000:00:14.3");
	ok = ok && strcmp(ans, "measure refused: check 7: IOMMU group or slot: "
	    "shared") == 0;
	f9_meas_answer(ans, sizeof(ans), HELPER_NICM_START, HELPER_NICM_BUSY,
	    &gs, "0000:00:14.3");
	ok = ok && strcmp(ans, "measure refused: busy") == 0;
	/* Its gate passed: started, its row measuring. */
	gs.g[2].first = 0;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && strcmp(row("0000:00:14.3")->state, "waits: measure") == 0;
	f9_meas_answer(ans, sizeof(ans), HELPER_NICM_START, HELPER_NICM_OK,
	    &gs, "0000:00:14.3");
	ok = ok && strcmp(ans, "measuring") == 0;
	(void)snprintf(ns.measure_addr, sizeof(ns.measure_addr),
	    "0000:00:14.3");
	ns.measure_step = HELPER_NICM_STEP_START;
	gs.g[2].net = HELPER_NET_UPLINK_MEASURING;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	ok = ok && row("0000:00:14.3")->meas == F9_MEAS_RUN && t.measuring &&
	    strcmp(row("0000:00:14.3")->state, "measuring: started") == 0;
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	tally_check(ok, "measure: m, y on a Wi-Fi its gate failed: refused, "
	    "check named on its row; passed: measuring: started");
}

/* s is labels: no "the" or "a", no parenthesis, no sentence. */
static bool
label_ok(const char *s)
{
	size_t	n = strlen(s);

	if (strstr(s, " the ") != NULL || strncmp(s, "the ", 4) == 0 ||
	    strstr(s, " a ") != NULL || strncmp(s, "a ", 2) == 0 ||
	    strchr(s, '(') != NULL || strchr(s, ')') != NULL ||
	    strstr(s, ". ") != NULL || (n > 0 && s[n - 1] == '.')) {
		tally_detail("not labels: \"%s\"", s);
		return (false);
	}
	return (true);
}

static void
words_tests(void)
{
	static const uint8_t	hands[] = { GPU_HAND_READY, GPU_HAND_IN_USE,
				    GPU_HAND_PROBING, GPU_HAND_HELD };
	static const uint8_t	boxes[] = { GPU_BOX_READ, GPU_BOX_NOT_PID1,
				    GPU_BOX_NO_STUB, GPU_BOX_SCAN_FAILED,
				    GPU_BOX_NO_DISPLAY, GPU_BOX_SHARED };
	struct helper_gpu	*h;
	char			 raw[RAW];
	bool			 ok = true;
	size_t			 i, j;
	uint32_t		 c;
	int			 k;

	tower_fill();
	h = &gs.g[0];
	for (i = 0; i < sizeof(hands); i++)
		for (c = 0; c <= GPU_HELD_MAX; c++) {
			h->hand = hands[i];
			h->hand_why = (uint8_t)c;
			h->hand_check = GPU_GATE_RESET;
			for (j = 0; j < 3; j++) {
				h->rom_src = (uint8_t)j;
				gpu_hand_status_line(h, raw, sizeof(raw));
				ok = label_ok(raw) && ok;
				gpu_hand_label(h, raw, sizeof(raw));
				ok = label_ok(raw) && ok;
			}
			if (gpu_approve_wait(&gs, raw, sizeof(raw)) >= 0)
				ok = label_ok(raw) && ok;
		}
	for (c = 0; c <= HELPER_APPROVE_MAX + 1; c++)
		ok = label_ok(gpu_approve_words(c)) && ok;
	for (c = 0; c <= HELPER_REVOKE_MAX + 1; c++)
		ok = label_ok(gpu_revoke_words(c)) && ok;
	for (i = 0; i < gpu_nchecks; i++)
		ok = label_ok(gpu_checks[i].words) && (gpu_checks[i].unproven ==
		    NULL || label_ok(gpu_checks[i].unproven)) && ok;
	gs.hangs.count[HELPER_HANG_VM] = 1;
	gs.hangs.nlast = 1;
	gs.hangs.last[0].kind = HELPER_HANG_VM;
	(void)snprintf(gs.hangs.why, sizeof(gs.hangs.why), "kernel 6.1");
	for (c = HELPER_SHARED_ON; c <= HELPER_SHARED_WEDGE; c++) {
		gs.hangs.shared = c;
		for (k = 0; gpu_hang_line(&gs.hangs, k, raw, sizeof(raw)); k++)
			ok = label_ok(raw) && ok;
	}
	f9_gpus_line(NULL, raw, sizeof(raw));
	ok = label_ok(raw) && ok;
	for (i = 0; i < sizeof(boxes); i++) {
		gs.box = boxes[i];
		f9_gpus_line(&gs, raw, sizeof(raw));
		ok = label_ok(raw) && ok;
	}
	/*
	 * The keys of a row that waits; its question, in a popup, a
	 * question with no parenthesis.
	 */
	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	dfoot(2, raw, sizeof(raw));
	ok = label_ok(raw) && ok;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	dfoot(2, raw, sizeof(raw));
	ok = strcmp(raw, "Trust the ROM of GPU 0000:01:00.0?   World "
	    "password: _") == 0 && strchr(raw, '(') == NULL && ok;
	/* A NIC's: its measure asked, its approval. */
	nuc_fill();
	nuc_status();
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &(struct helper_net_status){
	    .uplink = HELPER_NET_UPLINK_HELD });
	(void)open_at("0000:00:14.3", NULL, NULL);
	for (k = -1; k < d.n; k++) {
		if (k == -1)
			dfoot(d.n, raw, sizeof(raw));
		else
			f9_detail_line(&d, WIDTH, d.n, k, raw, sizeof(raw));
		ok = label_ok(raw) && ok;
	}
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	dfoot(2, raw, sizeof(raw));
	ok = label_ok(raw) && ok;
	for (c = 0; c <= HELPER_NICM_STEP_MAX + 1; c++)
		ok = label_ok(mon_nicm_words(c)) && ok;
	for (c = 0; c <= HELPER_NICM_MAX + 1; c++)
		ok = label_ok(mon_nicm_answer(c)) && ok;
	tally_check(ok, "labels: waiting and answer words, no the, a, "
	    "parenthesis or sentence");

	/* The ME's note: the warning whole, two lines at F9's width. */
	f9_me_note(raw, sizeof(raw), true, "Intel ME", "15.0.56.2834");
	ok = strcmp(raw, "NOTE: Intel ME is ON, firmware 15.0.56.2834: "
	    "Intel's own computer in the chipset, under the OS and the IOMMU. "
	    "It reads all memory, and you cannot turn it off. The US "
	    "government can.") == 0 && f9_wrap_n(raw, 104, 2) == 2;
	f9_me_note(raw, sizeof(raw), true, "AMD PSP", "0.24.0.7c");
	ok = ok && strcmp(raw, "NOTE: AMD PSP is ON, firmware 0.24.0.7c: "
	    "AMD's own computer in the CPU, under the OS and the IOMMU. It "
	    "reads all memory, and you cannot turn it off.") == 0;
	f9_me_note(raw, sizeof(raw), true, NULL, "");
	ok = ok && strcmp(raw, "NOTE: no Intel ME or AMD PSP answered") == 0;
	f9_me_note(raw, sizeof(raw), false, NULL, "");
	ok = ok && strcmp(raw, "NOTE: Intel ME, AMD PSP: not read, no monitor "
	    "to ask") == 0;
	tally_check(ok, "ME note: ME's warning, PSP's, none, not read");
}

/*
 * The popup's answer gate (f9_ask_key, panel_may_act's verdict): a
 * program's Enter on a ROM's password box, or a real one's on an F9 not
 * drawn, sends nothing and closes it; a program's y on a measure's does
 * nothing; a real keyboard's on a drawn F9 it opened does each.
 */
static void
gate_tests(void)
{
	static struct helper_net_status	ns;
	bool				ok;

	tower_fill();
	(void)open_at("0000:01:00.0", NULL, NULL);
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	(void)f9_ask_key(&d, PANEL_TYPED, "x", 1, true, WIDTH, 20);
	ok = d.ask && f9_ask_key(&d, PANEL_YES, NULL, 0,
	    panel_may_act(KEY_PROGRAM, KEY_REAL, true, true), WIDTH, 20) ==
	    F9_DK_REFUSED && !d.ask && d.pw.len == 0;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	(void)f9_ask_key(&d, PANEL_TYPED, "x", 1, true, WIDTH, 20);
	ok = ok && f9_ask_key(&d, PANEL_YES, NULL, 0, panel_may_act(KEY_REAL,
	    KEY_REAL, true, false), WIDTH, 20) == F9_DK_REFUSED && !d.ask;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	ok = ok && f9_ask_key(&d, PANEL_CANCEL, NULL, 0, true, WIDTH, 20) ==
	    F9_DK_NO && !d.ask;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	(void)f9_ask_key(&d, PANEL_TYPED, "x", 1, true, WIDTH, 20);
	ok = ok && f9_ask_key(&d, PANEL_YES, NULL, 0, panel_may_act(KEY_REAL,
	    KEY_REAL, true, true), WIDTH, 20) == F9_DK_APPROVE;

	nuc_fill();
	nuc_status();
	gs.g[2].net = HELPER_NET_UPLINK_UNMEASURED;
	memset(&ns, 0, sizeof(ns));
	ns.uplink = HELPER_NET_UPLINK_HELD;
	f9_table_fill(&t, fn, NUC, &gs, &roms, &ns);
	(void)open_at("0000:00:14.3", NULL, NULL);
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	ok = ok && d.ask && f9_ask_key(&d, PANEL_YES, "y", 1,
	    panel_may_act(KEY_PROGRAM, KEY_REAL, true, true), WIDTH, 20) ==
	    F9_DK_NO && !d.ask;
	(void)f9_detail_press(&d, F9_ENTER, NULL, 0, true, WIDTH, 20);
	ok = ok && f9_ask_key(&d, PANEL_YES, "y", 1, panel_may_act(KEY_REAL,
	    KEY_REAL, true, true), WIDTH, 20) == F9_DK_APPROVE;
	tally_check(ok, "gate: a program's y or Enter in a popup does "
	    "nothing; a real keyboard's on a drawn F9 does");
}
