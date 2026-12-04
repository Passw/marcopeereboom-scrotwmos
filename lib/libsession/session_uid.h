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

#ifndef _SESSION_UID_H_
#define _SESSION_UID_H_

#include <sys/types.h>

#include <stdio.h>

/*
 * The identity configured for a session -- a vm's guest runs as it.
 * It is set in the config -- session_uid[name] = N -- not derived: a
 * fold of the name would put two names on one number and give one
 * session another's files, which is the boundary this exists to hold.
 * The operator says the number; the monitor validates it in
 * session_uid_ok (floor, unique among sessions, absent from passwd)
 * and refuses to start on any failure.
 *
 * The floor is chosen to be readable and to collide with nothing:
 * above human users (UID_MAX 60000), above the default subuid ranges
 * (100000..199999), a round 500000 -- so 500001, 500002 read as what
 * they are.  The guest reads its number off the command line and
 * gates it on the same floor.  The signed host command line
 * (kernel/host.fragment) grants ICMP datagram sockets -- ping -- to gids
 * from this floor up, so a session can ping and nothing below it can;
 * regress/test_ping_range.sh holds the two together.
 */
#define SESSION_UID_FLOOR	500000U

/*
 * An id a session is given -- its uid, its sharers' gid -- is at or
 * above floor and below the no-id, (uid_t)-1.  0; -1 with errbuf, when
 * there is one, naming what the id is ("session_uid", "share_gid") and
 * the kind it is not ("user", "group").
 */
static inline int
session_id_range_check(const char *what, const char *kind, unsigned long id,
    unsigned long floor, char *errbuf, size_t errlen)
{
	if (id < floor) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "%s %lu is below the floor %lu",
			    what, id, floor);
		return (-1);
	}
	if (id >= (uid_t)-1) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "%s %lu is the no-%s id", what,
			    id, kind);
		return (-1);
	}
	return (0);
}

/*
 * The uid the net VM's VMM runs as: one the monitor keeps for the trunk,
 * below the floor so no session's config can name it (session_uid_ok),
 * apart from the dom0 DHCP engine's (net_dhcp.c, the floor - 1), which
 * parses the wire and must not reach the process that holds every port.
 */
#define NET_TRUNK_UID		(SESSION_UID_FLOOR - 2U)

/*
 * A NIC measure's scratch VMs': the net VM's config and kernel under a
 * uid of their own, the monitor's alone, so a measure runs beside the
 * trunk and shares nothing of its identity.
 */
#define NET_NICM_UID		(SESSION_UID_FLOOR - 3U)

/*
 * The uids of the VMs' vmm-gfx processes: one for each of the monitor's
 * slots, so no VM's vmm-gfx shares one with its VMM or with another VM's.
 * The first SESSION_GFX_LOW below the floor and the trunk's and the DHCP
 * engine's, where they always were: the system's uids below them, and the
 * subuid ranges an install laid below those, stay put.  The rest at the
 * top, below the disposables' (SESSION_DISP_UID_BASE): no session's
 * config can name one (session_config_validate), as below the floor.
 */
#define SESSION_GFX_UIDS	256U
#define SESSION_GFX_LOW		32U
#define SESSION_GFX_UID_BASE	(SESSION_UID_FLOOR - 64U)
#define SESSION_GFX_HI_BASE	(SESSION_DISP_UID_BASE - \
				    (SESSION_GFX_UIDS - SESSION_GFX_LOW))
#define SESSION_GFX_UID(slot)	((unsigned)(slot) < SESSION_GFX_LOW ? \
				    SESSION_GFX_UID_BASE + (unsigned)(slot) : \
				    SESSION_GFX_HI_BASE + (unsigned)(slot) - \
				    SESSION_GFX_LOW)
/* One of the top's: the monitor's to give a vmm-gfx alone. */
#define SESSION_GFX_UID_HI(u)	((u) >= SESSION_GFX_HI_BASE && \
				    (u) < SESSION_DISP_UID_BASE)
/* A vmm-gfx's, of either place. */
#define SESSION_GFX_UID_IS(u)	(((u) >= SESSION_GFX_UID_BASE && \
				    (u) < SESSION_GFX_UID_BASE + \
				    SESSION_GFX_LOW) || SESSION_GFX_UID_HI(u))
_Static_assert(SESSION_GFX_UID_BASE + SESSION_GFX_LOW < NET_TRUNK_UID - 1U,
    "vmm-gfx's uids are below the trunk's and the DHCP engine's");

/*
 * The gfx VM's: its VMM's uid, the monitor's alone as the trunk's is;
 * and one uid for each of its slots' vmm-gfx in dom0, below the VMs'
 * vmm-gfx uids, so no session's config names one and no slot shares one
 * with a VM's vmm-gfx or with another slot's.  Slot 1 to GFXVM_GFX_UIDS
 * (vmm/vgpu_trunk.h GFXVM_SLOTS, held equal in mon_gfxvm.c).
 */
#define GFXVM_VMM_UID		(SESSION_UID_FLOOR - 4U)
#define GFXVM_GFX_UIDS		4U
#define GFXVM_GFX_UID_BASE	(SESSION_GFX_UID_BASE - GFXVM_GFX_UIDS)
#define GFXVM_GFX_UID(slot)	(GFXVM_GFX_UID_BASE + (unsigned)(slot) - 1U)
_Static_assert(GFXVM_VMM_UID < NET_TRUNK_UID - 1U &&
    GFXVM_VMM_UID > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "the gfx VM's uid is its own");

/*
 * The screen VM's: its VMM's uid, and its vmm-gfx's in dom0, outside
 * SESSION_GFX_UID(slot), each the monitor's alone as the gfx VM's are,
 * so no session's config names one and the screen shares no uid with a
 * VM, a slot or the gfx VM.
 */
#define SCREEN_UID		(SESSION_UID_FLOOR - 5U)
#define SCREEN_GFX_UID		(SESSION_UID_FLOOR - 6U)
_Static_assert(SCREEN_GFX_UID < SCREEN_UID && SCREEN_UID < GFXVM_VMM_UID &&
    SCREEN_GFX_UID > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "the screen's uids are their own");

/*
 * ttvm's, the time travel VM's: its VMM's uid, the monitor's alone as
 * the scrub's, so no session's config names one and a VM a hostile
 * place took over owns nothing of any world's.
 */
#define TTVM_UID		(SESSION_UID_FLOOR - 7U)
_Static_assert(TTVM_UID < SCREEN_GFX_UID &&
    TTVM_UID > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "ttvm's uid is its own");

/*
 * The monitor's reader of the sensors and the batteries (privsep.c,
 * monitor_sense): a uid of its own, the monitor's alone, so the reader
 * owns nothing and no session's config can name it.
 */
#define SENSE_UID		(SESSION_UID_FLOOR - 8U)
_Static_assert(SENSE_UID < TTVM_UID &&
    SENSE_UID > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "the sensors' reader's uid is its own");

/*
 * The device VM's: its VMM's uid, the monitor's alone, so no session's
 * config names one and a VM a hostile USB device took over owns nothing of
 * any world's.
 */
#define DEVVM_UID		(SESSION_UID_FLOOR - 9U)
_Static_assert(DEVVM_UID < SENSE_UID &&
    DEVVM_UID > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "the device VM's uid is its own");

/*
 * The disk VMs', one for each container's hot-plug disk at once: slot 0
 * to DISKVM_UIDS - 1, each its VMM's uid, the monitor's alone, so no
 * session's config names one and a VM a hostile disk took over owns
 * nothing of any world's, nor of another disk's.
 */
#define DISKVM_UIDS		16U
#define DISKVM_UID(slot)	(SESSION_UID_FLOOR - 10U - (unsigned)(slot))
_Static_assert(DISKVM_UID(0) < DEVVM_UID &&
    DISKVM_UID(DISKVM_UIDS - 1) > SESSION_GFX_UID_BASE + SESSION_GFX_LOW,
    "the disk VMs' uids are their own");

/*
 * A disposable's uids: one for each of the monitor's slots, at the top of
 * the range, the monitor's alone to give (privsep.c handle_create).  At
 * the top, not below the floor: the guest runs its userland as the uid
 * and holds it to the floor.  session_uid_ok refuses one to any other
 * session, so no config names one.
 */
#define SESSION_DISP_UIDS	256U
#define SESSION_DISP_UID_BASE	((uid_t)-1 - 1U - SESSION_DISP_UIDS)
#define SESSION_DISP_UID(n)	(SESSION_DISP_UID_BASE + (unsigned)(n))
#define SESSION_DISP_UID_IS(u)	((u) >= SESSION_DISP_UID_BASE && \
				    (u) < SESSION_DISP_UID_BASE + SESSION_DISP_UIDS)

/*
 * A session name that can also be a user name and a home directory:
 * one path component of [A-Za-z0-9._-], 1..SESSION_USER_MAX bytes,
 * not starting with '-' (an option to anything) or '.' (hidden, or
 * a traversal).
 */
#define SESSION_USER_MAX	32

int	session_user_ok(const char *name);

/*
 * The sessions in a share, "name:uid,...", as they reach a VM's kernel
 * command line (swm_share_peers=, inside CMDLINE_MAX 512): a world's own
 * and INSTALL_SESSIONS_MAX (4) more, names of 16 at most and six-digit
 * uids, are 119 bytes -- they fit, barely; the monitor refuses more.
 */
#define SESSION_SHARE_PEERS_MAX	128
/* The share's group's name in each of its sessions; no session's name. */
#define SESSION_SHARE_GROUP	"share"

/*
 * A share's list of its sessions, "name:uid,..." (the monitor's, from the
 * pins), shorter than SESSION_SHARE_PEERS_MAX: each name session_user_ok's
 * -- so it splits no record, the list on a VM's command line nor a passwd
 * or group line -- and each uid a plain decimal from the floor up, below
 * the no-user value.  1 or 0.  The monitor makes no other; the VMM and the
 * guest take no other.
 */
int	session_peers_ok(const char *list);

#endif /* _SESSION_UID_H_ */
