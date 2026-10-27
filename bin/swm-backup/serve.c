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
 * serve.c -- the wire's guest end (serve.h): each command's record held
 * to its type's length and every name to its field before a byte of it
 * is used, then the place's work (place.c) done and answered.
 */

#include <arpa/inet.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "place.h"
#include "serve.h"

static int	port_fd = -1;
static int	place_fd = -1;		/* the place's directory */
static int	lock_fd = -1;
static int	src_fd = -1;		/* the point */
static unsigned	probe;
static int	ro;		/* MOUNT's BACKUP_MOUNT_RO: nothing written */
static int	netpub;		/* NFS and SMB: no RENAME_NOREPLACE there */
/* The copies at MOUNT, and those published since: any other is a writer's. */
static char	*known;
static size_t	 nknown, known_max;

static int
read_full(int fd, void *buf, size_t len)
{
	char	*p = buf;
	ssize_t	 n;

	while (len > 0) {
		if ((n = read(fd, p, len)) < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (-1);
		p += n;
		len -= (size_t)n;
	}
	return (0);
}

static int
write_full(int fd, const void *buf, size_t len)
{
	const char	*p = buf;
	ssize_t		 n;

	while (len > 0) {
		if ((n = write(fd, p, len)) < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (-1);
		p += n;
		len -= (size_t)n;
	}
	return (0);
}

/*
 * The beat: while a command runs, a thread of its own sends a
 * PROGRESS each BACKUP_PROGRESS_S, inside a long system call too (a
 * mount's log replay, the base's clone, a punch, the last fsync, the
 * rename), so dom0's limit times the silence of this agent, not of the
 * place's disk.  Only the thread writes the bus while it beats; reply
 * stops it first.  dom0's own end for the job caps the whole.
 */
static atomic_int	beat_on;
static pthread_t	beat_thr;
static int		beating;

static void
progress_send(void)
{
	struct backup_hdr	h;

	backup_hdr_set(&h, BACKUP_PROGRESS, 0);
	(void)write_full(port_fd, &h, sizeof(h));
}

static void *
beat(void *arg)
{
	int	i;

	(void)arg;
	while (atomic_load(&beat_on)) {
		for (i = 0; i < BACKUP_PROGRESS_S * 10 &&
		    atomic_load(&beat_on); i++)
			(void)poll(NULL, 0, 100);
		if (atomic_load(&beat_on))
			progress_send();
	}
	return (NULL);
}

static void
beat_start(void)
{
	atomic_store(&beat_on, 1);
	beating = pthread_create(&beat_thr, NULL, beat, NULL) == 0;
}

static void
beat_stop(void)
{
	atomic_store(&beat_on, 0);
	if (beating)
		(void)pthread_join(beat_thr, NULL);
	beating = 0;
}

static int
reply(unsigned code, unsigned flags, uint64_t a, uint64_t b,
    const void *extra, size_t elen)
{
	struct backup_hdr	h;
	struct backup_reply	r;

	beat_stop();

	backup_hdr_set(&h, BACKUP_REPLY, (uint32_t)(sizeof(r) + elen));
	memset(&r, 0, sizeof(r));
	r.code = code;
	r.flags = flags;
	r.a = a;
	r.b = b;
	if (write_full(port_fd, &h, sizeof(h)) != 0 ||
	    write_full(port_fd, &r, sizeof(r)) != 0 ||
	    (elen > 0 && write_full(port_fd, extra, elen) != 0))
		return (-1);
	return (0);
}

/*
 * MOUNT's fields NUL-ended, its kind one the agent knows, at most one
 * flag: 1 when so.
 */
static int
mount_ok(const struct backup_mount *m)
{
	return ((m->kind == BACKUP_USB || m->kind == BACKUP_NFS ||
	    m->kind == BACKUP_SMB) && (m->flags == 0 ||
	    m->flags == BACKUP_MOUNT_RO || m->flags == BACKUP_MOUNT_MAKE) &&
	    memchr(m->uuid, '\0', sizeof(m->uuid)) != NULL &&
	    memchr(m->path, '\0', sizeof(m->path)) != NULL &&
	    memchr(m->addr, '\0', sizeof(m->addr)) != NULL &&
	    memchr(m->user, '\0', sizeof(m->user)) != NULL &&
	    memchr(m->pass, '\0', sizeof(m->pass)) != NULL);
}

/*
 * Nothing of the place kept, after a MOUNT that failed: no command after
 * it reaches a place whose lock this agent does not hold.
 */
static void
place_drop(void)
{
	if (place_fd >= 0)
		(void)close(place_fd);
	if (lock_fd >= 0)
		(void)close(lock_fd);
	if (src_fd >= 0)
		(void)close(src_fd);
	place_fd = lock_fd = src_fd = -1;
	free(known);
	known = NULL;
	nknown = known_max = 0;
	probe = 0;
	netpub = 0;
	ro = 0;
	agent_unmount();
}

static void
do_mount(const void *pl, uint32_t len)
{
	struct backup_mount	m;
	char			uuid[BACKUP_UUID_TEXT];
	uint64_t		free = 0, size = 0;
	unsigned		code;

	if (len != sizeof(m) || place_fd >= 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	memcpy(&m, pl, sizeof(m));
	memset(uuid, 0, sizeof(uuid));
	code = mount_ok(&m) ? agent_mount(&m, uuid, &place_fd, &netpub) :
	    BACKUP_BAD;
	ro = (m.flags & BACKUP_MOUNT_RO) != 0;
	explicit_bzero(&m, sizeof(m));
	/*
	 * Read-only: no point, no probe (it writes), no lock (it is a file
	 * made), no sweep (it unlinks): a full, capped or read-only place
	 * reads back, and nothing on it changes.
	 */
	if (code == BACKUP_OK && !ro)
		code = agent_point(&src_fd);
	if (code == BACKUP_OK && !ro) {
		probe = place_probe(place_fd);
		if ((probe & BACKUP_P_NEED) != BACKUP_P_NEED)
			code = BACKUP_REFUSED;
	}
	if (code == BACKUP_OK && !ro && (lock_fd = place_lock(place_fd)) < 0)
		code = BACKUP_LOCKED;
	if (code == BACKUP_OK && !ro) {
		place_sweep(place_fd);
		known_max = BACKUP_PAYLOAD_MAX;
		if ((known = malloc(known_max)) == NULL ||
		    place_copies(place_fd, known, known_max, &nknown) !=
		    BACKUP_OK)
			code = BACKUP_IO;
	}
	if (code == BACKUP_OK)
		code = place_room(place_fd, &free, &size);
	(void)reply(code, probe, free, size, uuid, code == BACKUP_OK ?
	    sizeof(uuid) : 0);
	if (code != BACKUP_OK)
		place_drop();
}

/* 1 when name was there at MOUNT or published since. */
static int
known_has(const char *name)
{
	size_t	i;

	for (i = 0; i < nknown; i += BACKUP_COPY_NAME + 1)
		if (strcmp(known + i, name) == 0)
			return (1);
	return (0);
}

/* A name in a payload: BACKUP_NAME_MAX bytes, NUL inside. */
static const char *
pl_name(const void *pl, uint32_t len)
{
	if (len < BACKUP_NAME_MAX || memchr(pl, '\0', BACKUP_NAME_MAX) == NULL)
		return (NULL);
	return (pl);
}

static void
do_get(const void *pl, uint32_t len)
{
	const char	*n = pl_name(pl, len);
	char		*buf;
	size_t		 got = 0;
	unsigned	 code;

	if (n == NULL || len != BACKUP_NAME_MAX || place_fd < 0 ||
	    (buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	code = place_get(place_fd, n, buf, BACKUP_PAYLOAD_MAX -
	    sizeof(struct backup_reply), &got);
	(void)reply(code, 0, got, 0, buf, code == BACKUP_OK ? got : 0);
	free(buf);
}

static void
do_list(uint32_t len)
{
	char		*buf;
	size_t		 got = 0;
	unsigned	 code;

	if (len != 0 || place_fd < 0 ||
	    (buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	code = place_list(place_fd, buf, BACKUP_PAYLOAD_MAX -
	    sizeof(struct backup_reply), &got);
	(void)reply(code, 0, got, 0, buf, code == BACKUP_OK ? got : 0);
	free(buf);
}

static void
do_unlink(const char *pl, uint32_t len)
{
	uint64_t	gone = 0;
	uint32_t	i;
	unsigned	code = BACKUP_OK, c;

	if (len == 0 || len % BACKUP_NAME_MAX != 0 || place_fd < 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	for (i = 0; i < len; i += BACKUP_NAME_MAX) {
		if (pl_name(pl + i, len - i) == NULL) {
			code = BACKUP_BAD;
			break;
		}
		c = place_unlink(place_fd, pl + i);
		if (c == BACKUP_OK)
			gone++;
		else if (c != BACKUP_ENOENT && code == BACKUP_OK)
			code = c;
	}
	if (code == BACKUP_OK && fsync(place_fd) != 0)
		code = BACKUP_IO;
	(void)reply(code, 0, gone, 0, NULL, 0);
}

static void
do_copy(const char *pl, uint32_t len)
{
	struct backup_copy		 c;
	const struct backup_range	*r;
	char				 part[BACKUP_PART_LEN];
	uint64_t			 need = 0, free, size, written = 0;
	uint32_t			 i;
	unsigned			 code;

	if (len < sizeof(c) || place_fd < 0 || src_fd < 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	memcpy(&c, pl, sizeof(c));
	/* The runs and the manifest are the rest, exactly. */
	if (c.nranges > (len - sizeof(c)) / sizeof(*r) ||
	    (uint64_t)c.nranges * sizeof(*r) + c.manlen != len - sizeof(c) ||
	    memchr(c.name, '\0', sizeof(c.name)) == NULL ||
	    memchr(c.base, '\0', sizeof(c.base)) == NULL ||
	    (c.base[0] != '\0' && (probe & BACKUP_P_CLONE) == 0)) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	r = (const void *)(pl + sizeof(c));
	for (i = 0; i < c.nranges; i++)
		if (r[i].data)
			need += r[i].len;
	if ((code = place_room(place_fd, &free, &size)) == BACKUP_OK &&
	    !place_fits(need + c.manlen, free, size))
		code = BACKUP_FULL;
	if (code == BACKUP_OK)
		code = place_write(place_fd, src_fd, &c, r,
		    pl + sizeof(c) + (size_t)c.nranges * sizeof(*r), part,
		    &written);
	(void)reply(code, 0, written, 0, part, code == BACKUP_OK ?
	    sizeof(part) : 0);
}

/*
 * A copy written, published: first the lock still held and no copy
 * there that was not at MOUNT (another writer, or a lock the server
 * lost); either one, the .part files removed and OTHER.
 */
static void
do_publish(const char *pl, uint32_t len)
{
	struct backup_publish	 p;
	char			*now;
	size_t			 n, i;
	unsigned		 code = BACKUP_OK;

	if (len != sizeof(p) || place_fd < 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	memcpy(&p, pl, sizeof(p));
	if (memchr(p.name, '\0', sizeof(p.name)) == NULL ||
	    memchr(p.part, '\0', sizeof(p.part)) == NULL ||
	    !backup_copy_name_ok(p.name) || (now = malloc(known_max)) == NULL) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	if (!place_held(lock_fd) ||
	    place_copies(place_fd, now, known_max, &n) != BACKUP_OK)
		code = BACKUP_OTHER;
	for (i = 0; code == BACKUP_OK && i < n; i += BACKUP_COPY_NAME + 1)
		if (!known_has(now + i))
			code = BACKUP_OTHER;
	free(now);
	if (code == BACKUP_OK)
		code = place_publish(place_fd, p.name, p.part, netpub);
	else
		place_abort(place_fd, p.name, p.part);
	if (code == BACKUP_OK && nknown + BACKUP_COPY_NAME + 1 <= known_max) {
		memcpy(known + nknown, p.name, BACKUP_COPY_NAME + 1);
		nknown += BACKUP_COPY_NAME + 1;
	}
	(void)reply(code, 0, 0, 0, NULL, 0);
}

static void
do_read(const char *pl, uint32_t len)
{
	struct backup_read	 rd;
	void			*buf;
	uint32_t		 got = 0;
	unsigned		 code;

	if (len != sizeof(rd) || place_fd < 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	memcpy(&rd, pl, sizeof(rd));
	/* Aligned: O_DIRECT reads into nothing else. */
	if (memchr(rd.name, '\0', sizeof(rd.name)) == NULL ||
	    rd.len > BACKUP_READ_MAX || (rd.flags & ~BACKUP_READ_DIRECT) != 0 ||
	    posix_memalign(&buf, 4096, rd.len > 0 ? rd.len : 1) != 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	code = place_read(place_fd, rd.name, rd.off, rd.len,
	    (rd.flags & BACKUP_READ_DIRECT) != 0, buf, &got);
	(void)reply(code, 0, got, 0, buf, code == BACKUP_OK ? got : 0);
	free(buf);
}

static void
do_put(const char *pl, uint32_t len)
{
	const char	*n = pl_name(pl, len);

	if (n == NULL || place_fd < 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	(void)reply(place_put(place_fd, n, pl + BACKUP_NAME_MAX,
	    len - BACKUP_NAME_MAX), 0, 0, 0, NULL, 0);
}

void
serve(int port)
{
	struct backup_hdr	 h;
	char			*pl;

	port_fd = port;
	if ((pl = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return;
	for (;;) {
		if (read_full(port_fd, &h, sizeof(h)) != 0 ||
		    h.magic != BACKUP_MAGIC || h.version != BACKUP_VERSION ||
		    h.zero != 0 || h.len > BACKUP_PAYLOAD_MAX ||
		    read_full(port_fd, pl, h.len) != 0)
			break;
		beat_start();
		/* A read-only place: no command that writes. */
		if (ro && (h.type == BACKUP_PUT || h.type == BACKUP_UNLINK ||
		    h.type == BACKUP_COPY || h.type == BACKUP_PUBLISH)) {
			(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
			continue;
		}
		switch (h.type) {
		case BACKUP_MOUNT:
			do_mount(pl, h.len);
			break;
		case BACKUP_GET:
			do_get(pl, h.len);
			break;
		case BACKUP_PUT:
			do_put(pl, h.len);
			break;
		case BACKUP_LIST:
			do_list(h.len);
			break;
		case BACKUP_UNLINK:
			do_unlink(pl, h.len);
			break;
		case BACKUP_COPY:
			do_copy(pl, h.len);
			break;
		case BACKUP_PUBLISH:
			do_publish(pl, h.len);
			break;
		case BACKUP_READ:
			do_read(pl, h.len);
			break;
		case BACKUP_DONE:
			if (place_fd >= 0)
				(void)syncfs(place_fd);
			(void)reply(BACKUP_OK, 0, 0, 0, NULL, 0);
			goto done;
		default:
			(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
			break;
		}
	}
done:
	free(pl);
	/* Nothing of the place held open: main.c unmounts it next. */
	if (place_fd >= 0)
		(void)close(place_fd);
	if (lock_fd >= 0)
		(void)close(lock_fd);
	if (src_fd >= 0)
		(void)close(src_fd);
	place_fd = lock_fd = src_fd = -1;
}

unsigned
net_args(const struct backup_mount *m, char *src, size_t slen,
    const char **type, char *opts, size_t olen)
{
	struct in6_addr	 a6;
	char		 ip[INET6_ADDRSTRLEN + 1];
	const char	*p, *e, *sub = "";
	size_t		 n;
	int		 rc;

	if (m->kind == BACKUP_NFS) {
		/* "<IP>:/<export>"; a v6 address in brackets. */
		p = m->addr[0] == '[' ? m->addr + 1 : m->addr;
		e = m->addr[0] == '[' ? strchr(p, ']') : strchr(p, ':');
		if (e == NULL || (m->addr[0] == '[' && e[1] != ':') ||
		    (m->addr[0] == '[' ? e[2] : e[1]) != '/')
			return (BACKUP_BAD);
	} else if (m->kind == BACKUP_SMB) {
		/* "//<IP>/<share>[/<dir>]": the share, and below it. */
		if (strncmp(m->addr, "//", 2) != 0)
			return (BACKUP_BAD);
		p = m->addr + 2;
		if ((e = strchr(p, '/')) == NULL || e[1] == '\0' ||
		    e[1] == '/')
			return (BACKUP_BAD);
		if ((sub = strchr(e + 1, '/')) == NULL)
			sub = "";
	} else
		return (BACKUP_BAD);
	if ((n = (size_t)(e - p)) == 0 || n >= sizeof(ip))
		return (BACKUP_BAD);
	memcpy(ip, p, n);
	ip[n] = '\0';
	if (inet_pton(AF_INET, ip, &a6) != 1 && inet_pton(AF_INET6, ip,
	    &a6) != 1)
		return (BACKUP_BAD);
	if (m->kind == BACKUP_NFS) {
		*type = "nfs4";
		rc = snprintf(src, slen, "%s", m->addr);
		if (rc < 0 || (size_t)rc >= slen)
			return (BACKUP_BAD);
		rc = snprintf(opts, olen, "vers=4.2,addr=%s,soft,timeo=100,"
		    "retrans=3", ip);
	} else {
		*type = "cifs";
		rc = snprintf(src, slen, "%.*s", (int)(sub[0] != '\0' ?
		    (size_t)(sub - m->addr) : strlen(m->addr)), m->addr);
		if (rc < 0 || (size_t)rc >= slen)
			return (BACKUP_BAD);
		/* No comma in a field: it would be another option. */
		if (strchr(m->user, ',') != NULL ||
		    strchr(m->pass, ',') != NULL || strchr(m->addr, ',') != NULL)
			return (BACKUP_BAD);
		rc = snprintf(opts, olen, "ip=%s,unc=%s,username=%s,"
		    "password=%s,vers=3.1.1,cache=none,actimeo=0%s%s", ip,
		    src, m->user, m->pass, sub[0] != '\0' ? ",prefixpath=" :
		    "", sub[0] != '\0' ? sub + 1 : "");
	}
	if (rc < 0 || (size_t)rc >= olen) {
		explicit_bzero(opts, olen);
		return (BACKUP_BAD);
	}
	return (BACKUP_OK);
}
