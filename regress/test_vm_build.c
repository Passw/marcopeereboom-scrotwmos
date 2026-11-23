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
 * test_vm_build -- vmb_build (vm_image_fedora.c) after its work, whose
 * directory w was the build range's.  Run as root of a user and mount
 * namespace of its own, so vmb_build takes its root path (w taken back
 * by its fd) with no privilege: a link the work leaves where the log or
 * the disk goes is refused, never followed; a disk still open for
 * writing by a process the work left behind is refused, nothing sealed;
 * a directory of w that links out is removed, what it pointed at kept;
 * w is gone after every build; a plain log and disk are taken.  A KVM
 * build's work becomes the range's root with kvm, any other's without.
 * Refused before the work: a build with no range, a KVM build with no
 * kvm group, and one with no /dev/kvm (the test's own /dev, a tmpfs).
 * The becoming and the lookups are stubs here; test_vm_ns runs the real
 * ones.
 */

#include "installer/install.h"	/* step_begin */
#include "installer/vm.h"
#include "lib/libsession/beneath.h"
#include "tally.h"

#include <sys/mount.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KVM_GID	4242		/* vm_kvm's, a stub's */

static char	tmp[] = "/tmp/test_vm_build.XXXXXX";
static char	dir[VMB_DIR], target[VMB_DIR], keep[VMB_DIR], pidf[VMB_DIR];
static int	sealed, ranged, kvmed;

/*
 * How the work became the range's in vmb_build's child: tmp/became, k
 * (with kvm) or r (without); 0 when it did not.
 */
static void
become(char c)
{
	char	p[VMB_DIR + 16];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/became", tmp);
	if ((f = fopen(p, "w")) != NULL) {
		(void)fputc(c, f);
		(void)fclose(f);
	}
}

static char
became(void)
{
	char	p[VMB_DIR + 16];
	FILE	*f;
	int	c = 0;

	(void)snprintf(p, sizeof(p), "%s/became", tmp);
	if ((f = fopen(p, "r")) != NULL) {
		if ((c = fgetc(f)) == EOF)
			c = 0;
		(void)fclose(f);
	}
	return ((char)c);
}

/* The pieces vmb_build calls that are not its file's. */
int
vm_mkdir(const char *d)
{
	return (mkdir(d, 0755) != 0 && errno != EEXIST ? -1 : 0);
}

/* The range there, unless ranged is -1. */
int
vm_range(uid_t *uid, gid_t *gid)
{
	*uid = getuid();
	*gid = getgid();
	return (ranged);
}

/* kvm KVM_GID, unless kvmed is -1. */
int
vm_kvm(gid_t *gid)
{
	*gid = KVM_GID;
	return (kvmed);
}

/* k: vm_kvm's gid passed down; r: none; ? another. */
int
vm_become_range(uid_t uid, gid_t gid, const gid_t *kvm, const char *w)
{
	become(kvm == NULL ? 'r' : *kvm == KVM_GID ? 'k' : '?');
	return (0);
}

int
vm_image_seal(const char *d, const char *image, const char *disk,
    const char *yaml)
{
	sealed = 1;
	return (0);
}

/* The screen's steps (execute.c): none said here. */
void
step_begin(size_t n)
{
}

void
step_end(int ok)
{
}

void
step_next(const char *fmt, ...)
{
}

static int
put(const char *path, mode_t mode)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    mode)) < 0)
		return (-1);
	(void)fchmod(fd, mode);
	return (close(fd));
}

/* w/file into b, VMB_PATH bytes.  1 when it does not fit, else 0. */
static int
at(char *b, const char *w, const char *file)
{
	return (snprintf(b, VMB_PATH, "%s/%s", w, file) >= VMB_PATH);
}

/* The works: what each leaves in w. */
static int
work_log_link(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	return (at(p, w, "console.log") || symlink(target, p) != 0 ||
	    at(p, w, "disk.qcow2") || put(p, 0644) != 0);
}

static int
work_disk_link(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	return (at(p, w, "disk.qcow2") || symlink(target, p) != 0);
}

static int
work_disk_hard(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	return (at(p, w, "disk.qcow2") || link(target, p) != 0);
}

/* The disk held open for writing by a child that outlives the work. */
static int
work_writer(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH], b[32];
	pid_t	pid;
	int	fd, pf;

	if (at(p, w, "disk.qcow2") || (fd = open(p, O_RDWR | O_CREAT |
	    O_CLOEXEC, 0644)) < 0)
		return (1);
	if ((pid = fork()) < 0)
		return (1);
	if (pid == 0) {
		(void)setsid();
		for (;;)
			(void)pause();
	}
	(void)close(fd);
	(void)snprintf(b, sizeof(b), "%d\n", (int)pid);
	if ((pf = open(pidf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) < 0)
		return (1);
	if (write(pf, b, strlen(b)) != (ssize_t)strlen(b)) {
		(void)close(pf);
		return (1);
	}
	return (close(pf) != 0);
}

/* A directory of w that links out, beside a plain disk. */
static int
work_dir_link(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	return (at(p, w, "sub") || mkdir(p, 0755) != 0 ||
	    at(p, w, "sub/out") || symlink(keep, p) != 0 ||
	    at(p, w, "disk.qcow2") || put(p, 0644) != 0);
}

static int
work_plain(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	return (at(p, w, "console.log") || put(p, 0644) != 0 ||
	    at(p, w, "disk.qcow2") || put(p, 0644) != 0);
}

static mode_t
mode_of(const char *path)
{
	struct stat	sb;

	return (lstat(path, &sb) == 0 ? sb.st_mode & 07777 : (mode_t)-1);
}

static int
there(const char *name, const char *ext)
{
	char		p[VMB_PATH];
	struct stat	sb;

	(void)snprintf(p, sizeof(p), "%s/%s%s", dir, name, ext);
	return (lstat(p, &sb) == 0);
}

/* No w (a .<name>.XXXXXX) left in dir. */
static int
no_w(void)
{
	struct dirent	*de;
	DIR		*d;
	int		 left = 0;

	if ((d = opendir(dir)) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] == '.' && strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			left = 1;
	(void)closedir(d);
	return (!left);
}

/* id's map file: "0 id 1".  0, or -1. */
static int
map(const char *file, unsigned id)
{
	char	b[64];
	int	fd, rc;

	(void)snprintf(b, sizeof(b), "0 %u 1", id);
	if ((fd = open(file, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = write(fd, b, strlen(b)) == (ssize_t)strlen(b) ? 0 : -1;
	(void)close(fd);
	return (rc);
}

/* Root of a user namespace of our own: vmb_build's root path. */
static int
ns_root(void)
{
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd;

	if (unshare(CLONE_NEWUSER) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY | O_CLOEXEC)) >= 0) {
		if (write(fd, "deny", 4) != 4) {
			(void)close(fd);
			return (-1);
		}
		(void)close(fd);
	}
	if (map("/proc/self/uid_map", (unsigned)uid) != 0 ||
	    map("/proc/self/gid_map", (unsigned)gid) != 0)
		return (-1);
	return (geteuid() == 0 ? 0 : -1);
}

/*
 * A curl of the test's own, first on PATH, run while the host's
 * /dev/null is still there: each run's arguments a line
 * of tmp/curl.args; how it ends tmp/curl.mode's: cut (the first run
 * writes "ab" and ends 18, a run with -C - adds "cd"), cutall (each
 * ends 18), gone (each ends 22, the server's 404).
 */
static int
fake_curl(void)
{
	char	p[VMB_DIR + 16], path[2 * VMB_DIR + 8];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/bin", tmp);
	if (mkdir(p, 0755) != 0)
		return (-1);
	(void)snprintf(path, sizeof(path), "%s:%s", p, getenv("PATH") ?
	    getenv("PATH") : "/usr/bin:/bin");
	(void)snprintf(p, sizeof(p), "%s/bin/curl", tmp);
	if ((f = fopen(p, "w")) == NULL)
		return (-1);
	(void)fprintf(f, "#!/bin/sh\n"
	    "d=%s\n"
	    "echo \"$*\" >>\"$d/curl.args\"\n"
	    "c=; while [ $# -gt 0 ]; do case $1 in\n"
	    "-o) o=$2; shift ;; -C) [ \"$2\" = - ] && c=1; shift ;; esac\n"
	    "shift; done\n"
	    "case $(cat \"$d/curl.mode\") in\n"
	    "cut) if [ -n \"$c\" ]; then printf cd >>\"$o\"; exit 0; fi\n"
	    "     printf ab >\"$o\"; exit 18 ;;\n"
	    "cutall) printf ab >>\"$o\"; exit 18 ;;\n"
	    "*) exit 22 ;; esac\n", tmp);
	if (fclose(f) != 0 || chmod(p, 0755) != 0)
		return (-1);
	return (setenv("PATH", path, 1));
}

/* vmb_fetch with tmp/curl.mode mode: its rc; *runs the curl runs. */
static int
fetch(const char *mode, int *runs)
{
	char	p[VMB_DIR + 16], out[VMB_DIR + 16], b[256];
	FILE	*f;
	int	rc;

	(void)snprintf(p, sizeof(p), "%s/curl.mode", tmp);
	if ((f = fopen(p, "w")) == NULL)
		return (-2);
	(void)fputs(mode, f);
	(void)fclose(f);
	(void)snprintf(p, sizeof(p), "%s/curl.args", tmp);
	(void)unlink(p);
	(void)snprintf(out, sizeof(out), "%s/fetched", tmp);
	(void)unlink(out);
	rc = vmb_fetch("https://example.invalid/f", out);
	*runs = 0;
	if ((f = fopen(p, "r")) != NULL) {
		while (fgets(b, sizeof(b), f) != NULL)
			(*runs)++;
		(void)fclose(f);
	}
	return (rc);
}

/* tmp/fetched is s. */
static int
fetched_is(const char *s)
{
	char	p[VMB_DIR + 16], b[16];
	FILE	*f;
	size_t	n;

	(void)snprintf(p, sizeof(p), "%s/fetched", tmp);
	if ((f = fopen(p, "r")) == NULL)
		return (0);
	n = fread(b, 1, sizeof(b) - 1, f);
	(void)fclose(f);
	b[n] = '\0';
	return (strcmp(b, s) == 0);
}

/* A case's own target, 0600, and nothing sealed yet. */
static void
fresh(const char *name)
{
	(void)snprintf(target, sizeof(target), "%s/%s.secret", tmp, name);
	(void)put(target, 0600);
	sealed = 0;
	become(0);
}

int
main(void)
{
	char	p[VMB_PATH];
	FILE	*f;
	int	rc, runs, pid = 0;

	tally_plan(18);
	if (mkdtemp(tmp) == NULL) {
		tally_fail("mkdtemp");
		return (tally_done());
	}
	if (getuid() != 0 && ns_root() != 0) {
		tally_fail("no user namespace of our own: %s", strerror(errno));
		(void)remove_beneath(AT_FDCWD, tmp);
		return (tally_done());
	}
	if (fake_curl() != 0) {
		tally_fail("a curl of our own: %s", strerror(errno));
		(void)remove_beneath(AT_FDCWD, tmp);
		return (tally_done());
	}
	rc = fetch("cut", &runs);
	tally_check(rc == 0 && runs == 2 && fetched_is("abcd"),
	    "a download cut off: a second curl resumes it (-C -), the file "
	    "whole");
	rc = fetch("cutall", &runs);
	tally_check(rc != 0 && runs == 4, "a download cut off each time: "
	    "four curl runs, then not fetched");
	rc = fetch("gone", &runs);
	tally_check(rc != 0 && runs == 1, "a fetch that fails another way: "
	    "one curl run, not run again");

	/* A /dev of our own: its kvm a file, there or not as a case wants. */
	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/dev", "tmpfs", 0,
	    "mode=0755") != 0 || put("/dev/kvm", 0600) != 0) {
		tally_fail("a /dev of our own: %s", strerror(errno));
		(void)remove_beneath(AT_FDCWD, tmp);
		return (tally_done());
	}
	(void)snprintf(dir, sizeof(dir), "%s/images", tmp);
	(void)snprintf(keep, sizeof(keep), "%s/keep", tmp);
	(void)snprintf(pidf, sizeof(pidf), "%s/writer.pid", tmp);
	(void)mkdir(keep, 0755);
	(void)snprintf(p, sizeof(p), "%s/file", keep);
	(void)put(p, 0644);

	fresh("a");
	rc = vmb_build("a", dir, 2, 1, work_log_link, NULL, NULL);
	tally_check(mode_of(target) == 0600 && !there("a", ".log"),
	    "a log linked to another file: that file's mode kept, no log "
	    "beside the image");
	tally_check(rc == 0 && sealed && no_w(),
	    "the disk, a file of its own, sealed; w gone");

	fresh("b");
	rc = vmb_build("b", dir, 2, 1, work_disk_link, NULL, NULL);
	tally_check(rc != 0 && !sealed && mode_of(target) == 0600 && no_w(),
	    "a disk linked to another file: refused, nothing sealed, that "
	    "file's mode kept");

	fresh("c");
	(void)chmod(target, 0666);	/* world-writable: the work may link */
	rc = vmb_build("c", dir, 2, 1, work_disk_hard, NULL, NULL);
	tally_check(rc != 0 && !sealed && mode_of(target) == 0666 && no_w(),
	    "a disk hard linked to a world-writable file: refused before its "
	    "mode or owner is touched, nothing sealed");

	fresh("e");
	rc = vmb_build("e", dir, 2, 1, work_writer, NULL, NULL);
	if ((f = fopen(pidf, "r")) != NULL) {
		if (fscanf(f, "%d", &pid) != 1)
			pid = 0;
		(void)fclose(f);
	}
	tally_check(pid > 0 && rc != 0 && !sealed,
	    "a disk still open for writing by what the work left: refused, "
	    "nothing sealed");
	if (pid > 0)
		(void)kill(pid, SIGKILL);
	tally_check(no_w(), "w gone though a writer held its disk");

	fresh("g");
	rc = vmb_build("g", dir, 2, 1, work_dir_link, NULL, NULL);
	(void)snprintf(p, sizeof(p), "%s/file", keep);
	tally_check(rc == 0 && sealed && mode_of(p) == 0644 && no_w(),
	    "a directory of w linking out: removed, what it pointed at kept");

	fresh("d");
	rc = vmb_build("d", dir, 2, 1, work_plain, NULL, NULL);
	tally_check(rc == 0 && sealed && there("d", ".log") && no_w(),
	    "a plain log and disk: the log beside the image, the disk sealed");
	(void)snprintf(p, sizeof(p), "%s/d.log", dir);
	tally_check(mode_of(p) == 0444, "the log 0444");
	tally_check(became() == 'k', "a KVM build: the work the range's root, "
	    "with vm_kvm's gid");

	fresh("r");
	rc = vmb_build("r", dir, 2, 0, work_plain, NULL, NULL);
	tally_check(rc == 0 && sealed && became() == 'r' &&
	    there("r", ".log") && no_w(), "any other build: the work the "
	    "range's root, no kvm, its disk sealed");

	fresh("q");
	kvmed = -1;
	rc = vmb_build("q", dir, 2, 1, work_plain, NULL, NULL);
	tally_check(rc != 0 && !sealed && became() == 0 &&
	    !there("q", ".log") && no_w(), "a KVM build with no kvm group: "
	    "refused before the work, nothing made");

	fresh("k");
	kvmed = 0;
	(void)unlink("/dev/kvm");
	rc = vmb_build("k", dir, 2, 1, work_plain, NULL, NULL);
	tally_check(rc != 0 && !sealed && became() == 0 &&
	    !there("k", ".log") && no_w(), "a KVM build with no /dev/kvm: "
	    "refused before the work, nothing made");

	fresh("n");
	ranged = -1;
	rc = vmb_build("n", dir, 2, 0, work_plain, NULL, NULL);
	tally_check(rc != 0 && !sealed && became() == 0 &&
	    !there("n", ".log") && no_w(), "no range: refused before the work, "
	    "nothing made");
	tally_check(geteuid() == 0, "built as root, of our own namespace");

	(void)remove_beneath(AT_FDCWD, tmp);
	return (tally_done());
}
