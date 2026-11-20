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

/*
 * restore.c -- a copy read back off a place (doc/design-byol-timetravel.md,
 * decision 10, "The tools"): its header opened by its password, a copy's
 * manifest and chunks pulled over the place's bus (ttvm's, or the bare
 * tt's place child), checked whole, into a store.  swmtool's place and
 * store restore, and tt restore.  libtt's archive has it; swmtool
 * compiles it as a source, as it does libsession's.
 */

#ifndef LIBTT_RESTORE_H
#define LIBTT_RESTORE_H

#include "lib/libkeys/keys.h"
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/mon_place.h"	/* struct keys_place */

#include <stdint.h>

/* A copy's restore in the store: <its name>.open.part. */
#define PLACE_PART_LEN	(KEYS_COPY_NAME_LEN + 16)
/* The probe's own node, home_opens'. */
#define RESTORE_NODE	"/dev/.swo-restore"

/* A copy's bad chunks, as place_chunks finds them: the first few kept. */
#define PLACE_BAD_KEPT	64
struct place_bad {
	uint64_t	c[PLACE_BAD_KEPT];	/* their indexes */
	uint64_t	n;			/* how many, all told */
	uint64_t	chunk;			/* their size */
};

/*
 * vm's job's end, alloc bytes to move, as the monitor sets a copy's
 * (tm_place_by): past it every call fails, a VM that beats forever too.
 */
void	place_by(struct backup_vm *vm, uint64_t alloc);
/*
 * The place's header that pass opens, into p and, when asked, its bytes
 * into hdr: 1, or 0 none there, or -1 said.
 */
int	place_hdr_opened(struct backup_vm *vm, const char *pass,
	    struct keys_place *p, uint8_t hdr[KEYS_PLACE_HDR_LEN]);
/*
 * The copy name's chunks off the place, each held to its manifest hash,
 * with fd >= 0 written there; a bad chunk said and -1, or with bad
 * counted.  0, or -1 said.
 */
int	place_chunks(struct backup_vm *vm, const char *name, int fd,
	    const struct keys_manifest *m, const uint8_t *runs,
	    const uint8_t *chunks, struct place_bad *bad);
/* The open place's pins under p's manifest key, or NULL. */
const struct keys_pins	*place_pins(struct backup_vm *vm,
	    const struct keys_place *p);
/*
 * name's manifest off the place, opened (a pinned era's under its key):
 * 0; 1 none of name; -1.
 */
int	place_manifest(struct backup_vm *vm, const struct keys_place *p,
	    const struct keys_pins *pins, const char *name, uint8_t *man,
	    size_t max, struct keys_manifest *m, uint8_t **pt, size_t *ptlen,
	    const uint8_t **runs, const uint8_t **chunks);
/*
 * The copy of hour off the open place into the store sfd, as part,
 * checked whole.  Its fd, or -1 said, no part left.
 */
int	place_copy_in(struct backup_vm *vm, const struct keys_place *p,
	    const char *hour, int sfd, char part[PLACE_PART_LEN],
	    struct place_bad *bad);
/* 1 when the image fd, mapped under key, holds an XFS: it opens. */
int	home_opens(int fd, const uint8_t *key);

#endif /* LIBTT_RESTORE_H */
