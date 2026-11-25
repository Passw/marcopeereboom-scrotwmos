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

#ifndef SWMTOOL_CT_H
#define SWMTOOL_CT_H

#include "installer/sv.h"
#include "lib/libdigest/sha256.h"
#include <net/if.h>

#include <sys/stat.h>

#include <stdio.h>
#include <time.h>

/*
 * byol's containers (swmtool ct, doc/design-byol-containers.md): a Void
 * root, CT_DIR/<name>/, run headless as a runit service, its root uid 0
 * of a user namespace over a range of its own: CT_RANGE_IDS subordinate
 * ids, the ct user's line ct:<start>:CT_RANGE_IDS in /etc/subuid and
 * /etc/subgid.  The root's owner is its range's first uid and gid.
 */
#define CT_DIR		"/var/lib/scrotwmos/ct"	/* <name>.yaml, <name>/ */
/*
 * A container's root, CT_DIR/<name>/root, its range's, in a wrapper,
 * CT_DIR/<name>: root's, its group the range's first gid, CT_WRAP_MODE.
 * The range's own processes (pid 1 maps that gid) reach the root; no
 * other user of the host does, so a setuid file the container laid is
 * no host user's to run.
 */
#define CT_ROOT		"root"
/*
 * Rootless (doc/design-byol-containers.md, "Rootless"): a user root
 * allowed (ct allow) has a record, CT_USERS/<user>.yaml, root's, 0644,
 * and a place, CT_USERS/<user>/, root's, 0711: its roots/ root's, 0711,
 * each <name> a wrapper, root's, its group the range's, CT_WRAP_MODE,
 * CT_ROOT in it the range's; its ct/ the user's, 0700 (YAMLs, seeds,
 * passwords, the services).  Their runs, sockets and cgroups apart from
 * root's containers' and keyed by uid.
 */
#define CT_USERS	"/var/lib/scrotwmos/ct-users"
#define CT_USERS_RUN	"/run/ct-users"		/* <user>/, the user's */
#define CT_USERS_CG	"/sys/fs/cgroup/scrotwmos-ct-users"	/* <uid>/ */
#define CT_USERS_SV	"runsvdir-"		/* /etc/sv/runsvdir-<user> */
#define CT_PLACE_MODE	0711
/*
 * The place helper (ct_user.c), root's runit service CT_PLACE_SVC:
 * copy and shift a user's root, on CT_PLACE_SOCK, 0666, the peer's uid
 * its one check.  Its limits are its own safety's, no quota: a request
 * whole in CT_PLACE_DEADLINE_S, CT_PLACE_CONNS connections and
 * CT_PLACE_RATE requests a minute per uid.
 */
#define CT_PLACE_SVC	"ctplace"	/* not ct-*: root's containers' */
#define CT_PLACE_SOCK	"/run/ct-place.sock"
#define CT_PLACE_DEADLINE_S	10
#define CT_PLACE_CONNS	4
#define CT_PLACE_RATE	30
#define CT_PLACE_MAGIC	0x73776d70U		/* "swmp" */
enum ct_place_op {
	CT_PLACE_CREATE = 1,		/* image name: roots/<name> made */
	CT_PLACE_CLONE,			/* src's root copied to roots/<name> */
	CT_PLACE_RM			/* roots/<name> gone, its range retired */
};
/*
 * One request, fixed size, then one answer, then the close.  image: a
 * create's image, a clone's source container; a rm's none.  disk: a
 * create's limit, bytes (its size's, or -d), 0 none; a clone's is its
 * source's, a rm's none, each 0.
 */
struct ct_place_req {
	uint32_t	magic;
	uint32_t	op;
	char		name[VM_NAME_MAX + 1];
	char		image[VM_IMAGE_MAX + 1];
	int64_t		disk;
};
struct ct_place_ans {
	int32_t		status;		/* 0 done, else refused */
	uint32_t	start;		/* the root's range */
	char		why[128];
};
/* A request as the helper takes it: NULL, or why it is refused. */
const char	*ct_place_req_ok(const struct ct_place_req *q);
#define CT_WRAP_MODE	0710
/*
 * In the wrapper, root's: the host sets the root's NICs, its own dhcpcd
 * taken off once (a root made before) or never on (made after).  A
 * dhcpcd link the container lays after it is the container's.
 */
#define CT_HOSTNICS	"hostnics"
/*
 * In the wrapper, root's, 0644: lan0: dhcp's resolver file, the lease's
 * name servers, written in place by the host's DHCP client (its inode
 * held) and bound read-only over the root's /etc/resolv.conf.  The root
 * is never written for it.
 */
#define CT_LEASE_RESOLV	"resolv.conf"
#define CT_RUN		"/run/ct"		/* <name>/console, pid, killed */
#define CT_KILLED	"killed"	/* its last stop needed cgroup.kill */
/*
 * CT_RUN/<name>/lease: lan0's leased address/bits while it holds one;
 * CT_LEASE_DEAD when its keeper ended before the run.
 */
#define CT_LEASE	"lease"
#define CT_LEASE_DEAD	"dead"
/*
 * CT_CGROUP/<name>/keeper: lan0: dhcp's keeper and its engine, the ct
 * user's to kill (cgroup.kill), so the engine ends with the run.
 */
#define CT_CG_KEEPER	"keeper"
#define CT_USER		"ct"	/* a run's and the ranges' from before ids */
/*
 * Root's containers' ranges' name in /etc/subuid and /etc/subgid: no
 * account's (a '-' first), so newuidmap maps them for no one; the
 * mover writes their maps as root (ct_run.c).  A CT_USER line of a
 * container's from before is made CT_OWNER's by ct_wrap.
 */
#define CT_OWNER	"-ct"
#define CT_CGROUP_NAME	"scrotwmos-ct"
/* <name>/{run,ct} */
#define CT_CGROUP	"/sys/fs/cgroup/" CT_CGROUP_NAME
#define CT_CG_STAT_MAX	8192	/* a cgroup file top reads, its bytes */
#define CT_RANGE_IDS	VM_RANGE_IDS		/* a container's ids */
/*
 * Its window, far above every id the tree fixes (the build range, the
 * GPU and session uids, the share gid, all below VM_RANGE_TOP) and a
 * stock /etc/subuid's (100000 up, 65536 a user): 16384 containers,
 * below 2^31, where no tool takes an id for a negative number.
 */
#define CT_RANGE_FLOOR	(1UL << 30)
#define CT_RANGE_TOP	(1UL << 31)
#define CT_STOP_WAIT_S	60	/* the stop's signal to cgroup.kill */
#define CT_INIT		"/usr/bin/runsvdir"	/* the default init */
#define CT_SVDIR	"/etc/runit/runsvdir/default"	/* its services */
/* Void's getty on /dev/console, the console's pty: ct console's login. */
#define CT_CONSOLE_SV	"agetty-console"
#define CT_ARGS_MAX	32	/* init's words */
#define CT_BINDS_MAX	32
#define CT_FWD_MAX	16			/* a container's forwards */
#define CT_CPUS_MAX	1024
#define CT_PIDS_MAX	4194304		/* the kernel's pid_max limit */
#define CT_IMAGES	CT_DIR "/images"	/* <image>/, root's alone */
#define CT_RECIPES	"/usr/lib/scrotwmos/ct/recipes"	/* sizes/<size>.yaml */
#define CT_RECIPES_ETC	"/etc/scrotwmos/ct/recipes"	/* the user's, first */
#define CT_SEED		"etc/swmseed"	/* in the root: rc.local's seed */
/*
 * CT_DIR/<name>.pkgnet, root's: -P's one run on the host's network, the
 * YAML left as the user wrote it (ct.c).
 */
#define CT_PKGNET	".pkgnet"

/* The bounds as said in an error, each its number's own words. */
#define CT_STR(n)	CT_STR1(n)
#define CT_STR1(n)	#n
#define CT_ARGS_MAX_S	CT_STR(CT_ARGS_MAX)
#define CT_BINDS_MAX_S	CT_STR(CT_BINDS_MAX)
#define CT_FWD_MAX_S	CT_STR(CT_FWD_MAX)
#define CT_CPUS_MAX_S	CT_STR(CT_CPUS_MAX)
#define CT_PIDS_MAX_S	CT_STR(CT_PIDS_MAX)

/* A container's network (ct_conf's net). */
enum ct_net {
	CT_NET_NONE = 0,	/* its own namespace: a loopback alone */
	CT_NET_HOST,		/* the host's */
	CT_NET_BRIDGE		/* its own, NICs on lan0 and vm_brs' */
};

/*
 * A container's NICs on bridges, as a VM's (vm create -n): lan0's first,
 * eth0, then vm_brs' in their order.  Each a veth pair: the host end
 * CT_VETH_PREFIX, the MAC's last three bytes, the NIC's number
 * (swmc1a2b3c0), a port of the bridge; its peer, named so (swmc1a2b3cp0)
 * until it is moved into the container's net namespace as eth<n>, its MAC
 * the YAML's.  The byol dhcpcd's deny list has the prefix: no lease from a
 * guest's DHCP server for the box.
 */
#define CT_NICS_MAX	(1 + VM_BRS)
#define CT_VETH_PREFIX	"swmc"
/* A NIC's host end's name: the prefix, its MAC's last three bytes, its index. */
#define CT_VETH_HOST	CT_VETH_PREFIX "%02x%02x%02x%d"
/*
 * A user's container's, vmnat's: CT_VETH_USER, so the pins hold every
 * such port to its record on lan0 too (net_nat_bridge_pin's utp).
 */
#define CT_VETH_USER	"swmu"
#define CT_VETH_UHOST	CT_VETH_USER "%02x%02x%02x%d"
struct ct_nic {
	char	br[16];				/* lan0 or vm_brs' */
	uint8_t	mac[VM_MAC_LEN];
	int	user;				/* a user's: CT_VETH_USER */
};

/*
 * vmnat's socket for a user's containers (vmnat.c; the design's "The
 * network"): CT_NAT_SOCK, root's, 0666, the place helper's rules -- the
 * peer's uid against the records, one fixed-size request, the answer
 * (struct ct_place_ans, start 0), the close, a child per connection, the
 * same limits.  CT_NAT_NICS: the NICs a user's YAML asks for, its net
 * namespace's fd by SCM_RIGHTS, and its forwards; CT_NAT_PORTS: the
 * forwards alone.  A request names no MAC, address or path; a lease of
 * lan0: dhcp's vmnat learns on the host's side, no request's.
 */
#define CT_NAT_SOCK	"/run/ct-nat.sock"
#define CT_NAT_MAGIC	0x73776d6eU		/* "swmn" */
enum ct_nat_op {
	CT_NAT_NICS = 1,
	CT_NAT_PORTS
};
enum ct_nat_br { CT_NAT_NONE, CT_NAT_LAN, CT_NAT_BR };	/* + vm_brs' index */
struct ct_nat_fwd {
	uint8_t		proto;			/* IPPROTO_TCP, _UDP */
	uint8_t		pad;
	uint16_t	host;
	uint16_t	guest;
};
struct ct_nat_req {
	uint32_t		magic;
	uint32_t		op;
	char			name[VM_NAME_MAX + 1];
	uint8_t			nic[CT_NICS_MAX];	/* ct_nat_br's, net's */
	uint8_t			dhcp;		/* lan0: dhcp, not a grant's */
	uint8_t			nfwd;
	struct ct_nat_fwd	fwd[CT_FWD_MAX];
};
/* A user's name, useradd's: [a-z_][a-z0-9_-]*, VM_USER_MAX.  1 or 0. */
int		 ct_user_name_ok(const char *u);
/* A request as vmnat takes it, before the peer's checks: NULL, or why. */
const char	*ct_nat_req_ok(const struct ct_nat_req *q);
/*
 * Root's for a user's containers, vmnat's to write: CT_NAT_DIR, root's,
 * 0711, a directory each user, <user>/ (root's, 0750, the user's own
 * group's to read: their ct list -v; vmnat.c nat_user_dir), a YAML each
 * container with NICs, <name>.yaml, its NICs' whole lines and its
 * forwards (nic, forward) as root's YAMLs have them:
 * vm_text_read's third place, so root's pools and a user's are one.  A
 * lease of lan0: dhcp's, CT_NAT_RUN/<user>/<name>.lease, "addr/bits", its
 * directory as CT_NAT_DIR's: gone at a boot.  The keepers' cgroups
 * CT_NAT_KEEP_CG/<user>.<name>/, root's.
 */
#define CT_NAT_DIR	"/var/lib/scrotwmos/ct-users-net"
#define CT_NAT_LEASE_EXT ".lease"
#define CT_NAT_RUN	"/run/ct-users-net"	/* <user>/<name>.lease */
#define CT_NAT_KEEP_CG	"/sys/fs/cgroup/scrotwmos-ct-keepers"
/* A lease's path, user's name's, in CT_NAT_RUN, into b. */
static inline void
ct_nat_lease_path(char *b, size_t n, const char *user, const char *name)
{
	(void)snprintf(b, n, CT_NAT_RUN "/%s/%s" CT_NAT_LEASE_EXT, user,
	    name);
}
/*
 * The users with records (vm_image.c): top's (CT_NAT_DIR, CT_NAT_RUN)
 * directories of a user's name, sorted, into *users (free(3)): how
 * many, or -1 said.
 * ct_nat_kind: k, a kind whose dir, dir (n bytes), is user's, for
 * sv_scan of their records.
 */
int	ct_nat_users(const char *top, struct vm_name **users);
void	ct_nat_kind(struct sv_kind *k, char *dir, size_t n, const char *user);

/*
 * v, lan0's words (struct ct_lan, vm.h), a grant's and ct create -a's,
 * into l: "<addr>/<bits> via <gateway> [dns <addr>]", or "dhcp", the
 * host its DHCP client (ct_run.c).  NULL, or why.
 */
const char	*ct_lan_parse(const char *v, struct ct_lan *l);
/*
 * lan0's static address into l (vm_conf.c): addr "<addr>/<bits>", its
 * gateway gw and its resolver dns (NULL: none), each a unicast address,
 * held to ct_lan_ok; ct_lan_parse's words and a NIC line's addr=, via=
 * and dns=.  NULL, or why: how when a word is not one.
 */
const char	*ct_lan_set(struct ct_lan *l, const char *addr, const char *gw,
		    const char *dns, const char *how);

/*
 * What pid 1 lays in a container's /dev (dev_lay): the host's harmless
 * nodes it binds, its links, and the names it mounts or binds itself.
 * A YAML bind may cover none of them.
 */
extern const char *const	ct_dev_nodes[];
extern const char *const	ct_dev_links[][2];
extern const char *const	ct_dev_made[];
enum { CT_DEV_CONSOLE, CT_DEV_PTS, CT_DEV_SHM, CT_DEV_MQUEUE };	/* its index */

/*
 * l's address and gateway as lan0 takes them: on one subnet, neither
 * its network nor its broadcast, not each other, never the bridges'
 * block (VM_BR_BLOCK).
 * A static address's (ct_lan_parse) and a lease's (lan0: dhcp's keeper).
 * NULL, or why.
 */
const char	*ct_lan_ok(const struct ct_lan *l);
/* l in lan0's words, as ct_lan_parse reads them, into b (n bytes). */
#define CT_LAN_STR	80
void		 ct_lan_str(const struct ct_lan *l, char *b, size_t n);

/* A bind: a host directory or file at a path in the root. */
struct ct_bind {
	char	*host;
	char	*path;
	int	 ro;
	int	 dev;	/* path under /dev: a character device's alone */
};

/*
 * A container's YAML's format, its VM_VERSION_KEY as a VM's (vm.h): ct
 * create writes CT_VERSION, ct clone and ct port carry it, vmnat writes
 * it in each record it writes.  No key: version 0, which the update's
 * fill makes CT_VERSION's.  A version past CT_VERSION is refused at every
 * read.  Version 1: the format of version 0, the key added.  Version 2:
 * its NICs VM_NIC_KEY's lines (vm.h), the keys mac, lan0 and each
 * bridge's of vm_brs gone, net none or host alone; the fill makes a
 * version 1's so.
 */
#define CT_VERSION	2

/*
 * A container's YAML (CT_DIR/<name>.yaml), as ct_conf_parse reads it.
 * The keys:
 *
 *	version: 2
 *	init: /usr/bin/runsvdir -P /etc/runit/runsvdir/default
 *	memory: 1G
 *	cpus: 2
 *	pids: 4096
 *	nic:
 *	  - lan0,mac=52:54:00:1a:2b:3c,addr=192.168.1.50/24,via=192.168.1.1
 *	  - vmfull0,mac=52:54:00:1a:2b:3d,addr=10.83.87.5
 *	bind:
 *	  - /srv/data:/data
 *	  - /srv/ro:/ro:ro
 *
 * init's words split at blanks, or a list, a word an item; its first
 * absolute.  memory, cpus and pids are the cgroup's memory.max, cpu.max
 * and pids.max; none of them: no limit.  nic the NICs, VM_NIC_KEY's
 * lines (vm.h; vm_nic_parse's, ct): lan0 first, then the bridges of
 * vm_brs in their order, each once, no user net; each its MAC (create's,
 * a VM's pool), a bridge's its address there, lan0's dhcp or its
 * address, gateway and resolver (struct ct_lan).  The host sets them
 * before init: no container keeps CAP_NET_ADMIN.  net none or host, no
 * nic: none and no nic, its own net namespace, a loopback alone.  bind a
 * host path, absolute, and a path in the root, absolute, no "..", then
 * :ro for read-only.
 */
struct ct_conf {
	char		*init[CT_ARGS_MAX + 1];	/* NULL ended */
	int64_t		 memory;		/* bytes, -1 none */
	int		 cpus;			/* 0 none */
	int64_t		 pids;			/* -1 none */
	enum ct_net	 net;
	struct ct_nic	 nic[CT_NICS_MAX];
	size_t		 nnic;
	uint32_t	 nat[VM_BRS];		/* vm_brs', host order; 0 */
	struct ct_lan	 lan;		/* lan0's; addr 0 none */
	struct ct_bind	 bind[CT_BINDS_MAX];
	size_t		 nbind;
	char		*fwd[CT_FWD_MAX];	/* VM_FWD_KEY's, vm_fwd.c */
	size_t		 nfwd;
	/*
	 * NICs of their nets alone (each line asked): a user's YAML's,
	 * which asks; vmnat names them (CT_NAT_NICS), root's start
	 * refuses it.
	 */
	int		 asked;
};

/*
 * The YAML in buf (len bytes, read from file) into c (vm_conf.c): vm's
 * YAML rules, then ct's keys, an unknown key refused; init's default
 * runsvdir over CT_SVDIR; /sbin/init and runit's own stages refused.
 * 0, or -1 with "file:line: why" in err.
 */
int	ct_conf_parse(const char *file, const void *buf, size_t len,
	    struct ct_conf *c, char *err, size_t errlen);
void	ct_conf_free(struct ct_conf *c);

/*
 * A size, v (vm_conf.c): digits, then K, M, G or T (1024's), bytes
 * without one, into *out.  0, or -1 when not one, 0, or past 2^62.
 */
int	ct_size(const char *v, int64_t *out);

/*
 * A root's disk limit (ct_quota.c; doc/design-byol-containers.md,
 * "Disk"): an XFS project id, ct_prj_of its range's start, with
 * PROJINHERIT on the directory its copy goes into; hard block and inode
 * limits on the id.  Its bytes in the wrapper's CT_DISK, root's.  A
 * user's place takes ct_prj_place, another space (CT_PRJ_PLACE up), its
 * limit CT_PLACE_DISK.
 */
#define CT_DISK		"disk"		/* a size's key; the wrapper's file */
#define CT_DISK_INODE	4096		/* a limit's bytes per inode */
#define CT_PRJ_PLACE	65536U		/* past the ranges' ids, 16384 up */
#define CT_PLACE_DISK	(1LL << 30)	/* a place's own: YAMLs, logs */
enum ct_quota {
	CT_QUOTA_NONE,			/* not XFS */
	CT_QUOTA_OFF,			/* XFS, no prjquota at its mount */
	CT_QUOTA_ON
};
/* start's id: start / CT_RANGE_IDS; 0 for no range's start. */
uint32_t	ct_prj_of(unsigned long start);
/* uid's place's id; 0 for root or a range's uid. */
uint32_t	ct_prj_place(uid_t uid);
/* each's n sizes summed, those <= 0 none; INT64_MAX past it. */
int64_t		ct_disk_sum(const int64_t *each, size_t n);
/* fd's file system's project quota. */
enum ct_quota	ct_quota_state(int fd);
/* dir's quota said, when not on: "disk quota: off until reboot". */
void		ct_disk_say(const char *dir);
/*
 * id laid on fd (PROJINHERIT with inherit, else off), and with quota on
 * its limits, bytes (0 none); not XFS, nothing.  0, or -1 said (what).
 */
int		ct_disk_lay(int fd, const char *what, uint32_t id,
		    int64_t bytes, int inherit);
/* id's limits gone, quota on.  0, or -1 said. */
int		ct_disk_clear(int fd, const char *what, uint32_t id);
/* id's blocks used and limit, in bytes: 0; 1 quota not on; -1. */
int		ct_disk_used(int fd, uint32_t id, int64_t *used,
		    int64_t *limit);
/*
 * The wrapper wfd's CT_DISK, its bytes: put, 0 or -1 said; got, 0, 1
 * none, -1 not root's or not a size.
 */
int		ct_disk_put(int wfd, int64_t bytes);
int		ct_disk_get(int wfd, int64_t *bytes);
/*
 * name's limit laid again on its root (ct_image.c), its wrapper's CT_DISK
 * on start's id: each start of root's, each boot of a user's.  None, 0.
 * 0, or -1 said.
 */
int		ct_disk_again(const char *name, unsigned long start);

/*
 * buf, len bytes, a subordinate id file's words (vm_deps.c): with start
 * not 0, a line <owner>:<start>:CT_RANGE_IDS in [CT_RANGE_FLOOR,
 * CT_RANGE_TOP) that meets no other line, else -1 and why in err; with
 * start 0, the lowest CT_RANGE_IDS aligned start from *next up
 * (CT_RANGE_FLOOR at least) that meets no line into *next.  0, or -1.
 */
int	ct_range_scan(const char *buf, size_t len, const char *owner,
	    unsigned long start, unsigned long *next, char *err,
	    size_t errlen);

/*
 * buf, len bytes, a subordinate id file's, with the line
 * <owner>:<start>:CT_RANGE_IDS added (add, once: none added when it
 * is there) or taken out (each one), the rest as it was, each line ended: into
 * *out (malloc'd), *olen bytes (vm_deps.c).  1 when the line was there,
 * 0 when not, -1 (errno) on no memory.
 */
int	ct_subid_edit(const char *buf, size_t len, const char *owner,
	    unsigned long start, int add, char **out, size_t *olen);

/*
 * deny's: buf's lines of owner's containers' ranges (CT_RANGE_IDS ids
 * in the window; useradd's own line kept) renamed CT_SPENT, the rest
 * as it was, into *out (malloc'd), *olen bytes: no scan gives them
 * again, no newuidmap maps them (vm_deps.c).  The lines renamed, or -1
 * (errno).  A new range is CT_RETIRED's too till its root is in place.
 */
#define CT_RETIRED	"-"
int	ct_subid_retire(const char *buf, size_t len, const char *owner,
	    char **out, size_t *olen);
/*
 * A range spent for good, a deny's, a user's rm's or a failed create's:
 * CT_SPENT's, no user's name, never claimed back as a create's
 * CT_RETIRED is.  coalesce: buf with its CT_SPENT lines merged where one
 * range ends at the next's start, after the rest as it was: into *out
 * (malloc'd), *olen bytes, so every deny, rm and failure leaves the
 * files no longer.  0, or -1 (errno).
 */
#define CT_SPENT	"-spent"
/* A file read for its retire, deny's or rm's: past a reader's limit. */
#define CT_SUBID_READ	(16 * VM_SUBID_MAX)
int	ct_subid_coalesce(const char *buf, size_t len, char **out,
	    size_t *olen);
/*
 * owner's containers' ranges in buf, the lines ct_subid_retire takes:
 * their starts, max at most, into start.  Their count, or -1 past max.
 */
int	ct_subid_starts(const char *buf, size_t len, const char *owner,
	    unsigned long *start, int max);

/*
 * file's lock, shadow's own (vm_deps.c): <file>.lock made by a link of
 * a file of this pid's, as commonio takes it, so useradd and usermod
 * wait on this as on each other.  One held is waited on, CT_LOCK_TRIES
 * naps of CT_LOCK_NAP_MS at most; one whose pid is no process's is
 * removed, as shadow removes it, under a flock of <file>CT_LOCK_OWN,
 * swmtool's own: two that saw one stale lock remove it once.  0, or -1
 * said.
 */
#define CT_LOCK_OWN	".swmlock"
#define CT_LOCK_TRIES	30
#define CT_LOCK_NAP_MS	100
#define CT_LOCK_PID	24	/* the lock's word, a pid's digits */
int	ct_subid_lock(const char *file);
void	ct_subid_unlock(const char *file);

/*
 * owner's range, uid and gid its first ids (vm_range.c): /etc/subuid's
 * and /etc/subgid's owner line for each (ct_range_scan), no uid of
 * /etc/passwd's in it, no gid of /etc/group's.  A container's root's
 * owner, ct_at.owner's; a VM's ids, VM_IDS<name>'s.  0, or -1 said.
 */
int	ct_range(const char *owner, uid_t uid, gid_t gid);

/*
 * A new range, owner's (ct_image.c): the lowest start no line of either
 * subordinate id file meets, the same in each, added to both under
 * shadow's locks, then checked (ct_range) unless CT_RETIRED's.  Its
 * start, or 0 said.
 */
unsigned long	ct_range_new(const char *owner);

/*
 * Landlock's scope on abstract unix sockets (vm_range.c): none outside
 * this process's domain reached, as a container on the host's network
 * needs.  Refused, -1 said, by a kernel before Landlock's ABI 6.
 */
int	ct_scope(void);

/*
 * A run step's ids (ct.c): a user's own for their place; root's
 * container's own, the line CT_IDS<name> (vm_ids); name NULL, or a
 * container from before them, the ct user's.  ct_run_ids, the run's:
 * root's container's made under CT_DIR's lock when it has none.  0, or
 * -1 said.
 */
#define CT_IDS		"-ct-"		/* no user's name: a '-' first */
_Static_assert(sizeof(CT_IDS) == sizeof(VM_IDS), "VM_IDS_MAX holds CT_IDS");
int	ct_user(const char *name, uid_t *uid, gid_t *gid);
int	ct_run_ids(const char *name, uid_t *uid, gid_t *gid);

/* What the run step takes (ct_run.c). */
struct ct_run {
	const char		*name;
	const struct ct_conf	*conf;
	uid_t			 uid;		/* the range's first */
	gid_t			 gid;
	int			 temp;
	/*
	 * -P's one run (ct.c's pkgnet mark): the host's network, and its
	 * /etc/resolv.conf bound read-only over the root's, nothing written.
	 */
	int			 pkgnet;
	/*
	 * Its NICs' mover (ct_run.c), host root's: pid 1's pid to it on
	 * nic_req, its byte on nic_ack once the peers are pid 1's.  -1 and
	 * 0: no NIC on a bridge.
	 */
	int			 nic_req;
	int			 nic_ack;
	pid_t			 mover;
	/*
	 * lan0: dhcp's keeper (ct_run.c), host root's at its fork: pid 1's
	 * pid to it on lease_req, after the mover's, its byte on lease_ack
	 * once it holds pid 1's net namespace.  -1: none.
	 */
	int			 lease_req;
	int			 lease_ack;
	pid_t			 keeper;	/* 0: none */
};

/*
 * runit's run, as root: its ids (ct_run_ids) and the cgroup laid, then
 * as those ids the container started, its console served, its stop
 * taken (ct_run.c).  Its exit status.
 */
int	ct_run(struct ct_run *r);
/*
 * Is pid name's pid 1: its cgroup exactly CT_CGROUP/<name>/ct (as its own
 * cgroup namespace's root says it), its real and effective uid uid, and,
 * ppid not 0, its parent ppid?  ct exec's (uid the range's root, after
 * pid 1 is its root) and the mover's (uid the run's, the run's
 * child, before).  The pid file is the run's to write; this is what
 * root trusts.  ct_pid1_words on the texts of /proc/<pid>/cgroup and
 * /proc/<pid>/status, ct_pid1_is on the files (vm_deps.c).  1 or 0.
 */
int	ct_pid1_words(const char *name, const char *cg, const char *st,
	    uid_t uid, pid_t ppid);
int	ct_pid1_is(const char *name, pid_t pid, uid_t uid, pid_t ppid);
/*
 * pid 1's /proc/<pid>/<file>, opened (flags) by a helper of the run's
 * (vm_deps.c), pid from the run, uid the run's (pid 1's before it is
 * the container's root), run the run's pid, pid 1's parent: a pidfd
 * of pid first, then ct_pid1_is, then the file, then the pidfd's signal
 * 0, the pid not reused between.  The mover's one way to pid 1's maps
 * and its net namespace.  The fd, or -1 said.
 */
int	ct_pid1_open(const char *name, pid_t pid, uid_t uid, pid_t run,
	    const char *file, int flags);
/*
 * its, a net namespace's nsfs stat, this process's own: 1, or 0; -1
 * when its own is not read.
 */
int	ct_net_mine(const struct stat *its);
/*
 * c's NICs' host ends, whatever is left, deleted: runit's finish (ct.c),
 * as root.  0, or -1 said.
 */
int	ct_nics_clean(const struct ct_conf *c);
/*
 * c's NICs (ct_run.c), as host root: the pairs laid, the peers into the
 * net namespace ns as eth<i>, their addresses there (a child's setns),
 * as a root container's run and pid 1 lay them.  vmnat's, for a user's
 * container.  0, or -1 said.
 */
int	ct_nics_give(const char *name, const struct ct_conf *c, int ns);
/* eth<i> of c's lan0 NIC into eth: its index, or -1 with none. */
int	ct_lan_eth(const struct ct_conf *c, char eth[IFNAMSIZ]);
/*
 * lan0: dhcp's keeper (ct_run.c), root's till its client runs: the net
 * namespace ns entered; the tree's own DHCP client there on eth
 * (net_dhcp.c, the one the dom0 runs), IPv6 left on, the lease held to
 * lan0's rule (ct_lan_ok), the resolver file rfd written in place: its
 * engine exec'd as root, which drops to its own uid in an empty net
 * namespace.  Then uid's, gid's, with CAP_NET_ADMIN alone, parent its
 * parent and its death its (0: none), and a byte on ack (-1: none).  It
 * applies the lease, renews it, takes it off when lost, each change told
 * to note, again each tick till note takes it; a refused one off, the
 * engine asked again later.  It ends with its engine, or when live
 * (NULL: none) says the run is gone.
 * Root's run forks one in its cgroup's CT_CG_KEEPER; vmnat one for a
 * user's container in CT_NAT_KEEP_CG/<user>.<name>.
 */
struct net_dhcp;
struct ct_keep {
	const char	*name;			/* said */
	const char	*user;			/* vmnat's: whose */
	char		 eth[IFNAMSIZ];
	int		 ns;
	int		 rfd;
	int		 ack;
	uid_t		 uid;
	gid_t		 gid;
	pid_t		 parent;
	int		(*note)(const struct ct_keep *,
			    const struct net_dhcp *);	/* -1: again; NULL */
	int		(*live)(const struct ct_keep *);
};
void	ct_keep(const struct ct_keep *k) __attribute__((noreturn));

/*
 * NIC i's links' names: the host end, swmc<mac>i, and its peer in the
 * container, swmc<mac>pi, IFNAMSIZ each (ct_run.c).
 */
void	ct_nic_names(const struct ct_nic *n, int i, char host[IFNAMSIZ],
	    char peer[IFNAMSIZ]);

/*
 * A command in the running container whose pid 1 pidfd is, as its root,
 * this terminal its own (ct_run.c).  Its exit status.
 */
int	ct_exec(const char *name, int pidfd, const struct ct_conf *c,
	    char *const argv[]);

/*
 * A stopped container's cgroups, CT_CGROUP/<name> and its ct and run,
 * removed; one still holding a process stays, said (ct_run.c).  0, or
 * -1.
 */
int	ct_cg_clean(const char *name);
/*
 * name's cgroup CT_CGROUP/<name>/<sub> emptied: cgroup.kill, then its
 * cgroup.events read till "populated 0", SV_WAIT_S at most.  0 (none
 * there too), or -1 said.
 */
int	ct_cg_kill(const char *name, const char *sub);

/*
 * The mark of name's stop that needed cgroup.kill, CT_RUN/<name>/killed:
 * the run's (ct.c).
 */
void	ct_killed_path(const char *name, char *b, size_t n);

/* swmtool ct's runit services (ct.c): ct_at's directories. */
extern struct sv_kind	ct_kind;

/*
 * The images and the containers made of them (ct_image.c).  create:
 * name from image, its size's limits, net (CT_NET_*), with a bridge's
 * its NICs (VM_NIC_* bits: 0, lan0 when lan is given and the box has
 * it, else vmfull0), lan0's address lan (NULL: none, and no NIC on
 * lan0; one another container holds refused), its disk limit disk (0:
 * its size's), its password asked (ask) or new; clone: src stopped, a
 * copy with a range, seed, password and NICs of its own, refused for a
 * src on lan0 (its address is src's); rm: stopped, its root and range
 * gone but with keep, and a name whose root alone rm -k kept:
 * that root and its range; pass: its password printed.  0, or 1 said.
 */
int	ct_create(const char *name, const char *image, const char *size,
	    enum ct_net net, int nics, const struct ct_lan *lan, int64_t disk,
	    int ask);
int	ct_clone(const char *src, const char *dst);
int	ct_rm(const char *name, int keep);
/*
 * name's root in the old layout, CT_DIR/<name> its range's, moved into
 * its wrapper (CT_ROOT, CT_WRAP_MODE), said; one in its wrapper left; a
 * move a crash cut finished.  Its range, a CT_USER line from before,
 * made CT_OWNER's in both files, said.  Under the CT_DIR lock, so
 * before a command takes it: start, run, restart, enable, exec, clone,
 * rm.  0, or -1 said.
 */
int	ct_wrap(const char *name);

/*
 * The wrapper's CT_HOSTNICS mark laid (wfd the wrapper, wrap its path,
 * said on a failure), and asked for: root's own file there.  0 or -1;
 * 1 or 0.
 */
int	ct_hostnics_mark(int wfd, const char *wrap);
int	ct_hostnics_is(const char *name);

/*
 * Where a command's containers are (ct.c, set once at its start): root's,
 * CT_DIR and its run, cgroup and services; or a user's, rootless, their
 * place (CT_USERS/<user>/, doc/design-byol-containers.md, "Rootless").
 * ct_kind's directories are these.
 */
#define CT_PLACE_PATH	80	/* a place's directories */
struct ct_place {
	const char	*user;		/* NULL: root's own */
	const char	*owner;		/* the ranges' name: CT_OWNER, user */
	uid_t		 uid;		/* user's */
	gid_t		 gid;
	char		 dir[CT_PLACE_PATH];	/* <name>.yaml, .pass, wrappers */
	char		 roots[CT_PLACE_PATH];	/* a user's: <name>, range's */
	char		 run[CT_PLACE_PATH];	/* <name>/: pid, console */
	char		 cgroup[CT_PLACE_PATH];	/* <name>/{run,ct} */
	char		 sv[CT_PLACE_PATH];	/* ct-<name>/, the services */
	char		 service[CT_PLACE_PATH];	/* runsvdir's links */
	char		 log[CT_PLACE_PATH];	/* ct-<name>/, svlogd's */
};
extern struct ct_place	ct_at;

/*
 * The user's place made ct_at: their record there, else -1 said.  0.
 * ct_place_root: root's again.
 */
int	ct_place_user(const char *user);
void	ct_place_root(void);

/*
 * name's root into b, CT_ROOT in its wrapper: root's, CT_DIR/<name>; a
 * user's, <place>/roots/<name>, root's, its group the range's first
 * gid, CT_WRAP_MODE (the place helper's), so no user of the host, the
 * container's own user either, reaches the root but its range.
 */
static inline void
ct_root_path(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, "%s/%s/" CT_ROOT, ct_at.user == NULL ?
	    ct_at.dir : ct_at.roots, name);
}
/*
 * name's range's first id, read where the caller may (ct.c): root's,
 * its root's owner; a user's, its wrapper's group (the user reaches no
 * further).  0, or -1 (none such).
 */
int	ct_range_of(const char *name, uid_t *start);
int	ct_pass(const char *name);

/*
 * Rootless (ct_image.c): owner's lines of both subordinate id files
 * retired (ct_subid_retire), both written or neither: their count, or
 * -1 said.  The place helper's create, clone and rm (0, or -1 with why
 * in why), create's root its disk limit, held with the user's others to
 * their record's cap; a user's create (disk: -d's, 0 its size's), clone
 * and rm, as the user (0, or 1 said).
 */
int	ct_subid_retire_files(const char *owner);
int	ct_place_create(const char *name, const char *image, int64_t disk,
	    unsigned long *start, char *why, size_t wn);
int	ct_place_clone(const char *src, const char *dst, unsigned long *start,
	    char *why, size_t wn);
int	ct_place_rm(const char *name, char *why, size_t wn);
int	ct_user_create(const char *name, const char *image, const char *size,
	    enum ct_net net, int nics, const struct ct_lan *lan, int64_t disk);
int	ct_user_clone(const char *src, const char *dst);
int	ct_user_rm(const char *name, int keep);
/*
 * dir's cgroup.events says it holds a process: 1; 0 not, or no such
 * cgroup; -1 unread (ct_user.c).
 */
int	ct_cg_populated(const char *dir);
/*
 * name's container or run cgroup (CT_CGROUP/<name>/ct, run) holds a
 * process: 1; 0 neither; -1 unread (ct_user.c).
 */
int	ct_cg_up(const char *name);
/*
 * One request to the place helper, its answer into a (ct_user.c): 0
 * done, or -1 said (its refusal's words).
 */
int	ct_place_ask(enum ct_place_op op, const char *name, const char *image,
	    int64_t disk, struct ct_place_ans *a);
/*
 * What a user's container cannot have, which root's can (the design's
 * list): a NIC that names its MAC or address, a device bind.  Why, or
 * NULL (vm_conf.c).
 */
const char	*ct_user_refuse(const struct ct_conf *c);
/*
 * A user's record, CT_USERS/<user>.yaml (ct_user.c): who, their cgroup's
 * limits, and root's grants: ports, the host ports their forwards may
 * take (-f); lan, lan0's (-l), each a static address one container of
 * theirs holds at a time, or dhcp.  Read: root's file alone, its user's
 * uid, said.  0, or -1.
 */
#define CT_REC_LANS	8
#define CT_REC_LANS_S	CT_STR(CT_REC_LANS)
struct ct_record {
	uid_t		uid;
	int64_t		memory;			/* -1 none */
	int64_t		pids;			/* -1 none */
	int64_t		disk;			/* -1 none: the cap, allow -d */
	uint16_t	port[VM_FWD_MAX];
	size_t		nport;
	struct ct_lan	lan[CT_REC_LANS];
	size_t		nlan;
};
int	ct_record_read(const char *user, struct ct_record *r);
/*
 * A port of -f's, or a lan0 of -l's, added to r's grants (vm_conf.c): a
 * port once, VM_FWD_MAX of them; lan0's words (ct_lan_parse), dhcp once,
 * a static address once, CT_REC_LANS of them.  NULL, or why.  read: m's,
 * a record's ports and lan0, into r: 0, or -1 with why.
 */
const char	*ct_grant_add(struct ct_record *r, const char *port,
		    const char *lan);
int		 ct_grants_read(const struct vm_map *m, struct ct_record *r,
		    char *why, size_t wn);
/* r's ports hold port?  1 or 0. */
int		 ct_granted(const struct ct_record *r, uint16_t port);
/* uid a user's with a record, its uid theirs: 1 or 0, quiet. */
int	ct_user_known(uid_t uid);
/*
 * The helpers' socket, the place helper's and vmnat's (ct_user.c): listen
 * on sock, root's, 0666, SIGPIPE ignored: its fd, or -1 said.  take: one
 * connection accepted, its peer's uid (SO_PEERCRED) known, a slot of k
 * free and the uid under CT_PLACE_CONNS and CT_PLACE_RATE: its fd, uid
 * and slot; else refused, closed, -1.  reap: k's children gone, freed.
 * ct_ans_send: one answer; a peer gone is no matter.
 */
#define CT_PLACE_UIDS	64	/* the helper's per-uid table */
#define CT_PLACE_KIDS	256	/* its children at once, all uids' */
struct ct_book {
	struct { pid_t pid; uid_t uid; }	kid[CT_PLACE_KIDS];
	struct { uid_t uid; time_t t; int n; }	rate[CT_PLACE_UIDS];
};
int	ct_helper_listen(const char *sock);
int	ct_helper_take(int lfd, struct ct_book *k, int (*known)(uid_t),
	    uid_t *uid, int *slot);
void	ct_helper_reap(struct ct_book *k);
void	ct_ans_send(int fd, int status, unsigned long start, const char *why);
/*
 * One request to vmnat's socket (ct_user.c), q's magic set here, ns (-1:
 * none) sent with it: 0 done, or -1 said (its refusal's words).
 */
int	ct_nat_ask(struct ct_nat_req *q, int ns);
/* s, a forward's words (vm_fwd_parse), onto q's.  0, or -1 said. */
int	ct_nat_fwd_put(struct ct_nat_req *q, const char *s);
/*
 * vm_port's ask for a user's ct port: name's forwards as m holds them
 * sent to vmnat (CT_NAT_PORTS), which checks them against the grants
 * and the guests' and lays them.  0, or -1 said.
 */
struct vm_map;
int	ct_nat_ports(const char *name, const struct vm_map *m);
/* ct allow, deny, userboot (runsvdir-<user>'s run), placed (ct_user.c). */
int	ct_allow(int argc, char **argv);
int	ct_deny(int argc, char **argv);
/*
 * Root's view of the allowed users' containers (ct list -a, ct top -a),
 * by what is root's alone: each user's record, their place's roots/, and
 * their cgroup, never their ct/ or supervise files.  ct_users_each: fn on
 * each container, its user, uid and name, sorted; fn's nonzero stops it.
 * 0, or -1.  ct_user_uid: user's record's uid, or -1.  ct_user_state:
 * name's state by its cgroup, CT_USERS_CG/<uid>/<name>, its run's pid
 * and start (0 unknown).  ct_user_cgroup: that cgroup's path into b.
 */
int		ct_users_each(int (*fn)(const char *, uid_t, const char *,
		    void *), void *arg);
int		ct_user_uid(const char *user, uid_t *uid);
enum vm_state	ct_user_state(uid_t uid, const char *name, pid_t *pid,
		    time_t *since);
void		ct_user_cgroup(char *b, size_t n, uid_t uid, const char *name);
int	ct_userboot(const char *user);
int	ct_placed(void);
int	ct_image_list(void);
int	ct_image_rm(const char *image);

/*
 * The tree sum (ct_sum.c).  tree: name in dirfd's, each entry's path,
 * type, mode, owner, group, xattrs, a file's size and content's sha256,
 * a link's target, a device's number, a hard link's first path, sorted
 * by path, no link followed; its hex into hex.  seal: tfd's tree's sum
 * written to dfd/<name>CT_SUM, root's, 0444, or with pending to
 * <name>CT_SUM CT_SUM_NEW, which place renames to CT_SUM once the tree
 * is there (a build of the same name beside it never loses its sum).
 * read: dfd/<name>CT_SUM's
 * hex, 1 when there is none.  check: tfd's tree against it, CT_SUM_OK,
 * CT_SUM_BAD, CT_SUM_NONE.  0, or -1 with errno.
 */
#define CT_SUM		".sha256"
#define CT_SUM_NEW	".new"	/* a seal pending: placed once the tree is */
enum { CT_SUM_OK, CT_SUM_BAD, CT_SUM_NONE };
int	ct_tree_sum(int dirfd, const char *name, char hex[SHA256_HEX]);
int	ct_sum_seal(int dfd, const char *name, int tfd, const char *tree,
	    int pending);
int	ct_sum_place(int dfd, const char *name);
int	ct_sum_read(int dfd, const char *name, char hex[SHA256_HEX]);
int	ct_sum_check(int dfd, const char *name, int tfd, const char *tree);

/* ct image check: image's tree against its sum, said.  0, or 1. */
int	ct_image_check(const char *image);

/*
 * vmb_build_root's take: the build's w/root, its ids moved from the
 * build range's (uid, gid; 0: not root's build, left) to 0 up, renamed
 * to dir/<name>, dir root's alone.  0, or -1 said.
 */
int	ct_image_take(int wfd, const char *dir, const char *name, uid_t uid,
	    gid_t gid);

/* swmtool ct image build void [--repo URL] (vm_image_void.c).  0, 1, 2. */
int	ct_image_build_void(int argc, char **argv);

int	cmd_ct(int argc, char **argv);

#endif /* SWMTOOL_CT_H */
