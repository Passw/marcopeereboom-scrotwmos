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

#ifndef _SWM_WL_ANSWER_H_
#define _SWM_WL_ANSWER_H_

/*
 * The monitor's answers, never waited on (privsep_async_*), judged on the
 * state when they come, not the state they were asked in: what each
 * caller does with one, apart from its wlroots and its panels, so a unit
 * test holds each rule (test_wl_answer).
 */

#include "bin/swm-wl/wl_fscreen.h"	/* enum panel_answer */
#include "lib/libbus/bus_msg.h"		/* bus_net_wifi_scan */
#include "lib/libkeys/keys.h"		/* KEYS_SCREEN_PASS_MAX */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The Wi-Fi choice (trunk_wifi, CHOOSE): asked on a scan; one out, a
 * newer ask -- a scan, F5's save or forget -- marks it again.  Its
 * answer: SEND the join it holds; AGAIN, dropped and the choice made
 * again on what is now (the radio turned off since, a newer scan, asked
 * again meanwhile); DROP, the net VM gone.
 */
struct ans_wifi {
	struct bus_net_wifi_scan	asked;
	bool				out;
	bool				again;
};
enum ans_wifi_do { ANS_WIFI_SEND, ANS_WIFI_AGAIN, ANS_WIFI_DROP };
/* 1 asked now, its scan kept; 0 one out, marked again. */
int		ans_wifi_ask(struct ans_wifi *, const struct bus_net_wifi_scan *);
void		ans_wifi_again(struct ans_wifi *);
enum ans_wifi_do ans_wifi_answer(struct ans_wifi *, bool ready, bool radio_off,
		    const struct bus_net_wifi_scan *now);

/*
 * What an ask was for (F11's state, page and acts): its session and share,
 * and a page's point, path and top, kept as it was sent; an answer for
 * another than F11 shows now is dropped.  The state and the acts have no
 * page: hour 0, path NULL, top 0.
 */
struct ans_for {
	char		session[64];
	int		share;
	long long	hour;
	char		path[4096];
	long long	top;
};
void	ans_for_set(struct ans_for *, const char *session, int share,
	    long long hour, const char *path, long long top);
bool	ans_for_same(const struct ans_for *, const char *session, int share,
	    long long hour, const char *path, long long top);

/*
 * A session's CREATE out (session_bus_launch): one start of a name at a
 * time; ended meanwhile, dropped.  Its answer: UP once; FAILED; DESTROY,
 * created but ended meanwhile; GONE, ended and not created.
 */
struct ans_start {
	bool	creating;
	bool	dropped;
};
enum ans_start_do { ANS_START_UP, ANS_START_FAILED, ANS_START_DESTROY,
	ANS_START_GONE };
/* 1 asked now; 0 one already out, no second. */
int		ans_start_begin(struct ans_start *);
void		ans_start_drop(struct ans_start *);
enum ans_start_do ans_start_answer(struct ans_start *, int rc);

/*
 * The sessions counted against BUS_MAX_SESSIONS and at the end's wait:
 * those up and those whose CREATE is out alike.
 */
bool		ans_start_room(unsigned up, unsigned creating, unsigned max);
unsigned	ans_start_left(unsigned up, unsigned creating);

/*
 * The spawns held for a session not yet up -- its CREATE out, its guest
 * booting -- in the order asked, ANS_OWED_MAX at most (one more
 * refused, -1).  Up, each run in order (ans_owed_take); never up, each
 * dropped (ans_owed_drop: the count, for its caller to say and raise).
 */
#define ANS_OWED_MAX	8
struct ans_owed {
	char		cmd[ANS_OWED_MAX][BUS_SPAWN_CMD_MAX];
	int		ws[ANS_OWED_MAX];
	unsigned	n;
};
int		ans_owed_hold(struct ans_owed *, const char *cmd, int ws);
unsigned	ans_owed_take(struct ans_owed *,
		    void (*)(void *, const char *, int), void *);
unsigned	ans_owed_drop(struct ans_owed *);

/*
 * A hotplugged device held for its DEVICE CHECK: gone before the
 * answer, DROP (nothing wired); kept, WIRE_KEPT; not, WIRE with
 * allow_hotplug, else REFUSE.
 */
enum ans_dev_do { ANS_DEV_DROP, ANS_DEV_WIRE_KEPT, ANS_DEV_WIRE,
	ANS_DEV_REFUSE };
enum ans_dev_do	ans_dev_answer(bool gone, int rc, bool allow_hotplug);

/*
 * The lock (wl_lock.c): each lock its generation; a password sent
 * (ans_lock_submit: send called, then the buffer wiped whatever came)
 * makes it verifying, which takes no key and says CHECKING...; a verdict
 * for another generation is STALE and touches nothing; its own UNLOCKs
 * or is DENIED.  The stream to the monitor lost: MONITOR LOST, unlock
 * unavailable, never ?ACCESS DENIED, so no password is typed again.
 */
struct ans_lock {
	uintptr_t	gen;
	bool		verifying;
};
enum ans_lock_do { ANS_LOCK_STALE, ANS_LOCK_UNLOCK, ANS_LOCK_DENIED };
void		ans_lock_new(struct ans_lock *);
bool		ans_lock_takes_keys(const struct ans_lock *);
/* 1 sent, 0 nothing (empty, or one out); pass wiped either way. */
int		ans_lock_submit(struct ans_lock *, char *pass, size_t passsz,
		    size_t *passlen, void (*send)(const char *, uintptr_t));
enum ans_lock_do ans_lock_verdict(struct ans_lock *, uintptr_t gen, int rc);
const char	*ans_lock_status(const struct ans_lock *, bool fail, bool lost);

/*
 * A password box (F11's off, delete and place; F9's ROM approval; F6's
 * add): a character's bytes kept, one * shown for it; Backspace takes
 * one back; Enter is DONE with one typed, EMPTY with none.  Never past
 * KEYS_SCREEN_PASS_MAX bytes; ans_pass_clear wipes it.
 */
#define ANS_PASS_ENTER	1
#define ANS_PASS_BACK	2
#define ANS_PASS_CHAR	3	/* utf8's */
struct ans_pass {
	char	pass[KEYS_SCREEN_PASS_MAX + 1];
	size_t	len, chars;
};
enum ans_pass_do { ANS_PASS_NONE, ANS_PASS_DRAW, ANS_PASS_EMPTY,
	ANS_PASS_DONE };
enum ans_pass_do ans_pass_key(struct ans_pass *, int key, const char *utf8,
		    size_t utf8_len);
/* A popup's answer as a password box's key: YES Enter, ERASE Backspace. */
int		ans_pass_answer(enum panel_answer);
/*
 * A password's buffer, len bytes at buf, pinned in memory and kept out
 * of a core dump, once, before it holds a byte: best effort, a failure
 * warned for who ("panel 6").
 */
void		ans_pin(void *buf, size_t len, const char *who);
void		ans_pass_clear(struct ans_pass *);
/* The box's line, "Password: ***_": at most ANS_PASS_STARS stars. */
#define ANS_PASS_STARS	60
#define ANS_PASS_LINE	(sizeof("Password: _") + ANS_PASS_STARS)
void		ans_pass_line(const struct ans_pass *, char *, size_t);

/*
 * F9's y (wl_panel.c): bound to its card and act -- the row's address,
 * its act, its ids -- as y was pressed on it.  Each sample numbered as
 * it is sent; y waits for one sent after it, and acts on it only while
 * the row open is still that card with that act (ans_f9_ready); Esc and
 * any open clear it (ans_f9_cancel).  Its answer labelled with the card
 * acted on, not the row open then.  A ROM's y holds the password typed
 * for it, wiped by a cancel and by a y not for the row open.
 */
struct ans_f9 {
	unsigned	sent;
	unsigned	from;
	bool		confirm;
	char		yaddr[64];	/* y's card */
	int		yact;
	uint16_t	yvendor, ydevice;
	char		pass[KEYS_SCREEN_PASS_MAX + 1];	/* y's */
	char		addr[64];	/* the card acted on */
	const char	*tag;
};
unsigned	ans_f9_sample(struct ans_f9 *);
void		ans_f9_yes(struct ans_f9 *, const char *addr, int act,
		    uint16_t vendor, uint16_t device, const char *pass);
void		ans_f9_cancel(struct ans_f9 *);
bool		ans_f9_ready(struct ans_f9 *, unsigned seq, const char *addr,
		    int act, uint16_t vendor, uint16_t device, const char *tag);

#endif /* _SWM_WL_ANSWER_H_ */
