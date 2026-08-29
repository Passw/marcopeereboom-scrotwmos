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
 * swm-vmm — direct kernel loader for guest sessions.
 *
 * Verifies the signed index chain BEFORE any byte of the blob is
 * mapped; an unverified kernel never boots.  Serial console goes to
 * stdout.  -t bounds the guest's wall time (the smoke image powers
 * off itself; a wedged guest must not wedge the harness).
 *
 * usage: swm-vmm [-d blobdir] [-f flavor] [-t seconds]
 */

#include "vmm/vmm.h"

#include <sys/wait.h>

#include <err.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile sig_atomic_t vmm_deadline;

static void
alarm_handler(int sig)
{
	(void)sig;
	vmm_deadline = 1;
}

static void
repo_root(char *buf, size_t len)
{
	ssize_t	n;
	char	*p;
	int	 i;

	n = readlink("/proc/self/exe", buf, len - 1);
	if (n <= 0)
		errx(1, "cannot resolve own path");
	buf[n] = '\0';
	/* build/vmm/swm-vmm -> repo root. */
	for (i = 0; i < 3; i++) {
		p = strrchr(buf, '/');
		if (p == NULL)
			errx(1, "unexpected binary location");
		*p = '\0';
	}
}

static int
verify_blob(const char *root, const char *flavor, const char *dir)
{
	char	script[PATH_MAX];
	pid_t	pid;
	int	status;

	if (snprintf(script, sizeof(script),
	    "%s/scripts/kernel-verify.sh", root) >= (int)sizeof(script))
		errx(1, "repo path too long");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		execlp("sh", "sh", script, flavor, dir, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		err(1, "waitpid");
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return (0);
	return (-1);
}

static int
index_blob(const char *dir, const char *flavor, char *blob, size_t len)
{
	char	path[PATH_MAX], line[512], f[64], v[64], h[128], b[256];
	FILE	*fp;

	if (snprintf(path, sizeof(path), "%s/index", dir) >=
	    (int)sizeof(path))
		return (-1);
	fp = fopen(path, "r");
	if (fp == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (sscanf(line, "%63s %63s %127s %255s", f, v, h, b) != 4)
			continue;
		if (strcmp(f, flavor) == 0) {
			(void)fclose(fp);
			if (snprintf(blob, len, "%s/%s", dir, b) >=
			    (int)len) {
				(void)fclose(fp);
				return (-1);
			}
			return (0);
		}
	}
	(void)fclose(fp);
	return (-1);
}

int
main(int argc, char **argv)
{
	struct sigaction	 sa;
	struct vm		 vm;
	char			 root[PATH_MAX], dir[PATH_MAX];
	char			 blob[PATH_MAX];
	const char		*flavor = "guest-std";
	const char		*dopt = NULL;
	int			 ch, tmo = 0;

	while ((ch = getopt(argc, argv, "d:f:t:")) != -1) {
		switch (ch) {
		case 'd':
			dopt = optarg;
			break;
		case 'f':
			flavor = optarg;
			break;
		case 't':
			tmo = atoi(optarg);
			break;
		default:
			errx(1, "usage: swm-vmm [-d blobdir] [-f flavor]"
			    " [-t seconds]");
		}
	}

	repo_root(root, sizeof(root));
	if (dopt != NULL) {
		if (snprintf(dir, sizeof(dir), "%s", dopt) >=
		    (int)sizeof(dir))
			errx(1, "blobdir path too long");
	} else {
		if (snprintf(dir, sizeof(dir), "%s/build/kernel", root) >=
		    (int)sizeof(dir))
			errx(1, "repo path too long");
	}

	/* The chain, or nothing boots. */
	if (verify_blob(root, flavor, dir) != 0)
		errx(1, "%s: verification FAILED, refusing to boot", flavor);
	if (index_blob(dir, flavor, blob, sizeof(blob)) != 0)
		errx(1, "%s: not in index", flavor);

	if (vm_create(&vm, VMM_RAM_SIZE) != 0)
		errx(1, "vm setup failed");
	if (arch_load_kernel(&vm, blob, "console=ttyS0") != 0)
		errx(1, "kernel load failed");
	if (arch_vcpu_init(&vm) != 0)
		errx(1, "vcpu setup failed");

	if (tmo > 0) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = alarm_handler;
		if (sigaction(SIGALRM, &sa, NULL) != 0)
			err(1, "sigaction");
		(void)alarm((unsigned)tmo);
	}

	warnx("booting %s", blob);
	if (vm_run(&vm) != 0)
		return (1);
	return (0);
}
