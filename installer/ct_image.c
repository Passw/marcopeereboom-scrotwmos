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
#include "lib/libcompat/closefrom.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_dhcp.h"

#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/wait.h>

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
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE	(1 << 0)	/* linux/fs.h's */
#endif
#define CT_NEW		".new."		/* CT_DIR/.new.<name>/: a cut create */

static const char *const	ct_subid[2] = { "/etc/subuid", "/etc/subgid" };
static const char *const	ct_ext[] = { ".yaml", "", ".pass", NULL };

/* A container's file: CT_DIR/<name><ext>. */
static void
p_ct(char *b, size_t n, const char *name, const char *ext)
{
	(void)snprintf(b, n, "%s/%s%s", ct_at.dir, name, ext);
}

/*
 * Its create's or clone's own directory, CT_DIR/.new.<name>: root's; a
 * user's, in their roots/, root's too, never in their ct/.
 */
static void
p_new(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, "%s/" CT_NEW "%s", ct_at.user == NULL ?
	    ct_at.dir : ct_at.roots, name);
}

/*
 * name's disk limit, its wrapper's CT_DISK (in ct_at.roots, CT_DIR for
 * root's): its bytes, 0 with none (a root made before quotas), or -1
 * said.
 */
static int64_t
disk_of(const char *name)
{
	char	p[PATH_MAX];
	int64_t	b;
	int	wfd, r;

	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if ((wfd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", p);
		return (-1);
	}
	r = ct_disk_get(wfd, &b);
	(void)close(wfd);
	if (r < 0) {
		warnx("%s/" CT_DISK ": not root's, or not size", p);
		return (-1);
	}
	return (r == 1 ? 0 : b);
}

/* start's root's project's limits gone, said: its rm, its failed create. */
static void
disk_clear(unsigned long start)
{
	int	fd;

	if ((fd = open(ct_at.roots, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return;
	(void)ct_disk_clear(fd, ct_at.roots, ct_prj_of(start));
	(void)close(fd);
}

int
ct_disk_again(const char *name, unsigned long start)
{
	char	p[PATH_MAX];
	int64_t	b;
	int	fd, rc;

	if ((b = disk_of(name)) <= 0)
		return (b < 0 ? -1 : 0);
	ct_root_path(p, sizeof(p), name);
	if ((fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", p);
		return (-1);
	}
	rc = ct_disk_lay(fd, p, ct_prj_of(start), b, 1);
	(void)close(fd);
	return (rc);
}

/*
 * The size's disk limit, m's CT_DISK, into *disk unless -d gave one
 * (*disk not 0); the key then gone from m: the limit is the wrapper's,
 * root's, never a YAML's.  0, or -1 said.
 */
static int
disk_take(struct vm_map *m, const char *size, int64_t *disk)
{
	struct vm_opt	*o;
	int64_t		 b;

	if ((o = vm_map_get(m, CT_DISK)) == NULL)
		return (0);
	if (o->n != 1 || o->v[0] == NULL || ct_size(o->v[0], &b) != 0) {
		warnx("%s: " CT_DISK ": size: digits, then K, M, G or T",
		    size);
		return (-1);
	}
	if (*disk == 0)
		*disk = b;
	vm_map_del(m, CT_DISK);
	return (0);
}

/*
 * name taken: its YAML, root, password, or a cut create's or move's.  1
 * said; 0.
 */
static int
ct_taken(const char *name)
{
	char	p[PATH_MAX];

	if (vm_name_taken(ct_at.dir, name, ct_ext))
		return (1);
	p_new(p, sizeof(p), name);
	if (vm_there(p)) {
		warnx("%s: cut create's or clone's, %s: swmtool ct rm %s",
		    name, p, name);
		return (1);
	}
	(void)snprintf(p, sizeof(p), "%s/.wrap.%s", ct_at.dir, name);
	if (vm_there(p)) {
		warnx("%s: cut move's, %s: swmtool ct rm %s", name, p, name);
		return (1);
	}
	return (0);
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
 * Both subordinate id files, as one change: each locked as shadow locks
 * it (subid_begin), read (VM_SUBID_MAX at most) into old, edited by the
 * caller into out, then both written or neither: a second write that
 * fails puts the first back; /etc synced (subid_end).
 */
struct subid_io {
	char	*old[2];
	size_t	 olen[2];
	char	*out[2];
	size_t	 len[2];
	int	 locked;
};

static int
subid_begin(struct subid_io *io)
{
	int	i, r;

	memset(io, 0, sizeof(*io));
	for (; io->locked < 2; io->locked++)
		if (ct_subid_lock(ct_subid[io->locked]) != 0)
			return (-1);
	/* Past VM_SUBID_MAX read still: the coalesce may bring it back. */
	for (i = 0; i < 2; i++) {
		if ((r = vm_file_read(ct_subid[i], CT_SUBID_READ, &io->old[i],
		    &io->olen[i])) < 0)
			return (-1);
		if (r == 1 && (io->old[i] = strdup("")) == NULL) {
			warn("strdup");
			return (-1);
		}
	}
	return (0);
}

/*
 * io's out written (commit), its CT_SPENT lines coalesced first and none
 * past VM_SUBID_MAX, which every reader reads; its locks let go, its
 * words freed.  0, -1 said.
 */
static int
subid_end(struct subid_io *io, int commit)
{
	char	*m;
	size_t	 ml;
	int	 i, efd, rc = -1;

	for (i = 0; commit && i < 2; i++) {
		if (ct_subid_coalesce(io->out[i], io->len[i], &m, &ml) != 0) {
			warn("%s", ct_subid[i]);
			commit = 0;
			break;
		}
		free(io->out[i]);
		io->out[i] = m;
		io->len[i] = ml;
		if (ml > VM_SUBID_MAX) {
			warnx("%s: past %d bytes: not written", ct_subid[i],
			    VM_SUBID_MAX);
			commit = 0;
		}
	}
	if (!commit)
		;
	else if (subid_write(ct_subid[0], io->out[0], io->len[0]) != 0)
		;
	else if (subid_write(ct_subid[1], io->out[1], io->len[1]) != 0)
		(void)subid_write(ct_subid[0], io->old[0], io->olen[0]);
	else {
		if ((efd = open("/etc", O_RDONLY | O_DIRECTORY |
		    O_CLOEXEC)) >= 0) {
			(void)fsync(efd);
			(void)close(efd);
		}
		rc = 0;
	}
	while (io->locked-- > 0)
		ct_subid_unlock(ct_subid[io->locked]);
	for (i = 0; i < 2; i++) {
		free(io->old[i]);
		free(io->out[i]);
	}
	return (rc);
}

/*
 * io's old with owner's line at start added (add) or taken out, into
 * io's out; with to not NULL, owner's taken out and to's added: the
 * range moved from one name to another, in a file that had it.  0, or
 * -1 said.
 */
static int
subid_edit(struct subid_io *io, const char *owner, const char *to,
    unsigned long start, int add)
{
	char	*mid;
	size_t	 mlen;
	int	 i, had;

	for (i = 0; i < 2; i++) {
		if ((had = ct_subid_edit(io->old[i], io->olen[i], owner, start,
		    to != NULL ? 0 : add, &io->out[i], &io->len[i])) < 0) {
			warn("%s", ct_subid[i]);
			return (-1);
		}
		if (to == NULL || !had)
			continue;
		mid = io->out[i];
		mlen = io->len[i];
		io->out[i] = NULL;
		if (ct_subid_edit(mid, mlen, to, start, 1, &io->out[i],
		    &io->len[i]) < 0) {
			warn("%s", ct_subid[i]);
			free(mid);
			return (-1);
		}
		free(mid);
	}
	return (0);
}

/* owner's line at start added (add) or taken out of both.  0, -1 said. */
static int
subid_put(const char *owner, unsigned long start, int add)
{
	struct subid_io	io;

	if (subid_begin(&io) != 0 || subid_edit(&io, owner, NULL, start,
	    add) != 0) {
		(void)subid_end(&io, 0);
		return (-1);
	}
	return (subid_end(&io, 1));
}

/*
 * Found and added in one change under both locks: no other create,
 * useradd or usermod between the scan and the add.  A CT_RETIRED one (a
 * user's, till its root is in place) is no one's to map, so not checked.
 */
unsigned long
ct_range_new(const char *owner)
{
	struct subid_io	io;
	char		why[256];
	unsigned long	next = 0, was;
	int		i;

	if (subid_begin(&io) != 0) {
		(void)subid_end(&io, 0);
		return (0);
	}
	/*
	 * Each file's lowest free start from the other's up, till neither
	 * moves it: one free in both, though a crash between the two
	 * renames left the files apart.
	 */
	do {
		was = next;
		for (i = 0; i < 2; i++)
			if (ct_range_scan(io.old[i], io.olen[i], owner, 0,
			    &next, why, sizeof(why)) != 0) {
				warnx("%s: %s", ct_subid[i], why);
				(void)subid_end(&io, 0);
				return (0);
			}
	} while (next != was);
	if (subid_edit(&io, owner, NULL, next, 1) != 0) {
		(void)subid_end(&io, 0);
		return (0);
	}
	if (subid_end(&io, 1) != 0)
		return (0);
	if (strcmp(owner, CT_RETIRED) != 0 &&
	    ct_range(owner, (uid_t)next, (gid_t)next) != 0) {
		(void)subid_put(owner, next, 0);
		return (0);
	}
	return (next);
}

/* from's line at start made to's in both files at once.  0, or -1 said. */
static int
subid_move(const char *from, const char *to, unsigned long start)
{
	struct subid_io	io;

	if (subid_begin(&io) != 0 || subid_edit(&io, from, to, start,
	    1) != 0) {
		(void)subid_end(&io, 0);
		return (-1);
	}
	return (subid_end(&io, 1));
}

/*
 * A user's new range, CT_RETIRED's, made ct_at.owner's, then checked
 * (ct_range); refused, it goes back to CT_RETIRED.  0, or -1 said.
 */
static int
subid_claim(unsigned long start)
{
	if (subid_move(CT_RETIRED, ct_at.owner, start) != 0)
		return (-1);
	if (ct_range(ct_at.owner, (uid_t)start, (gid_t)start) == 0)
		return (0);
	(void)subid_move(ct_at.owner, CT_RETIRED, start);
	return (-1);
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
	if (vm_seed_put(d, name, w, 0, pass, NULL, 0, 0400, uid, gid) == 0) {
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

/* ns's n addresses as create says them, ", a/nn" each, into b. */
static void
seed_addrs(const struct vm_nat_seed *ns, int n, char *b, size_t len)
{
	int	i;

	b[0] = '\0';
	for (i = 0; i < n; i++)
		(void)snprintf(b + strlen(b), len - strlen(b), ", %s",
		    ns[i].addr);
}

/*
 * m's NICs, its net's bridges (net's words, in order): a MAC each from
 * t's pool (name's, vm_mac_new); on lan0, lan's words (ct_lan_str's);
 * on a bridge of vm_brs, a free address there, its words into ns[*nat]
 * (the address; the first full or guest one's gateway its resolver too,
 * vm_nat_seed's), *nat counting.  Any net, mac, lan0 and bridge address
 * it had replaced.  0, or -1 said.
 */
static int
nics_new(struct vm_map *m, const char *name, const char *const br[],
    int nb, const struct ct_lan *lan, struct vm_text *t,
    struct vm_nat_seed ns[VM_BRS], int *nat)
{
	const struct net_nat_br	*b;
	struct in_addr		 in;
	char			 mac[VM_MAC_STR], addr[INET_ADDRSTRLEN];
	char			 lw[CT_LAN_STR];
	int			 i, route = 1;

	if (lan != NULL)
		ct_lan_str(lan, lw, sizeof(lw));

	*nat = 0;
	vm_map_del(m, "net");
	vm_map_del(m, "mac");
	vm_map_del(m, "lan0");
	vm_br_keys_del(m);
	for (i = 0; i < nb; i++) {
		if (vm_mac_new(t, name, mac) != 0)
			return (-1);
		if (vm_map_add(m, "net", br[i]) != 0 ||
		    vm_map_add(m, "mac", mac) != 0 || (strcmp(br[i], "lan0") ==
		    0 && vm_map_add(m, "lan0", lw) != 0)) {
			warn("%s", name);
			return (-1);
		}
		if ((b = vm_br_named(br[i])) == NULL)
			continue;
		if (vm_br_take(m, b, t, addr, sizeof(addr)) != 0)
			return (-1);
		if (inet_pton(AF_INET, addr, &in) != 1) {
			warnx("%s: %s", b->name, addr);
			return (-1);
		}
		memset(&ns[*nat], 0, sizeof(ns[*nat]));
		vm_nat_seed_set(&ns[(*nat)++], b, mac, ntohl(in.s_addr),
		    vm_br_route(b, &route));
	}
	return (0);
}

/*
 * The YAML of a new container into m: its size's keys (the user's size
 * file before the shipped one), its net: none, host, or its NICs on the
 * bridges br (nb, nics_new's, lan0's words lan); with no pool t, a
 * user's, the bridges alone, lan0: dhcp with lan (vmnat names the MACs,
 * the addresses).  Its disk limit into *disk, -d's or the size's
 * (disk_take).  Checked as start reads it.  0, or -1 said.
 */
static int
yaml_new(struct vm_map *m, const char *name, const char *size,
    enum ct_net net, const char *const br[], int nb,
    const struct ct_lan *lan, struct vm_text *t,
    struct vm_nat_seed ns[VM_BRS], int *nat, int64_t *disk)
{
	int	i;

	*nat = 0;
	if (vm_size_merge(m, size, CT_RECIPES_ETC, CT_RECIPES) != 0 ||
	    disk_take(m, size, disk) != 0)
		return (-1);
	/* A size's forwards are no new container's: ct port gives its own. */
	vm_map_del(m, VM_FWD_KEY);
	if (net == CT_NET_BRIDGE && t == NULL) {
		/* A user's: its bridges asked, vmnat names the rest. */
		vm_map_del(m, "net");
		vm_map_del(m, "mac");
		vm_map_del(m, "lan0");
		vm_br_keys_del(m);
		for (i = 0; i < nb; i++) {
			if (vm_map_add(m, "net", br[i]) != 0) {
				warn("%s", name);
				return (-1);
			}
			vm_map_get(m, "net")->list = 1;
		}
		if (lan != NULL && vm_map_add(m, "lan0", "dhcp") != 0) {
			warn("%s", name);
			return (-1);
		}
	} else if (net == CT_NET_BRIDGE) {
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
	/* Its format, this tool's. */
	if (vm_version_set(m, CT_VERSION) != 0) {
		warn("%s", name);
		return (-1);
	}
	return (yaml_check(m, name));
}

/*
 * name's own directory, .new.<name> (p_new), made new: root's, 0700,
 * start in its range file, root's, so a cut create's or clone's rm
 * takes the range (new_reclaim); start's project id, PROJINHERIT, and
 * its limit, disk, so what is copied in is the root's project's, and
 * one past the limit fails (doc/design-byol-containers.md, "Disk").
 * Its fd, or -1 said.
 */
static int
new_make(const char *name, unsigned long start, int64_t disk)
{
	char	priv[SV_PATH], r[24];
	int	pfd;

	p_new(priv, sizeof(priv), name);
	if (mkdir(priv, 0700) != 0 || (pfd = open(priv, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", priv);
		return (-1);
	}
	(void)snprintf(r, sizeof(r), "%lu\n", start);
	if (fill_file_at(pfd, "range", r, strlen(r), 0600) != 0 ||
	    ct_disk_lay(pfd, priv, ct_prj_of(start), disk, 1) != 0) {
		(void)close(pfd);
		return (-1);
	}
	return (pfd);
}

/*
 * from (a directory) copied whole, cp -a, reflinked where it can be, no
 * link followed, as root in name's own directory (new_make).  root's fd
 * into *rootfd.  0, or -1 said.
 */
static int
copy_root(const char *from, const char *name, unsigned long start,
    int64_t disk, int *rootfd)
{
	char		 priv[SV_PATH], src[PATH_MAX], dst[PATH_MAX];
	const char	*av[] = { "cp", "-a", "--reflink=auto", src, dst, NULL };
	int		 pfd;

	if ((pfd = new_make(name, start, disk)) < 0)
		return (-1);
	(void)close(pfd);
	p_new(priv, sizeof(priv), name);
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

/* from's range start spent: CT_SPENT's, never given again. */
static int
subid_retire(const char *from, unsigned long start)
{
	struct subid_io	io;

	if (subid_begin(&io) != 0 || subid_edit(&io, from, CT_SPENT,
	    start, 1) != 0) {
		(void)subid_end(&io, 0);
		return (-1);
	}
	return (subid_end(&io, 1));
}

/*
 * A user's failed create's or clone's range: its limit gone, the range
 * spent, never given: merged with the spent one next to it, so failures
 * leave the files no longer.  *start 0.
 */
static void
range_left(unsigned long *start)
{
	disk_clear(*start);
	(void)subid_retire(CT_RETIRED, *start);
	*start = 0;
}

/*
 * s the start of one of owner's lines in either subordinate id file (a
 * crash between their renames leaves them apart): 1, 0, or -1.
 */
static int
range_owns(const char *owner, unsigned long s)
{
	unsigned long	 start[4096];
	char		*b;
	size_t		 n;
	int		 f, i, k;

	for (f = 0; f < 2; f++) {
		if (vm_file_read(ct_subid[f], VM_SUBID_MAX, &b, &n) != 0)
			return (-1);
		k = ct_subid_starts(b, n, owner, start,
		    (int)(sizeof(start) / sizeof(start[0])));
		free(b);
		if (k < 0)
			return (-1);
		for (i = 0; i < k; i++)
			if (s == start[i])
				return (1);
	}
	return (0);
}

/*
 * The start in priv's range file, root's (a user's clone's child writes
 * priv while it copies, never a file of root's), or 0.
 */
static unsigned long
new_range(const char *priv)
{
	struct stat	 sb;
	unsigned long	 start = 0;
	char		 p[PATH_MAX], *b, *e;
	size_t		 n;
	int		 fd;

	(void)snprintf(p, sizeof(p), "%s/range", priv);
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (0);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_uid != 0) {
		(void)close(fd);
		return (0);
	}
	if (vm_fd_read(fd, p, 32, &b, &n) != 0)
		return (0);
	errno = 0;
	start = strtoul(b, &e, 10);
	if (errno != 0 || e == b || *e != '\n')
		start = 0;
	free(b);
	return (start);
}

/*
 * A cut create's or clone's own directory, .new.<name> (p_new): gone.
 * The range its range file names is the wrapper's when one at name has
 * it as its group, rm's to free once that root is gone; else freed, a
 * user's spent (range_left: a user who mapped it holds the map by a
 * namespace fd).  1 when there was one, 0 not, -1 said.
 */
static int
new_reclaim(const char *name)
{
	struct stat	 sb;
	char		 priv[SV_PATH], p[PATH_MAX];
	const char	*how = "";
	unsigned long	 start;

	p_new(priv, sizeof(priv), name);
	if (!vm_there(priv))
		return (0);
	start = new_range(priv);
	if (remove_beneath(AT_FDCWD, priv) != 0) {
		warn("%s", priv);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if (lstat(p, &sb) == 0 && S_ISDIR(sb.st_mode) && sb.st_gid == start)
		start = 0;
	/*
	 * A user's: one still laid (CT_RETIRED's) alone, never another
	 * range a word in the file names: the clone's child wrote there.
	 */
	if (start != 0 && ct_at.user != NULL &&
	    range_owns(CT_RETIRED, start) != 1)
		start = 0;
	if (start != 0 && ct_at.user != NULL) {
		range_left(&start);
		how = ", range spent";
	} else if (start != 0) {
		disk_clear(start);
		if (subid_put(ct_at.owner, start, 0) != 0)
			return (-1);
		how = ", range freed";
	}
	printf("%s: cut create's files removed%s\n", name, how);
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

	(void)snprintf(p, sizeof(p), "%s/%s/" CT_HOSTNICS, ct_at.dir, name);
	return (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == 0);
}

/*
 * A new container's range (ct_range_new) and its run's own ids
 * (vm_ids_new, CT_IDS), both or neither: the range's start, or 0 said.
 */
static unsigned long
range_ids_new(const char *name)
{
	unsigned long	start;
	uid_t		uid;
	gid_t		gid;

	if (vm_ids_new(CT_IDS, name, &uid, &gid) != 0)
		return (0);
	if ((start = ct_range_new(ct_at.owner)) == 0)
		(void)vm_ids_spend(CT_IDS, name);
	return (start);
}

/* range_ids_new undone: the range's limit and lines gone, its ids spent. */
static void
range_ids_free(const char *name, unsigned long start)
{
	disk_clear(start);
	(void)subid_put(ct_at.owner, start, 0);
	(void)vm_ids_spend(CT_IDS, name);
}

/*
 * create's and clone's tail: the copy's ids moved from [uf, gf) up to
 * the range at start, its root renamed to CT_DIR/<name>, its disk limit
 * (CT_DISK, none with disk 0), password and YAML (m, head first) laid.
 * On a failure all of it gone, the range freed, the run's ids spent
 * (range_ids_free).  0, or -1 said.
 */
static int
ct_place(const char *name, unsigned long uf, unsigned long gf,
    unsigned long start, int64_t disk, const char *pass,
    const struct vm_map *m, const char *head, int hostnics)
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
		warn("%s: ids to %lu", name, start);
	else if ((wfd = wrap_make(wrap, (gid_t)start)) < 0)
		;
	else if (renameat(pfd, "root", wfd, CT_ROOT) != 0)
		warn("%s/" CT_ROOT, wrap);
	else if (hostnics && ct_hostnics_mark(wfd, wrap) != 0)
		;
	else if (disk > 0 && ct_disk_put(wfd, disk) != 0)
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
	range_ids_free(name, start);
	return (-1);
}

/*
 * name's range at s, a CT_USER line from before CT_OWNER (a run from
 * before, as the ct user, could newuidmap it), made CT_OWNER's.  0 (none
 * to move too), or -1 said.
 */
static int
range_own(const char *name, unsigned long s)
{
	int	k;

	if ((k = range_owns(CT_USER, s)) <= 0)
		return (k);
	if (subid_move(CT_USER, CT_OWNER, s) != 0)
		return (-1);
	printf("%s: range %lu no account's\n", name, s);
	return (0);
}

int
ct_wrap(const char *name)
{
	struct stat	sb;
	char		p[PATH_MAX], t[PATH_MAX], tr[PATH_MAX];
	uid_t		s;
	int		lk, wfd = -1, rc = -1;

	/* A user's wrapper is the place helper's, laid at create. */
	if (ct_at.user != NULL)
		return (0);
	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (-1);
	p_ct(p, sizeof(p), name, "");
	(void)snprintf(t, sizeof(t), "%s/.wrap.%s", ct_at.dir, name);
	(void)snprintf(tr, sizeof(tr), "%s/.wrap.%s/" CT_ROOT, ct_at.dir, name);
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
			printf("%s: cut move's wrapper at name\n", name);
		} else if (vm_there(tr) || rmdir(t) != 0) {
			warnx("%s: %s and %s both: one by hand", name, t, p);
			goto out;
		}
	}
	/* None, or a wrapper already (root's): its range's line alone. */
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid == 0) {
		rc = ct_range_of(name, &s) == 0 ? range_own(name, s) : 0;
		goto out;
	}
	/* Its group the range's, or the wrapper would bar it. */
	if (sb.st_uid != sb.st_gid || range_own(name, sb.st_uid) != 0 ||
	    ct_range(ct_at.owner, sb.st_uid, sb.st_gid) != 0) {
		warnx("%s: not container's root: directory range owns",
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
	printf("%s: root moved into wrapper, %o\n", name,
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
 * that address alone, lan0's own (its lan0 key's dns) or a vmfull0 or
 * vmguest0 guest's (its gateway: vmnat sends its 53 on to the host's resolver);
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

/*
 * The root at rootfd's console getty on, CT_SVDIR's CT_CONSOLE_SV link,
 * the root's owner's, when its image ships the service and CT_SVDIR:
 * one built before ct image build laid the link has none.  0, or -1
 * said.
 */
static int
console_on(int rootfd)
{
	struct stat	sb;
	int		d, rc = 0;

	if ((d = openat_beneath(rootfd, "etc/sv/" CT_CONSOLE_SV, O_RDONLY |
	    O_DIRECTORY, 0, 0)) < 0)
		return (0);
	(void)close(d);
	if (fstat(rootfd, &sb) != 0 || (d = openat_beneath(rootfd,
	    CT_SVDIR + 1, O_RDONLY | O_DIRECTORY, 0, 0)) < 0) {
		/* No runsvdir of its own: nothing would run the getty. */
		if (errno == ENOENT)
			return (0);
		warn(CT_SVDIR);
		return (-1);
	}
	/* One there: the image's own, laid at its build. */
	if (symlinkat("/etc/sv/" CT_CONSOLE_SV, d, CT_CONSOLE_SV) == 0)
		rc = fchownat(d, CT_CONSOLE_SV, sb.st_uid, sb.st_gid,
		    AT_SYMLINK_NOFOLLOW);
	else if (errno != EEXIST)
		rc = -1;
	if (rc != 0)
		warn(CT_SVDIR "/" CT_CONSOLE_SV);
	(void)close(d);
	return (rc);
}

/* The copy at rootfd failed before ct_place: its directory, range, ids. */
static void
ct_unmake(const char *name, int rootfd, unsigned long start)
{
	char	priv[PATH_MAX];

	if (rootfd >= 0)
		(void)close(rootfd);
	p_new(priv, sizeof(priv), name);
	(void)remove_beneath(AT_FDCWD, priv);
	range_ids_free(name, start);
}

/*
 * net's bridges, *nics (VM_NIC_* bits) into br, lan0's first
 * (vm_nics_names); none given: lan0 when lan is (no lan0 on the box
 * refused, never net none), else vmfull0 (vm_brs[0]), else net none,
 * said, the bits so given into *nics.  lan0 with its words alone, they
 * with it alone: no container sets its own address.  Each given there.
 * Their count, or -1 said.
 */
#define CT_LAN_HOW	"lan0: its address, -a '<addr>/<bits> via " \
			"<gateway> [dns <addr>]'"
static int
bridges_of(enum ct_net *net, int *nics, const struct ct_lan *lan,
    const char *br[CT_NICS_MAX])
{
	int	nb, i;

	if (*net != CT_NET_BRIDGE) {
		if (lan != NULL)
			warnx("-a: lan0's, with -n lan0");
		return (lan != NULL ? -1 : 0);
	}
	if (*nics == 0) {
		if (lan != NULL)
			*nics = VM_NIC_LAN0;
		else if (vm_bridge_there(vm_brs[0].name, 0))
			*nics = VM_NIC_BR(0);
		else {
			printf("no lan0 address or %s: net none\n",
			    vm_brs[0].name);
			*net = CT_NET_NONE;
			return (0);
		}
	}
	if ((*nics & VM_NIC_LAN0) && lan == NULL) {
		warnx(CT_LAN_HOW);
		return (-1);
	}
	if (!(*nics & VM_NIC_LAN0) && lan != NULL) {
		warnx("-a: lan0's, with -n lan0");
		return (-1);
	}
	nb = vm_nics_names(*nics, br);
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
		warnx("%s: tree is not sum's: changed since it was "
		    "built; not used (ct image check %s)", image, image);
	else if (r == CT_SUM_NONE)
		warnx("%s: sum is gone", image);
	else
		warn("%s: sum", image);
	return (-1);
}

/*
 * The YAML's net, as create says it, into b (n bytes): none, host, or
 * its bridges, nics, a comma list (vm_nics_str).
 */
static const char *
net_word(enum ct_net net, int nics, char *b, size_t n)
{
	if (net != CT_NET_BRIDGE)
		return (net == CT_NET_HOST ? "host" : "none");
	vm_nics_str(nics, b, n);
	return (b);
}

static int
create_locked(const char *name, const char *image, const char *size,
    enum ct_net net, int nics, const struct ct_lan *lan, int64_t disk,
    const char *pass, const struct vm_who *w)
{
	struct vm_map		 m = { NULL, 0 };
	struct vm_text		 t = { NULL, 0, NULL, 0, 0 };
	struct vm_nat_seed	 ns[VM_BRS];
	struct in_addr		 in;
	struct stat		 sb;
	unsigned long		 start;
	const char		*br[CT_NICS_MAX];
	const char		*dns = NULL;
	char			 img[PATH_MAX], head[CT_HEAD_MAX];
	char			 ldns[INET_ADDRSTRLEN], lw[CT_LAN_STR];
	char			 nw[VM_NICS_STR];
	char			 addrs[VM_BRS * (INET_ADDRSTRLEN + 5)];
	int			 rootfd = -1, nb, nat, i, bits = nics, rc = 1;

	if (ct_taken(name))
		return (1);
	(void)snprintf(img, sizeof(img), CT_IMAGES "/%s", image);
	if (lstat(img, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
		warnx("%s: no image", image);
		return (1);
	}
	if ((nb = bridges_of(&net, &bits, lan, br)) < 0 ||
	    (nb > 0 && vm_text_load(&t) != 0))
		return (1);
	if (lan != NULL && lan_taken(&t, lan->addr))
		goto out;
	/* dhcp's engine runs as NET_DHCP_UID: no account's, no range's. */
	if (lan != NULL && lan->dhcp && vm_id_free(NET_DHCP_UID,
	    "DHCP engine") != 0)
		goto out;
	/* Only an image with its sum: create checks its copy against it. */
	if (image_has_sum(image) != 0)
		goto out;
	if (lan != NULL)
		ct_lan_str(lan, lw, sizeof(lw));
	(void)snprintf(head, sizeof(head),
	    "# swmtool ct create %s %s %s%s%s%s%s%s\n", name, image, size,
	    nics != 0 || net != CT_NET_BRIDGE ? " -n " : "",
	    nics != 0 || net != CT_NET_BRIDGE ? net_word(net, bits, nw,
	    sizeof(nw)) : "",
	    lan != NULL ? " -a '" : "", lan != NULL ? lw : "",
	    lan != NULL ? "'" : "");
	if (yaml_new(&m, name, size, net, br, nb, lan, &t, ns, &nat,
	    &disk) != 0 || (start = range_ids_new(name)) == 0)
		goto out;
	/*
	 * Its resolver: lan0's, else its first bridge's gateway that has
	 * one, else the host's.
	 */
	if (lan != NULL && lan->dns != 0) {
		in.s_addr = htonl(lan->dns);
		dns = inet_ntop(AF_INET, &in, ldns, sizeof(ldns));
	}
	for (i = 0; dns == NULL && i < nat; i++)
		if (ns[i].dns[0] != '\0')
			dns = ns[i].dns;
	seed_addrs(ns, nat, addrs, sizeof(addrs));
	if (copy_root(img, name, start, disk, &rootfd) != 0 ||
	    copy_sum_ok(image, name) != 0 ||
	    seed_root(rootfd, name, w, pass, (uid_t)-1, (gid_t)-1) != 0 ||
	    resolv_put(rootfd, dns) != 0 || console_on(rootfd) != 0) {
		ct_unmake(name, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(name, 0, 0, start, disk, pass, &m, head, 1) != 0)
		goto out;
	printf("%s: created, %s, %s, range %lu, net %s%s\n", name, image,
	    size, start, net_word(net, bits, nw, sizeof(nw)), addrs);
	ct_disk_say(ct_at.dir);
	/* Its frames on a bridge of vm_brs pass once vmnat pins it. */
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
 * The VMs' lock too, with a NIC on a bridge: their MACs and bridge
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
    enum ct_net net, int nics, const struct ct_lan *lan, int64_t disk,
    int ask)
{
	struct vm_who	 w;
	char		 made[VM_PASS_LEN + 1], *pass = NULL;
	int		 lk, vk, rc = 1;

	made[0] = '\0';
	if (vm_who_read(&w) != 0)
		rc = 1;
	else if (ask && ((pass = ask_secret("Password? (will not "
	    "echo)")) == NULL ||
	    pass[0] == '\0' || strlen(pass) > VM_PASS_MAX))
		warnx("%s: no password", name);
	else if ((ask || vm_pass_new(made) == 0) &&
	    (vk = pool_lock(net)) != -1) {
		if ((lk = vm_dir_lock(ct_at.dir, "ct")) >= 0) {
			rc = create_locked(name, image, size, net, nics, lan,
			    disk, ask ? pass : made, &w);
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

/* name's range's start (ct_range_of); down, and its root a root. */
static int
ct_down_root(const char *name, unsigned long *start)
{
	struct sv	s;
	uid_t		u;
	int		temp, up;

	/* Its runsv down, and nothing of a run left in its cgroups. */
	if ((up = sv_up(&ct_kind, name, &temp, &s)) == 0)
		up = ct_cg_up(name);
	if (up != 0) {
		warnx("%s: %s", name, up < 0 ? "state unknown" : "up");
		return (-1);
	}
	/* A user's: its wrapper's group, the root past it the range's. */
	if (ct_range_of(name, &u) != 0 ||
	    ct_range(ct_at.owner, u, (gid_t)u) != 0) {
		warnx("%s: no container's root", name);
		return (-1);
	}
	*start = u;
	return (0);
}

/*
 * src's NICs (m, its YAML) dst's own: each bridge of its net a new MAC,
 * each of vm_brs a new address (nics_new); *nb their count.  One on lan0
 * refused: its address is src's.  0, or -1 said.
 */
static int
nics_renew(struct vm_map *m, const char *dst, struct vm_text *t,
    struct vm_nat_seed ns[VM_BRS], int *nat, int *nb)
{
	const struct net_nat_br	*b;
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
		if ((b = vm_br_named(o->v[i])) != NULL) {
			br[(*nb)++] = b->name;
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
			warnx("%s: on lan0, address src's: clone takes "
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
	struct vm_text		 t = { NULL, 0, NULL, 0, 0 };
	struct vm_nat_seed	 ns[VM_BRS];
	int64_t			 disk;
	unsigned long		 from, start;
	char			 sp[PATH_MAX], head[CT_HEAD_MAX], why[512], *b;
	char			 addrs[VM_BRS * (INET_ADDRSTRLEN + 5)];
	size_t			 n;
	int			 rootfd = -1, nat, nb, rc = 1;

	p_ct(sp, sizeof(sp), src, ".yaml");
	if (!vm_there(sp)) {
		warnx("%s: no container", src);
		return (1);
	}
	if (ct_taken(dst) || ct_down_root(src, &from) != 0 ||
	    (disk = disk_of(src)) < 0 ||
	    vm_file_read(sp, VM_CONF_MAX, &b, &n) != 0)
		return (1);
	rc = vm_map_merge(&m, sp, b, n, CT_VERSION, why, sizeof(why));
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
	if (nics_renew(&m, dst, &t, ns, &nat, &nb) != 0 ||
	    (nb > 0 && yaml_check(&m, dst) != 0) ||
	    (start = range_ids_new(dst)) == 0)
		goto out;
	ct_root_path(sp, sizeof(sp), src);
	/* src's ids still: its seed's files theirs, the shift moves them. */
	if (copy_root(sp, dst, start, disk, &rootfd) != 0 ||
	    seed_root(rootfd, dst, w, pass, (uid_t)from, (gid_t)from) != 0) {
		ct_unmake(dst, rootfd, start);
		goto out;
	}
	(void)close(rootfd);
	if (ct_place(dst, from, from, start, disk, pass, &m, head,
	    ct_hostnics_is(src)) != 0)
		goto out;
	seed_addrs(ns, nat, addrs, sizeof(addrs));
	printf("%s: cloned, %s, range %lu%s\n", dst, src, start, addrs);
	ct_disk_say(ct_at.dir);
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
		if ((lk = vm_dir_lock(ct_at.dir, "ct")) >= 0) {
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
	char				p[PATH_MAX], r[PATH_MAX];
	size_t				i;
	int				cut, yaml, rc = 0;

	p_ct(p, sizeof(p), name, "");
	/* A create cut before its root's rename: its wrapper empty. */
	ct_root_path(r, sizeof(r), name);
	if (vm_there(p) && !vm_there(r) && rmdir(p) == 0)
		printf("%s: cut create's empty wrapper removed\n", name);
	/* Up, nothing taken: a cut create's leavings neither. */
	if (vm_there(p) && ct_down_root(name, &start) != 0)
		return (1);
	if ((cut = new_reclaim(name)) < 0)
		return (1);
	p_ct(p, sizeof(p), name, ".yaml");
	if (!(yaml = vm_there(p))) {
		/* rm -k's root alone: it and its range go now. */
		if (start == 0 && cut)
			return (vm_ids_spend(CT_IDS, name) != 0);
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
		warnx("%s: cgroup holds process; root and range kept",
		    name);
		return (1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.run, name);
	if (remove_beneath(AT_FDCWD, p) != 0) {
		warn("%s", p);
		rc = 1;
	}
	/* Its run's ids spent, rm -k's too: they own nothing it keeps. */
	if (vm_ids_spend(CT_IDS, name) != 0)
		rc = 1;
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
		} else {
			/* A limit left is the next create's to lay again. */
			disk_clear(start);
			if (subid_put(ct_at.owner, start, 0) != 0)
				rc = 1;
		}
	}
	if (rc == 0)
		printf("%s: removed%s\n", name, start != 0 ? ", range freed" :
		    "");
	return (rc);
}

int
ct_rm(const char *name, int keep)
{
	int	lk, rc, had;

	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (1);
	had = vm_nat_had(&ct_kind, name);
	rc = rm_locked(name, keep);
	(void)close(lk);
	/* Its forwards' rules and its pin go with it. */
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
		warnx("root: not build range's root directory");
		return (-1);
	}
	if (shift_beneath(wfd, "root", &r) != 0) {
		warn("root: ids to 0");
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
	    "bad: tree is not sum's" : "no sum: built before sums");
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

	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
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

int
ct_subid_retire_files(const char *owner)
{
	struct subid_io	io;
	int		i, r, n = 0;

	if (subid_begin(&io) != 0) {
		(void)subid_end(&io, 0);
		return (-1);
	}
	for (i = 0; i < 2; i++) {
		if ((r = ct_subid_retire(io.old[i], io.olen[i], owner,
		    &io.out[i], &io.len[i])) < 0) {
			warn("%s", ct_subid[i]);
			(void)subid_end(&io, 0);
			return (-1);
		}
		n += r;
	}
	return (subid_end(&io, 1) != 0 ? -1 : n);
}

/*
 * A user's roots/<name> whose range is not theirs: a create cut between
 * its rename and its claim (subid_claim), its range still CT_RETIRED's.
 * Its root removed, the range spent (range_left), so the name is free
 * again.  1 when there was one, 0 not, -1 said.
 */
static int
cut_reclaim(const char *name)
{
	struct stat	 sb;
	unsigned long	 start;
	char		 p[PATH_MAX];
	int		 r;

	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode))
		return (0);
	/* Its wrapper's group, the range it was laid for. */
	if ((r = range_owns(ct_at.owner, sb.st_gid)) != 0)
		return (r < 0 ? -1 : 0);
	if (remove_beneath(AT_FDCWD, p) != 0) {
		warn("%s", p);
		return (-1);
	}
	printf("%s: cut create's root removed, range %lu spent\n",
	    name, (unsigned long)sb.st_gid);
	start = sb.st_gid;
	range_left(&start);
	return (1);
}

/*
 * The place helper's user's roots/<name>: a directory of one of their
 * own ranges (range_owns), its cgroup holding no process.  Its range in
 * *start; 0, or -1 with why.
 */
static int
user_root_down(const char *name, unsigned long *start, char *why, size_t wn)
{
	struct stat	sb, rb;
	char		p[PATH_MAX];

	/* Its wrapper root's, CT_WRAP_MODE, the range's group; its root it. */
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid != 0 ||
	    (sb.st_mode & 07777) != CT_WRAP_MODE || sb.st_gid == 0 ||
	    range_owns(ct_at.owner, sb.st_gid) != 1) {
		(void)snprintf(why, wn, "%s: no container", name);
		return (-1);
	}
	ct_root_path(p, sizeof(p), name);
	if (lstat(p, &rb) != 0 || !S_ISDIR(rb.st_mode) ||
	    rb.st_uid != sb.st_gid || rb.st_gid != sb.st_gid) {
		(void)snprintf(why, wn, "%s: no container", name);
		return (-1);
	}
	if (ct_cg_up(name) != 0) {
		(void)snprintf(why, wn, "%s: up", name);
		return (-1);
	}
	*start = sb.st_gid;
	return (0);
}

/*
 * pfd's root, a new user's container's (its range start's), into a
 * wrapper beside it, root's, its group start's, CT_WRAP_MODE, its disk
 * limit's file in it (none with disk 0), renamed by directory fd to
 * roots/<name> (rfd), never over one there.  0, or -1 with errno.
 */
static int
user_wrap(int pfd, int rfd, const char *name, unsigned long start,
    int64_t disk)
{
	int	wfd, rc;

	if (mkdirat(pfd, "wrap", 0700) != 0 || (wfd = openat(pfd, "wrap",
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	rc = renameat(pfd, "root", wfd, CT_ROOT) != 0 ||
	    fchown(wfd, 0, (gid_t)start) != 0 ||
	    fchmod(wfd, CT_WRAP_MODE) != 0 ||
	    (disk > 0 && ct_disk_put(wfd, disk) != 0) ||
	    syscall(SYS_renameat2, pfd, "wrap", rfd, name,
	    RENAME_NOREPLACE) != 0 ? -1 : 0;
	(void)close(wfd);
	return (rc);
}

/*
 * Under roots' lock (*lk), the record read again: a deny sets it aside,
 * then waits on this lock for its retire; a request that waited here
 * behind it goes no further.  0, or -1 with why.
 */
static int
place_lock(int *lk, char *why, size_t wn)
{
	char	u[VM_USER_MAX + 1];

	if ((*lk = vm_dir_lock(ct_at.roots, "ct")) < 0) {
		(void)snprintf(why, wn, "%s: not locked", ct_at.roots);
		return (-1);
	}
	(void)strlcpy(u, ct_at.user, sizeof(u));
	if (ct_place_user(u) != 0) {
		(void)snprintf(why, wn, "not allowed");
		(void)close(*lk);
		return (-1);
	}
	return (0);
}

/*
 * A user's new root of disk bytes held to their record's cap, under
 * roots' lock (doc/design-byol-containers.md, "A user's disk"): the
 * place's own CT_PLACE_DISK, each root's wrapper's CT_DISK in roots/ (one
 * with none, made before quotas, 0), and disk, summed (ct_disk_sum), not
 * past it.  No cap: any.  A clone of src, a root made before quotas (no
 * limit to keep), under a cap: refused, said so.  0, or -1 with why.
 */
static int
disk_fits(int64_t disk, const char *src, char *why, size_t wn)
{
	struct ct_record	 r;
	struct dirent		*de;
	struct stat		 sb;
	int64_t			*each, *t, b;
	size_t			 n = 0, max = 16;
	DIR			*d;
	int			 rc = -1;

	if (ct_record_read(ct_at.user, &r) != 0) {
		(void)snprintf(why, wn, "not allowed");
		return (-1);
	}
	if (r.disk <= 0)
		return (0);
	/* A create always has one: ct_place_req_ok. */
	if (disk <= 0) {
		(void)snprintf(why, wn, "%s: made before disk limits, none to "
		    "keep: no clone of it under disk cap", src);
		return (-1);
	}
	if ((each = reallocarray(NULL, max, sizeof(*each))) == NULL) {
		(void)snprintf(why, wn, "no memory");
		return (-1);
	}
	if ((d = opendir(ct_at.roots)) == NULL) {
		(void)snprintf(why, wn, "%s: %s", ct_at.roots, strerror(errno));
		free(each);
		return (-1);
	}
	/* Room for the place's and the new one's after the roots'. */
	while ((de = readdir(d)) != NULL) {
		if (!vm_name_ok(de->d_name) || fstatat(dirfd(d), de->d_name,
		    &sb, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(sb.st_mode))
			continue;
		if ((b = disk_of(de->d_name)) < 0) {
			(void)snprintf(why, wn, "%s: disk unread",
			    de->d_name);
			goto out;
		}
		if (n + 3 > max) {
			if ((t = reallocarray(each, max * 2,
			    sizeof(*t))) == NULL) {
				(void)snprintf(why, wn, "no memory");
				goto out;
			}
			each = t;
			max *= 2;
		}
		each[n++] = b;
	}
	each[n++] = CT_PLACE_DISK;
	each[n++] = disk;
	if ((b = ct_disk_sum(each, n)) > r.disk)
		(void)snprintf(why, wn, "disk: %lld with this one, past cap "
		    "of %lld", (long long)b, (long long)r.disk);
	else
		rc = 0;
out:
	(void)closedir(d);
	free(each);
	return (rc);
}

/*
 * The place helper's create (ct_user.c), as root, a user's place ct_at:
 * image (root's, CT_IMAGES, its sum there: image_has_sum) copied into
 * roots/.new.<name> (root's), the copy its sum's tree (copy_sum_ok)
 * before anything in it changes, the host's resolver config in it (resolv_put, as root's create), its ids
 * shifted from 0 up into a new range (range_new, CT_RETIRED's: none
 * maps it while it is laid), then renamed to roots/<name> by directory fd,
 * never over one there (RENAME_NOREPLACE), the range then the user's.
 * Its disk limit, disk, held to the user's cap (disk_fits) and laid on
 * the copy's directory before the copy (copy_root), its file in the
 * wrapper (user_wrap).
 * Nothing written in the user's ct/.  On a failure the copy gone, the
 * range spent.  The range's start in *start; 0, or -1 with why
 * in why.
 */
int
ct_place_create(const char *name, const char *image, int64_t disk,
    unsigned long *start, char *why, size_t wn)
{
	struct shift	r;
	struct stat	sb;
	char		img[PATH_MAX], priv[PATH_MAX], p[PATH_MAX];
	int		lk, rfd = -1, pfd = -1, root = -1, rc = -1;

	*start = 0;
	(void)snprintf(img, sizeof(img), CT_IMAGES "/%s", image);
	if (lstat(img, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid != 0) {
		(void)snprintf(why, wn, "%s: no image", image);
		return (-1);
	}
	/* root's create's checks: a sum, and the copy its tree (below). */
	if (image_has_sum(image) != 0) {
		(void)snprintf(why, wn, "%s: no sum: not used", image);
		return (-1);
	}
	if (place_lock(&lk, why, wn) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	p_new(priv, sizeof(priv), name);
	if (new_reclaim(name) < 0 || cut_reclaim(name) < 0 || vm_there(p) ||
	    vm_there(priv)) {
		(void)snprintf(why, wn, "%s: taken", name);
		goto out;
	}
	if (disk_fits(disk, name, why, wn) != 0)
		goto out;
	/* CT_RETIRED's till the rename: no user maps it before. */
	if ((*start = ct_range_new(CT_RETIRED)) == 0) {
		(void)snprintf(why, wn, "no range free");
		goto out;
	}
	r.uf = 0;
	r.ut = *start;
	r.gf = 0;
	r.gt = *start;
	r.n = CT_RANGE_IDS;
	if (copy_root(img, name, *start, disk, &root) != 0)
		(void)snprintf(why, wn, "%s: not copied", image);
	else if (copy_sum_ok(image, name) != 0)
		(void)snprintf(why, wn, "%s: tree is not sum's: not "
		    "used", image);
	else if (resolv_put(root, NULL) != 0)
		(void)snprintf(why, wn, "%s: no resolv.conf", name);
	else if (console_on(root) != 0)
		(void)snprintf(why, wn, "%s: no console getty", name);
	else if ((pfd = open(priv, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (rfd = open(ct_at.roots, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		(void)snprintf(why, wn, "%s: not opened", name);
	else if (shift_beneath(pfd, "root", &r) != 0)
		(void)snprintf(why, wn, "%s: ids not moved", name);
	else if (user_wrap(pfd, rfd, name, *start, disk) != 0)
		(void)snprintf(why, wn, "%s: %s", name, strerror(errno));
	else if (subid_claim(*start) != 0) {
		(void)snprintf(why, wn, "%s: range not given", name);
		(void)syscall(SYS_renameat2, rfd, name, pfd, "wrap",
		    RENAME_NOREPLACE);
	} else
		rc = 0;
	if (root >= 0)
		(void)close(root);
	if (pfd >= 0)
		(void)close(pfd);
	if (rfd >= 0)
		(void)close(rfd);
	(void)remove_beneath(AT_FDCWD, priv);
	if (rc != 0)
		range_left(start);
out:
	(void)close(lk);
	return (rc);
}

/*
 * The place helper's clone's child: the root of a user namespace over
 * src's range, at 0, and the new one, at CT_RANGE_IDS (vm_become_ranges:
 * neither host root nor any id past the two ranges'); src's root copied
 * into priv/root (cp -a, its owners src's), then shifted into the new
 * range.  Its exit.
 */
static int
clone_copy(const char *src, const char *priv, int pfd, unsigned long from,
    unsigned long to)
{
	struct shift	 r = { 0, CT_RANGE_IDS, 0, CT_RANGE_IDS, CT_RANGE_IDS };
	char		 s[PATH_MAX], d[PATH_MAX + 8];
	const char	*av[] = { "cp", "-a", "--reflink=auto", s, d, NULL };

	/* None of the helper's fds (its lock, the client's socket) in it. */
	if (pfd != 3 && dup2(pfd, 3) != 3)
		return (1);
	closefrom(4);
	if (vm_become_ranges(from, to) != 0)
		return (1);
	(void)snprintf(s, sizeof(s), "%s/%s/" CT_ROOT "/.", ct_at.roots,
	    src);
	(void)snprintf(d, sizeof(d), "%s/root", priv);
	return (run_tool("cp", av, NULL) != 0 ||
	    shift_beneath(3, "root", &r) != 0);
}

/*
 * The place helper's clone (ct_user.c), as root, a user's place ct_at:
 * src's root (theirs, down: user_root_down) copied to roots/<dst> by
 * clone_copy, never by host root; the new range CT_RETIRED's till the
 * root is in place (range_new), then the user's.  Its disk limit src's
 * (disk_of), held to the cap (disk_fits), laid on roots/.new.<dst>
 * (new_make) before the child copies, so the copy is the new id's.
 * roots/.new.<dst> the
 * new range's while the child copies, 0700: that range is CT_RETIRED's,
 * no one's to map, so the user, who maps src's, reaches nothing of the
 * copy before its ids move (the child's files are src's till its shift);
 * root's again, 0700, before the root
 * in it is judged (a directory, the new range's) and renamed by
 * directory fd, never over one there.  On a failure the copy gone, the
 * range spent.  The new range's start in *start; 0, or -1 with
 * why.
 */
int
ct_place_clone(const char *src, const char *dst, unsigned long *start,
    char *why, size_t wn)
{
	struct stat	sb;
	int64_t		disk;
	unsigned long	from;
	char		priv[PATH_MAX], p[PATH_MAX];
	pid_t		pid;
	int		lk, pfd = -1, rfd = -1, st, rc = -1;

	*start = 0;
	if (place_lock(&lk, why, wn) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, dst);
	p_new(priv, sizeof(priv), dst);
	if (user_root_down(src, &from, why, wn) != 0)
		goto out;
	if (new_reclaim(dst) < 0 || cut_reclaim(dst) < 0 || vm_there(p) ||
	    vm_there(priv)) {
		(void)snprintf(why, wn, "%s: taken", dst);
		goto out;
	}
	/* src's limit, its wrapper's, never the wire's. */
	if ((disk = disk_of(src)) < 0) {
		(void)snprintf(why, wn, "%s: disk unread", src);
		goto out;
	}
	if (disk_fits(disk, src, why, wn) != 0)
		goto out;
	if ((*start = ct_range_new(CT_RETIRED)) == 0) {
		(void)snprintf(why, wn, "no range free");
		goto out;
	}
	if ((pfd = new_make(dst, *start, disk)) < 0 ||
	    fchown(pfd, (uid_t)*start, (gid_t)*start) != 0) {
		(void)snprintf(why, wn, "%s: %s", priv, strerror(errno));
		goto undo;
	}
	if ((pid = fork()) < 0) {
		(void)snprintf(why, wn, "fork: %s", strerror(errno));
		goto undo;
	}
	if (pid == 0)
		_exit(clone_copy(src, priv, pfd, from, *start));
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR) {
			st = -1;
			break;
		}
	/* Root's again: nothing more laid in it from here on. */
	if (fchown(pfd, 0, 0) != 0 || fchmod(pfd, 0700) != 0)
		(void)snprintf(why, wn, "%s: %s", priv, strerror(errno));
	else if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
		(void)snprintf(why, wn, "%s: not copied", src);
	else if (fstatat(pfd, "root", &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
	    !S_ISDIR(sb.st_mode) || sb.st_uid != *start ||
	    sb.st_gid != *start)
		(void)snprintf(why, wn, "%s: copy not range's", dst);
	else if ((rfd = open(ct_at.roots, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		(void)snprintf(why, wn, "%s: not opened", ct_at.roots);
	else if (user_wrap(pfd, rfd, dst, *start, disk) != 0)
		(void)snprintf(why, wn, "%s: %s", dst, strerror(errno));
	else if (subid_claim(*start) != 0) {
		(void)snprintf(why, wn, "%s: range not given", dst);
		(void)syscall(SYS_renameat2, rfd, dst, pfd, "wrap",
		    RENAME_NOREPLACE);
	} else
		rc = 0;
undo:
	if (pfd >= 0)
		(void)close(pfd);
	if (rfd >= 0)
		(void)close(rfd);
	(void)remove_beneath(AT_FDCWD, priv);
	if (rc != 0)
		range_left(start);
out:
	(void)close(lk);
	return (rc);
}

/*
 * The place helper's rm (ct_user.c), as root, a user's place ct_at:
 * a cut create's or clone's leavings taken (new_reclaim, cut_reclaim),
 * then roots/<name> (theirs, down: user_root_down) removed by directory
 * fd, no link followed, and its range retired: never given again, a map
 * of it held by a namespace fd its holder's alone.  0, or -1 with why.
 */
int
ct_place_rm(const char *name, char *why, size_t wn)
{
	unsigned long	start = 0;
	char		p[PATH_MAX];
	int		lk, nr, cr, rc = -1;

	if (place_lock(&lk, why, wn) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if ((nr = new_reclaim(name)) < 0 || (cr = cut_reclaim(name)) < 0)
		(void)snprintf(why, wn, "%s: not removed", name);
	else if (!vm_there(p)) {
		if (nr == 0 && cr == 0)
			(void)snprintf(why, wn, "%s: no container", name);
		else
			rc = 0;
	} else if (user_root_down(name, &start, why, wn) != 0)
		;
	else if (remove_beneath(AT_FDCWD, p) != 0)
		(void)snprintf(why, wn, "%s: %s", name, strerror(errno));
	else if (subid_retire(ct_at.owner, start) != 0)
		(void)snprintf(why, wn, "%s: range not retired", name);
	else
		rc = 0;
	if (rc == 0 && start != 0)
		disk_clear(start);
	(void)close(lk);
	/* vmnat's record of its NICs, its pins and forwards, gone. */
	if (rc == 0)
		(void)vm_nat_hup();
	return (rc);
}

/*
 * A user's new container's files, as the user (rootless), in ct/: its
 * YAML (m, head), its password, and its seed, CT_SEED's files, in
 * ct/<name>.seed (0555, the files 0444: the container's root, no user of
 * the host's, reads them through ct/, the user's 0700), pid 1 binding it
 * read-only on CT_SEED (ct_run.c); then the place helper's root, asked
 * op with image (an image, or the container cloned: ct_place_ask) and
 * disk (create's limit; 0 for a clone: src's).  On its refusal all of
 * it gone.  Its range in *start; 0, or 1 said.  Under
 * ct/'s lock, the name not taken.
 */
static int
user_make(const char *name, struct vm_map *m, const char *head,
    enum ct_place_op op, const char *image, int64_t disk,
    unsigned long *start)
{
	struct ct_place_ans	 a;
	struct vm_who		 w;
	char			 pass[VM_PASS_LEN + 1];
	char			 yp[PATH_MAX], pp[PATH_MAX], sp[PATH_MAX];
	int			 sfd = -1, rc = 1;

	if (vm_who_of(ct_at.user, &w) != 0)
		return (1);
	if (vm_pass_new(pass) != 0) {
		free(w.keys);
		return (1);
	}
	p_ct(yp, sizeof(yp), name, ".yaml");
	p_ct(pp, sizeof(pp), name, ".pass");
	p_ct(sp, sizeof(sp), name, ".seed");
	if (mkdir(sp, 0700) != 0 || (sfd = open(sp, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", sp);
		goto undo;
	}
	if (vm_seed_put(sfd, name, &w, 0, pass, NULL, 0, 0444, (uid_t)-1,
	    (gid_t)-1) != 0 || fchmod(sfd, 0555) != 0 ||
	    vm_pass_write(pp, pass) != 0 || vm_yaml_write(yp, m, head) != 0)
		goto undo;
	if (ct_place_ask(op, name, image, disk, &a) != 0)
		goto undo;
	*start = a.start;
	rc = 0;
	goto out;
undo:
	(void)unlink(yp);
	(void)vm_shred(pp);
	(void)chmod(sp, 0700);
	(void)remove_beneath(AT_FDCWD, sp);
out:
	if (sfd >= 0)
		(void)close(sfd);
	explicit_bzero(pass, sizeof(pass));
	free(w.keys);
	return (rc);
}

/* name taken in a user's ct/: its YAML, password, or seed.  1 said; 0. */
static int
user_taken(const char *name)
{
	char	sp[PATH_MAX];

	p_ct(sp, sizeof(sp), name, ".seed");
	/* roots/<name> is the helper's to judge: a cut create's it clears. */
	if (vm_name_taken(ct_at.dir, name, ct_ext) || vm_there(sp)) {
		warnx("%s: taken", name);
		return (1);
	}
	return (0);
}

/*
 * A user's create, as the user (rootless): its YAML (its size's limits,
 * net none or host, or the bridges nics asks for, lan0 root's grant or,
 * with lan, dhcp: vmnat lays them at each start), then user_make.  0, or
 * 1 said.
 */
int
ct_user_create(const char *name, const char *image, const char *size,
    enum ct_net net, int nics, const struct ct_lan *lan, int64_t disk)
{
	struct vm_map	 m = { NULL, 0 };
	unsigned long	 start;
	char		 head[CT_HEAD_MAX], nw[VM_NICS_STR];
	const char	*br[CT_NICS_MAX];
	int		 lk, nat, nb = 0, rc = 1;

	if (net == CT_NET_BRIDGE) {
		if (nics == 0)
			nics = VM_NIC_BR(0);
		nb = vm_nics_names(nics, br);
	}
	if (lan != NULL && (!lan->dhcp || !(nics & VM_NIC_LAN0))) {
		warnx("%s: -a dhcp, with -n lan0: lan0's static "
		    "address is root's grant", name);
		return (1);
	}
	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (1);
	if (user_taken(name))
		goto out;
	(void)snprintf(head, sizeof(head), "# swmtool ct create %s %s %s -n "
	    "%s%s\n", name, image, size, net_word(net, nics, nw, sizeof(nw)),
	    lan != NULL ? " -a dhcp" : "");
	if (yaml_new(&m, name, size, net, br, nb, lan, NULL, NULL, &nat,
	    &disk) != 0)
		goto out;
	/* The helper's wire takes no create without one. */
	if (disk == 0) {
		warnx("%s: no disk limit: size with " CT_DISK ", or -d", name);
		goto out;
	}
	if (user_make(name, &m, head, CT_PLACE_CREATE, image, disk,
	    &start) != 0)
		goto out;
	printf("%s: created, %s, %s, range %lu, net %s%s\n", name, image,
	    size, start, net_word(net, nics, nw, sizeof(nw)),
	    lan != NULL ? ", lan0 dhcp" : "");
	ct_disk_say(ct_at.dir);
	rc = 0;
out:
	vm_map_free(&m);
	(void)close(lk);
	return (rc);
}

/*
 * A user's clone, as the user (rootless): src's YAML (down: its root and
 * its range theirs, ct_down_root), its forwards src's alone, as dst's;
 * then user_make, the place helper copying src's root (ct_place_clone).
 * 0, or 1 said.
 */
int
ct_user_clone(const char *src, const char *dst)
{
	struct vm_map	m = { NULL, 0 };
	unsigned long	from, start;
	char		sp[PATH_MAX], head[CT_HEAD_MAX], why[512], *b;
	size_t		n;
	int		lk, bad, rc = 1;

	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (1);
	p_ct(sp, sizeof(sp), src, ".yaml");
	if (!vm_there(sp)) {
		warnx("%s: no container", src);
		goto out;
	}
	if (user_taken(dst) || ct_down_root(src, &from) != 0 ||
	    vm_file_read(sp, VM_CONF_MAX, &b, &n) != 0)
		goto out;
	bad = vm_map_merge(&m, sp, b, n, CT_VERSION, why, sizeof(why));
	free(b);
	if (bad != 0) {
		warnx("%s", why);
		goto out;
	}
	/*
	 * src's forwards are src's: a host port forwards to one guest.  Its
	 * NICs' names vmnat's, at each start: none of src's kept.
	 */
	vm_map_del(&m, VM_FWD_KEY);
	vm_map_del(&m, "mac");
	(void)snprintf(head, sizeof(head), "# swmtool ct clone %s %s\n", src,
	    dst);
	if (user_make(dst, &m, head, CT_PLACE_CLONE, src, 0, &start) != 0)
		goto out;
	printf("%s: cloned, %s, range %lu\n", dst, src, start);
	ct_disk_say(ct_at.dir);
	rc = 0;
out:
	vm_map_free(&m);
	(void)close(lk);
	return (rc);
}

/*
 * A user's rm, as the user (rootless): its service and cgroups (a cgroup
 * holding a process: all of it kept), then the place helper's rm of its
 * root and range (ct_place_rm; with keep, not asked: the root and range
 * kept, as root's rm -k; a kept root alone, asked; a YAML with no root,
 * not asked); then its YAML, password, seed and run dir.  0, or 1 said.
 */
int
ct_user_rm(const char *name, int keep)
{
	struct ct_place_ans	a;
	unsigned long		start;
	char			p[PATH_MAX];
	int			lk, yaml, root, rc = 1;

	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (1);
	p_ct(p, sizeof(p), name, ".yaml");
	yaml = vm_there(p);
	ct_root_path(p, sizeof(p), name);
	root = vm_there(p);
	if (!yaml && keep) {
		warnx("%s: %s", name, root ? "root already kept" :
		    "no container");
		goto out;
	}
	if (yaml && root && ct_down_root(name, &start) != 0)
		goto out;
	if (yaml && (sv_remove(&ct_kind, name) != 0 || ct_cg_clean(name) !=
	    0)) {
		warnx("%s: cgroup holds process; root and range kept",
		    name);
		goto out;
	}
	/* A YAML with no root (a cut create's): nothing of root's to take. */
	if (!keep && (root || !yaml) && ct_place_ask(CT_PLACE_RM, name, "", 0,
	    &a) != 0)
		goto out;
	rc = 0;
	if (yaml) {
		(void)snprintf(p, sizeof(p), "%s/%s", ct_at.run, name);
		if (remove_beneath(AT_FDCWD, p) != 0)
			rc = 1;
		p_ct(p, sizeof(p), name, ".pass");
		if (vm_shred(p) != 0)
			rc = 1;
		p_ct(p, sizeof(p), name, ".seed");
		(void)chmod(p, 0700);
		if (remove_beneath(AT_FDCWD, p) != 0)
			rc = 1;
		p_ct(p, sizeof(p), name, ".yaml");
		if (unlink(p) != 0 && errno != ENOENT) {
			warn("%s", p);
			rc = 1;
		}
	}
	if (rc == 0)
		printf("%s: removed%s\n", name, keep ? ", root and range kept" :
		    root ? ", range retired" : "");
out:
	(void)close(lk);
	return (rc);
}
