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
 * test_f2_engine -- F2's engine opened (bin/swm-wl/wl_f2.c) on two
 * GPU_TOP samples made here: its line of busy, wait and sema; the GPU's
 * frequency and rc6; a process a row each, of the engine's class alone,
 * the busiest first, dom0's named; scrolled; none read shown as "-"; an
 * engine gone; every line labels, within the panel's width.
 */

#include "bin/swm-wl/wl_f2.h"
#include "lib/libsession/gpu_top.h"
#include "regress/tally.h"

#include <stdio.h>
#include <string.h>

#define WIDTH	106	/* PANEL_COLS less the frame */
#define RAW	256

static struct helper_gpu_top	was, now;

/* Line idx of engine's detail, top the first process shown. */
static const char *
line(const char *engine, int idx, int top)
{
	static char	raw[RAW];

	f2e_line(raw, sizeof(raw), idx, engine, &was, &now, top);
	return (raw);
}

/* A process of now: owner, pid, comm, the classes, video's busy. */
static void
proc(const char *owner, uint32_t pid, const char *comm, uint32_t cls,
    uint64_t video)
{
	struct helper_gpu_proc	*p = &now.p[now.nc++];

	(void)snprintf(p->owner, sizeof(p->owner), "%s", owner);
	(void)snprintf(p->comm, sizeof(p->comm), "%s", comm);
	p->pid = pid;
	p->cls = cls;
	p->busy[2] = video;
}

static void
setup(void)
{
	memset(&was, 0, sizeof(was));
	memset(&now, 0, sizeof(now));
	was.ns = 1000000000ULL;
	now.ns = 2000000000ULL;
	now.dt = 1000000000ULL;
	was.neng = now.neng = 2;
	(void)snprintf(was.eng[0].name, 8, "rcs0");
	(void)snprintf(was.eng[1].name, 8, "vcs0");
	now.eng[0] = was.eng[0];
	now.eng[1] = was.eng[1];
	now.eng[1].busy = 123000000;
	was.eng[1].have = now.eng[1].have = HELPER_GPU_WAIT | HELPER_GPU_SEMA;
	now.eng[1].wait = 4000000;
	was.have = now.have = HELPER_GPU_ACT | HELPER_GPU_REQ | HELPER_GPU_RC6;
	was.act = 100;
	now.act = 450;
	was.req = 100;
	now.req = 700;
	now.rc6 = 850000000;
	proc("work", 20, "mpv", 0xf, 100000000);
	proc("", 10, "swm-wl", 0xf, 5000000);
	proc("web", 30, "vmm-gfx", 0x1, 0);	/* no video */
	proc("vm2", 40, "vmm-gfx", 0xf, 100000000);
}

static void
test_head(void)
{
	char	keys[RAW];
	int	first = 0;

	setup();
	tally_check(panel_keys_line(keys, sizeof(keys), &f2_keys_engine,
	    PANEL_S_BACK | PANEL_S_SCROLLS, WIDTH, &first) == 0 &&
	    strcmp(keys, "Esc back    Up/Down scroll    PgUp/PgDn scroll    "
	    "h help") == 0, "the keys: the helper's");
	tally_check(strstr(line("vcs0", 1, 0), "vcs0") != NULL &&
	    strstr(line("vcs0", 1, 0), "video") != NULL &&
	    strstr(line("vcs0", 1, 0), "busy  12.3 %") != NULL &&
	    strstr(line("vcs0", 1, 0), "wait   0.4 %") != NULL &&
	    strstr(line("vcs0", 1, 0), "sema   0.0 %") != NULL,
	    "the engine: its class, busy, wait and sema");
	tally_check(strstr(line("rcs0", 1, 0), "render") != NULL &&
	    strstr(line("rcs0", 1, 0), "wait     - %") != NULL,
	    "a wait not read: -");
	tally_check(strcmp(line("vcs0", F2E_GRAPH, 0), "  busy, last 60 s") ==
	    0, "the busy's graph's label");
	tally_check(strcmp(line("vcs0", 3, 0), "  gpu    actual 350 MHz   "
	    "requested 600 MHz   rc6 85.0 %") == 0,
	    "the GPU: frequency and rc6");
	now.have = 0;
	tally_check(strcmp(line("vcs0", 3, 0), "  gpu    actual - MHz   "
	    "requested - MHz   rc6 - %") == 0, "the GPU's not read: -");
	tally_check(line("vcs0", 4, 0)[0] == '\0', "a line apart");
	tally_check(strcmp(line("bcs0", 1, 0), "  bcs0: gone") == 0 &&
	    line("bcs0", 2, 0)[0] == '\0', "an engine gone");
}

static void
test_rows(void)
{
	int	row[HELPER_GPU_PROCS], n;

	setup();
	n = f2e_rows(&now, 2, row);
	tally_check(n == 3 && row[0] == 0 && row[1] == 3 && row[2] == 1,
	    "video's processes, the busiest first, then by pid");
	tally_check(f2e_rows(&now, -1, row) == 0 &&
	    f2e_rows(&now, HELPER_GPU_CLASSES, row) == 0, "no class: none");
	tally_check(strstr(line("vcs0", F2E_ROW0 - 1, 0), "video %") != NULL &&
	    strstr(line("vcs0", F2E_ROW0 - 1, 0), "pid") != NULL &&
	    strstr(line("vcs0", F2E_ROW0 - 1, 0), "session") != NULL,
	    "the header: the class's percent");
	tally_check(strstr(line("vcs0", F2E_ROW0, 0), "     20  work  ") !=
	    NULL && strstr(line("vcs0", F2E_ROW0, 0), "mpv") != NULL &&
	    strstr(line("vcs0", F2E_ROW0, 0), " 10.0") != NULL,
	    "a process: pid, session, command, busy");
	tally_check(strstr(line("vcs0", F2E_ROW0 + 2, 0), "dom0") != NULL &&
	    strstr(line("vcs0", F2E_ROW0 + 2, 0), "swm-wl") != NULL &&
	    strstr(line("vcs0", F2E_ROW0 + 2, 0), "0.5") != NULL,
	    "dom0's named");
	tally_check(line("vcs0", F2E_ROW0 + 3, 0)[0] == '\0',
	    "no row past the last");
	tally_check(strstr(line("vcs0", F2E_ROW0, 1), "vm2") != NULL &&
	    strstr(line("vcs0", F2E_ROW0 + 1, 1), "dom0") != NULL &&
	    line("vcs0", F2E_ROW0 + 2, 1)[0] == '\0' &&
	    line("vcs0", F2E_ROW0, -1)[0] == '\0', "scrolled: from top");
	tally_check(strstr(line("rcs0", F2E_ROW0 + 2, 0), "web") != NULL,
	    "render's: every process with it");
	now.dt = 0;
	tally_check(strstr(line("vcs0", F2E_ROW0, 0), "  -") != NULL,
	    "no dt yet: -");
	now.nc = 0;
	tally_check(strcmp(line("vcs0", F2E_ROW0 - 1, 0), "  no clients") ==
	    0 && line("vcs0", F2E_ROW0, 0)[0] == '\0', "no clients");
}

/* Every line within the width, no sentence: no "the", no full stop. */
static void
test_words(void)
{
	const char	*l;
	int		 i, bad = 0;

	setup();
	for (i = 0; i < F2E_LINES; i++) {
		l = line("vcs0", i, 0);
		if (strlen(l) > WIDTH || strstr(l, "the ") != NULL ||
		    strstr(l, ". ") != NULL || (l[0] != '\0' &&
		    l[strlen(l) - 1] == '.'))
			bad++;
	}
	tally_check(bad == 0, "labels only, within %d columns", WIDTH);
	{
		char	b[16];

		tally_check(strcmp(f2_tenths(b, sizeof(b), GPU_TOP_NONE), "-")
		    == 0 && strcmp(f2_tenths(b, sizeof(b), 1000), "100.0") ==
		    0, "tenths: - or a percent");
	}
}

int
main(void)
{
	tally_plan(20);
	printf("F2's engine opened:\n");
	test_head();
	test_rows();
	test_words();
	return (tally_done());
}
