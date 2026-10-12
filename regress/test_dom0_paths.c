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

static int	failures, tests, skipped;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

/*
 * Root, loop devices: a disk labelled for a LABEL= line, one resolves to
 * it, two resolve to none and are named (dom0_fstab_resolve,
 * dom0_label_dev).  The label is this run's own, so no disk of the host
 * can answer it.  A loop image carries only what dom0_label_dev reads: the
 * magic, LUKS's version, or FAT32's type and 0x55aa, and the label.
 */
#define LOOPS	2

static char	loop_img[LOOPS][64], loop_dev[LOOPS][64];

/* The headers loop_up writes: XFS, LUKS of that version, or FAT32. */
#define HDR_XFS		0
#define HDR_LUKS1	1
#define HDR_LUKS2	2
#define HDR_VFAT	3
#define HDR_VFAT_NOSIG	4
#define HDR_VFAT_NOTYPE	5

/*
 * A 1 MiB image with a header labelled lab, on a loop: HDR_XFS, or
 * HDR_LUKS1 or HDR_LUKS2, its version big-endian at 6 and lab at 24 (the
 * LUKS2 label; in LUKS1 that is inside its cipher name), or HDR_VFAT, a
 * FAT32 boot sector: its type at 82, lab at 71 padded with spaces to 11,
 * 0x55 0xaa at 510 (HDR_VFAT_NOSIG: no 0x55 0xaa, HDR_VFAT_NOTYPE: no
 * type).
 */
static int
loop_up(int i, int kind, const char *lab)
{
	unsigned char	hdr[512];
	char		cmd[256];
	FILE		*p;
	int		fd;

	memset(hdr, 0, sizeof(hdr));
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
	(void)snprintf(loop_img[i], sizeof(loop_img[i]), "/tmp/lbl%d.XXXXXX",
	    i);
	if ((fd = mkstemp(loop_img[i])) < 0 ||
	    write(fd, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr) ||
	    ftruncate(fd, 1 << 20) != 0 || close(fd) != 0)
		return (-1);
	(void)snprintf(cmd, sizeof(cmd), "losetup -f --show '%s'",
	    loop_img[i]);
	if ((p = popen(cmd, "r")) == NULL)
		return (-1);
	if (fgets(loop_dev[i], sizeof(loop_dev[i]), p) == NULL) {
		(void)pclose(p);
		return (-1);
	}
	loop_dev[i][strcspn(loop_dev[i], "\n")] = '\0';
	return (pclose(p) == 0 ? 0 : -1);
}

static void
loop_down(int i)
{
	char	cmd[128];

	if (loop_dev[i][0] != '\0') {
		(void)snprintf(cmd, sizeof(cmd), "losetup -d '%s'",
		    loop_dev[i]);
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

/* Resolve LABEL=lab into out; what it said on stderr into said. */
static int
resolve_said(const char *lab, int crypt, char *out, size_t outlen,
    char *said, size_t saidlen)
{
	struct dom0_fstab_ent	 e;
	char			 path[] = "/tmp/said.XXXXXX";
	ssize_t			 n;
	int			 fd, keep, rc;

	memset(&e, 0, sizeof(e));
	(void)snprintf(e.dev, sizeof(e.dev), "LABEL=%s", lab);
	(void)snprintf(e.mnt, sizeof(e.mnt), "/swmdata");
	e.crypt = crypt;
	if ((fd = mkstemp(path)) < 0 || (keep = dup(2)) < 0)
		err(1, "resolve_said");
	(void)unlink(path);
	fflush(stderr);
	if (dup2(fd, 2) < 0)
		err(1, "dup2");
	rc = dom0_fstab_resolve(&e, out, outlen);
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
	rc = resolve_said(lab, crypt, out, sizeof(out), said, sizeof(said));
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
	check(resolves_to(lab, crypt, loop_dev[0]), what);
	if (loop_up(1, hdr, labx) != 0)
		errx(1, "loop_up");
	(void)snprintf(what, sizeof(what), "%s: a label one byte longer, not "
	    "counted", kind);
	check(resolves_to(lab, crypt, loop_dev[0]), what);
	loop_down(1);
	if (loop_up(1, hdr, lab) != 0)
		errx(1, "loop_up");
	(void)snprintf(out, sizeof(out), "%s", UNWRITTEN);
	t0 = time(NULL);
	rc = resolve_said(lab, crypt, out, sizeof(out), said, sizeof(said));
	(void)snprintf(what, sizeof(what), "two disks with the %s label: "
	    "none, at once, -2 (not -1, no disk), out not written", kind);
	check(rc == -2 && strcmp(out, UNWRITTEN) == 0 && time(NULL) - t0 < 5,
	    what);
	/* The dom0's lines, as its alert's log hint names them. */
	(void)snprintf(want[0], sizeof(want[0]),
	    "dom0 init: labelled '%s': %s\n", lab, loop_dev[0]);
	(void)snprintf(want[1], sizeof(want[1]),
	    "dom0 init: labelled '%s': %s\n", lab, loop_dev[1]);
	(void)snprintf(what, sizeof(what), "two %s: each named, on a line of "
	    "its own", kind);
	check(strstr(said, want[0]) != NULL && strstr(said, want[1]) != NULL &&
	    strstr(said, "dom0 init: 2 disks") != NULL, what);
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
	check(resolves_to(lab, 1, loop_dev[0]),
	    "a crypt line: an XFS disk with the label not counted");
	check(resolves_to(lab, 0, loop_dev[1]),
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
	rc = dom0_label_dev("update-boot", lab, DOM0_LABEL_VFAT, out,
	    sizeof(out));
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
	check(vfat_is(lab, loop_dev[0], 0),
	    "one FAT32 disk with the label: resolved to it, less its padding");
	if (loop_up(1, HDR_VFAT, labx) != 0)
		errx(1, "loop_up");
	check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: a label one byte longer, not counted");
	loop_down(1);
	if (loop_up(1, HDR_XFS, lab) != 0)
		errx(1, "loop_up");
	check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: an XFS disk with the label, not counted");
	check(resolves_to(lab, 0, loop_dev[1]),
	    "a plain line: a FAT32 disk with the label not counted");
	loop_down(1);
	if (loop_up(1, HDR_VFAT_NOSIG, lab) != 0)
		errx(1, "loop_up");
	check(vfat_is(lab, loop_dev[0], 0),
	    "FAT32: a sector with no 0x55aa, not counted");
	loop_down(1);
	if (loop_up(1, HDR_VFAT_NOTYPE, lab) != 0)
		errx(1, "loop_up");
	check(vfat_is(lab, loop_dev[0], 0),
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
	check(rc && strstr(said, want[0]) != NULL &&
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
	r[0] = dom0_fstab_mount_one(&e, "tmpfs") == 0 &&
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
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && r[0] == '1',
	    "a /srv line with no noexec mounts nosuid,nodev,noexec");
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && r[1] == '1',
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
	check(resolves_to(lab, 1, loop_dev[0]),
	    "a LUKS1 header with the label: not counted");
	loop_down(1);
	loop_down(0);
}

int
main(void)
{
	struct dom0_fstab_ent	 e;
	char			 path[] = "/tmp/fstab.XXXXXX";
	char			 label[SESSION_IMAGE_LABEL_MAX + 2];
	FILE			*f;
	int			 fd, n = 0, got_swm = 0, got_srv = 0, got_dot = 0;
	int			 got_ind = 0, got_crlf = 0;
	int			 bad = 0, refused = 0, rc;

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
		else
			bad = 1;
	}
	(void)fclose(f);
	(void)unlink(path);
	check(got_swm, "/swmdata is mounted, crypt and noexec, nosuid+nodev, "
	    "noatime");
	check(got_srv, "/srv/<name> is mounted, read-only as asked, and "
	    "noexec though the line does not say it");
	check(got_dot, "/srv/<name> takes '.', '_' and '-' in the name; "
	    "rw, and noexec all the same");
	check(got_ind && got_crlf, "an indented line and a CRLF one are "
	    "taken, each field whole");
	check(n == 5 && !bad && refused == 11, "every other mount point (/srv "
	    "itself, /srv/., /srv/.., a path, /etc...) and a short line is "
	    "refused, and counted: 11");

	check(session_image_label_valid("ab.a") &&
	    session_image_label_valid("world/ab.home") &&
	    session_image_label_valid(".x/y"),
	    "labels: a name, a path, a dotted part");
	memset(label, 'l', SESSION_IMAGE_LABEL_MAX);
	label[SESSION_IMAGE_LABEL_MAX] = '\0';
	check(session_image_label_valid(label),
	    "labels: SESSION_IMAGE_LABEL_MAX bytes");
	label[SESSION_IMAGE_LABEL_MAX] = 'l';
	label[SESSION_IMAGE_LABEL_MAX + 1] = '\0';
	check(!session_image_label_valid(label), "labels: one byte more");
	check(!session_image_label_valid(NULL) &&
	    !session_image_label_valid("") &&
	    !session_image_label_valid("/abs") &&
	    !session_image_label_valid("a/") &&
	    !session_image_label_valid("a//b") &&
	    !session_image_label_valid(".") &&
	    !session_image_label_valid("..") &&
	    !session_image_label_valid("a/./b") &&
	    !session_image_label_valid("a/../b"),
	    "labels: empty, absolute, an empty, '.' or '..' part");
	check(!session_image_label_valid("a b") &&
	    !session_image_label_valid("a\nb") &&
	    !session_image_label_valid("a\x1b[m") &&
	    !session_image_label_valid("caf\xc3\xa9"),
	    "labels: a space, a newline, an escape, a high byte");

	/* --- LABEL= lines (root, loop devices) --- */
	if (geteuid() != 0) {
		printf("  SKIP: the label legs need root (loop devices)\n");
		skipped++;
	} else {
		if (atexit(loops_down) != 0)
			errx(1, "atexit");
		label_legs(1);
		label_legs(0);
		other_kind_legs();
		luks1_leg();
		vfat_legs();
		mount_leg();
	}

	printf("--- %d/%d passed, %d skipped ---\n", tests - failures, tests,
	    skipped);
	if (skipped > 0 && getenv("FAIL_ON_SKIP") != NULL &&
	    strcmp(getenv("FAIL_ON_SKIP"), "1") == 0)
		return (1);
	return (failures > 0 ? 1 : 0);
}
