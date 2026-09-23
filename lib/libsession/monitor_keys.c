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
 * Monitor-held world master (M7 Design A).  See monitor_keys.h.  The master,
 * the screen hash and the disk key live in one struct on pages of their own
 * (mmap), mlock'd, MADV_DONTDUMP and MADV_WIPEONFORK, in the root monitor
 * only.  The stub publishes them in a VOLATILE EFI variable; this reads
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

/*
 * The held secrets, on pages of their own: madvise and mlock work on whole
 * pages, so static arrays (which share pages with other data and are not
 * page-aligned) could not be advised at all -- MADV_DONTDUMP failed EINVAL.
 */
struct monitor_secrets {
	uint8_t	master[KEYS_MASTER_LEN];
	uint8_t	screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN];	/* until swmdata opens */
	/* In the wiped pages too: a forked child reads "none held". */
	int	present;
	int	disk_present;
};
static struct monitor_secrets	*ms;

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
#ifdef MADV_WIPEONFORK
	if (madvise(ms, sizeof(*ms), MADV_WIPEONFORK) != 0)
		warn("monitor keys: MADV_WIPEONFORK");
#endif
	return (0);
}

int
monitor_keys_ingest(const uint8_t *buf, size_t len)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN];
	int	rv = -1;

	if (keys_handoff_parse(buf, len, master, screen, disk) != 0)
		goto out;
	if (secrets_map() != 0)
		goto out;
	memcpy(ms->master, master, sizeof(ms->master));
	memcpy(ms->screen, screen, sizeof(ms->screen));
	memcpy(ms->disk, disk, sizeof(ms->disk));
	ms->present = 1;
	ms->disk_present = 1;
	rv = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(screen, sizeof(screen));
	explicit_bzero(disk, sizeof(disk));
	return (rv);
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
	return (ms != NULL && ms->present);
}

int
monitor_keys_session_key(const char *id, uint8_t *out, size_t outlen)
{
	if (!monitor_keys_have() || out == NULL || outlen != KEYS_DATA_KEY_LEN)
		return (-1);
	return (keys_data_key(ms->master, id, out));
}

int
monitor_keys_screen_verify(const char *pass)
{
	if (!monitor_keys_have())
		return (-1);
	return (keys_screen_verify(ms->master, pass, ms->screen));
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

void
monitor_keys_clear(void)
{
	if (ms != NULL)
		explicit_bzero(ms, sizeof(*ms));
}
