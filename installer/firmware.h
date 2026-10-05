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
 * The machine's firmware, picked at install (the
 * lay-down; "The firmware as built").  The installer's kernel is the
 * dom0's config, so the files its drivers asked for and did not find --
 * "Direct firmware load for <name> failed" in its log, or a driver's own
 * "Unable to load firmware <name> (" (r8169 asks nowarn) -- are the ones the
 * dom0 will ask for; with them, this CPU's early microcode.  They come
 * from Void's packages on the install's repo (signatures checked by
 * xbps), installed into an empty scratch root that has no shell, so no
 * package script runs, and only the files named are read out.  The
 * result is keys_firmware_rec's plaintext, which provision seals as
 * KEYS_BLOB_FIRMWARE.  v0.0.1: what the install can fetch; an offline
 * image that ships firmware is v0.0.2.
 */

#ifndef _FIRMWARE_H_
#define _FIRMWARE_H_

#include <stddef.h>
#include <stdint.h>

#define FIRMWARE_NAMES_MAX	64	/* names taken from one log */

/*
 * The names the kernel log log (NUL-terminated text) says were asked for
 * and not found, each once, at most FIRMWARE_NAMES_MAX, each a name
 * keys_firmware_rec takes under lib/firmware/ (others are said and left).
 * names[i] are malloc'd; the count, or -1 on no memory.
 */
int		 firmware_names(const char *log, char **names, int max);

/* The Void package that ships name (a name under /usr/lib/firmware). */
const char	*firmware_pkg(const char *name);

/*
 * This CPU's early microcode, from cpuinfo (/proc/cpuinfo's text): the
 * package, the file under /usr/lib/firmware, and the record's name
 * (KEYS_FIRMWARE_UCODE_INTEL or _AMD).  0, or -1 for a CPU with none.
 */
int		 firmware_ucode(const char *cpuinfo, const char **pkg,
		    char *file, size_t filelen, const char **rec);

/*
 * The whole pick, from this kernel's log and CPU, fetched from repo:
 * *out (malloc'd) and *len, keys_firmware_rec's plaintext; none at all is
 * 0 with *out NULL.  What it cannot fetch or find it says, and goes on
 * without: a box with no firmware still installs.  -1 only on no memory.
 */
int		 firmware_collect(const char *repo, uint8_t **out,
		    size_t *len);

#endif /* _FIRMWARE_H_ */
