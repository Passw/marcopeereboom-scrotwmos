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
 * gfxjail_probe -- a vmm-gfx's jail seen from inside (test_session's
 * gfx_jail and gfx_jail_screen): run as a VM's vmm-gfx, -G path -R fd
 * -F fd -n name, or the screen's with -I fd too, in the root the monitor
 * makes it.  It writes on -R every name in its root, one line each,
 * "<type> <path>" (d, f, l with " -> <target>", c, o), then what it is:
 * its environment's size, uid and gid, its groups, its descriptor limits,
 * whether / and /sys take a write, whether the render node's mount is
 * read-only, nosuid and noexec, whether -F and -I are open, its
 * capability sets (effective, permitted, inheritable, ambient, bounding,
 * each a mask), and any descriptor but stdio, -R, -F and -I; then "end".  Then it waits on -R
 * until it hangs up.  Asked "m" there, it gives a blob as vmm-gfx's
 * MAP_REPLY does: a memfd of PROBE_BLOB bytes, every page written, so
 * charged to its cgroup, sent with SCM_RIGHTS and closed (test_session's
 * gfx_cgroup_kept).  Static: its root has no loader.
 */

#define _GNU_SOURCE	/* ST_NOEXEC */

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char	**environ;

/* A blob's size; gfx_cgroup_kept's fake VMM reads it off the memfd. */
#define PROBE_BLOB	(16 << 20)

static FILE	*out;

/* Every name under dir, depth first, in readdir's order. */
static void
walk(const char *dir)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	char		 p[PATH_MAX], l[PATH_MAX];
	ssize_t		 n;

	if ((d = opendir(dir)) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") == 0 ?
		    "" : dir, de->d_name);
		if (lstat(p, &st) != 0)
			continue;
		if (S_ISLNK(st.st_mode)) {
			n = readlink(p, l, sizeof(l) - 1);
			l[n > 0 ? n : 0] = '\0';
			fprintf(out, "l %s -> %s\n", p, l);
		} else if (S_ISDIR(st.st_mode)) {
			fprintf(out, "d %s\n", p);
			walk(p);
		} else
			fprintf(out, "%c %s\n", S_ISREG(st.st_mode) ? 'f' :
			    S_ISCHR(st.st_mode) ? 'c' : 'o', p);
	}
	(void)closedir(d);
}

/*
 * Its five capability sets, each a mask: capget's three; the ambient and
 * bounding sets asked for each capability, as its root has no /proc.
 */
static void
caps(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	d[2];
	unsigned long long		eff, prm, inh, amb = 0, bnd = 0;
	int				c;

	memset(&hdr, 0, sizeof(hdr));
	memset(d, 0, sizeof(d));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	if (syscall(SYS_capget, &hdr, d) != 0)
		return;
	eff = d[0].effective | (unsigned long long)d[1].effective << 32;
	prm = d[0].permitted | (unsigned long long)d[1].permitted << 32;
	inh = d[0].inheritable | (unsigned long long)d[1].inheritable << 32;
	for (c = 0; c < 64; c++) {
		if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET,
		    (unsigned long)c, 0, 0) == 1)
			amb |= 1ULL << c;
		if (prctl(PR_CAPBSET_READ, (unsigned long)c, 0, 0, 0) == 1)
			bnd |= 1ULL << c;
	}
	fprintf(out, "caps %llx %llx %llx %llx %llx\n", eff, prm, inh, amb,
	    bnd);
}

/* A blob, every page written, sent on r once; then closed. */
static void
blob(int r)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	}		 c;
	char		*p, b = 'm';
	int		 fd;

	if ((fd = memfd_create("blob", MFD_CLOEXEC)) < 0)
		return;
	if (ftruncate(fd, PROBE_BLOB) != 0 || (p = mmap(NULL, PROBE_BLOB,
	    PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
		(void)close(fd);
		return;
	}
	memset(p, 0xa5, PROBE_BLOB);
	(void)munmap(p, PROBE_BLOB);
	memset(&msg, 0, sizeof(msg));
	memset(&c, 0, sizeof(c));
	iov.iov_base = &b;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = c.buf;
	msg.msg_controllen = sizeof(c.buf);
	cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &fd, sizeof(int));
	(void)sendmsg(r, &msg, MSG_NOSIGNAL);
	(void)close(fd);
}

int
main(int argc, char *argv[])
{
	struct rlimit	rl;
	struct statvfs	sv;
	struct dirent	*de;
	DIR		*d;
	gid_t		gs[16];
	char		p[PATH_MAX];
	char		c;
	int		ch, fd, r = -1, f = -1, im = -1, n, i, open_fds = 0;

	while ((ch = getopt(argc, argv, "F:G:I:R:n:")) != -1)
		if (ch == 'R')
			r = atoi(optarg);
		else if (ch == 'F')
			f = atoi(optarg);
		else if (ch == 'I')
			im = atoi(optarg);
	if (r < 3 || (out = fdopen(dup(r), "w")) == NULL)
		return (1);
	walk("/");
	for (n = 0; environ[n] != NULL; n++)
		;
	fprintf(out, "env %d\n", n);
	fprintf(out, "uid %u %u gid %u %u\n", (unsigned)getuid(),
	    (unsigned)geteuid(), (unsigned)getgid(), (unsigned)getegid());
	n = getgroups(16, gs);
	fprintf(out, "groups");
	for (i = 0; i < n; i++)
		fprintf(out, " %u", (unsigned)gs[i]);
	fprintf(out, "\n");
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
		fprintf(out, "nofile %llu %llu\n",
		    (unsigned long long)rl.rlim_cur,
		    (unsigned long long)rl.rlim_max);
	fd = open("/x", O_CREAT | O_WRONLY, 0600);
	fprintf(out, "rofs / %d\n", fd == -1 && errno == EROFS);
	fd = open("/sys/x", O_CREAT | O_WRONLY, 0600);
	fprintf(out, "rofs /sys %d\n", fd == -1 && errno == EROFS);
	/* The render node's own mount: read-only, nosuid, noexec. */
	n = 0;
	if ((d = opendir("/dev/dri")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			(void)snprintf(p, sizeof(p), "/dev/dri/%s", de->d_name);
			n = statvfs(p, &sv) == 0 && (sv.f_flag & (ST_RDONLY |
			    ST_NOSUID | ST_NOEXEC)) == (ST_RDONLY | ST_NOSUID |
			    ST_NOEXEC);
		}
		(void)closedir(d);
	}
	fprintf(out, "rofs node %d\n", n);
	fprintf(out, "frame %d\n", f >= 3 && fcntl(f, F_GETFD) != -1);
	fprintf(out, "import %d\n", im >= 3 && fcntl(im, F_GETFD) != -1);
	caps();
	for (fd = 3; fd < 1024; fd++)
		if (fd != r && fd != f && fd != im && fd != fileno(out) &&
		    fcntl(fd, F_GETFD) != -1)
			open_fds++;
	fprintf(out, "fds %d\n", open_fds);
	fprintf(out, "end\n");
	if (fclose(out) != 0)
		return (1);
	while (read(r, &c, 1) == 1)
		if (c == 'm')
			blob(r);
	return (0);
}
