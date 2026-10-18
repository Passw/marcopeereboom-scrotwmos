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
 * gfx_jail): run as a VM's vmm-gfx, -G path -R fd -F fd -n name, in the
 * root the monitor makes it.  It writes on -R every name in its root, one
 * line each, "<type> <path>" (d, f, l with " -> <target>", c, o), then
 * what it is: its environment's size, uid and gid, its groups, its
 * descriptor limits, whether / and /sys take a write, whether the render
 * node's mount is read-only, nosuid and noexec, whether -F is open, and
 * any descriptor but stdio, -R and -F; then "end".  Static: its root has
 * no loader.
 */

#define _GNU_SOURCE	/* ST_NOEXEC */

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char	**environ;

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

int
main(int argc, char *argv[])
{
	struct rlimit	rl;
	struct statvfs	sv;
	struct dirent	*de;
	DIR		*d;
	gid_t		gs[16];
	char		p[PATH_MAX];
	int		ch, fd, r = -1, f = -1, n, i, open_fds = 0;

	while ((ch = getopt(argc, argv, "F:G:R:n:")) != -1)
		if (ch == 'R')
			r = atoi(optarg);
		else if (ch == 'F')
			f = atoi(optarg);
	if (r < 3 || (out = fdopen(r, "w")) == NULL)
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
	for (fd = 3; fd < 1024; fd++)
		if (fd != r && fd != f && fcntl(fd, F_GETFD) != -1)
			open_fds++;
	fprintf(out, "fds %d\n", open_fds);
	fprintf(out, "end\n");
	return (fclose(out) == 0 ? 0 : 1);
}
