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
 * bad path, a look with no point or no key, refused; an off and a
 * delete under a wrong password refused, the right one in its wait
 * refused too, then done; a session's start held while its point is
 * owed, let go past the bound, at its end, or with points off.  No
 * root; real points, opened in their sessions, are test_libtt_root's.
 */

#include "lib/libtt/tt.h"
#include "tally.h"
#include "lib/libsession/mon_place.h"	/* PLACE_REC */
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"	/* TM_NET_* */

#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "libtt_host.h"
#include "mem_holds.h"

static char	store[] = "/var/tmp/test_libtt.XXXXXX";

static struct dmcrypt	dcs[TT_IMAGES];

/* The next add's gate (tt_dev), the session's held start: 0 none. */
static int		add_gate;

/*
 * Session's home in slot, its image a file of the store's; share_gid the
 * share's group when the session is in it.
 */
static int
home_add_in(struct tt *t, int slot, const char *session, gid_t share_gid)
{
	struct tt_dev	d;
	char		p[PATH_MAX];

	memset(&d, 0, sizeof(d));
	d.vm = strcmp(session, "v") == 0;	/* v a VM session's disk */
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
	d.gate = add_gate;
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

/* session's record, read (r) or written; 0, or -1. */
static int
rec_io(const char *session, struct keys_place_rec *r, int put)
{
	char	dir[KEYS_TT_DIR_LEN + 1], p[PATH_MAX];
	int	fd, ok;

	(void)fh_dir(NULL, session, dir);
	(void)snprintf(p, sizeof(p), "%s/%s/%s/%s", store, POINTS_STORE_DIR,
	    dir, PLACE_REC);
	if ((fd = open(p, put ? O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC :
	    O_RDONLY | O_CLOEXEC, 0600)) < 0)
		return (-1);
	ok = put ? write(fd, r, sizeof(*r)) == (ssize_t)sizeof(*r) :
	    read(fd, r, sizeof(*r)) == (ssize_t)sizeof(*r);
	return (close(fd) == 0 && ok ? 0 : -1);
}

/*
 * A tick a minute past the homes' adds, once after an add: a home's copy
 * waits for its point of the hour no longer (a home here is never
 * mounted, so it takes none).  The skew moves on only when the clock has
 * not passed the minute yet, so the room rule's minute is not every tick.
 */
static uint64_t	past_at;

static void
tick_past(struct tt *t)
{
	if (past_at == 0) {
		fh_skew_ms += 61000;
		past_at = 1;
	}
	tt_tick(t);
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

/* A host holding its images (tt_host hold). */
static int
host_holds(void *arg)
{
	return (1);
}

/* s in a buffer of its own: tt_set wipes the password it is given. */
static char *
pw(const char *s)
{
	static char	b[16];

	(void)snprintf(b, sizeof(b), "%s", s);
	return (b);
}

/*
 * pw's unlock in a worker the test traces, its forks followed: each
 * child of the worker's looked at in its exit, its memory whole still,
 * for pw and for master.  1 when one ran and held neither there, 0 when
 * one held either, -1 none seen; the worker's own end in *wst (0: the
 * re-wrap children reaped and finished).
 */
static int
rewrap_traced(struct tt *t, const char *want, const char *master, int *wst)
{
	char	*pass;
	pid_t	w, pid;
	int	st, sig, n, seen = -1;

	*wst = -1;
	if ((w = fork()) < 0)
		return (-1);
	if (w == 0) {
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0 ||
		    raise(SIGSTOP) != 0)
			_exit(2);
		/*
		 * The password on a page no child has (MADV_WIPEONFORK), as
		 * byol's ttd keeps a client's (tt_byol_secret): the re-wrap
		 * child takes its own copy, or wraps under an empty one.
		 */
		if ((pass = mmap(NULL, 64, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED ||
		    madvise(pass, 64, MADV_WIPEONFORK) != 0)
			_exit(2);
		(void)strlcpy(pass, want, 64);
		tt_unlock(t, pass);
		explicit_bzero(pass, 64);
		for (n = 0; child_end(t) == 0; n++)
			;
		_exit(n > 0 ? 0 : 1);
	}
	if (waitpid(w, &st, 0) != w || !WIFSTOPPED(st) ||
	    ptrace(PTRACE_SETOPTIONS, w, NULL, (void *)(long)
	    (PTRACE_O_TRACEFORK | PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL)) !=
	    0) {
		(void)kill(w, SIGKILL);
		(void)waitpid(w, &st, 0);
		return (-1);
	}
	(void)ptrace(PTRACE_CONT, w, NULL, NULL);
	while ((pid = waitpid(-1, &st, __WALL)) > 0) {
		if (pid == w && !WIFSTOPPED(st)) {
			*wst = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
			break;
		}
		if (!WIFSTOPPED(st))
			continue;
		sig = WSTOPSIG(st);
		if (st >> 16 == PTRACE_EVENT_EXIT && pid != w)
			seen = mem_holds(pid, want) == 0 &&
			    mem_holds(pid, master) == 0 && seen != 0 ? 1 : 0;
		if (st >> 16 != 0 || sig == SIGSTOP || sig == SIGTRAP)
			sig = 0;
		(void)ptrace(PTRACE_CONT, pid, NULL, (void *)(long)sig);
	}
	return (seen);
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
	int				 n;
	char				 pass[8] = "";

	tally_plan(76);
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
	tt_place_status(t, "zz", 0, &p);
	tally_check(p.state == HELPER_PLACE_NONE && p.kind == 0,
	    "a session with no home: no place");

	/* A VM session's disk: its points, never opened or looked in here. */
	tally_check(home_add(t, 6, "v") == 0 && points_make("v", 2) == 0 &&
	    (tt_tick(t), tt_status(t, "v", 0, &s), s.home == 1 &&
	    s.vm == 1 && s.npoints == 2), "a VM's disk: its 2 points, F11 "
	    "told it is a VM's");
	tally_check(tt_set(t, "v", 0, HELPER_TM_OPEN, 0, 0, 1, "", pass, NULL,
	    &why) == -1 && strcmp(why, "a VM session's point is not mounted "
	    "in dom0") == 0 && tt_set(t, "v", 0, HELPER_TM_LOOK, 0, 0, 0,
	    "plan.txt", pass, NULL, &why) == -1 && strcmp(why, "a VM session's "
	    "point is not mounted in dom0") == 0, "a VM's point: no mount, no "
	    "look in dom0");

	/*
	 * The switch: off asks the screen's password, under its backoff;
	 * b's record alone.
	 */
	tally_check(tt_set(t, "b", 0, HELPER_TM_OFF, 0, 0, 0, "", pw("wrong"),
	    NULL, &why) == -1 && strcmp(why, "the password is wrong") == 0 &&
	    fh_wait && tt_set(t, "b", 0, HELPER_TM_OFF, 0, 0, 0, "",
	    pw(FH_PASS),
	    NULL, &why) == -1 && strcmp(why, "the password was wrong: "
	    "wait, then try again") == 0 && (tt_status(t, "b", 0, &s),
	    s.on == 1) && dir_count("b", PLACE_REC) == 0,
	    "b's off, a wrong password: refused, then the right one in the "
	    "wait refused too, nothing written");
	fh_wait = 0;	/* the wait over */
	tally_check(tt_set(t, "b", 0, HELPER_TM_OFF, 0, 0, 0, "", pw(FH_PASS),
	    NULL, &why) == 0,
	    "b's points off, its password right");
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
	tally_check(tt_set(t, "zz", 0, HELPER_TM_ON, 0, 0, 0, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "this session has no home image: no points") == 0,
	    "a session with no home: refused");

	/* F11's n and c: refused with points off; nothing to thin, said. */
	tally_check(tt_set(t, "b", 0, HELPER_TM_TAKE, 0, 0, 0, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "points are stopped: start them first") == 0,
	    "b's n, points stopped: refused");
	tt_status(t, "a", 0, &s);
	n = (int)s.npoints;
	tally_check(n > 0 && tt_set(t, "a", 0, HELPER_TM_CONSOLIDATE, 0, 0, 0,
	    "", pass, NULL, &why) == 0 && (tt_status(t, "a", 0, &s),
	    s.now == HELPER_TM_MAKE_DONE &&
	    s.now_mode == HELPER_TM_CONSOLIDATE && s.now_count == 0 &&
	    (int)s.npoints == n) && dir_count("a", NULL) == n,
	    "a's c, its points this day's: nothing to delete, done at once, "
	    "every one kept");

	/* An open: refused before any child, each why said. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_OPEN, 0, 0, 1, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "that point is not there any more") == 0,
	    "an open of an hour with no point: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_CLOSE, 0, 0, 1, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "that point is not mounted") == 0,
	    "an unmount of a point not mounted: refused");
	tt_status(t, "a", 0, &s);
	tally_check(tt_set(t, "a", 0, HELPER_TM_OPEN, 0, 0,
	    (time_t)s.hours[0], "", pass, NULL, &why) == -1 &&
	    strcmp(why, "the session's namespace does "
	    "not open") == 0 && !s.mounted[0] && s.open == HELPER_TM_OPEN_NONE,
	    "a mount with no session's namespace: refused, none mounted");

	/* A page: a path refused by its parts, then none mounted. */
	{
		static struct helper_tm_rows	r;
		static const char *const	bad[] = { "/etc", "a/../b", "..",
						    ".", "a//b", "a/", NULL };
		int				i, ok = 1;

		for (i = 0; bad[i] != NULL; i++)
			ok = ok && tt_list(t, "a", 0, 0, bad[i], 0, &r, &why) ==
			    -1 && strcmp(why, "not a path F11 asks for") == 0;
		tally_check(ok, "a page: an absolute path, a .. or . part, an "
		    "empty part, a trailing /: each refused");
		tally_check(tt_list(t, "a", 0, 0, "Documents/x", 0, &r, &why) ==
		    -1 && strcmp(why, "that point is not mounted") == 0 &&
		    r.n == 0, "a page of a point not mounted: refused, "
		    "nothing");
		tally_check(tt_list(t, "zz", 0, 0, "", 0, &r, &why) == -1 &&
		    strcmp(why, "this session has no home image: no points") ==
		    0, "a page of a session with no home: refused");
	}

	/* A look: a path refused, none of c's points, no key held. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "not a path F11 asks for") == 0 &&
	    tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "x/../y", pass,
	    NULL, &why) ==
	    -1 && strcmp(why, "not a path F11 asks for") == 0,
	    "a look with no path, or a .. in it: refused");
	tally_check(tt_set(t, "c", 0, HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    NULL, &why) == -1 && strcmp(why, "no points to look in") == 0,
	    "a look in a home with no points: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    NULL, &why) == -1 && strcmp(why, "the home's key is not held") == 0,
	    "a look with no home key held: refused, no child");
	tt_status(t, "a", 0, &s);
	tally_check(s.look == HELPER_TM_OPEN_NONE && s.nversions == 0,
	    "no look: none said, no versions");

	/* A delete: a's points alone, every other request waits on it. */
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, 2, 0, 0, "", pass, NULL,
	    &why) == -1 &&
	    strcmp(why, "the points changed: look again") == 0,
	    "a's delete with another count: refused");
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, 3, 0, 0, "",
	    pw("wrong"), NULL, &why) == -1 &&
	    strcmp(why, "the password is wrong") == 0 &&
	    fh_wait && tt_set(t, "a", 0, HELPER_TM_DELETE, 3, 0, 0, "",
	    pw(FH_PASS),
	    NULL, &why) == -1 && strcmp(why, "the password was wrong: "
	    "wait, then try again") == 0 && dir_count("a", NULL) == 3,
	    "a's delete, a wrong password: refused, then the wait; its points "
	    "kept");
	fh_wait = 0;
	tally_check(tt_set(t, "a", 0, HELPER_TM_DELETE, 3, 0, 0, "",
	    pw(FH_PASS), NULL, &why) == 0,
	    "a's 3 points deleted, its password right");
	tally_check(tt_set(t, "c", 0, HELPER_TM_ON, 0, 0, 0, "", pass, NULL,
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
	tally_check(tt_set(t, "b", 0, HELPER_TM_DELETE, 1, 0, 0, "",
	    pw(FH_PASS), NULL, &why) == 0,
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
	tally_check(tt_share_status(t, &p) == 0 && p.kind == 0,
	    "no share: the world has none to back up");
	tt_status(t, "a", 1, &s);
	tally_check(s.home == 0 && !s.share_there && tt_set(t, "a", 1,
	    HELPER_TM_OPEN, 0, 0, 1, "", pass, NULL, &why) == -1 &&
	    strcmp(why, "this session has no share: no points of it") == 0,
	    "no share: no view of one, no open in it");
	tally_check(home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0 &&
	    home_add_in(t, 0, "a", 7) == 0 && points_make(TT_SHARE, 2) == 0,
	    "the share added, a in its group, two points of it");
	tally_check(tt_share_status(t, &p) == 1 &&
	    p.state == HELPER_PLACE_NONE, "the share: the world has one, "
	    "its place a session's");
	tt_tick(t);
	tt_status(t, "a", 1, &s);
	tally_check(s.home == 1 && s.share_there && s.npoints == 2 &&
	    s.place.kind == 0 && s.ndisks == 0,
	    "a's view of the share: its two points, no place, no disks");
	tt_status(t, "d", 1, &s);
	tally_check(s.home == 0 && !s.share_there,
	    "d, not in the share's group: no view of it");
	tally_check(tt_set(t, "a", 1, HELPER_TM_DELETE, 2, 0, 0, "", pass, NULL,
	    &why) == -1 && strstr(why, "the world's") != NULL &&
	    tt_set(t, "a", 1, HELPER_TM_OFF, 0, 0, 0, "", pass,
	    NULL, &why) == -1 &&
	    strstr(why, "the world's") != NULL &&
	    dir_count(TT_SHARE, NULL) == 2,
	    "the share's points: not deleted or switched from a session");

	/*
	 * The share's place (decision 33): none while no session in its
	 * group has one; then a's, its record made beside a's: the same
	 * place, its own keys and label, a header the place's password
	 * opens; a's record as it was.
	 */
	{
		static struct keys_place_rec	ra, rs, was;
		struct keys_place		q;
		uint8_t				hk[KEYS_HOME_KEY_LEN];
		int				i, ok;

		for (i = 0; i < 8; i++)
			tick_past(t);
		tally_check(rec_io(TT_SHARE, &rs, 0) != 0,
		    "the share's place: none while no session has one");
		memset(&ra, 0, sizeof(ra));
		memset(hk, 0x33, sizeof(hk));
		ra.kind = KEYS_PLACE_NFS;
		/* a's points off: its round holds, the share's has its turn. */
		ra.flags = KEYS_PLACE_TM_SET;
		(void)snprintf(ra.addr, sizeof(ra.addr),
		    "nfs:198.51.100.2:/n/a");
		ok = keys_place_new(&ra.place, hk, "a-label") == 0 &&
		    keys_place_header(&ra.place, "pw", ra.hdr,
		    sizeof(ra.hdr)) == KEYS_PLACE_HDR_LEN &&
		    rec_io("a", &ra, 1) == 0;
		was = ra;
		/* The next boot adds the share again: its round at once. */
		ok = ok && home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
		past_at = 0;
		for (i = 0; i < 8 && rec_io(TT_SHARE, &rs, 0) != 0; i++)
			tick_past(t);
		tally_check(ok && rec_io(TT_SHARE, &rs, 0) == 0 &&
		    rs.kind == KEYS_PLACE_NFS &&
		    strcmp(rs.addr, ra.addr) == 0 && rs.anchor.copy[0] == '\0',
		    "the share's place: a's, its record made");
		tally_check(keys_place_open(rs.hdr, sizeof(rs.hdr), "pw",
		    NULL, &q) == 0 && strcmp(q.label, TT_SHARE) == 0 &&
		    q.home[0] == 0x5a && memcmp(q.manifest, ra.place.manifest,
		    sizeof(q.manifest)) != 0 && keys_place_verify(rs.hdr,
		    sizeof(rs.hdr), &rs.place) == 0,
		    "the share's header: the place's password opens it to "
		    "the share's own keys, key and label");
		tally_check(rec_io("a", &ra, 0) == 0 &&
		    memcmp(&ra, &was, sizeof(ra)) == 0,
		    "a's record as it was");
		/* Its round again, a's place the same: the share's kept. */
		was = rs;
		ok = home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
		past_at = 0;
		for (i = 0; i < 8; i++)
			tick_past(t);
		tally_check(ok && rec_io(TT_SHARE, &rs, 0) == 0 &&
		    memcmp(&rs, &was, sizeof(rs)) == 0,
		    "the share's place kept while a's is the same");
		/* a's place made anew elsewhere: the share's follows. */
		(void)snprintf(ra.addr, sizeof(ra.addr),
		    "nfs:198.51.100.3:/n/a");
		ok = keys_place_new(&ra.place, hk, "a-label") == 0 &&
		    keys_place_header(&ra.place, "pw2", ra.hdr,
		    sizeof(ra.hdr)) == KEYS_PLACE_HDR_LEN &&
		    rec_io("a", &ra, 1) == 0 &&
		    home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
		past_at = 0;
		for (i = 0; i < 8; i++)
			tick_past(t);
		tally_check(ok && rec_io(TT_SHARE, &rs, 0) == 0 &&
		    strcmp(rs.addr, ra.addr) == 0 &&
		    memcmp(rs.place.manifest, was.place.manifest,
		    sizeof(rs.place.manifest)) != 0 &&
		    keys_place_open(rs.hdr, sizeof(rs.hdr), "pw2", NULL,
		    &q) == 0 && strcmp(q.label, TT_SHARE) == 0,
		    "a's place moved: the share's made anew there, its "
		    "password the new place's");
		/*
		 * Both due, the last job a's: a's job first, the share's
		 * only once no session's is due.
		 */
		{
			struct helper_disk_place	pa, ps;
			time_t				t0, t1;

			/* a's points on: its job due, the share's after it. */
			ok = rec_io("a", &ra, 0) == 0;
			ra.flags = KEYS_PLACE_TM_SET | KEYS_PLACE_TM_ON;
			ok = ok && rec_io("a", &ra, 1) == 0 &&
			    home_add_in(t, 0, "a", 7) == 0;
			past_at = 0;
			tick_past(t);
			ok = ok && home_add_in(t, 0, "a", 7) == 0 &&
			    home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
			past_at = 0;
			tick_past(t);
			tt_place_status(t, "a", 0, &pa);
			tt_status(t, "a", 1, &s);
			ps = s.place;
			tally_check(ok && (pa.flags & HELPER_PLACE_F_NONET) &&
			    !(ps.flags & HELPER_PLACE_F_NONET),
			    "both due: a's job first, the share's waits");
			for (i = 0; i < 4; i++)
				tick_past(t);
			tt_status(t, "a", 1, &s);
			tally_check((s.place.flags & HELPER_PLACE_F_NONET) == 0,
			    "the share waits while a's job has not run");
			ok = tt_set(t, "a", 0, HELPER_TM_OFF, 0, 0, 0, "",
			    pw(FH_PASS), NULL, &why) == 0;
			for (i = 0; i < 4; i++)
				tick_past(t);
			tt_status(t, "a", 1, &s);
			tally_check(ok && (s.place.flags &
			    HELPER_PLACE_F_NONET) != 0,
			    "a's points off: the share's job its turn");
			/*
			 * y, after a by name, its own place's job never
			 * ending: the share's is a's, so y holds it up not.
			 */
			memset(&ra, 0, sizeof(ra));
			ra.kind = KEYS_PLACE_NFS;
			ra.flags = KEYS_PLACE_TM_SET | KEYS_PLACE_TM_ON;
			(void)snprintf(ra.addr, sizeof(ra.addr),
			    "nfs:198.51.100.9:/n/y");
			ok = home_add_in(t, 3, "y", 7) == 0 &&
			    rec_io("y", &ra, 1) == 0 &&
			    home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
			past_at = 0;
			for (i = 0; i < 6; i++)
				tick_past(t);
			tt_status(t, "a", 1, &s);
			tally_check(ok && (s.place.flags &
			    HELPER_PLACE_F_NONET) != 0, "another session's "
			    "place, its job not ended: the share's goes on");
			/*
			 * The share's job again, the network there this time
			 * (the VM never starts here): the world's file sealed
			 * for it under the share's key, its generation the
			 * job's time.
			 */
			t0 = time(NULL);
			fh_net = TM_NET_SWITCH;
			fh_worlds = 0;
			ok = home_add(t, TT_SHARE_SLOT, TT_SHARE) == 0;
			past_at = 0;
			for (i = 0; i < 64 && fh_worlds == 0; i++)
				tick_past(t);
			t1 = time(NULL);
			fh_net = TM_NET_NO;
			ok = ok && rec_io(TT_SHARE, &rs, 0) == 0 &&
			    keys_place_open(rs.hdr, sizeof(rs.hdr), NULL,
			    rs.place.master, &q) == 0;
			tally_check(ok && fh_worlds > 0 &&
			    memcmp(fh_world_key, q.home, sizeof(q.home)) == 0 &&
			    fh_world_gen >= (uint64_t)t0 &&
			    fh_world_gen <= (uint64_t)t1, "a job's world's "
			    "file: sealed under the key its header holds, its "
			    "generation the job's time (%d)", fh_worlds);

		}
		explicit_bzero(&q, sizeof(q));
	}

	/*
	 * A home just added, its place there, its point of the hour not
	 * taken yet (its session mounts it in a moment): its copy waits,
	 * so it never copies the hour before's point; past a minute, a
	 * home that took none (never mounted) copies what it has.
	 */
	{
		static struct keys_place_rec	rp;
		struct helper_disk_place	pp;
		int				i, ok;

		memset(&rp, 0, sizeof(rp));
		rp.kind = KEYS_PLACE_NFS;
		(void)snprintf(rp.addr, sizeof(rp.addr),
		    "nfs:198.51.100.7:/n/p");
		ok = home_add_in(t, 5, "p", 0) == 0 && rec_io("p", &rp, 1) == 0;
		for (i = 0; i < 6; i++)
			tt_tick(t);
		tt_place_status(t, "p", 0, &pp);
		tally_check(ok && !(pp.flags & HELPER_PLACE_F_NONET),
		    "a home just added: its copy waits for its hour's point");
		fh_skew_ms += 61000;
		for (i = 0; i < 6; i++)
			tt_tick(t);
		tt_place_status(t, "p", 0, &pp);
		tally_check((pp.flags & HELPER_PLACE_F_NONET) != 0,
		    "a minute on, no point taken: its copy goes on");
	}

	/*
	 * v, a VM session's disk, its own place: its job's world's file
	 * sealed under the disk's own key, the one its header holds, not a
	 * home's; ttvm before it holding its port a moment, the job
	 * waits for it and goes on.
	 */
	{
		static struct keys_place_rec	rv;
		int				i, ok;

		memset(&rv, 0, sizeof(rv));
		rv.kind = KEYS_PLACE_NFS;
		rv.flags = KEYS_PLACE_TM_SET | KEYS_PLACE_TM_ON;
		(void)snprintf(rv.addr, sizeof(rv.addr),
		    "nfs:198.51.100.8:/n/v");
		memset(fh_image, 0x6b, sizeof(fh_image));
		fh_image_on = 1;
		ok = keys_place_new(&rv.place, fh_image, "v-label") == 0 &&
		    keys_place_header(&rv.place, "pw", rv.hdr,
		    sizeof(rv.hdr)) == KEYS_PLACE_HDR_LEN &&
		    rec_io("v", &rv, 1) == 0 && home_add(t, 6, "v") == 0;
		fh_net = TM_NET_SWITCH;
		fh_net_busy = 2;
		fh_worlds = 0;
		past_at = 0;
		for (i = 0; i < 64 && fh_worlds == 0; i++) {
			fh_skew_ms += 2001;
			tick_past(t);
		}
		fh_net = TM_NET_NO;
		fh_image_on = 0;
		tally_check(ok && fh_net_busy == 0 && fh_worlds > 0 &&
		    memcmp(fh_world_key, fh_image, sizeof(fh_image)) == 0,
		    "a VM's disk's job, past a port ttvm before held: "
		    "the world's file under the disk's own key, its header's");
		fh_net_busy = 0;
		explicit_bzero(&rv, sizeof(rv));
	}

	/*
	 * v's place's record, its own here, its master known, its header
	 * under another password than an unlock gives: the re-wrap child,
	 * followed to its exit, holds neither the password nor that master;
	 * the record pending, the old master kept, the next generation; its
	 * new header opens by the password, the caller's on a WIPEONFORK
	 * page.
	 */
	{
		static struct keys_place_rec	rw;
		static const char		mk[] =
		    "re-wrap's place master, 32 bytes";
		struct keys_place		q;
		uint64_t			gen;
		int				ok, seen, wst = -1;

		memset(&rw, 0, sizeof(rw));
		rw.kind = KEYS_PLACE_NFS;
		(void)snprintf(rw.addr, sizeof(rw.addr),
		    "nfs:198.51.100.8:/n/v");
		memset(fh_image, 0x6b, sizeof(fh_image));
		ok = keys_place_new(&rw.place, fh_image, "v-label") == 0;
		memcpy(rw.place.master, mk, sizeof(rw.place.master));
		gen = rw.place.gen;
		ok = ok && keys_place_header(&rw.place, "pw", rw.hdr,
		    sizeof(rw.hdr)) == KEYS_PLACE_HDR_LEN &&
		    rec_io("v", &rw, 1) == 0;
		explicit_bzero(&rw, sizeof(rw));
		fh_image_on = 1;
		fh_screen_on = 1;
		seen = ok ? rewrap_traced(t, "a new unlock pass", mk, &wst) :
		    -1;
		tally_check(seen == 1, "the re-wrap child, at its exit, holds "
		    "neither the password nor the place master");
		ok = wst == 0 && rec_io("v", &rw, 0) == 0 &&
		    (rw.flags & KEYS_PLACE_PENDING) &&
		    rw.place.gen == gen + 1 && memcmp(rw.old, mk,
		    sizeof(rw.old)) == 0;
		tally_check(ok, "its record pending: the old master kept, the "
		    "next generation");
		tally_check(ok && keys_place_open(rw.hdr, sizeof(rw.hdr),
		    "a new unlock pass", NULL, &q) == 0,
		    "its new header opens by the password, which the caller "
		    "held on a WIPEONFORK page");
		explicit_bzero(&q, sizeof(q));
		fh_screen_on = 0;
		fh_image_on = 0;
		explicit_bzero(&rw, sizeof(rw));
	}

	/*
	 * A stopped session (one the world names, not running): its place
	 * from its record, read once and kept; read again once it ran.
	 */
	{
		struct keys_place_rec	r;
		char			dir[KEYS_TT_DIR_LEN + 1], d[PATH_MAX];
		char			rp[PATH_MAX];
		int			fd;

		(void)fh_dir(NULL, "e", dir);
		(void)snprintf(d, sizeof(d), "%s/%s/%s", store,
		    POINTS_STORE_DIR, dir);
		memset(&r, 0, sizeof(r));
		r.kind = KEYS_PLACE_USB;
		(void)snprintf(r.addr, sizeof(r.addr), "usb:6e1c/backups");
		(void)snprintf(r.anchor.hour, sizeof(r.anchor.hour),
		    "20261028T10Z");
		tt_place_stopped(t, "f", NULL, &p);
		tally_check(p.kind == 0 && p.state == HELPER_PLACE_NONE,
		    "a stopped session with no directory: no place");
		tally_check(mkdir(d, 0700) == 0 && rec_io("e", &r, 1) == 0 &&
		    (tt_place_stopped(t, "e", NULL, &p), p.kind ==
		    KEYS_PLACE_USB && p.state == HELPER_PLACE_ABSENT &&
		    strcmp(p.last, "20261028T10Z") == 0 &&
		    strcmp(p.addr, "usb:6e1c/backups") == 0 &&
		    p.dev[0] == '\0'),
		    "a stopped session's record: its place, its address, its "
		    "newest copy; no device");
		(void)snprintf(r.anchor.hour, sizeof(r.anchor.hour),
		    "20261028T11Z");
		tally_check(rec_io("e", &r, 1) == 0 && (tt_place_stopped(t,
		    "e", NULL, &p), strcmp(p.last, "20261028T10Z") == 0) &&
		    home_add(t, 20, "e") == 0 && tt_home_gone(t, 20) == 0 &&
		    (tt_place_stopped(t, "e", NULL, &p),
		    strcmp(p.last, "20261028T11Z") == 0),
		    "its record read once, kept; read again after it ran");
		tt_place_stopped(t, "zz", "zz-root", &p);
		tally_check(p.kind == 0, "a stopped container's root with no "
		    "record: no place");
		/* A root's record: its own directory, as tt_home_add makes. */
		r.flags = KEYS_PLACE_PENDING;
		(void)fh_dir(NULL, "root:e-root", dir);
		(void)snprintf(d, sizeof(d), "%s/%s/%s", store,
		    POINTS_STORE_DIR, dir);
		tally_check(mkdir(d, 0700) == 0 && rec_io("root:e-root", &r,
		    1) == 0 && (tt_place_stopped(t, "e", "e-root", &p),
		    p.kind == KEYS_PLACE_USB && strcmp(p.last,
		    "20261028T11Z") == 0 && (p.flags & HELPER_PLACE_F_OLDHDR)),
		    "a stopped container's root: its own record, under an old "
		    "password said");
		/* A record that does not open: failed, read again later. */
		(void)fh_dir(NULL, "g", dir);
		(void)snprintf(d, sizeof(d), "%s/%s/%s/%s", store,
		    POINTS_STORE_DIR, dir, PLACE_REC);
		(void)snprintf(rp, sizeof(rp), "%s/%s/%s", store,
		    POINTS_STORE_DIR, dir);
		tally_check(mkdir(rp, 0700) == 0 && (fd = open(d, O_WRONLY |
		    O_CREAT | O_CLOEXEC, 0600)) >= 0 &&
		    write(fd, "x", 1) == 1 && close(fd) == 0 &&
		    (tt_place_stopped(t, "g", NULL, &p),
		    p.state == HELPER_PLACE_DONE && p.code == PLACE_FAILED) &&
		    rec_io("g", &r, 1) == 0 && (tt_place_stopped(t, "g", NULL,
		    &p), p.state == HELPER_PLACE_DONE) && home_add(t, 21,
		    "g") == 0 && tt_home_gone(t, 21) == 0 &&
		    (tt_place_stopped(t, "g", NULL, &p),
		    p.state == HELPER_PLACE_ABSENT),
		    "a stopped session's record that does not open: failed, "
		    "said once and kept; once it ran, read again");
	}

	/*
	 * A session's start held for its home's point of the hour (tt_dev's
	 * gate): held while its point is owed (here never taken: its home
	 * never mounts), let go past the bound, said; closed when its
	 * session goes first; with points off, let go at once.
	 */
	{
		struct tt	*off;
		int		 sv[2], ok;
		char		 go;

		ok = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
		    sv) == 0;
		add_gate = ok ? sv[0] : 0;
		ok = ok && home_add(t, 22, "h") == 0;
		add_gate = 0;
		tt_tick(t);
		tally_check(ok && recv(sv[1], &go, 1, MSG_DONTWAIT) == -1 &&
		    errno == EAGAIN, "a session whose point is owed: held at "
		    "its start");
		fh_skew_ms += 16000;	/* past the gate's 15 s, in the point's 60 */
		tt_tick(t);
		tally_check(ok && recv(sv[1], &go, 1, MSG_DONTWAIT) == 1 &&
		    recv(sv[1], &go, 1, MSG_DONTWAIT) == 0, "past its bound "
		    "with no point: let go, said");
		(void)close(sv[1]);
		(void)tt_home_gone(t, 22);

		ok = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
		    sv) == 0;
		add_gate = ok ? sv[0] : 0;
		ok = ok && home_add(t, 22, "h") == 0;
		add_gate = 0;
		tally_check(ok && tt_home_gone(t, 22) == 0 && recv(sv[1], &go,
		    1, MSG_DONTWAIT) == 0, "its session gone first: its gate "
		    "closed, nothing waits");
		(void)close(sv[1]);

		ok = (off = tt_new(&fh, 0)) != NULL && socketpair(AF_UNIX,
		    SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0;
		add_gate = ok ? sv[0] : 0;
		ok = ok && home_add(off, 23, "i") == 0;
		add_gate = 0;
		tt_tick(off);
		tally_check(ok && recv(sv[1], &go, 1, MSG_DONTWAIT) == 1,
		    "points off: no point owed, no wait");
		(void)close(sv[1]);
		tt_free(off);
	}

	/* A host that waits on libtt: its next tick, its fds, its hold. */
	{
		struct tt_host		 hh = fh;
		struct itimerspec	 its;
		struct pollfd		 pfd[TT_FDS];
		struct tt		*held;
		uint64_t		 now = fh.now_ms(fh.arg), idle;
		int			 ok;

		tt_tick(t);
		tally_check(tt_next_ms(t) >= now &&
		    tt_fds(t, pfd, TT_FDS) == 1 &&
		    timerfd_gettime(pfd[0].fd, &its) == 0 &&
		    its.it_value.tv_sec + (its.it_value.tv_nsec != 0) > 0 &&
		    its.it_value.tv_sec < 3600, "idle: no tick due before now, "
		    "one fd, the hour's timer set within the hour");
		/* A command's work (an on's point): its tick due at once. */
		idle = tt_next_ms(t);
		tally_check(tt_set(t, "c", 0, HELPER_TM_ON, 0, 0, 0, "", pass,
		    NULL, &why) == 0 && tt_next_ms(t) == fh.now_ms(fh.arg) &&
		    (tt_tick(t), tt_next_ms(t) == idle), "a command taken: "
		    "the next tick due now, then as it was");
		hh.hold = host_holds;
		ok = (held = tt_new(&hh, 1)) != NULL &&
		    home_add(held, 24, "j") == 0;
		tt_tick(held);
		tally_check(ok && tt_set(held, "j", 0, HELPER_TM_TAKE, 0, 0, 0,
		    "", pass, NULL, &why) == -1 && strcmp(why, "busy: the host "
		    "holds the image; try again in a minute") == 0,
		    "the host's hold: no point taken, busy said");
		tt_free(held);
	}

	tt_stop(t);
	tt_free(t);
	cleanup();
	return (tally_done());
}
