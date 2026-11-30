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
#include "lib/libsession/net_switch.h"	/* net_rec_send_fds, net_rec_recv_fds */
#include "lib/libsession/sysfs.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <linux/input-event-codes.h>

#include <dirent.h>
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
	return (s->ops->now != NULL ? s->ops->now() : session_now_ms());
}

static void	say(const struct mon_scrub *, const char *, ...)
		    __attribute__((__format__(__printf__, 2, 3)));

/* A "gpu:" line about the hand-off of the job's GPU. */
static void
say(const struct mon_scrub *s, const char *fmt, ...)
{
	char	line[2 * MON_SCRUB_TEXT + 128];
	va_list	ap;
	int	n;

	n = snprintf(line, sizeof(line), "gpu: %s hand-off: ", s->job.fn[0]);
	va_start(ap, fmt);
	if (n > 0 && (size_t)n < sizeof(line))
		(void)vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (s->ops->say != NULL)
		s->ops->say(line);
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
	mon_text_add(text, MON_SCRUB_TEXT, "%s %s %s %llu ms", rel,
	    rc == 0 ? "<-" : "REFUSED", val,
	    (unsigned long long)(now_ms(s) - t0));
	errno = saved;
	return (rc);
}

/*
 * The take: check 5's word into each reset_method when it passed by FLR,
 * then each function's override vfio-pci, its unbind from pci-stub, its
 * bind, each read back; then the container and the group opened, and
 * both sent back.
 */
static void
take_child(const struct mon_scrub *s, int ch)
{
	struct hand_ans	 a;
	char		 rel[PATH_MAX];
	char		 drv[NAME_MAX + 1];
	const char	*word;
	int		 fds[2] = { -1, -1 };
	size_t		 i;

	memset(&a, 0, sizeof(a));
	a.code = HAND_FAIL;
	for (i = 0; s->job.reset == GPU_RESET_FLR && i < s->job.nfn; i++) {
		word = gpu_flr(s->sysroot, s->job.fn[i]);
		(void)snprintf(rel, sizeof(rel),
		    "bus/pci/devices/%s/reset_method", s->job.fn[i]);
		if (word == NULL) {
			mon_text_add(a.text, sizeof(a.text), "%s: no flr", rel);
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
			mon_text_add(a.text, sizeof(a.text), "%s: on '%s', not "
			    "vfio-pci", s->job.fn[i], drv);
			goto out;
		}
		/*
		 * Kept in D0: vfio-pci's bind allows runtime PM, and an idle
		 * function suspends, its root port after it; a NIC there
		 * answers no config read, and the hold's bus reset waits 69 s
		 * on it and is refused (seen with a QCA9377 and an RTL8111).
		 */
		(void)snprintf(rel, sizeof(rel),
		    "bus/pci/devices/%s/power/control", s->job.fn[i]);
		if (hand_write(s, a.text, rel, "on") != 0)
			goto out;
	}
	(void)snprintf(rel, sizeof(rel), "%s/vfio/vfio", s->dev);
	if ((fds[0] = open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY)) == -1) {
		mon_text_add(a.text, sizeof(a.text), "%s: %s", rel,
		    strerror(errno));
		goto out;
	}
	(void)snprintf(rel, sizeof(rel), "%s/vfio/%d", s->dev, s->job.group);
	if ((fds[1] = open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY)) == -1) {
		mon_text_add(a.text, sizeof(a.text), "%s: %s", rel,
		    strerror(errno));
		goto out;
	}
	a.code = 0;
	(void)net_rec_send_fds(ch, &a, sizeof(a), fds, 2);
	_exit(0);
out:
	(void)net_rec_send(ch, &a, sizeof(a), -1);
	_exit(1);
}

/* The Device Status register's error bits: CED, NFED, FED, URD. */
#define DEVSTA_ERRS	0x000f

#define PCIE_DEVSTA	0x0a		/* in the PCI Express capability */
#define PCIE_LNKSTA	0x12
#define PCIE_LNKCTL2	0x30
#define LNKSTA_DLLLA	0x2000		/* Data Link Layer Link Active */

/*
 * Function addr's config space into cfg, through sysfs and read only:
 * lockdown refuses a write there.  Its PCI Express capability's offset,
 * or 0.
 */
static unsigned int
pcie_read(const struct mon_scrub *s, const char *addr, uint8_t cfg[256])
{
	char		path[PATH_MAX];
	unsigned int	p, hops;
	ssize_t		n;
	int		fd;

	if (snprintf(path, sizeof(path), "%s/bus/pci/devices/%s/config",
	    s->sysroot, addr) >= (int)sizeof(path) ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY)) == -1)
		return (0);
	n = pread(fd, cfg, 256, 0);
	(void)close(fd);
	if (n != 256 || (cfg[0x06] & 0x10) == 0)
		return (0);
	for (p = cfg[0x34] & 0xfc, hops = 0; p >= 0x40 && hops < 48;
	    p = cfg[p + 1] & 0xfc, hops++)
		if (cfg[p] == 0x10)
			return (p <= 0xff - PCIE_LNKCTL2 - 1 ? p : 0);
	return (0);
}

/* Bridge addr's Link Status and Link Control 2: 0, or -1. */
static int
link_read(const struct mon_scrub *s, const char *addr, uint16_t *sta,
    uint16_t *ctl2)
{
	uint8_t		cfg[256];
	unsigned int	p;

	if ((p = pcie_read(s, addr, cfg)) == 0)
		return (-1);
	*sta = (uint16_t)(cfg[p + PCIE_LNKSTA] | cfg[p + PCIE_LNKSTA + 1] << 8);
	*ctl2 = (uint16_t)(cfg[p + PCIE_LNKCTL2] |
	    cfg[p + PCIE_LNKCTL2 + 1] << 8);
	return (0);
}

/* The bridge's link said in text, when: what a bus reset did to it. */
static void
link_say(const struct mon_scrub *s, char *text, const char *when)
{
	uint16_t	sta, ctl2;

	if (link_read(s, s->job.bridge, &sta, &ctl2) != 0) {
		mon_text_add(text, MON_SCRUB_TEXT, "%s link %s: not read",
		    s->job.bridge, when);
		return;
	}
	mon_text_add(text, MON_SCRUB_TEXT, "%s link %s: gen %u x%u active %d "
	    "target gen %u", s->job.bridge, when, sta & 0xfU,
	    (sta >> 4) & 0x3fU, (sta & LNKSTA_DLLLA) != 0, ctl2 & 0xfU);
}

/*
 * The kernel gave up on the link (pcie_wait_for_link_delay's ENOTTY): how
 * late it comes, for the log.  The reset stays failed: the kernel restored
 * the card's state with the link down, and nothing here can say it took.
 */
static void
link_late(const struct mon_scrub *s, char *text)
{
	struct timespec	ts;
	uint16_t	sta, ctl2;
	int		n;

	for (n = 0; n < HAND_LINK_TRIES; n++) {
		if (link_read(s, s->job.bridge, &sta, &ctl2) == 0 &&
		    (sta & LNKSTA_DLLLA) != 0) {
			mon_text_add(text, MON_SCRUB_TEXT, "the link back %d "
			    "ms after the refusal", n * HAND_LINK_MS);
			link_say(s, text, "late");
			return;
		}
		ts.tv_sec = 0;
		ts.tv_nsec = HAND_LINK_MS * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			continue;
	}
	mon_text_add(text, MON_SCRUB_TEXT, "the link not back in %d ms",
	    HAND_LINK_TRIES * HAND_LINK_MS);
	link_say(s, text, "last");
}

/*
 * The reset after stop and the hold: 1 into each function's reset when
 * check 5 passed by FLR; then 1 into the bridge's reset_subordinate when
 * the probe found the card alone on its bus, and always without FLR, its
 * EAGAIN (the kernel's trylock) tried again HAND_EAGAIN_TRIES times.  0,
 * or -1.
 */
static int
hold_reset(const struct mon_scrub *s, char *text)
{
	struct timespec	ts;
	char		rel[PATH_MAX];
	size_t		i;
	int		rc = 0, n;

	for (i = 0; s->job.reset == GPU_RESET_FLR && i < s->job.nfn; i++) {
		(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/reset",
		    s->job.fn[i]);
		if (hand_write(s, text, rel, "1") != 0)
			rc = -1;
	}
	/*
	 * HCRST is the VMM's, at a start, before any guest's code; dev.vm
	 * starts once a boot, so after its end the controller stays held
	 * with no reset and goes to no VM.
	 */
	if (s->job.reset == GPU_RESET_HCRST) {
		mon_text_add(text, MON_SCRUB_TEXT, "no reset here: HCRST is "
		    "the VMM's at a start");
		return (0);
	}
	if (s->job.reset == GPU_RESET_FLR && (!s->job.alone ||
	    s->job.bridge[0] == '\0'))
		return (rc);
	if (s->job.bridge[0] == '\0') {
		mon_text_add(text, MON_SCRUB_TEXT,
		    "no reset: no FLR, no bridge");
		return (-1);
	}
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/reset_subordinate",
	    s->job.bridge);
	link_say(s, text, "before");
	for (n = 1; hand_write(s, text, rel, "1") != 0; n++) {
		if (errno == ENOTTY) {
			link_late(s, text);
			return (-1);
		}
		if (errno != EAGAIN || n == HAND_EAGAIN_TRIES)
			return (-1);
		ts.tv_sec = 0;
		ts.tv_nsec = HAND_EAGAIN_MS * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			continue;
	}
	link_say(s, text, "after");
	return (rc);
}

/*
 * Function addr's error bits, from its PCI Express capability's Device
 * Status, said.  AER is off; these are plain registers.  They stay set
 * (write-1-to-clear, and lockdown refuses the write), so a hold says
 * again what an earlier hold in the boot said.
 */
static void
hold_errs(const struct mon_scrub *s, char *text, const char *addr)
{
	uint8_t		cfg[256];
	unsigned int	p;

	if (addr[0] == '\0')
		return;
	if ((p = pcie_read(s, addr, cfg)) == 0) {
		mon_text_add(text, MON_SCRUB_TEXT, "%s: errors not read", addr);
		return;
	}
	mon_text_add(text, MON_SCRUB_TEXT, "%s errors %#x", addr,
	    (unsigned int)(cfg[p + PCIE_DEVSTA] |
	    cfg[p + PCIE_DEVSTA + 1] << 8) & DEVSTA_ERRS);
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
			mon_text_add(text, MON_SCRUB_TEXT, "%s: not held",
			    s->job.fn[i]);
			bad++;
		}
	}
	return (bad);
}

/*
 * The hold: no descriptor left, the reset, the error bits, the hold; once
 * more, reset and hold, if not held.  A descriptor that lives (the
 * group's open says EBUSY HAND_BUSY_TRIES times) stops it before any
 * reset or unbind, which would hang in the kernel: the card stays on
 * vfio-pci.
 */
static void
hold_child(const struct mon_scrub *s, int ch)
{
	struct hand_ans	a;
	struct timespec	ts;
	char		rel[PATH_MAX];
	int		fd, n;

	memset(&a, 0, sizeof(a));
	(void)snprintf(rel, sizeof(rel), "%s/vfio/%d", s->dev, s->job.group);
	for (n = 1;; n++) {
		fd = s->ops->open != NULL ? s->ops->open(rel, O_RDWR |
		    O_CLOEXEC) : open(rel, O_RDWR | O_CLOEXEC | O_NOCTTY);
		if (fd != -1 || errno != EBUSY || n == HAND_BUSY_TRIES)
			break;
		ts.tv_sec = 0;
		ts.tv_nsec = HAND_BUSY_MS * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			continue;
	}
	if (fd == -1 && errno == EBUSY) {
		mon_text_add(a.text, sizeof(a.text), "%s: busy: a descriptor "
		    "lives", rel);
		a.code |= HAND_BUSY;
		(void)net_rec_send(ch, &a, sizeof(a), -1);
		_exit(0);
	}
	if (fd >= 0)
		(void)close(fd);
	if (hold_reset(s, a.text) != 0)
		a.code |= HAND_RESET;
	hold_errs(s, a.text, s->job.fn[0]);
	hold_errs(s, a.text, s->job.root);
	if (hold_fns(s, a.text) != 0) {
		mon_text_add(a.text, sizeof(a.text), "again");
		if (hold_reset(s, a.text) != 0)
			a.code |= HAND_RESET;
		if (hold_fns(s, a.text) != 0)
			a.code |= HAND_LEFT;
	}
	(void)net_rec_send(ch, &a, sizeof(a), -1);
	_exit(0);
}

/* The probe, on the take's container and group (mon_probe.c). */
static void
probe_child(const struct mon_scrub *s, int ch)
{
	struct mon_probe_ans	a;

	mon_probe_run(s->sysroot, (const char (*)[MON_PROBE_ADDR])s->job.fn,
	    s->job.nfn,
	    s->job.group, s->job.reset, HAND_FD + 1, HAND_FD + 2, s->ops->vfio,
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
    const char *sysroot, const char *dev)
{
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->sysroot = sysroot;
	s->dev = dev;
	s->phase = MON_SCRUB_IDLE;
	s->child = -1;
	s->ch = -1;
	s->vfio[0] = s->vfio[1] = -1;
}

int
mon_scrub_hand_ok(uint8_t state, int guest)
{
	return (guest ? state == GPU_HAND_READY : state == GPU_HAND_CHECK);
}

int
mon_scrub_sleep_cuts(const char *sysroot)
{
	char	path[PATH_MAX], buf[64];
	ssize_t	n = -1;
	int	fd;

	(void)snprintf(path, sizeof(path), "%s/power/mem_sleep", sysroot);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		(void)close(fd);
	}
	if (n > 0) {
		buf[n] = '\0';
		if (strstr(buf, "[s2idle]") != NULL)
			return (0);
	}
	return (1);
}

int
mon_scrub_sleep_kills(const struct dev_box *box, const char *sysroot)
{
	size_t	g;

	for (g = 0; g < box->ng && (box->g[g].hand != GPU_HAND_IN_USE ||
	    gpu_is_net(&box->fn[box->g[g].fi])); g++)
		;
	if (g == box->ng || !mon_scrub_sleep_cuts(sysroot))
		return (-1);
	return ((int)g);
}

static int
mon_sleep_addr_cmp(const void *a, const void *b)
{
	return (strcmp(a, b));
}

/* Whether name is one of bus's devices: a PCI address; a USB device. */
static int
mon_sleep_name_ok(const char *bus, const char *name)
{
	if (strlen(name) >= MON_SLEEP_ADDR)
		return (0);
	if (strcmp(bus, "pci") == 0)
		return (gpu_addr_ok(name));
	return (name[0] != '.' && strchr(name, ':') == NULL);
}

/*
 * The devices <sysroot>/bus/<bus>/devices has (mon_sleep_name_ok), by
 * name, into a[max]: their count.  None when the directory does not
 * open.
 */
static int
mon_sleep_devs(const char *sysroot, const char *bus,
    char (*a)[MON_SLEEP_ADDR], int max)
{
	char		 dir[PATH_MAX];
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	(void)snprintf(dir, sizeof(dir), "%s/bus/%s/devices", sysroot, bus);
	if ((d = opendir(dir)) == NULL)
		return (0);
	while (n < max && (de = readdir(d)) != NULL)
		if (mon_sleep_name_ok(bus, de->d_name))
			(void)strlcpy(a[n++], de->d_name, MON_SLEEP_ADDR);
	(void)closedir(d);
	qsort(a, (size_t)n, MON_SLEEP_ADDR, mon_sleep_addr_cmp);
	return (n);
}

void
mon_sleep_stats(const char *sysroot, struct mon_sleep_stats *st)
{
	static const struct { const char *bus; int max; } b[] = {
		{ "pci", MON_SLEEP_PCI_SEEN }, { "usb", MON_SLEEP_USB_SEEN },
	};
	char			dir[PATH_MAX], name[8];
	char			a[MON_SLEEP_PCI_SEEN][MON_SLEEP_ADDR];
	unsigned long long	c;
	size_t			j;
	int			i, n;

	(void)snprintf(dir, sizeof(dir), "%s/power/suspend_stats", sysroot);
	st->fail = sys_num(dir, "fail", 0);
	st->ndev = 0;
	for (j = 0; j < sizeof(b) / sizeof(b[0]); j++) {
		n = mon_sleep_devs(sysroot, b[j].bus, a, b[j].max);
		for (i = 0; i < n && st->ndev < MON_SLEEP_DEVS; i++) {
			if (snprintf(dir, sizeof(dir),
			    "%s/bus/%s/devices/%s/power", sysroot, b[j].bus,
			    a[i]) >= (int)sizeof(dir) ||
			    (c = sys_num(dir, "wakeup_count", ULLONG_MAX)) ==
			    ULLONG_MAX)
				continue;
			(void)strlcpy(st->dev[st->ndev], a[i], MON_SLEEP_ADDR);
			st->woke[st->ndev++] = c;
		}
	}
	memset(st->gpe, 0, sizeof(st->gpe));
	(void)snprintf(dir, sizeof(dir), "%s/firmware/acpi/interrupts",
	    sysroot);
	if (access(dir, F_OK) != 0)
		return;
	for (i = 0; i < MON_SLEEP_GPES; i++) {
		(void)snprintf(name, sizeof(name), "gpe%02X", i);
		st->gpe[i] = sys_num(dir, name, 0);
	}
}

/*
 * The GPEs whose counts rose from before to after, the largest rise
 * first: "gpe 6D 13", "".
 */
static void
mon_sleep_gpes(const struct mon_sleep_stats *before,
    const struct mon_sleep_stats *after, char *buf, size_t len)
{
	unsigned long long	rise, top;
	char			one[8], said[MON_SLEEP_GPES];
	int			i, best, n;

	buf[0] = '\0';
	memset(said, 0, sizeof(said));
	for (n = 0; n < MON_SLEEP_GPE_SAID; n++) {
		for (best = -1, top = 0, i = 0; i < MON_SLEEP_GPES; i++) {
			if (said[i] || after->gpe[i] <= before->gpe[i])
				continue;
			if ((rise = after->gpe[i] - before->gpe[i]) > top) {
				top = rise;
				best = i;
			}
		}
		if (best < 0)
			break;
		said[best] = 1;
		(void)snprintf(one, sizeof(one), " %02X", best & 0xff);
		(void)strlcat(buf, n == 0 ? "gpe" : "", len);
		(void)strlcat(buf, one, len);
	}
}

/*
 * The GPEs that rose, then the devices whose wakeup_count rose: "gpe 6D:
 * 0000:00:14.3", "gpe 6D", "1-2", "".
 */
static void
mon_sleep_gpe_devs(const struct mon_sleep_stats *before,
    const struct mon_sleep_stats *after, char *buf, size_t len)
{
	int	i, j, n = 0;

	mon_sleep_gpes(before, after, buf, len);
	for (i = 0; i < after->ndev && n < MON_SLEEP_GPE_SAID; i++) {
		for (j = 0; j < before->ndev &&
		    strcmp(before->dev[j], after->dev[i]) != 0; j++)
			;
		if (j == before->ndev || after->woke[i] <= before->woke[j])
			continue;
		(void)strlcat(buf, n++ > 0 ? " " : buf[0] != '\0' ? ": " : "",
		    len);
		(void)strlcat(buf, after->dev[i], len);
	}
}

/* The errno's name, as errno.h has it; its number when not one of these. */
static const char *
mon_sleep_errno(int e, char *buf, size_t len)
{
	static const struct { int e; const char *n; }	t[] = {
		{ EBUSY, "EBUSY" }, { EAGAIN, "EAGAIN" }, { EINVAL, "EINVAL" },
		{ EIO, "EIO" }, { ENOMEM, "ENOMEM" }, { EPERM, "EPERM" },
		{ EACCES, "EACCES" }, { ENODEV, "ENODEV" }, { ENOENT, "ENOENT" },
		{ EINTR, "EINTR" }, { ETIMEDOUT, "ETIMEDOUT" },
		{ ENOSYS, "ENOSYS" }, { ECANCELED, "ECANCELED" },
	};
	size_t	i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (t[i].e == e)
			return (t[i].n);
	(void)snprintf(buf, len, "errno %d", e);
	return (buf);
}

/*
 * irq's name in <procroot>/interrupts, its row's last word, into name[len]
 * (empty when not found).  Read a byte at a time, at most 1 MB: a row is
 * long on a box of many CPUs, and only its start and its end count.
 */
static void
mon_sleep_irq_name(const char *procroot, long irq, char *name, size_t len)
{
	char	path[PATH_MAX], num[24], word[64];
	size_t	nn = 0, nw = 0, total = 0;
	int	c, at = 1, match = 0, inword = 0;
	FILE	*fp;

	name[0] = '\0';
	(void)snprintf(path, sizeof(path), "%s/interrupts", procroot);
	if ((fp = fopen(path, "re")) == NULL)
		return;
	while ((c = getc(fp)) != EOF && total++ < (1U << 20)) {
		if (c == '\n') {
			if (match) {
				word[nw] = '\0';
				(void)strlcpy(name, word, len);
				break;
			}
			at = 1;
			nn = nw = 0;
			inword = 0;
			continue;
		}
		if (at) {
			/* The row's start: spaces, then "N:". */
			if (c == ' ' && nn == 0)
				continue;
			if (c == ':') {
				num[nn] = '\0';
				match = nn > 0 && strtol(num, NULL, 10) == irq;
				at = 0;
			} else if (c >= '0' && c <= '9' && nn < sizeof(num) - 1)
				num[nn++] = (char)c;
			else
				at = 0;
			continue;
		}
		if (!match)
			continue;
		if (c == ' ' || c == '\t') {
			inword = 0;
			continue;
		}
		if (!inword) {
			inword = 1;
			nw = 0;
		}
		if (nw < sizeof(word) - 1)
			word[nw++] = (char)c;
	}
	(void)fclose(fp);
}

void
mon_sleep_why(const char *sysroot, const char *procroot,
    const struct mon_sleep_stats *before,
    const struct mon_sleep_stats *after, int opened, int werr,
    long long slept_s, struct mon_sleep_why *w)
{
	char			dir[PATH_MAX], dev[64], step[32], eno[16];
	char			irqs[24], name[48], ebuf[24], gpes[96];
	char			paren[MON_SLEEP_LINE];
	long			irq = -1;
	char			*e;

	memset(w, 0, sizeof(*w));
	if (slept_s < 0)
		slept_s = 0;
	(void)snprintf(dir, sizeof(dir), "%s/power/suspend_stats", sysroot);
	if (werr != 0) {
		if (opened && after->fail > before->fail) {
			(void)sys_line(dir, "last_failed_dev", dev,
			    sizeof(dev));
			(void)sys_line(dir, "last_failed_step", step,
			    sizeof(step));
			(void)sys_line(dir, "last_failed_errno", eno,
			    sizeof(eno));
			(void)snprintf(w->line[w->n++], MON_SLEEP_LINE,
			    "refused%s%s (step %s, %s)",
			    dev[0] != '\0' ? " by " : "", dev,
			    step[0] != '\0' ? step : "unread",
			    eno[0] != '\0' ? eno : "unread");
		}
		(void)snprintf(w->line[w->n++], MON_SLEEP_LINE, "%s: %s",
		    opened ? "write failed" : "state not opened",
		    mon_sleep_errno(werr, ebuf, sizeof(ebuf)));
		mon_sleep_gpe_devs(before, after, gpes, sizeof(gpes));
		if (gpes[0] != '\0') {
			(void)strlcat(w->line[0], ", ", MON_SLEEP_LINE);
			(void)strlcat(w->line[0], gpes, MON_SLEEP_LINE);
		}
		return;
	}
	(void)snprintf(dir, sizeof(dir), "%s/power", sysroot);
	if (sys_line(dir, "pm_wakeup_irq", irqs, sizeof(irqs)) == 0) {
		irq = strtol(irqs, &e, 10);
		if (e == irqs || irq < 0)
			irq = -1;
	}
	if (irq >= 0) {
		mon_sleep_irq_name(procroot, irq, name, sizeof(name));
		if (slept_s == 0)
			mon_sleep_gpe_devs(before, after, gpes, sizeof(gpes));
		else
			mon_sleep_gpes(before, after, gpes, sizeof(gpes));
		paren[0] = '\0';
		if (name[0] != '\0' || gpes[0] != '\0')
			(void)snprintf(paren, sizeof(paren), " (%s%s%s)", name,
			    name[0] != '\0' && gpes[0] != '\0' ? ", " : "",
			    gpes);
		(void)snprintf(w->line[w->n++], MON_SLEEP_LINE,
		    "woken by irq %ld%s after %lld s", irq, paren, slept_s);
	} else {
		gpes[0] = '\0';
		if (slept_s == 0)
			mon_sleep_gpe_devs(before, after, gpes, sizeof(gpes));
		(void)snprintf(w->line[w->n++], MON_SLEEP_LINE,
		    "slept %lld s%s%s%s", slept_s, gpes[0] != '\0' ? " (" : "",
		    gpes, gpes[0] != '\0' ? ")" : "");
	}
}

/* The last word of a sysfs bitmap ("120013", "3 0 0 fffffffffffffffe"). */
static unsigned long long
mon_sleep_bits(const char *dir, const char *file)
{
	char	buf[512], *w;

	if (sys_line(dir, file, buf, sizeof(buf)) != 0)
		return (0);
	w = strrchr(buf, ' ');
	return (strtoull(w != NULL ? w + 1 : buf, NULL, 16));
}

/* Whether a path of in[nin] is under real (real itself not). */
static int
mon_sleep_below(const char *real, char (*in)[PATH_MAX], int nin)
{
	size_t	len = strlen(real);
	int	i;

	for (i = 0; i < nin; i++)
		if (strncmp(in[i], real, len) == 0 && in[i][len] == '/')
			return (1);
	return (0);
}

/* path resolved into in[*n] when there is room; *total counted. */
static void
mon_sleep_anchor(const char *path, char (*in)[PATH_MAX], int max, int *n,
    int *total)
{
	if (*n < max && realpath(path, in[*n]) != NULL)
		(*n)++;
	(*total)++;
}

/*
 * What wake is kept under, resolved, into in[max]: each keyboard of
 * <sysroot>/class/input (KEY_ESC to KEY_S, udev's input_id); with a
 * Bluetooth keyboard through uhid (bus 0005 under devices/virtual), each
 * USB Bluetooth adapter's interface (class e0).  Their count; *total
 * how many were found, more than max at the cap.
 */
static int
mon_sleep_anchors(const char *sysroot, char (*in)[PATH_MAX], int max,
    int *total)
{
	const unsigned long long kbd = ((1ULL << (KEY_S + 1)) - 1) &
				    ~((1ULL << KEY_ESC) - 1);
	char			 dir[PATH_MAX], dev[PATH_MAX], caps[PATH_MAX];
	char			 virt[PATH_MAX], real[PATH_MAX], v[16];
	struct dirent		*de;
	DIR			*d;
	size_t			 vlen = 0;
	int			 n = 0, bt = 0;

	*total = 0;
	(void)snprintf(dir, sizeof(dir), "%s/devices/virtual", sysroot);
	if (realpath(dir, virt) != NULL)
		vlen = strlen(virt);
	(void)snprintf(dir, sizeof(dir), "%s/class/input", sysroot);
	if ((d = opendir(dir)) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "input", 5) != 0 ||
			    snprintf(dev, sizeof(dev), "%s/%s", dir,
			    de->d_name) >= (int)sizeof(dev) ||
			    snprintf(caps, sizeof(caps), "%s/capabilities",
			    dev) >= (int)sizeof(caps))
				continue;
			if ((mon_sleep_bits(caps, "ev") &
			    (1ULL << EV_KEY)) == 0 ||
			    (mon_sleep_bits(caps, "key") & kbd) != kbd)
				continue;
			if (vlen > 0 && realpath(dev, real) != NULL &&
			    strncmp(real, virt, vlen) == 0 &&
			    real[vlen] == '/' && sys_line(dev, "id/bustype", v,
			    sizeof(v)) == 0 && strtoul(v, NULL, 16) == 0x5)
				bt = 1;
			else
				mon_sleep_anchor(dev, in, max, &n, total);
		}
		(void)closedir(d);
	}
	(void)snprintf(dir, sizeof(dir), "%s/bus/usb/devices", sysroot);
	if (!bt || (d = opendir(dir)) == NULL)
		return (n);
	while ((de = readdir(d)) != NULL) {
		if (strchr(de->d_name, ':') == NULL ||
		    snprintf(dev, sizeof(dev), "%s/%s", dir, de->d_name) >=
		    (int)sizeof(dev) || sys_line(dev, "bInterfaceClass", v,
		    sizeof(v)) != 0 || strcmp(v, "e0") != 0)
			continue;
		mon_sleep_anchor(dev, in, max, &n, total);
	}
	(void)closedir(d);
	return (n);
}

/*
 * A device's identity, for its restore: "vendor:device" of a PCI
 * function, "idVendor:idProduct[:serial]" of a USB device; "" unread.
 */
static void
mon_sleep_id(const char *dev, const char *bus, char *id, size_t len)
{
	static const char	*f[2][3] = {
		{ "vendor", "device", NULL },
		{ "idVendor", "idProduct", "serial" },
	};
	const char		**k = f[strcmp(bus, "pci") == 0 ? 0 : 1];
	char			 v[MON_SLEEP_ID];
	int			 i;

	id[0] = '\0';
	for (i = 0; i < 3 && k[i] != NULL; i++) {
		if (sys_line(dev, k[i], v, sizeof(v)) != 0)
			continue;
		if (i > 0)
			(void)strlcat(id, ":", len);
		(void)strlcat(id, v, len);
	}
}

/* name on a "wake ...:" list, its label first. */
static void
mon_sleep_list(char *buf, size_t len, const char *label, const char *name)
{
	if (buf[0] == '\0')
		(void)strlcpy(buf, label, len);
	(void)strlcat(buf, " ", len);
	(void)strlcat(buf, name, len);
}

/*
 * One device's wake for a sleep (mon_sleep_wake_off): enabled, kept
 * with a keyboard below it, else "disabled"; one not set, left on.
 */
static void
mon_sleep_wake_one(const char *sysroot, const char *bus, const char *name,
    char (*in)[PATH_MAX], int nin, struct mon_sleep_wake *wk)
{
	struct mon_sleep_dev	*o = &wk->dev[wk->n];
	char			 dev[PATH_MAX], pw[PATH_MAX], real[PATH_MAX];
	char			 path[PATH_MAX], v[32];

	if (snprintf(dev, sizeof(dev), "%s/bus/%s/devices/%s", sysroot, bus,
	    name) >= (int)sizeof(dev) ||
	    snprintf(pw, sizeof(pw), "%s/power", dev) >= (int)sizeof(pw) ||
	    snprintf(path, sizeof(path), "%s/wakeup", pw) >= (int)sizeof(path))
		return;
	if (sys_line(pw, "wakeup", v, sizeof(v)) != 0 ||
	    strcmp(v, "enabled") != 0)
		return;
	if (realpath(dev, real) == NULL || strlen(real) >= sizeof(o->real) ||
	    wk->n == MON_SLEEP_WAKE_MAX) {
		mon_sleep_list(wk->left, sizeof(wk->left), "wake left on:",
		    name);
		return;
	}
	if (mon_sleep_below(real, in, nin)) {
		mon_sleep_list(wk->kept, sizeof(wk->kept), "wake kept:", name);
		return;
	}
	if (sys_put(path, "disabled") != 0) {
		mon_sleep_list(wk->left, sizeof(wk->left), "wake left on:",
		    name);
		return;
	}
	(void)strlcpy(o->bus, bus, sizeof(o->bus));
	(void)strlcpy(o->addr, name, sizeof(o->addr));
	(void)strlcpy(o->real, real, sizeof(o->real));
	mon_sleep_id(dev, bus, o->id, sizeof(o->id));
	wk->n++;
	mon_sleep_list(wk->off, sizeof(wk->off), "wake off:", name);
}

void
mon_sleep_wake_off(const char *sysroot, struct mon_sleep_wake *wk)
{
	static const struct { const char *bus; int max; } b[] = {
		{ "pci", MON_SLEEP_PCI_SEEN }, { "usb", MON_SLEEP_USB_SEEN },
	};
	_Static_assert(MON_SLEEP_USB_SEEN <= MON_SLEEP_PCI_SEEN,
	    "a USB device's name fits a");
	char	a[MON_SLEEP_PCI_SEEN][MON_SLEEP_ADDR], (*in)[PATH_MAX];
	size_t	j;
	int	i, n, nin, total;

	memset(wk, 0, sizeof(*wk));
	/* No room to tell a keyboard's path: nothing touched. */
	if ((in = calloc(MON_SLEEP_INPUTS, sizeof(*in))) == NULL)
		return;
	nin = mon_sleep_anchors(sysroot, in, MON_SLEEP_INPUTS, &total);
	if (total > nin)
		wk->incap = total;
	for (j = 0; j < sizeof(b) / sizeof(b[0]); j++) {
		n = mon_sleep_devs(sysroot, b[j].bus, a, b[j].max);
		for (i = 0; i < n; i++)
			mon_sleep_wake_one(sysroot, b[j].bus, a[i], in, nin,
			    wk);
	}
	free(in);
	if (wk->kept[0] == '\0' && wk->left[0] == '\0')
		(void)strlcpy(wk->kept, "wake kept: none", sizeof(wk->kept));
}

int
mon_sleep_wake_back(const char *sysroot, struct mon_sleep_wake *wk)
{
	struct mon_sleep_dev	*o;
	char			 dev[PATH_MAX], real[PATH_MAX], path[PATH_MAX];
	char			 id[MON_SLEEP_ID];
	int			 i, lost = 0;

	for (i = 0; i < wk->n; i++) {
		o = &wk->dev[i];
		o->lost = 0;
		(void)snprintf(dev, sizeof(dev), "%s/bus/%s/devices/%s",
		    sysroot, o->bus, o->addr);
		mon_sleep_id(dev, o->bus, id, sizeof(id));
		if (snprintf(path, sizeof(path), "%s/power/wakeup", dev) >=
		    (int)sizeof(path) || realpath(dev, real) == NULL ||
		    strcmp(real, o->real) != 0 || strcmp(id, o->id) != 0)
			o->lost = MON_SLEEP_LOST_CHANGED;
		else if (sys_put(path, "enabled") != 0)
			o->lost = MON_SLEEP_LOST_WRITE;
		if (o->lost != 0)
			lost++;
	}
	return (lost);
}

int
mon_sleep_wake_enabled(const char *procroot, char *buf, size_t len)
{
	char	path[PATH_MAX], row[256], *dev, *st, *last;
	int	rows = 0, n = 0;
	FILE	*fp;

	(void)snprintf(path, sizeof(path), "%s/acpi/wakeup", procroot);
	if ((fp = fopen(path, "re")) == NULL)
		return (-1);
	(void)strlcpy(buf, "wake enabled:", len);
	while (rows++ < 512 && fgets(row, sizeof(row), fp) != NULL) {
		if (rows == 1 || (dev = strtok_r(row, " \t\n", &last)) ==
		    NULL || strtok_r(NULL, " \t\n", &last) == NULL ||
		    (st = strtok_r(NULL, " \t\n", &last)) == NULL)
			continue;
		if (*st == '*')
			st++;
		if (strcmp(st, "enabled") != 0)
			continue;
		(void)strlcat(buf, " ", len);
		(void)strlcat(buf, dev, len);
		n++;
	}
	(void)fclose(fp);
	if (n == 0)
		(void)strlcat(buf, " none", len);
	return (0);
}

int
mon_scrub_cycles(const struct dev_box *box, size_t g)
{
	const struct dev_one	*o = &box->g[g];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];

	return (dev_box_usable(box, g) && (int)o->fi != box->disp &&
	    box->fn[o->fi].held && o->first == 0 && o->fails == 0 &&
	    o->boot_fails == 0 && r != NULL && r->state == GPU_ALLOWED);
}

/* A NIC's rank among the NICs as far: held, then wired. */
static uint32_t
mon_scrub_uplink_rank(const struct gpu_fn *f, uint32_t why)
{
	return (why << 2 | (f->held ? 2 : 0) |
	    ((f->cls >> 8) == GPU_NET_WIRED ? 1 : 0));
}

uint32_t
mon_scrub_uplink(const struct dev_box *box, int *g, int *with)
{
	const struct gpu_fn	*f;
	uint32_t		 rank, best = 0;
	size_t			 i;
	int			 w, bw = -1;

	*g = -1;
	if (with != NULL)
		*with = -1;
	if (box->box == GPU_BOX_SCAN_FAILED)
		return (HELPER_NET_UPLINK_UNREAD);
	for (i = 0; i < box->ng; i++) {
		f = &box->fn[box->g[i].fi];
		if (!gpu_is_net(f))
			continue;
		rank = mon_scrub_uplink_rank(f, dev_net_why(box, i, &w));
		if (rank > best) {
			best = rank;
			bw = w;
			*g = (int)i;
		}
	}
	if (with != NULL)
		*with = bw;
	return (*g < 0 ? HELPER_NET_UPLINK_GROUP : best >> 2);
}

uint32_t
mon_scrub_net_uplink(const struct dev_box *box, int trunk, int measuring,
    int *g, int *with)
{
	const struct gpu_row	*r;
	size_t			 i;

	if (with != NULL)
		*with = -1;
	if ((*g = trunk) >= 0)
		return (HELPER_NET_UPLINK_HELD);
	/* A READY card with an allowed row: a release row or a record. */
	for (i = 0; i < box->ng; i++)
		if ((int)i != measuring && dev_box_usable(box, i) &&
		    box->g[i].hand == GPU_HAND_READY &&
		    gpu_is_net(&box->fn[box->g[i].fi]) &&
		    (r = box->g[i].row[gpu_path_slot(GPU_VFIO)]) != NULL &&
		    r->state == GPU_ALLOWED) {
			*g = (int)i;
			return (HELPER_NET_UPLINK_HELD);
		}
	return (mon_scrub_uplink(box, g, with));
}

uint32_t
mon_scrub_net_wifi(const struct dev_box *box, const int *trunk, size_t n,
    int *g, int *with)
{
	*with = -1;
	*g = -1;
	if (box->box == GPU_BOX_SCAN_FAILED)
		return (HELPER_NET_UPLINK_UNREAD);
	if ((*g = dev_net_unwired(box, trunk, n)) < 0)
		return (0);
	return (dev_net_state(box, trunk, n, -1, (size_t)*g, with));
}

int
mon_scrub_settled(const struct dev_box *box, int role)
{
	size_t	g;
	uint8_t	h;

	for (g = 0; g < box->ng; g++) {
		if (gpu_role_of(&box->fn[box->g[g].fi]) != role ||
		    !mon_scrub_cycles(box, g))
			continue;
		h = box->g[g].hand;
		if (h != GPU_HAND_READY && h != GPU_HAND_HELD &&
		    h != GPU_HAND_IN_USE)
			return (0);
	}
	return (1);
}

int
mon_scrub_pick(const struct dev_box *box)
{
	size_t	g;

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
mon_scrub_job_of(const struct dev_box *box, size_t g, struct mon_scrub_job *job)
{
	const struct dev_one	*o = &box->g[g];
	const struct gpu_fn	*gf = &box->fn[o->fi];
	const struct gpu_row	*r = o->row[gpu_path_slot(GPU_VFIO)];
	size_t			 j;

	memset(job, 0, sizeof(*job));
	if (gf->group < 0 || r == NULL)
		return (-1);
	(void)strlcpy(job->fn[job->nfn++], gf->addr, MON_SCRUB_ADDR);
	for (j = 0; j < box->n; j++) {
		if (j == o->fi || !box->fn[j].held || !dev_of_unit(box, g, j))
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
	/* The gate's reset; check 5 unproven: its bus only. */
	job->reset = (o->unproven & (1U << GPU_GATE_RESET)) ? GPU_RESET_BUS :
	    o->reset;
	if (gf->parent >= 0)
		(void)strlcpy(job->bridge, box->fn[gf->parent].addr,
		    sizeof(job->bridge));
	/* The root port: the last bridge of the facts, read at boot. */
	if (o->facts.nbr > 0)
		(void)strlcpy(job->root, o->facts.br[o->facts.nbr - 1].addr,
		    sizeof(job->root));
	job->alone = o->alone;
	job->net = gpu_is_net(gf);
	return (0);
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
		 * monitor's descriptors.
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
	s->by = now_ms(s) + HAND_MS;
	return (0);
}

/*
 * A child's answer off its end, the channel closed either way, with the
 * n descriptors it owes (0, or the take's 2) into fds: 0, or -1 with
 * a->text saying why, "no answer" for none that reads.
 */
static int
hand_recv(struct mon_scrub *s, struct hand_ans *a, int *fds, size_t n)
{
	int	got[2], nfd, i, rc;

	rc = net_rec_recv_fds(s->ch, a, sizeof(*a), got, &nfd);
	(void)close(s->ch);
	s->ch = -1;
	a->text[sizeof(a->text) - 1] = '\0';
	if (rc == 0 && (size_t)nfd == n) {
		for (i = 0; i < nfd; i++)
			fds[i] = got[i];
		return (0);
	}
	for (i = 0; i < nfd; i++)
		(void)close(got[i]);
	for (i = 0; (size_t)i < n; i++)
		fds[i] = -1;
	if (rc != 0)
		(void)strlcpy(a->text, "no answer", sizeof(a->text));
	return (-1);
}

static void	hold_start(struct mon_scrub *);
static void	reap_wait(struct mon_scrub *, int, uint64_t);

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

/*
 * code raised for the GPU, once a boot a code of class 5 or its own.  A
 * NIC's setup failed or taken is the net VM's (ALERT_NET_NIC_SETUP): the
 * GPU's words send a VM to its next path, and the net VM has none.
 */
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
	if (s->job.net && code == ALERT_GPU_SETUP_FAILED)
		code = ALERT_NET_NIC_SETUP;
	else if (s->job.net && code == ALERT_GPU_HAND_TAKEN)
		code = ALERT_NET_NIC_TAKEN;
	if (s->ops->alert != NULL)
		s->ops->alert(code, s->g);
}

/* The card fails check GPU_GATE_HELD, for the boot: it stays held. */
static void
gate_held(struct dev_one *o)
{
	o->boot_fails |= 1U << GPU_GATE_HELD;
	o->fails |= 1U << GPU_GATE_HELD;
	if (o->first == 0 || o->first > GPU_GATE_HELD)
		o->first = GPU_GATE_HELD;
}

/*
 * The cycle's end with a reason the hand-off found (s->held), after the
 * hold: held for the boot, its alert once; "left on vfio-pci" first.
 */
static void
held_end(struct mon_scrub *s)
{
	struct dev_one	*o = s->o;
	char		 w[160];

	o->hand = GPU_HAND_HELD;
	if (s->left) {
		o->hand_why = GPU_HELD_LEFT;
		gate_held(o);
		hand_alert(s, ALERT_GPU_LEFT);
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

/* The hold child forked: the reset after, the hold. */
static void
hold_start(struct mon_scrub *s)
{
	if (hand_fork(s, hold_child, 0) != 0) {
		say(s, "no hold child: %s", strerror(errno));
		s->reset_bad = 1;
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
	struct dev_one	*o = s->o;
	size_t		 i;

	/* A descriptor lives: no reset ran, the card stays on vfio-pci. */
	if (s->busy) {
		gate_held(o);
		held_for(s, GPU_HELD_FD_LIVES, 0, ALERT_GPU_FD_LIVES);
		held_end(s);
		return;
	}
	for (i = 0; i < s->job.nfn; i++)
		if (!hand_held(s, s->job.fn[i])) {
			say(s, "%s is not held: left on vfio-pci",
			    s->job.fn[i]);
			s->left = 1;
		}
	/* A reset that failed holds it for the boot. */
	if (s->reset_bad && s->held == GPU_HELD_NONE) {
		s->held = GPU_HELD_RESET;
		s->held_alert = ALERT_GPU_RESET_FAILED;
	}
	/*
	 * After its guest, the card held for the rest of the boot: its
	 * memory holds what the guest left there, which a reset does not
	 * clear, and nothing wipes it.  A NIC goes only to the net VM and
	 * keeps no guest's data past its reset: to check again, for the
	 * trunk's next start.
	 */
	if (s->held == GPU_HELD_NONE && s->job.net) {
		o->hand = GPU_HAND_CHECK;
		o->hand_why = GPU_HELD_NONE;
		say(s, "the hold after its guest: to check again");
		s->phase = MON_SCRUB_IDLE;
		return;
	}
	if (s->held == GPU_HELD_NONE)
		s->held = GPU_HELD_USED;
	held_end(s);
}


/* A run's own state, none of the last run's: for GPU o, index g. */
static void
run_reset(struct mon_scrub *s, const struct mon_scrub_job *job,
    struct dev_one *o, size_t g)
{
	s->job = *job;
	s->o = o;
	s->g = g;
	s->text[0] = '\0';
	s->left = s->reset_bad = 0;
	memset(&s->probe, 0, sizeof(s->probe));
	s->held = GPU_HELD_NONE;
	s->held_check = 0;
	s->held_alert = 0;
	s->vfio[0] = s->vfio[1] = -1;
	s->after = s->busy = 0;
	o->hand = GPU_HAND_TAKING;
}

/* The job of GPU o's first function alone, when its card gives none. */
static void
job_alone(const struct dev_box *box, const struct dev_one *o,
    struct mon_scrub_job *job)
{
	memset(job, 0, sizeof(*job));
	(void)strlcpy(job->fn[0], box->fn[o->fi].addr, sizeof(job->fn[0]));
	job->group = box->fn[o->fi].group;
}

/*
 * The hold after a guest's end: no take, no probe; the hold child, then
 * held for the boot, used, or for the end's reason with its alert.
 */
static void
hold_after(struct mon_scrub *s, struct dev_box *box, size_t g)
{
	struct mon_scrub_job	 job;
	struct dev_one		*o = &box->g[g];

	if (mon_scrub_job_of(box, g, &job) != 0)
		job_alone(box, o, &job);
	run_reset(s, &job, o, g);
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
		held_for(s, GPU_HELD_HANDOFF, 0,
		    ALERT_GPU_HANDOFF_FAILED);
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
	struct dev_one	*o = s->o;

	say(s, "the child %d not reaped in %d ms after its kill: wedged",
	    (int)s->child, HAND_REAP_MS);
	s->child = -1;
	if (s->ch >= 0)
		(void)close(s->ch);
	s->ch = -1;
	vfio_close(s);
	o->hand = GPU_HAND_HELD;
	o->hand_why = GPU_HELD_WEDGED;
	gate_held(o);
	hand_alert(s, ALERT_GPU_WEDGED);
	s->phase = MON_SCRUB_IDLE;
}

/* The child's answer not in by ms: killed, its channel closed, said. */
static void
no_answer(struct mon_scrub *s, const char *what, int ms)
{
	hand_kill(s, s->child);
	(void)close(s->ch);
	s->ch = -1;
	say(s, "the %s child gave no answer in %d ms; killed", what, ms);
}

/*
 * The GPU's ids, for its record's identity, read at the probe: the
 * vendor and device again, not the boot scan's alone, so a record is
 * judged on the device there now.
 */
static void
ids_read(struct mon_scrub *s)
{
	char	dir[PATH_MAX], v[32];

	if (snprintf(dir, sizeof(dir), "%s/bus/pci/devices/%s", s->sysroot,
	    s->job.fn[0]) >= (int)sizeof(dir))
		return;
	if (sys_line(dir, "vendor", v, sizeof(v)) == 0)
		s->job.id.vendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "device", v, sizeof(v)) == 0)
		s->job.id.device = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "subsystem_vendor", v, sizeof(v)) == 0)
		s->job.id.subvendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "subsystem_device", v, sizeof(v)) == 0)
		s->job.id.subdevice = (uint32_t)strtoul(v, NULL, 16);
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
	struct dev_one		*o = s->o;
	struct gpu_rom_rec	 rec, seen;
	struct gpu_rom_note	 note;
	int			 rc, has = 0, ans, n;

	/* This probe's proofs: they hold until the next probe. */
	o->hand_at.refused = a->refused;
	o->hand_at.proven = a->proven & ~a->refused;
	o->alone = a->alone;
	s->job.alone = a->alone;	/* this run's hold resets the bus too */
	o->rom_bar = a->bar;
	say(s, "probed: %s; ATS on %#x",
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
	say(s, "the ROM: %s", gpu_rom_words(ans));
	/*
	 * The note: its guest's use checked, removed; a change after
	 * it, written again with the changed digest, so a later
	 * boot's approval can match it.
	 */
	if (has && ans == GPU_ROM_APPROVED && s->ops->note_drop != NULL)
		s->ops->note_drop(&s->job.id);
	if (has && ans == GPU_ROM_CHANGED_VM && !note.changed &&
	    s->ops->note != NULL) {
		note.changed = 1;
		memcpy(note.sha, seen.sha, sizeof(note.sha));
		s->ops->note(&note);
	}
	if (has && ans == GPU_ROM_CHANGED_VM)
		(void)strlcpy(o->user, note.session, sizeof(o->user));
	if (ans == GPU_ROM_APPROVED) {
		o->rom = seen;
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
	hold_start(s);
}

int
mon_scrub_start(struct mon_scrub *s, const struct mon_scrub_job *job,
    struct dev_one *o, size_t g)
{
	size_t	i, n = 0;

	if (s->phase != MON_SCRUB_IDLE || !mon_scrub_hand_ok(o->hand, 0) ||
	    job->nfn == 0 || job->nfn > MON_SCRUB_FNS)
		return (-1);
	run_reset(s, job, o, g);
	ids_read(s);
	for (i = 0; i < s->job.nfn; i++)
		n += (size_t)snprintf(s->fns + n, sizeof(s->fns) - n, "%s%s",
		    i != 0 ? "," : "", s->job.fn[i]);
	say(s, "starts: %zu functions (%s), group %d, %s", s->job.nfn, s->fns,
	    s->job.group, s->job.reset == GPU_RESET_FLR ? "FLR" :
	    s->job.reset == GPU_RESET_HCRST ? "the VMM's HCRST" :
	    "the bridge's reset");
	if (hand_fork(s, take_child, 0) != 0) {
		say(s, "no take child: %s", strerror(errno));
		held_for(s, GPU_HELD_HANDOFF, 0,
		    ALERT_GPU_HANDOFF_FAILED);
		held_end(s);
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
	if (s->phase != MON_SCRUB_TAKE && s->phase != MON_SCRUB_HOLD &&
	    s->phase != MON_SCRUB_PROBE)
		return (1000);
	if (s->by <= now)
		return (0);
	return (s->by - now < 1000 ? (int)(s->by - now) : 1000);
}

int
mon_scrub_step(struct mon_scrub *s, int ch)
{
	struct hand_ans	a;
	uint64_t	now = now_ms(s);
	int		fds[2];

	switch (s->phase) {
	case MON_SCRUB_TAKE:
		if (ch && s->ch >= 0) {
			if (hand_recv(s, &a, fds, 2) == 0 && a.code == 0) {
				mon_text_add(s->text, sizeof(s->text),
				    "take: %s", a.text);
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
			mon_text_add(s->text, sizeof(s->text),
			    "take: %s", a.text);
			say(s, "not taken: %s", a.text);
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_HANDOFF_FAILED);
		} else if (now >= s->by) {
			no_answer(s, "take", HAND_MS);
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_HANDOFF_FAILED);
			mon_text_add(s->text, sizeof(s->text),
			    "take: no answer");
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
			no_answer(s, "probe", HAND_MS);
			vfio_close(s);
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_HANDOFF_FAILED);
			if (s->child == -1)
				hold_start(s);
			else
				reap_wait(s, MON_SCRUB_TAKE_REAP, now);
		}
		break;
	case MON_SCRUB_TAKE_REAP:
	case MON_SCRUB_TAKEN_REAP:
	case MON_SCRUB_PROBE_REAP:
		if (now >= s->reap_by)
			wedged(s);
		break;
	case MON_SCRUB_HOLD:
		if (ch && s->ch >= 0) {
			/* No answer: the reset is not known to have run. */
			if (hand_recv(s, &a, NULL, 0) != 0 ||
			    (a.code & HAND_RESET))
				s->reset_bad = 1;
			if (a.code & HAND_BUSY)
				s->busy = 1;
			mon_text_add(s->text, sizeof(s->text),
			    "hold: %s", a.text);
			say(s, "held again: %s", a.text);
		} else if (now >= s->by) {
			no_answer(s, "hold", HAND_HOLD_MS);
			/* The reset not known to have run; the read-back says
			 * whether the card is held. */
			s->reset_bad = 1;
			mon_text_add(s->text, sizeof(s->text),
			    "hold: no answer");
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
mon_scrub_tick(struct mon_scrub *s, struct dev_box *box, int ch)
{
	struct mon_scrub_job	job;
	struct dev_one		*o;
	int			 g;

	if (s->phase == MON_SCRUB_IDLE && (g = mon_scrub_pick(box)) >= 0 &&
	    box->g[g].hand == GPU_HAND_ENDED) {
		hold_after(s, box, (size_t)g);
		return (mon_scrub_step(s, ch));
	}
	if (s->phase == MON_SCRUB_IDLE && (g = mon_scrub_pick(box)) >= 0) {
		o = &box->g[g];
		/* The gate and the topology again, before every take. */
		gpu_gate(s->sysroot, box, (size_t)g, GPU_EXPECT_STUB);
		if (o->fails != 0) {
			job_alone(box, o, &job);
			run_reset(s, &job, o, (size_t)g);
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
			return (mon_scrub_step(s, ch));
		}
		if (mon_scrub_job_of(box, (size_t)g, &job) != 0) {
			job_alone(box, o, &job);
			run_reset(s, &job, o, (size_t)g);
			say(s, "its card has no group, or past %d functions",
			    MON_SCRUB_FNS);
			held_for(s, GPU_HELD_HANDOFF, 0,
			    ALERT_GPU_HANDOFF_FAILED);
			held_end(s);
		} else
			(void)mon_scrub_start(s, &job, o, (size_t)g);
	}
	return (mon_scrub_step(s, ch));
}

int
mon_scrub_reaped(struct mon_scrub *s, pid_t pid, int status)
{
	if (pid <= 0)
		return (0);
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

uint32_t
mon_scrub_resetting(const struct mon_scrub *s, const struct dev_box *box)
{
	uint32_t	m = 0;
	size_t		g;

	for (g = 0; g < box->ng && g < 32; g++)
		if ((s->child != -1 && s->o == &box->g[g]) ||
		    box->g[g].hand == GPU_HAND_IN_USE ||
		    box->g[g].hand == GPU_HAND_ENDED)
			m |= 1u << g;
	return (m);
}

int
mon_scrub_ch(const struct mon_scrub *s)
{
	return (s->ch);
}

int
mon_scrub_give(struct mon_scrub *s, struct dev_box *box, size_t g,
    const char *vm, uint64_t now, int *container, int *group, char *fns,
    size_t len)
{
	struct mon_scrub_job	 job;
	struct gpu_rom_note	 note;
	struct dev_one		*o;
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
mon_scrub_end(struct dev_box *box, size_t g, int why, int check,
    uint32_t alert)
{
	struct dev_one	*o;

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
mon_scrub_approve(struct mon_scrub *s, struct dev_box *box, const char *addr,
    uint16_t vendor, uint16_t device, const char *pass, uint64_t now)
{
	struct gpu_rom_rec	 rec;
	struct dev_one		*o = NULL;
	size_t			 g;
	int			 throttled = 0;

	for (g = 0; g < box->ng && o == NULL; g++)
		if (strcmp(box->fn[box->g[g].fi].addr, addr) == 0)
			o = &box->g[g];
	if (o == NULL)
		return (HELPER_APPROVE_NONE);
	/* The card F9 showed, at addr now and in the reading recorded. */
	if (box->fn[o->fi].vendor != vendor ||
	    box->fn[o->fi].device != device ||
	    (strcmp(o->rom.id.addr, addr) == 0 &&
	    (o->rom.id.vendor != vendor || o->rom.id.device != device)))
		return (HELPER_APPROVE_OTHER);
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
	if (s->ops->screen_check == NULL ||
	    !s->ops->screen_check(pass, &throttled))
		return (throttled ? HELPER_APPROVE_WAIT : HELPER_APPROVE_PASS);
	rec = o->rom;
	rec.when = now;
	rec.how = GPU_ROM_HOW_HERE;
	if (s->ops->record(&rec) != 0)
		return (HELPER_APPROVE_WRITE);
	/* The full cycle again: its first probe finds the record. */
	o->hand = GPU_HAND_CHECK;
	o->hand_why = GPU_HELD_NONE;
	o->hand_check = 0;
	return (HELPER_APPROVE_OK);
}

int
mon_scrub_revoke(struct mon_scrub *s, struct dev_box *box,
    const struct gpu_rom_id *id)
{
	struct dev_one	*o = NULL;
	size_t		 g;
	int		 rc;

	for (g = 0; g < box->ng; g++)
		if (strcmp(box->fn[box->g[g].fi].addr, id->addr) == 0) {
			o = &box->g[g];
			break;
		}
	if (o != NULL && (o->hand == GPU_HAND_TAKING ||
	    o->hand == GPU_HAND_PROBING || o->hand == GPU_HAND_HOLDING))
		return (HELPER_REVOKE_BUSY);
	if (s->ops->record_drop == NULL)
		return (HELPER_REVOKE_NO_WORLD);
	if ((rc = s->ops->record_drop(id)) != 0)
		return (rc > 0 ? HELPER_REVOKE_NONE : HELPER_REVOKE_WRITE);
	/* The card the record named: its probe's reading is that card's. */
	if (o != NULL && o->hand == GPU_HAND_READY &&
	    o->rom.id.vendor == id->vendor && o->rom.id.device == id->device &&
	    o->rom.id.subvendor == id->subvendor &&
	    o->rom.id.subdevice == id->subdevice)
		mon_scrub_end(box, g, GPU_HELD_NO_RECORD, 0, 0);
	return (HELPER_REVOKE_OK);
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
	hand_kill(s, s->child);
	if (s->ch >= 0)
		(void)close(s->ch);
	s->ch = -1;
	s->child = -1;
	s->phase = MON_SCRUB_IDLE;
}
