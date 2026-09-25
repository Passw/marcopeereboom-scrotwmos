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
#define APPLIANCE_IMAGE		"dom0.signed"	/* [sig || the dom0 image] */
#define APPLIANCE_PK		"release.pub"	/* the release key, raw */
#define APPLIANCE_KEYMAP	"keymap"	/* the layout the image has */
#define APPLIANCE_AGENT		"scrotwmd"	/* the static session agent */

/* The session uid every world's session runs as (session_uid). */
#define APPLIANCE_SESSION_UID	500001
/* A root and a home: thin, so only what is written takes room. */
#define APPLIANCE_ROOT_BYTES	(8ULL << 30)
#define APPLIANCE_HOME_BYTES	(8ULL << 30)
/*
 * The smallest ESP: room for an update to write every slot's new blobs
 * beside the old before it removes them, and for the firmware blobs to come.
 */
#define APPLIANCE_ESP_MIN_MIB	1024

struct appliance_media {
	char		*stub;		/* its path */
	size_t		 stubsize;
	char		*agent;		/* its path */
	uint8_t		*image;		/* [sig || image] */
	size_t		 imagelen;
	uint8_t		 pk[KEYS_SIGN_PK_LEN];
	char		*keymap;
};

struct appliance {
	struct appliance_media	 media;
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
	char			*label[PROVISION_IMAGES_MAX];
	char			**fill[PROVISION_IMAGES_MAX];
	char			*disk;		/* the disk the gates passed */
	char			*espdev;	/* its partition 1 */
	char			*esp;		/* where it mounts */
	char			*swmdata;	/* its partition 2 */
};

/*
 * Read the release directory dir into m: the stub and the agent (paths,
 * checked to be regular files, the agent executable), the signed image,
 * the release key (exactly KEYS_SIGN_PK_LEN bytes) and the keymap (one
 * layout name).  0, or -1 with the reason on stderr.
 */
int	appliance_media(const char *dir, struct appliance_media *m);

/*
 * Build a's provision input from ans (a dom0 with worlds) and a->media for
 * disk -- its partition 1 the ESP, mounted at esp, its partition 2
 * swmdata -- each image filled by fill (swmtool fill, or a test's stand-in,
 * as argv[0]).  Refused: an answer keyboard other than the media's keymap,
 * a timezone other than UTC, a repo that is not https or a local path.  No
 * password yet (appliance_passwords).  0, or -1 with the reason on stderr.
 */
int	appliance_compute(const struct install_answer *ans, const char *disk,
	    const char *esp, const char *fill, struct appliance *a);

/*
 * Each slot's password: from file (lines "username password", bound by
 * name: a missing, extra, unknown or repeated name is refused; the file a
 * regular one no other user can read), or else, unless batch and when
 * stdin is a terminal, asked twice with echo off.  Each is kept in locked
 * memory until appliance_free.  Errors name a line or a slot by number,
 * never a username.  0, or -1.
 */
int	appliance_passwords(struct appliance *a, const char *file, int batch);

/* The ESP's size in MiB: the stub and every slot's blobs, with room. */
unsigned long	appliance_esp_mib(const struct appliance *a);

/*
 * The plan's lay-down, a STEP_CALL, arg a struct appliance: in a mount
 * namespace of its own, the partitions proved the disk's, the ESP mounted,
 * provision, then the stub at \EFI\BOOT\BOOTX64.EFI -- last, so a failed
 * install never boots -- and the ESP unmounted.  0, or -1.
 */
int	appliance_laydown(const void *arg);

/* Free a, wiping every password and config first. */
void	appliance_free(struct appliance *a);

/* `swmtool fill root|home ...': an image's fill (installer/fill.c). */
int	cmd_fill(int argc, char **argv);

#endif /* SWMTOOL_APPLIANCE_H */
