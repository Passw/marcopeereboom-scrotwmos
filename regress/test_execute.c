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
 * test_execute — the plan executor's mechanics, with no disk in it.
 * Hand-built plans exercise the four things the executor must get right:
 * a write step lands the file with its mode, a command step's exit
 * status is honoured, a failing step stops the run so nothing after it
 * runs, and a command is fed its input on stdin; and, with the tools' log
 * set, a tool writes there and not on the caller's screen.  The commands
 * here are /bin/sh one-liners -- test scaffolding, not the product, which
 * never shells out.  The run sits under a watchdog.
 */

#include "installer/install.h"
#include "tally.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20


static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* Append a command step (a NULL-terminated argv) to p. */
static void
add_cmd(struct plan *p, const char *desc, const char *input, ...)
{
	struct step	*s;
	va_list		 ap;
	size_t		 argc = 0, i;
	const char	*a;

	p->step = realloc(p->step, (p->n + 1) * sizeof(*p->step));
	if (p->step == NULL)
		err(1, "realloc");
	s = &p->step[p->n++];
	memset(s, 0, sizeof(*s));

	va_start(ap, input);
	while ((a = va_arg(ap, const char *)) != NULL)
		argc++;
	va_end(ap);

	s->kind = STEP_CMD;
	s->desc = xstrdup(desc);
	s->input = input != NULL ? xstrdup(input) : NULL;
	s->argv = calloc(argc + 1, sizeof(*s->argv));
	if (s->argv == NULL)
		err(1, "calloc");
	va_start(ap, input);
	for (i = 0; i < argc; i++)
		s->argv[i] = xstrdup(va_arg(ap, const char *));
	va_end(ap);
}

/* Append a STEP_CALL step to p. */
static void
add_call(struct plan *p, const char *desc, int (*call)(void *))
{
	struct step	*s;

	p->step = realloc(p->step, (p->n + 1) * sizeof(*p->step));
	if (p->step == NULL)
		err(1, "realloc");
	s = &p->step[p->n++];
	memset(s, 0, sizeof(*s));
	s->kind = STEP_CALL;
	s->desc = xstrdup(desc);
	s->call = call;
}

/* A STEP_CALL that fails. */
static int
fail_call(void *arg)
{
	return (arg == NULL ? -1 : 0);
}

/* A STEP_CALL that says a line and a warning, as the update does. */
static int
say_call(void *arg)
{
	printf("Boot release 2.\n");
	warnx("a warning");
	return (0);
}

static void
add_write(struct plan *p, const char *desc, const char *path,
    const char *content, unsigned int mode)
{
	struct step	*s;

	p->step = realloc(p->step, (p->n + 1) * sizeof(*p->step));
	if (p->step == NULL)
		err(1, "realloc");
	s = &p->step[p->n++];
	memset(s, 0, sizeof(*s));
	s->kind = STEP_WRITE;
	s->desc = xstrdup(desc);
	s->path = xstrdup(path);
	s->content = xstrdup(content);
	s->mode = mode;
}

/* run_tool_into's become, a test's: the uid and gid handed it its own. */
static int
become_self(uid_t uid, gid_t gid)
{
	return (uid == getuid() && gid == getgid() ? 0 : -1);
}

/* run_tool_into's become, refused. */
static int
become_fail(uid_t uid, gid_t gid)
{
	warnx("become refused");
	return (-1);
}

/* Write s to path, whole. */
static void
put(const char *path, const char *s)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL || fputs(s, f) == EOF ||
	    fclose(f) != 0)
		err(1, "%s", path);
}

/*
 * Run p (or, p NULL, the tool argv through run_tool) with this process's
 * stdout and stderr on the file at path, as swmtool's screen; its return.
 */
static int
caught_run(struct plan *p, const char *const argv[], const char *path)
{
	int	fd, o1, o2, rc;

	(void)fflush(stdout);
	(void)fflush(stderr);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    (o1 = dup(STDOUT_FILENO)) < 0 || (o2 = dup(STDERR_FILENO)) < 0 ||
	    dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
		err(1, "caught_run: %s", path);
	rc = p != NULL ? plan_execute(p) : run_tool("a tool", argv, NULL);
	(void)fflush(stdout);
	(void)fflush(stderr);
	if (dup2(o1, STDOUT_FILENO) < 0 || dup2(o2, STDERR_FILENO) < 0)
		err(1, "caught_run: back");
	(void)close(o1);
	(void)close(o2);
	(void)close(fd);
	return (rc);
}

/* The file at path, on stdout, each line indented. */
static void
show_file(const char *path)
{
	char	line[256];
	FILE	*f;

	if ((f = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL)
		printf("    %s", line);
	(void)fclose(f);
}

/* Does the file at path hold want? */
static int
file_has(const char *path, const char *want)
{
	char	buf[1024];
	FILE	*f;
	size_t	n;

	if ((f = fopen(path, "r")) == NULL)
		return (0);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	(void)fclose(f);
	buf[n] = '\0';
	return (strstr(buf, want) != NULL);
}

static int
file_is(const char *path, const char *want)
{
	char	buf[256];
	FILE	*f;
	size_t	n;

	if ((f = fopen(path, "r")) == NULL)
		return (0);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	(void)fclose(f);
	buf[n] = '\0';
	return (strcmp(buf, want) == 0);
}

int
main(void)
{
	struct sigaction	sa;
	struct plan		p;
	char			dir[] = "/tmp/exec.XXXXXX";
	char			fpath[64], marker[64], marker2[64];
	char			sink[64];
	struct stat		st;

	tally_plan(43);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	(void)snprintf(fpath, sizeof(fpath), "%s/hello", dir);
	(void)snprintf(marker, sizeof(marker), "%s/marker", dir);
	(void)snprintf(marker2, sizeof(marker2), "%s/marker2", dir);
	(void)snprintf(sink, sizeof(sink), "%s/sink", dir);

	/*
	 * A write step lands the file with its content and mode.  Use 0666:
	 * a normal umask (022) strips it from open(O_CREAT), so reaching it
	 * proves the executor's fchmod ran, not the umask default.
	 */
	(void)umask(022);
	memset(&p, 0, sizeof(p));
	add_write(&p, "write hello", fpath, "hi there\n", 0666);
	tally_check(plan_execute(&p) == 0, "a plan of one write succeeds");
	tally_check(file_is(fpath, "hi there\n"), "the file has the content");
	tally_check(stat(fpath, &st) == 0 && (st.st_mode & 07777) == 0666,
	    "the file is forced to its mode past the umask");
	plan_free(&p);

	/* A write to an unopenable path fails the plan, not silently. */
	memset(&p, 0, sizeof(p));
	add_write(&p, "write into a missing dir",
	    "/proc/does/not/exist/file", "x\n", 0644);
	tally_check(plan_execute(&p) == -1,
	    "an unwritable path fails the plan");
	plan_free(&p);

	/* A successful command runs; the whole plan succeeds. */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "true", NULL, "true", (char *)NULL);
	tally_check(plan_execute(&p) == 0,
	    "a plan of one succeeding command succeeds");
	plan_free(&p);

	/*
	 * A failing step stops the run: the step after it, which would
	 * create a marker, never runs.
	 */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "fail", NULL, "sh", "-c", "exit 3", (char *)NULL);
	add_cmd(&p, "would mark", NULL, "touch", marker, (char *)NULL);
	tally_check(plan_execute(&p) == -1, "a failing step fails the plan");
	tally_check(stat(marker, &st) != 0,
	    "the step after the failure did not run");
	plan_free(&p);

	/*
	 * After a failure only the teardown runs, and only of a step that
	 * ran before it: a failed install leaves nothing mounted or open,
	 * and undoes nothing it never did.
	 */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "made", NULL, "true", (char *)NULL);
	add_cmd(&p, "fail", NULL, "sh", "-c", "exit 3", (char *)NULL);
	add_cmd(&p, "never made", NULL, "true", (char *)NULL);
	add_cmd(&p, "would mark", NULL, "touch", marker, (char *)NULL);
	add_cmd(&p, "undo made", NULL, "touch", marker2, (char *)NULL);
	p.step[p.n - 1].undoes = 1;
	add_cmd(&p, "undo never made", NULL, "touch", marker, (char *)NULL);
	p.step[p.n - 1].undoes = 3;
	tally_check(plan_execute(&p) == -1 && stat(marker, &st) != 0 &&
	    stat(marker2, &st) == 0,
	    "after a failure the teardown of what ran runs, the rest not");
	plan_free(&p);
	(void)unlink(marker2);

	/* A command is fed its input on stdin. */
	memset(&p, 0, sizeof(p));
	{
		char	cmd[128];

		(void)snprintf(cmd, sizeof(cmd), "cat > %s", sink);
		add_cmd(&p, "consume stdin", "piped payload\n",
		    "sh", "-c", cmd, (char *)NULL);
	}
	tally_check(plan_execute(&p) == 0, "a command fed stdin succeeds");
	tally_check(file_is(sink, "piped payload\n"),
	    "the command received its stdin");
	plan_free(&p);

	/* A missing program is a failure, not a crash. */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "no such program", NULL,
	    "swmtool-no-such-binary-xyz", (char *)NULL);
	tally_check(plan_execute(&p) == -1, "a missing program fails the plan");
	plan_free(&p);

	/* A retried command that never succeeds still fails, bounded. */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "always fails", NULL, "false", (char *)NULL);
	p.step[0].retries = 2;
	tally_check(plan_execute(&p) == -1,
	    "a retried command that never succeeds still fails (bounded)");
	plan_free(&p);

	/*
	 * A secret step's input is wiped at point of use: after the command
	 * has consumed it, plan_execute clears and frees it (input == NULL),
	 * so the passphrase does not outlive its single use.
	 */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "consume a secret", "s3kr1t", "cat", (char *)NULL);
	p.step[0].secret = 1;
	tally_check(plan_execute(&p) == 0 && p.step[0].input == NULL,
	    "a secret step's input is wiped and freed at point of use");
	plan_free(&p);

	/* A secret step is wiped even when the command FAILS. */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "secret to a failing command", "s3kr1t", "false",
	    (char *)NULL);
	p.step[0].secret = 1;
	tally_check(plan_execute(&p) == -1 && p.step[0].input == NULL,
	    "a secret is wiped even when its step fails");
	plan_free(&p);

	/* A non-secret step's input is NOT nulled by execute (contrast). */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "non-secret stdin", "plain", "cat", (char *)NULL);
	tally_check(plan_execute(&p) == 0 && p.step[0].input != NULL,
	    "a non-secret step's input is left for plan_free");
	plan_free(&p);

	/*
	 * An ignore_fail step whose command fails does NOT fail the plan, and
	 * a following step still runs.
	 */
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "best-effort failure", NULL, "false", (char *)NULL);
	p.step[0].ignore_fail = 1;
	add_cmd(&p, "runs anyway", NULL, "touch", marker, (char *)NULL);
	(void)unlink(marker);
	tally_check(plan_execute(&p) == 0 && stat(marker, &st) == 0,
	    "an ignore_fail step's failure is non-fatal and the plan continues");
	(void)unlink(marker);
	plan_free(&p);

	/*
	 * A tool runs with the default signal state, whatever the caller
	 * holds: SIGINT blocked and SIGPIPE ignored here (as provision holds
	 * them), and in the tool -- cat reading its own status -- neither.
	 */
	if (access("/proc/self/status", R_OK) != 0) {
		tally_skip_note(4, "no /proc, no signal state to read");
		goto sigdone;
	}
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "read the tool's signal state", NULL, "cat",
	    "/proc/self/status", (char *)NULL);
	if ((p.step[0].outpath = strdup(sink)) == NULL)
		err(1, "strdup");
	{
		sigset_t		 block, omask;
		struct sigaction	 ign, opipe;
		unsigned long long	 blk = ~0ULL, ignm = ~0ULL;
		FILE			*f;
		char			 line[256];

		(void)sigemptyset(&block);
		(void)sigaddset(&block, SIGINT);
		(void)sigprocmask(SIG_BLOCK, &block, &omask);
		memset(&ign, 0, sizeof(ign));
		ign.sa_handler = SIG_IGN;
		(void)sigaction(SIGPIPE, &ign, &opipe);
		tally_check(plan_execute(&p) == 0, "the tool ran");
		(void)sigaction(SIGPIPE, &opipe, NULL);
		(void)sigprocmask(SIG_SETMASK, &omask, NULL);
		if ((f = fopen(sink, "r")) != NULL) {
			while (fgets(line, sizeof(line), f) != NULL) {
				(void)sscanf(line, "SigBlk: %llx", &blk);
				(void)sscanf(line, "SigIgn: %llx", &ignm);
			}
			(void)fclose(f);
		}
		tally_check((blk & (1ULL << (SIGINT - 1))) == 0 &&
		    (ignm & (1ULL << (SIGPIPE - 1))) == 0,
		    "the tool runs with SIGINT unblocked and SIGPIPE default");
	}
	plan_free(&p);
sigdone:

	/*
	 * A clean step sees only the fixed PATH: a variable the installer
	 * inherited does not reach it.  The same step, not clean, sees it.
	 */
	(void)setenv("SWM_CANARY", "inherited", 1);
	memset(&p, 0, sizeof(p));
	add_cmd(&p, "clean", NULL, "sh", "-c",
	    "printf '%s' \"${SWM_CANARY-unset}\" > \"$1\"", "sh", sink,
	    (char *)NULL);
	p.step[0].clean = 1;
	tally_check(plan_execute(&p) == 0 && file_is(sink, "unset"),
	    "a clean step does not inherit the installer's environment");
	p.step[0].clean = 0;
	tally_check(plan_execute(&p) == 0 && file_is(sink, "inherited"),
	    "a step that is not clean does (the control)");
	plan_free(&p);
	(void)unsetenv("SWM_CANARY");

	/*
	 * The tools' log (exec_log): a tool's stdout and stderr go to it,
	 * not to the caller's, and the caller's own step line stays on its
	 * stderr; a step with an outpath keeps its stdout there, and its
	 * stderr goes to the log; a tool run outside a plan (run_tool, as a
	 * fill is) goes to the log too.  Unset, the tool shares the
	 * caller's again, and the log gets nothing more.
	 */
	{
		const char *const	tool[] = { "sh", "-c",
		    "echo fill-out; echo fill-err >&2", NULL };
		char			logp[64], scr[64];
		int			lfd;

		(void)snprintf(logp, sizeof(logp), "%s/tools.log", dir);
		(void)snprintf(scr, sizeof(scr), "%s/screen", dir);
		if ((lfd = open(logp, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
		    0600)) < 0)
			err(1, "%s", logp);
		exec_log(lfd);

		memset(&p, 0, sizeof(p));
		add_cmd(&p, "a tool that talks", NULL, "sh", "-c",
		    "echo tool-out; echo tool-err >&2", (char *)NULL);
		tally_check(caught_run(&p, NULL, scr) == 0 &&
		    file_has(logp, "tool-out\n") &&
		    file_has(logp, "tool-err\n") &&
		    file_has(scr, "a tool that talks... done.\n") &&
		    !file_has(scr, "tool-out") && !file_has(scr, "tool-err"),
		    "with the log, a tool's stdout and stderr go to it, not "
		    "the screen");
		plan_free(&p);

		/*
		 * byol's update's screen: two plans' headings, one screen
		 * (step_begin), the last a call that fails: its heading's
		 * line ended, its label why.
		 */
		{
			struct plan	 q;

			memset(&p, 0, sizeof(p));
			add_cmd(&p, "open root", NULL, "true", (char *)NULL);
			p.step[0].heading = xstrdup("Unlocking root vda3");
			memset(&q, 0, sizeof(q));
			add_cmd(&q, "mount ESP", NULL, "true", (char *)NULL);
			q.step[0].heading = xstrdup("Installing scrotwmos 2");
			add_cmd(&q, "fill", NULL, "true", (char *)NULL);
			add_cmd(&q, "hook", NULL, "true", (char *)NULL);
			q.step[2].heading = xstrdup("Installing boot stub");
			add_call(&q, "session roots", fail_call);
			q.step[3].heading = xstrdup("Updating session packages");
			step_begin();
			tally_check(caught_run(&p, NULL, scr) == 0 &&
			    file_has(scr, "Unlocking root vda3... ") &&
			    caught_run(&q, NULL, scr) == -1 &&
			    file_has(scr, "done.\nInstalling scrotwmos 2... "
			    "done.\n"
			    "Installing boot stub... done.\n"
			    "Updating session packages... failed: "
			    "session roots.\n") &&
			    !file_has(scr, "fill") && !file_has(scr, "stopped"),
			    "one screen across two plans, a failure ending its "
			    "heading's line");
			step_end(0);
			plan_free(&p);
			plan_free(&q);
		}

		/* With no headings, each step; a failed one ends its line. */
		memset(&p, 0, sizeof(p));
		add_cmd(&p, "first", NULL, "true", (char *)NULL);
		add_cmd(&p, "second", NULL, "false", (char *)NULL);
		tally_check(caught_run(&p, NULL, scr) == -1 &&
		    file_has(scr, "first... done.\nsecond... failed.\n") &&
		    !file_has(scr, "stopped") && !step_on(),
		    "no headings: each step, a failure ends its line");
		plan_free(&p);

		memset(&p, 0, sizeof(p));
		add_cmd(&p, "a captured tool", NULL, "sh", "-c",
		    "echo cap-out; echo cap-err >&2", (char *)NULL);
		if ((p.step[0].outpath = strdup(sink)) == NULL)
			err(1, "strdup");
		tally_check(caught_run(&p, NULL, scr) == 0 &&
		    file_is(sink, "cap-out\n") && file_has(logp, "cap-err\n") &&
		    !file_has(logp, "cap-out") && !file_has(scr, "cap-"),
		    "an outpath step keeps its stdout; its stderr to the log");
		plan_free(&p);

		tally_check(caught_run(NULL, tool, scr) == 0 &&
		    file_has(logp, "fill-out\nfill-err\n") &&
		    !file_has(scr, "fill-"),
		    "a tool outside a plan (run_tool) writes to the log too");

		exec_log(-1);
		(void)close(lfd);
		memset(&p, 0, sizeof(p));
		add_cmd(&p, "no log", NULL, "sh", "-c",
		    "echo free-out; echo free-err >&2", (char *)NULL);
		tally_check(caught_run(&p, NULL, scr) == 0 &&
		    file_has(scr, "free-out\n") &&
		    file_has(scr, "free-err\n") &&
		    !file_has(logp, "free-"),
		    "with no log, a tool writes to the caller's stdout and "
		    "stderr");
		plan_free(&p);

		/*
		 * The screen as the stick's update has it, no log: what is
		 * said while a step's line is open -- a line of the command's,
		 * a warning, a tool's words -- ends that line first, and the
		 * step is said again whole at its end; a step that says
		 * nothing keeps its one line.
		 */
		memset(&p, 0, sizeof(p));
		add_call(&p, "Writing", say_call);
		add_cmd(&p, "Asking a tool", NULL, "sh", "-c",
		    "echo tool-said", (char *)NULL);
		add_cmd(&p, "Quiet", NULL, "true", (char *)NULL);
		if (!tally_check(caught_run(&p, NULL, scr) == 0 &&
		    file_has(scr, "Writing... \nBoot release 2.\n"
		    "test_execute: a warning\nWriting... done.\n"
		    "Asking a tool... \ntool-said\nAsking a tool... done.\n"
		    "Quiet... done.\n"),
		    "an open step's line ends before anything else is said"))
			show_file(scr);
		plan_free(&p);

		/*
		 * A tool that leaves a process holding its output behind: its
		 * words passed on, the step done when the tool ends, not when
		 * the process left behind does.
		 */
		{
			time_t	t0 = time(NULL);

			memset(&p, 0, sizeof(p));
			add_cmd(&p, "Leaving one behind", NULL, "sh", "-c",
			    "sleep 6 & echo left-said", (char *)NULL);
			tally_check(caught_run(&p, NULL, scr) == 0 &&
			    time(NULL) - t0 < 4 && file_has(scr, "left-said\n"
			    "Leaving one behind... done.\n"),
			    "a tool's words passed on until it ends, not until "
			    "what it left behind does");
			plan_free(&p);
		}

		/*
		 * A failed best-effort step's note is for the log alone:
		 * with no log, the screen gets none of it.
		 */
		memset(&p, 0, sizeof(p));
		add_cmd(&p, "best-effort, no log", NULL, "false", (char *)NULL);
		p.step[0].ignore_fail = 1;
		tally_check(caught_run(&p, NULL, scr) == 0 &&
		    !file_has(scr, "non-fatal"),
		    "with no log, a failed ignore_fail step's note is not "
		    "on the screen");
		plan_free(&p);

		if ((lfd = open(logp, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
		    0600)) < 0)
			err(1, "%s", logp);
		exec_log(lfd);
		memset(&p, 0, sizeof(p));
		add_cmd(&p, "best-effort, logged", NULL, "false", (char *)NULL);
		p.step[0].ignore_fail = 1;
		tally_check(caught_run(&p, NULL, scr) == 0 &&
		    file_has(logp, "(non-fatal: step 1, best-effort, logged, "
		    "failed; continuing)\n") && !file_has(scr, "non-fatal"),
		    "with the log, a failed ignore_fail step's note is in it");
		plan_free(&p);
		exec_log(-1);
		(void)close(lfd);
		(void)unlink(logp);
		(void)unlink(scr);
	}

	/* copy_file: never over what is there, never through a link. */
	{
		char	src[80], dst[80], lnk[80], out[80];

		(void)snprintf(src, sizeof(src), "%s/src", dir);
		(void)snprintf(dst, sizeof(dst), "%s/dst", dir);
		(void)snprintf(lnk, sizeof(lnk), "%s/lnk", dir);
		(void)snprintf(out, sizeof(out), "%s/out", dir);
		put(src, "the agent\n");
		tally_check(copy_file(src, AT_FDCWD, dst, 0755) == 0 &&
		    file_is(dst, "the agent\n") && stat(dst, &st) == 0 &&
		    (st.st_mode & 07777) == 0755,
		    "copy_file copies, with its mode");
		tally_check(copy_file(src, AT_FDCWD, dst, 0755) == -1 &&
		    file_is(dst, "the agent\n"),
		    "copy_file refuses a file that is there, and leaves it");
		if (symlink(out, lnk) != 0)
			err(1, "symlink");
		tally_check(copy_file(src, AT_FDCWD, lnk, 0755) == -1 &&
		    lstat(out, &st) != 0,
		    "copy_file never writes through a planted link");
		(void)unlink(dst);
		tally_check(copy_file(dir, AT_FDCWD, dst, 0755) == -1 &&
		    lstat(dst, &st) != 0,
		    "a copy that fails (a directory) leaves no half file");
		(void)unlink(src);
		(void)unlink(lnk);
	}

	/*
	 * run_tool_into: rel made here first, O_EXCL, never through a link,
	 * never above dirfd; the tool, become's, writes it in place; a tool
	 * or a become that fails: rel gone, and the tool not run.
	 */
	{
		char		 ip[80], lp[80], tp[80], fp[80], bp[80];
		const char	*tw[] = { "sh", "-c", "printf in > \"$1\"", "sh",
		    ip, NULL };
		const char	*tf[] = { "false", NULL };
		const char	*tm[] = { "touch", marker, NULL };
		int		 dfd;

		(void)snprintf(ip, sizeof(ip), "%s/into", dir);
		(void)snprintf(lp, sizeof(lp), "%s/ilnk", dir);
		(void)snprintf(tp, sizeof(tp), "%s/itgt", dir);
		(void)snprintf(fp, sizeof(fp), "%s/ifail", dir);
		(void)snprintf(bp, sizeof(bp), "%s/ibec", dir);
		if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
			err(1, "%s", dir);
		tally_check(run_tool_into("into", tw, dfd, "into", 0600,
		    become_self, getuid(), getgid()) == 0 &&
		    file_is(ip, "in") && stat(ip, &st) == 0 &&
		    (st.st_mode & 07777) == 0600 && st.st_uid == getuid(),
		    "run_tool_into: rel made, 0600, uid's; become handed uid "
		    "and gid; the tool writes rel");
		tally_check(run_tool_into("into", tw, dfd, "into", 0600,
		    become_self, getuid(), getgid()) == -1 &&
		    file_is(ip, "in"),
		    "run_tool_into refuses a file there, and leaves it");
		if (symlink(tp, lp) != 0)
			err(1, "symlink");
		tally_check(run_tool_into("into", tw, dfd, "ilnk", 0600,
		    become_self, getuid(), getgid()) == -1 &&
		    lstat(tp, &st) != 0 && lstat(lp, &st) == 0 &&
		    S_ISLNK(st.st_mode),
		    "run_tool_into never writes through a planted link");
		tally_check(run_tool_into("esc", tw, dfd, "../exec.esc", 0600,
		    become_self, getuid(), getgid()) == -1,
		    "run_tool_into never goes above dirfd");
		tally_check(run_tool_into("false", tf, dfd, "ifail", 0600,
		    become_self, getuid(), getgid()) == -1 &&
		    lstat(fp, &st) != 0,
		    "run_tool_into: a tool that fails, rel gone");
		tally_check(run_tool_into("touch", tm, dfd, "ibec", 0600,
		    become_fail, getuid(), getgid()) == -1 &&
		    lstat(bp, &st) != 0 && lstat(marker, &st) != 0,
		    "run_tool_into: become refused, no exec, rel gone");
		(void)close(dfd);
		(void)unlink(ip);
		(void)unlink(lp);
	}

	/* mkdirs: each component made, or there and a directory. */
	{
		char	deep[96], file[80], under[96];

		(void)snprintf(deep, sizeof(deep), "%s/a/b/c", dir);
		(void)snprintf(file, sizeof(file), "%s/f", dir);
		(void)snprintf(under, sizeof(under), "%s/f/x", dir);
		tally_check(mkdirs(deep, 0755) == 0 && stat(deep, &st) == 0 &&
		    S_ISDIR(st.st_mode) && mkdirs(deep, 0755) == 0,
		    "mkdirs makes every component, and again is a no-op");
		put(file, "x");
		tally_check(mkdirs(file, 0755) == -1 && mkdirs(under,
		    0755) == -1,
		    "mkdirs refuses a component that is a file");
		(void)unlink(file);
		tally_check(symlink(dir, file) == 0 && mkdirs(under,
		    0755) == -1,
		    "mkdirs refuses a component that is a link");
		(void)unlink(file);
		(void)rmdir(deep);
		(void)snprintf(deep, sizeof(deep), "%s/a/b", dir);
		(void)rmdir(deep);
		(void)snprintf(deep, sizeof(deep), "%s/a", dir);
		(void)rmdir(deep);
	}

	(void)unlink(fpath);
	(void)unlink(sink);
	(void)rmdir(dir);

	return (tally_done());
}
