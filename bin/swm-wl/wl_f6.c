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
 * wl_f6.c -- F6 disks (wl_panel.c): what is read from a block device's stat,
 * and the words of F6's rows and keys.
 */

#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_f11.h"		/* panel_gib, panel_rate */
#include "lib/libcompat/strl.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

/*
 * A block device's stat at path (fields 3 and 7, 512-byte sectors): its
 * reads and writes since *rd and *wr, dt ms ago, in KiB a second into
 * kib (F2_NONE when not known), and *rd and *wr the counts now.
 */
void
f6_io(const char *path, long long *rd, long long *wr, uint64_t dt,
    int kib[2])
{
	FILE		*f;
	long long	 now[2] = { F2_NONE, F2_NONE }, was[2], v;
	int		 j;

	if ((f = fopen(path, "re")) != NULL) {
		if (fscanf(f, "%*s %*s %lld %*s %*s %*s %lld", &now[0],
		    &now[1]) != 2)
			now[0] = now[1] = F2_NONE;
		(void)fclose(f);
	}
	was[0] = *rd;
	was[1] = *wr;
	for (j = 0; j < 2; j++) {
		kib[j] = F2_NONE;
		if (now[j] == F2_NONE || was[j] == F2_NONE ||
		    now[j] < was[j] || dt == 0)
			continue;
		v = (now[j] - was[j]) * 1000 / 2 / (long long)dt;
		kib[j] = v > INT_MAX ? INT_MAX : (int)v;
	}
	*rd = now[0];
	*wr = now[1];
}

/* 512-byte sectors as KiB, MiB, GiB or TiB, or "-". */
const char *
f6_bytes(char *buf, size_t len, long long sectors)
{
	static const char *const	 unit[] = { "KiB", "MiB", "GiB",
					    "TiB" };
	long long			 kib, d = 1;
	int				 u = 0;

	if (sectors < 0)
		return ("-");
	kib = sectors / 2;
	while (u < 3 && kib >= d * 1024) {
		d *= 1024;
		u++;
	}
	if (u == 0)
		(void)snprintf(buf, len, "%lld KiB", kib);
	else
		(void)snprintf(buf, len, "%lld.%lld %s", kib / d,
		    kib % d * 10 / d, unit[u]);
	return (buf);
}

/*
 * s into buf as a column w wide: cut with PANEL_CUT when longer
 * (panel_cut), padded with spaces to w columns, the mark one column.
 */
static const char *
f6_field(char *buf, size_t len, const char *s, int w)
{
	size_t	n, mark = sizeof(PANEL_CUT) - 1;
	int	cols;

	(void)strlcpy(buf, s, len);
	panel_cut(buf, len, w);
	n = strlen(buf);
	cols = (int)n;
	if (n >= mark && strcmp(buf + n - mark, PANEL_CUT) == 0)
		cols -= (int)mark - 1;
	for (; cols < w && n + 1 < len; cols++)
		buf[n++] = ' ';
	buf[n] = '\0';
	return (buf);
}

/* The images' columns; the backup's last, only while F6 shows it. */
#define F6_IMG_ROW	"  %s %-9s %-5s %10s %11s %11s %10s %10s%s%s"

void
f6_img_head(char *raw, size_t len, bool backup)
{
	(void)snprintf(raw, len, F6_IMG_ROW, "session     ", "kind", "image",
	    "used", "read/s", "write/s", "read", "written", backup ? "  " : "",
	    backup ? "backup" : "");
}

void
f6_img_line(char *raw, size_t len, const struct f6_img *im, time_t now,
    bool backup)
{
	char	a[32], b[32], c[32], d[32], e[32], f[32];
	char	s[SESSION_NAME_MAX + 8];

	(void)snprintf(raw, len, F6_IMG_ROW,
	    f6_field(s, sizeof(s), im->session, 12),
	    im->kind == HELPER_DISK_VM ? "vm" :
	    im->kind == HELPER_DISK_CONTAINER ? "container" : "daemon",
	    im->which == F6_IMG_HOME ? "home" : "root",
	    panel_gib(a, sizeof(a), im->mib),
	    panel_rate(b, sizeof(b), im->kib[0]),
	    panel_rate(c, sizeof(c), im->kib[1]),
	    f6_bytes(d, sizeof(d), im->rd),
	    f6_bytes(e, sizeof(e), im->wr), backup ? "  " : "",
	    backup ? panel_copied(f, sizeof(f), im->last, im->placed, now) :
	    "");
}

/* The list's disk columns, the graph past them (wl_panel.c, F6_GRAPH_COL). */
#define F6_DISK_ROW	"%c %s %10s %11s %11s  %-9s  %-14.14s"

void
f6_disk_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, F6_DISK_ROW "  last minute", ' ',
	    "disk      ", "size", "read/s", "write/s", "removable", "use");
}

void
f6_disk_line(char *raw, size_t len, const char *name, long long mib, int rd,
    int wr, bool removable, const char *use)
{
	char	a[32], b[32], c[32], n[NAME_MAX + 8];

	(void)snprintf(raw, len, F6_DISK_ROW, PANEL_DRILL,
	    f6_field(n, sizeof(n), name, 10), panel_gib(a, sizeof(a), mib),
	    panel_rate(b, sizeof(b), rd), panel_rate(c, sizeof(c), wr),
	    removable ? "yes" : "", use);
}

void
f6_add_open(struct f6_add *a)
{
	memset(a, 0, sizeof(*a));
	a->old = true;
}

/*
 * DISK_STATUS's add: a running one is shown, and its end after it; an
 * end while old is from before, and an add asked not yet answered keeps
 * its own line.
 */
void
f6_add_status(struct f6_add *a, const struct helper_disk_add_state *st)
{
	if (st->state == HELPER_ADD_RUNNING) {
		a->old = false;
		a->said[0] = '\0';	/* a new add says itself */
	}
	if (!a->old)
		a->st = *st;
}

/* An add asked: running until its answer; the monitor's end is old. */
void
f6_add_sent(struct f6_add *a, const char *name, uint32_t kind)
{
	memset(&a->st, 0, sizeof(a->st));
	a->st.state = HELPER_ADD_RUNNING;
	a->st.kind = kind;
	(void)strlcpy(a->st.name, name, sizeof(a->st.name));
	a->said[0] = '\0';
	a->old = true;
}

/*
 * Its answer: started, DISK_STATUS's from now; refused, why, unless F6
 * was opened again meanwhile and shows no add asked.
 */
void
f6_add_answer(struct f6_add *a, int rc, const char *err)
{
	if (rc == 0) {
		a->old = false;
		return;
	}
	if (a->st.state != HELPER_ADD_RUNNING)
		return;
	a->st.state = HELPER_ADD_REFUSED;
	(void)strlcpy(a->st.why, err != NULL ? err : "", sizeof(a->st.why));
}

void
f6_said(struct f6_add *a, const char *words)
{
	(void)strlcpy(a->said, words, sizeof(a->said));
}

bool
f6_add_shown(const struct f6_add *a)
{
	return (a->st.state != HELPER_ADD_NONE || a->said[0] != '\0');
}

void
f6_add_line(char *raw, size_t len, const struct f6_add *a)
{
	char		 words[HELPER_DEV_NAME + HELPER_ADD_WHY + 48], g[32];
	const char	*n = a->st.name;
	bool		 hot = a->st.kind == HELPER_ADD_HOT;

	words[0] = '\0';
	if (a->said[0] != '\0')
		(void)strlcpy(words, a->said, sizeof(words));
	else if (a->st.state == HELPER_ADD_RUNNING)
		(void)snprintf(words, sizeof(words), "%s %s...",
		    hot ? "Preparing" : "Adding", n);
	else if (a->st.state == HELPER_ADD_DONE && hot)
		(void)snprintf(words, sizeof(words), "%s is ready to plug in "
		    "and out.", n);
	/* Its space not come: the monitor's words say when. */
	else if (a->st.state == HELPER_ADD_DONE && a->st.why[0] != '\0')
		(void)snprintf(words, sizeof(words), "%s added; %s.", n,
		    a->st.why);
	else if (a->st.state == HELPER_ADD_DONE)
		(void)snprintf(words, sizeof(words), "%s added: this machine "
		    "has %s more.", n, panel_gib(g, sizeof(g),
		    (long long)(a->st.sectors / 2048)));
	else if (a->st.state == HELPER_ADD_REFUSED)
		(void)snprintf(words, sizeof(words), "%s not %s%s%s.", n,
		    hot ? "prepared" : "added", a->st.why[0] != '\0' ? ": " :
		    "", a->st.why);
	(void)panel_status(raw, len, words, NULL);
}

const struct helper_disk_dev *
f6_dev_of(const struct helper_disk_status *ds, const char *name)
{
	uint32_t	i;

	for (i = 0; i < ds->ndevs && i < HELPER_DEVS; i++)
		if (strcmp(ds->devs[i].name, name) == 0)
			return (&ds->devs[i]);
	return (NULL);
}

const char *
f6_use(const struct helper_disk_dev *d, const struct f6_add *a,
    const char *name)
{
	if (a->st.state == HELPER_ADD_RUNNING && strcmp(a->st.name, name) == 0)
		return (a->st.kind == HELPER_ADD_HOT ? "preparing" : "adding");
	if (d == NULL)
		return ("");
	switch (d->hot) {
	case HELPER_HOT_GIVEN:
		return (d->who);
	case HELPER_HOT_SAFE:
		return ("safe to remove");
	case HELPER_HOT_YOURS:
		return ("yours");
	case HELPER_HOT_BACKUPS:
		return ("backups");
	default:
		break;
	}
	switch (d->use) {
	case HELPER_DEV_SYSTEM:
		return ("system");
	case HELPER_DEV_NEW:
		return ("new");
	case HELPER_DEV_NOT:
		/* Not for more space, but to plug in and out: new. */
		return (d->hot == HELPER_HOT_OTHER ? "new" : "no");
	default:
		return ("");
	}
}

void
f6_not(struct f6_ask *q, const char *name, const char *why)
{
	f6_ask_end(q);
	q->ask = F6_ASK_NOT;
	(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
	    "%s cannot be added.", name);
	/* The monitor's words, a sentence of their own. */
	(void)snprintf(q->pop[F6_POP_BODY], sizeof(q->pop[F6_POP_BODY]),
	    "%c%s.", toupper((unsigned char)why[0]), why[0] != '\0' ? why + 1 :
	    "");
}

/* q asks as ask of disk name, of size mib and model, diskseq seq. */
static void
f6_ask_as(struct f6_ask *q, int ask, const char *name, uint64_t seq,
    long long mib, const char *model)
{
	f6_ask_end(q);
	q->ask = ask;
	(void)strlcpy(q->disk, name, sizeof(q->disk));
	(void)strlcpy(q->model, model, sizeof(q->model));
	q->seq = seq;
	q->mib = mib;
}

void
f6_ask_add(struct f6_ask *q, const struct helper_disk_dev *d,
    const struct f6_add *a, const char *name, long long mib,
    const char *model, bool removable)
{
	char	w[HELPER_DEV_NAME + 32];
	bool	space, hot;

	space = d != NULL && d->use == HELPER_DEV_NEW;
	hot = d != NULL && d->hot == HELPER_HOT_OTHER;
	if (a->st.state == HELPER_ADD_RUNNING) {
		(void)snprintf(w, sizeof(w), "wait until %s is %s",
		    a->st.name, a->st.kind == HELPER_ADD_HOT ? "prepared" :
		    "added");
		f6_not(q, name, w);
	} else if (d != NULL && d->use == HELPER_DEV_SYSTEM)
		f6_not(q, name, "it is already part of this machine");
	else if (space || hot) {
		f6_ask_as(q, space && hot ? F6_ASK_HOW : space ? F6_ASK_ADD :
		    F6_ASK_HOT, name, d->seq, mib, model);
		q->removable = removable;
	} else if (d != NULL && d->hot == HELPER_HOT_YOURS)
		f6_not(q, name, "it is ready to plug in and out already");
	else if (d != NULL && d->use == HELPER_DEV_NOT && d->why[0] != '\0')
		f6_not(q, name, d->why);
	else
		f6_not(q, name, "its use is not known yet");
}

void
f6_ask_give(struct f6_ask *q, const struct helper_disk_dev *d,
    const struct helper_disk_status *ds, const char *name)
{
	const struct helper_disk_session	*s;
	uint32_t				 i;
	int					 k = 0;

	if (d == NULL || (d->hot != HELPER_HOT_OTHER &&
	    d->hot != HELPER_HOT_YOURS && d->hot != HELPER_HOT_SAFE)) {
		f6_not(q, name, d != NULL && d->hot == HELPER_HOT_GIVEN ?
		    "a session has it: eject it first" :
		    "it cannot be plugged in and out");
		(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
		    "%s cannot be given.", name);
		return;
	}
	f6_ask_as(q, F6_ASK_GIVE, name, d->seq, 0, "");
	/* The VMs to pick, then the containers that cannot have it. */
	for (i = 0; i < ds->n && i < HELPER_DISK_SESSIONS &&
	    k < F6_GIVE_MAX; i++) {
		s = &ds->s[i];
		if (s->stopped || s->kind != HELPER_DISK_VM)
			continue;
		(void)strlcpy(q->who[k], s->name, sizeof(q->who[k]));
		(void)snprintf(q->pop[F6_POP_LIST + k],
		    sizeof(q->pop[F6_POP_LIST + k]), "%d %-12s VM", k + 1,
		    s->name);
		k++;
	}
	q->nwho = k;
	for (i = 0; i < ds->n && i < HELPER_DISK_SESSIONS &&
	    k < F6_GIVE_MAX; i++) {
		s = &ds->s[i];
		if (s->stopped || s->kind != HELPER_DISK_CONTAINER)
			continue;
		(void)snprintf(q->pop[F6_POP_LIST + k],
		    sizeof(q->pop[F6_POP_LIST + k]), "  %-12s container: "
		    "not possible", s->name);
		k++;
	}
	if (q->nwho == 0) {
		f6_not(q, name, "no VM session runs to take it");
		(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
		    "%s cannot be given.", name);
		return;
	}
	for (; k < F6_GIVE_MAX; k++)
		q->pop[F6_POP_LIST + k][0] = '\0';
}

void
f6_ask_end(struct f6_ask *q)
{
	q->ask = 0;
	q->nwho = 0;
	q->give[0] = '\0';
	ans_pass_clear(&q->pw);
}

/* The size and model lines of q's disk into p, from body line n: n after. */
static int
f6_pop_disk(struct f6_ask *q, struct panel_popup *p, int n)
{
	char	g[32];

	(void)snprintf(q->pop[F6_POP_BODY], sizeof(q->pop[F6_POP_BODY]),
	    "Size: %s", panel_gib(g, sizeof(g), q->mib));
	p->body[n++] = q->pop[F6_POP_BODY];
	if (q->model[0] != '\0') {
		(void)snprintf(q->pop[F6_POP_MODEL],
		    sizeof(q->pop[F6_POP_MODEL]), "Model: %s", q->model);
		p->body[n++] = q->pop[F6_POP_MODEL];
	}
	return (n);
}

/* The erase's password field, caution and Enter, label its action. */
static void
f6_pop_erase(struct f6_ask *q, struct panel_popup *p, const char *label)
{
	(void)snprintf(q->pop[F6_POP_CAUTION], sizeof(q->pop[F6_POP_CAUTION]),
	    "all on %s is erased.", q->disk);
	ans_pass_line(&q->pw, q->pop[F6_POP_FIELD],
	    sizeof(q->pop[F6_POP_FIELD]));
	p->caution = q->pop[F6_POP_CAUTION];
	p->field = q->pop[F6_POP_FIELD];
	p->key = "Enter";
	p->label = label;
}

static const char *const	f6_give_key[F6_GIVE_MAX] = {
	"1", "2", "3", "4"
};

/*
 * The erase and add: the question, the disk's size and model, what its
 * failing costs, that it stays, whose password; the caution, the
 * password starred, Enter's: the field takes the letters.  The hot-plug
 * erase the same, what it is for.  The how: the two picks, Enter the
 * one the disk is for.  The give: the sessions, a VM's number its pick.
 * The why box: the disk, then why, Esc's.
 */
bool
f6_popup(struct f6_ask *q, struct panel_popup *p)
{
	int	n = 0, k;

	if (q->ask == 0)
		return (false);
	memset(p, 0, sizeof(*p));
	p->ask = q->pop[F6_POP_ASK];
	switch (q->ask) {
	case F6_ASK_NOT:
		p->body[0] = q->pop[F6_POP_BODY];
		return (true);
	case F6_ASK_HOW:
		(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
		    "Add %s how?", q->disk);
		(void)snprintf(q->pop[F6_POP_BREAKS],
		    sizeof(q->pop[F6_POP_BREAKS]), "More space: %s joins this "
		    "machine for good.", q->disk);
		(void)snprintf(q->pop[F6_POP_CAUTION],
		    sizeof(q->pop[F6_POP_CAUTION]), "Plug in and out: %s goes "
		    "to one session at a time.", q->disk);
		n = f6_pop_disk(q, p, n);
		p->body[n++] = q->pop[F6_POP_BREAKS];
		p->body[n] = q->pop[F6_POP_CAUTION];
		p->key = "Enter";
		p->label = q->removable ? "plug in and out" : "more space";
		p->pick[0].key = "s";
		p->pick[0].label = "more space";
		p->pick[1].key = "p";
		p->pick[1].label = "plug in and out";
		return (true);
	case F6_ASK_GIVE:
		(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
		    "Give %s to which session?", q->disk);
		for (k = 0; k < F6_GIVE_MAX && q->pop[F6_POP_LIST + k][0] !=
		    '\0'; k++)
			p->body[k] = q->pop[F6_POP_LIST + k];
		for (k = 0; k < q->nwho; k++) {
			p->pick[k].key = f6_give_key[k];
			p->pick[k].label = q->who[k];
		}
		return (true);
	case F6_ASK_HOT:
		(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
		    "Erase %s to plug it in and out?", q->disk);
		n = f6_pop_disk(q, p, n);
		p->body[n++] = "Only this machine opens it; it is never backed "
		    "up.";
		p->body[n] = "Type your password to erase it.";
		f6_pop_erase(q, p, "erase");
		return (true);
	default:
		break;
	}
	(void)snprintf(q->pop[F6_POP_ASK], sizeof(q->pop[F6_POP_ASK]),
	    "Erase %s and add its space to this machine?", q->disk);
	n = f6_pop_disk(q, p, n);
	(void)snprintf(q->pop[F6_POP_BREAKS], sizeof(q->pop[F6_POP_BREAKS]),
	    "If %s ever breaks, all on this machine is lost; backups bring "
	    "it back.", q->disk);
	p->body[n++] = q->pop[F6_POP_BREAKS];
	p->body[n++] = "It can never be taken out again.";
	p->body[n] = "Type your password to erase it.";
	f6_pop_erase(q, p, "erase and add");
	return (true);
}

/*
 * The popup's answer: on the why box any closes it; on the how its
 * picks, or Enter the one the disk is for, ask that erase; on the give a
 * VM's number F6_GIVE, any other key closes it; on an erase the
 * password's keys (ans_pass_answer), Enter with one typed F6_ADD, with
 * none closed.
 */
enum f6_do
f6_pop_answered(struct f6_ask *q, enum panel_answer a, const char *utf8,
    size_t len)
{
	int	k;

	if (q->ask == F6_ASK_NOT || a == PANEL_CANCEL) {
		f6_ask_end(q);
		return (F6_DRAW);
	}
	if (q->ask == F6_ASK_HOW) {
		if (a == PANEL_YES || (a == PANEL_PICK && len == 1 &&
		    (utf8[0] == 's' || utf8[0] == 'p'))) {
			q->ask = (a == PANEL_YES ? q->removable :
			    utf8[0] == 'p') ? F6_ASK_HOT : F6_ASK_ADD;
			return (F6_DRAW);
		}
		return (F6_NONE);
	}
	if (q->ask == F6_ASK_GIVE) {
		for (k = 0; a == PANEL_PICK && k < q->nwho; k++)
			if (len == 1 && utf8[0] == f6_give_key[k][0]) {
				(void)strlcpy(q->give, q->who[k],
				    sizeof(q->give));
				return (F6_GIVE);
			}
		f6_ask_end(q);
		return (F6_DRAW);
	}
	if (a == PANEL_PICK)
		return (F6_NONE);
	switch (ans_pass_key(&q->pw, ans_pass_answer(a), utf8, len)) {
	case ANS_PASS_EMPTY:
		f6_ask_end(q);
		return (F6_DRAW);
	case ANS_PASS_DONE:
		return (F6_ADD);
	case ANS_PASS_DRAW:
		return (F6_DRAW);
	default:
		return (F6_NONE);
	}
}

#define F6_MOUNT_ROW	"  %s %s %s %10s %10s %10s"

void
f6_mount_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, F6_MOUNT_ROW, "partition ",
	    "mounted on          ", "type  ", "size", "used", "free");
}

void
f6_mount_line(char *raw, size_t len, const struct f6_mount *m)
{
	char	a[32], b[32], c[32], p[NAME_MAX + 8], o[72], t[24];

	(void)snprintf(raw, len, F6_MOUNT_ROW,
	    f6_field(p, sizeof(p), m->part, 10),
	    f6_field(o, sizeof(o), m->on, 20), f6_field(t, sizeof(t), m->fs, 6),
	    panel_gib(a, sizeof(a), m->mib), panel_gib(b, sizeof(b), m->used),
	    panel_gib(c, sizeof(c), m->avail));
}

void
f6_open_head(char *raw, size_t len, const char *name, long long mib,
    bool removable)
{
	char	a[32], n[NAME_MAX + 8];
	char	v[48];

	(void)strlcpy(n, name, sizeof(n));
	panel_cut(n, sizeof(n), 64);
	(void)snprintf(v, sizeof(v), "%s%s", panel_gib(a, sizeof(a), mib),
	    removable ? "   removable" : "");
	(void)panel_status(raw, len, n, v);
}

/* A rate's line, its graph past it (wl_panel.c, F6_DGRAPH_COL). */
void
f6_rate_line(char *raw, size_t len, const char *label, int kib)
{
	char	a[32];

	(void)panel_status(raw, len, label, panel_rate(a, sizeof(a), kib));
}

#define F6_PART_ROW	"  %s %10s  %s %s %10s %10s"

void
f6_part_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, F6_PART_ROW, "partition   ", "size",
	    "type  ", "mounted on          ", "used", "free");
}

/*
 * A partition's row: nothing is read from inside one not mounted, its
 * type not either.
 */
void
f6_part_line(char *raw, size_t len, const char *name, long long mib,
    const struct f6_mount *m)
{
	char	a[32], b[32], c[32], p[NAME_MAX + 8], o[72], t[24];

	(void)f6_field(p, sizeof(p), name, 12);
	if (m == NULL)
		(void)snprintf(raw, len, "  %s %10s  %-6s %s", p,
		    panel_gib(a, sizeof(a), mib), "-", "not mounted");
	else
		(void)snprintf(raw, len, F6_PART_ROW, p,
		    panel_gib(a, sizeof(a), mib),
		    f6_field(t, sizeof(t), m->fs, 6),
		    f6_field(o, sizeof(o), m->on, 20),
		    panel_gib(b, sizeof(b), m->used),
		    panel_gib(c, sizeof(c), m->avail));
}

void
f6_more_line(char *raw, size_t len, int n)
{
	(void)snprintf(raw, len, "  and %d more", n);
}

void
f6_layout(struct f6_at *a, const struct f6_have *h)
{
	int	line;

	line = 1;
	a->add = a->place = -1;
	if (h->add) {
		a->add = line;
		line += 2;
	}
	if (h->place) {
		a->place = line;
		line += 2;
	}
	a->disks = line;
	line += h->disks == 0 ? 1 : 1 + h->disks + (h->disks_more > 0);
	a->mounts = ++line;
	line += h->mounts == 0 ? 1 : 1 + h->mounts + (h->mounts_more > 0);
	a->images = ++line;
	line += !h->images_ok || h->images == 0 ? 1 : 1 + h->images +
	    (h->images_more > 0);
	a->n = line;
}

int
f6_nav_line(const struct f6_nav *v, const struct f6_at *a, int disks)
{
	return (disks > 0 ? a->disks + 1 + v->sel : -1);
}

void
f6_nav_disks(struct f6_nav *v, int disks)
{
	v->sel = panel_step(v->sel, 0, disks - 1);
}

/* top moved by d, from 0 to the most that leaves no body row empty. */
static void
f6_nav_scroll(struct f6_nav *v, int d, const struct f6_at *a, int body)
{
	v->top = panel_step(v->top, d, a->n - 1 - body);
}

void
f6_nav_move(struct f6_nav *v, int d, int disks, const struct f6_at *a,
    int body)
{
	if (disks == 0) {
		f6_nav_scroll(v, d, a, body);
		return;
	}
	v->sel = panel_step(v->sel, d, disks - 1);
	v->follow = true;
}

void
f6_nav_page(struct f6_nav *v, int d, const struct f6_at *a, int body)
{
	f6_nav_scroll(v, d * body, a, body);
}

void
f6_nav_view(struct f6_nav *v, int disks, const struct f6_at *a, int body)
{
	int	line;

	line = f6_nav_line(v, a, disks);
	if (v->follow && line >= 0) {
		if (v->sel == 0 || line - v->top < 1)
			v->top = v->sel == 0 ? 0 : line - 1;
		else if (line - v->top > body)
			v->top = line - body;
	}
	v->follow = false;
	f6_nav_scroll(v, 0, a, body);
}

bool
f6_nav_shown(const struct f6_nav *v, int disks, const struct f6_at *a,
    int body)
{
	int	line;

	line = f6_nav_line(v, a, disks);
	return (line > v->top && line <= v->top + body);
}

static const struct panel_key	f6_list_key[] = {
	{ "Enter", "open", "open selected disk: its partitions, read/s and "
	    "write/s", PANEL_S_ROWS },
	{ "a", "add", "erase selected new disk: more space for this machine, "
	    "or a disk to plug in and out", F6_S_ADD },
	{ "a", "why", "say why selected disk cannot be added", F6_S_WHY },
	{ "g", "give", "give selected disk to a VM session: it is at "
	    "/run/disk there, and never backed up", F6_S_GIVE },
	{ "e", "eject", "take selected disk back from its session: then it "
	    "is safe to remove", F6_S_EJECT },
};

const struct panel_keys	f6_keys_list = { f6_list_key, 5, NULL, 0,
			    PANEL_S_ROWS | PANEL_S_SCROLLS | F6_S_ADD |
			    F6_S_WHY | F6_S_GIVE | F6_S_EJECT };
const struct panel_keys	f6_keys_open = { NULL, 0, NULL, 0,
			    PANEL_S_BACK };
