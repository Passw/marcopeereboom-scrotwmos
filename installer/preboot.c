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
 * swmtool preboot: the keys of byol's boot stub (bin/swmstub/byolstub.c).
 *
 *	swmtool preboot make <esp> <user> <luks-device>
 *	swmtool preboot passwd [--esp <dir>] [--luks <dev>] <user>
 *
 * The disk's passphrase on stdin, its first line.  A new master; a new
 * disk key, 64 random bytes, added to the LUKS device as a keyslot (by
 * cryptsetup, the key on a pipe, never in a file); then on the ESP, in
 * <esp>/EFI/scrotwmos: keys.wrap, two slots of the master, (user,
 * passphrase) and (rescue, passphrase), and the disk key sealed under
 * the master (KEYS_BLOB_DISK).  The keyslot first: a failed one leaves
 * the ESP as it was.  The passphrase's own keyslot stays: dracut asks
 * for it when the stub's key does not open the root.
 *
 * passwd changes the password, on the box, as root: both slots of
 * keys.wrap (the master is the same, nothing is encrypted again) and the
 * root's LUKS passphrase, so dracut's question takes the same one.  It
 * asks the password now and the new one twice (or reads three lines).
 * The ESP is /boot/efi, the LUKS device the one /etc/kernel/cmdline's
 * rd.luks.uuid names.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "install.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/timingsafe.h"
#include "lib/libkeys/keys.h"

#define PREBOOT_DIR	"EFI/scrotwmos"
#define PREBOOT_PASS_MAX	KEYS_WORLD_PASS_MAX

static void
preboot_usage(void)
{
	fprintf(stderr, "usage: swmtool preboot make <esp> <user> "
	    "<luks-device>\n"
	    "       (the disk's passphrase on stdin)\n"
	    "       swmtool preboot passwd [--esp <dir>] [--luks <dev>] "
	    "<user>\n");
}

/* The passphrase: stdin's first line, without its newline. */
static int
read_pass(char pass[PREBOOT_PASS_MAX + 2])
{
	size_t	n;

	if (fgets(pass, PREBOOT_PASS_MAX + 2, stdin) == NULL) {
		warnx("preboot: no passphrase on stdin");
		return (-1);
	}
	n = strcspn(pass, "\n");
	if (pass[n] != '\n' && !feof(stdin)) {
		warnx("preboot: the passphrase is longer than %d bytes",
		    PREBOOT_PASS_MAX);
		return (-1);
	}
	pass[n] = '\0';
	if (n == 0) {
		warnx("preboot: the passphrase is empty");
		return (-1);
	}
	for (; n > 0; n--)
		if (!keys_typeable((unsigned char)pass[n - 1])) {
			/*
			 * The stub reads printable ASCII only: a passphrase
			 * it cannot type would never open keys.wrap.
			 */
			warnx("preboot: the passphrase has a byte the boot "
			    "prompt cannot type (printable ASCII only)");
			return (-1);
		}
	return (0);
}

/* write all of buf to fd; 0 or -1 */
static int
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t	*p = buf;
	ssize_t		 w;

	while (len > 0) {
		if ((w = write(fd, p, len)) < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += w;
		len -= (size_t)w;
	}
	return (0);
}

/*
 * cryptsetup, argv after its name, with two secrets on pipes, fd 3 and
 * fd 4, which argv names as /dev/fd/3 and /dev/fd/4: never argv, never a
 * file.  A key file is its bytes, no newline: a passphrase given so is
 * the one typed.  Its stdin is empty.  0, or -1.
 */
static int
cryptsetup_fds(const char *const *argv, const void *a, size_t alen,
    const void *b, size_t blen)
{
	int	p3[2], p4[2], nul, st;
	pid_t	pid;

	if (pipe(p3) != 0 || pipe(p4) != 0) {
		warn("preboot: pipe");
		return (-1);
	}
	if ((pid = fork()) == -1) {
		warn("preboot: fork");
		return (-1);
	}
	if (pid == 0) {
		if ((nul = open("/dev/null", O_RDONLY)) == -1 ||
		    dup2(nul, STDIN_FILENO) == -1 || dup2(p3[0], 3) == -1 ||
		    dup2(p4[0], 4) == -1)
			_exit(127);
		closefrom(5);
		execvp("cryptsetup", (char *const *)argv);
		_exit(127);
	}
	close(p3[0]);
	close(p4[0]);
	if (write_all(p3[1], a, alen) != 0 || write_all(p4[1], b, blen) != 0)
		warn("preboot: write to cryptsetup");
	close(p3[1]);
	close(p4[1]);
	while (waitpid(pid, &st, 0) == -1)
		if (errno != EINTR) {
			warn("preboot: waitpid");
			return (-1);
		}
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		warnx("preboot: cryptsetup %s failed", argv[1]);
		return (-1);
	}
	return (0);
}

/*
 * The disk key as a keyslot of dev, the passphrase opening it.  A random
 * 64-byte key needs no slow KDF: pbkdf2 at its floor, so the boot opens
 * the root at once.
 */
static int
add_keyslot(const char *dev, const char *pass,
    const uint8_t key[KEYS_DISK_KEY_LEN])
{
	const char *const argv[] = { "cryptsetup", "luksAddKey",
	    "--batch-mode", "--pbkdf", "pbkdf2", "--pbkdf-force-iterations",
	    "1000", "--key-file", "/dev/fd/3", dev, "/dev/fd/4", NULL };

	return (cryptsetup_fds(argv, pass, strlen(pass), key,
	    KEYS_DISK_KEY_LEN));
}

/* dir/name, written whole as name.new and renamed in. */
static int
put_file(int dirfd, const char *name, const void *buf, size_t len)
{
	char	tmp[NAME_MAX + 1];
	int	fd;

	if ((size_t)snprintf(tmp, sizeof(tmp), "%s.new", name) >=
	    sizeof(tmp))
		return (-1);
	if ((fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_TRUNC |
	    O_CLOEXEC, 0600)) == -1) {
		warn("preboot: %s", tmp);
		return (-1);
	}
	if (write_all(fd, buf, len) != 0 || fsync(fd) != 0) {
		warn("preboot: %s", tmp);
		close(fd);
		(void)unlinkat(dirfd, tmp, 0);
		return (-1);
	}
	close(fd);
	if (renameat(dirfd, tmp, dirfd, name) != 0) {
		warn("preboot: %s", name);
		(void)unlinkat(dirfd, tmp, 0);
		return (-1);
	}
	return (0);
}

static int
preboot_make(const char *esp, const char *user, const char *dev)
{
	struct keys_wrap kw;
	char		 pass[PREBOOT_PASS_MAX + 2];
	char		 path[PATH_MAX], name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t		 master[KEYS_MASTER_LEN], disk[KEYS_DISK_KEY_LEN];
	uint8_t		 id[KEYS_ID_LEN];
	uint8_t		 wrap[KEYS_WRAP_WIRE_LEN];
	uint8_t		 blob[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	size_t		 wlen, blen, i;
	int		 dirfd = -1, rc = -1;

	if (strcmp(user, KEYS_RESCUE_USER) == 0 || *user == '\0' ||
	    strlen(user) > KEYS_WORLD_USER_MAX) {
		warnx("preboot: %s: not a login name the prompt can take",
		    user);
		return (-1);
	}
	for (i = 0; user[i] != '\0'; i++)
		if (!keys_typeable((unsigned char)user[i])) {
			warnx("preboot: %s: not printable ASCII", user);
			return (-1);
		}
	if (mlock(pass, sizeof(pass)) != 0 || mlock(master,
	    sizeof(master)) != 0 || mlock(disk, sizeof(disk)) != 0)
		warn("preboot: mlock");	/* on: the box may lack the limit */
	if (read_pass(pass) != 0)
		goto out;
	if (keys_gen_master(master) != 0 ||
	    keys_random(disk, sizeof(disk)) != 0 ||
	    keys_random(id, sizeof(id)) != 0) {
		warnx("preboot: no randomness");
		goto out;
	}
	keys_init(&kw);
	if (keys_set_id(&kw, id, sizeof(id)) != 0 ||
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, user, pass,
	    0) < 0 ||
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, KEYS_RESCUE_USER,
	    pass, 0) < 0 ||
	    (wlen = keys_serialize(&kw, wrap, sizeof(wrap))) == 0) {
		warnx("preboot: keys.wrap");
		goto out;
	}
	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0 ||
	    (blen = keys_blob_seal(master, name, disk, sizeof(disk), blob,
	    sizeof(blob))) == 0) {
		warnx("preboot: the disk key's blob");
		goto out;
	}
	if (add_keyslot(dev, pass, disk) != 0)
		goto out;

	if ((size_t)snprintf(path, sizeof(path), "%s/EFI", esp) >=
	    sizeof(path) || (mkdir(path, 0755) != 0 && errno != EEXIST) ||
	    (size_t)snprintf(path, sizeof(path), "%s/" PREBOOT_DIR, esp) >=
	    sizeof(path) || (mkdir(path, 0755) != 0 && errno != EEXIST) ||
	    (dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		warn("preboot: %s", path);
		goto out;
	}
	if (put_file(dirfd, name, blob, blen) != 0 ||
	    put_file(dirfd, "keys.wrap", wrap, wlen) != 0)
		goto out;
	printf("preboot: keys.wrap (%s, %s) and the disk key in %s; the "
	    "disk key is a keyslot of %s\n", user, KEYS_RESCUE_USER, path,
	    dev);
	rc = 0;
out:
	if (dirfd != -1)
		close(dirfd);
	explicit_bzero(pass, sizeof(pass));
	explicit_bzero(master, sizeof(master));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

/* A password the boot prompt can take: 1 to the most, printable ASCII. */
static int
pass_ok(const char *p)
{
	size_t	i, n = strlen(p);

	if (n == 0 || n > KEYS_WORLD_PASS_MAX)
		return (0);
	for (i = 0; i < n; i++)
		if (!keys_typeable((unsigned char)p[i]))
			return (0);
	return (1);
}

/* The LUKS device rd.luks.uuid names in /etc/kernel/cmdline, into dev. */
static int
luks_dev(char *dev, size_t cap)
{
	char	 line[4096], *u, *e;
	FILE	*f;

	if ((f = fopen("/etc/kernel/cmdline", "r")) == NULL) {
		warn("preboot: /etc/kernel/cmdline");
		return (-1);
	}
	if (fgets(line, sizeof(line), f) == NULL)
		line[0] = '\0';
	fclose(f);
	if ((u = strstr(line, "rd.luks.uuid=")) == NULL) {
		warnx("preboot: /etc/kernel/cmdline names no rd.luks.uuid; "
		    "give --luks");
		return (-1);
	}
	u += strlen("rd.luks.uuid=");
	e = u + strcspn(u, " \t\n");
	if (e == u || (size_t)snprintf(dev, cap, "/dev/disk/by-uuid/%.*s",
	    (int)(e - u), u) >= cap)
		return (-1);
	return (0);
}

static void
secret_free(char *p)
{
	if (p != NULL) {
		explicit_bzero(p, strlen(p));
		free(p);
	}
}

static int
preboot_passwd(const char *esp, const char *luks, const char *user)
{
	struct keys_wrap kw;
	char		 path[PATH_MAX], dev[PATH_MAX];
	char		*old = NULL, *n1 = NULL, *n2 = NULL;
	uint8_t		 mu[KEYS_MASTER_LEN], mr[KEYS_MASTER_LEN];
	uint8_t		 wrap[KEYS_WRAP_WIRE_LEN];
	size_t		 wlen;
	ssize_t		 r;
	int		 fd, dirfd = -1, iu, ir, rc = -1;
	const char *const argv[] = { "cryptsetup", "luksChangeKey",
	    "--batch-mode", "--key-file", "/dev/fd/3", dev, "/dev/fd/4", NULL };

	if (geteuid() != 0) {
		warnx("preboot passwd: as root (it writes the ESP and the "
		    "disk's keyslot)");
		return (-1);
	}
	if (luks != NULL) {
		if ((size_t)snprintf(dev, sizeof(dev), "%s", luks) >=
		    sizeof(dev))
			return (-1);
	} else if (luks_dev(dev, sizeof(dev)) != 0)
		return (-1);
	if ((size_t)snprintf(path, sizeof(path), "%s/" PREBOOT_DIR, esp) >=
	    sizeof(path) ||
	    (dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1 ||
	    (fd = openat(dirfd, "keys.wrap", O_RDONLY | O_CLOEXEC)) == -1) {
		warn("preboot passwd: %s/keys.wrap", path);
		goto out;
	}
	r = read(fd, wrap, sizeof(wrap));
	close(fd);
	if (r <= 0 || keys_deserialize(&kw, wrap, (size_t)r) != 0) {
		warnx("preboot passwd: %s/keys.wrap is not a keys.wrap", path);
		goto out;
	}

	if ((old = ask_secret("Password now")) == NULL)
		goto out;
	iu = keys_unwrap(&kw, user, old, mu);
	ir = keys_unwrap(&kw, KEYS_RESCUE_USER, old, mr);
	if (iu < 0 || ir < 0 || iu == ir ||
	    timingsafe_bcmp(mu, mr, sizeof(mu)) != 0) {
		warnx("preboot passwd: that is not %s's password on this box",
		    user);
		goto out;
	}
	if ((n1 = ask_secret("New password")) == NULL ||
	    (n2 = ask_secret("Again")) == NULL)
		goto out;
	if (strcmp(n1, n2) != 0) {
		warnx("preboot passwd: the two differ; nothing changed");
		goto out;
	}
	if (!pass_ok(n1)) {
		warnx("preboot passwd: 1 to %d bytes of printable ASCII, all "
		    "the boot prompt can type; nothing changed",
		    KEYS_WORLD_PASS_MAX);
		goto out;
	}
	if (keys_rewrap(&kw, (unsigned)iu, mu, user, n1, 0) != 0 ||
	    keys_rewrap(&kw, (unsigned)ir, mu, KEYS_RESCUE_USER, n1, 0) != 0 ||
	    (wlen = keys_serialize(&kw, wrap, sizeof(wrap))) == 0) {
		warnx("preboot passwd: keys.wrap");
		goto out;
	}
	/*
	 * The disk's passphrase first: when it fails, nothing changed.  When
	 * keys.wrap then fails, the boot still asks the old password and
	 * dracut the new: say so.
	 */
	if (cryptsetup_fds(argv, old, strlen(old), n1, strlen(n1)) != 0) {
		warnx("preboot passwd: the disk's passphrase did not change; "
		    "nothing changed");
		goto out;
	}
	if (put_file(dirfd, "keys.wrap", wrap, wlen) != 0) {
		warnx("preboot passwd: the disk's passphrase is the NEW one, "
		    "but the boot's is still the OLD one: run it again");
		goto out;
	}
	printf("preboot passwd: the boot (%s, %s) and the disk take the new "
	    "password\n", user, KEYS_RESCUE_USER);
	rc = 0;
out:
	if (dirfd != -1)
		close(dirfd);
	secret_free(old);
	secret_free(n1);
	secret_free(n2);
	explicit_bzero(mu, sizeof(mu));
	explicit_bzero(mr, sizeof(mr));
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

int
cmd_preboot(int argc, char **argv)
{
	const char	*esp = "/boot/efi", *luks = NULL;
	int		 i;

	if (argc == 5 && strcmp(argv[1], "make") == 0)
		return (preboot_make(argv[2], argv[3], argv[4]) == 0 ? 0 : 1);
	if (argc >= 3 && strcmp(argv[1], "passwd") == 0) {
		for (i = 2; i + 1 < argc; i += 2) {
			if (strcmp(argv[i], "--esp") == 0)
				esp = argv[i + 1];
			else if (strcmp(argv[i], "--luks") == 0)
				luks = argv[i + 1];
			else
				break;
		}
		if (i == argc - 1)
			return (preboot_passwd(esp, luks, argv[i]) == 0 ?
			    0 : 1);
	}
	preboot_usage();
	return (2);
}
