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
 * win_copy -- the guest's /init in test_vm_gpu.sh's window leg
 * (doc/design-vfio-copyout.md, "Tests"; Risk 4): a VM with no GPU
 * device copies its frames into the pixel window through /dev/mem, so
 * that copy must cost what a copy into RAM costs.  It maps the window
 * as fb_open does (bin/scrotwmd/guest.c: swm_fb= from the command line,
 * /dev/mem read-write, shared, no O_SYNC), then times a memcpy of a 4K
 * frame, 33,177,600 bytes, from anonymous RAM into the window, and the
 * same into anonymous RAM: the median of 9 each, after one warm-up.  It
 * says both and passes when the window's is at most 10% slower:
 *	win_copy: window W ms, ram R ms, P% slower: PASS
 * and powers the VM off.  Static, as /init.
 */

#include "kernel/fb_cmdline.h"

#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAME	33177600UL	/* 3840 x 2160 x 4 */
#define RUNS	9

static double
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6);
}

static int
cmp_d(const void *a, const void *b)
{
	double	x = *(const double *)a, y = *(const double *)b;

	return (x < y ? -1 : x > y);
}

/* The median of RUNS copies of FRAME bytes, src to dst, after a warm-up. */
static double
median_copy(void *dst, const void *src)
{
	double	t[RUNS], t0;
	int	i;

	memcpy(dst, src, FRAME);
	for (i = 0; i < RUNS; i++) {
		t0 = now_ms();
		memcpy(dst, src, FRAME);
		t[i] = now_ms() - t0;
	}
	qsort(t, RUNS, sizeof(t[0]), cmp_d);
	return (t[RUNS / 2]);
}

/* Said, then the VM off: /init has nowhere to return to. */
static void __attribute__((noreturn))
done(const char *line)
{
	(void)printf("win_copy: %s\n", line);
	(void)fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	_exit(1);
}

int
main(void)
{
	char		 line[4096], say[160];
	uint64_t	 base, size;
	uint8_t		*win, *src, *ram;
	double		 w, r;
	ssize_t		 n;
	int		 fd;

	(void)mkdir("/proc", 0555);
	(void)mkdir("/dev", 0755);
	if (mount("proc", "/proc", "proc", 0, NULL) != 0 ||
	    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) != 0)
		done("no /proc or /dev");
	if ((fd = open("/proc/cmdline", O_RDONLY)) < 0 ||
	    (n = read(fd, line, sizeof(line) - 1)) <= 0)
		done("no command line");
	(void)close(fd);
	line[n] = '\0';
	if (fb_cmdline_parse(line, &base, &size) != 0)
		done("no swm_fb= on the command line");
	if (size < FRAME)
		done("the window is smaller than a 4K frame");
	/* As fb_open maps it. */
	if ((fd = open("/dev/mem", O_RDWR | O_CLOEXEC)) < 0)
		done("no /dev/mem");
	win = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)base);
	(void)close(fd);
	src = mmap(NULL, FRAME, PROT_READ | PROT_WRITE, MAP_PRIVATE |
	    MAP_ANONYMOUS, -1, 0);
	ram = mmap(NULL, FRAME, PROT_READ | PROT_WRITE, MAP_PRIVATE |
	    MAP_ANONYMOUS, -1, 0);
	if (win == MAP_FAILED || src == MAP_FAILED || ram == MAP_FAILED)
		done("a mapping failed");
	memset(src, 0x5a, FRAME);
	memset(ram, 0, FRAME);
	w = median_copy(win, src);
	r = median_copy(ram, src);
	(void)snprintf(say, sizeof(say), "window %.2f ms, ram %.2f ms, %.0f%% "
	    "slower: %s", w, r, r > 0 ? (w - r) / r * 100 : 0,
	    w <= r * 1.10 ? "PASS" : "FAIL");
	done(say);
}
