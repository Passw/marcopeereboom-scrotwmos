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

#ifndef REGRESS_NETPLACE_H
#define REGRESS_NETPLACE_H

/*
 * The network place's rig (doc/design-timemachine-place.md, build step
 * 8): the temporary NFS and Samba server (make -C regress netplace-vm) on
 * a bridge, br0 at 100.127.250.1, of the caller's own network namespace,
 * made here; its export an XFS with n (NFS's) and s (SMB's), the share
 * "place" for the account backup.  ttvms on tap1 and tap2, no
 * localhost anywhere.  Root and KVM.
 */

#include <sys/types.h>

#include <limits.h>

#define NETPLACE_SRV		"100.127.250.2"
#define NETPLACE_TAP1		"tap1"
#define NETPLACE_IP1		"100.127.250.3::100.127.250.1:255.255.255.0:::off"
#define NETPLACE_TAP2		"tap2"
#define NETPLACE_IP2		"100.127.250.4::100.127.250.1:255.255.255.0:::off"
#define NETPLACE_NFS		"nfs:" NETPLACE_SRV ":/n"
/* q, root_squash: byol's refused place */
#define NETPLACE_NFS_SQUASH	"nfs:" NETPLACE_SRV ":/q"
#define NETPLACE_SMB		"smb://" NETPLACE_SRV "/place/s"
#define NETPLACE_SMB_USER	"backup"
#define NETPLACE_SMB_PASS	"netplace12"

struct netplace {
	char	img[2 * PATH_MAX];	/* the server's overlay */
	char	log[2 * PATH_MAX];	/* its serial */
	char	exp[2 * PATH_MAX];	/* its export's disk */
	pid_t	pid;
};

/*
 * In dir, with tree's base image: the export made, the network namespace
 * entered, its bridge and taps, the server up.  0; 1 no base image (make
 * -C regress netplace-vm); -1 failed.
 */
int	netplace_up(struct netplace *np, const char *dir, const char *tree);
/* The server booted again on its disks: 0 once it serves, -1. */
int	netplace_start(struct netplace *np);
/* The server gone: hard, killed as a power cut; else asked. */
void	netplace_stop(struct netplace *np, int hard);
/* A tap of the bridge by name, as swm-vmm takes one (-n): fd, or -1. */
int	netplace_tap(const char *name);

#endif /* REGRESS_NETPLACE_H */
