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
 * test_alert -- the dom0's alert codes (alert.c).  The table: in code
 * order, each code once, none 0, two lines each of at most 64 columns and
 * each a label, a dead end only for swmdata.  The id's layout, and the
 * alert each end of a session raises, a hostile one only for a VM.  The docs:
 * share/man/man7/scrotwmos.7's alert list is the C table, row for row.
 *
 * usage: test_alert [path/to/scrotwmos.7]
 */

#include "lib/libsession/alert.h"
#include "vmm/vmm_exit.h"
#include "tally.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>


/*
 * This test's cap on a line's length, in characters.  The band draws
 * each line centred in its output's width and cuts what does not fit
 * (wl_guru.c), so no width holds every output: this keeps the words
 * short, not a promise that they fit.
 */
#define BAND_COLS	64

/* waitpid(2)'s status shapes (Linux's encoding). */
#define EXITED(c)	(((c) & 0xff) << 8)
#define SIGNALED(s)	((s) & 0x7f)
#define STOPPED(s)	((((s) & 0xff) << 8) | 0x7f)
#define CONTINUED	0xffff
#define CORED(s)	(SIGNALED(s) | 0x80)

/* 1 when s is a label: no a, an or the; no ( or ); no end period. */
static int
terse_line(const char *s)
{
	static const char *const	art[] = { "a", "an", "the" };
	const char			*p = s, *e;
	size_t				 k, m = strlen(s), w;

	if (m == 0 || s[m - 1] == '.' || strpbrk(s, "()") != NULL)
		return (0);
	while (*p != '\0') {
		p += strspn(p, " ,;:");
		e = p + strcspn(p, " ,;:");
		w = (size_t)(e - p);
		for (k = 0; k < sizeof(art) / sizeof(art[0]); k++)
			if (w == strlen(art[k]) &&
			    strncasecmp(p, art[k], w) == 0)
				return (0);
		p = e;
	}
	return (1);
}

static void
table_legs(void)
{
	const struct alert_words	*t;
	size_t				 n, i;
	int				 order = 1, lines = 1, dead = 1;
	static const char *const	 away[] = {
		"says why", "say why", "see F", "the log", "read the log",
		"F3", "F4", "F9 says", "F9 shows", "F9 lists", "lines say"
	};
	size_t				 k;
	int				 fields = 1, named = 1, here = 1;

	t = alert_table(&n);
	tally_check(n > 0, "the table has codes");
	for (i = 0; i < n; i++) {
		if (t[i].code == 0 || (i > 0 && t[i - 1].code >= t[i].code))
			order = 0;
		if (t[i].what == NULL || t[i].todo == NULL ||
		    t[i].what[0] == '\0' || t[i].todo[0] == '\0' ||
		    strlen(t[i].what) > BAND_COLS ||
		    strlen(t[i].todo) > BAND_COLS)
			lines = 0;
		/* The one dead end: swmdata, the monitor's own. */
		if (alert_dead(t[i].code) != (((t[i].code >> 16) & 0xff) ==
		    1 && ((t[i].code >> 24) & 0xf) == ALERT_S_DISK))
			dead = 0;
		/* D is 0 or 8; S, CC and EEEE none 0. */
		if ((t[i].code >> 28) % 8 != 0 ||
		    ((t[i].code >> 24) & 0xf) == 0 ||
		    ((t[i].code >> 16) & 0xff) == 0 ||
		    (t[i].code & 0xffff) == 0)
			fields = 0;
		if (alert_words(t[i].code) != &t[i])
			order = 0;
		if (strcmp(alert_sub_name(t[i].code), "?") == 0)
			named = 0;
		/*
		 * What happened and what to do, there: neither line sends
		 * the reader to another panel or the log for the why.
		 */
		for (k = 0; k < sizeof(away) / sizeof(away[0]); k++)
			if (strstr(t[i].what, away[k]) != NULL ||
			    strstr(t[i].todo, away[k]) != NULL)
				here = 0;
	}
	tally_check(here, "no line sends the reader elsewhere for the why");
	{
		const char	*s[3];
		size_t		 j;
		int		 terse = 1;

		for (i = 0; i < n; i++) {
			s[0] = t[i].what;
			s[1] = t[i].todo;
			s[2] = t[i].byol;
			for (j = 0; j < 3; j++) {
				if (s[j] == NULL || terse_line(s[j]))
					continue;
				fprintf(stderr, "    %#010x: %s\n",
				    t[i].code, s[j]);
				terse = 0;
			}
		}
		tally_check(terse, "every line a label: no a, an or the, no "
		    "parentheses, no end period");
	}
	tally_check(named, "each code's subsystem has a word (F4 says it)");
	tally_check(strcmp(alert_sub_name(ALERT_CODE(0, ALERT_S_GPU, 2, 2)),
	    "gpu") == 0 && strcmp(alert_sub_name(ALERT_CODE(0, 0xf, 1, 1)),
	    "?") == 0, "subsystem 8 is the gpu's; one with no word is ?");
	tally_check(order,
	    "in code order, each code once, none 0, each found by "
	    "its code");
	tally_check(lines,
	    "two lines each, none empty, none over 64 columns");
	tally_check(dead, "a dead end is swmdata's, and only swmdata's");
	tally_check(alert_rank(ALERT_SWMDATA_TWO) == 3 &&
	    alert_rank(ALERT_END_HOSTILE) == 2 &&
	    alert_rank(ALERT_END_FILTER) == 2 &&
	    alert_rank(ALERT_NET_HOSTILE) == 2 &&
	    alert_rank(ALERT_NET_FILTER) == 2 &&
	    alert_rank(ALERT_GPU_ROM_CHANGED_VM) == 2 &&
	    alert_rank(ALERT_GPU_ROM_CHANGED) == 1 &&
	    alert_rank(ALERT_NET_CRASH) == 1 &&
	    alert_rank(ALERT_NET_BACKOFF) == 1 &&
	    alert_rank(ALERT_NET_NO_NIC) == 1 &&
	    alert_rank(ALERT_SLEEP_REFUSED) == 1 &&
	    alert_rank(ALERT_DOM0_CRASH) == 1 &&
	    alert_rank(ALERT_CURSOR_PLANE) == 1 &&
	    alert_rank(ALERT_END_CRASH) == 1 && alert_rank(ALERT_LOST) == 1 &&
	    alert_rank(0) == 0 && alert_rank(0x05010001) == 0,
	    "rank: a dead end, then a hostile or filtered VM, then the rest; "
	    "none for no code");
	tally_check(strcmp(alert_name_kind(ALERT_CURSOR_PLANE),
	    "Output") == 0 &&
	    strcmp(alert_name_kind(ALERT_BUF_REFUSED), "Session") == 0 &&
	    strcmp(alert_name_kind(ALERT_SCREEN_NAMED), "Session") == 0,
	    "a name: an output's for the cursor plane, else a session's");
	tally_check(fields,
	    "each code's D is 0 or 8, and S, CC and EEEE none 0");
	tally_check(alert_words(0) == NULL && alert_words(0xffffffffU) == NULL,
	    "a code the table does not have has no words");
	{
		const struct alert_words	*bt;
		const char			*b;
		size_t				 bn, bk;
		int				 ok = 1, own = 0;

		bt = alert_table(&bn);
		for (bk = 0; bk < bn; bk++) {
			/* Every code, its own words or the dom0's. */
			b = alert_byol_todo(bt[bk].code);
			ok = ok && b != NULL;
			if (b == NULL)
				continue;
			if (b != bt[bk].todo)
				own++;
			if (strstr(b, "world") != NULL ||
			    strstr(b, "rescue") != NULL ||
			    strstr(b, "stick") != NULL ||
			    strstr(b, "F5") != NULL ||
			    strstr(b, "F9") != NULL ||
			    strstr(b, "F10") != NULL) {
				fprintf(stderr, "    %#010x: %s\n",
				    bt[bk].code, b);
				ok = 0;
			}
		}
		tally_check(ok && own > 0 && alert_byol_todo(ALERT_END_CRASH) !=
		    alert_words(ALERT_END_CRASH)->todo,
		    "byol's words, every code's: no world, rescue, stick or F "
		    "key");
		tally_check(alert_byol_todo(ALERT_LOST) ==
		    alert_words(ALERT_LOST)->todo && alert_byol_todo(0) == NULL,
		    "byol's words: the dom0's where byol has none of its own");
		tally_check(strcmp(alert_words(ALERT_NET_NIC_UNMEASURED)->todo,
		    "F9: measure") == 0 &&
		    strcmp(alert_byol_todo(ALERT_NET_NIC_UNMEASURED),
		    "update scrotwmos for release that measured it") == 0,
		    "a card not measured: F9 measures it on dom0; byol's "
		    "update");
		tally_check(strstr(alert_words(ALERT_NET_NIC_NO_GROUP)->what,
		    "no IOMMU group") != NULL &&
		    strstr(alert_words(ALERT_NET_NIC_NOT_HELD)->what,
		    "not held") != NULL &&
		    strstr(alert_words(ALERT_NET_NIC_NO_GROUP)->todo, "ACS") ==
		    NULL && strstr(alert_words(ALERT_NET_NIC_NOT_HELD)->todo,
		    "ACS") == NULL, "a NIC in no group, one not held: their "
		    "own words, not the shared group's ACS");
	}
}

/*
 * Every code alert.h defines, by hand: the table has words for each,
 * and no more.  A code added to the header and the table but not here
 * fails the count; one added here and not to the table fails its
 * lookup.  One added to the header alone is not caught: this list is
 * the header's, kept by hand.
 */
static void
defined_legs(void)
{
	static const uint32_t	defined[] = {
		ALERT_DISK_LINE, ALERT_HOTPLUG_PULLED,
		ALERT_END_HOSTILE, ALERT_END_CRASH, ALERT_END_REBOOT,
		ALERT_END_FILTER, ALERT_END_FAILED, ALERT_END_KILLED,
		ALERT_END_OOM, ALERT_END_UPLINK,
		ALERT_START_FAILED, ALERT_BUF_REFUSED, ALERT_BUF_NOMEM,
		ALERT_SPAWN_NOSESSION, ALERT_SPAWN_NODAEMON, ALERT_SPAWN_DOM0,
		ALERT_LOST,
		ALERT_NET_HOSTILE, ALERT_NET_CRASH, ALERT_NET_REBOOT,
		ALERT_NET_FILTER, ALERT_NET_FAILED, ALERT_NET_KILLED,
		ALERT_NET_STOPPED, ALERT_NET_OOM, ALERT_NET_KILL,
		ALERT_NET_BACKOFF,
		ALERT_NET_NO_NIC, ALERT_NET_NIC_GROUP, ALERT_NET_NIC_UNLISTED,
		ALERT_NET_NIC_REFUSED, ALERT_NET_NIC_GATE,
		ALERT_NET_NIC_UNMEASURED, ALERT_NET_NIC_IMPOSSIBLE,
		ALERT_NET_NIC_NO_GROUP, ALERT_NET_NIC_NOT_HELD,
		ALERT_NET_TIME_STEP, ALERT_NET_NIC_SETUP, ALERT_NET_NIC_TAKEN,
		ALERT_SLEEP_REFUSED, ALERT_BATTERY_LOW, ALERT_BATTERY_OFF,
		ALERT_BATTERY_UNREAD, ALERT_BATTERY_CAGE,
		ALERT_DOM0_CRASH, ALERT_CURSOR_PLANE, ALERT_DOM0_MONITOR,
		ALERT_USB_SHUT,
		ALERT_GPU_HELD, ALERT_GPU_TRANSLATE, ALERT_GPU_IRQ,
		ALERT_GPU_DIRECT, ALERT_GPU_RESET, ALERT_GPU_FIXED,
		ALERT_GPU_GROUP, ALERT_GPU_ATS,
		ALERT_GPU_NOT_GIVEN, ALERT_GPU_SHARED_OFF, ALERT_GPU_HANGS_OFF,
		ALERT_GPU_LOST, ALERT_GPU_HANG, ALERT_GPU_TAKEN,
		ALERT_SCREEN_ENDED, ALERT_SCREEN_BACKOFF, ALERT_SCREEN_NAMED,
		ALERT_SCREEN_OFF_GATE, ALERT_SCREEN_OFF_GPU,
		ALERT_GPU_ROM_NEW, ALERT_GPU_ROM_CHANGED,
		ALERT_GPU_ROM_CHANGED_VM, ALERT_GPU_ROM_UNREAD,
		ALERT_GPU_RECORD_BAD, ALERT_GPU_RESET_FAILED,
		ALERT_GPU_SETUP_FAILED, ALERT_GPU_HAND_TAKEN,
		ALERT_GPU_FD_LIVES, ALERT_GPU_WEDGED, ALERT_GPU_HANDOFF_FAILED,
		ALERT_GPU_LEFT,
		ALERT_SWMDATA_TWO, ALERT_SWMDATA_NONE, ALERT_SWMDATA_KEY,
		ALERT_SWMDATA_OPEN, ALERT_SWMDATA_DISK,
	};
	size_t			n, i;
	int			all = 1;

	(void)alert_table(&n);
	for (i = 0; i < sizeof(defined) / sizeof(defined[0]); i++) {
		if (alert_words(defined[i]) == NULL) {
			printf("    no words for #%08X\n",
			    (unsigned)defined[i]);
			all = 0;
		}
	}
	if (n != sizeof(defined) / sizeof(defined[0]))
		printf("    the table has %zu codes, alert.h %zu\n", n,
		    sizeof(defined) / sizeof(defined[0]));
	tally_check(all && n == sizeof(defined) / sizeof(defined[0]),
	    "every code alert.h defines has words, and the table no more");
}

static void
id_legs(void)
{
	char	id[ALERT_ID_LEN];

	alert_id(id, ALERT_SWMDATA_TWO, 1);
	tally_check(strcmp(id, "#81010001.00000001") == 0,
	    "the id: #DSCCEEEE.OOOOOOOO, dead end first");
	alert_id(id, ALERT_END_CRASH, 0xabcdef12U);
	tally_check(strcmp(id, "#02010003.ABCDEF12") == 0,
	    "the id: a recoverable code and its object");
	tally_check(alert_gpu_obj("0000:01:00.0", 0) == 0x00000100U &&
	    alert_gpu_obj("0001:ff:1f.7", 0) == 0x0001ffffU,
	    "a GPU's object: its address packed");
	tally_check(alert_gpu_obj("10000:e1:00.0",
	    4) == (ALERT_GPU_OBJ_INDEX | 5) &&
	    alert_gpu_obj("ffff:ff:1f.7", 0) == (ALERT_GPU_OBJ_INDEX | 1) &&
	    alert_gpu_obj("0000:00:00.0", 2) == (ALERT_GPU_OBJ_INDEX | 3) &&
	    alert_gpu_obj("bogus", 0) == (ALERT_GPU_OBJ_INDEX | 1),
	    "a GPU's object: past domain fffe, at 0, or no address, its "
	    "index + 1, never none");
	tally_check(alert_gpu_obj("0000:100:00.0",
	    0) == (ALERT_GPU_OBJ_INDEX | 1) &&
	    alert_gpu_obj("0000:01:20.0", 0) == (ALERT_GPU_OBJ_INDEX | 1) &&
	    alert_gpu_obj("0000:01:00.8", 0) == (ALERT_GPU_OBJ_INDEX | 1) &&
	    alert_gpu_obj("0000:01:00.0/", 0) == (ALERT_GPU_OBJ_INDEX | 1),
	    "a GPU's object: a bus, device or function out of range, or more "
	    "after it: not an address");
	tally_check(alert_gpu_obj("0000:01:00.0", 0xffff) == 0x00000100U &&
	    alert_gpu_obj("10000:e1:00.0", 15) == (ALERT_GPU_OBJ_INDEX | 16) &&
	    alert_gpu_obj("10000:e1:00.0", 16) == 0,
	    "a GPU's object: an index past the form is no object");
	tally_check(alert_gpu_obj_ok(0x00000100U) && alert_gpu_obj_ok(
	    ALERT_GPU_OBJ_INDEX | 1) && !alert_gpu_obj_ok(0) &&
	    !alert_gpu_obj_ok(ALERT_OBJ_NONE) &&
	    !alert_gpu_obj_ok(ALERT_GPU_OBJ_INDEX | 17) &&
	    !alert_gpu_obj_ok(ALERT_GPU_OBJ_INDEX),
	    "a GPU's object: either form, never 0 or none");
	alert_object(id, sizeof(id), ALERT_GPU_RESET, 0x00000100U);
	tally_check(strcmp(id, "gpu 0000:01:00.0") == 0,
	    "its words: the address");
	alert_object(id, sizeof(id), ALERT_GPU_RESET, ALERT_GPU_OBJ_INDEX | 5);
	tally_check(strcmp(id, "gpu 5") == 0, "its words: the GPU's number");
	alert_object(id, sizeof(id), ALERT_GPU_WEDGED,
	    0x00000100U);
	tally_check(strcmp(id, "gpu 0000:01:00.0") == 0,
	    "a hand-off alert: the GPU's address");
	alert_object(id, sizeof(id), ALERT_GPU_ROM_NEW, 0x00000100U);
	tally_check(strcmp(id, "gpu 0000:01:00.0") == 0,
	    "a hand-off alert: the GPU's address");
	alert_object(id, sizeof(id), ALERT_GPU_NOT_GIVEN, 3);
	tally_check(strcmp(id, "object 00000003") == 0,
	    "a VM's GPU not given: the session's object, not a GPU");
	alert_object(id, sizeof(id), ALERT_GPU_LOST, 0x00000100U);
	tally_check(strcmp(id, "object 00000100") == 0,
	    "a VM's GPU lost: the session's object, not a GPU");
	alert_object(id, sizeof(id), ALERT_END_CRASH, 3);
	tally_check(strcmp(id, "object 00000003") == 0,
	    "another's object: hex");
	alert_object(id, sizeof(id), ALERT_END_CRASH, ALERT_OBJ_NONE);
	tally_check(strcmp(id, "no object") == 0, "none: no object");
	alert_object(id, sizeof(id), ALERT_NET_OOM, 320);
	tally_check(strcmp(id, "its limit 320 MiB") == 0,
	    "the net VM out of memory: its limit");
}

/* An end with no out of memory kill counted, as most are. */
static uint32_t
end_of(int vm, int status)
{
	return (alert_for_end(vm, status, 0));
}

static uint32_t
trunk_end_of(int killed, int status)
{
	return (alert_for_trunk_end(killed, status, 0));
}

static void
end_legs(void)
{
	tally_check(end_of(1, EXITED(0)) == 0 &&
	    end_of(0, EXITED(0)) == 0, "a clean end raises nothing");
	tally_check(end_of(1,
	    EXITED(VMM_EXIT_HOSTILE)) == ALERT_END_HOSTILE &&
	    end_of(1, EXITED(VMM_EXIT_CRASH)) == ALERT_END_CRASH &&
	    end_of(1, EXITED(VMM_EXIT_REBOOT)) == ALERT_END_REBOOT,
	    "a VM's hostile, crash and reboot are named");
	tally_check(end_of(1,
	    EXITED(VMM_EXIT_FAILURE)) == ALERT_END_FAILED &&
	    end_of(0, EXITED(3)) == ALERT_END_FAILED,
	    "any other error, and a container's 3, is an error");
	tally_check(end_of(0,
	    EXITED(VMM_EXIT_HOSTILE)) == ALERT_END_FAILED,
	    "a container that exits as a hostile VM would is an error: only "
	    "a VMM names a hostile end");
	tally_check(end_of(0, SIGNALED(SIGKILL)) == ALERT_END_KILLED &&
	    end_of(1, SIGNALED(SIGSEGV)) == ALERT_END_KILLED,
	    "a signal is a kill");
	tally_check(alert_for_end(0, SIGNALED(SIGKILL), 1) == ALERT_END_OOM &&
	    alert_for_end(1, SIGNALED(SIGKILL), 1) == ALERT_END_OOM &&
	    alert_for_end(1, SIGNALED(SIGSEGV), 1) == ALERT_END_KILLED &&
	    alert_for_end(1, SIGNALED(SIGSYS), 1) == ALERT_END_FILTER &&
	    alert_for_end(1, EXITED(VMM_EXIT_CRASH), 1) == ALERT_END_CRASH,
	    "a SIGKILL its cgroup counts is out of memory; any other end is "
	    "its own");
	tally_check(alert_for_trunk_end(0, SIGNALED(SIGKILL), 1) ==
	    ALERT_NET_OOM && alert_for_trunk_end(1, SIGNALED(SIGKILL), 1) ==
	    ALERT_NET_KILL,
	    "the net VM out of memory is named, unless the monitor killed it");
	tally_check(end_of(1, SIGNALED(SIGSYS)) == ALERT_END_FILTER &&
	    end_of(1, CORED(SIGSYS)) == ALERT_END_FILTER,
	    "a VM's VMM killed by its filter (SIGSYS, core or not) is named");
	tally_check(end_of(0, SIGNALED(SIGSYS)) == ALERT_END_KILLED,
	    "a container's SIGSYS is a kill: only a VMM's filter is named");
	tally_check(end_of(0, STOPPED(SIGSTOP)) == 0 &&
	    end_of(1, STOPPED(SIGSTOP)) == 0,
	    "a stopped child is no end");
	tally_check(end_of(0, CONTINUED) == 0 &&
	    end_of(1, CONTINUED) == 0,
	    "a continued child is no end");
}

/* The net VM's ends: each told apart, none without a code. */
static void
trunk_end_legs(void)
{
	tally_check(trunk_end_of(1, SIGNALED(SIGKILL)) == ALERT_NET_KILL,
	    "net: the monitor's kill, which ended it, is its own");
	tally_check(trunk_end_of(1, EXITED(VMM_EXIT_CRASH)) ==
	    ALERT_NET_CRASH &&
	    trunk_end_of(1, SIGNALED(SIGSYS)) == ALERT_NET_FILTER,
	    "net: a kill of a VMM already dead of its own: that end, first");
	tally_check(trunk_end_of(0,
	    SIGNALED(SIGKILL)) == ALERT_NET_KILLED,
	    "net: a SIGKILL not the monitor's (the OOM killer) is a kill");
	tally_check(trunk_end_of(0, EXITED(0)) == ALERT_NET_STOPPED,
	    "net: an exit 0 is no clean end: the net VM stopped");
	tally_check(trunk_end_of(0, EXITED(VMM_EXIT_HOSTILE)) ==
	    ALERT_NET_HOSTILE &&
	    trunk_end_of(0, EXITED(VMM_EXIT_CRASH)) == ALERT_NET_CRASH &&
	    trunk_end_of(0, EXITED(VMM_EXIT_REBOOT)) ==
	    ALERT_NET_REBOOT &&
	    trunk_end_of(0, EXITED(VMM_EXIT_FAILURE)) ==
	    ALERT_NET_FAILED,
	    "net: its hostile, crash, reboot and error, as a VM's are named");
	tally_check(trunk_end_of(0,
	    SIGNALED(SIGSYS)) == ALERT_NET_FILTER &&
	    trunk_end_of(0, SIGNALED(SIGSEGV)) == ALERT_NET_KILLED,
	    "net: its filter's SIGSYS named, another signal a kill");
}

/* The page's next line into buf, its newline gone; 0 at the end. */
static int
next_line(FILE *f, char *buf, size_t len)
{
	if (fgets(buf, (int)len, f) == NULL)
		return (0);
	buf[strcspn(buf, "\n")] = '\0';
	return (1);
}

/* 1 when the doc's field is the C table's; else say so, and 0. */
static int
field_same(size_t row, const char *name, const char *doc, const char *c)
{
	if (strcmp(doc, c) == 0)
		return (1);
	printf("    row %zu, %s: the doc has \"%s\", the C table \"%s\"\n",
	    row, name, doc, c);
	return (0);
}

static void
doc_legs(const char *path)
{
	const struct alert_words	*t;
	FILE				*f;
	char				 line[1024], w[1024], d[1024];
	char				 want[32];
	size_t				 n, i = 0;
	int				 same = 1;

	t = alert_table(&n);
	if ((f = fopen(path, "r")) == NULL) {
		tally_check(0, "share/man/man7/scrotwmos.7 opens");
		return;
	}
	/* An alert is three lines: .It Li #CODE, what happened, what to do. */
	while (next_line(f, line, sizeof(line))) {
		if (strncmp(line, ".It Li #", 8) != 0)
			continue;
		if (i >= n || !next_line(f, w, sizeof(w)) ||
		    !next_line(f, d, sizeof(d))) {
			printf("    row %zu: %s\n", i, i >= n ? "extra" :
			    "cut short");
			same = 0;
			break;
		}
		(void)snprintf(want, sizeof(want), ".It Li #%08X",
		    (unsigned)t[i].code);
		same &= field_same(i, "code", line, want);
		same &= field_same(i, "what", w, t[i].what);
		same &= field_same(i, "todo", d, t[i].todo);
		i++;
	}
	(void)fclose(f);
	if (same && i != n)
		printf("    the doc has %zu rows, the C table %zu\n", i, n);
	tally_check(same && i == n,
	    "share/man/man7/scrotwmos.7's alert list is the C table");
}

int
main(int argc, char *argv[])
{
	tally_plan(51);
	printf("dom0 alerts: the code table, the id, a session's end, "
	    "the docs:\n");
	table_legs();
	defined_legs();
	id_legs();
	end_legs();
	trunk_end_legs();
	doc_legs(argc > 1 ? argv[1] : "../share/man/man7/scrotwmos.7");
	return (tally_done());
}
