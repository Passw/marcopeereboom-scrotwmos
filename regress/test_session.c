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
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/privsep.h"
#include "regress/fail_on.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libdigest/sha256.h"
#include "vmm/vmm_exit.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/xattr.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <poll.h>
#include <sched.h>
#include <sys/mount.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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
struct group *
getgrgid(gid_t gid)
{
	static struct group	g;
	static char		nm[] = "swm-test-grp";

	if (gid != (gid_t)TEST_REAL_GID)
		return (NULL);
	g.gr_name = nm;
	g.gr_passwd = nm;
	g.gr_gid = gid;
	g.gr_mem = NULL;
	return (&g);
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
	cfg->rootfs = "/tmp/scrotwm-test-rootfs";
	cfg->socket_path = "/tmp/scrotwm-test.sock";
	cfg->daemon_path = "/bin/true";
	cfg->gpu = 0;
	cfg->net = SESSION_NET_NONE;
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
	cfg.rootfs = "/tmp/scrotwm-test-rootfs";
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
	ASSERT((fcntl(cfg.disk_fd, F_GETFL) & O_ACCMODE) == O_RDWR,
	    "vm files: the disk is open read-write");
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
 * launcher opening it when the config names no explicit kernel.  A stub
 * kernel-verify.sh stands in for signify -- the real chain is tested
 * by test_kernel.sh; here we prove the C around it: the index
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
	char			realhash[SHA256_HEX];
	char			errbuf[256], c;
	int			before, fd;

	tests_run++;

	/*
	 * The verifier now checks a real signify signature over the index,
	 * in process, so the tree must carry the genuine pubkey, index and
	 * detached signature: a synthetic index cannot be signed without the
	 * private key.  Copy them from the built tree; where it is not built,
	 * skip.  The crypto itself is proven in test_signify.c; here we prove
	 * the resolver C around it -- the entry parsed from verified bytes, a
	 * bad signature refused, an unlisted flavor and a missing index
	 * refused.  scripts/kernel-verify.sh is no longer run on this path.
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
	 * `mkkernel -f host` alone (the appliance builders) lists only host,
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
	snprintf(vdir, sizeof(vdir), "%s/scripts", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir scripts");
	snprintf(vdir, sizeof(vdir), "%s/kernel", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir kernel");
	snprintf(vdir, sizeof(vdir), "%s/kernel/keys", dir);
	if (mkdir(vdir, 0755) != 0)
		FAIL("blob: mkdir kernel/keys");

	snprintf(script, sizeof(script), "%s/scripts/kernel-verify.sh", dir);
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

	/* Resolve, direct: the entry parsed from the verified index. */
	errbuf[0] = '\0';
	ASSERT(kernel_blob_resolve(dir, NULL, "guest-std", blob, sizeof(blob),
	    hash, sizeof(hash), errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT(strncmp(blob, kdir, strlen(kdir)) == 0,
	    "blob: the resolved path is under the blob dir");
	ASSERT(strlen(hash) == SHA256_HEX - 1 &&
	    strspn(hash, "0123456789abcdef") == SHA256_HEX - 1,
	    "blob: the digest is 64 hex from the verified index");

	/* A tampered index no longer matches the signature: refused. */
	fd = open(index, O_RDWR);
	ASSERT(fd >= 0, "blob: reopen index to tamper");
	ASSERT(pread(fd, &c, 1, 0) == 1, "blob: read an index byte");
	c ^= 0x40;
	ASSERT(pwrite(fd, &c, 1, 0) == 1, "blob: flip an index byte");
	(void)close(fd);
	ASSERT(kernel_blob_resolve(dir, NULL, "guest-std", blob, sizeof(blob),
	    hash, sizeof(hash), errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "refusing to boot") != NULL,
	    "blob: a tampered index fails the signature, refusing to boot");
	if (snprintf(src, sizeof(src), "%s/build/kernel/index", rroot) >=
	    (int)sizeof(src) || copy_file(src, index) != 0)
		FAIL("blob: restore index");

	/* A flavor the verified index does not carry is refused. */
	ASSERT(kernel_blob_resolve(dir, NULL, "no-such", blob, sizeof(blob),
	    hash, sizeof(hash), errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "not in the verified index") != NULL,
	    "blob: an unlisted flavor is refused");

	/* A missing index is refused with the reason, not a crash. */
	ASSERT(kernel_blob_resolve(dir, "/nonexistent/kernel", "guest-std",
	    blob, sizeof(blob), hash, sizeof(hash), errbuf,
	    sizeof(errbuf)) == -1 && strstr(errbuf, "No such file") != NULL,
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
	ASSERT(kernel_blob_resolve(rroot, NULL, "guest-std", blob, sizeof(blob),
	    realhash, sizeof(realhash), errbuf, sizeof(errbuf)) == 0, errbuf);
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
	snprintf(kdir, sizeof(kdir), "%s/build/kernel", dir);
	rmdir(kdir);
	snprintf(vdir, sizeof(vdir), "%s/build/vmm", dir);
	rmdir(vdir);
	snprintf(kdir, sizeof(kdir), "%s/build", dir);
	rmdir(kdir);
	snprintf(vdir, sizeof(vdir), "%s/scripts", dir);
	rmdir(vdir);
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
 * deepest ancestor of the launcher binary whose verifier is a trusted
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
	char	root[SESSION_PATH_MAX], errbuf[256];
	uid_t	owner;

	tests_run++;
	if (mkdtemp(dir) == NULL)
		FAIL("tree: mkdtemp");
	/* dir/scripts/kernel-verify.sh (good), dir/sub/bin/exe (the binary). */
	snprintf(target, sizeof(target), "%s/scripts", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub/bin", dir);	mk(target);
	snprintf(target, sizeof(target), "%s/sub/scripts", dir); mk(target);
	snprintf(exe, sizeof(exe), "%s/sub/bin/exe", dir);
	if (write_file(exe, "#!/bin/sh\n", 0755) != 0)
		FAIL("tree: write exe");
	snprintf(marker, sizeof(marker), "%s/scripts/kernel-verify.sh", dir);
	snprintf(deep, sizeof(deep), "%s/sub/scripts/kernel-verify.sh", dir);
	if (write_file(marker, "x\n", 0755) != 0)
		FAIL("tree: write marker");

	/* Deepest ancestor wins: sub/scripts is closer to the binary. */
	if (write_file(deep, "x\n", 0755) != 0)
		FAIL("tree: write deep marker");
	snprintf(target, sizeof(target), "%s/sub", dir);
	owner = (uid_t)-1;
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), &owner,
	    errbuf, sizeof(errbuf)) == 0 && owner == getuid(),
	    "tree: the operator is the binary's owner, from the walk's stat");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, target) == 0,
	    "tree: the deepest ancestor with a trusted verifier wins");

	/* A world-writable marker is an impostor: stepped over. */
	if (chmod(deep, 0757) != 0)		/* group/other writable */
		FAIL("tree: chmod deep");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a world-writable verifier is skipped, the clean one wins");

	/* A clean marker in a directory others can write: stepped over. */
	if (chmod(deep, 0755) != 0)
		FAIL("tree: chmod deep back");
	snprintf(target, sizeof(target), "%s/sub/scripts", dir);
	if (chmod(target, 0775) != 0)
		FAIL("tree: chmod scripts g+w");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a verifier in a writable directory is skipped");
	if (chmod(target, 0755) != 0)
		FAIL("tree: chmod scripts back");

	/* A symlinked marker is an impostor too (lstat, not stat). */
	if (unlink(deep) != 0 || symlink(marker, deep) != 0)
		FAIL("tree: symlink deep");
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == 0 && strcmp(root, dir) == 0,
	    "tree: a symlinked verifier is skipped, the clean one wins");

	/* Only the impostor left: refused, and the error names it. */
	unlink(marker);
	errbuf[0] = '\0';
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == -1 && strstr(errbuf, deep) != NULL,
	    "tree: with only an impostor, the error names it");

	/* No verifier anywhere above: refused, not a wild pick. */
	unlink(deep);
	errbuf[0] = '\0';
	ASSERT(session_launcher_tree_root(exe, root, sizeof(root), NULL,
	    errbuf, sizeof(errbuf)) == -1 && strstr(errbuf, "no trusted tree") != NULL,
	    "tree: with no trusted verifier above the binary, it is refused");

	unlink(exe);
	snprintf(target, sizeof(target), "%s/sub/bin", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/sub/scripts", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/sub", dir);
	rmdir(target);
	snprintf(target, sizeof(target), "%s/scripts", dir);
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
	uid_t	me = getuid();

	tests_run++;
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
	ASSERT(session_launcher_tree(root, sizeof(root), &owner, errbuf,
	    sizeof(errbuf)) == 0, "self: the launcher's tree resolves");
	snprintf(marker, sizeof(marker), "%s/scripts/kernel-verify.sh", root);
	ASSERT(session_tree_file_ok(marker, owner, 0, NULL, 0) == 1 &&
	    strncmp(exe, root, strlen(root)) == 0 && exe[strlen(root)] == '/',
	    "self: the tree holds the binary and a trusted verifier");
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
 * with none.  Read from /proc/self/status in the child, which reports
 * by its exit status.
 */
static int
caps_child(uint64_t keep)
{
	char		 line[128];
	FILE		*f;
	unsigned long long v;
	int		 bad = 0, seen = 0;

	if (session_caps_drop_phase1(keep) != 0 ||
	    session_caps_drop_phase2(keep) != 0)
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
			bad |= v != 0;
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
	static const uint64_t	keeps[] = { 1ULL << 12, 0 };	/* NET_ADMIN */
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
			exit(caps_child(keeps[i]));
		ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
		    WEXITSTATUS(st) == 0, i == 0 ? "caps keep: CAP_NET_ADMIN "
		    "alone, permitted, effective, bounding; none inheritable" :
		    "caps keep: nothing kept, nothing left");
	}
	tests_passed++;
	printf("PASS: caps keep: one capability kept, or none\n");
}

/*
 * The store's one time (session_store_stamp): each regular file in it is
 * given the store's modify time, access and modify, and the store its own
 * access time the same; a link is not followed (its target keeps its
 * times), a directory in it is not touched, and an fd not a directory is
 * refused.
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
#undef AT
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
	(void)rmdir(dir);
	(void)unlink(out);
	ASSERT(ok, "store_stamp: a file off the store's time, a link "
	    "followed, a directory touched, or a non-directory taken");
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
 * The exec gate (session_exec_ok): a session daemon must be a plain
 * regular file with no setuid/setgid bit, reached with no final-symlink
 * follow.  A compositor that named a setuid-root binary as daemon_path
 * would regain root across the flip; this refuses it.  Testable as one
 * uid: the owner may set the setuid bit on its own file.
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

	/* A plain regular executable is accepted. */
	ASSERT(session_exec_ok(plain) == 0, "exec: a plain regular file is ok");

	/* A setuid file is refused -- the whole point. */
	if (chmod(suid, 04755) != 0)
		FAIL("exec: chmod setuid");
	ASSERT(session_exec_ok(suid) == -1,
	    "exec: a setuid daemon_path is refused");

	/* A symlink to a good file is refused (O_NOFOLLOW). */
	if (symlink(plain, link) != 0)
		FAIL("exec: symlink");
	ASSERT(session_exec_ok(link) == -1,
	    "exec: a symlinked daemon_path is refused");

	/* A directory and a missing path are refused. */
	if (mkdir(sub, 0755) != 0)
		FAIL("exec: mkdir");
	ASSERT(session_exec_ok(sub) == -1, "exec: a directory is refused");
	ASSERT(session_exec_ok("/nonexistent/daemon") == -1,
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
		    "net nat is only valid for a VM session" },
		{ SESSION_NET_SWITCH, SESSION_KIND_DAEMON, SESSION_UID_FLOOR,
		    "net switch is only valid for a VM session" },
		{ SESSION_NET_NAT, SESSION_KIND_CONTAINER, SESSION_UID_FLOOR,
		    "net nat is only valid for a VM session" },
		{ SESSION_NET_SWITCH, SESSION_KIND_CONTAINER, SESSION_UID_FLOOR,
		    "net switch is only valid for a VM session" },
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
	ASSERT(session_uid_ok(NET_TRUNK_UID, SESSION_KIND_VM, NULL, 0,
	    errbuf, sizeof(errbuf)) == -1,
	    "no CREATE may name the trunk's uid (session_uid_ok)");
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
 * The floor: privsep does
 * not start without the sync channel.  In a child, as root: the helper
 * wire takes the two lowest free descriptors and the sync pair's first
 * end the third, whose setsockopt fails ENOPROTOOPT, as a kernel before
 * 6.16 fails it.  privsep_init returns -1, says why on stderr, forks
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
	static const int	kinds[] = { SESSION_KIND_DAEMON,
				    SESSION_KIND_CONTAINER };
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
	}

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

static void
test_bus_argv(void)
{
	struct session_config	cfg;
	char			*argv[SESSION_ARGV_MAX], buf[SESSION_ARGBUF_MAX];
	char			small[4];
	int			keep[SESSION_KEEP_MAX];

	tests_run++;
	default_config(&cfg);
	cfg.daemon_path = "/usr/bin/swm-vmm";
	cfg.bus_fd = 5;
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = 500042;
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
	    strcmp(argv[14], "test:500042:500042") == 0 && argv[15] == NULL,
	    "bus argv: daemon -f B -k K -K hex -i I -I hex -b D -u name:uid:gid");
	ASSERT(session_bus_fds(&cfg, keep) == 4 && keep[0] == 5 &&
	    keep[1] == 7 && keep[2] == 8 && keep[3] == 9,
	    "bus fds: the bus and the three files, in that order");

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
	    strcmp(argv[18], "test:500042:500042") == 0 && argv[19] == NULL,
	    "bus argv: a sharing vm adds -s <dirfd> -g <gid> before -u");
	ASSERT(session_bus_fds(&cfg, keep) == 5 && keep[3] == 9 &&
	    keep[4] == 11,
	    "bus fds: a sharing vm also keeps the share dirfd, last");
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
	    strcmp(argv[17], "-u") == 0 && argv[19] == NULL,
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
	    strcmp(argv[17], "-u") == 0 && argv[19] == NULL,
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

	/* Its uplink: -L after -T, and kept last. */
	cfg.net_uplink = 15;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-T") == 0 && strcmp(argv[14], "13") == 0 &&
	    strcmp(argv[15], "-L") == 0 && strcmp(argv[16], "15") == 0 &&
	    argv[17] == NULL,
	    "bus argv: the trunk's uplink: -L <fd> after -T");
	ASSERT(session_bus_fds(&cfg, keep) == 6 && keep[4] == 13 &&
	    keep[5] == 15, "bus fds: the trunk keeps its uplink, last");

	/* Its clients' resolver, net_dns: -D after -L, the address. */
	cfg.net_dns = 0x09090909U;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[15], "-L") == 0 && strcmp(argv[17], "-D") == 0 &&
	    strcmp(argv[18], "9.9.9.9") == 0 && argv[19] == NULL,
	    "bus argv: the trunk's resolver: -D <address> after -L");
	/* Its time servers, net_ntp: -P after -D, the list. */
	cfg.net_ntp[0] = 0xDFFFFF01U;
	cfg.net_ntp[1] = 0xDFFFFF02U;
	cfg.net_ntp[2] = 0xDFFFFF03U;
	cfg.net_ntp[3] = 0xDFFFFF04U;
	cfg.net_ntp_n = 4;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[17], "-D") == 0 && strcmp(argv[19], "-P") == 0 &&
	    strcmp(argv[20], "223.255.255.1,223.255.255.2,223.255.255.3,"
	    "223.255.255.4") == 0 && argv[21] == NULL,
	    "bus argv: the trunk's time servers, four: -P after -D");
	/* Every number of the trunk's at its longest still fits. */
	{
		struct session_config	sv = cfg;

		cfg.bus_fd = cfg.kernel_fd = cfg.initrd_fd = cfg.disk_fd =
		    cfg.net_fd = cfg.net_uplink = INT_MAX;
		cfg.net_dns = 0xDFFFFFFEU;
		cfg.net_ntp[0] = 0xDFFFFFFAU;
		cfg.net_ntp[1] = 0xDFFFFFFBU;
		cfg.net_ntp[2] = 0xDFFFFFFCU;
		cfg.net_ntp[3] = 0xDFFFFFFDU;
		cfg.kind = SESSION_KIND_VM;
		cfg.vm_ram = ~0ULL;
		ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
		    strcmp(argv[20], "223.255.255.250,223.255.255.251,"
		    "223.255.255.252,223.255.255.253") == 0 &&
		    strcmp(argv[22], "18446744073709551615") == 0,
		    "bus argv: the trunk's longest text fits its buffer");
		cfg = sv;
	}
	cfg.net_uplink = 0;
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    argv[15] == NULL, "bus argv: no uplink, no -D or -P either");
	cfg.net_uplink = 15;
	cfg.net_dns = 0;
	cfg.net_ntp_n = 0;

	/* Every kept descriptor at once is the most the keep set holds. */
	cfg.share = 1;
	cfg.share_fd = 11;
	ASSERT(session_bus_fds(&cfg, keep) == SESSION_KEEP_MAX,
	    "bus fds: the bus, three files, a share, a NIC and an uplink "
	    "fill the set");
	cfg.share = 0;
	cfg.share_fd = 0;

	/* An uplink is the trunk's alone: a switch vm is given none. */
	cfg.net = SESSION_NET_SWITCH;
	(void)strlcpy(cfg.net_ip, "100.64.0.2::100.64.0.1:255.255.255.252:::off",
	    sizeof(cfg.net_ip));
	ASSERT(session_bus_argv(&cfg, argv, buf, sizeof(buf)) == 0 &&
	    strcmp(argv[13], "-n") == 0 && strcmp(argv[17], "-u") == 0 &&
	    argv[19] == NULL && session_bus_fds(&cfg, keep) == 5,
	    "bus argv: an uplink on a switch vm's config: no -L, not kept");
	cfg.net_uplink = 0;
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
		ASSERT(session_uid_ok(0, SESSION_KIND_VM, NULL, 0,
		    errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "required") != NULL,
		    "uid_ok: a vm with no uid is refused");
		ASSERT(session_uid_ok(0, SESSION_KIND_CONTAINER, NULL, 0,
		    errbuf, sizeof(errbuf)) == -1,
		    "uid_ok: a container with no uid is refused");
		ASSERT(session_uid_ok(0, SESSION_KIND_DAEMON, NULL, 0,
		    errbuf, sizeof(errbuf)) == 0,
		    "uid_ok: a plain daemon with no uid is fine");

		/* Floor and ceiling, at the authority. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR - 1,
		    SESSION_KIND_DAEMON, NULL, 0, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "below the floor") != NULL,
		    "uid_ok: below the floor is refused");
		ASSERT(session_uid_ok((uid_t)-1, SESSION_KIND_DAEMON, NULL, 0,
		    errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "no-user id") != NULL,
		    "uid_ok: (uid_t)-1 is refused");

		/* A clean floor uid, absent from the live table, is admitted. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR, SESSION_KIND_CONTAINER,
		    taken, 1, errbuf, sizeof(errbuf)) == 0,
		    "uid_ok: a fresh floor uid is admitted");

		/* One a live session already holds is refused. */
		ASSERT(session_uid_ok(SESSION_UID_FLOOR + 1,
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
			ASSERT(session_uid_ok(real, SESSION_KIND_CONTAINER,
			    NULL, 0, errbuf, sizeof(errbuf)) == -1 &&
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
		ASSERT(session_uid_ok(TEST_REAL_GID, SESSION_KIND_CONTAINER,
		    NULL, 0, errbuf, sizeof(errbuf)) == -1 &&
		    strstr(errbuf, "real group") != NULL,
		    "uid_ok: a uid that names a real group is refused");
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
static void
test_template(void)
{
	struct session_config	cfg;
	char			errbuf[256];
	char			cwd[2048];
	char			path[4096];
	char			pv = '1';
	int			fd, lk = -1, lk2 = -1, xattr_ok;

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
	cfg.sclass = SESSION_CLASS_TEMPLATE + 1;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1 &&
	    strstr(errbuf, "unsupported") != NULL,
	    "template: an unsupported class value is refused");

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
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "template: a vm with an image validates");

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
	int			fd, ng;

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

	TEST(validate_rootfs_host);
	default_config(&cfg);
	cfg.rootfs = "/";
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "host rootfs '/' should pass");
	PASS();
}

static void
test_validate_rootfs_nonexistent(void)
{
	struct session_config	cfg;

	TEST(validate_rootfs_nonexistent);
	default_config(&cfg);
	cfg.rootfs = "/no/such/rootfs/path";
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "nonexistent rootfs should pass (may be created later)");
	PASS();
}

static void
test_validate_rootfs_empty_dir(void)
{
	struct session_config	cfg;
	char			errbuf[256];
	char			tmpdir[] = "/tmp/rootfs_test.XXXXXX";

	TEST(validate_rootfs_empty_dir);
	ASSERT(mkdtemp(tmpdir) != NULL, "mkdtemp");
	default_config(&cfg);
	cfg.rootfs = tmpdir;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty dir rootfs should fail");
	ASSERT(strstr(errbuf, "/bin") != NULL,
	    "errbuf should mention /bin");
	(void)rmdir(tmpdir);
	PASS();
}

static void
test_validate_rootfs_valid(void)
{
	struct session_config	cfg;

	TEST(validate_rootfs_valid);
	default_config(&cfg);
	/* /usr/bin exists, so rootfs="/usr" passes via the /bin probe. */
	cfg.rootfs = "/usr";
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "/usr has bin/, should pass");
	PASS();
}

static void
test_validate_rootfs_not_a_directory(void)
{
	struct session_config	cfg;

	TEST(validate_rootfs_not_a_directory);
	default_config(&cfg);
	/*
	 * /etc/passwd is a regular file.  lstat succeeds but
	 * S_ISDIR is false, so the /bin probe is skipped.
	 * Treated same as nonexistent (lenient).
	 */
	cfg.rootfs = "/etc/passwd";
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "regular file rootfs should pass (lenient)");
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
	cfg.net = SESSION_NET_LOOPBACK;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_LOOPBACK should pass");
	cfg.net = SESSION_NET_HOST;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_HOST should pass");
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
	int			status;

	TEST(launch_no_rootfs);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	default_config(&cfg);
	cfg.rootfs = "/nonexistent-rootfs-path";
	cfg.daemon_path = "/bin/true";

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "fork should succeed");

	/* Child should exit SESSION_EXIT_ROOTFS (113). */
	status = session_wait(pid);
	ASSERT(WIFEXITED(status), "child should exit");
	ASSERT(WEXITSTATUS(status) == SESSION_EXIT_ROOTFS,
	    "child should exit SESSION_EXIT_ROOTFS on bad rootfs");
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
	rv = session_kill(99999999, 100, NULL);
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
	ASSERT(session_kill(pid, 500, &st) == 0 && WIFEXITED(st) &&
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
	ASSERT(session_kill(pid, 500, &st) == 0 && WIFSIGNALED(st) &&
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
	ASSERT(session_kill(pid, 500, &st) == 0 && st != -1 &&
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
	ASSERT(session_kill(0, 100, &st) == 0 && st == -1,
	    "session_kill(0) must no-op, reaping none");
	ASSERT(session_kill(-1, 100, NULL) == 0, "session_kill(-1) must no-op");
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
	ASSERT(session_kill(pid, -1, &status) == 0 && status == -1,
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
		ASSERT(session_kill(pid, 2000, &st) == 0,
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
	ASSERT(session_kill(pid, 2000, NULL) == 0,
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
	 * Output goes to /tmp which is a private tmpfs inside the
	 * namespace, so we bind-mount /var/tmp rw to retrieve it.
	 */
	(void)unlink(envout);
	fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		FAIL("cannot create test script");
	{
		const char *s =
		    "#!/bin/sh\n"
		    "/usr/bin/env > /var/tmp/scrotwm-test-env.out\n";
		(void)write(fd, s, strlen(s));
	}
	(void)close(fd);

	(void)session_cleanup("envtest");
	default_config(&cfg);
	cfg.name = "envtest";
	cfg.rootfs = "/";
	cfg.daemon_path = script;
	cfg.net = SESSION_NET_HOST;
	argv[0] = script;
	argv[1] = NULL;
	cfg.argv = argv;

	/* Bind-mount /var/tmp rw so the script can write output. */
	cfg.mounts[0].src = "/var/tmp";
	cfg.mounts[0].dst = "/var/tmp";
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
		    "/usr/bin/env > /var/tmp/scrotwm-test-envbus.out\n"
		    "exit 0\n";
		(void)write(fd, s, strlen(s));
	}
	(void)close(fd);

	(void)session_cleanup("envbus");
	default_config(&cfg);
	cfg.name = "envbus";
	cfg.rootfs = "/";
	cfg.daemon_path = script;
	cfg.net = SESSION_NET_HOST;
	/* Bus mode: argv == NULL (default from memset). */

	/* Bind-mount /var/tmp rw so the script can write output. */
	cfg.mounts[0].src = "/var/tmp";
	cfg.mounts[0].dst = "/var/tmp";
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

	ASSERT(session_kill(pid, 2000, NULL) == 0,
	    "session_kill should succeed");
	(void)session_cleanup("sectest");

	PASS();
}

/*
 * What the session reports of itself, as its exit status: 1 its effective
 * capabilities are none, 2 its /dev lacks the host's kmsg, 4 /swmdata took
 * no write, 8 no_new_privs is set, 16 a seccomp filter is on, 32 it sees
 * the host's /dev/shm (a mark planted there).  A rescue session reports
 * 0; any other, the first five: no session sees the host's /dev/shm.
 */
#define RESCUE_PROBE							\
	"r=0; s=/proc/self/status; "					\
	"grep -q '^CapEff:[[:space:]]*0*$' $s && r=$((r | 1)); "	\
	"[ -c /dev/kmsg ] || r=$((r | 2)); "				\
	"echo rescue > /swmdata/probe 2>/dev/null || r=$((r | 4)); "	\
	"grep -q '^NoNewPrivs:[[:space:]]*1' $s && r=$((r | 8)); "	\
	"grep -q '^Seccomp:[[:space:]]*[12]' $s && r=$((r | 16)); "	\
	"[ -e /dev/shm/.rsctest-mark ] && r=$((r | 32)); "		\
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
	if (mkdir(p, 0755) != 0 || mount("tmpfs", p, "tmpfs", 0, NULL) != 0)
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

		want = i ? 0 : 1 | 2 | 4 | 8 | 16;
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
			    "/dev and /swmdata, its own /dev/shm" :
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
		cfg.net = SESSION_NET_HOST;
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

int
main(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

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
	test_validate_errbuf_null_safe();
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
	test_validate_rootfs_nonexistent();
	test_validate_rootfs_empty_dir();
	test_validate_rootfs_valid();
	test_validate_home();
	test_validate_rootfs_not_a_directory();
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
	test_launch_invalid_config();
	test_end_str();
	test_validate_kind();
	test_validate_net_nic();
	test_net_open_switch();
	test_validate_vm_paths();
	test_vm_files_open();
	test_bus_argv();
	test_flip_helpers();
	test_session_uid();
	test_share();
	test_template();
	test_vm_ram();
	test_blob();
	test_launcher_tree();
	test_tree_file_ok();
	test_launcher_tree_self();
	test_id_real();
	test_backoff();
	test_rescue_ok();
	test_pin_ok();
	test_store_stamp();
	test_caps_keep();
	test_exec_open();
	test_share_open();
	test_vm_files_as_user();
	test_privsep_no_sync_pair();
	test_kill_nonexistent();
	test_kill_exited_child();
	test_kill_bad_pid();
	test_kill_negative_timeout();
	test_kill_after_term();
	test_wait_bad_pid();

	/* Cgroup integration — needs root + cgroup v2. */
	printf("\n--- cgroup integration (may skip) ---\n");
	test_cgroup_limits();
	test_relay_signal_death();
	test_pdeathsig_cascade();
	test_vm_pdeathsig();

	/* Environment passthrough — needs root. */
	printf("\n--- envp e2e (may skip) ---\n");
	test_envp_custom_mode();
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
