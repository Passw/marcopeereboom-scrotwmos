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
 * off itself; a wedged guest must not wedge the harness); TERM and
 * INT end it the same clean way.  -f <fd> is the bus, the launcher's
 * end of a socketpair, the same convention every session daemon is
 * launched with: it is wired to the guest's virtio console, and the
 * peer's hang-up ends the guest.
 *
 * Exit 0: the guest stopped clean.  1: the VMM failed.  2: the guest
 * lied to a device and was halted as hostile.
 *
 * usage: swm-vmm [-d blobdir] [-F flavor] [-t seconds] [-f fd]
 */

#include "vmm/vmm.h"

#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile sig_atomic_t vmm_stop;

static void
stop_handler(int sig)
{
	vmm_stop = sig;
	vm_kick();	/* close the check-then-KVM_RUN window */
}

/* Bounded decimal or die; option arguments deserve no benefit of doubt. */
static int
parse_num(const char *s, int min, const char *what)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < min ||
	    v > INT_MAX)
		errx(1, "-%s %s: not a number in [%d, %d]", what, s, min,
		    INT_MAX);
	return ((int)v);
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

/*
 * The blob: the repo's build dir or -d, and the chain must verify
 * before a byte of it is mapped.
 */
static void
find_blob(const char *root, const char *dopt, const char *flavor,
    char *blob, size_t len)
{
	char	dir[PATH_MAX];

	if (dopt != NULL) {
		if (snprintf(dir, sizeof(dir), "%s", dopt) >=
		    (int)sizeof(dir))
			errx(1, "blobdir path too long");
	} else {
		if (snprintf(dir, sizeof(dir), "%s/build/kernel", root) >=
		    (int)sizeof(dir))
			errx(1, "repo path too long");
	}
	if (verify_blob(root, flavor, dir) != 0)
		errx(1, "%s: verification FAILED, refusing to boot", flavor);
	if (index_blob(dir, flavor, blob, len) != 0)
		errx(1, "%s: not in index", flavor);
}

/*
 * The guest's command line.  x86 has no device tree, so the console
 * window rides here when a wire is attached.
 */
static void
build_cmdline(char *buf, size_t len, int wire)
{
	int	n;

	if (wire)
		n = snprintf(buf, len,
		    "console=ttyS0 virtio_mmio.device=%lluK@0x%llx:%d",
		    (unsigned long long)(VCON_MMIO_SIZE >> 10),
		    (unsigned long long)VCON_MMIO_BASE, VCON_IRQ);
	else
		n = snprintf(buf, len, "console=ttyS0");
	if (n < 0 || n >= (int)len)
		errx(1, "cmdline too long");
}

int
main(int argc, char **argv)
{
	struct sigaction	 sa;
	struct vm		 vm;
	char			 root[PATH_MAX], blob[PATH_MAX];
	char			 cmdline[256];
	const char		*flavor = "guest-std";
	const char		*dopt = NULL;
	int			 ch, rv, tmo = 0, bus = -1;

	while ((ch = getopt(argc, argv, "d:F:f:t:")) != -1) {
		switch (ch) {
		case 'd':
			dopt = optarg;
			break;
		case 'F':
			flavor = optarg;
			break;
		case 'f':
			bus = parse_num(optarg, 0, "f");
			break;
		case 't':
			tmo = parse_num(optarg, 0, "t");
			break;
		default:
			errx(1, "usage: swm-vmm [-d blobdir] [-F flavor]"
			    " [-t seconds] [-f fd]");
		}
	}

	/*
	 * The bus must not leak into the verifier's fork+exec below:
	 * close-on-exec now.  Validation stays vcon_start()'s job —
	 * a bad fd number is a no-op here and is refused there.
	 */
	if (bus >= 0)
		(void)fcntl(bus, F_SETFD, FD_CLOEXEC);

	repo_root(root, sizeof(root));
	find_blob(root, dopt, flavor, blob, sizeof(blob));
	build_cmdline(cmdline, sizeof(cmdline), bus >= 0);
	if (vm_create(&vm, VMM_RAM_SIZE) != 0)
		errx(1, "vm setup failed");
	if (arch_load_kernel(&vm, blob, cmdline) != 0)
		errx(1, "kernel load failed");
	if (arch_vcpu_init(&vm) != 0)
		errx(1, "vcpu setup failed");

	/*
	 * TERM and INT end the guest cleanly; ALRM is the -t deadline.
	 * Installed before the wire exists, so nothing that needs
	 * cleaning up is ever created without its cleanup armed.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    sigaction(SIGALRM, &sa, NULL) != 0)
		err(1, "sigaction");
	if (bus >= 0 && vcon_start(&vm, bus) != 0)
		errx(1, "wire setup failed");
	if (tmo > 0)
		(void)alarm((unsigned)tmo);

	warnx("booting %s", blob);
	rv = vm_run(&vm);
	vcon_stop();
	return (rv < 0 ? 1 : rv);
}
