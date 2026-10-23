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
 * GPU hang blame's parser and join (mon_hang.h).  The forms are Linux
 * 7.3's i915 with kernel/patches/0007: the error state's line
 * (i915_gpu_error.c, error_msg), the guilty notice
 * (i915_gem_context_hang_notice), the full reset's line (intel_reset.c,
 * gt_notice "Resetting chip for") and the wedge's (drm_drv.c,
 * drm_dev_wedged_event), each written by dev_printk on the display GPU,
 * so its text starts "<driver> <address>: [drm] " and its dictionary
 * names the device.  The kernel escapes every byte below a space, above
 * '~', and '\' as "\xNN": no comm can end a line or start a dictionary
 * line, and no escape makes a '[' or a ']'.
 */

#include "lib/libsession/mon_hang.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* The forms' fixed words. */
#define W_N		" context reset due to GPU hang"
#define W_N0		"context reset due to GPU hang"
#define W_W		"device wedged, needs recovery"
#define W_H		"GPU HANG: ecode "
#define W_H_ANY		"GPU HANG:"
#define W_H_IN		", in "
#define W_F		": Resetting chip for "
#define W_DRM		": [drm] "
#define W_DRV		"i915"

#define LEN(s)		(sizeof(s) - 1)

/* The display GPU's address as the dictionary and the text name it. */
#define ADDR_MAX	32

/* A header field's digits: a u64's at most. */
#define NUM_DIGITS_MAX	20

int
mon_hang_kernel(const char *buf, size_t len)
{
	return (len >= 2 && buf[0] >= '0' && buf[0] <= '7' && buf[1] == ',');
}

static int
is_digit(char c)
{
	return (c >= '0' && c <= '9');
}

/* A lower-case hex digit, as "%x" prints. */
static int
is_xdigit(char c)
{
	return (is_digit(c) || (c >= 'a' && c <= 'f'));
}

/* Whether s, n bytes, starts with w, wl bytes. */
static int
starts(const char *s, size_t n, const char *w, size_t wl)
{
	return (n >= wl && memcmp(s, w, wl) == 0);
}

/* Whether s, n bytes, ends with w, wl bytes. */
static int
ends(const char *s, size_t n, const char *w, size_t wl)
{
	return (n >= wl && memcmp(s + n - wl, w, wl) == 0);
}

/*
 * A pid, s to s + n: decimal, 1 to MON_HANG_PID_MAX, no sign, no leading
 * 0.  The pid, or 0.
 */
static uint32_t
pid_of(const char *s, size_t n)
{
	uint32_t	v = 0;
	size_t		i;

	if (n == 0 || n > 7 || s[0] == '0')
		return (0);
	for (i = 0; i < n; i++) {
		if (!is_digit(s[i]))
			return (0);
		v = v * 10 + (uint32_t)(s[i] - '0');
	}
	return (v <= MON_HANG_PID_MAX ? v : 0);
}

/* The last '[' in s to s + n, or NULL. */
static const char *
last_bracket(const char *s, size_t n)
{
	while (n > 0)
		if (s[--n] == '[')
			return (s + n);
	return (NULL);
}

/*
 * A run of at least one digit (or lower-case hex digit with hex) at *p,
 * at most max; *p moved past it.  0, or -1.
 */
static int
run(const char **p, const char *end, int hex, size_t min, size_t max)
{
	size_t	n = 0;

	while (*p + n < end && n <= max &&
	    (hex ? is_xdigit((*p)[n]) : is_digit((*p)[n])))
		n++;
	if (n < min || n > max)
		return (-1);
	*p += n;
	return (0);
}

/*
 * The H's tail after "GPU HANG: ecode ": "<d>:<x>:<x8>", then nothing or
 * ", in <comm> [<pid>]", the pid in the last '[' and the ']' the text's
 * last byte.  The kind, H or BAD.
 */
static enum mon_hang_kind
form_h(const char *s, const char *end, struct mon_hang_rec *r)
{
	const char	*lb;
	size_t		 n;

	if (run(&s, end, 0, 1, 10) != 0 || s == end || *s++ != ':' ||
	    run(&s, end, 1, 1, 8) != 0 || s == end || *s++ != ':' ||
	    run(&s, end, 1, 8, 8) != 0)
		return (MON_HANG_BAD);
	if (s == end)
		return (MON_HANG_H);		/* no pid */
	n = (size_t)(end - s);
	if (!starts(s, n, W_H_IN, LEN(W_H_IN)) || end[-1] != ']' ||
	    (lb = last_bracket(s, n)) == NULL ||
	    lb < s + LEN(W_H_IN) + 1 || lb[-1] != ' ' ||
	    (r->pid = pid_of(lb + 1, (size_t)(end - 1 - (lb + 1)))) == 0)
		return (MON_HANG_BAD);
	return (MON_HANG_H);
}

/*
 * The N's head before " context reset due to GPU hang":
 * "<comm>[<pid>]", the pid in the last '['.  The kind, N or BAD.
 */
static enum mon_hang_kind
form_n(const char *s, size_t n, struct mon_hang_rec *r)
{
	const char	*lb;

	if (n == 0 || s[n - 1] != ']' ||
	    (lb = last_bracket(s, n)) == NULL ||
	    (r->pid = pid_of(lb + 1, (size_t)(s + n - 1 - (lb + 1)))) == 0)
		return (MON_HANG_BAD);
	return (MON_HANG_N);
}

/*
 * The text after "<drv> <addr>: [drm] ", s to s + n, by its form: N and
 * N0 on its end first, so a comm cannot make an N read as another form;
 * then W; then H and F on its start.
 */
static enum mon_hang_kind
form(const char *s, size_t n, struct mon_hang_rec *r)
{
	const char	*p = s, *end = s + n;

	if (n == LEN(W_N0) && memcmp(s, W_N0, n) == 0)
		return (MON_HANG_N0);
	if (ends(s, n, W_N, LEN(W_N)))
		return (form_n(s, n - LEN(W_N), r));
	if (n == LEN(W_W) && memcmp(s, W_W, n) == 0)
		return (MON_HANG_W);
	if (starts(s, n, W_H, LEN(W_H)))
		return (form_h(s + LEN(W_H), end, r));
	if (starts(s, n, W_H_ANY, LEN(W_H_ANY)))
		return (MON_HANG_BAD);
	if (n >= 2 && s[0] == 'G' && s[1] == 'T') {
		p += 2;
		if (run(&p, end, 0, 1, 10) == 0 &&
		    starts(p, (size_t)(end - p), W_F, LEN(W_F)))
			return (MON_HANG_F);
	}
	return (MON_HANG_NONE);
}

/*
 * The header, "<pri>,<seq>,<usec>,<flags>;", at buf: the usec into *usec
 * and the text's start returned, or NULL.  pri is one digit 0 to 7
 * (mon_hang_kernel).
 */
static const char *
header(const char *buf, const char *end, uint64_t *usec)
{
	const char	*p = buf + 2, *q;
	uint64_t	 v = 0;

	if (run(&p, end, 0, 1, NUM_DIGITS_MAX) != 0 || p == end ||
	    *p++ != ',')
		return (NULL);
	q = p;
	if (run(&p, end, 0, 1, NUM_DIGITS_MAX) != 0 || p == end ||
	    *p++ != ',')
		return (NULL);
	for (; q < p - 1; q++) {
		if (v > (UINT64_MAX - 9) / 10)
			return (NULL);
		v = v * 10 + (uint64_t)(*q - '0');
	}
	/* The flags: what the kernel puts there, '-' or 'c', and no more. */
	while (p < end && *p != ';' && *p != '\n' && p - buf < 64)
		p++;
	if (p == end || *p != ';')
		return (NULL);
	*usec = v;
	return (p + 1);
}

enum mon_hang_kind
mon_hang_parse(const char *buf, size_t len, const char *addr,
    const char *drv, struct mon_hang_rec *r)
{
	char		 dict[2 * ADDR_MAX + 64];
	const char	*end = buf + len, *text, *nl, *body;
	size_t		 al, dl, tl;
	int		 k;

	memset(r, 0, sizeof(*r));
	r->kind = MON_HANG_NONE;
	al = strlen(addr);
	if (!mon_hang_kernel(buf, len) || al == 0 || al > ADDR_MAX ||
	    strcmp(drv, W_DRV) != 0 ||
	    (text = header(buf, end, &r->usec)) == NULL ||
	    (nl = memchr(text, '\n', (size_t)(end - text))) == NULL)
		goto none;

	/* The dictionary, whole: the device's two lines and nothing else. */
	k = snprintf(dict, sizeof(dict), " SUBSYSTEM=pci\n DEVICE=+pci:%s\n",
	    addr);
	if (k < 0 || (size_t)k >= sizeof(dict))
		goto none;
	dl = (size_t)k;
	if ((size_t)(end - (nl + 1)) != dl && (size_t)(end - (nl + 1)) !=
	    dl - 1)
		goto none;
	if (memcmp(nl + 1, dict, (size_t)(end - (nl + 1))) != 0)
		goto none;

	/* "<drv> <addr>: [drm] " */
	tl = (size_t)(nl - text);
	if (!starts(text, tl, W_DRV, LEN(W_DRV)) || tl < LEN(W_DRV) + 1 ||
	    text[LEN(W_DRV)] != ' ' ||
	    !starts(text + LEN(W_DRV) + 1, tl - LEN(W_DRV) - 1, addr, al) ||
	    !starts(text + LEN(W_DRV) + 1 + al, tl - LEN(W_DRV) - 1 - al,
	    W_DRM, LEN(W_DRM)))
		goto none;
	body = text + LEN(W_DRV) + 1 + al + LEN(W_DRM);

	r->kind = form(body, (size_t)(nl - body), r);
	if (r->kind != MON_HANG_H && r->kind != MON_HANG_N)
		r->pid = 0;
	if (r->kind != MON_HANG_NONE)
		return (r->kind);
none:
	memset(r, 0, sizeof(*r));
	r->kind = MON_HANG_NONE;
	return (MON_HANG_NONE);
}

/* Waiting record i out of the join. */
static void
drop(struct mon_hang_join *j, size_t i)
{
	memmove(&j->w[i], &j->w[i + 1], (j->n - i - 1) * sizeof(j->w[0]));
	j->n--;
}

/* A hang into ev[*n]. */
static void
hang(struct mon_hang_ev *ev, size_t *n, enum mon_hang_what what,
    enum mon_hang_kind kind, uint32_t pid, uint64_t usec)
{
	ev[*n].what = what;
	ev[*n].kind = kind;
	ev[*n].pid = pid;
	ev[*n].usec = usec;
	(*n)++;
}

/* Whether a, then b, are within the window: b no more than it after a. */
static int
within(uint64_t a, uint64_t b)
{
	return (b < a || b - a <= MON_HANG_JOIN_US);
}

size_t
mon_hang_expire(struct mon_hang_join *j, uint64_t now,
    struct mon_hang_ev ev[MON_HANG_WAIT_MAX])
{
	size_t	i = 0, n = 0;

	while (i < j->n) {
		if (within(j->w[i].usec, now)) {
			i++;
			continue;
		}
		if (j->w[i].pid == 0)
			hang(ev, &n, MON_HANG_HANG, j->w[i].kind, 0,
			    j->w[i].usec);
		drop(j, i);
	}
	return (n);
}

/* The oldest waiting record of the other kind, of pid (any: pid 0). */
static size_t
oldest(const struct mon_hang_join *j, uint8_t notice, int any, uint32_t pid)
{
	size_t	i;

	for (i = 0; i < j->n; i++)
		if (j->w[i].notice != notice && (any || j->w[i].pid == pid))
			return (i);
	return (j->n);
}

/* r into the join's waiting records; the oldest out when they are full. */
static void
wait_on(struct mon_hang_join *j, const struct mon_hang_rec *r,
    uint8_t notice, struct mon_hang_ev *ev, size_t *n)
{
	if (j->n == MON_HANG_WAIT_MAX) {
		if (j->w[0].pid == 0)
			hang(ev, n, MON_HANG_HANG, j->w[0].kind, 0,
			    j->w[0].usec);
		drop(j, 0);
	}
	j->w[j->n].usec = r->usec;
	j->w[j->n].pid = r->pid;
	j->w[j->n].notice = notice;
	j->w[j->n].kind = (uint8_t)r->kind;
	j->n++;
}

size_t
mon_hang_join(struct mon_hang_join *j, const struct mon_hang_rec *r,
    struct mon_hang_ev ev[MON_HANG_EV_MAX])
{
	struct mon_hang_wait	w;
	size_t			n, i;
	uint8_t			notice;

	if (r->kind == MON_HANG_NONE)
		return (0);
	n = mon_hang_expire(j, r->usec, ev);
	switch (r->kind) {
	case MON_HANG_W:
		hang(ev, &n, MON_HANG_WEDGE, r->kind, 0, r->usec);
		return (n);
	case MON_HANG_F:
	case MON_HANG_BAD:
		hang(ev, &n, MON_HANG_HANG, r->kind, 0, r->usec);
		return (n);
	default:
		break;
	}
	notice = r->kind == MON_HANG_N || r->kind == MON_HANG_N0;
	if (r->pid != 0) {
		/* Its own other record first, then one of no one. */
		if ((i = oldest(j, notice, 0, r->pid)) < j->n) {
			drop(j, i);
			return (n);
		}
		if ((i = oldest(j, notice, 0, 0)) < j->n) {
			w = j->w[i];
			drop(j, i);
			hang(ev, &n, MON_HANG_HANG, (enum mon_hang_kind)w.kind,
			    r->pid, w.usec);
			return (n);
		}
		hang(ev, &n, MON_HANG_HANG, r->kind, r->pid, r->usec);
		wait_on(j, r, notice, ev, &n);
		return (n);
	}
	/* No pid: the oldest of the other kind, any pid's. */
	if ((i = oldest(j, notice, 1, 0)) < j->n) {
		w = j->w[i];
		drop(j, i);
		if (w.pid == 0)
			hang(ev, &n, MON_HANG_HANG, (enum mon_hang_kind)w.kind,
			    0, w.usec);
		return (n);
	}
	wait_on(j, r, notice, ev, &n);
	return (n);
}

void
mon_hang_grace_add(struct mon_hang_grace *g, uint32_t pid, const char *name,
    uint64_t ms)
{
	struct mon_hang_reaped	*r = &g->r[g->next];

	if (pid == 0 || name == NULL)
		return;
	r->pid = pid;
	r->ms = ms;
	(void)snprintf(r->name, sizeof(r->name), "%s", name);
	g->next = (g->next + 1) % MON_HANG_GRACE_MAX;
}

/*
 * <proc>/<pid>/<what> into buf, NUL-terminated: 0; -1 when it does not
 * open or read, or fills buf (a file larger than any the map reads).
 */
static int
proc_read(const char *proc, uint32_t pid, const char *what, char *buf,
    size_t cap)
{
	char	path[PATH_MAX];
	ssize_t	r;
	size_t	n = 0;
	int	fd, k;

	k = snprintf(path, sizeof(path), "%s/%u/%s", proc, pid, what);
	if (k < 0 || (size_t)k >= sizeof(path) ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return (-1);
	while (n < cap - 1 && (r = read(fd, buf + n, cap - 1 - n)) > 0)
		n += (size_t)r;
	(void)close(fd);
	if (n == 0 || n >= cap - 1)
		return (-1);
	buf[n] = '\0';
	return (0);
}

/* Whether <proc>/<pid> exists: the kernel has a task of that number. */
static int
proc_has(const char *proc, uint32_t pid)
{
	char		path[PATH_MAX];
	struct stat	sb;
	int		k;

	k = snprintf(path, sizeof(path), "%s/%u", proc, pid);
	return (k >= 0 && (size_t)k < sizeof(path) && lstat(path, &sb) == 0);
}

/* <proc>/<pid>/status's Tgid:, or 0. */
static uint32_t
proc_tgid(const char *proc, uint32_t pid)
{
	char		 buf[4096];
	const char	*t, *e;

	if (proc_read(proc, pid, "status", buf, sizeof(buf)) != 0 ||
	    (t = strstr(buf, "\nTgid:\t")) == NULL)
		return (0);
	t += LEN("\nTgid:\t");
	if ((e = strchr(t, '\n')) == NULL)
		return (0);
	return (pid_of(t, (size_t)(e - t)));
}

/* The slot of the session name, a VM (vm 1) or a container, or -1. */
static int
sess_of(const struct mon_hang_sess *s, size_t ns, const char *name,
    size_t nl, int vm)
{
	size_t	i;

	for (i = 0; i < ns; i++)
		if (s[i].name != NULL && s[i].live && s[i].vm == vm &&
		    strlen(s[i].name) == nl && memcmp(s[i].name, name, nl) == 0)
			return ((int)i);
	return (-1);
}

/* o names slot i of s, who. */
static void
owner_is(struct mon_hang_owner *o, enum mon_hang_who who,
    const struct mon_hang_sess *s, int i)
{
	o->who = who;
	o->slot = i;
	(void)snprintf(o->name, sizeof(o->name), "%s", s[i].name);
}

#define CG_GFX		"/scrotwm-gfx/"
#define CG_SESS		"/scrotwm/"
#define CG_GFXVM	"/scrotwm-gfxvm/" GFXVM_SLOT_NAME

/* o names the screen VM. */
static void
owner_screen(struct mon_hang_owner *o)
{
	o->who = MON_HANG_SCREEN;
	(void)snprintf(o->name, sizeof(o->name), "%s", SCREEN_NAME);
}

/* The one cgroup line's path, p to its end, into o. */
static void
owner_cgroup(const char *proc, uint32_t pid, const char *p, size_t n,
    const struct mon_hang_sess *s, size_t ns, uint32_t screen,
    struct mon_hang_owner *o)
{
	const char	*name;
	size_t		 nl;
	int		 i;

	if (n == 1 && p[0] == '/') {
		o->who = MON_HANG_DOM0;
		return;
	}
	if (starts(p, n, CG_GFX, LEN(CG_GFX))) {
		name = p + LEN(CG_GFX);
		nl = n - LEN(CG_GFX);
		/* The screen's vmm-gfx, its own cgroup, no deeper. */
		if (nl == LEN(SCREEN_GFX_NAME) &&
		    memcmp(name, SCREEN_GFX_NAME, nl) == 0) {
			if (screen != 0 && proc_tgid(proc, pid) == screen)
				owner_screen(o);
			return;
		}
		/* The VM's vmm-gfx itself: its own cgroup, no deeper. */
		if (memchr(name, '/', nl) != NULL ||
		    (i = sess_of(s, ns, name, nl, 1)) < 0 || s[i].gfx == 0 ||
		    proc_tgid(proc, pid) != s[i].gfx)
			return;
		owner_is(o, MON_HANG_VM, s, i);
		return;
	}
	/*
	 * A gfx VM slot's vmm-gfx, its own cgroup, no deeper: the hang is the
	 * client's in that slot, by the monitor's own ADD (decision 9).
	 */
	if (starts(p, n, CG_GFXVM, LEN(CG_GFXVM))) {
		if (n != LEN(CG_GFXVM) + 1 || p[n - 1] < '1' ||
		    p[n - 1] > '0' + (int)GFXVM_GFX_UIDS)
			return;
		for (i = 0; i < (int)ns; i++)
			if (s[i].name != NULL && s[i].vm &&
			    s[i].gfxvm == p[n - 1] - '0')
				break;
		if (i == (int)ns || s[i].gfx == 0 ||
		    proc_tgid(proc, pid) != s[i].gfx)
			return;
		owner_is(o, MON_HANG_VM, s, i);
		return;
	}
	if (starts(p, n, CG_SESS, LEN(CG_SESS))) {
		name = p + LEN(CG_SESS);
		nl = n - LEN(CG_SESS);
		if (memchr(name, '/', nl) != NULL)
			nl = (size_t)((const char *)memchr(name, '/', nl) -
			    name);
		/* A VM's VMM has no render node: a VM's path is no one's. */
		if ((i = sess_of(s, ns, name, nl, 0)) >= 0)
			owner_is(o, MON_HANG_CONTAINER, s, i);
	}
}

void
mon_hang_owner(const char *proc, uint32_t pid, const struct mon_hang_sess *s,
    size_t ns, uint32_t screen, const struct mon_hang_grace *g,
    uint64_t now_ms, struct mon_hang_owner *o)
{
	char	buf[4096];
	size_t	i, n;

	memset(o, 0, sizeof(*o));
	o->who = MON_HANG_NOONE;
	o->slot = -1;
	if (pid == 0)
		return;
	/* 1. A vmm-gfx the monitor holds: its pid is no other process's. */
	if (screen != 0 && pid == screen) {
		owner_screen(o);
		return;
	}
	for (i = 0; i < ns; i++)
		if (s[i].name != NULL && s[i].vm && s[i].gfx == pid) {
			owner_is(o, MON_HANG_VM, s, (int)i);
			return;
		}
	/*
	 * 2. Its cgroup, while the kernel has the number.  A task that ends
	 * between the look and the read is gone: the grace table's.
	 */
	if (proc_has(proc, pid)) {
		if (proc_read(proc, pid, "cgroup", buf, sizeof(buf)) != 0) {
			if (!proc_has(proc, pid))
				goto grace;
			return;
		}
		if (!starts(buf, strlen(buf), "0::", 3))
			return;
		n = strlen(buf);
		if (n < 5 || buf[n - 1] != '\n' ||
		    memchr(buf, '\n', n - 1) != NULL)
			return;
		owner_cgroup(proc, pid, buf + 3, n - 4, s, ns, screen, o);
		return;
	}
grace:
	/* 3. A vmm-gfx reaped within the grace, its number not taken. */
	for (i = 0; g != NULL && i < MON_HANG_GRACE_MAX; i++)
		if (g->r[i].pid == pid && now_ms >= g->r[i].ms &&
		    now_ms - g->r[i].ms <= MON_HANG_GRACE_MS) {
			o->who = strcmp(g->r[i].name, SCREEN_NAME) == 0 ?
			    MON_HANG_SCREEN : MON_HANG_VM;
			o->grace = 1;
			(void)snprintf(o->name, sizeof(o->name), "%s",
			    g->r[i].name);
			return;
		}
}

/* usec into a tally of keep times, the oldest out when it is full. */
static void
keep(uint64_t *t, size_t *n, size_t cap, uint64_t usec)
{
	if (*n == cap) {
		memmove(t, t + 1, (cap - 1) * sizeof(*t));
		(*n)--;
	}
	t[(*n)++] = usec;
}

/* How many of the n kept times are within span before usec, inclusive. */
static unsigned
within_span(const uint64_t *t, size_t n, uint64_t usec, uint64_t span)
{
	unsigned	k = 0;
	size_t		i;

	for (i = 0; i < n; i++)
		if (t[i] > usec || usec - t[i] <= span)
			k++;
	return (k);
}

int
mon_hang_count_vm(struct mon_hang_tally *t, uint64_t usec, unsigned *minute)
{
	int	act = 0;

	if (t->taken) {
		*minute = within_span(t->t, t->n, usec, MON_HANG_MINUTE_US);
		return (0);
	}
	keep(t->t, &t->n, MON_HANG_VM_KEEP, usec);
	*minute = within_span(t->t, t->n, usec, MON_HANG_MINUTE_US);
	if (!t->banded) {
		t->banded = 1;
		act |= MON_HANG_DO_BAND;
	}
	if (*minute >= 3 || within_span(t->t, t->n, usec, MON_HANG_TEN_US) >=
	    MON_HANG_VM_KEEP) {
		t->taken = 1;
		act |= MON_HANG_DO_TAKE;
	}
	return (act);
}

int
mon_hang_count_container(struct mon_hang_tally *t, uint64_t usec,
    unsigned *minute)
{
	keep(t->t, &t->n, MON_HANG_VM_KEEP, usec);
	*minute = within_span(t->t, t->n, usec, MON_HANG_MINUTE_US);
	if (t->banded)
		return (0);
	t->banded = 1;
	return (MON_HANG_DO_BAND);
}

int
mon_hang_count_noone(struct mon_hang_trip *tr, uint64_t usec,
    unsigned *minute)
{
	keep(tr->t, &tr->n, MON_HANG_NOONE_KEEP, usec);
	*minute = within_span(tr->t, tr->n, usec, MON_HANG_MINUTE_US);
	if (tr->tripped || *minute < MON_HANG_NOONE_KEEP)
		return (0);
	tr->tripped = 1;
	return (MON_HANG_DO_TRIP);
}

int
mon_hang_count_wedge(struct mon_hang_trip *tr)
{
	if (tr->tripped)
		return (0);
	tr->tripped = 1;
	return (MON_HANG_DO_TRIP);
}

void
mon_hang_end_add(struct mon_hang_ends *e, uint64_t ms)
{
	e->ms[e->next] = ms;
	e->live[e->next] = 1;
	e->next = (e->next + 1) % MON_HANG_GRACE_MAX;
}

int
mon_hang_end_take(struct mon_hang_ends *e, uint64_t now_ms)
{
	size_t	i;

	for (i = 0; i < MON_HANG_GRACE_MAX; i++)
		if (e->live[i] && now_ms >= e->ms[i] &&
		    now_ms - e->ms[i] <= MON_HANG_END_MS) {
			e->live[i] = 0;
			return (1);
		}
	return (0);
}

ssize_t
mon_hang_drain(int fd, mon_hang_read_fn rd,
    void (*fn)(const char *, size_t, void *), void *arg, unsigned *lost)
{
	char	buf[MON_HANG_REC_MAX];
	ssize_t	r, n = 0;
	int	tries;

	/* Each read a record or an error; at most a pass's of either. */
	for (tries = 0; tries < 2 * MON_HANG_PASS && n < MON_HANG_PASS;
	    tries++) {
		if ((r = rd(fd, buf, sizeof(buf))) > 0) {
			fn(buf, (size_t)r, arg);
			n++;
			continue;
		}
		if (r == 0)
			return (-1);
		switch (errno) {
		case EAGAIN:
			return (n);
		case EPIPE:
			(*lost)++;
			continue;
		case EINVAL:
		case EINTR:
			continue;
		default:
			return (-1);
		}
	}
	return (n);
}
