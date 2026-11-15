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
 *	VM_IMAGES by default.  As root, the work runs as the vm user in a
 *	directory of its own; dir and the image stay root's.
 *   swmtool vm image serve <dir> <path>...
 *	guestfwd's command: one HTTP request on stdin, its answer on
 *	stdout (vmi_serve): a GET of /<path>, dir/<path> streamed.
 *
 * BIOS boot: SeaBIOS, qemu's own; no OVMF on the host.
 */

#include "installer/vm.h"
#include "lib/libcompat/rw.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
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
#define VMB_SERVE_MS	10000			/* a request's time */
#define VMB_FETCH_S	1800			/* a download's */
#define VMB_INSTALL_S	(3 * 3600)		/* the install's */
#define VMB_KILL_S	5			/* SIGTERM to SIGKILL */
#define VMB_STEPS	6
#define VMB_DIR		256			/* dir's, and swmtool's, path */
#define VMB_PATH	512			/* a path in it */

static volatile sig_atomic_t	vmb_quit;

static void
vmb_sig(int sig)
{
	vmb_quit = 1;
}

static void
step(int n, const char *what)
{
	printf("[%d/%d] %s\n", n, VMB_STEPS, what);
	(void)fflush(stdout);
}

/*
 * argv run, its own process group, stdin /dev/null, timeout_s at most
 * (or a signal to this one): then SIGTERM, SIGKILL VMB_KILL_S after.
 * Its exit status, or -1.
 */
static int
run(const char *const argv[], int timeout_s)
{
	time_t	end = time(NULL) + timeout_s, kill_at = 0;
	pid_t	pid, w;
	int	st, nul;

	if ((pid = fork()) < 0) {
		warn("fork");
		return (-1);
	}
	if (pid == 0) {
		(void)setpgid(0, 0);
		if ((nul = open("/dev/null", O_RDONLY)) < 0 ||
		    dup2(nul, STDIN_FILENO) < 0)
			_exit(127);
		execvp(argv[0], (char *const *)argv);
		warn("%s", argv[0]);
		_exit(127);
	}
	for (;;) {
		if ((w = waitpid(pid, &st, WNOHANG)) == pid)
			break;
		if (w < 0 && errno != EINTR) {
			warn("waitpid");
			return (-1);
		}
		if (kill_at == 0 && (vmb_quit || time(NULL) >= end)) {
			warnx("%s: %s", argv[0], vmb_quit ? "stopped" :
			    "timed out");
			(void)kill(pid, SIGTERM);
			kill_at = time(NULL) + VMB_KILL_S;
		} else if (kill_at != 0 && time(NULL) >= kill_at)
			(void)kill(pid, SIGKILL);
		(void)usleep(200000);
	}
	if (kill_at != 0)
		return (-1);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* url into path, by curl over HTTPS alone.  0, or -1 said. */
static int
fetch(const char *url, const char *path)
{
	const char	*argv[] = { "curl", "-fsSL", "--proto", "=https",
	    "--tlsv1.2", "--retry", "3", "-o", path, url,
	    NULL };

	if (run(argv, VMB_FETCH_S) != 0) {
		warnx("%s: not fetched", url);
		return (-1);
	}
	return (0);
}

/* path's sha256 the recipe's want (vmi_pin).  0, or -1 said. */
static int
sum_is(const char *path, const char *want)
{
	char	why[VMB_PATH + 2 * SHA256_HEX + 64];

	if (vmi_pin(path, want, why, sizeof(why)) != 0) {
		warnx("%s", why);
		return (-1);
	}
	return (0);
}

/* n bytes of b to path, mode, new.  0, or -1 said. */
static int
put(const char *path, const void *b, size_t n, mode_t mode)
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

static int
rm_one(const char *path, const struct stat *st, int flag, struct FTW *f)
{
	if ((flag == FTW_DP ? rmdir(path) : unlink(path)) != 0)
		warn("%s", path);
	return (0);
}

/* A word qemu's options take whole: no comma, no blank, no quote. */
static int
word_ok(const char *s)
{
	return (strpbrk(s, ", \t\n'\"\\") == NULL);
}

/* The work's paths: w/<file>. */
static char *
at(char *b, size_t n, const char *w, const char *file)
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
	rc = put(at(ks, sizeof(ks), w, "ks.cfg"), t, len, 0644);
	free(t);
	if (rc != 0)
		return (-1);
	at(disk, sizeof(disk), w, "disk.qcow2");
	{
		const char	*argv[] = { "qemu-img", "create", "-q", "-f",
		    "qcow2", disk, r->size, NULL };

		if (run(argv, 60) != 0) {
			warnx("%s: not made", disk);
			return (-1);
		}
	}
	at(log, sizeof(log), w, "console.log");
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
		    "-kernel", at(kern, sizeof(kern), w, "vmlinuz"),
		    "-initrd", at(initrd, sizeof(initrd), w, "initrd.img"),
		    "-append", app, NULL };

		if ((rc = run(argv, VMB_INSTALL_S)) != 0) {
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
 * build, the vm user's when root runs the build.  0, or 1 said.
 */
static int
work(const struct vmi_recipe *r, const char *w, const char *self)
{
	char	p[VMB_PATH], q[VMB_PATH], url[512], sum[VMB_PATH];
	char	hex[SHA256_HEX], why[512];

	step(1, "Fetching CHECKSUM");
	(void)snprintf(url, sizeof(url), "%s/%s", r->tree, r->checksum);
	at(q, sizeof(q), w, "gnupg");
	if (fetch(url, at(sum, sizeof(sum), w, "CHECKSUM")) != 0 ||
	    mkdir(q, 0700) != 0 ||
	    put(at(p, sizeof(p), w, "keyring.gpg"), r->keyring,
	    *r->keyring_len, 0644) != 0)
		return (1);
	if (vmi_signed_sum("gpgv", p, sum, q, r->iso, hex, why,
	    sizeof(why)) != 0) {
		warnx("%s", why);
		return (1);
	}
	if (strcmp(hex, r->iso_sha256) != 0) {
		warnx("CHECKSUM: %s %s, not the recipe's %s", r->iso, hex,
		    r->iso_sha256);
		return (1);
	}
	step(2, "Fetching vmlinuz");
	(void)snprintf(url, sizeof(url), "%s/os/images/pxeboot/vmlinuz",
	    r->tree);
	if (fetch(url, at(p, sizeof(p), w, "vmlinuz")) != 0 ||
	    sum_is(p, r->kernel_sha256) != 0)
		return (1);
	step(3, "Fetching initrd.img");
	(void)snprintf(url, sizeof(url), "%s/os/images/pxeboot/initrd.img",
	    r->tree);
	if (fetch(url, at(p, sizeof(p), w, "initrd.img")) != 0 ||
	    sum_is(p, r->initrd_sha256) != 0)
		return (1);
	/* anaconda's stage2: guestfwd serves it from w (VMB_SERVED). */
	step(4, "Fetching install.img");
	(void)snprintf(url, sizeof(url), "%s/os/" VMB_STAGE2, r->tree);
	if (mkdir(at(q, sizeof(q), w, "images"), 0755) != 0) {
		warn("%s", q);
		return (1);
	}
	if (fetch(url, at(p, sizeof(p), w, VMB_STAGE2)) != 0 ||
	    sum_is(p, r->stage2_sha256) != 0)
		return (1);
	(void)snprintf(why, sizeof(why), "Installing %s", r->name);
	step(5, why);
	return (install(r, w, self) != 0);
}

/*
 * The build: work in dir's .<name>.XXXXXX by a child, the vm user's when
 * root runs it (dir stays root's; the work dir alone is the vm user's),
 * then the console's log beside the image and, the install done,
 * vm_image_seal: the disk root's when root runs the build.
 */
static int
build(const struct vmi_recipe *r, const char *dir_arg)
{
	struct sigaction	 sa;
	char			 real[PATH_MAX], dir[VMB_DIR], self[VMB_DIR];
	char			 w[VMB_DIR + 64], p[VMB_PATH], q[VMB_PATH];
	char			 why[128], *y;
	ssize_t			 n;
	pid_t			 pid;
	uid_t			 uid = 0;
	gid_t			 gid = 0;
	int			 root = geteuid() == 0, st, sent = 0, rc = 1;

	if (root && vm_user(&uid, &gid) != 0)
		return (1);
	if (mkdir(dir_arg, 0755) != 0 && errno != EEXIST) {
		warn("%s", dir_arg);
		return (1);
	}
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
	if (!word_ok(dir) || !word_ok(self)) {
		warnx("%s, %s: a comma, blank or quote", dir, self);
		return (1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s.qcow2", dir, r->name);
	if (access(p, F_OK) == 0) {
		warnx("%s: there; a new version is a new name", p);
		return (1);
	}
	(void)snprintf(w, sizeof(w), "%s/.%s.XXXXXX", dir, r->name);
	if (mkdtemp(w) == NULL) {
		warn("%s", w);
		return (1);
	}
	if (root && chown(w, uid, gid) != 0) {
		warn("%s", w);
		goto out;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = vmb_sig;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);

	(void)fflush(stdout);
	if ((pid = fork()) < 0) {
		warn("fork");
		goto out;
	}
	if (pid == 0) {
		if (root && vm_become(uid, gid) != 0)
			_exit(1);
		_exit(work(r, w, self));
	}
	/* A signal to this one alone goes on to the work. */
	while (waitpid(pid, &st, 0) < 0) {
		if (errno != EINTR) {
			warn("waitpid");
			goto out;
		}
		if (vmb_quit && !sent) {
			(void)kill(pid, SIGTERM);
			sent = 1;
		}
	}
	rc = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
	/* The console's log beside the image, done or not; root's. */
	(void)snprintf(q, sizeof(q), "%s/%s.log", dir, r->name);
	if (access(at(p, sizeof(p), w, "console.log"), F_OK) == 0 &&
	    (rename(p, q) != 0 || (root && lchown(q, 0, 0) != 0) ||
	    chmod(q, 0444) != 0))
		warn("%s", q);
	if (rc != 0) {
		warnx("log: %s", q);
		goto out;
	}
	(void)snprintf(why, sizeof(why), "Writing %s.qcow2", r->name);
	step(6, why);
	at(p, sizeof(p), w, "disk.qcow2");
	if (root && lchown(p, 0, 0) != 0) {
		warn("%s", p);
		rc = 1;
		goto out;
	}
	if ((y = vmi_yaml(r)) == NULL) {
		warnx("yaml: no memory");
		rc = 1;
		goto out;
	}
	rc = vm_image_seal(dir, r->name, p, y) != 0;
	free(y);
out:
	(void)nftw(w, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	if (rc == 0)
		printf("%s/%s.qcow2\n", dir, r->name);
	return (rc);
}

/* swmtool vm image build <recipe> [--dir DIR]: argv the recipe, then. */
int
vm_image_build_fedora(int argc, char **argv)
{
	const struct vmi_recipe	*r;
	const char		*dir = VM_IMAGES;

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
	return (build(r, dir));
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
