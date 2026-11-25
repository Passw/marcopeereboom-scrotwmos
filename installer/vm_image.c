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
 * swmtool vm's base images, and the VMs made from them (design:
 * doc/design-byol-vms.md, "Images and clones").
 *
 *   swmtool vm create <name> <image> <size> [-s disk] [-n nics] [-p]
 *   swmtool vm pass <name>
 *   swmtool vm clone <src> <dst>
 *   swmtool vm rm <name> [-k]
 *   swmtool vm image list
 *   swmtool vm image rm <image>
 *   swmtool vm image build <os> ...
 *
 * An image is VM_IMAGES/<image>.qcow2, built once by its builder, 0444,
 * never changed; beside it <image>.sha256, <image>.log, and the OS's
 * fragment, <image>.yaml, when it has one.  build picks the builder by
 * its OS (void: vm_image_void.c; a recipe, fedora-45:
 * vm_image_fedora.c; openbsd-8.0: vm_image_openbsd.c); each ends in
 * vm_image_seal, which lays the sum, the fragment and the disk, the log
 * made 0444.  A VM made from it has its own ids (vm_ids); a sparse
 * qcow2 copy of it its disk, VM_DIR/<name>.qcow2, theirs; its seed,
 * VM_DIR/<name>.seed.img, theirs and 0400; and its YAML:
 * the base options, the image's fragment, the size's (VM_RECIPES_ETC's,
 * else VM_RECIPES's sizes/<size>.yaml), each key of a later one
 * replacing an earlier's, then the disk, the seed, and each NIC an item
 * of nic appended (vm_nic.c: -n's lan0, vmfull0, vmguest0, vmisolated0,
 * a comma list; on each but lan0 an address picked).  A size's disk key is
 * the disk's size, no option of qemu's: taken out.  A fragment's vars, a
 * UEFI image's, is its vars template: copied to VM_DIR/<name>.vars.fd, the
 * VM's own, its pflash drive added.
 *
 * The seed is a small vfat file system, label SWMSEED, the image's first
 * boot script's to read: hostname, user, authorized_keys, update, id,
 * passhash, and for each NIC on a bridge of vm_brs nat_mac, nat_addr,
 * nat_gw, nat_dns, the second's nat1_, the third's nat2_ (vm_nat_seed;
 * a gateway and a resolver the first full or guest one's alone), each
 * a file, one value, no newline after it.  passhash is
 * the bcrypt hash of the VM's password, a new one each create and clone
 * (create -p: asked); the password itself is VM_DIR/<name>.pass, root's
 * alone, shredded by rm.  qemu-img's vvfat driver makes the seed from
 * a directory of those files, no mount and no mtools (not in byol's packages):
 * a 1.44M FAT12 floppy, no partition table.
 *
 * A VM's MAC is 52:54:00 and its name's sha256's first three bytes; one
 * another VM's YAML has, the name and "#1", "#2", ... hashed instead.
 */

#include "installer/appliance.h"	/* fill_file_at */
#include "installer/ct.h"	/* ct_kind: the MACs and addresses shared */
#include "installer/sv.h"
#include "installer/install.h"
#include "lib/libcompat/humanize_number.h"
#include "lib/libdigest/sha256.h"

#include <sys/file.h>		/* flock */
#include <sys/random.h>
#include <sys/stat.h>

#include <arpa/inet.h>

#include <crypt.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VM_SWM_RUN	"/etc/sv/swm-wl/run"	/* SWM_USER='<user>' */
#define VM_SEED_LABEL	"SWMSEED"
#define VM_KEYS_MAX	65536		/* authorized_keys' bytes */
#define VM_DISK_MAX	15		/* a disk size: 20G */
/* create's head line, at its words' most: name, image, size, -s, -n. */
#define VM_HEAD_MAX	(sizeof("# swmtool vm create   -s  -n \n") + \
			    2 * VM_NAME_MAX + VM_IMAGE_MAX + VM_DISK_MAX + \
			    VM_NICS_STR)
#define VM_MAC_TRIES	256
#define VM_PASS_COST	12		/* bcrypt's */

/* What every VM has before its fragments. */
static const char	vm_base[] = "machine: q35,accel=kvm\n"
    "cpu: host\n"
    "display: none\n";

/* A VM's file: VM_DIR/<name><ext>. */
static void
p_vm(char *b, size_t n, const char *name, const char *ext)
{
	(void)snprintf(b, n, VM_DIR "/%s%s", name, ext);
}

/* A guest's ids' name in /etc/subuid and /etc/subgid: <ids><name>. */
static void
p_ids(char *b, size_t n, const char *ids, const char *name)
{
	(void)snprintf(b, n, "%s%s", ids, name);
}

/* An image's file: VM_IMAGES/<image><ext>. */
static void
p_image(char *b, size_t n, const char *image, const char *ext)
{
	(void)snprintf(b, n, VM_IMAGES "/%s%s", image, ext);
}

/* path's fragment merged into m.  0; 1 when there is none; or -1 said. */
static int
merge_file(struct vm_map *m, const char *path)
{
	char	why[512], *b;
	size_t	n;
	int	rc;

	if ((rc = vm_file_read(path, VM_CONF_MAX, &b, &n)) != 0)
		return (rc);
	if ((rc = vm_map_merge(m, path, b, n, VM_VERSION, why,
	    sizeof(why))) != 0)
		warnx("%s", why);
	free(b);
	return (rc);
}

int
vm_there(const char *path)
{
	struct stat	sb;

	return (lstat(path, &sb) == 0 || errno != ENOENT);
}

int
vm_building(const char *name)
{
	char	p[PATH_MAX];
	int	fd, held;

	p_vm(p, sizeof(p), name, ".build");
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (0);
	held = flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
	(void)close(fd);
	if (held)
		warnx("%s: being built", name);
	return (held);
}

int
vm_name_taken(const char *dir, const char *name, const char *const ext[])
{
	char	p[PATH_MAX];
	size_t	i;

	for (i = 0; ext[i] != NULL; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s%s", dir, name, ext[i]);
		if (vm_there(p)) {
			warnx("%s: exists, %s", name, p);
			return (1);
		}
	}
	return (0);
}

/* name taken: being built, or its YAML, disk or seed there.  1 said; 0. */
static int
vm_taken(const char *name)
{
	static const char *const	ext[] = { ".yaml", ".qcow2", ".seed.img",
	    ".pass", ".vars.fd", NULL };

	return (vm_building(name) || vm_name_taken(VM_DIR, name, ext));
}

/* A disk's size, qemu-img's: digits, 1 first, then K, M, G or T.  1/0. */
static int
disk_ok(const char *s)
{
	size_t	i, n = strlen(s);

	if (n == 0 || n > VM_DISK_MAX || s[0] < '1' || s[0] > '9')
		return (0);
	for (i = 1; i < n; i++)
		if ((s[i] < '0' || s[i] > '9') && (i != n - 1 ||
		    strchr("KMGT", s[i]) == NULL))
			return (0);
	return (1);
}

int
vm_size_merge(struct vm_map *m, const char *size, const char *etc,
    const char *lib)
{
	char	p[PATH_MAX];
	int	rc;

	(void)snprintf(p, sizeof(p), "%s/sizes/%s.yaml", etc, size);
	if ((rc = merge_file(m, p)) != 1)
		return (rc);
	(void)snprintf(p, sizeof(p), "%s/sizes/%s.yaml", lib, size);
	if ((rc = merge_file(m, p)) == 1)
		warnx("%s: no size: no %s/sizes/%s.yaml, no %s/sizes/%s.yaml",
		    size, etc, size, lib, size);
	return (rc == 0 ? 0 : -1);
}

/* The YAML's update: *boot 1 for boot, 0 for no or none.  0, or -1. */
static int
update_of(const struct vm_map *m, int *boot)
{
	struct vm_opt	*o;

	*boot = 0;
	if ((o = vm_map_get(m, "update")) == NULL)
		return (0);
	if (o->n == 1 && o->v[0] != NULL && (strcmp(o->v[0], "boot") == 0 ||
	    strcmp(o->v[0], "no") == 0)) {
		*boot = strcmp(o->v[0], "boot") == 0;
		return (0);
	}
	warnx("update: boot or no");
	return (-1);
}

/* s, n bytes, after t's text.  0, or -1 said. */
static int
text_add(struct vm_text *t, const char *s, size_t n)
{
	char	*b;

	if ((b = realloc(t->b, t->n + n + 2)) == NULL) {
		warn("realloc");
		return (-1);
	}
	memcpy(b + t->n, s, n);
	b[t->n + n] = '\n';
	b[t->n + n + 1] = '\0';
	t->b = b;
	t->n += n + 1;
	return (0);
}

void
vm_text_free(struct vm_text *t)
{
	size_t	i;

	for (i = 0; i < t->nm; i++)
		vm_map_free(&t->m[i]);
	free(t->m);
	free(t->b);
	memset(t, 0, sizeof(*t));
}

/*
 * kind's YAMLs, in t: each one's text and map.  With skip, one not read
 * or not parsed is left out and said.  0, or -1 said.
 */
static int
text_kind(struct vm_text *t, const struct sv_kind *kind, int skip)
{
	struct vm_name	*names;
	struct vm_map	*m;
	char		 p[PATH_MAX], why[512], *b;
	size_t		 n;
	int		 k, i, rc = 0;

	if ((k = sv_scan(kind, &names)) < 0)
		return (-1);
	if ((m = reallocarray(t->m, t->nm + (size_t)k + 1,
	    sizeof(*t->m))) == NULL) {
		warn("reallocarray");
		free(names);
		return (-1);
	}
	t->m = m;
	for (i = 0; i < k && rc == 0; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s.yaml", kind->dir,
		    names[i].s);
		if ((rc = vm_file_read(p, VM_CONF_MAX, &b, &n)) == 0) {
			m = &t->m[t->nm++];
			memset(m, 0, sizeof(*m));
			if (vm_map_merge(m, p, b, n, kind->version, why,
			    sizeof(why)) != 0) {
				warnx("%s", why);
				vm_map_free(m);
				t->nm--;
				rc = -1;
			} else
				rc = text_add(t, b, n);
			free(b);
		}
		if (rc == 1)
			rc = 0;
		else if (rc == -1 && skip) {
			warnx("%s: skipped", p);
			rc = 0;
		}
	}
	free(names);
	return (rc);
}

/* scandir's filter: a directory of a user's name. */
static int
is_user(const struct dirent *d)
{
	return ((d->d_type == DT_DIR || d->d_type == DT_UNKNOWN) &&
	    ct_user_name_ok(d->d_name));
}

int
ct_nat_users(const char *top, struct vm_name **users)
{
	struct dirent	**d = NULL;
	int		  n, i;

	*users = NULL;
	if ((n = scandir(top, &d, is_user, alphasort)) < 0) {
		if (errno == ENOENT)
			return (0);
		warn("%s", top);
		return (-1);
	}
	if (n > 0 && (*users = calloc((size_t)n, sizeof(**users))) == NULL)
		warn("calloc");
	for (i = 0; i < n; i++) {
		if (*users != NULL)
			(void)strlcpy((*users)[i].s, d[i]->d_name,
			    sizeof((*users)[i].s));
		free(d[i]);
	}
	free(d);
	return (n > 0 && *users == NULL ? -1 : n);
}

void
ct_nat_kind(struct sv_kind *k, char *dir, size_t n, const char *user)
{
	(void)snprintf(dir, n, CT_NAT_DIR "/%s", user);
	memset(k, 0, sizeof(*k));
	k->kind = "ct";
	k->version = CT_VERSION;
	k->dir = dir;
}

int
vm_text_read(struct vm_text *t, int skip)
{
	struct sv_kind	 k;
	struct vm_name	*u = NULL;
	char		 dir[PATH_MAX];
	size_t		 n;
	int		 nu = 0, i, rc = -1;

	memset(t, 0, sizeof(*t));
	if (text_add(t, "", 0) == 0 && text_kind(t, &vm_kind, skip) == 0) {
		n = t->nm;
		rc = text_kind(t, &ct_kind, skip);
		t->nct = t->nm - n;
	}
	if (rc == 0 && (nu = ct_nat_users(CT_NAT_DIR, &u)) < 0)
		rc = -1;
	if (rc == 0) {
		n = t->nm;
		for (i = 0; i < nu && rc == 0; i++) {
			ct_nat_kind(&k, dir, sizeof(dir), u[i].s);
			rc = text_kind(t, &k, skip);
		}
		t->nuser = t->nm - n;
	}
	free(u);
	if (rc != 0)
		vm_text_free(t);
	return (rc);
}

int
vm_text_load(struct vm_text *t)
{
	return (vm_text_read(t, 0));
}

int
vm_mac_new(struct vm_text *t, const char *name, char mac[VM_MAC_STR])
{
	uint8_t	d[SHA256_LEN];
	char	s[VM_USER_MAX + VM_NAME_MAX + 16];	/* <user>.<name> too */
	int	i;

	for (i = 0; i < VM_MAC_TRIES; i++) {
		if (i == 0)
			(void)snprintf(s, sizeof(s), "%s", name);
		else
			(void)snprintf(s, sizeof(s), "%s#%d", name, i);
		sha256(s, strlen(s), d);
		(void)snprintf(mac, VM_MAC_STR, "52:54:00:%02x:%02x:%02x",
		    d[0], d[1], d[2]);
		if (strcasestr(t->b, mac) == NULL)
			return (text_add(t, mac, strlen(mac)));
	}
	warnx("%s: no free MAC", name);
	return (-1);
}

/* The byol user, /etc/sv/swm-wl/run's SWM_USER, into user.  0, or -1. */
static int
seed_user(char *user, size_t n)
{
	char	*b, *s, *e;
	size_t	 len;
	int	 rc;

	/* None: not byol's box.  Unread: vm_file_read said why. */
	if ((rc = vm_file_read(VM_SWM_RUN, VM_CONF_MAX, &b, &len)) != 0) {
		if (rc == 1)
			warnx("byol only: no box user (SWM_USER in "
			    VM_SWM_RUN ")");
		return (-1);
	}
	rc = -1;
	for (s = b; s != NULL; s = (s = strchr(s, '\n')) != NULL ? s + 1 :
	    NULL)
		if (strncmp(s, "SWM_USER='", 10) == 0)
			break;
	if (s != NULL && (e = strchr(s + 10, '\'')) != NULL && e > s + 10 &&
	    (size_t)(e - s - 10) < n && memchr(s + 10, '\n', (size_t)(e -
	    s - 10)) == NULL) {
		memcpy(user, s + 10, (size_t)(e - s - 10));
		user[e - s - 10] = '\0';
		rc = 0;
	} else
		warnx(VM_SWM_RUN ": no SWM_USER");
	free(b);
	return (rc);
}

/*
 * The one key the VM takes: user's own, ~/.ssh/id_ed25519.pub, into
 * *buf (malloc'd).  The VM is the box's, so its login is the box
 * user's key, never whoever may log in to the box.  None, an empty one,
 * or a file there not the user's own regular file refused: whether the
 * key has a passphrase is the user's to choose, so it is never made
 * here.  0, or -1 said.
 */
static int
seed_keys(const char *user, char **buf, size_t *len)
{
	struct passwd	*pw;
	struct stat	 sb;
	char		 p[PATH_MAX];
	int		 fd, rc = 1;

	if ((pw = getpwnam(user)) == NULL) {
		warnx("%s: no such user", user);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/.ssh/id_ed25519.pub", pw->pw_dir);
	/* The file checked is the file read: its fd's, no link followed. */
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0 && errno != ENOENT && errno != ELOOP) {
		warn("%s", p);
		return (-1);
	}
	if (fd < 0 ? errno == ELOOP : fstat(fd, &sb) != 0 ||
	    !S_ISREG(sb.st_mode) || sb.st_uid != pw->pw_uid) {
		warnx("%s: not %s's file", p, user);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	if (fd >= 0 && (rc = vm_fd_read(fd, p, VM_KEYS_MAX, buf, len)) == 0 &&
	    *len == 0) {
		free(*buf);
		*buf = NULL;
		rc = 1;
	}
	if (rc == 1)
		warnx("%s: no key; as %s: ssh-keygen -t ed25519", p, user);
	return (rc == 0 ? 0 : -1);
}

/* w read, zeroed first: its caller frees w->keys on every path.  0, -1. */
int
vm_who_read(struct vm_who *w)
{
	char	user[VM_USER_MAX + 1];

	memset(w, 0, sizeof(*w));
	return (seed_user(user, sizeof(user)) != 0 ? -1 : vm_who_of(user, w));
}

int
vm_who_of(const char *user, struct vm_who *w)
{
	memset(w, 0, sizeof(*w));
	if (strlcpy(w->user, user, sizeof(w->user)) >= sizeof(w->user)) {
		warnx("%s: too long", user);
		return (-1);
	}
	return (seed_keys(w->user, &w->keys, &w->klen) != 0 ? -1 : 0);
}

/*
 * A new password, VM_PASS_LEN letters and digits from the kernel's
 * random (no bias: bytes past the alphabet's last whole round dropped),
 * into p.  0, or -1 said.
 */
int
vm_pass_new(char p[VM_PASS_LEN + 1])
{
	static const char	set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789";
	unsigned char		rnd[64];
	size_t			i, k = 0;

	while (k < VM_PASS_LEN) {
		if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) {
			warn("getrandom");
			return (-1);
		}
		for (i = 0; i < sizeof(rnd) && k < VM_PASS_LEN; i++)
			if (rnd[i] < 256 - 256 % (sizeof(set) - 1))
				p[k++] = set[rnd[i] % (sizeof(set) - 1)];
	}
	p[k] = '\0';
	explicit_bzero(rnd, sizeof(rnd));
	return (0);
}

/*
 * pass's bcrypt hash, $2b$ at VM_PASS_COST, its salt 16 random bytes in
 * bcrypt's base64, into h (n bytes).  0, or -1 said.
 */
int
vm_pass_hash(const char *pass, char *h, size_t n)
{
	static const char	 b64[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789";
	struct crypt_data	*cd;
	unsigned char		 rnd[18];
	char			 salt[8 + 24 + 1];
	const char		*r;
	size_t			 i, k;
	int			 rc = -1;

	/* 16 bytes, two zeros after: 22 characters, the last 2 bits. */
	memset(rnd, 0, sizeof(rnd));
	if (getrandom(rnd, 16, 0) != 16) {
		warn("getrandom");
		return (-1);
	}
	k = (size_t)snprintf(salt, sizeof(salt), "$2b$%02d$", VM_PASS_COST);
	for (i = 0; i < sizeof(rnd); i += 3) {
		salt[k++] = b64[rnd[i] >> 2];
		salt[k++] = b64[(rnd[i] & 3) << 4 | rnd[i + 1] >> 4];
		salt[k++] = b64[(rnd[i + 1] & 0xf) << 2 | rnd[i + 2] >> 6];
		salt[k++] = b64[rnd[i + 2] & 0x3f];
	}
	salt[k - 2] = '\0';		/* 24 made, 22 wanted */
	if ((cd = calloc(1, sizeof(*cd))) == NULL) {
		warn("calloc");
		return (-1);
	}
	r = crypt_r(pass, salt, cd);
	if (r == NULL || strncmp(r, salt, strlen(salt)) != 0 ||
	    strlcpy(h, r, n) >= n)
		warnx("crypt: no bcrypt");
	else
		rc = 0;
	explicit_bzero(cd, sizeof(*cd));
	free(cd);
	return (rc);
}

/* path overwritten with zeros, synced, then unlinked.  0, or -1 said. */
int
vm_shred(const char *path)
{
	struct stat	sb;
	char		z[512];
	off_t		at;
	size_t		k;
	int		fd;

	if ((fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (errno == ENOENT)
			return (0);
		warn("%s", path);
		return (-1);
	}
	memset(z, 0, sizeof(z));
	if (fstat(fd, &sb) != 0)
		goto fail;
	for (at = 0; at < sb.st_size; at += (off_t)k) {
		k = sb.st_size - at < (off_t)sizeof(z) ?
		    (size_t)(sb.st_size - at) : sizeof(z);
		if (pwrite(fd, z, k, at) != (ssize_t)k)
			goto fail;
	}
	if (fsync(fd) != 0 || close(fd) != 0) {
		fd = -1;
		goto fail;
	}
	if (unlink(path) != 0) {
		warn("%s", path);
		return (-1);
	}
	return (0);
fail:
	warn("%s", path);
	if (fd >= 0)
		(void)close(fd);
	return (-1);
}

/* pass, root's alone, a new file at path.  0, or -1 said. */
int
vm_pass_write(const char *path, const char *pass)
{
	size_t	n = strlen(pass);
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if (fchmod(fd, 0600) != 0 || write(fd, pass, n) != (ssize_t)n ||
	    close(fd) != 0) {
		warn("%s", path);
		(void)vm_shred(path);
		return (-1);
	}
	return (0);
}

int
vm_pass(const char *name)
{
	char	p[PATH_MAX];

	p_vm(p, sizeof(p), name, ".pass");
	return (vm_pass_print(p, name));
}

int
vm_pass_print(const char *p, const char *name)
{
	char	*b;
	size_t	 n;
	int	 rc;

	if ((rc = vm_file_read(p, VM_PASS_MAX, &b, &n)) != 0) {
		if (rc == 1)
			warnx("%s: no password", name);
		return (1);
	}
	printf("%s\n", b);
	explicit_bzero(b, n);
	free(b);
	return (0);
}

/*
 * The seed's files; the nat ones only for a NIC on a bridge of vm_brs
 * (vm_nat_seed), its first's nat_, then nat1_, nat2_; a gateway's and a
 * resolver's only for one that has them.
 */
static const char *const	seed_names[] = {
	"hostname", "user", "authorized_keys", "update", "id", "passhash",
	"nat_mac", "nat_addr", "nat_gw", "nat_dns",
	"nat1_mac", "nat1_addr", "nat1_gw", "nat1_dns",
	"nat2_mac", "nat2_addr", "nat2_gw", "nat2_dns"
};
#define NSEED		(sizeof(seed_names) / sizeof(seed_names[0]))
#define NSEED_OWN	6	/* the files before the nat ones */
#define NSEED_NAT	4	/* a NIC's: mac, addr, gw, dns */
_Static_assert(NSEED == NSEED_OWN + NSEED_NAT * VM_BRS,
    "seed_names: a NIC's files for each bridge of vm_brs");

int
vm_seed_put(int dfd, const char *name, const struct vm_who *w, int boot,
    const char *pass, const struct vm_nat_seed *ns, int nns, mode_t mode,
    uid_t uid, gid_t gid)
{
	uint8_t		 rnd[VM_SEED_ID];
	char		 id[VM_SEED_ID * 2 + 1], hash[VM_HASH_MAX];
	const char	*v[NSEED];
	size_t		 i, n;
	int		 k, rc = -1;

	if (vm_pass_hash(pass, hash, sizeof(hash)) != 0)
		goto out;
	if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) {
		warn("getrandom");
		goto out;
	}
	for (i = 0; i < sizeof(rnd); i++)
		(void)snprintf(id + i * 2, 3, "%02x", rnd[i]);
	v[0] = name;
	v[1] = w->user;
	v[2] = w->keys;
	v[3] = boot ? "boot" : "no";
	v[4] = id;
	v[5] = hash;
	for (i = NSEED_OWN; i < NSEED; i++)
		v[i] = NULL;
	for (k = 0; k < nns && k < VM_BRS; k++) {
		v[NSEED_OWN + NSEED_NAT * k] = ns[k].mac;
		v[NSEED_OWN + NSEED_NAT * k + 1] = ns[k].addr;
		v[NSEED_OWN + NSEED_NAT * k + 2] = ns[k].gw;
		v[NSEED_OWN + NSEED_NAT * k + 3] = ns[k].dns;
	}
	for (i = 0; i < NSEED; i++) {
		/* One not given now: none, not a seed before's. */
		if (v[i] == NULL || v[i][0] == '\0') {
			if (unlinkat(dfd, seed_names[i], 0) != 0 &&
			    errno != ENOENT) {
				warn("%s: seed's %s", name, seed_names[i]);
				goto out;
			}
			continue;
		}
		n = i == 2 ? w->klen : strlen(v[i]);
		if ((unlinkat(dfd, seed_names[i], 0) != 0 && errno != ENOENT) ||
		    fill_file_at(dfd, seed_names[i], v[i], n, mode) != 0 ||
		    (uid != (uid_t)-1 && fchownat(dfd, seed_names[i], uid, gid,
		    AT_SYMLINK_NOFOLLOW) != 0)) {
			warn("%s: seed's %s", name, seed_names[i]);
			goto out;
		}
	}
	rc = 0;
out:
	explicit_bzero(hash, sizeof(hash));
	return (rc);
}

/*
 * name's seed, VM_DIR/<name>.seed.img, m its YAML, w its user and key
 * (who_read): its files in a directory of their own, a vfat image of it
 * by qemu-img's vvfat, the VM's ids' (uid, gid) and 0400: passhash,
 * pass's bcrypt hash, never pass, is no other user's to read.  0, or -1.
 */
static int
seed_write(const char *name, const struct vm_map *m, const struct vm_who *w,
    int boot, const char *pass, uid_t uid, gid_t gid)
{
	struct vm_nat_seed	 ns[VM_BRS];
	char			 dir[128], tmp[PATH_MAX], out[PATH_MAX];
	char			 p[PATH_MAX], json[PATH_MAX + 128], why[128];
	const char		*argv[] = { "qemu-img", "convert", "-q", "-f",
	    "vvfat", "-O", "raw", json, tmp, NULL };
	size_t			 i;
	mode_t			 um;
	int			 nat, dfd, ok, rc = -1;

	if ((nat = vm_nat_seed(m, ns, why, sizeof(why))) < 0) {
		warnx("%s: %s", name, why);
		return (-1);
	}
	(void)snprintf(dir, sizeof(dir), VM_DIR "/.%s.seed.XXXXXX", name);
	p_vm(tmp, sizeof(tmp), name, ".seed.img.new");
	p_vm(out, sizeof(out), name, ".seed.img");
	if (mkdtemp(dir) == NULL) {
		warn("%s", dir);
		return (-1);
	}
	(void)snprintf(json, sizeof(json), "json:{\"driver\":\"vvfat\","
	    "\"dir\":\"%s\",\"floppy\":true,\"fat-type\":12,"
	    "\"label\":\"" VM_SEED_LABEL "\"}", dir);
	(void)unlink(tmp);
	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("%s", dir);
		goto out;
	}
	ok = vm_seed_put(dfd, name, w, boot, pass, ns, nat, 0644,
	    (uid_t)-1, (gid_t)-1);
	(void)close(dfd);
	if (ok != 0)
		goto out;
	/* The hash in the file qemu-img makes: no other user's, ever. */
	um = umask(077);
	ok = run_tool("qemu-img convert (seed)", argv, NULL);
	(void)umask(um);
	if (ok != 0)
		goto out;
	if (chown(tmp, uid, gid) != 0 || chmod(tmp, 0400) != 0 ||
	    rename(tmp, out) != 0) {
		warn("%s", out);
		goto out;
	}
	rc = 0;
out:
	for (i = 0; i < NSEED; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", dir, seed_names[i]);
		(void)unlink(p);
	}
	(void)rmdir(dir);
	if (rc != 0)
		(void)unlink(tmp);
	return (rc);
}

/* The seed's drive, read-only, for name. */
static void
seed_drive(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, "file=" VM_DIR "/%s.seed.img,format=raw,"
	    "if=virtio,readonly=on", name);
}

/* The disk's drive, for name. */
static void
disk_drive(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, "file=" VM_DIR "/%s.qcow2,format=qcow2,"
	    "if=virtio", name);
}

int
vm_yaml_write(const char *path, const struct vm_map *m, const char *head)
{
	char	*s, tmp[PATH_MAX];
	size_t	 n;
	int	 fd, rc = -1;

	if ((s = vm_map_yaml(m, head)) == NULL) {
		warn("%s", path);
		return (-1);
	}
	n = strlen(s);
	(void)snprintf(tmp, sizeof(tmp), "%s.new", path);
	(void)unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) < 0)
		warn("%s", tmp);
	else if (write(fd, s, n) != (ssize_t)n || fsync(fd) != 0 ||
	    close(fd) != 0 || rename(tmp, path) != 0) {
		warn("%s", path);
		(void)unlink(tmp);
	} else
		rc = 0;
	free(s);
	return (rc);
}

/*
 * src, a regular file of max bytes at most (-1: no bound), copied to
 * dst, a new file, uid's and gid's, 0600.  0, or -1 said, dst gone.
 */
static int
file_copy(const char *src, const char *dst, off_t max, uid_t uid, gid_t gid)
{
	struct stat	sb;
	char		b[65536];
	off_t		at = 0;
	ssize_t		r;
	int		in, out, rc = -1;

	if ((in = open(src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		warn("%s", src);
		return (-1);
	}
	if (fstat(in, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		warnx("%s: not file", src);
		(void)close(in);
		return (-1);
	}
	if ((out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s", dst);
		(void)close(in);
		return (-1);
	}
	/* Bounded as it is read: a file grown since the fstat is caught. */
	while ((r = read(in, b, sizeof(b))) != 0) {
		if (r < 0 && errno == EINTR)
			continue;
		if (r > 0 && max >= 0 && (at += r) > max) {
			warnx("%s: over %lld bytes", src, (long long)max);
			goto out;
		}
		if (r < 0 || write(out, b, (size_t)r) != r) {
			warn("%s", r < 0 ? src : dst);
			goto out;
		}
	}
	if (fchown(out, uid, gid) != 0 || fchmod(out, 0600) != 0) {
		warn("%s", dst);
		goto out;
	}
	rc = 0;
out:
	(void)close(in);
	if (close(out) != 0 && rc == 0) {
		warn("%s", dst);
		rc = -1;
	}
	if (rc != 0)
		(void)unlink(dst);
	return (rc);
}

int
vm_ids_spend(const char *ids, const char *name)
{
	char	owner[VM_IDS_MAX];

	p_ids(owner, sizeof(owner), ids, name);
	return (ct_subid_retire_files(owner) < 0 ? -1 : 0);
}

int
vm_ids(const char *ids, const char *name, uid_t *uid, gid_t *gid)
{
	unsigned long	 start[2];
	char		 owner[VM_IDS_MAX], *b;
	size_t		 n;
	int		 k;

	p_ids(owner, sizeof(owner), ids, name);
	if ((k = vm_file_read("/etc/subuid", VM_SUBID_MAX, &b, &n)) != 0)
		return (k);
	k = ct_subid_starts(b, n, owner, start, 2);
	free(b);
	if (k == 0)
		return (1);
	if (k != 1) {
		warnx("/etc/subuid: %s's line not one", owner);
		return (-1);
	}
	if (ct_range(owner, (uid_t)start[0], (gid_t)start[0]) != 0)
		return (-1);
	*uid = (uid_t)start[0];
	*gid = (gid_t)start[0];
	return (0);
}

int
vm_ids_new(const char *ids, const char *name, uid_t *uid, gid_t *gid)
{
	char		owner[VM_IDS_MAX];
	unsigned long	start;

	p_ids(owner, sizeof(owner), ids, name);
	if (vm_ids_spend(ids, name) != 0 ||
	    (start = ct_range_new(owner)) == 0)
		return (-1);
	*uid = (uid_t)start;
	*gid = (gid_t)start;
	return (0);
}

/*
 * A drive's file= (v, one of its YAML's drive values), when it names a
 * file in VM_DIR (VM_DIR/<f>, or <f> alone, qemu's cwd the run's): its
 * name in VM_DIR into b.  1, or 0.
 */
static int
drive_file(const char *v, char *b, size_t n)
{
	const char	*s, *e;
	size_t		 k, d = sizeof(VM_DIR);	/* VM_DIR and its '/' */

	for (s = v; ; s = e + 1) {
		e = s + strcspn(s, ",");
		k = (size_t)(e - s);
		if (k > 5 && strncmp(s, "file=", 5) == 0) {
			s += 5;
			k -= 5;
			if (k > d && strncmp(s, VM_DIR "/", d) == 0) {
				s += d;
				k -= d;
			}
			if (k >= n || memchr(s, '/', k) != NULL)
				return (0);
			memcpy(b, s, k);
			b[k] = '\0';
			return (1);
		}
		if (*e == '\0')
			return (0);
	}
}

/*
 * vm_ids_take's, VM_DIR's lock held: a regular file of one link, the vm
 * user's (never root's: a vm user of uid 0 takes nothing), made the
 * VM's by its fd, its own alone: no other VM's uid reads it.  The vm
 * user by its name at each take: a box from before ids has it, an
 * install after none, and then nothing is taken.
 */
static int
ids_take(const char *name, uid_t *uid, gid_t *gid)
{
	struct vm_map	 m = { NULL, 0 };
	struct vm_opt	*o = NULL;
	struct passwd	*pw;
	struct stat	 sb;
	char		 p[PATH_MAX], f[NAME_MAX + 1];
	size_t		 i;
	int		 dfd = -1, fd, rc;

	if ((rc = vm_ids(VM_IDS, name, uid, gid)) != 1)
		return (rc);
	p_vm(p, sizeof(p), name, ".yaml");
	if (merge_file(&m, p) != 0 ||
	    vm_ids_new(VM_IDS, name, uid, gid) != 0) {
		vm_map_free(&m);
		return (-1);
	}
	rc = 0;
	if ((pw = getpwnam(VM_USER)) != NULL && pw->pw_uid != 0 &&
	    (o = vm_map_get(&m, "drive")) != NULL &&
	    (dfd = open(VM_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn(VM_DIR);
		rc = -1;
	}
	for (i = 0; dfd >= 0 && rc == 0 && i < o->n; i++) {
		if (o->v[i] == NULL || !drive_file(o->v[i], f, sizeof(f)))
			continue;
		if ((fd = openat(dfd, f, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
		    O_CLOEXEC)) < 0) {
			if (errno != ENOENT) {
				warn(VM_DIR "/%s", f);
				rc = -1;
			}
			continue;
		}
		if (fstat(fd, &sb) != 0 || (S_ISREG(sb.st_mode) &&
		    sb.st_nlink == 1 && sb.st_uid == pw->pw_uid &&
		    (fchown(fd, *uid, *gid) != 0 ||
		    fchmod(fd, sb.st_mode & S_IRWXU) != 0))) {
			warn(VM_DIR "/%s", f);
			rc = -1;
		}
		(void)close(fd);
	}
	if (dfd >= 0)
		(void)close(dfd);
	vm_map_free(&m);
	if (rc != 0) {
		(void)vm_ids_spend(VM_IDS, name);
		return (-1);
	}
	printf("%s: own ids, %lu\n", name, (unsigned long)*uid);
	(void)fflush(stdout);
	return (0);
}

int
vm_ids_take(const char *name, uid_t *uid, gid_t *gid)
{
	int	lk, rc;

	if ((lk = vm_lock()) < 0)
		return (-1);
	rc = ids_take(name, uid, gid);
	(void)close(lk);
	return (rc);
}

/*
 * name's YAML from m, under VM_DIR's lock (*lk, vm_lock): it holds the
 * name, its MACs and its addresses on the bridges, so the lock goes once
 * it is written (*lk -1).  Its build lock, <name>.build, taken first and held
 * to the end: vm rm, vm start and another create or clone of name refuse
 * while it is (vm_building).  Its own ids made under VM_DIR's lock too
 * (vm_ids_new).  Then its disk, VM_DIR/<name>.qcow2, its ids' (made by
 * argv, then grown by grow, NULL none, each run as its uid and tgid: a
 * clone's src's group, which reads src's disk; -1 its own), its UEFI
 * vars (a copy of vars, vmax bytes at most; NULL: none), its password
 * (pass; NULL a new one) and its seed: what was made gone again on a
 * failure, its ids spent, the YAML last.  0, or -1.
 */
static int
vm_make(const char *name, const char *const argv[],
    const char *const grow[], gid_t tgid, const char *vars, off_t vmax,
    const struct vm_map *m, const char *head, int boot, const char *pass,
    const struct vm_who *w, int *lk)
{
	char	yaml[PATH_MAX], seed[PATH_MAX], pf[PATH_MAX], vf[PATH_MAX];
	char	made[VM_PASS_LEN + 1], rel[NAME_MAX + 1], bp[PATH_MAX];
	char	disk[PATH_MAX];
	uid_t	uid;
	gid_t	gid;
	int	dfd, bfd, ok, ided, rc = -1;

	p_vm(disk, sizeof(disk), name, ".qcow2");
	p_vm(yaml, sizeof(yaml), name, ".yaml");
	p_vm(seed, sizeof(seed), name, ".seed.img");
	p_vm(pf, sizeof(pf), name, ".pass");
	p_vm(vf, sizeof(vf), name, ".vars.fd");
	if (pass == NULL) {
		if (vm_pass_new(made) != 0)
			return (-1);
		pass = made;
	}
	p_vm(bp, sizeof(bp), name, ".build");
	if ((bfd = open(bp, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
	    0600)) >= 0 && flock(bfd, LOCK_EX | LOCK_NB) != 0) {
		(void)close(bfd);
		bfd = -1;
	}
	if (bfd < 0)
		warn("%s", bp);
	ided = bfd >= 0 && vm_ids_new(VM_IDS, name, &uid, &gid) == 0;
	ok = ided && vm_yaml_write(yaml, m, head) == 0;
	(void)close(*lk);
	*lk = -1;
	if (!ok)
		goto out;
	/*
	 * The disk its ids', 0600, made by root first; qemu-img its uid's
	 * too: a source disk's header, the guest's to write, never root's to
	 * follow (a backing file of /etc/shadow: EACCES), nor another VM's
	 * disk.  Its group tgid's while it runs, then the VM's own.
	 */
	if (tgid == (gid_t)-1)
		tgid = gid;
	(void)snprintf(rel, sizeof(rel), "%s.qcow2", name);
	if ((dfd = open(VM_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn(VM_DIR);
		goto unyaml;
	}
	if (run_tool_into(argv[0], argv, dfd, rel, 0600, vm_become, uid,
	    tgid) != 0) {
		(void)close(dfd);
		goto unyaml;
	}
	if (grow != NULL && run_tool_as(grow[0], grow, vm_become, uid,
	    tgid) != 0) {
		(void)close(dfd);
		goto fail;
	}
	if (fchownat(dfd, rel, uid, gid, AT_SYMLINK_NOFOLLOW) != 0) {
		warn("%s", disk);
		(void)close(dfd);
		goto fail;
	}
	(void)close(dfd);
	if (vars != NULL && file_copy(vars, vf, vmax, uid, gid) != 0)
		goto fail;
	if (vm_pass_write(pf, pass) != 0)
		goto fail;
	if (seed_write(name, m, w, boot, pass, uid, gid) != 0) {
		(void)vm_shred(pf);
		goto fail;
	}
	rc = 0;
	goto out;
fail:
	(void)unlink(seed);
	if (vars != NULL)
		(void)unlink(vf);
	(void)unlink(disk);
unyaml:
	(void)unlink(yaml);
out:
	if (rc != 0 && ided)
		(void)vm_ids_spend(VM_IDS, name);
	/* The build done: its lock and file go together. */
	if (bfd >= 0) {
		(void)unlink(bp);
		(void)close(bfd);
	}
	explicit_bzero(made, sizeof(made));
	return (rc);
}

int
vm_dir_lock(const char *dir, const char *kind)
{
	return (vm_dir_lock_nb(dir, kind, 0));
}

int
vm_dir_lock_nb(const char *dir, const char *kind, int nb)
{
	char	lock[PATH_MAX];
	int	fd, said = 0;

	if (vm_mkdir(dir) != 0)
		return (-1);
	(void)snprintf(lock, sizeof(lock), "%s/.lock", dir);
	if ((fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
	    0600)) < 0) {
		warn("%s", lock);
		return (-1);
	}
	while (flock(fd, said ? LOCK_EX : LOCK_EX | LOCK_NB) != 0) {
		if (errno == EWOULDBLOCK && nb) {
			(void)close(fd);
			return (-2);
		}
		if (errno == EWOULDBLOCK && !said) {
			fprintf(stderr, "%s: waiting for another %s create or "
			    "clone\n", kind, kind);
			said = 1;
		} else if (errno != EINTR) {
			warn("%s", lock);
			(void)close(fd);
			return (-1);
		}
	}
	return (fd);
}

int
vm_lock(void)
{
	return (vm_dir_lock(VM_DIR, "vm"));
}

/* VM_BR_TOP's path for the bridge b into p (n bytes). */
static void
br_top_path(char *p, size_t n, const struct net_nat_br *b)
{
	(void)snprintf(p, n, VM_BR_TOP, b->name);
}

/* b's VM_BR_TOP address, host order; 0 when none is kept or read. */
static uint32_t
br_top_read(const struct net_nat_br *b)
{
	char		 p[PATH_MAX], *buf;
	size_t		 n;
	uint32_t	 a = 0;

	br_top_path(p, sizeof(p), b);
	if (vm_file_read(p, 32, &buf, &n) != 0)
		return (0);
	if (!vm_br_addr_of(b, buf, strcspn(buf, "\n"), &a))
		a = 0;
	free(buf);
	return (a);
}

int
vm_br_next(const struct net_nat_br *b, struct vm_text *t, uint32_t *a,
    char *addr, size_t n)
{
	struct in_addr	in;
	char		p[PATH_MAX];
	int		fd;

	if ((*a = vm_br_pick(b, t->m, t->nm, br_top_read(b))) == 0) {
		warnx("%s: no address free", b->name);
		return (-1);
	}
	in.s_addr = htonl(*a);
	(void)inet_ntop(AF_INET, &in, addr, (socklen_t)n);
	/* Not kept: the next pick is the YAMLs' alone, said. */
	br_top_path(p, sizeof(p), b);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) == -1 || dprintf(fd, "%s\n", addr) < 0)
		warn("%s", p);
	if (fd != -1)
		(void)close(fd);
	return (0);
}

int
vm_nic_new(struct vm_text *t, const char *seed, const char *net,
    const struct ct_lan *lan, struct vm_nic *n)
{
	char	as[INET_ADDRSTRLEN];

	vm_nic_of(net, n);
	if (vm_mac_new(t, seed, n->mac) != 0)
		return (-1);
	(void)vm_mac_parse(n->mac, n->macb);
	if (n->br != NULL)
		return (vm_br_next(n->br, t, &n->addr, as, sizeof(as)));
	if (lan != NULL)
		n->lan = *lan;
	else
		n->lan.dhcp = 1;
	return (0);
}

/*
 * n's address on its bridge of vm_brs, when it is on one, as create and
 * clone say it, ", a.b.c.d", after addrs (len bytes).
 */
static void
nic_addr_say(const struct vm_nic *n, char *addrs, size_t len)
{
	char	as[INET_ADDRSTRLEN];
	size_t	l = strlen(addrs);

	if (n->br != NULL)
		(void)snprintf(addrs + l, len - l, ", %s",
		    vm_ip_str(n->addr, as));
}

int
vm_bridge_there(const char *br, int say)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "/sys/class/net/%s/bridge", br);
	if (stat(p, &sb) == 0)
		return (1);
	if (say)
		warnx("%s: no bridge", br);
	return (0);
}

static int
create_locked(const char *name, const char *image, const char *size,
    const char *disk, const char *pass, const struct vm_who *w, int nics,
    int *lk)
{
	struct vm_map	 m = { NULL, 0 };
	struct vm_text	 t = { NULL, 0, NULL, 0, 0, 0 };
	struct vm_opt	*o;
	struct vm_nic	 nic;
	struct stat	 sb;
	char		 img[PATH_MAX], frag[PATH_MAX], qcow[PATH_MAX];
	char		 drv[PATH_MAX], head[VM_HEAD_MAX], why[512];
	char		 macs[(1 + VM_BRS) * (VM_MAC_STR + 2)];
	char		 addrs[VM_BRS * (INET_ADDRSTRLEN + 2)];
	char		 dsize[VM_DISK_MAX + 1];
	char		 vars[PATH_MAX], vf[128], nw[VM_NICS_STR];
	/*
	 * The disk the image copied whole, sparse, at the image's size,
	 * which convert keeps: resize grows it to dsize, and refuses one
	 * smaller.  No backing file: the VM is its own files.
	 */
	const char	*copy[] = { "qemu-img", "convert", "-q", "-f", "qcow2",
	    "-O", "qcow2", img, qcow, NULL };
	const char	*grow[] = { "qemu-img", "resize", "-q", "-f", "qcow2",
	    qcow, dsize, NULL };
	const char	*br[1 + VM_BRS];
	int		 given = nics, nb = 0, brs, many, i, boot, seed, rc = 1;

	if (disk != NULL && !disk_ok(disk)) {
		warnx("%s: not disk size", disk);
		return (2);
	}
	if (vm_taken(name))
		return (1);
	p_image(img, sizeof(img), image, ".qcow2");
	p_image(frag, sizeof(frag), image, ".yaml");
	p_vm(qcow, sizeof(qcow), name, ".qcow2");
	if (stat(img, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		warnx("%s: no image", image);
		return (1);
	}
	if (vm_map_merge(&m, "base", vm_base, sizeof(vm_base) - 1, VM_VERSION,
	    why, sizeof(why)) != 0) {
		warnx("%s", why);
		goto out;
	}
	if (merge_file(&m, frag) < 0 ||
	    vm_size_merge(&m, size, VM_RECIPES_ETC, VM_RECIPES) != 0)
		goto out;
	/*
	 * A fragment's forwards are no new VM's: vm port gives its own.
	 * Its image, the one it is made from; its format, this tool's.
	 */
	vm_map_del(&m, VM_FWD_KEY);
	vm_map_del(&m, VM_IMAGE_KEY);
	if (vm_version_set(&m, VM_VERSION) != 0 ||
	    vm_map_add(&m, VM_IMAGE_KEY, image) != 0)
		goto nomem;
	o = vm_map_get(&m, "disk");
	if (disk == NULL && (o == NULL || o->n != 1 || o->v[0] == NULL ||
	    !disk_ok(o->v[0]))) {
		warnx("%s: no disk size", size);
		goto out;
	}
	(void)strlcpy(dsize, disk != NULL ? disk : o->v[0], sizeof(dsize));
	vm_map_del(&m, "disk");
	/*
	 * An image's vars: its UEFI vars' template, a copy the VM's own,
	 * its second pflash after the image's code.
	 */
	vars[0] = '\0';
	if ((o = vm_map_get(&m, "vars")) != NULL) {
		if (o->n != 1 || o->v[0] == NULL || o->v[0][0] != '/' ||
		    strlcpy(vars, o->v[0], sizeof(vars)) >= sizeof(vars)) {
			warnx("%s: vars: path", frag);
			goto out;
		}
		vm_map_del(&m, "vars");
		p_vm(vf, sizeof(vf), name, ".vars.fd");
		(void)snprintf(drv, sizeof(drv), "if=pflash,unit=1,"
		    "format=raw,file=%s", vf);
		if (vm_map_add(&m, "drive", drv) != 0)
			goto nomem;
	}
	/*
	 * The NICs: -n's, each bridge there; none given, lan0 when the box
	 * has it, else qemu's user net.
	 */
	if (nics == 0 && vm_bridge_there("lan0", 0))
		nics = VM_NIC_LAN0;
	nb = vm_nics_names(nics, br);
	/*
	 * An image from before the bridges reads no address; one of seed
	 * VM_SEED_NAT, one with a gateway alone: no vmisolated0, no second
	 * bridge.
	 */
	o = vm_map_get(&m, "seed");
	seed = o != NULL && o->n == 1 && o->v[0] != NULL ? atoi(o->v[0]) : 0;
	brs = nics & VM_NIC_BRS;
	many = (brs & (brs - 1)) != 0;		/* more than one bridge */
	if (brs != 0 && seed < VM_SEED_BRS && (seed < VM_SEED_NAT ||
	    (brs & ~vm_nics_fwd()) != 0 || many)) {
		vm_nics_str(brs, nw, sizeof(nw));
		warnx("%s: built before %s, first boot sets no address on "
		    "it: build image again", image, nw);
		goto out;
	}
	vm_map_del(&m, "seed");
	for (i = 0; i < nb && given != 0; i++)
		if (!vm_bridge_there(br[i], 1))
			goto out;
	if (update_of(&m, &boot) != 0 || vm_text_load(&t) != 0)
		goto out;
	disk_drive(drv, sizeof(drv), name);
	if (vm_map_add(&m, "drive", drv) != 0)
		goto nomem;
	seed_drive(drv, sizeof(drv), name);
	if (vm_map_add(&m, "drive", drv) != 0)
		goto nomem;
	macs[0] = addrs[0] = '\0';
	for (i = 0; i < (nb > 0 ? nb : 1); i++) {
		if (vm_nic_new(&t, name, nb > 0 ? br[i] : "user", NULL,
		    &nic) != 0)
			goto out;
		nic_addr_say(&nic, addrs, sizeof(addrs));
		if (vm_nic_add(&m, &nic) != 0)
			goto nomem;
		(void)snprintf(macs + strlen(macs), sizeof(macs) - strlen(macs),
		    ", %s", nic.mac);
	}
	vm_nics_str(given, nw, sizeof(nw));
	if ((size_t)snprintf(head, sizeof(head),
	    "# swmtool vm create %s %s %s%s%s%s%s\n", name, image, size,
	    disk != NULL ? " -s " : "", disk != NULL ? disk : "",
	    given != 0 ? " -n " : "", nw) >= sizeof(head)) {
		warnx("%s: YAML's head line too long", name);
		goto out;
	}
	if (vm_make(name, copy, grow, (gid_t)-1, vars[0] != '\0' ? vars : NULL,
	    -1, &m, head, boot, pass, w, lk) != 0)
		goto out;
	printf("%s: created, %s, %s, %s%s%s\n", name, image, size, dsize,
	    macs, addrs);
	/* Its frames on a bridge of vm_brs pass once vmnat pins it. */
	if (addrs[0] != '\0')
		(void)vm_nat_hup();
	rc = 0;
	goto out;
nomem:
	warn("%s", name);
out:
	vm_map_free(&m);
	vm_text_free(&t);
	return (rc);
}

/*
 * Whom it lets in first (who_read): no key, nothing made.  create -p's
 * password asked next, never under the lock; then the lock, which
 * vm_make lets go once the YAML is written.
 */
int
vm_create(const char *name, const char *image, const char *size,
    const char *disk, int ask, int nics)
{
	struct vm_who	 w;
	char		*pass = NULL;
	int		 lk, rc = 1;

	if (vm_who_read(&w) != 0)
		rc = 1;
	else if (ask && ((pass = ask_secret("Password? (will not "
	    "echo)")) == NULL ||
	    pass[0] == '\0' || strlen(pass) > VM_PASS_MAX))
		warnx("%s: no password", name);
	else if ((lk = vm_lock()) >= 0) {
		rc = create_locked(name, image, size, disk, pass, &w, nics,
		    &lk);
		if (lk >= 0)
			(void)close(lk);
	}
	if (pass != NULL) {
		explicit_bzero(pass, strlen(pass));
		free(pass);
	}
	free(w.keys);
	return (rc);
}

/*
 * A value of src's for dst: each of its comma's parts that is src's
 * disk, seed or UEFI vars (file=, its path whole or in VM_DIR) dst's,
 * each mac= a new MAC (the first in mac).  has[0], [1], [2] set when it
 * had src's disk, seed, vars.  The value (malloc'd), or NULL said.
 */
static char *
clone_value(const char *v, const char *src, const char *dst,
    struct vm_text *t, char mac[VM_MAC_STR], int has[3])
{
	static const char *const	ext[] = { ".qcow2", ".seed.img",
	    ".vars.fd" };
	FILE				*f;
	const char			*s, *e;
	char				*b = NULL, p[PATH_MAX], m[VM_MAC_STR];
	size_t				 len, k, i, n;
	int				 hit;

	if ((f = open_memstream(&b, &len)) == NULL) {
		warn("open_memstream");
		return (NULL);
	}
	for (s = v; ; s = e + 1) {
		e = s + strcspn(s, ",");
		k = (size_t)(e - s);
		if (s != v)
			(void)fputc(',', f);
		hit = 0;
		for (i = 0; i < 3 && k > 5 && strncmp(s, "file=", 5) == 0 &&
		    !hit; i++) {
			p_vm(p, sizeof(p), src, ext[i]);
			n = strlen(src);
			if ((k - 5 == strlen(p) && strncmp(s + 5, p, k - 5) ==
			    0) || (k - 5 == n + strlen(ext[i]) &&
			    strncmp(s + 5, src, n) == 0 &&
			    strncmp(s + 5 + n, ext[i], k - 5 - n) == 0)) {
				p_vm(p, sizeof(p), dst, ext[i]);
				(void)fprintf(f, "file=%s", p);
				has[i] = 1;
				hit = 1;
			}
		}
		if (!hit && k >= 4 && strncmp(s, "mac=", 4) == 0) {
			if (vm_mac_new(t, dst, m) != 0) {
				(void)fclose(f);
				free(b);
				return (NULL);
			}
			if (mac[0] == '\0')
				(void)strlcpy(mac, m, VM_MAC_STR);
			(void)fprintf(f, "mac=%s", m);
		} else if (!hit)
			(void)fwrite(s, 1, k, f);
		if (*e == '\0')
			break;
	}
	if (fclose(f) != 0) {
		warn("open_memstream");
		free(b);
		return (NULL);
	}
	return (b);
}

/*
 * image's UEFI vars template's size, its fragment's vars (create's
 * copy), into *max.  0, or -1 said: no fragment, no vars, no template.
 */
static int
vars_max(const char *image, off_t *max)
{
	struct vm_map	 m = { NULL, 0 };
	struct vm_opt	*o;
	struct stat	 sb;
	char		 frag[PATH_MAX];
	int		 rc = -1;

	p_image(frag, sizeof(frag), image, ".yaml");
	if (merge_file(&m, frag) == 0 && (o = vm_map_get(&m, "vars")) !=
	    NULL && o->n == 1 && o->v[0] != NULL && stat(o->v[0], &sb) == 0 &&
	    S_ISREG(sb.st_mode)) {
		*max = sb.st_size;
		rc = 0;
	} else
		warnx("%s: no UEFI vars template, bound of VM's vars",
		    image);
	vm_map_free(&m);
	return (rc);
}

static int
clone_locked(const char *src, const char *dst, const struct vm_who *w,
    int *lk)
{
	struct vm_map	 m = { NULL, 0 };
	struct vm_text	 t = { NULL, 0, NULL, 0, 0, 0 };
	struct vm_opt	*o;
	struct vm_nic	 nic[VM_NICS_MAX];
	struct stat	 sb;
	enum vm_state	 st;
	char		 from[PATH_MAX], qcow[PATH_MAX], yaml[PATH_MAX];
	char		 drv[PATH_MAX], head[160], mac[VM_MAC_STR], *nv;
	char		 vars[PATH_MAX], addrs[VM_BRS * (INET_ADDRSTRLEN + 2)];
	char		 why[128], ns[VM_NIC_STR], as[INET_ADDRSTRLEN];
	const char	*img, *argv[] = { "qemu-img", "convert", "-q", "-O",
	    "qcow2", from, qcow, NULL };
	pid_t		 pid;
	time_t		 since;
	off_t		 vmax = -1;
	uid_t		 suid;
	gid_t		 sgid;
	size_t		 i, j;
	int		 has[3] = { 0, 0, 0 }, fd, boot, k, rc = 1;

	p_vm(yaml, sizeof(yaml), src, ".yaml");
	p_vm(from, sizeof(from), src, ".qcow2");
	p_vm(qcow, sizeof(qcow), dst, ".qcow2");
	if (!vm_there(yaml)) {
		warnx("%s: no VM", src);
		return (1);
	}
	if (vm_taken(dst))
		return (1);
	/* A src being built: its disk is not whole yet. */
	if (vm_building(src))
		return (1);
	if ((st = sv_state(&vm_kind, src, &pid, &since)) != VM_DOWN) {
		warnx("%s: %s", src, st == VM_UNKNOWN ? "state unknown" : "up");
		return (1);
	}
	/*
	 * src's ids (a VM from before them takes them here), and its disk
	 * its group's to read: the copy runs as dst's uid in that group.
	 */
	if ((rc = vm_ids(VM_IDS, src, &suid, &sgid)) == 1)
		rc = ids_take(src, &suid, &sgid);
	if (rc != 0)
		return (1);
	rc = 1;
	if ((fd = open(from, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0 || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		warnx("%s: no disk, %s", src, from);
		if (fd >= 0)
			(void)close(fd);
		return (1);
	}
	if (sb.st_uid == suid && fchmod(fd, (sb.st_mode & 0777) | S_IRGRP) !=
	    0) {
		warn("%s", from);
		(void)close(fd);
		return (1);
	}
	(void)close(fd);
	mac[0] = '\0';
	if (merge_file(&m, yaml) != 0 || update_of(&m, &boot) != 0 ||
	    vm_text_load(&t) != 0)
		goto out;
	/* src's forwards are src's: a host port forwards to one guest. */
	vm_map_del(&m, VM_FWD_KEY);
	for (i = 0; i < m.n; i++)
		for (j = 0; j < m.o[i].n; j++) {
			if (m.o[i].v[j] == NULL)
				continue;
			if ((nv = clone_value(m.o[i].v[j], src, dst, &t, mac,
			    has)) == NULL)
				goto out;
			free(m.o[i].v[j]);
			m.o[i].v[j] = nv;
		}
	/* Its disk elsewhere, the clone would share it. */
	if (!has[0]) {
		warnx("%s: YAML has no file=%s", src, from);
		goto out;
	}
	seed_drive(drv, sizeof(drv), dst);
	if (!has[1] && vm_map_add(&m, "drive", drv) != 0) {
		warn("%s", dst);
		goto out;
	}
	/* Each NIC's address on a bridge of vm_brs a new one: src's taken. */
	addrs[0] = '\0';
	if ((k = vm_nics(&m, 0, nic, VM_NICS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: %s", src, why);
		goto out;
	}
	o = vm_map_get(&m, VM_NIC_KEY);
	for (i = 0; i < (size_t)k; i++) {
		if (nic[i].br != NULL && vm_br_next(nic[i].br, &t,
		    &nic[i].addr, as, sizeof(as)) != 0)
			goto out;
		nic_addr_say(&nic[i], addrs, sizeof(addrs));
		vm_nic_str(&nic[i], ns, sizeof(ns));
		if ((nv = strdup(ns)) == NULL) {
			warn("%s", dst);
			goto out;
		}
		free(o->v[i]);
		o->v[i] = nv;
	}
	/* src's image key, the image it was made from, carried as it is. */
	img = (o = vm_map_get(&m, VM_IMAGE_KEY)) != NULL && o->n == 1 ?
	    o->v[0] : NULL;
	(void)snprintf(head, sizeof(head), "# swmtool vm clone %s %s\n", src,
	    dst);
	/*
	 * Its vars, src's copied: its boot entries kept.  No larger than
	 * the image's template, as qemu's pflash keeps them: src's guest
	 * writes them.
	 */
	p_vm(vars, sizeof(vars), src, ".vars.fd");
	if (has[2] && (img == NULL || !vm_image_name_ok(img))) {
		warnx("%s: no " VM_IMAGE_KEY " key of an image's name: its "
		    "UEFI vars' bound, its image's template, not known", src);
		goto out;
	}
	if (has[2] && vars_max(img, &vmax) != 0)
		goto out;
	if (vm_make(dst, argv, NULL, sgid, has[2] ? vars : NULL, vmax, &m,
	    head, boot, NULL, w, lk) != 0)
		goto out;
	printf("%s: cloned, %s, %s%s\n", dst, src, mac[0] != '\0' ? mac :
	    "no MAC", addrs);
	if (addrs[0] != '\0')
		(void)vm_nat_hup();
	rc = 0;
out:
	vm_map_free(&m);
	vm_text_free(&t);
	return (rc);
}

/*
 * Whom it lets in first (who_read): no key, nothing made.  Then the
 * lock, which vm_make lets go once the YAML is written.
 */
int
vm_clone(const char *src, const char *dst)
{
	struct vm_who	w;
	int		lk, rc = 1;

	if (vm_who_read(&w) == 0 && (lk = vm_lock()) >= 0) {
		rc = clone_locked(src, dst, &w, &lk);
		if (lk >= 0)
			(void)close(lk);
	}
	free(w.keys);
	return (rc);
}

static int
rm_locked(const char *name, int keep)
{
	static const char *const	ext[] = { ".yaml", ".seed.img",
	    ".vars.fd", ".build", ".killed", ".qcow2" };
	enum vm_state			st;
	char				p[PATH_MAX];
	pid_t				pid;
	time_t				since;
	size_t				i;
	int				rc = 0;

	if (vm_building(name))
		return (1);
	p_vm(p, sizeof(p), name, ".yaml");
	if (!vm_there(p)) {
		/* A build cut before its YAML: its build file alone. */
		p_vm(p, sizeof(p), name, ".build");
		if (unlink(p) == 0) {
			if (vm_ids_spend(VM_IDS, name) != 0)
				return (1);
			printf("%s: removed, cut build's file\n", name);
			return (0);
		}
		warnx("%s: no VM", name);
		return (1);
	}
	if ((st = sv_state(&vm_kind, name, &pid, &since)) != VM_DOWN) {
		warnx("%s: %s", name, st == VM_UNKNOWN ? "state unknown" :
		    "up");
		return (1);
	}
	if (sv_remove(&vm_kind, name) != 0)
		return (1);
	p_vm(p, sizeof(p), name, ".pass");
	if (vm_shred(p) != 0)
		rc = 1;
	for (i = 0; i < sizeof(ext) / sizeof(ext[0]) - (keep ? 1 : 0); i++) {
		p_vm(p, sizeof(p), name, ext[i]);
		if (unlink(p) != 0 && errno != ENOENT) {
			warn("%s", p);
			rc = 1;
		}
	}
	/* Spent, a kept disk's owner too: no VM is ever given them again. */
	if (vm_ids_spend(VM_IDS, name) != 0)
		rc = 1;
	if (rc == 0)
		printf("%s: removed%s\n", name, keep ? ", disk kept" : "");
	return (rc);
}

/*
 * Under VM_DIR's lock, so no create or clone of name starts while its
 * files go; refused while it is built (vm_building).  A cut build's
 * files, its YAML, its build file held by none, go too.
 */
int
vm_rm(const char *name, int keep)
{
	int	lk, rc, had;

	if ((lk = vm_lock()) < 0)
		return (1);
	had = vm_nat_had(&vm_kind, name);
	rc = rm_locked(name, keep);
	(void)close(lk);
	/* Its forwards' rules and its pin go with it. */
	if (rc == 0 && had)
		vm_fwd_tell();
	return (rc);
}

/* An image's file name, <image>.qcow2. */
static int
is_image(const struct dirent *d)
{
	size_t	n = strlen(d->d_name);
	char	name[VM_IMAGE_MAX + 1];

	if (n <= 6 || n - 6 > VM_IMAGE_MAX ||
	    strcmp(d->d_name + n - 6, ".qcow2") != 0)
		return (0);
	memcpy(name, d->d_name, n - 6);
	name[n - 6] = '\0';
	return (vm_image_name_ok(name));
}

int
vm_image_print(const char *dir, int (*is)(const struct dirent *),
    size_t ext, const char *(*sum)(const char *))
{
	struct dirent	**d = NULL;
	struct stat	  sb;
	struct tm	  tm;
	char		  size[8], date[16];
	int		  dfd, n, i;

	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		if (errno != ENOENT) {
			warn("%s", dir);
			return (1);
		}
		n = 0;
	} else if ((n = scandir(dir, &d, is, alphasort)) < 0) {
		warn("%s", dir);
		(void)close(dfd);
		return (1);
	}
	printf("%-*s %-5s %-*s%s\n", VM_IMAGE_MAX / 2, "name", "size",
	    sum != NULL ? 10 : 0, "date", sum != NULL ? " sum" : "");
	for (i = 0; i < n; i++) {
		if (fstatat(dfd, d[i]->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0)
			memset(&sb, 0, sizeof(sb));
		if (!S_ISREG(sb.st_mode) || humanize_number(size, 6,
		    sb.st_size, "", HN_AUTOSCALE, HN_DECIMAL | HN_NOSPACE |
		    HN_B) < 0)
			(void)strlcpy(size, "-", sizeof(size));
		if (localtime_r(&sb.st_mtime, &tm) == NULL ||
		    strftime(date, sizeof(date), "%Y-%m-%d", &tm) == 0)
			(void)strlcpy(date, "-", sizeof(date));
		printf("%-*.*s %-5s %-*s%s%s\n", VM_IMAGE_MAX / 2,
		    (int)(strlen(d[i]->d_name) - ext), d[i]->d_name, size,
		    sum != NULL ? 10 : 0, date, sum != NULL ? " " : "",
		    sum != NULL ? sum(d[i]->d_name) : "");
		free(d[i]);
	}
	free(d);
	if (dfd >= 0)
		(void)close(dfd);
	return (0);
}

int
vm_image_list(void)
{
	return (vm_image_print(VM_IMAGES, is_image, sizeof(".qcow2") - 1,
	    NULL));
}

/* A disk as vm list -v says it: -1 a size not read. */
struct vm_disk {
	int64_t	size;			/* its guest's, bytes */
	int64_t	used;			/* the host's blocks, bytes */
	char	backing[PATH_MAX];	/* a qcow2's, "" none */
};

/*
 * The disk at path into d: its blocks; with qcow2 (its drive's format,
 * so qemu reads its header, never its guest), its virtual size and
 * backing file, the header's, one not absolute in VM_DIR, as written;
 * else, raw, its length, no backing file, whatever its first bytes
 * are.  0, or -1 and errno: no file read (EINVAL, not a regular file),
 * or a backing file past d's (ENAMETOOLONG).
 */
static int
drive_read(const char *path, int qcow2, struct vm_disk *d)
{
	struct stat	sb;
	char		name[PATH_MAX];
	uint64_t	size;
	int		fd, data, rc = 0;

	d->size = d->used = -1;
	d->backing[0] = '\0';
	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		(void)close(fd);
		errno = EINVAL;
		return (-1);
	}
	d->used = (int64_t)sb.st_blocks * 512;
	if (!qcow2 || vm_qcow2_head(fd, name, sizeof(name), &data,
	    &size) != 0)
		d->size = sb.st_size;
	else {
		d->size = (int64_t)size;
		if (name[0] != '\0' && (size_t)snprintf(d->backing,
		    sizeof(d->backing), "%s%s", name[0] == '/' ? "" :
		    VM_DIR "/", name) >= sizeof(d->backing))
			rc = -1;
	}
	(void)close(fd);
	if (rc != 0)
		errno = ENAMETOOLONG;
	return (rc);
}

void
vm_drives_show(const char *name, const struct vm_map *m)
{
	struct vm_disk	 d;
	struct vm_opt	*o;
	char		 seed[PATH_MAX], vars[PATH_MAX], f[PATH_MAX], fmt[16];
	char		 w[16], vs[16], us[16], *p;
	const char	*sp = "none", *vp = "none";
	size_t		 i;
	int		 nd = 0, ro;

	if (m == NULL) {
		printf("  disk: ?\n  seed: ?\n  vars: ?\n");
		return;
	}
	p_vm(seed, sizeof(seed), name, ".seed.img");
	p_vm(vars, sizeof(vars), name, ".vars.fd");
	o = vm_map_get(m, "drive");
	for (i = 0; o != NULL && i < o->n; i++) {
		if (o->v[i] == NULL || !vm_part(o->v[i], "file=", f,
		    sizeof(f)))
			continue;
		if (strcmp(f, seed) == 0)
			sp = seed;
		else if (strcmp(f, vars) == 0)
			vp = vars;
		/* The firmware's code, the image's: no VM's own. */
		else if (!vm_part(o->v[i], "if=", w, sizeof(w)) ||
		    strcmp(w, "pflash") != 0) {
			if (!vm_part(o->v[i], "format=", fmt, sizeof(fmt)))
				(void)strlcpy(fmt, "none", sizeof(fmt));
			/* A file of the VM's uid, 0600: root reads it. */
			ro = drive_read(f, strcmp(fmt, "qcow2") == 0,
			    &d) != 0 && errno == EACCES;
			/* A header's name to a terminal: its guest's bytes. */
			for (p = d.backing; *p != '\0'; p++)
				if (*p < 0x20 || *p > 0x7e)
					*p = '?';
			vt_size_str(vs, sizeof(vs), d.size);
			vt_size_str(us, sizeof(us), d.used);
			printf("  disk: %s, %s, size %s, used %s, "
			    "backing %s%s\n", f, fmt, d.size < 0 ? "?" : vs,
			    d.used < 0 ? "?" : us, d.size < 0 ? "?" :
			    d.backing[0] != '\0' ? d.backing : "none",
			    ro ? " (root only)" : "");
			nd++;
		}
	}
	printf("%s  seed: %s\n  vars: %s\n", nd == 0 ? "  disk: none\n" : "",
	    sp, vp);
}

/* A VM's disk's file name, VM_DIR's <name>.qcow2. */
static int
is_disk(const struct dirent *d)
{
	size_t	n = strlen(d->d_name);
	char	name[VM_NAME_MAX + 1];

	if (n <= 6 || n - 6 > VM_NAME_MAX ||
	    strcmp(d->d_name + n - 6, ".qcow2") != 0)
		return (0);
	memcpy(name, d->d_name, n - 6);
	name[n - 6] = '\0';
	return (vm_name_ok(name));
}

int
vm_image_rm(const char *image)
{
	static const char *const	  ext[] = { ".qcow2", ".sha256", ".log",
	    ".yaml" };
	struct dirent			**d = NULL;
	struct vm_text			  t = { NULL, 0, NULL, 0, 0, 0 };
	struct vm_disk			  dk;
	char				  img[PATH_MAX], p[PATH_MAX];
	size_t				  i;
	int				  n = 0, k, lk, rc = 1;

	/* No create's check of the image, nor a clone, between. */
	if ((lk = vm_lock()) < 0)
		return (1);
	p_image(img, sizeof(img), image, ".qcow2");
	if (!vm_there(img)) {
		warnx("%s: no image", image);
		goto out;
	}
	if ((n = scandir(VM_DIR, &d, is_disk, alphasort)) < 0) {
		warn(VM_DIR);
		n = 0;
		goto out;
	}
	for (k = 0; k < n; k++) {
		(void)snprintf(p, sizeof(p), VM_DIR "/%s", d[k]->d_name);
		if (drive_read(p, 1, &dk) == 0 &&
		    strcmp(dk.backing, img) == 0 && text_add(&t, d[k]->d_name,
		    strlen(d[k]->d_name) - 6) != 0)
			goto out;
	}
	if (t.n > 0) {
		for (i = 0; i + 1 < t.n; i++)
			if (t.b[i] == '\n')
				t.b[i] = ' ';
		t.b[t.n - 1] = '\0';
		warnx("%s: in use, %s", image, t.b);
		goto out;
	}
	rc = 0;
	for (i = 0; i < sizeof(ext) / sizeof(ext[0]); i++) {
		p_image(p, sizeof(p), image, ext[i]);
		if (unlink(p) != 0 && errno != ENOENT) {
			warn("%s", p);
			rc = 1;
		}
	}
	if (rc == 0)
		printf("%s: removed\n", image);
out:
	(void)close(lk);
	for (k = 0; k < n; k++)
		free(d[k]);
	free(d);
	vm_text_free(&t);
	return (rc);
}

int
vm_image_sha256(const char *path, char hex[SHA256_HEX])
{
	struct sha256_ctx	 c;
	uint8_t			 d[SHA256_LEN];
	char			*b;
	ssize_t			 r;
	int			 fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if ((b = malloc(1 << 20)) == NULL) {
		warn("malloc");
		(void)close(fd);
		return (-1);
	}
	sha256_init(&c);
	while ((r = read(fd, b, 1 << 20)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			warn("%s", path);
			free(b);
			(void)close(fd);
			return (-1);
		}
		sha256_update(&c, b, (size_t)r);
	}
	free(b);
	(void)close(fd);
	sha256_final(&c, d);
	sha256_tohex(d, hex);
	return (0);
}

/* s, a new file dir/<image><ext>, 0444, one there before gone.  0, -1. */
static int
seal_file(const char *dir, const char *image, const char *ext,
    const char *s)
{
	char	p[PATH_MAX];
	size_t	n = strlen(s);
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/%s%s", dir, image, ext);
	if (unlink(p) != 0 && errno != ENOENT) {
		warn("%s", p);
		return (-1);
	}
	if ((fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0444)) < 0) {
		warn("%s", p);
		return (-1);
	}
	if (fchmod(fd, 0444) != 0 || write(fd, s, n) != (ssize_t)n ||
	    close(fd) != 0) {
		warn("%s", p);
		(void)unlink(p);
		return (-1);
	}
	return (0);
}

int
vm_image_seal(const char *dir, const char *image, const char *disk,
    const char *yaml)
{
	char		hex[SHA256_HEX], line[SHA256_HEX + VM_IMAGE_MAX + 16];
	char		p[PATH_MAX], past[PATH_MAX], *frag;
	uint64_t	size;
	int		fd, data, rc;

	/* An image there keeps its sum and fragment: none written over. */
	(void)snprintf(p, sizeof(p), "%s/%s.qcow2", dir, image);
	if (vm_there(p)) {
		warnx("%s: there; new version is new name", p);
		return (-1);
	}
	if ((fd = open(disk, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		warn("%s", disk);
		return (-1);
	}
	rc = vm_qcow2_head(fd, past, sizeof(past), &data, &size);
	(void)close(fd);
	if (rc != 0 || past[0] != '\0' || data) {
		warnx("%s: %s", disk, rc != 0 ? "not qcow2" : data ?
		    "external data file, which every VM of it would read" :
		    "backing file, which every VM of it would read");
		return (-1);
	}
	if (vm_image_sha256(disk, hex) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "%s  %s.qcow2\n", hex, image);
	if (asprintf(&frag, "%s%sseed: %d\n", yaml != NULL ? yaml : "",
	    yaml != NULL && yaml[0] != '\0' && yaml[strlen(yaml) - 1] !=
	    '\n' ? "\n" : "", VM_SEED_BRS) < 0) {
		warn("asprintf");
		return (-1);
	}
	rc = seal_file(dir, image, ".sha256", line) != 0 ||
	    seal_file(dir, image, ".yaml", frag) != 0;
	free(frag);
	if (rc != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s.log", dir, image);
	if (chmod(p, 0444) != 0 && errno != ENOENT) {
		warn("%s", p);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s.qcow2", dir, image);
	if (chmod(disk, 0444) != 0 || renameat2(AT_FDCWD, disk, AT_FDCWD, p,
	    RENAME_NOREPLACE) != 0) {
		warn("%s", p);
		return (-1);
	}
	return (0);
}

static void
build_usage(void)
{
	fprintf(stderr, "usage: swmtool vm image build void [--repo URL] "
	    "[--dir DIR] | fedora-45 [--dir DIR] | openbsd-8.0 [--dir DIR]\n");
}

int
vm_image_build(int argc, char **argv)
{
	/* Each builder's programs and files there before its first step. */
	if (argc >= 1 && strcmp(argv[0], "void") == 0)
		return (vm_need(vm_need_void) != 0 ? 1 :
		    vm_image_build_void(argc - 1, argv + 1));
	if (argc >= 1 && vmi_recipe(argv[0]) != NULL)
		return (vm_need(vm_need_fedora) != 0 ? 1 :
		    vm_image_build_fedora(argc, argv));
	if (argc >= 1 && strcmp(argv[0], VMO_NAME) == 0)
		return (vm_need(vm_need_openbsd) != 0 ? 1 :
		    vm_image_build_openbsd(argc - 1, argv + 1));
	build_usage();
	return (2);
}
