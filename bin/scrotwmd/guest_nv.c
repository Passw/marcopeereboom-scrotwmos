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
 * guest_nv -- PID 1's part of NVIDIA's stack in a VM with a whole
 * NVIDIA GPU (guest_nv.h): the glibc compositor held across the switch,
 * the version check, the device files.
 *
 * The root is the guest's to write, so nothing of it is read to decide:
 * each name is looked up under the root's own root, the library by no
 * link at all, and what PID 1 trusts of the driver is the kernel's own
 * word in proc.  NVIDIA's driver makes no device files in devtmpfs, and
 * the root is mounted nosuid, so its setuid nvidia-modprobe could not;
 * PID 1 makes them, the session user's alone, before it drops.
 */

#include "bin/scrotwmd/guest_nv.h"
#include "bin/scrotwmd/guest.h"
#include "lib/libcompat/strl.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#include <linux/openat2.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
gnv_say(const char *what, const char *why, int e)
{
	char	line[2 * GNV_LINE];

	if (e != 0)
		(void)snprintf(line, sizeof(line), "gpu: %s: %s: errno %d\n",
		    what, why, e);
	else
		(void)snprintf(line, sizeof(line), "gpu: %s: %s\n", what, why);
	guest_say(line);
}

/* path in oldroot held, by no link, when it is a regular file. */
static int
take_file(int oldroot, const char *path, const char *what)
{
	struct stat	st;
	char		why[GNV_LINE];
	int		fd;

	fd = openat(oldroot, path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1) {
		if (errno != ENOENT)
			gnv_say(what, path, errno);
		return (-1);
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)snprintf(why, sizeof(why), "%s is not a file", path);
		gnv_say(what, why, 0);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
gnv_take(int oldroot)
{
	return (take_file(oldroot, GNV_COMPOSITOR,
	    "no compositor on NVIDIA's stack"));
}

int
gnv_probe_take(int oldroot)
{
	return (take_file(oldroot, GNV_PROBE, "no compute proof"));
}

/* path under root, by openat2 in the root with how's resolve. */
static int
gnv_lookup(int root, const char *path, uint64_t flags, uint64_t resolve)
{
	struct open_how	how;

	memset(&how, 0, sizeof(how));
	how.flags = flags | O_CLOEXEC;
	how.resolve = resolve | RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS;
	return ((int)syscall(SYS_openat2, root, path, &how, sizeof(how)));
}

/*
 * The version in proc's line: its first word of digits and dots, with a
 * dot in it.  0, or -1.
 */
static int
gnv_version(const char *line, char *ver, size_t len)
{
	const char	*p = line, *w;
	size_t		 n, i;
	int		 dot;

	while (*p != '\0' && *p != '\n') {
		while (*p != '\n' && isspace((unsigned char)*p))
			p++;
		for (w = p, n = 0; *p != '\0' && !isspace((unsigned char)*p);
		    p++)
			n++;
		for (i = 0, dot = 0; i < n; i++) {
			if (w[i] == '.')
				dot = 1;
			else if (!isdigit((unsigned char)w[i]))
				break;
		}
		if (n > 0 && i == n && dot && isdigit((unsigned char)w[0]) &&
		    n < len) {
			memcpy(ver, w, n);
			ver[n] = '\0';
			return (0);
		}
	}
	return (-1);
}

int
gnv_libs(int proc, int root, char *ver, size_t len)
{
	struct stat	st;
	char		buf[512], path[GNV_LINE];
	ssize_t		n;
	int		fd;

	if ((fd = openat(proc, GNV_VERSION, O_RDONLY | O_CLOEXEC)) == -1) {
		gnv_say("no NVIDIA driver", "/proc/" GNV_VERSION, errno);
		return (-1);
	}
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n > 0)
		buf[n] = '\0';
	if (n <= 0 || gnv_version(buf, ver, len < GNV_VERSION_MAX ? len :
	    GNV_VERSION_MAX) != 0) {
		gnv_say("no NVIDIA driver", "its version unreadable", 0);
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "%s%s", GNV_EGL, ver);
	fd = gnv_lookup(root, path, O_PATH, RESOLVE_NO_SYMLINKS);
	if (fd == -1 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		gnv_say("the root's NVIDIA libraries are not the driver's",
		    path, fd == -1 ? errno : 0);
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

int
gnv_maps(int proc, int root, pid_t pid)
{
	static char	seen[32][GNV_LINE];
	struct stat	st;
	FILE		*f;
	char		 name[32], line[512], *path, *nl;
	long long	 kib;
	int		 fd, lib, i, n = 0;

	(void)snprintf(name, sizeof(name), "%d/maps", (int)pid);
	if ((fd = openat(proc, name, O_RDONLY | O_CLOEXEC)) == -1 ||
	    (f = fdopen(fd, "r")) == NULL) {
		gnv_say("the compositor's maps unread", name, errno);
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if ((nl = strchr(line, '\n')) != NULL)
			*nl = '\0';
		if ((path = strchr(line, '/')) == NULL ||
		    strstr(path, "nvidia") == NULL)
			continue;
		for (i = 0; i < n; i++)
			if (strcmp(seen[i], path) == 0)
				break;
		if (i < n || n >= 32 || strlen(path) >= GNV_LINE)
			continue;
		(void)strlcpy(seen[n++], path, GNV_LINE);
		kib = -1;
		if ((lib = gnv_lookup(root, path, O_PATH, 0)) != -1) {
			if (fstat(lib, &st) == 0)
				kib = (long long)(st.st_size >> 10);
			(void)close(lib);
		}
		(void)snprintf(line, sizeof(line), "gpu: the compositor maps "
		    "%s, %lld KiB\n", path, kib);
		guest_say(line);
	}
	(void)fclose(f);
	return (n);
}

int
gnv_check(int proc, int root, char *ver, size_t len)
{
	char	path[GNV_LINE];
	int	fd;

	if (gnv_libs(proc, root, ver, len) != 0)
		return (-1);
	(void)snprintf(path, sizeof(path), "%s%s", GNV_FIRMWARE, ver);
	fd = gnv_lookup(root, path, O_PATH | O_DIRECTORY, 0);
	if (fd == -1) {
		gnv_say("no firmware of the driver's version", path, errno);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

int
gnv_loads(int gnv)
{
	static char	 name[] = "scrotwmd";
	static char	 trace[] = "LD_TRACE_LOADED_OBJECTS=1";
	char		*argv[] = { name, NULL }, *envp[] = { trace, NULL };
	FILE		*f;
	char		 line[GNV_LINE], *end;
	pid_t		 pid;
	int		 p[2], st = -1, missing = 0;

	if (pipe2(p, O_CLOEXEC) != 0) {
		gnv_say("the compositor's libraries unread", "pipe", errno);
		return (-1);
	}
	if ((pid = fork()) == -1) {
		gnv_say("the compositor's libraries unread", "fork", errno);
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		if (dup2(p[1], STDOUT_FILENO) != -1)
			(void)fexecve(gnv, argv, envp);
		_exit(127);
	}
	(void)close(p[1]);
	if ((f = fdopen(p[0], "r")) == NULL)
		(void)close(p[0]);
	while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
		if ((end = strstr(line, " => not found")) == NULL)
			continue;
		*end = '\0';
		if (!missing++)
			gnv_say("the compositor's library is not in the root",
			    line + strspn(line, " \t"), 0);
	}
	if (f != NULL)
		(void)fclose(f);
	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		continue;
	if (missing)
		return (-1);
	if (st != 0) {
		gnv_say("the compositor does not load", "its loader", 0);
		return (-1);
	}
	return (0);
}

/* s, without its newline, into sys's path; 0, or -1. */
static int
gnv_put(int sys, const char *path, const char *s)
{
	ssize_t	n;
	int	fd;

	if ((fd = openat(sys, path, O_WRONLY | O_CLOEXEC)) == -1)
		return (-1);
	n = write(fd, s, strlen(s));
	(void)close(fd);
	return (n == (ssize_t)strlen(s) ? 0 : -1);
}

/* The name of the driver bound to addr, "" for none. */
static void
gnv_driver(int sys, const char *addr, char *drv, size_t len)
{
	char		path[PATH_MAX], link[GNV_LINE], *base;
	ssize_t		n;

	drv[0] = '\0';
	(void)snprintf(path, sizeof(path), GNV_PCI "/%s/driver", addr);
	if ((n = readlinkat(sys, path, link, sizeof(link) - 1)) <= 0)
		return;
	link[n] = '\0';
	base = strrchr(link, '/');
	(void)strlcpy(drv, base != NULL ? base + 1 : link, len);
}

/* 1 when addr is an NVIDIA display device. */
static int
gnv_is_gpu(int sys, const char *addr)
{
	char	path[PATH_MAX], b[16];
	ssize_t	n;
	int	fd, i, is = 1;
	static const struct {
		const char	*name, *want;
	} id[] = { { "vendor", "0x10de" }, { "class", "0x03" } };

	for (i = 0; i < 2 && is; i++) {
		(void)snprintf(path, sizeof(path), GNV_PCI "/%s/%s", addr,
		    id[i].name);
		if ((fd = openat(sys, path, O_RDONLY | O_CLOEXEC)) == -1)
			return (0);
		n = read(fd, b, sizeof(b) - 1);
		(void)close(fd);
		b[n > 0 ? n : 0] = '\0';
		is = strncmp(b, id[i].want, strlen(id[i].want)) == 0;
	}
	return (is);
}

int
gnv_nouveau(int sys)
{
	struct dirent	*e;
	DIR		*d;
	char		 path[PATH_MAX], drv[32];
	int		 fd, moved = 0, bad = 0;

	if ((fd = openat(sys, GNV_PCI, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) == -1 || (d = fdopendir(fd)) == NULL) {
		gnv_say("no nouveau", GNV_PCI, errno);
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || !gnv_is_gpu(sys, e->d_name))
			continue;
		moved++;
		gnv_driver(sys, e->d_name, drv, sizeof(drv));
		if (strcmp(drv, "nouveau") == 0)
			continue;
		(void)snprintf(path, sizeof(path), GNV_PCI "/%s/driver_override",
		    e->d_name);
		if (gnv_put(sys, path, "nouveau") != 0) {
			bad++;
			continue;
		}
		if (drv[0] != '\0') {
			(void)snprintf(path, sizeof(path),
			    "bus/pci/drivers/%s/unbind", drv);
			(void)gnv_put(sys, path, e->d_name);
		}
		(void)gnv_put(sys, "bus/pci/drivers_probe", e->d_name);
		gnv_driver(sys, e->d_name, drv, sizeof(drv));
		if (strcmp(drv, "nouveau") != 0) {
			gnv_say("nouveau did not take the GPU", e->d_name, 0);
			bad++;
		}
	}
	(void)closedir(d);
	if (moved == 0)
		gnv_say("no nouveau", "no NVIDIA GPU", 0);
	return (moved == 0 || bad != 0 ? -1 : 0);
}

int
gnv_nvk(int root)
{
	int	fd;

	fd = gnv_lookup(root, GNV_NVK, O_PATH, 0);
	if (fd == -1) {
		gnv_say("no nouveau", "the root has no " GNV_NVK, errno);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

/* The major of the character device name in proc's GNV_DEVICES, or 0. */
static unsigned int
gnv_major(int proc, const char *name)
{
	FILE		*f;
	char		 line[128], dev[64];
	unsigned int	 major = 0, m;
	int		 fd, chr = 0;

	if ((fd = openat(proc, GNV_DEVICES, O_RDONLY | O_CLOEXEC)) == -1 ||
	    (f = fdopen(fd, "r")) == NULL) {
		if (fd != -1)
			(void)close(fd);
		return (0);
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strcmp(line, "Character devices:\n") == 0)
			chr = 1;
		else if (line[0] == '\n')
			chr = 0;
		else if (chr && sscanf(line, "%u %63s", &m, dev) == 2 &&
		    strcmp(dev, name) == 0) {
			major = m;
			break;
		}
	}
	(void)fclose(f);
	return (major);
}

int
gnv_devices(int proc, struct gnv_node *nodes, size_t max, int compute)
{
	DIR		*d;
	struct dirent	*e;
	unsigned int	 major, uvm;
	size_t		 n = 0, gpus = 0;
	int		 fd;

	if (max < 4 || (major = gnv_major(proc, "nvidia")) == 0) {
		gnv_say("no NVIDIA device files", "no nvidia in /proc/"
		    GNV_DEVICES, 0);
		return (-1);
	}
	if ((fd = openat(proc, GNV_GPUS, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) == -1 || (d = fdopendir(fd)) == NULL) {
		gnv_say("no NVIDIA device files", "/proc/" GNV_GPUS, errno);
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			gpus++;
	(void)closedir(d);
	if (gpus == 0 || gpus > GNV_GPUS_MAX || gpus + 4 > max) {
		gnv_say("no NVIDIA device files", gpus == 0 ? "no GPU in /proc/"
		    GNV_GPUS : "more GPUs than GNV_GPUS_MAX", 0);
		return (-1);
	}
	(void)strlcpy(nodes[n].name, "nvidiactl", sizeof(nodes[n].name));
	nodes[n].major = major;
	nodes[n++].minor = GNV_CTL_MINOR;
	(void)strlcpy(nodes[n].name, "nvidia-modeset", sizeof(nodes[n].name));
	nodes[n].major = major;
	nodes[n++].minor = GNV_MODESET_MINOR;
	for (; gpus > 0; gpus--, n++) {
		(void)snprintf(nodes[n].name, sizeof(nodes[n].name), "nvidia%zu",
		    n - 2);
		nodes[n].major = major;
		nodes[n].minor = (unsigned int)(n - 2);
	}
	if (!compute)
		return ((int)n);
	if ((uvm = gnv_major(proc, "nvidia-uvm")) == 0) {
		gnv_say("no uvm device files", "compute asked, no nvidia-uvm "
		    "in /proc/" GNV_DEVICES, 0);
		return ((int)n);
	}
	(void)strlcpy(nodes[n].name, "nvidia-uvm", sizeof(nodes[n].name));
	nodes[n].major = uvm;
	nodes[n++].minor = GNV_UVM_MINOR;
	(void)strlcpy(nodes[n].name, "nvidia-uvm-tools", sizeof(nodes[n].name));
	nodes[n].major = uvm;
	nodes[n++].minor = GNV_UVM_TOOLS_MINOR;
	return ((int)n);
}

int
gnv_uvm_nodes(const struct gnv_node *nodes, int n)
{
	int	i, c = 0;

	for (i = 0; i < n; i++)
		if (strncmp(nodes[i].name, "nvidia-uvm", 10) == 0)
			c++;
	return (c);
}

int
gnv_nodes(int dev, const struct gnv_node *nodes, int n, uid_t uid,
    gid_t gid)
{
	struct stat	st;
	dev_t		rdev;
	int		i;

	for (i = 0; i < n; i++) {
		rdev = makedev(nodes[i].major, nodes[i].minor);
		if (mknodat(dev, nodes[i].name, S_IFCHR | 0600, rdev) != 0 &&
		    (errno != EEXIST || fstatat(dev, nodes[i].name, &st,
		    AT_SYMLINK_NOFOLLOW) != 0 || !S_ISCHR(st.st_mode) ||
		    st.st_rdev != rdev)) {
			gnv_say("NVIDIA device file not made", nodes[i].name,
			    errno);
			return (-1);
		}
		if (fchownat(dev, nodes[i].name, uid, gid,
		    AT_SYMLINK_NOFOLLOW) != 0 ||
		    fchmodat(dev, nodes[i].name, 0600, 0) != 0) {
			gnv_say("NVIDIA device file not given", nodes[i].name,
			    errno);
			return (-1);
		}
	}
	return (0);
}
