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
 * test_net_time -- the monitor's rules for dom0's clock, no root:
 * net_time_judge over a stub clock (every time a BOOTTIME the row
 * gives), the OFFSET budget and the STEP window at and past each bound;
 * what clock_adjtime is handed; the floor's value, parse, read and
 * write in a directory of our own, the system calls that can fail made
 * to fail by --wrap.
 */

#include <sys/stat.h>
#include <sys/timex.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/net_time.h"
#include "tally.h"


#define S		NET_TIME_NS
#define MS		(S / 1000)

/*
 * The calls net_time.c makes that a row makes fail: fail_x = n fails
 * the n-th call from now (1 the next), 0 none.  uid_dir and uid_file
 * move what fstat says of a directory's owner and of a file's.
 */
static int	fail_mkdirat, fail_fstat, fail_read, fail_fchmod, fail_write;
static int	fail_fsync, uid_dir, uid_file;

int	__real_mkdirat(int, const char *, mode_t);
int	__real_fstat(int, struct stat *);
ssize_t	__real_read(int, void *, size_t);
int	__real_fchmod(int, mode_t);
ssize_t	__real_write(int, const void *, size_t);
int	__real_fsync(int);
int	__wrap_mkdirat(int, const char *, mode_t);
int	__wrap_fstat(int, struct stat *);
ssize_t	__wrap_read(int, void *, size_t);
int	__wrap_fchmod(int, mode_t);
ssize_t	__wrap_write(int, const void *, size_t);
int	__wrap_fsync(int);

static int
due(int *n)
{
	if (*n == 0)
		return (0);
	if (--*n != 0)
		return (0);
	errno = EIO;
	return (1);
}

int
__wrap_mkdirat(int d, const char *p, mode_t m)
{
	if (due(&fail_mkdirat)) {
		errno = EACCES;
		return (-1);
	}
	return (__real_mkdirat(d, p, m));
}

int
__wrap_fstat(int fd, struct stat *st)
{
	int	rv;

	if (due(&fail_fstat))
		return (-1);
	rv = __real_fstat(fd, st);
	st->st_uid += S_ISDIR(st->st_mode) ? uid_dir : uid_file;
	return (rv);
}

ssize_t
__wrap_read(int fd, void *b, size_t n)
{
	if (due(&fail_read))
		return (-1);
	return (__real_read(fd, b, n));
}

int
__wrap_fchmod(int fd, mode_t m)
{
	if (due(&fail_fchmod))
		return (-1);
	return (__real_fchmod(fd, m));
}

ssize_t
__wrap_write(int fd, const void *b, size_t n)
{
	if (due(&fail_write))
		return (-1);
	return (__real_write(fd, b, n));
}

int
__wrap_fsync(int fd)
{
	if (due(&fail_fsync))
		return (-1);
	return (__real_fsync(fd));
}

/* A judged state, READY at 10 s. */
static void
fresh(struct net_time *t)
{
	net_time_init(t);
	net_time_judged(t, NET_TIME_FLOOR_MIN, 0);
	net_time_ready(t, 10 * S);
}

static void
test_judge_gate(void)
{
	struct net_time	t;

	net_time_init(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 0, 100 * S) != NULL &&
	    net_time_judge(&t, NET_TIME_STEP, 200 * S, 100 * S) != NULL &&
	    !t.closed && t.offsets == 0,
	    "gate: before the floor is judged, nothing taken, nothing closed");
	fresh(&t);
	tally_check(net_time_judge(&t, 0, 0, 100 * S) != NULL &&
	    net_time_judge(&t, 3, 0, 100 * S) != NULL && !t.closed,
	    "gate: op 0 and 3 are no time record");
	net_time_ready(&t, 50 * S);
	tally_check(t.ready_ns == 10 * S,
	    "gate: a second READY moves no window");
}

static void
test_offset_budget(void)
{
	struct net_time	t;
	int64_t		b, sum;

	/* The first: 500 ppm of the time since boot, the rest clamped. */
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 50 * MS + 1, 100 * S) ==
	    NULL && t.taken == 50 * MS && t.offsets == 1 && t.closed,
	    "offset: at 100 s, 50 ms + 1 ns: taken as 50 ms, 500 ppm; the "
	    "window closed");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, -50 * MS,
	    100 * S) == NULL &&
	    t.taken == -50 * MS && t.offsets == 1 && t.last_ns == 100 * S,
	    "offset: at 100 s, -50 ms: taken whole");
	/* Then one a 32 s, 500 ppm of the time since the last. */
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 0, 100 * S +
	    NET_TIME_INTERVAL - 1) != NULL && t.offsets == 1,
	    "offset: 1 ns short of 32 s after the last: refused");
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, -16 * MS - 1, 100 * S +
	    NET_TIME_INTERVAL) == NULL && t.taken == -16 * MS &&
	    t.offsets == 2, "offset: at 32 s, -16 ms - 1 ns: taken as -16 ms");
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 0, 99 * S) != NULL,
	    "offset: a time before the last one: refused");
	/* The cap, where 500 ppm would give more. */
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 181 * S,
	    1000 * S) == NULL &&
	    t.taken == NET_TIME_OFFSET_MAX,
	    "offset: at 1000 s, 181 s: taken as 128 ms, the cap");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, -NET_TIME_OFFSET_MAX,
	    1000 * S) == NULL && t.taken == -NET_TIME_OFFSET_MAX,
	    "offset: at 1000 s, -128 ms: taken whole");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, INT64_MIN, 1000 * S) ==
	    NULL && t.taken == -NET_TIME_OFFSET_MAX,
	    "offset: INT64_MIN: taken as -128 ms, no overflow");
	/*
	 * A hostile net VM that sends, each second of a day, 0.5 s and then
	 * 128 ms: what dom0 takes, summed, is at most 500 ppm of the day.
	 */
	fresh(&t);
	sum = 0;
	for (b = S; b <= 86400 * S; b += S) {
		if (net_time_judge(&t, NET_TIME_OFFSET, S / 2, b) == NULL)
			sum += t.taken;
		if (net_time_judge(&t, NET_TIME_OFFSET, NET_TIME_OFFSET_MAX,
		    b) == NULL)
			sum += t.taken;
	}
	tally_check(sum <= 86400 * S / NET_TIME_PPM_DIV && sum > 40 * S,
	    "offset: 0.5 s and 128 ms each second of a day: 43.2 s at most "
	    "taken");
	/* The first budget runs from the boot, not from the judging. */
	net_time_init(&t);
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 50 * S);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 50 * MS,
	    100 * S) == NULL,
	    "offset: judged at 50 s, at 100 s 50 ms: 500 ppm of the boot's");
	/* A STEP moves CLOCK_REALTIME, never BOOTTIME: no budget opens. */
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 200 * S,
	    20 * S) == NULL &&
	    net_time_judge(&t, NET_TIME_OFFSET, 16 * MS, 21 * S) == NULL &&
	    t.taken == 10500 * 1000,
	    "offset: after a 200 s STEP at 20 s, 21 s of BOOTTIME: 10.5 ms");
}

static void
test_step_window(void)
{
	struct net_time	t;

	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S,
	    20 * S) == NULL &&
	    t.closed && !t.back, "step: the first, +181 s: taken");
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 21 * S) != NULL,
	    "step: a second: refused");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 10 * S +
	    NET_TIME_WINDOW) == NULL, "step: at READY + 60 s: taken");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 10 * S +
	    NET_TIME_WINDOW + 1) != NULL && t.closed,
	    "step: at READY + 60 s + 1 ns: refused, the window closed");
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 20 * S) != NULL,
	    "step: after a refusal the window stays closed");
	net_time_init(&t);
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 0);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 20 * S) != NULL,
	    "step: before any READY: refused");
	fresh(&t);
	(void)net_time_judge(&t, NET_TIME_OFFSET, 0, 20 * S);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 21 * S) != NULL,
	    "step: after an OFFSET was taken: refused");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, NET_TIME_STEP_MIN,
	    20 * S) !=
	    NULL, "step: 128 ms exactly: the PLL's, refused");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, -NET_TIME_STEP_MIN - 1,
	    20 * S) == NULL && t.back,
	    "step: -128 ms - 1 ns: taken, backward");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, NET_TIME_STEP_MAX,
	    20 * S) ==
	    NULL, "step: 366 days: taken");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, -NET_TIME_STEP_MAX,
	    20 * S) ==
	    NULL && t.back, "step: -366 days: taken");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, NET_TIME_STEP_MAX + 1,
	    20 * S) != NULL, "step: 366 days + 1 ns: refused");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, -NET_TIME_STEP_MAX - 1,
	    20 * S) != NULL && !t.back, "step: -366 days - 1 ns: refused");
	fresh(&t);
	tally_check(net_time_judge(&t, NET_TIME_STEP, INT64_MIN,
	    20 * S) != NULL,
	    "step: INT64_MIN: refused, no overflow");
	net_time_init(&t);
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 0);
	(void)net_time_judge(&t, NET_TIME_STEP, 181 * S, 5 * S);
	net_time_ready(&t, 10 * S);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 20 * S) != NULL,
	    "step: one before READY closes the window: none after READY");
	net_time_init(&t);
	tally_check(net_time_judge(&t, NET_TIME_OFFSET, 1 * S, 20 * S) != NULL,
	    "step: an OFFSET before the floor is judged: refused");
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 0);
	net_time_ready(&t, 10 * S);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 181 * S, 21 * S) == NULL,
	    "step: a refused OFFSET leaves the window open");
}

/*
 * A STEP over 30 days raises ALERT_NET_TIME_STEP; one of 30 days or under
 * does not, either way, and 366 days still steps once a boot.
 */
static void
test_step_far(void)
{
	const int64_t	day = 86400 * S;

	tally_check(net_time_step_far(31 * day) &&
	    net_time_step_far(-31 * day) &&
	    net_time_step_far(NET_TIME_STEP_FAR + 1) &&
	    net_time_step_far(INT64_MIN),
	    "step far: over 30 days, either way: the alert");
	tally_check(!net_time_step_far(29 * day) &&
	    !net_time_step_far(-29 * day) &&
	    !net_time_step_far(NET_TIME_STEP_FAR) &&
	    !net_time_step_far(181 * S),
	    "step far: 30 days or under: no alert");
	tally_check(NET_TIME_STEP_MAX == 366 * day,
	    "step far: the step itself still up to 366 days");
}

static void
test_tx(void)
{
	struct timex	tx;

	net_time_offset_tx(&tx, -5 * MS);
	tally_check(tx.modes == (ADJ_OFFSET | ADJ_NANO | ADJ_STATUS |
	    ADJ_TIMECONST) && tx.offset == -5 * MS &&
	    tx.status == (STA_PLL | STA_UNSYNC) &&
	    tx.constant == NET_TIME_TC && NET_TIME_TC == 5 &&
	    tx.maxerror == 0,
	    "tx: an OFFSET: nano, STA_PLL | STA_UNSYNC, constant 5");
	net_time_step_tx(&tx, -1300 * MS);
	tally_check(tx.modes == (ADJ_SETOFFSET | ADJ_NANO) &&
	    tx.time.tv_sec == -2 && tx.time.tv_usec == 700000000,
	    "tx: a STEP of -1.3 s: {-2, 700000000}");
	net_time_step_tx(&tx, 1300 * MS);
	tally_check(tx.time.tv_sec == 1 && tx.time.tv_usec == 300000000,
	    "tx: a STEP of 1.3 s: {1, 300000000}");
	net_time_step_tx(&tx, -S);
	tally_check(tx.time.tv_sec == -1 && tx.time.tv_usec == 0,
	    "tx: a STEP of -1 s: {-1, 0}");
}

/* A stub clock_adjtime: counts, keeps what it was handed. */
static int		adj_calls, adj_rv;
static clockid_t	adj_clock;
static struct timex	adj_tx;

static int
adj(clockid_t c, struct timex *tx)
{
	adj_calls++;
	adj_clock = c;
	adj_tx = *tx;
	return (adj_rv);
}

static void
test_take(void)
{
	struct net_time	t;
	int		rc;

	fresh(&t);
	adj_calls = 0;
	adj_rv = TIME_ERROR;
	tally_check(net_time_take(&t, NET_TIME_OFFSET, 5 * MS, 100 * S, 0, adj,
	    &rc) == NULL && rc == 0 && adj_calls == 0 && t.offsets == 1,
	    "take: off PID 1: taken, judged, no call");
	tally_check(net_time_take(&t, NET_TIME_OFFSET, 5 * MS, 100 * S + S, 1,
	    adj,
	    &rc) != NULL && rc == -1 && adj_calls == 0,
	    "take: refused: no call, rc -1");
	tally_check(net_time_take(&t, NET_TIME_OFFSET, -5 * MS, 100 * S +
	    NET_TIME_INTERVAL, 1, adj, &rc) == NULL && rc == TIME_ERROR &&
	    adj_calls == 1 && adj_clock == CLOCK_REALTIME &&
	    adj_tx.modes == (ADJ_OFFSET | ADJ_NANO | ADJ_STATUS |
	    ADJ_TIMECONST) && adj_tx.offset == -5 * MS &&
	    adj_tx.status == (STA_PLL | STA_UNSYNC) &&
	    adj_tx.constant == NET_TIME_TC,
	    "take: an OFFSET as PID 1: one call, read back; TIME_ERROR "
	    "handed back as it came");
	fresh(&t);
	adj_rv = -1;
	tally_check(net_time_take(&t, NET_TIME_STEP, -1300 * MS - 180 * S,
	    20 * S,
	    1, adj, &rc) == NULL && rc == -1 && adj_calls == 2 &&
	    adj_tx.modes == (ADJ_SETOFFSET | ADJ_NANO) &&
	    adj_tx.time.tv_sec == -182 && adj_tx.time.tv_usec == 700000000,
	    "take: a STEP as PID 1: one call, read back; its -1 handed back");
}

static void
test_floor_sec(void)
{
	struct net_time	t;

	net_time_init(&t);
	tally_check(net_time_floor_sec(&t, 10 * S) == -1,
	    "floor sec: before judged: none");
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 5 * S);
	tally_check(net_time_floor_sec(&t, 3605 * S + S - 1) ==
	    NET_TIME_FLOOR_MIN + 3600,
	    "floor sec: the boot clock plus the whole seconds since");
	tally_check(net_time_floor_sec(&t, 4 * S) == -1,
	    "floor sec: a time before the boot's: none");
	net_time_ready(&t, 10 * S);
	tally_check(net_time_judge(&t, NET_TIME_STEP, 200 * S,
	    11 * S) == NULL &&
	    net_time_floor_sec(&t, 12 * S) == NET_TIME_FLOOR_MIN + 7,
	    "floor sec: a forward STEP does not move it");
	net_time_init(&t);
	net_time_judged(&t, NET_TIME_FLOOR_MIN, 5 * S);
	net_time_ready(&t, 10 * S);
	tally_check(net_time_judge(&t, NET_TIME_STEP, -200 * S,
	    11 * S) == NULL &&
	    net_time_floor_sec(&t, 12 * S) == -1,
	    "floor sec: after a backward STEP: none, the rest of the boot");
}

static void
test_floor_step(void)
{
	int64_t	f = NET_TIME_FLOOR_MIN + 1000;

	tally_check(net_time_floor_step(f - 1, 1, f) == f,
	    "floor step: a clock 1 s behind the floor read: stepped to it");
	tally_check(net_time_floor_step(f, 1, f) == -1 &&
	    net_time_floor_step(f + 1, 1, f) == -1,
	    "floor step: at or past it: untouched");
	tally_check(net_time_floor_step(0, 0, 0) == NET_TIME_FLOOR_MIN &&
	    net_time_floor_step(NET_TIME_FLOOR_MIN, 0, f) == -1,
	    "floor step: none read: the least floor, a dead RTC's");
	tally_check(net_time_floor_step(0, 1, NET_TIME_FLOOR_MIN - 5) ==
	    NET_TIME_FLOOR_MIN, "floor step: never below the least floor");
}

static void
test_say(void)
{
	struct net_time_say	s;

	memset(&s, 0, sizeof(s));
	tally_check(net_time_say(&s, S / 2) == 1,
	    "say: the first, 0.5 s into the boot, is said");
	memset(&s, 0, sizeof(s));
	tally_check(net_time_say(&s, 5 * S) == 1, "say: the first is said");
	tally_check(net_time_say(&s, 6 * S - 1) == 0 && s.held == 1,
	    "say: 1 ns short of a second: held, counted");
	tally_check(net_time_say(&s, 6 * S) == 2 && s.held == 0,
	    "say: a second on: said with the two, the count 0");
	tally_check(net_time_say(&s, 6 * S) == 0 && net_time_say(&s,
	    7 * S) == 2,
	    "say: again, one held and one said");
}

static int
parse(const char *s, int64_t *v)
{
	return (net_time_floor_parse(s, strlen(s), v));
}

static void
test_floor_parse(void)
{
	char	buf[32];
	int64_t	v = 0;

	tally_check(parse("1767225600", &v) == 0 && v == NET_TIME_FLOOR_MIN,
	    "parse: the least floor");
	tally_check(parse("1767225601\n", &v) == 0 &&
	    v == NET_TIME_FLOOR_MIN + 1,
	    "parse: one newline");
	(void)snprintf(buf, sizeof(buf), "%lld", (long long)NET_TIME_FLOOR_MAX);
	tally_check(parse(buf, &v) == 0 && v == NET_TIME_FLOOR_MAX,
	    "parse: the greatest floor");
	(void)snprintf(buf, sizeof(buf), "%lld",
	    (long long)NET_TIME_FLOOR_MAX + 1);
	tally_check(parse(buf, &v) == -1, "parse: past 30 years");
	tally_check(parse("1767225599", &v) == -1, "parse: before 2026");
	tally_check(parse("", &v) == -1 && parse("\n", &v) == -1,
	    "parse: empty, and a newline alone");
	tally_check(parse("+767225600", &v) == -1 && parse(" 1767225600", &v) ==
	    -1 && parse("1767225600\n\n", &v) == -1 &&
	    parse("17672256a0", &v) == -1,
	    "parse: a sign, a space, two newlines, a letter");
	tally_check(parse("99999999999999999999", &v) == -1 &&
	    parse("01767225600", &v) == -1 &&
	    parse("0000000000000000001767225600", &v) == -1,
	    "parse: 20 digits, a zero ahead, and 28");
}

static int	dfd;

/* Remove what a row left: the floor, its tmp and its directory. */
static void
clean(void)
{
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE,
	    AT_REMOVEDIR);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP, 0);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP,
	    AT_REMOVEDIR);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/x", 0);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR, 0);
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR, AT_REMOVEDIR);
	(void)unlinkat(dfd, "elsewhere", 0);
	(void)unlinkat(dfd, "elsewhere", AT_REMOVEDIR);
}

static void
put(const char *s, mode_t m)
{
	int	fd;

	fd = openat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE,
	    O_WRONLY | O_CREAT | O_TRUNC, m);
	if (fd == -1 || __real_write(fd, s, strlen(s)) != (ssize_t)strlen(s) ||
	    fchmodat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, m, 0) !=
	    0) {
		perror("put");
		exit(1);
	}
	(void)close(fd);
}

static int
rd(int64_t *v, const char **why)
{
	*v = 0;
	*why = NULL;
	return (net_time_floor_read(dfd, v, why));
}

static void
test_floor_read(void)
{
	const char	*why;
	int64_t		v;

	clean();
	tally_check(rd(&v, &why) == -1 && strcmp(why, "none") == 0,
	    "read: no directory: none");
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR, 0700);
	tally_check(rd(&v, &why) == -1 && strcmp(why, "none") == 0,
	    "read: no file: none");
	put("1767225700\n", 0600);
	tally_check(rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 100,
	    "read: a floor, 0600, ours");
	put("1767225700\n", 0644);
	tally_check(rd(&v, &why) == -1 && v == 0, "read: 0644: refused");
	put("1767225700\n", 0600);
	uid_file = 1;
	tally_check(rd(&v, &why) == -1 && strcmp(why,
	    "not a regular file of ours, 0600") == 0,
	    "read: another's file: refused");
	uid_file = 0;
	fail_fstat = 2;
	tally_check(rd(&v, &why) == -1 && fail_fstat == 0,
	    "read: the file's fstat fails: refused");
	fail_read = 1;
	tally_check(rd(&v, &why) == -1 && strcmp(why, "not a floor") == 0,
	    "read: its read fails: not a floor");
	put("17672257001767225700176722570017672257", 0600);
	tally_check(rd(&v, &why) == -1 && strcmp(why, "not a floor") == 0,
	    "read: 38 bytes: not a floor");
	put("banana", 0600);
	tally_check(rd(&v, &why) == -1 && strcmp(why, "not a floor") == 0,
	    "read: not decimal: not a floor");
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0);
	(void)close(openat(dfd, "elsewhere", O_WRONLY | O_CREAT, 0600));
	(void)symlinkat("../elsewhere", dfd,
	    NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE);
	tally_check(rd(&v, &why) == -1 && strcmp(why, "it would not open") == 0,
	    "read: the floor a symlink: not followed, refused");
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0);
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0700);
	tally_check(rd(&v, &why) == -1, "read: the floor a directory: refused");
	clean();
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR, 0755);
	(void)fchmodat(dfd, NET_TIME_FLOOR_DIR, 0755, 0);
	tally_check(rd(&v, &why) == -1, "read: its directory 0755: refused");
	clean();
	(void)mkdirat(dfd, "elsewhere", 0700);
	(void)symlinkat("elsewhere", dfd, NET_TIME_FLOOR_DIR);
	tally_check(rd(&v, &why) == -1 &&
	    strcmp(why, "its directory would not open") == 0,
	    "read: its directory a symlink: not followed, refused");
	clean();
	(void)close(openat(dfd, NET_TIME_FLOOR_DIR, O_WRONLY | O_CREAT, 0700));
	tally_check(rd(&v, &why) == -1, "read: its directory a file: refused");
	clean();
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR, 0700);
	fail_fstat = 1;
	tally_check(rd(&v, &why) == -1, "read: the directory's fstat fails");
	uid_dir = 1;
	tally_check(rd(&v, &why) == -1 && strcmp(why,
	    "its directory is not ours, 0700") == 0,
	    "read: another's directory: refused");
	uid_dir = 0;
}

static void
test_floor_write(void)
{
	struct stat	st;
	const char	*why;
	int64_t		v;

	clean();
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 5,
	    &why) == 0 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 5 &&
	    fstatat(dfd, NET_TIME_FLOOR_DIR, &st, 0) == 0 &&
	    (st.st_mode & 07777) == 0700 &&
	    fstatat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP, &st, 0) ==
	    -1, "write: made its directory 0700, read back, no tmp left");
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN - 1,
	    &why) == -1 &&
	    net_time_floor_write(dfd, NET_TIME_FLOOR_MAX + 1, &why) == -1 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 5,
	    "write: out of bounds: refused, the old floor kept");
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 6,
	    &why) == 0 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 6,
	    "write: over an old floor");
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP, 0700);
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 7,
	    &why) == -1 &&
	    strcmp(why, "its new file could not be made") == 0 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 6,
	    "write: its tmp a directory: refused, the old floor kept");
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP,
	    AT_REMOVEDIR);
	(void)close(openat(dfd, "elsewhere", O_WRONLY | O_CREAT, 0600));
	(void)symlinkat("../elsewhere", dfd,
	    NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP);
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 8,
	    &why) == 0 &&
	    fstatat(dfd, "elsewhere", &st, 0) == 0 && st.st_size == 0,
	    "write: a symlink as its tmp: removed, its target untouched");
	fail_fchmod = 1;
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 9,
	    &why) == -1 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 8,
	    "write: fchmod fails: the old floor kept");
	fail_write = 1;
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 9,
	    &why) == -1 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 8,
	    "write: write fails: the old floor kept");
	fail_fsync = 1;
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 9,
	    &why) == -1 &&
	    strcmp(why, "its new file could not be written") == 0 &&
	    rd(&v, &why) == 0 && v == NET_TIME_FLOOR_MIN + 8 &&
	    fstatat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP, &st, 0) ==
	    -1, "write: the file's fsync fails: the old floor, no tmp left");
	fail_fsync = 2;
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 9,
	    &why) == -1 &&
	    strcmp(why, "its directory could not be synced") == 0,
	    "write: the directory's fsync fails: said");
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0);
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, 0700);
	(void)close(openat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE "/x",
	    O_WRONLY | O_CREAT, 0600));
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN + 9,
	    &why) == -1 &&
	    strcmp(why, "its new file could not be renamed") == 0 &&
	    fstatat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_TMP, &st, 0) ==
	    -1, "write: the rename fails: said, no tmp left");
	(void)unlinkat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE "/x", 0);
	clean();
	fail_mkdirat = 1;
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN, &why) == -1 &&
	    strcmp(why, "its directory could not be made") == 0,
	    "write: its directory could not be made: said");
	(void)mkdirat(dfd, NET_TIME_FLOOR_DIR, 0755);
	(void)fchmodat(dfd, NET_TIME_FLOOR_DIR, 0755, 0);
	tally_check(net_time_floor_write(dfd, NET_TIME_FLOOR_MIN, &why) == -1 &&
	    fstatat(dfd, NET_TIME_FLOOR_DIR "/" NET_TIME_FLOOR_FILE, &st, 0) ==
	    -1, "write: its directory 0755: refused, nothing written");
	clean();
}

int
main(void)
{
	char	dir[] = "/tmp/test_net_time.XXXXXX";

	tally_plan(92);
	if (mkdtemp(dir) == NULL ||
	    (dfd = open(dir, O_RDONLY | O_DIRECTORY)) == -1) {
		perror(dir);
		return (1);
	}
	test_judge_gate();
	test_offset_budget();
	test_step_window();
	test_step_far();
	test_tx();
	test_take();
	test_floor_sec();
	test_floor_step();
	test_say();
	test_floor_parse();
	test_floor_read();
	test_floor_write();
	clean();
	(void)close(dfd);
	(void)rmdir(dir);
	return (tally_done());
}
