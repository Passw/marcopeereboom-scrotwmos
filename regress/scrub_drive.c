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
 * scrub_drive -- the monitor's scrub routine (lib/libsession/mon_scrub.c)
 * run as root on one held card, for check-scrub's monitor legs
 * (doc/design-gpu-scrub.md, "Tests"): the image through the signed index,
 * the take, the launch of vmm, the records, the reap, the hold, as the
 * monitor's loop runs them, with the real sysfs, /dev, clock and
 * children.  Its gpu: lines on stderr; the verdict's words on stdout.
 * Exit 0 clean, 1 not clean, 2 a bad command line.
 *
 * usage: scrub_drive [-n] [-B bridge] -g group -w bar -s size -l left
 *            -r regs vmm fn[,fn...]
 */

#define _GNU_SOURCE

#include "lib/libsession/mon_scrub.h"

#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

static void
drive_say(const char *line)
{
	fprintf(stderr, "%s\n", line);
}

static void
drive_alert(uint32_t code, size_t g)
{
	fprintf(stderr, "alert #%08X gpu %zu\n", code, g);
}

static void
drive_cleanup(void)
{
	(void)session_cleanup(SCRUB_NAME);
}

static const struct mon_scrub_ops	drive_ops = {
	.files = session_vm_files_open,
	.files_close = session_vm_files_close,
	.launch = session_launch,
	.cleanup = drive_cleanup,
	.alert = drive_alert,
	.say = drive_say,
};

static void
usage(void)
{
	fprintf(stderr, "usage: scrub_drive [-n] [-B bridge] -g group -w bar "
	    "-s size -l left -r regs vmm fn[,fn...]\n");
	exit(2);
}

static unsigned long long
num(const char *s, const char *what)
{
	char			*e;
	unsigned long long	 v;

	errno = 0;
	v = strtoull(s, &e, 0);
	if (errno != 0 || *s == '\0' || *e != '\0')
		errx(2, "%s: not a number: %s", what, s);
	return (v);
}

int
main(int argc, char *argv[])
{
	struct mon_scrub_job	 job;
	struct mon_scrub	 s;
	struct gpu_one		 one;
	struct pollfd		 pfd[2];
	char			*fns, *f, *sv;
	pid_t			 pid;
	int			 c, st, wait_ms;

	memset(&job, 0, sizeof(job));
	job.flr = 1;
	job.group = -1;
	job.win = -1;
	while ((c = getopt(argc, argv, "B:g:l:nr:s:w:")) != -1) {
		switch (c) {
		case 'B':
			if (strlcpy(job.bridge, optarg, sizeof(job.bridge)) >=
			    sizeof(job.bridge))
				usage();
			break;
		case 'g':
			job.group = (int)num(optarg, "-g");
			break;
		case 'l':
			job.row.left = num(optarg, "-l");
			break;
		case 'n':
			job.flr = 0;
			break;
		case 'r':
			job.row.regs = (unsigned int)num(optarg, "-r");
			break;
		case 's':
			job.row.size = num(optarg, "-s");
			break;
		case 'w':
			job.win = (int)num(optarg, "-w");
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 2 || job.group < 0 || job.win < 0 || job.win > 5)
		usage();
	if ((fns = strdup(argv[1])) == NULL)
		err(1, "strdup");
	for (f = strtok_r(fns, ",", &sv); f != NULL;
	    f = strtok_r(NULL, ",", &sv)) {
		if (job.nfn == MON_SCRUB_FNS || strlcpy(job.fn[job.nfn], f,
		    MON_SCRUB_ADDR) >= MON_SCRUB_ADDR)
			usage();
		job.nfn++;
	}
	free(fns);
	if (job.nfn == 0)
		usage();

	memset(&one, 0, sizeof(one));
	mon_scrub_init(&s, &drive_ops, "/sys", "/dev", argv[0]);
	if (mon_scrub_start(&s, &job, &one, 0) != 0)
		errx(1, "the scrub would not start");
	wait_ms = 0;
	while (s.phase != MON_SCRUB_IDLE) {
		pfd[0].fd = mon_scrub_ch(&s);
		pfd[1].fd = mon_scrub_bus(&s);
		pfd[0].events = pfd[1].events = POLLIN;
		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, wait_ms < 100 ? wait_ms : 100) == -1 &&
		    errno != EINTR)
			err(1, "poll");
		while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
			(void)mon_scrub_reaped(&s, pid, st);
		wait_ms = mon_scrub_step(&s, pfd[0].fd >= 0 &&
		    pfd[0].revents != 0, pfd[1].fd >= 0 &&
		    pfd[1].revents != 0);
	}
	printf("%s\n", one.scrub == GPU_SCRUB_CLEAN ? "clean" :
	    scrub_why_words(one.scrub_why, one.scrub_guest));
	return (one.scrub == GPU_SCRUB_CLEAN ? 0 : 1);
}
