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

#ifndef _TT_AGENT_H_
#define _TT_AGENT_H_

#include <stddef.h>
#include <stdint.h>

/*
 * What agent.c's and serve.c's host gives them (serve): where a place
 * mounts; the place's disk, its name under /sys/block, into out (0, or
 * -1: none; NULL: a host with no disk place); and the job's point open
 * into *src (-1 when it has none), a BACKUP_* code.  ttvm's
 * (bin/swm-tt/main.c) and byol's place child's (lib/libtt/child.c).
 */
struct backup_mount;
struct agent_host {
	const char	*mnt;
	int		(*disk)(char *out, size_t len);
	unsigned	(*point)(int *src);
	/*
	 * A directory place (BACKUP_DIR, byol's): its mount put at mnt with
	 * the mount flags mf, a BACKUP_* code; BACKUP_UNFIT, why it is
	 * refused in *why (BACKUP_U_*).  NULL: none taken (ttvm).
	 */
	unsigned	(*dir)(const struct agent_host *,
			    const struct backup_mount *, unsigned long mf,
			    uint32_t *why);
};

#endif /* _TT_AGENT_H_ */
