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

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>

#include <linux/btrfs.h>	/* BTRFS_IOC_FS_INFO */
#include <linux/magic.h>	/* BTRFS_SUPER_MAGIC */

#include <ctype.h>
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

int
sys_text(const char *dir, const char *file, char *buf, size_t len)
{
	size_t	n;

	if (sys_line(dir, file, buf, len) != 0)
		return (-1);
	for (n = strlen(buf); n > 0 && buf[n - 1] == ' '; n--)
		buf[n - 1] = '\0';
	/* A device names itself: no escape reaches a screen. */
	for (n = 0; buf[n] != '\0'; n++)
		if (buf[n] < 0x20 || buf[n] > 0x7e)
			buf[n] = '?';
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
sys_link_base(const char *path, char *buf, size_t len)
{
	char	 to[PATH_MAX];
	char	*b;
	ssize_t	 n;

	if ((n = readlink(path, to, sizeof(to) - 1)) < 0)
		return (-1);
	to[n] = '\0';
	b = strrchr(to, '/');
	return (strlcpy(buf, b != NULL ? b + 1 : to, len) < len ? 0 : -1);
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
sys_under(unsigned int maj, unsigned int min, char *out, size_t len)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[PATH_MAX], one[NAME_MAX + 1], pt[NAME_MAX + 1];
	int		 depth, all, parts;

	if (sys_block_name(maj, min, out, len) != 0)
		return (-1);
	for (depth = 0; depth <= SYS_MAP_DEPTH; depth++) {
		(void)snprintf(p, sizeof(p), "/sys/class/block/%s/slaves", out);
		if ((d = opendir(p)) == NULL)
			return (0);		/* a partition has none */
		all = parts = 0;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			if (all++ == 0)
				(void)strlcpy(one, de->d_name, sizeof(one));
			(void)snprintf(p, sizeof(p),
			    "/sys/class/block/%s/partition", de->d_name);
			if (access(p, F_OK) == 0 && parts++ == 0)
				(void)strlcpy(pt, de->d_name, sizeof(pt));
		}
		(void)closedir(d);
		if (all == 0)
			return (0);		/* a whole disk */
		/* A mapping's one slave; of a join, its one partition. */
		if (all > 1 && parts != 1)
			return (-1);
		if (strlcpy(out, all == 1 ? one : pt, len) >= len)
			return (-1);
	}
	return (-1);
}

int
sys_not_disk(const char *name)
{
	static const char *const	pfx[] = {
		"loop", "ram", "zram", "dm-", "md", "nbd", "sr", "fd",
	};
	size_t				i;

	for (i = 0; i < sizeof(pfx) / sizeof(pfx[0]); i++)
		if (strncmp(name, pfx[i], strlen(pfx[i])) == 0)
			return (1);
	return (0);
}

int
sys_disk_of(const char *sysroot, const char *name, char *out)
{
	char	p[PATH_MAX];

	return (snprintf(p, sizeof(p), "%s/%s/..", sysroot, name) <
	    (int)sizeof(p) && realpath(p, out) != NULL ? 0 : -1);
}

/*
 * dev's disks into out from *n on (sys_fd_disks), depth the chain's
 * length so far: a mapping walked into its slaves, a loop device into
 * its backing file's device, a partition up to its disk.
 */
static int
dev_disks(dev_t dev, char out[][PATH_MAX], size_t max, size_t *n,
    int depth)
{
	struct dirent	*de;
	struct stat	 sb;
	DIR		*d;
	char		 dir[sizeof("/sys/class/block/") + NAME_MAX];
	char		 p[PATH_MAX], name[NAME_MAX + 1], line[PATH_MAX];
	unsigned int	 maj, min;
	int		 rc = 0, any = 0;

	if (depth > 8)
		return (-1);
	if (sys_block_name(major(dev), minor(dev), name, sizeof(name)) != 0)
		return (0);		/* no block device: no disk */
	(void)snprintf(dir, sizeof(dir), "/sys/class/block/%s", name);
	(void)snprintf(p, sizeof(p), "%s/slaves", dir);
	if ((d = opendir(p)) != NULL) {
		while (rc == 0 && (de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			any = 1;
			(void)snprintf(p, sizeof(p), "/sys/class/block/%s",
			    de->d_name);
			if (sys_line(p, "dev", line, sizeof(line)) != 0 ||
			    sscanf(line, "%u:%u", &maj, &min) != 2)
				rc = -1;
			else
				rc = dev_disks(makedev(maj, min), out, max, n,
				    depth + 1);
		}
		(void)closedir(d);
		if (any || rc != 0)
			return (rc);
	}
	if (sys_line(dir, "loop/backing_file", line, sizeof(line)) == 0 &&
	    line[0] != '\0')
		return (stat(line, &sb) == 0 ? dev_disks(sb.st_dev, out, max,
		    n, depth + 1) : -1);
	/* A partition's is its device's: a loop's or a mapping's walked. */
	(void)snprintf(p, sizeof(p), "%s/partition", dir);
	if (access(p, F_OK) == 0) {
		if (sys_disk_of("/sys/class/block", name, line) != 0 ||
		    sys_line(line, "dev", p, sizeof(p)) != 0 ||
		    sscanf(p, "%u:%u", &maj, &min) != 2)
			return (-1);
		return (dev_disks(makedev(maj, min), out, max, n, depth + 1));
	}
	if (realpath(dir, line) == NULL)
		return (-1);
	for (maj = 0; maj < *n; maj++)
		if (strcmp(out[maj], line) == 0)
			return (0);
	if (*n >= max)
		return (-1);
	(void)strlcpy(out[(*n)++], line, PATH_MAX);
	return (0);
}

/* A btrfs's members (fd on it), each walked by dev_disks.  0, or -1. */
static int
btrfs_disks(int fd, char out[][PATH_MAX], size_t max, size_t *n)
{
	struct btrfs_ioctl_fs_info_args	 fi;
	struct dirent			*de;
	DIR				*d;
	char				 p[PATH_MAX], line[32];
	unsigned int			 maj, min;
	int				 rc = 0, any = 0, i, rfd;

	/* The ioctl needs an open file, not an O_PATH one: its own. */
	memset(&fi, 0, sizeof(fi));
	if ((rfd = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	i = ioctl(rfd, BTRFS_IOC_FS_INFO, &fi);
	(void)close(rfd);
	if (i != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "/sys/fs/btrfs/");
	for (i = 0; i < BTRFS_FSID_SIZE; i++)
		(void)snprintf(p + strlen(p), sizeof(p) - strlen(p), "%s%02x",
		    i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "",
		    fi.fsid[i]);
	(void)strlcat(p, "/devices", sizeof(p));
	if ((d = opendir(p)) == NULL)
		return (-1);
	while (rc == 0 && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		any = 1;
		(void)snprintf(p, sizeof(p), "/sys/class/block/%s",
		    de->d_name);
		if (sys_line(p, "dev", line, sizeof(line)) != 0 ||
		    sscanf(line, "%u:%u", &maj, &min) != 2)
			rc = -1;
		else
			rc = dev_disks(makedev(maj, min), out, max, n, 1);
	}
	(void)closedir(d);
	return (any ? rc : -1);
}

int
sys_fd_disks(int fd, char out[][PATH_MAX], size_t max, size_t *n)
{
	struct statfs	sf;
	struct stat	sb;

	*n = 0;
	if (fstatfs(fd, &sf) != 0)
		return (-1);
	/* A btrfs's own device is no block device: its members are. */
	if (sf.f_type == BTRFS_SUPER_MAGIC)
		return (btrfs_disks(fd, out, max, n));
	if (fstat(fd, &sb) != 0)
		return (-1);
	return (dev_disks(sb.st_dev, out, max, n, 0));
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

int
sys_iommu(const char *sysroot)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[PATH_MAX];
	int		 on = 0;

	if (snprintf(p, sizeof(p), "%s/kernel/iommu_groups", sysroot) >=
	    (int)sizeof(p) || (d = opendir(p)) == NULL)
		return (0);
	while (!on && (de = readdir(d)) != NULL)
		on = de->d_name[0] != '.';
	(void)closedir(d);
	return (on);
}

int
sys_usb_port_ok(const char *s)
{
	size_t	n = strlen(s);

	return (n > 2 && n < SYS_USB_PORT && isdigit((unsigned char)s[0]) &&
	    strspn(s, "0123456789-.") == n && strchr(s, '-') ==
	    strrchr(s, '-') && strchr(s, '-') != NULL && strstr(s, "-.") ==
	    NULL && strstr(s, "..") == NULL && s[n - 1] != '-' &&
	    s[n - 1] != '.');
}

int
sys_usb_under(const char *sysroot, const char *addr,
    char port[][SYS_USB_PORT], size_t max, size_t *n)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[PATH_MAX], real[PATH_MAX], dev[PATH_MAX];
	size_t		 len;
	int		 rv = 0;

	*n = 0;
	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", sysroot, addr) >=
	    (int)sizeof(p) || realpath(p, real) == NULL ||
	    snprintf(p, sizeof(p), "%s/bus/usb/devices", sysroot) >=
	    (int)sizeof(p) || (d = opendir(p)) == NULL)
		return (-1);
	len = strlen(real);
	while ((errno = 0, de = readdir(d)) != NULL) {
		if (!sys_usb_port_ok(de->d_name))
			continue;
		/* One whose path does not resolve may be under it. */
		if (snprintf(p, sizeof(p), "%s/bus/usb/devices/%s", sysroot,
		    de->d_name) >= (int)sizeof(p) || realpath(p, dev) == NULL)
			rv = -1;
		else if (strncmp(dev, real, len) == 0 && dev[len] == '/') {
			if (*n < max)
				(void)strlcpy(port[*n], de->d_name,
				    SYS_USB_PORT);
			(*n)++;
		}
	}
	/* A list cut short may hide one. */
	if (errno != 0)
		rv = -1;
	(void)closedir(d);
	return (rv);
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
	 * A platform device's node, the gfx VM's slot device: virtio_gpu
	 * makes the virtio-mmio platform device its parent,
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

int
sys_whole_disk(const char *sysroot, const char *name)
{
	char	p[PATH_MAX];

	return (name[0] != '.' && (strncmp(name, "loop", 4) == 0 ||
	    !sys_not_disk(name)) && snprintf(p, sizeof(p), "%s/%s/partition",
	    sysroot, name) < (int)sizeof(p) && access(p, F_OK) != 0);
}
