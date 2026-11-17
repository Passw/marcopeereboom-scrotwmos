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

/* Reading sysfs: see sysfs.h. */

#include "lib/libsession/sysfs.h"
#include "lib/libsession/beneath.h"
#include "lib/libcompat/strl.h"

#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
sys_line(const char *dir, const char *file, char *buf, size_t len)
{
	char	path[PATH_MAX];
	FILE	*fp;

	buf[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/%s", dir, file) >=
	    (int)sizeof(path) || (fp = fopen(path, "re")) == NULL)
		return (-1);
	if (fgets(buf, (int)len, fp) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)fclose(fp);
	return (0);
}

unsigned long long
sys_num(const char *dir, const char *file, unsigned long long def)
{
	unsigned long long	v;
	char			buf[32], *e;

	if (sys_line(dir, file, buf, sizeof(buf)) != 0)
		return (def);
	errno = 0;
	v = strtoull(buf, &e, 10);
	return (e == buf || errno != 0 ? def : v);
}

int
sys_put(const char *path, const char *value)
{
	size_t	len = strlen(value);
	ssize_t	n;
	int	fd, saved;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC | O_NOCTTY)) == -1)
		return (-1);
	while ((n = write(fd, value, len)) == -1 && errno == EINTR)
		continue;
	saved = errno;
	(void)close(fd);
	if (n != (ssize_t)len) {
		errno = n == -1 ? saved : EIO;
		return (-1);
	}
	return (0);
}

int
sys_uevent(const char *dir, const char *key, char *buf, size_t len)
{
	char	path[PATH_MAX], text[4096], want[64], *p;
	size_t	n;
	ssize_t	r;
	int	fd;

	if (snprintf(path, sizeof(path), "%s/uevent", dir) >=
	    (int)sizeof(path) || snprintf(want, sizeof(want), "\n%s=", key) >=
	    (int)sizeof(want) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, text + 1, sizeof(text) - 2);
	(void)close(fd);
	if (r <= 0)
		return (-1);
	text[0] = '\n';			/* the first line is a line too */
	text[r + 1] = '\0';
	if ((p = strstr(text, want)) == NULL)
		return (-1);
	p += strlen(want);
	if ((n = strcspn(p, "\n")) >= len)
		return (-1);
	memcpy(buf, p, n);
	buf[n] = '\0';
	return (0);
}

const char *
sys_uevent_field(const char *buf, size_t n, const char *key)
{
	const char	*p, *e, *end = buf + n;
	size_t		 klen = strlen(key);

	for (p = buf; p < end; p = e + 1) {
		if ((e = memchr(p, '\0', (size_t)(end - p))) == NULL)
			break;
		if (strncmp(p, key, klen) == 0 && p[klen] == '=')
			return (p + klen + 1);
	}
	return ("");
}

int
sys_block_name(unsigned int maj, unsigned int min, char *out, size_t len)
{
	char		 path[sizeof("/sys/dev/block/4294967295:4294967295")];
	char		 link[PATH_MAX];
	const char	*base;
	ssize_t		 n;

	if (len > 0)
		out[0] = '\0';
	(void)snprintf(path, sizeof(path), "/sys/dev/block/%u:%u", maj, min);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[n] = '\0';
	if ((base = strrchr(link, '/')) == NULL)
		base = link;
	else
		base++;
	if (len == 0 || strlcpy(out, base, len) >= len) {
		if (len > 0)
			out[0] = '\0';
		return (-1);
	}
	return (0);
}

int
sys_disk_of(const char *sysroot, const char *name, char *out)
{
	char	p[PATH_MAX];

	return (snprintf(p, sizeof(p), "%s/%s/..", sysroot, name) <
	    (int)sizeof(p) && realpath(p, out) != NULL ? 0 : -1);
}

int
sys_render_minor(const char *sysroot, const char *addr)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[PATH_MAX], *e;
	long		 v;
	int		 minor = -1;

	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/drm", sysroot,
	    addr) >= (int)sizeof(p) || (d = opendir(p)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "renderD", 7) != 0)
			continue;
		errno = 0;
		v = strtol(de->d_name + 7, &e, 10);
		if (errno == 0 && e != de->d_name + 7 && *e == '\0' &&
		    v >= SYS_RENDER_MIN && v < SYS_RENDER_MAX) {
			minor = (int)v;
			break;
		}
	}
	(void)closedir(d);
	return (minor);
}

/*
 * The file sysroot/d/name copied to d/name under dir, 0444: one sysfs
 * attribute, a page at most.  0, or -1 with errno.
 */
static int
subset_copy(const char *sysroot, int dir, const char *d, const char *name)
{
	char	p[PATH_MAX], rel[PATH_MAX], buf[4096];
	ssize_t	n;
	int	in, out, ok;

	if (snprintf(rel, sizeof(rel), "%s/%s", d, name) >= (int)sizeof(rel) ||
	    snprintf(p, sizeof(p), "%s/%s", sysroot, rel) >= (int)sizeof(p)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	if ((in = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	n = read(in, buf, sizeof(buf));
	(void)close(in);
	if (n < 0 || (out = openat(dir, rel, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0444)) < 0)
		return (-1);
	ok = write(out, buf, (size_t)n) == n;
	(void)close(out);
	return (ok ? 0 : -1);
}

/*
 * The link sysroot/d/name made again at d/name under dir, its text the
 * same; when want is not NULL, the text must be it (else EINVAL).  0, or
 * -1 with errno.
 */
static int
subset_link(const char *sysroot, int dir, const char *d, const char *name,
    const char *want)
{
	char	p[PATH_MAX], rel[PATH_MAX], l[PATH_MAX];
	ssize_t	n;

	if (snprintf(rel, sizeof(rel), "%s/%s", d, name) >= (int)sizeof(rel) ||
	    snprintf(p, sizeof(p), "%s/%s", sysroot, rel) >= (int)sizeof(p)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	if ((n = readlink(p, l, sizeof(l) - 1)) <= 0)
		return (-1);
	l[n] = '\0';
	if (want != NULL && strcmp(l, want) != 0) {
		errno = EINVAL;
		return (-1);
	}
	return (symlinkat(l, dir, rel));
}

/* PCI attributes libdrm's device scan reads (parse_separate_sysfs_files). */
static const char *const	subset_attrs[] = {
	"uevent", "vendor", "device", "subsystem_vendor", "subsystem_device",
	"revision"
};

int
sys_gfx_subset(const char *sysroot, int minor, int dir, char *errbuf,
    size_t errlen)
{
	char		 ch[32], l[PATH_MAX], node[PATH_MAX], pci[PATH_MAX];
	char		 p[PATH_MAX], tail[32], dev[PATH_MAX];
	const char	*rel, *s;
	ssize_t		 n;
	size_t		 i;

	/*
	 * dev/char/226:N names the node's directory under devices/, its PCI
	 * device's directory above drm/: "../../devices/<pci>/drm/renderDN".
	 * Nothing but plain names on the way, so every copy below lands
	 * inside dir.
	 */
	(void)snprintf(ch, sizeof(ch), "dev/char/%d:%d", SYS_DRM_MAJOR,
	    minor);
	(void)snprintf(tail, sizeof(tail), "/drm/renderD%d", minor);
	if (snprintf(p, sizeof(p), "%s/%s", sysroot, ch) >= (int)sizeof(p) ||
	    (n = readlink(p, l, sizeof(l) - 1)) <= 0) {
		(void)snprintf(errbuf, errlen, "%s: no render node %d",
		    sysroot, minor);
		return (-1);
	}
	l[n] = '\0';
	rel = l + strlen("../../");
	if (strncmp(l, "../../devices/", 14) != 0 || strstr(rel, "/.") !=
	    NULL || strstr(rel, "//") != NULL || strlen(rel) <= strlen(tail) ||
	    strcmp(rel + strlen(rel) - strlen(tail), tail) != 0) {
		(void)snprintf(errbuf, errlen, "%s/%s: not a render node's "
		    "link: %s", sysroot, ch, l);
		return (-1);
	}
	(void)strlcpy(node, rel, sizeof(node));
	(void)strlcpy(pci, rel, sizeof(pci));
	pci[strlen(pci) - strlen(tail)] = '\0';
	s = strrchr(pci, '/') + 1;
	(void)snprintf(dev, sizeof(dev), "../../../%s", s);

	if (mkdir_beneath(dir, node, 0755) != 0 ||
	    mkdir_beneath(dir, "dev/char", 0755) != 0 ||
	    symlinkat(l, dir, ch) != 0)
		goto fail;
	/*
	 * A platform device's node, the gfx VM's slot device
	 * (doc/design-gfx-vm.md, decision 48): virtio_gpu makes the
	 * virtio-mmio platform device its parent,
	 * "devices/platform/<name>/drm/renderDN".  libdrm reads its
	 * subsystem link and its uevent for the bus name (xf86drm.c,
	 * drmParseSubsystemType, drmParseOFBusInfo): those, and nothing of a
	 * PCI device's.
	 */
	if (strncmp(pci, "devices/platform/", 17) == 0 &&
	    strchr(pci + 17, '/') == NULL) {
		if (subset_copy(sysroot, dir, pci, "uevent") != 0)
			goto fail;
	} else
		for (i = 0; i < sizeof(subset_attrs) / sizeof(subset_attrs[0]);
		    i++)
			if (subset_copy(sysroot, dir, pci, subset_attrs[i]) != 0)
				goto fail;
	/* The node's device link names its device's directory above it. */
	if (subset_link(sysroot, dir, pci, "subsystem", NULL) != 0 ||
	    subset_copy(sysroot, dir, node, "uevent") != 0 ||
	    subset_link(sysroot, dir, node, "device", dev) != 0)
		goto fail;
	return (0);
fail:
	(void)snprintf(errbuf, errlen, "%s: render node %d's subset: %s",
	    sysroot, minor, strerror(errno));
	return (-1);
}
