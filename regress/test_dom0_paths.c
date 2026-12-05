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
 * The dom0's two path rules for what a world's config and its sessions
 * name, positive and negative:
 *   - dom0_fstab_next (lib/libsession/dom0_fstab.c): a disk mounts only at
 *     /swmdata or /srv/<name>; every other line is skipped, the options
 *     map to their flags, noexec forced whatever they say (the dom0 runs
 *     nothing from a world's disk), comments and short lines are skipped;
 *   - session_image_label_valid (session.h): an image's label, the id the
 *     monitor keys it by and the installer makes it by;
 *   - dom0_fstab_resolve (root, loop devices): a LABEL= line resolves to
 *     the one disk with its label, and to none when two carry it (each
 *     named on a line of its own, out not written); beside the one, none
 *     of these is counted: a disk of the other kind with the label (XFS
 *     for a crypt line, LUKS2 for a plain one), a label one byte longer,
 *     a LUKS1 header with the label where LUKS2 keeps it;
 *   - dom0_fstab_resolve with the boot partition (root, loop devices with
 *     GPT partitions, boot_legs): the /swmdata line takes the swmdata of
 *     the boot disk and names another disk's as not taken, waits for a
 *     boot disk not there yet, and refuses (after the wait) when the boot
 *     disk has none, never taking another's; a /srv line takes any disk;
 *     two partitions with the boot GUID: none.  dom0_boot_part (in a
 *     chroot) takes the stub's text and refuses any other;
 *   - dom0_label_dev (root, loop devices), a FAT32 volume label (the
 *     installer's ESP, which swmtool update-boot finds by it): the one disk
 *     with it, its padding spaces not part of it; none counted of a label
 *     one byte longer, an XFS disk with the label, a FAT32 sector with no
 *     0x55aa; two: none (-2), each named;
 *   - dom0_fstab_mount_one (root): a line that does not say noexec is
 *     mounted noexec all the same, and a program on it cannot be exec'd.
 *     In a child, in a mount namespace of its own, chrooted into a scratch
 *     tmpfs, so the /srv it makes is not the host's.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/session.h"
#include "tally.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


/*
 * Root, loop devices: a disk labelled for a LABEL= line, one resolves to
 * it, two resolve to none and are named (dom0_fstab_resolve,
 * dom0_label_dev).  The label is this run's own, so no disk of the host
 * can answer it.  A loop image carries only what dom0_label_dev reads: the
 * magic, LUKS's version, or FAT32's type and 0x55aa, and the label.
 */
#define LOOPS	3

static char	loop_img[LOOPS][64], loop_dev[LOOPS][64];

/* The headers hdr_make lays: XFS, LUKS of that version, or FAT32. */
#define HDR_XFS		0
#define HDR_LUKS1	1
#define HDR_LUKS2	2
#define HDR_VFAT	3
#define HDR_VFAT_NOSIG	4
#define HDR_VFAT_NOTYPE	5

/*
 * A header labelled lab into hdr: HDR_XFS, or HDR_LUKS1 or HDR_LUKS2, its
 * version big-endian at 6 and lab at 24 (the LUKS2 label; in LUKS1 that
 * is inside its cipher name), or HDR_VFAT, a FAT32 boot sector: its type
 * at 82, lab at 71 padded with spaces to 11, 0x55 0xaa at 510
 * (HDR_VFAT_NOSIG: no 0x55 0xaa, HDR_VFAT_NOTYPE: no type).  0, or -1.
 */
static int
hdr_make(unsigned char hdr[512], int kind, const char *lab)
{
	memset(hdr, 0, 512);
	if (kind >= HDR_VFAT) {
		if (strlen(lab) > 11)
			return (-1);
		if (kind != HDR_VFAT_NOTYPE)
			memcpy(hdr + 82, "FAT32   ", 8);
		memset(hdr + 71, ' ', 11);
		memcpy(hdr + 71, lab, strlen(lab));
		if (kind != HDR_VFAT_NOSIG) {
			hdr[510] = 0x55;
			hdr[511] = 0xaa;
		}
	} else if (kind != HDR_XFS) {
		memcpy(hdr, "LUKS\xba\xbe", 6);
		hdr[7] = kind;
		memcpy(hdr + 24, lab, strlen(lab));
	} else {
		memcpy(hdr, "XFSB", 4);
		memcpy(hdr + 108, lab, strlen(lab));	/* XFS label */
	}
	return (0);
}

/* loop_img[i] on a loop, its partitions scanned when parts: loop_dev[i]. */
static int
loop_attach(int i, int parts)
{
	char	cmd[256];
	FILE	*p;

	(void)snprintf(cmd, sizeof(cmd), "losetup -f --show %s'%s'",
	    parts ? "-P " : "", loop_img[i]);
	if ((p = popen(cmd, "r")) == NULL)
		return (-1);
	if (fgets(loop_dev[i], sizeof(loop_dev[i]), p) == NULL) {
		(void)pclose(p);
		return (-1);
	}
	loop_dev[i][strcspn(loop_dev[i], "\n")] = '\0';
	return (pclose(p) == 0 ? 0 : -1);
}

/* A 1 MiB image with a header labelled lab (hdr_make), on a loop. */
static int
loop_up(int i, int kind, const char *lab)
{
	unsigned char	hdr[512];
	int		fd;

	(void)snprintf(loop_img[i], sizeof(loop_img[i]), "/tmp/lbl%d.XXXXXX",
	    i);
	if (hdr_make(hdr, kind, lab) != 0 ||
	    (fd = mkstemp(loop_img[i])) < 0 ||
	    write(fd, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr) ||
	    ftruncate(fd, 1 << 20) != 0 || close(fd) != 0)
		return (-1);
	return (loop_attach(i, 0));
}

/*
 * An installed disk's shape, on a loop with its partitions: a 4 MiB GPT
 * image, partition 1 an ESP whose unique GUID is esp, partition 2 at
 * 2 MiB with a header labelled lab (hdr_make).  Its partitions are
 * <loop_dev[i]>p1 and p2, once the kernel has made their nodes.
 */
#define GPT_P2_OFF	(2 << 20)

static int
gpt_up(int i, const char *esp, int kind, const char *lab)
{
	unsigned char	hdr[512];
	char		cmd[256], node[80];
	FILE		*p;
	int		fd, n;

	(void)snprintf(loop_img[i], sizeof(loop_img[i]), "/tmp/gpt%d.XXXXXX",
	    i);
	if (hdr_make(hdr, kind, lab) != 0 ||
	    (fd = mkstemp(loop_img[i])) < 0 || ftruncate(fd, 4 << 20) != 0 ||
	    close(fd) != 0)
		return (-1);
	(void)snprintf(cmd, sizeof(cmd), "sfdisk -q '%s' > /dev/null",
	    loop_img[i]);
	if ((p = popen(cmd, "w")) == NULL)
		return (-1);
	fprintf(p, "label: gpt\n"
	    "start=2048, size=2048, "
	    "type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, uuid=%s\n"
	    "start=4096, size=2048, "
	    "type=0FC63DAF-8483-4772-8E79-3D69D8477DE4\n", esp);
	if (pclose(p) != 0 || (fd = open(loop_img[i], O_WRONLY)) < 0)
		return (-1);
	n = pwrite(fd, hdr, sizeof(hdr), GPT_P2_OFF) == (ssize_t)sizeof(hdr);
	if (close(fd) != 0 || !n || loop_attach(i, 1) != 0)
		return (-1);
	(void)snprintf(node, sizeof(node), "%sp2", loop_dev[i]);
	for (n = 0; access(node, F_OK) != 0 && n < 50; n++)
		(void)usleep(100000);
	return (access(node, F_OK));
}

static void
loop_down(int i)
{
	char	cmd[sizeof(loop_dev[0]) + sizeof("losetup -d ''")];

	if (loop_dev[i][0] != '\0') {
		(void)snprintf(cmd, sizeof(cmd), "losetup -d '%.*s'",
		    (int)sizeof(loop_dev[0]) - 1, loop_dev[i]);
		if (system(cmd) != 0)
			warnx("losetup -d %s", loop_dev[i]);
		loop_dev[i][0] = '\0';
	}
	if (loop_img[i][0] != '\0') {
		(void)unlink(loop_img[i]);
		loop_img[i][0] = '\0';
	}
}

/* At exit, whatever failed: no loop or image of this run is left. */
static void
loops_down(void)
{
	int	i;

	for (i = 0; i < LOOPS; i++)
		loop_down(i);
}

/*
 * Resolve LABEL=lab, a line for mnt, with the boot partition boot (or
 * NULL), into out; what it said on stderr into said.
 */
static int
resolve_said(const char *lab, int crypt, const char *boot, const char *mnt,
    char *out, size_t outlen, char *said, size_t saidlen)
{
	struct dom0_fstab_ent	 e;
	char			 path[] = "/tmp/said.XXXXXX";
	ssize_t			 n;
	int			 fd, keep, rc;

	memset(&e, 0, sizeof(e));
	(void)snprintf(e.dev, sizeof(e.dev), "LABEL=%s", lab);
	(void)snprintf(e.mnt, sizeof(e.mnt), "%s", mnt);
	e.crypt = crypt;
	if ((fd = mkstemp(path)) < 0 || (keep = dup(2)) < 0)
		err(1, "resolve_said");
	(void)unlink(path);
	fflush(stderr);
	if (dup2(fd, 2) < 0)
		err(1, "dup2");
	rc = dom0_fstab_resolve(&e, boot, out, outlen);
	fflush(stderr);
	if (dup2(keep, 2) < 0)
		err(1, "dup2");
	(void)close(keep);
	n = pread(fd, said, saidlen - 1, 0);
	said[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	return (rc);
}

/* What out holds while dom0_fstab_resolve has not written it. */
#define UNWRITTEN	"unwritten"

/* Does LABEL=lab (crypt or plain) resolve to dev, and only it?  Said. */
static int
resolves_to(const char *lab, int crypt, const char *dev)
{
	char	out[300], said[1024];
	int	rc;

	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	rc = resolve_said(lab, crypt, NULL, "/swmdata", out, sizeof(out), said,
	    sizeof(said));
	if (rc == 0 && strcmp(out, dev) == 0)
		return (1);
	printf("    want %s: rc %d, out %s, said: %s\n", dev, rc, out, said);
	return (0);
}

/* This run's label: no disk of the host answers it, and it fits XFS's. */
static void
run_label(char *lab, size_t len)
{
	(void)snprintf(lab, len, "swt%ld", (long)getpid());
}

/*
 * One disk of the line's kind with the label: resolved to it, and a label
 * one byte longer beside it is not counted.  Two: none, at once, out not
 * written, each named on a line of its own.
 */
static void
label_legs(int crypt)
{
	const char	*kind = crypt ? "LUKS2" : "XFS";
	char		 lab[32], labx[40], out[300], said[1024];
	char		 want[2][200], what[128];
	time_t		 t0;
	int		 hdr = crypt ? HDR_LUKS2 : HDR_XFS, rc;

	run_label(lab, sizeof(lab));
	(void)snprintf(labx, sizeof(labx), "%sx", lab);
	if (loop_up(0, hdr, lab) != 0)
		errx(1, "loop_up");
	(void)snprintf(what, sizeof(what), "one disk with the %s label: "
	    "resolved to it", kind);
	tally_check(resolves_to(lab, crypt, loop_dev[0]), "%s", what);
	if (loop_up(1, hdr, labx) != 0)
		errx(1, "loop_up");
	(void)snprintf(what, sizeof(what), "%s: a label one byte longer, not "
	    "counted", kind);
	tally_check(resolves_to(lab, crypt, loop_dev[0]), "%s", what);
	loop_down(1);
	if (loop_up(1, hdr, lab) != 0)
		errx(1, "loop_up");
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	t0 = time(NULL);
	rc = resolve_said(lab, crypt, NULL, "/swmdata", out, sizeof(out), said,
	    sizeof(said));
	(void)snprintf(what, sizeof(what), "two disks with the %s label: "
	    "none, at once, -2 (not -1, no disk), out not written", kind);
	tally_check(rc == -2 && strcmp(out, UNWRITTEN) == 0 &&
	    time(NULL) - t0 < 5,
	    "%s", what);
	/* The dom0's lines, as its alert's log hint names them. */
	(void)snprintf(want[0], sizeof(want[0]),
	    "dom0 init: labelled '%s': %s\n", lab, loop_dev[0]);
	(void)snprintf(want[1], sizeof(want[1]),
	    "dom0 init: labelled '%s': %s\n", lab, loop_dev[1]);
	(void)snprintf(what, sizeof(what), "two %s: each named, on a line of "
	    "its own", kind);
	tally_check(strstr(said, want[0]) != NULL && strstr(said,
	    want[1]) != NULL &&
	    strstr(said, "dom0 init: 2 disks") != NULL, "%s", what);
	if (rc != -2 || strstr(said, "2 disks") == NULL)
		printf("    %s said: %s", kind, said);
	loop_down(1);
	loop_down(0);
}

/*
 * A LUKS2 disk and an XFS disk, both with the label: a crypt line resolves
 * to the LUKS2 one, a plain line to the XFS one -- each counts only its
 * own kind (without that, each line would find two).
 */
static void
other_kind_legs(void)
{
	char	lab[32];

	run_label(lab, sizeof(lab));
	if (loop_up(0, HDR_LUKS2, lab) != 0 || loop_up(1, HDR_XFS, lab) != 0)
		errx(1, "loop_up");
	tally_check(resolves_to(lab, 1, loop_dev[0]),
	    "a crypt line: an XFS disk with the label not counted");
	tally_check(resolves_to(lab, 0, loop_dev[1]),
	    "a plain line: a LUKS2 disk with the label not counted");
	loop_down(1);
	loop_down(0);
}

/* dom0_label_dev of a FAT32 label: rc 0 and dev, or said. */
static int
vfat_is(const char *lab, const char *dev, int want)
{
	char	out[300];
	int	rc;

	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	rc = dom0_label_dev("update-boot", lab, DOM0_LABEL_VFAT, NULL, 0,
	    out, sizeof(out));
	if (rc == want && (want != 0 || strcmp(out, dev) == 0) &&
	    (want == 0 || strcmp(out, UNWRITTEN) == 0))
		return (1);
	printf("    want %d %s: rc %d, out %s\n", want, dev != NULL ? dev :
	    "none", rc, out);
	return (0);
}

/*
 * A FAT32 volume label, the ESP's: the one disk with it, its padding not
 * part of it; a label one byte longer, an XFS disk with it (and the FAT32
 * one by a plain line), a sector with no 0x55aa or no type not counted;
 * two: none, each named.
 */
static void
vfat_legs(void)
{
	char	lab[32], labx[40], said[1024], path[] = "/tmp/said.XXXXXX";
	char	want[2][200];
	ssize_t	n;
	int	fd, keep, rc;

	run_label(lab, sizeof(lab));
	(void)snprintf(labx, sizeof(labx), "%sx", lab);
	if (loop_up(0, HDR_VFAT, lab) != 0)
		errx(1, "loop_up");
	tally_check(vfat_is(lab, loop_dev[0], 0),
	    "one FAT32 disk with the label: resolved to it, less its padding");
	if (loop_up(1, HDR_VFAT, labx) != 0)
		errx(1, "loop_up");
	tally_check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: a label one byte longer, not counted");
	loop_down(1);
	if (loop_up(1, HDR_XFS, lab) != 0)
		errx(1, "loop_up");
	tally_check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: an XFS disk with the label, not counted");
	tally_check(resolves_to(lab, 0, loop_dev[1]),
	    "a plain line: a FAT32 disk with the label not counted");
	loop_down(1);
	if (loop_up(1, HDR_VFAT_NOSIG, lab) != 0)
		errx(1, "loop_up");
	tally_check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: a sector with no 0x55aa, not counted");
	loop_down(1);
	if (loop_up(1, HDR_VFAT_NOTYPE, lab) != 0)
		errx(1, "loop_up");
	tally_check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: a sector with no FAT32 type, not counted");
	loop_down(1);
	if (loop_up(1, HDR_VFAT, lab) != 0)
		errx(1, "loop_up");
	if ((fd = mkstemp(path)) < 0 || (keep = dup(2)) < 0)
		err(1, "vfat_legs");
	(void)unlink(path);
	fflush(stderr);
	if (dup2(fd, 2) < 0)
		err(1, "dup2");
	rc = vfat_is(lab, NULL, -2);
	fflush(stderr);
	if (dup2(keep, 2) < 0)
		err(1, "dup2");
	(void)close(keep);
	n = pread(fd, said, sizeof(said) - 1, 0);
	said[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	/* Its caller's lines: who begins them. */
	(void)snprintf(want[0], sizeof(want[0]),
	    "update-boot: labelled '%s': %s\n", lab, loop_dev[0]);
	(void)snprintf(want[1], sizeof(want[1]),
	    "update-boot: labelled '%s': %s\n", lab, loop_dev[1]);
	tally_check(rc && strstr(said, want[0]) != NULL &&
	    strstr(said, want[1]) != NULL &&
	    strstr(said, "update-boot: 2 disks") != NULL,
	    "two FAT32 disks with the label: none, each named");
	loop_down(1);
	loop_down(0);
}

/*
 * The child's half of mount_leg: its answers as bytes on out, '1' when
 * the mount went as it should.  Exit status 2: the scaffolding failed.
 */
static void
mount_child(int out, const char *scratch)
{
	static const char	 line[] = "tmpfs /srv/probe tmpfs rw\n";
	static char *const	 av[] = { (char *)"probe", NULL };
	struct dom0_fstab_ent	 e;
	struct statvfs		 sv;
	FILE			*f;
	char			 r[3];
	int			 fd;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", scratch, "tmpfs", 0, NULL) != 0 ||
	    chroot(scratch) != 0 || chdir("/") != 0)
		_exit(2);
	if ((f = fmemopen((void *)line, sizeof(line) - 1, "r")) == NULL ||
	    dom0_fstab_next(f, &e) != 1)
		_exit(2);
	(void)fclose(f);
	r[0] = dom0_fstab_mount_one(&e, "tmpfs", NULL, "dom0 init") == 0 &&
	    statvfs("/srv/probe", &sv) == 0 && (sv.f_flag & ST_NOEXEC) &&
	    (sv.f_flag & ST_NOSUID) && (sv.f_flag & ST_NODEV) ? '1' : '0';
	/* A program there, mode 0755: noexec refuses it before it loads. */
	if ((fd = open("/srv/probe/prog", O_WRONLY | O_CREAT, 0755)) < 0 ||
	    write(fd, "\177ELF", 4) != 4 || close(fd) != 0 ||
	    chmod("/srv/probe/prog", 0755) != 0)
		_exit(2);
	r[1] = execve("/srv/probe/prog", av, av + 1) == -1 &&
	    errno == EACCES ? '1' : '0';
	(void)write(out, r, 2);
	_exit(0);
}

/* A line with no noexec, mounted the way PID 1 mounts it. */
static void
mount_leg(void)
{
	char	scratch[] = "/tmp/fsmnt.XXXXXX", r[3] = "";
	pid_t	pid;
	int	p[2], st = 0;
	ssize_t	n = 0;

	if (mkdtemp(scratch) == NULL || pipe(p) != 0)
		err(1, "mount_leg");
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		(void)close(p[0]);
		mount_child(p[1], scratch);
	}
	(void)close(p[1]);
	n = read(p[0], r, 2);
	(void)close(p[0]);
	(void)waitpid(pid, &st, 0);
	(void)rmdir(scratch);
	r[n > 0 ? n : 0] = '\0';
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && r[0] == '1',
	    "a /srv line with no noexec mounts nosuid,nodev,noexec");
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && r[1] == '1',
	    "and a program on it cannot be exec'd (EACCES)");
}

/*
 * A LUKS2 disk with the label, and a LUKS1 header (the same magic) with
 * the label's bytes where LUKS2 keeps it: a crypt line resolves to the
 * LUKS2 one, the LUKS1 one not counted.
 */
static void
luks1_leg(void)
{
	char	lab[32];

	run_label(lab, sizeof(lab));
	if (loop_up(0, HDR_LUKS2, lab) != 0 || loop_up(1, HDR_LUKS1, lab) != 0)
		errx(1, "loop_up");
	tally_check(resolves_to(lab, 1, loop_dev[0]),
	    "a LUKS1 header with the label: not counted");
	loop_down(1);
	loop_down(0);
}

/*
 * A partition GUID of this run, n its own, as the stub names the boot
 * partition and the kernel spells it: no partition of the host has it.
 */
static void
run_guid(char *g, size_t len, int n)
{
	(void)snprintf(g, len, "%08lx-5357-4d42-8%03x-%012lx",
	    (unsigned long)getpid() & 0xffffffffUL, n & 0xfff,
	    (unsigned long)time(NULL) & 0xffffffffffffUL);
}

/* Milliseconds since t0. */
static long
ms_since(const struct timespec *t0)
{
	struct timespec	t;

	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	return ((t.tv_sec - t0->tv_sec) * 1000 +
	    (t.tv_nsec - t0->tv_nsec) / 1000000);
}

/*
 * The /swmdata line, the boot disk not there yet: resolved in a child,
 * while the boot disk (gpt_up 0, its ESP g, swmdata labelled lab) comes
 * a second later and another disk's swmdata is there all along.  The
 * child's answer: rc, the milliseconds it took, whether it said it
 * waited, out.  0, or -1 when the child said nothing.
 */
static int
late_boot(const char *lab, const char *g, int *rc, long *ms, int *said_wait,
    char *out, size_t outlen)
{
	const struct timespec	 sec = { 1, 0 };
	struct timespec		 t0;
	char			 buf[512], said[2048];
	ssize_t			 n;
	pid_t			 pid;
	int			 p[2], st;

	if (pipe(p) != 0 || (pid = fork()) < 0)
		err(1, "late_boot");
	if (pid == 0) {
		(void)close(p[0]);
		(void)clock_gettime(CLOCK_MONOTONIC, &t0);
		*rc = resolve_said(lab, 1, g, "/swmdata", out, outlen, said,
		    sizeof(said));
		(void)dprintf(p[1], "%d %ld %d %s\n", *rc, ms_since(&t0),
		    strstr(said, "appeared after") != NULL, out);
		_exit(0);	/* the loops are the parent's (atexit) */
	}
	(void)close(p[1]);
	(void)nanosleep(&sec, NULL);
	if (gpt_up(0, g, HDR_LUKS2, lab) != 0)
		errx(1, "gpt_up");
	n = read(p[0], buf, sizeof(buf) - 1);
	(void)close(p[0]);
	(void)waitpid(pid, &st, 0);
	buf[n > 0 ? n : 0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return (sscanf(buf, "%d %ld %d %299s", rc, ms, said_wait, out) == 4 ?
	    0 : -1);
}

/*
 * The boot disk (dom0_fstab_resolve with boot, the stub's boot
 * partition): installed disks, each a GPT with an ESP and a swmdata (a
 * LUKS2 header with this run's label), on loops with their partitions.
 *   - boot names one disk's ESP: its swmdata, either way round; the
 *     other disk's is named on one line, not this machine's, not taken;
 *   - no boot (an old stub, byol): two swmdata, none, -2, as before;
 *   - a /srv line: the boot disk is not asked, the label is anywhere;
 *   - the boot disk not there yet, another's swmdata there: waited for,
 *     then the boot disk's taken (the stick on metal, a second late);
 *   - the boot disk there with no swmdata, another's there: none, after
 *     the wait, -1: never the other disk's, named once, at the last look;
 *   - two partitions with the boot GUID (a byte copy of the boot disk):
 *     none, -2, at once, each named.
 */
static void
boot_legs(void)
{
	struct timespec	t0;
	char		lab[32], g[2][40], sw[2][80], out[300], said[2048];
	char		line[300], *p;
	long		ms;
	int		rc, waited, ok, i;

	run_label(lab, sizeof(lab));
	for (i = 0; i < 2; i++)
		run_guid(g[i], sizeof(g[i]), i);
	if (gpt_up(0, g[0], HDR_LUKS2, lab) != 0 ||
	    gpt_up(1, g[1], HDR_LUKS2, lab) != 0)
		errx(1, "gpt_up");
	for (i = 0; i < 2; i++)
		(void)snprintf(sw[i], sizeof(sw[i]), "%sp2", loop_dev[i]);
	for (i = 0; i < 2; i++) {
		(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
		rc = resolve_said(lab, 1, g[i], "/swmdata", out, sizeof(out),
		    said, sizeof(said));
		(void)snprintf(line, sizeof(line), "dom0 init: labelled '%s', "
		    "not on the boot disk: %s: not this machine's, not taken\n",
		    lab, sw[!i]);
		tally_check(rc == 0 && strcmp(out, sw[i]) == 0 &&
		    strstr(said, line) != NULL && strstr(said, "2 disks") ==
		    NULL, "%s",
		    i == 0 ? "boot disk known: its swmdata, the other "
		    "disk's named on one line, not taken" : "and the other "
		    "way round");
		if (rc != 0 || strcmp(out, sw[i]) != 0)
			printf("    want %s: rc %d, out %s, said: %s", sw[i],
			    rc, out, said);
	}
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	rc = resolve_said(lab, 1, NULL, "/swmdata", out, sizeof(out), said,
	    sizeof(said));
	tally_check(rc == -2 && strcmp(out, UNWRITTEN) == 0 &&
	    strstr(said, "dom0 init: 2 disks") != NULL,
	    "boot disk unknown: two swmdata, none taken, -2, as before");
	rc = resolve_said(lab, 1, g[0], "/srv/data", out, sizeof(out), said,
	    sizeof(said));
	tally_check(rc == -2 && strcmp(out, UNWRITTEN) == 0,
	    "a /srv line: the boot disk not asked, both counted (-2)");

	/* The boot disk a second late; the other's there all along. */
	loop_down(0);
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	if (late_boot(lab, g[0], &rc, &ms, &waited, out, sizeof(out)) != 0)
		rc = -9;
	(void)snprintf(sw[0], sizeof(sw[0]), "%sp2", loop_dev[0]);
	tally_check(rc == 0 && strcmp(out, sw[0]) == 0 && ms >= 900 && waited,
	    "boot disk not there yet: waited for, then its swmdata taken, "
	    "not the other disk's there all along");
	if (rc != 0 || strcmp(out, sw[0]) != 0 || ms < 900 || !waited)
		printf("    want %s: rc %d, out %s, %ldms, said the wait %d\n",
		    sw[0], rc, out, ms, waited);

	/* The boot disk with no swmdata: an XFS with the label instead. */
	loop_down(0);
	if (gpt_up(0, g[0], HDR_XFS, lab) != 0)
		errx(1, "gpt_up");
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = resolve_said(lab, 1, g[0], "/swmdata", out, sizeof(out), said,
	    sizeof(said));
	ms = ms_since(&t0);
	(void)snprintf(line, sizeof(line), "dom0 init: no LUKS2 disk labelled "
	    "'%s' for /swmdata on the disk of the boot partition %s after ",
	    lab, g[0]);
	tally_check(rc == -1 && strcmp(out, UNWRITTEN) == 0 && ms >= 14000 &&
	    strstr(said, line) != NULL,
	    "boot disk with no swmdata, another's there: none after the "
	    "wait (-1), never the other disk's");
	if (rc != -1 || strstr(said, line) == NULL)
		printf("    rc %d, out %s, %ldms, said: %s", rc, out, ms, said);
	(void)snprintf(line, sizeof(line), "dom0 init: labelled '%s', not on "
	    "the boot disk: %s: not this machine's, not taken\n", lab, sw[1]);
	tally_check((p = strstr(said, line)) != NULL && strstr(p + 1,
	    line) == NULL,
	    "and the other disk's named on one line, at the last look");
	tally_check(resolves_to(lab, 1, sw[1]) == 1 &&
	    resolve_said(lab, 1, g[0], "/srv/data", out, sizeof(out), said,
	    sizeof(said)) == 0 && strcmp(out, sw[1]) == 0,
	    "and a /srv line takes that other disk's: any disk");

	/* A byte copy of the boot disk: two partitions with its GUID. */
	loop_down(0);
	if (gpt_up(0, g[0], HDR_LUKS2, lab) != 0 ||
	    gpt_up(2, g[0], HDR_LUKS2, lab) != 0)
		errx(1, "gpt_up");
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = resolve_said(lab, 1, g[0], "/swmdata", out, sizeof(out), said,
	    sizeof(said));
	(void)snprintf(line, sizeof(line), "dom0 init: the boot partition "
	    "%s: %s\n", g[0], loop_dev[2]);
	ms = ms_since(&t0);
	ok = rc == -2 && strcmp(out, UNWRITTEN) == 0 && ms < 5000 &&
	    strstr(said, line) != NULL &&
	    strstr(said, "dom0 init: 2 disks carry the boot partition") != NULL;
	tally_check(ok, "two partitions with the boot GUID (a byte copy): "
	    "none, -2, at once, each named");
	if (!ok)
		printf("    rc %d, out %s, said: %s", rc, out, said);
	loop_down(2);
	loop_down(1);
	loop_down(0);
}

/*
 * The child's half of boot_part_leg, chrooted into a scratch tmpfs: its
 * answers as bytes on out, '1' each that went as it should.  Exit status
 * 2: the scaffolding failed.
 */
static void
boot_part_child(int out, const char *scratch)
{
	static const char *const	 bad[] = {
		"5c848bca-f860-491a-879b-e2f59bd86e8\n",	/* short */
		"5c848bca-f860-491a-879b-e2f59bd86e8f0\n",	/* long */
		"5c848bcaf-860-491a-879b-e2f59bd86e8f\n",	/* dash moved */
		"5c848bca-f860-491a-879b-e2f59bd86e8g\n",	/* not hex */
		"\n"
	};
	char				 got[DOM0_BOOT_PART_LEN + 8], r[8];
	size_t				 i;
	int				 fd, ok;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", scratch, "tmpfs", 0, NULL) != 0 ||
	    chroot(scratch) != 0 || chdir("/") != 0 ||
	    mkdir("/etc", 0755) != 0 || mkdir("/etc/scrotwmos", 0755) != 0)
		_exit(2);
	r[0] = dom0_boot_part(got, sizeof(got)) == -1 ? '1' : '0';
	if ((fd = open(DOM0_BOOT_PART_PATH, O_WRONLY | O_CREAT | O_TRUNC,
	    0644)) < 0 || write(fd, "5C848BCA-F860-491A-879B-E2F59BD86E8F\n",
	    37) != 37 || close(fd) != 0)
		_exit(2);
	r[1] = dom0_boot_part(got, sizeof(got)) == 0 &&
	    strcmp(got, "5C848BCA-F860-491A-879B-E2F59BD86E8F") == 0 ? '1' :
	    '0';
	r[2] = dom0_boot_part(got, DOM0_BOOT_PART_LEN - 1) == -1 ? '1' : '0';
	for (i = 0, ok = 1; i < sizeof(bad) / sizeof(bad[0]); i++) {
		if ((fd = open(DOM0_BOOT_PART_PATH, O_WRONLY | O_TRUNC)) < 0 ||
		    write(fd, bad[i], strlen(bad[i])) !=
		    (ssize_t)strlen(bad[i]) || close(fd) != 0)
			_exit(2);
		if (dom0_boot_part(got, sizeof(got)) != -1)
			ok = 0;
	}
	r[3] = ok ? '1' : '0';
	(void)write(out, r, 4);
	_exit(0);
}

/*
 * dom0_boot_part reads the partition the stub named: none when there is
 * no file; a GUID's text, either case, taken; a short out refused; one
 * short, long, its dash moved, not hex, or empty: none, said.
 */
static void
boot_part_leg(void)
{
	char	scratch[] = "/tmp/bootpart.XXXXXX", r[5] = "";
	pid_t	pid;
	int	p[2], st = 0, ok;
	ssize_t	n = 0;

	if (mkdtemp(scratch) == NULL || pipe(p) != 0)
		err(1, "boot_part_leg");
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		(void)close(p[0]);
		boot_part_child(p[1], scratch);
	}
	(void)close(p[1]);
	n = read(p[0], r, 4);
	(void)close(p[0]);
	(void)waitpid(pid, &st, 0);
	(void)rmdir(scratch);
	r[n > 0 ? n : 0] = '\0';
	ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	tally_check(ok && r[0] == '1', "boot partition: no file, none");
	tally_check(ok && r[1] == '1',
	    "boot partition: the stub's GUID text, taken");
	tally_check(ok && r[2] == '1', "boot partition: a short out, refused");
	tally_check(ok && r[3] == '1',
	    "boot partition: short, long, a dash moved, "
	    "not hex, empty: none");
}

int
main(void)
{
	struct dom0_fstab_ent	 e;
	char			 path[] = "/tmp/fstab.XXXXXX";
	char			 label[SESSION_IMAGE_LABEL_MAX + 2];
	FILE			*f;
	int			 fd, n = 0, got_swm = 0, got_srv = 0, got_dot = 0;
	int			 got_ind = 0, got_crlf = 0, got_words = 0;
	int			 bad = 0, refused = 0, rc;

	tally_unplanned();
	printf("dom0 path rules (fstab mount points, image labels):\n");
	if ((fd = mkstemp(path)) < 0 || (f = fdopen(fd, "w+")) == NULL) {
		perror("mkstemp");
		return (1);
	}
	fputs("# a comment\n"
	    "\n"
	    " \t \n"
	    "\t# an indented comment\n"
	    "\r\n"
	    "\t /dev/vdo /srv/indented xfs rw\n"
	    "/dev/vdp /srv/crlf xfs\r\n"
	    "LABEL=swmdata /swmdata xfs rw,noexec,crypt\n"
	    "/dev/vdb /srv/session-root xfs ro\n"
	    "/dev/vdl /srv/a.b_c-d xfs rw\n"
	    "/dev/vdq /srv/words xfs errors=remount-ro,nocrypt\n"
	    "/dev/vdm /srv/. xfs rw\n"
	    "/dev/vdn /srv/ xfs rw\n"
	    "/dev/vdc /etc xfs rw\n"
	    "/dev/vdd /srv xfs rw\n"
	    "/dev/vde /srv/.. xfs rw\n"
	    "/dev/vdf /srv/a/b xfs rw\n"
	    "/dev/vdg /usr/lib xfs rw\n"
	    "/dev/vdh /swmdata2 xfs rw\n"
	    "/dev/vdi relative xfs rw\n"
	    "/dev/vdj /srv/work\n"
	    "/dev/vdk /srv/w\x1b[m xfs rw\n", f);
	rewind(f);
	while ((rc = dom0_fstab_next(f, &e)) != 0) {
		if (rc < 0) {
			refused++;
			continue;
		}
		n++;
		if (strcmp(e.mnt, "/swmdata") == 0 && e.crypt &&
		    (e.flags & MS_NOEXEC) && !(e.flags & MS_RDONLY) &&
		    (e.flags & (MS_NOSUID | MS_NODEV | MS_NOATIME)) ==
		    (MS_NOSUID | MS_NODEV | MS_NOATIME))
			got_swm = 1;
		else if (strcmp(e.mnt, "/srv/session-root") == 0 &&
		    (e.flags & MS_RDONLY) && (e.flags & MS_NOEXEC) &&
		    !e.crypt)
			got_srv = 1;
		else if (strcmp(e.mnt, "/srv/a.b_c-d") == 0 &&
		    (e.flags & MS_NOEXEC) && !(e.flags & MS_RDONLY))
			got_dot = 1;
		else if (strcmp(e.mnt, "/srv/indented") == 0 &&
		    strcmp(e.dev, "/dev/vdo") == 0 && !(e.flags & MS_RDONLY))
			got_ind = 1;
		else if (strcmp(e.mnt, "/srv/crlf") == 0 &&
		    strcmp(e.fs, "xfs") == 0)
			got_crlf = 1;
		else if (strcmp(e.mnt, "/srv/words") == 0 &&
		    !(e.flags & MS_RDONLY) && !e.crypt)
			got_words = 1;
		else
			bad = 1;
	}
	(void)fclose(f);
	(void)unlink(path);
	tally_check(got_swm,
	    "/swmdata is mounted, crypt and noexec, nosuid+nodev, "
	    "noatime");
	tally_check(got_srv, "/srv/<name> is mounted, read-only as asked, and "
	    "noexec though the line does not say it");
	tally_check(got_dot, "/srv/<name> takes '.', '_' and '-' in the name; "
	    "rw, and noexec all the same");
	tally_check(got_ind && got_crlf, "an indented line and a CRLF one are "
	    "taken, each field whole");
	tally_check(got_words, "an option is a whole word: errors=remount-ro "
	    "is not ro, nocrypt is not crypt");
	tally_check(n == 6 && !bad && refused == 11,
	    "every other mount point (/srv "
	    "itself, /srv/., /srv/.., a path, /etc...) and a short line is "
	    "refused, and counted: 11");

	tally_check(session_image_label_valid("ab.a") &&
	    session_image_label_valid("world/ab.home") &&
	    session_image_label_valid(".x/y"),
	    "labels: a name, a path, a dotted part");
	memset(label, 'l', SESSION_IMAGE_LABEL_MAX);
	label[SESSION_IMAGE_LABEL_MAX] = '\0';
	tally_check(session_image_label_valid(label),
	    "labels: SESSION_IMAGE_LABEL_MAX bytes");
	label[SESSION_IMAGE_LABEL_MAX] = 'l';
	label[SESSION_IMAGE_LABEL_MAX + 1] = '\0';
	tally_check(!session_image_label_valid(label), "labels: one byte more");
	tally_check(!session_image_label_valid(NULL) &&
	    !session_image_label_valid("") &&
	    !session_image_label_valid("/abs") &&
	    !session_image_label_valid("a/") &&
	    !session_image_label_valid("a//b") &&
	    !session_image_label_valid(".") &&
	    !session_image_label_valid("..") &&
	    !session_image_label_valid("a/./b") &&
	    !session_image_label_valid("a/../b"),
	    "labels: empty, absolute, an empty, '.' or '..' part");
	tally_check(!session_image_label_valid("a b") &&
	    !session_image_label_valid("a\nb") &&
	    !session_image_label_valid("a\x1b[m") &&
	    !session_image_label_valid("caf\xc3\xa9"),
	    "labels: a space, a newline, an escape, a high byte");

	/* --- LABEL= lines (root, loop devices) --- */
	if (geteuid() != 0) {
		tally_skip_note(1, "the label legs need root (loop devices)");
	} else {
		if (atexit(loops_down) != 0)
			errx(1, "atexit");
		label_legs(1);
		label_legs(0);
		other_kind_legs();
		luks1_leg();
		boot_legs();
		boot_part_leg();
		vfat_legs();
		mount_leg();
	}

	return (tally_done());
}
