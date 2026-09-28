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

#ifndef _LIBSESSION_DOM0_FSTAB_H_
#define _LIBSESSION_DOM0_FSTAB_H_

#include <stdio.h>

/*
 * The dom0 world disks, from /etc/scrotwmos/dom0.fstab (the world's sealed
 * config, served by the stub).  One line per disk: <device> <mountpoint>
 * <fstype> [opts], opts a comma word from {ro, noexec, crypt}.  <device> is
 * a path or LABEL=<name> (an XFS or a LUKS2 label; the dom0 has no udev).
 *
 * Two passes, one parser:
 *   - PID 1, before the privsep fork, mounts the plain lines
 *     (dom0_fstab_mount_plain) and skips the crypt lines;
 *   - the root monitor, after it has read the boot handoff, opens each crypt
 *     line (the layer-1 swmdata FDE) with the disk key and mounts the mapping.
 * MS_NOSUID|MS_NODEV|MS_NOEXEC are forced on every mount: the dom0 runs
 * nothing from a world's disk ("noexec" in opts is taken, and changes
 * nothing).
 */
#define DOM0_FSTAB_PATH		"/etc/scrotwmos/dom0.fstab"

struct dom0_fstab_ent {
	char		dev[256];	/* path or LABEL=<name> */
	char		mnt[256];
	char		fs[64];
	unsigned long	flags;		/* MS_* */
	int		crypt;		/* opts had "crypt" */
};

/*
 * Next line of f into *e, skipping comments and blank lines.  1 read; -1
 * a line refused, warned (fewer than three fields, or a mount point not
 * /swmdata or /srv/<name>), which the caller counts and reads on past;
 * 0 at end.
 */
int	dom0_fstab_next(FILE *f, struct dom0_fstab_ent *e);

/*
 * Resolve e->dev (path or LABEL=) to a device path in out.  0; -1 no such
 * disk in time; -2 more than one with the label (each named, at once).
 * out is written only on 0.
 */
int	dom0_fstab_resolve(const struct dom0_fstab_ent *e, char *out,
	    size_t outlen);

/* Make e->mnt (two levels) and mount src there with e's flags.  0, or -1. */
int	dom0_fstab_mount_one(const struct dom0_fstab_ent *e, const char *src);

/* PID 1: mount every plain line; crypt lines are the monitor's. */
void	dom0_fstab_mount_plain(void);

#endif /* _LIBSESSION_DOM0_FSTAB_H_ */
