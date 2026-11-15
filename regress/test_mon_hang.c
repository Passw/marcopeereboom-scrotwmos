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
 * test_mon_hang -- GPU hang blame's parser and join
 * (lib/libsession/mon_hang.c; doc/design-gpu-blame.md, "Tests").
 * The fixture records in regress/mon_hang/ are built from Linux 7.3's
 * printk formats with kernel/patches/0007, each headed with the source
 * lines it comes from; the records the hardware legs copy from a Rocket Lake desktop and
 * a Meteor Lake laptop replace them.  Each form parses from the display GPU's address and
 * i915; every other facility, dictionary, driver, address and text is
 * refused; a comm cannot steer the pid; a bad pid in a record that starts
 * "GPU HANG:" or ends in the notice's words is a hang of no one; the join
 * counts each hang once.  The owner map on a fake proc tree: a held
 * vmm-gfx pid, the cgroup and its Tgid: check, containers, dom0, every
 * malformed or missing file no one, and the grace table's 10 s and 64
 * entries.  The counts: a VM's band and take, a container's band, the
 * trip on dom0's and no one's hangs or a wedge, the ends that excuse an H
 * with no pid; the reader on a pipe of records and a fake that gives EPIPE,
 * EINVAL and an end.  The bench prints mon_hang_parse's ns a record.
 */

#define _GNU_SOURCE	/* pipe2(2) */

#include "lib/libsession/mon_hang.h"
#include "tally.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef REGRESS_DIR
#define REGRESS_DIR	"."
#endif

#define ADDR		"0000:00:02.0"
#define DICT		" SUBSYSTEM=pci\n DEVICE=+pci:" ADDR "\n"
#define PFX		"i915 " ADDR ": [drm] "
#define REC_MAX		8192


/*
 * A fixture's record: regress/mon_hang/<name>, its '#' header lines
 * skipped.  Its length, or exits.
 */
static size_t
fixture(const char *name, char *buf, size_t cap)
{
	char	 path[512], line[REC_MAX];
	FILE	*f;
	size_t	 n = 0, l;

	(void)snprintf(path, sizeof(path), "%s/mon_hang/%s", REGRESS_DIR,
	    name);
	if ((f = fopen(path, "r")) == NULL) {
		perror(path);
		exit(1);
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if (n == 0 && line[0] == '#')
			continue;
		l = strlen(line);
		if (n + l >= cap) {
			fprintf(stderr, "%s: too long\n", path);
			exit(1);
		}
		memcpy(buf + n, line, l);
		n += l;
	}
	(void)fclose(f);
	return (n);
}

/* A record of pri at usec, its text, and its dictionary (NULL: none). */
static size_t
rec(char *buf, size_t cap, unsigned pri, unsigned long long usec,
    const char *text, const char *dict)
{
	int	n;

	n = snprintf(buf, cap, "%u,77,%llu,-;%s\n%s", pri, usec, text,
	    dict != NULL ? dict : "");
	return (n < 0 || (size_t)n >= cap ? 0 : (size_t)n);
}

/* The kind of a record of pri at 1 s with the device's dictionary. */
static enum mon_hang_kind
kind_of(unsigned pri, const char *text, struct mon_hang_rec *r)
{
	char	buf[REC_MAX];
	size_t	n;

	n = rec(buf, sizeof(buf), pri, 1000000, text, DICT);
	return (mon_hang_parse(buf, n, ADDR, "i915", r));
}

static void
test_fixtures(void)
{
	char			buf[REC_MAX];
	struct mon_hang_rec	r;
	size_t			n;

	n = fixture("h_pid.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_kernel(buf, n) &&
	    mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_H &&
	    r.pid == 4321 && r.usec == 41200345, "fixture: an H, in pid 4321");
	n = fixture("h_nopid.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_H &&
	    r.pid == 0 && r.usec == 41200400, "fixture: an H with no pid");
	n = fixture("n.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_N &&
	    r.pid == 4321 && r.usec == 41100123, "fixture: an N of pid 4321");
	n = fixture("n0.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_N0 &&
	    r.pid == 0, "fixture: an N0");
	n = fixture("f.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_F &&
	    r.pid == 0, "fixture: an F, its reason not read");
	n = fixture("w.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_W,
	    "fixture: a W");
	n = fixture("engine.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "fixture: an engine reset's line is no hang record");
	/* The dictionary's last newline is the reader's to keep or not. */
	n = fixture("n.kmsg", buf, sizeof(buf));
	tally_check(mon_hang_parse(buf, n - 1, ADDR, "i915", &r) == MON_HANG_N,
	    "fixture: an N with no newline after its dictionary");
}

static void
test_facility(void)
{
	static const unsigned	fac[] = { 1, 8, 23, 32, 64, 128, 255 };
	char			buf[REC_MAX];
	struct mon_hang_rec	r;
	size_t			i, n;
	int			ok = 1;

	for (i = 0; i < sizeof(fac) / sizeof(fac[0]); i++) {
		n = rec(buf, sizeof(buf), fac[i] << 3 | 5, 1,
		    PFX "vmm-gfx[4321] context reset due to GPU hang", DICT);
		if (mon_hang_kernel(buf, n) ||
		    mon_hang_parse(buf, n, ADDR, "i915", &r) != MON_HANG_NONE)
			ok = 0;
	}
	tally_check(ok,
	    "facility 1, 8, 23, 32, 64, 128 and 255: no hang record");
	n = rec(buf, sizeof(buf), 256, 1,
	    PFX "vmm-gfx[4321] context reset due to GPU hang", DICT);
	tally_check(!mon_hang_kernel(buf, n) &&
	    mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "a pri of 256 (facility 32, level 0): no hang record");
	/* The first-byte filter: a user's record is skipped before a parse. */
	tally_check(!mon_hang_kernel("14,1,2,-;x\n", 11) &&
	    !mon_hang_kernel("8,1,2,-;x\n", 10) &&
	    mon_hang_kernel("0,1,2,-;x\n", 10) &&
	    mon_hang_kernel("7,1,2,-;x\n", 10) && !mon_hang_kernel("7", 1),
	    "first byte: 0 to 7 then ',' is the kernel's, all else a user's");
}

static void
test_device(void)
{
	char			buf[REC_MAX];
	struct mon_hang_rec	r;
	size_t			n;
	const char		*t = PFX "vmm-gfx[4321] context reset due to "
				    "GPU hang";

	n = rec(buf, sizeof(buf), 5, 1, t, NULL);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "no dictionary: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, t,
	    " SUBSYSTEM=pci\n DEVICE=+pci:0000:00:03.0\n");
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "DEVICE= of another address: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, t,
	    " SUBSYSTEM=pci\n DEVICE=+pci:" ADDR "x\n");
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "DEVICE=+pci: with a trailing byte: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, t,
	    " SUBSYSTEM=usb\n DEVICE=+pci:" ADDR "\n");
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "SUBSYSTEM= other than pci: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, t, DICT " EXTRA=1\n");
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "a dictionary line more: no hang record");
	n = rec(buf, sizeof(buf), 5, 1,
	    "xe " ADDR ": [drm] vmm-gfx[4321] context reset due to GPU hang",
	    DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "text of xe: no hang record");
	n = rec(buf, sizeof(buf), 5, 1,
	    "amdgpu " ADDR ": [drm] vmm-gfx[4321] context reset due to GPU "
	    "hang", DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "text of amdgpu: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, t, DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "xe", &r) == MON_HANG_NONE,
	    "a display GPU on xe: no form known (decision 11)");
	n = rec(buf, sizeof(buf), 5, 1,
	    "i915 0000:00:03.0: [drm] vmm-gfx[4321] context reset due to GPU "
	    "hang", DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "text of another address: no hang record");
	n = rec(buf, sizeof(buf), 5, 1,
	    "i915 " ADDR ": vmm-gfx[4321] context reset due to GPU hang", DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "\"[drm] \" missing: no hang record");
	n = rec(buf, sizeof(buf), 5, 1, PFX "Resetting rcs0 for preemption "
	    "time out", DICT);
	tally_check(mon_hang_parse(buf, n, ADDR, "i915", &r) == MON_HANG_NONE,
	    "an engine reset's line: no hang record");
}

static void
test_forms(void)
{
	struct mon_hang_rec	r;

	tally_check(kind_of(6, PFX "device wedged, needs recovery!", &r) ==
	    MON_HANG_NONE, "a W with text after recovery: no hang record");
	tally_check(kind_of(6, PFX "device wedged, but no recovery needed",
	    &r) ==
	    MON_HANG_NONE, "a wedge that needs no recovery: no hang record");
	tally_check(kind_of(6, PFX "GPU HANG: ecode 1a:1:85dffffb", &r) ==
	    MON_HANG_BAD, "an H whose ecode has a letter for a digit: "
	    "not understood");
	tally_check(kind_of(6,
	    PFX "GPU HANG: ecode 12:1:85dffffb, in x [4321] ",
	    &r) == MON_HANG_BAD, "an H with text after ']': not understood");
	tally_check(kind_of(6, PFX "GPU HANG: ecode 12:1:85dffff", &r) ==
	    MON_HANG_BAD, "an H with seven digits for eight: not understood");
	tally_check(kind_of(6, PFX "GPU HANG: ecode 12:1:85DFFFFB", &r) ==
	    MON_HANG_BAD, "an H in upper case hex: not understood");
	tally_check(kind_of(5,
	    PFX "vmm-gfx[4321] context reset due to GPU hang!",
	    &r) == MON_HANG_NONE, "an N with text after hang: no hang record");
	tally_check(kind_of(6, PFX "GPU HANG: ecod 1:1:85dffffb", &r) ==
	    MON_HANG_BAD, "a \"GPU HANG:\" record that does not parse: "
	    "not understood");
	tally_check(kind_of(5,
	    PFX "a-long-comm-nam[1234567 context reset due to "
	    "GPU hang", &r) == MON_HANG_BAD,
	    "an N cut before its ']': not understood");
	tally_check(kind_of(5,
	    PFX "GT0: Resetting chip for x[4321] context reset "
	    "due to GPU hang", &r) == MON_HANG_N && r.pid == 4321,
	    "an F's words as a comm: the N, pid 4321");
	tally_check(kind_of(5, PFX "GT12: Resetting chip for anything [1]",
	    &r) ==
	    MON_HANG_F && r.pid == 0, "an F with any reason: no pid");
	tally_check(kind_of(5, PFX "GT: Resetting chip for x",
	    &r) == MON_HANG_NONE,
	    "an F with no GT number: no hang record");
}

/* Comms a process can set: each N and H gives the process's own pid. */
static void
test_comms(void)
{
	static const char *const	comm[] = {
		"GPU HANG: ecode", "GPU HANG:x", "GT0: Resetting chip for",
		"x [1]", "a]", "]]]", "[[[[[[[[[[[[[[[", "a\\x0ab", "",
		"a b c"
	};
	char				text[512];
	struct mon_hang_rec		r;
	size_t				i;
	int				okn = 1, okh = 1;

	for (i = 0; i < sizeof(comm) / sizeof(comm[0]); i++) {
		(void)snprintf(text, sizeof(text), PFX "%s[4321] context reset "
		    "due to GPU hang", comm[i]);
		if (kind_of(5, text, &r) != MON_HANG_N || r.pid != 4321) {
			fprintf(stderr, "    N comm '%s'\n", comm[i]);
			okn = 0;
		}
		(void)snprintf(text, sizeof(text), PFX "GPU HANG: ecode "
		    "12:1:85dffffb, in %s [4321]", comm[i]);
		if (kind_of(6, text, &r) != MON_HANG_H || r.pid != 4321) {
			fprintf(stderr, "    H comm '%s'\n", comm[i]);
			okh = 0;
		}
	}
	tally_check(okn, "N: every comm a process can set gives its own pid");
	tally_check(okh, "H: every comm a process can set gives its own pid");
}

static void
test_pids(void)
{
	static const char *const	bad[] = {
		"0", "4194305", "-1", "01", "12345678901234567890", "", "1 ",
		"+1"
	};
	char				text[512];
	struct mon_hang_rec		r;
	size_t				i;
	int				ok = 1;

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		(void)snprintf(text, sizeof(text), PFX "x[%s] context reset "
		    "due to GPU hang", bad[i]);
		if (kind_of(5, text, &r) != MON_HANG_BAD || r.pid != 0)
			ok = 0;
		(void)snprintf(text, sizeof(text), PFX "GPU HANG: ecode "
		    "12:1:85dffffb, in x [%s]", bad[i]);
		if (kind_of(6, text, &r) != MON_HANG_BAD || r.pid != 0)
			ok = 0;
	}
	tally_check(ok, "pid 0, 4194305, -1, 01, 20 digits: not understood");
	tally_check(kind_of(5, PFX "x[4194304] context reset due to GPU hang",
	    &r) ==
	    MON_HANG_N && r.pid == 4194304 &&
	    kind_of(5, PFX "x[1] context reset due to GPU hang", &r) ==
	    MON_HANG_N && r.pid == 1, "pid 1 and 4194304 parse");
}

/* The join's hangs over records, then the window past the last. */
struct leg {
	enum mon_hang_kind	kind;
	uint32_t		pid;
	uint64_t		usec;
};

static size_t
join(const struct leg *l, size_t nl, struct mon_hang_ev *out, size_t cap,
    size_t *wedges)
{
	struct mon_hang_join	j;
	struct mon_hang_ev	ev[MON_HANG_EV_MAX];
	struct mon_hang_rec	r;
	uint64_t		last = 0;
	size_t			i, k, m, n = 0;

	memset(&j, 0, sizeof(j));
	*wedges = 0;
	for (i = 0; i < nl; i++) {
		r.kind = l[i].kind;
		r.pid = l[i].pid;
		r.usec = l[i].usec;
		last = r.usec;
		m = mon_hang_join(&j, &r, ev);
		for (k = 0; k < m; k++) {
			if (ev[k].what == MON_HANG_WEDGE)
				(*wedges)++;
			else if (n < cap)
				out[n++] = ev[k];
		}
	}
	m = mon_hang_expire(&j, last + MON_HANG_JOIN_US + 1, ev);
	for (k = 0; k < m && n < cap; k++)
		out[n++] = ev[k];
	return (n);
}

#define S	1000000ULL
#define NL(a)	(sizeof(a) / sizeof((a)[0]))

static void
test_join(void)
{
	struct mon_hang_ev	ev[32];
	size_t			n, w, i;
	int			ok;

	{
		const struct leg l[] = { { MON_HANG_N, 50, S },
		    { MON_HANG_H, 50, S + 300000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50 && ev[0].usec == S &&
		    ev[0].kind == MON_HANG_N, "join: N then H, one hang at N");
	}
	{
		const struct leg l[] = { { MON_HANG_H, 50, S },
		    { MON_HANG_N, 50, S + 300000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50 && ev[0].usec == S,
		    "join: H then N, one hang at H");
	}
	{
		const struct leg l[] = { { MON_HANG_N, 50, S } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50,
		    "join: an N alone, one hang");
	}
	{
		const struct leg l[] = { { MON_HANG_H, 50, S } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50,
		    "join: an H alone, one hang");
	}
	{
		const struct leg l[] = { { MON_HANG_N0, 0, S },
		    { MON_HANG_H, 0, S + 200000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 0,
		    "join: an N0 and an H with no pid, one hang of no one");
	}
	{
		const struct leg l[] = { { MON_HANG_H, 0, S },
		    { MON_HANG_N, 50, S + 200000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50 && ev[0].usec == S,
		    "join: an H with no pid and a VM's N, the VM's hang");
	}
	{
		const struct leg l[] = { { MON_HANG_N, 50, S },
		    { MON_HANG_H, 0, S + 200000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].pid == 50,
		    "join: a VM's N and an H with no pid, the VM's hang");
	}
	{
		const struct leg l[] = { { MON_HANG_N, 50, S },
		    { MON_HANG_N, 60, S + 100000 },
		    { MON_HANG_H, 60, S + 300000 },
		    { MON_HANG_H, 50, S + 400000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 2 && ev[0].pid == 50 && ev[1].pid == 60,
		    "join: two VMs' records interleaved in one second, two "
		    "hangs");
	}
	{
		const struct leg l[] = { { MON_HANG_H, 50, S },
		    { MON_HANG_N, 50, S + 1001000 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 2 && ev[0].pid == 50 && ev[1].pid == 50,
		    "join: an H and an N 1.001 s apart, two hangs of that "
		    "owner, none of no one");
	}
	{
		const struct leg l[] = { { MON_HANG_N, 50, S },
		    { MON_HANG_H, 0, 3 * S + 100 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 2 && ev[0].pid == 50 && ev[1].pid == 0 &&
		    ev[1].usec == 3 * S + 100, "join: an H with no pid 2 s "
		    "after the window, one hang of no one");
	}
	{
		struct leg	l[10];

		for (i = 0; i < 10; i++) {
			l[i].kind = MON_HANG_N;
			l[i].pid = 50;
			l[i].usec = S + i * 90000;
		}
		n = join(l, NL(l), ev, 32, &w);
		for (ok = n == 10, i = 0; i < n; i++)
			ok = ok && ev[i].pid == 50;
		tally_check(ok,
		    "join: ten Ns of one VM in one second, ten hangs");
	}
	{
		const struct leg l[] = { { MON_HANG_F, 0, S },
		    { MON_HANG_N, 50, S + 100 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 2 && ev[0].kind == MON_HANG_F &&
		    ev[0].pid == 0 &&
		    ev[1].pid == 50, "join: an F beside an N, two hangs");
	}
	{
		const struct leg l[] = { { MON_HANG_W, 0, S } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 0 && w == 1,
		    "join: a W is the wedge, no hang");
	}
	{
		const struct leg l[] = { { MON_HANG_BAD, 0, S },
		    { MON_HANG_NONE, 0, S + 1 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 1 && ev[0].kind == MON_HANG_BAD &&
		    ev[0].pid == 0,
		    "join: a record not understood, a hang of no one at once");
	}
	{
		/* Nine records of no one, each waiting: the oldest counted. */
		struct leg	l[9];

		for (i = 0; i < 9; i++) {
			l[i].kind = MON_HANG_H;
			l[i].pid = 0;
			l[i].usec = S + i;
		}
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 9,
		    "join: nine waiting H with no pid, nine hangs "
		    "of no one, the eighth kept waiting");
	}
	{
		/* Each record joins at most one of the other kind. */
		const struct leg l[] = { { MON_HANG_N, 50, S },
		    { MON_HANG_H, 50, S + 1 }, { MON_HANG_H, 50, S + 2 } };
		n = join(l, NL(l), ev, 32, &w);
		tally_check(n == 2,
		    "join: an N and two H of one pid, two hangs");
	}
}

static char	proc_root[] = "/tmp/test-mon-hang.XXXXXX";

/*
 * A task under the fake proc root: <pid>/, its cgroup's bytes (NULL: no
 * file) and its status's Tgid: (0: no file).
 */
static void
mkproc(uint32_t pid, const char *cgroup, uint32_t tgid)
{
	char	 path[512];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/%u", proc_root, pid);
	if (mkdir(path, 0755) != 0) {
		perror(path);
		exit(1);
	}
	if (cgroup != NULL) {
		(void)snprintf(path, sizeof(path), "%s/%u/cgroup", proc_root,
		    pid);
		if ((f = fopen(path, "w")) == NULL ||
		    fputs(cgroup, f) == EOF || fclose(f) != 0) {
			perror(path);
			exit(1);
		}
	}
	if (tgid != 0) {
		(void)snprintf(path, sizeof(path), "%s/%u/status", proc_root,
		    pid);
		if ((f = fopen(path, "w")) == NULL || fprintf(f, "Name:\t"
		    "vmm-gfx\nUmask:\t0022\nState:\tS (sleeping)\nTgid:\t%u\n"
		    "Ngid:\t0\nPid:\t%u\nPPid:\t1\n", tgid, pid) < 0 ||
		    fclose(f) != 0) {
			perror(path);
			exit(1);
		}
	}
}

/* The screen's vmm-gfx's pid for who's calls; 0 none. */
static uint32_t	screen_gfx;

/* The owner of pid at now_ms. */
static enum mon_hang_who
who(uint32_t pid, const struct mon_hang_sess *s, size_t ns,
    const struct mon_hang_grace *g, uint64_t now, struct mon_hang_owner *o)
{
	mon_hang_owner(proc_root, pid, s, ns, screen_gfx, g, now, o);
	return (o->who);
}

static void
test_owner(void)
{
	static const struct mon_hang_sess	s[] = {
		{ "vm1", 1, 1, 1000, 0 },		/* its vmm-gfx held */
		{ "c1", 0, 1, 0, 0 },		/* a live container */
		{ "vm2", 1, 1, 0, 0 },		/* its vmm-gfx not live */
		{ NULL, 0, 0, 0, 0 },		/* an empty slot */
		{ "c2", 0, 0, 0, 0 },		/* a container that ended */
		{ "vm3", 1, 1, 4000, 2 }	/* the gfx VM's client in slot 2 */
	};
	const size_t				ns = NL(s);
	struct mon_hang_grace			g;
	struct mon_hang_owner			o;
	char					big[4200];
	uint64_t				t = 50000;
	uint32_t				p;
	char					cmd[128];

	if (mkdtemp(proc_root) == NULL) {
		perror("mkdtemp");
		exit(1);
	}
	memset(&g, 0, sizeof(g));
	tally_check(who(1000, s, ns, &g, t, &o) == MON_HANG_VM && o.slot == 0 &&
	    strcmp(o.name, "vm1") == 0 && !o.grace,
	    "owner: a held vmm-gfx pid, no proc entry (a zombie): that VM");
	mkproc(1001, "0::/scrotwm-gfx/vm1\n", 1000);
	tally_check(who(1001, s, ns, &g, t, &o) == MON_HANG_VM && o.slot == 0,
	    "owner: scrotwm-gfx/vm1, Tgid: vm1's vmm-gfx pid: vm1");
	mkproc(1002, "0::/scrotwm-gfx/vm1\n", 1500);
	tally_check(who(1002, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    o.slot == -1,
	    "owner: scrotwm-gfx/vm1 with another Tgid: no one");
	mkproc(1003, "0::/scrotwm-gfx/vm2\n", 1003);
	tally_check(who(1003, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: scrotwm-gfx/vm2, its vmm-gfx not live: no one");
	mkproc(1013, "0::/scrotwm-gfx/vm1/x\n", 1000);
	tally_check(who(1013, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: a path below scrotwm-gfx/vm1: no one");
	tally_check(who(4000, s, ns, &g, t, &o) == MON_HANG_VM && o.slot == 5 &&
	    strcmp(o.name, "vm3") == 0,
	    "owner: slot 2's vmm-gfx pid, no proc entry: its client vm3");
	mkproc(1020, "0::/scrotwm-gfxvm/gfxvm-slot2\n", 4000);
	tally_check(who(1020, s, ns, &g, t, &o) == MON_HANG_VM && o.slot == 5 &&
	    strcmp(o.name, "vm3") == 0,
	    "owner: scrotwm-gfxvm/gfxvm-slot2, Tgid: its vmm-gfx: its client "
	    "vm3");
	mkproc(1021, "0::/scrotwm-gfxvm/gfxvm-slot2\n", 1500);
	mkproc(1022, "0::/scrotwm-gfxvm/gfxvm-slot3\n", 1022);
	mkproc(1023, "0::/scrotwm-gfxvm/gfxvm-slot2/x\n", 4000);
	mkproc(1024, "0::/scrotwm-gfxvm/gfx.vm\n", 1024);
	mkproc(1025, "0::/scrotwm-gfxvm/gfxvm-slot5\n", 1025);
	tally_check(who(1021, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1022, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1023, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1024, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1025, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: slot 2 with another Tgid, slot 3 with no client, below "
	    "slot 2, the gfx VM's VMM, slot 5: no one");
	mkproc(1004, "0::/scrotwm/c1\n", 0);
	mkproc(1005, "0::/scrotwm/c1/sub\n", 0);
	tally_check(who(1004, s, ns, &g, t, &o) == MON_HANG_CONTAINER &&
	    o.slot == 1 && strcmp(o.name, "c1") == 0 &&
	    who(1005, s, ns, &g, t, &o) == MON_HANG_CONTAINER && o.slot == 1,
	    "owner: scrotwm/c1 and scrotwm/c1/sub, a live container: c1");
	mkproc(1014, "0::/scrotwm/c2\n", 0);
	tally_check(who(1014, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: scrotwm/c2, a container that ended: no one");
	mkproc(1006, "0::/scrotwm/vm1\n", 0);
	tally_check(who(1006, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: scrotwm/vm1, a VM's own cgroup: no one");
	mkproc(1007, "0::/\n", 0);
	tally_check(who(1007, s, ns, &g, t, &o) == MON_HANG_DOM0,
	    "owner: the root cgroup: dom0");
	mkproc(1008, "0::/other\n", 0);
	mkproc(1009, "", 0);
	mkproc(1010, NULL, 0);
	mkproc(1011, "1:cpu:/x\n", 0);
	mkproc(1015, "0::/\n0::/scrotwm/c1\n", 0);
	mkproc(1016, "0::/scrotwm/c1", 0);
	tally_check(who(1008, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1009, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1010, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1011, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1015, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(1016, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: /other, an empty file, no file, 1:cpu:/x, two lines, no "
	    "newline: no one");
	memset(big, 'a', sizeof(big));
	memcpy(big, "0::/scrotwm/", 12);
	big[4095] = '\n';
	big[4096] = '\0';
	mkproc(1012, big, 0);
	tally_check(who(1012, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: a cgroup line of 4096 bytes: no one, no overrun");
	tally_check(who(0, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "owner: no pid: no one");

	/* The grace table: a reaped vmm-gfx's number, for 10 s. */
	mon_hang_grace_add(&g, 2000, "vm9", t);
	tally_check(who(2000, s, ns, &g, t + 9900, &o) == MON_HANG_VM &&
	    o.grace &&
	    o.slot == -1 && strcmp(o.name, "vm9") == 0,
	    "grace: a reaped vmm-gfx's pid, no proc entry, at 9.9 s: vm9");
	tally_check(who(2000, s, ns, &g, t + 10100, &o) == MON_HANG_NOONE,
	    "grace: at 10.1 s: no one");
	mon_hang_grace_add(&g, 1004, "vm9", t);
	tally_check(who(1004, s, ns, &g, t + 100, &o) == MON_HANG_CONTAINER &&
	    !o.grace, "grace: the number in /proc under scrotwm/c1: c1");
	memset(&g, 0, sizeof(g));
	for (p = 3000; p < 3065; p++)
		mon_hang_grace_add(&g, p, "vm8", t);
	tally_check(who(3000, s, ns, &g, t + 1, &o) == MON_HANG_NOONE &&
	    who(3001, s, ns, &g, t + 1, &o) == MON_HANG_VM &&
	    who(3064, s, ns, &g, t + 1, &o) == MON_HANG_VM,
	    "grace: 65 reaps, the oldest gone");

	/*
	 * The screen VM's vmm-gfx (doc/design-gfx-all-vm.md, "Hangs"): its
	 * pid, its cgroup with its Tgid:, the grace table's SCREEN_NAME.
	 */
	memset(&g, 0, sizeof(g));
	screen_gfx = 5000;
	tally_check(who(5000, s, ns, &g, t, &o) == MON_HANG_SCREEN &&
	    o.slot == -1 && strcmp(o.name, SCREEN_NAME) == 0 && !o.grace,
	    "screen: its vmm-gfx's pid, no proc entry: the screen");
	mkproc(5001, "0::/scrotwm-gfx/" SCREEN_GFX_NAME "\n", 5000);
	mkproc(5002, "0::/scrotwm-gfx/" SCREEN_GFX_NAME "\n", 1500);
	mkproc(5003, "0::/scrotwm-gfx/" SCREEN_GFX_NAME "/x\n", 5000);
	tally_check(who(5001, s, ns, &g, t, &o) == MON_HANG_SCREEN &&
	    who(5002, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(5003, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "screen: scrotwm-gfx/screen-gfx with its Tgid: the screen; "
	    "another Tgid, or below it: no one");
	screen_gfx = 0;
	tally_check(who(5000, s, ns, &g, t, &o) == MON_HANG_NOONE &&
	    who(5001, s, ns, &g, t, &o) == MON_HANG_NOONE,
	    "screen: none running: its pid and its cgroup are no one's");
	mon_hang_grace_add(&g, 5004, SCREEN_NAME, t);
	tally_check(who(5004, s, ns, &g, t + 100, &o) == MON_HANG_SCREEN &&
	    o.grace,
	    "screen: its reaped vmm-gfx's pid in the grace: the screen");

	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", proc_root);
	if (system(cmd) != 0)
		fprintf(stderr, "warning: %s failed\n", cmd);
}

static void
test_counts(void)
{
	struct mon_hang_tally	t;
	struct mon_hang_trip	tr;
	struct mon_hang_ends	e;
	unsigned		m;
	int			a, b, c, d, i, ok;

	memset(&t, 0, sizeof(t));
	a = mon_hang_count_vm(&t, 0 * S + 5, &m);
	b = mon_hang_count_vm(&t, 30 * S + 5, &m);
	c = mon_hang_count_vm(&t, 59900000 + 5, &m);
	tally_check(a == MON_HANG_DO_BAND && b == 0 && c == MON_HANG_DO_TAKE &&
	    m == 3, "counts: a VM's hangs at 0, 30 and 59.9 s: the band at "
	    "the first, the take at the third");
	d = mon_hang_count_vm(&t, 60 * S, &m);
	tally_check(d == 0 && t.taken,
	    "counts: a fourth after the take: nothing");
	memset(&t, 0, sizeof(t));
	a = mon_hang_count_vm(&t, 0 * S + 5, &m);
	b = mon_hang_count_vm(&t, 30 * S + 5, &m);
	c = mon_hang_count_vm(&t, 60100000 + 5, &m);
	tally_check(a == MON_HANG_DO_BAND && b == 0 && c == 0 && m == 2,
	    "counts: at 0, 30 and 60.1 s: no take");
	memset(&t, 0, sizeof(t));
	for (ok = 1, i = 0; i < 6; i++) {
		a = mon_hang_count_vm(&t, (uint64_t)i * 100 * S + 7, &m);
		if (a != (i == 0 ? MON_HANG_DO_BAND : i == 5 ?
		    MON_HANG_DO_TAKE : 0))
			ok = 0;
	}
	tally_check(ok,
	    "counts: six at 0, 100, ..., 500 s: the take at the sixth");

	memset(&t, 0, sizeof(t));
	a = mon_hang_count_container(&t, 1 * S, &m);
	b = mon_hang_count_container(&t, 2 * S, &m);
	c = mon_hang_count_container(&t, 3 * S, &m);
	tally_check(a == MON_HANG_DO_BAND && b == 0 && c == 0 && m == 3 &&
	    !t.taken, "counts: a container's three in a minute: lines and "
	    "one band, no take");

	memset(&tr, 0, sizeof(tr));
	a = mon_hang_count_noone(&tr, 1 * S, &m);
	b = mon_hang_count_noone(&tr, 20 * S, &m);
	c = mon_hang_count_noone(&tr, 60 * S, &m);
	d = mon_hang_count_noone(&tr, 61 * S, &m);
	tally_check(a == 0 && b == 0 && c == MON_HANG_DO_TRIP && d == 0 &&
	    tr.tripped, "counts: dom0's and no one's three in 60 s: the trip "
	    "once");
	memset(&tr, 0, sizeof(tr));
	a = mon_hang_count_noone(&tr, 1 * S, &m);
	b = mon_hang_count_noone(&tr, 30 * S, &m);
	c = mon_hang_count_noone(&tr, 61 * S + 1, &m);
	tally_check(a == 0 && b == 0 && c == 0 && !tr.tripped && m == 2,
	    "counts: three of no one over 60 s: no trip");
	memset(&tr, 0, sizeof(tr));
	tally_check(mon_hang_count_wedge(&tr) == MON_HANG_DO_TRIP &&
	    mon_hang_count_wedge(&tr) == 0 &&
	    mon_hang_count_noone(&tr, 1, &m) == 0 && tr.tripped,
	    "counts: a W, the trip at once; the flag never cleared");
	/* The times are the records': a far kernel time counts as any. */
	memset(&t, 0, sizeof(t));
	(void)mon_hang_count_vm(&t, 900000 * S, &m);
	(void)mon_hang_count_vm(&t, 900001 * S, &m);
	tally_check(mon_hang_count_vm(&t, 900002 * S, &m) == MON_HANG_DO_TAKE,
	    "counts: the windows on the records' time, not the read's");

	memset(&e, 0, sizeof(e));
	mon_hang_end_add(&e, 50000);
	tally_check(mon_hang_end_take(&e, 53000) == 1 &&
	    mon_hang_end_take(&e, 53001) == 0,
	    "ends: an H with no pid 3 s after a take: excused, once");
	mon_hang_end_add(&e, 50000);
	tally_check(mon_hang_end_take(&e, 60001) == 0,
	    "ends: 10.001 s after: not excused");
}

/* A fake reader's script: a record, or an errno (negative). */
static const int	*script;
static size_t		 script_n, script_at;
static char		 script_rec[REC_MAX];
static size_t		 script_len;

static ssize_t
fake_read(int fd, void *buf, size_t len)
{
	int	s;

	(void)fd;
	if (script_at == script_n) {
		errno = EAGAIN;
		return (-1);
	}
	if ((s = script[script_at++]) < 0) {
		errno = -s;
		return (-1);
	}
	if (s == 0)
		return (0);
	memcpy(buf, script_rec, script_len < len ? script_len : len);
	return ((ssize_t)script_len);
}

/* One record a read from a pipe of records of pipe_len bytes each. */
static size_t	pipe_len;

static ssize_t
pipe_read(int fd, void *buf, size_t len)
{
	return (read(fd, buf, pipe_len < len ? pipe_len : len));
}

static void
count_rec(const char *buf, size_t len, void *arg)
{
	struct mon_hang_rec	r;

	if (mon_hang_parse(buf, len, ADDR, "i915", &r) == MON_HANG_N)
		(*(int *)arg)++;
}

static void
test_drain(void)
{
	char		rec[REC_MAX];
	size_t		n;
	ssize_t		a, b, c;
	unsigned	lost = 0;
	int		sv[2], got = 0, i, ok = 1;

	/* A pipe of 300 records, read one a read as kmsg gives them. */
	n = fixture("n.kmsg", rec, sizeof(rec));
	pipe_len = n;
	if (pipe2(sv, O_NONBLOCK) != 0) {
		perror("pipe2");
		exit(1);
	}
	for (i = 0; i < 300; i++)
		if (write(sv[1], rec, n) != (ssize_t)n)
			ok = 0;
	a = mon_hang_drain(sv[0], pipe_read, count_rec, &got, &lost);
	b = mon_hang_drain(sv[0], pipe_read, count_rec, &got, &lost);
	c = mon_hang_drain(sv[0], pipe_read, count_rec, &got, &lost);
	tally_check(ok && a == 256 && b == 44 && c == 0 && got == 300 &&
	    lost == 0,
	    "drain: 300 records give 256 in one pass, 44 in the next");
	(void)close(sv[0]);
	(void)close(sv[1]);

	memcpy(script_rec, rec, n);
	script_len = n;
	{
		static const int	s[] = { 1, -EPIPE, 1 };

		script = s;
		script_n = NL(s);
		script_at = 0;
		got = 0;
		lost = 0;
		a = mon_hang_drain(3, fake_read, count_rec, &got, &lost);
		tally_check(a == 2 && got == 2 && lost == 1,
		    "drain: EPIPE counts once, and reads on");
	}
	{
		static const int	s[] = { 1, -EINVAL, 1, -EINTR, 1 };

		script = s;
		script_n = NL(s);
		script_at = 0;
		got = 0;
		lost = 0;
		a = mon_hang_drain(3, fake_read, count_rec, &got, &lost);
		tally_check(a == 3 && got == 3 && lost == 0,
		    "drain: EINVAL skips one record and reads on; EINTR again");
	}
	{
		static const int	s[] = { 1, 0 };

		script = s;
		script_n = NL(s);
		script_at = 0;
		got = 0;
		a = mon_hang_drain(3, fake_read, count_rec, &got, &lost);
		tally_check(a == -1 && got == 1,
		    "drain: an end closes the reader");
	}
	{
		static const int	s[] = { -EIO };

		script = s;
		script_n = NL(s);
		script_at = 0;
		a = mon_hang_drain(3, fake_read, count_rec, &got, &lost);
		tally_check(a == -1, "drain: another error closes the reader");
	}
}

/* mon_hang_parse's ns a record, over the N fixture. */
static void
test_bench(void)
{
	char			buf[REC_MAX];
	struct mon_hang_rec	r;
	struct timespec		a, b;
	size_t			n, i, loops = 1000000;
	double			ns;

	n = fixture("n.kmsg", buf, sizeof(buf));
	(void)clock_gettime(CLOCK_MONOTONIC, &a);
	for (i = 0; i < loops; i++)
		(void)mon_hang_parse(buf, n, ADDR, "i915", &r);
	(void)clock_gettime(CLOCK_MONOTONIC, &b);
	ns = ((double)(b.tv_sec - a.tv_sec) * 1e9 +
	    (double)(b.tv_nsec - a.tv_nsec)) / (double)loops;
	fprintf(stderr, "  bench: mon_hang_parse %.0f ns a record\n", ns);
	tally_check(ns < 20000, "bench: a record parses in under 20 us");
}

int
main(void)
{
	tally_plan(94);
	fprintf(stderr, "=== mon_hang ===\n");
	test_fixtures();
	test_facility();
	test_device();
	test_forms();
	test_comms();
	test_pids();
	test_join();
	test_owner();
	test_counts();
	test_drain();
	test_bench();
	return (tally_done());
}
