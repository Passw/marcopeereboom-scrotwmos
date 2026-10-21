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
 * jail_probe -- what a process finds itself to be inside a gfx VM jail
 * (lib/libsession/gfxvm_jail.c), static, as test_gfxvm_jail's vmm-gfx:
 * run as vmm-gfx is, it says on its fd 3 one line of
 *
 *	uid gid ngroups pid ppid nofile core nnp argc fds root env eff bnd
 *	pdeath mkdir-errno stdio
 *
 * -- its ids, its supplementary groups, its pid and its parent's in its
 * own PID namespace, its descriptor and core limits, whether it may
 * gain privilege, its arguments, its open descriptors, the entries of
 * its root, its environment's -- its capabilities, effective and
 * bounding, as two words of bits, its parent-death signal, the errno of
 * a mkdir in its root, and its stdio as bits: 1, 2 and 4 for 0, 1 and 2
 * on /dev/null, 8 for 2 a pipe.  It says one line on its stderr too,
 * which PID 1 relays from a pipe, under its slot's prefix.  Then
 * it waits for EOF on fd 3, so the test sees it running, and exits 0.
 */

#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include <linux/capability.h>

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern char	**environ;

int
main(int argc, char **argv)
{
	struct __user_cap_header_struct	h;
	struct __user_cap_data_struct	d[2];
	struct rlimit			nofile, core;
	char				line[512], b;
	DIR				*dir;
	unsigned long long		bnd = 0;
	struct stat			st;
	int				ndent = 0, nfd = 0, nenv = 0, fd, c;
	int				pdeath = 0, mk, stdio = 0;

	(void)argv;
	if ((dir = opendir("/")) != NULL) {
		while (readdir(dir) != NULL)
			ndent++;
		(void)closedir(dir);
	}
	for (fd = 0; fd < 64; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			nfd++;
	while (environ != NULL && environ[nenv] != NULL)
		nenv++;
	memset(&h, 0, sizeof(h));
	memset(d, 0, sizeof(d));
	h.version = _LINUX_CAPABILITY_VERSION_3;
	(void)syscall(SYS_capget, &h, d);
	for (c = 0; c < 64; c++)
		if (prctl(PR_CAPBSET_READ, c, 0, 0, 0) == 1)
			bnd |= 1ULL << c;
	(void)prctl(PR_GET_PDEATHSIG, &pdeath, 0, 0, 0);
	mk = mkdir("/probe", 0700) == 0 ? 0 : errno;
	for (fd = 0; fd < 3; fd++)
		if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) &&
		    st.st_rdev == makedev(1, 3))
			stdio |= 1 << fd;
	if (fstat(2, &st) == 0 && S_ISFIFO(st.st_mode))
		stdio |= 8;
	(void)getrlimit(RLIMIT_NOFILE, &nofile);
	(void)getrlimit(RLIMIT_CORE, &core);
	(void)snprintf(line, sizeof(line), "%u %u %d %d %d %llu %llu %d %d "
	    "%d %d %d %llx %llx %d %d %d\n", (unsigned)getuid(),
	    (unsigned)getgid(),
	    getgroups(0, NULL), (int)getpid(), (int)getppid(),
	    (unsigned long long)nofile.rlim_max,
	    (unsigned long long)core.rlim_max,
	    prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0), argc, nfd, ndent - 2,
	    nenv, (unsigned long long)d[0].effective |
	    (unsigned long long)d[1].effective << 32, bnd, pdeath, mk, stdio);
	(void)dprintf(2, "jail_probe: its stderr\n");
	(void)write(3, line, strlen(line));
	while (read(3, &b, 1) > 0)
		continue;
	return (0);
}
