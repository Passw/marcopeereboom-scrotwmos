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
 * test_vm_deps -- what swmtool vm's commands need of the host
 * (vm_deps.c), in a sandbox under /var/tmp: no qemu run, no package
 * installed, the host's PATH and / not read.
 *
 *   missing   a PATH of fake programs, one not executable: its package
 *	       said, with its xbps-install line; all there: nothing
 *   dedup     openbsd-8.0's on an empty PATH: each package once, in the
 *	       need list's order, the firmware JSON's qemu-firmware last;
 *	       the JSON under the sandbox root: not said
 *   mkdir     VM_IMAGES' path made beneath the sandbox, each part 0755
 *	       under a 077 umask, the umask kept; again: 0; a link in the
 *	       path refused, nothing made through it
 *   qcow2     a header's backing file and its external data file's bit,
 *	       v2 and v3, as the seal and image rm read them; a name past
 *	       the buffer, a file not a qcow2: refused
 *   swmtool   not root: "vm <cmd>: needs root", exit 1, for each command
 *	       that writes root's files (image build and rm, create,
 *	       clone, start, stop, restart, enable, disable, rm, port, run,
 *	       term); root in a user namespace, PATH the
 *	       sandbox's: fedora-45's missing line, exit 1
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	W[] = "/var/tmp/test_vm_deps.XXXXXX";

/* W/rel, a file of mode. */
static int
put(const char *rel, mode_t mode)
{
	char	p[PATH_MAX];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, mode)) < 0)
		return (-1);
	(void)write(fd, "#!/bin/sh\n", 10);
	(void)close(fd);
	return (chmod(p, mode));
}

/* W/rel's mode, or -1. */
static int
mode_of(const char *rel)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	return (lstat(p, &sb) == 0 ? (int)(sb.st_mode & 07777) : -1);
}

/*
 * W/rel, a qcow2's header as qemu-img writes one: version ver, the
 * backing file's name at 512 (NULL: none), incompatible features inc
 * at 72.  Its fd, open for reading, or -1.
 */
static int
qcow2(const char *rel, int ver, const char *backing, uint64_t inc)
{
	unsigned char	h[512];
	char		p[PATH_MAX];
	size_t		len = backing != NULL ? strlen(backing) : 0;
	int		fd, i;

	memset(h, 0, sizeof(h));
	memcpy(h, QCOW2_MAGIC, 4);
	h[7] = (unsigned char)ver;
	if (len > 0) {
		h[14] = 512 >> 8;
		h[19] = (unsigned char)len;
	}
	for (i = 0; i < 8; i++)
		h[72 + i] = (unsigned char)(inc >> (56 - 8 * i));
	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	if ((fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0)
		return (-1);
	if (write(fd, h, sizeof(h)) != (ssize_t)sizeof(h) || (len > 0 &&
	    write(fd, backing, len) != (ssize_t)len)) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* s's times in b. */
static int
count(const char *b, const char *s)
{
	int	n = 0;

	for (; (b = strstr(b, s)) != NULL; b++)
		n++;
	return (n);
}

/* cmd's output (stdout and stderr) into out, n bytes; its exit, or -1. */
static int
run(const char *cmd, char *out, size_t n)
{
	FILE	*f;
	size_t	 k;
	int	 st;

	out[0] = '\0';
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	k = fread(out, 1, n - 1, f);
	out[k] = '\0';
	st = pclose(f);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

int
main(void)
{
	/* Each command that writes root's files, and its word. */
	static const char	*cmds[][2] = {
		{ "image build fedora-45", "image build" },
		{ "image rm i", "image rm" }, { "create a b c", "create" },
		{ "clone a b", "clone" }, { "start a", "start" },
		{ "stop a", "stop" }, { "restart a", "restart" },
		{ "enable a", "enable" }, { "disable a", "disable" },
		{ "rm a", "rm" }, { "port a add tcp:8080:80", "port" },
		{ "run a", "run" }, { "term a", "term" }
	};
	char			 want[64];
	char			 path[2 * PATH_MAX], root[PATH_MAX];
	char			 p[PATH_MAX], q[PATH_MAX], b[1024];
	char			 cmd[3 * PATH_MAX], out[1024];
	mode_t			 m;
	uint64_t		 size;
	size_t			 i;
	int			 rc, ok, fd, data;

	tally_plan(18);
	if (mkdtemp(W) == NULL)
		tally_skip("mkdtemp");
	(void)snprintf(root, sizeof(root), "%s/root", W);
	(void)snprintf(path, sizeof(path), "%s/bin:%s/bin2", W, W);
	(void)snprintf(p, sizeof(p), "%s/bin", W);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/bin2", W);
	(void)mkdir(p, 0755);
	(void)mkdir(root, 0755);
	(void)put("bin/curl", 0755);
	(void)put("bin/gpgv", 0755);
	(void)put("bin2/qemu-img", 0755);
	(void)put("bin2/qemu-system-x86_64", 0644);

	/* missing */
	rc = vm_missing(vm_need_fedora, path, root, b, sizeof(b));
	tally_check(rc == 1 && strcmp(b, "vm: missing qemu-system-amd64; "
	    "xbps-install -S qemu-system-amd64") == 0,
	    "missing: one not executable, its package (%d, \"%s\")", rc, b);
	(void)put("bin2/qemu-system-x86_64", 0755);
	rc = vm_missing(vm_need_fedora, path, root, b, sizeof(b));
	tally_check(rc == 0 && b[0] == '\0', "missing: all there, nothing "
	    "said (%d, \"%s\")", rc, b);
	rc = vm_missing(vm_need_disk, "/nonexistent", root, b, sizeof(b));
	tally_check(rc == 1 && strcmp(b, "vm: missing qemu-img; "
	    "xbps-install -S qemu-img") == 0, "missing: create's and "
	    "clone's qemu-img (%d, \"%s\")", rc, b);

	/* dedup */
	(void)snprintf(p, sizeof(p), "%s/empty", W);
	(void)mkdir(p, 0755);
	rc = vm_missing(vm_need_openbsd, p, root, b, sizeof(b));
	tally_check(rc == 8 && strcmp(b, "vm: missing curl openssh cdrtools "
	    "qemu-img coreutils dash qemu-system-amd64 qemu-firmware; "
	    "xbps-install -S curl openssh cdrtools qemu-img coreutils dash "
	    "qemu-system-amd64 qemu-firmware") == 0,
	    "dedup: openbsd-8.0's, each package once (%d, \"%s\")", rc, b);
	(void)snprintf(p, sizeof(p), "%s/root/usr/share/qemu/firmware", W);
	(void)vm_mkdir(p);
	(void)put("root" VMO_FIRMWARE, 0644);
	rc = vm_missing(vm_need_openbsd, path, root, b, sizeof(b));
	tally_check(strstr(b, "qemu-firmware") == NULL && strstr(b,
	    "cdrtools") != NULL, "dedup: the JSON under the root, "
	    "qemu-firmware not said (\"%s\")", b);
	(void)snprintf(p, sizeof(p), "%s/empty", W);
	rc = vm_missing(vm_need_void, p, root, b, sizeof(b));
	tally_check(rc >= 1 && count(b, " coreutils") == 2,
	    "dedup: void's coreutils once a list (\"%s\")", b);

	/* mkdir */
	(void)snprintf(p, sizeof(p), "%s" VM_IMAGES, W);
	m = umask(077);
	rc = vm_mkdir(p);
	ok = umask(m) == 077;
	tally_check(rc == 0 && ok && mode_of("var") == 0755 &&
	    mode_of("var/lib/scrotwmos") == 0755 &&
	    mode_of("var/lib/scrotwmos/vm") == 0755 &&
	    mode_of("var/lib/scrotwmos/vm/images") == 0755,
	    "mkdir: " VM_IMAGES " made, 0755 under umask 077, the umask "
	    "kept");
	tally_check(vm_mkdir(p) == 0, "mkdir: there already, 0");
	(void)snprintf(p, sizeof(p), "%s/other", W);
	(void)mkdir(p, 0755);
	(void)snprintf(q, sizeof(q), "%s/link", W);
	(void)symlink(p, q);
	(void)snprintf(q, sizeof(q), "%s/link/vm", W);
	rc = vm_mkdir(q);
	tally_check(rc == -1 && mode_of("other/vm") == -1,
	    "mkdir: a link in the path refused, nothing made through it");

	/* qcow2: the header the seal and image rm read */
	fd = qcow2("plain", 3, NULL, 0);
	rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
	tally_check(rc == 0 && b[0] == '\0' && data == 0, "qcow2: a plain v3, "
	    "no backing file, no data file (%d)", rc);
	(void)close(fd);
	fd = qcow2("back", 3, "/etc/shadow", 0);
	rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
	tally_check(rc == 0 && strcmp(b, "/etc/shadow") == 0 && data == 0,
	    "qcow2: v3, its backing file read (%d, \"%s\")", rc, b);
	(void)close(fd);
	fd = qcow2("data", 3, NULL, QCOW2_DATA_FILE);
	rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
	tally_check(rc == 0 && b[0] == '\0' && data == 1, "qcow2: v3, an "
	    "external data file's bit (%d)", rc);
	(void)close(fd);
	fd = qcow2("v2", 2, "base.qcow2", QCOW2_DATA_FILE);
	rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
	tally_check(rc == 0 && strcmp(b, "base.qcow2") == 0 && data == 0,
	    "qcow2: v2, its backing file; no feature bits before v3 (%d)",
	    rc);
	rc = vm_qcow2_head(fd, b, 4, &data, &size);
	tally_check(rc == -1, "qcow2: a backing file's name past the buffer "
	    "refused");
	(void)close(fd);
	(void)put("bin/notq", 0644);
	(void)snprintf(p, sizeof(p), "%s/bin/notq", W);
	fd = open(p, O_RDONLY);
	rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
	tally_check(rc == -1, "qcow2: not one refused");
	(void)close(fd);
	(void)snprintf(cmd, sizeof(cmd), "cd %s && qemu-img create -q -f qcow2 "
	    "-u -F raw -b /nonexistent realb.qcow2 1M && qemu-img create -q "
	    "-f qcow2 -o data_file=real.data reald.qcow2 1M 2>&1", W);
	if (run(cmd, out, sizeof(out)) != 0)
		tally_skip_note(1, "no qemu-img (%s)", out);
	else {
		(void)snprintf(p, sizeof(p), "%s/realb.qcow2", W);
		fd = open(p, O_RDONLY);
		rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
		ok = rc == 0 && strcmp(b, "/nonexistent") == 0 && data == 0 &&
		    size == 1024 * 1024;
		(void)close(fd);
		(void)snprintf(p, sizeof(p), "%s/reald.qcow2", W);
		fd = open(p, O_RDONLY);
		rc = vm_qcow2_head(fd, b, sizeof(b), &data, &size);
		tally_check(ok && rc == 0 && b[0] == '\0' && data == 1,
		    "qcow2: qemu-img's own, -b and data_file, its size, read "
		    "so");
		(void)close(fd);
	}

	/* swmtool */
	if (geteuid() == 0)
		tally_skip_note(2, "root: no refusal to see");
	else {
		ok = 1;
		for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
			(void)snprintf(cmd, sizeof(cmd), "%s vm %s 2>&1",
			    SWMTOOL, cmds[i][0]);
			(void)snprintf(want, sizeof(want), "vm %s: needs "
			    "root\n", cmds[i][1]);
			if (run(cmd, out, sizeof(out)) != 1 ||
			    strcmp(out, want) != 0)
				ok = 0;
		}
		tally_check(ok, "swmtool: not root, each command that writes "
		    "root's files refused first, \"vm <cmd>: needs root\", "
		    "exit 1 (\"%s\")", out);
		(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user "
		    "env PATH=%s/bin %s vm image build fedora-45 2>&1", W,
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		if (rc != 1 && strstr(out, "vm: missing") == NULL)
			tally_skip_note(1, "no user namespace (%d)", rc);
		else
			tally_check(rc == 1 && strcmp(out, "vm: missing "
			    "qemu-img qemu-system-amd64; xbps-install -S "
			    "qemu-img qemu-system-amd64\n") == 0,
			    "swmtool: root, fedora-45's missing line, exit 1 "
			    "(%d, \"%s\")", rc, out);
	}
	(void)snprintf(cmd, sizeof(cmd), "rm -rf -- %s", W);
	(void)system(cmd);
	return (tally_done());
}
