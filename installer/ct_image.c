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
 *   swmtool ct image check <image>
 *   swmtool ct image rm <image>
 *   swmtool ct image build void [--repo URL]
 *
 * An image is CT_IMAGES/<image>/, a Void root vm_image_void.c's
 * ct_work makes in the build range, its ids moved to 0 up
 * (ct_image_take), never changed; CT_IMAGES is root's alone, 0700: the
 * image's setuid files are root's until a create moves them.  Beside
 * it <image>.log and <image>.sha256 (CT_SUM), its tree's sum
 * (ct_tree_sum) when it was built, written before the image is there:
 * create checks its copy against it before an id moves, and refuses a
 * copy not that sum's, or an image with none.
 *
 * A container is CT_DIR/<name>/root/, in its wrapper CT_DIR/<name>/
 * (root's, the range's group, CT_WRAP_MODE: no other host user reaches
 * it), a copy of its image (reflinked where the file system can), each
 * id moved into the container's range, a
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
#include "lib/libsession/net_dhcp.h"

#include <sys/random.h>
#include <sys/stat.h>

#include <arpa/inet.h>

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

/*
 * name taken: its YAML, root, password, or a cut create's or move's.  1
 * said; 0.
 */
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
	(void)snprintf(p, sizeof(p), CT_DIR "/.wrap.%s", name);
	if (vm_there(p)) {
		warnx("%s: a cut move's, %s: swmtool ct rm %s", name, p, name);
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
 * shift's after.  No NIC's words: the host sets a container's NICs
 * (ct_run.c).  0, or -1 said.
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

/* m as start reads it, name's YAML: 0, or -1 said. */
static int
yaml_check(const struct vm_map *m, const char *name)
{
	struct ct_conf	 c;
	char		 p[PATH_MAX], why[512], *y;
	int		 rc;

	if ((y = vm_map_yaml(m, "")) == NULL) {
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
 * m's NICs, its net's bridges (net's words, in order): a MAC each from
 * t's pool (name's, vm_mac_new); on lan0, lan's words (ct_lan_str's);
 * on VMNAT_BR, a free address there, its words into *ns (the address,
 * the gateway its resolver), *nat 1.  Any net, mac, lan0 and VMNAT_BR it
 * had replaced.  0, or -1 said.
 */
static int
nics_new(struct vm_map *m, const char *name, const char *const br[],
    int nb, const struct ct_lan *lan, struct vm_text *t,
    struct vm_nat_seed *ns, int *nat)
{
	struct in_addr	in;
	char		mac[VM_MAC_STR], addr[INET_ADDRSTRLEN];
	char		lw[CT_LAN_STR];
	int		i;

	if (lan != NULL)
		ct_lan_str(lan, lw, sizeof(lw));

	*nat = 0;
	vm_map_del(m, "net");
	vm_map_del(m, "mac");
	vm_map_del(m, "lan0");
	vm_map_del(m, VMNAT_BR);
	for (i = 0; i < nb; i++) {
		if (vm_mac_new(t, name, mac) != 0)
			return (-1);
		if (vm_map_add(m, "net", br[i]) != 0 ||
		    vm_map_add(m, "mac", mac) != 0 || (strcmp(br[i], "lan0") ==
		    0 && vm_map_add(m, "lan0", lw) != 0)) {
			warn("%s", name);
			return (-1);
		}
		if (strcmp(br[i], VMNAT_BR) != 0)
			continue;
		if (vm_nat_take(m, t, addr, sizeof(addr)) != 0)
			return (-1);
		if (inet_pton(AF_INET, addr, &in) != 1) {
			warnx("%s: %s", VMNAT_BR, addr);
			return (-1);
		}
		memset(ns, 0, sizeof(*ns));
		vm_nat_seed_set(ns, mac, ntohl(in.s_addr));
		*nat = 1;
	}
	return (0);
}

/*
 * The YAML of a new container into m: its size's keys (the user's size
 * file before the shipped one), its net: none, host, or its NICs on the
 * bridges br (nb, nics_new's, lan0's words lan); checked as start reads
 * it.  0, or -1 said.
 */
static int
yaml_new(struct vm_map *m, const char *name, const char *size,
    enum ct_net net, const char *const br[], int nb,
    const struct ct_lan *lan, struct vm_text *t, struct vm_nat_seed *ns,
    int *nat)
{
	*nat = 0;
	if (vm_size_merge(m, size, CT_RECIPES_ETC, CT_RECIPES) != 0)
		return (-1);
	/* A size's forwards are no new container's: ct port gives its own. */
	vm_map_del(m, VM_FWD_KEY);
	if (net == CT_NET_BRIDGE) {
		if (nics_new(m, name, br, nb, lan, t, ns, nat) != 0)
			return (-1);
	} else {
		vm_map_del(m, "net");
		if (vm_map_add(m, "net", net == CT_NET_HOST ? "host" :
		    "none") != 0) {
			warn("%s", name);
			return (-1);
		}
	}
	return (yaml_check(m, name));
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
 * A root's wrapper, path, made: root's, its group gid (the range's
 * first), CT_WRAP_MODE.  Its fd, or -1 said.
 */
static int
wrap_make(const char *path, gid_t gid)
{
	int	fd;

	if (mkdir(path, 0700) != 0) {
		warn("%s", path);
		return (-1);
	}
	if ((fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchown(fd, 0, gid) != 0 ||
	    fchmod(fd, CT_WRAP_MODE) != 0) {
		warn("%s", path);
		if (fd >= 0)
			(void)close(fd);
		(void)rmdir(path);
		return (-1);
	}
	return (fd);
}

int
ct_hostnics_mark(int wfd, const char *wrap)
{
	int	fd;

	if ((fd = openat(wfd, CT_HOSTNICS, O_WRONLY | O_CREAT | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s/" CT_HOSTNICS, wrap);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

int
ct_hostnics_is(const char *name)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), CT_DIR "/%s/" CT_HOSTNICS, name);
	return (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == 0);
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
    const char *head, int hostnics)
{
	struct shift	r = { uf, start, gf, start, CT_RANGE_IDS };
	char		priv[PATH_MAX], wrap[PATH_MAX], pp[PATH_MAX];
	char		yp[PATH_MAX];
	int		pfd, wfd = -1;

	p_new(priv, sizeof(priv), name);
	p_ct(wrap, sizeof(wrap), name, "");
	p_ct(pp, sizeof(pp), name, ".pass");
	p_ct(yp, sizeof(yp), name, ".yaml");
	if ((pfd = open(priv, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		warn("%s", priv);
	else if (shift_beneath(pfd, "root", &r) != 0)
		warn("%s: its ids to %lu", name, start);
	else if ((wfd = wrap_make(wrap, (gid_t)start)) < 0)
		;
	else if (renameat(pfd, "root", wfd, CT_ROOT) != 0)
		warn("%s/" CT_ROOT, wrap);
	else if (hostnics && ct_hostnics_mark(wfd, wrap) != 0)
		;
	else if (vm_pass_write(pp, pass) == 0 &&
	    vm_yaml_write(yp, m, head) == 0) {
		(void)close(wfd);
		(void)close(pfd);
		(void)remove_beneath(AT_FDCWD, priv);
		return (0);
	}
	if (wfd >= 0)
		(void)close(wfd);
	if (pfd >= 0)
		(void)close(pfd);
	(void)vm_shred(pp);
	(void)unlink(yp);
	(void)remove_beneath(AT_FDCWD, wrap);
	(void)remove_beneath(AT_FDCWD, priv);
	(void)subid_put(start, 0);
	return (-1);
}

int
ct_wrap(const char *name)
{
	struct stat	sb;
	char		p[PATH_MAX], t[PATH_MAX], tr[PATH_MAX];
	int		lk, wfd = -1, rc = -1;

	if ((lk = vm_dir_lock(CT_DIR, "ct")) < 0)
		return (-1);
	p_ct(p, sizeof(p), name, "");
	(void)snprintf(t, sizeof(t), CT_DIR "/.wrap.%s", name);
	(void)snprintf(tr, sizeof(tr), CT_DIR "/.wrap.%s/" CT_ROOT, name);
	/*
	 * A move a crash cut: the root in the wrapper, the wrapper not at
	 * its name yet, goes on; a wrapper the root never reached goes.
	 */
	if (vm_there(t)) {
		if (vm_there(tr) && !vm_there(p)) {
			if (rename(t, p) != 0) {
				warn("%s", p);
				goto out;
			}
			printf("%s: a cut move's wrapper at its name\n", name);
		} else if (vm_there(tr) || rmdir(t) != 0) {
			warnx("%s: %s and %s both: one by hand", name, t, p);
			goto out;
		}
	}
	/* None, or a wrapper already (root's): nothing to move. */
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid == 0) {
		rc = 0;
		goto out;
	}
	/* Its group the range's, or the wrapper would bar it. */
	if (sb.st_uid != sb.st_gid || ct_range(sb.st_uid, sb.st_gid) != 0) {
		warnx("%s: not a container's root: a directory its range owns",
		    p);
		goto out;
	}
	if ((wfd = wrap_make(t, sb.st_gid)) < 0)
		goto out;
	if (renameat(AT_FDCWD, p, wfd, CT_ROOT) != 0) {
		warn("%s", p);
		(void)rmdir(t);
		goto out;
	}
	if (rename(t, p) != 0) {
		warn("%s", p);
		goto out;
	}
	printf("%s: its root moved into its wrapper, %o\n", name,
	    CT_WRAP_MODE);
	rc = 0;
out:
	if (wfd >= 0)
		(void)close(wfd);
	(void)close(lk);
	return (rc);
}

/*
 * The root at rootfd's resolver config, the root's owner's: with dns,
 * that address alone, lan0's own (its lan0 key's dns) or a VMNAT_BR
 * guest's (its gateway: vmnat sends its 53 on to the host's resolver);
 * else a copy of the host's.  Never the image's, the build host's.  -P's
 * run binds the host's over it (ct_run.c).  0, or -1 said.
 */
static int
resolv_put(int rootfd, const char *dns)
{
	struct stat	 sb;
	char		*b = NULL, s[64];
	const char	*w = s;
	size_t		 n = 0;
	int		 d, fd, rc;

	if (dns != NULL)
		n = (size_t)snprintf(s, sizeof(s), "nameserver %s\n", dns);
	else if ((rc = vm_file_read(CT_RESOLV, 65536, &b, &n)) == 0)
		w = b;
	else if (rc == 1)
		w = "";
	else
		return (-1);
	if (fstat(rootfd, &sb) != 0 || (d = openat_beneath(rootfd, "etc",
	    O_RDONLY | O_DIRECTORY, 0, 0)) < 0) {
		warn("etc");
		free(b);
		return (-1);
	}
	rc = -1;
	if ((unlinkat(d, "resolv.conf", 0) == 0 || errno == ENOENT) &&
	    (fd = regular_at(d, "resolv.conf", O_WRONLY | O_CREAT | O_EXCL,
	    0644)) >= 0) {
		if (write(fd, w, n) == (ssize_t)n &&
		    fchown(fd, sb.st_uid, sb.st_gid) == 0)
			rc = 0;
		if (close(fd) != 0)
			rc = -1;
	}
	if (rc != 0)
		warn("resolv.conf");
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

/*
 * net's bridges, nics (VM_NIC_* bits) into br, lan0's first; none given:
 * lan0 when lan is (no lan0 on the box refused, never net none), else
 * VMNAT_BR, else net none, said.  lan0 with its words alone, they with
 * it alone: no container sets its own address.  Each given there.
 * Their count, or -1 said.
 */
#define CT_LAN_HOW	"lan0: its address, -a '<addr>/<bits> via " \
			"<gateway> [dns <addr>]'"
static int
bridges_of(enum ct_net *net, int nics, const struct ct_lan *lan,
    const char *br[CT_NICS_MAX])
{
	int	nb = 0, i;

	if (*net != CT_NET_BRIDGE) {
		if (lan != NULL)
			warnx("-a: lan0's, with -n lan0 or both");
		return (lan != NULL ? -1 : 0);
	}
	if (nics == 0) {
		if (lan != NULL)
			nics = VM_NIC_LAN0;
		else if (vm_bridge_there(VMNAT_BR, 0))
			nics = VM_NIC_VMNAT;
		else {
			printf("no lan0 address or " VMNAT_BR ": net none\n");
			*net = CT_NET_NONE;
			return (0);
		}
	}
	if ((nics & VM_NIC_LAN0) && lan == NULL) {
		warnx(CT_LAN_HOW);
		return (-1);
	}
	if (!(nics & VM_NIC_LAN0) && lan != NULL) {
		warnx("-a: lan0's, with -n lan0 or both");
		return (-1);
	}
	if (nics & VM_NIC_LAN0)
		br[nb++] = "lan0";
	if (nics & VM_NIC_VMNAT)
		br[nb++] = VMNAT_BR;
	for (i = 0; i < nb; i++)
		if (!vm_bridge_there(br[i], 1))
			return (-1);
	return (nb);
}

/*
 * addr, lan0's, already another container's (t, every YAML's): said.
 * 1, or 0; 0 for none (dhcp's: the LAN's server gives each its own).
 */
static int
lan_taken(const struct vm_text *t, uint32_t addr)
{
	const struct vm_opt	*o;
	struct ct_lan		 l;
	char			 a[CT_LAN_STR];
	size_t			 i;

	for (i = 0; addr != 0 && i < t->nm; i++)
		if ((o = vm_map_get(&t->m[i], "lan0")) != NULL && o->n > 0 &&
		    o->v[0] != NULL && ct_lan_parse(o->v[0], &l) == NULL &&
		    l.addr == addr) {
			ct_lan_str(&l, a, sizeof(a));
			warnx("lan0: %s: another container's address", a);
			return (1);
		}
	return (0);
}

/*
 * image's sum there, as create needs it: refused, and said how, for an
 * image with none (built before sums), unread or malformed.  0, or 1.
 */
static int
image_has_sum(const char *image)
{
	char	hex[SHA256_HEX];
	int	dfd, r;

	if ((dfd = open(CT_IMAGES, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn(CT_IMAGES);
		return (1);
	}
	r = ct_sum_read(dfd, image, hex);
	(void)close(dfd);
	if (r == 1)
		warnx("%s: no sum, built before sums: not used; build it "
		    "again (swmtool ct image build void), then ct image rm "
		    "%s", image, image);
	else if (r != 0)
		warn("%s/%s" CT_SUM, CT_IMAGES, image);
	return (r != 0);
}

/*
 * name's copy of image, CT_DIR/.new.<name>/root, before any id moves or
 * seed lands: its tree the image's sum's, or refused, said.  One read:
 * what create uses is what was built.  0, or -1.
 */
static int
copy_sum_ok(const char *image, const char *name)
{
	char	dst[PATH_MAX];
	int	dfd, r;

	p_new(dst, sizeof(dst), name);
	(void)strlcat(dst, "/root", sizeof(dst));
	if ((dfd = open(CT_IMAGES, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn(CT_IMAGES);
		return (-1);
	}
	r = ct_sum_check(dfd, image, AT_FDCWD, dst);
	(void)close(dfd);
	if (r == CT_SUM_OK)
		return (0);
	if (r == CT_SUM_BAD)
		warnx("%s: its tree is not its sum's: changed since it was "
		    "built; not used (ct image check %s)", image, image);
	else if (r == CT_SUM_NONE)
		warnx("%s: its sum is gone", image);
	else
		warn("%s: its sum", image);
	return (-1);
}

/* The YAML's net, as create says it: none, host, lan0, vmnat0, both. */
static const char *
net_word(enum ct_net net, const char *const br[], int nb)
{
	if (net != CT_NET_BRIDGE)
		return (net == CT_NET_HOST ? "host" : "none");
	return (nb == 2 ? "both" : br[0]);
}

static int
create_locked(const char *name, const char *image, const char *size,
    enum ct_net net, int nics, const struct ct_lan *lan, const char *pass,
    const struct vm_who *w)
{
	struct vm_map		 m = { NULL, 0 };
	struct vm_text		 t = { NULL, 0, NULL, 0 };
	struct vm_nat_seed	 ns;
	struct in_addr		 in;
	struct stat		 sb;
	unsigned long		 start;
	const char		*br[CT_NICS_MAX] = { NULL, NULL };
	const char		*dns = NULL;
	char			 img[PATH_MAX], head[CT_HEAD_MAX];
	char			 ldns[INET_ADDRSTRLEN], lw[CT_LAN_STR];
	int			 rootfd = -1, nb, nat, rc = 1;

	if (ct_taken(name))
		return (1);
	(void)snprintf(img, sizeof(img), CT_IMAGES "/%s", image);
	if (lstat(img, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
		warnx("%s: no image", image);
		return (1);
	}
	if ((nb = bridges_of(&net, nics, lan, br)) < 0 ||
	    (nb > 0 && vm_text_load(&t) != 0))
		return (1);
	if (lan != NULL && lan_taken(&t, lan->addr))
		goto out;
	/* dhcp's engine runs as NET_DHCP_UID: no account's, no range's. */
	if (lan != NULL && lan->dhcp && vm_id_free(NET_DHCP_UID,
	    "the DHCP engine") != 0)
		goto out;
	/* Only an image with its sum: create checks its copy against it. */
	if (image_has_sum(image) != 0)
		goto out;
	if (lan != NULL)
		ct_lan_str(lan, lw, sizeof(lw));
	(void)snprintf(head, sizeof(head),
	    "# swmtool ct create %s %s %s%s%s%s%s%s\n", name, image, size,
	    nics != 0 || net != CT_NET_BRIDGE ? " -n " : "",
	    nics != 0 || net != CT_NET_BRIDGE ? net_word(net, br, nb) : "",
	    lan != NULL ? " -a '" : "", lan != NULL ? lw : "",
	    lan != NULL ? "'" : "");
	if (yaml_new(&m, name, size, net, br, nb, lan, &t, &ns, &nat) != 0 ||
	    (start = range_new()) == 0)
		goto out;
	/* Its resolver: lan0's, else VMNAT_BR's gateway, else the host's. */
	if (lan != NULL && lan->dns != 0) {
		in.s_addr = htonl(lan->dns);
		dns = inet_ntop(AF_INET, &in, ldns, sizeof(ldns));
	} else if (nat)
		dns = ns.dns;
	if (copy_root(img, name, start, &rootfd) != 0 ||
	    copy_sum_ok(image, name) != 0 ||
	    seed_root(rootfd, name, w, pass, (uid_t)-1, (gid_t)-1) != 0 ||
	    resolv_put(rootfd, dns) != 0) {
		ct_unmake(name, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(name, 0, 0, start, pass, &m, head, 1) != 0)
		goto out;
	printf("%s: created, %s, %s, range %lu, net %s%s%s\n", name, image,
	    size, start, net_word(net, br, nb), nat ? ", " : "",
	    nat ? ns.addr : "");
	/* Its frames on VMNAT_BR pass once vmnat pins it. */
	if (nat)
		(void)vm_nat_hup();
	rc = 0;
out:
	vm_map_free(&m);
	vm_text_free(&t);
	return (rc);
}

/*
 * Whom it lets in first (vm_who_read): no key, nothing made.  -p's
 * password asked next, never under the lock; a new one without.
 */
/*
 * The VMs' lock too, with a NIC on a bridge: their MACs and VMNAT_BR's
 * addresses one pool with the containers' (vm_text_load).  Taken first,
 * the ct lock after it: no wait on it with the ct lock held.  -1 said;
 * or the VMs' lock's fd, -2 when none taken.
 */
static int
pool_lock(enum ct_net net)
{
	return (net == CT_NET_BRIDGE ? vm_lock() : -2);
}

int
ct_create(const char *name, const char *image, const char *size,
    enum ct_net net, int nics, const struct ct_lan *lan, int ask)
{
	struct vm_who	 w;
	char		 made[VM_PASS_LEN + 1], *pass = NULL;
	int		 lk, vk, rc = 1;

	made[0] = '\0';
	if (vm_who_read(&w) != 0)
		rc = 1;
	else if (ask && ((pass = ask_secret("password")) == NULL ||
	    pass[0] == '\0' || strlen(pass) > VM_PASS_MAX))
		warnx("%s: no password", name);
	else if ((ask || vm_pass_new(made) == 0) &&
	    (vk = pool_lock(net)) != -1) {
		if ((lk = vm_dir_lock(CT_DIR, "ct")) >= 0) {
			rc = create_locked(name, image, size, net, nics, lan,
			    ask ? pass : made, &w);
			(void)close(lk);
		}
		if (vk >= 0)
			(void)close(vk);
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
	ct_root_path(p, sizeof(p), name);
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid == 0 ||
	    sb.st_uid != sb.st_gid || ct_range(sb.st_uid, sb.st_gid) != 0) {
		warnx("%s: no container's root", name);
		return (-1);
	}
	*start = sb.st_uid;
	return (0);
}

/*
 * src's NICs (m, its YAML) dst's own: each bridge of its net a new MAC,
 * VMNAT_BR's a new address (nics_new); *nb their count.  One on lan0
 * refused: its address is src's.  0, or -1 said.
 */
static int
nics_renew(struct vm_map *m, const char *dst, struct vm_text *t,
    struct vm_nat_seed *ns, int *nat, int *nb)
{
	const struct vm_opt	*o, *lo;
	const char		*br[CT_NICS_MAX];
	struct ct_lan		 lan;
	size_t			 i;

	*nat = *nb = 0;
	memset(&lan, 0, sizeof(lan));
	if ((o = vm_map_get(m, "net")) == NULL)
		return (0);
	for (i = 0; i < o->n && o->v[i] != NULL; i++) {
		if (*nb == CT_NICS_MAX)
			return (-1);
		if (strcmp(o->v[i], VMNAT_BR) == 0) {
			br[(*nb)++] = VMNAT_BR;
			continue;
		}
		if (strcmp(o->v[i], "lan0") != 0)
			continue;
		/*
		 * lan0's static address is src's: no two boxes of the LAN on
		 * one.  dhcp's: a new MAC, its own lease.
		 */
		if ((lo = vm_map_get(m, "lan0")) == NULL || lo->n == 0 ||
		    lo->v[0] == NULL || ct_lan_parse(lo->v[0], &lan) != NULL ||
		    !lan.dhcp) {
			warnx("%s: on lan0, its address src's: a clone takes "
			    "none", dst);
			return (-1);
		}
		br[(*nb)++] = "lan0";
	}
	if (*nb == 0)
		return (0);
	if (vm_text_load(t) != 0)
		return (-1);
	return (nics_new(m, dst, br, *nb, lan.dhcp ? &lan : NULL, t, ns,
	    nat));
}

static int
clone_locked(const char *src, const char *dst, const char *pass,
    const struct vm_who *w)
{
	struct vm_map		 m = { NULL, 0 };
	struct vm_text		 t = { NULL, 0, NULL, 0 };
	struct vm_nat_seed	 ns;
	unsigned long		 from, start;
	char			 sp[PATH_MAX], head[CT_HEAD_MAX], why[512], *b;
	size_t			 n;
	int			 rootfd = -1, nat, nb, rc = 1;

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
	/* src's forwards are src's: a host port forwards to one guest. */
	vm_map_del(&m, VM_FWD_KEY);
	(void)snprintf(head, sizeof(head), "# swmtool ct clone %s %s\n", src,
	    dst);
	if (nics_renew(&m, dst, &t, &ns, &nat, &nb) != 0 ||
	    (nb > 0 && yaml_check(&m, dst) != 0) || (start = range_new()) == 0)
		goto out;
	ct_root_path(sp, sizeof(sp), src);
	/* src's ids still: its seed's files theirs, the shift moves them. */
	if (copy_root(sp, dst, start, &rootfd) != 0 ||
	    seed_root(rootfd, dst, w, pass, (uid_t)from, (gid_t)from) != 0) {
		ct_unmake(dst, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(dst, from, from, start, pass, &m, head,
	    ct_hostnics_is(src)) != 0)
		goto out;
	printf("%s: cloned, %s, range %lu%s%s\n", dst, src, start,
	    nat ? ", " : "", nat ? ns.addr : "");
	if (nat)
		(void)vm_nat_hup();
	rc = 0;
out:
	vm_map_free(&m);
	vm_text_free(&t);
	return (rc);
}

int
ct_clone(const char *src, const char *dst)
{
	struct vm_who	w;
	char		made[VM_PASS_LEN + 1];
	int		lk, vk, rc = 1;

	/* Its NICs, if it has any, from the VMs' pool too: pool_lock's. */
	if (vm_who_read(&w) == 0 && vm_pass_new(made) == 0 &&
	    (vk = pool_lock(CT_NET_BRIDGE)) >= 0) {
		if ((lk = vm_dir_lock(CT_DIR, "ct")) >= 0) {
			rc = clone_locked(src, dst, made, &w);
			(void)close(lk);
		}
		(void)close(vk);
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
	/*
	 * What its runs left: its cgroups, its pid and console's dir.  A
	 * cgroup that holds a process still (a run not ended): its root and
	 * range stay, or a new container's range would be that process's.
	 */
	if (ct_cg_clean(name) != 0) {
		warnx("%s: its cgroup holds a process; root and range kept",
		    name);
		return (1);
	}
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
	int	lk, rc, had;

	if ((lk = vm_dir_lock(CT_DIR, "ct")) < 0)
		return (1);
	had = vm_fwd_had(&ct_kind, name);
	rc = rm_locked(name, keep);
	(void)close(lk);
	/* Its forwards' rules go with it. */
	if (rc == 0 && had)
		vm_fwd_tell();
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
	char		sum[PATH_MAX];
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
	/*
	 * Its setuid files root's now: dir root's alone.  Its sum of the
	 * tree as root has it, written beside it before it is there.
	 */
	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchmod(dfd, 0700) != 0) {
		warn("%s", dir);
		if (dfd >= 0)
			(void)close(dfd);
		return (-1);
	}
	if (ct_sum_seal(dfd, name, wfd, "root", 1) != 0) {
		warn("%s/%s" CT_SUM CT_SUM_NEW, dir, name);
		(void)close(dfd);
		return (-1);
	}
	(void)snprintf(sum, sizeof(sum), "%s" CT_SUM CT_SUM_NEW, name);
	if (renameat(wfd, "root", dfd, name) != 0) {
		warn("%s/%s", dir, name);
		(void)unlinkat(dfd, sum, 0);
		(void)close(dfd);
		return (-1);
	}
	if (ct_sum_place(dfd, name) != 0) {
		warn("%s/%s", dir, sum);
		(void)close(dfd);
		return (-1);
	}
	(void)close(dfd);
	return (0);
}

int
ct_image_check(const char *image)
{
	char	p[PATH_MAX];
	int	dfd, r;

	(void)snprintf(p, sizeof(p), CT_IMAGES "/%s", image);
	if (!vm_there(p)) {
		warnx("%s: no image", image);
		return (1);
	}
	if ((dfd = open(CT_IMAGES, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn(CT_IMAGES);
		return (1);
	}
	r = ct_sum_check(dfd, image, dfd, image);
	(void)close(dfd);
	if (r < 0) {
		warn("%s", p);
		return (1);
	}
	printf("%s: %s\n", image, r == CT_SUM_OK ? "ok" : r == CT_SUM_BAD ?
	    "bad: its tree is not its sum's" : "no sum: built before sums");
	return (r == CT_SUM_OK ? 0 : 1);
}

/* An image's name, a directory's in CT_IMAGES. */
static int
is_image(const struct dirent *d)
{
	return (d->d_type == DT_DIR && vm_image_name_ok(d->d_name));
}

/*
 * ct image list's sum column: yes (there), - (none), ? (unread).  There
 * only: ct image check reads the tree.
 */
static const char *
image_sum_word(const char *image)
{
	char	hex[SHA256_HEX];
	int	dfd, r;

	if ((dfd = open(CT_IMAGES, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return ("?");
	r = ct_sum_read(dfd, image, hex);
	(void)close(dfd);
	return (r == 0 ? "yes" : r == 1 ? "-" : "?");
}

int
ct_image_list(void)
{
	return (vm_image_print(CT_IMAGES, is_image, 0, image_sum_word));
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
		(void)snprintf(p, sizeof(p), CT_IMAGES "/%s" CT_SUM, image);
		(void)unlink(p);
		printf("%s: removed\n", image);
	}
	(void)close(lk);
	return (rc);
}
