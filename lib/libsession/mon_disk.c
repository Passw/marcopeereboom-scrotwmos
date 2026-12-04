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
#include "lib/libsession/monitor_keys.h"
#include "lib/libsession/qz.h"
#include "lib/libsession/session.h"	/* session_now_ms */
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/sysfs.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"
#include "vmm/hot_wire.h"

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(SWMDATA_DEV_SYSTEM == HELPER_DEV_SYSTEM &&
    SWMDATA_DEV_NEW == HELPER_DEV_NEW && SWMDATA_DEV_NOT == HELPER_DEV_NOT,
    "a disk's use is the wire's");

/* The child's own: the disk and its words' pipe, at these. */
#define CHILD_DISK	3
#define CHILD_WORDS	4

/* A VMM's slot answers this soon, a sync of what it holds counted. */
#define HOT_WAIT_MS	10000
/* XFS's least, 300 MiB (mkfs.xfs refuses less), past the tag, sectors. */
#define HOT_MIN_SECTORS	((300ULL << 20) / 512 + KEYS_MEMBER_TAG_LEN / 512)

void
mon_disk_init(struct mon_disk *md)
{
	size_t	i;

	memset(md, 0, sizeof(*md));
	md->pid = -1;
	md->fd = -1;
	md->disk = -1;
	md->hot_dir = -1;
	for (i = 0; i < HELPER_DEVS; i++)
		md->hot[i].fd = md->hot[i].vmm = -1;
}

/* The slot of the disk name, or NULL. */
static struct mon_hot *
hot_find(struct mon_disk *md, const char *name)
{
	size_t	i;

	for (i = 0; i < HELPER_DEVS; i++)
		if (strcmp(md->hot[i].name, name) == 0)
			return (&md->hot[i]);
	return (NULL);
}

static void
hot_free(struct mon_hot *e)
{
	explicit_bzero(e, sizeof(*e));
	e->fd = e->vmm = -1;
}

/*
 * A record to a VMM's slot (vmm/hot_wire.h) under a nonce of its own, fd
 * with it when not -1: the answer's rc, or -1 when none with its nonce
 * came in HOT_WAIT_MS (a late answer to an ask before is dropped).  wait
 * 0: sent, its answer not waited for (0), the next ask drops it.
 */
static int
hot_ask(int vmm, uint32_t op, int fd, int wait)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}		 c;
	struct hot_msg	 m, a;
	struct msghdr	 mh;
	struct cmsghdr	*cm;
	struct iovec	 iov;
	struct pollfd	 p;
	uint64_t	 end;

	memset(&m, 0, sizeof(m));
	m.op = op;
	if (getrandom(&m.nonce, sizeof(m.nonce), 0) != sizeof(m.nonce))
		return (-1);
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = &m;
	iov.iov_len = sizeof(m);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&c, 0, sizeof(c));
		mh.msg_control = c.b;
		mh.msg_controllen = sizeof(c.b);
		cm = CMSG_FIRSTHDR(&mh);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &fd, sizeof(int));
	}
	if (sendmsg(vmm, &mh, MSG_NOSIGNAL) != (ssize_t)sizeof(m))
		return (-1);
	if (!wait)
		return (0);
	end = session_now_ms() + HOT_WAIT_MS;
	while (session_now_ms() < end) {
		p.fd = vmm;
		p.events = POLLIN;
		if (poll(&p, 1, (int)(end - session_now_ms())) <= 0)
			continue;
		if (recv(vmm, &a, sizeof(a), MSG_DONTWAIT) != (ssize_t)sizeof(a))
			return (-1);	/* the VMM gone */
		if (a.op == HOT_DONE && a.nonce == m.nonce)
			return ((int)a.rc);
	}
	return (-1);
}

/*
 * The disk name of diskseq seq looked at once: its tag read and opened
 * under this world (no byte of it read before the MAC passes), its count
 * against its record's.  Only this world writes a tag, so a count past
 * its record's is ours (a give cut off between the two, or this world
 * brought back on another box, its records left behind) and catches the
 * record up; no record, the same, its file system taken as made (only a
 * record says one is due, so none is ever made over a disk's data).
 * Below it, an older copy: neither offered nor erased, why says.  NULL
 * when it is held (mounted, a mapper on it: never for hot-plug) or no
 * slot is free.
 */
static struct mon_hot *
hot_probe(struct mon_disk *md, const char *name, uint64_t seq)
{
	struct mon_hot	*e;
	const char	*why;
	char		 dev[sizeof("/dev/") + HELPER_DEV_NAME];
	uint8_t		 tag[KEYS_MEMBER_TAG_LEN];
	uint64_t	 gen;
	int		 fd, opened, rc, made, ok = 0;

	if ((e = hot_find(md, "")) == NULL ||
	    disk_state(name, "/sys/block", "/proc/self/mounts", &why) ==
	    DISK_BUSY)
		return (NULL);
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return (NULL);
	opened = pread(fd, tag, sizeof(tag), 0) == (ssize_t)sizeof(tag) &&
	    monitor_keys_hot_open(tag, &e->h) == 0;
	if (opened && (rc = monitor_keys_hot_rec(md->hot_dir, e->h.id,
	    &gen, &made)) >= 0 && e->h.gen >= gen)
		ok = (rc == 0 && e->h.gen == gen) ||
		    monitor_keys_hot_put(md->hot_dir, &e->h, made) == 0;
	(void)close(fd);
	explicit_bzero(tag, sizeof(tag));
	if (!ok)
		explicit_bzero(&e->h, sizeof(e->h));
	(void)strlcpy(e->name, name, sizeof(e->name));
	e->seq = seq;
	e->ours = ok;
	e->made = !ok || made;
	e->state = ok ? HELPER_HOT_YOURS : opened ? HELPER_HOT_NO :
	    HELPER_HOT_OTHER;
	return (e);
}

/*
 * Ours, before a give: its count up, the tag on the disk fd first, then
 * the record, so a copy of it from before the give is never ours again.
 * 0, or -1 (neither changed, or the tag alone: the probe catches up).
 */
static int
hot_count_up(struct mon_disk *md, struct mon_hot *e, int fd)
{
	struct keys_hotplug	h = e->h;
	uint8_t			tag[KEYS_MEMBER_TAG_LEN];
	int			ok;

	h.gen++;
	ok = monitor_keys_hot_seal(&h, tag) == 0 &&
	    pwrite(fd, tag, sizeof(tag), 0) == (ssize_t)sizeof(tag) &&
	    fsync(fd) == 0 && monitor_keys_hot_put(md->hot_dir, &h,
	    e->made) == 0;
	explicit_bzero(tag, sizeof(tag));
	if (ok)
		e->h = h;
	explicit_bzero(&h, sizeof(h));
	return (ok ? 0 : -1);
}

/*
 * A given disk let go, the VMM done with it: ours, its crypt removed
 * (deferred, if a holder stays); not ours, its hold closed.
 */
static void
hot_let_go(struct mon_hot *e)
{
	if (e->have_dc) {
		(void)dmcrypt_close(&e->dc);
		e->have_dc = 0;
	}
	if (e->fd >= 0)
		(void)close(e->fd);
	e->fd = e->vmm = -1;
	e->who[0] = '\0';
	e->state = e->ours ? HELPER_HOT_YOURS : HELPER_HOT_OTHER;
}

/* 1 when disk name is, or holds, a backup place's dev (place, "" none). */
static int
hot_is_place(const struct mon_disk *md, const char *name)
{
	size_t	i, n = strlen(name);

	for (i = 0; i < MON_DISK_PLACES; i++)
		if (md->place[i][0] != '\0' &&
		    strncmp(md->place[i], name, n) == 0 &&
		    (md->place[i][n] == '\0' || md->place[i][n] == 'p' ||
		    (md->place[i][n] >= '0' && md->place[i][n] <= '9')))
			return (1);
	return (0);
}

/* One disk's row: its name, diskseq, use and why, and its hot-plug use. */
static void
mon_disk_row(struct mon_disk *md, const struct swmdata *sd, const char *name,
    struct helper_disk_status *s)
{
	struct helper_disk_dev	*d;
	struct mon_hot		*e;
	char			 dev[sizeof("/dev/") + NAME_MAX];

	if (s->ndevs >= HELPER_DEVS)
		return;
	d = &s->devs[s->ndevs++];
	(void)strlcpy(d->name, name, sizeof(d->name));
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	d->seq = disk_seq(NULL, dev);
	d->use = (uint32_t)swmdata_may_add(sd, name, d->why, sizeof(d->why));
	d->hot = HELPER_HOT_NO;
	if (d->use == SWMDATA_DEV_SYSTEM)
		return;
	/* A disk come in under a known name since is another disk. */
	if ((e = hot_find(md, name)) != NULL && e->seq != d->seq &&
	    e->state != HELPER_HOT_GIVEN)
		hot_free(e);
	if (hot_is_place(md, name) && (e == NULL ||
	    e->state != HELPER_HOT_GIVEN)) {
		d->hot = HELPER_HOT_BACKUPS;
		return;
	}
	if ((e = hot_find(md, name)) == NULL)
		e = hot_probe(md, name, d->seq);
	if (e == NULL)
		return;
	d->hot = e->state;
	if (e->state == HELPER_HOT_NO && !e->ours)
		(void)strlcpy(d->why, "it is an older copy of the disk",
		    sizeof(d->why));
	(void)strlcpy(d->who, e->who, sizeof(d->who));
}

void
mon_disk_status(struct mon_disk *md, const struct swmdata *sd,
    const char *part, struct helper_disk_status *s)
{
	char		 own[PATH_MAX], cand[SWMDATA_SCAN_MAX][NAME_MAX + 1];
	const char	*base, *p;
	size_t		 i, k, n;

	/* The backup places' disks, F11's: never given, never erased. */
	memset(md->place, 0, sizeof(md->place));
	for (i = 0, k = 0; i < s->n && i < HELPER_DISK_SESSIONS &&
	    k + 1 < MON_DISK_PLACES; i++)
		(void)strlcpy(md->place[k++], s->s[i].place.dev,
		    sizeof(md->place[0]));
	(void)strlcpy(md->place[k], s->share_place.dev, sizeof(md->place[0]));
	s->ndevs = 0;
	base = (p = strrchr(part, '/')) != NULL ? p + 1 : part;
	/* The partition's disk: the last part of its directory. */
	if (part[0] != '\0' && sys_disk_of("/sys/class/block", base,
	    own) == 0 && (p = strrchr(own, '/')) != NULL)
		mon_disk_row(md, sd, p + 1, s);
	n = part[0] != '\0' ? swmdata_disks(part, cand, SWMDATA_SCAN_MAX) : 0;
	for (i = 0; i < n; i++)
		mon_disk_row(md, sd, cand[i], s);
	/* A disk gone is forgotten; a given one waits for its uevent. */
	for (k = 0; k < HELPER_DEVS; k++) {
		if (md->hot[k].name[0] == '\0' ||
		    md->hot[k].state == HELPER_HOT_GIVEN)
			continue;
		for (i = 0; i < n && strcmp(cand[i], md->hot[k].name) != 0;
		    i++)
			;
		if (i == n)
			hot_free(&md->hot[k]);
	}
	s->add = md->st;
}


const char *
mon_disk_add(struct mon_disk *md, const struct swmdata *sd, const char *name,
    uint64_t seq, uint32_t kind)
{
	static char	 why[HELPER_ADD_WHY];
	char		 dev[sizeof("/dev/") + HELPER_DEV_NAME], dir[PATH_MAX];
	char		 model[KEYS_MEMBER_MODEL_LEN];
	char		 serial[KEYS_MEMBER_SERIAL_LEN];
	char		 words[HELPER_ADD_WHY];
	uint8_t		 tag[KEYS_MEMBER_TAG_LEN];
	struct mon_hot	*e;
	int		 pp[2], fd, rc;
	pid_t		 pid;

	if (md->pid != -1)
		return ("an add is under way");
	if (kind == HELPER_ADD_HOT) {
		if (swmdata_may_add(sd, name, why, sizeof(why)) ==
		    SWMDATA_DEV_SYSTEM || (e = hot_find(md, name)) == NULL ||
		    e->seq != seq || e->state != HELPER_HOT_OTHER ||
		    hot_is_place(md, name))
			return ("it is in use, or not the disk shown");
		(void)snprintf(dir, sizeof(dir), "/sys/block/%s", name);
		if (sys_num(dir, "size", 0) < HOT_MIN_SECTORS)
			return ("smaller than 300 megabytes");
	} else if (swmdata_may_add(sd, name, why, sizeof(why)) !=
	    SWMDATA_DEV_NEW)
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
	why[0] = '\0';
	if (kind == HELPER_ADD_HOT) {
		memset(&md->h, 0, sizeof(md->h));
		if (getrandom(md->h.id, sizeof(md->h.id), 0) !=
		    (ssize_t)sizeof(md->h.id) ||
		    monitor_keys_hot_seal(&md->h, tag) != 0)
			(void)strlcpy(why, "the key is not here",
			    sizeof(why));
	} else
		(void)swmdata_add_seal(sd, fd, model, serial, tag, why,
		    sizeof(why));
	if (why[0] != '\0') {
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
		rc = swmdata_add_erase(CHILD_DISK, tag, kind != HELPER_ADD_HOT,
		    words, sizeof(words));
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
	md->st.kind = kind;
	md->seq = seq;
	(void)strlcpy(md->st.name, name, sizeof(md->st.name));
	warnx("monitor: disk %s: being %s (%s)", name, kind == HELPER_ADD_HOT ?
	    "made a hot-plug disk" : "added", model);
	return (NULL);
}

int
mon_disk_reaped(struct mon_disk *md, struct swmdata *sd, const char *mnt,
    pid_t pid, int status)
{
	struct mon_hot	*e;
	uint64_t	 was = sd->sectors;
	ssize_t		 n;
	int		 rc, hot = md->st.kind == HELPER_ADD_HOT;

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
	} else if (hot) {
		/*
		 * The record its count's commit: none, no tag either.  Its
		 * file system is due: the guest makes it at its first give.
		 */
		rc = monitor_keys_hot_put(md->hot_dir, &md->h, 0);
		if (rc != 0) {
			(void)strlcpy(md->st.why, "it was not recorded",
			    sizeof(md->st.why));
			swmdata_add_undo(md->disk);
		} else if ((e = hot_find(md, md->st.name)) != NULL &&
		    e->seq == md->seq) {
			e->ours = 1;
			e->made = 0;
			e->h = md->h;
			e->state = HELPER_HOT_YOURS;
		}
	} else
		rc = swmdata_add_join(sd, mnt, md->disk, md->st.why,
		    sizeof(md->st.why));
	explicit_bzero(&md->h, sizeof(md->h));
	/* Joined, swmdata holds the disk; refused or hot-plug, let go. */
	if (rc < 0 || hot)
		(void)close(md->disk);
	md->disk = -1;
	md->st.state = rc < 0 ? HELPER_ADD_REFUSED : HELPER_ADD_DONE;
	md->st.sectors = rc < 0 || hot ? 0 : sd->sectors - was;
	warnx("monitor: disk %s: %s%s%s", md->st.name, rc < 0 ? "not done" :
	    hot ? "made a hot-plug disk" : "added",
	    md->st.why[0] != '\0' ? ": " : "", md->st.why);
	return (1);
}

/*
 * The guest's QZ_TOOK (QZ_TOOK_NONE .. QZ_TOOK_RAW, then no answer): the
 * log's words, and F6's (NULL: the session has it).
 */
static const struct {
	const char	*log;
	const char	*why;
} hot_took[] = {
	{ "not mounted there", "it is given, but it did not mount there" },
	{ "mounted there", NULL },
	{ "a raw disk there", NULL },
	{ "no word from it", "it is given; the session did not say it is "
	    "ready" },
};
#define HOT_TOOK_NO_WORD	3

const char *
mon_disk_give(struct mon_disk *md, const char *name, uint64_t seq,
    const char *who, int vmm, int qz)
{
	struct mon_hot	*e;
	char		 dev[sizeof("/dev/") + HELPER_DEV_NAME];
	char		 node[PATH_MAX];
	uint8_t		 key[KEYS_DATA_KEY_LEN];
	int		 fd, give, rc, kind, took;

	if ((e = hot_find(md, name)) == NULL || e->seq != seq ||
	    (e->state != HELPER_HOT_OTHER && e->state != HELPER_HOT_YOURS &&
	    e->state != HELPER_HOT_SAFE) || md->pid != -1 ||
	    hot_is_place(md, name))
		return ("it is in use, or not the disk shown");
	if (vmm < 0 || qz < 0)
		return ("that session takes no disk");
	/* One slot a session: its disk not let go to ask for another. */
	if (mon_disk_given(md, who))
		return ("that session has a disk already");
	/*
	 * Its slot free in the guest first: a mount left by a pulled disk
	 * there would write to the next one.
	 */
	if ((rc = qz_ask(qz, QZ_LETGO, 0, QZ_LET, QZ_WAIT_MS)) < 0)
		return ("the session did not answer");
	if (rc == 0)
		return ("the session still uses its last disk");
	(void)snprintf(dev, sizeof(dev), "/dev/%s", name);
	if (!e->ours) {
		/* Not ours: whole, exclusive, written through. */
		if ((fd = disk_claim(dev, seq, DISK_CLAIM_GIVE)) < 0)
			return ("it is in use, or not the disk shown");
		give = fd;
	} else {
		if ((fd = disk_claim(dev, seq, DISK_CLAIM_RW)) < 0)
			return ("it is in use, or not the disk shown");
		if (snprintf(node, sizeof(node), "%s/@%s", md->node_dir,
		    name) >= (int)sizeof(node) ||
		    monitor_keys_hot_key(e->h.id, key) != 0) {
			explicit_bzero(key, sizeof(key));
			(void)close(fd);
			return ("the key is not here");
		}
		if (hot_count_up(md, e, fd) != 0) {
			explicit_bzero(key, sizeof(key));
			(void)close(fd);
			return ("its count was not written");
		}
		/* dmcrypt_open owns fd: kept as dc.img_fd, or closed. */
		rc = dmcrypt_open(fd, key, sizeof(key),
		    KEYS_MEMBER_TAG_LEN / 512, node, NULL, &e->dc);
		explicit_bzero(key, sizeof(key));
		if (rc != 0)
			return ("its crypt did not open");
		e->have_dc = 1;
		fd = -1;
		if ((give = open(e->dc.node, O_RDWR | O_DSYNC | O_CLOEXEC |
		    O_NOFOLLOW)) < 0) {
			hot_let_go(e);
			return ("its crypt did not open");
		}
	}
	e->fd = fd;
	rc = hot_ask(vmm, HOT_GIVE, give, 1);
	if (e->have_dc)
		(void)close(give);	/* the VMM has its own, or none */
	if (rc > 0) {
		hot_let_go(e);
		return (rc == EBUSY ? "that session has a disk already" :
		    "that session did not take it");
	}
	/* No answer: it may have it; its eject or its end lets it go. */
	e->vmm = vmm;
	(void)strlcpy(e->who, who, sizeof(e->who));
	e->state = HELPER_HOT_GIVEN;
	if (rc < 0) {
		warnx("monitor: disk %s: given to %s, no answer", name, who);
		return ("that session did not answer");
	}
	/* Its PID 1 mounts it; ours made new is made its file system. */
	kind = !e->ours ? QZ_DISK_FOREIGN : e->made ? QZ_DISK_OURS :
	    QZ_DISK_FRESH;
	took = qz_ask(qz, QZ_TAKE, (uint8_t)kind, QZ_TOOK, QZ_TAKE_MS);
	if (kind == QZ_DISK_FRESH && took == QZ_TOOK_MOUNTED &&
	    monitor_keys_hot_put(md->hot_dir, &e->h, 1) == 0)
		e->made = 1;
	if (took < QZ_TOOK_NONE || took > QZ_TOOK_RAW)
		took = HOT_TOOK_NO_WORD;
	warnx("monitor: disk %s: given to %s%s, %s", name, who, e->ours ? "" :
	    " as it is", hot_took[took].log);
	return (hot_took[took].why);
}

const char *
mon_disk_eject(struct mon_disk *md, const char *name, uint64_t seq,
    const char *who, int qz)
{
	struct mon_hot	*e;
	int		 rc;

	if ((e = hot_find(md, name)) == NULL || e->seq != seq)
		return ("not the disk shown");
	if (e->state == HELPER_HOT_GIVEN && strcmp(e->who, who) != 0)
		return ("another session has it");
	rc = 0;
	if (e->state == HELPER_HOT_GIVEN) {
		if (qz < 0 || (rc = qz_ask(qz, QZ_LETGO, 0, QZ_LET,
		    QZ_WAIT_MS)) < 0)
			return ("the session did not answer");
		if (rc == 0)
			return ("it is in use in the session: close what "
			    "uses it there first");
		if ((rc = hot_ask(e->vmm, HOT_EMPTY, -1, 1)) < 0)
			return ("the session did not let it go");
		hot_let_go(e);
	}
	e->state = HELPER_HOT_SAFE;
	warnx("monitor: disk %s: safe to remove%s", name, rc != 0 ?
	    ", its last writes failed" : "");
	return (rc != 0 ? "it is out, but its last writes failed" : NULL);
}

void
mon_disk_gone(struct mon_disk *md, const char *who)
{
	size_t	i;

	for (i = 0; i < HELPER_DEVS; i++)
		if (md->hot[i].state == HELPER_HOT_GIVEN &&
		    strcmp(md->hot[i].who, who) == 0) {
			warnx("monitor: disk %s: %s ended, the disk let go",
			    md->hot[i].name, who);
			hot_let_go(&md->hot[i]);
		}
}

int
mon_disk_given(const struct mon_disk *md, const char *who)
{
	size_t	i;

	for (i = 0; i < HELPER_DEVS; i++)
		if (md->hot[i].state == HELPER_HOT_GIVEN &&
		    strcmp(md->hot[i].who, who) == 0)
			return (1);
	return (0);
}

int
mon_disk_uevent(struct mon_disk *md, const char *buf, size_t n, char *name,
    char *who)
{
	struct mon_hot	*e;
	const char	*dn;
	int		 given;

	/* Gone, or its medium changed (a card reader's): either a pull. */
	if ((strncmp(buf, "remove@", 7) != 0 && (strncmp(buf, "change@", 7) !=
	    0 || strcmp(sys_uevent_field(buf, n, "DISK_MEDIA_CHANGE"),
	    "1") != 0)) ||
	    strcmp(sys_uevent_field(buf, n, "SUBSYSTEM"), "block") != 0 ||
	    strcmp(sys_uevent_field(buf, n, "DEVTYPE"), "disk") != 0 ||
	    (dn = sys_uevent_field(buf, n, "DEVNAME"))[0] == '\0' ||
	    (e = hot_find(md, dn)) == NULL)
		return (0);
	if ((given = e->state == HELPER_HOT_GIVEN)) {
		(void)strlcpy(name, e->name, HELPER_DEV_NAME);
		(void)strlcpy(who, e->who, SESSION_NAME_MAX);
		/* Nothing to flush to: its answer not waited for. */
		(void)hot_ask(e->vmm, HOT_EMPTY, -1, 0);
		hot_let_go(e);
		warnx("monitor: disk %s: pulled while %s had it", name, who);
	}
	hot_free(e);
	return (given);
}
