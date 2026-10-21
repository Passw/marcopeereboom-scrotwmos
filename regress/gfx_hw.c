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
 * gfx_hw -- the box's Intel display GPU, and vmm-gfx's root on it, for
 * the tests that drive the real vmm-gfx (gfx_hw.h).
 */

#include "lib/libsession/sysfs.h"
#include "regress/gfx_hw.h"

#include <sys/mount.h>
#include <sys/stat.h>

#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
gfx_hw_find(char *node, size_t size, uint32_t *device_id)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[512], l[512];
	FILE		*f;
	ssize_t		 n;
	unsigned int	 id;

	node[0] = '\0';
	if ((d = opendir("/sys/class/drm")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "renderD", 7) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/sys/class/drm/%s/device/driver",
		    de->d_name);
		if ((n = readlink(p, l, sizeof(l) - 1)) <= 0)
			continue;
		l[n] = '\0';
		if (strcmp(strrchr(l, '/') != NULL ? strrchr(l, '/') + 1 : l,
		    "i915") != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/sys/class/drm/%s/device/device",
		    de->d_name);
		if ((f = fopen(p, "r")) == NULL)
			continue;
		if (fscanf(f, "%x", &id) == 1) {
			*device_id = id;
			(void)snprintf(node, size, "/dev/dri/%s", de->d_name);
		}
		(void)fclose(f);
		if (node[0] != '\0')
			break;
	}
	(void)closedir(d);
	return (node[0] != '\0' ? 0 : -1);
}

static int
write_file(const char *path, const char *s)
{
	int	fd, ok;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) == -1)
		return (-1);
	ok = write(fd, s, strlen(s)) == (ssize_t)strlen(s);
	(void)close(fd);
	return (ok ? 0 : -1);
}

int
gfx_hw_root(const char *node, int all, int proc)
{
	char	map[64], err[256];
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd, minor;

	/*
	 * Root, as in the gfx VM, whose kernel has no user namespaces
	 * (kernel/gfxvm.fragment): a mount namespace alone.
	 */
	if (uid == 0) {
		if (unshare(CLONE_NEWNS) != 0)
			return (-1);
	} else {
		if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
			return (-1);
		(void)snprintf(map, sizeof(map), "%u %u 1", (unsigned)uid,
		    (unsigned)uid);
		if (write_file("/proc/self/setgroups", "deny") != 0 ||
		    write_file("/proc/self/uid_map", map) != 0)
			return (-1);
		(void)snprintf(map, sizeof(map), "%u %u 1", (unsigned)gid,
		    (unsigned)gid);
		if (write_file("/proc/self/gid_map", map) != 0)
			return (-1);
	}
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (-1);
	if (!all) {
		if (mount("none", "/tmp", "tmpfs", 0, NULL) != 0 ||
		    (fd = open("/tmp/node", O_CREAT | O_WRONLY | O_CLOEXEC,
		    0600)) == -1)
			return (-1);
		(void)close(fd);
		if (mount(node, "/tmp/node", NULL, MS_BIND, NULL) != 0 ||
		    mount("none", "/dev/dri", "tmpfs", 0, NULL) != 0 ||
		    (fd = open(node, O_CREAT | O_WRONLY | O_CLOEXEC, 0600)) ==
		    -1)
			return (-1);
		(void)close(fd);
		if (mount("/tmp/node", node, NULL, MS_BIND, NULL) != 0)
			return (-1);
		/* The subset, made under /tmp from the host's /sys, moved. */
		minor = atoi(node + strlen("/dev/dri/renderD"));
		if (mkdir("/tmp/sys", 0755) != 0 ||
		    mount("none", "/tmp/sys", "tmpfs", 0, NULL) != 0 ||
		    (fd = open("/tmp/sys", O_RDONLY | O_DIRECTORY |
		    O_CLOEXEC)) == -1)
			return (-1);
		if (sys_gfx_subset("/sys", minor, fd, err, sizeof(err)) != 0) {
			fprintf(stderr, "gfx_hw_root: %s\n", err);
			(void)close(fd);
			return (-1);
		}
		(void)close(fd);
		if (mount("/tmp/sys", "/sys", NULL, MS_MOVE, NULL) != 0 ||
		    mount(NULL, "/sys", NULL, MS_REMOUNT | MS_RDONLY, NULL) !=
		    0)
			return (-1);
	}
	return (proc ? 0 : mount("none", "/proc", "tmpfs", MS_RDONLY, NULL));
}
