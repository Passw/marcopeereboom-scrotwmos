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

/* mon_tm -- time travel's decisions (mon_tm.h). */

#include "lib/libsession/beneath.h"	/* opendir_at */
#include "lib/libsession/mon_tm.h"
#include "lib/libsession/session.h"	/* SESSION_REACH_* */
#include "lib/libsession/sysfs.h"	/* sys_uevent_field */

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

long
tm_points_newest(const struct points_found *f, long n, time_t now,
    int synced)
{
	long	i;

	for (i = 0; i < n; i++)
		if (!synced || f[i].hour <= now + POINTS_HOURLY)
			return (i);
	return (-1);
}

void
tm_clock(time_t now, int synced, int known, time_t newest, time_t one,
    struct tm_clock *c)
{
	/* Ahead of a synced clock by over a day: never "the newest". */
	if (synced && newest > now + POINTS_HOURLY)
		newest = 0;
	c->point = known && !(newest != 0 && now < newest) &&
	    !(one != 0 && now < one);
	c->thin = synced || (known && (newest == 0 || (newest <= now &&
	    now <= newest + TM_CLOCK_SLACK)));
}

int
tm_points_plan(const struct points_found *f, long n, time_t hour,
    time_t now, int take, int room, int thin, long newest,
    struct points_job *j)
{
	time_t	t[POINTS_MAX + 1];
	int	keep[POINTS_MAX + 1], low, there = 0;
	long	i;

	j->newest[0] = '\0';
	j->nthin = 0;
	j->replace = 0;
	if (n < 0 || n > POINTS_MAX)
		return (TM_PT_NONE);
	low = take != TM_TAKE_OFF && room != POINTS_ROOM_OK;
	if (low)
		take = TM_TAKE_OFF;
	for (i = 0; i < n; i++)
		there |= f[i].hour == hour;
	/* This hour's there, an earlier boot's or F11's n: thinned alone. */
	if (there && take == TM_TAKE_HOUR)
		take = TM_TAKE_OFF;
	j->replace = there && take == TM_TAKE_NOW;
	/* F11's n takes a point and deletes none: d's o is the thinning. */
	if (take == TM_TAKE_NOW) {
		if (newest >= 0 && newest < n)
			memcpy(j->newest, f[newest].name, sizeof(j->newest));
		return (TM_PT_TAKE);
	}
	for (i = 0; i < n; i++)
		t[i] = f[i].hour;
	if (take == TM_TAKE_HOUR)
		t[n] = hour;
	(void)points_keep(t, (size_t)n + (take == TM_TAKE_HOUR ? 1 : 0), now,
	    keep);
	for (i = 0; i < n && thin; i++)
		if (!keep[i])
			memcpy(j->thin[j->nthin++], f[i].name,
			    POINTS_NAME_LEN + 1);
	if (take == TM_TAKE_HOUR) {
		if (newest >= 0 && newest < n)
			memcpy(j->newest, f[newest].name, sizeof(j->newest));
		return (TM_PT_TAKE);
	}
	if (low)
		return (TM_PT_LOW);
	if (there && j->nthin == 0)
		return (TM_PT_EXISTS);
	return (j->nthin > 0 ? TM_PT_THIN : TM_PT_NONE);
}

int
tm_point_due(int mapped, time_t tried, time_t hour,
    int (*mounted)(const char *), const char *node)
{
	return (mapped && tried != hour && mounted(node) == 1);
}

void
tm_thin_held(struct points_job *j, int (*held)(void *, time_t), void *arg)
{
	time_t	hour;
	size_t	i, k = 0;

	for (i = 0; i < j->nthin && i < POINTS_MAX; i++) {
		if (points_hour_parse(j->thin[i], &hour) == 0 &&
		    held(arg, hour))
			continue;
		if (k != i)
			memcpy(j->thin[k], j->thin[i], sizeof(j->thin[0]));
		k++;
	}
	j->nthin = k;
}

int
tm_resumed(const char *dm, int (*resume)(const char *),
    int (*suspended)(const char *))
{
	return (resume(dm) == 0 && suspended(dm) != 1);
}

int
tm_points_drop_now(int points_on, uint32_t tm, int dropped, int copying)
{
	return (!points_on && !(tm & KEYS_PLACE_TM_SET) && !dropped &&
	    !copying);
}

const char *
tm_anchor_drop(int points_on, int room, int thin, time_t now, time_t copied)
{
	if (!points_on)
		return ("points are off");
	if (room != POINTS_ROOM_OK)
		return ("the store is under 5% free");
	if (copied == 0)
		return ("the record names no copy");
	if (thin && now - copied > TM_ANCHOR_AGE)
		return ("no copy for 14 days");
	return (NULL);
}

uint32_t
tm_place_mark(struct keys_place_rec *r)
{
	uint32_t	was = r->flags & KEYS_PLACE_UNCLEAN;

	r->flags |= KEYS_PLACE_UNCLEAN;
	return (was);
}

void
tm_place_unmark(struct keys_place_rec *r, uint32_t was)
{
	r->flags = (r->flags & ~KEYS_PLACE_UNCLEAN) | was;
}

/*
 * The job's copy: no key that opens the place's header or the world's
 * file (the child's, which holds that file sealed), and none of the
 * world's Wi-Fi passphrases, which no job reads.
 */
static void
place_strip(struct keys_place_rec *j)
{
	explicit_bzero(j->place.master, sizeof(j->place.master));
	explicit_bzero(j->place.home, sizeof(j->place.home));
	explicit_bzero(j->old, sizeof(j->old));
	explicit_bzero(j->screen, sizeof(j->screen));
	explicit_bzero(j->wifi, sizeof(j->wifi));
}

int
tm_place_begin(struct keys_place_rec *r, struct keys_place_rec *j,
    int mode, uint32_t *was,
    int (*write)(void *, const struct keys_place_rec *),
    int (*launch)(void *, const struct keys_place_rec *), void *arg)
{
	if (mode != PLACE_JOB_COPY) {
		*was = r->flags & KEYS_PLACE_UNCLEAN;
		*j = *r;
		place_strip(j);
		return (launch(arg, j) == 0 ? 0 : -2);
	}
	*was = tm_place_mark(r);
	if (write(arg, r) != 0) {
		tm_place_unmark(r, *was);
		return (-1);
	}
	*j = *r;
	tm_place_unmark(j, *was);
	place_strip(j);
	if (launch(arg, j) == 0)
		return (0);
	tm_place_unmark(r, *was);
	(void)write(arg, r);
	return (-2);
}

void
tm_rec_rotate(struct keys_place_rec *r, const struct keys_place *np,
    const uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	if (!(r->flags & KEYS_PLACE_PENDING)) {
		memcpy(r->old, r->place.master, sizeof(r->old));
		memcpy(r->old_manifest, r->place.manifest,
		    sizeof(r->old_manifest));
		memcpy(r->old_names, r->place.names, sizeof(r->old_names));
	}
	memcpy(r->place.master, np->master, sizeof(r->place.master));
	memcpy(r->place.manifest, np->manifest, sizeof(r->place.manifest));
	memcpy(r->place.names, np->names, sizeof(r->place.names));
	r->place.gen = np->gen;
	memcpy(r->hdr, hdr, KEYS_PLACE_HDR_LEN);
	r->flags |= KEYS_PLACE_PENDING;
}

int
tm_scrub_due(int64_t scrubbed, int64_t now)
{
	return (scrubbed == 0 || now < scrubbed ||
	    now - scrubbed >= TM_SCRUB_S);
}

void
tm_place_merge(struct keys_place_rec *r, const struct place_out *o,
    int mode, uint32_t was, int killed, int64_t now, struct tm_merged *m)
{
	memset(m, 0, sizeof(*m));
	m->wrote_nothing = !killed && (o->code == PLACE_ABSENT ||
	    o->code == PLACE_REFUSED || o->code == PLACE_LOCKED ||
	    o->code == PLACE_FULL || o->code == PLACE_BEHIND ||
	    o->code == PLACE_EXISTS || o->code == PLACE_SKIPPED);
	/* Killed after its answer: its anchor never moved (no fields). */
	if (o->code == PLACE_COPIED && !killed)
		r->anchor = o->anchor;
	/*
	 * A damaged copy, the scrub's newest or a copy's base its read-back
	 * found bad: the next copy whole, no base.  A delta on that base
	 * again would carry the bad chunk forward unread.
	 */
	if (o->code == PLACE_DAMAGED)
		memset(&r->anchor, 0, sizeof(r->anchor));
	/* A scrub's end, not a copy's damaged base: that is no scrub. */
	if (mode == PLACE_JOB_SCRUB && (o->code == PLACE_SCRUBBED ||
	    o->code == PLACE_DAMAGED))
		r->scrubbed = now;
	else if (o->code == PLACE_COPIED)
		m->due = tm_scrub_due(r->scrubbed, now);
	if (o->clean && !killed)
		r->flags &= ~KEYS_PLACE_UNCLEAN;
	else if (m->wrote_nothing)
		tm_place_unmark(r, was);
	/* The new header on the place: the old master goes, it stays. */
	if (o->rewrapped != 0 && (r->flags & KEYS_PLACE_PENDING) &&
	    r->place.gen == o->rewrapped) {
		r->flags &= ~KEYS_PLACE_PENDING;
		explicit_bzero(r->old, sizeof(r->old));
		explicit_bzero(r->old_manifest, sizeof(r->old_manifest));
		explicit_bzero(r->old_names, sizeof(r->old_names));
	}
	m->retry = !m->wrote_nothing && o->code != PLACE_COPIED &&
	    o->code != PLACE_SCRUBBED;
}

int
tm_place_net(uint32_t kind, int switch_path, int reach)
{
	if (kind != KEYS_PLACE_NFS && kind != KEYS_PLACE_SMB)
		return (TM_NET_NONE);
	return (switch_path && reach >= SESSION_REACH_GUEST &&
	    reach <= SESSION_REACH_FULL ? TM_NET_SWITCH : TM_NET_NO);
}

uint64_t
tm_place_by(uint64_t now_ms, uint64_t alloc)
{
	return (now_ms + TM_PLACE_BASE_MS + alloc / TM_PLACE_RATE * 1000 +
	    alloc % TM_PLACE_RATE * 1000 / TM_PLACE_RATE);
}

int
tm_place_tick(uint64_t now_ms, uint64_t by_ms, int killed, int child_done,
    uint64_t done_ms, int vmm_up)
{
	if (child_done && !vmm_up)
		return (TM_TICK_END);
	if (!killed && now_ms >= by_ms + TM_PLACE_GRACE_MS)
		return (TM_TICK_LATE);
	if (child_done && now_ms >= done_ms + TM_PLACE_DOWN_MS)
		return (TM_TICK_VMM);
	return (TM_TICK_WAIT);
}

int
tm_copy_new(const struct keys_place_rec *r, const char *hour)
{
	return ((r->flags & KEYS_PLACE_PENDING) != 0 ||
	    strncmp(r->anchor.hour, hour, sizeof(r->anchor.hour)) != 0);
}

uint64_t
tm_round_due(const struct tm_round *r)
{
	if (!r->scrub_due && (!r->poke || r->off))
		return (TM_ROUND_NONE);
	return (r->not_before);
}

int
tm_round_next(struct tm_round *r, uint64_t now_ms)
{
	uint64_t	due = tm_round_due(r);

	if (due == TM_ROUND_NONE || now_ms < due)
		return (-1);
	if (r->scrub_due)
		return (PLACE_JOB_SCRUB);	/* the poke kept for after */
	r->poke = 0;
	return (PLACE_JOB_COPY);
}

long
tm_round_pick(struct tm_round *r, int mode, const dev_t *d, size_t n)
{
	size_t	i, k;

	for (i = 0; i < n; i++) {
		if (mode == PLACE_JOB_SCRUB) {
			if (r->found != 0 && d[i] == r->found)
				return ((long)i);
			continue;
		}
		for (k = 0; k < r->ntried; k++)
			if (r->tried[k] == d[i])
				break;
		if (k < r->ntried)
			continue;
		if (r->ntried < TM_PLACE_DISKS)
			r->tried[r->ntried++] = d[i];
		return ((long)i);
	}
	return (-1);
}

void
tm_round_poke(struct tm_round *r)
{
	r->poke = 1;
	r->ntried = 0;
}

void
tm_round_wait(struct tm_round *r, int mode, uint64_t now_ms,
    uint64_t wait_ms)
{
	if (mode == PLACE_JOB_COPY)
		r->poke = 1;		/* tm_round_next took it */
	r->not_before = now_ms + wait_ms;
}

void
tm_round_over(struct tm_round *r, int mode)
{
	r->ntried = 0;
	if (mode == PLACE_JOB_SCRUB)
		r->scrub_due = 0;	/* the place's disk not here */
}

void
tm_round_found(struct tm_round *r, dev_t disk)
{
	r->found = disk;
	r->pulled = 0;
}

void
tm_round_pulled(struct tm_round *r, const char *buf, size_t n)
{
	if (r->found != 0 && tm_uevent(buf, n, r->found) == TM_UE_PULLED)
		r->pulled = 1;
}

void
tm_round_end(struct tm_round *r, int mode, const struct place_out *o,
    const struct tm_merged *m, dev_t disk, uint64_t now_ms,
    uint64_t retry_ms)
{
	if (o->code == PLACE_ABSENT) {
		r->poke = 1;		/* the round's next disk */
		/* A network place (no disk): no next one, the retry's wait. */
		if (disk == 0)
			r->not_before = now_ms + retry_ms;
		return;
	}
	if (o->code == PLACE_LATE)
		r->nlate++;
	else if (o->code == PLACE_COPIED)
		r->nlate = 0;
	if (o->code == PLACE_COPIED || o->code == PLACE_SCRUBBED ||
	    o->code == PLACE_DAMAGED)
		tm_round_found(r, disk);
	if (o->code == PLACE_COPIED)
		r->ntried = 0;
	if (mode == PLACE_JOB_SCRUB && (o->code == PLACE_SCRUBBED ||
	    o->code == PLACE_DAMAGED))
		r->scrub_due = 0;
	else if (m->due)
		r->scrub_due = 1;
	if (m->retry) {
		r->not_before = now_ms + retry_ms;
		r->ntried = 0;
		if (mode == PLACE_JOB_COPY)
			r->poke = 1;	/* the copy again after the wait */
	}
}

/* The anchor's move's new file, a cut left: POINTS_ANCHOR ".new". */
static int
anchor_new(const char *n, size_t len)
{
	return (len == sizeof(POINTS_ANCHOR ".new") - 1 &&
	    strcmp(n, POINTS_ANCHOR ".new") == 0);
}

int
tm_uevent(const char *buf, size_t n, dev_t place)
{
	unsigned	maj, mi;

	if (strcmp(sys_uevent_field(buf, n, "SUBSYSTEM"), "block") != 0 ||
	    strcmp(sys_uevent_field(buf, n, "DEVTYPE"), "disk") != 0)
		return (TM_UE_NONE);
	/* A USB disk's: a loop's or a mapper's is never a place. */
	if (strncmp(buf, "add@", 4) == 0 && memmem(buf, n, "/usb", 4) != NULL)
		return (TM_UE_USB_ADD);
	if (place == 0 ||
	    sscanf(sys_uevent_field(buf, n, "MAJOR"), "%u", &maj) != 1 ||
	    sscanf(sys_uevent_field(buf, n, "MINOR"), "%u", &mi) != 1 ||
	    makedev(maj, mi) != place)
		return (TM_UE_NONE);
	if (strncmp(buf, "remove@", 7) == 0)
		return (TM_UE_PULLED);
	if (strncmp(buf, "change@", 7) == 0 &&
	    strcmp(sys_uevent_field(buf, n, "DISK_MEDIA_CHANGE"), "1") == 0)
		return (TM_UE_CHANGED);
	return (TM_UE_NONE);
}

int
tm_parts_sweep(int store_fd)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir_at(store_fd)) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (!points_is_part(de->d_name) &&
		    !anchor_new(de->d_name, strlen(de->d_name)))
			continue;
		if (fstatat(store_fd, de->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
		    unlinkat(store_fd, de->d_name, 0) == 0)
			n++;
	}
	(void)closedir(d);
	return (n);
}

int
tm_look_row_cmp(const void *a, const void *b)
{
	return (strcmp(((const struct tm_look_row *)a)->name,
	    ((const struct tm_look_row *)b)->name));
}

/*
 * A directory's digest, its rows in name order chained (keys_chunk_hash
 * of the digest so far and each row), and, with the newer point's rows
 * a, the names a added, lost and changed against b, this point's.
 */
void
tm_look_dir(const struct tm_look_row *a, size_t na,
    const struct tm_look_row *b, size_t nb, struct tm_look_rec *rec)
{
	uint8_t	buf[KEYS_CHUNK_HASH_LEN + sizeof(*b)];
	size_t	i = 0, j = 0;
	int	c;

	memset(rec->digest, 0, sizeof(rec->digest));
	for (j = 0; j < nb; j++) {
		memcpy(buf, rec->digest, KEYS_CHUNK_HASH_LEN);
		memcpy(buf + KEYS_CHUNK_HASH_LEN, &b[j], sizeof(b[j]));
		keys_chunk_hash(buf, sizeof(buf), rec->digest);
	}
	if (a == NULL)
		return;
	for (i = j = 0; i < na || j < nb; ) {
		c = i == na ? 1 : j == nb ? -1 : strcmp(a[i].name, b[j].name);
		if (c < 0) {
			rec->added++;
			i++;
		} else if (c > 0) {
			rec->gone++;
			j++;
		} else {
			if (a[i].kind != b[j].kind || a[i].size != b[j].size ||
			    a[i].mtime != b[j].mtime || a[i].ctime != b[j].ctime)
				rec->changed++;
			i++;
			j++;
		}
	}
}

/* Two points' records the same version of the path. */
int
tm_look_same(const struct tm_look_rec *a, const struct tm_look_rec *b)
{
	if (a->kind != b->kind)
		return (0);
	if (a->kind == 0)
		return (1);
	if (a->kind == HELPER_TM_KIND_DIR)
		return (memcmp(a->digest, b->digest, sizeof(a->digest)) == 0);
	return (a->size == b->size && a->mtime == b->mtime &&
	    a->ctime == b->ctime);
}

/*
 * A point's record into lk's versions: one not the same as the last
 * point's is a version, and says what the last version was against it
 * (added, gone, changed, a directory's names).  A point that did not
 * open is passed over.
 */
void
tm_look_take(struct tm_look *lk, const struct tm_look_rec *rec)
{
	struct helper_tm_version	*v;

	lk->done++;
	if (rec->code != 0 || rec->idx >= lk->of)
		return;
	if (lk->n > 0 && tm_look_same(&lk->last, rec)) {
		lk->last = *rec;
		return;
	}
	if (lk->n > 0) {
		v = &lk->v[lk->n - 1];
		v->what = rec->kind == 0 ? HELPER_TM_WHAT_ADDED : v->kind == 0 ?
		    HELPER_TM_WHAT_GONE : HELPER_TM_WHAT_CHANGED;
		if (v->kind == HELPER_TM_KIND_DIR &&
		    rec->kind == HELPER_TM_KIND_DIR) {
			v->added = rec->added;
			v->gone = rec->gone;
			v->changed = rec->changed;
		}
	}
	lk->last = *rec;
	if (lk->n == POINTS_MAX)
		return;
	v = &lk->v[lk->n++];
	memset(v, 0, sizeof(*v));
	v->hour = (int64_t)lk->hours[rec->idx];
	v->kind = rec->kind;
	v->size = rec->size;
}

/*
 * The look's end: a path not in the oldest points has no version there;
 * the oldest version, there in the oldest point, says so.
 */
void
tm_look_end(struct tm_look *lk)
{
	if (lk->n > 0 && lk->v[lk->n - 1].kind == 0)
		lk->n--;
	if (lk->n > 0 && lk->v[lk->n - 1].what == 0)
		lk->v[lk->n - 1].what = HELPER_TM_WHAT_OLDEST;
}
