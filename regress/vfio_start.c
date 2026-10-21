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
 * vfio_start -- M6 of VFIO (doc/design-vm-vfio.md, "The measure"): the
 * start of swm-vmm with a whole GPU, on the host, as root, n times.
 * Each start as check-vfio's root harness makes it (regress/vfio_init.c):
 * /dev/vfio/vfio, the function's group and /dev/kvm opened here,
 * RLIMIT_MEMLOCK the guest's RAM, the VMM run as uid 1000 with -C, -V,
 * -A, -M, a kernel and initramfs on -k and -i, -m and -c.  Its lines are
 * stamped from the exec, and from them: the reset's call and time, the
 * DMA map's size and time, DMA's coherence, the VMM's "booting" line and
 * the guest's first line; VmLck at "booting".  -t sets the guest's own
 * end, 30 s by default.  The function is on vfio-pci already
 * (regress/vfio_start.sh; regress/scrub_probe.sh runs its VM A as one
 * start with its own guest, every line of it kept).  One "name value"
 * line each,
 * then the medians.  The exit is 0 when every start reached the guest's
 * first line with VmLck equal to its RAM.
 */

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <linux/vfio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VS_UID		1000		/* the VMM's user */
#define VS_RUNS_MAX	32
#define VS_RUN_PAD_S	90		/* a start's whole run past the guest's end */
#define VS_GUEST_S	30		/* the guest's own end (-t), by default */

struct start {
	long	reset_ms;	/* the VMM's own count */
	long	map_ms;
	long	boot_ms;	/* from the exec, the "booting" line */
	long	first_ms;	/* from the exec, the guest's first line */
	long	vmlck_kb;
	int	ok;
};

static long
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* VmLck of pid, in kB; -1 when not found. */
static long
vmlck(pid_t pid)
{
	char	 path[64], buf[256];
	FILE	*f;
	long	 kb = -1;

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	while (fgets(buf, sizeof(buf), f) != NULL)
		if (sscanf(buf, "VmLck: %ld kB", &kb) == 1)
			break;
	(void)fclose(f);
	return (kb);
}

/* The group of addr from its sysfs link; -1 when it has none. */
static int
group_of(const char *addr)
{
	char	path[PATH_MAX], link[PATH_MAX], *p;
	ssize_t	n;

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/iommu_group", addr);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[n] = '\0';
	if ((p = strrchr(link, '/')) == NULL)
		return (-1);
	return (atoi(p + 1));
}

/* The "N ms" last in line, or -1. */
static long
ms_of(const char *line)
{
	const char	*p = strstr(line, " ms"), *q;

	if (p == NULL)
		return (-1);
	for (q = p; q > line && q[-1] >= '0' && q[-1] <= '9'; q--)
		;
	return (q == p ? -1 : atol(q));
}

/*
 * One start: the VMM's lines read and stamped until it ends or
 * VS_RUN_PAD_S past the guest's own end, guest_s, passes.  The guest's
 * first line is the first that is not the VMM's own ("swm-vmm:" prefix).
 */
static void
one(int run, const char *addr, int grp, const char *kernel,
    const char *initrd, const char *disk, unsigned long long ram, int vcpus,
    int guest_s, const char *vmm, struct start *s)
{
	struct pollfd	 pfd;
	struct rlimit	 rl;
	char		 a[16], b[16], c[16], d[16], e[16], m[32], v[16];
	char		 t[16], g[16], path[64], buf[8192], line[1024];
	char		*av[32];
	size_t		 off = 0, i, len;
	ssize_t		 n;
	long		 t0;
	pid_t		 pid;
	int		 cfd, gfd, kfd, kern, rd, dfd = -1, p[2], st, ac = 0;

	memset(s, 0, sizeof(*s));
	s->reset_ms = s->map_ms = s->boot_ms = s->first_ms = -1;
	s->vmlck_kb = -1;
	(void)snprintf(path, sizeof(path), "/dev/vfio/%d", grp);
	if ((cfd = open("/dev/vfio/vfio", O_RDWR)) < 0 ||
	    (gfd = open(path, O_RDWR)) < 0 ||
	    (kfd = open("/dev/kvm", O_RDWR)) < 0 ||
	    (kern = open(kernel, O_RDONLY)) < 0 ||
	    (rd = open(initrd, O_RDONLY)) < 0 ||
	    (disk != NULL && (dfd = open(disk, O_RDWR)) < 0) || pipe(p) != 0)
		err(2, "open");
	(void)snprintf(a, sizeof(a), "%d", cfd);
	(void)snprintf(b, sizeof(b), "%d", gfd);
	(void)snprintf(c, sizeof(c), "%d", kfd);
	(void)snprintf(d, sizeof(d), "%d", kern);
	(void)snprintf(e, sizeof(e), "%d", rd);
	(void)snprintf(m, sizeof(m), "%llu", ram);
	(void)snprintf(v, sizeof(v), "%d", vcpus);
	(void)snprintf(t, sizeof(t), "%d", guest_s);
	(void)snprintf(g, sizeof(g), "%d", dfd);
	av[ac++] = (char *)"swm-vmm";
	av[ac++] = (char *)"-C";
	av[ac++] = a;
	av[ac++] = (char *)"-V";
	av[ac++] = b;
	av[ac++] = (char *)"-A";
	av[ac++] = (char *)addr;
	av[ac++] = (char *)"-M";
	av[ac++] = c;
	av[ac++] = (char *)"-k";
	av[ac++] = d;
	av[ac++] = (char *)"-i";
	av[ac++] = e;
	if (dfd >= 0) {
		av[ac++] = (char *)"-b";
		av[ac++] = g;
	}
	av[ac++] = (char *)"-m";
	av[ac++] = m;
	av[ac++] = (char *)"-c";
	av[ac++] = v;
	av[ac++] = (char *)"-t";
	av[ac++] = t;
	av[ac] = NULL;
	t0 = now_ms();
	if ((pid = fork()) == 0) {
		rl.rlim_cur = rl.rlim_max = ram;
		if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0 ||
		    setgroups(0, NULL) != 0 || setgid(VS_UID) != 0 ||
		    setuid(VS_UID) != 0)
			_exit(126);
		(void)dup2(p[1], STDOUT_FILENO);
		(void)dup2(p[1], STDERR_FILENO);
		(void)close(p[0]);
		(void)close(p[1]);
		execv(vmm, av);
		_exit(127);
	}
	if (pid < 0)
		err(2, "fork");
	(void)close(p[1]);
	(void)close(cfd);
	(void)close(gfd);
	(void)close(kfd);
	(void)close(kern);
	(void)close(rd);
	if (dfd >= 0)
		(void)close(dfd);
	pfd.fd = p[0];
	pfd.events = POLLIN;
	for (;;) {
		if (now_ms() - t0 > (guest_s + VS_RUN_PAD_S) * 1000L) {
			printf("run %d: past %d s, ended\n", run,
			    guest_s + VS_RUN_PAD_S);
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
			len = i < sizeof(line) - 1 ? i : sizeof(line) - 1;
			memcpy(line, buf, len);
			line[len] = '\0';
			memmove(buf, buf + i + 1, off - i - 1);
			off -= i + 1;
			buf[off] = '\0';
			printf("run %d %ld ms | %s\n", run, now_ms() - t0,
			    line);
			if (strstr(line, "RESET ok") != NULL)
				s->reset_ms = ms_of(line);
			else if (strstr(line, "mapped for DMA") != NULL)
				s->map_ms = ms_of(line);
			else if (s->boot_ms < 0 &&
			    strstr(line, "swm-vmm: booting") != NULL) {
				s->boot_ms = now_ms() - t0;
				s->vmlck_kb = vmlck(pid);
			} else if (s->first_ms < 0 && s->boot_ms >= 0 &&
			    strncmp(line, "swm-vmm:", 8) != 0 && len > 0)
				s->first_ms = now_ms() - t0;
		}
		if (off == sizeof(buf) - 1)
			off = 0;
	}
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid)
		st = -1;
	s->ok = s->first_ms >= 0 &&
	    s->vmlck_kb == (long)(ram >> 10);
	printf("run %d: exit %d, reset %ld ms, map %ld ms, booting %ld ms, "
	    "guest %ld ms, VmLck %ld kB\n", run, WIFEXITED(st) ?
	    WEXITSTATUS(st) : 128 + WTERMSIG(st), s->reset_ms, s->map_ms,
	    s->boot_ms, s->first_ms, s->vmlck_kb);
}

static int
cmp(const void *a, const void *b)
{
	long	x = *(const long *)a, y = *(const long *)b;

	return (x < y ? -1 : x > y);
}

static long
median(const struct start *s, int n, size_t off)
{
	long	v[VS_RUNS_MAX];
	int	i;

	for (i = 0; i < n; i++)
		v[i] = *(const long *)((const char *)&s[i] + off);
	qsort(v, (size_t)n, sizeof(v[0]), cmp);
	return (v[n / 2]);
}

static void
usage(void)
{
	fprintf(stderr, "usage: vfio_start [-n runs] [-m bytes] [-c vcpus] "
	    "[-t seconds] [-d disk] vmm addr kernel initrd\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	struct start		 s[VS_RUNS_MAX];
	unsigned long long	 ram = 3ULL << 30;
	int			 ch, runs = 10, vcpus = 8, guest_s = VS_GUEST_S;
	const char		*disk = NULL;
	int			 grp, i, ok = 1;

	while ((ch = getopt(argc, argv, "c:d:m:n:t:")) != -1) {
		switch (ch) {
		case 'c':
			vcpus = atoi(optarg);
			break;
		case 'd':
			disk = optarg;
			break;
		case 'm':
			ram = strtoull(optarg, NULL, 10);
			break;
		case 'n':
			runs = atoi(optarg);
			break;
		case 't':
			guest_s = atoi(optarg);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 4 || runs < 1 || runs > VS_RUNS_MAX || vcpus < 1 ||
	    guest_s < 1)
		usage();
	setvbuf(stdout, NULL, _IOLBF, 0);
	if ((grp = group_of(argv[1])) < 0)
		errx(2, "%s: no IOMMU group", argv[1]);
	printf("addr %s group %d ram %llu vcpus %d runs %d\n", argv[1], grp,
	    ram, vcpus, runs);
	for (i = 0; i < runs; i++) {
		one(i, argv[1], grp, argv[2], argv[3], disk, ram, vcpus,
		    guest_s, argv[0], &s[i]);
		ok = ok && s[i].ok;
	}
	printf("median reset_ms %ld\nmedian map_ms %ld\n"
	    "median booting_ms %ld\nmedian guest_ms %ld\n",
	    median(s, runs, offsetof(struct start, reset_ms)),
	    median(s, runs, offsetof(struct start, map_ms)),
	    median(s, runs, offsetof(struct start, boot_ms)),
	    median(s, runs, offsetof(struct start, first_ms)));
	printf("verdict %s\n", ok ? "every start reached the guest, VmLck "
	    "its RAM" : "a start did not");
	return (ok ? 0 : 1);
}
