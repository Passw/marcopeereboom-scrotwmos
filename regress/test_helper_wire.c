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
 * test_helper_wire — round-trip tests for privsep helper wire format, and
 * the compositor side of the SCREEN_VERIFY RPC against a forked fake
 * monitor on a socketpair.
 */

#define _XOPEN_SOURCE 700	/* nftw, a fake sysfs removed */
#define _DEFAULT_SOURCE	/* mkdtemp, symlink */

#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_async.h"
#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/net_rec.h"	/* net_fds_send */
#include "lib/libsession/session_uid.h"	/* SENSE_UID */
#include "lib/libsession/sysfs.h"	/* sys_usb_under */
#include "tally.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <linux/capability.h>	/* CAP_DAC_READ_SEARCH */
#include <linux/landlock.h>


static void	test_battery(void);	/* at the end */
static void	test_sensors(void);	/* at the end */
static void	test_sensor_status(void);	/* at the end */
static void	test_sense(void);	/* at the end */
static void	test_async(void);
static void	test_boot_log(void);	/* at the end */
static void	test_firmware(void);	/* at the end */
static void	test_fw_status(void);	/* at the end */
static void	test_crash_mark(void);	/* at the end */
static void	test_gpu_hold(void);	/* at the end */

#define ASSERT(cond, msg) do {						\
	if (!(cond)) {							\
		tally_fail("%s:%d: %s", __func__, __LINE__, msg);	\
		return;							\
	}								\
} while (0)

#define ASSERT_STR(a, b, msg) do {					\
	const char *_a = (a), *_b = (b);				\
	if (_a == NULL && _b == NULL) break;				\
	if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {		\
		tally_fail("%s:%d: %s (\"%s\" != \"%s\")", __func__,	\
		    __LINE__, msg, _a ? _a : "(null)", _b ? _b : "(null)"); \
		return;							\
	}								\
} while (0)

#define PASS(name)	tally_pass("%s", name)

/* --- bus mode, minimal config -------------------------------------------- */

static void
test_bus_mode_minimal(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "test";
	in.rootfs = "/var/rootfs/test";
	in.image = "/srv/enc/test.img";
	in.daemon_path = "/usr/bin/scrotwmd";
	in.reach = SESSION_REACH_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.magic == HELPER_MAGIC_REQ, "bad magic");
	ASSERT(hdr.version == HELPER_VERSION, "bad version");
	ASSERT(hdr.nstrings == 9, "expected 9 strings for bus mode");
	ASSERT(hdr.nargv == 0, "bus mode should have nargv=0");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "test", "name mismatch");
	ASSERT_STR(out.rootfs, "/var/rootfs/test", "rootfs mismatch");
	ASSERT_STR(out.image, "/srv/enc/test.img", "image mismatch");
	ASSERT_STR(out.daemon_path, "/usr/bin/scrotwmd", "daemon_path mismatch");
	ASSERT(out.reach == SESSION_REACH_NONE && out.net == SESSION_NET_NONE,
	    "reach none crosses, net none from it");
	ASSERT(out.gpu == 0, "gpu should be 0");
	ASSERT(out.nmounts == 0, "nmounts should be 0");
	ASSERT(out.nenvp == 0, "nenvp should be 0");
	ASSERT(out.argv == NULL, "argv should be NULL in bus mode");

	free(strtab);
	PASS("test_bus_mode_minimal");
}

/*
 * A VM crosses as its reach, never its path: a compositor that fills net with
 * switch puts nat on the wire's far end, the monitor's to place; and its
 * descriptors never cross.  The monitor makes the port itself, so a
 * compositor that fills net_fd or net_port puts nothing on the wire.  A reach
 * past the ladder is no net at all, which the validator refuses.
 */
static void
test_reach_vm(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "vm";
	in.daemon_path = "/usr/bin/swm-vmm";
	in.kind = SESSION_KIND_VM;
	in.net = SESSION_NET_SWITCH;
	in.reach = SESSION_REACH_LAN;
	in.net_fd = 13;
	in.net_port = 14;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT(out.kind == SESSION_KIND_VM && out.net == SESSION_NET_NAT &&
	    out.reach == SESSION_REACH_LAN,
	    "a vm crosses as its reach, lan, and asks nat, not the switch");
	ASSERT(out.net_fd == 0 && out.net_port == 0,
	    "no NIC descriptor crosses the wire");
	free(strtab);

	in.reach = SESSION_REACH_FULL + 1;
	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0 && out.net == -1,
	    "a reach past full is no net, which the validator refuses");
	free(strtab);
	PASS("test_reach_vm");
}

/* --- full config with mounts, envp, cgroups ------------------------------ */

static void
test_full_config(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "banking";
	in.rootfs = "/var/scrotwm/rootfs/banking";
	in.daemon_path = "/usr/bin/scrotwmd";
	in.gpu = 1;
	in.reach = SESSION_REACH_FULL;
	in.seccomp = SESSION_SECCOMP_BASIC;
	in.run_uid = 65001;
	in.run_gid = 65001;
	in.session_uid = 500123;
	in.share = 1;
	in.share_gid = 500500;
	in.share_dir = "/srv/scrotwmos/share";
	in.cg_mem_max = 2ULL * 1024 * 1024 * 1024;	/* 2 GiB */
	in.cg_mem_high = 1536ULL * 1024 * 1024;	/* 1.5 GiB */
	in.cg_swap_max = 512ULL * 1024 * 1024;
	in.cg_pids_max = 512;
	in.cg_cpu_weight = 100;
	in.cg_cpu_max = 150;
	in.kind = SESSION_KIND_VM;
	in.sclass = SESSION_CLASS_TEMPLATE;
	in.resume = 1;
	in.gpu_use = SESSION_GPU_COMPUTE;
	in.vm_ram = 3ULL << 30;
	in.vm_vcpus = 6;

	/* Mounts. */
	in.mounts[0].src = "/home/alice/code";
	in.mounts[0].dst = "/home/user/code";
	in.mounts[0].flags = SESSION_MOUNT_RW;
	in.mounts[1].src = "/home/alice/.ssh";
	in.mounts[1].dst = "/home/user/.ssh";
	in.mounts[1].flags = SESSION_MOUNT_RO;
	in.nmounts = 2;

	/* Environment. */
	in.envp[0] = "TERM=xterm-256color";
	in.envp[1] = "LANG=en_US.UTF-8";
	in.nenvp = 2;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nstrings == 9 + 4 + 2, "expected 15 strings");
	ASSERT(hdr.nmounts == 2, "nmounts");
	ASSERT(hdr.nenvp == 2, "nenvp");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "banking", "name");
	ASSERT_STR(out.rootfs, "/var/scrotwm/rootfs/banking", "rootfs");
	ASSERT(out.image == NULL, "image should be NULL when unset");
	ASSERT_STR(out.daemon_path, "/usr/bin/scrotwmd", "daemon_path");
	ASSERT(out.gpu == 1, "gpu");
	ASSERT(out.reach == SESSION_REACH_FULL && out.net == SESSION_NET_NAT,
	    "reach full crosses; the net asked is nat");
	ASSERT(out.seccomp == SESSION_SECCOMP_BASIC, "seccomp");
	ASSERT(out.run_uid == 65001, "run_uid");
	ASSERT(out.run_gid == 65001, "run_gid");
	ASSERT(out.session_uid == 500123, "session_uid");
	ASSERT(out.share == 1, "share");
	ASSERT(out.share_gid == 500500, "share_gid");
	ASSERT_STR(out.share_dir, "/srv/scrotwmos/share", "share_dir");
	ASSERT(out.cg_mem_max == 2ULL * 1024 * 1024 * 1024, "cg_mem_max");
	ASSERT(out.cg_mem_high == 1536ULL * 1024 * 1024, "cg_mem_high");
	ASSERT(out.cg_swap_max == 512ULL * 1024 * 1024, "cg_swap_max");
	ASSERT(out.cg_pids_max == 512, "cg_pids_max");
	ASSERT(out.cg_cpu_weight == 100, "cg_cpu_weight");
	ASSERT(out.cg_cpu_max == 150, "cg_cpu_max");
	ASSERT(out.kind == SESSION_KIND_VM, "kind");
	ASSERT(out.sclass == SESSION_CLASS_TEMPLATE, "sclass");
	ASSERT(out.resume == 1, "resume");
	ASSERT(out.gpu_use == SESSION_GPU_COMPUTE, "gpu_use");
	ASSERT(out.vm_ram == (3ULL << 30), "vm_ram");
	ASSERT(out.vm_vcpus == 6, "vm_vcpus");

	ASSERT(out.nmounts == 2, "nmounts");
	ASSERT_STR(out.mounts[0].src, "/home/alice/code", "mount[0].src");
	ASSERT_STR(out.mounts[0].dst, "/home/user/code", "mount[0].dst");
	ASSERT(out.mounts[0].flags == SESSION_MOUNT_RW, "mount[0].flags");
	ASSERT_STR(out.mounts[1].src, "/home/alice/.ssh", "mount[1].src");
	ASSERT_STR(out.mounts[1].dst, "/home/user/.ssh", "mount[1].dst");
	ASSERT(out.mounts[1].flags == SESSION_MOUNT_RO, "mount[1].flags");

	ASSERT(out.nenvp == 2, "nenvp");
	ASSERT_STR(out.envp[0], "TERM=xterm-256color", "envp[0]");
	ASSERT_STR(out.envp[1], "LANG=en_US.UTF-8", "envp[1]");

	ASSERT(out.argv == NULL, "argv should be NULL in bus mode");

	free(strtab);
	PASS("test_full_config");
}

/* --- custom mode with argv ----------------------------------------------- */

static void
test_custom_mode(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];
	const char		*argv[] = { "foot", "--title", "banking", NULL };

	memset(&in, 0, sizeof(in));
	in.name = "custom";
	in.rootfs = "/var/rootfs/custom";
	in.daemon_path = "/usr/bin/foot";
	in.net = SESSION_NET_HOST;	/* never crosses */
	in.reach = SESSION_REACH_NONE;
	in.argv = argv;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nargv == 3, "expected 3 argv entries");
	ASSERT(hdr.nstrings == 9 + 3, "expected 12 strings");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT(out.net == SESSION_NET_NONE,
	    "host never crosses: the net is the reach's, none");
	ASSERT(out.argv != NULL, "argv should be non-NULL in custom mode");
	ASSERT_STR(out.argv[0], "foot", "argv[0]");
	ASSERT_STR(out.argv[1], "--title", "argv[1]");
	ASSERT_STR(out.argv[2], "banking", "argv[2]");
	ASSERT(out.argv[3] == NULL, "argv should be NULL-terminated");

	free((void *)out.argv);	/* argv is now dynamically allocated */
	free(strtab);
	PASS("test_custom_mode");
}

/* --- empty strings ------------------------------------------------------- */

static void
test_empty_strings(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "";
	in.rootfs = "";
	in.daemon_path = "";
	in.reach = SESSION_REACH_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	/* Three named empty; image, home, a VM's three paths and share_dir
	 * unnamed: nine NULs. */
	ASSERT(hdr.str_total == 9, "9 empty strings = 9 NUL bytes");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "", "name");
	ASSERT_STR(out.rootfs, "", "rootfs");
	ASSERT_STR(out.daemon_path, "", "daemon_path");
	ASSERT(out.image == NULL && out.home == NULL,
	    "no image, no home: both come back NULL");
	/* Share off: the flag is 0 and the empty share_dir comes back NULL. */
	ASSERT(out.share == 0, "share off round-trips as 0");
	ASSERT(out.share_dir == NULL, "an empty share_dir comes back NULL");

	free(strtab);
	PASS("test_empty_strings");
}

/* --- NULL strings treated as empty --------------------------------------- */

static void
test_null_strings(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = NULL;
	in.rootfs = NULL;
	in.daemon_path = NULL;
	in.reach = SESSION_REACH_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "", "NULL serialized as empty");
	ASSERT_STR(out.rootfs, "", "NULL serialized as empty");
	ASSERT_STR(out.daemon_path, "", "NULL serialized as empty");
	ASSERT(out.home == NULL, "a NULL home comes back NULL");

	free(strtab);
	PASS("test_null_strings");
}

/*
 * The image path still crosses the wire (in the string table); the per-image
 * KEY does not -- the monitor derives it from its own held master, so there is
 * no data_key field to round-trip here.
 */
static void
test_image_path(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	size_t			 i, nuls;

	memset(&in, 0, sizeof(in));
	in.name = "vault";
	in.image = "/swmdata/images/vault";
	in.home = "/swmdata/images/vault.home";
	in.daemon_path = "/opt/scrotwmd/scrotwmd";
	in.kind = SESSION_KIND_CONTAINER;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	/*
	 * The count, independent of the code that makes it: one NUL ends
	 * every string in the table, so the NULs are the strings.
	 */
	for (i = nuls = 0; i < strtab_len; i++)
		if (strtab[i] == '\0')
			nuls++;
	ASSERT(nuls == hdr.nstrings && hdr.nstrings == 9,
	    "the table holds as many strings as the header says, 9");
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	/* Each back in its own field: order, not just presence. */
	ASSERT_STR(out.image, "/swmdata/images/vault", "image path roundtrip");
	ASSERT_STR(out.home, "/swmdata/images/vault.home", "home path roundtrip");
	ASSERT_STR(out.daemon_path, "/opt/scrotwmd/scrotwmd",
	    "the daemon after the home, in its own field");

	free(strtab);
	PASS("test_image_path");
}

/* --- max mounts ---------------------------------------------------------- */

static void
test_max_mounts(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];
	char			 srcbuf[SESSION_MOUNTS_MAX][32];
	char			 dstbuf[SESSION_MOUNTS_MAX][32];
	int			 i;

	memset(&in, 0, sizeof(in));
	in.name = "maxmounts";
	in.rootfs = "/rootfs";
	in.daemon_path = "/bin/sh";
	in.reach = SESSION_REACH_NONE;
	in.nmounts = SESSION_MOUNTS_MAX;

	for (i = 0; i < SESSION_MOUNTS_MAX; i++) {
		(void)snprintf(srcbuf[i], sizeof(srcbuf[i]), "/src/%d", i);
		(void)snprintf(dstbuf[i], sizeof(dstbuf[i]), "/dst/%d", i);
		in.mounts[i].src = srcbuf[i];
		in.mounts[i].dst = dstbuf[i];
		in.mounts[i].flags = (i % 2 == 0) ?
		    SESSION_MOUNT_RO : SESSION_MOUNT_RW;
	}

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nmounts == SESSION_MOUNTS_MAX, "nmounts");
	ASSERT(hdr.nstrings == 9 + 2 * SESSION_MOUNTS_MAX,
	    "string count");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT(out.nmounts == SESSION_MOUNTS_MAX, "nmounts roundtrip");
	for (i = 0; i < SESSION_MOUNTS_MAX; i++) {
		ASSERT_STR(out.mounts[i].src, srcbuf[i], "mount src");
		ASSERT_STR(out.mounts[i].dst, dstbuf[i], "mount dst");
		ASSERT(out.mounts[i].flags == in.mounts[i].flags,
		    "mount flags");
	}

	free(strtab);
	PASS("test_max_mounts");
}

/* --- bad magic rejected -------------------------------------------------- */

static void
test_bad_magic(void)
{
	struct session_config	cfg;
	struct helper_req	hdr;
	char			 errbuf[256];
	uint8_t			 dummy = 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = 0xDEADBEEF;

	ASSERT(helper_req_deserialize(&hdr, &dummy, 0,
	    &cfg, errbuf, sizeof(errbuf)) == -1,
	    "bad magic should fail");

	PASS("test_bad_magic");
}

/* --- a VM's files cross as paths; none is NULL --------------------------- */

static void
test_vm_files(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "vm";
	in.rootfs = "/";
	in.daemon_path = "/usr/bin/swm-vmm";
	in.kind = SESSION_KIND_VM;
	in.kernel_path = "/boot/vmlinuz";
	in.initrd_path = "/var/lib/swm/guest.cpio";
	in.disk_path = "/home/u/vm.img";
	in.kernel_fd = 7;		/* the launcher's; must not cross */
	in.kernel_hash[0] = 'a';

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nstrings == 9, "expected 9 strings");
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT_STR(out.kernel_path, "/boot/vmlinuz", "kernel_path mismatch");
	ASSERT_STR(out.initrd_path, "/var/lib/swm/guest.cpio",
	    "initrd_path mismatch");
	ASSERT_STR(out.disk_path, "/home/u/vm.img", "disk_path mismatch");
	ASSERT(out.kernel_fd == 0 && out.kernel_hash[0] == '\0',
	    "descriptors and digests are the launcher's, not the wire's");
	free(strtab);

	/* Named none: NULL on the far side, not an empty string. */
	in.kernel_path = NULL;
	in.initrd_path = NULL;
	in.disk_path = NULL;
	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize (no files) failed");
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT(out.kernel_path == NULL && out.initrd_path == NULL &&
	    out.disk_path == NULL, "absent paths must deserialize as NULL");
	free(strtab);

	PASS("test_vm_files");
}

/* --- bad version rejected ------------------------------------------------ */

static void
test_bad_version(void)
{
	struct session_config	cfg;
	struct helper_req	hdr;
	char			 errbuf[256];
	uint8_t			 dummy = 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = HELPER_MAGIC_REQ;
	hdr.version = 99;

	ASSERT(helper_req_deserialize(&hdr, &dummy, 0,
	    &cfg, errbuf, sizeof(errbuf)) == -1,
	    "bad version should fail");

	/*
	 * OLDER versions fail too, every one of them, and for the
	 * RIGHT reason: an otherwise-valid serialized request with
	 * only the version rewritten must die at the version gate — a
	 * zeroed header dies at nstrings first and proves nothing
	 * about the check being != instead of >.
	 */
	{
		struct session_config	 in;
		uint8_t			*strtab;
		size_t			 strtab_len;
		uint32_t		 v;

		memset(&in, 0, sizeof(in));
		in.name = "old";
		in.rootfs = "/r";
		in.daemon_path = "/d";
		ASSERT(helper_req_serialize(&in, &hdr, &strtab,
		    &strtab_len) == 0, "serialize for the old-version test");
		for (v = 1; v < HELPER_VERSION; v++) {
			hdr.version = v;
			ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
			    &cfg, errbuf, sizeof(errbuf)) == -1,
			    "an older version must be rejected, not grandfathered");
		}
		free(strtab);
	}

	PASS("test_bad_version");
}

/* --- truncated string table ---------------------------------------------- */

static void
test_truncated_strtab(void)
{
	struct session_config	in, cfg;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "test";
	in.rootfs = "/rootfs";
	in.daemon_path = "/bin/sh";
	in.reach = SESSION_REACH_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");

	/* Truncate string table — provide less data than declared. */
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len / 2,
	    &cfg, errbuf, sizeof(errbuf)) == -1,
	    "truncated strtab should fail");

	free(strtab);
	PASS("test_truncated_strtab");
}

/* --- nstrings mismatch --------------------------------------------------- */

static void
test_nstrings_mismatch(void)
{
	struct session_config	in, cfg;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];

	memset(&in, 0, sizeof(in));
	in.name = "test";
	in.rootfs = "/rootfs";
	in.daemon_path = "/bin/sh";
	in.reach = SESSION_REACH_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");

	/* Claim more strings than are present. */
	hdr.nstrings = 10;
	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &cfg, errbuf, sizeof(errbuf)) == -1,
	    "nstrings mismatch should fail");

	free(strtab);
	PASS("test_nstrings_mismatch");
}

/* --- nmounts over max ---------------------------------------------------- */

static void
test_nmounts_overflow(void)
{
	struct session_config	cfg;
	struct helper_req	hdr;
	char			 errbuf[256];
	uint8_t			 dummy = 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = HELPER_MAGIC_REQ;
	hdr.version = HELPER_VERSION;
	hdr.nmounts = SESSION_MOUNTS_MAX + 1;
	hdr.nstrings = 8 + 2 * (SESSION_MOUNTS_MAX + 1);
	hdr.str_total = 0;

	ASSERT(helper_req_deserialize(&hdr, &dummy, 0,
	    &cfg, errbuf, sizeof(errbuf)) == -1,
	    "nmounts overflow should fail");

	PASS("test_nmounts_overflow");
}

/* --- screen-verify RPC, compositor side ----------------------------------- */

/* What the fake monitor answers with. */
enum fake_reply { FAKE_MATCH, FAKE_DENY, FAKE_BADMAGIC, FAKE_ERRLEN };

/* Read exactly n bytes; 0, or -1 on EOF/error. */
static int
fake_readn(int fd, void *buf, size_t n)
{
	uint8_t	*p = buf;
	ssize_t	 r;

	while (n > 0) {
		if ((r = read(fd, p, n)) <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return (-1);
		}
		p += r;
		n -= (size_t)r;
	}
	return (0);
}

/*
 * The fake monitor (a forked child): read one request off fd, check it is
 * exactly a v-current SCREEN_VERIFY carrying want as a NUL-terminated,
 * zero-padded password, and answer as told.  Exit 0 only if the request
 * was right, so the parent checks the wire through the exit status.
 */
static void
fake_monitor(int fd, const char *want, enum fake_reply how)
{
	struct helper_cmd		cmd;
	struct helper_screen_verify	body;
	struct helper_resp		resp;
	size_t				i, n = strlen(want);
	int				ok = 1;

	if (fake_readn(fd, &cmd, sizeof(cmd)) != 0 ||
	    fake_readn(fd, &body, sizeof(body)) != 0)
		_exit(10);
	if (cmd.magic != HELPER_MAGIC_REQ || cmd.version != HELPER_VERSION ||
	    cmd.op != HELPER_OP_SCREEN_VERIFY || cmd.pad != 0)
		ok = 0;
	if (memcmp(body.pass, want, n) != 0 || body.pass[n] != '\0')
		ok = 0;
	for (i = n; i < sizeof(body.pass); i++)
		if (body.pass[i] != '\0')
			ok = 0;		/* no stale bytes on the wire */
	explicit_bzero(&body, sizeof(body));

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = how == FAKE_DENY ? 1 : 0;
	resp.pid = -1;
	if (how == FAKE_BADMAGIC)
		resp.magic = HELPER_MAGIC_REQ;
	if (how == FAKE_ERRLEN)
		resp.errlen = 5;
	if (write(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
		_exit(11);
	if (how == FAKE_ERRLEN)
		(void)write(fd, "oops!", 5);
	_exit(ok ? 0 : 12);
}

/*
 * Run privsep_screen_verify(pass) against a fake monitor answering how.
 * Returns its result; *wire_ok is 1 iff the monitor saw a correct request.
 */
static int
verify_against(const char *pass, enum fake_reply how, int *wire_ok)
{
	int	sv[2], rv, status;
	pid_t	pid;

	*wire_ok = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return (-2);
	if ((pid = fork()) < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-2);
	}
	if (pid == 0) {
		(void)close(sv[0]);
		fake_monitor(sv[1], pass, how);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_screen_verify(pass);
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return (-2);
	*wire_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
	return (rv);
}

static void
test_screen_verify_match(void)
{
	int	ok;

	ASSERT(verify_against("hunter2", FAKE_MATCH, &ok) == 0,
	    "a match verdict should return 0");
	ASSERT(ok, "the request on the wire was malformed");
	PASS("test_screen_verify_match");
}

static void
test_screen_verify_deny(void)
{
	int	ok;

	ASSERT(verify_against("hunter3", FAKE_DENY, &ok) == -1,
	    "a deny verdict should return -1");
	ASSERT(ok, "the request on the wire was malformed");
	PASS("test_screen_verify_deny");
}

static void
test_screen_verify_bad_magic(void)
{
	int	ok;

	ASSERT(verify_against("hunter2", FAKE_BADMAGIC, &ok) == -1,
	    "a bad response magic should return -1");
	PASS("test_screen_verify_bad_magic");
}

static void
test_screen_verify_errlen(void)
{
	int	ok;

	ASSERT(verify_against("hunter2", FAKE_ERRLEN, &ok) == -1,
	    "a response carrying error text should return -1");
	PASS("test_screen_verify_errlen");
}

static void
test_screen_verify_longest(void)
{
	char	pass[KEYS_SCREEN_PASS_MAX + 1];
	int	ok;

	memset(pass, 'x', KEYS_SCREEN_PASS_MAX);
	pass[KEYS_SCREEN_PASS_MAX] = '\0';
	ASSERT(verify_against(pass, FAKE_MATCH, &ok) == 0,
	    "a KEYS_SCREEN_PASS_MAX password should be sent");
	ASSERT(ok, "the longest password was not NUL-terminated on the wire");
	PASS("test_screen_verify_longest");
}

static void
test_screen_verify_overlong(void)
{
	char	pass[KEYS_SCREEN_PASS_MAX + 2], c;
	int	sv[2], rv;
	ssize_t	n;

	memset(pass, 'x', KEYS_SCREEN_PASS_MAX + 1);
	pass[KEYS_SCREEN_PASS_MAX + 1] = '\0';
	ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_screen_verify(pass);
	privsep_monitor_fd = -1;
	n = recv(sv[1], &c, 1, MSG_DONTWAIT);
	(void)close(sv[0]);
	(void)close(sv[1]);
	ASSERT(rv == -1, "an overlong password should return -1");
	ASSERT(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
	    "an overlong password must not write a byte");
	PASS("test_screen_verify_overlong");
}

static void
test_screen_verify_no_monitor(void)
{
	privsep_monitor_fd = -1;
	ASSERT(privsep_screen_verify("hunter2") == -1,
	    "no monitor should fail closed");
	PASS("test_screen_verify_no_monitor");
}

/* --- main ---------------------------------------------------------------- */


/* --- the F3 panel's log --------------------------------------------------- */

/* A record's text when userspace wrote it; the kernel's, and junk, NULL. */
static void
test_kmsg_user_text(void)
{
	char	user[] = "12,10,123456,-;init: monitor: x\n SUBSYSTEM=y\n";
	char	kern[] = "6,11,123457,-;usb 1-1: new device\n";
	char	junk[] = "garbage";
	char	nocomma[] = "12;text";
	char	neg[] = "-8,1,2,-;text";

	ASSERT_STR(kmsg_user_text(user), "init: monitor: x",
	    "a user record's text, cut at its dictionary");
	ASSERT(kmsg_user_text(kern) == NULL, "a kernel record is not shown");
	ASSERT(kmsg_user_text(junk) == NULL, "junk is not a record");
	ASSERT(kmsg_user_text(nocomma) == NULL, "a header needs its fields");
	ASSERT(kmsg_user_text(neg) == NULL, "a negative priority is junk");
	PASS("test_kmsg_user_text");
}

/*
 * LOG_TAIL against a fake monitor: the request is the command and a
 * helper_log_req (end, back, match NUL-terminated, a match too long cut),
 * and the reply's lines arrive; a hostile reply (n past the cap or past
 * total - back, a line with no NUL) is clamped and cut, never read past.
 */
static void
test_log_tail(void)
{
	static const char	*want[] = {
		"Monitor",
		"",
		"0123456789012345678901234567890123456789",
	};
	struct helper_log_tail	t, sent;
	struct helper_log_req	req;
	struct helper_resp	resp;
	struct helper_cmd	cmd;
	pid_t			pid;
	int			sv[2], i, status, rv;

	for (i = 0; i < 3; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_LOG_TAIL ||
			    fake_readn(sv[1], &req, sizeof(req)) != 0 ||
			    req.end != (uint64_t)i * 1000 ||
			    req.back != (uint32_t)i * 120 ||
			    req.boot != (uint32_t)i ||
			    req.match[HELPER_LOG_MATCH - 1] != '\0' ||
			    strncmp(req.match, want[i],
			    HELPER_LOG_MATCH - 1) != 0)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			if (i == 0) {
				sent.n = 2;
				sent.total = 2;
				(void)snprintf(sent.line[0], HELPER_LOG_LINE,
				    "init: monitor: one");
				(void)snprintf(sent.line[1], HELPER_LOG_LINE,
				    "init: session w: two");
			} else {
				sent.n = i == 1 ? 999 : 50;
				sent.total = i == 1 ? 5000 : 243;
				memset(sent.line, 'x', sizeof(sent.line));
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_log_tail((uint32_t)i, (uint64_t)i * 1000,
		    (uint32_t)i * 120, i == 1 ? NULL : want[i], &t);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		ASSERT(rv == 0, "a good reply is taken");
		if (i == 0) {
			ASSERT(t.n == 2 && t.total == 2, "two lines");
			ASSERT_STR(t.line[1], "init: session w: two",
			    "the lines, oldest first");
		} else if (i == 1) {
			ASSERT(t.n == HELPER_LOG_LINES && t.total == 5000,
			    "n clamped to the cap");
			ASSERT(strlen(t.line[0]) == HELPER_LOG_LINE - 1,
			    "a line with no NUL is cut, not read past");
		} else
			ASSERT(t.n == 3 && t.total == 243,
			    "n clamped to total - back");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_log_tail(0, 0, 0, "", &t) == -1 && t.n == 0,
	    "no monitor: -1 and nothing");
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_log_tail(HELPER_LOG_BOOTS, 0, 0, "", &t);
	privsep_monitor_fd = -1;
	ASSERT(rv == -1 && t.n == 0 &&
	    recv(sv[1], &cmd, sizeof(cmd), MSG_DONTWAIT) == -1 &&
	    errno == EAGAIN, "a boot past the kept: -1, nothing sent");
	(void)close(sv[0]);
	(void)close(sv[1]);
	PASS("test_log_tail");
}

/*
 * The monitor's LOG_TAIL page over a fake kernel log: 300 user records
 * "rec N" (every 7th "rec N Boom"), a kernel record between each.
 */
#define LOG_PAGE_RECS	300

static int	log_page_from, log_page_to = LOG_PAGE_RECS;

static void
log_page_each(void (*fn)(char *, size_t, void *), void *arg)
{
	char	rec[128];
	int	i;

	for (i = log_page_from; i < log_page_to; i++) {
		(void)snprintf(rec, sizeof(rec), "6,%d,0,-;kernel %d boom\n",
		    2 * i, i);
		fn(rec, strlen(rec), arg);
		(void)snprintf(rec, sizeof(rec), "14,%d,0,-;rec %d%s\n",
		    2 * i + 1, i, i % 7 == 0 ? " Boom" : "");
		fn(rec, strlen(rec), arg);
	}
}

/*
 * The page: total counts what holds match, a kernel record never; back 0
 * is the newest HELPER_LOG_LINES, oldest first; back moves it older; the
 * oldest page is short; back at or past total is empty; match is a
 * substring with ASCII case ignored.  end is the seq past the last record
 * counted; sent back, it holds the page as the log grows and as its start
 * is dropped.
 */
static void
test_log_tail_page(void)
{
	static struct helper_log_tail	t;
	struct helper_log_req		req;
	char				w[HELPER_LOG_LINE];

	memset(&req, 0, sizeof(req));
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == LOG_PAGE_RECS && t.n == HELPER_LOG_LINES,
	    "\"\" holds every user record, a full page");
	(void)snprintf(w, sizeof(w), "rec %d", LOG_PAGE_RECS -
	    HELPER_LOG_LINES);
	ASSERT_STR(t.line[0], w, "back 0: the page's oldest first");
	ASSERT_STR(t.line[HELPER_LOG_LINES - 1], "rec 299",
	    "back 0: the newest last");
	ASSERT(t.end == 2 * LOG_PAGE_RECS, "end: past the last record's seq");

	req.back = 100;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == HELPER_LOG_LINES, "back 100: a full page");
	ASSERT_STR(t.line[0], "rec 80", "back 100: its oldest");
	ASSERT_STR(t.line[HELPER_LOG_LINES - 1], "rec 199",
	    "back 100: ends 100 before the newest");

	req.back = 250;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == 50 && t.total == LOG_PAGE_RECS,
	    "back 250: the short oldest page");
	ASSERT_STR(t.line[0], "rec 0 Boom", "back 250: from the oldest");
	ASSERT_STR(t.line[49], "rec 49 Boom", "back 250: to its end");

	req.back = LOG_PAGE_RECS;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == 0 && t.total == LOG_PAGE_RECS, "back at total: n 0");
	req.back = UINT32_MAX;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == 0, "back past total: n 0");

	req.back = 0;
	(void)strlcpy(req.match, "bOOm", sizeof(req.match));
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == 43 && t.n == 43,
	    "match: case ignored, kernel records never");
	ASSERT_STR(t.line[0], "rec 0 Boom", "match: oldest first");
	ASSERT_STR(t.line[42], "rec 294 Boom", "match: the newest last");
	req.back = 40;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == 3 && t.total == 43, "match and back");
	ASSERT_STR(t.line[2], "rec 14 Boom", "match and back: its end");

	(void)strlcpy(req.match, "nothing", sizeof(req.match));
	req.back = 0;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.n == 0 && t.total == 0, "no record holds it");

	/*
	 * Held at end 400 (user records 0..199), back 100: the page ends at
	 * "rec 99".  The log grows by 100 and drops its first 50: the same
	 * page; total counts only what is left before end.
	 */
	req.match[0] = '\0';
	req.end = 400;
	req.back = 100;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == 200 && t.n == 100 && t.end == 400,
	    "end 400: two hundred before it, a page of a hundred");
	ASSERT_STR(t.line[99], "rec 99", "end 400, back 100: its last");
	log_page_from = 50;
	log_page_to = LOG_PAGE_RECS + 100;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == 150 && t.end == 400,
	    "grown and dropped: what is left before end");
	ASSERT(t.n == 50, "grown and dropped: the page loses its top only");
	ASSERT_STR(t.line[49], "rec 99", "grown and dropped: the same last");
	req.end = 0;
	req.back = 0;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == 350 && t.end == 2 * (LOG_PAGE_RECS + 100),
	    "end 0 follows the grown log");
	ASSERT_STR(t.line[HELPER_LOG_LINES - 1], "rec 399 Boom",
	    "end 0: the newest last");
	log_page_from = 0;
	log_page_to = LOG_PAGE_RECS;
	memset(&req, 0, sizeof(req));
	PASS("test_log_tail_page");
}

/*
 * A boot before (boot 1 on): its page from dir's boot-N.log, the records
 * the monitor saved -- a kernel record never, a dictionary's indented
 * lines no record -- with match and back as this boot's; this boot's
 * log is not read for it; a boot none saved is empty.
 */
static void
test_log_tail_saved(void)
{
	static struct helper_log_tail	t;
	struct helper_log_req		req;
	char				dir[] = "/tmp/test_log_saved.XXXXXX";
	char				p[PATH_MAX];
	FILE				*f;
	int				i;

	if (mkdtemp(dir) == NULL) {
		tally_fail("test_log_tail_saved: a temp dir");
		return;
	}
	(void)snprintf(p, sizeof(p), "%s/boot-1.log", dir);
	if ((f = fopen(p, "w")) != NULL) {
		for (i = 0; i < 200; i++)
			(void)fprintf(f, "6,%d,0,-;kernel %d\n"
			    " SUBSYSTEM=pci,7\n"
			    "14,%d,0,-;saved %d%s\n", 2 * i, i, 2 * i + 1, i,
			    i % 10 == 0 ? " Crashed" : "");
		(void)fclose(f);
	}

	memset(&req, 0, sizeof(req));
	req.boot = 1;
	monitor_log_tail(log_page_each, dir, &req, &t);
	ASSERT(t.total == 200 && t.n == HELPER_LOG_LINES && t.end == 400,
	    "boot 1: its saved records, a full page, its end");
	ASSERT_STR(t.line[HELPER_LOG_LINES - 1], "saved 199",
	    "boot 1: the newest last, this boot's log not read");
	req.back = 150;
	(void)strlcpy(req.match, "crashed", sizeof(req.match));
	monitor_log_tail(log_page_each, dir, &req, &t);
	ASSERT(t.total == 20 && t.n == 0, "boot 1: match, back past it");
	req.back = 15;
	monitor_log_tail(log_page_each, dir, &req, &t);
	ASSERT(t.total == 20 && t.n == 5 &&
	    strcmp(t.line[0], "saved 0 Crashed") == 0 &&
	    strcmp(t.line[4], "saved 40 Crashed") == 0,
	    "boot 1: match and back, oldest first");

	memset(&req, 0, sizeof(req));
	req.boot = 2;
	monitor_log_tail(log_page_each, dir, &req, &t);
	ASSERT(t.total == 0 && t.n == 0 && t.end == 0,
	    "boot 2, none saved: empty");
	req.boot = 1;
	monitor_log_tail(log_page_each, NULL, &req, &t);
	ASSERT(t.total == 0 && t.n == 0, "no dir: a boot before is empty");

	(void)unlink(p);
	(void)rmdir(dir);
	PASS("test_log_tail_saved");
}

/*
 * NET_STATUS against a fake monitor: the request is the bare command, and
 * a good reply arrives whole, the Wi-Fi card and its group's other member
 * too; a hostile one's names with no NUL are cut and its ndns capped; a
 * state of 0 or past its last, a Wi-Fi reason NONE or past its last or
 * with no card named, a pad not 0, an nnic past HELPER_NET_NICS, a
 * NIC's place 0, past bus 0, off -A's slots, twice or past nnic, is
 * refused, all zeroed; UNREAD
 * names no card.  Each trunk function, in order, and its place.
 */
static void
test_net_status(void)
{
	struct helper_net_status	s, sent;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	int				sv[2], i, status, rv;

	for (i = 0; i < 22; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_NET_STATUS)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.uplink = HELPER_NET_UPLINK_HELD;
			sent.trunk = HELPER_NET_TRUNK_READY;
			sent.dom0 = HELPER_NET_DOM0_BOUND;
			(void)snprintf(sent.up.name, HELPER_NET_NAME,
			    "0000:59:00.0");
			sent.up.vendor = 0x8086;
			sent.up.device = 0x15f3;
			sent.up.cls = 0x020000;
			(void)snprintf(sent.dom0_if, HELPER_NET_NAME, "eth0");
			sent.gen = 3;
			sent.ndns = 2;
			sent.on_switch = 2;
			(void)snprintf(sent.port_name[2], SESSION_NAME_MAX,
			    "work");
			(void)snprintf(sent.measure_addr, HELPER_NET_NAME,
			    "0000:00:14.3");
			sent.measure_vendor = 0x8086;
			sent.measure_device = 0x7af0;
			sent.measure_step = HELPER_NICM_STEP_FAILED;
			sent.measure_fail = HELPER_NICM_STEP_RESET;
			/* The NUC's: Wi-Fi in group 7 with its xHCI. */
			sent.wifi = HELPER_NET_UPLINK_GROUP;
			(void)snprintf(sent.wifi_card.name, HELPER_NET_NAME,
			    "0000:00:14.3");
			sent.wifi_card.vendor = 0x8086;
			sent.wifi_card.device = 0xa0f0;
			sent.wifi_card.cls = 0x028000;
			(void)snprintf(sent.wifi_card.with, HELPER_NET_NAME,
			    "0000:00:14.0");
			sent.wifi_card.with_cls = 0x0c0330;
			/* The trunk's NICs: two wired and the radio. */
			sent.nnic = 3;
			sent.nic[0] = sent.up;
			sent.nic[1] = sent.up;
			(void)snprintf(sent.nic[1].name, HELPER_NET_NAME,
			    "0000:5a:00.0");
			sent.nic[2] = sent.wifi_card;
			sent.nic_at[0] = 2 << 3;
			sent.nic_at[1] = 2 << 3 | 1;
			sent.nic_at[2] = 3 << 3;
			switch (i) {
			case 17:
				sent.nic_at[1] = 0;
				break;
			case 18:
				sent.nic_at[1] = 0x100;
				break;
			case 19:
				sent.nic_at[3] = 4 << 3;
				break;
			case 20:
				sent.nic_at[2] = sent.nic_at[0];
				break;
			case 21:
				/* Slot 1, the trunk's own, not -A's. */
				sent.nic_at[1] = 1 << 3;
				break;
			case 15:
				sent.nnic = HELPER_NET_NICS + 1;
				break;
			case 16:
				sent.pad2 = 1;
				break;
			case 10:
				sent.wifi = HELPER_NET_UPLINK_NONE;
				break;
			case 11:
				sent.wifi = HELPER_NET_UPLINK_MAX + 1;
				break;
			case 12:
				sent.pad = 1;
				break;
			case 13:
				memset(&sent.wifi_card, 0,
				    sizeof(sent.wifi_card));
				break;
			case 14:
				/* No scan: unknown, no card named; taken. */
				sent.wifi = HELPER_NET_UPLINK_UNREAD;
				memset(&sent.wifi_card, 0,
				    sizeof(sent.wifi_card));
				break;
			case 1:
				memset(sent.up.name, 'x', HELPER_NET_NAME);
				memset(sent.up.with, 'v', HELPER_NET_NAME);
				memset(sent.wifi_card.name, 'u',
				    HELPER_NET_NAME);
				memset(sent.wifi_card.with, 't',
				    HELPER_NET_NAME);
				memset(sent.dom0_if, 'y', HELPER_NET_NAME);
				memset(sent.measure_addr, 'z', HELPER_NET_NAME);
				memset(sent.port_name[HELPER_NET_PORTS - 1], 'w',
				    SESSION_NAME_MAX);
				memset(sent.nic[HELPER_NET_NICS - 1].name, 's',
				    HELPER_NET_NAME);
				sent.ndns = 99;
				break;
			case 6:
				sent.measure_step = HELPER_NICM_STEP_MAX + 1;
				break;
			case 7:
				sent.measure_fail = HELPER_NICM_STEP_MAX + 1;
				break;
			case 8:
				sent.measure_step = HELPER_NICM_STEP_OK;
				break;
			case 9:
				sent.measure_ends = 1;
				break;
			case 2:
				sent.uplink = 0;
				break;
			case 5:
				sent.uplink = HELPER_NET_UPLINK_MAX + 1;
				break;
			case 3:
				sent.trunk = HELPER_NET_TRUNK_MAX + 1;
				break;
			case 4:
				sent.dom0 = HELPER_NET_DOM0_BOUND + 1;
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_net_status(&s);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			ASSERT(rv == 0, "a good reply is taken");
			ASSERT(s.trunk == HELPER_NET_TRUNK_READY && s.gen == 3 &&
			    s.on_switch == 2 && s.ndns == 2,
			    "the reply arrives whole");
			ASSERT_STR(s.up.name, "0000:59:00.0",
			    "the uplink's address");
			ASSERT(s.up.vendor == 0x8086 &&
			    s.up.device == 0x15f3 &&
			    s.up.cls == 0x020000, "its ids and class");
			ASSERT(strcmp(s.measure_addr, "0000:00:14.3") == 0 &&
			    s.measure_device == 0x7af0 &&
			    s.measure_step == HELPER_NICM_STEP_FAILED &&
			    s.measure_fail == HELPER_NICM_STEP_RESET,
			    "the measurement: its card, its step, its fail");
			ASSERT(strcmp(s.port_name[2], "work") == 0 &&
			    s.port_name[3][0] == '\0',
			    "each port's session, by tag - 1");
			ASSERT(s.wifi == HELPER_NET_UPLINK_GROUP &&
			    strcmp(s.wifi_card.name, "0000:00:14.3") == 0 &&
			    s.wifi_card.vendor == 0x8086 &&
			    s.wifi_card.device == 0xa0f0 &&
			    s.wifi_card.cls == 0x028000 &&
			    strcmp(s.wifi_card.with, "0000:00:14.0") == 0 &&
			    s.wifi_card.with_cls == 0x0c0330,
			    "the Wi-Fi card, why, its group's other member");
			ASSERT(s.nnic == 3 &&
			    strcmp(s.nic[0].name, "0000:59:00.0") == 0 &&
			    strcmp(s.nic[1].name, "0000:5a:00.0") == 0 &&
			    strcmp(s.nic[2].name, "0000:00:14.3") == 0 &&
			    s.nic[2].cls == 0x028000 &&
			    s.nic_at[0] == (2 << 3) && s.nic_at[1] == (2 << 3 | 1) &&
			    s.nic_at[2] == (3 << 3) && s.nic_at[3] == 0,
			    "each trunk function, in its order: 2 wired, a "
			    "radio, each its place in the net VM");
		} else if (i == 14) {
			ASSERT(rv == 0 && s.wifi == HELPER_NET_UPLINK_UNREAD &&
			    s.wifi_card.name[0] == '\0',
			    "Wi-Fi unread, no card named: taken");
		} else if (i == 1) {
			ASSERT(rv == 0, "a reply with long names is taken");
			ASSERT(strlen(s.up.name) == HELPER_NET_NAME - 1 &&
			    strlen(s.up.with) == HELPER_NET_NAME - 1 &&
			    strlen(s.wifi_card.name) == HELPER_NET_NAME - 1 &&
			    strlen(s.wifi_card.with) == HELPER_NET_NAME - 1 &&
			    strlen(s.dom0_if) == HELPER_NET_NAME - 1 &&
			    strlen(s.measure_addr) == HELPER_NET_NAME - 1 &&
			    strlen(s.port_name[HELPER_NET_PORTS - 1]) ==
			    SESSION_NAME_MAX - 1 &&
			    strlen(s.nic[HELPER_NET_NICS - 1].name) ==
			    HELPER_NET_NAME - 1,
			    "a name with no NUL is cut, not read past");
			ASSERT(s.ndns == HELPER_NET_DNS, "ndns capped");
		} else
			ASSERT(rv == -1 && s.uplink == 0 && s.trunk == 0 &&
			    s.dom0 == 0 && s.up.name[0] == '\0',
			    "a state of 0 or out of range, a step past its "
			    "last, a fail without FAILED, a pad, a Wi-Fi "
			    "reason NONE, past its last or with no card, "
			    "NICs past their bound, a place 0, past bus 0, "
			    "off -A's slots, twice or past nnic: refused, "
			    "zeroed");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_net_status(&s) == -1 && s.trunk == 0,
	    "no monitor: -1 and nothing");
	PASS("test_net_status");
}

/*
 * GPU_TOP's reply as the monitor sends it: its head, then the engines,
 * owners and processes there are, cut fewer; a count past its bound,
 * the head alone.
 */
static void
gpu_top_send(int fd, const struct helper_gpu_top *t, uint32_t cut)
{
	size_t		 n[4];
	const void	*b[4];
	int		 i;

	b[0] = t;
	n[0] = HELPER_GPU_TOP_HEAD;
	b[1] = t->eng;
	n[1] = t->neng * sizeof(t->eng[0]);
	b[2] = t->o;
	n[2] = t->n * sizeof(t->o[0]);
	b[3] = t->p;
	n[3] = (t->nc - cut) * sizeof(t->p[0]);
	if (t->neng > HELPER_GPU_ENGINES || t->n > HELPER_GPU_OWNERS ||
	    t->nc > HELPER_GPU_PROCS)
		n[1] = n[2] = n[3] = 0;
	for (i = 0; i < 4; i++)
		if (write_exact(fd, b[i], n[i], NULL) != 0)
			_exit(1);
}

/*
 * GPU_TOP against a fake monitor: the request is the command and its
 * what; the reply is as long as what it holds -- an empty one its head
 * alone, one of each, every bound full -- and is read to its end, no
 * byte left; each engine's wait and sema, the GPU's counters, each
 * process with its owner, pid and comm arrive; a hostile comm with no
 * NUL is cut; an neng, an n or an nc past its bound, a process short of
 * the count, or an owner or a process's owner no session name, is
 * refused, all zeroed.
 */
static void
test_gpu_top_wire(void)
{
	static struct helper_gpu_top	t, sent;
	struct helper_gpu_top_req	req;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	uint32_t			k;
	char				c;
	int				sv[2], i, status, rv, left;

	for (i = 0; i < 10; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_GPU_TOP ||
			    fake_readn(sv[1], &req, sizeof(req)) != 0 ||
			    req.what != HELPER_GPU_TOP_SAMPLE)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.ns = 7;
			sent.neng = 1;
			(void)snprintf(sent.eng[0].name, HELPER_GPU_ENGINE_NAME,
			    "vcs0");
			sent.eng[0].wait = 11;
			sent.eng[0].sema = 12;
			sent.eng[0].have = HELPER_GPU_WAIT | HELPER_GPU_SEMA;
			sent.have = HELPER_GPU_ACT | HELPER_GPU_RC6;
			sent.act = 13;
			sent.rc6 = 14;
			sent.dt = 15;
			sent.n = 1;
			(void)snprintf(sent.o[0].name, SESSION_NAME_MAX, "work");
			sent.nc = 2;
			(void)snprintf(sent.p[0].owner, SESSION_NAME_MAX, "work");
			(void)snprintf(sent.p[0].comm, HELPER_GPU_COMM, "mpv");
			sent.p[0].pid = 20;
			sent.p[0].cls = 0x4;
			sent.p[0].busy[2] = 16;
			sent.p[1].pid = 10;	/* dom0's */
			switch (i) {
			case 1:
				memset(sent.p[1].comm, 'x', HELPER_GPU_COMM);
				break;
			case 2:
				sent.neng = HELPER_GPU_ENGINES + 1;
				break;
			case 3:
				sent.n = HELPER_GPU_OWNERS + 1;
				break;
			case 4:
				sent.nc = HELPER_GPU_PROCS + 1;
				break;
			case 5:
				(void)snprintf(sent.o[0].name,
				    SESSION_NAME_MAX, "../x");
				break;
			case 6:
				(void)snprintf(sent.p[0].owner,
				    SESSION_NAME_MAX, "a b");
				break;
			case 7:		/* empty: the head alone */
				sent.neng = sent.n = sent.nc = 0;
				break;
			case 8:		/* every bound full */
				sent.neng = HELPER_GPU_ENGINES;
				sent.n = HELPER_GPU_OWNERS;
				sent.nc = HELPER_GPU_PROCS;
				for (k = 0; k < HELPER_GPU_PROCS; k++)
					sent.p[k].pid = k + 1;
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp))
				_exit(1);
			/* 9: one process short of the count, then gone. */
			gpu_top_send(sv[1], &sent, i == 9);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_gpu_top(&t, HELPER_GPU_TOP_SAMPLE);
		privsep_monitor_fd = -1;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		/* What the reply left unread: 0 bytes, read to its end. */
		left = (int)read(sv[0], &c, 1);
		(void)close(sv[0]);
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			ASSERT(rv == 0 && left == 0, "a good reply is taken, "
			    "to its end");
			ASSERT(t.ns == 7 && t.neng == 1 && t.eng[0].wait == 11 &&
			    t.eng[0].sema == 12 && t.eng[0].have ==
			    (HELPER_GPU_WAIT | HELPER_GPU_SEMA) &&
			    t.have == (HELPER_GPU_ACT | HELPER_GPU_RC6) &&
			    t.act == 13 && t.rc6 == 14 && t.dt == 15 &&
			    t.n == 1 && t.nc == 2 && t.p[0].pid == 20 &&
			    t.p[0].cls == 0x4 && t.p[0].busy[2] == 16 &&
			    t.p[1].pid == 10 && t.p[1].owner[0] == '\0',
			    "the reply arrives whole: engines, the GPU, "
			    "owners, processes");
			ASSERT_STR(t.eng[0].name, "vcs0", "an engine's name");
			ASSERT_STR(t.p[0].comm, "mpv", "a process's comm");
			ASSERT_STR(t.p[0].owner, "work", "a process's owner");
		} else if (i == 1) {
			ASSERT(rv == 0, "a reply with a long comm is taken");
			ASSERT(strlen(t.p[1].comm) == HELPER_GPU_COMM - 1,
			    "a comm with no NUL is cut, not read past");
		} else if (i == 7) {
			ASSERT(rv == 0 && left == 0 && t.ns == 7 &&
			    t.neng == 0 && t.n == 0 && t.nc == 0,
			    "an empty reply: its head alone");
		} else if (i == 8) {
			ASSERT(rv == 0 && left == 0 &&
			    t.neng == HELPER_GPU_ENGINES &&
			    t.n == HELPER_GPU_OWNERS &&
			    t.nc == HELPER_GPU_PROCS &&
			    t.p[HELPER_GPU_PROCS - 1].pid == HELPER_GPU_PROCS,
			    "every bound full: each read, to its end");
		} else
			ASSERT(rv == -1 && t.neng == 0 && t.n == 0 &&
			    t.nc == 0 && t.p[0].pid == 0,
			    "a count past its bound, one short, an owner no "
			    "session name: refused, zeroed");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_gpu_top(&t, HELPER_GPU_TOP_SAMPLE) == -1 && t.nc == 0,
	    "no monitor: -1 and nothing");
	PASS("test_gpu_top_wire");
}

/*
 * DISK_STATUS against a fake monitor: the request is the bare command,
 * and a good reply arrives whole, each session's place with it; a
 * hostile one's names and hours with no NUL are cut; an n or an nimg
 * past its bound, a kind of 0 or past its last, the counts apart, or a
 * place's state past its last, is refused, all zeroed.
 */
static void
test_disk_status(void)
{
	static struct helper_disk_status	s, sent;
	struct helper_resp			resp;
	struct helper_cmd			cmd;
	pid_t					pid;
	int					sv[2], i, status, rv;

	for (i = 0; i < 16; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_DISK_STATUS)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.n = 2;
			sent.nimg = 3;
			(void)snprintf(sent.s[0].name, SESSION_NAME_MAX, "ab");
			sent.s[0].kind = HELPER_DISK_CONTAINER;
			sent.s[0].nimg = 2;
			sent.s[0].img[0].dev = 0xfd00;
			sent.s[0].img[0].bytes = 5ULL << 30;
			sent.s[0].img[1].dev = 0xfd01;
			sent.s[0].img[1].bytes = HELPER_DISK_UNREAD;
			(void)snprintf(sent.s[1].name, SESSION_NAME_MAX, "vm1");
			sent.s[1].kind = HELPER_DISK_VM;
			sent.s[1].nimg = 1;
			sent.s[1].stopped = 1;	/* its disk mapped nowhere */
			sent.phrase = 1792900800;
			sent.share = 1;
			sent.share_place.state = HELPER_PLACE_ABSENT;
			memset(sent.share_place.last, '8',
			    sizeof(sent.share_place.last));
			sent.s[0].place.state = HELPER_PLACE_ABSENT;
			memset(sent.s[0].place.last, '9',
			    sizeof(sent.s[0].place.last));
			memset(sent.s[0].place.addr, 'a',
			    sizeof(sent.s[0].place.addr));
			memset(sent.s[0].place.dev, 'd',
			    sizeof(sent.s[0].place.dev));
			switch (i) {
			case 1:
				memset(sent.s[1].name, 'x', SESSION_NAME_MAX);
				break;
			case 2:
				sent.n = HELPER_DISK_SESSIONS + 1;
				break;
			case 3:
				sent.s[1].kind = 0;
				break;
			case 4:
				sent.s[0].kind = HELPER_DISK_CONTAINER + 1;
				break;
			case 5:
				sent.s[1].nimg = HELPER_DISK_IMAGES + 1;
				sent.nimg = 2 + HELPER_DISK_IMAGES + 1;
				break;
			case 6:
				sent.nimg = 4;
				break;
			case 7:
				sent.s[1].place.state = HELPER_PLACE_ABSENT + 1;
				break;
			case 8:
				sent.s[1].stopped = 2;
				break;
			case 9:
				sent.s[1].img[0].dev = 0xfd02;
				break;
			case 10:
				sent.s[0].pad = 1;
				break;
			case 11:
				sent.phrase = -1;
				break;
			case 12:
				sent.share = 2;
				break;
			case 13:
				sent.share = 0;	/* a place of no share */
				break;
			case 14:
				sent.pad = 1;
				break;
			case 15:
				sent.share_place.state = HELPER_PLACE_ABSENT +
				    1;
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_disk_status(&s);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			ASSERT(rv == 0, "a good reply is taken");
			ASSERT(s.n == 2 && s.nimg == 3 && s.s[0].nimg == 2 &&
			    s.s[0].img[1].dev == 0xfd01 &&
			    s.s[0].img[0].bytes == 5ULL << 30 &&
			    s.s[0].img[1].bytes == HELPER_DISK_UNREAD &&
			    s.s[1].kind == HELPER_DISK_VM &&
			    s.s[0].stopped == 0 && s.s[1].stopped == 1 &&
			    s.phrase == 1792900800 && s.share == 1 &&
			    s.share_place.state == HELPER_PLACE_ABSENT &&
			    strlen(s.share_place.last) ==
			    sizeof(s.share_place.last) - 1 &&
			    s.s[0].place.state == HELPER_PLACE_ABSENT &&
			    strlen(s.s[0].place.last) ==
			    sizeof(s.s[0].place.last) - 1 &&
			    strlen(s.s[0].place.addr) ==
			    sizeof(s.s[0].place.addr) - 1 &&
			    strlen(s.s[0].place.dev) ==
			    sizeof(s.s[0].place.dev) - 1 &&
			    s.s[1].place.state == HELPER_PLACE_NONE,
			    "the reply arrives whole, each session's place, "
			    "its hour cut");
			ASSERT_STR(s.s[1].name, "vm1", "a session's name");
		} else if (i == 1) {
			ASSERT(rv == 0, "a reply with a long name is taken");
			ASSERT(strlen(s.s[1].name) == SESSION_NAME_MAX - 1,
			    "a name with no NUL is cut, not read past");
		} else
			ASSERT(rv == -1 && s.n == 0 && s.nimg == 0 &&
			    s.s[0].kind == 0 && s.s[0].name[0] == '\0',
			    "an n or nimg past its bound, a kind of 0 or out "
			    "of range, the counts apart: refused, zeroed");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_disk_status(&s) == -1 && s.n == 0,
	    "no monitor: -1 and nothing");
	PASS("test_disk_status");
}

/* A request's session field: name, then zeros to its end. */
static int
tm_named(const char f[SESSION_NAME_MAX], const char *name)
{
	size_t	i, n = strlen(name);

	if (memcmp(f, name, n) != 0)
		return (0);
	for (i = n; i < SESSION_NAME_MAX; i++)
		if (f[i] != '\0')
			return (0);
	return (1);
}

/*
 * TM_STATUS against a fake monitor: the command and the session asked
 * for, its zeros zero; a good reply whole; a count of readings or points
 * past its bound, a source or a place state out of range: refused,
 * zeroed.  TM_SET: the body sent as given, its session and zeros; done,
 * or refused with the monitor's reason.  A session's name past the
 * field: refused, nothing sent.
 */
static void
test_tm(void)
{
	static struct helper_tm_status	s, sent;
	struct helper_tm_set		b;
	struct helper_tm_ask		ask;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	char				err[HELPER_ERR_MAX + 1];
	char				lng[SESSION_NAME_MAX + 1];
	static const char		why[] = "busy: a point or a copy is "
					    "running; try again in a minute";
	pid_t				pid;
	int				sv[2], i, status, rv;

	for (i = 0; i < 14; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_TM_STATUS ||
			    fake_readn(sv[1], &ask, sizeof(ask)) != 0 ||
			    !tm_named(ask.session, "marco"))
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.home = sent.on = 1;
			sent.src = HELPER_TM_SRC_F11;
			sent.store_size = 100ULL << 30;
			sent.nfree = 2;
			sent.frees[1] = 7;
			sent.npoints = 3;
			sent.hours[2] = 1792900800;
			sent.place.state = HELPER_PLACE_ABSENT;
			memset(sent.place.last, '9', sizeof(sent.place.last));
			memset(sent.place.addr, 'a', sizeof(sent.place.addr));
			memset(sent.place.dev, 'd', sizeof(sent.place.dev));
			sent.ndisks = 1;
			memset(sent.disks[0].name, 'd', sizeof(sent.disks[0].name));
			sent.anchor_bytes = 5ULL << 30;
			sent.mounted[2] = 1;
			sent.bytes[2] = 7ULL << 30;
			sent.now = HELPER_TM_MAKE_DONE;
			sent.now_mode = HELPER_TM_CONSOLIDATE;
			sent.now_count = 12;
			sent.now_time = 1792900800;
			sent.open = HELPER_TM_OPEN_DONE;
			memset(sent.open_why, 'w', sizeof(sent.open_why));
			sent.look = HELPER_TM_OPEN_DONE;
			sent.look_done = sent.look_of = 40;
			sent.nversions = 2;
			sent.versions[0].kind = HELPER_TM_KIND_FILE;
			sent.versions[0].what = HELPER_TM_WHAT_CHANGED;
			sent.versions[1].what = HELPER_TM_WHAT_OLDEST;
			memset(sent.look_why, 'l', sizeof(sent.look_why));
			switch (i) {
			case 1:
				sent.nfree = HELPER_TM_FREES + 1;
				break;
			case 2:
				sent.npoints = HELPER_TM_POINTS + 1;
				break;
			case 3:
				sent.src = HELPER_TM_SRC_F11 + 1;
				break;
			case 4:
				sent.place.state = HELPER_PLACE_ABSENT + 1;
				break;
			case 5:
				sent.ndisks = HELPER_TM_DISKS + 1;
				break;
			case 6:
				sent.make = HELPER_TM_MAKE_REFUSED + 1;
				break;
			case 7:
				sent.open = HELPER_TM_OPEN_REFUSED + 1;
				break;
			case 8:
				sent.nversions = HELPER_TM_POINTS + 1;
				break;
			case 9:
				sent.versions[1].what = HELPER_TM_WHAT_OLDEST + 1;
				break;
			case 10:
				sent.versions[0].kind = HELPER_TM_KIND_OTHER + 1;
				break;
			case 11:
				sent.look_done = sent.look_of + 1;
				break;
			case 12:
				sent.now = HELPER_TM_MAKE_REFUSED + 1;
				break;
			case 13:
				sent.now_mode = HELPER_TM_LOOK;
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_tm_status("marco", 0, &s);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the TM_STATUS request on the wire was malformed");
		if (i == 0)
			ASSERT(rv == 0 && s.on == 1 && s.frees[1] == 7 &&
			    s.npoints == 3 && s.hours[2] == 1792900800 &&
			    s.anchor_bytes == 5ULL << 30 &&
			    s.mounted[2] == 1 && s.bytes[2] == 7ULL << 30 &&
			    s.now == HELPER_TM_MAKE_DONE &&
			    s.now_mode == HELPER_TM_CONSOLIDATE &&
			    s.now_count == 12 && s.now_time == 1792900800 &&
			    s.open == HELPER_TM_OPEN_DONE &&
			    s.nversions == 2 && s.look_of == 40 &&
			    strlen(s.look_why) == sizeof(s.look_why) - 1 &&
			    strlen(s.open_why) == sizeof(s.open_why) - 1 &&
			    strlen(s.place.last) == sizeof(s.place.last) - 1 &&
			    strlen(s.place.addr) == sizeof(s.place.addr) - 1 &&
			    strlen(s.place.dev) == sizeof(s.place.dev) - 1 &&
			    strlen(s.disks[0].name) ==
			    sizeof(s.disks[0].name) - 1,
			    "TM_STATUS: the reply whole, the hour and name cut");
		else
			ASSERT(rv == -1 && s.on == 0 && s.npoints == 0,
			    "TM_STATUS: a count past its bound, a source or "
			    "a state out of range: refused, zeroed");
	}
	for (i = 0; i < 2; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.op != HELPER_OP_TM_SET ||
			    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
			    !tm_named(b.session, "marco") ||
			    b.mode != HELPER_TM_DELETE || b.count != 31 ||
			    b.share != 0 || b.dev != 0 || b.passlen != 6 ||
			    memcmp(b.pass, "hunter", 7) != 0)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			resp.status = i;
			resp.errlen = i ? (uint32_t)strlen(why) : 0;
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) || (i && write(sv[1], why,
			    strlen(why)) != (ssize_t)strlen(why)))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_tm_set("marco", 0, HELPER_TM_DELETE, 31, "hunter",
		    err, sizeof(err));
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the TM_SET request on the wire was malformed");
		if (i == 0)
			ASSERT(rv == 0, "TM_SET: done");
		else {
			ASSERT(rv == -1, "TM_SET: refused");
			ASSERT_STR(err, why, "TM_SET: the monitor's reason");
		}
	}
	/* PLACE: the disk, the password's length and bytes, zeros after. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		size_t	k;

		(void)close(sv[0]);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_TM_SET ||
		    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
		    !tm_named(b.session, "marco") ||
		    b.mode != HELPER_TM_PLACE || b.count != 0 ||
		    b.dev != 0x810 || b.passlen != 6 ||
		    memcmp(b.pass, "hunter", 6) != 0 || b.share != 0)
			_exit(1);
		for (k = 6; k < sizeof(b.pass); k++)
			if (b.pass[k] != '\0')
				_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_tm_place("marco", 0, 0x810, "hunter", err, sizeof(err));
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0 && rv == 0,
	    "TM_SET PLACE: the disk and the password, zeros after it");
	ASSERT(privsep_tm_place("marco", 0, 0x810, "", err, sizeof(err)) == -1,
	    "TM_SET PLACE: no password, not sent");
	/* Off and a delete: no password, not sent; on: none sent. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	ASSERT(privsep_tm_set("marco", 0, HELPER_TM_DELETE, 31, "", err,
	    sizeof(err)) == -1 && privsep_tm_set("marco", 0, HELPER_TM_OFF, 0,
	    NULL, err, sizeof(err)) == -1 && recv(sv[1], &cmd, sizeof(cmd),
	    MSG_DONTWAIT) <= 0, "TM_SET OFF, DELETE: no password, not sent");
	ASSERT_STR(err, "no password, or one too long",
	    "TM_SET OFF: the refusal said");
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	(void)close(sv[1]);
	/* OPEN and CLOSE: each its hour. */
	for (i = 0; i < 2; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.op != HELPER_OP_TM_SET ||
			    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
			    !tm_named(b.session, "marco") ||
			    b.mode != (i ? HELPER_TM_CLOSE : HELPER_TM_OPEN) ||
			    b.hour != 1792900800 || b.count != 0 ||
			    b.dev != 0 || b.passlen != 0 || b.share != 0)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_tm_point("marco", 0, i ? HELPER_TM_CLOSE :
		    HELPER_TM_OPEN, 1792900800, err, sizeof(err));
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0 && rv == 0,
		    "TM_SET OPEN and CLOSE: each its hour, zeros");
	}
	/* LOOK: its path, zeros after it. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		size_t	k;

		(void)close(sv[0]);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_TM_SET ||
		    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
		    !tm_named(b.session, "marco") || b.mode != HELPER_TM_LOOK ||
		    strcmp(b.path, "Documents/plan.txt") != 0 || b.hour != 0 ||
		    b.count != 0 || b.dev != 0 || b.passlen != 0 ||
		    b.share != 1)
			_exit(1);
		for (k = strlen(b.path); k < sizeof(b.path); k++)
			if (b.path[k] != '\0')
				_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_tm_look("marco", 1, "Documents/plan.txt", err,
	    sizeof(err));
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0 && rv == 0,
	    "TM_SET LOOK: its path, zeros after it; the share's flag");
	/* A session's name past the field: refused, nothing sent. */
	memset(lng, 'a', sizeof(lng) - 1);
	lng[sizeof(lng) - 1] = '\0';
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_tm_status(lng, 0, &s);
	ASSERT(rv == -1 && privsep_tm_set(lng, 0, HELPER_TM_ON, 0, NULL, err,
	    sizeof(err)) == -1 && privsep_tm_place(lng, 0, 0x810, "hunter", err,
	    sizeof(err)) == -1 && recv(sv[1], &cmd, sizeof(cmd),
	    MSG_DONTWAIT) <= 0, "TM_*: a session's name too long, not sent");
	ASSERT_STR(err, "the session's name is too long",
	    "TM_SET: the long name's refusal said");
	(void)close(sv[0]);
	(void)close(sv[1]);
	privsep_monitor_fd = -1;
	ASSERT(privsep_tm_status("marco", 0, &s) == -1 &&
	    privsep_tm_set("marco", 0,
	    HELPER_TM_ON, 0, NULL, err, sizeof(err)) == -1,
	    "no monitor: -1 and nothing");
	PASS("test_tm");
}

/*
 * TM_LIST against a fake monitor: the body (the session, off, the path,
 * zeros after each); a good page whole, its names cut; a page past its
 * bound, more rows than the count, a kind out of range: refused,
 * zeroed; a refusal, its words; being read, 1 and nothing.  A path past
 * the field: not sent.
 */
static void
test_tm_list(void)
{
	static struct helper_tm_rows	r, sent;
	static struct helper_tm_list	b;
	static char			lng[PATH_MAX + 1];
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	char				err[HELPER_ERR_MAX + 1];
	static const char		why[] = "that point is not mounted";
	pid_t				pid;
	size_t				k;
	int				sv[2], i, status, rv, z;

	for (i = 0; i < 6; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.op != HELPER_OP_TM_LIST ||
			    cmd.version != HELPER_VERSION ||
			    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
			    !tm_named(b.session, "marco") || b.off != 32 ||
			    b.share != 0 || b.hour != 1794988800 ||
			    strcmp(b.path, "Documents/old") != 0)
				_exit(1);
			for (k = strlen(b.path); k < sizeof(b.path); k++)
				if (b.path[k] != '\0')
					_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.count = 40;
			sent.n = 8;
			sent.row[0].kind = HELPER_TM_KIND_DIR;
			memset(sent.row[0].name, 'n', sizeof(sent.row[0].name));
			for (k = 1; k < 8; k++)
				sent.row[k].kind = HELPER_TM_KIND_FILE;
			sent.row[7].size = 4198;
			if (i == 1)
				sent.n = HELPER_TM_ROWS + 1;
			if (i == 2)
				sent.count = 7;
			if (i == 3)
				sent.row[2].kind = HELPER_TM_KIND_OTHER + 1;
			if (i == 4) {
				resp.status = 1;
				resp.errlen = (uint32_t)strlen(why);
			}
			if (i == 5) {
				sent.count = sent.n = 0;
				sent.reading = 1;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) || (i == 4 ? write(sv[1], why,
			    strlen(why)) != (ssize_t)strlen(why) :
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent)))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_tm_list("marco", 0, 1794988800, "Documents/old",
		    32, &r, err, sizeof(err));
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the TM_LIST request on the wire was malformed");
		if (i == 0)
			ASSERT(rv == 0 && r.count == 40 && r.n == 8 &&
			    r.row[7].size == 4198 && strlen(r.row[0].name) ==
			    sizeof(r.row[0].name) - 1, "TM_LIST: the page whole, "
			    "a name cut");
		else if (i < 4)
			ASSERT(rv == -1 && r.n == 0 && r.count == 0,
			    "TM_LIST: a page past its bound or its count, a kind "
			    "out of range: refused, zeroed");
		else if (i == 4) {
			ASSERT(rv == -1 && r.n == 0, "TM_LIST: refused");
			ASSERT_STR(err, why, "TM_LIST: the monitor's reason");
		} else
			ASSERT(rv == 1 && r.n == 0 && r.count == 0 &&
			    r.reading == 1, "TM_LIST: being read: 1, nothing");
	}
	memset(lng, 'a', sizeof(lng) - 1);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_tm_list("marco", 0, 1794988800, lng, 0, &r, err,
	    sizeof(err));
	z = recv(sv[1], &cmd, sizeof(cmd), MSG_DONTWAIT) <= 0;
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	(void)close(sv[1]);
	ASSERT(rv == -1 && z, "TM_LIST: a path past the field, not sent");
	PASS("test_tm_list");
}

/*
 * TM_SET's answers the helper refuses, each alone, against a fake
 * monitor: a bad magic; a reason longer than HELPER_ERR_MAX; a refusal
 * with no reason; a reason cut short; no answer.  Each is -1, said.  A
 * place's password past KEYS_SCREEN_PASS_MAX is refused here, nothing
 * sent.  The monitor's own checks (handle_tm_set) need a monitor: the
 * helper end is what this wire holds.
 */
static void
test_tm_set_refused(void)
{
	static const struct {
		uint32_t	 magic, status, errlen;
		const char	*body;	/* what follows the reply */
		const char	*why;
	} rows[] = {
		{ ~HELPER_MAGIC_RESP, 0, 0, "", "bad monitor answer" },
		{ HELPER_MAGIC_RESP, 1, HELPER_ERR_MAX + 1, "",
		    "bad monitor answer" },
		{ HELPER_MAGIC_RESP, 1, 0, "", "monitor refused" },
		{ HELPER_MAGIC_RESP, 1, 20, "busy", "monitor not answering" },
		{ 0, 0, 0, NULL, "monitor not answering" },
	};
	struct helper_resp	resp;
	struct helper_cmd	cmd;
	struct helper_tm_set	b;
	char			err[HELPER_ERR_MAX + 1];
	char			pass[KEYS_SCREEN_PASS_MAX + 2];
	pid_t			pid;
	size_t			i;
	ssize_t			n;
	int			sv[2], status, rv;

	for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.op != HELPER_OP_TM_SET ||
			    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
			    b.mode != HELPER_TM_OFF)
				_exit(1);
			if (rows[i].body == NULL)
				_exit(0);
			memset(&resp, 0, sizeof(resp));
			resp.magic = rows[i].magic;
			resp.pid = -1;
			resp.status = rows[i].status;
			resp.errlen = rows[i].errlen;
			/* No body where the helper stops at the reply. */
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) || (rows[i].body[0] != '\0' &&
			    write(sv[1], rows[i].body, strlen(rows[i].body)) !=
			    (ssize_t)strlen(rows[i].body)))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_tm_set("marco", 0, HELPER_TM_OFF, 0, "hunter", err,
		    sizeof(err));
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the TM_SET request on the wire was malformed");
		ASSERT(rv == -1, "TM_SET: a bad answer taken as done");
		ASSERT_STR(err, rows[i].why, "TM_SET: the refusal said");
	}

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	memset(pass, 'p', sizeof(pass) - 1);
	pass[sizeof(pass) - 1] = '\0';
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_tm_place("marco", 0, 0x810, pass, err, sizeof(err));
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	n = recv(sv[1], &cmd, sizeof(cmd), MSG_DONTWAIT);
	(void)close(sv[1]);
	ASSERT(rv == -1 && n <= 0, "TM_SET PLACE: a password past the "
	    "longest, sent");
	ASSERT_STR(err, "no password, or one too long",
	    "TM_SET PLACE: the long password's refusal said");
	PASS("test_tm_set_refused");
}

/*
 * SETTINGS against a fake monitor: SET sends the settings whole, GET
 * sends zeros; the record's after it comes back.  An answer the helper
 * refuses, each alone: a setting out of range, another mode, the zero
 * word set; and a refusal, its words.  Each -1, *s as it was.
 */
static void
test_settings(void)
{
	static const struct {
		uint32_t	 mode, reply_mode, status;
		uint32_t	 zero;
		uint8_t		 speed;		/* the answer's */
		const char	*why;		/* NULL: done */
	} rows[] = {
		{ HELPER_SETTINGS_SET, HELPER_SETTINGS_SET, 0, 0, 3, NULL },
		{ HELPER_SETTINGS_GET, HELPER_SETTINGS_GET, 0, 0, 4, NULL },
		{ HELPER_SETTINGS_GET, HELPER_SETTINGS_GET, 0, 0,
		    KEYS_SET_SPEED_MAX + 1, "bad monitor answer" },
		{ HELPER_SETTINGS_SET, HELPER_SETTINGS_GET, 0, 0, 3,
		    "bad monitor answer" },
		{ HELPER_SETTINGS_GET, HELPER_SETTINGS_GET, 0, 1, 3,
		    "bad monitor answer" },
		{ HELPER_SETTINGS_SET, HELPER_SETTINGS_SET, 1, 0, 0,
		    "the record does not open" },
	};
	struct helper_settings	b;
	struct helper_resp	resp;
	struct helper_cmd	cmd;
	struct keys_settings	s, sent;
	char			err[HELPER_ERR_MAX + 1];
	pid_t			pid;
	size_t			i;
	int			sv[2], status, rv;

	memset(&sent, 0, sizeof(sent));
	sent.speed = 3;
	sent.natural = KEYS_SET_ON;
	sent.delay = 250;
	sent.cursor = 32;
	for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.op != HELPER_OP_SETTINGS ||
			    fake_readn(sv[1], &b, sizeof(b)) != 0 ||
			    b.mode != rows[i].mode || b.zero != 0)
				_exit(1);
			memset(&s, 0, sizeof(s));
			if (memcmp(&b.s, b.mode == HELPER_SETTINGS_SET ?
			    &sent : &s, sizeof(s)) != 0)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			resp.status = rows[i].status;
			resp.errlen = rows[i].status ?
			    (uint32_t)strlen(rows[i].why) : 0;
			b.mode = rows[i].reply_mode;
			b.zero = rows[i].zero;
			b.s = sent;
			b.s.speed = rows[i].speed;
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) || (rows[i].status ?
			    write(sv[1], rows[i].why, resp.errlen) !=
			    (ssize_t)resp.errlen : write(sv[1], &b,
			    sizeof(b)) != (ssize_t)sizeof(b)))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		s = sent;
		rv = privsep_settings(rows[i].mode, &s, err, sizeof(err));
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the SETTINGS request on the wire was malformed");
		if (rows[i].why == NULL)
			ASSERT(rv == 0 && s.speed == rows[i].speed &&
			    s.cursor == 32, "SETTINGS: the record's back");
		else {
			ASSERT(rv == -1 && memcmp(&s, &sent, sizeof(s)) == 0,
			    "SETTINGS: a bad answer or a refusal, -1, "
			    "nothing taken");
			ASSERT_STR(err, rows[i].why, "SETTINGS: the reason");
		}
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_settings(HELPER_SETTINGS_GET, &s, err, sizeof(err)) ==
	    -1, "SETTINGS: no monitor, -1");
	PASS("test_settings");
}

/*
 * SLEEP against a fake monitor: the request is the bare command; a wake
 * is 0; a refusal is -1 with its words, read whole, so a second request
 * on the same stream finds its own answer; an errlen past the bound is
 * refused unread; no monitor is -1.
 */
static void
test_sleep(void)
{
	static const char	*no[] = { "sleep refused: GPU busy",
				    "sleep: net VM gone" };
	static const char	*said[] = { "refused: GPU busy",
				    "net VM gone" };
	struct helper_resp	 resp;
	struct helper_cmd	 cmd;
	char			 err[HELPER_ERR_MAX + 1];
	char			 why[HELPER_SLEEP_WHY];
	pid_t			 pid;
	int			 sv[2], status, rv[3];
	size_t			 i;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		/*
		 * Two refusals, then a wake and its line, then an errlen
		 * past the bound.
		 */
		for (i = 0; i < 2; i++) {
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_SLEEP)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.status = 1;
			resp.pid = -1;
			resp.errlen = (uint32_t)strlen(no[i]);
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) || write(sv[1], no[i],
			    resp.errlen) != (ssize_t)resp.errlen)
				_exit(1);
		}
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_SLEEP)
			_exit(1);
		resp.status = 0;
		resp.errlen = 0;
		memset(why, 0, sizeof(why));
		(void)strlcpy(why, "slept 3 s", sizeof(why));
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    write(sv[1], why, sizeof(why)) != (ssize_t)sizeof(why))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0)
			_exit(1);
		resp.status = 1;
		resp.errlen = HELPER_ERR_MAX + 1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	for (i = 0; i < 2; i++) {
		rv[0] = privsep_sleep(err, sizeof(err));
		ASSERT(rv[0] == -1, "a refusal is -1");
		ASSERT_STR(err, said[i], "and says the monitor's reason, no "
		    "\"sleep\" before it: F10 says \"last sleep: \"");
	}
	rv[1] = privsep_sleep(err, sizeof(err));
	ASSERT(rv[1] == 0, "a wake after it is 0: the refusal was read whole");
	ASSERT_STR(err, "slept 3 s", "and says the monitor's line of why");
	rv[2] = privsep_sleep(err, sizeof(err));
	ASSERT(rv[2] == -1, "an errlen past the bound is refused");
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "the requests on the wire were malformed");
	ASSERT(privsep_sleep(err, sizeof(err)) == -1 &&
	    strcmp(err, "no monitor") == 0,
	    "no monitor: -1, and says so");
	PASS("test_sleep");
}

/* --- DEVICE ------------------------------------------------------- */

static void
test_device_wire(void)
{
	struct helper_device	 body;
	struct helper_resp	 resp;
	struct helper_cmd	 cmd;
	char			 big[HELPER_DEVICE_NAME + 8];
	pid_t			 pid;
	int			 sv[2], status, rv[3];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		/* A take said yes, a check said no, then a bad magic. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.magic != HELPER_MAGIC_REQ ||
		    cmd.version != HELPER_VERSION ||
		    cmd.op != HELPER_OP_DEVICE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
		    body.mode != HELPER_DEVICE_TAKE || body.id != 0 ||
		    strcmp(body.name, "event3") != 0)
			_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_DEVICE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
		    body.mode != HELPER_DEVICE_CHECK)
			_exit(1);
		resp.status = 1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0)
			_exit(1);
		resp.status = 0;
		resp.magic = HELPER_MAGIC_REQ;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	memset(big, 'e', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	ASSERT(privsep_device(big, HELPER_DEVICE_TAKE, 0) == -1,
	    "a sysname past the body is refused, unsent");
	rv[0] = privsep_device("event3", HELPER_DEVICE_TAKE, 0);
	rv[1] = privsep_device("event3", HELPER_DEVICE_CHECK, 0);
	rv[2] = privsep_device("event3", HELPER_DEVICE_CHECK, 0);
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "the requests on the wire were malformed");
	ASSERT(rv[0] == 0, "status 0 is taken");
	ASSERT(rv[1] == -1, "status 1 is no");
	ASSERT(rv[2] == -1, "a bad magic is no, though its status is 0");
	ASSERT(privsep_device("event3", HELPER_DEVICE_CHECK, 0) == -1,
	    "no monitor: no");
	/* A USB accept: its name and id alone, no password after; done. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		char	c;

		(void)close(sv[0]);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_DEVICE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
		    body.mode != HELPER_DEVICE_ACCEPT ||
		    body.id != 0x09511666 || strcmp(body.name, "1-1") != 0 ||
		    recv(sv[1], &c, 1, MSG_DONTWAIT) != -1)
			_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		_exit(write(sv[1], &resp, sizeof(resp)) ==
		    (ssize_t)sizeof(resp) ? 0 : 1);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* the bad magic killed it */
	rv[0] = privsep_device("1-1", HELPER_DEVICE_ACCEPT, 0x09511666);
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0 && rv[0] == 0,
	    "a USB accept: no password asked, done");
	PASS("test_device_wire");
}

/* --- SCREEN_SCENE (when the screen ends) ------------------ */

static void
test_screen_scene_wire(void)
{
	static struct helper_screen_scene	 body;
	struct helper_resp	 resp;
	struct helper_cmd	 cmd;
	const char		*two[2] = { "work", "live" };
	const char		*many[HELPER_SCENE_NAMES + 1];
	char			 big[SESSION_NAME_MAX + 8];
	pid_t			 pid;
	int			 sv[2], status, rv[2], i;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		/* Two names, said yes; then none, said no. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.magic != HELPER_MAGIC_REQ ||
		    cmd.version != HELPER_VERSION ||
		    cmd.op != HELPER_OP_SCREEN_SCENE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
		    body.n != 2 || strcmp(body.name[0], "work") != 0 ||
		    strcmp(body.name[1], "live") != 0 || body.name[2][0] != 0)
			_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_SCREEN_SCENE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 || body.n != 0)
			_exit(1);
		resp.status = 1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	for (i = 0; i <= HELPER_SCENE_NAMES; i++)
		many[i] = "work";
	memset(big, 'w', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	ASSERT(privsep_screen_scene(many, HELPER_SCENE_NAMES + 1) == -1,
	    "more names than the body holds: refused, unsent");
	many[0] = big;
	ASSERT(privsep_screen_scene(many, 1) == -1,
	    "a name past its slot: refused, unsent");
	rv[0] = privsep_screen_scene(two, 2);
	rv[1] = privsep_screen_scene(NULL, 0);
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "the requests on the wire were malformed");
	ASSERT(rv[0] == 0, "status 0 is taken");
	ASSERT(rv[1] == -1, "status 1 is no");
	ASSERT(privsep_screen_scene(two, 2) == -1, "no monitor: no");
	PASS("test_screen_scene_wire");
}

/* A fake sysfs: one file, its directories made. */
static int
fake_sys(const char *root, const char *rel, const char *val)
{
	char	path[PATH_MAX], *p;
	FILE	*f;

	if (snprintf(path, sizeof(path), "%s/%s", root, rel) >=
	    (int)sizeof(path))
		return (-1);
	for (p = path + strlen(root) + 1; (p = strchr(p, '/')) != NULL; p++) {
		*p = '\0';
		if (mkdir(path, 0755) != 0 && errno != EEXIST)
			return (-1);
		*p = '/';
	}
	if (val == NULL)
		return (mkdir(path, 0755) != 0 && errno != EEXIST ? -1 : 0);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fprintf(f, "%s\n", val);
	return (fclose(f));
}

/* A fake sysfs file's first line, its newline cut; 0, or -1. */
static int
fake_get(const char *root, const char *rel, char *buf, size_t len)
{
	char	path[PATH_MAX];
	FILE	*f;

	buf[0] = '\0';
	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	if (fgets(buf, (int)len, f) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return (fclose(f));
}

/*
 * A USB device at port with these ids and serial (NULL: none), its event
 * node evN, linked from class/input and bus/usb/devices as the kernel
 * links it, its authorized auth.
 */
static int
fake_usb(const char *root, const char *port, const char *pid,
    const char *serial, int ev, const char *auth)
{
	static const char *const	 at[] = { "idVendor", "046d",
		"bcdDevice", "1201", "bDeviceClass", "00",
		"bDeviceSubClass", "00", "bDeviceProtocol", "00",
		"manufacturer", "Logitech", "product", "USB Receiver" };
	char				 rel[PATH_MAX], dev[256];
	size_t				 i;

	(void)snprintf(dev, sizeof(dev), "devices/pci0/usb1/%s", port);
	for (i = 0; i < sizeof(at) / sizeof(at[0]); i += 2) {
		(void)snprintf(rel, sizeof(rel), "%s/%s", dev, at[i]);
		if (fake_sys(root, rel, at[i + 1]) != 0)
			return (-1);
	}
	(void)snprintf(rel, sizeof(rel), "%s/idProduct", dev);
	if (fake_sys(root, rel, pid) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "%s/authorized", dev);
	if (fake_sys(root, rel, auth) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "%s/serial", dev);
	if (serial != NULL && fake_sys(root, rel, serial) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "%s/%s:1.0/input/input%d/event%d",
	    dev, port, ev, ev);
	if (fake_sys(root, rel, NULL) != 0 ||
	    fake_sys(root, "bus/usb/devices/.keep", "") != 0)
		return (-1);
	(void)snprintf(dev, sizeof(dev), "%s/bus/usb/devices/%s", root, port);
	(void)snprintf(rel, sizeof(rel), "../../../devices/pci0/usb1/%s",
	    port);
	if (symlink(rel, dev) != 0)
		return (-1);
	(void)snprintf(dev, sizeof(dev), "%s/class/input/event%d", root, ev);
	(void)snprintf(rel, sizeof(rel),
	    "../../devices/pci0/usb1/%s/%s:1.0/input/input%d/event%d",
	    port, port, ev, ev);
	if (fake_sys(root, "class/input/.keep", "") != 0)
		return (-1);
	return (symlink(rel, dev));
}

/*
 * A device with no USB behind it (an i8042 keyboard), under the platform
 * parent par, as inputN and its event node evN, linked as the kernel does.
 */
static int
fake_serio(const char *root, const char *par, int in, int ev,
    const char *name)
{
	static const char *const	 id[] = { "id/bustype", "0011",
		"id/vendor", "0001", "id/product", "0001",
		"id/version", "ab41" };
	char				 rel[PATH_MAX], dev[256], lnk[256];
	size_t				 i;

	(void)snprintf(dev, sizeof(dev), "devices/platform/i8042/%s/input/"
	    "input%d", par, in);
	for (i = 0; i < sizeof(id) / sizeof(id[0]); i += 2) {
		(void)snprintf(rel, sizeof(rel), "%s/%s", dev, id[i]);
		if (fake_sys(root, rel, id[i + 1]) != 0)
			return (-1);
	}
	(void)snprintf(rel, sizeof(rel), "%s/name", dev);
	if (fake_sys(root, rel, name) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "%s/event%d", dev, ev);
	if (fake_sys(root, rel, NULL) != 0 ||
	    fake_sys(root, "class/input/.keep", "") != 0)
		return (-1);
	(void)snprintf(lnk, sizeof(lnk), "%s/class/input/event%d", root, ev);
	(void)snprintf(rel, sizeof(rel), "../../%s/event%d", dev, ev);
	return (symlink(rel, lnk));
}

static int
fake_sys_rm(const char *path, const struct stat *sb, int flag,
    struct FTW *ftw)
{
	(void)sb;
	(void)flag;
	(void)ftw;
	return (remove(path));
}

/*
 * The boot's SHUT that fails (usbcore's default a directory, so even root's
 * write fails): ALERT_USB_SHUT once, on the monitor's async end; tried again
 * each pass, the root hub's default written again, a device plugged since
 * not stamped; once it holds, no retry and nothing raised.
 */
static void
shut_retry_cases(const char *r)
{
	struct monitor_shut	s = { 1, 0 };
	struct mon_async	m, c;
	struct mon_async_rec	rec[4];
	char			v[8];
	int			sv[2], ended;

	ASSERT(mon_async_pair(sv) == 0, "the async pair");
	mon_async_init(&m, sv[0]);
	mon_async_init(&c, sv[1]);
	ASSERT(unlink("module/usbcore/parameters/authorized_default") == 0 &&
	    mkdir("module/usbcore/parameters/authorized_default", 0755) == 0 &&
	    fake_sys(r, "devices/pci0/usb1/authorized_default", "1") == 0,
	    "usbcore's default a directory, the root hub's 1");
	monitor_shut_tick(&s, &m, r, 1000);
	ASSERT(s.owed && s.said, "a failed SHUT: owed, said");
	ASSERT(mon_async_read(&c, rec, 4, 1000, &ended) == 1 && !ended &&
	    rec[0].code == ALERT_USB_SHUT && rec[0].object == ALERT_OBJ_NONE,
	    "ALERT_USB_SHUT raised");
	ASSERT(fake_usb(r, "1-9", "c07a", "M9", 98, "1") == 0 &&
	    fake_sys(r, "devices/pci0/usb1/authorized_default", "1") == 0,
	    "a device plugged since; the root hub's default 1 again");
	monitor_shut_tick(&s, &m, r, 2000);
	ASSERT(s.owed && s.said, "still failing: owed");
	ASSERT(mon_async_read(&c, rec, 4, 2000, &ended) == 0 && !ended,
	    "and raised once a spell, not each pass");
	ASSERT(fake_get(r, "devices/pci0/usb1/authorized_default", v,
	    sizeof(v)) == 0 && strcmp(v, "0") == 0,
	    "the retry wrote the root hub's default 0");
	ASSERT(device_stamp_keep(r, "1-9", HELPER_DEVICE_CHECK) == 1,
	    "the retry stamped no device plugged since");
	ASSERT(rmdir("module/usbcore/parameters/authorized_default") == 0 &&
	    fake_sys(r, "module/usbcore/parameters/authorized_default", "1") ==
	    0, "usbcore's default a file again");
	monitor_shut_tick(&s, &m, r, 3000);
	ASSERT(!s.owed && !s.said, "SHUT holds: owed no more");
	ASSERT(fake_get(r, "module/usbcore/parameters/authorized_default", v,
	    sizeof(v)) == 0 && strcmp(v, "0") == 0, "usbcore's default 0");
	ASSERT(mon_async_read(&c, rec, 4, 3000, &ended) == 0 && !ended,
	    "nothing raised once it holds");
	monitor_shut_tick(&s, &m, r, 4000);
	ASSERT(!s.owed && mon_async_read(&c, rec, 4, 4000, &ended) == 0,
	    "nothing owed: nothing tried, nothing raised");
	(void)close(sv[0]);
	(void)close(sv[1]);
}

static void
device_cases(const char *r)
{
	static const char	 add5[] = "add@/devices/x\0ACTION=add\0"
	    "SUBSYSTEM=input\0DEVNAME=input/event5\0SEQNUM=7";
	static const char	 add6[] = "add@/devices/x\0ACTION=add\0"
	    "SUBSYSTEM=input\0DEVNAME=input/event6\0";
	static const char	 rm9[] = "remove@/devices/x\0ACTION=remove\0"
	    "SUBSYSTEM=input\0DEVNAME=input/event9\0";
	static const char	 usb5[] = "add@/devices/x\0ACTION=add\0"
	    "SUBSYSTEM=usb\0DEVNAME=input/event5\0";
	static const char	 inp5[] = "add@/devices/x\0ACTION=add\0"
	    "SUBSYSTEM=input\0";
	static const char	 usb6[] = "add@/devices/pci0/usb1/1-6\0"
	    "ACTION=add\0"
	    "DEVPATH=/devices/pci0/usb1/1-6\0SUBSYSTEM=usb\0"
	    "DEVTYPE=usb_device\0";
	static const char	 usb7[] = "add@/devices/pci0/usb1/1-7\0"
	    "ACTION=add\0"
	    "DEVPATH=/devices/pci0/usb1/1-7\0SUBSYSTEM=usb\0"
	    "DEVTYPE=usb_device\0";
	char			 rel[PATH_MAX], name[32], v[8];
	const uint32_t		 acc = HELPER_DEVICE_ACCEPT;
	const uint32_t		 rem = HELPER_DEVICE_REMOVE;
	int			 i, n;

	ASSERT(fake_usb(r, "1-2", "c52b", "ABC123", 5, "1") == 0 &&
	    fake_usb(r, "1-3", "c52b", "ABC123", 6, "1") == 0 &&
	    fake_usb(r, "1-4", "c534", NULL, 7, "1") == 0 &&
	    fake_serio(r, "serio0", 1, 1, "AT Translated Set 2 keyboard") ==
	    0 && fake_serio(r, "serio0", 2, 2, "AT Translated Set 2 keyboard")
	    == 0 && fake_serio(r, "serio1", 3, 3,
	    "AT Translated Set 2 keyboard") == 0 && fake_serio(r, "serio0", 4,
	    4, "Evil keyboard") == 0,
	    "the fake sysfs");
	ASSERT(device_stamp_keep(r, "event5", HELPER_DEVICE_CHECK) == 1,
	    "nothing kept: no");
	ASSERT(device_stamp_keep(r, "event5", HELPER_DEVICE_TAKE) == 0,
	    "a USB keyboard's take");
	ASSERT(device_stamp_keep(r, "event5", HELPER_DEVICE_CHECK) == 0,
	    "and its check");
	ASSERT(device_stamp_keep(r, "event6", HELPER_DEVICE_CHECK) == 1,
	    "the same device on another port: no");
	ASSERT(fake_sys(r, "devices/pci0/usb1/1-2/serial", "ABC124") == 0 &&
	    device_stamp_keep(r, "event5", HELPER_DEVICE_CHECK) == 1,
	    "its serial changed: no");
	ASSERT(fake_sys(r, "devices/pci0/usb1/1-2/serial", "ABC123") == 0 &&
	    fake_sys(r, "devices/pci0/usb1/1-2/product", "Keyboard") == 0 &&
	    device_stamp_keep(r, "event5", HELPER_DEVICE_CHECK) == 1,
	    "its product string changed: no");
	ASSERT(fake_sys(r, "devices/pci0/usb1/1-2/product", "USB Receiver")
	    == 0 && device_stamp_keep(r, "event5", HELPER_DEVICE_CHECK) == 0,
	    "back as it was: kept");
	ASSERT(device_stamp_keep(r, "event7", HELPER_DEVICE_TAKE) == 0 &&
	    device_stamp_keep(r, "event7", HELPER_DEVICE_CHECK) == 0,
	    "a device with no serial: taken and kept");
	ASSERT(device_stamp_keep(r, "event1", HELPER_DEVICE_CHECK) == 1,
	    "an i8042 keyboard not taken: no");
	ASSERT(device_stamp_keep(r, "event1", HELPER_DEVICE_TAKE) == 0 &&
	    device_stamp_keep(r, "event1", HELPER_DEVICE_CHECK) == 0,
	    "an i8042 keyboard: taken and kept (a VT's return)");
	ASSERT(device_stamp_keep(r, "event2", HELPER_DEVICE_CHECK) == 0,
	    "and kept as another inputN on its parent (a probe again)");
	ASSERT(device_stamp_keep(r, "event3", HELPER_DEVICE_CHECK) == 1,
	    "the same keyboard on another parent: no");
	ASSERT(device_stamp_keep(r, "event4", HELPER_DEVICE_CHECK) == 1,
	    "another name on its parent: no");
	ASSERT(device_stamp_keep(r, "../event5", HELPER_DEVICE_CHECK) == 1 &&
	    device_stamp_keep(r, "event", HELPER_DEVICE_CHECK) == 1 &&
	    device_stamp_keep(r, "mouse0", HELPER_DEVICE_CHECK) == 1 &&
	    device_stamp_keep(r, "event5x", HELPER_DEVICE_CHECK) == 1 &&
	    device_stamp_keep(r, "event5", 0) == 1 &&
	    device_stamp_keep(r, "event5", 99) == 1,
	    "a bad sysname or mode: no");
	ASSERT(uevent_wake_pass(r, add5, sizeof(add5) - 1) == 1,
	    "the wake: a kept device's add goes through");
	ASSERT(uevent_wake_pass(r, add6, sizeof(add6)) == 0,
	    "an unkept one's does not");
	ASSERT(uevent_wake_pass(r, rm9, sizeof(rm9)) == 1,
	    "every input remove does");
	ASSERT(uevent_wake_pass(r, usb5, sizeof(usb5)) == 0 &&
	    uevent_wake_pass(r, inp5, sizeof(inp5)) == 0,
	    "another subsystem, or an input with no node, does not");
	/* SHUT: authorization off, every USB device stamped. */
	ASSERT(fake_sys(r, "module/usbcore/parameters/authorized_default",
	    "1") == 0 && fake_sys(r, "devices/pci0/usb1/authorized_default",
	    "1") == 0 && symlink("../../../devices/pci0/usb1",
	    "bus/usb/devices/usb1") == 0, "the fake root hub");
	ASSERT(device_stamp_keep(r, "1-3", HELPER_DEVICE_CHECK) == 1,
	    "a USB device by its port, not stamped: no");
	ASSERT(device_shut(r, 0) == 0, "SHUT writes");
	ASSERT(fake_get(r, "module/usbcore/parameters/authorized_default",
	    v, sizeof(v)) == 0 && strcmp(v, "0") == 0,
	    "SHUT: usbcore's default 0, for a root hub to come");
	ASSERT(fake_get(r, "devices/pci0/usb1/authorized_default", v,
	    sizeof(v)) == 0 && strcmp(v, "0") == 0,
	    "SHUT: the root hub's default 0");
	ASSERT(device_stamp_keep(r, "1-3", HELPER_DEVICE_CHECK) == 0,
	    "SHUT stamped every USB device present, by its port");
	shut_retry_cases(r);
	/* ACCEPT: an unauthorized device, stamped and authorized. */
	ASSERT(fake_usb(r, "1-5", "c077", "M5", 8, "0") == 0 &&
	    fake_usb(r, "1-6", "c078", "M6", 9, "0") == 0 &&
	    fake_usb(r, "1-7", "c079", "M7", 99, "0") == 0, "the waiting");
	ASSERT(device_accept(r, "1-5", 0x046dc078, acc) == 1 &&
	    device_accept(r, "1-5", 0, acc) == 1,
	    "ACCEPT refuses a waiting one that is not the id F7 drew");
	ASSERT(device_accept(r, "1-5", 0x046dc077, acc) == 0,
	    "ACCEPT takes a waiting one, its id as drawn");
	ASSERT(fake_get(r, "devices/pci0/usb1/1-5/authorized", v,
	    sizeof(v)) == 0 && strcmp(v, "1") == 0, "and authorizes it");
	ASSERT(device_stamp_keep(r, "event8", HELPER_DEVICE_CHECK) == 0,
	    "its input node is kept: the compositor takes it");
	ASSERT(device_accept(r, "1-5", 0x046dc077, acc) == 1 &&
	    device_accept(r, "1-2", 0x046dc52b, acc) == 1,
	    "ACCEPT refuses a device authorized already");
	ASSERT(device_accept(r, "1-9", 1, acc) == 1 &&
	    device_accept(r, "../1-5", 0x046dc077, acc) == 1 &&
	    device_accept(r, "event9", 1, acc) == 1 &&
	    device_accept(r, "1-5.", 0x046dc077, acc) == 1 &&
	    device_accept(r, "usb1", 1, acc) == 1, "and a bad or absent port");
	/* REMOVE: authorization off, the stamp dropped. */
	ASSERT(device_accept(r, "1-5", 0x046dc078, rem) == 1 &&
	    device_accept(r, "1-5", 0, rem) == 1 &&
	    device_accept(r, "1-5", 0x046dc077, 99) == 1 &&
	    device_accept(r, "1-5", 0x046dc077, HELPER_DEVICE_TAKE) == 1,
	    "REMOVE refuses another id, and a bad mode");
	ASSERT(device_accept(r, "1-5", 0x046dc077, rem) == 0,
	    "REMOVE puts out an authorized one, its id as drawn");
	ASSERT(fake_get(r, "devices/pci0/usb1/1-5/authorized", v,
	    sizeof(v)) == 0 && strcmp(v, "0") == 0, "its authorization off");
	ASSERT(device_stamp_keep(r, "1-5", HELPER_DEVICE_CHECK) == 1 &&
	    device_stamp_keep(r, "event8", HELPER_DEVICE_CHECK) == 1,
	    "its stamp dropped: a wake does not take it back");
	ASSERT(device_accept(r, "1-5", 0x046dc077, rem) == 1,
	    "REMOVE refuses one put out already");
	ASSERT(device_accept(r, "1-5", 0x046dc077, acc) == 0 &&
	    device_stamp_keep(r, "event8", HELPER_DEVICE_CHECK) == 0,
	    "a scan's ACCEPT brings it back");
	/* The wake: a stamped device's add authorized, a stranger's not. */
	ASSERT(device_stamp_keep(r, "1-6", HELPER_DEVICE_TAKE) == 0,
	    "1-6 stamped");
	ASSERT(uevent_wake_pass(r, usb6, sizeof(usb6)) == 0 &&
	    fake_get(r, "devices/pci0/usb1/1-6/authorized", v,
	    sizeof(v)) == 0 && strcmp(v, "1") == 0,
	    "a wake's add of a stamped USB device authorizes it, unsent");
	ASSERT(uevent_wake_pass(r, usb7, sizeof(usb7)) == 0 &&
	    fake_get(r, "devices/pci0/usb1/1-7/authorized", v,
	    sizeof(v)) == 0 && strcmp(v, "0") == 0,
	    "a stranger's stays unauthorized: no driver");
	/* Six kept; 58 more fill the set, the 65th has no room. */
	for (i = 0, n = 0; i < 60; i++) {
		(void)snprintf(rel, sizeof(rel), "2-%d", i + 1);
		(void)snprintf(name, sizeof(name), "S%d", i);
		ASSERT(fake_usb(r, rel, "c52b", name, 10 + i, "1") == 0,
		    "the fake sysfs, filled");
		(void)snprintf(name, sizeof(name), "event%d", 10 + i);
		if (device_stamp_keep(r, name, HELPER_DEVICE_TAKE) == 0)
			n++;
	}
	ASSERT(n == 58, "64 stamps kept, the 65th refused");
	ASSERT(device_stamp_keep(r, "event5", HELPER_DEVICE_TAKE) == 0,
	    "a full set takes back one it keeps");
	PASS("test_device");
}

static void
test_device(void)
{
	char	root[] = "/tmp/test_device.XXXXXX", cwd[PATH_MAX];

	if (mkdtemp(root) == NULL || getcwd(cwd, sizeof(cwd)) == NULL ||
	    chdir(root) != 0) {
		tally_fail("test_device: a temp dir");
		return;
	}
	device_cases(root);
	(void)chdir(cwd);
	(void)nftw(root, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
}

/*
 * dev.vm's devices' stamps (device_vm_keep): of the record the compositor
 * holds, the same table as the dom0's, each field its own; a record not
 * valid, a root hub, another mode refused.
 */
static void
test_device_vm(void)
{
	static const char *const	 at[] = { "0627", "0001", "0111", "00",
		"00", "00" };
	struct bus_dev_usb		 u, w;
	size_t				 i;

	memset(&u, 0, sizeof(u));
	(void)strlcpy(u.port, "1-1", sizeof(u.port));
	for (i = 0; i < BUS_DEV_ATTRS; i++)
		(void)strlcpy(u.attr[i], at[i], sizeof(u.attr[i]));
	(void)strlcpy(u.str[BUS_DEV_NAME], "QEMU USB Keyboard",
	    sizeof(u.str[BUS_DEV_NAME]));
	ASSERT(device_vm_keep(&u, HELPER_DEVICE_CHECK) == 1,
	    "dev.vm: nothing kept: no");
	ASSERT(device_vm_keep(&u, HELPER_DEVICE_TAKE) == 0 &&
	    device_vm_keep(&u, HELPER_DEVICE_CHECK) == 0,
	    "dev.vm: a keyboard taken, and kept");
	w = u;
	w.authorized = 1;
	ASSERT(device_vm_keep(&w, HELPER_DEVICE_CHECK) == 0,
	    "dev.vm: authorized or not, its stamp is the same");
	w = u;
	(void)strlcpy(w.str[0], "S1", sizeof(w.str[0]));
	ASSERT(device_vm_keep(&w, HELPER_DEVICE_CHECK) == 1,
	    "dev.vm: another serial: no");
	w = u;
	(void)strlcpy(w.port, "1-2", sizeof(w.port));
	ASSERT(device_vm_keep(&w, HELPER_DEVICE_CHECK) == 1,
	    "dev.vm: on another port: no");
	w = u;
	(void)strlcpy(w.port, "usb1", sizeof(w.port));
	ASSERT(device_vm_keep(&w, HELPER_DEVICE_TAKE) == 1,
	    "dev.vm: a root hub refused");
	w = u;
	w.attr[0][0] = 'X';
	ASSERT(device_vm_keep(&w, HELPER_DEVICE_TAKE) == 1,
	    "dev.vm: a record not valid refused");
	ASSERT(device_vm_keep(&u, HELPER_DEVICE_SCAN) == 1,
	    "dev.vm: no mode but take, check and remove");
	ASSERT(device_vm_accept(&u, 0x06270002, HELPER_DEVICE_ACCEPT) == 1 &&
	    device_vm_accept(&u, 0, HELPER_DEVICE_ACCEPT) == 1,
	    "dev.vm: an accept of another id, or of none, refused");
	w = u;
	w.authorized = 1;
	ASSERT(device_vm_accept(&w, 0x06270001, HELPER_DEVICE_ACCEPT) == 1 &&
	    device_vm_accept(&u, 0x06270001, HELPER_DEVICE_REMOVE) == 1,
	    "dev.vm: an accept of one authorized, a remove of one not, refused");
	ASSERT(device_vm_accept(&w, 0x06270001, HELPER_DEVICE_REMOVE) == 0 &&
	    device_vm_keep(&u, HELPER_DEVICE_CHECK) == 1 &&
	    device_vm_accept(&u, 0x06270001, HELPER_DEVICE_ACCEPT) == 0 &&
	    device_vm_keep(&u, HELPER_DEVICE_CHECK) == 0,
	    "dev.vm: a remove drops its stamp, an accept takes it again");
	ASSERT(device_vm_keep(&u, HELPER_DEVICE_REMOVE) == 0 &&
	    device_vm_keep(&u, HELPER_DEVICE_CHECK) == 1,
	    "dev.vm: removed, no longer kept");
	ASSERT(device_vm_keep(&u, HELPER_DEVICE_REMOVE) == 0,
	    "dev.vm: a remove of none kept: done");
	PASS("test_device_vm");
}

int
main(void)
{
	tally_plan(98);
	printf("=== helper_wire round-trip tests ===\n");

	test_bus_mode_minimal();
	test_reach_vm();
	test_full_config();
	test_custom_mode();
	test_empty_strings();
	test_null_strings();
	test_image_path();
	test_max_mounts();
	test_bad_magic();
	test_bad_version();
	test_truncated_strtab();
	test_nstrings_mismatch();
	test_vm_files();
	test_nmounts_overflow();
	test_screen_verify_match();
	test_screen_verify_deny();
	test_screen_verify_bad_magic();
	test_screen_verify_errlen();
	test_screen_verify_longest();
	test_screen_verify_overlong();
	test_screen_verify_no_monitor();
	test_kmsg_user_text();
	test_log_tail();
	test_log_tail_page();
	test_log_tail_saved();
	test_net_status();
	test_disk_status();
	test_gpu_top_wire();
	test_tm();
	test_tm_set_refused();
	test_tm_list();
	test_settings();
	test_battery();
	test_sensors();
	test_sense();
	test_sensor_status();
	test_boot_log();
	test_firmware();
	test_fw_status();
	test_crash_mark();
	test_sleep();
	test_device_wire();
	test_screen_scene_wire();
	test_device_vm();	/* before test_device fills the stamps */
	test_device();
	test_gpu_hold();

	test_async();	/* last: its cases kill the stream on purpose */

	return (tally_done());
}

/* --- The battery's poll ------------------------------------------------ */

/* One poll: the power supplies under root read, then judged at now. */
static int
bat_poll(const char *root, long long now)
{
	struct helper_power	p;

	monitor_power(root, &p, 0);
	return (monitor_battery(&p, now));
}

/*
 * F8's battery, from the same read: the first system battery's percent,
 * status, draw and time left, from its energy and power, or its charge,
 * current and voltage; to full while charging; a device's own passed
 * over; none at all: -1 each, and no draw from a driver with neither.
 */
static void
power_cases(const char *r)
{
	struct helper_power	p;

	monitor_power(r, &p, 1);
	ASSERT(p.full == -1 && p.pct == -1 && p.mw == -1 && p.min == -1 &&
	    p.drain == 0 && p.status[0] == '\0', "no power supply: none");
	ASSERT(fake_sys(r, "class/power_supply/mouse/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/mouse/scope", "Device") == 0 &&
	    fake_sys(r, "class/power_supply/mouse/capacity", "9") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/capacity", "60") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/status", "Discharging") ==
	    0 && fake_sys(r, "class/power_supply/BAT0/power_now", "12000000")
	    == 0 && fake_sys(r, "class/power_supply/BAT0/energy_now",
	    "30000000") == 0 && fake_sys(r,
	    "class/power_supply/BAT0/energy_full", "50000000") == 0,
	    "a fake battery with energy and power, a mouse's");
	monitor_power(r, &p, 1);
	ASSERT(p.full == 60 && p.pct == 60 && p.drain == 1 &&
	    p.mw == 12000 && p.min == 150,
	    "12 W from 30 Wh: 2:30 left; the mouse passed over");
	ASSERT_STR(p.status, "Discharging", "its status");
	ASSERT(monitor_power_every(&p, 0) == 30000 &&
	    monitor_power_every(&p, 1) == 5000,
	    "read again in 30 s while draining, 5 s while F8 is open");
	monitor_power(r, &p, 0);
	ASSERT(p.pct == 60 && p.mw == -1 && p.min == -1,
	    "F8 closed: no draw file read");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/status", "Charging") == 0,
	    "charging");
	monitor_power(r, &p, 1);
	ASSERT(p.drain == 0 && p.min == 100, "20 Wh to full at 12 W: 1:40");
	ASSERT(monitor_power_every(&p, 0) == 300000, "on AC: 5 min");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/power_now", "x") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/current_now", "2000000") ==
	    0 && fake_sys(r, "class/power_supply/BAT0/voltage_now",
	    "11000000") == 0 && fake_sys(r, "class/power_supply/BAT0/charge_now",
	    "1000000") == 0 && fake_sys(r,
	    "class/power_supply/BAT0/charge_full", "4000000") == 0,
	    "charge, current and voltage");
	monitor_power(r, &p, 1);
	ASSERT(p.mw == 22000 && p.min == 90, "2 A at 11 V: 22 W; 3 Ah to "
	    "full at 2 A: 1:30");
	PASS("test_power");
}

/* The fake battery's capacity and status. */
static int
fake_bat(const char *root, const char *pct, const char *status)
{
	return (fake_sys(root, "class/power_supply/BAT0/capacity", pct) != 0 ||
	    fake_sys(root, "class/power_supply/BAT0/status", status) != 0 ?
	    -1 : 0);
}

static void
battery_cases(const char *r, const char *dev)
{
	ASSERT(fake_sys(dev, "class/power_supply/hid-mouse/type", "Battery")
	    == 0 && fake_sys(dev, "class/power_supply/hid-mouse/scope",
	    "Device") == 0 && fake_sys(dev,
	    "class/power_supply/hid-mouse/capacity", "1") == 0 &&
	    fake_sys(dev, "class/power_supply/hid-mouse/status",
	    "Discharging") == 0, "the fake mouse");
	ASSERT(fake_sys(dev, "class/power_supply/BAT1/type", "Battery") == 0 &&
	    fake_sys(dev, "class/power_supply/BAT1/capacity", "3") == 0 &&
	    fake_sys(dev, "class/power_supply/BAT1/status", "Discharging") ==
	    0 && fake_sys(dev, "class/power_supply/BAT0/type", "Battery") ==
	    0 && fake_sys(dev, "class/power_supply/BAT0/capacity", "100") ==
	    0 && fake_sys(dev, "class/power_supply/BAT0/status",
	    "Not charging") == 0, "two fake batteries");
	ASSERT(bat_poll(dev, 0) == 0,
	    "a device's own battery at 1% is never the machine's, nor one "
	    "of two at 3% beside a full one");
	ASSERT(fake_sys(dev, "class/power_supply/BAT1/capacity", "100") ==
	    0 && fake_sys(dev, "class/power_supply/BAT1/status",
	    "Not charging") == 0 && fake_sys(dev,
	    "class/power_supply/BAT0/capacity", "3") == 0 && fake_sys(dev,
	    "class/power_supply/BAT0/status", "Discharging") == 0 &&
	    bat_poll(dev, 300000) == 0,
	    "nor the other of the two: whichever is listed first");
	ASSERT(fake_sys(r, "class/power_supply/AC/type", "Mains") == 0 &&
	    fake_sys(r, "class/power_supply/AC/online", "0") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/scope", "System") == 0 &&
	    fake_bat(r, "50", "Discharging") == 0, "the fake battery");
	ASSERT(bat_poll(r, 400000) == 0, "50% draining: nothing");
	ASSERT(fake_bat(r, "14", "Discharging") == 0 &&
	    bat_poll(r, 430000) == (int)ALERT_BATTERY_LOW,
	    "14%: the low alert");
	ASSERT(fake_bat(r, "12", "Discharging") == 0 &&
	    bat_poll(r, 460000) == 0, "and once a crossing");
	ASSERT(fake_bat(r, "5", "Discharging") == 0 &&
	    bat_poll(r, 490000) == (int)ALERT_BATTERY_OFF,
	    "5%: the power-off next");
	ASSERT(fake_bat(r, "4", "Discharging") == 0 &&
	    bat_poll(r, 520000) == 0, "and once a crossing");
	ASSERT(fake_sys(r, "class/power_supply/AC/online", "1") == 0 &&
	    fake_bat(r, "20", "Charging") == 0 &&
	    bat_poll(r, 550000) == 0, "charging back above 15%");
	ASSERT(fake_sys(r, "class/power_supply/AC/online", "0") == 0 &&
	    fake_bat(r, "14", "Not charging") == 0 &&
	    bat_poll(r, 850000) == (int)ALERT_BATTERY_LOW,
	    "AC offline, the battery 'Not charging': draining, low again");
	ASSERT(fake_bat(r, "3", "Discharging") == 0 &&
	    bat_poll(r, 880000) == (int)ALERT_BATTERY_OFF,
	    "3% once: the power-off's alert, not yet the power-off");
	ASSERT(fake_bat(r, "10", "Discharging") == 0 &&
	    bat_poll(r, 910000) == 0,
	    "the next poll above 3%: no power-off (a glitch)");
	ASSERT(fake_bat(r, "3", "Discharging") == 0 &&
	    bat_poll(r, 940000) == (int)ALERT_BATTERY_OFF,
	    "3% again: said again");
	ASSERT(bat_poll(r, 970000) == 1,
	    "3% on the next poll too: the power-off begun");
	ASSERT(bat_poll(r, 1000000) == 0, "begun once");
	PASS("test_battery");
}

static void
test_battery(void)
{
	char	r[] = "/tmp/test_battery.XXXXXX";
	char	d[] = "/tmp/test_battery.XXXXXX";
	char	p[] = "/tmp/test_battery.XXXXXX";

	if (mkdtemp(r) == NULL || mkdtemp(d) == NULL || mkdtemp(p) == NULL) {
		tally_fail("test_battery: a temp dir");
		return;
	}
	battery_cases(r, d);
	power_cases(p);
	(void)nftw(r, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(d, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(p, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
}

/* --- The sensors' pass ------------------------------------------------- */

/*
 * The monitor's pass under a fake sysroot: every hwmon's every fanN_input,
 * tempN_input, inN_input, currN_input and powerN_input, the hwmons, the
 * kinds and the channels in that order (hwmon10 after hwmon3, fan10 after
 * fan2, in0 a channel); a name not exactly kindN_input or hwmonN left
 * out; a negative reading kept; a read that fails HELPER_SENSOR_UNREAD;
 * no name file an empty name; nothing again before MONITOR_SENSOR_MS;
 * HELPER_SENSORS at most.
 */
static void
sensor_cases(const char *r)
{
	static struct helper_sensor_status	s;
	static const char	*kind[] = { "fan", "temp", "in", "curr",
				    "power" };
	char			 rel[64];
	size_t			 k;
	int			 i;

	ASSERT(fake_sys(r, "class/hwmon/hwmon0/name", "acpitz") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon0/temp1_input", "28000") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon2/name", "acpi_fan") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon2/fan1_input", NULL) == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/fan1_input", "900") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/fan1_inputx", "1") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/fan_input", "1") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/fan+4_input", "1") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/intrusion0_alarm", "0") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/in0_input", "1050") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/curr1_input", "-1500") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon3/power1_input", "15000000") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon10/name", "dell_smm") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon10/fan10_input", "7") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon10/fan2_input", "3087") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon10/fan1_input", "3104") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon10/temp1_input", "-5000") == 0 &&
	    fake_sys(r, "class/hwmon/hwmonx/fan1_input", "1") == 0,
	    "the fake hwmons");
	ASSERT(monitor_sensors(r, 1000000, &s) == 1, "the first pass runs");
	ASSERT(s.n == 10, "ten readings, the near-names left out");
	ASSERT_STR(s.s[0].name, "acpitz", "hwmon0 first");
	ASSERT(s.s[0].hwmon == 0 && s.s[0].kind == HELPER_SENSOR_TEMP &&
	    s.s[0].chan == 1 && s.s[0].value == 28000,
	    "a temperature, in millidegrees");
	ASSERT_STR(s.s[1].name, "acpi_fan", "hwmon2 next");
	ASSERT(s.s[1].kind == HELPER_SENSOR_FAN && s.s[1].chan == 1 &&
	    s.s[1].value == HELPER_SENSOR_UNREAD,
	    "a read that fails is HELPER_SENSOR_UNREAD");
	ASSERT_STR(s.s[2].name, "", "no name file: an empty name");
	ASSERT(s.s[2].hwmon == 3 && s.s[2].kind == HELPER_SENSOR_FAN &&
	    s.s[2].value == 900 && s.s[3].kind == HELPER_SENSOR_IN &&
	    s.s[3].chan == 0 && s.s[3].value == 1050 &&
	    s.s[4].kind == HELPER_SENSOR_CURR && s.s[4].value == -1500 &&
	    s.s[5].kind == HELPER_SENSOR_POWER && s.s[5].value == 15000000,
	    "hwmon3's kinds in order, in0 a channel, a negative kept");
	ASSERT_STR(s.s[6].name, "dell_smm", "hwmon10 after hwmon3");
	ASSERT(s.s[6].chan == 1 && s.s[6].value == 3104 && s.s[7].chan == 2 &&
	    s.s[7].value == 3087 && s.s[8].chan == 10 && s.s[8].value == 7 &&
	    s.s[9].kind == HELPER_SENSOR_TEMP && s.s[9].value == -5000,
	    "its fans in number order, fan10 after fan2, then its temperature");
	ASSERT(fake_sys(r, "class/hwmon/hwmon10/fan1_input", "2000") == 0 &&
	    monitor_sensors(r, 1004999, &s) == 0 && s.s[6].value == 3104,
	    "nothing before MONITOR_SENSOR_MS");
	ASSERT(monitor_sensors(r, 1005000, &s) == 1 && s.s[6].value == 2000,
	    "the next pass at MONITOR_SENSOR_MS reads again");
	for (k = 0; k < sizeof(kind) / sizeof(kind[0]); k++)
		for (i = 1; i <= 30; i++) {
			(void)snprintf(rel, sizeof(rel),
			    "class/hwmon/hwmon20/%s%d_input", kind[k], i);
			ASSERT(fake_sys(r, rel, "1") == 0,
			    "a reading of hwmon20");
		}
	ASSERT(monitor_sensors(r, 1010000, &s) == 1 && s.n == HELPER_SENSORS,
	    "HELPER_SENSORS at most");
	ASSERT(monitor_sensors("/nonexistent", 1015000, &s) == 1 && s.n == 0,
	    "no hwmon class: none");
	PASS("test_sensors");
}

/*
 * An old driver's hwmon (f71882fg, w83627hf) has its readings and its
 * name on its device, hwmonN/device/; a runtime-suspended device's
 * readings are not read, HELPER_SENSOR_ASLEEP (i915's on an Arc dGPU), its
 * fan and its temperature both; an active one's are.
 */
static void
sensor_device_cases(const char *r)
{
	static struct helper_sensor_status	s;

	ASSERT(fake_sys(r, "class/hwmon/hwmon5/device/name", "f71882fg") ==
	    0 && fake_sys(r, "class/hwmon/hwmon5/device/fan2_input", "1100") ==
	    0 && fake_sys(r, "class/hwmon/hwmon6/name", "i915") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon6/fan1_input", "1500") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon6/temp1_input", "45000") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon6/device/power/runtime_status",
	    "suspended") == 0 && fake_sys(r, "class/hwmon/hwmon7/name",
	    "thinkpad") == 0 && fake_sys(r, "class/hwmon/hwmon7/fan1_input",
	    "2600") == 0 && fake_sys(r,
	    "class/hwmon/hwmon7/device/power/runtime_status", "active") == 0,
	    "the fake device hwmons");
	ASSERT(monitor_sensors(r, 2000000, &s) == 1 && s.n == 4,
	    "four readings");
	ASSERT_STR(s.s[0].name, "f71882fg", "an old driver's name, its "
	    "device's");
	ASSERT(s.s[0].chan == 2 && s.s[0].value == 1100,
	    "an old driver's fan, its device's file");
	ASSERT(s.s[1].kind == HELPER_SENSOR_FAN &&
	    s.s[1].value == HELPER_SENSOR_ASLEEP &&
	    s.s[2].kind == HELPER_SENSOR_TEMP &&
	    s.s[2].value == HELPER_SENSOR_ASLEEP,
	    "a suspended device's readings are not read: asleep");
	ASSERT(s.s[3].chan == 1 && s.s[3].value == 2600,
	    "an active device's fan is read");
	PASS("test_sensors_device");
}

/*
 * The CPU's power, after the hwmons: a power reading each powercap zone,
 * its name the zone's, the package's then its own, then the next package's;
 * "intel-rapl" with no number left out.  The first pass is UNREAD; the
 * next is each zone's uW, its energy since over the time since; a
 * counter less than it was wrapped at max_energy_range_uj; a zone with no
 * energy_uj UNREAD, and UNREAD again on the pass it is first read.
 */
static void
sensor_rapl_cases(const char *r)
{
	static struct helper_sensor_status	s;
	int					i, ok;

	ASSERT(fake_sys(r, "class/hwmon/hwmon0/name", "coretemp") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon0/temp1_input", "61000") == 0 &&
	    fake_sys(r, "class/powercap/intel-rapl/enabled", "1") == 0 &&
	    fake_sys(r, "class/powercap/intel-rapl:0/energy_uj", "1000000") ==
	    0 && fake_sys(r, "class/powercap/intel-rapl:0:0/energy_uj",
	    "500000") == 0 && fake_sys(r, "class/powercap/intel-rapl:0:1/name",
	    "uncore") == 0 && fake_sys(r, "class/powercap/intel-rapl:1/"
	    "energy_uj", "900000") == 0 && fake_sys(r,
	    "class/powercap/intel-rapl:1/max_energy_range_uj", "1000000") ==
	    0 && fake_sys(r, "class/powercap/intel-rapl:0/name", "package-0") ==
	    0 &&
	    fake_sys(r, "class/powercap/intel-rapl:0:0/name", "core") == 0,
	    "the fake zones");
	ASSERT(monitor_sensors(r, 3000000, &s) == 1 && s.n == 5,
	    "the hwmon's reading, then four zones");
	for (i = 1, ok = 1; i < 5; i++)
		ok &= s.s[i].hwmon == HELPER_SENSOR_POWERCAP &&
		    s.s[i].kind == HELPER_SENSOR_POWER &&
		    s.s[i].chan == (uint32_t)(i - 1) &&
		    s.s[i].value == HELPER_SENSOR_UNREAD;
	ASSERT(ok, "RAPL's zones in order, the first pass unread");
	ASSERT(strcmp(s.s[1].name, "package-0") == 0 &&
	    strcmp(s.s[2].name, "core") == 0 &&
	    strcmp(s.s[3].name, "uncore") == 0 &&
	    strcmp(s.s[4].name, "zone") == 0,
	    "each its zone's name; no name file: zone");
	ASSERT(fake_sys(r, "class/powercap/intel-rapl:0/energy_uj",
	    "52000000") == 0 && fake_sys(r,
	    "class/powercap/intel-rapl:0:0/energy_uj", "25500000") == 0 &&
	    fake_sys(r, "class/powercap/intel-rapl:1/energy_uj", "100000") ==
	    0 && monitor_sensors(r, 3005000, &s) == 1 && s.n == 5,
	    "the next pass");
	ASSERT(s.s[1].value == 10200000 && s.s[2].value == 5000000,
	    "51 J and 25 J over 5 s: 10.2 W and 5 W");
	ASSERT(s.s[3].value == HELPER_SENSOR_UNREAD,
	    "a zone with no energy_uj: unread");
	ASSERT(s.s[4].value == 40000,
	    "a counter wrapped at its range: 0.2 J over 5 s, 40 mW");
	ASSERT(fake_sys(r, "class/powercap/intel-rapl:0:1/energy_uj", "7") ==
	    0 && monitor_sensors(r, 3010000, &s) == 1 &&
	    s.s[3].value == HELPER_SENSOR_UNREAD && s.s[1].value == 0,
	    "a zone first read: unread; a counter not moved: 0 W");
	PASS("test_sensors_rapl");
}

static void
test_sensors(void)
{
	char	r[] = "/tmp/test_sensors.XXXXXX";
	char	d[] = "/tmp/test_sensors.XXXXXX";
	char	p[] = "/tmp/test_sensors.XXXXXX";

	if (mkdtemp(r) == NULL || mkdtemp(d) == NULL || mkdtemp(p) == NULL) {
		tally_fail("test_sensors: a temp dir");
		return;
	}
	sensor_cases(r);
	sensor_device_cases(d);
	sensor_rapl_cases(p);
	(void)nftw(r, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(d, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(p, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
}


/* --- The sensors' readers (monitor_sense) ------------------------------ */

#define SENSE_SLOW_MS	1000	/* a slow read's time: a NUC's EC's */
#define SENSE_STEP_MS	200	/* the most a loop's step may take: a loaded box */
#define SENSE_WRITER_MS	5000	/* a slow file's writer waits so long at most */
/* The synchronous passes' clock: past every pass before, apart. */
static long long	sense_clock = 10000000;

static long long
sense_now(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* root/rel a FIFO, one there before removed: its open waits for a writer. */
static int
sense_fifo(const char *root, const char *rel, char *path, size_t len)
{
	if (snprintf(path, len, "%s/%s", root, rel) >= (int)len ||
	    (unlink(path) != 0 && errno != ENOENT) ||
	    fake_sys(root, rel, "0") != 0 || unlink(path) != 0 ||
	    mkfifo(path, 0644) != 0)
		return (-1);
	return (0);
}

/*
 * A slow file: root/rel a FIFO, and a writer that opens it after
 * SENSE_SLOW_MS and writes val: its pid.  The writer opens without
 * waiting, again until its reader is there, at most SENSE_WRITER_MS: a
 * reader that died first never holds it, nor the test on it.
 */
static pid_t
sense_slow(const char *root, const char *rel, const char *val)
{
	char		path[PATH_MAX];
	long long	t0;
	pid_t		pid;
	int		fd;

	if (sense_fifo(root, rel, path, sizeof(path)) != 0)
		return (-1);
	if ((pid = fork()) != 0)
		return (pid);
	(void)usleep(SENSE_SLOW_MS * 1000);
	t0 = sense_now();
	while ((fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0) {
		if (errno != ENXIO || sense_now() - t0 > SENSE_WRITER_MS)
			_exit(1);
		(void)usleep(10000);
	}
	if (write(fd, val, strlen(val)) != (ssize_t)strlen(val))
		_exit(1);
	_exit(0);
}

/*
 * One kind's slow read (rel, a FIFO): the read itself, as the loop made
 * it before the reader, takes SENSE_SLOW_MS; with the reader of kind,
 * each step of the monitor's loop -- its end taken, never waiting -- is
 * back in SENSE_STEP_MS while the reader waits, and the pass arrives
 * once the read is done.  draw: F8 open, asked of the reader, whose
 * first pass before the ask is passed over.  *s the record.
 */
static void
sense_kind(const char *r, const char *rel, const char *val, int kind,
    int draw, struct helper_sensor_status *s, const char *what)
{
	static struct helper_sensor_status	sync;
	struct pollfd				pfd;
	long long				t0, t, worst = 0;
	pid_t					w, pid;
	int					fd, got = 0, st;

	w = sense_slow(r, rel, val);
	t0 = sense_now();
	sense_clock += 10000;
	(void)monitor_sensors(r, sense_clock, &sync);
	monitor_power(r, &sync.p, draw);
	t = sense_now() - t0;
	(void)waitpid(w, &st, 0);
	ASSERT(w > 0 && t >= SENSE_SLOW_MS - 10, what);
	printf("  %s: the read in the loop: %lld ms\n", what, t);

	w = sense_slow(r, rel, val);
	pid = monitor_sense_start(r, kind, &fd);
	ASSERT(w > 0 && pid > 0 && fd >= 0, "the reader starts");
	ASSERT(!draw || monitor_sense_ask(fd, 1, 0) == 0, "F8 open, asked");
	t0 = sense_now();
	while (sense_now() - t0 < SENSE_SLOW_MS + 3000) {
		t = sense_now();
		got = monitor_sense_take(fd, s);
		t = sense_now() - t;
		if (t > worst)
			worst = t;
		if (got < 0 || (got > 0 && !(draw && s->p.mw < 0)))
			break;
		pfd.fd = fd;
		pfd.events = POLLIN;
		(void)poll(&pfd, 1, 10);	/* the loop's other work */
	}
	t = sense_now() - t0;
	printf("  %s: the loop's step at most %lld ms; the pass after "
	    "%lld ms\n", what, worst, t);
	ASSERT(got == 1 && worst <= SENSE_STEP_MS &&
	    t >= SENSE_SLOW_MS - 10, "the loop never waits on the read; the "
	    "pass arrives after it");
	ASSERT(waitpid(pid, &st, WNOHANG) == 0, "the reader lives on (its "
	    "filter holds what it does)");
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	(void)waitpid(w, &st, 0);
	(void)close(fd);
}

/* A record on fd within ms into *s: 1, 0 none, -1 its end. */
static int
sense_wait(int fd, struct helper_sensor_status *s, int ms)
{
	struct pollfd	pfd;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, ms) != 1)
		return (0);
	return (monitor_sense_take(fd, s));
}

/*
 * A record whose size is not one, or the reader's end closed: -1.  Each
 * reader on a quick tree: its pass at once, the hwmons' or the
 * batteries', then, its end closed, it exits 0 -- killed by its filter
 * it would not.
 */
static void
sense_end_cases(const char *r)
{
	static struct helper_sensor_status	s;
	pid_t					pid;
	int					sv[2], fd, st;
	char					junk[8] = { 0 };

	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0 &&
	    monitor_sense_take(sv[0], &s) == 0 &&
	    send(sv[1], junk, sizeof(junk), 0) == (ssize_t)sizeof(junk) &&
	    monitor_sense_take(sv[0], &s) == -1, "a short record: -1");
	(void)close(sv[1]);
	ASSERT(monitor_sense_take(sv[0], &s) == -1, "its end: -1");
	(void)close(sv[0]);
	ASSERT(fake_sys(r, "class/hwmon/hwmon0/name", "it8628") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon0/fan1_input", "1250") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/capacity", "88") == 0,
	    "a quick fake tree");
	pid = monitor_sense_start(r, MONITOR_SENSE_HW, &fd);
	ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == 1 && s.n == 1 &&
	    s.s[0].value == 1250, "the hwmons' reader's first pass at once");
	(void)close(fd);
	ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "its end closed, the reader exits 0");
	pid = monitor_sense_start(r, MONITOR_SENSE_BAT, &fd);
	ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == 1 && s.n == 0 &&
	    s.p.full == 88 && s.p.pct == 88,
	    "the battery's reader's first pass at once, the battery alone");
	(void)close(fd);
	ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "its end closed, the reader exits 0");
}

/*
 * The battery's reader asked: on AC its next read is 5 min on, so a change
 * waits; a fresh read asked (a power_supply uevent) comes at once; F8 open,
 * its draw read and sent at once.
 */
static void
sense_ask_cases(const char *r)
{
	static struct helper_sensor_status	s;
	pid_t					pid;
	int					fd, st;

	ASSERT(fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/capacity", "80") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/status", "Charging") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/power_now", "7000000") ==
	    0, "a fake battery on AC");
	pid = monitor_sense_start(r, MONITOR_SENSE_BAT, &fd);
	ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == 1 && s.p.full == 80 &&
	    s.p.mw == -1, "its first pass: no draw read, F8 closed");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/capacity", "81") == 0 &&
	    sense_wait(fd, &s, 1500) == 0, "on AC: no read for 5 min");
	ASSERT(monitor_sense_ask(fd, 0, 1) == 0 &&
	    sense_wait(fd, &s, 3000) == 1 && s.p.full == 81 && s.p.mw == -1,
	    "a fresh read asked: at once");
	ASSERT(monitor_sense_ask(fd, 1, 0) == 0 &&
	    sense_wait(fd, &s, 3000) == 1 && s.p.mw == 7000,
	    "F8 opened: its draw at once");
	(void)close(fd);
	(void)waitpid(pid, &st, 0);
	PASS("the battery's reader: AC's rate, a fresh read, F8's draw");
}

/* /proc/pid/status's line key into v: 0, or -1. */
static int
sense_proc(pid_t pid, const char *key, char *v, size_t len)
{
	char	path[64], line[256];
	FILE	*f;
	size_t	kl = strlen(key);
	int	rv = -1;

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((f = fopen(path, "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, key, kl) == 0 && line[kl] == ':') {
			(void)snprintf(v, len, "%s", line + kl + 1 +
			    strspn(line + kl + 1, " \t"));
			v[strcspn(v, "\n")] = '\0';
			rv = 0;
			break;
		}
	(void)fclose(f);
	return (rv);
}

/*
 * The reader's cage.  A hwmon whose link points out of the tree: read
 * from the loop, not from the reader -- as root it is chrooted to the
 * tree, else Landlock reads the tree alone.  Its no_new_privs and its
 * filter; no capability: as root SENSE_UID, a 0400 root hwmon file not
 * read, RAPL's 0400 energy_uj read through its fd opened as root.  A cage that
 * fails (its tree not there) exits MONITOR_SENSE_CAGE.
 */
static void
sense_cage_cases(const char *r, const char *out)
{
	static struct helper_sensor_status	s;
	char					link[PATH_MAX], v[64];
	pid_t					pid;
	int					fd, st, root = geteuid() == 0;
	long					abi;

	abi = syscall(SYS_landlock_create_ruleset, NULL, 0,
	    LANDLOCK_CREATE_RULESET_VERSION);
	if (!root && abi < 1) {
		tally_skip_note(1, "the reader's cage: not root and no "
		    "Landlock here");
		return;
	}
	ASSERT(fake_sys(out, "name", "it8628") == 0 &&
	    fake_sys(out, "temp1_input", "33000") == 0 &&
	    fake_sys(r, "class/hwmon/.keep", "") == 0 &&
	    snprintf(link, sizeof(link), "%s/class/hwmon/hwmon0", r) <
	    (int)sizeof(link) && symlink(out, link) == 0,
	    "a hwmon linked out of the tree");
	sense_clock += 10000;
	ASSERT(monitor_sensors(r, sense_clock, &s) == 1 && s.n == 1 &&
	    s.s[0].value == 33000, "the loop reads through the link");
	pid = monitor_sense_start(r, MONITOR_SENSE_HW, &fd);
	ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == 1 && s.n == 0,
	    "the reader does not: nothing out of its tree opens");
	ASSERT(sense_proc(pid, "NoNewPrivs", v, sizeof(v)) == 0 &&
	    strcmp(v, "1") == 0 && sense_proc(pid, "Seccomp", v,
	    sizeof(v)) == 0 && strcmp(v, "2") == 0,
	    "no_new_privs, and its filter");
	ASSERT(sense_proc(pid, "CapEff", v, sizeof(v)) == 0 &&
	    strtoull(v, NULL, 16) == 0, "no capability");
	if (root)
		ASSERT(sense_proc(pid, "Uid", v, sizeof(v)) == 0 &&
		    (unsigned long)strtoul(v, NULL, 10) == SENSE_UID,
		    "root: SENSE_UID");
	(void)close(fd);
	(void)waitpid(pid, &st, 0);
	if (root) {
		ASSERT(unlink(link) == 0 &&
		    fake_sys(r, "class/hwmon/hwmon0/name", "it8628") == 0 &&
		    fake_sys(r, "class/hwmon/hwmon0/temp1_input", "41000") ==
		    0 && snprintf(link, sizeof(link),
		    "%s/class/hwmon/hwmon0/temp1_input", r) <
		    (int)sizeof(link) && chmod(link, 0400) == 0 &&
		    fake_sys(r, "class/powercap/intel-rapl:0/name", "package-0")
		    == 0 && fake_sys(r, "class/powercap/intel-rapl:0/energy_uj",
		    "1000000") == 0 && snprintf(link, sizeof(link),
		    "%s/class/powercap/intel-rapl:0/energy_uj", r) <
		    (int)sizeof(link) && chmod(link, 0400) == 0,
		    "root files, 0400: a hwmon's, RAPL's energy");
		pid = monitor_sense_start(r, MONITOR_SENSE_HW, &fd);
		ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == 1 && s.n == 2 &&
		    s.s[0].value == HELPER_SENSOR_UNREAD,
		    "root: the hwmon's 0400 file not read: no capability");
		ASSERT(sense_wait(fd, &s, 8000) == 1 && s.n == 2 &&
		    s.s[1].hwmon == HELPER_SENSOR_POWERCAP &&
		    s.s[1].value != HELPER_SENSOR_UNREAD,
		    "root: RAPL's 0400 energy read, its fd opened as root");
		(void)close(fd);
		(void)waitpid(pid, &st, 0);
	}
	pid = monitor_sense_start("/nonexistent/test_sense", MONITOR_SENSE_BAT,
	    &fd);
	ASSERT(pid > 0 && sense_wait(fd, &s, 3000) == -1 &&
	    waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == MONITOR_SENSE_CAGE,
	    "a cage that fails: MONITOR_SENSE_CAGE, no record");
	(void)close(fd);
	printf("  the cage: %s\n", root ? "chroot, SENSE_UID" : "Landlock");
	PASS("the reader's cage: its tree alone");
}

static int	sense_policy = 1;	/* the battery's policy on, the box's init's */

/* Steps until done says so or ms pass: done's last. */
static int
sense_until(const char *r, int ms, int late, struct monitor_sense_view *v,
    int (*done)(const struct monitor_sense_view *))
{
	long long	t0 = sense_now();

	do {
		monitor_sense_step(r, 100, late, sense_policy, v);
		if (done(v))
			return (1);
	} while (sense_now() - t0 < ms);
	return (0);
}

static int	sense_want;	/* what the next done waits for */
static pid_t	sense_old;	/* a reader killed: its pid */

static int
sense_both(const struct monitor_sense_view *v)
{
	return (v->n == 1 && v->p.full == sense_want);
}

static int
sense_bat_is(const struct monitor_sense_view *v)
{
	return (v->p.full == sense_want);
}

static int
sense_bat_down(const struct monitor_sense_view *v)
{
	return (v->pid[MONITOR_SENSE_BAT] == -1 &&
	    v->fd[MONITOR_SENSE_BAT] == -1 && v->down_said[MONITOR_SENSE_BAT]);
}

static int
sense_bat_back(const struct monitor_sense_view *v)
{
	return (v->pid[MONITOR_SENSE_BAT] > 0 &&
	    !v->down_said[MONITOR_SENSE_BAT] && v->p.full == sense_want);
}

static int
sense_hw_up(const struct monitor_sense_view *v)
{
	return (v->pid[MONITOR_SENSE_HW] > 0 &&
	    v->pid[MONITOR_SENSE_HW] != sense_old);
}

static int
sense_unread(const struct monitor_sense_view *v)
{
	return (v->unread_said);
}

static int
sense_caged(const struct monitor_sense_view *v)
{
	return (v->cage_said[MONITOR_SENSE_BAT]);
}

/*
 * The monitor's side (monitor_sense_step, its loop's steps): fresh or
 * stopped, no battery (-1) till its first record; both readers started,
 * their records kept; the battery judged on each record, a
 * uevent's fresh read among them; a reader killed: reaped, said once,
 * started again after its wait, which doubled, kept on one record, back
 * to 5 s on its second; a hwmon stuck in its read never holds the
 * battery's; a battery stuck, unread once past its due
 * (ALERT_BATTERY_UNREAD); a cage that fails, ALERT_BATTERY_CAGE once and
 * no unread beside it -- none with the policy off or no battery.
 */
static void
sense_monitor_cases(const char *r)
{
	struct monitor_sense_view	v;
	char				path[PATH_MAX];
	pid_t				pid;
	int				k;

	ASSERT(fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    sense_fifo(r, "class/power_supply/BAT0/capacity", path,
	    sizeof(path)) == 0, "a battery stuck in its first read");
	for (k = 0; k < 2; k++) {
		monitor_sense_step(r, 200, 0, sense_policy, &v);
		ASSERT(v.pid[MONITOR_SENSE_BAT] > 0 && v.p.full == -1 &&
		    v.p.pct == -1 && v.p.mw == -1 && v.p.min == -1 &&
		    v.p.status[0] == '\0', k == 0 ?
		    "a fresh monitor: no battery read, not 0 %" :
		    "and after monitor_sense_stop");
		monitor_sense_stop();
	}
	ASSERT(unlink(path) == 0, "the stuck battery gone");
	PASS("the monitor: no battery read till its first record");

	ASSERT(fake_sys(r, "class/hwmon/hwmon0/name", "it8628") == 0 &&
	    fake_sys(r, "class/hwmon/hwmon0/fan1_input", "1250") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/capacity", "50") == 0 &&
	    fake_sys(r, "class/power_supply/BAT0/status", "Discharging") == 0,
	    "a fake tree, a battery draining");
	sense_want = 50;
	ASSERT(sense_until(r, 3000, 0, &v, sense_both) &&
	    v.pid[MONITOR_SENSE_HW] > 0 && v.pid[MONITOR_SENSE_BAT] > 0 &&
	    v.v0 == 1250 && v.judged == 0 && v.wait[MONITOR_SENSE_BAT] == 5000,
	    "both readers started, both records kept, 50% judged: nothing");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/capacity", "14") == 0,
	    "14%");
	monitor_sense_uevent();
	sense_want = 14;
	ASSERT(sense_until(r, 3000, 0, &v, sense_bat_is) &&
	    v.judged == (int)ALERT_BATTERY_LOW,
	    "a uevent: a fresh read, judged on its record: the low alert");
	PASS("the monitor: the readers' records, the battery judged on them");

	pid = v.pid[MONITOR_SENSE_BAT];
	ASSERT(kill(pid, SIGKILL) == 0 &&
	    sense_until(r, 2000, 0, &v, sense_bat_down) &&
	    v.wait[MONITOR_SENSE_BAT] == 10000,
	    "the battery's reader killed: reaped, said, its wait doubled");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/capacity", "16") == 0,
	    "16%");
	sense_want = 16;
	ASSERT(sense_until(r, 8000, 0, &v, sense_bat_back) &&
	    v.pid[MONITOR_SENSE_BAT] != pid &&
	    v.wait[MONITOR_SENSE_BAT] == 10000,
	    "started again after 5 s; its record: back, said, but one record "
	    "is no life: its wait kept, so one dying after it never storms");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/capacity", "17") == 0,
	    "17%");
	sense_want = 17;
	monitor_sense_set_f8(1);	/* each 5 s: a second record soon */
	ASSERT(sense_until(r, 8000, 0, &v, sense_bat_is) &&
	    v.wait[MONITOR_SENSE_BAT] == 5000,
	    "a second record: it lived, its wait 5 s again");
	monitor_sense_set_f8(0);
	PASS("the monitor: a reader's end, its restart and backoff");

	sense_old = v.pid[MONITOR_SENSE_HW];
	ASSERT(sense_fifo(r, "class/hwmon/hwmon0/fan1_input", path,
	    sizeof(path)) == 0 && kill(sense_old, SIGKILL) == 0,
	    "a hwmon stuck, its reader killed");
	ASSERT(sense_until(r, 8000, 0, &v, sense_hw_up) &&
	    v.down_said[MONITOR_SENSE_HW], "started again, stuck in its read");
	ASSERT(fake_sys(r, "class/power_supply/BAT0/capacity", "13") == 0,
	    "13%");
	monitor_sense_uevent();
	sense_want = 13;
	ASSERT(sense_until(r, 8000, 0, &v, sense_bat_is) &&
	    v.down_said[MONITOR_SENSE_HW],
	    "the battery read beside it, at once");
	PASS("the monitor: a hwmon stuck never holds the battery");

	ASSERT(sense_fifo(r, "class/power_supply/BAT0/capacity", path,
	    sizeof(path)) == 0, "the battery stuck");
	monitor_sense_uevent();
	ASSERT(sense_until(r, 9000, 1000, &v, sense_unread) &&
	    v.alert == ALERT_BATTERY_UNREAD && v.p.full == 13,
	    "no record past its due: ALERT_BATTERY_UNREAD, the last kept");
	monitor_sense_stop();
	PASS("the monitor: a battery unread, said");

	monitor_sense_cage_fail(1);
	ASSERT(sense_until(r, 3000, 1000, &v, sense_caged) &&
	    v.alert == ALERT_BATTERY_CAGE && !v.unread_said,
	    "a battery, a cage that fails: ALERT_BATTERY_CAGE");
	monitor_sense_step(r, 1500, 1000, 1, &v);
	ASSERT(v.alert == ALERT_BATTERY_CAGE && !v.unread_said,
	    "and no unread beside it");
	monitor_sense_stop();
	sense_policy = 0;
	ASSERT(sense_until(r, 3000, 1000, &v, sense_caged) && v.alert == 0,
	    "the policy off (byol, before the box's init): no alert");
	monitor_sense_step(r, 1500, 1000, 0, &v);
	ASSERT(v.alert == 0 && !v.unread_said, "nor unread");
	monitor_sense_stop();
	sense_policy = 1;
	ASSERT(sense_until("/nonexistent/test_sense", 3000, 1000, &v,
	    sense_caged) && v.alert == 0, "no battery: no alert");
	monitor_sense_step("/nonexistent/test_sense", 1500, 1000, 1, &v);
	ASSERT(v.alert == 0 && !v.unread_said, "nor unread");
	monitor_sense_stop();
	monitor_sense_cage_fail(0);
	PASS("the monitor: a battery reader's cage failed, said once");
}

/*
 * Each slow kind: a hwmon's reading (a NUC's EC), a RAPL zone's energy, a
 * battery's capacity and its power (F8 open); then the ends, the asks, the
 * cage and the monitor's side.
 */
static void
test_sense(void)
{
	static struct helper_sensor_status	s;
	char	h[] = "/tmp/test_sense.XXXXXX";
	char	z[] = "/tmp/test_sense.XXXXXX";
	char	b[] = "/tmp/test_sense.XXXXXX";
	char	w[] = "/tmp/test_sense.XXXXXX";
	char	e[] = "/tmp/test_sense.XXXXXX";
	char	a[] = "/tmp/test_sense.XXXXXX";
	char	c[] = "/tmp/test_sense.XXXXXX";
	char	o[] = "/tmp/test_sense.XXXXXX";
	char	m[] = "/tmp/test_sense.XXXXXX";

	if (mkdtemp(h) == NULL || mkdtemp(z) == NULL || mkdtemp(b) == NULL ||
	    mkdtemp(w) == NULL || mkdtemp(e) == NULL || mkdtemp(a) == NULL ||
	    mkdtemp(c) == NULL || mkdtemp(o) == NULL || mkdtemp(m) == NULL) {
		tally_fail("test_sense: a temp dir");
		return;
	}
	/* Read by a reader with no capability: anyone's to read, as /sys. */
	(void)chmod(h, 0755);
	(void)chmod(z, 0755);
	(void)chmod(b, 0755);
	(void)chmod(w, 0755);
	(void)chmod(e, 0755);
	(void)chmod(a, 0755);
	(void)chmod(c, 0755);
	(void)chmod(o, 0755);
	(void)chmod(m, 0755);
	ASSERT(fake_sys(h, "class/hwmon/hwmon0/name", "intel_nuc_ec") == 0,
	    "the fake EC");
	sense_kind(h, "class/hwmon/hwmon0/temp1_input", "42000\n",
	    MONITOR_SENSE_HW, 0, &s, "a hwmon's reading");
	ASSERT(s.n == 1 && s.s[0].value == 42000, "the EC's reading");
	sense_kind(z, "class/powercap/intel-rapl:0/energy_uj", "1000\n",
	    MONITOR_SENSE_HW, 0, &s, "a RAPL zone's energy");
	ASSERT(s.n == 1 && s.s[0].hwmon == HELPER_SENSOR_POWERCAP,
	    "the zone's row");
	ASSERT(fake_sys(b, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(b, "class/power_supply/BAT0/status", "Full") == 0,
	    "the fake battery");
	sense_kind(b, "class/power_supply/BAT0/capacity", "97\n",
	    MONITOR_SENSE_BAT, 0, &s, "a battery's capacity");
	ASSERT(s.p.full == 97 && s.p.pct == 97, "the battery's percent");
	ASSERT(fake_sys(w, "class/power_supply/BAT0/type", "Battery") == 0 &&
	    fake_sys(w, "class/power_supply/BAT0/capacity", "50") == 0 &&
	    fake_sys(w, "class/power_supply/BAT0/status", "Discharging") == 0,
	    "the fake battery");
	sense_kind(w, "class/power_supply/BAT0/power_now", "5000000\n",
	    MONITOR_SENSE_BAT, 1, &s, "a battery's power, F8 open");
	ASSERT(s.p.mw == 5000, "its draw");
	sense_end_cases(e);
	PASS("test_sense");
	sense_ask_cases(a);
	sense_cage_cases(c, o);
	sense_monitor_cases(m);
	(void)nftw(h, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(z, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(b, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(w, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(e, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(a, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(c, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(o, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(m, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
}

/* --- The calls not waited on (privsep_async_*) ------------------------- */

static int	async_rc[16], async_n;
static uint32_t	async_op[16];

static void
async_done(int rc, const char *err, void *arg)
{
	(void)err;
	async_op[async_n & 15] = (uint32_t)(uintptr_t)arg;
	async_rc[async_n++ & 15] = rc;
}

static void
async_done_b(int rc, const char *err, void *arg)
{
	(void)err;
	async_op[async_n & 15] = (uint32_t)(uintptr_t)arg;
	async_rc[async_n++ & 15] = 100 + rc;
}

static int	async_watched;

static void
async_watch(int on)
{
	async_watched = on;
}

/* An op's request body and its reply record, in bytes, for the fake. */
static void
async_sizes(uint32_t op, size_t *body, size_t *rec)
{
	*body = *rec = 0;
	switch (op) {
	case HELPER_OP_SENSOR_STATUS:
		*body = sizeof(struct helper_sensor_req);
		*rec = sizeof(struct helper_sensor_status);
		break;
	case HELPER_OP_GPU_TOP:
		*body = sizeof(struct helper_gpu_top_req);
		*rec = HELPER_GPU_TOP_HEAD;
		break;
	case HELPER_OP_FW_STATUS:
		*rec = sizeof(struct helper_fw_status);
		break;
	case HELPER_OP_NET_STATUS:
		*rec = sizeof(struct helper_net_status);
		break;
	case HELPER_OP_DISK_STATUS:
		*rec = sizeof(struct helper_disk_status);
		break;
	case HELPER_OP_LOG_TAIL:
		*body = sizeof(struct helper_log_req);
		*rec = sizeof(struct helper_log_tail);
		break;
	case HELPER_OP_WIFI:
		*body = *rec = sizeof(struct helper_wifi);
		break;
	default:
		break;
	}
}

/*
 * A fake monitor that answers n commands, the first after ms: each
 * read whole, its body too, answered 0 with a zeroed record of its size
 * (WIFI's its body back).  1 for each that matched what was asked: 0.
 */
static void
async_fake(int fd, int n, int ms)
{
	static uint8_t		body[65536], rec[262144];
	struct helper_resp	resp;
	struct helper_cmd	cmd;
	size_t			blen, rlen;
	int			i;

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	for (i = 0; i < n; i++) {
		if (fake_readn(fd, &cmd, sizeof(cmd)) != 0 ||
		    cmd.magic != HELPER_MAGIC_REQ ||
		    cmd.version != HELPER_VERSION)
			_exit(1);
		async_sizes(cmd.op, &blen, &rlen);
		if (blen > sizeof(body) || rlen > sizeof(rec) ||
		    (blen > 0 && fake_readn(fd, body, blen) != 0))
			_exit(1);
		if (i == 0)
			(void)usleep((useconds_t)ms * 1000);
		memset(rec, 0, rlen);
		if (cmd.op == HELPER_OP_WIFI)
			memcpy(rec, body, rlen);
		if (write(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    (rlen > 0 && write(fd, rec, rlen) != (ssize_t)rlen))
			_exit(1);
	}
}

static int	async_deferred, async_dead;

static void
async_defer(void)
{
	async_deferred++;
}

static void
async_dead_said(void)
{
	async_dead++;
}

/*
 * The panels' calls each second, F2's, F3's, F5's, F6's and F8's, as the
 * compositor's loop sends them (privsep_sync_refused set), against a
 * monitor 1 s slow: each returns at once, no done called inside it; a
 * sync call in the loop is refused at once, nothing waited on, nothing
 * taken out of turn; the replies come in order once the monitor
 * answers, each done called from the take alone.
 */
static void
async_panel_cases(void)
{
	static struct helper_sensor_status	s;
	static struct helper_gpu_top		t;
	static struct helper_fw_status		fw;
	static struct helper_net_status		ns;
	static struct helper_disk_status	ds;
	static struct helper_log_tail		lt;
	static struct helper_wifi		wb;
	struct pollfd				pfd;
	long long				t0, took;
	pid_t					pid;
	int					sv[2], st, i;
	static const uint32_t			ops[] = {
		HELPER_OP_GPU_TOP, HELPER_OP_SENSOR_STATUS,
		HELPER_OP_FW_STATUS, HELPER_OP_NET_STATUS, HELPER_OP_WIFI,
		HELPER_OP_LOG_TAIL, HELPER_OP_DISK_STATUS,
	};

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		async_fake(sv[1], 7, SENSE_SLOW_MS);
		_exit(0);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	privsep_async_watch = async_watch;
	privsep_sync_refused = 1;
	async_n = 0;
	memset(&wb, 0, sizeof(wb));
	wb.mode = HELPER_WIFI_LIST;
	t0 = sense_now();
	privsep_async_gpu_top(&t, HELPER_GPU_TOP_ENGINES, async_done,
	    (void *)(uintptr_t)HELPER_OP_GPU_TOP);
	privsep_async_sensor_status(&s, 1, async_done,
	    (void *)(uintptr_t)HELPER_OP_SENSOR_STATUS);
	privsep_async_fw_status(&fw, async_done,
	    (void *)(uintptr_t)HELPER_OP_FW_STATUS);
	privsep_async_net_status(&ns, async_done,
	    (void *)(uintptr_t)HELPER_OP_NET_STATUS);
	privsep_async_wifi(&wb, async_done, (void *)(uintptr_t)HELPER_OP_WIFI);
	privsep_async_log_tail(0, 0, 0, NULL, &lt, async_done,
	    (void *)(uintptr_t)HELPER_OP_LOG_TAIL);
	privsep_async_disk_status(&ds, async_done,
	    (void *)(uintptr_t)HELPER_OP_DISK_STATUS);
	ASSERT(async_n == 0 && privsep_async_pending(async_done),
	    "F2's, F8's, F5's, F3's and F6's calls sent, none answered inside");
	ASSERT(privsep_fw_status(&fw) == -1 && async_n == 0 &&
	    privsep_async_pending(async_done),
	    "a sync call in the loop: refused, the queue left as it was");
	took = sense_now() - t0;
	printf("  a monitor 1 s slow, F2, F3, F5, F6 and F8 open: the loop's "
	    "calls returned in %lld ms\n", took);
	ASSERT(took <= SENSE_STEP_MS && async_watched == 1,
	    "the loop never waits on the monitor");
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	while (async_n < 7 && sense_now() - t0 < 5000) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 100) == 1)
			(void)privsep_async_take();
	}
	ASSERT(async_n == 7 && sense_now() - t0 >= SENSE_SLOW_MS - 10 &&
	    async_watched == 0, "each reply taken once it came");
	for (i = 0; i < 7; i++)
		ASSERT(async_op[i] == ops[i], "in the order asked");
	ASSERT(async_rc[0] == 0 && async_rc[1] == 0 && async_rc[2] == 0 &&
	    async_rc[6] == 0, "and checked as the sync calls check them");
	privsep_sync_refused = 0;
	privsep_async_watch = NULL;
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "the fake monitor saw each call whole");
	PASS("the panels' calls: the loop never waits on a slow monitor");
}


/*
 * A session started and stopped, a device plugged, as the loop does it
 * (privsep_sync_refused set), against a monitor 1 s slow: CREATE,
 * DEVICE CHECK and DESTROY each return at once, no done inside them.
 * CREATE's answer comes with its pid and its bus's end; DEVICE CHECK's
 * kept (0); DESTROY names the session CREATE recorded, its pid.
 */
static void
async_session_cases(void)
{
	static struct privsep_create_answer	c;
	struct session_config			cfg;
	struct helper_resp			resp;
	struct helper_cmd			cmd;
	struct helper_req			hdr;
	struct helper_device			dev;
	struct helper_destroy			d;
	static uint8_t				body[65536];
	struct pollfd				pfd;
	long long				t0, took;
	pid_t					pid;
	int					sv[2], bus[2], st, fd;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, bus) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		/* CREATE: its header, its strings; its pid and bus end. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_CREATE ||
		    fake_readn(sv[1], &hdr, sizeof(hdr)) != 0 ||
		    hdr.str_total > sizeof(body) ||
		    fake_readn(sv[1], body, hdr.str_total) != 0)
			_exit(1);
		/* DEVICE CHECK, sent behind it. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_DEVICE ||
		    fake_readn(sv[1], &dev, sizeof(dev)) != 0 ||
		    dev.mode != HELPER_DEVICE_CHECK)
			_exit(1);
		(void)usleep(SENSE_SLOW_MS * 1000);
		resp.pid = 4321;
		fd = bus[1];
		if (net_fds_send(sv[1], &resp, sizeof(resp), &fd, 1, 0) !=
		    (ssize_t)sizeof(resp))
			_exit(1);
		resp.pid = -1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		/* END, no body: answered 0. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_END ||
		    cmd.version != HELPER_VERSION ||
		    write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		/* DESTROY, of the session CREATE recorded. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_DESTROY ||
		    fake_readn(sv[1], &d, sizeof(d)) != 0 || d.pid != 4321 ||
		    strcmp(d.name, "work") != 0)
			_exit(1);
		(void)usleep(SENSE_SLOW_MS * 1000);
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
			_exit(1);
		_exit(0);
	}
	(void)close(sv[1]);
	(void)close(bus[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	privsep_async_watch = async_watch;
	privsep_sync_refused = 1;
	async_n = 0;
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "work";
	cfg.rootfs = "/";
	cfg.daemon_path = "/usr/bin/scrotwmd";
	cfg.kind = SESSION_KIND_CONTAINER;
	cfg.reach = SESSION_REACH_NONE;
	t0 = sense_now();
	privsep_async_create(&cfg, &c, async_done,
	    (void *)(uintptr_t)HELPER_OP_CREATE);
	privsep_async_device("1-1", NULL, HELPER_DEVICE_CHECK, 0, async_done,
	    (void *)(uintptr_t)HELPER_OP_DEVICE);
	privsep_async_end(async_done, (void *)(uintptr_t)HELPER_OP_END);
	took = sense_now() - t0;
	printf("  a monitor 1 s slow: a session's start and a device's check "
	    "returned in %lld ms\n", took);
	ASSERT(took <= SENSE_STEP_MS && async_n == 0,
	    "CREATE, DEVICE CHECK and END: the loop never waits, no done "
	    "inside");
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	while (async_n < 3 && sense_now() - t0 < 5000) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 100) == 1)
			(void)privsep_async_take();
	}
	ASSERT(async_n == 3 && async_op[0] == HELPER_OP_CREATE &&
	    async_rc[0] == 0 && c.pid == 4321 && c.bus_fd >= 0 &&
	    c.frame_fd == -1 && async_op[1] == HELPER_OP_DEVICE &&
	    async_rc[1] == 0 && async_op[2] == HELPER_OP_END &&
	    async_rc[2] == 0, "CREATE's pid and bus end; the device kept; END "
	    "answered");
	(void)close(c.bus_fd);
	t0 = sense_now();
	privsep_async_destroy("work", 100);
	took = sense_now() - t0;
	ASSERT(took <= SENSE_STEP_MS && privsep_async_pending(NULL) == 0,
	    "DESTROY: never waited on");
	while (waitpid(pid, &st, WNOHANG) == 0 && sense_now() - t0 < 5000) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 100) == 1)
			(void)privsep_async_take();
	}
	ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "the fake monitor saw each call whole, DESTROY by its record");
	privsep_sync_refused = 0;
	privsep_async_watch = NULL;
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	(void)close(bus[0]);
	PASS("a session started and stopped, a device checked: never waited on");
}
/*
 * A call that cannot be sent -- no monitor, a request refused here --
 * never calls its done inside it: put by, the compositor told to run it
 * from an idle source (privsep_async_defer), done there with -1 and why.
 */
static void
async_defer_cases(void)
{
	static struct helper_sensor_status	s;
	static struct helper_sensor_status	many[100];
	int					i;

	privsep_monitor_fd = -1;
	privsep_async_defer = async_defer;
	async_n = async_deferred = 0;
	privsep_async_sensor_status(&s, 0, async_done, NULL);
	privsep_async_tm_set("a-name-far-too-long-for-any-session-at-all-"
	    "really", 0, HELPER_TM_ON, 0, NULL, async_done_b, NULL);
	ASSERT(async_n == 0 && async_deferred == 1 &&
	    privsep_async_pending(async_done) &&
	    privsep_async_pending(async_done_b),
	    "no monitor, a name too long: no done inside the call, put by");
	privsep_async_flush();
	ASSERT(async_n == 2 && async_rc[0] == -1 && async_rc[1] == 99 &&
	    !privsep_async_pending(async_done) &&
	    !privsep_async_pending(async_done_b),
	    "each done from the idle run, -1, in order");
	/* More failed in one go than the room: put by all the same. */
	async_n = async_deferred = 0;
	for (i = 0; i < 100; i++)
		privsep_async_sensor_status(&many[i], 0, async_done,
		    (void *)(uintptr_t)(i + 1));
	ASSERT(async_n == 0 && async_deferred == 1,
	    "100 failed in one go, past the room: none done inside its call");
	privsep_async_flush();
	ASSERT(async_n == 100 && async_op[0] == 97 && async_op[3] == 100 &&
	    !privsep_async_pending(async_done),
	    "each done from the idle run, in order");
	privsep_async_defer = NULL;
	PASS("a call not sent: its done later, never inside it");
}

/* GPU_TOP's head n engines (n past its bound: out of step), then gone. */
static pid_t
async_head_then_gone(int fd, uint32_t neng)
{
	static struct helper_gpu_top	head;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	struct helper_gpu_top_req	greq;
	struct helper_sensor_req	req;
	pid_t				pid;

	if ((pid = fork()) != 0)
		return (pid);
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	memset(&head, 0, sizeof(head));
	head.neng = neng;
	if (fake_readn(fd, &cmd, sizeof(cmd)) != 0 ||
	    fake_readn(fd, &greq, sizeof(greq)) != 0 ||
	    fake_readn(fd, &cmd, sizeof(cmd)) != 0 ||
	    fake_readn(fd, &req, sizeof(req)) != 0 ||
	    write(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
	    write(fd, &head, HELPER_GPU_TOP_HEAD) !=
	    (ssize_t)HELPER_GPU_TOP_HEAD)
		_exit(1);
	_exit(0);	/* its engines never come */
}

/*
 * The stream out of step -- GPU_TOP's rest lost, or a count past its
 * bound (its rest then never read) -- or a command half written: the
 * stream dead.  That call and the SENSOR_STATUS queued after it fail
 * with -1; the compositor told once (privsep_async_dead); every call
 * after refused, SCREEN_VERIFY's too, the sync one's without a byte
 * sent: never another call's 0 for a password.
 */
static void
async_lost_cases(void)
{
	static struct helper_sensor_status	s;
	static struct helper_gpu_top		t;
	pid_t					pid;
	int					sv[2], st, k;

	(void)signal(SIGPIPE, SIG_IGN);
	privsep_async_dead = async_dead_said;
	privsep_async_defer = async_defer;
	for (k = 0; k < 2; k++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		pid = async_head_then_gone(sv[1], k == 0 ? 2 :
		    HELPER_GPU_ENGINES + 1);
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		privsep_async_watch = async_watch;
		async_n = async_dead = 0;
		privsep_async_gpu_top(&t, HELPER_GPU_TOP_ENGINES, async_done_b,
		    NULL);
		privsep_async_sensor_status(&s, 0, async_done, NULL);
		ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
		    WEXITSTATUS(st) == 0, "GPU_TOP and SENSOR_STATUS queued");
		ASSERT(privsep_async_take() == -1 && async_n == 2 &&
		    async_rc[0] == 99 && async_rc[1] == -1 && t.neng == 0 &&
		    async_watched == 0 && !privsep_async_pending(async_done) &&
		    privsep_stream_dead() && async_dead == 1, k == 0 ?
		    "its rest lost: the stream dead, each queued done -1" :
		    "a count past its bound: the stream dead, each done -1");
		async_n = 0;
		privsep_async_screen_verify("hunter2", async_done, NULL);
		privsep_async_flush();
		ASSERT(async_n == 1 && async_rc[0] == -1 && async_dead == 1 &&
		    privsep_screen_verify("hunter2") == -1,
		    "then a password: refused, the sync one too, said once");
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		privsep_async_test_revive();
	}
	/* A command half written: the peer gone. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	async_n = async_dead = 0;
	privsep_async_sensor_status(&s, 0, async_done, NULL);
	privsep_async_flush();
	ASSERT(async_n == 1 && async_rc[0] == -1 && privsep_stream_dead() &&
	    async_dead == 1, "a command not sent whole: the stream dead");
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	privsep_async_test_revive();
	privsep_async_watch = NULL;
	privsep_async_dead = NULL;
	privsep_async_defer = NULL;
	PASS("a stream out of step: dead, every call fails, used no more");
}

/*
 * A fake monitor slow to answer, as one whose loop is held: the call
 * returns at once, its reply taken once the end is readable, its done
 * called then with the record; one queued skips (pending); two queued
 * come in order, GPU_TOP after SENSOR_STATUS; a sync call out of the loop
 * takes them first; the stream lost: each queued done with -1.
 */
static void
test_async(void)
{
	static struct helper_sensor_status	s, sent;
	static struct helper_gpu_top		t, gt;
	struct helper_resp			resp;
	struct helper_cmd			cmd;
	struct helper_sensor_req		req;
	struct helper_gpu_top_req		greq;
	struct pollfd				pfd;
	long long				t0, took;
	pid_t					pid;
	int					sv[2], st;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		/* SENSOR_STATUS, then GPU_TOP, each answered 1 s late. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_SENSOR_STATUS ||
		    fake_readn(sv[1], &req, sizeof(req)) != 0 || req.f8 != 1 ||
		    fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_GPU_TOP ||
		    fake_readn(sv[1], &greq, sizeof(greq)) != 0)
			_exit(1);
		(void)usleep(SENSE_SLOW_MS * 1000);
		memset(&sent, 0, sizeof(sent));
		sent.n = 1;
		sent.s[0].value = 4242;
		sent.p.full = sent.p.pct = 77;
		memset(&gt, 0, sizeof(gt));
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    write(sv[1], &sent, sizeof(sent)) != (ssize_t)sizeof(sent) ||
		    write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    write(sv[1], &gt, HELPER_GPU_TOP_HEAD) !=
		    (ssize_t)HELPER_GPU_TOP_HEAD)
			_exit(1);
		/* Then a queued one, a sync call behind it, then the end. */
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    fake_readn(sv[1], &req, sizeof(req)) != 0)
			_exit(1);
		sent.s[0].value = 1;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    write(sv[1], &sent, sizeof(sent)) != (ssize_t)sizeof(sent))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    fake_readn(sv[1], &req, sizeof(req)) != 0)
			_exit(1);
		sent.s[0].value = 2;
		if (write(sv[1], &resp, sizeof(resp)) != (ssize_t)sizeof(resp) ||
		    write(sv[1], &sent, sizeof(sent)) != (ssize_t)sizeof(sent))
			_exit(1);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    fake_readn(sv[1], &req, sizeof(req)) != 0 ||
		    fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    fake_readn(sv[1], &greq, sizeof(greq)) != 0)
			_exit(1);
		_exit(0);	/* the last two: never answered */
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	privsep_async_watch = async_watch;
	async_n = 0;
	t0 = sense_now();
	privsep_async_sensor_status(&s, 1, async_done, NULL);
	ASSERT(async_watched == 1 && privsep_async_pending(async_done) &&
	    !privsep_async_pending(async_done_b),
	    "a call sent, queued, the end watched");
	privsep_async_gpu_top(&t, HELPER_GPU_TOP_ENGINES, async_done_b, NULL);
	took = sense_now() - t0;
	printf("  a monitor 1 s slow: the calls returned in %lld ms\n", took);
	ASSERT(took <= SENSE_STEP_MS && async_n == 0,
	    "neither waits on the monitor");
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	ASSERT(poll(&pfd, 1, 0) == 0, "nothing yet to take");
	ASSERT(poll(&pfd, 1, 5000) == 1 && privsep_async_take() == 1 &&
	    async_n == 1 && async_rc[0] == 0 && s.n == 1 &&
	    s.s[0].value == 4242 && s.p.full == 77 &&
	    sense_now() - t0 >= SENSE_SLOW_MS - 10,
	    "the reply, when it comes: taken, done called, the record in");
	ASSERT(privsep_async_pending(async_done_b) && async_watched == 1 &&
	    poll(&pfd, 1, 5000) == 1 && privsep_async_take() == 1 &&
	    async_n == 2 && async_rc[1] == 100 && async_watched == 0 &&
	    !privsep_async_pending(async_done_b),
	    "the second in order; none queued: the end not watched");
	privsep_async_sensor_status(&s, 0, async_done, NULL);
	ASSERT(privsep_sensor_status(&sent, 0) == 0 && async_n == 3 &&
	    async_rc[2] == 0 && s.s[0].value == 1 && sent.s[0].value == 2,
	    "a sync call out of the loop takes the queued reply first");
	privsep_async_sensor_status(&s, 0, async_done, NULL);
	privsep_async_gpu_top(&t, HELPER_GPU_TOP_ENGINES, async_done_b, NULL);
	ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "the monitor gone");
	ASSERT(privsep_async_take() == -1 && async_n == 5 &&
	    async_rc[3] == -1 && async_rc[4] == 99 && async_watched == 0 &&
	    !privsep_async_pending(async_done) &&
	    !privsep_async_pending(async_done_b),
	    "the stream lost: each queued done with -1, none left");
	privsep_async_watch = NULL;
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	privsep_async_test_revive();
	PASS("test_async");
	async_panel_cases();
	async_defer_cases();
	async_session_cases();
	async_lost_cases();
}

/*
 * SENSOR_STATUS against a fake monitor: the request is the command and
 * its body, F8 open or not, and a good reply arrives whole, its battery too; a hostile one's names
 * and status with no NUL are cut; an n past HELPER_SENSORS, a kind past
 * the last, or a percent past 100, is refused, all zeroed.
 */
static void
test_sensor_status(void)
{
	static struct helper_sensor_status	s, sent;
	struct helper_resp			resp;
	struct helper_cmd			cmd;
	struct helper_sensor_req		req;
	pid_t					pid;
	int					sv[2], i, status, rv;

	for (i = 0; i < 6; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_SENSOR_STATUS ||
			    fake_readn(sv[1], &req, sizeof(req)) != 0 ||
			    req.f8 != (uint32_t)(i == 0))
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.n = 2;
			(void)snprintf(sent.s[0].name, HELPER_SENSOR_NAME,
			    "it8628");
			sent.s[0].kind = HELPER_SENSOR_FAN;
			sent.s[0].chan = 1;
			sent.s[0].value = 1250;
			(void)snprintf(sent.s[1].name, HELPER_SENSOR_NAME,
			    "it8628");
			sent.s[1].kind = HELPER_SENSOR_TEMP;
			sent.s[1].chan = 3;
			sent.s[1].value = HELPER_SENSOR_UNREAD;
			sent.p.full = 80;
			sent.p.drain = 1;
			sent.p.pct = 72;
			sent.p.mw = 9100;
			sent.p.min = 185;
			(void)snprintf(sent.p.status, HELPER_POWER_STATUS,
			    "Discharging");
			switch (i) {
			case 1:
				memset(sent.s[1].name, 'x', HELPER_SENSOR_NAME);
				memset(sent.p.status, 'x', HELPER_POWER_STATUS);
				break;
			case 2:
				sent.n = HELPER_SENSORS + 1;
				break;
			case 3:
				sent.s[1].kind = HELPER_SENSOR_KINDS;
				break;
			case 4:
				sent.p.pct = 101;
				break;
			case 5:
				sent.p.full = -2;
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_sensor_status(&s, i == 0);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			ASSERT(rv == 0, "a good reply is taken");
			ASSERT(s.n == 2 && s.s[0].kind == HELPER_SENSOR_FAN &&
			    s.s[0].chan == 1 && s.s[0].value == 1250 &&
			    s.s[1].kind == HELPER_SENSOR_TEMP &&
			    s.s[1].chan == 3 &&
			    s.s[1].value == HELPER_SENSOR_UNREAD,
			    "the reply arrives whole");
			ASSERT_STR(s.s[1].name, "it8628", "a hwmon's name");
			ASSERT(s.p.full == 80 && s.p.drain == 1 &&
			    s.p.pct == 72 && s.p.mw == 9100 && s.p.min == 185,
			    "the battery arrives whole");
			ASSERT_STR(s.p.status, "Discharging", "its status");
		} else if (i == 1) {
			ASSERT(rv == 0, "a reply with a long name is taken");
			ASSERT(strlen(s.s[1].name) == HELPER_SENSOR_NAME - 1 &&
			    strlen(s.p.status) == HELPER_POWER_STATUS - 1,
			    "a name or a status with no NUL is cut, not read "
			    "past");
		} else
			ASSERT(rv == -1 && s.n == 0 && s.s[0].chan == 0 &&
			    s.s[0].name[0] == '\0' && s.p.pct == 0,
			    "an n past HELPER_SENSORS, a kind past the last, a "
			    "percent past 100 or below -1: refused, zeroed");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_sensor_status(&s, 0) == -1 && s.n == 0,
	    "no monitor: -1 and nothing");
	PASS("test_sensor_status");
}

/* The log's syncs, counted: this stands in for libc's. */
static int	fdatasync_calls;

int
fdatasync(int fd)
{
	fdatasync_calls++;
	return ((int)syscall(SYS_fdatasync, fd));
}

/*
 * The dom0's log on swmdata: open rotates boot-0..3 to 1..4 (boot-4 gone) and
 * writes into boot-0.log what the kernel log held; a record that comes after
 * is in the file once more reads it -- before any close, which a crash or a
 * power loss would never reach -- and the file is open O_APPEND, without
 * O_SYNC, each pass one sync: the loop serves the worlds and a guest says 300
 * lines in a burst.  After the end nothing more is read.  The kernel log is a
 * file here: each read is its next bytes.
 */
static void
test_boot_log(void)
{
	char		 r[] = "/tmp/test_boot_log.XXXXXX";
	char		 dir[PATH_MAX], kmsg[PATH_MAX], p[PATH_MAX + 16];
	char		 buf[512], v[64], fdinfo[PATH_MAX];
	struct dirent	*de;
	DIR		*d;
	FILE		*f;
	ssize_t		 n;
	unsigned long	 flags = 0;
	int		 fd, appended = 0, syncs;

	if (mkdtemp(r) == NULL) {
		tally_fail("test_boot_log: a temp dir");
		return;
	}
	(void)snprintf(dir, sizeof(dir), "%s/log", r);
	(void)snprintf(kmsg, sizeof(kmsg), "%s/kmsg", r);
	ASSERT(fake_sys(r, "log/boot-0.log", "boot zero") == 0 &&
	    fake_sys(r, "log/boot-3.log", "boot three") == 0 &&
	    fake_sys(r, "log/boot-4.log", "boot four") == 0 &&
	    fake_sys(r, "kmsg", "6,1,0,-;the first") == 0,
	    "the logs before and the kernel log");
	ASSERT(monitor_boot_log_open(dir, kmsg) == 0, "open");
	ASSERT(fake_get(r, "log/boot-1.log", v, sizeof(v)) == 0 &&
	    strcmp(v, "boot zero") == 0 &&
	    fake_get(r, "log/boot-4.log", v, sizeof(v)) == 0 &&
	    strcmp(v, "boot three") == 0,
	    "the boots before rotated, the oldest gone");
	ASSERT(fake_get(r, "log/boot-0.log", v, sizeof(v)) == 0 &&
	    strcmp(v, "6,1,0,-;the first") == 0,
	    "boot-0.log has what the kernel log held");

	/* Its fd's flags, from /proc: append and sync. */
	if ((d = opendir("/proc/self/fd")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			(void)snprintf(p, sizeof(p), "/proc/self/fd/%s",
			    de->d_name);
			n = readlink(p, buf, sizeof(buf) - 1);
			if (n <= 0)
				continue;
			buf[n] = '\0';
			if (strstr(buf, "/log/boot-0.log") == NULL)
				continue;
			(void)snprintf(fdinfo, sizeof(fdinfo),
			    "/proc/self/fdinfo/%s", de->d_name);
			if ((f = fopen(fdinfo, "r")) != NULL) {
				while (fgets(buf, sizeof(buf), f) != NULL)
					if (sscanf(buf, "flags: %lo", &flags) ==
					    1)
						break;
				(void)fclose(f);
			}
			appended = (flags & O_APPEND) && (flags & O_SYNC) !=
			    O_SYNC;
		}
		(void)closedir(d);
	}
	ASSERT(appended, "boot-0.log is open O_APPEND, not O_SYNC");

	/* A record after: in the file at the next read, nothing closed. */
	if ((f = fopen(kmsg, "a")) != NULL) {
		(void)fputs("6,2,0,-;the second\n", f);
		(void)fclose(f);
	}
	syncs = fdatasync_calls;
	monitor_boot_log_more(0);
	ASSERT(fdatasync_calls == syncs + 1, "a pass is synced, once");
	(void)snprintf(p, sizeof(p), "%s/boot-0.log", dir);
	n = -1;
	if ((fd = open(p, O_RDONLY)) >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		(void)close(fd);
	}
	buf[n > 0 ? n : 0] = '\0';
	ASSERT(strcmp(buf, "6,1,0,-;the first\n6,2,0,-;the second\n") == 0,
	    "a record that came after is in the file, before any close");

	/* The end reads the rest; after it, nothing. */
	if ((f = fopen(kmsg, "a")) != NULL) {
		(void)fputs("6,3,0,-;the third\n", f);
		(void)fclose(f);
	}
	monitor_boot_log_more(1);
	if ((f = fopen(kmsg, "a")) != NULL) {
		(void)fputs("6,4,0,-;the fourth\n", f);
		(void)fclose(f);
	}
	monitor_boot_log_more(0);
	n = -1;
	if ((fd = open(p, O_RDONLY)) >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		(void)close(fd);
	}
	buf[n > 0 ? n : 0] = '\0';
	ASSERT(strstr(buf, "the third") != NULL &&
	    strstr(buf, "the fourth") == NULL,
	    "the end reads the rest, and nothing after it");
	(void)nftw(r, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	PASS("test_boot_log");
}

/* --- The firmware's versions (FW_STATUS) ------------------------------- */

/*
 * The kernel log the firmware pass reads: the kernel's records (a
 * facility of 0) and one userspace wrote, which says the same and is not
 * taken; fw_log_more adds one more after the first pass.
 */
static int	fw_log_more;

static void
fw_log_each(void (*fn)(char *, size_t, void *), void *arg)
{
	static const char *const	 rec[] = {
		"6,100,1000,-;i915 0000:00:02.0: [drm] GT0: GuC firmware "
		    "i915/mtl_guc_70.bin version 70.36.0\n SUBSYSTEM=pci",
		"6,101,1001,-;i915 0000:00:02.0: [drm] GT0: HuC firmware "
		    "i915/mtl_huc_gsc.bin version 8.5.4",
		"6,102,1002,-;i915 0000:00:02.0: [drm] Finished loading DMC "
		    "firmware i915/mtl_dmc.bin (v2.21)",
		"6,103,1003,-;xe 0000:03:00.0: [drm] Using GuC firmware from "
		    "xe/bmg_guc_70.bin version 70.44.1",
		"14,104,1004,-;i915 0000:00:02.0: [drm] GT0: GSC firmware "
		    "i915/fake.bin version 6.6.6",
		"6,105,1005,-;r8169 0000:01:00.0: firmware: failed to load "
		    "rtl_nic/rtl8168h-2.fw (-2)",
		"6,106,1006,-;i915 0000:00:02.0: [drm] GT0: GuC firmware "
		    "i915/mtl_guc_70.bin version (none)",
	};
	char	buf[256];
	size_t	i;

	for (i = 0; i < sizeof(rec) / sizeof(rec[0]); i++) {
		(void)strlcpy(buf, rec[i], sizeof(buf));
		fn(buf, strlen(buf), arg);
	}
	if (fw_log_more) {
		(void)strlcpy(buf, "6,200,2000,-;i915 0000:00:02.0: [drm] GT0: "
		    "GuC firmware i915/mtl_guc_70.bin version 70.40.0",
		    sizeof(buf));
		fn(buf, strlen(buf), arg);
	}
}

static void
fw_log_none(void (*fn)(char *, size_t, void *), void *arg)
{
	(void)fn;
	(void)arg;
}

/* The entry what names in s, or NULL. */
static const struct helper_fw *
fw_find(const struct helper_fw_status *s, const char *what)
{
	uint32_t	i;

	for (i = 0; i < s->n; i++)
		if (strcmp(s->f[i].what, what) == 0)
			return (&s->f[i]);
	return (NULL);
}

/*
 * The pass under a fake sysroot and procroot: DMI's BIOS and EC, the
 * first cpu's microcode, the ME's running version, the PSP's and its
 * TEE's (a CCP alone not), amdgpu's blobs, the log's (the kernel's alone,
 * by driver and kind, the last said, kept when the log no longer has it),
 * ESRT, Thunderbolt, NVMe, disks; nothing
 * again before MONITOR_FW_MS; HELPER_FWS at most.
 */
static void
firmware_cases(const char *r, const char *pr)
{
	static struct helper_fw_status	s;
	static struct monitor_fw_kept	k;
	const struct helper_fw		*f;
	char				rel[64];
	int				i;

	ASSERT(fake_sys(r, "class/dmi/id/bios_version", "N3HET88W (1.60) ")
	    == 0 && fake_sys(r, "class/dmi/id/bios_vendor", "LENOVO") == 0 &&
	    fake_sys(r, "class/dmi/id/bios_date", "03/02/2025") == 0 &&
	    fake_sys(r, "class/dmi/id/ec_firmware_release", "1.32") == 0 &&
	    fake_sys(pr, "cpuinfo", "processor\t: 0\nmodel name\t: x\n"
	    "microcode\t: 0x12f\nprocessor\t: 1\nmicrocode\t: 0x99") == 0 &&
	    fake_sys(r, "class/mei/mei0/fw_ver", "0:16.1.30.2307\n"
	    "0:16.1.30.2307\n0:16.0.15.1810") == 0 &&
	    fake_sys(r, "bus/pci/drivers/ccp/0000:c4:00.2/bootloader_version",
	    "00.2b.00.6e\n") == 0 &&
	    fake_sys(r, "bus/pci/drivers/ccp/0000:c4:00.2/tee_version",
	    "00.3a.00.1c") == 0 &&
	    fake_sys(r, "bus/pci/drivers/ccp/0000:c4:00.1/vendor", "0x1022") ==
	    0 && fake_sys(r, "bus/pci/drivers/ccp/bind", "") == 0 &&
	    fake_sys(r, "class/drm/card1/device/fw_version/smc_fw_version",
	    "0x00552b00") == 0 &&
	    fake_sys(r, "class/drm/card1/device/fw_version/vcn_fw_version",
	    "0x0711a00b") == 0 &&
	    fake_sys(r, "class/drm/card1-DP-1/device/fw_version/"
	    "smc_fw_version", "0xdead") == 0 &&
	    fake_sys(r, "firmware/efi/esrt/entries/entry0/fw_version",
	    "22020096") == 0 &&
	    fake_sys(r, "firmware/efi/esrt/entries/entry0/fw_type", "1") ==
	    0 && fake_sys(r, "firmware/efi/esrt/entries/entry0/fw_class",
	    "a7c8f4a6-37a5-4b8d-a1cf-61d28fb2fd5b") == 0 &&
	    fake_sys(r, "firmware/efi/esrt/entries/entry1/fw_version",
	    "junk") == 0 &&
	    fake_sys(r, "bus/thunderbolt/devices/0-0/nvm_version", "36.0") ==
	    0 && fake_sys(r, "bus/thunderbolt/devices/0-0/device_name",
	    "Meteor Lake") == 0 &&
	    fake_sys(r, "bus/thunderbolt/devices/0-0:1.1/authorized", "1") ==
	    0 && fake_sys(r, "class/nvme/nvme0/firmware_rev", "4B2QJXD7 ") ==
	    0 && fake_sys(r, "class/nvme/nvme0/model",
	    "Samsung SSD 980 PRO 1TB      ") == 0 &&
	    fake_sys(r, "block/sda/device/rev", "1.00") == 0 &&
	    fake_sys(r, "block/sda/device/model", "Elements 25A3") == 0 &&
	    fake_sys(r, "block/sda1/size", "1") == 0,
	    "the fake firmware");
	ASSERT(monitor_firmware(r, pr, fw_log_each, 1000000, &k, &s) == 1,
	    "the first pass runs");
	ASSERT((f = fw_find(&s, "bios")) != NULL, "the BIOS");
	ASSERT_STR(f->ver, "N3HET88W (1.60)", "its version, trimmed");
	ASSERT_STR(f->about, "LENOVO, 03/02/2025", "its vendor and date");
	ASSERT(s.f == f, "the BIOS first");
	ASSERT((f = fw_find(&s, "ec")) != NULL, "the EC");
	ASSERT_STR(f->ver, "1.32", "the EC's release");
	ASSERT((f = fw_find(&s, "microcode")) != NULL, "the microcode");
	ASSERT_STR(f->ver, "0x12f", "the first cpu's");
	ASSERT((f = fw_find(&s, "intel me")) != NULL, "the ME");
	ASSERT_STR(f->ver, "16.1.30.2307", "the running one, its index cut");
	ASSERT_STR(f->about, "on: reads all memory, past the IOMMU", "what it is");
	ASSERT((f = fw_find(&s, "amd psp")) != NULL, "the PSP");
	ASSERT_STR(f->ver, "00.2b.00.6e", "its boot loader's");
	ASSERT_STR(f->about, "on: reads all memory, past the IOMMU", "what it is");
	ASSERT((f = fw_find(&s, "amd psp tee")) != NULL, "the PSP's TEE");
	ASSERT_STR(f->ver, "00.3a.00.1c", "its version");
	ASSERT_STR(f->about, "0000:c4:00.2", "its function");
	ASSERT((f = fw_find(&s, "amdgpu smc")) != NULL, "amdgpu's smc");
	ASSERT_STR(f->ver, "0x00552b00", "its version");
	ASSERT_STR(f->about, "card1", "its card, not a connector's");
	ASSERT(fw_find(&s, "amdgpu vcn") != NULL &&
	    fw_find(&s, "amdgpu sos") == NULL, "a blob it has, not one it "
	    "has not");
	ASSERT((f = fw_find(&s, "i915 GuC")) != NULL, "i915's GuC");
	ASSERT_STR(f->ver, "70.36.0", "its version");
	ASSERT_STR(f->about, "i915/mtl_guc_70.bin", "its file");
	ASSERT((f = fw_find(&s, "i915 HuC")) != NULL, "i915's HuC");
	ASSERT_STR(f->ver, "8.5.4", "the HuC's version");
	ASSERT((f = fw_find(&s, "i915 DMC")) != NULL, "i915's DMC");
	ASSERT_STR(f->ver, "2.21", "the DMC's, out of its (v)");
	ASSERT((f = fw_find(&s, "xe GuC")) != NULL, "xe's GuC, \"from\"");
	ASSERT_STR(f->ver, "70.44.1", "xe's version");
	ASSERT(fw_find(&s, "i915 GSC") == NULL,
	    "a record userspace wrote is not taken");
	ASSERT(fw_find(&s, "r8169 failed") == NULL && fw_find(&s,
	    "r8169 firmware:") == NULL, "a failed load is no version");
	ASSERT((f = fw_find(&s, "uefi system")) != NULL, "ESRT's system");
	ASSERT_STR(f->ver, "0x01500000", "its version in hex");
	ASSERT_STR(f->about, "a7c8f4a6-37a5-4b8d-a1cf-61d28fb2fd5b",
	    "its GUID");
	ASSERT(fw_find(&s, "uefi") == NULL, "a version not a number: none");
	ASSERT((f = fw_find(&s, "tb 0-0")) != NULL, "the TB router");
	ASSERT_STR(f->ver, "36.0", "its NVM");
	ASSERT_STR(f->about, "Meteor Lake", "its name");
	ASSERT(fw_find(&s, "tb 0-0:1.1") == NULL, "not a router: none");
	ASSERT((f = fw_find(&s, "nvme0")) != NULL, "the NVMe");
	ASSERT_STR(f->ver, "4B2QJXD7", "its firmware's revision");
	ASSERT_STR(f->about, "Samsung SSD 980 PRO 1TB", "its model");
	ASSERT((f = fw_find(&s, "sda")) != NULL, "the disk");
	ASSERT_STR(f->ver, "1.00", "its revision");
	ASSERT(fw_find(&s, "sda1") == NULL, "a partition: none");
	ASSERT(s.n == 16, "sixteen in all");

	fw_log_more = 1;
	ASSERT(monitor_firmware(r, pr, fw_log_each, 1009999, &k, &s) == 0 &&
	    strcmp(fw_find(&s, "i915 GuC")->ver, "70.36.0") == 0,
	    "nothing before MONITOR_FW_MS");
	ASSERT(monitor_firmware(r, pr, fw_log_each, 1010000, &k, &s) == 1 &&
	    strcmp(fw_find(&s, "i915 GuC")->ver, "70.40.0") == 0,
	    "the next pass: the last said");
	ASSERT(monitor_firmware(r, pr, fw_log_none, 1020000, &k, &s) == 1 &&
	    fw_find(&s, "i915 DMC") != NULL, "a line the log dropped is kept");
	for (i = 0; i < 30; i++) {
		(void)snprintf(rel, sizeof(rel), "block/sdz%02d/device/rev",
		    i);
		ASSERT(fake_sys(r, rel, "1") == 0, "a disk more");
	}
	ASSERT(monitor_firmware(r, pr, NULL, 1030000, &k, &s) == 1 &&
	    s.n == HELPER_FWS, "HELPER_FWS at most");
	memset(&k, 0, sizeof(k));
	ASSERT(monitor_firmware("/nonexistent", "/nonexistent", NULL,
	    1040000, &k, &s) == 1 && s.n == 0, "nothing to read: none");
	PASS("test_firmware");
}

static void
test_firmware(void)
{
	char	r[] = "/tmp/test_firmware.XXXXXX";
	char	p[] = "/tmp/test_firmware.XXXXXX";

	if (mkdtemp(r) == NULL || mkdtemp(p) == NULL) {
		tally_fail("test_firmware: a temp dir");
		return;
	}
	firmware_cases(r, p);
	(void)nftw(r, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	(void)nftw(p, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
}

/*
 * FW_STATUS against a fake monitor: the request is the bare command, and
 * a good reply arrives whole; a hostile one's strings with no NUL are
 * cut; an n past HELPER_FWS, or an empty what, is refused, all zeroed.
 */
static void
test_fw_status(void)
{
	static struct helper_fw_status	s, sent;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	int				sv[2], i, status, rv;

	for (i = 0; i < 4; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_FW_STATUS)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			memset(&sent, 0, sizeof(sent));
			sent.n = 2;
			(void)snprintf(sent.f[0].what, HELPER_FW_WHAT, "bios");
			(void)snprintf(sent.f[0].ver, HELPER_FW_VER, "1.60");
			(void)snprintf(sent.f[0].about, HELPER_FW_ABOUT,
			    "LENOVO");
			(void)snprintf(sent.f[1].what, HELPER_FW_WHAT,
			    "microcode");
			(void)snprintf(sent.f[1].ver, HELPER_FW_VER, "0x12f");
			switch (i) {
			case 1:
				memset(sent.f[1].what, 'x', HELPER_FW_WHAT);
				memset(sent.f[1].ver, 'x', HELPER_FW_VER);
				memset(sent.f[1].about, 'x', HELPER_FW_ABOUT);
				break;
			case 2:
				sent.n = HELPER_FWS + 1;
				break;
			case 3:
				sent.f[1].what[0] = '\0';
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_fw_status(&s);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			ASSERT(rv == 0, "a good reply is taken");
			ASSERT(s.n == 2, "the reply arrives whole");
			ASSERT_STR(s.f[0].about, "LENOVO", "the BIOS's vendor");
			ASSERT_STR(s.f[1].ver, "0x12f", "the microcode");
		} else if (i == 1) {
			ASSERT(rv == 0, "a reply with long strings is taken");
			ASSERT(strlen(s.f[1].what) == HELPER_FW_WHAT - 1 &&
			    strlen(s.f[1].ver) == HELPER_FW_VER - 1 &&
			    strlen(s.f[1].about) == HELPER_FW_ABOUT - 1,
			    "strings with no NUL are cut, not read past");
		} else
			ASSERT(rv == -1 && s.n == 0 && s.f[0].what[0] == '\0',
			    "an n past HELPER_FWS, an empty what: refused, "
			    "zeroed");
	}
	privsep_monitor_fd = -1;
	ASSERT(privsep_fw_status(&s) == -1 && s.n == 0,
	    "no monitor: -1 and nothing");
	PASS("test_fw_status");
}

/* An exit's and a signal's wait status, as waitpid(2) gives them. */
#define EXITED(c)	(((c) & 0xff) << 8)
#define SIGNALED(s)	((s) & 0x7f)

/*
 * A compositor crash: an end no one asked for leaves dir/crashed, 0600,
 * and the next boot finds it once.  The ends that are asked for, or are
 * the power off, the reboot or a refused config, leave none.
 */
static void
test_crash_mark(void)
{
	static const int	 calm[] = { EXITED(0),
	    EXITED(PRIVSEP_EXIT_POWEROFF), EXITED(PRIVSEP_EXIT_REBOOT),
	    EXITED(PRIVSEP_EXIT_CONFIG) };
	char			 dir[] = "/tmp/test_crash_mark.XXXXXX";
	char			 p[PATH_MAX];
	struct stat		 st;
	size_t			 i;
	int			 none = 1;

	if (mkdtemp(dir) == NULL) {
		tally_fail("test_crash_mark: a temp dir");
		return;
	}
	(void)snprintf(p, sizeof(p), "%s/crashed", dir);

	ASSERT(monitor_crash_seen(dir) == 0, "no mark, no crash before");
	ASSERT(monitor_crash_mark(dir, SIGNALED(SIGSEGV), 0) == 1 &&
	    lstat(p, &st) == 0 && S_ISREG(st.st_mode) &&
	    (st.st_mode & 07777) == 0600,
	    "a SIGSEGV is a crash, marked 0600");
	ASSERT(monitor_crash_seen(dir) == 1 && lstat(p, &st) != 0 &&
	    errno == ENOENT, "the next boot finds the mark and takes it");
	ASSERT(monitor_crash_seen(dir) == 0, "and only once");
	ASSERT(monitor_crash_mark(dir, EXITED(1), 0) == 1 &&
	    monitor_crash_seen(dir) == 1, "an exit 1 is a crash");
	ASSERT(monitor_crash_mark(NULL, SIGNALED(SIGABRT), 0) == 1 &&
	    monitor_crash_seen(dir) == 0,
	    "with no swmdata a crash is said, not marked");

	for (i = 0; i < sizeof(calm) / sizeof(calm[0]); i++)
		if (monitor_crash_mark(dir, calm[i], 0) != 0 ||
		    lstat(p, &st) == 0)
			none = 0;
	ASSERT(none, "exit 0, the power off, the reboot and a refused "
	    "config are no crash");
	ASSERT(monitor_crash_mark(dir, SIGNALED(SIGTERM), 1) == 0 &&
	    monitor_crash_mark(dir, SIGNALED(SIGKILL), 1) == 0 &&
	    lstat(p, &st) != 0, "the monitor's own quit is no crash");

	(void)rmdir(dir);
	PASS("test_crash_mark");
}
/* --- The GPUs at boot (device_gpu_hold) -------------------------------- */

/*
 * A fake PCI function under r: its class, vendor, boot_vga ("" for none),
 * the driver bound ("" for none) and a resource line.  A writable
 * driver_override and power/control; the driver's unbind.
 */
static int
fake_pci(const char *r, const char *addr, const char *cls,
    const char *vendor, const char *boot, const char *drv, const char *res)
{
	char	rel[PATH_MAX], lnk[PATH_MAX], tgt[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/class", addr);
	if (fake_sys(r, rel, cls) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/vendor", addr);
	if (fake_sys(r, rel, vendor) != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/driver_override",
	    addr);
	if (fake_sys(r, rel, "") != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/power/control",
	    addr);
	if (fake_sys(r, rel, "on") != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/resource", addr);
	if (fake_sys(r, rel, res) != 0)
		return (-1);
	if (boot[0] != '\0') {
		(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/boot_vga",
		    addr);
		if (fake_sys(r, rel, boot) != 0)
			return (-1);
	}
	if (drv[0] == '\0')
		return (0);
	(void)snprintf(rel, sizeof(rel), "bus/pci/drivers/%s/unbind", drv);
	if (fake_sys(r, rel, "") != 0)
		return (-1);
	(void)snprintf(lnk, sizeof(lnk), "%s/bus/pci/devices/%s/driver", r,
	    addr);
	(void)snprintf(tgt, sizeof(tgt), "../../drivers/%s", drv);
	return (symlink(tgt, lnk));
}

/* addr's file (driver_override, power/control) as written, or "?". */
static const char *
pci_got(const char *r, const char *addr, const char *file)
{
	static char	v[64];
	char		rel[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/%s", addr, file);
	if (fake_get(r, rel, v, sizeof(v)) != 0)
		(void)strlcpy(v, "?", sizeof(v));
	return (v);
}

#define NOBAR	"0x0 0x0 0x0"
#ifndef nitems
#define nitems(a)	(sizeof(a) / sizeof((a)[0]))
#endif

/* The last scratch sysroot gpu_root made, removed by the next. */
static char	gpu_last[64];

static void
gpu_root_rm(void)
{
	if (gpu_last[0] != '\0')
		(void)nftw(gpu_last, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	gpu_last[0] = '\0';
}

/* A sysroot with pci-stub's files, and an empty iomem beside it. */
static int
gpu_root(char *r, char *iomem, size_t len)
{
	gpu_root_rm();
	(void)strlcpy(r, "/tmp/test_gpu_hold.XXXXXX", len);
	if (mkdtemp(r) == NULL)
		return (-1);
	(void)strlcpy(gpu_last, r, sizeof(gpu_last));
	(void)snprintf(iomem, len, "%s/iomem", r);
	return (fake_sys(r, "bus/pci/drivers/pci-stub/remove_id", "") ||
	    fake_sys(r, "bus/pci/drivers/pci-stub/unbind", "") ||
	    fake_sys(r, "bus/pci/drivers_probe", "") ||
	    fake_sys(r, "iomem", "") ? -1 : 0);
}

/* The index of addr in fn, n for none. */
static size_t
gpu_find(const struct gpu_fn *fn, size_t n, const char *addr)
{
	size_t	j;

	for (j = 0; j < n && strcmp(fn[j].addr, addr) != 0; j++)
		;
	return (j);
}

static void
gpu_cases(void)
{
	const char	*topo[][3] = {
		{ "pci0000:00/0000:00:01.0", "0000:00:01.0", "0x060400" },
		{ "pci0000:00/0000:00:01.0/0000:01:00.0", "0000:01:00.0",
		    "0x030000" },
		{ "pci10000:e1/10000:e1:00.0", "10000:e1:00.0", "0x010802" },
		{ NULL, NULL, NULL }
	};
	struct gpu_fn	*fn;
	struct gpu_pick	 pk;
	struct gpu_vm	 vm;
	char		 r[96], io[96], rel[PATH_MAX];
	char		 tgt[PATH_MAX], lnk[PATH_MAX];
	size_t		 n, j;
	int		 i, ok;

	/* The boot VGA device, a dGPU with its audio and USB-C, a NIC. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030000", "0x10de", "0", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.1", "0x040300", "0x10de", "",
	    "snd_hda_intel", NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.2", "0x0c0330", "0x10de", "", "", NOBAR) ==
	    0 && fake_pci(r, "0000:03:00.0", "0x020000", "0x8086", "", "igc",
	    NOBAR) == 0, "a dGPU box");
	ASSERT(device_gpu_hold(r, io, NULL) == 2,
	    "the dGPU and its USB-C held (read back; the audio's fake driver"
	    " stays)");
	ASSERT_STR(pci_got(r, "0000:01:00.0", "driver_override"), "pci-stub",
	    "the dGPU: pci-stub's");
	ASSERT_STR(pci_got(r, "0000:01:00.0", "power/control"), "auto",
	    "the dGPU: runtime power management on");
	ASSERT_STR(pci_got(r, "0000:01:00.1", "driver_override"), "pci-stub",
	    "its audio: pci-stub's");
	ASSERT_STR(pci_got(r, "0000:01:00.2", "driver_override"), "pci-stub",
	    "its USB-C: pci-stub's");
	ASSERT(fake_get(r, "bus/pci/drivers/snd_hda_intel/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:01:00.1") == 0,
	    "its audio: unbound from dom0's driver");
	ASSERT_STR(pci_got(r, "0000:00:02.0", "driver_override"), "",
	    "the boot VGA device: no override");
	ASSERT(fake_get(r, "bus/pci/drivers/pci-stub/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:00:02.0") == 0,
	    "the boot VGA device: released from pci-stub");
	ASSERT(fake_get(r, "bus/pci/drivers/pci-stub/remove_id", rel,
	    sizeof(rel)) == 0 && strncmp(rel, "ffffffff ffffffff", 17) == 0,
	    "pci-stub's ids removed");
	ASSERT_STR(pci_got(r, "0000:03:00.0", "driver_override"), "",
	    "a NIC elsewhere: untouched");
	PASS("gpu: a dGPU held with its card's functions, the display "
	    "released");

	/* An AMD APU held: its slot's CPU USB and PSP are not the card's. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:03:00.0", "0x030000", "0x10de", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:c4:00.0", "0x030000", "0x1002", "0", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:c4:00.1", "0x040300", "0x1002", "",
	    "snd_hda_intel", NOBAR) == 0 &&
	    fake_pci(r, "0000:c4:00.2", "0x108000", "0x1022", "", "ccp",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:c4:00.3", "0x0c0330", "0x1022", "", "xhci_hcd",
	    NOBAR) == 0, "an APU box");
	(void)device_gpu_hold(r, io, NULL);
	ASSERT_STR(pci_got(r, "0000:c4:00.0", "driver_override"), "pci-stub",
	    "the APU's GPU held");
	ASSERT_STR(pci_got(r, "0000:c4:00.1", "driver_override"), "pci-stub",
	    "its HDMI audio held");
	ASSERT_STR(pci_got(r, "0000:c4:00.3", "driver_override"), "",
	    "the CPU's USB kept on its driver");
	ASSERT_STR(pci_got(r, "0000:c4:00.2", "driver_override"), "",
	    "the PSP kept on its driver");
	PASS("gpu: an APU held, its slot's other vendor's functions kept");

	/* The framebuffer's device wins over boot_vga; one GPU released. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_sys(r, "iomem", "  4000000000-400fffffff : BOOTFB") == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x1234", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x038000", "0x1234", "", "pci-stub",
	    "0x00000000a0000000 0x00000000a0ffffff 0x40200\n"
	    "0x0000004000000000 0x00000043ffffffff 0x14220c") == 0,
	    "an fb box");
	ASSERT(device_gpu_hold(r, io, NULL) == 1, "the boot VGA device held");
	ASSERT_STR(pci_got(r, "0000:00:02.0", "driver_override"), "pci-stub",
	    "the boot VGA device: pci-stub's");
	ASSERT(fake_get(r, "bus/pci/drivers/pci-stub/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:01:00.0") == 0,
	    "the framebuffer's device released");
	PASS("gpu: the framebuffer's device is the display GPU, alone");

	/* A second display function in the display GPU's slot: not held. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030000", "0x1002", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.1", "0x038000", "0x1002", "", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.2", "0x040300", "0x1002", "",
	    "snd_hda_intel", NOBAR) == 0, "a dual-head box");
	ASSERT(device_gpu_hold(r, io, NULL) == 0, "nothing held");
	ASSERT_STR(pci_got(r, "0000:01:00.1", "driver_override"), "",
	    "the second head: not held");
	ASSERT_STR(pci_got(r, "0000:01:00.2", "driver_override"), "",
	    "the display card's audio: not held");
	PASS("gpu: nothing in the display GPU's slot is held");

	/* No display GPU found: every GPU released, nothing held. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "0", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030200", "0x10de", "", "pci-stub",
	    NOBAR) == 0, "a box with no boot VGA");
	ASSERT(device_gpu_hold(r, io, NULL) == 0,
	    "no display GPU: nothing held");
	ASSERT_STR(pci_got(r, "0000:01:00.0", "driver_override"), "",
	    "no display GPU: none held");
	ASSERT(device_box()->box == GPU_BOX_NO_DISPLAY,
	    "no display GPU: the kept box says so");
	vm.gpu = "0000:01:00.0";
	vm.nctx = 1;
	vm.gfxvm = 0;
	gpu_tree(device_box(), &vm, NULL, &pk);
	ASSERT(pk.path == GPU_NONE && pk.fell == GPU_FELL_NO_BOX,
	    "no display GPU: a named GPU gets none");
	vm.gpu = NULL;
	gpu_tree(device_box(), &vm, NULL, &pk);
	ASSERT(pk.path == GPU_NONE, "no display GPU: a VM gets none");
	PASS("gpu: no display GPU found, nothing held");

	/* remove_id fails: the display GPU is not released (back to stub). */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    snprintf(rel, sizeof(rel), "%s/bus/pci/drivers/pci-stub/remove_id",
	    r) > 0 && remove(rel) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030000", "0x10de", "0", "pci-stub",
	    NOBAR) == 0, "a box with no remove_id");
	(void)device_gpu_hold(r, io, NULL);
	ASSERT(fake_get(r, "bus/pci/drivers/pci-stub/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:00:02.0") != 0,
	    "remove_id failed: the display GPU not released from pci-stub");
	ASSERT_STR(pci_got(r, "0000:01:00.0", "driver_override"), "pci-stub",
	    "remove_id failed: the dGPU still held");
	PASS("gpu: remove_id failed, the display GPU left held");

	/* No pci-stub: nothing written. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "1", "i915",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030000", "0x10de", "0", "nouveau",
	    NOBAR) == 0, "a box with no pci-stub");
	(void)snprintf(rel, sizeof(rel), "%s/bus/pci/drivers/pci-stub", r);
	(void)nftw(rel, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	ASSERT(device_gpu_hold(r, io, NULL) == 0, "no pci-stub: 0");
	ASSERT_STR(pci_got(r, "0000:01:00.0", "driver_override"), "",
	    "no pci-stub: nothing written");
	PASS("gpu: no pci-stub, nothing written");

	/* A function whose class cannot be read: kept, never held. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "1", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.0", "0x030000", "0x10de", "0", "pci-stub",
	    NOBAR) == 0 &&
	    fake_pci(r, "0000:01:00.1", "0x040300", "0x10de", "",
	    "snd_hda_intel", NOBAR) == 0, "a box with a classless function");
	(void)snprintf(rel, sizeof(rel),
	    "%s/bus/pci/devices/0000:01:00.1/class", r);
	ASSERT(unlink(rel) == 0, "its audio's class removed");
	ASSERT((fn = gpu_scan(r, &n)) != NULL && n == 3, "all three scanned");
	j = gpu_find(fn, n, "0000:01:00.1");
	ASSERT(j < n && !fn[j].cls_ok && !gpu_is_gpu(&fn[j]) &&
	    fn[j].vendor == 0x10de && fn[j].group == -1 &&
	    fn[j].parent == GPU_PARENT_UNKNOWN,
	    "the classless one: kept, cls_ok 0, no group, no parent found");
	free(fn);
	ASSERT(device_gpu_hold(r, io, NULL) == 1, "only the dGPU held");
	ASSERT_STR(pci_got(r, "0000:01:00.1", "driver_override"), "",
	    "the classless one: not held");
	PASS("gpu: a function with no class read, kept and not held");

	/*
	 * The topology: a port and its GPU on a root bus, a disk on a VMD
	 * root bus numbered e1, the GPU in IOMMU group 7.
	 */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_sys(r, "kernel/iommu_groups/7/type", "DMA") == 0 &&
	    fake_sys(r, "bus/pci/devices", NULL) == 0, "a tree box");
	for (ok = 1, i = 0; ok && topo[i][0] != NULL; i++) {
		(void)snprintf(rel, sizeof(rel), "devices/%s/class",
		    topo[i][0]);
		(void)snprintf(tgt, sizeof(tgt), "%s/bus/pci/devices/%s", r,
		    topo[i][1]);
		(void)snprintf(lnk, sizeof(lnk), "../../../devices/%s",
		    topo[i][0]);
		ok = fake_sys(r, rel, topo[i][2]) == 0 &&
		    symlink(lnk, tgt) == 0;
	}
	(void)snprintf(tgt, sizeof(tgt), "%s/devices/%s/iommu_group", r,
	    topo[1][0]);
	ASSERT(ok && symlink("../../../../kernel/iommu_groups/7", tgt) == 0,
	    "a tree box's functions");
	ASSERT((fn = gpu_scan(r, &n)) != NULL && n == 3, "all three scanned");
	j = gpu_find(fn, n, "0000:01:00.0");
	ASSERT(j < n && fn[j].parent >= 0 && (size_t)fn[j].parent < n &&
	    strcmp(fn[fn[j].parent].addr, "0000:00:01.0") == 0 &&
	    fn[j].group == 7, "the GPU: its port's index, group 7");
	j = gpu_find(fn, n, "0000:00:01.0");
	ASSERT(j < n && fn[j].parent == GPU_PARENT_ROOT && fn[j].group == -1,
	    "the port: on the root bus, no group");
	j = gpu_find(fn, n, "10000:e1:00.0");
	ASSERT(j < n && fn[j].parent == GPU_PARENT_ROOT,
	    "the VMD disk: on a root bus, though it is not 00");
	free(fn);
	PASS("gpu: the scan's parents and groups, from the tree");

	/* More functions than one read: none dropped. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0, "a big box");
	for (ok = 1, i = 0; i < 200 && ok; i++) {
		(void)snprintf(rel, sizeof(rel), "0000:%02x:00.0", i + 0x20);
		ok = fake_pci(r, rel, "0x060400", "0x8086", "", "pcieport",
		    NOBAR) == 0;
	}
	ASSERT(ok && fake_pci(r, "0000:ff:00.0", "0x030000", "0x8086", "1",
	    "pci-stub", NOBAR) == 0 &&
	    fake_pci(r, "0000:fe:00.0", "0x030000", "0x10de", "0", "pci-stub",
	    NOBAR) == 0, "a big box's GPUs");
	ASSERT(device_gpu_hold(r, io, NULL) == 1, "a big box: the dGPU held");
	ASSERT(fake_get(r, "bus/pci/drivers/pci-stub/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:ff:00.0") == 0,
	    "a big box: the display GPU released");
	PASS("gpu: 202 functions, none dropped");
}

/* fake_topo's boot_vga, its last file: written only when given. */
#define FAKE_BOOT	6
/*
 * A function in a real tree: devices/<path> with its class, vendor,
 * device, boot_vga (when boot is not ""), driver_override and resource;
 * bus/pci/devices/<addr> a link to it; a link to IOMMU group g (g >= 0),
 * and to driver drv (drv not "").
 */
static int
fake_topo(const char *r, const char *path, const char *cls,
    const char *vendor, const char *device, const char *boot, int g,
    const char *drv)
{
	static const char *const	 file[] = {
		"class", "vendor", "device", "driver_override",
		"power/control", "resource", "boot_vga"
	};
	const char			*val[nitems(file)], *addr;
	char				 rel[PATH_MAX], lnk[PATH_MAX];
	char				 tgt[PATH_MAX];
	size_t				 i;

	if ((addr = strrchr(path, '/')) != NULL)
		addr++;
	else
		addr = path;
	val[0] = cls;
	val[1] = vendor;
	val[2] = device;
	val[3] = "";
	val[4] = "on";
	val[5] = NOBAR;
	val[FAKE_BOOT] = boot;
	for (i = 0; i < nitems(file); i++) {
		if (i == FAKE_BOOT && boot[0] == '\0')
			continue;
		(void)snprintf(rel, sizeof(rel), "devices/%s/%s", path,
		    file[i]);
		if (fake_sys(r, rel, val[i]) != 0)
			return (-1);
	}
	(void)snprintf(lnk, sizeof(lnk), "%s/bus/pci/devices/%s", r, addr);
	(void)snprintf(tgt, sizeof(tgt), "%s/devices/%s", r, path);
	if (fake_sys(r, "bus/pci/devices", NULL) != 0 ||
	    symlink(tgt, lnk) != 0)
		return (-1);
	if (g >= 0) {
		(void)snprintf(rel, sizeof(rel), "kernel/iommu_groups/%d/type",
		    g);
		(void)snprintf(lnk, sizeof(lnk), "%s/devices/%s/iommu_group",
		    r, path);
		(void)snprintf(tgt, sizeof(tgt), "%s/kernel/iommu_groups/%d",
		    r, g);
		if (fake_sys(r, rel, "DMA") != 0 || symlink(tgt, lnk) != 0)
			return (-1);
	}
	if (drv[0] == '\0')
		return (0);
	(void)snprintf(rel, sizeof(rel), "bus/pci/drivers/%s/unbind", drv);
	(void)snprintf(lnk, sizeof(lnk), "%s/devices/%s/driver", r, path);
	(void)snprintf(tgt, sizeof(tgt), "%s/bus/pci/drivers/%s", r, drv);
	return (fake_sys(r, rel, "") != 0 ? -1 : symlink(tgt, lnk));
}

/* A function in memory: a box's, for the table and the tree alone. */
static void
mem_fn(struct gpu_fn *f, const char *addr, unsigned int vendor,
    unsigned int device, const char *drv, int parent, int held)
{
	memset(f, 0, sizeof(*f));
	(void)strlcpy(f->addr, addr, sizeof(f->addr));
	f->vendor = vendor;
	f->device = device;
	f->cls = 0x030000;
	f->cls_ok = 1;
	f->group = -1;
	f->parent = parent;
	f->held = held;
	(void)strlcpy(f->drv, drv, sizeof(f->drv));
}

/* A box in memory over fn[n], disp its display (-1 none), rows matched. */
static void
mem_box(struct dev_box *b, struct gpu_fn *fn, size_t n, int disp)
{
	size_t	i;

	memset(b, 0, sizeof(*b));
	b->fn = fn;
	b->n = n;
	b->disp = disp;
	b->box = disp >= 0 ? GPU_BOX_READ : GPU_BOX_NO_DISPLAY;
	for (i = 0; i < n && b->ng < DEV_MAX; i++)
		if (gpu_is_gpu(&fn[i]) || gpu_is_net(&fn[i])) {
			b->g[b->ng].fi = i;
			b->g[b->ng++].first = GPU_GATE_NOT_RUN;
		}
	dev_box_rows(b);
}

/* g's row for path p, NULL for none. */
static const struct gpu_row *
row_of(const struct dev_box *b, size_t g, uint8_t p)
{
	return (b->g[g].row[gpu_path_slot(p)]);
}

/* The tree's pick for one VM: name (NULL for none), nctx. */
static struct gpu_pick
pick_of(const struct dev_box *b, const char *name, int nctx,
    const struct gpu_attach *at)
{
	struct gpu_pick	pk;
	struct gpu_vm	vm = { name, nctx, 0 };

	gpu_tree(b, &vm, at, &pk);
	return (pk);
}

/* A pick for a guest with no native context, a slot of the gfx VM free. */
static struct gpu_pick
pick_gfx(const struct dev_box *b)
{
	struct gpu_pick	pk;
	struct gpu_vm	vm = { NULL, 0, 1 };

	gpu_tree(b, &vm, NULL, &pk);
	return (pk);
}

/* The display GPU alone, an Intel id on drv: its rows and its picks. */
static void
display_cases(void)
{
	struct gpu_fn		fn[1];
	struct dev_box		b;
	struct gpu_pick		pk;
	const struct gpu_row	*r;

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a49, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	ASSERT(b.g[0].where == GPU_DISPLAY, "Tiger Lake: the display");
	r = row_of(&b, 0, GPU_NCTX);
	ASSERT(r != NULL && r->state == GPU_ALLOWED &&
	    strcmp(r->gpu, "Intel Gen12 Tiger Lake, display GPU") == 0,
	    "Tiger Lake: native context allowed");
	ASSERT(row_of(&b, 0, GPU_VENUS) == NULL &&
	    (r = row_of(&b, 0, GPU_GFXVM)) != NULL && r->state == GPU_ALLOWED,
	    "Tiger Lake: no Venus in dom0; the gfx VM allowed");
	pk = pick_of(&b, NULL, 1, NULL);
	ASSERT(pk.path == GPU_NCTX && pk.fell == 0,
	    "Tiger Lake, a guest with native context: native context");
	pk = pick_gfx(&b);
	ASSERT(pk.path == GPU_GFXVM, "Tiger Lake, no native context: the gfx "
	    "VM");
	pk = pick_of(&b, NULL, 0, NULL);
	ASSERT(pk.path == GPU_NONE && pk.fell == GPU_FELL_GFXVM,
	    "Tiger Lake, no native context, no slot free: no GPU, said");

	/*
	 * Rocket Lake (8086:4c8a), the measured row: a guest the
	 * monitor holds the overlay for (nctx 1) gets native context.
	 */
	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x4c8a, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	pk = pick_of(&b, NULL, 1, NULL);
	ASSERT(pk.path == GPU_NCTX && pk.fell == 0,
	    "Rocket Lake, a guest with native context: native context");
	pk = pick_gfx(&b);
	ASSERT(pk.path == GPU_GFXVM, "Rocket Lake, no overlay held: the gfx "
	    "VM");

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x7d55, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	r = row_of(&b, 0, GPU_NCTX);
	ASSERT(r != NULL && r->state == GPU_ALLOWED,
	    "Meteor Lake: native context allowed");
	pk = pick_of(&b, NULL, 1, NULL);
	ASSERT(pk.path == GPU_NCTX && pk.fell == 0,
	    "Meteor Lake on i915, a guest with native context: native "
	    "context");
	pk = pick_gfx(&b);
	ASSERT(pk.path == GPU_GFXVM, "Meteor Lake, no overlay held: the gfx "
	    "VM");

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x7d55, "xe", GPU_PARENT_ROOT,
	    0);
	mem_box(&b, fn, 1, 0);
	ASSERT(row_of(&b, 0, GPU_NCTX) == NULL &&
	    row_of(&b, 0, GPU_VENUS) == NULL &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE,
	    "Meteor Lake on xe: no row, no GPU");
	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a49, "xe", GPU_PARENT_ROOT,
	    0);
	mem_box(&b, fn, 1, 0);
	ASSERT(row_of(&b, 0, GPU_NCTX) == NULL &&
	    row_of(&b, 0, GPU_VENUS) == NULL, "Tiger Lake on xe: no row");

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x6420, "xe", GPU_PARENT_ROOT,
	    0);
	mem_box(&b, fn, 1, 0);
	ASSERT((r = row_of(&b, 0, GPU_NCTX)) != NULL &&
	    r->state == GPU_EXCLUDED &&
	    strcmp(r->why, "not in Mesa or virglrenderer") == 0,
	    "Lunar Lake on xe: native context excluded");
	ASSERT((r = row_of(&b, 0, GPU_GFXVM)) != NULL &&
	    r->state == GPU_UNMEASURED &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE &&
	    pick_gfx(&b).path == GPU_NONE,
	    "Lunar Lake on xe: the gfx VM not measured, no GPU");

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a4a, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	ASSERT(row_of(&b, 0, GPU_NCTX) == NULL &&
	    row_of(&b, 0, GPU_VENUS) == NULL &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE,
	    "an Intel id one off a listed one: no row, no GPU");

	mem_fn(&fn[0], "0000:00:02.0", 0x1af4, 0x1050, "virtio-pci",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	ASSERT(row_of(&b, 0, GPU_NCTX) == NULL &&
	    row_of(&b, 0, GPU_VENUS) == NULL &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE,
	    "a virtio display: not in the table, no GPU");

	mem_fn(&fn[0], "0000:01:00.0", 0x10de, 0x28b8, "nouveau", 0, 0);
	mem_box(&b, fn, 1, 0);
	ASSERT((r = row_of(&b, 0, GPU_NCTX)) != NULL &&
	    strcmp(r->gpu, "Nvidia, display GPU") == 0 &&
	    r == row_of(&b, 0, GPU_VENUS),
	    "Nvidia display on nouveau: its row");
	mem_fn(&fn[0], "0000:01:00.0", 0x10de, 0x28b8, "nvidia", 0, 0);
	mem_box(&b, fn, 1, 0);
	ASSERT(row_of(&b, 0, GPU_NCTX) == r &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE,
	    "Nvidia display on nvidia: the same row, excluded");
	PASS("gpu: the display GPU's rows and the shared paths");
}

/* A held GPU beside a Tiger Lake display: its rows and its picks. */
static void
held_cases(void)
{
	struct gpu_fn		fn[3];
	struct dev_box		b;
	struct gpu_pick		pk;
	struct gpu_attach	at;
	const struct gpu_row	*r;

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a49, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_fn(&fn[1], "0000:00:01.0", 0x8086, 0x9a0f, "pcieport",
	    GPU_PARENT_ROOT, 0);
	fn[1].cls = 0x060400;
	mem_fn(&fn[2], "0000:01:00.0", 0x10de, 0x28b8, "", 1, 1);
	mem_box(&b, fn, 3, 0);
	ASSERT(b.ng == 2 && b.g[1].where == GPU_SECOND &&
	    (r = row_of(&b, 1, GPU_VFIO)) != NULL &&
	    r->state == GPU_ALLOWED && strncmp(r->gpu,
	    "Nvidia RTX 2000 Ada", 19) == 0, "the Ada held: its VFIO row");
	/* Its GSP family names its archive; the display GPU has none. */
	ASSERT(gpu_fw_family(&b, 1) != NULL &&
	    strcmp(gpu_fw_family(&b, 1), "ga10x") == 0 &&
	    gpu_fw_family(&b, 0) == NULL && gpu_fw_family(&b, 2) == NULL,
	    "the Ada's GSP family: ga10x; the display GPU and past the box none");
	mem_fn(&fn[2], "0000:01:00.0", 0x10de, 0x1e04, "", 1, 1);
	mem_box(&b, fn, 3, 0);
	ASSERT(gpu_fw_family(&b, 1) == NULL,
	    "an unmeasured Turing card: no allowed whole-GPU row, no family");
	mem_fn(&fn[2], "0000:01:00.0", 0x10de, 0x28b8, "", 1, 1);
	mem_box(&b, fn, 3, 0);
	r = row_of(&b, 1, GPU_VFIO);
	pk = pick_of(&b, "0000:01:00.0", 1, NULL);
	ASSERT(pk.path == GPU_NCTX && pk.fell == GPU_FELL_NOT_RUN,
	    "the Ada, gate not run: falls to native context");
	b.g[1].first = 0;
	pk = pick_of(&b, "0000:01:00.0", 1, NULL);
	ASSERT(pk.path == GPU_VFIO && pk.row == r && pk.fell == 0,
	    "the Ada, the gate passed: the whole GPU");

	/* Unproven checks 5 and 8, each alone. */
	b.g[1].unproven = 1U << 5;
	pk = pick_of(&b, "0000:01:00.0", 0, NULL);
	ASSERT(pk.path == GPU_NONE && pk.fell == (GPU_FELL_UNPROVEN | 5),
	    "bus only, no attach result: falls through, unproven 5");
	at.proven = 1U << 5;
	at.refused = 0;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, &at).path == GPU_VFIO,
	    "bus only, the probe proven: the whole GPU");
	at.proven = 0;
	at.refused = 1U << 5;
	pk = pick_of(&b, "0000:01:00.0", 0, &at);
	ASSERT(pk.path == GPU_NONE && pk.fell == 5,
	    "bus only, the probe refused: fell 5");
	b.g[1].unproven = 1U << 8;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, NULL).fell ==
	    (GPU_FELL_UNPROVEN | 8), "ATS, no attach result: unproven 8");
	at.proven = 1U << 8;
	at.refused = 0;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, &at).path == GPU_VFIO,
	    "ATS read off at attach: the whole GPU");
	at.proven = 0;
	at.refused = 1U << 8;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, &at).fell == 8,
	    "ATS read on at attach: fell 8");
	b.g[1].unproven = 0;
	b.g[1].fails = 1U << 4 | 1U << 6;
	b.g[1].first = 4;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, NULL).fell == 4,
	    "two checks failed: the lowest");
	b.g[1].unproven = 1U << 2;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, NULL).fell == 4,
	    "a failed and a lower unproven check: the failure");
	b.g[1].unproven = 0;
	b.g[1].fails = 1U << 0;
	b.g[1].first = 0;
	ASSERT(pick_of(&b, "0000:01:00.0", 0, NULL).path == GPU_VFIO,
	    "bit 0 is no check");
	b.g[1].fails = 0;
	b.g[1].first = 0;

	/* The named GPU's other ways to fall. */
	pk = pick_of(&b, "0000:09:00.0", 1, NULL);
	ASSERT(pk.path == GPU_NCTX && pk.fell == GPU_FELL_ABSENT,
	    "a named GPU absent: falls through");
	ASSERT(pick_of(&b, "0000:00:02.0", 1, NULL).fell == GPU_FELL_NOT_HELD,
	    "the display GPU named: not held");
	fn[2].held = 0;
	ASSERT(pick_of(&b, "0000:01:00.0", 1, NULL).fell == GPU_FELL_NOT_HELD,
	    "a GPU not held: falls through");
	fn[2].held = 1;

	/* A held row matches the empty driver only. */
	(void)strlcpy(fn[2].drv, "vfio-pci", sizeof(fn[2].drv));
	mem_box(&b, fn, 3, 0);
	ASSERT(row_of(&b, 1, GPU_VFIO) == NULL &&
	    pick_of(&b, "0000:01:00.0", 1, NULL).fell == GPU_FELL_NO_ROW,
	    "the Ada on a driver: no held row");
	fn[2].drv[0] = '\0';

	/* Nvidia before Turing, an unlisted GPU, an onboard one. */
	fn[2].device = 0x1c82;
	mem_box(&b, fn, 3, 0);
	ASSERT((r = row_of(&b, 1, GPU_VFIO)) != NULL &&
	    r->state == GPU_EXCLUDED &&
	    strcmp(r->why, "its firmware updates are not signed (below)") ==
	    0 && pick_of(&b, "0000:01:00.0", 0, NULL).fell == GPU_FELL_NO_ROW,
	    "Nvidia 0x1c82 held: excluded, firmware updates not signed");
	fn[2].vendor = 0x1af4;
	fn[2].device = 0x1050;
	mem_box(&b, fn, 3, 0);
	ASSERT((r = row_of(&b, 1, GPU_VFIO)) != NULL &&
	    r->state == GPU_UNMEASURED && strcmp(r->gpu,
	    "Any other discrete GPU (AMD, Intel Arc)") == 0,
	    "a virtio GPU held: any other discrete GPU, not measured");
	mem_fn(&fn[2], "0000:00:04.0", 0x8086, 0x9a49, "", GPU_PARENT_ROOT,
	    1);
	mem_box(&b, fn, 3, 0);
	ASSERT(b.g[1].where == GPU_ONBOARD && (r = row_of(&b, 1, GPU_VFIO)) !=
	    NULL && strcmp(r->gpu, "Any onboard GPU, not the display GPU") ==
	    0 && pick_of(&b, "0000:00:04.0", 0, NULL).fell == GPU_FELL_NO_ROW,
	    "an onboard GPU held: its row, no GPU");
	/* Meteor Lake's NPU (00:0b.0): its own row, not a GPU's. */
	mem_fn(&fn[2], "0000:00:0b.0", 0x8086, 0x7d1d, "", GPU_PARENT_ROOT,
	    1);
	mem_box(&b, fn, 3, 0);
	ASSERT(b.g[1].where == GPU_ONBOARD && (r = row_of(&b, 1, GPU_VFIO)) !=
	    NULL && strcmp(r->gpu, "Intel NPU, onboard, an AI accelerator, "
	    "not a GPU") == 0 && pick_of(&b, "0000:00:0b.0", 0, NULL).fell ==
	    GPU_FELL_NO_ROW, "Meteor Lake's NPU held: the NPU's row, no GPU");

	/* The Ada on Thunderbolt: deferred, whatever its id. */
	mem_fn(&fn[2], "0000:01:00.0", 0x10de, 0x28b8, "", 1, 1);
	mem_box(&b, fn, 3, 0);
	b.g[1].where = GPU_EXTERNAL;
	dev_box_rows(&b);
	ASSERT(b.g[1].where == GPU_EXTERNAL &&
	    (r = row_of(&b, 1, GPU_VFIO)) != NULL &&
	    r->state == GPU_DEFERRED &&
	    strcmp(r->gpu, "Any GPU on Thunderbolt") == 0,
	    "the Ada on Thunderbolt: deferred");

	/* No display GPU: nothing for any VM, a named GPU neither. */
	mem_box(&b, fn, 3, -1);
	pk = pick_of(&b, NULL, 1, NULL);
	ASSERT(pk.path == GPU_NONE, "no display GPU: none");
	b.g[1].first = 0;
	pk = pick_of(&b, "0000:01:00.0", 1, NULL);
	ASSERT(pk.path == GPU_NONE && pk.fell == GPU_FELL_NO_BOX,
	    "no display GPU, the gate passed: a named GPU none too");

	/* Not PID 1: the box as it starts. */
	memset(&b, 0, sizeof(b));
	ASSERT(b.box == GPU_BOX_NOT_PID1 &&
	    pick_of(&b, "0000:01:00.0", 1, NULL).fell == GPU_FELL_NO_BOX &&
	    pick_of(&b, NULL, 1, NULL).path == GPU_NONE,
	    "not PID 1: no GPU");
	PASS("gpu: a held GPU's rows, and the tree's every branch");
}

/* The fell codes and the box codes: no two the same. */
static void
code_cases(void)
{
	static const int	fell[] = {
		1, 2, 3, 4, 5, 6, 7, 8, GPU_FELL_UNPROVEN | 1,
		GPU_FELL_UNPROVEN | 8, GPU_FELL_NOT_RUN, GPU_FELL_ABSENT,
		GPU_FELL_NOT_HELD, GPU_FELL_NO_ROW, GPU_FELL_NO_BOX
	};
	static const int	box[] = {
		GPU_BOX_NOT_PID1, GPU_BOX_NO_STUB, GPU_BOX_SCAN_FAILED,
		GPU_BOX_NO_DISPLAY, GPU_BOX_READ, GPU_BOX_SHARED
	};
	size_t			i, j, n = nitems(fell);

	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
			ASSERT(fell[i] != fell[j], "two fell codes the same");
	for (i = 0; i < nitems(box); i++)
		for (j = i + 1; j < nitems(box); j++)
			ASSERT(box[i] != box[j], "two box codes the same");
	ASSERT(GPU_BOX_NOT_PID1 == 0, "a box never set: not PID 1");
	ASSERT(nitems(box) == GPU_BOX_MAX + 1, "a box code not listed");
	for (i = 0; i < nitems(box); i++) {
		struct dev_box	b;

		memset(&b, 0, sizeof(b));
		b.box = box[i];
		ASSERT(dev_box_shares(&b) == (box[i] == GPU_BOX_READ ||
		    box[i] == GPU_BOX_SHARED), "dev_box_shares: a box code");
	}
	PASS("gpu: the fell codes and the box codes are distinct; "
	    "read and shared share");
}

/*
 * The kernel's unbind and probe, stood in for: pci-stub's unbind and
 * drivers_probe are FIFOs.  A child holds the unbind open, so no write
 * waits, and reads each address (all 12 bytes here: two writes can come
 * as one read), removing that function's driver link as the kernel
 * does; the display GPU's (addr) it links to drv instead, then opens
 * drivers_probe.  The hold's write there waits for that open, so its
 * re-read sees drv.
 */
#define FAKE_ADDR_LEN	12
static pid_t
fake_probe(const char *r, const char *addr, const char *drv)
{
	char	unbind[PATH_MAX], probe[PATH_MAX], lnk[PATH_MAX];
	char	tgt[PATH_MAX], buf[FAKE_ADDR_LEN + 1];
	size_t	got;
	ssize_t	n;
	pid_t	pid;
	int	fd, done = 0;

	(void)snprintf(unbind, sizeof(unbind),
	    "%s/bus/pci/drivers/pci-stub/unbind", r);
	(void)snprintf(probe, sizeof(probe), "%s/bus/pci/drivers_probe", r);
	(void)snprintf(tgt, sizeof(tgt), "%s/bus/pci/drivers/%s", r, drv);
	(void)snprintf(lnk, sizeof(lnk), "bus/pci/drivers/%s/unbind", drv);
	if (strlen(addr) != FAKE_ADDR_LEN || unlink(unbind) != 0 ||
	    mkfifo(unbind, 0600) != 0 || unlink(probe) != 0 ||
	    mkfifo(probe, 0600) != 0 || fake_sys(r, lnk, "") != 0 ||
	    (fd = open(unbind, O_RDWR)) < 0)
		return (-1);
	if ((pid = fork()) != 0) {
		(void)close(fd);
		return (pid);
	}
	(void)alarm(10);
	while (!done) {
		for (got = 0; got < FAKE_ADDR_LEN; got += (size_t)n)
			if ((n = read(fd, buf + got, FAKE_ADDR_LEN - got)) <= 0)
				_exit(1);
		buf[FAKE_ADDR_LEN] = '\0';
		(void)snprintf(lnk, sizeof(lnk), "%s/bus/pci/devices/%s/driver",
		    r, buf);
		if (unlink(lnk) != 0)
			_exit(1);
		done = strcmp(buf, addr) == 0;
	}
	if (symlink(tgt, lnk) != 0 || (fd = open(probe, O_RDONLY)) < 0 ||
	    read(fd, buf, 1) < 0)
		_exit(1);
	_exit(0);
}

/* The box on fake trees: read, matched, and kept by the hold. */
/*
 * A USB device or root hub at devices/pci0000:00/<path>, linked from
 * bus/usb/devices/<name> as the kernel links it.
 */
static int
usb_dev(const char *r, const char *path, const char *name)
{
	char	rel[PATH_MAX], lnk[PATH_MAX], tgt[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "devices/pci0000:00/%s/idVendor",
	    path);
	if (fake_sys(r, rel, "1d6b") != 0 ||
	    fake_sys(r, "bus/usb/devices/.keep", "") != 0)
		return (-1);
	(void)snprintf(lnk, sizeof(lnk), "%s/bus/usb/devices/%s", r, name);
	(void)snprintf(tgt, sizeof(tgt), "%s/devices/pci0000:00/%s", r, path);
	return (symlink(tgt, lnk));
}

static void
box_cases(void)
{
	const struct dev_box	*kb;
	struct dev_box		 b;
	struct helper_gpu_status gs;
	const struct gpu_row	*rw;
	char			 r[96], io[96], rel[PATH_MAX];
	pid_t			 pid;
	int			 i, st, ok;

	/* The display starts on pci-stub: no display row until released. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", -1, "pci-stub") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0", "0x060400", "0x8086",
	    "0x9a0f", "", -1, "pcieport") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0/0000:01:00.0", "0x030000",
	    "0x10de", "0x28b8", "0", 7, "") == 0, "a Tiger Lake box");
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.box == GPU_BOX_READ &&
	    b.ng == 2, "its box read");
	dev_box_rows(&b);
	ASSERT(b.g[0].where == GPU_DISPLAY && row_of(&b, 0, GPU_NCTX) ==
	    NULL && row_of(&b, 0, GPU_VENUS) == NULL,
	    "the display on pci-stub: no display row");
	(void)strlcpy(b.fn[b.g[0].fi].drv, "i915", sizeof(b.fn[0].drv));
	dev_box_rows(&b);
	ASSERT((rw = row_of(&b, 0, GPU_NCTX)) != NULL &&
	    rw->state == GPU_ALLOWED, "on i915: the Tiger Lake rows");
	ASSERT(b.g[1].where == GPU_SECOND &&
	    b.fn[b.g[1].fi].group == 7, "the Ada: second, group 7");
	dev_box_free(&b);

	/* The same through the hold, the probe stood in for. */
	ASSERT((pid = fake_probe(r, "0000:00:02.0", "i915")) > 0,
	    "the probe's stand-in");
	/* A release that never comes: killed, not hung. */
	(void)alarm(20);
	ok = device_gpu_hold(r, io, NULL) == 1;
	st = waitpid(pid, &i, 0) == pid;
	(void)alarm(0);
	ASSERT(st && WIFEXITED(i) && WEXITSTATUS(i) == 0,
	    "the stand-in relinked i915");
	ASSERT(ok, "the hold: the Ada held");
	kb = device_box();
	ASSERT(kb->box == GPU_BOX_READ && kb->ng == 2 &&
	    strcmp(kb->fn[kb->g[0].fi].drv, "i915") == 0 &&
	    (rw = kb->g[0].row[gpu_path_slot(GPU_NCTX)]) != NULL &&
	    rw->state == GPU_ALLOWED, "the hold's box: the Tiger Lake rows");
	ASSERT(kb->g[1].where == GPU_SECOND &&
	    (rw = kb->g[1].row[gpu_path_slot(GPU_VFIO)]) != NULL &&
	    rw->state == GPU_ALLOWED && kb->g[1].first == GPU_GATE_NOT_RUN,
	    "the hold's box: the Ada's VFIO row, gate not run");
	PASS("gpu: rows after the release, the box kept by the hold");

	/* A root bus numbered e1 is still a root bus. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", -1, "i915") == 0 &&
	    fake_topo(r, "pci0000:e1/0000:e1:00.0", "0x030000", "0x8086",
	    "0x9a49", "0", -1, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0", "0x060400", "0x8086",
	    "0x9a0f", "", -1, "pcieport") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0/0000:01:00.0", "0x030000",
	    "0x10de", "0x28b8", "0", -1, "") == 0 &&
	    fake_sys(r, "devices/pci0000:00/0000:00:01.0/0000:01:00.0/"
	    "removable", "removable") == 0 &&
	    fake_sys(r, "devices/pci0000:e1/0000:e1:00.0/removable", "fixed") ==
	    0, "an onboard and a removable GPU");
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.ng == 3, "its box read");
	dev_box_rows(&b);
	for (ok = 0, i = 1; i < 3; i++) {
		if (strcmp(b.fn[b.g[i].fi].addr, "0000:e1:00.0") == 0)
			ok |= (b.g[i].where == GPU_ONBOARD) << 0;
		else
			ok |= (b.g[i].where == GPU_EXTERNAL &&
			    (rw = row_of(&b, i, GPU_VFIO)) != NULL &&
			    rw->state == GPU_DEFERRED) << 1;
	}
	ASSERT(ok == 3, "e1, fixed: onboard; removable: Thunderbolt, deferred");
	dev_box_free(&b);
	PASS("gpu: onboard by topology, external by removable");

	/* A two-port NIC in one group: one unit, both ports in it. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", -1, "i915") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:1c.0", "0x060400", "0x8086",
	    "0xa0b8", "", -1, "pcieport") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:1c.0/0000:03:00.0", "0x020000",
	    "0x8086", "0x1521", "", 7, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:1c.0/0000:03:00.1", "0x020000",
	    "0x8086", "0x1521", "", 7, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:1c.0/0000:04:00.0", "0x020000",
	    "0x10ec", "0x8168", "", 8, "") == 0, "two ports in group 7, "
	    "one NIC in 8");
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.ng == 3, "its box read");
	{
		size_t	g, f, k;

		/* The port the scan meets first is the unit. */
		for (ok = 0, g = 0; g < b.ng; g++)
			if (strncmp(b.fn[b.g[g].fi].addr, "0000:03:00.", 11) ==
			    0)
				break;
		for (f = 0; f < b.n && (f == (g < b.ng ? b.g[g].fi : b.n) ||
		    strncmp(b.fn[f].addr, "0000:03:00.", 11) != 0); f++)
			;
		for (k = 0; k < b.ng; k++)
			ok += strcmp(b.fn[b.g[k].fi].addr, "0000:04:00.0") == 0;
		ASSERT(ok == 1 && g < b.ng && f < b.n && dev_of_unit(&b, g, f),
		    "one port the unit, the other of it, the other NIC its "
		    "own");
	}
	dev_box_free(&b);
	PASS("gpu: a NIC's ports in one group, one unit");

	/*
	 * A chipset's xHCI, its SRAM and a CNVi Wi-Fi in one group, and a
	 * GPU card's own xHCI met before its GPU: the chipset's xHCI a
	 * unit, dev.vm's by its class, its group whole; the Wi-Fi a unit for
	 * why it goes nowhere; the card's xHCI the card's.
	 */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", -1, "i915") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0", "0x060400", "0x8086",
	    "0x9a0f", "", -1, "pcieport") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0/0000:01:00.2", "0x0c0330",
	    "0x10de", "0x1ad6", "", 9, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:01.0/0000:01:00.0", "0x030000",
	    "0x10de", "0x1e87", "0", 9, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:14.0", "0x0c0330", "0x8086",
	    "0x7ae0", "", 2, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:14.2", "0x050000", "0x8086",
	    "0x7aa7", "", 2, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:14.3", "0x028000", "0x8086",
	    "0x7af0", "", 2, "") == 0, "an xHCI's group of three, a GPU "
	    "card with its own xHCI");
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.ng == 4, "its box read");
	dev_box_rows(&b);
	{
		size_t		 g, x = b.ng, w = b.ng, c = b.ng, f;
		int		 with;

		for (g = 0; g < b.ng; g++) {
			if (strcmp(b.fn[b.g[g].fi].addr, "0000:00:14.0") == 0)
				x = g;
			else if (strcmp(b.fn[b.g[g].fi].addr,
			    "0000:00:14.3") == 0)
				w = g;
			else if (strcmp(b.fn[b.g[g].fi].addr,
			    "0000:01:00.0") == 0)
				c = g;
		}
		ASSERT(x < b.ng && w < b.ng && c < b.ng, "the xHCI, the "
		    "Wi-Fi and the GPU units; the card's xHCI none");
		ASSERT(gpu_role_of(&b.fn[b.g[x].fi]) == GPU_ROLE_DEV &&
		    gpu_role_of(&b.fn[b.g[w].fi]) == GPU_ROLE_NET &&
		    gpu_role_of(&b.fn[b.g[c].fi]) == GPU_ROLE_GUEST,
		    "each unit's role");
		ASSERT(b.g[x].where == GPU_USB &&
		    (rw = row_of(&b, x, GPU_VFIO)) != NULL &&
		    rw->state == GPU_ALLOWED &&
		    strcmp(rw->gpu, "Any xHCI controller") == 0,
		    "the xHCI: its class row, allowed");
		for (ok = 0, f = 0; f < b.n; f++)
			ok += dev_of_unit(&b, x, f);
		ASSERT(ok == 3, "the xHCI's unit: its group whole");
		for (f = 0; f < b.n &&
		    strcmp(b.fn[f].addr, "0000:01:00.2") != 0; f++)
			;
		ASSERT(f < b.n && dev_of_unit(&b, c, f) &&
		    !dev_of_unit(&b, x, f), "the card's xHCI: the card's");
		ASSERT(dev_net_why(&b, w, &with) == HELPER_NET_UPLINK_GROUP &&
		    with >= 0 && strcmp(b.fn[with].addr, "0000:00:14.0") == 0,
		    "the Wi-Fi: no VM, its group the xHCI's");
		b.g[x].hand = GPU_HAND_READY;
		ASSERT(gpu_name(&b, GPU_ROLE_DEV) == (int)x &&
		    gpu_name(&b, GPU_ROLE_GUEST) != (int)x &&
		    gpu_name(&b, GPU_ROLE_NET) != (int)x,
		    "gpu_name: the xHCI dev.vm's alone");
		ASSERT(dev_usb_alone(&b, x, &with) && with == -1,
		    "its SRAM and its Wi-Fi: dev.vm may take them");
		for (f = 0; f < b.n &&
		    strcmp(b.fn[f].addr, "0000:00:14.2") != 0; f++)
			;
		b.fn[f].cls = 0x0c8000;
		ok = !dev_usb_alone(&b, x, &with) && with == (int)f;
		b.fn[f].cls = 0x0c0340;
		ok = ok && !dev_usb_alone(&b, x, &with) && with == (int)f;
		b.fn[f].cls = 0x0c0320;
		ok = ok && !dev_usb_alone(&b, x, &with) && with == (int)f;
		b.fn[f].cls = 0x050000;
		ASSERT(ok, "an I2C controller, USB4's NHI or an EHCI beside it: "
		    "the dom0's");
		gpu_status_pack(&b, NULL, 0, -1, &gs);
		for (f = 0; f < gs.n && strcmp(gs.g[f].addr, "0000:00:14.0") != 0;
		    f++)
			;
		ASSERT(gpu_status_check(&gs) == 0 && f < gs.n &&
		    gs.g[f].cls == GPU_CLASS_SERIAL && gs.g[f].where == GPU_USB,
		    "GPU_STATUS carries the xHCI at GPU_USB");
		gs.g[f].where = GPU_DISPLAY;
		gs.g[f].usb = 0;	/* the class rule alone refuses it */
		ASSERT(gpu_status_check(&gs) != 0, "an xHCI as the display: "
		    "refused");
		gpu_status_pack(&b, NULL, 0, -1, &gs);
		gs.g[0].where = GPU_USB;
		gs.g[0].usb = HELPER_USB_UNSET;
		ASSERT(gpu_status_check(&gs) != 0 && gs.g[0].cls ==
		    GPU_CLASS_DISPLAY, "a GPU at GPU_USB: refused");
	}
	dev_box_free(&b);
	PASS("gpu: an xHCI's unit its group, dev.vm's by its class");

	/*
	 * dev.vm's hold: an xHCI with a device on it; one with its root hub
	 * alone and its SRAM, no reset of its own; one whose group holds a
	 * SATA controller; one alone, HCRST's; one with FLR.  Only the bare
	 * ones the gate passes held, each group whole.
	 */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", -1, "pci-stub") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:14.0", "0x0c0330", "0x8086",
	    "0x7ae0", "", 2, "xhci_hcd") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:14.2", "0x050000", "0x8086",
	    "0x7aa7", "", 2, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:0d.0", "0x0c0330", "0x8086",
	    "0x7ec0", "", 3, "xhci_hcd") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:0d.2", "0x050000", "0x8086",
	    "0x7ec2", "", 3, "") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:0e.0", "0x0c0330", "0x8086",
	    "0x7ae0", "", 5, "xhci_hcd") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:0e.1", "0x010601", "0x8086",
	    "0x7ae2", "", 5, "ahci") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:0f.0", "0x0c0330", "0x1b36",
	    "0x000d", "", 6, "xhci_hcd") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:10.0", "0x0c0330", "0x1b36",
	    "0x000d", "", 7, "xhci_hcd") == 0 &&
	    fake_sys(r, "devices/pci0000:00/0000:00:10.0/reset_method",
	    "flr") == 0 &&
	    usb_dev(r, "0000:00:14.0/usb1/1-1", "1-1") == 0 &&
	    usb_dev(r, "0000:00:14.0/usb1", "usb1") == 0 &&
	    usb_dev(r, "0000:00:0d.0/usb2", "usb2") == 0 &&
	    fake_sys(r, "kernel/iommu_groups/3/reserved_regions", "") == 0 &&
	    fake_sys(r, "kernel/iommu_groups/6/reserved_regions", "") == 0 &&
	    fake_sys(r, "kernel/iommu_groups/7/reserved_regions", "") == 0 &&
	    fake_sys(r, "kernel/irq/24/chip_name", "IR-PCI-MSI") == 0 &&
	    fake_sys(r, "class/iommu/dmar0/x", "") == 0 &&
	    fake_sys(r, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "N") == 0 &&
	    fake_sys(r, "cmdline", "ro pci=realloc,noats") == 0, "five xHCIs, "
	    "a device on the first, the second's root hub alone; remapping "
	    "live, no direct region");
	(void)snprintf(rel, sizeof(rel), "%s/cmdline", r);
	(void)device_gpu_hold(r, io, rel);
	/*
	 * 00:0f.0 off xhci_hcd, as the kernel's unbind leaves it (the fake
	 * tree's cannot): its rows were the boot's, on xhci_hcd, none.
	 */
	kb = device_box();
	for (ok = 0, i = 0; i < (int)kb->ng; i++)
		ok |= strcmp(kb->fn[kb->g[i].fi].addr, "0000:00:0f.0") == 0 &&
		    kb->g[i].row[gpu_path_slot(GPU_VFIO)] == NULL;
	(void)snprintf(rel, sizeof(rel),
	    "%s/devices/pci0000:00/0000:00:0f.0/driver", r);
	ASSERT(ok && unlink(rel) == 0, "the lone xHCI at boot: on xhci_hcd, "
	    "no row");
	device_devvm_hold(r, 1);
	ASSERT_STR(pci_got(r, "0000:00:0d.0", "driver_override"), "",
	    "the bare xHCI with no reset of its own: the gate refuses it, "
	    "the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:0d.2", "driver_override"), "",
	    "its SRAM: the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:10.0", "driver_override"), "pci-stub",
	    "the bare xHCI with FLR: held");
	ASSERT(fake_get(r, "bus/pci/drivers/xhci_hcd/unbind", rel,
	    sizeof(rel)) == 0 && strcmp(rel, "0000:00:10.0") == 0,
	    "the bare xHCI with FLR: unbound from dom0's driver, it alone");
	ASSERT_STR(pci_got(r, "0000:00:14.0", "driver_override"), "",
	    "the xHCI with a device on it: the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:14.2", "driver_override"), "",
	    "its SRAM: the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:0e.0", "driver_override"), "",
	    "an xHCI beside a SATA controller: the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:0e.1", "driver_override"), "",
	    "the SATA controller: the dom0's");
	ASSERT_STR(pci_got(r, "0000:00:0f.0", "driver_override"), "pci-stub",
	    "an xHCI alone: held");
	kb = device_box();
	for (ok = 0, i = 0; i < (int)kb->ng; i++)
		if (strcmp(kb->fn[kb->g[i].fi].addr, "0000:00:0f.0") == 0)
			ok |= !(kb->g[i].fails & (1U << GPU_GATE_RESET)) &&
			    kb->g[i].reset == GPU_RESET_HCRST &&
			    kb->g[i].row[gpu_path_slot(GPU_VFIO)] != NULL &&
			    kb->g[i].row[gpu_path_slot(GPU_VFIO)]->state ==
			    GPU_ALLOWED;
		else if (strcmp(kb->fn[kb->g[i].fi].addr,
		    "0000:00:0d.0") == 0)
			ok |= ((kb->g[i].fails & (1U << GPU_GATE_RESET)) != 0 &&
			    kb->g[i].reset == GPU_RESET_BUS) << 1;
		else if (strcmp(kb->fn[kb->g[i].fi].addr,
		    "0000:00:10.0") == 0)
			ok |= (!(kb->g[i].fails & (1U << GPU_GATE_RESET)) &&
			    kb->g[i].reset == GPU_RESET_FLR) << 2;
	ASSERT(ok == 7, "check 5: the lone xHCI by HCRST, its class row as "
	    "held; one with FLR by FLR first; one with its SRAM, none of its "
	    "own");
	{
		static const struct {
			const char	*addr;
			uint8_t		 usb;
		} place[] = {
			{ "0000:00:14.0", HELPER_USB_BOOT },
			{ "0000:00:0d.0", HELPER_USB_GATE },
			{ "0000:00:0e.0", HELPER_USB_GROUP },
			{ "0000:00:0f.0", HELPER_USB_DEVVM },
			{ "0000:00:10.0", HELPER_USB_DEVVM },
		};
		char		port[2][SYS_USB_PORT];
		size_t		n;
		uint32_t	k;

		gpu_status_pack(kb, NULL, 0, -1, &gs);
		for (ok = 1, i = 0; i < (int)(sizeof(place) / sizeof(place[0]));
		    i++) {
			for (k = 0; k < gs.n &&
			    strcmp(gs.g[k].addr, place[i].addr) != 0; k++)
				;
			ok = ok && k < gs.n && gs.g[k].usb == place[i].usb;
		}
		ASSERT(ok && gpu_status_check(&gs) == 0, "GPU_STATUS: each "
		    "xHCI's place, the dom0's with why, or dev.vm's");
		ASSERT(sys_usb_under(r, "0000:00:14.0", port, 2, &n) == 0 &&
		    n == 1 && strcmp(port[0], "1-1") == 0 &&
		    sys_usb_under(r, "0000:00:0d.0", port, 2, &n) == 0 &&
		    n == 0 && sys_usb_under(r, "0000:00:99.0", port, 2,
		    &n) == -1, "the USB devices under a function: its "
		    "device, never a root hub; none read, -1");
		/* dev_vm=0: no hold, each xHCI's place off. */
		device_devvm_hold(r, 0);
		gpu_status_pack(kb, NULL, 0, -1, &gs);
		for (ok = 1, k = 0; k < gs.n; k++)
			ok = ok && (gs.g[k].where != GPU_USB ||
			    gs.g[k].usb == HELPER_USB_OFF);
		ASSERT(ok, "dev_vm=0: each xHCI's place off");
	}
	PASS("gpu: dev.vm's hold: the bare xHCI alone, its group whole");

	/* More GPUs than DEV_MAX: the rest held, no row, counted. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_pci(r, "0000:00:02.0", "0x030000", "0x8086", "1", "pci-stub",
	    NOBAR) == 0, "a box of GPUs");
	for (ok = 1, i = 0; i < DEV_MAX + 2 && ok; i++) {
		(void)snprintf(rel, sizeof(rel), "0000:%02x:00.0", i + 0x10);
		ok = fake_pci(r, rel, "0x030000", "0x10de", "0", "pci-stub",
		    NOBAR) == 0;
	}
	ASSERT(ok && device_gpu_hold(r, io, NULL) == DEV_MAX + 2,
	    "every GPU held");
	kb = device_box();
	ASSERT(kb->ng == DEV_MAX && kb->more == 3 &&
	    strcmp(kb->fn[kb->g[0].fi].addr, "0000:00:02.0") == 0,
	    "DEV_MAX kept, the display first, three more counted");
	PASS("gpu: past DEV_MAX, held and counted");

	/* No pci-stub; the devices unreadable. */
	ASSERT(gpu_root(r, io, sizeof(r)) == 0, "a box with no pci-stub");
	(void)snprintf(rel, sizeof(rel), "%s/bus/pci/drivers/pci-stub", r);
	(void)nftw(rel, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS);
	ASSERT(device_gpu_hold(r, io, NULL) == 0 &&
	    device_box()->box == GPU_BOX_NO_STUB &&
	    device_box()->ng == 0, "no pci-stub: GPU_BOX_NO_STUB");
	ASSERT(gpu_root(r, io, sizeof(r)) == 0, "a box with no devices");
	ASSERT(device_gpu_hold(r, io, NULL) == -1 &&
	    device_box()->box == GPU_BOX_SCAN_FAILED &&
	    device_box()->ng == 0, "unreadable: GPU_BOX_SCAN_FAILED");
	PASS("gpu: the box's early codes");
}

/* fake_cfg's vsec for an ATS capability in place of a VSEC. */
#define FAKE_ATS	0x10000U

/* A bridge's 4096-byte config: PCIe, its slot bits, SHPC, a VSEC id. */
static int
fake_cfg(const char *r, const char *path, int slot, int hpc, int shpc,
    unsigned int vsec)
{
	uint8_t	c[4096];
	char	p[PATH_MAX];
	FILE	*f;
	size_t	n;

	memset(c, 0, sizeof(c));
	c[0x06] = 0x10;			/* a capability list */
	c[0x34] = 0x40;
	c[0x40] = 0x10;			/* PCIe */
	c[0x41] = shpc ? 0x48 : 0;
	c[0x43] = slot ? 0x01 : 0;	/* Slot Implemented, bit 8 */
	c[0x54] = hpc ? 0x40 : 0;	/* Hot-Plug Capable */
	c[0x48] = 0x0c;
	if (vsec == FAKE_ATS)
		c[0x100] = 0x0f;	/* ATS, the last; its control 0 */
	else if (vsec != 0) {
		c[0x100] = 0x0b;	/* a VSEC, the last */
		c[0x104] = vsec & 0xff;
		c[0x105] = vsec >> 8;
	}
	(void)snprintf(p, sizeof(p), "%s/devices/%s/config", r, path);
	if ((f = fopen(p, "w")) == NULL)
		return (-1);
	n = fwrite(c, 1, sizeof(c), f);
	return (fclose(f) != 0 || n != sizeof(c) ? -1 : 0);
}

/* addr (at devices/path) a member of IOMMU group g. */
static int
fake_member(const char *r, int g, const char *addr, const char *path)
{
	char	rel[64], lnk[PATH_MAX], tgt[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "kernel/iommu_groups/%d/devices", g);
	if (snprintf(lnk, sizeof(lnk), "%s/%s/%s", r, rel, addr) >=
	    (int)sizeof(lnk))
		return (-1);
	(void)snprintf(tgt, sizeof(tgt), "%s/devices/%s", r, path);
	return (fake_sys(r, rel, NULL) != 0 ? -1 : symlink(tgt, lnk));
}

#define G_PORT	"pci0000:00/0000:00:01.0"
#define G_GPU	G_PORT "/0000:01:00.0"
#define G_HDA	G_PORT "/0000:01:00.1"

/*
 * A box whose held Ada passes every check: a Tiger Lake display, the
 * Ada and its audio behind a root port with no slot, held, both FLR, in
 * group 1 with the port, DMA, no direct region; remapping live, unsafe
 * interrupts off; cmdline with noats when noats.
 */
static int
gate_tree(char *r, char *io, size_t len, int noats)
{
	return (gpu_root(r, io, len) != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", 0, "i915") != 0 ||
	    fake_topo(r, G_PORT, "0x060400", "0x8086", "0x9a0f", "", 1,
	    "pcieport") != 0 || fake_cfg(r, G_PORT, 0, 1, 0, 0) != 0 ||
	    fake_topo(r, G_GPU, "0x030000", "0x10de", "0x28b8", "0", 1, "") !=
	    0 || fake_topo(r, G_HDA, "0x040300", "0x10de", "0x22be", "", 1,
	    "") != 0 ||
	    fake_sys(r, "devices/" G_GPU "/driver_override", "pci-stub") != 0 ||
	    fake_sys(r, "devices/" G_HDA "/driver_override", "pci-stub") != 0 ||
	    fake_sys(r, "devices/" G_GPU "/reset_method", "flr bus") != 0 ||
	    fake_sys(r, "devices/" G_HDA "/reset_method", "flr") != 0 ||
	    fake_member(r, 1, "0000:00:01.0", G_PORT) != 0 ||
	    fake_member(r, 1, "0000:01:00.0", G_GPU) != 0 ||
	    fake_member(r, 1, "0000:01:00.1", G_HDA) != 0 ||
	    fake_sys(r, "kernel/iommu_groups/1/reserved_regions",
	    "0x00000000fee00000 0x00000000feefffff msi") != 0 ||
	    fake_sys(r, "kernel/irq/24/chip_name", "IR-PCI-MSI") != 0 ||
	    fake_sys(r, "class/iommu/dmar0/x", "") != 0 ||
	    fake_sys(r, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "N") != 0 ||
	    fake_sys(r, "cmdline", noats ? "ro pci=realloc,noats" : "ro") != 0 ?
	    -1 : 0);
}

/* The gate on r's box: its Ada's fails, unproven, first in *o. */
static int
gate_run(const char *r, struct dev_box *b, struct dev_one *o)
{
	char	cl[PATH_MAX];
	size_t	i;

	(void)snprintf(cl, sizeof(cl), "%s/cmdline", r);
	if (dev_box_read(r, NULL, b) != 0)
		return (-1);
	dev_box_facts(r, cl, b);
	dev_box_rows(b);
	for (i = 0; i < b->ng; i++)
		if (strcmp(b->fn[b->g[i].fi].addr, "0000:01:00.0") == 0) {
			b->fn[b->g[i].fi].held = 1;
			gpu_gate(r, b, i, GPU_EXPECT_STUB);
			*o = b->g[i];
			return ((int)i);
		}
	return (-1);
}

/* The gate on r's box: the Ada's fails, and its first and unproven. */
static int
gate_fails(const char *r, uint8_t *first, uint16_t *unproven)
{
	struct dev_box	b;
	struct dev_one	o;
	int		f = -1;

	if (gate_run(r, &b, &o) >= 0) {
		f = o.fails;
		*first = o.first;
		*unproven = o.unproven;
	}
	dev_box_free(&b);
	return (f);
}

#define BIT(n)	(1U << (n))

/* The lowest bit set in v, 0 for none. */
static int
first_bit(unsigned int v)
{
	int	i;

	for (i = 1; i < 16; i++)
		if (v & (1U << i))
			return (i);
	return (0);
}

/*
 * A passing tree, its facts read as at boot; then change done to it:
 * check 7 fails with "topology changed since boot" and its item.
 */
#define TOPO(what, change) do {						\
		ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&		\
		    (g = gate_run(r, &b, &o)) >= 0 && o.fails == 0 &&	\
		    o.why7 == GPU_WHY7_NONE, "7: " what ": at boot");	\
		change;							\
		gpu_gate(r, &b, (size_t)g, GPU_EXPECT_STUB);		\
		ASSERT((b.g[g].fails & BIT(7)) &&			\
		    b.g[g].why7 == GPU_WHY7_TOPOLOGY &&			\
		    b.g[g].topo[0] != '\0' &&				\
		    strcmp(gpu_check_words(7, b.g[g].why7),		\
		    "topology changed since boot") == 0, "7: " what);	\
		dev_box_free(&b);					\
	} while (0)

/*
 * A NUC's tree (an i5-1135G7): the display; the chipset's xHCI and
 * memory in group 7, its CNVi Wi-Fi in group wifi; the I225 alone in 17.
 */
static int
nuc_tree(char *r, char *io, size_t len, int wifi)
{
	return (gpu_root(r, io, len) != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", 0, "pci-stub") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:14.0", "0x0c0330", "0x8086",
	    "0xa0ed", "", 7, "xhci_hcd") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:14.2", "0x050000", "0x8086",
	    "0xa0ef", "", 7, "") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:14.3", "0x028000", "0x8086",
	    "0xa0f0", "", wifi, "") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:1c.0", "0x060400", "0x8086",
	    "0xa0bc", "", 16, "pcieport") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:1c.0/0000:59:00.0", "0x020000",
	    "0x8086", "0x15f3", "", 17, "") != 0 ? -1 : 0);
}

/* Whether addr is held in the kept box. */
static int
nuc_held(const char *addr)
{
	const struct dev_box	*kb = device_box();
	size_t			 j;

	for (j = 0; j < kb->n && strcmp(kb->fn[j].addr, addr) != 0; j++)
		;
	return (j < kb->n && kb->fn[j].held);
}

/*
 * A NUC's two NICs: the Wi-Fi in a group with more than NICs is not
 * held, nor its group's members; the I225, alone, is, and is the uplink
 * named.  The Wi-Fi in its own group: both held, the wired named.
 */
static void
nuc_cases(void)
{
	const struct dev_box	*kb;
	char			 r[96], io[96];
	int			 g;

	ASSERT(nuc_tree(r, io, sizeof(r), 7) == 0, "a NUC, Wi-Fi in group 7");
	(void)device_gpu_hold(r, io, NULL);
	kb = device_box();
	ASSERT(!nuc_held("0000:00:14.3") && !nuc_held("0000:00:14.0") &&
	    !nuc_held("0000:00:14.2") && nuc_held("0000:59:00.0"),
	    "Wi-Fi with xHCI and memory: none held; I225 held");
	ASSERT_STR(pci_got(r, "0000:00:14.3", "driver_override"), "",
	    "Wi-Fi: no override");
	ASSERT_STR(pci_got(r, "0000:00:14.0", "driver_override"), "",
	    "xHCI: no override");
	ASSERT_STR(pci_got(r, "0000:59:00.0", "driver_override"), "pci-stub",
	    "I225: pci-stub's");
	ASSERT(mon_scrub_uplink(kb, &g, NULL) == HELPER_NET_UPLINK_UNMEASURED &&
	    g >= 0 && strcmp(kb->fn[kb->g[g].fi].addr, "0000:59:00.0") == 0,
	    "uplink named: I225, its row not measured");

	ASSERT(nuc_tree(r, io, sizeof(r), 8) == 0, "a NUC, Wi-Fi in group 8");
	(void)device_gpu_hold(r, io, NULL);
	kb = device_box();
	ASSERT(nuc_held("0000:00:14.3") && !nuc_held("0000:00:14.0") &&
	    nuc_held("0000:59:00.0"), "Wi-Fi alone in its group: held");
	ASSERT(mon_scrub_uplink(kb, &g, NULL) == HELPER_NET_UPLINK_UNMEASURED &&
	    g >= 0 && strcmp(kb->fn[kb->g[g].fi].addr, "0000:59:00.0") == 0,
	    "uplink named: wired before Wi-Fi scanned first");
	PASS("gpu: a NUC's NICs: shared group not held; wired uplink");
}

/* A NUC's monitor for mon_nicm: its clock still. */
static uint64_t
nuc_now(void)
{
	return (1000);
}

static const struct mon_nicm_ops	nuc_nicm_ops = { .now = nuc_now };

/*
 * The NUC's CNVi Wi-Fi at 00:14.3, alone in group 8, its slot's xHCI
 * and memory in group 7 on xhci_hcd: the gate as at boot passes check
 * 7, the slot's others fenced in a group of their own, so F9's measure
 * starts (the monitor's NIC_MEASURE: its card's reason, then
 * mon_nicm_start).  The xHCI in no group: check 7 fails, and START is
 * refused with it.
 */
static void
nuc_wifi_gate_cases(void)
{
	struct mon_nicm		 m;
	struct dev_box		 b;
	char			 r[96], io[96], cl[PATH_MAX];
	size_t			 i;
	int			 g, with, pass;

	for (pass = 0; pass < 2; pass++) {
		ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
		    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000",
		    "0x8086", "0x9a49", "1", 0, "pci-stub") == 0 &&
		    fake_topo(r, "pci0000:00/0000:00:14.0", "0x0c0330",
		    "0x8086", "0xa0ed", "", pass == 0 ? 7 : -1,
		    "xhci_hcd") == 0 &&
		    fake_topo(r, "pci0000:00/0000:00:14.2", "0x050000",
		    "0x8086", "0xa0ef", "", pass == 0 ? 7 : -1, "") == 0 &&
		    fake_topo(r, "pci0000:00/0000:00:14.3", "0x028000",
		    "0x8086", "0xa0f0", "", 8, "") == 0 &&
		    fake_sys(r, "devices/pci0000:00/0000:00:14.3/"
		    "driver_override", "pci-stub") == 0 &&
		    fake_sys(r, "devices/pci0000:00/0000:00:14.3/"
		    "reset_method", "flr bus") == 0 &&
		    fake_cfg(r, "pci0000:00/0000:00:14.3", 0, 0, 0, 0) == 0 &&
		    fake_member(r, 8, "0000:00:14.3",
		    "pci0000:00/0000:00:14.3") == 0 &&
		    fake_sys(r, "kernel/iommu_groups/8/reserved_regions",
		    "0x00000000fee00000 0x00000000feefffff msi") == 0 &&
		    fake_sys(r, "kernel/irq/24/chip_name", "IR-PCI-MSI") == 0 &&
		    fake_sys(r, "class/iommu/dmar0/x", "") == 0 &&
		    fake_sys(r, "module/vfio_iommu_type1/parameters/"
		    "allow_unsafe_interrupts", "N") == 0 &&
		    fake_sys(r, "cmdline", "ro") == 0, "a NUC's Wi-Fi tree");
		(void)snprintf(cl, sizeof(cl), "%s/cmdline", r);
		ASSERT(dev_box_read(r, NULL, &b) == 0, "the NUC's box read");
		dev_box_facts(r, cl, &b);
		dev_box_rows_by_id(&b);
		for (i = 0, g = -1; i < b.ng; i++)
			if (strcmp(b.fn[b.g[i].fi].addr, "0000:00:14.3") == 0)
				g = (int)i;
		ASSERT(g >= 0 && b.fn[b.g[g].fi].held &&
		    dev_net_state(&b, NULL, 0, -1, (size_t)g, &with) ==
		    HELPER_NET_UPLINK_UNMEASURED, "Wi-Fi: held, not measured");
		gpu_gate(r, &b, (size_t)g, GPU_EXPECT_STUB);
		mon_nicm_init(&m, &nuc_nicm_ops);
		if (pass == 0) {
			ASSERT(b.g[g].fails == 0 && b.g[g].first == 0,
			    "Wi-Fi beside a fenced xHCI: the gate passes");
			ASSERT(mon_nicm_start_gate(dev_net_state(&b, NULL, 0, -1,
			    (size_t)g, &with)) == HELPER_NICM_OK &&
			    mon_nicm_start(&m, &b, "0000:00:14.3") ==
			    HELPER_NICM_OK && mon_nicm_busy(&m) &&
			    m.step == HELPER_NICM_STEP_START,
			    "F9's m, y on the Wi-Fi: its measure started");
		} else {
			ASSERT((b.g[g].fails & BIT(GPU_GATE_GROUP)) &&
			    b.g[g].first == GPU_GATE_GROUP,
			    "Wi-Fi beside an xHCI in no group: check 7 fails");
			ASSERT(mon_nicm_start(&m, &b, "0000:00:14.3") ==
			    HELPER_NICM_GATE && !mon_nicm_busy(&m),
			    "F9's m, y: refused, check 7");
		}
		dev_box_free(&b);
	}
	PASS("gpu: a NUC's CNVi Wi-Fi: its slot's xHCI fenced, measured");
}

/*
 * A network function's unit is its IOMMU group, but the port in it and
 * a member whose class did not read; a GPU row never matches it, nor a
 * network row on Thunderbolt; GPU_STATUS carries it.
 */
static void
unit_cases(void)
{
	static struct helper_gpu_status	 s;
	static const int		 trunk[] = { 2 };
	struct gpu_fn			 fn[5];
	struct dev_box			 b;
	int				 with;

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a49, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_fn(&fn[1], "0000:03:00.0", 0x10ec, 0x8125, "", 2, 1);
	mem_fn(&fn[2], "0000:00:1c.0", 0x8086, 0x43b8, "pcieport",
	    GPU_PARENT_ROOT, 0);
	mem_fn(&fn[3], "0000:03:00.1", 0x10ec, 0x816a, "", 2, 1);
	mem_fn(&fn[4], "0000:04:00.0", 0x10ec, 0x8125, "r8169", 2, 0);
	fn[1].cls = fn[4].cls = 0x020000;
	fn[2].cls = 0x060400;
	fn[3].cls = 0x070002;
	fn[1].group = fn[2].group = fn[3].group = 10;
	fn[4].group = 11;
	mem_box(&b, fn, 5, 0);
	ASSERT(b.ng == 3 && b.g[1].fi == 1 && b.g[1].where == GPU_NET &&
	    b.g[2].fi == 4 && b.g[2].where == GPU_NET,
	    "both NICs in the box, where GPU_NET");
	ASSERT(dev_of_unit(&b, 1, 1) && dev_of_unit(&b, 1, 3) &&
	    !dev_of_unit(&b, 1, 2) && !dev_of_unit(&b, 1, 4) &&
	    !dev_of_unit(&b, 1, 0), "a NIC's unit: its group, not the port");
	fn[3].cls_ok = 0;
	ASSERT(!dev_of_unit(&b, 1, 3), "a member's class unread: not its");
	fn[3].cls_ok = 1;
	ASSERT(row_of(&b, 1, GPU_VFIO) != NULL &&
	    row_of(&b, 1, GPU_VFIO)->where == GPU_NET &&
	    row_of(&b, 1, GPU_VFIO)->state == GPU_UNMEASURED &&
	    row_of(&b, 2, GPU_VFIO) == NULL,
	    "held: the network row, not measured; on r8169: no row");
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(gpu_status_check(&s) == 0 && s.n == 3 &&
	    s.g[1].cls == GPU_CLASS_NETWORK && s.g[1].where == GPU_NET &&
	    s.g[1].paths == 0, "GPU_STATUS carries the NIC, no path");
	ASSERT(s.g[0].net == 0 && s.g[1].net == HELPER_NET_UPLINK_GROUP &&
	    s.g[2].net == HELPER_NET_UPLINK_NOT_HELD,
	    "GPU_STATUS: each NIC's dev_net_why, none for a GPU");
	s.g[0].net = HELPER_NET_UPLINK_GROUP;
	ASSERT(gpu_status_check(&s) != 0, "a GPU's reason: refused");
	s.g[0].net = 0;
	s.g[1].net = 0;
	ASSERT(gpu_status_check(&s) != 0, "a NIC with no reason: refused");
	s.g[1].net = HELPER_NET_UPLINK_MAX + 1;
	ASSERT(gpu_status_check(&s) != 0, "a reason past MAX: refused");
	/* One rule a card is in the net VM, GPU_STATUS's and F5's. */
	gpu_status_pack(&b, trunk, nitems(trunk), 1, &s);
	ASSERT(gpu_status_check(&s) == 0 &&
	    s.g[2].net == HELPER_NET_UPLINK_HELD &&
	    s.g[1].net == HELPER_NET_UPLINK_MEASURING &&
	    s.g[0].net == 0 && s.g[0].wifi == 0 && s.g[1].wifi == 0 &&
	    s.g[2].wifi == 0, "GPU_STATUS: the trunk's NIC HELD, the "
	    "one measuring MEASURING, no Wi-Fi card wired");
	ASSERT(dev_net_state(&b, trunk, nitems(trunk), -1, 2, &with) ==
	    HELPER_NET_UPLINK_HELD && with == -1 &&
	    dev_net_state(&b, NULL, 0, -1, 1, &with) ==
	    dev_net_why(&b, 1, &with) &&
	    dev_net_state(&b, trunk, nitems(trunk), 2, 2, &with) ==
	    HELPER_NET_UPLINK_MEASURING, "dev_net_state: measuring, "
	    "then the trunk, then dev_net_why");
	b.g[1].hand = GPU_HAND_READY;
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(s.g[1].net != HELPER_NET_UPLINK_HELD,
	    "a READY card not in the trunk: not in net VM");
	b.g[1].hand = 0;
	s.g[0].wifi = 1;
	ASSERT(gpu_status_check(&s) != 0, "a GPU as Wi-Fi: refused");
	s.g[0].wifi = 0;
	fn[1].cls = 0x028000;
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(s.g[1].wifi == 1 && s.g[2].wifi == 0 &&
	    gpu_status_check(&s) == 0, "GPU_STATUS: F5's Wi-Fi card "
	    "marked");
	/* Two radios: each F9's wifi; F5 names the trunk's, else the lowest. */
	fn[4].cls = 0x028000;
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(s.g[1].wifi == 1 && s.g[2].wifi == 1 &&
	    gpu_status_check(&s) == 0, "GPU_STATUS: each radio marked");
	ASSERT(dev_net_unwired(&b, NULL, 0) == 1 &&
	    dev_net_unwired(&b, trunk, nitems(trunk)) == 2,
	    "two radios: F5's the trunk's, 04:00.0; none in the trunk, the "
	    "lowest address, 03:00.0");
	fn[4].cls = 0x020000;
	fn[1].cls = 0x020000;
	b.g[1].where = GPU_EXTERNAL;
	dev_box_rows(&b);
	ASSERT(row_of(&b, 1, GPU_VFIO) == NULL,
	    "a NIC on Thunderbolt: no row, not a GPU's");
	PASS("gpu: a NIC's unit is its group; its row is its own");
}

/*
 * F9's paths (GPU_STATUS): a held box's display GPU gives native context
 * and the gfx VM; byol's shared box native context alone, no gfx VM.
 */
static void
shared_status_cases(void)
{
	static struct helper_gpu_status	 s;
	struct gpu_fn			 fn[1];
	struct dev_box			 b;

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x9a49, "i915",
	    GPU_PARENT_ROOT, 0);
	mem_box(&b, fn, 1, 0);
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(gpu_status_check(&s) == 0 && s.n == 1 &&
	    s.g[0].paths == (GPU_NCTX | GPU_GFXVM),
	    "held: native context and the gfx VM");
	b.box = GPU_BOX_SHARED;
	gpu_status_pack(&b, NULL, 0, -1, &s);
	ASSERT(gpu_status_check(&s) == 0 && s.n == 1 &&
	    s.g[0].paths == GPU_NCTX, "shared: native context, no gfx VM");
	PASS("gpu: F9's paths: byol's shared box shows no gfx VM");
}

/* One tree per check, each failing that check alone. */
static void
gate_cases(void)
{
	struct dev_box	 b;
	struct dev_one	 o;
	struct gpu_pick	 pk;
	struct gpu_vm	 vm = { "0000:01:00.0", 1, 0 };
	char		 r[96], io[96], p[PATH_MAX], q[PATH_MAX];
	uint16_t	 un;
	uint8_t		 first;
	int		 g;

	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0, "a passing tree");
	ASSERT((g = gate_run(r, &b, &o)) >= 0 && o.fails == 0 &&
	    o.unproven == 0 && o.first == 0, "every check passed");
	b.g[g] = o;
	gpu_tree(&b, &vm, NULL, &pk);
	ASSERT(pk.path == GPU_VFIO && gpu_gate_alert(&b, (size_t)g) == 0,
	    "passed: the whole GPU, no alert");
	dev_box_free(&b);
	/* Check 8 at boot: noats, or no card function ATS capable. */
	ASSERT(gate_tree(r, io, sizeof(r), 0) == 0 &&
	    fake_cfg(r, G_GPU, 0, 0, 0, 0) == 0 &&
	    fake_cfg(r, G_HDA, 0, 0, 0, 0) == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == 0,
	    "8 at boot: no noats, no ATS capability on the card: passes");
	ASSERT(fake_cfg(r, G_HDA, 0, 0, 0, FAKE_ATS) == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(8) && first == 8 &&
	    un == 0, "8 at boot: its audio ATS capable: fails, never unproven");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_cfg(r, G_HDA, 0, 0, 0, FAKE_ATS) == 0 &&
	    gate_fails(r, &first, &un) == 0, "8 at boot: noats: passes");
	ASSERT(gate_tree(r, io, sizeof(r), 0) == 0 &&
	    fake_cfg(r, G_GPU, 0, 0, 0, 0) == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(8),
	    "8 at boot: a card function's config unread: fails");
	PASS("gpu: the gate passes a clean Ada; check 8 decided at boot");

	/* Check 1 and 7 read back the driver the cycle expects. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    (g = gate_run(r, &b, &o)) >= 0, "a box for the expectation");
	gpu_gate(r, &b, (size_t)g, GPU_EXPECT_VFIO);
	ASSERT((b.g[g].fails & BIT(1)) && (b.g[g].fails & BIT(7)) &&
	    b.g[g].why7 == GPU_WHY7_SHARED,
	    "\"ready\" expected, the card on pci-stub: 1 and 7 fail");
	ASSERT(fake_sys(r, "devices/" G_GPU "/driver_override", "vfio-pci") ==
	    0 && fake_sys(r, "devices/" G_HDA "/driver_override",
	    "vfio-pci") == 0 && fake_sys(r, "bus/pci/drivers/vfio-pci/bind",
	    "") == 0, "the card's override vfio-pci");
	(void)snprintf(p, sizeof(p), "%s/devices/%s/driver", r, G_GPU);
	ASSERT(symlink("../../../../bus/pci/drivers/vfio-pci", p) == 0,
	    "the GPU on vfio-pci");
	(void)snprintf(p, sizeof(p), "%s/devices/%s/driver", r, G_HDA);
	ASSERT(symlink("../../../../bus/pci/drivers/vfio-pci", p) == 0,
	    "its audio on vfio-pci");
	gpu_gate(r, &b, (size_t)g, GPU_EXPECT_VFIO);
	ASSERT(b.g[g].fails == 0, "\"ready\": vfio-pci's override and "
	    "driver pass 1 and 7");
	gpu_gate(r, &b, (size_t)g, GPU_EXPECT_STUB);
	ASSERT((b.g[g].fails & BIT(1)) && first_bit(b.g[g].fails) == 1,
	    "elsewhere: vfio-pci fails 1");
	b.g[g].boot_fails = BIT(1);
	gpu_gate(r, &b, (size_t)g, GPU_EXPECT_VFIO);
	ASSERT(b.g[g].fails == BIT(1) && b.g[g].first == 1,
	    "a fail kept for the boot (left on vfio-pci) outlives the gate");
	dev_box_free(&b);
	PASS("gpu: check 1 holds the card to the driver the cycle expects");

	/* Check 7's compare: each change since boot, its words. */
	TOPO("its group number changed", {
		(void)snprintf(p, sizeof(p), "%s/devices/%s/iommu_group", r,
		    G_GPU);
		(void)unlink(p);
		(void)fake_sys(r, "kernel/iommu_groups/9/type", "DMA");
		(void)snprintf(q, sizeof(q), "%s/kernel/iommu_groups/9", r);
		(void)symlink(q, p);
	});
	TOPO("a member added", (void)fake_member(r, 1, "0000:01:00.3",
	    G_PORT "/0000:01:00.3"));
	TOPO("a member gone", {
		(void)snprintf(p, sizeof(p),
		    "%s/kernel/iommu_groups/1/devices/0000:01:00.1", r);
		(void)unlink(p);
	});
	TOPO("its root port's device changed",
	    (void)fake_sys(r, "devices/" G_PORT "/device", "0x1234"));
	TOPO("the members unread", {
		(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/1/devices",
		    r);
		(void)snprintf(q, sizeof(q), "%s/kernel/iommu_groups/1/gone",
		    r);
		(void)rename(p, q);
	});
	TOPO("its root port's vendor changed",
	    (void)fake_sys(r, "devices/" G_PORT "/vendor", "0x1022"));
	TOPO("its parent moved", {
		(void)fake_sys(r, "devices/pci0000:00/0000:00:05.0/vendor",
		    "0x8086");
		(void)snprintf(p, sizeof(p), "%s/devices/%s", r, G_GPU);
		(void)snprintf(q, sizeof(q),
		    "%s/devices/pci0000:00/0000:00:05.0/0000:01:00.0", r);
		(void)rename(p, q);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/0000:01:00.0",
		    r);
		(void)unlink(p);
		(void)symlink(q, p);
	});
	PASS("gpu: check 7 fails \"topology changed since boot\" for each");

	/* 1: its audio on a driver, not held. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0, "tree 1");
	(void)snprintf(p, sizeof(p), "%s/devices/%s/driver", r, G_HDA);
	ASSERT(fake_sys(r, "bus/pci/drivers/snd_hda_intel/unbind", "") == 0 &&
	    symlink("../../bus/pci/drivers/snd_hda_intel", p) == 0,
	    "its audio bound");
	ASSERT((gate_fails(r, &first, &un) & BIT(1)) && first == 1,
	    "1: not held");

	/* 2: identity, DMA-FQ, no type. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "kernel/iommu_groups/1/type", "identity") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(2), "2: identity domain");
	ASSERT(fake_sys(r, "kernel/iommu_groups/1/type", "DMA-FQ") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(2) && first == 2,
	    "2: DMA-FQ, the lazy domain");
	(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/1/type", r);
	ASSERT(unlink(p) == 0 && gate_fails(r, &first, &un) == (int)BIT(2),
	    "2: no type file");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0, "tree 2");
	(void)snprintf(p, sizeof(p), "%s/devices/%s/iommu_group", r, G_GPU);
	ASSERT(unlink(p) == 0 && (gate_fails(r, &first, &un) & BIT(2)) &&
	    first == 2, "2: no group");

	/* 3: unsafe interrupts allowed; no remapping; no parameter. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "Y") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(3), "3: unsafe allowed");
	ASSERT(fake_sys(r, "module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", "N") == 0 &&
	    fake_sys(r, "kernel/irq/24/chip_name", "PCI-MSI") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(3), "3: no IR- chip");
	ASSERT(fake_sys(r, "kernel/irq/24/chip_name", "IR-PCI-MSI") == 0 &&
	    fake_sys(r, "class/iommu/ivhd0/x", "") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(3),
	    "3: AMD-Vi: remapping checked at attach, unproven 3");
	(void)snprintf(p, sizeof(p), "%s/class/iommu", r);
	ASSERT(nftw(p, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS) == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(3),
	    "3: no IOMMU units to read: unproven 3, never a pass");
	ASSERT(fake_sys(r, "class/iommu/dmar0/x", "") == 0, "dmar0 back");
	(void)snprintf(p, sizeof(p),
	    "%s/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts",
	    r);
	ASSERT(unlink(p) == 0 && (gate_fails(r, &first, &un) & BIT(3)),
	    "3: no parameter file");

	/* 4: a direct region, relaxable or not; no regions file. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "kernel/iommu_groups/1/reserved_regions",
	    "0x0000000000000000 0x0000000000ffffff direct-relaxable") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(4),
	    "4: a direct-relaxable region");
	ASSERT(fake_sys(r, "kernel/iommu_groups/1/reserved_regions",
	    "0x0000000000000000 0x0000000000ffffff direct") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(4), "4: a direct region");
	(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/1/"
	    "reserved_regions", r);
	ASSERT(unlink(p) == 0 && gate_fails(r, &first, &un) == (int)BIT(4),
	    "4: no regions file");

	/* 5: no FLR, a NIC on its bus; the bus alone, unproven. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "devices/" G_GPU "/reset_method", "pm bus") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(5),
	    "5: pm bus, the card alone on its bus: bus only, unproven");
	(void)snprintf(p, sizeof(p), "%s/devices/%s/reset_method", r, G_GPU);
	ASSERT(unlink(p) == 0 && gate_fails(r, &first, &un) == 0 &&
	    un == BIT(5), "5: no reset_method: bus only, not a fail");
	ASSERT(fake_sys(r, "devices/" G_GPU "/reset_method", "") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(5),
	    "5: an empty reset_method: bus only");
	ASSERT(fake_sys(r, "devices/" G_GPU "/reset_method", "flrx") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(5) &&
	    fake_sys(r, "devices/" G_GPU "/reset_method", "xflr") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == BIT(5),
	    "5: flrx, xflr: not the word flr");
	ASSERT(fake_sys(r, "devices/" G_GPU "/reset_method", "af_flr") == 0 &&
	    gate_fails(r, &first, &un) == 0 && un == 0, "5: af_flr passes");
	ASSERT(fake_sys(r, "devices/" G_GPU "/reset_method", "bus") == 0 &&
	    fake_topo(r, G_PORT "/0000:01:01.0", "0x020000", "0x8086",
	    "0x15f3", "", 9, "igc") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(5),
	    "5: no FLR, a NIC on its bus");
	ASSERT(gpu_root(r, io, sizeof(r)) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", 0, "i915") == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:04.0", "0x030000", "0x8086",
	    "0x9a49", "0", 1, "") == 0 &&
	    fake_sys(r, "devices/pci0000:00/0000:00:04.0/reset_method",
	    "bus") == 0, "an onboard GPU, no FLR");
	ASSERT(gate_run(r, &b, &o) == -1, "it is not the Ada");
	dev_box_free(&b);
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.ng == 2, "its box");
	gpu_gate(r, &b, 1, GPU_EXPECT_STUB);
	ASSERT(b.g[1].fails & BIT(5), "5: no FLR on a root bus: fails");
	dev_box_free(&b);

	/* 6: removable, a hot-plug slot, SHPC, the Thunderbolt VSEC. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "devices/" G_GPU "/removable", "removable") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(6), "6: removable");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_cfg(r, G_PORT, 1, 1, 0, 0) == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(6),
	    "6: a root port slot, hot-plug capable");
	ASSERT(fake_cfg(r, G_PORT, 0, 1, 0, 0) == 0 &&
	    gate_fails(r, &first, &un) == 0,
	    "6: hot-plug capable, no slot implemented: passes");
	ASSERT(fake_cfg(r, G_PORT, 0, 0, 1, 0) == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(6), "6: SHPC");
	ASSERT(fake_cfg(r, G_PORT, 0, 0, 0, 0x1234) == 0 &&
	    gate_run(r, &b, &o) >= 0 && o.fails == BIT(6) &&
	    o.where == GPU_EXTERNAL, "6: the Thunderbolt VSEC on an Intel "
	    "bridge: external too");
	dev_box_free(&b);
	ASSERT(fake_sys(r, "devices/" G_PORT "/vendor", "0x1022") == 0 &&
	    gate_run(r, &b, &o) >= 0 && o.fails == BIT(6) &&
	    o.where == GPU_SECOND,
	    "6: VSEC 0x1234 on another vendor's bridge: refused, not external");
	dev_box_free(&b);
	(void)snprintf(p, sizeof(p), "%s/devices/%s/config", r, G_PORT);
	ASSERT(unlink(p) == 0 && gate_fails(r, &first, &un) == (int)BIT(6),
	    "6: no config file");

	/* 7: a slot sibling of another class; a NIC in its group. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_topo(r, G_PORT "/0000:01:00.2", "0x020000", "0x10de",
	    "0x1234", "", 9, "igc") == 0 &&
	    fake_sys(r, "devices/" G_PORT "/0000:01:00.2/reset_method",
	    "flr") == 0 && gate_fails(r, &first, &un) == (int)BIT(7),
	    "7: a NIC in its slot, in its own group");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_topo(r, "pci0000:00/0000:00:1f.6", "0x020000", "0x8086",
	    "0x15fc", "", 1, "e1000e") == 0 &&
	    fake_member(r, 1, "0000:00:1f.6", "pci0000:00/0000:00:1f.6") == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(7), "7: a NIC in its group");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_topo(r, G_PORT "/0000:01:01.0", "0x030000", "0x10de",
	    "0x28b8", "0", 1, "") == 0 &&
	    fake_sys(r, "devices/" G_PORT "/0000:01:01.0/driver_override",
	    "pci-stub") == 0 &&
	    fake_member(r, 1, "0000:01:01.0", G_PORT "/0000:01:01.0") == 0 &&
	    (gate_fails(r, &first, &un) & BIT(7)),
	    "7: two held GPUs in one group");
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0, "tree 7");
	(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/1/devices", r);
	ASSERT(nftw(p, fake_sys_rm, 16, FTW_DEPTH | FTW_PHYS) == 0 &&
	    gate_fails(r, &first, &un) == (int)BIT(7), "7: no devices list");

	/* Two checks: both bits, the lower first; the tree and the alert. */
	ASSERT(gate_tree(r, io, sizeof(r), 1) == 0 &&
	    fake_sys(r, "devices/" G_GPU "/removable", "removable") == 0 &&
	    fake_sys(r, "kernel/iommu_groups/1/type", "DMA-FQ") == 0,
	    "a tree failing 2 and 6");
	ASSERT((g = gate_run(r, &b, &o)) >= 0 &&
	    o.fails == (BIT(2) | BIT(6)) && o.first == 2,
	    "two failed: both bits, first 2");
	ASSERT(gpu_gate_alert(&b, (size_t)g) == 0,
	    "removable: the Thunderbolt row, deferred: no alert");
	dev_box_free(&b);
	ASSERT(fake_sys(r, "devices/" G_GPU "/removable", "fixed") == 0 &&
	    (g = gate_run(r, &b, &o)) >= 0 && o.first == 2 &&
	    gpu_gate_alert(&b, (size_t)g) == ALERT_GPU_TRANSLATE,
	    "the Ada, allowed, failing 2: ALERT_GPU_TRANSLATE");
	b.g[g] = o;
	gpu_tree(&b, &vm, NULL, &pk);
	ASSERT(pk.path == GPU_NCTX && pk.fell == 2,
	    "it falls through to native context, fell 2");
	vm.nctx = 0;
	vm.gfxvm = 0;
	gpu_tree(&b, &vm, NULL, &pk);
	ASSERT(pk.path == GPU_NONE && pk.fell == 2, "then none, fell 2");
	dev_box_free(&b);
	ASSERT(fake_sys(r, "kernel/iommu_groups/1/type", "DMA") == 0 &&
	    fake_sys(r, "devices/" G_GPU "/reset_method", "bus") == 0 &&
	    (g = gate_run(r, &b, &o)) >= 0 && o.fails == 0 &&
	    o.unproven == BIT(5) && gpu_gate_alert(&b, (size_t)g) == 0,
	    "only unproven: no alert");
	dev_box_free(&b);
	PASS("gpu: the gate, each check failing alone, and its alert");
}

/* tool's survey of tree r, args after "survey", into buf; its status. */
static int
survey_with(const char *tool, const char *r, const char *args, char *buf,
    size_t len)
{
	char	 cmd[PATH_MAX];
	FILE	*p;
	size_t	 n;

	if (snprintf(cmd, sizeof(cmd), "%s survey --sys %s %s 2>&1", tool, r,
	    args) >= (int)sizeof(cmd) || (p = popen(cmd, "r")) == NULL)
		return (-1);
	n = fread(buf, 1, len - 1, p);
	buf[n] = '\0';
	if (n == len - 1) {	/* more than buf holds: not compared */
		(void)pclose(p);
		return (-1);
	}
	return (pclose(p));
}

/* swmtool-test's survey. */
static int
survey_of(const char *r, const char *args, char *buf, size_t len)
{
	return (survey_with(SWMTOOL_TEST, r, args, buf, len));
}

/*
 * A tree with a Tiger Lake display that has SR-IOV, the Ada, an NPU and
 * a NIC alone in its group; a config file for each GPU and the port.
 */
static int
survey_tree(char *r, char *io, size_t len)
{
	return (gpu_root(r, io, len) != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:02.0", "0x030000", "0x8086",
	    "0x9a49", "1", 0, "i915") != 0 ||
	    fake_topo(r, G_PORT, "0x060400", "0x8086", "0x9a0f", "", 1,
	    "pcieport") != 0 ||
	    fake_topo(r, G_GPU, "0x030000", "0x10de", "0x28b8", "0", 1,
	    "nvidia") != 0 ||
	    fake_topo(r, G_HDA, "0x040300", "0x10de", "0x22be", "", 1,
	    "snd_hda_intel") != 0 ||
	    fake_sys(r, "devices/pci0000:00/0000:00:02.0/sriov_totalvfs",
	    "7") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:0b.0", "0x120000", "0x8086",
	    "0x7d1d", "", 3, "intel_vpu") != 0 ||
	    fake_topo(r, "pci0000:00/0000:00:1f.6", "0x020000", "0x8086",
	    "0x15fc", "", 4, "e1000e") != 0 ||
	    fake_cfg(r, G_PORT, 1, 1, 0, 0x1234) != 0 ||
	    fake_cfg(r, G_GPU, 0, 0, 0, 0) != 0 ||
	    fake_cfg(r, "pci0000:00/0000:00:02.0", 0, 0, 0, 0) != 0 ? -1 : 0);
}

/* The box's network function at addr: its index in b->g, or -1. */
static int
net_at(const struct dev_box *b, const char *addr)
{
	size_t	g;

	for (g = 0; g < b->ng; g++)
		if (strcmp(b->fn[b->g[g].fi].addr, addr) == 0)
			return ((int)g);
	return (-1);
}

/*
 * Why a network function goes to no VM (dev_net_why), one reason for the
 * monitor's F5 and the stick, on a NUC's tree: the Wi-Fi in group 7 with
 * the xHCI and memory, named with its sharer; in no group; alone, its
 * row's; an excluded row; the box's own states.  One hold rule
 * (dev_net_alone) for the monitor's hold, the stick's box and the reason.
 * F5's Wi-Fi and Internet lines from NET_STATUS as the monitor fills it
 * (mon_scrub_net_wifi): HELD in the trunk, "no driver" with no link; the
 * stick's swmtool survey --nic on the same trees.
 */
static void
net_why_cases(void)
{
	static const char *const	 nuc[] = { "0000:00:14.3",
					    "0000:59:00.0" };
	struct helper_net_status	 s;
	const struct dev_box		*kb;
	struct dev_box			 b;
	const struct gpu_row		*r0;
	char				 r[96], io[96], line[160];
	static char			 out[1024];
	size_t				 k;
	int				 g, w, with, trunk[2] = { -1, -1 };
	int				 grp, same;

	/* One rule, three readers: the hold, the stick's box, the reason. */
	for (grp = 7, same = 1; grp <= 8; grp++) {
		ASSERT(nuc_tree(r, io, sizeof(r), grp) == 0, "a NUC tree");
		(void)device_gpu_hold(r, io, NULL);
		kb = device_box();
		ASSERT(dev_box_read(r, NULL, &b) == 0, "its box");
		dev_box_rows_by_id(&b);
		for (k = 0; k < nitems(nuc); k++) {
			g = net_at(kb, nuc[k]);
			w = net_at(&b, nuc[k]);
			same = same && g >= 0 && w >= 0 &&
			    kb->fn[kb->g[g].fi].held ==
			    dev_net_alone(kb, (size_t)g, &with) &&
			    b.fn[b.g[w].fi].held ==
			    dev_net_alone(&b, (size_t)w, &with) &&
			    kb->fn[kb->g[g].fi].held == b.fn[b.g[w].fi].held &&
			    (dev_net_why(kb, (size_t)g, &with) ==
			    HELPER_NET_UPLINK_GROUP) ==
			    !kb->fn[kb->g[g].fi].held;
		}
		dev_box_free(&b);
	}
	ASSERT(same, "one hold rule: the monitor's hold, the stick's box and "
	    "the reason agree, group 7 and 8");

	ASSERT(nuc_tree(r, io, sizeof(r), 7) == 0, "a NUC, Wi-Fi in group 7");
	(void)device_gpu_hold(r, io, NULL);
	kb = device_box();
	memset(&s, 0, sizeof(s));
	s.trunk = HELPER_NET_TRUNK_READY;
	s.wifi = mon_scrub_net_wifi(kb, trunk, nitems(trunk), &w, &with);
	ASSERT(w >= 0 && strcmp(kb->fn[kb->g[w].fi].addr, "0000:00:14.3") ==
	    0, "why: the card not wired named for Wi-Fi");
	ASSERT(s.wifi == HELPER_NET_UPLINK_GROUP && with >= 0 &&
	    strcmp(kb->fn[with].addr, "0000:00:14.0") == 0,
	    "why: group 7 shared, the xHCI named");
	dev_net_card(kb, (size_t)w, with, &s.wifi_card);
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT_STR(line, "0000:00:14.3 IOMMU group shared "
	    "with 0000:00:14.0 usb", "f5: Wi-Fi: card, why, no ids");
	s.uplink = mon_scrub_net_uplink(kb, -1, -1, &g, &with);
	ASSERT(g >= 0 && with == -1, "the uplink's NIC, alone");
	dev_net_card(kb, (size_t)g, with, &s.up);
	gpu_net_f5_off(&s, line, sizeof(line));
	ASSERT_STR(line, "off: 0000:59:00.0 not "
	    "measured", "f5: Internet off: same function, same words");
	trunk[0] = w;
	s.wifi = mon_scrub_net_wifi(kb, trunk, nitems(trunk), &w, &with);
	ASSERT(s.wifi == HELPER_NET_UPLINK_HELD && with == -1,
	    "why: the Wi-Fi in the trunk: HELD");
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT_STR(line, "0000:00:14.3 in net VM, "
	    "no driver", "f5: Wi-Fi in net VM, no link: no driver");
	s.trunk = HELPER_NET_TRUNK_START;
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT_STR(line, "starting", "f5: net VM starting");
	s.wifi = 0;
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT_STR(line, "no card", "f5: no card");
	memset(&s.up, 0, sizeof(s.up));
	gpu_net_f5_off(&s, line, sizeof(line));
	ASSERT_STR(line, "off: no network card",
	    "f5: no NIC named");

	/* The stick: the same reason on the box as the dom0 holds it. */
	ASSERT(survey_of(r, "--nic 0000:00:14.3", out, sizeof(out)) == 0,
	    "stick: survey --nic");
	ASSERT_STR(out, "0000:00:14.3 8086:a0f0: IOMMU group shared with "
	    "0000:00:14.0 usb\n", "stick: Wi-Fi, group 7 shared");
	ASSERT(survey_of(r, "--nic 0000:59:00.0", out, sizeof(out)) == 0 &&
	    out[0] == '\0', "stick: I225 not measured, allowed at install: "
	    "nothing");
	ASSERT(survey_of(r, "--nic 0000:00:14.0", out, sizeof(out)) != 0,
	    "stick: the xHCI is no network function");
	ASSERT(survey_of(r, "--json --nic 0000:00:14.3", out, sizeof(out)) !=
	    0 && strstr(out, "usage") != NULL, "stick: --json with --nic "
	    "refused");

	/* In no IOMMU group. */
	ASSERT(nuc_tree(r, io, sizeof(r), -1) == 0, "a NUC, Wi-Fi in none");
	ASSERT(dev_box_read(r, NULL, &b) == 0, "its box");
	dev_box_rows_by_id(&b);
	ASSERT((w = net_at(&b, "0000:00:14.3")) >= 0 &&
	    dev_net_why(&b, (size_t)w, &with) == HELPER_NET_UPLINK_NO_GROUP &&
	    with == -1 && !dev_net_alone(&b, (size_t)w, &with),
	    "why: no IOMMU group, not alone");
	dev_box_free(&b);
	ASSERT(survey_of(r, "--nic 0000:00:14.3", out, sizeof(out)) == 0,
	    "stick: survey --nic, no group");
	ASSERT_STR(out, "0000:00:14.3 8086:a0f0: no IOMMU group\n",
	    "stick: Wi-Fi in no group");

	/* Alone: held as the dom0 holds it; its row's reason, then excluded. */
	ASSERT(nuc_tree(r, io, sizeof(r), 8) == 0, "a NUC, Wi-Fi in group 8");
	ASSERT(dev_box_read(r, NULL, &b) == 0, "its box");
	dev_box_rows_by_id(&b);
	ASSERT((w = net_at(&b, "0000:00:14.3")) >= 0 &&
	    b.fn[b.g[w].fi].held, "stick's box: Wi-Fi alone, held as dom0 "
	    "would");
	r0 = b.g[w].row[gpu_path_slot(GPU_VFIO)];
	ASSERT(dev_net_why(&b, (size_t)w, &with) == (r0 == NULL ?
	    HELPER_NET_UPLINK_UNLISTED : HELPER_NET_UPLINK_UNMEASURED) &&
	    with == -1, "why: alone, its row's");
	for (k = 0; k < gpu_nrows && gpu_rows[k].state != GPU_EXCLUDED; k++)
		;
	ASSERT(k < gpu_nrows, "an excluded row");
	b.g[w].row[gpu_path_slot(GPU_VFIO)] = &gpu_rows[k];
	memset(&s, 0, sizeof(s));
	s.wifi = dev_net_why(&b, (size_t)w, &with);
	dev_net_card(&b, (size_t)w, with, &s.wifi_card);
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT(s.wifi == HELPER_NET_UPLINK_REFUSED && strcmp(line,
	    "0000:00:14.3 excluded") == 0,
	    "why: an excluded row, F5's words");
	b.fn[b.g[w].fi].held = 0;
	ASSERT(dev_net_why(&b, (size_t)w, &with) == HELPER_NET_UPLINK_NOT_HELD,
	    "why: alone, not held");
	/* The box's own states come first: byol's, no pci-stub, unread. */
	b.box = GPU_BOX_SHARED;
	ASSERT(dev_net_why(&b, (size_t)w, &with) == HELPER_NET_UPLINK_HOST &&
	    strcmp(gpu_net_words(HELPER_NET_UPLINK_HOST), "host's") == 0,
	    "why: byol's box: host's, not \"not held\"");
	b.box = GPU_BOX_NO_STUB;
	ASSERT(dev_net_why(&b, (size_t)w, &with) == HELPER_NET_UPLINK_NO_STUB,
	    "why: no pci-stub");
	b.box = GPU_BOX_SCAN_FAILED;
	trunk[0] = -1;
	memset(&s, 0, sizeof(s));
	s.wifi = mon_scrub_net_wifi(&b, trunk, nitems(trunk), &g, &with);
	s.uplink = mon_scrub_net_uplink(&b, -1, -1, &g, &with);
	gpu_net_f5_wifi(&s, line, sizeof(line));
	ASSERT(s.wifi == HELPER_NET_UPLINK_UNREAD && g == -1 && strcmp(line,
	    "unknown: PCI devices unread") == 0, "f5: no scan: "
	    "Wi-Fi unknown, no card named");
	gpu_net_f5_off(&s, line, sizeof(line));
	ASSERT_STR(line, "off: PCI devices unread",
	    "f5: no scan: the uplink unread, not \"no network card\"");
	dev_box_free(&b);
	ASSERT(survey_of(r, "--nic 0000:00:14.3", out, sizeof(out)) == 0,
	    "stick: survey --nic, alone");
	ASSERT(r0 != NULL ? out[0] == '\0' : strcmp(out, "0000:00:14.3 "
	    "8086:a0f0: not listed\n") == 0, "stick: Wi-Fi alone: unlisted "
	    "said, not measured not");
	ASSERT(strcmp(gpu_kind(0x0c0330), "usb") == 0 &&
	    strcmp(gpu_kind(0x028000), "net") == 0 &&
	    strcmp(gpu_kind(0x020000), "wired") == 0 &&
	    strcmp(gpu_kind(0x050000), "ram") == 0 &&
	    strcmp(gpu_kind(0x078000), "mei") == 0 &&
	    strcmp(gpu_kind(0x0c0340), "thunderbolt") == 0 &&
	    strcmp(gpu_kind(0x0c8000), "serial") == 0 &&
	    strcmp(gpu_kind(0x010802), "nvme") == 0 &&
	    strcmp(gpu_kind(0x040300), "audio") == 0 &&
	    strcmp(gpu_kind(0x038000), "gpu") == 0 &&
	    strcmp(gpu_kind(0x120000), "accel") == 0 &&
	    strcmp(gpu_kind(0x088000), "system") == 0 &&
	    strcmp(gpu_kind(0xff0000), "vendor") == 0 &&
	    strcmp(gpu_kind(0x200000), "other") == 0, "kinds by class: 0x0280 "
	    "net (F9 says wifi for F5's card), other only past the classes");
	ASSERT(gpu_net_words(0) == NULL &&
	    gpu_net_words(HELPER_NET_UPLINK_NONE) == NULL &&
	    gpu_net_words(HELPER_NET_UPLINK_MAX + 1) == NULL, "no words for "
	    "no reason");
	for (k = HELPER_NET_UPLINK_HELD; k <= HELPER_NET_UPLINK_MAX; k++)
		ASSERT(gpu_net_words((uint32_t)k) != NULL &&
		    strncmp(gpu_net_words((uint32_t)k), "the ", 4) != 0,
		    "each reason its words, labels");
	PASS("gpu: why a network function goes to no VM; F5's and the "
	    "stick's words");
}

/*
 * swmtool on the shared scan: its rows by id are dev_box_rows_by_id's
 * on the same tree; no gate, no verdict, no SR-IOV or mdev offer, no
 * "clean" or "assignable" of a GPU; never a config file or /proc/iomem.
 */
static void
swmtool_cases(void)
{
	struct dev_box	 b;
	char		 r[96], io[96], p[PATH_MAX], want[128];
	static char	 out[16384], out0[16384];
	const char	*s;
	const char	*e;
	size_t		 i, k;
	int		 rw;

	ASSERT(survey_tree(r, io, sizeof(r)) == 0, "a survey tree");
	ASSERT(survey_of(r, "--json", out, sizeof(out)) == 0, "survey --json");
	ASSERT(dev_box_read(r, NULL, &b) == 0 && b.ng == 4, "its box");
	dev_box_rows_by_id(&b);
	for (i = 0; i < b.ng; i++) {
		k = (size_t)snprintf(want, sizeof(want), "{\"addr\": \"%s\", "
		    "\"where\": \"", b.fn[b.g[i].fi].addr);
		ASSERT((s = strstr(out, want)) != NULL, "each GPU in the json");
		ASSERT((s = strstr(s + k, "\"rows\": [")) != NULL, "its rows");
		s += strlen("\"rows\": [");
		for (k = 0; k < GPU_PATHS; k++) {
			rw = b.g[i].row[k] != NULL ?
			    (int)(b.g[i].row[k] - gpu_rows) : -1;
			ASSERT(atoi(s) == rw, "a row the shared code's");
			ASSERT((s = strchr(s, k + 1 < GPU_PATHS ? ',' : ']')) !=
			    NULL, "the rows' list well formed");
			s++;
			while (*s == ' ')
				s++;
		}
	}
	for (i = 0; i < b.ng && strcmp(b.fn[b.g[i].fi].addr, "0000:01:00.0");
	    i++)
		;
	ASSERT(i < b.ng && b.g[i].row[gpu_path_slot(GPU_VFIO)] != NULL &&
	    b.g[i].row[gpu_path_slot(GPU_VFIO)]->state == GPU_ALLOWED,
	    "the Ada on nvidia: its VFIO row by id, as the dom0 would hold it");
	for (i = 0; i < b.ng && strcmp(b.fn[b.g[i].fi].addr, "0000:00:1f.6");
	    i++)
		;
	ASSERT(i < b.ng && b.g[i].where == GPU_NET &&
	    b.g[i].row[gpu_path_slot(GPU_VFIO)] != NULL &&
	    b.g[i].row[gpu_path_slot(GPU_VFIO)]->where == GPU_NET &&
	    b.g[i].row[gpu_path_slot(GPU_VFIO)]->state == GPU_UNMEASURED,
	    "the NIC: in the box, its network row by id, not measured");
	dev_box_free(&b);
	ASSERT(strstr(out, "assignable") == NULL &&
	    strstr(out, "\"addr\": \"0000:00:1f.6\"") != NULL &&
	    strstr(out, "\"alone_in_group\": true") != NULL &&
	    strstr(out, "gate") == NULL && strstr(out, "pass") == NULL,
	    "json: alone_in_group, never assignable, no gate, no verdict");
	ASSERT((s = strstr(out, "{\"addr\": \"0000:01:00.0\", \"vendor\"")) !=
	    NULL && (e = strchr(s, '}')) != NULL, "the Ada's pci entry");
	ASSERT(memmem(s, (size_t)(e - s), "alone_in_group", 14) == NULL,
	    "a GPU's entry: no alone_in_group");
	ASSERT(survey_of(r, "", out, sizeof(out)) == 0, "survey");
	ASSERT(strstr(out, "SR-IOV vGPU") == NULL && strstr(out, "mdev/vGPU") ==
	    NULL && strstr(out, " clean") == NULL &&
	    strstr(out, "sr-iov:7 (SR-IOV impossible)") != NULL &&
	    strstr(out, "Thunderbolt and gate: on dom0's F9") != NULL,
	    "text: no offer, no clean; sr-iov a fact with its row's reason");

	/* Every config unreadable: the same output (root reads any). */
	ASSERT(survey_of(r, "--json", out0, sizeof(out0)) == 0, "readable");
	if (geteuid() != 0) {
		(void)snprintf(p, sizeof(p), "%s/devices/%s/config", r, G_PORT);
		ASSERT(chmod(p, 0) == 0, "the port's config mode 0");
		(void)snprintf(p, sizeof(p), "%s/devices/%s/config", r, G_GPU);
		ASSERT(chmod(p, 0) == 0, "the Ada's config mode 0");
		(void)snprintf(p, sizeof(p),
		    "%s/devices/pci0000:00/0000:00:02.0/config", r);
		ASSERT(chmod(p, 0) == 0, "the display's config mode 0");
		ASSERT(survey_of(r, "--json", out, sizeof(out)) == 0 &&
		    strcmp(out, out0) == 0,
		    "every config mode 0: the same output, no config read");
	} else
		tally_skip_note(5, "root reads every config: the mode-0 legs");
	ASSERT(survey_of(r, "--sys", out, sizeof(out)) != 0,
	    "--sys with no tree: refused");
	ASSERT(survey_with(SWMTOOL_NOKEY, r, "", out, sizeof(out)) != 0,
	    "a build without the TEST key: --sys refused");
	PASS("gpu: swmtool's rows by id are the shared code's; no verdict");
}

/* A 16-GPU box in memory, packed as GPU_STATUS (gpu_status_pack). */
static void
gpu_status_box(struct helper_gpu_status *s)
{
	static struct gpu_fn	fn[HELPER_GPUS];
	struct dev_box		b;
	char			a[16];
	int			i;

	mem_fn(&fn[0], "0000:00:02.0", 0x8086, 0x7d55, "i915",
	    GPU_PARENT_ROOT, 0);
	for (i = 1; i < HELPER_GPUS; i++) {
		(void)snprintf(a, sizeof(a), "0000:%02x:00.0", i);
		mem_fn(&fn[i], a, 0x10de, 0x28b8, "", 0, 1);
	}
	mem_box(&b, fn, HELPER_GPUS, 0);
	b.g[1].first = 0;
	/* The Ada in use by "work": the hand-off's fields. */
	b.g[1].hand = GPU_HAND_IN_USE;
	b.g[1].hand_at.proven = 1U << 3 | 1U << 5;
	b.g[1].rom.src = GPU_ROM_SRC_CARD;
	b.g[1].rom.watched = 62 * 1024;
	b.g[1].rom_bar = 1024 * 1024;
	(void)strlcpy(b.g[1].user, "work", sizeof(b.g[1].user));
	b.g[2].first = 3;
	b.g[2].fails = 1U << 3 | 1U << 6;
	b.g[3].first = 0;
	b.g[3].unproven = 1U << 8;
	fn[5].cls = 0x120000;	/* an NPU: F9 says "accel" */
	gpu_status_pack(&b, NULL, 0, -1, s);
	/* This boot's hangs: a VM's, then no one's, the newest first. */
	s->hangs.count[HELPER_HANG_VM] = 3;
	s->hangs.count[HELPER_HANG_NOONE] = 1;
	s->hangs.lost = 1;
	s->hangs.full = 2;
	s->hangs.shared = HELPER_SHARED_ON;
	s->hangs.nlast = 2;
	s->hangs.last[0].usec = 41200345;
	s->hangs.last[0].kind = HELPER_HANG_VM;
	(void)strlcpy(s->hangs.last[0].name, "work",
	    sizeof(s->hangs.last[0].name));
	s->hangs.last[1].usec = 3000000;
	s->hangs.last[1].kind = HELPER_HANG_NOONE;
}

/*
 * GPU_APPROVE against a fake monitor: the command and the GPU's address
 * whole, its vendor and device, the screen's password, zeros after it;
 * the monitor's answer, approved or each refusal (the password wrong, its
 * wait too), returned; an answer past HELPER_APPROVE_MAX refused (-1).  No
 * password: not sent.
 */
static void
test_gpu_approve(void)
{
	static const uint32_t		answer[] = { HELPER_APPROVE_OK,
					    HELPER_APPROVE_AFTER_VM,
					    HELPER_APPROVE_WRITE,
					    HELPER_APPROVE_PASS,
					    HELPER_APPROVE_WAIT,
					    HELPER_APPROVE_MAX + 1 };
	struct helper_gpu_approve	body;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	size_t				i;
	int				sv[2], status, rv;

	for (i = 0; i < sizeof(answer) / sizeof(answer[0]); i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			size_t	k;

			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_GPU_APPROVE ||
			    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
			    strcmp(body.addr, "0000:01:00.0") != 0 ||
			    body.vendor != 0x10de || body.device != 0x2684)
				_exit(1);
			for (k = 0; k < sizeof(body.pass); k++)
				if (body.pass[k] != (k < 6 ? "hunter"[k] : 0))
					_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			resp.status = answer[i];
			_exit(write(sv[1], &resp, sizeof(resp)) ==
			    (ssize_t)sizeof(resp) ? 0 : 1);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_gpu_approve("0000:01:00.0", 0x10de, 0x2684,
		    "hunter");
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "gpu: GPU_APPROVE: the command, the address, ids and "
		    "password whole");
		ASSERT(answer[i] <= HELPER_APPROVE_MAX ?
		    rv == (int)answer[i] : rv == -1,
		    "gpu: GPU_APPROVE: the answer returned, one past the "
		    "refusals refused");
	}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_gpu_approve("0000:01:00.0", 0x10de, 0x2684, "");
	ASSERT(rv == -1 && recv(sv[1], &cmd, sizeof(cmd), MSG_DONTWAIT) <= 0,
	    "gpu: GPU_APPROVE: no password, not sent");
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	(void)close(sv[1]);
	PASS("gpu: GPU_APPROVE, its address and its answers");
}

/*
 * GPU_REVOKE against a fake monitor: the command and the record's GPU
 * whole, its address and its four ids; each answer returned, one past
 * HELPER_REVOKE_MAX refused (-1); the words of each.
 */
static void
test_gpu_revoke(void)
{
	static const uint32_t		answer[] = { HELPER_REVOKE_OK,
					    HELPER_REVOKE_BUSY,
					    HELPER_REVOKE_WRITE,
					    HELPER_REVOKE_MAX + 1 };
	struct helper_gpu_revoke	body;
	struct helper_gpu_rom		rom;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	size_t				i;
	int				sv[2], status, rv;

	memset(&rom, 0, sizeof(rom));
	(void)strlcpy(rom.addr, "0000:01:00.0", sizeof(rom.addr));
	rom.vendor = 0x10de;
	rom.device = 0x28b8;
	rom.subvendor = 0x1458;
	rom.subdevice = 0x4108;
	rom.kind = HELPER_ROM_KIND_NIC;
	for (i = 0; i < sizeof(answer) / sizeof(answer[0]); i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_GPU_REVOKE ||
			    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
			    strcmp(body.addr, "0000:01:00.0") != 0 ||
			    body.vendor != 0x10de || body.device != 0x28b8 ||
			    body.subvendor != 0x1458 ||
			    body.subdevice != 0x4108 ||
			    body.kind != HELPER_ROM_KIND_NIC)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			resp.status = answer[i];
			_exit(write(sv[1], &resp, sizeof(resp)) ==
			    (ssize_t)sizeof(resp) ? 0 : 1);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_gpu_revoke(&rom);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "gpu: GPU_REVOKE: the command and the GPU whole, its "
		    "record's kind");
		ASSERT(answer[i] <= HELPER_REVOKE_MAX ?
		    rv == (int)answer[i] : rv == -1,
		    "gpu: GPU_REVOKE: the answer returned, one past the "
		    "refusals refused");
	}
	ASSERT(strcmp(gpu_revoke_words(HELPER_REVOKE_OK), "record deleted") ==
	    0 && strncmp(gpu_revoke_words(HELPER_REVOKE_BUSY),
	    "refused", 7) == 0 && strcmp(gpu_revoke_words(
	    HELPER_REVOKE_MAX + 1), "refused: no answer") == 0,
	    "gpu: GPU_REVOKE's words, one past the codes none");
	PASS("gpu: GPU_REVOKE, its GPU and its answers");
}

/*
 * NIC_MEASURE against a fake monitor: START and APPROVE, each with its
 * card whole; each answer returned, one past HELPER_NICM_MAX refused
 * (-1); an address too long never sent; the words of each.
 */
static void
test_nic_measure(void)
{
	static const uint32_t		answer[] = { HELPER_NICM_OK,
					    HELPER_NICM_ROW, HELPER_NICM_BUSY,
					    HELPER_NICM_WRITE,
					    HELPER_NICM_MAX + 1 };
	struct helper_nic_measure	body;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	size_t				i;
	uint32_t			act;
	int				sv[2], status, rv;

	for (i = 0; i < sizeof(answer) / sizeof(answer[0]); i++) {
		act = i % 2 == 0 ? HELPER_NICM_START : HELPER_NICM_APPROVE;
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_NIC_MEASURE ||
			    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
			    body.act != act ||
			    strcmp(body.addr, "0000:59:00.0") != 0 ||
			    body.vendor != 0x8086 || body.device != 0x15f3)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			resp.status = answer[i];
			_exit(write(sv[1], &resp, sizeof(resp)) ==
			    (ssize_t)sizeof(resp) ? 0 : 1);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_nic_measure(act, "0000:59:00.0", 0x8086, 0x15f3);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "nic: NIC_MEASURE: the command, its act and its card");
		ASSERT(answer[i] <= HELPER_NICM_MAX ?
		    rv == (int)answer[i] : rv == -1,
		    "nic: NIC_MEASURE: the answer returned, one past the "
		    "refusals refused");
	}
	ASSERT(privsep_nic_measure(HELPER_NICM_START,
	    "0000:59:00.0-much-too-long", 0x8086, 0x15f3) == -1,
	    "nic: NIC_MEASURE: an address past its field never sent");
	ASSERT(strcmp(mon_nicm_answer(HELPER_NICM_OK), "OK") == 0 &&
	    strcmp(mon_nicm_answer(HELPER_NICM_GATE), "failed DMA checks") ==
	    0 && strcmp(mon_nicm_answer(HELPER_NICM_MAX + 1), "no monitor") ==
	    0, "nic: NIC_MEASURE's words, one past the codes no monitor");
	PASS("nic: NIC_MEASURE, its card and its answers");
}

/*
 * F9's m on the wire (privsep_nic_measure) through a fake monitor: the
 * card F9 asked about, START; the answer's word.
 */
static void
test_nic_f9(void)
{
	struct helper_nic_measure	body;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	int				sv[2], status, rv;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		ASSERT(0, "socketpair");
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
		    cmd.op != HELPER_OP_NIC_MEASURE ||
		    fake_readn(sv[1], &body, sizeof(body)) != 0 ||
		    body.act != HELPER_NICM_START ||
		    strcmp(body.addr, "0000:59:00.0") != 0 ||
		    body.device != 0x15f3)
			_exit(1);
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.pid = -1;
		resp.status = HELPER_NICM_BUSY;
		_exit(write(sv[1], &resp, sizeof(resp)) ==
		    (ssize_t)sizeof(resp) ? 0 : 1);
	}
	(void)close(sv[1]);
	privsep_monitor_fd = sv[0];
	privsep_async_test_revive();	/* a case before may kill it */
	rv = privsep_nic_measure(HELPER_NICM_START, "0000:59:00.0", 0x8086,
	    0x15f3);
	privsep_monitor_fd = -1;
	(void)close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
	    rv == HELPER_NICM_BUSY && strcmp(mon_nicm_answer((uint32_t)rv),
	    "busy") == 0, "f9: m on the wire, its card; the answer's word");
	PASS("nic: F9's measure on the wire");
}

/*
 * GPU_ROMS against a fake monitor: the bare command; 16 records whole;
 * each field out of range refused, zeroed.
 */
static void
test_gpu_roms(void)
{
	static struct helper_gpu_roms	r, sent;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	int				sv[2], i, k, status, rv;
	const int			cases = 13;

	for (i = 0; i < cases; i++) {
		memset(&sent, 0, sizeof(sent));
		sent.n = HELPER_GPU_ROMS;
		sent.more = 2;
		for (k = 0; k < HELPER_GPU_ROMS; k++) {
			(void)snprintf(sent.r[k].addr, sizeof(sent.r[k].addr),
			    "0000:%02x:00.0", k + 1);
			sent.r[k].vendor = 0x10de;
			sent.r[k].device = 0x28b8;
			sent.r[k].subvendor = 0x1458;
			sent.r[k].subdevice = 0x4108;
			sent.r[k].src = GPU_ROM_SRC_CARD;
			sent.r[k].len = 1 << 20;
			sent.r[k].watched = 62 * 1024;
			sent.r[k].when = 1793000000;
			sent.r[k].sha[0] = (uint8_t)k;
		}
		switch (i) {
		case 1:
			sent.n = HELPER_GPU_ROMS + 1;
			break;
		case 2:
			sent.status = HELPER_ROMS_MAX + 1;
			break;
		case 3:
			sent.status = HELPER_ROMS_NO_WORLD;
			break;
		case 4:
			sent.pad = 1;
			break;
		case 5:
			memset(sent.r[3].addr, '0', HELPER_GPU_ADDR);
			break;
		case 6:
			(void)strlcpy(sent.r[3].addr, "0000:01:00.0x",
			    HELPER_GPU_ADDR);
			break;
		case 7:
			sent.r[3].src = GPU_ROM_SRC_BOOT + 1;
			break;
		case 8:
			sent.r[3].kind = HELPER_ROM_KIND_NIC + 1;
			break;
		case 9:
			sent.r[3].subdevice = 0x10000;
			break;
		case 10:
			/* A NIC measured here, its source a card's ROM. */
			sent.r[3].kind = HELPER_ROM_KIND_NIC;
			break;
		case 11:
			sent.r[3].kind = HELPER_ROM_KIND_NIC;
			sent.r[3].src = GPU_ROM_SRC_NONE;
			sent.r[3].len = 0;
			break;
		case 12:
			/* Its record whole: no ROM, no size, its kernel. */
			sent.r[3].kind = HELPER_ROM_KIND_NIC;
			sent.r[3].src = GPU_ROM_SRC_NONE;
			sent.r[3].len = sent.r[3].watched = 0;
			break;
		default:
			break;
		}
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_GPU_ROMS)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			_exit(write(sv[1], &resp, sizeof(resp)) ==
			    (ssize_t)sizeof(resp) && write(sv[1], &sent,
			    sizeof(sent)) == (ssize_t)sizeof(sent) ? 0 : 1);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_gpu_roms(&r);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "gpu: GPU_ROMS: the bare command");
		if (i == 0 || i == 12)
			ASSERT(rv == 0 && memcmp(&r, &sent, sizeof(r)) == 0,
			    "gpu: GPU_ROMS: 16 records arrive whole, a NIC's "
			    "among them");
		else
			ASSERT(rv == -1 && r.n == 0 && r.r[0].addr[0] == '\0',
			    "gpu: GPU_ROMS: a field out of range refused, "
			    "zeroed");
	}
	PASS("gpu: GPU_ROMS, 16 records whole, each bad field refused, a "
	    "NIC's with a ROM's size refused");
}

/*
 * GPU_STATUS against a fake monitor: the bare command; 16 GPUs whole;
 * an unterminated drv cut; each code out of range refused, zeroed.
 */
static void
test_gpu_status(void)
{
	static struct helper_gpu_status	s, sent;
	struct helper_resp		resp;
	struct helper_cmd		cmd;
	pid_t				pid;
	int				sv[2], i, status, rv;
	const int			cases = 36;

	for (i = 0; i < cases; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			ASSERT(0, "socketpair");
		if ((pid = fork()) == 0) {
			(void)close(sv[0]);
			if (fake_readn(sv[1], &cmd, sizeof(cmd)) != 0 ||
			    cmd.magic != HELPER_MAGIC_REQ ||
			    cmd.version != HELPER_VERSION ||
			    cmd.op != HELPER_OP_GPU_STATUS)
				_exit(1);
			memset(&resp, 0, sizeof(resp));
			resp.magic = HELPER_MAGIC_RESP;
			resp.pid = -1;
			gpu_status_box(&sent);
			switch (i) {
			case 1:
				memset(sent.g[1].drv, 'n', HELPER_GPU_DRV);
				break;
			case 2:
				sent.n = HELPER_GPUS + 1;
				break;
			case 3:
				sent.g[0].row[0] = (uint16_t)gpu_nrows;
				break;
			case 4:
				sent.g[0].row[0] = sent.g[1].row[2];
				break;
			case 5:
				sent.g[1].first = 9;
				break;
			case 6:
				sent.g[1].paths |= GPU_SRIOV;
				break;
			case 7:
				sent.g[1].where = 9;
				break;
			case 8:
				sent.g[1].held = 2;
				break;
			case 9:
				sent.g[1].fails = 1U << 9;
				break;
			case 10:
				sent.g[1].unproven = 1U << 9;
				break;
			case 11:
				sent.g[1].fails = 1;
				break;
			case 12:
				sent.g[1].unproven = 1;
				break;
			case 13:
				sent.g[2].unproven = 1U << 3;
				break;
			case 14:
				sent.g[1].ats = HELPER_ATS_ON;
				break;
			case 15:
				sent.pad = 1;
				break;
			case 16:
				memset(sent.g[1].addr, '0', HELPER_GPU_ADDR);
				break;
			case 17:
				sent.box = GPU_BOX_MAX + 1;
				break;
			case 18:
				sent.more = HELPER_GPU_MORE + 1;
				break;
			case 19:
				(void)strlcpy(sent.g[1].addr, "0000:01:00.0x",
				    HELPER_GPU_ADDR);
				break;
			case 20:
				sent.g[1].where = 0;
				break;
			case 21:
				sent.hangs.shared = HELPER_SHARED_WEDGE + 1;
				break;
			case 22:
				sent.hangs.nlast = HELPER_HANGS_LAST + 1;
				break;
			case 23:
				memset(sent.hangs.why, 'w', HELPER_HANG_WHY);
				break;
			case 24:
				sent.hangs.last[1].kind = HELPER_HANG_DOM0 + 1;
				break;
			case 25:
				sent.hangs.last[0].name[0] = '\0';
				break;
			case 26:
				(void)strlcpy(sent.hangs.last[1].name, "x",
				    HELPER_HANG_NAME);
				break;
			case 27:
				memset(sent.hangs.last[0].name, 'n',
				    HELPER_HANG_NAME);
				break;
			case 28:
				sent.g[1].cls = 0x04;
				break;
			case 29:
				sent.g[1].hand = GPU_HAND_ENDED + 1;
				break;
			case 30:
				sent.g[1].hand_why = GPU_HELD_MAX + 1;
				break;
			case 31:
				sent.g[1].hand_check = 9;
				break;
			case 32:
				sent.g[1].rom_src = GPU_ROM_SRC_BOOT + 1;
				break;
			case 33:
				sent.g[1].refused = 1U << 3;
				break;
			case 34:
				sent.g[1].rom_kib = sent.g[1].bar_kib + 1;
				break;
			case 35:
				memset(sent.g[1].user, 'u', HELPER_GPU_USER);
				break;
			default:
				break;
			}
			if (write(sv[1], &resp, sizeof(resp)) !=
			    (ssize_t)sizeof(resp) ||
			    write(sv[1], &sent, sizeof(sent)) !=
			    (ssize_t)sizeof(sent))
				_exit(1);
			_exit(0);
		}
		(void)close(sv[1]);
		privsep_monitor_fd = sv[0];
		privsep_async_test_revive();	/* a case before may kill it */
		rv = privsep_gpu_status(&s);
		privsep_monitor_fd = -1;
		(void)close(sv[0]);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "the request on the wire was malformed");
		if (i == 0) {
			gpu_status_box(&sent);
			ASSERT(rv == 0 && s.n == HELPER_GPUS &&
			    memcmp(&s, &sent, sizeof(s)) == 0,
			    "16 GPUs arrive whole");
			ASSERT(s.g[0].where == GPU_DISPLAY &&
			    (s.g[0].paths & GPU_GFXVM) &&
			    (s.g[0].paths & GPU_NCTX) &&
			    s.g[0].row[0] != GPU_ROW_NONE &&
			    gpu_rows[s.g[0].row[0]].state == GPU_ALLOWED,
			    "Meteor Lake: the gfx VM and native context given, "
			    "both rows carried");
			ASSERT(s.g[1].paths == GPU_VFIO &&
			    s.g[2].paths == 0 && s.g[2].first == 3 &&
			    s.g[3].paths == 0 && s.g[3].unproven == 1U << 8 &&
			    s.g[4].first == GPU_GATE_NOT_RUN,
			    "the Ada passed: VFIO; failed, unproven, not run: "
			    "none");
			ASSERT(s.g[0].cls == GPU_CLASS_DISPLAY &&
			    s.g[5].cls == GPU_CLASS_ACCEL,
			    "each GPU's class carried: F9's \"gpu\", an "
			    "NPU's \"accel\"");
			ASSERT(s.g[1].hand == GPU_HAND_IN_USE &&
			    s.g[1].proven == (1U << 3 | 1U << 5) &&
			    s.g[1].rom_src == GPU_ROM_SRC_CARD &&
			    s.g[1].rom_kib == 62 && s.g[1].bar_kib == 1024 &&
			    strcmp(s.g[1].user, "work") == 0,
			    "the hand-off carried: in use by work, the "
			    "probe's proofs, the ROM's source and lengths");
		} else if (i == 1) {
			ASSERT(rv == 0 && strlen(s.g[1].drv) ==
			    HELPER_GPU_DRV - 1, "an unterminated drv is cut");
		} else {
			ASSERT(rv == -1 && s.n == 0 && s.box == 0,
			    "a code out of range: the reply refused, zeroed");
		}
	}
	PASS("gpu: GPU_STATUS, 16 GPUs whole, the hand-off's fields; each "
	    "bad code refused");
}

/*
 * F9's hang part (gpu_hang_line) from the fixture status: the shared
 * paths' state for each word, the counts, the lost and full resets, the
 * last hangs newest first, nothing past them; the record's size.
 */
static void
test_gpu_hang_lines(void)
{
	static struct helper_gpu_status	s;
	static const char *const	want[] = {
		"shared paths: on",
		"VM 3, container 0, dom0 0, no one 1",
		"records lost 1, full resets 2",
		"41.200 s  VM work",
		"3.000 s  no one",
	};
	char				buf[256];
	size_t				k;
	int				ok = 1;

	ASSERT(sizeof(struct helper_gpu_status) == 16 + 16 * 104 + 768,
	    "gpu: GPU_STATUS's record is its 16 GPUs and its hang part");
	gpu_status_box(&s);
	for (k = 0; k < sizeof(want) / sizeof(want[0]); k++)
		if (!gpu_hang_line(&s.hangs, (int)k, buf, sizeof(buf)) ||
		    strcmp(buf, want[k]) != 0) {
			printf("    line %zu: \"%s\"\n", k, buf);
			ok = 0;
		}
	ASSERT(ok && !gpu_hang_line(&s.hangs, 5, buf, sizeof(buf)) &&
	    !gpu_hang_line(&s.hangs, -1, buf, sizeof(buf)),
	    "gpu: F9's hang lines from a fixture status, nothing past them");
	s.hangs.shared = HELPER_SHARED_ON;
	ok = gpu_hang_line(&s.hangs, 0, buf, sizeof(buf)) &&
	    strcmp(buf, "shared paths: on") == 0;
	s.hangs.shared = HELPER_SHARED_BOX;
	(void)strlcpy(s.hangs.why, "engine rcs0's preempt timeout is 640 ms, "
	    "not 100", sizeof(s.hangs.why));
	ok = ok && gpu_hang_line(&s.hangs, 0, buf, sizeof(buf)) &&
	    strcmp(buf, "shared paths: off: box engine rcs0's preempt "
	    "timeout is 640 ms, not 100") == 0;
	s.hangs.shared = HELPER_SHARED_TRIP;
	ok = ok && gpu_hang_line(&s.hangs, 0, buf, sizeof(buf)) &&
	    strcmp(buf, "shared paths: off: 3 hangs/min, no VM named") == 0;
	s.hangs.shared = HELPER_SHARED_WEDGE;
	ok = ok && gpu_hang_line(&s.hangs, 0, buf, sizeof(buf)) &&
	    strcmp(buf, "shared paths: off: GPU wedged") == 0;
	s.hangs.shared = HELPER_SHARED_WEDGE + 1;
	ok = ok && !gpu_hang_line(&s.hangs, 0, buf, sizeof(buf));
	memset(s.hangs.count, 0, sizeof(s.hangs.count));
	s.hangs.lost = s.hangs.full = s.hangs.nlast = 0;
	s.hangs.shared = HELPER_SHARED_ON;
	ok = ok && gpu_hang_line(&s.hangs, 0, buf, sizeof(buf)) &&
	    strcmp(buf, "none this boot") == 0 &&
	    gpu_hang_line(&s.hangs, 1, buf, sizeof(buf)) &&
	    strcmp(buf, "shared paths: on") == 0 &&
	    !gpu_hang_line(&s.hangs, 2, buf, sizeof(buf));
	ASSERT(ok, "gpu: the shared paths' state in each word; a bad one "
	    "none; no hangs: their word, the paths' state");
	PASS("gpu: F9's hang part from a fixture status");
}

static void
test_gpu_hold(void)
{
	gpu_cases();
	box_cases();
	display_cases();
	held_cases();
	code_cases();
	gate_cases();
	unit_cases();
	nuc_cases();
	nuc_wifi_gate_cases();
	net_why_cases();
	shared_status_cases();
	swmtool_cases();
	test_gpu_status();
	test_gpu_approve();
	test_gpu_revoke();
	test_nic_measure();
	test_nic_f9();
	test_gpu_roms();
	test_gpu_hang_lines();
	gpu_root_rm();
}

