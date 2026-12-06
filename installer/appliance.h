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

#ifndef SWMTOOL_APPLIANCE_H
#define SWMTOOL_APPLIANCE_H

#include <stddef.h>	/* size_t */
#include <stdint.h>	/* uint8_t */

#include "installer/install.h"
#include "installer/provision.h"

/*
 * The appliance: a dom0 with worlds (installer/appliance.c).  The answer's
 * worlds become provision's input -- per slot the one signed image and a
 * world config, per world its roots and home -- and the install media's
 * release directory gives what the installer never builds.
 */

/* The release directory's files: what is built, signed and released. */
#define APPLIANCE_STUB		"swmstub.efi"	/* \EFI\BOOT\BOOTX64.EFI */
#define APPLIANCE_STUB_SIGNED	"swmstub.signed"	/* [sig || header || stub] */
#define APPLIANCE_ESP_BOOT_DIR	"EFI/BOOT"	/* the firmware's removable path */
#define APPLIANCE_ESP_LOADER	"BOOTX64.EFI"	/* the stub, in that directory */
#define APPLIANCE_IMAGE		"dom0.signed"	/* [sig || header || dom0 image] */
#define APPLIANCE_KEYMAPS	"keymaps"	/* <layout>.xkb, compiled */
/*
 * Where a rescue root carries swmtool, from its root: on the rescue
 * shell's PATH (session.c's), so swmtool is found by its name.
 */
#define APPLIANCE_TOOL_DIR	"usr/local/bin"
#define APPLIANCE_TOOL		"swmtool"
/*
 * The worlds' repo (mk/world-repo.mk): our packages a root installs, the
 * agent every root's, swmtool rescue's.  It is the release's repo, beside
 * the release's swmtool: on the stick and a build box ../release/repo of
 * its swmtool, and in rescue's root a copy at the same place of rescue's
 * (APPLIANCE_REPO_DIR, under APPLIANCE_TOOL_DIR's parent).
 */
#define APPLIANCE_REPO_NAME	"repo"
/* byol's scrotwmos tree in the release (mk/byol-tree.mk). */
#define APPLIANCE_BYOL_NAME	"byol"
#define APPLIANCE_REPO		"../release/" APPLIANCE_REPO_NAME
#define APPLIANCE_REPO_DIR	"usr/local/release"
/*
 * The release's VM kernels (make release, $(REL)/kernels): each blob
 * zstd-compressed as <sha256>.zst, the index naming each by its digest,
 * its signature.  Beside the worlds' repo, and in rescue's root a copy
 * at the same place, for the worlds rescue makes.
 */
#define APPLIANCE_KERNELS_NAME	"kernels"
#define APPLIANCE_KERNELS	"../release/" APPLIANCE_KERNELS_NAME
/*
 * A world's kernel store, the image keys_blob_name(master,
 * KEYS_BLOB_KERNELS) names: the kernels at KERNELS_DIR in it, each
 * <sha256>, with the index and index.sig, as the launcher reads a blob
 * directory (lib/libsession/kernel_blob.c).  A blob is at most
 * KERNELS_BLOB_MAX unpacked: past gpu-fw's GPU_FW_MAX (113228949,
 * lib/libsession/kernel_blob.h), the largest, with room.
 */
#define KERNELS_DIR		"kernel"
#define KERNELS_BLOB_MAX	(256ULL << 20)

/* The session uid every world's session runs as (session_uid). */
#define APPLIANCE_SESSION_UID	500001
/*
 * The share's group (share_gid): above the session uid floor, no session's
 * uid and no dom0 group.  The share's top is root's, this group's, 3770
 * (sticky: only a file's owner removes it); each session in the share
 * holds it, and no other session.
 */
#define APPLIANCE_SHARE_GID	510000
/*
 * The least room swmdata must have: its LUKS2 header and the smallest
 * image.  Every image is thin, as large as swmdata itself, growing only as
 * it is written, so nothing more is reserved.
 */
#define APPLIANCE_SWMDATA_MIN_BYTES	(PROVISION_IMAGE_MIN_BYTES + (64ULL << 20))
/*
 * The smallest ESP: room for an update to write every slot's new blobs
 * beside the old before it removes them, and for the firmware blobs to come.
 */
#define APPLIANCE_ESP_MIN_MIB	1024
/* An image's name: this many random bytes, in hex (label_new). */
#define APPLIANCE_LABEL_BYTES	16
char	*label_new(void);
/* A dom0.conf's share lines: session s's, or (NULL) the dir's. */
void	 appliance_share_lines(FILE *f, const char *s);

struct appliance_media {
	char		*stub;		/* its path */
	size_t		 stubsize;
	char		*repo;		/* the worlds' repo: its path */
	char		*kernels;	/* the VM kernels: its path */
	uint8_t		*image;		/* [sig || header || image] */
	size_t		 imagelen;
	char		*keymaps;	/* the release: its keymaps/ beside */
};

/*
 * Where and what: the disk, its size and the machine's RAM, the ESP's
 * mount point, and the fill's argv[0] (swmtool, or a test's stand-in).
 */
struct appliance_target {
	const char		*disk;
	unsigned long long	 disk_bytes;
	unsigned long long	 ram_bytes;
	const char		*esp;
	const char		*fill;
	/* The backup disk the gates passed, and its new UUID; NULL none. */
	const char		*backup;
	const char		*backup_uuid;
};

struct appliance {
	struct appliance_media	 media;
	struct appliance_disk	 layout;
	char			*keymap;	/* the layout's keymap file */
	char			*kbd;		/* its name: keys.wrap's */
	struct prov_install	 in;
	struct prov_world	 world[PROV_WORLDS_MAX];
	struct prov_image	 image[PROVISION_IMAGES_MAX];
	size_t			 nslot;
	/* What the views in in point into, owned here. */
	char			*user[KEYS_MAX_SLOTS];
	char			*conf[KEYS_MAX_SLOTS];
	char			*fstab[KEYS_MAX_SLOTS];
	char			*host[KEYS_MAX_SLOTS];
	char			*pass[KEYS_MAX_SLOTS];	/* locked, wiped */
	uint8_t			*totp;	/* in.totp's: the TOTP seal, or NULL */
	char			*label[PROVISION_IMAGES_MAX];
	char			**fill[PROVISION_IMAGES_MAX];
	char			*disk;		/* the disk the gates passed */
	int			 diskfd;	/* it, held (disk_claim), or -1 */
	char			*esp;		/* where it mounts */
	uint8_t			*fw;		/* in.fw: firmware_collect's */
	struct gpu_rom_id	 nic[GPU_ROM_BARE_MAX];	/* in.nic */
	struct gpu_rom_rec	 rom[INSTALL_DEVS_MAX];	/* in.rom */
	struct gpu_nic_rec	 nicrec[INSTALL_DEVS_MAX]; /* in.nicrec */
};

/*
 * Read the release directory dir into m: the stub (a path, checked to be
 * a regular file), the worlds' repo and the VM kernels (paths, each
 * one's index there), the signed image and the keymap (one layout
 * name).  The key the image is checked against is built in
 * (RELEASE_KEY); a swmtool built with none refuses here.  0, or -1 with
 * the reason on stderr.
 */
int	appliance_media(const char *dir, struct appliance_media *m);
/* Is dir a local xbps repo, its x86_64 index there?  0, or -1. */
int	repo_is(const char *dir);
/* Is dir a release's VM kernels, its index there?  0, or -1. */
int	kernels_is(const char *dir);

/*
 * The release key built in (RELEASE_KEY): the key the stub trusts, which
 * an appliance's boot image must be signed with; *test says it is the TEST
 * key.  NULL, said, when none is built in.
 */
const uint8_t	*appliance_release_key(int *test);
/*
 * The installer key built in (RELEASE_KEY): the key swminstall trusts,
 * which an installer kernel must be signed with.  NULL, said, when none is
 * built in.
 */
const uint8_t	*appliance_installer_key(void);
/* 1 when the keys built in are marked not-a-release (the nightly's). */
int		 appliance_not_release(void);

/*
 * The release dir's compiled keymap for layout
 * (APPLIANCE_KEYMAPS/<layout>.xkb, a regular file of 1 to KEYS_KEYMAP_MAX
 * bytes), or NULL: no such layout.  Caller frees.
 */
char	*appliance_keymap_path(const char *dir, const char *layout);

/*
 * A password at the terminal, a dom0's world's or byol's: "Password for
 * <user>?", then "Password for <user>? (again)" (user NULL: "New
 * password?", its owner not shown), until the two agree and the boot
 * prompt can type it in layout kbd (provision_pass_bad).  NULL when the
 * terminal ends.  stdin unbuffered first, by the caller.  Caller wipes
 * and frees.
 */
char	*appliance_ask_password(const char *user, const char *kbd);

/*
 * Before a boot password is asked in layout kbd: a layout not US is told
 * that AltGr is not allowed, as the boot's firmware may not pass it.
 */
void	 appliance_altgr_note(const char *kbd);

/*
 * Build a's provision input from ans (a dom0 with worlds) and a->media for
 * t: the disk laid out (a->layout) -- the ESP (appliance_esp_mib), swap
 * (ans->swap; auto: RAM and a tenth, rounded up to a GiB, at least
 * one), swmdata the
 * rest, each partition named; each image thin, filled by t->fill.
 * Refused: an answer keyboard other than the media's keymap, a timezone
 * other than UTC, a repo that is not https or a local path, a disk with no
 * room for swmdata.  No password yet
 * (appliance_passwords).  0, or -1 with the reason on stderr.
 */
int	appliance_compute(const struct install_answer *ans,
	    const struct appliance_target *t, struct appliance *a);

/*
 * The disk laid out again, as appliance_compute does: after the firmware,
 * whose size the ESP's takes.  0, or -1 said.
 */
int	appliance_layout(const struct install_answer *ans,
	    const struct appliance_target *t, struct appliance *a);

/*
 * appliance_compute's worlds alone: from ans and a->media (the boot image,
 * the worlds' repo and the VM kernels), each slot's config and user, each
 * world, and the images, each root filled by "fill <how> ..." (root at
 * install, jail in rescue), each world's kernel store by "fill kernels",
 * into a->in.  No disk, ESP or swmdata.  0, or -1 said.
 */
int	appliance_worlds(const struct install_answer *ans, const char *fill,
	    const char *how, struct appliance *a);

/* The machine's RAM in bytes (MemTotal), or 0 if it cannot be read. */
unsigned long long	appliance_ram(void);
/*
 * The swap an answer's swap names, in MiB: none 0; auto the RAM ram (bytes)
 * and a tenth, rounded up to a GiB, at least one, room for a dump of all of
 * RAM; or the size, which the answer's rule holds to INSTALL_SWAP_MIN_MIB.
 * A dom0's and a byol's alike.
 */
unsigned long	appliance_swap_mib(const char *swap, unsigned long long ram);
/*
 * Whether disk's disk_bytes hold the ESP, the swap and min bytes of what
 * comes after them (what: "swmdata", "the root"), a dom0's as a byol's:
 * 0, or -1 said, a swap asked smaller.
 */
int	appliance_room(const char *disk, unsigned long long disk_bytes,
	    unsigned long esp_mib, unsigned long swap_mib,
	    unsigned long long min, const char *what);

/*
 * Each slot's password: from file (lines "username password", bound by
 * name: a missing, extra, unknown or repeated name is refused; the file a
 * regular one of the installer's own no other user can read), or else,
 * unless batch and when stdin is a terminal, asked twice with echo off.
 * Each is kept in locked memory; provision wipes it once keys.wrap is
 * built, appliance_free again.  Errors name a line or a slot by number,
 * never a username.  Each held to a's layout (provision_pass_bad); asked,
 * its note first (appliance_altgr_note).  0, or -1.
 */
int	appliance_passwords(struct appliance *a, const char *file, int batch);
/*
 * dom0's TOTP codes, offered with the install's other questions, before
 * the disk is written: asked, the phone takes both secrets one at a time
 * (totp_phone), and the TPM seals them to the release's stub, the seal in
 * a->in.totp, for provision to lay with keys.wrap's mark on.  No tty, or
 * batch: not offered, said.  A no, or codes not typed back or not
 * sealed: off, said.  The install goes on either way: 0, or -1 with no
 * memory.
 */
int	appliance_totp(struct appliance *a, int batch);

/*
 * A secret file (--passwords, --passphrase-file): read whole with read(2)
 * into one locked buffer, a NUL after it, so no stdio buffer keeps a copy;
 * a pipe on "-", the standard input, or a regular file of the caller's
 * own that no other user can read or write; at most
 * APPLIANCE_PASSFILE_MAX bytes.  NULL, said, flag (the option that named
 * file) first.  appliance_passfile_free wipes and frees it.
 * appliance_passline takes its next line, at *cur, "username password":
 * 1 with *user and *pass pointing into it and *cur past it, 0 at its end,
 * -1 for a line that is not one.
 */
#define APPLIANCE_PASSFILE_MAX	8192
char	*appliance_passfile(const char *flag, const char *file);
void	 appliance_passfile_free(char *buf);
int	 appliance_passline(char **cur, char **user, char **pass);

/* The ESP's size in MiB: the stub and every slot's blobs, with room. */
unsigned long	appliance_esp_mib(const struct appliance *a);

/*
 * The plan's steps in C (plan_appliance), each a STEP_CALL, arg a struct
 * appliance whose disk is held (a->diskfd).  appliance_shred zeroes the
 * held disk's old partition 1, if it has one, up to the largest ESP this
 * installer lays down: an old install's keys.wrap and sealed disk key.
 * appliance_parts proves each new partition the held disk's and where the
 * layout puts it -- before any is written -- and zeroes the ESP.
 * appliance_laydown, in a mount namespace of its own, private (nothing it
 * mounts reaches the host, or outlives the installer): every image sized
 * to swmdata (thin), the ESP mounted, provision, then the stub at
 * \EFI\BOOT\BOOTX64.EFI -- last, and removed again on any failure, so a
 * failed install never boots -- the ESP unmounted and its device flushed.
 * Each 0, or -1 with the reason on stderr.
 */
int	appliance_shred(void *arg);
int	appliance_parts(void *arg);
int	appliance_laydown(void *arg);
/*
 * appliance_laydown's last files, on the ESP mounted at esp: the layout
 * chosen, a->keymap, as KEYS_KEYMAP_ESP, which the stub serves over the
 * image's own (US too: an image built with another layout is never the
 * desktop's); then the stub, at the firmware's removable-media path (no
 * NVRAM entry to lose), synced.  0; or -1 said, neither left.
 */
int	appliance_esp_boot(const struct appliance *a, const char *esp);
/*
 * The ESP's closing step, the install's and each command's that changed
 * it: every file written again and given ts (provision_stamp_tree), then
 * the ESP copied whole to its twin, the partition beside it named
 * INSTALL_PART_TWIN.  None there, or its copy failed: with need (the
 * install) -1.  Else 0: none there (an install made before the twin)
 * unsaid; a failed copy said (the next close copies again), the twin
 * never a commit point.  0, or -1 said (the stamp).
 */
int	appliance_esp_close(int espfd, const struct timespec ts[2], int need);
/*
 * The tree open as srcfd copied whole onto the vfat partition dev,
 * mounted in a temporary directory for the copy (provision_tree_copy)
 * and flushed: the ESP onto its twin at a close, the twin onto the ESP
 * at esp restore.  0, or -1 said.
 */
int	appliance_vfat_copy(int srcfd, const char *dev,
	    const struct timespec ts[2]);
/* `swmtool esp restore': the ESP made again from its twin, in rescue. */
int	cmd_esp(int argc, char **argv);

/* Free a, wiping every password and config first. */
void	appliance_free(struct appliance *a);

/*
 * The boot update (installer/upgrade.c), on the ESP open as espfd: the
 * release, checked as the stub runs it (provision_image_bad) before
 * anything else; the update's lock, an exclusive flock on espfd (another
 * update holding it: refused); slot A's and B's credentials, each wiped at
 * its last use, opening keys.wrap to one master (a wrong one, or two
 * worlds, or one username twice: refused); A's boot image, as the stub runs
 * it, and a release older than it by version, then date, refused unless
 * downgrade, as is A's boot image older than the one B runs (B would go
 * back); A's config naming A's boot image (a torn A: refused).  Then B's
 * boot blob is A's old boot image sealed under B's name, B's config its own
 * with its boot field that image's header digest, A's boot blob the
 * release, A's config its own naming it -- each written in that order by
 * provision_replace_at, A's config last, the commit -- and every file of
 * the ESP written again, every entry given stamp (provision_stamp_tree), a
 * failed write's too.  Only the four blobs change: the bytes of keys.wrap
 * and of the disk and home blobs, every root and home are as they were.
 * Refused, nothing is written.  The keys are in pages of their own, pinned
 * (provision_pages: failing to pin is a refusal).  Messages name a slot by
 * letter, never a username.  With nslot 1 (B's username left empty: a
 * world of one slot, the decoy or rescue, or A alone) B is not opened,
 * asked of or written: A's boot blob and config alone change.  0, or -1
 * said.
 */
#define UPGRADE_A	0
#define UPGRADE_B	1
#define UPGRADE_SLOTS	2
struct upgrade_in {
	const uint8_t	*release_pk;	/* KEYS_SIGN_PK_LEN */
	const uint8_t	*image;		/* [sig || header || image] */
	size_t		 imagelen;
	const uint8_t	*stub;		/* the release's stub, or NULL: left */
	size_t		 stublen;
	const char	*user[UPGRADE_SLOTS];
	char		*pass[UPGRADE_SLOTS];	/* wiped at their last use */
	int		 nslot;		/* 2: A's and B's; 1: A's, B left */
	int		 downgrade;
	const char	*store;		/* swmdata's, open, or NULL */
	struct timespec	 stamp;		/* provision_now's: whole, even */
};
/*
 * swmtool update-boot's work on the ESP open as espfd.  0;
 * INSTALL_EXIT_UNWRITTEN, refused before anything was written; or -1,
 * failed after (said).
 */
int	upgrade_boot(int espfd, const struct upgrade_in *in);
/*
 * update's credentials, on the ESP open as espfd: creds' (file's, or
 * asked on the terminal) until keys.wrap takes them; a wrong username or
 * password said and both slots asked again, a file's not.  Into user and
 * pass (caller wipes), in's set from them.  0; INSTALL_EXIT_UNWRITTEN, a
 * prompt gave nothing (Ctrl-C, Ctrl-D); or -1 said.
 */
int	upgrade_creds(int espfd, const char *file, struct upgrade_in *in,
	    char *user[UPGRADE_SLOTS], size_t ulen[UPGRADE_SLOTS],
	    char *pass[UPGRADE_SLOTS], size_t plen[UPGRADE_SLOTS]);
/*
 * The first nwords of the recovery phrase (keys.h) of master, numbered,
 * after head, to a terminal alone (upgrade.c): 0, or -1 said.
 */
int	upgrade_phrase_say(const uint8_t *master, int nwords,
	    const char *head);
/*
 * A secret asked on the terminal under prompt by asker (ask_secret;
 * ask_shown, a recovery phrase, shown) until take(secret, arg) takes it
 * (0), a miss (1) said as wrong and asked again, no limit, an empty
 * answer the stop: into *passp (cred_free's), its length in *lenp, or
 * wiped with passp NULL.  0; INSTALL_EXIT_UNWRITTEN, the prompt gave
 * nothing; or -1, take failed.
 */
int	upgrade_pass_until(char *(*asker)(const char *), const char *prompt,
	    const char *wrong, int (*take)(const char *, void *), void *arg,
	    char **passp, size_t *lenp);
const char *upgrade_stub_bad(const uint8_t *release_pk,
	    const struct keys_image_hdr *h, const uint8_t *stub, size_t len,
	    struct keys_image_hdr *hs);
/* swmtool update-boot and update: the boot image, run in rescue. */
int	cmd_upgrade(int argc, char **argv);

/*
 * A world password changed (installer/upgrade.c), on the ESP open as
 * espfd: the update's lock; user's slot of keys.wrap opened with oldpass
 * and wrapped again under newpass (keys_rewrap: the master and every key
 * under it unchanged, nothing re-encrypted, the slot's rounds kept); the
 * new keys.wrap written as FAT allows atomically; then every ESP file one
 * time again (stamp), written or not.  newpass must be one the stub can
 * type (provision_pass_bad).  Both passwords are wiped at their last use.
 * Refused, nothing is written; a write that fails says whether the old
 * password still opens keys.wrap (before the rename) or the new one may
 * (after it).  No message names the username.  0, or -1.
 */
struct upgrade_passwd_in {
	const char	*user;
	char		*oldpass;	/* wiped at its last use */
	char		*newpass;	/* wiped at its last use */
	struct timespec	 stamp;		/* provision_now's: whole, even */
	/* swmdata's images when open: the world's places re-wrapped too. */
	const char	*store;
};
int	upgrade_passwd(int espfd, const struct upgrade_passwd_in *in);
/* `swmtool passwd ...': a world password changed, run in rescue. */
int	cmd_passwd(int argc, char **argv);
/* swmtool firmware: the machine's firmware scanned, or a world refreshed. */
int	cmd_firmware(int argc, char **argv);
/* swmtool totp: dom0's TOTP codes on or off, from the install stick. */
int	cmd_totp(int argc, char **argv);
/*
 * `swmtool add|open|close|share|unlock ...': a slot's root, its world, the
 * share, swmdata on the install stick.
 */
int	cmd_add(int argc, char **argv);
int	cmd_place(int argc, char **argv);
/* `swmtool recover': byol's D, its TPM refusing, made pending by its phrase. */
int	cmd_recover(int argc, char **argv);
/* `swmtool session ...': a world's sessions changed, in rescue. */
int	cmd_session(int argc, char **argv);
/*
 * swmtool session on byol: its swm-wl.conf's session lines, conf, each
 * changed into a new string (conf freed; NULL on no memory).
 *
 * byol_session_bad: with name, why it cannot name a new session (not a
 * world name, host, taken, a menu word); else with ws, why those
 * workspaces cannot be its (another's, or they leave host none); else why
 * no session can be added (full, uids spent).  NULL: none.
 * byol_session_add: session s's lines (appliance_byol_session) at the
 * next uid ever given, its place in *u, the first free color, lang a
 * container's; the share's lines with the first in it; each new shape's
 * in got (plan_disposables; NULL none) on its disk.
 * byol_session_set: name's what, "network" or "share" (val yes/no), val.
 * byol_session_del: name's lines and workspaces gone, its uid kept given.
 */
const char	*byol_session_bad(const char *conf, const char *name,
		    unsigned int ws);
/* Is root a byol's root: its swm-wl.conf and /etc/sv/swm-wl/run? */
int	byol_here(const char *root);
char	*byol_session_add(char *conf, const struct install_session *s,
	    const struct install_shape *got, const char *lang, int *u);
char	*byol_session_set(char *conf, const char *name, const char *what,
	    const char *val);
char	*byol_session_del(char *conf, const char *name);
/*
 * byol_session_kept: what of name's places (plan_byol_paths: a
 * container's root and home, a VM's disk) is there under target, its
 * path past target in out (cap bytes), or NULL: a removed session's
 * kept files, never built over.
 * byol_session_running: is name running, its cgroup under cgroot
 * (SESSION_CGROUP_ROOT, where swm-wl keeps each session's processes, a
 * VM's VMM too) populated; cgroot NULL (the stick's): no.
 * byol_session_line: config line l a session's isolation, its name in
 * nm and isolation in iso: 1; not one: 0; a name the compositor refuses
 * or past 63: -1.
 * byol_session_unbuild: what plan_byol_sessions made of s under target
 * removed, a VM's disk unmounted from target/mnt first.
 * byol_session_edit: the editor on the root at root ("": /), cgroot
 * and own (the worlds' repo, NULL none) as byol_session gives them:
 * 0, or 1 when anything failed or was refused.
 */
const char	*byol_session_kept(const char *target, const char *name,
		    char *out, size_t cap);
int	byol_session_running(const char *cgroot, const char *name);
int	byol_session_line(const char *l, char nm[64], char iso[16]);
void	byol_session_unbuild(const char *target,
	    const struct install_session *s);
int	byol_session_edit(const char *root, const char *cgroot,
	    const char *own, int mode);
/* `swmtool world ...': a world added or removed, in rescue. */
int	cmd_world(int argc, char **argv);

/*
 * A session's lines in a slot's dom0.conf, the install's and rescue's,
 * or in byol's swm-wl.conf: its isolation, its root (an image's label in
 * the store; on byol a path, a container's directory or a VM's disk),
 * uid (APPLIANCE_SESSION_UID + u, u its place in its world or byol), slot's
 * color c, its network (none for NULL: rescue's, the dom0's, the monitor
 * pins), a VM's daemon, and its share line when share; then a
 * container's own (its agent, language, process limit, home -- a label,
 * or byol's directory, bound at /home/<s> -- the resolver bind when
 * resolv: rescue's).
 */
void	appliance_session_lines(FILE *f, const char *s, const char *iso,
	    const char *root, int slot, const char *net, int u, int c,
	    int share,
	    const char *gpu);
/*
 * Shape d's lines: a disposable's VM on root (a label, or byol's path),
 * its network d's (net: the box has one) or none, its GPU, and its
 * program sh's, the program[] line of its name.
 */
void	appliance_shape_lines(FILE *f, const struct install_shape_def *d,
	    const struct install_shape *sh, const char *root, int net);
/* Session s's session_disposable lines, one for each shape it lists. */
void	appliance_disposable_lines(FILE *f, const char *s,
	    const char *disposables);
/* Session s's workspace_session lines, one for each bit n - 1 of ws. */
void	appliance_ws_lines(FILE *f, const char *s, unsigned int ws);
/*
 * byol session s's lines (appliance_byol_conf's, swmtool session's): at
 * its byol paths (plan_byol_paths), uid place u, color c of slot's, a
 * container's language lang and its process limit its menu's default.
 */
void	appliance_byol_session(FILE *f, const struct install_session *s,
	    int u, int slot, int c, const char *lang);
/*
 * byol's swm-wl.conf, its sessions' lines in it; malloc'd, or NULL said.
 */
char	*appliance_byol_conf(const struct install_answer *ans);
/* Slot's color c, c below 1 + INSTALL_SESSIONS_MAX. */
const char	*appliance_color(int slot, int c);
void	appliance_container_lines(FILE *f, const char *s, const char *lang,
	    const char *pids, const char *home, int resolv);
/*
 * av in a jail around the image mounted at mnt: a tmpfs root of rescue's
 * tools, read-only, the image at /target, a fresh /dev and a pid-only
 * read-only proc, no capability but what a package's files and scripts
 * need (SYS_CHROOT among them), no new privileges.  0, or -1 said.
 */
int	upgrade_fill_jail(const char *mnt, const char *const *av);
/* `swmtool fill root|home ...': an image's fill (installer/fill.c). */
int	cmd_fill(int argc, char **argv);
/* `swmtool release sign ...': a kernel signed (installer/release.c). */
int	cmd_release(int argc, char **argv);
/* `swmtool kernel-verify ...': a blob directory checked (kernels.c). */
int	cmd_kernel_verify(int argc, char **argv);
/*
 * A world root's own files, once its packages are in, under the root open
 * as rootfd and never through a link or into a FIFO in it: C.UTF-8, the
 * fill's default and lang enabled in libc-locales, the default made it, the
 * desktop's fonts and foot, the resolver file, the root 0755, .old_root,
 * the home's mount point when home, swmdata and efi when rescue, and
 * when rescue own, the worlds' repo, and kernels, the release's VM
 * kernels, copied beside its swmtool (fill_repo_copy; the root mounted
 * at mnt).  The agent and rescue's
 * swmtool came as packages.  0, or -1 with the reason on stderr.
 */
int	fill_root_files(int rootfd, const char *mnt, const char *own,
	    const char *kernels, const char *session, const char *lang,
	    int home, int rescue, int dark);
/*
 * len bytes of buf as name in the directory dirfd, mode: never through a
 * link or into a FIFO, a regular file made or emptied first.  0, or -1
 * said.
 */
int	fill_file_at(int dirfd, const char *name, const void *buf, size_t len,
	    mode_t mode);
/*
 * ssh, the client, with no RSA (SSH_NO_RSA) in the root rootfd when it
 * has ssh: etc/ssh/ssh_config.d/10-scrotwmos.conf, and an Include of
 * ssh_config.d added to etc/ssh/ssh_config when it has none (Void's
 * has none).  0, or -1 said.
 */
int	fill_ssh_client(int rootfd);
/*
 * name in the directory dirfd, opened with flags (O_APPEND, O_CREAT and
 * mode too) never via a link and never blocking (a FIFO a package laid
 * there fails, it does not hang), and it must be a regular file.  The
 * fd, or -1 said.
 */
int	regular_at(int dirfd, const char *name, int flags, mode_t mode);
/*
 * The directory from, the worlds' repo or the VM kernels, copied into
 * the root rootfd (mounted at mnt) at APPLIANCE_REPO_DIR/name
 * (APPLIANCE_REPO_NAME, APPLIANCE_KERNELS_NAME), beside the place of its
 * swmtool, replacing one there whole or not at all.  0, or -1 said.
 */
int	fill_repo_copy(int rootfd, const char *mnt, const char *from,
	    const char *name);
/*
 * The flat directory path replaced whole: next (a leftover of a run cut
 * off removed first) made 0755 and built by make(next, arg), then
 * swapped for path in one step (RENAME_EXCHANGE; none there: renamed),
 * the old one removed, the parent synced.  A failure leaves path as it
 * was and no next.  0, or -1 said.
 */
int	fill_dir_replace(const char *path, const char *next,
	    int (*make)(const char *, void *), void *arg);
/*
 * The directory path gone: its entries, a directory's own first, never
 * through a link nor into another file system, then it; refused, said,
 * with anything mounted at or under it.  One not there is gone already.
 * 0, or -1.
 */
int	fill_dir_gone(const char *path);
/*
 * byol's swm-wl.conf in the root rootfd replaced whole by conf
 * (swmtool session's); the install's record of it following when the
 * file was as recorded, so an update still takes it for as written.  0,
 * or -1 said.
 */
int	fill_byol_conf(int rootfd, const char *conf);
/*
 * The root rootfd's keyboard, its compositor's service's, in buf (cap
 * bytes): a byol session's language (answer_lang), never asked; "us"
 * when unread.
 */
const char	*fill_byol_keyboard(int rootfd, char *buf, size_t cap);
/*
 * The kernel store at mnt/KERNELS_DIR laid from src, a release's VM
 * kernels (APPLIANCE_KERNELS_NAME): its index verified under pub (publen
 * bytes, a signify public key's body) before anything is written; each
 * blob the index names kept from the store there when its bytes hash to
 * its name, else unpacked from src's <sha256>.zst (one zstd frame, its
 * size within KERNELS_BLOB_MAX, the room checked first: the store's, and
 * when host is open, the file system under the store's image, host) as
 * <sha256>.partial, hashed as written, synced and renamed; the index and
 * its signature last; synced, every blob read back against its digest,
 * then swapped in whole (fill_dir_replace).  0, or -1 said, the store as
 * it was.  Of NVIDIA's GSP archives (gpu-fw-<family>) only fw's is
 * laid, none when fw is NULL.
 * fill_kernels: swmtool fill kernels, under the kernel key built in,
 * fw the box's card's (kernels_fw_family of /sys: the first GPU past
 * the display GPU with an allowed whole-GPU row that names one, or
 * NULL).
 */
int	kernels_lay(const char *src, const char *mnt, int host,
	    const uint8_t *pub, size_t publen, const char *fw);
const char	*kernels_fw_family(const char *sys);
int	fill_kernels(const char *src, const char *mnt, int host);
/*
 * The release's VM kernels at url, http or https, fetched by curl into
 * dir, a private directory: the index and its signature, checked under
 * the kernel key built in, then each blob it names as <sha256>.zst, for
 * kernels_lay to lay (it checks every byte again).  0, or -1 said.
 */
int	kernels_fetch(const char *url, const char *dir);
/*
 * The kernel key built in (KERNEL_PUB, RELEASE_KEY's kernel key):
 * the signify public key's body, its length in *len.  NULL, said, when
 * none is.
 */
const uint8_t	*appliance_kernel_key(size_t *len);
/*
 * The sha256 of flavor's blob in the release's VM kernels at src, as
 * its index names it, the index verified under the kernel key built in:
 * the digest the monitor reads from the world's kernel store laid from
 * it (kernel_blob_resolve).  0, or -1 said.
 */
int	kernels_flavor_sha(const char *src, const char *flavor,
	    uint8_t out[32]);

/*
 * swmtool update's NIC approvals kept: each NIC record of a world, under
 * its master in the GPU directory gfd, bound to this box (box) and to a
 * net VM kernel not kernel, sealed again for it, its card, address,
 * group, box and how as they were, into out (at most max, *n of them;
 * those past it said, "NIC records: N not kept"), each labelled as F5
 * names it, address and vendor:device, with its netdev and driver on the
 * box under sys when it has them.  Another box's: left.  0, or -1 said.
 * upgrade_nic_put: each written over its old one, the directory synced.
 * 0, or -1 said.
 */
#define UPGRADE_NICS_MAX	16
/* "dddd:bb:dd.f vvvv:dddd", a netdev and a driver: room for all four. */
#define UPGRADE_NIC_LABEL_LEN	96
struct upgrade_nic {
	char	name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t	env[KEYS_BLOB_OVERHEAD + GPU_NIC_REC_LEN];
	size_t	len;
	char	label[UPGRADE_NIC_LABEL_LEN];
};
int	upgrade_nic_reseal(int gfd, const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t kernel[GPU_ROM_SHA], const uint8_t box[GPU_ROM_SHA],
	    const char *sys, struct upgrade_nic *out, size_t max, size_t *n);
int	upgrade_nic_put(int gfd, const struct upgrade_nic *nic, size_t n);

/*
 * The devices at install: the box under sys (/sys) read as the boot reads
 * it, its fixed facts, its rows by id.  0, or -1 with the PCI devices
 * unreadable.
 */
struct dev_box;
int	appliance_devs(const char *sys, struct dev_box *b);
/*
 * The ROM of the function at addr under sysroot as the probe reads it
 * through VFIO (mon_probe.c, rom_read), read through sysfs instead: the
 * install's reading, which the first boot's probe must match.  Its
 * source by the ROM BAR's resource line (a start of 0 or the shadow
 * flag: the boot copy); its length the BAR's, as VFIO's ROM region; the
 * images the kernel maps (the rom file, enabled first when it is
 * sysfs's), 0xff past them as VFIO serves them; the digest and the walk
 * over that length.  Its identity (gpu_rom_id_read) and the reading into
 * rec, when 0.  0 read; 1 no ROM image; -1 not read.
 */
int	appliance_rom_read(const char *sysroot, const char *addr,
	    struct gpu_rom_rec *rec);

/*
 * Whether the install asks of device g's ROM: not the display GPU, its
 * box usable for it, its whole-device row allowed by the release, or
 * (nic) allowed at this install.  1 or 0.
 */
int	appliance_rom_asked(const struct dev_box *b, size_t g, int nic);
/*
 * The plan's nic_allow and rom_approve as records into app (app->in.rom,
 * .nicrec), approved at install (GPU_ROM_HOW_INSTALL) on day now: each
 * NIC one the box under sys may allow at install (dev_box_installable),
 * its ids the plan's, bound to its group, the box (gpu_box_ident) and the
 * net VM's kernel of the release's kernels (kernels_flavor_sha); each
 * ROM one the wizard asks (appliance_rom_asked), the device's
 * (appliance_rom_read), its sha256 the plan's.  None:
 * 0.  0, or -1 said, a plan another box's: nothing laid.
 */
int	appliance_approvals(const struct install_answer *ans,
	    const char *sys, const char *kernels, uint64_t now,
	    struct appliance *app);
/*
 * What C lays in a byol root, rootfd mounted at mnt (swmtool fill byol):
 * the tree under /usr/lib/scrotwmos, root's, swm-wl and scrotwmctl on
 * PATH, the compositor's config directory (the plan writes its config)
 * and runit service for user with keyboard, the swm-wl and dhcpcd
 * services on, VT 2's getty off, and with serial (the answer's
 * serial_console, or NULL) a getty on that port at its speed.  0, or -1
 * with the reason on stderr.
 */
int	fill_byol_files(int rootfd, const char *mnt, const char *user,
	    const char *keyboard, const char *tree, const char *serial);
/*
 * The uplink a byol install went out on: the link of the default route in
 * route (/proc/net/route's form, the lowest metric's), its name in ifn
 * (ifcap bytes); wired when net (/sys/class/net) has it Ethernet, with no
 * radio, and not a bridge, its MAC then in mac (cap bytes).  1 wired, 0
 * not (Wi-Fi, another kind; ifn "" for no default route), -1 said.
 */
int	fill_uplink_wired(const char *route, const char *net, char *mac,
	    size_t cap, char *ifn, size_t ifcap);

#endif /* SWMTOOL_APPLIANCE_H */
