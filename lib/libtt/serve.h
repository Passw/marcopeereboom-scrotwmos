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

#ifndef _TT_SERVE_H_
#define _TT_SERVE_H_

/*
 * serve -- dom0's commands (vmm/backup_wire.h) on the bus, one at a time,
 * each record checked whole before a field of it is used, until DONE or
 * the bus is gone.  The disks and the point are h's (agent.h), the
 * mount agent.c's, so a host test serves with its own.
 */

#include <stddef.h>

#include "agent.h"
#include "vmm/backup_wire.h"

void	serve(int port, const struct agent_host *ah);

/*
 * agent.c's: the place m names mounted (read-only with BACKUP_MOUNT_RO),
 * its directory open into *dfd (place_open, made with BACKUP_MOUNT_MAKE),
 * a USB place's UUID into uuid; *net 1 when the directory is on NFS or
 * SMB, by its file system, whatever the place's kind (no
 * RENAME_NOREPLACE there).  m's fields are NUL-ended, its kind and
 * flags known.  A BACKUP_* code; BACKUP_UNFIT, why in *why.
 */
unsigned	agent_mount(const struct agent_host *h,
		    const struct backup_mount *m, char uuid[BACKUP_UUID_TEXT],
		    int *dfd, int *net, uint32_t *why);
/* agent.c's: the place unmounted, after a failed MOUNT and at the end. */
void		agent_unmount(const struct agent_host *h);

/*
 * An NFS or SMB target of m as mount(2) takes it: its source, type and
 * options, the address an IP (v4 or v6) and nothing in a field that
 * would be another option.  OK, or BAD.
 */
unsigned	net_args(const struct backup_mount *m, char *src, size_t slen,
		    const char **type, char *opts, size_t olen);

#endif /* _TT_SERVE_H_ */
