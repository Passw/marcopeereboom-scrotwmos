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
 * swmtool update-boot -- the boot update, run in rescue: the boot alone,
 * never the root.
 *
 *   swmtool update-boot [--force] [--passwords FILE] [--esp DEV]
 *                       [--stub PATH|URL] [RELEASE]
 *
 * RELEASE is a signed dom0 image, [sig || header || image], by path or
 * fetched over http(s) to a private temp file; none named, the one beside
 * swmtool (on the stick /opt/scrotwmos/release/dom0.signed).  It is
 * checked the way the stub runs it before anything is asked.  The stub
 * comes with it: swmstub.signed beside the release, wherever the release
 * came from, or what --stub names the same way; a sibling that is not
 * there leaves the stub, said.  It is held to the release key, to no
 * handoff (the stub is not an image the stub runs), to the release's
 * version and date (it is this release's stub, not another's), and to
 * pinning the release key itself (a stub that trusts another key would
 * boot none of the slots: a key rotation is a new install).  Then slot
 * A's username and password, then slot B's: both must open keys.wrap to
 * one master.  B's username left empty, B is left as it is: A alone
 * takes the release -- a world of one slot (the decoy, rescue), or A of
 * an A/B world whose B keeps the image it has.  A release older than A's
 * boot image, by version and then date, is refused unless --force; so
 * is A's boot image older than B's, which B would get (A and B named the
 * other way round).
 *
 * Boot is not root: only the ESP's sealed boot blobs, each slot's
 * sealed config and the loader change, never a root, a home or swmdata.
 * The loader, \EFI\BOOT\BOOTX64.EFI, is written first, before the
 * slots, when it is not the release's stub already: the blobs' format is
 * one, so the old stub boots the new slots as the new boots the old, and
 * a write that stops after it leaves the slots as they were, so the
 * update run again changes only what it meant to.  When the blobs'
 * format changes, a stub that is not beside the release is a refusal,
 * not a leaving: the slots must not be resealed under a loader that
 * cannot read them.  B is sealed
 * with A's old boot image and A with the new one; each slot keeps its own
 * config, its files byte for byte, and only its boot field changes to the
 * digest of its new image's header, the pair the stub holds it to.  Each
 * blob is written as FAT allows atomically (provision_replace_at), B's
 * boot, B's config, A's boot, then A's config, the commit point: a crash
 * inside B's pair leaves A as it was; inside A's, A's pair does not match,
 * the stub refuses it, and B, A's old boot image, boots.  Then, the blobs
 * written whole or not, every ESP file is written again, the decoy's too,
 * and every file and directory given one time (provision_stamp_tree): no
 * modify or creation time says which world changed.
 *
 * The ESP is the partition labelled ESP (the installer's), or --esp, in
 * a mount namespace of the command's own, at /efi (a rescue root carries
 * the mount point), vfat, nosuid, nodev, noexec, noatime, only for the
 * update.  upgrade_boot does the update on an ESP directory already open.
 *
 * One update at a time: each holds an exclusive flock on the ESP's
 * directory from before its credentials are used to its end.
 */

#include "installer/appliance.h"
#include "installer/firmware.h"
#include "lib/libbus/bus_msg.h"	/* BUS_NET_BLOCK: the VM's address */
#include "lib/libcompat/rw.h"
#include "lib/libcompat/timingsafe.h"
#include "lib/libsession/backup_vm.h"	/* swmtool place's backup VM */
#include "lib/libsession/beneath.h"
#include "lib/libsession/dmcrypt.h"	/* dmcrypt_open: open's mappings */
#include "lib/libsession/dom0_fstab.h"	/* dom0_label_dev */
#include "lib/libsession/gpu.h"	/* gpu_driver */
#include "lib/libsession/gpu_rom.h"	/* GPU_ROM_NOTE_LEN */
#include "lib/libsession/mon_place.h"	/* a place's header */
#include "lib/libsession/mon_points.h"	/* a home's points */
#include "lib/libsession/mon_tm.h"	/* tm_place_by: a job's end */
#include "lib/libsession/session.h"	/* session_store_stamp */
#include "lib/libsession/session_caps.h"
#include "lib/libsession/sysfs.h"	/* sys_uevent: the ESP's PARTUUID */
#include "lib/libtpm/tpm2.h"	/* TPM2_SEALED_MAX: the TOTP seal */
#include "lib/libswm/conflex.h"

#include <sys/file.h>		/* flock */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>	/* SYS_pivot_root */
#include <sys/sysmacros.h>	/* major, minor */
#include <sys/wait.h>

#include <linux/capability.h>	/* CAP_* */
#include <linux/fs.h>		/* FICLONE: a point's clone */
#include <linux/fiemap.h>
#include <linux/if_tun.h>	/* swmtool place's tap */
#include <net/if.h>

#include <arpa/inet.h>

#include <dirent.h>
#include <ftw.h>
#include <endian.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Where rescue mounts the ESP for the update (fill.c makes it). */
#define UPGRADE_EFI		"/efi"
/* A fetched release, until it is read. */
#define UPGRADE_FETCH_TEMPLATE	".swmrelXXXXXX"
/* A device path: "/dev/" and a 255-byte name. */
#define UPGRADE_DEV_MAX		300
/* A loop device's name, before its number. */
#define UPGRADE_LOOP		"/dev/loop"
/* Each block device, a partition's beside its disk's. */
#define UPGRADE_BLOCK		"/sys/class/block"
/* unlock's swmdata node, in the root-only /dev. */
#define UNLOCK_NODE		"/dev/.swo-swmdata"
#define RESTORE_NODE		"/dev/.swo-restore"	/* probed */
/* No RELEASE named: the one beside swmtool, the stick's or a build box's. */
#define UPGRADE_OWN_RELEASE	"../release/" APPLIANCE_IMAGE

static const char *const	slot_name[UPGRADE_SLOTS] = { "A", "B" };

/*
 * The steps each part of swmtool update says (step_next), from which
 * its screen's count: add_unlock's, swmdata; add_roots' on an update,
 * the VM kernels and the roots; upgrade_boot's, one a slot.
 */
#define UNLOCK_STEPS		1
#define ADD_ROOTS_STEPS		2

/* A phase of a long command, said as it starts: it is not hung. */
static void
phase(const char *what)
{
	printf("%s\n", what);
	(void)fflush(stdout);
}

/*
 * The secrets the update holds, in pages of their own, pinned and kept
 * out of a core (provision_pages): the world master each slot opens, and
 * each slot's new config before it is sealed.
 */
struct upgrade_keys {
	uint8_t	master[UPGRADE_SLOTS][KEYS_MASTER_LEN];
	uint8_t	cfg[UPGRADE_SLOTS][KEYS_CONFIG_MAX];
};

/* A blob of slot s read from the ESP: its name, its bytes, what it holds. */
struct upgrade_blob {
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t	*buf;
	size_t	 len;
	uint8_t	*pt;		/* opened in place, in buf */
	size_t	 ptlen;
};

/* Wipe and free a blob read (it held a plaintext). */
static void
blob_free(struct upgrade_blob *b)
{
	if (b->buf != NULL) {
		explicit_bzero(b->buf, b->len);
		(void)munlock(b->buf, b->len);
		free(b->buf);
	}
	memset(b, 0, sizeof(*b));
}

/*
 * The blob kind of slot s under master, read from espfd and opened in
 * place, at most max bytes sealed.  A read that fails is said by slot and
 * kind, never by name or username; the caller says the rest.  0, or -1.
 */
static int
blob_open(int espfd, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, int s, size_t max, struct upgrade_blob *b)
{
	static const char *const	whose[] = { "slot A ", "slot B ",
	    "" };	/* s UPGRADE_SLOTS: no slot */
	char				what[32];

	(void)snprintf(what, sizeof(what), "%s%s blob", whose[s],
	    kind == KEYS_BLOB_BOOT ? "boot" : kind == KEYS_BLOB_SHARE ?
	    "share" : kind == KEYS_BLOB_DISK ? "disk" : kind ==
	    KEYS_BLOB_FIRMWARE ? "firmware" : kind == KEYS_BLOB_PLACE ?
	    "place" : kind == KEYS_BLOB_HOME ? "home" : "config");
	if (keys_blob_name(master, kind, user, b->name) != 0 ||
	    (b->buf = provision_read(espfd, b->name, what, KEYS_BLOB_OVERHEAD,
	    max, &b->len)) == NULL)
		return (-1);
	(void)mlock(b->buf, b->len);	/* best effort: it opens in place */
	return (keys_blob_open(master, b->name, b->buf, b->len, &b->pt,
	    &b->ptlen));
}

static const uint8_t	share_none[KEYS_SHARE_BLOB_LEN];

/*
 * master's share blob in the store sfd into pt, and its image's label,
 * checked as the store's are, into label (SESSION_IMAGE_LABEL_MAX + 1):
 * 1 a share's, 0 none -- a world laid before share blobs has no blob,
 * as the monitor reads it (monitor_keys_share) -- or -1.
 */
static int
share_read(int sfd, const uint8_t *master, uint8_t *pt, char *label)
{
	struct upgrade_blob	b;
	int			rc;

	memset(&b, 0, sizeof(b));
	label[0] = '\0';
	if (keys_blob_name(master, KEYS_BLOB_SHARE, NULL, b.name) != 0)
		return (-1);
	if (faccessat(sfd, b.name, F_OK, AT_SYMLINK_NOFOLLOW) != 0 &&
	    errno == ENOENT) {
		memset(pt, 0, KEYS_SHARE_BLOB_LEN);
		return (0);
	}
	if ((rc = blob_open(sfd, master, KEYS_BLOB_SHARE, NULL, UPGRADE_SLOTS,
	    KEYS_SHARE_BLOB_LEN + KEYS_BLOB_OVERHEAD, &b) != 0 ||
	    b.ptlen != KEYS_SHARE_BLOB_LEN ? -1 : 0) == 0)
		memcpy(pt, b.pt, KEYS_SHARE_BLOB_LEN);
	blob_free(&b);
	if (rc != 0 || memcmp(pt, share_none, KEYS_SHARE_BLOB_LEN) == 0)
		return (rc != 0 ? -1 : 0);
	(void)snprintf(label, SESSION_IMAGE_LABEL_MAX + 1, "%.*s",
	    (int)(KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN),
	    (const char *)pt + KEYS_SHARE_KEY_LEN);
	if (!session_image_label_valid(label) || strchr(label, '/') != NULL) {
		warnx("share blob names no image of store");
		return (-1);
	}
	return (1);
}

/* Is a older than b: by version, then date. */
static int
older(const struct keys_image_hdr *a, const struct keys_image_hdr *b)
{
	return (a->version < b->version || (a->version == b->version &&
	    a->date < b->date));
}

/* A release's date, UTC, as people read it. */
static const char *
hdr_date(const struct keys_image_hdr *h, char *buf, size_t len)
{
	struct tm	tm;
	time_t		t = (time_t)h->date;

	if (gmtime_r(&t, &tm) == NULL ||
	    strftime(buf, len, "%Y-%m-%d %H:%M UTC", &tm) == 0)
		(void)snprintf(buf, len, "%llu", (unsigned long long)h->date);
	return (buf);
}

/* A release's version and date, into buf: a step's words. */
static const char *
hdr_words(const struct keys_image_hdr *h, char *buf, size_t len)
{
	char	d[40];

	(void)snprintf(buf, len, KEYS_IMAGE_VERSION_FMT " %s",
	    KEYS_IMAGE_VERSION_ARGS(h->version), hdr_date(h, d, sizeof(d)));
	return (buf);
}

/* Refuse a, older than b, whose it would be: both by version and date. */
static void
older_said(const char *a, const struct keys_image_hdr *ha, const char *b,
    const struct keys_image_hdr *hb)
{
	char	da[40], db[40];

	warnx("update-boot: %s " KEYS_IMAGE_VERSION_FMT " %s older than "
	    "slot %s " KEYS_IMAGE_VERSION_FMT " %s: refused without --force",
	    a,
	    KEYS_IMAGE_VERSION_ARGS(ha->version), hdr_date(ha, da, sizeof(da)),
	    b, KEYS_IMAGE_VERSION_ARGS(hb->version),
	    hdr_date(hb, db, sizeof(db)));
}

/*
 * Seal ptlen bytes of pt as slot s's blob kind and write it over the old
 * (provision_replace_at).  0, or -1 said.
 */
static int
blob_write(int espfd, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, const uint8_t *pt, size_t ptlen)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t	*env;
	size_t	 envlen;
	int	 rc;

	if ((env = provision_seal(master, kind, user, pt, ptlen, name,
	    &envlen)) == NULL)
		return (-1);
	rc = provision_replace_at(espfd, name, env, envlen, NULL);
	free(env);
	return (rc);
}

/*
 * The share's blob in the store sfd sealed again under master with key,
 * its image's label as it was: a restore on a new box, the share under
 * the place's key from here on.  0, or -1.
 */
static int
share_key_seal(int sfd, const uint8_t *master,
    const uint8_t key[KEYS_SHARE_KEY_LEN])
{
	uint8_t	pt[KEYS_SHARE_BLOB_LEN];
	char	label[SESSION_IMAGE_LABEL_MAX + 1];
	int	rc = -1;

	if (share_read(sfd, master, pt, label) == 1) {
		memcpy(pt, key, KEYS_SHARE_KEY_LEN);
		rc = blob_write(sfd, master, KEYS_BLOB_SHARE, NULL, pt,
		    KEYS_SHARE_BLOB_LEN);
	}
	explicit_bzero(pt, sizeof(pt));
	return (rc);
}

/* An update's one time: whole, even seconds (FAT keeps two).  1 if not. */
static int
stamp_bad(const struct timespec *t)
{
	if (t->tv_sec <= 0 || t->tv_nsec != 0 || t->tv_sec % 2 != 0) {
		warnx("update-boot: ESP time: not whole even seconds");
		return (1);
	}
	return (0);
}

/*
 * One update at a time: an exclusive flock on the ESP's own directory,
 * which every update mounts (in namespaces of their own, one superblock,
 * one inode) and writes; held to its end (update_unlock).  Two at once
 * would each read, change and write the same configs.  0, or -1 said:
 * nothing done.
 */
static int
update_lock(int espfd)
{
	if (flock(espfd, LOCK_EX | LOCK_NB) != 0) {
		warn("update-boot: ESP held by another update: refused");
		return (-1);
	}
	return (0);
}

/* The lock update_lock took, let go; none taken, nothing. */
static void
update_unlock(int espfd)
{
	(void)flock(espfd, LOCK_UN);
}

/*
 * A's and B's credentials open keys.wrap on espfd to one world's master,
 * into k->master[UPGRADE_A]: each password wiped at its last use, B's copy
 * of the master at once.  One username is one slot, and two masters are
 * two worlds: refused.  Said by slot, never by username.  0; 1, a
 * wrong username or password; or -1.
 */
static int
world_open(int espfd, const char *const user[UPGRADE_SLOTS],
    char *const pass[UPGRADE_SLOTS], int ns, struct upgrade_keys *k)
{
	struct keys_wrap	 kw;
	int			 s, rc;

	/* One username is one slot: A and B would be one pair of blobs. */
	if (ns == UPGRADE_SLOTS &&
	    strcmp(user[UPGRADE_A], user[UPGRADE_B]) == 0) {
		warnx("slot B username: same as slot A (empty: none)");
		return (-1);
	}
	if (provision_wrap_read(espfd, "update-boot", &kw) != 0)
		return (-1);
	rc = -1;
	for (s = 0; s < ns; s++) {
		int	slot;

		slot = keys_unwrap(&kw, user[s], pass[s], k->master[s]);

		explicit_bzero(pass[s], strlen(pass[s]));
		if (slot < 0) {
			warnx("slot %s: wrong username or password",
			    slot_name[s]);
			rc = 1;
			goto out;
		}
	}
	if (ns == UPGRADE_SLOTS && timingsafe_bcmp(k->master[UPGRADE_A],
	    k->master[UPGRADE_B], KEYS_MASTER_LEN) != 0) {
		warnx("slots A, B: not one world");
		goto out;
	}
	rc = 0;
out:
	explicit_bzero(k->master[UPGRADE_B], KEYS_MASTER_LEN);
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

/* Each slot's config under master, opened into cfg and parsed into c. */
static int
configs_open(int espfd, const uint8_t master[KEYS_MASTER_LEN],
    const char *const user[UPGRADE_SLOTS], int ns,
    struct upgrade_blob cfg[UPGRADE_SLOTS], struct keys_config c[UPGRADE_SLOTS])
{
	int	s;

	for (s = 0; s < ns; s++)
		if (blob_open(espfd, master, KEYS_BLOB_CONFIG, user[s], s,
		    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg[s]) != 0 ||
		    keys_config_parse(cfg[s].pt, cfg[s].ptlen, &c[s]) != 0) {
			warnx("slot %s config: missing or unreadable",
			    slot_name[s]);
			return (-1);
		}
	return (0);
}

/*
 * A slot whose config the release's compositor would refuse: the install
 * wrote session_color as #rrggbb until conf_lex read a '#' as spectrwm
 * did, a comment, which leaves the value empty.  The boot update keeps a
 * config byte for byte, so it refuses such a slot, said: a reinstall
 * writes rgb:rr/gg/bb.  1 if so.
 */
static int
config_hash_color(const struct keys_config *c, const char *slot)
{
	static const char	 key[] = "session_color[";
	const char		*l, *nl, *v, *e;

	l = (const char *)c->f[KEYS_CONFIG_CONF];
	e = l + c->len[KEYS_CONFIG_CONF];
	for (; l < e; l = nl < e ? nl + 1 : e) {
		if ((nl = memchr(l, '\n', (size_t)(e - l))) == NULL)
			nl = e;
		if ((size_t)(nl - l) < sizeof(key) - 1 ||
		    strncmp(l, key, sizeof(key) - 1) != 0 ||
		    (v = memchr(l, '=', (size_t)(nl - l))) == NULL)
			continue;
		for (v++; v < nl && (*v == ' ' || *v == '\t'); v++)
			;
		if (v < nl && *v == '#') {
			warnx("update-boot: slot %s config: session color "
			    "#rrggbb, now a comment: reinstall world; nothing "
			    "done", slot);
			return (1);
		}
	}
	return (0);
}

/*
 * Why the signed stub (stub, len) is not this release's: the checks the
 * header comment names, h the release's header, hs filled with the stub's.
 * NULL when it is.
 */
const char *
upgrade_stub_bad(const uint8_t *release_pk, const struct keys_image_hdr *h,
    const uint8_t *stub, size_t len, struct keys_image_hdr *hs)
{
	const char	*why;

	if ((why = provision_image_bad(release_pk, stub, len, hs,
	    KEYS_IMAGE_NO_HANDOFF)) != NULL)
		return (why);
	if (hs->version != h->version || hs->date != h->date)
		return ("stub: version or date not release's");
	if (memmem(stub + KEYS_IMAGE_PREFIX_LEN, (size_t)hs->image_len,
	    release_pk, KEYS_SIGN_PK_LEN) == NULL)
		return ("stub: release key not pinned (key rotation: new "
		    "install)");
	return (NULL);
}

/* The ESP's boot directory, opened; -1 said. */
static int
stub_dir(int espfd)
{
	int	bfd;

	if ((bfd = openat(espfd, APPLIANCE_ESP_BOOT_DIR, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		warn("update-boot: " APPLIANCE_ESP_BOOT_DIR);
	return (bfd);
}

/*
 * Whether the loader is the release's stub: 1, 0 when it is not (or is
 * missing or unreadable, said), -1 said.
 */
static int
stub_current(int espfd, const uint8_t *stub, size_t stublen)
{
	uint8_t	*have;
	size_t	 len = 0;
	int	 bfd, rc;

	if ((bfd = stub_dir(espfd)) < 0)
		return (-1);
	have = provision_read(bfd, APPLIANCE_ESP_LOADER, "loader", 1,
	    KEYS_BOOT_BLOB_MAX, &len);
	rc = have != NULL && len == stublen && memcmp(have, stub, len) == 0;
	free(have);
	(void)close(bfd);
	return (rc);
}

/*
 * The release's stub as the loader, before the slots (the header
 * comment).  0, or -1 said (its step failed).
 */
static int
stub_write(int espfd, const struct upgrade_in *in)
{
	int	bfd, rc = 0;

	if ((bfd = stub_dir(espfd)) < 0)
		return (-1);
	if (provision_replace_at(bfd, APPLIANCE_ESP_LOADER, in->stub,
	    in->stublen, NULL) != 0) {
		step_fail("loader not written whole; slots unchanged");
		rc = -1;
	}
	(void)close(bfd);
	return (rc);
}

/*
 * A change of worlds cut off before (world_on's reclaim), done or undone
 * first, so keys.wrap is the one its journal knows: before who writes
 * keys.wrap.  store NULL: swmdata not open, nothing to take back; one
 * named that does not open is not looked past.  1 when it wrote, 0
 * nothing, -1 said.
 */
static int
wrap_reclaim(int espfd, const char *store, const char *who)
{
	int	sfd, r;

	if (store == NULL)
		return (0);
	if ((sfd = open(store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s: %s", who, store);
		return (-1);
	}
	if ((r = provision_reclaim(espfd, sfd, -1)) == 1 &&
	    session_store_stamp(sfd) != 0)
		r = -1;
	(void)close(sfd);
	if (r < 0)
		warnx("%s: change of worlds cut off and not taken back: "
		    "refused", who);
	return (r);
}

/*
 * The world's disk key, the box's: 0, or -1, said after who (NULL: the
 * caller says it).
 */
static int
disk_open(int espfd, const uint8_t master[KEYS_MASTER_LEN], const char *who,
    struct upgrade_blob *disk)
{
	if (blob_open(espfd, master, KEYS_BLOB_DISK, NULL, UPGRADE_SLOTS,
	    KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD, disk) == 0 &&
	    disk->ptlen == KEYS_DISK_KEY_LEN)
		return (0);
	blob_free(disk);
	if (who != NULL)
		warnx("%s: world's disk key does not open", who);
	return (-1);
}

/*
 * dom0's TOTP codes (keys.h, "The TOTP codes"): the TPM's seal,
 * KEYS_TOTP_ESP_FILE, the one copy of the secrets, and keys.wrap's mark,
 * which says whether they are on and which seal, under a MAC from the
 * disk key: a seal taken off the ESP leaves the mark on, and the stub
 * halts.  totp_seal: the seal's digest in dg (NULL: none asked), 1 when
 * there is one, 0 none, -1 said.
 */
static int
totp_seal(int espfd, uint8_t dg[KEYS_HASH_LEN])
{
	uint8_t	*b;
	size_t	 n;

	if (faccessat(espfd, KEYS_TOTP_ESP_FILE, F_OK,
	    AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno == ENOENT)
			return (0);
		warn("totp: seal");
		return (-1);
	}
	if (dg == NULL)
		return (1);
	if ((b = provision_read(espfd, KEYS_TOTP_ESP_FILE, "seal", 1,
	    TPM2_SEALED_MAX, &n)) == NULL)
		return (-1);
	keys_hash(dg, b, n);
	free(b);
	return (1);
}

/*
 * keys.wrap's mark as the ESP is now (keys_totp_mark_check): 1 on with
 * the seal it names, 0 off, -1 a mark that does not agree with the ESP
 * (a MAC that fails, on with no seal or another, off with one), said;
 * -2 said.  The disk key in disk, the caller's to free.
 */
static int
totp_state(int espfd, const uint8_t master[KEYS_MASTER_LEN],
    struct upgrade_blob *disk)
{
	struct keys_wrap	kw;
	uint8_t			dg[KEYS_HASH_LEN];
	int			sealed, rc;

	if (disk_open(espfd, master, "totp", disk) != 0)
		return (-2);
	if ((sealed = totp_seal(espfd, dg)) < 0 ||
	    provision_wrap_read(espfd, "totp", &kw) != 0)
		return (-2);
	if ((rc = keys_totp_mark_check(&kw, disk->pt, sealed ? dg : NULL)) <
	    0)
		warnx("totp: codes gone; tampering suspected");
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

/* keys.wrap's mark written: on, the seal now there; 0, or -1 said. */
static int
totp_mark(int espfd, const struct upgrade_blob *disk, int on)
{
	struct keys_wrap	kw;
	uint8_t			dg[KEYS_HASH_LEN], out[KEYS_WRAP_WIRE_LEN];
	size_t			n;
	int			rc = -1;

	if (provision_wrap_read(espfd, "totp", &kw) != 0)
		return (-1);
	if (on && totp_seal(espfd, dg) != 1)
		warnx("totp: seal: gone; not marked");
	else {
		keys_totp_mark(&kw, disk->pt, on, on ? dg : NULL);
		if ((n = keys_serialize(&kw, out, sizeof(out))) == 0 ||
		    provision_replace_at(espfd, PROVISION_WRAP_NAME, out, n,
		    NULL) != 0)
			warnx("totp: %s: not written", PROVISION_WRAP_NAME);
		else
			rc = 0;
	}
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

/* Off: the mark first, then the seal; 0, or -1 said. */
static int
totp_drop(int espfd, const struct upgrade_blob *disk)
{
	if (totp_mark(espfd, disk, 0) != 0)
		return (-1);
	if (unlinkat(espfd, KEYS_TOTP_ESP_FILE, 0) != 0 && errno != ENOENT) {
		warn("totp: seal: not removed; boot shows no codes");
		return (-1);
	}
	return (0);
}

/*
 * The seal as it was, was (wlen bytes), laid again; none (NULL), the new
 * one out.  0, or -1 said: the next boot halts.
 */
static int
seal_put_back(int espfd, const uint8_t *was, size_t wlen)
{
	if (was != NULL ? provision_replace_at(espfd, KEYS_TOTP_ESP_FILE, was,
	    wlen, NULL) == 0 : unlinkat(espfd, KEYS_TOTP_ESP_FILE, 0) == 0 ||
	    errno == ENOENT)
		return (0);
	warn("totp: seal: not put back; next boot halts; swmtool totp "
	    "off");
	return (-1);
}

/*
 * On: two new secrets, each shown for a phone and its code typed back
 * (totp_phone), sealed to the loader stub (stub, stublen), the seal laid,
 * then the mark.  A mark not written puts the seal that was back, or
 * takes the new one out when there was none: the seal and the mark as
 * they were.  A tty, and an RTC the stub reads right, first.  0, or -1
 * said with nothing changed.
 */
static int
totp_make(int espfd, const struct upgrade_blob *disk, const uint8_t *stub,
    size_t stublen)
{
	uint8_t	sec[KEYS_TOTP_BOX_LEN], file[TPM2_SEALED_MAX], *was = NULL;
	size_t	flen, wlen = 0;
	int	rc = -1, renamed;

	if (!tty_ok()) {
		warnx("totp: no tty; nothing changed");
		return (-1);
	}
	if (rtc_off())
		return (-1);
	if (totp_seal(espfd, NULL) == 1 && (was = provision_read(espfd,
	    KEYS_TOTP_ESP_FILE, "seal", 1, TPM2_SEALED_MAX, &wlen)) ==
	    NULL)
		return (-1);
	if (keys_random(sec, sizeof(sec)) != 0)
		warnx("totp: no random bytes");
	else if (totp_phone("dom0-loader", "dom0-login", sec) == 0 &&
	    tpm_totp_sealed(stub, stublen, sec, file, &flen) == 0) {
		if (provision_replace_at(espfd, KEYS_TOTP_ESP_FILE, file, flen,
		    &renamed) != 0) {
			warn("totp: " KEYS_TOTP_ESP_FILE);
			if (renamed)
				(void)seal_put_back(espfd, was, wlen);
		} else if (totp_mark(espfd, disk, 1) == 0)
			rc = 0;
		else
			(void)seal_put_back(espfd, was, wlen);
	}
	explicit_bzero(sec, sizeof(sec));
	free(was);
	return (rc);
}

/*
 * update-boot's, after a loader that changed: the codes, when on, are
 * sealed to the old one, so they go first (totp_drop: the mark off, then
 * the seal); then asked, new ones (totp_make).  No tty, a no, or new
 * ones that fail: off, and said.  A stop anywhere leaves a mark and a
 * seal that agree.  0, or -1 said.
 */
static int
totp_again(int espfd, const struct upgrade_blob *disk, const uint8_t *stub,
    size_t stublen)
{
	int	tty = tty_ok();

	if (totp_drop(espfd, disk) != 0)
		return (-1);
	if (!tty)
		warnx("totp: no tty; codes not offered");
	else if (asked_yes("totp: loader changed; codes for phone "
	    "again") && totp_make(espfd, disk, stub, stublen) == 0) {
		printf("totp: on\n");
		return (0);
	}
	printf("totp: off; next boot: username and password\n");
	return (0);
}

int
upgrade_boot(int espfd, const struct upgrade_in *in)
{
	struct upgrade_keys	*k = NULL;
	struct upgrade_blob	 aboot, bboot, cfg[UPGRADE_SLOTS], disk;
	struct keys_image_hdr	 hnew, hold, hb;
	struct keys_config	 c[UPGRADE_SLOTS];
	struct prov_sig		 sig;
	struct timespec		 ts[2];
	const char		*why;
	uint8_t			 dg[KEYS_IMAGE_SHA_LEN];
	char			 a_new[64], a_was[64], b_was[64];
	size_t			 n[UPGRADE_SLOTS] = { 0 };
	int			 s, bruns, wrote = 0, cur = 1, totp = 0;
	int			 rc = -1;

	memset(&aboot, 0, sizeof(aboot));
	memset(&bboot, 0, sizeof(bboot));
	memset(cfg, 0, sizeof(cfg));
	memset(&disk, 0, sizeof(disk));
	/* The release, as the stub would run it: before anything else. */
	if ((why = provision_image_bad(in->release_pk, in->image,
	    in->imagelen, &hnew, KEYS_HANDOFF_VERSION)) != NULL) {
		warnx("update-boot: release: %s", why);
		goto early;
	}
	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0 ||
	    provision_hold(&sig) != 0)
		goto early;
	if ((k = provision_pages(sizeof(*k), "update keys")) == NULL ||
	    world_open(espfd, in->user, in->pass, in->nslot, k) != 0)
		goto out;

	/* A's boot image now, as the stub runs it: B's to be. */
	if (blob_open(espfd, k->master[UPGRADE_A], KEYS_BLOB_BOOT,
	    in->user[UPGRADE_A], UPGRADE_A, KEYS_BOOT_BLOB_MAX, &aboot) != 0) {
		warnx("update-boot: slot A boot blob: missing or "
		    "unreadable");
		goto out;
	}
	if ((why = provision_image_bad(in->release_pk, aboot.pt, aboot.ptlen,
	    &hold, KEYS_HANDOFF_VERSION)) != NULL) {
		warnx("update-boot: slot A: %s", why);
		goto out;
	}
	/*
	 * B's image now, read before either refusal.  One B cannot open or
	 * run is overwritten as it is.
	 */
	why = NULL;
	if (in->nslot == UPGRADE_SLOTS && blob_open(espfd,
	    k->master[UPGRADE_A], KEYS_BLOB_BOOT, in->user[UPGRADE_B],
	    UPGRADE_B, KEYS_BOOT_BLOB_MAX, &bboot) != 0)
		why = "unreadable";
	else if (in->nslot == UPGRADE_SLOTS)
		why = provision_image_bad(in->release_pk, bboot.pt,
		    bboot.ptlen, &hb, KEYS_HANDOFF_VERSION);
	bruns = in->nslot == UPGRADE_SLOTS && why == NULL;
	if (older(&hnew, &hold) && !in->downgrade) {
		older_said("release", &hnew, "A", &hold);
		goto out;
	}
	/*
	 * Nor does B go back unasked: A's image, B's to be, older than the
	 * one B runs is A and B named the other way round.
	 */
	if (bruns && older(&hold, &hb) && !in->downgrade) {
		older_said("slot A", &hold, "B", &hb);
		goto out;
	}
	blob_free(&bboot);
	/* Each slot's config: its files kept, its boot field anew. */
	if (configs_open(espfd, k->master[UPGRADE_A], in->user, in->nslot,
	    cfg, c) != 0)
		goto out;
	/*
	 * A torn A -- its config names another boot image -- is a crash
	 * inside A's pair: its boot image is not the one it booted, and is
	 * no fallback for B.  A human fix: refused, said,
	 * nothing written; no resume.
	 */
	if (keys_image_hdr_digest(aboot.pt, aboot.ptlen, dg) != 0 ||
	    timingsafe_bcmp(c[UPGRADE_A].f[KEYS_CONFIG_BOOT], dg,
	    sizeof(dg)) != 0) {
		warnx("update-boot: slot A: boot image, config not one pair "
		    "(crash in update): mend by hand; nothing done");
		goto out;
	}
	if (config_hash_color(&c[UPGRADE_A], "A") ||
	    (in->nslot == UPGRADE_SLOTS &&
	    config_hash_color(&c[UPGRADE_B], "B")))
		goto out;
	if ((in->nslot == UPGRADE_SLOTS &&
	    (n[UPGRADE_B] = provision_config(&c[UPGRADE_B], aboot.pt,
	    aboot.ptlen, k->cfg[UPGRADE_B])) == 0) ||
	    (n[UPGRADE_A] = provision_config(&c[UPGRADE_A], in->image,
	    in->imagelen, k->cfg[UPGRADE_A])) == 0) {
		warnx("update-boot: config: stub would refuse");
		goto out;
	}

	/*
	 * The loader, when it is not the stub, written under the first
	 * slot's step: B's when there is one, else A's.  B gets A's image
	 * (a_was), A the release's (a_new).  dom0's TOTP codes, when on,
	 * are sealed to the loader that was: on a loader that changes,
	 * keys.wrap is written after the slots (totp_again), so swmdata's
	 * journal must be readable first (wrap_reclaim): with it shut,
	 * nothing is written.  A mark that does not agree with the ESP is
	 * said (totp_state) before it is turned off.
	 */
	if (in->stub != NULL &&
	    (cur = stub_current(espfd, in->stub, in->stublen)) < 0)
		goto out;
	if (!cur && (totp = totp_state(espfd, k->master[UPGRADE_A],
	    &disk)) != 0) {
		if (totp == -2)
			goto out;
		if (in->store == NULL) {
			warnx("update-boot: TOTP codes on: swmdata not open: "
			    "swmtool unlock first; nothing written");
			goto out;
		}
	}
	/*
	 * B's pair, then A's boot image, then A's config: the commit.  From
	 * the first, a stale temp file's removal on, the ESP has changed:
	 * whatever follows, its times are made one again.  With no B, A's
	 * pair alone: a crash inside it leaves A refused by the stub until
	 * this is run again.
	 */
	ts[0] = ts[1] = in->stamp;
	wrote = 1;
	(void)hdr_words(&hold, a_was, sizeof(a_was));
	(void)hdr_words(&hnew, a_new, sizeof(a_new));
	if (bruns)
		(void)hdr_words(&hb, b_was, sizeof(b_was));
	else
		(void)strlcpy(b_was, why != NULL ? why : "none",
		    sizeof(b_was));
	if (in->nslot == UPGRADE_SLOTS)
		step_next("Writing %sslot B %s (was %s)", cur ? "" :
		    "loader, ", a_was, b_was);
	else
		step_next("Writing %sslot A %s (was %s)", cur ? "" :
		    "loader, ", a_new, a_was);
	if (!cur && stub_write(espfd, in) != 0)
		goto out;
	if (in->nslot == UPGRADE_SLOTS) {
		if (blob_write(espfd, k->master[UPGRADE_A], KEYS_BLOB_BOOT,
		    in->user[UPGRADE_B], aboot.pt, aboot.ptlen) != 0 ||
		    blob_write(espfd, k->master[UPGRADE_A], KEYS_BLOB_CONFIG,
		    in->user[UPGRADE_B], k->cfg[UPGRADE_B],
		    n[UPGRADE_B]) != 0) {
			step_fail("slot B not written whole; slot A "
			    "unchanged");
			goto out;
		}
		step_next("Writing slot A %s (was %s)", a_new, a_was);
	}
	if (blob_write(espfd, k->master[UPGRADE_A], KEYS_BLOB_BOOT,
	    in->user[UPGRADE_A], in->image, in->imagelen) != 0 ||
	    blob_write(espfd, k->master[UPGRADE_A], KEYS_BLOB_CONFIG,
	    in->user[UPGRADE_A], k->cfg[UPGRADE_A], n[UPGRADE_A]) != 0) {
		if (in->nslot == UPGRADE_SLOTS)
			step_fail("slot A not written whole; slot B boots "
			    "old image");
		else
			step_fail("slot A not written whole; run update "
			    "again");
		goto out;
	}
	/*
	 * dom0's TOTP codes, when on, are sealed to the loader that was: on
	 * a loader that changed, new ones or off (totp_again), keys.wrap's
	 * journal taken back first (wrap_reclaim).
	 */
	if (totp != 0 && (wrap_reclaim(espfd, in->store, "update-boot") < 0 ||
	    totp_again(espfd, &disk, in->stub, in->stublen) != 0)) {
		warnx("update-boot: TOTP codes: not changed; next boot halts; "
		    "swmtool totp off");
		goto out;
	}
	rc = 0;
out:
	/*
	 * Every ESP file written again and one time again, the blobs written
	 * whole or not: none says which world changed.
	 */
	if (wrote && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("update-boot: ESP's times or twin: not done");
		rc = -1;
	}
	blob_free(&aboot);
	blob_free(&bboot);
	blob_free(&disk);
	for (s = 0; s < UPGRADE_SLOTS; s++)
		blob_free(&cfg[s]);
	explicit_bzero(c, sizeof(c));
	provision_pages_free(k, sizeof(*k));
	provision_release(&sig);
early:
	update_unlock(espfd);
	for (s = 0; s < UPGRADE_SLOTS; s++)
		if (in->pass[s] != NULL)
			explicit_bzero(in->pass[s], strlen(in->pass[s]));
	return (rc == 0 || wrote ? rc : INSTALL_EXIT_UNWRITTEN);
}

/* update's usage (roots) or update-boot's: the one alone. */
static void
upgrade_usage(int roots)
{
	if (roots)
		fprintf(stderr, "usage: swmtool update [--force] "
		    "[--passwords <file>] [--esp <dev>] [--repo <url>] "
		    "[--kernels <dir|url>] [--stub <path|url>] [<release>]\n");
	else
		fprintf(stderr, "usage: swmtool update-boot [--force] "
		    "[--passwords <file>] [--esp <dev>] [--stub <path|url>] "
		    "[<release>]\n");
}

/*
 * A copy of s in memory locked best effort, s wiped; its length, what
 * cred_free wipes and unlocks, in *lenp.  NULL, said.
 */
static char *
cred_keep(char *s, size_t *lenp)
{
	size_t	 len = strlen(s);
	char	*c;

	if ((c = malloc(len + 1)) == NULL) {
		warn("malloc");
		explicit_bzero(s, len);
		return (NULL);
	}
	memcpy(c, s, len + 1);
	(void)mlock(c, len + 1);
	explicit_bzero(s, len);
	*lenp = len;
	return (c);
}

/*
 * Wipe and free a credential cred_keep made, len its length then: a
 * password is wiped in place before, its strlen 0 by now.
 */
static void
cred_free(char *c, size_t len)
{
	if (c == NULL)
		return;
	explicit_bzero(c, len);
	(void)munlock(c, len + 1);
	free(c);
}

static char	*ask_keep(char *(*)(const char *), const char *, size_t *);

/*
 * user's password: passfile's one line, the user's, or asked on the
 * terminal; kept as cred_keep keeps it, its length in *lenp.  NULL,
 * said.
 */
static char *
pass_read(const char *flag, const char *passfile, const char *user,
    size_t *lenp)
{
	char	*buf, *cur, *u, *p, *pass = NULL;

	*lenp = 0;
	if (passfile == NULL && !isatty(STDIN_FILENO))
		warnx("no %s file, and no terminal to ask on", flag);
	else if (passfile == NULL)
		pass = ask_keep(ask_secret, "Password", lenp);
	else if ((buf = cur = appliance_passfile(flag, passfile)) != NULL) {
		if (appliance_passline(&cur, &u, &p) <= 0 ||
		    strcmp(u, user) != 0 || (pass = cred_keep(p,
		    lenp)) == NULL || appliance_passline(&cur, &u, &p) != 0) {
			warnx("%s: not one line of user's", flag);
			cred_free(pass, *lenp);
			pass = NULL;
		}
		appliance_passfile_free(buf);
	}
	return (pass);
}

/*
 * Asked on the terminal under prompt by asker (ask_secret, echo off;
 * ask_shown, shown), kept as cred_keep keeps it, its length in *lenp.
 * NULL, said.
 */
static char *
ask_keep(char *(*asker)(const char *), const char *prompt, size_t *lenp)
{
	char	*s, *c;

	if ((s = asker(prompt)) == NULL)
		return (NULL);
	c = cred_keep(s, lenp);
	free(s);
	return (c);
}

/*
 * Slot A's credential, then B's, from file (appliance_passfile: lo to hi
 * lines, "username password", A's then B's) or asked on the terminal,
 * each once, echo off, an empty username past lo the last.  Into user and
 * pass, cred_keep's, their lengths in ulen and plen.  Messages name a
 * slot by letter or a line by number, never a username.  How many; -1;
 * or CREDS_UNASKED, a prompt that gave nothing (Ctrl-C, Ctrl-D).  A slot
 * whose user[] is set already is kept, neither read nor asked: place
 * world asks slot B alone, the opener its slot A.
 */
#define CREDS_UNASKED	(-2)
static int
creds(const char *flag, const char *file, int lo, int hi,
    char *user[UPGRADE_SLOTS], size_t ulen[UPGRADE_SLOTS],
    char *pass[UPGRADE_SLOTS], size_t plen[UPGRADE_SLOTS])
{
	char	 prompt[64], *buf, *cur, *u, *p;
	int	 s, got = 1, line = 0, kept = user[0] != NULL;

	if (file != NULL) {
		if ((buf = appliance_passfile(flag, file)) == NULL)
			return (-1);
		cur = buf;
		for (s = 0; s < hi; s++) {
			if (user[s] != NULL)
				continue;
			line++;
			if ((got = appliance_passline(&cur, &u, &p)) <= 0)
				break;
			if ((user[s] = cred_keep(u, &ulen[s])) == NULL ||
			    (pass[s] = cred_keep(p, &plen[s])) == NULL) {
				got = -1;
				break;
			}
		}
		if (got < 0 || s < lo)
			warnx("%s: line %d: not \"username password\" (%s)",
			    flag, line, kept ? "B's alone" : "A's, then B's");
		else if (s == hi && appliance_passline(&cur, &u, &p) != 0) {
			warnx("%s: more than %s (%s)", flag, line == 1 ?
			    "one line" : "two lines", kept ? "B's alone" :
			    "A's, then B's");
			got = -1;
		}
		appliance_passfile_free(buf);
		return (got < 0 || s < lo ? -1 : s);
	}
	if (!isatty(STDIN_FILENO)) {
		warnx("no %s file, and no terminal to ask on", flag);
		return (-1);
	}
	for (s = 0; s < hi; s++) {
		if (user[s] != NULL)
			continue;
		(void)snprintf(prompt, sizeof(prompt), "Slot %s username%s",
		    slot_name[s], s < lo ? "" : " (empty: none)");
		if ((user[s] = ask_keep(ask_secret, prompt, &ulen[s])) == NULL)
			return (CREDS_UNASKED);
		if (s >= lo && user[s][0] == '\0')
			break;
		/* Each slot has its own username: asked again at once. */
		if (s > 0 && strcmp(user[s], user[0]) == 0) {
			warnx("slot %s username: same as slot %s (empty: "
			    "none)", slot_name[s], slot_name[0]);
			cred_free(user[s], ulen[s]);
			user[s] = NULL;
			ulen[s] = 0;
			s--;
			continue;
		}
		(void)snprintf(prompt, sizeof(prompt), "Slot %s password",
		    slot_name[s]);
		if ((pass[s] = ask_keep(ask_secret, prompt, &plen[s])) == NULL)
			return (CREDS_UNASKED);
	}
	return (s);
}

/*
 * A password asked on the terminal under prompt by asker (ask_keep) until
 * take(pass, arg) takes it (0): into *passp, kept as cred_keep keeps it,
 * its length in *lenp.  A miss (take 1) said, "<prompt>: wrong", and
 * asked again, no limit.  0; INSTALL_EXIT_UNWRITTEN, the prompt gave
 * nothing (Ctrl-C, Ctrl-D); or -1, take failed (said).
 */
int
upgrade_pass_until(char *(*asker)(const char *), const char *prompt,
    int (*take)(const char *, void *), void *arg, char **passp, size_t *lenp)
{
	char	*pass;
	int	 r;

	*passp = NULL;
	for (;;) {
		*lenp = 0;
		if ((pass = ask_keep(asker, prompt, lenp)) == NULL)
			return (INSTALL_EXIT_UNWRITTEN);
		if ((r = take(pass, arg)) == 0) {
			*passp = pass;
			return (0);
		}
		cred_free(pass, *lenp);
		*lenp = 0;
		if (r != 1)
			return (-1);
		warnx("%s: wrong; asked again", prompt);
	}
}

/*
 * The release, or its stub (what names which): a path, or an http(s) URL
 * fetched by curl (argv, no shell) to a private temp file, a redirect
 * followed (a GitHub release download is one), read and removed; its
 * signature is checked all the same.  Read whole, within the stub's cap.
 * NULL, said.
 */
static uint8_t *
release_read(const char *rel, const char *what, size_t *len)
{
	char		 tmp[PATH_MAX], max[32], fetch[64];
	uint8_t		*img;
	int		 fd;

	if (strncmp(rel, "https://", 8) != 0 &&
	    strncmp(rel, "http://", 7) != 0)
		return (provision_read(AT_FDCWD, rel, what,
		    KEYS_IMAGE_PREFIX_LEN + 1, KEYS_BOOT_BLOB_MAX -
		    KEYS_BLOB_OVERHEAD, len));
	(void)snprintf(fetch, sizeof(fetch), "fetch %s", what);
	if (tmp_path(tmp, sizeof(tmp), UPGRADE_FETCH_TEMPLATE) != 0)
		return (NULL);
	if ((fd = mkstemp(tmp)) < 0) {
		warn("mkstemp");
		return (NULL);
	}
	(void)close(fd);
	(void)snprintf(max, sizeof(max), "%lu",
	    (unsigned long)(KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD));
	{
		const char *const	av[] = { "curl", "-fsSL",
		    "--max-filesize", max, "-o", tmp, rel, NULL };

		img = run_tool(fetch, av, NULL) != 0 ? NULL :
		    provision_read(AT_FDCWD, tmp, what,
		    KEYS_IMAGE_PREFIX_LEN + 1, KEYS_BOOT_BLOB_MAX -
		    KEYS_BLOB_OVERHEAD, len);
	}
	(void)unlink(tmp);
	return (img);
}

/*
 * The file named name beside rel, a path or a URL: rel up to its last
 * slash, then name.  0, or -1 when it does not fit.
 */
static int
release_sibling(const char *rel, const char *name, char *out, size_t len)
{
	const char	*slash = strrchr(rel, '/');
	int		 n;

	n = slash != NULL ? snprintf(out, len, "%.*s%s",
	    (int)(slash - rel + 1), rel, name) : snprintf(out, len, "%s", name);
	return (n < 0 || (size_t)n >= len ? -1 : 0);
}

/* A loop device, whole or a partition of one: /dev/loopN, /dev/loopNpM. */
static int
esp_is_loop(const char *dev)
{
	const char	*p;

	if (strncmp(dev, UPGRADE_LOOP, sizeof(UPGRADE_LOOP) - 1) != 0)
		return (0);
	p = dev + sizeof(UPGRADE_LOOP) - 1;
	if (*p < '0' || *p > '9')
		return (0);
	while (*p >= '0' && *p <= '9')
		p++;
	if (*p == 'p' && p[1] >= '0' && p[1] <= '9')
		for (p++; *p >= '0' && *p <= '9'; p++)
			;
	return (*p == '\0');
}

/*
 * var's value in place of what, a test hook honoured with a loop device
 * for the ESP alone, and said aloud (what it stands for, said); else what.
 */
static const char *
hook(const char *esp, const char *var, const char *what, const char *said)
{
	if (!esp_is_loop(esp) || getenv(var) == NULL)
		return (what);
	warnx("%s: test hook: %s %s", var, said, getenv(var));
	return (getenv(var));
}

/* verb as root only, never dumpable (a credential may be held), or said. */
static int
as_root(const char *verb, const char *why)
{
	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	if (geteuid() == 0)
		return (0);
	warnx("%s: root only (%s)", verb, why);
	return (-1);
}

/* esp_of asks which ESP of two or more: not with --passwords (scripted). */
static int	esp_ask = 1;

/*
 * The install whose keys.wrap the ESP open at fd holds: byol's
 * (KEYS_BYOL_DIR), dom0's (the root's), or neither.
 */
#define ESP_NONE	0
#define ESP_DOM0	1
#define ESP_BYOL	2
static int
esp_install(int fd)
{
	if (faccessat(fd, KEYS_BYOL_DIR "/" PROVISION_WRAP_NAME, F_OK,
	    AT_SYMLINK_NOFOLLOW) == 0)
		return (ESP_BYOL);
	if (faccessat(fd, PROVISION_WRAP_NAME, F_OK, AT_SYMLINK_NOFOLLOW) ==
	    0)
		return (ESP_DOM0);
	return (ESP_NONE);
}

/*
 * The kind of install on the ESP part, for esp_pick's list: its own
 * mount namespace in a child, the ESP read-only at UPGRADE_EFI,
 * esp_install's; "-" with neither or unread.
 */
static const char *
esp_kind(const char *part, void *arg)
{
	pid_t	pid;
	int	st, fd, k = ESP_NONE;

	(void)arg;
	(void)fflush(NULL);
	if ((pid = fork()) < 0)
		return ("-");
	if (pid == 0) {
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount(part, UPGRADE_EFI, "vfat", MS_RDONLY | MS_NOSUID |
		    MS_NODEV | MS_NOEXEC | MS_NOATIME, NULL) != 0)
			_exit(0);
		if ((fd = open(UPGRADE_EFI, O_RDONLY | O_DIRECTORY |
		    O_CLOEXEC)) >= 0) {
			k = esp_install(fd);
			(void)close(fd);
		}
		(void)umount2(UPGRADE_EFI, UMOUNT_NOFOLLOW);
		_exit(k);
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return ("-");
	k = WIFEXITED(st) ? WEXITSTATUS(st) : ESP_NONE;
	return (k == ESP_BYOL ? "byol" : k == ESP_DOM0 ? "dom0" : "-");
}

static const char	*dev_base(const char *);

/*
 * The ESP of verb: esp, --esp (sdc1 is /dev/sdc1), or else the one
 * partition labelled as the installer labels it, into dev; and where it
 * mounts, into *efi (/efi, but SWM_EFI on a loop device: a test's).  A
 * name that is not there is refused here, before a question or a
 * password.  Two or more labelled: on a terminal (no --passwords) each
 * listed with its disk and kind and one asked, "<label> [<default>]:",
 * the default the first of kind want, else the first (esp_pick); else
 * refused, "ESP: <n> found; --esp <part>".  With part (swmdata's), those
 * on its disk alone.  None among the disks: the labels read whole
 * (dom0_label_dev, with part on its disk alone: a loop device, a
 * test's), else "ESP: none".  NULL, said.
 */
static const char *
esp_at(const char *verb, const char *esp, const char *part,
    const char *label, const char *want, char dev[UPGRADE_DEV_MAX],
    const char **efi)
{
	struct stat	 sb;
	char		 disk[PATH_MAX], dir[PATH_MAX];
	char		 uuid[DOM0_BOOT_PART_LEN] = "";
	int		 rc;

	if (part != NULL && (sys_disk_of(UPGRADE_BLOCK, part, disk) != 0 ||
	    snprintf(dir, sizeof(dir), "%s/%s", UPGRADE_BLOCK, part) >=
	    (int)sizeof(dir) || sys_uevent(dir, "PARTUUID", uuid,
	    sizeof(uuid)) != 0)) {
		warnx("%s: swmdata's partition: no disk, or not GPT", part);
		return (NULL);
	}
	if (esp != NULL) {
		if (strchr(esp, '/') == NULL && snprintf(dev, UPGRADE_DEV_MAX,
		    "/dev/%s", esp) < UPGRADE_DEV_MAX)
			esp = dev;
		if (stat(esp, &sb) != 0) {
			warnx("--esp %s: no such partition", esp);
			return (NULL);
		}
	} else if ((rc = esp_pick("/sys/block", "/dev", part != NULL ?
	    dev_base(disk) : NULL, esp_ask && isatty(STDIN_FILENO) ?
	    ask_line : NULL, label, stdout, esp_kind, NULL, want, dev,
	    UPGRADE_DEV_MAX)) == 0)
		esp = dev;
	else if (rc == -1 && (rc = dom0_label_dev(verb, INSTALL_LABEL_ESP,
	    DOM0_LABEL_VFAT, part != NULL ? uuid : NULL, 0, dev,
	    UPGRADE_DEV_MAX)) == 0)
		esp = dev;
	else {
		if (rc == -1 && part != NULL)
			warnx("ESP: none on %s, swmdata's disk",
			    dev_base(disk));
		else if (rc == -1)
			warnx("ESP: none");
		return (NULL);
	}
	*efi = hook(esp, "SWM_EFI", UPGRADE_EFI, "ESP mounts at");
	return (esp);
}

/* esp_at's for a dom0 command: "Update" asked, dom0's the default. */
static const char *
esp_of(const char *verb, const char *esp, char dev[UPGRADE_DEV_MAX],
    const char **efi)
{
	return (esp_at(verb, esp, NULL, "Update", "dom0", dev, efi));
}

/* A device's name under /dev: /dev/sdc1 and sdc1 are sdc1. */
static const char *
dev_base(const char *dev)
{
	const char	*b;

	return ((b = strrchr(dev, '/')) != NULL ? b + 1 : dev);
}

/*
 * A test's cut at keys.wrap (SWM_CRASH, on a loop device): "after" past
 * it, anything else before it; 0 none.  A world added or a place world
 * cut off there, for the reclaim to find.
 */
static int
crash_hook(const char *esp)
{
	const char	*v;

	if ((v = hook(esp, "SWM_CRASH", NULL, "cut off at keys.wrap:")) ==
	    NULL)
		return (0);
	return (strcmp(v, "after") == 0 ? PROVISION_CRASH_AFTER :
	    PROVISION_CRASH_BEFORE);
}

/* unlock's swmdata node: UNLOCK_NODE, but SWM_UNLOCK_NODE a test's. */
static const char *
unlock_node(const char *esp)
{
	return (hook(esp, "SWM_UNLOCK_NODE", UNLOCK_NODE, "unlock's node is"));
}

/*
 * swmdata open at mnt already: mounted there, or mapped by an unlock
 * before, its node there till poweroff.  1 open, 0 not.
 */
static int
swmdata_open(const char *mnt, const char *node)
{
	struct stat	sb;

	return (dom0_mounted(mnt) || lstat(node, &sb) == 0);
}

/*
 * The swmdata a command opened at mnt, closed, done or not; dc's node
 * empty, none.  0, or -1 said.
 */
static int
swmdata_shut(const char *mnt, struct dmcrypt *dc)
{
	if (dc->node[0] == '\0')
		return (0);
	if (umount2(mnt, UMOUNT_NOFOLLOW) != 0)
		warn("umount %s", mnt);
	if (dmcrypt_close(dc) != 0) {
		warnx("swmdata: not closed; power off");
		return (-1);
	}
	return (0);
}

/*
 * The partition that holds the file system store is on, through its
 * mapping (swmdata is a crypt line: one slave), into part, and its disk
 * into disk (PATH_MAX).  0, or -1.
 */
static int
store_disk(const char *store, char *disk, char part[NAME_MAX + 1])
{
	struct dirent	*de;
	struct stat	 sb;
	DIR		*d;
	char		 p[PATH_MAX];
	int		 n = 0;

	if (stat(store, &sb) != 0 || snprintf(p, sizeof(p),
	    "/sys/dev/block/%u:%u/slaves", major(sb.st_dev),
	    minor(sb.st_dev)) >= (int)sizeof(p) || (d = opendir(p)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.' && n++ == 0)
			(void)snprintf(part, NAME_MAX + 1, "%s", de->d_name);
	(void)closedir(d);
	return (n == 1 ? sys_disk_of(UPGRADE_BLOCK, part, disk) : -1);
}

/*
 * The store, on swmdata open on the ESP's disk: the installer lays them
 * together, and another install's disk in the box carries a swmdata too,
 * which the monitor of rescue or an unlock may have open.  The store
 * named by the hook on a loop device (a test's).  NULL, said.
 */
static const char *
store_on(const char *esp)
{
	const char	*store;
	char		 sd[PATH_MAX], ed[PATH_MAX], part[NAME_MAX + 1];

	store = hook(esp, "SWM_STORE", SESSION_IMAGE_ROOT, "store is");
	if (access(store, F_OK) != 0) {
		warnx("%s: swmdata not open: swmtool unlock first", store);
		return (NULL);
	}
	if (store_disk(store, sd, part) != 0 || sys_disk_of(UPGRADE_BLOCK,
	    dev_base(esp), ed) != 0 || strcmp(sd, ed) != 0) {
		warnx("%s: swmdata open, not on disk of %s: refused",
		    store, esp);
		return (NULL);
	}
	return (store);
}

/*
 * The store when no ESP is named yet: SESSION_IMAGE_ROOT, or SWM_STORE on
 * a TEST-key build (no loop device yet to hold the hook to, as hook does).
 */
static const char *
store_unnamed(void)
{
	int	test;

	(void)appliance_release_key(&test);
	if (!test || getenv("SWM_STORE") == NULL)
		return (SESSION_IMAGE_ROOT);
	warnx("SWM_STORE: test hook: store is %s", getenv("SWM_STORE"));
	return (getenv("SWM_STORE"));
}

/* store_on's, when swmdata is open at all; NULL, unsaid, when not. */
static const char *
store_if_open(const char *esp)
{
	if (access(hook(esp, "SWM_STORE", SESSION_IMAGE_ROOT,
	    "store is"), F_OK) != 0)
		return (NULL);
	return (store_on(esp));
}

/*
 * The worlds' repo (APPLIANCE_REPO), or with kernels the release's VM
 * kernels (APPLIANCE_KERNELS): beside this swmtool, the stick's or a
 * build box's release's, or the copy in rescue's root; SWM_OWN_REPO or
 * SWM_KERNELS on a loop device, a test's.  Its index must be there.  *p
 * holds the path for the caller to free.  The path, or NULL said.
 */
static const char *
own_repo(const char *esp, int kernels, char **p)
{
	const char	*own;

	if ((*p = exe_near(kernels ? APPLIANCE_KERNELS : APPLIANCE_REPO)) ==
	    NULL) {
		warn("exe_near");
		return (NULL);
	}
	own = hook(esp, kernels ? "SWM_KERNELS" : "SWM_OWN_REPO", *p, kernels ?
	    "VM kernels are" : "worlds' repo is");
	if ((kernels ? kernels_is(own) : repo_is(own)) != 0) {
		warnx("%s: %s", own, kernels ? "no VM kernels beside swmtool "
		    "(make release)" : "no worlds' repo beside swmtool (agent, "
		    "rescue swmtool)");
		return (NULL);
	}
	return (own);
}

/*
 * update's VM kernels: given, an http(s) URL fetched into a private
 * directory made in tmp (PATH_MAX; "" when none,
 * else the caller removes it), or a path; none given, own_repo's.  The
 * directory, or NULL said.
 */
static const char *
kernels_src(const char *esp, const char *given, char **p, char *tmp)
{
	tmp[0] = '\0';
	if (given == NULL)
		return (own_repo(esp, 1, p));
	if (strncmp(given, "https://", 8) == 0 ||
	    strncmp(given, "http://", 7) == 0) {
		if (tmp_path(tmp, PATH_MAX, UPGRADE_FETCH_TEMPLATE) != 0) {
			tmp[0] = '\0';
			return (NULL);
		}
		if (mkdtemp(tmp) == NULL) {
			warn("mkdtemp");
			tmp[0] = '\0';
			return (NULL);
		}
		return (kernels_fetch(given, tmp) == 0 ? tmp : NULL);
	}
	if (kernels_is(given) != 0) {
		warnx("%s: no VM kernels there (make release)", given);
		return (NULL);
	}
	return (given);
}

/*
 * Mount esp at efi in a mount namespace of our own, private (nothing
 * mounted reaches the host, or outlives us), run fn on it, unmount it and
 * flush the device: vfat has no sync_fs, and what the unmount writes
 * reaches the disk only with a flush.  0, or -1.
 */
static int
upgrade_mounted(const char *esp, const char *efi, int (*fn)(int, void *),
    void *arg)
{
	int	fd, rc;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		warn("own mount namespace");
		return (-1);
	}
	if (mount(esp, efi, "vfat", MS_NOSUID | MS_NODEV | MS_NOEXEC |
	    MS_NOATIME, NULL) != 0) {
		warn("mount %s at %s", esp, efi);
		return (-1);
	}
	if ((fd = open(efi, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", efi);
		rc = -1;
	} else {
		rc = fn(fd, arg);
		(void)close(fd);
	}
	if (umount2(efi, UMOUNT_NOFOLLOW) != 0) {
		warn("umount %s", efi);
		rc = -1;
	}
	if ((fd = open(esp, O_RDONLY | O_CLOEXEC)) < 0 || fsync(fd) != 0) {
		warn("flush %s", esp);
		rc = -1;
	}
	if (fd >= 0)
		(void)close(fd);
	return (rc);
}

/*
 * A command's exit from what its run gave: 0; 3 (INSTALL_EXIT_UNWRITTEN),
 * a question gave nothing and nothing was written; else 1.
 */
static int
run_exit(int r)
{
	return (r == 0 || r == INSTALL_EXIT_UNWRITTEN ? r : 1);
}

/*
 * The repo, asked as install asks it, when no --repo and the password is
 * asked, not read; Enter is the default mirror ("an enter should pick the
 * default or whatever the user typed takes over").  A bad one asked
 * again.  The answer, for the caller to free; NULL at the end of
 * input.
 */
static char *
repo_ask(void)
{
	char	*asked;

	while ((asked = ask_line("Package repository",
	    INSTALL_REPO_DEFAULT)) != NULL) {
		if (answer_valid("repo", asked))
			return (asked);
		warnx("'%s': not https URL or absolute path", asked);
		free(asked);
	}
	return (NULL);
}

static int	byol_roots(const char *, const char *, const char *);
static int	update_roots(const char *, const char *, const char *,
		    const char *, const char *, char *, char *,
		    struct dmcrypt *);

/* upgrade_boot, on the ESP upgrade_mounted opened. */
static int
boot_on(int espfd, void *arg)
{
	const struct upgrade_in	*in = arg;

	return (upgrade_boot(espfd, in));
}

/*
 * A's and B's credentials checked, as upgrade_boot will open them, on
 * copies: before update opens swmdata, so a wrong one changes nothing.
 */
static int
creds_on(int espfd, void *arg)
{
	const struct upgrade_in	*in = arg;
	struct upgrade_keys	*k;
	char			*p[UPGRADE_SLOTS] = { NULL, NULL }, *t;
	size_t			 pl[UPGRADE_SLOTS] = { 0, 0 };
	int			 s, rc = -1;

	for (s = 0; s < in->nslot; s++) {
		if ((t = strdup(in->pass[s])) == NULL) {
			warn("strdup");
			goto out;
		}
		p[s] = cred_keep(t, &pl[s]);
		free(t);
		if (p[s] == NULL)
			goto out;
	}
	if ((k = provision_pages(sizeof(*k), "update keys")) == NULL)
		goto out;
	rc = world_open(espfd, in->user, p, in->nslot, k);
	provision_pages_free(k, sizeof(*k));
out:
	for (s = 0; s < UPGRADE_SLOTS; s++)
		cred_free(p[s], pl[s]);
	return (rc);
}

int
upgrade_creds(int espfd, const char *file, struct upgrade_in *in,
    char *user[UPGRADE_SLOTS], size_t ulen[UPGRADE_SLOTS],
    char *pass[UPGRADE_SLOTS], size_t plen[UPGRADE_SLOTS])
{
	int	s, r;

	for (;;) {
		if ((r = creds("--passwords", file, 1, UPGRADE_SLOTS, user,
		    ulen, pass, plen)) < 1)
			return (r == CREDS_UNASKED ? INSTALL_EXIT_UNWRITTEN :
			    -1);
		in->nslot = r;
		for (s = 0; s < UPGRADE_SLOTS; s++) {
			in->user[s] = user[s];
			in->pass[s] = pass[s];
		}
		/* world_open's 1, said: asked again, on a terminal. */
		if ((r = creds_on(espfd, in)) == 0)
			return (0);
		if (file != NULL || r != 1)
			return (-1);
		for (s = 0; s < UPGRADE_SLOTS; s++) {
			cred_free(user[s], ulen[s]);
			cred_free(pass[s], plen[s]);
			user[s] = pass[s] = NULL;
			ulen[s] = plen[s] = 0;
			in->user[s] = NULL;
			in->pass[s] = NULL;
		}
	}
}

/* upgrade_creds, upgrade_mounted's fn: its exit into rc. */
struct creds_ask {
	const char		*file;
	struct upgrade_in	*in;
	char			**user, **pass;
	size_t			*ulen, *plen;
	int			 rc;
};

static int
creds_ask_on(int espfd, void *arg)
{
	struct creds_ask	*a = arg;

	a->rc = upgrade_creds(espfd, a->file, a->in, a->user, a->ulen,
	    a->pass, a->plen);
	return (a->rc == 0 ? 0 : -1);
}

/*
 * byol's update (doc/design-byol-update.md): swmtool update finds byol's
 * ESP by KEYS_BYOL_DIR's keys.wrap on it, where a dom0's has its own at
 * the top.  upgrade_mounted's fn: into arg, a struct byol_look, byol,
 * the TPM on, and the root's uuid, the ESP's command line's
 * rd.luks.uuid (the one install pinned).  0; -1 said when byol's
 * keys.wrap does not read: whether the TPM is on is not known, and a
 * stub laid over a keys.wrap it cannot read would not boot; or when the
 * command line names no root.
 */
struct byol_look {
	int	byol;
	int	tpm;
	char	luks[64];
};

/* The root key by a password or phrase (preboot_root_key), on the ESP. */
struct byol_key {
	const char	*secret;
	struct secret	*key;
};

static int
byol_key_on(int espfd, void *arg)
{
	struct byol_key	*k = arg;
	int		 d, rc;

	if ((d = openat(espfd, KEYS_BYOL_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn(KEYS_BYOL_DIR);
		return (-1);
	}
	rc = preboot_root_key(d, k->secret, k->key);
	(void)close(d);
	return (rc);
}

static int
byol_look_on(int espfd, void *arg)
{
	struct byol_look	*b = arg;
	FILE			*f = NULL;
	int			 d, fd = -1, on = 0;

	if ((d = openat(espfd, KEYS_BYOL_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (0);
	b->byol = faccessat(d, PROVISION_WRAP_NAME, F_OK,
	    AT_SYMLINK_NOFOLLOW) == 0;
	if (b->byol)
		on = preboot_tpm_mode(d);
	b->tpm = on < 0 ? PREBOOT_TPM_A : on;
	if (b->byol && on >= 0 && ((fd = openat(d, "cmdline", O_RDONLY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || (f = fdopen(fd, "r")) == NULL ||
	    plan_luks_uuid(f, b->luks, sizeof(b->luks)) != 0)) {
		warnx("cmdline: no rd.luks.uuid; nothing changed");
		on = -1;
	}
	if (f != NULL)
		(void)fclose(f);
	else if (fd >= 0)
		(void)close(fd);
	(void)close(d);
	return (on < 0 ? -1 : 0);
}

/*
 * The byol root's partition on esp's disk: the one whose LUKS header
 * has uuid, the one install pinned (disk_luks_part), into out.  0, or
 * -1 said.
 */
static int
byol_root_of(const char *esp, const char *uuid, char *out, size_t cap)
{
	char	 sys[PATH_MAX], dir[PATH_MAX];

	(void)snprintf(sys, sizeof(sys), "/sys/class/block/%s/..",
	    dev_base(esp));
	if (realpath(sys, dir) == NULL) {
		warn("%s", sys);
		return (-1);
	}
	return (disk_luks_part(dir, "/dev", uuid, out, cap));
}

/*
 * Does byol's root (arg) open with pass: 0; 1, not (cryptsetup's 2, no
 * key with it); or -1 said.  No mapping made.
 */
static int
byol_takes(const char *pass, void *arg)
{
	const char *const	argv[] = { "cryptsetup", "open",
	    "--test-passphrase", "--type", "luks2", arg, NULL };
	int			r;

	if ((r = run_tool_exit(argv, (char *)pass)) == 0)
		return (0);
	if (r == 2)
		return (1);
	warnx("%s: does not open: cryptsetup exit %d", (const char *)arg, r);
	return (-1);
}

/*
 * Does byol's root (arg) open with the recovery phrase typed, its words
 * as keyslot 31 keeps them (keys_phrase_canon): byol_takes', and 1 for
 * no phrase.
 */
static int
byol_takes_phrase(const char *pass, void *arg)
{
	char	words[KEYS_PHRASE_MAX];
	int	bad, r = 1;

	if (keys_phrase_canon(pass, words, &bad) == 0)
		r = byol_takes(words, arg);
	explicit_bzero(words, sizeof(words));
	return (r);
}

/*
 * byol's one password, into *passp, its length in *lenp: passfile's one
 * line's, or asked until root takes it (upgrade_pass_until).  The root
 * of a box whose boot takes the TPM and the password (tpm, D) has no
 * password keyslot: the recovery phrase is asked, and kept as its words
 * are on the root.  0, or INSTALL_EXIT_UNWRITTEN said (nothing written:
 * the prompt gave nothing, or the password was refused).
 */
static int
byol_pass(const char *passfile, const char *root, int tpm, char **passp,
    size_t *lenp)
{
	char	*buf, *cur, *u, *p, words[KEYS_PHRASE_MAX];
	int	 r, bad;

	*passp = NULL;
	*lenp = 0;
	if (passfile == NULL) {
		if (!isatty(STDIN_FILENO)) {
			warnx("PASSWORD: no --passwords, no terminal");
			return (INSTALL_EXIT_UNWRITTEN);
		}
		r = tpm == PREBOOT_TPM_D ?
		    upgrade_pass_until(ask_shown, "Recovery phrase",
		    byol_takes_phrase, (void *)root, passp, lenp) :
		    upgrade_pass_until(ask_secret, "Password", byol_takes,
		    (void *)root, passp, lenp);
		if (r != 0)
			return (r < 0 ? INSTALL_EXIT_UNWRITTEN : r);
	} else {
		if ((buf = cur = appliance_passfile("--passwords",
		    passfile)) == NULL)
			return (INSTALL_EXIT_UNWRITTEN);
		if (appliance_passline(&cur, &u, &p) <= 0 ||
		    (*passp = cred_keep(p, lenp)) == NULL)
			warnx("--passwords: no line");
		appliance_passfile_free(buf);
		if (*passp == NULL)
			return (INSTALL_EXIT_UNWRITTEN);
	}
	if (tpm != PREBOOT_TPM_D)
		return (0);
	r = keys_phrase_canon(*passp, words, &bad);
	cred_free(*passp, *lenp);
	*passp = NULL;
	*lenp = 0;
	if (r != 0) {
		warnx("--passwords: not recovery phrase");
		return (INSTALL_EXIT_UNWRITTEN);
	}
	return ((*passp = cred_keep(words, lenp)) == NULL ?
	    INSTALL_EXIT_UNWRITTEN : 0);
}

/*
 * A run killed before its close left byol's root open as map (dm its
 * node): closed first, its store's root mapping and loop with it, which
 * outlive the namespace.  Its mounts were its namespace's, gone with it
 * (upgrade_mounted); one mounted elsewhere keeps it in use.  0, or -1
 * said.
 */
static int
byol_stale(const char *map, const char *dm)
{
	const char	*sv[PLAN_STORE_ARGV];
	const char	*argv[4] = { "cryptsetup", "close", map, NULL };

	if (access(dm, F_OK) != 0)
		return (0);
	plan_store_argv(sv, "close", map, "-", NULL, NULL);
	if (run_tool("close stale store", sv, NULL) != 0) {
		warnx("%s: its store's root in use; nothing changed", dm);
		return (-1);
	}
	if (run_tool("close stale root", argv, NULL) != 0) {
		warnx("%s: in use; its store's root closed, it not", dm);
		return (-1);
	}
	return (0);
}

/*
 * byol's root at target unmounted, its store's root unmapped and the
 * store at target.store unmounted, then map closed.  0, or -1 said.
 */
static int
byol_shut(const char *target, const char *map)
{
	const char	*argv[4] = { "umount", "-R", target, NULL };
	const char	*sv[PLAN_STORE_ARGV];
	char		 mnt[PATH_MAX];
	int		 i;

	for (i = 0; i < 10 && run_tool("unmount root", argv, NULL) != 0;
	    i++)
		(void)usleep(300000);
	if ((size_t)snprintf(mnt, sizeof(mnt), "%s.store", target) >=
	    sizeof(mnt)) {
		warnx("%s.store: too long", target);
		return (-1);
	}
	plan_store_argv(sv, "close", map, mnt, NULL, NULL);
	if (run_tool("close the store", sv, NULL) != 0)
		return (-1);
	argv[0] = "cryptsetup";
	argv[1] = "close";
	argv[2] = map;
	return (run_tool("close root", argv, NULL) != 0 ? -1 : 0);
}

/* A vmlinuz-<version> in /boot, for scandir. */
static int
byol_vmlinuz(const struct dirent *de)
{
	return (strncmp(de->d_name, "vmlinuz-", 8) == 0 &&
	    de->d_name[8] != '\0');
}

/* The newest first, for scandir. */
static int
byol_newest(const struct dirent **a, const struct dirent **b)
{
	return (strverscmp((*b)->d_name, (*a)->d_name));
}

/*
 * The kernels in the root at target's /boot, each one's version, the
 * newest first, ", " between, into out ("": none): each vmlinuz-<ver> a
 * regular file, a link to one too, as the kernel hook takes them
 * (update_hook_script's [ -f ]).
 */
static void
byol_kernels(const char *target, char *out, size_t cap)
{
	struct dirent	**de;
	struct stat	  sb;
	char		  boot[PATH_MAX];
	int		  i, n, d;

	out[0] = '\0';
	(void)snprintf(boot, sizeof(boot), "%s/boot", target);
	if ((d = open(boot, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return;
	if ((n = scandir(boot, &de, byol_vmlinuz, byol_newest)) < 0) {
		(void)close(d);
		return;
	}
	for (i = 0; i < n; i++) {
		if (fstatat(d, de[i]->d_name, &sb, 0) == 0 &&
		    S_ISREG(sb.st_mode)) {
			if (out[0] != '\0')
				(void)strlcat(out, ", ", cap);
			(void)strlcat(out, de[i]->d_name + 8, cap);
		}
		free(de[i]);
	}
	free(de);
	(void)close(d);
}

/* byol_update's last step, a STEP_CALL: the sessions' packages. */
struct byol_sessions {
	const char	*esp, *target, *own;
	int		 host;		/* the host's steps done */
};

static int
byol_sessions_call(void *arg)
{
	struct byol_sessions	*b = arg;

	b->host = 1;
	return (byol_roots(b->esp, b->target, b->own) == 0 ? 0 : -1);
}

/* The rollback ttd stages (tt back), its path on the running box. */
#define BACK_NEXT	\
	PLAN_STORE_AT "/" SESSION_IMAGE_STORE "/" PLAN_STORE_ROOT_NEXT

/* plan's steps run, a heading line for each: 0, or -1.  plan freed. */
static int
back_run(struct plan *p)
{
	int	rc;

	step_begin(plan_steps(p));
	rc = plan_execute(p);
	step_end();
	plan_free(p);
	return (rc == 0 ? 0 : -1);
}

/*
 * The staged root mapped by the root's key (the disk key, read from
 * the root's live mapping), as libtt maps a point, its node in /dev
 * (root's alone; /run is nodev), and mounted read-write (its hook writes
 * its sums) at root, dir/root.  0, or -1 said.
 */
static int
back_map(const char *dir, char root[PATH_MAX], struct dmcrypt *dc)
{
	uint8_t		 key[KEYS_DISK_KEY_LEN];
	char		 node[PATH_MAX];
	int		 fd, rc = -1;

	if ((size_t)snprintf(root, PATH_MAX, "%s/root", dir) >= PATH_MAX ||
	    (size_t)snprintf(node, sizeof(node), "/dev/swm-back-%ld",
	    (long)getpid()) >= sizeof(node) || mkdir(root, 0700) != 0) {
		warn("tt back: %s", dir);
		return (-1);
	}
	if (mlock(key, sizeof(key)) != 0)
		warn("tt back: mlock");	/* on: the box may lack the limit */
	if (dmcrypt_key_read(PLAN_STORE_NAME PLAN_STORE_ROOT_SUFFIX, key,
	    sizeof(key)) != 0)
		warnx("tt back: the root's key is not in its mapping");
	else if ((fd = open(BACK_NEXT, O_RDWR | O_NOFOLLOW | O_CLOEXEC)) < 0)
		warn("tt back: " BACK_NEXT);
	else if (dmcrypt_open(fd, key, sizeof(key),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, "swmback-", dc) != 0)
		warnx("tt back: the staged root does not map");
	else if (mount(dc->node, root, "xfs", MS_NOSUID | MS_NODEV,
	    "nouuid") != 0) {
		warn("tt back: the staged root does not mount");
		(void)dmcrypt_close(dc);
	} else
		rc = 0;
	explicit_bzero(key, sizeof(key));
	return (rc);
}

/*
 * The staged root mapped by the root's key and mounted (back_map), its
 * kernels laid on esp by this swmtool's hook (plan_byol_kernels), then
 * sealed as swmtool update seals, by the staged root, when the box's TPM
 * is on.  Still staged after (a kernel's install cancels it while this
 * waits on the ESP's lock): 0, or -1.
 */
static int
back_lay(const char *esp)
{
	const char	*um[] = { "umount", "-R", NULL, NULL };
	char		 tmp[] = "/run/swm-back.XXXXXX", root[PATH_MAX];
	char		 dir[PATH_MAX];
	struct dmcrypt	 dc;
	struct plan	 p;
	int		 d, m, rc = -1;

	if (mkdtemp(tmp) == NULL) {
		warn("tt back: %s", tmp);
		return (-1);
	}
	memset(&p, 0, sizeof(p));
	if (back_map(tmp, root, &dc) == 0) {
		plan_byol_kernels(esp, root, &p);
		rc = back_run(&p);
		if (rc == 0 && (size_t)snprintf(dir, sizeof(dir), "%s/"
		    KEYS_BYOL_DIR, esp) < sizeof(dir) && (d = open(dir,
		    O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
			if ((m = preboot_tpm_mode(d)) >= 0 &&
			    m != PREBOOT_TPM_A &&
			    preboot_tpm("seal", esp, root, NULL) != 0)
				warnx("tt back: not sealed: the next boot "
				    "asks the password");
			(void)close(d);
		}
		/* Its binds first, then the root, written, then its map. */
		um[2] = root;
		if (run_tool("unmount the staged root", um, NULL) != 0 ||
		    dmcrypt_close(&dc) != 0)
			rc = -1;
	}
	(void)rmdir(root);
	(void)rmdir(tmp);
	if (rc == 0 && access(BACK_NEXT, F_OK) != 0) {
		warnx("tt back: the rollback cancelled while its kernels were "
		    "laid");
		rc = -1;
	}
	return (rc);
}

int
byol_back_kernels(void)
{
	const char	*sv[PLAN_STORE_ARGV];
	char		 root[PATH_MAX], esp[PATH_MAX];
	struct plan	 p;
	struct stat	 st;

	/* Its mounts its own: none reaches the box's, all gone at its end. */
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		warn("tt back: a mount namespace");
	else if (stat(PLAN_STORE_ROOTDEV, &st) != 0 ||
	    dom0_mount_of(st.st_rdev, root, sizeof(root)) != 0 ||
	    (size_t)snprintf(esp, sizeof(esp), "%s/boot/efi",
	    strcmp(root, "/") == 0 ? "" : root) >= sizeof(esp))
		warnx("tt back: the root's mount not found");
	else if (back_lay(esp) == 0)
		return (0);
	else {
		/* The ESP the running root's again: it boots what it lists. */
		memset(&p, 0, sizeof(p));
		plan_byol_kernels(NULL, root, &p);
		if (back_run(&p) == 0)
			warnx("tt back: the root's kernels laid again");
		else
			warnx("tt back: the root's kernels not laid again: "
			    "swmtool update from the stick");
	}
	plan_store_argv(sv, "cancel", "-", "-", PLAN_STORE_AT, NULL);
	if (run_tool("cancel the rollback", sv, NULL) == 0)
		warnx("tt back: the rollback cancelled");
	return (1);
}

/*
 * swmtool update on a byol: -1 when esp's disk is not one (the caller
 * goes on, dom0's), else 0, INSTALL_EXIT_UNWRITTEN (refused before the
 * root opened: nothing written), or 1, said.  The root opened
 * (plan_byol_open), its versions checked (fill_byol_versions: an older
 * stick refused but with force) and its steps named by what it has
 * (plan_byol_name), then the stick's release laid and the sessions'
 * packages updated as plan_byol_update says: one screen of both plans'
 * steps.  The root
 * unmounted and closed whatever happened.
 */
static int
byol_update(const char *esp, const char *efi, const char *passfile,
    int force)
{
	struct plan		 open, up;
	int			 opened;
	struct byol_key		 bk;
	struct secret		 rk = { -1, NULL, 0, "" };
	struct byol_sessions	 bs;
	char			 root[UPGRADE_DEV_MAX], *rel, *self, *tree = NULL;
	char			 now[128], was[128], kern[256];
	char			*map = NULL, *pass = NULL;
	char			*dm = NULL, *own = NULL;
	const char		*target;
	size_t			 plen = 0;
	struct byol_look	 b;
	char			 espat[PATH_MAX];
	int			 rc = INSTALL_EXIT_UNWRITTEN, closed = 1;
	int			 refused = 0, sealed = 0;

	memset(&b, 0, sizeof(b));
	memset(&open, 0, sizeof(open));
	memset(&up, 0, sizeof(up));
	memset(&bs, 0, sizeof(bs));
	rel = exe_near("../release");
	self = exe_near(NULL);
	if (rel == NULL || self == NULL || asprintf(&own, "%s/"
	    APPLIANCE_REPO_NAME, rel) < 0 || asprintf(&tree, "%s/"
	    APPLIANCE_BYOL_NAME, rel) < 0) {
		warnx("RELEASE: not beside swmtool");
		goto out;
	}
	if (upgrade_mounted(esp, efi, byol_look_on, &b) != 0)
		goto out;
	if (!b.byol) {
		rc = -1;
		goto out;
	}
	if (byol_root_of(esp, b.luks, root, sizeof(root)) != 0)
		goto out;
	(void)fflush(stdout);
	/* Asked: a wrong one asked again, before anything opens. */
	if ((rc = byol_pass(passfile, root, b.tpm, &pass, &plen)) != 0)
		goto out;
	rc = INSTALL_EXIT_UNWRITTEN;
	if (asprintf(&map, "swmupdate-%s", dev_base(root)) < 0) {
		warn("asprintf");
		map = NULL;
		goto out;
	}
	target = hook(esp, "SWM_TARGET", INSTALL_TARGET, "root mounts at");
	if (asprintf(&dm, "/dev/mapper/%s", map) < 0) {
		warn("asprintf");
		dm = NULL;
		goto out;
	}
	if (byol_stale(map, dm) != 0)
		goto out;
	bs.esp = esp;
	bs.target = target;
	bs.own = own;
	bk.secret = pass;
	bk.key = &rk;
	if (upgrade_mounted(esp, efi, byol_key_on, &bk) != 0) {
		warnx("DISK: no root key; nothing changed");
		goto out;
	}
	(void)plan_byol_open(root, map, target, pass, NULL, rk.path, &open);
	cred_free(pass, plen);
	pass = NULL;
	(void)plan_byol_update(esp, target, self, rel, byol_sessions_call,
	    &bs, &up);
	rc = 1;		/* from here a step may write */
	step_begin(plan_steps(&open) + plan_steps(&up));
	opened = plan_execute(&open);
	secret_close(&rk);		/* the root key's last use */
	if (opened == 0) {
		if (fill_byol_versions(tree, target, force, now, was,
		    sizeof(now)) != 0)
			refused = 1;
		else {
			byol_kernels(target, kern, sizeof(kern));
			plan_byol_name(&up, now, was, kern);
			if (plan_execute(&up) == 0)
				rc = 0;
		}
	}
	step_end();
	/*
	 * The TPM on: each kernel the hook made again lost its old seal
	 * (its lay()), and the hook seals nothing here (plan_byol_hook);
	 * each sealed from the stick as the hook seals (preboot tpm seal,
	 * the root's KEK, sums, command line and stub), by this boot's
	 * event log (media-init mounts securityfs).  The ESP still at the
	 * root's /boot/efi.
	 */
	if (rc == 0 && b.tpm != PREBOOT_TPM_A && (size_t)snprintf(espat,
	    sizeof(espat), "%s/boot/efi", target) < sizeof(espat))
		sealed = preboot_tpm("seal", espat, target, NULL) == 0;
	/*
	 * Taken down, after a failure too; the root not opened (a wrong
	 * password) mounted nothing.
	 */
	if (access(dm, F_OK) != 0) {
		warnx("DISK: not opened; nothing changed");
		goto out;
	}
	if (byol_shut(target, map) != 0) {
		/* What was laid is laid: the root is open still, no more. */
		if (rc == 0) {
			warnx("%s: still open; reboot", dm);
			closed = 0;
		}
		rc = 1;
	}
	(void)sync();
	/*
	 * What the next boot shows.  Sealed from the stick: as the disk's
	 * boot, or, a firmware that measured the stick otherwise, other
	 * PCRs, and the stub says tampering.  Not sealed: no seal (the
	 * hook took the old one out), so B's seal missing, D's no key.
	 */
	if (bs.host && b.tpm == PREBOOT_TPM_B)
		printf(sealed ? "NOTE: TPM sealed from stick; if next boot "
		    "says tampering suspected, firmware measured stick "
		    "otherwise: password once, then reseals\n" :
		    "NOTE: TPM not sealed; next boot says TPM seal missing: "
		    "password once, then reseals\n");
	else if (bs.host && b.tpm == PREBOOT_TPM_D)
		printf(sealed ? "NOTE: TPM sealed from stick; if next boot "
		    "halts, tampering suspected, firmware measured stick "
		    "otherwise: swmtool recover\n" :
		    "NOTE: TPM not sealed; next boot halts, TPM gave no key: "
		    "swmtool recover\n");
	if (rc != 0 && !bs.host && !refused && closed)
		warnx("STOPPED: box still boots; swmtool update again");
out:
	secret_close(&rk);
	cred_free(pass, plen);
	plan_free(&open);
	plan_free(&up);
	free(dm);
	free(own);
	free(tree);
	free(map);
	free(rel);
	free(self);
	return (rc);
}

/*
 * swmtool recover (preboot_tpm_recover): byol's disk under the stick, or
 * on any Linux: its ESP as update finds it (esp_of, byol_look_on), its
 * root (byol_root_of), opened and mounted at target (recover_root).
 */
struct recover_disk {
	const char	*esp;		/* the partition */
	const char	*efi;		/* where it mounts */
	const char	*target;
	char		 root[UPGRADE_DEV_MAX];
};

/*
 * preboot_tpm_recover's with_root: the root opened by the key in the
 * file key (the disk key's memfd), mounted at target, fn run on it,
 * closed.  fn's return; 1 when fn succeeded and the root did not close;
 * or -1 said.
 */
static int
recover_root(const char *key, int (*fn)(const char *, void *),
    void *fnarg, void *arg)
{
	struct recover_disk	*r = arg;
	struct plan	 plan;
	char		*map = NULL, *dm = NULL;
	int		 rc = -1;

	memset(&plan, 0, sizeof(plan));
	if (asprintf(&map, "swmrecover-%s", dev_base(r->root)) < 0 ||
	    asprintf(&dm, "/dev/mapper/%s", map) < 0) {
		warn("asprintf");
		dm = NULL;
		goto out;
	}
	if (byol_stale(map, dm) != 0)
		goto out;
	/* recover's key is the disk key, the root's too (decision 6). */
	(void)plan_byol_open(r->root, map, r->target, NULL, key, key, &plan);
	if (plan_execute(&plan) == 0)
		rc = fn(r->target, fnarg);
	if (access(dm, F_OK) == 0 && byol_shut(r->target, map) != 0) {
		if (rc == 0)
			rc = 1;		/* said after done */
		else
			warnx("recover: disk still open; reboot");
	}
out:
	plan_free(&plan);
	free(map);
	free(dm);
	return (rc);
}

/*
 * The release at rel, whole and checked under pk, and its stub: what
 * sgiven names, else the release's sibling, the stick's and a mirror's
 * alike, held to the release (upgrade_stub_bad).  A sibling that is not
 * there -- a mirror from before the release carried one -- is *stub
 * NULL; one named must read.  0 with *img, *len, h, and *stub with its PE
 * at *pe, *pelen; -1 said, by who.  *img and *stub are the caller's to
 * free, either way.
 */
static int
release_with_stub(const char *who, const uint8_t *pk, const char *rel,
    const char *sgiven, struct keys_image_hdr *h, uint8_t **img,
    size_t *len, uint8_t **stub, const uint8_t **pe, size_t *pelen)
{
	struct keys_image_hdr	 hs;
	char			 sib[PATH_MAX];
	const char		*why;
	size_t			 stublen;

	*stub = NULL;
	if ((*img = release_read(rel, "release", len)) == NULL)
		return (-1);
	if ((why = provision_image_bad(pk, *img, *len, h,
	    KEYS_HANDOFF_VERSION)) != NULL) {
		warnx("%s: release: %s", who, why);
		return (-1);
	}
	if (sgiven == NULL && release_sibling(rel, APPLIANCE_STUB_SIGNED, sib,
	    sizeof(sib)) == 0)
		sgiven = sib;
	if (sgiven == NULL ||
	    (*stub = release_read(sgiven, "stub", &stublen)) == NULL)
		return (sgiven != NULL && sgiven != sib ? -1 : 0);
	if ((why = upgrade_stub_bad(pk, h, *stub, stublen, &hs)) != NULL) {
		warnx("%s: %s", who, why);
		return (-1);
	}
	*pe = *stub + KEYS_IMAGE_PREFIX_LEN;
	*pelen = (size_t)hs.image_len;
	return (0);
}

/* upgrade_mounted's fn: the ESP's byol found, then recovered. */
static int
recover_on(int espfd, void *arg)
{
	struct recover_disk	*r = arg;
	struct byol_look	 b;

	memset(&b, 0, sizeof(b));
	if (byol_look_on(espfd, &b) != 0)
		return (-1);
	if (!b.byol) {
		warnx("recover: %s: no scrotwmos disk; nothing changed",
		    r->esp);
		return (-1);
	}
	if (byol_root_of(r->esp, b.luks, r->root, sizeof(r->root)) != 0)
		return (-1);
	(void)fflush(stdout);
	return (preboot_tpm_recover(r->efi, r->root, recover_root, r));
}

int
cmd_recover(int argc, char **argv)
{
	struct recover_disk	 r;
	char			 dev[UPGRADE_DEV_MAX];
	const char		*esp = NULL;

	memset(&r, 0, sizeof(r));
	if (argc == 3 && strcmp(argv[1], "--esp") == 0)
		esp = argv[2];
	else if (argc != 1) {
		fprintf(stderr, "usage: swmtool recover [--esp <dev>]\n");
		return (2);
	}
	if (as_root("recover", "it opens disk") != 0)
		return (1);
	/*
	 * On a running byol its root is open as its own mapping, and its
	 * seals are this boot's: there is nothing to recover from.
	 */
	if (byol_here("/")) {
		warnx("recover: runs from install stick; nothing changed");
		return (1);
	}
	/* recover is byol's: byol's ESP the default. */
	if ((r.esp = esp_at("recover", esp, NULL, "ESP", "byol", dev,
	    &r.efi)) == NULL)
		return (1);
	r.target = hook(r.esp, "SWM_TARGET", INSTALL_TARGET,
	    "root mounts at");
	return (upgrade_mounted(r.esp, r.efi, recover_on, &r) == 0 ? 0 : 1);
}

/*
 * swmtool update and update-boot.  A refusal before the first step
 * writes anything exits INSTALL_EXIT_UNWRITTEN: the stick's wizard comes
 * back (media-init); after, 1.
 */
int
cmd_upgrade(int argc, char **argv)
{
	struct upgrade_in	 in;
	struct keys_image_hdr	 h;
	struct dmcrypt		 dc;
	char			 dev[UPGRADE_DEV_MAX];
	char			*user[UPGRADE_SLOTS] = { NULL, NULL };
	char			*pass[UPGRADE_SLOTS] = { NULL, NULL };
	const char		*passfile = NULL, *esp = NULL, *efi;
	const char		*repo = NULL, *ownr = NULL, *mnt = NULL, *rel;
	const char		*kgiven = NULL, *kern = NULL, *sgiven = NULL;
	char			*own = NULL, *ownp = NULL, *asked = NULL, *t;
	char			*kernp = NULL;
	uint8_t			*stub = NULL;
	char			 ktmp[PATH_MAX] = "";
	char			*rk[4] = { NULL, NULL, NULL, NULL };
	size_t			 rklen[4] = { 0, 0, 0, 0 };
	uint8_t			*img = NULL;
	size_t			 ulen[UPGRADE_SLOTS] = { 0, 0 };
	size_t			 plen[UPGRADE_SLOTS] = { 0, 0 };
	size_t			 len;
	int			 i, s, r, rc = INSTALL_EXIT_UNWRITTEN, test;
	/* swmtool update: update-boot's, then update-root's, asked once. */
	int			 roots = strcmp(argv[0], "update") == 0;

	memset(&in, 0, sizeof(in));
	memset(&dc, 0, sizeof(dc));
	dc.img_fd = dc.loop_fd = -1;
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--force") == 0)
			in.downgrade = 1;
		else if (strcmp(argv[i], "--passwords") == 0 && i + 1 < argc) {
			passfile = argv[++i];
			esp_ask = 0;	/* scripted: no ESP asked */
		} else if (strcmp(argv[i], "--esp") == 0 && i + 1 < argc)
			esp = argv[++i];
		else if (roots && strcmp(argv[i], "--repo") == 0 &&
		    i + 1 < argc && answer_valid("repo", argv[i + 1]))
			repo = argv[++i];
		else if (roots && strcmp(argv[i], "--kernels") == 0 &&
		    i + 1 < argc)
			kgiven = argv[++i];
		else if (strcmp(argv[i], "--stub") == 0 && i + 1 < argc)
			sgiven = argv[++i];
		else
			break;
	}
	if (argc - i > 1 || (i < argc && argv[i][0] == '-')) {
		upgrade_usage(roots);
		return (2);
	}
	/*
	 * Never dump core, and never again: a credential is held from the
	 * first prompt to its last wipe, and a signal at a prompt (SIGQUIT)
	 * would dump it.  Unconditional, before anything is read; it makes
	 * our /proc entries root's too.
	 */
	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

	/*
	 * A byol's disk takes byol's update (byol_update); a dom0's goes
	 * on.  The stick's release is the one: no release named.
	 */
	if (roots && i == argc) {
		if (as_root("update", "it mounts ESP") != 0 ||
		    (esp = esp_of("update", esp, dev, &efi)) == NULL)
			return (INSTALL_EXIT_UNWRITTEN);
		if ((s = byol_update(esp, efi, passfile, in.downgrade)) >= 0)
			return (s);
	}

	/* The release, whole and checked, before anything is asked. */
	if ((in.release_pk = appliance_release_key(&test)) == NULL)
		return (INSTALL_EXIT_UNWRITTEN);
	if (i == argc && (own = exe_near(UPGRADE_OWN_RELEASE)) == NULL) {
		warn("exe_near");
		return (INSTALL_EXIT_UNWRITTEN);
	}
	rel = own != NULL ? own : argv[i];
	if (release_with_stub("update-boot", in.release_pk, rel, sgiven, &h,
	    &img, &len, &stub, &in.stub, &in.stublen) != 0)
		goto out;
	in.image = img;
	in.imagelen = len;
	if (stub == NULL)
		warnx("stub: none beside release, loader kept "
		    "(--stub names one)");
	if (as_root("update-boot", "it mounts ESP") != 0 ||
	    (esp = esp_of("update-boot", esp, dev, &efi)) == NULL)
		goto out;
	/*
	 * update opens swmdata on the ESP's disk and closes it: one open
	 * already (an unlock's, rescue's) is refused before anything is
	 * asked.  update-root takes one open.
	 */
	if (roots && swmdata_open(mnt = hook(esp, "SWM_SWMDATA",
	    SESSION_SWMDATA_ROOT, "swmdata mounts at"), unlock_node(esp))) {
		warnx("update: swmdata open already: power off, or "
		    "update-boot, then update-root");
		goto out;
	}
	/* update's roots: the worlds' repo and the repo, before a password. */
	if (roots && (ownr = own_repo(esp, 0, &ownp)) == NULL)
		goto out;
	if (roots && (kern = kernels_src(esp, kgiven, &kernp, ktmp)) == NULL)
		goto out;
	if (roots && repo == NULL && passfile == NULL) {
		if ((asked = repo_ask()) == NULL)
			goto out;
		repo = asked;
	}
	/*
	 * B's username left empty: A alone (the decoy, rescue, or A).
	 * update's: both slots' checked before swmdata opens, a wrong one
	 * asked again (upgrade_creds).  A prompt that gave nothing: nothing
	 * written, INSTALL_EXIT_UNWRITTEN.
	 */
	if (roots) {
		struct creds_ask	ca = { passfile, &in, user, pass, ulen,
		    plen, -1 };

		if (upgrade_mounted(esp, efi, creds_ask_on, &ca) != 0)
			goto out;
	} else if ((in.nslot = creds("--passwords", passfile, 1,
	    UPGRADE_SLOTS, user, ulen, pass, plen)) < 1)
		goto out;
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		in.user[s] = user[s];
		in.pass[s] = pass[s];
	}
	/*
	 * The steps: update's swmdata (UNLOCK_STEPS), each slot's
	 * (upgrade_boot), update's VM kernels and roots (ADD_ROOTS_STEPS).
	 */
	step_begin((size_t)in.nslot + (roots ? UNLOCK_STEPS +
	    ADD_ROOTS_STEPS : 0));
	/*
	 * The roots' credentials, slot A's, kept apart: the boot update
	 * wipes its own at their last use; rk[0..1] open swmdata, rk[2..3]
	 * the roots, each wiped at its own use.
	 */
	for (s = 0; roots && s < 4; s++) {
		if ((t = strdup(s % 2 ? pass[UPGRADE_A] : user[UPGRADE_A])) ==
		    NULL) {
			warn("strdup");
			goto out;
		}
		rk[s] = cred_keep(t, &rklen[s]);
		free(t);
		if (rk[s] == NULL)
			goto out;
	}
	/* swmdata open before anything is written: the roots are in it. */
	if (roots && update_roots(esp, efi, ownr, kern, repo, rk[0], rk[1],
	    &dc) != 0)
		goto out;
	/* swmdata open: a change of worlds cut off taken back first. */
	in.store = store_if_open(esp);
	if (provision_now(&in.stamp) != 0)
		goto out;
	if ((r = upgrade_mounted(esp, efi, boot_on, &in)) != 0) {
		rc = run_exit(r);
		goto out;
	}
	rc = 1;		/* boot image written: a failure now is one */
	/* Then the world's roots, opened by slot A's credentials. */
	if (roots && update_roots(esp, efi, ownr, kern, repo, rk[2], rk[3],
	    NULL) !=
	    0)
		goto out;
	rc = 0;
out:
	step_end();
	if (swmdata_shut(mnt, &dc) != 0)
		rc = 1;
	/* An A/B world's update leaves rescue's and the decoy's roots. */
	if (rc == 0 && roots && in.nslot == UPGRADE_SLOTS)
		printf("NOTE: rescue and decoy not updated\n"
		    "NOTE: update each: swmtool update, its username as "
		    "slot A, slot B empty\n");
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(user[s], ulen[s]);
		cred_free(pass[s], plen[s]);
	}
	for (s = 0; s < 4; s++)
		cred_free(rk[s], rklen[s]);
	free(img);
	free(stub);
	free(own);
	free(ownp);
	free(kernp);
	if (ktmp[0] != '\0')
		(void)fill_dir_gone(ktmp);
	free(asked);
	return (rc);
}

/* A new password the stub cannot type (provision_pass_ok): 1, said. */
static int
newpass_bad(const char *pass)
{
	if (provision_pass_ok(pass))
		return (0);
	warnx("passwd: new password must be %d-%d printable ASCII chars",
	    INSTALL_PASSPHRASE_MIN, KEYS_WORLD_PASS_MAX);
	return (1);
}

/*
 * The world's places under its new password, in rescue (D19 overturned,
 * and the header's lag closed): each session's record in the store's
 * tt/ that opens under master (another world's opens not), and the
 * share's, given new keys (keys_place_rotate), a new header under pass
 * keeping the home key and label of the one it holds (the record keeps
 * neither; that header opens under the record's master),
 * and the screen hash of pass, pending (tm_rec_rotate).  The place's next
 * job pins the copies before and writes the headers, whatever its kind;
 * the lock screen's re-wrap finds the hash its own and does nothing.
 * The store's times one after.  0, or -1 said (the places left as they
 * were wait for the lock screen's re-wrap).
 */
static int
passwd_places(const char *store, const uint8_t *master, const char *pass)
{
	struct keys_place_rec	 r;
	struct keys_place	 np;
	struct dirent		*de;
	uint8_t			 hdr[KEYS_PLACE_HDR_LEN];
	uint8_t			 m[KEYS_MASTER_LEN];
	DIR			*d = NULL;
	int			 sfd, tfd = -1, dfd, n = 0, rc = 0;

	if ((sfd = open(store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if ((tfd = openat_beneath(sfd, POINTS_STORE_DIR, O_RDONLY |
	    O_DIRECTORY, 0, 0)) < 0 || (d = fdopendir(tfd)) == NULL) {
		if (tfd >= 0)
			(void)close(tfd);
		(void)close(sfd);
		return (errno == ENOENT ? 0 : -1);
	}
	while ((de = readdir(d)) != NULL) {
		if (strlen(de->d_name) != KEYS_TT_DIR_LEN ||
		    strspn(de->d_name, "0123456789abcdef") != KEYS_TT_DIR_LEN ||
		    keys_tt_master(master, de->d_name, m) != 0 ||
		    (dfd = openat_beneath(dirfd(d), de->d_name, O_RDONLY |
		    O_DIRECTORY, 0, 0)) < 0)
			continue;
		/* Another world's, none, or no place: not this one's to do. */
		if (place_rec_load(dfd, PLACE_REC, m, &r) == 0 &&
		    r.kind != KEYS_PLACE_NONE) {
			if (keys_place_open(r.hdr, sizeof(r.hdr), NULL,
			    r.place.master, &np) != 0 ||
			    keys_place_rotate(&np) != 0 ||
			    keys_place_header(&np, pass, hdr, sizeof(hdr)) !=
			    sizeof(hdr) || keys_screen_hash(master, pass,
			    r.screen) != 0)
				rc = -1;
			else {
				tm_rec_rotate(&r, &np, hdr);
				if (place_rec_store(dfd, PLACE_REC, m, &r) != 0)
					rc = -1;
				else
					n++;
			}
		}
		explicit_bzero(&r, sizeof(r));
		explicit_bzero(&np, sizeof(np));
		(void)close(dfd);
	}
	explicit_bzero(m, sizeof(m));
	explicit_bzero(hdr, sizeof(hdr));
	(void)closedir(d);
	if (session_store_stamp(sfd) != 0)
		rc = -1;
	(void)close(sfd);
	if (rc != 0)
		warnx("passwd: place's record is not written: header "
		    "goes to new password at world's next unlock");
	else if (n > 0)
		printf("passwd: %d place%s to new password at %s next "
		    "copy\n", n, n == 1 ? "" : "s", n == 1 ? "" : "their");
	return (rc);
}

int
upgrade_passwd(int espfd, const struct upgrade_passwd_in *in)
{
	struct keys_wrap	 kw;
	struct prov_sig		 sig;
	struct timespec		 ts[2];
	uint8_t			*master = NULL;
	uint8_t			 out[KEYS_WRAP_WIRE_LEN];
	size_t			 olen;
	int			 slot, renamed = 0, wrote = 0, rc = -1, r;

	memset(&kw, 0, sizeof(kw));
	if (newpass_bad(in->newpass) || stamp_bad(&in->stamp) ||
	    update_lock(espfd) != 0 || provision_hold(&sig) != 0)
		goto early;
	if ((r = wrap_reclaim(espfd, in->store, "passwd")) < 0)
		goto out;
	wrote = r == 1;
	if ((master = provision_pages(KEYS_MASTER_LEN, "world's master"))
	    == NULL || provision_wrap_read(espfd, "passwd", &kw) != 0)
		goto out;
	slot = keys_unwrap(&kw, in->user, in->oldpass, master);
	explicit_bzero(in->oldpass, strlen(in->oldpass));
	if (slot < 0) {
		warnx("passwd: no world opens with that username and "
		    "password");
		goto out;
	}
	/* The master kept, and every key under it: only the wrap is new. */
	if (keys_rewrap(&kw, (unsigned int)slot, master, in->user,
	    in->newpass, kw.slot[slot].rounds) != 0) {
		warnx("passwd: slot does not wrap again");
		goto out;
	}
	if ((olen = keys_serialize(&kw, out, sizeof(out))) == 0) {
		warnx("passwd: %s does not serialize", PROVISION_WRAP_NAME);
		goto out;
	}
	ts[0] = ts[1] = in->stamp;
	wrote = 1;
	if (provision_replace_at(espfd, PROVISION_WRAP_NAME, out, olen,
	    &renamed) != 0) {
		/* Past the rename the new wrap may be on the disk, or not. */
		if (renamed)
			warnx("passwd: %s may hold new wrap: try new "
			    "password, then password now",
			    PROVISION_WRAP_NAME);
		else
			warnx("passwd: %s is not written; old password "
			    "still opens it", PROVISION_WRAP_NAME);
		goto out;
	}
	rc = 0;
	/* The wrap is the new password's: the world's places follow it. */
	if (in->store != NULL)
		(void)passwd_places(in->store, master, in->newpass);
out:
	/* Every ESP file one time again, whether it was written or not. */
	if (wrote && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("passwd: ESP's times or twin: not done");
		rc = -1;
	}
	explicit_bzero(out, sizeof(out));
	explicit_bzero(&kw, sizeof(kw));
	provision_pages_free(master, KEYS_MASTER_LEN);
	provision_release(&sig);
early:
	update_unlock(espfd);
	explicit_bzero(in->oldpass, strlen(in->oldpass));
	explicit_bzero(in->newpass, strlen(in->newpass));
	return (rc);
}

static void
passwd_usage(void)
{
	fprintf(stderr, "usage: swmtool passwd [--passwords <file>] "
	    "[--esp <dev>]\n");
}

/*
 * The username, its password now and its new one: from file (two lines,
 * "username password", the one now then the new, one username), or asked
 * on the terminal, the new one twice.  Into user, old and new,
 * cred_keep's, their lengths in len[].  A new password the stub cannot
 * type is refused here, before the ESP is mounted; one under
 * INSTALL_PASSPHRASE_ADVISE is taken and said to be a bad idea.  No
 * message names the username.  0, or -1.
 */
static int
passwd_creds(const char *file, char **user, char **old, char **new,
    size_t len[3])
{
	char	*buf, *cur, *u, *p, *u2, *again;
	int	 same, got;

	if (file != NULL) {
		if ((buf = appliance_passfile("--passwords", file)) == NULL)
			return (-1);
		cur = buf;
		got = -1;
		if (appliance_passline(&cur, &u, &p) <= 0 ||
		    (*user = cred_keep(u, &len[0])) == NULL ||
		    (*old = cred_keep(p, &len[1])) == NULL)
			warnx("--passwords: line 1: not \"username password\"");
		else if (appliance_passline(&cur, &u2, &p) <= 0 ||
		    strcmp(u2, *user) != 0)
			warnx("--passwords: line 2: not same username and "
			    "new password");
		else if ((*new = cred_keep(p, &len[2])) == NULL)
			;
		else if (appliance_passline(&cur, &u, &p) != 0)
			warnx("--passwords: more than two lines");
		else
			got = 0;
		appliance_passfile_free(buf);
		if (got != 0)
			return (-1);
	} else {
		if (!isatty(STDIN_FILENO)) {
			warnx("no --passwords file, and no terminal to ask on");
			return (-1);
		}
		if ((*user = ask_keep(ask_secret, "Username",
		    &len[0])) == NULL ||
		    (*old = ask_keep(ask_secret, "Password now",
		    &len[1])) == NULL ||
		    (*new = ask_keep(ask_secret, "New password",
		    &len[2])) == NULL ||
		    (again = ask_secret("Again")) == NULL)
			return (-1);
		same = strcmp(again, *new) == 0;
		explicit_bzero(again, strlen(again));
		free(again);
		if (!same) {
			fprintf(stderr, "PASSWORDS DIFFER\n");
			return (-1);
		}
	}
	if (newpass_bad(*new))
		return (-1);
	provision_pass_weak(*new);
	return (0);
}

static int
passwd_on(int espfd, void *arg)
{
	return (upgrade_passwd(espfd, arg));
}

int
cmd_passwd(int argc, char **argv)
{
	struct upgrade_passwd_in in;
	char			 dev[UPGRADE_DEV_MAX];
	char			*user = NULL, *old = NULL, *new = NULL;
	const char		*passfile = NULL, *esp = NULL, *efi;
	size_t			 len[3] = { 0, 0, 0 };
	int			 i, rc = 1;

	memset(&in, 0, sizeof(in));
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--passwords") == 0 && i + 1 < argc)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--esp") == 0 && i + 1 < argc)
			esp = argv[++i];
		else {
			passwd_usage();
			return (2);
		}
	}
	if (as_root("passwd", "it mounts ESP") != 0)
		return (1);
	if ((esp = esp_of("passwd", esp, dev, &efi)) == NULL)
		goto out;
	if (passwd_creds(passfile, &user, &old, &new, len) != 0)
		goto out;
	in.user = user;
	in.oldpass = old;
	in.newpass = new;
	/* swmdata open (swmtool unlock): its places take the new password. */
	if ((in.store = store_if_open(esp)) == NULL)
		printf("passwd: swmdata is not open: world's places take "
		    "new password at next unlock\n");
	if (provision_now(&in.stamp) != 0 ||
	    upgrade_mounted(esp, efi, passwd_on, &in) != 0)
		goto out;
	printf("passwd: new password opens world; old one no "
	    "longer does\n");
	rc = 0;
out:
	cred_free(user, len[0]);
	cred_free(old, len[1]);
	cred_free(new, len[2]);
	return (rc);
}

/*
 * swmtool firmware: the machine's firmware picked again, in rescue
 * (firmware.h: this machine's devices, by the device table), and one
 * world's configs pointed at it.  scan prints the pick and writes
 * nothing; refresh seals it as a blob of its own, named by its digest
 * (keys_firmware_master), beside any other, and reseals the opening
 * world's configs with that digest, each other field byte for byte.  A
 * world not opened keeps the blob its configs name: run refresh with its
 * credentials too.  A blob no config names any more is left: no world
 * can tell which the others name.
 */
struct fw_in {
	const char	*user[UPGRADE_SLOTS];
	char		*pass[UPGRADE_SLOTS];	/* wiped at their last use */
	int		 nslot;			/* the world's: 1 or 2 */
	const char	*esp, *repo;		/* the pick's, fetched */
	uint8_t		*fw;			/* the pick's plaintext */
	size_t		 fwlen;
	struct timespec	 stamp;
};

static int	firmware_pick(const char *, const char *, uint8_t **, size_t *);
static int	firmware_said(const uint8_t *, size_t, int);

/* The firmware's own blob under disk: 1 there with its digest dg, 0 not. */
static int
fw_blob_there(int espfd, const uint8_t *disk, const uint8_t *dg,
    uint8_t fwm[KEYS_MASTER_LEN])
{
	struct upgrade_blob	b;
	uint8_t			got[KEYS_CONFIG_FW_LEN];
	int			there;

	memset(&b, 0, sizeof(b));
	keys_firmware_master(disk, dg, fwm);
	if (keys_blob_name(fwm, KEYS_BLOB_FIRMWARE, NULL, b.name) != 0 ||
	    faccessat(espfd, b.name, F_OK, AT_SYMLINK_NOFOLLOW) != 0)
		return (0);
	there = blob_open(espfd, fwm, KEYS_BLOB_FIRMWARE, NULL, UPGRADE_SLOTS,
	    KEYS_FIRMWARE_MAX + KEYS_BLOB_OVERHEAD, &b) == 0;
	if (there) {
		keys_firmware_digest(b.pt, b.ptlen, got);
		there = memcmp(got, dg, sizeof(got)) == 0;
	}
	blob_free(&b);
	return (there);
}

/*
 * The ESP's room for what the refresh writes, each file beside its old
 * one and rounded up to a cluster: the blob when blob, and the configs.
 * 0, or -1 said.
 */
static int
fw_room(int espfd, const struct fw_in *in, int blob)
{
	struct statvfs		ev;
	unsigned long long	need, room;

	if (fstatvfs(espfd, &ev) != 0) {
		warn("firmware: statvfs");
		return (-1);
	}
	need = (unsigned long long)in->nslot * (KEYS_CONFIG_MAX +
	    KEYS_BLOB_OVERHEAD + ev.f_bsize);
	if (blob)
		need += in->fwlen + KEYS_BLOB_OVERHEAD + ev.f_bsize;
	room = (unsigned long long)ev.f_bavail * ev.f_frsize;
	if (room < need) {
		warnx("firmware: ESP has %llu KiB free, firmware needs "
		    "%llu", room >> 10, need >> 10);
		return (-1);
	}
	return (0);
}

/*
 * Each slot's config c[s] whose firmware digest is not dg, sealed again
 * with dg and every other field byte for byte: B's first, A's last.
 * *wrote set when one is.  0, or -1 said.
 */
static int
fw_reseal(int espfd, const struct fw_in *in, struct upgrade_keys *k,
    const struct keys_config c[UPGRADE_SLOTS],
    const uint8_t dg[KEYS_CONFIG_FW_LEN], int *wrote)
{
	struct keys_config	nc;
	size_t			n;
	int			s;

	for (s = in->nslot - 1; s >= 0; s--) {
		if (c[s].len[KEYS_CONFIG_FW] == KEYS_CONFIG_FW_LEN &&
		    memcmp(c[s].f[KEYS_CONFIG_FW], dg, KEYS_CONFIG_FW_LEN) == 0)
			continue;
		nc = c[s];
		nc.f[KEYS_CONFIG_FW] = dg;
		nc.len[KEYS_CONFIG_FW] = KEYS_CONFIG_FW_LEN;
		*wrote = 1;
		if ((n = keys_config_build(&nc, k->cfg[s], sizeof(k->cfg[s]))) ==
		    0 || blob_write(espfd, k->master[UPGRADE_A],
		    KEYS_BLOB_CONFIG, in->user[s], k->cfg[s], n) != 0) {
			warnx("firmware: slot %s's config is not written",
			    slot_name[s]);
			return (-1);
		}
	}
	return (0);
}

/*
 * The world in opens first: its credentials, its configs and its disk
 * key, so a wrong password is said before the fetch, not after it.  Then
 * the pick is fetched (a Ctrl-C there leaves nothing: the ESP is mounted
 * in a namespace of our own and nothing is written yet), and only then
 * are the signals held for the writes: the firmware's blob (unless there
 * already, a run cut short), then its configs (fw_reseal).  Every ESP
 * file one time again on any run that gets to the writes and ends well,
 * as on any that wrote: a run cut short after its last write leaves them
 * so.  0, or -1 said.
 */
static int
firmware_refresh(int espfd, struct fw_in *in, struct upgrade_keys *k)
{
	struct upgrade_blob	 cfg[UPGRADE_SLOTS], disk;
	struct keys_config	 c[UPGRADE_SLOTS];
	struct prov_sig		 sig;
	struct timespec		 ts[2];
	uint8_t			 dg[KEYS_CONFIG_FW_LEN], fwm[KEYS_MASTER_LEN];
	int			 s, there, rc = -1, wrote = 0, held = 0;

	memset(cfg, 0, sizeof(cfg));
	memset(&disk, 0, sizeof(disk));
	memset(fwm, 0, sizeof(fwm));
	if (world_open(espfd, in->user, in->pass, in->nslot, k) != 0 ||
	    configs_open(espfd, k->master[UPGRADE_A], in->user, in->nslot,
	    cfg, c) != 0)
		goto early;
	if (disk_open(espfd, k->master[UPGRADE_A], "firmware", &disk) != 0)
		goto early;
	phase("swmtool: fetching the firmware for this machine");
	if (firmware_pick(in->esp, in->repo, &in->fw, &in->fwlen) != 0 ||
	    (s = firmware_said(in->fw, in->fwlen, 1)) < 0)
		goto early;
	if (s == 0) {
		rc = 0;
		goto early;
	}
	if (provision_hold(&sig) != 0)
		goto early;
	held = 1;
	keys_firmware_digest(in->fw, in->fwlen, dg);
	there = fw_blob_there(espfd, disk.pt, dg, fwm);
	if (fw_room(espfd, in, !there) != 0)
		goto out;
	if (!there) {
		wrote = 1;
		if (blob_write(espfd, fwm, KEYS_BLOB_FIRMWARE, NULL, in->fw,
		    in->fwlen) != 0)
			goto out;
	}
	if (fw_reseal(espfd, in, k, c, dg, &wrote) != 0)
		goto out;
	printf("firmware: %s\n", wrote ? "world takes new firmware "
	    "from next boot" : "world takes it already: nothing "
	    "written");
	rc = 0;
out:
	ts[0] = ts[1] = in->stamp;
	if ((wrote || rc == 0) && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("firmware: ESP's times or twin: not done");
		rc = -1;
	}
early:
	if (held)
		provision_release(&sig);
	explicit_bzero(fwm, sizeof(fwm));
	blob_free(&disk);
	for (s = 0; s < UPGRADE_SLOTS; s++)
		blob_free(&cfg[s]);
	return (rc);
}

/* firmware_refresh, on the ESP upgrade_mounted opened, locked. */
static int
firmware_on(int espfd, void *arg)
{
	struct fw_in		*in = arg;
	struct upgrade_keys	*k;
	int			 rc = -1;

	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0)
		return (-1);
	if ((k = provision_pages(sizeof(*k), "world's keys")) != NULL) {
		rc = firmware_refresh(espfd, in, k);
		provision_pages_free(k, sizeof(*k));
	}
	update_unlock(espfd);
	return (rc);
}

static const struct usage_line	firmware_use[] = {
	{ "scan", "scan [--repo url]" },
	{ "refresh", "refresh [--repo url] [--passwords file] [--esp dev]" },
};

/* sub's usage line, or every sub's (usage_of). */
static void
firmware_usage(const char *sub)
{
	usage_of("firmware", sub, firmware_use, sizeof(firmware_use) /
	    sizeof(firmware_use[0]));
}

/*
 * The pick: this machine's, fetched from repo, or on a loop ESP a test's
 * plaintext (SWM_FIRMWARE, as install takes it: a qemu guest's devices
 * want none).  NULL with *len 0: none.  -1 on no memory or a test file
 * that does not read.
 */
static int
firmware_pick(const char *esp, const char *repo, uint8_t **fw, size_t *len)
{
	const char	*plain = NULL;

	if (esp != NULL)
		plain = hook(esp, "SWM_FIRMWARE", NULL, "firmware is");
	if (plain == NULL)
		return (firmware_collect(repo, fw, len));
	if ((*fw = provision_read(AT_FDCWD, plain, "test's firmware",
	    KEYS_FIRMWARE_MAGIC_LEN, KEYS_FIRMWARE_MAX, len)) == NULL)
		return (-1);
	return (0);
}

/*
 * The pick said: none, one that does not check, or its size.  1 when a
 * refresh goes on with it; 0 done (a scan, or none); -1 refused.
 */
static int
firmware_said(const uint8_t *fw, size_t fwlen, int refresh)
{
	if (fw == NULL) {
		printf("firmware: none for this machine%s\n", refresh ?
		    ": nothing written" : "");
		return (0);
	}
	if (keys_firmware_cpio(fw, fwlen, NULL, 0) == 0) {
		warnx("firmware: pick does not check: nothing written");
		return (-1);
	}
	printf("firmware: %zu bytes picked\n", fwlen);
	return (refresh);
}

/* swmtool firmware's words.  0, or -1 with the usage said. */
struct fw_args {
	const char	*repo, *passfile, *esp;
	int		 refresh;
};

static int
firmware_args(int argc, char **argv, struct fw_args *a)
{
	int	i;

	a->repo = INSTALL_REPO_DEFAULT;
	a->passfile = a->esp = NULL;
	if (argc < 2 || (strcmp(argv[1], "scan") != 0 &&
	    strcmp(argv[1], "refresh") != 0))
		goto usage;
	a->refresh = strcmp(argv[1], "refresh") == 0;
	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc)
			a->repo = argv[++i];
		else if (a->refresh && strcmp(argv[i], "--passwords") == 0 &&
		    i + 1 < argc)
			a->passfile = argv[++i], esp_ask = 0;
		else if (a->refresh && strcmp(argv[i], "--esp") == 0 &&
		    i + 1 < argc)
			a->esp = argv[++i];
		else
			goto usage;
	}
	return (0);
usage:
	firmware_usage(argc >= 2 ? argv[1] : NULL);
	return (-1);
}

int
cmd_firmware(int argc, char **argv)
{
	struct fw_in	 in;
	struct fw_args	 a;
	char		 dev[UPGRADE_DEV_MAX];
	char		*user[UPGRADE_SLOTS] = { NULL, NULL };
	char		*pass[UPGRADE_SLOTS] = { NULL, NULL };
	const char	*esp, *efi;
	uint8_t		*fw = NULL;
	size_t		 fwlen = 0, ulen[UPGRADE_SLOTS] = { 0, 0 };
	size_t		 plen[UPGRADE_SLOTS] = { 0, 0 };
	int		 s, refresh, rc = 1;

	memset(&in, 0, sizeof(in));
	if (firmware_args(argc, argv, &a) != 0)
		return (2);
	refresh = a.refresh;
	esp = a.esp;
	if (as_root("firmware", refresh ? "it fetches into own root "
	    "and mounts ESP" : "it fetches into own root") != 0)
		return (1);
	if (!refresh) {
		if (firmware_pick(NULL, a.repo, &fw, &fwlen) != 0)
			goto out;
		rc = -firmware_said(fw, fwlen, 0);
		goto out;
	}
	if ((esp = esp_of("firmware", esp, dev, &efi)) == NULL)
		goto out;
	/* One credential for a one-slot world (the decoy, rescue). */
	if ((in.nslot = creds("--passwords", a.passfile, 1, UPGRADE_SLOTS,
	    user, ulen, pass, plen)) < 1)
		goto out;
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		in.user[s] = user[s];
		in.pass[s] = pass[s];
	}
	/* Fetched once the world opens (firmware_refresh), not before. */
	in.esp = esp;
	in.repo = a.repo;
	if (provision_now(&in.stamp) != 0 ||
	    upgrade_mounted(esp, efi, firmware_on, &in) != 0)
		goto out;
	rc = 0;
out:
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(user[s], ulen[s]);
		cred_free(pass[s], plen[s]);
	}
	free(in.fw);
	free(fw);
	return (rc);
}

/*
 * swmtool totp: dom0's TOTP codes (keys.h, "The TOTP codes"), from the
 * install stick, one world's credentials, any world's: the disk key that
 * writes the mark is the box's.  on: two new secrets, each shown for a
 * phone and its code typed back, sealed to the loader, which must be the
 * release's stub, then marked on; off: marked off, then the seal out.
 */
#define TOTP_ON		0
#define TOTP_OFF	1
struct totp_in {
	const char	*store;			/* swmdata's, or NULL */
	const char	*user[UPGRADE_SLOTS];
	char		*pass[UPGRADE_SLOTS];	/* wiped at their last use */
	int		 nslot;
	int		 what;
	const uint8_t	*stub;			/* the release's, its PE */
	size_t		 stublen;
	struct timespec	 stamp;
};

static int
totp_run(int espfd, struct totp_in *in, struct upgrade_keys *k)
{
	struct upgrade_blob	 disk;
	struct timespec		 ts[2];
	int			 on, wrote = 0, rc = -1;

	memset(&disk, 0, sizeof(disk));
	if ((wrote = wrap_reclaim(espfd, in->store, "totp")) < 0) {
		wrote = 0;
		goto out;
	}
	if (world_open(espfd, in->user, in->pass, in->nslot, k) != 0 ||
	    (on = totp_state(espfd, k->master[UPGRADE_A], &disk)) == -2)
		goto out;
	if (in->what == TOTP_ON && on == 1)
		warnx("totp: on already; nothing changed");
	else if (in->what == TOTP_ON && stub_current(espfd, in->stub,
	    in->stublen) != 1)
		warnx("totp: loader not this release's stub: update-boot "
		    "first; nothing changed");
	else if (in->what == TOTP_OFF && on == 0 && totp_seal(espfd,
	    NULL) == 0)
		warnx("totp: off already");
	else {
		wrote = 1;
		if (in->what == TOTP_ON ? totp_make(espfd, &disk, in->stub,
		    in->stublen) == 0 : totp_drop(espfd, &disk) == 0)
			rc = 0;
	}
	if (rc == 0)
		printf("totp: %s\n", in->what == TOTP_ON ? "on" : "off");
out:
	ts[0] = ts[1] = in->stamp;
	if (wrote && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("totp: ESP's times or twin: not done");
		rc = -1;
	}
	blob_free(&disk);
	return (rc);
}

/* totp_run, on the ESP upgrade_mounted opened, locked. */
static int
totp_on(int espfd, void *arg)
{
	struct totp_in		*in = arg;
	struct upgrade_keys	*k;
	int			 rc = -1;

	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0)
		return (-1);
	if ((k = provision_pages(sizeof(*k), "world's keys")) != NULL) {
		rc = totp_run(espfd, in, k);
		provision_pages_free(k, sizeof(*k));
	}
	update_unlock(espfd);
	return (rc);
}

/* totp's usage, one line: byol's (its --esp alone), or any box's. */
static void
totp_usage(int byol)
{
	if (byol)
		fprintf(stderr, "usage: swmtool totp on | off [--esp dir]\n");
	else
		fprintf(stderr, "usage: swmtool totp on | off "
		    "[--passwords file] [--esp dev | dir] [--stub path|url] "
		    "[release]\n");
}

/*
 * Whose codes: byol's when its ESP is mounted at esp, a directory, or
 * at PREBOOT_ESP with no --esp; dom0's for a device, or with no byol ESP
 * mounted (the stick).  1 byol, 0 dom0, or -1 said.
 */
static int
totp_byol(const char *esp)
{
	const char	*dir = esp != NULL ? esp : PREBOOT_ESP;
	int		 fd, k;

	if (esp != NULL && strchr(esp, '/') == NULL)
		return (0);
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		if ((esp == NULL && errno == ENOENT) || errno == ENOTDIR)
			return (0);
		warn("totp: %s", dir);
		return (-1);
	}
	k = esp_install(fd);
	(void)close(fd);
	if (esp == NULL || k == ESP_BYOL)
		return (k == ESP_BYOL);
	warnx("totp: %s: no byol keys.wrap", esp);
	return (-1);
}

/*
 * swmtool totp's work, its arguments read (cmd_totp) or install's
 * (totp_offer): what, on the ESP esp (NULL: found), sealed to the
 * release rel's stub (NULL: this swmtool's release; sgiven, or the stub
 * beside it).  The credential from passfile, or asked.  0, or 1 said.
 */
static int
totp_with(int what, const char *esp, const char *rel, const char *sgiven,
    const char *passfile)
{
	struct totp_in		 in;
	struct keys_image_hdr	 h;
	char			 dev[UPGRADE_DEV_MAX];
	char			*user[UPGRADE_SLOTS] = { NULL, NULL };
	char			*pass[UPGRADE_SLOTS] = { NULL, NULL };
	const char		*efi;
	const uint8_t		*pk;
	char			*own = NULL;
	uint8_t			*img = NULL, *stub = NULL;
	size_t			 len, ulen[UPGRADE_SLOTS] = { 0, 0 };
	size_t			 plen[UPGRADE_SLOTS] = { 0, 0 };
	int			 s, rc = 1, test;

	memset(&in, 0, sizeof(in));
	in.what = what;
	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	/* The loader the seal is made to: the release's stub. */
	if (what != TOTP_OFF) {
		if ((pk = appliance_release_key(&test)) == NULL)
			return (1);
		if (rel == NULL && (own = exe_near(UPGRADE_OWN_RELEASE)) ==
		    NULL) {
			warn("exe_near");
			return (1);
		}
		if (own != NULL)
			rel = own;
		if (release_with_stub("totp", pk, rel, sgiven, &h, &img, &len,
		    &stub, &in.stub, &in.stublen) != 0)
			goto out;
		if (stub == NULL) {
			warnx("totp: no stub beside release (--stub names "
			    "one); nothing changed");
			goto out;
		}
	}
	if ((esp = esp_of("totp", esp, dev, &efi)) == NULL)
		goto out;
	if (strcmp(esp_kind(esp, NULL), "byol") == 0) {
		warnx("totp: %s: byol disk; on byol: swmtool totp", esp);
		goto out;
	}
	/* One credential: any world's, the decoy's and rescue's too. */
	if ((in.nslot = creds("--passwords", passfile, 1, 1, user, ulen, pass,
	    plen)) < 1)
		goto out;
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		in.user[s] = user[s];
		in.pass[s] = pass[s];
	}
	/*
	 * keys.wrap is written: swmdata open, so a change of worlds cut off
	 * is taken back first (wrap_reclaim), as every rescue command that
	 * writes the store asks.
	 */
	if ((in.store = store_on(esp)) == NULL) {
		warnx("totp: nothing changed");
		goto out;
	}
	if (provision_now(&in.stamp) != 0 ||
	    upgrade_mounted(esp, efi, totp_on, &in) != 0)
		goto out;
	rc = 0;
out:
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(user[s], ulen[s]);
		cred_free(pass[s], plen[s]);
	}
	free(img);
	free(stub);
	free(own);
	return (rc);
}

int
cmd_totp(int argc, char **argv)
{
	const char	*passfile = NULL, *esp = NULL, *sgiven = NULL;
	int		 i, what, byol;

	if (argc < 2 || (strcmp(argv[1], "on") != 0 &&
	    strcmp(argv[1], "off") != 0)) {
		totp_usage(0);
		return (2);
	}
	what = strcmp(argv[1], "on") == 0 ? TOTP_ON : TOTP_OFF;
	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--passwords") == 0 && i + 1 < argc)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--esp") == 0 && i + 1 < argc)
			esp = argv[++i];
		else if (strcmp(argv[i], "--stub") == 0 && i + 1 < argc)
			sgiven = argv[++i];
		else
			break;
	}
	if (argc - i > 1 || (i < argc && argv[i][0] == '-')) {
		totp_usage(0);
		return (2);
	}
	if (as_root("totp", "TPM, ESP, keys.wrap") != 0 ||
	    (byol = totp_byol(esp)) == -1)
		return (1);
	if (!byol)
		return (totp_with(what, esp, i < argc ? argv[i] : NULL, sgiven,
		    passfile));
	/* byol's codes are its TPM's and its root's: no release, no stub. */
	if (passfile != NULL || sgiven != NULL || i < argc) {
		totp_usage(1);
		return (2);
	}
	return (preboot_tpm_totp(esp != NULL ? esp : PREBOOT_ESP,
	    what == TOTP_ON) == 0 ? 0 : 1);
}

/*
 * A vfat partition dev mounted read-only at a new temporary directory
 * mnt, its root open: the fd, or -1 (mnt removed again), said.
 */
static int
esp_ro(const char *dev, char *mnt)
{
	int	fd;

	if (mkdtemp(mnt) == NULL) {
		warn("mkdtemp %s", mnt);
		return (-1);
	}
	if (mount(dev, mnt, "vfat", MS_RDONLY | MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL) != 0) {
		(void)rmdir(mnt);
		return (-1);
	}
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", mnt);
		(void)umount2(mnt, UMOUNT_NOFOLLOW);
		(void)rmdir(mnt);
	}
	return (fd);
}

static void
esp_ro_done(int fd, const char *mnt)
{
	(void)close(fd);
	(void)umount2(mnt, UMOUNT_NOFOLLOW);
	(void)rmdir(mnt);
}

/*
 * esp restore's partitions: the twin by its label and the ESP beside it
 * by its GPT name (a dead ESP has no label); or given, the ESP as esp_of
 * names it, only when its GPT name is the ESP's (never swmdata's), and
 * the twin beside it.  0, or -1 said.
 */
static int
esp_restore_find(const char *given, char esp[UPGRADE_DEV_MAX],
    char twin[UPGRADE_DEV_MAX])
{
	struct stat	 sb, eb;
	const char	*e, *efi;

	if (given != NULL) {
		if ((e = esp_of("esp restore", given, esp, &efi)) == NULL)
			return (-1);
		if (e != esp)
			(void)strlcpy(esp, e, UPGRADE_DEV_MAX);
		if (stat(esp, &eb) != 0 || !S_ISBLK(eb.st_mode) ||
		    disk_part_beside(eb.st_rdev, INSTALL_PART_ESP, twin,
		    UPGRADE_DEV_MAX) != 0 || stat(twin, &sb) != 0 ||
		    sb.st_rdev != eb.st_rdev ||
		    disk_part_beside(eb.st_rdev, INSTALL_PART_TWIN, twin,
		    UPGRADE_DEV_MAX) != 0) {
			warnx("esp restore: %s is not appliance's ESP with "
			    "twin beside it: refused, nothing written",
			    esp);
			return (-1);
		}
		return (0);
	}
	if (dom0_label_dev("esp restore", INSTALL_LABEL_TWIN, DOM0_LABEL_VFAT,
	    NULL, 0, twin, UPGRADE_DEV_MAX) != 0 || stat(twin, &sb) != 0 ||
	    disk_part_beside(sb.st_rdev, INSTALL_PART_ESP, esp,
	    UPGRADE_DEV_MAX) != 0) {
		warnx("esp restore: no ESP's twin, or no ESP beside it: give "
		    "--esp");
		return (-1);
	}
	return (0);
}

/*
 * The twin open as tfd whole: keys.wrap parses and every file reads and
 * is of its time, *t; and no whole ESP newer than it (a rollback: what a
 * change after took away, a removed password, back).  An ESP that does
 * not mount, or is not whole (a dead FAT, a restore cut off), is what
 * this replaces.  0, or -1 said with what to do.
 */
static int
esp_restore_check(int tfd, const char *esp, struct timespec *t)
{
	struct keys_wrap	kw;
	struct stat		sb, eb;
	struct tm		tm;
	char			mnt[] = PROVISION_MNT_TEMPLATE;
	char			when[32], ewhen[32];
	int			efd, rc;

	rc = provision_wrap_read(tfd, "esp restore: twin", &kw);
	explicit_bzero(&kw, sizeof(kw));
	if (rc != 0 || fstatat(tfd, PROVISION_WRAP_NAME, &sb, 0) != 0 ||
	    provision_tree_times(tfd, sb.st_mtime) != 0) {
		warnx("esp restore: twin is not whole (copy cut off, or "
		    "a damaged twin): refused, nothing written; the world comes "
		    "back on new install from place (swmtool place "
		    "world)");
		return (-1);
	}
	*t = sb.st_mtim;
	(void)strftime(when, sizeof(when), "%Y-%m-%d %H:%M UTC",
	    gmtime_r(&sb.st_mtime, &tm));
	if ((efd = esp_ro(esp, mnt)) < 0)
		return (0);
	rc = fstatat(efd, PROVISION_WRAP_NAME, &eb, 0) == 0 &&
	    eb.st_mtime > sb.st_mtime &&
	    provision_tree_times(efd, eb.st_mtime) == 0 ? -1 : 0;
	esp_ro_done(efd, mnt);
	if (rc != 0) {
		(void)strftime(ewhen, sizeof(ewhen), "%Y-%m-%d %H:%M UTC",
		    gmtime_r(&eb.st_mtime, &tm));
		warnx("esp restore: ESP is whole and newer (%s) than "
		    "twin (%s): refused, nothing written; if it does not boot, "
		    "swmtool update-boot writes stub again", ewhen, when);
	}
	return (rc);
}

/*
 * swmtool esp restore [--esp PART] (doc/design-points-later.md, F): the
 * ESP made again from its twin, in rescue from the stick, with no
 * password (esp_restore_find, esp_restore_check): its file system made
 * again and the twin copied onto it, its one time kept.  0, or 1 said.
 */
int
cmd_esp(int argc, char **argv)
{
	struct timespec	 ts[2];
	struct step	 mk;
	struct tm	 tm;
	char		 esp[UPGRADE_DEV_MAX], twin[UPGRADE_DEV_MAX];
	char		 mnt[] = PROVISION_MNT_TEMPLATE, when[32];
	char		 m0[] = "mkfs.vfat", m1[] = "-F", m2[] = "32";
	char		 m3[] = "-n", m4[] = INSTALL_LABEL_ESP;
	char		*mkfs[] = { m0, m1, m2, m3, m4, esp, NULL };
	const char	*given = NULL;
	int		 tfd, rc = 1;

	if (argc == 4 && strcmp(argv[1], "restore") == 0 &&
	    strcmp(argv[2], "--esp") == 0)
		given = argv[3];
	else if (argc != 2 || strcmp(argv[1], "restore") != 0) {
		warnx("usage: swmtool esp restore [--esp <dev>]");
		return (2);
	}
	if (as_root("esp restore", "it makes ESP's file system") != 0 ||
	    esp_restore_find(given, esp, twin) != 0)
		return (1);
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		warn("own mount namespace");
		return (1);
	}
	if ((tfd = esp_ro(twin, mnt)) < 0) {
		warnx("esp restore: twin %s does not mount: refused, "
		    "nothing written; world comes back on new install "
		    "from place (swmtool place world)", twin);
		return (1);
	}
	if (esp_restore_check(tfd, esp, &ts[0]) != 0)
		goto out;
	ts[1] = ts[0];
	(void)strftime(when, sizeof(when), "%Y-%m-%d %H:%M UTC",
	    gmtime_r(&ts[0].tv_sec, &tm));
	printf("esp restore: ESP as it was at %s, from %s\n", when, twin);
	memset(&mk, 0, sizeof(mk));
	mk.argv = mkfs;
	if (run_cmd(&mk, NULL) != 0) {
		warnx("esp restore: %s's file system not made: run it again",
		    esp);
		goto out;
	}
	if (appliance_vfat_copy(tfd, esp, ts) != 0) {
		warnx("esp restore: ESP not written whole: run it again");
		goto out;
	}
	printf("esp restore: done\n");
	rc = 0;
out:
	esp_ro_done(tfd, mnt);
	return (rc);
}

/*
 * swmtool session: a world's sessions changed in rescue, in both slots'
 * configs, each line asked for edited in place and every other kept.
 */
#define SESSION_MAX	(1 + INSTALL_SESSIONS_MAX)
struct sess_in;
static int	add_stack(const char *, const char *, const struct sess_in *,
		    const char *, const char *);
struct sess_in {
	const char	*user[UPGRADE_SLOTS], *store, *fill, *repo, *own;
	const char	*kernels;		/* the VM kernels (rescue's) */
	char		*pass[UPGRADE_SLOTS];	/* wiped at their last use */
	int		 nslot;			/* the world's: 1 or 2 */
	int		 mode;			/* list, dump, or 0: change */
	struct plan_held gpu;			/* the box's second GPU */
	char		 stack[SESSION_MAX][64];/* roots to get the nvidia set */
	size_t		 nstack;
	struct timespec	 stamp;
};

/* Does line l (to its newline) set key[sel], or (sel NULL) key? */
static int
line_is(const char *l, const char *key, const char *sel)
{
	size_t	k = strlen(key), s = sel != NULL ? strlen(sel) : 0;

	if (strncmp(l, key, k) != 0)
		return (0);
	if (sel == NULL)
		l += k;
	else if (l[k] != '[' || strncmp(l + k + 1, sel, s) != 0 ||
	    l[k + 1 + s] != ']')
		return (0);
	else
		l += k + s + 2;
	for (; *l == ' ' || *l == '\t'; l++)
		;
	return (*l == '=');
}

/* Line l's value: past its '=' and blanks, to its newline. */
static const char *
line_val(const char *l, size_t *len)
{
	l = strchr(l, '=') + 1;
	while (*l == ' ' || *l == '\t')
		l++;
	*len = strcspn(l, "\n");
	return (l);
}

/* A config line, key[sel] or (sel NULL) key, as the install lays it. */
static void
conf_line(FILE *f, const char *key, const char *sel, const char *pre,
    const char *val)
{
	if (sel != NULL)
		fprintf(f, "%s[%s]\t= %s%s\n", key, sel, pre, val);
	else
		fprintf(f, "%s\t\t= %s%s\n", key, pre, val);
}

/*
 * conf with key[sel]'s line (sel NULL: key's), the one whose value starts
 * pre, set to val (appended when there is none), or (val NULL) each such
 * line dropped; key NULL too, every line of selector sel and every
 * workspace_session naming sel dropped.  A new string, conf freed; NULL
 * on no memory.
 */
static char *
conf_edit(char *conf, const char *key, const char *sel, const char *pre,
    const char *val)
{
	char		*out = NULL, *l, *nl, *b, sb[SESSION_NAME_MAX + 3];
	const char	*v;
	size_t		 olen = 0, vlen;
	FILE		*f;
	int		 set = 0, drop;

	if ((f = open_memstream(&out, &olen)) == NULL) {
		free(conf);
		return (NULL);
	}
	(void)snprintf(sb, sizeof(sb), "[%s]", sel != NULL ? sel : "");
	for (l = conf; *l != '\0'; l = nl) {
		nl = l + strcspn(l, "\n");
		if (*nl == '\n')
			nl++;
		/* Within the line: its first '[', and its '='. */
		b = l + strcspn(l, "[\n");
		if (key == NULL)
			drop = (strncmp(l, "session_", 8) == 0 && *b == '[' &&
			    strncmp(b, sb, strlen(sb)) == 0) ||
			    (strncmp(l, "workspace_session[", 18) == 0 &&
			    l[strcspn(l, "=\n")] == '=' &&
			    (v = line_val(l, &vlen), vlen == strlen(sel) &&
			    strncmp(v, sel, vlen) == 0));
		else
			drop = (val == NULL || !set) && line_is(l, key, sel) &&
			    (v = line_val(l, &vlen), strncmp(v, pre,
			    strlen(pre)) == 0);
		if (drop && val != NULL) {
			conf_line(f, key, sel, pre, val);
			set = 1;
		} else if (!drop)
			fwrite(l, 1, (size_t)(nl - l), f);
	}
	if (val != NULL && !set)
		conf_line(f, key, sel, pre, val);
	free(conf);
	if (fclose(f) != 0) {
		free(out);
		return (NULL);
	}
	return (out);
}

/* key[sel]'s value whose start is pre, past pre, into buf; def if none. */
static const char *
conf_get(const char *conf, const char *key, const char *sel, const char *pre,
    const char *def, char *buf, size_t cap)
{
	const char	*l, *v;
	size_t		 n, p = strlen(pre);

	for (l = conf; *l != '\0'; l += strcspn(l, "\n") + (l[strcspn(l,
	    "\n")] == '\n'))
		if (line_is(l, key, sel) && (v = line_val(l, &n),
		    n > p && n - p < cap && strncmp(v, pre, p) == 0)) {
			memcpy(buf, v + p, n - p);
			buf[n - p] = '\0';
			return (buf);
		}
	return (def);
}

/*
 * Whether a world's config gives it a network: the dom0's lease (the
 * rescue world's) or a net VM's uplink (an A/B world's).
 */
static int
conf_networked(const char *conf)
{
	return (strstr(conf, "\ndom0_net\t\t= dhcp\n") != NULL ||
	    strstr(conf, "\nnet_uplink\t\t= ") != NULL);
}

/* Menu m in a world whose config is conf: its own with no network. */
static const char *const *
conf_menu(const char *conf, const struct world_menu *m)
{
	return (conf_networked(conf) ? m->v : m->nonet);
}

/* The menus' keys in a config: world_X answers, session lines. */
static const char *const	sess_key[][3] = {
	{ "world_net", "session_net", "" },
	{ "world_lang", "session_env", "LANG=" },
	{ "world_pids_max", "session_pids_max", "" },
};

/* Whether s's root gets the nvidia set once the configs are written. */
static void
sess_stack(struct sess_in *in, const char *s, int want)
{
	size_t	i;

	for (i = 0; i < in->nstack && strcmp(in->stack[i], s) != 0; i++)
		;
	if (i < in->nstack && !want)
		memmove(in->stack[i], in->stack[i + 1], (--in->nstack - i) *
		    sizeof(in->stack[0]));
	else if (i == in->nstack && want && in->nstack < SESSION_MAX)
		(void)strlcpy(in->stack[in->nstack++], s, sizeof(in->stack[0]));
}

/*
 * Session s's fields asked, a VM's held GPU too on a box with one, set in
 * both slots' conf.  0; INSTALL_EXIT_UNWRITTEN, a question gave nothing;
 * or -1.
 */
static int
sess_ask(struct sess_in *in, char *conf[UPGRADE_SLOTS], const char *s, int vm)
{
	const struct world_menu	*m;
	const char *const	*menu;
	const char		*cur;
	char			 buf[64], *v;
	size_t			 i, j;
	int			 t;

	/* The language its world's (conf_lang), never asked. */
	for (i = 0; (m = world_menu(i)) != NULL; i++) {
		if (m->vm != vm || strcmp(m->key, "world_lang") == 0)
			continue;
		for (j = 0; strcmp(sess_key[j][0], m->key) != 0; j++)
			;
		menu = conf_menu(conf[UPGRADE_A], m);
		cur = conf_get(conf[UPGRADE_A], sess_key[j][1], s,
		    sess_key[j][2], m->def, buf, sizeof(buf));
		if ((v = ask_choice(m->ask, menu, cur)) == NULL)
			return (INSTALL_EXIT_UNWRITTEN);
		for (t = 0; t < UPGRADE_SLOTS; t++)
			if (conf[t] != NULL && (conf[t] = conf_edit(conf[t],
			    sess_key[j][1], s, sess_key[j][2], v)) == NULL) {
				free(v);
				return (-1);
			}
		free(v);
	}
	if (!vm || in->gpu.kind == PLAN_GPU_NONE)
		return (0);
	cur = conf_get(conf[UPGRADE_A], "session_gpu", s, "", "none", buf,
	    sizeof(buf));
	if (plan_ask_gpu(&in->gpu, strcmp(cur, "compute") == 0 ? "compute" :
	    strcmp(cur, "graphics") == 0 ? "graphics" : "none", &v, NULL) != 0)
		return (INSTALL_EXIT_UNWRITTEN);
	sess_stack(in, s, in->gpu.kind == PLAN_GPU_NVIDIA &&
	    strcmp(v, "none") != 0);
	for (t = 0; t < UPGRADE_SLOTS; t++)
		if (conf[t] != NULL && (conf[t] = conf_edit(conf[t],
		    "session_gpu", s, "", v)) == NULL) {
			free(v);
			return (-1);
		}
	free(v);
	return (0);
}

/* The next line of conf after l. */
#define NEXT_LINE(l)	((l) + strcspn((l), "\n") + ((l)[strcspn((l), "\n")] == \
			    '\n'))

/*
 * The slots a world's config says it has, its "# world_slots" line: 1 or
 * 2, or 0 when it has none (a config written before the line was).
 */
static int
conf_slots(const char *conf)
{
	static const char	key[] = "# world_slots\t\t= ";
	const char		*y;

	if ((y = strstr(conf, key)) == NULL)
		return (0);
	return (atoi(y + sizeof(key) - 1) == 2 ? 2 : 1);
}

/*
 * The language a world's config gives its containers, the box's: its
 * first session's LANG on the menu, in buf; else C.UTF-8.
 */
static const char *
conf_lang(const char *conf, char *buf, size_t cap)
{
	const char	*l, *v;
	size_t		 n;

	for (l = conf; *l != '\0'; l = NEXT_LINE(l)) {
		if (strncmp(l, "session_env[", 12) != 0)
			continue;
		v = line_val(l, &n);
		if (n <= 5 || n - 5 >= cap || strncmp(v, "LANG=", 5) != 0)
			continue;
		memcpy(buf, v + 5, n - 5);
		buf[n - 5] = '\0';
		if (answer_valid("world_lang", buf))
			return (buf);
	}
	return ("C.UTF-8");
}

/* Does a session of conf have color col? */
static int
color_taken(const char *conf, const char *col)
{
	const char	*l, *v;
	size_t		 n;

	for (l = conf; *l != '\0'; l = NEXT_LINE(l)) {
		if (strncmp(l, "session_color[", 14) != 0 ||
		    l[strcspn(l, "=\n")] != '=')
			continue;
		v = line_val(l, &n);
		if (n == strlen(col) && memcmp(v, col, n) == 0)
			return (1);
	}
	return (0);
}

/*
 * The first of slot's colors no session of conf has (a uid is never given
 * again, so a place no longer names a color): one is always free, a world
 * having its own and INSTALL_SESSIONS_MAX more at most.
 */
static int
color_free(const char *conf, int slot)
{
	int	c;

	for (c = 0; c < 1 + INSTALL_SESSIONS_MAX; c++)
		if (!color_taken(conf, appliance_color(slot, c)))
			return (c);
	return (0);
}

/*
 * The world's session uids, by their place past APPLIANCE_SESSION_UID:
 * the highest ever given, the marker's (UID_TOP, kept as sessions go) or
 * a session's that is there (a marker unread, past every place); *n (if
 * n), how many sessions are there.  A uid once
 * given is never given again: a session added after one removed is no
 * owner of what that one left, in its share above all, whose data is
 * never deleted.
 */
#define UID_TOP		"# session_uid_top"
static int
uid_top(const char *conf, int *n)
{
	const char	*l;
	char		 b[16], *e;
	int		 x, top;

	/* Bounded: no place is past the share's gid (sess_add's refusal). */
	top = (int)strtol(conf_get(conf, UID_TOP, NULL, "", "0", b, sizeof(b)),
	    &e, 10);
	if (*e != '\0' || top < 0 ||
	    top > APPLIANCE_SHARE_GID - APPLIANCE_SESSION_UID)
		top = APPLIANCE_SHARE_GID - APPLIANCE_SESSION_UID;
	if (n != NULL)
		*n = 0;
	for (l = conf; *l != '\0'; l = NEXT_LINE(l))
		if (sscanf(l, "session_uid[%*[^]]] = %d", &x) == 1) {
			if (n != NULL)
				(*n)++;
			if (x - APPLIANCE_SESSION_UID > top)
				top = x - APPLIANCE_SESSION_UID;
		}
	return (top);
}

/* conf with its UID_TOP at top (conf_edit's: conf freed, NULL). */
static char *
uid_top_set(char *conf, int top)
{
	char	b[16];

	(void)snprintf(b, sizeof(b), "%d", top);
	return (conf_edit(conf, UID_TOP, NULL, "", b));
}

/*
 * A session's root filled as the install fills one, in the fill jail
 * (fill[12], fill's argv): the release's repo, the worlds' own, its VM
 * kernels, the session's name, its packages, a container's home or a
 * VM's none, and its language.
 */
static void
root_fill_argv(const char *fill[12], const char *prog, const char *repo,
    const char *own, const char *kernels, const char *name, const char *pk,
    const char *ap, int vm, const char *lang)
{
	fill[0] = prog;
	fill[1] = "fill";
	fill[2] = "jail";
	fill[3] = repo;
	fill[4] = own;
	fill[5] = kernels;
	fill[6] = name;
	fill[7] = pk;
	fill[8] = ap;
	fill[9] = vm ? "nohome" : "home";
	fill[10] = lang;
	fill[11] = NULL;
}

/*
 * A session added to the world whose slots' conf these are: its name,
 * isolation, workspaces and the install's menus asked; one root, its
 * slots', made and filled in the fill jail, and a container's home under the
 * world's home key; the install's lines appended to each conf.  Each image
 * made named in made (nmade), for the caller to remove if no config is
 * written.  0, 1 refused (said), INSTALL_EXIT_UNWRITTEN a question gave
 * nothing, or -1.
 */
static int
sess_add(struct sess_in *in, int espfd, int sfd, const uint8_t *master,
    char *conf[UPGRADE_SLOTS], char **made, size_t *nmade)
{
	static const char *const	 isos[] = { "container", "vm", NULL };
	static const char *const	 yesno[] = { "no", "yes", NULL };
	const struct world_menu		*m;
	struct upgrade_blob		 hb;
	struct statvfs			 sv;
	const char			*fill[12];
	char				*nm = NULL, *iso = NULL, *ws = NULL;
	char				*pk = NULL, *ap = NULL, *out, *l, *sh;
	char				*gpu = NULL;
	const char			*def;
	const char *const		*menu;
	char				*v[3] = { NULL, NULL, NULL };
	char				*lab[UPGRADE_SLOTS + 1] = { NULL };
	char				 probe[96], uid[16], lb[64];
	unsigned int			 used = 0, mask, w;
	size_t				 olen, j;
	int				 x, t, u, n, vm, share, rc = -1;
	FILE				*f;

	memset(&hb, 0, sizeof(hb));
	for (l = conf[UPGRADE_A]; *l != '\0'; l = NEXT_LINE(l))
		if (sscanf(l, "workspace_session[%u]", &w) == 1 && w >= 1 &&
		    w <= INSTALL_WS_MAX)
			used |= 1U << (w - 1);
	/* Its uid past every one the world ever gave; n sessions, its own. */
	u = uid_top(conf[UPGRADE_A], &n);
	if (conf[UPGRADE_B] != NULL && (x = uid_top(conf[UPGRADE_B], NULL)) > u)
		u = x;
	if (APPLIANCE_SESSION_UID + ++u >= APPLIANCE_SHARE_GID) {
		warnx("session: world's session uids are spent");
		return (1);
	}
	if (n > INSTALL_SESSIONS_MAX) {
		warnx("session: world has own and %d more at most",
		    INSTALL_SESSIONS_MAX);
		return (1);
	}
	for (;;) {
		if ((nm = ask_line("Session name", NULL)) == NULL)
			goto none;
		(void)snprintf(probe, sizeof(probe), "session_isolation[%s]",
		    nm);
		if (answer_valid("world_session", nm) && strcmp(nm, "host") !=
		    0 && strlen(nm) < 64 && strstr(conf[UPGRADE_A], probe) ==
		    NULL)
			break;
		warnx("'%s': taken, host, or not [a-z0-9]", nm);
		free(nm);
	}
	if ((iso = ask_choice("Isolation", isos, "vm")) == NULL)
		goto none;
	vm = strcmp(iso, "vm") == 0;
	for (;;) {
		if ((ws = ask_line("Workspaces (3-5, 4,6)", NULL)) == NULL)
			goto none;
		mask = answer_ws(ws);
		if (mask != 0 && (mask & used) == 0 && (mask | used) !=
		    (1U << INSTALL_WS_MAX) - 1)
			break;
		warnx("'%s': not 1-%d, taken, or none left", ws,
		    INSTALL_WS_MAX);
		free(ws);
	}
	for (j = 0; (m = world_menu(j)) != NULL; j++) {
		if (m->vm != vm)
			continue;
		for (x = 0; strcmp(sess_key[x][0], m->key) != 0; x++)
			;
		/* The language its world's, never asked. */
		if (strcmp(m->key, "world_lang") == 0) {
			if ((v[x] = strdup(conf_lang(conf[UPGRADE_A], lb,
			    sizeof(lb)))) == NULL)
				goto out;
			continue;
		}
		/* The menu with no network: its first, none, if not v. */
		menu = conf_menu(conf[UPGRADE_A], m);
		def = menu == m->v ? m->def : menu[0];
		if ((v[x] = ask_choice(m->ask, menu, def)) == NULL)
			goto none;
	}
	if (plan_pkgs("shell", in->repo, &pk, &ap) != 0)
		goto none;
	if (vm && in->gpu.kind != PLAN_GPU_NONE &&
	    plan_ask_gpu(&in->gpu, strstr(conf[UPGRADE_A], "= graphics\n") ==
	    NULL && strstr(conf[UPGRADE_A], "= compute\n") == NULL ?
	    "graphics" : "none", &gpu, &pk) != 0)
		goto none;
	/* In the world's share only as asked; swmtool share join, later. */
	share = conf_get(conf[UPGRADE_A], "share_dir", NULL, "", NULL, probe,
	    sizeof(probe)) != NULL;
	if (share) {
		(void)snprintf(probe, sizeof(probe), "%s in share", nm);
		if ((sh = ask_choice(probe, yesno, "no")) == NULL)
			goto none;
		share = strcmp(sh, "yes") == 0;
		free(sh);
	}
	if (fstatvfs(sfd, &sv) != 0)
		goto out;
	/*
	 * Its root, one its slots share (A and B switch only the boot
	 * image), filled in the jail (t is A); then a container's home
	 * (t past the slots).
	 */
	for (t = UPGRADE_A; t <= UPGRADE_SLOTS; t = t == UPGRADE_A ?
	    UPGRADE_SLOTS : UPGRADE_SLOTS + 1) {
		if (t == UPGRADE_SLOTS && vm)
			break;
		(void)snprintf(uid, sizeof(uid), "%d", APPLIANCE_SESSION_UID +
		    u);
		if (t < UPGRADE_SLOTS)
			root_fill_argv(fill, in->fill, in->repo, in->own,
			    in->kernels, nm, pk, ap, vm, vm ?
			    conf_lang(conf[UPGRADE_A], lb, sizeof(lb)) : v[1]);
		else {
			fill[0] = in->fill;
			fill[1] = "fill";
			fill[2] = "home";
			fill[3] = uid;
			fill[4] = NULL;
			if (blob_open(espfd, master, KEYS_BLOB_HOME, NULL,
			    UPGRADE_SLOTS, KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD,
			    &hb) != 0 || hb.ptlen != KEYS_HOME_KEY_LEN)
				goto out;
		}
		printf("session %s: %s image, made and filled\n", nm,
		    t < UPGRADE_SLOTS ? "root" : "home");
		if ((lab[t] = label_new()) == NULL ||
		    provision_image_make(sfd, master, t < UPGRADE_SLOTS ? NULL :
		    hb.pt, lab[t], (uint64_t)sv.f_blocks * sv.f_frsize,
		    fill) != 0 || (made[(*nmade)++] = strdup(lab[t])) == NULL)
			goto out;
	}
	for (t = 0; t < UPGRADE_SLOTS && conf[t] != NULL; t++) {
		out = NULL;
		if ((f = open_memstream(&out, &olen)) == NULL)
			goto out;
		fputs(conf[t], f);
		appliance_session_lines(f, nm, iso, lab[UPGRADE_A], t, v[0], u,
		    color_free(conf[t], t), share, gpu);
		if (!vm)
			appliance_container_lines(f, nm, v[1], v[2],
			    lab[UPGRADE_SLOTS], 0);
		appliance_ws_lines(f, nm, mask);
		if (fclose(f) != 0) {
			free(out);
			goto out;
		}
		free(conf[t]);
		if ((conf[t] = uid_top_set(out, u)) == NULL)
			goto out;
	}
	rc = 0;
	goto out;
none:
	rc = INSTALL_EXIT_UNWRITTEN;	/* a question gave nothing */
out:
	blob_free(&hb);
	for (t = 0; t <= UPGRADE_SLOTS; t++)
		free(lab[t]);
	for (j = 0; j < 3; j++)
		free(v[j]);
	free(nm);
	free(iso);
	free(ws);
	free(pk);
	free(ap);
	free(gpu);
	return (rc);
}

/* list: each session and what its lines say; dump: each slot's conf. */
static void
sess_show(char *conf[UPGRADE_SLOTS], int mode)
{
	static const char *const	 key[][3] = {
	    { "session_net", "", "net" }, { "session_env", "LANG=", "lang" },
	    { "session_pids_max", "", "pids" },
	    { "session_image", "", "root" }, { "session_home", "", "home" } };
	char				 nm[64], iso[16], b[PATH_MAX], *l, *q;
	const char			*v;
	size_t				 j, n;
	int				 t;

	for (t = 0; mode == 'd' && t < UPGRADE_SLOTS && conf[t] != NULL; t++)
		printf("--- slot %s's dom0.conf\n%s", slot_name[t], conf[t]);
	for (l = conf[UPGRADE_A]; mode == 'l' && *l != '\0'; l = NEXT_LINE(l)) {
		if (sscanf(l, "session_isolation[%63[^]]] = %15s", nm, iso) !=
		    2)
			continue;
		printf("%s: %s", nm, iso);
		for (j = 0; j < sizeof(key) / sizeof(key[0]); j++)
			if ((v = conf_get(conf[UPGRADE_A], key[j][0], nm,
			    key[j][1], NULL, b, sizeof(b))) != NULL)
				printf(", %s %s", key[j][2], (q = strrchr(v,
				    '/')) != NULL ? q + 1 : v);
		printf(", workspaces");
		for (q = conf[UPGRADE_A], n = 0; *q != '\0'; q = NEXT_LINE(q))
			if (strncmp(q, "workspace_session[", 18) == 0 &&
			    (v = line_val(q, &j), j == strlen(nm) &&
			    strncmp(v, nm, j) == 0)) {
				printf(" %d", atoi(q + 18));
				n++;
			}
		printf("%s\n", n == 0 ? " rest" : "");
	}
}

static int
session_on(int espfd, void *arg)
{
	const char *const	 yesno[] = { "no", "yes", NULL };
	struct sess_in		*in = arg;
	struct upgrade_keys	*k = NULL;
	struct upgrade_blob	 cfg[UPGRADE_SLOTS];
	struct keys_config	 c[UPGRADE_SLOTS];
	struct prov_sig		 sig;
	struct timespec		 ts[2];
	const char		*name[SESSION_MAX + 1];
	char			*conf[UPGRADE_SLOTS] = { NULL, NULL };
	char			*gone[UPGRADE_SLOTS + 1][INSTALL_SESSIONS_MAX];
	/* A root and a home a session. */
	char			*made[INSTALL_SESSIONS_MAX * 2];
	char			 iso[SESSION_MAX][16], nm[SESSION_MAX][64];
	char			 own_b[64], img[PATH_MAX], *pick, *y, *l;
	size_t			 n, ngone = 0, nmade = 0, i, len[UPGRADE_SLOTS];
	int			 s, vm, ns, wrote = 0, rc = -1, sfd = -1, r;

	memset(cfg, 0, sizeof(cfg));
	memset(gone, 0, sizeof(gone));
	memset(made, 0, sizeof(made));
	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0 ||
	    provision_hold(&sig) != 0)
		goto early;
	/* list and dump read the config alone: swmdata may be shut. */
	if (in->mode == 0 && (sfd = open(in->store, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", in->store);
		goto out;
	}
	if ((k = provision_pages(sizeof(*k), "session's keys")) == NULL ||
	    world_open(espfd, in->user, in->pass, in->nslot, k) != 0 ||
	    configs_open(espfd, k->master[UPGRADE_A], in->user, in->nslot,
	    cfg, c) != 0)
		goto out;
	/* A one-slot world's slot B is none: its conf NULL, skipped. */
	for (s = 0; s < in->nslot; s++)
		if ((conf[s] = strndup((const char *)c[s].f[KEYS_CONFIG_CONF],
		    c[s].len[KEYS_CONFIG_CONF])) == NULL)
			goto out;
	/*
	 * As many credentials as the world has slots: no half changed.  A
	 * config with no count is one made before it: two slots.
	 */
	if (((ns = conf_slots(conf[UPGRADE_A])) == 0 ? UPGRADE_SLOTS : ns) !=
	    in->nslot) {
		warnx("session: slot A's config says %s slots: give each of "
		    "them", ns == 0 ? "no count of" : ns == 1 ? "one" :
		    "two");
		goto out;
	}
	/* The world's own session, which stays; then each named. */
	if (conf_get(conf[UPGRADE_A], "session_default", NULL, "", NULL, own_b,
	    sizeof(own_b)) == NULL) {
		warnx("session: slot A's config names no session_default");
		goto out;
	}
	if (in->mode != 0) {
		sess_show(conf, in->mode);
		rc = 0;
		goto out;
	}
	for (;;) {
		for (n = 0, l = conf[UPGRADE_A]; *l != '\0' && n < SESSION_MAX;
		    l += strcspn(l, "\n") + (l[strcspn(l, "\n")] == '\n'))
			if (strncmp(l, "session_isolation[", 18) == 0 &&
			    sscanf(l, "session_isolation[%63[^]]] = %15s",
			    nm[n], iso[n]) == 2) {
				name[n] = nm[n];
				printf("  %s: %s\n", nm[n], iso[n]);
				n++;
			}
		name[n] = "add";
		name[n + 1] = "done";
		name[n + 2] = NULL;
		if ((pick = ask_choice("Session to change, or add", name,
		    "done")) == NULL) {
			rc = INSTALL_EXIT_UNWRITTEN;
			goto out;
		}
		for (i = 0; i < n + 1 && strcmp(name[i], pick) != 0; i++)
			;
		free(pick);
		if (i == n + 1)
			break;
		if (i == n) {
			/* A root and a home an add: what one run can hold. */
			if (nmade + 2 > sizeof(made) / sizeof(made[0])) {
				warnx("session: no more adds in this run; "
				    "write what is done, then run again");
				continue;
			}
			/* -1, or 3 (a question gave nothing): the run's. */
			if ((r = sess_add(in, espfd, sfd, k->master[UPGRADE_A],
			    conf, made, &nmade)) < 0 ||
			    r == INSTALL_EXIT_UNWRITTEN) {
				rc = r;
				goto out;
			}
			continue;
		}
		vm = strcmp(iso[i], "vm") == 0;
		y = NULL;
		if (strcmp(nm[i], own_b) != 0 && ngone < INSTALL_SESSIONS_MAX &&
		    (y = ask_choice("Remove this session", yesno,
		    "no")) == NULL) {
			rc = INSTALL_EXIT_UNWRITTEN;
			goto out;
		}
		if (y != NULL && strcmp(y, "yes") == 0) {
			/*
			 * Its images, its root (both slots') and a container's
			 * home, go once both are written.
			 */
			if (conf_get(conf[UPGRADE_A], "session_home", nm[i], "",
			    NULL, img, sizeof(img)) != NULL &&
			    (gone[UPGRADE_SLOTS][ngone] = strdup(img)) == NULL)
				goto out;
			for (s = 0; s < in->nslot; s++) {
				if (conf_get(conf[s], "session_image", nm[i], "",
				    NULL, img, sizeof(img)) != NULL &&
				    (gone[s][ngone] = strdup(img)) == NULL)
					goto out;
				/* Its uid kept as given: never again. */
				if ((conf[s] = uid_top_set(conf[s],
				    uid_top(conf[s], NULL))) == NULL ||
				    (conf[s] = conf_edit(conf[s], NULL, nm[i],
				    NULL, NULL)) == NULL)
					goto out;
			}
			ngone++;
			sess_stack(in, nm[i], 0);
		} else if ((r = sess_ask(in, conf, nm[i], vm)) != 0) {
			rc = r;		/* -1, or 3: a question gave nothing */
			free(y);
			goto out;
		}
		free(y);
	}
	for (s = 0, i = 1; s < in->nslot; s++) {
		len[s] = strlen(conf[s]);
		if (len[s] != c[s].len[KEYS_CONFIG_CONF] || memcmp(conf[s],
		    c[s].f[KEYS_CONFIG_CONF], len[s]) != 0)
			i = 0;
	}
	if (i) {
		printf("session: nothing changed, nothing written\n");
		rc = 0;
		goto out;
	}
	/* Each slot's config, its boot field kept: B, then A, the commit. */
	ts[0] = ts[1] = in->stamp;
	wrote = 1;
	for (s = in->nslot - 1; s >= 0; s--) {
		c[s].f[KEYS_CONFIG_CONF] = (const uint8_t *)conf[s];
		c[s].len[KEYS_CONFIG_CONF] = len[s];
		if ((n = keys_config_build(&c[s], k->cfg[s],
		    KEYS_CONFIG_MAX)) == 0 ||
		    blob_write(espfd, k->master[UPGRADE_A], KEYS_BLOB_CONFIG,
		    in->user[s], k->cfg[s], n) != 0) {
			warnx("session: slot %s's config is not written%s",
			    slot_name[s], s == UPGRADE_B ? "; A is as it was" :
			    "; B has change, A does not");
			goto out;
		}
	}
	rc = 0;
	printf("session: written; it takes effect at next boot\n");
	for (s = 0; s <= UPGRADE_SLOTS; s++)
		for (i = 0; i < ngone; i++) {
			const char	*lb = gone[s][i] == NULL ? NULL :
			    strrchr(gone[s][i], '/');

			/* A's and B's root are one: removed once, by A. */
			if (s != UPGRADE_A && s < UPGRADE_SLOTS &&
			    gone[s][i] != NULL && gone[UPGRADE_A][i] != NULL &&
			    strcmp(gone[s][i], gone[UPGRADE_A][i]) == 0)
				continue;
			if (lb != NULL && session_image_label_valid(lb + 1) &&
			    unlinkat(sfd, lb + 1, 0) != 0) {
				warn("session: removed session's image");
				rc = -1;
			}
		}
out:
	/* An image made for no config written: the store as it was. */
	for (i = 0; i < nmade; i++) {
		if (!wrote && session_image_label_valid(made[i]))
			(void)unlinkat(sfd, made[i], 0);
		free(made[i]);
	}
	if (sfd >= 0 && (nmade != 0 || ngone != 0) &&
	    session_store_stamp(sfd) != 0) {
		warnx("session: store's times are not one");
		rc = -1;
	}
	if (wrote && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("session: ESP's times or twin: not done");
		rc = -1;
	}
	if (sfd >= 0)
		(void)close(sfd);
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		free(conf[s]);
		blob_free(&cfg[s]);
	}
	for (s = 0; s <= UPGRADE_SLOTS; s++)
		for (i = 0; i < INSTALL_SESSIONS_MAX; i++)
			free(gone[s][i]);
	explicit_bzero(c, sizeof(c));
	provision_pages_free(k, sizeof(*k));
	provision_release(&sig);
early:
	update_unlock(espfd);
	for (s = 0; s < in->nslot; s++)
		explicit_bzero(in->pass[s], strlen(in->pass[s]));
	return (rc);
}

static int	update_roots(const char *, const char *, const char *,
		    const char *, const char *, char *, char *,
		    struct dmcrypt *);
static int	byol_session(const char *, const char *, const char *,
		    const char *, const char *, int);

/*
 * swmdata shut, as on the stick: opened by the world's user and pass, as
 * update opens it (update_roots, on copies it wipes), its mount point in
 * *mnt and its mapping in *dc for swmdata_shut.  The store (store_on), or
 * NULL said.
 */
static const char *
store_opened(const char *esp, const char *efi, const char *user,
    const char *pass, struct dmcrypt *dc, const char **mnt)
{
	const char	*store = NULL;
	char		*u = NULL, *p = NULL;

	if ((u = strdup(user)) == NULL || (p = strdup(pass)) == NULL) {
		warn("strdup");
		free(u);
		return (NULL);
	}
	*mnt = hook(esp, "SWM_SWMDATA", SESSION_SWMDATA_ROOT,
	    "swmdata mounts at");
	if (update_roots(esp, efi, NULL, NULL, NULL, u, p, dc) == 0)
		store = store_on(esp);
	explicit_bzero(p, strlen(p));
	free(u);
	free(p);
	return (store);
}

int
cmd_session(int argc, char **argv)
{
	struct sess_in	 in;
	char		 dev[UPGRADE_DEV_MAX];
	char		*user[UPGRADE_SLOTS] = { NULL, NULL };
	char		*pass[UPGRADE_SLOTS] = { NULL, NULL };
	const char	*passfile = NULL, *esp = NULL, *efi, *store;
	const char	*mnt = NULL, *rel = NULL;
	struct dmcrypt	 dc;
	char		*self = NULL;
	char		*ownp = NULL, *kernp = NULL, *kept = NULL, *cp;
	size_t		 ulen[UPGRADE_SLOTS], plen[UPGRADE_SLOTS], n, klen = 0;
	int		 i, s, rc = 1;

	memset(&in, 0, sizeof(in));
	memset(ulen, 0, sizeof(ulen));
	memset(plen, 0, sizeof(plen));
	memset(&dc, 0, sizeof(dc));
	in.repo = INSTALL_REPO_DEFAULT;
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--passwords") == 0 && i + 1 < argc)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--esp") == 0 && i + 1 < argc)
			esp = argv[++i];
		else if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc &&
		    answer_valid("repo", argv[i + 1]))
			in.repo = argv[++i];
		else if (strcmp(argv[i], "--release") == 0 && i + 1 < argc &&
		    argv[i + 1][0] == '/')
			rel = argv[++i];
		else if (i == argc - 1 && (strcmp(argv[i], "list") == 0 ||
		    strcmp(argv[i], "dump") == 0))
			in.mode = argv[i][0];
		else {
			fprintf(stderr, "usage: swmtool session [--passwords "
			    "<file>] [--esp <dev>] [--repo <url>] "
			    "[--release <dir>] [list | dump]\n");
			return (2);
		}
	}
	if (as_root("session", "it mounts ESP") != 0)
		return (1);
	/* byol: the box itself, or its disk under the stick. */
	if (byol_here("/"))
		return (byol_session(NULL, NULL, passfile, in.repo, rel,
		    in.mode));
	if ((esp = esp_of("session", esp, dev, &efi)) == NULL)
		goto out;
	if ((i = byol_session(esp, efi, passfile, in.repo, rel,
	    in.mode)) >= 0) {
		rc = i;
		goto out;
	}
	store = hook(esp, "SWM_STORE", SESSION_IMAGE_ROOT, "store is");
	if (in.mode == 0 && access(store, F_OK) == 0 &&
	    (in.store = store_on(esp)) == NULL)
		goto out;
	/*
	 * A new session's images, filled by this swmtool's fill jail from
	 * the worlds' repo and the VM kernels; list and dump fill nothing.
	 */
	if ((self = exe_near(NULL)) == NULL || (in.mode == 0 &&
	    ((in.own = own_repo(esp, 0, &ownp)) == NULL ||
	    (in.kernels = own_repo(esp, 1, &kernp)) == NULL)))
		goto out;
	in.fill = hook(esp, "SWM_FILL", self, "images are filled by");
	plan_gpu(hook(esp, "SWM_SYS", "/sys", "GPUs are read from"),
	    &in.gpu);
	/* One credential for a one-slot world (the decoy, rescue). */
	if ((in.nslot = creds("--passwords", passfile, 1, UPGRADE_SLOTS,
	    user, ulen, pass, plen)) < 1)
		goto out;
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		in.user[s] = user[s];
		in.pass[s] = pass[s];
	}
	/*
	 * A change with swmdata shut, as on the stick: opened by slot A's
	 * credentials, as update opens it, and closed at the end.
	 */
	if (in.mode == 0 && in.store == NULL && (in.store = store_opened(esp,
	    efi, user[UPGRADE_A], pass[UPGRADE_A], &dc, &mnt)) == NULL)
		goto out;
	/* session_on wipes the passwords; a VM's root needs A's after it. */
	if (in.gpu.kind == PLAN_GPU_NVIDIA && in.mode == 0 && ((cp =
	    strdup(pass[UPGRADE_A])) == NULL || (kept = cred_keep(cp,
	    &klen), free(cp), kept == NULL)))
		goto out;
	if (provision_now(&in.stamp) != 0)
		goto out;
	if ((rc = run_exit(upgrade_mounted(esp, efi, session_on, &in))) != 0)
		goto out;
	rc = 0;
	/* A VM just given the GPU: its root gets what the GPU needs. */
	for (n = 0; n < in.nstack; n++)
		if (add_stack(esp, efi, &in, kept, in.stack[n]) != 0) {
			warnx("session: %s has GPU but not packages: "
			    "run swmtool session again, root not in use",
			    in.stack[n]);
			rc = 1;
		}
out:
	if (swmdata_shut(mnt, &dc) != 0)
		rc = 1;
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(user[s], ulen[s]);
		cred_free(pass[s], plen[s]);
	}
	cred_free(kept, klen);
	free(self);
	free(ownp);
	free(kernp);
	return (rc);
}

/*
 * swmtool world: a world added with the install's questions, or one
 * removed by its own credentials.  The world that opens -- the operator's --
 * gives the disk key, the boot image and the dom0's lines; rescue reaches no
 * other world.
 */
struct world_in {
	const char	*store, *fill, *repo, *own, *efi, *newfile;
	const char	*kernels;		/* the VM kernels (rescue's) */
	const char	*swmdata;		/* its gpu: the held GPUs' records */
	const char	*nics;			/* where its NICs are read; NULL none */
	const char	*unlock;		/* unlock_node */
	char		*user, *pass;		/* the opener's, wiped */
	struct timespec	 stamp;
	int		 crash;			/* SWM_CRASH, a test's */
	struct plan_held gpu;			/* the box's second GPU */
	/* place world's: its action, its place, the backup VM's tree. */
	const char	*act;			/* NULL: asked */
	const struct place_at *at;
	const char	*tree;
	int		 phrase;		/* opened by the phrase */
	const char	*wfile;		/* a test's world's file, no VM */
};

/* The keys world holds, in pages of their own: the opener's, then two. */
struct world_keys {
	struct keys_wrap	kw;
	uint8_t			master[1 + UPGRADE_SLOTS][KEYS_MASTER_LEN];
	uint8_t			disk[KEYS_DISK_KEY_LEN];
	uint8_t			wrap[KEYS_WRAP_WIRE_LEN];
	/* place world's: the world's file, its state, the keys it gives. */
	struct place_world_seen	ws;
	struct keys_world_state	st;
	uint8_t			body[KEYS_WORLD_BODY_LEN];
	uint8_t			pk[KEYS_PHRASE_KEY_LEN];
	uint8_t			home[KEYS_HOME_KEY_LEN];
	uint8_t			share[KEYS_SHARE_BLOB_LEN];
	uint8_t			cfg[KEYS_CONFIG_MAX];
};

/*
 * A world added: the plan keys of the opener's config c (its hostname,
 * network and hotplug) and the install's questions for one world, laid
 * out by appliance_worlds, each root filled in the jail, booting the
 * opener's image boot; its passwords; made by provision into this
 * install.  0, 1 refused (said), INSTALL_EXIT_UNWRITTEN a question gave
 * nothing, or -1.
 */
static int
world_add(struct world_in *in, int espfd, int sfd, struct world_keys *k,
    const struct keys_config *c, const struct upgrade_blob *boot)
{
	struct install_answer	 ans;
	struct appliance	*a = NULL;
	struct statvfs		 ev, sv;
	unsigned long long	 need, room;
	uint8_t			 m[KEYS_MASTER_LEN];
	char			*plan = NULL, *conf, path[64], lb[64];
	size_t			 plen = 0, i;
	int			 fd = -1, test, parsed = 0, hit, n, rc = -1;
	FILE			*f;

	if ((conf = strndup((const char *)c->f[KEYS_CONFIG_CONF],
	    c->len[KEYS_CONFIG_CONF])) == NULL)
		return (-1);
	if (!conf_networked(conf)) {
		warnx("world: world has no network (net_uplink or "
		    "dom0_net = dhcp), and an install lays no other");
		rc = 1;
		goto out;
	}
	/* The parser's required keys too: a world added lays no disk. */
	if ((f = open_memstream(&plan, &plen)) == NULL)
		goto out;
	fprintf(f, "base = dom0\nkeyboard = us\ndisk = only\ntimezone = UTC\n"
	    "network = dhcp\nrepo = %s\nhostname = %.*s\n"
	    "allow_hotplug = %s\npoints = %s\n", in->repo,
	    (int)c->len[KEYS_CONFIG_HOST], (const char *)c->f[KEYS_CONFIG_HOST],
	    strstr(conf, "\nallow_hotplug\t\t= 1\n") != NULL ? "yes" : "no",
	    strstr(conf, "\npoints\t\t\t= 0\n") != NULL ? "no" : "yes");
	/* A question that gave nothing: out its own way, nothing written. */
	if (plan_world(f, in->repo, &in->gpu) != 0) {
		(void)fclose(f);
		rc = INSTALL_EXIT_UNWRITTEN;
		goto out;
	}
	if (fclose(f) != 0)
		goto out;
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd =
	    memfd_create("world", MFD_CLOEXEC));
	if (fd < 0 || write(fd, plan, plen) != (ssize_t)plen) {
		warn("world: plan");
		goto out;
	}
	rc = answer_parse(path, &ans) != 0;
	(void)ftruncate(fd, 0);		/* it names the world's users */
	if (rc != 0)
		goto out;
	rc = -1;
	parsed = 1;
	/* Its language the box's (the plan's keyboard is no one's). */
	for (i = 0; i < ans.nworld; i++)
		if (ans.world[i].lang != NULL) {
			free(ans.world[i].lang);
			if ((ans.world[i].lang = strdup(conf_lang(conf, lb,
			    sizeof(lb)))) == NULL)
				goto out;
		}
	if ((a = calloc(1, sizeof(*a))) == NULL ||
	    (a->media.repo = strdup(in->own)) == NULL ||
	    (a->media.kernels = strdup(in->kernels)) == NULL) {
		warn("world");
		goto out;
	}
	a->diskfd = -1;
	a->media.image = boot->pt;
	a->media.imagelen = boot->ptlen;
	if (appliance_worlds(&ans, in->fill, "jail", a) != 0 ||
	    appliance_passwords(a, in->newfile, 0) != 0)
		goto out;
	/* A credential that opens a world already would boot that one. */
	for (i = 0; i < a->nslot; i++) {
		hit = keys_unwrap(&k->kw, a->user[i], a->pass[i], m) >= 0;
		explicit_bzero(m, sizeof(m));
		if (hit) {
			warnx("world: slot %zu: that username and password "
			    "open world already", i + 1);
			rc = 1;
			goto out;
		}
	}
	/* The ESP's room: each slot's two blobs, the world's two, the wrap. */
	need = a->nslot * (boot->ptlen + KEYS_CONFIG_MAX + 2ULL *
	    KEYS_BLOB_OVERHEAD) + 2 * (KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD) +
	    KEYS_WRAP_WIRE_LEN;
	if (fstatvfs(espfd, &ev) != 0 || fstatvfs(sfd, &sv) != 0) {
		warn("world: statvfs");
		goto out;
	}
	if ((room = (unsigned long long)ev.f_bavail * ev.f_frsize) < need) {
		warnx("world: ESP has %llu KiB free, world needs %llu",
		    room >> 10, need >> 10);
		rc = 1;
		goto out;
	}
	/* Thin, swmdata's size, as an install makes them. */
	for (i = 0; i < a->in.nimage; i++)
		a->image[i].bytes = (uint64_t)sv.f_blocks * sv.f_frsize /
		    PROVISION_SECTOR_BYTES * PROVISION_SECTOR_BYTES;
	a->in.release_pk = appliance_release_key(&test);
	a->in.esp = in->efi;
	a->in.wrap = &k->kw;
	a->in.disk = k->disk;
	a->in.storefd = sfd;
	a->in.crash_test = in->crash;
	/*
	 * The machine's NICs with no ROM image, read as an install reads
	 * them, approved for the world added, into swmdata's gpu when it is
	 * mounted here (provision writes them past keys.wrap); not mounted:
	 * none, said, each F9's at the world's first boot.  Another world's
	 * records are never read.
	 */
	if (dom0_mounted(in->swmdata) && in->nics != NULL) {
		if ((n = gpu_rom_nics(in->nics, a->nic,
		    GPU_ROM_NICS_MAX)) > 0) {
			a->in.nic = a->nic;
			a->in.nnic = (size_t)n;
		}
		a->in.swmdata_dir = in->swmdata;
	} else
		printf("world: swmdata is not mounted: NICs are F9's at "
		    "first boot\n");
	/* The firmware the opener's own config names: none, none. */
	if (c->len[KEYS_CONFIG_FW] == KEYS_CONFIG_FW_LEN)
		a->in.fw_dg = c->f[KEYS_CONFIG_FW];
	a->in.stamp = in->stamp;
	if (a->in.release_pk == NULL || provision(&a->in) != 0)
		goto out;
	printf("world: added; usernames boot it\n");
	rc = 0;
out:
	if (fd >= 0)
		(void)close(fd);
	if (plan != NULL) {
		explicit_bzero(plan, plen);
		free(plan);
	}
	explicit_bzero(conf, strlen(conf));
	free(conf);
	if (parsed)
		answer_free(&ans);
	if (a != NULL) {
		a->media.image = NULL;		/* boot's */
		appliance_free(a);
		free(a);
	}
	return (rc);
}

/* name under dirfd removed; one not there is gone already.  0, or -1. */
static int
unlink_said(int dirfd, const char *name, const char *what)
{
	if (unlinkat(dirfd, name, 0) == 0 || errno == ENOENT)
		return (0);
	warn("world: %s", what);
	return (-1);
}

/*
 * swmdata's gpu (doc/design-gpu-handoff.md, "The record") opened: its
 * fd; -1 none (no gpu there, or swmdata not open); -2 said.
 */
static int
gpu_dir_open(const char *swmdata, const char *unlock)
{
	int	fd, dfd;

	if (!swmdata_open(swmdata, unlock))
		return (-1);
	if ((fd = open(swmdata, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (dfd = openat(fd, SESSION_GPU_DIR, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (fd >= 0 && errno == ENOENT) {
			(void)close(fd);
			return (-1);
		}
		warn("%s/%s", swmdata, SESSION_GPU_DIR);
		if (fd >= 0)
			(void)close(fd);
		return (-2);
	}
	(void)close(fd);
	return (dfd);
}

/*
 * The records and notes of master's held GPUs in gfd (gpu_dir_open),
 * named into names from *nn on and listed in l->gpu.  Each is named by a
 * GPU's identity and the master, and a GPU may have left the box, so no
 * name is made: each file there that opens under master is the world's.
 * 0, or -1 said.
 */
static int
gpu_recs_named(int gfd, const uint8_t master[KEYS_MASTER_LEN],
    char names[][KEYS_BLOB_NAME_LEN + 1], size_t *nn,
    struct provision_names *l)
{
	struct dirent	*de;
	DIR		*d;
	uint8_t		*buf, *pt;
	size_t		 len, ptlen;
	int		 dfd, rc = 0;

	if ((dfd = fcntl(gfd, F_DUPFD_CLOEXEC, 0)) < 0 ||
	    (d = fdopendir(dfd)) == NULL) {
		warn("world: swmdata's %s", SESSION_GPU_DIR);
		if (dfd >= 0)
			(void)close(dfd);
		return (-1);
	}
	rewinddir(d);
	while (rc == 0 && (de = readdir(d)) != NULL) {
		if ((de->d_type != DT_REG && de->d_type != DT_UNKNOWN) ||
		    strlen(de->d_name) != KEYS_BLOB_NAME_LEN)
			continue;
		if ((buf = provision_read(dirfd(d), de->d_name, "GPU record",
		    KEYS_BLOB_OVERHEAD, GPU_ROM_NOTE_LEN + KEYS_BLOB_OVERHEAD,
		    &len)) == NULL)
			continue;	/* another's, or not a record */
		if (keys_blob_open(master, de->d_name, buf, len, &pt,
		    &ptlen) == 0) {
			if (*nn == PROVISION_NAMES_MAX ||
			    l->ngpu == PROVISION_NAMES_MAX) {
				warnx("world: more GPU records than %d",
				    PROVISION_NAMES_MAX);
				rc = -1;
			} else {
				(void)strlcpy(names[*nn], de->d_name,
				    sizeof(names[0]));
				l->gpu[l->ngpu++] = names[(*nn)++];
			}
		}
		explicit_bzero(buf, len);
		free(buf);
	}
	(void)closedir(d);
	return (rc);
}

/*
 * master's GPU records in swmdata's gpu removed (gpu_recs_named); swmdata
 * not open (the world removed from a stick): said, and they stay, sealed
 * under a master no slot holds now.  0, or -1.
 */
static int
gpu_recs_del(const char *swmdata, const char *unlock,
    const uint8_t master[KEYS_MASTER_LEN])
{
	static char		names[PROVISION_NAMES_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	struct provision_names	l;
	size_t			nn = 0, i;
	int			gfd, rc;

	memset(&l, 0, sizeof(l));
	if (!swmdata_open(swmdata, unlock)) {
		warnx("world: swmdata is not open: GPU records stay, "
		    "opened by nothing");
		return (0);
	}
	if ((gfd = gpu_dir_open(swmdata, unlock)) < 0)
		return (gfd == -1 ? 0 : -1);
	rc = gpu_recs_named(gfd, master, names, &nn, &l);
	for (i = 0; i < l.ngpu; i++)
		if (unlink_said(gfd, l.gpu[i], "GPU record of world") !=
		    0)
			rc = -1;
	(void)close(gfd);
	return (rc);
}

/* points_find's names: keys_point_name under the master swmtool opened. */
static int
add_point_name(const void *master, const char *label, const char *hour,
    char out[POINTS_NAME_LEN + 1])
{
	return (keys_point_name(master, label, hour, out));
}

/*
 * A session's directory in the store's tt/ removed: every file in it (its
 * points, anchor and record, and what a cut left), then it.  None: 0.  0,
 * or -1 said.
 */
static int
world_tt_del(int sfd, const char *dir)
{
	struct dirent	*de;
	DIR		*d;
	int		 tfd, dfd, rc = 0;

	if ((tfd = openat_beneath(sfd, POINTS_STORE_DIR, O_RDONLY |
	    O_DIRECTORY, 0, 0)) < 0)
		return (errno == ENOENT ? 0 : -1);
	if ((dfd = openat_beneath(tfd, dir, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0) {
		rc = errno == ENOENT ? 0 : -1;
		(void)close(tfd);
		return (rc);
	}
	if ((d = fdopendir(dfd)) == NULL) {
		(void)close(dfd);
		(void)close(tfd);
		return (-1);
	}
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0 &&
		    unlink_said(dirfd(d), de->d_name, "point of world") !=
		    0)
			rc = -1;
	(void)closedir(d);
	if (unlinkat(tfd, dir, AT_REMOVEDIR) != 0) {
		warn("world: points' directory stays");
		rc = -1;
	}
	(void)close(tfd);
	return (rc);
}

/*
 * The points of session sess's home label under master
 * (doc/design-libtt.md), removed: its session's directory, and what the
 * flat store of parts 1 and 2 still holds of it (each hour's name made
 * from the store's one time on, as the monitor made it; its anchor and
 * <anchor>.new).  0, or -1 said.
 */
static int
world_points_del(int sfd, const uint8_t *master, const char *sess,
    const char *label)
{
	static struct points_found	 f[POINTS_MAX];
	struct timespec			 one;
	char				 an[KEYS_POINT_NAME_LEN + 1];
	char				 an_new[KEYS_POINT_NAME_LEN + 8];
	char				 dir[POINTS_DIR_MAX + 1];
	time_t				 to = points_top(time(NULL));
	long				 n, i;
	int				 rc = 0;

	if (points_oldest(sfd, &one) != 0) {
		warnx("world: points not found: they stay");
		return (-1);
	}
	/* A page of POINTS_MAX at a time, older each: every point goes. */
	do {
		if ((n = points_find(sfd, add_point_name, master, label,
		    one.tv_sec, to, f, POINTS_MAX)) < 0) {
			warnx("world: points not found: they stay");
			return (-1);
		}
		for (i = 0; i < n; i++)
			if (unlink_said(sfd, f[i].name, "point of "
			    "world") != 0)
				rc = -1;
		if (n > 0)
			to = f[n - 1].hour - 3600;
	} while (n == POINTS_MAX);
	/* Its anchor, a whole home's clone, and one a cut left half moved. */
	if (keys_anchor_name(master, label, an) != 0 ||
	    snprintf(an_new, sizeof(an_new), "%s.new", an) >=
	    (int)sizeof(an_new) || unlink_said(sfd, an, "world's anchor") !=
	    0 || unlink_said(sfd, an_new, "world's anchor") != 0)
		rc = -1;
	if (keys_tt_dir(master, sess, dir) != 0 ||
	    world_tt_del(sfd, dir) != 0)
		rc = -1;
	return (rc);
}

/* The images a config names, each a session's home or root. */
struct world_imgs {
	char	lab[4 * SESSION_MAX][SESSION_IMAGE_LABEL_MAX + 1];
	char	sess[4 * SESSION_MAX][SESSION_NAME_MAX];
	char	uid[4 * SESSION_MAX][16];	/* session_uid[]: "" none */
	int	home[4 * SESSION_MAX];
	int	vm[4 * SESSION_MAX];		/* its session a VM */
	int	copy[4 * SESSION_MAX];		/* a copy on the place */
	size_t	n;
};

/* Image i of wi a root: its copies in its session's PLACE_ROOT_DIR. */
#define WORLD_IMG_ROOT(wi, i)	(!(wi)->home[i] && !(wi)->vm[i])


/*
 * conf's session_image[] and session_home[] lines' images added to wi:
 * each one's label, its session, its uid, and whether it is a home and
 * its session a VM.  0, or -1 said (more than wi holds).
 */
static int
world_images(const char *conf, struct world_imgs *wi)
{
	char		 img[PATH_MAX], *b;
	const char	*l, *v, *sel;
	size_t		 vl;

	for (l = conf; *l != '\0'; l = NEXT_LINE(l)) {
		if ((strncmp(l, "session_image[", 14) != 0 &&
		    strncmp(l, "session_home[", 13) != 0) ||
		    l[strcspn(l, "=\n")] != '=' || (v = line_val(l, &vl),
		    vl >= sizeof(img)))
			continue;
		if (wi->n == 4 * SESSION_MAX) {
			warnx("world: more images than %d", 4 * SESSION_MAX);
			return (-1);
		}
		memcpy(img, v, vl);
		img[vl] = '\0';
		if ((b = strrchr(img, '/')) == NULL ||
		    !session_image_label_valid(b + 1))
			continue;
		wi->home[wi->n] = l[8] == 'h';
		sel = l + (wi->home[wi->n] ? 13 : 14);
		(void)snprintf(wi->sess[wi->n], sizeof(wi->sess[0]), "%.*s",
		    (int)strcspn(sel, "]"), sel);
		if (conf_get(conf, "session_uid", wi->sess[wi->n], "", NULL,
		    wi->uid[wi->n], sizeof(wi->uid[0])) == NULL)
			wi->uid[wi->n][0] = '\0';
		(void)strlcpy(wi->lab[wi->n], b + 1, sizeof(wi->lab[0]));
		/* img is the label's no more: the isolation's word. */
		wi->vm[wi->n] = conf_get(conf, "session_isolation",
		    wi->sess[wi->n], "", NULL, img, sizeof(img)) != NULL &&
		    strcmp(img, "vm") == 0;
		wi->n++;
	}
	return (0);
}

/*
 * The blobs master's world held, gone: each slot's boot and config, the
 * disk and home keys on espfd; the kernel store and record on sfd.
 * Its share's blob stays (world_del's comment).  0, or -1 said.
 */
static int
world_blobs_del(int espfd, int sfd, const uint8_t *master,
    char *const user[UPGRADE_SLOTS], int n)
{
	static char			names[PROVISION_NAMES_MAX]
					    [KEYS_BLOB_NAME_LEN + 1];
	static struct provision_names	l;
	size_t				nn = 0, i;
	int				rc = 0;

	memset(&l, 0, sizeof(l));
	if (provision_world_names(master, (const char *const *)user,
	    (size_t)n, PROVISION_W_KERNELS, names, &nn, &l) != 0) {
		warnx("world: blobs' names");
		return (-1);
	}
	for (i = 0; i < l.nesp; i++)
		if (unlink_said(espfd, l.esp[i], "blob of world") != 0)
			rc = -1;
	for (i = 0; i < l.nstore; i++)
		if (unlink_said(sfd, l.store[i], "blob of world") != 0)
			rc = -1;
	return (rc);
}

/*
 * A world removed by its slots' credentials (from in->newfile or asked),
 * never the opener's: its slots out of keys.wrap first, the commit (*wrote
 * set); then its blobs on the ESP, each image its configs name, its
 * kernel store, its homes' points, and its held GPUs' records and notes
 * in swmdata (gpu_recs_del).  Its share, the image and the blob naming
 * it, stays (share data is never deleted) -- and is opened by
 * nothing: its key, sealed under the world's master, goes with the
 * world's slots.  0, 1 refused (said), or -1.
 */
static int
world_del(struct world_in *in, int espfd, int sfd, struct world_keys *k,
    int *wrote)
{
	struct upgrade_blob	 cfg;
	struct keys_config	 c;
	char			*user[UPGRADE_SLOTS] = { NULL, NULL };
	char			*pass[UPGRADE_SLOTS] = { NULL, NULL };
	static struct world_imgs wi;
	char			*conf = NULL;
	size_t			 ulen[UPGRADE_SLOTS] = { 0, 0 };
	size_t			 plen[UPGRADE_SLOTS] = { 0, 0 }, j;
	int			 n, ns, s, idx[UPGRADE_SLOTS];
	int			 renamed = 0, late = 0;
	int			 rc = 1;

	memset(&cfg, 0, sizeof(cfg));
	if ((n = creds("--new", in->newfile, 1, UPGRADE_SLOTS, user, ulen, pass,
	    plen)) < 0) {
		if (n == CREDS_UNASKED)
			rc = INSTALL_EXIT_UNWRITTEN;
		goto out;
	}
	for (s = 0; s < n; s++) {
		idx[s] = keys_unwrap(&k->kw, user[s], pass[s],
		    k->master[1 + s]);
		explicit_bzero(pass[s], strlen(pass[s]));
		if (idx[s] < 0) {
			warnx("slot %s: no world opens with that username and "
			    "password", slot_name[s]);
			goto out;
		}
	}
	if (n == UPGRADE_SLOTS && (idx[0] == idx[1] ||
	    timingsafe_bcmp(k->master[1], k->master[2], KEYS_MASTER_LEN) !=
	    0)) {
		warnx("A and B are not one world");
		goto out;
	}
	if (timingsafe_bcmp(k->master[0], k->master[1], KEYS_MASTER_LEN) ==
	    0) {
		warnx("world: world that opened is not removed");
		goto out;
	}
	/* Its images, each a line of a config names. */
	rc = -1;
	wi.n = 0;
	for (s = 0; s < n; s++) {
		if (blob_open(espfd, k->master[1], KEYS_BLOB_CONFIG, user[s],
		    s, KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg) != 0 ||
		    keys_config_parse(cfg.pt, cfg.ptlen, &c) != 0 ||
		    (conf = strndup((const char *)c.f[KEYS_CONFIG_CONF],
		    c.len[KEYS_CONFIG_CONF])) == NULL) {
			warnx("slot %s's config does not open", slot_name[s]);
			goto out;
		}
		blob_free(&cfg);
		if (s == 0 && (ns = conf_slots(conf)) != n) {
			warnx("world: slot A's config says %s slots: give each "
			    "of them", ns == 0 ? "no count of" : ns == 1 ?
			    "one" : "two");
			rc = 1;
			goto out;
		}
		if (world_images(conf, &wi) != 0)
			goto out;
		explicit_bzero(conf, strlen(conf));
		free(conf);
		conf = NULL;
	}
	/* Its slots out, the later first: keys.wrap written is the commit. */
	if (n == UPGRADE_SLOTS && idx[0] < idx[1]) {
		s = idx[0];
		idx[0] = idx[1];
		idx[1] = s;
	}
	for (s = 0; s < n; s++)
		(void)keys_slot_del(&k->kw, (unsigned int)idx[s]);
	if (keys_serialize(&k->kw, k->wrap, sizeof(k->wrap)) == 0 ||
	    provision_replace_at(espfd, PROVISION_WRAP_NAME, k->wrap,
	    KEYS_WRAP_WIRE_LEN, &renamed) != 0) {
		/* Past the rename the slots are gone: so do its files. */
		warnx("world: %s %s", PROVISION_WRAP_NAME, renamed ? "may not "
		    "be on disk yet; files go" : "is not written; "
		    "world is as it was");
		if (!renamed)
			goto out;
		late = 1;
	}
	*wrote = 1;
	/* Then what it held, which nothing opens now. */
	rc = late || world_blobs_del(espfd, sfd, k->master[1], user, n) != 0 ?
	    -1 : 0;
	for (j = 0; j < wi.n; j++)
		if (unlink_said(sfd, wi.lab[j], "image of world") != 0 ||
		    (wi.home[j] && world_points_del(sfd, k->master[1],
		    wi.sess[j], wi.lab[j]) != 0))
			rc = -1;
	if (gpu_recs_del(in->swmdata, in->unlock, k->master[1]) != 0)
		rc = -1;
	printf("world: removed%s\n", rc == 0 ? "" : "; some of files stay");
out:
	blob_free(&cfg);
	free(conf);
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(user[s], ulen[s]);
		cred_free(pass[s], plen[s]);
	}
	return (rc);
}

static int	world_restore(struct world_in *, int, int, struct world_keys *,
		    int, int *);

static int
world_on(int espfd, void *arg)
{
	static const char *const acts[] = { "add", "remove", NULL };
	struct world_in		*in = arg;
	struct world_keys	*k = NULL;
	struct upgrade_blob	 cfg, boot, disk;
	struct keys_config	 c;
	struct prov_sig		 sig;
	struct timespec		 ts[2];
	const char		*act;
	char			*asked = NULL;
	int			 sfd = -1, wrote = 0, rc = -1;
	int			 idx, gfd, r;

	memset(&cfg, 0, sizeof(cfg));
	memset(&boot, 0, sizeof(boot));
	memset(&disk, 0, sizeof(disk));
	/* Asked before a key is held. */
	if ((act = in->act) == NULL &&
	    (act = asked = ask_choice("World: add one, or remove one", acts,
	    "add")) == NULL) {
		rc = INSTALL_EXIT_UNWRITTEN;
		goto early;
	}
	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0 ||
	    provision_hold(&sig) != 0)
		goto early;
	if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", in->store);
		goto out;
	}
	if ((k = provision_pages(sizeof(*k), "world's keys")) == NULL ||
	    provision_wrap_read(espfd, "world", &k->kw) != 0)
		goto out;
	/* A change of worlds cut off before: done or undone first. */
	gfd = gpu_dir_open(in->swmdata, in->unlock);
	r = provision_reclaim(espfd, sfd, gfd);
	if (gfd >= 0)
		(void)close(gfd);
	switch (r) {
	case -1:
		goto out;
	case 1:
		wrote = 1;	/* files removed: every time one again */
		break;
	}
	if ((idx = keys_unwrap(&k->kw, in->user, in->pass, k->master[0])) <
	    0) {
		warnx("world: no world opens with that username and password");
		goto out;
	}
	/* A restore wraps the world's slots again under this password. */
	if (strcmp(act, "restore") != 0)
		explicit_bzero(in->pass, strlen(in->pass));
	if (strcmp(act, "restore") == 0)
		rc = world_restore(in, espfd, sfd, k, idx, &wrote);
	else if (strcmp(act, "remove") == 0)
		rc = world_del(in, espfd, sfd, k, &wrote);
	else if (blob_open(espfd, k->master[0], KEYS_BLOB_CONFIG, in->user,
	    UPGRADE_SLOTS, KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg) != 0 ||
	    keys_config_parse(cfg.pt, cfg.ptlen, &c) != 0 ||
	    disk_open(espfd, k->master[0], NULL, &disk) != 0 ||
	    blob_open(espfd, k->master[0], KEYS_BLOB_BOOT, in->user,
	    UPGRADE_SLOTS, KEYS_BOOT_BLOB_MAX, &boot) != 0)
		warnx("world: config, disk key or boot image does not open");
	else {
		memcpy(k->disk, disk.pt, sizeof(k->disk));
		blob_free(&disk);
		/* Blobs made, or made and removed; none at its questions. */
		if ((rc = world_add(in, espfd, sfd, k, &c, &boot)) !=
		    INSTALL_EXIT_UNWRITTEN)
			wrote = 1;
	}
	/*
	 * 3: a question gave nothing, and the run wrote nothing (a reclaim
	 * before it writes: then a failure).
	 */
	if (rc != 0 && (rc != INSTALL_EXIT_UNWRITTEN || wrote))
		rc = -1;
out:
	if (sfd >= 0 && wrote && session_store_stamp(sfd) != 0) {
		warnx("world: store's times are not one");
		rc = -1;
	}
	ts[0] = ts[1] = in->stamp;
	if (wrote && appliance_esp_close(espfd, ts, 0) != 0) {
		warnx("world: ESP's times or twin: not done");
		rc = -1;
	}
	if (sfd >= 0)
		(void)close(sfd);
	blob_free(&boot);
	blob_free(&disk);
	blob_free(&cfg);
	explicit_bzero(&c, sizeof(c));
	provision_pages_free(k, sizeof(*k));
	provision_release(&sig);
early:
	update_unlock(espfd);
	explicit_bzero(in->pass, strlen(in->pass));
	free(asked);
	return (rc);
}

int
cmd_world(int argc, char **argv)
{
	struct world_in	 in;
	char		 dev[UPGRADE_DEV_MAX];
	char		*user[UPGRADE_SLOTS] = { NULL, NULL };
	char		*pass[UPGRADE_SLOTS] = { NULL, NULL };
	const char	*passfile = NULL, *esp = NULL;
	char		*self = NULL;
	char		*ownp = NULL, *kernp = NULL;
	size_t		 ulen[UPGRADE_SLOTS] = { 0, 0 };
	size_t		 plen[UPGRADE_SLOTS] = { 0, 0 };
	int		 i, r, rc = 1;

	memset(&in, 0, sizeof(in));
	in.repo = INSTALL_REPO_DEFAULT;
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--passwords") == 0 && i + 1 < argc)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--new") == 0 && i + 1 < argc)
			in.newfile = argv[++i];
		else if (strcmp(argv[i], "--esp") == 0 && i + 1 < argc)
			esp = argv[++i];
		else if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc &&
		    answer_valid("repo", argv[i + 1]))
			in.repo = argv[++i];
		else {
			fprintf(stderr, "usage: swmtool world [--passwords "
			    "<file>] [--new <file>] [--esp <dev>] [--repo "
			    "<url>]\n");
			return (2);
		}
	}
	if (as_root("world", "it mounts ESP") != 0)
		return (1);
	if ((esp = esp_of("world", esp, dev, &in.efi)) == NULL)
		goto out;
	in.store = hook(esp, "SWM_STORE", SESSION_IMAGE_ROOT, "store is");
	in.swmdata = hook(esp, "SWM_SWMDATA", SESSION_SWMDATA_ROOT,
	    "swmdata mounts at");
	in.unlock = unlock_node(esp);
	if ((self = exe_near(NULL)) == NULL || (in.own = own_repo(esp, 0,
	    &ownp)) == NULL || (in.kernels = own_repo(esp, 1, &kernp)) == NULL)
		goto out;
	in.fill = hook(esp, "SWM_FILL", self, "images are filled by");
	in.nics = hook(esp, "SWM_SYS", "/sys",
	    "GPUs and NICs are read from");
	plan_gpu(in.nics, &in.gpu);
	/* A loop's ESP, a test's: its NICs SWM_SYS's alone, as an install's. */
	if (esp_is_loop(esp) && getenv("SWM_SYS") == NULL)
		in.nics = NULL;
	in.crash = crash_hook(esp);
	/* A question that gave nothing: nothing written, 3. */
	if ((r = creds("--passwords", passfile, 1, 1, user, ulen, pass,
	    plen)) < 0) {
		if (r == CREDS_UNASKED)
			rc = INSTALL_EXIT_UNWRITTEN;
		goto out;
	}
	in.user = user[0];
	in.pass = pass[0];
	if (provision_now(&in.stamp) != 0)
		goto out;
	if ((rc = run_exit(upgrade_mounted(esp, in.efi, world_on, &in))) != 0)
		goto out;
	rc = 0;
out:
	for (i = 0; i < UPGRADE_SLOTS; i++) {
		cred_free(user[i], ulen[i]);
		cred_free(pass[i], plen[i]);
	}
	free(self);
	free(ownp);
	free(kernp);
	return (rc);
}

/* swmtool add: packages into the user's slot's root, in place. */
#define ADD_CONF_MAX	256	/* past any root's path */
/* A world's roots: its own, and each session's. */
#define ADD_ROOTS_MAX	(1 + INSTALL_SESSIONS_MAX)
struct add_root {
	char		 img[ADD_CONF_MAX];
	char		 sess[SESSION_NAME_MAX];
	int		 empty;		/* update's: made anew (root_refill) */
	int		 fd;		/* flocked while it is mapped */
	char		 map[PROVISION_MAPNAME_MAX];
	char		 mnt[sizeof(PROVISION_MNT_TEMPLATE)];
};
/*
 * swmtool place's place: a USB disk (dev, its file system's path), or a
 * network target (kind KEYS_PLACE_NFS or _SMB, addr the record's, as
 * mon_place's mount_place reads it, path in it already), reached through
 * the user's NIC: tap, a tap of theirs, and ip, the VM's kernel ip= value.
 * An SMB target's account: user and pass.
 */
struct place_at {
	uint32_t	 kind;		/* KEYS_PLACE_* */
	const char	*dev, *path;	/* USB's */
	const char	*uuid;		/* its file system, "": its one */
	char		 addr[KEYS_PLACE_ADDR_MAX];	/* a network's */
	const char	*tap, *ip;
	char		*user, *pass;	/* SMB's, cred_keep's */
	size_t		 ulen, plen;
	const char	*vmlog;		/* the VM's console: --vmlog, or none */
	const char	*agent;		/* byol's ttd-place in place of the VM */
};
struct add_in {
	const char	*store, *xbps, *repo;
	const char	*own;		/* the worlds' repo, in the jail */
	const char	*sess;		/* add --session: its root, not the world's */
	char		*user, *pass;	/* the password wiped at its last use */
	char *const	*pkg;		/* npkg, then NULL */
	size_t		 npkg;
	int		 nvidia;	/* the nvidia set: its xbps config first */
	int		 lex, sfd;	/* the store */
	int		 open, rw;	/* swmtool open, --rw */
	int		 points;	/* swmtool points: the list */
	int		 share;		/* points --share: the share's */
	int		 root;		/* points --root: the session's root's */
	int		 place;		/* swmtool place: 'i'nit, 's'how, 'r'estore */
	const char	*hour;		/* place restore's */
	int		 remake;	/* restore --remake-homes */
	int		 phrase;	/* restore --phrase */
	/*
	 * home names an image whose key is its own, keys_data_key of its
	 * label under the world's master (a VM session's disk), not the
	 * world's home key.
	 */
	int		 derived;
	const char	*fill;		/* restore's image filler */
	/* restore's: the world's other sessions with a home of their own. */
	struct add_other {
		char	sess[SESSION_NAME_MAX];
		char	home[ADD_CONF_MAX];	/* "": a VM, no home */
		char	uid[16];
		int	copy;		/* a copy of it on the place */
	}		 other[4 * SESSION_MAX];
	size_t		 nother;
	const char	*esp, *tree;	/* place init's */
	const struct place_at *at;	/* place init's: the place */
	long		 ptn;		/* open --point's: swmtool points' row, 0 none */
	char		 pt[64];	/* its hour as the list says it, local */
	char		 ttdir[POINTS_DIR_MAX + 1];	/* the home's */
	char		 ptname[PATH_MAX];	/* its point, in the store */
	int		 update;	/* swmtool update: every package */
	int		 unlock;	/* swmtool unlock: swmdata */
	char		 fstab[KEYS_CONFIG_FSTAB_MAX + 1];	/* unlock's */
	struct dmcrypt	*dc;		/* update's unlock: closed by update */
	uint8_t		*keys;		/* open's: root's, then home's */
	char		 world[ADD_CONF_MAX], iso[ADD_CONF_MAX];
	char		 img[ADD_CONF_MAX], home[ADD_CONF_MAX];
	struct add_root	 r[ADD_ROOTS_MAX];	/* add's one; update's all */
	char		*conf;		/* update's dom0.conf */
	size_t		 nr;
	const char	*kernels;	/* update's: the release's VM kernels */
	struct add_root	 kr;		/* update's: the world's kernel store */
	/* update's: the world's NIC records for the new net VM kernel. */
	struct upgrade_nic	 nic[UPGRADE_NICS_MAX];
	size_t		 nnic;
	int		 gfd;		/* swmdata's gpu/, or -1 */
	const char	*sys;		/* the box's sysfs: its id */
};
/* The root's own xbps-install, its root /. */
#define ADD_XBPS	"/usr/bin/xbps-install"
/* All xbps-install keeps: what a package's files and scripts need. */
#define ADD_CAPS_KEEP	(1ULL << CAP_CHOWN | 1ULL << CAP_DAC_OVERRIDE | \
	1ULL << CAP_FOWNER | 1ULL << CAP_FSETID | 1ULL << CAP_KILL | \
	1ULL << CAP_SETUID | 1ULL << CAP_SETGID | 1ULL << CAP_SETFCAP | \
	1ULL << CAP_NET_BIND_SERVICE | 1ULL << CAP_AUDIT_WRITE)

static int
conf_any(const char *name, void *arg, char **emsg)
{
	return (0);
}

/*
 * The dom0.conf lexed twice: its world, then its isolation and root; for
 * update, each other root it names too (a session's: every root in the
 * config is the world's), after the world's own, each once.
 */
static int
conf_take(const char *name, const char *sel, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct add_in	*a = arg;
	char		*to = NULL;
	size_t		 i;

	if (a->lex == 0 && sel == NULL && strcmp(name, "session_default") == 0)
		to = a->world;
	else if (a->update && a->lex == 1 && sel != NULL &&
	    strcmp(sel, a->world) != 0 && strcmp(name, "session_image") == 0) {
		for (i = 1; i < a->nr; i++)
			if (strcmp(a->r[i].img, value) == 0)
				return (0);
		if (a->nr == ADD_ROOTS_MAX) {
			*emsg = strdup("more roots than world has");
			return (-1);
		}
		(void)strlcpy(a->r[a->nr].sess, sel, sizeof(a->r[0].sess));
		to = a->r[a->nr++].img;
	} else if (a->lex == 1 && sel != NULL && strcmp(sel, a->sess != NULL ?
	    a->sess : a->world) == 0)
		to = strcmp(name, "session_isolation") == 0 ? a->iso :
		    strcmp(name, "session_image") == 0 ? a->img :
		    strcmp(name, "session_home") == 0 ? a->home : NULL;
	else if (a->place == 'r' && a->lex == 1 && sel != NULL &&
	    (strcmp(name, "session_home") == 0 ||
	    strcmp(name, "session_uid") == 0)) {
		/* Restore's: the other sessions, their homes and uids. */
		struct add_other	*o;

		for (i = 0; i < a->nother && strcmp(a->other[i].sess, sel) != 0;
		    i++)
			;
		if (i == a->nother && (a->nother == sizeof(a->other) /
		    sizeof(a->other[0]) || strlcpy(a->other[a->nother].sess,
		    sel, sizeof(a->other[0].sess)) >=
		    sizeof(a->other[0].sess))) {
			*emsg = strdup("more sessions than world has");
			return (-1);
		}
		o = &a->other[i];
		if (i == a->nother)
			a->nother++;
		if (name[8] == 'h')
			to = o->home;
		else if (strlcpy(o->uid, value, sizeof(o->uid)) >=
		    sizeof(o->uid))
			o->uid[0] = '\0';
	}
	if (to != NULL && strlcpy(to, value, ADD_CONF_MAX) >= ADD_CONF_MAX)
		to[0] = '\0';
	return (0);
}

/* Every point of the session directory tfd, whatever its hour, gone. */
static int
points_all_gone(int tfd)
{
	struct points_found	*f;
	time_t			 to = POINTS_EVERY;
	long			 n, i;
	int			 rc = -1;

	if ((f = calloc(POINTS_MAX, sizeof(*f))) == NULL)
		return (-1);
	do {
		if ((n = points_list(tfd, to, f, POINTS_MAX)) < 0)
			goto out;
		for (i = 0; i < n; i++)
			if (unlinkat(tfd, f[i].name, 0) != 0 && errno != ENOENT)
				goto out;
		if (n > 0)
			to = f[n - 1].hour - 3600;
	} while (n == POINTS_MAX);
	rc = fsync(tfd);
out:
	free(f);
	return (rc);
}

/* A netdev's name, IFNAMSIZ's bound; a driver's, the link's last part. */
#define NIC_IFNAME_LEN		16
#define NIC_DRIVER_LEN		32

/* scandir's: a netdev, not . or .. */
static int
nic_netdev(const struct dirent *de)
{
	return (de->d_name[0] != '.');
}

/*
 * A NIC as F5 and the install name it, address and vendor:device, into
 * buf (UPGRADE_NIC_LABEL_LEN); then its netdev on the box under sys, the
 * first by name, if it has one; then its driver, unless it is held
 * (vfio-pci, pci-stub): a held card's driver names no card.
 */
static void
nic_label(const char *sys, const struct gpu_rom_id *id,
    char buf[UPGRADE_NIC_LABEL_LEN])
{
	struct dirent	**de = NULL;
	char		  p[PATH_MAX], ifn[NIC_IFNAME_LEN] = "";
	char		  drv[NIC_DRIVER_LEN];
	int		  i, n = -1;

	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/net", sys,
	    id->addr) < (int)sizeof(p))
		n = scandir(p, &de, nic_netdev, alphasort);
	if (n > 0)
		(void)strlcpy(ifn, de[0]->d_name, sizeof(ifn));
	for (i = 0; i < n; i++)
		free(de[i]);
	free(de);
	gpu_driver(sys, id->addr, drv, sizeof(drv));
	if (strcmp(drv, "vfio-pci") == 0 || strcmp(drv, "pci-stub") == 0)
		drv[0] = '\0';
	(void)snprintf(buf, UPGRADE_NIC_LABEL_LEN, "%s %04x:%04x%s%s%s%s",
	    id->addr, id->vendor, id->device, ifn[0] != '\0' ? " " : "", ifn,
	    drv[0] != '\0' ? " " : "", drv);
}

int
upgrade_nic_reseal(int gfd, const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t kernel[GPU_ROM_SHA], const uint8_t box[GPU_ROM_SHA],
    const char *sys, struct upgrade_nic *out, size_t max, size_t *n)
{
	struct gpu_nic_rec	 rec[UPGRADE_NICS_MAX];
	size_t			 i, got, more, left = 0;

	*n = 0;
	if (gpu_nic_rec_list(gfd, master, rec, UPGRADE_NICS_MAX, &got,
	    &more) != 0) {
		warnx("update: NIC records: unreadable");
		return (-1);
	}
	for (i = 0; i < got; i++) {
		/* Another box's (a disk moved), or already this kernel's. */
		if (memcmp(rec[i].box, box, GPU_ROM_SHA) != 0 ||
		    memcmp(rec[i].kernel, kernel, GPU_ROM_SHA) == 0)
			continue;
		if (*n == max) {
			left++;
			continue;
		}
		memcpy(rec[i].kernel, kernel, GPU_ROM_SHA);
		nic_label(sys, &rec[i].id, out[*n].label);
		if ((out[*n].len = gpu_nic_rec_seal(master, &rec[i],
		    out[*n].name, out[*n].env, sizeof(out[*n].env))) == 0) {
			warnx("update: NIC %s: not sealed", out[*n].label);
			explicit_bzero(rec, sizeof(rec));
			return (-1);
		}
		(*n)++;
	}
	explicit_bzero(rec, sizeof(rec));
	if (left + more > 0)
		warnx("NIC records: %zu not kept: F5", left + more);
	return (0);
}

int
upgrade_nic_put(int gfd, const struct upgrade_nic *nic, size_t n)
{
	size_t	i;
	int	renamed, rc = 0;

	for (i = 0; i < n; i++) {
		if (provision_replace_at(gfd, nic[i].name, nic[i].env,
		    nic[i].len, &renamed) != 0) {
			warnx("NIC %s: approval lost: F5", nic[i].label);
			rc = -1;
		}
	}
	if (n > 0 && fsync(gfd) != 0) {
		warn("update: swmdata/%s", SESSION_GPU_DIR);
		rc = -1;
	}
	return (rc);
}

/*
 * update's: each NIC record of the world, approved at install or in F5,
 * sealed again for the release's net VM kernel (kernels_flavor_sha) into
 * in->nic, its card, address, group and box as they were: written once
 * the kernels are laid (add_roots), so an update never asks the approval
 * again.  A release with no net VM kernel, or no GPU directory: none.
 * 0, or -1 said.
 */
static int
add_nics_on(struct add_in *in, const uint8_t *master)
{
	uint8_t	kernel[GPU_ROM_SHA], box[GPU_ROM_SHA];
	int	up;

	if (kernels_flavor_sha(in->kernels, "netvm", kernel) != 0)
		return (0);
	/* This box's records alone: a record binds its box. */
	if (gpu_box_ident(in->sys, box) != 0) {
		warnx("NIC records: no box identity: not kept");
		return (0);
	}
	if ((up = openat(in->sfd, "..", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (0);
	in->gfd = openat(up, SESSION_GPU_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC);
	(void)close(up);
	if (in->gfd < 0)
		return (0);
	return (upgrade_nic_reseal(in->gfd, master, kernel, box, in->sys,
	    in->nic, UPGRADE_NICS_MAX, &in->nnic));
}

/*
 * update's: the world's kernel store, named by its master, flocked, mapped
 * and mounted at in->kr, as a root is; made empty first on a world from
 * before the store (its blobs come with the lay).  0, or -1 said.
 */
static int
add_kernels_on(struct add_in *in, const uint8_t *master)
{
	struct statvfs	sv;
	char		*label = in->kr.img;

	if (keys_blob_name(master, KEYS_BLOB_KERNELS, NULL, label) != 0) {
		warnx("update: keys_blob_name");
		return (-1);
	}
	if ((in->kr.fd = openat(in->sfd, label, O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 && errno == ENOENT) {
		if (fstatvfs(in->sfd, &sv) != 0 || provision_image_make(in->sfd,
		    master, NULL, label, (uint64_t)sv.f_blocks * sv.f_frsize,
		    NULL) != 0)
			return (-1);
		in->kr.fd = openat(in->sfd, label, O_RDWR | O_NOFOLLOW |
		    O_CLOEXEC);
	}
	if (in->kr.fd < 0 || flock(in->kr.fd, LOCK_EX | LOCK_NB) != 0) {
		warn("update: kernel store: not in store, or in use");
		return (-1);
	}
	return (provision_image_open(in->kr.fd, master, label, in->kr.map,
	    in->kr.mnt));
}

/*
 * The world's home's session directory in the store (doc/design-libtt.md),
 * made when it is not there, its name into in->ttdir; the flat store of
 * parts 1 and 2 moved into it first, as the monitor moves it at the
 * home's add.  Its fd, or -1 said.
 */
static int
add_tt_dir(struct add_in *in, const uint8_t *master, const char *what)
{
	static struct points_found	 f[POINTS_MAX];
	struct timespec			 one;
	uint8_t				 m[KEYS_MASTER_LEN];
	char				 an[KEYS_POINT_NAME_LEN + 1];
	char				 name[KEYS_BLOB_NAME_LEN + 1];
	char				 rn[sizeof("root:") + PATH_MAX];
	const char			*label;
	int				 sfd, tfd = -1, dfd = -1;

	if (in->home[0] == '\0') {
		warnx("%s: world has no home, so no points", what);
		return (-1);
	}
	label = in->home + sizeof(SESSION_IMAGE_ROOT);
	/* A root's points are its label's (libtt's TT_ROOT_SLOT). */
	(void)snprintf(rn, sizeof(rn), "root:%s", label);
	if (keys_tt_dir(master, in->share ? POINTS_SHARE : in->root ? rn :
	    in->sess != NULL ? in->sess : in->world, in->ttdir) != 0) {
		warnx("%s: session's name makes no directory", what);
		return (-1);
	}
	if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || points_oldest(sfd, &one) != 0 ||
	    (mkdirat(sfd, POINTS_STORE_DIR, 0700) != 0 && errno != EEXIST) ||
	    (tfd = openat_beneath(sfd, POINTS_STORE_DIR, O_RDONLY |
	    O_DIRECTORY, 0, 0)) < 0 || (mkdirat(tfd, in->ttdir, 0700) != 0 &&
	    errno != EEXIST) || (dfd = openat_beneath(tfd, in->ttdir,
	    O_RDONLY | O_DIRECTORY, 0, 0)) < 0) {
		warn("%s: store", what);
		goto out;
	}
	/* The flat store's points and record were the home's alone. */
	if (in->share)
		goto out;
	if (keys_anchor_name(master, label, an) != 0 ||
	    points_move(sfd, dfd, add_point_name, master, label, an,
	    one.tv_sec, f, POINTS_MAX) < 0 ||
	    keys_blob_name(master, KEYS_BLOB_PLACE, NULL, name) != 0 ||
	    keys_tt_master(master, in->ttdir, m) != 0 ||
	    place_rec_move(sfd, name, master, dfd, m) < 0 ||
	    session_store_stamp(sfd) != 0)
		warnx("%s: flat points not all moved", what);
	explicit_bzero(m, sizeof(m));
out:
	if (tfd >= 0)
		(void)close(tfd);
	if (sfd >= 0)
		(void)close(sfd);
	return (dfd);
}

/* The world's home's points into f, newest first: their count, or -1 said. */
static long
add_points_find(struct add_in *in, const uint8_t *master,
    struct points_found *f, const char *what)
{
	long	n;
	int	dfd;

	if ((dfd = add_tt_dir(in, master, what)) < 0)
		return (-1);
	n = points_list(dfd, points_top(time(NULL)), f, POINTS_MAX);
	(void)close(dfd);
	if (n < 0)
		warn("%s: points", what);
	return (n);
}

/* A point's hour in local time, as swmtool points and open say it. */
static int
add_point_when(time_t hour, char *buf, size_t len)
{
	struct tm	tm;

	return (localtime_r(&hour, &tm) == NULL || strftime(buf, len,
	    "%a %Y-%m-%d %H:%M %Z", &tm) == 0 ? -1 : 0);
}

/*
 * swmtool points: the world's home's points, newest first, numbered as
 * open --point takes them, each in local time and its age; a VM
 * session's point its quiesce's word, "clean" or "crash-consistent"
 * (doc/design-points-later.md, A1).  0, or -1.
 */
static int
add_points(struct add_in *in, const uint8_t *master)
{
	static struct points_found	 f[POINTS_MAX];
	static const char *const	 qz[] = { "  crash-consistent", "  clean",
					    "  crash-consistent",
					    "" };
	char				 loc[64];
	time_t				 now = time(NULL);
	long				 n, i, age;
	int				 dfd, vm = in->sess != NULL &&
					    strcmp(in->iso, "vm") == 0;

	if ((dfd = add_tt_dir(in, master, "points")) < 0)
		return (-1);
	if ((n = points_list(dfd, points_top(time(NULL)), f, POINTS_MAX)) < 0) {
		warn("points: points");
		(void)close(dfd);
		return (-1);
	}
	if (n == 0)
		printf("no points\n");
	for (i = 0; i < n; i++) {
		if (add_point_when(f[i].hour, loc, sizeof(loc)) != 0) {
			(void)close(dfd);
			return (-1);
		}
		age = now > f[i].hour ? (long)(now - f[i].hour) / 3600 : 0;
		if (age < 48)
			printf("%4ld  %s  (%ld h ago)%s\n", i + 1, loc, age,
			    vm ? qz[points_qz_mark(dfd, f[i].name)] : "");
		else
			printf("%4ld  %s  (%ld days ago)%s\n", i + 1, loc,
			    age / 24, vm ? qz[points_qz_mark(dfd, f[i].name)] :
			    "");
	}
	(void)close(dfd);
	return (0);
}

/*
 * open --point's row, or points --back's (what, said): its hour from the
 * list, its name, its words in in->pt.  0, or -1 said.
 */
static int
add_point_at(struct add_in *in, const uint8_t *master, const char *what)
{
	static struct points_found	 f[POINTS_MAX];
	char				 h[POINTS_HOUR_LEN + 1];
	long				 n;

	if ((n = add_points_find(in, master, f, what)) < 0)
		return (-1);
	if (in->ptn > n) {
		warnx("%s: no point %ld: swmtool points lists %ld", what,
		    in->ptn, n);
		return (-1);
	}
	if (points_hour(f[in->ptn - 1].hour, h) != 0 ||
	    add_point_when(f[in->ptn - 1].hour, in->pt, sizeof(in->pt)) != 0 ||
	    snprintf(in->ptname, sizeof(in->ptname), "%s/%s/%s",
	    POINTS_STORE_DIR, in->ttdir, h) >= (int)sizeof(in->ptname)) {
		warnx("%s: point %ld's name", what, in->ptn);
		return (-1);
	}
	return (0);
}

/*
 * The home label's anchor gone, before the home is another: the
 * session's in tfd (POINTS_ANCHOR and its .new) and a flat one in the
 * store sfd not moved yet, synced, so a crash after it leaves no anchor
 * of another home beside the home and the next copy is whole.  what: the
 * verb, said.  0, or -1 said.
 */
static int
home_anchor_drop(const char *what, struct add_in *in, const uint8_t *master,
    int sfd, int tfd, const char *label)
{
	char	an[KEYS_POINT_NAME_LEN + 1];
	char	an_new[KEYS_POINT_NAME_LEN + sizeof(".new")];

	if (keys_anchor_name(master, label, an) != 0 ||
	    snprintf(an_new, sizeof(an_new), "%s.new", an) >=
	    (int)sizeof(an_new) ||
	    (unlinkat(tfd, POINTS_ANCHOR, 0) != 0 && errno != ENOENT) ||
	    (unlinkat(tfd, POINTS_ANCHOR ".new", 0) != 0 && errno != ENOENT) ||
	    (unlinkat(sfd, an, 0) != 0 && errno != ENOENT) ||
	    (unlinkat(sfd, an_new, 0) != 0 && errno != ENOENT) ||
	    fsync(tfd) != 0 || fsync(sfd) != 0) {
		warnx("%s: anchor", what);
		return (-1);
	}
	if (strcmp(hook(in->esp, "SWM_FAULT", "", "fault"),
	    "home-mid") == 0) {
		warnx("%s: test hook: stopped between anchor and "
		    "home", what);
		return (-1);
	}
	return (0);
}

/*
 * The file part, open as pfd, in the store sfd in place of the home
 * label (st its stat): the anchor first (home_anchor_drop), then part
 * takes the home's owner and mode, synced, renamed over it.  what: the
 * verb, said.  0, or -1 said, part gone.
 */
static int
home_put(const char *what, struct add_in *in, const uint8_t *master,
    int sfd, int tfd, const char *label, int pfd, const char *part,
    const struct stat *st)
{
	if (home_anchor_drop(what, in, master, sfd, tfd, label) != 0) {
		(void)unlinkat(sfd, part, 0);
		return (-1);
	}
	if (fchown(pfd, st->st_uid, st->st_gid) != 0 || fchmod(pfd,
	    st->st_mode & 07777) != 0 || fsync(pfd) != 0 || renameat(sfd, part,
	    sfd, label) != 0 || fsync(sfd) != 0) {
		warn("%s: home", what);
		(void)unlinkat(sfd, part, 0);
		return (-1);
	}
	return (0);
}

/*
 * points --share: the world's share in place of its home, its image's
 * label from its blob, its points in its own directory (POINTS_SHARE's,
 * as the monitor names it).  Its owners, groups and modes are inside the
 * image, so a rollback keeps every file's.  0, or -1 said.
 */
static int
add_share_home(struct add_in *in, const uint8_t *master)
{
	uint8_t	pt[KEYS_SHARE_BLOB_LEN];
	char	label[SESSION_IMAGE_LABEL_MAX + 1];
	int	sfd, rc;

	if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("points: store");
		return (-1);
	}
	rc = share_read(sfd, master, pt, label);
	(void)close(sfd);
	explicit_bzero(pt, sizeof(pt));
	if (rc != 1) {
		warnx("points: world has no share");
		return (-1);
	}
	(void)snprintf(in->home, sizeof(in->home), "%s/%s",
	    SESSION_IMAGE_ROOT, label);
	return (0);
}

/*
 * swmtool points --back n: the home rolled back to point n, in rescue,
 * the home unmapped (its flock).  Nothing is lost: the home as it is
 * becomes this hour's point, in place of one this hour had (points are
 * one an hour), and every other point stays, so a second --back 1 undoes
 * the first.  This hour's own point and the home trade places in one
 * rename (RENAME_EXCHANGE); an older point is cloned into the store
 * (FICLONE: no data copied), the home kept as this hour's point first,
 * the clone put in place of the home last (home_put).  The anchor goes
 * before the home changes either way.  A crash at any step leaves the
 * home whole, the old or the point's, every point there, and at most one
 * point more.  0, or -1 said.
 */
static int
add_rollback(struct add_in *in, const uint8_t *master)
{
	struct stat	 st;
	char		 h[POINTS_HOUR_LEN + 1], hp[POINTS_HOUR_LEN + 8];
	char		 part[PATH_MAX];
	const char	*label, *pt;
	int		 sfd = -1, tfd = -1, fd = -1, src = -1, pfd = -1;
	int		 kfd = -1, rc = -1;

	if (in->home[0] == '\0') {
		warnx("points: world has no home");
		return (-1);
	}
	label = in->home + sizeof(SESSION_IMAGE_ROOT);
	if (add_point_at(in, master, "points") != 0 ||
	    (tfd = add_tt_dir(in, master, "points")) < 0)
		goto out;
	pt = strrchr(in->ptname, '/') + 1;
	if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (fd = openat(sfd, label, O_RDONLY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || fstat(fd, &st) != 0 ||
	    flock(fd, LOCK_EX | LOCK_NB) != 0) {
		warn("points: home: not in store, or in use");
		goto out;
	}
	if ((src = openat_beneath(tfd, pt, O_RDONLY, 0, 0)) < 0 ||
	    points_hour(time(NULL), h) != 0) {
		warn("points: point %ld", in->ptn);
		goto out;
	}
	/* This hour's: it takes the home's owner, then the two trade. */
	if (strcmp(pt, h) == 0) {
		if (fchown(src, st.st_uid, st.st_gid) != 0 || fchmod(src,
		    st.st_mode & 07777) != 0 || fsync(src) != 0) {
			warn("points: point %ld", in->ptn);
			goto out;
		}
		if (home_anchor_drop("points", in, master, sfd, tfd,
		    label) != 0)
			goto out;
		if (syscall(SYS_renameat2, tfd, pt, sfd, label,
		    RENAME_EXCHANGE) != 0 || fsync(sfd) != 0 ||
		    fsync(tfd) != 0) {
			warn("points: home and point %ld", in->ptn);
			goto out;
		}
	} else {
		/* Older: cloned; the home this hour's; the clone the home. */
		if (points_open_part(label, part, sizeof(part)) != 0 ||
		    ((void)unlinkat(sfd, part, 0), (pfd = openat(sfd, part,
		    O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		    0600)) < 0) || ioctl(pfd, FICLONE, src) != 0) {
			warn("points: point %ld does not clone", in->ptn);
			if (pfd >= 0)
				(void)unlinkat(sfd, part, 0);
			goto out;
		}
		if (snprintf(hp, sizeof(hp), "%s.part", h) >= (int)sizeof(hp) ||
		    ((void)unlinkat(tfd, hp, 0), (kfd = openat(tfd, hp, O_RDWR |
		    O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) ||
		    ioctl(kfd, FICLONE, fd) != 0 || fsync(kfd) != 0 ||
		    renameat(tfd, hp, tfd, h) != 0 || fsync(tfd) != 0) {
			warn("points: home is not kept as point");
			if (kfd >= 0)
				(void)unlinkat(tfd, hp, 0);
			(void)unlinkat(sfd, part, 0);
			goto out;
		}
		if (home_put("points", in, master, sfd, tfd, label, pfd, part,
		    &st) != 0)
			goto out;
	}
	printf("points: %s is point %ld's, %s; %s as it was is "
	    "this hour's point, 1 in swmtool points\n", in->share ? "share" :
	    "home", in->ptn, in->pt, in->share ? "share" : "home");
	rc = 0;
out:
	if (kfd >= 0)
		(void)close(kfd);
	if (pfd >= 0)
		(void)close(pfd);
	if (src >= 0)
		(void)close(src);
	if (fd >= 0)
		(void)close(fd);
	if (sfd >= 0)
		(void)close(sfd);
	if (tfd >= 0)
		(void)close(tfd);
	return (rc);
}

static int	add_place(struct add_in *, int, const uint8_t *);
static int	image_make(int, const uint8_t *, const uint8_t *,
		    const char *, const char *const *);
static int	place_phrase_say(const uint8_t *);
static int	place_phrase_kept(int, const uint8_t *);
static int	add_close(const char *);

/*
 * update's root label empty: a file of no bytes (place world's, no copy
 * on the place), or none (a refill cut off after its unlink).  1 or 0.
 */
static int
root_empty(const struct add_in *in, const char *label)
{
	struct stat	sb;

	if (fstatat(in->sfd, label, &sb, AT_SYMLINK_NOFOLLOW) != 0)
		return (errno == ENOENT);
	return (sb.st_size == 0);
}

/*
 * update's empty root r (root_empty) made anew under its label as the
 * install makes a session's root, from the release (root_fill_argv: the
 * shell set, a VM's or a container's, the world's language); the
 * session's own packages, a VM's GPU drivers too, come back by swmtool
 * add.  Cut off, it is run again.  0, or -1 said.
 */
static int
root_refill(struct add_in *in, const uint8_t *master,
    const struct add_root *r, const char *label)
{
	const char	*fill[12];
	char		 iso[16], lb[64];
	int		 vm, rc;

	vm = conf_get(in->conf, "session_isolation", r->sess, "", NULL, iso,
	    sizeof(iso)) != NULL && strcmp(iso, "vm") == 0;
	printf("update-root: session %s's root is empty (no copy was "
	    "restored): made anew from the release\n", r->sess);
	/* The install's answers when none is given: the shell set alone. */
	root_fill_argv(fill, in->fill, in->repo, in->own, in->kernels,
	    r->sess, "shell", "", vm, conf_lang(in->conf, lb, sizeof(lb)));
	rc = (unlinkat(in->sfd, label, 0) != 0 && errno != ENOENT) ||
	    image_make(in->sfd, master, NULL, label, fill) != 0 ? -1 : 0;
	if (rc != 0)
		warnx("update-root: session %s's root is not made", r->sess);
	return (rc);
}

/*
 * Root k of in, label, flocked (as a session maps it: one in use is
 * refused) and mapped and mounted.  0, or -1 said.
 */
static int
root_take(struct add_in *in, const uint8_t *master, size_t k,
    const char *label)
{
	if ((in->r[k].fd = openat(in->sfd, label, O_RDWR | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || flock(in->r[k].fd, LOCK_EX | LOCK_NB) != 0) {
		if (in->nr > 1)
			warn("add: root %zu: not in store, or in use", k + 1);
		else
			warn("add: root: not in store, or in use");
		return (-1);
	}
	return (provision_image_open(in->r[k].fd, master, label,
	    in->r[k].map, in->r[k].mnt) != 0 ? -1 : 0);
}

/*
 * On the ESP, which it only reads: the world opened, its config read and
 * wiped, the username wiped; the root flocked (as a session maps it),
 * mapped and mounted into in, the master wiped.  0, or -1 said.
 */
static int
add_on(int espfd, void *arg)
{
	struct add_in		*in = arg;
	struct upgrade_blob	 cfg;
	struct keys_config	 c;
	struct keys_wrap	 kw;
	const char		*label = in->img + sizeof(SESSION_IMAGE_ROOT);
	uint8_t			*master;
	FILE			*fp;
	size_t			 k;
	int			 ok, rc = -1, sfd;

	memset(&cfg, 0, sizeof(cfg));
	if ((master = provision_pages(KEYS_MASTER_LEN, "world master")) ==
	    NULL || provision_wrap_read(espfd, "add", &kw) != 0)
		goto out;
	ok = keys_unwrap(&kw, in->user, in->pass, master) >= 0;
	/* place init wraps the place's header under it: wiped at out. */
	if (!in->place)
		explicit_bzero(in->pass, strlen(in->pass));
	explicit_bzero(&kw, sizeof(kw));
	if (!ok) {
		warnx("wrong username or password");
		goto out;
	}
	/*
	 * place phrase: the master's words, then the time they were shown
	 * into the world's record; nothing else of the world read.
	 */
	if (in->place == 'p') {
		if ((rc = place_phrase_say(master)) != 0)
			goto out;
		if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) < 0) {
			warn("place phrase: %s", in->store);
			rc = -1;
			goto out;
		}
		rc = place_phrase_kept(sfd, master);
		(void)close(sfd);
		goto out;
	}
	if (blob_open(espfd, master, KEYS_BLOB_CONFIG, in->user, UPGRADE_SLOTS,
	    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg) != 0 ||
	    keys_config_parse(cfg.pt, cfg.ptlen, &c) != 0) {
		warnx("config: unreadable");
		goto out;
	}
	/* unlock's: the world's dom0.fstab and the disk key. */
	if (in->unlock) {
		memcpy(in->fstab, c.f[KEYS_CONFIG_FSTAB],
		    c.len[KEYS_CONFIG_FSTAB]);
		in->fstab[c.len[KEYS_CONFIG_FSTAB]] = '\0';
		blob_free(&cfg);	/* the config's last use */
		if (disk_open(espfd, master, "unlock", &cfg) != 0)
			goto out;
		memcpy(in->keys, cfg.pt, KEYS_DISK_KEY_LEN);
		rc = 0;
		goto out;
	}
	in->nr = 1;		/* r[0], the world's own, filled below */
	for (in->lex = 0; in->lex < 2; in->lex++)
		if ((fp = fmemopen((void *)c.f[KEYS_CONFIG_CONF],
		    c.len[KEYS_CONFIG_CONF], "r")) == NULL || conf_lex(fp,
		    "dom0.conf", conf_any, conf_take, in) != 0)
			goto out;
	/*
	 * The config's and the username's last use.  A VM's root is a root
	 * as a container's: the same jail holds xbps to it, its home inside.
	 */
	/* But update's copy: an empty root's session read from it. */
	if (in->update && (in->conf = strndup((const char *)
	    c.f[KEYS_CONFIG_CONF], c.len[KEYS_CONFIG_CONF])) == NULL)
		goto out;
	blob_free(&cfg);
	explicit_bzero(in->user, strlen(in->user));
	if (in->sess != NULL && in->img[0] == '\0') {
		warnx("add: no session %s", in->sess);
		goto out;
	}
	(void)strlcpy(in->r[0].img, in->img, sizeof(in->r[0].img));
	(void)strlcpy(in->r[0].sess, in->sess != NULL ? in->sess : in->world,
	    sizeof(in->r[0].sess));
	for (k = 0; k < in->nr; k++)
		if (!session_image_path_valid(in->r[k].img))
			break;
	if (k < in->nr || (in->home[0] != '\0' &&
	    !session_image_path_valid(in->home))) {
		warnx("no root: refused");
		goto out;
	}
	/* A VM session's points are its disk's: it holds its home. */
	if ((in->points || in->place) && in->sess != NULL &&
	    in->home[0] == '\0' && strcmp(in->iso, "vm") == 0) {
		(void)strlcpy(in->home, in->img, sizeof(in->home));
		in->derived = 1;
	}
	/* A container's root: its image, under its own key, as a VM's disk. */
	if (in->root) {
		if (strcmp(in->iso, "vm") == 0) {
			warnx("points: VM session's root is disk: "
			    "points --session alone");
			goto out;
		}
		(void)strlcpy(in->home, in->img, sizeof(in->home));
		in->derived = 1;
	}
	if (in->points) {
		if (in->share && add_share_home(in, master) != 0)
			goto out;
		rc = in->ptn != 0 ? add_rollback(in, master) :
		    add_points(in, master);
		goto out;
	}
	if (in->place) {
		rc = add_place(in, espfd, master);
		goto out;
	}
	/*
	 * open --session: that session's root alone, a container's or a VM's,
	 * keyed as its world keys it (keys_data_key of its label); no home.
	 */
	if (in->open && in->sess != NULL)
		in->home[0] = '\0';
	/* open's keys: the root's from the master, the home's sealed. */
	if (in->open) {
		if (in->ptn != 0 && add_point_at(in, master, "open") != 0)
			goto out;
		if (keys_data_key(master, label, in->keys) != 0 ||
		    (in->home[0] != '\0' && (blob_open(espfd, master,
		    KEYS_BLOB_HOME, NULL, UPGRADE_SLOTS, KEYS_HOME_KEY_LEN +
		    KEYS_BLOB_OVERHEAD, &cfg) != 0 || cfg.ptlen !=
		    KEYS_HOME_KEY_LEN)))
			warnx("open: world's keys do not open");
		else
			rc = 0;
		if (rc == 0 && in->home[0] != '\0')
			memcpy(in->keys + KEYS_DATA_KEY_LEN, cfg.pt,
			    KEYS_HOME_KEY_LEN);
		goto out;
	}
	/*
	 * Every root flocked and mapped now, the master's last use: one in
	 * use (its session running) refuses them all before any changes.
	 */
	if ((in->sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("add: store");
		goto out;
	}
	for (k = 0; k < in->nr; k++) {
		label = in->r[k].img + sizeof(SESSION_IMAGE_ROOT);
		/* update's empty root: made anew below, once none is in use. */
		if (in->update && (in->r[k].empty = root_empty(in, label)))
			continue;
		if (root_take(in, master, k, label) != 0)
			goto out;
	}
	for (k = 0; k < in->nr; k++) {
		label = in->r[k].img + sizeof(SESSION_IMAGE_ROOT);
		if (!in->r[k].empty)
			continue;
		if (in->repo == NULL) {
			warnx("update-root: session %s's root is empty: give "
			    "--repo to make it anew", in->r[k].sess);
			goto out;
		}
		if (root_refill(in, master, &in->r[k], label) != 0 ||
		    root_take(in, master, k, label) != 0)
			goto out;
	}
	if (in->update && (add_kernels_on(in, master) != 0 ||
	    add_nics_on(in, master) != 0))
		goto out;
	rc = 0;
out:
	blob_free(&cfg);
	if (in->conf != NULL) {
		explicit_bzero(in->conf, strlen(in->conf));
		free(in->conf);
		in->conf = NULL;
	}
	provision_pages_free(master, KEYS_MASTER_LEN);
	explicit_bzero(in->pass, strlen(in->pass));
	return (rc);
}

/* The sandbox's /dev: these, as rescue has them. */
static const char *const	add_node[] = { "/dev/null", "/dev/zero",
    "/dev/random", "/dev/urandom" };

/* mnt and rel, one path, into p (PATH_MAX). */
static char *
add_at(char *p, const char *mnt, const char *rel)
{
	(void)snprintf(p, PATH_MAX, "%s%s", mnt, rel);
	return (p);
}

/* Where the worlds' repo is in add's jail, read-only. */
#define ADD_OWN_AT	"/.swmrepo"

/*
 * Pid 1 of its own: the root at mnt made /, and nothing of rescue left
 * in sight but its resolver, read-only, and own, the worlds' repo, when
 * there is one, read-only at ADD_OWN_AT (the caller removes the mount
 * point after); a fresh /dev of the four nodes sb (rescue's) and the fd
 * links; a read-only proc of this pid namespace's processes alone
 * (subset=pid); no /sys.  0, or -1.
 */
static int
add_jail(const char *mnt, const struct stat sb[4], const char *own)
{
	static const char *const	fdl[][2] = { { "/proc/self/fd",
	    "/dev/fd" }, { "/proc/self/fd/0", "/dev/stdin" },
	    { "/proc/self/fd/1", "/dev/stdout" },
	    { "/proc/self/fd/2", "/dev/stderr" } };
	static const char *const	dir[] = { "/etc", "/dev", "/proc" };
	struct stat			ds;
	char				p[PATH_MAX], q[PATH_MAX];
	int				i, fd, made, st = 0;

	/* Each a directory of the root's own, never a link out of it. */
	for (i = 0; i < 3; i++)
		if (lstat(add_at(p, mnt, dir[i]), &ds) != 0 ||
		    !S_ISDIR(ds.st_mode))
			return (-1);
	if ((fd = open(add_at(p, mnt, SESSION_RESOLV_PATH), O_WRONLY |
	    O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644)) < 0 || close(fd) != 0 ||
	    mount(SESSION_RESOLV_PATH, p, NULL, MS_BIND, NULL) != 0 ||
	    mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0 ||
	    mount("tmpfs", add_at(p, mnt, "/dev"), "tmpfs", MS_NOSUID |
	    MS_NOEXEC, "mode=0755") != 0 || mount("proc", add_at(p, mnt,
	    "/proc"), "proc", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    "subset=pid") != 0)
		return (-1);
	if (own != NULL && ((mkdir(add_at(p, mnt, ADD_OWN_AT), 0755) != 0 &&
	    errno != EEXIST) || lstat(p, &ds) != 0 || !S_ISDIR(ds.st_mode) ||
	    mount(own, p, NULL, MS_BIND, NULL) != 0 || mount(NULL, p, NULL,
	    MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) !=
	    0))
		return (-1);
	for (i = 0; i < 4; i++)
		st |= mknod(add_at(p, mnt, add_node[i]), S_IFCHR | 0666,
		    sb[i].st_rdev) | symlink(fdl[i][0], add_at(q, mnt,
		    fdl[i][1]));
	made = mkdir(add_at(p, mnt, "/.old_root"), 0700) == 0;
	if (st != 0 || syscall(SYS_pivot_root, mnt, p) != 0 ||
	    chdir("/") != 0 || umount2("/.old_root", MNT_DETACH) != 0 ||
	    (made && rmdir("/.old_root") != 0))
		return (-1);
	return (0);
}

/* A fill's jail root: rescue's tools read-only, the image at /target. */
static const char *const	jail_ro[] = { "/usr", "/opt",
    "/var/db/xbps/keys", "/etc/ssl" };
static const char *const	jail_ln[][2] = { { "usr/bin", "/bin" },
    { "usr/bin", "/sbin" }, { "usr/lib", "/lib" }, { "usr/lib", "/lib64" } };

/*
 * In jail, a tmpfs root of the tools in jail_ro, read-only, and of target,
 * the image a fill fills, at /target: a script that leaves xbps's chroot
 * finds rescue's tools and nothing else of it.  0, or -1.
 */
static int
jail_root(const char *jail, const char *target)
{
	static const char *const	dir[] = { "/etc", "/dev", "/proc",
	    "/target", "/tmp", "/var/cache/xbps" };
	char				p[PATH_MAX], q[PATH_MAX];
	size_t				i;

	if (mount("tmpfs", jail, "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=0755") != 0)
		return (-1);
	for (i = 0; i < sizeof(dir) / sizeof(dir[0]); i++)
		if (mkdirs(add_at(p, jail, dir[i]), 0755) != 0)
			return (-1);
	for (i = 0; i < sizeof(jail_ln) / sizeof(jail_ln[0]); i++)
		if (symlink(jail_ln[i][0], add_at(p, jail, jail_ln[i][1])) != 0)
			return (-1);
	for (i = 0; i < sizeof(jail_ro) / sizeof(jail_ro[0]); i++)
		if (mkdirs(add_at(p, jail, jail_ro[i]), 0755) != 0 ||
		    mount(jail_ro[i], p, NULL, MS_BIND | MS_REC, NULL) != 0 ||
		    mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY |
		    MS_NOSUID | MS_NODEV, NULL) != 0)
			return (-1);
	return (mount(target, add_at(q, jail, "/target"), NULL, MS_BIND,
	    NULL));
}

/*
 * av in its own mount and pid namespaces, run by their pid 1 in add_jail,
 * a session of its own (no controlling tty); no capability but keep, no
 * new privileges (session_caps).  root its root; with target, root is a
 * jail_root around target instead.  who says the sandbox's failure, what
 * av's.  0, or -1.
 */
static int
jail_exec(const char *root, const char *target, const char *own,
    const char *const *av, uint64_t keep, const char *who, const char *what)
{
	struct stat	 sb[4];
	size_t		 i;
	pid_t		 pid;
	int		 st = 0;

	if ((pid = fork()) == 0) {
		for (i = 0; i < 4; i++)
			st |= stat(add_node[i], &sb[i]);
		if (st != 0 || unshare(CLONE_NEWNS | CLONE_NEWPID) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    (pid = fork()) < 0) {
			warn("%s: sandbox", who);
			_exit(1);
		}
		if (pid > 0)
			_exit(waitpid(pid, &st, 0) == pid && WIFEXITED(st) ?
			    WEXITSTATUS(st) : 1);
		if ((target != NULL && jail_root(root, target) != 0) ||
		    add_jail(root, sb, own) != 0 ||
		    session_caps_drop_phase1(keep) != 0 ||
		    session_caps_drop_phase2(keep) != 0 || setsid() < 0) {
			warn("%s: sandbox", who);
			_exit(1);
		}
		_exit(run_tool(what, av, NULL) != 0);
	}
	if (pid < 0)
		warn("fork");
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * The root's own xbps-install how ("-Syu", or "-Sy": install alone) of
 * npkg packages (pkg, then NULL; none: every package), in jail_exec on
 * the root.  0, or -1.
 */
static int
add_xbps_run(struct add_in *in, const char *mnt, const char *how,
    char *const *pkg, size_t npkg)
{
	const char	**av;
	char		  at[PATH_MAX], nonfree[ADD_CONF_MAX];
	size_t		  n = 0;
	int		  rc;

	if ((av = calloc(npkg + 9, sizeof(*av))) == NULL) {
		warn("calloc");
		return (-1);
	}
	av[n++] = in->xbps;
	av[n++] = how;
	/*
	 * Ours, the agent and swmtool, from the worlds' repo, bound in:
	 * first, so no mirror's package of the same name stands in for it.
	 */
	av[n++] = "-R";
	av[n++] = ADD_OWN_AT;
	if (in->repo != NULL) {
		(void)snprintf(nonfree, sizeof(nonfree), "%s/nonfree", in->repo);
		av[n++] = "-R";
		av[n++] = in->repo;
		av[n++] = "-R";
		av[n++] = nonfree;
	}
	memcpy(av + n, pkg, (npkg + 1) * sizeof(*av));
	rc = jail_exec(mnt, NULL, in->own, av, ADD_CAPS_KEEP, "add",
	    "root: xbps-install");
	/* Its mount point: the jail's namespace and the bind are gone. */
	if ((size_t)snprintf(at, sizeof(at), "%s%s", mnt, ADD_OWN_AT) >=
	    sizeof(at) || (rmdir(at) != 0 && errno != ENOENT)) {
		warn("%s", at);
		rc = -1;
	}
	free(av);
	return (rc);
}

/*
 * ROOT_NVIDIA_IGNORE in the root at mnt, for a root filled before it was
 * every root's: the root's own directories, never a link out of it.  0, or
 * -1 said.
 */
static int
add_nvidia_conf(const char *mnt)
{
	const char	*conf = ROOT_NVIDIA_IGNORE;
	int		 root, fd = -1, rc = -1;

	if ((root = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) >= 0 && mkdir_beneath(root, "etc/xbps.d", 0755) == 0 &&
	    (fd = openat_beneath(root, "etc/xbps.d/" ROOT_NVIDIA_FILE,
	    O_WRONLY | O_CREAT | O_TRUNC, 0644, 0)) >= 0 &&
	    write_exact(fd, conf, strlen(conf), NULL) == 0)
		rc = 0;
	if (rc != 0)
		warn("root xbps config");
	if (fd >= 0)
		(void)close(fd);
	if (root >= 0)
		(void)close(root);
	return (rc);
}

/*
 * add's packages; update's every package, xbps first: xbps-install
 * refuses a system update while xbps itself has one.  Then every
 * package, named none, the user's own too: with names, -u updates the
 * named alone and pulls their dependencies new, which breaks an
 * installed package not named that holds the old one (as
 * dbus-libs-1.16.4_1 broke dbus-x11-1.16.2_2).  Then the
 * session essentials (answer_essentials, every root's at a fill), -Sy,
 * no -u: it installs the ones the root lacks and leaves the rest, all
 * current now, so a tool that joined the list after a world was
 * installed reaches it at the next update (else it does
 * not).
 * update's xbps said only when it fails: its words kept aside, then to
 * stderr.
 */
static int
add_xbps(struct add_in *in, const char *mnt)
{
	static char	 xbps[] = "xbps";
	char		*first[] = { xbps, NULL };
	char		 buf[4096];
	ssize_t		 r;
	size_t		 ne;
	int		 fd, rc;

	if (!in->update)
		return (in->nvidia && add_nvidia_conf(mnt) != 0 ? -1 :
		    add_xbps_run(in, mnt, "-Syu", in->pkg, in->npkg));
	if ((fd = memfd_create("xbps", MFD_CLOEXEC)) < 0) {
		warn("update: xbps's words");
		return (-1);
	}
	for (ne = 0; answer_essentials[ne] != NULL; ne++)
		;
	exec_log(fd);
	rc = add_xbps_run(in, mnt, "-Syu", first, 1) != 0 ||
	    add_xbps_run(in, mnt, "-Syu", in->pkg, 0) != 0 ||
	    add_xbps_run(in, mnt, "-Sy", (char *const *)answer_essentials,
	    ne) != 0 ? -1 : 0;
	exec_log(-1);
	if (rc != 0 && lseek(fd, 0, SEEK_SET) == 0) {
		(void)fflush(stdout);
		while ((r = read(fd, buf, sizeof(buf))) > 0)
			if (write(STDERR_FILENO, buf, (size_t)r) != r)
				break;
	}
	(void)close(fd);
	return (rc);
}

int
upgrade_fill_jail(const char *mnt, const char *const *av)
{
	char	jail[] = "/tmp/.swmjail.XXXXXX";
	int	rc;

	/* xbps chroots a package's scripts: SYS_CHROOT, kept only here. */
	if (mkdtemp(jail) == NULL) {
		warn("fill: jail");
		return (-1);
	}
	rc = jail_exec(jail, mnt, NULL, av,
	    ADD_CAPS_KEEP | 1ULL << CAP_SYS_CHROOT,
	    "fill", "fill");
	(void)rmdir(jail);
	return (rc);
}

/*
 * An open world's images: top/<part>, its node top/.<part>; the point,
 * open --point's, the home's at an hour, read-only.
 */
#define ADD_PARTS	4
static const char *const	add_part[ADD_PARTS] = { "root", "home",
    "point", "place" };
#define ADD_PLACE	3		/* swmtool place open's, not open's */
/* top, which is PATH_MAX, and beside it a part's name, its node's
 * dot-name or .store, the longest. */
#define ADD_PATH_MAX	(PATH_MAX + sizeof("/.store"))

/*
 * Part k of the world open at top closed: unmounted, never lazily (one
 * in use is said and stays), and unmapped, its flock with it.  0, or 1
 * said.
 */
static int
close_part(const char *top, int k)
{
	struct dmcrypt	 dc;
	struct stat	 sb, ds, ts;
	char		 d[ADD_PATH_MAX], s[PATH_MAX];
	ssize_t		 n = -1;
	int		 fd, here, seen;

	memset(&dc, 0, sizeof(dc));
	dc.img_fd = dc.loop_fd = -1;
	(void)snprintf(d, sizeof(d), "%s/%s", top, add_part[k]);
	(void)snprintf(dc.node, sizeof(dc.node), "%s/.%s", top, add_part[k]);
	if (lstat(dc.node, &sb) != 0) {
		(void)rmdir(d);
		return (0);
	}
	/*
	 * Open's own: a block node, mounted here or not at all.  A file
	 * system shut down (an I/O error, a crash's) answers stat with EIO,
	 * and only a mount there does: mounted here, so unmounted.
	 */
	(void)snprintf(s, sizeof(s), "/sys/dev/block/%u:%u/dm/name",
	    major(sb.st_rdev), minor(sb.st_rdev));
	if ((seen = stat(d, &ds) == 0))
		here = ds.st_dev == sb.st_rdev;
	else
		here = errno == EIO;
	if (S_ISBLK(sb.st_mode) && stat(top, &ts) == 0 && (here || (seen &&
	    ds.st_dev == ts.st_dev)) && (fd = open(s, O_RDONLY |
	    O_CLOEXEC)) >= 0) {
		n = read(fd, dc.name, sizeof(dc.name) - 1);
		(void)close(fd);
	}
	if (n <= 0 || (dc.name[n - 1] = '\0', strncmp(dc.name,
	    DMCRYPT_OPEN_PREFIX, 4)) != 0) {
		warnx("close: %s's node is not open's: it alone is "
		    "removed", add_part[k]);
		(void)unlink(dc.node);
		return (1);
	}
	if ((here && umount2(d, UMOUNT_NOFOLLOW) != 0) ||
	    dmcrypt_close(&dc) != 0 || rmdir(d) != 0) {
		warn("close: %s: in use", add_part[k]);
		return (1);
	}
	return (0);
}

/*
 * The world open at top closed (close_part, each part); the store
 * top/.store names given its one time.  0, or 1 said.
 */
static int
add_close(const char *top)
{
	char	d[ADD_PATH_MAX], s[PATH_MAX];
	ssize_t	n;
	int	k, fd, rc = 0;

	for (k = 0; k < ADD_PARTS; k++)
		rc |= close_part(top, k);
	(void)snprintf(d, sizeof(d), "%s/.store", top);
	if ((n = readlink(d, s, sizeof(s) - 1)) > 0 && (s[n] = '\0', fd =
	    open(s, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		rc |= session_store_stamp(fd) != 0;
		(void)close(fd);
	}
	if (rc == 0 && ((void)unlink(d), rmdir(top)) != 0)
		rc = 1;
	return (rc);
}

/*
 * swmtool open: in's world at top/{root,home}, read-only unless in->rw,
 * in rescue's namespace; mapped by dmcrypt_open, the loop holds the flock
 * while the mapping lives.  --point's at top/point under the home's key,
 * always read-only, its log replayed on a clone of it (points_clone), the
 * point itself never written, beside the home's UUID.  top/.store names
 * the store.  0, or 1 said.
 */
static int
add_open(struct add_in *in, const char *esp, const char *efi,
    const char *top)
{
	struct dmcrypt	 dc;
	const char	*img;
	char		 d[ADD_PATH_MAX], n[ADD_PATH_MAX];
	int		 k, pt, fd, ns, made, rc;

	if ((in->keys = provision_pages(2 * KEYS_DATA_KEY_LEN, "keys")) ==
	    NULL || (ns = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC)) < 0)
		return (1);
	/* The ESP read in a namespace of its own, then back to rescue's. */
	rc = upgrade_mounted(esp, efi, add_on, in) != 0 ||
	    setns(ns, CLONE_NEWNS) != 0;
	(void)close(ns);
	made = rc == 0 && ((void)mkdir("/mnt", 0755), mkdir(top, 0700)) == 0;
	if (rc == 0 && !made)
		warn("open: world is open already, or no /mnt");
	if (!made || (in->sfd = open(in->store, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		rc = 1;
	for (k = 0; rc == 0 && k < ADD_PARTS; k++) {
		pt = k == 2;
		if ((k == 1 && in->home[0] == '\0') ||
		    (pt && in->ptname[0] == '\0') || k == ADD_PLACE)
			continue;
		img = pt ? in->ptname : (k ? in->home : in->img) +
		    sizeof(SESSION_IMAGE_ROOT);
		(void)snprintf(d, sizeof(d), "%s/%s", top, add_part[k]);
		(void)snprintf(n, sizeof(n), "%s/.%s", top, add_part[k]);
		/*
		 * A point: a reflink clone of it mapped read-write, mounted
		 * read-only with its log replayed, the replay in
		 * the clone's blocks alone, the point never written; the
		 * clone unlinked once open, so the mapping holds the last of
		 * it and nothing stays after a crash.
		 */
		fd = pt ? points_clone(in->sfd, img) : openat(in->sfd, img,
		    O_RDWR | O_NOFOLLOW | O_CLOEXEC);
		if (pt && fd < 0 && errno == ENOENT) {
			warnx("open: no point %ld, of %s: swmtool points lists "
			    "them", in->ptn, in->pt);
			rc = 1;
		} else if (mkdir(d, 0755) != 0 || fd < 0 ||
		    dmcrypt_open(fd, in->keys + (k ? KEYS_DATA_KEY_LEN : 0),
		    KEYS_DATA_KEY_LEN, DMCRYPT_LUKS2_OFFSET_SECTORS, n,
		    DMCRYPT_OPEN_PREFIX, &dc) != 0 || mount(n, d, "xfs",
		    (in->rw && !pt ? 0 : MS_RDONLY) | MS_NOSUID | MS_NODEV, pt ?
		    "nouuid" : NULL) != 0) {
			warn("open: %s: in use, or does not open",
			    add_part[k]);
			rc = 1;
		}
	}
	(void)snprintf(d, sizeof(d), "%s/.store", top);
	if (rc == 0 && symlink(in->store, d) != 0)
		rc = 1;
	provision_pages_free(in->keys, 2 * KEYS_DATA_KEY_LEN);
	if (made && rc != 0)
		(void)add_close(top);
	else if (rc == 0)
		printf("world is open, read-%s, at %s%s%s\n", in->rw ?
		    "write" : "only", top, in->ptn != 0 ? "; point of " :
		    "", in->pt);
	return (rc);
}

/*
 * swmtool unlock, on the install stick: the world's swmdata line of its
 * dom0.fstab opened under the disk key and mounted as the dom0 mounts it,
 * in the stick's namespace, so every rescue command finds the store.  On
 * an installed box the monitor has it open: refused.  update's (in->dc)
 * stays in a namespace of its own, its mapping in *in->dc for update to
 * close.  0, or 1 said.
 */
static int
add_unlock(struct add_in *in, const char *esp, const char *efi)
{
	struct dom0_fstab_ent	 e;
	struct dmcrypt		 dc;
	const char		*mnt, *dev, *node = unlock_node(esp);
	char			 src[300], dir[PATH_MAX];
	char			 part[DOM0_BOOT_PART_LEN];
	FILE			*ff = NULL;
	int			 ns, fd, r, got = 0, rc;

	if ((in->keys = provision_pages(KEYS_DISK_KEY_LEN, "disk key")) ==
	    NULL)
		return (1);
	step_next("Unlocking swmdata");
	if ((ns = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC)) < 0) {
		provision_pages_free(in->keys, KEYS_DISK_KEY_LEN);
		return (1);
	}
	rc = upgrade_mounted(esp, efi, add_on, in) != 0 ||
	    (in->dc == NULL && setns(ns, CLONE_NEWNS) != 0);
	(void)close(ns);
	if (rc == 0 && (ff = fmemopen(in->fstab, strlen(in->fstab), "r")) ==
	    NULL)
		rc = 1;
	/* A refused line is passed over, as the monitor passes it. */
	while (rc == 0 && !got && (r = dom0_fstab_next(ff, &e)) != 0)
		got = r > 0 && e.crypt && strcmp(e.mnt, SESSION_SWMDATA_ROOT) ==
		    0;
	if (ff != NULL)
		(void)fclose(ff);
	explicit_bzero(in->fstab, sizeof(in->fstab));
	if (rc == 0 && !got) {
		warnx("unlock: fstab: no crypt line for %s",
		    SESSION_SWMDATA_ROOT);
		rc = 1;
	}
	mnt = hook(esp, "SWM_SWMDATA", SESSION_SWMDATA_ROOT, "swmdata mounts "
	    "at");
	(void)snprintf(e.mnt, sizeof(e.mnt), "%s", mnt);
	if (rc == 0 && swmdata_open(mnt, node)) {
		warnx("unlock: swmdata open already");
		rc = 1;
	}
	/*
	 * Its device by its label, on the ESP's disk: the installer lays
	 * them together, and the stick booted, so the ESP named is the boot
	 * partition the monitor would hold it to.  Another install's disk in
	 * the box carries a swmdata too.  A test's own by the hook.
	 */
	src[0] = '\0';
	if (rc == 0 && (dev = hook(esp, "SWM_SWMDATA_DEV", NULL,
	    "swmdata is")) != NULL)
		(void)snprintf(src, sizeof(src), "%s", dev);
	else if (rc == 0 && (snprintf(dir, sizeof(dir), "%s/%s",
	    UPGRADE_BLOCK, dev_base(esp)) >= (int)sizeof(dir) ||
	    sys_uevent(dir, "PARTUUID", part, sizeof(part)) != 0)) {
		warnx("unlock: %s: not GPT partition", esp);
		rc = 1;
	} else if (rc == 0 && dom0_fstab_resolve(&e, part, src,
	    sizeof(src)) != 0)
		src[0] = '\0';
	if (rc == 0 && (src[0] == '\0' ||
	    (fd = open(src, O_RDWR | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    dmcrypt_open(fd, in->keys, KEYS_DISK_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node,
	    DMCRYPT_OPEN_PREFIX, &dc) != 0)) {
		warnx("unlock: swmdata: does not open");
		rc = 1;
	}
	provision_pages_free(in->keys, KEYS_DISK_KEY_LEN);
	in->keys = NULL;
	if (rc == 0 && dom0_fstab_mount_one(&e, dc.node, "unlock") != 0) {
		(void)dmcrypt_close(&dc);
		rc = 1;
	}
	/* update's step said it; unlock's, session's, here. */
	if (rc == 0 && !step_on())
		printf("swmtool: swmdata: open at %s\n", mnt);
	else if (rc != 0)
		step_fail("swmdata not open");
	if (rc == 0 && in->dc != NULL)
		*in->dc = dc;
	return (rc);
}

/*
 * swmtool share join U S, part U S: session S of U's world in its share,
 * or out of it (no world shares with another;
 * each session in it only as asked, and no share's data is
 * ever deleted).  join makes the world's share when it has none; part
 * leaves the share and its data as they are.  verb its first letter.
 */
struct share_in {
	const char	*store, *sess;
	char		*user[UPGRADE_SLOTS], *pass[UPGRADE_SLOTS];
	size_t		 ulen[UPGRADE_SLOTS], plen[UPGRADE_SLOTS];
	int		 verb;
	struct timespec	 stamp;
};
/* In pages of their own: the world's keys, the share's, a conf. */
struct share_keys {
	struct upgrade_keys	w;
	uint8_t			pt[KEYS_SHARE_BLOB_LEN];
	char			conf[KEYS_CONFIG_CONF_MAX];
};
/*
 * c's dom0.conf with session sess in the share (join, = 1) or out of it
 * (= 0, as the compositor and the pin read it), built into out (conf the
 * text's room); the share's dir and group lines once a session is in it,
 * and kept after (its data is the world's).  *changed: whether it was not
 * so already -- a slot that is, as a join or part cut off between the
 * slots leaves one, is left as it is, and the other brought to it.  Its
 * length, 1 when unchanged; 0, said: sess no session of the world.
 */
static size_t
share_config(struct keys_config *c, const char *sess, int join, char *conf,
    uint8_t *out, int *changed)
{
	char	*t, *d = NULL, b[SESSION_PATH_MAX];
	size_t	 n, dl = 0;
	int	 dir;
	FILE	*f;

	if ((t = strndup((const char *)c->f[KEYS_CONFIG_CONF],
	    c->len[KEYS_CONFIG_CONF])) == NULL) {
		warn("share: config");
		return (0);
	}
	if (conf_get(t, "session_isolation", sess, "", NULL, b,
	    sizeof(b)) == NULL) {
		warnx("share: %s: no session of world", sess);
		n = 0;
		goto out;
	}
	n = 1;
	if ((*changed = (atoi(conf_get(t, "session_share", sess, "", "0", b,
	    sizeof(b))) != 0) != join) == 0)
		goto out;
	dir = conf_get(t, "share_dir", NULL, "", NULL, b, sizeof(b)) != NULL;
	if ((t = conf_edit(t, "session_share", sess, "", join ? "1" : "0")) !=
	    NULL && join && !dir) {
		/* The share's lines, as the install lays them. */
		if ((f = open_memstream(&d, &dl)) != NULL) {
			fputs(t, f);
			appliance_share_lines(f, NULL);
			if (fclose(f) != 0) {
				free(d);
				d = NULL;
			}
		}
		explicit_bzero(t, strlen(t));
		free(t);
		t = d;
	}
	if (t == NULL || (n = strlen(t)) >= KEYS_CONFIG_CONF_MAX) {
		warnx("share: config is not made");
		n = 0;
		goto out;
	}
	memcpy(conf, t, n);
	c->f[KEYS_CONFIG_CONF] = (uint8_t *)conf;
	c->len[KEYS_CONFIG_CONF] = n;
	if ((n = keys_config_build(c, out, KEYS_CONFIG_MAX)) == 0)
		warnx("share: config stub would refuse");
out:
	if (t != NULL) {
		explicit_bzero(t, strlen(t));
		free(t);
	}
	return (n);
}

/*
 * On the ESP, locked: the world opened, both its configs built (a
 * refused session refused before anything is made, and a session in it,
 * or out, in both already); a join to a world with no share makes it,
 * and its blob; then B's config, A's, each that changes.  Nothing is
 * removed.
 */
static int
share_on(int espfd, void *arg)
{
	struct share_in		*in = arg;
	struct share_keys	*k = NULL;
	struct upgrade_blob	 cfg[UPGRADE_SLOTS];
	struct keys_config	 c[UPGRADE_SLOTS];
	struct statvfs		 sv;
	struct timespec		 ts[2];
	uint8_t			*m;
	char			 lab[SESSION_IMAGE_LABEL_MAX + 1];
	char			*self = NULL, *label = NULL, gid[16];
	const char		*fill[] = { NULL, "fill", "share", gid, NULL };
	size_t			 n[UPGRADE_SLOTS];
	int			 ch[UPGRADE_SLOTS];
	int			 s, t, sfd = -1, wrote = 0, rc = -1;

	memset(cfg, 0, sizeof(cfg));
	ts[0] = ts[1] = in->stamp;
	(void)snprintf(gid, sizeof(gid), "%d", APPLIANCE_SHARE_GID);
	if (stamp_bad(&in->stamp) || update_lock(espfd) != 0)
		goto early;
	if ((k = provision_pages(sizeof(*k), "world's keys")) == NULL ||
	    (sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("share: store");
		goto out;
	}
	m = k->w.master[UPGRADE_A];
	if (world_open(espfd, (const char *const *)in->user, in->pass,
	    UPGRADE_SLOTS, &k->w) != 0 || configs_open(espfd, m,
	    (const char *const *)in->user, UPGRADE_SLOTS, cfg, c) != 0 ||
	    (s = share_read(sfd, m, k->pt, lab)) < 0) {
		warnx("share: world: refused");
		goto out;
	}
	if (!s && in->verb == 'p') {
		warnx("share: world has no share");
		goto out;
	}
	for (t = UPGRADE_A; t < UPGRADE_SLOTS; t++)
		if ((n[t] = share_config(&c[t], in->sess, in->verb == 'j',
		    k->conf, k->w.cfg[t], &ch[t])) == 0)
			goto out;
	if (!ch[UPGRADE_A] && !ch[UPGRADE_B]) {
		warnx(in->verb == 'j' ? "share: %s: in share already" :
		    "share: %s: not in share", in->sess);
		goto out;
	}
	/* The first join: the share made, a random key and name, thin. */
	if (!s && (keys_random(k->pt, KEYS_SHARE_KEY_LEN) != 0 ||
	    (label = label_new()) == NULL ||
	    (fill[0] = self = exe_near(NULL)) == NULL ||
	    fstatvfs(sfd, &sv) != 0 || provision_share(sfd, label,
	    (uint64_t)sv.f_blocks * sv.f_frsize, k->pt, fill) != 0)) {
		warnx("share: share is not made");
		goto out;
	}
	wrote = 1;
	if (!s && blob_write(sfd, m, KEYS_BLOB_SHARE, NULL, k->pt,
	    KEYS_SHARE_BLOB_LEN) != 0)
		goto said;
	for (t = UPGRADE_B; t >= UPGRADE_A; t--)
		if (ch[t] && blob_write(espfd, m, KEYS_BLOB_CONFIG,
		    in->user[t], k->w.cfg[t], n[t]) != 0)
			goto said;
	explicit_bzero(m, KEYS_MASTER_LEN);	/* its last use */
	rc = 0;
said:
	if (rc != 0)
		warnx("share: world is not written whole");
out:
	if ((wrote && appliance_esp_close(espfd, ts, 0) != 0) ||
	    (sfd >= 0 && session_store_stamp(sfd) != 0)) {
		warnx("share: ESP's times, twin or store's times: "
		    "not done");
		rc = -1;
	}
	if (sfd >= 0)
		(void)close(sfd);
	for (s = 0; s < UPGRADE_SLOTS; s++)
		blob_free(&cfg[s]);
	explicit_bzero(c, sizeof(c));
	provision_pages_free(k, sizeof(*k));
	free(self);
	free(label);
early:
	update_unlock(espfd);
	return (rc);
}

/*
 * share av (verb, user, session): the world's A (the user named) and B,
 * by the passwords file's lines or asked; then share_on.  0, or 1 said.
 */
static int
share_run(char *const *av, const char *passfile, const char *esp,
    const char *efi, const char *store)
{
	struct share_in	 in;
	struct prov_sig	 sig;
	char		*buf = NULL, *cur = NULL, *u, *p;
	int		 s, rc = 1;

	memset(&in, 0, sizeof(in));
	/* A world's sessions share with each other, put so from its rescue. */
	if (access(WIZARD_MEDIA_MARK, F_OK) == 0) {
		warnx("share: from install media, refused: world's "
		    "rescue puts sessions in share");
		return (1);
	}
	in.store = store;
	in.verb = av[0][0];
	in.sess = av[2];
	if ((passfile == NULL && !isatty(STDIN_FILENO)) || (passfile != NULL &&
	    (buf = cur = appliance_passfile("--passwords", passfile)) ==
	    NULL)) {
		if (passfile == NULL)
			warnx("no --passwords file, and no terminal to ask on");
		return (1);
	}
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		if (buf != NULL && (appliance_passline(&cur, &u, &p) <= 0 ||
		    (s == 0 && strcmp(u, av[1]) != 0))) {
			warnx("--passwords: no \"username password\" line of "
			    "slot %s", slot_name[s]);
			goto out;
		}
		if (buf == NULL)
			printf("Slot %s\n", slot_name[s]);
		if ((in.user[s] = s == 0 ? cred_keep(av[1], &in.ulen[s]) :
		    buf != NULL ? cred_keep(u, &in.ulen[s]) :
		    ask_keep(ask_secret, "Username", &in.ulen[s])) == NULL ||
		    (in.pass[s] = buf != NULL ? cred_keep(p, &in.plen[s]) :
		    ask_keep(ask_secret, "Password", &in.plen[s])) == NULL)
			goto out;
	}
	if (buf != NULL && appliance_passline(&cur, &u, &p) != 0)
		warnx("--passwords: more lines than credentials asked");
	else if (provision_now(&in.stamp) == 0 && provision_hold(&sig) == 0) {
		rc = upgrade_mounted(esp, efi, share_on, &in) != 0;
		provision_release(&sig);
	}
	if (rc == 0)
		printf("share: %s %s share at next boot; data "
		    "is kept\n", in.sess, in.verb == 'j' ? "in" : "out of");
out:
	appliance_passfile_free(buf);
	for (s = 0; s < UPGRADE_SLOTS; s++) {
		cred_free(in.user[s], in.ulen[s]);
		cred_free(in.pass[s], in.plen[s]);
	}
	return (rc);
}

/*
 * Rescue's root (its swmtool there, a package's) has the worlds' repo and
 * the VM kernels beside it replaced by in's, the ones this update laid
 * from, so the roots and kernel stores rescue makes take the same -- one
 * lost or half made is laid anew.  Another root: nothing.  0, or -1
 * said.
 */
static int
add_repo_refresh(struct add_in *in, const char *mnt)
{
	struct stat	sb;
	char		p[PATH_MAX];
	int		fd, rc;

	if ((size_t)snprintf(p, sizeof(p), "%s/%s/%s", mnt,
	    APPLIANCE_TOOL_DIR, APPLIANCE_TOOL) >= sizeof(p)) {
		warnx("%s: too long", mnt);
		return (-1);
	}
	if (lstat(p, &sb) != 0 || !S_ISREG(sb.st_mode))
		return (0);
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", mnt);
		return (-1);
	}
	rc = fill_repo_copy(fd, mnt, in->own, APPLIANCE_REPO_NAME) != 0 ||
	    fill_repo_copy(fd, mnt, in->kernels, APPLIANCE_KERNELS_NAME) != 0 ?
	    -1 : 0;
	(void)close(fd);
	return (rc);
}

/*
 * Every root add_on mapped, closed: plain, else detached; the store given
 * its one time.  0, or 1 said; a root left mapped ends swmtool.
 */
static int
add_close_roots(struct add_in *in)
{
	char		 dm[sizeof("/dev/mapper/") + PROVISION_MAPNAME_MAX];
	struct add_root	*r;
	size_t		 k;
	int		 rc = 0;

	/* Every root, then update's kernel store, r[nr]'s place. */
	for (k = 0; k <= in->nr; k++) {
		r = k < in->nr ? &in->r[k] : &in->kr;
		(void)snprintf(dm, sizeof(dm), "%s%s", r->map[0] != '\0' ?
		    "/dev/mapper/" : "", r->map);
		if (provision_image_close(r->mnt, r->map, 0) != 0 &&
		    provision_image_close(r->mnt, r->map, 1) != 0)
			rc = 1;
		if (r->map[0] != '\0' || access(dm, F_OK) == 0) {
			warnx("root: still mapped; reboot rescue before use");
			exit(1);
		}
		if (r->fd >= 0)
			(void)close(r->fd);
		r->fd = -1;
	}
	if (in->sfd >= 0 && session_store_stamp(in->sfd) != 0) {
		warnx("add: store times: not one");
		rc = 1;
	}
	if (in->sfd >= 0)
		(void)close(in->sfd);
	in->sfd = -1;
	return (rc);
}

/*
 * add's and update-root's roots: the ESP unmounted before xbps runs, the
 * root mapped, locked; every root mapped, then xbps in each, then each
 * closed.  0, or 1.
 */
static int
add_roots(struct add_in *in, const char *esp, const char *efi)
{
	struct prov_sig	sig;
	const char	*self;
	size_t		n;
	int		rc;

	/* update's (update-root's and update's): an empty root's filler. */
	if (in->update && ((self = exe_near(NULL)) == NULL ||
	    (in->fill = hook(esp, "SWM_FILL", self, "images are filled "
	    "by")) == NULL))
		return (1);
	if (provision_hold(&sig) != 0)
		return (1);
	/*
	 * update's VM kernels before its packages, each its step
	 * (ADD_ROOTS_STEPS): the world opened, its kernel store made when
	 * it has none, under the first.
	 */
	if (in->update)
		step_next("Updating VM kernels");
	rc = upgrade_mounted(esp, efi, add_on, in) != 0;
	if (rc != 0 && in->update)
		step_fail("world not open");
	if (rc == 0 && in->update) {
		rc = fill_kernels(in->kernels, in->kr.mnt, in->kr.fd) != 0;
		/* The kernels laid: the NICs' approvals bound to them. */
		if (rc == 0 && in->gfd >= 0)
			rc = upgrade_nic_put(in->gfd, in->nic, in->nnic) != 0;
		if (rc != 0)
			step_fail("kernel store");
	}
	if (in->update) {
		explicit_bzero(in->nic, sizeof(in->nic));
		if (in->gfd >= 0)
			(void)close(in->gfd);
		in->gfd = -1;
	}
	if (rc == 0 && in->update && in->nr > 1)
		step_next("Updating roots: %zu", in->nr);
	else if (rc == 0 && in->update)
		step_next("Updating root");
	for (n = 0; rc == 0 && n < in->nr; n++) {
		rc = add_xbps(in, in->r[n].mnt) != 0 ||
		    (in->update && add_repo_refresh(in, in->r[n].mnt) != 0);
		if (rc != 0 && in->update)
			step_fail("root %zu", n + 1);
	}
	if (add_close_roots(in) != 0)
		rc = 1;
	provision_release(&sig);
	return (rc);
}

/*
 * swmtool update's roots, after its boot image: update-root's, the world
 * user and pass open (kept as cred_keep keeps them, the originals wiped),
 * with the worlds' repo own, the VM kernels kernels and repo.  With dc,
 * before the boot image: swmdata opened by them as swmtool unlock opens
 * it, on the ESP's disk, its mapping in *dc for update to close.  0, or
 * 1, said.
 */
static int
update_roots(const char *esp, const char *efi, const char *own,
    const char *kernels, const char *repo, char *user, char *pass,
    struct dmcrypt *dc)
{
	static char *const	 none[] = { NULL };
	struct add_in		 in;
	struct prov_sig		 sig;
	size_t			 ulen = 0, plen = 0;
	int			 n, rc = 1, unlock = dc != NULL;

	memset(&in, 0, sizeof(in));
	in.sfd = -1;
	for (n = 0; n < ADD_ROOTS_MAX; n++)
		in.r[n].fd = -1;
	in.kr.fd = -1;
	in.gfd = -1;
	in.update = 1;
	in.sys = hook(esp, "SWM_SYS", "/sys", "box is read from");
	in.unlock = unlock;
	in.dc = dc;
	in.pkg = none;
	in.own = own;
	in.kernels = kernels;
	in.repo = repo;
	in.xbps = hook(esp, "SWM_XBPS", ADD_XBPS, "xbps-install is");
	if (!unlock && (in.store = store_on(esp)) == NULL)
		return (1);
	if ((in.user = cred_keep(user, &ulen)) != NULL &&
	    (in.pass = cred_keep(pass, &plen)) != NULL && unlock &&
	    provision_hold(&sig) == 0) {
		rc = add_unlock(&in, esp, efi);
		provision_release(&sig);
	} else if (in.pass != NULL && !unlock)
		rc = add_roots(&in, esp, efi);
	cred_free(in.user, ulen);
	cred_free(in.pass, plen);
	return (rc);
}

/* byol's config, under its root, and the most of it read. */
#define BYOL_CONF	"etc/scrotwmos/swm-wl.conf"
#define BYOL_CONF_MAX	(1 << 20)

/* The whole of target's BYOL_CONF, NUL after it; NULL said. */
static char *
byol_conf_read(const char *target)
{
	char	*buf;
	ssize_t	 r = 0;
	size_t	 len = 0;
	int	 root, fd = -1;

	if ((buf = malloc(BYOL_CONF_MAX + 1)) == NULL) {
		warn("malloc");
		return (NULL);
	}
	if ((root = open(target, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) >= 0 && (fd = openat_beneath(root, BYOL_CONF,
	    O_RDONLY, 0, 0)) >= 0)
		while (len <= BYOL_CONF_MAX && (r = read(fd, buf + len,
		    BYOL_CONF_MAX + 1 - len)) > 0)
			len += (size_t)r;
	if (root < 0 || fd < 0 || r < 0 || len > BYOL_CONF_MAX) {
		warn("byol: /%s", BYOL_CONF);
		free(buf);
		buf = NULL;
	} else
		buf[len] = '\0';
	if (fd >= 0)
		(void)close(fd);
	if (root >= 0)
		(void)close(root);
	return (buf);
}

/*
 * Session nm's root (vm: a VM's disk, else a container's directory) at
 * the place the install gives it, under target, into at (PATH_MAX): 0, or
 * -1 when conf names another place or there is none there.
 */
static int
byol_root_at(const char *conf, const char *target, const char *nm, int vm,
    char *at)
{
	struct stat	 sb;
	char		 b[PATH_MAX], want[PATH_MAX];
	const char	*path;
	int		 n;

	(void)snprintf(want, sizeof(want), vm ? INSTALL_BYOL_DATA
	    "/vm/%s.img" : SESSION_ROOTS_ROOT "/%s", nm);
	path = conf_get(conf, vm ? "session_disk" : "session_rootfs", nm, "",
	    "", b, sizeof(b));
	n = snprintf(at, PATH_MAX, "%s%s", target, want);
	return (strcmp(path, want) != 0 || n < 0 || n >= PATH_MAX ||
	    lstat(at, &sb) != 0 || (vm ? !S_ISREG(sb.st_mode) :
	    !S_ISDIR(sb.st_mode)) ? -1 : 0);
}

/*
 * Session nm's root at (byol_root_at) mounted at target/mnt, as a world's
 * root (the jail pivots to it), its packages by its own xbps (add_xbps,
 * each in its jail, own the worlds' repo first): with pkg NULL every
 * package, update's, else the npkg of pkg.  0, 1 said, or -1 said: still
 * mounted.
 */
static int
byol_root_xbps(const char *esp, const char *target, const char *own,
    const char *nm, int vm, const char *at, char *const *pkg, size_t npkg)
{
	static char *const	 none[] = { NULL };
	struct add_in		 in;
	char			 mnt[PATH_MAX];
	const char		*av[6];
	int			 i, rc = 0;

	(void)snprintf(mnt, sizeof(mnt), "%s/mnt", target);
	av[0] = "mount";
	av[1] = "-o";
	av[2] = vm ? "loop,nodev,nosuid" : "bind,nodev,nosuid";
	av[3] = at;
	av[4] = mnt;
	av[5] = NULL;
	if ((mkdir(mnt, 0755) != 0 && errno != EEXIST) ||
	    run_tool("mount session root", av, NULL) != 0) {
		warnx("SESSION %s: root not mounted", nm);
		return (1);
	}
	memset(&in, 0, sizeof(in));
	in.sfd = -1;
	for (i = 0; i < ADD_ROOTS_MAX; i++)
		in.r[i].fd = -1;
	in.kr.fd = -1;
	in.gfd = -1;
	in.update = pkg == NULL;
	in.pkg = pkg == NULL ? none : pkg;
	in.npkg = npkg;
	in.own = own;
	in.xbps = hook(esp, "SWM_XBPS", ADD_XBPS, "xbps-install is");
	if (add_xbps(&in, mnt) != 0) {
		warnx("SESSION %s: not updated", nm);
		rc = 1;
	}
	av[0] = "umount";
	av[1] = mnt;
	av[2] = NULL;
	for (i = 0; i < 10 && run_tool("unmount session root", av,
	    NULL) != 0; i++)
		(void)usleep(300000);
	if (i == 10) {
		warnx("SESSION %s: root still mounted", nm);
		rc = -1;
	}
	return (rc);
}

/*
 * byol's sessions' roots, as update-root updates a world's: each session
 * of target's config at the place the install gives it (byol_root_at),
 * every package (byol_root_xbps).  A root elsewhere is the user's:
 * said and left.  Every root tried.  0, or 1 said.
 */
static int
byol_roots(const char *esp, const char *target, const char *own)
{
	char		 nm[64], iso[16], at[PATH_MAX];
	char		*conf, *l;
	int		 r, rc = 0;

	if ((conf = byol_conf_read(target)) == NULL)
		return (1);
	for (l = conf; *l != '\0'; l = NEXT_LINE(l)) {
		if (sscanf(l, "session_isolation[%63[^]]] = %15s", nm, iso) !=
		    2 || !session_name_valid(nm))
			continue;
		if (byol_root_at(conf, target, nm, strcmp(iso, "vm") == 0,
		    at) != 0) {
			printf("SESSION %s: root not at %s, skipped\n", nm,
			    at + strlen(target));
			continue;
		}
		if ((r = byol_root_xbps(esp, target, own, nm, strcmp(iso,
		    "vm") == 0, at, NULL, 0)) != 0)
			rc = 1;
		if (r < 0)
			break;
	}
	free(conf);
	return (rc);
}

/*
 * swmtool session on byol (doc/design-byol-sessions.md): the sessions'
 * lines of the root's BYOL_CONF changed in place, every other kept, and
 * a new session's root built as the install builds it (plan_byol_sessions).
 * The pure halves first, the tests'.
 */

/* A menu's words a session name would shadow. */
static const char *const	byol_words[] = { "add", "done", NULL };

const char *
byol_session_bad(const char *conf, const char *name, unsigned int ws)
{
	const char	*l;
	char		 probe[96];
	unsigned int	 used = 0, w;
	size_t		 i;
	int		 n;

	if (name != NULL) {
		if (!answer_valid_world_name(name))
			return ("host, or not [a-z][a-z0-9-] up to 16");
		(void)snprintf(probe, sizeof(probe), "session_isolation[%s]",
		    name);
		for (i = 0; byol_words[i] != NULL; i++)
			if (strcmp(name, byol_words[i]) == 0)
				return ("taken");
		for (l = conf; *l != '\0'; l = NEXT_LINE(l))
			if (strncmp(l, probe, strlen(probe)) == 0)
				return ("taken");
		return (NULL);
	}
	if (ws != 0) {
		for (l = conf; *l != '\0'; l = NEXT_LINE(l))
			if (sscanf(l, "workspace_session[%u]", &w) == 1 &&
			    w >= 1 && w <= INSTALL_WS_MAX)
				used |= 1U << (w - 1);
		if ((ws & used) != 0)
			return ("taken");
		if ((ws | used) == (1U << INSTALL_WS_MAX) - 1)
			return ("none left for host");
		return (NULL);
	}
	(void)uid_top(conf, &n);
	if (n >= INSTALL_BYOL_SESSIONS_MAX)
		return ("full");
	if (APPLIANCE_SESSION_UID + uid_top(conf, NULL) + 1 >=
	    APPLIANCE_SHARE_GID)
		return ("uids spent");
	return (NULL);
}

char *
byol_session_add(char *conf, const struct install_session *s,
    const char *lang, int *up)
{
	char	*out = NULL, b[16];
	size_t	 olen;
	FILE	*f;
	int	 n, u, slot, c = 0;

	/* Past every uid given: none given yet, the install's first. */
	u = uid_top(conf, &n);
	u = n == 0 && conf_get(conf, UID_TOP, NULL, "", NULL, b,
	    sizeof(b)) == NULL ? 0 : u + 1;
	/* The first color no session has, the slots' in turn. */
	for (slot = 0; slot < 2; slot++) {
		for (c = 0; c < 1 + INSTALL_SESSIONS_MAX; c++)
			if (!color_taken(conf, appliance_color(slot, c)))
				break;
		if (c < 1 + INSTALL_SESSIONS_MAX)
			break;
	}
	if (slot == 2)
		slot = c = 0;
	if ((f = open_memstream(&out, &olen)) == NULL) {
		free(conf);
		return (NULL);
	}
	fputs(conf, f);
	appliance_byol_session(f, s, u, slot, c, lang);
	if (strcmp(s->share, "yes") == 0 && strstr(conf, "\nshare_dir") ==
	    NULL)
		appliance_share_lines(f, NULL);
	free(conf);
	if (fclose(f) != 0) {
		free(out);
		return (NULL);
	}
	*up = u;
	return (uid_top_set(out, u));
}

char *
byol_session_set(char *conf, const char *name, const char *what,
    const char *val)
{
	char	*out = NULL;
	size_t	 olen;
	FILE	*f;

	if (strcmp(what, "network") == 0)
		return (conf_edit(conf, "session_net", name, "", val));
	if (strcmp(val, "yes") != 0)
		return (conf_edit(conf, "session_share", name, "", NULL));
	if ((conf = conf_edit(conf, "session_share", name, "", "1")) == NULL ||
	    strstr(conf, "\nshare_dir") != NULL)
		return (conf);
	if ((f = open_memstream(&out, &olen)) == NULL) {
		free(conf);
		return (NULL);
	}
	fputs(conf, f);
	appliance_share_lines(f, NULL);
	free(conf);
	if (fclose(f) != 0) {
		free(out);
		return (NULL);
	}
	return (out);
}

char *
byol_session_del(char *conf, const char *name)
{
	/* Its uid kept as given: never again. */
	if ((conf = uid_top_set(conf, uid_top(conf, NULL))) == NULL)
		return (NULL);
	return (conf_edit(conf, NULL, name, NULL, NULL));
}

const char *
byol_session_kept(const char *target, const char *name, char *out,
    size_t cap)
{
	static const char *const	 kinds[] = { "container", "vm" };
	struct install_session		 s;
	struct stat			 sb;
	char				 p[3][PATH_MAX];
	size_t				 i, k;

	memset(&s, 0, sizeof(s));
	s.name = (char *)name;
	for (k = 0; k < 2; k++) {
		s.kind = (char *)kinds[k];
		plan_byol_paths(&s, p[0], p[1], sizeof(p[0]));
		for (i = 0; i < 2; i++) {
			if (p[i][0] == '\0')
				continue;
			(void)snprintf(out, cap, "%s%s", target, p[i]);
			if (lstat(out, &sb) == 0)
				return (out + strlen(target));
		}
	}
	return (NULL);
}

int
byol_session_running(const char *cgroot, const char *name)
{
	char	p[PATH_MAX], buf[512];
	ssize_t	n;
	int	fd;

	if (cgroot == NULL)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/%s/cgroup.events", cgroot, name);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (errno != ENOENT);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n < 0)
		return (1);
	buf[n] = '\0';
	return (strncmp(buf, "populated 1", 11) == 0 ||
	    strstr(buf, "\npopulated 1") != NULL);
}

int
byol_session_line(const char *l, char nm[64], char iso[16])
{
	size_t	k;

	if (strncmp(l, "session_isolation[", 18) != 0)
		return (0);
	l += 18;
	k = strcspn(l, "]\n");
	(void)snprintf(nm, 64, "%.*s", (int)(k < 63 ? k : 63), l);
	if (l[k] != ']' || k == 0 || k >= 64 || !session_name_valid(nm) ||
	    sscanf(l + k, "] = %15s", iso) != 1)
		return (-1);
	return (1);
}

void
byol_session_unbuild(const char *target, const struct install_session *s)
{
	char	rel[PATH_MAX], home[PATH_MAX], at[PATH_MAX];

	plan_byol_paths(s, rel, home, sizeof(rel));
	(void)snprintf(at, sizeof(at), "%s%s", target, rel);
	if (strcmp(s->kind, "vm") == 0) {
		/* Its disk unmounted first, when the fill left it so. */
		(void)snprintf(rel, sizeof(rel), "%s/mnt", target);
		(void)umount2(rel, UMOUNT_NOFOLLOW);
		(void)unlink(at);
		return;
	}
	(void)fill_dir_gone(at);
	(void)snprintf(at, sizeof(at), "%s%s", target, home);
	(void)fill_dir_gone(at);
}

/* Each session of conf: its name, isolation, network, workspaces, share. */
static void
byol_show(const char *conf)
{
	char		 nm[64], iso[16], b[64];
	const char	*l, *q, *v;
	size_t		 n;
	int		 k;

	for (l = conf; *l != '\0'; l = NEXT_LINE(l)) {
		if ((k = byol_session_line(l, nm, iso)) < 0)
			printf("SESSION '%s': invalid, skipped\n", nm);
		if (k <= 0)
			continue;
		printf("  %s: %s, network %s, workspaces", nm, iso,
		    conf_get(conf, "session_net", nm, "", "guest", b,
		    sizeof(b)));
		for (q = conf; *q != '\0'; q = NEXT_LINE(q))
			if (strncmp(q, "workspace_session[", 18) == 0 &&
			    (v = line_val(q, &n), n == strlen(nm) &&
			    strncmp(v, nm, n) == 0))
				printf(" %d", atoi(q + 18));
		printf("%s\n", conf_get(conf, "session_share", nm, "", NULL, b,
		    sizeof(b)) != NULL ? ", share" : "");
	}
}

/* What swmtool session on byol works on. */
struct byol_sess {
	const char	*root;		/* "": the running box's; the stick's */
	const char	*esp;		/* the stick's, or "" */
	const char	*repo, *tool;
	const char	*own, *kernels;	/* the release's; own NULL: none */
	const char	*cgroot;	/* the running box's sessions' cgroups */
	char		*conf;
	char		 kb[64];	/* the box's keyboard */
	int		 changed;
};

/* conf as the root's BYOL_CONF, then b's; else freed.  0, or -1 said. */
static int
byol_put(struct byol_sess *b, char *conf)
{
	int	fd, rc;

	if ((fd = open(b->root[0] != '\0' ? b->root : "/", O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("%s", b->root);
		free(conf);
		return (-1);
	}
	rc = fill_byol_conf(fd, conf);
	(void)close(fd);
	if (rc != 0) {
		warnx("CONFIG /" BYOL_CONF ": not written");
		free(conf);
		return (rc);
	}
	free(b->conf);
	b->conf = conf;
	b->changed = 1;
	return (0);
}

/*
 * Sets and packages asked, as the install asks them (def the sets'
 * default), into words, each set's packages and each other one, space
 * between; each word in pkg, max at most, then NULL, how many in *np.
 * 0, or INSTALL_EXIT_UNWRITTEN when a question gave nothing.
 */
static int
byol_pkgs(const struct byol_sess *b, const char *def, char **words,
    char *pkg[], size_t max, size_t *np)
{
	char	*sets, *apps, *t, *save;
	size_t	 n = 0, olen;
	FILE	*f;

	*words = NULL;
	pkg[0] = NULL;
	*np = 0;
	if (plan_pkgs(def, b->repo, &sets, &apps) != 0)
		return (INSTALL_EXIT_UNWRITTEN);
	if ((f = open_memstream(words, &olen)) != NULL) {
		for (t = strtok_r(sets, ",", &save); t != NULL;
		    t = strtok_r(NULL, ",", &save))
			fprintf(f, "%s ", answer_pkgset_packages(t));
		for (t = strtok_r(apps, ",", &save); t != NULL;
		    t = strtok_r(NULL, ",", &save))
			fprintf(f, "%s ", t);
		if (fclose(f) != 0) {
			free(*words);
			*words = NULL;
		}
	}
	free(sets);
	free(apps);
	for (t = *words != NULL ? strtok_r(*words, " ", &save) : NULL;
	    t != NULL && n < max; t = strtok_r(NULL, " ", &save))
		pkg[n++] = t;
	pkg[n] = NULL;
	*np = n;
	return (0);
}

/* No worlds' repo: the release not beside swmtool nor given.  Said. */
static int
byol_no_own(const struct byol_sess *b)
{
	if (b->own != NULL)
		return (0);
	warnx("RELEASE: no worlds' repo (--release DIR)");
	return (1);
}

/*
 * A session added: the install's questions, its root built and filled
 * (plan_byol_sessions), its lines written.  0, 1 refused or failed
 * (said), or -1.
 */
static int
byol_add(struct byol_sess *b)
{
	static const char *const	 isos[] = { "container", "vm", NULL };
	static const char *const	 yesno[] = { "no", "yes", NULL };
	struct install_session		 s;
	struct install_answer		 ans;
	const struct world_menu		*m;
	struct plan			 p;
	char				*nm = NULL, *iso = NULL, *ws = NULL;
	char				*net = NULL, *sets = NULL, *apps = NULL;
	char				*sh = NULL, *conf, at[PATH_MAX];
	char				 q[96], dark[4];
	const char			*why;
	size_t				 i;
	int				 u, rc = -1;

	if ((why = byol_session_bad(b->conf, NULL, 0)) != NULL) {
		warnx("SESSIONS: %s", why);
		return (1);
	}
	if (byol_no_own(b))
		return (1);
	for (;;) {
		if ((nm = ask_line("Session name", NULL)) == NULL)
			goto none;
		/* A root, disk or home a removed one kept: not built over. */
		if ((why = byol_session_bad(b->conf, nm, 0)) == NULL &&
		    (why = byol_session_kept(b->root, nm, at, sizeof(at))) ==
		    NULL)
			break;
		if (why == at + strlen(b->root))
			warnx("'%s': %s kept; remove it first", nm, why);
		else
			warnx("'%s': %s", nm, why);
		free(nm);
	}
	if ((iso = ask_choice("Isolation", isos, "container")) == NULL)
		goto none;
	for (;;) {
		if ((ws = ask_line("Workspaces (3-5, 4,6)", NULL)) == NULL)
			goto none;
		why = answer_ws(ws) == 0 ? "not 1-10, each once" :
		    byol_session_bad(b->conf, NULL, answer_ws(ws));
		if (why == NULL)
			break;
		warnx("'%s': %s", ws, why);
		free(ws);
	}
	for (i = 0; (m = world_menu(i)) != NULL; i++)
		if (strcmp(m->key, "world_net") == 0 && m->vm ==
		    (strcmp(iso, "vm") == 0))
			break;
	if ((net = ask_choice(m->ask, m->v, m->def)) == NULL ||
	    plan_pkgs("shell", b->repo, &sets, &apps) != 0)
		goto none;
	(void)snprintf(q, sizeof(q), "%s in share", nm);
	if ((sh = ask_choice(q, yesno, "no")) == NULL)
		goto none;
	memset(&s, 0, sizeof(s));
	s.name = nm;
	s.ws = ws;
	s.net = net;
	s.kind = iso;
	s.packages = sets;
	s.apps = apps;
	s.share = sh;
	if ((conf = strdup(b->conf)) == NULL ||
	    (conf = byol_session_add(conf, &s, answer_lang(b->kb), &u)) ==
	    NULL) {
		warn("byol_session_add");
		goto out;
	}
	/* Its root, as the install builds it, under the root. */
	memset(&ans, 0, sizeof(ans));
	ans.repo = (char *)b->repo;
	ans.keyboard = b->kb;
	(void)snprintf(at, sizeof(at), "%s" FILL_DARK, b->root);
	(void)strlcpy(dark, access(at, F_OK) == 0 ? "yes" : "no",
	    sizeof(dark));
	ans.dark = dark;
	ans.session[0] = s;
	ans.nsession = 1;
	memset(&p, 0, sizeof(p));
	plan_byol_sessions(&ans, (size_t)u, b->root, b->tool, b->own,
	    b->kernels, &p);
	if (p.n > 0 && asprintf(&p.step[0].heading, "Session %s", nm) < 0)
		p.step[0].heading = NULL;
	(void)fflush(stdout);
	/*
	 * Nothing at its places (byol_session_kept, the lock held): what a
	 * failure leaves there is this run's alone, and goes.
	 */
	if ((why = byol_session_kept(b->root, nm, at, sizeof(at))) != NULL) {
		warnx("'%s': %s kept; remove it first", nm, why);
		plan_free(&p);
		free(conf);
		rc = 1;
		goto out;
	}
	if (plan_execute(&p) != 0) {
		warnx("SESSION %s: root not built; nothing written", nm);
		byol_session_unbuild(b->root, &s);
		plan_free(&p);
		free(conf);
		rc = 1;
		goto out;
	}
	plan_free(&p);
	if ((rc = byol_put(b, conf)) == 0)
		printf("SESSION %s: added\n", nm);
	else {
		warnx("SESSION %s: root removed", nm);
		byol_session_unbuild(b->root, &s);
		rc = 1;
	}
	goto out;
none:
	rc = INSTALL_EXIT_UNWRITTEN;	/* a question gave nothing */
out:
	free(nm);
	free(iso);
	free(ws);
	free(net);
	free(sets);
	free(apps);
	free(sh);
	return (rc);
}

/*
 * Session nm (isolation iso) changed: its network, packages added to
 * its root, its share, or it removed, its root only as asked.  0, 1
 * failed (said), INSTALL_EXIT_UNWRITTEN a question gave nothing, or -1.
 */
static int
byol_change(struct byol_sess *b, const char *nm, const char *iso)
{
	static const char *const	 what[] = { "network", "packages",
	    "share", "remove", "done", NULL };
	static const char *const	 yesno[] = { "no", "yes", NULL };
	const struct world_menu		*m;
	char				*pick, *v = NULL, *words = NULL;
	char				*conf, *pkg[65];
	char				 b2[64], q[PATH_MAX + 32], at[PATH_MAX];
	size_t				 i, n;
	int				 vm = strcmp(iso, "vm") == 0, rc = 0;

	if ((pick = ask_choice("Change", what, "done")) == NULL)
		return (INSTALL_EXIT_UNWRITTEN);
	/*
	 * Its root in use: a container's files under it, a VM's xfs live
	 * in its guest (a second mount of it corrupts it).  swm-wl keeps
	 * each session's processes, a VM's VMM too, in its cgroup.
	 */
	if ((strcmp(pick, "packages") == 0 || strcmp(pick, "remove") == 0) &&
	    byol_session_running(b->cgroot, nm)) {
		warnx("SESSION %s: running; stop it first", nm);
		rc = 1;
		goto out;
	}
	if (strcmp(pick, "network") == 0) {
		for (i = 0; (m = world_menu(i)) != NULL; i++)
			if (strcmp(m->key, "world_net") == 0 && m->vm == vm)
				break;
		if ((v = ask_choice(m->ask, m->v, conf_get(b->conf,
		    "session_net", nm, "", m->def, b2, sizeof(b2)))) == NULL) {
			rc = INSTALL_EXIT_UNWRITTEN;
			goto out;
		}
	} else if (strcmp(pick, "share") == 0) {
		(void)snprintf(q, sizeof(q), "%s in share", nm);
		if ((v = ask_choice(q, yesno, conf_get(b->conf,
		    "session_share", nm, "", NULL, b2, sizeof(b2)) != NULL ?
		    "yes" : "no")) == NULL) {
			rc = INSTALL_EXIT_UNWRITTEN;
			goto out;
		}
	}
	if (v != NULL) {
		if ((conf = strdup(b->conf)) == NULL ||
		    (conf = byol_session_set(conf, nm, pick, v)) == NULL) {
			rc = -1;
			goto out;
		}
		if ((rc = byol_put(b, conf)) == 0)
			printf("SESSION %s: %s %s\n", nm, pick, v);
		rc = rc != 0;
		/* The first in it makes the share, as the install does. */
		(void)snprintf(at, sizeof(at), "%s" SESSION_SHARE_ROOT,
		    b->root);
		if (rc == 0 && strcmp(v, "yes") == 0 && strcmp(pick, "share") ==
		    0 && access(at, F_OK) != 0) {
			struct plan	p;

			memset(&p, 0, sizeof(p));
			plan_byol_share(b->root, b->tool, &p);
			if (plan_execute(&p) != 0) {
				warnx("SHARE " SESSION_SHARE_ROOT ": not made");
				rc = 1;
			}
			plan_free(&p);
		}
	} else if (strcmp(pick, "packages") == 0) {
		if ((rc = byol_no_own(b)) != 0)
			goto out;
		if ((rc = byol_pkgs(b, "", &words, pkg, 64, &n)) != 0 ||
		    n == 0)
			goto out;
		if (byol_root_at(b->conf, b->root, nm, vm, at) != 0) {
			warnx("SESSION %s: root not at place", nm);
			rc = 1;
			goto out;
		}
		if ((rc = byol_root_xbps(b->esp, b->root, b->own, nm, vm, at,
		    pkg, n)) == 0)
			printf("SESSION %s: packages added\n", nm);
		rc = rc != 0;
	} else if (strcmp(pick, "remove") == 0) {
		/* Its root and home looked for before its lines go. */
		i = byol_root_at(b->conf, b->root, nm, vm, at) == 0;
		if ((conf = strdup(b->conf)) == NULL ||
		    (conf = byol_session_del(conf, nm)) == NULL) {
			rc = -1;
			goto out;
		}
		if (byol_put(b, conf) != 0) {
			rc = 1;
			goto out;
		}
		printf("SESSION %s: removed\n", nm);
		if (!i)
			goto out;
		(void)snprintf(q, sizeof(q), "Remove root %s",
		    at + strlen(b->root));
		v = ask_choice(q, yesno, "no");
		if (v == NULL || strcmp(v, "yes") != 0)
			printf("ROOT %s: kept\n", at + strlen(b->root));
		else if (vm ? unlink(at) != 0 : fill_dir_gone(at) != 0) {
			warn("ROOT %s: not removed", at + strlen(b->root));
			rc = 1;
		} else
			printf("ROOT %s: removed\n", at + strlen(b->root));
		if (!vm)
			printf("HOME " INSTALL_BYOL_DATA "/home/%s: kept\n", nm);
	}
out:
	free(pick);
	free(v);
	free(words);
	return (rc);
}

/*
 * The lock on the config's directory, one run at a time: file-scope, so
 * byol_atexit lets it go before it unmounts the root it is on.
 */
static int	byol_lock_fd = -1;

static void
byol_unlock(void)
{
	if (byol_lock_fd >= 0)
		(void)close(byol_lock_fd);
	byol_lock_fd = -1;
}

/*
 * The editor on b's root: its sessions listed, then one picked to
 * change, or one added, until done.  0, or 1 said.
 */
static int
byol_edit(struct byol_sess *b, int mode)
{
	const char	*name[INSTALL_BYOL_SESSIONS_MAX + 3];
	char		 nm[INSTALL_BYOL_SESSIONS_MAX][64];
	char		 iso[INSTALL_BYOL_SESSIONS_MAX][16];
	char		*pick, *l, lk[PATH_MAX];
	size_t		 n, i;
	int		 fd, r = 0, failed = 0;

	/* One run at a time: the config's directory held. */
	(void)snprintf(lk, sizeof(lk), "%s/etc/scrotwmos", b->root);
	if (mode == 0 && ((byol_lock_fd = open(lk, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || flock(byol_lock_fd, LOCK_EX |
	    LOCK_NB) != 0)) {
		warnx("SESSION: %s", byol_lock_fd < 0 ? "no /etc/scrotwmos" :
		    "another swmtool session runs");
		byol_unlock();
		return (1);
	}
	if ((b->conf = byol_conf_read(b->root[0] != '\0' ? b->root : "/")) ==
	    NULL) {
		byol_unlock();
		return (1);
	}
	if (mode == 'd')
		fputs(b->conf, stdout);
	if (mode == 'l')
		byol_show(b->conf);
	if (mode != 0)
		goto out;
	if ((fd = open(b->root[0] != '\0' ? b->root : "/", O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		(void)fill_byol_keyboard(fd, b->kb, sizeof(b->kb));
		(void)close(fd);
	}
	if (b->kb[0] == '\0')
		(void)strlcpy(b->kb, "us", sizeof(b->kb));
	for (;;) {
		printf("SESSIONS\n");
		byol_show(b->conf);
		for (n = 0, l = b->conf; *l != '\0' &&
		    n < INSTALL_BYOL_SESSIONS_MAX; l = NEXT_LINE(l))
			if (byol_session_line(l, nm[n], iso[n]) > 0) {
				name[n] = nm[n];
				n++;
			}
		name[n] = "add";
		name[n + 1] = "done";
		name[n + 2] = NULL;
		if ((pick = ask_choice("Session", name, "done")) == NULL) {
			r = INSTALL_EXIT_UNWRITTEN;
			break;
		}
		for (i = 0; i < n + 1 && strcmp(name[i], pick) != 0; i++)
			;
		free(pick);
		if (i == n + 1)
			break;
		if ((r = i == n ? byol_add(b) : byol_change(b, nm[i],
		    iso[i])) < 0 || r == INSTALL_EXIT_UNWRITTEN)
			break;
		failed |= r != 0;
	}
out:
	free(b->conf);
	b->conf = NULL;
	byol_unlock();
	/* A question that gave nothing: 3 when this run wrote nothing. */
	if (r == INSTALL_EXIT_UNWRITTEN)
		return (b->changed || failed ? 1 : r);
	return (r < 0 || failed);
}

int
byol_session_edit(const char *root, const char *cgroot, const char *own,
    int mode)
{
	struct byol_sess	b;

	memset(&b, 0, sizeof(b));
	b.root = root;
	b.esp = "";
	b.repo = INSTALL_REPO_DEFAULT;
	b.cgroot = cgroot;
	b.own = own;
	return (byol_edit(&b, mode));
}

/*
 * The stick's byol root, open as map at target until byol_shut: shut at
 * exit too, as when a question meets the end of its input (errx).
 */
static char	byol_open_map[64], byol_open_at[PATH_MAX];
static pid_t	byol_open_pid;		/* the opener's: never a child's */

static void
byol_atexit(void)
{
	byol_unlock();
	if (byol_open_map[0] != '\0' && getpid() == byol_open_pid &&
	    byol_shut(byol_open_at,
	    byol_open_map) != 0)
		warnx("/dev/mapper/%s: still open; reboot", byol_open_map);
	byol_open_map[0] = '\0';
}

/*
 * Is root a byol's: its config, and the compositor's service a byol root
 * has (fill byol-update's test)?  A dom0's root has neither.
 */
int
byol_here(const char *root)
{
	int	fd, r;

	if ((fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (0);
	r = faccessat(fd, BYOL_CONF, F_OK, 0) == 0 &&
	    faccessat(fd, "etc/sv/swm-wl/run", F_OK, 0) == 0;
	(void)close(fd);
	return (r);
}

/*
 * swmtool session on byol: esp NULL, the running box's own root; else
 * the disk of esp when it is a byol's (byol_look_on), its root opened by
 * its one password (byol_pass) and mounted as update mounts it, then
 * unmounted and closed.  rel the release (NULL: beside swmtool).  -1
 * when esp's disk is no byol (the caller goes on, dom0's), else 0 or 1.
 */
static int
byol_session(const char *esp, const char *efi, const char *passfile,
    const char *repo, const char *rel, int mode)
{
	struct byol_sess	 b;
	struct plan		 plan;
	int			 opened;
	struct byol_key		 bk;
	struct secret		 rk = { -1, NULL, 0, "" };
	char			 root[UPGRADE_DEV_MAX], *self = NULL;
	char			*myrel = NULL, *own = NULL, *kern = NULL;
	char			*map = NULL, *dm = NULL, *pass = NULL;
	size_t			 plen = 0;
	struct byol_look	 lk;
	int			 rc = 1;

	memset(&lk, 0, sizeof(lk));
	memset(&b, 0, sizeof(b));
	memset(&plan, 0, sizeof(plan));
	b.esp = esp != NULL ? esp : "";
	b.repo = repo;
	if (esp != NULL) {
		if (upgrade_mounted(esp, efi, byol_look_on, &lk) != 0)
			return (1);
		if (!lk.byol)
			return (-1);
	} else if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		/* Its mounts (a VM's disk at /mnt) its own. */
		warn("own mount namespace");
		return (1);
	}
	if ((self = exe_near(NULL)) == NULL || (rel == NULL &&
	    (rel = myrel = exe_near("../release")) == NULL) ||
	    asprintf(&own, "%s/" APPLIANCE_REPO_NAME, rel) < 0 ||
	    asprintf(&kern, "%s/" APPLIANCE_KERNELS_NAME, rel) < 0) {
		warn("swmtool's place");
		goto out;
	}
	b.tool = hook(b.esp, "SWM_FILL", self, "roots are filled by");
	b.own = hook(b.esp, "SWM_OWN_REPO", own, "worlds' repo is");
	b.kernels = hook(b.esp, "SWM_KERNELS", kern, "VM kernels are");
	if (access(b.own, F_OK) != 0 || repo_is(b.own) != 0)
		b.own = NULL;
	if (esp == NULL) {
		b.root = "";
		b.cgroot = SESSION_CGROUP_ROOT;
		printf("BYOL: this box\n");
		if ((rc = byol_edit(&b, mode)) == 0 && b.changed)
			printf("RESTART: swm-wl\n");
		goto out;
	}
	if (byol_root_of(esp, lk.luks, root, sizeof(root)) != 0)
		goto out;
	(void)fflush(stdout);
	/* Asked: a wrong one asked again, before anything opens. */
	if ((rc = byol_pass(passfile, root, lk.tpm, &pass, &plen)) != 0)
		goto out;
	rc = 1;
	b.root = hook(esp, "SWM_TARGET", INSTALL_TARGET, "root mounts at");
	if (asprintf(&map, "swmsession-%s", dev_base(root)) < 0 ||
	    asprintf(&dm, "/dev/mapper/%s", map) < 0) {
		warn("asprintf");
		goto out;
	}
	if (byol_stale(map, dm) != 0)
		goto out;
	bk.secret = pass;
	bk.key = &rk;
	if (upgrade_mounted(esp, efi, byol_key_on, &bk) != 0) {
		warnx("DISK: no root key; nothing changed");
		goto out;
	}
	(void)plan_byol_open(root, map, b.root, pass, NULL, rk.path, &plan);
	cred_free(pass, plen);
	pass = NULL;
	(void)strlcpy(byol_open_map, map, sizeof(byol_open_map));
	(void)strlcpy(byol_open_at, b.root, sizeof(byol_open_at));
	byol_open_pid = getpid();
	if (atexit(byol_atexit) != 0) {
		warn("atexit");
		byol_open_map[0] = '\0';
	} else {
		opened = plan_execute(&plan);
		secret_close(&rk);	/* the root key's last use */
		if (opened == 0)
			rc = byol_edit(&b, mode);
	}
	/* Taken down, after a failure too; a wrong password opened none. */
	if (access(dm, F_OK) != 0) {
		byol_open_map[0] = '\0';
		warnx("DISK: not opened; nothing changed");
	} else if (byol_shut(b.root, map) != 0) {
		warnx("%s: still open; reboot", dm);
		rc = 1;
	}
	byol_open_map[0] = '\0';
	(void)sync();
out:
	secret_close(&rk);
	cred_free(pass, plen);
	plan_free(&plan);
	free(map);
	free(dm);
	free(own);
	free(kern);
	free(myrel);
	free(self);
	return (rc);
}

/*
 * The nvidia set in session s's root, by slot A's username and pass:
 * swmtool session's, for a VM it gave the GPU.  0, or 1 said.
 */
static int
add_stack(const char *esp, const char *efi, const struct sess_in *si,
    const char *pass, const char *s)
{
	struct add_in	 in;
	char		 set[128], *pk[16], *ucopy = NULL, *pcopy = NULL;
	size_t		 ulen = 0, plen = 0;
	int		 n, rc = 1;

	memset(&in, 0, sizeof(in));
	in.sfd = -1;
	for (n = 0; n < ADD_ROOTS_MAX; n++)
		in.r[n].fd = -1;
	in.kr.fd = -1;
	in.gfd = -1;
	(void)strlcpy(set, answer_pkgset_packages("nvidia"), sizeof(set));
	for (in.npkg = 0, pk[0] = strtok(set, " "); pk[in.npkg] != NULL;
	    pk[++in.npkg] = strtok(NULL, " "))
		;
	in.pkg = pk;
	in.nvidia = 1;
	in.sess = s;
	in.own = si->own;
	in.repo = si->repo;
	in.store = si->store;
	in.xbps = hook(esp, "SWM_XBPS", ADD_XBPS, "xbps-install is");
	if ((ucopy = strdup(si->user[UPGRADE_A])) != NULL &&
	    (pcopy = strdup(pass)) != NULL &&
	    (in.user = cred_keep(ucopy, &ulen)) != NULL &&
	    (in.pass = cred_keep(pcopy, &plen)) != NULL) {
		printf("session %s: root gets GPU's packages\n", s);
		(void)fflush(stdout);
		rc = add_roots(&in, esp, efi);
	}
	cred_free(in.user, ulen);
	cred_free(in.pass, plen);
	if (pcopy != NULL)
		explicit_bzero(pcopy, strlen(pcopy));
	free(pcopy);
	free(ucopy);
	return (rc);
}

/*
 * swmtool place (doc/design-timemachine-place.md, "Making a place" and
 * "Reading back"): a world's backup place made on a USB disk's file
 * system, or adopted when it holds this home's header already; the
 * world's record of it shown; and, with the place and the password alone
 * (no ESP: a box that has never seen the world), its copies listed and
 * one restored into the store, every chunk checked against its manifest,
 * and mounted read-only at /mnt/<user>/place.  The disk is read only by
 * the backup VM, booted from dom0's tree (rescue's SESSION_TREE_ROOT);
 * dom0 parses nothing of it.
 */
/*
 * The world's home's session's place record (doc/design-libtt.md) from
 * its directory tfd, named in->ttdir, under master into r: 1 one there,
 * 0 none, -1 said.
 */
static int
place_rec_read(struct add_in *in, int tfd, const uint8_t *master,
    struct keys_place_rec *r)
{
	uint8_t	m[KEYS_MASTER_LEN];
	int	rc = -1;

	memset(r, 0, sizeof(*r));
	if (keys_tt_master(master, in->ttdir, m) == 0)
		rc = place_rec_load(tfd, PLACE_REC, m, r);
	explicit_bzero(m, sizeof(m));
	if (rc < 0)
		warnx("place: session's record does not open");
	return (rc < 0 ? -1 : rc == 0);
}

/* 1 when dev is the disk that holds the partition esp. */
static int
disk_holds(const char *esp, const char *dev)
{
	struct stat	pe, dd;
	char		p[PATH_MAX], q[PATH_MAX], buf[32];
	unsigned int	ma, mi;
	ssize_t		n;
	int		fd;

	if (stat(esp, &pe) != 0 || stat(dev, &dd) != 0 ||
	    !S_ISBLK(pe.st_mode) || !S_ISBLK(dd.st_mode))
		return (0);
	if (pe.st_rdev == dd.st_rdev)
		return (1);
	/* The partition's sysfs directory is under its disk's. */
	(void)snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/../dev",
	    major(pe.st_rdev), minor(pe.st_rdev));
	if (realpath(p, q) == NULL || (fd = open(q, O_RDONLY |
	    O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	buf[n > 0 ? n : 0] = '\0';
	return (sscanf(buf, "%u:%u", &ma, &mi) == 2 &&
	    makedev(ma, mi) == dd.st_rdev);
}

/*
 * The user's tap, by name, as swm-vmm takes one (-n): fd, or -1 said.
 * One there and up, never one made: TUNSETIFF makes a tap of any name,
 * and a mistyped one would reach nothing.  Asked by ioctl on this
 * process's network namespace, never /sys/class/net, which shows the
 * namespace that mounted /sys: rescue's, or a test rig's, may be another.
 * A name that is there but no tap, TUNSETIFF refuses.
 */
static int
place_tap(const char *name)
{
	struct ifreq	ifr, q;
	int		fd, s;

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	if (name[0] == '\0' || strchr(name, '/') != NULL ||
	    strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
	    strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name)) >=
	    sizeof(ifr.ifr_name)) {
		warnx("place: --tap %s: not tap's name", name);
		return (-1);
	}
	memset(&q, 0, sizeof(q));
	(void)strlcpy(q.ifr_name, name, sizeof(q.ifr_name));
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0) {
		warn("place: --tap %s", name);
		return (-1);
	}
	if (ioctl(s, SIOCGIFFLAGS, &q) != 0) {
		(void)close(s);
		warnx("place: --tap %s: no such tap: make it and bridge it "
		    "first (swmtool(8), \"A network place in rescue\")", name);
		return (-1);
	}
	(void)close(s);
	if ((q.ifr_flags & IFF_UP) == 0) {
		warnx("place: --tap %s: down: ip link set %s up", name, name);
		return (-1);
	}
	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) < 0 ||
	    ioctl(fd, TUNSETIFF, &ifr) != 0) {
		warnx("place: --tap %s: not tap", name);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * vm's job's end, alloc bytes to move, as the monitor sets a copy's
 * (tm_place_by): past it every call fails, a VM that beats forever too.
 */
static void
place_by(struct backup_vm *vm, uint64_t alloc)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	vm->by_ms = tm_place_by((uint64_t)ts.tv_sec * 1000 +
	    (uint64_t)ts.tv_nsec / 1000000, alloc);
}

/*
 * What serves the place at: byol's agent on the box (at->agent,
 * ttd-place, which mounts the disk itself: *dfd closed), or the backup
 * VM booted from tree, *dfd its disk, a network place through the user's
 * tap.  0, or -1 said.
 */
static int
place_start(struct backup_vm *vm, const char *tree, const struct place_at *at,
    int *dfd)
{
	char	err[256];
	int	rc, log, nfd = -1;

	if (at->agent != NULL) {
		rc = backup_agent_start(vm, at->agent, *dfd, err, sizeof(err));
		if (*dfd >= 0)
			(void)close(*dfd);
		*dfd = -1;
		if (rc != 0)
			warnx("place: ttd-place: %s", err);
		return (rc);
	}
	if (at->kind != KEYS_PLACE_USB && (nfd = place_tap(at->tap)) < 0)
		return (-1);
	/*
	 * The VM's console is its kernel's and its agent's, not the user's:
	 * every refusal comes back over its bus.  A test's --vmlog keeps it.
	 */
	log = at->vmlog != NULL ? open(at->vmlog, O_WRONLY | O_CREAT |
	    O_APPEND | O_CLOEXEC, 0600) : open("/dev/null", O_WRONLY |
	    O_CLOEXEC);
	rc = backup_vm_start_tree_net(vm, tree, *dfd, -1, log, nfd,
	    nfd >= 0 ? at->ip : NULL, err, sizeof(err));
	if (log >= 0)
		(void)close(log);
	if (nfd >= 0)
		(void)close(nfd);
	if (rc != 0)
		warnx("place: backup VM: %s", err);
	return (rc);
}

/*
 * The backup VM booted from tree on the place at: a USB disk (opened
 * O_EXCL, held in *dfd: swm-vmm's lease is the open file's), its file
 * system at->uuid ("" the disk's one) at its path, the UUID into out; or a
 * network target, through the user's tap, out "".  Mounted with MOUNT's
 * flags (BACKUP_MOUNT_RO for list and open, BACKUP_MOUNT_MAKE for init).
 * 0, or -1 said, nothing left running.
 */
static int
place_vm(struct backup_vm *vm, const char *tree, const struct place_at *at,
    unsigned flags, char out[BACKUP_UUID_TEXT], int *dfd)
{
	struct backup_reply	r;
	int			rc;

	out[0] = '\0';
	*dfd = -1;
	if (at->kind == KEYS_PLACE_USB && (*dfd = open(at->dev, O_RDWR |
	    O_EXCL | O_CLOEXEC)) < 0) {
		warn("place: %s: in use, mounted, or not there", at->dev);
		return (-1);
	}
	if (place_start(vm, tree, at, dfd) != 0)
		goto fail;
	place_by(vm, 0);
	if (at->kind == KEYS_PLACE_USB)
		rc = backup_vm_mount_usb_flags(vm, flags, at->uuid, at->path,
		    &r, out);
	else
		rc = backup_vm_mount_net_flags(vm, flags, at->kind ==
		    KEYS_PLACE_NFS ? BACKUP_NFS : BACKUP_SMB, at->addr + 4,
		    at->path != NULL ? at->path : "", at->user != NULL ?
		    at->user : "", at->pass != NULL ? at->pass : "", &r);
	if (rc == BACKUP_OK) {
		if ((flags & BACKUP_MOUNT_RO) == 0 &&
		    (r.flags & BACKUP_P_CLONE) == 0)
			printf("place: file system has no reflink: one "
			    "whole copy day\n");
		return (0);
	}
	if (rc == BACKUP_ABSENT && at->kind == KEYS_PLACE_USB &&
	    *at->uuid != '\0')
		warnx("place: %s: no file system %s there%s%s", at->dev,
		    at->uuid,
		    *at->path != '\0' ? ", or no directory " : "", at->path);
	else if (rc == BACKUP_ABSENT && at->kind == KEYS_PLACE_USB)
		warnx("place: %s: no one file system there (two: --uuid "
		    "names one)%s%s", at->dev, *at->path != '\0' ?
		    ", or no directory " : "", at->path);
	else if (rc == BACKUP_ABSENT)
		warnx("place: %s: not there, or no directory %s", at->addr,
		    at->path != NULL ? at->path : "");
	else if (rc < 0)
		warnx("place: backup VM %s mount", vm->late ?
		    "took too long for" : "gave no answer to");
	else if (rc == BACKUP_REFUSED)
		warnx("place: file system keeps no %s: refused (XFS, "
		    "btrfs or ext4)", place_probe_lack(r.flags));
	else if (rc == BACKUP_LOCKED)
		warnx("place: another writer holds it");
	else if (rc == BACKUP_BAD && at->kind == KEYS_PLACE_SMB)
		warnx("place: share's account, password or path has "
		    "comma: SMB mount takes none");
	else
		warnx("place: backup VM answers %d to mount", rc);
	backup_vm_kill(vm);
fail:
	if (*dfd >= 0)
		(void)close(*dfd);
	*dfd = -1;
	return (-1);
}

/* The VM done, the disk let go.  0, or -1 said. */
static int
place_vm_done(struct backup_vm *vm, int *dfd)
{
	int	rc = 0;

	if (vm->bus >= 0 && backup_vm_done(vm) != 0) {
		warnx("place: backup VM did not end clean");
		rc = -1;
	}
	backup_vm_kill(vm);
	if (*dfd >= 0)
		(void)close(*dfd);
	*dfd = -1;
	return (rc);
}

/*
 * Whether session sess's directory beneath at's path, its leaf's when leaf
 * is not "", holds a copy on the place, looked at with vm: 1, or 0 (none,
 * no directory there, or no VM: said by place_vm).  The directory's
 * header and world's file are not copies.
 */
static int
place_has_copy(struct backup_vm *vm, const char *tree,
    const struct place_at *at, const char *sess, const char *leaf)
{
	struct place_at	 a = *at;
	char		 sp[KEYS_PLACE_ADDR_MAX], uuid[BACKUP_UUID_TEXT];
	size_t		 len, i;
	int		 dfd, has = 0;

	if (place_sess_path(at->kind == KEYS_PLACE_USB && at->path != NULL ?
	    at->path : "", sess, sp, sizeof(sp)) != 0 || (leaf[0] != '\0' &&
	    (strlcat(sp, "/", sizeof(sp)) >= sizeof(sp) ||
	    strlcat(sp, leaf, sizeof(sp)) >= sizeof(sp)))) {
		warnx("place: session %s: path and name are too long",
		    sess);
		return (0);
	}
	a.path = sp;
	if (place_vm(vm, tree, &a, BACKUP_MOUNT_RO, uuid, &dfd) != 0)
		return (0);
	/* LIST: the names, NUL-ended. */
	if (backup_vm_list(vm, &len) == BACKUP_OK)
		for (i = 0; !has && i < len; i += strlen(vm->buf + i) + 1)
			has = backup_copy_name_ok(vm->buf + i);
	(void)place_vm_done(vm, &dfd);
	return (has);
}

/*
 * The place's header that pass opens, into p (mon_place.h's) and, when
 * asked, its bytes into hdr: 1, or 0 none there, or -1 said.
 */
static int
place_hdr_opened(struct backup_vm *vm, const char *pass, struct keys_place *p,
    uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	int	h;

	if ((h = place_hdr_open(vm, pass, p, hdr)) == -1)
		warnx("place: header does not open with this password: "
		    "another world's place, or another password");
	else if (h == -2)
		warnx("place: backup VM did not answer");
	return (h < 0 ? -1 : h);
}

/*
 * The recovery phrase asked, shown as typed, into its key pk: the words
 * wiped as soon as they are read.  0, or -1 said.
 */
static int
phrase_ask(uint8_t pk[KEYS_PHRASE_KEY_LEN])
{
	char	*phrase;
	size_t	 len = 0;
	int	 bad, rc;

	if ((phrase = ask_keep(ask_shown, "Recovery phrase, 12 words",
	    &len)) == NULL)
		return (-1);
	rc = keys_phrase_parse(phrase, pk, &bad);
	cred_free(phrase, len);
	if (rc == -2)
		warnx("place: word is wrong: phrase's check does not "
		    "match");
	else if (rc != 0 && bad > KEYS_PHRASE_WORDS)
		warnx("place: more than %d words", KEYS_PHRASE_WORDS);
	else if (rc != 0 && bad > 0)
		warnx("place: word %d is not on list", bad);
	else if (rc != 0)
		warnx("place: fewer than %d words", KEYS_PHRASE_WORDS);
	return (rc == 0 ? 0 : -1);
}

/*
 * The newer of a directory's world files ws holds, opened by home (its
 * header's key) or, home NULL, the phrase's key pk: the master into
 * master, the state into st, body the scratch.  1, 0 none there, -1, or
 * -2 another release's; either said.
 */
static int
world_file_opened(const struct place_world_seen *ws, const uint8_t *home,
    const uint8_t *pk, uint8_t *master, struct keys_world_state *st,
    uint8_t *body)
{
	int	h;

	if ((h = place_world_pick(ws, home, pk, master, st, body)) == 0)
		warnx("place: no world's file there: place made before "
		    "them, or no copy since");
	else if (h == -1)
		warnx("place: world's file there does not open with this "
		    "%s", home != NULL ? "password" : "phrase");
	else if (h == -2)
		warnx("place: world's file there is another release's, "
		    "which this swmtool does not read: run it from release "
		    "dead box last ran, or newer one");
	return (h);
}

/* What place_phrase_opened holds, on locked pages. */
struct phrase_pages {
	struct place_world_seen	ws;
	struct keys_world_state	st;
	uint8_t			body[KEYS_WORLD_BODY_LEN];
	uint8_t			pk[KEYS_PHRASE_KEY_LEN];
	uint8_t			m[KEYS_MASTER_LEN];
};

/*
 * The place's keys, and with hdr its header's bytes, as the world's file
 * in the directory vm mounts keeps them, that file opened by the
 * recovery phrase, asked: a list, open or restore whose password is not
 * the one the header is under.  1, 0 none there, or -1; either said.
 */
static int
place_phrase_opened(struct backup_vm *vm, struct keys_place *p,
    uint8_t hdr[KEYS_PLACE_HDR_LEN])
{
	struct phrase_pages	*pp;
	int			 h = -1;

	if ((pp = provision_pages(sizeof(*pp), "world's file")) == NULL)
		return (-1);
	if (phrase_ask(pp->pk) != 0)
		goto out;
	if (place_world_fetch(vm, &pp->ws) != 0) {
		warnx("place: backup VM did not answer");
		goto out;
	}
	if ((h = world_file_opened(&pp->ws, NULL, pp->pk, pp->m, &pp->st,
	    pp->body)) != 1)
		goto out;
	if (keys_place_open(pp->st.rec.hdr, KEYS_PLACE_HDR_LEN, NULL,
	    pp->st.rec.place.master, p) != 0) {
		warnx("place: header world's file keeps does not open");
		h = -1;
	} else if (hdr != NULL)
		memcpy(hdr, pp->st.rec.hdr, KEYS_PLACE_HDR_LEN);
out:
	provision_pages_free(pp, sizeof(*pp));
	return (h);
}

/*
 * Session sess's directory in the store's tt/ under master, opened: its
 * fd, or -1 with errno (ENOENT: none).
 */
static int
tt_dir_open(int sfd, const uint8_t *master, const char *sess)
{
	char	dir[POINTS_DIR_MAX + 1];
	int	tfd, dfd, e;

	if (keys_tt_dir(master, sess, dir) != 0) {
		errno = EINVAL;
		return (-1);
	}
	if ((tfd = openat_beneath(sfd, POINTS_STORE_DIR, O_RDONLY |
	    O_DIRECTORY, 0, 0)) < 0)
		return (-1);
	dfd = openat_beneath(tfd, dir, O_RDONLY | O_DIRECTORY, 0, 0);
	e = errno;
	(void)close(tfd);
	errno = e;
	return (dfd);
}

/*
 * 1 when session sess's directory under master shows the session has
 * run: it holds more than its place's record (a point, an anchor), or it
 * is there with no record (the monitor makes it at a session's first
 * boot; an install, only with the record of the place it names); or it
 * cannot be read.
 */
static int
tt_dir_used(int sfd, const uint8_t *master, const char *sess)
{
	struct dirent	*de;
	DIR		*d;
	int		 dfd, used = 0, rec = 0;

	if ((dfd = tt_dir_open(sfd, master, sess)) < 0)
		return (errno != ENOENT);
	if ((d = fdopendir(dfd)) == NULL) {
		(void)close(dfd);
		return (1);
	}
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, PLACE_REC) == 0)
			rec = 1;
		else if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			used = 1;
	(void)closedir(d);
	return (used || !rec);
}

static int	home_make(int, const uint8_t *, const uint8_t *, const char *,
		    const char *, const char *);
static int	place_home_take(struct add_in *, int, const uint8_t *,
		    struct backup_vm *, const struct keys_place *, int, int,
		    const char *, int);
static int	place_others_look(struct add_in *, struct backup_vm *,
		    const struct place_at *);

/* What world_rekey takes: the world installed and the world it becomes. */
struct world_rekey {
	struct world_keys	*k;	/* [0] the install's, [1] the world's */
	char			*user[UPGRADE_SLOTS];
	char			*pass[UPGRADE_SLOTS];
	int			 idx[UPGRADE_SLOTS];
	int			 n;
	struct keys_config	 c[UPGRADE_SLOTS];	/* the install's */
	struct world_imgs	 nw, ow;	/* the install's, the world's */
	struct provision_names	 made, gone;	/* the journal's */
	const char		*fill, *kernels, *swmdata, *unlock;
	int			 gfd;	/* swmdata's gpu, -1 none */
	/* This box's approvals, its install's, sealed again for the world. */
	struct gpu_rom_rec	 rom[HELPER_GPU_ROMS];
	struct gpu_nic_rec	 nic[UPGRADE_NICS_MAX];
	size_t			 nrom, nnic;
	int			 crash;	/* SWM_CRASH, a test's */
};

/*
 * The blobs a world's journal names, the world's made and the install's
 * gone, both the same kinds, so neither list can drift from the other.
 */
#define REKEY_W	(PROVISION_W_SHARE | PROVISION_W_KERNELS)

/*
 * The record the world keeps in the store: its settings, networks and
 * the phrase's time.
 */
static void
world_rec_strip(struct keys_place_rec *r)
{
	struct keys_settings	set = r->settings;
	uint32_t		flags = r->flags & KEYS_PLACE_TM;

	explicit_bzero(r, offsetof(struct keys_place_rec, settings));
	r->kind = KEYS_PLACE_NONE;
	r->flags = flags;
	r->settings = set;
}

/*
 * Whether world_rekey goes on: 0 go; 1 refused, said (nothing written) when
 * another world here holds the master, the install has run, the slots
 * differ, an image the world names is here, or its share has none here;
 * 2 the install's master is the world's already (a run before it that
 * was cut off past keys.wrap), said.  r->ow is restore_open's.
 */
static int
rekey_refused(struct world_rekey *r, int espfd, int sfd, const char *conf)
{
	const uint8_t	*mold = r->k->master[1], *mnew = r->k->master[0];
	char		 name[KEYS_BLOB_NAME_LEN + 1];
	char		 slab[SESSION_IMAGE_LABEL_MAX + 1];
	size_t		 i;
	int		 ns;

	if (timingsafe_bcmp(mold, mnew, KEYS_MASTER_LEN) == 0) {
		printf("place world: world already this box's.");
		return (2);
	}
	if (keys_blob_name(mold, KEYS_BLOB_DISK, NULL, name) != 0) {
		warnx("place world: world's master names no blob");
		return (1);
	}
	if (faccessat(espfd, name, F_OK, AT_SYMLINK_NOFOLLOW) == 0) {
		warnx("place world: another world on this box holds "
		    "world's keys: refused");
		return (1);
	}
	for (i = 0; i < r->nw.n; i++)
		if (r->nw.home[i] && tt_dir_used(sfd, mnew, r->nw.sess[i])) {
			warnx("place world: world installed has run, "
			    "sessions' data own: refused (install it "
			    "again, and do not boot it before this)");
			return (1);
		}
	if ((ns = conf_slots(conf)) != r->n) {
		warnx("place world: world had %s slots, install has %d",
		    ns == 0 ? "no count of" : ns == 1 ? "one" : "two",
		    r->n);
		return (1);
	}
	for (i = 0; i < r->ow.n; i++)
		if (faccessat(sfd, r->ow.lab[i], F_OK, AT_SYMLINK_NOFOLLOW) ==
		    0) {
			warnx("place world: image world names is on "
			    "this box already, another world's: refused");
			return (1);
		}
	if (strstr(conf, "session_share[") != NULL &&
	    share_read(sfd, mnew, r->k->share, slab) != 1) {
		warnx("place world: world has share, install none: "
		    "install it with share");
		return (1);
	}
	return (0);
}

/*
 * keys.wrap as the commit writes it, its slots the world's master's, made
 * first so the journal names it (a reclaim knows it landed), the
 * passwords wiped; then the journal: what the world gets here, what the
 * install leaves (its GPU records too).  The install's approvals, this
 * box's, are listed to be sealed again under the world's master, their
 * names among what it makes.  0, or -1 said.
 */
static int
rekey_journal(struct world_rekey *r, int espfd, int sfd)
{
	static char		 mn[PROVISION_NAMES_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	static char		 gn[PROVISION_NAMES_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	struct world_keys	*k = r->k;
	size_t			 nm = 0, ng = 0, i, more;
	int			 s;

	for (s = 0; s < r->n; s++)
		if (keys_rewrap(&k->kw, (unsigned int)r->idx[s], k->master[1],
		    r->user[s], r->pass[s], 0) != 0) {
			warnx("place world: slot %s is not wrapped again",
			    slot_name[s]);
			return (-1);
		}
	for (s = 0; s < r->n; s++)
		explicit_bzero(r->pass[s], strlen(r->pass[s]));
	memset(&r->made, 0, sizeof(r->made));
	memset(&r->gone, 0, sizeof(r->gone));
	if (keys_serialize(&k->kw, k->wrap, sizeof(k->wrap)) == 0 ||
	    provision_world_names(k->master[1], (const char *const *)r->user,
	    (size_t)r->n, REKEY_W, mn, &nm, &r->made) != 0 ||
	    provision_world_names(k->master[0], (const char *const *)r->user,
	    (size_t)r->n, REKEY_W, gn, &ng, &r->gone) != 0 ||
	    (r->gfd >= 0 && gpu_recs_named(r->gfd, k->master[0], gn, &ng,
	    &r->gone) != 0) ||
	    r->made.nstore + r->ow.n > PROVISION_NAMES_MAX ||
	    r->gone.nstore + r->nw.n > PROVISION_NAMES_MAX) {
		warnx("place world: journal's names");
		return (-1);
	}
	if (r->gfd >= 0 && (gpu_rom_rec_list(r->gfd, k->master[0], r->rom,
	    HELPER_GPU_ROMS, &r->nrom, &more) != 0 || more > 0 ||
	    gpu_nic_rec_list(r->gfd, k->master[0], r->nic, UPGRADE_NICS_MAX,
	    &r->nnic, &more) != 0 || more > 0)) {
		warnx("place world: this box's GPU and NIC approvals do not "
		    "read, or are more than %d of each", HELPER_GPU_ROMS);
		return (-1);
	}
	for (i = 0; i < r->nrom; i++)
		if (nm == PROVISION_NAMES_MAX || gpu_rom_rec_name(k->master[1],
		    &r->rom[i].id, mn[nm]) != 0)
			goto names;
		else
			r->made.gpu[r->made.ngpu++] = mn[nm++];
	for (i = 0; i < r->nnic; i++)
		if (nm == PROVISION_NAMES_MAX || gpu_nic_rec_name(k->master[1],
		    &r->nic[i].id, mn[nm]) != 0)
			goto names;
		else
			r->made.gpu[r->made.ngpu++] = mn[nm++];
	for (i = 0; i < r->ow.n; i++)
		r->made.store[r->made.nstore++] = r->ow.lab[i];
	for (i = 0; i < r->nw.n; i++)
		r->gone.store[r->gone.nstore++] = r->nw.lab[i];
	return (provision_adding(espfd, sfd, &r->made, &r->gone, k->wrap));
names:
	warnx("place world: journal's names");
	return (-1);
}

/*
 * The world's master's blobs: each slot's boot image (the install's) and
 * config (the world's conf and host, the install's fstab, firmware and
 * boot digest), the disk key (the box's), the home key and share
 * (the install's), the world's record, this box's GPU and NIC
 * approvals (the install's); its kernel store laid from
 * the VM kernels beside swmtool (rescue's, the release's), as the install
 * lays it; its homes made empty under the home key, its roots and disks
 * empty files.  0, or -1 said.
 */
static int
rekey_blobs(struct world_rekey *r, int espfd, int sfd)
{
	struct world_keys	*k = r->k;
	struct keys_world_state	*st = &k->st;
	const uint8_t		*mold = k->master[1], *mnew = k->master[0];
	struct upgrade_blob	 b;
	struct keys_config	 cc;
	const char		*fill[5];
	char			 name[KEYS_BLOB_NAME_LEN + 1];
	char			 slab[SESSION_IMAGE_LABEL_MAX + 1];
	uint8_t			 gb[KEYS_BLOB_OVERHEAD + GPU_NIC_REC_LEN];
	size_t			 len, i;
	int			 s, fd, rc = -1;

	memset(&b, 0, sizeof(b));
	for (s = 0; s < r->n; s++) {
		cc = r->c[s];
		cc.f[KEYS_CONFIG_CONF] = st->conf;
		cc.len[KEYS_CONFIG_CONF] = st->conflen;
		cc.f[KEYS_CONFIG_HOST] = st->host;
		cc.len[KEYS_CONFIG_HOST] = st->hostlen;
		if (blob_open(espfd, mnew, KEYS_BLOB_BOOT, r->user[s], s,
		    KEYS_BOOT_BLOB_MAX, &b) != 0 || blob_write(espfd, mold,
		    KEYS_BLOB_BOOT, r->user[s], b.pt, b.ptlen) != 0 ||
		    (len = keys_config_build(&cc, k->cfg, sizeof(k->cfg))) ==
		    0 || blob_write(espfd, mold, KEYS_BLOB_CONFIG, r->user[s],
		    k->cfg, len) != 0) {
			warnx("place world: slot %s's boot image or config is "
			    "not written", slot_name[s]);
			goto out;
		}
		blob_free(&b);
	}
	if (disk_open(espfd, mnew, NULL, &b) != 0 || blob_write(espfd, mold,
	    KEYS_BLOB_DISK, NULL, b.pt, b.ptlen) != 0 || blob_write(espfd,
	    mold, KEYS_BLOB_HOME, NULL, k->home, sizeof(k->home)) != 0 ||
	    share_read(sfd, mnew, k->share, slab) < 0 || blob_write(sfd, mold,
	    KEYS_BLOB_SHARE, NULL, k->share, sizeof(k->share)) != 0) {
		warnx("place world: disk, home or share key is not "
		    "written");
		goto out;
	}
	world_rec_strip(&st->rec);
	if (keys_blob_name(mold, KEYS_BLOB_PLACE, NULL, name) != 0 ||
	    place_rec_store(sfd, name, mold, &st->rec) != 0) {
		warnx("place world: world's record is not written");
		goto out;
	}
	for (i = 0; i < r->nrom; i++)
		if ((len = gpu_rom_rec_seal(mold, &r->rom[i], name, gb,
		    sizeof(gb))) == 0 || provision_replace_at(r->gfd, name, gb,
		    len, NULL) != 0)
			goto gpu;
	for (i = 0; i < r->nnic; i++)
		if ((len = gpu_nic_rec_seal(mold, &r->nic[i], name, gb,
		    sizeof(gb))) == 0 || provision_replace_at(r->gfd, name, gb,
		    len, NULL) != 0)
			goto gpu;
	fill[0] = r->fill;
	fill[1] = "fill";
	fill[2] = "kernels";
	fill[3] = r->kernels;
	fill[4] = NULL;
	if (keys_blob_name(mold, KEYS_BLOB_KERNELS, NULL, name) != 0 ||
	    image_make(sfd, mold, NULL, name, fill) != 0) {
		warnx("place world: world's VM kernels are not laid");
		goto out;
	}
	for (i = 0; i < r->ow.n; i++) {
		if (r->ow.home[i] && r->ow.uid[i][0] != '\0') {
			if (home_make(sfd, mold, k->home, r->ow.lab[i],
			    r->ow.uid[i], r->fill) != 0)
				goto out;
			continue;
		}
		if ((fd = openat(sfd, r->ow.lab[i], O_WRONLY | O_CREAT |
		    O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) {
			warn("place world: image of world");
			goto out;
		}
		(void)close(fd);
	}
	if (fsync(espfd) != 0 || fsync(sfd) != 0 || (r->gfd >= 0 &&
	    fsync(r->gfd) != 0)) {
		warn("place world: fsync");
		goto out;
	}
	rc = 0;
	goto out;
gpu:
	warnx("place world: this box's GPU and NIC approvals are not sealed "
	    "again");
out:
	blob_free(&b);
	explicit_bzero(&cc, sizeof(cc));
	return (rc);
}

/*
 * Each image of the world's with a copy on the place, as place restore
 * takes it back; then each with none, which stays as it was made.
 */
static void
rekey_said(const struct world_rekey *r)
{
	const struct world_imgs	*w = &r->ow;
	size_t			 i;

	for (i = 0; i < w->n && !w->copy[i]; i++)
		continue;
	if (i < w->n)
		printf("  Images, each from copy (swmtool place "
		    "restore HOUR PLACE PATH USER):\n");
	for (i = 0; i < w->n; i++)
		if (w->copy[i])
			printf("  --session %s%s\t(%s)\n", w->sess[i],
			    WORLD_IMG_ROOT(w, i) ? " --root" : "",
			    w->home[i] && w->uid[i][0] != '\0' ?
			    "home, empty until then" : w->vm[i] ?
			    "disk, empty file until then" :
			    "root or home, empty file until then");
	for (i = 0; i < w->n; i++)
		if (!w->copy[i])
			printf("  session %s: no copy of %s on "
			    "place: %s\n", w->sess[i], w->home[i] ? "home" :
			    w->vm[i] ? "disk" : "root", w->home[i] &&
			    w->uid[i][0] != '\0' ? "it starts empty" :
			    "swmtool update-root makes it anew, "
			    "release's");
}

/*
 * The world installed taken over by the world k->st and k->master[1]
 * name, with no VM: rekey_refused, rekey_journal, rekey_blobs; keys.wrap,
 * the commit; then the install's files gone, and each image's restore
 * said.  0, 1 refused, or -1.
 */
static int
world_rekey(struct world_rekey *r, int espfd, int sfd, int *wrote)
{
	const uint8_t	*mnew = r->k->master[0];
	char		*conf;
	size_t		 i;
	int		 renamed = 0, rc;

	if ((conf = strndup((const char *)r->k->st.conf,
	    r->k->st.conflen)) == NULL) {
		warn("place world");
		return (-1);
	}
	rc = rekey_refused(r, espfd, sfd, conf);
	explicit_bzero(conf, strlen(conf));
	free(conf);
	if (rc == 2)
		rekey_said(r);
	if (rc != 0)
		return (rc == 2 ? 0 : 1);
	if (rekey_journal(r, espfd, sfd) != 0 ||
	    rekey_blobs(r, espfd, sfd) != 0)
		return (-1);
	/*
	 * keys.wrap, its slots the world's master's: the commit.  Not sure
	 * on the disk, every file and the journal stay: the next run's
	 * reclaim decides by the keys.wrap there.
	 */
	if (r->crash == PROVISION_CRASH_BEFORE)
		_exit(9);	/* a test's crash: the reclaim's to find */
	if (provision_replace_at(espfd, PROVISION_WRAP_NAME, r->k->wrap,
	    KEYS_WRAP_WIRE_LEN, &renamed) != 0) {
		warnx("place world: %s %s", PROVISION_WRAP_NAME, renamed ?
		    "may not be on disk: run this again, which goes on "
		    "from one there" : "is not written; world is "
		    "install's, run this again");
		*wrote = renamed;
		return (-1);
	}
	*wrote = 1;
	if (r->crash == PROVISION_CRASH_AFTER)
		_exit(9);	/* landed, the journal still there */
	/* What the install held, which nothing opens now. */
	rc = 0;
	for (i = 0; i < r->gone.nesp; i++)
		if (unlink_said(espfd, r->gone.esp[i], "blob of "
		    "install") != 0)
			rc = -1;
	for (i = 0; i < r->gone.nstore; i++)
		if (unlink_said(sfd, r->gone.store[i], "file of "
		    "install") != 0)
			rc = -1;
	for (i = 0; i < r->gone.ngpu; i++)
		if (unlink_said(r->gfd, r->gone.gpu[i], "GPU record of "
		    "install") != 0)
			rc = -1;
	for (i = 0; i < r->nw.n; i++)
		if (r->nw.home[i] && world_points_del(sfd, mnew, r->nw.sess[i],
		    r->nw.lab[i]) != 0)
			rc = -1;
	if (rc == 0)
		(void)unlinkat(sfd, PROVISION_ADDING, 0);
	printf("place world: world this box's again%s.", rc == 0 ? "" :
	    "; some of install's files stay");
	rekey_said(r);
	return (rc);
}

/*
 * The world installed, opened by its slot A (r->user[0] and the master
 * k->master[0]): its slot A config into cfg[0] and r->c[0], its world's
 * name into world, its slots into r->n, its images into r->nw; slot B's
 * credentials asked (or read from newfile: B's line alone) and its config
 * when it has two, the lengths into ul and pl.  0, or 1 said.
 */
static int
restore_install(struct world_rekey *r, const char *newfile, int espfd,
    struct upgrade_blob cfg[UPGRADE_SLOTS], char world[SESSION_NAME_MAX],
    size_t ul[UPGRADE_SLOTS], size_t pl[UPGRADE_SLOTS])
{
	struct world_keys	*k = r->k;
	char			*conf = NULL;
	int			 rc = 1;

	if (blob_open(espfd, k->master[0], KEYS_BLOB_CONFIG, r->user[0], 0,
	    KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg[0]) != 0 ||
	    keys_config_parse(cfg[0].pt, cfg[0].ptlen, &r->c[0]) != 0 ||
	    (conf = strndup((const char *)r->c[0].f[KEYS_CONFIG_CONF],
	    r->c[0].len[KEYS_CONFIG_CONF])) == NULL) {
		warnx("place world: slot A's config does not open");
		goto out;
	}
	if (conf_get(conf, "session_default", NULL, "", NULL, world,
	    SESSION_NAME_MAX) == NULL) {
		warnx("place world: slot A's config names no session_default");
		goto out;
	}
	if ((r->n = conf_slots(conf)) == 0) {
		warnx("place world: slot A's config says no count of "
		    "slots");
		goto out;
	}
	if (world_images(conf, &r->nw) != 0)
		goto out;
	if (r->n == UPGRADE_SLOTS) {
		if (creds("--new", newfile, UPGRADE_SLOTS, UPGRADE_SLOTS,
		    r->user, ul, r->pass, pl) != UPGRADE_SLOTS)
			goto out;
		if ((r->idx[1] = keys_unwrap(&k->kw, r->user[1], r->pass[1],
		    k->master[2])) < 0 || r->idx[1] == r->idx[0] ||
		    timingsafe_bcmp(k->master[0], k->master[2],
		    KEYS_MASTER_LEN) != 0) {
			warnx("place world: slot B does not open this world");
			goto out;
		}
		if (blob_open(espfd, k->master[0], KEYS_BLOB_CONFIG, r->user[1],
		    1, KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD, &cfg[1]) != 0 ||
		    keys_config_parse(cfg[1].pt, cfg[1].ptlen, &r->c[1]) != 0) {
			warnx("place world: slot B's config does not open");
			goto out;
		}
	}
	rc = 0;
out:
	if (conf != NULL)
		explicit_bzero(conf, strlen(conf));
	free(conf);
	return (rc);
}

/*
 * The world's file in the world's directory on the place, opened: by the
 * header under slot A's password, else B's, or by the phrase, asked; a
 * test's file in place of the VM.  Its master into k->master[1], its
 * state into k->st, its home key into k->home.  By the password, the
 * phrase's first words shown, and the owner says yes.  Its images into
 * r->ow, each with whether the place holds a copy of it.  0, or 1 said.
 */
static int
restore_open(struct world_in *in, struct world_rekey *r, const char *world)
{
	struct world_keys	*k = r->k;
	struct keys_place	 p;
	struct backup_vm	 vm;
	struct place_at		 at;
	char			*ans = NULL, *conf = NULL;
	size_t			 i;
	char			 uuid[BACKUP_UUID_TEXT];
	char			 sp[KEYS_PLACE_ADDR_MAX];
	int			 h = 0, s, dfd = -1, fd, rc = 1;

	memset(&p, 0, sizeof(p));
	memset(&vm, 0, sizeof(vm));
	vm.pid = vm.bus = -1;
	at = *in->at;
	if (place_sess_path(at.kind == KEYS_PLACE_USB && at.path != NULL ?
	    at.path : "", world, sp, sizeof(sp)) != 0) {
		warnx("place world: path and world's name are too "
		    "long");
		goto out;
	}
	at.path = sp;
	if (in->phrase && phrase_ask(k->pk) != 0)
		goto out;
	if (in->wfile != NULL) {
		/* A test's: the file as a place holds it, no VM. */
		if ((fd = open(in->wfile, O_RDONLY | O_CLOEXEC)) >= 0) {
			if (read_exact(fd, k->ws.w[0], KEYS_WORLD_LEN,
			    NULL) == 0) {
				k->ws.there[0] = 1;
				k->ws.len[0] = KEYS_WORLD_LEN;
			}
			(void)close(fd);
		}
		h = 1;
	} else if (place_vm(&vm, in->tree, &at, BACKUP_MOUNT_RO, uuid,
	    &dfd) == 0) {
		/* The header takes the password last typed, A's or B's. */
		for (s = 0; !in->phrase && s < r->n && h != 1; s++)
			if ((h = place_hdr_open(&vm, r->pass[s], &p,
			    NULL)) == -2)
				break;
		if (in->phrase)
			h = 1;
		else if (h == 0)
			warnx("place world: no place there: no header in %s",
			    sp);
		else if (h == -1)
			warnx("place world: header opens with neither "
			    "slot's password: another world's place, or "
			    "another password (--phrase)");
		else if (h == -2)
			warnx("place world: backup VM did not answer");
		if (h == 1 && place_world_fetch(&vm, &k->ws) != 0) {
			warnx("place world: backup VM did not answer");
			h = -1;
		}
		if (place_vm_done(&vm, &dfd) != 0)
			h = -1;
	}
	if (h != 1 || world_file_opened(&k->ws, in->phrase ? NULL : p.home,
	    in->phrase ? k->pk : NULL, k->master[1], &k->st, k->body) != 1)
		goto out;
	explicit_bzero(k->pk, sizeof(k->pk));
	explicit_bzero(&k->ws, sizeof(k->ws));
	/* The home's key: the header the world's file keeps. */
	if (keys_place_open(k->st.rec.hdr, KEYS_PLACE_HDR_LEN, NULL,
	    k->st.rec.place.master, &p) != 0) {
		warnx("place world: header world's file keeps does not "
		    "open");
		goto out;
	}
	memcpy(k->home, p.home, sizeof(k->home));
	/* The password path: the owner holds the file to the paper. */
	if (!in->phrase) {
		if (upgrade_phrase_say(k->master[1], 4,
		    "World's recovery phrase begins:\n") == 0)
			ans = ask_line("Is that phrase on your paper "
			    "(yes, no)", "no");
		screen_clear();		/* the phrase's first words */
		if (ans == NULL || strcmp(ans, "yes") != 0) {
			warnx("place world: not world's phrase: refused, "
			    "nothing written");
			goto out;
		}
	}
	/* Its images, each looked for on the place; a test's file has none. */
	if ((conf = strndup((const char *)k->st.conf, k->st.conflen)) == NULL ||
	    world_images(conf, &r->ow) != 0) {
		warnx("place world: world's images");
		goto out;
	}
	for (i = 0; i < r->ow.n; i++)
		r->ow.copy[i] = in->wfile != NULL || place_has_copy(&vm,
		    in->tree, in->at, r->ow.sess[i],
		    WORLD_IMG_ROOT(&r->ow, i) ? PLACE_ROOT_DIR : "");
	rc = 0;
out:
	if (conf != NULL)
		explicit_bzero(conf, strlen(conf));
	free(conf);
	if (dfd >= 0 || vm.pid >= 0)
		(void)place_vm_done(&vm, &dfd);
	free(ans);
	explicit_bzero(&p, sizeof(p));
	return (rc);
}

/*
 * swmtool place world (doc/design-points-later.md, F): the world just
 * installed under in->user (slot A, k->master[0] its master, slot idx0)
 * made the dead box's again: restore_install, restore_open, world_rekey.
 * By the password it runs on a terminal alone (the phrase's words are
 * shown there).  0, 1 refused (said), or -1.
 */
static int
world_restore(struct world_in *in, int espfd, int sfd, struct world_keys *k,
    int idx0, int *wrote)
{
	static struct world_rekey	 r;
	struct upgrade_blob		 cfg[UPGRADE_SLOTS];
	char				 world[SESSION_NAME_MAX];
	size_t				 ul[UPGRADE_SLOTS] = { 0, 0 };
	size_t				 pl[UPGRADE_SLOTS] = { 0, 0 };
	int				 s, rc = 1;

	memset(&r, 0, sizeof(r));
	memset(cfg, 0, sizeof(cfg));
	r.gfd = -1;
	r.k = k;
	r.user[0] = in->user;
	r.pass[0] = in->pass;
	r.idx[0] = idx0;
	r.fill = in->fill;
	r.kernels = in->kernels;
	r.crash = in->crash;
	r.swmdata = in->swmdata;
	r.unlock = in->unlock;
	if (!in->phrase && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)))
		warnx("place world: by password it asks on terminal; run "
		    "it there, or give --phrase");
	else if (restore_install(&r, in->newfile, espfd, cfg, world, ul,
	    pl) == 0 && restore_open(in, &r, world) == 0) {
		if ((r.gfd = gpu_dir_open(in->swmdata, in->unlock)) == -2)
			warnx("place world: this box's GPU and NIC approvals do "
			    "not read: refused, nothing written");
		else
			rc = world_rekey(&r, espfd, sfd, wrote);
	}
	if (r.gfd >= 0)
		(void)close(r.gfd);
	for (s = 0; s < UPGRADE_SLOTS; s++)
		blob_free(&cfg[s]);
	cred_free(r.user[1], ul[1]);
	cred_free(r.pass[1], pl[1]);
	explicit_bzero(k->pk, sizeof(k->pk));
	explicit_bzero(&k->st, sizeof(k->st));
	explicit_bzero(&k->ws, sizeof(k->ws));
	explicit_bzero(k->home, sizeof(k->home));
	explicit_bzero(k->share, sizeof(k->share));
	explicit_bzero(&r, sizeof(r));
	return (rc);
}

/*
 * The first nwords of the world's recovery phrase (doc/design-points-
 * later.md, F), from its master, numbered, four words a line, after head,
 * to the terminal alone (tty_write), never stdout: a stdout that is a
 * log (the stick's update's tee) never holds it.  0, or -1 said.
 */
int
upgrade_phrase_say(const uint8_t *master, int nwords, const char *head)
{
	uint8_t		key[KEYS_PHRASE_KEY_LEN];
	char		w[KEYS_PHRASE_MAX], *p, *sp;
	char		out[KEYS_PHRASE_WORDS * 16];
	size_t		n = 0;
	int		i = 0, rc = -1;

	if (tty_write(head, strlen(head)) != 0) {
		warnx("phrase: shown on terminal alone");
		return (-1);
	}
	keys_phrase_key(master, key);
	keys_phrase_words(key, w);
	explicit_bzero(key, sizeof(key));
	for (p = strtok_r(w, " ", &sp); p != NULL && i < nwords;
	    p = strtok_r(NULL, " ", &sp)) {
		i++;
		n += (size_t)snprintf(out + n, sizeof(out) - n, "%3d %-9s%s", i,
		    p, i % 4 == 0 || i == nwords ? "\n" : "");
	}
	if (tty_write(out, n) == 0)
		rc = 0;
	else
		warn("place phrase");
	explicit_bzero(w, sizeof(w));
	explicit_bzero(out, sizeof(out));
	return (rc);
}

/*
 * The world's recovery phrase, whole: with it a new box opens the world's
 * file on any of its places, the password forgotten.  0, or -1 said.
 */
static int
place_phrase_say(const uint8_t *master)
{
	if (upgrade_phrase_say(master, KEYS_PHRASE_WORDS,
	    "Recovery phrase.  Write it on paper and keep it away from "
	    "box\nand from place: with place it opens "
	    "world's backups with no\npassword.  swmtool place phrase shows "
	    "it again.\n") != 0) {
		warnx("place: run swmtool place phrase there");
		return (-1);
	}
	return (0);
}

/*
 * The phrase shown: its time into the world's record in the store, so
 * F11 takes it as written down, and the store its one time again.  0,
 * or -1 said.
 */
static int
place_phrase_kept(int sfd, const uint8_t *master)
{
	struct keys_place_rec	r;
	char			name[KEYS_BLOB_NAME_LEN + 1];
	int			rc;

	memset(&r, 0, sizeof(r));
	rc = keys_blob_name(master, KEYS_BLOB_PLACE, NULL, name) != 0 ||
	    place_rec_load(sfd, name, master, &r) < 0 ? -1 : 0;
	if (rc == 0) {
		r.phrase = (int64_t)time(NULL);
		rc = place_rec_store(sfd, name, master, &r) != 0 ||
		    session_store_stamp(sfd) != 0 ? -1 : 0;
	}
	explicit_bzero(&r, sizeof(r));
	if (rc != 0)
		warnx("place phrase: time it was shown is not kept");
	return (rc);
}

/*
 * place init, show, phrase and restore, on the ESP (add_on): the world's
 * master, its config and home read; in->pass still whole.  0, or -1 said.
 */
static int
add_place(struct add_in *in, int espfd, const uint8_t *master)
{
	struct keys_place_rec	 rec;
	struct keys_place	 p;
	struct backup_vm	 vm;
	struct upgrade_blob	 hk;
	uint8_t			 hdr[KEYS_PLACE_HDR_LEN];
	uint8_t			 sk[KEYS_SHARE_BLOB_LEN];
	uint8_t			 dk[KEYS_DATA_KEY_LEN];
	const uint8_t		*key;
	char			 uuid[BACKUP_UUID_TEXT], why[160];
	char			 sp[KEYS_PLACE_ADDR_MAX];
	char			 vp[KEYS_PLACE_ADDR_MAX];
	char			 sl[SESSION_IMAGE_LABEL_MAX + 1];
	struct place_at		 at;
	size_t			 al;
	const char		*label;
	uint32_t		 tm;
	uint8_t			 m[KEYS_MASTER_LEN];
	int			 sfd, tfd, dfd = -1, h, rc = -1, adopted = 0;
	int			 had, newkey = 0;

	memset(&hk, 0, sizeof(hk));
	memset(&vm, 0, sizeof(vm));
	memset(&p, 0, sizeof(p));
	memset(sk, 0, sizeof(sk));
	vm.pid = vm.bus = -1;
	/* --share: the world's share in place of its home (decision 33). */
	if (in->share && add_share_home(in, master) != 0)
		return (-1);
	if ((sfd = open(in->store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("place: store");
		return (-1);
	}
	if ((tfd = add_tt_dir(in, master, "place")) < 0) {
		(void)close(sfd);
		return (-1);
	}
	h = place_rec_read(in, tfd, master, &rec);
	if (in->place == 's') {
		if (h >= 0)
			printf("%s\n", h > 0 ? rec.addr : "no place");
		rc = h < 0 ? -1 : 0;
		goto out;
	}
	had = h > 0;
	if (h < 0 || (had && in->place != 'r')) {
		if (had)
			warnx("place: session has place: %s", rec.addr);
		goto out;
	}
	if (had && (rec.flags & KEYS_PLACE_PENDING) != 0) {
		warnx("place restore: password change is under way: boot "
		    "world with place there first");
		goto out;
	}
	if (in->home[0] == '\0') {
		warnx("place init: world has no home to back up");
		goto out;
	}
	label = in->home + sizeof(SESSION_IMAGE_ROOT);
	/* A VM's disk: its own key, as the monitor maps it, not the home's. */
	if (in->derived) {
		if (keys_data_key(master, label, dk) != 0) {
			warnx("place init: disk's key");
			goto out;
		}
	} else if (in->share ? share_read(sfd, master, sk, sl) != 1 :
	    blob_open(espfd, master, KEYS_BLOB_HOME, NULL, UPGRADE_SLOTS,
	    KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD, &hk) != 0 ||
	    hk.ptlen != KEYS_HOME_KEY_LEN) {
		warnx("place init: %s's key does not open", in->share ?
		    "share" : "home");
		goto out;
	}
	key = in->derived ? dk : in->share ? sk : hk.pt;
	if (in->at->kind == KEYS_PLACE_USB && disk_holds(in->esp,
	    in->at->dev)) {
		warnx("place init: %s is boot disk: refused", in->at->dev);
		goto out;
	}
	/*
	 * The session's own directory beneath the path, in plain words: a
	 * disk's beneath its path, a network place's beneath its address
	 * (the path in it already, there before the mount).
	 */
	at = *in->at;
	if (place_sess_path(at.kind == KEYS_PLACE_USB && at.path != NULL ?
	    at.path : "", in->sess != NULL ? in->sess : in->world, sp,
	    sizeof(sp)) != 0) {
		warnx("place init: path and session's name are too "
		    "long");
		goto out;
	}
	/* The share's and a root's: their leaf beneath the session's. */
	if (strlcpy(vp, sp, sizeof(vp)) >= sizeof(vp) || ((in->share ||
	    in->root) && strlcat(vp, in->share ? "/" PLACE_SHARE_DIR :
	    "/" PLACE_ROOT_DIR, sizeof(vp)) >= sizeof(vp))) {
		warnx("place: %s's path is too long", in->share ? "share" :
		    "root");
		goto out;
	}
	at.path = vp;
	if (place_vm(&vm, in->tree, &at, in->place == 'r' ? BACKUP_MOUNT_RO :
	    BACKUP_MOUNT_MAKE, uuid, &dfd) != 0)
		goto out;
	/*
	 * Restore: the place as it is, its header the record's, its home
	 * key and label the home's now; adopted, never written.
	 */
	if (in->place == 'r') {
		if ((h = in->phrase ? place_phrase_opened(&vm, &p, hdr) :
		    place_hdr_opened(&vm, in->pass, &p, hdr)) == 0 &&
		    !in->phrase)
			warnx("place restore: no place there: no header");
		if (h <= 0)
			goto vm;
		/* A world's own place, or none: never a second one. */
		if (had && timingsafe_bcmp(rec.place.names, p.names,
		    sizeof(p.names)) != 0) {
			warnx("place restore: session has place: %s",
			    rec.addr);
			goto vm;
		}
		newkey = timingsafe_bcmp(key, p.home, KEYS_HOME_KEY_LEN) != 0;
		/*
		 * A disk's key is this world's master's: another, and the
		 * copies are another world's (a new box), which only the
		 * world's own keys open.  Never the home key it would replace.
		 */
		if (in->derived && newkey) {
			warnx("place restore: copies are under key this "
			    "world's master does not make: restore world's "
			    "keys first; refused, disk kept");
			goto vm;
		}
		adopted = 1;
		/*
		 * A new key: the other homes, under the one this replaces,
		 * their copies looked at with the place let go, held again
		 * after.  Refused here, nothing is written.
		 */
		for (al = 0; al < in->nother && in->other[al].home[0] == '\0';
		    al++)
			;
		if (newkey && al < in->nother && !in->share) {
			(void)place_vm_done(&vm, &dfd);
			if (place_others_look(in, &vm, in->at) != 0 ||
			    place_vm(&vm, in->tree, &at, BACKUP_MOUNT_RO, uuid,
			    &dfd) != 0)
				goto out;
		}
	} else if ((h = place_make(&vm, in->pass, key, label, &p, hdr, why,
	    sizeof(why))) < 0) {
		/* A place with this home's header already: adopted. */
		warnx("place init: %s: refused", why);
		goto vm;
	} else
		adopted = h > 0;
	if (in->place == 'r' && place_home_take(in, espfd, master, &vm, &p,
	    sfd, tfd, label, newkey) != 0)
		goto vm;
	/* F11's switch, which a none record keeps, kept. */
	tm = rec.flags & KEYS_PLACE_TM;
	memset(&rec, 0, sizeof(rec));
	rec.kind = in->at->kind;
	rec.flags = tm;
	rec.place = p;
	memcpy(rec.hdr, hdr, sizeof(rec.hdr));
	if (in->at->user != NULL)
		(void)strlcpy(rec.user, in->at->user, sizeof(rec.user));
	if (in->at->pass != NULL)
		(void)strlcpy(rec.pass, in->at->pass, sizeof(rec.pass));
	/* Its address the session's directory: the next mount goes there. */
	if (place_rec_addr(rec.addr, sizeof(rec.addr), rec.kind, uuid,
	    in->at->addr, sp) != 0 ||
	    keys_screen_hash(master, in->pass, rec.screen) != 0 ||
	    keys_tt_master(master, in->ttdir, m) != 0 ||
	    place_rec_store(tfd, PLACE_REC, m, &rec) != 0 ||
	    session_store_stamp(sfd) != 0) {
		warnx("place init: session's record of it is not written");
		goto vm;
	}
	rc = 0;
	printf("place: %s at %s\n", adopted ? "adopted, copies kept," :
	    "made", rec.addr);
	/*
	 * The place is made whatever comes of the phrase: off a terminal it
	 * is not shown, and place phrase shows it.
	 */
	if (in->place == 'i' && place_phrase_say(master) == 0)
		(void)place_phrase_kept(sfd, master);
vm:
	if (place_vm_done(&vm, &dfd) != 0)
		rc = -1;
out:
	explicit_bzero(&rec, sizeof(rec));
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(hdr, sizeof(hdr));
	explicit_bzero(m, sizeof(m));
	explicit_bzero(sk, sizeof(sk));
	explicit_bzero(dk, sizeof(dk));
	blob_free(&hk);
	(void)close(tfd);
	(void)close(sfd);
	return (rc);
}

/* A copy on the place, as its manifest says. */
/* A copy's bad chunks, as place_chunks finds them: the first few kept. */
#define PLACE_BAD_KEPT	64
struct place_bad {
	uint64_t	c[PLACE_BAD_KEPT];	/* their indexes */
	uint64_t	n;			/* how many, all told */
	uint64_t	chunk;			/* their size */
};

/*
 * The copy name's chunks off the place, each read whole (its runs' bytes,
 * the holes between zeros) and held to its manifest hash; with fd >= 0,
 * the runs' bytes written there at their offsets, holes left holes.  A
 * chunk not its hash: with bad NULL, said, and -1; else counted into
 * bad, and with fd left a hole, its bytes never written.  0, or -1 said.
 */
static int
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
				n = e - s < BACKUP_READ_MAX ? (uint32_t)(e - s) :
				    BACKUP_READ_MAX;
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

struct place_copy {
	char		name[KEYS_COPY_NAME_LEN + 1];
	char		hour[16];
	uint64_t	seq, size;
	uint64_t	nbad, badat;	/* --check's: bad chunks, the first's byte */
	int		damaged;
};

/*
 * The open place's pins (keys_pins: the copies of an era before a
 * password change) under p's manifest key: pins, or NULL (none there, or
 * none that open: the copies of an era before do not open then).
 */
static const struct keys_pins *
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
static int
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

static int
place_seq_cmp(const void *a, const void *b)
{
	const struct place_copy	*x = a, *y = b;

	return (x->seq < y->seq ? 1 : x->seq > y->seq ? -1 : 0);
}

/*
 * swmtool place list: the place's copies, newest first by sequence: the
 * hour (place open's word), the local time, the size; one whose manifest
 * does not open, "damaged".  A data file with no manifest is an orphan,
 * no copy, and never listed: read-only, no sweep took it.  pass NULL: the
 * place opened by the recovery phrase, asked.  0, or 1 said.
 */
static int
place_list(const char *tree, const struct place_at *at, const char *pass,
    int check)
{
	struct place_bad	 bad;
	struct backup_vm	 vm;
	struct keys_place	 p;
	struct keys_manifest	 m;
	struct place_copy	*c = NULL;
	struct tm		 tm;
	const uint8_t		*runs, *chunks;
	uint8_t			*man = NULL, *pt;
	const struct keys_pins	*pins = NULL;
	char			 uuid[BACKUP_UUID_TEXT], loc[64], *names = NULL;
	size_t			 len, i, n = 0, nn, ptlen;
	time_t			 t;
	int			 dfd = -1, h, rc = 1;

	memset(&vm, 0, sizeof(vm));
	vm.pid = vm.bus = -1;
	if (place_vm(&vm, tree, at, BACKUP_MOUNT_RO, uuid, &dfd) != 0)
		return (1);
	if ((pass == NULL ? place_phrase_opened(&vm, &p, NULL) :
	    place_hdr_opened(&vm, pass, &p, NULL)) <= 0 ||
	    ((pins = place_pins(&vm, &p)), backup_vm_list(&vm, &len)) !=
	    BACKUP_OK ||
	    (names = malloc(len + 1)) == NULL ||
	    (c = calloc(len / (KEYS_COPY_NAME_LEN + 1) + 1, sizeof(*c))) ==
	    NULL || (man = malloc(BACKUP_PAYLOAD_MAX)) == NULL) {
		warnx("place list: place does not open");
		goto out;
	}
	memcpy(names, vm.buf, len);
	for (i = 0; i < len; i += nn + 1) {
		nn = strlen(names + i);
		if (!backup_copy_name_ok(names + i))
			continue;
		(void)snprintf(c[n].name, sizeof(c[n].name), "%s", names + i);
		if ((h = place_manifest(&vm, &p, pins, c[n].name, man,
		    BACKUP_PAYLOAD_MAX, &m, &pt, &ptlen, &runs, &chunks)) > 0)
			continue;
		if (h < 0)
			c[n].damaged = 1;
		else {
			(void)snprintf(c[n].hour, sizeof(c[n].hour), "%s",
			    m.hour);
			c[n].seq = m.seq;
			c[n].size = m.size;
			/* --check: every chunk against the manifest. */
			if (check && place_chunks(&vm, c[n].name, -1, &m,
			    runs, chunks, &bad) != 0) {
				warnx("place list: %s: not checked", m.hour);
				goto out;
			}
			c[n].nbad = check ? bad.n : 0;
			c[n].badat = check && bad.n > 0 ? bad.c[0] * bad.chunk :
			    0;
		}
		n++;
	}
	qsort(c, n, sizeof(*c), place_seq_cmp);
	if (n == 0)
		printf("no copies\n");
	for (i = 0; i < n; i++) {
		if (c[i].damaged) {
			printf("%s  damaged: manifest does not open\n",
			    c[i].name);
			continue;
		}
		loc[0] = '\0';
		if (points_hour_parse(c[i].hour, &t) == 0 &&
		    localtime_r(&t, &tm) != NULL)
			(void)strftime(loc, sizeof(loc), "%Y-%m-%d %H:%M %Z",
			    &tm);
		printf("%s  %s  %llu MiB", c[i].hour, loc,
		    (unsigned long long)(c[i].size >> 20));
		if (c[i].nbad > 0)
			printf("  damaged: %llu chunks not their manifest's, "
			    "first at byte %llu", (unsigned long long)
			    c[i].nbad, (unsigned long long)c[i].badat);
		else if (check)
			printf("  checked");
		printf("\n");
	}
	rc = 0;
out:
	if (place_vm_done(&vm, &dfd) != 0)
		rc = 1;
	explicit_bzero(&p, sizeof(p));
	free(names);
	free(c);
	free(man);
	return (rc);
}

/* A copy's restore in the store: <its name>.open.part. */
#define PLACE_PART_LEN	(KEYS_COPY_NAME_LEN + 16)

/* place open --damaged-ok: the bad chunks said, each a hole now. */
static void
place_bad_say(const struct place_bad *bad)
{
	uint64_t	i;

	printf("place: %llu chunks damaged, zeros in open copy:",
	    (unsigned long long)bad->n);
	for (i = 0; i < bad->n && i < PLACE_BAD_KEPT; i++)
		printf(" %llu", (unsigned long long)(bad->c[i] * bad->chunk));
	printf("%s\n", bad->n > PLACE_BAD_KEPT ? " ..." : "");
}

/* nftw's: the bad chunks, as the home's file system's byte ranges. */
static const struct place_bad	*bad_of;
static uint64_t			 bad_fs0;	/* the file system at */
static uint64_t			 bad_hit;

static int
place_bad_file(const char *path, const struct stat *st, int type,
    struct FTW *ftw)
{
	struct {
		struct fiemap		fm;
		struct fiemap_extent	fe[64];
	}		 x;
	uint64_t	 i, start = 0, ps, pe, bs, be;
	uint32_t	 e;
	int		 fd, hit = 0, last = 0;

	(void)ftw;
	if (type != FTW_F || !S_ISREG(st->st_mode) ||
	    (fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (0);
	while (!hit && !last) {
		memset(&x, 0, sizeof(x));
		x.fm.fm_start = start;
		x.fm.fm_length = FIEMAP_MAX_OFFSET;
		x.fm.fm_extent_count = 64;
		if (ioctl(fd, FS_IOC_FIEMAP, &x.fm) != 0 ||
		    x.fm.fm_mapped_extents == 0)
			break;
		for (e = 0; e < x.fm.fm_mapped_extents && !hit; e++) {
			ps = bad_fs0 + x.fe[e].fe_physical;
			pe = ps + x.fe[e].fe_length;
			for (i = 0; i < bad_of->n && i < PLACE_BAD_KEPT; i++) {
				bs = bad_of->c[i] * bad_of->chunk;
				be = bs + bad_of->chunk;
				if (ps < be && bs < pe)
					hit = 1;
			}
			last = (x.fe[e].fe_flags & FIEMAP_EXTENT_LAST) != 0;
			start = x.fe[e].fe_logical + x.fe[e].fe_length;
		}
	}
	(void)close(fd);
	if (hit) {
		printf("place: damaged: %s\n", path);
		bad_hit++;
	}
	return (0);
}

/*
 * The files of the copy open at d that hold a bad chunk's bytes, each
 * said: by FIEMAP, the file system's offsets, which sit the LUKS2 data
 * offset into the copy.  Bytes no file holds (the file system's own, or
 * free space) are said as such.
 */
static void
place_bad_files(const struct place_bad *bad, const char *d)
{
	bad_of = bad;
	bad_fs0 = (uint64_t)DMCRYPT_LUKS2_OFFSET_SECTORS * 512;
	bad_hit = 0;
	(void)nftw(d, place_bad_file, 16, FTW_PHYS | FTW_MOUNT);
	if (bad->n > PLACE_BAD_KEPT)
		printf("place: only first %d damaged chunks' files said\n",
		    PLACE_BAD_KEPT);
	if (bad_hit == 0)
		printf("place: no file holds damaged chunk: file "
		    "system's own blocks, or free space\n");
}

/*
 * The copy of hour off the open place into the store sfd, as part, a .part
 * as points_clone's clone is, so a boot's sweep takes what a crash left:
 * checked whole against its manifest.  Its fd, or -1 said, no part left.
 */
static int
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
 * place restore's other homes, the world's sessions' besides the
 * restored one, each under the home key the restore replaces: one with
 * a copy of its own on the place (its own directory beneath the path,
 * looked at with the place let go for it) opens for no one until it is
 * restored, and the restore says so; one without is
 * made anew, empty, under the new key (home_remake), with
 * --remake-homes, or the restore is refused before it writes.  0, or
 * -1 said.
 */
static int
place_others_look(struct add_in *in, struct backup_vm *vm,
    const struct place_at *at)
{
	struct add_other *o;
	size_t		 i;
	int		 rc = 0;

	for (i = 0; i < in->nother; i++) {
		o = &in->other[i];
		if (o->home[0] == '\0')
			continue;
		printf("place restore: session %s, home under key this "
		    "restore replaces: own copies looked for\n", o->sess);
		o->copy = place_has_copy(vm, in->tree, at, o->sess, "");
	}
	for (i = 0; i < in->nother; i++) {
		o = &in->other[i];
		if (o->home[0] == '\0')
			continue;
		if (o->copy)
			printf("place restore: session %s: home opens for "
			    "no one until it is restored, from copy: "
			    "swmtool place restore --session %s ...\n",
			    o->sess, o->sess);
		else if (in->remake)
			printf("place restore: session %s: no copy of home "
			    "on place: made anew, empty, under new "
			    "key (--remake-homes)\n", o->sess);
		else {
			warnx("place restore: session %s: no copy of home "
			    "on place, and it would open for no one under "
			    "new key: refused; --remake-homes makes it "
			    "anew, empty", o->sess);
			rc = -1;
		}
	}
	return (rc);
}

/*
 * label made in the store, under key (master's data key when NULL), thin,
 * the store's size, filled by fill's argv.  0, or -1 said.
 */
static int
image_make(int sfd, const uint8_t *master, const uint8_t *key,
    const char *label, const char *const *fill)
{
	struct statvfs	 sv;

	if (fstatvfs(sfd, &sv) != 0) {
		warn("store's size");
		return (-1);
	}
	return (provision_image_make(sfd, master, key, label,
	    (uint64_t)sv.f_blocks * sv.f_frsize, fill));
}

/* label made a home, empty, for uid (image_make), filled by fill.  0, -1. */
static int
home_make(int sfd, const uint8_t *master, const uint8_t *key,
    const char *label, const char *uid, const char *fill)
{
	const char	*argv[5] = { fill, "fill", "home", uid, NULL };

	if (uid[0] == '\0') {
		warnx("home: no uid for it");
		return (-1);
	}
	return (image_make(sfd, master, key, label, argv));
}

/*
 * Session o's home made anew under key, as swmtool world makes one: its
 * points gone (clones of the old home), its image removed, one made
 * empty, filled for its uid, thin, the store's size.  0, or -1 said.
 */
static int
home_remake(struct add_in *in, const uint8_t *master, int sfd,
    const uint8_t *key, const struct add_other *o)
{
	const char	*label = o->home + sizeof(SESSION_IMAGE_ROOT);
	int		 dfd, rc = -1;

	if ((dfd = tt_dir_open(sfd, master, o->sess)) >= 0) {
		rc = points_all_gone(dfd) == 0 && (unlinkat(dfd, POINTS_ANCHOR,
		    0) == 0 || errno == ENOENT) ? 0 : -1;
		(void)close(dfd);
	} else
		rc = errno == ENOENT ? 0 : -1;
	if (rc != 0) {
		warn("place restore: session %s: points", o->sess);
		return (-1);
	}
	if ((unlinkat(sfd, label, 0) != 0 && errno != ENOENT) ||
	    home_make(sfd, master, key, label, o->uid, in->fill) != 0) {
		warnx("place restore: session %s: home is not made anew",
		    o->sess);
		return (-1);
	}
	printf("place restore: session %s: home made anew under new "
	    "key\n", o->sess);
	return (0);
}

/*
 * 1 when the image fd, mapped under key as the home is, holds an XFS
 * superblock, so it opens as a home: a copy whose data is under another
 * key (a place adopted before its key was compared) maps to
 * noise, and a home replaced by it opens for no one.  The mapping is
 * the probe's alone, gone before it answers.
 */
static int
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

/*
 * byol's restore's root (doc/design-byol-timetravel.md, decision 10):
 * where (a disk, nfs:... or smb://<account>@...) opened through agent,
 * byol's ttd-place (place_vm), its header by the place's password, the
 * copy of hour pulled into the images' directory sfd (place_copy_in,
 * home_opens: dom0's place restore's), named the root's image, and
 * mapped as name's by the header's key, the old box's disk key.  pass
 * and cred (an SMB account's) wiped by the caller.  0, or -1 said.
 */
static int
store_root_pull(const char *mapping, const char *name, const char *mnt,
    int sfd, const char *where, const char *hour, const char *agent,
    const char *pass, char *cred)
{
	struct backup_vm	 vm;
	struct place_at		 at;
	struct keys_place	 p;
	uint8_t			 hdr[KEYS_PLACE_HDR_LEN];
	char			 uuid[BACKUP_UUID_TEXT], part[PLACE_PART_LEN];
	char			 user[KEYS_PLACE_USER_MAX];
	char			 sp[KEYS_PLACE_ADDR_MAX];
	const char		*why;
	int			 dfd = -1, nfd = -1, rc = -1, r;

	memset(&at, 0, sizeof(at));
	memset(&p, 0, sizeof(p));
	memset(&vm, 0, sizeof(vm));
	vm.pid = vm.bus = -1;
	at.agent = agent;
	at.uuid = "";
	/* The session's directory, where ttd's make put its header. */
	if (place_sess_path("", PLAN_STORE_SESSION, sp, sizeof(sp)) != 0)
		return (-1);
	at.path = sp;
	if ((r = place_net_parse(where, "", &at.kind, at.addr,
	    sizeof(at.addr), user, sizeof(user), &why)) < 0) {
		warnx("restore: %s: %s", where, why);
		return (-1);
	}
	if (r == 1) {
		at.kind = KEYS_PLACE_USB;
		at.dev = where;
	} else {
		at.user = user;
		at.pass = cred;
	}
	if (place_vm(&vm, NULL, &at, BACKUP_MOUNT_RO, uuid, &dfd) != 0)
		return (-1);
	if (place_hdr_opened(&vm, pass, &p, hdr) <= 0)
		warnx("restore: the place's password opens no header there");
	else if ((nfd = place_copy_in(&vm, &p, hour, sfd, part, NULL)) < 0)
		;
	else if (!home_opens(nfd, p.home)) {
		warnx("restore: the copy does not open under the place's key");
		(void)unlinkat(sfd, part, 0);
	} else if (fsync(nfd) != 0 || renameat2(sfd, part, sfd,
	    PLAN_STORE_ROOT_IMG, RENAME_NOREPLACE) != 0 || fsync(sfd) != 0) {
		warn("restore: the root's image");
		(void)unlinkat(sfd, part, 0);
	} else
		rc = 0;
	if (nfd >= 0)
		(void)close(nfd);
	if (place_vm_done(&vm, &dfd) != 0)
		rc = -1;
	if (rc == 0)
		rc = provision_store_map(mapping, name, mnt, p.home,
		    sizeof(p.home));
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(hdr, sizeof(hdr));
	explicit_bzero(&at, sizeof(at));
	return (rc);
}

int
byol_store_restore(const char *mapping, const char *name, const char *mnt,
    const char *where, const char *hour, const char *agent)
{
	char		 pass[KEYS_PLACE_PASS_MAX + 2], cred[KEYS_PLACE_PASS_MAX + 2];
	time_t		 t;
	uint64_t	 bytes;
	int		 sfd, rc = -1;

	explicit_bzero(pass, sizeof(pass));
	explicit_bzero(cred, sizeof(cred));
	if (mlock(pass, sizeof(pass)) != 0 || mlock(cred, sizeof(cred)) != 0)
		warn("restore: mlock");	/* on: the box may lack the limit */
	/* The place's password, an SMB account's after it: stdin's lines. */
	(void)setvbuf(stdin, NULL, _IONBF, 0);
	if (fgets(pass, sizeof(pass), stdin) == NULL) {
		warnx("restore: no place password on stdin");
		return (-1);
	}
	/* A line longer than its room is refused, never cut. */
	if ((strchr(pass, '\n') == NULL && !feof(stdin)) ||
	    (fgets(cred, sizeof(cred), stdin) != NULL &&
	    strchr(cred, '\n') == NULL && !feof(stdin))) {
		warnx("restore: a place or account password too long");
		explicit_bzero(pass, sizeof(pass));
		explicit_bzero(cred, sizeof(cred));
		return (-1);
	}
	pass[strcspn(pass, "\n")] = '\0';
	cred[strcspn(cred, "\n")] = '\0';
	if (points_hour_parse(hour, &t) != 0)
		warnx("restore: %s: not an hour (YYYYMMDDTHHZ)", hour);
	else if ((sfd = provision_store_fs(mapping, mnt, &bytes)) >= 0) {
		rc = store_root_pull(mapping, name, mnt, sfd, where, hour,
		    agent, pass, cred[0] != '\0' ? cred : NULL);
		(void)close(sfd);
	}
	explicit_bzero(pass, sizeof(pass));
	explicit_bzero(cred, sizeof(cred));
	return (rc);
}

/*
 * place restore: the copy of in->hour of the open place p in place of the
 * world's home, the file label in the store sfd, once it opens as a home
 * under p's key (home_opens).  A new box (newkey): the
 * home is under p's home key from here on, and the world's points in tfd
 * go, of the home it had under the key it had, every page of them, and
 * only then is the key sealed: a crash between the two is redone with
 * the key still the old one, so the points go on the retry; the other
 * way round the retry took the sealed key for the same home and kept
 * points that open under no key.  The same home: its points stay, a way
 * back.  The anchor goes either way, before the home (home_put): the
 * home is no longer the one it was cloned from.  A crash at any step is
 * redone whole: the place's
 * record, the caller's and written last, says it is done.  0, or -1
 * said.
 */
static int
place_home_take(struct add_in *in, int espfd, const uint8_t *master,
    struct backup_vm *vm, const struct keys_place *p, int sfd, int tfd,
    const char *label, int newkey)
{
	struct stat		 st;
	struct timespec		 ts[2];
	char			 part[PLACE_PART_LEN];
	size_t			 i;
	int			 fd, nfd = -1, rc = -1;

	if ((fd = openat(sfd, label, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    fstat(fd, &st) != 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
		warn("place restore: home: not in store, or in use");
		goto out;
	}
	if ((nfd = place_copy_in(vm, p, in->hour, sfd, part, NULL)) < 0)
		goto out;
	if (!home_opens(nfd, p->home)) {
		warnx("place restore: copy does not open as home under "
		    "place's key: refused, home kept");
		(void)unlinkat(sfd, part, 0);
		goto out;
	}
	if (home_put("place restore", in, master, sfd, tfd, label, nfd, part,
	    &st) != 0)
		goto out;
	if (!newkey) {
		rc = 0;
		goto out;
	}
	/* Every point, one ahead of this box's clock too. */
	if (points_all_gone(tfd) != 0) {
		warn("place restore: points");
		goto out;
	}
	/*
	 * The other sessions' homes without a copy: made anew under the new
	 * key before it is sealed, so a crash between is redone whole.  The
	 * share's key is the share's alone.
	 */
	for (i = 0; i < in->nother && !in->share; i++)
		if (in->other[i].home[0] != '\0' && !in->other[i].copy &&
		    home_remake(in, master, sfd, p->home, &in->other[i]) != 0)
			goto out;
	if (strcmp(hook(in->esp, "SWM_FAULT", "", "fault"),
	    "restore-mid") == 0) {
		warnx("place restore: test hook: stopped between "
		    "points and key");
		goto out;
	}
	if (in->share ? share_key_seal(sfd, master, p->home) != 0 :
	    blob_write(espfd, master, KEYS_BLOB_HOME, NULL, p->home,
	    KEYS_HOME_KEY_LEN) != 0) {
		warnx("place restore: %s's key is not sealed", in->share ?
		    "share" : "home");
		goto out;
	}
	/* The ESP changed: its closing step, its one time and its twin. */
	if (!in->share) {
		if (provision_now(&ts[0]) != 0)
			goto out;
		ts[1] = ts[0];
		if (appliance_esp_close(espfd, ts, 0) != 0) {
			warnx("place restore: ESP's times: not one");
			goto out;
		}
	}
	rc = 0;
out:
	if (nfd >= 0)
		(void)close(nfd);
	if (fd >= 0)
		(void)close(fd);
	return (rc);
}

/*
 * swmtool place open: the copy of hour restored into the store, checked
 * whole against its manifest, mapped under the home key the place's
 * header holds, its file unlinked, and mounted read-only at top/place,
 * beside an open of the world at top or alone.  0, or 1 said.
 */
static int
place_open(const char *tree, const struct place_at *at, const char *hour,
    const char *store, const char *top, const char *pass, int damaged_ok)
{
	struct place_bad	 bad;
	struct backup_vm	 vm;
	struct keys_place	 p;
	struct dmcrypt		 dc;
	char			 uuid[BACKUP_UUID_TEXT];
	char			 part[PLACE_PART_LEN], d[ADD_PATH_MAX];
	char			 n[ADD_PATH_MAX];
	int			 dfd = -1, sfd = -1, fd = -1, made = 0, rc = 1;
	int			 placed = 0, mapped, h;

	memset(&vm, 0, sizeof(vm));
	vm.pid = vm.bus = -1;
	memset(&p, 0, sizeof(p));
	if ((sfd = open(store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("place open: store %s", store);
		return (1);
	}
	/* Beside an open of the world, or alone: top/place its own. */
	(void)snprintf(d, sizeof(d), "%s/%s", top, add_part[ADD_PLACE]);
	made = ((void)mkdir("/mnt", 0755), mkdir(top, 0700)) == 0;
	if ((!made && errno != EEXIST) || mkdir(d, 0755) != 0) {
		warn("place open: %s: open already, or no /mnt", d);
		goto out;
	}
	placed = 1;
	if (place_vm(&vm, tree, at, BACKUP_MOUNT_RO, uuid, &dfd) != 0)
		goto out;
	if ((h = pass == NULL ? place_phrase_opened(&vm, &p, NULL) :
	    place_hdr_opened(&vm, pass, &p, NULL)) == 0 && pass != NULL)
		warnx("place open: no place there: no header");
	if (h <= 0 || (fd = place_copy_in(&vm, &p, hour, sfd, part,
	    damaged_ok ? &bad : NULL)) < 0)
		goto out;
	if (damaged_ok && bad.n > 0)
		place_bad_say(&bad);
	if (place_vm_done(&vm, &dfd) != 0)
		goto gone;
	(void)snprintf(n, sizeof(n), "%s/.store", top);
	if (made && symlink(store, n) != 0)
		goto gone;
	(void)snprintf(n, sizeof(n), "%s/.%s", top, add_part[ADD_PLACE]);
	/*
	 * Mapped and mounted as open --point mounts a point: read-only, its
	 * log replayed, checked whole above, so the replay writes
	 * into the restored file alone; norecovery would show stale metadata
	 * over new data.
	 */
	mapped = dmcrypt_open(fd, p.home, KEYS_HOME_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, n, DMCRYPT_OPEN_PREFIX, &dc) == 0;
	fd = -1;		/* dmcrypt_open's, mapped or not */
	(void)unlinkat(sfd, part, 0);
	if (!mapped) {
		warnx("place open: copy does not map");
		goto out;
	}
	if (mount(n, d, "xfs", MS_RDONLY | MS_NOSUID | MS_NODEV, "nouuid") !=
	    0) {
		warn("place open: copy does not open as home");
		goto out;
	}
	placed = made = 0;
	rc = 0;
	printf("place: copy of %s is open, read-only, at %s\n", hour, d);
	if (damaged_ok && bad.n > 0)
		place_bad_files(&bad, d);
	goto out;
gone:
	(void)unlinkat(sfd, part, 0);
out:
	if (fd >= 0)
		(void)close(fd);
	(void)place_vm_done(&vm, &dfd);
	explicit_bzero(&p, sizeof(p));
	if (made)
		(void)add_close(top);
	else if (placed)
		(void)close_part(top, ADD_PLACE);
	if (sfd >= 0)
		(void)close(sfd);
	return (rc);
}

/*
 * The place a user names: a disk, its file system uuid (NULL: the disk's
 * one), or "nfs:<IP>:/<export>" or "smb://[<user>@]<IP>/<share>", with
 * path in it, into at; a network's through tap and ip.  0, or -1 said.
 */
static int
place_at_parse(struct place_at *at, const char *where, const char *path,
    const char *uuid, const char *tap, const char *ip)
{
	struct in_addr	 a;
	const char	*why;
	char		 host[INET_ADDRSTRLEN], user[KEYS_PLACE_USER_MAX];
	int		 n;

	memset(at, 0, sizeof(*at));
	at->dev = where;
	at->path = path;
	at->uuid = uuid != NULL ? uuid : "";
	/* As the agent writes one (uuid_text): lower hex and dashes. */
	if (strlen(at->uuid) >= BACKUP_UUID_TEXT || strspn(at->uuid,
	    "0123456789abcdef-") != strlen(at->uuid) || (uuid != NULL &&
	    *uuid == '\0')) {
		warnx("place: --uuid %s: not file system's UUID", at->uuid);
		return (-1);
	}
	n = place_net_parse(where, path, &at->kind, at->addr, sizeof(at->addr),
	    user, sizeof(user), &why);
	if (n == 1) {
		at->kind = KEYS_PLACE_USB;
		if (tap != NULL || ip != NULL) {
			warnx("place: %s: disk takes no --tap or --ip", where);
			return (-1);
		}
		return (0);
	}
	if (uuid != NULL) {
		warnx("place: %s: network place takes no --uuid", where);
		return (-1);
	}
	if (n < 0) {
		warnx("place: %s: %s", where, why);
		return (-1);
	}
	if (user[0] != '\0' && (at->user = strdup(user)) == NULL) {
		warn("place");
		return (-1);
	}
	at->ulen = at->user != NULL ? strlen(at->user) : 0;
	if (tap == NULL || ip == NULL) {
		warnx("place: %s: network place takes --tap and --ip, "
		    "VM's NIC", where);
		return (-1);
	}
	/* swm-vmm's rule (netip_addr): the VM's address a client block's. */
	n = (int)strcspn(ip, ":");
	if (n == 0 || (size_t)n >= sizeof(host) || (memcpy(host, ip,
	    (size_t)n), host[n] = '\0', inet_pton(AF_INET, host, &a)) != 1 ||
	    ntohl(a.s_addr) >> (32 - BUS_NET_BLOCK_BITS) != BUS_NET_BLOCK >>
	    (32 - BUS_NET_BLOCK_BITS)) {
		warnx("place: --ip %s: not <client>::<gateway>:<netmask>"
		    ":::off, client in 100.64.0.0/10", ip);
		return (-1);
	}
	at->tap = tap;
	at->ip = ip;
	return (0);
}

/*
 * A place: disk, nfs:<IP>:/<export> or smb://<account>@<IP>/<share>; at
 * it, a disk's --uuid, a network place's --tap and --ip, an SMB share's
 * --account.
 */
#define PLACE_USE_AT	"[--uuid <uuid> | --tap <tap> --ip <kernel ip=> " \
	"[--account <file>]]"
#define PLACE_USE_PLACE	"disk|nfs:<IP>:/<export>|" \
	"smb://<account>@<IP>/<share> <path>"

static const struct usage_line	place_use[] = {
	{ "init", "init [--passwords <file>] [--esp <dev>] [--session <name>] "
	    PLACE_USE_AT " <user> " PLACE_USE_PLACE },
	{ "show", "show [--passwords <file>] [--esp <dev>] <user>" },
	{ "phrase", "phrase [--passwords <file>] [--esp <dev>] <user>" },
	{ "list", "list [--passwords <file>] [--session <name>] "
	    "[--share | --root] [--check] [--phrase] " PLACE_USE_AT " "
	    PLACE_USE_PLACE " <user>" },
	{ "open", "open [--passwords <file>] [--store <dir>] "
	    "[--session <name>] [--share] [--damaged-ok] [--phrase] "
	    PLACE_USE_AT " <hour> " PLACE_USE_PLACE " <user>" },
	{ "restore", "restore [--passwords <file>] [--esp <dev>] "
	    "[--session <name>] [--share | --root] [--remake-homes] [--phrase] "
	    PLACE_USE_AT " <hour> " PLACE_USE_PLACE " <user>" },
	{ "world", "world [--passwords <file>] [--esp <dev>] [--new <file>] "
	    "[--phrase] " PLACE_USE_AT " " PLACE_USE_PLACE " <user>" },
};

/* sub's usage line, or every sub's (usage_of). */
static void
usage_place(const char *sub)
{
	usage_of("place", sub, place_use, sizeof(place_use) /
	    sizeof(place_use[0]));
}

/*
 * place world's run (world_restore): the world user's slot A opens,
 * re-keyed to its own master off the place at; the lock, the reclaim
 * and the stamps world_on's.  wfile, a test's: the world's file read
 * from it, no VM.  0, or -1.
 */
static int
place_world_run(const char *esp, const char *efi, const struct place_at *at,
    const char *tree, int phrase, const char *newfile, const char *wfile,
    char *user, char *pass)
{
	struct world_in	w;
	char		*self;
	char		*kernp = NULL;
	int		 rc;

	memset(&w, 0, sizeof(w));
	w.wfile = wfile;
	w.act = "restore";
	w.at = at;
	w.tree = tree;
	w.phrase = phrase;
	w.newfile = newfile;
	w.efi = efi;
	w.user = user;
	w.pass = pass;
	w.swmdata = hook(esp, "SWM_SWMDATA", SESSION_SWMDATA_ROOT,
	    "swmdata mounts at");
	w.unlock = unlock_node(esp);
	if ((self = exe_near(NULL)) == NULL)
		return (-1);
	w.fill = hook(esp, "SWM_FILL", self, "images are filled by");
	w.crash = crash_hook(esp);
	rc = (w.kernels = own_repo(esp, 1, &kernp)) == NULL ||
	    (w.store = store_on(esp)) == NULL || provision_now(&w.stamp) !=
	    0 ? -1 : upgrade_mounted(esp, efi, world_on, &w);
	free(self);
	free(kernp);
	return (rc);
}

/*
 * swmtool place init [--passwords F] [--esp DEV] [AT] USER PLACE PATH
 * swmtool place show [--passwords F] [--esp DEV] USER
 * swmtool place phrase [--passwords F] [--esp DEV] USER
 * swmtool place list [--passwords F] [--session S] [--share | --root]
 *     [--check] [--phrase] [AT] PLACE PATH USER
 * swmtool place open [--passwords F] [--store DIR] [--session S] [--share]
 *     [--damaged-ok] [--phrase] [AT] HOUR PLACE PATH USER
 * swmtool place restore [--passwords F] [--esp DEV] [--session S]
 *     [--share | --root] [--remake-homes] [--phrase] [AT] HOUR PLACE PATH
 *     USER
 * swmtool place world [--passwords F] [--esp DEV] [--new F] [--phrase] [AT]
 *     PLACE PATH USER
 *
 * A session's copies are in its own directory beneath PATH, PATH/S in
 * plain words: init's S the world's own session (its config's); list's
 * and open's --session's, or none given USER's.  The world's share's are
 * in PATH/S/share (decision 33): list's and open's --share.
 * AT: a disk's --uuid U, its file system (none: the disk's one); a
 * network's --tap T --ip V, the user's tap and the VM's ip= on it, and an
 * SMB share's account password from --account F (its line "account
 * password", as --passwords), or asked.  A TEST build's --tree DIR and
 * --vmlog F: the VM booted from DIR, its console into F.
 */
int
cmd_place(int argc, char **argv)
{
	struct add_in	 in;
	struct place_at	 at;
	char		 dev[UPGRADE_DEV_MAX], top[PATH_MAX], *user;
	char		*pass = NULL;
	char		 sp[KEYS_PLACE_ADDR_MAX];
	const char	*passfile = NULL, *esp = NULL, *store = NULL, *efi;
	const char	*verb, *tap = NULL, *ip = NULL, *acct = NULL;
	const char	*sess = NULL;
	const char	*tree = SESSION_TREE_ROOT, *vmlog = NULL, *uuid = NULL;
	char		*self = NULL;
	size_t		 ulen = 0, plen = 0;
	time_t		 t;
	int		 i, n, restore, remake = 0, test = 0, rc = 1;
	int		 damaged_ok = 0, check = 0, share = 0, root = 0;
	int		 phrase = 0;
	const char	*newfile = NULL;
	const char	*wfile = NULL;

	if (argc < 2) {
		usage_place(NULL);
		return (2);
	}
	verb = argv[1];
	/* --tree and --vmlog, a test's: a TEST-key build's alone. */
	(void)appliance_release_key(&test);
	for (i = 2; i + 1 < argc && argv[i][0] == '-'; i++)
		if (strcmp(argv[i], "--passwords") == 0)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--esp") == 0)
			esp = argv[++i];
		else if (strcmp(argv[i], "--store") == 0)
			store = argv[++i];
		else if (strcmp(argv[i], "--tap") == 0)
			tap = argv[++i];
		else if (strcmp(argv[i], "--ip") == 0)
			ip = argv[++i];
		else if (strcmp(argv[i], "--account") == 0)
			acct = argv[++i];
		else if (strcmp(argv[i], "--uuid") == 0)
			uuid = argv[++i];
		else if (strcmp(argv[i], "--session") == 0)
			sess = argv[++i];
		else if (strcmp(argv[i], "--remake-homes") == 0)
			remake = 1;
		else if (strcmp(argv[i], "--share") == 0)
			share = 1;
		else if (strcmp(argv[i], "--root") == 0)
			root = 1;
		else if (strcmp(argv[i], "--phrase") == 0)
			phrase = 1;
		else if (strcmp(argv[i], "--new") == 0)
			newfile = argv[++i];
		else if (strcmp(argv[i], "--world-file") == 0 && test)
			wfile = argv[++i];
		else if (strcmp(argv[i], "--damaged-ok") == 0)
			damaged_ok = 1;
		else if (strcmp(argv[i], "--check") == 0)
			check = 1;
		else if (strcmp(argv[i], "--tree") == 0 && test)
			tree = argv[++i];
		else if (strcmp(argv[i], "--vmlog") == 0 && test)
			vmlog = argv[++i];
		else
			break;
	memset(&at, 0, sizeof(at));
	n = strcmp(verb, "init") == 0 ? 3 : strcmp(verb, "show") == 0 ||
	    strcmp(verb, "phrase") == 0 ? 1 :
	    strcmp(verb, "list") == 0 || strcmp(verb, "world") == 0 ? 3 :
	    strcmp(verb, "open") == 0 ||
	    strcmp(verb, "restore") == 0 ? 4 : 0;
	restore = strcmp(verb, "restore") == 0;
	if (n == 0 || (damaged_ok && strcmp(verb, "open") != 0) ||
	    (check && strcmp(verb, "list") != 0) || i + n != argc || (store != NULL &&
	    strcmp(verb, "open") != 0) || (esp != NULL &&
	    (strcmp(verb, "list") == 0 || strcmp(verb, "open") == 0)) ||
	    (sess != NULL && strcmp(verb, "list") != 0 &&
	    strcmp(verb, "open") != 0 && strcmp(verb, "init") != 0 &&
	    !restore) || (remake && !restore) ||
	    (phrase && !restore && strcmp(verb, "world") != 0 &&
	    strcmp(verb, "list") != 0 && strcmp(verb, "open") != 0) ||
	    (wfile != NULL && (strcmp(verb, "world") != 0 || !phrase)) ||
	    (newfile != NULL && strcmp(verb, "world") != 0) ||
	    (share && strcmp(verb, "list") != 0 &&
	    strcmp(verb, "open") != 0 && !restore) ||
	    /* A root's copies listed or restored, never opened (design D). */
	    (root && (share || (strcmp(verb, "list") != 0 && !restore))) ||
	    ((strcmp(verb, "show") == 0 || strcmp(verb, "phrase") == 0) &&
	    (tap != NULL || ip != NULL || acct != NULL || uuid != NULL))) {
		usage_place(verb);
		return (2);
	}
	/*
	 * The world's name, not a path: last, or first for init, show and
	 * phrase.
	 */
	user = argv[strcmp(verb, "init") == 0 || strcmp(verb, "show") == 0 ||
	    strcmp(verb, "phrase") == 0 ? i : argc - 1];
	if (user[0] == '.' || user[0] == '\0' || strchr(user, '/') != NULL ||
	    ((strcmp(verb, "open") == 0 || restore) &&
	    points_hour_parse(argv[i], &t) != 0)) {
		warnx("place: %s: not world's name%s", user,
		    strcmp(verb, "open") == 0 || restore ? ", or not hour" :
		    "");
		return (2);
	}
	if (as_root("place", "place's disk, store") != 0)
		return (1);
	/* The place: init's after the world, list's first, open's after HOUR. */
	if (strcmp(verb, "show") != 0 && strcmp(verb, "phrase") != 0) {
		n = strcmp(verb, "init") == 0 || strcmp(verb, "open") == 0 ||
		    restore ? i + 1 : i;
		if (place_at_parse(&at, argv[n], argv[n + 1], uuid, tap,
		    ip) != 0)
			goto out;
		at.vmlog = vmlog;
		if (at.kind != KEYS_PLACE_SMB && acct != NULL) {
			warnx("place: --account is SMB share's");
			goto out;
		}
		if (at.kind == KEYS_PLACE_SMB && ((at.pass = acct != NULL ?
		    pass_read("--account", acct, at.user, &at.plen) :
		    ask_keep(ask_secret, "Share's password",
		    &at.plen)) == NULL ||
		    at.plen >= KEYS_PLACE_PASS_MAX)) {
			if (at.pass != NULL)
				warnx("place: share's password is too long");
			goto out;
		}
	}
	/* list and open by the phrase ask no password: the place is all. */
	if ((user = cred_keep(user, &ulen)) == NULL || (!(phrase &&
	    (strcmp(verb, "list") == 0 || strcmp(verb, "open") == 0)) &&
	    (pass = pass_read("--passwords", passfile, user, &plen)) == NULL)) {
		cred_free(user, ulen);
		goto out;
	}
	/* list's and open's: the session's directory beneath the path. */
	if ((strcmp(verb, "list") == 0 || strcmp(verb, "open") == 0) &&
	    place_sess_path(at.kind == KEYS_PLACE_USB && at.path != NULL ?
	    at.path : "", sess != NULL ? sess : user, sp, sizeof(sp)) != 0) {
		warnx("place: %s: not session's name, or path too long",
		    sess != NULL ? sess : user);
		cred_free(user, ulen);
		cred_free(pass, plen);
		goto out;
	} else if ((share || root) && strlcat(sp, share ? "/" PLACE_SHARE_DIR :
	    "/" PLACE_ROOT_DIR, sizeof(sp)) >= sizeof(sp)) {
		warnx("place: %s's path is too long", share ? "share" :
		    "root");
		cred_free(user, ulen);
		cred_free(pass, plen);
		goto out;
	} else if (strcmp(verb, "list") == 0 || strcmp(verb, "open") == 0)
		at.path = sp;
	if (strcmp(verb, "list") == 0)
		rc = place_list(tree, &at, phrase ? NULL : pass, check);
	else if (strcmp(verb, "open") == 0) {
		(void)snprintf(top, sizeof(top), "/mnt/%s", user);
		rc = place_open(tree, &at, argv[i],
		    store != NULL ? store : SESSION_IMAGE_ROOT, top, pass,
		    damaged_ok);
	} else if ((esp = esp_of("place", esp, dev, &efi)) != NULL) {
		if (strcmp(verb, "world") == 0) {
			rc = place_world_run(esp, efi, &at, tree, phrase,
			    newfile, wfile, user, pass) != 0;
			goto done;
		}
		memset(&in, 0, sizeof(in));
		in.sfd = -1;
		for (n = 0; n < ADD_ROOTS_MAX; n++)
			in.r[n].fd = -1;
		in.place = verb[0];
		in.esp = esp;
		in.tree = tree;
		in.user = user;
		in.pass = pass;
		in.at = &at;
		in.sess = sess;
		in.share = share;
		in.root = root;
		in.hour = restore ? argv[i] : NULL;
		in.remake = remake;
		in.phrase = phrase;
		if ((self = exe_near(NULL)) == NULL)
			goto out;
		in.fill = hook(esp, "SWM_FILL", self, "images are filled "
		    "by");
		if ((in.store = store_on(esp)) != NULL)
			rc = upgrade_mounted(esp, efi, add_on, &in) != 0;
		user = in.user;
		pass = in.pass;
	}
done:
	cred_free(user, ulen);
	cred_free(pass, plen);
out:
	free(self);
	free(at.user);
	cred_free(at.pass, at.plen);
	return (rc);
}

/* cmd_add's commands, each its own usage: said alone, on its misuse. */
static const struct usage_line	add_usages[] = {
	{ "add", "add [--passwords <file>] [--esp <dev>] [--repo <url>] "
	    "[--session <name>] <user> <pkg> ..." },
	{ "update-root", "update-root [--passwords <file>] [--esp <dev>] "
	    "[--repo <url>] [--kernels <dir|url>] <user>" },
	{ "open", "open [--rw] [--point <n>] [--passwords <file>] "
	    "[--esp <dev>] [--session <name>] <user>" },
	{ "close", "close <user>" },
	{ "points", "points [--share | --root] [--back <n>] "
	    "[--passwords <file>] [--esp <dev>] [--session <name>] <user>" },
	{ "unlock", "unlock [--passwords <file>] [--esp <dev>] <user>" },
	{ "share", "share [--passwords <file>] [--esp <dev>] "
	    "join|part <user> <session>" },
};

int
cmd_add(int argc, char **argv)
{
	struct add_in	 in;
	struct prov_sig	 sig;
	struct dmcrypt	 dc;
	char		*end;
	char		 dev[UPGRADE_DEV_MAX], *p;
	char		 top[PATH_MAX], *ownp = NULL, *asked = NULL;
	char		*kernp = NULL, ktmp[PATH_MAX] = "", sd[PATH_MAX];
	char		 part[NAME_MAX + 1];
	const char	*passfile = NULL, *esp = NULL, *efi, *kgiven = NULL;
	const char	*swpart = NULL, *store, *mnt = NULL;
	const char	*cmd = argv[0];	/* argv shifts past --rw and the like */
	size_t		 ulen = 0, plen = 0;
	int		 i, n, rc = 1, shut = strcmp(argv[0], "close") == 0;
	int		 sh = strcmp(argv[0], "share") == 0, roots, opens;

	memset(&in, 0, sizeof(in));
	memset(&dc, 0, sizeof(dc));
	in.sfd = -1;
	for (n = 0; n < ADD_ROOTS_MAX; n++)
		in.r[n].fd = -1;
	in.kr.fd = -1;
	in.gfd = -1;
	in.open = strcmp(argv[0], "open") == 0;
	in.update = strcmp(argv[0], "update-root") == 0;
	in.sys = "/sys";
	in.unlock = strcmp(argv[0], "unlock") == 0;
	in.points = strcmp(argv[0], "points") == 0;
	/* points --share: the world's share's points, not its home's. */
	if ((in.share = in.points && argc > 2 && strcmp(argv[1],
	    "--share") == 0)) {
		argc--;
		argv++;
	}
	/* points --root: the session's root's (design-points-later.md, D). */
	if ((in.root = in.points && !in.share && argc > 2 &&
	    strcmp(argv[1], "--root") == 0)) {
		argc--;
		argv++;
	}
	if ((in.rw = in.open && argc > 2 && strcmp(argv[1], "--rw") == 0)) {
		argc--;
		argv++;
	}
	/*
	 * open --point's row of swmtool points, 1 the newest: read-only;
	 * points --back's, the home rolled back to it.
	 */
	if (argc > 3 && ((in.open && strcmp(argv[1], "--point") == 0) ||
	    (in.points && strcmp(argv[1], "--back") == 0))) {
		in.ptn = strtol(argv[2], &end, 10);
		if (argv[2][0] < '1' || argv[2][0] > '9' || *end != '\0' ||
		    in.ptn > POINTS_MAX) {
			warnx("%s: %s %s: not number swmtool points gives",
			    argv[0], argv[1], argv[2]);
			return (2);
		}
		argc -= 2;
		argv += 2;
	}
	for (i = 1; i + 2 < argc && argv[i][0] == '-'; i++)
		if (strcmp(argv[i], "--passwords") == 0)
			passfile = argv[++i], esp_ask = 0;
		else if (strcmp(argv[i], "--esp") == 0)
			esp = argv[++i];
		else if (strcmp(argv[i], "--repo") == 0)
			in.repo = argv[++i];
		else if (strcmp(argv[i], "--session") == 0)
			in.sess = argv[++i];
		else if (in.update && strcmp(argv[i], "--kernels") == 0)
			kgiven = argv[++i];
		else
			break;
	/* share's words: join U S, part U S -- one session of a world. */
	n = !sh || i >= argc ? 0 : (strcmp(argv[i], "join") == 0 ||
	    strcmp(argv[i], "part") == 0) && i + 2 < argc &&
	    answer_valid_world_name(argv[i + 2]) ? 3 : 0;
	/* open's and close's world, at /mnt/<user>: a name, not a path. */
	if (i >= argc || argv[i][0] == '-' || (sh ? n == 0 || i + n != argc :
	    in.open || shut || in.unlock || in.update || in.points ?
	    i + 1 != argc ||
	    argv[i][0] == '.' || argv[i][0] == '\0' ||
	    strchr(argv[i], '/') != NULL :
	    i + 2 > argc) || (in.repo != NULL && (in.open || shut || sh ||
	    in.unlock || in.points ||
	    !answer_valid("repo", in.repo))) || (in.sess != NULL &&
	    ((in.open && in.ptn != 0) || shut || sh || in.unlock ||
	    in.update || (in.points && in.share) ||
	    !answer_valid_world_name(in.sess)))) {
		usage_of(NULL, cmd, add_usages, sizeof(add_usages) /
		    sizeof(add_usages[0]));
		return (2);
	}
	(void)snprintf(top, sizeof(top), "/mnt/%s", in.open || shut ?
	    argv[i] : "");
	/* The answer's rule for a world's apps: no word is an option. */
	for (in.pkg = argv + i + 1; !sh && !in.unlock &&
	    (p = in.pkg[in.npkg]) != NULL;
	    in.npkg++)
		if (*p == '\0' || strchr(p, ',') != NULL ||
		    !answer_valid("world_apps", p)) {
			warnx("add: %s: not package name", p);
			return (2);
		}
	if (as_root(argv[0], "it mounts ESP and root") != 0)
		return (1);
	if (shut && access(top, F_OK) != 0)
		warnx("close: that world is not open");
	else if (shut && (rc = add_close(top)) == 0)
		printf("world is closed\n");
	if (shut)
		return (rc);
	/*
	 * swmdata open (an unlock's): its disk's ESP, none asked; --esp
	 * another disk's refused below (store_on).  Shut: open, points and
	 * share refused before a question; add and update-root open it
	 * themselves, as update does.  The ESP asked: dom0's the default.
	 */
	roots = !in.open && !in.unlock && !in.points && !sh;
	store = esp == NULL ? store_unnamed() : NULL;
	if (store != NULL && access(store, F_OK) == 0) {
		if (store_disk(store, sd, part) != 0) {
			warnx("%s: swmdata's disk not found", store);
			return (1);
		}
		swpart = part;
	} else if (store != NULL && !roots && !in.unlock) {
		warnx("%s: swmdata not open: swmtool unlock first", store);
		return (1);
	}
	if ((esp = esp_at(argv[0], esp, swpart, "ESP", "dom0", dev,
	    &efi)) == NULL)
		return (1);
	in.esp = esp;		/* its test hooks, as place's */
	/* unlock's store is not there yet: the others', on the ESP's disk. */
	opens = roots && access(hook(esp, "SWM_STORE", SESSION_IMAGE_ROOT,
	    "store is"), F_OK) != 0;
	if (!in.unlock && !opens && (in.store = store_on(esp)) == NULL)
		return (1);
	in.xbps = hook(esp, "SWM_XBPS", ADD_XBPS, "xbps-install is");
	if (sh)
		return (share_run(argv + i, passfile, esp, efi, in.store));
	/* add's and update's: the worlds' repo, bound into the jail. */
	if (!in.open && !in.unlock && !in.points && (in.own = own_repo(esp,
	    0, &ownp)) == NULL) {
		free(ownp);
		return (1);
	}
	/* update's VM kernels: rescue's copy, --kernels' dir or URL. */
	if (in.update && (in.kernels = kernels_src(esp, kgiven, &kernp,
	    ktmp)) == NULL)
		goto out;
	/* No --repo, and the password asked, not read: the repo asked too. */
	if (!in.open && !in.unlock && !in.points && passfile == NULL &&
	    in.repo == NULL && (asked = repo_ask()) != NULL)
		in.repo = asked;
	/* The password: passfile's one line, the user's, or asked. */
	if ((in.user = cred_keep(argv[i], &ulen)) != NULL)
		in.pass = pass_read("--passwords", passfile, in.user, &plen);
	if (in.points && in.pass != NULL)
		rc = upgrade_mounted(esp, efi, add_on, &in) != 0;
	else if ((in.open || in.unlock) && in.pass != NULL &&
	    provision_hold(&sig) == 0) {
		rc = in.unlock ? add_unlock(&in, esp, efi) : add_open(&in, esp,
		    efi, top);
		provision_release(&sig);
	} else if (in.pass != NULL) {
		/* swmdata shut: opened before the roots, closed at the end. */
		step_begin((opens ? UNLOCK_STEPS : 0) + (in.update ?
		    ADD_ROOTS_STEPS : 0));
		if (!opens || (in.store = store_opened(esp, efi, in.user,
		    in.pass, &dc, &mnt)) != NULL)
			rc = add_roots(&in, esp, efi);
		step_end();
	}
	if (rc == 0 && !in.update && !in.open && !in.unlock && !in.points)
		for (i = 0; in.pkg[i] != NULL; i++)
			printf("%s: ok\n", in.pkg[i]);
out:
	if (swmdata_shut(mnt, &dc) != 0)
		rc = 1;
	cred_free(in.user, ulen);
	cred_free(in.pass, plen);
	free(ownp);
	free(kernp);
	if (ktmp[0] != '\0')
		(void)fill_dir_gone(ktmp);
	free(asked);
	return (rc);
}

