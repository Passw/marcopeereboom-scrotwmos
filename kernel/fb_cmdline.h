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
 * did not come from us, and true the moment a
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
 * Whether the machine has a share: the token swm_share=1.  Returns 1
 * when present and whole, 0 otherwise.  The guest mounts the virtio-fs
 * share only when this is set.
 */
int	share_cmdline_present(const char *line);

/*
 * The largest window we will believe in: exactly the region the
 * compositor draws into, so the VMM's announcement and this bound
 * can never drift apart.
 */
#define FB_MAX_KIB	(BUS_SHM_REGION_SIZE / 1024)

#endif /* KERNEL_FB_CMDLINE_H */
