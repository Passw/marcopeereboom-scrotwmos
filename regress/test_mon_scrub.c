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
 * test_mon_scrub -- the monitor's hand-off of a held GPU
 * (lib/libsession/mon_scrub.c), on a fake sysroot whose writes a fake
 * kernel takes, a fake clock, a fake VFIO, and real take, probe and
 * hold children: the order, each reason, the deadlines, the hold, the
 * states, the alerts, F9's words.
 */

#define _GNU_SOURCE	/* mkdtemp, symlink, nftw */

#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/session.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/sysfs.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"
#include "lib/libdigest/sha256.h"
#include "vmm/vmm_exit.h"

#include <linux/vfio.h>


static void	dump_lines(void);
static void	fds_note(void);

/* An assert, the leg's captured lines after a failed one. */
static void
check(int ok, const char *what)
{
	if (!tally_check(ok, "%s", what))
		dump_lines();
}

#define GPU0	"0000:01:00.0"
#define AUD0	"0000:01:00.1"
#define BRIDGE	"0000:00:01.0"
#define GROUP	14

/* The fake world: its roots, the kernel's faults, what was seen. */
static char	root[64], sysr[96], devr[96], wlog[128];
static uint64_t	clk;			/* the fake clock, ms */
static int	f_bind = 0;		/* a bind not taken */
static int	f_unbind = 0;		/* vfio-pci's unbinds not taken */
static int	f_reset = 0;		/* a reset refused */
static int	f_hang = 0;		/* the take hangs at its override */
static int	f_hold_hang = 0;	/* the hold hangs at its reset */
static int	f_nokill = 0;		/* a child SIGKILL does not end */
static int	f_busy = 0;		/* the group's open: EBUSY this often */
static int	f_eagain = 0;		/* the bus reset's EAGAINs first */
static int	f_late = 0;		/* the kernel gives up on the link */

static void	cfg_link(const char *, uint16_t, uint8_t);
static struct gpu_rom_note	notes[4];	/* the notes written */
static int	nnote, ndrop;
static struct gpu_rom_rec	recorded;	/* F9's approval, written */
static int	nrecord, f_record;	/* written; the write fails */
static int	ndropped, f_drop;	/* evicted; 0, 1 none, -1 stays */
static int	forks;
static uint32_t	alerts[8];
static size_t	nalert;
static char	lines[64][2 * MON_SCRUB_TEXT + 128];
static size_t	nline;

/* A failed leg's lines, for its reader. */
static void
dump_lines(void)
{
	size_t	i;

	for (i = 0; i < nline; i++)
		fprintf(stderr, "    | %.300s\n", lines[i]);
}

static uint64_t
fk_now(void)
{
	return (clk);
}

static pid_t	last_child = -1;

static pid_t
fk_fork(void)
{
	pid_t	pid;

	forks++;
	if ((pid = fork()) > 0)
		last_child = pid;
	return (pid);
}

static int
fk_kill(pid_t pid, int sig)
{
	if (f_nokill)
		return (0);	/* a child the kernel holds: no end */
	return (kill(pid, sig));
}

/* One line onto the write log: its writer's pid, the file, the value. */
static void
wlog_add(const char *rel, const char *val)
{
	FILE	*f;

	if ((f = fopen(wlog, "a")) != NULL) {
		fprintf(f, "%d %s %s\n", (int)getpid(), rel, val);
		(void)fclose(f);
	}
}

/* A reset's file: a function's reset, or a bridge's. */
static int
is_reset(const char *rel)
{
	size_t	n = strlen(rel);

	return ((n > 6 && strcmp(rel + n - 6, "/reset") == 0) ||
	    strstr(rel, "/reset_subordinate") != NULL);
}

/*
 * The fake kernel: a bind links the function to its driver when its
 * override names it, an unbind unlinks it; every other file is written
 * as it is.  Each write logged first.
 */
static int
fk_write(const char *sysroot, const char *rel, const char *val)
{
	char		 path[PATH_MAX], drv[64], ov[64], lnk[PATH_MAX];
	const char	*p;
	FILE		*f;
	size_t		 n;

	wlog_add(rel, val);
	fds_note();
	if (strncmp(rel, "bus/pci/drivers/", 16) == 0 &&
	    (p = strchr(rel + 16, '/')) != NULL) {
		n = (size_t)(p - (rel + 16));
		if (n >= sizeof(drv))
			return (-1);
		memcpy(drv, rel + 16, n);
		drv[n] = '\0';
		(void)snprintf(lnk, sizeof(lnk), "%s/bus/pci/devices/%s/driver",
		    sysroot, val);
		if (strcmp(p, "/bind") == 0) {
			(void)snprintf(path, sizeof(path),
			    "%s/bus/pci/devices/%s/driver_override", sysroot,
			    val);
			ov[0] = '\0';
			if ((f = fopen(path, "r")) != NULL) {
				if (fgets(ov, sizeof(ov), f) == NULL)
					ov[0] = '\0';
				(void)fclose(f);
			}
			ov[strcspn(ov, "\n")] = '\0';
			if (strcmp(ov, drv) != 0)
				return (-1);
			if (f_bind)
				return (0);	/* taken, and ignored */
			(void)snprintf(path, sizeof(path),
			    "../../../../bus/pci/drivers/%s", drv);
			return (symlink(path, lnk));
		}
		if (strcmp(p, "/unbind") == 0) {
			if (strcmp(drv, "vfio-pci") == 0 && f_unbind > 0) {
				f_unbind--;
				return (0);
			}
			return (unlink(lnk));
		}
	}
	if (f_hang && strstr(rel, "driver_override") != NULL &&
	    strcmp(val, "vfio-pci") == 0)
		for (;;)
			(void)pause();
	if (f_hold_hang && is_reset(rel))
		for (;;)
			(void)pause();
	if (f_reset && is_reset(rel))
		return (-1);
	if (f_eagain > 0 && strstr(rel, "/reset_subordinate") != NULL) {
		f_eagain--;
		errno = EAGAIN;
		return (-1);
	}
	if (f_late != 0 && strstr(rel, "/reset_subordinate") != NULL) {
		if (f_late > 0)
			cfg_link(BRIDGE, 0x3084, 4);
		errno = ENOTTY;
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "%s/%s", sysroot, rel);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	fprintf(f, "%s\n", val);
	return (fclose(f) == 0 ? 0 : -1);
}

static void
fk_alert(uint32_t code, size_t g)
{
	if (nalert < sizeof(alerts) / sizeof(alerts[0]))
		alerts[nalert++] = code;
}

static void
fk_say(const char *line)
{
	if (nline < sizeof(lines) / sizeof(lines[0]))
		(void)strlcpy(lines[nline++], line, sizeof(lines[0]));
}

/*
 * The fake VFIO: a viable group, an attach, a device for each function
 * with its reset flag, a hot reset that reaches the card alone, a config
 * region and a ROM of fk_rom's bytes; each fault a flag.
 */
#define CFG_OFF		0x100000
#define ROM_OFF		0x200000
#define ROM_LEN		(64 * 1024)
static uint8_t	fk_romb[ROM_LEN];
static uint64_t	f_romsize = ROM_LEN;	/* the ROM region's size */
static int	f_eperm, f_noreset, f_hot_other, f_romshort, f_viable = 1;
static int	f_probe_hang, f_romerr;
static int	fk_set, fk_iommu;	/* the attach's order, a child's */
/* The record's answer: rc, its digest one bit off, a note. */
static int	f_rec_rc, f_rec_off, f_note;
static uint32_t	f_rec_src = GPU_ROM_SRC_CARD;

/* The descriptors this process holds, onto root/fds: "pid count". */
static void
fds_note(void)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[160];
	FILE		*f;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return;
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.')
			n++;
	(void)closedir(d);
	(void)snprintf(p, sizeof(p), "%s/fds", root);
	if ((f = fopen(p, "a")) != NULL) {
		fprintf(f, "%d %d\n", (int)getpid(), n - 1);	/* not d's */
		(void)fclose(f);
	}
}

/* The most descriptors any child noted: stdio, its end, two of VFIO. */
static int
fds_most(void)
{
	char	p[160];
	FILE	*f;
	int	pid, n, most = -1;

	(void)snprintf(p, sizeof(p), "%s/fds", root);
	if ((f = fopen(p, "r")) == NULL)
		return (-1);
	while (fscanf(f, "%d %d", &pid, &n) == 2)
		if (n > most)
			most = n;
	(void)fclose(f);
	return (most);
}

/* A call out of the kernel's order or convention: logged, refused. */
static int
violation(const char *what)
{
	wlog_add("VIOLATION", what);
	errno = EINVAL;
	return (-1);
}

static int
fk_ioctl(int fd, unsigned long req, void *arg)
{
	struct vfio_group_status		*st = arg;
	struct vfio_device_info			*di = arg;
	struct vfio_region_info			*ri = arg;
	struct vfio_pci_hot_reset_info		*hi = arg;

	if (f_probe_hang)
		for (;;)
			(void)pause();
	switch (req) {
	case VFIO_GROUP_GET_STATUS:
		fds_note();
		st->flags = f_viable ? VFIO_GROUP_FLAGS_VIABLE : 0;
		return (0);
	case VFIO_GROUP_SET_CONTAINER:
		/* The group's, a pointer to the container's descriptor. */
		if (fd != 5 || *(int *)arg != 4)
			return (violation("SET_CONTAINER"));
		fk_set = 1;
		return (0);
	case VFIO_GROUP_UNSET_CONTAINER:
		if (fd != 5 || !fk_set)
			return (violation("UNSET_CONTAINER"));
		return (0);
	case VFIO_SET_IOMMU:
		/* The container's, after the attach, the type by value. */
		if (fd != 4 || !fk_set ||
		    (uintptr_t)arg != VFIO_TYPE1v2_IOMMU)
			return (violation("SET_IOMMU"));
		if (f_eperm) {
			errno = EPERM;
			return (-1);
		}
		fk_iommu = 1;
		return (0);
	case VFIO_GROUP_GET_DEVICE_FD:
		if (fd != 5 || !fk_iommu || (strcmp(arg, GPU0) != 0 &&
		    strcmp(arg, AUD0) != 0))
			return (violation("GET_DEVICE_FD"));
		return (open("/dev/null", O_RDWR | O_CLOEXEC));
	case VFIO_DEVICE_GET_INFO:
		di->flags = f_noreset ? 0 : VFIO_DEVICE_FLAGS_RESET;
		return (0);
	case VFIO_DEVICE_GET_PCI_HOT_RESET_INFO:
		hi->count = f_hot_other ? 2 : 1;
		hi->devices[0].group_id = GROUP;
		hi->devices[0].segment = 0;
		hi->devices[0].bus = 1;
		hi->devices[0].devfn = 0;
		hi->devices[1].group_id = GROUP + 1;
		hi->devices[1].bus = 2;
		hi->devices[1].devfn = 0;
		return (0);
	case VFIO_DEVICE_GET_REGION_INFO:
		if (ri->argsz < sizeof(*ri))
			return (violation("GET_REGION_INFO argsz"));
		if (f_romerr && ri->index == VFIO_PCI_ROM_REGION_INDEX) {
			errno = EIO;
			return (-1);
		}
		if (ri->index == VFIO_PCI_CONFIG_REGION_INDEX) {
			ri->offset = CFG_OFF;
			ri->size = 256;
			ri->flags = VFIO_REGION_INFO_FLAG_READ;
		} else if (ri->index == VFIO_PCI_ROM_REGION_INDEX) {
			ri->offset = ROM_OFF;
			ri->size = f_romsize;
			ri->flags = f_romsize != 0 ?
			    VFIO_REGION_INFO_FLAG_READ : 0;
		} else
			return (-1);
		return (0);
	default:
		errno = ENOTTY;
		return (-1);
	}
}

static ssize_t
fk_pread(int fd, void *buf, size_t n, off_t off)
{
	if (off >= CFG_OFF && off < CFG_OFF + 256) {
		memset(buf, 0, n);
		return ((ssize_t)n);
	}
	off -= ROM_OFF;
	if (off < 0 || (uint64_t)off >= f_romsize ||
	    (f_romshort && off >= ROM_LEN / 2))
		return (0);
	if ((uint64_t)off + n > ROM_LEN)
		n = off < ROM_LEN ? ROM_LEN - (size_t)off : 0;
	if (n == 0)
		return (0);
	memcpy(buf, fk_romb + off, n);
	return ((ssize_t)n);
}

static ssize_t
fk_pwrite(int fd, const void *buf, size_t n, off_t off)
{
	return ((ssize_t)n);
}

static const struct mon_vfio_ops	fk_vfio = {
	.ioctl = fk_ioctl,
	.pread = fk_pread,
	.pwrite = fk_pwrite,
};

/* The ROM: one image of 32 KiB that says it is the last, then 0xff. */
static void
fk_rom_init(void)
{
	memset(fk_romb, 0xff, sizeof(fk_romb));
	memset(fk_romb, 0x11, 32 * 1024);
	fk_romb[0] = 0x55;
	fk_romb[1] = 0xaa;
	fk_romb[0x18] = 0x1c;
	fk_romb[0x19] = 0;
	memcpy(fk_romb + 0x1c, "PCIR", 4);
	fk_romb[0x1c + 0x0a] = 0x18;
	fk_romb[0x1c + 0x0b] = 0;
	fk_romb[0x1c + 0x10] = 64;		/* 64 sectors: 32 KiB */
	fk_romb[0x1c + 0x11] = 0;
	fk_romb[0x1c + 0x15] = 0x80;
}

/* The record, as the world approved the fake ROM, or not. */
static int
fk_rom_read(const struct gpu_rom_id *id, struct gpu_rom_rec *rec,
    struct gpu_rom_note *note, int *has_note)
{
	memset(rec, 0, sizeof(*rec));
	rec->id = *id;
	rec->src = f_rec_src;
	if (f_rec_src != GPU_ROM_SRC_NONE) {
		rec->len = ROM_LEN;
		rec->watched = 32 * 1024;
		sha256(fk_romb, ROM_LEN, rec->sha);
	}
	rec->sha[0] ^= (uint8_t)f_rec_off;
	*has_note = f_note;
	if (f_note) {
		memset(note, 0, sizeof(*note));
		note->id = *id;
		(void)strlcpy(note->session, "work", sizeof(note->session));
	}
	return (f_rec_rc);
}

static void
fk_note(const struct gpu_rom_note *n)
{
	if (nnote < (int)(sizeof(notes) / sizeof(notes[0])))
		notes[nnote++] = *n;
}

static void
fk_note_drop(const struct gpu_rom_id *id)
{
	ndrop++;
}

static int
fk_record(const struct gpu_rom_rec *rec)
{
	if (f_record)
		return (-1);
	recorded = *rec;
	nrecord++;
	return (0);
}

/* F9's evict: the record removed, or none, or it stays. */
static int
fk_record_drop(const struct gpu_rom_id *id)
{
	(void)id;
	if (f_drop == 0)
		ndropped++;
	return (f_drop);
}

/* The hold child's open of the group: EBUSY when a descriptor lives. */
static int
fk_open(const char *path, int flags)
{
	if (f_busy > 0) {
		f_busy--;
		errno = EBUSY;
		return (-1);
	}
	return (open(path, flags));
}

/* The screen's password, FK_PASS: a wrong one opens the wait f_wait. */
#define FK_PASS	"right"
static int	f_wait;

static int
fk_screen_check(const char *pass, int *throttled)
{
	if ((*throttled = f_wait))
		return (0);
	if (strcmp(pass, FK_PASS) == 0)
		return (1);
	f_wait = 1;
	return (0);
}

static const struct mon_scrub_ops	fk_ops = {
	.now = fk_now,
	.fork = fk_fork,
	.kill = fk_kill,
	.write = fk_write,
	.alert = fk_alert,
	.say = fk_say,
	.vfio = &fk_vfio,
	.rom_read = fk_rom_read,
	.note = fk_note,
	.note_drop = fk_note_drop,
	.record = fk_record,
	.record_drop = fk_record_drop,
	.open = fk_open,
	.screen_check = fk_screen_check,
};

static int
rm_one(const char *p, const struct stat *st, int fl, struct FTW *ftw)
{
	return (remove(p));
}

/* A file under the root, its dirs made, holding val. */
static int
mkfile(const char *dir, const char *rel, const char *val)
{
	char	p[PATH_MAX], *q;
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, rel);
	for (q = p + 1; (q = strchr(q, '/')) != NULL; q++) {
		*q = '\0';
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			return (-1);
		*q = '/';
	}
	if ((f = fopen(p, "w")) == NULL)
		return (-1);
	fputs(val, f);
	return (fclose(f));
}

/*
 * A function's config space: 256 bytes, the capability list on, its PCI
 * Express capability at 0x40 with errs in Device Status.
 */
static void
cfg_make(const char *addr, uint16_t errs)
{
	uint8_t	c[256];
	char	p[PATH_MAX];
	FILE	*f;

	memset(c, 0, sizeof(c));
	c[0x06] = 0x10;
	c[0x34] = 0x40;
	c[0x40] = 0x10;
	c[0x41] = 0;
	c[0x4a] = (uint8_t)errs;
	c[0x4b] = 0xc0;		/* a mark a write-back of two bytes would clear */
	c[0x52] = 0x81;		/* Link Status: gen 1, x8, the link down */
	c[0x70] = 5;		/* Target Link Speed */
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sysr,
	    addr);
	if ((f = fopen(p, "w")) != NULL) {
		(void)fwrite(c, 1, sizeof(c), f);
		(void)fclose(f);
	}
}

/* Bridge addr's Link Status and the Target Link Speed in Link Control 2. */
static void
cfg_link(const char *addr, uint16_t sta, uint8_t target)
{
	uint8_t	b[2];
	char	p[PATH_MAX];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sysr,
	    addr);
	if ((f = fopen(p, "r+")) == NULL)
		return;
	b[0] = (uint8_t)sta;
	b[1] = (uint8_t)(sta >> 8);
	(void)fseek(f, 0x40 + 0x12, SEEK_SET);
	(void)fwrite(b, 1, sizeof(b), f);
	(void)fseek(f, 0x40 + 0x30, SEEK_SET);
	(void)fputc(target, f);
	(void)fclose(f);
}

/* Device Status as the config file holds it: the mark too. */
static int
cfg_errs(const char *addr)
{
	uint8_t	c[256];
	char	p[PATH_MAX];
	FILE	*f;
	int	v = -1;

	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sysr,
	    addr);
	if ((f = fopen(p, "r")) != NULL) {
		if (fread(c, 1, sizeof(c), f) == sizeof(c))
			v = c[0x4a] | c[0x4b] << 8;
		(void)fclose(f);
	}
	return (v);
}

/*
 * A fresh world: the GPU on pci-stub, its audio on none, both overridden
 * pci-stub, FLR on each, BAR1 256 MiB; the fake /dev; the faults off.
 */
static void
world(void)
{
	char	p[PATH_MAX], t[PATH_MAX];

	if (root[0] != '\0')
		(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	(void)strlcpy(root, "/tmp/test_mon_scrub.XXXXXX", sizeof(root));
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		exit(1);
	}
	(void)snprintf(sysr, sizeof(sysr), "%s/sys", root);
	(void)snprintf(devr, sizeof(devr), "%s/dev", root);
	(void)snprintf(wlog, sizeof(wlog), "%s/writes", root);
	(void)mkfile(sysr, "bus/pci/drivers/pci-stub/unbind", "");
	(void)mkfile(sysr, "bus/pci/drivers/vfio-pci/unbind", "");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/driver_override",
	    "pci-stub\n");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/reset_method",
	    "flr bus\n");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x0000000083000000 0x0000000083ffffff 0x0000000000040200\n"
	    "0x0000006000000000 0x000000600fffffff 0x000000000014220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x0000000084000000 0x000000008407ffff 0x0000000000046200\n");
	(void)mkfile(sysr, "bus/pci/devices/" AUD0 "/driver_override",
	    "pci-stub\n");
	(void)mkfile(sysr, "bus/pci/devices/" AUD0 "/reset_method",
	    "af_flr\n");
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/power/control", "auto\n");
	(void)mkfile(sysr, "bus/pci/devices/" AUD0 "/power/control", "auto\n");
	(void)mkfile(sysr, "bus/pci/devices/" BRIDGE "/reset_subordinate",
	    "0\n");
	cfg_make(GPU0, 0x5);
	cfg_make(BRIDGE, 0);
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/" GPU0 "/driver",
	    sysr);
	(void)snprintf(t, sizeof(t), "../../../../bus/pci/drivers/pci-stub");
	(void)symlink(t, p);
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/" GPU0,
	    GROUP);
	(void)mkfile(sysr, t, "");
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/" AUD0,
	    GROUP);
	(void)mkfile(sysr, t, "");
	(void)mkfile(sysr, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "N\n");
	(void)mkfile(devr, "vfio/vfio", "");
	(void)snprintf(t, sizeof(t), "vfio/%d", GROUP);
	(void)mkfile(devr, t, "");
	(void)mkfile(root, "writes", "");
	clk = 1000;
	forks = 0;
	nalert = nline = 0;
}

/* The fake kernel's faults off. */
static void
faults_off(void)
{
	f_bind = f_unbind = f_reset = f_hang = f_hold_hang = 0;
	f_eperm = f_noreset = f_hot_other = f_romshort = f_probe_hang = 0;
	f_romerr = 0;
	f_nokill = 0;
	f_busy = f_eagain = 0;
	nnote = ndrop = 0;
	nrecord = f_record = 0;
	f_viable = 1;
	f_romsize = ROM_LEN;
	f_rec_rc = f_rec_off = f_note = 0;
	f_rec_src = GPU_ROM_SRC_CARD;
	fk_rom_init();
}

/* The writes so far, in order, "rel val" a line, and whether any was ours. */
static int
writes(char *buf, size_t len, int *mine)
{
	char	line[512], *sp;
	FILE	*f;
	int	n = 0;

	buf[0] = '\0';
	*mine = 0;
	if ((f = fopen(wlog, "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (atoi(line) == (int)getpid())
			*mine = 1;
		if ((sp = strchr(line, ' ')) != NULL)
			(void)strlcat(buf, sp + 1, len);
		n++;
	}
	(void)fclose(f);
	return (n);
}

/* Children reaped, each told to the routine; the VMM's when it ends. */
static void
reap(struct mon_scrub *s)
{
	pid_t	pid;
	int	st;

	while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
		(void)mon_scrub_reaped(s, pid, st);
}

/*
 * One run to its end: the routine stepped as the monitor's loop would,
 * the clock moved on 500 ms whenever nothing is ready.  Whether it ended.
 */
static int
drive(struct mon_scrub *s)
{
	struct pollfd	pfd;
	int		i, rc;

	for (i = 0; i < 2000 && s->phase != MON_SCRUB_IDLE; i++) {
		pfd.fd = mon_scrub_ch(s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 20);
		reap(s);
		(void)mon_scrub_step(s, pfd.fd >= 0 && pfd.revents != 0);
		/*
		 * The clock moves on only while no child of the hand-off
		 * works, or one is meant to hang: a slow fork is not a
		 * deadline missed.
		 */
		if (rc == 0 && (s->child == -1 || f_hang || f_hold_hang ||
		    f_probe_hang))
			clk += 500;
	}
	reap(s);
	return (s->phase == MON_SCRUB_IDLE);
}

static struct mon_scrub_job	job;
static struct dev_one		one;

/* A job of the fake card: both functions, FLR, the test's row. */
static void
job_set(void)
{
	memset(&job, 0, sizeof(job));
	(void)strlcpy(job.fn[0], GPU0, sizeof(job.fn[0]));
	(void)strlcpy(job.fn[1], AUD0, sizeof(job.fn[1]));
	job.nfn = 2;
	job.group = GROUP;
	job.reset = GPU_RESET_FLR;
	(void)strlcpy(job.bridge, BRIDGE, sizeof(job.bridge));
	(void)strlcpy(job.root, BRIDGE, sizeof(job.root));
	memset(&one, 0, sizeof(one));
}

/* A run on a fresh world: started, driven to its end. */
static int
run(struct mon_scrub *s)
{
	world();
	job_set();
	mon_scrub_init(s, &fk_ops, sysr, devr);
	if (mon_scrub_start(s, &job, &one, 3) != 0)
		return (0);
	return (drive(s));
}

/* Whether any line said holds w. */
static int
said(const char *w)
{
	size_t	i;

	for (i = 0; i < nline; i++)
		if (strstr(lines[i], w) != NULL)
			return (1);
	return (0);
}

/* The driver function addr has now: "" none. */
static const char *
drv_of(const char *addr)
{
	static char	d[64];

	gpu_driver(sysr, addr, d, sizeof(d));
	return (d);
}

static void	box_of(struct dev_box *, struct gpu_fn *, size_t);

static void
test_routine(void)
{
	struct mon_scrub	s;
	char			w[4096], exp[1024];
	int			mine, n;

	printf("the cycle: the take, the probe, ready or held:\n");
	faults_off();
	check(run(&s) && one.hand == GPU_HAND_READY && one.ready[0] >= 0 &&
	    one.ready[1] >= 0 && nalert == 0 &&
	    said("ready: the monitor holds its container and group"),
	    "its ROM the record's: taken, probed, ready; no VM of the "
	    "monitor's launched");
	n = writes(w, sizeof(w), &mine);
	(void)snprintf(exp, sizeof(exp),
	    "bus/pci/devices/%s/reset_method flr\n"
	    "bus/pci/devices/%s/reset_method af_flr\n"
	    "bus/pci/devices/%s/driver_override vfio-pci\n"
	    "bus/pci/drivers/pci-stub/unbind %s\n"
	    "bus/pci/drivers/vfio-pci/bind %s\n"
	    "bus/pci/devices/%s/power/control on\n"
	    "bus/pci/devices/%s/driver_override vfio-pci\n"
	    "bus/pci/drivers/vfio-pci/bind %s\n"
	    "bus/pci/devices/%s/power/control on\n",
	    GPU0, AUD0, GPU0, GPU0, GPU0, GPU0, AUD0, AUD0, AUD0);
	check(strcmp(w, exp) == 0, "the take's writes in order: "
	    "reset_method's word, override, unbind, bind, kept in D0");
	if (strcmp(w, exp) != 0)
		fprintf(stderr, "    the writes:\n%s", w);
	check(n == 9 && !mine, "no sysfs write in the loop's own process");
	check(strcmp(drv_of(GPU0), "vfio-pci") == 0 &&
	    strcmp(drv_of(AUD0), "vfio-pci") == 0 &&
	    one.hand_at.proven == ((1U << 3) | (1U << 5)),
	    "ready: both functions on vfio-pci, checks 3 and 5 proven");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);

	faults_off();
	f_rec_rc = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_NO_RECORD && nalert == 1 &&
	    alerts[0] == ALERT_GPU_ROM_NEW &&
	    strcmp(drv_of(GPU0), "") == 0 && strcmp(drv_of(AUD0), "") == 0,
	    "no record: held on pci-stub, its alert");
	(void)writes(w, sizeof(w), &mine);
	check(strstr(w, GPU0 "/reset 1") != NULL &&
	    strstr(w, BRIDGE "/reset_subordinate 1") != NULL && !mine &&
	    said(GPU0 " errors 0x5;") && said(BRIDGE " errors 0;") &&
	    cfg_errs(GPU0) == 0xc005 && cfg_errs(BRIDGE) == 0xc000,
	    "its hold: FLR, the bus reset (the card alone), the error bits "
	    "read, config space not written, by the child alone");

	faults_off();
	f_bind = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_HANDOFF && nalert == 1 &&
	    alerts[0] == ALERT_GPU_HANDOFF_FAILED &&
	    strcmp(drv_of(GPU0), "") == 0, "a bind that does not read back: "
	    "\"hand-off\", then the hold");

	faults_off();
	f_hang = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_HANDOFF &&
	    said("the take child gave no answer"), "a take child past its "
	    "deadline: killed, \"hand-off\", the hold");

	faults_off();
	f_rec_rc = 1;
	f_hold_hang = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_LEFT &&
	    said("the hold child gave no answer") &&
	    (one.fails & (1U << GPU_GATE_HELD)),
	    "a hold child past HAND_HOLD_MS: killed, the card read back: "
	    "\"left on vfio-pci\", check 1 failed");

	faults_off();
	f_hang = 1;
	f_nokill = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_WEDGED &&
	    alerts[nalert - 1] == ALERT_GPU_WEDGED &&
	    (one.boot_fails & (1U << GPU_GATE_HELD)),
	    "a child that a kill does not end: \"hand-off wedged\" at "
	    "HAND_REAP_MS, held for the boot");
	/* That child, paused for good, ended by this test. */
	if (last_child > 0) {
		(void)kill(last_child, SIGKILL);
		(void)waitpid(last_child, NULL, 0);
	}

	faults_off();
	f_rec_rc = 1;
	f_unbind = 1;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_NO_RECORD && said("; again; "),
	    "an unbind that reads back at its retry: held on pci-stub");

	faults_off();
	f_rec_rc = 1;
	f_unbind = 99;
	check(run(&s) && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_LEFT &&
	    (one.fails & (1U << GPU_GATE_HELD)) &&
	    one.first == GPU_GATE_HELD &&
	    mon_scrub_start(&s, &job, &one, 3) == -1,
	    "an unbind that does not read back twice: \"left on vfio-pci\", "
	    "check 1 failed, no later hand-off");

	/* The next GPU's run carries nothing of this one's. */
	{
		struct dev_box	box;
		struct gpu_fn	fn[1];

		box_of(&box, fn, 1);
		fn[0].group = -1;
		nalert = 0;
		forks = 0;
		check(mon_scrub_tick(&s, &box, 0) >= 0 &&
		    s.phase == MON_SCRUB_IDLE && forks == 0 &&
		    box.g[0].hand == GPU_HAND_HELD &&
		    box.g[0].hand_why == GPU_HELD_GATE &&
		    box.g[0].hand_check == box.g[0].first && nalert == 1 &&
		    alerts[0] == ALERT_GPU_CHECK(box.g[0].first),
		    "a card with no group after one left: the gate before the "
		    "take holds it, its check's alert, no child, none "
		    "of the last run's state");
	}
	faults_off();
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

/*
 * A probe's leg: faults set on a fresh world, the cycle driven to its
 * end; the GPU held with why, alert the first raised.
 */
#define PROBE(what, set, why, alert) do {				\
		faults_off();						\
		world();						\
		job_set();						\
		set;							\
		mon_scrub_init(&s, &fk_ops, sysr, devr);		\
		check(mon_scrub_start(&s, &job, &one, 3) == 0 &&	\
		    drive(&s) && one.hand == GPU_HAND_HELD &&	\
		    one.hand_why == (why) && nalert >= 1 &&		\
		    alerts[0] == (alert) &&				\
		    strstr((writes(w, sizeof(w), &mine), w),		\
		    "driver_override pci-stub") != NULL && !mine, what);	\
	} while (0)

/* The ROM BAR's resource line, the seventh: start 0, the boot copy. */
static void
boot_copy(void)
{
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x83000000 0x83ffffff 0x40200\n"
	    "0x6000000000 0x600fffffff 0x14220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x0000000000000000 0x000000000007ffff 0x0\n");
}

/* The ROM BAR as x86's video fixup leaves it: the shadow at 0xc0000. */
static void
shadow_copy(void)
{
	(void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource",
	    "0x83000000 0x83ffffff 0x40200\n"
	    "0x6000000000 0x600fffffff 0x14220c\n"
	    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
	    "0x00000000000c0000 0x00000000000dffff 0x0000000000000202\n");
}

static void
test_probe(void)
{
	struct mon_scrub	s;
	char			w[4096], t[128];
	int			mine, st;

	printf("the probe and the ROM:\n");
	PROBE("no record: \"no recorded ROM\", its alert, no scrub, held "
	    "again", f_rec_rc = 1, GPU_HELD_NO_RECORD, ALERT_GPU_ROM_NEW);
	PROBE("a record that does not open: its own reason, apart",
	    f_rec_rc = -1, GPU_HELD_RECORD_BAD, ALERT_GPU_RECORD_BAD);
	PROBE("a digest one bit off: \"ROM changed\"", f_rec_off = 1,
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("with a note: \"ROM changed after\" its guest",
	    (f_rec_off = 1, f_note = 1), GPU_HELD_ROM_CHANGED_VM,
	    ALERT_GPU_ROM_CHANGED_VM);
	PROBE("EPERM at the attach: check 3 refused", f_eperm = 1,
	    GPU_HELD_REFUSED, ALERT_GPU_CHECK(3));
	check(one.hand_check == 3 && (one.hand_at.refused & (1U << 3)),
	    "its gpu_attach: check 3 refused");
	PROBE("allow_unsafe_interrupts Y after the attach: check 3 refused",
	    (void)mkfile(sysr, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "Y\n"), GPU_HELD_REFUSED,
	    ALERT_GPU_CHECK(3));
	PROBE("no reset flag after the open, with FLR: check 5 refused",
	    f_noreset = 1, GPU_HELD_REFUSED, ALERT_GPU_CHECK(5));
	PROBE("bus only, a hot reset that reaches another device: check 5 "
	    "refused", (f_hot_other = 1, job.reset = GPU_RESET_BUS),
	    GPU_HELD_REFUSED, ALERT_GPU_CHECK(5));
	PROBE("HCRST: no reset flag, no hot reset alone: check 5 the VMM's, "
	    "the ROM next", (f_noreset = 1, f_hot_other = 1,
	    job.reset = GPU_RESET_HCRST, f_rec_rc = 1), GPU_HELD_NO_RECORD,
	    ALERT_GPU_ROM_NEW);
	check(strstr((writes(w, sizeof(w), &mine), w), "reset") == NULL,
	    "HCRST: no reset_method, reset or reset_subordinate written");
	PROBE("a member of the group not the card's: refused", {
		(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/devices/"
		    "0000:01:00.2", GROUP);
		(void)mkfile(sysr, t, "");
		(void)mkfile(sysr, "bus/pci/devices/0000:01:00.2/class",
		    "0x040300\n");
	}, GPU_HELD_REFUSED, ALERT_GPU_CHECK(7));
	PROBE("ROM size 0 against a card's record: changed", f_romsize = 0,
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("a ROM BAR start of 0, the boot copy, against a card's record: "
	    "changed", boot_copy(), GPU_HELD_ROM_CHANGED,
	    ALERT_GPU_ROM_CHANGED);
	PROBE("the shadowed ROM (IORESOURCE_ROM_SHADOW): the boot copy, "
	    "against a card's record: changed", shadow_copy(),
	    GPU_HELD_ROM_CHANGED, ALERT_GPU_ROM_CHANGED);
	PROBE("no resource line for the ROM BAR: \"ROM unreadable\"",
	    (void)mkfile(sysr, "bus/pci/devices/" GPU0 "/resource", "0 0 0\n"),
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);
	PROBE("the ROM region's info refused: \"ROM unreadable\", not \"no "
	    "image\"", (f_romerr = 1, f_rec_src = GPU_ROM_SRC_NONE),
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);
	PROBE("a ROM past 16 MiB: \"ROM unreadable\"",
	    f_romsize = GPU_ROM_MAX + 4096, GPU_HELD_ROM_UNREAD,
	    ALERT_GPU_ROM_UNREAD);
	PROBE("a short read: \"ROM unreadable\"", f_romshort = 1,
	    GPU_HELD_ROM_UNREAD, ALERT_GPU_ROM_UNREAD);

	/* Each source matches its own record: ready. */
	faults_off();
	world();
	job_set();
	f_romsize = 0;
	f_rec_src = GPU_ROM_SRC_NONE;
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s) &&
	    one.hand == GPU_HAND_READY,
	    "no ROM image against a record of none: ready");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);
	faults_off();
	world();
	job_set();
	boot_copy();
	f_rec_src = GPU_ROM_SRC_BOOT;
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s) &&
	    one.hand == GPU_HAND_READY && one.rom.src == GPU_ROM_SRC_BOOT,
	    "the boot copy against a record of it: ready");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);

	/* The cycle: the probe matches, ready on its descriptors. */
	faults_off();
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s) &&
	    one.hand == GPU_HAND_READY &&
	    fcntl(one.ready[0], F_GETFD) != -1 &&
	    fcntl(one.ready[1], F_GETFD) != -1 &&
	    strcmp(drv_of(GPU0), "vfio-pci") == 0 &&
	    one.rom.watched == 32 * 1024 && one.rom.len == ROM_LEN &&
	    (one.hand_at.proven & (1U << 3)) && (one.hand_at.proven &
	    (1U << 5)) && one.hand_at.refused == 0,
	    "the probe matches: ready, the container and the group kept, "
	    "vfio-pci bound; checks 3 and 5 proven, the walk's 32 KiB of 64");
	check(!mon_scrub_hand_ok(one.hand, 0) && mon_scrub_hand_ok(one.hand,
	    1), "ready: a guest's, never taken again by the monitor");
	check(strstr((writes(w, sizeof(w), &mine), w), "VIOLATION") == NULL,
	    "the probe's VFIO calls in the kernel's order and conventions");
	check(fds_most() >= 4 && fds_most() <= 6, "every child holds stdio, "
	    "its answer's end and, the probe, the container and the group: "
	    "none of the monitor's");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);

	/* A probe past its deadline; one the kernel never lets go. */
	PROBE("a probe past SCRUB_HAND_MS: killed, its descriptors closed, "
	    "the hold after its reap", f_probe_hang = 1, GPU_HELD_HANDOFF,
	    ALERT_GPU_HANDOFF_FAILED);
	faults_off();
	world();
	job_set();
	f_probe_hang = 1;
	f_nokill = 1;
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	check(mon_scrub_start(&s, &job, &one, 3) == 0 && drive(&s) &&
	    one.hand == GPU_HAND_HELD && one.hand_why == GPU_HELD_WEDGED &&
	    nalert == 1 && alerts[0] == ALERT_GPU_WEDGED &&
	    (one.boot_fails & (1U << GPU_GATE_HELD)) &&
	    said("wedged"), "a child that does not end after its SIGKILL: "
	    "\"hand-off wedged\" at HAND_REAP_MS, held for the boot");
	check(mon_scrub_start(&s, &job, &one, 3) == -1,
	    "wedged: no further child for it");
	if (last_child > 0) {
		(void)kill(last_child, SIGKILL);
		(void)waitpid(last_child, &st, 0);
	}
	reap(&s);
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

/* A box of n held GPUs on the Ada's row, the gate passed. */
static void
box_of(struct dev_box *box, struct gpu_fn *fn, size_t n)
{
	size_t	i, r;

	memset(box, 0, sizeof(*box));
	memset(fn, 0, n * sizeof(*fn));
	box->fn = fn;
	box->n = n;
	box->disp = -1;
	box->box = GPU_BOX_READ;
	box->ng = n;
	for (i = 0; i < n; i++) {
		(void)snprintf(fn[i].addr, sizeof(fn[i].addr),
		    "0000:0%zu:00.0", i + 1);
		fn[i].vendor = PCI_VENDOR_NVIDIA;
		fn[i].device = 0x28b8;
		fn[i].cls = 0x030000;
		fn[i].cls_ok = 1;
		fn[i].group = (int)(20 + i);
		fn[i].parent = GPU_PARENT_ROOT;
		fn[i].held = 1;
		box->g[i].fi = i;
		box->g[i].where = GPU_SECOND;
	}
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	for (i = 0; i < n; i++) {
		box->g[i].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
		box->g[i].first = 0;
	}
}

/* The fake card as the monitor's box holds it, its GPU ready. */
static struct dev_box	hbox;
static struct gpu_fn	hfn[3];

/*
 * The GPU, its audio and their bridge, the GPU's VFIO row allowed and its
 * gate passed; both functions on vfio-pci, as "ready" leaves them; its
 * container and group two of the fake /dev's.  After world().
 */
static void
hand_box(void)
{
	char	p[PATH_MAX], t[PATH_MAX];
	size_t	r, i;

	memset(&hbox, 0, sizeof(hbox));
	memset(hfn, 0, sizeof(hfn));
	(void)strlcpy(hfn[0].addr, GPU0, sizeof(hfn[0].addr));
	hfn[0].vendor = PCI_VENDOR_NVIDIA;
	hfn[0].device = 0x28b8;
	hfn[0].cls = 0x030000;
	(void)strlcpy(hfn[1].addr, AUD0, sizeof(hfn[1].addr));
	hfn[1].vendor = PCI_VENDOR_NVIDIA;
	hfn[1].device = 0x22be;
	hfn[1].cls = 0x040300;
	for (i = 0; i < 2; i++) {
		hfn[i].cls_ok = 1;
		hfn[i].group = GROUP;
		hfn[i].parent = 2;
		hfn[i].held = 1;
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/driver",
		    sysr, hfn[i].addr);
		(void)unlink(p);
		(void)symlink("../../../../bus/pci/drivers/vfio-pci", p);
		(void)snprintf(t, sizeof(t), "bus/pci/devices/%s/"
		    "driver_override", hfn[i].addr);
		(void)mkfile(sysr, t, "vfio-pci\n");
	}
	(void)strlcpy(hfn[2].addr, BRIDGE, sizeof(hfn[2].addr));
	hfn[2].vendor = 0x8086;
	hfn[2].cls = 0x060400;
	hfn[2].cls_ok = 1;
	hfn[2].group = 1;
	hfn[2].parent = GPU_PARENT_ROOT;
	hbox.fn = hfn;
	hbox.n = 3;
	hbox.disp = -1;
	hbox.box = GPU_BOX_READ;
	hbox.ng = 1;
	hbox.g[0].fi = 0;
	hbox.g[0].where = GPU_SECOND;
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	hbox.g[0].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	hbox.g[0].facts.nbr = 1;
	(void)strlcpy(hbox.g[0].facts.br[0].addr, BRIDGE,
	    sizeof(hbox.g[0].facts.br[0].addr));
	hbox.g[0].alone = 1;
	hbox.g[0].hand = GPU_HAND_READY;
	(void)snprintf(p, sizeof(p), "%s/vfio/vfio", devr);
	hbox.g[0].ready[0] = open(p, O_RDWR | O_CLOEXEC);
	(void)snprintf(p, sizeof(p), "%s/vfio/%d", devr, GROUP);
	hbox.g[0].ready[1] = open(p, O_RDWR | O_CLOEXEC);
	(void)strlcpy(hbox.g[0].rom.id.addr, GPU0,
	    sizeof(hbox.g[0].rom.id.addr));
	hbox.g[0].rom.id.vendor = PCI_VENDOR_NVIDIA;
	hbox.g[0].rom.id.device = 0x28b8;
}

/* How often needle is in w. */
static int
count_in(const char *w, const char *needle)
{
	int	n = 0;

	while ((w = strstr(w, needle)) != NULL) {
		n++;
		w += strlen(needle);
	}
	return (n);
}

/* One tick of the cycle on the box, then its steps to idle. */
static int
tick_run(struct mon_scrub *s)
{
	struct pollfd	pfd;
	int		i, rc;

	(void)mon_scrub_tick(s, &hbox, 0);
	for (i = 0; i < 2000 && s->phase != MON_SCRUB_IDLE; i++) {
		pfd.fd = mon_scrub_ch(s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 20);
		reap(s);
		(void)mon_scrub_step(s, pfd.fd >= 0 && pfd.revents != 0);
		if (rc == 0 && s->child == -1)
			clk += 500;
	}
	reap(s);
	return (s->phase == MON_SCRUB_IDLE);
}

/*
 * A fresh world, the box's GPU ready, its class cls, given to "work",
 * then ended.
 */
static int
hand_ended_as(struct mon_scrub *s, int status, unsigned int cls)
{
	uint32_t	alert;
	char		fns[64];
	int		c = -1, g = -1, why, chk;

	world();
	hand_box();
	hfn[0].cls = cls;
	mon_scrub_init(s, &fk_ops, sysr, devr);
	if (mon_scrub_give(s, &hbox, 0, "work", 1234, &c, &g, fns,
	    sizeof(fns)) != 0)
		return (0);
	(void)close(c);
	(void)close(g);
	why = mon_scrub_end_why(status, &chk, &alert);
	mon_scrub_end(&hbox, 0, why, chk, alert);
	return (tick_run(s));
}

/* The box's GPU ready, given to "work", then ended. */
static int
hand_ended(struct mon_scrub *s, int status)
{
	return (hand_ended_as(s, status, 0x030000));
}

static void
test_hand(void)
{
	static const struct {
		int		 status;
		int		 why, check;
		uint32_t	 alert;
	} ends[] = {
		{ VMM_EXIT_CLEAN << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_FAILURE << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_HOSTILE << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_CRASH << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_REBOOT << 8, GPU_HELD_NONE, 0, 0 },
		{ SIGKILL, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_GPU << 8, GPU_HELD_SETUP, 0,
		    ALERT_GPU_SETUP_FAILED },
		{ VMM_EXIT_GPU_IR << 8, GPU_HELD_REFUSED, 3,
		    ALERT_GPU_CHECK(3) },
		{ VMM_EXIT_GPU_RESET << 8, GPU_HELD_REFUSED, 5,
		    ALERT_GPU_CHECK(5) },
		{ VMM_EXIT_GPU_ATS << 8, GPU_HELD_REFUSED, 8,
		    ALERT_GPU_CHECK(8) },
		{ VMM_EXIT_GPU_ERROR << 8, GPU_HELD_NONE, 0, 0 },
		{ VMM_EXIT_GPU_TAKEN << 8, GPU_HELD_TAKEN, 0,
		    ALERT_GPU_HAND_TAKEN },
	};
	struct mon_scrub	 s;
	struct stat		 a, b;
	uint32_t		 alert;
	char			 fns[64], w[4096], p[PATH_MAX];
	size_t			 i;
	int			 c, g, why, chk, ok, mine;

	printf("the guest's hand-off:\n");
	faults_off();
	world();
	hand_box();
	check(gpu_name(&hbox, GPU_ROLE_GUEST) == 0 &&
	    gpu_name(&hbox, GPU_ROLE_NET) == -1 &&
	    gpu_name(&hbox, GPU_ROLE_GFX) == -1,
	    "a guest VM is named the ready GPU; the net and gfx VMs never");
	hbox.g[0].hand = GPU_HAND_PROBING;
	check(gpu_name(&hbox, GPU_ROLE_GUEST) == -1, "a GPU not ready is "
	    "named for no VM");
	hbox.g[0].hand = GPU_HAND_READY;
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	c = g = -1;
	(void)snprintf(p, sizeof(p), "%s/vfio/%d", devr, GROUP);
	ok = mon_scrub_give(&s, &hbox, 0, "work", 1234, &c, &g, fns,
	    sizeof(fns)) == 0;
	check(ok && strcmp(fns, GPU0 "," AUD0) == 0 && fstat(g, &a) == 0 &&
	    stat(p, &b) == 0 && a.st_ino == b.st_ino &&
	    hbox.g[0].ready[0] == -1 && hbox.g[0].ready[1] == -1 &&
	    hbox.g[0].hand == GPU_HAND_IN_USE,
	    "given: the container and group move out, its functions, \"in "
	    "use\"; the monitor keeps no copy");
	check(nnote == 1 && strcmp(notes[0].session, "work") == 0 &&
	    notes[0].when == 1234 && !notes[0].changed &&
	    strcmp(notes[0].id.addr, GPU0) == 0,
	    "its note: the guest's name and the time of the give");
	gpu_hand_line(&hbox.g[0], w, sizeof(w));
	check(strcmp(w, "in use by work") == 0, "F9: \"in use by work\"");
	check(mon_scrub_give(&s, &hbox, 0, "other", 1, &c, &g, fns,
	    sizeof(fns)) == -1 && gpu_name(&hbox, GPU_ROLE_GUEST) == -1,
	    "in use: named for no other VM, never given twice");
	(void)close(c);
	(void)close(g);

	ok = 1;
	for (i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
		why = mon_scrub_end_why(ends[i].status, &chk, &alert);
		if (why != ends[i].why || chk != ends[i].check ||
		    alert != ends[i].alert) {
			fprintf(stderr, "    status %#x: %d %d %#x\n",
			    (unsigned)ends[i].status, why, chk,
			    (unsigned)alert);
			ok = 0;
		}
	}
	check(ok, "the end's table: 0 to 4, 9 and a signal the full cycle; "
	    "5 setup failed; 6, 7, 8 checks 3, 5, 8 refused; 10 taken");

	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_USED && nalert == 0 &&
	    said("the hold after work") && !mine &&
	    strstr(w, GPU0 "/reset 1") != NULL &&
	    strstr(w, AUD0 "/reset 1") != NULL &&
	    strstr(w, BRIDGE "/reset_subordinate 1") != NULL &&
	    strstr(w, "vfio-pci/unbind " GPU0) != NULL &&
	    strstr(w, "vfio-pci/bind") == NULL &&
	    strcmp(drv_of(GPU0), "") == 0 && strcmp(drv_of(AUD0), "") == 0,
	    "a clean end: the hold (FLR, the bus reset, pci-stub), no take; "
	    "held as used for the rest of the boot, no alert");
	hbox.g[0].hand = GPU_HAND_ENDED;
	hbox.g[0].fails = 1U << GPU_GATE_HELD;
	check(mon_scrub_pick(&hbox) == 0, "an ended GPU's hold first, "
	    "whatever its gate says");

	ok = hand_ended(&s, VMM_EXIT_GPU_IR << 8);
	gpu_hand_line(&hbox.g[0], w, sizeof(w));
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_REFUSED &&
	    hbox.g[0].hand_check == 3 &&
	    (hbox.g[0].hand_at.refused & (1U << 3)) && nalert == 1 &&
	    alerts[0] == ALERT_GPU_CHECK(3) && strcmp(drv_of(GPU0), "") == 0 &&
	    strncmp(w, "held: 3: ", 9) == 0 &&
	    strstr(w, "refused at attach") != NULL,
	    "exit 6: held on pci-stub for the boot, check 3 refused at "
	    "attach, its alert after the hold");
	check(mon_scrub_pick(&hbox) == -1, "held for the boot: never taken "
	    "again");

	ok = hand_ended(&s, VMM_EXIT_GPU << 8);
	check(ok && hbox.g[0].hand_why == GPU_HELD_SETUP && nalert == 1 &&
	    alerts[0] == ALERT_GPU_SETUP_FAILED,
	    "exit 5, a GPU: held, setup failed, the GPU's alert");
	ok = hand_ended_as(&s, VMM_EXIT_GPU << 8, 0x028000);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_SETUP && nalert == 1 &&
	    alerts[0] == ALERT_NET_NIC_SETUP,
	    "exit 5, a NIC: held, setup failed, the net VM's alert");
	ok = hand_ended_as(&s, VMM_EXIT_GPU_TAKEN << 8, 0x020000);
	check(ok && hbox.g[0].hand_why == GPU_HELD_TAKEN && nalert == 1 &&
	    alerts[0] == ALERT_NET_NIC_TAKEN,
	    "exit 10, a NIC: held, taken, the net VM's alert");

	f_busy = HAND_BUSY_TRIES;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_FD_LIVES && nalert == 1 &&
	    alerts[0] == ALERT_GPU_FD_LIVES && w[0] == '\0' &&
	    strcmp(drv_of(GPU0), "vfio-pci") == 0 &&
	    (hbox.g[0].boot_fails & (1U << GPU_GATE_HELD)) &&
	    mon_scrub_pick(&hbox) == -1,
	    "a descriptor lives (EBUSY): no reset, no unbind, left on "
	    "vfio-pci, held for the boot, its alert");
	f_busy = HAND_BUSY_TRIES - 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_USED,
	    "the group busy a while after its VM (KVM holds its file): "
	    "tried again, held on its last try");
	f_busy = 0;

	f_reset = 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_RESET && nalert == 1 &&
	    alerts[0] == ALERT_GPU_RESET_FAILED &&
	    strcmp(drv_of(GPU0), "") == 0,
	    "a reset that fails: held on pci-stub for the boot, \"reset "
	    "failed\", its alert");
	f_reset = 0;

	f_eagain = HAND_EAGAIN_TRIES - 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	(void)writes(w, sizeof(w), &mine);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_USED &&
	    count_in(w, "reset_subordinate") == HAND_EAGAIN_TRIES,
	    "the bus reset's EAGAIN tried again: taken on its last try");
	f_eagain = HAND_EAGAIN_TRIES;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_RESET,
	    "EAGAIN past its tries: \"reset failed\"");
	f_eagain = 0;

	f_late = 1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	gpu_hand_line(&hbox.g[0], w, sizeof(w));
	check(ok && hbox.g[0].hand_why == GPU_HELD_RESET &&
	    said(BRIDGE " link before: gen 1 x8 active 0 target gen 5") &&
	    said("the link back 0 ms after the refusal") &&
	    said(BRIDGE " link late: gen 4 x8 active 1 target gen 4"),
	    "the kernel gives up on the link: still \"reset failed\", the "
	    "link before, how late it came, and as it came back, all said");
	f_late = -1;
	ok = hand_ended(&s, VMM_EXIT_CLEAN << 8);
	check(ok && hbox.g[0].hand_why == GPU_HELD_RESET &&
	    said("the link not back in 5000 ms"),
	    "a link that never comes: its bound said, the hold not stuck");
	f_late = 0;

	/* F9's approval: a GPU held for its ROM, its reading recorded. */
	world();
	hand_box();
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	hbox.g[0].hand = GPU_HAND_HELD;
	hbox.g[0].hand_why = GPU_HELD_NO_RECORD;
	hbox.g[0].rom.src = GPU_ROM_SRC_CARD;
	hbox.g[0].rom.len = 65536;
	hbox.g[0].rom.watched = 32768;
	hbox.g[0].rom.sha[0] = 0xab;
	check(mon_scrub_approve(&s, &hbox, "0000:09:00.0", PCI_VENDOR_NVIDIA,
	    0x28b8, FK_PASS, 7) ==
	    HELPER_APPROVE_NONE && nrecord == 0, "approve: no such GPU");
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x2684,
	    FK_PASS, 7) == HELPER_APPROVE_OTHER && nrecord == 0 &&
	    hbox.g[0].hand == GPU_HAND_HELD,
	    "approve: other ids than the card at its address: refused");
	hbox.g[0].rom.id.device = 0x2684;
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x28b8,
	    FK_PASS, 7) == HELPER_APPROVE_OTHER && nrecord == 0,
	    "approve: a reading of other ids than shown: refused");
	hbox.g[0].rom.id.device = 0x28b8;
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x28b8,
	    "wrong", 7) == HELPER_APPROVE_PASS && f_wait && nrecord == 0 &&
	    hbox.g[0].hand == GPU_HAND_HELD,
	    "approve: a wrong password: refused, the wait opened, still held");
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x28b8,
	    FK_PASS, 7) == HELPER_APPROVE_WAIT && nrecord == 0 &&
	    hbox.g[0].hand == GPU_HAND_HELD,
	    "approve: the right password in the wait: refused, still held");
	f_wait = 0;	/* the wait over */
	ok = mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x28b8,
	    FK_PASS, 1793000000) == HELPER_APPROVE_OK;
	check(ok && nrecord == 1 && strcmp(recorded.id.addr, GPU0) == 0 &&
	    recorded.src == GPU_ROM_SRC_CARD && recorded.len == 65536 &&
	    recorded.watched == 32768 && recorded.sha[0] == 0xab &&
	    recorded.when == 1793000000 && hbox.g[0].hand == GPU_HAND_CHECK &&
	    hbox.g[0].hand_why == GPU_HELD_NONE && mon_scrub_pick(&hbox) == 0,
	    "approve: its last reading recorded, as of now; to check, "
	    "for the full cycle");
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA,
	    0x28b8, FK_PASS, 8) ==
	    HELPER_APPROVE_NOT_ROM && nrecord == 1,
	    "approve: a GPU not held for its ROM: refused");
	hbox.g[0].hand = GPU_HAND_HELD;
	hbox.g[0].hand_why = GPU_HELD_ROM_CHANGED_VM;
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA,
	    0x28b8, FK_PASS, 8) ==
	    HELPER_APPROVE_AFTER_VM && nrecord == 1,
	    "approve: changed after a guest: refused in this boot");
	hbox.g[0].hand_why = GPU_HELD_RESET;
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA,
	    0x28b8, FK_PASS, 8) ==
	    HELPER_APPROVE_NOT_ROM, "approve: held for its reset: refused");
	hbox.g[0].hand_why = GPU_HELD_ROM_CHANGED;
	f_record = 1;
	check(mon_scrub_approve(&s, &hbox, GPU0, PCI_VENDOR_NVIDIA,
	    0x28b8, FK_PASS, 8) == HELPER_APPROVE_WRITE &&
	    hbox.g[0].hand == GPU_HAND_HELD, "approve: the record not "
	    "written: still held");
	f_record = 0;
	{
		struct mon_scrub_ops	no = fk_ops;

		no.record = NULL;
		mon_scrub_init(&s, &no, sysr, devr);
		check(mon_scrub_approve(&s, &hbox, GPU0,
		    PCI_VENDOR_NVIDIA, 0x28b8, FK_PASS, 8) ==
		    HELPER_APPROVE_NO_WORLD, "approve: no world: refused");
	}
	if (hbox.g[0].ready[0] >= 0)
		(void)close(hbox.g[0].ready[0]);
	if (hbox.g[0].ready[1] >= 0)
		(void)close(hbox.g[0].ready[1]);

	/* F9's evict: the record removed; the GPU held again, or left. */
	world();
	hand_box();
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	{
		struct gpu_rom_id	rid = { GPU0, 0x10de, 0x28b8, 0x1458,
					    0x4108 };
		struct gpu_rom_id	gone = { "0000:09:00.0", 0x10de,
					    0x28b8, 0x1458, 0x4108 };
		struct mon_scrub_ops	no = fk_ops;

		hbox.g[0].rom.id = rid;
		hbox.g[0].hand = GPU_HAND_READY;
		hbox.g[0].ready[0] = open("/dev/null", O_RDONLY);
		hbox.g[0].ready[1] = open("/dev/null", O_RDONLY);
		ok = mon_scrub_revoke(&s, &hbox, &rid) == HELPER_REVOKE_OK;
		check(ok && ndropped == 1 &&
		    hbox.g[0].hand == GPU_HAND_ENDED &&
		    hbox.g[0].hand_why == GPU_HELD_NO_RECORD &&
		    hbox.g[0].ready[0] == -1 && hbox.g[0].ready[1] == -1 &&
		    mon_scrub_pick(&hbox) == 0, "evict: a ready GPU: its "
		    "record removed, its descriptors closed, ended for the "
		    "hold, held for want of a record");
		hbox.g[0].hand = GPU_HAND_IN_USE;
		check(mon_scrub_revoke(&s, &hbox, &rid) == HELPER_REVOKE_OK &&
		    ndropped == 2 && hbox.g[0].hand == GPU_HAND_IN_USE,
		    "evict: in use: its record removed, its guest keeps it");
		hbox.g[0].hand = GPU_HAND_PROBING;
		check(mon_scrub_revoke(&s, &hbox, &rid) ==
		    HELPER_REVOKE_BUSY && ndropped == 2,
		    "evict: part way through its check: refused, the record "
		    "kept");
		hbox.g[0].hand = GPU_HAND_READY;
		hbox.g[0].ready[0] = open("/dev/null", O_RDONLY);
		hbox.g[0].ready[1] = open("/dev/null", O_RDONLY);
		hbox.g[0].rom.id.device = 0x2860;
		check(mon_scrub_revoke(&s, &hbox, &rid) == HELPER_REVOKE_OK &&
		    ndropped == 3 && hbox.g[0].hand == GPU_HAND_READY,
		    "evict: another card at the address: its record alone, "
		    "the card here stays ready");
		check(mon_scrub_revoke(&s, &hbox, &gone) == HELPER_REVOKE_OK &&
		    ndropped == 4, "evict: a GPU no longer in the box: its "
		    "record removed");
		f_drop = 1;
		check(mon_scrub_revoke(&s, &hbox, &gone) == HELPER_REVOKE_NONE,
		    "evict: no record: none");
		f_drop = -1;
		check(mon_scrub_revoke(&s, &hbox, &gone) ==
		    HELPER_REVOKE_WRITE, "evict: the record stays: said");
		f_drop = 0;
		no.record_drop = NULL;
		mon_scrub_init(&s, &no, sysr, devr);
		check(mon_scrub_revoke(&s, &hbox, &gone) ==
		    HELPER_REVOKE_NO_WORLD, "evict: no world: refused");
		(void)close(hbox.g[0].ready[0]);
		(void)close(hbox.g[0].ready[1]);
		hbox.g[0].ready[0] = hbox.g[0].ready[1] = -1;
	}

	/* The DMAR table's flags byte, for the boot's line. */
	world();
	check(gpu_dmar_flags(sysr) == -1, "no DMAR table: -1");
	memset(w, 0, 38);
	memcpy(w, "DMAR", 4);
	w[37] = (char)(GPU_DMAR_OPT_IN | 0x01);
	(void)snprintf(p, sizeof(p), "%s/firmware/acpi/tables/DMAR", sysr);
	(void)mkfile(sysr, "firmware/acpi/tables/DMAR", "");
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 &&
	    write(c, w, 38) == 38;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == (GPU_DMAR_OPT_IN | 0x01),
	    "the DMAR table's flags byte, the opt-in among them");
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 && write(c, w, 37) == 37;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == -1, "a short table: -1");
	w[0] = 'X';
	ok = (c = open(p, O_WRONLY | O_TRUNC)) >= 0 && write(c, w, 38) == 38;
	(void)close(c);
	check(ok && gpu_dmar_flags(sysr) == -1, "another table's signature: "
	    "-1");

	/* The note at the first probe: removed when the ROM matches. */
	faults_off();
	f_note = 1;
	check(run(&s) && one.hand == GPU_HAND_READY && ndrop == 1 &&
	    nnote == 0, "the first probe after a guest matches: its note "
	    "removed");
	(void)close(one.ready[0]);
	(void)close(one.ready[1]);
	faults_off();
	f_note = 1;
	f_rec_off = 1;
	ok = run(&s);
	gpu_hand_line(&one, w, sizeof(w));
	check(ok && one.hand == GPU_HAND_HELD &&
	    one.hand_why == GPU_HELD_ROM_CHANGED_VM && ndrop == 0 &&
	    nnote == 1 && notes[0].changed &&
	    strcmp(notes[0].session, "work") == 0 &&
	    strcmp(w, "held: ROM changed after work; power off") == 0,
	    "a ROM changed after a guest: its note written again with the "
	    "change, F9 names the guest");
	faults_off();
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

static void
test_pick(void)
{
	struct dev_box		box;
	struct gpu_fn		fn[3];
	struct mon_scrub_job	j;
	struct mon_scrub	s;
	struct dev_one		o;
	size_t			r, k;
	int			ok, g, with;

	printf("which GPU, and who may have it:\n");
	faults_off();
	box_of(&box, fn, 3);
	check(box.g[0].row[gpu_path_slot(GPU_VFIO)] != NULL &&
	    mon_scrub_pick(&box) == 0, "a held GPU, its gate passed, its "
	    "VFIO row allowed: taken");
	box.g[0].hand = GPU_HAND_PROBING;
	check(mon_scrub_pick(&box) == 1, "the next waits its turn");
	box.g[0].hand = GPU_HAND_READY;
	box.g[1].fails = 1U << GPU_GATE_IRQ;
	box.g[1].first = GPU_GATE_IRQ;
	check(mon_scrub_pick(&box) == 2, "a GPU that failed the gate: never "
	    "taken");
	box.g[2].first = GPU_GATE_NOT_RUN;
	check(mon_scrub_pick(&box) == -1, "the gate not run: never taken");
	box.g[2].first = 0;
	box.g[2].row[gpu_path_slot(GPU_VFIO)] = NULL;
	check(mon_scrub_pick(&box) == -1, "no allowed VFIO row: never "
	    "taken");
	box.g[2].hand = GPU_HAND_HELD;
	box.box = GPU_BOX_NO_STUB;
	check(mon_scrub_pick(&box) == -1, "a box not read: none");

	/* The trunk waits on its NICs, never on a GPU. */
	box_of(&box, fn, 2);
	fn[1].cls = 0x020000;
	box.g[1].where = GPU_NET;
	box.g[0].hand = GPU_HAND_PROBING;
	box.g[1].hand = GPU_HAND_READY;
	check(mon_scrub_settled(&box, GPU_ROLE_NET),
	    "a GPU mid-cycle: the NICs at rest");
	box.g[1].hand = GPU_HAND_TAKING;
	ok = !mon_scrub_settled(&box, GPU_ROLE_NET);
	box.g[1].hand = GPU_HAND_PROBING;
	ok = ok && !mon_scrub_settled(&box, GPU_ROLE_NET);
	box.g[1].hand = GPU_HAND_CHECK;
	ok = ok && !mon_scrub_settled(&box, GPU_ROLE_NET);
	box.g[1].hand = GPU_HAND_ENDED;
	ok = ok && !mon_scrub_settled(&box, GPU_ROLE_NET);
	check(ok, "a NIC to check, taken, probed or ended: not at rest");
	box.g[1].hand = GPU_HAND_READY;
	ok = mon_scrub_settled(&box, GPU_ROLE_NET);
	box.g[1].hand = GPU_HAND_HELD;
	ok = ok && mon_scrub_settled(&box, GPU_ROLE_NET);
	box.g[1].hand = GPU_HAND_IN_USE;
	ok = ok && mon_scrub_settled(&box, GPU_ROLE_NET);
	check(ok, "a NIC ready, held or in use: at rest");
	box.g[1].hand = GPU_HAND_TAKING;
	box.g[1].first = GPU_GATE_IRQ;
	check(mon_scrub_settled(&box, GPU_ROLE_NET), "a NIC that goes round no cycle: "
	    "nothing to wait on");

	/* No display GPU found: its GPUs held back, its NICs still go. */
	box_of(&box, fn, 2);
	fn[1].cls = 0x020000;
	box.g[1].where = GPU_NET;
	box.box = GPU_BOX_NO_DISPLAY;
	check(!dev_box_usable(&box, 0) && dev_box_usable(&box, 1) &&
	    !mon_scrub_cycles(&box, 0) && mon_scrub_cycles(&box, 1) &&
	    mon_scrub_pick(&box) == 1, "no display GPU found: a GPU goes "
	    "nowhere, a NIC round the cycle");
	box.g[0].hand = box.g[1].hand = GPU_HAND_READY;
	check(gpu_name(&box, GPU_ROLE_GUEST) == -1 &&
	    gpu_name(&box, GPU_ROLE_NET) == 1, "no display GPU found: no "
	    "guest is named a GPU, the net VM its NIC");

	/*
	 * The uplink F5 and the alert name: a box's Wi-Fi scanned before
	 * its wired, both on the network row that is not measured.
	 */
	box_of(&box, fn, 3);
	fn[0].cls = 0x028000;
	fn[1].cls = 0x020000;
	for (r = 0; r < gpu_nrows && (gpu_rows[r].where != GPU_NET ||
	    gpu_rows[r].state != GPU_UNMEASURED); r++)
		;
	box.g[0].where = box.g[1].where = GPU_NET;
	box.g[0].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	check(r < gpu_nrows && mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED && g == 1, "uplink: both not "
	    "measured, wired before Wi-Fi scanned first");
	fn[0].held = 0;
	check(mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED &&
	    g == 1, "uplink: Wi-Fi not held, wired held: wired");
	fn[0].held = 1;
	fn[1].held = 0;
	check(mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED &&
	    g == 0, "uplink: the furthest first, Wi-Fi held, wired not");
	fn[0].held = 0;
	check(mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_NOT_HELD &&
	    g == 1, "uplink: neither held, wired before Wi-Fi");
	fn[2].cls = 0x0c0330;
	fn[2].group = fn[0].group;
	fn[0].held = fn[1].held = 1;
	check(mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED &&
	    g == 1, "uplink: Wi-Fi's group shared with an xHCI, wired named");
	fn[1].group = fn[0].group;
	check(mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_GROUP &&
	    g == 1, "uplink: both share the xHCI's group, wired named");
	fn[1].group = 21;
	fn[2].group = 21;
	fn[2].cls_ok = 0;
	fn[2].cls = 0;
	check(!dev_net_alone(&box, 1, &with) && with == 2 &&
	    dev_net_why(&box, 1, &with) == HELPER_NET_UPLINK_GROUP &&
	    with == 2, "uplink: a group member whose class did not read: "
	    "shared, fail closed");
	fn[2].cls_ok = 1;
	fn[2].group = 22;
	fn[2].cls = 0x030000;
	fn[0].held = fn[1].held = 0;
	box.box = GPU_BOX_NO_DISPLAY;
	fn[0].held = fn[1].held = 1;
	box.g[0].row[gpu_path_slot(GPU_VFIO)] = NULL;
	check(mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED &&
	    g == 1, "uplink: no row is not as far as a row");
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_EXCLUDED; k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	ok = k < gpu_nrows && mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_REFUSED && g == 1;
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_IMPOSSIBLE;
	    k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	ok = ok && k < gpu_nrows && mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_IMPOSSIBLE && g == 1;
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_DEFERRED; k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	check(ok && k < gpu_nrows && mon_scrub_uplink(&box, &g, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED && g == 1, "uplink: an excluded row "
	    "refused; impossible its own; a deferred one not measured");
	fn[1].cls = 0x028000;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = NULL;
	check(mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_UNLISTED &&
	    g == 0, "uplink: two alike, the first scanned");
	box_of(&box, fn, 1);
	check(mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_GROUP &&
	    g == -1, "uplink: no NIC in the box, none named");

	/*
	 * A NIC measured on this box (dev_box_here): its release row "none"
	 * or "deferred" alone turns allowed, round the cycle; off, its
	 * release row back.  An excluded or impossible row wins.
	 */
	box_of(&box, fn, 2);
	fn[1].cls = 0x020000;
	box.g[1].where = GPU_NET;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	check(!dev_box_measurable(&box, 0) && dev_box_here(&box, 0, 1) == -1 &&
	    dev_box_measurable(&box, 1) && !mon_scrub_cycles(&box, 1) &&
	    mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_UNMEASURED &&
	    g == 1, "here: a NIC not measured may be, a GPU never");
	check(dev_box_here(&box, 1, 1) == 0 && dev_box_is_here(&box, 1) &&
	    gpu_row_here->state == GPU_ALLOWED && mon_scrub_cycles(&box, 1) &&
	    mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_NOT &&
	    g == 1 &&
	    dev_box_measurable(&box, 1) && dev_box_here(&box, 1, 1) == 0 &&
	    box.g[1].release == &gpu_rows[r], "here: approved, its row "
	    "allowed, round the cycle; twice, the release row kept");
	check(dev_box_here(&box, 1, 0) == 0 && !dev_box_is_here(&box, 1) &&
	    box.g[1].row[gpu_path_slot(GPU_VFIO)] == &gpu_rows[r] &&
	    !mon_scrub_cycles(&box, 1), "here: deleted, the release row back");
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_EXCLUDED; k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	ok = dev_box_here(&box, 1, 1) == -1 && !mon_scrub_cycles(&box, 1) &&
	    box.g[1].row[gpu_path_slot(GPU_VFIO)] == &gpu_rows[k];
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_IMPOSSIBLE;
	    k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	ok = ok && dev_box_here(&box, 1, 1) == -1 &&
	    mon_scrub_uplink(&box, &g, NULL) == HELPER_NET_UPLINK_IMPOSSIBLE;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = NULL;
	ok = ok && dev_box_here(&box, 1, 1) == -1;
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_DEFERRED; k++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	check(ok && dev_box_here(&box, 1, 1) == 0, "here: an excluded, "
	    "impossible or no row refused, the release's kept; deferred "
	    "taken");
	(void)dev_box_here(&box, 1, 0);
	fn[1].held = 0;
	check(dev_box_here(&box, 1, 1) == -1, "here: a NIC not held: refused");

	box_of(&box, fn, 1);
	check(mon_scrub_job_of(&box, 0, &j) == 0 && j.nfn == 1 &&
	    strcmp(j.fn[0], "0000:01:00.0") == 0 && j.group == 20 &&
	    j.reset == GPU_RESET_FLR && j.bridge[0] == '\0',
	    "its job: the card, its group, FLR");
	box.g[0].unproven = 1U << GPU_GATE_RESET;
	check(mon_scrub_job_of(&box, 0, &j) == 0 && j.reset == GPU_RESET_BUS,
	    "check 5 unproven: the bridge's reset");
	box.g[0].reset = GPU_RESET_HCRST;
	check(mon_scrub_job_of(&box, 0, &j) == 0 && j.reset == GPU_RESET_BUS,
	    "the gate's HCRST, check 5 unproven: the bridge's reset");
	box.g[0].unproven = 0;
	check(mon_scrub_job_of(&box, 0, &j) == 0 &&
	    j.reset == GPU_RESET_HCRST, "the gate's HCRST: the job's");
	fn[0].group = -1;
	check(mon_scrub_job_of(&box, 0, &j) == -1, "no group: no job");

	check(mon_scrub_hand_ok(GPU_HAND_CHECK, 0) &&
	    !mon_scrub_hand_ok(GPU_HAND_CHECK, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_PROBING, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_PROBING, 0) &&
	    mon_scrub_hand_ok(GPU_HAND_READY, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_READY, 0) &&
	    !mon_scrub_hand_ok(GPU_HAND_HELD, 1) &&
	    !mon_scrub_hand_ok(GPU_HAND_HELD, 0),
	    "a guest VM only on \"ready\", refused on \"to check\" and "
	    "\"probing\"; the take only to check");
	world();
	box.g[0].hand = GPU_HAND_READY;
	check(mon_scrub_sleep_kills(&box, sysr) == -1,
	    "sleep: no GPU in a guest, nothing to lose");
	box.g[0].hand = GPU_HAND_IN_USE;
	check(mon_scrub_sleep_kills(&box, sysr) == 0,
	    "sleep: a GPU in a guest, the kind unread: refused");
	(void)mkfile(sysr, "power/mem_sleep", "s2idle [deep]\n");
	check(mon_scrub_sleep_kills(&box, sysr) == 0,
	    "sleep: a GPU in a guest, deep: refused");
	(void)mkfile(sysr, "power/mem_sleep", "[s2idle] deep\n");
	check(mon_scrub_sleep_kills(&box, sysr) == -1,
	    "sleep: a GPU in a guest, s2idle: it stays powered");
	ok = !mon_scrub_sleep_cuts(sysr);
	(void)mkfile(sysr, "power/mem_sleep", "s2idle [deep]\n");
	ok = ok && mon_scrub_sleep_cuts(sysr);
	fn[0].cls = 0x020000;
	check(ok && mon_scrub_sleep_kills(&box, sysr) == -1,
	    "sleep: deep cuts a card's power, s2idle not; a NIC in use is "
	    "the trunk's, which the monitor ends first: never a refusal");
	fn[0].cls = 0x030000;
	memset(&o, 0, sizeof(o));
	o.hand = GPU_HAND_PROBING;
	world();
	job_set();
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	check(mon_scrub_start(&s, &job, &o, 0) == -1 && forks == 0,
	    "a GPU probing: no second hand-off");
	o.hand = GPU_HAND_CHECK;
	s.phase = MON_SCRUB_PROBE;
	check(mon_scrub_start(&s, &job, &o, 0) == -1 && forks == 0,
	    "one GPU at a time");
	s.phase = MON_SCRUB_IDLE;
	box_of(&box, fn, 1);
	box.g[0].hand = GPU_HAND_HELD;
	box.g[0].hand_why = GPU_HELD_USED;
	check(mon_scrub_pick(&box) == -1, "used: held for the boot, never "
	    "taken again");
	box.g[0].hand = GPU_HAND_CHECK;
	box.g[0].boot_fails = 1U << GPU_GATE_HELD;
	check(mon_scrub_pick(&box) == -1, "failed for the boot: never "
	    "taken");

	/* Who a reset may hold: GPU_STATUS reads no config of them. */
	box_of(&box, fn, 3);
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	box.g[0].hand = GPU_HAND_HELD;
	box.g[1].hand = GPU_HAND_CHECK;
	box.g[2].hand = GPU_HAND_READY;
	check(mon_scrub_resetting(&s, &box) == 0, "no child, no guest: "
	    "none a reset may hold");
	s.child = 77;
	s.o = &box.g[1];
	box.g[2].hand = GPU_HAND_IN_USE;
	check(mon_scrub_resetting(&s, &box) == 0x6, "the child's GPU, and "
	    "one a guest has");
	s.child = -1;
	box.g[2].hand = GPU_HAND_ENDED;
	check(mon_scrub_resetting(&s, &box) == 0x4, "its child reaped: not "
	    "held; one a guest just left: held");
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

static void
test_f9(void)
{
	struct helper_gpu_status	st;
	struct helper_gpu		*h;
	char				 b[128];
	size_t				 r;
	int				 ok;

	printf("helper_gpu and F9's words:\n");
	check(sizeof(struct helper_gpu) == 104 &&
	    offsetof(struct helper_gpu, cls) == 52 &&
	    offsetof(struct helper_gpu, hand) == 56 &&
	    offsetof(struct helper_gpu, user) == 72,
	    "helper_gpu: the class and its pad; the hand-off's 48");
	for (r = 0; r < gpu_nrows; r++)
		if ((gpu_rows[r].paths & GPU_VFIO) &&
		    gpu_rows[r].state == GPU_ALLOWED)
			break;
	memset(&st, 0, sizeof(st));
	st.n = 1;
	st.box = GPU_BOX_READ;
	h = &st.g[0];
	(void)strlcpy(h->addr, "0000:01:00.0", sizeof(h->addr));
	h->where = GPU_SECOND;
	h->held = 1;
	h->paths = GPU_VFIO;
	h->row[0] = h->row[1] = GPU_ROW_NONE;
	h->row[2] = (uint16_t)r;
	h->cls = GPU_CLASS_DISPLAY;
	check(gpu_status_check(&st) == 0, "a held GPU of an allowed VFIO "
	    "row: taken as it is");
	h->usb = HELPER_USB_DEVVM;
	check(gpu_status_check(&st) != 0, "a GPU with an xHCI's place: "
	    "refused");
	h->usb = 0;
	h->where = GPU_USB;
	h->cls = GPU_CLASS_SERIAL;
	h->paths = 0;
	h->row[2] = GPU_ROW_NONE;
	check(gpu_status_check(&st) != 0, "an xHCI with no place: refused");
	h->usb = HELPER_USB_MAX + 1;
	check(gpu_status_check(&st) != 0, "an xHCI's place past the last: "
	    "refused");
	h->usb = HELPER_USB_BOOT;
	check(gpu_status_check(&st) == 0 && strcmp(gpu_usb_words(h->usb),
	    "USB device at boot") == 0, "an xHCI kept by a device "
	    "at boot: taken, said so");
	h->usb = 0;
	h->where = GPU_SECOND;
	h->cls = GPU_CLASS_DISPLAY;
	h->paths = GPU_VFIO;
	h->row[2] = (uint16_t)r;
	h->fails = 1U << GPU_GATE_HELD;
	h->first = GPU_GATE_HELD;
	gpu_hand_status_line(h, b, sizeof(b));
	check(b[0] == '\0', "a GPU that failed the gate, never in the "
	    "cycle: no hand-off words");

	/* The hand-off's words in F9, and what GPU_STATUS may carry. */
	h->fails = 0;
	h->first = 0;
	h->hand = GPU_HAND_READY;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "ready: graphics") == 0 &&
	    gpu_status_check(&st) == 0, "\"ready\": for a VM that asks");
	h->hand = GPU_HAND_IN_USE;
	(void)strlcpy(h->user, "work", sizeof(h->user));
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "in use by work") == 0 && gpu_status_check(&st) == 0,
	    "\"in use by work\"");
	h->hand = GPU_HAND_PROBING;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "checking") == 0, "the take, the probe, the hold: "
	    "\"checking\"");
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	h->rom_src = GPU_ROM_SRC_CARD;
	h->rom_kib = 62;
	h->bar_kib = 1024;
	h->user[0] = '\0';
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: no ROM record; ROM watched: 62 of 1024 KiB") ==
	    0 && gpu_status_check(&st) == 0,
	    "no record: what an approval records, the card's ROM watched");
	(void)strlcpy(h->user, "work", sizeof(h->user));
	h->hand_why = GPU_HELD_ROM_CHANGED;
	h->rom_src = GPU_ROM_SRC_BOOT;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: ROM changed; boot copy: checked each boot; "
	    "last guest: work") == 0,
	    "a changed ROM, the boot copy: its words, the last guest named");
	h->hand_why = GPU_HELD_ROM_CHANGED_VM;
	h->rom_src = GPU_ROM_SRC_NONE;
	h->rom_kib = 0;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: ROM changed after work; power off; "
	    "firmware: not watched") == 0,
	    "changed after a guest: power off first; no ROM image");
	h->hand_why = GPU_HELD_REFUSED;
	h->hand_check = GPU_GATE_ATS;
	h->refused = 1U << GPU_GATE_ATS;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strncmp(b, "held: 8: ", 9) == 0 &&
	    strstr(b, ", refused at attach") != NULL &&
	    gpu_status_check(&st) == 0, "\"held: <check> refused at "
	    "attach\"");
	h->hand_why = GPU_HELD_FD_LIVES;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: descriptor outlives VM") == 0,
	    "\"held: descriptor outlives VM\"");
	h->hand_why = GPU_HELD_TAKEN;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: taken by other driver") == 0,
	    "\"held: taken by other driver\"");
	h->hand_why = GPU_HELD_USED;
	gpu_hand_status_line(h, b, sizeof(b));
	check(strcmp(b, "held: used this boot; power off to reassign") ==
	    0 && gpu_status_check(&st) == 0 &&
	    !gpu_approvable(h), "\"held: used this boot\", not approvable");
#define REFUSED(what, set, unset) do {					\
		set;							\
		check(gpu_status_check(&st) != 0, what);		\
		unset;							\
	} while (0)
	REFUSED("a hand-off state out of range: refused",
	    h->hand = GPU_HAND_ENDED + 1, h->hand = GPU_HAND_HELD);
	REFUSED("a reason out of range: refused",
	    h->hand_why = GPU_HELD_MAX + 1, h->hand_why = GPU_HELD_USED);
	REFUSED("a check out of range: refused",
	    h->hand_check = GPU_GATE_ATS + 1, h->hand_check = GPU_GATE_ATS);
	REFUSED("a source out of range: refused",
	    h->rom_src = GPU_ROM_SRC_BOOT + 1, h->rom_src = 0);
	REFUSED("a check both proven and refused: refused",
	    h->proven = 1U << GPU_GATE_ATS, h->proven = 0);
	REFUSED("watched past the ROM region: refused",
	    h->rom_kib = 2048, h->rom_kib = 0);
	REFUSED("a name with no NUL: refused",
	    memset(h->user, 'a', sizeof(h->user)), h->user[0] = '\0');
#undef REFUSED
	check(gpu_status_check(&st) == 0, "and back: taken");
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	ok = gpu_approvable(h);
	h->hand_why = GPU_HELD_RECORD_BAD;
	ok = ok && gpu_approvable(h);
	h->hand_why = GPU_HELD_ROM_CHANGED_VM;
	ok = ok && !gpu_approvable(h);
	h->hand_why = GPU_HELD_RESET;
	ok = ok && !gpu_approvable(h);
	h->hand = GPU_HAND_READY;
	h->hand_why = GPU_HELD_NONE;
	check(ok && !gpu_approvable(h) &&
	    strncmp(gpu_approve_words(HELPER_APPROVE_OK), "approved", 8) == 0 &&
	    strstr(gpu_approve_words(HELPER_APPROVE_AFTER_VM), "power off") !=
	    NULL && strcmp(gpu_approve_words(99), "refused: no answer") ==
	    0, "F9 asks only for a GPU held for its ROM (none after a guest); "
	    "each answer in words");
	check(gpu_approve_wait(&st, b, sizeof(b)) == -1 && b[0] == '\0',
	    "none waits: no approve line");
	h->hand = GPU_HAND_HELD;
	h->hand_why = GPU_HELD_NO_RECORD;
	check(gpu_approve_wait(&st, b, sizeof(b)) == 0 && strcmp(b,
	    "0000:01:00.0: no ROM record") == 0, "one waits: F9's "
	    "line says which and why");
	h->hand_why = GPU_HELD_ROM_CHANGED;
	check(gpu_approve_wait(&st, b, sizeof(b)) == 0 &&
	    strstr(b, "ROM changed") != NULL, "a changed ROM: said");
	h->hand_why = GPU_HELD_ROM_CHANGED_VM;
	check(gpu_approve_wait(&st, b, sizeof(b)) == -1,
	    "changed after a guest: power off first, no approve line");
	memset(h->user, 0, sizeof(h->user));
	h->hand = 0;
	h->hand_why = h->hand_check = 0;
	h->refused = 0;
	h->bar_kib = 0;
	h->cls = 0x04;
	check(gpu_status_check(&st) != 0, "a class not a GPU's: refused");
	check(alert_obj_is_gpu(ALERT_GPU_WEDGED) &&
	    alert_obj_is_gpu(ALERT_GPU_CHECK(1)) &&
	    alert_obj_is_gpu(ALERT_GPU_HANDOFF_FAILED) &&
	    !alert_obj_is_gpu(ALERT_GPU_LOST), "alert_obj_is_gpu: the gate's "
	    "class and the hand-off's");
}

/*
 * Why a sleep ended (handle_sleep): a fake sysfs and procfs.  No new
 * failure, no wake irq: the time slept; a new failure: its device, step
 * and errno; a wake irq: its number and name; the write's own errno.
 */
static void
test_sleep_why(void)
{
	struct mon_sleep_stats	st, af;
	struct mon_sleep_why	w;
	char			procr[PATH_MAX], buf[PATH_MAX];

	world();
	(void)snprintf(procr, sizeof(procr), "%s/proc", root);
	(void)mkfile(sysr, "power/suspend_stats/fail", "2\n");
	(void)mkfile(sysr, "power/suspend_stats/last_failed_dev",
	    "0000:59:00.0\n");
	(void)mkfile(sysr, "power/suspend_stats/last_failed_step",
	    "suspend\n");
	(void)mkfile(sysr, "power/suspend_stats/last_failed_errno", "-16\n");
	(void)mkfile(procr, "interrupts",
	    "            CPU0       CPU1\n"
	    "   9:          0          4  IR-IO-APIC    9-fasteoi   acpi\n"
	    " 123:         17          0  IR-PCI-MSI 327680-edge      "
	    "xhci_hcd\n"
	    "NMI:          0          0   Non-maskable interrupts\n");
	mon_sleep_stats(sysr, &st);
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 42, &w);
	check(st.gpe[0x6d] == 0 && st.fail == 2 && w.n == 1 && strcmp(w.line[0], "slept 42 s") == 0,
	    "sleep: no new failure, no wake irq: slept 42 s");
	(void)mkfile(sysr, "power/suspend_stats/fail", "3\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, EBUSY, 0, &w);
	check(w.n == 2 && strcmp(w.line[0],
	    "refused by 0000:59:00.0 (step suspend, -16)") == 0 &&
	    strcmp(w.line[1], "write failed: EBUSY") == 0,
	    "sleep: a new failure: refused by its device, then the write's "
	    "errno");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 0, ENOENT, 0, &w);
	check(w.n == 1 && strcmp(w.line[0], "state not opened: ENOENT") == 0,
	    "sleep: state file not opened: that alone, no refusal");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 7, &w);
	check(w.n == 1 && strcmp(w.line[0], "slept 7 s") == 0,
	    "sleep: a new failure, write took: no refusal, slept first");
	mon_sleep_stats(sysr, &st);
	(void)mkfile(sysr, "power/pm_wakeup_irq", "123\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 0, &w);
	check(w.n == 1 &&
	    strcmp(w.line[0], "woken by irq 123 (xhci_hcd) after 0 s") == 0,
	    "sleep: a wake irq: woken by it, its name from interrupts");
	(void)mkfile(sysr, "power/pm_wakeup_irq", "77\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 5, &w);
	check(w.n == 1 && strcmp(w.line[0], "woken by irq 77 after 5 s") == 0,
	    "sleep: a wake irq not in interrupts: its number alone");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe6D",
	    "       3  EN     enabled      unmasked\n");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe13",
	    "      10  EN     enabled      unmasked\n");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe_all", "99\n");
	(void)mkfile(sysr, "power/pm_wakeup_irq", "9\n");
	mon_sleep_stats(sysr, &st);
	check(st.gpe[0x6d] == 3 && st.gpe[0x13] == 10 && st.gpe[0] == 0,
	    "sleep: gpe counts read, first field, none for no file");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe6D",
	    "       4  EN STS enabled      unmasked\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 0, &w);
	check(w.n == 1 &&
	    strcmp(w.line[0], "woken by irq 9 (acpi, gpe 6D) after 0 s") == 0,
	    "sleep: a gpe's count rose: named after the irq's name");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe6D",
	    "       9  EN     enabled      unmasked\n");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe13",
	    "      12  EN     enabled      unmasked\n");
	(void)mkfile(sysr, "power/pm_wakeup_irq", "77\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 1, &w);
	check(w.n == 1 &&
	    strcmp(w.line[0], "woken by irq 77 (gpe 6D 13) after 1 s") == 0,
	    "sleep: two gpes rose, no irq name: the largest rise first");
	(void)mkfile(sysr, "bus/pci/devices/0000:00:14.3/power/"
	    "wakeup_count", "2\n");
	(void)mkfile(sysr, "bus/pci/devices/0000:00:14.0/power/"
	    "wakeup_count", "5\n");
	(void)mkfile(sysr, "bus/usb/devices/1-2/power/wakeup_count", "4\n");
	(void)mkfile(sysr, "power/pm_wakeup_irq", "9\n");
	mon_sleep_stats(sysr, &st);
	check(st.ndev == 3 && strcmp(st.dev[0], "0000:00:14.0") == 0 &&
	    st.woke[0] == 5 && strcmp(st.dev[2], "1-2") == 0 &&
	    st.woke[2] == 4, "sleep: wake counts read, PCI then USB, by name");
	(void)mkfile(sysr, "firmware/acpi/interrupts/gpe6D",
	    "      11  EN     enabled      unmasked\n");
	(void)mkfile(sysr, "bus/pci/devices/0000:00:14.3/power/"
	    "wakeup_count", "3\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 0, &w);
	check(w.n == 1 && strcmp(w.line[0],
	    "woken by irq 9 (acpi, gpe 6D: 0000:00:14.3) after 0 s") == 0,
	    "sleep: woke at 0 s: the gpe and the functions whose count rose");
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 3, &w);
	check(w.n == 1 &&
	    strcmp(w.line[0], "woken by irq 9 (acpi, gpe 6D) after 3 s") == 0,
	    "sleep: woke after 3 s: the gpe alone");
	(void)snprintf(buf, sizeof(buf), "%s/power/pm_wakeup_irq", sysr);
	(void)unlink(buf);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 0, &w);
	check(w.n == 1 && strcmp(w.line[0],
	    "slept 0 s (gpe 6D: 0000:00:14.3)") == 0,
	    "sleep: slept 0 s, no irq: the gpe and its functions");
	mon_sleep_why(sysr, procr, &st, &af, 1, EBUSY, 0, &w);
	check(w.n == 1 && strcmp(w.line[0],
	    "write failed: EBUSY, gpe 6D: 0000:00:14.3") == 0,
	    "sleep: refused: the gpe and its functions");
	mon_sleep_stats(sysr, &st);
	(void)mkfile(sysr, "bus/usb/devices/1-2/power/wakeup_count", "5\n");
	mon_sleep_stats(sysr, &af);
	mon_sleep_why(sysr, procr, &st, &af, 1, 0, 0, &w);
	check(w.n == 1 && strcmp(w.line[0], "slept 0 s (1-2)") == 0,
	    "sleep: no gpe rose, a USB device's count did: it alone named");
}

/* A link under the root to a dir under it: rel, link both under sysr. */
static void
wake_link(const char *rel, const char *link)
{
	char	p[PATH_MAX], t[PATH_MAX];

	(void)snprintf(t, sizeof(t), "%s/%s", sysr, rel);
	(void)snprintf(p, sizeof(p), "%s/%s", sysr, link);
	(void)symlink(t, p);
}

/*
 * An input under rel (under sysr) with capabilities ev and key, its bus
 * type bus; linked as class/input/name.
 */
static void
wake_input(const char *rel, const char *name, const char *ev,
    const char *key, const char *bus)
{
	char	t[256], l[256];

	(void)snprintf(t, sizeof(t), "%s/input/%s/capabilities/ev", rel,
	    name);
	(void)mkfile(sysr, t, ev);
	(void)snprintf(t, sizeof(t), "%s/input/%s/capabilities/key", rel,
	    name);
	(void)mkfile(sysr, t, key);
	(void)snprintf(t, sizeof(t), "%s/input/%s/id/bustype", rel, name);
	(void)mkfile(sysr, t, bus);
	(void)mkfile(sysr, "class/input/.made", "");
	(void)snprintf(t, sizeof(t), "%s/input/%s", rel, name);
	(void)snprintf(l, sizeof(l), "class/input/%s", name);
	wake_link(t, l);
}

/* A wakeup file's value read back, "" when none. */
static const char *
wake_read(const char *rel, char *v, size_t len)
{
	char	t[PATH_MAX];

	(void)snprintf(t, sizeof(t), "%s/%s/power", sysr, rel);
	if (sys_line(t, "wakeup", v, len) != 0)
		v[0] = '\0';
	return (v);
}

/* sysfs takes a write whole: each fake wakeup file wk set, cut first. */
static void
wake_cut(const struct mon_sleep_wake *wk)
{
	char	p[PATH_MAX];
	int	i;

	for (i = 0; i < wk->n; i++) {
		(void)snprintf(p, sizeof(p), "%s/bus/%s/devices/%s/power/"
		    "wakeup", sysr, wk->dev[i].bus, wk->dev[i].addr);
		(void)truncate(p, 0);
	}
}

#define WAKE_KBD_KEYS	"1000000000007 ff800000000007ff " \
			"febeffdff3cfffff fffffffffffffffe\n"
#define WAKE_PCH	"bus/pci/devices/0000:00:14.0"

/*
 * Wake off for a sleep, a small PC's shape: the PCH xHCI 14.0 with a
 * keyboard (1-2), a mouse (1-5), the sleep button's HID (1-3), a stick
 * (1-4) and a Bluetooth adapter (1-7); the Thunderbolt xHCI 0d.0 with
 * its root hub (usb3) and nothing on it; a root port (1c.4), the Wi-Fi
 * (14.3).  Off: every enabled one with no keyboard below it, the mouse
 * and the adapter too; kept: the keyboard's way up.  Disabled, an
 * interface, no wakeup file: untouched.  Back after, the same device
 * alone.  A Bluetooth keyboard through uhid: the adapter's way kept.
 * No keyboard: all off, "wake kept: none".  Past the caps: said.  The
 * ACPI wake list: its enabled devices.
 */
static void
test_sleep_wake(void)
{
	struct mon_sleep_wake	wk, wk0;
	char			p[PATH_MAX], t[PATH_MAX], v[32], buf[256];
	char			procr[PATH_MAX];
	/* Each one's wakeup before and while asleep. */
	static const struct { const char *rel, *link, *v, *off; } d[] = {
		{ WAKE_PCH, NULL, "enabled", "enabled" },
		{ "bus/pci/devices/0000:00:0d.0", NULL, "enabled",
		    "disabled" },
		{ "bus/pci/devices/0000:00:1c.4", NULL, "enabled",
		    "disabled" },
		{ "bus/pci/devices/0000:00:14.3", NULL, "enabled",
		    "disabled" },
		{ "bus/pci/devices/0000:00:1f.6", NULL, "disabled",
		    "disabled" },
		{ WAKE_PCH "/usb1", "bus/usb/devices/usb1", "enabled",
		    "enabled" },
		{ WAKE_PCH "/usb1/1-2", "bus/usb/devices/1-2", "enabled",
		    "enabled" },
		{ WAKE_PCH "/usb1/1-3", "bus/usb/devices/1-3", "enabled",
		    "disabled" },
		{ WAKE_PCH "/usb1/1-4", "bus/usb/devices/1-4", "enabled",
		    "disabled" },
		{ WAKE_PCH "/usb1/1-4/1-4:1.0", "bus/usb/devices/1-4:1.0",
		    "enabled", "enabled" },
		{ WAKE_PCH "/usb1/1-5", "bus/usb/devices/1-5", "enabled",
		    "disabled" },
		{ WAKE_PCH "/usb1/1-6", "bus/usb/devices/1-6", "disabled",
		    "disabled" },
		{ WAKE_PCH "/usb1/1-7", "bus/usb/devices/1-7", "enabled",
		    "disabled" },
		{ "bus/pci/devices/0000:00:0d.0/usb3", "bus/usb/devices/usb3",
		    "enabled", "disabled" },
	};
	size_t			i;
	int			bad;

	world();
	(void)mkfile(sysr, "bus/usb/devices/.made", "");
	(void)mkfile(sysr, "devices/virtual/.made", "");
	for (i = 0; i < sizeof(d) / sizeof(d[0]); i++) {
		(void)snprintf(t, sizeof(t), "%s/power/wakeup", d[i].rel);
		(void)snprintf(v, sizeof(v), "%s\n", d[i].v);
		(void)mkfile(sysr, t, v);
		if (d[i].link != NULL)
			wake_link(d[i].rel, d[i].link);
	}
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/idVendor", "0781\n");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/idProduct", "5583\n");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/serial", "4C53\n");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-7/1-7:1.0/bInterfaceClass",
	    "e0\n");
	wake_link(WAKE_PCH "/usb1/1-7/1-7:1.0", "bus/usb/devices/1-7:1.0");
	(void)mkfile(sysr, "bus/pci/devices/0000:03:00.0/power/control",
	    "auto\n");
	/* A boot keyboard; a mouse; the sleep button's keys alone. */
	wake_input(WAKE_PCH "/usb1/1-2/1-2:1.0/0003:046D:C31C.0001",
	    "input3", "120013\n", WAKE_KBD_KEYS, "0003\n");
	wake_input(WAKE_PCH "/usb1/1-5/1-5:1.0/0003:046D:C077.0002",
	    "input5", "17\n", "70000 0 0 0 0\n", "0003\n");
	wake_input(WAKE_PCH "/usb1/1-3/1-3:1.1/0003:8087:0A1E.0003",
	    "input4", "13\n", "4000 0 0 0 0\n", "0003\n");
	mon_sleep_wake_off(sysr, &wk);
	check(wk.n == 8 && strcmp(wk.off, "wake off: 0000:00:0d.0 "
	    "0000:00:14.3 0000:00:1c.4 1-3 1-4 1-5 1-7 usb3") == 0,
	    "sleep: wake off: the TBT xHCI, its hub, a port, the Wi-Fi, the "
	    "sleep button, a stick, a mouse, an adapter with no BT keyboard");
	check(strcmp(wk.kept, "wake kept: 0000:00:14.0 1-2 usb1") == 0 &&
	    wk.left[0] == '\0' && wk.incap == 0,
	    "sleep: wake kept: the keyboard's way up; none left on");
	for (bad = 0, i = 0; i < sizeof(d) / sizeof(d[0]); i++)
		bad += strcmp(wake_read(d[i].rel, v, sizeof(v)), d[i].off) != 0;
	check(bad == 0, "sleep: wake off: each as it should be asleep; "
	    "disabled, an interface: untouched");
	check(strcmp(wk.dev[4].addr, "1-4") == 0 &&
	    strcmp(wk.dev[4].id, "0781:5583:4C53") == 0,
	    "sleep: wake off: a USB device's vendor, product, serial kept");
	wk0 = wk;
	wake_cut(&wk);
	check(mon_sleep_wake_back(sysr, &wk0) == 0,
	    "sleep: wake back: all restored");
	for (bad = 0, i = 0; i < sizeof(d) / sizeof(d[0]); i++)
		bad += strcmp(wake_read(d[i].rel, v, sizeof(v)), d[i].v) != 0;
	check(bad == 0, "sleep: wake back: each its old value");
	(void)snprintf(t, sizeof(t), "%s/bus/pci/devices/0000:03:00.0/power",
	    sysr);
	check(access(t, F_OK) == 0 && sys_line(t, "wakeup", v,
	    sizeof(v)) != 0, "sleep: no wakeup file: skipped, none made");

	/* Names reused while asleep: another stick, 1-3 moved. */
	mon_sleep_wake_off(sysr, &wk);
	wake_cut(&wk);
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/serial", "9F00\n");
	(void)snprintf(p, sizeof(p), "%s/bus/usb/devices/1-3", sysr);
	(void)unlink(p);
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-1/1-3/power/wakeup", "");
	wake_link(WAKE_PCH "/usb1/1-1/1-3", "bus/usb/devices/1-3");
	check(mon_sleep_wake_back(sysr, &wk) == 2 &&
	    wk.dev[3].lost == MON_SLEEP_LOST_CHANGED &&
	    wk.dev[4].lost == MON_SLEEP_LOST_CHANGED &&
	    wk.dev[5].lost == 0 &&
	    strcmp(wake_read(WAKE_PCH "/usb1/1-4", v, sizeof(v)), "") == 0 &&
	    strcmp(wake_read(WAKE_PCH "/usb1/1-1/1-3", v, sizeof(v)), "") ==
	    0, "sleep: wake back: a name another device has: not written, "
	    "changed");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/serial", "4C53\n");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-4/power/wakeup", "enabled\n");
	(void)unlink(p);
	wake_link(WAKE_PCH "/usb1/1-3", "bus/usb/devices/1-3");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-3/power/wakeup", "enabled\n");
	(void)snprintf(p, sizeof(p), "%s/" WAKE_PCH "/usb1/1-5/power/wakeup",
	    sysr);
	(void)unlink(p);
	check(mon_sleep_wake_back(sysr, &wk) == 1 &&
	    wk.dev[3].lost == 0 && wk.dev[4].lost == 0 &&
	    wk.dev[5].lost == MON_SLEEP_LOST_WRITE,
	    "sleep: a restore write that fails: counted, lost set");
	(void)mkfile(sysr, WAKE_PCH "/usb1/1-5/power/wakeup", "enabled\n");

	/* A Bluetooth keyboard through uhid, no USB keyboard. */
	(void)snprintf(p, sizeof(p), "%s/class/input/input3", sysr);
	(void)unlink(p);
	wake_input("devices/virtual/misc/uhid/0005:046D:B342.0004", "input20",
	    "120013\n", WAKE_KBD_KEYS, "0005\n");
	mon_sleep_wake_off(sysr, &wk);
	check(strcmp(wk.kept, "wake kept: 0000:00:14.0 1-7 usb1") == 0 &&
	    strcmp(wk.off, "wake off: 0000:00:0d.0 0000:00:14.3 "
	    "0000:00:1c.4 1-2 1-3 1-4 1-5 usb3") == 0,
	    "sleep: a BT keyboard through uhid: the adapter's way kept");
	wake_cut(&wk);
	(void)mon_sleep_wake_back(sysr, &wk);
	/* The same keyboard on another bus under virtual: not Bluetooth. */
	(void)mkfile(sysr, "devices/virtual/misc/uhid/0005:046D:B342.0004/"
	    "input/input20/id/bustype", "0003\n");
	mon_sleep_wake_off(sysr, &wk);
	check(strcmp(wk.kept, "wake kept: none") == 0 && wk.n == 11 &&
	    wk.left[0] == '\0' && strcmp(wk.dev[1].addr, "0000:00:14.0") == 0,
	    "sleep: no keyboard to wake it: every enabled one off, none kept");
	wake_cut(&wk);
	(void)mon_sleep_wake_back(sysr, &wk);

	/* Past MON_SLEEP_WAKE_MAX: the rest left on, no "none" said. */
	for (i = 0; i < MON_SLEEP_WAKE_MAX; i++) {
		(void)snprintf(t, sizeof(t), "bus/usb/devices/2-%zu/power/"
		    "wakeup", i + 10);
		(void)mkfile(sysr, t, "enabled\n");
	}
	mon_sleep_wake_off(sysr, &wk);
	check(wk.n == MON_SLEEP_WAKE_MAX && wk.kept[0] == '\0' &&
	    strcmp(wk.left, "wake left on: 2-33 2-34 2-35 2-36 2-37 2-38 "
	    "2-39 2-40 2-41 usb1 usb3") == 0,
	    "sleep: past the cap: the rest left on, said; no \"none\"");
	wake_cut(&wk);
	(void)mon_sleep_wake_back(sysr, &wk);
	for (i = 0; i < MON_SLEEP_WAKE_MAX; i++) {
		(void)snprintf(p, sizeof(p), "%s/bus/usb/devices/2-%zu/power/"
		    "wakeup", sysr, i + 10);
		(void)unlink(p);
	}

	/* More keyboards than MON_SLEEP_INPUTS: the count said. */
	(void)snprintf(p, sizeof(p), "%s/class/input/input20", sysr);
	(void)unlink(p);
	for (i = 0; i < MON_SLEEP_INPUTS + 1; i++) {
		(void)snprintf(t, sizeof(t), WAKE_PCH "/usb1/1-2/k%zu", i);
		(void)snprintf(buf, sizeof(buf), "input%zu", 100 + i);
		wake_input(t, buf, "120013\n", WAKE_KBD_KEYS, "0003\n");
	}
	mon_sleep_wake_off(sysr, &wk);
	check(wk.incap == MON_SLEEP_INPUTS + 1 &&
	    strcmp(wk.kept, "wake kept: 0000:00:14.0 1-2 usb1") == 0,
	    "sleep: past the inputs cap: their count said");
	wake_cut(&wk);
	(void)mon_sleep_wake_back(sysr, &wk);

	(void)snprintf(procr, sizeof(procr), "%s/proc", root);
	check(mon_sleep_wake_enabled(procr, buf, sizeof(buf)) == -1,
	    "sleep: no acpi/wakeup: -1");
	(void)mkfile(procr, "acpi/wakeup",
	    "Device\tS-state\t  Status   Sysfs node\n"
	    "GLAN\t  S4\t*enabled   pci:0000:00:1f.6\n"
	    "XHC\t  S4\t*enabled   pci:0000:00:14.0\n"
	    "XDCI\t  S4\t*disabled\n"
	    "PXSX\t  S4\t*enabled   pci:0000:59:00.0\n"
	    "LID0\t  S4\t enabled   platform:PNP0C0D:00\n");
	check(mon_sleep_wake_enabled(procr, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "wake enabled: GLAN XHC PXSX LID0") == 0,
	    "sleep: acpi wake list: the enabled devices");
	(void)mkfile(procr, "acpi/wakeup",
	    "Device\tS-state\t  Status   Sysfs node\n"
	    "XDCI\t  S4\t*disabled\n");
	check(mon_sleep_wake_enabled(procr, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "wake enabled: none") == 0,
	    "sleep: acpi wake list, none enabled: none");
}

/*
 * A NIC measured on its box (mon_nicm.c), the hand-off's states set as
 * mon_scrub sets them, a fake scratch VM, a fake clock, a fake record:
 * the steps in order, each failure's step, the approval and its record,
 * the release row back; a record read at boot.
 */
static uint64_t			nicm_ms;
static pid_t			nicm_pid;	/* the next launch's, -1 none */
static pid_t			nicm_killed;
static int			nicm_launches;
static uint8_t			nicm_k;		/* the kernel's bytes */
static int			nicm_rec_rc;
static struct gpu_nic_rec	nicm_rec;
static int			nicm_recs;

static uint64_t
nicm_now(void)
{
	return (nicm_ms);
}

static pid_t
nicm_launch(size_t g, uint8_t kernel[GPU_ROM_SHA])
{
	nicm_launches++;
	memset(kernel, nicm_k, GPU_ROM_SHA);
	return (nicm_pid);
}

static void
nicm_kill(pid_t pid)
{
	nicm_killed = pid;
}

static void
nicm_say(const char *line)
{
	printf("    %s\n", line);
}

static int	nicm_nobox;

static int
nicm_box_id(uint8_t out[GPU_ROM_SHA])
{
	memset(out, 0x5e, GPU_ROM_SHA);
	return (nicm_nobox ? -1 : 0);
}

static int
nicm_record(const struct gpu_nic_rec *rec)
{
	nicm_rec = *rec;
	nicm_recs++;
	return (nicm_rec_rc);
}

static const struct mon_nicm_ops	nicm_ops = {
	.now = nicm_now,
	.launch = nicm_launch,
	.kill = nicm_kill,
	.say = nicm_say,
	.record = nicm_record,
	.box = nicm_box_id,
};

/* A GPU and an I225 NIC, the I225 on the network row not measured. */
static void
nicm_box(struct dev_box *box, struct gpu_fn *fn)
{
	size_t	r;

	box_of(box, fn, 2);
	box->g[0].hand = GPU_HAND_HELD;		/* the GPU out of the way */
	(void)strlcpy(fn[1].addr, "0000:59:00.0", sizeof(fn[1].addr));
	fn[1].vendor = 0x8086;
	fn[1].device = 0x15f3;
	fn[1].cls = 0x020000;
	fn[1].group = 17;
	box->g[1].where = GPU_NET;
	for (r = 0; r < gpu_nrows && (gpu_rows[r].where != GPU_NET ||
	    gpu_rows[r].state != GPU_UNMEASURED); r++)
		;
	box->g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	nicm_pid = 4242;
	nicm_killed = -1;
	nicm_launches = 0;
	nicm_k = 0xc3;
	nicm_rec_rc = 0;
	nicm_recs = 0;
	nicm_ms = 1000;
}

/* The VM's settle passed, its kill, its reap: SIGKILL's status. */
static void
nicm_vm_end(struct mon_nicm *m, struct dev_box *box)
{
	nicm_ms += MON_NICM_SETTLE_MS;
	(void)mon_nicm_tick(m, box);
	(void)mon_nicm_reaped(m, box, nicm_killed, SIGKILL);
}

static void
test_nicm(void)
{
	struct mon_nicm		 m;
	struct dev_box		 box;
	struct gpu_fn		 fn[2];
	struct gpu_nic_rec	 rec;
	struct gpu_rom_id	 id;
	const struct gpu_row	*rel;
	uint8_t			 k[GPU_ROM_SHA], bx[GPU_ROM_SHA];
	size_t			 r;
	int			 ok, why;

	printf("a NIC measured on its box:\n");
	memset(bx, 0x5e, sizeof(bx));
	nicm_box(&box, fn);
	rel = box.g[1].row[gpu_path_slot(GPU_VFIO)];
	mon_nicm_init(&m, &nicm_ops);
	ok = mon_nicm_start(&m, &box, "0000:09:00.0") == HELPER_NICM_NONE &&
	    mon_nicm_start(&m, &box, fn[0].addr) == HELPER_NICM_NONE;
	for (r = 0; r < gpu_nrows && gpu_rows[r].state != GPU_EXCLUDED; r++)
		;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	ok = ok && mon_nicm_start(&m, &box, fn[1].addr) == HELPER_NICM_ROW;
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = rel;
	box.g[1].fails = 1U << GPU_GATE_IRQ;
	ok = ok && mon_nicm_start(&m, &box, fn[1].addr) == HELPER_NICM_GATE;
	box.g[1].fails = 0;
	box.g[1].hand = GPU_HAND_HELD;
	ok = ok && mon_nicm_start(&m, &box, fn[1].addr) == HELPER_NICM_BUSY;
	box.g[1].hand = GPU_HAND_CHECK;
	check(ok && !mon_nicm_busy(&m) && !dev_box_is_here(&box, 1),
	    "nicm: no card, a GPU, an excluded row, a failed gate, a card not "
	    "to check: refused, nothing changed");
	check(mon_nicm_start(&m, &box, fn[1].addr) == HELPER_NICM_OK &&
	    mon_nicm_busy(&m) && m.step == HELPER_NICM_STEP_START &&
	    dev_box_is_here(&box, 1) && mon_scrub_cycles(&box, 1) &&
	    mon_scrub_pick(&box) == 1 &&
	    mon_nicm_start(&m, &box, fn[1].addr) == HELPER_NICM_BUSY,
	    "nicm: started: its row allowed, the cycle takes it; a second "
	    "start busy");
	box.g[1].hand = GPU_HAND_PROBING;
	(void)mon_nicm_tick(&m, &box);
	ok = m.step == HELPER_NICM_STEP_START && nicm_launches == 0;
	box.g[1].hand = GPU_HAND_READY;
	box.g[1].rom.id.subvendor = 0x8086;
	box.g[1].rom.id.subdevice = 0x0000;
	(void)mon_nicm_tick(&m, &box);
	check(ok && m.step == HELPER_NICM_STEP_HELD && nicm_launches == 1 &&
	    m.pid == 4242 && m.phase == MON_NICM_VM1 &&
	    m.id.subvendor == 0x8086, "nicm: \"ready\": held; a scratch VM "
	    "given it");
	nicm_ms += MON_NICM_SETTLE_MS - 1;
	ok = mon_nicm_tick(&m, &box) == 1 && nicm_killed == -1;
	nicm_ms += 1;
	(void)mon_nicm_tick(&m, &box);
	check(ok && m.step == HELPER_NICM_STEP_GIVEN && nicm_killed == 4242 &&
	    mon_nicm_reaped(&m, &box, 999, 0) == 0 &&
	    mon_nicm_reaped(&m, &box, 4242, SIGKILL) == 1 &&
	    box.g[1].hand == GPU_HAND_ENDED && m.phase == MON_NICM_READY2 &&
	    mon_scrub_pick(&box) == 1, "nicm: its settle, then given, killed; "
	    "its end the hold's");
	box.g[1].hand = GPU_HAND_CHECK;
	(void)mon_nicm_tick(&m, &box);
	ok = m.step == HELPER_NICM_STEP_GIVEN;
	box.g[1].hand = GPU_HAND_READY;
	nicm_pid = 4343;
	(void)mon_nicm_tick(&m, &box);
	check(ok && m.step == HELPER_NICM_STEP_RESET && nicm_launches == 2 &&
	    m.phase == MON_NICM_VM2, "nicm: reset, taken again: the second "
	    "scratch VM");
	nicm_vm_end(&m, &box);
	check(m.step == HELPER_NICM_STEP_AGAIN && m.phase == MON_NICM_BACK &&
	    !dev_box_is_here(&box, 1) && box.g[1].hand == GPU_HAND_ENDED &&
	    mon_scrub_pick(&box) == 1, "nicm: given again; its release row "
	    "back before the last hold");
	box.g[1].hand = GPU_HAND_CHECK;
	(void)mon_nicm_tick(&m, &box);
	check(m.step == HELPER_NICM_STEP_OK && !mon_nicm_busy(&m) &&
	    box.g[1].hand == GPU_HAND_HELD &&
	    box.g[1].hand_why == GPU_HELD_MEASURED &&
	    mon_scrub_pick(&box) == -1 && gpu_name(&box, GPU_ROLE_NET) == -1 &&
	    mon_scrub_uplink(&box, &why, NULL) == HELPER_NET_UPLINK_UNMEASURED,
	    "nicm: OK: held, no cycle, no net VM till approved");

	ok = mon_nicm_approve(&m, &box, fn[1].addr, 0x8086, 0x125c, 7) ==
	    HELPER_NICM_NOT_OK && mon_nicm_approve(&m, &box, "0000:09:00.0",
	    0x8086, 0x15f3, 7) == HELPER_NICM_NONE &&
	    mon_nicm_approve(&m, &box, fn[0].addr, 0x8086, 0x15f3, 7) ==
	    HELPER_NICM_NOT_OK;
	nicm_rec_rc = -1;
	ok = ok && mon_nicm_approve(&m, &box, fn[1].addr, 0x8086, 0x15f3,
	    7) == HELPER_NICM_WRITE && m.step == HELPER_NICM_STEP_OK &&
	    !dev_box_is_here(&box, 1);
	check(ok, "nicm: another device or address: refused; a record not "
	    "written: still waits");
	nicm_rec_rc = 0;
	nicm_nobox = 1;
	ok = mon_nicm_approve(&m, &box, fn[1].addr, 0x8086, 0x15f3, 7) ==
	    HELPER_NICM_WRITE && m.step == HELPER_NICM_STEP_OK;
	nicm_nobox = 0;
	check(ok, "nicm: no box identity: no record, still waits");
	memset(k, 0xc3, sizeof(k));
	check(mon_nicm_approve(&m, &box, fn[1].addr, 0x8086, 0x15f3,
	    1794355200) == HELPER_NICM_OK && m.step ==
	    HELPER_NICM_STEP_APPROVED && dev_box_is_here(&box, 1) &&
	    box.g[1].hand == GPU_HAND_CHECK && mon_scrub_pick(&box) == 1 &&
	    strcmp(nicm_rec.id.addr, fn[1].addr) == 0 &&
	    nicm_rec.id.device == 0x15f3 && nicm_rec.id.subvendor == 0x8086 &&
	    nicm_rec.group == 17 && nicm_rec.when == 1794355200 &&
	    memcmp(nicm_rec.kernel, k, sizeof(k)) == 0 &&
	    memcmp(nicm_rec.box, bx, sizeof(bx)) == 0 &&
	    mon_nicm_approve(&m, &box, fn[1].addr, 0x8086, 0x15f3, 7) ==
	    HELPER_NICM_NOT_OK, "nicm: approved: its record (ids, address, "
	    "group, kernel), its row allowed, to check for the net VM; once");

	/* Each failure: its step, the card back, the release row. */
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_HELD;
	(void)mon_nicm_tick(&m, &box);
	ok = mon_nicm_busy(&m) && mon_nicm_sleep_refused(&m) != NULL;
	(void)mon_nicm_tick(&m, &box);
	check(ok && m.step == HELPER_NICM_STEP_FAILED && m.fail ==
	    HELPER_NICM_STEP_HELD && !dev_box_is_here(&box, 1) &&
	    !mon_nicm_busy(&m), "nicm: held by the probe: FAILED: held, "
	    "then idle");
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	nicm_pid = -1;
	(void)mon_nicm_tick(&m, &box);
	(void)mon_nicm_tick(&m, &box);
	check(m.step == HELPER_NICM_STEP_FAILED && m.fail ==
	    HELPER_NICM_STEP_GIVEN && box.g[1].hand == GPU_HAND_ENDED &&
	    !dev_box_is_here(&box, 1) && gpu_name(&box, GPU_ROLE_NET) == -1,
	    "nicm: no scratch VM: FAILED: given, the ready card to the hold");
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	ok = mon_nicm_reaped(&m, &box, 4242, 0) == 1 &&
	    m.step == HELPER_NICM_STEP_FAILED &&
	    m.fail == HELPER_NICM_STEP_GIVEN;
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	nicm_ms += MON_NICM_SETTLE_MS;
	(void)mon_nicm_tick(&m, &box);
	check(ok && mon_nicm_reaped(&m, &box, 4242, VMM_EXIT_GPU_RESET << 8) &&
	    m.step == HELPER_NICM_STEP_FAILED && m.fail ==
	    HELPER_NICM_STEP_GIVEN && box.g[1].hand == GPU_HAND_ENDED &&
	    box.g[1].hand_why == GPU_HELD_REFUSED, "nicm: a VM that ends "
	    "early, or refuses the card: FAILED: given, the hold next");
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	nicm_vm_end(&m, &box);
	box.g[1].hand = GPU_HAND_HELD;
	box.g[1].hand_why = GPU_HELD_RESET;
	(void)mon_nicm_tick(&m, &box);
	ok = m.step == HELPER_NICM_STEP_FAILED &&
	    m.fail == HELPER_NICM_STEP_RESET;
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	nicm_vm_end(&m, &box);
	box.g[1].hand = GPU_HAND_READY;
	nicm_k = 0x3c;
	(void)mon_nicm_tick(&m, &box);
	check(ok && m.step == HELPER_NICM_STEP_FAILED &&
	    m.fail == HELPER_NICM_STEP_AGAIN, "nicm: a reset that fails: "
	    "FAILED: reset; another kernel the second time: FAILED");
	/*
	 * The deadline: a take that never ends fails at its bound, timeout;
	 * the take ending ready after, to the hold, never the trunk's.  A
	 * sleep is refused while it runs, taken once it is idle.
	 */
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	ok = mon_nicm_sleep_refused(&m) == NULL;
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	ok = ok && strcmp(mon_nicm_sleep_refused(&m),
	    "sleep refused: NIC measuring") == 0;
	box.g[1].hand = GPU_HAND_TAKING;
	nicm_ms += MON_NICM_DEADLINE_MS - 1;
	(void)mon_nicm_tick(&m, &box);
	ok = ok && m.step == HELPER_NICM_STEP_START;
	nicm_ms += 1;
	(void)mon_nicm_tick(&m, &box);
	ok = ok && m.step == HELPER_NICM_STEP_FAILED &&
	    m.fail == HELPER_NICM_STEP_TIMEOUT && mon_nicm_busy(&m) &&
	    !dev_box_is_here(&box, 1);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	check(ok && box.g[1].hand == GPU_HAND_ENDED && !mon_nicm_busy(&m) &&
	    mon_nicm_sleep_refused(&m) == NULL &&
	    gpu_name(&box, GPU_ROLE_NET) == -1 &&
	    strcmp(mon_nicm_words(m.fail), "timeout") == 0, "nicm: past "
	    "its bound: FAILED: timeout; its take's end to the hold; a sleep "
	    "refused till then");
	nicm_box(&box, fn);
	mon_nicm_init(&m, &nicm_ops);
	(void)mon_nicm_start(&m, &box, fn[1].addr);
	box.g[1].hand = GPU_HAND_READY;
	(void)mon_nicm_tick(&m, &box);
	nicm_ms += MON_NICM_DEADLINE_MS;
	(void)mon_nicm_tick(&m, &box);
	ok = m.fail == HELPER_NICM_STEP_TIMEOUT && nicm_killed == 4242 &&
	    mon_nicm_busy(&m);
	(void)mon_nicm_tick(&m, &box);
	ok = ok && mon_nicm_busy(&m);
	check(ok && mon_nicm_reaped(&m, &box, 4242, SIGKILL) == 1 &&
	    !mon_nicm_busy(&m) && box.g[1].hand == GPU_HAND_ENDED,
	    "nicm: past its bound with a scratch VM: killed, busy till its "
	    "reap, the card to the hold");

	/* F9's START: a card not measured, whatever the trunk has. */
	check(mon_nicm_start_gate(HELPER_NET_UPLINK_UNMEASURED) ==
	    HELPER_NICM_OK && mon_nicm_start_gate(HELPER_NET_UPLINK_HELD) ==
	    HELPER_NICM_BUSY && mon_nicm_start_gate(HELPER_NET_UPLINK_GATE) ==
	    HELPER_NICM_BUSY && mon_nicm_start_gate(HELPER_NET_UPLINK_ROM) ==
	    HELPER_NICM_BUSY && mon_nicm_start_gate(HELPER_NET_UPLINK_GROUP) ==
	    HELPER_NICM_BUSY && mon_nicm_start_gate(HELPER_NET_UPLINK_NONE) ==
	    HELPER_NICM_BUSY,
	    "nicm: START: a card not measured; any other reason busy");
	/* A lid shut meanwhile: one alert a measurement, not each ask. */
	{
		int	said = 0;

		ok = mon_nicm_sleep_alert("sleep refused: NIC measuring",
		    &said) == 1 && mon_nicm_sleep_alert("sleep refused: NIC "
		    "measuring", &said) == 0 && mon_nicm_sleep_alert(
		    "sleep refused: NIC measuring", &said) == 0;
		ok = ok && mon_nicm_sleep_alert(NULL, &said) == 0 &&
		    mon_nicm_sleep_alert("sleep refused: NIC measuring",
		    &said) == 1;
		check(ok && mon_nicm_sleep_alert("sleep refused: GPU "
		    "0000:01:00.0 in VM, power cut", &said) == 1 &&
		    mon_nicm_sleep_alert("sleep refused: GPU 0000:01:00.0 "
		    "in VM, power cut", &said) == 1 && said == 0,
		    "nicm: a sleep refused for it: one alert till a sleep or "
		    "another refusal; any other, each time");
	}

	check(strcmp(mon_nicm_words(HELPER_NICM_STEP_AGAIN), "given again") ==
	    0 && strcmp(mon_nicm_words(HELPER_NICM_STEP_MAX + 1), "?") == 0 &&
	    strcmp(mon_nicm_answer(HELPER_NICM_ROW), "release row wins") == 0,
	    "nicm: its words");

	/* A record read at boot. */
	nicm_box(&box, fn);
	memset(&rec, 0, sizeof(rec));
	memset(&id, 0, sizeof(id));
	(void)strlcpy(id.addr, fn[1].addr, sizeof(id.addr));
	id.vendor = 0x8086;
	id.device = 0x15f3;
	id.subvendor = 0x8086;
	rec.id = id;
	rec.group = 17;
	memset(rec.kernel, 0xc3, sizeof(rec.kernel));
	memset(rec.box, 0x5e, sizeof(rec.box));
	ok = mon_nicm_apply(&box, 1, &id, 1, &rec, k, bx, &why) == 0 &&
	    why == -1;
	box.fn[1].group = 18;
	ok = ok && mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 0 &&
	    why == GPU_NIC_REC_GROUP;
	box.fn[1].group = 17;
	k[0] ^= 1;
	ok = ok && mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 0 &&
	    why == GPU_NIC_REC_KERNEL;
	k[0] ^= 1;
	bx[0] ^= 1;
	ok = ok && mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 0 &&
	    why == GPU_NIC_REC_BOX;
	bx[0] ^= 1;
	id.subdevice = 1;
	ok = ok && mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 0 &&
	    why == GPU_NIC_REC_DEVICE && !dev_box_is_here(&box, 1);
	id.subdevice = 0;
	check(ok && mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 1 &&
	    why == GPU_NIC_REC_HOLDS && dev_box_is_here(&box, 1) &&
	    mon_scrub_cycles(&box, 1), "nicm at boot: no record, another "
	    "group, kernel, box or card: the release row; one that holds: "
	    "allowed");
	nicm_box(&box, fn);
	box.g[1].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	check(mon_nicm_apply(&box, 1, &id, 0, &rec, k, bx, &why) == 0 &&
	    why == MON_NICM_ROW_WINS && !mon_scrub_cycles(&box, 1),
	    "nicm at boot: a release row excluded wins over a record");
}

/*
 * The seam: the real hand-off (mon_scrub_tick, its take, probe and hold
 * children on the fake world) under mon_nicm_tick, the card the fake
 * GPU's functions as a NIC on the network row not measured, from START
 * to OK.  The scratch VM's give is the trunk's: the tree with the
 * probe's proofs names it whole (gpu_tree), then mon_scrub_give under
 * NET_TRUNK_NAME, as monitor_give_whole does.
 */
static struct mon_scrub		*seam_s;
static struct dev_box		*seam_box;
static int			 seam_gives, seam_tree_ok;
static pid_t			 seam_pid;

static pid_t
seam_launch(size_t g, uint8_t kernel[GPU_ROM_SHA])
{
	struct gpu_pick	pick;
	struct gpu_vm	vm;
	char		fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];
	int		c, gr;

	memset(&vm, 0, sizeof(vm));
	vm.gpu = seam_box->fn[seam_box->g[g].fi].addr;
	gpu_tree(seam_box, &vm, &seam_box->g[g].hand_at, &pick);
	seam_tree_ok += pick.path == GPU_VFIO;
	if (pick.path != GPU_VFIO || mon_scrub_give(seam_s, seam_box, g,
	    NET_TRUNK_NAME, 1, &c, &gr, fns, sizeof(fns)) != 0)
		return (-1);
	(void)close(c);
	(void)close(gr);
	seam_gives++;
	memset(kernel, 0xc3, GPU_ROM_SHA);
	seam_pid = 6100 + seam_gives;
	return (seam_pid);
}

static void
seam_kill(pid_t pid)
{
	nicm_killed = pid;
}

static const struct mon_nicm_ops	seam_ops = {
	.now = fk_now,
	.launch = seam_launch,
	.kill = seam_kill,
	.say = fk_say,
	.record = nicm_record,
	.box = nicm_box_id,
};

/* What the gate before each take reads, passing: the group's own. */
static void
seam_gate_world(void)
{
	char	p[PATH_MAX], t[PATH_MAX];
	int	i;

	for (i = 0; i < 2; i++) {
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/"
		    "iommu_group", sysr, hfn[i].addr);
		(void)snprintf(t, sizeof(t), "../../../../kernel/iommu_groups/"
		    "%d", GROUP);
		(void)symlink(t, p);
	}
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/type", GROUP);
	(void)mkfile(sysr, t, "DMA\n");
	(void)snprintf(t, sizeof(t), "kernel/iommu_groups/%d/reserved_regions",
	    GROUP);
	(void)mkfile(sysr, t, "0x00000000fee00000 0x00000000feefffff msi\n");
	(void)mkfile(sysr, "kernel/irq/24/chip_name", "IR-PCI-MSI\n");
	(void)mkfile(sysr, "class/iommu/dmar0/x", "");
}

/* The cycle stepped as the loop steps it, till the card comes to rest. */
static void
seam_drive(struct mon_scrub *s, struct mon_nicm *m)
{
	struct pollfd	pfd;
	int		i, rc;

	for (i = 0; i < 4000; i++) {
		pfd.fd = mon_scrub_ch(s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 5);
		reap(s);
		(void)mon_scrub_tick(s, seam_box, pfd.fd >= 0 &&
		    pfd.revents != 0);
		(void)mon_nicm_tick(m, seam_box);
		if (s->phase == MON_SCRUB_IDLE && s->child == -1 &&
		    (seam_box->g[0].hand == GPU_HAND_READY ||
		    seam_box->g[0].hand == GPU_HAND_HELD ||
		    seam_box->g[0].hand == GPU_HAND_CHECK) &&
		    mon_scrub_pick(seam_box) == -1)
			break;
		if (rc == 0 && s->child == -1)
			clk += 500;
	}
	reap(s);
}

/*
 * The trunk's start on a ready NIC: at rest, F5's uplink it before the
 * trunk runs; gpu_name names it, given whole under the trunk's name, as
 * monitor_trunk_nics does; F5's uplink it after.  Whether all held.
 */
static int
seam_trunk(struct dev_box *box, struct mon_scrub *s)
{
	uint8_t	k[GPU_ROM_SHA];
	int	g, ok, gives = seam_gives;

	ok = box->g[0].hand == GPU_HAND_READY && mon_scrub_cycles(box, 0) &&
	    mon_scrub_settled(box, GPU_ROLE_NET) &&
	    mon_scrub_net_uplink(box, -1, -1, &g, NULL) ==
	    HELPER_NET_UPLINK_HELD &&
	    g == 0 && mon_scrub_uplink(box, &g, NULL) == HELPER_NET_UPLINK_NOT;
	ok = ok && gpu_name(box, GPU_ROLE_NET) == 0 &&
	    seam_launch(0, k) != -1 && seam_gives == gives + 1;
	return (ok && box->g[0].hand == GPU_HAND_IN_USE &&
	    strcmp(box->g[0].user, NET_TRUNK_NAME) == 0 &&
	    mon_scrub_net_uplink(box, 0, -1, &g, NULL) ==
	    HELPER_NET_UPLINK_HELD &&
	    g == 0 && mon_scrub_net_uplink(box, -1, -1, &g, NULL) ==
	    HELPER_NET_UPLINK_NOT && s->phase == MON_SCRUB_IDLE);
}

static void
test_nicm_seam(void)
{
	struct mon_scrub	 s;
	struct mon_nicm		 m;
	struct pollfd		 pfd;
	struct gpu_rom_id	 id;
	uint8_t			 bx[GPU_ROM_SHA];
	size_t			 r;
	int			 i, rc, held_used = 0, takes, ok, why, g;
	int			 ready_seen = 0, ready_up = 0;

	printf("a NIC measured on its box, through the hand-off:\n");
	faults_off();
	world();
	hand_box();
	/* The NIC's functions back on pci-stub, as the hold left them. */
	for (i = 0; i < 2; i++) {
		char	p[PATH_MAX], t[PATH_MAX];

		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/driver",
		    sysr, hfn[i].addr);
		(void)unlink(p);
		(void)symlink("../../../../bus/pci/drivers/pci-stub", p);
		(void)snprintf(t, sizeof(t), "bus/pci/devices/%s/"
		    "driver_override", hfn[i].addr);
		(void)mkfile(sysr, t, "pci-stub\n");
	}
	(void)close(hbox.g[0].ready[0]);
	(void)close(hbox.g[0].ready[1]);
	hbox.g[0].ready[0] = hbox.g[0].ready[1] = -1;
	seam_gate_world();
	/* The boot's facts: remapping live, its group the two functions. */
	hbox.irq_remap = 1;
	(void)strlcpy(hbox.g[0].facts.mem[0], GPU0,
	    sizeof(hbox.g[0].facts.mem[0]));
	(void)strlcpy(hbox.g[0].facts.mem[1], AUD0,
	    sizeof(hbox.g[0].facts.mem[1]));
	hbox.g[0].facts.nmem = 2;
	hbox.g[0].facts.nbr = 0;	/* the fake tree's path: no bridge */
	hfn[0].cls = 0x020000;
	hfn[1].cls = 0x020000;
	hbox.g[0].where = GPU_NET;
	hbox.g[0].hand = GPU_HAND_CHECK;
	for (r = 0; r < gpu_nrows && (gpu_rows[r].where != GPU_NET ||
	    gpu_rows[r].state != GPU_UNMEASURED); r++)
		;
	hbox.g[0].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[r];
	mon_scrub_init(&s, &fk_ops, sysr, devr);
	mon_nicm_init(&m, &seam_ops);
	seam_s = &s;
	seam_box = &hbox;
	seam_gives = seam_tree_ok = 0;
	nicm_killed = -1;
	nalert = nline = 0;
	check(mon_scrub_pick(&hbox) == -1 &&
	    mon_nicm_start(&m, &hbox, GPU0) == HELPER_NICM_OK &&
	    mon_scrub_pick(&hbox) == 0, "seam: not measured, never taken; "
	    "started, the cycle's");
	for (i = 0; i < 4000 && m.step != HELPER_NICM_STEP_OK &&
	    m.step != HELPER_NICM_STEP_FAILED; i++) {
		pfd.fd = mon_scrub_ch(&s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 5);
		reap(&s);
		(void)mon_scrub_tick(&s, &hbox, pfd.fd >= 0 &&
		    pfd.revents != 0);
		/* Ready for its scratch VM: never F5's uplink. */
		if (mon_nicm_busy(&m) && hbox.g[0].hand == GPU_HAND_READY) {
			ready_seen++;
			if (mon_scrub_net_uplink(&hbox, -1, m.g, &g, NULL) ==
			    HELPER_NET_UPLINK_HELD ||
			    mon_scrub_net_uplink(&hbox, -1, -1, &g, NULL) !=
			    HELPER_NET_UPLINK_HELD)
				ready_up++;
		}
		(void)mon_nicm_tick(&m, &hbox);
		if (hbox.g[0].hand == GPU_HAND_HELD &&
		    hbox.g[0].hand_why == GPU_HELD_USED)
			held_used = 1;
		/* The scratch VM killed: its end, as the loop reaps it. */
		if (nicm_killed != -1 && nicm_killed == m.pid) {
			(void)mon_nicm_reaped(&m, &hbox, nicm_killed, SIGKILL);
			nicm_killed = -1;
		}
		if (rc == 0 && s.child == -1)
			clk += 500;
	}
	reap(&s);
	takes = 0;
	for (r = 0; r < nline; r++)
		takes += strstr(lines[r], "taken: ") != NULL;
	check(m.step == HELPER_NICM_STEP_OK && seam_gives == 2 &&
	    seam_tree_ok == 2 && !held_used && takes >= 2 &&
	    hbox.g[0].hand == GPU_HAND_HELD &&
	    hbox.g[0].hand_why == GPU_HELD_MEASURED &&
	    !dev_box_is_here(&hbox, 0) && strcmp(drv_of(GPU0), "") == 0,
	    "seam: held, given under the trunk's name, reset, taken again "
	    "(never held as used), given again, back on pci-stub: OK");
	check(ready_seen > 0 && ready_up == 0, "seam: ready for a scratch "
	    "VM while measured: never F5's uplink");
	check(mon_nicm_approve(&m, &hbox, GPU0, PCI_VENDOR_NVIDIA, 0x28b8,
	    1794355200) == HELPER_NICM_OK && mon_scrub_pick(&hbox) == 0 &&
	    dev_box_is_here(&hbox, 0) && !mon_nicm_busy(&m),
	    "seam: approved: its row the here row, to check, not busy");
	/*
	 * No reboot: the cycle takes it to ready; the next trunk takes it
	 * (monitor_trunk_nics: gpu_name, then the give under its name).
	 */
	seam_drive(&s, &m);
	check(seam_trunk(&hbox, &s), "seam: approved, the cycle makes it "
	    "ready; F5's uplink it; the trunk takes it whole: in use");

	/* The next boot: its record applied at the monitor's start. */
	mon_scrub_end(&hbox, 0, GPU_HELD_NONE, 0, 0);
	(void)dev_box_here(&hbox, 0, 0);
	seam_drive(&s, &m);
	ok = hbox.g[0].hand == GPU_HAND_CHECK && !mon_scrub_cycles(&hbox, 0) &&
	    mon_scrub_net_uplink(&hbox, -1, -1, &i, NULL) ==
	    HELPER_NET_UPLINK_UNMEASURED;
	id = nicm_rec.id;
	memset(bx, 0x5e, sizeof(bx));
	ok = ok && mon_nicm_apply(&hbox, 0, &id, 0, &nicm_rec, nicm_rec.kernel,
	    bx, &why) == 1 && mon_scrub_pick(&hbox) == 0;
	seam_drive(&s, &m);
	check(ok && seam_trunk(&hbox, &s), "seam: the next boot: its record "
	    "applied, the cycle makes it ready, the trunk takes it whole");
	faults_off();
	(void)nftw(root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	root[0] = '\0';
}

int
main(void)
{
	tally_plan(223);
	printf("the monitor's GPU hand-off:\n");
	test_routine();
	test_probe();
	test_pick();
	test_hand();
	test_f9();
	test_sleep_why();
	test_sleep_wake();
	test_nicm();
	test_nicm_seam();
	return (tally_done());
}
