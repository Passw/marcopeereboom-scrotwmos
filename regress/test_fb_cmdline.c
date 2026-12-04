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
 * The guest's command-line parser.
 *
 * This is the one input the agent gets that did not come from us, so
 * the cases here are mostly refusals.  Each of them is a mistake the
 * parser made at some point and would make again if the check that
 * caught it were removed.
 */

#include "kernel/fb_cmdline.h"
#include "tally.h"

#include <stdio.h>
#include <string.h>


int
main(void)
{
	static const struct {
		const char	*line;
		const char	*why;
	} bad[] = {
	    { NULL,				"a NULL line" },
	    { "",				"an empty line" },
	    { "console=ttyS0",			"a line without the token" },
	    { "notswm_fb=16K@0x1000",		"the token as a suffix of another" },
	    { "init=/bin/shswm_fb=16K@0x1000",	"the token glued to a value" },
	    { "swm_fb=",			"the token with nothing after it" },
	    { "swm_fb=0K@0x1000",		"a zero-sized window" },
	    { "swm_fb=16@0x1000",		"a size missing its unit" },
	    { "swm_fb=16K0x1000",		"a size missing the separator" },
	    { "swm_fb=16K@1000",		"an address missing its base" },
	    { "swm_fb=16K@0x0",			"an address of zero" },
	    { "swm_fb=16K@0x1001",		"an unaligned address" },
	    { "swm_fb=abcK@0x1000",		"a non-numeric size" },
	    { "swm_fb=16K@0xzzzz",		"a non-numeric address" },
	    { "swm_fb=99999999K@0x1000",	"a window larger than we allow" },
	    { "swm_fb=65537K@0x1000",		"a window one KiB past the region" },
	    { "swm_fb=18014398509481984K@0x1000",
	      "a size chosen to overflow the multiply" },
	    { "swm_fb=16K@0x1000junk",		"trailing junk on the token" },
	    { "swm_fb=16K@0x-1000",		"a signed address" },
	    { "swm_fb=16K@0x+1000",		"an address with a plus" },
	    { "swm_fb=16K@0x 1000",		"an address behind a space" },
	    { "swm_fb=-16K@0x1000",		"a signed size" },
	    { "swm_fb=+16K@0x1000",		"a size with a plus" },
	    { "swm_fb= 16K@0x1000",		"a size behind a space" },
	};
	static const struct {
		const char	*line;
		const char	*why;
	} bad_user[] = {
	    { NULL,				"a NULL line" },
	    { "",				"an empty line" },
	    { "swm_user=",			"the token with nothing after it" },
	    { "swm_user=vm1",			"a name with no ids" },
	    { "swm_user=vm1:824231",		"a name with one id" },
	    { "swm_user=vm1:0:1000",		"a uid of zero" },
	    { "swm_user=vm1:824231:0",	"a gid of zero" },
	    { "swm_user=vm1:-1:1000",		"a negative uid" },
	    { "swm_user=vm1:+1000:1000",	"a signed uid" },
	    { "swm_user=vm1: 1000:1000",	"a uid after a space" },
	    { "swm_user=vm1:4294967295:1000",	"the no-user uid" },
	    { "swm_user=vm1:99999999999:1000",	"a uid past 32 bits" },
	    { "swm_user=vm1:1000:1000",		"a uid the volume's passwd could know" },
	    { "swm_user=vm1:499999:500000",	"a uid one below the floor" },
	    { "swm_user=vm1:500000:4294967295",	"a gid of the no-user id" },
	    { "swm_user=vm1:824231:824231x",	"trailing junk on the gid" },
	    { "swm_user=vm1:824231:824231:1",	"a fourth field" },
	    { "swm_user=:1000:1000",		"an empty name" },
	    { "swm_user=a/b:1000:1000",		"a slash in the name" },
	    { "swm_user=..:1000:1000",		"a traversal as the name" },
	    { "swm_user=.x:1000:1000",		"a hidden name" },
	    { "swm_user=-x:1000:1000",		"a name that is an option" },
	    { "swm_user=a b:1000:1000",		"a space in the name" },
	    { "swm_user=abcdefghijklmnopqrstuvwxyz0123456:1000:1000",
	      "a name of 33 bytes" },
	    { "notswm_user=vm1:1000:1000",	"the token as a suffix of another" },
	    { "init=/bin/shswm_user=vm1:1000:1000",
	      "the token glued to a value" },
	};
	char		user[SESSION_USER_MAX + 1];
	uint64_t	base, size;
	uint32_t	uid, gid;
	size_t		i;
	int		ok = 1;

	tally_plan(46);
	printf("--- test_fb_cmdline ---\n");

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		base = size = 0;
		if (fb_cmdline_parse(bad[i].line, &base, &size) == 0) {
			printf("    accepted: %s (%s)\n",
			    bad[i].line == NULL ? "(null)" : bad[i].line,
			    bad[i].why);
			ok = 0;
		}
	}
	tally_check(ok, "every malformed command line is refused");

	/* The shapes that must work, including the real one. */
	base = size = 0;
	tally_check(fb_cmdline_parse("swm_fb=65536K@0xe0000000", &base,
	    &size) == 0 &&
	    base == 0xe0000000ULL && size == 65536ULL * 1024 &&
	    size == BUS_SHM_REGION_SIZE,
	    "the token alone is accepted, at exactly the region's size");

	base = size = 0;
	tally_check(fb_cmdline_parse("console=ttyS0 panic=-1 swm_fb=65536K@0xe0000000",
	    &base, &size) == 0 && base == 0xe0000000ULL,
	    "the whole line the VMM writes today");

	base = size = 0;
	tally_check(fb_cmdline_parse("swm_fb=4K@0x1000 console=ttyS0",
	    &base, &size) == 0 && size == 4096,
	    "a parameter that is not last still parses");

	/* The user token: the session_uid the launcher was given. */
	ok = 1;
	for (i = 0; i < sizeof(bad_user) / sizeof(bad_user[0]); i++) {
		uid = gid = 0;
		if (user_cmdline_parse(bad_user[i].line, user, sizeof(user),
		    &uid, &gid) == 0) {
			printf("    accepted: %s (%s)\n",
			    bad_user[i].line == NULL ? "(null)" :
			    bad_user[i].line, bad_user[i].why);
			ok = 0;
		}
	}
	tally_check(ok, "every malformed user token is refused");

	uid = gid = 0;
	tally_check(user_cmdline_parse("swm_user=vm1:824231:824231", user,
	    sizeof(user),
	    &uid, &gid) == 0 && strcmp(user, "vm1") == 0 &&
	    uid == 824231 && gid == 824231,
	    "the user token alone is accepted");

	uid = gid = 0;
	tally_check(user_cmdline_parse("swm_user=a.b_c-9:500000:4294967294 console=ttyS0",
	    user, sizeof(user), &uid, &gid) == 0 &&
	    strcmp(user, "a.b_c-9") == 0 && uid == SESSION_UID_FLOOR &&
	    gid == 0xFFFFFFFEUL,
	    "every allowed character, the floor and the highest valid id");

	/* The guest's real input: /proc/cmdline ends in a newline. */
	base = size = 0;
	uid = gid = 0;
	tally_check(fb_cmdline_parse("console=ttyS0 swm_fb=65536K@0xe0000000\n",
	    &base, &size) == 0 && base == 0xe0000000ULL &&
	    user_cmdline_parse("console=ttyS0 swm_user=vm1:824231:824231\n",
	    user, sizeof(user), &uid, &gid) == 0 && uid == 824231,
	    "a token last on the line, before the newline /proc/cmdline ends in");

	uid = gid = 0;
	tally_check(user_cmdline_parse("swm_user=vm1:824231:824231", user, 4,
	    &uid, &gid) ==
	    -1, "a name buffer too small for any name is refused");

	base = size = 0;
	uid = gid = 0;
	tally_check(fb_cmdline_parse("console=ttyS0 panic=-1 "
	    "swm_fb=65536K@0xe0000000 swm_user=vm1:824231:824231",
	    &base, &size) == 0 && base == 0xe0000000ULL &&
	    user_cmdline_parse("console=ttyS0 panic=-1 "
	    "swm_fb=65536K@0xe0000000 swm_user=vm1:824231:824231",
	    user, sizeof(user), &uid, &gid) == 0 && uid == 824231,
	    "the whole line the VMM writes, both tokens");

	base = size = 0;
	tally_check(fb_cmdline_parse(
	    "console=ttyS0 virtio_mmio.device=4K@0xd0000000:5 "
	    "virtio_mmio.device=4K@0xd0001000:6 swm_fb=65536K@0xe0000000",
	    &base, &size) == 0 && base == 0xe0000000ULL,
	    "it is found among other parameters");

	/* The share token now carries the group id the guest joins. */
	tally_check(share_cmdline_gid("console=ttyS0 swm_share=500500") == 500500 &&
	    share_cmdline_gid("console=ttyS0 swm_share=500500\n") == 500500 &&
	    share_cmdline_gid("swm_share=500500 swm_user=vm1:500000:500000")
	    == 500500,
	    "swm_share=<gid> yields the gid, whole, wherever it sits");
	tally_check(share_cmdline_present("console=ttyS0 swm_share=500500") == 1 &&
	    share_cmdline_present("swm_share=500001 swm_user=vm1:500000:500000")
	    == 1,
	    "a valid share group means the machine has a share");
	/*
	 * Below the floor, zero, negative, glued, empty, behind a space, out
	 * of range or absent: no group, so no share.  The floor gate is
	 * share_cmdline_gid's own (cmdline_id, >= SESSION_UID_FLOOR); the
	 * launcher additionally refuses a gid that names a real host group.
	 */
	tally_check(share_cmdline_gid("console=ttyS0 panic=-1") == 0 &&
	    share_cmdline_gid("swm_share=0") == 0 &&
	    share_cmdline_gid("swm_share=1") == 0 &&
	    share_cmdline_gid("swm_share=12") == 0 &&
	    share_cmdline_gid("swm_share=-5") == 0 &&
	    share_cmdline_gid("swm_share=") == 0 &&
	    share_cmdline_gid("swm_share= 500500") == 0 &&
	    share_cmdline_gid("swm_share=500500x") == 0 &&
	    share_cmdline_gid("noswm_share=500500") == 0 &&
	    share_cmdline_gid("swm_share=4294967295") == 0 &&
	    share_cmdline_gid(NULL) == 0,
	    "a below-floor, off, malformed, empty, spaced or absent token "
	    "is no share");
	tally_check(gpu_cmdline_compute("console=hvc0 swm_gpu=compute") == 1 &&
	    gpu_cmdline_compute("swm_gpu=compute swm_user=vm1:500002:500002")
	    == 1 && gpu_cmdline_compute("swm_gpu=compute\n") == 1 &&
	    gpu_cmdline_compute("console=hvc0 swm_gpu=graphics") == 0 &&
	    gpu_cmdline_compute("swm_gpu=computer") == 0 &&
	    gpu_cmdline_compute("swm_gpu=") == 0 &&
	    gpu_cmdline_compute("noswm_gpu=compute") == 0 &&
	    gpu_cmdline_compute("console=hvc0") == 0 &&
	    gpu_cmdline_compute(NULL) == 0,
	    "swm_gpu=compute, whole, is compute; another value, a longer "
	    "word, a suffix or no token is not");
	{
		char	pe[128], two[8];

		tally_check(share_cmdline_peers("console=ttyS0 swm_share=510000 "
		    "swm_share_peers=ab:500001,vm1:500002 swm_user=vm1:500002:"
		    "500002", pe, sizeof(pe)) == 0 &&
		    strcmp(pe, "ab:500001,vm1:500002") == 0 &&
		    share_cmdline_peers("swm_share_peers=ab:500001\n", pe,
		    sizeof(pe)) == 0 && strcmp(pe, "ab:500001") == 0,
		    "swm_share_peers= is the share's sessions, whole");
		tally_check(share_cmdline_peers("swm_share=510000", pe,
		    sizeof(pe)) == -1 && pe[0] == '\0' &&
		    share_cmdline_peers("swm_share_peers=", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("swm_share_peers=root:0;x", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("swm_share_peers=-ab:500001", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("swm_share_peers=ab:12", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("swm_share_peers=ab:500001,", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("noswm_share_peers=ab:500001", pe,
		    sizeof(pe)) == -1 &&
		    share_cmdline_peers("swm_share_peers=ab:500001", two,
		    sizeof(two)) == -1 && two[0] == '\0' &&
		    share_cmdline_peers(NULL, pe, sizeof(pe)) == -1,
		    "an absent, empty, foreign, dashed, below-floor, "
		    "trailing, glued or too-long peer list names none");
	}
	tally_check(share_cmdline_present("swm_share=1") == 0 &&
	    share_cmdline_present("console=ttyS0 panic=-1") == 0 &&
	    share_cmdline_present(NULL) == 0,
	    "no valid group means no share");

	/* The net role: only -T writes it, one closed value, whole. */
	tally_check(net_role_cmdline("console=ttyS0 quiet swm_net=trunk") ==
	    NET_ROLE_TRUNK &&
	    net_role_cmdline("swm_net=trunk console=ttyS0") == NET_ROLE_TRUNK &&
	    net_role_cmdline("panic=-1 swm_net=trunk\n") == NET_ROLE_TRUNK,
	    "swm_net=trunk is the trunk, wherever it sits");
	tally_check(net_role_cmdline("console=ttyS0 panic=-1") == NET_ROLE_NONE &&
	    net_role_cmdline("noswm_net=trunk") == NET_ROLE_NONE &&
	    net_role_cmdline(NULL) == NET_ROLE_NONE,
	    "no swm_net token is no role: a client");
	tally_check(net_role_cmdline("swm_net=trunkX") == -1 &&
	    net_role_cmdline("swm_net=trunk2 x") == -1 &&
	    net_role_cmdline("swm_net=router") == -1 &&
	    net_role_cmdline("swm_net=") == -1 &&
	    net_role_cmdline("swm_net= trunk") == -1 &&
	    net_role_cmdline("swm_net=Trunk") == -1 &&
	    net_role_cmdline("swm_net=trunk swm_net=trunk") == -1,
	    "an unknown, tailed, empty or repeated role is refused (-1)");

	/* dev.vm's link: only -L writes it, beside the trunk's role. */
	tally_check(net_devvm_cmdline("swm_net=trunk swm_devvm=1") == 1 &&
	    net_devvm_cmdline("swm_net=trunk") == 0 &&
	    net_devvm_cmdline("swm_devvm=0") == -1 &&
	    net_devvm_cmdline("swm_devvm=1 swm_devvm=1") == -1 &&
	    gfx_role_cmdline("swm_gfx=trunk swm_devvm=1") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_devvm=1") == -1,
	    "swm_devvm=1 is dev.vm's link; another word or twice -1; never "
	    "beside the gfx or the device role");

	/* The gfx VM's role: only -W writes it, alone of the roles. */
	tally_check(gfx_role_cmdline("console=hvc0 panic=-1 swm_gfx=trunk") ==
	    GFX_ROLE_TRUNK &&
	    gfx_role_cmdline("swm_gfx=trunk\n") == GFX_ROLE_TRUNK,
	    "swm_gfx=trunk is the gfx VM");
	tally_check(gfx_role_cmdline("console=hvc0 swm_net=trunk") ==
	    GFX_ROLE_NONE && gfx_role_cmdline("noswm_gfx=trunk") ==
	    GFX_ROLE_NONE && gfx_role_cmdline(NULL) == GFX_ROLE_NONE,
	    "no swm_gfx token is no gfx role");
	tally_check(gfx_role_cmdline("swm_gfx=trunkX") == -1 &&
	    gfx_role_cmdline("swm_gfx=") == -1 &&
	    gfx_role_cmdline("swm_gfx=trunk swm_gfx=trunk") == -1,
	    "an unknown, tailed, empty or repeated gfx role is refused");
	tally_check(gfx_role_cmdline("swm_gfx=trunk swm_net=trunk") == -1 &&
	    gfx_role_cmdline("swm_dns=9.9.9.9 swm_gfx=trunk") == -1 &&
	    gfx_role_cmdline("swm_gfx=trunk swm_ntp=1.1.1.1") == -1 &&
	    gfx_role_cmdline("swm_gfx=trunk swm_share=600") == -1 &&
	    gfx_role_cmdline("swm_gfx=trunk swm_user=a:500000:500000") ==
	    -1 && gfx_role_cmdline("swm_fb=8192K@0x100000000 swm_gfx=trunk")
	    == -1 && gfx_role_cmdline("swm_gfx=trunk swm_dev=usb") == -1,
	    "the gfx role beside another machine's word is refused");

	/* The device VM's role: only -O writes it, alone of the roles. */
	tally_check(dev_role_cmdline("console=hvc0 panic=-1 swm_dev=usb") ==
	    DEV_ROLE_USB && dev_role_cmdline("swm_dev=usb\n") == DEV_ROLE_USB,
	    "swm_dev=usb is the device VM");
	tally_check(dev_role_cmdline("console=hvc0 swm_net=trunk") ==
	    DEV_ROLE_NONE && dev_role_cmdline("noswm_dev=usb") ==
	    DEV_ROLE_NONE && dev_role_cmdline(NULL) == DEV_ROLE_NONE,
	    "no swm_dev token is no device role");
	tally_check(dev_role_cmdline("swm_dev=usbX") == -1 &&
	    dev_role_cmdline("swm_dev=") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_dev=usb") == -1,
	    "an unknown, tailed, empty or repeated device role is refused");
	tally_check(dev_role_cmdline("swm_dev=usb swm_net=trunk") == -1 &&
	    dev_role_cmdline("swm_dns=9.9.9.9 swm_dev=usb") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_ntp=1.1.1.1") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_gfx=trunk") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_share=600") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_user=a:500000:500000") == -1 &&
	    dev_role_cmdline("swm_fb=8192K@0x100000000 swm_dev=usb") == -1,
	    "the device role beside another machine's word is refused");

	/* The disk VM's role: only -x writes it, with its user's word. */
	tally_check(disk_role_cmdline("console=hvc0 swm_user=a:500000:500000 "
	    "swm_disk=fuse") == DISK_ROLE_FUSE &&
	    disk_role_cmdline("swm_disk=fuse\n") == DISK_ROLE_FUSE,
	    "swm_disk=fuse is the disk VM, its user beside it");
	tally_check(disk_role_cmdline("console=hvc0 swm_dev=usb") ==
	    DISK_ROLE_NONE && disk_role_cmdline("noswm_disk=fuse") ==
	    DISK_ROLE_NONE && disk_role_cmdline(NULL) == DISK_ROLE_NONE,
	    "no swm_disk token is no disk role");
	tally_check(disk_role_cmdline("swm_disk=fuseX") == -1 &&
	    disk_role_cmdline("swm_disk=") == -1 &&
	    disk_role_cmdline("swm_disk=fuse swm_disk=fuse") == -1,
	    "an unknown, tailed, empty or repeated disk role is refused");
	tally_check(disk_role_cmdline("swm_disk=fuse swm_net=trunk") == -1 &&
	    disk_role_cmdline("swm_dns=9.9.9.9 swm_disk=fuse") == -1 &&
	    disk_role_cmdline("swm_disk=fuse swm_ntp=1.1.1.1") == -1 &&
	    disk_role_cmdline("swm_disk=fuse swm_gfx=trunk") == -1 &&
	    disk_role_cmdline("swm_disk=fuse swm_dev=usb") == -1 &&
	    disk_role_cmdline("swm_disk=fuse swm_share=600") == -1 &&
	    disk_role_cmdline("swm_fb=8192K@0x100000000 swm_disk=fuse") == -1,
	    "the disk role beside another machine's word is refused");
	tally_check(gfx_role_cmdline("swm_gfx=trunk swm_disk=fuse") == -1 &&
	    dev_role_cmdline("swm_dev=usb swm_disk=fuse") == -1,
	    "the gfx and device roles beside swm_disk are refused");

	/* The clients' resolver the operator named: absent, one, bad. */
	{
		uint32_t	a = 0;

		tally_check(net_dns_cmdline("console=ttyS0 swm_net=trunk",
		    &a) == 0 &&
		    net_dns_cmdline("noswm_dns=9.9.9.9", &a) == 0 &&
		    net_dns_cmdline(NULL, &a) == 0,
		    "no swm_dns token: none named");
		tally_check(net_dns_cmdline("quiet swm_net=trunk swm_dns=9.9.9.9", &a) ==
		    1 && a == 0x09090909U &&
		    net_dns_cmdline("swm_dns=192.168.1.1\n", &a) == 1 &&
		    a == 0xC0A80101U &&
		    net_dns_cmdline("swm_dns=0.0.0.0 x", &a) == 1 && a == 0,
		    "one address: taken, host order, wherever it sits");
		tally_check(net_dns_cmdline("swm_dns=", &a) == -1 &&
		    net_dns_cmdline("swm_dns=9.9.9", &a) == -1 &&
		    net_dns_cmdline("swm_dns=9.9.9.9x", &a) == -1 &&
		    net_dns_cmdline("swm_dns=9.9.9.256", &a) == -1 &&
		    net_dns_cmdline("swm_dns=9.9.9.0009", &a) == -1 &&
		    net_dns_cmdline("swm_dns=-9.9.9.9", &a) == -1 &&
		    net_dns_cmdline("swm_dns= 9.9.9.9", &a) == -1 &&
		    net_dns_cmdline("swm_dns=9.9.9.9 swm_dns=9.9.9.9", &a) ==
		    -1,
		    "an empty, short, tailed, big, padded or repeated one: -1");
	}

	/* The net VM's time servers the operator named. */
	{
		uint32_t	a[NET_NTP_MAX];
		const char	*p;

		tally_check(net_ntp_cmdline("console=ttyS0 swm_net=trunk",
		    a) == 0 &&
		    net_ntp_cmdline("noswm_ntp=9.9.9.9", a) == 0 &&
		    net_ntp_cmdline(NULL, a) == 0,
		    "no swm_ntp token: none named");
		tally_check(net_ntp_cmdline("quiet swm_ntp=192.0.2.1 x",
		    a) == 1 &&
		    a[0] == 0xC0000201U &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4\n",
		    a) == 4 && a[0] == 0x01010101U && a[3] == 0x04040404U,
		    "one and four: taken, host order, in order, to the token's "
		    "end");
		tally_check(net_ntp_cmdline("swm_ntp=", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=,", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1,", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1,,2.2.2.2", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1, 2.2.2.2", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1,1.1.1.1", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=0.0.0.0", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1x", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4,"
		    "5.5.5.5", a) == -1 &&
		    net_ntp_cmdline("swm_ntp=1.1.1.1 swm_ntp=2.2.2.2", a) == -1,
		    "an empty, tailed, gapped, spaced, repeated, zero, tailed, "
		    "five-long or twice-given list: -1");
		p = "1.1.1.1,2.2.2.2";
		tally_check(net_ntp_quads(&p, a) == 2 && *p == '\0' &&
		    (p = "3.3.3.3 x", net_ntp_quads(&p, a)) == 1 && *p == ' ',
		    "the list alone, as the VMM's -P reads it: past it, at its "
		    "end");
	}

	/* A client's resolver: the dns0 of its ip=. */
	tally_check(ip_dns0_cmdline("ip=100.64.0.10::100.64.0.9:255.255.255.252:::"
	    "off:100.64.0.9 quiet") == 0x64400009U &&
	    ip_dns0_cmdline("x ip=1.2.3.6::1.2.3.5:255.255.255.252:::off:"
	    "1.2.3.5\n") == 0x01020305U &&
	    ip_dns0_cmdline("ip=1.2.3.6::1.2.3.5:255.255.255.252:::off:1.2.3.5:"
	    "8.8.8.8") == 0x01020305U,
	    "ip= with dns0: its gateway, the eighth field");
	tally_check(ip_dns0_cmdline("ip=100.64.0.10::100.64.0.9:255.255.255.252:::"
	    "off") == 0 &&
	    ip_dns0_cmdline("ip=100.64.0.10::100.64.0.9:255.255.255.252:::"
	    "off: quiet") == 0 &&
	    ip_dns0_cmdline("ip=1.2.3.6::1.2.3.5:255.255.255.252:::off:x") ==
	    0 &&
	    ip_dns0_cmdline("ip=1.2.3.6::1.2.3.5:255.255.255.252:::off:"
	    "0.0.0.0") == 0 &&
	    ip_dns0_cmdline("noip=1:2:3:4:5:6:7:1.2.3.4") == 0 &&
	    ip_dns0_cmdline("console=ttyS0") == 0 &&
	    ip_dns0_cmdline(NULL) == 0,
	    "no dns0, an empty or bad one, 0.0.0.0, no ip=: none");

	/*
	 * The dropped-process group check the guest's PID 1 enforces: with a
	 * share, exactly share_gid; without one, no supplementary group.  The
	 * field is the /proc/<pid>/status "Groups:" text, tab-led and with
	 * the kernel's trailing space; a wrong answer here kills a good
	 * process.
	 */
	/* The field has its newline stripped by the caller, so none here. */
	tally_check(groups_field_ok("\t", 0) == 1 &&
	    groups_field_ok("", 0) == 1 &&
	    groups_field_ok("\t500500 ", 500500) == 1 &&
	    groups_field_ok("500500", 500500) == 1,
	    "the allowed group set passes: none without a share, share_gid with");
	tally_check(groups_field_ok("\t500500 ", 0) == 0 &&
	    groups_field_ok("\t", 500500) == 0 &&
	    groups_field_ok("\t500500 500501 ", 500500) == 0 &&
	    groups_field_ok("\t500501 500500 ", 500500) == 0 &&
	    groups_field_ok("\t500500x ", 500500) == 0 &&
	    groups_field_ok("\tabc ", 500500) == 0 &&
	    groups_field_ok(NULL, 500500) == 0,
	    "a stray group, a wrong group, an extra group or junk is a "
	    "botched drop");

	return (tally_done());
}
