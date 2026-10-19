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
 * (installer/firmware.c): the names the device table's drivers want for
 * the devices under a sysfs, each once, and only the ones
 * keys_firmware_rec takes; the package each comes from; this
 * CPU's early microcode from /proc/cpuinfo's text.
 */

#include "installer/firmware.h"
#include "lib/libkeys/keys.h"

#include <err.h>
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

/*
 * The table the tests pick by, firmware.c's firmware_map: r8169 claims one
 * NIC, i915 any Intel display controller, cfg80211 no device (every
 * machine's), tg3 a NIC this machine does not have.  A bad name (a path
 * out) is said and left.
 */
static const struct fwmap_ent	t_alias[] = {
	{ "r8169", "pci:v000010ECd00008168sv*sd*bc*sc*i*" },
	{ "i915", "pci:v00008086d*sv*sd*bc03sc*i*" },
	{ "tg3", "pci:v000014E4d00001677sv*sd*bc*sc*i*" },
	{ NULL, NULL }
};
static const struct fwmap_ent	t_fw[] = {
	{ "cfg80211", "regulatory.db" },
	{ "cfg80211", "regulatory.db.p7s" },
	{ "i915", "i915/adlp_dmc.bin" },
	{ "i915", "../../init" },
	{ "r8169", "rtl_nic/rtl8168h-2.fw" },
	{ "r8169", "rtl_nic/rtl8168h-2.fw" },
	{ "tg3", "tigon/tg3.bin" },
	{ NULL, NULL }
};
const struct fwmap	firmware_map = { "test", t_alias, t_fw };

/* A device under sys: bus/<bus>/devices/<dev>/modalias holding alias. */
static void
mkdev(const char *sys, const char *bus, const char *dev, const char *alias)
{
	char	path[512];
	FILE	*f;

	(void)snprintf(path, sizeof(path), "mkdir -p %s/bus/%s/devices/%s",
	    sys, bus, dev);
	if (system(path) != 0)
		errx(1, "%s", path);
	if (alias == NULL)
		return;
	(void)snprintf(path, sizeof(path), "%s/bus/%s/devices/%s/modalias",
	    sys, bus, dev);
	if ((f = fopen(path, "w")) == NULL || fprintf(f, "%s\n", alias) < 0 ||
	    fclose(f) != 0)
		err(1, "%s", path);
}

static void
test_names(void)
{
	char	 sys[] = "/tmp/test-fw-sys.XXXXXX", cmd[128], *names[8];
	int	 n, i;

	if (mkdtemp(sys) == NULL)
		err(1, "mkdtemp");
	n = firmware_names(&firmware_map, sys, names, 8);
	check(n == 2 && strcmp(names[0], "regulatory.db") == 0 &&
	    strcmp(names[1], "regulatory.db.p7s") == 0,
	    "names: no devices, only the drivers that claim none");
	for (i = 0; i < n; i++)
		free(names[i]);
	mkdev(sys, "pci", "0000:02:00.0",
	    "pci:v000010ECd00008168sv00001043sd0000208Fbc02sc00i00");
	mkdev(sys, "pci", "0000:00:02.0",
	    "pci:v00008086d000046A6sv00001043sd00001A13bc03sc00i00");
	mkdev(sys, "usb", "1-1", "usb:v0BDAp8153d3100dc00dsc00dp00ic02");
	mkdev(sys, "pci", "0000:00:1f.0", NULL);	/* no modalias */
	n = firmware_names(&firmware_map, sys, names, 8);
	check(n == 4 && strcmp(names[0], "regulatory.db") == 0 &&
	    strcmp(names[1], "regulatory.db.p7s") == 0 &&
	    strcmp(names[2], "i915/adlp_dmc.bin") == 0 &&
	    strcmp(names[3], "rtl_nic/rtl8168h-2.fw") == 0,
	    "names: each present driver's, once; tg3's NIC absent; a path "
	    "out left");
	for (i = 0; i < n; i++)
		free(names[i]);
	/* tg3's NIC, held as the boot holds a GPU: still no tg3 firmware. */
	mkdev(sys, "pci", "0000:03:00.0",
	    "pci:v000014E4d00001677sv00001043sd00001A13bc02sc00i00");
	(void)snprintf(cmd, sizeof(cmd), "echo pci-stub > "
	    "%s/bus/pci/devices/0000:03:00.0/driver_override", sys);
	if (system(cmd) != 0)
		errx(1, "%s", cmd);
	n = firmware_names(&firmware_map, sys, names, 8);
	check(n == 4 && strcmp(names[3], "rtl_nic/rtl8168h-2.fw") == 0,
	    "names: a device the boot holds (pci-stub) wants none");
	for (i = 0; i < n; i++)
		free(names[i]);
	n = firmware_names(&firmware_map, sys, names, 3);
	check(n == 3, "names: at most max");
	for (i = 0; i < n; i++)
		free(names[i]);
	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", sys);
	if (system(cmd) != 0)
		errx(1, "%s", cmd);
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
