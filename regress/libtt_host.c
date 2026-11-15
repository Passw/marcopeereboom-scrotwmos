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
 * The fake host of libtt's tests (test_libtt, test_libtt_root): every
 * answer fixed, each session's record a plain file in its directory.
 */

#include "lib/libtt/tt.h"
#include "lib/libsession/mon_place.h"	/* PLACE_REC */
#include "lib/libsession/mon_tm.h"	/* TM_NET_* */

#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "libtt_host.h"

const char	*fh_store;

uint64_t	fh_skew_ms;
int		fh_net = TM_NET_NO;
int		fh_net_busy;	/* vm_net's calls that say a port is held */
int		fh_worlds;
uint64_t	fh_world_gen;
int		fh_image_on;
int		fh_screen_on;
uint8_t		fh_image[KEYS_HOME_KEY_LEN];
uint8_t		fh_world_key[KEYS_HOME_KEY_LEN];

/* The fake host: every answer fixed, the record a plain struct. */
static uint64_t
fh_now_ms(void *arg)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000 +
	    fh_skew_ms);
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
	return (open(fh_store, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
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
	/* As the store gives it back: a record keeps no home key. */
	explicit_bzero(r->place.home, sizeof(r->place.home));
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

/*
 * The record's room, on a page wiped in a forked child as the monitor's
 * secrets' page is (monitor_keys_place_scratch).  NULL if none.
 */
static struct keys_place_rec *
fh_record_scratch(void *arg)
{
	static struct keys_place_rec	*s;
	void				*p;

	if (s != NULL)
		return (s);
	if ((p = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_PRIVATE |
	    MAP_ANONYMOUS, -1, 0)) == MAP_FAILED)
		return (NULL);
	if (madvise(p, sizeof(*s), MADV_WIPEONFORK) != 0) {
		(void)munmap(p, sizeof(*s));
		return (NULL);
	}
	return (s = p);
}

/* A session's directory: its name in hex, zeros after, 32 digits. */
int
fh_dir(void *arg, const char *session, char *out)
{
	static const uint8_t	m[KEYS_MASTER_LEN];

	/* keys_tt_dir's own rule and name, under a master of zeros. */
	return (keys_tt_dir(m, session, out));
}

static int
fh_adopt(void *arg, int dfd, const char *dir, const char *label)
{
	return (0);
}

/* The screen hash, a fixed one when fh_screen_on; else none. */
static int
fh_screen_hash(void *arg, uint8_t *out, size_t len)
{
	if (!fh_screen_on)
		return (-1);
	memset(out, 0x33, len);
	return (0);
}

/* The share's key held, a fixed one; a home's not. */
static int
fh_home_key(void *arg, const char *image, uint8_t *out, size_t len)
{
	if (strcmp(image, TT_SHARE) != 0 || len != KEYS_HOME_KEY_LEN)
		return (-1);
	memset(out, 0x5a, len);
	return (0);
}

/* The world's file: under a master of zeros, as fh_dir's. */
static size_t
fh_world(void *arg, const struct keys_place_rec *rec, const uint8_t *key,
    uint64_t gen, uint8_t *out, size_t cap)
{
	static const uint8_t		m[KEYS_MASTER_LEN];
	static struct keys_world_state	s;
	static uint8_t			pt[KEYS_WORLD_PT_LEN];
	size_t				n;

	fh_worlds++;
	fh_world_gen = gen;
	memcpy(fh_world_key, key, sizeof(fh_world_key));
	memset(&s, 0, sizeof(s));
	memset(pt, 0, sizeof(pt));
	s.rec = *rec;
	memcpy(s.conf, "points = on\n", 12);
	s.conflen = 12;
	memcpy(s.host, "fh", 2);
	s.hostlen = 2;
	if ((n = keys_world_state_build(&s, pt + KEYS_WORLD_BODY_HDR,
	    KEYS_WORLD_BODY_LEN)) == 0)
		return (0);
	return (keys_world_seal(m, key, gen, pt, n, out, cap));
}

/* An image's own key, a VM's or a root's: fh_image when on, else none. */
static int
fh_image_key(void *arg, const char *label, uint8_t *out, size_t len)
{
	if (!fh_image_on || len != sizeof(fh_image))
		return (-1);
	memcpy(out, fh_image, len);
	return (0);
}

/*
 * The screen's password, FH_PASS: a wrong one opens a wait, as the lock
 * screen's backoff does, every check in it denied unchecked, until a test
 * clears fh_wait.
 */
int	fh_wait;

static int
fh_check(void *arg, const char *pass, int *throttled)
{
	if ((*throttled = fh_wait))
		return (0);
	if (strcmp(pass, FH_PASS) == 0)
		return (1);
	fh_wait = 1;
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
	*wait = 0;
	*busy = fh_net_busy > 0;
	if (fh_net_busy > 0)
		fh_net_busy--;
	return (fh_net);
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

const struct tt_host	fh = {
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
	.home_key = fh_home_key,
	.image_key = fh_image_key,
	.world = fh_world,
	.screen_hash = fh_screen_hash,
	.screen_check = fh_check,
	.session_ns = fh_session_ns,
	.label = fh_label,
	.vm_net = fh_vm_net,
	.vm_start = fh_vm_start,
	.vm_reaped = fh_vm_reaped,
	.vm_end = fh_none,
};
