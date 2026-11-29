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

/* mon_disk.c -- F6's disks for the monitor: see mon_disk.h. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* pipe2 */
#endif

#include "lib/libsession/mon_disk.h"
#include "lib/libsession/sysfs.h"
#include "lib/libcompat/strl.h"

#include <sys/wait.h>

#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void
mon_disk_init(struct mon_disk *md)
{
	memset(md, 0, sizeof(*md));
	md->pid = -1;
	md->fd = -1;
}

/* One disk's row: its name, its use and, may not, why. */
static void
mon_disk_row(const struct swmdata *sd, const char *name,
    struct helper_disk_status *s)
{
	struct helper_disk_dev	*d;

	if (s->ndevs >= HELPER_DEVS)
		return;
	d = &s->devs[s->ndevs++];
	(void)strlcpy(d->name, name, sizeof(d->name));
	d->use = (uint32_t)swmdata_may_add(sd, name, d->why, sizeof(d->why));
}

void
mon_disk_status(const struct mon_disk *md, const struct swmdata *sd,
    const char *part, struct helper_disk_status *s)
{
	char		 own[PATH_MAX], cand[SWMDATA_SCAN_MAX][NAME_MAX + 1];
	const char	*base, *p;
	size_t		 i, n;

	s->ndevs = 0;
	base = (p = strrchr(part, '/')) != NULL ? p + 1 : part;
	/* The partition's disk: the last part of its directory. */
	if (part[0] != '\0' && sys_disk_of("/sys/class/block", base,
	    own) == 0 && (p = strrchr(own, '/')) != NULL)
		mon_disk_row(sd, p + 1, s);
	n = part[0] != '\0' ? swmdata_disks(part, cand, SWMDATA_SCAN_MAX) : 0;
	for (i = 0; i < n; i++)
		mon_disk_row(sd, cand[i], s);
	s->add = md->st;
}

const char *
mon_disk_add(struct mon_disk *md, const struct swmdata *sd, const char *name)
{
	static char	 why[HELPER_DEV_WHY];
	char		 dev[sizeof("/dev/") + HELPER_DEV_NAME], dir[PATH_MAX];
	char		 model[KEYS_MEMBER_MODEL_LEN];
	char		 serial[KEYS_MEMBER_SERIAL_LEN];
	char		 words[HELPER_ADD_WHY];
	int		 pp[2], rc;
	pid_t		 pid;

	if (md->pid != -1)
		return ("an add is under way");
	if (swmdata_may_add(sd, name, why, sizeof(why)) != SWMDATA_DEV_NEW)
		return (why[0] != '\0' ? why : "swmdata's own disk");
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	(void)snprintf(dir, sizeof(dir), "/sys/block/%s/device", name);
	if (sys_line(dir, "model", model, sizeof(model)) != 0)
		(void)strlcpy(model, name, sizeof(model));
	if (sys_line(dir, "serial", serial, sizeof(serial)) != 0)
		serial[0] = '\0';
	if (pipe2(pp, O_CLOEXEC) != 0)
		return ("no pipe for the add");
	if ((pid = fork()) == -1) {
		(void)close(pp[0]);
		(void)close(pp[1]);
		return ("the add did not start");
	}
	if (pid == 0) {
		(void)close(pp[0]);
		rc = swmdata_add_tag(sd, dev, model, serial, words,
		    sizeof(words));
		(void)write(pp[1], words, strlen(words));
		_exit(rc == 0 ? 0 : 1);
	}
	(void)close(pp[1]);
	md->pid = pid;
	md->fd = pp[0];
	memset(&md->st, 0, sizeof(md->st));
	md->st.state = HELPER_ADD_RUNNING;
	(void)strlcpy(md->st.name, name, sizeof(md->st.name));
	warnx("monitor: disk %s: being added to swmdata (%s)", name, model);
	return (NULL);
}

int
mon_disk_reaped(struct mon_disk *md, struct swmdata *sd, const char *mnt,
    pid_t pid, int status)
{
	char	dev[sizeof("/dev/") + HELPER_DEV_NAME];
	ssize_t	n;

	if (pid != md->pid || pid == -1)
		return (0);
	md->pid = -1;
	n = read(md->fd, md->st.why, sizeof(md->st.why) - 1);
	md->st.why[n > 0 ? n : 0] = '\0';
	(void)close(md->fd);
	md->fd = -1;
	(void)snprintf(dev, sizeof(dev), "/dev/%s", md->st.name);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		if (md->st.why[0] == '\0')
			(void)strlcpy(md->st.why, "the add's child failed",
			    sizeof(md->st.why));
		md->st.state = HELPER_ADD_REFUSED;
	} else if (swmdata_add_join(sd, mnt, dev, md->st.why,
	    sizeof(md->st.why)) != 0)
		md->st.state = HELPER_ADD_REFUSED;
	else
		md->st.state = HELPER_ADD_DONE;
	warnx("monitor: disk %s: %s%s%s", md->st.name,
	    md->st.state == HELPER_ADD_DONE ? "added to swmdata" : "not added",
	    md->st.why[0] != '\0' ? ": " : "", md->st.why);
	return (1);
}
