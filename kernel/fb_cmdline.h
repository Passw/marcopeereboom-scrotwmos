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

#ifndef KERNEL_FB_CMDLINE_H
#define KERNEL_FB_CMDLINE_H

#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session_uid.h"

#include <stddef.h>
#include <stdint.h>

/*
 * The kernel command line is the one input the guest agent gets that
 * did not come from us: treat it as hostile, as it is the moment a
 * bootloader is not locked down.  Kept apart from the agent so it can
 * be handed hostile strings by a test without booting anything.
 *
 * Parses swm_fb=<kib>K@0x<addr>.  Returns 0 and fills base and size,
 * or -1 and touches nothing.
 */
int	fb_cmdline_parse(const char *line, uint64_t *base, uint64_t *size);

/*
 * Parses swm_user=<name>:<uid>:<gid> — the identity the guest's
 * userland runs as, the session_uid the launcher was given.  The name
 * must pass session_user_ok, the ids are plain decimal at or above
 * SESSION_UID_FLOOR — so neither is zero (root is never what PID 1
 * runs), nor below the floor, nor the "no user" value (uid_t)-1.
 * Returns 0 and
 * fills name (at least SESSION_USER_MAX + 1 bytes), uid and gid, or
 * -1 and touches nothing.
 */
int	user_cmdline_parse(const char *line, char *name, size_t namelen,
	    uint32_t *uid, uint32_t *gid);

/*
 * The share group the machine is told to join: the token
 * swm_share=<gid> (a decimal id at or above the floor).  Returns the
 * gid, or 0 when absent or malformed.  The guest adds it to the user so
 * the setgid shared directory is writable.
 */
uint32_t	share_cmdline_gid(const char *line);

/*
 * The share's sessions, "name:uid,...", from swm_share_peers=, into out
 * (len bytes): 0, or -1 with out "" when absent or malformed.
 */
int	share_cmdline_peers(const char *line, char *out, size_t len);

/*
 * Whether the machine has a share (a valid swm_share=<gid> token).  The
 * guest mounts the virtio-fs share only when this is set.
 */
int	share_cmdline_present(const char *line);

/*
 * Whether the machine's GPU is for computing too: the token swm_gpu=compute,
 * whole.  The guest inserts nvidia-uvm and makes its nodes only when this is
 * set.
 */
int	gpu_cmdline_compute(const char *line);

/*
 * The machine's net role, from swm_net=<role>, which only the trunk's
 * VMM (-T) writes: NET_ROLE_NONE when absent, NET_ROLE_TRUNK for
 * "trunk", -1 for anything else (the guest powers off).  The words are
 * the wire's: the VMM writes them, the agent reads them.
 */
#define NET_ROLE_KEY		"swm_net="
#define NET_ROLE_TRUNK_WORD	"trunk"
#define NET_ROLE_NONE	0
#define NET_ROLE_TRUNK	1
int	net_role_cmdline(const char *line);

/*
 * Whether the net VM takes dev.vm's link (NET_UPLINK_DEV) among its
 * wired ones, from swm_devvm=1, which only the trunk's VMM writes (-L),
 * while the owner's consent stands: 0 absent, 1, or -1 for anything else.
 */
#define NET_DEVVM_KEY		"swm_devvm="
#define NET_DEVVM_WORD		"1"
int	net_devvm_cmdline(const char *line);

/*
 * The gfx VM's role, from swm_gfx=<role>, which only the gfx VM's VMM
 * (-W) writes: GFX_ROLE_NONE when absent, GFX_ROLE_TRUNK for "trunk", -1
 * for anything else -- a role unknown or with a tail, a second token, or
 * beside a word only another machine is given (swm_net, swm_dns,
 * swm_ntp, swm_dev, swm_disk, swm_share, swm_user, swm_fb): the guest
 * powers off.
 */
#define GFX_ROLE_KEY		"swm_gfx="
#define GFX_ROLE_TRUNK_WORD	"trunk"
#define GFX_ROLE_NONE	0
#define GFX_ROLE_TRUNK	1
int	gfx_role_cmdline(const char *line);

/*
 * The device VM's role, from swm_dev=<role>, which only dev.vm's VMM (-O)
 * writes: DEV_ROLE_NONE when absent, DEV_ROLE_USB for "usb", -1 for
 * anything else -- a role unknown or with a tail, a second token, or
 * beside a word only another machine is given (swm_net, swm_dns,
 * swm_ntp, swm_gfx, swm_disk, swm_share, swm_user, swm_fb): the guest
 * powers off.
 */
#define DEV_ROLE_KEY		"swm_dev="
#define DEV_ROLE_USB_WORD	"usb"
#define DEV_ROLE_NONE	0
#define DEV_ROLE_USB	1
int	dev_role_cmdline(const char *line);

/*
 * The disk VM's role, from swm_disk=<role>, which only a disk VM's VMM
 * (-x) writes: DISK_ROLE_NONE when absent, DISK_ROLE_FUSE for "fuse",
 * -1 for anything else -- a role unknown or with a tail, a second token,
 * or beside a word only another machine is given (swm_net, swm_dns,
 * swm_ntp, swm_gfx, swm_dev, swm_share, swm_fb): the guest powers off.
 */
#define DISK_ROLE_KEY		"swm_disk="
#define DISK_ROLE_FUSE_WORD	"fuse"
#define DISK_ROLE_NONE	0
#define DISK_ROLE_FUSE	1
int	disk_role_cmdline(const char *line);

/*
 * The clients' resolver the operator named (net_dns), from
 * swm_dns=<a.b.c.d>, which only the trunk's VMM writes: 0 when absent; 1
 * with *a, host order, for one well-formed address; -1 for anything else
 * -- empty, not an address, or twice (the net VM powers off).
 */
#define NET_DNS_KEY		"swm_dns="
int	net_dns_cmdline(const char *line, uint32_t *a);

/*
 * The net VM's time servers the operator named (net_ntp), a list as the
 * trunk's VMM takes it (-P) and writes it: 1..NET_NTP_MAX dotted quads,
 * "," between, none 0.0.0.0 and none twice.  net_ntp_quads reads one at
 * *pp, into a (host order), *pp past it: the count, or -1.
 * net_ntp_cmdline reads swm_ntp=<list>: 0 when absent; the count for a
 * list that ends its token; -1 for anything else, or twice (the net VM
 * powers off).
 */
#define NET_NTP_KEY		"swm_ntp="
#define NET_NTP_MAX		4	/* NET_DHCP_NTP_MAX */
int	net_ntp_quads(const char **pp, uint32_t *a);
int	net_ntp_cmdline(const char *line, uint32_t *a);

/*
 * A client's resolver: the dns0 field, the eighth, of its ip= token
 * (client::gw:mask:::off:dns0), host order; 0 when there is none or it is
 * not an address.
 */
uint32_t	ip_dns0_cmdline(const char *line);

/*
 * Whether a dropped process's /proc/<pid>/status "Groups:" field (the
 * text after the label) is exactly the group set the guest may keep:
 * with a share, only share_gid; without one (share_gid 0), none.
 * Returns 1 if so, 0 for a botched drop.
 */
int	groups_field_ok(const char *field, uint32_t share_gid);

/*
 * The largest window we will believe in: exactly the region the
 * compositor draws into, so the VMM's announcement and this bound
 * can never drift apart.
 */
#define FB_MAX_KIB	(BUS_SHM_REGION_SIZE / 1024)

#endif /* KERNEL_FB_CMDLINE_H */
