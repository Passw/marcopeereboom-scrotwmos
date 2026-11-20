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

#ifndef _TT_PLACE_H_
#define _TT_PLACE_H_

/*
 * place -- what swm-backup does in a backup place
 * (doc/design-timemachine-place.md, "Copying"), on the place's directory
 * dfd, the point read from src.  No mount and no wire: agent.c and
 * serve.c have those, so a host test runs these on any directory.  Each
 * returns a BACKUP_* code (vmm/backup_wire.h).
 */

#include <stddef.h>
#include <stdint.h>

#include "vmm/backup_wire.h"

/*
 * The place's directory: path below mnt, a leading "/" mnt itself, each
 * part reached with no link followed and no other mount crossed, ".."
 * refused; with make PLACE_MAKE_ALL (place init's), each part not there
 * made first, mode 0700; PLACE_MAKE_LEAF (the world's share's, in a
 * session's directory), the last part alone, its parent there.  Its fd,
 * or -1 with errno.
 */
#define PLACE_MAKE_NONE	0
#define PLACE_MAKE_ALL	1
#define PLACE_MAKE_LEAF	2
int	place_open(int mnt, const char *path, int make);
/* MOUNT's flags' make (PLACE_MAKE_*). */
int	place_make_mode(unsigned flags);
/* The probe: BACKUP_P_* for what the place's filesystem does. */
unsigned int	place_probe(int dfd);
/*
 * The lock file, held on the fd it returns (an OFD write lock on the
 * whole file: NFS and SMB carry it to the server, and taking it again on
 * its own fd is a no-op, so place_held tells whether it still holds);
 * -1 when another holds it.
 */
int	place_held(int fd);
int	place_lock(int dfd);
/*
 * Every *.part removed, and every orphan: a copy's data with no manifest
 * or a manifest with no data (backup_copy_name_ok), the other half's
 * stat ENOENT, nothing else (an error is the place's, not an orphan's);
 * .nfs* (a file open when unlinked) left.
 */
void	place_sweep(int dfd);
/*
 * The copies there, those with both files, each name NUL-ended; IO when
 * a half's stat fails other than ENOENT.
 */
int	place_copies(int dfd, char *buf, size_t max, size_t *len);
/* free and size, bytes, of the place's filesystem. */
int	place_room(int dfd, uint64_t *free, uint64_t *size);
/* 1 when need bytes leave the smaller of 5% and 64 GiB free. */
int	place_fits(uint64_t need, uint64_t free, uint64_t size);

/* A file of the place into buf, at most max bytes, its length in *len. */
int	place_get(int dfd, const char *name, void *buf, size_t max,
	    size_t *len);
/* A small file written whole: name.part, fsync, renamed over name. */
int	place_put(int dfd, const char *name, const void *buf, size_t len);
/* The place's names (backup_name_ok ones), each NUL-ended, into buf. */
int	place_list(int dfd, char *buf, size_t max, size_t *len);
int	place_unlink(int dfd, const char *name);

/*
 * A copy written, not published: c's runs r from src (the point) into
 * name.<part>.part, reflinked from c->base first unless that is "", and
 * its manifest into name.<part>.m.part, each fsynced; part a new random
 * suffix (so a write an NFS server applies late lands only in an
 * orphan).  Any error from a write, an fsync or a close removes both;
 * no fsync is tried twice.  *written the bytes written.
 */
int	place_write(int dfd, int src, const struct backup_copy *c,
	    const struct backup_range *r, const void *man,
	    char part[BACKUP_PART_LEN], uint64_t *written);
/*
 * The copy place_write wrote, published: its data as name, then its
 * manifest as name.m, by RENAME_NOREPLACE, or with linkpub by link then
 * unlink (NFS and SMB), then the directory fsynced.  EXISTS when a name
 * is taken; the .part files removed on any failure.
 */
int	place_publish(int dfd, const char *name, const char *part,
	    int linkpub);
/* The .part files place_write left for name and part, removed. */
void	place_abort(int dfd, const char *name, const char *part);
/*
 * len bytes of name from off into buf, nothing of it cached: the file's
 * cache dropped first, and with direct O_DIRECT, IO when the file system
 * has none.  A hole reads as zeros.  *got the bytes.
 */
int	place_read(int dfd, const char *name, uint64_t off, uint32_t len,
	    int direct, void *buf, uint32_t *got);

#endif /* _TT_PLACE_H_ */
