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
 * test_sleep_resume -- F10's sleep and the switch's resume, under QEMU.
 * An installed appliance disk boots on OVMF with ACPI S3 offered
 * (qemu_console --s3), the world user logs in, and the panel's power
 * menu puts the box to sleep; QMP wakes it.  Then the log must show, in
 * this order:
 *
 *   A  the monitor sleeps, the kernel enters S3, wakes from S3, and the
 *      monitor is awake (4 rows);
 *   B  the monitor's resume, after the wake, exactly once;
 *   C  the net VM's carrier up again, its count one past the count
 *      before the sleep, then the lease holds (2 rows);
 *   D  one "trunk: started" in the whole log: the trunk lived through it;
 *   E  qemu_console's exit 0, and a keyshot after the wake that is not
 *      one color (2 rows);
 *   F  after the wake, no RCU stall and no soft lockup, in the dom0 or
 *      the net VM, whose carrier line (C) proves its log is there: a
 *      sleep of SLEEP_S, past the stall timeout, with a clock that must
 *      not jump (kvm-clock: the host KVM marks each vCPU stopped).
 *
 * The disk is one the install proof kept (run-install-proof.sh with
 * KEEP_DISK=1), reused run after run, and qemu opens it read-write: this
 * run must write it no more than a boot does.  It installs nothing,
 * updates nothing and changes no slot; it boots, logs in, sleeps,
 * wakes, and qemu_console powers the guest off.
 *
 * usage: test_sleep_resume qemu_console [img]
 *   env: IMG          the installed disk (argv wins)
 *        SWM_WUSER    the world user (default marco)
 *        SWM_WPASS1   its password (default banana12, the proof's)
 *        OVMF         the firmware code (default edk2-x86_64-code.fd)
 *        OVMF_VARS    the vars template, copied (default edk2-i386-vars)
 * Needs /dev/kvm with nested KVM: the net VM runs inside the guest.
 */

#define _GNU_SOURCE

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"

#define PLAN		11
#define RUN_MS		(900 * 1000)
#define STOP_MS		10000

#define RE_SLEEPING	"monitor: sleeping"
#define RE_SUSPEND	"PM: suspend entry \\(deep\\)"
#define RE_WAKING	"Waking up from system sleep state S3"
#define RE_AWAKE	"monitor: awake"
#define RE_RESUME	"monitor: a resume"
#define RE_CARRIER	"carrier up again \\([0-9]+, count [0-9]+\\)"
#define RE_LEASE	"the lease holds"
#define RE_TRUNK	"trunk: started"
#define RE_STALL	"detected (expedited )?stalls? on CPUs|self-detected stall|" \
			"soft lockup"
#define SLEEP_S		"60"	/* past RCU_CPU_STALL_TIMEOUT, 21 s */

static char	dir[] = "/tmp/swm-sleep.XXXXXX";
static char	logp[64], varsp[64], shotp[64];

static const char *
env_or(const char *name, const char *def)
{
	const char	*v = getenv(name);

	return (v != NULL && *v != '\0' ? v : def);
}

/* kvm_intel's or kvm_amd's nested parameter is Y or 1. */
static int
nested_kvm(void)
{
	static const char	*p[] = {
		"/sys/module/kvm_intel/parameters/nested",
		"/sys/module/kvm_amd/parameters/nested",
	};
	char			 c;
	size_t			 i;
	int			 fd;

	for (i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
		if ((fd = open(p[i], O_RDONLY | O_CLOEXEC)) == -1)
			continue;
		if (read(fd, &c, 1) == 1 && (c == 'Y' || c == '1')) {
			(void)close(fd);
			return (1);
		}
		(void)close(fd);
	}
	return (0);
}

static int
copy_file(const char *from, const char *to)
{
	char	buf[65536];
	ssize_t	n;
	int	in, out, rv = -1;

	if ((in = open(from, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	if ((out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) == -1) {
		(void)close(in);
		return (-1);
	}
	for (;;) {
		n = read(in, buf, sizeof(buf));
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				rv = 0;
			break;
		}
		if (write(out, buf, (size_t)n) != n)
			break;
	}
	(void)close(in);
	if (close(out) != 0)
		rv = -1;
	return (rv);
}

/*
 * A P6 screendump: 1 when two pixels differ, 0 one color, -1 not a
 * readable P6 of 8-bit samples.
 */
static int
ppm_varied(const char *path)
{
	unsigned char	*px;
	size_t		 n, i;
	FILE		*f;
	int		 w, h, max, rv = -1;

	if ((f = fopen(path, "re")) == NULL)
		return (-1);
	if (fscanf(f, "P6 %d %d %d", &w, &h, &max) != 3 || w <= 0 ||
	    h <= 0 || max <= 0 || max > 255 || fgetc(f) == EOF) {
		(void)fclose(f);
		return (-1);
	}
	n = (size_t)w * (size_t)h * 3;
	if ((px = malloc(n)) == NULL) {
		(void)fclose(f);
		return (-1);
	}
	if (fread(px, 1, n, f) == n) {
		rv = 0;
		for (i = 3; i < n; i += 3)
			if (memcmp(px, px + i, 3) != 0) {
				rv = 1;
				break;
			}
	}
	free(px);
	(void)fclose(f);
	return (rv);
}

/* The count in a carrier line at offset at, or -1. */
static long
carrier_count(struct e2e_log *l, long at)
{
	char		 line[512];
	const char	*p;

	if (at < 0)
		return (-1);
	e2e_log_line(l, at, line, sizeof(line));
	if ((p = strstr(line, "count ")) == NULL)
		return (-1);
	return (strtol(p + 6, NULL, 10));
}

/* The first match past the line at prev, or -1 when prev is none. */
static long
after(struct e2e_log *l, const char *re, long prev)
{
	if (prev < 0)
		return (-1);
	return (e2e_log_find(l, re, (size_t)prev + 1));
}

static void
show(struct e2e_log *l, long at)
{
	char	line[512];

	if (at < 0)
		return;
	e2e_log_line(l, at, line, sizeof(line));
	tally_detail("%s", line);
}

static int
run(const char *qc, const char *img, const char *user, const char *pass,
    const char *ovmf)
{
	static char	 pathenv[4096], passenv[256];
	char		*envp[] = { pathenv, passenv, NULL };
	const char	*argv[] = {
		qc, "--img", img, "--nvme-disk", "--net",
		"--ovmf", ovmf, "--vars", varsp, "--s3",
		"--mem", "3072",
		"--expect", "username: ", "--send", user,
		"--expect", "password: ", "--send-env", "SWM_TEST_PASS",
		"--done", "session ab: launched", "--nogo", "launch failed",
		"--timeout", "300", "--settle", "12", "--wait", "75",
		"--sleep-wake", SLEEP_S, "--keyshot", shotp,
		"--want", "PM: suspend entry (deep)",
		"--want", "monitor: awake",
		"--want", "monitor: a resume",
		"--want", "carrier up again",
		"--want", "the lease holds",
		NULL
	};
	struct e2e_child	 c;
	pid_t			 pid;
	int			 out, pfd, st = -1;

	if (snprintf(pathenv, sizeof(pathenv), "PATH=%s",
	    env_or("PATH", "/usr/bin:/bin")) >= (int)sizeof(pathenv) ||
	    snprintf(passenv, sizeof(passenv), "SWM_TEST_PASS=%s", pass) >=
	    (int)sizeof(passenv)) {
		tally_detail("PATH or the password too long");
		return (-1);
	}
	if ((out = open(logp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) == -1) {
		tally_detail("%s: %s", logp, strerror(errno));
		return (-1);
	}
	memset(&c, 0, sizeof(c));
	c.argv = (char *const *)argv;
	c.envp = envp;
	c.netns = -1;
	c.out = out;
	c.in = -1;
	pid = e2e_spawn(&c, &pfd);
	(void)close(out);
	explicit_bzero(passenv, sizeof(passenv));
	if (pid == -1) {
		tally_detail("%s: %s", qc, strerror(errno));
		return (-1);
	}
	/* No pidfd, no deadline: a hung wake would block the run. */
	if (pfd == -1) {
		tally_detail("qemu_console: no pidfd, so no deadline: TERM");
		(void)kill(pid, SIGTERM);
		while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
			;
		return (-1);
	}
	if (e2e_pidfd_wait(pfd, RUN_MS) != 0) {
		tally_detail("qemu_console past %d s, or stopped: TERM",
		    RUN_MS / 1000);
		st = e2e_stop(pid, pfd, STOP_MS);
		(void)close(pfd);
		return (st == -1 ? -1 : 1000);
	}
	(void)close(pfd);
	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		;
	if (!WIFEXITED(st))
		return (1000);
	return (WEXITSTATUS(st));
}

static void
cleanup(void)
{
	(void)unlink(logp);
	(void)unlink(varsp);
	(void)unlink(shotp);
	if (rmdir(dir) != 0)
		printf("  left %s: %s\n", dir, strerror(errno));
}

int
main(int argc, char *argv[])
{
	struct e2e_log	 l;
	const char	*qc, *img, *user, *pass, *ovmf, *vars;
	long		 s, p, w, a, r, c, h, at, before, m;
	int		 rc, v, ok;

	tally_plan(PLAN);
	e2e_signals();
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: test_sleep_resume qemu_console "
		    "[img]\n");
		return (2);
	}
	qc = argv[1];
	img = argc == 3 ? argv[2] : env_or("IMG", NULL);
	user = env_or("SWM_WUSER", "marco");
	pass = env_or("SWM_WPASS1", "banana12");
	ovmf = env_or("OVMF", "/usr/share/qemu/edk2-x86_64-code.fd");
	vars = env_or("OVMF_VARS", "/usr/share/qemu/edk2-i386-vars.fd");

	if (access("/dev/kvm", R_OK | W_OK) != 0)
		tally_skip("no /dev/kvm this user can open");
	if (!nested_kvm())
		tally_skip("no nested KVM (kvm_intel or kvm_amd nested=N): "
		    "the net VM runs inside the guest");
	if (img == NULL)
		tally_skip("no IMG: make one with KEEP_DISK=1 DISK=<path> "
		    "sh scripts/appliance/run-install-proof.sh");
	if (access(img, R_OK | W_OK) != 0)
		tally_skip("IMG %s: %s", img, strerror(errno));
	if (access(ovmf, R_OK) != 0 || access(vars, R_OK) != 0)
		tally_skip("no OVMF (%s, %s)", ovmf, vars);
	if (access(qc, X_OK) != 0)
		tally_skip("%s: %s", qc, strerror(errno));

	if (mkdtemp(dir) == NULL) {
		printf("FAIL: mkdtemp %s: %s\n", dir, strerror(errno));
		return (1);
	}
	(void)snprintf(logp, sizeof(logp), "%s/qemu_console.log", dir);
	(void)snprintf(varsp, sizeof(varsp), "%s/vars.fd", dir);
	(void)snprintf(shotp, sizeof(shotp), "%s/woke.ppm", dir);
	if (copy_file(vars, varsp) != 0) {
		printf("FAIL: copy %s: %s\n", vars, strerror(errno));
		return (1);
	}
	printf("=== sleep and resume: %s, log %s ===\n", img, logp);
	fflush(stdout);
	rc = run(qc, img, user, pass, ovmf);

	if (e2e_log_open(&l, logp) != 0) {
		printf("FAIL: %s: %s\n", logp, strerror(errno));
		return (1);
	}
	(void)e2e_log_poll(&l);

	/* A: sleep, S3, the wake, the monitor awake, in that order. */
	s = e2e_log_find(&l, RE_SLEEPING, 0);
	if (!tally_check(s >= 0, "A: the monitor sleeps"))
		tally_detail("no \"%s\"", RE_SLEEPING);
	p = after(&l, RE_SUSPEND, s);
	if (!tally_check(p >= 0, "A: then the kernel enters S3"))
		tally_detail("no \"%s\" after it", RE_SUSPEND);
	w = after(&l, RE_WAKING, p);
	if (!tally_check(w >= 0, "A: then it wakes from S3"))
		tally_detail("no \"%s\" after it", RE_WAKING);
	a = after(&l, RE_AWAKE, w);
	if (!tally_check(a >= 0, "A: then the monitor is awake"))
		tally_detail("no \"%s\" after it", RE_AWAKE);

	/* B: one resume, after the wake. */
	r = after(&l, RE_RESUME, a);
	v = e2e_log_count(&l, RE_RESUME, 0);
	if (!tally_check(r >= 0 && v == 1,
	    "B: the monitor's resume, after the wake, once"))
		tally_detail("%s after it, %d in the log",
		    r >= 0 ? "one" : "none", v);

	/* C: the carrier's count one past the sleep's, then the lease. */
	before = -1;
	for (at = e2e_log_find(&l, RE_CARRIER, 0); at >= 0 &&
	    (s < 0 || at < s); at = after(&l, RE_CARRIER, at))
		before = carrier_count(&l, at);
	if (s < 0)
		before = -1;
	c = after(&l, RE_CARRIER, r);
	m = carrier_count(&l, c);
	ok = c >= 0 && m >= 0 && (before < 0 || m == before + 1);
	if (!tally_check(ok, "C: the net VM's carrier up again after the "
	    "resume, count %ld (%ld before the sleep)", m, before))
		show(&l, c);
	h = after(&l, RE_LEASE, c);
	if (!tally_check(h >= 0, "C: then the lease holds"))
		tally_detail("no \"%s\" after it", RE_LEASE);

	/* D: the trunk was never started again. */
	v = e2e_log_count(&l, RE_TRUNK, 0);
	tally_check(v == 1, "D: one \"trunk: started\" in the log (%d)", v);

	/* E: qemu_console's verdict and the screen after the wake. */
	if (!tally_check(rc == 0, "E: qemu_console exits 0 (%d)", rc))
		e2e_log_show(&l, "qemu_console|qemu-system", 0, 10);
	v = ppm_varied(shotp);
	tally_check(v == 1, "E: the keyshot after the wake is not one color"
	    " (%s)", v == 1 ? "varied" : v == 0 ? "one color" : "unreadable");

	/* F: no stall after the wake; C's line proves the net VM's log. */
	at = w < 0 ? -1 : e2e_log_find(&l, RE_STALL, (size_t)w);
	if (!tally_check(w >= 0 && c >= 0 && at < 0, "F: no RCU stall or "
	    "soft lockup after a %s s sleep", SLEEP_S))
		show(&l, at);

	e2e_log_close(&l);
	rc = tally_done();
	if (rc == 0)
		cleanup();
	else
		printf("the run's files: %s\n", dir);
	return (rc);
}
