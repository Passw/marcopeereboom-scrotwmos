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
 * main.c -- swm-backup as PID 1 of the backup VM
 * (doc/design-timemachine-place.md, "The backup VM"): devtmpfs and sysfs
 * mounted, the bus opened, dom0's commands (vmm/backup_wire.h) served
 * one at a time, the power off at DONE or when the bus is gone.  The bus
 * is the lowest-numbered virtio console port, as swm-scrub finds its own
 * (bin/swm-scrub/main.c, port_open).
 *
 * The disks are swm-vmm's: the place's (-b) read-write, a USB disk; the
 * point (-r) read-only, told apart by sysfs's ro.  A USB place is the
 * filesystem whose UUID MOUNT names, on the disk or one of its
 * partitions, mounted at PLACE_MNT nosuid, nodev, noexec; the place is
 * the directory below it MOUNT names, reached with no symlink and not
 * above the mount.  XXX NFS and SMB places.
 */

#include <sys/file.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <dirent.h>
#include <endian.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/openat2.h>

#include "place.h"

#define PORT_TRIES	50
#define PACE_MS		100
#define DISK_TRIES	50
#define PLACE_MNT	"/place"
#define UUID_TEXT	37		/* 36 and its NUL */

static int	port_fd = -1;
static int	place_fd = -1;		/* the place's directory */
static int	lock_fd = -1;
static int	src_fd = -1;		/* the point */
static unsigned	probe;
static int	netpub;		/* NFS and SMB: no RENAME_NOREPLACE there */
/* The copies at MOUNT, and those published since: any other is a writer's. */
static char	*known;
static size_t	 nknown, known_max;

static int
port_open(void)
{
	char		 buf[4096], path[300];
	struct dirent64	*e;
	unsigned int	 dev, port, bdev, bport;
	char		 tail;
	ssize_t		 n, i;
	int		 d, t, fd = -1;

	for (t = 0; fd < 0 && t < PORT_TRIES; t++) {
		if (t > 0)
			(void)poll(NULL, 0, PACE_MS);
		if ((d = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
			continue;
		path[0] = '\0';
		bdev = bport = UINT_MAX;
		while ((n = getdents64(d, buf, sizeof(buf))) > 0)
			for (i = 0; i < n; i += e->d_reclen) {
				e = (struct dirent64 *)(void *)(buf + i);
				if (sscanf(e->d_name, "vport%up%u%c", &dev,
				    &port, &tail) == 2 && (dev < bdev ||
				    (dev == bdev && port < bport)) &&
				    snprintf(path, sizeof(path), "/dev/%s",
				    e->d_name) < (int)sizeof(path)) {
					bdev = dev;
					bport = port;
				}
			}
		(void)close(d);
		if (path[0] != '\0')
			fd = open(path, O_RDWR | O_CLOEXEC);
	}
	return (fd);
}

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
static _Atomic uint64_t	beat_written;
static atomic_int	beat_on;
static pthread_t	beat_thr;
static int		beating;

static void
progress_send(uint64_t written)
{
	struct backup_hdr	h;
	uint64_t		le;

	backup_hdr_set(&h, BACKUP_PROGRESS, sizeof(le));
	le = htole64(written);
	(void)write_full(port_fd, &h, sizeof(h));
	(void)write_full(port_fd, &le, sizeof(le));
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
			progress_send(atomic_load(&beat_written));
	}
	return (NULL);
}

static void
beat_start(void)
{
	atomic_store(&beat_written, 0);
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

/* A COPY's bytes so far, for the beat's next PROGRESS. */
static void
progress(uint64_t written)
{
	atomic_store(&beat_written, written);
}

/* sysfs's one-line file, its first byte, or -1. */
static int
sys_byte(const char *path)
{
	char	c;
	int	fd, n;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = (int)read(fd, &c, 1);
	(void)close(fd);
	return (n == 1 ? c : -1);
}

/*
 * A virtio disk vdX: its name into out, the read-only one when ro, tried
 * tries times PACE_MS apart.
 */
static int
disk_find(int ro, int tries, char *out, size_t len)
{
	struct dirent	*de;
	char		 p[PATH_MAX];
	DIR		*d;
	int		 t, found = 0;

	for (t = 0; !found && t < tries; t++) {
		if (t > 0)
			(void)poll(NULL, 0, PACE_MS);
		if ((d = opendir("/sys/block")) == NULL)
			continue;
		while (!found && (de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "vd", 2) != 0)
				continue;
			(void)snprintf(p, sizeof(p), "/sys/block/%s/ro",
			    de->d_name);
			if (sys_byte(p) == (ro ? '1' : '0') &&
			    snprintf(out, len, "%s", de->d_name) < (int)len)
				found = 1;
		}
		(void)closedir(d);
	}
	return (found ? 0 : -1);
}

/* The 16 bytes of a UUID as text, lower case, 8-4-4-4-12. */
static void
uuid_text(const uint8_t *u, char out[UUID_TEXT])
{
	(void)snprintf(out, UUID_TEXT, "%02x%02x%02x%02x-%02x%02x-%02x%02x-"
	    "%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4],
	    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14],
	    u[15]);
}

/*
 * The file system on dev, by its superblock: its type and UUID, or -1.
 * XFS, ext4 and btrfs, the ones that keep holes and a link.
 */
static int
fs_ident(const char *dev, const char **type, char uuid[UUID_TEXT])
{
	static uint8_t	sb[65536 + 4096];
	ssize_t		n;
	int		fd;

	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = pread(fd, sb, sizeof(sb), 0);
	(void)close(fd);
	if (n >= 512 && memcmp(sb, "XFSB", 4) == 0) {
		*type = "xfs";
		uuid_text(sb + 32, uuid);
		return (0);
	}
	if (n >= 1024 + 0x78 && sb[1024 + 0x38] == 0x53 &&
	    sb[1024 + 0x39] == 0xef) {
		*type = "ext4";
		uuid_text(sb + 1024 + 0x68, uuid);
		return (0);
	}
	if (n >= 65536 + 0x48 && memcmp(sb + 65536 + 0x40, "_BHRfS_M",
	    8) == 0) {
		*type = "btrfs";
		uuid_text(sb + 65536 + 0x20, uuid);
		return (0);
	}
	return (-1);
}

/* The place's directory below the mount, no symlink, no other mount. */
static unsigned
place_dir(const char *path)
{
	struct open_how	how;
	int		mnt;

	if ((mnt = open(PLACE_MNT, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (BACKUP_IO);
	memset(&how, 0, sizeof(how));
	how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
	place_fd = (int)syscall(SYS_openat2, mnt, path[0] != '\0' ? path :
	    ".", &how, sizeof(how));
	(void)close(mnt);
	return (place_fd >= 0 ? BACKUP_OK : BACKUP_ABSENT);
}

/*
 * An NFS or SMB target: its address (an IP, v4 or v6) out of addr, held
 * to what an address is, the kernel's own mount(2), nothing between: NFS
 * 4.2 (holes, a punch, SEEK_DATA and a clone are 4.2's), soft so a gone
 * server is an error, not a hang; SMB 3.1.1, the password wiped by the
 * caller after.  ABSENT when the server does not answer.
 */
static unsigned
mount_net(const struct backup_mount *m)
{
	struct in6_addr	 a6;
	char		 ip[INET6_ADDRSTRLEN + 1], opts[640], src[300];
	const char	*p, *e, *type, *sub = "";
	size_t		 n;
	int		 rc;

	if (memchr(m->addr, '\0', sizeof(m->addr)) == NULL ||
	    memchr(m->path, '\0', sizeof(m->path)) == NULL ||
	    memchr(m->user, '\0', sizeof(m->user)) == NULL ||
	    memchr(m->pass, '\0', sizeof(m->pass)) == NULL)
		return (BACKUP_BAD);
	if (m->kind == BACKUP_NFS) {
		/* "<IP>:/<export>"; a v6 address in brackets. */
		p = m->addr[0] == '[' ? m->addr + 1 : m->addr;
		e = m->addr[0] == '[' ? strchr(p, ']') : strchr(p, ':');
		if (e == NULL || (m->addr[0] == '[' && e[1] != ':') ||
		    (m->addr[0] == '[' ? e[2] : e[1]) != '/')
			return (BACKUP_BAD);
	} else {
		/* "//<IP>/<share>[/<dir>]": the share, and below it. */
		if (strncmp(m->addr, "//", 2) != 0)
			return (BACKUP_BAD);
		p = m->addr + 2;
		if ((e = strchr(p, '/')) == NULL || e[1] == '\0' ||
		    e[1] == '/')
			return (BACKUP_BAD);
		if ((sub = strchr(e + 1, '/')) == NULL)
			sub = "";
	}
	if ((n = (size_t)(e - p)) == 0 || n >= sizeof(ip))
		return (BACKUP_BAD);
	memcpy(ip, p, n);
	ip[n] = '\0';
	if (inet_pton(AF_INET, ip, &a6) != 1 && inet_pton(AF_INET6, ip,
	    &a6) != 1)
		return (BACKUP_BAD);
	if (m->kind == BACKUP_NFS) {
		type = "nfs4";
		(void)snprintf(src, sizeof(src), "%s", m->addr);
		rc = snprintf(opts, sizeof(opts), "vers=4.2,addr=%s,soft,"
		    "timeo=100,retrans=3", ip);
	} else {
		type = "cifs";
		(void)snprintf(src, sizeof(src), "%.*s",
		    (int)(sub[0] != '\0' ? (size_t)(sub - m->addr) :
		    strlen(m->addr)), m->addr);
		/* No comma in a field: it would be another option. */
		if (strchr(m->user, ',') != NULL ||
		    strchr(m->pass, ',') != NULL || strchr(sub, ',') != NULL)
			return (BACKUP_BAD);
		rc = snprintf(opts, sizeof(opts), "ip=%s,unc=%s,username=%s,"
		    "password=%s,vers=3.1.1,cache=none,actimeo=0%s%s", ip,
		    src, m->user, m->pass, sub[0] != '\0' ? ",prefixpath=" :
		    "", sub[0] != '\0' ? sub + 1 : "");
	}
	if (rc < 0 || (size_t)rc >= sizeof(opts))
		return (BACKUP_BAD);
	if ((mkdir(PLACE_MNT, 0700) != 0 && errno != EEXIST) ||
	    mount(src, PLACE_MNT, type, MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    opts) != 0) {
		rc = errno;
		explicit_bzero(opts, sizeof(opts));
		warnx("mount %s: %s", type, strerror(rc));
		return (rc == ETIMEDOUT || rc == EHOSTUNREACH ||
		    rc == ECONNREFUSED || rc == ENETUNREACH ||
		    rc == ENOENT ? BACKUP_ABSENT : BACKUP_IO);
	}
	explicit_bzero(opts, sizeof(opts));
	netpub = 1;
	return (place_dir(m->path));
}

/*
 * The USB place: its file system by UUID, or with uuid "" the one file
 * system the place disk holds (none or two: ABSENT), mounted; its
 * directory open; the UUID into got.
 */
static unsigned
mount_usb(const struct backup_mount *m, char got[UUID_TEXT])
{
	struct dirent	*de;
	const char	*type, *ft = NULL;
	char		 disk[32], dev[PATH_MAX], p[PATH_MAX], fdev[PATH_MAX];
	char		 uuid[UUID_TEXT];
	DIR		*d = NULL;
	int		 n = 0, first = 1;

	if (memchr(m->uuid, '\0', sizeof(m->uuid)) == NULL ||
	    memchr(m->path, '\0', sizeof(m->path)) == NULL ||
	    disk_find(0, DISK_TRIES, disk, sizeof(disk)) != 0)
		return (BACKUP_ABSENT);
	/* The whole disk first, then each partition sysfs lists under it. */
	(void)snprintf(p, sizeof(p), "/sys/block/%s", disk);
	for (;;) {
		if (first) {
			(void)snprintf(dev, sizeof(dev), "/dev/%s", disk);
			first = 0;
			d = opendir(p);
		} else {
			if (d == NULL || (de = readdir(d)) == NULL)
				break;
			if (strncmp(de->d_name, disk, strlen(disk)) != 0)
				continue;
			(void)snprintf(dev, sizeof(dev), "/dev/%s",
			    de->d_name);
		}
		if (fs_ident(dev, &type, uuid) != 0 || (m->uuid[0] != '\0' &&
		    strcmp(uuid, m->uuid) != 0))
			continue;
		if (n++ == 0) {
			(void)snprintf(fdev, sizeof(fdev), "%s", dev);
			(void)snprintf(got, UUID_TEXT, "%s", uuid);
			ft = type;
		}
	}
	if (d != NULL)
		(void)closedir(d);
	if (n != 1)
		return (BACKUP_ABSENT);
	if ((mkdir(PLACE_MNT, 0700) != 0 && errno != EEXIST) ||
	    mount(fdev, PLACE_MNT, ft, MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0) {
		warn("mount %s", fdev);
		return (BACKUP_IO);
	}
	return (place_dir(m->path));
}

static void
do_mount(const void *pl, uint32_t len)
{
	struct backup_mount	m;
	char			disk[32], dev[PATH_MAX];
	char			uuid[BACKUP_UUID_TEXT];
	uint64_t		free = 0, size = 0;
	unsigned		code;

	if (len != sizeof(m) || place_fd >= 0) {
		(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
		return;
	}
	memcpy(&m, pl, sizeof(m));
	memset(uuid, 0, sizeof(uuid));
	code = m.kind == BACKUP_USB ? mount_usb(&m, uuid) :
	    m.kind == BACKUP_NFS || m.kind == BACKUP_SMB ? mount_net(&m) :
	    BACKUP_BAD;
	explicit_bzero(&m, sizeof(m));
	/*
	 * The point, when the VM has one: a copy's source.  The disks probed
	 * before /init ran, so one look: none is a VM for init, list,
	 * restore or the scrub, which booted none.
	 */
	if (code == BACKUP_OK && disk_find(1, 1, disk, sizeof(disk)) == 0 &&
	    (snprintf(dev, sizeof(dev), "/dev/%s", disk) >= (int)sizeof(dev) ||
	    (src_fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0))
		code = BACKUP_IO;
	if (code == BACKUP_OK) {
		probe = place_probe(place_fd);
		if ((probe & BACKUP_P_NEED) != BACKUP_P_NEED)
			code = BACKUP_REFUSED;
	}
	if (code == BACKUP_OK && (lock_fd = place_lock(place_fd)) < 0)
		code = BACKUP_LOCKED;
	if (code == BACKUP_OK) {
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

/* dom0's commands until DONE, or the bus gone. */
static void
serve(void)
{
	struct backup_hdr	 h;
	char			*pl;

	if ((pl = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return;
	for (;;) {
		if (read_full(port_fd, &h, sizeof(h)) != 0 ||
		    h.magic != BACKUP_MAGIC || h.version != BACKUP_VERSION ||
		    h.zero != 0 || h.len > BACKUP_PAYLOAD_MAX ||
		    read_full(port_fd, pl, h.len) != 0)
			break;
		beat_start();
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
			free(pl);
			return;
		default:
			(void)reply(BACKUP_BAD, 0, 0, 0, NULL, 0);
			break;
		}
	}
	free(pl);
}

int
main(void)
{
	/*
	 * devtmpfs, for the port's and the disks' nodes, and sysfs, for
	 * which disk is which.  With either mount failed there is no port
	 * or no disk: said on the console, then the power off, which dom0
	 * reads as no reply.
	 */
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("devtmpfs");
	else if ((mkdir("/sys", 0555) != 0 && errno != EEXIST) ||
	    mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		warn("sysfs");
	else if ((port_fd = port_open()) >= 0) {
		place_tick = progress;
		serve();
		(void)fsync(port_fd);
	}
	if (place_fd >= 0)
		(void)close(place_fd);
	if (lock_fd >= 0)
		(void)close(lock_fd);
	sync();
	(void)umount2(PLACE_MNT, 0);
	(void)reboot(RB_POWER_OFF);
	for (;;)
		(void)poll(NULL, 0, -1);
}
