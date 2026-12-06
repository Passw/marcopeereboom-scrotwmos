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
 * The `swmtool install' driver: read the answer, resolve the disk,
 * compute the plan, and either print it (--dry-run) or run it.  The
 * pieces it drives -- answer_parse, plan_compute -- are pure and tested
 * on their own; this ties them together and owns the command's surface.
 */

#include "installer/appliance.h"
#include "lib/libsession/mon_place.h"	/* place_dir_parse */
#include "installer/firmware.h"
#include "installer/install.h"
#include "lib/libcompat/timingsafe.h"
#include "lib/libsession/sysfs.h"

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <ctype.h>
#include <crypt.h>
#include <err.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Wipe a heap secret the instant it is done with, then free and NULL it. */
static void
wipe_free(char **sp)
{
	if (*sp != NULL) {
		size_t	n = strlen(*sp);

		(void)munlock(*sp, n + 1);	/* best effort; may not be locked */
		explicit_bzero(*sp, n);
		free(*sp);
		*sp = NULL;
	}
}

/*
 * SWM_FIRMWARE's file (a test's ready-made firmware plaintext), whole, at
 * most KEYS_FIRMWARE_MAX: malloc'd, *len its bytes; NULL, said, when it
 * cannot be read -- the install goes on without.
 */
static uint8_t *
fw_file(const char *path, size_t *len)
{
	struct stat	 st;
	uint8_t		*buf = NULL;
	int		 fd;

	*len = 0;
	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
	    st.st_size > (off_t)KEYS_FIRMWARE_MAX ||
	    (buf = malloc((size_t)st.st_size)) == NULL ||
	    read(fd, buf, (size_t)st.st_size) != (ssize_t)st.st_size) {
		warnx("SWM_FIRMWARE: %s: not read", path);
		free(buf);
		buf = NULL;
	} else
		*len = (size_t)st.st_size;
	if (fd >= 0)
		(void)close(fd);
	return (buf);
}

char *
exe_near(const char *rel)
{
	char	exe[PATH_MAX], *r;
	ssize_t	n;

	if ((n = readlink("/proc/self/exe", exe, sizeof(exe) - 1)) <= 0)
		return (NULL);
	exe[n] = '\0';
	if (rel == NULL)
		return (strdup(exe));
	if (asprintf(&r, "%s/%s", dirname(exe), rel) < 0)
		return (NULL);
	return (r);
}

/*
 * The --log, for appending: a regular file of this user's alone, 0600.
 * Not through a symlink; a FIFO fails the open (O_NONBLOCK, no reader)
 * rather than hang it, and one with a reader is no regular file; a second
 * link, or another user's file, is refused.  (On the regular file it must
 * be, O_NONBLOCK does nothing.)  An open fd, or -1, said.
 */
static int
log_open(const char *path)
{
	struct stat	st;
	int		fd;

	if ((fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW |
	    O_NONBLOCK | O_CLOEXEC, 0600)) < 0) {
		warn("--log %s", path);
		return (-1);
	}
	if (fstat(fd, &st) != 0) {
		warn("--log %s", path);
		goto bad;
	}
	if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
	    st.st_nlink != 1) {
		warnx("--log %s: not regular file of this user's alone",
		    path);
		goto bad;
	}
	if (fchmod(fd, 0600) != 0) {
		warn("--log %s", path);
		goto bad;
	}
	return (fd);
bad:
	(void)close(fd);
	return (-1);
}

static void
install_usage(void)
{
	fprintf(stderr,
	    "usage: swmtool install [--dry-run | --which-disk] [--force] "
	    "[--allow-real-disk] [--batch]\n"
	    "                       [--passphrase-file <file>] [--passwords <file>]\n"
	    "                       [--place-passwords <file>]\n"
	    "                       [--log <file>]\n"
	    "                       [-S <block dir, fixture: never runs> "
	    "[-D </dev>]]\n"
	    "                       <answer-file>\n"
	    "exit: 0 installed, 1 failed once disk was written, 2 misuse,\n"
	    "      3 refused before anything was written\n");
}

/*
 * byol's one password: the login's, its boot's (the stub's keys) and the
 * disk's.  The plan holds only its crypt(3) hash; the password itself
 * comes out of band and must be the one the hash is of.  1 when it is.
 */
static int
pass_is_hash(const char *pass, const char *hash)
{
	struct crypt_data	*cd;
	const char		*h;
	int			 ok;

	if ((cd = calloc(1, sizeof(*cd))) == NULL)
		err(1, "calloc");
	h = crypt_r(pass, hash, cd);
	ok = h != NULL && h[0] != '*' && strlen(h) == strlen(hash) &&
	    timingsafe_bcmp(h, hash, strlen(hash)) == 0;
	explicit_bzero(cd, sizeof(*cd));
	free(cd);
	return (ok);
}

/*
 * byol's password at the terminal, as a dom0's world's is asked
 * (appliance.c): "Password for <user>", then "Again, for <user>" until
 * the two agree and the boot prompt can type it.  A plan that holds the
 * hash is the confirmation: asked once, until it is the hash's.  NULL
 * when ask_secret refuses a line (the terminal ended, a line too long or
 * holding a NUL: said).  No stdio buffer keeps what is typed: only
 * ask_secret's, wiped.  Caller wipes and frees.
 */
static char *
ask_passphrase(const char *user, const char *hash, const char *kbd)
{
	char	 prompt[KEYS_WORLD_USER_MAX + 32], *p;

	if (hash == NULL)
		return (appliance_ask_password(user, kbd));
	for (;;) {
		(void)snprintf(prompt, sizeof(prompt),
		    "Password for %s? (will not echo)", user);
		if ((p = ask_secret(prompt)) == NULL)
			return (NULL);
		if (pass_is_hash(p, hash))
			return (p);
		say("Not the password the answers hold.");
		explicit_bzero(p, strlen(p));
		free(p);
	}
}

/*
 * The login's crypt(3) hash of byol's password, when the plan holds
 * none: SHA512crypt at INSTALL_HASH_ROUNDS, a salt from the kernel's
 * random.  NULL said.  Caller frees.
 */
static char *
make_hash(const char *pass)
{
	static const char	 set[] =
	    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	static const char	 pre[] = "$6$rounds=" INSTALL_HASH_ROUNDS_S "$";
	struct crypt_data	*cd;
	unsigned char		 rnd[16];
	char			 salt[sizeof(pre) - 1 + sizeof(rnd) + 1];
	const char		*h;
	char			*out = NULL;
	size_t			 i;

	if (getentropy(rnd, sizeof(rnd)) != 0) {
		warn("getentropy");
		return (NULL);
	}
	(void)memcpy(salt, pre, sizeof(pre) - 1);
	for (i = 0; i < sizeof(rnd); i++)
		salt[sizeof(pre) - 1 + i] = set[rnd[i] % (sizeof(set) - 1)];
	salt[sizeof(salt) - 1] = '\0';
	if ((cd = calloc(1, sizeof(*cd))) == NULL)
		err(1, "calloc");
	h = crypt_r(pass, salt, cd);
	if (h == NULL || h[0] != '$')
		warnx("byol: crypt failed");
	else if ((out = strdup(h)) == NULL)
		err(1, "strdup");
	explicit_bzero(cd, sizeof(*cd));
	free(cd);
	return (out);
}

/*
 * The LUKS passphrase is never in the answer file (a fleet artifact must
 * carry no secret), nor in argv or the environment, which every child
 * forked later -- root-run, network-fetched package scripts among them
 * -- would inherit: it is the first line of --passphrase-file, without
 * its CR/LF (a CRLF file must not bake a stray byte into the keyslot).
 * NULL for an empty one: the FDE is never keyed on nothing.  Caller wipes
 * and frees.
 */
static char *
read_passphrase(const char *file)
{
	char	*buf, *p = NULL;
	size_t	 n;

	if ((buf = appliance_passfile("--passphrase-file", file)) == NULL)
		return (NULL);
	n = strcspn(buf, "\n");
	while (n > 0 && buf[n - 1] == '\r')
		n--;
	if (n > 0 && (p = strndup(buf, n)) == NULL)
		err(1, "strndup");
	appliance_passfile_free(buf);
	return (p);
}

/*
 * A restore's place secret, the store restore step's stdin: the place's
 * password, a line; from file (--place-passwords: its first line), or
 * asked at a terminal.  The place, a directory, is parsed whole first
 * (place_dir_parse), before a disk is touched.  The line, locked, the
 * caller's to wipe; or NULL said.
 */
static char *
restore_secrets(const struct install_answer *ans, const char *file,
    int batch, int dry)
{
	char		 addr[KEYS_PLACE_ADDR_MAX];
	char		*buf = NULL, *pass = NULL, *out = NULL;
	const char	*why;

	if (place_dir_parse(ans->restore, "", addr, sizeof(addr), &why) != 0) {
		warnx("restore: %s: %s", ans->restore, why);
		return (NULL);
	}
	/* A dry run checks the place, and needs no secret. */
	if (dry)
		return (strdup("<place>\n"));
	if (file != NULL) {
		if ((buf = appliance_passfile("--place-passwords", file)) ==
		    NULL)
			return (NULL);
		if ((pass = strndup(buf, strcspn(buf, "\n"))) == NULL)
			err(1, "strndup");
		appliance_passfile_free(buf);
	} else if (!batch && isatty(STDIN_FILENO))
		pass = ask_secret("Password of the backup place? (will not "
		    "echo)");
	if (pass == NULL || pass[0] == '\0')
		warnx("restore: no place password (--place-passwords, or at "
		    "terminal)");
	else if (asprintf(&out, "%s\n", pass) < 0)
		out = NULL;
	else if (mlock(out, strlen(out) + 1) != 0)
		warn("mlock place password");
	wipe_free(&pass);
	return (out);
}

/*
 * byol's tree from the release rel, as fill byol copies it: its launcher
 * marker there (the walk's root), and the compositor; with sessions, the
 * worlds' repo and the VM kernels their roots are filled from, as a
 * world's.  0, or -1 said.
 */
static int
byol_release_why(const char *rel, int sessions)
{
	static const char *const	need[] = { "kernel/TREE",
	    "build/bin/swm-wl/swm-wl" };
	char				 p[PATH_MAX];
	size_t				 i;

	for (i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/" APPLIANCE_BYOL_NAME "/%s",
		    rel, need[i]);
		if (access(p, R_OK) != 0) {
			warn("%s: byol's tree from release", p);
			return (-1);
		}
	}
	if (!sessions)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/" APPLIANCE_REPO_NAME, rel);
	if (repo_is(p) != 0) {
		warnx("%s: worlds' repo is not there, for sessions' "
		    "roots", p);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/" APPLIANCE_KERNELS_NAME, rel);
	if (kernels_is(p) != 0) {
		warnx("%s: VM kernels are not there, for sessions' "
		    "roots", p);
		return (-1);
	}
	return (0);
}

/*
 * A pinned random (v4) UUID: the LUKS container's, so the kernel cmdline
 * can name it without depending on a value cryptsetup produced -- and so
 * it can later be the keys.wrap binding id -- and the root xfs's, the
 * swap's and the backup disk's.  Caller frees.
 */
static char *
gen_uuid(void)
{
	uint8_t	b[16];
	char	*u;

	if (getentropy(b, sizeof(b)) != 0)
		return (NULL);
	b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);		/* version 4 */
	b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);		/* variant 1 */
	if (asprintf(&u,
	    "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
	    "%02x%02x%02x%02x%02x%02x",
	    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
	    b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]) == -1)
		return (NULL);
	return (u);
}

/*
 * The machine's firmware (firmware.h), fetched once the passwords are in;
 * then the disk laid out again, the ESP sized for it, and the plan made
 * again.  0, or -1 said.
 */
static int
machine_firmware(const struct install_answer *ans,
    const struct appliance_target *t, struct appliance *a,
    const struct appliance_calls *c, struct plan *p)
{
	if (firmware_collect(ans->repo, &a->fw, &a->in.fw_len) != 0) {
		warnx("firmware: not collected; stopped");
		return (-1);
	}
	a->in.fw = a->fw;
	plan_free(p);
	return (appliance_layout(ans, t, a) != 0 ||
	    plan_appliance(t->disk, &a->layout, c, p) != 0 ? -1 : 0);
}

/*
 * The plan's backup disk through the gates the disk passes (a whole disk,
 * not the stick, not in use, one with data only with force: the same
 * confirm or erase = yes), a USB disk as F11's p takes one (the monitor
 * finds a place on USB alone; a loop, a test's), never the install disk.
 * Its /dev path, or NULL said.
 */
static char *
backup_resolve(const struct install_answer *ans, const char *disk, int force,
    const char *sysroot, const char *devroot)
{
	char	*b;

	if ((b = disk_resolve(ans->backup_disk, force, sysroot,
	    sysroot != NULL ? "/dev/null" : NULL, devroot)) == NULL)
		return (NULL);
	if (strcmp(b, disk) == 0)
		warnx("backup_disk %s: install disk", b);
	else if (!disk_usb(sysroot, b) && !disk_is_loop(b))
		warnx("backup_disk %s: not USB", b);
	else
		return (b);
	free(b);
	return (NULL);
}

/*
 * The disk an install may write: a loop device unless allow_real
 * (death-proofing: a rule that resolved to a real disk cannot destroy it
 * by accident), never a test fixture's (sysroot), as root, a block
 * device; the backup disk's the same.  0, or -1, said when say.
 */
static int
install_gates(const char *disk, const char *backup, int allow_real,
    const char *sysroot, int say)
{
	if (!allow_real && (!disk_is_loop(disk) || (backup != NULL &&
	    !disk_is_loop(backup)))) {
		if (say) {
			warnx("refusing to install to %s: it is not loop "
			    "device.", disk_is_loop(disk) ? backup : disk);
			warnx("test against file (losetup -fP), or pass "
			    "--allow-real-disk to install to real disk on "
			    "purpose.");
		}
	} else if (sysroot != NULL) {
		/* Refused before the root check: a test without root sees it. */
		if (say)
			warnx("-S names test fixture: nothing is executed");
	} else if (geteuid() != 0) {
		/* The plan partitions and formats a disk; that needs root. */
		if (say)
			warnx("install must run as root (it partitions %s)",
			    disk);
	} else if (!disk_is_block(disk) || (backup != NULL &&
	    !disk_is_block(backup))) {
		if (say)
			warnx("refusing to install to %s: not block device",
			    disk_is_block(disk) ? backup : disk);
	} else
		return (0);
	return (-1);
}

/*
 * One root's packages resolved by tool's fill check on scratch: kind
 * "byol" or "root", its sets and apps, from repo and own.  What fails is
 * said as fill check says it, "missing <package>" or "error <xbps's last
 * line>", its bytes printable.  0, or -1 said.
 */
static int
packages_root(const char *tool, const char *repo, const char *own,
    const char *scratch, const char *kind, const char *name,
    const char *sets, const char *apps)
{
	const char *const	av[] = { tool, "fill", "check", repo, own,
	    scratch, kind, sets, apps != NULL ? apps : "", NULL };
	char			out[PATH_MAX], why[256] = "", *c;
	FILE			*f;

	if (sets == NULL)
		return (0);
	if (snprintf(out, sizeof(out), "%s/missing", scratch) >=
	    (int)sizeof(out)) {
		warnx("%s: too long", scratch);
		return (-1);
	}
	if (run_tool_out("packages", av, NULL, out) == 0)
		return (0);
	if ((f = fopen(out, "re")) != NULL) {
		if (fgets(why, sizeof(why), f) == NULL)
			why[0] = '\0';
		why[strcspn(why, "\n")] = '\0';
		(void)fclose(f);
	}
	for (c = why; *c != '\0'; c++)
		if (!isprint((unsigned char)*c))
			*c = '?';
	if (strncmp(why, "missing ", 8) == 0)
		warnx("packages: %s: %s not in repository; nothing written",
		    name, why + 8);
	else if (strncmp(why, "error ", 6) == 0)
		warnx("packages: %s: %s; nothing written", name, why + 6);
	else
		warnx("packages: %s: not checked; nothing written", name);
	return (-1);
}

/*
 * Every root's packages the plan names, resolved against its repository
 * before the disk is touched: byol's own and its sessions', or each
 * world's and each VM session's.  A package no repository has would
 * fail the install halfway, its disk erased.  0, or -1 said.
 */
static int
packages_check(const struct install_answer *a, const char *tool,
    const char *rel, int byol)
{
	const struct install_shape_def	*d;
	const struct install_shape	*sh;
	char	scratch[] = "/tmp/swm-packages.XXXXXX", *own;
	size_t	i;
	int	rc = -1;

	if (asprintf(&own, "%s/" APPLIANCE_REPO_NAME, rel) < 0) {
		warn("asprintf");
		return (-1);
	}
	if (mkdtemp(scratch) == NULL) {
		warn("%s", scratch);
		free(own);
		return (-1);
	}
	if (byol) {
		if (packages_root(tool, a->repo, "", scratch, "byol", "byol",
		    a->packages, "") != 0)
			goto out;
		for (i = 0; i < a->nsession; i++)
			if (packages_root(tool, a->repo, own, scratch, "root",
			    a->session[i].name, a->session[i].packages,
			    a->session[i].apps) != 0)
				goto out;
	} else {
		for (i = 0; i < a->nworld; i++)
			if (packages_root(tool, a->repo, own, scratch, "root",
			    a->world[i].name, a->world[i].packages,
			    a->world[i].apps) != 0)
				goto out;
		for (i = 0; i < a->nvm; i++)
			if (packages_root(tool, a->repo, own, scratch, "root",
			    a->vm[i].name, a->vm[i].packages,
			    a->vm[i].apps) != 0)
				goto out;
	}
	/* Each disposable a session lists: its root's packages. */
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++) {
		if (!answer_shape_listed(a, d->name))
			continue;
		sh = answer_shape(a, d->name);
		if (packages_root(tool, a->repo, own, scratch, "root", d->name,
		    sh->packages, sh->apps) != 0)
			goto out;
	}
	rc = 0;
out:
	if (fill_dir_gone(scratch) != 0)
		warnx("%s: not removed", scratch);
	free(own);
	return (rc);
}

/*
 * The box's sysfs: the machine's on a real disk; under a fixture (-S)
 * or on a loop device (a test) SWM_SYS's alone, said, or none.  A loop
 * device is an image for another box, or a test: this box is not its box,
 * so with no SWM_SYS none is read.
 */
static const char *
box_sys(const char *sysroot, const char *disk)
{
	if (sysroot == NULL && !disk_is_loop(disk))
		return ("/sys");
	if (getenv("SWM_SYS") != NULL)
		warnx("SWM_SYS: test hook: the box is read from %s",
		    getenv("SWM_SYS"));
	return (getenv("SWM_SYS"));
}

/*
 * A dom0 on a box (sysfs sys) with no IOMMU: refused, said, -1
 * (a device's DMA would reach its memory).  0 for byol, or with no
 * box to read.
 */
static int
iommu_refused(const struct install_answer *a, const char *sys)
{
	if (strcmp(a->base, "dom0") != 0 || sys == NULL || sys_iommu(sys))
		return (0);
	warnx("base = dom0: no IOMMU; turn on VT-d or AMD-Vi in firmware");
	return (-1);
}

int
cmd_install(int argc, char **argv)
{
	struct install_answer	 ans;
	struct appliance	 app;
	struct appliance_target	 t;
	struct appliance_calls	 calls;
	struct plan		 plan;
	char			 what[160];
	const char		*target, *passfile = NULL, *sysroot = NULL;
	const char		*wpassfile = NULL, *logpath = NULL;
	const char		*placefile = NULL, *why;
	const char		*boxsys;
	char			*placepw = NULL;
	const char		*devroot = NULL;
	char			*disk = NULL, *passphrase = NULL;
	char			*luks_uuid = NULL, *rel = NULL, *self = NULL;
	char			*swap_uuid = NULL, *root_uuid = NULL, esp_id[9];
	uint8_t			 esp_b[4];
	char			*backup = NULL, *backup_uuid = NULL;
	unsigned long		 swap_mib = 0;
	char			*conf = NULL;
	int			 dry = 0, force = 0, allow_real = 0, batch = 0, i = 1;
	int			 which = 0;
	int			 byol, have_plan = 0, worlds, fwlater = 0;
	int			 rc = INSTALL_EXIT_UNWRITTEN;
	int			 diskfd = -1, logfd = -1, backupfd = -1;
	unsigned long long	 diskseq = 0, backupseq = 0;

	memset(&app, 0, sizeof(app));
	memset(&t, 0, sizeof(t));
	/*
	 * What the install lays down has the modes it gives, not its caller's
	 * umask: 022, which only ever takes bits away (a 0600 file stays so).
	 * Set once, here, for the whole tree the install runs -- the plan's
	 * tools, provision and each image's fill (swmtool fill), and
	 * the scripts and xbps it runs -- which inherits it: under a 077 one
	 * every directory they made was closed to the session's uid.
	 */
	(void)umask(022);

	for (; i < argc; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = 1;
		else if (strcmp(argv[i], "--which-disk") == 0)
			which = 1;	/* the disk the gates pass, and stop */
		else if (strcmp(argv[i], "--force") == 0)
			force = 1;
		else if (strcmp(argv[i], "--allow-real-disk") == 0)
			allow_real = 1;
		else if (strcmp(argv[i], "--batch") == 0)
			batch = 1;	/* never ask: an unattended install */
		else if (strcmp(argv[i], "--passphrase-file") == 0) {
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			passfile = argv[++i];
		} else if (strcmp(argv[i], "--place-passwords") == 0) {
			/* A restore's place: its password, an SMB account's. */
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			placefile = argv[++i];
		} else if (strcmp(argv[i], "--passwords") == 0) {
			/* The world passwords: "username password" lines. */
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			wpassfile = argv[++i];
		} else if (strcmp(argv[i], "--log") == 0) {
			/* The tools' output: this file, not the screen. */
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			logpath = argv[++i];
		} else if (strcmp(argv[i], "-S") == 0) {
			/* A fixture sysfs, for the tests: never executes. */
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			sysroot = argv[++i];
		} else if (strcmp(argv[i], "-D") == 0) {
			/* The fixture's /dev, its by-id links: with -S. */
			if (i + 1 >= argc) {
				install_usage();
				return (2);
			}
			devroot = argv[++i];
		} else
			break;
	}
	if (argc - i != 1 || (dry && which) || (devroot != NULL &&
	    sysroot == NULL)) {
		install_usage();
		return (2);
	}

	/*
	 * Never dump core: the password hash is in memory on EVERY install
	 * (encrypted or not), so this must be unconditional and before the
	 * answer -- with its hash -- is parsed.  It also makes the process's
	 * /proc entries root-only.
	 */
	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

	if (answer_parse(argv[i], &ans) != 0)
		return (INSTALL_EXIT_UNWRITTEN);

	/*
	 * What no plan lays down yet, refused rather than dropped: a static
	 * address is written nowhere.  Installing without it would give a
	 * system with no network and say it worked.
	 */
	if (strcmp(ans.network, "static") == 0) {
		warnx("%s: network = static: this install does not lay that "
		    "down yet", argv[i]);
		answer_free(&ans);
		return (INSTALL_EXIT_UNWRITTEN);
	}
	/* A keys.wrap names its layout: one the boot reads passwords in. */
	if (answer_console(ans.keyboard) == NULL) {
		warnx("%s: keyboard = %s: not a layout the boot reads", argv[i],
		    ans.keyboard);
		answer_free(&ans);
		return (INSTALL_EXIT_UNWRITTEN);
	}
	/* A dom0 with worlds is the appliance: its own plan (plan_appliance). */
	worlds = ans.nworld > 0;
	if (wpassfile != NULL && !worlds) {
		warnx("--passwords: answer has no worlds");
		answer_free(&ans);
		return (2);
	}

	/* erase = yes is the plan's own --force. */
	if (strcmp(ans.erase, "yes") == 0)
		force = 1;

	/*
	 * --which-disk: the disk the plan names, through every gate the
	 * install's own resolve passes, on stdout; nothing else read or
	 * written.  The media shows and confirms it before an install.
	 */
	if (which) {
		if ((disk = disk_resolve(ans.disk, force, sysroot,
		    sysroot != NULL ? "/dev/null" : NULL, devroot)) == NULL ||
		    (ans.backup_disk != NULL && (backup = backup_resolve(&ans,
		    disk, force, sysroot, devroot)) == NULL) ||
		    iommu_refused(&ans, box_sys(sysroot, disk)) != 0)
			goto out;
		printf("%s\n", disk);
		if (backup != NULL)
			printf("%s\n", backup);
		rc = 0;
		goto out;
	}

	/*
	 * The tools' output to the log, opened once, here, and appended to:
	 * swmtool's own lines and questions stay on its stdout and stderr.
	 * A log that log_open refuses stops the install before the disk.
	 */
	if (logpath != NULL) {
		if ((logfd = log_open(logpath)) < 0)
			goto out;
		exec_log(logfd);
	}

	/*
	 * Resolve the disk against /sys/block, or the fixture -S names, whose
	 * disks nothing mounts (so no mounts file).  --force lifts the
	 * refusal to select a disk that already holds data.
	 */
	if ((disk = disk_resolve(ans.disk, force, sysroot,
	    sysroot != NULL ? "/dev/null" : NULL, devroot)) == NULL)
		goto out;
	/* Which disk the gates passed, by the kernel: the claim holds it. */
	diskseq = disk_seq(sysroot, disk);
	/* The backup disk the same, its erase gated as the disk's. */
	if (ans.backup_disk != NULL) {
		if ((backup = backup_resolve(&ans, disk, force, sysroot,
		    devroot)) == NULL)
			goto out;
		backupseq = disk_seq(sysroot, backup);
	}
	if (iommu_refused(&ans, boxsys = box_sys(sysroot, disk)) != 0)
		goto out;

	/*
	 * What the install lays down from: the release beside this binary
	 * (the stub, the signed image, its key and keymap, the agent, byol's
	 * tree) and the fill this binary is.  SWM_TARGET, SWM_RELEASE and
	 * SWM_FILL are test hooks, honoured on a loop device only (the test
	 * path), and said aloud when they are: a real-disk install runs as
	 * root and must not let an inherited environment aim it elsewhere.
	 */
	target = INSTALL_TARGET;
	rel = exe_near("../release");
	self = exe_near(NULL);
	if (disk_is_loop(disk)) {
		if (getenv("SWM_TARGET") != NULL)
			target = getenv("SWM_TARGET");
		if (getenv("SWM_RELEASE") != NULL) {
			free(rel);
			rel = strdup(getenv("SWM_RELEASE"));
			warnx("SWM_RELEASE: test hook: release from %s",
			    rel != NULL ? rel : "?");
		}
		if (getenv("SWM_FILL") != NULL) {
			free(self);
			self = strdup(getenv("SWM_FILL"));
			warnx("SWM_FILL: test hook: every root filled by %s",
			    self != NULL ? self : "?");
		}
	}
	if (rel == NULL || self == NULL) {
		warnx("no release directory beside swmtool, or no swmtool");
		goto out;
	}
	/*
	 * What needs no secret, checked before any is asked or the phone
	 * offered codes, on a disk the gates will pass (they say why not
	 * after the passwords, which a test without root checks): byol's
	 * tree in the release (with none the install would erase the disk
	 * and then fail), and every package the plan names in its
	 * repository (one missing would fail the fill with the disk erased).
	 */
	if (!dry && install_gates(disk, backup, allow_real, sysroot, 0) == 0 &&
	    ((!worlds && byol_release_why(rel, ans.nsession > 0) != 0) ||
	    packages_check(&ans, self, rel, !worlds) != 0))
		goto out;

	/*
	 * byol is always encrypted, by its one password: the login's, its
	 * boot's and the disk's.  The password comes out of band (never the
	 * answer file): asked at the terminal as a dom0's, or handed in.  A
	 * plan's password_hash, if any, must be of it; with none, install
	 * makes the login's hash.  And a pinned LUKS uuid.
	 */
	byol = !worlds;
	/*
	 * byol's swap, as a dom0's (appliance_swap_mib), and the root room
	 * beside it, before anything is asked: a disk too small for it asks
	 * a smaller swap.  A size not read (0) is no disk: the gates below
	 * refuse it.
	 */
	if (byol) {
		unsigned long long	size = disk_bytes(sysroot, disk);

		swap_mib = appliance_swap_mib(ans.swap, appliance_ram());
		if (!dry && size != 0 && appliance_room(disk, size,
		    INSTALL_BYOL_ESP_MIB, swap_mib, INSTALL_BYOL_ROOT_MIN,
		    "root") != 0)
			goto out;
	}
	if (byol && dry) {
		/*
		 * A dry run touches no disk and must not require the real
		 * secret; placeholders let the plan render its steps.
		 */
		if ((passphrase = strdup("<passphrase>")) == NULL ||
		    (ans.password_hash == NULL &&
		    (ans.password_hash = strdup("<hash>")) == NULL) ||
		    (ans.user == NULL && (ans.user = strdup("<user>")) == NULL))
			err(1, "strdup");
	} else if (byol) {
		if (passfile != NULL)
			passphrase = read_passphrase(passfile);
		/*
		 * The login user and its password together, at the end: a
		 * plan with no user has it asked here, beside the password.
		 */
		if (ans.user == NULL) {
			if (batch || !isatty(STDIN_FILENO)) {
				warnx("byol: no user");
				goto out;
			}
			if ((ans.user = ask_valid("Login username?", "swm",
			    "user", 0)) == NULL)
				goto out;
		}
		/* None handed in: asked at the terminal (the media's). */
		if (passphrase == NULL && passfile == NULL && !batch &&
		    isatty(STDIN_FILENO)) {
			appliance_altgr_note(ans.keyboard);
			if ((passphrase = ask_passphrase(ans.user,
			    ans.password_hash, ans.keyboard)) == NULL) {
				warnx("byol: no password given");
				goto out;
			}
		}
		if (passphrase == NULL) {
			warnx("byol: no password supplied "
			    "(--passphrase-file, or at terminal)");
			goto out;
		}
		if (ans.password_hash != NULL &&
		    !pass_is_hash(passphrase, ans.password_hash)) {
			warnx("byol: password: not password_hash's");
			goto out;
		}
		if ((why = provision_pass_bad(passphrase, ans.keyboard)) !=
		    NULL) {
			/* byol's boot stub types it (swmtool preboot make). */
			warnx("PASSWORD: %s", why);
			goto out;
		}
		provision_pass_weak(passphrase);
		/* Keep it off swap for its brief life (best effort). */
		if (mlock(passphrase, strlen(passphrase) + 1) != 0)
			warn("mlock passphrase");
		if (ans.password_hash == NULL &&
		    (ans.password_hash = make_hash(passphrase)) == NULL)
			goto out;
	}
	/* A restore's place secrets: its address checked, before a disk. */
	if (byol && ans.restore != NULL && (placepw = restore_secrets(&ans,
	    placefile, batch, dry)) == NULL)
		goto out;
	if (byol && (luks_uuid = gen_uuid()) == NULL) {
		warnx("could not generate LUKS uuid");
		goto out;
	}
	if (byol && swap_mib != 0 && (swap_uuid = gen_uuid()) == NULL) {
		warnx("could not generate swap's uuid");
		goto out;
	}
	if (byol) {
		/* The root xfs's UUID and the ESP's volume id, pinned. */
		if ((root_uuid = gen_uuid()) == NULL ||
		    getentropy(esp_b, sizeof(esp_b)) != 0) {
			warnx("could not generate filesystems' ids");
			goto out;
		}
		(void)snprintf(esp_id, sizeof(esp_id), "%02x%02x%02x%02x",
		    esp_b[0], esp_b[1], esp_b[2], esp_b[3]);
	}

	if (worlds) {
		/* The appliance: the worlds made into provision's input. */
		const char	*nics;
		size_t		 dv;
		int		 ok, n;

		/*
		 * The machine's firmware (firmware.h): fetched once the
		 * passwords are in (machine_firmware); a dry run fetches
		 * nothing.  On a loop device (a test) only SWM_FIRMWARE, a
		 * plaintext ready made, said.
		 */
		if (dry)
			printf("firmware: fetched from %s at install\n",
			    ans.repo);
		else if (disk_is_loop(disk)) {
			if (getenv("SWM_FIRMWARE") != NULL) {
				warnx("SWM_FIRMWARE: test hook: firmware "
				    "from %s", getenv("SWM_FIRMWARE"));
				app.fw = fw_file(getenv("SWM_FIRMWARE"),
				    &app.in.fw_len);
			}
		} else
			fwlater = 1;
		app.in.fw = app.fw;
		/*
		 * The NICs with no ROM image, recorded as approved: the
		 * box's (box_sys); a dry run records none.
		 */
		nics = dry ? NULL : boxsys;
		if (nics != NULL && (n = gpu_rom_bare(nics, app.nic,
		    GPU_ROM_BARE_MAX)) > 0) {
			app.in.nic = app.nic;
			app.in.nnic = (size_t)n;
		}
		t.disk = disk;
		t.disk_bytes = disk_bytes(sysroot, disk);
		t.ram_bytes = appliance_ram();
		t.esp = target;
		t.fill = self;
		/* The backup disk's xfs: a new UUID, its place's address. */
		if (backup != NULL) {
			if ((backup_uuid = gen_uuid()) == NULL) {
				warnx("backup_disk: no uuid");
				goto out;
			}
			t.backup = backup;
			t.backup_uuid = backup_uuid;
		}
		/*
		 * The devices the plan approves (nic_allow, rom_approve), held
		 * to this box's before the disk is touched; a dry run says.
		 */
		ok = appliance_media(rel, &app.media) == 0 &&
		    appliance_compute(&ans, &t, &app) == 0 && (dry ||
		    appliance_approvals(&ans, nics != NULL ? nics : "/sys",
		    app.media.kernels, (uint64_t)app.in.stamp.tv_sec,
		    &app) == 0);
		if (!ok)
			goto out;
		for (dv = 0; dry && dv < ans.nnic_allow; dv++)
			printf("NIC %s: allowed at install\n",
			    ans.nic_allow[dv].addr);
		for (dv = 0; dry && dv < ans.nrom_approve; dv++)
			printf("ROM %s: approved at install\n",
			    ans.rom_approve[dv].addr);
		(void)snprintf(what, sizeof(what), "Boot loader, %zu worlds, "
		    "%zu images", app.in.nworld, app.in.nimage);
		calls.shred = appliance_shred;
		calls.parts = appliance_parts;
		calls.laydown = appliance_laydown;
		calls.arg = &app;
		calls.what = what;
		if (plan_appliance(disk, &app.layout, &calls, &plan) != 0)
			goto out;
	} else {
		/*
		 * byol: its root filled from the release's byol tree.  A
		 * plan's TPM on a box with none is refused before the disk
		 * is touched; a test's loop device has none to look at.
		 */
		if (strcmp(ans.tpm, "no") != 0 && !dry &&
		    !disk_is_loop(disk) && access(INSTALL_TPM_ACPI, F_OK) != 0) {
			warnx("plan says tpm = %s, and this box has no "
			    "TPM 2.0 (" INSTALL_TPM_ACPI ")", ans.tpm);
			goto out;
		}
		if ((conf = appliance_byol_conf(&ans)) == NULL ||
		    plan_compute(&ans, disk, target, self, rel, conf,
		    passphrase, placepw, luks_uuid, root_uuid, esp_id, swap_mib,
		    swap_uuid, &plan) != 0)
			goto out;
	}
	have_plan = 1;

	/*
	 * plan_compute has copied every secret it needs into the steps, so the
	 * originals are done -- wipe them now, not at cleanup.  The step copies
	 * are wiped by plan_execute the instant each is consumed.
	 */
	wipe_free(&passphrase);
	wipe_free(&placepw);		/* copied into its step too */
	if (ans.password_hash != NULL) {
		explicit_bzero(ans.password_hash, strlen(ans.password_hash));
		free(ans.password_hash);
		ans.password_hash = NULL;
	}

	if (dry) {
		plan_render(&plan, stdout);
		rc = 0;
	} else if (install_gates(disk, backup, allow_real, sysroot, 1) != 0) {
		/* Said: the disk this install may not write. */
	} else if (worlds && (appliance_passwords(&app, wpassfile, batch) != 0 ||
	    (fwlater && machine_firmware(&ans, &t, &app, &calls, &plan) != 0) ||
	    provision_check(&app.in) != 0 ||
	    appliance_totp(&app, batch) != 0)) {
		/*
		 * The world passwords, from --passwords or asked, never the
		 * answer file; then the machine's firmware; and everything
		 * provision will check, checked now, before the disk is
		 * claimed or touched.  Last, dom0's TOTP codes offered: the
		 * phone takes them and the TPM seals them now, so provision
		 * lays them with keys.wrap.
		 */
	} else if ((diskfd = disk_claim(disk, diskseq, worlds ?
	    DISK_CLAIM_LOCK : 0)) < 0 ||
	    (backup != NULL && (backupfd = disk_claim(backup, backupseq,
	    0)) < 0)) {
		/*
		 * Not the disk the gates passed, or the kernel holds it: in
		 * use in a way sysfs did not show.  Claimed last, just before
		 * it is written, and held until the install ends; the
		 * appliance's locked too, so udev leaves it be -- byol's not,
		 * since its boot finds its root through udev's links.  The
		 * backup disk held too, plain: its xfs is made by name.
		 */
	} else {
		/* From here the disk is written: a failure is a 1. */
		app.diskfd = diskfd;
		rc = 1;
		if (plan_execute(&plan) == 0)
			rc = 0;
	}

out:
	/* plan_free backstop-wipes any secret step input a dry/failed run left. */
	if (have_plan)
		plan_free(&plan);
	free(disk);
	free(rel);
	free(self);
	free(conf);
	wipe_free(&passphrase);		/* only set if we goto'd before the wipe */
	wipe_free(&placepw);
	free(luks_uuid);
	free(swap_uuid);
	free(root_uuid);
	free(backup);
	free(backup_uuid);
	if (diskfd >= 0)
		(void)close(diskfd);	/* the disk, held to here */
	if (backupfd >= 0)
		(void)close(backupfd);	/* the backup disk, the same */
	if (logfd >= 0) {
		exec_log(-1);
		(void)close(logfd);
	}
	appliance_free(&app);	/* wipes the world passwords */
	answer_free(&ans);
	return (rc);
}
