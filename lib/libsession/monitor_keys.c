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
 * Monitor-held world master (M7 Design A).  See monitor_keys.h.  The master and
 * the screen hash live in mlock'd + MADV_DONTDUMP static buffers in the root
 * monitor only.  The stub publishes them in a VOLATILE EFI variable; this reads
 * it once (post-fork), then deletes the variable so nothing lingers in variable
 * storage.
 */

#include "lib/libsession/monitor_keys.h"

#include "lib/libkeys/keys.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/fs.h>		/* FS_IOC_GETFLAGS/SETFLAGS, FS_IMMUTABLE_FL */
#endif

/* efivarfs: /sys/firmware/efi/efivars/<NAME>-<GUID>: a 4-byte attribute
 * prefix (u32) then the variable data. */
#define EFIVARS_PATH	"/sys/firmware/efi/efivars/" \
			KEYS_HANDOFF_EFI_NAME "-" KEYS_HANDOFF_EFI_GUID
#define EFIVAR_ATTR_LEN	((size_t)sizeof(uint32_t))
#define EFIVAR_MAX	(EFIVAR_ATTR_LEN + KEYS_HANDOFF_LEN)

static uint8_t	monitor_master[KEYS_MASTER_LEN];
static uint8_t	monitor_screen[KEYS_SCREEN_HASH_LEN];
static uint8_t	monitor_disk[KEYS_DISK_KEY_LEN];	/* until swmdata opens */
static int	monitor_present;
static int	monitor_disk_present;
static int	monitor_pinned;		/* mlock succeeded (best-effort) */

int
monitor_keys_ingest(const uint8_t *buf, size_t len)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN];

	if (keys_handoff_parse(buf, len, master, screen, disk) != 0)
		return (-1);

	/*
	 * Pin + no-dump the secret pages before they hold the secret.  This runs
	 * in the root monitor, which never forks the master to anyone (the read
	 * happens post-fork), so unlike a compositor-held master there is no
	 * mlock-not-inherited hazard here.
	 */
	if (!monitor_pinned) {
		if (mlock(monitor_master, sizeof(monitor_master)) == 0 &&
		    mlock(monitor_screen, sizeof(monitor_screen)) == 0 &&
		    mlock(monitor_disk, sizeof(monitor_disk)) == 0)
			monitor_pinned = 1;
		else
			warn("monitor keys: mlock (secrets may page to swap)");
#ifdef MADV_DONTDUMP
		(void)madvise(monitor_master, sizeof(monitor_master),
		    MADV_DONTDUMP);
		(void)madvise(monitor_screen, sizeof(monitor_screen),
		    MADV_DONTDUMP);
		(void)madvise(monitor_disk, sizeof(monitor_disk),
		    MADV_DONTDUMP);
#endif
	}

	memcpy(monitor_master, master, sizeof(monitor_master));
	memcpy(monitor_screen, screen, sizeof(monitor_screen));
	memcpy(monitor_disk, disk, sizeof(monitor_disk));
	monitor_present = 1;
	monitor_disk_present = 1;
	explicit_bzero(master, sizeof(master));
	explicit_bzero(screen, sizeof(screen));
	explicit_bzero(disk, sizeof(disk));
	return (0);
}

/*
 * Clear the efivarfs immutable flag (the kernel sets FS_IMMUTABLE_FL on every
 * efivar file) so the variable can be unlinked.  Best-effort.
 */
static void
efivar_make_mutable(int fd)
{
#if defined(__linux__) && defined(FS_IOC_GETFLAGS)
	int	flags;

	if (ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0) {
		flags &= ~FS_IMMUTABLE_FL;
		(void)ioctl(fd, FS_IOC_SETFLAGS, &flags);
	}
#else
	(void)fd;
#endif
}

int
monitor_keys_load(void)
{
	uint8_t	buf[EFIVAR_MAX + 1];
	uint32_t attr;
	ssize_t	 n;
	int	 fd, rv = -1;

	fd = open(EFIVARS_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		if (errno != ENOENT)
			warn("monitor keys: open %s", EFIVARS_PATH);
		return (-1);	/* no handoff: boot on, encrypted sessions fail */
	}
	n = read(fd, buf, sizeof(buf));
	if (n != (ssize_t)EFIVAR_MAX) {
		warnx("monitor keys: handoff wrong size (%zd)", n);
		goto out;
	}
	/*
	 * The first EFIVAR_ATTR_LEN bytes are the EFI attributes.  Refuse
	 * anything but the pinned VOLATILE value: a NON_VOLATILE handoff (bit
	 * 0x1) would mean the stub wrote the master to SPI flash -- treat that
	 * as hostile, do not trust it, and still delete it below.
	 */
	memcpy(&attr, buf, sizeof(attr));
	if (attr != KEYS_HANDOFF_EFI_ATTR)
		warnx("monitor keys: handoff attributes 0x%x not the expected "
		    "volatile 0x%x -- refusing", attr, KEYS_HANDOFF_EFI_ATTR);
	else if (monitor_keys_ingest(buf + EFIVAR_ATTR_LEN,
	    (size_t)n - EFIVAR_ATTR_LEN) == 0)
		rv = 0;
out:
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	/*
	 * Destroy the variable so the master does not linger in variable storage.
	 * Belt and suspenders, in order: (1) clear the immutable flag efivarfs
	 * sets; (2) overwrite the payload with zeros (attr prefix + zero data) so
	 * that even if the unlink fails, no master remains -- not merely a bzero
	 * of our local copy; (3) unlink; (4) unmount efivarfs so no EFI variable
	 * surface stays exposed for the box's life.  All best-effort; the dir was
	 * already chmod'd 0700 at mount so an unprivileged reader is barred
	 * regardless.
	 */
	efivar_make_mutable(fd);
	(void)close(fd);
	{
		int	wfd = open(EFIVARS_PATH, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);

		if (wfd >= 0) {
			uint8_t		z[EFIVAR_MAX];
			uint32_t	a = KEYS_HANDOFF_EFI_ATTR;

			memset(z, 0, sizeof(z));
			memcpy(z, &a, sizeof(a));	/* valid attr prefix, zero data */
			(void)write(wfd, z, sizeof(z));
			efivar_make_mutable(wfd);	/* the write re-set immutable */
			(void)close(wfd);
		}
	}
	if (unlink(EFIVARS_PATH) != 0 && errno != ENOENT)
		warn("monitor keys: unlink %s (master may linger)", EFIVARS_PATH);
	(void)umount2("/sys/firmware/efi/efivars", MNT_DETACH);
	return (rv);
}

int
monitor_keys_have(void)
{
	return (monitor_present);
}

int
monitor_keys_session_key(const char *id, uint8_t *out, size_t outlen)
{
	if (!monitor_present || out == NULL || outlen != KEYS_DATA_KEY_LEN)
		return (-1);
	return (keys_data_key(monitor_master, id, out));
}

int
monitor_keys_screen_verify(const char *pass)
{
	if (!monitor_present)
		return (-1);
	return (keys_screen_verify(monitor_master, pass, monitor_screen));
}

int
monitor_keys_take_disk_key(uint8_t *out, size_t outlen)
{
	if (!monitor_disk_present || out == NULL ||
	    outlen != KEYS_DISK_KEY_LEN)
		return (-1);
	memcpy(out, monitor_disk, KEYS_DISK_KEY_LEN);
	explicit_bzero(monitor_disk, sizeof(monitor_disk));
	monitor_disk_present = 0;
	return (0);
}

void
monitor_keys_clear(void)
{
	explicit_bzero(monitor_master, sizeof(monitor_master));
	explicit_bzero(monitor_screen, sizeof(monitor_screen));
	explicit_bzero(monitor_disk, sizeof(monitor_disk));
	monitor_present = 0;
	monitor_disk_present = 0;
}
