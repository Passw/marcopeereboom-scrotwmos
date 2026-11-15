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
 * What swmtool vm's commands need of the host, checked before they run:
 * root, and each program and file they exec or read, a Void package
 * each.  byol's packages (fill.c byol_base) hold all of them; a host
 * that lacks one is told its packages, never given them: the host's
 * packages are its user's (doc/design-byol-update.md).
 */

#include "installer/vm.h"
#include "lib/libsession/beneath.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VM_PATH_DEF	"/usr/local/bin:/usr/bin:/bin"	/* no PATH */

/* A program (on PATH) or a file (absolute), and its Void package. */
static const struct {
	const char	*what;
	const char	*pkg;
} vm_pkgs[] = {
	{ "chroot",			"coreutils" },
	{ "cp",				"coreutils" },
	{ "curl",			"curl" },
	{ "gpgv",			"gnupg" },
	{ "mkdir",			"coreutils" },
	{ "mke2fs",			"e2fsprogs" },
	{ "mkisofs",			"cdrtools" },
	{ "qemu-img",			"qemu-img" },
	{ "qemu-system-aarch64",	"qemu-system-aarch64" },
	{ "qemu-system-x86_64",		"qemu-system-amd64" },
	{ "rm",				"coreutils" },
	{ "sfdisk",			"util-linux" },
	{ "sh",				"dash" },
	{ "ssh",			"openssh" },
	{ "ssh-keygen",			"openssh" },
	{ "usermod",			"shadow" },
	{ "xbps-install",		"xbps" },
	{ VMO_FIRMWARE,			"qemu-firmware" },
};

/* vm_image_void.c's: img_xbps's, then the root's, disk's and tools'. */
const char *const	vm_need_void[] = { "sh", "mkdir", "cp", "xbps-install",
    "usermod", "sfdisk", "mke2fs", "chroot", "rm", NULL };
/* vm_image_fedora.c's: vmb_fetch, vmi_signed_sum, the disk, the install. */
const char *const	vm_need_fedora[] = { "curl", "gpgv", "qemu-img",
    "qemu-system-x86_64", NULL };
/* vm_image_openbsd.c's: fetches, root's key, the ISO, disk, vars, qemu. */
const char *const	vm_need_openbsd[] = { "curl", "ssh-keygen", "mkisofs",
    "qemu-img", "cp", "sh", "ssh", "qemu-system-x86_64", VMO_FIRMWARE,
    NULL };
/* vm create's and vm clone's disk (vm_image.c). */
const char *const	vm_need_disk[] = { "qemu-img", NULL };

static const char *
pkg_of(const char *what)
{
	size_t	i;

	for (i = 0; i < sizeof(vm_pkgs) / sizeof(vm_pkgs[0]); i++)
		if (strcmp(vm_pkgs[i].what, what) == 0)
			return (vm_pkgs[i].pkg);
	return (what);
}

/* what there: a file under root, or a program in one of path's dirs. */
static int
found(const char *what, const char *path, const char *root)
{
	struct stat	 sb;
	char		 p[PATH_MAX];
	const char	*s, *e;
	int		 len;

	if (what[0] == '/') {
		(void)snprintf(p, sizeof(p), "%s%s", root, what);
		return (stat(p, &sb) == 0 && S_ISREG(sb.st_mode));
	}
	for (s = path; ; s = e + 1) {
		e = s + strcspn(s, ":");
		len = (int)(e - s);
		if (snprintf(p, sizeof(p), "%.*s/%s", len, len ? s : ".",
		    what) < (int)sizeof(p) && stat(p, &sb) == 0 &&
		    S_ISREG(sb.st_mode) && access(p, X_OK) == 0)
			return (1);
		if (*e == '\0')
			return (0);
	}
}

int
vm_missing(const char *const *need, const char *path, const char *root,
    char *b, size_t n)
{
	const char	*pk[sizeof(vm_pkgs) / sizeof(vm_pkgs[0]) + 8];
	size_t		 np = 0, i, j, off;

	for (i = 0; need[i] != NULL; i++) {
		if (found(need[i], path, root))
			continue;
		for (j = 0; j < np && strcmp(pk[j], pkg_of(need[i])) != 0; j++)
			;
		if (j == np && np < sizeof(pk) / sizeof(pk[0]))
			pk[np++] = pkg_of(need[i]);
	}
	b[0] = '\0';
	if (np == 0)
		return (0);
	off = strlcpy(b, "vm: missing", n);
	for (i = 0; i < np && off < n; i++)
		off += snprintf(b + off, n - off, " %s", pk[i]);
	if (off < n)
		off += strlcpy(b + off, "; xbps-install -S", n - off);
	for (i = 0; i < np && off < n; i++)
		off += snprintf(b + off, n - off, " %s", pk[i]);
	return ((int)np);
}

int
vm_need(const char *const *need)
{
	const char	*path;
	char		 b[1024];

	if ((path = getenv("PATH")) == NULL)
		path = VM_PATH_DEF;
	if (vm_missing(need, path, "", b, sizeof(b)) == 0)
		return (0);
	fprintf(stderr, "%s\n", b);
	return (-1);
}

int
vm_root(void)
{
	if (geteuid() == 0)
		return (0);
	fprintf(stderr, "vm: needs root\n");
	return (-1);
}

int
vm_mkdir(const char *dir)
{
	mode_t	m;
	int	rc;

	m = umask(022);
	rc = mkdir_beneath(AT_FDCWD, dir, 0755);
	(void)umask(m);
	if (rc != 0)
		warn("%s", dir);
	return (rc);
}
