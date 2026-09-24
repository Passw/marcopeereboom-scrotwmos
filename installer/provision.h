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

#include <stddef.h>	/* size_t */
#include <stdint.h>	/* uint64_t, uint8_t */

#include "lib/libkeys/keys.h"	/* struct keys_config, KEYS_MAX_SLOTS */


/*
 * M7 appliance provisioning (installer/provision.c): the one provisioner.
 * One call lays a whole install and cleans up after itself.
 *
 * provision(in): check everything first -- refused before anything is
 * made: no release key, no ESP, no world or more than PROV_WORLDS_MAX, a
 * world with no slot or more than PROV_SLOTS_MAX, more than KEYS_MAX_SLOTS
 * slots in all, a username used twice, a credential the stub cannot type
 * (keys_typeable, user at most KEYS_WORLD_USER_MAX, pass 1 to
 * KEYS_WORLD_PASS_MAX), a boot image too large for the stub or not signed
 * by release_pk (the key the stub trusts), a config keys_config_build
 * refuses, more than PROVISION_IMAGES_MAX images or images with no store,
 * an image of no world or a home its world lacks, an image label the
 * monitor would not key by (session_image_label_valid) or with a '/', two
 * images with one label, images with no memory /tmp for their key-files,
 * an ESP that is a link or already holds a keys.wrap, a store that is a
 * link or not root's alone.
 *
 * Then, in this ONE process, make the swmdata disk key (D1), a master per
 * world and a home key per world that has a home, in locked memory; write
 * to the ESP every blob the stub opens -- per slot the sealed boot image
 * ([sig || image], already release-signed: the installer never holds that
 * key) and the sealed world config; per world the sealed disk key, and
 * the sealed home key if it has one; make each image in the store and
 * LUKS2-format it the way the daemonless dom0 opens it (aes-xts-plain64,
 * 512-bit key, data at 32768 512-byte sectors, 4096-byte sector, an empty
 * xfs inside) under its key: keys_data_key(master, label) for a root, the
 * world's home key for a home; and last write keys.wrap, each slot
 * wrapping its world's master under its (user, pass).  An ESP with a
 * keys.wrap is a whole install: any failure removes every blob and image
 * the call made.  No file is clobbered.  SIGINT/SIGTERM/SIGHUP are held
 * for the call.  Returns 0, or -1 with the reason on stderr.  Runs as
 * root when there are images (it forks cryptsetup and mkfs.xfs).
 *
 * The keys live in locked pages and are wiped before return; the key-file
 * cryptsetup reads is on the memory /tmp, shredded at once; libkeys' own
 * working copies (sealing, slot wrapping) are wiped, not locked.  No key
 * reaches argv, env or a log.
 */
/* A world's slots: A, or A and B. */
#define PROV_SLOTS_MAX			2
#define PROV_WORLDS_MAX			KEYS_MAX_SLOTS
/* An install's images: a root per slot and a home per world. */
#define PROVISION_IMAGES_MAX		(KEYS_MAX_SLOTS + PROV_WORLDS_MAX)
/* The name the stub reads keys.wrap by. */
#define PROVISION_WRAP_NAME		"keys.wrap"
/* 1 GiB, sparse. */
#define PROVISION_IMAGE_DEFAULT_BYTES	(1ULL << 30)
struct prov_slot {
	const char		*user;
	const char		*pass;
	const uint8_t		*image;		/* signed: [sig || image] */
	size_t			 imagelen;
	struct keys_config	 config;
};
struct prov_world {
	struct prov_slot	 slot[PROV_SLOTS_MAX];
	size_t			 nslot;
	int			 home;		/* the world has a home */
};
struct prov_image {
	size_t			 world;		/* its world, by index */
	const char		*label;		/* its name in the store */
	int			 home;		/* the world's home */
	uint64_t		 bytes;		/* 0: the default */
};
struct prov_install {
	const uint8_t		*release_pk;	/* KEYS_SIGN_PK_LEN */
	const char		*esp;
	const struct prov_world	*worlds;
	size_t			 nworld;
	const char		*store;		/* the image store's root */
	const struct prov_image	*images;
	size_t			 nimage;
};
int	provision(const struct prov_install *in);

#endif /* SWMTOOL_PROVISION_H */
