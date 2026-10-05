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
 * test_firmware -- the installer's pick of the machine's firmware
 * (installer/firmware.c): the names a kernel log asked for, each once, and
 * only the ones keys_firmware_rec takes; the package each comes from; this
 * CPU's early microcode from /proc/cpuinfo's text.
 */

#include "installer/firmware.h"
#include "lib/libkeys/keys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int	tests, failures;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		fprintf(stderr, "  PASS: %s\n", what);
	else {
		fprintf(stderr, "  FAIL: %s\n", what);
		failures++;
	}
}

static void
test_names(void)
{
	static const char	log[] =
	    "<4>[    0.60] faux_driver regulatory: Direct firmware load for "
	    "regulatory.db failed with error -2\n"
	    /* r8169 asks nowarn and says it itself: the loader is silent. */
	    "<4>[    2.43] r8169 0000:02:00.0: Unable to load firmware "
	    "rtl_nic/rtl8168h-2.fw (-2)\n"
	    "<4>[    2.44] r8169 0000:02:00.0: Unable to load firmware "
	    "rtl_nic/rtl8168h-2.fw (-2)\n"
	    "<4>[    2.50] x: Direct firmware load for ../../init failed "
	    "with error -2\n"
	    "<4>[    2.51] x: Direct firmware load for a b failed with "
	    "error -2\n"
	    "<4>[    2.60] i915 0000:00:02.0: Direct firmware load for "
	    "i915/rkl_dmc_ver2_03.bin failed with error -2\n"
	    "<4>[    2.70] x: Direct firmware load for torn\n";
	char			*names[8];
	int			 n, i;

	n = firmware_names(log, names, 8);
	check(n == 3 && strcmp(names[0], "regulatory.db") == 0 &&
	    strcmp(names[1], "rtl_nic/rtl8168h-2.fw") == 0 &&
	    strcmp(names[2], "i915/rkl_dmc_ver2_03.bin") == 0,
	    "names: each asked for once, in order, by the loader's line or "
	    "r8169's; a path out, a space and a torn line left out");
	for (i = 0; i < n; i++)
		free(names[i]);
	n = firmware_names(log, names, 1);
	check(n == 1 && strcmp(names[0], "regulatory.db") == 0,
	    "names: at most max");
	if (n == 1)
		free(names[0]);
	check(firmware_names("nothing asked\n", names, 8) == 0,
	    "names: a log with none, none");
	/* A device's own string the kernel prints is not a driver's ask. */
	n = firmware_names("<6>[    3.01] usb 1-1: Product: Direct firmware "
	    "load for evil.bin failed with error -2\n"
	    "<6>[    3.02] usb 1-1: Manufacturer: x: Direct firmware load for "
	    "evil2.bin failed\n"
	    "<4>[    3.10] Direct firmware load for bare.bin failed\n"
	    "<4>[    3.20] r8169 0000:02:00.0: Direct firmware load for "
	    "rtl_nic/rtl8168h-2.fw failed with error -2\n", names, 8);
	check(n == 1 && strcmp(names[0], "rtl_nic/rtl8168h-2.fw") == 0,
	    "names: only after \"<driver> <device>: \" -- a USB product "
	    "string, a third word, or none, not taken");
	for (i = 0; i < n; i++)
		free(names[i]);
	/* A line with no end of its own is passed, not the log's end. */
	n = firmware_names("<4>[    2.00] r8169 0000:02:00.0: Unable to load "
	    "firmware file torn.fw\n"
	    "<4>[    2.20] i915 0000:00:02.0: Direct firmware load for "
	    "i915/a.bin failed with error -2\n", names, 8);
	check(n == 1 && strcmp(names[0], "i915/a.bin") == 0,
	    "names: a torn line, no end on it, passed; the next taken");
	for (i = 0; i < n; i++)
		free(names[i]);
}

static void
test_pkg(void)
{
	check(strcmp(firmware_pkg("regulatory.db"), "wireless-regdb") == 0 &&
	    strcmp(firmware_pkg("i915/adlp_dmc.bin"),
	    "linux-firmware-intel") == 0 &&
	    strcmp(firmware_pkg("amdgpu/x.bin"), "linux-firmware-amd") == 0 &&
	    strcmp(firmware_pkg("nvidia/x"), "linux-firmware-nvidia") == 0 &&
	    strcmp(firmware_pkg("brcm/x"), "linux-firmware-broadcom") == 0 &&
	    strcmp(firmware_pkg("rtl_nic/rtl8168h-2.fw"),
	    "linux-firmware-network") == 0 &&
	    strcmp(firmware_pkg("ath10k/QCA9377/hw1.0/firmware-6.bin"),
	    "linux-firmware-network") == 0,
	    "pkg: each name's Void package, the network one by default");
}

static void
test_ucode(void)
{
	static const char	intel[] = "processor\t: 0\n"
	    "vendor_id\t: GenuineIntel\ncpu family\t: 6\nmodel\t\t: 167\n"
	    "model name\t: 11th Gen Intel(R) Core(TM) i5-11400\n"
	    "stepping\t: 1\n";
	static const char	amd[] = "vendor_id\t: AuthenticAMD\n"
	    "cpu family\t: 25\nmodel\t\t: 33\nstepping\t: 0\n";
	static const char	oldamd[] = "vendor_id\t: AuthenticAMD\n"
	    "cpu family\t: 16\nmodel\t\t: 4\nstepping\t: 2\n";
	static const char	other[] = "vendor_id\t: HygonGenuine\n"
	    "cpu family\t: 24\n";
	static const char	torn[] = "vendor_id\t: GenuineIntel\n"
	    "cpu family\t: 6\nmodel\t\t: 1x\nstepping\t: 1\n";
	const char		*pkg, *rec;
	char			 f[64];

	check(firmware_ucode(intel, &pkg, f, sizeof(f), &rec) == 0 &&
	    strcmp(pkg, "intel-ucode") == 0 &&
	    strcmp(f, "intel-ucode/06-a7-01") == 0 &&
	    strcmp(rec, KEYS_FIRMWARE_UCODE_INTEL) == 0,
	    "ucode: Intel family-model-stepping, its own file; not the model "
	    "name's line");
	check(firmware_ucode(amd, &pkg, f, sizeof(f), &rec) == 0 &&
	    strcmp(pkg, "linux-firmware-amd") == 0 &&
	    strcmp(f, "amd-ucode/microcode_amd_fam19h.bin") == 0 &&
	    strcmp(rec, KEYS_FIRMWARE_UCODE_AMD) == 0,
	    "ucode: AMD family 19h, its family's file");
	check(firmware_ucode(oldamd, &pkg, f, sizeof(f), &rec) == 0 &&
	    strcmp(f, "amd-ucode/microcode_amd.bin") == 0,
	    "ucode: AMD before family 15h, the common file");
	check(firmware_ucode(other, &pkg, f, sizeof(f), &rec) == -1 &&
	    firmware_ucode(torn, &pkg, f, sizeof(f), &rec) == -1 &&
	    firmware_ucode("", &pkg, f, sizeof(f), &rec) == -1,
	    "ucode: another vendor, a torn number, nothing: none");
}

int
main(void)
{
	test_names();
	test_pkg();
	test_ucode();
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
