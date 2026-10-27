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

/* The monitor's hand-off of a held GPU, for its scrub.  See mon_scrub.h. */

#define _GNU_SOURCE	/* dup3 */

#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/sysfs.h"

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"
#include "vmm/vmm_exit.h"

/* A child's answer: HAND_* bits, and its writes in words. */
struct hand_ans {
	int32_t	code;
	char	text[MON_SCRUB_TEXT];
};
#define HAND_FAIL	0x1	/* the take: not bound, or not opened */
#define HAND_RESET	0x1	/* the hold: a reset failed */
#define HAND_LEFT	0x2	/* the hold: a function not held, twice */
#define HAND_BUSY	0x4	/* the hold: the group's open said EBUSY */
/* A child's answer end, past stdio; every descriptor above it closed. */
#define HAND_FD		3

static uint64_t
real_now(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static int
real_rnd(void *buf, size_t n)
{
	ssize_t	r;

	while ((r = getrandom(buf, n, 0)) == -1 && errno == EINTR)
		continue;
	return (r == (ssize_t)n ? 0 : -1);
}

/* One sysfs file under sysroot written whole: 0, or -1. */
static int
real_write(const char *sysroot, const char *rel, const char *val)
{
	char	path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", sysroot, rel) >=
	    (int)sizeof(path))
		return (-1);
	return (sys_put(path, val));
}

static uint64_t
now_ms(const struct mon_scrub *s)
{
	return (s->ops->now != NULL ? s->ops->now() : real_now());
}

static void	say(const struct mon_scrub *, const char *, ...)
		    __attribute__((__format__(__printf__, 2, 3)));
static void	text_add(char *, size_t, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

/* A "gpu:" line about the scrub of the job's GPU. */
static void
say(const struct mon_scrub *s, const char *fmt, ...)
{
	char	line[1536];
	va_list	ap;
	int	n;

	n = snprintf(line, sizeof(line), "gpu: %s scrub: ", s->job.fn[0]);
	va_start(ap, fmt);
	if (n > 0 && (size_t)n < sizeof(line))
		(void)vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (s->ops->say != NULL)
		s->ops->say(line);
}

/* fmt appended to text, "; " between, cut at its end. */
static void
text_add(char *text, size_t len, const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(text);

	if (n != 0 && n + 2 < len) {
		(void)strlcpy(text + n, "; ", len - n);
		n += 2;
	}
	va_start(ap, fmt);
	if (n < len)
		(void)vsnprintf(text + n, len - n, fmt, ap);
	va_end(ap);
}

/* ------------------------------------------------------------------ */
/* The children: every sysfs write of the hand-off, as root           */
/* ------------------------------------------------------------------ */

/* rel, under the sysroot, written val, timed, said in text: 0, or -1. */
static int
hand_write(const struct mon_scrub *s, char *text, const char *rel,
    const char *val)
{
	uint64_t	t0 = now_ms(s);
	int		rc, saved;

	rc = s->ops->write != NULL ? s->ops->write(s->sysroot, rel, val) :
	    real_write(s->sysroot, rel, val);
	saved = errno;
	text_add(text, MON_SCRUB_TEXT, "%s %s %s %llu ms", rel,
	    rc == 0 ? "<-" : "REFUSED", val,
	    (unsigned long long)(now_ms(s) - t0));
	errno = saved;
	return (rc);
}

/* The answer, with fds (n of them, -1 for none) by SCM_RIGHTS. */
static void
hand_send(int ch, const struct hand_ans *a, const int *fds, size_t n)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(2 * sizeof(int))];
	}		 u;

	memset(&msg, 0, sizeof(msg));
	memset(&u, 0, sizeof(u));
	iov.iov_base = (void *)a;
	iov.iov_len = sizeof(*a);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (n > 0) {
		msg.msg_control = u.buf;
		msg.msg_controllen = CMSG_SPACE(n * sizeof(int));
		cm = CMSG_FIRSTHDR(&msg);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(n * sizeof(int));
		memcpy(CMSG_DATA(cm), fds, n * sizeof(int));
	}
	while (sendmsg(ch, &msg, MSG_NOSIGNAL) == -1 && errno == EINTR)
		continue;
}

/*
 * The take: check 5's word into each reset_method when it passed by FLR
 * (doc/design-vm-vfio.md), then each function's override
 * vfio-pci, its unbind from pci-stub, its bind, each read back; then the
 * container and the group opened, and both sent back.
 */
static void
take_child(const struct mon_scrub *s, int ch)
{
	struct hand_ans	 a;
	char		 rel[PATH_MAX], dir[PATH_MAX], v[128];
	char		 drv[NAME_MAX + 1];
	char		*w, *sv;
	const char	*word;
	int		 fds[2] = { -1, -1 };
	size_t		 i;

	memset(&a, 0, sizeof(a));
	a.code = HAND_FAIL;
	for (i = 0; s->job.flr && i < s->job.nfn; i++) {
		word = NULL;
		(void)snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s",
		    s->sysroot, s->job.fn[i]);
		if (sys_line(dir, "reset_method", v, sizeof(v)) == 0)
			for (w = strtok_r(v, " ", &sv); w != NULL;
			    w = strtok_r(NULL, " ", &sv))
				if (strcmp(w, "flr") == 0 ||
				    (word == NULL && strcmp(w, "af_flr") == 0))
					word = strcmp(w, "flr") == 0 ? "flr" :
					    "af_flr";
		(void)snprintf(rel, sizeof(rel),
		    "bus/pci/devices/%s/reset_method", s->job.fn[i]);
		if (word == NULL) {
			text_add(a.text, sizeof(a.text), "%s: no flr", rel);
			goto out;
		}
		if (hand_write(s, a.text, rel, word) != 0)
			goto out;
	}
	for (i = 0; i < s->job.nfn; i++) {
		(void)snprintf(rel, sizeof(rel),
		    "bus/pci/devices/%s/driver_override", s->job.fn[i]);
		if (hand_write(s, a.text, rel, "vfio-pci") != 0)
			goto out;
		gpu_driver(s->sysroot, s->job.fn[i], drv, sizeof(drv));
		if (drv[0] != '\0' && strcmp(drv, "vfio-pci") != 0) {
			(void)snprintf(rel, sizeof(rel),
			    "bus/pci/drivers/%s/unbind", drv);
			if (hand_write(s, a.text, rel, s->job.fn[i]) != 0)
				goto out;
		}
		gpu_driver(s->sysroot, s->job.fn[i], drv, sizeof(drv));
		if (drv[0] == '\0' && hand_write(s, a.text,
		    "bus/pci/drivers/vfio-pci/bind", s->job.fn[i]) != 0)
			goto out;
		gpu_driver(s->sysroot, s->job.fn[i], drv, sizeof(drv));
		if (strcmp(drv, "vfio-pci") != 0) {
			text_add(a.text, sizeof(a.text), "%s: on '%s', not "
			    "vfio-pci", s->job.fn[i], drv);
			goto out;
		}
	}
	(void)snprintf(rel, sizeof(rel), "%s/vfio/vfio", s->dev);
	if ((fds[0] = open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY)) == -1) {
		text_add(a.text, sizeof(a.text), "%s: %s", rel,
		    strerror(errno));
		goto out;
	}
	(void)snprintf(rel, sizeof(rel), "%s/vfio/%d", s->dev, s->job.group);
	if ((fds[1] = open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY)) == -1) {
		text_add(a.text, sizeof(a.text), "%s: %s", rel,
		    strerror(errno));
		goto out;
	}
	a.code = 0;
	hand_send(ch, &a, fds, 2);
	_exit(0);
out:
	hand_send(ch, &a, NULL, 0);
	_exit(1);
}

/*
 * The reset after (doc/design-gpu-handoff.md, "The reset after stop and
 * the hold"): 1 into each function's reset when check 5 passed by FLR;
 * then 1 into the bridge's reset_subordinate when the probe found the
 * card alone on its bus, and always without FLR, its EAGAIN (the
 * kernel's trylock) tried again HAND_EAGAIN_TRIES times.  0, or -1.
 */
static int
hold_reset(const struct mon_scrub *s, char *text)
{
	struct timespec	ts;
	char		rel[PATH_MAX];
	size_t		i;
	int		rc = 0, n;

	for (i = 0; s->job.flr && i < s->job.nfn; i++) {
		(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/reset",
		    s->job.fn[i]);
		if (hand_write(s, text, rel, "1") != 0)
			rc = -1;
	}
	if (s->job.flr && (!s->job.alone || s->job.bridge[0] == '\0'))
		return (rc);
	if (s->job.bridge[0] == '\0') {
		text_add(text, MON_SCRUB_TEXT, "no reset: no FLR, no bridge");
		return (-1);
	}
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/reset_subordinate",
	    s->job.bridge);
	for (n = 1; hand_write(s, text, rel, "1") != 0; n++) {
		if (errno != EAGAIN || n == HAND_EAGAIN_TRIES)
			return (-1);
		ts.tv_sec = 0;
		ts.tv_nsec = HAND_EAGAIN_MS * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			continue;
	}
	return (rc);
}

/* The Device Status register's error bits: CED, NFED, FED, URD. */
#define DEVSTA_ERRS	0x000f

/*
 * Function addr's error bits, from its PCI Express capability's Device
 * Status in its config space through sysfs: said, and cleared by
 * writing them back (they are write-1-to-clear).  AER is off; these
 * are plain registers.
 */
static void
hold_errs(const struct mon_scrub *s, char *text, const char *addr)
{
	char		path[PATH_MAX];
	uint8_t		cfg[256], b[2];
	unsigned int	p, hops;
	uint16_t	e;
	int		fd;

	if (addr[0] == '\0')
		return;
	if (snprintf(path, sizeof(path), "%s/bus/pci/devices/%s/config",
	    s->sysroot, addr) >= (int)sizeof(path) ||
	    (fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY)) == -1) {
		text_add(text, MON_SCRUB_TEXT, "%s: errors not read", addr);
		return;
	}
	p = 0;
	if (pread(fd, cfg, sizeof(cfg), 0) == (ssize_t)sizeof(cfg) &&
	    (cfg[0x06] & 0x10) != 0)
		for (p = cfg[0x34] & 0xfc, hops = 0; p >= 0x40 && hops < 48;
		    p = cfg[p + 1] & 0xfc, hops++)
			if (cfg[p] == 0x10)
				break;
	if (p < 0x40 || p > 0xff - 0x0b || cfg[p] != 0x10) {
		text_add(text, MON_SCRUB_TEXT, "%s: no PCI Express "
		    "capability", addr);
		(void)close(fd);
		return;
	}
	e = (uint16_t)(cfg[p + 0x0a] | cfg[p + 0x0b] << 8) & DEVSTA_ERRS;
	b[0] = (uint8_t)e;
	b[1] = 0;
	if (e == 0)
		text_add(text, MON_SCRUB_TEXT, "%s errors 0", addr);
	else
		text_add(text, MON_SCRUB_TEXT, "%s errors %#x %s", addr, e,
		    pwrite(fd, b, sizeof(b), p + 0x0a) == (ssize_t)sizeof(b) ?
		    "cleared" : "NOT cleared");
	(void)close(fd);
}

/* Function addr held now: override pci-stub, no driver but pci-stub. */
static int
hand_held(const struct mon_scrub *s, const char *addr)
{
	struct gpu_fn	f;

	memset(&f, 0, sizeof(f));
	(void)strlcpy(f.addr, addr, sizeof(f.addr));
	gpu_driver(s->sysroot, addr, f.drv, sizeof(f.drv));
	return (gpu_is_held(s->sysroot, &f));
}

/*
 * Each function held again: its override pci-stub while vfio-pci has
 * it, then its unbind, each read back (device_gpu_hold's order).  The
 * functions not held, counted.
 */
static int
hold_fns(const struct mon_scrub *s, char *text)
{
	char	rel[PATH_MAX], drv[NAME_MAX + 1];
	size_t	i;
	int	bad = 0;

	for (i = 0; i < s->job.nfn; i++) {
		(void)snprintf(rel, sizeof(rel),
		    "bus/pci/devices/%s/driver_override", s->job.fn[i]);
		(void)hand_write(s, text, rel, "pci-stub");
		gpu_driver(s->sysroot, s->job.fn[i], drv, sizeof(drv));
		if (drv[0] != '\0' && strcmp(drv, "pci-stub") != 0) {
			(void)snprintf(rel, sizeof(rel),
			    "bus/pci/drivers/%s/unbind", drv);
			(void)hand_write(s, text, rel, s->job.fn[i]);
		}
		if (!hand_held(s, s->job.fn[i])) {
			text_add(text, MON_SCRUB_TEXT, "%s: not held",
			    s->job.fn[i]);
			bad++;
		}
	}
	return (bad);
}

/*
 * The hold: no descriptor left, the reset, the error bits, the hold; once
 * more, reset and hold, if not held.  A descriptor that lives (the
 * group's open says EBUSY) stops it before any reset or unbind, which
 * would hang in the kernel: the card stays on vfio-pci.
 */
static void
hold_child(const struct mon_scrub *s, int ch)
{
	struct hand_ans	a;
	char		rel[PATH_MAX];
	int		fd;

	memset(&a, 0, sizeof(a));
	(void)snprintf(rel, sizeof(rel), "%s/vfio/%d", s->dev, s->job.group);
	fd = s->ops->open != NULL ? s->ops->open(rel, O_RDWR | O_CLOEXEC) :
	    open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY);
	if (fd == -1 && errno == EBUSY) {
		text_add(a.text, sizeof(a.text), "%s: busy: a descriptor "
		    "lives", rel);
		a.code |= HAND_BUSY;
		hand_send(ch, &a, NULL, 0);
		_exit(0);
	}
	if (fd >= 0)
		(void)close(fd);
	if (hold_reset(s, a.text) != 0)
		a.code |= HAND_RESET;
	hold_errs(s, a.text, s->job.fn[0]);
	hold_errs(s, a.text, s->job.root);
	if (hold_fns(s, a.text) != 0) {
		text_add(a.text, sizeof(a.text), "again");
		if (hold_reset(s, a.text) != 0)
			a.code |= HAND_RESET;
		if (hold_fns(s, a.text) != 0)
			a.code |= HAND_LEFT;
	}
	hand_send(ch, &a, NULL, 0);
	_exit(0);
}

/* The probe, on the take's container and group (mon_probe.c). */
static void
probe_child(const struct mon_scrub *s, int ch)
{
	struct mon_probe_ans	a;

	mon_probe_run(s->sysroot, (const char (*)[MON_PROBE_ADDR])s->job.fn,
	    s->job.nfn,
	    s->job.group, s->job.flr, HAND_FD + 1, HAND_FD + 2, s->ops->vfio,
	    &a);
	while (send(ch, &a, sizeof(a), MSG_NOSIGNAL) == -1 && errno == EINTR)
		continue;
	_exit(0);
}

/* ------------------------------------------------------------------ */
/* The monitor's side                                                 */
/* ------------------------------------------------------------------ */

/* SIGKILL to a pid of the hand-off's own, never to one not there. */
static void
hand_kill(const struct mon_scrub *s, pid_t pid)
{
	if (pid <= 0)
		return;
	(void)(s->ops->kill != NULL ? s->ops->kill(pid, SIGKILL) :
	    kill(pid, SIGKILL));
}

void
mon_scrub_init(struct mon_scrub *s, const struct mon_scrub_ops *ops,
    const char *sysroot, const char *dev, const char *vmm)
{
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->sysroot = sysroot;
	s->dev = dev;
	s->vmm = vmm;
	s->phase = MON_SCRUB_IDLE;
	s->child = s->vmm_pid = -1;
	s->ch = s->bus = -1;
	s->vfio[0] = s->vfio[1] = -1;
}

int
mon_scrub_hand_ok(uint8_t state, int guest)
{
	return (guest ? state == GPU_HAND_READY : state == GPU_HAND_CHECK ||
	    state == GPU_HAND_CLEAN);
}

int
mon_scrub_cycles(const struct gpu_box *box, size_t g)
{
	const struct gpu_one	*o = &box->g[g];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];

	return (box->box == GPU_BOX_READ && (int)o->fi != box->disp &&
	    box->fn[o->fi].held && o->first == 0 && o->fails == 0 &&
	    o->boot_fails == 0 && r != NULL && r->state == GPU_ALLOWED);
}

int
mon_scrub_pick(const struct gpu_box *box)
{
	size_t	g;

	if (box->box != GPU_BOX_READ)
		return (-1);
	/* A guest's end first: its card is on vfio-pci until the hold. */
	for (g = 0; g < box->ng; g++)
		if (box->g[g].hand == GPU_HAND_ENDED)
			return ((int)g);
	for (g = 0; g < box->ng; g++)
		if (mon_scrub_cycles(box, g) &&
		    mon_scrub_hand_ok(box->g[g].hand, 0))
			return ((int)g);
	return (-1);
}

int
mon_scrub_job_of(const struct gpu_box *box, size_t g, struct mon_scrub_job *job)
{
	const struct gpu_one	*o = &box->g[g];
	const struct gpu_fn	*gf = &box->fn[o->fi];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];
	size_t			 j;

	memset(job, 0, sizeof(*job));
	if (gf->group < 0 || r == NULL)
		return (-1);
	(void)strlcpy(job->fn[job->nfn++], gf->addr, MON_SCRUB_ADDR);
	for (j = 0; j < box->n; j++) {
		if (j == o->fi || !box->fn[j].held || !gpu_of_card(box, g, j))
			continue;
		if (job->nfn == MON_SCRUB_FNS)
			return (-1);
		(void)strlcpy(job->fn[job->nfn++], box->fn[j].addr,
		    MON_SCRUB_ADDR);
	}
	job->group = gf->group;
	(void)strlcpy(job->id.addr, gf->addr, sizeof(job->id.addr));
	job->id.vendor = gf->vendor;
	job->id.device = gf->device;
	/* Check 5 passed, not unproven: every function has FLR. */
	job->flr = !(o->unproven & (1U << GPU_GATE_RESET));
	if (gf->parent >= 0)
		(void)strlcpy(job->bridge, box->fn[gf->parent].addr,
		    sizeof(job->bridge));
	/* The root port: the last bridge of the facts, read at boot. */
	if (o->facts.nbr > 0)
		(void)strlcpy(job->root, o->facts.br[o->facts.nbr - 1].addr,
		    sizeof(job->root));
	job->alone = o->alone;
	/* The BAR its backend reaches VRAM through, as the row says. */
	job->win = r->scrub_win;
	job->row.size = r->scrub_size;
	job->row.left = r->scrub_left;
	job->row.regs = r->scrub_regs;
	return (0);
}

/* The window BAR's length, from the GPU's resource file: 0 unread. */
static uint64_t
bar_len(const struct mon_scrub *s)
{
	char			 path[PATH_MAX], line[128];
	unsigned long long	 lo, hi, fl;
	FILE			*f;
	int			 i;

	if (snprintf(path, sizeof(path), "%s/bus/pci/devices/%s/resource",
	    s->sysroot, s->job.fn[0]) >= (int)sizeof(path) ||
	    (f = fopen(path, "re")) == NULL)
		return (0);
	for (i = 0; i <= s->job.win; i++)
		if (fgets(line, sizeof(line), f) == NULL) {
			(void)fclose(f);
			return (0);
		}
	(void)fclose(f);
	if (sscanf(line, "%llx %llx %llx", &lo, &hi, &fl) != 3 || hi <= lo)
		return (0);
	return ((uint64_t)(hi - lo + 1));
}

/*
 * A child forked for the hand-off, fn its work, its answer's end kept,
 * and with vfio the take's container and group, at HAND_FD + 1 and + 2:
 * 0, or -1 (nothing forked).
 */
static int
hand_fork(struct mon_scrub *s, void (*fn)(const struct mon_scrub *, int),
    int vfio)
{
	int	sv[2], fd, c, g;
	pid_t	pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	pid = s->ops->fork != NULL ? s->ops->fork() : fork();
	if (pid == -1) {
		fd = errno;
		(void)close(sv[0]);
		(void)close(sv[1]);
		errno = fd;
		return (-1);
	}
	if (pid == 0) {
		/*
		 * Its answer's end alone, before any other code: none of the
		 * monitor's descriptors (doc/design-dom0-priority.md, Rule 3).
		 */
		if ((fd = fcntl(sv[1], F_DUPFD_CLOEXEC, 10)) < 0 ||
		    (vfio && ((c = fcntl(s->vfio[0], F_DUPFD_CLOEXEC,
		    10)) < 0 || (g = fcntl(s->vfio[1], F_DUPFD_CLOEXEC,
		    10)) < 0 || dup3(c, HAND_FD + 1, O_CLOEXEC) !=
		    HAND_FD + 1 || dup3(g, HAND_FD + 2, O_CLOEXEC) !=
		    HAND_FD + 2)) || dup3(fd, HAND_FD, O_CLOEXEC) != HAND_FD)
			_exit(1);	/* no answer: the parent sees the end */
		closefrom(vfio ? HAND_FD + 3 : HAND_FD + 1);
		fn(s, HAND_FD);
		_exit(1);
	}
	(void)close(sv[1]);
	s->child = pid;
	s->ch = sv[0];
	s->by = now_ms(s) + SCRUB_HAND_MS;
	return (0);
}

/* A child's answer off its end, its fds into fds (n of them): 0, or -1. */
static int
hand_recv(struct mon_scrub *s, struct hand_ans *a, int *fds, size_t n)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(4 * sizeof(int))];
	}		 u;
	int		 got[4];
	size_t		 i, k = 0, m;
	ssize_t		 r;

	for (i = 0; i < n; i++)
		fds[i] = -1;
	memset(a, 0, sizeof(*a));
	memset(&msg, 0, sizeof(msg));
	memset(&u, 0, sizeof(u));
	iov.iov_base = a;
	iov.iov_len = sizeof(*a);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);
	while ((r = recvmsg(s->ch, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) ==
	    -1 && errno == EINTR)
		continue;
	(void)close(s->ch);
	s->ch = -1;
	for (cm = CMSG_FIRSTHDR(&msg); r > 0 && cm != NULL;
	    cm = CMSG_NXTHDR(&msg, cm)) {
		if (cm->cmsg_level != SOL_SOCKET ||
		    cm->cmsg_type != SCM_RIGHTS)
			continue;
		m = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		memcpy(got, CMSG_DATA(cm), m * sizeof(int));
		for (i = 0; i < m; i++)
			if (k < n)
				fds[k++] = got[i];
			else
				(void)close(got[i]);
	}
	a->text[sizeof(a->text) - 1] = '\0';
	if (r != (ssize_t)sizeof(*a) || (msg.msg_flags & (MSG_TRUNC |
	    MSG_CTRUNC)) != 0 || k != n) {
		for (i = 0; i < k; i++)
			(void)close(fds[i]);
		for (i = 0; i < n; i++)
			fds[i] = -1;
		if (r != (ssize_t)sizeof(*a))
			(void)strlcpy(a->text, "no answer", sizeof(a->text));
		return (-1);
	}
	return (0);
}

static void	hold_start(struct mon_scrub *);
static void	reap_wait(struct mon_scrub *, int, uint64_t);

/* The run's end: its state, its line, its alert once; idle. */
static void
finish(struct mon_scrub *s, int why)
{
	struct gpu_one			*o = s->o;
	const struct scrub_report	*r = &s->rx.report;
	char				 seed[2 * SCRUB_SEED_LEN + 1];
	uint16_t			 refused = 0;
	size_t				 i;

	if (why == SCRUB_W_CLEAN)
		why = s->force != SCRUB_W_CLEAN ? s->force :
		    scrub_verdict(&s->seen);
	if (s->left)
		why = SCRUB_W_LEFT;
	o->scrub = why == SCRUB_W_CLEAN ? GPU_SCRUB_CLEAN :
	    why == SCRUB_W_LEFT ? GPU_SCRUB_LEFT : GPU_SCRUB_DIRTY;
	o->scrub_why = (uint8_t)why;
	o->scrub_guest = why == SCRUB_W_GUEST && r->reason <= SCRUB_R_LOCK_TOP ?
	    (uint8_t)r->reason : SCRUB_R_OK;
	o->scrub_ms = s->t_launch != 0 && s->t_end >= s->t_launch ?
	    (uint32_t)(s->t_end - s->t_launch) : 0;
	if (s->seen.exited) {
		(void)scrub_exit_why(s->seen.status, s->seen.sized, &refused);
		o->scrub_at.refused |= refused;
	}
	if (why == SCRUB_W_CLEAN)
		o->scrub_at.proven |= SCRUB_PROVEN;
	/* Left on vfio-pci: the gate's check 1 fails, for the boot. */
	if (why == SCRUB_W_LEFT) {
		o->boot_fails |= 1U << GPU_GATE_HELD;
		o->fails |= 1U << GPU_GATE_HELD;
		if (o->first == 0 || o->first > GPU_GATE_HELD)
			o->first = GPU_GATE_HELD;
	}
	for (i = 0; i < SCRUB_SEED_LEN; i++)
		(void)snprintf(seed + 2 * i, 3, "%02x", s->seed[i]);
	say(s, "%s; %u ms; seed %s; size %llu written %llu verified %llu "
	    "mismatched %llu first %#llx left %#llx+%#llx kind %llu, "
	    "%#llx+%#llx, %#llx+%#llx, %#llx+%#llx; regs %#llx %#llx; "
	    "locks %#x %#x %#x %#x %#x; ms write %u read %u devinit %u "
	    "tables %u region %u l2 %u; parts %u reason %u",
	    why == SCRUB_W_CLEAN ? "clean" : scrub_why_words(why, r->reason),
	    o->scrub_ms, seed, (unsigned long long)r->size,
	    (unsigned long long)r->written, (unsigned long long)r->verified,
	    (unsigned long long)r->mismatched, (unsigned long long)r->first,
	    (unsigned long long)r->left[0].off,
	    (unsigned long long)r->left[0].len,
	    (unsigned long long)r->left[0].kind,
	    (unsigned long long)r->left[1].off,
	    (unsigned long long)r->left[1].len,
	    (unsigned long long)r->left[2].off,
	    (unsigned long long)r->left[2].len,
	    (unsigned long long)r->left[3].off,
	    (unsigned long long)r->left[3].len,
	    (unsigned long long)r->regs_written,
	    (unsigned long long)r->regs_verified, r->locks[0], r->locks[1],
	    r->locks[2], r->locks[3], r->locks[4], r->ms[SCRUB_T_WRITE],
	    r->ms[SCRUB_T_READ], r->ms[SCRUB_T_DEVINIT], r->ms[SCRUB_T_TABLES],
	    r->ms[SCRUB_T_REGION_T], r->ms[SCRUB_T_L2], r->parts, r->reason);
	say(s, "the writes: %s", s->text[0] != '\0' ? s->text : "none");
	if (why != SCRUB_W_CLEAN && !o->scrub_said) {
		o->scrub_said = 1;
		if (s->ops->alert != NULL)
			s->ops->alert(ALERT_GPU_SCRUB(why), s->g);
	}
	/* The cycle: clean goes on to the second probe; else held. */
	o->hand = why == SCRUB_W_CLEAN ? GPU_HAND_CLEAN : GPU_HAND_HELD;
	o->hand_why = why == SCRUB_W_CLEAN ? GPU_HELD_NONE :
	    why == SCRUB_W_LEFT ? GPU_HELD_LEFT : GPU_HELD_NOT_CLEAN;
	explicit_bzero(s->seed, sizeof(s->seed));
	explicit_bzero(&s->rx, sizeof(s->rx));
	s->phase = MON_SCRUB_IDLE;
}

/* The take's descriptors closed: no copy of the group stays here. */
static void
vfio_close(struct mon_scrub *s)
{
	if (s->vfio[0] >= 0)
		(void)close(s->vfio[0]);
	if (s->vfio[1] >= 0)
		(void)close(s->vfio[1]);
	s->vfio[0] = s->vfio[1] = -1;
}

/* code raised for the GPU, once a boot a code of class 5 or its own. */
static void
hand_alert(struct mon_scrub *s, uint32_t code)
{
	uint16_t	bit;

	if (code == 0)
		return;
	if (ALERT_CLASS(code) == ALERT_GPU_C_HAND) {
		bit = (uint16_t)(1U << (code & 0xf));
		if (s->o->hand_said & bit)
			return;
		s->o->hand_said |= bit;
	}
	if (s->ops->alert != NULL)
		s->ops->alert(code, s->g);
}

/*
 * The cycle's end with a reason the hand-off found (s->held), after the
 * hold: held for the boot, its alert once; "left on vfio-pci" first.
 */
static void
held_end(struct mon_scrub *s)
{
	struct gpu_one	*o = s->o;
	char		 w[160];

	o->hand = GPU_HAND_HELD;
	/* No scrub ran: its state is not "scrubbing". */
	if (o->scrub == GPU_SCRUB_RUNNING)
		o->scrub = GPU_SCRUB_NOT;
	if (s->left) {
		o->hand_why = GPU_HELD_LEFT;
		o->boot_fails |= 1U << GPU_GATE_HELD;
		o->fails |= 1U << GPU_GATE_HELD;
		if (o->first == 0 || o->first > GPU_GATE_HELD)
			o->first = GPU_GATE_HELD;
		hand_alert(s, ALERT_GPU_SCRUB(SCRUB_W_LEFT));
	} else {
		o->hand_why = (uint8_t)s->held;
		o->hand_check = (uint8_t)s->held_check;
		hand_alert(s, s->held_alert);
	}
	gpu_hand_line(o, w, sizeof(w));
	say(s, "%s; the writes: %s", w, s->text[0] != '\0' ? s->text :
	    "none");
	s->phase = MON_SCRUB_IDLE;
}

/* Held for why (check: the check), its alert after the hold. */
static void
held_for(struct mon_scrub *s, int why, int check, uint32_t alert)
{
	s->held = why;
	s->held_check = check;
	s->held_alert = alert;
	s->o->hand = GPU_HAND_HOLDING;
}

/* The bus closed: no more records read. */
static void
bus_close(struct mon_scrub *s)
{
	if (s->bus >= 0)
		(void)close(s->bus);
	s->bus = -1;
}

/* A record out on the bus, whole: 0, or -1. */
static int
bus_send(struct mon_scrub *s, const void *rec)
{
	ssize_t	n;

	while ((n = send(s->bus, rec, SCRUB_REC, MSG_NOSIGNAL |
	    MSG_DONTWAIT)) == -1 && errno == EINTR)
		continue;
	return (n == SCRUB_REC ? 0 : -1);
}

/* The CHALLENGE, after a REPORT: 0 sent, or -1 (none made, or lost). */
static int
challenge(struct mon_scrub *s)
{
	struct scrub_challenge	c;
	uint8_t			rnd[SCRUB_WORDS * 8];
	int			rc;

	rc = (s->ops->rnd != NULL ? s->ops->rnd(rnd, sizeof(rnd)) :
	    real_rnd(rnd, sizeof(rnd)));
	if (rc != 0 || scrub_challenge_make(&s->rx.report, rnd,
	    s->addr) != 0)
		return (-1);
	memset(&c, 0, sizeof(c));
	scrub_hdr_set(&c, SCRUB_CHALLENGE);
	memcpy(c.seed, s->seed, sizeof(c.seed));
	memcpy(c.addr, s->addr, sizeof(c.addr));
	rc = bus_send(s, &c);
	explicit_bzero(&c, sizeof(c));
	if (rc != 0)
		return (-1);
	scrub_rx_asked(&s->rx);
	return (0);
}

/*
 * The next deadline, ms from now, never past SCRUB_MAX_MS from the
 * launch: the monitor's own comes first, the VMM's -t behind it.
 */
static void
due(struct mon_scrub *s, uint64_t now, uint64_t ms)
{
	uint64_t	cap = s->t_launch + SCRUB_MAX_MS;

	s->by = now + ms < cap ? now + ms : cap;
}

/* Each whole record the reader has, taken in turn. */
static void
records(struct mon_scrub *s, uint64_t now)
{
	int		k;

	while ((k = scrub_rx_next(&s->rx)) != SCRUB_RX_MORE) {
		switch (k) {
		case SCRUB_RX_SIZE:
			s->seen.sized = 1;
			due(s, now, scrub_report_ms(s->rx.size));
			say(s, "SIZE %llu bytes, %llu ms after the launch; "
			    "the REPORT by %llu ms",
			    (unsigned long long)s->rx.size,
			    (unsigned long long)(now - s->t_launch),
			    (unsigned long long)(s->by - s->t_launch));
			break;
		case SCRUB_RX_REPORT:
			s->seen.report = scrub_report_check(&s->rx.report,
			    s->seed, s->rx.size, &s->job.row, s->bar1);
			due(s, now, SCRUB_TAIL_MS);
			/* Only a guest that says it is done waits for one. */
			if (s->rx.report.reason != SCRUB_R_OK ||
			    s->rx.report.mismatched != 0)
				say(s, "REPORT, the guest's own: %s",
				    scrub_why_words(SCRUB_W_GUEST,
				    s->rx.report.reason));
			else if (challenge(s) != 0) {
				/*
				 * The guest waits for one, with no deadline
				 * of its own: its end now, its reason the
				 * REPORT's, else "challenge" -- not a
				 * timeout it did not cause.
				 */
				s->force = s->seen.report != SCRUB_W_CLEAN ?
				    s->seen.report : SCRUB_W_CHALLENGE;
				hand_kill(s, s->vmm_pid);
				reap_wait(s, MON_SCRUB_VMM_REAP, now);
				say(s, "REPORT; no CHALLENGE could go out; the "
				    "VMM killed");
				return;
			}
			else
				say(s, "REPORT %s; the CHALLENGE sent",
				    s->seen.report == SCRUB_W_CLEAN ? "holds" :
				    scrub_why_words(s->seen.report, 0));
			break;
		case SCRUB_RX_ANSWER:
			s->seen.answered = scrub_answer_ok(&s->rx.answer,
			    s->seed, s->addr);
			due(s, now, SCRUB_TAIL_MS);
			say(s, "ANSWER, %s", s->seen.answered ? "every word "
			    "holds" : "a word does not hold");
			break;
		default:
			s->seen.malformed = 1;
			bus_close(s);
			if (s->by > now + SCRUB_TAIL_MS)
				due(s, now, SCRUB_TAIL_MS);
			say(s, "a malformed record; no more read");
			return;
		}
	}
}

/* What the bus has, read: at most a record a read, until none. */
static void
bus_read(struct mon_scrub *s, uint64_t now)
{
	uint8_t	buf[SCRUB_REC];
	ssize_t	n;
	int	i;

	for (i = 0; s->bus >= 0 && i < 8; i++) {
		while ((n = recv(s->bus, buf, sizeof(buf), MSG_DONTWAIT)) ==
		    -1 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n <= 0) {
			if (scrub_rx_eof(&s->rx) == SCRUB_RX_BAD) {
				s->seen.malformed = 1;
				say(s, "a record cut short at the end");
			}
			bus_close(s);
			return;
		}
		if (scrub_rx_put(&s->rx, buf, (size_t)n) == SCRUB_RX_BAD) {
			s->seen.malformed = 1;
			bus_close(s);
			say(s, "a malformed record; no more read");
			return;
		}
		records(s, now);
	}
}

/*
 * The take's answer: the launch on its descriptors, the monitor's
 * copies closed at once, then SEED; else the hold.
 */
static void
launch(struct mon_scrub *s, int *fds)
{
	struct scrub_seed	rec;
	char			errbuf[256];
	pid_t			pid;
	int			rc;

	s->cfg.vfio_container = fds[0];
	s->cfg.vfio_group = fds[1];
	rc = s->ops->rnd != NULL ? s->ops->rnd(s->seed, sizeof(s->seed)) :
	    real_rnd(s->seed, sizeof(s->seed));
	pid = rc == 0 ? s->ops->launch(&s->cfg) : -1;
	/* A group opens once only: no copy of it stays here. */
	s->ops->files_close(&s->cfg);
	if (pid < 0) {
		(void)snprintf(errbuf, sizeof(errbuf), "%s",
		    rc != 0 ? "no random seed" : "the launch failed");
		say(s, "%s", errbuf);
		/* A failed launch closed its pair itself: no number is ours. */
		s->cfg.bus_fd = -1;
		s->seen.exited = 1;
		s->seen.status = 1 << 8;	/* exit 1: setup */
		/* The hold once the take child is gone, as a take refused. */
		if (s->child == -1)
			hold_start(s);
		else
			s->phase = MON_SCRUB_TAKE_REAP;
		return;
	}
	s->vmm_pid = pid;
	s->bus = s->cfg.bus_fd;
	s->cfg.bus_fd = -1;
	s->t_launch = now_ms(s);
	s->by = s->t_launch + SCRUB_BOOT_MS;
	scrub_rx_init(&s->rx, s->seed);
	memset(&rec, 0, sizeof(rec));
	scrub_hdr_set(&rec, SCRUB_SEED);
	memcpy(rec.seed, s->seed, sizeof(rec.seed));
	if (s->bus < 0 || bus_send(s, &rec) != 0) {
		say(s, "launched (pid %d); the SEED did not go out",
		    (int)pid);
		bus_close(s);
	} else
		say(s, "launched (pid %d); the SEED sent; SIZE by %d ms",
		    (int)pid, SCRUB_BOOT_MS);
	explicit_bzero(&rec, sizeof(rec));
	s->phase = MON_SCRUB_RUN;
}

/* The hold child forked: the reset after, the hold. */
static void
hold_start(struct mon_scrub *s)
{
	if (hand_fork(s, hold_child, 0) != 0) {
		say(s, "no hold child: %s", strerror(errno));
		s->reset_bad = 1;
		s->seen.reset = 0;
		s->phase = MON_SCRUB_HOLD_REAP;
		s->child = -1;
		return;
	}
	s->by = now_ms(s) + HAND_HOLD_MS;
	s->phase = MON_SCRUB_HOLD;
}

/* The hold's end, the child reaped: each function read back here. */
static void
hold_done(struct mon_scrub *s)
{
	struct gpu_one	*o = s->o;
	size_t		 i;

	/* A descriptor lives: no reset ran, the card stays on vfio-pci. */
	if (s->busy) {
		o->boot_fails |= 1U << GPU_GATE_HELD;
		o->fails |= 1U << GPU_GATE_HELD;
		if (o->first == 0 || o->first > GPU_GATE_HELD)
			o->first = GPU_GATE_HELD;
		s->held = GPU_HELD_FD_LIVES;
		s->held_check = 0;
		s->held_alert = ALERT_GPU_FD_LIVES;
		held_end(s);
		return;
	}
	for (i = 0; i < s->job.nfn; i++)
		if (!hand_held(s, s->job.fn[i])) {
			say(s, "%s is not held: left on vfio-pci",
			    s->job.fn[i]);
			s->left = 1;
		}
	s->seen.reset = !s->reset_bad && !s->left;
	/* After a guest: a reset that failed holds it for the boot. */
	if (s->after && s->reset_bad && s->held == GPU_HELD_NONE) {
		s->held = GPU_HELD_RESET;
		s->held_alert = ALERT_GPU_RESET_FAILED;
	}
	if (s->held != GPU_HELD_NONE) {
		held_end(s);
		return;
	}
	if (s->after) {
		o->hand = GPU_HAND_CHECK;
		say(s, "held again after %s; the writes: %s", o->user,
		    s->text[0] != '\0' ? s->text : "none");
		s->phase = MON_SCRUB_IDLE;
		return;
	}
	finish(s, SCRUB_W_CLEAN);
}


/* A run's own state, none of the last run's: for GPU o, index g. */
static void
run_reset(struct mon_scrub *s, const struct mon_scrub_job *job,
    struct gpu_one *o, size_t g)
{
	s->job = *job;
	s->o = o;
	s->g = g;
	s->text[0] = '\0';
	s->left = s->reset_bad = 0;
	s->force = SCRUB_W_CLEAN;
	s->t_launch = s->t_end = 0;
	memset(&s->seen, 0, sizeof(s->seen));
	memset(&s->rx, 0, sizeof(s->rx));
	memset(s->seed, 0, sizeof(s->seed));
	memset(&s->probe, 0, sizeof(s->probe));
	s->seen.report = -1;
	s->held = GPU_HELD_NONE;
	s->held_check = 0;
	s->held_alert = 0;
	s->vfio[0] = s->vfio[1] = -1;
	s->after = s->busy = 0;
	s->second = o->hand == GPU_HAND_CLEAN;
	if (!s->second)
		o->scrub = GPU_SCRUB_RUNNING;
	o->hand = GPU_HAND_TAKING;
}

/*
 * The hold after a guest's end (doc/design-gpu-handoff.md, "When the VMM
 * ends"): no take, no probe; the hold child, then to check, or held for
 * the boot for the end's reason with its alert.
 */
static void
hold_after(struct mon_scrub *s, struct gpu_box *box, size_t g)
{
	struct mon_scrub_job	 job;
	struct gpu_one		*o = &box->g[g];
	uint8_t			 scrub = o->scrub;

	if (mon_scrub_job_of(box, g, &job) != 0) {
		memset(&job, 0, sizeof(job));
		(void)strlcpy(job.fn[0], box->fn[o->fi].addr,
		    sizeof(job.fn[0]));
		job.group = box->fn[o->fi].group;
	}
	run_reset(s, &job, o, g);
	o->scrub = scrub;
	s->after = 1;
	s->held = o->hand_why;
	s->held_check = o->hand_check;
	s->held_alert = o->end_alert;
	o->end_alert = 0;
	o->hand = GPU_HAND_HOLDING;
	say(s, "the hold after %s", o->user[0] != '\0' ? o->user :
	    "its guest");
	hold_start(s);
}

/* The proofs a probe must make before the ROM counts: checks 3 and 5. */
#define PROBE_PROOFS	((uint16_t)(1U << GPU_GATE_IRQ | 1U << GPU_GATE_RESET))

/* The probe child forked on the take's descriptors. */
static void
probe_start(struct mon_scrub *s)
{
	s->o->hand = GPU_HAND_PROBING;
	if (hand_fork(s, probe_child, 1) != 0) {
		say(s, "no probe child: %s", strerror(errno));
		vfio_close(s);
		s->ops->files_close(&s->cfg);
		held_for(s, GPU_HELD_HANDOFF, 0,
		    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
		if (s->child == -1)
			hold_start(s);
		else
			reap_wait(s, MON_SCRUB_TAKE_REAP, now_ms(s));
		return;
	}
	s->phase = MON_SCRUB_PROBE;
}

/* The probe's answer, a fixed record; none read is a failed probe. */
static void
probe_recv(struct mon_scrub *s)
{
	ssize_t	n;

	memset(&s->probe, 0, sizeof(s->probe));
	while ((n = recv(s->ch, &s->probe, sizeof(s->probe),
	    MSG_DONTWAIT)) == -1 && errno == EINTR)
		continue;
	(void)close(s->ch);
	s->ch = -1;
	if (n != (ssize_t)sizeof(s->probe)) {
		memset(&s->probe, 0, sizeof(s->probe));
		s->probe.code = MON_PROBE_FAIL;
		(void)strlcpy(s->probe.text, "no answer",
		    sizeof(s->probe.text));
	}
	s->probe.text[sizeof(s->probe.text) - 1] = '\0';
}

/* A reap awaited in phase, at most HAND_REAP_MS from now. */
static void
reap_wait(struct mon_scrub *s, int phase, uint64_t now)
{
	s->reap_by = now + HAND_REAP_MS;
	s->phase = phase;
}

/*
 * A child or the VMM not reaped by HAND_REAP_MS after its SIGKILL: stuck
 * in the kernel.  The GPU held for the boot, "hand-off wedged", no
 * further child for it; the cycle goes on with the next GPU.  Its pid
 * forgotten: the loop's reap collects it if it ever ends.
 */
static void
wedged(struct mon_scrub *s)
{
	struct gpu_one	*o = s->o;

	say(s, "%s %d not reaped in %d ms after its kill: wedged",
	    s->phase == MON_SCRUB_VMM_REAP ? "the VMM" : "the child",
	    (int)(s->phase == MON_SCRUB_VMM_REAP ? s->vmm_pid : s->child),
	    HAND_REAP_MS);
	s->child = s->vmm_pid = -1;
	if (s->ch >= 0)
		(void)close(s->ch);
	s->ch = -1;
	bus_close(s);
	vfio_close(s);
	s->ops->files_close(&s->cfg);
	o->hand = GPU_HAND_HELD;
	o->hand_why = GPU_HELD_WEDGED;
	if (o->scrub == GPU_SCRUB_RUNNING)
		o->scrub = GPU_SCRUB_NOT;
	o->boot_fails |= 1U << GPU_GATE_HELD;
	o->fails |= 1U << GPU_GATE_HELD;
	if (o->first == 0 || o->first > GPU_GATE_HELD)
		o->first = GPU_GATE_HELD;
	hand_alert(s, ALERT_GPU_WEDGED);
	s->phase = MON_SCRUB_IDLE;
}

/* The GPU's subsystem ids, for its record's identity. */
static void
ids_read(struct mon_scrub *s)
{
	char	dir[PATH_MAX], v[32];

	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", s->sysroot,
	    s->job.fn[0]) >= (int)sizeof(dir))
		return;
	if (sys_line(dir, "subsystem_vendor", v, sizeof(v)) == 0)
		s->job.id.subvendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "subsystem_device", v, sizeof(v)) == 0)
		s->job.id.subdevice = (uint32_t)strtoul(v, NULL, 16);
}

/* Whether two readings of the ROM are the same: source, lengths, digest. */
static int
rom_same(const struct gpu_rom_rec *a, const struct gpu_rom_rec *b)
{
	return (a->src == b->src && a->len == b->len &&
	    a->watched == b->watched && memcmp(a->sha, b->sha,
	    GPU_ROM_SHA) == 0);
}

/*
 * The probe's answer, its child reaped: the attach's proofs into the
 * GPU's gpu_attach; a refused check, a setup failure or a ROM that did
 * not read held; else the ROM against the record (and, at the second
 * probe, the first's reading): the scrub on the same descriptors, or
 * "ready" with them; or held with the ROM's reason.
 */
static void
decide(struct mon_scrub *s)
{
	static const int	 held[] = {
		[GPU_ROM_UNJUDGED] = GPU_HELD_RECORD_BAD,
		[GPU_ROM_NO_RECORD] = GPU_HELD_NO_RECORD,
		[GPU_ROM_RECORD_BAD] = GPU_HELD_RECORD_BAD,
		[GPU_ROM_CHANGED] = GPU_HELD_ROM_CHANGED,
		[GPU_ROM_CHANGED_VM] = GPU_HELD_ROM_CHANGED_VM,
	};
	static const uint32_t	 alert[] = {
		[GPU_ROM_UNJUDGED] = ALERT_GPU_RECORD_BAD,
		[GPU_ROM_NO_RECORD] = ALERT_GPU_ROM_NEW,
		[GPU_ROM_RECORD_BAD] = ALERT_GPU_RECORD_BAD,
		[GPU_ROM_CHANGED] = ALERT_GPU_ROM_CHANGED,
		[GPU_ROM_CHANGED_VM] = ALERT_GPU_ROM_CHANGED_VM,
	};
	struct mon_probe_ans	*a = &s->probe;
	struct gpu_one		*o = s->o;
	struct gpu_rom_rec	 rec, seen;
	struct gpu_rom_note	 note;
	int			 rc, has = 0, ans, n;

	/* This probe's proofs: they hold until the next probe. */
	o->hand_at.refused = a->refused;
	o->hand_at.proven = a->proven & ~a->refused;
	o->alone = a->alone;
	s->job.alone = a->alone;	/* this run's hold resets the bus too */
	o->rom_bar = a->bar;
	say(s, "probed%s: %s; ATS on %#x", s->second ? " again" : "",
	    a->text[0] != '\0' ? a->text : "no answer", a->ats);
	if (a->refused != 0) {
		for (n = 1; n < 16 && !(a->refused & (1U << n)); n++)
			;
		held_for(s, GPU_HELD_REFUSED, n, ALERT_GPU_CHECK(n));
		goto hold;
	}
	/* Checks 3 and 5 proved in this boot, or nothing goes on. */
	if (a->code != MON_PROBE_DONE || (a->proven & PROBE_PROOFS) !=
	    PROBE_PROOFS) {
		held_for(s, GPU_HELD_SETUP, 0, ALERT_GPU_SETUP_FAILED);
		goto hold;
	}
	if (a->rom == MON_ROM_UNREAD) {
		held_for(s, GPU_HELD_ROM_UNREAD, 0, ALERT_GPU_ROM_UNREAD);
		goto hold;
	}
	seen = a->read;
	seen.id = s->job.id;
	memset(&rec, 0, sizeof(rec));
	rc = s->ops->rom_read != NULL ? s->ops->rom_read(&s->job.id, &rec,
	    &note, &has) : 1;
	ans = gpu_rom_judge(rc, &rec, &seen, has ? &note : NULL);
	/* The second: the scrub and two resets left the ROM as it was. */
	if (ans == GPU_ROM_APPROVED && s->second && !rom_same(&seen, &o->rom))
		ans = has ? GPU_ROM_CHANGED_VM : GPU_ROM_CHANGED;
	say(s, "the ROM: %s", gpu_rom_words(ans));
	/*
	 * The note (doc/design-gpu-handoff.md, "The note"): its guest's use
	 * checked, removed; a change after it, written again with the
	 * changed digest, so a later boot's approval can match it.
	 */
	if (has && ans == GPU_ROM_APPROVED && !s->second &&
	    s->ops->note_drop != NULL)
		s->ops->note_drop(&s->job.id);
	if (has && ans == GPU_ROM_CHANGED_VM && !note.changed &&
	    s->ops->note != NULL) {
		note.changed = 1;
		memcpy(note.sha, seen.sha, sizeof(note.sha));
		s->ops->note(&note);
	}
	if (has && ans == GPU_ROM_CHANGED_VM)
		(void)strlcpy(o->user, note.session, sizeof(o->user));
	if (ans == GPU_ROM_APPROVED && !s->second) {
		o->rom = seen;
		o->hand = GPU_HAND_SCRUBBING;
		launch(s, s->vfio);
		s->vfio[0] = s->vfio[1] = -1;	/* the launch's now */
		return;
	}
	if (ans == GPU_ROM_APPROVED) {
		o->ready[0] = s->vfio[0];
		o->ready[1] = s->vfio[1];
		s->vfio[0] = s->vfio[1] = -1;
		o->hand = GPU_HAND_READY;
		o->hand_why = GPU_HELD_NONE;
		say(s, "ready: the monitor holds its container and group");
		s->phase = MON_SCRUB_IDLE;
		return;
	}
	if (ans < 0 || (size_t)ans >= sizeof(held) / sizeof(held[0]))
		ans = GPU_ROM_UNJUDGED;
	/* What F9 says an approval would record: this reading. */
	o->rom = seen;
	held_for(s, held[ans], 0, alert[ans]);
hold:
	vfio_close(s);
	s->ops->files_close(&s->cfg);
	hold_start(s);
}

int
mon_scrub_start(struct mon_scrub *s, const struct mon_scrub_job *job,
    struct gpu_one *o, size_t g)
{
	char	errbuf[256];
	size_t	i, n = 0;

	if (s->phase != MON_SCRUB_IDLE || !mon_scrub_hand_ok(o->hand, 0) ||
	    job->nfn == 0 || job->nfn > MON_SCRUB_FNS)
		return (-1);
	run_reset(s, job, o, g);
	ids_read(s);
	for (i = 0; i < s->job.nfn; i++)
		n += (size_t)snprintf(s->fns + n, sizeof(s->fns) - n, "%s%s",
		    i != 0 ? "," : "", s->job.fn[i]);
	s->bar1 = bar_len(s);
	say(s, "starts%s: %zu functions (%s), group %d, %s, BAR%d %llu bytes",
	    s->second ? " the second probe" : "", s->job.nfn, s->fns,
	    s->job.group, s->job.flr ? "FLR" : "the bridge's reset",
	    s->job.win, (unsigned long long)s->bar1);
	/* The second probe launches nothing: no image, no VMM. */
	if (s->second)
		goto take;
	/* The image first: nothing is written before it holds. */
	if (session_scrub_config(&s->cfg, s->vmm, 0, 0, s->fns, errbuf,
	    sizeof(errbuf)) != 0) {
		say(s, "no config: %s", errbuf);
		finish(s, SCRUB_W_SETUP);
		return (0);
	}
	if (s->ops->files(&s->cfg, errbuf, sizeof(errbuf)) != 0) {
		say(s, "the image: %s", errbuf);
		finish(s, SCRUB_W_SIGNATURE);
		return (0);
	}
	s->seen.signature = 1;
	say(s, "the image opened, through the signed index");
	/* A VMM that cannot run: the card is never taken for it. */
	if (s->vmm == NULL || s->vmm[0] == '\0' ||
	    (s->ops->vmm_ok != NULL && !s->ops->vmm_ok(s->vmm))) {
		say(s, "no VMM the monitor may run: '%s'",
		    s->vmm != NULL ? s->vmm : "");
		s->ops->files_close(&s->cfg);
		finish(s, SCRUB_W_SETUP);
		return (0);
	}
take:
	if (hand_fork(s, take_child, 0) != 0) {
		say(s, "no take child: %s", strerror(errno));
		s->ops->files_close(&s->cfg);
		if (s->second) {
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
			held_end(s);
		} else
			finish(s, SCRUB_W_HANDOFF);
		return (0);
	}
	s->phase = MON_SCRUB_TAKE;
	return (0);
}

/* The time to the deadline, for the loop's poll: at most 1000 ms. */
static int
wait_ms(const struct mon_scrub *s, uint64_t now)
{
	/* Idle, or a reap awaited: SIGCHLD wakes the poll, no deadline. */
	if (s->phase != MON_SCRUB_TAKE && s->phase != MON_SCRUB_RUN &&
	    s->phase != MON_SCRUB_HOLD && s->phase != MON_SCRUB_PROBE)
		return (1000);
	if (s->by <= now)
		return (0);
	return (s->by - now < 1000 ? (int)(s->by - now) : 1000);
}

int
mon_scrub_step(struct mon_scrub *s, int ch, int bus)
{
	struct hand_ans	a;
	uint64_t	now = now_ms(s);
	int		fds[2];

	switch (s->phase) {
	case MON_SCRUB_TAKE:
		if (ch && s->ch >= 0) {
			if (hand_recv(s, &a, fds, 2) == 0 && a.code == 0) {
				text_add(s->text, sizeof(s->text), "take: %s",
				    a.text);
				s->seen.handoff = 1;
				say(s, "taken: %s", a.text);
				s->vfio[0] = fds[0];
				s->vfio[1] = fds[1];
				/* No new child before the last one's reap. */
				if (s->child == -1)
					probe_start(s);
				else
					reap_wait(s, MON_SCRUB_TAKEN_REAP, now);
				break;
			}
			text_add(s->text, sizeof(s->text), "take: %s", a.text);
			say(s, "not taken: %s", a.text);
			s->ops->files_close(&s->cfg);
			if (s->second)
				held_for(s, GPU_HELD_HANDOFF, 0,
				    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
		} else if (now >= s->by) {
			hand_kill(s, s->child);
			(void)close(s->ch);
			s->ch = -1;
			s->ops->files_close(&s->cfg);
			if (s->second)
				held_for(s, GPU_HELD_HANDOFF, 0,
				    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
			text_add(s->text, sizeof(s->text), "take: no answer");
			say(s, "the take child gave no answer in %d ms; killed",
			    SCRUB_HAND_MS);
		} else
			break;
		/* Not taken: the hold, once the take child is gone. */
		if (s->child == -1)
			hold_start(s);
		else
			reap_wait(s, MON_SCRUB_TAKE_REAP, now);
		break;
	case MON_SCRUB_PROBE:
		if (ch && s->ch >= 0) {
			probe_recv(s);
			if (s->child == -1)
				decide(s);
			else
				reap_wait(s, MON_SCRUB_PROBE_REAP, now);
		} else if (now >= s->by) {
			/* Its descriptors closed, then its reap, the hold. */
			hand_kill(s, s->child);
			(void)close(s->ch);
			s->ch = -1;
			vfio_close(s);
			s->ops->files_close(&s->cfg);
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_SCRUB(SCRUB_W_HANDOFF));
			say(s, "the probe child gave no answer in %d ms; "
			    "killed", SCRUB_HAND_MS);
			if (s->child == -1)
				hold_start(s);
			else
				reap_wait(s, MON_SCRUB_TAKE_REAP, now);
		}
		break;
	case MON_SCRUB_TAKE_REAP:
	case MON_SCRUB_TAKEN_REAP:
	case MON_SCRUB_PROBE_REAP:
	case MON_SCRUB_VMM_REAP:
		if (now >= s->reap_by)
			wedged(s);
		break;
	case MON_SCRUB_RUN:
		if (bus && s->bus >= 0)
			bus_read(s, now);
		if (s->phase == MON_SCRUB_RUN && now >= s->by) {
			s->seen.timeout = 1;
			hand_kill(s, s->vmm_pid);
			say(s, "a deadline passed at %llu ms after the launch; "
			    "the VMM killed",
			    (unsigned long long)(now - s->t_launch));
			reap_wait(s, MON_SCRUB_VMM_REAP, now);
		}
		break;
	case MON_SCRUB_HOLD:
		if (ch && s->ch >= 0) {
			/* No answer: the reset is not known to have run. */
			if (hand_recv(s, &a, NULL, 0) != 0 ||
			    (a.code & HAND_RESET))
				s->reset_bad = 1;
			if (a.code & HAND_BUSY)
				s->busy = 1;
			text_add(s->text, sizeof(s->text), "hold: %s", a.text);
			say(s, "held again: %s", a.text);
		} else if (now >= s->by) {
			hand_kill(s, s->child);
			(void)close(s->ch);
			s->ch = -1;
			/* The reset not known to have run; the read-back says
			 * whether the card is held. */
			s->reset_bad = 1;
			text_add(s->text, sizeof(s->text), "hold: no answer");
			say(s, "the hold child gave no answer in %d ms; killed",
			    HAND_HOLD_MS);
		} else
			break;
		if (s->child == -1)
			hold_done(s);
		else
			reap_wait(s, MON_SCRUB_HOLD_REAP, now);
		break;
	case MON_SCRUB_HOLD_REAP:
		if (s->child == -1)
			hold_done(s);
		else if (now >= s->reap_by)
			wedged(s);
		break;
	default:
		break;
	}
	return (wait_ms(s, now));
}

int
mon_scrub_tick(struct mon_scrub *s, struct gpu_box *box, int ch, int bus)
{
	struct mon_scrub_job	job;
	struct gpu_one		*o;
	int			 g;

	if (s->phase == MON_SCRUB_IDLE && (g = mon_scrub_pick(box)) >= 0 &&
	    box->g[g].hand == GPU_HAND_ENDED) {
		hold_after(s, box, (size_t)g);
		return (mon_scrub_step(s, ch, bus));
	}
	if (s->phase == MON_SCRUB_IDLE && (g = mon_scrub_pick(box)) >= 0) {
		o = &box->g[g];
		/* The gate and the topology again, before every take. */
		gpu_gate(s->sysroot, box, (size_t)g, GPU_EXPECT_STUB);
		if (o->fails != 0) {
			memset(&job, 0, sizeof(job));
			(void)strlcpy(job.fn[0], box->fn[o->fi].addr,
			    sizeof(job.fn[0]));
			s->job = job;
			s->o = o;
			s->g = (size_t)g;
			o->hand = GPU_HAND_HELD;
			o->hand_why = o->why7 == GPU_WHY7_TOPOLOGY ?
			    GPU_HELD_TOPOLOGY : GPU_HELD_GATE;
			o->hand_check = o->first;
			say(s, "the gate before the take: %u: %s%s%s",
			    o->first, gpu_check_words(o->first, o->why7),
			    o->why7 == GPU_WHY7_TOPOLOGY ? ", " : "",
			    o->why7 == GPU_WHY7_TOPOLOGY ? o->topo : "");
			hand_alert(s, ALERT_GPU_CHECK(o->first));
			s->phase = MON_SCRUB_IDLE;
			return (mon_scrub_step(s, ch, bus));
		}
		if (mon_scrub_job_of(box, (size_t)g, &job) != 0) {
			memset(&job, 0, sizeof(job));
			(void)strlcpy(job.fn[0], box->fn[o->fi].addr,
			    sizeof(job.fn[0]));
			run_reset(s, &job, o, (size_t)g);
			say(s, "its card has no group, or past %d functions",
			    MON_SCRUB_FNS);
			finish(s, SCRUB_W_HANDOFF);
		} else
			(void)mon_scrub_start(s, &job, o, (size_t)g);
	}
	return (mon_scrub_step(s, ch, bus));
}

int
mon_scrub_reaped(struct mon_scrub *s, pid_t pid, int status)
{
	if (pid <= 0)
		return (0);
	if (pid == s->vmm_pid) {
		s->vmm_pid = -1;
		s->seen.exited = 1;
		s->seen.status = status;
		s->t_end = now_ms(s);
		/* Its -t, or any end at the cap: the deadline passed. */
		if (s->t_launch != 0 && s->t_end >= s->t_launch + SCRUB_MAX_MS)
			s->seen.timeout = 1;
		/* What it sent before its end is read first, to its end. */
		if (s->bus >= 0) {
			bus_read(s, s->t_end);
			if (s->bus >= 0 && scrub_rx_eof(&s->rx) ==
			    SCRUB_RX_BAD) {
				s->seen.malformed = 1;
				say(s, "a record cut short at the end");
			}
		}
		bus_close(s);
		if (WIFSIGNALED(status))
			say(s, "the VMM killed by signal %d", WTERMSIG(status));
		else
			say(s, "the VMM exited %d", WEXITSTATUS(status));
		if (s->ops->cleanup != NULL)
			s->ops->cleanup();
		hold_start(s);
		return (1);
	}
	if (pid == s->child) {
		s->child = -1;
		if (s->phase == MON_SCRUB_TAKE_REAP)
			hold_start(s);
		else if (s->phase == MON_SCRUB_TAKEN_REAP)
			probe_start(s);
		else if (s->phase == MON_SCRUB_PROBE_REAP)
			decide(s);
		else if (s->phase == MON_SCRUB_HOLD_REAP)
			hold_done(s);
		return (1);
	}
	return (0);
}

int
mon_scrub_ch(const struct mon_scrub *s)
{
	return (s->ch);
}

int
mon_scrub_bus(const struct mon_scrub *s)
{
	/* After a kill its hang-up would wake every pass: the reap reads it. */
	return (s->phase == MON_SCRUB_RUN ? s->bus : -1);
}

int
mon_scrub_give(struct mon_scrub *s, struct gpu_box *box, size_t g,
    const char *vm, uint64_t now, int *container, int *group, char *fns,
    size_t len)
{
	struct mon_scrub_job	 job;
	struct gpu_rom_note	 note;
	struct gpu_one		*o;
	size_t			 i, n = 0;
	int			 k;

	if (g >= box->ng || (o = &box->g[g])->hand != GPU_HAND_READY ||
	    o->ready[0] < 0 || o->ready[1] < 0 || len == 0 ||
	    mon_scrub_job_of(box, g, &job) != 0)
		return (-1);
	fns[0] = '\0';
	for (i = 0; i < job.nfn; i++) {
		k = snprintf(fns + n, len - n, "%s%s", i != 0 ? "," : "",
		    job.fn[i]);
		if (k < 0 || (size_t)k >= len - n)
			return (-1);
		n += (size_t)k;
	}
	*container = o->ready[0];
	*group = o->ready[1];
	o->ready[0] = o->ready[1] = -1;
	o->hand = GPU_HAND_IN_USE;
	o->hand_why = GPU_HELD_NONE;
	(void)strlcpy(o->user, vm, sizeof(o->user));
	memset(&note, 0, sizeof(note));
	note.id = o->rom.id;
	(void)strlcpy(note.session, vm, sizeof(note.session));
	note.when = now;
	if (s->ops->note != NULL)
		s->ops->note(&note);
	return (0);
}

void
mon_scrub_end(struct gpu_box *box, size_t g, int why, int check,
    uint32_t alert)
{
	struct gpu_one	*o;

	if (g >= box->ng)
		return;
	o = &box->g[g];
	if (o->ready[0] >= 0)
		(void)close(o->ready[0]);
	if (o->ready[1] >= 0)
		(void)close(o->ready[1]);
	o->ready[0] = o->ready[1] = -1;
	if (why == GPU_HELD_REFUSED && check > 0 && check < 16)
		o->hand_at.refused |= (uint16_t)(1U << check);
	o->hand = GPU_HAND_ENDED;
	o->hand_why = (uint8_t)why;
	o->hand_check = (uint8_t)check;
	o->end_alert = alert;
}

int
mon_scrub_approve(struct mon_scrub *s, struct gpu_box *box, const char *addr,
    uint64_t now)
{
	struct gpu_rom_rec	 rec;
	struct gpu_one		*o = NULL;
	size_t			 g;

	for (g = 0; g < box->ng && o == NULL; g++)
		if (strcmp(box->fn[box->g[g].fi].addr, addr) == 0)
			o = &box->g[g];
	if (o == NULL)
		return (HELPER_APPROVE_NONE);
	if (o->hand != GPU_HAND_HELD ||
	    strcmp(o->rom.id.addr, addr) != 0)
		return (HELPER_APPROVE_NOT_ROM);
	if (o->hand_why == GPU_HELD_ROM_CHANGED_VM)
		return (HELPER_APPROVE_AFTER_VM);
	if (o->hand_why != GPU_HELD_NO_RECORD &&
	    o->hand_why != GPU_HELD_ROM_CHANGED &&
	    o->hand_why != GPU_HELD_RECORD_BAD)
		return (HELPER_APPROVE_NOT_ROM);
	if (s->ops->record == NULL)
		return (HELPER_APPROVE_NO_WORLD);
	rec = o->rom;
	rec.when = now;
	if (s->ops->record(&rec) != 0)
		return (HELPER_APPROVE_WRITE);
	/* The full cycle again: its first probe finds the record. */
	o->hand = GPU_HAND_CHECK;
	o->hand_why = GPU_HELD_NONE;
	o->hand_check = 0;
	return (HELPER_APPROVE_OK);
}

int
mon_scrub_end_why(int status, int *check, uint32_t *alert)
{
	*check = 0;
	*alert = 0;
	if (!WIFEXITED(status))
		return (GPU_HELD_NONE);
	switch (WEXITSTATUS(status)) {
	case VMM_EXIT_GPU:
		*alert = ALERT_GPU_SETUP_FAILED;
		return (GPU_HELD_SETUP);
	case VMM_EXIT_GPU_IR:
		*check = GPU_GATE_IRQ;
		break;
	case VMM_EXIT_GPU_RESET:
		*check = GPU_GATE_RESET;
		break;
	case VMM_EXIT_GPU_ATS:
		*check = GPU_GATE_ATS;
		break;
	case VMM_EXIT_GPU_TAKEN:
		*alert = ALERT_GPU_HAND_TAKEN;
		return (GPU_HELD_TAKEN);
	default:
		return (GPU_HELD_NONE);
	}
	*alert = ALERT_GPU_CHECK(*check);
	return (GPU_HELD_REFUSED);
}

void
mon_scrub_stop(struct mon_scrub *s)
{
	hand_kill(s, s->vmm_pid);
	hand_kill(s, s->child);
	if (s->ch >= 0)
		(void)close(s->ch);
	bus_close(s);
	s->ch = -1;
	s->vmm_pid = s->child = -1;
	s->phase = MON_SCRUB_IDLE;
}
