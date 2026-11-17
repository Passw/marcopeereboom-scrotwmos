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
 * chainload_test: a minimal EFI payload used ONLY by the swmstub boot test
 * (regress/test_stub.sh) to prove the stub's LoadImage/StartImage
 * chainload path.  It is NOT part of the signed stub and is not built by
 * `all`; it stands in for the real boot image.  It prints a marker the
 * test greps for, then returns to the stub (a real OS image would call
 * ExitBootServices and never return).
 *
 * It also takes the stub's initrd the way the kernel's EFI stub does
 * (efi_load_initrd_dev_path): LocateDevicePath on the Linux initrd device
 * path, LoadFile2 for the size, then to fill.  The initrd is two archives:
 * the world's config (two directories and three fixed files, root, the
 * boot partition when the stub named one, then a trailer), whose hostname
 * and partition it prints for the test to match, the layout's keymap
 * when the ESP has one (its first line printed), and the
 * handoff when the stub built one.  It checks both shapes and proves the
 * stub gave it once: a third call finds nothing.  It proves the stub kept
 * no copy: it follows its own LoadedImage ParentHandle to the stub's
 * loaded image and scans the stub's whole image (ImageBase, ImageSize:
 * code, data, the static archive) for the handoff payload and for the
 * master.  It checks that no handoff EFI variable exists.  It prints
 * PCR 8, which the stub measured the image into.  It prints
 * verdicts only, never a handoff byte, and wipes its copy.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

/* Firmware entry; no C caller, so declare it for -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void
say(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

/* The stub's runtime (rt.o) is linked in: memcmp, strlen, explicit_bzero. */
#define same(a, b, n)	(memcmp((a), (b), (n)) == 0)

/* n bytes at needle occur somewhere in the len bytes at hay. */
static int
occurs(const UINT8 *hay, UINTN len, const UINT8 *needle, UINTN n)
{
	UINTN	i, j;

	for (i = 0; i + n <= len; i++) {
		for (j = 0; j < n && hay[i + j] == needle[j]; j++)
			;
		if (j == n)
			return (1);
	}
	return (0);
}

/*
 * The stub's image still holds the payload, or a secret in it: the master,
 * the disk key, and the home key when the handoff carries one.  The keys
 * are the archive's tail, what a short wipe would leave.  The stub is our
 * parent: LoadImage named it ParentImageHandle.  -1 if its loaded image
 * cannot be found (a failure too: nothing was scanned).
 */
static int
stub_holds(EFI_SYSTEM_TABLE *st, EFI_HANDLE image, const UINT8 *payload)
{
	EFI_GUID			 li_guid =
					    EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*me, *stub;
	const UINT8			*base;

	if (bs->HandleProtocol(image, &li_guid, (VOID **)&me) != EFI_SUCCESS ||
	    me->ParentHandle == (EFI_HANDLE)0 ||
	    bs->HandleProtocol(me->ParentHandle, &li_guid, (VOID **)&stub) !=
	    EFI_SUCCESS || stub->ImageBase == (VOID *)0 || stub->ImageSize == 0)
		return (-1);
	base = stub->ImageBase;
	return (occurs(base, stub->ImageSize, payload, KEYS_HANDOFF_LEN) ||
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_MASTER,
	    KEYS_MASTER_LEN) ||
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_DISK,
	    KEYS_DISK_KEY_LEN) ||
	    ((payload[KEYS_HANDOFF_OFF_FLAGS] & KEYS_HANDOFF_HOME) != 0 &&
	    occurs(base, stub->ImageSize, payload + KEYS_HANDOFF_OFF_HOME,
	    KEYS_HOME_KEY_LEN)));
}

/* The Linux initrd device path, as the kernel's EFI stub spells it. */
static const EFI_INITRD_DEVICE_PATH	initrd_dp =
    EFI_INITRD_DEVICE_PATH_INIT;

/* The newc file entry up to nlink: magic, ino 1, 0100400, uid 0, gid 0, 1. */
static const char	entry_head[] = "070701" "00000001" "00008100"
    "00000000" "00000000" "00000001";

/* The archive shape: file entry, name, payload magic, trailer name. */
static int
archive_ok(const UINT8 *buf)
{
	UINTN	off, trl;

	off = KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_HANDOFF_FILE));
	trl = off + KEYS_CPIO_ALIGN((size_t)KEYS_HANDOFF_LEN);
	return (same(buf, entry_head, sizeof(entry_head) - 1) &&
	    same(buf + KEYS_CPIO_HDR_LEN, KEYS_HANDOFF_FILE,
	    sizeof(KEYS_HANDOFF_FILE)) &&
	    same(buf + off, "SWMB", 4) &&
	    same(buf + trl + KEYS_CPIO_HDR_LEN, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER)));
}

/* One newc header field: 8 hex digits at off.  -1 if not hex. */
static long
field(const UINT8 *h, UINTN off)
{
	long	v = 0;
	UINTN	i;
	UINT8	c;

	for (i = 0; i < 8; i++) {
		c = h[off + i];
		if (c >= '0' && c <= '9')
			v = v * 16 + (c - '0');
		else if (c >= 'A' && c <= 'F')
			v = v * 16 + (c - 'A' + 10);
		else
			return (-1);
	}
	return (v);
}

/* The world's hostname, from the config archive, for the verdict. */
static CHAR16	cfg_host[KEYS_CONFIG_HOST_MAX + 1];
/* The boot partition, when the archive carries it, less its newline. */
static CHAR16	cfg_part[KEYS_CONFIG_PART_LEN];

/* The bytes from a to b are all zero (the newc padding). */
static int
zeros(const UINT8 *a, const UINT8 *b)
{
	for (; a < b; a++)
		if (*a != 0)
			return (0);
	return (1);
}

/*
 * The config archive at the front of the len bytes at buf: etc and
 * etc/scrotwmos, root 0755 directories, then dom0.conf, dom0.fstab and
 * hostname, root 0644 regular files, then the boot partition when the
 * stub gave one (root 0644, KEYS_CONFIG_PART_LEN bytes, a newline last),
 * then the trailer.  Every header field is checked (ino 2..7 in order,
 * the trailer's 0; uid, gid, mtime, the devices and the check all 0;
 * nlink 1), and every pad is zero.  The hostname lands in cfg_host, the
 * partition in cfg_part.  Returns the archive's length, 0 if it is not
 * that archive.
 */
static UINTN
config_len(const UINT8 *buf, UINTN len)
{
	static const char *const	 names[7] = { KEYS_CONFIG_ETC_DIR,
					    KEYS_CONFIG_CONF_DIR,
					    KEYS_CONFIG_CONF_FILE,
					    KEYS_CONFIG_FSTAB_FILE,
					    KEYS_CONFIG_HOST_FILE,
					    KEYS_CONFIG_PART_FILE,
					    KEYS_CPIO_TRAILER };
	static const long		 modes[7] = { 040755, 040755,
					    0100644, 0100644, 0100644, 0100644,
					    0 };
	UINTN				 off = 0, i, k, nsz, fsz, hoff = 0;
	UINTN				 hlen = 0, poff = 0, plen = 0;
	const UINT8			*h;

	for (i = 0; i < 7; i++) {
		if (len - off < KEYS_CPIO_HDR_LEN)
			return (0);
		h = buf + off;
		/* No boot partition: the trailer follows the hostname. */
		if (i == 5 && field(h, 94) == (long)sizeof(KEYS_CPIO_TRAILER))
			i++;
		nsz = strlen(names[i]) + 1;
		if (!same(h, "070701", 6) ||
		    field(h, 6) != (i < 6 ? (long)(2 + i) : 0) ||
		    field(h, 14) != modes[i] || field(h, 22) != 0 ||
		    field(h, 30) != 0 || field(h, 38) != 1 ||
		    field(h, 46) != 0 || field(h, 62) != 0 ||
		    field(h, 70) != 0 || field(h, 78) != 0 ||
		    field(h, 86) != 0 || field(h, 94) != (long)nsz ||
		    field(h, 102) != 0 ||
		    (fsz = (UINTN)field(h, 54)) > len ||
		    ((i < 2 || i == 6) && fsz != 0) ||
		    (i == 5 && fsz != KEYS_CONFIG_PART_LEN) ||
		    len - off < KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz) ||
		    !same(h + KEYS_CPIO_HDR_LEN, names[i], nsz) ||
		    !zeros(h + KEYS_CPIO_HDR_LEN + nsz,
		    h + KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz)))
			return (0);
		off += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz);
		if (len - off < KEYS_CPIO_ALIGN(fsz) ||
		    !zeros(buf + off + fsz, buf + off + KEYS_CPIO_ALIGN(fsz)))
			return (0);
		if (i == 4) {
			if (fsz == 0 || fsz > KEYS_CONFIG_HOST_MAX)
				return (0);
			hoff = off;
			hlen = fsz;
		}
		if (i == 5) {
			if (buf[off + fsz - 1] != '\n')
				return (0);
			poff = off;
			plen = fsz - 1;
		}
		off += KEYS_CPIO_ALIGN(fsz);
	}
	/* The names count only once the whole archive, trailer and all, is. */
	for (k = 0; k < hlen; k++)
		cfg_host[k] = buf[hoff + k];
	cfg_host[hlen] = 0;
	for (k = 0; k < plen; k++)
		cfg_part[k] = buf[poff + k];
	cfg_part[plen] = 0;
	return (off);
}

/* The keymap's first line, from its archive, for the verdict. */
static CHAR16	km_line[64];

/*
 * The keymap archive at the front of the len bytes at buf, when the stub
 * served one (keys_keymap_cpio): etc and etc/scrotwmos, root 0755
 * directories (ino 2, 3), KEYS_KEYMAP_FILE, root 0644, 1 to
 * KEYS_KEYMAP_MAX bytes (ino 4), the trailer.  Its first line (at most
 * 63 bytes) lands in km_line.  Returns the archive's length, 0 if the
 * front is not that archive.
 */
static UINTN
keymap_len(const UINT8 *buf, UINTN len)
{
	static const char *const	 names[4] = { KEYS_CONFIG_ETC_DIR,
					    KEYS_CONFIG_CONF_DIR,
					    KEYS_KEYMAP_FILE,
					    KEYS_CPIO_TRAILER };
	static const long		 modes[4] = { 040755, 040755,
					    0100644, 0 };
	UINTN				 off = 0, i, k, nsz, fsz, koff = 0;
	UINTN				 klen = 0;
	const UINT8			*h;

	for (i = 0; i < 4; i++) {
		if (len - off < KEYS_CPIO_HDR_LEN)
			return (0);
		h = buf + off;
		nsz = strlen(names[i]) + 1;
		if (!same(h, "070701", 6) ||
		    field(h, 6) != (i < 3 ? (long)(2 + i) : 0) ||
		    field(h, 14) != modes[i] || field(h, 94) != (long)nsz ||
		    (fsz = (UINTN)field(h, 54)) > len ||
		    (i != 2 && fsz != 0) ||
		    (i == 2 && (fsz == 0 || fsz > KEYS_KEYMAP_MAX)) ||
		    len - off < KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz) ||
		    !same(h + KEYS_CPIO_HDR_LEN, names[i], nsz))
			return (0);
		off += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz);
		if (len - off < KEYS_CPIO_ALIGN(fsz))
			return (0);
		if (i == 2) {
			koff = off;
			klen = fsz;
		}
		off += KEYS_CPIO_ALIGN(fsz);
	}
	for (k = 0; k < klen && k < 63 && buf[koff + k] != '\n'; k++)
		km_line[k] = buf[koff + k];
	km_line[k] = 0;
	return (off);
}

/*
 * The firmware archive at the front, when the stub served one: entries up
 * to the trailer, each newc, none with a name outside lib/ or kernel/.
 * fw_test is set when lib/firmware/swm-test.fw holds "swm-fw-ok\n" (the
 * blob mkkeys seals with MKKEYS_FIRMWARE).  Returns the archive's length;
 * 0 when the front is not a firmware archive (the config is).
 */
static int	fw_test;

/* An entry's name (nsz with its NUL) the firmware archive may hold. */
static int
fw_name(const UINT8 *n, UINTN nsz)
{
	static const char *const	 exact[] = { "lib", "lib/firmware",
					    "kernel", "kernel/x86",
					    "kernel/x86/microcode",
					    KEYS_FIRMWARE_UCODE_INTEL,
					    KEYS_FIRMWARE_UCODE_AMD };
	UINTN				 i;

	for (i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
		if (nsz == strlen(exact[i]) + 1 && same(n, exact[i], nsz))
			return (1);
	return (nsz > sizeof(KEYS_FIRMWARE_DIR) &&
	    same(n, KEYS_FIRMWARE_DIR, sizeof(KEYS_FIRMWARE_DIR) - 1));
}

static UINTN
fw_len(const UINT8 *buf, UINTN len)
{
	static const char	test[] = "lib/firmware/swm-test.fw";
	UINTN			off = 0, nsz, fsz;
	const UINT8		*h;

	if (len < KEYS_CPIO_HDR_LEN + 4 || (!same(buf + KEYS_CPIO_HDR_LEN,
	    "lib", 4) && !same(buf + KEYS_CPIO_HDR_LEN, "kernel", 7)))
		return (0);
	for (;;) {
		if (len - off < KEYS_CPIO_HDR_LEN)
			return (0);
		h = buf + off;
		if (!same(h, "070701", 6) || field(h, 94) < 1 ||
		    field(h, 54) < 0)
			return (0);
		nsz = (UINTN)field(h, 94);
		fsz = (UINTN)field(h, 54);
		if (len - off < KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz) ||
		    h[KEYS_CPIO_HDR_LEN + nsz - 1] != 0)
			return (0);
		off += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + nsz);
		if (len - off < KEYS_CPIO_ALIGN(fsz))
			return (0);
		if (nsz == sizeof(KEYS_CPIO_TRAILER) &&
		    same(h + KEYS_CPIO_HDR_LEN, KEYS_CPIO_TRAILER, nsz))
			return (off);
		if (!fw_name(h + KEYS_CPIO_HDR_LEN, nsz))
			return (0);
		if (nsz == sizeof(test) && same(h + KEYS_CPIO_HDR_LEN, test,
		    nsz) && fsz == 10 && same(buf + off, "swm-fw-ok\n", 10))
			fw_test = 1;
		off += KEYS_CPIO_ALIGN(fsz);
	}
}

/* The largest firmware archive this test takes. */
#define CHAIN_FW_MAX	65536

/* Did the handoff carry a home key (its flags word)?  -1: not read. */
static int	home_flag = -1;

/*
 * Take the initrd as the kernel does: the firmware archive when there is
 * one, the config archive, the keymap archive when there is one, then the
 * handoff archive, or none when the stub built no handoff.
 * Returns the verdict to print.
 */
static const CHAR16 *
take_handoff(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_GUID			 lf2_guid =
					    EFI_LOAD_FILE2_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_DEVICE_PATH_PROTOCOL	*dp;
	EFI_LOAD_FILE2_PROTOCOL		*lf2;
	EFI_HANDLE			 h;
	UINT8				*buf;
	UINTN				 size = 0, want, cfg = 0, fw = 0;
	UINTN				 km = 0;
	int				 ok, held = 0;

	dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	if (bs->LocateDevicePath(&lf2_guid, &dp, &h) != EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL no initrd path\r\n");
	if (bs->HandleProtocol(h, &lf2_guid, (VOID **)&lf2) != EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL no LoadFile2\r\n");
	if (lf2->LoadFile(lf2, dp, 0, &size, (VOID *)0) !=
	    EFI_BUFFER_TOO_SMALL || size == 0 ||
	    size > CHAIN_FW_MAX + KEYS_CONFIG_CPIO_MAX +
	    KEYS_KEYMAP_CPIO_MAX + KEYS_HANDOFF_CPIO_LEN)
		return (u"chainload_test: handoff FAIL size query\r\n");
	want = size;
	if (bs->AllocatePool(EfiLoaderData, size, (VOID **)&buf) !=
	    EFI_SUCCESS)
		return (u"chainload_test: handoff FAIL AllocatePool\r\n");
	ok = lf2->LoadFile(lf2, dp, 0, &size, buf) == EFI_SUCCESS &&
	    size == want;
	if (ok) {
		fw = fw_len(buf, size);
		cfg = fw + config_len(buf + fw, size - fw);
		if (cfg > fw)
			km = keymap_len(buf + cfg, size - cfg);
	}
	ok = ok && cfg > fw && (size == cfg + km ||
	    (size - cfg - km == KEYS_HANDOFF_CPIO_LEN &&
	    archive_ok(buf + cfg + km)));
	if (ok && size > cfg + km) {
		const UINT8	*pl = buf + cfg + km + KEYS_CPIO_ALIGN(
				    KEYS_CPIO_HDR_LEN + sizeof(KEYS_HANDOFF_FILE));

		held = stub_holds(st, image, pl);
		home_flag = (pl[KEYS_HANDOFF_OFF_FLAGS] & KEYS_HANDOFF_HOME) != 0;
	}
	explicit_bzero(buf, want);
	bs->FreePool(buf);
	if (!ok)
		return (u"chainload_test: handoff FAIL fill or shape\r\n");
	if (held < 0)
		return (u"chainload_test: handoff FAIL no stub image\r\n");
	if (held)
		return (u"chainload_test: handoff FAIL copy in stub image\r\n");
	/* A second taker gets nothing: the stub wiped its copy. */
	size = 0;
	if (lf2->LoadFile(lf2, dp, 0, &size, (VOID *)0) != EFI_NOT_FOUND)
		return (u"chainload_test: handoff FAIL served twice\r\n");
	if (fw_test)
		say(st, u"chainload_test: firmware initrd first, swm-test.fw "
		    u"in it\r\n");
	if (km == 0)
		km_line[0] = 0;
	else if (km_line[0] == 0)
		km_line[0] = u'-';
	if (want == cfg + km)
		return (u"chainload_test: config initrd OK, no handoff, "
		    u"served once\r\n");
	return (u"chainload_test: handoff initrd OK, served once, "
	    u"no copy in the stub image\r\n");
}

/*
 * PCR KEYS_TPM_PCR's SHA-256 value, what the stub measured before it
 * started this image, for the test to match.  No TPM: "none".
 */
static void
pcr_say(EFI_SYSTEM_TABLE *st)
{
	static const char	hex[] = "0123456789abcdef";
	UINT8			 v[32];
	CHAR16			 out[65];
	UINTN			 i;

	say(st, u"chainload_test: pcr ");
	if (tpm_pcr_read(st->BootServices, KEYS_TPM_PCR, v) != 0) {
		say(st, u"none\r\n");
		return;
	}
	for (i = 0; i < sizeof(v); i++) {
		out[2 * i] = (CHAR16)hex[v[i] >> 4];
		out[2 * i + 1] = (CHAR16)hex[v[i] & 0xf];
	}
	out[64] = 0;
	say(st, out);
	say(st, u"\r\n");
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	/* The retired handoff variable: SwmHandoff, vendor 53574d42-... */
	EFI_GUID	var_guid = { 0x53574d42, 0x484f, 0x4646,
			    { 0x9a, 0x5c, 0x00, 0x00, 0x00, 0x00, 0x00,
			    0x01 } };
	UINTN		size = 0;

	say(st, take_handoff(image, st));
	if (cfg_host[0] != 0) {
		say(st, u"chainload_test: config hostname ");
		say(st, cfg_host);
		say(st, u"\r\n");
		say(st, u"chainload_test: config boot partition ");
		say(st, cfg_part[0] != 0 ? cfg_part : u"none");
		say(st, u"\r\n");
	}
	if (km_line[0] != 0) {
		say(st, u"chainload_test: keymap after the config: ");
		say(st, km_line);
		say(st, u"\r\n");
	}
	if (home_flag == 1)
		say(st, u"chainload_test: handoff home key: yes\r\n");
	else if (home_flag == 0)
		say(st, u"chainload_test: handoff home key: no\r\n");
	if (st->RuntimeServices->GetVariable((CHAR16 *)u"SwmHandoff",
	    &var_guid, (UINT32 *)0, &size, (VOID *)0) == EFI_NOT_FOUND)
		say(st, u"chainload_test: no handoff EFI variable\r\n");
	else
		say(st, u"chainload_test: handoff EFI variable FOUND\r\n");
	pcr_say(st);
	say(st, u"chainload_test: payload OK\r\n");
	return (EFI_SUCCESS);
}
