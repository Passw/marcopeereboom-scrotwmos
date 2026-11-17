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
 * swmtool ct's images, and the containers made from them (design:
 * doc/design-byol-containers.md, "Images and clones").
 *
 *   swmtool ct create <name> <image> <size> [-n net] [-P pkgs] [-p]
 *   swmtool ct clone <src> <dst>
 *   swmtool ct rm <name> [-k]
 *   swmtool ct pass <name>
 *   swmtool ct image list
 *   swmtool ct image rm <image>
 *   swmtool ct image build void [--repo URL]
 *
 * An image is CT_IMAGES/<image>/, a Void root vm_image_void.c's
 * ct_work makes in the build range, its ids moved to 0 up
 * (ct_image_take), never changed; CT_IMAGES is root's alone, 0700: the
 * image's setuid files are root's until a create moves them.  Beside
 * it <image>.log.
 *
 * A container is CT_DIR/<name>/, a copy of its image (reflinked where
 * the file system can), each id moved into the container's range, a
 * line ct:<start>:CT_RANGE_IDS of /etc/subuid's and /etc/subgid's
 * (CT_RANGE_FLOOR up, both written or neither, under shadow's locks);
 * its YAML, CT_DIR/<name>.yaml, its size's memory, cpus and pids and its
 * net; its password, CT_DIR/<name>.pass, root's alone.  The copy is made
 * in CT_DIR/.new.<name>/, root's, 0700, its range beside it, and moved
 * to its name only once its ids are its range's: a cut one's rm takes
 * it and frees the range.  Its seed, the VM seed's files, is CT_SEED in the
 * root, its range root's, 0400: the image's rc.local reads it at each
 * start, before runsvdir (ct_run.c), and makes the user, its key, its
 * password, and on a new id new host keys and a machine-id.  Host root
 * writes into a root only here, before it is ever run, or into a stopped
 * one's copy, each path beneath it, no link followed.
 */

#include "installer/appliance.h"	/* fill_file_at */
#include "installer/ct.h"
#include "installer/install.h"
#include "lib/libsession/beneath.h"

#include <sys/random.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CT_RESOLV	"/etc/resolv.conf"
#define CT_HEAD_MAX	256
#define CT_NEW		".new."		/* CT_DIR/.new.<name>/: a cut create */

static const char *const	ct_subid[2] = { "/etc/subuid", "/etc/subgid" };
static const char *const	ct_ext[] = { ".yaml", "", ".pass", NULL };

/* A container's file: CT_DIR/<name><ext>. */
static void
p_ct(char *b, size_t n, const char *name, const char *ext)
{
	(void)snprintf(b, n, CT_DIR "/%s%s", name, ext);
}

/* Its create's or clone's own directory, CT_DIR/.new.<name>. */
static void
p_new(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, CT_DIR "/" CT_NEW "%s", name);
}

/* name taken: its YAML, root, password, or a cut create's.  1 said; 0. */
static int
ct_taken(const char *name)
{
	char	p[PATH_MAX];

	if (vm_name_taken(CT_DIR, name, ct_ext))
		return (1);
	p_new(p, sizeof(p), name);
	if (vm_there(p)) {
		warnx("%s: a cut create's or clone's, %s: swmtool ct rm %s",
		    name, p, name);
		return (1);
	}
	return (0);
}

/*
 * file's lock, shadow's own: <file>.lock made by a link, as commonio
 * takes it, so useradd and usermod wait on this as on each other.  0,
 * or -1 said.
 */
static int
subid_lock(const char *file)
{
	char	tmp[PATH_MAX], lock[PATH_MAX], pid[24];
	int	fd, rc;

	(void)snprintf(tmp, sizeof(tmp), "%s.%ld", file, (long)getpid());
	(void)snprintf(lock, sizeof(lock), "%s.lock", file);
	(void)snprintf(pid, sizeof(pid), "%ld", (long)getpid());
	(void)unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s", tmp);
		return (-1);
	}
	rc = write(fd, pid, strlen(pid)) == (ssize_t)strlen(pid) &&
	    close(fd) == 0 ? link(tmp, lock) : -1;
	if (rc != 0)
		warn("%s", lock);
	(void)unlink(tmp);
	return (rc);
}

static void
subid_unlock(const char *file)
{
	char	lock[PATH_MAX];

	(void)snprintf(lock, sizeof(lock), "%s.lock", file);
	(void)unlink(lock);
}

/* buf, n bytes, beside file and renamed over it, root's, 0644; synced. */
static int
subid_write(const char *file, const char *buf, size_t n)
{
	char	tmp[PATH_MAX];
	int	fd;

	(void)snprintf(tmp, sizeof(tmp), "%s.ct.new", file);
	(void)unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) < 0 || fchmod(fd, 0644) != 0 ||
	    write(fd, buf, n) != (ssize_t)n || fsync(fd) != 0 ||
	    close(fd) != 0 || rename(tmp, file) != 0) {
		warn("%s", file);
		(void)unlink(tmp);
		return (-1);
	}
	return (0);
}

/*
 * Both subordinate id files with ct:<start>:CT_RANGE_IDS added (add) or
 * taken out: each locked as shadow locks it, read (VM_SUBID_MAX at
 * most), edited in memory, then both written or neither: a second write
 * that fails puts the first back.  /etc synced.  0, or -1 said.
 */
static int
subid_put(unsigned long start, int add)
{
	char	*old[2] = { NULL, NULL }, *out[2] = { NULL, NULL };
	size_t	 olen[2] = { 0, 0 }, len[2];
	int	 i, r, locked = 0, rc = -1, efd;

	for (; locked < 2; locked++)
		if (subid_lock(ct_subid[locked]) != 0)
			goto out;
	for (i = 0; i < 2; i++) {
		if ((r = vm_file_read(ct_subid[i], VM_SUBID_MAX, &old[i],
		    &olen[i])) < 0)
			goto out;
		if (r == 1 && (old[i] = strdup("")) == NULL) {
			warn("strdup");
			goto out;
		}
		if (ct_subid_edit(old[i], olen[i], start, add, &out[i],
		    &len[i]) < 0) {
			warn("%s", ct_subid[i]);
			goto out;
		}
	}
	if (subid_write(ct_subid[0], out[0], len[0]) != 0)
		goto out;
	if (subid_write(ct_subid[1], out[1], len[1]) != 0) {
		(void)subid_write(ct_subid[0], old[0], olen[0]);
		goto out;
	}
	if ((efd = open("/etc", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
		(void)fsync(efd);
		(void)close(efd);
	}
	rc = 0;
out:
	while (locked-- > 0)
		subid_unlock(ct_subid[locked]);
	for (i = 0; i < 2; i++) {
		free(old[i]);
		free(out[i]);
	}
	return (rc);
}

/*
 * A new range: the lowest start free in both files (ct_range_scan), the
 * same in each, its lines added and checked (ct_range).  Under CT_DIR's
 * lock.  The start, or 0 said.
 */
static unsigned long
range_new(void)
{
	char		why[256], *b;
	unsigned long	next[2];
	size_t		n;
	int		i, r;

	for (i = 0; i < 2; i++) {
		if ((r = vm_file_read(ct_subid[i], VM_SUBID_MAX, &b, &n)) < 0)
			return (0);
		if (r == 1) {
			b = NULL;
			n = 0;
		}
		r = ct_range_scan(b != NULL ? b : "", n, 0, &next[i], why,
		    sizeof(why));
		free(b);
		if (r != 0) {
			warnx("%s: %s", ct_subid[i], why);
			return (0);
		}
	}
	if (next[0] != next[1]) {
		warnx("/etc/subuid's first free range, %lu, is not "
		    "/etc/subgid's, %lu", next[0], next[1]);
		return (0);
	}
	if (subid_put(next[0], 1) != 0)
		return (0);
	if (ct_range((uid_t)next[0], (gid_t)next[0]) != 0) {
		(void)subid_put(next[0], 0);
		return (0);
	}
	return (next[0]);
}

/*
 * The seed in the root at rootfd, CT_SEED (vm_seed_put's files), 0400,
 * the directory 0700; uid's and gid's when uid is not -1, else the
 * shift's after.  0, or -1 said.
 */
static int
seed_root(int rootfd, const char *name, const struct vm_who *w,
    const char *pass, uid_t uid, gid_t gid)
{
	int	d, rc = -1;

	if (mkdir_beneath(rootfd, CT_SEED, 0700) != 0 ||
	    (d = openat_beneath(rootfd, CT_SEED, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0) {
		warn("%s: " CT_SEED, name);
		return (-1);
	}
	if (vm_seed_put(d, name, w, 0, pass, NULL, 0400, uid, gid) == 0) {
		if (fchmod(d, 0700) != 0 || (uid != (uid_t)-1 &&
		    fchown(d, uid, gid) != 0))
			warn("%s: " CT_SEED, name);
		else
			rc = 0;
	}
	(void)close(d);
	return (rc);
}

/*
 * The YAML of a new container into m: its size's keys (the user's size
 * file before the shipped one), its net; checked as start reads it.  0,
 * or -1 said.
 */
static int
yaml_new(struct vm_map *m, const char *name, const char *size,
    const char *net)
{
	struct ct_conf	 c;
	char		 p[PATH_MAX], why[512], *y;
	int		 rc;

	if (vm_size_merge(m, size, CT_RECIPES_ETC, CT_RECIPES) != 0)
		return (-1);
	vm_map_del(m, "net");
	if (vm_map_add(m, "net", net) != 0 || (y = vm_map_yaml(m, "")) ==
	    NULL) {
		warn("%s", name);
		return (-1);
	}
	p_ct(p, sizeof(p), name, ".yaml");
	if ((rc = ct_conf_parse(p, y, strlen(y), &c, why, sizeof(why))) != 0)
		warnx("%s", why);
	else
		ct_conf_free(&c);
	free(y);
	return (rc);
}

/*
 * from (a directory) copied whole, cp -a, reflinked where it can be, no
 * link followed, as CT_DIR/.new.<name>/root: that directory root's,
 * 0700, made new, start beside it in range, so a cut create's rm frees
 * the range.  root's fd into *rootfd.  0, or -1 said.
 */
static int
copy_root(const char *from, const char *name, unsigned long start,
    int *rootfd)
{
	char		 priv[SV_PATH], src[PATH_MAX], dst[PATH_MAX];
	char		 r[24];
	const char	*av[] = { "cp", "-a", "--reflink=auto", src, dst, NULL };
	int		 pfd;

	p_new(priv, sizeof(priv), name);
	if (mkdir(priv, 0700) != 0 || (pfd = open(priv, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", priv);
		return (-1);
	}
	(void)snprintf(r, sizeof(r), "%lu\n", start);
	if (fill_file_at(pfd, "range", r, strlen(r), 0600) != 0) {
		(void)close(pfd);
		return (-1);
	}
	(void)close(pfd);
	(void)snprintf(src, sizeof(src), "%s/.", from);
	(void)snprintf(dst, sizeof(dst), "%s/root", priv);
	if (run_tool("cp", av, NULL) != 0 ||
	    (*rootfd = open(dst, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		if (vm_there(dst))
			warn("%s", dst);
		return (-1);
	}
	return (0);
}

/*
 * A cut create's or clone's own directory, CT_DIR/.new.<name>: gone,
 * and the range its range file names freed.  1 when there was one, 0
 * not, -1 said.
 */
static int
new_reclaim(const char *name)
{
	char		 priv[SV_PATH], p[PATH_MAX], *b, *e;
	unsigned long	 start = 0;
	size_t		 n;

	p_new(priv, sizeof(priv), name);
	if (!vm_there(priv))
		return (0);
	(void)snprintf(p, sizeof(p), "%s/range", priv);
	if (vm_file_read(p, 32, &b, &n) == 0) {
		errno = 0;
		start = strtoul(b, &e, 10);
		if (errno != 0 || e == b || *e != '\n')
			start = 0;
		free(b);
	}
	if (remove_beneath(AT_FDCWD, priv) != 0) {
		warn("%s", priv);
		return (-1);
	}
	if (start != 0 && subid_put(start, 0) != 0)
		return (-1);
	printf("%s: a cut create's files removed%s\n", name, start != 0 ?
	    ", its range freed" : "");
	return (1);
}

/*
 * create's and clone's tail: the copy's ids moved from [uf, gf) up to
 * the range at start, its root renamed to CT_DIR/<name>, its password
 * and YAML (m, head first) laid.  On a failure all of it gone, the
 * range freed.  0, or -1 said.
 */
static int
ct_place(const char *name, unsigned long uf, unsigned long gf,
    unsigned long start, const char *pass, const struct vm_map *m,
    const char *head)
{
	struct shift	r = { uf, start, gf, start, CT_RANGE_IDS };
	char		priv[PATH_MAX], root[PATH_MAX], pp[PATH_MAX];
	char		yp[PATH_MAX];
	int		pfd;

	p_new(priv, sizeof(priv), name);
	p_ct(root, sizeof(root), name, "");
	p_ct(pp, sizeof(pp), name, ".pass");
	p_ct(yp, sizeof(yp), name, ".yaml");
	if ((pfd = open(priv, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		warn("%s", priv);
	else if (shift_beneath(pfd, "root", &r) != 0)
		warn("%s: its ids to %lu", name, start);
	else if (renameat(pfd, "root", AT_FDCWD, root) != 0)
		warn("%s", root);
	else if (vm_pass_write(pp, pass) == 0 &&
	    vm_yaml_write(yp, m, head) == 0) {
		(void)close(pfd);
		(void)remove_beneath(AT_FDCWD, priv);
		return (0);
	}
	if (pfd >= 0)
		(void)close(pfd);
	(void)vm_shred(pp);
	(void)unlink(yp);
	(void)remove_beneath(AT_FDCWD, root);
	(void)remove_beneath(AT_FDCWD, priv);
	(void)subid_put(start, 0);
	return (-1);
}

/* The host's resolver config, a copy in the root: net host's, -P's. */
static int
resolv_copy(int rootfd)
{
	char	*b;
	size_t	 n;
	int	 d, rc;

	if ((rc = vm_file_read(CT_RESOLV, 65536, &b, &n)) == 1)
		return (0);
	if (rc != 0)
		return (-1);
	if ((d = openat_beneath(rootfd, "etc", O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0) {
		warn("etc");
		free(b);
		return (-1);
	}
	rc = (unlinkat(d, "resolv.conf", 0) != 0 && errno != ENOENT) ||
	    fill_file_at(d, "resolv.conf", b, n, 0644) != 0 ? -1 : 0;
	(void)close(d);
	free(b);
	return (rc);
}

/* The copy at rootfd failed before ct_place: its directory, its range. */
static void
ct_unmake(const char *name, int rootfd, unsigned long start)
{
	char	priv[PATH_MAX];

	if (rootfd >= 0)
		(void)close(rootfd);
	p_new(priv, sizeof(priv), name);
	(void)remove_beneath(AT_FDCWD, priv);
	(void)subid_put(start, 0);
}

static int
create_locked(const char *name, const char *image, const char *size,
    const char *net, const char *pass, const struct vm_who *w)
{
	struct vm_map	 m = { NULL, 0 };
	struct stat	 sb;
	unsigned long	 start;
	char		 img[PATH_MAX], head[CT_HEAD_MAX];
	int		 rootfd = -1, rc = 1;

	if (ct_taken(name))
		return (1);
	(void)snprintf(img, sizeof(img), CT_IMAGES "/%s", image);
	if (lstat(img, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
		warnx("%s: no image", image);
		return (1);
	}
	(void)snprintf(head, sizeof(head), "# swmtool ct create %s %s %s\n",
	    name, image, size);
	if (yaml_new(&m, name, size, net) != 0 || (start = range_new()) == 0)
		goto out;
	if (copy_root(img, name, start, &rootfd) != 0 ||
	    seed_root(rootfd, name, w, pass, (uid_t)-1, (gid_t)-1) != 0 ||
	    resolv_copy(rootfd) != 0) {
		ct_unmake(name, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(name, 0, 0, start, pass, &m, head) != 0)
		goto out;
	printf("%s: created, %s, %s, range %lu, net %s\n", name, image, size,
	    start, net);
	rc = 0;
out:
	vm_map_free(&m);
	return (rc);
}

/*
 * Whom it lets in first (vm_who_read): no key, nothing made.  -p's
 * password asked next, never under the lock; a new one without.
 */
int
ct_create(const char *name, const char *image, const char *size,
    const char *net, int ask)
{
	struct vm_who	 w;
	char		 made[VM_PASS_LEN + 1], *pass = NULL;
	int		 lk, rc = 1;

	made[0] = '\0';
	if (vm_who_read(&w) != 0)
		rc = 1;
	else if (ask && ((pass = ask_secret("password")) == NULL ||
	    pass[0] == '\0' || strlen(pass) > VM_PASS_MAX))
		warnx("%s: no password", name);
	else if ((ask || vm_pass_new(made) == 0) &&
	    (lk = vm_dir_lock(CT_DIR, "ct")) >= 0) {
		rc = create_locked(name, image, size, net, ask ? pass : made,
		    &w);
		(void)close(lk);
	}
	if (pass != NULL) {
		explicit_bzero(pass, strlen(pass));
		free(pass);
	}
	explicit_bzero(made, sizeof(made));
	free(w.keys);
	return (rc);
}

/* name's root's owner, its range's start; down, and its root a root. */
static int
ct_down_root(const char *name, unsigned long *start)
{
	struct stat	sb;
	struct sv	s;
	char		p[PATH_MAX];
	int		temp, up;

	if ((up = sv_up(&ct_kind, name, &temp, &s)) != 0) {
		warnx("%s: %s", name, up < 0 ? "state unknown" : "up");
		return (-1);
	}
	p_ct(p, sizeof(p), name, "");
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid == 0 ||
	    sb.st_uid != sb.st_gid || ct_range(sb.st_uid, sb.st_gid) != 0) {
		warnx("%s: no container's root", name);
		return (-1);
	}
	*start = sb.st_uid;
	return (0);
}

static int
clone_locked(const char *src, const char *dst, const char *pass,
    const struct vm_who *w)
{
	struct vm_map	 m = { NULL, 0 };
	unsigned long	 from, start;
	char		 sp[PATH_MAX], head[CT_HEAD_MAX], why[512], *b;
	size_t		 n;
	int		 rootfd = -1, rc = 1;

	p_ct(sp, sizeof(sp), src, ".yaml");
	if (!vm_there(sp)) {
		warnx("%s: no container", src);
		return (1);
	}
	if (ct_taken(dst) || ct_down_root(src, &from) != 0 ||
	    vm_file_read(sp, VM_CONF_MAX, &b, &n) != 0)
		return (1);
	rc = vm_map_merge(&m, sp, b, n, why, sizeof(why));
	free(b);
	if (rc != 0) {
		warnx("%s", why);
		rc = 1;
		goto out;
	}
	rc = 1;
	(void)snprintf(head, sizeof(head), "# swmtool ct clone %s %s\n", src,
	    dst);
	if ((start = range_new()) == 0)
		goto out;
	p_ct(sp, sizeof(sp), src, "");
	/* src's ids still: its seed's files theirs, the shift moves them. */
	if (copy_root(sp, dst, start, &rootfd) != 0 ||
	    seed_root(rootfd, dst, w, pass, (uid_t)from, (gid_t)from) != 0) {
		ct_unmake(dst, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(dst, from, from, start, pass, &m, head) != 0)
		goto out;
	printf("%s: cloned, %s, range %lu\n", dst, src, start);
	rc = 0;
out:
	vm_map_free(&m);
	return (rc);
}

int
ct_clone(const char *src, const char *dst)
{
	struct vm_who	w;
	char		made[VM_PASS_LEN + 1];
	int		lk, rc = 1;

	if (vm_who_read(&w) == 0 && vm_pass_new(made) == 0 &&
	    (lk = vm_dir_lock(CT_DIR, "ct")) >= 0) {
		rc = clone_locked(src, dst, made, &w);
		(void)close(lk);
	}
	explicit_bzero(made, sizeof(made));
	free(w.keys);
	return (rc);
}

static int
rm_locked(const char *name, int keep)
{
	static const char *const	ext[] = { ".yaml", CT_PKGNET };
	unsigned long			start = 0;
	char				p[PATH_MAX];
	size_t				i;
	int				cut, yaml, rc = 0;

	if ((cut = new_reclaim(name)) < 0)
		return (1);
	p_ct(p, sizeof(p), name, "");
	if (vm_there(p) && ct_down_root(name, &start) != 0)
		return (1);
	p_ct(p, sizeof(p), name, ".yaml");
	if (!(yaml = vm_there(p))) {
		/* rm -k's root alone: it and its range go now. */
		if (start == 0 && cut)
			return (0);
		if (start == 0) {
			warnx("%s: no container", name);
			return (1);
		}
		if (keep) {
			warnx("%s: root already kept", name);
			return (1);
		}
	}
	if (sv_remove(&ct_kind, name) != 0)
		return (1);
	/* What its runs left: its cgroups, its pid and console's dir. */
	if (ct_cg_clean(name) != 0)
		rc = 1;
	(void)snprintf(p, sizeof(p), CT_RUN "/%s", name);
	if (remove_beneath(AT_FDCWD, p) != 0) {
		warn("%s", p);
		rc = 1;
	}
	p_ct(p, sizeof(p), name, ".pass");
	if (vm_shred(p) != 0)
		rc = 1;
	for (i = 0; i < sizeof(ext) / sizeof(ext[0]); i++) {
		p_ct(p, sizeof(p), name, ext[i]);
		if (unlink(p) != 0 && errno != ENOENT) {
			warn("%s", p);
			rc = 1;
		}
	}
	/* The root kept, its range with it: its files are that range's. */
	if (keep && yaml && start != 0) {
		if (rc == 0)
			printf("%s: removed, root and range kept\n", name);
		return (rc);
	}
	if (start != 0) {
		p_ct(p, sizeof(p), name, "");
		if (remove_beneath(AT_FDCWD, p) != 0) {
			warn("%s", p);
			rc = 1;
		} else if (subid_put(start, 0) != 0)
			rc = 1;
	}
	if (rc == 0)
		printf("%s: removed%s\n", name, start != 0 ? ", its range freed" :
		    "");
	return (rc);
}

int
ct_rm(const char *name, int keep)
{
	int	lk, rc;

	if ((lk = vm_dir_lock(CT_DIR, "ct")) < 0)
		return (1);
	rc = rm_locked(name, keep);
	(void)close(lk);
	return (rc);
}

int
ct_pass(const char *name)
{
	char	p[PATH_MAX];

	p_ct(p, sizeof(p), name, ".pass");
	return (vm_pass_print(p, name));
}

int
ct_image_take(int wfd, const char *dir, const char *name, uid_t uid,
    gid_t gid)
{
	struct shift	r = { uid, 0, gid, 0, CT_RANGE_IDS };
	struct stat	sb;
	int		dfd;

	if (fstatat(wfd, "root", &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
	    !S_ISDIR(sb.st_mode) || uid == 0 || sb.st_uid != uid ||
	    sb.st_gid != gid) {
		warnx("root: not the build range's root directory");
		return (-1);
	}
	if (shift_beneath(wfd, "root", &r) != 0) {
		warn("root: its ids to 0");
		return (-1);
	}
	/* Its setuid files root's now: dir root's alone. */
	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchmod(dfd, 0700) != 0 ||
	    renameat(wfd, "root", dfd, name) != 0) {
		warn("%s/%s", dir, name);
		if (dfd >= 0)
			(void)close(dfd);
		return (-1);
	}
	(void)close(dfd);
	return (0);
}

/* An image's name, a directory's in CT_IMAGES. */
static int
is_image(const struct dirent *d)
{
	return (d->d_type == DT_DIR && vm_image_name_ok(d->d_name));
}

int
ct_image_list(void)
{
	return (vm_image_print(CT_IMAGES, is_image, 0));
}

int
ct_image_rm(const char *image)
{
	char	p[PATH_MAX];
	int	lk, rc = 0;

	if ((lk = vm_dir_lock(CT_DIR, "ct")) < 0)
		return (1);
	(void)snprintf(p, sizeof(p), CT_IMAGES "/%s", image);
	if (!vm_there(p)) {
		warnx("%s: no image", image);
		rc = 1;
	} else if (remove_beneath(AT_FDCWD, p) != 0) {
		warn("%s", p);
		rc = 1;
	} else {
		(void)snprintf(p, sizeof(p), CT_IMAGES "/%s.log", image);
		(void)unlink(p);
		printf("%s: removed\n", image);
	}
	(void)close(lk);
	return (rc);
}
