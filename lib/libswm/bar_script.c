/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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
 * The bar script (bar_action): a child whose stdout's lines are the
 * bar's +A text, bar_ext.  A backend starts it once the configuration
 * is read, reads it when its loop says the pipe has more, and stops it
 * on a reload and at its end; the script is the same for every one.
 */

#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"

/* The script's pid, and the pipe end a backend's loop watches. */
static pid_t	bar_script_pid;
int		bar_script_fd = -1;

/* The lines read so far and not yet complete. */
static char	bar_script_buf[SWM_BAR_MAX];
static size_t	bar_script_have;

int
bar_script_start(void (*env)(void))
{
	sigset_t	set;
	int		pfd[2], null;
	pid_t		pid;

	if (bar_script_fd >= 0)
		return (bar_script_fd);
	if (bar_argv[0] == NULL || bar_argv[0][0] == '\0')
		return (-1);
	if (pipe2(pfd, O_CLOEXEC) == -1) {
		warn("bar_action: pipe2");
		return (-1);
	}
	if ((pid = fork()) == 0) {
		/* Its stdout the pipe, its stdin nothing, nothing else ours. */
		if (dup2(pfd[1], STDOUT_FILENO) == -1)
			_exit(1);
		if ((null = open(_PATH_DEVNULL, O_RDONLY)) != -1) {
			(void)dup2(null, STDIN_FILENO);
			if (null > STDERR_FILENO)
				(void)close(null);
		}
		setsid();
		sigemptyset(&set);
		sigprocmask(SIG_SETMASK, &set, NULL);
		(void)signal(SIGPIPE, SIG_DFL);
		closefrom(STDERR_FILENO + 1);
		if (env != NULL)
			env();
		execl(_PATH_BSHELL, "sh", "-c", bar_argv[0], (char *)NULL);
		warn("bar_action: exec");
		_exit(1);
	}
	(void)close(pfd[1]);
	if (pid < 0) {
		warn("bar_action: fork");
		(void)close(pfd[0]);
		return (-1);
	}
	/* The loop's read never waits on the script. */
	(void)fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
	bar_script_pid = pid;
	bar_script_fd = pfd[0];
	return (bar_script_fd);
}

int
bar_script_read(void)
{
	char	*nl;
	ssize_t	 n;
	int	 changed = 0;

	for (;;) {
		n = read(bar_script_fd, bar_script_buf + bar_script_have,
		    sizeof(bar_script_buf) - 1 - bar_script_have);
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return (changed);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			/*
			 * The end, or an error.  A line this call read
			 * stands first, and the end is read again next
			 * call: a script's last line and its exit arrive
			 * together, and the line is what it said.
			 */
			if (changed)
				return (changed);
			bar_ext[0] = '\0';
			bar_script_have = 0;
			return (-1);
		}
		bar_script_have += (size_t)n;
		bar_script_buf[bar_script_have] = '\0';
		/* The last complete line is the bar's; the rest waits. */
		if ((nl = strrchr(bar_script_buf, '\n')) != NULL) {
			*nl = '\0';
			if ((nl = strrchr(bar_script_buf, '\n')) != NULL)
				nl++;
			else
				nl = bar_script_buf;
			strlcpy(bar_ext, nl, sizeof(bar_ext));
			bar_script_have -= (size_t)(nl - bar_script_buf) +
			    strlen(nl) + 1;
			memmove(bar_script_buf, nl + strlen(nl) + 1,
			    bar_script_have + 1);
			changed = 1;
		} else if (bar_script_have == sizeof(bar_script_buf) - 1) {
			/* A line longer than the bar: taken as it is. */
			strlcpy(bar_ext, bar_script_buf, sizeof(bar_ext));
			bar_script_have = 0;
			changed = 1;
		}
	}
}

void
bar_script_stop(void)
{
	if (bar_script_pid > 0)
		(void)kill(bar_script_pid, SIGTERM);
	bar_script_pid = 0;
	if (bar_script_fd >= 0)
		(void)close(bar_script_fd);
	bar_script_fd = -1;
	bar_ext[0] = '\0';
	bar_script_have = 0;
}

void
bar_script_reaped(pid_t pid)
{
	if (pid == bar_script_pid)
		bar_script_pid = 0;
}
