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
 * bad path, a look with no point or no key, refused.  No root.
 */

#include "lib/libtt/tt.h"
#include "lib/libsession/mon_place.h"	/* PLACE_REC */
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"	/* TM_NET_* */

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

static int	tests, failures;
static char	store[] = "/var/tmp/test_libtt.XXXXXX";

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
	fflush(stdout);
}

/* The fake host: every answer fixed, the record a plain struct. */
static uint64_t
fh_now_ms(void *arg)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static int
fh_yes(void *arg)
{
	return (1);
}

static int
fh_no(void *arg)
{
	return (0);
}

static int
fh_store_open(void *arg)
{
	return (open(store, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

static int
fh_store_one(void *arg, time_t *t)
{
	*t = 1;
	return (0);
}

static void
fh_none(void *arg)
{
}

static int
fh_record(void *arg, int dfd, const char *dir, struct keys_place_rec *r)
{
	ssize_t	n;
	int	fd;

	memset(r, 0, sizeof(*r));
	if ((fd = openat(dfd, PLACE_REC, O_RDONLY | O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	n = read(fd, r, sizeof(*r));
	(void)close(fd);
	if (n != (ssize_t)sizeof(*r))
		return (-1);
	return (r->kind == KEYS_PLACE_NONE ? 1 : 0);
}

static int
fh_record_put(void *arg, int dfd, const char *dir,
    const struct keys_place_rec *r)
{
	int	fd, ok;

	if ((fd = openat(dfd, PLACE_REC, O_WRONLY | O_CREAT | O_TRUNC |
	    O_CLOEXEC, 0600)) < 0)
		return (-1);
	ok = write(fd, r, sizeof(*r)) == (ssize_t)sizeof(*r);
	return (close(fd) == 0 && ok ? 0 : -1);
}

static int
fh_reseal(void *arg, int dfd, const char *dir)
{
	return (0);
}

static struct keys_place_rec	fh_scratch;

static struct keys_place_rec *
fh_record_scratch(void *arg)
{
	return (&fh_scratch);
}

/* A session's directory: its name in hex, zeros after, 32 digits. */
static int
fh_dir(void *arg, const char *session, char *out)
{
	unsigned char	b[KEYS_TT_DIR_LEN / 2];
	size_t		i;

	memset(b, 0, sizeof(b));
	(void)strncpy((char *)b, session, sizeof(b));
	for (i = 0; i < sizeof(b); i++)
		(void)snprintf(out + 2 * i, 3, "%02x", b[i]);
	return (0);
}

static int
fh_adopt(void *arg, int dfd, const char *dir, const char *label)
{
	return (0);
}

static int
fh_key(void *arg, uint8_t *out, size_t len)
{
	return (-1);
}

static int
fh_check(void *arg, const char *pass, int *throttled)
{
	*throttled = 0;
	return (0);
}

static const char	*fh_sessions[] = { "a", "b", "c", "d" };

static const char *
fh_label(void *arg, size_t i, const char **session)
{
	if (i >= sizeof(fh_sessions) / sizeof(fh_sessions[0]))
		return (NULL);
	*session = fh_sessions[i];
	return (fh_sessions[i]);
}

/* No session's namespace: an open goes no further than the check. */
static int
fh_session_ns(void *arg, const char *session)
{
	return (-1);
}

static int
fh_vm_net(void *arg, uint32_t kind, int reach, int *busy, int *wait)
{
	*busy = *wait = 0;
	return (TM_NET_NO);
}

static pid_t
fh_vm_start(void *arg, int dfd, int pfd, int reach, int *bus)
{
	return (-1);
}

static void
fh_vm_reaped(void *arg, int child)
{
}

static const struct tt_host	fh = {
	.now_ms = fh_now_ms,
	.clock_synced = fh_yes,
	.quitting = fh_no,
	.store_open = fh_store_open,
	.store_one = fh_store_one,
	.store_put = fh_none,
	.keys_ready = fh_yes,
	.record = fh_record,
	.record_put = fh_record_put,
	.record_reseal = fh_reseal,
	.record_scratch = fh_record_scratch,
	.dir = fh_dir,
	.adopt = fh_adopt,
	.home_key = fh_key,
	.screen_hash = fh_key,
	.screen_check = fh_check,
	.session_ns = fh_session_ns,
	.label = fh_label,
	.vm_net = fh_vm_net,
	.vm_start = fh_vm_start,
	.vm_reaped = fh_vm_reaped,
	.vm_end = fh_none,
};

static struct dmcrypt	dcs[TT_HOMES];

/* Session's home in slot, its image a file of the store's. */
static int
home_add(struct tt *t, int slot, const char *session)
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
	d.session = session;
	d.label = session;
	d.dc = &dcs[slot];
	d.reach = 0;
	return (tt_home_add(t, &d));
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

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (mkdtemp(store) == NULL || (t = tt_new(&fh, 1)) == NULL) {
		check(0, "a scratch store and a tt");
		return (1);
	}
	check(home_add(t, 0, "a") == 0 && home_add(t, 1, "b") == 0 &&
	    home_add(t, 2, "c") == 0, "three homes added, each a directory");
	check(points_make("a", 3) == 0 && points_make("b", 1) == 0,
	    "a has 3 points, b has 1, c none");
	tt_tick(t);

	/* Each status its own home's alone. */
	tt_status(t, "a", &s);
	check(s.home == 1 && s.npoints == 3 && s.on == 1 &&
	    s.src == HELPER_TM_SRC_CONF, "a's status: its 3 points, on");
	tt_status(t, "b", &s);
	check(s.home == 1 && s.npoints == 1, "b's status: its 1 point");
	tt_status(t, "c", &s);
	check(s.home == 1 && s.npoints == 0, "c's status: none");
	tt_status(t, "zz", &s);
	check(s.home == 0 && s.npoints == 0,
	    "a session with no home: home 0, nothing else");
	tt_place_status(t, "zz", &p);
	check(p.state == HELPER_PLACE_NONE && p.kind == 0,
	    "a session with no home: no place");

	/* The switch: b's record alone. */
	check(tt_set(t, "b", HELPER_TM_OFF, 0, 0, 0, "", pass, &why) == 0,
	    "b's points off");
	tt_status(t, "b", &s);
	check(s.on == 0 && s.src == HELPER_TM_SRC_F11, "b: off, set in F11");
	tt_status(t, "a", &s);
	check(s.on == 1 && s.src == HELPER_TM_SRC_CONF,
	    "a: still on, dom0.conf's");
	check(dir_count("b", PLACE_REC) == 1 && dir_count("a", PLACE_REC) ==
	    0 && dir_count("c", PLACE_REC) == 0,
	    "the switch written to b's record alone");
	check(tt_set(t, "zz", HELPER_TM_ON, 0, 0, 0, "", pass, &why) == -1 &&
	    strcmp(why, "this session has no home image: no points") == 0,
	    "a session with no home: refused");

	/* An open: refused before any child, each why said. */
	check(tt_set(t, "a", HELPER_TM_OPEN, 0, 0, 1, "", pass, &why) == -1 &&
	    strcmp(why, "that point is not there any more") == 0,
	    "an open of an hour with no point: refused");
	check(tt_set(t, "a", HELPER_TM_CLOSE, 0, 0, 0, "", pass, &why) == -1 &&
	    strcmp(why, "no point is open") == 0,
	    "a close with none open: refused");
	tt_status(t, "a", &s);
	check(tt_set(t, "a", HELPER_TM_OPEN, 0, 0, (time_t)s.hours[0], "",
	    pass, &why) == -1 && strcmp(why, "the session's namespace does "
	    "not open") == 0 && s.open_hour == 0 && s.open == HELPER_TM_OPEN_NONE,
	    "an open with no session's namespace: refused, none open");

	/* A page: a path refused by its parts, then none open. */
	{
		static struct helper_tm_rows	r;
		static const char *const	bad[] = { "/etc", "a/../b", "..",
						    ".", "a//b", "a/", NULL };
		int				i, ok = 1;

		for (i = 0; bad[i] != NULL; i++)
			ok = ok && tt_list(t, "a", bad[i], 0, &r, &why) == -1 &&
			    strcmp(why, "not a path F11 asks for") == 0;
		check(ok, "a page: an absolute path, a .. or . part, an "
		    "empty part, a trailing /: each refused");
		check(tt_list(t, "a", "Documents/x", 0, &r, &why) == -1 &&
		    strcmp(why, "no point is open") == 0 && r.n == 0,
		    "a page with no point open: refused, nothing");
		check(tt_list(t, "zz", "", 0, &r, &why) == -1 &&
		    strcmp(why, "this session has no home image: no points") ==
		    0, "a page of a session with no home: refused");
	}

	/* A look: a path refused, none of c's points, no key held. */
	check(tt_set(t, "a", HELPER_TM_LOOK, 0, 0, 0, "", pass, &why) == -1 &&
	    strcmp(why, "not a path F11 asks for") == 0 &&
	    tt_set(t, "a", HELPER_TM_LOOK, 0, 0, 0, "x/../y", pass, &why) ==
	    -1 && strcmp(why, "not a path F11 asks for") == 0,
	    "a look with no path, or a .. in it: refused");
	check(tt_set(t, "c", HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    &why) == -1 && strcmp(why, "no points to look in") == 0,
	    "a look in a home with no points: refused");
	check(tt_set(t, "a", HELPER_TM_LOOK, 0, 0, 0, "plan.txt", pass,
	    &why) == -1 && strcmp(why, "the home's key is not held") == 0,
	    "a look with no home key held: refused, no child");
	tt_status(t, "a", &s);
	check(s.look == HELPER_TM_OPEN_NONE && s.nversions == 0,
	    "no look: none said, no versions");

	/* A delete: a's points alone, every other request waits on it. */
	check(tt_set(t, "a", HELPER_TM_DELETE, 2, 0, 0, "", pass, &why) == -1 &&
	    strcmp(why, "the points changed: look again") == 0,
	    "a's delete with another count: refused");
	check(tt_set(t, "a", HELPER_TM_DELETE, 3, 0, 0, "", pass, &why) == 0,
	    "a's 3 points deleted");
	check(tt_set(t, "c", HELPER_TM_ON, 0, 0, 0, "", pass, &why) == -1 &&
	    strncmp(why, "busy", 4) == 0, "c waits while a's child runs");
	check(child_end(t) == 0, "a's child reaped, its end taken");
	tt_status(t, "a", &s);
	check(dir_count("a", NULL) == 0 && s.npoints == 0 &&
	    s.last == POINTS_THINNED + 1, "a: its points gone, said");
	tt_status(t, "b", &s);
	check(dir_count("b", NULL) == 1 && s.npoints == 1 && s.last == 0,
	    "b: its point kept, a's end not its");

	/*
	 * b's delete; b goes while its child runs and d takes its slot:
	 * the job ends in b's directory, d is handed nothing of it.
	 */
	check(tt_set(t, "b", HELPER_TM_DELETE, 1, 0, 0, "", pass, &why) == 0,
	    "b's point deleted");
	check(tt_home_gone(t, 1) == 0 && home_add(t, 1, "d") == 0,
	    "b gone mid-job, d in its slot");
	check(child_end(t) == 0, "b's child reaped");
	tt_tick(t);
	tt_status(t, "d", &s);
	check(dir_count("b", NULL) == 0 && s.home == 1 && s.last == 0 &&
	    s.npoints == 0, "b's point gone; d: no end of b's");
	tt_status(t, "b", &s);
	check(s.home == 0, "b gone: no status");

	tt_stop(t);
	tt_free(t);
	cleanup();
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
