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

#ifndef _GUEST_H_
#define _GUEST_H_

#include "lib/libsession/session_uid.h"	/* SESSION_USER_MAX */

#include <sys/types.h>

#include <stdint.h>

/*
 * The init role: what scrotwmd does as a VM guest's PID 1.  Linux by
 * nature — mounts, a root switch, a fork and an exec, a reboot — and
 * kept apart here so no Linux-ism reaches the compositor in main.c.
 *
 * guest_init never returns: PID 1 sets the guest up, forks, execs
 * this same program in the child as the guest's compositor (-g, with
 * the environment the host's launcher would have given a daemon),
 * relays what that child says to the console under its own prefix,
 * reaps it, and powers the guest off or reboots it.
 *
 * guest_compositor is the child's side, still root when main() calls
 * it: it opens the GPU device or, with none, maps the pixel window, opens
 * the wire, drops to the user PID 1 named on the command line, and hands
 * them back for the compositor to take over.
 */
struct guest_wire {
	int		 fd;		/* the vport: the bus, a byte stream */
	/* The pixel window, mapped; NULL when the frames go to card. */
	void		*fb;
	uint64_t	 fb_size;	/* its length; 0 when there is none */
	/* The GPU device, its frames' buffers (guest_kms.h); -1: none. */
	int		 card;
};

/* The identity the userland runs as, from the command line. */
struct guest_user {
	char		name[SESSION_USER_MAX + 1];
	uint32_t	uid, gid;
	uint32_t	share_gid;	/* the shared group to join, 0 = none */
	char		share_peers[SESSION_SHARE_PEERS_MAX]; /* its sessions */
	char		home[sizeof("/home/") + SESSION_USER_MAX];
	char		rundir[sizeof("/run/user/") + 10];
};

void	guest_init(void) __attribute__((__noreturn__));
/*
 * u's identity taken, no way back: its uid and groups, no capability,
 * not dumpable.  0, or -1 said.
 */
int	guest_user_become(const struct guest_user *u);
/*
 * /sys, mounted once for whichever reader comes first: the GPU's nodes,
 * nouveau's, the quiesce's slot.  0, or -1 said.
 */
int	guest_sysfs(void);
/*
 * PID 1's quiesce (guest_qz.c): the port opened before the fork (0, or
 * -1: no port, no quiesce), with the initramfs's mkfs.xfs held (mkfs, -1
 * none) and the user a hot-plug disk is given to; its thread started
 * after it.  serve: a disk VM's, what a take mounts served on the bus
 * as u until the let-go.
 */
#define GUEST_MKFS	"mkfs.xfs"	/* in the initramfs, static */
int	guest_qz_open(int mkfs, const struct guest_user *u, int serve);
void	guest_qz_start(void);
/* At PID 1's end: the hot-plug disk's mounts gone (guest_qz.c). */
void	guest_qz_end(void);
/* path in oldroot held, by no link, when it is a regular file; -1 said. */
int	guest_take_file(int oldroot, const char *path, const char *what);
void	guest_compositor(struct guest_wire *gw);

/*
 * A line on the console — PID 1's, the guest's serial and the suites'
 * witness.  NULL says nothing, and untags a child of PID 1's that
 * inherited its tag.
 */
void	guest_say(const char *s);

#endif /* _GUEST_H_ */
