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
 * restore.c -- a copy read back off a place (restore.h).
 */

#include "lib/libtt/restore.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_points.h"	/* points_room, points_open_part */
#include "lib/libsession/mon_tm.h"	/* tm_place_by */

#include <sys/statvfs.h>

#include <endian.h>
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * vm's job's end, alloc bytes to move, as the monitor sets a copy's
 * (tm_place_by): past it every call fails, a VM that beats forever too.
 */
void
place_by(struct backup_vm *vm, uint64_t alloc)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	vm->by_ms = tm_place_by((uint64_t)ts.tv_sec * 1000 +
	    (uint64_t)ts.tv_nsec / 1000000, alloc);
}

/*
 * The place's header that pass opens, into p (mon_place.h's) and, when
 * asked, its bytes into hdr: 1, or 0 none there, or -1 said.
 */
int
place_hdr_opened(struct backup_vm *vm, const char *pass, struct keys_place *p,
    uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	int	h;

	if ((h = place_hdr_open(vm, pass, p, hdr)) == -1)
		warnx("place: header does not open with this password: "
		    "another world's place, or another password");
	else if (h == -2)
		warnx("place: ttvm did not answer");
	return (h < 0 ? -1 : h);
}

/*
 * The copy name's chunks off the place, each read whole (its runs' bytes,
 * the holes between zeros) and held to its manifest hash; with fd >= 0,
 * the runs' bytes written there at their offsets, holes left holes.  A
 * chunk not its hash: with bad NULL, said, and -1; else counted into
 * bad, and with fd left a hole, its bytes never written.  0, or -1 said.
 */
int
place_chunks(struct backup_vm *vm, const char *name, int fd,
    const struct keys_manifest *m, const uint8_t *runs, const uint8_t *chunks,
    struct place_bad *bad)
{
	struct keys_chunk_walk	 cw;
	uint8_t			 h[KEYS_CHUNK_HASH_LEN], *b;
	uint64_t		 ch = 1ULL << m->shift, c, k, cs, ce, off, end;
	uint64_t		 s, e, done = 0, said = 0;
	uint32_t		 ri = 0, j, n, got;
	int			 rc = -1;

	if (bad != NULL) {
		memset(bad, 0, sizeof(*bad));
		bad->chunk = ch;
	}
	if ((b = malloc(ch)) == NULL)
		return (-1);
#define RUN(i, o, l) do {						\
	memcpy(&(o), runs + 16 * (size_t)(i), 8);			\
	memcpy(&(l), runs + 16 * (size_t)(i) + 8, 8);			\
	(o) = le64toh(o);						\
	(l) = (o) + le64toh(l);						\
} while (0)
	keys_chunk_walk_init(&cw, runs, m->nruns, m->shift);
	while (keys_chunk_walk_next(&cw, &c, &k)) {
		cs = c * ch;
		ce = cs + ch < m->size ? cs + ch : m->size;
		memset(b, 0, (size_t)(ce - cs));
		/* Every run's bytes inside the chunk; ri the first not past. */
		for (j = ri; j < m->nruns; j++) {
			RUN(j, off, end);
			if (off >= ce)
				break;
			if (end <= cs) {
				ri = j + 1;
				continue;
			}
			for (s = off > cs ? off : cs, e = end < ce ? end : ce;
			    s < e; s += n) {
				n = e - s < BACKUP_READ_MAX ?
				    (uint32_t)(e - s) : BACKUP_READ_MAX;
				if (backup_vm_read(vm, name, s, n, b + (s - cs),
				    &got) != BACKUP_OK || got != n) {
					warnx("place: copy does not read "
					    "back whole");
					goto out;
				}
				done += n;
			}
		}
		keys_chunk_hash(b, (size_t)(ce - cs), h);
		if (memcmp(h, chunks + k * KEYS_CHUNK_HASH_LEN,
		    sizeof(h)) != 0) {
			if (bad == NULL) {
				warnx("place: copy is damaged: chunk "
				    "%llu (byte %llu) is not manifest's",
				    (unsigned long long)c,
				    (unsigned long long)cs);
				goto out;
			}
			if (bad->n < PLACE_BAD_KEPT)
				bad->c[bad->n] = c;
			bad->n++;
			continue;	/* a hole: never its bytes */
		}
		for (j = ri; fd >= 0 && j < m->nruns; j++) {
			RUN(j, off, end);
			if (off >= ce)
				break;
			s = off > cs ? off : cs;
			e = end < ce ? end : ce;
			if (s < e && pwrite(fd, b + (s - cs), (size_t)(e - s),
			    (off_t)s) != (ssize_t)(e - s)) {
				warn("place: copy's write");
				goto out;
			}
		}
		if (done >= said + (1ULL << 30)) {
			said = done;
			printf("place: %llu GiB\n",
			    (unsigned long long)(done >> 30));
			(void)fflush(stdout);
		}
	}
#undef RUN
	if (fd >= 0 && fsync(fd) != 0)
		warn("place: copy's fsync");
	else
		rc = 0;
out:
	free(b);
	return (rc);
}

/*
 * The open place's pins (keys_pins: the copies of an era before a
 * password change) under p's manifest key: pins, or NULL (none there, or
 * none that open: the copies of an era before do not open then).
 */
const struct keys_pins *
place_pins(struct backup_vm *vm, const struct keys_place *p)
{
	static struct keys_pins	pins;
	static uint8_t		b[KEYS_PINS_PT_MAX + KEYS_BLOB_OVERHEAD];
	size_t			len;

	if (backup_vm_get(vm, KEYS_PINS_NAME, b, sizeof(b), &len) !=
	    BACKUP_OK || keys_pins_open(p->manifest, b, len, &pins) != 0)
		return (NULL);
	return (&pins);
}

/*
 * name's manifest from the place, opened under p's manifest key, or a
 * pinned copy's under its era's (pins, not NULL: place_pins): its
 * plaintext into *pt (in the caller's buffer man), m parsed.  0; 1 the
 * place has no manifest of name (an orphan's data, or no copy); -1.
 */
int
place_manifest(struct backup_vm *vm, const struct keys_place *p,
    const struct keys_pins *pins, const char *name, uint8_t *man,
    size_t max, struct keys_manifest *m, uint8_t **pt, size_t *ptlen,
    const uint8_t **runs, const uint8_t **chunks)
{
	const struct keys_pins_era	*e = NULL;
	uint8_t				 h[KEYS_PLACE_MAN_HASH_LEN];
	char				 mn[BACKUP_NAME_MAX];
	size_t				 len;
	int				 rc;

	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	if ((rc = backup_vm_get(vm, mn, man, max, &len)) == BACKUP_ENOENT)
		return (1);
	if (rc == BACKUP_OK && pins != NULL) {
		keys_place_man_hash(man, len, h);
		e = keys_pins_key(pins, name, h);
	}
	if (rc != BACKUP_OK || keys_blob_open(e != NULL ? e->manifest :
	    p->manifest, name, man, len, pt, ptlen) != 0 ||
	    keys_manifest_parse(*pt, *ptlen, m, runs, chunks) != 0)
		return (-1);
	return (0);
}

/*
 * The copy of hour off the open place into the store sfd, as part, a .part
 * as points_clone's clone is, so a boot's sweep takes what a crash left:
 * checked whole against its manifest.  Its fd, or -1 said, no part left.
 */
int
place_copy_in(struct backup_vm *vm, const struct keys_place *p,
    const char *hour, int sfd, char part[PLACE_PART_LEN],
    struct place_bad *bad)
{
	struct keys_manifest	 m;
	struct statvfs		 sv;
	const uint8_t		*runs, *chunks;
	uint8_t			*man, *pt;
	uint64_t		 need = 0, l;
	char			 name[KEYS_COPY_NAME_LEN + 1];
	const struct keys_pins	*pins;
	size_t			 ptlen;
	uint32_t		 i, e;
	int			 fd = -1, rc;

	if (keys_copy_name(p->names, hour, name) != 0 ||
	    (man = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return (-1);
	/* A copy of an era before a password change: named by its names. */
	pins = place_pins(vm, p);
	for (e = 0; pins != NULL && e < pins->neras && (rc = place_manifest(vm,
	    p, pins, name, man, BACKUP_PAYLOAD_MAX, &m, &pt, &ptlen, &runs,
	    &chunks)) == 1; e++)
		(void)keys_copy_name(pins->era[e].names, hour, name);
	if (place_manifest(vm, p, pins, name, man, BACKUP_PAYLOAD_MAX, &m,
	    &pt, &ptlen, &runs, &chunks) != 0 || strcmp(m.hour, hour) != 0) {
		warnx("place: no copy of %s whose manifest opens", hour);
		goto out;
	}
	for (i = 0; i < m.nruns; i++) {
		memcpy(&l, runs + 16 * (size_t)i + 8, 8);
		need += le64toh(l);
	}
	/* Its data, and the store not full after it (points_room). */
	if (fstatvfs(sfd, &sv) != 0 || need / sv.f_frsize > sv.f_bavail ||
	    points_room(sv.f_bavail - need / sv.f_frsize, sv.f_blocks) ==
	    POINTS_ROOM_FULL) {
		warnx("place: store has no room for copy's %llu MiB",
		    (unsigned long long)(need >> 20));
		goto out;
	}
	/* The restore's end, from the bytes it reads. */
	place_by(vm, need);
	if (points_open_part(name, part, PLACE_PART_LEN) != 0)
		goto out;
	(void)unlinkat(sfd, part, 0);
	if ((fd = openat(sfd, part, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0 || ftruncate(fd, (off_t)m.size) != 0 ||
	    place_chunks(vm, name, fd, &m, runs, chunks, bad) != 0) {
		warnx("place: copy of %s is not restored", hour);
		if (fd >= 0)
			(void)close(fd);
		fd = -1;
		(void)unlinkat(sfd, part, 0);
	}
out:
	free(man);
	return (fd);
}

/*
 * 1 when the image fd, mapped under key as the home is, holds an XFS
 * superblock, so it opens as a home: a copy whose data is under another
 * key (a place adopted before its key was compared) maps to
 * noise, and a home replaced by it opens for no one.  The mapping is
 * the probe's alone, gone before it answers.
 */
int
home_opens(int fd, const uint8_t *key)
{
	struct dmcrypt	dc;
	char		sb[512];
	int		d, nfd, ok = 0;

	if ((d = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0)
		return (0);
	if (dmcrypt_open(d, key, KEYS_HOME_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, RESTORE_NODE, DMCRYPT_OPEN_PREFIX,
	    &dc) != 0)
		return (0);	/* d closed by it */
	if ((nfd = open(dc.node, O_RDONLY | O_CLOEXEC)) >= 0) {
		ok = read(nfd, sb, sizeof(sb)) == (ssize_t)sizeof(sb) &&
		    memcmp(sb, "XFSB", 4) == 0;
		(void)close(nfd);
	}
	(void)dmcrypt_close(&dc);
	return (ok);
}
