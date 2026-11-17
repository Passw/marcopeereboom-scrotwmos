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

/*
 * byol's containers (swmtool ct, doc/design-byol-containers.md): a Void
 * root, CT_DIR/<name>/, run headless as a runit service, its root uid 0
 * of a user namespace over a range of its own: CT_RANGE_IDS subordinate
 * ids, the ct user's line ct:<start>:CT_RANGE_IDS in /etc/subuid and
 * /etc/subgid.  The root's owner is its range's first uid and gid.
 */
#define CT_DIR		"/var/lib/scrotwmos/ct"	/* <name>.yaml, <name>/ */
#define CT_RUN		"/run/ct"		/* <name>/console, pid, killed */
#define CT_KILLED	"killed"	/* its last stop needed cgroup.kill */
#define CT_USER		"ct"			/* the run step's, the ranges' */
#define CT_CGROUP	"/sys/fs/cgroup/scrotwmos-ct"	/* <name>/{run,ct} */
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
#define CT_ARGS_MAX	32	/* init's words */
#define CT_BINDS_MAX	32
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
#define CT_CPUS_MAX_S	CT_STR(CT_CPUS_MAX)
#define CT_PIDS_MAX_S	CT_STR(CT_PIDS_MAX)

/* A container's network (ct_conf's net). */
enum ct_net {
	CT_NET_NONE = 0,	/* its own namespace: a loopback alone */
	CT_NET_HOST		/* the host's */
};

/* A bind: a host directory or file at a path in the root. */
struct ct_bind {
	char	*host;
	char	*path;
	int	 ro;
};

/*
 * A container's YAML (CT_DIR/<name>.yaml), as ct_conf_parse reads it.
 * The keys:
 *
 *	init: /usr/bin/runsvdir -P /etc/runit/runsvdir/default
 *	memory: 1G
 *	cpus: 2
 *	pids: 4096
 *	net: none
 *	bind:
 *	  - /srv/data:/data
 *	  - /srv/ro:/ro:ro
 *
 * init's words split at blanks, or a list, a word an item; its first
 * absolute.  memory, cpus and pids are the cgroup's memory.max, cpu.max
 * and pids.max; none of them: no limit.  net none or host; lan0 and
 * vmnat0 are later.  bind a host path, absolute, and a path in the root,
 * absolute, no "..", then :ro for read-only.
 */
struct ct_conf {
	char		*init[CT_ARGS_MAX + 1];	/* NULL ended */
	int64_t		 memory;		/* bytes, -1 none */
	int		 cpus;			/* 0 none */
	int64_t		 pids;			/* -1 none */
	enum ct_net	 net;
	struct ct_bind	 bind[CT_BINDS_MAX];
	size_t		 nbind;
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
 * buf, len bytes, a subordinate id file's words (vm_deps.c): with start
 * not 0, a line ct:<start>:CT_RANGE_IDS in [CT_RANGE_FLOOR, CT_RANGE_TOP)
 * that meets no other line, else -1 and why in err; with start 0, the lowest
 * CT_RANGE_IDS aligned start that meets no line into *next.  0, or -1.
 */
int	ct_range_scan(const char *buf, size_t len, unsigned long start,
	    unsigned long *next, char *err, size_t errlen);

/*
 * buf, len bytes, a subordinate id file's, with the line
 * ct:<start>:CT_RANGE_IDS added (add, once: none added when it is there)
 * or taken out (each one), the rest as it was, each line ended: into
 * *out (malloc'd), *olen bytes (vm_deps.c).  1 when the line was there,
 * 0 when not, -1 (errno) on no memory.
 */
int	ct_subid_edit(const char *buf, size_t len, unsigned long start,
	    int add, char **out, size_t *olen);

/*
 * The container's range, uid and gid its root's owner (vm_range.c):
 * /etc/subuid's and /etc/subgid's ct line for each (ct_range_scan), no
 * uid of /etc/passwd's in it, no gid of /etc/group's.  0, or -1 said.
 */
int	ct_range(uid_t uid, gid_t gid);

/*
 * Landlock's scope on abstract unix sockets (vm_range.c): none outside
 * this process's domain reached, as a container on the host's network
 * needs.  Refused, -1 said, by a kernel before Landlock's ABI 6.
 */
int	ct_scope(void);

/* The ct user's ids (ct.c).  0, or -1 said. */
int	ct_user(uid_t *uid, gid_t *gid);

/* What the run step takes (ct_run.c). */
struct ct_run {
	const char		*name;
	const struct ct_conf	*conf;
	uid_t			 uid;		/* the range's first */
	gid_t			 gid;
	int			 temp;
};

/*
 * runit's run, as root: the cgroup laid, then as the ct user the
 * container started, its console served, its stop taken (ct_run.c).
 * Its exit status.
 */
int	ct_run(struct ct_run *r);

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
 * The mark of name's stop that needed cgroup.kill, CT_RUN/<name>/killed:
 * the run's, the ct user's (ct.c).
 */
void	ct_killed_path(const char *name, char *b, size_t n);

/* swmtool ct's runit services (ct.c). */
extern const struct sv_kind	ct_kind;

/*
 * The images and the containers made of them (ct_image.c).  create:
 * name from image, its size's limits, net (none or host), its password
 * asked (ask) or new; clone: src stopped, a copy with a range, seed and
 * password of its own; rm: stopped, its root and range gone but with
 * keep, and a name whose root alone rm -k kept: that root and its
 * range; pass: its password printed.  0, or 1 said.
 */
int	ct_create(const char *name, const char *image, const char *size,
	    const char *net, int ask);
int	ct_clone(const char *src, const char *dst);
int	ct_rm(const char *name, int keep);
int	ct_pass(const char *name);
int	ct_image_list(void);
int	ct_image_rm(const char *image);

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
