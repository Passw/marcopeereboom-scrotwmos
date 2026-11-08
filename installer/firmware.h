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
 * The machine's firmware, picked at install and again by swmtool firmware
 * refresh in rescue (doc/open-questions.html, the lay-down; "The firmware
 * as built").  The names come from the devices, never a log: each device's
 * modalias under /sys/bus/ is matched against the device table
 * (firmware_map, mkfwmap.sh), the dom0 kernel's built-in drivers that
 * declare firmware, with the ids they claim; a driver that claims none
 * is every machine's (the dom0 has none since cfg80211 left it).  Each
 * such driver's names are taken, as its package ships them; with them,
 * this CPU's early microcode.  They come from Void's packages on the
 * install's repo (signatures checked by xbps), installed into an empty
 * scratch root that has no shell, so no package script runs, and only the
 * files named are read out.  The result is keys_firmware_rec's
 * plaintext, which provision seals as KEYS_BLOB_FIRMWARE.  v0.0.1: what
 * the install can fetch; an offline image that ships firmware is v0.0.2.
 */

#ifndef _FIRMWARE_H_
#define _FIRMWARE_H_

#include <stddef.h>
#include <stdint.h>

#define FIRMWARE_NAMES_MAX	512	/* names taken from one table */

/*
 * The device table: per driver, its firmware names (fw) and the device ids
 * it claims (alias, fnmatch patterns as modalias reads), each list ended
 * by a NULL mod.  release is the kernel's uname -r; "" and no names: a
 * swmtool built without the kernel.  firmware_map is the generated one.
 */
struct fwmap_ent {
	const char	*mod;
	const char	*val;
};
struct fwmap {
	const char		*release;
	const struct fwmap_ent	*alias;
	const struct fwmap_ent	*fw;
};
extern const struct fwmap	firmware_map;

/*
 * The names map's drivers want for the devices under sys (/sys): each
 * once, at most max, each a name keys_firmware_rec takes under
 * lib/firmware/ (others are said and left), net[i] 1 when a network card
 * wants it (its firmware laid again for the net VM, KEYS_FIRMWARE_NETVM).
 * names[i] are malloc'd; the count, or -1 on no memory.
 */
int		 firmware_names(const struct fwmap *map, const char *sys,
		    char **names, int *net, int max);

/* The Void package that ships name (a name under /usr/lib/firmware). */
const char	*firmware_pkg(const char *name);
/*
 * Whether file, a name under /usr/lib/firmware with or without .zst, is
 * of decl's family: decl an Intel Wi-Fi name as iwlwifi declares it
 * (iwlwifi-<mac>-<step>-<rf>-<step>-c<core>.ucode), file the same at any
 * MAC stepping and a core no higher, or the family's .pnvm.  1 or 0.
 */
int		 firmware_family(const char *decl, const char *file);

/*
 * This CPU's early microcode, from cpuinfo (/proc/cpuinfo's text): the
 * package, the file under /usr/lib/firmware, and the record's name
 * (KEYS_FIRMWARE_UCODE_INTEL or _AMD).  0, or -1 for a CPU with none.
 */
int		 firmware_ucode(const char *cpuinfo, const char **pkg,
		    char *file, size_t filelen, const char **rec);

/*
 * The whole pick, from this machine's devices and CPU, fetched from repo:
 * *out (malloc'd) and *len, keys_firmware_rec's plaintext; none at all is
 * 0 with *out NULL.  What it cannot fetch or find it says, and goes on
 * without: a box with no firmware still installs.  -1 only on no memory.
 */
int		 firmware_collect(const char *repo, uint8_t **out,
		    size_t *len);

#endif /* _FIRMWARE_H_ */
