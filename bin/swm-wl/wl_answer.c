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

#include "bin/swm-wl/wl_answer.h"

#include <sys/mman.h>

#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "lib/libcompat/strl.h"

int
ans_wifi_ask(struct ans_wifi *w, const struct bus_net_wifi_scan *now)
{
	if (w->out) {
		w->again = true;
		return (0);
	}
	w->asked = *now;
	w->out = true;
	w->again = false;
	return (1);
}

void
ans_wifi_again(struct ans_wifi *w)
{
	if (w->out)
		w->again = true;
}

enum ans_wifi_do
ans_wifi_answer(struct ans_wifi *w, bool ready, bool radio_off,
    const struct bus_net_wifi_scan *now)
{
	bool	stale;

	stale = w->again || radio_off ||
	    memcmp(&w->asked, now, sizeof(w->asked)) != 0;
	w->out = false;
	w->again = false;
	if (!ready)
		return (ANS_WIFI_DROP);
	return (stale ? ANS_WIFI_AGAIN : ANS_WIFI_SEND);
}

void
ans_for_set(struct ans_for *f, const char *session, int share,
    long long hour, const char *path, long long top)
{
	(void)strlcpy(f->session, session, sizeof(f->session));
	f->share = share;
	f->hour = hour;
	(void)strlcpy(f->path, path != NULL ? path : "", sizeof(f->path));
	f->top = top;
}

bool
ans_for_same(const struct ans_for *f, const char *session, int share,
    long long hour, const char *path, long long top)
{
	return (strcmp(f->session, session) == 0 && f->share == share &&
	    f->hour == hour && strcmp(f->path, path != NULL ? path : "") ==
	    0 && f->top == top);
}

int
ans_start_begin(struct ans_start *s)
{
	if (s->creating)
		return (0);
	s->creating = true;
	s->dropped = false;
	return (1);
}

void
ans_start_drop(struct ans_start *s)
{
	if (s->creating)
		s->dropped = true;
}

enum ans_start_do
ans_start_answer(struct ans_start *s, int rc)
{
	bool	dropped = s->dropped;

	s->creating = s->dropped = false;
	if (dropped)
		return (rc == 0 ? ANS_START_DESTROY : ANS_START_GONE);
	return (rc == 0 ? ANS_START_UP : ANS_START_FAILED);
}

bool
ans_start_room(unsigned up, unsigned creating, unsigned max)
{
	return (up + creating < max);
}

unsigned
ans_start_left(unsigned up, unsigned creating)
{
	return (up + creating);
}

int
ans_owed_hold(struct ans_owed *o, const char *cmd, int ws)
{
	if (o->n == ANS_OWED_MAX)
		return (-1);
	(void)strlcpy(o->cmd[o->n], cmd, sizeof(o->cmd[o->n]));
	o->ws[o->n++] = ws;
	return (0);
}

unsigned
ans_owed_take(struct ans_owed *o, void (*run)(void *, const char *, int),
    void *arg)
{
	struct ans_owed	copy = *o;
	unsigned	i;

	o->n = 0;	/* emptied first: a run may hold again */
	for (i = 0; i < copy.n; i++)
		run(arg, copy.cmd[i], copy.ws[i]);
	return (copy.n);
}

unsigned
ans_owed_drop(struct ans_owed *o)
{
	unsigned	n = o->n;

	o->n = 0;
	return (n);
}

enum ans_dev_do
ans_dev_answer(bool gone, int rc, bool allow_hotplug)
{
	if (gone)
		return (ANS_DEV_DROP);
	if (rc == 0)
		return (ANS_DEV_WIRE_KEPT);
	return (allow_hotplug ? ANS_DEV_WIRE : ANS_DEV_REFUSE);
}

void
ans_lock_new(struct ans_lock *l)
{
	l->gen++;
	l->verifying = false;
}

bool
ans_lock_takes_keys(const struct ans_lock *l)
{
	return (!l->verifying);
}

int
ans_lock_submit(struct ans_lock *l, char *pass, size_t passsz,
    size_t *passlen, void (*send)(const char *, uintptr_t))
{
	int	sent = 0;

	if (*passlen > 0 && !l->verifying) {
		l->verifying = true;
		send(pass, l->gen);
		sent = 1;
	}
	explicit_bzero(pass, passsz);
	*passlen = 0;
	return (sent);
}

enum ans_lock_do
ans_lock_verdict(struct ans_lock *l, uintptr_t gen, int rc)
{
	if (gen != l->gen)
		return (ANS_LOCK_STALE);
	l->verifying = false;
	return (rc == 0 ? ANS_LOCK_UNLOCK : ANS_LOCK_DENIED);
}

const char *
ans_lock_status(const struct ans_lock *l, bool fail, bool lost)
{
	if (lost)
		return ("MONITOR LOST: UNLOCK UNAVAILABLE");
	if (l->verifying)
		return ("CHECKING...");
	return (fail ? "?ACCESS DENIED" : "READY.");
}

enum ans_pass_do
ans_pass_key(struct ans_pass *p, int key, const char *utf8, size_t utf8_len)
{
	if (key == ANS_PASS_ENTER) {
		if (p->len > 0)
			return (ANS_PASS_DONE);
		ans_pass_clear(p);
		return (ANS_PASS_EMPTY);
	}
	if (key == ANS_PASS_BACK) {
		while (p->len > 0) {
			p->len--;
			if (((unsigned char)p->pass[p->len] & 0xc0) != 0x80)
				break;
		}
		explicit_bzero(p->pass + p->len, sizeof(p->pass) - p->len);
		if (p->chars > 0)
			p->chars--;
		return (ANS_PASS_DRAW);
	}
	if (utf8 != NULL && utf8_len > 0 && (unsigned char)utf8[0] >= 0x20 &&
	    utf8[0] != 0x7f && p->len + utf8_len <= KEYS_SCREEN_PASS_MAX) {
		memcpy(p->pass + p->len, utf8, utf8_len);
		p->len += utf8_len;
		p->chars++;
		return (ANS_PASS_DRAW);
	}
	return (ANS_PASS_NONE);
}

int
ans_pass_answer(enum panel_answer a)
{
	switch (a) {
	case PANEL_YES:
		return (ANS_PASS_ENTER);
	case PANEL_ERASE:
		return (ANS_PASS_BACK);
	default:
		return (ANS_PASS_CHAR);
	}
}

void
ans_pin(void *buf, size_t len, const char *who)
{
	if (mlock(buf, len) != 0)
		warn("%s: mlock the password's buffer (it may page to swap)",
		    who);
#ifdef MADV_DONTDUMP
	{
		/* madvise wants whole pages: cover the buffer's. */
		long		pg = sysconf(_SC_PAGESIZE);
		uintptr_t	a, e;

		if (pg > 0) {
			a = (uintptr_t)buf & ~((uintptr_t)pg - 1);
			e = ((uintptr_t)buf + len + (uintptr_t)pg - 1) &
			    ~((uintptr_t)pg - 1);
			if (madvise((void *)a, e - a, MADV_DONTDUMP) != 0)
				warn("%s: madvise the password's buffer",
				    who);
		}
	}
#endif
}

void
ans_pass_clear(struct ans_pass *p)
{
	explicit_bzero(p->pass, sizeof(p->pass));
	p->len = p->chars = 0;
}

void
ans_pass_line(const struct ans_pass *p, char *raw, size_t len)
{
	static const char	stars[] =
	    "************************************************************";

	_Static_assert(sizeof(stars) - 1 == ANS_PASS_STARS, "a star each");
	(void)snprintf(raw, len, "Password: %.*s_",
	    (int)(p->chars < ANS_PASS_STARS ? p->chars : ANS_PASS_STARS),
	    stars);
}

unsigned
ans_f9_sample(struct ans_f9 *f)
{
	return (++f->sent);
}

void
ans_f9_yes(struct ans_f9 *f, const char *addr, int act, uint16_t vendor,
    uint16_t device, const char *pass)
{
	f->confirm = true;
	f->from = f->sent + 1;
	(void)strlcpy(f->yaddr, addr, sizeof(f->yaddr));
	f->yact = act;
	f->yvendor = vendor;
	f->ydevice = device;
	(void)strlcpy(f->pass, pass != NULL ? pass : "", sizeof(f->pass));
}

void
ans_f9_cancel(struct ans_f9 *f)
{
	f->confirm = false;
	explicit_bzero(f->pass, sizeof(f->pass));
}

bool
ans_f9_ready(struct ans_f9 *f, unsigned seq, const char *addr, int act,
    uint16_t vendor, uint16_t device, const char *tag)
{
	if (!f->confirm || seq < f->from)
		return (false);
	f->confirm = false;
	/* Another card, or another act, open now: y was not for it. */
	if (strcmp(f->yaddr, addr) != 0 || f->yact != act ||
	    f->yvendor != vendor || f->ydevice != device) {
		explicit_bzero(f->pass, sizeof(f->pass));
		return (false);
	}
	(void)strlcpy(f->addr, addr, sizeof(f->addr));
	f->tag = tag;
	return (true);
}
