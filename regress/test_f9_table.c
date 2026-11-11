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
 *   rows     one a function by address, bridges counted, no rows; kind
 *            by class (wifi the card F5 names), ids, driver, group
 *            ("shared" with another row), given to (cut with ~)
 *   state    a network function's dev_net_state words (in net VM, IOMMU
 *            group shared, measuring); a GPU's label (display, held: not
 *            in table, held: no ROM, ready: graphics); the others' by
 *            driver; no GPU_STATUS, by driver alone
 *   view     Up and Down reach every row, the body scrolled under a
 *            fixed header; Page Up and Down scroll the GPU part, the
 *            arrows never; the selection clamped to a table that shrank
 *            and to lines that shrank
 *   more     "and N more" only past F9_DEVS; shared and given to from
 *            every function, not the rows kept
 *   words    labels only, every line within F9's width
 */

#include "bin/swm-wl/wl_f9.h"
#include "lib/libsession/session.h"	/* NET_TRUNK_NAME */
#include "regress/tally.h"

#include <stdbool.h>
#include <stdio.h>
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
#define ROWS	12	/* the NUC's functions not bridges */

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

/* The first scrolled line of the table: its header. */
static int
head(int rows, int part)
{
	return (rows - f9_table_lines(&t, rows, part));
}

int
main(void)
{
	struct f9_view	 v;
	const char	*hd = "  device        kind         ids        driver"
			    "         group       given to      state";
	char		 raw[RAW];
	bool		 ok, above, below;
	int		 i, k, rows, h;

	tally_plan(11);
	nuc_fill();
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs);
	memset(&v, 0, sizeof(v));
	f9_view_fix(&v, &t, 40, 0);
	for (i = 0; i < 40; i++) {
		(void)f9_view_line(&v, &t, 40, 0, i, raw, sizeof(raw));
		if (raw[0] != '\0')
			tally_detail("%s", raw);
	}

	h = head(40, 0);
	ok = t.n == ROWS && t.bridges == 4 && t.more == 0 &&
	    f9_table_lines(&t, 40, 0) == 1 + ROWS + 1 &&
	    line_is(&v, 40, 0, h, hd) &&
	    line_is(&v, 40, 0, h + 1, "> 0000:00:02.0  gpu          "
	    "8086:7d55  i915           0           dom0          display") &&
	    line_is(&v, 40, 0, h + ROWS + 1, "  and 4 bridges");
	tally_check(ok, "rows: by address, bridges counted on the last line");

	ok = line_is(&v, 40, 0, h + 3, "  0000:00:0d.2  thunderbolt  "
	    "8086:7ec2  thunderbolt    4           dom0          in use") &&
	    line_is(&v, 40, 0, h + 7, "  0000:00:15.0  serial       "
	    "8086:7e78  intel-lpss     10          dom0          in use") &&
	    line_is(&v, 40, 0, h + 8, "  0000:00:16.0  mei          "
	    "8086:7e70  mei_me         11          dom0          in use") &&
	    line_is(&v, 40, 0, h + 9, "  0000:00:1f.3  audio        "
	    "8086:7e28  -              12          -             no driver") &&
	    line_is(&v, 40, 0, h + 10, "  0000:01:00.0  nvme         "
	    "144d:a80a  nvme           15          dom0          in use");
	tally_check(ok, "kind by class: thunderbolt, serial, mei, audio, nvme");

	ok = line_is(&v, 40, 0, h + 4, "  0000:00:14.0  usb          "
	    "8086:7e7d  xhci_hcd       7 shared    dom0          in use") &&
	    line_is(&v, 40, 0, h + 5, "  0000:00:14.2  ram          "
	    "8086:7e7f  -              7 shared    -             no driver") &&
	    line_is(&v, 40, 0, h + 6, "  0000:00:14.3  wifi         "
	    "8086:7e40  -              7 shared    -             "
	    "IOMMU group shared");
	tally_check(ok, "group 7: Wi-Fi shares with USB, each row says "
	    "shared; Wi-Fi's kind F5's card, its reason dev_net_why's");

	ok = line_is(&v, 40, 0, h + 11, "  0000:58:00.0  wired        "
	    "8086:125c  pci-stub       13          measure VM    measuring") &&
	    line_is(&v, 40, 0, h + 12, "  0000:59:00.0  wired        "
	    "8086:15f3  vfio-pci       14          net VM        in net VM");
	tally_check(ok, "NICs: approved one in net VM, plugged one measuring "
	    "in its scratch VM");

	/* A GPU's labels, gpu_hand_label's, short. */
	ok = line_is(&v, 40, 0, h + 2, "  0000:00:0b.0  accel        "
	    "8086:7d1d  pci-stub       2           -             "
	    "held: not in table");
	gs.g[1].row[2] = 0;	/* a VFIO row: gpu_rows[0] */
	gs.g[1].first = 0;
	gs.g[1].hand = GPU_HAND_HELD;
	gs.g[1].hand_why = GPU_HELD_NO_RECORD;
	f9_table_fill(&t, fn, NUC, &gs);
	(void)snprintf(raw, sizeof(raw), "%s", row("0000:00:0b.0")->state);
	tally_detail("held for its ROM: %s", raw);
	ok = ok && (strcmp(raw, "held: no ROM") == 0 ||
	    strncmp(raw, "held: row ", 10) == 0);
	gs.g[1].hand = GPU_HAND_READY;
	f9_table_fill(&t, fn, NUC, &gs);
	tally_detail("ready: %s", row("0000:00:0b.0")->state);
	ok = ok && (strcmp(row("0000:00:0b.0")->state, "ready: graphics") ==
	    0 || strncmp(row("0000:00:0b.0")->state, "held: row ", 10) == 0);
	gs.g[1].held = 0;
	f9_table_fill(&t, fn, NUC, &gs);
	ok = ok && strcmp(row("0000:00:0b.0")->state, "released") == 0;
	gs.g[1].held = 1;
	gs.g[1].hand = GPU_HAND_IN_USE;
	(void)snprintf(gs.g[1].user, sizeof(gs.g[1].user),
	    "accel-batch-long");
	f9_table_fill(&t, fn, NUC, &gs);
	(void)f9_view_line(&v, &t, 40, 0, h + 2, raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = ok && strstr(raw, "  accel-batch~  ") != NULL;
	f9_table_fill(&t, fn, NUC, NULL);
	ok = ok && strcmp(row("0000:00:02.0")->state, "in use") == 0 &&
	    strcmp(row("0000:00:0b.0")->state, "held") == 0 &&
	    strcmp(row("0000:00:14.3")->state, "no driver") == 0 &&
	    strcmp(row("0000:59:00.0")->state, "held") == 0 &&
	    row("0000:59:00.0")->given[0] == '\0';
	tally_check(ok, "state: a GPU's labels, given to cut with ~; no "
	    "GPU_STATUS, by driver alone");

	/*
	 * 20 scrolled lines under a GPU part of 30: the table has half,
	 * header, 8 rows, the bridges; Down reaches every row.
	 */
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs);
	memset(&v, 0, sizeof(v));
	rows = 20;
	f9_view_fix(&v, &t, rows, 30);
	h = head(rows, 30);
	ok = f9_table_lines(&t, rows, 30) == 10 && h == 10 &&
	    f9_view_line(&v, &t, rows, 30, 0, raw, sizeof(raw)) == 0 &&
	    f9_view_line(&v, &t, rows, 30, 9, raw, sizeof(raw)) == 9 &&
	    line_is(&v, rows, 30, h, hd) &&
	    line_is(&v, rows, 30, h + 9, "  and 4 bridges");
	for (k = 0; k < ROWS + 3; k++)
		(void)f9_view_key(&v, &t, rows, 30, F9_DOWN);
	ok = ok && v.sel == ROWS - 1 && v.btop == ROWS - 8 && v.top == 0 &&
	    line_is(&v, rows, 30, h, hd) &&
	    line_is(&v, rows, 30, h + 8, "> 0000:59:00.0  wired        "
	    "8086:15f3  vfio-pci       14          net VM        in net VM") &&
	    line_is(&v, rows, 30, h + 9, "  and 4 bridges");
	for (k = 0; k < ROWS + 3; k++)
		(void)f9_view_key(&v, &t, rows, 30, F9_UP);
	ok = ok && v.sel == 0 && v.btop == 0 && v.top == 0 &&
	    f9_view_key(&v, &t, rows, 30, F9_UP) == 0;
	tally_check(ok, "view: Up and Down reach every row, the body under "
	    "its header; the GPU part stays");

	ok = f9_view_key(&v, &t, rows, 30, F9_PGDN) == 1 && v.top == 9 &&
	    v.sel == 0 && f9_view_line(&v, &t, rows, 30, 0, raw,
	    sizeof(raw)) == 9;
	(void)f9_view_key(&v, &t, rows, 30, F9_PGDN);
	(void)f9_view_key(&v, &t, rows, 30, F9_PGDN);
	ok = ok && v.top == 30 - 10;
	(void)f9_view_key(&v, &t, rows, 30, F9_DOWN);
	ok = ok && v.top == 20 && v.sel == 1;
	(void)f9_view_key(&v, &t, rows, 30, F9_PGUP);
	(void)f9_view_key(&v, &t, rows, 30, F9_PGUP);
	(void)f9_view_key(&v, &t, rows, 30, F9_PGUP);
	ok = ok && v.top == 0 && v.sel == 1;
	tally_check(ok, "view: Page Up and Down scroll the GPU part, the "
	    "arrows never");

	/* A table that shrank, lines that shrank: the selection kept in. */
	v.sel = ROWS - 1;
	f9_view_fix(&v, &t, rows, 30);
	f9_table_fill(&t, fn, 5, &gs);
	f9_view_fix(&v, &t, rows, 30);
	ok = t.n == 3 && v.sel == 2 && v.btop == 0;
	f9_table_fill(&t, fn, NUC, &gs);
	v.sel = ROWS - 1;
	f9_view_fix(&v, &t, 40, 0);
	f9_view_fix(&v, &t, 6, 30);
	ok = ok && v.sel == ROWS - 1 && f9_table_lines(&t, 6, 30) == 3 &&
	    v.btop == ROWS - 1 && line_is(&v, 6, 30, 4, "> 0000:59:00.0  "
	    "wired        8086:15f3  vfio-pci       14          net VM     "
	    "   in net VM");
	tally_check(ok, "view: the selection clamped to a table and to lines "
	    "that shrank");

	/* Every row reachable whatever the lines; the marks of more. */
	for (ok = true, rows = 4; rows < 40; rows++) {
		memset(&v, 0, sizeof(v));
		for (k = 0; k < ROWS; k++)
			(void)f9_view_key(&v, &t, rows, 12, F9_DOWN);
		f9_view_more(&v, &t, rows, 12, &above, &below);
		ok = ok && v.sel == ROWS - 1 && above == (v.btop > 0);
		(void)f9_view_line(&v, &t, rows, 12, head(rows, 12) + 1 +
		    v.sel - v.btop, raw, sizeof(raw));
		ok = ok && raw[0] == '>';
	}
	tally_check(ok, "view: the last row selected and drawn from 4 lines "
	    "to 39");

	/*
	 * Past F9_DEVS: 0000:01:00.0, kept, shares group 7 with
	 * 0000:66:00.0, cut, which a VM has: both counted.
	 */
	memset(fn, 0, sizeof(fn));
	for (i = 0; i < F9_DEVS + 8; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr),
		    "0000:%02x:00.0", F9_DEVS + 8 - i);
		fn[i].cls = i < 2 ? 0x060400 : 0x0c0330;
		fn[i].group = 100 + i;
		(void)snprintf(fn[i].drv, sizeof(fn[i].drv), "xhci_hcd");
	}
	fn[2].group = fn[F9_DEVS + 7].group = 7;
	memset(&gs, 0, sizeof(gs));
	gs_add(fn[2].addr, GPU_CLASS_DISPLAY, GPU_SECOND, 0)->hand =
	    GPU_HAND_IN_USE;
	(void)snprintf(gs.g[0].user, sizeof(gs.g[0].user), "vm1");
	f9_table_fill(&t, fn, F9_DEVS + 8, &gs);
	memset(&v, 0, sizeof(v));
	f9_view_fix(&v, &t, 20, 0);
	ok = t.n == F9_DEVS && t.more == 6 && t.bridges == 2 &&
	    strcmp(t.d[0].addr, "0000:01:00.0") == 0 && t.d[0].shared &&
	    strcmp(t.d[0].given, "vm1") == 0 && !t.d[1].shared &&
	    line_is(&v, 20, 0, 19, "  and 6 more, 2 bridges");
	f9_table_fill(&t, fn, 0, NULL);
	f9_view_fix(&v, &t, 20, 0);
	ok = ok && f9_table_lines(&t, 20, 0) == 2 &&
	    line_is(&v, 20, 0, 19, "  no devices") && v.sel == 0;
	tally_check(ok, "more only past F9_DEVS; shared, given to from every "
	    "function; none: no devices");

	nuc_fill();
	nuc_status();
	f9_table_fill(&t, fn, NUC, &gs);
	memset(&v, 0, sizeof(v));
	for (ok = true, i = 0; i < 40; i++) {
		(void)f9_view_line(&v, &t, 40, 0, i, raw, sizeof(raw));
		ok = ok && strstr(raw, " the ") == NULL &&
		    strstr(raw, " a ") == NULL && strlen(raw) <= WIDTH;
	}
	tally_check(ok, "words: labels only, within %d columns", WIDTH);
	return (tally_done());
}
