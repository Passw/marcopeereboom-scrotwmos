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
 * The monitor's answers, judged on the state when they come
 * (bin/swm-wl/wl_answer.c): the Wi-Fi choice, F11's asks, a session's
 * CREATE, a hotplugged device's CHECK, the lock's verdict and F9's y.
 * Each rule is the one swm-wl's callers run: trunk_wifi_done,
 * f11_page_done, f11_sample_done, f11_act_done, bus_session_created,
 * input_held_done, dom0_lock_submit, dom0_verify_done, f9_sample_rest.
 */

#include "bin/swm-wl/wl_answer.h"
#include "regress/tally.h"

#include <stdio.h>
#include <string.h>

#define CHECK(c, ...)	(void)tally_check((c), __VA_ARGS__)

/* A scan with one network, its signal n. */
static void
scan_of(struct bus_net_wifi_scan *s, int n)
{
	memset(s, 0, sizeof(*s));
	((unsigned char *)s)[0] = (unsigned char)n;
}

/*
 * M2: CHOOSE's answer acted on only when it still holds -- the radio
 * off since, a newer scan, F5's save or forget, a second ask while one
 * is out: AGAIN, the join never sent; the net VM gone: DROP.
 */
static void
test_wifi(void)
{
	struct ans_wifi			w;
	struct bus_net_wifi_scan	a, b;

	memset(&w, 0, sizeof(w));
	scan_of(&a, 1);
	scan_of(&b, 2);
	CHECK(ans_wifi_ask(&w, &a) == 1 &&
	    ans_wifi_answer(&w, true, false, &a) == ANS_WIFI_SEND,
	    "wifi: its scan still the last, the radio on: the join sent");
	CHECK(ans_wifi_ask(&w, &a) == 1 &&
	    ans_wifi_answer(&w, true, true, &a) == ANS_WIFI_AGAIN,
	    "wifi: the radio turned off since: dropped, made again, no join");
	CHECK(ans_wifi_ask(&w, &a) == 1 &&
	    ans_wifi_answer(&w, true, false, &b) == ANS_WIFI_AGAIN,
	    "wifi: a newer scan since: dropped, made again on it");
	(void)ans_wifi_ask(&w, &a);
	ans_wifi_again(&w);
	CHECK(ans_wifi_answer(&w, true, false, &a) == ANS_WIFI_AGAIN,
	    "wifi: a network saved or forgotten since: dropped, made again");
	CHECK(ans_wifi_ask(&w, &a) == 1 && ans_wifi_ask(&w, &a) == 0 &&
	    ans_wifi_answer(&w, true, false, &a) == ANS_WIFI_AGAIN,
	    "wifi: asked while one is out: no second CHOOSE, made again");
	CHECK(ans_wifi_ask(&w, &a) == 1 &&
	    ans_wifi_answer(&w, false, false, &a) == ANS_WIFI_DROP,
	    "wifi: the net VM gone: dropped");
}

/* M2: F11's state and acts answered for what F11 shows now only. */
static void
test_f11(void)
{
	struct ans_for	f;

	ans_for_set(&f, "work", 0, 0, NULL, 0);
	CHECK(ans_for_same(&f, "work", 0, 0, "", 0),
	    "f11: the session F11 still shows: applied");
	CHECK(!ans_for_same(&f, "play", 0, 0, NULL, 0) &&
	    !ans_for_same(&f, "work", 1, 0, NULL, 0),
	    "f11: another session or share since: dropped");
	ans_for_set(&f, "work", 0, 3600, "Documents", 32);
	CHECK(ans_for_same(&f, "work", 0, 3600, "Documents", 32),
	    "f11: the page F11 still shows: applied");
	CHECK(!ans_for_same(&f, "work", 0, 7200, "Documents", 32) &&
	    !ans_for_same(&f, "work", 0, 3600, "Music", 32) &&
	    !ans_for_same(&f, "work", 0, 3600, "Documents", 0),
	    "f11: another point, path or page since: dropped");
}

/*
 * M1: a session's CREATE: one at a time, UP once; ended meanwhile, its
 * session destroyed on the answer (DESTROY), or nothing left (GONE).
 */
static void
test_start(void)
{
	struct ans_start	s;

	memset(&s, 0, sizeof(s));
	CHECK(ans_start_begin(&s) == 1 && ans_start_begin(&s) == 0,
	    "start: a launch while its CREATE is out sends no second");
	CHECK(ans_start_answer(&s, 0) == ANS_START_UP && !s.creating,
	    "start: its late answer: up, once");
	ans_start_drop(&s);
	CHECK(ans_start_begin(&s) == 1 && ans_start_answer(&s, -1) ==
	    ANS_START_FAILED, "start: refused: not started, said");
	(void)ans_start_begin(&s);
	ans_start_drop(&s);
	CHECK(ans_start_answer(&s, 0) == ANS_START_DESTROY,
	    "start: ended while created: destroyed on its answer");
	(void)ans_start_begin(&s);
	ans_start_drop(&s);
	CHECK(ans_start_answer(&s, -1) == ANS_START_GONE,
	    "start: ended and refused: nothing to destroy");
}

/*
 * Sessions whose CREATE is out count as those up: against the limit at
 * a launch, and in what the end waits for.
 */
static void
test_count(void)
{
	CHECK(ans_start_room(2, 1, 4) && !ans_start_room(2, 2, 4) &&
	    !ans_start_room(0, 4, 4),
	    "count: CREATEs out count against the limit");
	CHECK(ans_start_left(0, 2) == 2 && ans_start_left(3, 1) == 4,
	    "count: the end waits for those created too");
}

static char	owed_seen[ANS_OWED_MAX + 2][32];
static int	owed_n;

static void
owed_run(void *arg, const char *cmd, int ws)
{
	(void)arg;
	(void)snprintf(owed_seen[owed_n++], sizeof(owed_seen[0]), "%s@%d",
	    cmd, ws);
}

/*
 * A spawn during create, held: run once the session is up, in the order
 * asked, one past the room refused; the session never up, each dropped
 * and counted for its caller to say and raise.
 */
static void
test_owed(void)
{
	struct ans_owed	o;
	char		cmd[16];
	int		i, full = 0;

	memset(&o, 0, sizeof(o));
	CHECK(ans_owed_hold(&o, "xterm", 2) == 0 &&
	    ans_owed_hold(&o, "firefox", 3) == 0 && owed_n == 0,
	    "owed: spawns during create held, none run");
	CHECK(ans_owed_take(&o, owed_run, NULL) == 2 && owed_n == 2 &&
	    strcmp(owed_seen[0], "xterm@2") == 0 &&
	    strcmp(owed_seen[1], "firefox@3") == 0 && o.n == 0,
	    "owed: up: each run once, in order");
	for (i = 0; i <= ANS_OWED_MAX; i++) {
		(void)snprintf(cmd, sizeof(cmd), "c%d", i);
		if (ans_owed_hold(&o, cmd, i) != 0)
			full++;
	}
	CHECK(full == 1 && o.n == ANS_OWED_MAX,
	    "owed: one past the room refused");
	owed_n = 0;
	CHECK(ans_owed_drop(&o) == ANS_OWED_MAX && o.n == 0 &&
	    ans_owed_take(&o, owed_run, NULL) == 0 && owed_n == 0,
	    "owed: ended during create: each dropped, counted, never run");
}

/* M1: a hotplugged device: unwired till its answer; gone first, dropped. */
static void
test_dev(void)
{
	CHECK(ans_dev_answer(true, 0, false) == ANS_DEV_DROP &&
	    ans_dev_answer(true, 0, true) == ANS_DEV_DROP,
	    "device: gone before its answer: dropped, nothing wired");
	CHECK(ans_dev_answer(false, 0, false) == ANS_DEV_WIRE_KEPT,
	    "device: kept: wired, kept");
	CHECK(ans_dev_answer(false, -1, false) == ANS_DEV_REFUSE &&
	    ans_dev_answer(false, -1, true) == ANS_DEV_WIRE,
	    "device: not kept: refused, or wired with allow_hotplug");
}

static char		sent_pass[64];
static uintptr_t	sent_gen;
static int		sent_n;

static void
lock_send(const char *pass, uintptr_t gen)
{
	(void)snprintf(sent_pass, sizeof(sent_pass), "%s", pass);
	sent_gen = gen;
	sent_n++;
}

/* Every byte of pass zero. */
static int
wiped(const char *pass, size_t len)
{
	size_t	i;

	for (i = 0; i < len; i++)
		if (pass[i] != '\0')
			return (0);
	return (1);
}

/*
 * L3: the lock's password sent once, the buffer wiped; CHECKING... and
 * no key while the verdict is out; a verdict for an older lock never
 * clears a newer one's.
 */
static void
test_lock(void)
{
	struct ans_lock	l;
	char		pass[32];
	size_t		len;
	uintptr_t	old;

	memset(&l, 0, sizeof(l));
	ans_lock_new(&l);
	(void)snprintf(pass, sizeof(pass), "hunter2");
	len = strlen(pass);
	CHECK(ans_lock_takes_keys(&l) &&
	    strcmp(ans_lock_status(&l, false, false), "READY.") == 0,
	    "lock: ready, taking keys");
	CHECK(ans_lock_submit(&l, pass, sizeof(pass), &len, lock_send) == 1 &&
	    sent_n == 1 && strcmp(sent_pass, "hunter2") == 0 &&
	    wiped(pass, sizeof(pass)) && len == 0,
	    "lock: the password sent once, then the buffer wiped");
	CHECK(!ans_lock_takes_keys(&l) &&
	    strcmp(ans_lock_status(&l, false, false), "CHECKING...") == 0,
	    "lock: CHECKING... and no key while the verdict is out");
	(void)snprintf(pass, sizeof(pass), "again");
	len = strlen(pass);
	CHECK(ans_lock_submit(&l, pass, sizeof(pass), &len, lock_send) == 0 &&
	    sent_n == 1 && wiped(pass, sizeof(pass)),
	    "lock: a second while one is out: not sent, wiped");
	old = sent_gen;
	ans_lock_new(&l);		/* unlocked elsewhere, locked again */
	(void)snprintf(pass, sizeof(pass), "newer");
	len = strlen(pass);
	(void)ans_lock_submit(&l, pass, sizeof(pass), &len, lock_send);
	CHECK(ans_lock_verdict(&l, old, 0) == ANS_LOCK_STALE &&
	    !ans_lock_takes_keys(&l),
	    "lock: the older lock's verdict: never unlocks, never clears");
	CHECK(ans_lock_verdict(&l, sent_gen, -1) == ANS_LOCK_DENIED &&
	    ans_lock_takes_keys(&l) &&
	    strcmp(ans_lock_status(&l, true, false), "?ACCESS DENIED") == 0,
	    "lock: its own verdict: denied, keys again");
	CHECK(strcmp(ans_lock_status(&l, true, true),
	    "MONITOR LOST: UNLOCK UNAVAILABLE") == 0,
	    "lock: the monitor lost: said so, never ?ACCESS DENIED");
}

/*
 * L4: F9's y acts on a sample sent after the key, never one out before
 * it; its answer labelled with the card acted on.
 */
static void
test_f9(void)
{
	struct ans_f9	f;
	unsigned	before, after;

	memset(&f, 0, sizeof(f));
	before = ans_f9_sample(&f);
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, NULL);
	CHECK(!ans_f9_ready(&f, before, "0000:02:00.0", 1, 0x10de, 0x28b0,
	    "APPROVE"), "f9: the sample out before y: not acted on");
	after = ans_f9_sample(&f);
	CHECK(ans_f9_ready(&f, after, "0000:02:00.0", 1, 0x10de, 0x28b0,
	    "MEASURE") && strcmp(f.addr, "0000:02:00.0") == 0 &&
	    strcmp(f.tag, "MEASURE") == 0,
	    "f9: the sample after y: acted on, labelled with its card");
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:02:00.0", 1,
	    0x10de, 0x28b0, "APPROVE") && strcmp(f.addr, "0000:02:00.0") == 0,
	    "f9: once: no second act, the label kept");

	/* y on A, Esc, B opened, the sample in: nothing acted on. */
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, NULL);
	ans_f9_cancel(&f);		/* Esc */
	ans_f9_cancel(&f);		/* B opened */
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:03:00.0", 1,
	    0x8086, 0x56a0, "APPROVE"),
	    "f9: y on A, Esc, B opened, a sample: B never approved");
	/* y on A, Esc, A opened again, the sample in: Esc ended that y. */
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, NULL);
	ans_f9_cancel(&f);		/* Esc */
	ans_f9_cancel(&f);		/* A opened again */
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:02:00.0", 1,
	    0x10de, 0x28b0, "APPROVE"),
	    "f9: y on A, Esc, A reopened, a sample: nothing acted on");
	/* y on A, B open when the sample comes (no Esc seen): nothing. */
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, NULL);
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:03:00.0", 1,
	    0x8086, 0x56a0, "APPROVE") && !f.confirm,
	    "f9: y on A, B open when the sample comes: not acted, y gone");
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, NULL);
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:02:00.0", 2,
	    0x10de, 0x28b0, "MEASURE"),
	    "f9: the same card, another act now: not acted");
	/* A ROM's y holds its password: kept for the act, wiped otherwise. */
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, "pw");
	CHECK(ans_f9_ready(&f, ans_f9_sample(&f), "0000:02:00.0", 1, 0x10de,
	    0x28b0, "APPROVE") && strcmp(f.pass, "pw") == 0,
	    "f9: a ROM's y: its password kept for the act");
	ans_f9_cancel(&f);
	CHECK(f.pass[0] == '\0', "f9: the act done: its password wiped");
	ans_f9_yes(&f, "0000:02:00.0", 1, 0x10de, 0x28b0, "pw");
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:03:00.0", 1,
	    0x8086, 0x56a0, "APPROVE") && f.pass[0] == '\0',
	    "f9: a ROM's y, another card open: its password wiped");
}

/*
 * The password box (F11's, F9's): a character's bytes kept, one * each;
 * Backspace one character back; Enter DONE with one, EMPTY with none.
 */
static void
test_pass(void)
{
	struct ans_pass	p;
	char		raw[96];

	memset(&p, 0, sizeof(p));
	CHECK(ans_pass_key(&p, ANS_PASS_ENTER, NULL, 0) == ANS_PASS_EMPTY,
	    "pass: Enter with none: empty");
	CHECK(ans_pass_key(&p, ANS_PASS_CHAR, "a", 1) == ANS_PASS_DRAW &&
	    ans_pass_key(&p, ANS_PASS_CHAR, "\xc3\xa9", 2) == ANS_PASS_DRAW &&
	    ans_pass_key(&p, ANS_PASS_CHAR, NULL, 0) == ANS_PASS_NONE &&
	    ans_pass_key(&p, ANS_PASS_CHAR, "\t", 1) == ANS_PASS_NONE &&
	    p.len == 3 && p.chars == 2, "pass: characters kept, controls not");
	ans_pass_line(&p, raw, sizeof(raw));
	CHECK(strcmp(raw, "Password: **_") == 0, "pass: one * a character");
	CHECK(ans_pass_key(&p, ANS_PASS_BACK, NULL, 0) == ANS_PASS_DRAW &&
	    strcmp(p.pass, "a") == 0 && p.chars == 1 &&
	    ans_pass_key(&p, ANS_PASS_ENTER, NULL, 0) == ANS_PASS_DONE,
	    "pass: Backspace a whole character back; Enter with one: done");
	ans_pass_clear(&p);
	CHECK(p.len == 0 && p.chars == 0 && p.pass[0] == '\0',
	    "pass: cleared, wiped");
}

int
main(void)
{
	tally_plan(46);
	test_wifi();
	test_f11();
	test_start();
	test_count();
	test_owed();
	test_dev();
	test_lock();
	test_f9();
	test_pass();
	return (tally_done());
}
