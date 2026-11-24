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
 * The executor: run the plan the pure half computed.  Each command is
 * fork+exec of an argv, never a shell line, so there is no quoting to
 * get wrong and nothing the answer file can inject; the one step that
 * needs input (sfdisk's layout) is fed it on a pipe.  The first failure
 * stops the run -- a half-built disk is re-run from the top on a blank
 * one, not repaired in place.
 */

#include "installer/install.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/session.h"	/* write_exact */
#include "lib/libcompat/closefrom.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdio_ext.h>	/* __fpending */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* A tool's whole environment: the fixed PATH, nothing inherited. */
static char		tool_env_path[] = "PATH=" INSTALL_EXEC_PATH;
static char *const	tool_envp[] = { tool_env_path, NULL };

/*
 * Where the tools write: -1, the caller's stdout and stderr; or the file
 * swmtool install --log opened, set once there and back to -1 at its out:,
 * where it closes the file.  Process-wide, as the tools' environment is:
 * every child starts in run_cmd, however deep the caller (a fill, through
 * run_tool).
 */
static int		tool_log = -1;

/*
 * Child side: exec argv with envp, argv[0] resolved from INSTALL_EXEC_PATH
 * and never from an inherited PATH (execvp(3) and execvpe(3) both search
 * the caller's own PATH).  Returns only if every candidate failed.
 */
static void
exec_fixed_path(char *const argv[], char *const envp[])
{
	char		 path[PATH_MAX];
	const char	*d = INSTALL_EXEC_PATH;
	size_t		 n;
	int		 len;

	if (strchr(argv[0], '/') != NULL) {
		(void)execve(argv[0], argv, envp);
		return;
	}
	while (*d != '\0') {
		n = strcspn(d, ":");
		len = snprintf(path, sizeof(path), "%.*s/%s", (int)n, d,
		    argv[0]);
		if (len > 0 && (size_t)len < sizeof(path))
			(void)execve(path, argv, envp);
		d += n;
		if (*d == ':')
			d++;
	}
}

void
exec_log(int fd)
{
	tool_log = fd;
}

void
log_only(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	if (tool_log >= 0) {
		(void)fflush(stdout);
		(void)vdprintf(tool_log, fmt, ap);
	} else
		(void)vprintf(fmt, ap);
	va_end(ap);
}

/*
 * A line for the log alone, none without one: what the screen's
 * headings stand for (plan_execute), which the screen does not repeat.
 */
static void __attribute__((format(printf, 1, 2)))
log_file(const char *fmt, ...)
{
	va_list	ap;

	if (tool_log < 0)
		return;
	va_start(ap, fmt);
	(void)vdprintf(tool_log, fmt, ap);
	va_end(ap);
}

/* run_cmd's last child's exit status, or -1 (not run, or killed). */
static int	cmd_exit = -1;

int
run_cmd(const struct step *s, char *const envp[])
{
	int	pfd[2] = { -1, -1 }, ofd[2] = { -1, -1 };
	char	buf[4096];
	ssize_t	n;
	pid_t	pid, r;
	int	status, rc = -1, reaped = 0;

	cmd_exit = -1;
	if (s->input != NULL && pipe(pfd) != 0) {
		warn("pipe");
		return (-1);
	}
	/*
	 * With a step open and no log, the tool's words come through here
	 * to the screen: a word from it ends the step's line first.
	 */
	if (tool_log < 0 && step_on() && !s->ignore_fail && pipe(ofd) != 0) {
		warn("pipe");
		ofd[0] = ofd[1] = -1;
	}
	/* What was said before it, out first, and in its place. */
	step_flush();

	pid = fork();
	if (pid < 0) {
		warn("fork");
		if (s->input != NULL) {
			(void)close(pfd[0]);
			(void)close(pfd[1]);
		}
		if (ofd[0] >= 0) {
			(void)close(ofd[0]);
			(void)close(ofd[1]);
		}
		return (-1);
	}
	if (pid == 0) {
		/* Child: stdin is the pipe if there is input, else nothing. */
		if (s->input != NULL) {
			if (dup2(pfd[0], STDIN_FILENO) < 0)
				_exit(126);
			(void)close(pfd[0]);
			(void)close(pfd[1]);
		} else {
			int	nul = open("/dev/null", O_RDONLY);

			/* Never the caller's stdin: a tool must not ask the user. */
			if (nul < 0 || dup2(nul, STDIN_FILENO) < 0)
				_exit(126);
			(void)close(nul);
		}
		/* Capture stdout to a file when the step asks for it. */
		if (s->outpath != NULL) {
			int	out = open(s->outpath,
			    O_WRONLY | O_CREAT | O_TRUNC, 0644);

			if (out < 0)
				_exit(126);
			if (dup2(out, STDOUT_FILENO) < 0)
				_exit(126);
			(void)close(out);
		}
		/*
		 * The tools' words to the log, when there is one: the screen
		 * keeps swmtool's own.  A captured stdout stays captured.
		 */
		if (tool_log >= 0) {
			if (s->outpath == NULL &&
			    dup2(tool_log, STDOUT_FILENO) < 0) {
				warn("%s: stdout to log", s->argv[0]);
				_exit(126);
			}
			if (dup2(tool_log, STDERR_FILENO) < 0) {
				warn("%s: stderr to log", s->argv[0]);
				_exit(126);
			}
		} else if (ofd[1] >= 0) {
			if ((s->outpath == NULL &&
			    dup2(ofd[1], STDOUT_FILENO) < 0) ||
			    dup2(ofd[1], STDERR_FILENO) < 0)
				_exit(126);
		} else if (s->ignore_fail) {
			/* No log: a step allowed to fail says nothing. */
			int	nul = open("/dev/null", O_WRONLY);

			if (nul >= 0) {
				(void)dup2(nul, STDERR_FILENO);
				(void)close(nul);
			}
		}
		/* The tool inherits stdio only, never an installer fd. */
		closefrom(STDERR_FILENO + 1);
		/* The tool another user's, for good: said, or no exec. */
		if (s->become != NULL && s->become(s->uid, s->gid) != 0)
			_exit(126);
		/*
		 * Nor the installer's signal state: a caller may hold
		 * SIGINT/SIGTERM/SIGHUP and ignore SIGPIPE while it cleans
		 * up (provision.c), and the tool must still die of them.
		 */
		{
			sigset_t	none;

			(void)sigemptyset(&none);
			(void)sigprocmask(SIG_SETMASK, &none, NULL);
			(void)signal(SIGPIPE, SIG_DFL);
		}
		exec_fixed_path(s->argv, envp);
		warn("exec %s", s->argv[0]);
		_exit(127);
	}

	/* Parent: feed input, pass its words on, then reap. */
	if (s->input != NULL) {
		(void)close(pfd[0]);
		if (write_exact(pfd[1], s->input, strlen(s->input),
		    NULL) != 0)
			warn("write to %s", s->argv[0]);
		(void)close(pfd[1]);
	}
	/*
	 * Its words passed on until it ends, and what it left after: not
	 * until the pipe's end, which a process it left behind may hold.
	 */
	if (ofd[0] >= 0) {
		(void)close(ofd[1]);
		(void)fcntl(ofd[0], F_SETFL, O_NONBLOCK);
		for (;;) {
			struct pollfd	pf = { ofd[0], POLLIN, 0 };

			(void)poll(&pf, 1, 200);
			while ((n = read(ofd[0], buf, sizeof(buf))) > 0) {
				step_break();
				(void)write_exact(STDERR_FILENO, buf, (size_t)n,
				    NULL);
			}
			if (n == 0 || reaped)
				break;
			if ((r = waitpid(pid, &status, WNOHANG)) == pid)
				reaped = 1;	/* one more look, then done */
			else if (r < 0 && errno != EINTR) {
				warn("waitpid %s", s->argv[0]);
				break;
			}
		}
		(void)close(ofd[0]);
	}
	while (!reaped && waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			warn("waitpid %s", s->argv[0]);
			return (-1);
		}
	}
	/*
	 * How it ended, to the log with a step's line open on the screen
	 * (the step's "failed" says it there), else said.
	 */
	if (WIFEXITED(status)) {
		cmd_exit = WEXITSTATUS(status);
		if (WEXITSTATUS(status) == 0)
			rc = 0;
		else if (!s->ignore_fail && step_on() && tool_log >= 0)
			log_file("%s exited %d\n", s->argv[0],
			    WEXITSTATUS(status));
		else if (!s->ignore_fail)	/* plan_execute says that one */
			warnx("%s exited %d", s->argv[0], WEXITSTATUS(status));
	} else if (WIFSIGNALED(status)) {
		if (step_on() && tool_log >= 0)
			log_file("%s killed by signal %d\n", s->argv[0],
			    WTERMSIG(status));
		else
			warnx("%s killed by signal %d", s->argv[0],
			    WTERMSIG(status));
	}
	return (rc);
}

static int
write_file(const struct step *s)
{
	int	fd;

	fd = open(s->path, O_WRONLY | O_CREAT | O_TRUNC, s->mode);
	if (fd < 0) {
		warn("open %s", s->path);
		return (-1);
	}
	if (write_exact(fd, s->content, strlen(s->content), NULL) != 0) {
		warn("write %s", s->path);
		(void)close(fd);
		return (-1);
	}
	/* O_CREAT honours the umask; force the intended mode. */
	if (fchmod(fd, s->mode) != 0)
		warn("chmod %s", s->path);
	if (close(fd) != 0) {
		warn("close %s", s->path);
		return (-1);
	}
	return (0);
}

/*
 * The screen's steps, as OpenBSD's installer says them: "Doing X... "
 * left open while X runs, then "done." or "failed: why." on its line.
 * While a screen is open, stdout is held in its buffer (step_begin) and
 * the steps' own words go straight to the descriptor: a line of the
 * command's is found there before a step's word goes out (step_flush),
 * and it ends the open line first; a warning (warn(3), below), a
 * prompt, a tool's words and a write to the terminal itself end it the
 * same way (step_break: ask, run_cmd, tty_write).  A step so broken is
 * said again whole at its end, "Doing X... done.", so no word lands on
 * its line.  One screen for a plan's headings and a command's own
 * steps.
 */
static int	 step_on_now, step_open, step_broke;
static char	 step_what[256];

/* The steps' own words, straight to the screen's descriptor. */
static void
step_say(const char *s)
{
	(void)write_exact(STDERR_FILENO, s, strlen(s), NULL);
}

/*
 * What else was said while a step's line was open, held in stdout's
 * buffer: the line ended first, then it said.
 */
void
step_flush(void)
{
	if (step_open && __fpending(stdout) > 0) {
		step_say("\n");
		step_open = 0;
		step_broke = 1;
	}
	(void)fflush(stdout);
	(void)fflush(stderr);
}

/* The open step's line ended, for what is said next; said again whole. */
void
step_break(void)
{
	step_flush();
	if (step_open) {
		step_say("\n");
		step_open = 0;
		step_broke = 1;
	}
}

/* The open step's end: "done.", or "failed" and why; said again whole. */
static void
step_close(int ok, const char *why)
{
	step_flush();
	if (!step_open && !step_broke)
		return;
	if (step_broke) {
		step_say(step_what);
		step_say("... ");
	}
	if (ok)
		step_say("done.\n");
	else if (why == NULL || why[0] == '\0')
		step_say("failed.\n");
	else {
		step_say("failed: ");
		step_say(why);
		step_say(".\n");
	}
	step_open = step_broke = 0;
}

void
step_begin(void)
{
	if (step_on_now)
		return;
	(void)fflush(stdout);
	(void)fflush(stderr);
	(void)setvbuf(stdout, NULL, _IOFBF, BUFSIZ);
	step_on_now = 1;
	step_open = step_broke = 0;
}

void
step_end(int ok)
{
	if (!step_on_now)
		return;
	step_close(ok, NULL);
	(void)fflush(stdout);
	(void)fflush(stderr);
	(void)setvbuf(stdout, NULL, isatty(STDOUT_FILENO) ? _IOLBF : _IOFBF,
	    BUFSIZ);
	step_on_now = 0;
}

int
step_on(void)
{
	return (step_on_now);
}

void
step_next(const char *fmt, ...)
{
	va_list	ap;

	if (!step_on_now)
		return;
	step_close(1, NULL);
	va_start(ap, fmt);
	(void)vsnprintf(step_what, sizeof(step_what) - 4, fmt, ap);
	va_end(ap);
	step_say(step_what);
	step_say("... ");
	step_open = 1;
}

void
step_fail(const char *fmt, ...)
{
	char	why[256] = "";
	va_list	ap;

	if (fmt != NULL) {
		va_start(ap, fmt);
		(void)vsnprintf(why, sizeof(why), fmt, ap);
		va_end(ap);
	}
	if (step_open || step_broke)
		step_close(0, why);
	else {
		step_flush();
		warnx("%s", why[0] != '\0' ? why : "failed");
	}
}

/*
 * warn(3) and err(3), swmtool's own, as libc's say them, each first
 * ending a step's open line (step_break): the one place every warning
 * passes.  All eight, so no libc copy is linked beside them.
 */
void
vwarnx(const char *fmt, va_list ap)
{
	step_break();
	fprintf(stderr, "%s: ", program_invocation_short_name);
	if (fmt != NULL)
		(void)vfprintf(stderr, fmt, ap);
	(void)fputc('\n', stderr);
}

void
vwarn(const char *fmt, va_list ap)
{
	int	e = errno;

	step_break();
	fprintf(stderr, "%s: ", program_invocation_short_name);
	if (fmt != NULL) {
		(void)vfprintf(stderr, fmt, ap);
		fprintf(stderr, ": ");
	}
	fprintf(stderr, "%s\n", strerror(e));
}

void
warnx(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	vwarnx(fmt, ap);
	va_end(ap);
}

void
warn(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	vwarn(fmt, ap);
	va_end(ap);
}

void
verrx(int eval, const char *fmt, va_list ap)
{
	vwarnx(fmt, ap);
	exit(eval);
}

void
verr(int eval, const char *fmt, va_list ap)
{
	vwarn(fmt, ap);
	exit(eval);
}

void
errx(int eval, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	verrx(eval, fmt, ap);
}

void
err(int eval, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	verr(eval, fmt, ap);
}

/* A command's usage: install.h. */
void
usage_of(const char *cmd, const char *sub, const struct usage_line *t,
    size_t n)
{
	size_t	i;

	for (i = 0; sub != NULL && i < n; i++)
		if (strcmp(sub, t[i].sub) == 0) {
			fprintf(stderr, "usage: swmtool %s%s%s\n", cmd != NULL ?
			    cmd : "", cmd != NULL ? " " : "", t[i].line);
			return;
		}
	fprintf(stderr, "usage: swmtool %s%s", cmd != NULL ? cmd : "",
	    cmd != NULL ? " " : "");
	for (i = 0; i < n; i++)
		fprintf(stderr, "%s%s", i > 0 ? "|" : "", t[i].sub);
	fprintf(stderr, " ...\n");
}

/*
 * One step run: a write, a call, or a command, the command tried again
 * when it opts in (retries).  Its secret input wiped once consumed.  0,
 * or non-zero: failed.
 */
static int
step_run(struct step *s)
{
	int	rc, try;

	if (s->kind == STEP_WRITE)
		return (write_file(s));
	if (s->kind == STEP_CALL)
		return (s->call(s->arg));
	/*
	 * Retry a command that opts in: unmounting a tree the previous
	 * chroot step just left can hit a transient EBUSY while the kernel
	 * finishes releasing it.  A few short waits, not a lazy unmount that
	 * would leave the loop device busy for the caller.
	 */
	for (try = 0; ; try++) {
		rc = run_cmd(s, s->clean ? tool_envp : environ);
		if (rc == 0 || try >= s->retries)
			break;
		{
			struct timespec ts = { 0, 300000000 };

			(void)nanosleep(&ts, NULL);
		}
	}
	/*
	 * The secret (a passphrase) is done the instant the command has
	 * consumed it -- wipe it now, not later.
	 */
	if (s->secret && s->input != NULL) {
		size_t	n = strlen(s->input);

		(void)munlock(s->input, n + 1);
		explicit_bzero(s->input, n);
		free(s->input);
		s->input = NULL;
	}
	return (rc);
}

/* A teardown step that failed: its command, to run by hand. */
static void
step_left(const struct step *s)
{
	char	cmd[512] = "";
	size_t	j;

	for (j = 0; s->argv != NULL && s->argv[j] != NULL; j++) {
		if (j > 0)
			(void)strlcat(cmd, " ", sizeof(cmd));
		(void)strlcat(cmd, s->argv[j], sizeof(cmd));
	}
	warnx("%s: not done; run: %s", s->desc, cmd);
}

int
plan_execute(struct plan *p)
{
	size_t	i, failed;
	int	nhead, own = !step_on(), rc = -1;

	/*
	 * A child that exits before draining the sfdisk pipe would raise
	 * SIGPIPE in the parent; ignore it so the write fails with EPIPE
	 * and the step is reported, rather than the installer vanishing
	 * mid-partition.
	 */
	(void)signal(SIGPIPE, SIG_IGN);

	/*
	 * run_cmd resolves each tool from the fixed system PATH itself.  The
	 * steps' own children (chroot's command, the fill's tools)
	 * resolve from the PATH they inherit, so set that one too -- every
	 * one runs as root, so a hostile inherited PATH is fatal, not a
	 * warning.
	 */
	if (setenv("PATH", INSTALL_EXEC_PATH, 1) != 0) {
		warn("setenv PATH");
		return (-1);
	}

	/*
	 * A plan whose steps carry headings shows those alone, each on the
	 * step that starts it, "Heading...", and a failure ends its line;
	 * every step's own label goes to the log.  One with none
	 * shows each step.  Its steps are a screen of their own, or the
	 * next of one the caller opened (step_begin: one screen's steps
	 * across plans).
	 */
	for (i = 0, nhead = 0; i < p->n && !nhead; i++)
		nhead = p->step[i].heading != NULL;
	if (own)
		step_begin();
	for (i = 0, failed = 0; i < p->n; i++) {
		struct step	*s = &p->step[i];

		/*
		 * After a failure only the teardown runs: each step that
		 * undoes one before the failure (a mount, a mapper), so the
		 * same install runs again.  One that fails is said, with its
		 * command, for a hand to run.
		 */
		if (failed) {
			if (s->undoes == 0 || s->undoes >= failed)
				continue;
			log_file("step %zu: %s (after failure)\n", i + 1,
			    s->desc);
			if (step_run(s) != 0)
				step_left(s);
			continue;
		}
		if (!nhead)
			step_next("%s", s->desc);
		else {
			if (s->heading != NULL)
				step_next("%s", s->heading);
			log_file("step %zu: %s\n", i + 1, s->desc);
		}
		rc = step_run(s);
		if (rc != 0 && s->ignore_fail) {
			/* Best-effort step (e.g. tearing down a stale mapper). */
			log_file("      (non-fatal: step %zu, %s, failed; "
			    "continuing)\n", i + 1, s->desc);
			continue;
		}
		if (rc != 0) {
			/* Its heading's line again, the step's label why. */
			if (nhead)
				step_fail("%s", s->desc);
			else
				step_fail(NULL);
			/* A teardown of its own: its command, for a hand. */
			if (s->undoes != 0)
				step_left(s);
			failed = i + 1;
		}
	}
	rc = failed ? -1 : 0;
	if (own)
		step_end(rc == 0);
	return (rc);
}

int
run_tool_out(const char *desc, const char *const argv[], char *input,
    const char *outpath)
{
	struct step	s;

	memset(&s, 0, sizeof(s));
	s.kind = STEP_CMD;
	s.desc = (char *)desc;
	s.argv = (char **)argv;
	s.input = input;
	s.outpath = (char *)outpath;
	if (run_cmd(&s, tool_envp) != 0) {
		warnx("%s failed", desc);
		return (-1);
	}
	return (0);
}

int
run_tool(const char *desc, const char *const argv[], char *input)
{
	return (run_tool_out(desc, argv, input, NULL));
}

int
run_tool_exit(const char *const argv[], char *input)
{
	struct step	s;

	memset(&s, 0, sizeof(s));
	s.kind = STEP_CMD;
	s.desc = (char *)argv[0];
	s.argv = (char **)argv;
	s.input = input;
	s.ignore_fail = 1;
	(void)run_cmd(&s, tool_envp);
	return (cmd_exit);
}

int
run_tool_as(const char *desc, const char *const argv[],
    int (*become)(uid_t, gid_t), uid_t uid, gid_t gid)
{
	struct step	s;

	memset(&s, 0, sizeof(s));
	s.kind = STEP_CMD;
	s.desc = (char *)desc;
	s.argv = (char **)argv;
	s.become = become;
	s.uid = uid;
	s.gid = gid;
	if (run_cmd(&s, tool_envp) == 0)
		return (0);
	warnx("%s failed", desc);
	return (-1);
}

int
run_tool_into(const char *desc, const char *const argv[], int dirfd,
    const char *rel, mode_t mode, int (*become)(uid_t, gid_t), uid_t uid,
    gid_t gid)
{
	int	fd;

	if ((fd = openat_beneath(dirfd, rel, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW, mode, 0)) < 0) {
		warn("%s", rel);
		return (-1);
	}
	if (fchown(fd, uid, gid) != 0 || fchmod(fd, mode) != 0) {
		warn("%s", rel);
		(void)close(fd);
		goto fail;
	}
	if (close(fd) != 0) {
		warn("%s", rel);
		goto fail;
	}
	if (run_tool_as(desc, argv, become, uid, gid) == 0)
		return (0);
fail:
	(void)unlinkat(dirfd, rel, 0);
	return (-1);
}

/*
 * Copy the regular file from to a new file to under dirfd (AT_FDCWD for a
 * path), mode, never through a link; on any failure the new file is
 * removed, so no half copy is left.  0, or -1.
 */
int
copy_file(const char *from, int dirfd, const char *to, mode_t mode)
{
	char	buf[65536];
	ssize_t	r;
	int	in, out, rc = -1;

	if ((in = open(from, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", from);
		return (-1);
	}
	if ((out = openat(dirfd, to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, mode)) < 0) {
		warn("%s", to);
		(void)close(in);
		return (-1);
	}
	while ((r = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)r) != r)
			break;
	if (r == 0 && fchmod(out, mode) == 0)
		rc = 0;
	else
		warn("copy %s", from);
	if (close(out) != 0)
		rc = -1;
	(void)close(in);
	if (rc != 0)
		(void)unlinkat(dirfd, to, 0);
	return (rc);
}

/* mkdir_beneath of path from "/", said when it fails.  0, or -1. */
int
mkdirs(const char *path, mode_t mode)
{
	if (mkdir_beneath(AT_FDCWD, path, mode) != 0) {
		warn("mkdir %s", path);
		return (-1);
	}
	return (0);
}

