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
 * vfio_init -- the outer VM's /init for test_vfio_boot.sh (make
 * check-vfio; doc/design-vm-vfio.md).  It is the root test
 * harness the design names, never shipped: as root it binds a device to
 * vfio-pci by driver_override, writes its reset_method, sets
 * RLIMIT_MEMLOCK, opens /dev/vfio/vfio, the device's group and /dev/kvm,
 * and starts swm-vmm as a user with those descriptors (-C, -V, -M) and
 * -A, the inner guest's kernel and initramfs from its own root.  The VMM's
 * output, its own lines and the inner guest's console, comes back
 * through a pipe and goes to the console line by line.  At the VMM's
 * "booting" line, its guest set up, it reads the VMM's VmLck and its
 * descriptors, or asks the kernel to unbind the device.  Each leg says
 *
 *	vfioinit: <leg> begin
 *	vfioinit: <leg> <fact>
 *	vfioinit: <leg> exit <code>
 *	vfioinit: <leg> end
 *
 * and the script reads them off the serial console.  Which legs run is
 * the boot's, named in /leg: "main" (the setup, the limit one page
 * short, the hot reset, a group with a function on a host driver, the
 * unbind, an AHCI disk on its INTx line), "ir" (no interrupt remapping)
 * or "ats" (a device with ATS).
 * Then it powers the VM off.  Static, alone in its initramfs with the
 * VMM and the inner guest's files.
 */

#include <linux/vfio.h>

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VI_RAM		(256ULL << 20)	/* the inner guest's */
#define VI_UID		1000		/* the VMM's user */
#define VI_RUN_S	180		/* a leg's VMM, at most */
#define VI_UNBIND_S	30		/* the unbind, at most */
#define VI_DEV		"0000:01:00.0"	/* behind the first root port */
#define VI_PAIR0	"0000:02:00.0"	/* a slot of two, the second */
#define VI_PAIR1	"0000:02:00.1"	/* function on a host driver */
#define VI_AHCI		"0000:03:00.0"	/* a disk, behind the third */

static void
off(void)
{
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static void
say(const char *leg, const char *fmt, ...)
	__attribute__((__format__(__printf__, 2, 3)));

static void
say(const char *leg, const char *fmt, ...)
{
	va_list	ap;

	printf("vfioinit: %s ", leg);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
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

static void
setup(void)
{
	int	fd;

	(void)mkdir("/dev", 0755);
	(void)mkdir("/sys", 0755);
	(void)mkdir("/proc", 0755);
	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	if ((fd = open("/dev/console", O_RDWR)) >= 0) {
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			(void)close(fd);
	}
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    mount("proc", "/proc", "proc", 0, NULL) != 0) {
		printf("vfioinit: FAIL mount: %s\n", strerror(errno));
		off();
	}
	/* The kernel's later lines off the console, out of the legs'. */
	(void)put("/proc/sys/kernel/printk", "1");
}

/*
 * addr on vfio-pci, by driver_override, off whatever driver had it; its
 * group's number, or -1.
 */
static int
bind_vfio(const char *addr)
{
	char	path[256], link[256];
	ssize_t	n;
	char	*p;

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/driver_override", addr);
	if (put(path, "vfio-pci") != 0)
		return (-1);
	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver",
	    addr);
	n = readlink(path, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = '\0';
	if (n > 0 && strcmp(strrchr(link, '/') + 1, "vfio-pci") != 0) {
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/driver/unbind", addr);
		if (put(path, addr) != 0)
			return (-1);
	}
	if (n <= 0 || strcmp(strrchr(link, '/') + 1, "vfio-pci") != 0)
		(void)put("/sys/bus/pci/drivers_probe", addr);
	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/iommu_group", addr);
	n = readlink(path, link, sizeof(link) - 1);
	if (n <= 0)
		return (-1);
	link[n] = '\0';
	if ((p = strrchr(link, '/')) == NULL)
		return (-1);
	return (atoi(p + 1));
}

/* The driver addr is bound to, into buf: "none" without one. */
static void
driver_of(const char *addr, char *buf, size_t len)
{
	char	path[256], link[256];
	ssize_t	n;

	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver",
	    addr);
	n = readlink(path, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = '\0';
	(void)snprintf(buf, len, "%s", n > 0 ? strrchr(link, '/') + 1 :
	    "none");
}

/* VmLck of pid, in kB; -1 when not found. */
static long
vmlck(pid_t pid)
{
	char	path[64], buf[256];
	FILE	*f;
	long	kb = -1;

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	while (fgets(buf, sizeof(buf), f) != NULL)
		if (sscanf(buf, "VmLck: %ld kB", &kb) == 1)
			break;
	(void)fclose(f);
	return (kb);
}

/* The VMM's descriptors on /dev/vfio: the device ones are anon inodes. */
static int
vfio_fds(pid_t pid, char *buf, size_t len)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[64], fp[PATH_MAX], link[PATH_MAX];
	ssize_t		 n;
	int		 found = 0, total = 0;

	buf[0] = '\0';
	(void)snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
	if ((d = opendir(path)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(fp, sizeof(fp), "%s/%s", path, de->d_name);
		n = readlink(fp, link, sizeof(link) - 1);
		link[n > 0 ? n : 0] = '\0';
		if (strstr(link, "vfio-device") != NULL)
			total++;
		if (strncmp(link, "/dev/vfio/", 10) == 0) {
			found++;
			(void)strlcat(buf, " ", len);
			(void)strlcat(buf, link, len);
		}
	}
	(void)closedir(d);
	return (found == 0 ? total : -1 - found);
}

struct leg {
	const char	*name;
	const char	*addr;		/* -A */
	const char	*reset;		/* reset_method, NULL to leave */
	uint64_t	 memlock;	/* RLIMIT_MEMLOCK */
	int		 at_boot;	/* at "booting": 1 read, 2 unbind */
};

/*
 * The unbind, in a child: it blocks in the kernel until the VMM lets
 * the device go (vfio_pci_core_request).  Its pid.
 */
static pid_t
unbind(const char *addr)
{
	pid_t	pid;

	if ((pid = fork()) == 0) {
		(void)alarm(VI_UNBIND_S);
		_exit(put("/sys/bus/pci/drivers/vfio-pci/unbind", addr) == 0 ?
		    0 : 1);
	}
	return (pid);
}

/*
 * The kernel's lines since kmsg_mark, of a PCI address, VFIO, the IOMMU
 * or an error: what the host made of the leg, its DMAR faults among
 * them.
 */
static void
kmsg_say(const char *leg, int fd)
{
	char	rec[2048], *msg;
	ssize_t	n;

	if (fd < 0)
		return;
	while ((n = read(fd, rec, sizeof(rec) - 1)) > 0 || (n < 0 &&
	    errno == EPIPE)) {
		if (n <= 0)
			continue;
		rec[n] = '\0';
		rec[strcspn(rec, "\n")] = '\0';
		if ((msg = strchr(rec, ';')) == NULL)
			continue;
		msg++;
		if (strstr(msg, "0000:0") != NULL || strstr(msg, "vfio") !=
		    NULL || strstr(msg, "DMAR") != NULL ||
		    strstr(msg, "AER") != NULL)
			say(leg, "kmsg %s", msg);
	}
	(void)close(fd);
}

/* /dev/kmsg at its end: the lines after it are the leg's. */
static int
kmsg_mark(void)
{
	int	fd;

	if ((fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC)) >= 0)
		(void)lseek(fd, 0, SEEK_END);
	return (fd);
}

static void
run(const struct leg *l)
{
	struct rlimit	 rl;
	struct pollfd	 pfd;
	char		 path[256], buf[8192], line[4096], fds[512];
	char		 a[16], b[16], c[16], d[16], e[16];
	size_t		 off = 0, i;
	ssize_t		 n;
	pid_t		 pid, ub = -1;
	time_t		 t0;
	int		 cfd = -1, gfd = -1, kfd = -1, kern = -1, rd = -1;
	int		 p[2], grp, st, ext, ok, seen = 0, km;

	say(l->name, "begin");
	km = kmsg_mark();
	if ((grp = bind_vfio(l->addr)) < 0) {
		say(l->name, "FAIL bind %s: %s", l->addr, strerror(errno));
		goto end;
	}
	if (l->reset != NULL) {
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/reset_method", l->addr);
		if (put(path, l->reset[0] != '\0' ? l->reset : "\n") != 0) {
			say(l->name, "FAIL reset_method %s: %s", l->reset,
			    strerror(errno));
			goto end;
		}
		say(l->name, "reset_method %s", l->reset[0] != '\0' ?
		    l->reset : "(empty)");
	}
	(void)snprintf(path, sizeof(path), "/dev/vfio/%d", grp);
	if ((cfd = open("/dev/vfio/vfio", O_RDWR)) < 0 ||
	    (gfd = open(path, O_RDWR)) < 0 ||
	    (kfd = open("/dev/kvm", O_RDWR)) < 0 ||
	    (kern = open("/l2/kernel", O_RDONLY)) < 0 ||
	    (rd = open("/l2/initrd", O_RDONLY)) < 0 || pipe(p) != 0) {
		say(l->name, "FAIL open: %s", strerror(errno));
		goto end;
	}
	say(l->name, "type1v2 %d", ioctl(cfd, VFIO_CHECK_EXTENSION,
	    VFIO_TYPE1v2_IOMMU));
	(void)snprintf(a, sizeof(a), "%d", cfd);
	(void)snprintf(b, sizeof(b), "%d", gfd);
	(void)snprintf(c, sizeof(c), "%d", kfd);
	(void)snprintf(d, sizeof(d), "%d", kern);
	(void)snprintf(e, sizeof(e), "%d", rd);
	if ((pid = fork()) == 0) {
		rl.rlim_cur = rl.rlim_max = l->memlock;
		if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0 ||
		    setgroups(0, NULL) != 0 || setgid(VI_UID) != 0 ||
		    setuid(VI_UID) != 0)
			_exit(126);
		(void)dup2(p[1], STDOUT_FILENO);
		(void)dup2(p[1], STDERR_FILENO);
		(void)close(p[0]);
		(void)close(p[1]);
		(void)snprintf(buf, sizeof(buf), "%llu",
		    (unsigned long long)VI_RAM);
		execl("/swm-vmm", "swm-vmm", "-C", a, "-V", b, "-A", l->addr,
		    "-M", c, "-k", d, "-i", e, "-m", buf, "-c", "1", "-t",
		    "120",
		    (char *)NULL);
		_exit(127);
	}
	(void)close(p[1]);
	/* The monitor's copies go once the VMM has its own. */
	(void)close(cfd);
	(void)close(gfd);
	cfd = gfd = -1;
	t0 = time(NULL);
	pfd.fd = p[0];
	pfd.events = POLLIN;
	for (;;) {
		if (time(NULL) - t0 > VI_RUN_S) {
			say(l->name, "FAIL the VMM ran past %d s", VI_RUN_S);
			(void)kill(pid, SIGKILL);
			break;
		}
		if (poll(&pfd, 1, 1000) <= 0)
			continue;
		if ((n = read(p[0], buf + off, sizeof(buf) - 1 - off)) <= 0)
			break;
		off += (size_t)n;
		buf[off] = '\0';
		while ((i = strcspn(buf, "\n")) < off) {
			memcpy(line, buf, i < sizeof(line) - 1 ? i :
			    sizeof(line) - 1);
			line[i < sizeof(line) - 1 ? i : sizeof(line) - 1] =
			    '\0';
			memmove(buf, buf + i + 1, off - i - 1);
			off -= i + 1;
			buf[off] = '\0';
			printf("vfioinit: %s | %s\n", l->name, line);
			fflush(stdout);
			if (seen || strstr(line, "swm-vmm: booting") == NULL)
				continue;
			seen = 1;
			if (l->at_boot == 1) {
				say(l->name, "vmlck %ld kB", vmlck(pid));
				ok = vfio_fds(pid, fds, sizeof(fds));
				if (ok >= 0)
					say(l->name, "fds: no container or "
					    "group, %d device", ok);
				else
					say(l->name, "fds: holds%s", fds);
			} else if (l->at_boot == 2) {
				say(l->name, "unbind asked");
				ub = unbind(l->addr);
			}
		}
		if (off == sizeof(buf) - 1)
			off = 0;
	}
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid)
		st = -1;
	ext = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	say(l->name, "exit %d", ext);
	if (ub > 0) {
		if (waitpid(ub, &st, 0) == ub && WIFEXITED(st) &&
		    WEXITSTATUS(st) == 0) {
			driver_of(l->addr, buf, sizeof(buf));
			say(l->name, "unbind returned, driver %s", buf);
		} else
			say(l->name, "FAIL the unbind did not return");
	}
end:
	if (cfd >= 0)
		(void)close(cfd);
	if (gfd >= 0)
		(void)close(gfd);
	if (kfd >= 0)
		(void)close(kfd);
	if (kern >= 0)
		(void)close(kern);
	if (rd >= 0)
		(void)close(rd);
	kmsg_say(l->name, km);
	say(l->name, "end");
}

int
main(void)
{
	static const struct leg	main_legs[] = {
		{ "setup", VI_DEV, "flr", VI_RAM, 1 },
		{ "limit", VI_DEV, NULL, VI_RAM - 4096, 0 },
		{ "hot", VI_DEV, "", VI_RAM, 0 },
		{ "group", VI_PAIR0, NULL, VI_RAM, 0 },
		{ "unbind", VI_DEV, "flr", VI_RAM, 2 },
		{ "intx", VI_AHCI, NULL, VI_RAM, 0 },
	};
	static const struct leg	ir_leg = { "ir", VI_DEV, NULL, VI_RAM, 0 };
	static const struct leg	ats_leg = { "ats", VI_DEV, NULL, VI_RAM, 0 };
	char			 which[16], drv[64];
	FILE			*f;
	size_t			 i;

	setup();
	which[0] = '\0';
	if ((f = fopen("/leg", "r")) != NULL) {
		if (fgets(which, sizeof(which), f) == NULL)
			which[0] = '\0';
		(void)fclose(f);
	}
	which[strcspn(which, "\n")] = '\0';
	printf("vfioinit: boot %s\n", which);
	if (strcmp(which, "main") == 0) {
		driver_of(VI_PAIR1, drv, sizeof(drv));
		printf("vfioinit: %s driver %s\n", VI_PAIR1, drv);
		for (i = 0; i < sizeof(main_legs) / sizeof(main_legs[0]); i++)
			run(&main_legs[i]);
	} else if (strcmp(which, "ir") == 0)
		run(&ir_leg);
	else if (strcmp(which, "ats") == 0)
		run(&ats_leg);
	printf("vfioinit: done\n");
	off();
	return (0);
}
