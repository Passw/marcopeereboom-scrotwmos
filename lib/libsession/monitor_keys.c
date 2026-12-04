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
 * Monitor-held world master.  See monitor_keys.h.  The master, the screen
 * hash, the disk key and the home key live in one struct on pages of their
 * own (mmap), mlock'd, MADV_DONTDUMP and MADV_WIPEONFORK, in the root
 * monitor only.  The stub hands them to the kernel as an appended initrd;
 * the kernel unpacks it to KEYS_HANDOFF_PATH in the rootfs.  This reads the
 * file once (post-fork), then zeroes and unlinks it.
 */

#include "lib/libsession/monitor_keys.h"

#include "lib/libkeys/keys.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/sealed.h"
#include "lib/libsession/session.h"	/* SESSION_IMAGE_LABEL_MAX */
#include "lib/libsession/world_mark.h"
#include "lib/libcompat/le.h"

_Static_assert(SESSION_IMAGE_LABEL_MAX == KEYS_DATA_ID_MAX,
    "an image label is a keys_data_key id");

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * The held secrets, on pages of their own: madvise and mlock work on whole
 * pages, so static arrays (which share pages with other data and are not
 * page-aligned) could not be advised at all -- MADV_DONTDUMP failed EINVAL.
 */
struct monitor_secrets {
	uint8_t	master[KEYS_MASTER_LEN];
	uint8_t	screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN];	/* until swmdata opens */
	uint8_t	home[KEYS_HOME_KEY_LEN];	/* the world's home image */
	/* In the wiped pages too: a forked child reads "none held". */
	int	present;
	int	disk_present;
	int	home_present;
	/* The place record a job starts from (monitor_keys_place_scratch). */
	struct keys_place_rec	place;
	/*
	 * A world's file being sealed (monitor_keys_world_seal): the world's
	 * record, the state it carries, its body's plaintext.
	 */
	struct keys_place_rec	world;
	struct keys_world_state	state;
	uint8_t			pt[KEYS_WORLD_PT_LEN];
};
static struct monitor_secrets	*ms;

/*
 * One mapping (the place record's Wi-Fi passwords are a page of their
 * own, a world's file's plaintext sixteen): every secret and every flag
 * is wiped on fork.
 */
_Static_assert(sizeof(struct monitor_secrets) <= 32 * 4096,
    "the monitor's secrets fit thirty-two pages");
#ifndef MADV_WIPEONFORK
#error "MADV_WIPEONFORK is how a session child is kept from the keys"
#endif

/*
 * Map, pin and advise the secret pages once, before they hold a secret.  A
 * failed map or mlock refuses to hold the master (fail closed: encrypted
 * sessions then refuse).  MADV_WIPEONFORK: the monitor forks every session
 * child, which must not inherit the master, even until its exec.
 */
static int
secrets_map(void)
{
	if (ms != NULL)
		return (0);
	ms = mmap(NULL, sizeof(*ms), PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ms == MAP_FAILED) {
		ms = NULL;
		warn("monitor keys: mmap");
		return (-1);
	}
	if (mlock(ms, sizeof(*ms)) != 0) {
		warn("monitor keys: mlock; not holding the master");
		(void)munmap(ms, sizeof(*ms));
		ms = NULL;
		return (-1);
	}
#ifdef MADV_DONTDUMP
	if (madvise(ms, sizeof(*ms), MADV_DONTDUMP) != 0)
		warn("monitor keys: MADV_DONTDUMP");
#endif
	/*
	 * Fail closed: a monitor that cannot keep the keys out of the session
	 * children it forks holds none (encrypted sessions then refuse).
	 */
	if (madvise(ms, sizeof(*ms), MADV_WIPEONFORK) != 0) {
		warn("monitor keys: MADV_WIPEONFORK; not holding the master");
		(void)munlock(ms, sizeof(*ms));
		(void)munmap(ms, sizeof(*ms));
		ms = NULL;
		return (-1);
	}
	return (0);
}

int
monitor_keys_ingest(const uint8_t *buf, size_t len)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN], home[KEYS_HOME_KEY_LEN];
	int	rv = -1, have_home;

	if (keys_handoff_parse(buf, len, master, screen, disk, home,
	    &have_home) != 0)
		goto out;
	if (secrets_map() != 0)
		goto out;
	memcpy(ms->master, master, sizeof(ms->master));
	memcpy(ms->screen, screen, sizeof(ms->screen));
	memcpy(ms->disk, disk, sizeof(ms->disk));
	memcpy(ms->home, home, sizeof(ms->home));
	ms->present = 1;
	ms->disk_present = 1;
	ms->home_present = have_home;
	rv = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(screen, sizeof(screen));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(home, sizeof(home));
	return (rv);
}

/*
 * Destroy the handoff file: overwrite its data with zeros, fsync, unlink.
 * The rootfs is tmpfs/ramfs, so the write lands on the very page cache page
 * that held the payload; the unlink then frees it (and init_on_free zeroes
 * it again).  A file longer than a handoff is not one: its first
 * KEYS_HANDOFF_LEN bytes are zeroed, and the unlink frees the rest.  Only a
 * file the monitor solely owns reaches here (see monitor_keys_load).  Best
 * effort: a failure is logged, never fatal.
 */
static void
handoff_destroy(const char *path, int fd, off_t size)
{
	uint8_t	z[KEYS_HANDOFF_LEN];
	size_t	len = sizeof(z);

	if (size < (off_t)len)
		len = (size_t)size;
	memset(z, 0, sizeof(z));
	if (pwrite(fd, z, len, 0) != (ssize_t)len)
		warn("monitor keys: zero %s", path);
	if (fsync(fd) != 0)
		warn("monitor keys: fsync %s", path);
	if (unlink(path) != 0)
		warn("monitor keys: unlink %s", path);
}

int
monitor_keys_load(const char *path)
{
	uint8_t		buf[KEYS_HANDOFF_LEN + 1];
	struct stat	sb;
	ssize_t		n;
	int		fd, rv = -1;

	/*
	 * O_NOFOLLOW: a symlink at the handoff name is refused, never followed
	 * (ELOOP), and neither it nor its target is touched.  O_RDWR: root
	 * opens the 0400 file for the wipe below.  O_NONBLOCK: a device node
	 * at the name (a tty waiting for carrier) cannot stall the open.
	 */
	fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		if (errno != ENOENT)
			warn("monitor keys: open %s", path);
		return (-1);	/* no handoff: boot on, encrypted sessions fail */
	}
	if (fstat(fd, &sb) != 0) {
		warn("monitor keys: fstat %s", path);
		(void)close(fd);
		return (-1);
	}
	/*
	 * The monitor destroys only a file it solely owns: a regular file with
	 * one link, owned by the monitor's uid (root).  Anything else is
	 * refused and left alone: a special file, a file of another owner, or
	 * one name of an inode that has another.  Zeroing such a file could
	 * destroy data that is not the handoff.  (The signed cmdline makes /
	 * 0755 and sets fs.protected_hardlinks, so only root can put a second
	 * name on the kernel's file.)
	 */
	if (!S_ISREG(sb.st_mode) || sb.st_uid != geteuid() ||
	    sb.st_nlink != 1) {
		warnx("monitor keys: %s is not a regular file with one link "
		    "owned by uid %u; refusing, left alone", path,
		    (unsigned)geteuid());
		(void)close(fd);
		return (-1);
	}
	/*
	 * The monitor owns it alone.  The kernel's file is also closed to
	 * group and other and exactly KEYS_HANDOFF_LEN bytes of a valid
	 * handoff.  A file that fails any of these is refused, and destroyed
	 * all the same: it may hold key material.
	 */
	if ((sb.st_mode & 077) != 0)
		warnx("monitor keys: %s has mode %04o; refusing", path,
		    (unsigned)(sb.st_mode & 07777));
	else if (sb.st_size != (off_t)KEYS_HANDOFF_LEN)
		warnx("monitor keys: %s is %lld bytes, not %u; refusing", path,
		    (long long)sb.st_size, (unsigned)KEYS_HANDOFF_LEN);
	else if ((n = pread(fd, buf, sizeof(buf), 0)) !=
	    (ssize_t)KEYS_HANDOFF_LEN)
		warnx("monitor keys: %s: read %zd bytes; refusing", path, n);
	else if (monitor_keys_ingest(buf, (size_t)n) != 0)
		warnx("monitor keys: %s: bad handoff; refusing", path);
	else
		rv = 0;
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	handoff_destroy(path, fd, sb.st_size);
	(void)close(fd);
	if (rv == 0)
		warnx("monitor keys: boot handoff consumed");
	return (rv);
}

int
monitor_keys_have(void)
{
	return (ms != NULL && ms->present);
}

int
monitor_keys_session_key(const char *id, uint8_t *out, size_t outlen)
{
	if (!monitor_keys_have() || out == NULL || outlen != KEYS_DATA_KEY_LEN)
		return (-1);
	return (keys_data_key(ms->master, id, out));
}

/*
 * rel beneath rootfd, whole, into buf: its length, or -1 (not read, or
 * longer than max).
 */
static ssize_t
file_whole(int rootfd, const char *rel, uint8_t *buf, size_t max)
{
	ssize_t	n = 0;
	size_t	len = 0;
	uint8_t	more;
	int	fd;

	if ((fd = openat_beneath(rootfd, rel, O_RDONLY, 0, 0)) < 0)
		return (-1);
	while (len < max && (n = read(fd, buf + len, max - len)) > 0)
		len += (size_t)n;
	if (n >= 0 && read(fd, &more, 1) != 0)
		n = -1;
	(void)close(fd);
	return (n < 0 ? -1 : (ssize_t)len);
}

size_t
monitor_keys_world_seal(int rootfd, int storefd,
    const struct keys_place_rec *rec, const uint8_t *key, uint64_t gen,
    uint8_t *out, size_t cap)
{
	struct keys_world_state	*s;
	ssize_t			 c, h;
	uint8_t			 hb[KEYS_CONFIG_HOST_MAX + 1];
	size_t			 n, rv = 0;

	if (!monitor_keys_have())
		return (0);
	s = &ms->state;
	memset(s, 0, sizeof(*s));
	memset(ms->pt, 0, sizeof(ms->pt));
	s->rec = *rec;
	/*
	 * The settings, the Wi-Fi networks and the phrase's time: the
	 * world's, not a place's.
	 */
	if (monitor_keys_place(storefd, &ms->world) < 0 ||
	    (c = file_whole(rootfd, KEYS_CONFIG_CONF_FILE, s->conf,
	    sizeof(s->conf))) < 0 ||
	    (h = file_whole(rootfd, KEYS_CONFIG_HOST_FILE, hb,
	    sizeof(hb))) < 0)
		goto out;
	/* /etc/hostname as it is kept: one name, a newline after it or none. */
	if (h > 0 && hb[h - 1] == '\n')
		h--;
	if ((size_t)h > sizeof(s->host))
		goto out;
	memcpy(s->host, hb, (size_t)h);
	s->rec.settings = ms->world.settings;
	memcpy(s->rec.wifi, ms->world.wifi, sizeof(s->rec.wifi));
	s->rec.phrase = ms->world.phrase;
	s->conflen = (size_t)c;
	s->hostlen = (size_t)h;
	if ((n = keys_world_state_build(s, ms->pt + KEYS_WORLD_BODY_HDR,
	    KEYS_WORLD_BODY_LEN)) != 0)
		rv = keys_world_seal(ms->master, key, gen, ms->pt, n, out,
		    cap);
out:
	explicit_bzero(&ms->world, sizeof(ms->world));
	explicit_bzero(s, sizeof(*s));
	explicit_bzero(ms->pt, sizeof(ms->pt));
	return (rv);
}

int
monitor_keys_mark(struct world_mark *m)
{
	uint8_t	key[KEYS_DATA_KEY_LEN];

	if (!monitor_keys_have() ||
	    keys_data_key(ms->master, MONITOR_KEYS_MARK_ID, key) != 0)
		return (-1);
	world_mark_from(key, m);
	explicit_bzero(key, sizeof(key));
	return (0);
}

int
monitor_keys_screen_verify(const char *pass)
{
	if (!monitor_keys_have())
		return (-1);
	return (keys_screen_verify(ms->master, pass, ms->screen));
}

int
monitor_keys_home_key(uint8_t *out, size_t outlen)
{
	if (!monitor_keys_have() || !ms->home_present || out == NULL ||
	    outlen != KEYS_HOME_KEY_LEN)
		return (-1);
	memcpy(out, ms->home, KEYS_HOME_KEY_LEN);
	return (0);
}

int
monitor_keys_point_name(const char *label, const char *hour, char *out)
{
	out[0] = '\0';
	if (!monitor_keys_have())
		return (-1);
	return (keys_point_name(ms->master, label, hour, out));
}

int
monitor_keys_tt_dir(const char *session, char *out)
{
	out[0] = '\0';
	if (!monitor_keys_have())
		return (-1);
	return (keys_tt_dir(ms->master, session, out));
}

int
monitor_keys_take_disk_key(uint8_t *out, size_t outlen)
{
	if (ms == NULL || !ms->disk_present || out == NULL ||
	    outlen != KEYS_DISK_KEY_LEN)
		return (-1);
	memcpy(out, ms->disk, KEYS_DISK_KEY_LEN);
	explicit_bzero(ms->disk, sizeof(ms->disk));
	ms->disk_present = 0;
	return (0);
}

int
monitor_keys_gpu(int dirfd, const struct gpu_rom_id *id,
    struct gpu_rom_rec *rec, struct gpu_rom_note *note, int *has_note)
{
	int	rc;

	*has_note = 0;
	if (!monitor_keys_have() || dirfd < 0)
		return (1);
	/* A note that does not open would hide who last had the GPU. */
	if ((rc = gpu_rom_note_read(dirfd, ms->master, id, note)) == -1)
		return (-1);
	*has_note = rc == 0;
	return (gpu_rom_rec_read(dirfd, ms->master, id, rec));
}

size_t
monitor_keys_gpu_note(const struct gpu_rom_note *note, char *name,
    uint8_t *out, size_t cap)
{
	if (!monitor_keys_have())
		return (0);
	return (gpu_rom_note_seal(ms->master, note, name, out, cap));
}

size_t
monitor_keys_gpu_rec(const struct gpu_rom_rec *rec, char *name, uint8_t *out,
    size_t cap)
{
	if (!monitor_keys_have())
		return (0);
	return (gpu_rom_rec_seal(ms->master, rec, name, out, cap));
}

int
monitor_keys_gpu_note_name(const struct gpu_rom_id *id, char *name)
{
	if (!monitor_keys_have())
		return (-1);
	return (gpu_rom_note_name(ms->master, id, name));
}

int
monitor_keys_gpu_rec_name(const struct gpu_rom_id *id, char *name)
{
	if (!monitor_keys_have())
		return (-1);
	return (gpu_rom_rec_name(ms->master, id, name));
}

int
monitor_keys_gpu_list(int dirfd, struct gpu_rom_rec *out, size_t max,
    size_t *n, size_t *more)
{
	*n = *more = 0;
	if (!monitor_keys_have())
		return (1);
	return (gpu_rom_rec_list(dirfd, ms->master, out, max, n, more));
}

int
monitor_keys_hot_seal(const struct keys_hotplug *h, uint8_t *tag)
{
	if (!monitor_keys_have())
		return (-1);
	return (keys_hotplug_seal(ms->master, h, tag));
}

int
monitor_keys_hot_open(const uint8_t *tag, struct keys_hotplug *h)
{
	memset(h, 0, sizeof(*h));
	if (!monitor_keys_have())
		return (-1);
	return (keys_hotplug_open(ms->master, tag, h));
}

int
monitor_keys_hot_key(const uint8_t *id, uint8_t *key)
{
	if (!monitor_keys_have())
		return (-1);
	return (keys_hotplug_key(ms->master, id, key));
}

/*
 * The record's plaintext: a magic, the id (its own name's), the count,
 * and whether its file system is made (1) or still due (0).
 */
#define HOT_REC_MAGIC	"SWHR"
#define HOT_REC_LEN	(4 + KEYS_HOTPLUG_ID_LEN + 8 + 1)

int
monitor_keys_hot_rec(int dirfd, const uint8_t *id, uint64_t *gen, int *made)
{
	uint8_t	pt[HOT_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	int	rc;

	*gen = 0;
	*made = 1;
	if (!monitor_keys_have() || dirfd < 0)
		return (1);
	if (keys_hotplug_name(ms->master, id, name) != 0)
		return (-1);
	if ((rc = sealed_read(dirfd, ms->master, name, pt, sizeof(pt))) != 0)
		return (rc);
	if (memcmp(pt, HOT_REC_MAGIC, 4) != 0 ||
	    memcmp(pt + 4, id, KEYS_HOTPLUG_ID_LEN) != 0 ||
	    pt[HOT_REC_LEN - 1] > 1)
		return (-1);
	*gen = le_get64(pt + 4 + KEYS_HOTPLUG_ID_LEN);
	*made = pt[HOT_REC_LEN - 1];
	return (0);
}

int
monitor_keys_hot_put(int dirfd, const struct keys_hotplug *h, int made)
{
	uint8_t	pt[HOT_REC_LEN], blob[KEYS_BLOB_OVERHEAD + HOT_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	n;

	if (!monitor_keys_have() || dirfd < 0 || keys_hotplug_name(ms->master,
	    h->id, name) != 0)
		return (-1);
	memcpy(pt, HOT_REC_MAGIC, 4);
	memcpy(pt + 4, h->id, KEYS_HOTPLUG_ID_LEN);
	le_put64(pt + 4 + KEYS_HOTPLUG_ID_LEN, h->gen);
	pt[HOT_REC_LEN - 1] = made != 0;
	if ((n = keys_blob_seal(ms->master, name, pt, sizeof(pt), blob,
	    sizeof(blob))) == 0)
		return (-1);
	return (sealed_put(dirfd, name, blob, n));
}

int
monitor_keys_nic(int dirfd, const struct gpu_rom_id *id,
    struct gpu_nic_rec *rec)
{
	if (!monitor_keys_have() || dirfd < 0)
		return (1);
	return (gpu_nic_rec_read(dirfd, ms->master, id, rec));
}

size_t
monitor_keys_nic_rec(const struct gpu_nic_rec *rec, char *name, uint8_t *out,
    size_t cap)
{
	if (!monitor_keys_have())
		return (0);
	return (gpu_nic_rec_seal(ms->master, rec, name, out, cap));
}

int
monitor_keys_nic_name(const struct gpu_rom_id *id, char *name)
{
	if (!monitor_keys_have())
		return (-1);
	return (gpu_nic_rec_name(ms->master, id, name));
}

int
monitor_keys_nic_list(int dirfd, struct gpu_nic_rec *out, size_t max,
    size_t *n, size_t *more)
{
	*n = *more = 0;
	if (!monitor_keys_have())
		return (1);
	return (gpu_nic_rec_list(dirfd, ms->master, out, max, n, more));
}

/*
 * The uplink's consent's plaintext: a magic, the adapter's identity, its
 * vendor and product ids as the record has them.
 */
#define UPLINK_REC_MAGIC	"SWUL"
#define UPLINK_REC_MAGIC_LEN	4
#define UPLINK_REC_ID		UPLINK_REC_MAGIC_LEN
#define UPLINK_REC_VENDOR	(UPLINK_REC_ID + MONITOR_UPLINK_ID)
#define UPLINK_REC_PRODUCT	(UPLINK_REC_VENDOR + MONITOR_UPLINK_HEX)
#define UPLINK_REC_LEN		(UPLINK_REC_PRODUCT + MONITOR_UPLINK_HEX)

int
monitor_keys_uplink(int dirfd, struct monitor_uplink_rec *r)
{
	uint8_t	pt[UPLINK_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	int	rc;

	memset(r, 0, sizeof(*r));
	if (!monitor_keys_have() || dirfd < 0)
		return (1);
	if (keys_blob_name(ms->master, KEYS_BLOB_UPLINK, NULL, name) != 0)
		return (-1);
	if ((rc = sealed_read(dirfd, ms->master, name, pt, sizeof(pt))) != 0)
		return (rc);
	memcpy(r->id, pt + UPLINK_REC_ID, MONITOR_UPLINK_ID);
	memcpy(r->vendor, pt + UPLINK_REC_VENDOR, MONITOR_UPLINK_HEX);
	memcpy(r->product, pt + UPLINK_REC_PRODUCT, MONITOR_UPLINK_HEX);
	if (memcmp(pt, UPLINK_REC_MAGIC, UPLINK_REC_MAGIC_LEN) != 0 ||
	    r->vendor[MONITOR_UPLINK_HEX - 1] != '\0' ||
	    r->product[MONITOR_UPLINK_HEX - 1] != '\0') {
		memset(r, 0, sizeof(*r));
		return (-1);
	}
	return (0);
}

int
monitor_keys_uplink_put(int dirfd, const struct monitor_uplink_rec *r)
{
	uint8_t	pt[UPLINK_REC_LEN], blob[KEYS_BLOB_OVERHEAD + UPLINK_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	n;

	if (!monitor_keys_have() || dirfd < 0 || keys_blob_name(ms->master,
	    KEYS_BLOB_UPLINK, NULL, name) != 0)
		return (-1);
	memcpy(pt, UPLINK_REC_MAGIC, UPLINK_REC_MAGIC_LEN);
	memcpy(pt + UPLINK_REC_ID, r->id, MONITOR_UPLINK_ID);
	memcpy(pt + UPLINK_REC_VENDOR, r->vendor, MONITOR_UPLINK_HEX);
	memcpy(pt + UPLINK_REC_PRODUCT, r->product, MONITOR_UPLINK_HEX);
	if ((n = keys_blob_seal(ms->master, name, pt, sizeof(pt), blob,
	    sizeof(blob))) == 0)
		return (-1);
	return (sealed_put(dirfd, name, blob, n));
}

int
monitor_keys_uplink_drop(int dirfd)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (!monitor_keys_have() || dirfd < 0 || keys_blob_name(ms->master,
	    KEYS_BLOB_UPLINK, NULL, name) != 0)
		return (-1);
	if (unlinkat(dirfd, name, 0) != 0)
		return (errno == ENOENT ? 1 : -1);
	return (fsync(dirfd) == 0 ? 0 : -1);
}

int
monitor_keys_share(int storefd, uint8_t *key, size_t keylen, char *label,
    size_t labellen)
{
	uint8_t	 blob[KEYS_BLOB_OVERHEAD + KEYS_SHARE_BLOB_LEN + 1], *pt;
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	size_t	 ptlen, n;
	ssize_t	 r;
	int	 fd, rv = -1;

	if (key == NULL || keylen != KEYS_SHARE_KEY_LEN || label == NULL ||
	    labellen <= SESSION_IMAGE_LABEL_MAX)
		return (-1);
	/* No master: no world, so no share of one. */
	if (!monitor_keys_have())
		return (1);
	if (keys_blob_name(ms->master, KEYS_BLOB_SHARE, NULL, name) != 0)
		return (-1);
	/* O_NONBLOCK: a FIFO planted at the name cannot stall the open. */
	if ((fd = openat(storefd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	r = read(fd, blob, sizeof(blob));
	(void)close(fd);
	if (r > 0 && keys_blob_open(ms->master, name, blob, (size_t)r, &pt,
	    &ptlen) == 0 && ptlen == KEYS_SHARE_BLOB_LEN) {
		n = strnlen((char *)pt + KEYS_SHARE_KEY_LEN,
		    SESSION_IMAGE_LABEL_MAX);
		memcpy(label, pt + KEYS_SHARE_KEY_LEN, n);
		label[n] = '\0';
		if (n == 0)
			rv = 1;		/* "none": the world does not share */
		else if (session_image_label_valid(label) &&
		    strchr(label, '/') == NULL) {
			memcpy(key, pt, KEYS_SHARE_KEY_LEN);
			rv = 0;
		}
	}
	explicit_bzero(blob, sizeof(blob));	/* held the share key */
	return (rv);
}

int
monitor_keys_kernels(char *name, uint8_t *key, size_t keylen)
{
	if (name == NULL || key == NULL || keylen != KEYS_DATA_KEY_LEN)
		return (-1);
	if (!monitor_keys_have())
		return (1);
	if (keys_blob_name(ms->master, KEYS_BLOB_KERNELS, NULL, name) != 0 ||
	    keys_data_key(ms->master, name, key) != 0)
		return (-1);
	return (0);
}

int
monitor_keys_place(int storefd, struct keys_place_rec *r)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	memset(r, 0, sizeof(*r));
	if (!monitor_keys_have())
		return (1);
	if (keys_blob_name(ms->master, KEYS_BLOB_PLACE, NULL, name) != 0)
		return (-1);
	return (place_rec_load(storefd, name, ms->master, r));
}

int
monitor_keys_place_write(int storefd, const struct keys_place_rec *r)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (!monitor_keys_have() ||
	    keys_blob_name(ms->master, KEYS_BLOB_PLACE, NULL, name) != 0)
		return (-1);
	return (place_rec_store(storefd, name, ms->master, r));
}

int
monitor_keys_place_reseal(int storefd)
{
	struct keys_place_rec	r;
	char			name[KEYS_BLOB_NAME_LEN + 1];
	int			rc;

	if (!monitor_keys_have() ||
	    keys_blob_name(ms->master, KEYS_BLOB_PLACE, NULL, name) != 0 ||
	    faccessat(storefd, name, F_OK, AT_SYMLINK_NOFOLLOW) != 0)
		return (1);
	/* "none" (1) is resealed as none, its settings with it. */
	if ((rc = monitor_keys_place(storefd, &r)) < 0)
		return (-1);
	rc = monitor_keys_place_write(storefd, &r);
	explicit_bzero(&r, sizeof(r));
	return (rc);
}

int
monitor_keys_place_move(int storefd, int dirfd, const char *dir)
{
	uint8_t	m[KEYS_MASTER_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	int	rc;

	if (!monitor_keys_have())
		return (1);
	if (keys_blob_name(ms->master, KEYS_BLOB_PLACE, NULL, name) != 0 ||
	    keys_tt_master(ms->master, dir, m) != 0)
		return (-1);
	rc = place_rec_move(storefd, name, ms->master, dirfd, m);
	explicit_bzero(m, sizeof(m));
	return (rc);
}

int
monitor_keys_rec(int dirfd, const char *dir, struct keys_place_rec *r)
{
	uint8_t	m[KEYS_MASTER_LEN];
	int	rv;

	memset(r, 0, sizeof(*r));
	if (!monitor_keys_have())
		return (1);
	if (keys_tt_master(ms->master, dir, m) != 0)
		return (-1);
	rv = place_rec_load(dirfd, PLACE_REC, m, r);
	explicit_bzero(m, sizeof(m));
	return (rv);
}

int
monitor_keys_rec_write(int dirfd, const char *dir,
    const struct keys_place_rec *r)
{
	uint8_t	m[KEYS_MASTER_LEN];
	int	rv;

	if (!monitor_keys_have() || keys_tt_master(ms->master, dir, m) != 0)
		return (-1);
	rv = place_rec_store(dirfd, PLACE_REC, m, r);
	explicit_bzero(m, sizeof(m));
	return (rv);
}

int
monitor_keys_screen_hash(uint8_t *out, size_t outlen)
{
	if (out == NULL || outlen != KEYS_SCREEN_HASH_LEN ||
	    !monitor_keys_have())
		return (-1);
	memcpy(out, ms->screen, KEYS_SCREEN_HASH_LEN);
	return (0);
}

int
monitor_keys_rec_reseal(int dirfd, const char *dir)
{
	struct keys_place_rec	r;
	int			rc;

	if (!monitor_keys_have() || faccessat(dirfd, PLACE_REC, F_OK,
	    AT_SYMLINK_NOFOLLOW) != 0)
		return (1);
	/* "none" (1) is resealed as none, F11's switch with it. */
	if ((rc = monitor_keys_rec(dirfd, dir, &r)) < 0)
		return (-1);
	rc = monitor_keys_rec_write(dirfd, dir, &r);
	explicit_bzero(&r, sizeof(r));
	return (rc);
}

int
monitor_keys_anchor_name(const char *label, char *out)
{
	out[0] = '\0';
	if (!monitor_keys_have())
		return (-1);
	return (keys_anchor_name(ms->master, label, out));
}

struct keys_place_rec *
monitor_keys_place_scratch(void)
{
	if (ms == NULL || !ms->present)
		return (NULL);
	return (&ms->place);
}

void
monitor_keys_clear(void)
{
	if (ms != NULL)
		explicit_bzero(ms, sizeof(*ms));
}
