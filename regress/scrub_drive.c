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
 * The card's ROM record lives in the directory -d, sealed with a test
 * master, never a real world's; the monitor's reader opens it, as
 * monitor_keys_gpu does /swmdata/gpu.  No directory: no record, and the
 * cycle holds the card "no recorded ROM" before any scrub.  With -a the
 * test world approves what the probe read when it found no record, as
 * the approval does: sealed, into the directory; the card held.
 *
 * usage: scrub_drive [-an] [-B bridge] [-d dir] -g group -w bar -s size
 *            -l left -r regs vmm fn[,fn...]
 */

#define _GNU_SOURCE

#include "lib/libsession/mon_scrub.h"

#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/sysfs.h"
#include "lib/libcompat/strl.h"

/* The test world's master: the suite's, never a real world's. */
static uint8_t	master[KEYS_MASTER_LEN];
static int	dirfd = -1;

static int
drive_rom(const struct gpu_rom_id *id, struct gpu_rom_rec *rec,
    struct gpu_rom_note *note, int *has_note)
{
	(void)note;
	*has_note = 0;
	if (dirfd < 0)
		return (1);
	return (gpu_rom_rec_read(dirfd, master, id, rec));
}

/* The test world's record of what the probe read, into the directory. */
static void
record_out(const struct mon_scrub *s)
{
	struct gpu_rom_rec	rec;
	uint8_t			buf[512];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	size_t			len;
	int			fd;

	rec = s->probe.read;
	rec.id = s->job.id;
	rec.when = (uint64_t)time(NULL);
	if ((len = gpu_rom_rec_seal(master, &rec, name, buf,
	    sizeof(buf))) == 0) {
		warnx("the record: not sealed");
		return;
	}
	if ((fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0 ||
	    write(fd, buf, len) != (ssize_t)len || fsync(fd) != 0) {
		warn("the record %s", name);
		if (fd >= 0)
			(void)close(fd);
		return;
	}
	(void)close(fd);
	fprintf(stderr, "scrub_drive: record written %s src %s len %llu "
	    "watched %llu\n", name, gpu_rom_src_words(rec.src),
	    (unsigned long long)rec.len, (unsigned long long)rec.watched);
}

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
	.rom_read = drive_rom,
};

/* The card's address, vendor and device, from sysfs, into job->id. */
static void
ids(struct mon_scrub_job *job)
{
	char	dir[PATH_MAX], v[32];

	(void)strlcpy(job->id.addr, job->fn[0], sizeof(job->id.addr));
	if (snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/%s",
	    job->fn[0]) >= (int)sizeof(dir))
		errx(2, "%s: path too long", job->fn[0]);
	if (sys_line(dir, "vendor", v, sizeof(v)) == 0)
		job->id.vendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "device", v, sizeof(v)) == 0)
		job->id.device = (uint32_t)strtoul(v, NULL, 16);
}

static void
usage(void)
{
	fprintf(stderr, "usage: scrub_drive [-an] [-B bridge] [-d dir] "
	    "-g group -w bar -s size -l left -r regs vmm fn[,fn...]\n");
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
	int			 c, st, wait_ms, approve = 0, wrote = 0;

	memset(&job, 0, sizeof(job));
	job.flr = 1;
	job.group = -1;
	job.win = -1;
	while ((c = getopt(argc, argv, "aB:d:g:l:nr:s:w:")) != -1) {
		switch (c) {
		case 'a':
			approve = 1;
			break;
		case 'B':
			if (strlcpy(job.bridge, optarg, sizeof(job.bridge)) >=
			    sizeof(job.bridge))
				usage();
			break;
		case 'd':
			if ((dirfd = open(optarg, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC)) < 0)
				err(2, "-d %s", optarg);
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
	if (argc != 2 || job.group < 0 || job.win < 0 || job.win > 5 ||
	    (approve && dirfd < 0))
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
	/*
	 * The record's identity, as the monitor's job takes it from the
	 * box (mon_scrub_job_of): the card's address and its ids.
	 */
	ids(&job);

	memset(master, 0x7e, sizeof(master));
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
		/* The test world approves what the probe read. */
		if (approve && !wrote && s.phase != MON_SCRUB_IDLE &&
		    s.o != NULL && s.o->hand == GPU_HAND_HOLDING &&
		    s.held == GPU_HELD_NO_RECORD &&
		    s.probe.code == MON_PROBE_DONE &&
		    s.probe.rom != MON_ROM_UNREAD) {
			record_out(&s);
			wrote = 1;
		}
	}
	printf("%s\n", one.scrub == GPU_SCRUB_CLEAN ? "clean" :
	    scrub_why_words(one.scrub_why, one.scrub_guest));
	return (one.scrub == GPU_SCRUB_CLEAN ? 0 : 1);
}
