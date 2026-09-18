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
 * Boot an encrypted install image under qemu/OVMF and type the LUKS
 * passphrase at both prompts (GRUB cryptomount, then dracut) on the serial
 * console.  Succeed when the expected boot marker appears.
 *
 * The guest serial is the child qemu's stdio; we read it and, when an
 * "Enter passphrase for ..." prompt appears, write the passphrase followed
 * by a carriage return -- GRUB reads the serial raw and takes CR (not NL)
 * as Enter; the kernel tty maps CR->NL, so CR satisfies dracut too.  The
 * passphrase is passed in the environment (SWM_TEST_PASS), never on argv.
 *
 * C, not python: the regress tree is C + POSIX sh, no interpreter dep.
 *
 * usage: qemu_unlock --img F --ovmf F --vars F --expect S [--timeout N]
 *                    [--max-prompts N]
 */

#define _GNU_SOURCE
#include <sys/select.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROMPT		"Enter passphrase for"
#define READ_CHUNK	4096
#define QARGV_MAX	32
#define SETTLE_SECS	1	/* wait after a prompt before typing (tty raw-mode race) */

/* Parse a strictly-positive integer argument, or die. */
static int
parse_pos(const char *s, const char *name)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v <= 0 || v > 100000)
		errx(2, "%s: bad value '%s'", name, s);
	return ((int)v);
}

/* Write the whole buffer, retrying short and interrupted writes. */
static int
write_all(int fd, const char *buf, size_t len)
{
	size_t	off = 0;

	while (off < len) {
		ssize_t	w = write(fd, buf + off, len - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		off += (size_t)w;
	}
	return (0);
}

static char	*logbuf;
static size_t	 loglen, logcap;

static void
log_append(const char *buf, size_t n)
{
	if (loglen + n + 1 > logcap) {
		size_t	 ncap = logcap ? logcap * 2 : 65536;
		char	*np;

		while (ncap < loglen + n + 1)
			ncap *= 2;
		if ((np = realloc(logbuf, ncap)) == NULL)
			err(1, "realloc");
		logbuf = np;
		logcap = ncap;
	}
	memcpy(logbuf + loglen, buf, n);
	loglen += n;
	logbuf[loglen] = '\0';
}

static const char *
arg_after(int argc, char **argv, int *i, const char *name)
{
	if (*i + 1 >= argc)
		errx(2, "%s needs a value", name);
	return (argv[++(*i)]);
}

int
main(int argc, char **argv)
{
	const char	*img = NULL, *ovmf = NULL, *vars = NULL, *expect = NULL;
	const char	*passwd;
	char		*qargv[QARGV_MAX];
	int		 timeout = 180, max_prompts = 4;
	int		 inpipe[2], outpipe[2];
	int		 i, qn, answers = 0, rc = 1, child_exited = 0;
	size_t		 search_from = 0;
	pid_t		 pid;
	time_t		 deadline;
	int		 status;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--img") == 0)
			img = arg_after(argc, argv, &i, "--img");
		else if (strcmp(argv[i], "--ovmf") == 0)
			ovmf = arg_after(argc, argv, &i, "--ovmf");
		else if (strcmp(argv[i], "--vars") == 0)
			vars = arg_after(argc, argv, &i, "--vars");
		else if (strcmp(argv[i], "--expect") == 0)
			expect = arg_after(argc, argv, &i, "--expect");
		else if (strcmp(argv[i], "--timeout") == 0)
			timeout = parse_pos(arg_after(argc, argv, &i,
			    "--timeout"), "--timeout");
		else if (strcmp(argv[i], "--max-prompts") == 0)
			max_prompts = parse_pos(arg_after(argc, argv, &i,
			    "--max-prompts"), "--max-prompts");
		else
			errx(2, "unknown argument: %s", argv[i]);
	}
	if (img == NULL || ovmf == NULL || vars == NULL || expect == NULL)
		errx(2, "usage: qemu_unlock --img F --ovmf F --vars F "
		    "--expect S [--timeout N] [--max-prompts N]");
	if ((passwd = getenv("SWM_TEST_PASS")) == NULL)
		errx(2, "SWM_TEST_PASS not set");

	/* Build the qemu argv (split pflash; serial on our pipe pair). */
	qn = 0;
	qargv[qn++] = (char *)"qemu-system-x86_64";
	qargv[qn++] = (char *)"-M"; qargv[qn++] = (char *)"q35";
	qargv[qn++] = (char *)"-cpu"; qargv[qn++] = (char *)"host";
	qargv[qn++] = (char *)"-m"; qargv[qn++] = (char *)"2048";
	qargv[qn++] = (char *)"-enable-kvm";
	qargv[qn++] = (char *)"-drive";
	{
		static char code[512];
		if (snprintf(code, sizeof(code),
		    "if=pflash,unit=0,format=raw,readonly=on,file=%s", ovmf) >=
		    (int)sizeof(code))
			errx(2, "ovmf path too long");
		qargv[qn++] = code;
	}
	qargv[qn++] = (char *)"-drive";
	{
		static char v[512];
		if (snprintf(v, sizeof(v),
		    "if=pflash,unit=1,format=raw,file=%s", vars) >=
		    (int)sizeof(v))
			errx(2, "vars path too long");
		qargv[qn++] = v;
	}
	qargv[qn++] = (char *)"-drive";
	{
		static char d[512];
		if (snprintf(d, sizeof(d), "file=%s,format=raw,if=virtio",
		    img) >= (int)sizeof(d))
			errx(2, "img path too long");
		qargv[qn++] = d;
	}
	qargv[qn++] = (char *)"-device"; qargv[qn++] = (char *)"virtio-gpu";
	qargv[qn++] = (char *)"-display"; qargv[qn++] = (char *)"none";
	qargv[qn++] = (char *)"-serial"; qargv[qn++] = (char *)"stdio";
	qargv[qn++] = (char *)"-monitor"; qargv[qn++] = (char *)"none";
	qargv[qn++] = (char *)"-no-reboot";
	qargv[qn] = NULL;

	if (pipe(inpipe) != 0 || pipe(outpipe) != 0)
		err(1, "pipe");
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		int	nul = open("/dev/null", O_WRONLY);

		if (dup2(inpipe[0], STDIN_FILENO) < 0 ||
		    dup2(outpipe[1], STDOUT_FILENO) < 0)
			_exit(127);
		if (nul >= 0) {
			(void)dup2(nul, STDERR_FILENO);
			(void)close(nul);	/* don't leak it into qemu */
		}
		(void)close(inpipe[0]); (void)close(inpipe[1]);
		(void)close(outpipe[0]); (void)close(outpipe[1]);
		execvp(qargv[0], qargv);
		_exit(127);
	}
	(void)close(inpipe[0]);
	(void)close(outpipe[1]);
	(void)signal(SIGPIPE, SIG_IGN);

	deadline = time(NULL) + timeout;
	for (;;) {
		fd_set		rfds;
		struct timeval	tv = { 1, 0 };
		char		buf[READ_CHUNK];
		char		*hit;
		ssize_t		n;
		int		sel;

		if (time(NULL) >= deadline)
			break;
		FD_ZERO(&rfds);
		FD_SET(outpipe[0], &rfds);
		sel = select(outpipe[0] + 1, &rfds, NULL, NULL, &tv);
		if (sel < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (sel > 0 && FD_ISSET(outpipe[0], &rfds)) {
			n = read(outpipe[0], buf, sizeof(buf));
			if (n <= 0)
				break;
			log_append(buf, (size_t)n);
			if (strstr(logbuf, expect) != NULL) {
				rc = 0;
				break;
			}
			/*
			 * Answer each new prompt exactly once, in order:
			 * advance past a matched prompt so the same one is not
			 * re-answered, but a later (dracut, or a re-prompt on a
			 * wrong key) prompt still is.
			 */
			while (answers < max_prompts && search_from <= loglen &&
			    (hit = strcasestr(logbuf + search_from, PROMPT))
			    != NULL) {
				search_from = (size_t)(hit - logbuf) +
				    strlen(PROMPT);
				/*
				 * Settle before typing: dracut prints the prompt
				 * and only then switches the tty to raw, no-echo
				 * password mode.  Typing the instant the prompt
				 * appears races that setup -- the passphrase lands
				 * in cooked mode, gets echoed, and dracut's read
				 * never sees a clean line, so the boot stalls.  A
				 * short wait lets the reader get ready.  (GRUB is
				 * already reading, so this only helps.)
				 */
				{
					struct timespec ts = { SETTLE_SECS, 0 };
					(void)nanosleep(&ts, NULL);
				}
				/* GRUB/dracut take CR as Enter; write it all. */
				if (write_all(inpipe[1], passwd,
				    strlen(passwd)) != 0 ||
				    write_all(inpipe[1], "\r", 1) != 0)
					break;
				answers++;
			}
		}
		if (waitpid(pid, &status, WNOHANG) == pid) {
			/* qemu exited; logbuf may still be NULL (silent early
			 * death) -- the marker was already caught above if
			 * present, so just guard and stop. */
			pid = -1;
			child_exited = 1;
			if (logbuf != NULL && strstr(logbuf, expect) != NULL)
				rc = 0;
			break;
		}
	}

	if (pid > 0) {
		(void)kill(pid, SIGTERM);
		for (i = 0; i < 50; i++) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				pid = -1;
				break;
			}
			{
				struct timespec ts = { 0, 100000000 };
				(void)nanosleep(&ts, NULL);
			}
		}
		if (pid > 0) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
		}
	}

	if (logbuf != NULL && loglen > 0)
		(void)fwrite(logbuf, 1, loglen, stdout);
	(void)fflush(stdout);
	fprintf(stderr, "\nqemu_unlock: %s (answered %d prompt(s))\n",
	    rc == 0 ? "reached marker" : "did NOT reach marker", answers);
	/*
	 * If qemu exited on its own without the marker, say how -- 127 means
	 * qemu failed to exec, a signal means it crashed, a clean exit with no
	 * marker means the guest never reached userspace.
	 */
	if (rc != 0 && child_exited) {
		if (WIFEXITED(status))
			fprintf(stderr, "qemu_unlock: qemu exited %d%s\n",
			    WEXITSTATUS(status),
			    WEXITSTATUS(status) == 127 ? " (failed to exec)" : "");
		else if (WIFSIGNALED(status))
			fprintf(stderr, "qemu_unlock: qemu killed by signal %d\n",
			    WTERMSIG(status));
	}
	free(logbuf);
	return (rc);
}
