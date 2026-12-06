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
 * test_answer — the install answer-file parser.  A complete file parses
 * to the struct it describes and defaults the one optional key; every
 * way a file can be wrong — a missing required key, a cleartext
 * password, an unknown or duplicate key, a selector or an operator the
 * flat grammar does not allow — is refused.  A world's session fields
 * come from their menus, default by kind, and each refusal holds; so do
 * an A/B world's VM sessions, their workspace lists and networks.  The
 * backup disk is a dom0's, by its by-id name alone, never the install
 * disk, for an A/B container world, none by default.  Links
 * answer.c and conflex.c and nothing else; the run sits under a watchdog.
 *
 * The negative cases make the parser print diagnostics to stderr; that
 * noise during the run is expected, not a failure.
 */

#include "installer/install.h"
#include "tally.h"

#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* byol's password_hash at the install's cost (INSTALL_HASH_ROUNDS). */
#define HASH	"$6$rounds=1000000$abc$def"

#define WATCHDOG_S	20


static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* Write body to a temp file, parse it, return the rv; caller frees ans. */
static int
parse(const char *body, struct install_answer *ans)
{
	char	 path[] = "/tmp/answer.XXXXXX";
	int	 fd, rv;
	FILE	*f;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL)
		err(1, "fdopen");
	if (fputs(body, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);
	rv = answer_parse(path, ans);
	unlink(path);
	return (rv);
}

static int
streq(const char *a, const char *b)
{
	return (a != NULL && b != NULL && strcmp(a, b) == 0);
}


/* The dom0 part every world case shares. */
#define D	"keyboard = us\ndisk = largest-nvme\ntimezone = UTC\n"
/* A dom0's least: one A/B world. */
#define DW	D "world[ab] = ab\nworld_users[ab] = a,b\n"
/* The stick's worlds: A/B, rescue, decoy. */
#define W4	"world[ab] = ab\nworld_users[ab] = marco,marcob\n" \
		"world_packages[ab] = shell,firefox,c-development\n" \
		"world[rescue] = rescue\nworld_users[rescue] = rescue\n" \
		"world[decoy] = decoy\nworld_users[decoy] = decoy\n"

/* Does body parse (1) or not (0)?  The answer is freed. */
static int
parses(const char *body)
{
	struct install_answer	ans;
	int			rv;

	rv = parse(body, &ans);
	answer_free(&ans);
	return (rv == 0);
}

/* Is body refused with want in what the parser says? */
static int
refused_with(const char *body, const char *want)
{
	struct install_answer	ans;
	char			path[] = "/tmp/answer-err.XXXXXX", buf[512];
	ssize_t			n;
	int			fd, o2, rv;

	(void)fflush(stderr);
	if ((fd = mkstemp(path)) < 0 || (o2 = dup(STDERR_FILENO)) < 0 ||
	    dup2(fd, STDERR_FILENO) < 0)
		err(1, "refused_with: %s", path);
	rv = parse(body, &ans);
	answer_free(&ans);
	(void)fflush(stderr);
	if (dup2(o2, STDERR_FILENO) < 0)
		err(1, "refused_with: back");
	(void)close(o2);
	n = pread(fd, buf, sizeof(buf) - 1, 0);
	(void)close(fd);
	unlink(path);
	buf[n > 0 ? n : 0] = '\0';
	return (rv != 0 && strstr(buf, want) != NULL);
}

static void
test_worlds(void)
{
	struct install_answer	ans;
	char			many[2048];
	size_t			off = 0;
	int			i;

	tally_check(parse(D W4, &ans) == 0 &&
	    streq(ans.repo, INSTALL_REPO_DEFAULT),
	    "worlds: the repo defaults to glibc (the worlds are glibc)");
	answer_free(&ans);
	tally_check(parse(D W4, &ans) == 0 && ans.nworld == 3 &&
	    streq(ans.world[0].name, "ab") && streq(ans.world[0].kind, "ab") &&
	    streq(ans.world[0].users, "marco,marcob") &&
	    streq(ans.world[0].isolation, "container") &&
	    streq(ans.world[0].packages, "shell,firefox,c-development") &&
	    streq(ans.world[1].packages, "shell,rescue") &&
	    streq(ans.world[1].isolation, "container") &&
	    streq(ans.world[2].isolation, "vm") &&
	    streq(ans.network, "dhcp") && streq(ans.allow_hotplug, "no") &&
	    streq(ans.dev_vm, "no") && streq(ans.points, "yes"),
	    "worlds: A/B, rescue and decoy parse, with their defaults");
	answer_free(&ans);
	tally_check(streq(answer_pkgset_packages("chromium"),
	    "chromium pciutils"),
	    "worlds: chromium's set has libpci, its GPU ids' source");
	tally_check(parse(D W4, &ans) == 0 && streq(ans.swap, "auto"),
	    "worlds: swap defaults to auto");
	answer_free(&ans);
	tally_check(parses(D W4 "swap = none\n") &&
	    parses(D W4 "swap = auto\n") &&
	    parses(D W4 "swap = 256M\n") && parses(D W4 "swap = 1G\n") &&
	    parses(D W4 "swap = 999999M\n"),
	    "swap: none, auto, 256M (the floor), 1G, six digits are taken");
	tally_check(!parses(D W4 "swap = 255M\n") &&
	    !parses(D W4 "swap = 0M\n") &&
	    !parses(D W4 "swap = 0G\n") && !parses(D W4 "swap = 512\n") &&
	    !parses(D W4 "swap = 1T\n") && !parses(D W4 "swap = 1234567M\n") &&
	    !parses(D W4 "swap = -1G\n") &&
	    !parses(D W4 "swap = 010G\n"),
	    "swap: under the floor, no unit, another unit, seven digits, "
	    "a sign, a leading zero are refused");
#define B	"base = byol\n" D "user = u\npassword_hash = " HASH "\n"
	tally_check(!parses(D) &&
	    !parses(D "user = u\npassword_hash = " HASH "\n"),
	    "worlds: a dom0 with no world is refused, a login or not");
	tally_check(parses(B) && parses(B "swap = 1G\n") &&
	    parses("base = byol\n" D "user = u\n") &&
	    !parses(B "allow_hotplug = no\n") && !parses(B "dev_vm = no\n"),
	    "byol: swap taken, a plan with no hash taken (install asks), "
	    "allow_hotplug and dev_vm refused (a dom0's)");
	tally_check(refused_with("base = byol\n" D "user = u\n"
	    "password_hash = $6$rounds=5000$salt$x\n",
	    "password_hash: fewer than " INSTALL_HASH_ROUNDS_S " rounds") &&
	    refused_with(D W4 "swap = 1T\n", "swap: not auto, none or a size "
	    "such as 8G") &&
	    refused_with(D W4 "swap = 255M\n", "swap: less than 256M") &&
	    refused_with(D W4 "serial_console = x\n",
	    "serial_console: not a serial port such as ttyS0,115200") &&
	    refused_with(D W4 "world_users[w2] = a,root\n",
	    "world_users: a system name") &&
	    refused_with(D W4 "dns = 1.2.3\n", "dns: not an address. Type "
	    "a.b.c.d") &&
	    refused_with(D W4 "gateway = 127.0.0.1\n",
	    "gateway: not a host's address") &&
	    streq(answer_why("session_ws", "3-"), "not like 3-5 or 4,6") &&
	    streq(answer_why("session_ws", "-3"), "not like 3-5 or 4,6") &&
	    streq(answer_why("session_ws", "5-3"),
	    "a range goes from low to high") &&
	    answer_why("nic_allow", "8086:15f3:8086:0000") == NULL &&
	    streq(answer_why("rom_approve", "x"), "not sha256 (64 hex)"),
	    "a refusal: each validator's own one cause; answer_why the keys "
	    "answer_valid takes");
	tally_check(parse(B "peers = yes\n", &ans) == 0 &&
	    streq(ans.peers, "yes") && parses(B "peers = no\n") &&
	    !parses(B "peers = 1\n"),
	    "peers: a byol takes yes or no, nothing else");
	answer_free(&ans);
	tally_check(parse(D W4, &ans) == 0 && streq(ans.swap_fill, "yes"),
	    "worlds: swap_fill defaults to yes");
	answer_free(&ans);
	tally_check(parse(D W4 "swap_fill = no\n", &ans) == 0 &&
	    streq(ans.swap_fill, "no"), "swap_fill = no is taken");
	answer_free(&ans);
	tally_check(parses(D W4 "swap_fill = yes\n") &&
	    parses(D W4 "swap = none\nswap_fill = no\n"),
	    "swap_fill: yes is taken, and no beside no swap");
	tally_check(!parses(D W4 "swap_fill = \n") &&
	    !parses(D W4 "swap_fill = 1\n") &&
	    !parses(D W4 "swap_fill = YES\n") &&
	    !parses(D W4 "swap_fill = no\nswap_fill = no\n"),
	    "swap_fill: empty, 1, YES and a second one are refused");
	tally_check(parse(B "swap_fill = no\n", &ans) == 0 &&
	    streq(ans.swap_fill, "no") && streq(ans.swap, "auto") &&
	    streq(ans.dark, "yes"),
	    "byol: swap_fill taken, swap auto by default, as a dom0's; dark");
	answer_free(&ans);
	tally_check(parse(B "dark = no\n", &ans) == 0 &&
	    streq(ans.dark, "no") && !parses(D W4 "dark = yes\n") &&
	    !parses(B "dark = maybe\n"),
	    "dark: a byol's, yes or no; a dom0's refused");
	answer_free(&ans);
	tally_check(parse(B "", &ans) == 0 && streq(ans.tpm, "no"),
	    "tpm: a byol's is no by default, the password alone");
	answer_free(&ans);
	tally_check(parse(B "tpm = yes\n", &ans) == 0 &&
	    streq(ans.tpm, "yes") && !parses(D W4 "tpm = yes\n") &&
	    !parses(B "tpm = on\n"),
	    "tpm: a byol's, yes or no; a dom0's refused");
	answer_free(&ans);
	tally_check(parse(B "tpm = password\n", &ans) == 0 &&
	    streq(ans.tpm, "password") && !parses(D W4 "tpm = password\n"),
	    "tpm: password, the TPM and the password; a dom0's refused");
	answer_free(&ans);
	tally_check(parse(B "serial_console = ttyS0,115200\n", &ans) == 0 &&
	    streq(ans.serial_console, "ttyS0,115200") &&
	    !parses(D W4 "serial_console = ttyS0,115200\n"),
	    "serial_console: a byol's; a dom0's refused");
	answer_free(&ans);
	tally_check(parse(D W4 "points = no\n", &ans) == 0 &&
	    streq(ans.points, "no"), "points = no is taken");
	answer_free(&ans);
	tally_check(!parses(D W4 "points = 0\n") && !parses(B "points = yes\n"),
	    "points: 0 refused, and refused for a byol");
	/*
	 * The backup disk: by its by-id name alone, a dom0's, never the
	 * install disk, for an A/B world with a home; none by default.
	 */
#define BK	"backup_disk = /dev/disk/by-id/usb-WD_Elements_25A3:0\n"
	tally_check(parse(D W4 BK, &ans) == 0 &&
	    streq(ans.backup_disk, "/dev/disk/by-id/usb-WD_Elements_25A3:0") &&
	    answer_world_backup(&ans, &ans.world[0]) &&
	    !answer_world_backup(&ans, &ans.world[1]) &&
	    !answer_world_backup(&ans, &ans.world[2]),
	    "backup_disk: a by-id name taken, the A/B world's home backed up");
	answer_free(&ans);
	tally_check(parse(D W4, &ans) == 0 && ans.backup_disk == NULL &&
	    !answer_world_backup(&ans, &ans.world[0]),
	    "backup_disk: none by default, no world backed up");
	answer_free(&ans);
	tally_check(!parses(D W4 "backup_disk = /dev/sdb\n") &&
	    !parses(D W4 "backup_disk = sdb\n") &&
	    !parses(D W4 "backup_disk = none\n") &&
	    !parses(D W4 "backup_disk = /dev/disk/by-id/..\n") &&
	    !parses(D W4 "backup_disk = /dev/disk/by-id/a/b\n") &&
	    !parses(D W4 "backup_disk = /dev/disk/by-id/a;b\n") &&
	    refused_with(D W4 "backup_disk = /dev/sdb\n",
	    "not a disk named by its serial"),
	    "backup_disk: sdX, none, a path or a metachar refused");
	tally_check(refused_with("keyboard = us\ndisk = "
	    "/dev/disk/by-id/usb-WD_Elements_25A3:0\ntimezone = UTC\n" W4 BK,
	    "backup_disk: install disk") &&
	    refused_with(B BK, "backup_disk: dom0 only") &&
	    refused_with(D W4 "world_isolation[ab] = vm\n" BK,
	    "backup_disk: no A/B container world"),
	    "backup_disk: the install disk, a byol, no A/B home refused");
#undef BK
	/*
	 * The devices approved at install: nic_allow[<addr>] = its ids,
	 * rom_approve[<addr>] = its ROM's sha256, each a dom0's, one an
	 * address.
	 */
#define NA	"nic_allow[0000:59:00.0] = 8086:15f3:8086:0000\n"
#define RA	"rom_approve[0000:59:00.0] = " \
		"0123456789abcdef0123456789abcdef" \
		"0123456789abcdef0123456789abcdef\n"
	tally_check(parse(D W4 NA RA "nic_allow[0000:02:00.0] = "
	    "10ec:8168:1458:e000\n", &ans) == 0 && ans.nnic_allow == 2 &&
	    ans.nrom_approve == 1 &&
	    streq(ans.nic_allow[0].addr, "0000:59:00.0") &&
	    streq(ans.nic_allow[0].value, "8086:15f3:8086:0000") &&
	    streq(ans.nic_allow[1].addr, "0000:02:00.0") &&
	    streq(ans.rom_approve[0].addr, "0000:59:00.0") &&
	    strlen(ans.rom_approve[0].value) == 64 &&
	    answer_valid("nic_allow", "8086:15f3:8086:0000") &&
	    answer_valid("rom_approve", ans.rom_approve[0].value),
	    "nic_allow, rom_approve: a dom0's, each by its address");
	answer_free(&ans);
	tally_check(parse(D W4, &ans) == 0 && ans.nnic_allow == 0 &&
	    ans.nrom_approve == 0, "nic_allow, rom_approve: none by default");
	answer_free(&ans);
	tally_check(!parses(D W4 "nic_allow = 8086:15f3:8086:0000\n") &&
	    !parses(D W4 "nic_allow[59:00.0] = 8086:15f3:8086:0000\n") &&
	    !parses(D W4 "nic_allow[0000:59:00.8] = 8086:15f3:8086:0000\n") &&
	    !parses(D W4 "nic_allow[0000:59:00.0] = 8086:15F3:8086:0000\n") &&
	    !parses(D W4 "nic_allow[0000:59:00.0] = 8086:15f3\n") &&
	    !parses(D W4 "nic_allow[0000:59:00.0] = yes\n") &&
	    !parses(D W4 "rom_approve[0000:59:00.0] = abcd\n") &&
	    !parses(D W4 "rom_approve[0000:59:00.0] = "
	    "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef"
	    "\n") &&
	    !parses(D W4 "nic_allow[0000:59:00.0] += 8086:15f3:8086:0000\n") &&
	    !answer_valid("nic_allow", "8086:15f3") &&
	    refused_with(D W4 NA NA,
	    "duplicate key: nic_allow[0000:59:00.0]") &&
	    refused_with(D W4 "nic_allow = 8086:15f3:8086:0000\n",
	    "needs PCI address") &&
	    refused_with(D W4 "rom_approve[0000:59:00.0] = x\n",
	    "not sha256"),
	    "nic_allow, rom_approve: bad address, ids, digest, twice refused");
	tally_check(refused_with(B NA, "nic_allow is dom0's") &&
	    refused_with(B RA, "rom_approve is dom0's"),
	    "nic_allow, rom_approve: refused for a byol");
	{
		char	devs[4096];
		size_t	o = 0, d;

		o += (size_t)snprintf(devs, sizeof(devs), "%s", D W4);
		for (d = 0; d <= INSTALL_DEVS_MAX; d++)
			o += (size_t)snprintf(devs + o, sizeof(devs) - o,
			    "nic_allow[0000:%02zx:00.0] = "
			    "8086:15f3:8086:0000\n", d);
		tally_check(refused_with(devs, "nic_allow: more than"),
		    "nic_allow: past INSTALL_DEVS_MAX refused");
	}
#undef NA
#undef RA
#define W5	W4 "world[work] = ab\nworld_users[work] = wa,wb\n"
	/*
	 * Each world's own share; a session is in it only when its config
	 * says so: none by default.
	 */
	tally_check(parse(D W5, &ans) == 0 && streq(ans.world[0].share, "no") &&
	    streq(ans.world[1].share, "no") &&
	    streq(ans.world[2].share, "no") &&
	    streq(ans.world[3].share, "no") &&
	    !answer_world_shares(&ans, &ans.world[0]),
	    "share: no session in one by default, no world with one");
	answer_free(&ans);
	tally_check(parse(D W5 "world_share[work] = yes\n", &ans) == 0 &&
	    streq(ans.world[3].share, "yes") &&
	    streq(ans.world[0].share, "no") &&
	    answer_world_shares(&ans, &ans.world[3]) &&
	    !answer_world_shares(&ans, &ans.world[0]) &&
	    parses(D W5 "world_share[rescue] = no\n"),
	    "share: an A/B world's own session in its own; no on rescue taken");
	answer_free(&ans);
	tally_check(!parses(D W5 "world_share[rescue] = yes\n") &&
	    !parses(D W5 "world_share[decoy] = yes\n") &&
	    !parses(D W5 "world_share[ab] = maybe\n") &&
	    !parses(D W5 "world_share[nope] = yes\n") &&
	    !parses(D W5 "share = ab,work\n"),
	    "share: refused on rescue and the decoy, a word not yes or no, "
	    "no world, and a share between worlds");
#undef W5
#undef B
	tally_check(parses(D "world_users[ab] = a,b\nworld[ab] = ab\n"),
	    "worlds: a world's keys come in any order");
	tally_check(!parses(D "world = ab\nworld_users = a,b\n"),
	    "worlds: a world key with no name is refused");
	tally_check(!parses(D "world[Ab] = ab\nworld_users[Ab] = a,b\n") &&
	    !parses(D "world[1x] = ab\nworld_users[1x] = a,b\n") &&
	    !parses(D "world[abcdefghijklmnopq] = ab\n"
	    "world_users[abcdefghijklmnopq] = a,b\n"),
	    "worlds: a name not [a-z][a-z0-9-]{0,15} is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = marco\n"),
	    "worlds: an A/B world with one user is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = c,d\n"),
	    "worlds: a rescue world with two users is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[d] = decoy\nworld_users[d] = c\n"
	    "world_isolation[d] = container\n"),
	    "worlds: a decoy that is not a vm is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = r\n"
	    "world_isolation[r] = vm\n"),
	    "worlds: a rescue that is not a container is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = r\n"
	    "world_packages[r] = shell\n") &&
	    parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = r\n"
	    "world_packages[r] = rescue\n"),
	    "worlds: a rescue without the rescue set is refused; with it, "
	    "taken");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = a\n"),
	    "worlds: one username in two worlds is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,a\n"),
	    "worlds: one username in both slots is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[d] = decoy\nworld_users[d] = c\n"
	    "world[e] = decoy\nworld_users[e] = e\n"),
	    "worlds: two decoys are refused");
	tally_check(!parses(D "world[r] = rescue\nworld_users[r] = r\n"),
	    "worlds: no A/B world is refused");
	tally_check(parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[cd] = ab\nworld_users[cd] = c,d\n"),
	    "worlds: two A/B worlds are taken");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world_packages[ab] = shell,emacs\n"),
	    "worlds: an unknown package set is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world_packages[ab] = shell,shell\n"),
	    "worlds: a package set named twice is refused");
	tally_check(parse(D W4 "world_apps[ab] = htop,mpv,gtk+3,python3.12,"
	    "libstdc++\nworld_apps[rescue] = ddrescue\nworld_apps[decoy] =\n",
	    &ans) == 0 && streq(ans.world[0].apps, "htop,mpv,gtk+3,"
	    "python3.12,libstdc++") && streq(ans.world[1].apps, "ddrescue") &&
	    streq(ans.world[2].apps, ""),
	    "worlds: named packages are taken, any kind; empty is none");
	answer_free(&ans);
	tally_check(parse(D W4, &ans) == 0 && streq(ans.world[0].apps, ""),
	    "worlds: no named packages default to none");
	answer_free(&ans);
	tally_check(!parses(D W4 "world_apps[ab] = -htop\n") &&
	    !parses(D W4 "world_apps[ab] = .htop\n") &&
	    !parses(D W4 "world_apps[ab] = htop mpv\n") &&
	    !parses(D W4 "world_apps[ab] = htop;id\n") &&
	    !parses(D W4 "world_apps[ab] = htop,,mpv\n") &&
	    !parses(D W4 "world_apps[ab] = htop,\n") &&
	    !parses(D W4 "world_apps[ab] = htop,htop\n"),
	    "worlds: a package name not xbps's, empty or twice is refused");
	off = (size_t)snprintf(many, sizeof(many), "%s%sworld_apps[ab] = p0",
	    D, W4);
	for (i = 1; i < 32; i++)
		off += (size_t)snprintf(many + off, sizeof(many) - off,
		    ",p%d", i);
	(void)snprintf(many + off, sizeof(many) - off, "\n");
	tally_check(parses(many), "worlds: 32 named packages are taken");
	(void)snprintf(many + off, sizeof(many) - off, ",p32\n");
	tally_check(!parses(many), "worlds: 33 named packages are refused");
	(void)snprintf(many, sizeof(many), "%s%sworld_apps[ab] = a%062d\n",
	    D, W4, 0);
	tally_check(parses(many), "worlds: a package name of 63 is taken");
	(void)snprintf(many, sizeof(many), "%s%sworld_apps[ab] = a%063d\n",
	    D, W4, 0);
	tally_check(!parses(many), "worlds: a package name of 64 is refused");
	tally_check(!parses(D W4 "world_apps = htop\n"),
	    "worlds: named packages with no world are refused");
	tally_check(!parses(D "world_users[ab] = a,b\n"),
	    "worlds: a world with no kind is refused");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world_users[ab] = c,d\n"),
	    "worlds: a world key given twice is refused");
	off = (size_t)snprintf(many, sizeof(many), "%s", D);
	for (i = 0; i < INSTALL_WORLDS_MAX + 1; i++)
		off += (size_t)snprintf(many + off, sizeof(many) - off,
		    "world[w%d] = ab\nworld_users[w%d] = a%d,b%d\n", i, i, i,
		    i);
	tally_check(!parses(many),
	    "worlds: more worlds than INSTALL_WORLDS_MAX "
	    "are refused");

	/* byol is one OS: no worlds; its own package sets. */
#define B	"base = byol\nkeyboard = us\ndisk = largest-nvme\nuser = u\n" \
		"password_hash = " HASH "\ntimezone = UTC\n"
	tally_check(refused_with(B "world_users[ab] = a,b\nworld[ab] = ab\n",
	    "byol takes no worlds: world ab"),
	    "byol: a world is refused by its name");
	tally_check(refused_with(B "world_session_ws[dev-a] = 3-4\n",
	    "byol takes no world sessions: session dev-a; byol's is "
	    "session[dev-a]"),
	    "byol: a world session is refused by its name");
	tally_check(refused_with("base = byol\nkeyboard = us\n"
	    "disk = largest-nvme\ntimezone = UTC\n"
	    "world_users[ab] = a,b\nworld[ab] = ab\n",
	    "byol takes no worlds: world ab"),
	    "byol: world keys with no user: the world keys named first");
	tally_check(refused_with(D, "dom0 is worlds, one at least"),
	    "dom0: no world is refused");
	tally_check(refused_with(D W4 "packages = shell\n",
	    "packages is byol's"),
	    "dom0: the flat packages key is refused (worlds have theirs)");
	tally_check(parse(B, &ans) == 0 && streq(ans.packages, "shell"),
	    "byol: packages defaults to the shell set");
	answer_free(&ans);
	tally_check(parses(B "packages = shell,agentic\n"),
	    "the agentic set");
	/* An account the root holds already is no session's nor user's. */
	tally_check(refused_with(B "session[video] = container\n"
	    "session_ws[video] = 3\n", "a system account's name") &&
	    refused_with(B "session[swmshare] = container\n"
	    "session_ws[swmshare] = 3\n", "") &&
	    !parses("base = byol\nkeyboard = us\ndisk = largest-nvme\n"
	    "user = wheel\npassword_hash = $6$abc$def\ntimezone = UTC\n") &&
	    parses(B "session[dev-a] = container\nsession_ws[dev-a] = 3\n"),
	    "byol: a session or user by a system account's name is refused");
	/* WiFi: byol's, the network and its key together. */
	tally_check(parse(B "wifi_ssid = Home Net\nwifi_psk = secret123\n",
	    &ans) == 0 && streq(ans.wifi_ssid, "Home Net") &&
	    streq(ans.wifi_psk, "secret123"),
	    "wifi: a network and its passphrase");
	answer_free(&ans);
	tally_check(parses(B "wifi_ssid = n\nwifi_psk = "
	    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789ABCDEF"
	    "\n") && !parses(B "wifi_ssid = n\nwifi_psk = short\n") &&
	    !parses(B "wifi_ssid = n\nwifi_psk = has\"quote\n") &&
	    !parses(B "wifi_ssid = a\"b\nwifi_psk = secret123\n") &&
	    !parses(B "wifi_ssid = 0123456789012345678901234567890123\n"
	    "wifi_psk = secret123\n"),
	    "wifi: a 64-hex key; a short key, a quote, a long name refused");
	tally_check(refused_with(B "wifi_ssid = n\n", "go together") &&
	    refused_with(B "wifi_psk = secret123\n", "go together") &&
	    refused_with(D W4 "wifi_ssid = n\nwifi_psk = secret123\n",
	    "go together"),
	    "wifi: one without the other, or on a dom0, refused");
	tally_check(parse(B "packages = shell,go-development,office\n",
	    &ans) == 0 &&
	    streq(ans.packages, "shell,go-development,office"),
	    "byol: package sets are taken");
	answer_free(&ans);
	/* serial_console: a serial port, its speed and the kernel's rest. */
	tally_check(parses(B "serial_console = ttyS0\n") &&
	    parses(B "serial_console = ttyS0,115200\n") &&
	    parses(B "serial_console = ttyAMA0,9600n8r\n") &&
	    parses(B "serial_console = ttyUSB1,57600e7\n"),
	    "serial_console: a port, with a speed, parity, bits and flow");
	tally_check(!parses(B "serial_console = tty1\n") &&
	    !parses(B "serial_console = tty\n") &&
	    !parses(B "serial_console = hvc0\n") &&
	    !parses(B "serial_console = ttyS0,\n") &&
	    !parses(B "serial_console = ttyS0,fast\n") &&
	    !parses(B "serial_console = ttyS0,0115200\n") &&
	    !parses(B "serial_console = ttyS0,115200n9\n") &&
	    !parses(B "serial_console = ttyS0,115200,9600\n"),
	    "serial_console: a VT, no port, no speed or a bad one refused");
#undef B
}

/*
 * A world's session fields: its kind's defaults, each from its menu, every
 * refusal.
 */
static void
test_world_fields(void)
{
	/* The Makefile's SWM_KEYMAPS. */
	const char *const	layouts[] = { "us", "gb", "de", "fr", "es",
	    "it", "nl", "pt", "se", "no", "dk", "fi", "be", "ch", "br" };
	struct install_answer	ans;
	size_t			i;
	int			ok;

#define ST	"network = static\naddress = 192.168.1.20/24\n" \
		"gateway = 192.168.1.1\ndns = 192.168.1.1\n"
	tally_check(parse(D W4, &ans) == 0 && streq(ans.world[0].net,
	    "guest") &&
	    streq(ans.world[0].lang, "C.UTF-8") &&
	    streq(ans.world[0].pids_max, "8192") &&
	    streq(ans.world[1].net, "none") &&
	    streq(ans.world[2].net, "guest") && ans.world[2].lang == NULL &&
	    ans.world[2].pids_max == NULL,
	    "fields: none given, its kind's defaults; a vm's net alone; a "
	    "decoy guest; rescue's none, never laid");
	answer_free(&ans);
	tally_check(parse(D ST W4, &ans) == 0 && streq(ans.world[0].net,
	    "none") &&
	    streq(ans.world[1].net, "none") && streq(ans.world[2].net, "none"),
	    "fields: no network: none, every kind");
	answer_free(&ans);
	tally_check(parse(D W4 "world_net[ab] = lan\n", &ans) == 0 &&
	    streq(ans.world[0].net, "lan"), "fields: lan with a network");
	answer_free(&ans);
	tally_check(parse(D W4 "world_net[ab] = full\n", &ans) == 0 &&
	    streq(ans.world[0].net, "full"), "fields: full with a network");
	answer_free(&ans);
	tally_check(!parses(D ST W4 "world_net[ab] = guest\n") &&
	    !parses(D ST W4 "world_net[ab] = lan\n") &&
	    !parses(D ST W4 "world_net[ab] = full\n"),
	    "refused: guest, lan, full on a dom0 with no network");
	tally_check(!parses(D W4 "world_net[ab] = host\n") &&
	    !parses(D ST W4 "world_net[ab] = host\n") &&
	    !answer_valid("world_net", "host") &&
	    !answer_valid("world_net", "nat") &&
	    !answer_valid("world_net", "loopback") &&
	    !answer_valid("world_net", "switch"),
	    "refused: host, nat, loopback, switch: on no menu at all");
	tally_check(parse(D ST W4 "world_net[ab] = none\n"
	    "world_lang[ab] = en_US.UTF-8\nworld_pids_max[ab] = 4096\n",
	    &ans) == 0 && streq(ans.world[0].net, "none") &&
	    streq(ans.world[0].lang, "en_US.UTF-8") &&
	    streq(ans.world[0].pids_max, "4096") &&
	    streq(ans.world[2].net, "none"),
	    "fields: each from its menu; a vm with no dom0 network, none");
	answer_free(&ans);
	tally_check(!answer_valid("world_lang", "xx_XX.UTF-8") &&
	    answer_valid("world_pids_max", "16384") &&
	    !parses(D W4 "world_pids_max[ab] = 512\n") &&
	    !parses(D W4 "world_lang[ab] = guest\n"),
	    "refused: a value on no menu, or not on its kind's");
	/* The language the keyboard's when not given: one question. */
	tally_check(parse(D W4, &ans) == 0 &&
	    streq(ans.world[0].lang, "C.UTF-8") &&
	    streq(ans.world[1].lang, "C.UTF-8"),
	    "language: us gives C.UTF-8");
	answer_free(&ans);
	tally_check(parse("keyboard = de\ndisk = largest-nvme\n"
	    "timezone = UTC\n" W4, &ans) == 0 &&
	    streq(ans.world[0].lang, "de_DE.UTF-8") &&
	    streq(ans.world[1].lang, "de_DE.UTF-8") &&
	    ans.world[2].lang == NULL,
	    "language: de gives de_DE.UTF-8, rescue's too; a VM none");
	answer_free(&ans);
	tally_check(parse("keyboard = de\ndisk = largest-nvme\n"
	    "timezone = UTC\n" W4 "world_lang[ab] = en_US.UTF-8\n", &ans) ==
	    0 && streq(ans.world[0].lang, "en_US.UTF-8"),
	    "language: an old plan's world_lang kept");
	answer_free(&ans);
	tally_check(streq(answer_lang("de"), "de_DE.UTF-8") &&
	    streq(answer_lang("be"), "fr_BE.UTF-8") &&
	    streq(answer_lang("se"), "sv_SE.UTF-8") &&
	    streq(answer_lang("gb,us"), "en_GB.UTF-8") &&
	    streq(answer_lang("de+nodeadkeys"), "de_DE.UTF-8") &&
	    streq(answer_lang("fr_oss"), "fr_FR.UTF-8") &&
	    streq(answer_lang("us,de"), "C.UTF-8") &&
	    streq(answer_lang("dvorak"), "C.UTF-8") &&
	    streq(answer_lang("d"), "C.UTF-8"),
	    "language: a layout's own locale, its first's; any other C");
	for (i = 0, ok = 1; i < sizeof(layouts) / sizeof(layouts[0]); i++)
		ok &= answer_valid("world_lang", answer_lang(layouts[i]));
	tally_check(ok, "language: each compiled layout's on the menu");
	tally_check(!parses(D W4 "world_lang[decoy] = C.UTF-8\n") &&
	    !parses(D W4 "world_pids_max[decoy] = 8192\n"),
	    "refused: a language or a process limit on a vm");
	tally_check(!parses(D W4 "world_net[rescue] = none\n"),
	    "refused: a session field on rescue, its default even");
	tally_check(!parses(D W4 "world_net[decoy] = guest\n") &&
	    !parses(D W4 "world_net[decoy] = none\n"),
	    "refused: a decoy's network, always guest, its default even");
#undef ST
}

/*
 * A world's VM sessions: taken, their network by the dom0's, each refusal.
 */
static void
test_world_sessions(void)
{
	struct install_answer	ans;
	char			many[2048];
	size_t			off;
	int			i;

#define ST	"network = static\naddress = 192.168.1.20/24\n" \
		"gateway = 192.168.1.1\ndns = 192.168.1.1\n"
#define V1	"world_session[vm1] = ab\nworld_session_ws[vm1] = 3-5\n"
#define V2	"world_session[vm2] = ab\nworld_session_ws[vm2] = 1,6\n"
	tally_check(parse(D W4 V1 V2 "world_session_net[vm2] = none\n", &ans) ==
	    0 && ans.nvm == 2 && streq(ans.vm[0].name, "vm1") &&
	    streq(ans.vm[0].world, "ab") && streq(ans.vm[0].ws, "3-5") &&
	    streq(ans.vm[0].net, "guest") && streq(ans.vm[1].name, "vm2") &&
	    streq(ans.vm[1].ws, "1,6") && streq(ans.vm[1].net, "none"),
	    "sessions: taken, guest by default on a dhcp dom0");
	answer_free(&ans);
	tally_check(parse(D ST W4 V1, &ans) == 0 && streq(ans.vm[0].net,
	    "none"),
	    "sessions: none by default on a dom0 with no network");
	answer_free(&ans);
	tally_check(parse(D W4 V1 "world_session_kind[vm1] = container\n",
	    &ans) == 0 && streq(ans.vm[0].net, "guest"),
	    "sessions: a container's guest by default with a network");
	answer_free(&ans);
	tally_check(parse(D ST W4 V1 "world_session_kind[vm1] = container\n",
	    &ans) == 0 && streq(ans.vm[0].net, "none"),
	    "sessions: a container's none by default with no network");
	answer_free(&ans);
	tally_check(parse(D W4 "world_apps[ab] = htop\n" V1 V2
	    "world_session_packages[vm2] = shell\n"
	    "world_session_apps[vm2] = mpv\n", &ans) == 0 &&
	    streq(ans.vm[0].packages, "shell,firefox,c-development") &&
	    streq(ans.vm[0].apps, "htop") &&
	    streq(ans.vm[1].packages, "shell") &&
	    streq(ans.vm[1].apps, "mpv") &&
	    !parses(D W4 V1 "world_session_packages[vm1] = nosuch\n") &&
	    !parses(D W4 V1 "world_session_apps[vm1] = a;b\n"),
	    "sessions: packages their world's by default, their own taken");
	answer_free(&ans);
	tally_check(parse(D W4 "world_isolation[ab] = vm\nworld_gpu[ab] = graphics\n"
	    V1 V2 "world_session_gpu[vm2] = graphics\n"
	    "world_session_packages[vm2] = shell,nvidia\n", &ans) == 0 &&
	    streq(ans.world[0].gpu, "graphics") &&
	    streq(ans.world[1].gpu, "none") && streq(ans.vm[0].gpu, "none") &&
	    streq(ans.vm[1].gpu, "graphics") &&
	    parses(D W4 V1 "world_session_gpu[vm1] = compute\n") &&
	    !parses(D W4 V1 "world_session_gpu[vm1] = cuda\n") &&
	    !parses(D W4 V1 "world_session_kind[vm1] = container\n"
	    "world_session_gpu[vm1] = graphics\n") &&
	    !parses(D W4 "world_gpu[ab] = graphics\n") &&
	    !parses(D W4 "world_gpu[decoy] = graphics\n") &&
	    !parses(D W4 "world_isolation[ab] = vm\n"
	    "world_gpu[rescue] = graphics\n"),
	    "a held GPU: none by default, an A/B world's VM's alone");
	answer_free(&ans);
	tally_check(parse(D W4 V1 V2 "world_session_share[vm2] = yes\n",
	    &ans) ==
	    0 && streq(ans.vm[0].share, "no") &&
	    streq(ans.vm[1].share, "yes") &&
	    streq(ans.world[0].share, "no") &&
	    answer_world_shares(&ans, &ans.world[0]) &&
	    !parses(D W4 V1 "world_session_share[vm1] = maybe\n"),
	    "sessions: in the share only as asked; one in it, its world has "
	    "one");
	answer_free(&ans);
	tally_check(answer_ws("3-5") == 0x1c && answer_ws("1,6") == 0x21 &&
	    answer_ws("1-10") == 0x3ff && answer_ws("10") == 0x200 &&
	    answer_ws("2,4-5,9") == 0x11a && answer_ws("3-3") == 0x4,
	    "sessions: a workspace list's bits");
	tally_check(answer_ws("") == 0 && answer_ws("0") == 0 &&
	    answer_ws("11") == 0 && answer_ws("1-11") == 0 &&
	    answer_ws("-3") == 0 && answer_ws("3--5") == 0 &&
	    answer_ws("5-3") == 0 && answer_ws("3-") == 0 &&
	    answer_ws("3,3") == 0 && answer_ws("3-5,4") == 0 &&
	    answer_ws("a") == 0 && answer_ws(" 3") == 0 &&
	    answer_ws("3,") == 0 && answer_ws("3-5-7") == 0 &&
	    answer_ws("1,2,3,4,5,6,7,8,9,10") == 0x3ff &&
	    !parses(D W4 "world_session[vm1] = ab\n"
	    "world_session_ws[vm1] = 3,3\n"),
	    "refused: a workspace out of range, twice, or no list");
	tally_check(!parses(D W4 "world_session[vm1] = ab\n") &&
	    !parses(D W4 "world_session_ws[vm1] = 3\n") &&
	    !parses(D W4 V1 "world_session[vm1] = ab\n"),
	    "refused: a session with no workspaces, no world, a key twice");
	tally_check(!parses(D W4 "world_session[vm1] = nosuch\n"
	    "world_session_ws[vm1] = 3\n") &&
	    !parses(D W4 "world_session[vm1] = rescue\n"
	    "world_session_ws[vm1] = 3\n") &&
	    !parses(D W4 "world_session[vm1] = orchid\n"
	    "world_session_ws[vm1] = 3\n") &&
	    !parses(D W4 "world_session[vm1] = decoy\n"
	    "world_session_ws[vm1] = 3\n"),
	    "refused: a session of an unknown world, of rescue or the decoy");
	tally_check(!parses(D W4 "world_session[rescue] = ab\n"
	    "world_session_ws[rescue] = 3\n") &&
	    !parses(D W4 "world_session[host] = ab\n"
	    "world_session_ws[host] = 3\n") &&
	    !parses(D "world[host] = ab\nworld_users[host] = a,b\n") &&
	    !parses(D W4 "world_session[Vm1] = ab\n"
	    "world_session_ws[Vm1] = 3\n"),
	    "refused: a session named as a world, host, or not a name");
	tally_check(!parses(D W4 V1 "world_session[vm2] = ab\n"
	    "world_session_ws[vm2] = 5-6\n") &&
	    parses(D W4 V1 "world[work] = ab\nworld_users[work] = c,d\n"
	    "world_session[vm2] = work\nworld_session_ws[vm2] = 5-6\n"),
	    "refused: a workspace another session of its world has");
	tally_check(!parses(D W4 "world_session[vm1] = ab\n"
	    "world_session_ws[vm1] = 1-10\n") &&
	    !parses(D W4 V1 "world_session[vm2] = ab\n"
	    "world_session_ws[vm2] = 1-2,6-10\n") &&
	    parses(D W4 V1 "world_session[vm2] = ab\n"
	    "world_session_ws[vm2] = 1,6-10\n"),
	    "refused: sessions that leave their world no workspace");
	tally_check(!parses(D W4 V1 "world_session_net[vm1] = host\n") &&
	    !parses(D W4 V1 "world_session_kind[vm1] = container\n"
	    "world_session_net[vm1] = host\n") &&
	    !parses(D ST W4 V1 "world_session_kind[vm1] = container\n"
	    "world_session_net[vm1] = host\n") &&
	    !parses(D W4 V1 "world_session_net[vm1] = switch\n") &&
	    !parses(D W4 V1 "world_session_net[vm1] = nat\n") &&
	    !parses(D ST W4 V1 "world_session_net[vm1] = guest\n") &&
	    parses(D ST W4 V1 "world_session_net[vm1] = none\n") &&
	    parses(D W4 V1 "world_session_net[vm1] = lan\n") &&
	    parses(D W4 V1 "world_session_kind[vm1] = container\n"
	    "world_session_net[vm1] = full\n"),
	    "refused: host, switch, nat on no menu; guest on a dom0 with no "
	    "network; lan and full taken with one");
	tally_check(!parses(D V1) &&
	    !parses("base = byol\nkeyboard = us\ndisk = largest-nvme\n"
	    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n" V1),
	    "refused: a session with no worlds, on byol");
	off = (size_t)snprintf(many, sizeof(many), "%s%s", D, W4);
	for (i = 1; i <= INSTALL_SESSIONS_MAX; i++)
		off += (size_t)snprintf(many + off, sizeof(many) - off,
		    "world_session[s%d] = ab\nworld_session_ws[s%d] = %d\n", i,
		    i, i);
	tally_check(parses(many),
	    "sessions: INSTALL_SESSIONS_MAX a world taken");
	(void)snprintf(many + off, sizeof(many) - off, "world_session[s9] = "
	    "ab\nworld_session_ws[s9] = 9\n");
	tally_check(!parses(many),
	    "refused: one more than INSTALL_SESSIONS_MAX");
	/* The disposables: none by default; a shape's own unless given. */
	tally_check(parse(D W4 V1 V2 "world_disposables[ab] = viewer\n"
	    "world_session_disposables[vm2] = browser,viewer\n"
	    "shape_apps[viewer] = mupdf,zathura\n"
	    "shape_program[browser] = chromium --incognito\n", &ans) == 0 &&
	    streq(ans.world[0].disposables, "viewer") &&
	    streq(ans.world[1].disposables, "none") &&
	    streq(ans.vm[0].disposables, "none") &&
	    streq(ans.vm[1].disposables, "browser,viewer") &&
	    answer_world_shape(&ans, &ans.world[0], "browser") &&
	    !answer_world_shape(&ans, &ans.world[1], "viewer") &&
	    answer_shape(&ans, "viewer") != NULL &&
	    streq(answer_shape(&ans, "viewer")->apps, "mupdf,zathura") &&
	    streq(answer_shape(&ans, "viewer")->program, "gvim -f") &&
	    streq(answer_shape(&ans, "viewer")->packages,
	    "shell,documents") &&
	    streq(answer_shape(&ans, "browser")->apps, "") &&
	    streq(answer_shape(&ans, "browser")->program,
	    "chromium --incognito") &&
	    streq(answer_shape(&ans, "browser")->packages, "shell,firefox"),
	    "disposables: each session's own, a shape's defaults unless given");
	answer_free(&ans);
	tally_check(!parses(D W4 V1 "world_session_disposables[vm1] = pdf\n") &&
	    !parses(D W4 V1 "world_session_disposables[vm1] = "
	    "viewer,viewer\n") &&
	    !parses(D W4 "world_disposables[rescue] = viewer\n") &&
	    !parses(D W4 "world_disposables[decoy] = viewer\n") &&
	    !parses(D W4 "shape_apps[pdf] = mupdf\n") &&
	    !parses(D W4 "shape_apps = mupdf\n") &&
	    !parses(D W4 "shape_program[viewer] = gvim;reboot\n") &&
	    !parses(D W4 "shape_program[viewer] = /bin/sh\n") &&
	    !parses(D W4 "world_session[viewer] = ab\n"
	    "world_session_ws[viewer] = 3\n") &&
	    !parses(D "world[browser] = ab\nworld_users[browser] = a,b\n"),
	    "refused: no shape, a shape twice, rescue's or the decoy's, a "
	    "command not plain, a session or world named as a shape");
#undef V2
#undef V1
#undef ST
}

/*
 * byol's sessions (session[<s>]): a container or a VM each, workspaces of
 * their own and one left to the host, a network from the menu, shell by
 * default and never rescue; none on a dom0.
 */
static void
test_byol_sessions(void)
{
	struct install_answer	ans;
	char			many[2048];
	size_t			off;
	int			i;

#define B	"base = byol\n" D "user = u\npassword_hash = " HASH "\n"
#define CA	"session[dev-a] = container\nsession_ws[dev-a] = 3-4\n"
#define VB	"session[dev-b] = vm\nsession_ws[dev-b] = 5,7\n"
#define ST	"network = static\naddress = 192.168.1.20/24\n" \
		"gateway = 192.168.1.1\ndns = 192.168.1.1\n"
	tally_check(parse(B CA VB "session_net[dev-b] = none\n"
	    "session_packages[dev-b] = shell,go-development\n"
	    "session_apps[dev-b] = htop\nsession_share[dev-b] = yes\n",
	    &ans) == 0 && ans.nsession == 2 && ans.nvm == 0 &&
	    ans.nworld == 0 &&
	    streq(ans.session[0].name, "dev-a") &&
	    streq(ans.session[0].kind, "container") &&
	    streq(ans.session[0].ws, "3-4") &&
	    streq(ans.session[0].net, "guest") &&
	    streq(ans.session[0].packages, "shell") &&
	    streq(ans.session[0].apps, "") &&
	    streq(ans.session[0].share, "no") &&
	    streq(ans.session[1].kind, "vm") &&
	    streq(ans.session[1].net, "none") &&
	    streq(ans.session[1].packages, "shell,go-development") &&
	    streq(ans.session[1].apps, "htop") &&
	    streq(ans.session[1].share, "yes") &&
	    ans.session[1].world == NULL && ans.session[1].gpu == NULL,
	    "byol: a container and a VM, each field, the defaults");
	answer_free(&ans);
	tally_check(!parses(B "session_ws[dev-a] = 3\n") &&
	    !parses(B "session[dev-a] = container\n") &&
	    !parses(B "session[dev-a] = jail\n" "session_ws[dev-a] = 3\n") &&
	    !parses(B "session[host] = vm\nsession_ws[host] = 3\n") &&
	    !parses(B "session[share] = vm\nsession_ws[share] = 3\n"),
	    "byol: a session needs its kind and workspaces; host and share "
	    "are no names");
	tally_check(!parses(B "session[u] = vm\nsession_ws[u] = 3\n") &&
	    parses(B "session[uu] = vm\nsession_ws[uu] = 3\n"),
	    "byol: a session is not named as the login user");
	tally_check(!parses(B CA "session[dev-b] = vm\nsession_ws[dev-b] = 4\n")
	    && !parses(B "session[a] = vm\nsession_ws[a] = 1-10\n") &&
	    parses(B "session[a] = vm\nsession_ws[a] = 2-10\n"),
	    "byol: workspaces are a session's own, and the host keeps one");
	tally_check(!parses(B CA "session_net[dev-a] = nat\n") &&
	    !parses(B CA "session_net[dev-a] = host\n") &&
	    !parses(B ST CA "session_net[dev-a] = guest\n") &&
	    parses(B ST CA "session_net[dev-a] = none\n") &&
	    parses(B CA "session_net[dev-a] = full\n"),
	    "byol: the network from the menu, none alone with no network");
	tally_check(parse(B ST CA, &ans) == 0 &&
	    streq(ans.session[0].net, "none"),
	    "byol: no network, none by default");
	answer_free(&ans);
	tally_check(!parses(B CA "session_packages[dev-a] = shell,rescue\n") &&
	    !parses(B CA "session_gpu[dev-a] = graphics\n") &&
	    !parses(B CA "session_kind[dev-a] = vm\n"),
	    "byol: no rescue root, no held GPU, no second kind key");
	tally_check(refused_with(D W4 CA, "dom0 takes no byol sessions: "
	    "session dev-a; world's is world_session[dev-a]"),
	    "dom0: a byol session is refused by its name");
	off = (size_t)snprintf(many, sizeof(many), "%s", B);
	for (i = 1; i <= INSTALL_BYOL_SESSIONS_MAX; i++)
		off += (size_t)snprintf(many + off, sizeof(many) - off,
		    "session[s%d] = container\nsession_ws[s%d] = %d\n", i, i,
		    i);
	tally_check(parse(many, &ans) == 0 &&
	    ans.nsession == INSTALL_BYOL_SESSIONS_MAX,
	    "byol: INSTALL_BYOL_SESSIONS_MAX sessions taken, a workspace each");
	answer_free(&ans);
	(void)snprintf(many + off, sizeof(many) - off,
	    "session[s10] = vm\nsession_ws[s10] = 10\n");
	tally_check(!parses(many), "byol: one more is refused");
	tally_check(answer_valid("session", "vm") &&
	    answer_valid("session_ws", "3-4") &&
	    !answer_valid("session_share", "1") &&
	    answer_valid("session_net", "lan"),
	    "byol: its keys' values, as the wizard checks them");
#undef ST
#undef VB
#undef CA
#undef B
}

static void
test_network(void)
{
	struct install_answer	ans;

#define S	"network = static\n"
	tally_check(parse(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 192.168.1.1,9.9.9.9\n", &ans) == 0 &&
	    streq(ans.network, "static") &&
	    streq(ans.address, "192.168.1.20/24") &&
	    streq(ans.gateway, "192.168.1.1") &&
	    streq(ans.dns, "192.168.1.1,9.9.9.9"),
	    "network: a static address parses");
	answer_free(&ans);
	tally_check(!parses(DW S "address = 192.168.1.20/24\n"
	    "gateway = 192.168.1.1\n"),
	    "network: static with no dns is refused");
	tally_check(!parses(DW "address = 192.168.1.20/24\n"),
	    "network: an address with dhcp is refused");
	tally_check(!parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.2.1\n"
	    "dns = 9.9.9.9\n"),
	    "network: a gateway off the subnet is refused");
	tally_check(!parses(DW S "address = 192.168.1.20/24\n"
	    "gateway = 192.168.1.20\ndns = 9.9.9.9\n"),
	    "network: the address as its own gateway is refused");
	/* A /31 has no host that is neither its network nor its broadcast
	 * address, so the host rule refuses it before the prefix bound can. */
	tally_check(!parses(DW S "address = 192.168.1.20/31\ngateway = 192.168.1.21\n"
	    "dns = 9.9.9.9\n"), "network: a /31 is refused");
	tally_check(!parses(DW S "address = 192.168.1.0/24\ngateway = 192.168.1.1\n"
	    "dns = 9.9.9.9\n"), "network: the network address is refused");
	tally_check(!parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4\n"),
	    "network: four name servers are refused");
	tally_check(!parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 9.9.9.9;reboot\n") &&
	    !parses(DW S "address = 192.168.1.x/24\ngateway = 192.168.1.1\n"
	    "dns = 9.9.9.9\n"),
	    "network: an address that is not a dotted quad is refused");
	tally_check(!parses(DW "network = wifi\n") &&
	    !parses(DW "network = none\n"),
	    "network: only dhcp or static");
	tally_check(parse(DW "allow_hotplug = yes\n", &ans) == 0 &&
	    streq(ans.allow_hotplug, "yes"), "allow_hotplug = yes is taken");
	answer_free(&ans);
	tally_check(parse(DW "dev_vm = yes\n", &ans) == 0 &&
	    streq(ans.dev_vm, "yes") && !parses(DW "dev_vm = maybe\n"),
	    "dev_vm = yes is taken, a word but yes or no refused");
	answer_free(&ans);
	/* erase and unattended: yes or no, no by default. */
	tally_check(parse(DW, &ans) == 0 && streq(ans.erase, "no") &&
	    streq(ans.unattended, "no"),
	    "erase and unattended default to no");
	answer_free(&ans);
	tally_check(parse(DW "erase = yes\nunattended = yes\n", &ans) == 0 &&
	    streq(ans.erase, "yes") && streq(ans.unattended, "yes"),
	    "erase = yes and unattended = yes are taken");
	answer_free(&ans);
	tally_check(!parses(DW "erase = always\n") &&
	    !parses(DW "unattended = 1\n"),
	    "erase and unattended take yes or no alone");
	/* A disk by its serial: one name under /dev/disk/by-id. */
#define WD(d)	"keyboard = us\ntimezone = UTC\nworld[ab] = ab\n" \
		"world_users[ab] = a,b\ndisk = /dev/disk/by-id/" d "\n"
	tally_check(parses(WD("nvme-Samsung_SSD_980_1TB_S0SERIAL1.2:3")) &&
	    parses(WD("wwn-0x5002538e40a1b2c3")),
	    "disk: a by-id name, its dots and colons, is taken");
	tally_check(!parses(WD("a/b")) && !parses(WD("..")) &&
	    !parses(WD("")) && !parses(WD("a$b")),
	    "disk: a by-id path of more than one name, .., none or a "
	    "shell character is refused");
#undef WD
#undef S
}


/* Edge cases: input that once got past the parser. */
static void
test_edges(void)
{
	char	many[2048];
	size_t	off = 0;
	int	i;

	off = (size_t)snprintf(many, sizeof(many), "%s", D);
	for (i = 0; i < INSTALL_WORLDS_MAX; i++)
		off += (size_t)snprintf(many + off, sizeof(many) - off,
		    "world[w%d] = ab\nworld_users[w%d] = a%d,b%d\n", i, i, i,
		    i);
	tally_check(parses(many),
	    "edges: exactly INSTALL_WORLDS_MAX worlds are "
	    "taken");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "world[r] = rescue\nworld_users[r] = c\n"
	    "world[s] = rescue\nworld_users[s] = d\n"),
	    "edges: two rescue worlds are refused");
	tally_check(parses(D "world[ab] = ab\nworld_users[ab] = marco,marcob\n") &&
	    parses(D "world[ab] = ab\nworld_users[ab] = marcob,marco\n") &&
	    parses(D "world[ab] = ab\nworld_users[ab] = marco,x\n"
	    "world[r] = rescue\nworld_users[r] = marcob\n"),
	    "edges: usernames that share a prefix are two users, either order");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = root,b\n") &&
	    !parses(D "world[ab] = ab\nworld_users[ab] = a,_swm\n") &&
	    !parses(D "world[ab] = ab\nworld_users[ab] = nobody,b\n") &&
	    !parses("base = byol\nkeyboard = us\ndisk = largest-nvme\n"
	    "user = root\npassword_hash = " HASH "\ntimezone = UTC\n"),
	    "edges: root, nobody and _names are no install's users");
	tally_check(!parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "encrypt = no\n") &&
	    !parses(D "world[ab] = ab\nworld_users[ab] = a,b\nuser = u\n") &&
	    !parses(D "world[ab] = ab\nworld_users[ab] = a,b\n"
	    "peers = no\n") &&
	    !parses(DW "session = container\n") && !parses(DW "gpu = yes\n"),
	    "edges: no encrypt, a dom0 takes no user or peers; session needs "
	    "a name, gpu is no key");
#define S	"network = static\n"
	tally_check(!parses(DW S "address = 192.168.1.20/24\n"
	    "gateway = 192.168.1.255\ndns = 9.9.9.9\n") &&
	    !parses(DW S "address = 192.168.1.20/24\n"
	    "gateway = 192.168.1.0\ndns = 9.9.9.9\n"),
	    "edges: the subnet's broadcast or network address as gateway is "
	    "refused");
	tally_check(!parses(DW S "address = 192.168.1.255/24\ngateway = 192.168.1.1\n"
	    "dns = 9.9.9.9\n"), "edges: the broadcast address is refused");
	tally_check(!parses(DW S "address = 10.1.2.3/7\ngateway = 10.1.2.1\n"
	    "dns = 9.9.9.9\n") && parses(DW S "address = 10.1.2.3/8\n"
	    "gateway = 10.1.2.1\ndns = 9.9.9.9\n") &&
	    parses(DW S "address = 10.1.2.1/30\ngateway = 10.1.2.2\n"
	    "dns = 9.9.9.9\n"),
	    "edges: /8 and /30 are taken, /7 is refused");
	tally_check(!parses(DW S "address = 10.1.2.3/08\ngateway = 10.1.2.1\n"
	    "dns = 9.9.9.9\n"), "edges: a prefix with a leading zero is "
	    "refused");
	tally_check(!parses(DW S "address = 127.0.0.5/8\ngateway = 127.0.0.1\n"
	    "dns = 9.9.9.9\n") &&
	    !parses(DW S "address = 224.0.0.5/8\ngateway = 224.0.0.1\n"
	    "dns = 9.9.9.9\n") &&
	    !parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 0.0.0.0\n") &&
	    !parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 255.255.255.255\n") &&
	    !parses(DW S "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 127.0.0.53\n"),
	    "edges: loopback, multicast, 0.0.0.0 and broadcast are no host");
#undef S
}

static const char *good =
	"# a fleet answer\n"
	"base = byol\n"
	"keyboard = us\n"
	"disk = largest-nvme\n"
	"hostname = box1\n"
	"user = marco\n"
	"password_hash = " HASH "\n"
	"timezone = UTC\n";

int
main(void)
{
	struct install_answer	ans;
	struct sigaction	sa;

	tally_plan(173);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	/* A complete file parses, field for field. */
	tally_check(parse(good, &ans) == 0 &&
	    streq(ans.keyboard, "us") &&
	    streq(ans.disk, "largest-nvme") &&
	    streq(ans.hostname, "box1") &&
	    streq(ans.user, "marco") &&
	    streq(ans.password_hash, HASH) &&
	    streq(ans.timezone, "UTC"),
	    "a complete answer parses field for field");
	answer_free(&ans);

	/* base defaults to dom0, its worlds' logins; hostname defaulted. */
	tally_check(parse(D W4, &ans) == 0 && streq(ans.base, "dom0") &&
	    streq(ans.hostname, "scrotwmos") && ans.user == NULL &&
	    ans.password_hash == NULL,
	    "dom0 parses with no user/password and a defaulted hostname");
	answer_free(&ans);

	/* byol is glibc: its unset repo is the mirror's root. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n", &ans) == 0 &&
	    streq(ans.repo, INSTALL_REPO_DEFAULT),
	    "an unset repo defaults to the public glibc mirror for byol");
	answer_free(&ans);

	/*
	 * byol is a normal OS with a login user, which install asks beside
	 * its password when the plan names none (as the wizard writes it).
	 */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\ntimezone = UTC\n",
	    &ans) == 0 && ans.user == NULL && ans.password_hash == NULL,
	    "byol without user/password_hash parses: install asks them");
	answer_free(&ans);
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n", &ans) == 0 &&
	    streq(ans.base, "byol"),
	    "byol with user/password_hash parses");
	answer_free(&ans);

	/* An out-of-set base is refused. */
	tally_check(parse(
	    "base = wat\nkeyboard = us\ndisk = largest-nvme\ntimezone = UTC\n",
	    &ans) == -1,
	    "an invalid base value is refused");
	answer_free(&ans);

	/* An explicit repo is kept, not overridden by the default. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\n"
	    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n"
	    "repo = /mnt/mirror/current\n", &ans) == 0 &&
	    streq(ans.repo, "/mnt/mirror/current"),
	    "an explicit repo is kept");
	answer_free(&ans);

	/* Every field freed and zeroed after a free. */
	tally_check(ans.keyboard == NULL && ans.repo == NULL,
	    "answer_free zeroes the struct");

	/* A missing required key is refused (timezone; hostname now defaults). */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\n"
	    "user = u\npassword_hash = " HASH "\n", &ans) == -1,
	    "a missing required key (timezone) is refused");
	answer_free(&ans);

	/* A cleartext password is refused by name. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\n"
	    "user = u\npassword = hunter2\ntimezone = UTC\n", &ans) == -1,
	    "a cleartext password key is refused");
	answer_free(&ans);

	/* An unknown key is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\nnonsense = 1\n",
	    &ans) == -1,
	    "an unknown key is refused");
	answer_free(&ans);

	/* A duplicate key is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\nkeyboard = de\ndisk = largest-nvme\n"
	    "hostname = h\nuser = u\npassword_hash = " HASH
	    "\ntimezone = UTC\n",
	    &ans) == -1,
	    "a duplicate key is refused");
	answer_free(&ans);

	/* The flat grammar allows no selector. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk[nvme] = largest\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n", &ans) == -1,
	    "a [selector] is refused");
	answer_free(&ans);

	/* The flat grammar allows only '='. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk += largest\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n", &ans) == -1,
	    "a += operator is refused");
	answer_free(&ans);

	/* A file that cannot be opened is a failure, not a crash. */
	tally_check(answer_parse("/nonexistent/answer/file", &ans) == -1,
	    "an absent answer file is a failure");
	answer_free(&ans);

	/* --- value validation: the wall in front of the root commands --- */

	/* An empty required value is refused (would be useradd "" etc.). */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname =\n"
	    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n",
	    &ans) == -1,
	    "an empty required value is refused");
	answer_free(&ans);

	/* A real crypt hash carries '=' (rounds); it survives whole. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = $6$rounds=2000000$salt$0123456789abcdef\n"
	    "timezone = UTC\n", &ans) == 0 &&
	    streq(ans.password_hash, "$6$rounds=2000000$salt$0123456789abcdef"),
	    "a hash containing '=' is preserved whole");
	answer_free(&ans);
	/*
	 * The hash is of the disk's password too: below INSTALL_HASH_ROUNDS,
	 * crypt's default, or not SHA512crypt, it is refused.
	 */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = $6$rounds=999999$salt$0123456789abcdef\n"
	    "timezone = UTC\n", &ans) == -1 && parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = $6$salt$0123456789abcdef\n"
	    "timezone = UTC\n", &ans) == -1 && parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = $1$salt$0123456789abcdef\n"
	    "timezone = UTC\n", &ans) == -1,
	    "a hash cheaper than INSTALL_HASH_ROUNDS is refused");
	answer_free(&ans);

	/* Shell metacharacters in keyboard are refused (the RCE vector). */
	tally_check(parse(
	    "base = byol\nkeyboard = us; rm -rf /\ndisk = largest-nvme\n"
	    "hostname = h\n"
	    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n",
	    &ans) == -1,
	    "a keyboard value with shell metacharacters is refused");
	answer_free(&ans);

	/* A user value that could inject a flag is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\n"
	    "user = -oPasswordAuthentication\npassword_hash = " HASH "\n"
	    "timezone = UTC\n", &ans) == -1,
	    "a user value starting with '-' is refused");
	answer_free(&ans);

	/* A timezone traversal is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = ../../etc/shadow\n",
	    &ans) == -1,
	    "a timezone with '..' is refused");
	answer_free(&ans);

	/* A disk that is neither a rule nor a /dev path is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = whatever\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n", &ans) == -1,
	    "a disk that is neither a rule nor a /dev path is refused");
	answer_free(&ans);

	/* A repo with shell metacharacters is refused. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\n"
	    "repo = http://evil/`reboot`\n", &ans) == -1,
	    "a repo with shell metacharacters is refused");
	answer_free(&ans);

	/* encrypt is gone: byol, as a dom0, is always encrypted. */
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\nencrypt = yes\n",
	    &ans) == -1, "encrypt = yes is refused: byol is always encrypted");
	answer_free(&ans);
	tally_check(parse(
	    "base = byol\n"
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = " HASH "\ntimezone = UTC\nencrypt = no\n",
	    &ans) == -1, "encrypt = no is refused");
	answer_free(&ans);

	test_worlds();
	test_network();
	test_world_fields();
	test_world_sessions();
	test_byol_sessions();
	test_edges();

	return (tally_done());
}
