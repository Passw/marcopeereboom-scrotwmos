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
 * provision -- M7 appliance provisioning, install-time: the one provisioner.
 *
 * ONE call, provision, lays a whole install, and ONE process holds every
 * key it makes: the swmdata disk key (D1, shared by every world), a master
 * per world, and a home key per world that has a home, in locked memory.
 * It writes every blob the stub opens to the ESP -- per slot the sealed,
 * release-signed boot image and the sealed world config, per world the
 * sealed disk key and, with a home, home key -- then formats swmdata under
 * the disk key and mounts it, makes each image in its store under a key it
 * holds (a root keyed keys_data_key(master, label), the label the monitor
 * keys it by; a home under its home key; a share under a random key,
 * sealed in the store under its world's master alone) and fills it by
 * its command, gives every image one access and modify time (store_stamp),
 * closes swmdata, and last writes keys.wrap, each slot wrapping its world's
 * master under its (username, password).  So the credential the operator
 * types at boot and every volume key the dom0 uses descend from keys made
 * here, and none is written to disk in the clear.  The installer calls it;
 * so does mkkeys, the test fixture, which reads back what it needs the way
 * the stub does.
 *
 * The on-disk recipe, swmdata's and each image's, is the one the
 * daemonless dom0 opens ioctl-only (lib/libsession/dmcrypt.c): LUKS2,
 * aes-xts-plain64, a 512-bit (64-byte) volume key, the data area at
 * DMCRYPT_LUKS2_OFFSET_SECTORS (32768 512-byte sectors = 16 MiB), and a
 * 4096-byte encryption sector (dmcrypt.c hardcodes sector_size:4096, so we
 * pin it here rather than trust a device-dependent cryptsetup default).
 * cryptsetup, mkfs.xfs and the fills are forked -- install-time tools,
 * exactly as plan.c forks them to format the root -- through run_cmd, with
 * a fixed PATH and environment; the mounts are system calls.  The volume
 * key is handed to cryptsetup as a locked memfd, never a file, wiped right
 * after luksFormat reads it; the throwaway keyslot passphrase goes on a
 * pipe.  No key reaches a filesystem or swap.
 *
 * Fail closed: every input is checked before a key is made or a file
 * written, and no ESP file is ever clobbered (O_EXCL, never through a
 * link).  keys.wrap is written last, so an ESP with a keys.wrap is a whole
 * install; any failure removes every blob the call wrote and closes what
 * it opened -- detached and deferred, so no mount or mapping outlives its
 * last holder (a process a fill left) -- and leaves swmdata formatted, its
 * images in it, under a disk key that is gone.  Each key is wiped at its
 * last use.  SIGINT/SIGTERM/SIGHUP/SIGQUIT are held off for the call, so
 * an interrupt lands only after that cleanup.  Linux only (memfd,
 * namespaces, dm).
 */

#include "installer/install.h"
#include "installer/provision.h"
#include "lib/libkeys/keys_layout.h"
#include "lib/libsession/beneath.h"	/* remove_beneath */
#include "lib/libsession/mon_place.h"	/* place_rec_store, _sess_path */
#include "lib/libsession/mon_points.h"	/* POINTS_STORE_DIR */
#include "lib/libsession/session.h"	/* session_image_label_valid */

#include <linux/fs.h>	/* BLKGETSIZE64 */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


/* The data area offset, in 512-byte sectors: DMCRYPT_LUKS2_OFFSET_SECTORS. */
#define PROVISION_LUKS_OFFSET	"32768"
/* PROVISION_SECTOR_BYTES, for the command line. */
#define PROVISION_STR_(x)	#x
#define PROVISION_STR(x)	PROVISION_STR_(x)
#define PROVISION_LUKS_SECTOR	PROVISION_STR(PROVISION_SECTOR_BYTES)
/* The volume key, in bits: all of keys_data_key. */
#define PROVISION_LUKS_KEY_BITS	"512"
_Static_assert(KEYS_DATA_KEY_LEN * 8 == 512, "LUKS2 key size is the data key");
/* Random bytes in that throwaway keyslot passphrase (hex-encoded). */
#define PROVISION_SLOTPASS_LEN	32


/* The blobs an install writes: two per slot, two per world, the firmware. */
#define PROVISION_ESP_FILES_MAX	\
	(2 * KEYS_MAX_SLOTS + 2 * PROV_WORLDS_MAX + 1)

_Static_assert(KEYS_HOME_KEY_LEN == KEYS_DATA_KEY_LEN &&
    KEYS_SHARE_KEY_LEN == KEYS_DATA_KEY_LEN,
    "a home or share key is a LUKS2 volume key, like a data key");
_Static_assert(SESSION_IMAGE_LABEL_MAX == KEYS_DATA_ID_MAX,
    "an image label is a keys_data_key id");

/*
 * Every secret the call holds, in one place, so one mlock covers them all
 * and one wipe clears them all.  Page-granular mlock/munlock do not nest,
 * so the struct gets pages of its own (mmap): unlocking it can never
 * unlock a page some other secret shares.  With the keys it holds what
 * the call has made and has open -- the blobs by name under espfd;
 * swmdata by fd, its mapping, mount and store; the one image being made,
 * its mapping and mount -- and is their one owner: a failure removes the
 * blobs and closes the rest (keys_done).
 */
struct prov_keys {
	struct keys_wrap	kw;		/* wrapped masters + salts */
	uint8_t			disk[KEYS_DISK_KEY_LEN];
	uint8_t			master[PROV_WORLDS_MAX][KEYS_MASTER_LEN];
	uint8_t			home[PROV_WORLDS_MAX][KEYS_HOME_KEY_LEN];
	uint8_t			vkey[KEYS_DATA_KEY_LEN];
	/* Each world's share's key, then its label: its blob's plaintext. */
	uint8_t			share[PROV_WORLDS_MAX][KEYS_SHARE_BLOB_LEN];
	char			slot_hex[PROVISION_SLOTPASS_LEN * 2 + 1];
	uint8_t			wrapbuf[KEYS_WRAP_WIRE_LEN];
	char			blob[PROVISION_ESP_FILES_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	size_t			nblob;
	/* The store's blobs, each world's share and record. */
	char			sblob[2 * PROV_WORLDS_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	size_t			nsblob;
	/* Each world's kernel store's name, from its master. */
	char			kname[PROV_WORLDS_MAX][KEYS_BLOB_NAME_LEN + 1];
	/* Each backed-up world's place and its record (provision_place_*). */
	struct keys_place_rec	place[PROV_WORLDS_MAX];
	int			espfd;
	int			swmfd;
	int			storefd;
	/* Each "" when not open. */
	char			swmmap[PROVISION_MAPNAME_MAX];
	char			swmmnt[sizeof(PROVISION_MNT_TEMPLATE)];
	size_t			nimg;		/* images made in the store */
	char			imgmap[PROVISION_MAPNAME_MAX];
	char			imgmnt[sizeof(PROVISION_MNT_TEMPLATE)];
};

/* Hex-encode n bytes into out (out must hold n*2 + 1). */
static void
hex_encode(const uint8_t *in, size_t n, char *out)
{
	static const char	hexd[] = "0123456789abcdef";
	size_t			i;

	for (i = 0; i < n; i++) {
		out[i * 2] = hexd[in[i] >> 4];
		out[i * 2 + 1] = hexd[in[i] & 0x0f];
	}
	out[n * 2] = '\0';
}

void
secret_close(struct secret *s)
{
	if (s->map != NULL) {
		explicit_bzero(s->map, s->len);
		(void)munlock(s->map, s->len);
		(void)munmap(s->map, s->len);
		s->map = NULL;
	}
	if (s->fd >= 0) {
		(void)close(s->fd);
		s->fd = -1;
	}
}

int
secret_open(struct secret *s, const uint8_t *buf, size_t len)
{
	s->map = NULL;
	s->len = len;
	if ((s->fd = memfd_create("swmkey", MFD_CLOEXEC)) < 0) {
		warn("memfd_create");
		return (-1);
	}
	if (ftruncate(s->fd, (off_t)len) != 0 ||
	    (s->map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED,
	    s->fd, 0)) == MAP_FAILED) {
		warn("key's memory");
		s->map = NULL;
		secret_close(s);
		return (-1);
	}
	if (mlock(s->map, len) != 0) {
		warn("mlock key");
		secret_close(s);
		return (-1);
	}
	memcpy(s->map, buf, len);
	(void)snprintf(s->path, sizeof(s->path), "/proc/%ld/fd/%d",
	    (long)getpid(), s->fd);
	return (0);
}

/*
 * Write buf to a new file name under dirfd, 0600 (O_EXCL, O_NOFOLLOW: never
 * clobber, never through a link), synced.  A failure removes it.  0, or -1.
 */
static int
write_new_at(int dirfd, const char *name, const uint8_t *buf, size_t len)
{
	int	fd;

	if ((fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("create %s", name);
		return (-1);
	}
	if (write_exact(fd, buf, len, NULL) != 0 || fsync(fd) != 0) {
		warn("write %s", name);
		(void)close(fd);
		(void)unlinkat(dirfd, name, 0);
		return (-1);
	}
	if (close(fd) != 0) {
		warn("close %s", name);
		(void)unlinkat(dirfd, name, 0);
		return (-1);
	}
	return (0);
}

int
provision_wrap_read(int dirfd, const char *who, struct keys_wrap *kw)
{
	uint8_t	*in;
	size_t	 n;
	int	 r;

	if ((in = provision_read(dirfd, PROVISION_WRAP_NAME,
	    PROVISION_WRAP_NAME, 1, KEYS_WRAP_WIRE_LEN, &n)) == NULL)
		return (-1);
	r = keys_deserialize(kw, in, n);
	explicit_bzero(in, n);
	free(in);
	if (r == -2)
		warnx("%s: " KEYS_WRAP_OLDER, who);
	else if (r != 0)
		warnx("%s: keys.wrap: not a keys.wrap", who);
	if (r != 0)
		explicit_bzero(kw, sizeof(*kw));
	return (r == 0 ? 0 : -1);
}

uint8_t *
provision_read(int dirfd, const char *path, const char *what, size_t min,
    size_t max, size_t *lenp)
{
	struct stat	 sb;
	uint8_t		*buf = NULL;
	int		 fd;

	if ((fd = openat(dirfd, path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", what);
		return (NULL);
	}
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    (size_t)sb.st_size < min || (size_t)sb.st_size > max) {
		warnx("%s: not regular file of %zu to %zu bytes", what, min,
		    max);
		goto fail;
	}
	if ((buf = malloc((size_t)sb.st_size + 1)) == NULL) {
		warn("malloc");
		goto fail;
	}
	if (read_exact(fd, buf, (size_t)sb.st_size, NULL) != 0) {
		warnx("%s: short read", what);
		goto fail;
	}
	buf[sb.st_size] = '\0';
	(void)close(fd);
	*lenp = (size_t)sb.st_size;
	return (buf);
fail:
	free(buf);
	(void)close(fd);
	return (NULL);
}

int
provision_replace_at(int dirfd, const char *name, const uint8_t *buf,
    size_t len, int *renamed)
{
	char	tmp[NAME_MAX + 1];
	uint8_t	chunk[65536];
	size_t	off, n;
	ssize_t	r;
	int	fd, unasked;

	if (renamed == NULL)
		renamed = &unasked;
	*renamed = 0;

	if (snprintf(tmp, sizeof(tmp), "%s" PROVISION_NEW_SUFFIX, name) >=
	    (int)sizeof(tmp)) {
		warnx("name is too long");
		return (-1);
	}
	/* One a crash left is stale: gone first. */
	if (unlinkat(dirfd, tmp, 0) != 0 && errno != ENOENT) {
		warn("remove stale blob");
		return (-1);
	}
	if ((fd = openat(dirfd, tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("create blob");
		return (-1);
	}
	if (write_exact(fd, buf, len, NULL) != 0 || fsync(fd) != 0) {
		warn("write blob");
		goto fail;
	}
	if (renameat(dirfd, tmp, dirfd, name) != 0) {
		warn("rename blob");
		goto fail;
	}
	*renamed = 1;
	/* On vfat the file's fsync writes its renamed entry; then the dir. */
	if (fsync(fd) != 0 || fsync(dirfd) != 0) {
		warn("sync blob");
		goto fail;
	}
	/* Read back from the disk, not the cache, and compared. */
	(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (off = 0; off < len; off += (size_t)r) {
		n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
		if ((r = pread(fd, chunk, n, (off_t)off)) <= 0) {
			if (r < 0 && errno == EINTR) {
				r = 0;
				continue;
			}
			break;
		}
		if (memcmp(chunk, buf + off, (size_t)r) != 0)
			break;
	}
	if (off != len || pread(fd, chunk, 1, (off_t)len) != 0) {
		warnx("blob read back is not what was written");
		goto fail;
	}
	if (close(fd) != 0) {
		warn("close blob");
		return (-1);
	}
	return (0);
fail:
	(void)close(fd);
	if (!*renamed)
		(void)unlinkat(dirfd, tmp, 0);
	return (-1);
}

/*
 * A world credential the boot stub can type (keys_pass_typeable: its
 * console reads nothing else, bin/swmstub read_line): a username 0
 * (keys_slot_add takes ""), a password INSTALL_PASSPHRASE_MIN.
 */
_Static_assert(KEYS_WORLD_PASS_MAX >= INSTALL_PASSPHRASE_MIN,
    "the stub types a password as long as the floor");
_Static_assert(KEYS_PLACE_PASS_MIN == INSTALL_PASSPHRASE_MIN &&
    KEYS_PLACE_PASS_MAX == KEYS_WORLD_PASS_MAX,
    "a place's password held as the installer holds its own");
/* The floor the installer holds every secret to, as the stub types it. */
const char *
provision_pass_bad(const char *pass, const char *kbd)
{
	static char			 range[64];
	const struct keys_layout	*l;

	if (pass == NULL || !keys_pass_typeable(pass, INSTALL_PASSPHRASE_MIN,
	    KEYS_WORLD_PASS_MAX)) {
		(void)snprintf(range, sizeof(range), "%d-%d printable ASCII",
		    INSTALL_PASSPHRASE_MIN, KEYS_WORLD_PASS_MAX);
		return (range);
	}
	if (kbd != NULL && (l = keys_layout_find(kbd, strlen(kbd))) != NULL &&
	    !keys_layout_typeable(l, pass))
		return ("a character needs AltGr or a dead key");
	return (NULL);
}

/* A password taken, said weak under INSTALL_PASSPHRASE_ADVISE. */
void
provision_pass_weak(const char *pass)
{
	if (strlen(pass) < INSTALL_PASSPHRASE_ADVISE)
		fprintf(stderr, "Weak password: under %d characters.\n",
		    INSTALL_PASSPHRASE_ADVISE);
}

/*
 * The swmdata to format, opened once: a block device (the installer's
 * partition) or a regular file (a test's), named by an absolute path that
 * is not a link.  cryptsetup, fsync and the checks all reach the one it
 * opened, by /proc/<pid>/fd/<fd>, never the name again.  The fd is not
 * exclusive: cryptsetup's own exclusive open refuses a device in use.  The
 * fd, or -1.
 */
static int
swmdata_open(const char *dev)
{
	struct stat	sb;
	int		fd = -1;

	if (dev[0] == '/' && (fd = open(dev, O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		warn("provision: swmdata");
	if (fd < 0 || fstat(fd, &sb) != 0 ||
	    (!S_ISBLK(sb.st_mode) && !S_ISREG(sb.st_mode))) {
		warnx("provision: swmdata must be block device or file, "
		    "by absolute path, not link");
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
provision_now(struct timespec *ts)
{
	if (clock_gettime(CLOCK_REALTIME, ts) != 0) {
		warn("clock_gettime");
		return (-1);
	}
	ts->tv_sec -= ts->tv_sec % 2;
	ts->tv_nsec = 0;
	return (0);
}

/* Two names, for qsort. */
static int
name_cmp(const void *a, const void *b)
{
	return (strcmp(*(char *const *)a, *(char *const *)b));
}

static void
tree_names_free(char **names, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
}

/*
 * The names in dirfd but "." and "..", sorted, into *names (*n of them;
 * freed with tree_names_free).  A directory that does not read whole is
 * no list: a short one would thin a copy.  0, or -1 said (none kept).
 */
static int
tree_names(int dirfd, char ***names, size_t *n)
{
	DIR		*d;
	struct dirent	*de;
	char		**nn;
	int		 fd, rc = 0;

	*names = NULL;
	*n = 0;
	if ((fd = dup(dirfd)) < 0 || (d = fdopendir(fd)) == NULL) {
		warn("ESP's names");
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	rewinddir(d);
	for (errno = 0; rc == 0 && (de = readdir(d)) != NULL; errno = 0) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		if ((nn = reallocarray(*names, *n + 1, sizeof(**names))) ==
		    NULL) {
			rc = -1;
			break;
		}
		*names = nn;
		if ((nn[*n] = strdup(de->d_name)) == NULL)
			rc = -1;
		else
			(*n)++;
	}
	if (rc != 0 || errno != 0) {
		warn("ESP's names");
		rc = -1;
	}
	(void)closedir(d);
	if (rc != 0) {
		tree_names_free(*names, *n);
		*names = NULL;
		*n = 0;
	} else if (*n > 1)
		qsort(*names, *n, sizeof(**names), name_cmp);
	return (rc);
}

/* name in dirfd gone, a directory with all beneath it.  0, or -1 said. */
static int
tree_remove(int dirfd, const char *name)
{
	if (remove_beneath(dirfd, name) != 0) {
		warn("remove %s", name);
		return (-1);
	}
	return (0);
}

/*
 * The directory name of srcfd copied into dstfd's (provision_tree_copy):
 * made there, or what has its name and is not a directory removed first.
 * 0, or -1 said.
 */
static int
tree_copy_dir(int srcfd, int dstfd, const char *name, int self,
    const struct timespec ts[2])
{
	struct stat	sb;
	int		sfd = -1, dfd = -1, rc = -1;

	if (!self && fstatat(dstfd, name, &sb, AT_SYMLINK_NOFOLLOW) == 0 &&
	    !S_ISDIR(sb.st_mode) && tree_remove(dstfd, name) != 0)
		return (-1);
	if ((!self && mkdirat(dstfd, name, 0755) != 0 && errno != EEXIST) ||
	    (sfd = openat(srcfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (dfd = openat(dstfd, name, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		warn("stamp %s", name);
	else
		rc = provision_tree_copy(sfd, dfd, ts);
	if (sfd >= 0)
		(void)close(sfd);
	if (dfd >= 0)
		(void)close(dfd);
	return (rc);
}

int
provision_tree_copy(int srcfd, int dstfd, const struct timespec ts[2])
{
	struct stat	 sb, sd, dd;
	char		**names, **have;
	uint8_t		*buf;
	size_t		 n, nh, i, j, len;
	int		 rc = 0, self;

	if (fstat(srcfd, &sd) != 0 || fstat(dstfd, &dd) != 0) {
		warn("ESP's tree");
		return (-1);
	}
	if (tree_names(srcfd, &names, &n) != 0)
		return (-1);
	self = sd.st_dev == dd.st_dev && sd.st_ino == dd.st_ino;
	/* Each one that can be done is, the rest said: a failed update's. */
	for (i = 0; i < n; i++) {
		if (fstatat(srcfd, names[i], &sb, AT_SYMLINK_NOFOLLOW) != 0) {
			/* A stale temp file an earlier name's write removed. */
			if (errno != ENOENT) {
				warn("stamp %s", names[i]);
				rc = -1;
			}
			continue;
		}
		if (S_ISDIR(sb.st_mode)) {
			if (tree_copy_dir(srcfd, dstfd, names[i], self, ts) != 0)
				rc = -1;
			continue;
		}
		/* Written again, its own bytes: born in this pass. */
		if (S_ISREG(sb.st_mode)) {
			if ((buf = provision_read(srcfd, names[i], names[i], 0,
			    KEYS_BOOT_BLOB_MAX, &len)) == NULL ||
			    (!self && fstatat(dstfd, names[i], &sd,
			    AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(sd.st_mode) &&
			    tree_remove(dstfd, names[i]) != 0) ||
			    provision_replace_at(dstfd, names[i], buf,
			    len, NULL) != 0)
				rc = -1;
			free(buf);
		}
		if (utimensat(dstfd, names[i], ts, AT_SYMLINK_NOFOLLOW) != 0) {
			warn("stamp %s", names[i]);
			rc = -1;
		}
	}
	/* This directory whole: what the copy has and the source has not. */
	if (!self && rc == 0) {
		if (tree_names(dstfd, &have, &nh) != 0)
			rc = -1;
		else {
			for (i = j = 0; i < nh; i++) {
				while (j < n && strcmp(names[j], have[i]) < 0)
					j++;
				if ((j == n || strcmp(names[j], have[i]) != 0) &&
				    tree_remove(dstfd, have[i]) != 0)
					rc = -1;
			}
			tree_names_free(have, nh);
		}
	}
	tree_names_free(names, n);
	if (futimens(dstfd, ts) != 0) {
		warn("stamp directory of ESP");
		rc = -1;
	}
	return (rc);
}

int
provision_tree_times(int dirfd, time_t t)
{
	struct stat	 sb;
	char		**names;
	uint8_t		*buf;
	size_t		 n, i, len;
	int		 fd, rc = 0;

	if (tree_names(dirfd, &names, &n) != 0)
		return (-1);
	for (i = 0; rc == 0 && i < n; i++) {
		if (fstatat(dirfd, names[i], &sb, AT_SYMLINK_NOFOLLOW) != 0) {
			warn("%s", names[i]);
			rc = -1;
		} else if (S_ISDIR(sb.st_mode)) {
			if ((fd = openat(dirfd, names[i], O_RDONLY |
			    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
				warn("%s", names[i]);
				rc = -1;
			} else {
				rc = provision_tree_times(fd, t);
				(void)close(fd);
			}
		} else if (S_ISREG(sb.st_mode)) {
			if (sb.st_mtime != t) {
				warnx("%s: not of tree's one time",
				    names[i]);
				rc = -1;
			} else if ((buf = provision_read(dirfd, names[i],
			    names[i], 0, KEYS_BOOT_BLOB_MAX, &len)) == NULL)
				rc = -1;
			else
				free(buf);
		}
	}
	tree_names_free(names, n);
	return (rc);
}

int
provision_stamp_tree(int dirfd, const struct timespec ts[2])
{
	return (provision_tree_copy(dirfd, dirfd, ts));
}

/*
 * Image i's name in the store: its label, or its world's kernel store's
 * name, made with the master.
 */
static const char *
image_name(const struct prov_keys *k, const struct prov_install *in,
    size_t i)
{
	if (in->images[i].kernels)
		return (k->kname[in->images[i].world]);
	return (in->images[i].label);
}

/*
 * Every image and share blob in the store, and the store, given the
 * install's one time, access and modify: each was made and filled in
 * turn, and their times would say which is whose to any world that opens
 * swmdata (the ESP gets the same time from the
 * installer).  Their change and birth times cannot be set; they fall
 * within the install.  0, or -1.
 */
static int
store_stamp(const struct prov_keys *k, const struct prov_install *in)
{
	struct timespec	ts[2];
	size_t		i;
	int		storefd = k->storefd;

	ts[0] = ts[1] = in->stamp;
	for (i = 0; i < in->nimage; i++)
		if (utimensat(storefd, image_name(k, in, i), ts,
		    AT_SYMLINK_NOFOLLOW) != 0) {
			warn("stamp image %zu", i);
			return (-1);
		}
	for (i = 0; i < k->nsblob; i++)
		if (utimensat(storefd, k->sblob[i], ts,
		    AT_SYMLINK_NOFOLLOW) != 0) {
			warn("stamp share blob %zu", i);
			return (-1);
		}
	/*
	 * The store itself last (each image made moved its time): the time
	 * the monitor gives every image back after a world's use moves
	 * theirs (session_store_stamp).
	 */
	if (futimens(storefd, ts) != 0) {
		warn("stamp image store");
		return (-1);
	}
	return (0);
}

/* A fresh sparse image of bytes, label under storefd (O_EXCL, 0600). */
static int
alloc_image(int storefd, const char *label, uint64_t bytes)
{
	int	fd;

	if ((fd = openat(storefd, label, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) {
		warn("create image %s", label);
		return (-1);
	}
	if (ftruncate(fd, (off_t)bytes) != 0 || close(fd) != 0) {
		warn("size image %s", label);
		(void)close(fd);
		(void)unlinkat(storefd, label, 0);
		return (-1);
	}
	return (0);
}

/*
 * Close the mapping map names and clear it; "" is not open.  deferred (the
 * failure path) asks the kernel to remove it once its last holder -- the
 * xfs of a detached mount a fill's process still pins -- lets go, as
 * dmcrypt_close does, so no mapping outlives what holds it.  0, or -1.
 */
static int
map_close(char *map, int deferred)
{
	const char	*av[5];
	size_t		 n = 0;

	if (map[0] == '\0')
		return (0);
	av[n++] = "cryptsetup";
	av[n++] = "close";
	if (deferred)
		av[n++] = "--deferred";
	av[n++] = map;
	av[n] = NULL;
	if (run_tool("cryptsetup close", av, NULL) != 0)
		return (-1);
	map[0] = '\0';
	return (0);
}

/*
 * LUKS2-format dev the way the dom0 opens it, ioctl-only, under vkey,
 * the 64-byte volume key (the disk key, a root's derived key, or a home
 * key): the data-encrypting key itself, which the dom0 opens with
 * directly, at its fixed offset.  With a label, the LUKS2 header
 * carries it.  A random throwaway passphrase fills keyslot 0 only so
 * cryptsetup can open it -- the dom0 never uses that slot -- so its KDF
 * strength is irrelevant; it goes on a pipe (--key-file -), its hex into
 * slot_hex for the caller's open (the caller wipes it).  The volume key
 * goes to luksFormat as a locked memfd (secret_open), wiped as soon as
 * luksFormat returns: the key never touches a filesystem or swap.  0, or
 * -1.
 */
static int
luks_format(const uint8_t *vkey, size_t vlen, const char *dev,
    const char *label, char slot_hex[PROVISION_SLOTPASS_LEN * 2 + 1])
{
	struct secret	 vk = { -1, NULL, 0, "" };
	uint8_t		 raw[PROVISION_SLOTPASS_LEN];
	const char	*av[32];
	size_t		 n = 0;
	int		 rc;

	if (keys_random(raw, sizeof(raw)) != 0) {
		warnx("keys_random (keyslot passphrase)");
		return (-1);
	}
	hex_encode(raw, sizeof(raw), slot_hex);
	explicit_bzero(raw, sizeof(raw));
	if (secret_open(&vk, vkey, vlen) != 0)
		return (-1);
	av[n++] = "cryptsetup";
	av[n++] = "luksFormat";
	av[n++] = "--type";
	av[n++] = "luks2";
	av[n++] = "--cipher";
	av[n++] = "aes-xts-plain64";
	av[n++] = "--key-size";
	av[n++] = PROVISION_LUKS_KEY_BITS;
	av[n++] = "--pbkdf";
	av[n++] = "pbkdf2";
	av[n++] = "--pbkdf-force-iterations";
	av[n++] = PROVISION_SLOT_ITERS;
	av[n++] = "--sector-size";
	av[n++] = PROVISION_LUKS_SECTOR;
	av[n++] = "--volume-key-file";
	av[n++] = vk.path;
	av[n++] = "--offset";
	av[n++] = PROVISION_LUKS_OFFSET;
	av[n++] = "--batch-mode";
	av[n++] = "--key-file";
	av[n++] = "-";
	if (label != NULL) {
		av[n++] = "--label";
		av[n++] = label;
	}
	av[n++] = dev;
	av[n] = NULL;
	rc = run_tool("luksFormat", av, slot_hex);
	/* The volume key's only reader is done: wipe it now. */
	secret_close(&vk);
	return (rc);
}

/*
 * dev LUKS2 under k->vkey (luks_format; k->vkey wiped once it is copied
 * there), opened as name and an xfs laid in it.  With a label, the xfs
 * carries it too (swmdata, which the dom0 finds by it).  Once open, name
 * goes in held: the mapping's one owner, prov_keys, closes it
 * (map_close), on success or failure.  0, or -1.
 */
static int
luks_make(struct prov_keys *k, const char *dev, const char *label,
    const char *name, char *held)
{
	char	 mapper[sizeof("/dev/mapper/") - 1 + PROVISION_MAPNAME_MAX];
	int	 rc = -1, fmt;

	(void)snprintf(mapper, sizeof(mapper), "/dev/mapper/%s", name);
	fmt = luks_format(k->vkey, sizeof(k->vkey), dev, label, k->slot_hex);
	explicit_bzero(k->vkey, sizeof(k->vkey));	/* its last use */
	if (fmt != 0)
		goto out;
	{
		const char *const av[] = {
		    "cryptsetup", "open", "--type", "luks2",
		    "--key-file", "-", dev, name, NULL };

		if (run_tool("cryptsetup open", av, k->slot_hex) != 0)
			goto out;
	}
	(void)snprintf(held, PROVISION_MAPNAME_MAX, "%s", name);
	/* The passphrase's last use was the open. */
	explicit_bzero(k->slot_hex, sizeof(k->slot_hex));
	{
		const char	*av[10];
		size_t		 n = 0;

		av[n++] = "mkfs.xfs";
		av[n++] = "-q";
		av[n++] = "-f";
		/* A home's points are reflink clones in the store. */
		av[n++] = "-m";
		av[n++] = "reflink=1";
		if (label != NULL) {
			av[n++] = "-L";
			av[n++] = label;
		}
		av[n++] = mapper;
		av[n] = NULL;
		if (run_tool("mkfs.xfs", av, NULL) != 0)
			goto out;
	}
	rc = 0;
out:
	explicit_bzero(k->vkey, sizeof(k->vkey));
	explicit_bzero(k->slot_hex, sizeof(k->slot_hex));
	return (rc);
}

/*
 * Mount the xfs on mapper at a fresh directory on /tmp
 * (mkdtemp, 0700), its path into mnt, which holds PROVISION_MNT_TEMPLATE.
 * The mount is in the caller's namespace: the directory's 0700 guards the
 * path to it.  0, or -1 with mnt "" and nothing left behind.
 */
static int
mount_private(const char *mapper, unsigned long flags, char *mnt)
{
	memcpy(mnt, PROVISION_MNT_TEMPLATE, sizeof(PROVISION_MNT_TEMPLATE));
	if (mkdtemp(mnt) == NULL) {
		warn("mkdtemp");
		mnt[0] = '\0';
		return (-1);
	}
	if (mount(mapper, mnt, "xfs", flags, NULL) != 0) {
		warn("mount %s", mapper);
		(void)rmdir(mnt);
		mnt[0] = '\0';
		return (-1);
	}
	return (0);
}

/*
 * Unmount mnt and remove it; "" is not mounted.  One still busy -- a fill
 * that left a mount or a process in it -- is a failure.  With detach (the
 * failure path) it is detached anyway, submounts and all; the xfs lives on
 * while a process pins it, and the deferred close of its mapping waits for
 * that.  One no longer a mount point (EINVAL: a fill unmounted it) is
 * done.  0, or -1.
 */
static int
unmount_private(char *mnt, int detach)
{
	if (mnt[0] == '\0')
		return (0);
	if (umount2(mnt, UMOUNT_NOFOLLOW | (detach ? MNT_DETACH : 0)) != 0 &&
	    errno != EINVAL) {
		warn("umount %s", mnt);
		return (-1);
	}
	(void)rmdir(mnt);
	mnt[0] = '\0';
	return (0);
}

/*
 * Run image idx of in's fill on its mount: its argv, the mount path added
 * as the last word.  One line to stdout first counts the image, never names
 * it (a name tied to its place in the list names its world), so an operator
 * sees the install move through the long package fetch.  The fill is root in
 * the installer's own namespaces, as trusted as the installer (its world-root
 * script, or the stick's copy): it can read this process and reach the
 * mappings.  It is not confined yet.  0, or -1.
 */
static int
fill_image(const struct prov_install *in, size_t idx, const char *mnt)
{
	const struct prov_image	*im = &in->images[idx];
	const char		*av[PROVISION_FILL_ARGS_MAX + 2];
	char			 desc[sizeof("fill (image )") + 20];
	size_t			 n;

	for (n = 0; im->fill[n] != NULL; n++)
		av[n] = im->fill[n];
	av[n++] = mnt;
	av[n] = NULL;
	/* Not its name: it would tie a store name to its place in the list. */
	step_next("Installing image %zu of %zu", idx + 1, in->nimage);
	(void)fflush(stderr);	/* before the fill's words, on a pipe */
	(void)snprintf(desc, sizeof(desc), "fill (image %zu)", idx);
	return (run_tool(desc, av, NULL));
}

/*
 * SIGPIPE is ignored so a tool that exits before reading its passphrase
 * fails the step (EPIPE) instead of killing us before cleanup.  The tools
 * themselves run with the default signal state (execute.c).
 */
int
provision_hold(struct prov_sig *s)
{
	struct sigaction	ign;
	sigset_t		block;

	(void)sigemptyset(&block);
	(void)sigaddset(&block, SIGINT);
	(void)sigaddset(&block, SIGTERM);
	(void)sigaddset(&block, SIGHUP);
	(void)sigaddset(&block, SIGQUIT);
	if (sigprocmask(SIG_BLOCK, &block, &s->omask) != 0) {
		warn("sigprocmask");
		return (-1);
	}
	memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	(void)sigemptyset(&ign.sa_mask);
	if (sigaction(SIGPIPE, &ign, &s->opipe) != 0) {
		warn("sigaction SIGPIPE");
		(void)sigprocmask(SIG_SETMASK, &s->omask, NULL);
		return (-1);
	}
	if ((s->odump = prctl(PR_GET_DUMPABLE)) < 0 ||
	    prctl(PR_SET_DUMPABLE, 0) != 0) {
		warn("prctl PR_SET_DUMPABLE");
		(void)sigaction(SIGPIPE, &s->opipe, NULL);
		(void)sigprocmask(SIG_SETMASK, &s->omask, NULL);
		return (-1);
	}
	return (0);
}

void
provision_release(struct prov_sig *s)
{
	/* 2 (suid_dumpable) is not settable: then it stays 0, the safe way. */
	if (s->odump == 0 || s->odump == 1)
		(void)prctl(PR_SET_DUMPABLE, s->odump);
	(void)sigaction(SIGPIPE, &s->opipe, NULL);
	(void)sigprocmask(SIG_SETMASK, &s->omask, NULL);
}

void *
provision_pages(size_t len, const char *what)
{
	void	*p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
	    -1, 0);
	if (p == MAP_FAILED) {
		warn("mmap %s", what);
		return (NULL);
	}
	if (mlock(p, len) != 0) {
		warn("mlock %s", what);
		(void)munmap(p, len);
		return (NULL);
	}
#ifdef MADV_DONTDUMP
	(void)madvise(p, len, MADV_DONTDUMP);
#endif
	return (p);
}

void
provision_pages_free(void *p, size_t len)
{
	if (p == NULL)
		return;
	explicit_bzero(p, len);
	(void)munlock(p, len);
	(void)munmap(p, len);
}

/* The keys' own pages, pinned before a secret exists: no key is made. */
static struct prov_keys *
keys_pages(void)
{
	struct prov_keys	*k;

	if ((k = provision_pages(sizeof(*k), "provision keys")) == NULL)
		return (NULL);
	k->espfd = -1;
	k->swmfd = -1;
	k->storefd = -1;
	return (k);
}

int
provision_image_close(char *mnt, char *map, int detach)
{
	int	rc;

	rc = unmount_private(mnt, detach);
	if (rc != 0 && !detach)
		return (-1);
	/* Detached, the mapping closes deferred whatever the unmount did. */
	if (map_close(map, detach) != 0)
		rc = -1;
	return (rc);
}

/*
 * Close swmdata: its store, its mount and its mapping, whichever are open;
 * detach as unmount_private, deferred as map_close.  0, or -1.
 */
static int
swmdata_close(struct prov_keys *k, int detach)
{
	int	rc;

	if (k->storefd >= 0) {
		(void)close(k->storefd);
		k->storefd = -1;
	}
	rc = unmount_private(k->swmmnt, detach);
	if (rc != 0 && !detach)
		return (-1);
	if (map_close(k->swmmap, detach) != 0)
		rc = -1;
	return (rc);
}

/*
 * The end of a call: on failure remove every blob it wrote.  Then close
 * whatever is still open, the image before the swmdata it lives in,
 * detached and deferred: a failure leaves no mount and no mapping past its
 * last holder.  The images stay in swmdata, which stays formatted, under a
 * disk key that is gone.  Last, wipe and unpin the keys.
 */
static void
keys_done(struct prov_keys *k, int failed)
{
	size_t	i;

	if (k == NULL)
		return;
	if (failed) {
		for (i = 0; i < k->nblob; i++)
			(void)unlinkat(k->espfd, k->blob[i], 0);
		if (k->espfd >= 0)
			(void)fsync(k->espfd);
	}
	if (k->espfd >= 0)
		(void)close(k->espfd);
	(void)provision_image_close(k->imgmnt, k->imgmap, 1);
	(void)swmdata_close(k, 1);
	if (k->swmfd >= 0)
		(void)close(k->swmfd);
	provision_pages_free(k, sizeof(*k));
}

/* Wipe every slot's password in place (a second time does nothing). */
static void
passwords_done(const struct prov_install *in)
{
	size_t	w, i;

	for (w = 0; w < in->nworld; w++)
		for (i = 0; i < in->worlds[w].nslot; i++)
			if (in->worlds[w].slot[i].pass != NULL)
				explicit_bzero(in->worlds[w].slot[i].pass,
				    strlen(in->worlds[w].slot[i].pass));
}

size_t
provision_config(const struct keys_config *files, const uint8_t *img,
    size_t imglen, uint8_t *pt)
{
	struct keys_config	c = *files;
	uint8_t			dg[KEYS_IMAGE_SHA_LEN];

	if (keys_image_hdr_digest(img, imglen, dg) != 0)
		return (0);
	c.f[KEYS_CONFIG_BOOT] = dg;
	c.len[KEYS_CONFIG_BOOT] = sizeof(dg);
	return (keys_config_build(&c, pt, KEYS_CONFIG_MAX));
}

const char *
provision_image_bad(const uint8_t *release_pk, const uint8_t *img,
    size_t len, struct keys_image_hdr *h, unsigned int handoff)
{
	/* One the stub reads: the blob within its cap. */
	if (img == NULL || len <= KEYS_IMAGE_PREFIX_LEN ||
	    len > KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD)
		return ("boot image: none, or too large for stub");
	/*
	 * Release-signed under the key the stub trusts, for its architecture
	 * and handoff: the stub holds it to the same (keys_image_accept).
	 */
	switch (keys_image_accept(release_pk, img, len, handoff, h)) {
	case 0:
		return (NULL);
	case -2:
		return ("boot image: other architecture or handoff");
	default:
		return ("boot image: not signed by release key");
	}
}

/*
 * One slot, checked before any key exists.  Name the world and slot by
 * index, never the username: it is untrusted and could carry escapes.  pt
 * is KEYS_CONFIG_MAX of scratch the config is built into, to check it;
 * kbd, the layout its password is typed in (provision_pass_bad).
 */
static int
slot_ok(const struct prov_slot *s, size_t w, size_t i,
    const uint8_t *release_pk, const char *kbd, uint8_t *pt)
{
	struct keys_image_hdr	h;
	struct keys_config	cf;
	const char		*why;

	/* A world the stub cannot type is a world that cannot boot. */
	if (s->user == NULL ||
	    !keys_pass_typeable(s->user, 0, KEYS_WORLD_USER_MAX)) {
		warnx("provision: world %zu slot %zu: username must be at "
		    "most %d printable ASCII chars", w, i, KEYS_WORLD_USER_MAX);
		return (0);
	}
	if ((why = provision_pass_bad(s->pass, kbd)) != NULL) {
		warnx("provision: world %zu slot %zu: password: %s", w, i, why);
		return (0);
	}
	if ((why = provision_image_bad(release_pk, s->image, s->imagelen,
	    &h, KEYS_HANDOFF_VERSION)) != NULL) {
		warnx("provision: world %zu slot %zu: %s", w, i, why);
		return (0);
	}
	/* The config the stub would refuse is refused here. */
	cf = s->config;
	cf.f[KEYS_CONFIG_FW] = NULL;
	cf.len[KEYS_CONFIG_FW] = 0;
	if (provision_config(&cf, s->image, s->imagelen, pt) == 0) {
		warnx("provision: world %zu slot %zu: config stub would "
		    "refuse", w, i);
		return (0);
	}
	return (1);
}

/*
 * One image, checked before any key exists: of a world there is, with a
 * home key if it is the home, and a label the monitor keys by
 * (session_image_label_valid) at the top of the store -- no '/': the
 * provisioner makes no directories.  A fill, if any, names a command in
 * at most PROVISION_FILL_ARGS_MAX words.  Name it by index: it is
 * untrusted.
 */
static int
image_ok(const struct prov_install *in, size_t i)
{
	const struct prov_image	*im = &in->images[i];
	size_t			 j;

	if (im->world >= in->nworld) {
		warnx("provision: image %zu: no such world", i);
		return (0);
	}
	if (im->home && !in->worlds[im->world].home) {
		warnx("provision: image %zu: world has no home", i);
		return (0);
	}
	if (im->share && (im->home || !in->worlds[im->world].share)) {
		warnx("provision: image %zu: share of world that shares",
		    i);
		return (0);
	}
	/* A kernel store: provision names it, and fills it. */
	if (im->kernels && (im->label != NULL || im->home || im->share ||
	    im->fill == NULL)) {
		warnx("provision: image %zu: kernel store has no label, is "
		    "no home or share, and has fill", i);
		return (0);
	}
	if (!im->kernels && (!session_image_label_valid(im->label) ||
	    strchr(im->label, '/') != NULL)) {
		warnx("provision: image %zu: label is 1-%d bytes, no '/', "
		    "not \".\" or \"..\"", i, SESSION_IMAGE_LABEL_MAX);
		return (0);
	}
	/* Sized for the dom0 opener, which maps whole sectors. */
	if (im->bytes != 0 && (im->bytes < PROVISION_IMAGE_MIN_BYTES ||
	    im->bytes % PROVISION_SECTOR_BYTES != 0)) {
		warnx("provision: image %zu: size is whole %d-byte "
		    "sectors, at least %llu", i, PROVISION_SECTOR_BYTES,
		    (unsigned long long)PROVISION_IMAGE_MIN_BYTES);
		return (0);
	}
	if (im->fill != NULL) {
		for (j = 0; j <= PROVISION_FILL_ARGS_MAX; j++)
			if (im->fill[j] == NULL)
				break;
		if (j == 0 || j > PROVISION_FILL_ARGS_MAX ||
		    im->fill[0][0] == '\0') {
			warnx("provision: image %zu: fill is command in "
			    "1-%d words", i, PROVISION_FILL_ARGS_MAX);
			return (0);
		}
	}
	for (j = 0; j < i; j++)
		if (!im->kernels && !in->images[j].kernels &&
		    strcmp(in->images[j].label, im->label) == 0) {
			warnx("provision: images %zu and %zu have one label",
			    j, i);
			return (0);
		}
	return (1);
}

/* World w's home image's label: its first home image's, or NULL. */
static const char *
home_label(const struct prov_install *in, size_t w)
{
	size_t	i;

	for (i = 0; i < in->nimage; i++)
		if (in->images[i].world == w && in->images[i].home)
			return (in->images[i].label);
	return (NULL);
}

/*
 * Every input, before a key is made or a file written.  pt is
 * KEYS_CONFIG_MAX of scratch.  1 if the install can be laid.
 */
static int
install_ok(const struct prov_install *in, uint8_t *pt)
{
	const char	*user[KEYS_MAX_SLOTS];
	char		 sp[KEYS_PLACE_ADDR_MAX];
	size_t		 nslot = 0, w, i, j, n;

	if (in->release_pk == NULL || in->esp == NULL ||
	    in->worlds == NULL || in->nworld == 0 ||
	    in->nworld > PROV_WORLDS_MAX) {
		warnx("provision: release key, ESP and 1 to %d worlds",
		    PROV_WORLDS_MAX);
		return (0);
	}
	if (in->nimage > PROVISION_IMAGES_MAX ||
	    (in->nimage > 0 && (in->images == NULL || (in->swmdata == NULL &&
	    in->wrap == NULL)))) {
		warnx("provision: at most %d images, in swmdata",
		    PROVISION_IMAGES_MAX);
		return (0);
	}
	if (in->stamp.tv_sec <= 0 || in->stamp.tv_nsec != 0 ||
	    in->stamp.tv_sec % 2 != 0) {
		warnx("provision: no install time (whole, even seconds)");
		return (0);
	}
	for (w = 0; w < in->nworld; w++) {
		if (in->worlds[w].nslot == 0 ||
		    in->worlds[w].nslot > PROV_SLOTS_MAX) {
			warnx("provision: world %zu: 1 or %d slots", w,
			    PROV_SLOTS_MAX);
			return (0);
		}
		for (i = 0; i < in->worlds[w].nslot; i++) {
			if (nslot == KEYS_MAX_SLOTS) {
				warnx("provision: at most %d slots in all",
				    KEYS_MAX_SLOTS);
				return (0);
			}
			if (!slot_ok(&in->worlds[w].slot[i], w, i,
			    in->release_pk, in->wrap != NULL ?
			    in->wrap->layout : in->kbd, pt))
				return (0);
			user[nslot++] = in->worlds[w].slot[i].user;
		}
	}
	/* The username selects the world: one username, one slot. */
	for (i = 0; i < nslot; i++)
		for (j = i + 1; j < nslot; j++)
			if (strcmp(user[i], user[j]) == 0) {
				warnx("provision: slots %zu and %zu have one "
				    "username", i, j);
				return (0);
			}
	for (i = 0; i < in->nimage; i++)
		if (!image_ok(in, i))
			return (0);
	/* A sharing world has one share image, its own; no other has one. */
	for (w = 0; w < in->nworld; w++) {
		for (j = 0, n = 0; j < in->nimage; j++)
			n += in->images[j].share && in->images[j].world == w;
		if (n != (in->worlds[w].share != 0)) {
			warnx("provision: world %zu: share is one image of "
			    "that world", w);
			return (0);
		}
	}
	/* With images, each world one kernel store, its own. */
	for (w = 0; w < in->nworld; w++) {
		for (j = 0, n = 0; j < in->nimage; j++)
			n += in->images[j].kernels && in->images[j].world == w;
		if (n != (in->nimage > 0)) {
			warnx("provision: world %zu: kernel store is one "
			    "image of that world", w);
			return (0);
		}
	}
	/* A backed-up world: its home image, its session's name, a place. */
	for (w = 0; w < in->nworld; w++)
		if (in->worlds[w].backup != NULL && (in->backup_uuid == NULL ||
		    home_label(in, w) == NULL || place_sess_path("",
		    in->worlds[w].backup, sp, sizeof(sp)) != 0)) {
			warnx("BACKUP DISK: world %zu: no home image, "
			    "session or disk", w);
			return (0);
		}
	return (1);
}

int
provision_place_make(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
    const char *session, const char *uuid, const char *pass,
    struct keys_place_rec *r)
{
	char	sp[KEYS_PLACE_ADDR_MAX];

	memset(r, 0, sizeof(*r));
	r->kind = KEYS_PLACE_USB;
	if (place_sess_path("", session, sp, sizeof(sp)) != 0 ||
	    snprintf(r->addr, sizeof(r->addr), "usb:%s/%s", uuid, sp) >=
	    (int)sizeof(r->addr) || keys_place_new(&r->place, home,
	    label) != 0 || keys_place_header(&r->place, pass, r->hdr,
	    sizeof(r->hdr)) != sizeof(r->hdr) ||
	    keys_screen_hash(master, pass, r->screen) != 0) {
		warnx("BACKUP DISK: %s: no place keys", session);
		explicit_bzero(r, sizeof(*r));
		return (-1);
	}
	return (0);
}

int
provision_place_put(int storefd, int placefd,
    const uint8_t master[KEYS_MASTER_LEN], const char *session,
    const struct keys_place_rec *r, const struct timespec ts[2])
{
	static const char *const	hn[2] = { "h1", "h0" };
	uint8_t				m[KEYS_MASTER_LEN];
	char				sp[KEYS_PLACE_ADDR_MAX];
	char				dir[KEYS_TT_DIR_LEN + 1];
	int				pfd = -1, tfd = -1, dfd = -1, fd, i;
	int				rc = -1;

	if (place_sess_path("", session, sp, sizeof(sp)) != 0 ||
	    keys_tt_dir(master, session, dir) != 0) {
		warnx("BACKUP DISK: %s: no session name", session);
		return (-1);
	}
	/* The place: the session's directory, h1 then h0, as a make. */
	if ((mkdirat(placefd, sp, 0700) != 0 && errno != EEXIST) ||
	    (pfd = openat(placefd, sp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("BACKUP DISK: %s", sp);
		goto out;
	}
	for (i = 0; i < 2; i++) {
		if ((fd = openat(pfd, hn[i], O_WRONLY | O_CREAT | O_EXCL |
		    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0 ||
		    write_exact(fd, r->hdr, sizeof(r->hdr), NULL) != 0 ||
		    fsync(fd) != 0) {
			warn("BACKUP DISK: %s/%s", sp, hn[i]);
			if (fd >= 0)
				(void)close(fd);
			goto out;
		}
		(void)close(fd);
	}
	if (fsync(pfd) != 0 || fsync(placefd) != 0) {
		warn("BACKUP DISK: %s", sp);
		goto out;
	}
	/* The record: the session's, in its directory in the store's tt/. */
	if ((mkdirat(storefd, POINTS_STORE_DIR, 0700) != 0 &&
	    errno != EEXIST) || (tfd = openat(storefd, POINTS_STORE_DIR,
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    (mkdirat(tfd, dir, 0700) != 0 && errno != EEXIST) ||
	    (dfd = openat(tfd, dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || keys_tt_master(master, dir, m) != 0 ||
	    place_rec_store(dfd, PLACE_REC, m, r) != 0 ||
	    utimensat(dfd, PLACE_REC, ts, AT_SYMLINK_NOFOLLOW) != 0 ||
	    futimens(dfd, ts) != 0 || futimens(tfd, ts) != 0 ||
	    fsync(tfd) != 0 || fsync(storefd) != 0) {
		warnx("BACKUP DISK: %s: no record", session);
		goto out;
	}
	rc = 0;
out:
	explicit_bzero(m, sizeof(m));
	if (pfd >= 0)
		(void)close(pfd);
	if (tfd >= 0)
		(void)close(tfd);
	if (dfd >= 0)
		(void)close(dfd);
	return (rc);
}

/*
 * Each backed-up world's place on the backup disk and its record in the
 * store (provision_place_put), each wiped once laid.  0, or -1.
 */
static int
place_puts(struct prov_keys *k, const struct prov_install *in)
{
	struct timespec	ts[2];
	size_t		w;
	int		rc = 0;

	ts[0] = ts[1] = in->stamp;
	for (w = 0; rc == 0 && w < in->nworld; w++)
		if (in->worlds[w].backup != NULL)
			rc = provision_place_put(k->storefd, in->backup_fd,
			    k->master[w], in->worlds[w].backup, &k->place[w],
			    ts);
	explicit_bzero(k->place, sizeof(k->place));
	return (rc);
}

uint8_t *
provision_seal(const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, const uint8_t *pt, size_t ptlen,
    char name[KEYS_BLOB_NAME_LEN + 1], size_t *envlen)
{
	uint8_t	*env;
	size_t	 cap = ptlen + KEYS_BLOB_OVERHEAD;

	if (keys_blob_name(master, kind, user, name) != 0) {
		warnx("provision: keys_blob_name");
		return (NULL);
	}
	if ((env = malloc(cap)) == NULL) {
		warn("malloc");
		return (NULL);
	}
	if ((*envlen = keys_blob_seal(master, name, pt, ptlen, env,
	    cap)) == 0) {
		warnx("provision: keys_blob_seal");
		free(env);
		return (NULL);
	}
	return (env);
}

/*
 * A world added, in flight: before its first file, the store holds
 * PROVISION_ADDING -- keys.wrap's bytes then, in hex, and the name of every
 * ESP blob and store file the add will make -- and loses it once keys.wrap
 * holds the new slots, or the add is undone.  A change of worlds (place
 * world) names the keys.wrap it writes and, as gone-, what it leaves,
 * GPU records too (swmdata's gpu), removed once that keys.wrap landed.
 * A crash between leaves it: provision_reclaim, at the next swmtool
 * world, finds keys.wrap byte for byte as it was (the add never landed)
 * and removes exactly those files; any other keys.wrap -- the add
 * landed, or anything since changed it -- and the journal alone goes:
 * the worst is a leak, never a loss.  Written whole or not at all
 * (provision_replace_at), so a journal that does not parse is not ours.
 */
#define ADDING_MAX	16384
#define ADDING_HEAD	"swm-adding 2\nwrap "
#define ADDING_NEXT	"next "

static int
adding_line(char *buf, size_t *n, const char *kind, const char *name)
{
	int	r = snprintf(buf + *n, ADDING_MAX - *n, "%s %s\n", kind, name);

	if (r < 0 || (size_t)r >= ADDING_MAX - *n)
		return (-1);
	*n += (size_t)r;
	return (0);
}

/* len bytes of w as hex into buf at *n, then a newline.  0, or -1. */
static int
adding_hex(const uint8_t *w, size_t len, char *buf, size_t *n)
{
	static const char	hex[] = "0123456789abcdef";
	size_t			i;

	if (ADDING_MAX - *n < 2 * len + 1)
		return (-1);
	for (i = 0; i < len; i++) {
		buf[(*n)++] = hex[w[i] >> 4];
		buf[(*n)++] = hex[w[i] & 0x0f];
	}
	buf[(*n)++] = '\n';
	return (0);
}

/* keys.wrap's bytes under espfd as hex into buf at *n, then a newline. */
static int
adding_wrap(int espfd, char *buf, size_t *n)
{
	uint8_t			w[KEYS_WRAP_WIRE_LEN + 1];
	ssize_t			r;
	int			fd;

	if ((fd = openat(espfd, PROVISION_WRAP_NAME, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, w, sizeof(w));
	(void)close(fd);
	if (r <= 0 || (size_t)r > KEYS_WRAP_WIRE_LEN)
		return (-1);
	return (adding_hex(w, (size_t)r, buf, n));
}

int
provision_blob_in_store(int kind)
{
	return (kind == KEYS_BLOB_SHARE || kind == KEYS_BLOB_PLACE ||
	    kind == KEYS_BLOB_KERNELS);
}

int
provision_world_names(const uint8_t master[KEYS_MASTER_LEN],
    const char *const user[], size_t nslot, int with,
    char names[][KEYS_BLOB_NAME_LEN + 1], size_t *nn,
    struct provision_names *l)
{
	static const int	world[] = { KEYS_BLOB_DISK, KEYS_BLOB_HOME,
	    KEYS_BLOB_PLACE, KEYS_BLOB_SHARE, KEYS_BLOB_KERNELS };
	size_t			i, ns = 2 * nslot;
	int			kind;

	for (i = 0; i < ns + sizeof(world) / sizeof(world[0]); i++) {
		kind = i < ns ? (i % 2 ? KEYS_BLOB_CONFIG : KEYS_BLOB_BOOT) :
		    world[i - ns];
		if ((kind == KEYS_BLOB_SHARE && !(with & PROVISION_W_SHARE)) ||
		    (kind == KEYS_BLOB_KERNELS &&
		    !(with & PROVISION_W_KERNELS)))
			continue;
		if (*nn == PROVISION_NAMES_MAX || l->nesp ==
		    PROVISION_NAMES_MAX || l->nstore == PROVISION_NAMES_MAX ||
		    keys_blob_name(master, kind, i < ns ? user[i / 2] : NULL,
		    names[*nn]) != 0)
			return (-1);
		if (provision_blob_in_store(kind))
			l->store[l->nstore++] = names[(*nn)++];
		else
			l->esp[l->nesp++] = names[(*nn)++];
	}
	return (0);
}

int
provision_adding(int espfd, int storefd, const struct provision_names *made,
    const struct provision_names *gone, const uint8_t *next, size_t nextlen)
{
	static const char	*kind[2][3] = { { "esp", "store", "gpu" },
	    { "gone-esp", "gone-store", "gone-gpu" } };
	const struct provision_names	*l[2] = { made, gone };
	char			 buf[ADDING_MAX];
	size_t			 n, i;
	int			 g;

	memcpy(buf, ADDING_HEAD, sizeof(ADDING_HEAD) - 1);
	n = sizeof(ADDING_HEAD) - 1;
	if (adding_wrap(espfd, buf, &n) != 0) {
		warnx("provision: %s, for journal", PROVISION_WRAP_NAME);
		return (-1);
	}
	/* The keys.wrap the change writes: landed only when it is that. */
	if (next != NULL) {
		if (ADDING_MAX - n < sizeof(ADDING_NEXT) - 1)
			return (-1);
		memcpy(buf + n, ADDING_NEXT, sizeof(ADDING_NEXT) - 1);
		n += sizeof(ADDING_NEXT) - 1;
		if (nextlen > KEYS_WRAP_WIRE_LEN ||
		    adding_hex(next, nextlen, buf, &n) != 0)
			return (-1);
	}
	for (g = 0; g < 2; g++) {
		if (l[g] == NULL)
			continue;
		for (i = 0; i < l[g]->nesp; i++)
			if (adding_line(buf, &n, kind[g][0], l[g]->esp[i]) != 0)
				return (-1);
		for (i = 0; i < l[g]->nstore; i++)
			if (adding_line(buf, &n, kind[g][1],
			    l[g]->store[i]) != 0)
				return (-1);
		for (i = 0; i < l[g]->ngpu; i++)
			if (adding_line(buf, &n, kind[g][2], l[g]->gpu[i]) != 0)
				return (-1);
	}
	/* Whole or not at all: a temporary, synced, renamed, the store too. */
	if (provision_replace_at(storefd, PROVISION_ADDING,
	    (const uint8_t *)buf, n, NULL) != 0) {
		warn("provision: %s", PROVISION_ADDING);
		return (-1);
	}
	return (0);
}

/* The install's files, each world's blobs and every image, journaled. */
static int
adding_write(struct prov_keys *k, const struct prov_install *in)
{
	static char			 names[PROVISION_NAMES_MAX]
					    [KEYS_BLOB_NAME_LEN + 1];
	static struct provision_names	 made;
	const struct prov_world		*wo;
	const char			*user[PROV_SLOTS_MAX];
	size_t				 nn = 0, w, i;

	memset(&made, 0, sizeof(made));
	for (w = 0; w < in->nworld; w++) {
		wo = &in->worlds[w];
		for (i = 0; i < wo->nslot; i++)
			user[i] = wo->slot[i].user;
		if (provision_world_names(k->master[w], user, wo->nslot,
		    PROVISION_W_SHARE, names, &nn, &made) != 0)
			return (-1);
	}
	for (i = 0; i < in->nimage; i++) {
		if (made.nstore == PROVISION_NAMES_MAX)
			return (-1);
		made.store[made.nstore++] = image_name(k, in, i);
	}
	return (provision_adding(k->espfd, in->storefd, &made, NULL, NULL, 0));
}

/* A name the journal may hold: hex, as blob names and labels are. */
static int
adding_name_ok(const char *s)
{
	size_t	n = strlen(s), i;

	if (n != KEYS_BLOB_NAME_LEN && n != 32)
		return (0);
	for (i = 0; i < n; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' &&
		    s[i] <= 'f')))
			return (0);
	return (1);
}

int
provision_reclaim(int espfd, int storefd, int gpufd)
{
	char		 buf[ADDING_MAX + 1], now[2 * KEYS_WRAP_WIRE_LEN + 2];
	char		*line, *next, *name, *wrap, *e;
	char		*nx;
	size_t		 gone = 0, n = 0;
	ssize_t		 r;
	int		 fd, landed, rc = 0, kept = 0;

	if ((fd = openat(storefd, PROVISION_ADDING, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 0 : -1);
	r = read(fd, buf, ADDING_MAX);
	(void)close(fd);
	if (r < 0)
		r = 0;
	buf[r] = '\0';
	wrap = buf + sizeof(ADDING_HEAD) - 1;
	if ((size_t)r < sizeof(ADDING_HEAD) - 1 ||
	    memcmp(buf, ADDING_HEAD, sizeof(ADDING_HEAD) - 1) != 0 ||
	    (e = strchr(wrap, '\n')) == NULL) {
		warnx("reclaim: %s is not journal this writes: left",
		    PROVISION_ADDING);
		return (-1);
	}
	*e = '\0';
	/* The keys.wrap the change writes, when the journal says it. */
	nx = NULL;
	if (strncmp(e + 1, ADDING_NEXT, sizeof(ADDING_NEXT) - 1) == 0 &&
	    (e = strchr(nx = e + sizeof(ADDING_NEXT), '\n')) != NULL)
		*e = '\0';
	else if (nx != NULL) {
		warnx("reclaim: %s is cut: left", PROVISION_ADDING);
		return (-1);
	}
	/*
	 * keys.wrap now: byte for byte the one before, not landed; the one
	 * the change writes (any other, for an add, which names none),
	 * landed; another, or none read, and nothing is removed.
	 */
	if (adding_wrap(espfd, now, &n) != 0) {
		warnx("reclaim: %s does not read: %s left", PROVISION_WRAP_NAME,
		    PROVISION_ADDING);
		return (-1);
	}
	now[n - 1] = '\0';
	if (strcmp(now, wrap) == 0)
		landed = 0;
	else if (nx == NULL || strcmp(now, nx) == 0)
		landed = 1;
	else {
		warnx("reclaim: %s is neither one before change nor "
		    "one it wrote: nothing removed, %s left",
		    PROVISION_WRAP_NAME, PROVISION_ADDING);
		return (-1);
	}
	/* Not landed: what it made goes; landed: what it left. */
	for (line = e + 1; *line != '\0'; line = next) {
		if ((next = strchr(line, '\n')) == NULL)
			break;		/* a cut line names nothing */
		*next++ = '\0';
		if (strncmp(line, "gone-", 5) == 0) {
			if (!landed)
				continue;
			line += 5;
		} else if (landed)
			continue;
		if (strncmp(line, "esp ", 4) == 0)
			fd = espfd;
		else if (strncmp(line, "store ", 6) == 0)
			fd = storefd;
		else if (strncmp(line, "gpu ", 4) == 0) {
			if (gpufd < 0) {
				kept++;
				continue;
			}
			fd = gpufd;
		} else
			continue;
		name = strchr(line, ' ') + 1;
		if (!adding_name_ok(name))
			continue;
		if (unlinkat(fd, name, 0) == 0)
			gone++;
		else if (errno != ENOENT) {
			warn("reclaim: %s", name);
			rc = -1;
		}
	}
	if (!landed)
		printf("reclaim: change of worlds cut off before keys.wrap: "
		    "%zu of files removed\n", gone);
	else if (gone > 0)
		printf("reclaim: change cut off after keys.wrap: %zu files "
		    "it left removed\n", gone);
	if (kept > 0)
		warnx("reclaim: swmdata's %s is not open: %d GPU records stay, "
		    "opened by nothing", SESSION_GPU_DIR, kept);
	if (rc == 0 && (unlinkat(storefd, PROVISION_ADDING, 0) != 0 ||
	    fsync(storefd) != 0 || fsync(espfd) != 0)) {
		warn("reclaim: %s", PROVISION_ADDING);
		rc = -1;
	}
	return (rc != 0 ? -1 : 1);
}

/*
 * provision_seal as a new file under dirfd, named as it names it.  0,
 * or -1.
 */
static int
seal_into(int dirfd, char name[KEYS_BLOB_NAME_LEN + 1],
    const uint8_t master[KEYS_MASTER_LEN], int kind, const char *user,
    const uint8_t *pt, size_t ptlen)
{
	uint8_t	*env;
	size_t	 envlen;
	int	 rc;

	if ((env = provision_seal(master, kind, user, pt, ptlen, name,
	    &envlen)) == NULL)
		return (-1);
	rc = write_new_at(dirfd, name, env, envlen);
	free(env);
	return (rc);
}

/*
 * A blob sealed into the ESP, the next of k's blobs there, recorded so
 * a failure removes it.  0, or -1.
 */
static int
seal_blob(struct prov_keys *k, const uint8_t master[KEYS_MASTER_LEN],
    int kind, const char *user, const uint8_t *pt, size_t ptlen)
{
	if (seal_into(k->espfd, k->blob[k->nblob], master, kind, user, pt,
	    ptlen) != 0)
		return (-1);
	k->nblob++;
	return (0);
}

/*
 * A blob of kind, pt sealed under world w's master, into the store as
 * the next of k's blobs there: 0, or -1.
 */
static int
sblob_put(struct prov_keys *k, size_t w, int kind, const uint8_t *pt,
    size_t ptlen)
{
	if (seal_into(k->storefd, k->sblob[k->nsblob], k->master[w], kind,
	    NULL, pt, ptlen) != 0)
		return (-1);
	k->nsblob++;
	return (0);
}

/*
 * One share blob per world in the store, each sealed under its master
 * (the monitor, which holds the master and mounts swmdata, opens it): a
 * sharing world's its own share's key, made here, and label,
 * k->share[w] -- no world holds another's; every
 * other's "none", zeros of one length.  The store shows one blob of one
 * size per world, whatever shares.  0, or -1.
 */
static int
share_blobs(struct prov_keys *k, const struct prov_install *in)
{
	static const uint8_t	 none[KEYS_SHARE_BLOB_LEN];
	size_t			 w, i;

	for (i = 0; i < in->nimage; i++)
		if (in->images[i].share) {
			w = in->images[i].world;
			if (keys_random(k->share[w], KEYS_SHARE_KEY_LEN) != 0) {
				warnx("keys_random (share key)");
				return (-1);
			}
			memcpy(k->share[w] + KEYS_SHARE_KEY_LEN,
			    in->images[i].label, strlen(in->images[i].label));
		}
	for (w = 0; w < in->nworld; w++)
		if (sblob_put(k, w, KEYS_BLOB_SHARE,
		    in->worlds[w].share ? k->share[w] : none,
		    KEYS_SHARE_BLOB_LEN) != 0)
			return (-1);
	return (0);
}

/*
 * The world's record for each world, the decoy too, all zeros: no
 * setting set (doc/design-settings.md).  Every world has one blob of one
 * size, so its presence names no world; F12 writes a world's in place,
 * at its size.  0, or -1.
 */
static int
place_blobs(struct prov_keys *k, const struct prov_install *in)
{
	static const uint8_t	 none[KEYS_PLACE_REC_LEN];
	size_t			 w;

	for (w = 0; w < in->nworld; w++)
		if (sblob_put(k, w, KEYS_BLOB_PLACE, none, sizeof(none)) != 0)
			return (-1);
	return (0);
}

/*
 * One image, idx: made under the store, formatted under its key -- a
 * root's derived from its label, a kernel store's from its name, a
 * home's the world's home key, a share's the one share_blobs made and
 * sealed for its world -- and, with a fill, mounted and filled, then
 * closed.  cryptsetup takes it by a path bound to the open store,
 * /proc/<pid>/fd/<storefd>/<label>: whatever becomes of the store's
 * name, it reaches the directory this call made and opened.  Its
 * mapping and mount are k's (imgmap, imgmnt); on failure keys_done
 * closes them.  It mounts nosuid and nodev, not noexec: a fill may
 * chroot into the root it lays.  0, or -1.
 */
static int
make_image(struct prov_keys *k, const struct prov_install *in, size_t idx)
{
	const struct prov_image	*im = &in->images[idx];
	const char		*label = image_name(k, in, idx);
	char			 name[PROVISION_MAPNAME_MAX];
	char			 mapper[sizeof("/dev/mapper/") - 1 +
				    PROVISION_MAPNAME_MAX];
	char			*path;
	int			 rc = -1;

	if (alloc_image(k->storefd, label, im->bytes != 0 ? im->bytes :
	    PROVISION_IMAGE_DEFAULT_BYTES) != 0)
		goto fail;
	k->nimg++;
	if (asprintf(&path, "/proc/%ld/fd/%d/%s", (long)getpid(), k->storefd,
	    label) < 0) {
		warn("asprintf");
		goto fail;
	}
	(void)snprintf(name, sizeof(name), "swmimg-%ld-%zu", (long)getpid(),
	    idx);
	(void)snprintf(mapper, sizeof(mapper), "/dev/mapper/%s", name);
	if (im->share)
		memcpy(k->vkey, k->share[im->world], sizeof(k->vkey));
	else if (im->home)
		memcpy(k->vkey, k->home[im->world], sizeof(k->vkey));
	else if (keys_data_key(k->master[im->world], label, k->vkey) != 0) {
		warnx("keys_data_key");
		goto out;
	}
	if (luks_make(k, path, NULL, name, k->imgmap) != 0)
		goto out;
	if (im->fill != NULL && (mount_private(mapper, MS_NOSUID | MS_NODEV,
	    k->imgmnt) != 0 || fill_image(in, idx, k->imgmnt) != 0))
		goto out;
	rc = provision_image_close(k->imgmnt, k->imgmap, 0);
out:
	explicit_bzero(k->vkey, sizeof(k->vkey));
	if (im->share)		/* last use */
		explicit_bzero(k->share[im->world], sizeof(k->share[0]));
	free(path);
	if (rc == 0)
		return (0);
fail:
	warnx("provision: image %zu not made", idx);
	return (-1);
}

/*
 * The one image in says made in the store with k's keys, which are
 * done with after; and gone again when it was not made.  make_image's
 * status.
 */
static int
image_one(struct prov_keys *k, int storefd, const struct prov_install *in,
    const char *label)
{
	int	rc;

	k->storefd = storefd;
	rc = make_image(k, in, 0);
	k->storefd = -1;	/* the caller's */
	keys_done(k, rc != 0);
	if (rc != 0)
		(void)unlinkat(storefd, label, 0);	/* a random name */
	return (rc);
}

int
provision_share(int storefd, const char *label, uint64_t bytes,
    uint8_t pt[KEYS_SHARE_BLOB_LEN], const char *const *fill)
{
	struct prov_image	 im = { 0, label, 0, 1, bytes /
	    PROVISION_SECTOR_BYTES * PROVISION_SECTOR_BYTES, fill, 0 };
	struct prov_install	 in = { .images = &im, .nimage = 1 };
	struct prov_keys	*k;

	if ((k = keys_pages()) == NULL)
		return (-1);
	memcpy(pt + KEYS_SHARE_KEY_LEN, label, strlen(label));
	memcpy(k->share[0], pt, KEYS_SHARE_KEY_LEN);	/* im is world 0 */
	return (image_one(k, storefd, &in, label));
}

int
provision_image_make(int storefd, const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t *home, const char *label, uint64_t bytes,
    const char *const *fill)
{
	struct prov_image	 im = { 0, label, home != NULL, 0, bytes /
	    PROVISION_SECTOR_BYTES * PROVISION_SECTOR_BYTES, fill, 0 };
	struct prov_install	 in = { .images = &im, .nimage = 1 };
	struct prov_keys	*k;

	if ((k = keys_pages()) == NULL)
		return (-1);
	memcpy(k->master[0], master, KEYS_MASTER_LEN);
	if (home != NULL)
		memcpy(k->home[0], home, KEYS_HOME_KEY_LEN);
	return (image_one(k, storefd, &in, label));
}

int
provision_image_open(int fd, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, char *map, char *mnt)
{
	static const uint8_t	 none[KEYS_DATA_KEY_LEN];
	struct secret		 vk = { -1, NULL, 0, "" };
	char			 path[sizeof("/proc//fd/") + 2 * 20];
	char			 mapper[sizeof("/dev/mapper/") - 1 +
				    PROVISION_MAPNAME_MAX];
	int			 rc;

	map[0] = mnt[0] = '\0';
	/* The key made in the memfd's locked pages: its one copy. */
	if (secret_open(&vk, none, sizeof(none)) != 0)
		return (-1);
	(void)snprintf(path, sizeof(path), "/proc/%ld/fd/%d", (long)getpid(),
	    fd);
	/* One per image: update maps every root of a world at once. */
	(void)snprintf(mapper, sizeof(mapper),
	    "/dev/mapper/swmimg-%ld-add-%.8s", (long)getpid(), label);
	if ((rc = keys_data_key(master, label, vk.map)) != 0)
		warnx("keys_data_key");
	else {
		/* fd's file, flocked: cryptsetup's own lock would wait. */
		const char *const	av[] = { "cryptsetup", "open", "--type",
		    "luks2", "--disable-locks", "--volume-key-file", vk.path,
		    path, mapper + sizeof("/dev/mapper/") - 1, NULL };

		rc = run_tool("cryptsetup open", av, NULL);
	}
	secret_close(&vk);
	if (rc != 0)
		return (-1);
	(void)strlcpy(map, mapper + sizeof("/dev/mapper/") - 1,
	    PROVISION_MAPNAME_MAX);
	return (mount_private(mapper, MS_NOSUID | MS_NODEV, mnt));
}

/*
 * Whether an add seals its NIC records past keys.wrap (nic_records):
 * its masters' last use, then, not its last image.
 */
#define NICS_PAST_WRAP(in)	((in)->wrap != NULL && ((in)->nnic > 0 || \
				    (in)->nrom > 0 || (in)->nnicrec > 0) && \
				    (in)->swmdata_dir != NULL)

/*
 * The master and home key of every world with no image from index from
 * on: their last use is behind them (the blobs and keys.wrap come first),
 * so they are wiped now, not at the end -- but an add's with NIC records
 * past keys.wrap (NICS_PAST_WRAP), wiped there.
 */
static void
worlds_done(struct prov_keys *k, const struct prov_install *in, size_t from)
{
	size_t	w, i;

	for (w = 0; w < in->nworld && !NICS_PAST_WRAP(in); w++) {
		for (i = from; i < in->nimage; i++)
			if (in->images[i].world == w)
				break;
		if (i == in->nimage) {
			explicit_bzero(k->master[w], sizeof(k->master[w]));
			explicit_bzero(k->home[w], sizeof(k->home[w]));
		}
	}
}

/*
 * swmdata, k->swmfd: formatted under the disk key, labelled, mounted, and
 * its image store made -- SESSION_IMAGE_STORE, the directory a world sees
 * at SESSION_IMAGE_ROOT, since it mounts swmdata at SESSION_SWMDATA_ROOT.
 * The store is root's, 0755, opened once; the images are made under the
 * fd.  swmdata mounts as the dom0 mounts it: noexec, nosuid, nodev.  Its
 * mapping and mount are k's (swmmap, swmmnt).  The disk key's last use is
 * here.  0, or -1.
 */
static int
swmdata_make(struct prov_keys *k)
{
	char	name[PROVISION_MAPNAME_MAX];
	char	mapper[sizeof("/dev/mapper/") - 1 + PROVISION_MAPNAME_MAX];
	char	path[sizeof("/proc//fd/") + 2 * 20];
	int	dfd;

	(void)snprintf(name, sizeof(name), "swmdata-%ld", (long)getpid());
	(void)snprintf(mapper, sizeof(mapper), "/dev/mapper/%s", name);
	(void)snprintf(path, sizeof(path), "/proc/%ld/fd/%d", (long)getpid(),
	    k->swmfd);
	memcpy(k->vkey, k->disk, sizeof(k->vkey));
	explicit_bzero(k->disk, sizeof(k->disk));
	if (luks_make(k, path, PROVISION_SWMDATA_LABEL, name, k->swmmap) != 0 ||
	    mount_private(mapper, MS_NOEXEC | MS_NOSUID | MS_NODEV,
	    k->swmmnt) != 0)
		return (-1);
	if ((dfd = open(k->swmmnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("open %s", k->swmmnt);
		return (-1);
	}
	if (mkdirat(dfd, SESSION_IMAGE_STORE, 0700) != 0 ||
	    (k->storefd = openat(dfd, SESSION_IMAGE_STORE, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    fchmod(k->storefd, 0755) != 0) {
		warn("image store %s", SESSION_IMAGE_STORE);
		(void)close(dfd);
		return (-1);
	}
	(void)close(dfd);
	return (0);
}

/*
 * byol's store (doc/design-byol-timetravel.md), on the opened LUKS2
 * mapping: XFS with reflink, labelled as a dom0's swmdata, mounted at mnt
 * as the dom0 mounts swmdata (noexec, nosuid, nodev), root's, 0700, for
 * the install's steps after (not in a namespace of its own, as dom0's);
 * its image store, root's alone, and the points' directory in it.  *bytes
 * the mapping's size, in whole sectors.  The image store's fd, or -1
 * said.
 */
int
provision_store_fs(const char *mapping, const char *mnt, uint64_t *bytes)
{
	const char	*mkstore[] = { "mkfs.xfs", "-q", "-f", "-m",
			    "reflink=1", "-L", INSTALL_LABEL_SWMDATA, mapping,
			    NULL };
	int		 fd, dfd = -1, sfd = -1;

	if ((fd = open(mapping, O_RDONLY | O_CLOEXEC)) < 0 ||
	    ioctl(fd, BLKGETSIZE64, bytes) != 0) {
		warn("the size of %s", mapping);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	*bytes = *bytes / PROVISION_SECTOR_BYTES * PROVISION_SECTOR_BYTES;
	if (run_tool("make the store (xfs)", mkstore, NULL) != 0)
		return (-1);
	if ((mkdir(mnt, 0700) != 0 && errno != EEXIST) ||
	    mount(mapping, mnt, "xfs", MS_NOEXEC | MS_NOSUID | MS_NODEV,
	    NULL) != 0) {
		warn("mount the store at %s", mnt);
		return (-1);
	}
	if ((dfd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchmod(dfd, 0700) != 0 ||
	    mkdirat(dfd, SESSION_IMAGE_STORE, 0700) != 0 ||
	    (sfd = openat(dfd, SESSION_IMAGE_STORE, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    mkdirat(sfd, POINTS_STORE_DIR, 0700) != 0) {
		warn("the store's image store at %s", mnt);
		if (sfd >= 0)
			(void)close(sfd);
		sfd = -1;
	}
	if (dfd >= 0)
		(void)close(dfd);
	return (sfd);
}

int
provision_store_map(const char *mapping, const char *name, const char *mnt,
    const uint8_t *key, size_t len)
{
	struct secret	 dk = { -1, NULL, 0, "" };
	const char	*av[PLAN_STORE_ARGV];
	int		 rc;

	if (secret_open(&dk, key, len) != 0)
		return (-1);
	plan_store_argv(av, "attach", mapping, name, mnt, dk.path);
	rc = run_tool("map the root", av, NULL);
	secret_close(&dk);		/* its last use */
	return (rc);
}

int
provision_store_make(const char *mapping, const char *name, const char *mnt,
    const char *uuid)
{
	uint8_t		 disk[KEYS_DISK_KEY_LEN];
	char		 slot[PROVISION_SLOTPASS_LEN * 2 + 1];
	char		 img[PATH_MAX], u[64];
	uint64_t	 bytes;
	int		 sfd = -1, rc = -1;

	if ((size_t)snprintf(u, sizeof(u), "uuid=%s", uuid) >= sizeof(u) ||
	    (size_t)snprintf(img, sizeof(img), "%s/%s/%s", mnt,
	    SESSION_IMAGE_STORE, SESSION_STORE_ROOT_IMG) >= sizeof(img)) {
		warnx("store: a name too long");
		return (-1);
	}
	if ((sfd = provision_store_fs(mapping, mnt, &bytes)) < 0)
		return (-1);
	/*
	 * The root's image LUKS2 of its own under the disk key, made here
	 * (decision 6): its points and copies ciphertext.  preboot make reads
	 * it back from the mapping and seals it.
	 */
	if (mlock(disk, sizeof(disk)) != 0)
		warn("store: mlock");	/* on: the box may lack it */
	if (alloc_image(sfd, SESSION_STORE_ROOT_IMG, bytes) != 0 ||
	    keys_random(disk, sizeof(disk)) != 0)
		goto out;
	rc = luks_format(disk, sizeof(disk), img, NULL, slot);
	explicit_bzero(slot, sizeof(slot));	/* the throwaway slot's */
	if (rc != 0 ||
	    provision_store_map(mapping, name, mnt, disk, sizeof(disk)) != 0) {
		rc = -1;
		goto out;
	}
	explicit_bzero(disk, sizeof(disk));
	{
		char		 ss[16], root[PATH_MAX];
		const char	*mkroot[] = { "mkfs.xfs", "-q", "-f", "-s",
				    ss, "-m", u, "-L", INSTALL_LABEL_ROOT,
				    root, NULL };

		(void)snprintf(ss, sizeof(ss), "size=%d",
		    PROVISION_SECTOR_BYTES);
		(void)snprintf(root, sizeof(root), "/dev/mapper/%s"
		    SESSION_STORE_ROOT_SUFFIX, name);
		rc = run_tool("make the root (xfs) in its image", mkroot, NULL);
	}
out:
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(slot, sizeof(slot));
	(void)close(sfd);
	return (rc);
}

/*
 * Each world's record of each NIC found with no ROM image (in->nic), for
 * the worlds made -- an install's every one, an add's one -- sealed under
 * its master into swmdata's SESSION_GPU_DIR, root's, 0700, as F9's
 * approval seals one, approved at install (F9 says so): its first boot's
 * probe reads "no ROM image" and finds it approved.  Then the devices
 * approved at install: each ROM's record (in->rom) as F9's, each NIC's
 * (in->nicrec, KEYS_BLOB_NIC) as F5's; the monitor's start applies them
 * (monitor_nic_here) before any session.  An install's into its swmdata,
 * before its images; an add's into swmdata_dir, past keys.wrap
 * (provision); neither, none.  0, or -1.
 */
static int
nic_records(struct prov_keys *k, const struct prov_install *in)
{
	struct gpu_rom_rec	rec;
	uint8_t			pt[GPU_ROM_REC_LEN];
	uint8_t			npt[GPU_NIC_REC_LEN];
	char			ident[GPU_ROM_ID_LEN];
	char			name[KEYS_BLOB_NAME_LEN + 1];
	const char		*mnt;
	size_t			w, i;
	struct stat		sb;
	int			dfd, gfd = -1, made, rc = -1;

	mnt = k->swmfd >= 0 ? k->swmmnt : in->swmdata_dir;
	if ((in->nnic == 0 && in->nrom == 0 && in->nnicrec == 0) ||
	    mnt == NULL)
		return (0);
	if ((dfd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("swmdata");
		goto out;
	}
	/*
	 * Made here, synced into swmdata; there, root's alone, as the
	 * monitor takes it (monitor_gpu_dir_open).
	 */
	made = mkdirat(dfd, SESSION_GPU_DIR, 0700) == 0;
	if ((!made && errno != EEXIST) || (made && fsync(dfd) != 0) ||
	    (gfd = openat(dfd, SESSION_GPU_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || fstat(gfd, &sb) != 0 ||
	    sb.st_uid != 0 || (sb.st_mode & 077) != 0) {
		warn("swmdata/%s", SESSION_GPU_DIR);
		goto out;
	}
	for (w = 0; w < in->nworld; w++)
		for (i = 0; i < in->nnic; i++) {
			memset(&rec, 0, sizeof(rec));
			rec.id = in->nic[i];
			rec.src = GPU_ROM_SRC_NONE;
			rec.when = (uint64_t)in->stamp.tv_sec;
			rec.how = GPU_ROM_HOW_INSTALL;
			gpu_rom_rec_pack(&rec, pt);
			if (gpu_rom_ident(&rec.id, ident, sizeof(ident)) != 0 ||
			    seal_into(gfd, name, k->master[w], KEYS_BLOB_GPU,
			    ident, pt, sizeof(pt)) != 0)
				goto out;
		}
	for (w = 0; w < in->nworld; w++) {
		for (i = 0; i < in->nrom; i++) {
			gpu_rom_rec_pack(&in->rom[i], pt);
			if (gpu_rom_ident(&in->rom[i].id, ident,
			    sizeof(ident)) != 0 || seal_into(gfd, name,
			    k->master[w], KEYS_BLOB_GPU, ident, pt,
			    sizeof(pt)) != 0)
				goto out;
		}
		for (i = 0; i < in->nnicrec; i++) {
			gpu_nic_rec_pack(&in->nicrec[i], npt);
			if (gpu_rom_ident(&in->nicrec[i].id, ident,
			    sizeof(ident)) != 0 || seal_into(gfd, name,
			    k->master[w], KEYS_BLOB_NIC, ident, npt,
			    sizeof(npt)) != 0)
				goto out;
		}
	}
	if (fsync(gfd) != 0) {
		warn("fsync swmdata/%s", SESSION_GPU_DIR);
		goto out;
	}
	log_only("NIC records: %zu, no ROM image, for each world\n", in->nnic);
	for (i = 0; i < in->nnicrec; i++)
		log_only("NIC %s: approved at install\n",
		    in->nicrec[i].id.addr);
	for (i = 0; i < in->nrom; i++)
		log_only("ROM %s: approved at install\n", in->rom[i].id.addr);
	rc = 0;
out:
	if (gfd >= 0)
		(void)close(gfd);
	if (dfd >= 0)
		(void)close(dfd);
	return (rc);
}

int
provision_check(const struct prov_install *in)
{
	uint8_t	*pt;
	int	 ok;

	if (in == NULL) {
		warnx("provision: no install");
		return (-1);
	}
	if ((pt = malloc(KEYS_CONFIG_MAX)) == NULL) {
		warn("malloc");
		return (-1);
	}
	ok = install_ok(in, pt);
	explicit_bzero(pt, KEYS_CONFIG_MAX);	/* it names the worlds */
	free(pt);
	return (ok ? 0 : -1);
}

int
provision(const struct prov_install *in)
{
	struct prov_keys	*k = NULL;
	struct prov_sig		 sig;
	const struct prov_world	*wo;
	const struct prov_slot	*s;
	struct stat		 sb;
	struct keys_config	 cf;
	uint8_t			 id[KEYS_ID_LEN], *pt;
	uint8_t			 fwdg[KEYS_CONFIG_FW_LEN];
	uint8_t			 dg[KEYS_HASH_LEN];	/* the TOTP seal's */
	size_t			 w, i, n, wlen;
	int			 rc = -1, espfd = -1, swmfd = -1, there;
	int			 renamed = 0, have_fw = 0, journaled = 0;
	int			 renamed_totp = 0;

	if (in == NULL) {
		warnx("provision: no install");
		return (-1);
	}
	if ((pt = malloc(KEYS_CONFIG_MAX)) == NULL) {
		warn("malloc");
		return (-1);
	}
	explicit_bzero(id, sizeof(id));
	if (!install_ok(in, pt))
		goto early;

	/*
	 * The ESP, opened once and never through a link; every file goes in
	 * by name under it.  One that already holds a keys.wrap (or a link
	 * of that name) is some install's: refused before any work.  So is a
	 * swmdata that does not open as one (swmdata_open).
	 */
	if ((espfd = open(in->esp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("ESP %s", in->esp);
		goto early;
	}
	if (in->wrap == NULL && ((there = fstatat(espfd, PROVISION_WRAP_NAME,
	    &sb, AT_SYMLINK_NOFOLLOW)) == 0 || errno != ENOENT)) {
		if (there == 0)
			warnx("ESP %s: %s is there already", in->esp,
			    PROVISION_WRAP_NAME);
		else
			warn("ESP %s: %s", in->esp, PROVISION_WRAP_NAME);
		goto early;
	}
	if (in->swmdata != NULL && (swmfd = swmdata_open(in->swmdata)) < 0)
		goto early;
	if (provision_hold(&sig) != 0)
		goto early;
	if ((k = keys_pages()) == NULL)
		goto out;
	k->espfd = espfd;
	k->swmfd = swmfd;
	espfd = swmfd = -1;		/* k owns them now */

	/*
	 * The keys: the disk key, a master per world, a home key per world
	 * with a home.  Then one keys.wrap in memory: each slot wraps its
	 * world's master under its credential.
	 */
	if (in->wrap != NULL) {
		memcpy(k->disk, in->disk, sizeof(k->disk));
		k->kw = *in->wrap;
	} else if (keys_random(k->disk, sizeof(k->disk)) != 0) {
		warnx("keys_random (disk key)");
		goto out;
	} else {
		keys_init(&k->kw);
		/* US is none: the wire as before, any stub reads it. */
		if (in->kbd != NULL && strcmp(in->kbd, "us") != 0)
			(void)strlcpy(k->kw.layout, in->kbd,
			    sizeof(k->kw.layout));
		if (keys_random(id, sizeof(id)) != 0 ||
		    keys_set_id(&k->kw, id, sizeof(id)) != 0) {
			warnx("keys.wrap id");
			goto out;
		}
		/*
		 * dom0's TOTP codes: the install's seal laid on the ESP and
		 * the mark on, in this keys.wrap; none, or one not laid, off
		 * (swmtool totp on, after, turns them on).  A write that failed
		 * after its rename left the seal: it goes, or the install
		 * fails, never a seal with the mark off.
		 */
		if (in->totp != NULL && provision_replace_at(k->espfd,
		    KEYS_TOTP_ESP_FILE, in->totp, in->totp_len,
		    &renamed_totp) == 0) {
			keys_hash(dg, in->totp, in->totp_len);
			keys_totp_mark(&k->kw, k->disk, 1, dg);
		} else {
			if (in->totp != NULL && renamed_totp &&
			    unlinkat(k->espfd, KEYS_TOTP_ESP_FILE, 0) != 0 &&
			    errno != ENOENT) {
				warn("totp: seal: not removed");
				goto out;
			}
			if (in->totp != NULL)
				warnx("totp: seal not laid; codes off");
			keys_totp_mark(&k->kw, k->disk, 0, NULL);
		}
	}
	for (w = 0; w < in->nworld; w++) {
		wo = &in->worlds[w];
		if (keys_gen_master(k->master[w]) != 0) {
			warnx("keys_gen_master");
			goto out;
		}
		if (keys_blob_name(k->master[w], KEYS_BLOB_KERNELS, NULL,
		    k->kname[w]) != 0) {
			warnx("provision: keys_blob_name");
			goto out;
		}
		if (wo->home && keys_random(k->home[w],
		    sizeof(k->home[w])) != 0) {
			warnx("keys_random (home key)");
			goto out;
		}
		for (i = 0; i < wo->nslot; i++)
			if (keys_slot_add(&k->kw, KEYS_SLOT_PASSWORD,
			    k->master[w], wo->slot[i].user, wo->slot[i].pass,
			    0) < 0) {
				warnx("keys_slot_add (world %zu slot %zu)",
				    w, i);
				goto out;
			}
		/* Its backup place's keys and header: slot A's password. */
		if (wo->backup != NULL && provision_place_make(k->master[w],
		    k->home[w], home_label(in, w), wo->backup,
		    in->backup_uuid, wo->slot[0].pass, &k->place[w]) != 0)
			goto out;
	}
	if ((wlen = keys_serialize(&k->kw, k->wrapbuf,
	    sizeof(k->wrapbuf))) == 0) {
		warnx("keys_serialize");
		goto out;
	}
	/* The passwords' last use: keys.wrap is built.  Gone before any fill. */
	passwords_done(in);

	/*
	 * The firmware every world's config names by its digest: a new
	 * install's, sealed below; a world added takes the opener's.
	 */
	if (in->wrap == NULL && in->fw_len > 0) {
		/* What the stub would refuse is not sealed: none, said. */
		if (keys_firmware_cpio(in->fw, in->fw_len, NULL, 0) == 0)
			warnx("provision: firmware does not check: none "
			    "laid down");
		else {
			keys_firmware_digest(in->fw, in->fw_len, fwdg);
			have_fw = 1;
		}
	} else if (in->wrap != NULL && in->fw_dg != NULL) {
		memcpy(fwdg, in->fw_dg, sizeof(fwdg));
		have_fw = 1;
	}

	/*
	 * The blobs, each named from its world's master: per slot the boot
	 * image (already release-signed: the installer never holds that key)
	 * and the config; per world the disk key, and the home key if any.
	 * A crash from here to keys.wrap leaves blobs and no keys.wrap: not an
	 * install, and the installer makes the ESP afresh.  A world added
	 * leaves them, and its images, with no slot to open them: they stay.
	 */
	if (in->wrap != NULL) {
		if (adding_write(k, in) != 0)
			goto out;
		journaled = 1;
	}
	for (w = 0; w < in->nworld; w++) {
		wo = &in->worlds[w];
		for (i = 0; i < wo->nslot; i++) {
			s = &wo->slot[i];
			if (seal_blob(k, k->master[w], KEYS_BLOB_BOOT,
			    s->user, s->image, s->imagelen) != 0)
				goto out;
			/* The firmware this world takes, by its digest. */
			cf = s->config;
			cf.f[KEYS_CONFIG_FW] = have_fw ? fwdg : NULL;
			cf.len[KEYS_CONFIG_FW] = have_fw ? sizeof(fwdg) : 0;
			n = provision_config(&cf, s->image, s->imagelen, pt);
			if (seal_blob(k, k->master[w], KEYS_BLOB_CONFIG,
			    s->user, pt, n) != 0)
				goto out;
		}
		if (seal_blob(k, k->master[w], KEYS_BLOB_DISK, NULL, k->disk,
		    sizeof(k->disk)) != 0)
			goto out;
		if (wo->home && seal_blob(k, k->master[w], KEYS_BLOB_HOME,
		    NULL, k->home[w], sizeof(k->home[w])) != 0)
			goto out;
	}
	/*
	 * The machine's firmware, one blob for every world, under the disk
	 * key's and its digest's firmware master (keys_firmware_master).  A
	 * new install only: a world added finds it there.
	 */
	if (in->wrap == NULL && have_fw) {
		uint8_t	fwm[KEYS_MASTER_LEN];
		int	sealed;

		keys_firmware_master(k->disk, fwdg, fwm);
		sealed = seal_blob(k, fwm, KEYS_BLOB_FIRMWARE, NULL, in->fw,
		    in->fw_len);
		explicit_bzero(fwm, sizeof(fwm));
		if (sealed != 0)
			goto out;
	}
	if (fsync(k->espfd) != 0) {
		warn("fsync %s", in->esp);
		goto out;
	}
	/* With swmdata, every world's share blob first, under its master. */
	if (in->wrap != NULL && (k->storefd = fcntl(in->storefd,
	    F_DUPFD_CLOEXEC, 0)) < 0) {
		warn("image store");
		goto out;
	}
	if ((k->swmfd >= 0 && (swmdata_make(k) != 0 ||
	    nic_records(k, in) != 0)) ||
	    (k->storefd >= 0 && (share_blobs(k, in) != 0 ||
	    place_blobs(k, in) != 0 || place_puts(k, in) != 0)))
		goto out;
	worlds_done(k, in, 0);

	/*
	 * swmdata and the images in it, each under its key, each key wiped
	 * after its last image; closed, and swmdata durable, before
	 * keys.wrap.  With no swmdata the disk key's last use was its blobs.
	 */
	if (k->storefd >= 0) {
		for (i = 0; i < in->nimage; i++) {
			if (make_image(k, in, i) != 0)
				goto out;
			worlds_done(k, in, i + 1);
		}
		if (store_stamp(k, in) != 0 || (in->wrap != NULL &&
		    fsync(k->storefd) != 0) || swmdata_close(k, 0) != 0)
			goto out;
		if (k->swmfd >= 0 && fsync(k->swmfd) != 0) {
			warn("fsync swmdata");
			goto out;
		}
	}
	explicit_bzero(k->disk, sizeof(k->disk));

	/*
	 * keys.wrap last: an ESP with a keys.wrap is a whole install.  A
	 * world added: the wrap with its slots, over the old.
	 */
	if (in->wrap != NULL && in->crash_test == PROVISION_CRASH_BEFORE)
		_exit(9);	/* a test's crash: provision_reclaim's to find */
	if (in->wrap != NULL) {
		if (provision_replace_at(k->espfd, PROVISION_WRAP_NAME,
		    k->wrapbuf, wlen, &renamed) != 0) {
			/* Past the rename its slots are live: nothing goes. */
			if (renamed)
				warnx("provision: %s holds world; it may "
				    "not be on disk yet", PROVISION_WRAP_NAME);
			goto out;
		}
		if (in->crash_test == PROVISION_CRASH_AFTER)
			_exit(9);	/* landed, the journal still there */
		/* Landed: the journal goes at once, the window short. */
		if (unlinkat(in->storefd, PROVISION_ADDING, 0) == 0)
			(void)fsync(in->storefd);
		journaled = 0;
		/*
		 * Its NIC records, past the wrap: an add that fails or is
		 * cut off leaves none, sealed under a master no slot holds.
		 * None written is no failure: F9 asks at its first boot.
		 */
		if (nic_records(k, in) != 0)
			warnx("provision: world's NIC records are not "
			    "written: F9 asks at first boot");
		for (i = 0; i < in->nworld; i++) {
			explicit_bzero(k->master[i], sizeof(k->master[i]));
			explicit_bzero(k->home[i], sizeof(k->home[i]));
		}
	} else if (write_new_at(k->espfd, PROVISION_WRAP_NAME, k->wrapbuf,
	    wlen) != 0)
		goto out;
	else if (fsync(k->espfd) != 0) {
		warn("fsync %s", in->esp);
		(void)unlinkat(k->espfd, PROVISION_WRAP_NAME, 0);
		goto out;
	}
	rc = 0;
out:
	if (k != NULL)
		passwords_done(in);	/* keys were made: on every path */
	/* A world added and failed: its images and share blob go too. */
	if (k != NULL && rc != 0 && in->wrap != NULL && !renamed) {
		(void)provision_image_close(k->imgmnt, k->imgmap, 1);
		for (i = 0; i < k->nimg; i++)
			(void)unlinkat(in->storefd, image_name(k, in, i), 0);
		for (i = 0; i < k->nsblob; i++)
			(void)unlinkat(in->storefd, k->sblob[i], 0);
	}
	keys_done(k, rc != 0 && !renamed);
	/*
	 * Undone above: no journal.  Failed past the rename: kept, for the
	 * reclaim to judge by the keys.wrap that reached the disk.
	 */
	if (journaled && !renamed &&
	    unlinkat(in->storefd, PROVISION_ADDING, 0) == 0)
		(void)fsync(in->storefd);
	provision_release(&sig);
early:
	if (espfd >= 0)
		(void)close(espfd);
	if (swmfd >= 0)
		(void)close(swmfd);
	explicit_bzero(pt, KEYS_CONFIG_MAX);	/* it names the worlds */
	free(pt);
	explicit_bzero(id, sizeof(id));
	return (rc);
}
