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
 * gfxvm_kill -- the gfx VM's /init for test_vm_gfxvm.sh's leg 13, static,
 * in an initramfs appended to the gfxvm blob with the shipped agent as
 * /agent beside it.  It forks, and execs /agent as PID 1: the gfx VM is
 * the image's own.  The child waits for slot 1's vmm-gfx -- the process
 * of slot 1's uid that is its PID namespace's first -- and KILL_AFTER_MS
 * after it first sees it, sends it SIGKILL by its pid, as dom0's vmm-gfx is
 * killed in test_vm_gpu.sh's leg 11, and says on the console
 *
 *	gfxvm_kill: slot 1's vmm-gfx, pid P, killed
 *
 * or "gfxvm_kill: FAIL <step>".  Then it waits, never exiting: PID 1
 * says each child it reaps as a jail's end.
 */

#include <sys/types.h>

#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/gfxvm_jail.h"
#include "regress/tally.h"			/* now_ms */

#define KILL_SLOT	1
#define KILL_AFTER_MS	45000	/* past the client's first frame */
#define KILL_WAIT_MS	300000	/* for the slot's vmm-gfx, at most */
#define KILL_AGENT	"/agent"

static void __attribute__((__noreturn__))
hold(const char *fail)
{
	if (fail != NULL)
		printf("gfxvm_kill: FAIL %s: %s\n", fail, strerror(errno));
	for (;;)
		pause();
}

/* pid's uid and the last of its NSpid, from its status.  0, or -1. */
static int
status(const char *pid, unsigned long *uid, unsigned long *nspid)
{
	char	path[64], line[256], *p;
	FILE	*f;
	int	have = 0;

	(void)snprintf(path, sizeof(path), "/proc/%s/status", pid);
	if ((f = fopen(path, "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "Uid:", 4) == 0) {
			*uid = strtoul(line + 4, NULL, 10);
			have |= 1;
		} else if (strncmp(line, "NSpid:", 6) == 0 &&
		    (p = strrchr(line, '\t')) != NULL) {
			*nspid = strtoul(p + 1, NULL, 10);
			have |= 2;
		}
	}
	(void)fclose(f);
	return (have == 3 ? 0 : -1);
}

/* Slot's vmm-gfx's pid, or -1 when it has none now. */
static pid_t
slot_gfx(unsigned slot)
{
	struct dirent	*de;
	DIR		*d;
	unsigned long	 uid, nspid;
	pid_t		 pid = -1;

	if ((d = opendir("/proc")) == NULL)
		return (-1);
	while (pid == -1 && (de = readdir(d)) != NULL) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		if (status(de->d_name, &uid, &nspid) == 0 &&
		    uid == GFXVM_UID(slot) && nspid == 1)
			pid = (pid_t)strtol(de->d_name, NULL, 10);
	}
	(void)closedir(d);
	return (pid);
}

int
main(void)
{
	char	*const argv[] = { (char *)"init", NULL };
	char	*const envp[] = { NULL };
	int64_t		end;
	pid_t		pid;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if ((pid = fork()) < 0)
		hold("fork");
	if (pid > 0) {
		(void)execve(KILL_AGENT, argv, envp);
		hold("exec " KILL_AGENT);
	}
	/* /proc is the agent's to mount. */
	for (end = now_ms() + KILL_WAIT_MS;
	    (pid = slot_gfx(KILL_SLOT)) == -1; (void)poll(NULL, 0, 100))
		if (now_ms() >= end) {
			errno = ETIMEDOUT;
			hold("no vmm-gfx for slot 1");
		}
	(void)poll(NULL, 0, KILL_AFTER_MS);
	if (kill(pid, SIGKILL) != 0)
		hold("kill");
	printf("gfxvm_kill: slot %u's vmm-gfx, pid %d, killed\n",
	    KILL_SLOT, (int)pid);
	hold(NULL);
}
