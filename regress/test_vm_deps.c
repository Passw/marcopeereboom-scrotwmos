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
 *   swmtool   not root: "vm: needs root", exit 1, for build, create,
 *	       clone and start; root in a user namespace, PATH the
 *	       sandbox's: fedora-45's missing line, exit 1
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <limits.h>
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
	static const char	*cmds[] = { "image build fedora-45",
	    "create a b c", "clone a b", "start a" };
	char			 path[2 * PATH_MAX], root[PATH_MAX];
	char			 p[PATH_MAX], q[PATH_MAX], b[1024];
	char			 cmd[3 * PATH_MAX], out[1024];
	mode_t			 m;
	size_t			 i;
	int			 rc, ok;

	tally_plan(11);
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

	/* swmtool */
	if (geteuid() == 0)
		tally_skip_note(2, "root: no refusal to see");
	else {
		ok = 1;
		for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
			(void)snprintf(cmd, sizeof(cmd), "%s vm %s 2>&1",
			    SWMTOOL, cmds[i]);
			if (run(cmd, out, sizeof(out)) != 1 ||
			    strcmp(out, "vm: needs root\n") != 0)
				ok = 0;
		}
		tally_check(ok, "swmtool: not root, \"vm: needs root\", exit "
		    "1 (\"%s\")", out);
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
