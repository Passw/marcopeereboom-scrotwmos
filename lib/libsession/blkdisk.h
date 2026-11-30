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

#ifndef _SESSION_BLKDISK_H_
#define _SESSION_BLKDISK_H_

/*
 * blkdisk -- a whole disk, before it is written whole: what it is, as
 * sysfs and the mounts file show it, and the kernel's word that it is
 * free and still the disk chosen.  The installer's (installer/disk.c)
 * and the monitor's F6 add, one way.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * The bus a disk is on, from its sysfs entry devdir: a link into the
 * device tree, through "usbN" on a USB bus (first: a USB enclosure holds
 * any disk), an NVMe controller, an MMC host, an ATA port or a virtio
 * device; "" when none of these.  The kernel's removable flag alone
 * misses the USB SSDs and disks that report 0.
 */
void	disk_bus(const char *devdir, char *bus, size_t cap);

/*
 * The partitions of the disk at devdir, named name: each a child
 * directory named name and more.  With each NULL, 1 for the first, else
 * 0: none.  With each, each one's directory and name to each until it
 * says nonzero: the partitions walked, or -1 one whose directory's path
 * does not fit.
 */
int	disk_parts(const char *devdir, const char *name,
	    int (*each)(const char *, const char *, void *), void *arg);

/*
 * The GPT entries of the disk open on fd (or of a disk image, its
 * sectors 512 bytes), as the header at LBA 1 places them, or its copy
 * at the last LBA when that one is not one: each GPT_ENTRY_LEN bytes to
 * each until it says nonzero.  Nothing but a header's place, entry size
 * and count is believed, and those only inside the disk: the dom0 reads
 * this on a disk its kernel was not asked to parse.
 * each's value; 0 all walked; -1 no GPT, or one
 * out of bounds.  disk_gpt_dev: of /dev/name, opened read-only; on 1,
 * with fdp, the fd is left open in *fdp, the disk that answered.
 */
#define GPT_HDR_LEN		92
#define GPT_ENTRY_LEN		128
#define GPT_ENTRIES_MAX		128
#define GPT_ENTRY_UNIQUE	16	/* its unique GUID, 16 bytes */
#define GPT_ENTRY_NAME		56	/* its name, GPT_NAME_UNITS UTF-16LE */
#define GPT_NAME_UNITS		36
int	disk_gpt(int fd, int (*each)(const uint8_t *, const void *),
	    const void *arg);
int	disk_gpt_dev(const char *name,
	    int (*each)(const uint8_t *, const void *), const void *arg,
	    int *fdp);

/*
 * What a disk is, as sysfs (sysroot, /sys/block or a fixture) and the
 * mounts file show it: DISK_BUSY when something of it is mounted or
 * another device (a mapper, a RAID) is built on it or on a partition --
 * it may be what this runs from, and it is never overwritten, forced or
 * not; DISK_DATA when it has partitions; else DISK_BLANK.  On anything
 * but blank *why names why.
 */
enum disk_kind { DISK_BLANK, DISK_DATA, DISK_BUSY };
enum disk_kind	disk_state(const char *name, const char *sysroot,
		    const char *mounts, const char **why);

/*
 * 1 when name may be a kernel's block device name: letters, digits, "-",
 * "_" and "!" (sysfs's "/"), not empty; no "/", no ".".
 */
int	disk_name_ok(const char *name);

/*
 * The sysfs directory of the disk path, "/dev/<name>", under sysroot
 * (NULL: /sys/block) into dir: 0, or -1 (not such a path, or too long).
 */
int	disk_dir(const char *sysroot, const char *path, char *dir, size_t cap);

/* Its diskseq, read there (disk_claim's seq): 0 if unknown. */
unsigned long long	disk_seq(const char *sysroot, const char *path);

/*
 * The kernel's word on the disk path, chosen by its caller (an install's
 * disk, an F6 add's): it is still the disk chosen (its diskseq is seq,
 * disk_seq's when it was chosen), an exclusive open must succeed --
 * EBUSY while anything holds the disk or a partition of it -- and then
 * the disk is held, plain, until the caller closes the fd: it cannot go
 * and its name be given to another.  Opened read-only, or with
 * DISK_CLAIM_RW read-write; never through a symbolic link.  With
 * DISK_CLAIM_LOCK it is flock()ed too, and udev skips its events
 * meanwhile.  With DISK_CLAIM_GIVE the hold is the exclusive open itself,
 * read-write and O_DSYNC: a disk given whole to a VM, which nothing else
 * of the box's takes while it has it.  The fd, or -1 with the reason on stderr.
 */
#define DISK_CLAIM_LOCK		0x1
#define DISK_CLAIM_RW		0x2
#define DISK_CLAIM_GIVE		0x4
int	disk_claim(const char *path, unsigned long long seq, int flags);

#endif /* _SESSION_BLKDISK_H_ */
