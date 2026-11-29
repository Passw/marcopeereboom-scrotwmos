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
#define _GNU_SOURCE	/* pipe2, closefrom on glibc */
#endif

#include "lib/libsession/mon_disk.h"
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/sysfs.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"

#include <sys/wait.h>

#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(SWMDATA_DEV_SYSTEM == HELPER_DEV_SYSTEM &&
    SWMDATA_DEV_NEW == HELPER_DEV_NEW && SWMDATA_DEV_NOT == HELPER_DEV_NOT,
    "a disk's use is the wire's");

/* The child's own: the disk and its words' pipe, at these. */
#define CHILD_DISK	3
#define CHILD_WORDS	4

void
mon_disk_init(struct mon_disk *md)
{
	memset(md, 0, sizeof(*md));
	md->pid = -1;
	md->fd = -1;
	md->disk = -1;
}

/* One disk's row: its name, diskseq, use and, may not, why. */
static void
mon_disk_row(const struct swmdata *sd, const char *name,
    struct helper_disk_status *s)
{
	struct helper_disk_dev	*d;
	char			 dev[sizeof("/dev/") + NAME_MAX];

	if (s->ndevs >= HELPER_DEVS)
		return;
	d = &s->devs[s->ndevs++];
	(void)strlcpy(d->name, name, sizeof(d->name));
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	d->seq = disk_seq(NULL, dev);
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
mon_disk_add(struct mon_disk *md, const struct swmdata *sd, const char *name,
    uint64_t seq)
{
	static char	 why[HELPER_ADD_WHY];
	char		 dev[sizeof("/dev/") + HELPER_DEV_NAME], dir[PATH_MAX];
	char		 model[KEYS_MEMBER_MODEL_LEN];
	char		 serial[KEYS_MEMBER_SERIAL_LEN];
	char		 words[HELPER_ADD_WHY];
	uint8_t		 tag[KEYS_MEMBER_TAG_LEN];
	int		 pp[2], fd, rc;
	pid_t		 pid;

	if (md->pid != -1)
		return ("an add is under way");
	if (swmdata_may_add(sd, name, why, sizeof(why)) != SWMDATA_DEV_NEW)
		return (why[0] != '\0' ? why : "this machine's own disk");
	/* The disk F6 showed, by its diskseq, and held from here. */
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = disk_claim(dev, seq, DISK_CLAIM_RW)) < 0)
		return ("it is in use, or not the disk shown");
	(void)snprintf(dir, sizeof(dir), "/sys/block/%s/device", name);
	if (sys_text(dir, "model", model, sizeof(model)) != 0 ||
	    model[0] == '\0')
		(void)strlcpy(model, name, sizeof(model));
	(void)sys_text(dir, "serial", serial, sizeof(serial));
	/* The tag sealed here: the child holds no key. */
	if (swmdata_add_seal(sd, fd, model, serial, tag, why,
	    sizeof(why)) != 0) {
		(void)close(fd);
		return (why);
	}
	pp[0] = pp[1] = -1;
	if (pipe2(pp, O_CLOEXEC) != 0 || (pid = fork()) == -1) {
		explicit_bzero(tag, sizeof(tag));
		if (pp[0] >= 0) {
			(void)close(pp[0]);
			(void)close(pp[1]);
		}
		(void)close(fd);
		return ("the add did not start");
	}
	if (pid == 0) {
		/*
		 * Its fds cut to the disk and the pipe, each moved above
		 * both places first, so neither is closed under the other.
		 * Its memory is a copy of the monitor's: the password was
		 * wiped before (handle_disk_add), the key after sealing the
		 * tag (swmdata_add_seal), and the tag is wiped once written.
		 */
		if ((fd = fcntl(fd, F_DUPFD, CHILD_WORDS + 1)) < 0 ||
		    (pp[1] = fcntl(pp[1], F_DUPFD, CHILD_WORDS + 1)) < 0 ||
		    dup2(fd, CHILD_DISK) != CHILD_DISK ||
		    dup2(pp[1], CHILD_WORDS) != CHILD_WORDS)
			_exit(1);
		closefrom(CHILD_WORDS + 1);
		rc = swmdata_add_erase(CHILD_DISK, tag, words, sizeof(words));
		explicit_bzero(tag, sizeof(tag));
		(void)write(CHILD_WORDS, words, strlen(words));
		_exit(rc == 0 ? 0 : 1);
	}
	explicit_bzero(tag, sizeof(tag));
	(void)close(pp[1]);
	md->pid = pid;
	md->fd = pp[0];
	md->disk = fd;
	memset(&md->st, 0, sizeof(md->st));
	md->st.state = HELPER_ADD_RUNNING;
	(void)strlcpy(md->st.name, name, sizeof(md->st.name));
	warnx("monitor: disk %s: being added (%s)", name, model);
	return (NULL);
}

int
mon_disk_reaped(struct mon_disk *md, struct swmdata *sd, const char *mnt,
    pid_t pid, int status)
{
	uint64_t	was = sd->sectors;
	ssize_t		n;
	int		rc;

	if (pid != md->pid || pid == -1)
		return (0);
	md->pid = -1;
	/* The child ended: its words, all it wrote, are in the pipe. */
	n = read(md->fd, md->st.why, sizeof(md->st.why) - 1);
	md->st.why[n > 0 ? n : 0] = '\0';
	(void)close(md->fd);
	md->fd = -1;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		if (md->st.why[0] == '\0')
			(void)strlcpy(md->st.why, "it was not written",
			    sizeof(md->st.why));
		swmdata_add_undo(md->disk);	/* a child cut off after it */
		rc = -1;
	} else
		rc = swmdata_add_join(sd, mnt, md->disk, md->st.why,
		    sizeof(md->st.why));
	/* Joined, swmdata holds the disk; refused, it is let go. */
	if (rc < 0)
		(void)close(md->disk);
	md->disk = -1;
	md->st.state = rc < 0 ? HELPER_ADD_REFUSED : HELPER_ADD_DONE;
	md->st.sectors = rc < 0 ? 0 : sd->sectors - was;
	warnx("monitor: disk %s: %s%s%s", md->st.name, rc < 0 ? "not added" :
	    "added", md->st.why[0] != '\0' ? ": " : "", md->st.why);
	return (1);
}
