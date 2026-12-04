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

#ifndef _LIBSESSION_MONITOR_KEYS_H_
#define _LIBSESSION_MONITOR_KEYS_H_

#include <stddef.h>
#include <stdint.h>

/*
 * Monitor-held world master.  The world master is the one long-lived secret,
 * and it lives ONLY in the root privsep MONITOR -- the TCB that opens the
 * dm-crypt images and never drops privilege.  The compositor never holds it:
 * the monitor derives each session's layer-2 key itself at image-open, so no
 * key crosses the privsep wire, and the monitor answers screen-unlock checks
 * on the compositor's behalf.
 *
 * The master is read from the stub's boot handoff AFTER the privsep fork (so the
 * compositor child never inherits it), held mlock'd + MADV_DONTDUMP, and wiped
 * on monitor exit.
 */

/*
 * Read + ingest the boot handoff file at path (KEYS_HANDOFF_PATH, which the
 * kernel unpacked from the stub's appended initrd; monitor, root, called once
 * post-fork, and only as PID 1), then overwrite it with zeros and unlink it.
 * Only a regular file with one link, owned by the caller's uid (geteuid(): 0
 * in the monitor), is touched; anything else is refused and left alone.  Such
 * a file must also be closed to group and other and exactly KEYS_HANDOFF_LEN
 * bytes of a valid handoff, or it is refused and destroyed.  Returns 0 if a
 * master is now held, -1 otherwise (absent, left alone, or destroyed); no
 * master is then held, and encrypted sessions fail closed.  A missing handoff
 * is not fatal to boot.
 */
int	monitor_keys_load(const char *path);

/* Ingest a raw KEYS_HANDOFF_LEN handoff blob directly (the read path's core;
 * also the unit-test entry).  Caller owns + wipes buf.  0 held, -1 malformed. */
int	monitor_keys_ingest(const uint8_t *buf, size_t len);

/* True once the monitor holds a master (the box is data-unlocked). */
int	monitor_keys_have(void);

/*
 * Derive session `id`'s layer-2 image key into out (KEYS_DATA_KEY_LEN bytes).
 * 0 on success, -1 if no master is held / bad args.  Caller wipes out.
 */
int	monitor_keys_session_key(const char *id, uint8_t *out, size_t outlen);

/*
 * A world's file for rec's place (keys_world_seal) into out, its
 * plaintext on the held pages alone: rec, the world's settings and Wi-Fi
 * networks from its record in storefd, and its config,
 * KEYS_CONFIG_CONF_FILE and KEYS_CONFIG_HOST_FILE beneath rootfd, each
 * whole; the master sealed under key, the one the place's header holds
 * (KEYS_HOME_KEY_LEN), and under the phrase's, the body under the
 * master, with gen.  KEYS_WORLD_LEN, or 0 (no master held, a record or
 * config not read, one too long, a key of zeros).
 */
struct keys_place_rec;
size_t	monitor_keys_world_seal(int rootfd, int storefd,
	    const struct keys_place_rec *rec, const uint8_t *key, uint64_t gen,
	    uint8_t *out, size_t cap);

/*
 * The world's mark (world_mark.h) from the held master, by the label
 * MONITOR_KEYS_MARK_ID, which no image's label can be: its grammar
 * (session_image_path_valid) has no space.  0, or -1 with no master held.
 */
#define MONITOR_KEYS_MARK_ID	"world mark"
struct world_mark;
int	monitor_keys_mark(struct world_mark *m);

/*
 * Verify a lock-screen password against the held screen hash.  0 iff it matches
 * (constant-time), -1 otherwise (including no master held).
 */
int	monitor_keys_screen_verify(const char *pass);

/*
 * Hand out the swmdata (layer-1) disk key ONCE: copy it into out
 * (KEYS_DISK_KEY_LEN bytes) and wipe the held copy, so the disk key is
 * resident only until the monitor has opened swmdata at boot.  0 on success,
 * -1 if none is held (no handoff, or already taken) / bad args.  Caller
 * wipes out at last use.
 */
int	monitor_keys_take_disk_key(uint8_t *out, size_t outlen);

/*
 * Copy the world's home-image key into out (KEYS_HOME_KEY_LEN bytes).  Held
 * for the boot, like the master: a session that restarts opens its home
 * again.  0 on success, -1 if the handoff carried none (a world with no
 * home image) / bad args.  Caller wipes out at last use.
 */
int	monitor_keys_home_key(uint8_t *out, size_t outlen);
/*
 * A flat point's name in the old flat store (keys_point_name) under the
 * held master, for its move into its session's directory: into out
 * (KEYS_POINT_NAME_LEN hex and a NUL); the master never leaves.  0, or
 * -1 with no master held or the label and hour refused.
 */
int	monitor_keys_point_name(const char *label, const char *hour,
	    char *out);
/*
 * Session's directory name in the store's tt/ (keys_tt_dir) under the
 * held master, into out (KEYS_TT_DIR_LEN hex and a NUL).  0, or -1 with
 * no master held or the name refused.
 */
int	monitor_keys_tt_dir(const char *session, char *out);

struct gpu_rom_id;
struct gpu_rom_rec;
struct gpu_rom_note;
/*
 * A held GPU's record and note in dirfd, under the world's master
 * (gpu_rom.h): gpu_rom_rec_read's 0, 1 (no file) or -1, and *has_note 1
 * when its note opened; a note that does not open is -1, as a record
 * that does not.  No master, no world: 1, no record.
 */
int	monitor_keys_gpu(int dirfd, const struct gpu_rom_id *id,
	    struct gpu_rom_rec *rec, struct gpu_rom_note *note, int *has_note);
/*
 * A GPU's note sealed under the world's master into out (cap bytes), its
 * file's name into name: the envelope's length, or 0 (no master, no
 * room).  The name alone: 0, or -1.
 */
size_t	monitor_keys_gpu_note(const struct gpu_rom_note *note, char *name,
	    uint8_t *out, size_t cap);
int	monitor_keys_gpu_note_name(const struct gpu_rom_id *id, char *name);
/* A GPU's approved record sealed as the note is: its length, or 0. */
size_t	monitor_keys_gpu_rec(const struct gpu_rom_rec *rec, char *name,
	    uint8_t *out, size_t cap);
/* The record's file name: 0, or -1 (no master). */
int	monitor_keys_gpu_rec_name(const struct gpu_rom_id *id, char *name);
/*
 * The world's records in dirfd, as gpu_rom_rec_list: 0, -1 when the
 * directory does not read, 1 with no master.
 */
int	monitor_keys_gpu_list(int dirfd, struct gpu_rom_rec *out, size_t max,
	    size_t *n, size_t *more);
/*
 * A NIC measured on its box (gpu_rom.h, gpu_nic_rec): its record read
 * (gpu_nic_rec_read's 0, 1 or -1; no master, 1), sealed (its length, or
 * 0), named (0, or -1), and the world's listed (as monitor_keys_gpu_list).
 */
struct gpu_nic_rec;
int	monitor_keys_nic(int dirfd, const struct gpu_rom_id *id,
	    struct gpu_nic_rec *rec);
size_t	monitor_keys_nic_rec(const struct gpu_nic_rec *rec, char *name,
	    uint8_t *out, size_t cap);
int	monitor_keys_nic_name(const struct gpu_rom_id *id, char *name);
int	monitor_keys_nic_list(int dirfd, struct gpu_nic_rec *out, size_t max,
	    size_t *n, size_t *more);

/*
 * The owner's consent to dev.vm's uplink (KEYS_BLOB_UPLINK), one a world
 * in dirfd: the adapter it names, by its identity (the monitor's hash of
 * its record, no port in it) and its ids, four hex digits each, NUL'd.
 * monitor_keys_uplink: read into *r, 0, 1 none (no master: none), -1 one
 * that does not open, *r zeroed.  _put: written, 0 or -1.  _drop:
 * removed, 0, 1 there was none, -1 it stays.
 */
#define MONITOR_UPLINK_ID	32
#define MONITOR_UPLINK_HEX	8
struct monitor_uplink_rec {
	uint8_t	id[MONITOR_UPLINK_ID];
	char	vendor[MONITOR_UPLINK_HEX];
	char	product[MONITOR_UPLINK_HEX];
};
int	monitor_keys_uplink(int dirfd, struct monitor_uplink_rec *r);
int	monitor_keys_uplink_put(int dirfd, const struct monitor_uplink_rec *r);
int	monitor_keys_uplink_drop(int dirfd);

/*
 * The world's share (KEYS_BLOB_SHARE): open its blob, named by the held
 * master, in the image store open as storefd, into key (KEYS_SHARE_KEY_LEN
 * bytes) and label (its image's, a store label with no '/'; labellen above
 * SESSION_IMAGE_LABEL_MAX).  0 on success; 1 when the world's blob says
 * "none" (an empty label), it has no blob, or no master is held (no
 * world); -1 on bad args, or a blob that does not open or is not
 * KEYS_SHARE_BLOB_LEN.  Caller wipes key at last use.
 */
int	monitor_keys_share(int storefd, uint8_t *key, size_t keylen,
	    char *label, size_t labellen);

/*
 * The world's kernel store (KEYS_BLOB_KERNELS): its image's name in the
 * store, derived from the held master (KEYS_BLOB_NAME_LEN + 1 bytes),
 * and its key as a root's, keys_data_key of that name (KEYS_DATA_KEY_LEN
 * bytes).  0 on success; 1 when no master is held (no world); -1 on bad
 * args.  Caller wipes key.
 */
int	monitor_keys_kernels(char *name, uint8_t *key, size_t keylen);

struct keys_place_rec;
/*
 * A session's record: PLACE_REC in its directory dirfd, named dir in the
 * store's tt/, sealed under its own master (keys_tt_master), into *r.  0
 * with r's kind not KEYS_PLACE_NONE; 1 for "none", no file, or no master
 * held (no world), r's flags then F11's switch (KEYS_PLACE_TM_*) a none
 * record keeps, r zeroed but for them; -1 for one that does not open or
 * is not KEYS_PLACE_REC_LEN, r zeroed.  Caller wipes r.
 */
int	monitor_keys_rec(int dirfd, const char *dir, struct keys_place_rec *r);
/*
 * r sealed so into the session's directory: a new file, fsynced, renamed
 * over the record, the directory fsynced.  0, or -1.
 */
int	monitor_keys_rec_write(int dirfd, const char *dir,
	    const struct keys_place_rec *r);
/*
 * The session's record sealed again as it is, a new salt: at each point,
 * so its bytes change each hour whether its fields do or not.  0; 1 when
 * there is none to seal (no file, no master); -1.
 */
int	monitor_keys_rec_reseal(int dirfd, const char *dir);
/*
 * The world's record (KEYS_BLOB_PLACE), named by the held master, in the
 * image store open as storefd: its settings (F12), and of the old flat store
 * the place and F11's switch, for the move into a session's directory.
 * monitor_keys_rec's 0, 1 and -1.
 */
int	monitor_keys_place(int storefd, struct keys_place_rec *r);
/*
 * r sealed into the world's record: a new file, fsynced, renamed over
 * it, the store fsynced; its one size.  The caller gives the store its
 * one time back.  0, or -1.
 */
int	monitor_keys_place_write(int storefd, const struct keys_place_rec *r);
/*
 * The world's record sealed again as it is, a new salt: at each point,
 * so the store shows no world's settings changing and another's not.
 * 0; 1 when there is none to seal (no file, no master); -1.
 */
int	monitor_keys_place_reseal(int storefd);
/*
 * Its place and F11's switch moved into the session directory dirfd,
 * named dir (place_rec_move), its settings kept.  0 moved; 1 none to
 * move (no file, no master, the settings alone); -1.
 */
int	monitor_keys_place_move(int storefd, int dirfd, const char *dir);
/*
 * A place record's room on the held secrets' page, wiped in a forked
 * child as they are: a job's copy child, forked while the record (its
 * place master) is in use, finds zeros there.  NULL when no master is
 * held.  The caller wipes it after.
 */
struct keys_place_rec	*monitor_keys_place_scratch(void);
/* The flat anchor's name in the store for label's home, for its move. */
int	monitor_keys_anchor_name(const char *label, char *out);

struct keys_hotplug;
/*
 * A hot-plug disk of this world's (keys.h, keys_hotplug), the
 * master never out of here.  monitor_keys_hot_seal: h's tag, 0 or -1.
 * monitor_keys_hot_open: tag opened as this world's into *h, 0 or -1 (not
 * this world's).  monitor_keys_hot_key: its crypt's key, 0 or -1.
 * monitor_keys_hot_rec: the count its record in dirfd holds into *gen,
 * and whether its file system is made into *made (1 when there is no
 * record: only a record says one is due), 0, 1 none, -1 one that does
 * not open.  monitor_keys_hot_put: its record, h's count and made,
 * written in dirfd, 0 or -1.  No master: -1 (rec 1).
 */
int	monitor_keys_hot_seal(const struct keys_hotplug *h, uint8_t *tag);
int	monitor_keys_hot_open(const uint8_t *tag, struct keys_hotplug *h);
int	monitor_keys_hot_key(const uint8_t *id, uint8_t *key);
int	monitor_keys_hot_rec(int dirfd, const uint8_t *id, uint64_t *gen,
	    int *made);
int	monitor_keys_hot_put(int dirfd, const struct keys_hotplug *h,
	    int made);

/* The held screen hash into out (KEYS_SCREEN_HASH_LEN).  0, or -1. */
int	monitor_keys_screen_hash(uint8_t *out, size_t outlen);

/* Wipe every held secret (monitor exit / relock). */
void	monitor_keys_clear(void);

#endif /* _LIBSESSION_MONITOR_KEYS_H_ */
