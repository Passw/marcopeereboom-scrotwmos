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

#ifndef SWMTOOL_PROVISION_H
#define SWMTOOL_PROVISION_H

#include <signal.h>	/* sigset_t, struct sigaction */
#include <stddef.h>	/* size_t */
#include <stdint.h>	/* uint64_t, uint8_t */
#include <time.h>	/* struct timespec */

#include "installer/install.h"	/* INSTALL_SESSIONS_MAX */
#include "lib/libkeys/keys.h"	/* struct keys_config, KEYS_MAX_SLOTS */
#include "lib/libsession/gpu_rom.h"	/* struct gpu_rom_id */


/*
 * M7 appliance provisioning (installer/provision.c): the one provisioner.
 * One call lays a whole install and cleans up after itself.
 *
 * provision(in): check everything first -- refused before anything is
 * made: no release key, no ESP, no world or more than PROV_WORLDS_MAX, a
 * world with no slot or more than PROV_SLOTS_MAX, more than KEYS_MAX_SLOTS
 * slots in all, a username used twice, a credential the stub cannot type
 * (keys_typeable; a user at most KEYS_WORLD_USER_MAX, a password
 * INSTALL_PASSPHRASE_MIN to KEYS_WORLD_PASS_MAX), a boot image too large
 * for the stub or not signed by release_pk (the key the stub trusts), a
 * config keys_config_build refuses, more than PROVISION_IMAGES_MAX images
 * or images with no swmdata, an image of no world or a home its world
 * lacks, a share of a world that does not share, a sharing world without
 * one share image of its own, images and a world without one kernel
 * store of its own (a store with a label, a home or a share, or with no
 * fill), an image label the monitor
 * would not key by (session_image_label_valid) or with a '/', two images
 * with one label, an image size under PROVISION_IMAGE_MIN_BYTES or not
 * whole PROVISION_SECTOR_BYTES sectors, a fill with no command or more
 * than PROVISION_FILL_ARGS_MAX words, an ESP that is a link or already
 * holds a keys.wrap, a swmdata that is not a block device or regular file
 * by an absolute path (or is a link).
 *
 * Then, in this ONE process, make the swmdata disk key (D1), a master per
 * world and a home key per world that has a home, in locked memory; write
 * to the ESP every blob the stub opens -- per slot the sealed boot image
 * ([sig || header || image], already release-signed: the installer never
 * holds that key) and the sealed world config; per world the sealed disk
 * key, and the sealed home key if it has one; with a swmdata, LUKS2-format
 * it under the disk key (labelled PROVISION_SWMDATA_LABEL, xfs inside, the
 * same label), mount it, and make SESSION_IMAGE_STORE in it; make each image
 * there and LUKS2-format it the way the daemonless dom0 opens it
 * (aes-xts-plain64, 512-bit key, data at 32768 512-byte sectors,
 * 4096-byte sector, xfs inside) under its key: keys_data_key(master,
 * label) for a root and keys_data_key(master, its name) for a world's
 * kernel store (KEYS_BLOB_KERNELS), the world's home key for a home, a
 * random key for
 * a share, sealed with its label under its own world's master alone as
 * a KEYS_BLOB_SHARE blob in the store (every other world's blob there
 * says "none", or its own share, one size); mount it, run its fill on
 * it, and close it;
 * give every image one access and modify time; close swmdata; and last
 * write keys.wrap, each slot wrapping its world's master under its
 * (user, pass).  An ESP with a
 * keys.wrap is a whole install: any failure removes every blob the call
 * wrote and closes what it opened, detached and deferred, so no mount or
 * mapping outlives its last holder; swmdata stays formatted, its images
 * in it, under a disk key that is gone.  No ESP file is clobbered; the
 * swmdata named is formatted.  SIGINT/SIGTERM/SIGHUP/SIGQUIT are held and
 * the process is not dumpable for the call.  Returns 0, or -1 with the
 * reason on stderr.  Runs as root with a swmdata (it forks cryptsetup,
 * mkfs.xfs and the fills, and mounts).
 *
 * The passwords are provision's once it is called: each is wiped (its
 * bytes zeroed in place) at its last use, when keys.wrap is built, before
 * any image is made -- so a caller passes writable copies.
 *
 * The keys live in locked pages, each wiped at its last use: a world's
 * master and home key after its last image, the disk key once swmdata is
 * formatted.  cryptsetup reads a volume key from a locked memfd, never a
 * file, wiped at once; libkeys' own working copies (sealing, slot wrapping)
 * are wiped, not locked.  No key reaches argv, env or a log.  A fill runs
 * as root in the installer's namespaces: as trusted as the installer.
 */
/* A world's slots: A, or A and B. */
#define PROV_SLOTS_MAX			2
#define PROV_WORLDS_MAX			KEYS_MAX_SLOTS
/*
 * An install's images: roots per slot (its sessions'), homes (a world's,
 * its container sessions'), a share a sharing world (at most half the
 * slots: A/B).
 */
#define PROVISION_IMAGES_MAX		((KEYS_MAX_SLOTS + PROV_WORLDS_MAX) * \
    (1 + INSTALL_SESSIONS_MAX) + KEYS_MAX_SLOTS / 2)
/* The name the stub reads keys.wrap by. */
#define PROVISION_WRAP_NAME		"keys.wrap"
/* The encryption sector: dmcrypt.c maps with sector_size:4096. */
#define PROVISION_SECTOR_BYTES		4096
/* 1 GiB, sparse. */
#define PROVISION_IMAGE_DEFAULT_BYTES	(1ULL << 30)
/* The LUKS2 header (16 MiB) and the smallest xfs mkfs.xfs makes (300 MiB). */
#define PROVISION_IMAGE_MIN_BYTES	((16ULL + 300) << 20)
/* The LUKS2 and xfs label the dom0 finds swmdata by. */
#define PROVISION_SWMDATA_LABEL		"swmdata"
/* Where swmdata and each image mount while provision fills them (mkdtemp). */
#define PROVISION_MNT_TEMPLATE		"/tmp/.swmmntXXXXXX"
/* The words of a fill command, before the mount path is added. */
#define PROVISION_FILL_ARGS_MAX		32
struct prov_slot {
	const char		*user;
	char			*pass;		/* provision wipes it once used */
	const uint8_t		*image;		/* signed: [sig || header || image] */
	size_t			 imagelen;
	struct keys_config	 config;	/* the files; provision adds boot */
};
struct prov_world {
	struct prov_slot	 slot[PROV_SLOTS_MAX];
	size_t			 nslot;
	int			 home;		/* the world has a home */
	int			 share;		/* the world shares space */
	/*
	 * Its session's name when its home is backed up to the install's
	 * backup place (backup_uuid): a home of its own, an A/B world's;
	 * NULL none.
	 */
	const char		*backup;
};
struct prov_image {
	size_t			 world;		/* its world, by index */
	const char		*label;		/* its name in the store */
	int			 home;		/* the world's home */
	int			 share;		/* its world's share */
	uint64_t		 bytes;		/* 0: the default */
	/*
	 * Run as root on the mounted image, its mount path added as the
	 * last word (argv, INSTALL_EXEC_PATH, no shell): it lays everything
	 * in it, owners and modes too.  NULL: an empty xfs.
	 */
	const char *const	*fill;
	/*
	 * Its world's kernel store: no label (NULL), named
	 * keys_blob_name(master, KEYS_BLOB_KERNELS, NULL) once provision has
	 * made the master, and keyed keys_data_key(master, that name).
	 */
	int			 kernels;
};
struct prov_install {
	const uint8_t		*release_pk;	/* KEYS_SIGN_PK_LEN */
	const char		*esp;
	const struct prov_world	*worlds;
	size_t			 nworld;
	const char		*swmdata;	/* formatted, for the images */
	const struct prov_image	*images;
	size_t			 nimage;
	/*
	 * The one time every file and directory of the install is given,
	 * the store's images here and the ESP by the installer after its
	 * stub: whole, even seconds (FAT keeps two-second times), from
	 * provision_now.  None refuses the install.
	 */
	struct timespec		 stamp;
	/* The layout keys.wrap names, its credentials typed in (NULL: US). */
	const char		*kbd;
	/*
	 * A world added to an install (swmtool world): its keys.wrap, its
	 * disk key and its store, open, in place of a swmdata.  The worlds'
	 * slots join wrap's, written over keys.wrap last; a failure removes
	 * the blobs and images made too.  NULL: a new install.
	 */
	const struct keys_wrap	*wrap;
	const uint8_t		*disk;		/* KEYS_DISK_KEY_LEN */
	int			 storefd;
	/*
	 * dom0's TOTP seal, the install's (KEYS_TOTP_ESP_FILE's bytes,
	 * tpm_totp_sealed): laid on the ESP, and keys.wrap's mark on, in
	 * provision's own keys.wrap.  NULL: the codes off.
	 */
	const uint8_t		*totp;
	size_t			 totp_len;
	/*
	 * The machine's firmware, keys_firmware_rec's plaintext (firmware.h),
	 * sealed as KEYS_BLOB_FIRMWARE on a new install; fw_len 0: none.  A
	 * world added takes fw_dg, the digest the opener's own config names
	 * (KEYS_CONFIG_FW; NULL: none) -- never the blob's, which any world
	 * holding the disk key could have sealed.
	 */
	const uint8_t		*fw;
	size_t			 fw_len;
	const uint8_t		*fw_dg;		/* KEYS_CONFIG_FW_LEN */
	/*
	 * The machine's network functions with no ROM image, as the install,
	 * or the add of a world, found them (gpu_rom_nics): the record of
	 * each for each world made, sealed into swmdata's SESSION_GPU_DIR as
	 * F9's approval seals one, so its first boot's probe finds it
	 * approved.  A world added seals into swmdata_dir, the swmdata mounted
	 * there; NULL, swmdata not open (a stick's add): none, F9's.
	 */
	const struct gpu_rom_id	*nic;
	size_t			 nnic;
	/*
	 * The devices approved at install (appliance_approvals): each ROM
	 * record (KEYS_BLOB_GPU) and each NIC record (KEYS_BLOB_NIC) sealed
	 * for each world made beside the NICs' above, as F9's and F5's
	 * approvals seal them; their first boot applies them.
	 */
	const struct gpu_rom_rec *rom;
	size_t			 nrom;
	const struct gpu_nic_rec *nicrec;
	size_t			 nnicrec;
	const char		*swmdata_dir;
	int			 crash_test;	/* a test: PROVISION_CRASH_* */
	/*
	 * The backup disk's file system, made by the install (one xfs of
	 * this UUID) and mounted, its root open as backup_fd: each world
	 * with backup gets its place there and its record of it in the
	 * store, as F11's p makes one (provision_place_make, _put).  NULL:
	 * none, backup_fd unused.
	 */
	const char		*backup_uuid;
	int			 backup_fd;
};
int	provision(const struct prov_install *in);
/*
 * A world's backup place made as F11's p and swmtool place init make one
 * (doc/design-timemachine-place.md), with no ttvm: the install made
 * its file system.  provision_place_make: new place keys for the home
 * (its key home, its image label), its header under pass (slot A's), into
 * r with the address usb:<uuid>/<session> and the screen hash of pass
 * under master.  provision_place_put: the session's directory made on
 * the place's file system placefd, h1 then h0 there holding r's header,
 * each synced; then r sealed as the session's record in the store
 * storefd (tt/<keys_tt_dir>/record under keys_tt_master), so the first
 * boot's monitor finds the place made; every file and directory made
 * given ts.  0, or -1 said.
 */
int	provision_place_make(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label,
	    const char *session, const char *uuid, const char *pass,
	    struct keys_place_rec *r);
int	provision_place_put(int storefd, int placefd,
	    const uint8_t master[KEYS_MASTER_LEN], const char *session,
	    const struct keys_place_rec *r, const struct timespec ts[2]);
/*
 * A change of worlds cut off before its keys.wrap (a crash, a power cut):
 * the store's journal PROVISION_ADDING names its files and keys.wrap's
 * bytes then.  keys.wrap on espfd byte for byte as it was: the files are
 * removed, said; any other: the change landed, or something since
 * changed it, and the journal alone goes.  1 when it removed a journal, 0 when
 * there was none, -1 said (one that does not parse is left).
 * PROVISION_CRASH_BEFORE and _AFTER (a test's hook, crash_test) end the
 * add just before keys.wrap's rename, or just after it.
 */
#define PROVISION_ADDING	".adding"
#define PROVISION_CRASH_BEFORE	1
#define PROVISION_CRASH_AFTER	2
/*
 * Names of files under the ESP, the store and swmdata's SESSION_GPU_DIR,
 * as a journal holds them: blob names, image labels, GPU records.
 */
#define PROVISION_NAMES_MAX	256
struct provision_names {
	const char	*esp[PROVISION_NAMES_MAX];
	size_t		 nesp;
	const char	*store[PROVISION_NAMES_MAX];
	size_t		 nstore;
	const char	*gpu[PROVISION_NAMES_MAX];
	size_t		 ngpu;
};
/* 1 when a world's blob of kind lives in the store, 0 on the ESP. */
int	provision_blob_in_store(int kind);
/*
 * byol's store on the opened LUKS2 mapping, mounted at mnt, its root's
 * image made under uuid and mapped as name's (session.h, SESSION_STORE_*).
 * 0, or -1 said.
 */
int	provision_store_make(const char *mapping, const char *name,
	    const char *mnt, const char *uuid);
/*
 * The store's XFS on mapping, mounted at mnt, its images' directory and
 * the points' made: that directory's fd, the mapping's size in *bytes;
 * or -1 said.  provision_store_make's and byol's restore's.
 */
int	provision_store_fs(const char *mapping, const char *mnt,
	    uint64_t *bytes);
/*
 * The root image in the store at mnt mapped as name's by its key (the
 * store script's attach, the key a locked memfd closed after).  0, or
 * -1.
 */
int	provision_store_map(const char *mapping, const char *name,
	    const char *mnt, const uint8_t *key, size_t len);
/*
 * The blobs of a world of master: each of its nslot slots' boot image
 * and config (user[] its usernames), its disk and home keys and its
 * record; with PROVISION_W_SHARE its share's, _KERNELS its kernel
 * store.  Each named into names from *nn on, and listed in l by where
 * it lives.  0, or -1 (more than names or l hold).
 */
#define PROVISION_W_SHARE	0x1
#define PROVISION_W_KERNELS	0x4
int	provision_world_names(const uint8_t master[KEYS_MASTER_LEN],
	    const char *const user[], size_t nslot, int with,
	    char names[][KEYS_BLOB_NAME_LEN + 1], size_t *nn,
	    struct provision_names *l);
/*
 * The journal of a change keys.wrap commits, with keys.wrap as it is now,
 * written whole into the store: made, the files about to be made, which
 * provision_reclaim removes if keys.wrap is not written after; gone (NULL
 * none), the files the change leaves behind, which it removes once keys.wrap
 * is next (nextlen bytes, keys_serialize's), the one the change writes:
 * any other keys.wrap, and it removes nothing.  0, or -1 said.
 */
int	provision_adding(int espfd, int storefd,
	    const struct provision_names *made,
	    const struct provision_names *gone, const uint8_t *next,
	    size_t nextlen);
/* gpufd: swmdata's SESSION_GPU_DIR, or -1 (its records stay, said). */
int	provision_reclaim(int espfd, int storefd, int gpufd);
/* Now, as an install stamp: whole seconds, rounded down to even. */
int	provision_now(struct timespec *ts);
/*
 * Every check provision(in) makes before it makes anything, and nothing
 * else: the inputs alone -- not the ESP or the swmdata, which the caller may
 * not have made yet.  An installer runs it before it touches a disk.  0, or
 * -1 with the reason on stderr.
 */
int	provision_check(const struct prov_install *in);
/*
 * Why pass is not a world password provision takes, or NULL: one the
 * boot stub can type, INSTALL_PASSPHRASE_MIN to KEYS_WORLD_PASS_MAX
 * printable ASCII, each typed plain or with Shift in layout kbd (NULL:
 * US): the boot may not read AltGr.  provision_check holds every slot
 * to this; an installer asking for a password asks again at once.
 */
const char	*provision_pass_bad(const char *pass, const char *kbd);
/* Says WEAK PASSWORD when pass is under INSTALL_PASSPHRASE_ADVISE. */
void	provision_pass_weak(const char *pass);

/*
 * A secret for one tool to read, never on a filesystem: len bytes in a
 * memfd whose pages are mapped shared and mlocked -- the locked pages are
 * the file's own, so they never reach swap -- and reached by the tool as
 * path, /proc/<pid>/fd/<fd>.  secret_open: 0, or -1 with nothing left.
 * secret_close wipes and frees it.
 */
struct secret {
	int	 fd;
	uint8_t	*map;
	size_t	 len;
	char	 path[sizeof("/proc//fd/") + 2 * 20];
};
int	secret_open(struct secret *s, const uint8_t *buf, size_t len);
void	secret_close(struct secret *s);
/*
 * LUKS keyslot KDF iterations for a random key or passphrase: its KDF
 * strength buys nothing, so the least work cryptsetup accepts.
 */
#define PROVISION_SLOT_ITERS	"1000"

/*
 * The pieces of an install an update does again (installer/upgrade.c),
 * one way for both.
 *
 * provision_image_bad: why the signed image img ([sig || header ||
 * image], len bytes) is not one the stub reads -- it reads it (the blob
 * within its cap) and it verifies under release_pk, for this architecture
 * and handoff: KEYS_HANDOFF_VERSION for a boot image the stub runs,
 * KEYS_IMAGE_NO_HANDOFF for the stub itself, which it must never run --
 * or NULL, h its header.  The reason names no world or slot: the caller
 * says whose.
 */
const char	*provision_image_bad(const uint8_t *release_pk,
		    const uint8_t *img, size_t len, struct keys_image_hdr *h,
		    unsigned int handoff);
/*
 * A slot's config as it is sealed, into pt (KEYS_CONFIG_MAX): the three
 * files of files, and the boot field the stub holds them to -- the digest
 * of the header of the signed boot image img -- and the firmware's digest
 * as files has it (KEYS_CONFIG_FW; provision sets it).  Its length, or 0.
 */
size_t	provision_config(const struct keys_config *files, const uint8_t *img,
	    size_t imglen, uint8_t *pt);
/*
 * ptlen bytes of pt sealed under master as the blob keys_blob_name(master,
 * kind, user) names: that name into name, the envelope malloc'd (the
 * caller frees it), its length in *envlen.  NULL, said.
 */
uint8_t	*provision_seal(const uint8_t master[KEYS_MASTER_LEN], int kind,
	    const char *user, const uint8_t *pt, size_t ptlen,
	    char name[KEYS_BLOB_NAME_LEN + 1], size_t *envlen);
/*
 * Write buf over the file name under dirfd as FAT allows atomically:
 * name PROVISION_NEW_SUFFIX (a stale one removed first), 0600, never
 * through a link; written, fsync'd, renamed over name, fsync'd again (on
 * vfat only that writes the renamed entry), the directory fsync'd; then
 * read back past the cache and compared.  A failure before the rename
 * leaves name as it was and no temp file; one after it, name may hold
 * buf.  *renamed, unless NULL, says which: 1 renamed, 0 not.  0, or -1
 * said.
 */
#define PROVISION_NEW_SUFFIX	".new"
int	provision_replace_at(int dirfd, const char *name, const uint8_t *buf,
	    size_t len, int *renamed);
/*
 * The whole of the regular file path under dirfd (AT_FDCWD: a path), at
 * least min and at most max bytes, never through a link, into a malloc'd
 * buffer with a NUL after it, its length in *lenp.  The caller frees it.
 * NULL on failure, said naming what.
 */
uint8_t	*provision_read(int dirfd, const char *path, const char *what,
	    size_t min, size_t max, size_t *lenp);
/*
 * keys.wrap under dirfd into kw, the bytes read wiped.  One that does
 * not parse said after who: KEYS_WRAP_OLDER, or not a keys.wrap.  0, or
 * -1 with kw wiped.
 */
int	provision_wrap_read(int dirfd, const char *who,
	    struct keys_wrap *kw);
/*
 * Every entry under dirfd, and below, in name order (a directory entered
 * where its name sorts): each regular file written again with its own
 * bytes (provision_replace_at), then given ts; then the directory itself
 * (last: its children's are set without touching its own; a FAT root has
 * no directory entry and keeps no time, and takes the call).  The ESP is
 * anyone's to read, and its times would say which world's files were
 * written when (all its files one time; the store gets
 * the same from provision).  A creation time is one too: vfat keeps one,
 * set when a file is made and by no call after, and a file renamed over
 * another brings its own.  Each file born again in this one pass, in
 * name order, none says which world's were written before.  An entry
 * that fails is said and the rest still done: a failed update's ESP is
 * given its one time all the same.  Nothing there is a link.  0, or -1.
 */
int	provision_stamp_tree(int dirfd, const struct timespec ts[2]);
/*
 * The tree under srcfd written into dstfd as provision_stamp_tree writes
 * it again (the stamp is a copy of a tree onto itself): each directory
 * made, each regular file written with the source's bytes, each given
 * ts, an entry of the other kind there removed first.  A directory
 * whose every entry was done, and only then, loses what it holds and
 * the source's does not, a directory with all beneath it: a source that
 * failed a read, or a directory that did not read whole, never thins
 * its copy.  The ESP's twin (doc/design-points-
 * later.md, F) is written and read back with it.  0, or -1 said.
 */
int	provision_tree_copy(int srcfd, int dstfd, const struct timespec ts[2]);
/*
 * Every regular file under dirfd, and below, reads whole and was given
 * the modify time t: a tree a close finished (provision_tree_copy's
 * ts), not one cut off part way.  0, or -1 said.
 */
int	provision_tree_times(int dirfd, time_t t);
/*
 * The root open as fd, mapped under keys_data_key(master, label) by a
 * locked memfd, into map, and mounted, into mnt; closed, either way, as
 * make_image closes one, detach on a failure.  0, or -1.
 */
#define PROVISION_MAPNAME_MAX	64	/* "swmimg-<pid>-<n>" and the like */
/*
 * An image made in the store storefd, as the install makes one: thin, bytes
 * large, LUKS2 and xfs under keys_data_key(master, label), or under home, a
 * world's home key, when not NULL; filled by fill (argv, its mount path
 * added last; NULL: empty).  Its keys wiped; a failure removes it.  0, or
 * -1 said.
 */
int	provision_image_make(int storefd, const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t *home, const char *label, uint64_t bytes,
	    const char *const *fill);
int	provision_image_open(int fd, const uint8_t master[KEYS_MASTER_LEN],
	    const char *label, char *map, char *mnt);
int	provision_image_close(char *mnt, char *map, int detach);
/*
 * The share label made in the store storefd as provision makes it, bytes
 * thin, under pt's key, label put after it (its blob's).  0, or -1, gone.
 */
int	provision_share(int storefd, const char *label, uint64_t bytes,
	    uint8_t pt[KEYS_SHARE_BLOB_LEN], const char *const *fill);
/*
 * Hold off SIGINT/SIGTERM/SIGHUP/SIGQUIT until every return path has
 * cleaned up: a signal mid-run would strand a key, a mapping or a half
 * install.  A pending one lands when provision_release restores the
 * mask.  SIGPIPE is ignored.  The process is not dumpable while held: no
 * core carries a password or libkeys' working copies, and an unprivileged
 * process of our uid cannot read our memory.  0, or -1 said.
 */
struct prov_sig {
	sigset_t		omask;
	struct sigaction	opipe;
	int			odump;
};
int	provision_hold(struct prov_sig *s);
void	provision_release(struct prov_sig *s);
/*
 * len bytes of pages of their own for keys, what naming them in a
 * message: pinned before a secret is in them (an unpinned key could page
 * to swap, so failing to pin is fatal) and kept out of a core.
 * Page-granular mlock/munlock do not nest: pages of their own are never
 * unlocked under a secret that shares them.  provision_pages_free wipes,
 * unpins and unmaps them (NULL: nothing).  NULL, said.
 */
void	*provision_pages(size_t len, const char *what);
void	 provision_pages_free(void *p, size_t len);

#endif /* SWMTOOL_PROVISION_H */
