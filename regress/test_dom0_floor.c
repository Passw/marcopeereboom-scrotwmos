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
 * test_dom0_floor -- dom0's floor (lib/libsession/session.c,
 * session_dom0_floor; doc/design-vmm-gfx.md, "Bounds") on a tree of plain
 * files laid as cgroup v2 lays a root: the memory controller asked at
 * the root, dom0's memory.min SESSION_DOM0_MEM_MIN, scrotwm-gfx's
 * memory.max the host's memory less it, the pid in dom0's cgroup.procs;
 * a host not above the floor refused, nothing written.
 *
 * test_dom0_floor -r dir, as root in a runbox (check-root): the floor on
 * a cgroup of the box's, host, as the host's root: its memory.max
 * HOST_MEM, the floor and HOG_ROOM, and no swap.  dom0 a child holding
 * DOM0_CACHE of clean page cache of a file in dir (a disk's, never a
 * tmpfs's), a vmm-gfx a child under scrotwm-gfx that fills anonymous
 * memory until it is killed.  First with no floor, the control: the
 * hog fills the box and dom0's page cache is reclaimed (memory.stat
 * pgsteal), the hog killed at the host's bound.  Then with
 * session_dom0_floor: the hog killed at scrotwm-gfx's memory.max (its
 * memory.events.local oom), dom0 never reclaimed -- memory.events low 0,
 * pgsteal 0, its page cache (memory.stat file) kept -- and still answering
 * at once, its file read again from its cache alone.  Not its
 * memory.current: that holds the charge batch dom0 took ahead on each
 * CPU, given back when another cgroup's charge takes the CPU's slot, no
 * page of dom0's reclaimed.
 */

#include "lib/libsession/session.h"
#include "tally.h"

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GIB		(1ULL << 30)
#define MIB		(1ULL << 20)
#define HOG_ROOM	(512 * MIB)	/* the host past the floor */
#define HOST_MEM	(SESSION_DOM0_MEM_MIN + HOG_ROOM)
#define DOM0_CACHE	(SESSION_DOM0_MEM_MIN / 2)
#define HOG_STEP	(16 * MIB)
#define ANSWER_MS	1000		/* dom0 still answering */
#define GFX_VM		SESSION_CGROUP_GFX_NAME "/vm"

static char	root[256];	/* PATH_MAX less room for a child's file */

/* root/rel, made empty. */
static void
touch(const char *rel)
{
	char	path[PATH_MAX];
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		perror(path);
		exit(1);
	}
	(void)close(fd);
}

/* root/rel's text, its trailing newline off, in buf. */
static const char *
text(const char *rel, char *buf, size_t len)
{
	char	path[PATH_MAX];
	ssize_t	n;
	int	fd;

	buf[0] = '\0';
	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((fd = open(path, O_RDONLY)) < 0)
		return (buf);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	buf[n > 0 ? n : 0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return (buf);
}

/* The tree a cgroup v2 root shows: the root's control file, each child's. */
static void
lay(void)
{
	char	path[PATH_MAX];

	(void)snprintf(path, sizeof(path), "%s/%s", root,
	    SESSION_CGROUP_DOM0_NAME);
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		exit(1);
	(void)snprintf(path, sizeof(path), "%s/%s", root,
	    SESSION_CGROUP_GFX_NAME);
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		exit(1);
	touch("cgroup.subtree_control");
	touch(SESSION_CGROUP_DOM0_NAME "/memory.min");
	touch(SESSION_CGROUP_DOM0_NAME "/cgroup.procs");
	touch(SESSION_CGROUP_GFX_NAME "/memory.max");
}

/* The tree, gone. */
static void
gone(void)
{
	static const char	*const files[] = {
		"cgroup.subtree_control",
		SESSION_CGROUP_DOM0_NAME "/memory.min",
		SESSION_CGROUP_DOM0_NAME "/cgroup.procs",
		SESSION_CGROUP_GFX_NAME "/memory.max",
		SESSION_CGROUP_DOM0_NAME,
		SESSION_CGROUP_GFX_NAME,
	};
	char			 path[PATH_MAX];
	size_t			 i;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", root, files[i]);
		(void)remove(path);
	}
	(void)rmdir(root);
}

/* root/rel, value written.  0, or -1. */
static int
put(const char *rel, const char *value)
{
	char	path[PATH_MAX];
	ssize_t	n;
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((fd = open(path, O_WRONLY)) < 0)
		return (-1);
	n = write(fd, value, strlen(value));
	(void)close(fd);
	return (n == (ssize_t)strlen(value) ? 0 : -1);
}

/* The value of key in the flat-keyed file root/rel; 0 when it has none. */
static uint64_t
keyed(const char *rel, const char *key)
{
	char	path[PATH_MAX], line[256];
	size_t	k = strlen(key);
	FILE	*f;
	uint64_t v = 0;

	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((f = fopen(path, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, key, k) == 0 && line[k] == ' ')
			v = strtoull(line + k + 1, NULL, 10);
	(void)fclose(f);
	return (v);
}

static uint64_t
number(const char *rel)
{
	char	buf[32];

	return (strtoull(text(rel, buf, sizeof(buf)), NULL, 10));
}

/*
 * dom0's stand-in: at the first byte on in, DOM0_CACHE of file written,
 * synced and read back, so its page cache is clean and its own; at the
 * second, read again, and its time in ms and the blocks read from the
 * disk for it said on out.
 */
static void __attribute__((__noreturn__))
dom0(const char *file, int in, int out)
{
	static char	buf[1 << 20];
	struct rusage	r0, r1;
	uint64_t	t0, n, got[2];
	ssize_t		k;
	char		c;
	int		fd;

	if (read(in, &c, 1) != 1 || (fd = open(file, O_RDWR | O_CREAT |
	    O_TRUNC, 0600)) < 0)
		_exit(1);
	memset(buf, 0x5a, sizeof(buf));
	for (n = 0; n < DOM0_CACHE; n += sizeof(buf))
		if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
			_exit(1);
	if (fsync(fd) != 0 || lseek(fd, 0, SEEK_SET) != 0)
		_exit(1);
	while ((k = read(fd, buf, sizeof(buf))) > 0)
		continue;
	if (write(out, "r", 1) != 1 || read(in, &c, 1) != 1)
		_exit(1);
	(void)getrusage(RUSAGE_SELF, &r0);
	t0 = now_ms();
	if (lseek(fd, 0, SEEK_SET) != 0)
		_exit(1);
	while ((k = read(fd, buf, sizeof(buf))) > 0)
		continue;
	(void)getrusage(RUSAGE_SELF, &r1);
	got[0] = now_ms() - t0;
	got[1] = (uint64_t)(r1.ru_inblock - r0.ru_inblock);
	(void)write(out, got, sizeof(got));
	_exit(0);
}

/* The vmm-gfx's stand-in: anonymous memory touched until it is killed. */
static void __attribute__((__noreturn__))
hog(void)
{
	uint64_t	n;
	char		*p;

	for (n = 0; n < 4 * HOST_MEM; n += HOG_STEP) {
		if ((p = malloc(HOG_STEP)) == NULL)
			_exit(1);
		memset(p, 0xa5, HOG_STEP);
	}
	_exit(0);
}

struct fill {
	int		hog_killed;	/* by SIGKILL */
	uint64_t	hog_ooms;	/* scrotwm-gfx's own, at its max */
	uint64_t	cur0, cur1;	/* dom0's memory.current, before, after */
	uint64_t	file0, file1;	/* dom0's page cache, before, after */
	uint64_t	low, pgscan, pgsteal;
	uint64_t	ms, inblock;	/* dom0's read again */
};

/* root/rel, a cgroup made.  0, or -1. */
static int
mk(const char *rel)
{
	char	path[PATH_MAX];

	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	return (mkdir(path, 0755));
}

/* The run's cgroups gone, children first. */
static void
unmk(void)
{
	static const char	*const rels[] = {
		GFX_VM, SESSION_CGROUP_GFX_NAME, SESSION_CGROUP_DOM0_NAME
	};
	char			 path[PATH_MAX];
	size_t			 i;

	for (i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", root, rels[i]);
		(void)rmdir(path);
	}
}

/* One run: with the floor, or without it, the control.  0, or -1. */
static int
fill(int floor, const char *dir, struct fill *f)
{
	char	file[PATH_MAX], value[32];
	int	in[2], out[2], st;
	pid_t	d, h;

	memset(f, 0, sizeof(*f));
	(void)snprintf(file, sizeof(file), "%s/dom0floor.%d", dir,
	    (int)getpid());
	if (pipe(in) != 0 || pipe(out) != 0 || (d = fork()) < 0)
		return (-1);
	if (d == 0)
		dom0(file, in[0], out[1]);
	(void)snprintf(value, sizeof(value), "%d", (int)d);
	if (floor) {
		if (session_dom0_floor(root, HOST_MEM, d) != 0)
			goto fail;
	} else if (put("cgroup.subtree_control", "+memory") != 0 ||
	    mk(SESSION_CGROUP_DOM0_NAME) != 0 ||
	    mk(SESSION_CGROUP_GFX_NAME) != 0 ||
	    put(SESSION_CGROUP_DOM0_NAME "/cgroup.procs", value) != 0)
		goto fail;
	if (put(SESSION_CGROUP_GFX_NAME "/cgroup.subtree_control",
	    "+memory") != 0 || mk(GFX_VM) != 0)
		goto fail;
	if (write(in[1], "f", 1) != 1 || read(out[0], value, 1) != 1)
		goto fail;
	f->cur0 = number(SESSION_CGROUP_DOM0_NAME "/memory.current");
	f->file0 = keyed(SESSION_CGROUP_DOM0_NAME "/memory.stat", "file");
	if ((h = fork()) < 0)
		goto fail;
	if (h == 0) {
		(void)snprintf(value, sizeof(value), "%d", (int)getpid());
		if (put(GFX_VM "/cgroup.procs", value) != 0)
			_exit(1);
		hog();
	}
	if (waitpid(h, &st, 0) != h)
		goto fail;
	f->hog_killed = WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL;
	f->hog_ooms = keyed(SESSION_CGROUP_GFX_NAME "/memory.events.local",
	    "oom");
	f->cur1 = number(SESSION_CGROUP_DOM0_NAME "/memory.current");
	f->file1 = keyed(SESSION_CGROUP_DOM0_NAME "/memory.stat", "file");
	f->low = keyed(SESSION_CGROUP_DOM0_NAME "/memory.events", "low");
	f->pgscan = keyed(SESSION_CGROUP_DOM0_NAME "/memory.stat", "pgscan");
	f->pgsteal = keyed(SESSION_CGROUP_DOM0_NAME "/memory.stat",
	    "pgsteal");
	{
		uint64_t	got[2];

		if (write(in[1], "a", 1) != 1 ||
		    read(out[0], got, sizeof(got)) != (ssize_t)sizeof(got))
			goto fail;
		f->ms = got[0];
		f->inblock = got[1];
	}
	(void)waitpid(d, &st, 0);
	(void)unlink(file);
	unmk();
	return (0);
fail:
	(void)kill(d, SIGKILL);
	(void)waitpid(d, &st, 0);
	(void)unlink(file);
	unmk();
	return (-1);
}

static void
said(const char *what, const struct fill *f)
{
	tally_detail("%s: hog %s, scrotwm-gfx's own oom %llu; dom0 "
	    "memory.current %llu MiB to %llu, file %llu MiB to %llu, low %llu, "
	    "pgscan %llu, pgsteal %llu; read again in %llu ms, %llu blocks "
	    "from the disk", what,
	    f->hog_killed ? "killed" : "not killed",
	    (unsigned long long)f->hog_ooms,
	    (unsigned long long)(f->cur0 / MIB),
	    (unsigned long long)(f->cur1 / MIB),
	    (unsigned long long)(f->file0 / MIB),
	    (unsigned long long)(f->file1 / MIB), (unsigned long long)f->low,
	    (unsigned long long)f->pgscan, (unsigned long long)f->pgsteal,
	    (unsigned long long)f->ms, (unsigned long long)f->inblock);
}

/* The leg as root in a runbox: the control, then the floor. */
static int
fills(const char *dir)
{
	struct fill	f;
	char		value[32];

	tally_plan(9);
	(void)snprintf(root, sizeof(root), "%s/host", SESSION_CGROUP_V2_ROOT);
	(void)snprintf(value, sizeof(value), "%llu",
	    (unsigned long long)HOST_MEM);
	if (geteuid() != 0 || (mkdir(root, 0755) != 0 && errno != EEXIST) ||
	    put("memory.swap.max", "0") != 0 || put("memory.max", value) != 0) {
		tally_skip("not root in a runbox: the host's cgroup");
		(void)rmdir(root);
		return (tally_done());
	}
	tally_detail("the host: %llu MiB, the floor %llu MiB, dom0's cache "
	    "%llu MiB", (unsigned long long)(HOST_MEM / MIB),
	    (unsigned long long)(SESSION_DOM0_MEM_MIN / MIB),
	    (unsigned long long)(DOM0_CACHE / MIB));

	tally_check(fill(0, dir, &f) == 0, "the control, no floor: run");
	said("no floor", &f);
	tally_check(f.hog_killed && f.hog_ooms == 0,
	    "the control: the hog killed at the host's bound");
	tally_check(f.pgsteal > 0 && f.cur1 < f.cur0,
	    "the control: dom0's page cache reclaimed, the leg sees it");

	tally_check(fill(1, dir, &f) == 0, "the floor: run");
	said("the floor", &f);
	tally_check(f.hog_killed && f.hog_ooms > 0,
	    "the floor: the hog killed at scrotwm-gfx's memory.max");
	tally_check(f.low == 0, "the floor: dom0's memory.events low 0");
	tally_check(f.pgsteal == 0, "the floor: dom0 never reclaimed, pgsteal "
	    "0 (pgscan %llu)", (unsigned long long)f.pgscan);
	tally_check(f.file1 >= f.file0, "the floor: dom0's page cache kept");
	tally_check(f.ms < ANSWER_MS && f.inblock == 0, "the floor: dom0 "
	    "answers at once, its file from its cache alone");
	(void)rmdir(root);
	return (tally_done());
}

int
main(int argc, char **argv)
{
	char		want[32], got[32];
	const char	*tmp;

	if (argc == 3 && strcmp(argv[1], "-r") == 0)
		return (fills(argv[2]));
	tally_plan(8);
	tmp = getenv("TMPDIR");
	if (snprintf(root, sizeof(root), "%s/dom0floor.XXXXXX",
	    tmp != NULL ? tmp : "/tmp") >= (int)sizeof(root) ||
	    mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return (1);
	}

	lay();
	tally_check(SESSION_DOM0_MEM_MIN >= 256ULL << 20 &&
	    SESSION_DOM0_MEM_MIN % (1ULL << 20) == 0,
	    "the floor is whole MiB, and no less than 256 MiB");
	tally_check(session_dom0_floor(root, SESSION_DOM0_MEM_MIN, 4242) ==
	    -1, "a host of the floor alone: refused");
	tally_check(text(SESSION_CGROUP_DOM0_NAME "/memory.min", got,
	    sizeof(got))[0] == '\0' && text(SESSION_CGROUP_GFX_NAME
	    "/memory.max", got, sizeof(got))[0] == '\0' &&
	    text(SESSION_CGROUP_DOM0_NAME "/cgroup.procs", got,
	    sizeof(got))[0] == '\0', "refused: nothing written");

	tally_check(session_dom0_floor(root, 32 * GIB, 4242) == 0,
	    "a host of 32 GiB: the floor set");
	tally_check(strcmp(text("cgroup.subtree_control", got, sizeof(got)),
	    "+memory") == 0, "the memory controller asked at the root");
	(void)snprintf(want, sizeof(want), "%llu",
	    (unsigned long long)SESSION_DOM0_MEM_MIN);
	tally_check(strcmp(text(SESSION_CGROUP_DOM0_NAME "/memory.min", got,
	    sizeof(got)), want) == 0, "dom0's memory.min: %s (%s)", got,
	    want);
	(void)snprintf(want, sizeof(want), "%llu",
	    (unsigned long long)(32 * GIB - SESSION_DOM0_MEM_MIN));
	tally_check(strcmp(text(SESSION_CGROUP_GFX_NAME "/memory.max", got,
	    sizeof(got)), want) == 0, "scrotwm-gfx's memory.max, the host "
	    "less the floor: %s (%s)", got, want);
	tally_check(strcmp(text(SESSION_CGROUP_DOM0_NAME "/cgroup.procs",
	    got, sizeof(got)), "4242") == 0, "the pid in dom0's cgroup: %s",
	    got);

	gone();
	return (tally_done());
}
