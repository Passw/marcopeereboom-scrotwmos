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
 * test_template_end -- a template's own end clears its mark.  A template is a
 * VM whose session_disk is a file, so it runs only where swm-wl runs on a
 * host (byol); no appliance has one.  The root monitor,
 * headless, launches one template VM with no network; the test reads the
 * image's dirty mark while it runs, then tells the compositor to end (TERM),
 * which sends every session its SHUTDOWN at once: the guest powers itself
 * off, its bus closes, and the session is destroyed after.  Rows:
 *
 *   1  the session launched, its image marked dirty;
 *   2  the end: its guest powered itself off, stopped by no signal, and
 *      the session destroyed;
 *   3  the compositor ended, and the mark is gone: the next start runs.
 *
 * Nothing on the host is changed: no link, no address, no rule; the volume
 * and the logs are under /tmp/tpl.<pid>/, removed on a pass; the tree
 * the run's binaries run from is /tmp/tpl-tree.*, removed always.
 *
 * usage: test_template_end <swm-wl> <swm-vmm>, as root under sudo (make
 * check-template-end).  env: ROOTFS, the volume's tree (default
 * ~/scrotwmos-root).  Needs /dev/kvm and the guest-std blob (make kernel).
 */

#define _GNU_SOURCE

#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"

#define PLAN		3
#define TPL		"tpl"
#define TPL_UID		500007
#define LAUNCH_MS	120000
#define END_MS		60000

/* session.c's SESSION_TEMPLATE_XATTR. */
#define TEMPLATE_XATTR	"user.swm_template_dirty"

#define RE_LAUNCHED	"session " TPL ": launched"
#define RE_DESTROY	"session " TPL ": destroying"
#define RE_OFF		"swm-vmm: guest powered off"
#define RE_SIGNAL	"swm-vmm: signal [0-9]+, stopping guest"

static char	root[1024], dir[1280], img[PATH_MAX], conf[PATH_MAX];
static char	logp[PATH_MAX], rundir[PATH_MAX];
static char	tree[] = "/tmp/tpl-tree.XXXXXX";

/*
 * The tree the run's swm-wl and swm-vmm run from, root's, in /tmp, as the
 * appliance ships it (test_vm_switch's stage): the launcher opens the
 * kernel as the session's uid and verifies it against the tree's index,
 * and the operator's home need not be passable.
 */
static const char	*tree_dirs[] = { "bin", "kernel",
	"kernel/keys", "build", "build/kernel" };
static const char	*tree_data[] = { "kernel/TREE",
	"kernel/keys/kernel.pub", "build/kernel/index",
	"build/kernel/index.sig" };

/* The guest-std blob the signed index under base names. */
static int
blob_path(const char *base, char *out, size_t len)
{
	char	path[PATH_MAX], line[512], f[4][256];
	FILE	*fp;
	int	rv = -1;

	(void)snprintf(path, sizeof(path), "%s/build/kernel/index", base);
	if ((fp = fopen(path, "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL)
		if (sscanf(line, "%255s %255s %255s %255s", f[0], f[1], f[2],
		    f[3]) == 4 && strcmp(f[0], "guest-std") == 0) {
			(void)snprintf(out, len, "%s/build/kernel/%s", base,
			    f[3]);
			rv = access(out, R_OK);
			break;
		}
	(void)fclose(fp);
	return (rv);
}

static int
copy_file(const char *src, const char *dst, mode_t mode)
{
	char	buf[65536];
	ssize_t	n;
	int	in, out, ok = 1;

	if ((in = open(src, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	if ((out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, mode)) == -1) {
		(void)close(in);
		return (-1);
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) {
			ok = 0;
			break;
		}
	if (n < 0 || fchmod(out, mode) != 0)
		ok = 0;
	(void)close(in);
	return (close(out) == 0 && ok ? 0 : -1);
}

/* src to tree/rel. */
static int
stage_file(const char *src, const char *rel, mode_t mode)
{
	char	dst[PATH_MAX];

	(void)snprintf(dst, sizeof(dst), "%s/%s", tree, rel);
	return (copy_file(src, dst, mode));
}

/* The tree, staged: 0, the blob's path in blob. */
static int
stage(const char *swm_wl, const char *vmm, char *blob, size_t len)
{
	char	src[PATH_MAX], p[PATH_MAX];
	size_t	i;

	if (mkdtemp(tree) == NULL || chmod(tree, 0755) != 0)
		return (-1);
	for (i = 0; i < sizeof(tree_dirs) / sizeof(tree_dirs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", tree, tree_dirs[i]);
		if (mkdir(p, 0755) != 0)
			return (-1);
	}
	if (stage_file(swm_wl, "bin/swm-wl", 0755) != 0 ||
	    stage_file(vmm, "bin/swm-vmm", 0755) != 0)
		return (-1);
	for (i = 0; i < sizeof(tree_data) / sizeof(tree_data[0]); i++) {
		(void)snprintf(src, sizeof(src), "%s/%s", root, tree_data[i]);
		if (stage_file(src, tree_data[i], 0644) != 0)
			return (-1);
	}
	if (blob_path(root, src, sizeof(src)) != 0 ||
	    stage_file(src, src + strlen(root) + 1, 0644) != 0)
		return (-1);
	return (blob_path(tree, blob, len));
}

/* The tree, unstaged: its blob, its files, its directories; none else. */
static void
unstage(void)
{
	char	p[PATH_MAX];
	size_t	i;

	if (blob_path(tree, p, sizeof(p)) == 0)
		(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/bin/swm-wl", tree);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/bin/swm-vmm", tree);
	(void)unlink(p);
	for (i = 0; i < sizeof(tree_data) / sizeof(tree_data[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", tree, tree_data[i]);
		(void)unlink(p);
	}
	for (i = sizeof(tree_dirs) / sizeof(tree_dirs[0]); i > 0; i--) {
		(void)snprintf(p, sizeof(p), "%s/%s", tree, tree_dirs[i - 1]);
		(void)rmdir(p);
	}
	if (rmdir(tree) != 0)
		printf("  left %s: %s\n", tree, strerror(errno));
}

/* make volume, from rootfs, to img: 0 or -1. */
static int
volume(const char *rootfs)
{
	char			 vlog[PATH_MAX];
	char			*argv[9], *envp[2];
	struct e2e_child	 c;
	struct e2e_log		 l;
	pid_t			 pid;
	int			 fd, st = -1;

	(void)snprintf(vlog, sizeof(vlog), "%s/volume.log", dir);
	if ((fd = open(vlog, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0644)) == -1)
		return (-1);
	argv[0] = (char *)"/bin/sh";
	argv[1] = (char *)"-c";
	argv[2] = (char *)E2E_MAKE_VOLUME;
	argv[3] = (char *)"sh";
	argv[4] = root;
	argv[5] = (char *)rootfs;
	argv[6] = img;
	argv[7] = (char *)"4G";
	argv[8] = NULL;
	envp[0] = (char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin";
	envp[1] = NULL;
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.envp = envp;
	c.netns = -1;
	c.out = fd;
	c.in = -1;
	pid = e2e_spawn(&c, NULL);
	(void)close(fd);
	if (pid > 0)
		while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
			;
	if (pid <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("    make volume failed; its log %s ends:\n", vlog);
		if (e2e_log_open(&l, vlog) == 0) {
			e2e_log_show(&l, ".", 0, 6);
			e2e_log_close(&l);
		}
		return (-1);
	}
	/* The launcher opens it as the session's uid; the dir passable. */
	if (chown(img, TPL_UID, TPL_UID) != 0 || chmod(img, 0600) != 0 ||
	    chmod(dir, 0711) != 0)
		return (-1);
	return (0);
}

static int
config(const char *blob)
{
	FILE	*f;

	(void)snprintf(conf, sizeof(conf), "%s/swm.conf", dir);
	if ((f = fopen(conf, "wxe")) == NULL)
		return (-1);
	fprintf(f, "bar_enabled\t\t= 0\n");
	fprintf(f, "guru_grab\t\t= 0\n");
	fprintf(f, "wayland_output_width\t= 1024\n");
	fprintf(f, "wayland_output_height\t= 768\n");
	fprintf(f, "session_isolation[%s]\t= vm\n", TPL);
	fprintf(f, "session_daemon[%s]\t= %s/bin/swm-vmm\n", TPL, tree);
	fprintf(f, "session_kernel[%s]\t= %s\n", TPL, blob);
	fprintf(f, "session_disk[%s]\t= %s\n", TPL, img);
	fprintf(f, "session_uid[%s]\t= %u\n", TPL, (unsigned)TPL_UID);
	fprintf(f, "session_class[%s]\t= template\n", TPL);
	fprintf(f, "workspace_session[1]\t= %s\n", TPL);
	fprintf(f, "session_default\t\t= %s\n", TPL);
	return (fclose(f) == 0 ? 0 : -1);
}

/* The compositor as root, headless, the operator named as sudo names one. */
static pid_t
wm_start(const struct e2e_op *op, int *pfd)
{
	static char		 e[7][PATH_MAX + 32], wl[PATH_MAX];
	char			*argv[4], *envp[11];
	struct e2e_child	 c;
	pid_t			 pid;
	int			 fd, n = 0, i;

	if ((fd = open(logp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0644)) == -1)
		return (-1);
	envp[n++] = (char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin";
	envp[n++] = (char *)"WLR_BACKENDS=headless";
	envp[n++] = (char *)"WLR_RENDERER=pixman";
	(void)snprintf(e[0], sizeof(e[0]), "XDG_RUNTIME_DIR=%s", rundir);
	(void)snprintf(e[1], sizeof(e[1]), "HOME=%s", op->home);
	(void)snprintf(e[2], sizeof(e[2]), "USER=%s", op->name);
	(void)snprintf(e[3], sizeof(e[3]), "LOGNAME=%s", op->name);
	(void)snprintf(e[4], sizeof(e[4]), "SUDO_UID=%u", (unsigned)op->uid);
	(void)snprintf(e[5], sizeof(e[5]), "SUDO_GID=%u", (unsigned)op->gid);
	(void)snprintf(e[6], sizeof(e[6]), "SUDO_USER=%s", op->name);
	for (i = 0; i < 7; i++)
		envp[n++] = e[i];
	envp[n] = NULL;
	(void)snprintf(wl, sizeof(wl), "%s/bin/swm-wl", tree);
	argv[0] = wl;
	argv[1] = (char *)"-f";
	argv[2] = conf;
	argv[3] = NULL;
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.envp = envp;
	c.netns = -1;
	c.out = fd;
	c.in = -1;
	pid = e2e_spawn(&c, pfd);
	(void)close(fd);
	return (pid);
}

int
main(int argc, char *argv[])
{
	struct e2e_op	 op;
	struct e2e_log	 l;
	char		 exe[PATH_MAX], blob[PATH_MAX], rootfs[PATH_MAX];
	char		*s;
	pid_t		 wm;
	long		 d, o, sig;
	int		 i, pfd = -1, dirty, rc;

	setvbuf(stdout, NULL, _IOLBF, 0);
	tally_plan(PLAN);
	e2e_signals();
	if (argc != 3)
		tally_skip("usage: test_template_end <swm-wl> <swm-vmm>");
	if (geteuid() != 0)
		tally_skip("not root (check-template-end runs it under sudo)");
	if (e2e_operator(&op) != 0)
		tally_skip("no SUDO_UID and SUDO_GID: run it under sudo");
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		tally_skip("no /dev/kvm");
	if (access(argv[1], X_OK) != 0 || access(argv[2], X_OK) != 0)
		tally_skip("no swm-wl or swm-vmm (make, make vmm)");
	/* The tree from this program's own path: build/regress/<it>. */
	if (realpath("/proc/self/exe", exe) == NULL)
		return (1);
	for (i = 0; i < 3; i++) {
		if ((s = strrchr(exe, '/')) == NULL)
			return (1);
		*s = '\0';
	}
	if (strlen(exe) >= sizeof(root))
		tally_skip("the tree's path is too long");
	(void)strlcpy(root, exe, sizeof(root));
	if (blob_path(root, blob, sizeof(blob)) != 0)
		tally_skip("no guest-std blob in the index (make kernel)");
	if (getenv("ROOTFS") != NULL && getenv("ROOTFS")[0] != '\0')
		(void)strlcpy(rootfs, getenv("ROOTFS"), sizeof(rootfs));
	else
		(void)snprintf(rootfs, sizeof(rootfs), "%s/scrotwmos-root",
		    op.home);
	if (access(rootfs, R_OK) != 0)
		tally_skip("no ROOTFS %s", rootfs);

	(void)snprintf(dir, sizeof(dir), "/tmp/tpl.%d", (int)getpid());
	if (mkdir(dir, 0755) != 0) {
		printf("FAIL: %s: %s\n", dir, strerror(errno));
		return (1);
	}
	(void)snprintf(img, sizeof(img), "%s/%s.img", dir, TPL);
	(void)snprintf(logp, sizeof(logp), "%s/wm.log", dir);
	/* The compositor's runtime dir, the operator's own, as it wants. */
	(void)snprintf(rundir, sizeof(rundir), "%s/run", dir);
	if (mkdir(rundir, 0700) != 0 || chown(rundir, op.uid, op.gid) != 0) {
		printf("FAIL: %s: %s\n", rundir, strerror(errno));
		return (1);
	}
	printf("=== a template's own end: %s ===\n", dir);
	if (stage(argv[1], argv[2], blob, sizeof(blob)) != 0 ||
	    volume(rootfs) != 0 || config(blob) != 0) {
		tally_fail("the volume or the config: %s", strerror(errno));
		tally_skip_note(PLAN - 1, "no session");
		unstage();
		return (tally_done());
	}
	if ((wm = wm_start(&op, &pfd)) <= 0 || pfd == -1 ||
	    e2e_log_open(&l, logp) != 0) {
		tally_fail("the compositor did not start");
		tally_skip_note(PLAN - 1, "no session");
		unstage();
		return (tally_done());
	}

	/* 1: launched, and marked while it runs. */
	d = e2e_log_wait(&l, RE_LAUNCHED, 0, LAUNCH_MS);
	dirty = getxattr(img, TEMPLATE_XATTR, NULL, 0) >= 0;
	if (!tally_check(d >= 0 && dirty, "1: the template launched, its "
	    "image marked dirty"))
		e2e_log_show(&l, "session|monitor|template", 0, 12);

	/*
	 * 2: TERM ends the compositor: the guest's own end, then the
	 * destroy, each after the launch.
	 */
	(void)e2e_signal(pfd, SIGTERM);
	rc = e2e_pidfd_wait(pfd, END_MS);
	(void)e2e_log_poll(&l);
	o = d < 0 ? -1 : e2e_log_find(&l, RE_OFF, (size_t)d);
	sig = d < 0 ? -1 : e2e_log_find(&l, RE_SIGNAL, (size_t)d);
	d = d < 0 ? -1 : e2e_log_find(&l, RE_DESTROY, (size_t)d);
	if (!tally_check(o >= 0 && sig < 0 && d >= 0, "2: destroyed, its "
	    "guest powered itself off, stopped by no signal"))
		e2e_log_show(&l, "destroying|stopping guest|powered off", 0,
		    10);

	/* 3: the compositor gone, the mark gone. */
	if (!tally_check(rc == 0 && dirty &&
	    getxattr(img, TEMPLATE_XATTR, NULL, 0) < 0 && errno == ENODATA,
	    "3: the compositor ended; the template's mark is gone"))
		tally_detail("compositor ended: %s; marked now: %s",
		    rc == 0 ? "yes" : "no",
		    getxattr(img, TEMPLATE_XATTR, NULL, 0) >= 0 ? "yes" : "no");
	if (rc != 0)
		(void)e2e_stop(wm, pfd, 10000);
	else
		while (waitpid(wm, NULL, 0) == -1 && errno == EINTR)
			;
	(void)close(pfd);
	e2e_log_close(&l);

	unstage();
	rc = tally_done();
	if (rc == 0) {
		(void)unlink(img);
		(void)unlink(conf);
		(void)unlink(logp);
		(void)snprintf(exe, sizeof(exe), "%s/volume.log", dir);
		(void)unlink(exe);
		(void)rmdir(rundir);
		if (rmdir(dir) != 0)
			printf("  left %s: %s\n", dir, strerror(errno));
	} else
		printf("the run's files: %s\n", dir);
	return (rc);
}
