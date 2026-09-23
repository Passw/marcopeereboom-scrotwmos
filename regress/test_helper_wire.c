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
 * test_helper_wire — round-trip tests for privsep helper wire format.
 */

#include "lib/libsession/helper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int	pass_count;
static int	fail_count;

#define ASSERT(cond, msg) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL %s:%d: %s\n",			\
		    __func__, __LINE__, msg);				\
		fail_count++;						\
		return;							\
	}								\
} while (0)

#define ASSERT_STR(a, b, msg) do {					\
	const char *_a = (a), *_b = (b);				\
	if (_a == NULL && _b == NULL) break;				\
	if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {		\
		fprintf(stderr, "FAIL %s:%d: %s (\"%s\" != \"%s\")\n",	\
		    __func__, __LINE__, msg,				\
		    _a ? _a : "(null)", _b ? _b : "(null)");		\
		fail_count++;						\
		return;							\
	}								\
} while (0)

#define PASS(name) do {							\
	printf("  PASS  %s\n", name);					\
	pass_count++;							\
} while (0)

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
	in.net = SESSION_NET_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.magic == HELPER_MAGIC_REQ, "bad magic");
	ASSERT(hdr.version == HELPER_VERSION, "bad version");
	ASSERT(hdr.nstrings == 8, "expected 8 strings for bus mode");
	ASSERT(hdr.nargv == 0, "bus mode should have nargv=0");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "test", "name mismatch");
	ASSERT_STR(out.rootfs, "/var/rootfs/test", "rootfs mismatch");
	ASSERT_STR(out.image, "/srv/enc/test.img", "image mismatch");
	ASSERT_STR(out.daemon_path, "/usr/bin/scrotwmd", "daemon_path mismatch");
	ASSERT(out.net == SESSION_NET_NONE, "net mismatch");
	ASSERT(out.gpu == 0, "gpu should be 0");
	ASSERT(out.nmounts == 0, "nmounts should be 0");
	ASSERT(out.nenvp == 0, "nenvp should be 0");
	ASSERT(out.argv == NULL, "argv should be NULL in bus mode");

	free(strtab);
	PASS("test_bus_mode_minimal");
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
	in.net = SESSION_NET_LOOPBACK;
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
	in.vm_ram = 3ULL << 30;

	/* Mounts. */
	in.mounts[0].src = "/home/user/code";
	in.mounts[0].dst = "/home/user/code";
	in.mounts[0].flags = SESSION_MOUNT_RW;
	in.mounts[1].src = "/home/user/.ssh";
	in.mounts[1].dst = "/home/user/.ssh";
	in.mounts[1].flags = SESSION_MOUNT_RO;
	in.nmounts = 2;

	/* Environment. */
	in.envp[0] = "TERM=xterm-256color";
	in.envp[1] = "LANG=en_US.UTF-8";
	in.nenvp = 2;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nstrings == 8 + 4 + 2, "expected 14 strings");
	ASSERT(hdr.nmounts == 2, "nmounts");
	ASSERT(hdr.nenvp == 2, "nenvp");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "banking", "name");
	ASSERT_STR(out.rootfs, "/var/scrotwm/rootfs/banking", "rootfs");
	ASSERT(out.image == NULL, "image should be NULL when unset");
	ASSERT_STR(out.daemon_path, "/usr/bin/scrotwmd", "daemon_path");
	ASSERT(out.gpu == 1, "gpu");
	ASSERT(out.net == SESSION_NET_LOOPBACK, "net");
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
	ASSERT(out.vm_ram == (3ULL << 30), "vm_ram");

	ASSERT(out.nmounts == 2, "nmounts");
	ASSERT_STR(out.mounts[0].src, "/home/user/code", "mount[0].src");
	ASSERT_STR(out.mounts[0].dst, "/home/user/code", "mount[0].dst");
	ASSERT(out.mounts[0].flags == SESSION_MOUNT_RW, "mount[0].flags");
	ASSERT_STR(out.mounts[1].src, "/home/user/.ssh", "mount[1].src");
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
	in.net = SESSION_NET_HOST;
	in.argv = argv;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.nargv == 3, "expected 3 argv entries");
	ASSERT(hdr.nstrings == 8 + 3, "expected 11 strings");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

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
	in.net = SESSION_NET_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	/* Three named empty, image, a VM's three paths and share_dir unnamed:
	 * eight NULs. */
	ASSERT(hdr.str_total == 8, "8 empty strings = 8 NUL bytes");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "", "name");
	ASSERT_STR(out.rootfs, "", "rootfs");
	ASSERT_STR(out.daemon_path, "", "daemon_path");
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
	in.net = SESSION_NET_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);

	ASSERT_STR(out.name, "", "NULL serialized as empty");
	ASSERT_STR(out.rootfs, "", "NULL serialized as empty");
	ASSERT_STR(out.daemon_path, "", "NULL serialized as empty");

	free(strtab);
	PASS("test_null_strings");
}

/* --- data_key (encrypted image key travels in the header) ---------------- */

static void
test_data_key(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];
	uint8_t			 key[SESSION_DATA_KEY_LEN];
	size_t			 i;

	for (i = 0; i < sizeof(key); i++)
		key[i] = (uint8_t)(0xC0 + i);

	memset(&in, 0, sizeof(in));
	in.name = "vault";
	in.image = "/srv/enc/vault.img";
	in.kind = SESSION_KIND_CONTAINER;
	in.have_data_key = 1;
	memcpy(in.data_key, key, sizeof(key));

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	/* The key rides the fixed header, not the string table. */
	ASSERT(hdr.have_data_key == 1, "have_data_key not set in header");
	ASSERT(memcmp(hdr.data_key, key, sizeof(key)) == 0,
	    "data_key not in header");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT(out.have_data_key == 1, "have_data_key lost");
	ASSERT(memcmp(out.data_key, key, sizeof(key)) == 0,
	    "data_key roundtrip mismatch");

	free(strtab);
	PASS("test_data_key");
}

static void
test_no_data_key(void)
{
	struct session_config	in, out;
	struct helper_req	hdr;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[256];
	uint8_t			 zero[SESSION_DATA_KEY_LEN];

	memset(zero, 0, sizeof(zero));

	memset(&in, 0, sizeof(in));
	in.name = "plain";
	in.rootfs = "/var/rootfs/plain";
	in.net = SESSION_NET_NONE;

	ASSERT(helper_req_serialize(&in, &hdr, &strtab, &strtab_len) == 0,
	    "serialize failed");
	ASSERT(hdr.have_data_key == 0, "have_data_key should be 0");
	ASSERT(memcmp(hdr.data_key, zero, sizeof(zero)) == 0,
	    "data_key should be zero when unset");

	ASSERT(helper_req_deserialize(&hdr, strtab, strtab_len,
	    &out, errbuf, sizeof(errbuf)) == 0, errbuf);
	ASSERT(out.have_data_key == 0, "have_data_key should stay 0");
	ASSERT(memcmp(out.data_key, zero, sizeof(zero)) == 0,
	    "data_key should stay zero");

	free(strtab);
	PASS("test_no_data_key");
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
	in.net = SESSION_NET_NONE;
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
	ASSERT(hdr.nstrings == 8 + 2 * SESSION_MOUNTS_MAX,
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
	ASSERT(hdr.nstrings == 8, "expected 8 strings");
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
	in.net = SESSION_NET_NONE;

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
	in.net = SESSION_NET_NONE;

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

/* --- main ---------------------------------------------------------------- */

int
main(void)
{
	printf("=== helper_wire round-trip tests ===\n");

	test_bus_mode_minimal();
	test_full_config();
	test_custom_mode();
	test_empty_strings();
	test_null_strings();
	test_data_key();
	test_no_data_key();
	test_max_mounts();
	test_bad_magic();
	test_bad_version();
	test_truncated_strtab();
	test_nstrings_mismatch();
	test_vm_files();
	test_nmounts_overflow();

	printf("\n%d passed, %d failed\n", pass_count, fail_count);
	return (fail_count > 0 ? 1 : 0);
}
