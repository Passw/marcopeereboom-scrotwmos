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

/* F11's page, state and acts answered for what F11 shows now only. */
static void
test_f11(void)
{
	struct ans_for	f;

	ans_for_set(&f, "work", 0, "Documents", 40);
	CHECK(ans_for_same(&f, "work", 0, "Documents", 40),
	    "f11: the page F11 still shows: applied");
	CHECK(!ans_for_same(&f, "play", 0, "Documents", 40) &&
	    !ans_for_same(&f, "work", 1, "Documents", 40) &&
	    !ans_for_same(&f, "work", 0, "Music", 40) &&
	    !ans_for_same(&f, "work", 0, "Documents", 0),
	    "f11: another session, share, path or page since: dropped");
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
	    strcmp(ans_lock_status(&l, false), "READY.") == 0,
	    "lock: ready, taking keys");
	CHECK(ans_lock_submit(&l, pass, sizeof(pass), &len, lock_send) == 1 &&
	    sent_n == 1 && strcmp(sent_pass, "hunter2") == 0 &&
	    wiped(pass, sizeof(pass)) && len == 0,
	    "lock: the password sent once, then the buffer wiped");
	CHECK(!ans_lock_takes_keys(&l) &&
	    strcmp(ans_lock_status(&l, false), "CHECKING...") == 0,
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
	    strcmp(ans_lock_status(&l, true), "?ACCESS DENIED") == 0,
	    "lock: its own verdict: denied, keys again");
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
	ans_f9_yes(&f);
	CHECK(!ans_f9_ready(&f, before, "0000:01:00.0", "APPROVE"),
	    "f9: the sample out before y: not acted on");
	after = ans_f9_sample(&f);
	CHECK(ans_f9_ready(&f, after, "0000:02:00.0", "MEASURE") &&
	    strcmp(f.addr, "0000:02:00.0") == 0 &&
	    strcmp(f.tag, "MEASURE") == 0,
	    "f9: the sample after y: acted on, labelled with its card");
	CHECK(!ans_f9_ready(&f, ans_f9_sample(&f), "0000:03:00.0",
	    "APPROVE") && strcmp(f.addr, "0000:02:00.0") == 0,
	    "f9: once: no second act, the label kept");
}

int
main(void)
{
	tally_plan(25);
	test_wifi();
	test_f11();
	test_start();
	test_dev();
	test_lock();
	test_f9();
	return (tally_done());
}
