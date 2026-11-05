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
 * vmsw_l1 -- the /init of check-vm-switch's machine, L1
 * (test_vm_switch_boot.sh).  Never shipped.  L1 runs the build host's own
 * tree, read-only, from 9p (mount tag "host"), the build directory
 * writable over it (tag "build", at the path its first line names), each
 * of the tree's top directories bound into a tmpfs root, so L1's / is
 * its own to write (the appliance's /swm-handoff and /swmdata, which the
 * suite lays down), with tmpfs at /run and /tmp; then it runs, chrooted
 * there, /bin/sh on the script the second line names, with the rest of
 * the lines its arguments.  The script powers L1 off; this never
 * returns.  Static: the initramfs has no library to load.  Said on the
 * console, "vmsw_l1:".
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define L1_ROOT		"/host"
#define L1_NEW		"/new"
#define L1_9P		"trans=virtio,version=9p2000.L,msize=524288"
#define L1_ARGS		16

/* L1's own, never the host's. */
static const char	*top[] = { "dev", "proc", "sys", "run", "tmp" };
#define NTOP	((int)(sizeof(top) / sizeof(top[0])))

static void __attribute__((__noreturn__))
die(const char *what)
{
	printf("vmsw_l1: %s: %s\n", what, strerror(errno));
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int
main(void)
{
	static char		 line[L1_ARGS][4096];
	char			*argv[L1_ARGS + 2];
	char			 path[4096 + sizeof(L1_ROOT)], link[4096];
	char			 to[512];
	struct dirent		*de;
	struct stat		 st;
	DIR			*d;
	FILE			*f;
	int			 n = 0, i;
	size_t			 len;
	ssize_t			 ll;

	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) != 0 &&
	    errno != EBUSY)
		die("mount /dev");
	if (mount("proc", "/proc", "proc", 0, NULL) != 0 ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL) != 0)
		die("mount /proc, /sys");
	if ((f = fopen("/cmd", "r")) == NULL)
		die("/cmd");
	while (n < L1_ARGS && fgets(line[n], sizeof(line[n]), f) != NULL) {
		len = strlen(line[n]);
		if (len > 0 && line[n][len - 1] == '\n')
			line[n][len - 1] = '\0';
		n++;
	}
	(void)fclose(f);
	if (n < 2)
		die("/cmd: a build directory and a script");
	(void)mkdir(L1_ROOT, 0755);
	(void)snprintf(path, sizeof(path), "%s%s", L1_ROOT, line[0]);
	if (mount("host", L1_ROOT, "9p", MS_RDONLY, L1_9P) != 0)
		die("mount the host's tree");
	if (mount("build", path, "9p", 0, L1_9P) != 0)
		die("mount the build directory");
	(void)mkdir(L1_NEW, 0755);
	if (mount("tmpfs", L1_NEW, "tmpfs", 0, "mode=0755") != 0)
		die("mount the root");
	if ((d = opendir(L1_ROOT)) == NULL)
		die("the host's tree");
	while ((de = readdir(d)) != NULL) {
		for (i = 0; i < NTOP; i++)
			if (strcmp(de->d_name, top[i]) == 0)
				break;
		if (de->d_name[0] == '.' || i < NTOP)
			continue;
		(void)snprintf(path, sizeof(path), "%s/%s", L1_ROOT,
		    de->d_name);
		(void)snprintf(to, sizeof(to), "%s/%s", L1_NEW, de->d_name);
		if (lstat(path, &st) != 0)
			continue;
		if (S_ISLNK(st.st_mode)) {
			if ((ll = readlink(path, link, sizeof(link) - 1)) < 0 ||
			    (link[ll] = '\0', symlink(link, to)) != 0)
				die(path);
		} else if (S_ISDIR(st.st_mode) && (mkdir(to, 0755) != 0 ||
		    mount(path, to, NULL, MS_BIND | MS_REC, NULL) != 0))
			die(path);
	}
	(void)closedir(d);
	for (i = 0; i < NTOP; i++) {
		(void)snprintf(to, sizeof(to), "%s/%s", L1_NEW, top[i]);
		if (mkdir(to, 0755) != 0)
			die(to);
	}
	if (mount("tmpfs", L1_NEW "/run", "tmpfs", 0, "mode=0755") != 0 ||
	    mount("tmpfs", L1_NEW "/tmp", "tmpfs", 0, "mode=1777") != 0)
		die("mount /run, /tmp");
	if (mount("/dev", L1_NEW "/dev", NULL, MS_MOVE, NULL) != 0 ||
	    mount("/proc", L1_NEW "/proc", NULL, MS_MOVE, NULL) != 0 ||
	    mount("/sys", L1_NEW "/sys", NULL, MS_MOVE, NULL) != 0)
		die("move /dev, /proc, /sys");
	/*
	 * switch_root's: the root moved over /, not a chroot alone, so a
	 * process that enters a mount namespace of L1's (setns) lands in it.
	 */
	if (chdir(L1_NEW) != 0 || mount(".", "/", NULL, MS_MOVE, NULL) != 0 ||
	    chroot(".") != 0 || chdir("/") != 0)
		die("switch the root");
	argv[0] = (char *)"/bin/sh";
	for (i = 1; i < n; i++)
		argv[i] = line[i];
	argv[n] = NULL;
	printf("vmsw_l1: the host's tree up; %s\n", line[1]);
	fflush(stdout);
	(void)execv(argv[0], argv);
	die("exec /bin/sh");
}
