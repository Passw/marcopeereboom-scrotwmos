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
 * test_power_off -- a VM session's own end at the power button, under
 * QEMU (doc/open-questions.html #open-destroy).  An installed appliance
 * disk boots on OVMF, the decoy world's user logs in -- its session is a
 * VM -- and once its guest answers the bus handshake QMP presses the
 * power button.  The end tells every session to stop (its SHUTDOWN); the
 * guest powers itself off and its bus closing destroys the session.  The
 * log must show:
 *
 *   A  the session destroyed;
 *   B  after the end told it to stop, its guest powered itself off, and
 *      no VMM stopped its guest on a signal;
 *   C  qemu_console's exit 0: the box powered off.
 *
 * D, the log on swmdata as it comes, E, F3 on the boot before, and F, a
 * compositor crash, boot the disk again (their comments below).
 *
 * The disk is one the install proof kept (run-install-proof.sh with
 * KEEP_DISK=1), as test_sleep_resume's; it boots, logs in and powers off.
 *
 * usage: test_power_off qemu_console [img]
 *   env: IMG          the installed disk (argv wins)
 *        SWM_DUSER    the decoy world's user (default decoy)
 *        SWM_WPASS3   its password (default decoy123, the proof's)
 *        OVMF         the firmware code (default edk2-x86_64-code.fd)
 *        OVMF_VARS    the vars template, copied (default edk2-i386-vars)
 * Needs /dev/kvm with nested KVM: the session's VM runs inside the guest.
 */

#define _GNU_SOURCE

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"

#define PLAN		6
#define RUN_MS		(600 * 1000)
#define STOP_MS		10000

#define RE_END		"the end: [0-9]+ session\\(s\\) told to stop"
#define RE_DESTROY	"session decoy: destroying"
#define RE_OFF		"swm-vmm: guest powered off"
#define RE_SIGNAL	"swm-vmm: signal [0-9]+, stopping guest"
#define CRASH_KEY	"ctrl alt shift pause"	/* a TEST swm-wl's */
#define RE_CRASHED	"monitor: swm-wl crashed: signal 11"
#define RE_BEFORE	"monitor: the boot before ended in a swm-wl crash"

static char	dir[] = "/tmp/swm-poweroff.XXXXXX";
static char	logp[64], varsp[64];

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
 * One boot of img to the session's handshake, then: with off the power
 * button; with crash the TEST swm-wl's crash key, and its line awaited;
 * neither, qemu ended there (a cut).  want, a line the serial must show.
 */
static int
run(const char *qc, const char *img, const char *user, const char *pass,
    const char *ovmf, const char *log, int off, int crash, const char *want)
{
	static char	 pathenv[4096], passenv[256];
	char		*envp[] = { pathenv, passenv, NULL };
	const char	*argv[] = {
		qc, "--img", img, "--nvme-disk", "--net",
		"--ovmf", ovmf, "--vars", varsp,
		"--mem", "3072",
		"--expect", "username: ", "--send", user,
		"--expect", "password: ", "--send-env", "SWM_TEST_PASS",
		"--done", "session decoy: handshake ok",
		"--nogo", "launch failed",
		"--timeout", "300", "--settle", "12", "--wait", "10",
		"--want", want != NULL ? want : "handshake ok",
		/* off: F3 on the boot before (E), then the button. */
		crash || off ? "--key" : NULL,
		crash ? CRASH_KEY : "meta_l f3",
		crash ? "--until" : "--key",
		crash ? "then the machine restarts" : "left",
		crash ? NULL : "--until", "panel 3: 1 boot before",
		"--powerdown",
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
	if ((out = open(log, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) == -1) {
		tally_detail("%s: %s", log, strerror(errno));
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
	/* No pidfd, no deadline: a hung power-off would block the run. */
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

/*
 * The boot logs off img's swmdata into out, by read-boot-log.sh as root
 * (the world's credential opens swmdata, read-only): 0, or -1.  The
 * password goes in the environment, never on an argv.
 */
static int
read_logs(const char *img, const char *user, const char *pass,
    const char *out)
{
	char	cmd[1024];
	int	st;

	if (snprintf(cmd, sizeof(cmd), "sudo -n --preserve-env=SWM_WPASS sh "
	    "'%s' '%s' '%s' '%s' >/dev/null 2>&1",
	    env_or("READ_BOOT_LOG", "../scripts/appliance/read-boot-log.sh"),
	    img, user, out) >= (int)sizeof(cmd) ||
	    setenv("SWM_WPASS", pass, 1) != 0)
		return (-1);
	st = system(cmd);
	(void)unsetenv("SWM_WPASS");
	return (st == 0 ? 0 : -1);
}

/* A file whole, NUL-terminated, into *buf (the caller frees): 0, or -1. */
static int
slurp(const char *path, char **buf)
{
	struct stat	st;
	ssize_t		n;
	int		fd;

	*buf = NULL;
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	if (fstat(fd, &st) != 0 || (*buf = malloc((size_t)st.st_size +
	    1)) == NULL ||
	    (n = read(fd, *buf, (size_t)st.st_size)) != st.st_size) {
		(void)close(fd);
		free(*buf);
		*buf = NULL;
		return (-1);
	}
	(*buf)[n] = '\0';
	(void)close(fd);
	return (0);
}

/*
 * The user records of a saved log, as the monitor counts them for F3: a
 * line that starts with its priority, a facility past the kernel's.
 */
static long
user_records(const char *log)
{
	const char	*l;
	char		*e;
	long		 n = 0, pri;

	for (l = log; l != NULL && *l != '\0'; l = strchr(l, '\n'),
	    l = l != NULL ? l + 1 : NULL) {
		if (*l < '0' || *l > '9')
			continue;
		pri = strtol(l, &e, 10);
		if (*e == ',' && (pri >> 3) != 0)
			n++;
	}
	return (n);
}

/* nftw's: each file and directory of the run's, removed. */
static int
rm_one(const char *path, const struct stat *sb, int flag, struct FTW *f)
{
	(void)sb;
	(void)flag;
	(void)f;
	return (remove(path) != 0 ? -1 : 0);
}

static void
cleanup(void)
{
	if (nftw(dir, rm_one, 8, FTW_DEPTH | FTW_PHYS) != 0)
		printf("  left %s: %s\n", dir, strerror(errno));
}

int
main(int argc, char *argv[])
{
	struct e2e_log	 l;
	const char	*qc, *img, *user, *pass, *ovmf, *vars;
	char		 la[64], lb[64], lcut[64], lafter[64], p[96];
	char		 lc[64], lcrash[64], lnext[64];
	char		*a0 = NULL, *b1 = NULL, *b2 = NULL, *after = NULL;
	char		*c;
	long		 d, e, o, s, shown, saved;
	int		 rc, ok;

	tally_plan(PLAN);
	e2e_signals();
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: test_power_off qemu_console [img]\n");
		return (2);
	}
	qc = argv[1];
	img = argc == 3 ? argv[2] : env_or("IMG", NULL);
	user = env_or("SWM_DUSER", "decoy");
	pass = env_or("SWM_WPASS3", "decoy123");
	ovmf = env_or("OVMF", "/usr/share/qemu/edk2-x86_64-code.fd");
	vars = env_or("OVMF_VARS", "/usr/share/qemu/edk2-i386-vars.fd");

	if (access("/dev/kvm", R_OK | W_OK) != 0)
		tally_skip("no /dev/kvm this user can open");
	if (!nested_kvm())
		tally_skip("no nested KVM (kvm_intel or kvm_amd nested=N): "
		    "the session's VM runs inside the guest");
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
	if (copy_file(vars, varsp) != 0) {
		printf("FAIL: copy %s: %s\n", vars, strerror(errno));
		return (1);
	}
	printf("=== power-off: %s, log %s ===\n", img, logp);
	fflush(stdout);
	rc = run(qc, img, user, pass, ovmf, logp, 1, 0, NULL);

	if (e2e_log_open(&l, logp) != 0) {
		printf("FAIL: %s: %s\n", logp, strerror(errno));
		return (1);
	}
	(void)e2e_log_poll(&l);

	/* A: the power button destroys the session. */
	d = e2e_log_find(&l, RE_DESTROY, 0);
	if (!tally_check(d >= 0, "A: the decoy's session is destroyed"))
		tally_detail("no \"%s\"", RE_DESTROY);

	/* B: its guest's own end after the end's SHUTDOWN, no signal's. */
	e = e2e_log_find(&l, RE_END, 0);
	o = e < 0 ? -1 : e2e_log_find(&l, RE_OFF, (size_t)e);
	s = e < 0 ? -1 : e2e_log_find(&l, RE_SIGNAL, (size_t)e);
	if (!tally_check(o >= 0 && s < 0, "B: told to stop, its guest powered "
	    "itself off, stopped by no signal"))
		e2e_log_show(&l, "the end|destroying|stopping guest|"
		    "powered off", 0, 10);

	/* C: qemu_console's verdict: the box powered off. */
	if (!tally_check(rc == 0, "C: qemu_console exits 0 (%d)", rc))
		e2e_log_show(&l, "qemu_console|qemu-system", 0, 10);

	e2e_log_close(&l);

	/*
	 * D: the log on swmdata as it comes.  The logs read after
	 * that clean power-off (a); a boot cut at the session's handshake --
	 * qemu ended, no shutdown -- and a clean one after it, whose mount
	 * replays swmdata's journal; the logs read again (b).  The cut boot
	 * rotated at its start and wrote as it ran: b's boot-1.log is its
	 * own, past the handshake, and b's boot-2.log is a's boot-0.log.  A
	 * log written only at the exit loses the cut boot whole: b's boot-1
	 * would be a's boot-0.
	 */
	(void)snprintf(la, sizeof(la), "%s/a", dir);
	(void)snprintf(lb, sizeof(lb), "%s/b", dir);
	(void)snprintf(lcut, sizeof(lcut), "%s/cut.log", dir);
	(void)snprintf(lafter, sizeof(lafter), "%s/after.log", dir);
	(void)snprintf(p, sizeof(p), "%s/boot-0.log", la);
	ok = rc == 0 && read_logs(img, user, pass, la) == 0 &&
	    slurp(p, &a0) == 0;
	ok = ok && run(qc, img, user, pass, ovmf, lcut, 0, 0, NULL) >= 0 &&
	    run(qc, img, user, pass, ovmf, lafter, 1, 0, NULL) == 0 &&
	    read_logs(img, user, pass, lb) == 0;
	(void)snprintf(p, sizeof(p), "%s/boot-1.log", lb);
	ok = ok && slurp(p, &b1) == 0;
	(void)snprintf(p, sizeof(p), "%s/boot-2.log", lb);
	ok = ok && slurp(p, &b2) == 0;
	if (!tally_check(ok && strcmp(b2, a0) == 0 && strcmp(b1, a0) != 0 &&
	    strstr(b1, "session decoy: handshake ok") != NULL,
	    "D: a boot cut at the handshake kept its log on swmdata, its "
	    "lines past the handshake"))
		tally_detail("read: %s; boot-2 is a's boot-0: %s; boot-1 has "
		    "the handshake: %s", ok ? "yes" : "no",
		    ok && strcmp(b2, a0) == 0 ? "yes" : "no",
		    ok && strstr(b1, "session decoy: handshake ok") != NULL ?
		    "yes" : "no");

	/*
	 * E: F3 on the boot before.  The clean boot's F3, Left: swm-wl says
	 * how many lines the monitor gave for one boot back, and that is
	 * every user record of the cut boot's log on swmdata, b's boot-1.
	 */
	shown = -1;
	if (ok && slurp(lafter, &after) == 0 &&
	    (c = strstr(after, "panel 3: 1 boot before, ")) != NULL)
		(void)sscanf(c, "panel 3: 1 boot before, %ld lines", &shown);
	saved = ok ? user_records(b1) : -1;
	if (!tally_check(shown > 0 && shown == saved, "E: F3's Left shows "
	    "the boot before, every user line of its saved log"))
		tally_detail("F3 said %ld lines, boot-1.log holds %ld", shown,
		    saved);
	free(after);
	free(a0);
	free(b1);
	free(b2);

	/*
	 * F: a compositor crash.  The TEST swm-wl's crash key past the
	 * handshake: the monitor says the crash, stops the worlds and
	 * restarts the machine (qemu, -no-reboot, ends there).  The next
	 * boot raises the crash's alert and says so; the logs read after
	 * its clean power-off hold both: boot-1.log the crash, boot-0.log
	 * the alert.
	 */
	b1 = b2 = NULL;
	(void)snprintf(lc, sizeof(lc), "%s/c", dir);
	(void)snprintf(lcrash, sizeof(lcrash), "%s/crash.log", dir);
	(void)snprintf(lnext, sizeof(lnext), "%s/next.log", dir);
	ok = run(qc, img, user, pass, ovmf, lcrash, 0, 1, RE_CRASHED) == 0 &&
	    run(qc, img, user, pass, ovmf, lnext, 1, 0, RE_BEFORE) == 0 &&
	    read_logs(img, user, pass, lc) == 0;
	(void)snprintf(p, sizeof(p), "%s/boot-1.log", lc);
	ok = ok && slurp(p, &b1) == 0;
	(void)snprintf(p, sizeof(p), "%s/boot-0.log", lc);
	ok = ok && slurp(p, &b2) == 0;
	if (!tally_check(ok && strstr(b1, RE_CRASHED) != NULL &&
	    strstr(b2, RE_BEFORE) != NULL, "F: a swm-wl crash is said, "
	    "and the next boot raises its alert"))
		tally_detail("ran and read: %s; boot-1 says the crash: %s; "
		    "boot-0 the alert: %s", ok ? "yes" : "no",
		    ok && strstr(b1, RE_CRASHED) != NULL ? "yes" : "no",
		    ok && strstr(b2, RE_BEFORE) != NULL ? "yes" : "no");
	free(b1);
	free(b2);
	rc = tally_done();
	if (rc == 0)
		cleanup();
	else
		printf("the run's files: %s\n", dir);
	return (rc);
}
