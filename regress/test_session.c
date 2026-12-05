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
 * test_session — unit and integration tests for session isolation.
 *
 * Validation tests run unprivileged.
 * Launch tests require CAP_SYS_ADMIN and are skipped without it.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "lib/libsession/session.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/privsep.h"
#include "regress/fail_on.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/mon_gfx.h"
#include "lib/libsession/sysfs.h"
#include "lib/libdigest/sha256.h"
#include "vmm/vmm_exit.h"
#include "vmm/vgpu_wire.h"
#include "vmm/vmm.h"			/* VGPU_HV_SIZE */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/xattr.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <poll.h>
#include <sched.h>
#include <sys/sysmacros.h>
#include <sys/mount.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <linux/capability.h>
#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/unix_diag.h>
#include <net/if.h>
#include <netinet/in.h>
#include "lib/libcompat/strl.h"

/*
 * A getgrgid interposer, so the "names a real group" refusals
 * (session_uid_ok and the share_gid gate) are deterministic instead of
 * gated on whatever groups the build box happens to have.  The link
 * resolves libsession's getgrgid to this: it names one group, at
 * TEST_REAL_GID; every other gid returns NULL, so the rest of the
 * validation behaves exactly as against a clean host.
 */
#define TEST_REAL_GID	500999U
/* The interposer's SESSION_SHARE_HOST_GROUP. */
#define TEST_SHARE_GID	500998U
/*
 * Two accounts, user and group, by session_uid_ok's exception: a
 * session's own, as an install makes it (SESSION_ACCOUNT_GECOS), and a
 * directory's user who merely shares a session's name.
 */
#define TEST_OWN_UID	500997U
#define TEST_LDAP_UID	500996U
struct group *
getgrgid(gid_t gid)
{
	static struct group	g;
	static char		nm[] = "swm-test-grp";
	static char		sh[] = SESSION_SHARE_HOST_GROUP;
	static char		own[] = "swm-test-own";
	static char		ldap[] = "swm-test-ldap";

	if (gid == (gid_t)TEST_SHARE_GID) {
		g.gr_name = g.gr_passwd = sh;
		g.gr_gid = gid;
		g.gr_mem = NULL;
		return (&g);
	}
	if (gid == (gid_t)TEST_OWN_UID || gid == (gid_t)TEST_LDAP_UID) {
		g.gr_name = g.gr_passwd = gid == (gid_t)TEST_OWN_UID ?
		    own : ldap;
		g.gr_gid = gid;
		g.gr_mem = NULL;
		return (&g);
	}
	if (gid != (gid_t)TEST_REAL_GID)
		return (NULL);
	g.gr_name = nm;
	g.gr_passwd = nm;
	g.gr_gid = gid;
	g.gr_mem = NULL;
	return (&g);
}

/* getpwuid at the two test accounts; every other uid the real one. */
struct passwd *
getpwuid(uid_t uid)
{
	static struct passwd	 p;
	static char		 own[] = "swm-test-own";
	static char		 ldap[] = "swm-test-ldap";
	static char		 mark[] = SESSION_ACCOUNT_GECOS;
	static char		 who[] = "A User", x[] = "x", home[] = "/";
	static char		 sh[] = "/sbin/nologin";
	static struct passwd	*(*real)(uid_t);

	if (uid == (uid_t)TEST_OWN_UID || uid == (uid_t)TEST_LDAP_UID) {
		p.pw_name = uid == (uid_t)TEST_OWN_UID ? own : ldap;
		p.pw_gecos = uid == (uid_t)TEST_OWN_UID ? mark : who;
		p.pw_passwd = x;
		p.pw_uid = uid;
		p.pw_gid = (gid_t)uid;
		p.pw_dir = home;
		p.pw_shell = sh;
		return (&p);
	}
	if (real == NULL && (real = (struct passwd *(*)(uid_t))dlsym(
	    RTLD_NEXT, "getpwuid")) == NULL)
		return (NULL);
	return (real(uid));
}

static int	tests_run;
static int	tests_passed;
static int	tests_skipped;

#define TEST(name)							\
	do {								\
		printf("  %-50s ", #name);				\
		tests_run++;						\
	} while (0)

#define PASS()								\
	do {								\
		tests_passed++;						\
		printf("PASS\n");					\
		return;							\
	} while (0)

#define FAIL(msg)							\
	do {								\
		printf("FAIL: %s\n", msg);				\
		return;							\
	} while (0)

#define SKIP(msg)							\
	do {								\
		tests_skipped++;					\
		tests_run--;						\
		printf("SKIP: %s\n", msg);				\
		return;							\
	} while (0)

#define ASSERT(cond, msg)						\
	do {								\
		if (!(cond))						\
			FAIL(msg);					\
	} while (0)

/* Helper: fill a valid default config. */
static void
default_config(struct session_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = "test";
	cfg->rootfs = SESSION_ROOTS_ROOT "/test";
	cfg->socket_path = "/tmp/scrotwm-test.sock";
	cfg->daemon_path = "/bin/true";
	cfg->gpu = 0;
	cfg->net = SESSION_NET_NONE;
	cfg->reach = SESSION_REACH_GUEST;	/* a nat or switch path's */
	cfg->nmounts = 0;
	cfg->session_uid = SESSION_UID_FLOOR;	/* a valid, said identity */
	/* No mounts — memset zeroed the array. */
}

/* --- Validation tests (unprivileged) --- */

/*
 * A world's home: /home/<name> and nothing else, whatever HOME the
 * (compositor's) environment says; only for a container rooted on an image;
 * never the root image itself.
 */
static void
test_validate_home(void)
{
	struct session_config	cfg;
	char			errbuf[256], hdir[SESSION_PATH_MAX];

	TEST(validate_home);
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.name = "ab";
	cfg.rootfs = NULL;
	cfg.image = "/swmdata/images/ab.a";
	cfg.home = "/swmdata/images/ab.home";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	/* The one image rule: SESSION_IMAGE_ROOT "/" and a label. */
	{
		static const char *const bad[] = { "/etc/shadow",
		    "/swmdata/images", "/swmdata/images/", "/swmdata/images//a",
		    "/swmdata/images/./a", "/swmdata/images/../x",
		    "/swmdata/images/a b", "swmdata/images/a",
		    "/swmdata/imagesx/a", "/swmdata/imagesXa" };
		size_t	b;

		for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
			cfg.image = bad[b];
			ASSERT(session_config_validate(&cfg, errbuf,
			    sizeof(errbuf)) == -1 &&
			    strstr(errbuf, "session_image must be") != NULL,
			    "validate: an image off the rule is refused");
		}
		cfg.image = "/swmdata/images/world/ab.a";
		cfg.home = "/swmdata/images/world/ab.home";
		ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) ==
		    0, "validate: an image label with a directory is taken");
		cfg.image = "/swmdata/images/ab.a";
		cfg.home = "/tmp/ab.home";
		ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) ==
		    -1 && strstr(errbuf, "session_home must be") != NULL,
		    "validate: a home off the rule is refused");
		cfg.home = "/swmdata/images/ab.home";
	}
	cfg.envp[0] = "HOME=/home/ab";
	cfg.nenvp = 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "validate: HOME=/home/<name> with a home is fine");
	cfg.envp[0] = "HOME=/etc";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "HOME=/home/ab") != NULL,
	    "validate: a foreign HOME with a home is refused");
	ASSERT(session_home_path(&cfg, hdir, sizeof(hdir)) == 0 &&
	    strcmp(hdir, "/home/ab") == 0,
	    "home path: /home/<name>, never the environment's HOME");
	cfg.nenvp = 0;
	cfg.home = cfg.image;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "validate: a home that is the root image is refused");
	cfg.home = "/swmdata/images/ab.home";
	cfg.image = NULL;
	cfg.rootfs = SESSION_ROOTS_ROOT "/test";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "validate: a home without a root image is refused");
	cfg.image = "/swmdata/images/ab.a";
	cfg.rootfs = NULL;
	cfg.kind = SESSION_KIND_VM;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "validate: a VM with a home is refused (its home is its image)");
	PASS();
}

/* --- A VM's files: the paths as named, the opens as made --- */

/* Count our open descriptors: a failed open must leave none behind. */
static int
open_fds(void)
{
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	d = opendir("/proc/self/fd");
	if (d == NULL)
		return (-1);
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	closedir(d);
	return (n - 1);		/* the directory's own */
}

static void
test_validate_vm_paths(void)
{
	static const struct {
		int		 kind;
		const char	*kernel, *initrd, *disk;
		const char	*want;		/* NULL: valid */
		const char	*what;
	} cases[] = {
		{ SESSION_KIND_VM, "/boot/vmlinuz", "/var/rd.cpio", "/vm.img",
		    NULL, "a vm with three absolute paths is valid" },
		{ SESSION_KIND_VM, NULL, NULL, NULL,
		    NULL, "a vm naming no files is valid" },
		{ SESSION_KIND_DAEMON, "/boot/vmlinuz", NULL, NULL,
		    "only a vm session", "a daemon naming a kernel is refused" },
		{ SESSION_KIND_DAEMON, NULL, NULL, "/vm.img",
		    "only a vm session", "a daemon naming a disk is refused" },
		{ SESSION_KIND_VM, NULL, "/var/rd.cpio", NULL,
		    "needs a kernel", "an initramfs without a kernel is refused" },
		{ SESSION_KIND_VM, "boot/vmlinuz", NULL, NULL,
		    "must be absolute", "a relative kernel path is refused" },
		{ SESSION_KIND_VM, "/boot/vmlinuz", NULL, "vm.img",
		    "must be absolute", "a relative disk path is refused" },
		{ SESSION_KIND_VM, "/boot/vm\nlinuz", NULL, NULL,
		    "control characters",
		    "a kernel path with a line break is refused" },
		{ SESSION_KIND_VM, NULL, NULL, "/vm\x7f.img",
		    "control characters", "a disk path with DEL is refused" },
	};
	struct session_config	cfg;
	char			errbuf[256], longpath[SESSION_PATH_MAX + 8];
	size_t			i;
	int			rv;

	tests_run++;
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		default_config(&cfg);
		cfg.rootfs = "/";
		cfg.kind = cases[i].kind;
		cfg.kernel_path = cases[i].kernel;
		cfg.initrd_path = cases[i].initrd;
		cfg.disk_path = cases[i].disk;
		errbuf[0] = '\0';
		rv = session_config_validate(&cfg, errbuf, sizeof(errbuf));
		if (cases[i].want == NULL) {
			if (rv != 0) {
				printf("  %s: %s\n", cases[i].what, errbuf);
				FAIL(cases[i].what);
			}
		} else if (rv != -1 || strstr(errbuf, cases[i].want) == NULL) {
			printf("  %s: rv %d, \"%s\"\n", cases[i].what, rv, errbuf);
			FAIL(cases[i].what);
		}
	}
	/* Bounded: a path of SESSION_PATH_MAX is one byte too many. */
	memset(longpath, 'a', sizeof(longpath) - 1);
	longpath[0] = '/';
	longpath[SESSION_PATH_MAX] = '\0';
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = longpath;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "too long") != NULL,
	    "a kernel path of SESSION_PATH_MAX is refused");
	tests_passed++;
	printf("PASS: validate: a vm's paths as named\n");
}

static void
test_vm_files_open(void)
{
	struct session_config	cfg;
	char			dir[] = "/tmp/vmfiles-XXXXXX";
	char			kernel[PATH_MAX], disk[PATH_MAX], fifo[PATH_MAX];
	char			big[PATH_MAX], errbuf[256], hex[SHA256_HEX];
	static const char	bytes[] = "not a kernel, but 30 bytes\n\n\n";
	int			fd, before;

	tests_run++;
	/* The opener hands every VM /dev/kvm (vm_files_kvm tests that). */
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		SKIP("vm files: no /dev/kvm to open");
	if (mkdtemp(dir) == NULL) {
		printf("  mkdtemp: %s\n", strerror(errno));
		FAIL("vm files: mkdtemp");
	}
	snprintf(kernel, sizeof(kernel), "%s/kernel", dir);
	snprintf(disk, sizeof(disk), "%s/disk", dir);
	snprintf(fifo, sizeof(fifo), "%s/fifo", dir);
	snprintf(big, sizeof(big), "%s/big", dir);
	fd = open(kernel, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, bytes, sizeof(bytes) - 1) !=
	    (ssize_t)(sizeof(bytes) - 1) || close(fd) != 0)
		FAIL("vm files: cannot write the kernel file");
	fd = open(disk, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, 4096) != 0 || close(fd) != 0)
		FAIL("vm files: cannot make the disk file");
	if (mkfifo(fifo, 0644) != 0)
		FAIL("vm files: mkfifo");
	fd = open(big, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, (off_t)SESSION_VM_FILE_MAX + 1) != 0 ||
	    close(fd) != 0)
		FAIL("vm files: cannot make the sparse file");
	sha256_hex(bytes, sizeof(bytes) - 1, hex);

	/* The good case: both open, the kernel hashed, the offset at 0. */
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = kernel;
	cfg.disk_path = disk;
	before = open_fds();
	errbuf[0] = '\0';
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	ASSERT(cfg.kernel_fd > 2 && cfg.disk_fd > 2 && cfg.initrd_fd == 0,
	    "vm files: the kernel and disk are open, no initramfs");
	ASSERT(strcmp(cfg.kernel_hash, hex) == 0,
	    "vm files: the kernel's digest is sha256 of its bytes");
	ASSERT(lseek(cfg.kernel_fd, 0, SEEK_CUR) == 0,
	    "vm files: the kernel is hashed by pread, its offset stays 0");
	ASSERT((fcntl(cfg.kernel_fd, F_GETFD) & FD_CLOEXEC) != 0 &&
	    (fcntl(cfg.kernel_fd, F_GETFL) & O_NONBLOCK) == 0,
	    "vm files: close-on-exec, and plain once checked");
	ASSERT((fcntl(cfg.disk_fd, F_GETFL) & O_ACCMODE) == O_RDWR &&
	    (fcntl(cfg.disk_fd, F_GETFL) & O_DSYNC) != 0,
	    "vm files: the disk is open read-write, write-through");
	session_vm_files_close(&cfg);
	ASSERT(cfg.kernel_fd == 0 && cfg.disk_fd == 0 && open_fds() == before,
	    "vm files: close leaves nothing open");

	/* Every refusal, and nothing left open after each. */
	cfg.kernel_path = fifo;
	cfg.disk_path = NULL;
	alarm(10);	/* a fifo with no writer must not be waited on */
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not a regular file") != NULL && open_fds() == before,
	    "vm files: a fifo is refused at once, not waited on");
	alarm(0);
	cfg.kernel_path = dir;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not a regular file") != NULL && open_fds() == before,
	    "vm files: a directory is refused");
	cfg.kernel_path = "/nonexistent/kernel";
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "No such file") != NULL && open_fds() == before,
	    "vm files: a missing kernel is refused with the reason");
	cfg.kernel_path = big;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "more than") != NULL &&
	    open_fds() == before,
	    "vm files: a kernel larger than the file cap is refused before "
	    "it is read");
	cfg.kernel_path = kernel;
	cfg.disk_path = "/nonexistent/disk";
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    open_fds() == before,
	    "vm files: a missing disk closes the kernel already opened");
	cfg.kernel_path = NULL;
	cfg.disk_path = NULL;
	cfg.initrd_path = kernel;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "needs a kernel") != NULL,
	    "vm files: an initramfs without a kernel is refused by the opener");
	cfg.initrd_path = NULL;
	cfg.kernel_path = kernel;
	cfg.kind = SESSION_KIND_DAEMON;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "only a vm session") != NULL && open_fds() == before,
	    "vm files: the opener refuses a daemon's kernel, as the validator "
	    "does");
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = "kernel";
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "must be absolute") != NULL,
	    "vm files: the opener refuses a relative path, as the validator "
	    "does");

	unlink(kernel);
	unlink(disk);
	unlink(fifo);
	unlink(big);
	rmdir(dir);
	tests_passed++;
	printf("PASS: vm files: the opens as made\n");
}

/*
 * The signed blob: resolution (shared with the standalone VMM) and the
 * launcher opening it when the config names no explicit kernel.  The
 * real chain is tested by test_kernel.sh; here we prove the
 * C around it: the index
 * is parsed, a verifier that says no is refused, and the launcher opens
 * the named blob and records the index's digest.
 */
static int
write_file(const char *path, const char *data, mode_t mode)
{
	int	fd, ok;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0)
		return (-1);
	ok = write(fd, data, strlen(data)) == (ssize_t)strlen(data);
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* Copy a file byte for byte; 0 on success, -1 otherwise. */
static int
copy_file(const char *src, const char *dst)
{
	char	buf[8192];
	ssize_t	n;
	int	in, out, ok = 1;

	in = open(src, O_RDONLY);
	if (in < 0)
		return (-1);
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		(void)close(in);
		return (-1);
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, (size_t)n) != n) {
			ok = 0;
			break;
		}
	}
	if (n < 0)
		ok = 0;
	(void)close(in);
	return (close(out) == 0 && ok ? 0 : -1);
}

/*
 * The repo root: three components up from the test binary,
 * build/regress/test_session.  -1 if it cannot be determined.
 */
static int
repo_root(char *out, size_t len)
{
	char	exe[PATH_MAX];
	char	*p;
	ssize_t	n;
	int	i;

	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0 || (size_t)n >= sizeof(exe))
		return (-1);
	exe[n] = '\0';
	for (i = 0; i < 3; i++) {
		if ((p = strrchr(exe, '/')) == NULL)
			return (-1);
		*p = '\0';
	}
	if (strlcpy(out, exe, len) >= len)
		return (-1);
	return (0);
}

/* 1 if the index at path lists flavor (a "<flavor> " line), else 0. */
static int
index_has(const char *path, const char *flavor)
{
	FILE	*fp;
	char	 line[512];
	size_t	 fl = strlen(flavor);
	int	 found = 0;

	if ((fp = fopen(path, "r")) == NULL)
		return (0);
	while (!found && fgets(line, sizeof(line), fp) != NULL)
		found = strncmp(line, flavor, fl) == 0 && line[fl] == ' ';
	(void)fclose(fp);
	return (found);
}

/* Sign tree's index with its own key (signify -S), as make kernel does. */
static int
nctx_sign(const char *tree)
{
	char	cmd[3 * PATH_MAX];

	(void)snprintf(cmd, sizeof(cmd), "signify -S -s "
	    "%s/kernel/keys/kernel.sec -m %s/build/kernel/index -x "
	    "%s/build/kernel/index.sig", tree, tree, tree);
	return (system(cmd) == 0 ? 0 : -1);
}

/* The overlay's index line in tree, its digest dg, and the index signed. */
static int
nctx_index(const char *tree, const char *dg, int with)
{
	char	p[PATH_MAX], text[512];

	(void)snprintf(text, sizeof(text), "guest-std 7.3 %064d "
	    "Image-guest-std-7.3\n%s%s%s", 0, with ? "nctx-mesa 26.2.3 " : "",
	    with ? dg : "", with ? " nctx-mesa-26.2.3.cpio.zst\n" : "");
	(void)snprintf(p, sizeof(p), "%s/build/kernel/index", tree);
	return (write_file(p, text, 0644) != 0 ? -1 : nctx_sign(tree));
}

/*
 * session_nctx_open on a tree of the test's own: a signify key made
 * here, so it needs no make kernel.  The overlay given only to a VM on
 * the tree's guest-std whose signed index names it and whose file holds
 * to the line's digest within NCTX_MESA_MAX; every other case none, with
 * a line, and nothing left open.
 */
static void
test_nctx_open(void)
{
	struct session_config	cfg;
	char			tree[] = "/tmp/nctx-XXXXXX", p[PATH_MAX];
	char			cmd[2 * PATH_MAX + 64], line[512];
	char			dg[SESSION_HASH_MAX];
	FILE			*fp;
	int			before, fd;

	tests_run++;
	if (system("command -v signify >/dev/null 2>&1") != 0)
		SKIP("nctx: no signify");
	if (mkdtemp(tree) == NULL)
		FAIL("nctx: mkdtemp");
	(void)snprintf(cmd, sizeof(cmd), "mkdir -p %s/kernel/keys "
	    "%s/build/kernel && signify -G -n -p %s/kernel/keys/kernel.pub "
	    "-s %s/kernel/keys/kernel.sec", tree, tree, tree, tree);
	if (system(cmd) != 0)
		FAIL("nctx: the tree's key");
	(void)snprintf(p, sizeof(p), "%s/build/kernel/nctx-mesa-26.2.3."
	    "cpio.zst", tree);
	if (write_file(p, "an overlay\n", 0644) != 0)
		FAIL("nctx: the overlay");
	fd = open(p, O_RDONLY);
	ASSERT(fd >= 0, "nctx: open the overlay");
	(void)close(fd);
	/* Its digest, as the launcher reads it. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = NULL;
	cfg.kernel_fd = 7;
	cfg.initrd_fd = 0;
	if (nctx_index(tree, "0000000000000000000000000000000000000000000000"
	    "000000000000000000", 1) != 0)
		FAIL("nctx: an index");
	before = open_fds();
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "not the digest the signed index names") != NULL &&
	    cfg.initrd_fd == 0 && open_fds() == before,
	    "nctx: a file off the index's digest: none, said, nothing open");
	(void)snprintf(cmd, sizeof(cmd), "sha256sum %s | cut -c1-64 > "
	    "%s/dg", p, tree);
	if (system(cmd) != 0)
		FAIL("nctx: sha256sum");
	(void)snprintf(cmd, sizeof(cmd), "%s/dg", tree);
	if ((fp = fopen(cmd, "r")) == NULL ||
	    fgets(dg, sizeof(dg), fp) == NULL)
		FAIL("nctx: read the digest");
	(void)fclose(fp);
	dg[strcspn(dg, "\n")] = '\0';

	/* The line and the file agree: given, its digest the index's. */
	if (nctx_index(tree, dg, 1) != 0)
		FAIL("nctx: the index");
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 1 &&
	    cfg.initrd_fd > 2 && strcmp(cfg.initrd_hash, dg) == 0 &&
	    line[0] == '\0', "nctx: the signed line and its file: given");
	(void)close(cfg.initrd_fd);
	cfg.initrd_fd = 0;

	/* A VM on its own kernel, or with an initramfs: not asked. */
	cfg.kernel_path = "/boot/vmlinuz";
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    line[0] == '\0' && cfg.initrd_fd == 0,
	    "nctx: a config's own kernel: none, nothing said");
	cfg.kernel_path = NULL;
	cfg.net = SESSION_NET_TRUNK;
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    line[0] == '\0', "nctx: the net VM: none");
	cfg.net = SESSION_NET_NONE;

	/* A bad signature: none, said. */
	(void)snprintf(cmd, sizeof(cmd), "%s/build/kernel/index", tree);
	if (write_file(cmd, "guest-std 7.3 x y\n", 0644) != 0)
		FAIL("nctx: tamper");
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "refusing to boot") != NULL && cfg.initrd_fd == 0,
	    "nctx: an index off its signature: none, said");

	/* No nctx-mesa line: none, said. */
	if (nctx_index(tree, dg, 0) != 0)
		FAIL("nctx: an index with no line");
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "not in the verified index") != NULL,
	    "nctx: no nctx-mesa line: none, said");

	/* The file missing: none, said. */
	if (nctx_index(tree, dg, 1) != 0 || unlink(p) != 0)
		FAIL("nctx: remove the overlay");
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "No such file") != NULL && cfg.initrd_fd == 0,
	    "nctx: the overlay missing: none, said");

	/* Past NCTX_MESA_MAX: refused by its size, before a byte is read. */
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ASSERT(fd >= 0 && ftruncate(fd, (off_t)NCTX_MESA_MAX + 1) == 0,
	    "nctx: a sparse overlay past the bound");
	(void)close(fd);
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "more than") != NULL && cfg.initrd_fd == 0,
	    "nctx: an overlay past NCTX_MESA_MAX: none, said");

	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", tree);
	(void)system(cmd);
	PASS();
}

/*
 * session_gpufw_open, as session_nctx_open's cases: the GSP firmware
 * given only to a VM with a whole GPU (vfio_group) on the tree's
 * guest-std, whose signed index names it on its gpu-fw line and whose
 * file holds to that digest within GPU_FW_MAX.  Such a VM never gets the
 * overlay, nor any other VM the firmware.
 */
static void
test_gpufw_open(void)
{
	struct session_config	cfg;
	char			tree[] = "/tmp/gpufw-XXXXXX", p[PATH_MAX];
	char			cmd[2 * PATH_MAX + 64], line[512];
	char			dg[SESSION_HASH_MAX];
	char			text[512];
	FILE			*fp;
	int			before, fd;

	tests_run++;
	if (system("command -v signify >/dev/null 2>&1") != 0)
		SKIP("gpufw: no signify");
	if (mkdtemp(tree) == NULL)
		FAIL("gpufw: mkdtemp");
	(void)snprintf(cmd, sizeof(cmd), "mkdir -p %s/kernel/keys "
	    "%s/build/kernel && signify -G -n -p %s/kernel/keys/kernel.pub "
	    "-s %s/kernel/keys/kernel.sec", tree, tree, tree, tree);
	if (system(cmd) != 0)
		FAIL("gpufw: the tree's key");
	(void)snprintf(p, sizeof(p), "%s/build/kernel/gpu-fw-595.112.07."
	    "cpio.zst", tree);
	if (write_file(p, "firmware\n", 0644) != 0)
		FAIL("gpufw: the archive");
	(void)snprintf(cmd, sizeof(cmd), "sha256sum %s | cut -c1-64 > "
	    "%s/dg", p, tree);
	if (system(cmd) != 0)
		FAIL("gpufw: sha256sum");
	(void)snprintf(cmd, sizeof(cmd), "%s/dg", tree);
	if ((fp = fopen(cmd, "r")) == NULL ||
	    fgets(dg, sizeof(dg), fp) == NULL)
		FAIL("gpufw: read the digest");
	(void)fclose(fp);
	dg[strcspn(dg, "\n")] = '\0';
	(void)snprintf(text, sizeof(text), "guest-std 7.3 %064d "
	    "Image-guest-std-7.3\ngpu-fw-ga10x 595.112.07 %s "
	    "gpu-fw-595.112.07.cpio.zst\n", 0, dg);
	(void)snprintf(cmd, sizeof(cmd), "%s/build/kernel/index", tree);
	if (write_file(cmd, text, 0644) != 0 || nctx_sign(tree) != 0)
		FAIL("gpufw: the index");

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = NULL;
	cfg.kernel_fd = 7;
	cfg.initrd_fd = 0;
	before = open_fds();

	/* No whole GPU: neither asked, nothing said. */
	ASSERT(session_gpufw_open(tree, &cfg, "ga10x", line, sizeof(line)) == 0 &&
	    line[0] == '\0' && cfg.initrd_fd == 0,
	    "gpufw: no whole GPU: none, nothing said");

	/* A whole GPU: the firmware given, the overlay never. */
	cfg.vfio_group[0] = 17;
	ASSERT(session_nctx_open(tree, &cfg, line, sizeof(line)) == 0 &&
	    line[0] == '\0' && cfg.initrd_fd == 0,
	    "gpufw: a whole GPU is never given the overlay");
	ASSERT(session_gpufw_open(tree, &cfg, "ga10x", line, sizeof(line)) == 1 &&
	    cfg.initrd_fd > 2 && strcmp(cfg.initrd_hash, dg) == 0 &&
	    line[0] == '\0', "gpufw: a whole GPU: the signed firmware given");
	(void)close(cfg.initrd_fd);
	cfg.initrd_fd = 0;
	/* The card's family names the archive: none named, another family. */
	ASSERT(session_gpufw_open(tree, &cfg, NULL, line, sizeof(line)) == 0 &&
	    strstr(line, "names no GSP family") != NULL && cfg.initrd_fd == 0,
	    "gpufw: a row with no GSP family: none, said");
	ASSERT(session_gpufw_open(tree, &cfg, "tu10x", line, sizeof(line)) == 0
	    && strstr(line, "gpu: no firmware") != NULL && cfg.initrd_fd == 0,
	    "gpufw: a family the index does not name: none, said");

	/* A config's own kernel: not asked. */
	cfg.kernel_path = "/boot/vmlinuz";
	ASSERT(session_gpufw_open(tree, &cfg, "ga10x", line, sizeof(line)) == 0 &&
	    line[0] == '\0' && cfg.initrd_fd == 0,
	    "gpufw: a config's own kernel: none");
	cfg.kernel_path = NULL;

	/* Off its digest: none, said. */
	if (write_file(p, "another firmware\n", 0644) != 0)
		FAIL("gpufw: tamper");
	ASSERT(session_gpufw_open(tree, &cfg, "ga10x", line, sizeof(line)) == 0 &&
	    strstr(line, "gpu: no firmware") != NULL &&
	    strstr(line, "not the digest the signed index names") != NULL &&
	    cfg.initrd_fd == 0, "gpufw: a file off the index's digest: none, "
	    "said");

	/* Past GPU_FW_MAX: refused by its size, before a byte is read. */
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ASSERT(fd >= 0 && ftruncate(fd, (off_t)GPU_FW_MAX + 1) == 0,
	    "gpufw: a sparse firmware past the bound");
	(void)close(fd);
	ASSERT(session_gpufw_open(tree, &cfg, "ga10x", line, sizeof(line)) == 0 &&
	    strstr(line, "more than") != NULL && cfg.initrd_fd == 0,
	    "gpufw: firmware past GPU_FW_MAX: none, said");
	ASSERT(open_fds() == before, "gpufw: nothing left open");

	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", tree);
	(void)system(cmd);
	PASS();
}

/*
 * The device VM's config: the monitor's, fixed in code, valid once its
 * groups are given; its argv -O with the container, its groups and their
 * functions, the devvm blob's flavor, no -u, no -G; a bus that takes no
 * descriptor; and the refusals: on another kind, with a NIC, a share, a
 * kernel, a disk path, a GPU device or no group, as another role, under
 * another name or uid; its name or uid without it.
 */
static void
test_devvm_config(void)
{
	struct session_config	cfg, c;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			errbuf[256];
	int			i, h = -1, cc = -1, v = -1, a = -1, u = -1, g = -1;

	tests_run++;
	ASSERT(session_devvm_config(&cfg, "/usr/bin/swm-vmm", 0, errbuf,
	    sizeof(errbuf)) == 0, "devvm: the config");
	ASSERT(strcmp(cfg.name, DEVVM_NAME) == 0 && cfg.devvm &&
	    cfg.kind == SESSION_KIND_VM && cfg.net == SESSION_NET_NONE &&
	    cfg.session_uid == DEVVM_UID && cfg.run_uid == DEVVM_UID &&
	    cfg.run_gid == DEVVM_UID && cfg.vm_ram == DEVVM_RAM &&
	    cfg.cg_mem_max == DEVVM_RAM + DEVVM_VMM_MEM && cfg.bus_fd == -1,
	    "devvm: its fields as fixed");
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) != 0,
	    "devvm: refused with no group");
	cfg.vfio_container = 20;
	cfg.vfio_group[0] = 21;
	cfg.vfio_fns = "0000:00:14.0";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);

	c = cfg;
	c.bus_fd = 5;
	c.kernel_fd = 6;
	memset(c.kernel_hash, 'a', 64);
	c.kvm_fd = 9;
	ASSERT(session_bus_argv(&c, argv, buf, sizeof(buf)) == 0,
	    "devvm: the argv fits");
	for (i = 0; argv[i] != NULL; i++) {
		if (strcmp(argv[i], "-O") == 0)
			h = i;
		else if (strcmp(argv[i], "-C") == 0)
			cc = i;
		else if (strcmp(argv[i], "-V") == 0)
			v = i;
		else if (strcmp(argv[i], "-A") == 0)
			a = i;
		else if (strcmp(argv[i], "-u") == 0)
			u = i;
		else if (strcmp(argv[i], "-G") == 0)
			g = i;
	}
	ASSERT(h > 0 && cc == h + 1 && strcmp(argv[cc + 1], "20") == 0 &&
	    v == cc + 2 && strcmp(argv[v + 1], "21") == 0 && a > v &&
	    strcmp(argv[a + 1], "0000:00:14.0") == 0,
	    "devvm: -O, then its container, group and functions");
	ASSERT(u == -1 && g == -1, "devvm: no -u, no -G");

#define DEVVM_REFUSED(what, mut) do {					\
		c = cfg;						\
		mut;							\
		ASSERT(session_config_validate(&c, errbuf,		\
		    sizeof(errbuf)) != 0, "devvm: refused " what);	\
	} while (0)
	DEVVM_REFUSED("on a container", c.kind = SESSION_KIND_CONTAINER);
	DEVVM_REFUSED("with a NIC", c.net = SESSION_NET_NAT);
	DEVVM_REFUSED("on another port",
	    (c.net = SESSION_NET_SWITCH, c.net_tag = NET_TAG_BACKUP));
	DEVVM_REFUSED("as the net VM", c.net = SESSION_NET_TRUNK);
	DEVVM_REFUSED("with a share", (c.share = 1, c.share_dir = "/srv"));
	DEVVM_REFUSED("with its own kernel", c.kernel_path = "/boot/k");
	DEVVM_REFUSED("with a disk path", c.disk_path = "/srv/d");
	DEVVM_REFUSED("with a GPU device", c.vm_gpu = "none");
	DEVVM_REFUSED("as ttvm", c.backup = 1);
	DEVVM_REFUSED("under another name", c.name = "devices");
	DEVVM_REFUSED("under another uid",
	    c.session_uid = c.run_uid = c.run_gid = 500100);
	DEVVM_REFUSED("its uid without it", c.devvm = 0);
	DEVVM_REFUSED("its name without it",
	    (c.devvm = 0, c.session_uid = c.run_uid = c.run_gid = 500100));
	DEVVM_REFUSED("its tag without it",
	    (c.devvm = 0, c.name = "w1",
	    c.session_uid = c.run_uid = c.run_gid = 500100,
	    c.vfio_container = c.vfio_group[0] = 0, c.vfio_fns = NULL,
	    c.net = SESSION_NET_SWITCH, c.net_tag = NET_TAG_UPLINK));
#undef DEVVM_REFUSED

	/* Its port: on the switch, NET_TAG_UPLINK, -n with no -N. */
	ASSERT(session_devvm_config(&c, "/usr/bin/swm-vmm", 1, errbuf,
	    sizeof(errbuf)) == 0 && c.net == SESSION_NET_SWITCH &&
	    c.net_tag == NET_TAG_UPLINK &&
	    c.reach == SESSION_REACH_GUEST,
	    "devvm: its port's config, the narrowest reach");
	c.vfio_container = 20;
	c.vfio_group[0] = 21;
	c.vfio_fns = "0000:00:14.0";
	ASSERT(session_config_validate(&c, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	c.reach = SESSION_REACH_FULL;
	ASSERT(session_config_validate(&c, errbuf, sizeof(errbuf)) != 0,
	    "devvm: its port with a wider reach refused");
	c.reach = SESSION_REACH_GUEST;
	c.bus_fd = 5;
	c.kernel_fd = 6;
	memset(c.kernel_hash, 'a', 64);
	c.kvm_fd = 9;
	c.net_fd = 7;
	ASSERT(session_bus_argv(&c, argv, buf, sizeof(buf)) == 0,
	    "devvm: the argv with its port fits");
	for (h = -1, i = 0; argv[i] != NULL; i++) {
		if (strcmp(argv[i], "-n") == 0 &&
		    strcmp(argv[i + 1], "7") == 0)
			h = i;
		ASSERT(strcmp(argv[i], "-N") != 0, "devvm: its port no -N");
	}
	ASSERT(h > 0, "devvm: its port on -n");
	tests_passed++;
	printf("PASS: devvm: its config fixed, its argv, its refusals\n");
}

/*
 * ttvm's config: fixed in code, valid as it is; its argv the blob, -p, the
 * place's disk on -b and the point on -r, its RAM and one vCPU, no -u; the
 * idle I/O class; and the refusals: on another kind, with a NIC, a share, a
 * kernel, a disk path or a GPU, under another name or uid; its name, uid or
 * disks without it.
 */
static void
test_backup_config(void)
{
	struct session_config	cfg, c;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			errbuf[256];
	int			i, p = -1, b = -1, r = -1, u = -1, g = -1;
	int			keep[SESSION_KEEP_MAX];

	tests_run++;
	ASSERT(session_backup_config(&cfg, "/usr/bin/swm-vmm", 11, 12, 0,
	    errbuf, sizeof(errbuf)) == 0, "backup: the config");
	ASSERT(strcmp(cfg.name, TTVM_NAME) == 0 && cfg.backup &&
	    cfg.kind == SESSION_KIND_VM && cfg.net == SESSION_NET_NONE &&
	    cfg.session_uid == TTVM_UID && cfg.run_uid == TTVM_UID &&
	    cfg.run_gid == TTVM_UID && cfg.vm_ram == TTVM_RAM &&
	    cfg.vm_vcpus == 1 &&
	    cfg.cg_mem_max == TTVM_RAM + TTVM_VMM_MEM &&
	    cfg.cg_cpu_weight == TTVM_CPU_WEIGHT && cfg.cg_io_idle &&
	    cfg.bus_fd == -1 && cfg.backup_place == 11 &&
	    cfg.backup_point == 12, "backup: its fields as fixed");
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);

	c = cfg;
	c.bus_fd = 5;
	c.kernel_fd = 6;
	memset(c.kernel_hash, 'a', 64);
	c.kvm_fd = 9;
	ASSERT(session_bus_argv(&c, argv, buf, sizeof(buf)) == 0,
	    "backup: the argv fits");
	for (i = 0; argv[i] != NULL; i++) {
		if (strcmp(argv[i], "-p") == 0)
			p = i;
		else if (strcmp(argv[i], "-b") == 0)
			b = i;
		else if (strcmp(argv[i], "-r") == 0)
			r = i;
		else if (strcmp(argv[i], "-u") == 0)
			u = i;
		else if (strcmp(argv[i], "-G") == 0)
			g = i;
	}
	ASSERT(strcmp(argv[1], "-f") == 0 && strcmp(argv[2], "5") == 0 &&
	    strcmp(argv[3], "-k") == 0 && strcmp(argv[5], "-B") == 0,
	    "backup: -f, then the signed blob");
	ASSERT(p > 0 && b == p + 1 && strcmp(argv[b + 1], "11") == 0 &&
	    r == b + 2 && strcmp(argv[r + 1], "12") == 0,
	    "backup: -p, the place on -b, the point on -r");
	ASSERT(u == -1, "backup: no -u, its guest has no user");
	ASSERT(g == -1, "backup: no -G, its VMM refuses a GPU device");
	ASSERT(strcmp(argv[i - 2], "-c") == 0 && strcmp(argv[i - 1], "1") == 0,
	    "backup: one vCPU");
	ASSERT(session_bus_fds(&c, keep) == 5 && keep[0] == 5 &&
	    keep[1] == 6 && keep[2] == 11 && keep[3] == 12 && keep[4] == 9,
	    "backup: it keeps the bus, the blob, its disks and /dev/kvm");
	/* A scrub's: no point; a network place's: no disk. */
	c.backup_point = 0;
	ASSERT(session_bus_argv(&c, argv, buf, sizeof(buf)) == 0,
	    "backup: a scrub's argv fits");
	for (i = 0, r = -1; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-r") == 0)
			r = i;
	ASSERT(r == -1, "backup: a scrub's VM has no point");

#define BACKUP_REFUSED(what, mut) do {					\
		c = cfg;						\
		mut;							\
		ASSERT(session_config_validate(&c, errbuf,		\
		    sizeof(errbuf)) != 0, "backup: refused " what);	\
	} while (0)
	/* An NFS or SMB place's: its own switch port alone. */
	c = cfg;
	ASSERT(session_backup_config(&c, "/usr/bin/swm-vmm", 0, 0,
	    SESSION_REACH_LAN, errbuf, sizeof(errbuf)) == 0 &&
	    c.net == SESSION_NET_SWITCH && c.net_tag == NET_TAG_BACKUP &&
	    c.reach == SESSION_REACH_LAN &&
	    session_config_validate(&c, errbuf, sizeof(errbuf)) == 0,
	    "backup: a network place's, its own port, NET_TAG_BACKUP");
	BACKUP_REFUSED("on a session's port", (c.net = SESSION_NET_SWITCH,
	    c.net_tag = 3, c.reach = SESSION_REACH_LAN));
	BACKUP_REFUSED("on its port with no reach", (c.net =
	    SESSION_NET_SWITCH, c.net_tag = NET_TAG_BACKUP,
	    c.reach = SESSION_REACH_NONE));
	BACKUP_REFUSED("on a container", c.kind = SESSION_KIND_CONTAINER);
	BACKUP_REFUSED("with NIC", c.net = SESSION_NET_NAT);
	BACKUP_REFUSED("as the net VM", c.net = SESSION_NET_TRUNK);
	BACKUP_REFUSED("with a share", (c.share = 1, c.share_dir = "/srv"));
	BACKUP_REFUSED("with its own kernel", c.kernel_path = "/boot/k");
	BACKUP_REFUSED("with a disk path", c.disk_path = "/srv/d");
	BACKUP_REFUSED("with a GPU device", c.vm_gpu = "none");
	BACKUP_REFUSED("with a whole GPU", c.vfio_group[0] = 8);
	BACKUP_REFUSED("with its place on stdio", c.backup_place = 2);
	BACKUP_REFUSED("under another name", c.name = "backup");
	BACKUP_REFUSED("under another uid",
	    c.session_uid = c.run_uid = c.run_gid = 500100);
	BACKUP_REFUSED("its uid without it",
	    (c.backup = 0, c.backup_place = c.backup_point = 0));
	BACKUP_REFUSED("its tag without it",
	    (c.backup = 0, c.backup_place = c.backup_point = 0,
	    c.name = "w1", c.session_uid = c.run_uid = c.run_gid = 500100,
	    c.net = SESSION_NET_SWITCH, c.net_tag = NET_TAG_BACKUP,
	    c.reach = SESSION_REACH_LAN));
	BACKUP_REFUSED("its name without it",
	    (c.backup = 0, c.backup_place = c.backup_point = 0,
	    c.session_uid = c.run_uid = c.run_gid = 500100));
	BACKUP_REFUSED("its disks without it",
	    (c.backup = 0, c.name = "v1",
	    c.session_uid = c.run_uid = c.run_gid = 500100));
#undef BACKUP_REFUSED
	PASS();
}

static void
test_blob(void)
{
	struct session_config	cfg;
	char			dir[] = "/tmp/vmblob-XXXXXX";
	char			rroot[PATH_MAX], src[PATH_MAX];
	char			kdir[PATH_MAX], vdir[PATH_MAX], script[PATH_MAX];
	char			index[PATH_MAX], sig[PATH_MAX], pub[PATH_MAX];
	char			daemon[PATH_MAX], canary[PATH_MAX + 16];
	char			blob[SESSION_PATH_MAX], hash[SHA256_HEX];
	char			realhash[SHA256_HEX], line[512];
	char			f[64], v[64], h[128], b[256];
	char			bpath[PATH_MAX], other[PATH_MAX];
	char			errbuf[256], c;
	FILE			*fp;
	off_t			size;
	int			before, fd;

	tests_run++;
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		SKIP("blob: no /dev/kvm, which the opener opens first");

	/*
	 * The verifier now checks a real signify signature over the index,
	 * in process, so the tree must carry the genuine pubkey, index and
	 * detached signature: a synthetic index cannot be signed without the
	 * private key.  Copy them from the built tree; where it is not built,
	 * skip.  The crypto itself is proven in test_signify.c; here we prove
	 * the resolver C around it -- the entry parsed from verified bytes, a
	 * bad signature refused, an unlisted flavor and a missing index
	 * refused.  No verifier script is run on this path.
	 */
	if (repo_root(rroot, sizeof(rroot)) != 0)
		FAIL("blob: cannot locate the repo root");
	if (snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", rroot) >=
	    (int)sizeof(pub) ||
	    snprintf(sig, sizeof(sig), "%s/build/kernel/index.sig", rroot) >=
	    (int)sizeof(sig) ||
	    snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src))
		FAIL("blob: repo path too long");
	/*
	 * The signed tree is a build artifact (make kernel), not checked in,
	 * and an index cannot be signed without the private key, so this test
	 * cannot run without it.  Note and pass rather than SKIP: test_session
	 * runs under FAIL_ON_SKIP in check-root, where a skip would fail the
	 * whole session suite on an unrelated kernel artifact.  The signed
	 * blob path is covered live by check-kernel.  A signed tree from
	 * `make kernel-host` alone (the appliance builders) lists only host,
	 * not the guest-std this test resolves, so it is not built either.
	 */
	if (access(pub, R_OK) != 0 || access(sig, R_OK) != 0 ||
	    access(src, R_OK) != 0 || !index_has(src, "guest-std")) {
		printf("  (skip: no signed guest-std tree; build: make kernel)\n");
		tests_passed++;
		return;
	}

	if (mkdtemp(dir) == NULL)
		FAIL("blob: mkdtemp");
	snprintf(kdir, sizeof(kdir), "%s/build", dir);
	if (mkdir(kdir, 0755) != 0)
		FAIL("blob: mkdir build");
	snprintf(kdir, sizeof(kdir), "%s/build/kernel", dir);
	if (mkdir(kdir, 0755) != 0)
		FAIL("blob: mkdir build/kernel");
	snprintf(vdir, sizeof(vdir), "%s/build/vmm", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir build/vmm");
	snprintf(vdir, sizeof(vdir), "%s/kernel", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir kernel");
	snprintf(vdir, sizeof(vdir), "%s/kernel/keys", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir kernel/keys");

	snprintf(script, sizeof(script), "%s/kernel/TREE", dir);
	snprintf(index, sizeof(index), "%s/build/kernel/index", dir);
	snprintf(sig, sizeof(sig), "%s/build/kernel/index.sig", dir);
	snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", dir);
	snprintf(daemon, sizeof(daemon), "%s/build/vmm/swm-vmm", dir);

	/* The genuine pubkey, index and signature, copied into the tree. */
	if (snprintf(src, sizeof(src), "%s/kernel/keys/kernel.pub", rroot) >=
	    (int)sizeof(src) || copy_file(src, pub) != 0)
		FAIL("blob: copy pubkey");
	if (snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src) || copy_file(src, index) != 0)
		FAIL("blob: copy index");
	if (snprintf(src, sizeof(src), "%s/build/kernel/index.sig", rroot) >=
	    (int)sizeof(src) || copy_file(src, sig) != 0)
		FAIL("blob: copy signature");

	/*
	 * The blob guest-std's line names, in the fake tree: any bytes do,
	 * as the resolver opens it and the loader holds it to the digest.
	 */
	b[0] = '\0';
	if ((fp = fopen(index, "r")) == NULL)
		FAIL("blob: read the index");
	while (fgets(line, sizeof(line), fp) != NULL)
		if (sscanf(line, "%63s %63s %127s %255s", f, v, h, b) == 4 &&
		    strcmp(f, "guest-std") == 0)
			break;
	(void)fclose(fp);
	if (b[0] == '\0' ||
	    snprintf(bpath, sizeof(bpath), "%s/%s", kdir, b) >=
	    (int)sizeof(bpath) ||
	    snprintf(other, sizeof(other), "%s/other", dir) >=
	    (int)sizeof(other) ||
	    write_file(bpath, "a blob\n", 0644) != 0 ||
	    write_file(other, "a blob\n", 0644) != 0)
		FAIL("blob: the fake tree's blob");

	/* Resolve, direct: the entry parsed from the verified index. */
	errbuf[0] = '\0';
	before = open_fds();
	fd = kernel_blob_resolve(dir, NULL, "guest-std", SESSION_VM_FILE_MAX,
	    blob, sizeof(blob), hash, sizeof(hash), &size, errbuf,
	    sizeof(errbuf));
	ASSERT(fd > 2, errbuf);
	ASSERT(strcmp(blob, bpath) == 0 && size == 7,
	    "blob: the index's blob, opened under the blob dir");
	ASSERT(strlen(hash) == SHA256_HEX - 1 &&
	    strspn(hash, "0123456789abcdef") == SHA256_HEX - 1,
	    "blob: the digest is 64 hex from the verified index");
	ASSERT((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0 &&
	    (fcntl(fd, F_GETFL) & O_NONBLOCK) == 0,
	    "blob: close-on-exec, and plain once checked");
	(void)close(fd);
	ASSERT(open_fds() == before, "blob: the resolve leaves only the blob");

	/*
	 * The blob directory is hostile: what is not a regular file within
	 * its bound, reached with no link, is refused before it is read.
	 */
#define BLOB_REFUSED(max, want, name) do {				\
	ASSERT(kernel_blob_resolve(dir, NULL, "guest-std", (max), blob,	\
	    sizeof(blob), hash, sizeof(hash), &size, errbuf,		\
	    sizeof(errbuf)) == -1 && strstr(errbuf, (want)) != NULL &&	\
	    open_fds() == before, name);				\
} while (0)
	if (unlink(bpath) != 0 || symlink(other, bpath) != 0)
		FAIL("blob: the blob as a symlink");
	BLOB_REFUSED(SESSION_VM_FILE_MAX, "symbolic links",
	    "blob: a blob that is a symlink is refused");
	if (unlink(bpath) != 0 || mkfifo(bpath, 0644) != 0)
		FAIL("blob: the blob as a fifo");
	alarm(10);	/* a fifo with no writer must not be waited on */
	BLOB_REFUSED(SESSION_VM_FILE_MAX, "not a regular file",
	    "blob: a blob that is a fifo is refused at once, not waited on");
	alarm(0);
	if (unlink(bpath) != 0 || mkdir(bpath, 0755) != 0)
		FAIL("blob: the blob as a directory");
	BLOB_REFUSED(SESSION_VM_FILE_MAX, "not a regular file",
	    "blob: a blob that is a directory is refused");
	if (rmdir(bpath) != 0 || write_file(bpath, "a blob\n", 0644) != 0)
		FAIL("blob: the blob back");
	BLOB_REFUSED(6, "7 bytes, more than 6",
	    "blob: a blob past the caller's bound is refused before it is read");
	if (rename(index, other) != 0 || symlink(other, index) != 0)
		FAIL("blob: the index as a symlink");
	BLOB_REFUSED(SESSION_VM_FILE_MAX, "symbolic links",
	    "blob: an index that is a symlink is refused");
	if (unlink(index) != 0 || rename(other, index) != 0 ||
	    (fd = open(index, O_WRONLY)) < 0 || ftruncate(fd, 1 << 20) != 0)
		FAIL("blob: an index past its bound");
	(void)close(fd);
	BLOB_REFUSED(SESSION_VM_FILE_MAX, "more than",
	    "blob: an index past its bound is refused before it is read");
#undef BLOB_REFUSED
	if (snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src) || copy_file(src, index) != 0)
		FAIL("blob: restore index");

	/* A tampered index no longer matches the signature: refused. */
	fd = open(index, O_RDWR);
	ASSERT(fd >= 0, "blob: reopen index to tamper");
	ASSERT(pread(fd, &c, 1, 0) == 1, "blob: read an index byte");
	c ^= 0x40;
	ASSERT(pwrite(fd, &c, 1, 0) == 1, "blob: flip an index byte");
	(void)close(fd);
	ASSERT(kernel_blob_resolve(dir, NULL, "guest-std", SESSION_VM_FILE_MAX,
	    blob, sizeof(blob), hash, sizeof(hash), &size, errbuf,
	    sizeof(errbuf)) == -1 && strstr(errbuf, "refusing to boot") != NULL,
	    "blob: a tampered index fails the signature, refusing to boot");
	if (snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src) || copy_file(src, index) != 0)
		FAIL("blob: restore index");

	/* A flavor the verified index does not carry is refused. */
	ASSERT(kernel_blob_resolve(dir, NULL, "no-such", SESSION_VM_FILE_MAX,
	    blob, sizeof(blob), hash, sizeof(hash), &size, errbuf,
	    sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not in the verified index") != NULL,
	    "blob: an unlisted flavor is refused");

	/* A missing index is refused with the reason, not a crash. */
	ASSERT(kernel_blob_resolve(dir, "/nonexistent/kernel", "guest-std",
	    SESSION_VM_FILE_MAX, blob, sizeof(blob), hash, sizeof(hash), &size,
	    errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "No such file") != NULL,
	    "blob: a missing index is refused with the reason");

	/*
	 * The launcher must NOT take the tree from daemon_path: that is the
	 * compositor's word, and a tree it chose would put an attacker's
	 * pubkey on the trust root.  Make this fake tree observably wrong --
	 * poison its index so it cannot verify -- drop a canary script in it,
	 * and name it in daemon_path.  The tree comes from /proc/self/exe, so
	 * when the launcher opens a blob it must be the REAL tree's (its hash,
	 * from a direct resolve of the real root); had it resolved against
	 * daemon_path's poisoned tree the verify would fail, and had it run a
	 * compositor script the canary would appear.  Where the launcher
	 * cannot resolve its own tree in this context (run as root against an
	 * operator-owned marker, as under check-root), the redirect cannot
	 * occur either way -- note and move on.
	 */
	fd = kernel_blob_resolve(rroot, NULL, "guest-std", SESSION_VM_FILE_MAX,
	    blob, sizeof(blob), realhash, sizeof(realhash), &size, errbuf,
	    sizeof(errbuf));
	ASSERT(fd > 2, errbuf);
	(void)close(fd);
	if (write_file(script, "#!/bin/sh\ntouch \"$0.CANARY\"\nexit 0\n",
	    0755) != 0)
		FAIL("blob: write canary verifier");
	snprintf(canary, sizeof(canary), "%s.CANARY", script);
	fd = open(index, O_RDWR);
	if (fd < 0 || pread(fd, &c, 1, 0) != 1)
		FAIL("blob: reopen fake index to poison");
	c ^= 0x40;
	if (pwrite(fd, &c, 1, 0) != 1)
		FAIL("blob: poison fake index");
	(void)close(fd);
	before = open_fds();
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.daemon_path = daemon;	/* names THIS (poisoned) tree */
	cfg.kernel_path = NULL;
	cfg.disk_path = NULL;
	errbuf[0] = '\0';
	if (session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0) {
		ASSERT(cfg.kernel_fd > 2 &&
		    strcmp(cfg.kernel_hash, realhash) == 0,
		    "blob: daemon_path does not redirect the tree; the real "
		    "blob opens, not the poisoned one");
		session_vm_files_close(&cfg);
	} else {
		printf("  (note: launcher tree not resolvable here; "
		    "redirect moot)\n");
	}
	ASSERT(access(canary, F_OK) != 0,
	    "blob: no compositor verifier script is run");
	ASSERT(open_fds() == before,
	    "blob: the redirection probe leaks no fd");
	/* Restore the poisoned index; the real-open checks below use the real
	 * tree, not this one, so this is belt-and-suspenders. */
	if (snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src) || copy_file(src, index) != 0)
		FAIL("blob: restore fake index");

	/*
	 * The launcher opens the blob before the disk; if the disk then
	 * fails, the blob fd must not leak (session_vm_files_open's goto
	 * unwind closes it).  This needs the real signed tree resolved from
	 * /proc/self/exe; where it is absent (no `make kernel`), skip.
	 */
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = NULL;
	cfg.disk_path = NULL;
	before = open_fds();
	if (session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0) {
		ASSERT(cfg.kernel_fd > 2 && cfg.initrd_fd == 0 &&
		    cfg.disk_fd == 0,
		    "blob: the launcher opens the real blob, no initrd, no disk");
		ASSERT((fcntl(cfg.kernel_fd, F_GETFD) & FD_CLOEXEC) != 0,
		    "blob: the blob fd is close-on-exec");
		session_vm_files_close(&cfg);
		ASSERT(cfg.kernel_fd == 0 && open_fds() == before,
		    "blob: blob-only close leaves nothing open");
		cfg.kernel_path = NULL;
		cfg.disk_path = "/nonexistent/disk";
		ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    cfg.kernel_fd == 0 && cfg.disk_fd == 0 &&
		    open_fds() == before,
		    "blob: a disk that fails after the blob leaks no fd");
	} else {
		printf("  (skip: no signed blob in the tree; build: make "
		    "kernel)\n");
	}

	unlink(canary);		/* the canary, if the probe somehow wrote it */
	unlink(script);
	unlink(index);
	unlink(sig);
	unlink(pub);
	unlink(bpath);
	snprintf(kdir, sizeof(kdir), "%s/build/kernel", dir);
	rmdir(kdir);
	snprintf(vdir, sizeof(vdir), "%s/build/vmm", dir);
	rmdir(vdir);
	snprintf(kdir, sizeof(kdir), "%s/build", dir);
	rmdir(kdir);
	snprintf(vdir, sizeof(vdir), "%s/kernel/keys", dir);
	rmdir(vdir);
	snprintf(vdir, sizeof(vdir), "%s/kernel", dir);
	rmdir(vdir);
	rmdir(dir);
	tests_passed++;
	printf("PASS: blob: resolved, verified, opened by the launcher\n");
}

/*
 * The trusted-tree walk (session_launcher_tree_root): it must find the
 * deepest ancestor of the launcher binary whose marker is a trusted
 * regular file, step over an impostor that is world-writable or a
 * symlink, and refuse when none qualifies.  This is the hardening for
 * the RCE: the tree can never be a directory an attacker planted a
 * marker in.  The owner gate (root or the binary's owner) needs a
 * second uid, so it is not tested here; we drive the walk with a
 * fake binary path in a temp tree, all one uid, and exercise the rest.
 */
static void
mk(const char *path)
{
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		FAIL("tree: mkdir");
}

static void
test_launcher_tree(void)
{
	char	dir[] = "/tmp/swmtree-XXXXXX";
	char	exe[PATH_MAX], marker[PATH_MAX], deep[PATH_MAX], target[PATH_MAX];
	struct stat	rs;
	char	root[SESSION_PATH_MAX], errbuf[256];
	uid_t	owner;

	tests_run++;
	/* Root not mapped (a user namespace): / is no one's, no tree. */
	if (stat("/", &rs) == 0 && rs.st_uid != 0)
		SKIP("tree: root not mapped: / trusts no one");
	if (mkdtemp(dir) == NULL)
		FAIL("tree: mkdtemp");
	/* dir/kernel/TREE (good), dir/sub/bin/exe (the binary). */
	snprintf(target, sizeof(target), "%s/kernel", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub/bin", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub/kernel", dir);	mk(target);
	snprintf(exe, sizeof(exe), "%s/sub/bin/exe", dir);
	if (write_file(exe, "#!/bin/sh\n", 0755) != 0)
		FAIL("tree: write exe");
	snprintf(marker, sizeof(marker), "%s/kernel/TREE", dir);
	snprintf(deep, sizeof(deep), "%s/sub/kernel/TREE", dir);
	if (write_file(marker, "x\n", 0755) != 0)
		FAIL("tree: write marker");

	/* Deepest ancestor wins: sub/kernel is closer to the binary. */
	if (write_file(deep, "x\n", 0755) != 0)
		FAIL("tree: write deep marker");
	snprintf(target, sizeof(target), "%s/sub", dir);
	owner = (uid_t)-1;
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), &owner,
	    errbuf, sizeof(errbuf)) == 0 && owner == getuid(),
	    "tree: the operator is the binary's owner, from the walk's stat");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, target) == 0,
	    "tree: the deepest ancestor with a trusted marker wins");

	/* A world-writable marker is an impostor: stepped over. */
	if (chmod(deep, 0757) != 0)		/* group/other writable */
		FAIL("tree: chmod deep");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a world-writable marker is skipped, the clean one wins");

	/* A clean marker in a directory others can write: stepped over. */
	if (chmod(deep, 0755) != 0)
		FAIL("tree: chmod deep back");
	snprintf(target, sizeof(target), "%s/sub/kernel", dir);
	if (chmod(target, 0775) != 0)
		FAIL("tree: chmod kernel g+w");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a marker in a writable directory is skipped");
	if (chmod(target, 0755) != 0)
		FAIL("tree: chmod kernel back");

	/* A symlinked marker is an impostor too (lstat, not stat). */
	if (unlink(deep) != 0 || symlink(marker, deep) != 0)
		FAIL("tree: symlink deep");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a symlinked marker is skipped, the clean one wins");

	/* Only the impostor left: refused, and the error names it. */
	unlink(marker);
	errbuf[0] = '\0';
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == -1 && strstr(errbuf, deep) != NULL,
	    "tree: with only an impostor, the error names it");

	/* No marker anywhere above: refused, not a wild pick. */
	unlink(deep);
	errbuf[0] = '\0';
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == -1 && strstr(errbuf, "no trusted tree") != NULL,
	    "tree: with no trusted marker above the binary, it is refused");

	unlink(exe);
	snprintf(target, sizeof(target), "%s/sub/bin", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/sub/kernel", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/sub", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/kernel", dir);
	rmdir(target);
	rmdir(dir);
	tests_passed++;
	printf("PASS: tree: the trusted-tree walk skips impostors\n");
}

/*
 * The trust rule alone (session_tree_file_ok), which the walk above and
 * the trunk's VMM share: a plain file no group or other can write, owned
 * by root or the operator, in directories held to the same rule up to /
 * but for a sticky one.  A directory, a link, a missing or relative path,
 * a group-writable file, a stranger's file, and a file under a writable
 * directory at any depth are refused.  As a user the stranger is the test
 * itself, the operator named as another uid; as root it is a file, or a
 * directory, given to another uid.
 */
static void
test_tree_file_ok(void)
{
	char	dir[] = "/tmp/swmtfok-XXXXXX";
	char	f[PATH_MAX], l[PATH_MAX], sub[PATH_MAX];
	char	gw[PATH_MAX], gwin[PATH_MAX], gwf[PATH_MAX];
	char	st[PATH_MAX], stf[PATH_MAX], gl[PATH_MAX], glf[PATH_MAX];
	char	bad[PATH_MAX];
	struct stat	rs;
	uid_t	me = getuid();

	tests_run++;
	if (stat("/", &rs) == 0 && rs.st_uid != 0)
		SKIP("tfok: root not mapped: / trusts no one");
	if (mkdtemp(dir) == NULL || chmod(dir, 0755) != 0)
		FAIL("tfok: mkdtemp");	/* others search it: S_IXOTH rows */
	snprintf(f, sizeof(f), "%s/f", dir);
	snprintf(l, sizeof(l), "%s/l", dir);
	snprintf(sub, sizeof(sub), "%s/d", dir);
	if (write_file(f, "x\n", 0755) != 0 || symlink(f, l) != 0 ||
	    mkdir(sub, 0755) != 0)
		FAIL("tfok: setup");

	ASSERT(session_tree_file_ok(f, me, 0, NULL, 0) == 1,
	    "tfok: the operator's own clean file is trusted");
	ASSERT(session_tree_file_ok(l, me, 0, NULL, 0) == 0,
	    "tfok: a link to a trusted file is refused");
	ASSERT(session_tree_file_ok(sub, me, 0, NULL, 0) == 0,
	    "tfok: a directory is refused");
	ASSERT(session_tree_file_ok("/nonexistent/swm-vmm", me, 0, NULL, 0) ==
	    0, "tfok: a missing path is refused");
	ASSERT(session_tree_file_ok("tmp/f", me, 0, NULL, 0) == 0,
	    "tfok: a relative path is refused");

	/*
	 * The directories: dir/gw is group-writable, dir/gw/in is clean;
	 * a file in either is refused, so the walk goes past the parent.
	 * dir/st is world-writable and sticky, as /tmp is: trusted.
	 */
	snprintf(gw, sizeof(gw), "%s/gw", dir);
	snprintf(gwin, sizeof(gwin), "%s/gw/in", dir);
	snprintf(gwf, sizeof(gwf), "%s/gw/in/f", dir);
	snprintf(st, sizeof(st), "%s/st", dir);
	snprintf(stf, sizeof(stf), "%s/st/f", dir);
	if (mkdir(gw, 0755) != 0 || mkdir(gwin, 0755) != 0 ||
	    write_file(gwf, "x\n", 0755) != 0 || mkdir(st, 0755) != 0 ||
	    chmod(st, 01777) != 0 || write_file(stf, "x\n", 0755) != 0)
		FAIL("tfok: dir setup");
	ASSERT(session_tree_file_ok(gwf, me, 0, NULL, 0) == 1,
	    "tfok: a file under clean directories is trusted");
	/* The mode asked: others may run it (the trunk's VMM), or not. */
	ASSERT(session_tree_file_ok(gwf, me, S_IXOTH, NULL, 0) == 1,
	    "tfok: a file others can run, asked to be: trusted");
	if (chmod(gwf, 0750) != 0)
		FAIL("tfok: chmod o-x");
	bad[0] = '\0';
	ASSERT(session_tree_file_ok(gwf, me, S_IXOTH, bad, sizeof(bad)) == 0 &&
	    strcmp(bad, gwf) == 0 &&
	    session_tree_file_ok(gwf, me, 0, NULL, 0) == 1,
	    "tfok: others cannot run it: refused when asked, named");
	if (chmod(gwf, 0755) != 0)
		FAIL("tfok: chmod o+x");
	/* A file others run must be reachable: a directory they cannot
	 * search is refused then, and only then. */
	if (chmod(gwin, 0750) != 0)
		FAIL("tfok: chmod dir o-x");
	bad[0] = '\0';
	ASSERT(session_tree_file_ok(gwf, me, S_IXOTH, bad, sizeof(bad)) == 0 &&
	    strcmp(bad, gwin) == 0 &&
	    session_tree_file_ok(gwf, me, 0, NULL, 0) == 1,
	    "tfok: a directory others cannot search: refused when asked");
	if (chmod(gwin, 0755) != 0)
		FAIL("tfok: chmod dir o+x");
	/* A link in the path, to a clean directory: refused, named. */
	snprintf(gl, sizeof(gl), "%s/gl", dir);
	snprintf(glf, sizeof(glf), "%s/gl/in/f", dir);
	if (symlink(gw, gl) != 0)
		FAIL("tfok: symlink dir");
	bad[0] = '\0';
	ASSERT(session_tree_file_ok(glf, me, 0, bad, sizeof(bad)) == 0 &&
	    strcmp(bad, gl) == 0,
	    "tfok: a symlinked directory in the path is refused, named");
	unlink(gl);
	if (chmod(gw, 0775) != 0)
		FAIL("tfok: chmod dir g+w");
	bad[0] = '\0';
	ASSERT(session_tree_file_ok(gwf, me, 0, bad, sizeof(bad)) == 0 &&
	    strcmp(bad, gw) == 0,
	    "tfok: a group-writable directory two up is refused, named");
	if (chmod(gw, 0757) != 0)
		FAIL("tfok: chmod dir o+w");
	ASSERT(session_tree_file_ok(gwf, me, 0, NULL, 0) == 0,
	    "tfok: an other-writable directory two up is refused");
	if (chmod(gw, 0755) != 0 || chmod(gwin, 0775) != 0)
		FAIL("tfok: chmod parent g+w");
	bad[0] = '\0';
	ASSERT(session_tree_file_ok(gwf, me, 0, bad, sizeof(bad)) == 0 &&
	    strcmp(bad, gwin) == 0,
	    "tfok: a group-writable parent is refused, named");
	if (chmod(gwin, 0755) != 0)
		FAIL("tfok: chmod parent back");
	ASSERT(session_tree_file_ok(stf, me, 0, NULL, 0) == 1,
	    "tfok: a sticky world-writable directory, as /tmp, is trusted");
	if (me == 0) {
		if (chown(gwin, NET_TRUNK_UID, (gid_t)-1) != 0)
			FAIL("tfok: chown dir");
		ASSERT(session_tree_file_ok(gwf, 0, 0, NULL, 0) == 0,
		    "tfok: a stranger's directory is refused");
		ASSERT(session_tree_file_ok(gwf, NET_TRUNK_UID, 0, NULL, 0) ==
		    1, "tfok: the operator's directory is trusted");
	}
	unlink(gwf);
	unlink(stf);
	rmdir(gwin);
	rmdir(gw);
	rmdir(st);
	if (chmod(f, 0775) != 0)
		FAIL("tfok: chmod g+w");
	ASSERT(session_tree_file_ok(f, me, 0, NULL, 0) == 0,
	    "tfok: a group-writable file is refused");
	if (chmod(f, 0757) != 0)
		FAIL("tfok: chmod o+w");
	ASSERT(session_tree_file_ok(f, me, 0, NULL, 0) == 0,
	    "tfok: an other-writable file is refused");
	if (chmod(f, 0755) != 0)
		FAIL("tfok: chmod back");
	if (me != 0) {
		ASSERT(session_tree_file_ok(f, me + 1, 0, NULL, 0) == 0,
		    "tfok: a file neither root's nor the operator's is "
		    "refused");
	} else {
		if (chown(f, NET_TRUNK_UID, (gid_t)-1) != 0)
			FAIL("tfok: chown");
		ASSERT(session_tree_file_ok(f, 0, 0, NULL, 0) == 0,
		    "tfok: a stranger's file is refused");
		ASSERT(session_tree_file_ok(f, NET_TRUNK_UID, 0, NULL, 0) == 1,
		    "tfok: the operator's file is trusted, the operator "
		    "not root");
	}

	unlink(l);
	unlink(f);
	rmdir(sub);
	rmdir(dir);
	tests_passed++;
	printf("PASS: tfok: the tree's trust rule, row by row\n");
}

/*
 * The launcher's own tree: from /proc/self/exe, this test binary's tree
 * is the checkout it was built in, and the operator is the binary's
 * owner.
 */
static void
test_launcher_tree_self(void)
{
	struct stat	st, ds;
	char		root[SESSION_PATH_MAX], errbuf[256], exe[PATH_MAX];
	char		marker[PATH_MAX], dir[PATH_MAX], *p;
	char		msg[PATH_MAX + 80];
	uid_t		owner = (uid_t)-1;
	ssize_t		n;

	tests_run++;
	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0 || stat("/proc/self/exe", &st) != 0)
		FAIL("self: readlink");
	exe[n] = '\0';
	/*
	 * A checkout under a directory a group or other can write (a
	 * umask 002 home) is no trusted tree, rightly: say which, and skip.
	 */
	(void)strlcpy(dir, exe, sizeof(dir));
	while ((p = strrchr(dir, '/')) != NULL && p != dir) {
		*p = '\0';
		if (stat(dir, &ds) == 0 && (ds.st_mode & S_ISVTX) == 0 &&
		    (ds.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
			snprintf(msg, sizeof(msg), "self: %s is group- or "
			    "other-writable: no trusted tree (chmod go-w)", dir);
			SKIP(msg);
		}
	}
	if (stat("/", &ds) == 0 && ds.st_uid != 0)
		SKIP("self: root not mapped: / trusts no one");
	ASSERT(session_launcher_tree(root, sizeof(root), &owner, errbuf,
	    sizeof(errbuf)) == 0, "self: the launcher's tree resolves");
	snprintf(marker, sizeof(marker), "%s/kernel/TREE", root);
	ASSERT(session_tree_file_ok(marker, owner, 0, NULL, 0) == 1 &&
	    strncmp(exe, root, strlen(root)) == 0 && exe[strlen(root)] == '/',
	    "self: the tree holds the binary and a trusted marker");
	ASSERT(owner == st.st_uid, "self: the operator is the binary's owner");
	ASSERT(session_launcher_tree(root, sizeof(root), NULL, errbuf,
	    sizeof(errbuf)) == 0, "self: the owner is optional");
	tests_passed++;
	printf("PASS: self: the launcher's own tree and operator\n");
}

/*
 * An id's kind: root is a user; the interposer's one group (TEST_REAL_GID)
 * is a group; a number that is neither is NULL.
 */
static void
test_id_real(void)
{
	const char	*k;
	uid_t		 none;

	tests_run++;
	k = session_id_real(0);
	ASSERT(k != NULL && strcmp(k, "user") == 0, "id: root is a user");
	if (getpwuid(TEST_REAL_GID) != NULL)
		SKIP("id: TEST_REAL_GID is a user here");
	k = session_id_real(TEST_REAL_GID);
	ASSERT(k != NULL && strcmp(k, "group") == 0, "id: a group is a group");
	for (none = 0x7ffffff0U; getpwuid(none) != NULL ||
	    getgrgid((gid_t)none) != NULL; none--)
		;
	ASSERT(session_id_real(none) == NULL, "id: a free number is neither");
	tests_passed++;
	printf("PASS: id: user, group, neither\n");
}

/*
 * The shape the installer gives a rescue session: its agent in bus mode,
 * its own image, the resolver bind read-only, TERM in its environment.
 */
static void
rescue_config(struct session_config *cfg)
{
	default_config(cfg);
	cfg->kind = SESSION_KIND_CONTAINER;
	cfg->name = "rescue";
	cfg->rootfs = NULL;
	cfg->image = SESSION_IMAGE_ROOT "/0123456789abcdef";
	cfg->daemon_path = SESSION_AGENT_PATH;
	cfg->mounts[0].src = SESSION_RESOLV_PATH;
	cfg->mounts[0].dst = SESSION_RESOLV_PATH;
	cfg->mounts[0].flags = SESSION_MOUNT_RO;
	cfg->nmounts = 1;
	cfg->envp[0] = "TERM=foot";
	cfg->nenvp = 1;
}

/*
 * The share in the pins (each session in it only as asked):
 * a session the sealed config puts in it is taken only with it, and one
 * it does not, whatever the compositor asks, is refused it.  The share's
 * sessions named from the pins alone: "name:uid,..." for a session in it,
 * none for one not, none unarmed; a name that would split a record, a
 * session in it with no uid, or more than fit, refused.
 */
/*
 * A disposable's start, shape-N, held to its shape's pin: the shape's
 * class, image, home and share, a vm with no uid; nothing else's.
 */
static void
test_pin_shape(void)
{
	static const char *const	line[][3] = {
	    { "session_class", "viewer", "disposable" },
	    { "session_isolation", "viewer", "vm" },
	    { "session_image", "viewer", "/swm/img/viewer" },
	    { "session_class", "work", "none" },
	    { "session_isolation", "work", "vm" },
	    { "session_image", "work", "/swm/img/work" },
	    { "session_uid", "work", "500001" },
	    { "session_class", "ct", "disposable" },
	    { "session_isolation", "ct", "container" },
	    { "session_class", "own", "disposable" },
	    { "session_isolation", "own", "vm" },
	    { "session_uid", "own", "500002" } };
	static const char *const	bad[] = { "viewer", "viewer-",
	    "viewer-1x", "-1", "viewer-1-", "viewers-1", "viewe-1",
	    "Xviewer-1" };
	static struct session_pins	pins;
	struct session_config		cfg;
	char				errbuf[256];
	size_t				i;

	TEST(pin_shape);
	memset(&pins, 0, sizeof(pins));
	for (i = 0; i < sizeof(line) / sizeof(line[0]); i++)
		(void)session_pin_line(line[i][0], line[i][1], line[i][2],
		    &pins);
	pins.armed = 1;
	ASSERT(!pins.bad && pins.pin[0].sclass == SESSION_CLASS_DISPOSABLE &&
	    pins.pin[1].sclass == SESSION_CLASS_NONE,
	    "pin_shape: each pin's class from its session_class");
	rescue_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	cfg.image = "/swm/img/viewer";
	cfg.home = NULL;
	cfg.share = 0;
	cfg.session_uid = SESSION_DISP_UID(7);
	cfg.name = "viewer-12";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_shape: a start held to its shape's pin, its uid the slot's");
	cfg.name = "VIEWER-3";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_shape: the shape named as session_pin_ok names any, case "
	    "aside");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		cfg.name = bad[i];
		ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) ==
		    -1 && strstr(errbuf, "shape") != NULL,
		    "pin_shape: a start not named shape-N refused");
	}
	cfg.name = "viewer-1";
	cfg.image = "/swm/img/work";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start on another image refused");
	cfg.image = "/swm/img/viewer";
	cfg.home = "/swm/home/viewer";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start with a home its shape has not refused");
	cfg.home = NULL;
	cfg.share = 1;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start in the share its shape is not in refused");
	cfg.share = 0;
	cfg.sclass = SESSION_CLASS_NONE;
	cfg.name = "viewer";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: the shape launched as a session of its own refused");
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	cfg.name = "work-1";
	cfg.image = "/swm/img/work";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start of a session that is no shape refused");
	cfg.name = "ct-1";
	cfg.image = NULL;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start of a shape pinned as no vm refused");
	cfg.name = "own-1";
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: a start of a shape pinned with a uid refused");
	cfg.sclass = SESSION_CLASS_NONE;
	cfg.name = "work";
	cfg.image = "/swm/img/work";
	cfg.session_uid = 500001;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_shape: a session as its pin names it, class and all, taken");
	cfg.sclass = SESSION_CLASS_TEMPLATE;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: that session in another class refused");
	pins.bad = 1;
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	cfg.name = "viewer-1";
	cfg.image = "/swm/img/viewer";
	cfg.session_uid = SESSION_DISP_UID(0);
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_shape: pins gone bad start no shape");
	PASS();
}

static void
test_pin_share(void)
{
	static const char *const	line[][3] = {
	    { "session_uid", "ab", "500001" },
	    { "session_share", "ab", "1" },
	    { "session_uid", "vm1", "500002" },
	    { "session_share", "vm1", "1" },
	    { "session_uid", "vm2", "500003" },
	    { "session_uid", "vm3", "500004" },
	    { "session_share", "vm3", "0" },
	    { "session_isolation", "vm1", "vm" },
	    { "session_isolation", "ab", "Container" },
	    { "session_isolation", "vm2", "none" } };
	static struct session_pins	pins;
	struct session_config		cfg;
	char				errbuf[256], sel[32];
	size_t				i;

	TEST(pin_share);
	memset(&pins, 0, sizeof(pins));
	for (i = 0; i < sizeof(line) / sizeof(line[0]); i++)
		(void)session_pin_line(line[i][0], line[i][1], line[i][2],
		    &pins);
	pins.armed = 1;
	ASSERT(pins.pin[0].kind == SESSION_KIND_CONTAINER &&
	    pins.pin[1].kind == SESSION_KIND_VM &&
	    pins.pin[2].kind == SESSION_KIND_DAEMON &&
	    pins.pin[3].kind == SESSION_KIND_DAEMON,
	    "pin_share: each pin's kind from its isolation, the daemon's "
	    "with none");
	rescue_config(&cfg);
	cfg.image = NULL;
	cfg.name = "ab";
	cfg.session_uid = 500001;
	cfg.share = 1;
	ASSERT(!pins.bad && session_pin_ok(&cfg, &pins, errbuf,
	    sizeof(errbuf)) == 0 && session_share_peers(&cfg, &pins, errbuf,
	    sizeof(errbuf)) == 0 && strcmp(cfg.share_peers,
	    "ab:500001,vm1:500002") == 0,
	    "pin_share: a session in the share, taken with it, its sessions "
	    "named");
	cfg.share = 0;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "share") != NULL,
	    "pin_share: a session in the share, asked without it, refused");
	cfg.name = "vm2";
	cfg.session_uid = 500003;
	cfg.share = 1;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_share: a session never put in it, asked with it, refused");
	cfg.name = "vm3";
	cfg.session_uid = 500004;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_share: a session put out of it, asked with it, refused");
	cfg.share = 0;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0 &&
	    session_share_peers(&cfg, &pins, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.share_peers[0] == '\0',
	    "pin_share: a session not in it, taken without it, names none");
	pins.armed = 0;
	cfg.share = 1;
	ASSERT(session_share_peers(&cfg, &pins, errbuf, sizeof(errbuf)) ==
	    0 && cfg.share_peers[0] == '\0',
	    "pin_share: unarmed, none named");
	pins.armed = 1;
	(void)session_pin_line("session_share", "a,b", "1", &pins);
	ASSERT(session_share_peers(&cfg, &pins, errbuf, sizeof(errbuf)) ==
	    -1 && cfg.share_peers[0] == '\0',
	    "pin_share: a name with a comma is refused");
	memset(&pins, 0, sizeof(pins));
	pins.armed = 1;
	(void)session_pin_line("session_uid", "ab", "500001", &pins);
	(void)session_pin_line("session_share", "ab", "1", &pins);
	(void)session_pin_line("session_share", "nouid", "1", &pins);
	ASSERT(session_share_peers(&cfg, &pins, errbuf, sizeof(errbuf)) ==
	    -1 && cfg.share_peers[0] == '\0',
	    "pin_share: a session in it with no uid is refused, none named");
	memset(&pins, 0, sizeof(pins));
	pins.armed = 1;
	for (i = 0; i < 8; i++) {
		(void)snprintf(sel, sizeof(sel), "session-number-%zu", i);
		(void)session_pin_line("session_uid", sel, "500001", &pins);
		(void)session_pin_line("session_share", sel, "1", &pins);
	}
	ASSERT(session_share_peers(&cfg, &pins, errbuf, sizeof(errbuf)) ==
	    -1 && cfg.share_peers[0] == '\0',
	    "pin_share: more sessions than fit are refused, none named");
	PASS();
}

/*
 * The sealed config's pins (session_pin_line, session_pin_ok), fed as PID 1
 * feeds them from a slot's config: a container and a VM session on images
 * of their own, and a bare dom0's, a container on a rootfs and a daemon
 * with no uid.  Unarmed (swm-wl not PID 1: a byol or a bare wl), any
 * launch is the monitor's other checks'; armed, a launch as its pin
 * names it is taken, no image, home or uid included, and one on another
 * session's
 * image or home, another uid, a name the config does not give, refused;
 * a line not taken, or more sessions than the table, refuses them all.
 */
static void
test_pin_ok(void)
{
	static const char *const	line[][3] = {
	    { "session_image", "ab", SESSION_IMAGE_ROOT "/aaaa" },
	    { "session_home", "ab", SESSION_IMAGE_ROOT "/hhhh" },
	    { "session_uid", "ab", "500001" },
	    { "session_isolation", "vm1", "vm" },
	    { "session_image", "vm1", SESSION_IMAGE_ROOT "/vvvv" },
	    { "session_uid", "vm1", "500002" },
	    { "session_default", NULL, "ab" },
	    { "bind", "term", "MOD+Shift+Return" },
	    { "session_rootfs", "work", "/srv/rootfs" },
	    { "session_uid", "work", "500003" },
	    { "session_daemon", "d", "/usr/bin/scrotwmd" },
	    { "bar_enabled", NULL, "1" } };
	char				big[SESSION_PATH_MAX + 8];
	static struct session_pins	pins;
	struct session_config		cfg;
	char				errbuf[256], sel[16];
	size_t				i;

	TEST(pin_ok);
	memset(&pins, 0, sizeof(pins));
	for (i = 0; i < sizeof(line) / sizeof(line[0]); i++)
		(void)session_pin_line(line[i][0], line[i][1], line[i][2],
		    &pins);
	rescue_config(&cfg);
	cfg.name = "ab";
	cfg.image = SESSION_IMAGE_ROOT "/vvvv";
	ASSERT(pins.n == 4 && !pins.bad &&
	    session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_ok: unarmed, the pins judge nothing");
	pins.armed = 1;
	cfg.image = SESSION_IMAGE_ROOT "/aaaa";
	cfg.home = SESSION_IMAGE_ROOT "/hhhh";
	cfg.session_uid = 500001;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_ok: the container as its pin names it is taken");
	cfg.name = "VM1";
	cfg.image = SESSION_IMAGE_ROOT "/vvvv";
	cfg.home = NULL;
	cfg.session_uid = 500002;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_ok: the vm as its pin names it is taken, any case");
	/* A bare dom0's: a rootfs dir, no image; a daemon with no uid. */
	cfg.name = "work";
	cfg.image = NULL;
	cfg.rootfs = "/srv/rootfs";
	cfg.session_uid = 500003;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_ok: a container on a rootfs, no image or home, is taken");
	cfg.name = "d";
	cfg.rootfs = NULL;
	cfg.session_uid = 0;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == 0,
	    "pin_ok: a session with no image, home or uid is taken");
	cfg.session_uid = 500003;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_ok: that session on a uid it was not given is refused");
	cfg.image = SESSION_IMAGE_ROOT "/vvvv";
	cfg.name = "ab";
	cfg.home = SESSION_IMAGE_ROOT "/hhhh";
	cfg.session_uid = 500001;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "sealed config") != NULL,
	    "pin_ok: a session on another session's image is refused");
	cfg.name = "vm1";
	cfg.session_uid = 500002;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_ok: a session on another session's home is refused");
	cfg.home = NULL;
	cfg.session_uid = 500001;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_ok: a session on another uid is refused");
	cfg.name = "other";
	cfg.session_uid = 500002;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_ok: a session the sealed config does not name is refused");
	cfg.name = NULL;
	ASSERT(session_pin_ok(&cfg, &pins, errbuf, sizeof(errbuf)) == -1,
	    "pin_ok: a session with no name is refused");
	cfg.name = "vm1";
	(void)session_pin_line("session_uid", "vm2", "5x", &pins);
	ASSERT(pins.bad && session_pin_ok(&cfg, &pins, errbuf,
	    sizeof(errbuf)) == -1, "pin_ok: a uid not a number refuses all");
	for (i = 0; i < 5; i++) {
		static const char *const	bad[5] = { "", "4294967295",
		    "99999999999999999999", NULL, NULL };

		memset(&pins, 0, sizeof(pins));
		memset(big, 'a', sizeof(big) - 1);
		big[sizeof(big) - 1] = '\0';
		if (i < 3)
			(void)session_pin_line("session_uid", "vm1", bad[i],
			    &pins);
		else
			(void)session_pin_line(i == 3 ? "session_image" :
			    "session_home", "vm1", big, &pins);
		if (!pins.bad)
			break;
	}
	big[SESSION_NAME_MAX] = '\0';
	memset(&pins, 0, sizeof(pins));
	(void)session_pin_line("session_uid", big, "500001", &pins);
	ASSERT(i == 5 && pins.bad, "pin_ok: an empty, no-user or overflowing "
	    "uid, a path too long, a name too long are not taken");
	memset(&pins, 0, sizeof(pins));
	for (i = 0; i <= SESSION_PINS_MAX; i++) {
		(void)snprintf(sel, sizeof(sel), "s%zu", i);
		(void)session_pin_line("session_uid", sel, "500001", &pins);
	}
	ASSERT(pins.bad && pins.n == SESSION_PINS_MAX,
	    "pin_ok: more sessions than the table refuses all");
	PASS();
}

/*
 * The monitor's rescue authority (session_rescue_ok): no rescue world, and
 * every session is as it was, power cleared; a rescue world, and only a
 * container of its name is admitted, given root, no seccomp and the host's
 * network; any other session is refused beside it.  What runs as root is
 * pinned: each thing the compositor could choose instead -- custom exec,
 * another program, no image, a share, another mount or the resolver's
 * read-write -- is refused, the power not given.
 */
static void
test_rescue_ok(void)
{
	static const char *const argv[] = { "sh", NULL };
	struct session_config	 cfg;
	char			 errbuf[256];
	int			 i;

	TEST(rescue_ok);
	rescue_config(&cfg);
	cfg.run_uid = cfg.run_gid = SESSION_UID_FLOOR;
	cfg.seccomp = SESSION_SECCOMP_BASIC;
	cfg.rescue = 1;
	ASSERT(session_rescue_ok(&cfg, "", errbuf, sizeof(errbuf)) == 0 &&
	    session_rescue_ok(&cfg, NULL, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.rescue == 0 && cfg.run_uid == SESSION_UID_FLOOR &&
	    cfg.seccomp == SESSION_SECCOMP_BASIC &&
	    cfg.net == SESSION_NET_NONE,
	    "rescue_ok: no rescue world, no power, nothing changed");
	ASSERT(session_rescue_ok(&cfg, "rescue", errbuf, sizeof(errbuf)) ==
	    0 && cfg.rescue == 1 && cfg.run_uid == 0 && cfg.run_gid == 0 &&
	    cfg.seccomp == SESSION_SECCOMP_NONE &&
	    cfg.net == SESSION_NET_HOST,
	    "rescue_ok: its container is root, no seccomp, host network");
	rescue_config(&cfg);
	cfg.nmounts = 0;
	ASSERT(session_rescue_ok(&cfg, "rescue", errbuf, sizeof(errbuf)) ==
	    0 && cfg.rescue == 1,
	    "rescue_ok: with no resolver bind, admitted too");
	rescue_config(&cfg);
	cfg.name = "other";
	ASSERT(session_rescue_ok(&cfg, "rescue", errbuf, sizeof(errbuf)) ==
	    -1 && cfg.rescue == 0 && strstr(errbuf, "alone") != NULL,
	    "rescue_ok: another session beside it is refused");
	cfg.name = "rescue";
	cfg.kind = SESSION_KIND_VM;
	ASSERT(session_rescue_ok(&cfg, "rescue", errbuf, sizeof(errbuf)) ==
	    -1 && cfg.rescue == 0,
	    "rescue_ok: a vm of its name is refused");
	cfg.kind = SESSION_KIND_DAEMON;
	ASSERT(session_rescue_ok(&cfg, "rescue", errbuf, sizeof(errbuf)) ==
	    -1 && cfg.rescue == 0,
	    "rescue_ok: a plain daemon of its name is refused");

	/* Each shape but the one: refused, and no power. */
	for (i = 0; i < 8; i++) {
		rescue_config(&cfg);
		switch (i) {
		case 0:
			cfg.argv = argv;
			break;
		case 1:
			cfg.daemon_path = "/bin/sh";
			break;
		case 2:
			cfg.image = NULL;
			cfg.rootfs = "/";
			break;
		case 3:
			cfg.share = 1;
			break;
		case 4:
			cfg.mounts[0].flags = SESSION_MOUNT_RW;
			break;
		case 5:
			cfg.mounts[0].src = "/run/x";
			break;
		case 6:
			cfg.mounts[0].dst = SESSION_AGENT_PATH;
			break;
		case 7:
			cfg.mounts[1] = cfg.mounts[0];
			cfg.nmounts = 2;
			break;
		}
		if (session_rescue_ok(&cfg, "rescue", errbuf,
		    sizeof(errbuf)) != -1 || cfg.rescue != 0 ||
		    strstr(errbuf, "nothing more") == NULL) {
			printf("(shape %d) ", i);
			FAIL("rescue_ok: a shape the compositor chose is "
			    "admitted");
		}
	}
	PASS();
}

/*
 * The capability drops with a mask kept (session_caps.h): a root child
 * that runs both, back to back, keeping CAP_NET_ADMIN -- the net VM's
 * agent -- ends with it alone in its permitted, effective and bounding
 * sets, nothing inheritable, no_new_privs set; kept nothing, it ends
 * with none.  Kept through an exec by a child that is not root, as the
 * screen's vmm-gfx keeps CAP_SYS_NICE (session_caps_ambient, in place of
 * phase 2 after the uid change): it inheritable and ambient as well.
 * Read from /proc/self/status in the child, which reports by its exit
 * status.
 */
static int
caps_child(uint64_t keep, int amb)
{
	char		 line[128];
	FILE		*f;
	unsigned long long v;
	int		 bad = 0, seen = 0;

	if (session_caps_drop_phase1(keep) != 0)
		return (2);
	if (amb && (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 ||
	    setgid(65534) != 0 || setuid(65534) != 0 ||
	    session_caps_ambient(keep) != 0))
		return (2);
	if (!amb && session_caps_drop_phase2(keep) != 0)
		return (2);
	if ((f = fopen("/proc/self/status", "re")) == NULL)
		return (3);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "CapPrm: %llx", &v) == 1 ||
		    sscanf(line, "CapEff: %llx", &v) == 1 ||
		    sscanf(line, "CapBnd: %llx", &v) == 1) {
			bad |= v != keep;
			seen++;
		} else if (sscanf(line, "CapInh: %llx", &v) == 1 ||
		    sscanf(line, "CapAmb: %llx", &v) == 1) {
			bad |= v != (amb ? keep : 0);
			seen++;
		} else if (sscanf(line, "NoNewPrivs: %llu", &v) == 1) {
			bad |= v != 1;
			seen++;
		}
	}
	(void)fclose(f);
	return (bad || seen != 6 ? 1 : 0);
}

static void
test_caps_keep(void)
{
	/* NET_ADMIN; none; SYS_NICE through an exec, not root. */
	static const uint64_t	keeps[] = { 1ULL << 12, 0, 1ULL << 23 };
	pid_t			pid;
	size_t			i;
	int			st;

	tests_run++;
	if (geteuid() != 0)
		SKIP("caps keep: not root");
	for (i = 0; i < sizeof(keeps) / sizeof(keeps[0]); i++) {
		if ((pid = fork()) == -1)
			FAIL("caps keep: fork");
		if (pid == 0)
			exit(caps_child(keeps[i], i == 2));
		ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
		    WEXITSTATUS(st) == 0, i == 0 ? "caps keep: CAP_NET_ADMIN "
		    "alone, permitted, effective, bounding; none inheritable" :
		    i == 1 ? "caps keep: nothing kept, nothing left" :
		    "caps keep: CAP_SYS_NICE alone, not root, inheritable "
		    "and ambient too");
	}
	tests_passed++;
	printf("PASS: caps keep: one capability kept, or none, or through "
	    "an exec\n");
}

/*
 * The store's one time (session_store_stamp): each regular file in it is
 * given the store's modify time, access and modify, and the store its own
 * access time the same; a link is not followed (its target keeps its
 * times), a directory in it is not touched, and an fd not a directory is
 * refused.  Time travel's tt/, a session's directory in it and its point
 * take the one time too.
 */
static void
test_store_stamp(void)
{
	char		 dir[] = "/tmp/stamptest.XXXXXX", p[256], out[] =
			    "/tmp/stampout.XXXXXX";
	struct timespec	 anchor[2] = {
			    { 1790000000, 0 }, { 1790000000, 0 } };
	struct timespec	 moved[2] = {
			    { 1790000777, 5 }, { 1790000999, 7 } };
	struct stat	 sa, sb, so, sd, ss;
	int		 dfd, ofd, ok;

	TEST(store_stamp);
	if (mkdtemp(dir) == NULL || (ofd = mkstemp(out)) < 0)
		FAIL("store_stamp: temp");
	(void)close(ofd);
	(void)snprintf(p, sizeof(p), "%s/a", dir);
	(void)close(open(p, O_WRONLY | O_CREAT, 0600));
	(void)utimensat(AT_FDCWD, p, moved, 0);
	(void)snprintf(p, sizeof(p), "%s/b", dir);
	(void)close(open(p, O_WRONLY | O_CREAT, 0600));
	(void)snprintf(p, sizeof(p), "%s/l", dir);
	(void)symlink(out, p);
	(void)utimensat(AT_FDCWD, out, moved, 0);
	(void)snprintf(p, sizeof(p), "%s/d", dir);
	(void)mkdir(p, 0700);
	(void)utimensat(AT_FDCWD, p, moved, 0);
	(void)snprintf(p, sizeof(p), "%s/tt", dir);
	(void)mkdir(p, 0700);
	(void)snprintf(p, sizeof(p), "%s/tt/s", dir);
	(void)mkdir(p, 0700);
	(void)snprintf(p, sizeof(p), "%s/tt/s/20261028T11Z", dir);
	(void)close(open(p, O_WRONLY | O_CREAT, 0600));
	(void)utimensat(AT_FDCWD, p, moved, 0);
	(void)snprintf(p, sizeof(p), "%s/tt/s", dir);
	(void)utimensat(AT_FDCWD, p, moved, 0);
	(void)snprintf(p, sizeof(p), "%s/tt", dir);
	(void)utimensat(AT_FDCWD, p, moved, 0);
	/* Last, as the installer does: the store's own time. */
	(void)utimensat(AT_FDCWD, dir, anchor, 0);
	dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ok = dfd >= 0 && session_store_stamp(dfd) == 0;
	(void)snprintf(p, sizeof(p), "%s/a", dir);
	ok = ok && stat(p, &sa) == 0;
	(void)snprintf(p, sizeof(p), "%s/b", dir);
	ok = ok && stat(p, &sb) == 0 && stat(out, &so) == 0;
	(void)snprintf(p, sizeof(p), "%s/d", dir);
	ok = ok && stat(p, &sd) == 0 && fstat(dfd, &ss) == 0;
#define AT(s, t)	((s).st_atim.tv_sec == (t).tv_sec && \
			    (s).st_atim.tv_nsec == (t).tv_nsec && \
			    (s).st_mtim.tv_sec == (t).tv_sec && \
			    (s).st_mtim.tv_nsec == (t).tv_nsec)
	ok = ok && AT(sa, anchor[0]) && AT(sb, anchor[0]) &&
	    AT(ss, anchor[0]) &&
	    so.st_mtim.tv_sec == moved[1].tv_sec &&
	    sd.st_mtim.tv_sec == moved[1].tv_sec;
	(void)snprintf(p, sizeof(p), "%s/tt", dir);
	ok = ok && stat(p, &sa) == 0 && AT(sa, anchor[0]);
	(void)snprintf(p, sizeof(p), "%s/tt/s", dir);
	ok = ok && stat(p, &sa) == 0 && AT(sa, anchor[0]);
	(void)snprintf(p, sizeof(p), "%s/tt/s/20261028T11Z", dir);
	ok = ok && stat(p, &sa) == 0 && AT(sa, anchor[0]);
#undef AT
	/*
	 * A rescue write (place open's .part renamed in, place init's
	 * record): the store's mtime is now's; the stamp after gives every
	 * file the one time still, never the write's (the points before it
	 * would go missing from every lister).
	 */
	if (ok) {
		char	q[256];

		(void)snprintf(p, sizeof(p), "%s/c.part", dir);
		(void)snprintf(q, sizeof(q), "%s/c", dir);
		(void)close(open(p, O_WRONLY | O_CREAT, 0600));
		ok = rename(p, q) == 0 && session_store_stamp(dfd) == 0 &&
		    stat(q, &sa) == 0 && fstat(dfd, &ss) == 0 &&
		    sa.st_mtim.tv_sec == anchor[0].tv_sec &&
		    ss.st_mtim.tv_sec == anchor[0].tv_sec;
		(void)unlink(q);
	}
	if (dfd >= 0)
		(void)close(dfd);
	/* Not a directory: refused. */
	ofd = open(out, O_RDONLY | O_CLOEXEC);
	ok = ok && ofd >= 0 && session_store_stamp(ofd) == -1;
	if (ofd >= 0)
		(void)close(ofd);
	(void)snprintf(p, sizeof(p), "%s/a", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/b", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/l", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/d", dir);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/tt/s/20261028T11Z", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/tt/s", dir);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/tt", dir);
	(void)rmdir(p);
	(void)rmdir(dir);
	(void)unlink(out);
	ASSERT(ok, "store_stamp: a file off the store's time, a link "
	    "followed, a directory touched, tt/ or a point in it off the "
	    "store's time, or a non-directory taken");
	PASS();
}

/*
 * The restart wait: base after the first end, doubled for each after,
 * capped at max; the count stops at 32 so a long run of ends neither
 * wraps it nor shifts past 64 bits.
 */
static void
test_backoff(void)
{
	unsigned	fails = 0;
	uint64_t	w = 0;
	int		i;

	tests_run++;
	ASSERT(session_backoff(&fails, 1000, 64000) == 1000 && fails == 1,
	    "backoff: the first end waits base");
	ASSERT(session_backoff(&fails, 1000, 64000) == 2000 && fails == 2,
	    "backoff: the second doubles it");
	for (i = 0; i < 10; i++)
		w = session_backoff(&fails, 1000, 64000);
	ASSERT(w == 64000, "backoff: capped at max");
	for (i = 0; i < 100; i++)
		w = session_backoff(&fails, 1000, UINT64_MAX);
	ASSERT(fails == 32 && w == 1000ULL << 31,
	    "backoff: the count stops at 32, no wrap and no long shift");
	fails = 0;
	ASSERT(session_backoff(&fails, 5000, 300000) == 5000,
	    "backoff: a reset count starts at base again");
	tests_passed++;
	printf("PASS: backoff: base, doubling, cap, 32\n");
}

/*
 * The exec gate (session_exec_open): a session daemon must be a plain
 * regular file with no setuid/setgid bit, reached with no final-symlink
 * follow.  A compositor that named a setuid-root binary as daemon_path
 * would regain root across the flip; this refuses it.  What it returns is
 * the file it checked, close-on-exec: a VM execs that descriptor.
 * Testable as one uid: the owner may set the setuid bit on its own file.
 */
static void
test_exec_open(void)
{
	char	dir[] = "/tmp/swmexec-XXXXXX";
	char	plain[PATH_MAX], suid[PATH_MAX], link[PATH_MAX], sub[PATH_MAX];

	tests_run++;
	if (mkdtemp(dir) == NULL)
		FAIL("exec: mkdtemp");
	snprintf(plain, sizeof(plain), "%s/plain", dir);
	snprintf(suid, sizeof(suid), "%s/suid", dir);
	snprintf(link, sizeof(link), "%s/link", dir);
	snprintf(sub, sizeof(sub), "%s/sub", dir);
	if (write_file(plain, "#!/bin/sh\n", 0755) != 0 ||
	    write_file(suid, "#!/bin/sh\n", 0755) != 0)
		FAIL("exec: write files");

	/* A plain regular executable is accepted, as the file checked. */
	{
		struct stat	a, b;
		int		fd;

		fd = session_exec_open(plain);
		ASSERT(fd >= 0, "exec: a plain regular file is ok");
		ASSERT(fd >= 0 && fstat(fd, &a) == 0 && stat(plain, &b) == 0 &&
		    a.st_dev == b.st_dev && a.st_ino == b.st_ino,
		    "exec: the descriptor is the file checked");
		ASSERT(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
		    "exec: the descriptor is close-on-exec");
		if (fd >= 0)
			(void)close(fd);
	}

	/* A setuid file is refused -- the whole point. */
	if (chmod(suid, 04755) != 0)
		FAIL("exec: chmod setuid");
	ASSERT(session_exec_open(suid) == -1,
	    "exec: a setuid daemon_path is refused");

	/* A symlink to a good file is refused (O_NOFOLLOW). */
	if (symlink(plain, link) != 0)
		FAIL("exec: symlink");
	ASSERT(session_exec_open(link) == -1,
	    "exec: a symlinked daemon_path is refused");

	/* A directory and a missing path are refused. */
	if (mkdir(sub, 0755) != 0)
		FAIL("exec: mkdir");
	ASSERT(session_exec_open(sub) == -1, "exec: a directory is refused");
	ASSERT(session_exec_open("/nonexistent/daemon") == -1,
	    "exec: a missing daemon_path is refused");

	unlink(plain);
	unlink(suid);
	unlink(link);
	rmdir(sub);
	rmdir(dir);
	tests_passed++;
	printf("PASS: exec: the daemon exec gate refuses setuid and symlinks\n");
}

/*
 * The share gate (session_share_open): the monitor opens share_dir as
 * root, so it must refuse anything a session could have made -- a
 * directory it owns, or one whose group it could chgrp -- and follow no
 * final symlink.  The canary is the last case: a session's own setgid
 * dir with the right group is still refused because it is not root's.
 * The happy path (a root-owned dir) needs root, so it is not tested
 * here; every refusal here is one uid.
 */
static void
test_share_open(void)
{
	struct session_config	cfg;
	struct stat		st;
	char			dir[] = "/tmp/swmshare-XXXXXX";
	char			sub[PATH_MAX], link[PATH_MAX], file[PATH_MAX];
	char			errbuf[256];
	gid_t			dgid;
	int			before;

	tests_run++;
	if (mkdtemp(dir) == NULL)
		FAIL("share: mkdtemp");
	if (stat(dir, &st) != 0)
		FAIL("share: stat");
	dgid = st.st_gid;		/* the gid a session's dir would carry */
	before = open_fds();

	default_config(&cfg);
	cfg.share_dir = dir;

	/* Not setgid: refused before anything else about it matters. */
	if (chmod(dir, 0755) != 0)
		FAIL("share: chmod 0755");
	cfg.share_gid = dgid;
	ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not setgid") != NULL && open_fds() == before,
	    "share: a non-setgid dir is refused");

	/* Setgid but the wrong group: refused as not share_gid. */
	if (chmod(dir, 02755) != 0)
		FAIL("share: chmod setgid");
	cfg.share_gid = dgid + 1;		/* deliberately not the dir's */
	ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not share_gid") != NULL && open_fds() == before,
	    "share: a setgid dir with the wrong group is refused");

	/*
	 * The canary: setgid AND the right group, but owned by the session
	 * user, not root.  A session must not pass its own directory off as
	 * the shared one -- ownership is what makes the share the monitor's.
	 */
	cfg.share_gid = dgid;
	if (geteuid() != 0) {
		ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "not root") != NULL && open_fds() == before,
		    "share: a non-root-owned dir is refused, even with the "
		    "right group");
	} else {
		printf("  (running as root; non-root-owner refusal not "
		    "exercised here)\n");
	}

	/* A symlinked share_dir is refused (O_NOFOLLOW | O_DIRECTORY). */
	snprintf(sub, sizeof(sub), "%s/real", dir);
	if (mkdir(sub, 02755) != 0)
		FAIL("share: mkdir real");
	snprintf(link, sizeof(link), "%s/link", dir);
	if (symlink(sub, link) != 0)
		FAIL("share: symlink");
	cfg.share_dir = link;
	ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "cannot open") != NULL && open_fds() == before,
	    "share: a symlinked share_dir is refused");

	/* A non-directory is refused (O_DIRECTORY). */
	snprintf(file, sizeof(file), "%s/file", dir);
	if (write_file(file, "x\n", 0644) != 0)
		FAIL("share: write file");
	cfg.share_dir = file;
	ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    open_fds() == before,
	    "share: a non-directory share_dir is refused");

	unlink(link);
	unlink(file);
	rmdir(sub);
	rmdir(dir);
	tests_passed++;
	printf("PASS: share: the share_dir gate refuses non-root, wrong-group, "
	    "symlink\n");
}

static void
test_flip_helpers(void)
{
	struct session_config	cfg;
	char			*envp[SESSION_ENVP_MAX];
	char			 path[] = "PATH=/p";
	char			 xdg[] = "XDG_RUNTIME_DIR=/owned";
	int			 i, npath, nxdg;

	tests_run++;

	/* The run_uid flip decision: a container and a vm yes, a daemon no. */
	ASSERT(session_runs_as_own_uid(SESSION_KIND_CONTAINER, 500001),
	    "flip: a container with a uid runs as its own");
	ASSERT(!session_runs_as_own_uid(SESSION_KIND_CONTAINER, 0),
	    "flip: a container with no uid does not");
	ASSERT(session_runs_as_own_uid(SESSION_KIND_VM, 500001),
	    "flip: a vm's host side runs as its own uid");
	ASSERT(!session_runs_as_own_uid(SESSION_KIND_VM, 0),
	    "flip: a vm with no uid does not");
	ASSERT(!session_runs_as_own_uid(SESSION_KIND_DAEMON, 500001),
	    "flip: a plain daemon runs as the compositor");

	/* No caller XDG: the owned default is used, PATH is ours. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.envp[0] = "FOO=bar";
	cfg.nenvp = 1;
	child_build_envp(&cfg, envp, path, xdg);
	ASSERT(strcmp(envp[0], "PATH=/p") == 0 &&
	    strcmp(envp[1], "XDG_RUNTIME_DIR=/owned") == 0 &&
	    strcmp(envp[2], "FOO=bar") == 0 && envp[3] == NULL,
	    "envp: the owned XDG is used when the caller sets none");

	/* Caller XDG wins; caller PATH is dropped; no duplicate of either. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.envp[0] = "PATH=/caller";
	cfg.envp[1] = "XDG_RUNTIME_DIR=/caller";
	cfg.envp[2] = "BAZ=1";
	cfg.nenvp = 3;
	child_build_envp(&cfg, envp, path, xdg);
	npath = nxdg = 0;
	for (i = 0; envp[i] != NULL; i++) {
		if (strncmp(envp[i], "PATH=", 5) == 0)
			npath++;
		if (strncmp(envp[i], "XDG_RUNTIME_DIR=", 16) == 0)
			nxdg++;
	}
	ASSERT(npath == 1 && nxdg == 1 && strcmp(envp[0], "PATH=/p") == 0 &&
	    strcmp(envp[1], "XDG_RUNTIME_DIR=/caller") == 0,
	    "envp: caller XDG wins, exactly one PATH and one XDG");

	/* A daemon's env is its caller's: no SHELL or LANG made up. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.envp[0] = "FOO=bar";
	cfg.nenvp = 1;
	child_build_envp(&cfg, envp, path, xdg);
	ASSERT(strcmp(envp[2], "FOO=bar") == 0 && envp[3] == NULL,
	    "envp: a daemon gets no SHELL or LANG default");

	/* A container with no SHELL and no LANG gets both defaults. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.envp[0] = "FOO=bar";
	cfg.nenvp = 1;
	child_build_envp(&cfg, envp, path, xdg);
	ASSERT(strcmp(envp[2], "FOO=bar") == 0 &&
	    strcmp(envp[3], "SHELL=" SESSION_DEFAULT_SHELL) == 0 &&
	    strcmp(envp[4], "LANG=" SESSION_DEFAULT_LANG) == 0 &&
	    envp[5] == NULL,
	    "envp: a container with no SHELL or LANG gets the defaults");

	/* The config's SHELL wins, once. */
	cfg.envp[1] = "SHELL=/bin/loksh";
	cfg.nenvp = 2;
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "SHELL=", 6) == 0)
			npath++;
	ASSERT(npath == 1 && strcmp(envp[3], "SHELL=/bin/loksh") == 0,
	    "envp: the config's SHELL wins, and only once");

	/* The config's LANG wins, once. */
	cfg.envp[2] = "LANG=en_US.UTF-8";
	cfg.nenvp = 3;
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "LANG=", 5) == 0)
			npath++;
	ASSERT(npath == 1 && strcmp(envp[4], "LANG=en_US.UTF-8") == 0,
	    "envp: the config's LANG wins, and only once");

	/* A container with a home and no HOME gets /home/<name>. */
	cfg.name = "ab";
	cfg.home = "/swmdata/images/ab.home";
	cfg.envp[2] = "BAZ=1";
	cfg.nenvp = 3;
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strcmp(envp[i], "HOME=/home/ab") == 0)
			npath++;
	ASSERT(npath == 1, "envp: a home and no HOME gets HOME=/home/<name>");
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "HOME=", 5) == 0)
			npath++;
	ASSERT(npath == 1, "envp: one HOME, no more");
	/* The config's own HOME=/home/<name> is kept, once. */
	cfg.envp[2] = "HOME=/home/ab";
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "HOME=", 5) == 0)
			npath++;
	ASSERT(npath == 1 && strcmp(envp[4], "HOME=/home/ab") == 0,
	    "envp: the config's HOME is kept, and only once");
	/* A daemon with a home field gets no HOME made up. */
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.envp[2] = "BAZ=1";
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "HOME=", 5) == 0)
			npath++;
	ASSERT(npath == 0, "envp: only a container gets a home's HOME");
	cfg.kind = SESSION_KIND_CONTAINER;
	/* No home: no HOME is made up. */
	cfg.home = NULL;
	cfg.envp[2] = "BAZ=1";
	child_build_envp(&cfg, envp, path, xdg);
	for (i = npath = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "HOME=", 5) == 0)
			npath++;
	ASSERT(npath == 0, "envp: a session with no home gets no HOME");

	/* A full caller env still fits with every default added. */
	cfg.home = "/swmdata/images/ab.home";
	for (i = 0; i < SESSION_ENV_MAX; i++)
		cfg.envp[i] = "X=1";
	cfg.nenvp = SESSION_ENV_MAX;
	child_build_envp(&cfg, envp, path, xdg);
	ASSERT(envp[SESSION_ENVP_MAX - 2] != NULL &&
	    envp[SESSION_ENVP_MAX - 1] == NULL,
	    "envp: a full env plus PATH, XDG, SHELL, LANG and HOME fits");

	tests_passed++;
	printf("PASS: run_uid flip helpers\n");
}

/*
 * A VM's NIC modes, nat and switch, share their rules: a VM's alone, and
 * a session_uid inside the /30 index space.  Every row runs for both.
 */
static void
test_validate_net_nic(void)
{
	static const struct {
		int		 net;
		int		 kind;
		uid_t		 uid;
		const char	*err;		/* NULL: accepted */
	} t[] = {
		{ SESSION_NET_NAT, SESSION_KIND_VM, SESSION_UID_FLOOR, NULL },
		{ SESSION_NET_SWITCH, SESSION_KIND_VM, SESSION_UID_FLOOR,
		    NULL },
		{ SESSION_NET_NAT, SESSION_KIND_DAEMON, SESSION_UID_FLOOR,
		    "net nat is only valid for a VM or a container session" },
		{ SESSION_NET_SWITCH, SESSION_KIND_DAEMON, SESSION_UID_FLOOR,
		    "net switch is only valid for a VM or a container "
		    "session" },
		/* A container's nat (byol's veth), or its switch's tap. */
		{ SESSION_NET_NAT, SESSION_KIND_CONTAINER, SESSION_UID_FLOOR,
		    NULL },
		{ SESSION_NET_SWITCH, SESSION_KIND_CONTAINER, SESSION_UID_FLOOR,
		    NULL },
		/*
		 * A container's nat is a path the monitor picks: on the
		 * switch its tag's /30, so any uid; on byol its uid's,
		 * judged at the open (test_net_open_switch).
		 */
		{ SESSION_NET_NAT, SESSION_KIND_CONTAINER, NET_TAP_MAX_INDEX,
		    NULL },
		{ SESSION_NET_SWITCH, SESSION_KIND_CONTAINER, NET_TAP_MAX_INDEX,
		    NULL },
		{ SESSION_NET_NAT, SESSION_KIND_VM, NET_TAP_MAX_INDEX - 1,
		    NULL },
		{ SESSION_NET_SWITCH, SESSION_KIND_VM, NET_TAP_MAX_INDEX - 1,
		    NULL },
		{ SESSION_NET_NAT, SESSION_KIND_VM, NET_TAP_MAX_INDEX,
		    "too large for nat networking" },
		/* A switch guest's /30 is its tag's: its uid is no index. */
		{ SESSION_NET_SWITCH, SESSION_KIND_VM, NET_TAP_MAX_INDEX,
		    NULL },
		{ 0, SESSION_KIND_VM, SESSION_UID_FLOOR, "invalid net policy" },
		{ -1, SESSION_KIND_VM, SESSION_UID_FLOOR,
		    "invalid net policy" },
		{ SESSION_NET_TRUNK + 1, SESSION_KIND_VM, SESSION_UID_FLOOR,
		    "invalid net policy" },
		/* The trunk is the monitor's: its name and uid, or refused. */
		{ SESSION_NET_TRUNK, SESSION_KIND_VM, SESSION_UID_FLOOR,
		    "net trunk is the monitor's net VM alone" },
		{ SESSION_NET_TRUNK, SESSION_KIND_VM, NET_TRUNK_UID,
		    "net trunk is the monitor's net VM alone" },
	};
	struct session_config	cfg;
	char			errbuf[256], msg[400];
	size_t			i;
	int			rv;

	TEST(validate_net_nic);
	/* The trunk's own name and uid pass, as a VM only. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.net = SESSION_NET_TRUNK;
	cfg.name = NET_TRUNK_NAME;
	cfg.session_uid = NET_TRUNK_UID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	cfg.kind = SESSION_KIND_CONTAINER;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "monitor's net VM alone") != NULL,
	    "the trunk as a container: refused");
	cfg.kind = SESSION_KIND_VM;
	cfg.net = SESSION_NET_SWITCH;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "the trunk's name and uid without the trunk's mode: refused");
	ASSERT(session_uid_ok(NET_TRUNK_UID, NULL, SESSION_KIND_VM, NULL,
	    0, errbuf, sizeof(errbuf)) == -1,
	    "no CREATE may name the trunk's uid (session_uid_ok)");
	/* A NIC measure's name and uid pass; crossed with the trunk's not. */
	cfg.net = SESSION_NET_TRUNK;
	cfg.name = NET_NICM_NAME;
	cfg.session_uid = NET_NICM_UID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	cfg.session_uid = NET_TRUNK_UID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "a measure's name with the trunk's uid: refused");
	cfg.name = NET_TRUNK_NAME;
	cfg.session_uid = NET_NICM_UID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "the trunk's name with a measure's uid: refused");
	ASSERT(session_uid_ok(NET_NICM_UID, NULL, SESSION_KIND_VM, NULL,
	    0, errbuf, sizeof(errbuf)) == -1,
	    "no CREATE may name a measure's uid (session_uid_ok)");
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		default_config(&cfg);
		cfg.kind = t[i].kind;
		cfg.net = t[i].net;
		cfg.session_uid = t[i].uid;
		if (t[i].kind == SESSION_KIND_VM)
			cfg.name = "vm";
		errbuf[0] = '\0';
		rv = session_config_validate(&cfg, errbuf, sizeof(errbuf));
		(void)snprintf(msg, sizeof(msg),
		    "row %zu: net %d kind %d uid %u: %s", i, t[i].net,
		    t[i].kind, (unsigned)t[i].uid, errbuf);
		if (t[i].err == NULL)
			ASSERT(rv == 0, msg);
		else
			ASSERT(rv == -1 && strstr(errbuf, t[i].err) != NULL,
			    msg);
	}
	PASS();
}

/*
 * In a child: session_net_open on a switch VM whose pair cannot be made
 * -- how 0: no descriptor is free (EMFILE); how 1: the first end's
 * setsockopt fails ENOPROTOOPT, as a kernel before 6.16 fails it, after
 * socketpair took two.  Exit 0 when it returned -1 with errbuf saying
 * so, set no field -- stale values in the config go -- and left the
 * descriptors it took closed.  exit, not _exit: the child's coverage is
 * kept.
 */
static int
net_open_fails(int how)
{
	struct session_config	cfg;
	struct rlimit		rl, low;
	char			errbuf[256];
	pid_t			pid;
	int			lowest, ok, status = -1;

	(void)fflush(stdout);	/* or the child's exit prints it twice */
	pid = fork();
	if (pid == 0) {
		default_config(&cfg);
		cfg.kind = SESSION_KIND_VM;
		cfg.name = "vm";
		cfg.net = SESSION_NET_SWITCH;
		cfg.net_tag = 1;
		cfg.session_uid = 500042;
		cfg.net_fd = cfg.net_port = 77;
		(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
		lowest = open("/dev/null", O_RDONLY | O_CLOEXEC);
		ok = lowest > STDERR_FILENO && close(lowest) == 0 &&
		    getrlimit(RLIMIT_NOFILE, &rl) == 0;
		if (how == 0) {
			/* The soft limit only, raised again before exit. */
			low = rl;
			low.rlim_cur = (rlim_t)lowest;
			ok = ok && setrlimit(RLIMIT_NOFILE, &low) == 0;
		} else
			ok = ok && fcntl(lowest + 1, F_GETFD) == -1 &&
			    fail_on(lowest, -1) == 0;
		errbuf[0] = '\0';
		ok = ok &&
		    session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "cannot make a port") != NULL &&
		    (how == 0 || strstr(errbuf, "Linux 6.16") != NULL) &&
		    cfg.net_fd == 0 && cfg.net_port == 0 &&
		    cfg.net_ip[0] == '\0';
		if (how == 0)
			(void)setrlimit(RLIMIT_NOFILE, &rl);
		/* What it took is closed; how 0 could take nothing. */
		ok = ok && fcntl(lowest, F_GETFD) == -1 &&
		    (how == 0 || fcntl(lowest + 1, F_GETFD) == -1);
		exit(ok ? 0 : 1);
	}
	return (pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * The floor: privsep does not start without the sync channel.  In a child, as
 * root: the helper wire takes the two lowest free descriptors and the sync
 * pair's first end the third, whose setsockopt fails ENOPROTOOPT, as a kernel
 * before 6.16 fails it.  privsep_init returns -1, says why on stderr, forks
 * nothing, and leaves nothing open.  Its stderr goes to a file the
 * parent reads back.  The child runs in a mount namespace of its own,
 * with its own /run, so a privsep_init that forks anyway touches
 * nothing of the host's; the alarm ends that monitor, which never
 * returns.
 */
static void
test_privsep_no_sync_pair(void)
{
	struct passwd	*pw;
	char		 id[16], errpath[] = "/tmp/privsep-log-XXXXXX",
			 said[1024];
	ssize_t		 n;
	pid_t		 pid, self;
	int		 a, b, c, fd, ok, status = -1;

	TEST(privsep_no_sync_pair);
	if (geteuid() != 0)
		SKIP("not root");
	if ((fd = mkstemp(errpath)) == -1)
		FAIL("privsep: mkstemp");
	(void)fflush(stdout);	/* or the child's exit prints it twice */
	pid = fork();
	if (pid == 0) {
		if (dup2(fd, STDERR_FILENO) == -1)
			exit(1);
		(void)close(fd);
		/*
		 * A privsep_init that goes on past the pair makes this child
		 * a root monitor, which replaces the seat socket in /run and
		 * removes it on its way out: give it a /run of its own.
		 */
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount("tmpfs", "/run", "tmpfs", 0, NULL) != 0)
			exit(1);
		/* Under sudo these are set; as root, drop to nobody. */
		pw = getpwnam("nobody");
		if (getenv("SUDO_UID") == NULL && pw != NULL) {
			(void)snprintf(id, sizeof(id), "%u",
			    (unsigned)pw->pw_uid);
			(void)setenv("SUDO_UID", id, 1);
			(void)snprintf(id, sizeof(id), "%u",
			    (unsigned)pw->pw_gid);
			(void)setenv("SUDO_GID", id, 1);
		}
		a = open("/dev/null", O_RDONLY | O_CLOEXEC);
		b = open("/dev/null", O_RDONLY | O_CLOEXEC);
		c = open("/dev/null", O_RDONLY | O_CLOEXEC);
		ok = a > STDERR_FILENO && b == a + 1 && c == b + 1 &&
		    close(a) == 0 && close(b) == 0 && close(c) == 0 &&
		    fail_on(c, -1) == 0;
		(void)alarm(10);
		self = getpid();
		ok = ok && privsep_init() == -1 && getpid() == self &&
		    privsep_sync_fd == -1 &&
		    fcntl(a, F_GETFD) == -1 && fcntl(b, F_GETFD) == -1 &&
		    fcntl(c, F_GETFD) == -1 &&
		    waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD;
		/*
		 * The verdict is this line, not the exit status: a monitor
		 * forked here exits 0 when its compositor does.  Only the
		 * process that called privsep_init writes it: after a fork
		 * the one that returns is the compositor, which has no
		 * child either, so ECHILD alone would not tell.
		 */
		if (ok)
			fprintf(stderr, "verdict: -1, nothing forked\n");
		exit(ok ? 0 : 1);
	}
	ok = pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0;
	n = pread(fd, said, sizeof(said) - 1, 0);
	said[n > 0 ? n : 0] = '\0';
	(void)close(fd);
	(void)unlink(errpath);
	ASSERT(ok && strstr(said, "verdict: -1, nothing forked\n") != NULL,
	    "privsep: no sync pair: -1, nothing forked, nothing open");
	ASSERT(strstr(said, "privsep: no sync channel (SO_PASSRIGHTS needs "
	    "Linux 6.16)") != NULL, "privsep: no sync pair: says why");
	PASS();
}

/*
 * A switch VM's NIC: session_net_open makes a port pair -- the client end
 * in net_fd, the switch end in net_port -- with the plan's ip=, and no
 * tap, so it needs no privilege.  The pair's own properties are
 * test_net_switch's; here the contract is that the two ends are one link,
 * that the switch takes its end, and that nothing is left on any path.
 */
static void
test_net_open_switch(void)
{
	/* A container's port is its tap: test_ct_port_made. */
	static const int	kinds[] = { SESSION_KIND_DAEMON };
	struct session_config	cfg;
	struct net_switch	sw;
	struct net_tap		nt;
	char			errbuf[256], want[80];
	unsigned char		frame[60], got[128];
	size_t			i;
	int			fd, port;

	TEST(net_open_switch);
	default_config(&cfg);
	cfg.name = "vm";
	cfg.net = SESSION_NET_SWITCH;
	cfg.session_uid = 500042;

	/* Not a VM, or a VM with no NIC: nothing made, stale values gone. */
	for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
		cfg.kind = kinds[i];
		cfg.net_fd = cfg.net_port = 77;
		(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
		ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
		    cfg.net_fd == 0 && cfg.net_port == 0 &&
		    cfg.net_ip[0] == '\0',
		    "net open: a process session gets no port");
	}
	cfg.kind = SESSION_KIND_VM;
	cfg.net = SESSION_NET_NONE;
	cfg.net_fd = cfg.net_port = 77;
	(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.net_fd == 0 && cfg.net_port == 0 && cfg.net_ip[0] == '\0',
	    "net open: a VM with net none gets no port");
	ASSERT(net_open_fails(1),
	    "net open: a kernel before 6.16: -1, says so, nothing set or open");
	ASSERT(net_open_fails(0),
	    "net open: no descriptor free: -1, nothing set");

	/*
	 * The nat arm, unprivileged: its tap cannot come up, and it leaves
	 * nothing set or open.  As root it would make a real tap and NAT
	 * rules on the test host, so root notes and passes rather than SKIP
	 * (check-root runs this under FAIL_ON_SKIP).
	 */
	if (geteuid() == 0) {
		printf("(nat arm: root, not run) ");
	} else {
		cfg.net = SESSION_NET_NAT;
		cfg.net_fd = cfg.net_port = 77;
		(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
		fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
		ASSERT(fd > STDERR_FILENO && close(fd) == 0,
		    "net open: lowest free");
		ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "cannot bring up tap") != NULL &&
		    cfg.net_fd == 0 && cfg.net_port == 0 &&
		    cfg.net_ip[0] == '\0' && fcntl(fd, F_GETFD) == -1,
		    "net open: nat unprivileged: -1, nothing set or open");
		/* A byol container's nat: its veth, refused the same. */
		cfg.kind = SESSION_KIND_CONTAINER;
		cfg.net_fd = cfg.net_port = 77;
		(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
		(void)snprintf(want, sizeof(want), "swmt%u",
		    (unsigned)cfg.session_uid);
		ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "cannot bring up veth") != NULL &&
		    cfg.net_fd == 0 && cfg.net_port == 0 &&
		    cfg.net_ip[0] == '\0' && if_nametoindex(want) == 0,
		    "net open: a container's nat unprivileged: -1, no veth, "
		    "nothing set");
		cfg.kind = SESSION_KIND_VM;
	}
	/* A byol container's nat /30 is its uid's: past the index, refused. */
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.net = SESSION_NET_NAT;
	cfg.session_uid = NET_TAP_MAX_INDEX;
	cfg.net_fd = cfg.net_port = 77;
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "too large for nat networking") != NULL &&
	    cfg.net_fd == 0 && cfg.net_port == 0,
	    "net open: a container's nat, its uid past the index: refused");
	cfg.session_uid = 500042;
	cfg.kind = SESSION_KIND_VM;

	cfg.net = SESSION_NET_SWITCH;
	for (i = 0; i < 2; i++) {
		cfg.net_tag = i == 0 ? 0 : NET_SWITCH_PORTS + 1;
		cfg.net_fd = cfg.net_port = 77;
		ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "out of range") != NULL &&
		    cfg.net_fd == 0 && cfg.net_port == 0,
		    "net open: a switch port's tag 0 or past the ports: refused");
	}
	/* The edges are ports: tag 1 and tag NET_SWITCH_PORTS. */
	for (i = 0; i < 2; i++) {
		cfg.net_tag = i == 0 ? 1 : NET_SWITCH_PORTS;
		if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0)
			FAIL("net open: an edge tag refused");
		session_net_close(&cfg);
	}
	cfg.net_tag = 7;
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0)
		FAIL(errbuf);
	ASSERT(cfg.net_fd > 0 && cfg.net_port > 0 && cfg.net_fd != cfg.net_port,
	    "net open: a switch VM gets both ends");
	/* The plan is the tag's, not the uid's: the net VM plans the same. */
	ASSERT(net_tap_plan(7, &nt) == 0, "net open: the plan");
	(void)snprintf(want, sizeof(want),
	    "%u.%u.%u.%u::%u.%u.%u.%u:255.255.255.252:::off:%u.%u.%u.%u",
	    nt.guest_addr >> 24, (nt.guest_addr >> 16) & 0xff,
	    (nt.guest_addr >> 8) & 0xff, nt.guest_addr & 0xff,
	    nt.host_addr >> 24, (nt.host_addr >> 16) & 0xff,
	    (nt.host_addr >> 8) & 0xff, nt.host_addr & 0xff,
	    nt.host_addr >> 24, (nt.host_addr >> 16) & 0xff,
	    (nt.host_addr >> 8) & 0xff, nt.host_addr & 0xff);
	ASSERT(strcmp(cfg.net_ip, want) == 0,
	    "net open: the ip= is the plan for the port's tag, dns0 its "
	    "gateway");
	memset(frame, 0xa5, sizeof(frame));
	ASSERT(write(cfg.net_fd, frame, sizeof(frame)) ==
	    (ssize_t)sizeof(frame) && recv(cfg.net_port, got, sizeof(got),
	    MSG_DONTWAIT) == (ssize_t)sizeof(frame) &&
	    memcmp(got, frame, sizeof(frame)) == 0,
	    "net open: a frame on the client end reads whole on the other");
	frame[0] = 0x5a;
	ASSERT(write(cfg.net_port, frame, sizeof(frame)) ==
	    (ssize_t)sizeof(frame) && recv(cfg.net_fd, got, sizeof(got),
	    MSG_DONTWAIT) == (ssize_t)sizeof(frame) &&
	    memcmp(got, frame, sizeof(frame)) == 0,
	    "net open: and back");
	fd = cfg.net_fd;
	port = cfg.net_port;
	session_net_close(&cfg);
	ASSERT(cfg.net_fd == 0 && cfg.net_port == 0 &&
	    fcntl(fd, F_GETFD) == -1 && fcntl(port, F_GETFD) == -1,
	    "net close: both ends closed, both zero");

	/* The switch takes the switch end: the one pair it accepts. */
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0, errbuf);
	net_switch_init(&sw);
	ASSERT(net_switch_port_add(&sw, cfg.net_port, 1, 1000000, 1000000,
	    0) == 0, "net open: the switch takes the switch end");
	cfg.net_port = 0;		/* the switch's now */
	net_switch_close(&sw);
	session_net_close(&cfg);

	/*
	 * The trunk's control pair: the VMM's end as -T, the monitor's
	 * taking no descriptor and shut for reading; no address.
	 */
	cfg.net = SESSION_NET_TRUNK;
	cfg.name = NET_TRUNK_NAME;
	cfg.session_uid = NET_TRUNK_UID;
	(void)strlcpy(cfg.net_ip, "stale", sizeof(cfg.net_ip));
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.net_fd > 0 && cfg.net_port > 0 && cfg.net_ip[0] == '\0',
	    "net open: the trunk gets a control pair and no address");
	ASSERT(net_switch_ctl_ok(cfg.net_fd) == 0,
	    "net open: the VMM's end is a control socket the trunk takes");
	{
		int		v = -1;
		socklen_t	vl = sizeof(v);

		ASSERT(getsockopt(cfg.net_port, SOL_SOCKET, SO_PASSRIGHTS, &v,
		    &vl) == 0 && v == 0 &&
		    recv(cfg.net_port, got, sizeof(got), MSG_DONTWAIT) == 0,
		    "net open: the monitor's end takes no descriptor, reads "
		    "nothing (shut)");
	}
	session_net_close(&cfg);
	PASS();
}

/* The display GPU: a container, always; a VM, a daemon, nothing. */
static void
test_kind_gpu(void)
{
	tests_run++;
	ASSERT(session_kind_gpu(SESSION_KIND_CONTAINER) == 1 &&
	    session_kind_gpu(SESSION_KIND_VM) == 0 &&
	    session_kind_gpu(SESSION_KIND_DAEMON) == 0 &&
	    session_kind_gpu(0) == 0 && session_kind_gpu(-1) == 0,
	    "kind gpu: a container has the display GPU, nothing else");
	PASS();
}

static void
test_bus_argv(void)
{
	struct session_config	cfg;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			small[4];
	int			keep[SESSION_KEEP_MAX], i, k;

	tests_run++;
	default_config(&cfg);
	cfg.daemon_path = "/usr/bin/swm-vmm";
	cfg.bus_fd = 5;
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 500042;
	/* A config's own kernel: the initramfs rides on it. */
	cfg.kernel_path = "/boot/vmlinuz";
	cfg.kernel_fd = 7;
	cfg.initrd_fd = 8;
	cfg.disk_fd = 9;
	memset(cfg.kernel_hash, 'a', 64);
	memset(cfg.initrd_hash, 'b', 64);
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "bus argv: a vm with every file fits");
	ASSERT(strcmp(argv[0], "/usr/bin/swm-vmm") == 0 &&
	    strcmp(argv[1], "-f") == 0 && strcmp(argv[2], "5") == 0 &&
	    strcmp(argv[3], "-k") == 0 && strcmp(argv[4], "7") == 0 &&
	    strcmp(argv[5], "-K") == 0 && argv[6] == cfg.kernel_hash &&
	    strcmp(argv[7], "-i") == 0 && strcmp(argv[8], "8") == 0 &&
	    strcmp(argv[9], "-I") == 0 && argv[10] == cfg.initrd_hash &&
	    strcmp(argv[11], "-b") == 0 && strcmp(argv[12], "9") == 0 &&
	    strcmp(argv[13], "-u") == 0 &&
	    strcmp(argv[14], "test:500042:500042") == 0 &&
	    strcmp(argv[15], "-c") == 0 && argv[17] == NULL,
	    "bus argv: daemon -f B -k K -K hex -i I -I hex -b D "
	    "-u name:uid:gid -c N");
	ASSERT(session_bus_fds(&cfg, keep) == 4 && keep[0] == 5 &&
	    keep[1] == 7 && keep[2] == 8 && keep[3] == 9,
	    "bus fds: the bus and the three files, in that order");

	/*
	 * The tree's signed blob, opened with no kernel_path
	 * (session_blob_open), takes no initramfs and is said to be the
	 * blob: -B before its digest, so the VMM gives it hvc0.  A config's
	 * kernel, above, is not.
	 */
	cfg.kernel_path = NULL;
	cfg.initrd_fd = 0;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[3], "-k") == 0 && strcmp(argv[4], "7") == 0 &&
	    strcmp(argv[5], "-B") == 0 && strcmp(argv[6], "-K") == 0 &&
	    argv[7] == cfg.kernel_hash && strcmp(argv[8], "-b") == 0,
	    "bus argv: the signed blob: -k K -B -K hex, no -i");
	for (i = 0; argv[i] != NULL; i++)
		if (i != 5 && strcmp(argv[i], "-B") == 0)
			break;
	ASSERT(argv[i] == NULL, "bus argv: -B once, the blob's");

	/*
	 * The blob's one initramfs, the native-context overlay
	 * (session_nctx_open): -i and -I on native context, as a real file
	 * within NCTX_MESA_MAX; none on Venus, none on no GPU, none past the
	 * bound, and its descriptor kept only when it is given.
	 */
	{
		char	small_f[] = "/tmp/nctxarg-XXXXXX";
		char	big_f[] = "/tmp/nctxbig-XXXXXX";
		int	sfd, bfd;

		sfd = mkstemp(small_f);
		bfd = mkstemp(big_f);
		ASSERT(sfd > 2 && bfd > 2 && write(sfd, "x", 1) == 1 &&
		    ftruncate(bfd, (off_t)NCTX_MESA_MAX + 1) == 0,
		    "bus argv: the overlay's files");
		(void)unlink(small_f);
		(void)unlink(big_f);
		cfg.initrd_fd = sfd;
		cfg.vm_gpu = "nctx";
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[5], "-B") == 0 && strcmp(argv[8], "-i") == 0 &&
		    atoi(argv[9]) == sfd && strcmp(argv[10], "-I") == 0 &&
		    argv[11] == cfg.initrd_hash && strcmp(argv[12], "-b") == 0,
		    "bus argv: the blob on native context: -B, then -i -I");
		ASSERT(session_bus_fds(&cfg, keep) == 4 && keep[2] == sfd,
		    "bus fds: the overlay kept on native context");
		cfg.vm_gpu = "venus";
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[8], "-b") == 0 &&
		    session_bus_fds(&cfg, keep) == 3,
		    "bus argv: the blob on Venus: no -i, not kept");
		cfg.vm_gpu = "none";
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[8], "-b") == 0, "bus argv: no GPU: no -i");
		cfg.vm_gpu = "nctx";
		cfg.initrd_fd = bfd;
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[8], "-b") == 0 &&
		    session_bus_fds(&cfg, keep) == 3,
		    "bus argv: an overlay past NCTX_MESA_MAX: no -i");
		/*
		 * A VM with a whole GPU: the GSP firmware as -i, within
		 * GPU_FW_MAX, whatever vm_gpu says; none past it.
		 */
		{
			char	huge_f[] = "/tmp/gpufwbig-XXXXXX";
			int	hfd, gi;

			hfd = mkstemp(huge_f);
			ASSERT(hfd > 2 && ftruncate(hfd, (off_t)GPU_FW_MAX +
			    1) == 0, "bus argv: firmware past GPU_FW_MAX");
			(void)unlink(huge_f);
			cfg.vfio_container = 16;
			cfg.vfio_group[0] = 17;
			cfg.vfio_fns = "0000:01:00.0";
			cfg.vm_gpu = NULL;
			cfg.initrd_fd = bfd;
			ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) ==
			    0, "bus argv: a whole GPU's");
			for (gi = 0; argv[gi] != NULL; gi++)
				if (strcmp(argv[gi], "-i") == 0)
					break;
			ASSERT(argv[gi] != NULL && atoi(argv[gi + 1]) == bfd &&
			    strcmp(argv[gi + 2], "-I") == 0,
			    "bus argv: a whole GPU's firmware: -i -I");
			cfg.initrd_fd = hfd;
			ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) ==
			    0, "bus argv: a whole GPU's, firmware too big");
			for (gi = 0; argv[gi] != NULL; gi++)
				ASSERT(strcmp(argv[gi], "-i") != 0,
				    "bus argv: firmware past GPU_FW_MAX: no -i");
			(void)close(hfd);
			cfg.vfio_container = cfg.vfio_group[0] = 0;
			cfg.vfio_fns = NULL;
		}
		(void)close(sfd);
		(void)close(bfd);
		cfg.vm_gpu = NULL;
		cfg.initrd_fd = 0;
	}
	cfg.kernel_path = "/boot/vmlinuz";
	cfg.initrd_fd = 8;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[5], "-K") == 0,
	    "bus argv: a config's own kernel is given no -B");

	/* A sharing vm gets -s <dirfd> -g <gid> before -u, and keeps the fd. */
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = 500500;
	cfg.share_fd = 11;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[11], "-b") == 0 && strcmp(argv[12], "9") == 0 &&
	    strcmp(argv[13], "-s") == 0 && strcmp(argv[14], "11") == 0 &&
	    strcmp(argv[15], "-g") == 0 && strcmp(argv[16], "500500") == 0 &&
	    strcmp(argv[17], "-u") == 0 &&
	    strcmp(argv[18], "test:500042:500042") == 0 &&
	    strcmp(argv[19], "-c") == 0 && argv[21] == NULL,
	    "bus argv: a sharing vm adds -s <dirfd> -g <gid> before -u");
	ASSERT(session_bus_fds(&cfg, keep) == 5 && keep[3] == 9 &&
	    keep[4] == 11,
	    "bus fds: a sharing vm also keeps the share dirfd, last");
	/* Its sessions named (the monitor's, from the pins): -S after -g. */
	(void)strlcpy(cfg.share_peers, "ab:500001,test:500042",
	    sizeof(cfg.share_peers));
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[17], "-S") == 0 && argv[18] == cfg.share_peers &&
	    strcmp(argv[19], "-u") == 0 && argv[23] == NULL,
	    "bus argv: a sharing vm's sessions, -S name:uid,..., after -g");
	cfg.share_peers[0] = '\0';
	cfg.share = 0;
	cfg.share_fd = 0;

	/* A nat vm gets -n <tapfd> -N <ip=> before -u, and keeps the tap fd. */
	cfg.net = SESSION_NET_NAT;
	cfg.net_fd = 13;
	(void)strlcpy(cfg.net_ip, "100.64.0.2::100.64.0.1:255.255.255.252:::off",
	    sizeof(cfg.net_ip));
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-n") == 0 && strcmp(argv[14], "13") == 0 &&
	    strcmp(argv[15], "-N") == 0 && argv[16] == cfg.net_ip &&
	    strcmp(argv[17], "-u") == 0 && argv[21] == NULL,
	    "bus argv: a nat vm adds -n <tapfd> -N <ip=> before -u");
	ASSERT(session_bus_fds(&cfg, keep) == 5 && keep[4] == 13,
	    "bus fds: a nat vm keeps the tap fd, last");

	/* A switch vm the same, from the port's client end; its switch end is
	 * the monitor's, in neither the argv nor the kept set. */
	cfg.net = SESSION_NET_SWITCH;
	cfg.net_port = 14;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-n") == 0 && strcmp(argv[14], "13") == 0 &&
	    strcmp(argv[15], "-N") == 0 && argv[16] == cfg.net_ip &&
	    strcmp(argv[17], "-u") == 0 && argv[21] == NULL,
	    "bus argv: a switch vm adds -n <client end> -N <ip=>, no peer");
	ASSERT(session_bus_fds(&cfg, keep) == 5 && keep[4] == 13,
	    "bus fds: a switch vm keeps the client end, never the switch end");

	/*
	 * The trunk: its bus, its control end as -T, no -N, and no -u
	 * -- the net VM has no user.
	 */
	cfg.net = SESSION_NET_TRUNK;
	cfg.net_ip[0] = '\0';
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[1], "-f") == 0 && strcmp(argv[2], "5") == 0 &&
	    strcmp(argv[13], "-T") == 0 && strcmp(argv[14], "13") == 0 &&
	    argv[15] == NULL,
	    "bus argv: the trunk: -f -k -i -b -T <ctl>, no -N or -u");
	ASSERT(session_bus_fds(&cfg, keep) == 5 && keep[0] == 5 &&
	    keep[4] == 13,
	    "bus fds: the trunk keeps its bus, files and control end");

	/* Its clients' resolver, net_dns: -D after -T, the address. */
	cfg.net_dns = 0x09090909U;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-T") == 0 && strcmp(argv[15], "-D") == 0 &&
	    strcmp(argv[16], "9.9.9.9") == 0 && argv[17] == NULL,
	    "bus argv: the trunk's resolver: -D <address> after -T");
	/* Its time servers, net_ntp: -P after -D, the list. */
	cfg.net_ntp[0] = 0xDFFFFF01U;
	cfg.net_ntp[1] = 0xDFFFFF02U;
	cfg.net_ntp[2] = 0xDFFFFF03U;
	cfg.net_ntp[3] = 0xDFFFFF04U;
	cfg.net_ntp_n = 4;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[15], "-D") == 0 && strcmp(argv[17], "-P") == 0 &&
	    strcmp(argv[18], "223.255.255.1,223.255.255.2,223.255.255.3,"
	    "223.255.255.4") == 0 && argv[19] == NULL,
	    "bus argv: the trunk's time servers, four: -P after -D");
	/* dev.vm's link, net_devvm: -L after -T, before -D. */
	cfg.net_devvm = 1;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-T") == 0 && strcmp(argv[15], "-L") == 0 &&
	    strcmp(argv[16], "-D") == 0 && argv[20] == NULL,
	    "bus argv: the trunk with dev.vm's link: -L");
	cfg.net_devvm = 0;
	/* Every number of the trunk's at its longest, four NICs, fits. */
	{
		struct session_config	sv = cfg;

		cfg.bus_fd = cfg.kernel_fd = cfg.initrd_fd = cfg.disk_fd =
		    cfg.net_fd = cfg.kvm_fd = cfg.vfio_container = INT_MAX;
		for (i = 0; i < SESSION_VFIO_GROUPS; i++)
			cfg.vfio_group[i] = INT_MAX;
		cfg.vfio_fns = "0000:03:00.0";
		cfg.net_dns = 0xDFFFFFFEU;
		cfg.net_ntp[0] = 0xDFFFFFFAU;
		cfg.net_ntp[1] = 0xDFFFFFFBU;
		cfg.net_ntp[2] = 0xDFFFFFFCU;
		cfg.net_ntp[3] = 0xDFFFFFFDU;
		cfg.kind = SESSION_KIND_VM;
		cfg.vm_ram = ~0ULL;
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
		    "bus argv: the trunk's longest text fits its buffer");
		for (i = 0, k = 0; argv[i] != NULL; i++)
			k += strcmp(argv[i], "223.255.255.250,223.255.255.251,"
			    "223.255.255.252,223.255.255.253") == 0 ||
			    strcmp(argv[i], "18446744073709551615") == 0 ||
			    strcmp(argv[i], "-V") == 0;
		ASSERT(k == 2 + SESSION_VFIO_GROUPS,
		    "bus argv: the trunk's longest: its servers, its RAM, "
		    "each group");
		cfg = sv;
	}
	cfg.net_dns = 0;
	cfg.net_ntp_n = 0;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    argv[15] == NULL, "bus argv: no resolver or time servers, no -D "
	    "or -P");

	/*
	 * Every descriptor the trunk keeps at once: nine, its NIC whole the
	 * container and the group, and so no socket to vmm-gfx or end pipe.
	 */
	cfg.share = 1;
	cfg.share_fd = 11;
	cfg.kvm_fd = 12;
	cfg.gfx_fd = 13;
	cfg.gfx_end = 14;
	cfg.vfio_container = 16;
	cfg.vfio_group[0] = 17;
	cfg.vfio_fns = "0000:01:00.0";
	ASSERT(session_bus_fds(&cfg, keep) == 9 && keep[8] == 13,
	    "bus fds: the trunk's bus, three files, /dev/kvm, the container "
	    "and the group, a share and its control end last; no socket to "
	    "vmm-gfx or end pipe");
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "bus argv: the trunk's");
	for (i = 0; argv[i] != NULL && strcmp(argv[i], "-C") != 0; i++)
		;
	ASSERT(argv[i] != NULL && strcmp(argv[i + 1], "16") == 0 &&
	    strcmp(argv[i + 2], "-V") == 0 && strcmp(argv[i + 3], "17") == 0 &&
	    strcmp(argv[i + 4], "-A") == 0 && argv[i + 5] == cfg.vfio_fns,
	    "bus argv: the trunk's NIC whole, -C 16 -V 17 -A");
	cfg.share = 0;
	cfg.share_fd = 0;
	cfg.kvm_fd = 0;
	cfg.gfx_fd = 0;
	cfg.gfx_end = 0;
	cfg.vfio_container = cfg.vfio_group[0] = 0;
	cfg.vfio_fns = NULL;

	/* A switch vm again: its client end, its user and its vcpus. */
	cfg.net = SESSION_NET_SWITCH;
	(void)strlcpy(cfg.net_ip, "100.64.0.2::100.64.0.1:255.255.255.252:::off",
	    sizeof(cfg.net_ip));
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-n") == 0 && strcmp(argv[17], "-u") == 0 &&
	    strcmp(argv[19], "-c") == 0 && argv[21] == NULL &&
	    session_bus_fds(&cfg, keep) == 5,
	    "bus argv: a switch vm again: -n, -u and -c, five kept");

	/*
	 * The GPU device's path, the monitor's (gpu_vmm_path): -G after -M.
	 * Every argument a VM can have at once fills the argv to its NULL.
	 */
	cfg.kvm_fd = 12;
	cfg.vm_gpu = "none";
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-M") == 0 && strcmp(argv[14], "12") == 0 &&
	    strcmp(argv[15], "-G") == 0 && argv[16] == cfg.vm_gpu &&
	    strcmp(argv[17], "-n") == 0 && argv[25] == NULL,
	    "bus argv: the GPU device's path: -G none after -M");
	cfg.vm_gpu = "";
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-M") == 0 && strcmp(argv[15], "-n") == 0,
	    "bus argv: no GPU device asked for (\"\"): no -G");
	cfg.vm_gpu = "venus";
	cfg.gfx_fd = 13;
	cfg.gfx_end = 14;
	cfg.share = 1;
	cfg.share_fd = 11;
	(void)strlcpy(cfg.share_peers, "ab:500001", sizeof(cfg.share_peers));
	cfg.vm_ram = 1ULL << 30;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[17], "-R") == 0 && strcmp(argv[19], "-E") == 0 &&
	    strcmp(argv[35], "-c") == 0 && argv[37] == NULL,
	    "bus argv: every argument of a VM but a whole GPU's");
	/*
	 * A whole GPU's container, group and functions in place of the GPU
	 * device's -G, -R and -E: a VM with a whole GPU has no virtio-gpu
	 * device, its VMM refuses every -G beside -V, so none is given
	 * whatever the path.  Every argument such a VM can have stays within
	 * SESSION_ARGV_MAX, and every descriptor within SESSION_KEEP_MAX.
	 */
	cfg.vfio_container = 16;
	cfg.vfio_group[0] = 17;
	cfg.vfio_fns = "0000:01:00.0,0000:01:00.1";
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[15], "-C") == 0 && strcmp(argv[16], "16") == 0 &&
	    strcmp(argv[17], "-V") == 0 && strcmp(argv[18], "17") == 0 &&
	    strcmp(argv[19], "-A") == 0 && argv[20] == cfg.vfio_fns &&
	    strcmp(argv[21], "-s") == 0 && strcmp(argv[35], "-c") == 0 &&
	    argv[37] == NULL && SESSION_ARGV_MAX == 44,
	    "bus argv: a whole GPU's -C -V -A in place of -G -R -E, its "
	    "arguments within the argv");
	for (i = 0; argv[i] != NULL; i++)
		ASSERT(strcmp(argv[i], "-G") != 0 &&
		    strcmp(argv[i], "-R") != 0 && strcmp(argv[i], "-E") != 0,
		    "bus argv: a VM with a whole GPU is given no -G, -R or -E");
	ASSERT(i == 37, "bus argv: a whole GPU's argv checked to its end");
	/* For computing too: -U after the functions, the one more. */
	cfg.gpu_use = SESSION_GPU_COMPUTE;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[19], "-A") == 0 && strcmp(argv[21], "-U") == 0 &&
	    strcmp(argv[22], "-s") == 0 && strcmp(argv[36], "-c") == 0 &&
	    argv[38] == NULL,
	    "bus argv: compute adds -U after -A, within the argv");
	cfg.gpu_use = SESSION_GPU_NONE;
	ASSERT(session_bus_fds(&cfg, keep) == 9 &&
	    keep[5] == 16 && keep[6] == 17,
	    "bus fds: the bus, three files, /dev/kvm, a container and a "
	    "group, a share and a NIC, but no socket to vmm-gfx or end "
	    "pipe, as the argv gives no -R or -E");
	/* Every number at its longest still fits the buffer. */
	{
		struct session_config	sv = cfg;

		cfg.bus_fd = cfg.kernel_fd = cfg.initrd_fd = cfg.disk_fd =
		    cfg.kvm_fd = cfg.gfx_fd = cfg.gfx_end = cfg.share_fd =
		    cfg.net_fd = cfg.vfio_container = cfg.vfio_group[0] = INT_MAX;
		cfg.share_gid = UINT32_MAX;
		cfg.vm_ram = ~0ULL;
		cfg.name = "abcdefghijklmnopqrstuvwxyz012345";
		cfg.session_uid = UINT32_MAX;
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[18], "2147483647") == 0,
		    "bus argv: a plain VM's longest text fits its buffer");
		cfg = sv;
	}
	cfg.vfio_container = cfg.vfio_group[0] = 0;
	cfg.vfio_fns = NULL;
	cfg.share = 0;
	cfg.net = SESSION_NET_TRUNK;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[15], "-T") == 0,
	    "bus argv: the trunk is given no GPU device, -G or not");
	cfg.net = SESSION_NET_SWITCH;
	cfg.vm_gpu = NULL;
	cfg.gfx_fd = cfg.gfx_end = 0;
	cfg.share = 0;
	cfg.share_fd = 0;
	cfg.share_peers[0] = '\0';
	cfg.vm_ram = 0;
	cfg.kvm_fd = 0;
	cfg.net = SESSION_NET_NONE;
	cfg.net_fd = cfg.net_port = 0;
	cfg.net_ip[0] = '\0';

	cfg.kernel_fd = cfg.initrd_fd = cfg.disk_fd = 0;
	cfg.kind = SESSION_KIND_DAEMON;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[1], "-f") == 0 && strcmp(argv[2], "5") == 0 &&
	    argv[3] == NULL && session_bus_fds(&cfg, keep) == 1,
	    "bus argv: a daemon gets -f alone, and keeps the bus alone");
	cfg.bus_fd = 12345678;
	ASSERT(session_bus_argv(&cfg, argv, small, sizeof(small)) == -1,
	    "bus argv: a number that does not fit is refused, not cut");
	cfg.bus_fd = 5;
	cfg.kind = SESSION_KIND_VM;
	ASSERT(session_bus_argv(&cfg, argv, small, sizeof(small)) == -1,
	    "bus argv: a user that does not fit is refused, not cut");
	tests_passed++;
	printf("PASS: bus argv and the kept descriptors\n");
}

/*
 * A VM's GPU device path, for each pick of the tree, the shared paths on
 * or off: native context and the gfx VM their path and no alert when
 * the shared paths are on, else -G none, the monitor's line and
 * ALERT_GPU_SHARED_OFF; the whole GPU -G none, its line and no alert;
 * anything else, Venus in dom0 too, -G none and ALERT_GPU_NOT_GIVEN;
 * none neither.
 */
static void
test_vm_gpu_path(void)
{
	static const struct {
		uint8_t		 path;
		int		 shared;
		const char	*want;
		uint32_t	 code;
		const char	*line;
	} c[] = {
		{ GPU_NONE, 0, "none", 0, "" },
		{ GPU_NONE, 1, "none", 0, "" },
		{ GPU_NCTX, 0, "none", ALERT_GPU_SHARED_OFF, "gpu: vm1: native "
		    "context is off, the shared paths off; no GPU given" },
		{ GPU_VENUS, 0, "none", ALERT_GPU_NOT_GIVEN, "gpu: vm1: Venus "
		    "is not given to a VM; no GPU given" },
		{ GPU_NCTX, 1, "nctx", 0, "" },
		{ GPU_VENUS, 1, "none", ALERT_GPU_NOT_GIVEN, "gpu: vm1: Venus "
		    "is not given to a VM; no GPU given" },
		{ GPU_GFXVM, 0, "none", ALERT_GPU_SHARED_OFF, "gpu: vm1: gfx VM "
		    "(Venus) is off, the shared paths off; no GPU given" },
		{ GPU_GFXVM, 1, "venus", 0, "" },
		{ GPU_VFIO, 0, "none", 0, "gpu: vm1: the whole GPU "
		    "0000:01:00.0" },
		{ GPU_VFIO, 1, "none", 0, "gpu: vm1: the whole GPU "
		    "0000:01:00.0" },
		{ GPU_SRIOV, 1, "none", ALERT_GPU_NOT_GIVEN, "gpu: vm1: "
		    "SR-IOV is not given to a VM; no GPU given" },
		{ 0x40, 1, "none", ALERT_GPU_NOT_GIVEN, "gpu: vm1: path 0x40 "
		    "unknown; no GPU given" },
	};
	struct gpu_pick	 pick;
	const char	*path;
	char		 line[GPU_VMM_LINE_MAX];
	uint32_t	 code;
	size_t		 i;
	int		 ok = 1;

	tests_run++;
	for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		memset(&pick, 0, sizeof(pick));
		pick.path = c[i].path;
		pick.gpu = c[i].path == GPU_VFIO ? "0000:01:00.0" : NULL;
		path = NULL;
		code = gpu_vmm_path(&pick, "vm1", c[i].shared, &path, line,
		    sizeof(line));
		if (path == NULL || strcmp(path, c[i].want) != 0 ||
		    strcmp(line, c[i].line) != 0 || code != c[i].code) {
			printf("  pick %#x shared %d: path %s code %#x line "
			    "\"%s\"\n", (unsigned)c[i].path, c[i].shared,
			    path != NULL ? path : "NULL", (unsigned)code, line);
			ok = 0;
		}
	}
	/* Fell from the gfx VM: none, its line and alert. */
	memset(&pick, 0, sizeof(pick));
	pick.fell = GPU_FELL_GFXVM;
	pick.path = GPU_NONE;
	code = gpu_vmm_path(&pick, "vm1", 1, &path, line, sizeof(line));
	if (strcmp(path, "none") != 0 || code != ALERT_GPU_NOT_GIVEN ||
	    strcmp(line, "gpu: vm1: no slot in the gfx VM; no GPU given") !=
	    0)
		ok = 0;
	pick.path = GPU_GFXVM;
	code = gpu_vmm_path(&pick, "vm1", 0, &path, line, sizeof(line));
	if (strcmp(path, "none") != 0 || code != ALERT_GPU_SHARED_OFF)
		ok = 0;
	ASSERT(ok, "vm gpu: a shared pick its path when on, else -G none and "
	    "ALERT_GPU_SHARED_OFF; Venus in dom0 never given; the whole GPU "
	    "-G none; none neither");
	tests_passed++;
	printf("PASS: a VM's GPU device path for each pick\n");
}

/* A file under root, made with its directories, holding v ("": empty). */
static void
gate_put(const char *root, const char *file, const char *v)
{
	char	 path[PATH_MAX], cmd[PATH_MAX + 16];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/%s", root, file);
	(void)snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", path);
	*strrchr(cmd, '/') = '\0';
	(void)strlcat(cmd, "'", sizeof(cmd));
	if (system(cmd) != 0 || (f = fopen(path, "w")) == NULL ||
	    fprintf(f, "%s\n", v) < 0 || fclose(f) != 0)
		printf("  gate_put %s: %s\n", path, strerror(errno));
}

/*
 * Hang blame's run-time gate (gpu_hang_gate) on a fake sysfs and proc,
 * and the rule that gives a VM a shared path: gate && !tripped, for each
 * of the four cases, and the trip's alert in place of
 * ALERT_GPU_SHARED_OFF.
 */
static void
test_vm_gpu_gate(void)
{
	static const struct {
		const char	*file;	/* under sys/ or proc/ */
		const char	*v;	/* NULL: removed; "/": a directory */
		const char	*why;	/* in the reason */
	} one[] = {
		{ "sys/class/drm/card0/engine/rcs0/preempt_timeout_ms", "640",
		    "rcs0's preempt timeout is 640 ms" },
		{ "sys/class/drm/card0/engine/rcs0/preempt_timeout_ms", "/",
		    "rcs0's preempt timeout is not read" },
		{ "sys/class/drm/card0/engine/bcs0/heartbeat_interval_ms", "0",
		    "bcs0's heartbeat is 0 ms" },
		{ "sys/class/drm/card0/engine/bcs0/heartbeat_interval_ms",
		    "2501", "bcs0's heartbeat is 2501 ms" },
		{ "sys/class/drm/card0/engine/rcs0/heartbeat_interval_ms", NULL,
		    "rcs0's heartbeat is not read" },
		{ "sys/class/drm/card0/engine/rcs0/timeslice_duration_ms", "0",
		    "rcs0's timeslice is off" },
		{ "sys/module/i915/parameters/error_capture", "N",
		    "error capture is off" },
		{ "sys/module/i915/parameters/enable_hangcheck", "N",
		    "hang check is off" },
		{ "sys/module/i915/parameters/reset", "1",
		    "engine reset is off" },
		{ "proc/sys/kernel/pid_max", "1000000",
		    "pid_max is past six digits" },
	};
	static const char *const	good[][2] = {
		{ "sys/class/drm/card0/engine/rcs0/preempt_timeout_ms", "100" },
		{ "sys/class/drm/card0/engine/rcs0/heartbeat_interval_ms",
		    "2500" },
		{ "sys/class/drm/card0/engine/rcs0/timeslice_duration_ms", "1" },
		{ "sys/class/drm/card0/engine/bcs0/preempt_timeout_ms", "100" },
		{ "sys/class/drm/card0/engine/bcs0/heartbeat_interval_ms",
		    "2500" },
		{ "sys/module/i915/parameters/error_capture", "Y" },
		{ "sys/module/i915/parameters/enable_hangcheck", "Y" },
		{ "sys/module/i915/parameters/reset", "2" },
		{ "proc/sys/kernel/pid_max", "32768" },
		{ "sys/bus/pci/devices/0000:00:02.0/drm/card0/dev", "226:0" },
	};
	static struct gpu_fn	fn;
	static struct dev_box	box;
	char			dir[] = "/tmp/test-gate.XXXXXX", sys[64];
	char			proc[64], why[GPU_VMM_LINE_MAX];
	char			path[PATH_MAX], cmd[PATH_MAX + 32];
	const char		*pin = GPU_KERNEL_RELEASE;
	size_t			i, k;
	int			ok = 1, gate, trip, sh;

	tests_run++;
	if (mkdtemp(dir) == NULL)
		FAIL("gate: mkdtemp");
	(void)snprintf(sys, sizeof(sys), "%s/sys", dir);
	(void)snprintf(proc, sizeof(proc), "%s/proc", dir);
	memset(&fn, 0, sizeof(fn));
	(void)strlcpy(fn.addr, "0000:00:02.0", sizeof(fn.addr));
	(void)strlcpy(fn.drv, "i915", sizeof(fn.drv));
	memset(&box, 0, sizeof(box));
	box.fn = &fn;
	box.n = 1;
	box.disp = 0;
	box.box = GPU_BOX_READ;
	for (k = 0; k < sizeof(good) / sizeof(good[0]); k++)
		gate_put(dir, good[k][0], good[k][1]);
	ASSERT(gpu_hang_gate(sys, proc, "7.3.0", pin, &box, why, sizeof(why)) ==
	    1 && why[0] == '\0', "gate: every engine at 100, heartbeat 2500, "
	    "timeslice 1, Y, Y, 2, pid_max 32768, 7.3.0: passes");

	/* Each failure alone, the reason naming it; then put back. */
	for (i = 0; i < sizeof(one) / sizeof(one[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", dir, one[i].file);
		(void)unlink(path);
		if (one[i].v != NULL && strcmp(one[i].v, "/") == 0)
			(void)mkdir(path, 0755);
		else if (one[i].v != NULL)
			gate_put(dir, one[i].file, one[i].v);
		if (gpu_hang_gate(sys, proc, "7.3.0", pin, &box, why,
		    sizeof(why)) != 0 || strstr(why, one[i].why) == NULL) {
			printf("  %s = %s: \"%s\"\n", one[i].file,
			    one[i].v != NULL ? one[i].v : "(none)", why);
			ok = 0;
		}
		(void)rmdir(path);
		(void)unlink(path);
		for (k = 0; k < sizeof(good) / sizeof(good[0]); k++)
			if (strcmp(good[k][0], one[i].file) == 0)
				gate_put(dir, good[k][0], good[k][1]);
	}
	ASSERT(ok, "gate: each failure alone fails it, its line naming why");
	ASSERT(gpu_hang_gate(sys, proc, "7.2.9", pin, &box, why, sizeof(why)) ==
	    0 && strstr(why, "7.2.9") != NULL, "gate: the release 7.2.9");
	ASSERT(gpu_hang_gate(sys, proc, "7.3", pin, &box, why,
	    sizeof(why)) == 0 && strstr(why, "the kernel is 7.3,") != NULL,
	    "gate: the pin's name 7.3, not uname's 7.3.0");
	ASSERT(gpu_hang_gate(sys, proc, "7.3.1_1", NULL, &box, why,
	    sizeof(why)) == 1 && why[0] == '\0',
	    "gate: byol, no pin: Void's 7.3.1_1 passes");
	box.box = GPU_BOX_SHARED;
	ASSERT(gpu_hang_gate(sys, proc, "7.3.1_1", NULL, &box, why,
	    sizeof(why)) == 1 && why[0] == '\0',
	    "gate: byol's shared box passes as a held one");
	/*
	 * byol's whole chain, as a VM session starts (privsep.c): the shared
	 * box, the gate, the pick, the path given.  A VM with native-context
	 * Mesa gets nctx; a box status the gate refuses fails here, not on
	 * a VM's screen (a Meteor Lake laptop: llvmpipe in V1).
	 */
	{
		static struct gpu_row	nrow;
		struct gpu_vm		vm = { NULL, 1, 0 };
		struct gpu_pick		pick;
		const char		*given;
		char			line[GPU_VMM_LINE_MAX];

		nrow.paths = GPU_NCTX;
		nrow.state = GPU_ALLOWED;
		box.ng = 1;
		box.g[0].fi = 0;
		box.g[0].row[gpu_path_slot(GPU_NCTX)] = &nrow;
		gate = gpu_hang_gate(sys, proc, "7.3.1_1", NULL, &box, why,
		    sizeof(why));
		gpu_tree(&box, &vm, NULL, &pick);
		ASSERT(gate == 1 && pick.path == GPU_NCTX &&
		    gpu_vmm_path(&pick, "v1", gpu_shared(gate, 0), &given,
		    line, sizeof(line)) == 0 && strcmp(given, "nctx") == 0,
		    "gate: byol's chain: shared box, gate, pick: nctx given");
		box.ng = 0;
	}
	box.box = GPU_BOX_NOT_PID1;
	ASSERT(gpu_hang_gate(sys, proc, "7.3.1_1", NULL, &box, why,
	    sizeof(why)) == 0 && strstr(why, "no display GPU") != NULL,
	    "gate: a box not read fails");
	box.box = GPU_BOX_READ;
	(void)strlcpy(fn.drv, "xe", sizeof(fn.drv));
	ASSERT(gpu_hang_gate(sys, proc, "7.3.0", pin, &box, why, sizeof(why)) ==
	    0 && strstr(why, "xe, not i915") != NULL, "gate: a driver xe");
	(void)strlcpy(fn.drv, "i915", sizeof(fn.drv));
	(void)snprintf(cmd, sizeof(cmd), "mv %s/class/drm/card0/engine "
	    "%s/class/drm/card0/engine.x", sys, sys);
	ASSERT(system(cmd) == 0 && gpu_hang_gate(sys, proc, "7.3.0", pin,
	    &box, why, sizeof(why)) == 0 &&
	    strstr(why, "no engine directory") != NULL,
	    "gate: no engine directory");
	ASSERT(gpu_hang_gate(sys, proc, "7.3.0", pin, &box, why,
	    sizeof(why)) == 0, "gate: still fails, nothing put back");
	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	(void)system(cmd);

	/* The four cases, and the alert each shared pick not given gets. */
	for (ok = 1, i = 0; i < 4; i++) {
		gate = (i & 2) != 0;
		trip = (i & 1) != 0;
		sh = gpu_shared(gate, trip);
		if (sh != (gate && !trip) ||
		    gpu_shared_alert(trip, ALERT_GPU_SHARED_OFF) !=
		    (trip ? ALERT_GPU_HANGS_OFF : ALERT_GPU_SHARED_OFF) ||
		    gpu_shared_alert(trip, ALERT_GPU_NOT_GIVEN) !=
		    ALERT_GPU_NOT_GIVEN || gpu_shared_alert(trip, 0) != 0)
			ok = 0;
	}
	ASSERT(ok, "gate: shared is gate && !tripped, four cases; a trip's "
	    "#08020003 in place of #08020002");
	tests_passed++;
	printf("PASS: hang blame's gate and the shared paths' rule\n");
}

/*
 * The identity a session's userland runs as is said in the config,
 * not derived: a number at or above the floor, unique among sessions,
 * validated where the session is launched.  The name it can also be a
 * user under is what this holds; the number's floor and refusals are
 * proven through the validator.
 */
static void
test_session_uid(void)
{
	struct session_config	cfg;
	char			errbuf[256];

	tests_run++;
	ASSERT(session_user_ok("vm1") && session_user_ok("a.b_c-9") &&
	    session_user_ok("A") &&
	    session_user_ok("abcdefghijklmnopqrstuvwxyz012345"),
	    "session user: fit names pass");
	ASSERT(!session_user_ok(NULL) && !session_user_ok("") &&
	    !session_user_ok("-x") && !session_user_ok(".x") &&
	    !session_user_ok("..") && !session_user_ok("a/b") &&
	    !session_user_ok("a b") && !session_user_ok("a\tb") &&
	    !session_user_ok("abcdefghijklmnopqrstuvwxyz0123456"),
	    "session user: unfit names are refused");

	/* A vm has no other identity: it needs a session_uid. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 0;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_uid") != NULL,
	    "validate: a vm with no session_uid is refused");

	/* A container is isolated too: it also needs one. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.session_uid = 0;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_uid") != NULL,
	    "validate: a container with no session_uid is refused");

	/* A plain daemon is not isolated: no session_uid is fine. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.session_uid = 0;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "validate: a plain daemon needs no session_uid");

	/* Any session_uid given must clear the floor. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.session_uid = SESSION_UID_FLOOR - 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "below the floor") != NULL,
	    "validate: a session_uid below the floor is refused");

	/* And stay below (uid_t)-1, the no-user id every reader refuses. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.session_uid = (uid_t)-1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "no-user id") != NULL,
	    "validate: session_uid (uid_t)-1 is refused");

	/* A vm whose name cannot be a user is still refused. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = SESSION_UID_FLOOR;
	cfg.name = "vm 1";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "home directory") != NULL,
	    "validate: a vm whose name cannot be a user is refused");

	/*
	 * session_uid_ok is the monitor's authority.  A config file
	 * cannot reach these refusals -- the compositor refuses a bad
	 * uid first -- so they are driven here directly.
	 */
	{
		uid_t		taken[2] = { SESSION_UID_FLOOR + 1, 0 };
		struct passwd	*pw;
		uid_t		real = 0;

		/* Isolated with none: refused; a plain daemon: fine. */
		ASSERT(session_uid_ok(0, NULL, SESSION_KIND_VM, NULL, 0,
		    errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "required") != NULL,
		    "uid_ok: a vm with no uid is refused");
		ASSERT(session_uid_ok(0, NULL, SESSION_KIND_CONTAINER, NULL,
		    0, errbuf, sizeof(errbuf)) == -1,
		    "uid_ok: a container with no uid is refused");
		ASSERT(session_uid_ok(0, NULL, SESSION_KIND_DAEMON, NULL, 0,
		    errbuf, sizeof(errbuf)) == 0,
		    "uid_ok: a plain daemon with no uid is fine");

		/* Floor and ceiling, at the authority. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR - 1, NULL,
		    SESSION_KIND_DAEMON, NULL, 0, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "below the floor") != NULL,
		    "uid_ok: below the floor is refused");
		ASSERT(session_uid_ok((uid_t)-1, NULL, SESSION_KIND_DAEMON,
		    NULL, 0, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "no-user id") != NULL,
		    "uid_ok: (uid_t)-1 is refused");

		/* A clean floor uid, absent from the live table, is admitted. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR, NULL,
		    SESSION_KIND_CONTAINER, taken, 1, errbuf,
		    sizeof(errbuf)) == 0,
		    "uid_ok: a fresh floor uid is admitted");

		/* One a live session already holds is refused. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR + 1, NULL,
		    SESSION_KIND_CONTAINER, taken, 1, errbuf,
		    sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "already in use") != NULL,
		    "uid_ok: a uid a live session holds is refused");

		/*
		 * A uid a real passwd entry owns is refused.  Real users
		 * sit below the floor, so this fires only where a site put
		 * a passwd entry at or above it; drive it there if one
		 * exists, and note it where the box has none.
		 */
		setpwent();
		while ((pw = getpwent()) != NULL)
			if (pw->pw_uid >= SESSION_UID_FLOOR &&
			    pw->pw_uid < (uid_t)-1) {
				real = pw->pw_uid;
				break;
			}
		endpwent();
		if (real != 0)
			ASSERT(session_uid_ok(real, NULL,
			    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
			    sizeof(errbuf)) == -1 &&
			    strstr(errbuf, "real user") != NULL,
			    "uid_ok: a real user's number is refused");
		else
			printf("  (no passwd entry at/above the floor; "
			    "real-user refusal not exercised here)\n");

		/*
		 * run_gid becomes this number too, so a uid that names a
		 * real group is refused even when no user owns it.
		 * Deterministic via the getgrgid interposer at TEST_REAL_GID
		 * (no passwd entry there, so the group check is what fires).
		 */
		ASSERT(session_uid_ok(TEST_REAL_GID, NULL,
		    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
		    sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "real group") != NULL,
		    "uid_ok: a uid that names a real group is refused");
		/*
		 * The session's own: the user and the group at its uid named
		 * as the session, the user's comment the install's mark.
		 * A group alone of the session's name, a directory's user
		 * of its name without the mark, another session's name: a
		 * real account, refused.
		 */
		ASSERT(session_uid_ok(TEST_OWN_UID, "swm-test-own",
		    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
		    sizeof(errbuf)) == 0,
		    "uid_ok: the session's own account is admitted");
		ASSERT(session_uid_ok(TEST_REAL_GID, "swm-test-grp",
		    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
		    sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "real group") != NULL,
		    "uid_ok: a group of the session's name alone is refused");
		ASSERT(session_uid_ok(TEST_LDAP_UID, "swm-test-ldap",
		    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
		    sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "real user") != NULL,
		    "uid_ok: an unmarked user of its name is refused");
		ASSERT(session_uid_ok(TEST_OWN_UID, "dev-a",
		    SESSION_KIND_CONTAINER, NULL, 0, errbuf,
		    sizeof(errbuf)) == -1,
		    "uid_ok: another session's name is refused");
	}
	tests_passed++;
	printf("PASS: session uid: explicit, floored, and the authority\n");
}

static void
test_share(void)
{
	struct session_config	cfg;
	char			errbuf[256];
	char			dir[] = "/tmp/swmshare.XXXXXX";
	struct stat		st;

	tests_run++;

	/* validate: the share is container-only for now. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = SESSION_UID_FLOOR;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "container") != NULL,
	    "validate: the share is refused on a daemon");

	/* validate: share_dir must be absolute. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = "relative/share";
	cfg.share_gid = SESSION_UID_FLOOR;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "absolute") != NULL,
	    "validate: a relative share_dir is refused");

	/* validate: share_gid clears the floor. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = SESSION_UID_FLOOR - 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "below the floor") != NULL,
	    "validate: a share_gid below the floor is refused");

	/* validate: share_gid must stay below (gid_t)-1. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = (gid_t)-1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "no-group") != NULL,
	    "validate: a share_gid of (gid_t)-1 is refused");

	/* validate: a NULL share_dir is refused (not dereferenced). */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = NULL;
	cfg.share_gid = SESSION_UID_FLOOR;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "absolute") != NULL,
	    "validate: a NULL share_dir is refused");

	/* validate: an over-long share_dir is refused. */
	{
		char	longp[SESSION_PATH_MAX + 8];

		longp[0] = '/';
		memset(longp + 1, 'a', sizeof(longp) - 2);
		longp[sizeof(longp) - 1] = '\0';
		default_config(&cfg);
		cfg.kind = SESSION_KIND_CONTAINER;
		cfg.share = 1;
		cfg.share_dir = longp;
		cfg.share_gid = SESSION_UID_FLOOR;
		ASSERT(session_config_validate(&cfg, errbuf,
		    sizeof(errbuf)) == -1 && strstr(errbuf, "longer") != NULL,
		    "validate: an over-long share_dir is refused");
	}

	/*
	 * validate: a share_gid that names a real host group is refused.
	 * Deterministic via the getgrgid interposer at TEST_REAL_GID.
	 */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = TEST_REAL_GID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "real group") != NULL,
	    "validate: a share_gid naming a real group is refused");

	/* validate: the one real group allowed, SESSION_SHARE_HOST_GROUP. */
	cfg.share_gid = TEST_SHARE_GID;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "validate: a share_gid naming " SESSION_SHARE_HOST_GROUP
	    " passes");

	/* validate: a valid container share passes. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.share = 1;
	cfg.share_dir = "/srv/share";
	cfg.share_gid = SESSION_UID_FLOOR;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "validate: a valid container share passes");

	/*
	 * session_share_open is the monitor's gate.  The accept path needs
	 * a root-owned dir (the container e2e covers it); here, unprivileged,
	 * drive the refusals on a dir we own.
	 */
	if (mkdtemp(dir) == NULL) {
		printf("  (mkdtemp failed; share_open refusals not tested)\n");
	} else {
		default_config(&cfg);
		cfg.share = 1;
		cfg.share_dir = dir;

		/* No setgid bit: refused. */
		(void)chmod(dir, 0775);
		cfg.share_gid = SESSION_UID_FLOOR;
		ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "setgid") != NULL,
		    "share_open: a dir without setgid is refused");

		/* Setgid, but its group is not share_gid: refused. */
		(void)chmod(dir, 02775);
		(void)stat(dir, &st);
		cfg.share_gid = (gid_t)st.st_gid + 1;
		ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "share_gid") != NULL,
		    "share_open: a wrong group is refused");

		/* Right group, but owned by us, not root: refused. */
		if (geteuid() != 0) {
			cfg.share_gid = (gid_t)st.st_gid;
			ASSERT(session_share_open(&cfg, errbuf,
			    sizeof(errbuf)) == -1 &&
			    strstr(errbuf, "root") != NULL,
			    "share_open: a non-root owner is refused");
		} else {
			printf("  (running as root; non-root-owner refusal "
			    "not exercised here)\n");
		}

		/* A share_dir that cannot be opened is refused. */
		cfg.share_dir = "/nonexistent/swmshare/xyzzy";
		cfg.share_gid = SESSION_UID_FLOOR;
		ASSERT(session_share_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "cannot open") != NULL,
		    "share_open: a share_dir that will not open is refused");

		/* The inode guard: the fd's dir matches itself, not another. */
		{
			int	dfd = open(dir, O_RDONLY | O_DIRECTORY);

			if (dfd >= 0) {
				ASSERT(session_same_inode(dfd, dir) == 1,
				    "same_inode: the fd's own dir matches");
				ASSERT(session_same_inode(dfd, "/tmp") == 0,
				    "same_inode: a different dir does not match");
				(void)close(dfd);
			}
		}

		(void)rmdir(dir);
	}

	tests_passed++;
	printf("PASS: share: validated, and the monitor's gate\n");
}

/*
 * The template class: validate refuses it off a vm or without an image;
 * the one-writer lock refuses a second concurrent updater; and, where
 * the filesystem carries user xattrs, a crash-dirty image is refused
 * until resume clears it.  The image lives in the cwd, not /tmp, because
 * user xattrs need a real filesystem (as test_vblk does for O_DIRECT).
 */
/*
 * A disposable's reach cut to its starter's (session_reach_cap): all
 * leaves its own, none leaves none, guest and lan share nothing, and a
 * value not a reach is none.
 */
static void
test_reach_cap(void)
{
	TEST(reach_cap);
	ASSERT(session_reach_cap(SESSION_REACH_GUEST, SESSION_REACH_FULL) ==
	    SESSION_REACH_GUEST, "reach cap: a job's, the host's all, its own");
	ASSERT(session_reach_cap(SESSION_REACH_FULL, SESSION_REACH_GUEST) ==
	    SESSION_REACH_GUEST, "reach cap: a full shape of a guest: guest");
	ASSERT(session_reach_cap(SESSION_REACH_FULL, SESSION_REACH_NONE) ==
	    SESSION_REACH_NONE, "reach cap: of a session with none: none");
	ASSERT(session_reach_cap(SESSION_REACH_LAN, SESSION_REACH_LAN) ==
	    SESSION_REACH_LAN, "reach cap: lan of lan: lan");
	ASSERT(session_reach_cap(SESSION_REACH_GUEST, SESSION_REACH_LAN) ==
	    SESSION_REACH_NONE && session_reach_cap(SESSION_REACH_LAN,
	    SESSION_REACH_GUEST) == SESSION_REACH_NONE,
	    "reach cap: guest and lan share nothing: none");
	ASSERT(session_reach_cap(0, SESSION_REACH_FULL) == SESSION_REACH_NONE &&
	    session_reach_cap(SESSION_REACH_FULL, 9) == SESSION_REACH_NONE,
	    "reach cap: a value not a reach: none");
	PASS();
}

static void
test_template(void)
{
	struct session_config	cfg;
	char			errbuf[256];
	char			cwd[2048];
	char			path[4096];
	char			pv = '1';
	int			fd, lk = -1, lk2 = -1, xattr_ok, i;

	tests_run++;

	/* A container cannot be a template — and refused for THAT reason. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.sclass = SESSION_CLASS_TEMPLATE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "vm session") != NULL,
	    "template: refused on a container, because it is not a vm");

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_TEMPLATE;
	cfg.disk_path = NULL;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_disk") != NULL,
	    "template: refused without a disk image");

	/* An unsupported class value is refused, not treated as none. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_DISPOSABLE + 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "unsupported") != NULL,
	    "template: an unsupported class value is refused");

	/* A disposable is a vm, and holds no GPU for the boot. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "disposable") != NULL,
	    "disposable: refused on a container");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	cfg.gpu_use = SESSION_GPU_COMPUTE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "disposable") != NULL,
	    "disposable: refused computing on a GPU");
	cfg.gpu_use = SESSION_GPU_GRAPHICS;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "disposable: graphics, a shared path's, taken");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "disposable: a vm is taken");
	/*
	 * A nat disposable, its uid the monitor's from the top of the
	 * range: taken at each reach, its /30 its slot's, after the
	 * switch's tags and below every uid's; any other's still its uid's.
	 */
	cfg.net = SESSION_NET_NAT;
	cfg.session_uid = SESSION_DISP_UID(SESSION_DISP_UIDS - 1);
	for (i = 0; i < 3; i++) {
		cfg.reach = i == 0 ? SESSION_REACH_GUEST : i == 1 ?
		    SESSION_REACH_LAN : SESSION_REACH_FULL;
		ASSERT(session_config_validate(&cfg, errbuf,
		    sizeof(errbuf)) == 0, "disposable: nat at each reach");
	}
	ASSERT(session_nat_index(SESSION_DISP_UID(0)) == BUS_NET_TAG_MAX + 1,
	    "disposable: slot 0's nat index is the first after the tags");
	ASSERT(session_nat_index(SESSION_DISP_UID(SESSION_DISP_UIDS - 1)) ==
	    BUS_NET_TAG_MAX + SESSION_DISP_UIDS,
	    "disposable: the last slot's nat index, one a slot");
	ASSERT(session_nat_index(SESSION_DISP_UID(SESSION_DISP_UIDS - 1)) <
	    SESSION_UID_FLOOR,
	    "disposable: every slot's nat index below the uids'");
	ASSERT(session_nat_index(500042) == 500042,
	    "a session's nat index is its uid, as before");
	cfg.net = SESSION_NET_NONE;
	cfg.session_uid = SESSION_UID_FLOOR;
	cfg.kernel_path = "/k";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "disposable kernel") != NULL,
	    "disposable: its own session_kernel refused");
	cfg.kernel_path = NULL;
	/* A share that passes every share check: refused all the same. */
	cfg.share = 1;
	cfg.share_dir = "/srv";
	cfg.share_gid = SESSION_UID_FLOOR + 4242;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_share") != NULL,
	    "disposable: a share refused");
	cfg.share = 0;
	cfg.share_dir = NULL;
	cfg.share_gid = 0;
	cfg.net = SESSION_NET_NONE;
	ASSERT(strcmp(session_flavor(&cfg), "disposable-nonet") == 0,
	    "disposable: with no network, the kernel with no IP stack");
	cfg.net = SESSION_NET_SWITCH;
	ASSERT(strcmp(session_flavor(&cfg), "disposable") == 0,
	    "disposable: with a network, the disposable kernel");
	cfg.sclass = SESSION_CLASS_NONE;
	ASSERT(strcmp(session_flavor(&cfg), "guest-std") == 0,
	    "a session that is not a disposable: guest-std");

	/* A disposable's uid is the monitor's to give, to a disposable alone. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = SESSION_DISP_UID(0);
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "disposable's") != NULL,
	    "disposable: the first of its uids refused to a session");
	cfg.session_uid = SESSION_DISP_UID(SESSION_DISP_UIDS - 1);
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "disposable: the last of its uids refused to a session");
	cfg.session_uid = SESSION_DISP_UID_BASE - 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "vmm-gfx's") != NULL,
	    "the top vmm-gfx uids, below the disposables', refused to a "
	    "session");
	cfg.session_uid = SESSION_GFX_HI_BASE - 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "the uid below them taken by a session");
	cfg.sclass = SESSION_CLASS_DISPOSABLE;
	cfg.session_uid = SESSION_DISP_UID(0);
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    session_uid_ok(cfg.session_uid, "dsp-1", cfg.kind, NULL, 0,
	    errbuf, sizeof(errbuf)) == 0,
	    "disposable: a uid of its range taken, as the monitor gave it");

	/* session_gpu: a VM's ask for the held GPU; nothing else's. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.gpu_use = SESSION_GPU_GRAPHICS;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_gpu is only for a vm") != NULL,
	    "session_gpu: refused on a container");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.gpu_use = SESSION_GPU_COMPUTE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_gpu is only for a vm") != NULL,
	    "session_gpu: compute refused on a container");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.gpu_use = SESSION_GPU_COMPUTE;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "session_gpu: compute on a vm validates");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.gpu_use = SESSION_GPU_COMPUTE + 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "unsupported session_gpu") != NULL,
	    "session_gpu: a value past compute refused");

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.resume = 1;			/* resume, but no template class */
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "resume: refused without the template class");

	/* An absolute path (vm_path_check demands it) on the cwd's real fs. */
	ASSERT(getcwd(cwd, sizeof(cwd)) != NULL, "template: getcwd");
	(void)snprintf(path, sizeof(path), "%s/swm-tmpl-XXXXXX", cwd);
	fd = mkstemp(path);
	ASSERT(fd >= 0, "template: a scratch image is made");
	/* Does this fs carry user xattrs?  Decides whether crash detection
	 * (the dirty mark) can be tested here, or only the flock. */
	xattr_ok = fsetxattr(fd, "user.swm_probe", &pv, 1, 0) == 0;
	if (xattr_ok)
		(void)fremovexattr(fd, "user.swm_probe");
	(void)close(fd);

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.sclass = SESSION_CLASS_TEMPLATE;
	cfg.disk_path = path;
	cfg.resume = 0;
	cfg.gpu_use = SESSION_GPU_GRAPHICS;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "template: a vm with an image validates, session_gpu graphics "
	    "too");
	cfg.gpu_use = SESSION_GPU_NONE;

	/* The lock reopens disk_fd, so open the image as the VMM would. */
	ASSERT((cfg.disk_fd = open(path, O_RDWR | O_CLOEXEC)) >= 0,
	    "template: the image opens for the lock");

	/* No image fd to lock is refused, said. */
	{
		struct session_config	nofd = cfg;

		nofd.disk_fd = 0;
		ASSERT(session_template_lock(&nofd, &lk2, errbuf,
		    sizeof(errbuf)) == -1 && strstr(errbuf, "no image") != NULL,
		    "template: a lock with no image fd is refused");
	}

	/* One writer: a second lock on the same image is refused. */
	ASSERT(session_template_lock(&cfg, &lk, errbuf, sizeof(errbuf)) == 0 &&
	    lk >= 0, "template: the first updater takes the lock");
	ASSERT(session_template_lock(&cfg, &lk2, errbuf, sizeof(errbuf)) == -1 &&
	    lk2 == -1, "template: a second updater is refused");

	/* A clean exit clears the mark; the next start is allowed. */
	session_template_unlock(lk, 1);
	ASSERT(session_template_lock(&cfg, &lk, errbuf, sizeof(errbuf)) == 0,
	    "template: a clean image locks again");

	/* A crash (unclean exit) leaves the mark. */
	session_template_unlock(lk, 0);
	if (xattr_ok) {
		ASSERT(session_template_lock(&cfg, &lk, errbuf,
		    sizeof(errbuf)) == -1,
		    "template: a crash-dirty image is refused");
		cfg.resume = 1;
		ASSERT(session_template_lock(&cfg, &lk, errbuf,
		    sizeof(errbuf)) == 0,
		    "template: resume clears a crash-dirty image");
		session_template_unlock(lk, 1);
	} else {
		ASSERT(session_template_lock(&cfg, &lk, errbuf,
		    sizeof(errbuf)) == 0,
		    "template: locks where the fs carries no xattrs");
		session_template_unlock(lk, 1);
	}

	(void)close(cfg.disk_fd);
	(void)unlink(path);
	tests_passed++;
	printf("PASS: template one-writer lock\n");
}

/*
 * A VM's vcpus: session_vcpus becomes the VMM's -c; none means the
 * smallest of SESSION_VCPUS_DEFAULT_MAX, the online CPUs and the cpu
 * quota in whole CPUs; the net VM gets no -c; and the range, and a vm's
 * alone, are what the validator takes.
 */
static void
test_vm_vcpus(void)
{
	struct session_config	cfg;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			errbuf[256];
	const char		*c;
	int			i;

	tests_run++;

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	ASSERT(session_vm_vcpus(&cfg, 32) == SESSION_VCPUS_DEFAULT_MAX,
	    "vcpus: unset, many CPUs: the default's most");
	ASSERT(session_vm_vcpus(&cfg, 3) == 3,
	    "vcpus: unset, three CPUs online: three");
	ASSERT(session_vm_vcpus(&cfg, -1) == SESSION_VCPUS_DEFAULT_MAX,
	    "vcpus: unset, the CPU count unknown: the default's most");
	cfg.cg_cpu_max = 250;
	ASSERT(session_vm_vcpus(&cfg, 32) == 3,
	    "vcpus: unset, a quota of 250%: three, never past it");
	cfg.cg_cpu_max = 50;
	ASSERT(session_vm_vcpus(&cfg, 32) == 1,
	    "vcpus: unset, half a CPU's quota: one, never none");
	cfg.cg_cpu_max = 0;
	cfg.vm_vcpus = 12;
	ASSERT(session_vm_vcpus(&cfg, 4) == 12,
	    "vcpus: named, the session's word stands");

	cfg.daemon_path = "/usr/bin/swm-vmm";
	cfg.bus_fd = 5;
	cfg.session_uid = 500042;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "vcpus: a vm builds an argv");
	for (c = NULL, i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-c") == 0)
			c = argv[i + 1];
	ASSERT(c != NULL && strcmp(c, "12") == 0, "vcpus: -c carries them");
	cfg.net = SESSION_NET_TRUNK;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "vcpus: the trunk builds an argv");
	for (c = NULL, i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-c") == 0)
			c = argv[i + 1];
	ASSERT(c == NULL, "vcpus: the net VM gets no -c, the VMM's one");

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 500042;
	cfg.vm_vcpus = SESSION_VCPUS_MAX;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "vcpus: the most validates");
	cfg.vm_vcpus = SESSION_VCPUS_MAX + 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_vcpus") != NULL,
	    "vcpus: one past the most is refused");
	cfg.vm_vcpus = -1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "vcpus: a negative count is refused");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.vm_vcpus = 2;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "a vm's alone") != NULL,
	    "vcpus: a non-vm's are refused");

	tests_passed++;
	printf("PASS: vcpus: the default, the argv, the range\n");
}

/*
 * Per-session guest RAM: session_ram becomes the VMM's -m; none means
 * the VMM's own default; and a value above cg_mem_max is refused, since
 * the guest faulting it in would OOM-kill the capped VMM.
 */
static void
test_vm_ram(void)
{
	struct session_config	cfg;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			errbuf[256];
	int			i, saw_m;

	tests_run++;

	default_config(&cfg);
	cfg.daemon_path = "/usr/bin/swm-vmm";
	cfg.bus_fd = 5;
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 500042;
	cfg.vm_ram = 3ULL << 30;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "vm_ram: a vm with ram builds an argv");
	saw_m = 0;
	for (i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-m") == 0 && argv[i + 1] != NULL &&
		    strcmp(argv[i + 1], "3221225472") == 0)
			saw_m = 1;
	ASSERT(saw_m, "vm_ram: -m carries the byte count");

	cfg.vm_ram = 0;			/* none: the VMM takes its default */
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "vm_ram: a vm without ram builds an argv");
	saw_m = 0;
	for (i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-m") == 0)
			saw_m = 1;
	ASSERT(!saw_m, "vm_ram: no -m when the session names none");

	/* A non-vm with ram set (a misconfig) emits no -m either. */
	default_config(&cfg);
	cfg.daemon_path = "/usr/bin/swm-vmm";
	cfg.bus_fd = 5;
	cfg.kind = SESSION_KIND_DAEMON;
	cfg.vm_ram = 3ULL << 30;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0,
	    "vm_ram: a non-vm builds an argv");
	saw_m = 0;
	for (i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-m") == 0)
			saw_m = 1;
	ASSERT(!saw_m, "vm_ram: no -m on a non-vm even with ram set");

	/* Above cg_mem_max is a refused contradiction; within it validates. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 500042;
	cfg.vm_ram = 3ULL << 30;
	cfg.cg_mem_max = 1ULL << 30;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "cg_mem_max") != NULL,
	    "vm_ram: ram above cg_mem_max is refused");
	cfg.vm_ram = 1ULL << 30;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "vm_ram: ram within cg_mem_max validates");

	/* The blind spot: no session_ram means the default RAM, which a low
	 * cg_mem_max still contradicts. */
	cfg.vm_ram = 0;			/* effective RAM = the VMM default (3 GiB) */
	cfg.cg_mem_max = 1ULL << 30;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "cg_mem_max") != NULL,
	    "vm_ram: the default RAM above cg_mem_max is refused");

	/* session_ram with no cap validates (the relation needs a cap). */
	cfg.vm_ram = 3ULL << 30;
	cfg.cg_mem_max = 0;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "vm_ram: ram with no cg_mem_max validates");

	tests_passed++;
	printf("PASS: vm_ram argv and the cg_mem_max relation\n");
}

/*
 * The opens are made as the session's user: a launcher that is root
 * must not open for a session what the session could not open for
 * itself.  Root only, and the case check-root exists for.
 */
static void
test_vm_files_as_user(void)
{
	struct session_config	cfg;
	struct passwd		*pw;
	char			dir[] = "/tmp/vmuser-XXXXXX";
	char			secret[PATH_MAX], open_[PATH_MAX], errbuf[256];
	gid_t			groups[64];
	int			fd, ng, sig;

	tests_run++;
	if (geteuid() != 0)
		SKIP("not root");
	pw = getpwnam("nobody");
	if (pw == NULL || pw->pw_uid == 0)
		SKIP("no nobody user");
	if (mkdtemp(dir) == NULL)
		FAIL("as user: mkdtemp");
	if (chmod(dir, 0755) != 0)
		FAIL("as user: chmod");
	snprintf(secret, sizeof(secret), "%s/secret", dir);
	snprintf(open_, sizeof(open_), "%s/open", dir);
	fd = open(secret, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || write(fd, "x\n", 2) != 2 || close(fd) != 0)
		FAIL("as user: cannot write the root-only file");
	fd = open(open_, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, "y\n", 2) != 2 || close(fd) != 0)
		FAIL("as user: cannot write the readable file");
	ng = getgroups(64, groups);
	/* The monitor's: die with the launcher, never dump. */
	if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 ||
	    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		FAIL("as user: prctl");

	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.run_uid = pw->pw_uid;
	cfg.run_gid = pw->pw_gid;
	cfg.kernel_path = secret;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "Permission denied") != NULL,
	    "as user: root refuses to open for the session a file only root "
	    "can read");
	ASSERT(geteuid() == 0 && getegid() == 0 && getgroups(64, groups) == ng,
	    "as user: the launcher is root again, its groups given back");
	ASSERT(prctl(PR_GET_PDEATHSIG, &sig, 0, 0, 0) == 0 && sig == SIGTERM &&
	    prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0,
	    "as user: the parent-death signal armed again, still no dump");
	(void)prctl(PR_SET_PDEATHSIG, 0, 0, 0, 0);
	(void)prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
	cfg.kernel_path = open_;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "as user: a file the session's user can read opens");
	session_vm_files_close(&cfg);
	cfg.kernel_path = secret;
	cfg.run_uid = 0;
	cfg.run_gid = 0;
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "as user: with no identity change the launcher opens as itself");
	session_vm_files_close(&cfg);
	unlink(secret);
	unlink(open_);
	rmdir(dir);
	tests_passed++;
	printf("PASS: vm files: opened as the session's user\n");
}

static void
test_validate_null_config(void)
{
	TEST(validate_null_config);
	ASSERT(session_config_validate(NULL, NULL, 0) == -1,
	    "NULL config should fail");
	PASS();
}

static void
test_validate_empty_name(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_empty_name);
	default_config(&cfg);
	cfg.name = "";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty name should fail");
	ASSERT(strstr(errbuf, "name") != NULL,
	    "error should mention name");
	PASS();
}

static void
test_validate_null_name(void)
{
	struct session_config	cfg;

	TEST(validate_null_name);
	default_config(&cfg);
	cfg.name = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL name should fail");
	PASS();
}

static void
test_validate_long_name(void)
{
	struct session_config	cfg;
	char			longname[SESSION_NAME_MAX + 1];

	TEST(validate_long_name);
	default_config(&cfg);
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	cfg.name = longname;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "name >= SESSION_NAME_MAX should fail");
	PASS();
}

static void
test_validate_empty_rootfs(void)
{
	struct session_config	cfg;

	TEST(validate_empty_rootfs);
	default_config(&cfg);
	cfg.rootfs = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty rootfs should fail");
	PASS();
}

static void
test_validate_null_rootfs(void)
{
	struct session_config	cfg;

	TEST(validate_null_rootfs);
	default_config(&cfg);
	cfg.rootfs = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL rootfs should fail");
	PASS();
}

static void
test_validate_rootfs_host(void)
{
	struct session_config	cfg;
	char			errbuf[256];
	int			r;

	TEST(validate_rootfs_host);
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_CONTAINER;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "a container's host rootfs '/' passes with the tests' flag");
	session_allow_host_rootfs = 0;
	errbuf[0] = '\0';
	r = session_config_validate(&cfg, errbuf, sizeof(errbuf));
	session_allow_host_rootfs = 1;
	ASSERT(r == -1 &&
	    strstr(errbuf, "session_rootfs must be /srv/<label>") != NULL,
	    "a container's host rootfs '/' refused with the flag clear");
	cfg.kind = SESSION_KIND_DAEMON;
	session_allow_host_rootfs = 0;
	r = session_config_validate(&cfg, NULL, 0);
	session_allow_host_rootfs = 1;
	ASSERT(r == 0,
	    "a daemon's '/', the host's root it runs on, passes with it clear");
	PASS();
}

/*
 * A container's or a daemon's rootfs is root's store's: /srv and one label,
 * or "/" (the flag); a VM's is a placeholder.  Each refusal says the rule; an
 * image path is no root, a root path no image.
 */
static void
test_validate_rootfs_store(void)
{
	static const struct {
		int		 kind;
		const char	*rootfs;
		int		 ok;
	} rows[] = {
		{ SESSION_KIND_CONTAINER, "/srv/a", 1 },
		{ SESSION_KIND_CONTAINER, "/srv/void-2.0_x", 1 },
		{ SESSION_KIND_DAEMON, "/srv/a", 1 },
		{ SESSION_KIND_VM, "/", 1 },
		{ SESSION_KIND_VM, "/any/placeholder", 1 },
		{ SESSION_KIND_CONTAINER, "/srv", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/", 0 },
		{ SESSION_KIND_CONTAINER, "//srv/a", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/../x", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/.", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/..", 0 },
		{ SESSION_KIND_CONTAINER, "/srvx/a", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/a/b", 0 },
		{ SESSION_KIND_CONTAINER, "/srv/a:b", 0 },
		{ SESSION_KIND_CONTAINER, "/swmdata/images/a", 0 },
		{ SESSION_KIND_CONTAINER, "/tmp/scrotwm-test-rootfs", 0 },
		{ SESSION_KIND_DAEMON, "/usr", 0 },
	};
	struct session_config	cfg;
	char			errbuf[256], label[SESSION_IMAGE_LABEL_MAX + 2];
	char			path[sizeof(SESSION_ROOTS_ROOT) + sizeof(label)];
	size_t			i;
	int			ok = 1, r;

	TEST(validate_rootfs_store);
	for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		default_config(&cfg);
		cfg.kind = rows[i].kind;
		cfg.rootfs = rows[i].rootfs;
		if (cfg.kind == SESSION_KIND_VM)
			cfg.kernel_path = "/boot/vmlinuz";
		errbuf[0] = '\0';
		r = session_config_validate(&cfg, errbuf, sizeof(errbuf));
		if (rows[i].ok ? r != 0 : (r != -1 || strstr(errbuf,
		    "session_rootfs must be /srv/<label>") == NULL)) {
			printf("    row %zu: %s: %d, '%s'\n", i, rows[i].rootfs,
			    r, errbuf);
			ok = 0;
		}
	}
	ASSERT(ok, "rootfs: /srv/<label> or the flagged \"/\" for a container "
	    "or a daemon, each refusal the rule; a VM's a placeholder");
	/* The label's bound: 128 bytes pass, 129 do not. */
	memset(label, 'a', sizeof(label));
	label[SESSION_IMAGE_LABEL_MAX] = '\0';
	(void)snprintf(path, sizeof(path), SESSION_ROOTS_ROOT "/%s", label);
	default_config(&cfg);
	cfg.rootfs = path;
	ok = session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0;
	label[SESSION_IMAGE_LABEL_MAX] = 'a';
	label[SESSION_IMAGE_LABEL_MAX + 1] = '\0';
	(void)snprintf(path, sizeof(path), SESSION_ROOTS_ROOT "/%s", label);
	errbuf[0] = '\0';
	ASSERT(ok && session_config_validate(&cfg, errbuf, sizeof(errbuf)) ==
	    -1 && strstr(errbuf, "session_rootfs must be") != NULL,
	    "rootfs: a 128-byte label passes, 129 bytes do not");
	/* A root path is no image, an image path no root. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.image = SESSION_ROOTS_ROOT "/a";
	errbuf[0] = '\0';
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "session_image must be") != NULL,
	    "rootfs: a root's path is no image");
	PASS();
}

/*
 * The mounts a root's store asks for: no dst at or under another's, in
 * either order, on '/' boundaries; /run itself reserved, under it free.
 */
static void
test_validate_mount_store(void)
{
	static const struct {
		const char	*dst0, *dst1, *src1;
		int		 flags1, ok;
		const char	*want;
	} rows[] = {
		{ "/a", "/a/b", "/usr", SESSION_MOUNT_RO, 0, "at or under" },
		{ "/a/b", "/a", "/usr", SESSION_MOUNT_RO, 0, "at or under" },
		{ "/a", "/a", "/usr", SESSION_MOUNT_RO, 0, "at or under" },
		{ "/a", "/ab", "/usr", SESSION_MOUNT_RO, 1, NULL },
		{ "/ab", "/a", "/usr", SESSION_MOUNT_RO, 1, NULL },
		{ "/a", "/run", "/usr", SESSION_MOUNT_RO, 0, "reserved" },
		{ "/a", "/run/x", "/usr", SESSION_MOUNT_RO, 1, NULL },
	};
	struct session_config	cfg;
	char			errbuf[256];
	size_t			i;
	int			ok = 1, r;

	TEST(validate_mount_store);
	for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		default_config(&cfg);
		cfg.mounts[0].src = "/usr";
		cfg.mounts[0].dst = rows[i].dst0;
		cfg.mounts[0].flags = SESSION_MOUNT_RO;
		cfg.mounts[1].src = rows[i].src1;
		cfg.mounts[1].dst = rows[i].dst1;
		cfg.mounts[1].flags = rows[i].flags1;
		cfg.nmounts = 2;
		errbuf[0] = '\0';
		r = session_config_validate(&cfg, errbuf, sizeof(errbuf));
		if (rows[i].ok ? r != 0 : (r != -1 ||
		    strstr(errbuf, rows[i].want) == NULL)) {
			printf("    row %zu: %s, %s: %d, '%s'\n", i,
			    rows[i].dst0, rows[i].dst1, r, errbuf);
			ok = 0;
		}
	}
	ASSERT(ok, "mounts: no dst at or under another's, in either order; "
	    "/run itself reserved");
	PASS();
}

static void
test_validate_rootfs_relative(void)
{
	struct session_config	cfg;
	char			errbuf[256];

	TEST(validate_rootfs_relative);
	default_config(&cfg);
	cfg.rootfs = "relative/path";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "relative rootfs should fail");
	ASSERT(strstr(errbuf, "absolute") != NULL,
	    "errbuf should mention absolute");
	PASS();
}

/*
 * socket_path is unused in bus mode (fd via socketpair).
 * Empty and NULL are valid — validate must not reject them.
 */
static void
test_validate_empty_socket(void)
{
	struct session_config	cfg;

	TEST(validate_empty_socket);
	default_config(&cfg);
	cfg.socket_path = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "empty socket_path is valid (bus mode)");
	PASS();
}

static void
test_validate_null_socket(void)
{
	struct session_config	cfg;

	TEST(validate_null_socket);
	default_config(&cfg);
	cfg.socket_path = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NULL socket_path is valid (bus mode)");
	PASS();
}

static void
test_validate_empty_daemon(void)
{
	struct session_config	cfg;

	TEST(validate_empty_daemon);
	default_config(&cfg);
	cfg.daemon_path = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty daemon_path should fail");
	PASS();
}

static void
test_validate_null_daemon(void)
{
	struct session_config	cfg;

	TEST(validate_null_daemon);
	default_config(&cfg);
	cfg.daemon_path = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL daemon_path should fail");
	PASS();
}

static void
test_validate_bad_net(void)
{
	struct session_config	cfg;

	TEST(validate_bad_net);
	default_config(&cfg);
	cfg.net = 99;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "invalid net policy should fail");
	PASS();
}

static void
test_validate_zero_net(void)
{
	struct session_config	cfg;

	TEST(validate_zero_net);
	default_config(&cfg);
	cfg.net = 0;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "zero net policy should fail");
	PASS();
}

static void
test_validate_negative_nmounts(void)
{
	struct session_config	cfg;

	TEST(validate_negative_nmounts);
	default_config(&cfg);
	cfg.nmounts = -1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "negative nmounts should fail");
	PASS();
}

static void
test_validate_too_many_mounts(void)
{
	struct session_config	cfg;

	TEST(validate_too_many_mounts);
	default_config(&cfg);
	cfg.nmounts = SESSION_MOUNTS_MAX + 1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "nmounts > max should fail");
	PASS();
}

static void
test_validate_valid_config(void)
{
	struct session_config	cfg;

	TEST(validate_valid_config);
	default_config(&cfg);
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "valid config should pass");
	PASS();
}

static void
test_validate_valid_with_mounts(void)
{
	struct session_config	cfg;

	TEST(validate_valid_with_mounts);
	default_config(&cfg);
	cfg.mounts[0].src = "/home/user/code";
	cfg.mounts[0].dst = "/code";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;	/* 1 */
	cfg.mounts[1].src = "/home/user/docs";
	cfg.mounts[1].dst = "/docs";
	cfg.mounts[1].flags = SESSION_MOUNT_RO;	/* 2 */
	cfg.nmounts = 2;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "valid config with mounts should pass");
	PASS();
}

static void
test_validate_max_mounts(void)
{
	struct session_config	cfg;
	int			i;
	char			dsts[SESSION_MOUNTS_MAX][16];

	TEST(validate_max_mounts);
	default_config(&cfg);
	cfg.nmounts = SESSION_MOUNTS_MAX;
	for (i = 0; i < SESSION_MOUNTS_MAX; i++) {
		cfg.mounts[i].src = "/src";
		snprintf(dsts[i], sizeof(dsts[i]), "/dst%d", i);
		cfg.mounts[i].dst = dsts[i];
		cfg.mounts[i].flags = SESSION_MOUNT_RO;	/* 2 */
	}
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "max mounts should pass");
	PASS();
}

static void
test_validate_all_net_policies(void)
{
	struct session_config	cfg;

	TEST(validate_all_net_policies);
	default_config(&cfg);
	cfg.net = SESSION_NET_NONE;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_NONE should pass");
	cfg.net = SESSION_NET_HOST;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_HOST should pass");
	PASS();
}

/*
 * A nat or a switch path carries its reach: guest, lan or full; none, 0 or
 * past full is refused.  Other paths take any.
 */
static void
test_validate_reach(void)
{
	struct session_config	cfg;
	int			r, ok = 1;

	TEST(validate_reach);
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.net = SESSION_NET_NAT;
	for (r = 0; r <= SESSION_REACH_FULL + 1; r++) {
		cfg.reach = r;
		ok = ok && (session_config_validate(&cfg, NULL, 0) == 0) ==
		    (r >= SESSION_REACH_GUEST && r <= SESSION_REACH_FULL);
	}
	ASSERT(ok, "nat: guest, lan and full pass; 0, none and 5 refused");
	cfg.net = SESSION_NET_NONE;
	cfg.reach = 0;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "none: no reach asked");
	ASSERT(session_reach_net(SESSION_REACH_NONE) == SESSION_NET_NONE &&
	    session_reach_net(SESSION_REACH_GUEST) == SESSION_NET_NAT &&
	    session_reach_net(SESSION_REACH_LAN) == SESSION_NET_NAT &&
	    session_reach_net(SESSION_REACH_FULL) == SESSION_NET_NAT &&
	    session_reach_net(0) == -1 &&
	    session_reach_net(SESSION_REACH_FULL + 1) == -1,
	    "reach to net: none none, the rest nat, no other");
	ASSERT(strcmp(session_reach_name(SESSION_REACH_LAN), "lan") == 0 &&
	    session_reach_name(0) == NULL, "reach names");
	PASS();
}

static void
test_validate_errbuf_null_safe(void)
{
	struct session_config	cfg;

	TEST(validate_errbuf_null_safe);
	default_config(&cfg);
	cfg.name = "";
	/* Should not crash with NULL errbuf. */
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "should fail without crash");
	PASS();
}

static void
test_validate_errbuf_zero_len(void)
{
	struct session_config	cfg;
	char			errbuf[1];

	TEST(validate_errbuf_zero_len);
	default_config(&cfg);
	cfg.name = "";
	errbuf[0] = 'X';
	/* Zero-length buffer — should not write. */
	ASSERT(session_config_validate(&cfg, errbuf, 0) == -1,
	    "should fail");
	PASS();
}

static void
test_validate_mount_null_src(void)
{
	struct session_config	cfg;

	TEST(validate_mount_null_src);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = NULL;
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL mount src should fail");
	PASS();
}

static void
test_validate_mount_empty_src(void)
{
	struct session_config	cfg;

	TEST(validate_mount_empty_src);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "";
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty mount src should fail");
	PASS();
}

static void
test_validate_mount_null_dst(void)
{
	struct session_config	cfg;

	TEST(validate_mount_null_dst);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = NULL;
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL mount dst should fail");
	PASS();
}

static void
test_validate_mount_empty_dst(void)
{
	struct session_config	cfg;

	TEST(validate_mount_empty_dst);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = "";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty mount dst should fail");
	PASS();
}

static void
test_validate_mount_zero_flags(void)
{
	struct session_config	cfg;

	TEST(validate_mount_zero_flags);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = 0;	/* invalid — catches uninitialized */
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "zero mount flags should fail");
	PASS();
}

static void
test_validate_mount_errbuf_mentions_index(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_mount_errbuf_mentions_index);
	default_config(&cfg);
	cfg.nmounts = 3;
	cfg.mounts[0].src = "/a";
	cfg.mounts[0].dst = "/a";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	cfg.mounts[1].src = "/b";
	cfg.mounts[1].dst = "/b";
	cfg.mounts[1].flags = SESSION_MOUNT_RO;
	cfg.mounts[2].src = NULL;
	cfg.mounts[2].dst = "/c";
	cfg.mounts[2].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "should fail on mount[2]");
	ASSERT(strstr(errbuf, "2") != NULL,
	    "error should mention index 2");
	PASS();
}

/*
 * Mount destination sealed-path tests.
 *
 * mount_dst_reserved() blocks mounts targeting / (root), /proc, /dev, /sys,
 * and OLD_ROOT — including children.  Verify each sealed path is rejected
 * and that non-sealed paths are accepted.
 */
static void
test_validate_mount_dst_root(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_root);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to / should be rejected");
	PASS();
}

static void
test_validate_mount_dst_proc(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_proc);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/proc";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /proc should be rejected");
	PASS();
}

static void
test_validate_mount_dst_proc_child(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_proc_child);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/proc/self";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /proc/self should be rejected");
	PASS();
}

static void
test_validate_mount_dst_dev(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_dev);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/dev";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /dev should be rejected");
	PASS();
}

static void
test_validate_mount_dst_dev_child(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_dev_child);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/dev/shm";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /dev/shm should be rejected");
	PASS();
}

static void
test_validate_mount_dst_sys(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_sys);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/sys";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /sys should be rejected");
	PASS();
}

static void
test_validate_mount_dst_sys_child(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_sys_child);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/sys/class/net";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to /sys/class/net should be rejected");
	PASS();
}

static void
test_validate_mount_dst_non_sealed(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_non_sealed);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "/opt";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "mount to /opt should be accepted");
	PASS();
}

static void
test_validate_mount_dst_double_slash(void)
{
	struct session_config	cfg;

	TEST(validate_mount_dst_double_slash);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/host";
	cfg.mounts[0].dst = "//proc";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "mount to //proc (bypass attempt) should be rejected");
	PASS();
}

/* --- Cgroup validation tests --- */

static void
test_validate_cgroup_valid(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_valid);
	default_config(&cfg);
	cfg.cg_mem_max = 512 * 1024 * 1024ULL;
	cfg.cg_mem_high = 256 * 1024 * 1024ULL;
	cfg.cg_pids_max = 100;
	cfg.cg_cpu_weight = 100;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "valid cgroup config should pass");
	PASS();
}

static void
test_validate_cgroup_zeros(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_zeros);
	default_config(&cfg);
	/* All cgroup fields are zero (memset) — no limits. */
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "zero cgroup fields should pass");
	PASS();
}

static void
test_validate_cgroup_cpu_weight_max(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_cpu_weight_max);
	default_config(&cfg);
	cfg.cg_cpu_weight = 10000;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "cpu_weight 10000 should pass");
	PASS();
}

static void
test_validate_cgroup_cpu_weight_over(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_cgroup_cpu_weight_over);
	default_config(&cfg);
	cfg.cg_cpu_weight = 10001;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "cpu_weight 10001 should fail");
	ASSERT(strstr(errbuf, "cg_cpu_weight") != NULL,
	    "error should mention cg_cpu_weight");
	PASS();
}

static void
test_validate_cgroup_high_exceeds_max(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_cgroup_high_exceeds_max);
	default_config(&cfg);
	cfg.cg_mem_max = 100;
	cfg.cg_mem_high = 200;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "mem_high > mem_max should fail");
	ASSERT(strstr(errbuf, "cg_mem_high") != NULL,
	    "error should mention cg_mem_high");
	PASS();
}

static void
test_validate_cgroup_high_equals_max(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_high_equals_max);
	default_config(&cfg);
	cfg.cg_mem_max = 1024;
	cfg.cg_mem_high = 1024;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "mem_high == mem_max should pass");
	PASS();
}

static void
test_validate_cgroup_high_without_max(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_high_without_max);
	default_config(&cfg);
	cfg.cg_mem_high = 1024;
	/* mem_max is 0 (no limit) — high alone is valid. */
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "mem_high without mem_max should pass");
	PASS();
}

static void
test_validate_cgroup_pids_only(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_pids_only);
	default_config(&cfg);
	cfg.cg_pids_max = 50;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "pids_max alone should pass");
	PASS();
}

static void
test_validate_cgroup_cpu_weight_min(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_cpu_weight_min);
	default_config(&cfg);
	cfg.cg_cpu_weight = 1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "cpu_weight 1 should pass");
	PASS();
}

/* --- Name character validation tests --- */

static void
test_validate_name_with_slash(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_name_with_slash);
	default_config(&cfg);
	cfg.name = "foo/bar";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "name with slash should fail");
	ASSERT(strstr(errbuf, "invalid") != NULL,
	    "error should mention invalid");
	PASS();
}

static void
test_validate_name_dotdot(void)
{
	struct session_config	cfg;

	TEST(validate_name_dotdot);
	default_config(&cfg);
	cfg.name = "..";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "name '..' should fail");
	PASS();
}

static void
test_validate_name_leading_dot(void)
{
	struct session_config	cfg;

	TEST(validate_name_leading_dot);
	default_config(&cfg);
	cfg.name = ".hidden";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "name starting with '.' should fail");
	PASS();
}

static void
test_validate_name_dot(void)
{
	struct session_config	cfg;

	TEST(validate_name_dot);
	default_config(&cfg);
	cfg.name = ".";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "name '.' should fail");
	PASS();
}

static void
test_validate_name_traversal(void)
{
	struct session_config	cfg;

	TEST(validate_name_traversal);
	default_config(&cfg);
	cfg.name = "../../etc";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "path traversal name should fail");
	PASS();
}

/* A process's start time, field 22 of its stat: 0 for none. */
static unsigned long long
test_proc_start(pid_t pid)
{
	char			 path[64], buf[1024], *p;
	unsigned long long	 t = 0;
	FILE			*f;
	int			 i;

	(void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	if ((f = fopen(path, "re")) == NULL)
		return (0);
	if (fgets(buf, sizeof(buf), f) != NULL &&
	    (p = strrchr(buf, ')')) != NULL) {
		for (i = 2; i < 22 && p != NULL; i++)
			p = strchr(p + 1, ' ');
		if (p != NULL)
			t = strtoull(p + 1, NULL, 10);
	}
	(void)fclose(f);
	return (t);
}

/* session_cgroups_left's stays: counted. */
static int	cg_stayed;

static void
cg_stays(const char *root, const char *name, uid_t uid)
{
	(void)root;
	(void)name;
	(void)uid;
	cg_stayed++;
}

/* A task of its own in a new cgroup path, pausing: its pid, or -1. */
static pid_t
cg_task(const char *path)
{
	char	procs[SESSION_PATH_MAX + 16], pid_s[16];
	FILE	*f;
	pid_t	 pid;

	if (mkdir(path, 0755) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		for (;;)
			(void)pause();
	}
	if (pid < 0)
		return (-1);
	(void)snprintf(procs, sizeof(procs), "%s/cgroup.procs", path);
	(void)snprintf(pid_s, sizeof(pid_s), "%d", (int)pid);
	if ((f = fopen(procs, "we")) == NULL || fputs(pid_s, f) == EOF ||
	    fclose(f) != 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		return (-1);
	}
	return (pid);
}

/*
 * What a run before left (session_cgroups_left): with another monitor
 * named the owner and alive, nothing swept; with the owner gone, a
 * session's cgroup with a task in it, the task killed and the group
 * gone, this process named the owner after; one already gone,
 * session_cgroup_gone's 0.  As root, and only in a runbox, its process
 * in the box's sup (runbox.c): on a host it would end every session.
 */
static void
test_cgroups_left(void)
{
	char	 path[SESSION_PATH_MAX], line[64], rec[64];
	FILE	*f;
	pid_t	 pid, other;
	ssize_t	 n;
	int	 status = 0, boxed = 0, swept;

	TEST(cgroups_left);
	if (geteuid() != 0)
		SKIP("not root");
	if ((f = fopen("/proc/self/cgroup", "re")) != NULL) {
		boxed = fgets(line, sizeof(line), f) != NULL &&
		    strcmp(line, "0::/sup\n") == 0;
		(void)fclose(f);
	}
	if (!boxed) {
		/* Not a box: noted, passed (FAIL_ON_SKIP runs it boxed). */
		printf("(not in a runbox: not run) ");
		PASS();
	}
	(void)snprintf(path, sizeof(path), "%s/left", SESSION_CGROUP_ROOT);
	ASSERT(mkdir(SESSION_CGROUP_ROOT, 0755) == 0 || errno == EEXIST,
	    "cgroups left: the sessions' root made");
	ASSERT((pid = cg_task(path)) > 0, "cgroups left: a task in a group");

	/* Another monitor, alive, the owner: its groups are its. */
	if ((other = fork()) == 0) {
		for (;;)
			(void)pause();
	}
	(void)snprintf(rec, sizeof(rec), "%d %llu", (int)other,
	    test_proc_start(other));
	swept = setxattr(SESSION_CGROUP_ROOT, SESSION_CGROUP_OWNER, rec,
	    strlen(rec), 0) == 0 && session_cgroups_left(cg_stays) == 0 &&
	    access(path, F_OK) == 0 && kill(pid, 0) == 0;
	(void)kill(other, SIGKILL);
	(void)waitpid(other, NULL, 0);
	ASSERT(swept, "cgroups left: another monitor's, alive: none swept");

	/* That owner gone: the group swept, this one the owner. */
	swept = session_cgroups_left(cg_stays);
	ASSERT(swept >= 1 && cg_stayed == 0 && access(path, F_OK) == -1 &&
	    errno == ENOENT && waitpid(pid, &status, 0) == pid &&
	    WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
	    "cgroups left: its owner gone, its task killed, the group gone");
	n = getxattr(SESSION_CGROUP_ROOT, SESSION_CGROUP_OWNER, rec,
	    sizeof(rec) - 1);
	rec[n > 0 ? n : 0] = '\0';
	ASSERT(n > 0 && atoi(rec) == (int)getpid(),
	    "cgroups left: this monitor named the owner after");
	ASSERT(session_cgroup_gone(SESSION_CGROUP_ROOT, "left") == 0 &&
	    session_cgroup_gone(SESSION_CGROUP_ROOT, "../x") == -1,
	    "cgroups left: one gone already, 0; a bad name refused");
	PASS();
}

static void
test_cleanup_name_with_slash(void)
{
	TEST(cleanup_name_with_slash);
	ASSERT(session_cleanup("foo/bar") == -1,
	    "cleanup with slash in name should fail");
	PASS();
}

static void
test_cleanup_name_dotdot(void)
{
	TEST(cleanup_name_dotdot);
	ASSERT(session_cleanup("..") == -1,
	    "cleanup with '..' should fail");
	PASS();
}

static void
test_cleanup_name_dot(void)
{
	TEST(cleanup_name_dot);
	ASSERT(session_cleanup(".") == -1,
	    "cleanup with '.' should fail");
	PASS();
}

static void
test_cleanup_name_leading_dot(void)
{
	TEST(cleanup_name_leading_dot);
	ASSERT(session_cleanup(".hidden") == -1,
	    "cleanup with leading dot should fail");
	PASS();
}

/* --- Cgroup swap validation --- */

static void
test_validate_cgroup_swap_only(void)
{
	struct session_config	cfg;

	TEST(validate_cgroup_swap_only);
	default_config(&cfg);
	cfg.cg_swap_max = 128 * 1024 * 1024ULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "swap_max alone should pass");
	PASS();
}

/* --- Seccomp validation tests (unprivileged) --- */

static void
test_validate_seccomp_none(void)
{
	struct session_config	cfg;

	TEST(validate_seccomp_none);
	default_config(&cfg);
	cfg.seccomp = SESSION_SECCOMP_NONE;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "seccomp=0 (none) should pass");
	PASS();
}

static void
test_validate_seccomp_basic(void)
{
	struct session_config	cfg;

	TEST(validate_seccomp_basic);
	default_config(&cfg);
	cfg.seccomp = SESSION_SECCOMP_BASIC;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "seccomp=1 (basic) should pass");
	PASS();
}

static void
test_validate_seccomp_invalid(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_seccomp_invalid);
	default_config(&cfg);
	cfg.seccomp = 99;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "seccomp=99 should fail");
	ASSERT(strstr(errbuf, "seccomp") != NULL,
	    "error should mention seccomp");
	PASS();
}

static void
test_validate_seccomp_negative(void)
{
	struct session_config	cfg;

	TEST(validate_seccomp_negative);
	default_config(&cfg);
	cfg.seccomp = -1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "seccomp=-1 should fail");
	PASS();
}

/* --- Launch tests (require CAP_SYS_ADMIN) --- */

static int
have_cap_sys_admin(void)
{
	/*
	 * Quick check: try unshare(CLONE_NEWUTS).
	 * If it works, we have the caps.
	 */
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0)
		return (0);
	if (pid == 0) {
		if (unshare(CLONE_NEWUTS) == 0)
			_exit(0);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
test_launch_no_rootfs(void)
{
	struct session_config	cfg;
	pid_t			pid;

	TEST(launch_no_rootfs);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	default_config(&cfg);
	cfg.rootfs = SESSION_ROOTS_ROOT "/scrotwm-no-such-root";
	cfg.daemon_path = "/bin/true";
	(void)session_cleanup(cfg.name);

	/* The pin finds no root: refused before the fork, no cgroup. */
	pid = session_launch(&cfg);
	ASSERT(pid == -1, "a root not in the store is refused before the fork");
	ASSERT(access(SESSION_CGROUP_ROOT "/test", F_OK) != 0,
	    "a refused launch makes no cgroup");
	PASS();
}

/* --- a container's root, root's store -------------------------------- */

#define ST_UID		500099		/* a uid's: not root */
#define ST_T		SESSION_ROOTS_ROOT "/t"

/*
 * fn run in a child with a mount namespace of its own, propagation private
 * first, a tmpfs mode 0755 at /srv: the store, nothing of the host's.  /srv
 * is made once on the host if absent, root's, empty, and never removed (an
 * rmdir would detach another run's store on that dentry).  The child's exit
 * code, or -1.
 */
static int
store_child(int (*fn)(void *), void *arg)
{
	struct stat	st;
	pid_t		pid;
	int		status;

	if (stat(SESSION_ROOTS_ROOT, &st) != 0 &&
	    mkdir(SESSION_ROOTS_ROOT, 0755) != 0)
		return (-1);
	fflush(stdout);
	if ((pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		(void)umask(022);
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount("tmpfs", SESSION_ROOTS_ROOT, "tmpfs",
		    MS_NOSUID | MS_NODEV, "mode=0755") != 0)
			_exit(200);
		status = fn(arg);
		fflush(stdout);
		_exit(status);
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return (-1);
	return (WEXITSTATUS(status));
}

/* A file of one line, mode, root's. */
static int
st_file(const char *path, const char *line, mode_t mode)
{
	int	fd, rv;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, mode)) == -1)
		return (-1);
	rv = write(fd, line, strlen(line)) == (ssize_t)strlen(line) ? 0 : -1;
	return (close(fd) != 0 ? -1 : rv);
}

/*
 * A trusted tree at root: its fixed names, usr/bin, bin a link to it,
 * usr/lib, lib and lib64 links to it, var/lib/dbus for the bus's id, a
 * marker in etc.  Every part root's, 0755 (files 0644).  0, or -1.
 */
static int
st_tree(const char *root, const char *marker)
{
	static const char	*dirs[] = { "", "/.old_root", "/proc", "/sys",
		"/tmp", "/run", "/dev", "/etc", "/usr", "/usr/bin", "/usr/lib",
		"/var", "/var/tmp", "/var/lib", "/var/lib/dbus" };
	char			p[SESSION_PATH_MAX];
	size_t			i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s%s", root, dirs[i]);
		if (mkdir(p, 0755) != 0)
			return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/bin", root);
	if (symlink("usr/bin", p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/lib", root);
	if (symlink("usr/lib", p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/lib64", root);
	if (symlink("usr/lib", p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/etc/marker", root);
	return (st_file(p, marker, 0644));
}

/* One change to a trusted tree, a path beneath ST_T ("" is ST_T). */
enum { SO_NONE, SO_CHOWN, SO_CHMOD, SO_LINK, SO_RM, SO_FILE, SO_DIR,
	SO_MV, SO_OVERLAY, SO_IDMAP };
struct st_op {
	int		 op;
	const char	*rel;		/* beneath ST_T; absolute: as named */
	const char	*arg;		/* SO_LINK its target, SO_MV its name */
	long		 n;		/* SO_CHOWN uid (gid 0); SO_CHMOD mode */
};

/*
 * An idmapped clone of the tree at p, moved back onto p: a user namespace
 * of a child's own maps 0 to ST_UID.  0; -2 when the kernel will not idmap
 * this filesystem (the row is skipped, said); -1 otherwise.
 */
static int
st_idmap(const char *p)
{
	struct mount_attr	attr;
	char			path[64];
	pid_t			pid;
	int			ready[2], done[2], ns = -1, tfd = -1, rv = -1;
	char			c;

	if (pipe2(ready, O_CLOEXEC) != 0)
		return (-1);
	if (pipe2(done, O_CLOEXEC) != 0) {
		(void)close(ready[0]);
		(void)close(ready[1]);
		return (-1);
	}
	if ((pid = fork()) == 0) {
		(void)close(ready[0]);
		(void)close(done[1]);
		c = unshare(CLONE_NEWUSER) == 0;
		(void)!write(ready[1], &c, 1);
		(void)!read(done[0], &c, 1);
		_exit(0);
	}
	(void)close(ready[1]);
	(void)close(done[0]);
	if (pid > 0 && read(ready[0], &c, 1) == 1 && c) {
		(void)snprintf(path, sizeof(path), "/proc/%d/setgroups",
		    (int)pid);
		(void)st_file(path, "deny", 0644);
		(void)snprintf(path, sizeof(path), "/proc/%d/uid_map", (int)pid);
		if (st_file(path, "0 500099 1\n", 0644) == 0) {
			(void)snprintf(path, sizeof(path), "/proc/%d/gid_map",
			    (int)pid);
			(void)st_file(path, "0 500099 1\n", 0644);
			(void)snprintf(path, sizeof(path), "/proc/%d/ns/user",
			    (int)pid);
			ns = open(path, O_RDONLY | O_CLOEXEC);
		}
	}
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_IDMAP;
	attr.userns_fd = (uint64_t)ns;
	if (ns != -1 && (tfd = open_tree(AT_FDCWD, p, OPEN_TREE_CLONE |
	    OPEN_TREE_CLOEXEC)) != -1) {
		if (mount_setattr(tfd, "", AT_EMPTY_PATH, &attr,
		    sizeof(attr)) != 0)
			rv = -2;
		else if (move_mount(tfd, "", AT_FDCWD, p,
		    MOVE_MOUNT_F_EMPTY_PATH) == 0)
			rv = 0;
	}
	if (tfd != -1)
		(void)close(tfd);
	if (ns != -1)
		(void)close(ns);
	(void)close(done[1]);
	(void)close(ready[0]);
	if (pid > 0)
		(void)waitpid(pid, NULL, 0);
	return (rv);
}

static int
st_apply(const struct st_op *o)
{
	char	p[SESSION_PATH_MAX], q[SESSION_PATH_MAX];
	char	opts[3 * SESSION_PATH_MAX];

	if (o->rel[0] == '/')
		(void)strlcpy(p, o->rel, sizeof(p));
	else
		(void)snprintf(p, sizeof(p), ST_T "%s%s", o->rel[0] != '\0' ?
		    "/" : "", o->rel);
	switch (o->op) {
	case SO_NONE:
		return (0);
	case SO_CHOWN:
		return (lchown(p, (uid_t)o->n, 0));
	case SO_CHMOD:
		return (chmod(p, (mode_t)o->n));
	case SO_LINK:
		return (symlink(o->arg, p));
	case SO_RM:
		return (unlink(p) == 0 || rmdir(p) == 0 ? 0 : -1);
	case SO_FILE:
		return (st_file(p, "", 0644));
	case SO_DIR:
		return (mkdir(p, 0755));
	case SO_MV:
		/* Its new name beside it. */
		(void)strlcpy(q, p, sizeof(q));
		(void)snprintf(strrchr(q, '/') + 1, sizeof(q) -
		    (size_t)(strrchr(q, '/') + 1 - q), "%s", strrchr(o->arg,
		    '/') != NULL ? strrchr(o->arg, '/') + 1 : o->arg);
		return (rename(p, q));
	case SO_OVERLAY:
		/* A read-only overlay of two trees at p. */
		if (st_tree(SESSION_ROOTS_ROOT "/lo1", "lo1\n") != 0 ||
		    mkdir(SESSION_ROOTS_ROOT "/lo2", 0755) != 0)
			return (-1);
		(void)snprintf(opts, sizeof(opts), "lowerdir=%s:%s",
		    SESSION_ROOTS_ROOT "/lo1", SESSION_ROOTS_ROOT "/lo2");
		return (mount("overlay", p, "overlay", MS_RDONLY, opts));
	case SO_IDMAP:
		return (st_idmap(p));
	}
	return (-1);
}

/*
 * One row: the trusted tree at ST_T, up to four changes, a config's
 * share, rootfs and one mount; pinned and checked.  ok: accepted; else
 * refused with want in the reason.
 */
struct st_row {
	const char	*what;
	struct st_op	 ops[4];
	const char	*rootfs;	/* NULL: ST_T */
	int		 share;
	const char	*src, *dst;	/* one mount, or NULL */
	int		 ok;
	const char	*want;
};

static int
st_row_run(void *arg)
{
	const struct st_row	*r = arg;
	struct session_config	 cfg;
	char			 errbuf[512];
	size_t			 i;
	int			 pin = -1, rv;

	if (st_tree(ST_T, "t\n") != 0)
		return (201);
	for (i = 0; i < 4 && r->ops[i].rel != NULL; i++)
		if ((rv = st_apply(&r->ops[i])) == -2) {
			printf("    %s: skipped: the kernel will not idmap a "
			    "tmpfs here\n", r->what);
			return (0);
		} else if (rv != 0) {
			printf("    setup %s: op %zu on %s: %s\n", r->what, i,
			    r->ops[i].rel, strerror(errno));
			return (202);
		}
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "st";
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.rootfs = r->rootfs != NULL ? r->rootfs : ST_T;
	cfg.share = r->share;
	if (r->dst != NULL) {
		cfg.mounts[0].src = r->src;
		cfg.mounts[0].dst = r->dst;
		cfg.mounts[0].flags = SESSION_MOUNT_RO;
		cfg.nmounts = 1;
	}
	errbuf[0] = '\0';
	rv = session_rootfs_pin(cfg.rootfs, SESSION_ROOTS_ROOT, &pin, errbuf,
	    sizeof(errbuf)) == 0 && session_rootfs_ok(pin, &cfg, errbuf,
	    sizeof(errbuf)) == 0;
	if (pin >= 0)
		(void)close(pin);
	if (rv == r->ok && (r->ok || strstr(errbuf, r->want) != NULL))
		return (0);
	printf("    %s: %s, '%s'\n", r->what, rv ? "accepted" : "refused",
	    errbuf);
	return (1);
}

#define O1(o, r, a, n)	{ { (o), (r), (a), (n) } }
#define NR		"is not root's"
#define LK		"not a directory (a link?)"
#define NOTD		"is not a directory"
#define ABV		"is not a directory root's"
#define NIN		"not in the root"

static const struct st_row	st_rows[] = {
	/* The pin: the store and the label. */
	{ "trusted", O1(SO_NONE, "", NULL, 0), NULL, 0, NULL, NULL, 1, NULL },
	{ "store a uid's", O1(SO_CHOWN, SESSION_ROOTS_ROOT, NULL, ST_UID),
	    NULL, 0, NULL, NULL, 0, NR },
	{ "store g+w", O1(SO_CHMOD, SESSION_ROOTS_ROOT, NULL, 0775), NULL, 0,
	    NULL, NULL, 0, NR },
	{ "store o+w", O1(SO_CHMOD, SESSION_ROOTS_ROOT, NULL, 0757), NULL, 0,
	    NULL, NULL, 0, NR },
	{ "store 1777", O1(SO_CHMOD, SESSION_ROOTS_ROOT, NULL, 01777), NULL, 0,
	    NULL, NULL, 0, NR },
	{ "label a link", { { SO_MV, "", "t.real", 0 },
	    { SO_LINK, "", "t.real", 0 } }, NULL, 0, NULL, NULL, 0, LK },
	{ "label a uid's", O1(SO_CHOWN, "", NULL, ST_UID), NULL, 0, NULL, NULL,
	    0, NR },
	{ "label g+w", O1(SO_CHMOD, "", NULL, 0775), NULL, 0, NULL, NULL, 0,
	    NR },
	{ "label absent", O1(SO_NONE, "", NULL, 0), SESSION_ROOTS_ROOT "/none",
	    0, NULL, NULL, 0, "No such file" },
	{ "label an overlay", O1(SO_OVERLAY, "", NULL, 0), NULL, 0, NULL, NULL,
	    0, "non-local" },
	{ "a submount an overlay", O1(SO_OVERLAY, "usr", NULL, 0), NULL, 0,
	    NULL, NULL, 0, "/t/usr is on a non-local" },
	{ "\"/\", the owner rule", O1(SO_NONE, "", NULL, 0), "/", 0, NULL, NULL,
	    1, NULL },
	/* The fixed names. */
	{ ".old_root absent", O1(SO_RM, ".old_root", NULL, 0), NULL, 0, NULL,
	    NULL, 0, "/.old_root: No such file" },
	{ "proc absent", O1(SO_RM, "proc", NULL, 0), NULL, 0, NULL, NULL, 0,
	    "/proc: No such file" },
	{ "sys absent", O1(SO_RM, "sys", NULL, 0), NULL, 0, NULL, NULL, 0,
	    "/sys: No such file" },
	{ "tmp absent", O1(SO_RM, "tmp", NULL, 0), NULL, 0, NULL, NULL, 0,
	    "/tmp: No such file" },
	{ "run absent", O1(SO_RM, "run", NULL, 0), NULL, 0, NULL, NULL, 0,
	    "/run: No such file" },
	{ "dev absent", O1(SO_RM, "dev", NULL, 0), NULL, 0, NULL, NULL, 0,
	    "/dev: No such file" },
	{ "share absent, a share session", O1(SO_NONE, "", NULL, 0), NULL, 1,
	    NULL, NULL, 0, "/share: No such file" },
	{ "share there, a share session", O1(SO_DIR, "share", NULL, 0), NULL, 1,
	    NULL, NULL, 1, NULL },
	{ ".old_root a link", { { SO_RM, ".old_root", NULL, 0 },
	    { SO_LINK, ".old_root", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/.old_root " NOTD },
	{ "proc a link", { { SO_RM, "proc", NULL, 0 },
	    { SO_LINK, "proc", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/proc " NOTD },
	{ "tmp a link", { { SO_RM, "tmp", NULL, 0 },
	    { SO_LINK, "tmp", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/tmp " NOTD },
	{ "run a link", { { SO_RM, "run", NULL, 0 },
	    { SO_LINK, "run", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/run " NOTD },
	{ "dev a link", { { SO_RM, "dev", NULL, 0 },
	    { SO_LINK, "dev", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/dev " NOTD },
	{ "sys a link", { { SO_RM, "sys", NULL, 0 },
	    { SO_LINK, "sys", "usr", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/sys " NOTD },
	{ "etc a link", { { SO_MV, "etc", "etc.real", 0 },
	    { SO_LINK, "etc", "etc.real", 0 } }, NULL, 0, NULL, NULL, 0,
	    "/etc " NOTD },
	{ ".old_root a file", { { SO_RM, ".old_root", NULL, 0 },
	    { SO_FILE, ".old_root", NULL, 0 } }, NULL, 0, NULL, NULL, 0,
	    "/.old_root " NOTD },
	{ "etc a uid's", O1(SO_CHOWN, "etc", NULL, ST_UID), NULL, 0, NULL, NULL,
	    0, "/etc " NOTD " root's" },
	{ "etc g+w", O1(SO_CHMOD, "etc", NULL, 0775), NULL, 0, NULL, NULL, 0,
	    "/etc " NOTD " root's" },
	/* A bin. */
	{ "no bin, no usr/bin", { { SO_RM, "bin", NULL, 0 },
	    { SO_MV, "usr/bin", "usr/xbin", 0 } }, NULL, 0, NULL, NULL, 0,
	    "no /bin or /usr/bin" },
	{ "a bin, no usr/bin", { { SO_RM, "bin", NULL, 0 },
	    { SO_MV, "usr/bin", "usr/xbin", 0 }, { SO_DIR, "bin", NULL, 0 } },
	    NULL, 0, NULL, NULL, 1, NULL },
	{ "bin a link to usr/xbin, no usr/bin", { { SO_MV, "usr/bin",
	    "usr/xbin", 0 }, { SO_RM, "bin", NULL, 0 },
	    { SO_LINK, "bin", "usr/xbin", 0 } }, NULL, 0, NULL, NULL, 1, NULL },
	{ "bin a link up and out, no usr/bin", { { SO_MV, "usr/bin",
	    "usr/xbin", 0 }, { SO_RM, "bin", NULL, 0 },
	    { SO_LINK, "bin", "../lo1", 0 } }, NULL, 0, NULL, NULL, 0,
	    "no /bin or /usr/bin" },
	/* Root runs nothing of the tree: the bus is the session uid's. */
	{ "usr/bin a uid's", O1(SO_CHOWN, "usr/bin", NULL, ST_UID), NULL, 0,
	    NULL, NULL, 1, NULL },
	{ "a uid's dbus-daemon, usr/lib, an ld.so.preload", { { SO_FILE,
	    "usr/bin/dbus-daemon", NULL, 0 }, { SO_CHOWN, "usr/bin/dbus-daemon",
	    NULL, ST_UID }, { SO_CHOWN, "usr/lib", NULL, ST_UID },
	    { SO_FILE, "etc/ld.so.preload", NULL, 0 } }, NULL, 0, NULL, NULL, 1,
	    NULL },
	{ "etc/passwd a link", O1(SO_LINK, "etc/passwd", "/.old_root/etc/shadow",
	    0), NULL, 0, NULL, NULL, 0, "etc/passwd is a link" },
	{ "etc/passwd a uid's", { { SO_FILE, "etc/passwd", NULL, 0 },
	    { SO_CHOWN, "etc/passwd", NULL, ST_UID } }, NULL, 0, NULL, NULL, 0,
	    "which root reads" },
	{ "etc/group g+w", { { SO_FILE, "etc/group", NULL, 0 },
	    { SO_CHMOD, "etc/group", NULL, 0664 } }, NULL, 0, NULL, NULL, 0,
	    "which root reads" },
	{ "an idmapped submount", O1(SO_IDMAP, "var", NULL, 0), NULL, 0, NULL,
	    NULL, 0, "idmapped" },
	/* The mount dsts. */
	{ "dst absent", O1(SO_NONE, "", NULL, 0), NULL, 0, "/usr", "/opt", 0,
	    NIN },
	{ "dst there", O1(SO_DIR, "opt", NULL, 0), NULL, 0, "/usr", "/opt", 1,
	    NULL },
	{ "dst a link", O1(SO_LINK, "opt", "usr", 0), NULL, 0, "/usr", "/opt",
	    0, "opt is a link" },
	{ "dst's parent a uid's", { { SO_DIR, "opt", NULL, 0 },
	    { SO_DIR, "opt/x", NULL, 0 }, { SO_CHOWN, "opt", NULL, ST_UID } },
	    NULL, 0, "/usr", "/opt/x", 0, ABV },
	{ "dst's parent g+w", { { SO_DIR, "opt", NULL, 0 },
	    { SO_DIR, "opt/x", NULL, 0 }, { SO_CHMOD, "opt", NULL, 0775 } },
	    NULL, 0, "/usr", "/opt/x", 0, ABV },
	{ "dst's parent o+w", { { SO_DIR, "opt", NULL, 0 },
	    { SO_DIR, "opt/x", NULL, 0 }, { SO_CHMOD, "opt", NULL, 0757 } },
	    NULL, 0, "/usr", "/opt/x", 0, ABV },
	{ "dst's parent 1777", { { SO_DIR, "opt", NULL, 0 },
	    { SO_DIR, "opt/x", NULL, 0 }, { SO_CHMOD, "opt", NULL, 01777 } },
	    NULL, 0, "/usr", "/opt/x", 0, ABV },
	{ "dst's grandparent a uid's", { { SO_DIR, "opt", NULL, 0 },
	    { SO_DIR, "opt/y", NULL, 0 }, { SO_CHOWN, "opt", NULL, ST_UID } },
	    NULL, 0, "/usr", "/opt/y/z", 0, ABV },
	{ "dst through a link", O1(SO_NONE, "", NULL, 0), NULL, 0, "/usr",
	    "/lib/x", 0, ABV },
	{ "a directory src, a file dst", O1(SO_FILE, "opt", NULL, 0), NULL, 0,
	    "/usr", "/opt", 0, "not a directory in the root" },
	{ "a file src, a directory dst", O1(SO_DIR, "opt", NULL, 0), NULL, 0,
	    "/etc/passwd", "/opt", 0, "a directory in the root" },
	{ "a file src, a file dst", O1(SO_FILE, "opt", NULL, 0), NULL, 0,
	    "/etc/passwd", "/opt", 1, NULL },
	{ "/tmp/a/b, the tree's /tmp a uid's", O1(SO_CHOWN, "tmp", NULL,
	    ST_UID), NULL, 0, "/usr", "/tmp/a/b", 1, NULL },
	{ "/run/a/b, the tree's /run a uid's", O1(SO_CHOWN, "run", NULL,
	    ST_UID), NULL, 0, "/usr", "/run/a/b", 1, NULL },
	{ "/tmpx/a walked", O1(SO_NONE, "", NULL, 0), NULL, 0, "/usr",
	    "/tmpx/a", 0, NIN },
	{ "/runner/a walked", O1(SO_NONE, "", NULL, 0), NULL, 0, "/usr",
	    "/runner/a", 0, NIN },
	{ "\"/\", a dst there", O1(SO_NONE, "", NULL, 0), "/", 0, "/var/tmp",
	    "/usr", 1, NULL },
};

/*
 * The pin and the tree, a row a change (session_rootfs_pin,
 * session_rootfs_ok): each row in a child of its own, on a trusted tree
 * that passes without its change.
 */
static void
test_rootfs_store(void)
{
	size_t	i;
	int	ok = 1, r;

	TEST(rootfs_store);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	for (i = 0; i < sizeof(st_rows) / sizeof(st_rows[0]); i++)
		if ((r = store_child(st_row_run, (void *)&st_rows[i])) != 0) {
			printf("    row %zu (%s): child %d\n", i,
			    st_rows[i].what, r);
			ok = 0;
		}
	ASSERT(ok, "rootfs: the store, the label, the fixed names, the files "
	    "root reads and each mount dst, one change a row");
	PASS();
}

/* A launch into the store: what the child reports, the parent reads. */
struct st_launch {
	const char	*tree;		/* its marker */
	int		 swap;		/* frozen: swap t and b */
	int		 late;		/* frozen: an overlay at its var */
	int		 noproc;	/* the tree without its proc: refused */
	int		 bus;		/* the app filter, its bus looked at */
	int		 root;		/* uid 0 kept, no filter, rescue's */
	int		 pw;		/* a marker passwd mounted over etc's */
	const char	*fakebus;	/* the tree's dbus-daemon: this script */
	const char	*xsrc;		/* a mount more: xsrc at /run/x */
	int		 xro;		/* that mount read-only */
	char		 dir[64];	/* the report's host dir */
	int		 status;
	int		 changed;	/* the swap or the overlay was made */
	int		 fds_before, fds_after;
	char		 report[512];
};

/* The fds this process holds. */
static int
st_nfds(void)
{
	struct dirent	*d;
	DIR		*dp;
	int		 n = 0;

	if ((dp = opendir("/proc/self/fd")) == NULL)
		return (-1);
	while ((d = readdir(dp)) != NULL)
		if (d->d_name[0] != '.')
			n++;
	(void)closedir(dp);
	return (n - 1);		/* the DIR's own */
}

/* Write s to a cgroup file of the session's. */
static int
st_cg(const char *name, const char *file, const char *s)
{
	char	p[SESSION_PATH_MAX];

	(void)snprintf(p, sizeof(p), SESSION_CGROUP_ROOT "/%s/%s", name, file);
	return (st_file(p, s, 0644));
}

/* Wait five seconds for "frozen 1" in the session's cgroup.events. */
static int
st_frozen(const char *name)
{
	struct pollfd	pfd;
	char		p[SESSION_PATH_MAX], buf[256];
	ssize_t		n;
	int		fd, i, rv = 0;

	(void)snprintf(p, sizeof(p), SESSION_CGROUP_ROOT "/%s/cgroup.events",
	    name);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) == -1)
		return (0);
	for (i = 0; i < 50 && !rv; i++) {
		if ((n = pread(fd, buf, sizeof(buf) - 1, 0)) > 0) {
			buf[n] = '\0';
			rv = strstr(buf, "frozen 1") != NULL;
		}
		if (!rv) {
			pfd.fd = fd;
			pfd.events = POLLPRI;
			(void)poll(&pfd, 1, 100);
		}
	}
	(void)close(fd);
	return (rv);
}

/* pid's socket fds' links ("socket:[N]"), up to max: their count. */
static int
st_socks(int pid, char links[][32], int max)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[64 + NAME_MAX], lk[32];
	ssize_t		 n;
	int		 k = 0;

	(void)snprintf(p, sizeof(p), "/proc/%d/fd", pid);
	if ((dp = opendir(p)) == NULL)
		return (0);
	while (k < max && (d = readdir(dp)) != NULL) {
		(void)snprintf(p, sizeof(p), "/proc/%d/fd/%s", pid, d->d_name);
		if ((n = readlink(p, lk, sizeof(lk) - 1)) <= 0)
			continue;
		lk[n] = '\0';
		if (strncmp(lk, "socket:", 7) == 0)
			(void)strlcpy(links[k++], lk, sizeof(links[0]));
	}
	(void)closedir(dp);
	return (k);
}

/* The inode of the unix socket ino's peer (sock_diag), or 0. */
static unsigned long
st_unix_peer(unsigned long ino)
{
	struct {
		struct nlmsghdr		nh;
		struct unix_diag_req	req;
	}			q;
	union {
		struct nlmsghdr	nh;
		char		b[8192];
	}			a;
	struct unix_diag_msg	*m;
	struct rtattr		*rta;
	unsigned long		 peer = 0;
	ssize_t			 n;
	int			 s, len;

	if ((s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_SOCK_DIAG)) == -1)
		return (0);
	memset(&q, 0, sizeof(q));
	q.nh.nlmsg_len = sizeof(q);
	q.nh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
	q.nh.nlmsg_flags = NLM_F_REQUEST;
	q.req.sdiag_family = AF_UNIX;
	q.req.udiag_states = ~0U;
	q.req.udiag_ino = (uint32_t)ino;
	q.req.udiag_show = UDIAG_SHOW_PEER;
	q.req.udiag_cookie[0] = q.req.udiag_cookie[1] = ~0U;
	if (send(s, &q, sizeof(q), 0) == (ssize_t)sizeof(q) &&
	    (n = recv(s, &a, sizeof(a), 0)) > 0 && NLMSG_OK(&a.nh, n) &&
	    a.nh.nlmsg_type == SOCK_DIAG_BY_FAMILY) {
		m = NLMSG_DATA(&a.nh);
		len = (int)(a.nh.nlmsg_len - NLMSG_LENGTH(sizeof(*m)));
		for (rta = (struct rtattr *)(m + 1); RTA_OK(rta, len);
		    rta = RTA_NEXT(rta, len))
			if (rta->rta_type == UNIX_DIAG_PEER &&
			    RTA_PAYLOAD(rta) >= sizeof(uint32_t))
				peer = *(uint32_t *)RTA_DATA(rta);
	}
	(void)close(s);
	return (peer);
}

/*
 * The bus, while the session runs: the cgroup's dbus-daemon, its exe the
 * tree's (the host's /usr bound there); its uid, its seccomp mode and its
 * effective capabilities; none of its sockets the session's bus, the
 * peer of the end the launch handed back (busfd); its environment's
 * size, nothing of the app's or the launcher's.  Into l->report.
 */
static void
st_bus_look(struct st_launch *l, int busfd)
{
	struct stat	 tree, exe;
	FILE		*fp;
	char		 p[SESSION_PATH_MAX], line[256], comm[32];
	char		 mine[32][32], want[32], env[8192];
	struct stat	 bst;
	unsigned long long caps = ~0ULL;
	ssize_t		 n;
	size_t		 len;
	int		 pids[64], np = 0, i, j, nm = 0, fd, bus = -1;
	int		 isexe = 0, uid = -1, filter = -1, held = 0;

	if ((fp = fopen(SESSION_CGROUP_ROOT "/stl/cgroup.procs", "re")) ==
	    NULL)
		return;
	while (np < 64 && fscanf(fp, "%d", &pids[np]) == 1)
		np++;
	(void)fclose(fp);
	for (i = 0; i < np && bus == -1; i++) {
		(void)snprintf(p, sizeof(p), "/proc/%d/comm", pids[i]);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) == -1)
			continue;
		n = read(fd, comm, sizeof(comm) - 1);
		(void)close(fd);
		comm[n > 0 ? n : 0] = '\0';
		if (strcmp(comm, "dbus-daemon\n") == 0)
			bus = pids[i];
	}
	if (bus != -1) {
		(void)snprintf(p, sizeof(p), "/proc/%d/exe", bus);
		isexe = stat(p, &exe) == 0 &&
		    stat(ST_T "/usr/bin/dbus-daemon", &tree) == 0 &&
		    exe.st_dev == tree.st_dev && exe.st_ino == tree.st_ino;
		(void)snprintf(p, sizeof(p), "/proc/%d/status", bus);
		if ((fp = fopen(p, "re")) != NULL) {
			while (fgets(line, sizeof(line), fp) != NULL)
				if (sscanf(line, "Uid: %d", &uid) != 1 &&
				    sscanf(line, "Seccomp: %d", &filter) != 1)
					(void)sscanf(line, "CapEff: %llx",
					    &caps);
			(void)fclose(fp);
		}
		nm = st_socks(bus, mine, 32);
		/*
		 * No socket read, or no peer found: held -1, the row fails,
		 * never passes blind.
		 */
		if (nm == 0 || fstat(busfd, &bst) != 0 ||
		    snprintf(want, sizeof(want), "socket:[%lu]",
		    st_unix_peer((unsigned long)bst.st_ino)) < 0 ||
		    strcmp(want, "socket:[0]") == 0)
			held = -1;
		for (j = 0; held == 0 && j < nm; j++)
			held = strcmp(mine[j], want) == 0;
		(void)snprintf(p, sizeof(p), "/proc/%d/environ", bus);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) != -1) {
			n = read(fd, env, sizeof(env));
			(void)close(fd);
		} else
			n = -1;
	}
	len = strlen(l->report);
	(void)snprintf(l->report + len, sizeof(l->report) - len,
	    "dbus found %d exe %d uid %d seccomp %d caps %llx held %d "
	    "env %zd\n", bus != -1, isexe, uid, filter, caps, held,
	    bus != -1 ? n : -1);
}

/* One read-only mount more of cfg's. */
static void
st_mount(struct session_config *cfg, const char *src, const char *dst)
{
	cfg->mounts[cfg->nmounts].src = src;
	cfg->mounts[cfg->nmounts].dst = dst;
	cfg->mounts[cfg->nmounts].flags = SESSION_MOUNT_RO;
	cfg->nmounts++;
}

/*
 * The tree at ST_T with the host's /usr bound read-only in it (this
 * child's namespace alone), etc's passwd, group and machine-id the
 * host's; the report dir the session's uid's, bound at /run/w (made in
 * the launcher's tmpfs), its script there.
 */
static int
st_launch_run(void *arg)
{
	struct st_launch	*l = arg;
	struct session_config	 cfg;
	const char		*argv[2];
	char			 p[SESSION_PATH_MAX], script[SESSION_PATH_MAX];
	char			 mpw[SESSION_PATH_MAX];
	pid_t			 pid;
	int			 i, fd, cg;

	if (st_tree(ST_T, l->tree) != 0 || (l->swap &&
	    st_tree(SESSION_ROOTS_ROOT "/b", "b\n") != 0))
		return (201);
	if (l->noproc && rmdir(ST_T "/proc") != 0)
		return (201);
	/* A tree the host's /usr can run in: /usr, passwd, the bus's id. */
	if (mount("/usr", ST_T "/usr", NULL, MS_BIND | MS_REC, NULL) != 0 ||
	    mount(NULL, ST_T "/usr", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY,
	    NULL) != 0 ||
	    (l->swap && (mount("/usr", SESSION_ROOTS_ROOT "/b/usr", NULL,
	    MS_BIND | MS_REC, NULL) != 0)))
		return (202);
	(void)snprintf(p, sizeof(p), ST_T "/etc/passwd");
	(void)unlink(p);
	if (link("/etc/passwd", p) != 0 && st_file(p,
	    "root:x:0:0::/:/bin/sh\ndbus:x:22:22::/:/bin/false\n", 0644) != 0)
		return (203);
	(void)st_file(ST_T "/etc/group", "root:x:0:\ndbus:x:22:\n", 0644);
	(void)st_file(ST_T "/var/lib/dbus/machine-id",
	    "0123456789abcdef0123456789abcdef\n", 0644);
	/* The tree's own dbus-daemon a script of the row's. */
	if (l->fakebus != NULL && (st_file(ST_T "/fakebus", l->fakebus,
	    0755) != 0 || mount(ST_T "/fakebus", ST_T "/usr/bin/dbus-daemon",
	    NULL, MS_BIND, NULL) != 0))
		return (203);
	(void)session_cleanup("stl");
	if (l->swap || l->late) {
		if ((mkdir(SESSION_CGROUP_ROOT, 0755) != 0 && errno != EEXIST) ||
		    mkdir(SESSION_CGROUP_ROOT "/stl", 0755) != 0 ||
		    st_cg("stl", "cgroup.freeze", "1") != 0)
			return (204);
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "stl";
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.net = SESSION_NET_NONE;
	cfg.rootfs = ST_T;
	cfg.daemon_path = "/run/w/s.sh";
	argv[0] = cfg.daemon_path;
	argv[1] = NULL;
	cfg.argv = argv;
	cfg.session_uid = SESSION_UID_FLOOR;
	cfg.run_uid = cfg.run_gid = SESSION_UID_FLOOR;
	cfg.mounts[0].src = l->dir;
	cfg.mounts[0].dst = "/run/w";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	cfg.nmounts = 1;
	/* The app's environment and the launcher's: never the bus's. */
	if (l->bus) {
		cfg.seccomp = SESSION_SECCOMP_BASIC;
		cfg.envp[cfg.nenvp++] = "ST_APP=1";
		if (setenv("ST_LAUNCHER", "1", 1) != 0)
			return (205);
	}
	if (l->root) {
		cfg.run_uid = cfg.run_gid = 0;
		cfg.seccomp = SESSION_SECCOMP_NONE;
	}
	if (l->pw) {
		(void)snprintf(mpw, sizeof(mpw), "%s/pw", l->dir);
		st_mount(&cfg, mpw, "/etc/passwd");
	}
	if (l->xsrc != NULL) {
		cfg.mounts[cfg.nmounts].src = l->xsrc;
		cfg.mounts[cfg.nmounts].dst = "/run/x";
		cfg.mounts[cfg.nmounts].flags = l->xro ? SESSION_MOUNT_RO :
		    SESSION_MOUNT_RW;
		cfg.nmounts++;
	}
	l->fds_before = st_nfds();
	pid = session_launch(&cfg);
	/* Frozen after the pin, before the unshare: the change is made now. */
	if (pid > 0 && (l->swap || l->late)) {
		static const struct st_op	over = { SO_OVERLAY, "var", NULL,
		    0 };

		l->changed = st_frozen("stl") && (l->swap ?
		    syscall(SYS_renameat2, AT_FDCWD, ST_T, AT_FDCWD,
		    SESSION_ROOTS_ROOT "/b", RENAME_EXCHANGE) == 0 :
		    st_apply(&over) == 0);
		(void)st_cg("stl", "cgroup.freeze", "0");
	}
	if (pid > 0) {
		(void)snprintf(p, sizeof(p), "%s/out", l->dir);
		for (i = 0; i < 1000 && access(p, F_OK) != 0; i++)
			(void)poll(NULL, 0, 10);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) != -1) {
			ssize_t	n = read(fd, l->report, sizeof(l->report) - 1);

			l->report[n > 0 ? n : 0] = '\0';
			(void)close(fd);
		}
		/* The bus, while the session runs: its exe, identity, fds. */
		if (l->bus || l->root)
			st_bus_look(l, cfg.bus_fd);
		(void)snprintf(p, sizeof(p), "%s/go", l->dir);
		(void)st_file(p, "", 0644);
		l->status = session_wait(pid);
		l->status = WIFEXITED(l->status) ? WEXITSTATUS(l->status) :
		    256 + WTERMSIG(l->status);
		if ((fd = cfg.bus_fd) >= 0)
			(void)close(fd);
	} else
		l->status = -1;
	l->fds_after = st_nfds();
	(void)snprintf(p, sizeof(p), SESSION_CGROUP_ROOT "/stl");
	cg = access(p, F_OK) == 0;
	(void)session_cleanup("stl");
	/* The report crosses back: this is a child. */
	(void)snprintf(p, sizeof(p), "%s/result", l->dir);
	(void)snprintf(script, sizeof(script), "status %d fds %d %d cg %d "
	    "treew %d changed %d\n%s", l->status, l->fds_before, l->fds_after,
	    cg,
	    access(ST_T "/run/w", F_OK) == 0 || access(SESSION_ROOTS_ROOT
	    "/b/run/w", F_OK) == 0, l->changed, l->report);
	(void)st_file(p, script, 0644);
	return (0);
}

/* The dir of a launch row and all in it gone. */
static void
st_launch_rm(const struct st_launch *l)
{
	static const char	*f[] = { "s.sh", "pw", "out", "o.tmp", "go",
		"result" };
	char			 p[SESSION_PATH_MAX];
	size_t			 i;

	for (i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", l->dir, f[i]);
		(void)unlink(p);
	}
	(void)rmdir(l->dir);
}

/*
 * A launch row: the report dir (the session uid's, or root's for a row
 * that keeps uid 0; 0700) and its scripts made here, the launch in a
 * store child, the child's result read back.  0, or -1 when the dir
 * could not be made.
 */
static int
st_launch(struct st_launch *l, char *res, size_t reslen)
{
	static const char	 body[] = "#!/bin/sh\n"
	    "{ echo \"marker $(cat /etc/marker)\"\n"
	    "  echo \"uid $(id -u)\"\n"
	    "  echo \"pw $(grep -c zzmark /run/.passwd)\"\n"
	    "  echo \"busseen $(cat /run/dbus/busseen 2>/dev/null)\"\n"
	    "  dbus-send --system --dest=org.freedesktop.DBus --print-reply "
	    "/org/freedesktop/DBus org.freedesktop.DBus.GetId >/dev/null "
	    "2>&1; echo \"sysbus $?\"; } "
	    "> /run/w/o.tmp && "
	    "mv /run/w/o.tmp /run/w/out\n"
	    "i=0; while [ ! -e /run/w/go ] && [ $i -lt 300 ]; do sleep 0.1; "
	    "i=$((i + 1)); done\n";
	char			 p[SESSION_PATH_MAX];
	ssize_t			 n;
	int			 fd, code;

	(void)strlcpy(l->dir, "/var/tmp/scrotwm-stl.XXXXXX", sizeof(l->dir));
	if (mkdtemp(l->dir) == NULL)
		return (-1);
	if (chown(l->dir, l->root ? 0 : SESSION_UID_FLOOR, l->root ? 0 :
	    SESSION_UID_FLOOR) != 0 || chmod(l->dir, 0700) != 0 ||
	    snprintf(p, sizeof(p), "%s/s.sh", l->dir) < 0 ||
	    st_file(p, body, 0755) != 0 ||
	    snprintf(p, sizeof(p), "%s/pw", l->dir) < 0 ||
	    st_file(p, "zzmark:x:9:9::/:/bin/false\n", 0644) != 0) {
		st_launch_rm(l);
		return (-1);
	}
	res[0] = '\0';
	code = store_child(st_launch_run, l);
	/* Whatever the child did: no session of the row's is left. */
	(void)session_cleanup("stl");
	(void)snprintf(p, sizeof(p), "%s/result", l->dir);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) != -1) {
		n = read(fd, res, reslen - 1);
		res[n > 0 ? n : 0] = '\0';
		(void)close(fd);
	} else
		(void)snprintf(res, reslen, "no result: the store child %d\n",
		    code);
	return (0);
}

/*
 * Launches into the store, as the session's uid: a trusted root runs
 * and is left as it was (its mount dst made in the launcher's /run, not
 * in the tree), the launch's fds all given back; a root missing a fixed
 * name is refused before the fork -- no cgroup, no fd kept.
 */
static void
test_rootfs_launch(void)
{
	struct st_launch	l;
	char			res[1024], want[64];
	int			ok;

	TEST(rootfs_launch);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.pw = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs launch: its dir");
	(void)snprintf(want, sizeof(want), "uid %u\n", SESSION_UID_FLOOR);
	ok = strstr(res, "status 0 ") == res && strstr(res, " cg 1 treew 0 ")
	    != NULL && strstr(res, "marker t\n") != NULL &&
	    strstr(res, want) != NULL && strstr(res, "pw 0\n") != NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs launch: a store root runs, as the session's uid; "
	    "its dst made in the launcher's /run, not the tree; the passwd "
	    "overlay the tree's, not a mount's over it");
	ASSERT(sscanf(res, "status %*d fds %d %d", &l.fds_before,
	    &l.fds_after) == 2 && l.fds_before == l.fds_after,
	    "rootfs launch: every fd of the launch given back");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.noproc = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs refused: its dir");
	ok = strstr(res, "status -1 ") == res && strstr(res, " cg 0 ") != NULL &&
	    sscanf(res, "status %*d fds %d %d", &l.fds_before,
	    &l.fds_after) == 2 && l.fds_before == l.fds_after;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs launch: a root with no /proc refused before the "
	    "fork: no cgroup, no fd kept");
	PASS();
}

/*
 * The pin, not the path: the session's cgroup made frozen first, so its
 * launcher freezes in its sync read, after the pin and before its unshare;
 * the label's tree swapped for another (RENAME_EXCHANGE); thawed, the
 * container reports the pinned tree's marker.
 */
static void
test_rootfs_pinned(void)
{
	struct st_launch	l;
	char			res[1024], want[32];
	int			ok;

	TEST(rootfs_pinned);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (access(SESSION_CGROUP_V2_ROOT "/cgroup.controllers", F_OK) != 0)
		SKIP("no cgroup v2");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.swap = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs pinned: its dir");
	ok = strstr(res, "status 0 ") == res && strstr(res, " changed 1\n") !=
	    NULL && strstr(res, "marker t\n") != NULL &&
	    strstr(res, "marker b\n") == NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs pinned: the tree swapped under its label after the "
	    "pin: the container roots on the pinned one");
	/* An overlay put under the root after the pin: the clone refuses. */
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.late = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs late: its dir");
	(void)snprintf(want, sizeof(want), "status %d ", SESSION_EXIT_ROOTFS);
	ok = strstr(res, want) == res && strstr(res, " changed 1\n") != NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs pinned: an overlay under the root after the pin: "
	    "the clone's own check refuses it");
	PASS();
}

/*
 * The bus is the session's own: the tree's dbus-daemon, as the session's
 * uid, under the app filter, with no capability, holding no fd of the
 * session's bus; the app reaches it at the system bus's address.  A
 * session that keeps uid 0, as rescue does, has none: no bus as root.
 */
static void
test_rootfs_bus(void)
{
	struct st_launch	l;
	char			res[1024], want[128];
	int			ok;

	TEST(rootfs_bus);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (access("/usr/bin/dbus-daemon", X_OK) != 0 ||
	    access("/usr/bin/dbus-send", X_OK) != 0)
		SKIP("no /usr/bin/dbus-daemon or dbus-send on this host");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.bus = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs bus: its dir");
	(void)snprintf(want, sizeof(want), "dbus found 1 exe 1 uid %u "
	    "seccomp 2 caps 0 held 0 env 0\n", SESSION_UID_FLOOR);
	ok = strstr(res, "status 0 ") == res && strstr(res, want) != NULL &&
	    strstr(res, "sysbus 0\n") != NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs bus: the tree's dbus-daemon as the session's uid, "
	    "under the app filter, no capability, no fd of the session's bus, "
	    "no environment, the app's or the launcher's; the app reaches it");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.root = 1;
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs bus: its dir");
	ok = strstr(res, "status 0 ") == res && strstr(res, "uid 0\n") !=
	    NULL && strstr(res, "dbus found 0 ") != NULL &&
	    strstr(res, "sysbus 0\n") == NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs bus: a session that keeps uid 0, no filter, has no "
	    "bus: no dbus-daemon in its cgroup, none at the system bus's "
	    "address");
	PASS();
}

/*
 * A mount's src is reached as the session's uid: a src the uid owns binds
 * read-write; a root's tree binds read-only (the uid reads it) but not
 * read-write (it cannot write it); a src the uid cannot read is refused even
 * read-only.
 */
static void
test_mount_src_owner(void)
{
	struct st_launch	l;
	char			res[1024], own[128], ro0[128], ro7[128];
	char			want[32];
	int			ok;

	TEST(mount_src_owner);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	(void)snprintf(want, sizeof(want), "status %d ", SESSION_EXIT_ROOTFS);
	/* Three srcs under /var/tmp: the uid's, root 0755, root 0700. */
	(void)strlcpy(own, "/var/tmp/scrotwm-own.XXXXXX", sizeof(own));
	(void)strlcpy(ro0, "/var/tmp/scrotwm-ro0.XXXXXX", sizeof(ro0));
	(void)strlcpy(ro7, "/var/tmp/scrotwm-ro7.XXXXXX", sizeof(ro7));
	if (mkdtemp(own) == NULL || chown(own, SESSION_UID_FLOOR,
	    SESSION_UID_FLOOR) != 0 || mkdtemp(ro0) == NULL ||
	    chmod(ro0, 0755) != 0 || mkdtemp(ro7) == NULL ||
	    chmod(ro7, 0700) != 0)
		FAIL("mount src: its dirs");
	/* The uid's own, read-write: launches. */
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.xsrc = own;
	ok = st_launch(&l, res, sizeof(res)) == 0 &&
	    strstr(res, "status 0 ") == res;
	if (!ok)
		printf("    uid's own, rw: %s", res);
	ASSERT(ok, "mount src: a src the uid owns binds read-write");
	/* A root's tree, read-write: refused. */
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.xsrc = ro0;
	ok = st_launch(&l, res, sizeof(res)) == 0 && strstr(res, want) == res;
	if (!ok)
		printf("    root-owned, rw: %s", res);
	ASSERT(ok, "mount src: a root's tree read-write is refused");
	/* The same root's tree, read-only: the uid reads it, launches. */
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.xsrc = ro0;
	l.xro = 1;
	ok = st_launch(&l, res, sizeof(res)) == 0 &&
	    strstr(res, "status 0 ") == res;
	if (!ok)
		printf("    root-owned, ro: %s", res);
	ASSERT(ok, "mount src: a root's tree read-only, the uid reads it, "
	    "launches");
	/* A src the uid cannot even read, read-only: refused. */
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.xsrc = ro7;
	l.xro = 1;
	ok = st_launch(&l, res, sizeof(res)) == 0 && strstr(res, want) == res;
	if (!ok)
		printf("    unreadable, ro: %s", res);
	ASSERT(ok, "mount src: a src the uid cannot read is refused read-only");
	(void)rmdir(own);
	(void)rmdir(ro0);
	(void)rmdir(ro7);
	PASS();
}

/*
 * The host gone before the root's code runs: the tree's own dbus-daemon, a
 * script of the row's, sees an empty .old_root.
 */
static void
test_rootfs_host_gone(void)
{
	struct st_launch	l;
	char			res[1024];
	int			ok;

	TEST(rootfs_host_gone);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	memset(&l, 0, sizeof(l));
	l.tree = "t\n";
	l.fakebus = "#!/bin/sh\nls -A /.old_root | wc -l > /run/dbus/busseen\n";
	ASSERT(st_launch(&l, res, sizeof(res)) == 0, "rootfs gone: its dir");
	ok = strstr(res, "status 0 ") == res &&
	    strstr(res, "busseen 0\n") != NULL;
	if (!ok)
		printf("    %s", res);
	st_launch_rm(&l);
	ASSERT(ok, "rootfs gone: the root's code runs with the host detached");
	PASS();
}

static void
test_launch_invalid_config(void)
{
	struct session_config	cfg;
	pid_t			pid;

	TEST(launch_invalid_config);
	default_config(&cfg);
	cfg.name = NULL;

	pid = session_launch(&cfg);
	ASSERT(pid == -1, "invalid config should return -1");
	PASS();
}

static void
test_kill_nonexistent(void)
{
	int	rv;

	TEST(kill_nonexistent);
	/*
	 * session_kill on a PID that doesn't exist should handle
	 * ESRCH gracefully and not crash.
	 */
	rv = session_kill(99999999, 0, 100, NULL);
	(void)rv;	/* may return 0 (ESRCH->ECHILD) or -1 */
	PASS();
}

static void
test_kill_exited_child(void)
{
	siginfo_t	 si;
	pid_t		 pid;
	int		 st;

	TEST(kill_exited_child);

	pid = fork();
	if (pid == 0)
		_exit(2);

	ASSERT(pid > 0, "fork should succeed");
	/* A zombie, not reaped: its end is done before the kill starts. */
	ASSERT(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0,
	    "the child exits");

	/*
	 * session_kill on an already-exited child should not hang, and says
	 * the end was the child's own: exit 2, not our signal.
	 */
	ASSERT(session_kill(pid, 0, 500, &st) == 0 && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 2, "kill of exited child: its own end reported");

	/* Another's SIGKILL, before ours: the session's end, reported. */
	pid = fork();
	if (pid == 0) {
		(void)pause();
		_exit(0);
	}
	ASSERT(pid > 0, "fork should succeed");
	ASSERT(kill(pid, SIGKILL) == 0 &&
	    waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0,
	    "the child is killed");
	ASSERT(session_kill(pid, 0, 500, &st) == 0 && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGKILL, "a SIGKILL before ours is reported");

	/*
	 * Another's SIGTERM, before ours: the session's end, reported,
	 * though it is the very signal session_kill sends.
	 */
	pid = fork();
	if (pid == 0) {
		(void)pause();
		_exit(0);
	}
	ASSERT(pid > 0, "fork should succeed");
	ASSERT(kill(pid, SIGTERM) == 0 &&
	    waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0,
	    "the child is terminated");
	ASSERT(session_kill(pid, 0, 500, &st) == 0 && st != -1 &&
	    WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM,
	    "a SIGTERM before ours is reported");
	PASS();
}

/*
 * A session's exit code named by kind: a VM's by its VMM's ends first,
 * then the launcher's; a container's by the launcher's only.
 */
static void
test_end_str(void)
{
	const char	*s;

	TEST(end_str);
	s = session_end_str(1, VMM_EXIT_CRASH);
	ASSERT(s != NULL && strcmp(s, vmm_exit_str(VMM_EXIT_CRASH)) == 0,
	    "a VM's crash, by its VMM's words");
	s = session_end_str(1, SESSION_EXIT_ROOTFS);
	ASSERT(s != NULL && strcmp(s, session_exit_str(SESSION_EXIT_ROOTFS))
	    == 0, "a VM whose launch died before the VMM: the launcher's");
	ASSERT(session_end_str(0, VMM_EXIT_CRASH) ==
	    session_exit_str(VMM_EXIT_CRASH),
	    "a container's code is never read as a VMM's");
	ASSERT(session_end_str(1, 77) == NULL && session_end_str(0, 77) == NULL,
	    "a code neither names: NULL");
	PASS();
}

static void
test_validate_kind(void)
{
	struct session_config	 cfg;
	const char		*sargv[2];
	char			 errbuf[256];

	TEST(validate_kind);

	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	ASSERT(session_config_validate(&cfg, errbuf,
	    sizeof(errbuf)) == 0, "kind vm should validate");

	default_config(&cfg);
	cfg.kind = 99;
	ASSERT(session_config_validate(&cfg, errbuf,
	    sizeof(errbuf)) == -1, "unknown kind must fail closed");

	/* A VM speaks only the bus: custom argv is a config error. */
	default_config(&cfg);
	cfg.kind = SESSION_KIND_VM;
	sargv[0] = "sleep";
	sargv[1] = NULL;
	cfg.argv = sargv;
	ASSERT(session_config_validate(&cfg, errbuf,
	    sizeof(errbuf)) == -1, "vm with argv must fail closed");

	default_config(&cfg);
	cfg.cg_cpu_max = SESSION_CPU_MAX_PCT;
	ASSERT(session_config_validate(&cfg, errbuf,
	    sizeof(errbuf)) == 0, "cpu_max at the cap validates");
	cfg.cg_cpu_max = SESSION_CPU_MAX_PCT + 1;
	ASSERT(session_config_validate(&cfg, errbuf,
	    sizeof(errbuf)) == -1, "cpu_max past the cap must fail");

	PASS();
}

/*
 * The grace: a session told to end (its SHUTDOWN) ends itself inside it,
 * unsignalled, and that end is its own; one that does not is sent the
 * SIGTERM only when the grace has run out.
 */
static void
test_kill_grace(void)
{
	struct timespec	t0, t1;
	pid_t		pid;
	int		st, i;
	long		ms;

	TEST(kill_grace);

	/* i 0 with no grace: the same child is ours, by the SIGTERM. */
	for (i = 0; i < 2; i++) {
		pid = fork();
		if (pid == 0) {
			(void)poll(NULL, 0, 300);
			_exit(0);
		}
		ASSERT(pid > 0, "fork should succeed");
		ASSERT(session_kill(pid, i == 0 ? 0 : 2000, 500, &st) == 0,
		    "kill should succeed");
		if (i == 0)
			ASSERT(st == -1, "no grace: our SIGTERM ends it");
		else
			ASSERT(st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == 0,
			    "inside the grace: its own exit 0, unsignalled");
	}

	pid = fork();
	if (pid == 0) {
		for (;;)
			(void)pause();
	}
	ASSERT(pid > 0, "fork should succeed");
	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t0) == 0, "clock");
	ASSERT(session_kill(pid, 400, 500, &st) == 0 && st == -1,
	    "one that never ends is ended by our SIGTERM");
	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t1) == 0, "clock");
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	ASSERT(ms >= 400, "no SIGTERM before the grace ran out");
	PASS();
}

static void
test_kill_bad_pid(void)
{
	int	st;

	TEST(kill_bad_pid);
	/*
	 * pid 0 and -1 mean "reaped by another owner" after the
	 * SIGCHLD-sweep stamp; they must be fast no-ops.  kill(0)
	 * or kill(-1) leaving session_kill would signal the whole
	 * process group or everything the uid owns.
	 */
	ASSERT(session_kill(0, 0, 100, &st) == 0 && st == -1,
	    "session_kill(0) must no-op, reaping none");
	ASSERT(session_kill(-1, 0, 100, NULL) == 0,
	    "session_kill(-1) must no-op");
	PASS();
}

static void
test_kill_negative_timeout(void)
{
	pid_t	pid;
	int	status;

	TEST(kill_negative_timeout);

	pid = fork();
	if (pid == 0) {
		(void)pause();
		_exit(0);
	}

	ASSERT(pid > 0, "fork should succeed");

	/*
	 * Negative timeout should go straight to SIGKILL; the end is the
	 * signals sent, so none is reported.
	 */
	ASSERT(session_kill(pid, 0, -1, &status) == 0 && status == -1,
	    "negative timeout should still work: our end not reported");

	/* Ensure no zombie. */
	(void)waitpid(pid, &status, WNOHANG);
	PASS();
}

static void
kill_after_term_exit(int sig)
{
	(void)sig;
	_exit(3);
}

/*
 * After session_kill's SIGTERM: an end by that signal is ours, not
 * reported; any other end is the session's own, reported.  Each child
 * says it is ready first, so the SIGTERM finds it as set up.
 */
static void
test_kill_after_term(void)
{
	pid_t	pid;
	int	p[2], st, i;
	char	c;

	TEST(kill_after_term);

	for (i = 0; i < 2; i++) {
		ASSERT(pipe(p) == 0, "pipe should succeed");
		pid = fork();
		if (pid == 0) {
			if (i == 1)
				(void)signal(SIGTERM, kill_after_term_exit);
			(void)write(p[1], "r", 1);
			for (;;)
				(void)pause();
		}
		ASSERT(pid > 0, "fork should succeed");
		(void)close(p[1]);
		ASSERT(read(p[0], &c, 1) == 1, "the child is ready");
		(void)close(p[0]);
		ASSERT(session_kill(pid, 0, 2000, &st) == 0,
		    "kill should succeed");
		if (i == 0)
			ASSERT(st == -1,
			    "an end by our SIGTERM is not reported");
		else
			ASSERT(st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == 3,
			    "its own exit 3 after our SIGTERM is reported");
	}
	PASS();
}

/*
 * A container's reaper is its namespace's init and cannot die by the
 * signal it re-raises: its app's signal death leaves it as exit 128+n.
 * The relay turns that back into signal n, for 129 to 159 and a signal
 * whose default ends a process, so the launcher sees what a VM's would.
 * Under the relay's seccomp filter, which must let the raise through.
 */
static void
test_relay_signal_death(void)
{
	static const struct {
		const char	*cmd;
		int		 signalled;	/* n is a signal, or an exit */
		int		 n;
		const char	*what;
	} ends[] = {
		{ "kill -SEGV $$", 1, SIGSEGV,
		    "a crash reads as its signal, not exit 139" },
		{ "exit 143", 1, SIGTERM,
		    "exit 143 reads as SIGTERM, the shell's convention" },
		{ "kill -KILL $$", 1, SIGKILL,
		    "the app's SIGKILL reads as its signal, not exit 137" },
		{ "exit 147", 0, 147,
		    "exit 147 is an exit: it never stops the relay" },
		{ "exit 148", 0, 148,
		    "exit 148 is an exit: SIGTSTP never stops the relay" },
		{ "exit 162", 0, 162,
		    "exit 162 is past the classic signals: an exit" },
	};
	struct session_config	 cfg;
	const char		*argv[4];
	pid_t			 pid;
	size_t			 i;
	int			 st;

	TEST(relay_signal_death);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	for (i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
		(void)session_cleanup("sigtest");
		default_config(&cfg);
		cfg.name = "sigtest";
		cfg.rootfs = "/";
		cfg.daemon_path = "/bin/sh";
		cfg.net = SESSION_NET_HOST;
		cfg.seccomp = SESSION_SECCOMP_BASIC;
		argv[0] = "sh";
		argv[1] = "-c";
		argv[2] = ends[i].cmd;
		argv[3] = NULL;
		cfg.argv = argv;

		pid = session_launch(&cfg);
		ASSERT(pid > 0, "launch should succeed");
		while (waitpid(pid, &st, WUNTRACED) < 0 && errno == EINTR)
			;
		if (WIFSTOPPED(st)) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
			st = -1;
		}
		(void)session_cleanup("sigtest");
		if (ends[i].signalled)
			ASSERT(st != -1 && WIFSIGNALED(st) &&
			    WTERMSIG(st) == ends[i].n, ends[i].what);
		else
			ASSERT(st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == ends[i].n, ends[i].what);
	}
	PASS();
}

static void
test_wait_bad_pid(void)
{
	TEST(wait_bad_pid);
	ASSERT(session_wait(-1) == -1, "bad PID should fail");
	PASS();
}

static void
test_cleanup_no_cgroup(void)
{
	TEST(cleanup_no_cgroup);
	/* Cleaning up a nonexistent cgroup should succeed (ENOENT). */
	ASSERT(session_cleanup("nonexistent_session_xyz") == 0,
	    "cleanup of absent cgroup should succeed");
	PASS();
}

static void
test_cleanup_null_name(void)
{
	TEST(cleanup_null_name);
	ASSERT(session_cleanup(NULL) == -1, "NULL name should fail");
	PASS();
}

static void
test_cleanup_empty_name(void)
{
	TEST(cleanup_empty_name);
	ASSERT(session_cleanup("") == -1, "empty name should fail");
	PASS();
}

static int
have_cgroup_v2(void)
{
	struct stat	st;

	return (stat("/sys/fs/cgroup/cgroup.controllers", &st) == 0);
}

static int
read_cgroup_file(const char *path, char *buf, size_t len)
{
	ssize_t	 n;
	int	 fd;

	if (len == 0)
		return (-1);

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return (-1);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n < 0)
		return (-1);
	buf[n] = '\0';
	/* Strip trailing newline. */
	if (n > 0 && buf[n - 1] == '\n')
		buf[n - 1] = '\0';
	return (0);
}

/*
 * A launch given a log pipe (log_fd, the monitor's: mon_log.h): its
 * standard error is the pipe, so its lines reach the monitor and never
 * the kernel's log by the inherited descriptor; its standard output is
 * the launcher's, unchanged.  The parent's write end stays its own to
 * close.
 */
static void
test_launch_log_fd(void)
{
	struct session_config	 cfg;
	const char		*argv[4];
	char			 out[] = "/tmp/logfd-out.XXXXXX";
	char			 buf[256];
	pid_t			 pid;
	ssize_t			 n;
	size_t			 got = 0;
	int			 lp[2], ofd, saved;

	TEST(launch_log_fd);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	(void)session_cleanup("logfd");
	default_config(&cfg);
	cfg.name = "logfd";
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sh";
	argv[0] = "sh";
	argv[1] = "-c";
	argv[2] = "echo to-stderr >&2; echo to-stdout";
	argv[3] = NULL;
	cfg.argv = argv;
	cfg.net = SESSION_NET_HOST;
	ASSERT(pipe(lp) == 0, "pipe");
	ASSERT((ofd = mkstemp(out)) >= 0, "mkstemp");
	(void)fflush(stdout);
	saved = dup(STDOUT_FILENO);
	(void)dup2(ofd, STDOUT_FILENO);
	cfg.log_fd = lp[1];
	pid = session_launch(&cfg);
	(void)dup2(saved, STDOUT_FILENO);
	(void)close(saved);
	ASSERT(pid > 0, "launch should succeed");
	ASSERT(fcntl(lp[1], F_GETFD) != -1,
	    "the parent's write end not closed by the launch");
	(void)close(lp[1]);
	(void)session_wait(pid);
	(void)session_cleanup("logfd");
	while (got < sizeof(buf) - 1 &&
	    (n = read(lp[0], buf + got, sizeof(buf) - 1 - got)) > 0)
		got += (size_t)n;
	buf[got] = '\0';
	(void)close(lp[0]);
	ASSERT(strcmp(buf, "to-stderr\n") == 0,
	    "standard error came through the pipe, and only it");
	n = pread(ofd, buf, sizeof(buf) - 1, 0);
	buf[n > 0 ? n : 0] = '\0';
	(void)close(ofd);
	(void)unlink(out);
	ASSERT(strcmp(buf, "to-stdout\n") == 0,
	    "standard output stayed the launcher's");
	PASS();
}

/*
 * The cgroup's out of memory kill, as the monitor reads it at a session's
 * end (session_cgroup_oom, the alert's words): none counted for a
 * session that lives in its bound, one for a session past it, which the
 * kernel kills with SIGKILL; no cgroup, none.
 */
static void
test_cgroup_oom(void)
{
	struct session_config	 cfg;
	const char		*argv[4];
	pid_t			 pid;
	int			 status;

	TEST(cgroup_oom);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	(void)session_cleanup("cgoom");
	ASSERT(session_cgroup_oom("cgoom") == 0, "no cgroup: no kill");

	default_config(&cfg);
	cfg.name = "cgoom";
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sh";
	argv[0] = "sh";
	argv[1] = "-c";
	argv[2] = "exit 0";
	argv[3] = NULL;
	cfg.argv = argv;
	cfg.net = SESSION_NET_HOST;
	cfg.cg_mem_max = 16 * 1024 * 1024ULL;
	cfg.cg_swap_max = 1;		/* a page at most: no way round it */
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");
	ASSERT(waitpid(pid, &status, 0) == pid, "reaped");
	ASSERT(session_cgroup_oom("cgoom") == 0,
	    "a session in its bound: no kill counted");
	(void)session_cleanup("cgoom");

	/* 64 MiB held in a shell variable, past its 16. */
	argv[2] = "x=$(head -c 67108864 /dev/zero | tr '\\0' a); echo ${#x}";
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");
	ASSERT(waitpid(pid, &status, 0) == pid, "reaped");
	ASSERT(session_cgroup_oom("cgoom") == 16,
	    "a session past its bound: the kill counted, at its 16 MiB");
	ASSERT(session_cleanup("cgoom") == 0, "cleanup should succeed");
	ASSERT(session_cgroup_oom("cgoom") == 0, "gone: no kill");
	PASS();
}
static void
test_cgroup_limits(void)
{
	struct session_config	 cfg;
	const char		*argv[3];
	pid_t			 pid;
	char			 buf[64];

	TEST(cgroup_limits);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");

	/* Clean up stale cgroup from a prior crashed run. */
	(void)session_cleanup("cgtest");

	default_config(&cfg);
	cfg.name = "cgtest";
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sleep";
	argv[0] = "sleep";
	argv[1] = "30";
	argv[2] = NULL;
	cfg.argv = argv;
	cfg.net = SESSION_NET_HOST;

	/* Exercise all five cgroup knobs. */
	cfg.cg_pids_max = 42;
	cfg.cg_mem_max = 256 * 1024 * 1024ULL;
	cfg.cg_mem_high = 128 * 1024 * 1024ULL;
	cfg.cg_cpu_weight = 500;
	cfg.cg_cpu_max = 150;

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");

	/*
	 * Cgroup files are written by the parent before
	 * session_launch returns — no race with the child.
	 */

	/* Verify pids.max was written. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/pids.max",
	    buf, sizeof(buf)) == 0,
	    "should read pids.max");
	ASSERT(strcmp(buf, "42") == 0, "pids.max should be 42");

	/* Verify memory.max was written. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/memory.max",
	    buf, sizeof(buf)) == 0,
	    "should read memory.max");
	ASSERT(strcmp(buf, "268435456") == 0,
	    "memory.max should be 268435456");

	/* Verify memory.high was written. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/memory.high",
	    buf, sizeof(buf)) == 0,
	    "should read memory.high");
	ASSERT(strcmp(buf, "134217728") == 0,
	    "memory.high should be 134217728");

	/* Verify cpu.weight was written. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/cpu.weight",
	    buf, sizeof(buf)) == 0,
	    "should read cpu.weight");
	ASSERT(strcmp(buf, "500") == 0,
	    "cpu.weight should be 500");

	/* Verify cpu.max was written: 150% = 150000us per 100ms. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/cpu.max",
	    buf, sizeof(buf)) == 0,
	    "should read cpu.max");
	ASSERT(strcmp(buf, "150000 100000") == 0,
	    "cpu.max should be 150000 100000");

	/* No card, its swap left as the kernel's default. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/memory.swap.max",
	    buf, sizeof(buf)) == 0,
	    "should read memory.swap.max");
	ASSERT(strcmp(buf, "max") == 0,
	    "memory.swap.max should be max with no card");

	/* Verify child is actually in the cgroup. */
	ASSERT(read_cgroup_file(
	    SESSION_CGROUP_ROOT "/cgtest/cgroup.procs",
	    buf, sizeof(buf)) == 0,
	    "should read cgroup.procs");
	ASSERT(buf[0] != '\0',
	    "cgroup.procs should list at least one PID");

	/*
	 * Kill session and clean up cgroup; the cleanup says the most
	 * tasks the group held (pids.peak), on stderr, caught here.
	 */
	ASSERT(session_kill(pid, 0, 2000, NULL) == 0,
	    "session_kill should succeed");
	{
		char	errf[] = "/tmp/cgtest-err.XXXXXX", said[256];
		int	efd, saved, rc;
		ssize_t	n;

		ASSERT((efd = mkstemp(errf)) >= 0, "mkstemp");
		(void)fflush(stderr);
		saved = dup(STDERR_FILENO);
		(void)dup2(efd, STDERR_FILENO);
		rc = session_cleanup("cgtest");
		(void)fflush(stderr);
		(void)dup2(saved, STDERR_FILENO);
		(void)close(saved);
		n = pread(efd, said, sizeof(said) - 1, 0);
		(void)close(efd);
		(void)unlink(errf);
		said[n > 0 ? n : 0] = '\0';
		ASSERT(rc == 0, "cleanup should succeed");
		ASSERT(strstr(said, "session cgtest: pids.peak ") != NULL,
		    "cleanup should say the group's pids.peak");
		ASSERT(strstr(said, "session cgtest: memory.peak ") != NULL &&
		    strstr(said, "session cgtest: memory.swap.peak ") != NULL,
		    "cleanup should say the group's memory and swap peaks");
	}

	/* Verify cgroup directory was removed. */
	{
		struct stat	st;

		ASSERT(stat(SESSION_CGROUP_ROOT "/cgtest", &st) != 0,
		    "cgroup dir should be gone");
	}

	PASS();
}

/*
 * Verify that session_env entries reach the daemon's environ.
 *
 * Creates a shell script that dumps env to a file, launches it
 * via session_launch in custom mode, waits for exit, reads the
 * dump, and asserts each configured env var is present.
 */
static void
test_envp_custom_mode(void)
{
	struct session_config	 cfg;
	const char		*argv[3];
	char			 script[] = "/var/tmp/scrotwm-test-env.sh";
	const char		*inside = "/var/tmp/out/scrotwm-test-env.sh";
	char			 envout[] = "/var/tmp/scrotwm-test-env.out";
	pid_t			 pid;
	int			 status, fd;
	FILE			*fp;
	char			 line[512];
	int			 found_path, found_home, found_lang, found_term;

	TEST(envp_custom_mode);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	/*
	 * Write a script that dumps env and exits.
	 * /tmp and /var/tmp are private tmpfs inside the namespace, so the
	 * host's /var/tmp is bound rw at /var/tmp/out to retrieve the output.
	 */
	(void)unlink(envout);
	fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		FAIL("cannot create test script");
	{
		const char *s =
		    "#!/bin/sh\n"
		    "/usr/bin/env > /var/tmp/out/scrotwm-test-env.out\n";
		(void)write(fd, s, strlen(s));
	}
	(void)close(fd);

	(void)session_cleanup("envtest");
	default_config(&cfg);
	cfg.name = "envtest";
	cfg.rootfs = "/";
	cfg.daemon_path = inside;
	cfg.net = SESSION_NET_HOST;
	argv[0] = inside;
	argv[1] = NULL;
	cfg.argv = argv;

	/* The host's /var/tmp rw at /var/tmp/out: the script and its output. */
	cfg.mounts[0].src = "/var/tmp";
	cfg.mounts[0].dst = "/var/tmp/out";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	cfg.nmounts = 1;

	/* Set env vars via the config mechanism. */
	cfg.envp[0] = "HOME=/home/testuser";
	cfg.envp[1] = "LANG=en_US.UTF-8";
	cfg.envp[2] = "TERM=xterm-256color";
	cfg.nenvp = 3;

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");

	status = session_wait(pid);
	ASSERT(WIFEXITED(status), "child should exit normally");
	ASSERT(WEXITSTATUS(status) == 0, "child should exit 0");

	(void)session_cleanup("envtest");

	/* Read and verify the env dump. */
	fp = fopen(envout, "r");
	ASSERT(fp != NULL, "env output file should exist");

	found_path = found_home = found_lang = found_term = 0;
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (strncmp(line, "PATH=", 5) == 0)
			found_path = 1;
		if (strcmp(line, "HOME=/home/testuser\n") == 0)
			found_home = 1;
		if (strcmp(line, "LANG=en_US.UTF-8\n") == 0)
			found_lang = 1;
		if (strcmp(line, "TERM=xterm-256color\n") == 0)
			found_term = 1;
	}
	(void)fclose(fp);
	(void)unlink(script);
	(void)unlink(envout);

	ASSERT(found_path, "PATH should be in env");
	ASSERT(found_home, "HOME should be in env");
	ASSERT(found_lang, "LANG should be in env");
	ASSERT(found_term, "TERM should be in env");
	PASS();
}

/*
 * Verify that session_env entries reach a bus-mode daemon's environ.
 *
 * Same approach but uses bus mode (argv == NULL).  The daemon_path
 * must accept "-f <fd>" and we use a script that ignores the args
 * and just dumps env.
 */
static void
test_envp_bus_mode(void)
{
	struct session_config	 cfg;
	char			 script[] = "/var/tmp/scrotwm-test-envbus.sh";
	const char		*inside =
	    "/var/tmp/out/scrotwm-test-envbus.sh";
	char			 envout[] = "/var/tmp/scrotwm-test-envbus.out";
	pid_t			 pid;
	int			 status, fd;
	FILE			*fp;
	char			 line[512];
	int			 found_path, found_home, found_lang;

	TEST(envp_bus_mode);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	/* Write a script that ignores args, dumps env, and exits. */
	(void)unlink(envout);
	fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		FAIL("cannot create test script");
	{
		const char *s =
		    "#!/bin/sh\n"
		    "/usr/bin/env > /var/tmp/out/scrotwm-test-envbus.out\n"
		    "exit 0\n";
		(void)write(fd, s, strlen(s));
	}
	(void)close(fd);

	(void)session_cleanup("envbus");
	default_config(&cfg);
	cfg.name = "envbus";
	cfg.rootfs = "/";
	cfg.daemon_path = inside;
	cfg.net = SESSION_NET_HOST;
	/* Bus mode: argv == NULL (default from memset). */

	/* The host's /var/tmp rw at /var/tmp/out: the script and its output. */
	cfg.mounts[0].src = "/var/tmp";
	cfg.mounts[0].dst = "/var/tmp/out";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	cfg.nmounts = 1;

	/* Set env vars via the config mechanism. */
	cfg.envp[0] = "HOME=/home/bustest";
	cfg.envp[1] = "LANG=C.UTF-8";
	cfg.nenvp = 2;

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");

	status = session_wait(pid);
	ASSERT(WIFEXITED(status), "child should exit normally");

	(void)session_cleanup("envbus");

	/* Read and verify the env dump. */
	fp = fopen(envout, "r");
	ASSERT(fp != NULL, "env output file should exist");

	found_path = found_home = found_lang = 0;
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (strncmp(line, "PATH=", 5) == 0)
			found_path = 1;
		if (strcmp(line, "HOME=/home/bustest\n") == 0)
			found_home = 1;
		if (strcmp(line, "LANG=C.UTF-8\n") == 0)
			found_lang = 1;
	}
	(void)fclose(fp);
	(void)unlink(script);
	(void)unlink(envout);

	ASSERT(found_path, "PATH should be in env");
	ASSERT(found_home, "HOME should be in env");
	ASSERT(found_lang, "LANG should be in env");
	PASS();
}

static void
test_seccomp_basic_launch(void)
{
	struct session_config	 cfg;
	const char		*argv[3];
	pid_t			 pid, ret;
	int			 status;
	struct timespec		 ts;

	TEST(seccomp_basic_launch);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	(void)session_cleanup("sectest");
	default_config(&cfg);
	cfg.name = "sectest";
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sleep";
	argv[0] = "sleep";
	argv[1] = "30";
	argv[2] = NULL;
	cfg.argv = argv;
	cfg.net = SESSION_NET_HOST;
	cfg.seccomp = SESSION_SECCOMP_BASIC;

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");

	/*
	 * If the seccomp filter is too restrictive, sleep dies
	 * immediately with SIGSYS (SECCOMP_RET_KILL_PROCESS) or
	 * an error from EPERM.  Give it 500ms to start, then
	 * verify it's still alive.
	 */
	ts.tv_sec = 0;
	ts.tv_nsec = 500000000;
	(void)nanosleep(&ts, NULL);

	ret = waitpid(pid, &status, WNOHANG);
	ASSERT(ret == 0,
	    "child should be alive (seccomp not too restrictive)");

	ASSERT(session_kill(pid, 0, 2000, NULL) == 0,
	    "session_kill should succeed");
	(void)session_cleanup("sectest");

	PASS();
}

/*
 * What the session reports of itself, as its exit status: 1 its effective
 * capabilities are none, 2 its /dev lacks the host's kmsg, 4 /swmdata took
 * no write, 8 no_new_privs is set, 16 a seccomp filter is on, 32 it sees
 * the host's /dev/shm (a mark planted there), 64 its /mnt is not a tmpfs
 * of its own, nosuid, device nodes allowed, 128 its hard descriptor limit
 * is at most SESSION_CONTAINER_NOFILE.  A rescue session reports 0 (the
 * test's own hard limit, raised above it before the launch, kept); any
 * other, the first five, 64 and 128: no session sees the host's /dev/shm.
 */
#define RESCUE_PROBE							\
	"r=0; s=/proc/self/status; "					\
	"grep -q '^CapEff:[[:space:]]*0*$' $s && r=$((r | 1)); "	\
	"[ -c /dev/kmsg ] || r=$((r | 2)); "				\
	"echo rescue > /swmdata/probe 2>/dev/null || r=$((r | 4)); "	\
	"grep -q '^NoNewPrivs:[[:space:]]*1' $s && r=$((r | 8)); "	\
	"grep -q '^Seccomp:[[:space:]]*[12]' $s && r=$((r | 16)); "	\
	"[ -e /dev/shm/.rsctest-mark ] && r=$((r | 32)); "		\
	"m=$(awk '$5 == \"/mnt\" { for (i = 7; $i != \"-\"; i++); "	\
	"print $6, $(i + 1) }' /proc/self/mountinfo); "			\
	"case \"$m\" in *nodev*) r=$((r | 64)) ;; "			\
	"*nosuid*\\ tmpfs) ;; *) r=$((r | 64)) ;; esac; "		\
	"h=$(awk '/^Max open files/ { print $5 }' /proc/self/limits); "	\
	"[ \"$h\" -le 4096 ] 2>/dev/null && r=$((r | 128)); "		\
	"exit $r"

/*
 * One launch of the probe, rescue or not, from a host root that has a
 * /swmdata: this child's own mount namespace, pivoted onto an overlay of
 * the real root (nothing is written to it) with the host's /dev, /proc,
 * /sys and /tmp bound in and a tmpfs at /swmdata.  Exits with the
 * session's status, or 100 + a step when the scaffolding fails; for a
 * rescue session 0 needs the probe's write at the host's /swmdata too.
 */
static int
rescue_launch_child(int rescue, const char *t)
{
	static const char *const binds[] = { "dev", "proc", "sys", "tmp" };
	struct session_config	 cfg;
	const char		*argv[4];
	char			 p[PATH_MAX];
	char			 buf[16];
	pid_t			 pid;
	size_t			 i;
	int			 st, fd;
	ssize_t			 n;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (101);
	if (mount("tmpfs", t, "tmpfs", 0, NULL) != 0)
		return (102);
	(void)snprintf(p, sizeof(p), "%s/up", t);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/work", t);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/root", t);
	(void)mkdir(p, 0755);
	{
		char	opts[PATH_MAX * 2];

		(void)snprintf(opts, sizeof(opts),
		    "lowerdir=/,upperdir=%s/up,workdir=%s/work", t, t);
		if (mount("overlay", p, "overlay", 0, opts) != 0)
			return (103);
	}
	for (i = 0; i < sizeof(binds) / sizeof(binds[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/root/%s", t, binds[i]);
		(void)snprintf(buf, sizeof(buf), "/%s", binds[i]);
		if (mount(buf, p, NULL, MS_BIND | MS_REC, NULL) != 0)
			return (104);
	}
	(void)snprintf(p, sizeof(p), "%s/root" SESSION_SWMDATA_ROOT, t);
	if ((mkdir(p, 0755) != 0 && errno != EEXIST) ||
	    mount("tmpfs", p, "tmpfs", 0, NULL) != 0)
		return (105);
	(void)snprintf(p, sizeof(p), "%s/root/.rsc_old", t);
	if (mkdir(p, 0700) != 0)
		return (106);
	(void)snprintf(p, sizeof(p), "%s/root", t);
	if (chdir(p) != 0 || syscall(SYS_pivot_root, ".", ".rsc_old") != 0)
		return (107);
	if (chdir("/") != 0 || umount2("/.rsc_old", MNT_DETACH) != 0)
		return (108);

	(void)session_cleanup("rsctest");
	default_config(&cfg);
	cfg.name = "rsctest";
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sh";
	argv[0] = "sh";
	argv[1] = "-c";
	argv[2] = RESCUE_PROBE;
	argv[3] = NULL;
	cfg.argv = argv;
	cfg.net = SESSION_NET_HOST;
	cfg.seccomp = rescue ? SESSION_SECCOMP_NONE : SESSION_SECCOMP_BASIC;
	cfg.rescue = rescue;
	/* The mark: a file in the host's /dev/shm, for the session to miss. */
	if ((fd = open("/dev/shm/.rsctest-mark", O_WRONLY | O_CREAT |
	    O_CLOEXEC, 0600)) < 0)
		return (113);
	(void)close(fd);
	/* A hard limit above the container's: the rescue session keeps it. */
	{
		struct rlimit	nf = { 65536, 65536 };

		if (setrlimit(RLIMIT_NOFILE, &nf) != 0)
			return (114);
	}
	pid = session_launch(&cfg);
	st = pid > 0 ? session_wait(pid) : 0;
	(void)unlink("/dev/shm/.rsctest-mark");
	if (pid <= 0)
		return (109);
	(void)session_cleanup("rsctest");
	if (!WIFEXITED(st))
		return (110);
	if (!rescue || WEXITSTATUS(st) != 0)
		return (WEXITSTATUS(st));
	/* The write landed on the host's /swmdata, not a copy. */
	if ((fd = open(SESSION_SWMDATA_ROOT "/probe", O_RDONLY)) < 0)
		return (111);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	return (n == 7 && memcmp(buf, "rescue\n", 7) == 0 ? 0 : 112);
}

/*
 * A rescue session keeps its power: every capability, no no_new_privs, no
 * seccomp, the host's /dev and /swmdata, read-write.  The same launch,
 * not rescue, has none of it -- so each of the five is the rescue branch's
 * doing, not the probe's.
 */
static void
test_rescue_launch(void)
{
	pid_t	pid;
	int	st, i, want;

	TEST(rescue_launch);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	for (i = 1; i >= 0; i--) {
		char	t[] = "/tmp/rsctest.XXXXXX";
		int	ok;

		want = i ? 0 : 1 | 2 | 4 | 8 | 16 | 64 | 128;
		/* The parent's, so it is removed whatever the child did. */
		if (mkdtemp(t) == NULL)
			FAIL("rescue launch: mkdtemp");
		if ((pid = fork()) == -1) {
			(void)rmdir(t);
			FAIL("rescue launch: fork");
		}
		if (pid == 0)
			_exit(rescue_launch_child(i, t));
		ok = waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
		    WEXITSTATUS(st) == want;
		(void)rmdir(t);
		if (!ok) {
			printf("(%s: status %d) ", i ? "rescue" : "not rescue",
			    WIFEXITED(st) ? WEXITSTATUS(st) : -1);
			FAIL(i ? "rescue launch: caps, no filter, the host's "
			    "/dev and /swmdata, its own /dev/shm and /mnt" :
			    "rescue launch: none of it without rescue");
		}
	}
	PASS();
}

/*
 * The parent-death cascade, discriminated from the cgroup backstop:
 * kill -9 the relay and the namespace must empty by pdeathsig alone —
 * cgroup.procs drains with NO destroy or cleanup call.  Deleting any
 * of the three prctls leaves the reaper (and the app under it)
 * orphaned and this poll times out; the cgroup.kill backstop only
 * runs from session_cleanup, which is deliberately not called until
 * the assert has already decided.
 */
static void
test_pdeathsig_cascade(void)
{
	struct session_config	 cfg;
	const char		*sargv[3];
	char			 buf[256];
	pid_t			 pid;
	int			 i, empty;

	TEST(pdeathsig_cascade);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");

	(void)session_cleanup("pdtest");

	default_config(&cfg);
	cfg.name = "pdtest";
	cfg.rootfs = "/";
	cfg.daemon_path = "/bin/sleep";
	sargv[0] = "sleep";
	sargv[1] = "30";
	sargv[2] = NULL;
	cfg.argv = sargv;
	cfg.net = SESSION_NET_HOST;

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "launch should succeed");

	/*
	 * The FULL tree must be alive before the crash — relay,
	 * reaper, app: three pids.  "Non-empty" is tautological (the
	 * parent moves the relay in before launch returns), and an
	 * instantly dead grandchild latches it — the exact vacuity
	 * that hid the getppid-in-pid-ns bug.
	 */
	{
		int	npids = 0;

		for (i = 0; i < 300 && npids < 3; i++) {
			npids = 0;
			if (read_cgroup_file(
			    SESSION_CGROUP_ROOT "/pdtest/cgroup.procs",
			    buf, sizeof(buf)) == 0 && buf[0] != '\0') {
				const char	*p;

				npids = 1;
				for (p = buf; *p != '\0'; p++)
					if (*p == '\n' && p[1] != '\0')
						npids++;
			}
			if (npids < 3)
				(void)poll(NULL, 0, 10);
		}
		ASSERT(npids >= 3,
		    "relay+reaper+app all alive before the kill");
	}

	/* The crash: SIGKILL the relay, the one unforwardable end. */
	ASSERT(kill(pid, SIGKILL) == 0, "kill relay");
	for (;;) {
		if (waitpid(pid, NULL, 0) == pid)
			break;
		if (errno != EINTR)
			break;
	}

	/* pdeathsig alone must drain the namespace. */
	empty = 0;
	for (i = 0; i < 300; i++) {
		if (read_cgroup_file(
		    SESSION_CGROUP_ROOT "/pdtest/cgroup.procs",
		    buf, sizeof(buf)) == 0 && buf[0] == '\0') {
			empty = 1;
			break;
		}
		(void)poll(NULL, 0, 10);
	}
	ASSERT(empty, "namespace must die with its relay (pdeathsig)");

	ASSERT(session_cleanup("pdtest") == 0, "cleanup after cascade");
	PASS();
}

/*
 * /dev/kvm by descriptor: the opener hands every VM the kvm device, read
 * and write, close-on-exec, above stdio; the bus argv names it -M, the
 * keep set holds it, and close lets it go.  And with no /dev/kvm -- a
 * mount namespace of our own with an empty /dev, as root -- the open fails
 * with the reason and leaves nothing open.
 */
static void
test_vm_files_kvm(void)
{
	struct session_config	 cfg;
	struct stat		 st;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			 errbuf[256], num[16];
	char			 kernel[] = "/tmp/vmkvm-XXXXXX";
	int			 keep[SESSION_KEEP_MAX], before, i, n, found;
	int			 status, kfd;
	pid_t			 pid;

	TEST(vm_files_kvm);
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		SKIP("no /dev/kvm to open");
	/* A kernel of its own: none named means the signed blob's lookup. */
	if ((kfd = mkstemp(kernel)) == -1 || write(kfd, "k", 1) != 1 ||
	    close(kfd) != 0)
		FAIL("a kernel file");
	default_config(&cfg);
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_VM;
	cfg.kernel_path = kernel;
	before = open_fds();
	errbuf[0] = '\0';
	ASSERT(session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) == 0,
	    errbuf);
	ASSERT(cfg.kvm_fd > 2 && fstat(cfg.kvm_fd, &st) == 0 &&
	    S_ISCHR(st.st_mode) && major(st.st_rdev) == 10 &&
	    minor(st.st_rdev) == 232, "the kvm fd is /dev/kvm, above stdio");
	ASSERT((fcntl(cfg.kvm_fd, F_GETFL) & O_ACCMODE) == O_RDWR &&
	    (fcntl(cfg.kvm_fd, F_GETFD) & FD_CLOEXEC) != 0,
	    "the kvm fd is read-write and close-on-exec");
	cfg.bus_fd = -1;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0, "bus argv");
	(void)snprintf(num, sizeof(num), "%d", cfg.kvm_fd);
	for (found = 0, i = 0; argv[i] != NULL && argv[i + 1] != NULL; i++)
		if (strcmp(argv[i], "-M") == 0 && strcmp(argv[i + 1], num) == 0)
			found = 1;
	ASSERT(found, "the bus argv says -M and the kvm fd");
	n = session_bus_fds(&cfg, keep);
	for (found = 0, i = 0; i < n; i++)
		if (keep[i] == cfg.kvm_fd)
			found = 1;
	ASSERT(found, "the keep set holds the kvm fd");
	session_vm_files_close(&cfg);
	ASSERT(cfg.kvm_fd == 0 && open_fds() == before,
	    "close lets the kvm fd go");

	if (!have_cap_sys_admin()) {
		(void)unlink(kernel);
		PASS();
	}
	fflush(stdout);
	if ((pid = fork()) == 0) {
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount("tmpfs", "/dev", "tmpfs", 0, "size=4k") != 0)
			_exit(2);
		default_config(&cfg);
		cfg.rootfs = "/";
		cfg.kind = SESSION_KIND_VM;
		cfg.kernel_path = kernel;
		before = open_fds();
		n = session_vm_files_open(&cfg, errbuf, sizeof(errbuf));
		_exit(n == -1 && strstr(errbuf, "/dev/kvm") != NULL &&
		    cfg.kvm_fd == 0 && open_fds() == before ? 0 : 1);
	}
	(void)unlink(kernel);
	ASSERT(pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "no /dev/kvm: refused with the reason, nothing left open");
	PASS();
}

/*
 * A fake sysfs under root for render node 128 of a GPU at 0000:00:02.0,
 * as the kernel lays it out, with what the subset must leave behind: the
 * device's config and its card0 with a metrics directory, another node,
 * /sys/kernel, /sys/firmware and /sys/module.  0, or -1.
 */
#define GFX_PCI		"devices/pci0000:00/0000:00:02.0"
static int
fake_gfx_sys(const char *root)
{
	static const char *const	dirs[] = {
		"dev", "dev/char", "devices", "devices/pci0000:00", GFX_PCI,
		GFX_PCI "/drm", GFX_PCI "/drm/renderD128", GFX_PCI "/drm/card0",
		GFX_PCI "/drm/card0/metrics", "kernel", "firmware", "module",
		"bus", "bus/pci"
	};
	static const char *const	files[] = {
		GFX_PCI "/uevent", "DRIVER=i915\nPCI_SLOT_NAME=0000:00:02.0\n",
		GFX_PCI "/vendor", "0x8086\n",
		GFX_PCI "/device", "0x7d55\n",
		GFX_PCI "/subsystem_vendor", "0x1028\n",
		GFX_PCI "/subsystem_device", "0x0cc1\n",
		GFX_PCI "/revision", "0x08\n",
		GFX_PCI "/config", "config space\n",
		GFX_PCI "/drm/renderD128/uevent",
		"MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n",
		GFX_PCI "/drm/card0/metrics/id", "1\n",
		"kernel/x", "x\n",
	};
	static const char *const	links[] = {
		"dev/char/226:128", "../../" GFX_PCI "/drm/renderD128",
		"dev/char/226:0", "../../" GFX_PCI "/drm/card0",
		GFX_PCI "/subsystem", "../../../bus/pci",
		GFX_PCI "/drm/renderD128/device", "../../../0000:00:02.0",
	};
	char	p[PATH_MAX];
	size_t	i;
	int	fd, ok;

	if (mkdir(root, 0755) != 0)
		return (-1);
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (snprintf(p, sizeof(p), "%s/%s", root, dirs[i]) >=
		    (int)sizeof(p) || mkdir(p, 0755) != 0)
			return (-1);
	for (i = 0; i < sizeof(files) / sizeof(files[0]); i += 2) {
		if (snprintf(p, sizeof(p), "%s/%s", root, files[i]) >=
		    (int)sizeof(p) || (fd = open(p, O_WRONLY | O_CREAT |
		    O_EXCL | O_CLOEXEC, 0444)) < 0)
			return (-1);
		ok = write(fd, files[i + 1], strlen(files[i + 1])) ==
		    (ssize_t)strlen(files[i + 1]);
		(void)close(fd);
		if (!ok)
			return (-1);
	}
	for (i = 0; i < sizeof(links) / sizeof(links[0]); i += 2)
		if (snprintf(p, sizeof(p), "%s/%s", root, links[i]) >=
		    (int)sizeof(p) || symlink(links[i + 1], p) != 0)
			return (-1);
	return (0);
}

/* What the subset of the fake holds, as gfxjail_probe lists it at /sys. */
static const char *const	gfx_subset_names[] = {
	"d /sys/dev",
	"d /sys/dev/char",
	"l /sys/dev/char/226:128 -> ../../" GFX_PCI "/drm/renderD128",
	"d /sys/devices",
	"d /sys/devices/pci0000:00",
	"d /sys/" GFX_PCI,
	"f /sys/" GFX_PCI "/uevent",
	"f /sys/" GFX_PCI "/vendor",
	"f /sys/" GFX_PCI "/device",
	"f /sys/" GFX_PCI "/subsystem_vendor",
	"f /sys/" GFX_PCI "/subsystem_device",
	"f /sys/" GFX_PCI "/revision",
	"l /sys/" GFX_PCI "/subsystem -> ../../../bus/pci",
	"d /sys/" GFX_PCI "/drm",
	"d /sys/" GFX_PCI "/drm/renderD128",
	"f /sys/" GFX_PCI "/drm/renderD128/uevent",
	"l /sys/" GFX_PCI "/drm/renderD128/device -> ../../../0000:00:02.0",
};

/* rm -r of a test's own scratch tree, no link followed. */
static void
gfx_rmtree(const char *path)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	char		 p[PATH_MAX];

	if (lstat(path, &st) != 0)
		return;
	if (S_ISDIR(st.st_mode) && (d = opendir(path)) != NULL) {
		while ((de = readdir(d)) != NULL)
			if (strcmp(de->d_name, ".") != 0 &&
			    strcmp(de->d_name, "..") != 0 &&
			    snprintf(p, sizeof(p), "%s/%s", path,
			    de->d_name) < (int)sizeof(p))
				gfx_rmtree(p);
		(void)closedir(d);
		(void)rmdir(path);
	} else
		(void)unlink(path);
}

/*
 * The sysfs subset (sys_gfx_subset) of a fake sysfs: each name the list
 * holds, the files' bytes the same, and nothing else -- no config, no
 * card0 or its metrics, no other node, no kernel, firmware or module.  A
 * node link that climbs out, a device link that names another device,
 * and a node that is not there: refused.
 */
static void
test_gfx_subset(void)
{
	char		 tmp[] = "/tmp/gfxsub.XXXXXX", sys[64], out[64];
	char		 p[PATH_MAX], err[256], b[64];
	char		 nm[256];
	const char	*n;
	struct stat	 st;
	size_t		 i, count = 0;
	int		 dir, ok = 1, fd;
	ssize_t		 r;
	FILE		*f;

	TEST(gfx_subset);
	if (mkdtemp(tmp) == NULL)
		FAIL("mkdtemp");
	(void)snprintf(sys, sizeof(sys), "%s/sys", tmp);
	(void)snprintf(out, sizeof(out), "%s/out", tmp);
	if (fake_gfx_sys(sys) != 0 || mkdir(out, 0755) != 0 ||
	    (dir = open(out, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		gfx_rmtree(tmp);
		FAIL("the fake sysfs");
	}
	if (sys_gfx_subset(sys, 128, dir, err, sizeof(err)) != 0) {
		printf("(%s) ", err);
		ok = 0;
	}
	for (i = 0; ok && i < sizeof(gfx_subset_names) /
	    sizeof(gfx_subset_names[0]); i++) {
		/* The name alone: no "x /sys/" before it, no " -> " after. */
		(void)strlcpy(nm, gfx_subset_names[i] + 7, sizeof(nm));
		nm[strcspn(nm, " ")] = '\0';
		n = nm;
		if (fstatat(dir, n, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
		    (gfx_subset_names[i][0] == 'd') != S_ISDIR(st.st_mode) ||
		    (gfx_subset_names[i][0] == 'l') != S_ISLNK(st.st_mode)) {
			printf("(%s) ", gfx_subset_names[i]);
			ok = 0;
		}
		if (ok && gfx_subset_names[i][0] == 'f') {
			(void)snprintf(p, sizeof(p), "%s/%s", sys, n);
			fd = openat(dir, n, O_RDONLY | O_CLOEXEC);
			r = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
			if (fd >= 0)
				(void)close(fd);
			b[r > 0 ? r : 0] = '\0';
			ok = (f = fopen(p, "r")) != NULL &&
			    fgets(p, sizeof(p), f) != NULL &&
			    strncmp(b, p, strlen(p)) == 0 &&
			    (st.st_mode & 07777) == 0444;
			if (f != NULL)
				(void)fclose(f);
		}
	}
	/* Nothing else: every name under out is one of the list's. */
	(void)snprintf(p, sizeof(p), "find %s | wc -l", out);
	if (ok && (f = popen(p, "r")) != NULL) {
		if (fscanf(f, "%zu", &count) != 1)
			count = 0;
		(void)pclose(f);
	}
	ok = ok && count == sizeof(gfx_subset_names) /
	    sizeof(gfx_subset_names[0]) + 1;
	(void)close(dir);
	gfx_rmtree(out);

	/* A node link that climbs out of devices/: refused, nothing made. */
	(void)snprintf(p, sizeof(p), "%s/dev/char/226:129", sys);
	(void)symlink("../../devices/../kernel/drm/renderD129", p);
	(void)mkdir(out, 0755);
	dir = open(out, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ok = ok && dir >= 0 && sys_gfx_subset(sys, 129, dir, err,
	    sizeof(err)) == -1 && strstr(err, "not a render node") != NULL &&
	    sys_gfx_subset(sys, 130, dir, err, sizeof(err)) == -1 &&
	    strstr(err, "no render node 130") != NULL;
	/* A device link naming another device. */
	(void)snprintf(p, sizeof(p), "%s/" GFX_PCI "/drm/renderD128/device",
	    sys);
	(void)unlink(p);
	(void)symlink("../../../0000:00:03.0", p);
	ok = ok && sys_gfx_subset(sys, 128, dir, err, sizeof(err)) == -1;
	if (dir >= 0)
		(void)close(dir);
	gfx_rmtree(tmp);
	ASSERT(ok, "the subset: libdrm's names, their bytes, nothing else; "
	    "a link out, another device, no node refused");
	PASS();
}

/*
 * The subset of a platform device's node, the gfx VM's slot device:
 * virtio_gpu's DRM device under the virtio-mmio platform device itself.  Its
 * uevent and subsystem link, the node's uevent and device link, the dev/char
 * link; none of a PCI device's attributes, though the fake has one.
 */
static void
test_gfx_subset_platform(void)
{
	static const char *const	want[] = {
		"dev/char/226:131",
		"devices/platform/LNRO0005:02/uevent",
		"devices/platform/LNRO0005:02/subsystem",
		"devices/platform/LNRO0005:02/drm/renderD131/uevent",
		"devices/platform/LNRO0005:02/drm/renderD131/device",
	};
	char		 tmp[] = "/tmp/gfxplat.XXXXXX", sys[64], out[64];
	char		 p[PATH_MAX], err[256];
	struct stat	 st;
	size_t		 i, count = 0;
	int		 dir, ok;
	FILE		*f;

	TEST(gfx_subset_platform);
	if (mkdtemp(tmp) == NULL)
		FAIL("mkdtemp");
	(void)snprintf(sys, sizeof(sys), "%s/sys", tmp);
	(void)snprintf(out, sizeof(out), "%s/out", tmp);
	(void)snprintf(p, sizeof(p), "mkdir -p %s/dev/char %s/bus/platform "
	    "%s/devices/platform/LNRO0005:02/drm/renderD131 && "
	    "ln -s ../../devices/platform/LNRO0005:02/drm/renderD131 "
	    "%s/dev/char/226:131 && ln -s ../../../bus/platform "
	    "%s/devices/platform/LNRO0005:02/subsystem && "
	    "ln -s ../../../LNRO0005:02 "
	    "%s/devices/platform/LNRO0005:02/drm/renderD131/device && "
	    "echo MODALIAS=acpi:LNRO0005: > "
	    "%s/devices/platform/LNRO0005:02/uevent && "
	    "echo 0x8086 > %s/devices/platform/LNRO0005:02/vendor && "
	    "echo MINOR=131 > "
	    "%s/devices/platform/LNRO0005:02/drm/renderD131/uevent",
	    sys, sys, sys, sys, sys, sys, sys, sys, sys);
	if (system(p) != 0 || mkdir(out, 0755) != 0 ||
	    (dir = open(out, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		gfx_rmtree(tmp);
		FAIL("the fake sysfs");
	}
	ok = sys_gfx_subset(sys, 131, dir, err, sizeof(err)) == 0;
	if (!ok)
		printf("(%s) ", err);
	for (i = 0; ok && i < sizeof(want) / sizeof(want[0]); i++)
		ok = fstatat(dir, want[i], &st, AT_SYMLINK_NOFOLLOW) == 0;
	ok = ok && fstatat(dir, "devices/platform/LNRO0005:02/vendor", &st,
	    AT_SYMLINK_NOFOLLOW) != 0;
	/* Those, their directories, and nothing else. */
	(void)snprintf(p, sizeof(p), "find %s | wc -l", out);
	if (ok && (f = popen(p, "r")) != NULL) {
		if (fscanf(f, "%zu", &count) != 1)
			count = 0;
		(void)pclose(f);
	}
	ok = ok && count == 13;
	(void)close(dir);
	gfx_rmtree(tmp);
	ASSERT(ok, "a platform device's node: its uevent and links, no PCI "
	    "attribute, nothing else");
	PASS();
}

/*
 * A VM's vmm-gfx's config (mon_gfx_config): its argv -G, -R, -F when it
 * has a frame channel, and -n alone, no bus; its uid for each slot 0 to
 * 31, kept below the floor and the trunk's, gid the same, and none for a
 * slot past them; its cgroup under scrotwm-gfx by the VM's name;
 * memory.max the VM's guest RAM, its own or the default, and the GPU's
 * region; pids.max GFX_PIDS_MAX; cpu.max and cpu.weight the VM's.  And
 * the VM's own argv with its socket and end pipe after -G, kept across
 * the exec, and never the frame channel's end.
 */
static void
test_gfx_config(void)
{
	struct session_config	 vm, g;
	struct mon_gfx_gpu	 gpu = { "/x/vmm-gfx", "/dev/dri/renderD128",
				    128, "/sys" };
	char			*argv[SESSION_ARGV_MAX];
	char			 buf[SESSION_ARGBUF_MAX], err[256];
	int			 keep[SESSION_KEEP_MAX], slot, i, ok = 1, n;

	TEST(gfx_config);
	default_config(&vm);
	vm.name = "vm1";
	vm.rootfs = "/";
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "venus";
	vm.cg_cpu_max = 250;
	/* Venus runs in the gfx VM: dom0's vmm-gfx for it, refused. */
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 0, err,
	    sizeof(err)) == -1 && strstr(err, "native context") != NULL,
	    "gfx config: a vmm-gfx on Venus: refused, dom0's serves native "
	    "context alone");
	vm.vm_gpu = "nctx";
	vm.cg_cpu_weight = 300;
	for (slot = 0; slot < 32 && ok; slot++) {
		if (mon_gfx_config(&g, &vm, slot, &gpu, 7, 0, err,
		    sizeof(err)) != 0) {
			printf("(slot %d: %s) ", slot, err);
			ok = 0;
			break;
		}
		ok = g.kind == SESSION_KIND_GFX &&
		    g.session_uid == SESSION_UID_FLOOR - 64 + (uid_t)slot &&
		    g.run_uid == g.session_uid && g.run_gid == g.session_uid &&
		    g.session_uid < NET_TRUNK_UID - 1 && g.gpu &&
		    g.argv == NULL && g.nenvp == 0 && g.bus_fd == -1;
	}
	ASSERT(ok, "gfx config: a uid for each slot, below the floor and the "
	    "trunk's, gid the same, the node's group, no bus");
	ASSERT(mon_gfx_config(&g, &vm, SESSION_GFX_UIDS, &gpu, 7, 0, err,
	    sizeof(err)) == -1 &&
	    mon_gfx_config(&g, &vm, -1, &gpu, 7, 0, err, sizeof(err)) == -1,
	    "gfx config: no uid past the slots");
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 0, err, sizeof(err)) == 0 &&
	    session_bus_argv(&g, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[0], "/x/vmm-gfx") == 0 &&
	    strcmp(argv[1], "-G") == 0 && strcmp(argv[2], "nctx") == 0 &&
	    strcmp(argv[3], "-R") == 0 && strcmp(argv[4], "7") == 0 &&
	    strcmp(argv[5], "-n") == 0 && strcmp(argv[6], "vm1") == 0 &&
	    argv[7] == NULL, "gfx config: argv -G nctx -R 7 -n vm1, no more");
	n = session_bus_fds(&g, keep);
	ASSERT(n == 1 && keep[0] == 7, "gfx config: it keeps its socket end "
	    "alone");
	/* With its frame channel's end: -F after -R, both kept. */
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 8, err, sizeof(err)) == 0 &&
	    session_bus_argv(&g, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[3], "-R") == 0 && strcmp(argv[4], "7") == 0 &&
	    strcmp(argv[5], "-F") == 0 && strcmp(argv[6], "8") == 0 &&
	    strcmp(argv[7], "-n") == 0 && strcmp(argv[8], "vm1") == 0 &&
	    argv[9] == NULL && session_bus_fds(&g, keep) == 2 &&
	    keep[0] == 7 && keep[1] == 8, "gfx config: argv -G venus -R 7 "
	    "-F 8 -n vm1, both ends kept");
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 7, err, sizeof(err)) == -1 &&
	    mon_gfx_config(&g, &vm, 3, &gpu, 7, 2, err, sizeof(err)) == -1,
	    "gfx config: -F not -R's descriptor, nor stdio");
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 0, err, sizeof(err)) == 0,
	    "gfx config: again without -F");
	ASSERT(strcmp(session_cgroup_root(g.kind),
	    "/sys/fs/cgroup/scrotwm-gfx") == 0 && strcmp(g.name, "vm1") == 0 &&
	    strcmp(session_cgroup_root(SESSION_KIND_VM),
	    "/sys/fs/cgroup/scrotwm") == 0,
	    "gfx config: its cgroup scrotwm-gfx/vm1, beside the sessions'");
	ASSERT(g.cg_mem_max == SESSION_VM_RAM_DEFAULT + VGPU_HV_SIZE &&
	    g.cg_cpu_max == 250 && g.cg_cpu_weight == 300 &&
	    g.cg_pids_max == GFX_PIDS_MAX, "gfx config: memory.max the default "
	    "RAM and the GPU's region, pids.max GFX_PIDS_MAX, the VM's cpu.max "
	    "and cpu.weight");
	vm.vm_ram = 2ULL << 30;
	ASSERT(mon_gfx_config(&g, &vm, 3, &gpu, 7, 0, err, sizeof(err)) == 0 &&
	    g.cg_mem_max == (2ULL << 30) + VGPU_HV_SIZE,
	    "gfx config: memory.max the VM's RAM and the GPU's region");

	/* What the validator refuses of a vmm-gfx, and of others. */
	{
		struct session_config	b;

		b = g;
		b.vm_gpu = "none";
		ok = session_config_validate(&b, err, sizeof(err)) == -1;
		b = g;
		b.nenvp = 1;
		b.envp[0] = "X=1";
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = g;
		b.session_uid = b.run_uid = b.run_gid = SESSION_UID_FLOOR;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = g;
		b.gfx_minor = 64;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = g;
		b.gfx_fd = 0;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = g;
		b.net = SESSION_NET_HOST;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = vm;
		b.gfx_end = 9;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		b = vm;
		b.gfx_fd = 9;
		b.gfx_end = 10;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == 0;
		b.gfx_frame = 11;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		default_config(&b);
		b.kind = SESSION_KIND_CONTAINER;
		b.gfx_fd = 9;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
		default_config(&b);
		b.kind = SESSION_KIND_CONTAINER;
		b.gfx_frame = 9;
		ok = ok && session_config_validate(&b, err, sizeof(err)) == -1;
	}
	ASSERT(ok, "gfx config: no other path, environment, uid, node, "
	    "network; no socket on a container, no end pipe alone, no frame "
	    "channel's end on a VM or a container");

	/*
	 * The VM: -R and -E after -G, both kept; the frame channel's end in
	 * its config, the compositor's, neither passed nor kept.
	 */
	vm.vm_gpu = "nctx";
	vm.gfx_fd = 9;
	vm.gfx_end = 10;
	vm.gfx_frame = 11;
	vm.bus_fd = -1;
	ASSERT(session_bus_argv(&vm, argv, buf, sizeof(buf)) == 0,
	    "gfx config: the VM's argv");
	for (i = 0, ok = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-G") == 0 && argv[i + 1] != NULL &&
		    strcmp(argv[i + 1], "nctx") == 0 && argv[i + 2] != NULL &&
		    strcmp(argv[i + 2], "-R") == 0 &&
		    strcmp(argv[i + 3], "9") == 0 &&
		    strcmp(argv[i + 4], "-E") == 0 &&
		    strcmp(argv[i + 5], "10") == 0)
			ok = 1;
	for (i = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-F") == 0 || strcmp(argv[i], "11") == 0)
			ok = 0;
	n = session_bus_fds(&vm, keep);
	ASSERT(ok && n == 2 && keep[0] == 9 && keep[1] == 10,
	    "gfx config: the VM's -G nctx -R 9 -E 10, both kept; no -F, the "
	    "frame channel's end not kept");
	PASS();
}

/* 1 when the validator refuses b for a whole GPU's fields. */
static int
vfio_refused(const struct session_config *b)
{
	char	err[256];

	return (session_config_validate(b, err, sizeof(err)) == -1 &&
	    strstr(err, "whole devices") != NULL);
}

/*
 * A whole GPU's fields: a plain VM takes the container, the group and the
 * functions, all three, each descriptor above stdio and no two one; one
 * alone, or any on a container, a vmm-gfx, a daemon or on a 3D path, or
 * two groups but the trunk's, is refused, by this rule and not another.
 * The trunk takes its NICs' groups, each a -V.  Without them a VM's argv
 * has no -C, -V or -A and keeps neither; the monitor's copies are closed
 * with the VM's files.
 */
static void
test_vfio_config(void)
{
	struct session_config	 vm, b, g;
	struct mon_gfx_gpu	 gpu = { "/x/vmm-gfx", "/dev/dri/renderD128",
				    128, "/sys" };
	char			*argv[SESSION_ARGV_MAX];
	char			 buf[SESSION_ARGBUF_MAX], err[256];
	int			 keep[SESSION_KEEP_MAX], i, k, n, p[2], ok;

	TEST(vfio_config);
	default_config(&vm);
	vm.name = "vm1";
	vm.rootfs = "/";
	vm.kind = SESSION_KIND_VM;
	vm.bus_fd = 5;
	ASSERT(session_config_validate(&vm, err, sizeof(err)) == 0, err);
	ASSERT(session_bus_argv(&vm, argv, buf, sizeof(buf)) == 0 &&
	    session_bus_fds(&vm, keep) == 1, "vfio config: a VM's argv");
	for (i = 0; argv[i] != NULL; i++)
		ASSERT(strcmp(argv[i], "-C") != 0 &&
		    strcmp(argv[i], "-V") != 0 &&
		    strcmp(argv[i], "-A") != 0,
		    "vfio config: no whole GPU, no -C, -V or -A");

	vm.vfio_container = 9;
	vm.vfio_group[0] = 10;
	vm.vfio_fns = "0000:01:00.0,0000:01:00.1";
	ASSERT(session_config_validate(&vm, err, sizeof(err)) == 0, err);
	ASSERT(session_bus_argv(&vm, argv, buf, sizeof(buf)) == 0,
	    "vfio config: the argv");
	for (i = 0, ok = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-C") == 0 && argv[i + 1] != NULL &&
		    strcmp(argv[i + 1], "9") == 0 && argv[i + 2] != NULL &&
		    strcmp(argv[i + 2], "-V") == 0 &&
		    strcmp(argv[i + 3], "10") == 0 &&
		    strcmp(argv[i + 4], "-A") == 0 &&
		    argv[i + 5] == vm.vfio_fns)
			ok = 1;
	n = session_bus_fds(&vm, keep);
	ASSERT(ok && n == 3 && keep[0] == 5 && keep[1] == 9 && keep[2] == 10,
	    "vfio config: a plain VM's -C 9 -V 10 -A <functions>, both "
	    "descriptors kept");

	b = vm;
	b.vfio_fns = NULL;
	ok = vfio_refused(&b);
	b = vm;
	b.vfio_fns = "";
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vfio_group[0] = 0;
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vfio_container = 0;
	ok = ok && vfio_refused(&b);
	ASSERT(ok, "vfio config: one of the three alone is refused");
	b = vm;
	b.vfio_group[0] = 2;
	ok = vfio_refused(&b);
	b = vm;
	b.vfio_container = 1;
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vfio_group[0] = b.vfio_container;
	ok = ok && vfio_refused(&b);
	ASSERT(ok, "vfio config: a descriptor of stdio, or the two one, is "
	    "refused");
	b = vm;
	b.kind = SESSION_KIND_CONTAINER;
	ok = vfio_refused(&b);
	b = vm;
	b.kind = SESSION_KIND_DAEMON;
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vm_gpu = "nctx";
	b.gfx_fd = 11;
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vfio_group[1] = 12;
	ok = ok && vfio_refused(&b);
	ASSERT(ok, "vfio config: a container's, a daemon's, a 3D path or two "
	    "groups: refused");

	/* The net VM's NICs: its groups, each a -V. */
	memset(&b, 0, sizeof(b));
	ASSERT(net_trunk_config(&b, "/x/swm-vmm", err, sizeof(err)) == 0,
	    err);
	b.vfio_container = 9;
	b.vfio_group[0] = 10;
	b.vfio_group[1] = 12;
	b.vfio_fns = "0000:03:00.0,0000:04:00.0";
	ASSERT(session_config_validate(&b, err, sizeof(err)) == 0, err);
	ASSERT(session_bus_argv(&b, argv, buf, sizeof(buf)) == 0,
	    "vfio config: the trunk's argv");
	for (i = 0, ok = 0; argv[i] != NULL; i++)
		if (strcmp(argv[i], "-C") == 0 && argv[i + 1] != NULL &&
		    strcmp(argv[i + 1], "9") == 0 &&
		    strcmp(argv[i + 2], "-V") == 0 &&
		    strcmp(argv[i + 3], "10") == 0 &&
		    strcmp(argv[i + 4], "-V") == 0 &&
		    strcmp(argv[i + 5], "12") == 0 &&
		    strcmp(argv[i + 6], "-A") == 0 &&
		    argv[i + 7] == b.vfio_fns)
			ok = 1;
	n = session_bus_fds(&b, keep);
	for (i = 0, k = 0; i < n; i++)
		k += keep[i] == 9 || keep[i] == 10 || keep[i] == 12;
	ASSERT(ok && k == 3, "vfio config: the trunk's -C 9 -V 10 -V 12 -A, "
	    "the three kept");
	/* Its NICs' firmware (mon_netfw.h): -i and -I, only with them. */
	g = b;
	ASSERT((g.initrd_fd = memfd_create("netfw", MFD_CLOEXEC)) > 2 &&
	    write(g.initrd_fd, "070701", 6) == 6, "firmware archive");
	(void)strlcpy(g.initrd_hash, "ab", sizeof(g.initrd_hash));
	ASSERT(session_bus_argv(&g, argv, buf, sizeof(buf)) == 0,
	    "vfio config: the trunk's argv with its firmware");
	for (i = 0, k = 0; argv[i] != NULL; i++)
		k += (strcmp(argv[i], "-i") == 0) +
		    (strcmp(argv[i], "-I") == 0 && argv[i + 1] == g.initrd_hash);
	g.vfio_container = g.vfio_group[0] = g.vfio_group[1] = 0;
	g.vfio_fns = NULL;
	ASSERT(k == 2 && session_bus_argv(&g, argv, buf, sizeof(buf)) == 0,
	    "vfio config: the trunk's firmware archive, -i and -I");
	for (i = 0, k = 0; argv[i] != NULL; i++)
		k += strcmp(argv[i], "-i") == 0;
	ASSERT(k == 0, "vfio config: no NIC, no firmware archive");
	(void)close(g.initrd_fd);
	g = b;
	g.vfio_group[1] = 10;
	ok = vfio_refused(&g);
	g = b;
	g.vfio_group[0] = 0;
	ok = ok && vfio_refused(&g);
	g = b;
	g.vfio_group[1] = 9;
	ok = ok && vfio_refused(&g);
	ASSERT(ok, "vfio config: the trunk's NICs with a group twice, a gap "
	    "or the container a group: refused");
	/* The path by its name alone: swm-vmm refuses -V with -G nctx. */
	b = vm;
	b.vm_gpu = "nctx";
	ok = vfio_refused(&b);
	b = vm;
	b.vm_gpu = "venus";
	ok = ok && vfio_refused(&b);
	b = vm;
	b.vm_gpu = "none";
	ok = ok && session_config_validate(&b, err, sizeof(err)) == 0;
	ASSERT(ok, "vfio config: -G nctx or venus without its socket: "
	    "refused; -G none taken");
	b = vm;
	b.vfio_container = b.vfio_group[0] = 0;
	b.vfio_fns = NULL;
	b.vm_gpu = "nctx";
	ASSERT(mon_gfx_config(&g, &b, 3, &gpu, 7, 0, err, sizeof(err)) == 0,
	    err);
	g.vfio_container = 9;
	g.vfio_group[0] = 10;
	g.vfio_fns = "0000:01:00.0";
	ASSERT(vfio_refused(&g), "vfio config: a vmm-gfx's: refused");

	/* The monitor's copies go with the VM's files after the launch. */
	ASSERT(pipe(p) == 0, "pipe");
	b = vm;
	b.vfio_container = p[0];
	b.vfio_group[0] = p[1];
	session_vm_files_close(&b);
	ASSERT(b.vfio_container == 0 && b.vfio_group[0] == 0 &&
	    fcntl(p[0], F_GETFD) == -1 && errno == EBADF &&
	    fcntl(p[1], F_GETFD) == -1 && errno == EBADF,
	    "vfio config: session_vm_files_close closes the container and "
	    "group");
	PASS();
}

/*
 * A vmm-gfx whose cgroup setup fails: its unwind removes the group it
 * made, under scrotwm-gfx, and never the sessions' group of the same
 * name.  The group is made first with a controller on for its children,
 * so the kernel refuses the move of a process into it (EBUSY) after the
 * limits are written.
 */
static void
test_gfx_cgroup_unwind(void)
{
	struct session_config	 vm, cfg;
	struct mon_gfx_gpu	 gpu = { "/x/vmm-gfx", "/dev/dri/renderD128",
				    128, "/sys" };
	char			 err[256], p[PATH_MAX];
	const char		*why = NULL;
	pid_t			 pid;
	int			 sv[2] = { -1, -1 };

	TEST(gfx_cgroup_unwind);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	(void)session_cleanup("gfxunwind");
	(void)session_gfx_cleanup("gfxunwind");
	default_config(&vm);
	vm.name = "gfxunwind";
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "nctx";
	vm.vm_ram = 1ULL << 30;
	(void)snprintf(p, sizeof(p), "%s/gfxunwind/cgroup.subtree_control",
	    SESSION_CGROUP_GFX_ROOT);
	if ((mkdir(SESSION_CGROUP_ROOT, 0755) != 0 && errno != EEXIST) ||
	    mkdir(SESSION_CGROUP_ROOT "/gfxunwind", 0755) != 0 ||
	    (mkdir(SESSION_CGROUP_GFX_ROOT, 0755) != 0 && errno != EEXIST) ||
	    (write_file(SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
	    "+memory", 0644), write_file(SESSION_CGROUP_GFX_ROOT
	    "/cgroup.subtree_control", "+memory", 0644)) != 0 ||
	    mkdir(SESSION_CGROUP_GFX_ROOT "/gfxunwind", 0755) != 0 ||
	    write_file(p, "+memory", 0644) != 0)
		why = "the two groups";
	else if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0 ||
	    mon_gfx_config(&cfg, &vm, 3, &gpu, sv[1], 0, err, sizeof(err)) != 0)
		why = "the config";
	else if ((pid = session_launch(&cfg)) != -1) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		why = "the launch fails";
	} else if (access(SESSION_CGROUP_GFX_ROOT "/gfxunwind", F_OK) == 0)
		why = "its group under scrotwm-gfx removed";
	else if (access(SESSION_CGROUP_ROOT "/gfxunwind", F_OK) != 0)
		why = "the sessions' group of its name left alone";
	if (sv[0] != -1)
		(void)close(sv[0]);
	if (sv[1] != -1)
		(void)close(sv[1]);
	(void)session_cleanup("gfxunwind");
	(void)session_gfx_cleanup("gfxunwind");
	if (why != NULL)
		FAIL(why);
	PASS();
}

/* gfxjail_probe beside this test, in helper.  0, or -1: not built. */
static int
gfx_probe_path(char *helper, size_t len)
{
	ssize_t	n;
	char	*s;

	if ((n = readlink("/proc/self/exe", helper, len - 1)) <= 0)
		return (-1);
	helper[n] = '\0';
	if ((s = strrchr(helper, '/')) == NULL)
		return (-1);
	*s = '\0';
	if (strlcat(helper, "/gfxjail_probe", len) >= len ||
	    access(helper, X_OK) != 0)
		return (-1);
	return (0);
}

/*
 * A vmm-gfx's fake root under tmp, for gfxjail_probe (helper) in its
 * place: a fake /dev with the render node, node, and what must stay out
 * of the root; a fake sysfs, sys; the probe's copy the slot's uid can
 * run, pub.  gpu names the three.  NULL, or what failed.
 */
static const char *
gfx_probe_root(const char *helper, const char *tmp, struct mon_gfx_gpu *gpu,
    char *node, size_t nodelen, char *sys, size_t syslen, char *pub,
    size_t publen)
{
	const char	*dfiles[] = { "dri/card0", "udmabuf",
			    "dma_heap/system" };
	char		 dev[64], p[PATH_MAX], buf[8192];
	ssize_t		 n;
	size_t		 i;
	int		 fd, in, o;

	(void)snprintf(dev, sizeof(dev), "%s/dev", tmp);
	(void)snprintf(sys, syslen, "%s/sys", tmp);
	(void)snprintf(node, nodelen, "%s/dri/renderD128", dev);
	(void)snprintf(pub, publen, "%s/gfxjail_probe", tmp);

	/* The fake /dev: the node, and what must stay out of the root. */
	(void)snprintf(p, sizeof(p), "%s/dri", dev);
	if (mkdir(dev, 0755) != 0 || mkdir(p, 0755) != 0 ||
	    (snprintf(p, sizeof(p), "%s/dma_heap", dev), mkdir(p, 0755)) != 0 ||
	    fake_gfx_sys(sys) != 0)
		return ("the fake trees");
	for (i = 0; i <= sizeof(dfiles) / sizeof(dfiles[0]); i++) {
		if (i < sizeof(dfiles) / sizeof(dfiles[0]))
			(void)snprintf(p, sizeof(p), "%s/%s", dev, dfiles[i]);
		else
			(void)strlcpy(p, node, sizeof(p));
		if ((fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0666)) < 0)
			return ("the fake /dev");
		(void)close(fd);
	}
	/* The probe, a copy the slot's uid can run. */
	if ((in = open(helper, O_RDONLY | O_CLOEXEC)) < 0)
		return ("copy the probe");
	if ((o = open(pub, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0755)) < 0) {
		(void)close(in);
		return ("copy the probe");
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(o, buf, (size_t)n) != n)
			break;
	(void)close(in);
	(void)close(o);
	gpu->daemon = pub;
	gpu->node = node;
	gpu->minor = 128;
	gpu->sys = sys;
	return (NULL);
}

/*
 * A vmm-gfx's jail from inside: SESSION_KIND_GFX launched on a fake
 * render node and a fake sysfs, its daemon gfxjail_probe, which reports
 * on -R.  Its root holds exactly /dev/dri/renderD<N> -- no card*, no
 * udmabuf, no dma_heap -- and the sysfs subset at /sys, no kernel,
 * firmware, module or metrics directory, and no /proc; each read-only,
 * the node's own mount nosuid and noexec too.
 * Its environment empty, its uid and gid the slot's, its descriptor
 * limit GFX_NOFILE, nothing open but stdio, -R and -F, its frame
 * channel's end.
 * Its cgroup, read from outside: memory.max its 1 GiB and the GPU's
 * region, memory.oom.group 1, memory.swap.max 0, pids.max GFX_PIDS_MAX;
 * and its oom_score_adj 1000.
 */
static void
test_gfx_jail(void)
{
	struct session_config	 vm, cfg;
	struct mon_gfx_gpu	 gpu;
	char			 tmp[] = "/tmp/gfxjail.XXXXXX";
	char			 helper[PATH_MAX];
	char			 sys[64], node[96], pub[96];
	char			 p[PATH_MAX], err[256];
	char			 buf[8192], want[256];
	const char		*why = NULL;
	struct pollfd		 pfd;
	size_t			 off = 0, i, lines = 0;
	ssize_t			 n;
	pid_t			 pid = -1;
	int			 sv[2] = { -1, -1 }, fp[2] = { -1, -1 };
	int			 status;
	char			*l, *nl;

	TEST(gfx_jail);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	if (gfx_probe_path(helper, sizeof(helper)) != 0)
		SKIP("gfxjail_probe not built");
	if (mkdtemp(tmp) == NULL || chmod(tmp, 0755) != 0)
		FAIL("mkdtemp");
	(void)session_gfx_cleanup("gfxjail");
	if ((why = gfx_probe_root(helper, tmp, &gpu, node, sizeof(node), sys,
	    sizeof(sys), pub, sizeof(pub))) != NULL)
		goto out;

	default_config(&vm);
	vm.name = "gfxjail";
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "nctx";
	vm.vm_ram = 1ULL << 30;
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0 ||
	    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fp) != 0 ||
	    mon_gfx_config(&cfg, &vm, 3, &gpu, sv[1], fp[1], err,
	    sizeof(err)) != 0) {
		why = "the config";
		goto out;
	}
	pid = session_launch(&cfg);
	(void)close(sv[1]);
	sv[1] = -1;
	(void)close(fp[1]);
	fp[1] = -1;
	if (pid <= 0) {
		why = "launch the probe as a vmm-gfx";
		goto out;
	}
	/* A newline first: every line, the first too, follows one. */
	buf[0] = '\n';
	off = 1;
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	while (off < sizeof(buf) - 1 && poll(&pfd, 1, 10000) == 1 &&
	    (n = read(sv[0], buf + off, sizeof(buf) - 1 - off)) > 0) {
		off += (size_t)n;
		buf[off] = '\0';
		if (strstr(buf, "\nend\n") != NULL)
			break;
	}
	buf[off] = '\0';
	if (strstr(buf, "\nend\n") == NULL) {
		why = "the probe ran in its jail and reported";
		goto out;
	}
	/* Each name of the root: the node and the subset, no more. */
	for (l = buf + 1; *l != '\0'; l = nl + 1) {
		if (strchr("dflco", l[0]) != NULL && l[1] == ' ')
			lines++;
		if ((nl = strchr(l, '\n')) == NULL)
			break;
	}
	for (i = 0; i < sizeof(gfx_subset_names) /
	    sizeof(gfx_subset_names[0]); i++) {
		(void)snprintf(want, sizeof(want), "\n%s\n",
		    gfx_subset_names[i]);
		if (strstr(buf, want) == NULL) {
			printf("\n    no %s", gfx_subset_names[i]);
			why = "the sysfs subset at /sys";
		}
	}
	if (strstr(buf, "\nd /dev\n") == NULL ||
	    strstr(buf, "\nd /dev/dri\n") == NULL ||
	    strstr(buf, "\nf /dev/dri/renderD128\n") == NULL ||
	    strstr(buf, "\nd /sys\n") == NULL)
		why = "the root: /dev/dri/renderD128 and /sys";
	if (lines != 4 + sizeof(gfx_subset_names) /
	    sizeof(gfx_subset_names[0])) {
		printf("\n    %zu names:\n%s", lines, buf);
		why = "nothing else in the root: no card, udmabuf, dma_heap, "
		    "proc, kernel, firmware, module or metrics";
	}
	(void)snprintf(want, sizeof(want), "uid %u %u gid %u %u\n",
	    (unsigned)SESSION_GFX_UID(3), (unsigned)SESSION_GFX_UID(3),
	    (unsigned)SESSION_GFX_UID(3), (unsigned)SESSION_GFX_UID(3));
	if (strstr(buf, "\nenv 0\n") == NULL)
		why = "an empty environment";
	else if (strstr(buf, want) == NULL)
		why = "the slot's uid and gid";
	else if ((snprintf(want, sizeof(want), " %u\n", GFX_NOFILE),
	    strstr(buf, "\nnofile ") == NULL ||
	    strstr(strstr(buf, "\nnofile "), want) == NULL))
		why = "its hard descriptor limit GFX_NOFILE";
	else if (strstr(buf, "\nrofs / 1\n") == NULL ||
	    strstr(buf, "\nrofs /sys 1\n") == NULL)
		why = "/ and /sys read-only";
	else if (strstr(buf, "\nrofs node 1\n") == NULL)
		why = "the render node's mount read-only, nosuid, noexec";
	else if (strstr(buf, "\nframe 1\n") == NULL)
		why = "its frame channel's end, -F, kept";
	else if (strstr(buf, "\nfds 0\n") == NULL)
		why = "nothing open but stdio, -R and -F";
	/* Its cgroup's memory and tasks, and its standing in an OOM. */
	(void)snprintf(want, sizeof(want), "%llu",
	    (unsigned long long)((1ULL << 30) + VGPU_HV_SIZE));
	if (why == NULL && (read_cgroup_file(SESSION_CGROUP_GFX_ROOT
	    "/gfxjail/memory.max", p, sizeof(p)) != 0 || strcmp(p, want) != 0))
		why = "memory.max its RAM and the GPU's region";
	else if (why == NULL && (read_cgroup_file(SESSION_CGROUP_GFX_ROOT
	    "/gfxjail/memory.oom.group", p, sizeof(p)) != 0 ||
	    strcmp(p, "1") != 0))
		why = "memory.oom.group 1: the whole group killed";
	else if (why == NULL && (read_cgroup_file(SESSION_CGROUP_GFX_ROOT
	    "/gfxjail/memory.swap.max", p, sizeof(p)) != 0 ||
	    strcmp(p, "0") != 0))
		why = "memory.swap.max 0";
	else if (why == NULL && ((snprintf(want, sizeof(want), "%u",
	    GFX_PIDS_MAX), read_cgroup_file(SESSION_CGROUP_GFX_ROOT
	    "/gfxjail/pids.max", p, sizeof(p))) != 0 || strcmp(p, want) != 0))
		why = "pids.max GFX_PIDS_MAX";
	else if (why == NULL && ((snprintf(want, sizeof(want),
	    "/proc/%d/oom_score_adj", (int)pid), read_cgroup_file(want, p,
	    sizeof(p))) != 0 || strcmp(p, "1000") != 0))
		why = "oom_score_adj 1000: a global OOM takes it first";
out:
	if (sv[0] != -1)
		(void)close(sv[0]);
	if (sv[1] != -1)
		(void)close(sv[1]);
	if (fp[0] != -1)
		(void)close(fp[0]);
	if (fp[1] != -1)
		(void)close(fp[1]);
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	(void)session_gfx_cleanup("gfxjail");
	gfx_rmtree(tmp);
	if (why != NULL)
		FAIL(why);
	PASS();
}

/*
 * The screen's vmm-gfx, the probe in its place: its uid, its import
 * channel's end kept, and CAP_SYS_NICE alone in each of its five sets
 * through the identity change and the exec, the ambient one too; nothing
 * else open.
 */
static void
test_gfx_jail_screen(void)
{
	struct session_config	 vm, cfg;
	struct mon_gfx_gpu	 gpu;
	char			 tmp[] = "/tmp/gfxjail.XXXXXX";
	char			 helper[PATH_MAX];
	char			 sys[64], node[96], pub[96];
	char			 err[256], buf[8192], want[256];
	const char		*why = NULL;
	struct pollfd		 pfd;
	size_t			 off;
	ssize_t			 n;
	pid_t			 pid = -1;
	int			 sv[2] = { -1, -1 }, fp[2] = { -1, -1 };
	int			 ip[2] = { -1, -1 }, i, status;
	unsigned long long	 nice = 1ULL << CAP_SYS_NICE;

	TEST(gfx_jail_screen);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	if (gfx_probe_path(helper, sizeof(helper)) != 0)
		SKIP("gfxjail_probe not built");
	if (mkdtemp(tmp) == NULL || chmod(tmp, 0755) != 0)
		FAIL("mkdtemp");
	(void)session_gfx_cleanup(SCREEN_GFX_NAME);
	if ((why = gfx_probe_root(helper, tmp, &gpu, node, sizeof(node), sys,
	    sizeof(sys), pub, sizeof(pub))) != NULL)
		goto out;

	default_config(&vm);
	vm.name = SCREEN_NAME;
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "nctx";
	vm.vm_ram = 512ULL << 20;
	vm.screen = 1;
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0 ||
	    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fp) != 0 ||
	    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, ip) != 0) {
		why = "the pairs";
		goto out;
	}
	vm.gfx_import = ip[1];
	if (mon_gfx_config(&cfg, &vm, 0, &gpu, sv[1], fp[1], err,
	    sizeof(err)) != 0) {
		printf("\n    %s", err);
		why = "the config";
		goto out;
	}
	pid = session_launch(&cfg);
	for (i = 0; i < 3; i++) {
		int	*e = i == 0 ? &sv[1] : i == 1 ? &fp[1] : &ip[1];

		(void)close(*e);
		*e = -1;
	}
	if (pid <= 0) {
		why = "launch the probe as the screen's vmm-gfx";
		goto out;
	}
	buf[0] = '\n';
	off = 1;
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	while (off < sizeof(buf) - 1 && poll(&pfd, 1, 10000) == 1 &&
	    (n = read(sv[0], buf + off, sizeof(buf) - 1 - off)) > 0) {
		off += (size_t)n;
		buf[off] = '\0';
		if (strstr(buf, "\nend\n") != NULL)
			break;
	}
	buf[off] = '\0';
	if (strstr(buf, "\nend\n") == NULL) {
		why = "the probe ran in its jail and reported";
		goto out;
	}
	(void)snprintf(want, sizeof(want), "uid %u %u gid %u %u\n",
	    (unsigned)SCREEN_GFX_UID, (unsigned)SCREEN_GFX_UID,
	    (unsigned)SCREEN_GFX_UID, (unsigned)SCREEN_GFX_UID);
	if (strstr(buf, want) == NULL)
		why = "the screen's vmm-gfx's uid and gid";
	else if (strstr(buf, "\nframe 1\n") == NULL ||
	    strstr(buf, "\nimport 1\n") == NULL)
		why = "its frame and import channels' ends, -F and -I, kept";
	else if ((snprintf(want, sizeof(want), "\ncaps %llx %llx %llx %llx "
	    "%llx\n", nice, nice, nice, nice, nice),
	    strstr(buf, want) == NULL)) {
		printf("\n%s", buf);
		why = "CAP_SYS_NICE alone, effective, permitted, inheritable, "
		    "ambient and bounding";
	} else if (strstr(buf, "\nfds 0\n") == NULL)
		why = "nothing open but stdio, -R, -F and -I";
out:
	for (i = 0; i < 2; i++) {
		if (sv[i] != -1)
			(void)close(sv[i]);
		if (fp[i] != -1)
			(void)close(fp[i]);
		if (ip[i] != -1)
			(void)close(ip[i]);
	}
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	(void)session_gfx_cleanup(SCREEN_GFX_NAME);
	gfx_rmtree(tmp);
	if (why != NULL)
		FAIL(why);
	PASS();
}

/* The fake VMM's word: the size of the blob it mapped. */
static int	gfx_keep_ready = -1;

/*
 * The fake VMM of gfx_cgroup_kept, on its -R end r: it reads the probe's
 * report to "end", asks for a blob, maps the memfd it gets whole and
 * closes it, as MAP_BLOB maps the size it is given, says that size, and
 * waits to be killed.
 */
static void
gfx_keep_vmm(int r)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	struct pollfd	 pfd;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	}		 c;
	struct stat	 st;
	char		 buf[8192], b;
	uint64_t	 size;
	size_t		 off = 1;
	ssize_t		 n;
	int		 fd = -1;

	buf[0] = '\n';
	pfd.fd = r;
	pfd.events = POLLIN;
	while (off < sizeof(buf) - 1 && poll(&pfd, 1, 10000) == 1 &&
	    (n = read(r, buf + off, sizeof(buf) - 1 - off)) > 0) {
		off += (size_t)n;
		buf[off] = '\0';
		if (strstr(buf, "\nend\n") != NULL)
			break;
	}
	b = 'm';
	if (write(r, &b, 1) != 1 || poll(&pfd, 1, 10000) != 1)
		_exit(1);
	memset(&msg, 0, sizeof(msg));
	iov.iov_base = &b;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = c.buf;
	msg.msg_controllen = sizeof(c.buf);
	if (recvmsg(r, &msg, MSG_CMSG_CLOEXEC) != 1 ||
	    (cm = CMSG_FIRSTHDR(&msg)) == NULL ||
	    cm->cmsg_type != SCM_RIGHTS)
		_exit(1);
	memcpy(&fd, CMSG_DATA(cm), sizeof(fd));
	if (fstat(fd, &st) != 0 || st.st_size <= 0)
		_exit(1);
	size = (uint64_t)st.st_size;
	if (mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0) == MAP_FAILED)
		_exit(1);
	(void)close(fd);
	if (write(gfx_keep_ready, &size, sizeof(size)) != sizeof(size))
		_exit(1);
	for (;;)
		(void)pause();
}

/* mon_gfx_launch's launch: vmm-gfx as the monitor's, the VMM the fake. */
static pid_t
gfx_keep_launch(struct session_config *cfg)
{
	pid_t	pid;

	if (cfg->kind == SESSION_KIND_GFX)
		return (session_launch(cfg));
	if ((pid = fork()) == 0)
		gfx_keep_vmm(cfg->gfx_fd);
	return (pid);
}

/* A gfx cgroup's memory.current, or 0 when it cannot be read. */
static unsigned long long
gfx_memory_current(const char *name)
{
	char	p[PATH_MAX], v[64];

	(void)snprintf(p, sizeof(p), "%s/%s/memory.current",
	    SESSION_CGROUP_GFX_ROOT, name);
	if (read_cgroup_file(p, v, sizeof(v)) != 0)
		return (0);
	return (strtoull(v, NULL, 10));
}

/*
 * A dead vmm-gfx's cgroup while its VMM still maps a blob of it: the
 * monitor's book launches gfxjail_probe in vmm-gfx's place, in its cgroup,
 * then a fake VMM that maps a blob of it.  vmm-gfx killed and reaped while
 * its VMM runs: its cgroup stays, and its memory.current still counts the
 * blob.  The VMM killed: its exit drops the mapping, the pages are freed,
 * and at its reap the cgroup goes.
 */
static void
test_gfx_cgroup_kept(void)
{
	struct session_config	 vm;
	struct mon_gfx		 g;
	struct mon_gfx_gpu	 gpu;
	struct pollfd		 pfd;
	char			 tmp[] = "/tmp/gfxkeep.XXXXXX";
	char			 helper[PATH_MAX], sys[64], node[96], pub[96];
	char			 dir[PATH_MAX];
	const char		*why = NULL;
	unsigned long long	 cur;
	uint64_t		 blob = 0;
	uint32_t		 alert;
	pid_t			 vpid = -1, gpid = -1;
	int			 ready[2] = { -1, -1 }, i;

	TEST(gfx_cgroup_kept);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	if (gfx_probe_path(helper, sizeof(helper)) != 0)
		SKIP("gfxjail_probe not built");
	if (mkdtemp(tmp) == NULL || chmod(tmp, 0755) != 0)
		FAIL("mkdtemp");
	(void)session_gfx_cleanup("gfxkeep");
	(void)snprintf(dir, sizeof(dir), "%s/gfxkeep", SESSION_CGROUP_GFX_ROOT);
	mon_gfx_init(&g);
	if ((why = gfx_probe_root(helper, tmp, &gpu, node, sizeof(node), sys,
	    sizeof(sys), pub, sizeof(pub))) != NULL)
		goto out;
	if (pipe2(ready, O_CLOEXEC) != 0) {
		why = "a pipe";
		goto out;
	}
	gfx_keep_ready = ready[1];
	default_config(&vm);
	vm.name = "gfxkeep";
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "nctx";
	vm.vm_ram = 1ULL << 30;
	vpid = mon_gfx_launch(&g, &vm, 3, &gpu, gfx_keep_launch, &alert);
	gpid = g.pid;
	if (vm.gfx_frame > 0)
		(void)close(vm.gfx_frame);
	pfd.fd = ready[0];
	pfd.events = POLLIN;
	if (vpid <= 0 || gpid <= 0 || alert != 0) {
		why = "the launch of vmm-gfx and its VMM";
		goto out;
	}
	if (poll(&pfd, 1, 10000) != 1 || read(ready[0], &blob, sizeof(blob)) !=
	    sizeof(blob)) {
		why = "the VMM maps a blob of vmm-gfx's";
		goto out;
	}
	if ((cur = gfx_memory_current("gfxkeep")) < blob) {
		printf("\n    memory.current %llu", cur);
		why = "the blob charged to vmm-gfx's cgroup";
		goto out;
	}

	/* vmm-gfx dies; its VMM runs on, the blob still mapped. */
	(void)kill(gpid, SIGKILL);
	(void)waitpid(gpid, NULL, 0);
	if (!mon_gfx_reaped(&g, gpid, 0)) {
		why = "vmm-gfx reaped";
		goto out;
	}
	gpid = -1;
	if (mon_gfx_cgroup_ends(&g, 1))
		(void)session_gfx_cleanup("gfxkeep");
	if (access(dir, F_OK) != 0) {
		why = "vmm-gfx's cgroup kept while its VMM runs";
		goto out;
	}
	if ((cur = gfx_memory_current("gfxkeep")) < blob) {
		printf("\n    memory.current %llu", cur);
		why = "the dead vmm-gfx's cgroup still counts the mapped blob";
		goto out;
	}

	/* The VMM dies: its exit drops the mapping; its reap, the cgroup. */
	(void)kill(vpid, SIGKILL);
	(void)waitpid(vpid, NULL, 0);
	vpid = -1;
	for (i = 0; i < 200 && (cur = gfx_memory_current("gfxkeep")) >=
	    blob / 2; i++)
		(void)usleep(10000);
	if (cur >= blob / 2) {
		printf("\n    memory.current %llu", cur);
		why = "the VMM's exit frees the blob";
		goto out;
	}
	if (!mon_gfx_cgroup_ends(&g, 0) ||
	    session_gfx_cleanup("gfxkeep") != 0 || access(dir, F_OK) == 0)
		why = "vmm-gfx's cgroup removed at its VMM's reap";
out:
	if (gpid > 0) {
		(void)kill(gpid, SIGKILL);
		(void)waitpid(gpid, NULL, 0);
	}
	if (vpid > 0) {
		(void)kill(vpid, SIGKILL);
		(void)waitpid(vpid, NULL, 0);
	}
	if (ready[0] != -1)
		(void)close(ready[0]);
	if (ready[1] != -1)
		(void)close(ready[1]);
	gfx_keep_ready = -1;
	mon_gfx_kill(&g);
	(void)session_gfx_cleanup("gfxkeep");
	gfx_rmtree(tmp);
	if (why != NULL)
		FAIL(why);
	PASS();
}

/*
 * A VMM's jail from inside: a VM-kind session whose daemon is vmjail_probe,
 * with a share, /dev/kvm and a session uid, reports what an escaped guest
 * would find -- the root holds only proc, /proc only itself, no host file by
 * name, the share's ".."  stays at the share's root, nothing open but what
 * its options name -- and its namespaces, which must not be ours.  Each fails
 * on a launcher that leaves the VMM in the host's mount namespace.  Its
 * memory lock limit the launcher's own, and with a whole GPU its RAM.
 */
/*
 * A probe's report on the bus, until "end" or ten seconds, a newline
 * first so every line follows one: 1 when it ended.
 */
static int
jail_report(int bus, char *buf, size_t len)
{
	struct pollfd	pfd;
	size_t		off = 1;
	ssize_t		n;

	buf[0] = '\n';
	buf[1] = '\0';
	pfd.fd = bus;
	pfd.events = POLLIN;
	while (strstr(buf, "\nend\n") == NULL && off < len - 1 &&
	    poll(&pfd, 1, 10000) == 1 &&
	    (n = read(bus, buf + off, len - 1 - off)) > 0) {
		off += (size_t)n;
		buf[off] = '\0';
	}
	return (strstr(buf, "\nend\n") != NULL);
}

static void
test_vm_jail(void)
{
	struct session_config	 cfg;
	struct rlimit		 rl;
	char			 helper[PATH_MAX], pub[64], sdir[64], buf[4096];
	char			 line[256], errbuf[256], mine[128], key[64];
	const char		*why = NULL;
	char			*p, *nl;
	unsigned long long	 mlc = 0, mlm = 0;
	ssize_t			 n;
	pid_t			 pid = -1;
	int			 bus = -1, status, oks = 0, bads = 0, nss = 0;
	int			 end = 0, in = -1, o = -1;

	TEST(vm_jail);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		SKIP("no /dev/kvm");
	n = readlink("/proc/self/exe", helper, sizeof(helper) - 1);
	ASSERT(n > 0, "readlink self");
	helper[n] = '\0';
	*strrchr(helper, '/') = '\0';
	ASSERT(strlcat(helper, "/vmjail_probe", sizeof(helper)) <
	    sizeof(helper), "probe path");
	if (access(helper, X_OK) != 0)
		SKIP("vmjail_probe not built");

	/*
	 * World-traversable copies: the session uid execs and shares them.
	 * From here every way out goes through out:, which takes them back.
	 */
	(void)snprintf(pub, sizeof(pub), "/tmp/vmjail-probe.%d", (int)getpid());
	(void)snprintf(sdir, sizeof(sdir), "/tmp/vmjail-share.%d",
	    (int)getpid());
	(void)session_cleanup("vmjail");
	default_config(&cfg);
	if ((in = open(helper, O_RDONLY)) == -1 ||
	    (o = open(pub, O_WRONLY | O_CREAT | O_TRUNC, 0755)) == -1) {
		why = "copy the probe";
		goto out;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(o, buf, (size_t)n) != n) {
			why = "copy the probe";
			goto out;
		}
	/* Closed before the exec: a file open for writing is ETXTBSY. */
	(void)close(in);
	(void)close(o);
	in = o = -1;
	if (mkdir(sdir, 0770) != 0 || chown(sdir, 0, 500555) != 0 ||
	    chmod(sdir, 02770) != 0) {
		why = "the share dir, root's, setgid";
		goto out;
	}

	cfg.name = "vmjail";
	cfg.rootfs = "/";
	cfg.daemon_path = pub;
	cfg.kind = SESSION_KIND_VM;
	cfg.net = SESSION_NET_NONE;
	cfg.run_uid = cfg.run_gid = cfg.session_uid = 500777;
	cfg.share = 1;
	cfg.share_dir = sdir;
	cfg.share_gid = 500555;		/* a bare number, no real group */
	if (session_share_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		why = errbuf;
		goto out;
	}
	if ((cfg.kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC)) < 3) {
		why = "open /dev/kvm";
		goto out;
	}
	pid = session_launch(&cfg);		/* cfg.bus_fd: our end */
	if (pid <= 0) {
		why = "launch the probe as a VM";
		goto out;
	}

	bus = cfg.bus_fd;
	end = jail_report(bus, buf, sizeof(buf));
	for (p = buf; (nl = strchr(p, '\n')) != NULL; p = nl + 1) {
		*nl = '\0';
		if (strncmp(p, "ok ", 3) == 0)
			oks++;
		else if (strncmp(p, "bad ", 4) == 0) {
			bads++;
			printf("\n    probe: %s", p);
		} else if (sscanf(p, "ns %63s %127s", key, line) == 2) {
			(void)snprintf(errbuf, sizeof(errbuf),
			    "/proc/self/ns/%s", key);
			n = readlink(errbuf, mine, sizeof(mine) - 1);
			mine[n > 0 ? n : 0] = '\0';
			if (strcmp(line, mine) != 0)
				nss++;
			else
				printf("\n    probe: %s namespace is ours",
				    key);
		} else
			(void)sscanf(p, "memlock %llu %llu", &mlc, &mlm);
	}
	if (!end)
		why = "the probe ran in its jail and reported";
	else if (bads != 0 || oks != 8)
		why = "the jail holds from inside";
	else if (nss != 4)
		why = "mnt, ipc, uts and cgroup namespaces its own";
	else if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0 ||
	    mlc != (unsigned long long)rl.rlim_cur ||
	    mlm != (unsigned long long)rl.rlim_max)
		why = "no whole GPU: RLIMIT_MEMLOCK the launcher's own";
	else if (read_cgroup_file(SESSION_CGROUP_ROOT
	    "/vmjail/memory.swap.max", line, sizeof(line)) != 0 ||
	    strcmp(line, "max") != 0)
		why = "no card: memory.swap.max the kernel's default";

	/*
	 * A whole GPU: RLIMIT_MEMLOCK its RAM, soft and hard, set while
	 * root, before the identity change -- the probe's uid could not
	 * raise its hard limit -- and the container and group kept,
	 * nothing else.  Stand-ins for both: the probe asks nothing of
	 * them.
	 */
	if (why == NULL) {
		(void)close(bus);
		bus = -1;
		(void)waitpid(pid, &status, 0);
		pid = -1;
		(void)session_cleanup("vmjail");
		cfg.vm_ram = 1ULL << 30;
		cfg.vfio_container = open("/dev/null", O_RDWR | O_CLOEXEC);
		cfg.vfio_group[0] = open("/dev/null", O_RDWR | O_CLOEXEC);
		cfg.vfio_fns = "0000:01:00.0";
		mlc = mlm = 0;
		if (cfg.vfio_container < 3 || cfg.vfio_group[0] < 3 ||
		    (pid = session_launch(&cfg)) <= 0)
			why = "launch the probe as a VM with a whole GPU";
		else if (!jail_report(bus = cfg.bus_fd, buf, sizeof(buf)) ||
		    strstr(buf, "\nbad ") != NULL ||
		    strstr(buf, "\nok -C and -V held\n") == NULL ||
		    (p = strstr(buf, "\nmemlock ")) == NULL ||
		    sscanf(p, "\nmemlock %llu %llu", &mlc, &mlm) != 2)
			why = "a whole GPU: the jail holds from inside";
		else if (mlc != 1ULL << 30 || mlm != 1ULL << 30)
			why = "a whole GPU: RLIMIT_MEMLOCK its RAM, soft and "
			    "hard";
		else if (read_cgroup_file(SESSION_CGROUP_ROOT
		    "/vmjail/memory.swap.max", line, sizeof(line)) != 0 ||
		    strcmp(line, "0") != 0)
			why = "a whole GPU: memory.swap.max 0, its RAM pinned";
		if (cfg.vfio_container > 0)
			(void)close(cfg.vfio_container);
		if (cfg.vfio_group[0] > 0)
			(void)close(cfg.vfio_group[0]);
		cfg.vfio_container = cfg.vfio_group[0] = 0;
		cfg.vfio_fns = NULL;
		cfg.vm_ram = 0;
	}

	/* A VM in the host's netns: the launcher refuses it, by its code. */
	if (why == NULL) {
		(void)close(bus);
		bus = -1;
		(void)waitpid(pid, &status, 0);
		(void)session_cleanup("vmjail");
		cfg.net = SESSION_NET_HOST;
		cfg.bus_fd = -1;
		if ((pid = session_launch(&cfg)) <= 0 ||
		    waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
		    WEXITSTATUS(status) != SESSION_EXIT_NET)
			why = "net=host: the launcher refuses a VM, "
			    "with its code";
		pid = -1;
		bus = cfg.bus_fd;
	}
out:
	if (in != -1)
		(void)close(in);
	if (o != -1)
		(void)close(o);
	if (bus != -1)
		(void)close(bus);
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	if (cfg.kvm_fd > 0)
		(void)close(cfg.kvm_fd);
	if (cfg.share_fd > 0)
		(void)close(cfg.share_fd);
	(void)session_cleanup("vmjail");
	(void)unlink(pub);
	(void)rmdir(sdir);
	if (why != NULL)
		FAIL(why);
	PASS();
}

/*
 * The VM kind's death containment, portably: no KVM needed — any
 * bus-mode binary is a fake VMM, and ignore_term is already in the
 * tree.  Launch kind=VM from a sacrificial launcher child, then
 * SIGKILL the launcher: the VMM's own PR_SET_PDEATHSIG (armed in
 * child_exec for this kind) must drain the cgroup with no destroy or
 * cleanup call.  Before the kill, the cgroup holds exactly ONE pid —
 * the daemon path's relay+reaper+app would be three, so this line
 * also dies if the child_setup VM branch is deleted.
 */
static void
test_vm_pdeathsig(void)
{
	struct session_config	 cfg;
	char			 helper[PATH_MAX];
	char			 pubhelper[64];
	char			 buf[256];
	ssize_t			 n;
	pid_t			 launcher, target;
	int			 i, empty, npids, status;
	int			 sv[2];

	TEST(vm_pdeathsig);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (!have_cgroup_v2())
		SKIP("no cgroup v2");

	n = readlink("/proc/self/exe", helper, sizeof(helper) - 1);
	ASSERT(n > 0, "readlink self");
	helper[n] = '\0';
	*strrchr(helper, '/') = '\0';
	ASSERT(strlcat(helper, "/ignore_term", sizeof(helper)) <
	    sizeof(helper), "helper path");
	if (access(helper, X_OK) != 0)
		SKIP("ignore_term not built");

	/*
	 * The VM child is capless before execve; a helper under a
	 * 0700 home is EACCES to capless root and the whole test
	 * rides a corpse.  Copy it somewhere world-traversable.
	 */
	(void)snprintf(pubhelper, sizeof(pubhelper),
	    "/tmp/vmpd-helper.%d", (int)getpid());
	{
		char	cbuf[4096];
		int	in, out;

		in = open(helper, O_RDONLY);
		ASSERT(in >= 0, "open helper");
		out = open(pubhelper, O_WRONLY | O_CREAT | O_TRUNC, 0755);
		ASSERT(out >= 0, "create public helper");
		for (;;) {
			n = read(in, cbuf, sizeof(cbuf));
			if (n <= 0)
				break;
			ASSERT(write(out, cbuf, (size_t)n) == n,
			    "copy helper");
		}
		(void)close(in);
		(void)close(out);
	}

	(void)session_cleanup("vmpd");

	/*
	 * The launcher must be a sacrificial child — killing the
	 * parent of the VM is the whole test.  It reports the
	 * session pid back over a socketpair.
	 */
	ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	launcher = fork();
	ASSERT(launcher >= 0, "fork launcher");
	if (launcher == 0) {
		pid_t	pid;

		(void)close(sv[0]);
		default_config(&cfg);
		cfg.name = "vmpd";
		cfg.rootfs = "/";
		cfg.daemon_path = pubhelper;
		cfg.net = SESSION_NET_NONE;	/* a VM never has the host's */
		cfg.kind = SESSION_KIND_VM;
		pid = session_launch(&cfg);
		if (pid <= 0)
			_exit(1);
		if (write(sv[1], &pid, sizeof(pid)) != sizeof(pid))
			_exit(1);
		/* Hold the parenthood until the test kills us. */
		for (;;)
			(void)pause();
	}
	(void)close(sv[1]);
	target = -1;
	n = read(sv[0], &target, sizeof(target));
	(void)close(sv[0]);
	if (n != sizeof(target) || target <= 0) {
		/* Never leave the pause()ing launcher behind. */
		(void)kill(launcher, SIGKILL);
		(void)waitpid(launcher, NULL, 0);
	}
	ASSERT(n == sizeof(target), "launcher reported the session pid");
	ASSERT(target > 0, "session pid sane");

	/* Exactly one pid: the VM kind has no relay/reaper tree. */
	npids = 0;
	for (i = 0; i < 300 && npids != 1; i++) {
		if (read_cgroup_file(
		    SESSION_CGROUP_ROOT "/vmpd/cgroup.procs",
		    buf, sizeof(buf)) == 0 && buf[0] != '\0') {
			const char	*p;

			npids = 1;
			for (p = buf; *p != '\0'; p++)
				if (*p == '\n' && p[1] != '\0')
					npids++;
		}
		(void)poll(NULL, 0, 10);
	}
	if (npids != 1) {
		/* Never leave the pause()ing launcher behind. */
		(void)kill(launcher, SIGKILL);
		(void)waitpid(launcher, NULL, 0);
		(void)unlink(pubhelper);
	}
	ASSERT(npids == 1, "vm session is one pid, no reaper tree");

	/*
	 * The pid must be the EXEC'D helper, not a child that died
	 * on the way to execve: every assert below rides a corpse
	 * otherwise, and a corpse latches npids==1 too.  This is
	 * what kills the branch- and prctl-deletion mutants.
	 */
	{
		char	comm[64];
		int	ok = 0;

		(void)snprintf(comm, sizeof(comm),
		    "/proc/%d/comm", (int)target);
		for (i = 0; i < 300 && !ok; i++) {
			/* comm is the exec'd basename: our copy's. */
			if (read_cgroup_file(comm, buf, sizeof(buf)) == 0 &&
			    strncmp(buf, "vmpd-helper", 11) == 0)
				ok = 1;
			else
				(void)poll(NULL, 0, 10);
		}
		if (!ok) {
			(void)kill(launcher, SIGKILL);
			(void)waitpid(launcher, NULL, 0);
			(void)unlink(pubhelper);
		}
		ASSERT(ok, "the fake VMM actually exec'd (comm)");
	}

	/* The crash: the launcher dies, pdeathsig must cascade. */
	ASSERT(kill(launcher, SIGKILL) == 0, "kill launcher");
	for (;;) {
		if (waitpid(launcher, &status, 0) == launcher)
			break;
		if (errno != EINTR)
			break;
	}

	empty = 0;
	for (i = 0; i < 300; i++) {
		if (read_cgroup_file(
		    SESSION_CGROUP_ROOT "/vmpd/cgroup.procs",
		    buf, sizeof(buf)) == 0 && buf[0] == '\0') {
			empty = 1;
			break;
		}
		(void)poll(NULL, 0, 10);
	}
	if (!empty)
		(void)unlink(pubhelper);
	ASSERT(empty, "VM dies with its launcher (pdeathsig)");

	(void)unlink(pubhelper);
	ASSERT(session_cleanup("vmpd") == 0, "cleanup after cascade");
	PASS();
}


/* --- a container on the switch ---------------------------------------- */

/*
 * A container's nat, or switch, is valid, its uid no index; a mount of the
 * compositor's on /etc/resolv.conf, the /etc above it, /run or anything
 * under /run is refused for it, each named -- not for a container with no
 * network, nor /etc below or a name that only begins as /run.
 */
static void
test_validate_ct_resolver(void)
{
	static const char	*bad[] = { "/etc/resolv.conf", "/etc", "/run",
		"/run/systemd" };
	struct session_config	 cfg;
	char			 errbuf[256], want[64];
	size_t			 i;
	int			 ok = 1;

	TEST(validate_ct_resolver);
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.mounts[0].src = "/var/tmp";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	cfg.nmounts = 1;
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		cfg.mounts[0].dst = bad[i];
		(void)snprintf(want, sizeof(want), "no mount on %s", bad[i]);
		cfg.net = SESSION_NET_NAT;
		errbuf[0] = '\0';
		ok = ok && session_config_validate(&cfg, errbuf,
		    sizeof(errbuf)) == -1 && strstr(errbuf, want) != NULL;
		cfg.net = SESSION_NET_SWITCH;
		errbuf[0] = '\0';
		ok = ok && session_config_validate(&cfg, errbuf,
		    sizeof(errbuf)) == -1 && strstr(errbuf, want) != NULL;
	}
	ASSERT(ok, "a nat or switch container: a mount on /etc/resolv.conf, "
	    "/etc, /run, /run/systemd refused, each named");
	cfg.net = SESSION_NET_NAT;
	cfg.mounts[0].dst = "/etc/ssl";
	ok = session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0;
	cfg.mounts[0].dst = "/runner";
	ok = ok && session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0;
	ASSERT(ok, "a nat container: /etc/ssl and /runner stand");
	cfg.net = SESSION_NET_NONE;
	cfg.mounts[0].dst = "/etc/resolv.conf";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "a container with no net: its resolver bind stands");
	PASS();
}

/*
 * A tap named name left persistent, no fd attached (on), or taken back and
 * gone (off).  Only such a one tells IFF_TUN_EXCL: a second open of a name
 * still attached is EBUSY without the flag too.  0, or -1.
 */
static int
tap_persist(const char *name, int on)
{
	struct ifreq	ifr;
	int		fd, rv;

	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	rv = ioctl(fd, TUNSETIFF, &ifr) == 0 &&
	    ioctl(fd, TUNSETPERSIST, on) == 0 ? 0 : -1;
	(void)close(fd);
	return (rv);
}

/* A link's flags, MAC and IPv4 address in this netns: 0, or -1. */
static int
ct_link(const char *name, short *flags, uint8_t mac[6], int *addr)
{
	struct ifreq	ifr;
	int		s, rv = -1;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
		*flags = ifr.ifr_flags;
		if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0) {
			memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
			*addr = ioctl(s, SIOCGIFADDR, &ifr) == 0;
			rv = 0;
		}
	}
	(void)close(s);
	return (rv);
}

/*
 * The monitor's half: a tap, swmc<tag>, its flags exactly IFF_TAP |
 * IFF_NO_PI, the plan's MAC, down, no address; one left persistent
 * is refused (IFF_TUN_EXCL), never attached to.
 */
static void
test_ct_port_made(void)
{
	struct session_config	cfg, cfg2;
	struct ifreq		ifr;
	char			errbuf[256];
	uint8_t			mac[6];
	static const uint8_t	want[6] = { 0x02, 0x00, 100, 64, 0, 14 };
	short			flags = 0;
	int			addr = 1;

	TEST(ct_port_made);
	if (geteuid() != 0)
		SKIP("ct port: not root");
	default_config(&cfg);
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.net = SESSION_NET_SWITCH;
	cfg.net_tag = 3;
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.net_port > 0 && cfg.net_fd == 0, errbuf);
	memset(&ifr, 0, sizeof(ifr));
	ASSERT(ioctl(cfg.net_port, TUNGETIFF, &ifr) == 0 &&
	    ifr.ifr_flags == (IFF_TAP | IFF_NO_PI) &&
	    strcmp(ifr.ifr_name, "swmc3") == 0 &&
	    (fcntl(cfg.net_port, F_GETFL) & O_NONBLOCK) != 0 &&
	    (fcntl(cfg.net_port, F_GETFD) & FD_CLOEXEC) != 0,
	    "ct port: swmc3, IFF_TAP | IFF_NO_PI, non-blocking, cloexec");
	ASSERT(ct_link("swmc3", &flags, mac, &addr) == 0 &&
	    memcmp(mac, want, 6) == 0 && (flags & IFF_UP) == 0 && !addr,
	    "ct port: the plan's MAC, down, no address");
	default_config(&cfg2);
	cfg2.kind = SESSION_KIND_CONTAINER;
	cfg2.net = SESSION_NET_SWITCH;
	cfg2.net_tag = 3;
	(void)close(cfg.net_port);
	ASSERT(if_nametoindex("swmc3") == 0,
	    "ct port: its last fd closed, the tap is gone");
	errbuf[0] = '\0';
	ASSERT(tap_persist("swmc3", 1) == 0 &&
	    session_net_open(&cfg2, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "busy") != NULL && cfg2.net_port == 0,
	    "ct port: a swmc3 left persistent: refused, never attached to");
	ASSERT(tap_persist("swmc3", 0) == 0 && if_nametoindex("swmc3") == 0,
	    "ct port: the one left taken back, gone");
	/* A byol container's nat: a tap of its veth's name refused, kept. */
	default_config(&cfg2);
	cfg2.kind = SESSION_KIND_CONTAINER;
	cfg2.net = SESSION_NET_NAT;
	errbuf[0] = '\0';
	ASSERT(tap_persist("swmt500000", 1) == 0 &&
	    session_net_open(&cfg2, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "cannot bring up veth") != NULL &&
	    if_nametoindex("swmt500000") != 0,
	    "ct port: a tap of a nat container's veth name: refused, kept");
	ASSERT(tap_persist("swmt500000", 0) == 0 &&
	    if_nametoindex("swmt500000") == 0,
	    "ct port: that tap taken back, gone");
	PASS();
}

/* One line of the container's report that starts with key, into v. */
static int
ct_said(const char *out, const char *key, char *v, size_t len)
{
	FILE	*fp;
	char	 line[512];
	size_t	 kl = strlen(key);
	int	 rv = -1;

	if ((fp = fopen(out, "r")) == NULL)
		return (-1);
	while (rv == -1 && fgets(line, sizeof(line), fp) != NULL)
		if (strncmp(line, key, kl) == 0) {
			line[strcspn(line, "\n")] = '\0';
			(void)strlcpy(v, line + kl, len);
			rv = 0;
		}
	(void)fclose(fp);
	return (rv);
}

/*
 * A container's own dir under /var/tmp, uid's and 0700, and its script
 * there, root's: "d=/tmp/w" (the dir as the container sees it, ct_cfg),
 * then body.  The script's host path into script.  0, or -1.
 */
static int
ct_dir(char *d, size_t dlen, char *script, size_t slen, uid_t uid,
    const char *body)
{
	int	fd, rv;

	(void)strlcpy(d, "/var/tmp/scrotwm-ct.XXXXXX", dlen);
	if (mkdtemp(d) == NULL || chown(d, uid, uid) != 0 ||
	    chmod(d, 0700) != 0)
		return (-1);
	(void)snprintf(script, slen, "%s/s.sh", d);
	if ((fd = open(script, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0755)) == -1)
		return (-1);
	rv = dprintf(fd, "#!/bin/sh\nd=/tmp/w\n%s", body) > 0 ? 0 : -1;
	if (close(fd) != 0)
		rv = -1;
	return (rv);
}

/* The dir, its script, its report and its cue gone. */
static void
ct_dir_rm(const char *d)
{
	static const char	*f[] = { "s.sh", "out", "o.tmp", "go" };
	char			 p[SESSION_PATH_MAX];
	size_t			 i;

	for (i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", d, f[i]);
		(void)unlink(p);
	}
	(void)rmdir(d);
}

/*
 * A container on the switch, as tag's port, running script (a path in it),
 * the host dir d at /tmp/w: the launcher's tmpfs, where a nat container's
 * mount may go (not /run, nor a dir the tree has not).
 */
static void
ct_cfg(struct session_config *cfg, const char *name, uint32_t tag,
    const char *d, const char *script, const char **argv)
{
	default_config(cfg);
	cfg->name = name;
	cfg->rootfs = "/";
	cfg->kind = SESSION_KIND_CONTAINER;
	cfg->daemon_path = script;
	cfg->net = SESSION_NET_SWITCH;
	cfg->net_tag = tag;
	argv[0] = script;
	argv[1] = NULL;
	cfg->argv = argv;
	cfg->mounts[0].src = d;
	cfg->mounts[0].dst = "/tmp/w";
	cfg->mounts[0].flags = SESSION_MOUNT_RW;
	cfg->nmounts = 1;
}

/* The NETLINK_ROUTE sockets of this netns, their inodes: the count. */
static int
ct_nl_inodes(unsigned long *ino, int max)
{
	FILE		*fp;
	char		 line[256];
	unsigned long	 i;
	int		 eth, n = 0;

	if ((fp = fopen("/proc/net/netlink", "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL && n < max)
		if (sscanf(line, "%*s %d %*s %*s %*s %*s %*s %*s %*s %lu",
		    &eth, &i) == 2 && eth == NETLINK_ROUTE)
			ino[n++] = i;
	(void)fclose(fp);
	return (n);
}

/*
 * pid's tun fds and NETLINK_ROUTE sockets of this netns (by inode),
 * added to *tun and *nl.  0, or -1 when its fds cannot be read.
 */
static int
ct_fds(pid_t pid, const unsigned long *ino, int nino, int *tun, int *nl)
{
	char		 dir[64], p[320], l[64];
	struct dirent	*de;
	DIR		*dp;
	unsigned long	 i;
	ssize_t		 n;
	int		 k;

	(void)snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
	if ((dp = opendir(dir)) == NULL)
		return (-1);
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if ((n = readlink(p, l, sizeof(l) - 1)) <= 0)
			continue;
		l[n] = '\0';
		if (strcmp(l, "/dev/net/tun") == 0)
			(*tun)++;
		else if (sscanf(l, "socket:[%lu]", &i) == 1)
			for (k = 0; k < nino; k++)
				if (ino[k] == i)
					(*nl)++;
	}
	(void)closedir(dp);
	return (0);
}

/*
 * Every process of the cgroup at path and those below it, its fds
 * counted (ct_fds): the processes scanned, or -1 when one could not be.
 */
static int
ct_cgroup_scan(const char *path, const unsigned long *ino, int nino,
    int *tun, int *nl)
{
	char		 p[SESSION_PATH_MAX];
	struct dirent	*de;
	DIR		*dp;
	FILE		*fp;
	int		 pid, n = 0, m;

	(void)snprintf(p, sizeof(p), "%s/cgroup.procs", path);
	if ((fp = fopen(p, "re")) == NULL)
		return (-1);
	while (n != -1 && fscanf(fp, "%d", &pid) == 1)
		n = ct_fds(pid, ino, nino, tun, nl) == 0 ? n + 1 : -1;
	(void)fclose(fp);
	if (n == -1 || (dp = opendir(path)) == NULL)
		return (-1);
	while (n != -1 && (de = readdir(dp)) != NULL) {
		if (de->d_type != DT_DIR || de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
		m = ct_cgroup_scan(p, ino, nino, tun, nl);
		n = m == -1 ? -1 : n + m;
	}
	(void)closedir(dp);
	return (n);
}

/* Wait ten seconds for a file: 1 when it is there. */
static int
ct_wait_file(const char *path)
{
	struct stat	st;
	int		i;

	for (i = 0; i < 1000; i++) {
		if (stat(path, &st) == 0)
			return (1);
		(void)poll(NULL, 0, 10);
	}
	return (0);
}

/*
 * The launcher's half, as a session's own uid: the tap moved into the
 * container's netns as eth0, the plan's address and route, IPv6 off but
 * on lo, its gateway its resolver, read-only; while it runs, no process
 * of its cgroup holds a tun fd or a NETLINK_ROUTE socket of this netns
 * (read from here; the control: this test's own, seen); and none of it
 * left in this netns after.
 */
static void
test_ct_port_launch(void)
{
	static const char	 body[] =
	    "{ echo \"addr $(grep -c '100.64.0.22' /proc/net/fib_trie)\"\n"
	    "  echo \"route $(awk '$2 == \"00000000\" { print $1, $3 }' "
	    "/proc/net/route)\"\n"
	    "  echo \"v6 $(cat /proc/sys/net/ipv6/conf/eth0/disable_ipv6) "
	    "$(cat /proc/sys/net/ipv6/conf/lo/disable_ipv6)\"\n"
	    "  echo \"ns $(head -1 /etc/resolv.conf)\"\n"
	    "  echo \"ro $(grep -c ' /etc/resolv.conf ro[, ]' "
	    "/proc/self/mountinfo)\"\n"
	    "  echo \"id $(id -u)\"; } > $d/o.tmp && mv $d/o.tmp $d/out\n"
	    "i=0; while [ ! -e $d/go ] && [ $i -lt 300 ]; do sleep 0.1; "
	    "i=$((i + 1)); done\n";
	struct session_config	 cfg;
	struct sockaddr_nl	 sa;
	struct stat		 st;
	const char		*argv[2];
	char			 d[64], script[SESSION_PATH_MAX];
	char			 out[SESSION_PATH_MAX], go[SESSION_PATH_MAX];
	char			 errbuf[256], v[256], want[32];
	unsigned long		 ino[64];
	unsigned		 e0;
	pid_t			 pid;
	int			 status, fd, ctl, ok, ready, nino, scanned;
	int			 tun = 0, nl = 0, ctun = 0, cnl = 0;

	TEST(ct_port_launch);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	e0 = if_nametoindex("eth0");
	if (ct_dir(d, sizeof(d), script, sizeof(script), SESSION_UID_FLOOR,
	    body) != 0)
		FAIL("ct launch: its dir and script");
	(void)snprintf(out, sizeof(out), "%s/out", d);
	(void)snprintf(go, sizeof(go), "%s/go", d);
	(void)session_cleanup("cttest");
	ct_cfg(&cfg, "cttest", 5, d, "/tmp/w/s.sh", argv);
	cfg.run_uid = cfg.run_gid = SESSION_UID_FLOOR;
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0, errbuf);
	fd = cfg.net_port;
	/* The control: a NETLINK_ROUTE socket of this test's, bound. */
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	ctl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (ctl != -1 && bind(ctl, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		(void)close(ctl);
		ctl = -1;
	}
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "ct launch: the launch");
	ready = ct_wait_file(out);
	nino = ct_nl_inodes(ino, 64);
	(void)ct_fds(getpid(), ino, nino, &ctun, &cnl);
	scanned = ct_cgroup_scan(SESSION_CGROUP_ROOT "/cttest", ino, nino,
	    &tun, &nl);
	(void)close(open(go, O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
	status = session_wait(pid);
	(void)session_cleanup("cttest");
	(void)close(fd);
	if (ctl != -1)
		(void)close(ctl);
	ASSERT(ready && WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "ct launch: the container reported and exited 0");
	ASSERT(ctl != -1 && ctun >= 1 && cnl >= 1 && scanned >= 2 &&
	    tun == 0 && nl == 0,
	    "ct launch: no process of its cgroup holds a tun fd or a "
	    "NETLINK_ROUTE socket of this netns (this test's own seen)");
	ok = ct_said(out, "addr ", v, sizeof(v)) == 0 && atoi(v) > 0;
	ASSERT(ok, "ct launch: eth0 holds the plan's address, 100.64.0.22");
	ok = ct_said(out, "route ", v, sizeof(v)) == 0 &&
	    strcmp(v, "eth0 15004064") == 0;
	ASSERT(ok, "ct launch: the default route via 100.64.0.21, on eth0");
	ok = ct_said(out, "v6 ", v, sizeof(v)) == 0 && strcmp(v, "1 0") == 0;
	ASSERT(ok, "ct launch: IPv6 off on eth0, on on lo");
	ok = ct_said(out, "ns ", v, sizeof(v)) == 0 &&
	    strcmp(v, "nameserver 100.64.0.21") == 0;
	ASSERT(ok, "ct launch: its resolver its gateway");
	/* A regular resolv.conf is bound over; a link's file is in /run. */
	ok = lstat("/etc/resolv.conf", &st) == 0 && (!S_ISREG(st.st_mode) ||
	    (ct_said(out, "ro ", v, sizeof(v)) == 0 && strcmp(v, "1") == 0));
	ASSERT(ok, "ct launch: its resolv.conf bound read-only");
	(void)snprintf(want, sizeof(want), "%u", (unsigned)SESSION_UID_FLOOR);
	ok = ct_said(out, "id ", v, sizeof(v)) == 0 && strcmp(v, want) == 0;
	ASSERT(ok, "ct launch: it runs as the session's uid");
	ASSERT(if_nametoindex("swmc5") == 0 && if_nametoindex("eth0") == e0,
	    "ct launch: no swmc5 left in this netns, and eth0 as it was");
	ct_dir_rm(d);
	PASS();
}

/*
 * A byol container's nat: the monitor's veth, swmt<uid> with its
 * /30's gateway and swmv<uid> down; the launcher moves the peer in as
 * eth0, the plan's address and route; its netns its own, so the box's
 * loopback listener is not in it; its resolver its gateway; its delete,
 * the monitor's, takes both ends.
 */
static void
test_ct_nat_launch(void)
{
	static const char	 body[] =
	    "{ echo \"addr $(grep -c \"$A\" /proc/net/fib_trie)\"\n"
	    "  echo \"route $(awk '$2 == \"00000000\" { print $1 }' "
	    "/proc/net/route)\"\n"
	    "  echo \"ns $(head -1 /etc/resolv.conf)\"\n"
	    "  echo \"net $(readlink /proc/self/ns/net)\"\n"
	    "  echo \"lo $(grep -ci ':$P 00000000:0000 0A' /proc/net/tcp)\"\n"
	    "  echo \"id $(id -u)\"; } > $d/o.tmp && mv $d/o.tmp $d/out\n";
	struct session_config	 cfg;
	struct sockaddr_in	 sin;
	struct net_tap		 nt;
	socklen_t		 slen = sizeof(sin);
	const char		*argv[2];
	char			 d[64], full[1024], peer[IFNAMSIZ];
	char			 script[SESSION_PATH_MAX];
	char			 out[SESSION_PATH_MAX];
	char			 errbuf[256], v[256], want[64], ns[64];
	ssize_t			 n;
	pid_t			 pid;
	int			 status, ok, l, seen;

	TEST(ct_nat_launch);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	(void)net_tap_plan(SESSION_UID_FLOOR, &nt);
	(void)net_veth_peer(&nt, peer, sizeof(peer));
	/* A listener on the box's loopback, which the container must miss. */
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    bind(l, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(l, 1) != 0 ||
	    getsockname(l, (struct sockaddr *)&sin, &slen) != 0)
		FAIL("ct nat: the box's loopback listener");
	(void)snprintf(full, sizeof(full), "A=%u.%u.%u.%u\nP=%04X\n%s",
	    nt.guest_addr >> 24, nt.guest_addr >> 16 & 255,
	    nt.guest_addr >> 8 & 255, nt.guest_addr & 255,
	    (unsigned)ntohs(sin.sin_port), body);
	if (ct_dir(d, sizeof(d), script, sizeof(script), SESSION_UID_FLOOR,
	    full) != 0)
		FAIL("ct nat: its dir and script");
	(void)snprintf(out, sizeof(out), "%s/out", d);
	(void)session_cleanup("ctnat");
	ct_cfg(&cfg, "ctnat", 0, d, "/tmp/w/s.sh", argv);
	cfg.net = SESSION_NET_NAT;
	cfg.net_tag = 0;
	cfg.net_gw_dns = 1;
	cfg.run_uid = cfg.run_gid = SESSION_UID_FLOOR;
	ASSERT(session_net_open(&cfg, errbuf, sizeof(errbuf)) == 0 &&
	    cfg.net_fd == 0 && cfg.net_port == 0, errbuf);
	ASSERT(if_nametoindex(nt.ifname) != 0 && if_nametoindex(peer) != 0,
	    "ct nat: the veth made, its host end and its peer");
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "ct nat: the launch");
	status = session_wait(pid);
	(void)session_cleanup("ctnat");
	(void)snprintf(full, sizeof(full), "grep -qi ':%04X 00000000:0000 "
	    "0A' /proc/net/tcp", (unsigned)ntohs(sin.sin_port));
	seen = system(full) == 0;
	(void)close(l);
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "ct nat: the container reported and exited 0");
	ASSERT(if_nametoindex(peer) == 0,
	    "ct nat: its peer moved out of this netns");
	ok = ct_said(out, "addr ", v, sizeof(v)) == 0 && atoi(v) > 0;
	ASSERT(ok, "ct nat: eth0 holds the plan's address");
	ok = ct_said(out, "route ", v, sizeof(v)) == 0 &&
	    strcmp(v, "eth0") == 0;
	ASSERT(ok, "ct nat: the default route on eth0");
	(void)snprintf(want, sizeof(want), "nameserver %u.%u.%u.%u",
	    nt.host_addr >> 24, nt.host_addr >> 16 & 255,
	    nt.host_addr >> 8 & 255, nt.host_addr & 255);
	ok = ct_said(out, "ns ", v, sizeof(v)) == 0 && strcmp(v, want) == 0;
	ASSERT(ok, "ct nat: its resolver its gateway");
	n = readlink("/proc/self/ns/net", ns, sizeof(ns) - 1);
	ns[n > 0 ? n : 0] = '\0';
	ok = n > 0 && ct_said(out, "net ", v, sizeof(v)) == 0 &&
	    strcmp(v, ns) != 0;
	ASSERT(ok, "ct nat: its netns its own, not the box's");
	ok = seen && ct_said(out, "lo ", v, sizeof(v)) == 0 &&
	    strcmp(v, "0") == 0;
	ASSERT(ok, "ct nat: the box's loopback listener, seen here, is not "
	    "in it");
	session_net_close(&cfg);
	/* The monitor's at the end (monitor_session_release). */
	ASSERT(net_veth_close(&nt) == 0 && if_nametoindex(nt.ifname) == 0,
	    "ct nat: its delete takes the host end, and the pair with it");
	ct_dir_rm(d);
	PASS();
}

/*
 * A launch with /etc/resolv.conf link (none: no resolv.conf), in a mount
 * namespace of a child's own with a tmpfs /etc: the launcher's status.
 */
static int
ct_link_launch(const char *link, uint32_t tag, const char *d)
{
	struct session_config	 cfg;
	const char		*argv[2];
	char			 errbuf[256];
	pid_t			 c, pid;
	int			 st;

	if ((c = fork()) == -1)
		return (-1);
	if (c == 0) {
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount("tmpfs", "/etc", "tmpfs", MS_NOSUID | MS_NODEV,
		    "mode=0755") != 0 ||
		    (link != NULL && symlink(link, "/etc/resolv.conf") != 0))
			_exit(200);
		ct_cfg(&cfg, "ctlink", tag, d, "/tmp/w/s.sh", argv);
		if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0)
			_exit(201);
		if ((pid = session_launch(&cfg)) <= 0)
			_exit(202);
		st = session_wait(pid);
		_exit(WIFEXITED(st) ? WEXITSTATUS(st) : 203);
	}
	if (waitpid(c, &st, 0) != c)
		return (-1);
	(void)session_cleanup("ctlink");
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/*
 * The resolver where resolv.conf is a link: into /run (systemd-resolved's,
 * relative or not), the file made where it points; a link out of /run,
 * one with a "..", one longer than a path, or no resolv.conf: refused, the
 * launch failed.
 */
static void
test_ct_resolver_link(void)
{
	static const char	body[] =
	    "echo \"ns $(head -1 /etc/resolv.conf)\" > $d/o.tmp && "
	    "mv $d/o.tmp $d/out\n";
	char			d[64], script[SESSION_PATH_MAX];
	char			out[SESSION_PATH_MAX], v[256];
	char			longl[SESSION_PATH_MAX + 16];
	int			ok;

	TEST(ct_resolver_link);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	if (ct_dir(d, sizeof(d), script, sizeof(script), 0, body) != 0)
		FAIL("ct resolver: its dir and script");
	(void)snprintf(out, sizeof(out), "%s/out", d);
	ok = ct_link_launch("../run/systemd/resolve/stub-resolv.conf", 9,
	    d) == 0 && ct_said(out, "ns ", v, sizeof(v)) == 0 &&
	    strcmp(v, "nameserver 100.64.0.37") == 0;
	(void)unlink(out);
	ASSERT(ok, "ct resolver: a link into /run: the file made where it "
	    "points, its gateway");
	ok = ct_link_launch("/run/resolvconf/resolv.conf", 9, d) ==
	    0 && ct_said(out, "ns ", v, sizeof(v)) == 0 &&
	    strcmp(v, "nameserver 100.64.0.37") == 0;
	(void)unlink(out);
	ASSERT(ok, "ct resolver: an absolute link into /run: the same");
	memset(longl, 'a', sizeof(longl) - 1);
	memcpy(longl, "/run/", 5);
	longl[sizeof(longl) - 1] = '\0';
	ok = ct_link_launch("/etc/hosts", 9, d) ==
	    SESSION_EXIT_ROOTFS &&
	    ct_link_launch("/run/../etc/hosts", 9, d) ==
	    SESSION_EXIT_ROOTFS &&
	    ct_link_launch(longl, 9, d) == SESSION_EXIT_ROOTFS &&
	    ct_link_launch(NULL, 9, d) == SESSION_EXIT_ROOTFS;
	ASSERT(ok, "ct resolver: a link out of /run, a \"..\", one longer "
	    "than a path, none: the launch refused");
	ASSERT(if_nametoindex("swmc9") == 0, "ct resolver: no swmc9 left");
	ct_dir_rm(d);
	PASS();
}

/*
 * The device the launcher moves by the tag's name is proved its port's by
 * the port's fd: a swmc<tag> not the port's tap is refused after its
 * move, SESSION_EXIT_NET; the port's own tap never left.
 */
static void
test_ct_port_other(void)
{
	struct session_config	 cfg, other;
	const char		*argv[2];
	char			 errbuf[256];
	pid_t			 pid;
	int			 status, fd;

	TEST(ct_port_other);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	(void)session_cleanup("ctother");
	default_config(&other);
	other.kind = SESSION_KIND_CONTAINER;
	other.net = SESSION_NET_SWITCH;
	other.net_tag = 12;
	ASSERT(session_net_open(&other, errbuf, sizeof(errbuf)) == 0, errbuf);
	ct_cfg(&cfg, "ctother", 11, "/var/tmp", "/bin/true", argv);
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		(void)close(other.net_port);
		FAIL(errbuf);
	}
	fd = cfg.net_port;
	cfg.net_port = other.net_port;	/* swmc12's fd; swmc11 by name */
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "ct other: the launch");
	status = session_wait(pid);
	(void)session_cleanup("ctother");
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == SESSION_EXIT_NET &&
	    if_nametoindex("swmc12") != 0,
	    "ct other: a swmc11 not its port's tap: SESSION_EXIT_NET; swmc12 "
	    "never left");
	(void)close(fd);
	(void)close(other.net_port);
	ASSERT(if_nametoindex("swmc11") == 0 && if_nametoindex("swmc12") == 0,
	    "ct other: both gone with their last fds");
	PASS();
}

/* A container on the switch whose tap is not there: SESSION_EXIT_NET. */
static void
test_ct_port_none(void)
{
	struct session_config	 cfg;
	const char		*argv[2];
	pid_t			 pid;
	int			 status;

	TEST(ct_port_none);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");
	(void)session_cleanup("ctnone");
	default_config(&cfg);
	cfg.name = "ctnone";
	cfg.rootfs = "/";
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.daemon_path = "/bin/true";
	cfg.net = SESSION_NET_SWITCH;
	cfg.net_tag = 6;
	argv[0] = "/bin/true";
	argv[1] = NULL;
	cfg.argv = argv;
	pid = session_launch(&cfg);
	ASSERT(pid > 0, "ct none: the launch");
	status = session_wait(pid);
	(void)session_cleanup("ctnone");
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == SESSION_EXIT_NET &&
	    strcmp(session_exit_str(SESSION_EXIT_NET),
	    "the network's bring-up failed") == 0,
	    "ct none: no tap to move: SESSION_EXIT_NET, said as the network");
	PASS();
}

int
main(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

	/* The rows' direct launches root on "/" (a !NDEBUG build). */
	session_allow_host_rootfs = 1;

	printf("=== session unit tests ===\n\n");

	/* Validation tests — always run. */
	printf("--- config validation ---\n");
	test_validate_null_config();
	test_validate_empty_name();
	test_validate_null_name();
	test_validate_long_name();
	test_validate_empty_rootfs();
	test_validate_null_rootfs();
	test_validate_empty_socket();
	test_validate_null_socket();
	test_validate_empty_daemon();
	test_validate_null_daemon();
	test_validate_bad_net();
	test_validate_negative_nmounts();
	test_validate_too_many_mounts();
	test_validate_valid_config();
	test_validate_valid_with_mounts();
	test_validate_max_mounts();
	test_validate_all_net_policies();
	test_validate_reach();
	test_validate_errbuf_null_safe();
	test_kind_gpu();
	test_validate_errbuf_zero_len();
	test_validate_zero_net();
	test_validate_mount_null_src();
	test_validate_mount_empty_src();
	test_validate_mount_null_dst();
	test_validate_mount_empty_dst();
	test_validate_mount_zero_flags();
	test_validate_mount_errbuf_mentions_index();

	printf("\n--- mount sealed destinations ---\n");
	test_validate_mount_dst_root();
	test_validate_mount_dst_proc();
	test_validate_mount_dst_proc_child();
	test_validate_mount_dst_dev();
	test_validate_mount_dst_dev_child();
	test_validate_mount_dst_sys();
	test_validate_mount_dst_sys_child();
	test_validate_mount_dst_non_sealed();
	test_validate_mount_dst_double_slash();

	/* Rootfs validation -- always run. */
	printf("\n--- rootfs validation ---\n");
	test_validate_rootfs_host();
	test_validate_rootfs_store();
	test_validate_mount_store();
	test_validate_home();
	test_validate_rootfs_relative();

	/* Cgroup validation tests — always run. */
	printf("\n--- cgroup validation ---\n");
	test_validate_cgroup_valid();
	test_validate_cgroup_zeros();
	test_validate_cgroup_cpu_weight_max();
	test_validate_cgroup_cpu_weight_over();
	test_validate_cgroup_high_exceeds_max();
	test_validate_cgroup_high_equals_max();
	test_validate_cgroup_high_without_max();
	test_validate_cgroup_pids_only();
	test_validate_cgroup_cpu_weight_min();

	/* Name character validation — always run. */
	printf("\n--- name validation ---\n");
	test_validate_name_with_slash();
	test_validate_name_dot();
	test_validate_name_dotdot();
	test_validate_name_leading_dot();
	test_validate_name_traversal();

	/* Cleanup validation — always run (unprivileged). */
	printf("\n--- cleanup validation ---\n");
	test_cleanup_no_cgroup();
	test_cleanup_null_name();
	test_cleanup_empty_name();
	test_cleanup_name_with_slash();
	test_cleanup_name_dot();
	test_cgroups_left();
	test_cleanup_name_dotdot();
	test_cleanup_name_leading_dot();

	/* Swap validation — always run. */
	printf("\n--- swap validation ---\n");
	test_validate_cgroup_swap_only();

	/* Seccomp validation — always run. */
	printf("\n--- seccomp validation ---\n");
	test_validate_seccomp_none();
	test_validate_seccomp_basic();
	test_validate_seccomp_invalid();
	test_validate_seccomp_negative();

	/* Launch tests — need root. */
	printf("\n--- launch (may skip without CAP_SYS_ADMIN) ---\n");
	test_launch_no_rootfs();
	test_rootfs_store();
	test_rootfs_launch();
	test_rootfs_pinned();
	test_rootfs_bus();
	test_mount_src_owner();
	test_rootfs_host_gone();
	test_launch_invalid_config();
	test_end_str();
	test_validate_kind();
	test_validate_net_nic();
	test_validate_ct_resolver();
	test_net_open_switch();
	test_validate_vm_paths();
	test_vm_files_open();
	test_vm_files_kvm();
	test_bus_argv();
	test_vm_gpu_path();
	test_vm_gpu_gate();
	test_gfx_config();
	test_vfio_config();
	test_gfx_cgroup_unwind();
	test_gfx_subset();
	test_gfx_subset_platform();
	test_flip_helpers();
	test_session_uid();
	test_share();
	test_reach_cap();
	test_template();
	test_vm_ram();
	test_vm_vcpus();
	test_blob();
	test_nctx_open();
	test_gpufw_open();
	test_backup_config();
	test_devvm_config();
	test_launcher_tree();
	test_tree_file_ok();
	test_launcher_tree_self();
	test_id_real();
	test_backoff();
	test_rescue_ok();
	test_pin_ok();
	test_pin_share();
	test_pin_shape();
	test_store_stamp();
	test_caps_keep();
	test_exec_open();
	test_share_open();
	test_vm_files_as_user();
	test_privsep_no_sync_pair();
	test_kill_nonexistent();
	test_kill_exited_child();
	test_kill_grace();
	test_kill_bad_pid();
	test_kill_negative_timeout();
	test_kill_after_term();
	test_wait_bad_pid();

	/* Cgroup integration — needs root + cgroup v2. */
	printf("\n--- cgroup integration (may skip) ---\n");
	test_cgroup_limits();
	test_cgroup_oom();
	test_launch_log_fd();
	test_relay_signal_death();
	test_pdeathsig_cascade();
	test_vm_pdeathsig();
	test_vm_jail();
	test_gfx_jail();
	test_gfx_jail_screen();
	test_gfx_cgroup_kept();

	/* Environment passthrough — needs root. */
	printf("\n--- envp e2e (may skip) ---\n");
	test_envp_custom_mode();
	test_ct_port_made();
	test_ct_port_launch();
	test_ct_nat_launch();
	test_ct_resolver_link();
	test_ct_port_other();
	test_ct_port_none();
	test_envp_bus_mode();

	/* Seccomp integration — needs root. */
	printf("\n--- seccomp integration (may skip) ---\n");
	test_seccomp_basic_launch();

	/* Rescue integration -- needs root. */
	printf("\n--- rescue integration (may skip) ---\n");
	test_rescue_launch();

	printf("\n%d tests, %d passed, %d skipped, %d failed\n",
	    tests_run, tests_passed, tests_skipped,
	    tests_run - tests_passed);

	if (tests_run != tests_passed)
		return (1);

	/*
	 * Most of the skips here are "no CAP_SYS_ADMIN", which is the
	 * normal answer for `make test` and a wrong one on a machine
	 * that has root.  A skip always shows in the count above; with
	 * FAIL_ON_SKIP=1 it stops the run, so the cases that only
	 * execute as root cannot go unexecuted quietly.
	 */
	if (tests_skipped > 0) {
		const char	*strict = getenv("FAIL_ON_SKIP");

		if (strict != NULL && strcmp(strict, "1") == 0) {
			printf("FAIL_ON_SKIP: %d case(s) did not run; "
			    "that is the failure\n", tests_skipped);
			return (1);
		}
	}
	return (0);
}
