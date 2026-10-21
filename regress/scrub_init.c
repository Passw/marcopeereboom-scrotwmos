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
 * scrub_init -- the outer VM's /init for test_scrub_boot.sh (make
 * check-scrub; doc/design-gpu-scrub.md, "check-scrub").  Never shipped.
 * As root it mounts what the monitor has, holds the ivshmem device as PID
 * 1 holds a GPU (driver_override pci-stub, no driver), and runs the
 * monitor's scrub routine on it once a leg, as regress/scrub_drive from
 * the suite's tree in /tree, whose index each leg puts in place: the
 * index of that leg's test image, signed with the suite's key; for
 * "signature" another key's, and for "digest" the suite's over a blob
 * one byte off.  The card's ROM record is the test world's, in /tmp/gpu:
 * a first leg, "record", finds none, and the routine (scrub_drive -a)
 * records what its probe read, as the owner's approval does; every leg
 * after reads it and is approved, so the scrub runs.  Each leg says
 *
 *	scrubinit: <leg> begin
 *	scrubinit: <leg> exit <code>
 *	scrubinit: <leg> override <driver_override> driver <driver or none>
 *	scrubinit: <leg> end
 *
 * with the routine's own lines between, and the script reads them off
 * the serial console.  The clean leg runs last, so the device's memory
 * holds its pattern when L1 powers off.  Static.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SI_VENDOR	"0x1af4"	/* ivshmem-plain, Red Hat's */
#define SI_DEVICE	"0x1110"
#define SI_SIZE		"67108864"	/* its memory, 64 MiB: the row's */
#define SI_TREE		"/tree"
#define SI_KDIR		SI_TREE "/build/kernel"
#define SI_GPU		"/tmp/gpu"	/* the ROM record's, the test world's */

static void
off(void)
{
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static int
put(const char *path, const char *s)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = write(fd, s, strlen(s));
	(void)close(fd);
	return (n == (ssize_t)strlen(s) ? 0 : -1);
}

/* A sysfs file's first line into buf, its newline cut: "" for none. */
static void
line_of(const char *path, char *buf, size_t len)
{
	FILE	*f;

	buf[0] = '\0';
	if ((f = fopen(path, "re")) == NULL)
		return;
	if (fgets(buf, (int)len, f) == NULL)
		buf[0] = '\0';
	(void)fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
}

static void
setup(void)
{
	int	fd;

	(void)mkdir("/dev", 0755);
	(void)mkdir("/sys", 0755);
	(void)mkdir("/proc", 0755);
	(void)mkdir("/tmp", 01777);
	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	if ((fd = open("/dev/console", O_RDWR)) >= 0) {
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			(void)close(fd);
	}
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    mount("proc", "/proc", "proc", 0, NULL) != 0 ||
	    mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0) {
		printf("scrubinit: FAIL mount: %s\n", strerror(errno));
		off();
	}
	(void)put("/sys/fs/cgroup/cgroup.subtree_control", "+cpu +memory "
	    "+pids");
	(void)put("/proc/sys/kernel/printk", "1");
}

/* The ivshmem device's address into addr, its root port's into rp. */
static int
find(char *addr, char *rp, size_t len)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[512], v[32], link[512], *s;
	ssize_t		 n;

	if ((d = opendir("/sys/bus/pci/devices")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor",
		    de->d_name);
		line_of(p, v, sizeof(v));
		if (strcmp(v, SI_VENDOR) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device",
		    de->d_name);
		line_of(p, v, sizeof(v));
		if (strcmp(v, SI_DEVICE) != 0)
			continue;
		if (strlen(de->d_name) >= len) {
			(void)closedir(d);
			return (-1);
		}
		memcpy(addr, de->d_name, strlen(de->d_name) + 1);
		(void)closedir(d);
		/* Its parent in the device path: the root port. */
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s", addr);
		if ((n = readlink(p, link, sizeof(link) - 1)) <= 0)
			return (-1);
		link[n] = '\0';
		if ((s = strrchr(link, '/')) == NULL)
			return (-1);
		*s = '\0';
		if ((s = strrchr(link, '/')) == NULL)
			return (-1);
		(void)snprintf(rp, len, "%s", s + 1);
		return (0);
	}
	(void)closedir(d);
	return (-1);
}

/* addr held as PID 1 holds a GPU: override pci-stub, no driver. */
static int
hold(const char *addr, int *group)
{
	char	p[512], link[512], *s, *e;
	ssize_t	n;
	long	g;

	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver_override",
	    addr);
	if (put(p, "pci-stub") != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver/unbind",
	    addr);
	(void)put(p, addr);
	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver", addr);
	if (readlink(p, link, sizeof(link) - 1) > 0)
		return (-1);		/* still bound */
	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/iommu_group",
	    addr);
	if ((n = readlink(p, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[n] = '\0';
	if ((s = strrchr(link, '/')) == NULL)
		return (-1);
	errno = 0;
	g = strtol(s + 1, &e, 10);
	if (errno != 0 || e == s + 1 || *e != '\0' || g < 0 || g > 65535)
		return (-1);
	*group = (int)g;
	return (0);
}

/* src copied over dst, whole: 0, or -1. */
static int
copy(const char *src, const char *dst)
{
	char	buf[4096];
	ssize_t	n;
	int	in, out, rc = 0;

	if ((in = open(src, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	if ((out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) < 0) {
		(void)close(in);
		return (-1);
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n)
			rc = -1;
	if (n < 0)
		rc = -1;
	(void)close(in);
	if (close(out) != 0)
		rc = -1;
	return (rc);
}

/*
 * One leg: its index in place, the routine run on the record in SI_GPU
 * (approve: the test world records what the probe reads), the card read
 * back.
 */
static void
leg(const char *name, const char *addr, const char *rp, int group,
    int approve)
{
	char	src[256], g[16], ov[64], p[512], link[512], *drv;
	char	*argv[20];
	pid_t	pid;
	ssize_t	n;
	int	st, i = 0;

	printf("scrubinit: %s begin\n", name);
	fflush(stdout);
	(void)snprintf(src, sizeof(src), SI_KDIR "/index.%s", name);
	(void)snprintf(p, sizeof(p), SI_KDIR "/index.%s.sig", name);
	if (copy(src, SI_KDIR "/index") != 0 ||
	    copy(p, SI_KDIR "/index.sig") != 0) {
		printf("scrubinit: %s FAIL no index %s\n", name, src);
		printf("scrubinit: %s end\n", name);
		return;
	}
	(void)snprintf(g, sizeof(g), "%d", group);
	argv[i++] = (char *)SI_TREE "/bin/scrub_drive";
	argv[i++] = (char *)"-n";
	if (approve)
		argv[i++] = (char *)"-a";
	argv[i++] = (char *)"-d";
	argv[i++] = (char *)SI_GPU;
	argv[i++] = (char *)"-B";
	argv[i++] = (char *)rp;
	argv[i++] = (char *)"-g";
	argv[i++] = g;
	argv[i++] = (char *)"-w";
	argv[i++] = (char *)"2";
	argv[i++] = (char *)"-s";
	argv[i++] = (char *)SI_SIZE;
	argv[i++] = (char *)"-l";
	argv[i++] = (char *)"0";
	argv[i++] = (char *)"-r";
	argv[i++] = (char *)"0";
	argv[i++] = (char *)SI_TREE "/bin/swm-vmm";
	argv[i++] = (char *)addr;
	argv[i] = NULL;
	if ((pid = fork()) == 0) {
		execv(argv[0], argv);
		printf("scrubinit: %s FAIL exec: %s\n", name, strerror(errno));
		_exit(127);
	}
	if (pid == -1) {
		printf("scrubinit: %s FAIL fork: %s\n", name, strerror(errno));
		printf("scrubinit: %s end\n", name);
		return;
	}
	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		continue;
	printf("scrubinit: %s exit %d\n", name, WIFEXITED(st) ?
	    WEXITSTATUS(st) : 128 + WTERMSIG(st));
	/* Anything the routine left behind, ended before the next leg. */
	(void)kill(-1, SIGKILL);
	while (waitpid(-1, NULL, 0) > 0 || errno == EINTR)
		continue;
	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver_override",
	    addr);
	line_of(p, ov, sizeof(ov));
	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver", addr);
	n = readlink(p, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = '\0';
	drv = n > 0 && strrchr(link, '/') != NULL ? strrchr(link, '/') + 1 :
	    (char *)"none";
	printf("scrubinit: %s override %s driver %s\n", name, ov, drv);
	printf("scrubinit: %s end\n", name);
	fflush(stdout);
}

int
main(void)
{
	static const char *const	legs[] = {
		"signature", "digest", "silent", "panic", "stale", "clean"
	};
	char				addr[64], rp[64];
	size_t				i;
	int				group;

	setup();
	if (find(addr, rp, sizeof(addr)) != 0 || hold(addr, &group) != 0) {
		printf("scrubinit: FAIL no ivshmem device to hold\n");
		off();
	}
	printf("scrubinit: device %s root port %s group %d\n", addr, rp,
	    group);
	if (mkdir(SI_GPU, 0700) != 0) {
		printf("scrubinit: FAIL %s: %s\n", SI_GPU, strerror(errno));
		off();
	}
	leg("record", addr, rp, group, 1);
	for (i = 0; i < sizeof(legs) / sizeof(legs[0]); i++)
		leg(legs[i], addr, rp, group, 0);
	printf("scrubinit: done\n");
	off();
	return (0);
}
