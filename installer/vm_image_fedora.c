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
 * swmtool vm image build <recipe> -- a base image by its OS's net
 * install (doc/design-byol-vms.md, "Build: fedora-45").
 *
 *   swmtool vm image build <recipe> [--dir DIR]
 *	the recipe (vm_recipe.c) run: its release's signed CHECKSUM
 *	fetched and checked by gpgv against the key baked in, the pxeboot
 *	kernel and initrd and anaconda's stage2 (images/install.img)
 *	fetched and checked against the recipe's sha256s (a mismatch
 *	builds nothing, no qemu run), then the OS's unattended net
 *	install in a temporary qemu: user-mode net alone, a new sparse
 *	qcow2, the kickstart (vm_recipe.c) and the checked stage2 served
 *	by qemu's guestfwd, the install's console a log.  It ends when
 *	qemu exits; vm_image_seal (vm_image.c) then lays
 *	<dir>/<recipe>.qcow2 with .sha256, .log and .yaml.  dir is
 *	VM_IMAGES by default.  As root, the work runs as the build
 *	range's root (vm_range.c), kvm's group its own, in a directory of
 *	its own; dir and the image stay root's.
 *   swmtool vm image serve <dir> <path>...
 *	guestfwd's command: one HTTP request on stdin, its answer on
 *	stdout (vmi_serve): a GET of /<path>, dir/<path> streamed.
 *
 * BIOS boot: SeaBIOS, qemu's own; no OVMF on the host.
 */

#include "installer/install.h"	/* step_next */
#include "installer/vm.h"
#include "lib/libcompat/rw.h"
#include "lib/libsession/beneath.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>

#include <endian.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VMB_QEMU	"qemu-system-x86_64"
#define VMB_KS_IP	"10.0.2.100"		/* guestfwd's, in slirp's net */
#define VMB_STAGE2	"images/install.img"	/* anaconda's, in the tree */
#define VMB_SERVED	"ks.cfg " VMB_STAGE2	/* what guestfwd serves */
#define VMB_GATE_ACL	5			/* vmb_gate's ACL entries */
#define VMB_SERVE_MS	10000			/* a request's time */
#define VMB_FETCH_S	1800			/* a download's */
#define VMB_FETCH_TRIES	4			/* curl runs, a cut-off resumed */
#define VMB_CURL_PARTIAL 18			/* curl: a download cut off */
#define VMB_INSTALL_S	(3 * 3600)		/* the install's */
#define VMB_STEPS	6

volatile sig_atomic_t	vmb_quit;

static void
vmb_sig(int sig)
{
	vmb_quit = 1;
}

void
vmb_step(const char *what)
{
	step_next("%s", what);
}

pid_t
vmb_spawn(const char *const argv[], int in, int out)
{
	pid_t	pid;
	int	nul;

	if ((pid = fork()) < 0) {
		warn("fork");
		return (-1);
	}
	if (pid == 0) {
		(void)setpgid(0, 0);
		if (in < 0 && (in = open("/dev/null", O_RDONLY)) < 0)
			_exit(127);
		if (out < 0 && (nul = open("/dev/null", O_WRONLY)) >= 0)
			out = nul;
		if (dup2(in, STDIN_FILENO) < 0 || (out >= 0 &&
		    dup2(out, STDOUT_FILENO) < 0))
			_exit(127);
		execvp(argv[0], (char *const *)argv);
		warn("%s", argv[0]);
		_exit(127);
	}
	return (pid);
}

int
vmb_wait(pid_t pid, const char *what, int timeout_s)
{
	int	st;

	return (vmb_reap(pid, what, timeout_s, SIGTERM, VMB_KILL_S,
	    &st) == 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

int
vmb_reap(pid_t pid, const char *what, int timeout_s, int sig, int kill_s,
    int *st)
{
	struct timespec	 ts, *tp;
	struct pollfd	 p;
	sigset_t	 hold, old;
	time_t		 now, at, end = 0, kill_at = 0;
	pid_t		 w;
	int		 sent = 0;

	if (timeout_s > 0)
		end = time(NULL) + timeout_s;
	(void)sigemptyset(&hold);
	(void)sigaddset(&hold, SIGINT);
	(void)sigaddset(&hold, SIGTERM);
	(void)sigaddset(&hold, SIGHUP);
	(void)sigprocmask(SIG_BLOCK, &hold, &old);
	if ((p.fd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0) {
		warn("pidfd_open");
		goto fail;
	}
	p.events = POLLIN;
	for (;;) {
		now = time(NULL);
		if (!sent && (vmb_quit || (end != 0 && now >= end))) {
			if (what != NULL)
				warnx("%s: %s", what, vmb_quit ? "stopped" :
				    "timed out");
			(void)kill(pid, sig);
			sent = 1;
			if (kill_s > 0)
				kill_at = now + kill_s;
		} else if (kill_at != 0 && now >= kill_at) {
			(void)kill(pid, SIGKILL);
			kill_at = 0;
		}
		at = sent ? kill_at : end;
		tp = NULL;
		if (at != 0) {
			ts.tv_sec = at > now ? at - now : 0;
			ts.tv_nsec = 0;
			tp = &ts;
		}
		if (ppoll(&p, 1, tp, &old) < 0 && errno != EINTR) {
			warn("ppoll");
			goto fail;
		}
		if ((w = waitpid(pid, st, WNOHANG)) == pid)
			break;
		if (w < 0 && errno != EINTR) {
			warn("waitpid");
			goto fail;
		}
	}
	(void)close(p.fd);
	(void)sigprocmask(SIG_SETMASK, &old, NULL);
	return (sent);
fail:
	(void)kill(pid, SIGKILL);
	while (waitpid(pid, st, 0) < 0 && errno == EINTR)
		;
	if (p.fd >= 0)
		(void)close(p.fd);
	(void)sigprocmask(SIG_SETMASK, &old, NULL);
	return (-1);
}

int
vmb_run(const char *const argv[], int timeout_s)
{
	pid_t	pid;

	if ((pid = vmb_spawn(argv, -1, STDOUT_FILENO)) < 0)
		return (-1);
	return (vmb_wait(pid, argv[0], timeout_s));
}

/*
 * url into path, by curl over HTTPS alone.  curl's --retry takes a
 * timeout or a 5xx again from the start; a download cut off (curl's 18,
 * a partial file) is taken on by a new curl that resumes at path's end
 * (-C -), VMB_FETCH_TRIES in all.  path is removed first, so a file
 * left there is never resumed.  The sum the caller checks is the
 * proof.  0, or -1 said.
 */
int
vmb_fetch(const char *url, const char *path)
{
	const char	*argv[] = { "curl", "-fsSL", "--proto", "=https",
	    "--tlsv1.2", "--retry", "3", "-o", path, url,
	    NULL, NULL, NULL };		/* -C -, from the second run */
	const size_t	 resume = sizeof(argv) / sizeof(argv[0]) - 3;
	int		 i, rc = -1;

	if (unlink(path) != 0 && errno != ENOENT) {
		warn("%s", path);
		return (-1);
	}
	for (i = 0; i < VMB_FETCH_TRIES && !vmb_quit; i++) {
		if (i == 1) {
			argv[resume] = "-C";
			argv[resume + 1] = "-";
		}
		if ((rc = vmb_run(argv, VMB_FETCH_S)) != VMB_CURL_PARTIAL)
			break;
	}
	if (rc != 0) {
		warnx("%s: not fetched", url);
		return (-1);
	}
	return (0);
}

/* path's sha256 the recipe's want (vmi_pin).  0, or -1 said. */
int
vmb_sum_is(const char *path, const char *want)
{
	char	why[VMB_PATH + 2 * SHA256_HEX + 64];

	if (vmi_pin(path, want, why, sizeof(why)) != 0) {
		warnx("%s", why);
		return (-1);
	}
	return (0);
}

/* n bytes of b to path, mode, new.  0, or -1 said. */
int
vmb_put(const char *path, const void *b, size_t n, mode_t mode)
{
	int	fd, rc;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, mode)) < 0) {
		warn("%s", path);
		return (-1);
	}
	rc = write_exact(fd, b, n, NULL);
	if (close(fd) != 0)
		rc = -1;
	if (rc != 0)
		warn("%s", path);
	return (rc);
}

/* A word qemu's options take whole: no comma, no blank, no quote. */
int
vmb_word_ok(const char *s)
{
	return (strpbrk(s, ", \t\n'\"\\") == NULL);
}

/* The work's paths: w/<file>. */
char *
vmb_at(char *b, size_t n, const char *w, const char *file)
{
	(void)snprintf(b, n, "%s/%s", w, file);
	return (b);
}

/*
 * The install: a new qcow2, the kickstart, qemu till it exits.  0 when
 * it exited 0 and the console says VMI_DONE; -1 said.
 */
static int
install(const struct vmi_recipe *r, const char *w, const char *self)
{
	char	disk[VMB_PATH], ks[VMB_PATH], log[VMB_PATH], kern[VMB_PATH];
	char	initrd[VMB_PATH], drive[VMB_PATH + 64], net[VMB_DIR + VMB_PATH + 64];
	char	con[VMB_PATH + 64], app[512], name[64], *buf, *t;
	size_t	len;
	int	rc;

	if ((t = vmi_ks(r, &len)) == NULL) {
		warnx("kickstart: no memory");
		return (-1);
	}
	rc = vmb_put(vmb_at(ks, sizeof(ks), w, "ks.cfg"), t, len, 0644);
	free(t);
	if (rc != 0)
		return (-1);
	vmb_at(disk, sizeof(disk), w, "disk.qcow2");
	{
		const char	*argv[] = { "qemu-img", "create", "-q", "-f",
		    "qcow2", disk, r->size, NULL };

		if (vmb_run(argv, 60) != 0) {
			warnx("%s: not made", disk);
			return (-1);
		}
	}
	vmb_at(log, sizeof(log), w, "console.log");
	(void)snprintf(name, sizeof(name), "swm-image-%s", r->name);
	(void)snprintf(drive, sizeof(drive),
	    "file=%s,if=virtio,format=qcow2", disk);
	(void)snprintf(net, sizeof(net), "user,id=n0,guestfwd=tcp:" VMB_KS_IP
	    ":80-cmd:%s vm image serve %s " VMB_SERVED, self, w);
	(void)snprintf(con, sizeof(con), "file,id=con,path=%s", log);
	(void)snprintf(app, sizeof(app), "inst.ks=http://" VMB_KS_IP
	    "/ks.cfg inst.stage2=http://" VMB_KS_IP "/ inst.text console=hvc0");
	{
		const char	*argv[] = { VMB_QEMU, "-name", name, "-machine",
		    "q35,accel=kvm", "-cpu", "host", "-m", "3G", "-smp", "2",
		    "-nodefaults", "-display", "none", "-no-reboot",
		    "-drive", drive, "-netdev", net, "-device",
		    "virtio-net-pci,netdev=n0", "-chardev", con, "-device",
		    "virtio-serial-pci", "-device", "virtconsole,chardev=con",
		    "-kernel", vmb_at(kern, sizeof(kern), w, "vmlinuz"),
		    "-initrd", vmb_at(initrd, sizeof(initrd), w, "initrd.img"),
		    "-append", app, NULL };

		if ((rc = vmb_run(argv, VMB_INSTALL_S)) != 0) {
			warnx(VMB_QEMU ": %s", rc < 0 ? "stopped" :
			    "failed");
			return (-1);
		}
	}
	/* The console's whole log, read for the kickstart's last word. */
	{
		struct stat	st;
		int		fd;

		if ((fd = open(log, O_RDONLY | O_CLOEXEC)) < 0 ||
		    fstat(fd, &st) != 0 || (buf = malloc((size_t)st.st_size +
		    1)) == NULL || read_exact(fd, buf, (size_t)st.st_size,
		    NULL) != 0) {
			warn("%s", log);
			if (fd >= 0)
				(void)close(fd);
			return (-1);
		}
		(void)close(fd);
		buf[st.st_size] = '\0';
		rc = memmem(buf, (size_t)st.st_size, VMI_DONE,
		    strlen(VMI_DONE)) != NULL ? 0 : -1;
		free(buf);
	}
	if (rc != 0)
		warnx("install: not done; %s", log);
	return (rc);
}

/*
 * The work in w: the CHECKSUM, the kernel, the initrd and stage2
 * (install.img) fetched and checked, then the install.  The child's of
 * vmb_build, the build range's root's when root runs the build.  0, or
 * 1 said.
 */
static int
work(const void *arg, const char *w, const char *self)
{
	const struct vmi_recipe	*r = arg;
	char	p[VMB_PATH], q[VMB_PATH], url[512], sum[VMB_PATH];
	char	hex[SHA256_HEX], why[512];

	vmb_step("Fetching CHECKSUM");
	(void)snprintf(url, sizeof(url), "%s/%s", r->tree, r->checksum);
	vmb_at(q, sizeof(q), w, "gnupg");
	if (vmb_fetch(url, vmb_at(sum, sizeof(sum), w, "CHECKSUM")) != 0 ||
	    mkdir(q, 0700) != 0 ||
	    vmb_put(vmb_at(p, sizeof(p), w, "keyring.gpg"), r->keyring,
	    *r->keyring_len, 0644) != 0)
		return (1);
	if (vmi_signed_sum("gpgv", p, sum, q, r->iso, hex, why,
	    sizeof(why)) != 0) {
		warnx("%s", why);
		return (1);
	}
	if (strcmp(hex, r->iso_sha256) != 0) {
		warnx("CHECKSUM: %s %s, not recipe's %s", r->iso, hex,
		    r->iso_sha256);
		return (1);
	}
	vmb_step("Fetching vmlinuz");
	(void)snprintf(url, sizeof(url), "%s/os/images/pxeboot/vmlinuz",
	    r->tree);
	if (vmb_fetch(url, vmb_at(p, sizeof(p), w, "vmlinuz")) != 0 ||
	    vmb_sum_is(p, r->kernel_sha256) != 0)
		return (1);
	vmb_step("Fetching initrd.img");
	(void)snprintf(url, sizeof(url), "%s/os/images/pxeboot/initrd.img",
	    r->tree);
	if (vmb_fetch(url, vmb_at(p, sizeof(p), w, "initrd.img")) != 0 ||
	    vmb_sum_is(p, r->initrd_sha256) != 0)
		return (1);
	/* anaconda's stage2: guestfwd serves it from w (VMB_SERVED). */
	vmb_step("Fetching install.img");
	(void)snprintf(url, sizeof(url), "%s/os/" VMB_STAGE2, r->tree);
	if (mkdir(vmb_at(q, sizeof(q), w, "images"), 0755) != 0) {
		warn("%s", q);
		return (1);
	}
	if (vmb_fetch(url, vmb_at(p, sizeof(p), w, VMB_STAGE2)) != 0 ||
	    vmb_sum_is(p, r->stage2_sha256) != 0)
		return (1);
	(void)snprintf(why, sizeof(why), "Installing %s", r->name);
	vmb_step(why);
	return (install(r, w, self) != 0);
}

/*
 * file in w (wfd, root's again) taken by its fd, never by its name: a
 * regular file of one link (never another's file, a world-writable one
 * hard linked in), then root's when root builds, then mode, then still
 * of one link (one made while it was the work's is caught after the
 * chown, when no more can be made).  A symlink or a hard link the work
 * left is refused, never followed.  The fd, read-only, into *fdp when
 * fdp is not NULL.  0, 1 when it is not there, or -1 said.
 */
static int
vmb_own(int wfd, const char *file, int root, mode_t mode, int *fdp)
{
	struct stat	sb;
	int		fd, rc = -1;

	if ((fd = openat(wfd, file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		if (errno == ENOENT)
			return (1);
		warn("%s", file);
		return (-1);
	}
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_nlink != 1)
		warnx("%s: not own file", file);
	else if ((root && fchown(fd, 0, 0) != 0) || fchmod(fd, mode) != 0)
		warn("%s", file);
	else if (fstat(fd, &sb) != 0 || sb.st_nlink != 1)
		warnx("%s: not own file", file);
	else
		rc = 0;
	if (rc == 0 && fdp != NULL)
		*fdp = fd;
	else
		(void)close(fd);
	return (rc);
}

/*
 * gate (its fd gfd), root's and 0700, opened to uid alone: an access ACL
 * of --x for uid and nothing for its group or others (0710 its mode: the
 * mask's x).  The work's own w beneath it is out of every other user's
 * reach whatever w's mode, and the work, not gate's owner, cannot change
 * the ACL.  No ACL on its file system: refused.  0, or -1 said.
 */
static int
vmb_gate(int gfd, const char *gate, uid_t uid)
{
	static const struct {
		uint16_t	tag, perm;
	} ent[VMB_GATE_ACL] = {
		{ ACL_USER_OBJ, ACL_READ | ACL_WRITE | ACL_EXECUTE },
		{ ACL_USER, ACL_EXECUTE },
		{ ACL_GROUP_OBJ, 0 },
		{ ACL_MASK, ACL_EXECUTE },
		{ ACL_OTHER, 0 }
	};
	struct {
		struct posix_acl_xattr_header	h;
		struct posix_acl_xattr_entry	e[VMB_GATE_ACL];
	} acl;
	size_t	i;

	acl.h.a_version = htole32(POSIX_ACL_XATTR_VERSION);
	for (i = 0; i < VMB_GATE_ACL; i++) {
		acl.e[i].e_tag = htole16(ent[i].tag);
		acl.e[i].e_perm = htole16(ent[i].perm);
		acl.e[i].e_id = htole32(ent[i].tag == ACL_USER ?
		    (uint32_t)uid : (uint32_t)ACL_UNDEFINED_ID);
	}
	if (fsetxattr(gfd, "system.posix_acl_access", &acl, sizeof(acl),
	    0) != 0) {
		warn("%s: no POSIX ACL", gate);
		return (-1);
	}
	return (0);
}

/*
 * vmb_build's, and vmb_build_root's with take: the work's w/root taken by
 * take(wfd, dir, name, uid, gid) in place of the disk's seal.
 */
static int
vmb_go(const char *name, const char *dir_arg, int steps, int kvm,
    int (*fn)(const void *, const char *, const char *), const void *arg,
    const char *yaml, int (*take)(int, const char *, const char *, uid_t,
    gid_t))
{
	struct sigaction	 sa;
	char			 real[PATH_MAX], dir[VMB_DIR], self[VMB_DIR];
	char			 g[VMB_DIR + 64], w[VMB_DIR + 72];
	char			 p[VMB_PATH], q[VMB_PATH];
	char			 why[128];
	ssize_t			 n;
	pid_t			 pid;
	uid_t			 uid = 0;
	gid_t			 gid = 0, kg = 0;
	int			 root = geteuid() == 0, st, rc = 1;
	int			 wfd = -1, dfd = -1, gfd = -1;

	if (kvm && access("/dev/kvm", F_OK) != 0) {
		warn("KVM needed, and no /dev/kvm (no kvm module, or nested "
		    "virtualization off)");
		return (1);
	}
	if (root && (vm_range(&uid, &gid) != 0 || (kvm && vm_kvm(&kg) != 0)))
		return (1);
	if (vm_mkdir(dir_arg) != 0)
		return (1);
	if (realpath(dir_arg, real) == NULL) {
		warn("%s", dir_arg);
		return (1);
	}
	if (strlcpy(dir, real, sizeof(dir)) >= sizeof(dir)) {
		warnx("%s: too long", real);
		return (1);
	}
	if ((n = readlink("/proc/self/exe", self, sizeof(self))) < 0 ||
	    (size_t)n == sizeof(self)) {
		warnx("/proc/self/exe: unread, or too long");
		return (1);
	}
	self[n] = '\0';
	if (!vmb_word_ok(dir) || !vmb_word_ok(self)) {
		warnx("%s, %s: comma, blank or quote", dir, self);
		return (1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s%s", dir, name, take != NULL ? "" :
	    ".qcow2");
	if (access(p, F_OK) == 0) {
		warnx("%s: there; new version is new name", p);
		return (1);
	}
	/*
	 * w in a gate of root's, 0700, that uid alone passes (vmb_gate):
	 * whatever the work makes in w, setuid or setgid to its ids among
	 * them, no other user reaches it, whatever w's mode.  The ACL and
	 * w's owner set by the gate's fd: in a DIR another user may write, a
	 * name swapped for a link between would hand root's chown or ACL to
	 * that link's target.
	 */
	(void)snprintf(g, sizeof(g), "%s/.%s.XXXXXX", dir, name);
	if (mkdtemp(g) == NULL) {
		warn("%s", g);
		return (1);
	}
	(void)snprintf(w, sizeof(w), "%s/w", g);
	if ((gfd = open(g, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", g);
		goto out;
	}
	if (root && vmb_gate(gfd, g, uid) != 0)
		goto out;
	if (mkdirat(gfd, "w", 0700) != 0 || (wfd = openat(gfd, "w",
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    (root && fchown(wfd, uid, gid) != 0)) {
		warn("%s", w);
		goto out;
	}
	(void)close(wfd);
	wfd = -1;
	(void)close(gfd);
	gfd = -1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = vmb_sig;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);

	/* The steps, the work's and the writing's: one screen. */
	step_begin((size_t)steps);
	(void)fflush(stdout);
	if ((pid = fork()) < 0) {
		warn("fork");
		goto out;
	}
	/*
	 * The work in a session of its own: no controlling tty.  Its last
	 * step's line ended there, its own.
	 */
	if (pid == 0) {
		if (setsid() < 0 || (root && vm_become_range(uid, gid,
		    kvm ? &kg : NULL, w) != 0))
			_exit(1);
		st = fn(arg, w, self);
		step_end(st == 0);
		_exit(st);
	}
	/* A signal to this one alone goes on to the work. */
	if (vmb_reap(pid, NULL, 0, SIGTERM, 0, &st) < 0)
		goto out;
	rc = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
	/*
	 * w back to root before anything in it is touched: the work's
	 * user owned it, and any of its processes (a VM's qemu among them)
	 * could have left a link where the log or the disk should be.
	 */
	if ((wfd = open(w, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (root && (fchown(wfd, 0, 0) != 0 ||
	    fchmod(wfd, 0700) != 0))) {
		warn("%s", w);
		rc = 1;
		goto out;
	}
	/* The console's log beside the image, done or not; root's. */
	(void)snprintf(q, sizeof(q), "%s/%s.log", dir, name);
	if (vmb_own(wfd, "console.log", root, 0444, NULL) == 0 &&
	    renameat(wfd, "console.log", AT_FDCWD, q) != 0)
		warn("%s", q);
	if (rc != 0) {
		warnx("log: %s", q);
		goto out;
	}
	(void)snprintf(why, sizeof(why), "Writing %s%s", name, take != NULL ?
	    "" : ".qcow2");
	vmb_step(why);
	if (take != NULL) {
		rc = take(wfd, dir, name, uid, gid) != 0;
		goto out;
	}
	if (vmb_own(wfd, "disk.qcow2", root, 0600, &dfd) != 0) {
		rc = 1;
		goto out;
	}
	/*
	 * A read lease is refused while anyone has the disk open for
	 * writing or mapped shared, and breaks no writer: a process the
	 * work left behind could otherwise change it after its sum.  Held
	 * until the seal is done.
	 */
	if (fcntl(dfd, F_SETLEASE, F_RDLCK) != 0) {
		warn("disk.qcow2: still open for writing");
		rc = 1;
		goto out;
	}
	rc = vm_image_seal(dir, name, vmb_at(p, sizeof(p), w, "disk.qcow2"),
	    yaml) != 0;
out:
	step_end(rc == 0);
	if (dfd >= 0)
		(void)close(dfd);
	if (wfd >= 0)
		(void)close(wfd);
	if (gfd >= 0)
		(void)close(gfd);
	/* By fd, no link followed: w's directories were the work's. */
	if (remove_beneath(AT_FDCWD, g) != 0)
		warn("%s", g);
	if (rc == 0)
		printf("%s/%s%s\n", dir, name, take != NULL ? "" : ".qcow2");
	return (rc);
}

int
vmb_build(const char *name, const char *dir_arg, int steps, int kvm,
    int (*fn)(const void *, const char *, const char *), const void *arg,
    const char *yaml)
{
	return (vmb_go(name, dir_arg, steps, kvm, fn, arg, yaml, NULL));
}

int
vmb_build_root(const char *name, const char *dir_arg, int steps,
    int (*fn)(const void *, const char *, const char *), const void *arg,
    int (*take)(int, const char *, const char *, uid_t, gid_t))
{
	return (vmb_go(name, dir_arg, steps, 0, fn, arg, NULL, take));
}

/* swmtool vm image build <recipe> [--dir DIR]: argv the recipe, then. */
int
vm_image_build_fedora(int argc, char **argv)
{
	const struct vmi_recipe	*r;
	const char		*dir = VM_IMAGES;
	char			*y;
	int			 rc;

	if (argc < 1 || (r = vmi_recipe(argv[0])) == NULL) {
		warnx("%s: no such recipe", argc < 1 ? "" : argv[0]);
		return (2);
	}
	if (argc == 3 && strcmp(argv[1], "--dir") == 0)
		dir = argv[2];
	else if (argc != 1) {
		fprintf(stderr, "usage: swmtool vm image build %s "
		    "[--dir DIR]\n", r->name);
		return (2);
	}
	if ((y = vmi_yaml(r)) == NULL) {
		warnx("yaml: no memory");
		return (1);
	}
	rc = vmb_build(r->name, dir, VMB_STEPS, 1, work, r, y);
	free(y);
	return (rc);
}

/* guestfwd's: stderr is the guest's socket too. */
int
vm_image_serve(const char *dir, const char *const *paths, int npaths)
{
	int	nul;

	if ((nul = open("/dev/null", O_WRONLY)) >= 0)
		(void)dup2(nul, STDERR_FILENO);
	return (vmi_serve(STDIN_FILENO, STDOUT_FILENO, dir, paths, npaths,
	    VMB_SERVE_MS) < 0);
}
