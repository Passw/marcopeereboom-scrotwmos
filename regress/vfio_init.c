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
 * check-vfio).  It is the root test
 * harness the design names, never shipped: as root it binds a device, or
 * a slot's functions, to vfio-pci by driver_override, writes their
 * reset_method, says a device's MSI capability as lspci would, sets
 * RLIMIT_MEMLOCK, opens /dev/vfio/vfio, the device's group and /dev/kvm,
 * and starts swm-vmm as a user with those descriptors (-C, -V, -M) and
 * -A, the inner guest's kernel and initramfs from its own root.  The VMM's
 * output, its own lines and the inner guest's console, comes back
 * through a pipe and goes to the console line by line.  At the VMM's
 * "booting" line, its guest set up, it reads the VMM's VmLck and its
 * descriptors, asks the kernel to unbind the device, or reads what the
 * host's interrupts have cost so far, which it reads again at the end.
 * Each leg says
 *
 *	vfioinit: <leg> begin
 *	vfioinit: <leg> <fact>
 *	vfioinit: <leg> exit <code>
 *	vfioinit: <leg> end
 *
 * and the script reads them off the serial console.  Which legs run is
 * the boot's, named in /leg: "main" (the setup, the limit one page
 * short, the hot reset, a group with a function on a host driver, the
 * unbind, an AHCI disk on MSI, the storm of IOMMU faults from it, an
 * NVMe disk on MSI-X, the two on one slot, an SD card's host on INTx),
 * "census" (the same with the VMM's census build), "ir" (no interrupt
 * remapping) or "ats" (a device with ATS).
 * Then it powers the VM off.  Static, alone in its initramfs with the
 * VMM and the inner guest's files.
 */

#include <linux/filter.h>
#include <linux/pci_regs.h>
#include <linux/seccomp.h>
#include <linux/vfio.h>

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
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
#define VI_AHCI		"0000:03:00.0"	/* an AHCI disk, behind the third */
#define VI_NVME		"0000:04:00.0"	/* an NVMe disk, the fourth */
#define VI_DUO		"0000:05:00.0,0000:05:00.1"	/* both, one slot */
#define VI_LONE		"0000:05:00.1"	/* the second alone, no function 0 */
#define VI_SDHCI	"0000:06:00.0"	/* an SD card's host, the sixth */
#define VI_XHCI		"0000:00:0a.0"	/* an xHCI on bus 0, no bridge */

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

/*
 * The MSI capability of addr as lspci shows it, from its config space in
 * sysfs: "Count=E/C Maskable+|- 64bit+|-", the vectors enabled and
 * capable; into buf, or "none".
 */
static void
msi_of(const char *addr, char *buf, size_t len)
{
	char		path[256];
	uint8_t		cfg[256];
	uint16_t	flags;
	unsigned	at;
	int		fd, hops;

	(void)snprintf(buf, len, "none");
	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config",
	    addr);
	if ((fd = open(path, O_RDONLY)) < 0)
		return;
	if (read(fd, cfg, sizeof(cfg)) != (ssize_t)sizeof(cfg)) {
		(void)close(fd);
		return;
	}
	(void)close(fd);
	if (!(cfg[PCI_STATUS] & PCI_STATUS_CAP_LIST))
		return;
	for (at = cfg[PCI_CAPABILITY_LIST] & ~3U, hops = 0; at >= 0x40 &&
	    at < sizeof(cfg) - 4 && hops < 48; at = cfg[at + 1] & ~3U, hops++) {
		if (cfg[at] != PCI_CAP_ID_MSI)
			continue;
		flags = (uint16_t)(cfg[at + PCI_MSI_FLAGS] |
		    cfg[at + PCI_MSI_FLAGS + 1] << 8);
		(void)snprintf(buf, len, "Count=%d/%d Maskable%c 64bit%c",
		    1 << ((flags & PCI_MSI_FLAGS_QSIZE) >> 4),
		    1 << ((flags & PCI_MSI_FLAGS_QMASK) >> 1),
		    flags & PCI_MSI_FLAGS_MASKBIT ? '+' : '-',
		    flags & PCI_MSI_FLAGS_64BIT ? '+' : '-');
		return;
	}
}

/*
 * The host's cost of the storm: the interrupts of its IOMMU's fault line
 * (dmar0's, /proc/interrupts), and the CPU time all CPUs spent in hard
 * and soft interrupts, in ticks (/proc/stat).
 */
struct cost {
	unsigned long long	faults;
	unsigned long long	irq;
	unsigned long long	softirq;
};

static void
cost_of(struct cost *c)
{
	FILE			*f;
	char			 buf[1024], *p, *e;
	unsigned long long	 v[7];

	memset(c, 0, sizeof(*c));
	if ((f = fopen("/proc/interrupts", "r")) != NULL) {
		while (fgets(buf, sizeof(buf), f) != NULL) {
			if (strstr(buf, "dmar") == NULL ||
			    (p = strchr(buf, ':')) == NULL)
				continue;
			for (p++;; p = e) {
				v[0] = strtoull(p, &e, 10);
				if (e == p)
					break;
				c->faults += v[0];
			}
		}
		(void)fclose(f);
	}
	if ((f = fopen("/proc/stat", "r")) != NULL) {
		if (fgets(buf, sizeof(buf), f) != NULL &&
		    sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu", &v[0],
		    &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7) {
			c->irq = v[5];
			c->softirq = v[6];
		}
		(void)fclose(f);
	}
}

struct leg {
	const char	*name;
	const char	*addr;		/* -A: one, or a slot's, by commas */
	const char	*reset;		/* reset_method, NULL to leave */
	uint64_t	 memlock;	/* RLIMIT_MEMLOCK */
	int		 at_boot;	/* at "booting": AT_* */
	const char	*initrd;	/* L2's, NULL for /l2/initrd */
	int		 msi;		/* its MSI said first */
};
#define AT_READ		1	/* VmLck and the descriptors read */
#define AT_UNBIND	2	/* the device unbound */
#define AT_COST		3	/* the storm's cost read, and at the end */

/* The VMM: the shipped build, or the census build at the census boot. */
static const char	*vmm = "/swm-vmm";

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
 * Each of l's functions on vfio-pci, its reset_method written, its MSI
 * said: their group, which must be one; -1 with the reason said.
 */
static int
prepare(const struct leg *l)
{
	char		 addr[64], path[256], msi[64];
	const char	*p = l->addr;
	size_t		 n;
	int		 grp = -1, g;

	for (; *p != '\0'; p += n + (p[n] == ',')) {
		n = strcspn(p, ",");
		(void)snprintf(addr, sizeof(addr), "%.*s", (int)n, p);
		if ((g = bind_vfio(addr)) < 0) {
			say(l->name, "FAIL bind %s: %s", addr, strerror(errno));
			return (-1);
		}
		if (grp >= 0 && g != grp) {
			say(l->name, "FAIL %s in group %d, not %d", addr, g,
			    grp);
			return (-1);
		}
		grp = g;
		if (l->msi) {
			msi_of(addr, msi, sizeof(msi));
			say(l->name, "%s msi %s", addr, msi);
		}
		if (l->reset == NULL)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/reset_method", addr);
		/* Emptied, and the kernel knows no method: it has none. */
		if (l->reset[0] == '\0' && access(path, F_OK) != 0 &&
		    errno == ENOENT) {
			say(l->name, "reset_method none");
			continue;
		}
		if (put(path, l->reset[0] != '\0' ? l->reset : "\n") != 0) {
			say(l->name, "FAIL reset_method %s: %s", l->reset,
			    strerror(errno));
			return (-1);
		}
		say(l->name, "reset_method %s", l->reset[0] != '\0' ?
		    l->reset : "(empty)");
	}
	return (grp);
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
		    strstr(msg, "AER") != NULL ||
		    strstr(msg, "type=1326") != NULL)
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

/*
 * The census's control: a child under a filter that logs getppid, as
 * the census build logs a call off its list, calls it; the kernel's audit
 * line of it (type=1326) must reach /dev/kmsg, or an absent line in a
 * leg proves nothing.
 */
static void
census_control(void)
{
	struct sock_filter	insn[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_LOG),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog	prog = { sizeof(insn) / sizeof(insn[0]), insn };
	char			rec[2048], want[32];
	ssize_t			n;
	pid_t			pid;
	int			fd, st, seen = 0, i;

	fd = kmsg_mark();
	if ((pid = fork()) == 0) {
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
		    prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
			_exit(1);
		(void)syscall(SYS_getppid);
		_exit(0);
	}
	(void)waitpid(pid, &st, 0);
	(void)snprintf(want, sizeof(want), "syscall=%d ", SYS_getppid);
	/* kauditd prints it after the call, on its own thread. */
	for (i = 0; fd >= 0 && !seen && i < 20; i++) {
		while ((n = read(fd, rec, sizeof(rec) - 1)) > 0 ||
		    (n < 0 && errno == EPIPE))
			if (n > 0) {
				rec[n] = '\0';
				if (strstr(rec, "type=1326") != NULL &&
				    strstr(rec, want) != NULL)
					seen = 1;
			}
		if (!seen)
			(void)usleep(100000);
	}
	if (fd >= 0)
		(void)close(fd);
	printf("vfioinit: census control %s\n", seen ? "logged" :
	    "not logged");
	fflush(stdout);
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
	struct cost	 c0, c1;
	int		 p[2], grp, st, ext, ok, seen = 0, km;

	say(l->name, "begin");
	memset(&c0, 0, sizeof(c0));
	km = kmsg_mark();
	if ((grp = prepare(l)) < 0)
		goto end;
	(void)snprintf(path, sizeof(path), "/dev/vfio/%d", grp);
	if ((cfd = open("/dev/vfio/vfio", O_RDWR)) < 0 ||
	    (gfd = open(path, O_RDWR)) < 0 ||
	    (kfd = open("/dev/kvm", O_RDWR)) < 0 ||
	    (kern = open("/l2/kernel", O_RDONLY)) < 0 ||
	    (rd = open(l->initrd != NULL ? l->initrd : "/l2/initrd",
	    O_RDONLY)) < 0 || pipe(p) != 0) {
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
		execl(vmm, "swm-vmm", "-C", a, "-V", b, "-A", l->addr,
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
			if (l->at_boot == AT_READ) {
				say(l->name, "vmlck %ld kB", vmlck(pid));
				ok = vfio_fds(pid, fds, sizeof(fds));
				if (ok >= 0)
					say(l->name, "fds: no container or "
					    "group, %d device", ok);
				else
					say(l->name, "fds: holds%s", fds);
			} else if (l->at_boot == AT_UNBIND) {
				say(l->name, "unbind asked");
				ub = unbind(l->addr);
			} else if (l->at_boot == AT_COST)
				cost_of(&c0);
		}
		if (off == sizeof(buf) - 1)
			off = 0;
	}
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid)
		st = -1;
	ext = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	say(l->name, "exit %d", ext);
	if (l->at_boot == AT_COST && seen) {
		cost_of(&c1);
		say(l->name, "cost dmar faults %llu, irq ticks %llu, softirq "
		    "ticks %llu", c1.faults - c0.faults, c1.irq - c0.irq,
		    c1.softirq - c0.softirq);
	}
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
		{ "setup", VI_DEV, "flr", VI_RAM, AT_READ, NULL, 0 },
		{ "limit", VI_DEV, NULL, VI_RAM - 4096, 0, NULL, 0 },
		{ "hot", VI_DEV, "", VI_RAM, 0, NULL, 0 },
		{ "group", VI_PAIR0, NULL, VI_RAM, 0, NULL, 0 },
		{ "unbind", VI_DEV, "flr", VI_RAM, AT_UNBIND, NULL, 0 },
		{ "msi", VI_AHCI, NULL, VI_RAM, 0, NULL, 1 },
		{ "storm", VI_AHCI, NULL, VI_RAM, AT_COST, "/l2/initrd-storm",
		    0 },
		{ "msix", VI_NVME, NULL, VI_RAM, 0, NULL, 0 },
		{ "pair", VI_DUO, "", VI_RAM, 0, NULL, 0 },
		{ "lone", VI_LONE, "flr", VI_RAM, 0, NULL, 0 },
		{ "intx", VI_SDHCI, NULL, VI_RAM, 0, NULL, 1 },
		{ "xhci", VI_XHCI, "", VI_RAM, 0, NULL, 0 },
	};
	static const struct leg	ir_leg = { "ir", VI_DEV, NULL, VI_RAM, 0, NULL,
				    0 };
	static const struct leg	ats_leg = { "ats", VI_DEV, NULL, VI_RAM, 0,
				    NULL, 0 };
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
	if (strcmp(which, "census") == 0) {
		vmm = "/swm-vmm-census";
		census_control();
	}
	if (strcmp(which, "main") == 0 || strcmp(which, "census") == 0) {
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
