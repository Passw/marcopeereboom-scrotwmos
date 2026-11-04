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
 * test_libtt -- libtt's homes kept apart (doc/design-libtt.md, "Why two
 * homes cannot mix"), through its API alone, with a fake host: the store
 * a scratch directory, each session's record a plain file in its
 * directory, no keys, no VM, no device (so no point is due: points are
 * test_travel's).  Three sessions' homes, each its own points: each
 * status shows its own and none of another's; F11's switch set for one
 * is written to its record alone; a delete drops its points alone; while
 * its child runs every other request waits; a home gone while its child
 * runs, its slot taken by another session, hands the new one nothing of
 * the job's; an open of a point not there, a close of none, and an open
 * with no session's namespace each refused, said; a page's or a look's
 * bad path, a look with no point or no key, refused.  No root; real
 * points, opened in their sessions, are test_libtt_root's.
 */

#include "lib/libtt/tt.h"
#include "tally.h"
#include "lib/libsession/mon_place.h"	/* PLACE_REC */
#include "lib/libsession/mon_points.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "libtt_host.h"

static char	store[] = "/var/tmp/test_libtt.XXXXXX";

static struct dmcrypt	dcs[TT_IMAGES];

/*
 * Session's home in slot, its image a file of the store's; share_gid the
 * share's group when the session is in it.
 */
static int
home_add_in(struct tt *t, int slot, const char *session, gid_t share_gid)
{
	struct tt_dev	d;
	char		p[PATH_MAX];

	memset(&dcs[slot], 0, sizeof(dcs[slot]));
	dcs[slot].loop_fd = -1;
	dcs[slot].loop_nr = -1;
	(void)snprintf(dcs[slot].node, sizeof(dcs[slot].node),
	    "/nonexistent/%s", session);
	(void)snprintf(p, sizeof(p), "%s/home-%s", store, session);
	if ((dcs[slot].img_fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC,
	    0600)) < 0)
		return (-1);
	d.slot = slot;
	d.uid = d.gid = 0;
	d.share_gid = share_gid;
	d.session = session;
	d.label = session;
	d.dc = &dcs[slot];
	d.reach = 0;
	return (tt_home_add(t, &d));
}

static int
home_add(struct tt *t, int slot, const char *session)
{
	return (home_add_in(t, slot, session, 0));
}

/* n points in session's directory, an hour apart, the newest an hour ago. */
static int
points_make(const char *session, int n)
{
	char	dir[KEYS_TT_DIR_LEN + 1], p[PATH_MAX], h[POINTS_HOUR_LEN + 1];
	time_t	now = time(NULL);
	int	i, fd;

	(void)fh_dir(NULL, session, dir);
	for (i = 1; i <= n; i++) {
		if (points_hour(now - now % 3600 - (time_t)i * 3600, h) != 0)
			return (-1);
		(void)snprintf(p, sizeof(p), "%s/%s/%s/%s", store,
		    POINTS_STORE_DIR, dir, h);
		if ((fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) < 0)
			return (-1);
		(void)close(fd);
	}
	return (0);
}

/* The files in session's directory: its points and its record. */
static int
dir_count(const char *session, const char *name)
{
	char		 dir[KEYS_TT_DIR_LEN + 1], p[PATH_MAX];
	struct stat	 st;
	int		 n = 0;
	time_t		 now = time(NULL);
	char		 h[POINTS_HOUR_LEN + 1];
	int		 i;

	(void)fh_dir(NULL, session, dir);
	if (name != NULL) {
		(void)snprintf(p, sizeof(p), "%s/%s/%s/%s", store,
		    POINTS_STORE_DIR, dir, name);
		return (stat(p, &st) == 0);
	}
	for (i = 1; i <= 8; i++) {
		(void)points_hour(now - now % 3600 - (time_t)i * 3600, h);
		(void)snprintf(p, sizeof(p), "%s/%s/%s/%s", store,
		    POINTS_STORE_DIR, dir, h);
		n += stat(p, &st) == 0;
	}
	return (n);
}

/* A libtt child reaped and handed back, then the tick that ends it. */
static int
child_end(struct tt *t)
{
	pid_t	pid;
	int	status;

	while ((pid = waitpid(-1, &status, 0)) < 0 && errno == EINTR)
		;
	if (pid < 0 || tt_reaped(t, pid, status) != 1)
		return (-1);
	tt_tick(t);
	return (0);
}

static void
cleanup(void)
{
	char	cmd[PATH_MAX + 16];

	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", store);
	(void)system(cmd);
}

int
main(void)
{
	static struct helper_tm_status	s;
	struct helper_disk_place	p;
	struct tt			*t;
	const char			*why;
	char				 pass[8] = "";

	tally_plan(38);
	setvbuf(stdout, NULL, _IOLBF, 0);
	fh_store = store;
	if (mkdtemp(store) == NULL || (t = tt_new(&fh, 1)) == NULL) {
		tally_check(0, "a scratch store and a tt");
		return (1);
	}
	tally_check(home_add(t, 0, "a") == 0 && home_add(t, 1, "b") == 0 &&
	    home_add(t, 2, "c") == 0, "three homes added, each a directory");
	tally_check(points_make("a", 3) == 0 && points_make("b", 1) == 0,
	    "a has 3 points, b has 1, c none");
	tt_tick(t);

	/* Each status its own home's alone. */
	tt_status(t, "a", 0, &s);
	tally_check(s.home == 1 && s.npoints == 3 && s.on == 1 &&
	    s.src == HELPER_TM_SRC_CONF, "a's status: its 3 points, on");
	tt_status(t, "b", 0, &s);
	tally_check(s.home == 1 && s.npoints == 1, "b's status: its 1 point");
	tt_status(t, "c", 0, &s);
	tally_check(s.home == 1 && s.npoints == 0, "c's status: none");
	tt_status(t, "zz", 0, &s);
	tally_check(s.home == 0 && s.npoints == 0,
	    "a session with no home: home 0, nothing else");
	tt_place_status(t, "zz", &p);
	tally_check(p.state == HELPER_PLACE_NONE && p.kind == 0,
	    "a session with no home: no place");

	/* The switch: b's record alone. */
	tally_check(tt_set(t, "b", 0, HELPER_TM_OFF, 0, 0, 0, "", pass,
	    &why) == 0,
	    "b's points off");
	tt_status(t, "b", 0, &s);
	tally_check(s.on == 0 && s.src == HELPER_TM_SRC_F11,
	    "b: off, set in F11");
	tt_status(t, "a", 0, &s);
	tally_check(s.on == 1 && s.src == HELPER_TM_SRC_CONF,
	    "a: still on, dom0.conf's");
	tally_check(dir_count("b", PLACE_REC) == 1 && dir_count("a",
	    PLACE_REC) ==
	    0 && dir_count("c", PLACE_REC) == 0,
	    "the switch written to b's record alone");
	tally_check(tt_set(t, "zz", 0, HELPER_TM_ON, 0, 0, 0, "", pass,
	    &why) == -1 &&
	    strcmp(why, "this session has no home image: no points") == 0,
	    "a session with no home: refused");

	/* An open: refused before any child, each why said. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_OPEN, 0, 0, 1, "", pass,
	    &why) == -1 &&
	    strcmp(why, "that point is not there any more") == 0,
	    "an open of an hour with no point: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_CLOSE, 0, 0, 0, "", pass,
	    &why) == -1 &&
	    strcmp(why, "no point is open") == 0,
	    "a close with none open: refused");
	tt_status(t, "a", 0, &s);
	tally_check(tt_set(t, "a", 0, HELPER_TM_OPEN, 0, 0,
	    (time_t)s.hours[0], "", pass, &why) == -1 &&
	    strcmp(why, "the session's namespace does "
	    "not open") == 0 && s.open_hour == 0 && s.open == HELPER_TM_OPEN_NONE,
	    "an open with no session's namespace: refused, none open");

	/* A page: a path refused by its parts, then none open. */
	{
		static struct helper_tm_rows	r;
		static const char *const	bad[] = { "/etc", "a/../b", "..",
						    ".", "a//b", "a/", NULL };
		int				i, ok = 1;

		for (i = 0; bad[i] != NULL; i++)
			ok = ok && tt_list(t, "a", 0, bad[i], 0, &r, &why) ==
			    -1 && strcmp(why, "not a path F11 asks for") == 0;
		tally_check(ok, "a page: an absolute path, a .. or . part, an "
		    "empty part, a trailing /: each refused");
		tally_check(tt_list(t, "a", 0, "Documents/x", 0, &r, &why) ==
		    -1 && strcmp(why, "no point is open") == 0 && r.n == 0,
		    "a page with no point open: refused, nothing");
		tally_check(tt_list(t, "zz", 0, "", 0, &r, &why) == -1 &&
		    strcmp(why, "this session has no home image: no points") ==
		    0, "a page of a session with no home: refused");
	}

	/* A look: a path refused, none of c's points, no key held. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "", pass,
	    &why) == -1 &&
	    strcmp(why, "not a path F11 asks for") == 0 &&
	    tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "x/../y", pass, &why) ==
	    -1 && strcmp(why, "not a path F11 asks for") == 0,
	    "a look with no path, or a .. in it: refused");
	tally_check(tt_set(t, "c", 0, HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    &why) == -1 && strcmp(why, "no points to look in") == 0,
	    "a look in a home with no points: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    &why) == -1 && strcmp(why, "the home's key is not held") == 0,
	    "a look with no home key held: refused, no child");
	tt_status(t, "a", 0, &s);
	tally_check(s.look == HELPER_TM_OPEN_NONE && s.nversions == 0,
	    "no look: none said, no versions");

	/* A delete: a's points alone, every other request waits on it. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, 2, 0, 0, "", pass,
	    &why) == -1 &&
	    strcmp(why, "the points changed: look again") == 0,
	    "a's delete with another count: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, 3, 0, 0, "", pass,
	    &why) == 0,
	    "a's 3 points deleted");
	tally_check(tt_set(t, "c", 0, HELPER_TM_ON, 0, 0, 0, "", pass,
	    &why) == -1 &&
	    strncmp(why, "busy", 4) == 0, "c waits while a's child runs");
	tally_check(child_end(t) == 0, "a's child reaped, its end taken");
	tt_status(t, "a", 0, &s);
	tally_check(dir_count("a", NULL) == 0 && s.npoints == 0 &&
	    s.last == POINTS_THINNED + 1, "a: its points gone, said");
	tt_status(t, "b", 0, &s);
	tally_check(dir_count("b", NULL) == 1 && s.npoints == 1 && s.last == 0,
	    "b: its point kept, a's end not its");

	/*
	 * b's delete; b goes while its child runs and d takes its slot:
	 * the job ends in b's directory, d is handed nothing of it.
	 */
	tally_check(tt_set(t, "b", 0, HELPER_TM_DELETE, 1, 0, 0, "", pass,
	    &why) == 0,
	    "b's point deleted");
	tally_check(tt_home_gone(t, 1) == 0 && home_add(t, 1, "d") == 0,
	    "b gone mid-job, d in its slot");
	tally_check(child_end(t) == 0, "b's child reaped");
	tt_tick(t);
	tt_status(t, "d", 0, &s);
	tally_check(dir_count("b", NULL) == 0 && s.home == 1 && s.last == 0 &&
	    s.npoints == 0, "b's point gone; d: no end of b's");
	tt_status(t, "b", 0, &s);
	tally_check(s.home == 0, "b gone: no status");

	/*
	 * The world's share (decision 32): an image of libtt's past the
	 * sessions', seen through a session in its group, which opens and
	 * looks in its points and nothing more.
	 */
	tt_status(t, "a", 1, &s);
	tally_check(s.home == 0 && !s.share_there && tt_set(t, "a", 1,
	    HELPER_TM_OPEN, 0, 0, 1, "", pass, &why) == -1 &&
	    strcmp(why, "this session has no share: no points of it") == 0,
	    "no share: no view of one, no open in it");
	tally_check(home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0 &&
	    home_add_in(t, 0, "a", 7) == 0 && points_make(TT_SHARE, 2) == 0,
	    "the share added, a in its group, two points of it");
	tt_tick(t);
	tt_status(t, "a", 1, &s);
	tally_check(s.home == 1 && s.share_there && s.npoints == 2 &&
	    s.place.kind == 0 && s.ndisks == 0,
	    "a's view of the share: its two points, no place, no disks");
	tt_status(t, "d", 1, &s);
	tally_check(s.home == 0 && !s.share_there,
	    "d, not in the share's group: no view of it");
	tally_check(tt_set(t, "a", 1, HELPER_TM_DELETE, 2, 0, 0, "", pass,
	    &why) == -1 && strstr(why, "the world's") != NULL &&
	    tt_set(t, "a", 1, HELPER_TM_OFF, 0, 0, 0, "", pass, &why) == -1 &&
	    strstr(why, "the world's") != NULL &&
	    dir_count(TT_SHARE, NULL) == 2,
	    "the share's points: not deleted or switched from a session");

	tt_stop(t);
	tt_free(t);
	cleanup();
	return (tally_done());
}
