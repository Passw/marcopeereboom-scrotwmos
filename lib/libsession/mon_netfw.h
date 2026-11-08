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

#ifndef _SESSION_MON_NETFW_H_
#define _SESSION_MON_NETFW_H_

/*
 * mon_netfw -- the machine's firmware for the net VM's NICs
 * (passed whole).  The dom0 holds no NIC driver;
 * the trunk's kernel does, and asks for the files its NICs need.  The
 * stub laid the machine's checked set (KEYS_BLOB_FIRMWARE) under the
 * dom0's /lib/firmware, and its network cards' files again under
 * KEYS_FIRMWARE_NETVM; the trunk is given those alone, read again
 * into records (keys_firmware_rec) and laid as the stub lays them
 * (keys_firmware_cpio), its second initramfs: -i and its digest -I, as a
 * whole GPU's gpu-fw.  Never the early microcode, which is the host
 * CPU's.
 */

#include <stddef.h>

struct session_config;

/*
 * The archive of every regular file under dir (the dom0's
 * /lib/firmware/netvm, named as under /lib/firmware) for cfg, the trunk's: a sealed memfd, read-only, in
 * initrd_fd, its sha256 in initrd_hash.  1; 0 with why in line for a
 * tree that does not read, holds anything but files and directories or
 * is past KEYS_FIRMWARE_MAX, nothing left open; 0 and line "" for an
 * empty or absent tree, which has nothing to give.
 */
int	mon_netfw_open(const char *dir, struct session_config *cfg,
	    char *line, size_t len);

#endif
