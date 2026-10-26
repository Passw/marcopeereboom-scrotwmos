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

/* mon_tm -- the Time Machine's decisions (mon_tm.h). */

#include "lib/libsession/mon_tm.h"

#include <sys/stat.h>

#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int
tm_points_plan(const struct points_found *f, long n, time_t hour,
    time_t now, int take, struct points_job *j)
{
	time_t	t[POINTS_MAX + 1];
	int	keep[POINTS_MAX + 1];
	long	i;

	j->newest[0] = '\0';
	j->nthin = 0;
	if (n < 0 || n > POINTS_MAX)
		return (TM_PT_NONE);
	for (i = 0; i < n && take; i++)
		if (f[i].hour == hour)
			return (TM_PT_EXISTS);	/* an earlier boot's */
	for (i = 0; i < n; i++)
		t[i] = f[i].hour;
	if (take)
		t[n] = hour;
	(void)points_keep(t, (size_t)n + (take ? 1 : 0), now, keep);
	for (i = 0; i < n; i++)
		if (!keep[i])
			memcpy(j->thin[j->nthin++], f[i].name,
			    POINTS_NAME_LEN + 1);
	if (take) {
		if (n > 0)
			memcpy(j->newest, f[0].name, sizeof(j->newest));
		return (TM_PT_TAKE);
	}
	return (j->nthin > 0 ? TM_PT_THIN : TM_PT_NONE);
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
	if (o->code == PLACE_COPIED)
		r->anchor = o->anchor;
	/* A damaged newest copy: the next copy whole, no base. */
	if (o->code == PLACE_DAMAGED && mode == PLACE_JOB_SCRUB)
		memset(&r->anchor, 0, sizeof(r->anchor));
	if (o->code == PLACE_SCRUBBED || o->code == PLACE_DAMAGED)
		r->scrubbed = now;
	else if (o->code == PLACE_COPIED)
		m->due = tm_scrub_due(r->scrubbed, now);
	if (o->clean)
		r->flags &= ~KEYS_PLACE_UNCLEAN;
	else if (m->wrote_nothing)
		tm_place_unmark(r, was);
	/* The new header on the place: the old master goes. */
	if (o->rewrapped != 0 && (r->flags & KEYS_PLACE_PENDING) &&
	    r->place.gen == o->rewrapped) {
		r->flags &= ~KEYS_PLACE_PENDING;
		explicit_bzero(r->old, sizeof(r->old));
		explicit_bzero(r->hdr, sizeof(r->hdr));
	}
	m->retry = !m->wrote_nothing && o->code != PLACE_COPIED &&
	    o->code != PLACE_SCRUBBED;
}

int
tm_parts_sweep(int store_fd)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	size_t		 len;
	int		 dfd, n = 0;

	if ((dfd = fcntl(store_fd, F_DUPFD_CLOEXEC, 3)) < 0)
		return (0);
	if ((d = fdopendir(dfd)) == NULL) {
		(void)close(dfd);
		return (0);
	}
	while ((de = readdir(d)) != NULL) {
		len = strlen(de->d_name);
		if (len > 5 && strcmp(de->d_name + len - 5, ".part") == 0 &&
		    fstatat(store_fd, de->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
		    unlinkat(store_fd, de->d_name, 0) == 0)
			n++;
	}
	(void)closedir(d);
	return (n);
}
