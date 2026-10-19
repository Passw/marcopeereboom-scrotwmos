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
 * vmjail_probe: launched as a VM-kind session's daemon (test_session's
 * vm_jail), it looks at its jail from inside -- what an escaped guest in
 * the VMM would find -- and writes one line per check to the bus (-f):
 * "ok <what>" or "bad <what>", then "memlock <soft> <hard>", "scrub
 * <0 or 1>" (whether it was given -X) and "uid <uid>", then "ns <name>
 * <link>" for each namespace the test compares with its own, then
 * "end".  Static: its root has no loader.
 */

#define _GNU_SOURCE	/* O_PATH */

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static FILE	*out;

static void
say(int ok, const char *what)
{
	fprintf(out, "%s %s\n", ok ? "ok" : "bad", what);
}

/* The names in dir, in readdir's order, one line, a space apart. */
static int
names(const char *dir, char *buf, size_t len)
{
	struct dirent	*de;
	DIR		*d;
	size_t		 off = 0;

	buf[0] = '\0';
	if ((d = opendir(dir)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		off += (size_t)snprintf(buf + off, off < len ? len - off : 0,
		    "%s%s", off ? " " : "", de->d_name);
	}
	(void)closedir(d);
	return (off < len ? 0 : -1);
}

static int
same(int a, int b)
{
	struct stat	sa, sb;

	return (fstat(a, &sa) == 0 && fstat(b, &sb) == 0 &&
	    sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
}

int
main(int argc, char *argv[])
{
	struct stat	 st;
	char		 buf[1024], path[64], want[64];
	const char	*ns[] = { "mnt", "ipc", "uts", "cgroup" };
	struct rlimit	 rl;
	int		 bus = -1, kvm = -1, share = -1, ch, fd, ok;
	int		 vfc = -1, vfg = -1, scrub = 0;
	size_t		 i;
	struct dirent	*de;
	DIR		*d;

	while ((ch = getopt(argc, argv, "A:C:f:g:M:s:u:V:X")) != -1) {
		switch (ch) {
		case 'X':
			scrub = 1;
			break;
		case 'C':
			vfc = atoi(optarg);
			break;
		case 'V':
			vfg = atoi(optarg);
			break;
		case 'f':
			bus = atoi(optarg);
			break;
		case 'M':
			kvm = atoi(optarg);
			break;
		case 's':
			share = atoi(optarg);
			break;
		default:
			break;
		}
	}
	if (bus < 3 || (out = fdopen(bus, "w")) == NULL)
		return (1);

	/* The root: proc and nothing else; /proc, this process alone. */
	say(names("/", buf, sizeof(buf)) == 0 && strcmp(buf, "proc") == 0,
	    "the root holds only proc");
	(void)snprintf(want, sizeof(want), "%d", (int)getpid());
	ok = (d = opendir("/proc")) != NULL;
	while (ok && (de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0 &&
		    strcmp(de->d_name, "self") != 0 &&
		    strcmp(de->d_name, "thread-self") != 0 &&
		    strcmp(de->d_name, want) != 0)
			ok = 0;
	if (d != NULL)
		(void)closedir(d);
	say(ok, "/proc shows self, thread-self and this pid alone");
	say(open("/etc/passwd", O_RDONLY) == -1 && errno == ENOENT &&
	    open("/home", O_RDONLY) == -1 && errno == ENOENT &&
	    open("/proc/sys/kernel/hostname", O_RDONLY) == -1,
	    "no host file by name: /etc/passwd, /home, /proc/sys");
	say(open("/x", O_CREAT | O_WRONLY, 0600) == -1 && errno == EROFS,
	    "the root is read-only");

	/* The share: ".." stays at its root, by descriptor or by /proc. */
	if (share >= 0) {
		fd = openat(share, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
		say(fd >= 0 && same(fd, share),
		    "the share's .. by openat is the share's root");
		if (fd >= 0)
			(void)close(fd);
		(void)snprintf(path, sizeof(path), "/proc/self/fd/%d/../..",
		    share);
		fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
		say(fd >= 0 && same(fd, share),
		    "the share's .. through /proc is the share's root");
		if (fd >= 0)
			(void)close(fd);
	} else
		say(0, "no share was handed in");

	/* /dev/kvm a descriptor: the kvm device. */
	say(kvm >= 3 && fstat(kvm, &st) == 0 && S_ISCHR(st.st_mode) &&
	    major(st.st_rdev) == 10 && minor(st.st_rdev) == 232,
	    "-M is /dev/kvm");

	/* Nothing open but stdio and what the options name. */
	ok = (d = opendir("/proc/self/fd")) != NULL;
	while (ok && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		fd = atoi(de->d_name);
		if (fd > 2 && fd != bus && fd != kvm && fd != share &&
		    fd != vfc && fd != vfg && fd != dirfd(d))
			ok = 0;
	}
	if (d != NULL)
		(void)closedir(d);
	say(ok, "no descriptor but stdio, the bus, -M, -s, -C and -V");
	/* A whole GPU's: the two the options name, open. */
	if (vfc >= 0 || vfg >= 0)
		say(vfc >= 3 && vfg >= 3 && vfc != vfg &&
		    fcntl(vfc, F_GETFD) != -1 && fcntl(vfg, F_GETFD) != -1,
		    "-C and -V held");

	/* The memory lock limit, soft and hard: a whole GPU's is its RAM. */
	if (getrlimit(RLIMIT_MEMLOCK, &rl) == 0)
		fprintf(out, "memlock %llu %llu\n",
		    (unsigned long long)rl.rlim_cur,
		    (unsigned long long)rl.rlim_max);
	fprintf(out, "scrub %d\nuid %u\n", scrub, (unsigned)getuid());

	for (i = 0; i < sizeof(ns) / sizeof(ns[0]); i++) {
		ssize_t	n;

		(void)snprintf(path, sizeof(path), "/proc/self/ns/%s", ns[i]);
		n = readlink(path, buf, sizeof(buf) - 1);
		buf[n > 0 ? n : 0] = '\0';
		fprintf(out, "ns %s %s\n", ns[i], buf);
	}
	fprintf(out, "end\n");
	return (fclose(out) == 0 ? 0 : 1);
}
