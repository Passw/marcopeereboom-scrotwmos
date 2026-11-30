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

#ifndef SWMTOOL_VM_H
#define SWMTOOL_VM_H

#include <sys/types.h>

#include <netinet/in.h>		/* INET_ADDRSTRLEN */

#include <signal.h>

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "lib/libdigest/sha256.h"
#include "lib/libsession/net_nat.h"	/* struct net_nat_br */
#include "lib/libsession/session_uid.h"	/* GFXVM_GFX_UID_BASE */

/*
 * byol's VMs (swmtool vm): Void's qemu, one runit service each.  A VM is
 * its qemu command line as YAML, VM_DIR/<name>.yaml; vm_conf.c reads it,
 * vm_qmp.c reads QMP's replies, vm.c is the command, vm_top.c its top,
 * vm_fmt.c the top's numbers and screen, vm_net.c the top's reads,
 * vm_image.c the base images and the VMs made from them.
 */
#define VM_DIR		"/var/lib/scrotwmos/vm"
#define VM_RUN		"/run/vm"		/* <name>/qmp, <name>/console */
#define VM_IMAGES	VM_DIR "/images"	/* <image>.qcow2, base images */
#define VM_RECIPES	"/usr/lib/scrotwmos/vm/recipes"	/* sizes/<size>.yaml */
#define VM_RECIPES_ETC	"/etc/scrotwmos/vm/recipes"	/* the user's, first */
#define VM_IMAGE_MAX	64			/* an image's name */

/*
 * The key exchange, sshd's and the client's: post-quantum first, the
 * hybrids of Streamlined NTRU Prime and then ML-KEM, each with X25519;
 * then X25519 alone for a peer with neither.  Named, not left to the
 * OS's defaults: a crypto policy can leave the post-quantum ones out.
 * Each name is one the OpenSSH of every image knows (Void's, Fedora
 * 45's, OpenBSD 8.0's); one it does not know makes sshd refuse its
 * config.
 */
#define SSH_KEX								\
	"KexAlgorithms sntrup761x25519-sha512,"				\
	    "sntrup761x25519-sha512@openssh.com,mlkem768x25519-sha256,"	\
	    "curve25519-sha256,curve25519-sha256@libssh.org\n"

/*
 * sshd with no RSA, on the box (fill's root_sshd) and in each VM image
 * (Void's, Fedora's, OpenBSD's): the host key Ed25519 alone, and no
 * RSA key or signature taken from a user, a host or a CA.  A broken RSA
 * then lets no one stand in for the host or for a user.
 */
#define SSHD_NO_RSA							\
	"HostKey /etc/ssh/ssh_host_ed25519_key\n"			\
	"PubkeyAcceptedAlgorithms -*rsa*\n"				\
	"HostbasedAcceptedAlgorithms -*rsa*\n"				\
	"CASignatureAlgorithms -*rsa*\n"				\
	SSH_KEX
/*
 * Void's sshd service, the host key Ed25519 alone: each other host key
 * removed at its start, the Ed25519 one made when it is not there, in
 * place of the package's ssh-keygen -A, which makes RSA and ECDSA ones
 * too.  SSHD_PRESERVE keeps it through an update of openssh, whose file
 * it is (not a conf file: an update writes it again).
 */
#define SSHD_RUN							\
	"#!/bin/sh\n"							\
	"# scrotwmos: the host key Ed25519 alone (swmtool).\n"		\
	"exec 2>&1\n"							\
	"for k in /etc/ssh/ssh_host_*_key; do\n"			\
	"\tcase $k in */ssh_host_ed25519_key) ;;\n"			\
	"\t*) rm -f \"$k\" \"$k.pub\" ;; esac\n"			\
	"done\n"							\
	"[ -s /etc/ssh/ssh_host_ed25519_key ] ||\n"			\
	"    ssh-keygen -q -t ed25519 -N '' "				\
	    "-f /etc/ssh/ssh_host_ed25519_key\n"			\
	"[ -r conf ] && . ./conf\n"					\
	"exec /usr/bin/sshd -D $OPTS\n"
#define SSHD_PRESERVE							\
	"# scrotwmos: its sshd service, the host key Ed25519 alone.\n"	\
	"preserve=/etc/sv/sshd/run\n"
/*
 * ssh, the client, with no RSA: no RSA host key taken from a server, no
 * RSA key of its own offered, no RSA CA, so a broken RSA lets no server
 * stand in for another, on its first contact too.  On the box and in
 * Void's images, ssh_config.d's file (fill_ssh_client); in Fedora's,
 * there too; in OpenBSD's, at the end of ssh_config, whose lines are
 * all comments.
 */
#define SSH_NO_RSA							\
	"HostKeyAlgorithms -*rsa*\n"					\
	"PubkeyAcceptedAlgorithms -*rsa*\n"				\
	"CASignatureAlgorithms -*rsa*\n"				\
	SSH_KEX
#define VM_USER		"vm"	/* none made: an old box's VM files' owner */
#define VM_NAME_MAX	32
#define VM_CONF_MAX	65536			/* a YAML's bytes */
#define VM_ARGV_MAX	1024			/* qemu's words */
#define VM_QMP_LINE	65536			/* a QMP line's bytes */
#define VM_QMP_REPLY_MS	5000			/* QMP's greeting, or a reply */

/*
 * A stop: QMP's system_powerdown, then this long for the guest to power
 * off before a kill (vm.c's stop, its control/t; fill.c's 06-vm.sh).
 */
#define VM_STOP_WAIT_S	60

/*
 * byol's bridges for its guests (doc/design-byol-vms.md, "Network";
 * swmtool vmnat lays them at each boot), vm_brs (vm_nic.c), each a
 * reach of session_net's (scrotwmos.conf.5): vmfull0 the internet and
 * the LAN, vmguest0 the internet alone, vmisolated0 the host and its
 * own guests alone.  Each a /VM_BR_BITS of the block VM_BR_BLOCK, the
 * host its .1 (net_nat_br's gw) and the bridge's MAC 02:00 and that
 * address, a local one no NIC has.  No DHCP: create picks each guest's
 * address on each, VM_BR_FIRST to VM_BR_LAST (vm_br_pick), and seeds
 * it; .192 to .254 are left to podman's containers (--ip-range
 * x.x.x.192/26).  10.83.84.0/22 is none of the session NAT's
 * 100.64.0.0/10 (net_tap.h), podman's 10.88.0.0/16 and 10.89.0.0/16,
 * Docker's 172.17.0.0/16 to 172.31.0.0/16, or a home router's
 * 192.168.x.0/24 and 10.0.x.0/24.  A VM's address on a bridge is its NIC's
 * addr= there (VM_NIC_KEY), a container's its YAML's key of the
 * bridge's name.
 */
#define VM_BRS		3
#define VM_BR_FULL	"vmfull0"
#define VM_BR_GUEST	"vmguest0"
#define VM_BR_ISOLATED	"vmisolated0"
/* vm_brs' names in its order, a comma list: -n's words, a refusal's. */
#define VM_BR_NAMES	VM_BR_FULL "," VM_BR_GUEST "," VM_BR_ISOLATED
#define VM_BR_BLOCK	0x0A535400U		/* host order */
#define VM_BR_BLOCK_STR	"10.83.84.0/22"		/* VM_BR_BLOCK's words */
#define VM_BR_BLOCK_MASK 0xFFFFFC00U
#define VM_BR_BITS	24
#define VM_BR_MASK	(~0U << (32 - VM_BR_BITS))
#define VM_BR_FIRST(b)	((b)->net | 2)
#define VM_BR_LAST(b)	((b)->net | 191)
extern const struct net_nat_br	vm_brs[VM_BRS];
/* The bridge of vm_brs named name; NULL, none. */
const struct net_nat_br	*vm_br_named(const char *name);
/*
 * Does the bridge b, a guest's next NIC's in vm_brs' order, carry its
 * route, gateway and resolver?  The first full or guest one does:
 * *route 1 before the first NIC, 0 once one took it.  1 or 0.
 */
int	vm_br_route(const struct net_nat_br *b, int *route);

/*
 * The seed an image's first boot reads, its fragment's create key seed
 * (vm_image_seal writes it): none, an image from before the bridges,
 * which reads no nat_ files; VM_SEED_NAT, one that reads nat_ alone, a
 * NIC's with a gateway; VM_SEED_BRS, one that reads nat_, nat1_ and
 * nat2_, a gateway or none.  create refuses -n of a bridge past the
 * image's seed.
 */
#define VM_SEED_NAT	2
#define VM_SEED_BRS	3

/* A MAC as text, 52:54:00:xx:xx:xx, NUL ended. */
#define VM_MAC_STR	18

/* qemu's argv: n words in v, v[n] NULL. */
struct vm_argv {
	char	**v;
	size_t	  n;
	size_t	  cap;
};

void	vm_argv_free(struct vm_argv *a);

/* A VM's name: [A-Za-z0-9][A-Za-z0-9_-]*, VM_NAME_MAX at most.  1 or 0. */
int	vm_name_ok(const char *name);

/*
 * The YAML in buf (len bytes, read from file): each key -key, each value
 * one word after it as written, a list's items the option repeated, an
 * empty value a bare flag.  Appended to a; *snapshot set when it has
 * snapshot.  0, or -1 with "file:line: why" in err.
 */
int	vm_conf_parse(const char *file, const void *buf, size_t len,
	    struct vm_argv *a, int *snapshot, char *err, size_t errlen);

/*
 * The whole command line: qemu, then what the tool adds (the name, QMP,
 * the console: a serial port when the YAML says console: serial, else a
 * virtconsole), then the YAML's, and -snapshot for a temporary VM
 * (temp, or the YAML's own).  0, or -1 with why in err.
 */
int	vm_argv_make(const char *qemu, const char *name, int temp,
	    const char *file, const void *buf, size_t len, struct vm_argv *a,
	    int *snapshot, char *err, size_t errlen);

/*
 * A YAML's options as a map (vm_conf.c), in order, each key once: its
 * values, NULL a bare flag; list, its values a list's items, written as
 * one even when one is left (a list's item is one word, a scalar words).
 * vm_image.c's create merges fragments into one and writes it out.
 */
struct vm_opt {
	char	 *key;
	char	**v;
	size_t	  n;
	int	  list;
};
struct vm_map {
	struct vm_opt	*o;
	size_t		 n;
};

void		 vm_map_free(struct vm_map *m);

/* key's option in m, or NULL. */
struct vm_opt	*vm_map_get(const struct vm_map *m, const char *key);

/* key gone from m. */
void		 vm_map_del(struct vm_map *m, const char *key);

/* v (NULL: a bare flag) after key's values, key last when new.  0 or -1. */
int		 vm_map_add(struct vm_map *m, const char *key, const char *v);

/* m's VM_VERSION_KEY made v, the key last.  0, or -1 (memory). */
int		 vm_version_set(struct vm_map *m, int v);
/* m's format, its VM_VERSION_KEY (vm_map_merge checked it); none, 0. */
int		 vm_version_of(const struct vm_map *m);

/*
 * A fragment's YAML (buf, len bytes, read from file) into m: each key it
 * has replaces m's values, a new key last.  vm_conf_parse's refusals,
 * but for create's keys (disk, vars), which a fragment and a size have;
 * a version past vmax (its kind's, sv_kind's version) refused.  0, or -1
 * with "file:line: why" in err.
 */
int		 vm_map_merge(struct vm_map *m, const char *file,
		    const void *buf, size_t len, int vmax, char *err,
		    size_t errlen);

/* m as YAML, head (NULL: none) first: malloc'd, NUL ended; NULL: memory. */
char		*vm_map_yaml(const struct vm_map *m, const char *head);
/*
 * The YAML buf's (len bytes) first line, with its newline, into head (n
 * bytes) when it is a comment: a note a rewrite of the YAML keeps (its
 * head), never read for a value.  "" when it is none or does not fit.
 */
void		 vm_yaml_head(const char *buf, size_t len, char *head,
		    size_t n);

#define VM_MAC_LEN	6
/* A MAC at s, qemu's words, into mac (vm_conf.c).  0, or -1. */
int	vm_mac_parse(const char *s, uint8_t mac[VM_MAC_LEN]);

/* What a QMP message is (vm_qmp.c). */
enum qmp_kind {
	QMP_BAD = 0,
	QMP_GREETING,		/* {"QMP": ...} */
	QMP_RETURN,		/* {"return": ...} */
	QMP_ERROR,		/* {"error": {"desc": ...}} */
	QMP_EVENT		/* {"event": ...} */
};

/*
 * One message, len bytes: its kind, and an error's desc in desc (cap
 * bytes, NUL ended, printable ASCII alone; "" when it has none).
 */
enum qmp_kind	qmp_msg(const char *buf, size_t len, char *desc, size_t cap);

/*
 * query-blockstats' return, buf (len bytes): each device's stats'
 * rd_bytes and wr_bytes, summed into *rd and *wr (its parent, the
 * file under it, not counted again).  0, or -1 when it is not such a
 * return, *rd and *wr then 0: no part of a return that fails is summed.
 */
int	qmp_blockstats(const char *buf, size_t len, uint64_t *rd,
	    uint64_t *wr);

/* QMP's lines, read into b (vm_qmp.c). */
struct qmp {
	int	fd;
	char	b[VM_QMP_LINE];
	size_t	n;
};

/* A whole line in b: its length, '\n' not counted; -1 when none. */
ssize_t	qmp_line(const struct qmp *q);

/* The line of len bytes at b gone from it. */
void	qmp_drop(struct qmp *q, size_t len);

/* One read into b: its bytes, 0 at its end or with b full, or -1. */
ssize_t	qmp_read(struct qmp *q);

/*
 * A deadline ms from now, and the ms left till it (0 past it), on
 * CLOCK_MONOTONIC: a wait's whole, however many reads it takes.
 */
long long	qmp_deadline(int ms);
int		qmp_left(long long end);

/*
 * The next message's kind, an error's desc in desc; QMP_BAD at end, at
 * the socket's end or with b full.
 */
enum qmp_kind	qmp_next(struct qmp *q, long long end, char *desc,
		    size_t cap);

/*
 * cmd executed: its return, events skipped, VM_QMP_REPLY_MS at most in
 * all (a qemu sending events without end holds no one).  0, or -1 (its
 * error said): a qemu gone before the command is a -1 too, never a
 * SIGPIPE.
 */
int	qmp_exec(struct qmp *q, const char *cmd);

/* A VM's state, as swmtool vm list says it. */
enum vm_state {
	VM_DOWN = 0,
	VM_UP,
	VM_TEMP,	/* up, a temporary VM */
	VM_UNKNOWN	/* "?": not root, runsv's supervise root's alone */
};

/* A VM's name, NUL ended. */
struct vm_name {
	char	s[VM_NAME_MAX + 1];
};

/* swmtool vm's commands, each its exit status (vm.c). */
int	vm_start(const char *name, int temp);
int	vm_stop(const char *name);
int	vm_restart(const char *name);

/*
 * A guest's own ids (vm_image.c): one uid, its gid the same number, the
 * first of a range in /etc/subuid and /etc/subgid, the line <ids><name>,
 * ids VM_IDS for a VM, CT_IDS for root's container's run step
 * (ct_range_new's window, its checks ct_range's).  create and clone make
 * them, under the guests' directory's lock; rm spends them (CT_SPENT),
 * never given again.  qemu runs as a VM's: its disk, seed, vars and
 * VM_RUN/<name> are theirs.  The range's other ids are no one's.
 * vm_ids: 0; 1 when name has none, a guest from before them; or -1 said.
 * vm_ids_new: name's lines from before, a cut create's, spent first,
 * then new ones.  vm_ids_spend: name's lines spent.  0, or -1 said.
 * vm_ids_take: a VM's made under VM_DIR's lock, unless there by then,
 * and what its YAML's drives name in VM_DIR that the vm user owns made
 * theirs, each by its fd; a failure spends them, so the next take begins
 * again.  0, or -1 said.
 */
#define VM_IDS		"-vm-"		/* no user's name: a '-' first */
#define VM_IDS_MAX	(sizeof(VM_IDS) + VM_NAME_MAX)
int	vm_ids(const char *ids, const char *name, uid_t *uid, gid_t *gid);
int	vm_ids_new(const char *ids, const char *name, uid_t *uid,
	    gid_t *gid);
int	vm_ids_spend(const char *ids, const char *name);
int	vm_ids_take(const char *name, uid_t *uid, gid_t *gid);
/*
 * Root's connect to name's sockets (vm.c, sock_open's): its ids; a VM
 * from before them, still running as the vm user, or name NULL, that
 * user's.
 */
int	vm_sock_ids(const char *name, uid_t *uid, gid_t *gid);

/*
 * Base images and the VMs cloned from them (vm_image.c): VM_IMAGES's
 * <image>.qcow2, each VM's disk VM_DIR/<name>.qcow2 a copy of one, its
 * seed VM_DIR/<name>.seed.img.  An image's name: [A-Za-z0-9][A-Za-z0-9._-]*,
 * VM_IMAGE_MAX at most.  1 or 0.
 */
int	vm_image_name_ok(const char *image);
int	vm_create(const char *name, const char *image, const char *size,
	    const char *disk, int ask, int nics);
int	vm_pass(const char *name);
int	vm_clone(const char *src, const char *dst);
int	vm_rm(const char *name, int keep);
/*
 * name being built: create or clone holds its build lock,
 * VM_DIR/<name>.build, from its YAML to its seed (vm_image.c).  1,
 * said; or 0, a cut build's file too.
 */
int	vm_building(const char *name);
/*
 * VM_DIR's lock (vm_image.c): create and clone hold it from the names,
 * MACs and addresses on the bridges they read to the YAML they write, rm
 * while its files go, start while it reads a VM's YAML: two at once
 * would take, or read, a half one.  Held by another, one line says this
 * one waits.  Its fd, closed to let go; or -1 said.
 */
int	vm_lock(void);
/* dir's lock, dir/.lock, kind's create and clone's (vm_lock's).  fd, -1. */
int	vm_dir_lock(const char *dir, const char *kind);
/* vm_dir_lock's, with nb never waiting: -2 when another holds it. */
int	vm_dir_lock_nb(const char *dir, const char *kind, int nb);

/*
 * What a guest's first boot lets in, vm's and ct's (vm_image.c): the
 * byol user, /etc/sv/swm-wl/run's SWM_USER, and that user's own key,
 * ~/.ssh/id_ed25519.pub, alone.  Read by create and clone before
 * anything is made: no key, nothing made.
 */
#define VM_USER_MAX	32
#define VM_PASS_LEN	20		/* a new password's letters */
#define VM_PASS_MAX	256		/* a password's bytes, read */
#define VM_HASH_MAX	128
struct vm_who {
	char	 user[VM_USER_MAX + 1];
	char	*keys;
	size_t	 klen;
};
int	vm_who_read(struct vm_who *w);
/* w as user's, their own key (a rootless container's, ct_user.c). */
int	vm_who_of(const char *user, struct vm_who *w);

/* Is there a file at path (or one this user cannot see past)?  1 or 0. */
int	vm_there(const char *path);

/* rm's -k, before or after the name: taken out of argc, argv.  1 or 0. */
int	vm_keep_arg(int *argc, char ***argv);

/* name taken in dir: dir/<name><ext> there for an ext (NULL ended).  1 said. */
int	vm_name_taken(const char *dir, const char *name,
	    const char *const ext[]);

/* A size's fragment, etc's before lib's, merged into m.  0, or -1 said. */
struct vm_map;
int	vm_size_merge(struct vm_map *m, const char *size, const char *etc,
	    const char *lib);

/* m's YAML, head first, at path: written beside it, synced, renamed. */
int	vm_yaml_write(const char *path, const struct vm_map *m,
	    const char *head);

/*
 * A guest's seed, vm's and ct's: hostname, user, authorized_keys,
 * update, a new id, the bcrypt hash of pass (wiped on every path), and
 * ns's nat_ files, nns of them (vm_nat_seed's), each written new in
 * dfd, no link followed, mode, uid's and gid's when uid is not -1.  0,
 * or -1 said.
 */
#define VM_SEED_ID	16		/* the id's random bytes */
struct vm_nat_seed;
int	vm_seed_put(int dfd, const char *name, const struct vm_who *w,
	    int boot, const char *pass, const struct vm_nat_seed *ns,
	    int nns, mode_t mode, uid_t uid, gid_t gid);

/*
 * dir's images, is's entries, ext bytes off each name; with sum, a sum
 * column, sum's word for each.  0, or 1 said.
 */
struct dirent;
int	vm_image_print(const char *dir, int (*is)(const struct dirent *),
	    size_t ext, const char *(*sum)(const char *));

/* A new password, VM_PASS_LEN letters and digits.  0, or -1 said. */
int	vm_pass_new(char p[VM_PASS_LEN + 1]);
/* pass's bcrypt hash ($2b$) into h, n bytes.  0, or -1 said. */
int	vm_pass_hash(const char *pass, char *h, size_t n);
/* pass, root's alone, a new file at path.  0, or -1 said. */
int	vm_pass_write(const char *path, const char *pass);
/* The password at path, name's, printed.  0, or 1 said. */
int	vm_pass_print(const char *path, const char *name);
/* path overwritten with zeros, synced, unlinked.  0, or -1 said. */
int	vm_shred(const char *path);
/*
 * path's bytes, max at most, into *buf (malloc'd, NUL ended).  0; 1
 * when there is none, unsaid; or -1 said (sv.c, sv_yaml_read's too).
 */
int	vm_file_read(const char *path, size_t max, char **buf, size_t *len);
/* vm_file_read's of fd, open for reading, closed after; path its name. */
int	vm_fd_read(int fd, const char *path, size_t max, char **buf,
	    size_t *len);
int	vm_image_list(void);
int	vm_image_rm(const char *image);
/*
 * The base image a VM was made over, its YAML's VM_IMAGE_KEY, the
 * tool's (no qemu option): vm create writes it, vm clone carries src's,
 * vm list -v says it.  A YAML from before it has none till the update's
 * fill (fill byol-vmnat) writes it.
 */
#define VM_IMAGE_KEY	"image"
/*
 * A VM's YAML's format, its VM_VERSION_KEY, the tool's (no qemu
 * option): vm create writes VM_VERSION, vm clone and vm port carry it.
 * No key: version 0, the format from before it, which the update's fill
 * makes VM_VERSION's.  A version past VM_VERSION, a newer swmtool's, is
 * refused wherever a YAML is read (vm_conf.c).  Version 1: a VM's NICs
 * VM_NIC_KEY's lines.  A container's YAML has the key too, by its own
 * number (CT_VERSION, ct.h).
 */
#define VM_VERSION_KEY	"version"
#define VM_VERSION	1
/*
 * name's drives in m, its YAML's map (NULL: not read, each "?"), as vm
 * list -v says them: each disk's file, format, size, used and backing
 * file; its seed; its UEFI vars.
 */
void	vm_drives_show(const char *name, const struct vm_map *m);

/*
 * A VM's NICs (vm_nic.c).  create's -n: a comma list of lan0 and
 * vm_brs' names, each once, as VM_NIC_* bits; 0, none given: lan0 when
 * the box has it, else qemu's user net.  Their order: lan0's NIC first,
 * n0, then the bridges' in vm_brs' order.
 */
#define VM_NIC_LAN0	0x1
#define VM_NIC_BR(i)	(0x2 << (i))		/* vm_brs[i] */
#define VM_NIC_BRS	(((0x2 << VM_BRS) - 1) & ~VM_NIC_LAN0)
/* -n's words as VM_NIC_* bits, or -1. */
int	vm_nics_parse(const char *s);
/* bits as -n says them, a comma list, into b (n bytes, VM_NICS_STR). */
#define VM_NICS_STR	sizeof("lan0," VM_BR_NAMES)
void	vm_nics_str(int bits, char *b, size_t n);
/* bits' names, lan0 first, then vm_brs' in its order, into br: how many. */
int	vm_nics_names(int bits, const char *br[1 + VM_BRS]);
/* The bits of vm_brs' bridges a forward reaches: all but the isolated. */
int	vm_nics_fwd(void);
/* The bits of vm_brs' bridges m, a guest's YAML, has an address on. */
int	vm_br_on(const struct vm_map *m);
/*
 * The bridge br on this box (its /sys/class/net/<br>/bridge): 1; or 0,
 * said with say.
 */
int	vm_bridge_there(const char *br, int say);
/*
 * lan0's address as a container's NIC has it, all host order: its own
 * address and its subnet's bits, its gateway, and its resolver if it
 * names one; or dhcp, the host its DHCP client (ct_run.c).  A NIC line's
 * addr=, via= and dns= (vm_nic_parse), a user's grant's and ct create
 * -a's words (ct_lan_parse, ct.h).  The host sets it on eth<n> before
 * init: no container sets its own.  addr 0: none.
 */
struct ct_lan {
	uint32_t	addr;
	int		bits;
	uint32_t	gw;
	uint32_t	dns;			/* 0: none */
	int		dhcp;		/* "dhcp": none of the above */
};

/*
 * A guest's NICs, its YAML's VM_NIC_KEY, the tool's key, no qemu option:
 * a list, each NIC an item, all of it on one line.  Its net first: lan0,
 * a bridge of vm_brs, or user (qemu's user net, a VM's alone).  Then
 * mac=, its MAC, a bridge NIC's and a lan0 NIC's always; then how the
 * guest gets its address: dhcp, lan0's (the LAN's router) and user's
 * (qemu's); addr=, its address on its bridge of vm_brs (create's pick,
 * the seed's, its pin's); or, a container's lan0 alone, its static
 * address, addr=<addr>/<bits>,via=<gateway>, then dns=<addr> if it names
 * its resolver (struct ct_lan, held to ct_lan_ok).  Each bridge of
 * vm_brs once in a guest; in a VM lan0 and user any number.
 *
 *	nic:
 *	  - lan0,mac=52:54:00:1c:3e:72,dhcp
 *	  - vmguest0,mac=52:54:00:6c:cc:e4,addr=10.83.86.2
 *
 * A container's (CT_VERSION 2's) has lan0 once, first, then the bridges
 * in vm_brs' order:
 *
 *	nic:
 *	  - lan0,mac=52:54:00:3a:91:0c,addr=192.168.1.50/24,via=192.168.1.1
 *	  - vmfull0,mac=52:54:00:3a:91:0d,addr=10.83.87.5
 *
 * A user's own container YAML names its nets alone, lan0 or lan0,dhcp
 * and the bridges (asked): vmnat writes the whole lines in its record.
 * qemu's words are the tool's (vm_nic_words).  A NIC on a bridge: the
 * run step makes its tap itself, as root, a port of the bridge, and
 * hands qemu its fd (tap,id=n<i>,fd=<n>); qemu-bridge-helper is not
 * used.  The tap's name, net_tap_vm_name's (NET_VM_TAP_PREFIX, the MAC's
 * last three bytes, the NIC's number among the VM's bridge NICs:
 * swmq0a0b0c0): vmnat pins it by its name (net_nat_bridge_pin), and
 * byol's dhcpcd denies it (fill.c).
 */
#define VM_NIC_KEY	"nic"
#define VM_NICS_MAX	8
#define VM_NIC_STR	128		/* an item's bytes */
struct vm_nic {
	char			 net[16];	/* lan0, vm_brs', user */
	const struct net_nat_br	*br;		/* vm_brs', or NULL */
	char			 mac[VM_MAC_STR]; /* as written; "" none */
	uint8_t			 macb[VM_MAC_LEN];
	uint32_t		 addr;		/* its bridge's; 0 */
	struct ct_lan		 lan;		/* lan0's, user's */
	int			 asked;		/* its net alone */
	int			 i;		/* its place: n<i> */
	char			 tap[16];	/* IFNAMSIZ; "" user net */
};
/*
 * The item s as a NIC into n (its i and tap unset).  ct: a container's
 * too, or any guest's: lan0's static address, and a line of its net
 * alone (lan0,dhcp too), asked, taken; else, a VM's, both refused.  0,
 * or -1 with why.
 */
int	vm_nic_parse(const char *s, int ct, struct vm_nic *n, char *why,
	    size_t len);
/* n as an item, into b (VM_NIC_STR bytes). */
void	vm_nic_str(const struct vm_nic *n, char *b, size_t len);
/* n new, zeroed, on net: its net and its bridge of vm_brs, or NULL. */
void	vm_nic_of(const char *net, struct vm_nic *n);
/* n a line of its net alone, a user's own (vm_nic_of), lan0's dhcp. */
void	vm_nic_asked(const char *net, int dhcp, struct vm_nic *n);
/* a, host order, dotted into b: b. */
const char	*vm_ip_str(uint32_t a, char b[INET_ADDRSTRLEN]);
/* n added last to m's VM_NIC_KEY, a list.  0, or -1 (memory). */
int	vm_nic_add(struct vm_map *m, const struct vm_nic *n);
/*
 * m's NICs, in their order, into n (max of them), each its place and a
 * bridge NIC its tap's name, ct vm_nic_parse's.  How many; -1 with why:
 * an item not a NIC, a bridge of vm_brs twice, or past max.
 */
int	vm_nics(const struct vm_map *m, int ct, struct vm_nic *n, size_t max,
	    char *why, size_t len);
/*
 * m's lan0 NIC's address, a container's (vm_nics), into l.  1; 0, none;
 * -1, m's NICs refused.
 */
int	vm_lan_get(const struct vm_map *m, struct ct_lan *l);
/*
 * list -v's nic lines (vm list's, ct list's) of n's k NICs (-1: refused,
 * "nic: ?"), each "nic: bridge <net>, mac <mac>, ip <ip>" ("nic: user,
 * mac <mac>" a user net's), its ip a bridge NIC's addr=, a lan0
 * NIC's ip's (arg's; "none" when it has none known); "nic: none"
 * when k is 0 and more, other NICs said after, is not.
 */
void	vm_nics_show(const struct vm_nic *n, int k, int more,
	    void (*ip)(const struct vm_nic *, void *, char *, size_t),
	    void *arg);
/*
 * qemu's words for n: its -netdev, bridge,id=n<i>,br=<net> (the run
 * step's tap in its place) or user,id=n<i>, into nd; its -device,
 * virtio-net-pci,netdev=n<i>[,mac=<mac>], into dev (VM_NIC_STR each).
 */
void	vm_nic_words(const struct vm_nic *n, char *nd, size_t ndn, char *dev,
	    size_t devn);
/*
 * Does v, qemu's comma parts, name an id of the tool's NICs', an id= or
 * netdev= part n<digits>?  1 or 0.  A start refuses one in a word of
 * the user's (vm_conf.c); the update's fill renames an old YAML's.
 */
int	vm_nic_id(const char *v);
/*
 * The value of v's comma part key (with its '='), a YAML word of qemu's,
 * into b (n bytes): 1, or 0 when v has none or it does not fit; b NULL,
 * 1 when v has one, of any length.
 */
int	vm_part(const char *v, const char *key, char *b, size_t n);
/*
 * A free address on the bridge b, m every guest's YAML as read (n of
 * them, each its address there, vm_br_addr_get), top the last one given
 * (0: none): the first free past the highest taken and top, else the
 * lowest free, so a removed VM's address comes back last.  Host order;
 * 0, none free.
 */
uint32_t	vm_br_pick(const struct net_nat_br *b, const struct vm_map *m,
		    size_t n, uint32_t top);
/*
 * The last address vm_br_next gave on a bridge, VM_BR_TOP its name
 * (root's), host order; 0 when none is kept.
 */
#define VM_BR_TOP	VM_DIR "/.top-%s"
/*
 * Every VM's and every container's YAML (vm_image.c), one pool of MACs
 * and bridge addresses for both: the YAMLs' text, and the MACs given
 * since, one text to search (b, n bytes); each YAML as read (m, nm of
 * them).  vm_text_load: 0, or -1 said (a YAML not read refuses: its
 * address would be given again).
 */
struct vm_text {
	char		*b;
	size_t		 n;
	struct vm_map	*m;
	size_t		 nm;
	size_t		 nct;		/* m's after the VMs': root's cts */
	size_t		 nuser;		/* m's last, a user's records (vmnat's) */
};
int	vm_text_load(struct vm_text *t);
/*
 * vm_text_load's, with skip: a YAML not read or not parsed left out and
 * said (vmnat's forwards: one guest's broken YAML keeps no other's).
 * The VMs', root's containers', then a user's containers' records
 * (CT_NAT_DIR, vmnat's): one pool of MACs, addresses and ports.
 */
int	vm_text_read(struct vm_text *t, int skip);
void	vm_text_free(struct vm_text *t);
/*
 * name's MAC into mac: its sha256's first bytes, or its tries' ("#1",
 * ...) when t has the one before; added to t.  0, or -1 said.
 */
int	vm_mac_new(struct vm_text *t, const char *name, char mac[VM_MAC_STR]);
/*
 * A free address on the bridge b (vm_br_pick of t's maps and
 * VM_BR_TOP's) into *a, as text in addr (n bytes), kept in VM_BR_TOP.
 * The caller holds vm_lock.  0, or -1 said.
 */
int	vm_br_next(const struct net_nat_br *b, struct vm_text *t,
	    uint32_t *a, char *addr, size_t n);
/*
 * A new NIC on net (lan0, a bridge of vm_brs, or user) into n: a MAC of
 * t's pool (seed's, vm_mac_new), on a bridge a free address there
 * (vm_br_next); lan0's and user's lan (NULL: dhcp).  The caller holds
 * vm_lock.  0, or -1 said.
 */
int	vm_nic_new(struct vm_text *t, const char *seed, const char *net,
	    const struct ct_lan *lan, struct vm_nic *n);
/*
 * The seed's words for m's NICs on vm_brs, in vm_brs' order, into s
 * (VM_BRS of them): each its MAC and its address with the subnet's
 * bits; the first on a full or guest bridge its gateway (the bridge's)
 * and that again its resolver (swmtool vmnat sends its 53 on to the
 * host's); the rest neither, an isolated bridge's never.  How many; -1
 * with why, m's NICs refused (vm_nics).
 */
struct vm_nat_seed {
	char	mac[VM_MAC_STR];
	char	addr[20];		/* a.b.c.d/nn */
	char	gw[16];			/* "" none */
	char	dns[16];		/* "" none */
};
int	vm_nat_seed(const struct vm_map *m, struct vm_nat_seed s[VM_BRS],
	    char *why, size_t len);
/*
 * s's words for a NIC of MAC mac (NULL: s's own kept) at address a (host
 * order) on the bridge b: a/VM_BR_BITS; with route, b's gateway its
 * gateway and resolver, else none.
 */
void	vm_nat_seed_set(struct vm_nat_seed *s, const struct net_nat_br *b,
	    const char *mac, uint32_t a, int route);
/*
 * A guest's port forwards (vm_nic.c, vm_fwd.c), a VM's and a
 * container's: its YAML's VM_FWD_KEY, a list of proto:host:guest (tcp or
 * udp, ports 1 to 65535), to its forwards' address (vm_fwd_addr_get);
 * vmnat lays them.
 * VM_FWD_MAX, the box's, every guest's.
 */
#define VM_FWD_KEY	"forward"
#define VM_FWD_WHY	"a forward: a full or guest bridge's guest's alone"
#define VM_FWD_MAX	64
#define VMNAT_SERVICE	"/var/service/vmnat"	/* told by its 'h' */
struct net_nat_fwd;
struct sv_kind;
/*
 * s as a forward into f (its address 0).  0, or -1; a host port the box's
 * own (vm_fwd_reserved) refused.
 */
int	vm_fwd_parse(const char *s, struct net_nat_fwd *f);
/*
 * proto's host port p one of the box's own services', its DNAT never a
 * forward's whatever listens at the time: sshd's 22, DNS's 53, DHCP's 67
 * and 68, NTP's 123, DHCPv6's 546 and 547.  1, or 0.
 */
int	vm_fwd_reserved(uint8_t proto, uint16_t p);
/* a and b on one port of the host's: one protocol, one port.  1, or 0. */
int	vm_fwd_same(const struct net_nat_fwd *a, const struct net_nat_fwd *b);
/*
 * v's n words, forwards or addresses, as list says them, into b:
 * a,b,... or "-".
 */
void	vm_join(char *const *v, size_t n, char *b, size_t len);
/*
 * Every guest's forwards in t, at most max, into f: one of a guest with
 * no forwards' address, not a forward, or on a host port one before took,
 * skipped and said.  How many.
 */
size_t	vm_fwds(const struct vm_text *t, struct net_nat_fwd *f, size_t max);
/*
 * Each guest's pins (net_nat_bridge_pin) from the YAMLs t holds, into p
 * (max of them): a VM's, one a NIC on a bridge (vm_nics), its MAC and
 * its tap's name, on a bridge of vm_brs its address there too, on lan0
 * none; a container's NIC on a bridge of vm_brs, its MAC, its address
 * and its port's name (CT_VETH_HOST of its NIC's number).  A container's
 * NIC on a bridge of vm_brs with no address there has none; a guest not
 * well formed, at an address or with a MAC a pin before has, is skipped
 * and said.  How many.
 */
struct net_nat_pin;
size_t	vm_pins(const struct vm_text *t, struct net_nat_pin *p, size_t max);
/* p's n pins: one at address a?  1 or 0. */
int	vm_pin_taken(const struct net_nat_pin *p, size_t n, uint32_t a);
/* p's n pins: one with MAC mac?  1 or 0. */
int	vm_pin_mac_taken(const struct net_nat_pin *p, size_t n,
	    const uint8_t *mac);
/*
 * The host's own socket on proto's port p (/proc/net's tables): a TCP
 * one listening, a UDP one bound, IPv4 or IPv6.  1, 0, or -1 said.
 */
int	vm_fwd_listened(uint8_t proto, uint16_t p);
/* vmnat told to lay the forwards again: its service's 'h', or said. */
void	vm_fwd_tell(void);
/*
 * vmnat told to read the YAMLs again (its HUP): a new guest's pin and
 * forwards.  0, or -1 when it is not running (its start reads them).
 */
int	vm_nat_hup(void);
/*
 * k's name with what vmnat lays in its YAML, a forward or an address on
 * a bridge of vm_brs (its pin): 1, or 0.
 */
int	vm_nat_had(const struct sv_kind *k, const char *name);
/*
 * swmtool vm port and ct port: k's name's forward s added (add) or
 * removed, its YAML written again, vmnat told.  Refused: no forwards'
 * address (vm_fwd_addr_get: none on vmfull0 or vmguest0), a host port
 * another forward has or the host listens on.  A user's (ask not NULL): no
 * guests' lock, none of those checks; ask, vmnat's, with the forwards as
 * they will be, before the write.  0, 1 said, or 2 (not a forward).
 */
struct vm_map;
int	vm_port(const struct sv_kind *k, const char *name, int add,
	    const char *s, int (*ask)(const char *, const struct vm_map *));

/*
 * s, n bytes, an address on the bridge b a guest may have, into *a: 1,
 * or 0.
 */
int	vm_br_addr_of(const struct net_nat_br *b, const char *s, size_t n,
	    uint32_t *a);
/*
 * m's address on the bridge b, one of its subnet a guest may have, into
 * *a: its NIC's there (VM_NIC_KEY), a VM's or a container's.  1; 0,
 * none; -1, its NICs refused.
 */
int	vm_br_addr_get(const struct vm_map *m, const struct net_nat_br *b,
	    uint32_t *a);
/*
 * m's forwards' address into *a: its vmfull0 address, else its
 * vmguest0 one; never an isolated bridge's.  1; 0, none; -1, a key not
 * one such address.
 */
int	vm_fwd_addr_get(const struct vm_map *m, uint32_t *a);
/*
 * m's address on its first bridge of vm_brs, a.b.c.d, as vm_nat_seed
 * reads it, into s (n bytes).  1; 0, none: no NIC there, or its words
 * refused.
 */
int	vm_nat_addr(const struct vm_map *m, char *s, size_t n);

/*
 * swmtool vm image build <os> [options] (vm_image.c): argv the OS and
 * its options, each OS its builder's; void, vm_image_void.c's, argv
 * its options alone; a recipe, vm_image_fedora.c's (below).  0, 1, or
 * 2 (usage).
 */
int	vm_image_build(int argc, char **argv);
int	vm_image_build_void(int argc, char **argv);

/* path's sha256 in hex (vm_image.c).  0, or -1 said. */
int	vm_image_sha256(const char *path, char hex[SHA256_HEX]);

/*
 * A build's end (vm_image.c): refused when dir/<image>.qcow2 is there,
 * or disk's header names a file past it (vm_qcow2_head: a backing file,
 * an external data file), which every VM of the image would read.  Then
 * disk's sha256 as dir/<image>.sha256, yaml (NULL: none) and "seed:
 * VM_SEED_BRS" as dir/<image>.yaml, both 0444; dir/<image>.log 0444 when
 * there; then disk 0444, renamed dir/<image>.qcow2, never over one
 * there: there, the image is whole.  disk in dir's file system.  0, or
 * -1 said.
 */
int	vm_image_seal(const char *dir, const char *image, const char *disk,
	    const char *yaml);

/*
 * A qcow2's header at fd (vm_deps.c): its backing file's name into
 * backing (n bytes), "" when none; *data 1 when its data is in an
 * external file; its virtual size, bytes, into *size.  0, or -1: not a
 * qcow2, or a name past n.
 */
#define QCOW2_MAGIC	"QFI\xfb"
#define QCOW2_HEAD_V2	72		/* version 2's header, its bytes */
#define QCOW2_HEAD	80		/* to version 3's features */
#define QCOW2_DATA_FILE	(1ULL << 2)	/* an incompatible feature */
int	vm_qcow2_head(int fd, char *backing, size_t n, int *data,
	    uint64_t *size);

/* secs as its two largest units: 45s, 12m, 3h4m, 2d5h (vm_fmt.c). */
void	vm_uptime_str(char *b, size_t n, time_t secs);

/*
 * swmtool vm top's numbers and its screen (vm_fmt.c): no reads, no
 * clock; vm_top.c reads and draws.
 */

/* One row's values; -1 is none, said "-". */
struct vt_view {
	const char	*name;
	enum vm_state	 state;
	int64_t		 cpu10;		/* CPU%, tenths */
	int64_t		 mem;		/* bytes: a VM's RSS, a container's */
	int64_t		 rd;		/* disk reads, bytes a second */
	int64_t		 wr;		/* disk writes, bytes a second */
	int64_t		 rx;		/* net, the guest's in, bytes a second */
	int64_t		 tx;		/* net, the guest's out, bytes a second */
	int64_t		 up;		/* uptime, seconds */
};

/*
 * /proc/<pid>/stat, len bytes: utime and stime summed into *cpu and
 * starttime into *start, clock ticks.  0, or -1.
 */
int	vt_proc_stat(const char *buf, size_t len, uint64_t *cpu,
	    uint64_t *start);

/* /proc/<pid>/status, len bytes: VmRSS into *rss, bytes.  0, or -1. */
int	vt_proc_rss(const char *buf, size_t len, uint64_t *rss);

/*
 * A cgroup's cpu.stat, len bytes: usage_usec into *usec.  Its io.stat:
 * every device's rbytes and wbytes summed into *rd and *wr, its last
 * line whole.  0, or -1.
 */
int	vt_cg_cpu(const char *buf, size_t len, uint64_t *usec);
int	vt_cg_io(const char *buf, size_t len, uint64_t *rd, uint64_t *wr);

/* CPU% in tenths: cpu ticks from c0 at ms0 to c1 at ms1.  -1: none. */
int64_t	vt_cpu10(uint64_t c0, int64_t ms0, uint64_t c1, int64_t ms1,
	    long hz);

/* Bytes a second: a counter from b0 at ms0 to b1 at ms1.  -1: none. */
int64_t	vt_rate(uint64_t b0, int64_t ms0, uint64_t b1, int64_t ms1);

/* Seconds up: started at start ticks after boot, now boot_ms.  -1: none. */
int64_t	vt_uptime(uint64_t start, int64_t boot_ms, long hz);

/*
 * /proc/<pid>/fdinfo/<fd> of a /dev/net/tun fd, len bytes: its "iff:"
 * interface into ifn (n bytes).  0, or -1: none, or not a name.
 */
#define VT_IFNAME_MAX	16	/* IFNAMSIZ */
int	vt_fdinfo_iff(const char *buf, size_t len, char *ifn, size_t n);

/*
 * path's bytes into b (n), NUL ended.  Its length, or -1: unread, or past
 * n - 1 bytes (errno EFBIG) (vm_net.c).
 */
ssize_t	vt_slurp(const char *path, char *b, size_t n);

/*
 * A guest's links (a VM's taps, a container's veths): how many, their
 * ifindexes ascending.
 */
#define VT_TAP_MAX	32		/* a guest's links counted */
struct vt_taps {
	int32_t	n;
	int32_t	ifx[VT_TAP_MAX];
};

/*
 * pid's taps under proc and sys (/proc, /sys): its /dev/net/tun fds'
 * interfaces, each once, into *t, their counters summed as the guest
 * sees them, *rx the taps' tx_bytes, *tx their rx_bytes.  The taps
 * counted (0: none), or -1: pid's fds not read (vm_net.c).
 */
int	vt_net(const char *proc, const char *sys, pid_t pid,
	    struct vt_taps *t, uint64_t *rx, uint64_t *tx);

/*
 * The host's link ifn under sys added to *t, its counters to *rx and *tx
 * as the guest sees them; a link already there, nothing.  0, or -1: gone
 * or no room.  vt_net's for each tap, a container's for each veth.
 */
int	vt_net_if(const char *sys, const char *ifn, struct vt_taps *t,
	    uint64_t *rx, uint64_t *tx);

/* 1: a and b the same taps, one at least, by ifindex; else 0. */
int	vt_taps_same(const struct vt_taps *a, const struct vt_taps *b);

/* A size, or "-" when < 0: humanize_number's, B K M G, in 4 places. */
void	vt_size_str(char *b, size_t n, int64_t v);

/* The header's labels, or a row, in b (n bytes); the name namew wide. */
void	vt_header(char *b, size_t n, int namew, const char *mem);
void	vt_row(char *b, size_t n, const struct vt_view *v, int namew);

/* The first row shown, sel in view: n rows, avail lines for them. */
int	vt_scroll(int sel, int top, int n, int avail);

/*
 * One frame: the cursor home, the header, the rows from top (sel's
 * reversed), the status line last, each line cut to cols and cleared to
 * its end, then the screen cleared below.  Into out (cap bytes); its
 * length, or -1 when cap is short.
 */
ssize_t	vt_screen(char *out, size_t cap, const struct vt_view *v, int n,
	    int sel, int top, int cols, int lines, const char *mem,
	    const char *status);

/* vt_screen's room for a cols by lines screen. */
size_t	vt_screen_cap(int cols, int lines);

/*
 * A key from the terminal's bytes, one at a time, now its time in ms:
 * the byte, VT_KEY_UP or VT_KEY_DOWN (an arrow's sequence), or 0 (a
 * sequence's byte, or one dropped).  An Esc no byte follows within
 * VT_ESC_MS, or one followed by a byte no sequence starts with, is
 * dropped, that byte a key of its own; a sequence not an arrow, whole.
 */
#define VT_ESC_MS	100
#define VT_KEY_UP	(-1)
#define VT_KEY_DOWN	(-2)
enum vt_esc_st {
	VT_ESC_NONE = 0,
	VT_ESC_ESC,		/* Esc */
	VT_ESC_CSI,		/* Esc [, its parameters */
	VT_ESC_SS3		/* Esc O */
};
struct vt_esc {
	enum vt_esc_st	 st;
	int64_t		 at;	/* its last byte, ms */
};
int	vt_key(struct vt_esc *e, unsigned char c, int64_t now);

/*
 * A guest's numbers, one scan: what a kind's sample reads (vm_top.c's
 * reader).  cpu in its kind's cpu_hz a second; start, its starttime in
 * clock ticks after boot; mem, bytes; the disk's totals when disk (a
 * VM's come by QMP instead).  Each read or not: proc for cpu and start,
 * memr for mem.
 */
struct vt_stats {
	int32_t		proc;		/* cpu and start read */
	int32_t		memr;		/* mem read */
	int32_t		disk;		/* rd and wr read */
	uint64_t	cpu;
	uint64_t	start;
	uint64_t	mem;
	uint64_t	rd, wr;		/* the disk's bytes */
	struct vt_taps	taps;		/* its links */
	uint64_t	nrx, ntx;	/* their bytes, the guest's in and out */
};

/* A kind's cpu_hz: the clock's ticks (a process's), or microseconds. */
#define VT_HZ_TICKS	0
#define VT_USEC_S	1000000

/*
 * One top over a kind of guest: its service kind (sv.h: its names,
 * states and console), its numbers (sample, cpu in cpu_hz a second),
 * its actions; the memory column's label; qmp, the disk by QMP (a
 * VM's).
 */
struct sv_kind;
#define VT_NAME_MAX	(VM_USER_MAX + 1 + VM_NAME_MAX)	/* [user/]name */
struct vt_name {
	char	s[VT_NAME_MAX + 1];
};
struct vt_kind {
	const struct sv_kind	*sv;
	const char		*mem;
	int			 qmp;
	long			 cpu_hz;
	void			(*sample)(const char *, pid_t,
				    struct vt_stats *);
	int			(*start)(const char *, int);
	int			(*stop)(const char *);
	int			(*restart)(const char *);
	/*
	 * The rows and their states, the console: NULL, sv's own (sv_scan,
	 * sv_state, sv_console); else the kind's, its rows' names up to
	 * VT_NAME_MAX (ct top -a's, a user's container "user/name").
	 */
	int			(*scan)(struct vt_name **);
	enum vm_state		(*state)(const char *, pid_t *, time_t *);
	int			(*console)(const char *);
};

/*
 * pid's /proc/<pid>/stat: its CPU time (utime + stime) into *cpu and its
 * starttime into *start, clock ticks.  0, or -1 (vm_net.c).
 */
int	vt_pid_stat(pid_t pid, uint64_t *cpu, uint64_t *start);

/* A kind's top on this terminal (vm_top.c); vm top's is vm_top. */
int	vt_top(const struct vt_kind *k);

/* swmtool vm top: the VMs' rows, a second apart (vm_top.c). */
int	vm_top(void);

/*
 * swmtool vm image build <recipe>: a base image, its OS's unattended net
 * install under a temporary qemu (vm_image_fedora.c) from its recipe
 * (vm_recipe.c), sealed by vm_image_seal into VM_IMAGES: .log the
 * install's console, .yaml the qemu options the OS needs past what
 * swmtool vm create writes.  A VM's boot reads its seed, vm_image.c's
 * (vm_image_fedora/swmseed.sh).
 */
#define VMI_DONE	"swm-image: done"	/* the kickstart's last word */

struct vmi_recipe {
	const char		*name;		/* the image's: fedora-45 */
	const char		*release;	/* 45 */
	const char		*tree;		/* the release's .../x86_64 */
	const char		*checksum;	/* its signed CHECKSUM, in tree */
	const char		*iso;		/* the netinst CHECKSUM names */
	const char		*iso_sha256;	/* pinned, each */
	const char		*kernel_sha256;	/* os/images/pxeboot/vmlinuz */
	const char		*initrd_sha256;	/* .../initrd.img */
	const char		*stage2_sha256;	/* os/images/install.img */
	const unsigned char	*keyring;	/* gpgv's: the release's key */
	const size_t		*keyring_len;
	const unsigned char	*key_asc;	/* the same key, armored: rpm's */
	const size_t		*key_asc_len;
	const char		*size;		/* the disk's, qemu-img's */
};

/* vm_image_fedora/'s files, baked in (installer/Makefile's vm_files.c). */
extern const unsigned char	vmi_swmseed_sh[], vmi_swmseed_service[],
				vmi_swmseed_update_service[],
				vmi_fedora_45_gpg[], vmi_fedora_45_asc[];
extern const size_t		vmi_swmseed_sh_len, vmi_swmseed_service_len,
				vmi_swmseed_update_service_len,
				vmi_fedora_45_gpg_len, vmi_fedora_45_asc_len;

/* name's recipe, or NULL. */
const struct vmi_recipe	*vmi_recipe(const char *name);

/* r's kickstart, its length in *len: malloc'd, or NULL. */
char	*vmi_ks(const struct vmi_recipe *r, size_t *len);

/* r's YAML fragment, malloc'd, or NULL. */
char	*vmi_yaml(const struct vmi_recipe *r);

/*
 * One HTTP request read from in, VMI_REQ_MAX bytes and ms at most: a GET
 * of /<path>, one of npaths paths (a ?query after it dropped: OpenBSD's
 * installer adds one), answered on out with dir/<path> streamed, its
 * Content-Length its size; anything else 404.  0 served,
 * 1 404, -1 a write failed or the file ended short.
 */
int	vmi_serve(int in, int out, const char *dir, const char *const *paths,
	    int npaths, int ms);

/*
 * A CHECKSUM's text, len bytes: name's one "SHA256 (name) = <hex>" line's
 * hex in hex.  0, or -1: none, two, or not hex.
 */
int	vmi_sum(const char *buf, size_t len, const char *name,
	    char hex[SHA256_HEX]);

/*
 * sumfile checked by gpgv against keyring (GNUPGHOME home), its signed
 * text read for name's sha256 (vmi_sum).  0, or -1 with why in err.
 */
int	vmi_signed_sum(const char *gpgv, const char *keyring,
	    const char *sumfile, const char *home, const char *name,
	    char hex[SHA256_HEX], char *err, size_t errlen);

/* path's sha256 want, the recipe's pin.  0, or -1 with why in err. */
int	vmi_pin(const char *path, const char *want, char *err, size_t errlen);

/*
 * swmtool vm image build <recipe> [--dir DIR] (vm_image_fedora.c), argv
 * the recipe and its options; swmtool vm image serve <dir> <path>...,
 * guestfwd's command (vmi_serve).  0, 1, or 2 (usage).
 */
int	vm_image_build_fedora(int argc, char **argv);
int	vm_image_serve(const char *dir, const char *const *paths, int npaths);

/*
 * A builder's pieces (vm_image_fedora.c), each builder's: its work dir's
 * paths VMB_PATH at most, dir's and swmtool's VMB_DIR; a signal to the
 * build sets vmb_quit.
 */
#define VMB_DIR		256			/* dir's, and swmtool's, path */
#define VMB_PATH	512			/* a path in it */
#define VMB_KILL_S	5			/* SIGTERM to SIGKILL */
extern volatile sig_atomic_t	vmb_quit;

/*
 * argv started, its own process group, stdin in (-1: /dev/null), stdout
 * out (-1: /dev/null).  Its pid, or -1 said.
 */
pid_t	vmb_spawn(const char *const argv[], int in, int out);

/*
 * pid waited for, timeout_s at most (or a signal to this one): then
 * SIGTERM, SIGKILL VMB_KILL_S after, said with what (vmb_reap).  Its
 * exit status, or -1.
 */
int	vmb_wait(pid_t pid, const char *what, int timeout_s);

/*
 * pid waited for by a pidfd, its status into *st.  A signal to this one
 * (vmb_quit), or timeout_s gone (0: never), sends it sig, once, said
 * with what (NULL: unsaid), and SIGKILL kill_s after (0: never).  No
 * signal is lost: SIGINT, SIGTERM and SIGHUP are held but in ppoll.  0
 * when it exited unsent, 1 when sent; -1 said, it killed and reaped.
 */
int	vmb_reap(pid_t pid, const char *what, int timeout_s, int sig,
	    int kill_s, int *st);

/* argv run (vmb_spawn, stdin /dev/null), waited for (vmb_wait). */
int	vmb_run(const char *const argv[], int timeout_s);

/* url into path, by curl over HTTPS alone.  0, or -1 said. */
int	vmb_fetch(const char *url, const char *path);

/* path's sha256 want.  0, or -1 said. */
int	vmb_sum_is(const char *path, const char *want);

/* n bytes of b to path, mode, new.  0, or -1 said. */
int	vmb_put(const char *path, const void *b, size_t n, mode_t mode);

/* A word qemu's options take whole: no comma, no blank, no quote.  1/0. */
int	vmb_word_ok(const char *s);

/* The work's paths: w/<file>, into b (n bytes).  b. */
char	*vmb_at(char *b, size_t n, const char *w, const char *file);

/*
 * A build: work(arg, w, self) in dir's .<name>.XXXXXX/w by a child, as
 * the build range's root when root runs it (vm_become_range; kvm: with
 * /dev/kvm and vm_kvm's group, either missing refused before anything
 * is made), dir root's still, self swmtool's path; then w/console.log
 * as dir/<name>.log and, the work done, the step "Writing", and
 * vm_image_seal of w/disk.qcow2 with yaml.  0, or 1 said.
 */
int	vmb_build(const char *name, const char *dir_arg, int kvm,
	    int (*work)(const void *, const char *, const char *),
	    const void *arg, const char *yaml);

/*
 * vmb_build's work, no KVM, its root directory the image: w/root, back
 * to root's with w, taken by take(wfd, dir, name, uid, gid) (uid and gid
 * the build range's first) in place of the disk's seal: swmtool ct's
 * images (ct_image.c), built by root alone.  0, or 1 said.
 */
int	vmb_build_root(const char *name, const char *dir_arg,
	    int (*work)(const void *, const char *, const char *),
	    const void *arg, int (*take)(int, const char *, const char *,
	    uid_t, gid_t));

/*
 * swmtool vm image build openbsd-8.0 [--dir DIR] (vm_image_openbsd.c):
 * OpenBSD 8.0's sets fetched and checked by its signify key, an ISO of
 * its bsd.rd, its autoinstall under UEFI, one prep boot.  0, 1, or 2.
 */
int	vm_image_build_openbsd(int argc, char **argv);

/*
 * openbsd-8.0's pieces, no build run (vm_recipe_openbsd.c).  VMO_FILES
 * the files fetched from VMO_MIRROR, each checked against SHA256.sig;
 * the HTTP tree the install reads is www/<VMO_SETS>/ and www/install.conf.
 */
#define VMO_NAME	"openbsd-8.0"
#define VMO_MIRROR	"https://cdn.openbsd.org/pub/OpenBSD/8.0/amd64"
#define VMO_SETS	"pub/OpenBSD/8.0/amd64"
#define VMO_DISK	"12G"
#define VMO_FIRMWARE	"/usr/share/qemu/firmware/60-edk2-x86_64.json"
#define VMO_PROMPT	"(I)nstall, (U)pgrade, (A)utoinstall or (S)hell? "
#define VMO_NFILES	10
extern const char *const	vmo_files[VMO_NFILES];

/* vm_image_openbsd/'s files, baked in (installer/Makefile's vm_files.c). */
extern const unsigned char	vmi_openbsd_80_base_pub[],
				vmi_swmseed_openbsd_sh[];
extern const size_t		vmi_openbsd_80_base_pub_len,
				vmi_swmseed_openbsd_sh_len;

/*
 * The install's answers, root's ssh key rootkey (one line): malloc'd,
 * or NULL.
 */
char	*vmo_install_conf(const char *rootkey);

/* disklabel's template, the install's: /, swap, /home last. */
extern const char	vmo_disklabel[];

/*
 * The sets' directory's files the install reads (VMO_SETS/): served,
 * and index.txt's.
 */
#define VMO_NTREE	9
extern const char *const	vmo_tree[VMO_NTREE];

/* index.txt, vmo_tree's files: malloc'd, or NULL. */
char	*vmo_index(void);

/*
 * The paths guestfwd's swmtool vm image serve serves, the HTTP tree's,
 * a blank between each: install.conf, disklabel, vmo_tree's under
 * VMO_SETS.  Malloc'd, or NULL.
 */
char	*vmo_served(void);

/*
 * The ISO's tree under the work dir: each fetched file (sets/<[0]>)
 * linked at [1]; efi/ is efi.img's tree.
 */
#define VMO_NISO	5
extern const char *const	vmo_iso[VMO_NISO][2];

/* The ISO's /etc/boot.conf: com0, bsd.rd. */
extern const char	vmo_boot_conf[];

/*
 * The signed SHA256.sig at sig checked against the signify key at pub,
 * then VMO_FILES' sums from it into hex.  0, or -1 with why in err.
 */
int	vmo_sums(const char *pub, const char *sig,
	    char hex[VMO_NFILES][SHA256_HEX], char *err, size_t errlen);

/* The prompt's matcher: bytes fed as they come, a prompt across two. */
struct vmo_match {
	char	b[2 * sizeof(VMO_PROMPT)];
	size_t	n;
};

/* n bytes of buf fed to m.  1 when VMO_PROMPT is whole in them, or 0. */
int	vmo_match(struct vmo_match *m, const char *buf, size_t n);

/*
 * The firmware's JSON (json, n bytes), qemu's description of OVMF: its
 * executable's filename into code, its nvram-template's into vars (each
 * VMB_PATH).  0, or -1: not there, or not a word qemu takes whole.
 */
int	vmo_firmware(const char *json, size_t n, char code[VMB_PATH],
	    char vars[VMB_PATH]);

/*
 * The image's YAML: UEFI, code read-only and a VM's own vars from the
 * template vars (create's copy), the console a serial port, no VGA, a
 * virtio RNG.  Malloc'd, or NULL.
 */
char	*vmo_yaml(const char *code, const char *vars);

/*
 * What swmtool vm image build, create, clone and start need of the host
 * (vm_deps.c): root, then each program (on PATH) or file (absolute) of
 * the command's need list; a missing one's Void package said with the
 * command that installs it.  No package is installed.
 */
extern const char *const	vm_need_void[], *const vm_need_fedora[],
				*const vm_need_openbsd[], *const vm_need_disk[];

/*
 * need's missing packages, programs looked up in path's dirs, files
 * under root ("": /): "vm: missing <pkgs>; xbps-install -S <pkgs>" into
 * b (n bytes), "" when none.  How many packages.
 */
int	vm_missing(const char *const *need, const char *path, const char *root,
	    char *b, size_t n);

/* vm_missing on PATH and /, its line on stderr.  0, or -1 said. */
int	vm_need(const char *const *need);

/* Root, or "<kind>: needs root" on stderr (vm, ct).  0, or -1. */
int	vm_root(const char *kind);

/*
 * dir made when missing, each new part 0755 (umask 022), none reached
 * through a link (mkdir_beneath).  0, or -1 said.
 */
int	vm_mkdir(const char *dir);

/*
 * This process uid's and gid's, for good, kvm its one other group
 * (vm_kvm): a VM's qemu, and the qemu-img of its disk (vm.c).  0, or -1
 * said.
 */
int	vm_become(uid_t uid, gid_t gid);

/*
 * The build range: subordinate ids every build's work runs as
 * (vmb_build), its own line in /etc/subuid and /etc/subgid, no
 * account's.  byol's fill lays it (fill byol-vm-range).  It lies wholly
 * in [VM_RANGE_FLOOR, VM_RANGE_TOP): past system and login ids, below
 * every uid scrotwmos fixes, the sessions' and their services'.
 */
#define VM_RANGE	"scrotwmos-build"
#define VM_RANGE_IDS	65536UL		/* mapped, from its start */
#define VM_RANGE_KVM	VM_RANGE_IDS	/* kvm's gid in its namespace */
#define VM_RANGE_FLOOR	100000UL
#define VM_RANGE_TOP	((unsigned long)GFXVM_GFX_UID_BASE)
#define VM_SUBID_MAX	65536		/* a subuid or subgid file's bytes */

/*
 * buf, len bytes, a subordinate id file's words (name:start:count
 * lines; blank lines, # comments and CRs skipped): the range's start
 * into *start, 0 when it has none (vm_deps.c).  With none, the lowest
 * VM_RANGE_IDS aligned start whose VM_RANGE_IDS ids meet no line and
 * lie in the window into *next.  Over VM_SUBID_MAX bytes, a line not
 * name:start:count, the range twice, short of VM_RANGE_IDS, out of the
 * window or meeting another line, or no start free: -1, why in err.
 * Else 0.
 */
int	vm_range_scan(const char *buf, size_t len, unsigned long *start,
	    unsigned long *next, char *err, size_t errlen);

/*
 * id no account's (/etc/passwd, /etc/group) and on no line of
 * /etc/subuid's or /etc/subgid's (vm_range.c): a uid the tree runs a
 * process as, what its name.  0, or -1 said.
 */
int	vm_id_free(unsigned long id, const char *what);

/*
 * The range's first uid and gid (vm_range.c): no uid of /etc/passwd's
 * in it, no gid of /etc/group's.  0, or -1 said, with its fix.
 */
int	vm_range(uid_t *uid, gid_t *gid);

/* The kvm group's gid, not 0 (root's group).  0, or -1 said. */
int	vm_kvm(gid_t *gid);

/*
 * This process root of a user and a pid namespace of its own, its ids
 * VM_RANGE_IDS from uid and gid, no new privileges, no write but
 * beneath w and to /dev/null (Landlock), vm_range.c.  kvm, when not
 * NULL, vm_kvm's gid: its one group too, as VM_RANGE_KVM, and
 * /dev/kvm's writes and ioctls.  Its environment PATH, HOME and TMPDIR
 * w, LANG C alone.  0 in the namespace's pid 1; this process exits
 * with its status.  -1 said.
 */
int	vm_become_range(uid_t uid, gid_t gid, const gid_t *kvm,
	    const char *w);
/* An extent of a namespace's map: n ids from in, the host's from out. */
struct vm_id_ext {
	unsigned long	in, out, n;
};
/*
 * A map into fd, a /proc/<pid>/uid_map or gid_map open to write (vm_range.c):
 * "0 base VM_RANGE_IDS", then x's extent when x is not NULL, in one
 * write, as the kernel takes a map.  0, or -1 (errno).
 */
int	vm_id_map(int fd, unsigned long base, const struct vm_id_ext *x);
/*
 * This process the root of a user namespace of its own over two ranges,
 * from mapped at 0 and to at VM_RANGE_IDS (uids and gids alike), its
 * groups none, no new privileges: a copy from one range into the other,
 * as neither host root nor anyone the ranges' files do not let in.  0,
 * or -1 said.
 */
int	vm_become_ranges(unsigned long from, unsigned long to);

int	cmd_vm(int argc, char **argv);
/* swmtool lan0-link: byol's lan0 follows its NIC's carrier (lan0_link.c). */
int	cmd_lan0_link(int argc, char **argv);
/* swmtool vmnat: byol's NAT bridge for its VMs, laid each boot (vmnat.c). */
int	cmd_vmnat(int argc, char **argv);

#endif /* SWMTOOL_VM_H */
